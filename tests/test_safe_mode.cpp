#include "carplay/platform/log.hpp"
#include "test_support.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/safe_mode.hpp"
#include "carplay/platform/speakers_setting.hpp"

namespace {

namespace plat = carplay::platform;

std::string g_argv0_exe;

std::string makeTempDir(const char* prefix) {
#ifndef _WIN32
    char tmpl[128];
    snprintf(tmpl, sizeof(tmpl), "/tmp/%s_XXXXXX", prefix ? prefix : "safe_mode_test");
    char* d = mkdtemp(tmpl);
    return d ? std::string(d) : std::string("/tmp/safe_mode_fallback");
#else
    (void)prefix;
    return "build/safe_mode_tmp";
#endif
}

void removeTempDir(const std::string& dir) {
    if (dir.empty()) {
        return;
    }
#ifndef _WIN32
    std::vector<std::string> args;
    args.push_back("-rf");
    args.push_back(dir);
    std::string out;
    plat::runCommand("rm", args, out, 5000);
#endif
}

std::string siblingDaemonPath() {
    if (!g_argv0_exe.empty()) {
        const size_t slash = g_argv0_exe.find_last_of('/');
        if (slash != std::string::npos) {
            return g_argv0_exe.substr(0, slash + 1U) + "carplayd";
        }
    }
    return "build/host/carplayd";
}

TEST_CASE(safeModeConfigMissingUsesDisabledDefaults) {
    const std::string dir = makeTempDir("cfg_missing");
    plat::DaemonFileConfig cfg;
    std::string err;
    CHECK(plat::loadDaemonConfigFile(plat::joinPath(dir, "carplay.conf"), cfg, err));
    CHECK(!cfg.loaded_from_file);
    CHECK(cfg.enabled);
    CHECK(!cfg.wireless);
    CHECK(!cfg.wired);
    CHECK(!cfg.detach_usbfs_driver);

    plat::CarPlayDaemonConfig dcfg;
    dcfg.enable_wireless = true;
    dcfg.enable_wired = true;
    plat::applyDaemonFileConfig(cfg, dcfg);
    CHECK(!dcfg.enable_wireless);
    CHECK(!dcfg.enable_wired);
    CHECK(!dcfg.connectivity_config.enable_wireless);
    CHECK(!dcfg.connectivity_config.enable_wired);
    CHECK(!dcfg.connectivity_config.usb_host_config.detach_usbfs_driver);
    // Visit 6: the sysfs SET_CONFIGURATION fallback is OFF by default (it fed the re-add storm);
    // the udev revert-rule hold flag is on by default. Stability window 750 ms.
    CHECK(!cfg.usb_sysfs_config_fallback);
    CHECK(!dcfg.connectivity_config.usb_host_config.sysfs_config_fallback);
    CHECK(cfg.usb_cfg_hold);
    CHECK_EQ(std::string(plat::contract::kUsbCfgHoldFile),
             dcfg.connectivity_config.usb_bridge_config.usbcfg_hold_path);
    CHECK_EQ(750U, dcfg.connectivity_config.usb_host_config.config_stable_ms);
    CHECK(!dcfg.mfi_i2c_config.enabled);
    // Visit 7: the carplay0 ip6tables ACCEPT hole is on by default (acts only when wired=1).
    CHECK(cfg.wired_firewall);
    CHECK(!cfg.wired_firewall_ipv4);
    CHECK(cfg.wired_firewall_ip6tables.empty());
    CHECK(dcfg.connectivity_config.wired_firewall_config.enabled);
    CHECK(dcfg.connectivity_config.wired_firewall_config.ipv6);
    CHECK(!dcfg.connectivity_config.wired_firewall_config.ipv4);
    CHECK(dcfg.connectivity_config.wired_firewall_config.ip6tables_path.empty());
    removeTempDir(dir);
}

TEST_CASE(safeModeConfigValidAndInvalidParsing) {
    const std::string dir = makeTempDir("cfg_parse");
    const std::string path = plat::joinPath(dir, "carplay.conf");

    const std::string valid =
        "# comment\n"
        "enabled = true\n"
        "wireless = 0 # disabled\n"
        "wired = 1\n"
        "detach_usbfs_driver = false\n"
        "port = 7001\n"
        "width = 1280\n"
        "height = 480\n"
        "usb_port = 3-1\n"
        "mfi_i2c = /dev/i2c-0:0x10\n"
        "crash_guard_max = 4\n"
        "crash_guard_window_sec = 90\n"
        "crash_guard_stable_sec = 60\n"
        "usb_sysfs_config_fallback = 1\n"
        "usb_cfg_hold = 0\n"
        "usb_config_stable_ms = 1200\n"
        "wired_firewall = 0\n"
        "wired_firewall_ipv4 = 1\n"
        "wired_firewall_ip6tables = /usr/sbin/ip6tables\n";
    REQUIRE(plat::writeFileAtomic(
        path, reinterpret_cast<const uint8_t*>(valid.data()), valid.size()));

    plat::DaemonFileConfig cfg;
    std::string err;
    CHECK(plat::loadDaemonConfigFile(path, cfg, err));
    CHECK(cfg.loaded_from_file);
    CHECK(cfg.enabled);
    CHECK(!cfg.wireless);
    CHECK(cfg.wired);
    CHECK(!cfg.detach_usbfs_driver);
    CHECK(cfg.has_control_port);
    CHECK_EQ(7001U, static_cast<unsigned>(cfg.control_port));
    CHECK_EQ(1280U, cfg.width);
    CHECK_EQ(480U, cfg.height);
    CHECK_EQ(std::string("3-1"), cfg.usb_port);
    CHECK(cfg.mfi_i2c_config.enabled);
    CHECK_EQ(std::string("/dev/i2c-0"), cfg.mfi_i2c_config.device_path);
    CHECK_EQ(0x10U, static_cast<unsigned>(cfg.mfi_i2c_config.address7));
    CHECK_EQ(4, cfg.crash_guard_max);
    CHECK_EQ(90, static_cast<int>(cfg.crash_guard_window_sec));
    CHECK_EQ(60, static_cast<int>(cfg.crash_guard_stable_sec));
    CHECK(cfg.usb_sysfs_config_fallback);
    CHECK(!cfg.usb_cfg_hold);
    CHECK_EQ(1200U, cfg.usb_config_stable_ms);
    {
        plat::CarPlayDaemonConfig dcfg;
        plat::applyDaemonFileConfig(cfg, dcfg);
        CHECK(dcfg.connectivity_config.usb_host_config.sysfs_config_fallback);
        CHECK(dcfg.connectivity_config.usb_bridge_config.usbcfg_hold_path.empty());
        CHECK_EQ(1200U, dcfg.connectivity_config.usb_host_config.config_stable_ms);
        CHECK(!dcfg.connectivity_config.wired_firewall_config.enabled);
        CHECK(dcfg.connectivity_config.wired_firewall_config.ipv4);
        CHECK_EQ(std::string("/usr/sbin/ip6tables"),
                 dcfg.connectivity_config.wired_firewall_config.ip6tables_path);
    }
    CHECK(!cfg.wired_firewall);
    CHECK(cfg.wired_firewall_ipv4);

    plat::CarPlayDaemonConfig dcfg;
    plat::applyDaemonFileConfig(cfg, dcfg);
    CHECK(!dcfg.enable_wireless);
    CHECK(dcfg.enable_wired);
    CHECK_EQ(7001U, static_cast<unsigned>(dcfg.control_port));
    CHECK_EQ(std::string("3-1"), dcfg.connectivity_config.usb_host_config.usb_port_filter);
    CHECK(dcfg.mfi_i2c_config.enabled);
    CHECK_EQ(std::string("/dev/i2c-0"), dcfg.mfi_i2c_config.device_path);
    CHECK_EQ(0x10U, static_cast<unsigned>(dcfg.mfi_i2c_config.address7));

    // Empty mfi_i2c= explicitly leaves MFi disabled
    const std::string empty_mfi = "mfi_i2c=\n";
    REQUIRE(plat::writeFileAtomic(
        path, reinterpret_cast<const uint8_t*>(empty_mfi.data()), empty_mfi.size()));
    CHECK(plat::loadDaemonConfigFile(path, cfg, err));
    CHECK(!cfg.mfi_i2c_config.enabled);

    const char* bad_cases[] = {
        "wireless=maybe\n",
        "port=99999\n",
        "usb_port=../evil\n",
        "mfi_i2c=/dev/i2c-0:0x99\n",
        "mfi_i2c=/dev/i2c-0:\n",
        "unknown_key=1\n",
        "usb_sysfs_config_fallback=perhaps\n",
        "usb_cfg_hold=2\n",
        "usb_config_stable_ms=9000\n",
        "wired_firewall=sometimes\n",
        "wired_firewall_ipv4=2\n",
        "wired_firewall_ip6tables=ip6tables\n",
        "wired_firewall_ip6tables=/usr/sbin/ip6tables;reboot\n",
        "wired_firewall_ip6tables=/usr/../sbin/ip6tables\n",
        "no_equals_sign\n"
    };
    for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); ++i) {
        const std::string bad(bad_cases[i]);
        REQUIRE(plat::writeFileAtomic(
            path, reinterpret_cast<const uint8_t*>(bad.data()), bad.size()));
        CHECK(!plat::loadDaemonConfigFile(path, cfg, err));
        CHECK(!err.empty());
    }

    removeTempDir(dir);
}

