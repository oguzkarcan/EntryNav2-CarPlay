// Unit tests for wireless Wi-Fi U-APSD withdrawal, hostapd config, and wireless video frame pacer.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/ap_uapsd.hpp"
#include "carplay/platform/evo_video.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/wifi_ap.hpp"
#include "test_support.hpp"

#ifndef _WIN32
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <string>
#include <vector>

namespace plat = carplay::platform;

namespace {

struct FakeHostapdCli {
    bool set_ok;
    std::string sta_reply;
    bool reload_ok;
    std::vector<std::string> calls;

    FakeHostapdCli() : set_ok(true), sta_reply(""), reload_ok(true), calls() {}

    bool operator()(const std::vector<std::string>& args, std::string& reply_out) {
        if (!args.empty()) {
            calls.push_back(args[0]);
        }
        if (!args.empty() && args[0] == "set") {
            reply_out = set_ok ? "OK\n" : "FAIL\n";
            return true;
        }
        if (!args.empty() && args[0] == "all_sta") {
            reply_out = sta_reply;
            return true;
        }
        if (!args.empty() && args[0] == "raw") {
            reply_out = reload_ok ? "OK\n" : "FAIL\n";
            return true;
        }
        return false;
    }
};

struct CliRef {
    FakeHostapdCli* cli;
    bool operator()(const std::vector<std::string>& args, std::string& reply_out) const {
        return (*cli)(args, reply_out);
    }
};

}  // namespace

TEST_CASE(uapsdWithdrawOutcomes) {
    // 1. No station present, not yet reloaded -> set uapsd + set ieee80211n + all_sta + raw RELOAD.
    {
        FakeHostapdCli cli;
        CliRef ref = {&cli};
        CHECK_EQ(static_cast<int>(plat::kUapsdWithdrawnAndReloaded),
                 static_cast<int>(plat::withdrawHostapdUapsd(ref, false, true)));
        REQUIRE(cli.calls.size() == 4U);
        CHECK_EQ(std::string("set"), cli.calls[0]);
        CHECK_EQ(std::string("set"), cli.calls[1]);
        CHECK_EQ(std::string("all_sta"), cli.calls[2]);
        CHECK_EQ(std::string("raw"), cli.calls[3]);
    }
    // 2. Beacon already rebuilt -> only both set calls.
    {
        FakeHostapdCli cli;
        CliRef ref = {&cli};
        CHECK_EQ(static_cast<int>(plat::kUapsdAlreadyReloaded),
                 static_cast<int>(plat::withdrawHostapdUapsd(ref, true, true)));
        REQUIRE(cli.calls.size() == 2U);
    }
    // 3a. Station connected with known hostapd start -> rebuild once so auto-joined phone rejoins cleanly.
    {
        FakeHostapdCli cli;
        cli.sta_reply = "aa:bb:cc:dd:ee:ff\nflags=[ASSOC]\n";
        CliRef ref = {&cli};
        CHECK_EQ(static_cast<int>(plat::kUapsdRejoined),
                 static_cast<int>(plat::withdrawHostapdUapsd(ref, false, true)));
        REQUIRE(cli.calls.size() == 4U);
    }
    // 3b. Station connected with unknown hostapd start -> skip RELOAD so we never disconnect repeatedly.
    {
        FakeHostapdCli cli;
        cli.sta_reply = "aa:bb:cc:dd:ee:ff\nflags=[ASSOC]\n";
        CliRef ref = {&cli};
        CHECK_EQ(static_cast<int>(plat::kUapsdSetOnlyStationPresent),
                 static_cast<int>(plat::withdrawHostapdUapsd(ref, false, false)));
        REQUIRE(cli.calls.size() == 3U);
    }
    // 4. RELOAD refused.
    {
        FakeHostapdCli cli;
        cli.reload_ok = false;
        CliRef ref = {&cli};
        CHECK_EQ(static_cast<int>(plat::kUapsdReloadRefused),
                 static_cast<int>(plat::withdrawHostapdUapsd(ref, false, true)));
    }
    // 5. set refused.
    {
        FakeHostapdCli cli;
        cli.set_ok = false;
        CliRef ref = {&cli};
        CHECK_EQ(static_cast<int>(plat::kUapsdSetRefused),
                 static_cast<int>(plat::withdrawHostapdUapsd(ref, false, true)));
        REQUIRE(cli.calls.size() == 1U);
    }
}

