/*
 * KnownNetworks.cpp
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
#include "KnownNetworks.h"

#include <Preferences.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

namespace {
// Kept in its own namespace, apart from the app settings, since it holds secrets.
constexpr char NAMESPACE[]     = "tlwifi";
constexpr char KEY_LIST[]      = "list";
constexpr uint8_t LIST_VERSION = 1;

// Older firmware stored one key per field: "count", "s0".."s4" (SSID) and "p0".."p4"
// (password).
constexpr char KEY_LEGACY_COUNT[] = "count";

void legacyKey(char* out, size_t len, char prefix, uint8_t index) {
    snprintf(out, len, "%c%u", prefix, static_cast<unsigned>(index));
}

void copyStr(char* dst, size_t dstLen, const char* src) {
    strncpy(dst, src, dstLen - 1);
    dst[dstLen - 1] = '\0';
}
}  // namespace

bool KnownNetworks::validSsid(const char* ssid) {
    const size_t len = strlen(ssid);
    return len >= 1 && len <= 32;
}

bool KnownNetworks::validPassword(const char* password) {
    const size_t len = strlen(password);
    if (len == 0 || (len >= 8 && len <= 63)) {
        return true;  // open network, or a WPA2 passphrase
    }
    if (len == 64) {  // raw PSK: exactly 64 hex digits
        for (size_t i = 0; i < len; i++) {
            if (!isxdigit(static_cast<unsigned char>(password[i]))) {
                return false;
            }
        }
        return true;
    }
    return false;
}

void KnownNetworks::appendIfValid(List& list, const KnownNetwork& net) {
    const bool terminated =
        net.ssid[sizeof(net.ssid) - 1] == '\0' && net.password[sizeof(net.password) - 1] == '\0';
    if (terminated && validSsid(net.ssid) && validPassword(net.password)) {
        list.nets[list.count++] = net;
    }
}

void KnownNetworks::load() {
    static_assert(sizeof(List) == 2 + MAX_KNOWN_NETWORKS * sizeof(KnownNetwork),
                  "List is stored as is and must not contain padding");
    list_      = {};
    wasStored_ = false;
    Preferences prefs;
    if (!prefs.begin(NAMESPACE, /*readOnly=*/true)) {
        return;  // namespace not created yet (first boot / after erase)
    }
    const bool hasList   = prefs.isKey(KEY_LIST);
    const bool hasLegacy = prefs.isKey(KEY_LEGACY_COUNT);
    List stored          = {};
    const bool readable =
        hasList && prefs.getBytes(KEY_LIST, &stored, sizeof(stored)) == sizeof(stored);
    prefs.end();
    wasStored_ = hasList || hasLegacy;

    if (readable && stored.version == LIST_VERSION && stored.count <= MAX_KNOWN_NETWORKS) {
        for (uint8_t i = 0; i < stored.count; i++) {
            appendIfValid(list_, stored.nets[i]);
        }
    }

    if (!hasLegacy) {
        return;
    }
    if (!hasList) {
        List legacy = readLegacy();
        if (!commit(legacy)) {
            list_ = legacy;  // still usable; the conversion is retried on the next boot
            return;
        }
    }
    removeLegacy();  // also finishes a cleanup that lost power part way
}

KnownNetworks::List KnownNetworks::readLegacy() {
    List list = {};
    Preferences prefs;
    if (!prefs.begin(NAMESPACE, /*readOnly=*/true)) {
        return list;
    }
    uint8_t stored = prefs.getUChar(KEY_LEGACY_COUNT, 0);
    if (stored > MAX_KNOWN_NETWORKS) {
        stored = MAX_KNOWN_NETWORKS;
    }
    for (uint8_t i = 0; i < stored; i++) {
        char sKey[8];
        char pKey[8];
        KnownNetwork net = {};
        legacyKey(sKey, sizeof(sKey), 's', i);
        legacyKey(pKey, sizeof(pKey), 'p', i);
        // getString() counts the terminator, so 0 means missing or unreadable, not an
        // empty password. Such an entry must not turn into an open network.
        if (prefs.getString(sKey, net.ssid, sizeof(net.ssid)) > 0 &&
            prefs.getString(pKey, net.password, sizeof(net.password)) > 0) {
            appendIfValid(list, net);
        }
    }
    prefs.end();
    return list;
}