// Issue #84: a setting of an older test version stayed in carplay.conf and CarPlay did not start again.
TEST_CASE(settingsOfTestVersionsAreIgnored) {
    const std::string dir = makeTempDir("cfg_retired");
    const std::string path = plat::joinPath(dir, "carplay.conf");
    const std::string text =
        "wired=1\ncluster_title=1\nwifi_backend=usb\nwifi_interface=wlan0\nwifi_channel=36\n"
        "wifi_country=TR\nwifi_dhcp=1\nvoice_key_idrive=1\nport=7001\n";
    REQUIRE(plat::writeFileAtomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    plat::DaemonFileConfig cfg;
    std::string err;
    CHECK(plat::loadDaemonConfigFile(path, cfg, err));
    CHECK_EQ(std::string(), err);
    CHECK(cfg.wired);
    CHECK_EQ(7001U, static_cast<unsigned>(cfg.control_port));
    removeTempDir(dir);
}

TEST_CASE(safeModeKillSwitchCheck) {
    const std::string dir = makeTempDir("killswitch");
    const std::string ks = plat::joinPath(dir, "killswitch");
    const std::string dis = plat::joinPath(dir, "app.disable");
    std::vector<std::string> paths;
    paths.push_back(ks);
    paths.push_back(dis);

    std::string matched;
    CHECK(!plat::checkKillSwitch(paths, matched));
    CHECK(matched.empty());

    REQUIRE(plat::writeFileAtomic(ks, NULL, 0U));
    CHECK(plat::checkKillSwitch(paths, matched));
    CHECK_EQ(ks, matched);

    plat::removeFile(ks);
    REQUIRE(plat::writeFileAtomic(dis, NULL, 0U));
    CHECK(plat::checkKillSwitch(paths, matched));
    CHECK_EQ(dis, matched);

    removeTempDir(dir);
}

TEST_CASE(safeModeCrashLoopGuardLifecycle) {
    const std::string dir = makeTempDir("crash_guard");
    plat::CrashLoopGuardConfig gcfg;
    gcfg.guard_file = plat::joinPath(dir, "crash-guard");
    gcfg.disabled_file = plat::joinPath(dir, "disabled-until-reboot");
    gcfg.max_rapid_restarts = 3;
    gcfg.window_sec = 120;
    gcfg.stable_sec = 120;

    std::string reason;
    {
        plat::CrashLoopGuard g(gcfg);
        CHECK(g.enterStartup(100, reason));
        CHECK(g.enterStartup(110, reason));
        CHECK(g.enterStartup(120, reason));
        // 4th rapid start within 120s trips guard & creates disabled-until-reboot marker
        CHECK(!g.enterStartup(130, reason));
        CHECK(reason.find("disabled until reboot") != std::string::npos);
        CHECK(plat::pathExists(gcfg.disabled_file));
    }

    // Subsequent start even later in same boot remains disabled
    {
        plat::CrashLoopGuard g(gcfg);
        CHECK(!g.enterStartup(500, reason));
        CHECK(reason.find("disabled until reboot") != std::string::npos);
    }

    // Simulated reboot (monotonic clock resets < recorded timestamp) clears stale guard
    {
        plat::CrashLoopGuard g(gcfg);
        CHECK(g.enterStartup(5, reason));
        CHECK(!plat::pathExists(gcfg.disabled_file));
        CHECK(!g.markStable(50));
        CHECK(g.markStable(130));
        CHECK(!plat::pathExists(gcfg.guard_file));
    }

    // Clean exit clears rapid-restart history so N clean restarts never trip
    {
        plat::CrashLoopGuard g(gcfg);
        for (int i = 0; i < 6; ++i) {
            CHECK(g.enterStartup(200 + i, reason));
            CHECK(g.clearOnCleanExit());
        }
    }

    removeTempDir(dir);
}

/// What a freshly started carplayd says about its connection, with carplay.conf and the menu as given.
/// The state file cannot be written, so it ends by itself before it touches Bluetooth or USB.
std::string startOutput(const std::string& conf, bool usb_ticked, const char* extra_arg) {
    const std::string dir = makeTempDir("daemon_menu");
    const std::string conf_path = plat::joinPath(dir, "carplay.conf");
    std::string text;
    if (plat::writeFileAtomic(conf_path, reinterpret_cast<const uint8_t*>(conf.data()), conf.size()) &&
        (!usb_ticked || plat::writeFileAtomic(plat::joinPath(dir, "usb"), NULL, 0U))) {
        std::vector<std::string> args;
        const char* const fixed[] = {"--no-video", "--no-audio", "--no-input", "--no-control",
                                     "--no-ilm-size", "--state-file", "/dev/null/no/state"};
        args.push_back("--data-dir");
        args.push_back(dir);
        args.push_back("--runtime-dir");
        args.push_back(dir);
        args.push_back("--config");
        args.push_back(conf_path);
        args.insert(args.end(), fixed, fixed + sizeof(fixed) / sizeof(fixed[0]));
        if (extra_arg != NULL) {
            args.push_back(extra_arg);
        }
        std::string out;
        plat::CommandReport rep;
        plat::runCommand(siblingDaemonPath(), args, out, 2000, &rep);
        text = rep.text;
    }
    removeTempDir(dir);
    return text;
}

// "USB cable instead of wireless" unticked has to mean wireless, without an edit of carplay.conf over
// SSH. The default coprocessor is only used when a connection is on, so its line shows that one is.
TEST_CASE(menuAloneSwitchesWirelessOn) {
#ifdef _WIN32
    return;
#else
    const std::string on = "CarPlay: mfi_i2c not configured, using default";
    const std::string by_menu = "wireless CarPlay is on";
    const std::string installed = "enabled=1\nwireless=0\nwired=0\n";  // as install.sh writes it

    std::string text = startOutput(installed, false, NULL);
    CHECK(text.find(on) != std::string::npos);
    CHECK(text.find(by_menu) != std::string::npos);
    text = startOutput("", false, NULL);
    CHECK(text.find(on) != std::string::npos);
    CHECK(text.find(by_menu) != std::string::npos);

    // Ticked: the cable, and only that.
    text = startOutput(installed, true, NULL);
    CHECK(text.find("forcing wired=1 wireless=0") != std::string::npos);
    CHECK(text.find(by_menu) == std::string::npos);
    // The cable switched on in carplay.conf stays the cable.
    text = startOutput("wireless=0\nwired=1\n", false, NULL);
    CHECK(text.find(on) != std::string::npos);
    CHECK(text.find(by_menu) == std::string::npos);
    // The command line has the last word.
    text = startOutput(installed, false, "--no-wireless");
    CHECK(!text.empty());
    CHECK(text.find(on) == std::string::npos);
    CHECK(text.find(by_menu) == std::string::npos);
#endif
}

TEST_CASE(safeModeDaemonBinaryKillSwitchAndCrashGuard) {
#ifdef _WIN32
    return;
#else
    const std::string daemon_bin = siblingDaemonPath();
    const std::string dir = makeTempDir("daemon_safe");
    const std::string data_dir = plat::joinPath(dir, "data");
    const std::string rt_dir = plat::joinPath(dir, "rt");
    REQUIRE(plat::ensurePrivateDirectory(data_dir));
    REQUIRE(plat::ensurePrivateDirectory(rt_dir));

    // 1. Kill switch file inhibits carplayd immediately with exit code 78
    const std::string ks_file = plat::joinPath(data_dir, "killswitch");
    REQUIRE(plat::writeFileAtomic(ks_file, NULL, 0U));
    {
        std::vector<std::string> args;
        args.push_back("--data-dir");
        args.push_back(data_dir);
        args.push_back("--runtime-dir");
        args.push_back(rt_dir);
        args.push_back("--no-control");
        std::string out;
        plat::CommandReport rep;
        CHECK(!plat::runCommand(daemon_bin, args, out, 5000, &rep));
        CHECK_EQ(78, rep.exit_code);
        CHECK(rep.text.find("kill switch") != std::string::npos);
    }
    plat::removeFile(ks_file);

    // 2. Repeated rapid startup failures (invalid state-file under /dev/null -> bind/start or
    //    unusable data dir) trip crash-loop guard after 3 failures (4th exits 75 immediately).
    const std::string bad_data = "/dev/null/impossible_carplay_data";
    const std::string bad_conf = plat::joinPath(dir, "carplay.conf");
    const std::string conf_txt = "crash_guard_max=2\ncrash_guard_window_sec=120\n";
    REQUIRE(plat::writeFileAtomic(
        bad_conf, reinterpret_cast<const uint8_t*>(conf_txt.data()), conf_txt.size()));

    std::vector<std::string> fail_args;
    fail_args.push_back("--data-dir");
    fail_args.push_back(bad_data);
    fail_args.push_back("--config");
    fail_args.push_back(bad_conf);
    fail_args.push_back("--runtime-dir");
    fail_args.push_back(rt_dir);
    fail_args.push_back("--no-video");
    fail_args.push_back("--no-audio");
    fail_args.push_back("--no-input");
    fail_args.push_back("--no-control");
    fail_args.push_back("--no-ilm-size");

    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string out;
        plat::CommandReport rep;
        CHECK(!plat::runCommand(daemon_bin, fail_args, out, 5000, &rep));
        CHECK_EQ(1, rep.exit_code);
    }
    {
        std::string out;
        plat::CommandReport rep;
        CHECK(!plat::runCommand(daemon_bin, fail_args, out, 5000, &rep));
        CHECK_EQ(75, rep.exit_code);
        CHECK(rep.text.find("crash-loop guard") != std::string::npos);
    }

    removeTempDir(dir);
#endif
}