TEST_CASE(hostapdSocketIdEqualityAndPersistence) {
    plat::HostapdSocketId a;
    plat::HostapdSocketId b;
    CHECK(!a.equals(b));
    a.dev = 10ULL;
    a.ino = 42ULL;
    a.valid = true;
    b = a;
    CHECK(a.equals(b));
    const std::string formatted = plat::formatHostapdSocketId(a);
    plat::HostapdSocketId parsed;
    CHECK(plat::parseHostapdSocketId(formatted, parsed));
    CHECK(parsed.equals(a));
    CHECK(!plat::parseHostapdSocketId("garbage", parsed));
    b.ino = 43ULL;
    CHECK(!a.equals(b));
}

TEST_CASE(countHtStationsFromDebugfsTree) {
#ifndef _WIN32
    char tmpl[] = "/tmp/cp_ht_sta_XXXXXX";
    char* root_raw = mkdtemp(tmpl);
    REQUIRE(root_raw != NULL);
    const std::string root(root_raw);
    const std::string phy = root + "/phy0";
    const std::string netdev = phy + "/netdev:wlan0";
    const std::string stas = netdev + "/stations";
    const std::string sta1 = stas + "/aa:bb:cc:dd:ee:01";
    const std::string sta2 = stas + "/aa:bb:cc:dd:ee:02";
    mkdir(phy.c_str(), 0755);
    mkdir(netdev.c_str(), 0755);
    mkdir(stas.c_str(), 0755);
    mkdir(sta1.c_str(), 0755);
    mkdir(sta2.c_str(), 0755);

    const std::string ht_yes = "ht supported\ncap: 0x012c\n";
    const std::string ht_no = "ht not supported\n";
    plat::writeFileAtomic(sta1 + "/ht_capa",
                          reinterpret_cast<const uint8_t*>(ht_yes.data()), ht_yes.size());
    plat::writeFileAtomic(sta2 + "/ht_capa",
                          reinterpret_cast<const uint8_t*>(ht_no.data()), ht_no.size());

    CHECK_EQ(1, plat::countHtStations(root, "wlan0"));
    CHECK_EQ(-1, plat::countHtStations(root + "/nonexistent", "wlan0"));

    plat::removeFile(sta1 + "/ht_capa");
    plat::removeFile(sta2 + "/ht_capa");
    rmdir(sta1.c_str());
    rmdir(sta2.c_str());
    rmdir(stas.c_str());
    rmdir(netdev.c_str());
    rmdir(phy.c_str());
    rmdir(root.c_str());
#endif
}

TEST_CASE(wirelessFramePacerBehavior) {
    plat::WirelessFramePacer pacer;
    CHECK_EQ(0U, pacer.intervalMs());
    CHECK_EQ(0U, pacer.waitBeforeFrameMs(1000U, false));

    pacer.setIntervalMs(plat::WirelessFramePacer::kDefaultIntervalMs);
    CHECK_EQ(25U, pacer.intervalMs());
    CHECK_EQ(0U, pacer.waitBeforeFrameMs(1000U, false));
    pacer.noteSubmitted(1000U);

    // Back-to-back non-IDR frame waits remaining ms; IDR never waits.
    CHECK_EQ(20U, pacer.waitBeforeFrameMs(1005U, false));
    CHECK_EQ(0U, pacer.waitBeforeFrameMs(1005U, true));
    CHECK_EQ(0U, pacer.waitBeforeFrameMs(1025U, false));
    CHECK_EQ(0U, pacer.waitBeforeFrameMs(1050U, false));

    // Wrap-around safe across uint32_t boundary.
    pacer.noteSubmitted(0xFFFFFFF8U);
    CHECK_EQ(13U, pacer.waitBeforeFrameMs(0x00000004U, false));
    CHECK_EQ(0U, pacer.waitBeforeFrameMs(0x00000020U, false));
}

TEST_CASE(hostapdConfigDisablesUapsdWhenHtEnabled) {
    plat::WifiApConfig cfg;
    cfg.interface_name = "uap0";
    cfg.channel = 36U;
    cfg.band = plat::kWifiBand5GHz;
    cfg.ieee80211n = true;
    plat::WifiCredentials creds;
    creds.ssid = "CarPlay-Test";
    creds.passphrase = "testpass1234";
    creds.channel = 36U;
    std::string text;
    REQUIRE(plat::generateHostapdConfig(cfg, creds, text));
    CHECK(text.find("uapsd_advertisement_enabled=0") != std::string::npos);
}

int main() {
    return test_support::runAll("test_wireless_hardening");
}
