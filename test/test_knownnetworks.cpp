/*
 * test_knownnetworks.cpp
 *
 * Native unit tests for KnownNetworks (saved Wi-Fi list: stable insertion order, no
 * eviction, in-place replace, validation, persistence).
 */
#include <gtest/gtest.h>

#include <string>

#include "KnownNetworks.h"
#include "Preferences.h"

using AddResult    = KnownNetworks::AddResult;
using ForgetResult = KnownNetworks::ForgetResult;

class KnownNetworksTest : public ::testing::Test {
  protected:
    KnownNetworks nets;

    void SetUp() override { mock_prefs_clear(); }

    // Fill the list with net0..net(n-1), in that order.
    void fill(int n) {
        for (int i = 0; i < n; i++) {
            const std::string ssid = "net" + std::to_string(i);
            ASSERT_EQ(nets.add(ssid.c_str(), "password"), AddResult::Added);
        }
    }
};

TEST_F(KnownNetworksTest, StartsEmpty) {
    nets.load();
    EXPECT_EQ(nets.count(), 0);
}

TEST_F(KnownNetworksTest, AddAppendsInInsertionOrder) {
    EXPECT_EQ(nets.add("home", "homepass1"), AddResult::Added);
    EXPECT_EQ(nets.add("work", "workpass1"), AddResult::Added);
    ASSERT_EQ(nets.count(), 2);
    EXPECT_STREQ(nets.at(0).ssid, "home");
    EXPECT_STREQ(nets.at(1).ssid, "work");
}

TEST_F(KnownNetworksTest, ReAddingUpdatesPasswordInPlace) {
    nets.add("home", "oldpassword");
    nets.add("work", "workpass1");
    EXPECT_EQ(nets.add("home", "newpassword"), AddResult::Updated);
    ASSERT_EQ(nets.count(), 2);
    EXPECT_STREQ(nets.at(0).ssid, "home");  // position unchanged
    EXPECT_STREQ(nets.at(0).password, "newpassword");
    EXPECT_STREQ(nets.at(1).ssid, "work");
}

TEST_F(KnownNetworksTest, FullListRejectsAndNeverEvicts) {
    fill(MAX_KNOWN_NETWORKS);
    EXPECT_EQ(nets.add("extra", "password"), AddResult::Full);
    EXPECT_EQ(nets.count(), MAX_KNOWN_NETWORKS);
    EXPECT_EQ(nets.find("extra"), -1);
    EXPECT_EQ(nets.find("net0"), 0);  // nothing was dropped
}

TEST_F(KnownNetworksTest, FullListStillAcceptsPasswordUpdates) {
    fill(MAX_KNOWN_NETWORKS);
    EXPECT_EQ(nets.add("net3", "changedpass"), AddResult::Updated);
    EXPECT_STREQ(nets.at(3).password, "changedpass");
}

TEST_F(KnownNetworksTest, ReplaceSwapsInPlace) {
    fill(MAX_KNOWN_NETWORKS);
    EXPECT_EQ(nets.replace("net2", "extra", "extrapass"), AddResult::Added);
    EXPECT_EQ(nets.count(), MAX_KNOWN_NETWORKS);
    EXPECT_EQ(nets.find("net2"), -1);
    EXPECT_EQ(nets.find("extra"), 2);  // took net2's slot
    EXPECT_STREQ(nets.at(2).password, "extrapass");
    EXPECT_STREQ(nets.at(3).ssid, "net3");  // neighbors untouched
}

TEST_F(KnownNetworksTest, ReplaceUnknownTargetReturnsNotFound) {
    fill(2);
    EXPECT_EQ(nets.replace("nope", "extra", "extrapass"), AddResult::NotFound);
    EXPECT_EQ(nets.find("extra"), -1);
}

TEST_F(KnownNetworksTest, ReplaceWithInvalidCredentialsChangesNothing) {
    fill(2);
    EXPECT_EQ(nets.replace("net0", "extra", "short"), AddResult::Invalid);
    EXPECT_EQ(nets.find("net0"), 0);
}

TEST_F(KnownNetworksTest, ReplaceWithAlreadyKnownSsidJustUpdatesIt) {
    fill(3);
    EXPECT_EQ(nets.replace("net0", "net2", "newpass12"), AddResult::Updated);
    EXPECT_EQ(nets.find("net0"), 0);  // not displaced
    EXPECT_STREQ(nets.at(2).password, "newpass12");
}

TEST_F(KnownNetworksTest, ForgetRemovesAndCompacts) {
    fill(3);  // order: net0, net1, net2
    EXPECT_EQ(nets.forget("net1"), ForgetResult::Forgotten);
    ASSERT_EQ(nets.count(), 2);
    EXPECT_STREQ(nets.at(0).ssid, "net0");
    EXPECT_STREQ(nets.at(1).ssid, "net2");
    EXPECT_EQ(nets.forget("nope"), ForgetResult::NotFound);
}