TEST_CASE(parsesDdpHandoffAndRestoreKeys) {
    const std::string dir = makeTempDir("safe_mode_ddp");
    const std::string conf = plat::joinPath(dir, "carplay.conf");

    {
        const std::string txt =
            "enabled=1\n"
            "mfi_i2c=/dev/i2c-0:0x10\n"
            "ddp_handoff=1\n"
            "ddp_restore=none\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));

        plat::DaemonFileConfig fcfg;
        std::string err;
        REQUIRE(plat::loadDaemonConfigFile(conf, fcfg, err));
        CHECK(fcfg.ddp_handoff);
        CHECK_EQ(static_cast<int>(plat::kDdpRestoreNone), static_cast<int>(fcfg.ddp_restore));

        plat::CarPlayDaemonConfig dcfg;
        plat::applyDaemonFileConfig(fcfg, dcfg);
        CHECK(dcfg.ddp_handoff_config.enabled);
        CHECK_EQ(static_cast<int>(plat::kDdpRestoreNone),
                 static_cast<int>(dcfg.ddp_handoff_config.restore_mode));
        CHECK_EQ(std::string("/dev/i2c-0"), dcfg.ddp_handoff_config.i2c_device_path);
    }

    {
        const std::string bad_txt = "ddp_restore=restart\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(bad_txt.data()), bad_txt.size()));
        plat::DaemonFileConfig fcfg;
        std::string err;
        CHECK(!plat::loadDaemonConfigFile(conf, fcfg, err));
        CHECK(err.find("ddp_restore") != std::string::npos);
    }

    removeTempDir(dir);
}