void KnownNetworks::removeLegacy() {
    Preferences prefs;
    if (!prefs.begin(NAMESPACE, /*readOnly=*/false)) {
        return;
    }
    bool removed = true;
    for (uint8_t i = 0; i < MAX_KNOWN_NETWORKS; i++) {
        for (const char prefix : {'s', 'p'}) {
            char key[8];
            legacyKey(key, sizeof(key), prefix, i);
            // isKey() guards against the core logging an error for absent keys.
            if (prefs.isKey(key) && !prefs.remove(key)) {
                removed = false;
            }
        }
    }
    // Last, and only if the rest is gone: load() uses it to detect leftovers.
    if (removed) {
        prefs.remove(KEY_LEGACY_COUNT);
    }
    prefs.end();
}

bool KnownNetworks::commit(List& next) {
    next.version = LIST_VERSION;
    Preferences prefs;
    if (!prefs.begin(NAMESPACE, /*readOnly=*/false)) {
        return false;
    }
    // One record, so NVS keeps either the old list or the new one, never a mix.
    const bool saved = prefs.putBytes(KEY_LIST, &next, sizeof(next)) == sizeof(next);
    prefs.end();
    if (saved) {
        list_ = next;
    }
    return saved;
}

int KnownNetworks::find(const char* ssid) const {
    for (uint8_t i = 0; i < list_.count; i++) {
        if (strcmp(list_.nets[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

KnownNetworks::AddResult KnownNetworks::add(const char* ssid, const char* password) {
    if (!validSsid(ssid) || (password != nullptr && !validPassword(password))) {
        return AddResult::Invalid;
    }

    const int existing = find(ssid);
    if (existing >= 0) {
        if (password == nullptr) {
            return AddResult::PasswordRequired;
        }
        if (strcmp(list_.nets[existing].password, password) == 0) {
            return AddResult::Updated;  // unchanged; skip the write
        }
        List next         = list_;
        KnownNetwork& net = next.nets[existing];
        net               = {};
        copyStr(net.ssid, sizeof(net.ssid), ssid);
        copyStr(net.password, sizeof(net.password), password);
        return commit(next) ? AddResult::Updated : AddResult::StorageFailed;
    }

    if (list_.count == MAX_KNOWN_NETWORKS) {
        return AddResult::Full;
    }

    List next         = list_;
    KnownNetwork& net = next.nets[next.count++];
    copyStr(net.ssid, sizeof(net.ssid), ssid);
    copyStr(net.password, sizeof(net.password), password != nullptr ? password : "");
    return commit(next) ? AddResult::Added : AddResult::StorageFailed;
}

KnownNetworks::AddResult KnownNetworks::replace(const char* oldSsid, const char* ssid,
                                                const char* password) {
    if (!validSsid(ssid) || !validPassword(password)) {
        return AddResult::Invalid;
    }
    if (find(ssid) >= 0) {
        return add(ssid, password);  // already saved; nothing to displace
    }

    const int index = find(oldSsid);
    if (index < 0) {
        return AddResult::NotFound;
    }
    List next         = list_;
    KnownNetwork& net = next.nets[index];
    net               = {};
    copyStr(net.ssid, sizeof(net.ssid), ssid);
    copyStr(net.password, sizeof(net.password), password);
    return commit(next) ? AddResult::Added : AddResult::StorageFailed;
}

KnownNetworks::ForgetResult KnownNetworks::forget(const char* ssid) {
    const int index = find(ssid);
    if (index < 0) {
        return ForgetResult::NotFound;
    }
    List next = list_;
    for (uint8_t i = static_cast<uint8_t>(index); i + 1 < next.count; i++) {
        next.nets[i] = next.nets[i + 1];
    }
    next.count--;
    next.nets[next.count] = {};
    return commit(next) ? ForgetResult::Forgotten : ForgetResult::StorageFailed;
}

bool KnownNetworks::clear() {
    List next = {};
    return commit(next);
}
