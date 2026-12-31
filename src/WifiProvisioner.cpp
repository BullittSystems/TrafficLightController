/*
 * WifiProvisioner.cpp
 *
 * Copyright (c) 2026 BullittSystems, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include "WifiProvisioner.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <esp_attr.h>
#include <esp_wifi.h>
#include <string.h>

#include "config.h"

namespace {
// File-local so WiFiManager's headers (which pull in the core WebServer's HTTP_*
// enum) never reach code that also includes ESPAsyncWebServer.
WiFiManager wm;

// Set by requestPortalOnBoot(). RTC_NOINIT survives a software restart but holds
// garbage after power-on, hence a magic value rather than a bool.
constexpr uint32_t PORTAL_ON_BOOT_MAGIC = 0x504F5254;  // "PORT"
RTC_NOINIT_ATTR uint32_t portalOnBoot;

void copySsid(char (&dst)[33], const char* src) {
    strncpy(dst, src, sizeof(dst) - 1);
    dst[sizeof(dst) - 1] = '\0';
}
}  // namespace

WifiProvisioner::WifiProvisioner() : mutex_(xSemaphoreCreateMutex()) {}

void WifiProvisioner::begin() {
    const bool portalRequested = portalOnBoot == PORTAL_ON_BOOT_MAGIC;
    portalOnBoot               = 0;

    wm.setConfigPortalBlocking(false);
    wm.setConnectTimeout(WIFI_PORTAL_CONNECT_TIMEOUT_S);
    // Otherwise closing the portal turns the core's credential storage back on, and it
    // takes effect if the driver restarts for another portal.
    wm.setRestorePersistent(false);
    WiFi.mode(WIFI_STA);

    xSemaphoreTake(mutex_, portMAX_DELAY);
    networks_.load();
    const bool wipeCoreCopy = wm.getWiFiIsSaved() && adoptCoreNetwork();
    xSemaphoreGive(mutex_);
    if (wipeCoreCopy) {
        wm.resetSettings();  // also turns the station off
    }

    // The list is the only store: stop the core from saving every network we join in
    // its own NVS slot. persistent() alone is not enough, since it is only read when the
    // driver starts, and the driver had to start with flash storage to wipe that slot.
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK) {
        Serial.println("WiFi: could not turn off the core's credential storage");
    }
#ifdef TLC_BOARD_C3
    // The C3 SuperMini's antenna layout often fails to associate at full TX power;
    // capping it is the widely reported fix. Must follow WiFi.mode().
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
#endif

    if (portalRequested) {
        Serial.println("WiFi: portal requested (saved networks kept)");
        startPortal(WIFI_PORTAL_GRACE_MS);
    } else {
        startScanOrPortal();
    }
}

bool WifiProvisioner::adoptCoreNetwork() {
    // Firmware from before the saved list left its one network only in the core's slot.
    // If a list was ever stored, the slot is just a leftover copy; adopting it would
    // bring back a network the user has forgotten.
    if (networks_.wasStored()) {
        return true;
    }
    const String ssid = wm.getWiFiSSID();
    const String pass = wm.getWiFiPass();
    if (networks_.add(ssid.c_str(), pass.c_str()) != KnownNetworks::AddResult::Added) {
        return false;  // keep the core's copy and try again on the next boot
    }
    Serial.printf("WiFi: migrated saved network '%s'\n", ssid.c_str());
    return true;
}

void WifiProvisioner::requestPortalOnBoot() {
    portalOnBoot = PORTAL_ON_BOOT_MAGIC;
}

void WifiProvisioner::process() {
    switch (state_) {
        case State::Scanning: {
            const int16_t found = WiFi.scanComplete();
            if (found == WIFI_SCAN_RUNNING) {
                if (millis() - stateStartMs_ >= WIFI_SCAN_TIMEOUT_MS) {
                    Serial.println("WiFi: scan timed out");
                    WiFi.scanDelete();
                    startPortal();
                }
            } else if (found < 0) {
                Serial.println("WiFi: scan failed");
                startPortal();
            } else {
                connectToBestScanResult(found);
                WiFi.scanDelete();
            }
            break;
        }

        case State::Connecting:
            if (WiFi.status() == WL_CONNECTED) {
                enter(State::Connected);
            } else if (millis() - stateStartMs_ >= WIFI_STA_CONNECT_TIMEOUT_MS) {
                Serial.printf("WiFi: '%s' did not connect\n", connectingSsid_);
                // Longer first wait: a network that is in range but refuses us (e.g.
                // a changed password) would otherwise pull the portal down every cycle.
                startPortal(WIFI_PORTAL_GRACE_MS);
            }
            break;

        case State::Connected:
            // Brief drops are handled by the core's auto-reconnect. If we stay down,
            // assume the device moved and look for another known network.
            if (WiFi.status() == WL_CONNECTED) {
                lostSinceMs_ = 0;
            } else if (lostSinceMs_ == 0) {
                lostSinceMs_ = millis();
            } else if (millis() - lostSinceMs_ >= WIFI_STA_CONNECT_TIMEOUT_MS) {
                lostSinceMs_ = 0;
                WiFi.disconnect();
                startScanOrPortal();
            }
            break;

        case State::Portal:
            if (wm.process()) {  // true once the portal has joined a network
                captureProvisionedNetwork();
                enter(State::Connected);
            } else {
                rescanFromPortal();
            }
            break;
    }
    logStatusChange();
}

void WifiProvisioner::enter(State state) {
    state_        = state;
    stateStartMs_ = millis();
}

unsigned WifiProvisioner::candidateCount() const {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const unsigned candidates = networks_.count() + (hasSession_ ? 1 : 0);
    xSemaphoreGive(mutex_);
    return candidates;
}

void WifiProvisioner::startScanOrPortal() {
    const unsigned candidates = candidateCount();
    if (candidates == 0) {
        startPortal();
        return;
    }
    WiFi.scanNetworks(/*async=*/true);
    enter(State::Scanning);
    Serial.printf("WiFi: scanning for %u known network(s)...\n", candidates);
}