TEST_CASE(carPlayEnablesDefaultMfiUnlessConfigured) {
    const std::string dir = makeTempDir("safe_mode_wired_mfi");
    const std::string conf = plat::joinPath(dir, "carplay.conf");

    struct Case {
        const char* txt;
        bool cli_set;
        bool expect_applied;
        bool expect_enabled;
    };
    const Case cases[] = {
        // install.sh layout: commented-out line -> default applies for wired
        {"enabled=1\nwired=1\n# mfi_i2c=/dev/i2c-0:0x10\n", false, true, true},
        // explicit empty value is an opt-out
        {"enabled=1\nwired=1\nmfi_i2c=\n", false, false, false},
        // explicit value wins, nothing to apply
        {"enabled=1\nwired=1\nmfi_i2c=/dev/i2c-1:0x11\n", false, false, true},
        // wireless-only needs the coprocessor too
        {"enabled=1\nwired=0\nwireless=1\n", false, true, true},
        // ... with the same opt-outs
        {"enabled=1\nwired=0\nwireless=1\nmfi_i2c=\n", false, false, false},
        {"enabled=1\nwired=0\nwireless=1\n", true, false, false},
        // neither wired nor wireless: no default
        {"enabled=1\nwired=0\nwireless=0\n", false, false, false},
        // CLI --no-mfi-i2c / --mfi-i2c already decided
        {"enabled=1\nwired=1\n", true, false, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const std::string txt(cases[i].txt);
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));
        plat::DaemonFileConfig fcfg;
        std::string err;
        REQUIRE(plat::loadDaemonConfigFile(conf, fcfg, err));
        plat::CarPlayDaemonConfig dcfg;
        plat::applyDaemonFileConfig(fcfg, dcfg);
        const bool applied = plat::applyMfiDefault(fcfg.mfi_i2c_set, cases[i].cli_set, dcfg);
        CHECK_EQ(cases[i].expect_applied, applied);
        CHECK_EQ(cases[i].expect_enabled, dcfg.mfi_i2c_config.enabled);
        if (applied) {
            CHECK_EQ(std::string("/dev/i2c-0"), dcfg.mfi_i2c_config.device_path);
            CHECK_EQ(0x10, static_cast<int>(dcfg.mfi_i2c_config.address7));
            CHECK_EQ(std::string("/dev/i2c-0"), dcfg.ddp_handoff_config.i2c_device_path);
            CHECK(!dcfg.ddp_handoff_config.enabled);
        }
    }

    // iDrive USB checkbox: wired forced on after file config, default still applies
    {
        const std::string txt = "enabled=1\nwired=0\nwireless=1\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));
        plat::DaemonFileConfig fcfg;
        std::string err;
        REQUIRE(plat::loadDaemonConfigFile(conf, fcfg, err));
        plat::CarPlayDaemonConfig dcfg;
        plat::applyDaemonFileConfig(fcfg, dcfg);
        dcfg.enable_wired = true;
        dcfg.enable_wireless = false;
        CHECK(plat::applyMfiDefault(fcfg.mfi_i2c_set, false, dcfg));
        CHECK(dcfg.mfi_i2c_config.enabled);
    }

    removeTempDir(dir);
}