TEST_F(KnownNetworksTest, RejectsInvalidCredentials) {
    EXPECT_EQ(nets.add("", "password"), AddResult::Invalid);
    EXPECT_EQ(nets.add("0123456789012345678901234567890123", "password"),
              AddResult::Invalid);                             // 34-byte SSID
    EXPECT_EQ(nets.add("home", "short"), AddResult::Invalid);  // < 8
    EXPECT_EQ(nets.add("home", std::string(65, 'a').c_str()),  // > 64
              AddResult::Invalid);
    EXPECT_EQ(nets.add("home", std::string(64, 'z').c_str()),  // 64 non-hex
              AddResult::Invalid);
    EXPECT_EQ(nets.count(), 0);
}

TEST_F(KnownNetworksTest, AcceptsOpenNetworkAndHexPsk) {
    EXPECT_EQ(nets.add("cafe", ""), AddResult::Added);
    EXPECT_EQ(nets.add("office", std::string(64, 'a').c_str()), AddResult::Added);
}

TEST_F(KnownNetworksTest, PersistsAcrossReload) {
    nets.add("home", "homepass1");
    nets.add("work", "workpass1");

    KnownNetworks reloaded;
    reloaded.load();
    ASSERT_EQ(reloaded.count(), 2);
    EXPECT_STREQ(reloaded.at(0).ssid, "home");
    EXPECT_STREQ(reloaded.at(1).password, "workpass1");
}

// Checks the stored record only: on a real device NVS may keep the old bytes in flash
// until the page is reclaimed.
TEST_F(KnownNetworksTest, ForgetRemovesPasswordFromStoredRecord) {
    nets.add("home", "homepass1");
    nets.add("work", "workpass1");
    nets.forget("home");
    nets.forget("work");
    const std::string& stored = mock_prefs_bytes.at("tlwifi/list");
    EXPECT_EQ(stored.find("homepass1"), std::string::npos);
    EXPECT_EQ(stored.find("workpass1"), std::string::npos);
}

TEST_F(KnownNetworksTest, ClearEmptiesAndPersists) {
    fill(3);
    EXPECT_TRUE(nets.clear());
    EXPECT_EQ(nets.count(), 0);
    KnownNetworks reloaded;
    reloaded.load();
    EXPECT_EQ(reloaded.count(), 0);
}

TEST_F(KnownNetworksTest, MissingPasswordNeverErasesASavedOne) {
    nets.add("home", "homepass1");
    EXPECT_EQ(nets.add("home", nullptr), AddResult::PasswordRequired);
    EXPECT_STREQ(nets.at(0).password, "homepass1");
    EXPECT_EQ(nets.add("home", ""), AddResult::Updated);  // explicitly open
    EXPECT_STREQ(nets.at(0).password, "");
}

TEST_F(KnownNetworksTest, MissingPasswordAddsNewNetworkAsOpen) {
    EXPECT_EQ(nets.add("cafe", nullptr), AddResult::Added);
    EXPECT_STREQ(nets.at(0).password, "");
}

TEST_F(KnownNetworksTest, FailedWritesReportAndChangeNothing) {
    fill(2);
    const std::string before = mock_prefs_bytes.at("tlwifi/list");

    mock_prefs_fail_writes = true;
    EXPECT_EQ(nets.add("extra", "extrapass"), AddResult::StorageFailed);
    EXPECT_EQ(nets.add("net0", "changedpass"), AddResult::StorageFailed);
    EXPECT_EQ(nets.replace("net0", "extra", "extrapass"), AddResult::StorageFailed);
    EXPECT_EQ(nets.forget("net0"), ForgetResult::StorageFailed);
    EXPECT_FALSE(nets.clear());

    ASSERT_EQ(nets.count(), 2);
    EXPECT_STREQ(nets.at(0).ssid, "net0");
    EXPECT_STREQ(nets.at(0).password, "password");
    EXPECT_EQ(mock_prefs_bytes.at("tlwifi/list"), before);

    mock_prefs_fail_writes = false;  // a retry is not skipped as "unchanged"
    EXPECT_EQ(nets.add("net0", "changedpass"), AddResult::Updated);
    KnownNetworks reloaded;
    reloaded.load();
    EXPECT_STREQ(reloaded.at(0).password, "changedpass");
}

TEST_F(KnownNetworksTest, FailedOpenReportsStorageFailure) {
    mock_prefs_fail_begin = true;
    EXPECT_EQ(nets.add("home", "homepass1"), AddResult::StorageFailed);
    EXPECT_EQ(nets.count(), 0);
}

TEST_F(KnownNetworksTest, StoresTheWholeListAsOneRecord) {
    fill(3);
    nets.forget("net0");
    EXPECT_EQ(mock_prefs_bytes.size(), 1u);
    EXPECT_TRUE(mock_prefs_store.empty());
    EXPECT_TRUE(mock_prefs_strings.empty());
}