const KnownNetwork* WifiProvisioner::credentialsFor(const char* ssid) const {
    const int index = networks_.find(ssid);
    if (index >= 0) {
        return &networks_.at(static_cast<uint8_t>(index));
    }
    // The session network is a candidate too, so a brief drop reconnects to it
    // instead of falling back to the portal.
    if (hasSession_ && strcmp(session_.ssid, ssid) == 0) {
        return &session_;
    }
    return nullptr;
}

bool WifiProvisioner::bestScanResult(int16_t found, KnownNetwork& best, int32_t& bestRssi) const {
    // Copy the credentials out under the lock, since a handler may edit the list once
    // the lock is released.
    best     = {};
    bestRssi = INT32_MIN;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    for (int16_t i = 0; i < found; i++) {
        const KnownNetwork* net = credentialsFor(WiFi.SSID(i).c_str());
        if (net != nullptr && WiFi.RSSI(i) > bestRssi) {
            best     = *net;
            bestRssi = WiFi.RSSI(i);
        }
    }
    xSemaphoreGive(mutex_);
    return best.ssid[0] != '\0';
}

void WifiProvisioner::connectToBestScanResult(int16_t found) {
    KnownNetwork best;
    int32_t bestRssi;
    if (!bestScanResult(found, best, bestRssi)) {
        Serial.println("WiFi: no known network in range");
        startPortal();
        return;
    }
    connectTo(best, bestRssi);
}

void WifiProvisioner::connectTo(const KnownNetwork& net, int32_t rssi) {
    copySsid(connectingSsid_, net.ssid);
    WiFi.begin(net.ssid, net.password);
    enter(State::Connecting);
    Serial.printf("WiFi: connecting to '%s' (%ld dBm)...\n", connectingSsid_,
                  static_cast<long>(rssi));
}

void WifiProvisioner::startPortal(uint32_t firstRescanMs) {
    // Non-blocking (setConfigPortalBlocking(false)); process() services it.
    wm.startConfigPortal(AP_SSID);
    enter(State::Portal);
    portalScanning_ = false;
    rescanDelayMs_  = firstRescanMs;
    rescanFromMs_   = millis();
    Serial.printf("WiFi: config portal '%s' active (connect to provision)\n", AP_SSID);
}

void WifiProvisioner::rescanFromPortal() {
    // The portal otherwise never looks again, so a device that lost its network
    // while powered would sit here until power-cycled.
    if (portalScanning_) {
        const int16_t found = WiFi.scanComplete();
        if (found == WIFI_SCAN_RUNNING && millis() - rescanFromMs_ < WIFI_SCAN_TIMEOUT_MS) {
            return;
        }
        portalScanning_ = false;
        rescanDelayMs_  = WIFI_PORTAL_RESCAN_MS;
        rescanFromMs_   = millis();

        KnownNetwork best;
        int32_t bestRssi;
        if (found > 0 && bestScanResult(found, best, bestRssi)) {
            // Leaving the portal blocks ~1 s in WiFiManager (lamps pause once).
            Serial.printf("WiFi: '%s' back in range, leaving the portal\n", best.ssid);
            wm.stopConfigPortal();
            connectTo(best, bestRssi);
        }
        // Results are left in place, not deleted: WiFiManager's network list page
        // reads the same core scan store.
        return;
    }

    if (millis() - rescanFromMs_ < rescanDelayMs_) {
        return;
    }
    // Nothing to look for (first boot, or all forgotten): stay in the portal.
    // A phone on the portal would be disrupted by the radio leaving its channel.
    if (candidateCount() == 0 || WiFi.softAPgetStationNum() > 0) {
        return;
    }
    WiFi.scanNetworks(/*async=*/true);
    portalScanning_ = true;
    rescanFromMs_   = millis();
}