TEST_CASE(parsesLogLevelKey) {
    const std::string dir = makeTempDir("safe_mode_loglevel");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    const char* vals[] = {"debug", "info", "warn"};
    const int expect[] = {3, 2, 1};
    for (int i = 0; i < 3; ++i) {
        const std::string txt = std::string("log_level=") + vals[i] + "\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));
        plat::DaemonFileConfig fcfg;
        std::string err;
        REQUIRE(plat::loadDaemonConfigFile(conf, fcfg, err));
        CHECK_EQ(expect[i], fcfg.log_level);
    }
    plat::DaemonFileConfig defaults;
    CHECK_EQ(static_cast<int>(plat::kLogInfo), defaults.log_level);
    const std::string bad = "log_level=verbose\n";
    REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(bad.data()), bad.size()));
    plat::DaemonFileConfig fcfg;
    std::string err;
    CHECK(!plat::loadDaemonConfigFile(conf, fcfg, err));
    CHECK(err.find("log_level") != std::string::npos);
    removeTempDir(dir);
}

TEST_CASE(musicReturnIsOffByDefault) {
    const std::string dir = makeTempDir("safe_mode_music");
    REQUIRE(!dir.empty());
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    const struct { const char* text; bool ok; bool music; } cases[] = {
        {"wireless=1\n", true, false},
        {"wireless=1\nbt_music_return=1\n", true, true},
        {"bt_music_return=x\n", false, false}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(cases[i].text),
                                      strlen(cases[i].text)));
        plat::DaemonFileConfig f;
        std::string err;
        CHECK_EQ(cases[i].ok, plat::loadDaemonConfigFile(conf, f, err));
        if (cases[i].ok) {
            plat::CarPlayDaemonConfig d;
            plat::applyDaemonFileConfig(f, d);
            CHECK_EQ(cases[i].music, d.connectivity_config.alps_config.music_return);
            CHECK_EQ(cases[i].music, plat::btMusicReturnWanted(d));
            d.audio_over_bluetooth = false;  // "Car speakers", or audio_output=carplay
            CHECK(!plat::btMusicReturnWanted(d));
        }
    }
    removeTempDir(dir);
}

TEST_CASE(callsThePhoneByDefault) {
    const std::string dir = makeTempDir("safe_mode_dial");
    REQUIRE(!dir.empty());
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    const struct { const char* text; bool ok; bool dial; bool takeover; } cases[] = {
        {"wireless=1\n", true, true, true},
        {"wireless=1\nbt_dial=0\n", true, false, true},
        {"wireless=1\nbt_dial_takeover=0\n", true, true, false},
        {"bt_dial=1\nbt_dial_takeover=1\n", true, true, true},
        {"bt_dial=maybe\n", false, false, false},
        {"bt_dial_takeover=2x\n", false, false, false}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(cases[i].text),
                                      strlen(cases[i].text)));
        plat::DaemonFileConfig f;
        std::string err;
        CHECK_EQ(cases[i].ok, plat::loadDaemonConfigFile(conf, f, err));
        if (cases[i].ok) {
            plat::CarPlayDaemonConfig d;
            plat::applyDaemonFileConfig(f, d);
            CHECK_EQ(cases[i].dial, d.connectivity_config.alps_config.dial_phone);
            CHECK_EQ(cases[i].takeover, d.connectivity_config.alps_config.dial_takeover);
        }
    }
    removeTempDir(dir);
}

TEST_CASE(audioOutputDefaultsToBluetoothAndCarplayIsOptIn) {
    const std::string dir = makeTempDir("safe_mode_audio_default");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    const std::string without_key = "wired=1\n";
    REQUIRE(plat::writeFileAtomic(
        conf, reinterpret_cast<const uint8_t*>(without_key.data()), without_key.size()));
    plat::DaemonFileConfig fcfg;
    std::string err;
    REQUIRE(plat::loadDaemonConfigFile(conf, fcfg, err));
    plat::CarPlayDaemonConfig dcfg;
    plat::applyDaemonFileConfig(fcfg, dcfg);
    CHECK(dcfg.audio_over_bluetooth);

    const std::string opt_in = "audio_output=carplay\n";
    REQUIRE(plat::writeFileAtomic(
        conf, reinterpret_cast<const uint8_t*>(opt_in.data()), opt_in.size()));
    plat::DaemonFileConfig fcfg2;
    REQUIRE(plat::loadDaemonConfigFile(conf, fcfg2, err));
    plat::applyDaemonFileConfig(fcfg2, dcfg);
    CHECK(!dcfg.audio_over_bluetooth);
    removeTempDir(dir);
}