// Stored layout: version byte, count byte, then 33 + 65 bytes per network.
TEST_F(KnownNetworksTest, LoadRejectsAnUnusableRecord) {
    fill(2);
    const std::string good = mock_prefs_bytes.at("tlwifi/list");
    std::string badVersion = good;
    badVersion[0]          = 99;
    std::string badCount   = good;
    badCount[1]            = MAX_KNOWN_NETWORKS + 1;

    for (const std::string& bad : {good.substr(0, good.size() - 1), badVersion, badCount}) {
        mock_prefs_bytes["tlwifi/list"] = bad;
        KnownNetworks reloaded;
        reloaded.load();
        EXPECT_EQ(reloaded.count(), 0);
    }
}

TEST_F(KnownNetworksTest, LoadDropsMalformedEntries) {
    fill(3);
    std::string& stored = mock_prefs_bytes.at("tlwifi/list");
    stored[2]           = '\0';                             // net0: empty SSID
    stored.replace(2 + 98 + 33, 65, std::string(65, 'a'));  // net1: password not terminated
    KnownNetworks reloaded;
    reloaded.load();
    ASSERT_EQ(reloaded.count(), 1);
    EXPECT_STREQ(reloaded.at(0).ssid, "net2");
}

TEST_F(KnownNetworksTest, WasStoredTellsForgottenFromNeverSaved) {
    nets.load();
    EXPECT_FALSE(nets.wasStored());  // new device

    nets.add("home", "homepass1");
    nets.forget("home");
    KnownNetworks reloaded;
    reloaded.load();
    EXPECT_EQ(reloaded.count(), 0);
    EXPECT_TRUE(reloaded.wasStored());
}

// ---- Conversion from older firmware (one key per field) ----

namespace {
void storeLegacy(int count) {
    Preferences prefs;
    prefs.begin("tlwifi");
    prefs.putUChar("count", static_cast<uint8_t>(count));
    for (int i = 0; i < count; i++) {
        const std::string n = std::to_string(i);
        prefs.putString(("s" + n).c_str(), ("old" + n).c_str());
        prefs.putString(("p" + n).c_str(), ("oldpass0" + n).c_str());
    }
}
}  // namespace

TEST_F(KnownNetworksTest, ConvertsLegacyListAndRemovesOldKeys) {
    storeLegacy(MAX_KNOWN_NETWORKS);
    nets.load();
    ASSERT_EQ(nets.count(), MAX_KNOWN_NETWORKS);
    EXPECT_STREQ(nets.at(4).ssid, "old4");
    EXPECT_STREQ(nets.at(4).password, "oldpass04");
    EXPECT_TRUE(mock_prefs_store.empty());
    EXPECT_TRUE(mock_prefs_strings.empty());

    KnownNetworks reloaded;
    reloaded.load();
    EXPECT_EQ(reloaded.count(), MAX_KNOWN_NETWORKS);
}

TEST_F(KnownNetworksTest, LegacyEntryWithoutPasswordKeyIsNotTreatedAsOpen) {
    storeLegacy(2);
    mock_prefs_strings.erase("tlwifi/p0");
    mock_prefs_strings["tlwifi/p1"] = "";  // a real open network
    nets.load();
    ASSERT_EQ(nets.count(), 1);
    EXPECT_STREQ(nets.at(0).ssid, "old1");
    EXPECT_STREQ(nets.at(0).password, "");
}

TEST_F(KnownNetworksTest, FailedConversionKeepsLegacyKeysAndStillLoads) {
    storeLegacy(2);
    mock_prefs_fail_writes = true;
    nets.load();
    EXPECT_EQ(nets.count(), 2);
    EXPECT_EQ(mock_prefs_strings.size(), 4u);
    EXPECT_TRUE(mock_prefs_bytes.empty());

    mock_prefs_fail_writes = false;
    KnownNetworks reloaded;
    reloaded.load();
    EXPECT_EQ(reloaded.count(), 2);
    EXPECT_TRUE(mock_prefs_strings.empty());
}

TEST_F(KnownNetworksTest, LeftoverLegacyKeysNeverOverrideTheNewList) {
    nets.add("home", "homepass1");
    storeLegacy(2);
    KnownNetworks reloaded;
    reloaded.load();
    ASSERT_EQ(reloaded.count(), 1);
    EXPECT_STREQ(reloaded.at(0).ssid, "home");
    EXPECT_TRUE(mock_prefs_strings.empty());
}

TEST_F(KnownNetworksTest, EmptyLegacyListCountsAsStored) {
    storeLegacy(0);
    nets.load();
    EXPECT_EQ(nets.count(), 0);
    EXPECT_TRUE(nets.wasStored());
}