void WifiProvisioner::captureProvisionedNetwork() {
    // Append the network just entered in the portal. If the list is full, never
    // evict silently: keep it for this session only and let the user decide what to
    // drop via the API. Same if it could not be written to flash.
    const String ssid = WiFi.SSID();
    const String pass = WiFi.psk();
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const KnownNetworks::AddResult result = networks_.add(ssid.c_str(), pass.c_str());
    switch (result) {
        case KnownNetworks::AddResult::Added:
        case KnownNetworks::AddResult::Updated:
            hasSession_ = false;
            Serial.printf("WiFi: saved '%s' (%u known)\n", ssid.c_str(),
                          static_cast<unsigned>(networks_.count()));
            break;
        case KnownNetworks::AddResult::Full:
        case KnownNetworks::AddResult::StorageFailed:
            strncpy(session_.ssid, ssid.c_str(), sizeof(session_.ssid) - 1);
            session_.ssid[sizeof(session_.ssid) - 1] = '\0';
            strncpy(session_.password, pass.c_str(), sizeof(session_.password) - 1);
            session_.password[sizeof(session_.password) - 1] = '\0';
            hasSession_                                      = true;
            Serial.printf("WiFi: %s, '%s' kept for this session only\n",
                          result == KnownNetworks::AddResult::Full ? "list full" : "could not save",
                          ssid.c_str());
            break;
        default:
            Serial.printf("WiFi: connected to '%s' but could not save it\n", ssid.c_str());
            break;
    }
    xSemaphoreGive(mutex_);
}

WifiSnapshot WifiProvisioner::snapshot() const {
    WifiSnapshot snap = {};
    xSemaphoreTake(mutex_, portMAX_DELAY);
    snap.count = networks_.count();
    for (uint8_t i = 0; i < snap.count; i++) {
        copySsid(snap.ssids[i], networks_.at(i).ssid);
    }
    if (hasSession_) {
        copySsid(snap.session, session_.ssid);
    }
    xSemaphoreGive(mutex_);
    if (WiFi.status() == WL_CONNECTED) {
        copySsid(snap.connected, WiFi.SSID().c_str());
    }
    return snap;
}

KnownNetworks::AddResult WifiProvisioner::addNetwork(const char* ssid, const char* password) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const KnownNetworks::AddResult result = networks_.add(ssid, password);
    const bool saved =
        result == KnownNetworks::AddResult::Added || result == KnownNetworks::AddResult::Updated;
    if (saved && hasSession_ && strcmp(session_.ssid, ssid) == 0) {
        session_    = {};
        hasSession_ = false;
    }
    xSemaphoreGive(mutex_);
    return result;
}

KnownNetworks::ForgetResult WifiProvisioner::forgetNetwork(const char* ssid) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const KnownNetworks::ForgetResult result = networks_.forget(ssid);
    xSemaphoreGive(mutex_);
    return result;
}

WifiProvisioner::KeepResult WifiProvisioner::keepSessionNetwork(const char* replaceSsid) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    KeepResult keep = KeepResult::NoSession;
    if (hasSession_) {
        const KnownNetworks::AddResult result =
            (replaceSsid != nullptr)
                ? networks_.replace(replaceSsid, session_.ssid, session_.password)
                : networks_.add(session_.ssid, session_.password);
        switch (result) {
            case KnownNetworks::AddResult::Added:
            case KnownNetworks::AddResult::Updated:
                Serial.printf("WiFi: kept session network '%s'\n", session_.ssid);
                session_    = {};
                hasSession_ = false;
                keep        = KeepResult::Kept;
                break;
            case KnownNetworks::AddResult::Full:
                keep = KeepResult::Full;
                break;
            case KnownNetworks::AddResult::NotFound:
                keep = KeepResult::NotFound;
                break;
            case KnownNetworks::AddResult::StorageFailed:
                keep = KeepResult::StorageFailed;
                break;
            default:
                keep = KeepResult::Invalid;
                break;
        }
    }
    xSemaphoreGive(mutex_);
    return keep;
}

bool WifiProvisioner::isConnected() const {
    return WiFi.status() == WL_CONNECTED;
}

bool WifiProvisioner::resetCredentials() {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool cleared = networks_.clear();
    session_           = {};
    hasSession_        = false;
    xSemaphoreGive(mutex_);
    return cleared;
}

void WifiProvisioner::logStatusChange() {
    const bool connected = (WiFi.status() == WL_CONNECTED);
    if (connected && !wasConnected_) {
        Serial.printf("WiFi: connected to '%s', IP=%s\n", WiFi.SSID().c_str(),
                      WiFi.localIP().toString().c_str());
    } else if (!connected && wasConnected_) {
        Serial.println("WiFi: connection lost");
    }
    wasConnected_ = connected;
}