TEST_CASE(parsesAudioRoutingAndDdpLendBackKeys) {
    const std::string dir = makeTempDir("safe_mode_audio");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    const std::string txt =
        "audio_output=bluetooth\n"
        "audio_main_pcm=entertainment,7ch\n"
        "audio_alt_pcm=carplay_alt\n"
        "ddp_lend_back=1\n"
        "ddp_max_stopped_sec=120\n";
    REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));
    plat::DaemonFileConfig fcfg;
    CHECK(!fcfg.ddp_lend_back);
    std::string err;
    REQUIRE(plat::loadDaemonConfigFile(conf, fcfg, err));
    CHECK(fcfg.audio_over_bluetooth);
    REQUIRE(fcfg.audio_main_pcm.size() == 2U);
    plat::CarPlayDaemonConfig dcfg;
    plat::applyDaemonFileConfig(fcfg, dcfg);
    CHECK(dcfg.audio_over_bluetooth);
    CHECK_EQ(std::string("entertainment"), dcfg.audio_config.media_device);
    REQUIRE(dcfg.audio_config.media_fallback_devices.size() == 1U);
    CHECK_EQ(std::string("7ch"), dcfg.audio_config.media_fallback_devices[0]);
    CHECK_EQ(std::string("carplay_alt"), dcfg.audio_config.alt_device);
    CHECK(dcfg.ddp_handoff_config.lend_back);
    CHECK_EQ(120000, static_cast<int>(dcfg.ddp_handoff_config.max_stopped_ms));
    // alpha.9: vMOST OEM routes default on; built-in main fallback is plug:7ch.
    CHECK(fcfg.vmost_audio_route);
    CHECK(dcfg.vmost_audio_route);
    {
        plat::CarPlayDaemonConfig defaults;
        CHECK(defaults.vmost_audio_route);
        REQUIRE(defaults.audio_config.media_fallback_devices.size() == 1U);
        CHECK_EQ(std::string("plug:7ch"), defaults.audio_config.media_fallback_devices[0]);
        CHECK_EQ(std::string("entertainment"), defaults.audio_config.media_device);
        CHECK_EQ(std::string("carplay_alt"), defaults.audio_config.alt_device);
    }
    {
        const std::string off = "vmost_audio_route=0\naudio_main_pcm=entertainment,plug:7ch,carplay_alt\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(off.data()), off.size()));
        plat::DaemonFileConfig f;
        std::string e;
        REQUIRE(plat::loadDaemonConfigFile(conf, f, e));
        CHECK(!f.vmost_audio_route);
        plat::CarPlayDaemonConfig d;
        plat::applyDaemonFileConfig(f, d);
        CHECK(!d.vmost_audio_route);
        REQUIRE(d.audio_config.media_fallback_devices.size() == 2U);
        CHECK_EQ(std::string("plug:7ch"), d.audio_config.media_fallback_devices[0]);
    }

    const char* bad[] = {"audio_output=speaker\n", "audio_main_pcm=a;b\n", "audio_main_pcm=a,,b\n",
                         "ddp_max_stopped_sec=900\n", "vmost_audio_route=maybe\n"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        const std::string b = bad[i];
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(b.data()), b.size()));
        plat::DaemonFileConfig f;
        std::string e;
        CHECK(!plat::loadDaemonConfigFile(conf, f, e));
    }
    removeTempDir(dir);
}

TEST_CASE(parsesCallGain) {
    const std::string dir = makeTempDir("safe_mode_call_gain");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    plat::DaemonFileConfig defaults;
    CHECK_EQ(15U, defaults.call_gain_db);
    // #51: the car's Bluetooth is left alone unless the owner asks for the drop.
    CHECK(!defaults.release_bt_music);
    CHECK(!plat::CarPlayDaemonConfig().release_bt_music);
    // The file alone changes no sound: main.cpp applies the gain in "Car speakers" mode only.
    plat::CarPlayDaemonConfig d;
    plat::applyDaemonFileConfig(defaults, d);
    CHECK_EQ(0U, d.audio_config.call_gain_db);

    const char* texts[] = {"call_gain_db=0\n",  "call_gain_db=12\n", "call_gain_db=16\n",
                           "call_gain_db=-3\n", "call_gain_db=6dB\n", "call_gain_db=\n"};
    for (size_t i = 0; i < sizeof(texts) / sizeof(texts[0]); ++i) {
        const std::string t = texts[i];
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(t.data()), t.size()));
        plat::DaemonFileConfig f;
        std::string e;
        CHECK_EQ(i < 2U, plat::loadDaemonConfigFile(conf, f, e));
        if (i < 2U) {
            CHECK_EQ(i == 0U ? 0U : 12U, f.call_gain_db);
        } else {
            CHECK(e.find("call_gain_db") != std::string::npos);
        }
    }
    CHECK(defaults.echo_cancel);
    CHECK(defaults.controller_touch);
    CHECK_EQ(0U, defaults.mic_gain_db);
    const std::string off = "echo_cancel=0\nrelease_bt_music=0\nmic_gain_db=9\ncontroller_touch=0\n";
    REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(off.data()), off.size()));
    plat::DaemonFileConfig quiet;
    std::string why;
    CHECK(plat::loadDaemonConfigFile(conf, quiet, why));
    CHECK(!quiet.echo_cancel);
    CHECK_EQ(9U, quiet.mic_gain_db);
    CHECK(!quiet.controller_touch);
    plat::applyDaemonFileConfig(quiet, d);
    CHECK(!d.release_bt_music);
    const std::string on = "release_bt_music=1\n";
    REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(on.data()), on.size()));
    plat::DaemonFileConfig drop;
    CHECK(plat::loadDaemonConfigFile(conf, drop, why));
    plat::applyDaemonFileConfig(drop, d);
    CHECK(d.release_bt_music);
    removeTempDir(dir);
}

