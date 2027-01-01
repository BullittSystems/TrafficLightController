/*
 * KnownNetworks.h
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
#pragma once

#include <stdint.h>

// One saved Wi-Fi network. Sizes follow 802.11: SSID up to 32 bytes, WPA2
// passphrase up to 63 chars (or a 64-hex-digit PSK), each plus a terminator.
struct KnownNetwork {
    char ssid[33];
    char password[65];
};

static constexpr uint8_t MAX_KNOWN_NETWORKS = 5;

// Point-in-time view of the Wi-Fi configuration for the API. SSIDs only; passwords
// never leave the provisioner. Empty strings mean "none".
struct WifiSnapshot {
    char ssids[MAX_KNOWN_NETWORKS][33];
    uint8_t count;
    char session[33];    // portal network not in the list (RAM only)
    char connected[33];  // network currently joined
};

// Persistent, user-curated list of Wi-Fi networks in insertion order. The order is
// never changed by connecting, so the list is only written when it is edited.
// Every edit is saved to NVS as one record before it takes effect: if the save fails
// or power is lost, the previous list stays intact.
// Fixed storage, no heap. Not thread-safe: callers serialize access.
class KnownNetworks {
  public:
    enum class AddResult : uint8_t {
        Added,
        Updated,
        Full,
        NotFound,
        Invalid,
        PasswordRequired,
        StorageFailed
    };
    enum class ForgetResult : uint8_t { Forgotten, NotFound, StorageFailed };

    // Read the list from NVS, dropping any malformed entries. A list saved by older
    // firmware (one key per field) is converted once.
    void load();

    // Append a network, or update its password in place if the SSID is already
    // known. A null password means none was given: a new network is saved as open, but
    // a known one returns PasswordRequired rather than losing its password. Returns
    // Full (changing nothing) when the list is full. Persists.
    AddResult add(const char* ssid, const char* password);

    // Overwrite the entry for oldSsid in place with a new network, keeping its
    // position. If ssid is already known, just updates that entry (like add()).
    // Returns NotFound if oldSsid is not in the list. Persists.
    AddResult replace(const char* oldSsid, const char* ssid, const char* password);

    // Remove a network. Persists. NVS only marks replaced data as erased, so an old
    // password can stay readable in a flash dump until its page is reclaimed.
    ForgetResult forget(const char* ssid);

    // Remove every network. Returns false, changing nothing, if storage failed. The
    // note on forget() about flash dumps applies here too.
    bool clear();

    // Index of the SSID in the list, or -1.
    int find(const char* ssid) const;

    // True if load() found a list, even an empty one. Tells a device whose networks
    // were all forgotten from one that never had a list.
    bool wasStored() const { return wasStored_; }

    uint8_t count() const { return list_.count; }
    const KnownNetwork& at(uint8_t index) const { return list_.nets[index]; }

    static bool validSsid(const char* ssid);
    static bool validPassword(const char* password);

  private:
    // Stored in NVS as is. Bump LIST_VERSION in the .cpp if the layout changes.
    struct List {
        uint8_t version;
        uint8_t count;
        KnownNetwork nets[MAX_KNOWN_NETWORKS];
    };

    // Save next and, only if that worked, make it the current list.
    bool commit(List& next);
    static void appendIfValid(List& list, const KnownNetwork& net);
    static List readLegacy();
    static void removeLegacy();

    List list_      = {};
    bool wasStored_ = false;
};