// A wireless dongle sends calls and music through CarPlay only: with the iPhone's sound left on
// the car's Bluetooth a call had no sound and the other person heard a growl.
TEST_CASE(wirelessDongleTurnsCarSpeakersOn) {
    namespace contract = plat::contract;
    const std::string dir = makeTempDir("speakers_setting");
    const std::string ticked = plat::joinPath(dir, contract::kSpeakersFlagName);
    const std::string dongle = plat::joinPath(dir, contract::kDongleFlagName);
    const std::string refused = plat::joinPath(dir, contract::kSpeakersRefusedName);
    CHECK_EQ(static_cast<int>(plat::kSpeakersOff), static_cast<int>(plat::carSpeakersSetting(dir)));
    REQUIRE(plat::writeFileAtomic(dongle, NULL, 0U));
    CHECK_EQ(static_cast<int>(plat::kSpeakersForDongle),
             static_cast<int>(plat::carSpeakersSetting(dir)));
    CHECK(plat::wirelessDongleTicked(dir));
    // A car that does not give its speakers away is not asked at every start.
    REQUIRE(plat::writeFileAtomic(refused, NULL, 0U));
    CHECK_EQ(static_cast<int>(plat::kSpeakersOff), static_cast<int>(plat::carSpeakersSetting(dir)));
    // The driver's own tick counts whatever happened before.
    REQUIRE(plat::writeFileAtomic(ticked, NULL, 0U));
    CHECK_EQ(static_cast<int>(plat::kSpeakersTicked),
             static_cast<int>(plat::carSpeakersSetting(dir)));
    CHECK(plat::wirelessDongleTicked(dir));  // with "Car speakers" ticked too
    plat::removeFile(dongle);
    CHECK(!plat::wirelessDongleTicked(dir));
    plat::removeFile(refused);
    CHECK_EQ(static_cast<int>(plat::kSpeakersTicked),
             static_cast<int>(plat::carSpeakersSetting(dir)));
    plat::removeFile(ticked);
    CHECK_EQ(static_cast<int>(plat::kSpeakersOff), static_cast<int>(plat::carSpeakersSetting(dir)));
    removeTempDir(dir);
}

// Some dongles leave calls on the car's Bluetooth: the driver can untick "Car speakers" (#66).
TEST_CASE(carSpeakersCanBeUntickedWithADongle) {
    namespace contract = plat::contract;
    const std::string dir = makeTempDir("speakers_toggle");
    const std::string dongle = plat::joinPath(dir, contract::kDongleFlagName);
    CHECK(plat::toggleCarSpeakers(dir));  // without a dongle: on, off
    CHECK(!plat::toggleCarSpeakers(dir));
    REQUIRE(plat::writeFileAtomic(dongle, NULL, 0U));
    CHECK(plat::carSpeakersSetting(dir) == plat::kSpeakersForDongle);
    CHECK(!plat::toggleCarSpeakers(dir));
    CHECK(plat::carSpeakersSetting(dir) == plat::kSpeakersOff);  // at the next start too
    CHECK(plat::wirelessDongleTicked(dir));
    CHECK(plat::toggleCarSpeakers(dir));
    CHECK(plat::carSpeakersSetting(dir) == plat::kSpeakersTicked);
    CHECK(!plat::toggleCarSpeakers(dir));  // ticked by hand, then off: not on again for the dongle
    CHECK(plat::carSpeakersSetting(dir) == plat::kSpeakersOff);
    removeTempDir(dir);
}

TEST_CASE(parsesUsbOwnIsolationKeys) {
    // alpha.10 Path A: usb_own_isolate defaults ON (wired works with ddp_handoff=0), rollback 0.
    const std::string dir = makeTempDir("safe_mode_usbown");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    {
        plat::DaemonFileConfig f;
        CHECK(f.usb_own_isolate);
        CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnReset), static_cast<int>(f.usb_own_return));
        plat::CarPlayDaemonConfig d;
        plat::applyDaemonFileConfig(f, d);
        CHECK_EQ(std::string("/run/entry-carplayd-usbown"), d.connectivity_config.usb_own_flag_path);
        CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnReset),
                 static_cast<int>(d.connectivity_config.usb_own_return));
        // The connectivity layer alone (host tests, other callers) keeps it disabled.
        plat::CarPlayConnectivityConfig c;
        CHECK(c.usb_own_flag_path.empty());
    }
    {
        const std::string txt = "wired=1\nusb_own_isolate=0\nusb_own_return=chmod\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));
        plat::DaemonFileConfig f;
        std::string e;
        REQUIRE(plat::loadDaemonConfigFile(conf, f, e));
        CHECK(!f.usb_own_isolate);
        CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnChmod), static_cast<int>(f.usb_own_return));
        plat::CarPlayDaemonConfig d;
        plat::applyDaemonFileConfig(f, d);
        CHECK(d.connectivity_config.usb_own_flag_path.empty());
        CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnChmod),
                 static_cast<int>(d.connectivity_config.usb_own_return));
    }
    {
        const std::string txt = "usb_own_isolate=1\nusb_own_return=none\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));
        plat::DaemonFileConfig f;
        std::string e;
        REQUIRE(plat::loadDaemonConfigFile(conf, f, e));
        CHECK(f.usb_own_isolate);
        CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnNone), static_cast<int>(f.usb_own_return));
    }
    const char* bad[] = {"usb_own_isolate=2\n", "usb_own_isolate=yesplease\n",
                         "usb_own_return=reboot\n", "usb_own_return=\n"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        const std::string b = bad[i];
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(b.data()), b.size()));
        plat::DaemonFileConfig f;
        std::string e;
        CHECK(!plat::loadDaemonConfigFile(conf, f, e));
        CHECK(e.find("usb_own_") != std::string::npos);
    }
    removeTempDir(dir);
}

TEST_CASE(parsesWiredCurrentAndFastReattachKeys) {
    // alpha.11: the iAP2 PowerSourceUpdate current is configurable for the Visit 13 A/B test.
    const std::string dir = makeTempDir("safe_mode_current");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    {
        plat::DaemonFileConfig f;
        CHECK_EQ(1000U, f.wired_available_current_ma);
        CHECK(f.wired_fast_reattach);
        plat::CarPlayDaemonConfig d;
        plat::applyDaemonFileConfig(f, d);
        CHECK_EQ(1000U, static_cast<unsigned>(d.connectivity_config.wired_available_current_ma));
        CHECK(d.connectivity_config.wired_fast_reattach);
    }
    const char* good[] = {"wired_available_current_ma=500\nwired_fast_reattach=0\n",
                          "wired_available_current_ma=1000\n", "wired_available_current_ma=2400\n"};
    const unsigned expect[] = {500U, 1000U, 2400U};
    for (size_t i = 0; i < 3U; ++i) {
        const std::string t = good[i];
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(t.data()), t.size()));
        plat::DaemonFileConfig f;
        std::string e;
        REQUIRE(plat::loadDaemonConfigFile(conf, f, e));
        CHECK_EQ(expect[i], f.wired_available_current_ma);
        CHECK_EQ(i != 0U, f.wired_fast_reattach);
        plat::CarPlayDaemonConfig d;
        plat::applyDaemonFileConfig(f, d);
        CHECK_EQ(expect[i], static_cast<unsigned>(d.connectivity_config.wired_available_current_ma));
        CHECK_EQ(i != 0U, d.connectivity_config.wired_fast_reattach);
    }
    const char* bad[] = {"wired_available_current_ma=499\n", "wired_available_current_ma=2401\n",
                         "wired_available_current_ma=1.5A\n", "wired_available_current_ma=\n",
                         "wired_fast_reattach=2\n"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        const std::string b = bad[i];
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(b.data()), b.size()));
        plat::DaemonFileConfig f;
        std::string e;
        CHECK(!plat::loadDaemonConfigFile(conf, f, e));
        CHECK(e.find("wired_") != std::string::npos);
    }
    removeTempDir(dir);
}

TEST_CASE(parsesVolumePillAndOemIconKeys) {
    const std::string dir = makeTempDir("safe_mode_alpha12");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    {
        plat::DaemonFileConfig f;
        CHECK(f.volume_pill);
        CHECK(f.oem_icon_visible);
        CHECK(f.oem_icon.empty());
        CHECK(f.oem_label.empty());
        plat::CarPlayDaemonConfig d;
        plat::applyDaemonFileConfig(f, d);
        CHECK(d.enable_volume_pill);
        CHECK(d.oem_icon_visible);
        CHECK(d.oem_icon_path.empty());
        CHECK(d.oem_label.empty());
    }
    {
        const std::string txt =
            "volume_pill=0\n"
            "oem_icon_visible=0\n"
            "oem_icon=/var/local/data/CarPlay/oem_icon.png\n"
            "oem_label=MINI\n";
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(txt.data()), txt.size()));
        plat::DaemonFileConfig f;
        std::string e;
        REQUIRE(plat::loadDaemonConfigFile(conf, f, e));
        CHECK(!f.volume_pill);
        CHECK(!f.oem_icon_visible);
        CHECK_EQ(std::string("/var/local/data/CarPlay/oem_icon.png"), f.oem_icon);
        CHECK_EQ(std::string("MINI"), f.oem_label);
        plat::CarPlayDaemonConfig d;
        plat::applyDaemonFileConfig(f, d);
        CHECK(!d.enable_volume_pill);
        CHECK(!d.oem_icon_visible);
        CHECK_EQ(std::string("/var/local/data/CarPlay/oem_icon.png"), d.oem_icon_path);
        CHECK_EQ(std::string("MINI"), d.oem_label);
    }
    const char* bad[] = {
        "volume_pill=2\n",
        "oem_icon_visible=maybe\n",
        "oem_icon=relative/icon.png\n",
        "oem_icon=/tmp/../etc/passwd\n",
        "oem_label=012345678901234567890123456789012\n"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        const std::string b = bad[i];
        REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>(b.data()), b.size()));
        plat::DaemonFileConfig f;
        std::string e;
        CHECK(!plat::loadDaemonConfigFile(conf, f, e));
    }
    removeTempDir(dir);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 0 && argv != NULL && argv[0] != NULL) {
        g_argv0_exe = argv[0];
    }
    return test_support::runAll("test_safe_mode");
}
