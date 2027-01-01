#include "test_support.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <map>
#include <set>
#include <string>
#include <vector>

#include "carplay/platform/compat_check.hpp"
#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"

namespace {

namespace plat = carplay::platform;

std::string g_argv0_exe;

std::string siblingDaemonPath() {
    if (!g_argv0_exe.empty()) {
        const size_t slash = g_argv0_exe.find_last_of('/');
        if (slash != std::string::npos) {
            return g_argv0_exe.substr(0, slash + 1U) + "carplayd";
        }
    }
    return "build/host/carplayd";
}

std::string makeTempDir(const char* prefix) {
#ifndef _WIN32
    char tmpl[128];
    snprintf(tmpl, sizeof(tmpl), "/tmp/%s_XXXXXX", prefix ? prefix : "compat_test");
    char* d = mkdtemp(tmpl);
    return d ? std::string(d) : std::string("/tmp/compat_test_fallback");
#else
    (void)prefix;
    return "build/compat_test_tmp";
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

class FakeCompatSystemOps : public plat::CompatSystemOps {
public:
    std::set<std::string> missing_libs;
    std::set<std::string> missing_syms;
    uint32_t plugin_app_vtable_size;
    bool hmi_elf_ok;
    std::string hmi_missing_syms;

    plat::BtTransportCapability bt_cap;
    plat::AlpsCompatReport alps_report_wireless;
    plat::AlpsCompatReport alps_report_usb;

    bool ap_capable;
    bool ap_active;
    bool mdns_ok;
    bool usbfs_accessible;
    bool usbfs_writable;
    bool tap_ok;
    bool ilm_ok;
    uint32_t ilm_w;
    uint32_t ilm_h;
    bool ilm_top_first;
    bool mfi_accessible;
    bool mfi_funcs_ok;
    bool mfi_read_ok;
    bool mfi_query_called;
    bool mfi_read_requested;
    bool lockdown_ssl_ok;
    std::set<std::string> unwritable_dirs;
    std::set<std::string> existing_paths;
    std::set<std::string> executables;
    bool firewall_rules_ok;
    std::string firewall_rules;
    std::vector<std::string> firewall_reads;

    FakeCompatSystemOps()
        : plugin_app_vtable_size(172U),
          hmi_elf_ok(true),
          ap_capable(true),
          ap_active(false),
          mdns_ok(true),
          usbfs_accessible(true),
          usbfs_writable(true),
          tap_ok(true),
          ilm_ok(true),
          ilm_w(800U),
          ilm_h(480U),
          ilm_top_first(false),
          mfi_accessible(true),
          mfi_funcs_ok(true),
          mfi_read_ok(true),
          mfi_query_called(false),
          mfi_read_requested(false),
          lockdown_ssl_ok(true),
          firewall_rules_ok(true) {
        bt_cap.alps_library_present = true;
        bt_cap.alps_dbus_ready = true;
        bt_cap.alps_service_owned = true;

        alps_report_wireless.wireless_ready = true;
        alps_report_wireless.usb_mode = false;
        alps_report_wireless.alps = plat::CompatCheckResult("alps", plat::kCompatPass, "pid=123 slot=5");
        alps_report_wireless.uuid = plat::CompatCheckResult("uuid", plat::kCompatPass, "iAP2 UUID ok");
        alps_report_wireless.spp = plat::CompatCheckResult("spp", plat::kCompatPass, "org.alps.evolution ready");

        alps_report_usb = alps_report_wireless;
        alps_report_usb.usb_mode = true;
    }

    virtual bool openLibrary(const char* const* sonames,
                             size_t soname_count,
                             const std::vector<std::string>& /*extra_dirs*/,
                             void*& handle_out,
                             std::string& loaded_name_out,
                             std::string& error_out) {
        for (size_t i = 0; i < soname_count; ++i) {
            if (missing_libs.find(sonames[i]) == missing_libs.end()) {
                handle_out = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000U + i));
                loaded_name_out = sonames[i];
                return true;
            }
        }
        error_out = std::string(soname_count > 0 ? sonames[0] : "unknown") + ": fake missing";
        return false;
    }

    virtual bool resolveSymbol(void* /*handle*/, const char* symbol_name) {
        return missing_syms.find(symbol_name) == missing_syms.end();
    }

    virtual void closeLibrary(void* /*handle*/) {}

    virtual bool readElfSymbolSize(const std::string& /*elf_path*/,
                                   const char* /*symbol_name*/,
                                   uint32_t& size_out,
                                   std::string& error_out) {
        if (!hmi_elf_ok) {
            error_out = "fake hmi elf missing";
            return false;
        }
        size_out = plugin_app_vtable_size;
        return true;
    }

    virtual bool checkElfSymbols(const std::vector<std::string>& /*elf_paths*/,
                                 const char* const* /*symbols*/,
                                 size_t /*symbol_count*/,
                                 std::string& missing_out,
                                 std::string& error_out) {
        if (!hmi_elf_ok) {
            error_out = "fake hmi elf missing";
            return false;
        }
        missing_out = hmi_missing_syms;
        return true;
    }

    virtual plat::BtTransportCapability probeBtCapability() {
        return bt_cap;
    }

    virtual plat::AlpsCompatReport probeAlpsCompat(const plat::BtTransportCapability& /*cap*/,
                                                   bool usb_mode) {
        return usb_mode ? alps_report_usb : alps_report_wireless;
    }

    virtual bool queryApWland(std::string& detail_out, bool& active_out, bool& capable_out) {
        active_out = ap_active;
        capable_out = ap_capable;
        detail_out = ap_capable ? "vmostd=yes wlan0=yes" : "vmostd=no wlan0=no";
        return ap_capable;
    }

    virtual bool queryMdnsDaemon(std::string& detail_out) {
        detail_out = mdns_ok ? "mdnsd_bin=yes running=yes" : "mdnsd_bin=no running=no";
        return mdns_ok;
    }

    virtual bool queryUsbfs(const std::string& usbfs_dir,
                            std::string& detail_out,
                            bool& accessible_out,
                            bool& writable_out) {
        accessible_out = usbfs_accessible;
        writable_out = usbfs_writable;
        detail_out = usbfs_dir + (accessible_out ? " ok" : " missing");
        return accessible_out && writable_out;
    }

    virtual bool queryTap(const std::string& tun_path, std::string& detail_out) {
        detail_out = tun_path + (tap_ok ? " openable" : " missing");
        return tap_ok;
    }

    virtual bool queryIlmScreen(const std::string& /*ilm_ctl_path*/,
                                const std::string& /*compositor_conf_path*/,
                                uint32_t& width_out,
                                uint32_t& height_out,
                                bool& top_first_out,
                                std::string& detail_out) {
        if (!ilm_ok) {
            detail_out = "LayerManager unavailable";
            return false;
        }
        width_out = ilm_w;
        height_out = ilm_h;
        top_first_out = ilm_top_first;
        detail_out = "800x480 top_first=0";
        return true;
    }

    virtual bool checkWritableDir(const std::string& dir_path, std::string& detail_out) {
        if (unwritable_dirs.find(dir_path) != unwritable_dirs.end()) {
            detail_out = dir_path + " read-only";
            return false;
        }
        detail_out = dir_path + " writable";
        return true;
    }

    virtual bool pathExists(const std::string& path) {
        return existing_paths.find(path) != existing_paths.end();
    }

    std::map<std::string, std::string> text_files;
    virtual bool readTextFile(const std::string& path, size_t max_bytes, std::string& out) {
        std::map<std::string, std::string>::const_iterator it = text_files.find(path);
        if (it == text_files.end()) {
            return false;
        }
        out = it->second.substr(0, max_bytes);
        return true;
    }

    virtual bool isExecutableFile(const std::string& path) {
        return executables.find(path) != executables.end();
    }

    virtual bool readFirewallRules(const std::string& binary, std::string& rules_out,
                                   std::string& error_out) {
        firewall_reads.push_back(binary);
        if (!firewall_rules_ok) {
            error_out = "exit=4: Permission denied (you must be root)";
            return false;
        }
        rules_out = firewall_rules;
        return true;
    }

    virtual bool queryI2cMfi(const plat::MfiI2cConfig& mfi_cfg,
                             bool probe_version_reg,
                             std::string& detail_out,
                             bool& accessible_out,
                             bool& funcs_ok_out) {
        mfi_query_called = true;
        mfi_read_requested = probe_version_reg;
        accessible_out = mfi_accessible;
        funcs_ok_out = mfi_funcs_ok;
        if (!mfi_accessible) {
            detail_out = mfi_cfg.device_path + " missing";
            return false;
        }
        if (!mfi_funcs_ok) {
            detail_out = mfi_cfg.device_path + " I2C_FUNCS failed";
            return false;
        }
        if (!probe_version_reg) {
            detail_out = mfi_cfg.device_path + " accessible, I2C_FUNCS ok (bus read skipped)";
            return true;
        }
        if (!mfi_read_ok) {
            detail_out = mfi_cfg.device_path + " accessible, I2C_FUNCS ok, reg 0x00 NACK";
            return false;
        }
        detail_out = mfi_cfg.device_path + " I2C_FUNCS ok, addr=0x10 dev_ver=0x05";
        return true;
    }

    plat::IdriveAppSystem idrive_apps = plat::kIdriveAppsOn;
    virtual plat::IdriveAppSystem queryIdriveApps() { return idrive_apps; }

    virtual bool queryLockdownSsl(std::string& detail_out) {
        if (!lockdown_ssl_ok) {
            detail_out = "libssl missing (fake)";
            return false;
        }
        detail_out = "libcrypto + libssl loaded (fake)";
        return true;
    }
};

const plat::CompatLine* findLine(const plat::CompatReport& r, const std::string& check) {
    for (size_t i = 0; i < r.lines.size(); ++i) {
        if (r.lines[i].check == check) {
            return &r.lines[i];
        }
    }
    return NULL;
}

TEST_CASE(compatAllPassWithFakeOps) {
    FakeCompatSystemOps ops;
    plat::CompatCheckConfig cfg;
    CHECK_EQ(std::string("/etc/wayland/compositor.conf"), cfg.compositor_conf_path);
    cfg.data_dir = "/tmp/nonexistent_carplay_data_compat_test";
    cfg.state_file = "/tmp/entry-carplayd-state";
    cfg.config_file = "/tmp/nonexistent_carplay_conf_compat_test";

    const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
    CHECK(!r.hasBlockingFailure());
    CHECK_EQ(0, r.exitCode());

    const plat::CompatLine* asound = findLine(r, "libasound");
    REQUIRE(asound != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(asound->level));

    const plat::CompatLine* hmi = findLine(r, "hmi_abi");
    REQUIRE(hmi != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(hmi->level));

    const plat::CompatLine* bt_opt = findLine(r, "libbluetooth");
    REQUIRE(bt_opt != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(bt_opt->level));

    const plat::CompatLine* tap = findLine(r, "tap");
    REQUIRE(tap != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(tap->level));

    const plat::CompatLine* usbfs = findLine(r, "usbfs");
    REQUIRE(usbfs != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(usbfs->level));

    const std::string formatted = r.format();
    CHECK(formatted.find("@ok|libxsvideo|") != std::string::npos);
    CHECK(formatted.find("@ok|alps|") != std::string::npos);
    CHECK(formatted.find("@ok|data_dir|") != std::string::npos);
    CHECK(formatted.find("@ok|state_dir|") != std::string::npos);
    // Neither carplay.conf nor the menu says USB, so this unit will run wireless, which needs the chip.
    CHECK(formatted.find("@ok|mfi|") != std::string::npos);
    CHECK(ops.mfi_query_called);
    CHECK(!ops.mfi_read_requested);
}

TEST_CASE(compatWarnsWhenIdriveLoadsNoAddedApps) {
    const plat::IdriveAppSystem states[3] = {plat::kIdriveAppsUnknown, plat::kIdriveAppsOff,
                                             plat::kIdriveAppsOn};
    const plat::CompatLineLevel levels[3] = {plat::kCompatLineInfo, plat::kCompatLineWarn,
                                             plat::kCompatLineOk};
    for (size_t i = 0; i < 3U; ++i) {
        FakeCompatSystemOps ops;
        ops.idrive_apps = states[i];
        plat::CompatCheckConfig cfg;
        cfg.data_dir = "/tmp/nonexistent_carplay_data_compat_test";
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* line = findLine(r, "idrive_apps");
        REQUIRE(line != NULL);
        CHECK_EQ(static_cast<int>(levels[i]), static_cast<int>(line->level));
        CHECK_EQ(0, r.exitCode());  // CarPlay itself runs without the menu
    }
}

#ifndef _WIN32
TEST_CASE(idriveAppSystemIsReadFromIdrivesOwnThreads) {
    const std::string root = makeTempDir("compat_proc");
    CHECK_EQ(static_cast<int>(plat::kIdriveAppsUnknown),
             static_cast<int>(plat::idriveAppSystem(root)));
    const char* const files[4][2] = {{"/12/comm", "carplayd\n"},
                                     {"/12/task/13/comm", "tHMI_Remoting\n"},  // another program
                                     {"/70/comm", "HmiMain3D\n"},
                                     {"/70/task/70/comm", "HmiMain3D\n"}};
    for (size_t i = 0; i < 4U; ++i) {
        const std::string path = root + files[i][0];
        std::vector<std::string> args;
        args.push_back("-p");
        args.push_back(path.substr(0, path.rfind('/')));
        std::string out;
        plat::runCommand("mkdir", args, out, 5000);
        REQUIRE(plat::writeFileAtomic(path, reinterpret_cast<const uint8_t*>(files[i][1]),
                                      strlen(files[i][1])));
    }
    CHECK_EQ(static_cast<int>(plat::kIdriveAppsOff), static_cast<int>(plat::idriveAppSystem(root)));
    CHECK(plat::otherProcessRunning("carplayd", root));
    CHECK(!plat::otherProcessRunning("tHMI_Remoting", root));  // a thread, not a process
    std::vector<std::string> args;
    args.push_back("-p");
    args.push_back(root + "/70/task/91");
    std::string out;
    plat::runCommand("mkdir", args, out, 5000);
    const std::string name = "tHMI_Remoting\n";
    REQUIRE(plat::writeFileAtomic(root + "/70/task/91/comm",
                                  reinterpret_cast<const uint8_t*>(name.data()), name.size()));
    CHECK_EQ(static_cast<int>(plat::kIdriveAppsOn), static_cast<int>(plat::idriveAppSystem(root)));
    removeTempDir(root);
}
#endif

TEST_CASE(compatOptionalLibAndSymbolDoNotBlock) {
    FakeCompatSystemOps ops;
    ops.missing_libs.insert("libbluetooth.so.3");
    ops.missing_libs.insert("libbluetooth.so");
    ops.missing_syms.insert("DNSServiceUpdateRecord");
    ops.ap_capable = false;
    ops.ilm_ok = false;

    plat::CompatCheckConfig cfg;
    cfg.config_file.clear();
    const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);

    CHECK(!r.hasBlockingFailure());
    CHECK_EQ(0, r.exitCode());

    const plat::CompatLine* bt_opt = findLine(r, "libbluetooth");
    REQUIRE(bt_opt != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineInfo), static_cast<int>(bt_opt->level));

    const plat::CompatLine* dnssd = findLine(r, "libdns_sd");
    REQUIRE(dnssd != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(dnssd->level));

    const plat::CompatLine* ap = findLine(r, "ap");
    REQUIRE(ap != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(ap->level));
}

TEST_CASE(compatRequiredFailuresBlockAndExitNonZero) {
    FakeCompatSystemOps ops;
    ops.missing_libs.insert("libxsvideo.so.4");
    ops.missing_syms.insert("snd_pcm_open");
    ops.plugin_app_vtable_size = 168U;
    ops.tap_ok = false;
    ops.usbfs_accessible = false;
    ops.usbfs_writable = false;
    ops.unwritable_dirs.insert("/var/local/data/CarPlay");

    plat::CompatCheckConfig cfg;
    cfg.config_file.clear();
    const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);

    CHECK(r.hasBlockingFailure());
    CHECK_EQ(1, r.exitCode());

    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(r, "libxsvideo")->level));
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(r, "libasound")->level));
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(r, "hmi_abi")->level));
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(r, "tap")->level));
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(r, "usbfs")->level));
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(r, "data_dir")->level));
}

TEST_CASE(compatAlpsFailBlocksWirelessOnlyNotUsbMode) {
    FakeCompatSystemOps ops;
    ops.alps_report_wireless.wireless_ready = false;
    ops.alps_report_wireless.alps = plat::CompatCheckResult(
        "alps", plat::kCompatFail, "unknown ALPS structure 15024/480/36 (wireless only)");
    ops.alps_report_usb.wireless_ready = false;
    ops.alps_report_usb.usb_mode = true;
    ops.alps_report_usb.alps = plat::CompatCheckResult(
        "alps", plat::kCompatInfo, "unknown ALPS structure 15024/480/36 (wireless only)");

    plat::CompatCheckConfig cfg;
    cfg.config_file.clear();
    cfg.usb_mode = false;
    // Nobody asked for wireless: the cable works, so the installation must go on (#122).
    const plat::CompatReport default_rep = plat::runCompatChecks(cfg, &ops);
    CHECK(!default_rep.hasBlockingFailure());
    CHECK_EQ(0, default_rep.exitCode());
    CHECK_EQ(static_cast<int>(plat::kCompatLineWarn),
             static_cast<int>(findLine(default_rep, "alps")->level));
    CHECK(findLine(default_rep, "alps")->detail.find("USB cable") != std::string::npos);

    const std::string dir = makeTempDir("compat_alps");
    const std::string conf = plat::joinPath(dir, "carplay.conf");
    REQUIRE(plat::writeFileAtomic(conf, reinterpret_cast<const uint8_t*>("wireless=1\n"), 11U));
    cfg.config_file = conf;
    const plat::CompatReport wireless_rep = plat::runCompatChecks(cfg, &ops);
    cfg.config_file.clear();
    CHECK(wireless_rep.hasBlockingFailure());
    CHECK_EQ(1, wireless_rep.exitCode());
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(wireless_rep, "alps")->level));

    // A unit without its own Wi-Fi runs over USB only, asked for or not (#88).
    ops.ap_active = false;
    ops.ap_capable = false;
    const plat::CompatReport no_wifi_rep = plat::runCompatChecks(cfg, &ops);
    CHECK(!no_wifi_rep.hasBlockingFailure());
    CHECK_EQ(0, no_wifi_rep.exitCode());
    ops.ap_capable = true;

    cfg.usb_mode = true;
    const plat::CompatReport usb_rep = plat::runCompatChecks(cfg, &ops);
    CHECK(!usb_rep.hasBlockingFailure());
    CHECK_EQ(0, usb_rep.exitCode());
    CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
             static_cast<int>(findLine(usb_rep, "alps")->level));
}

TEST_CASE(compatConfigFileAndKillSwitchReporting) {
    const std::string dir = makeTempDir("compat_cfg");
    const std::string conf_path = plat::joinPath(dir, "carplay.conf");
    const std::string ks_path = plat::joinPath(dir, "killswitch");
    const std::string cfg_body = "wireless=0\nwired=1\n";
    REQUIRE(plat::writeFileAtomic(
        conf_path, reinterpret_cast<const uint8_t*>(cfg_body.data()), cfg_body.size()));

    FakeCompatSystemOps ops;
    ops.existing_paths.insert(ks_path);
    ops.alps_report_usb.alps = plat::CompatCheckResult(
        "alps", plat::kCompatInfo, "usb mode info");

    plat::CompatCheckConfig cfg;
    cfg.data_dir = dir;
    cfg.config_file = conf_path;
    cfg.state_file = plat::joinPath(dir, "state");

    const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
    CHECK(!r.hasBlockingFailure());
    CHECK_EQ(static_cast<int>(plat::kCompatLineOk),
             static_cast<int>(findLine(r, "config")->level));
    CHECK_EQ(static_cast<int>(plat::kCompatLineWarn),
             static_cast<int>(findLine(r, "killswitch")->level));
    // wired=1 with wireless=0 auto-selected usb_mode=true
    CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
             static_cast<int>(findLine(r, "alps")->level));

    // Invalid config file triggers @block
    const std::string bad_cfg = "wired=maybe\n";
    REQUIRE(plat::writeFileAtomic(
        conf_path, reinterpret_cast<const uint8_t*>(bad_cfg.data()), bad_cfg.size()));
    const plat::CompatReport r_bad = plat::runCompatChecks(cfg, &ops);
    CHECK(r_bad.hasBlockingFailure());
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
             static_cast<int>(findLine(r_bad, "config")->level));

    removeTempDir(dir);
}

TEST_CASE(compatWiredFirewallStates) {
    const std::string dir = makeTempDir("compat_fw");
    const std::string conf_path = plat::joinPath(dir, "carplay.conf");
    plat::CompatCheckConfig cfg;
    cfg.data_dir = dir;
    cfg.config_file = conf_path;
    cfg.state_file = plat::joinPath(dir, "state");
    REQUIRE(cfg.ip6tables_candidates.size() == 3U);
    CHECK_EQ(std::string("/usr/sbin/ip6tables"), cfg.ip6tables_candidates[0]);
    const std::string visit7 =
        "-P INPUT DROP\n-P FORWARD DROP\n-P OUTPUT DROP\n-N ECALLINPUT\n-A INPUT -j ECALLINPUT\n"
        "-A INPUT -i lo -j ACCEPT\n";

    const std::string wired_body = "wireless=0\nwired=1\n";
    REQUIRE(plat::writeFileAtomic(
        conf_path, reinterpret_cast<const uint8_t*>(wired_body.data()), wired_body.size()));
    {
        // wired=1, ip6tables found, rules readable -> @ok with the BMW policy.
        FakeCompatSystemOps ops;
        ops.executables.insert("/sbin/ip6tables");
        ops.firewall_rules = visit7;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "firewall");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(l->level));
        CHECK(l->detail.find("ip6tables=/sbin/ip6tables") != std::string::npos);
        CHECK(l->detail.find("policy INPUT=DROP OUTPUT=DROP") != std::string::npos);
        CHECK(l->detail.find("ENTRYCARPLAY_IN/ENTRYCARPLAY_OUT") != std::string::npos);
        CHECK(l->detail.find("present") == std::string::npos);
        REQUIRE(ops.firewall_reads.size() == 1U);
        CHECK_EQ(std::string("/sbin/ip6tables"), ops.firewall_reads[0]);
        CHECK(findLine(r, "config")->detail.find("wired_firewall=1") != std::string::npos);
    }
    {
        // Stale chains are reported.
        FakeCompatSystemOps ops;
        ops.executables.insert("/usr/sbin/ip6tables");
        ops.firewall_rules = visit7 + "-N ENTRYCARPLAY_IN\n-A INPUT -j ENTRYCARPLAY_IN\n";
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "firewall");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(l->level));
        CHECK(l->detail.find("present (active wired session or stale") != std::string::npos);
    }
    {
        // Binary missing -> @warn (never @block).
        FakeCompatSystemOps ops;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "firewall");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(l->level));
        CHECK(l->detail.find("ip6tables not found") != std::string::npos);
        CHECK(!r.hasBlockingFailure());
        CHECK(ops.firewall_reads.empty());
    }
    {
        // Listing fails (not root) -> @warn.
        FakeCompatSystemOps ops;
        ops.executables.insert("/usr/sbin/ip6tables");
        ops.firewall_rules_ok = false;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "firewall");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(l->level));
        CHECK(l->detail.find("root") != std::string::npos);
    }
    {
        // wired_firewall=0 with wired=1 -> @warn naming the policy.
        const std::string off = "wireless=0\nwired=1\nwired_firewall=0\n";
        REQUIRE(plat::writeFileAtomic(
            conf_path, reinterpret_cast<const uint8_t*>(off.data()), off.size()));
        FakeCompatSystemOps ops;
        ops.executables.insert("/usr/sbin/ip6tables");
        ops.firewall_rules = visit7;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "firewall");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(l->level));
        CHECK(l->detail.find("wired_firewall=0") != std::string::npos);
        CHECK(l->detail.find("INPUT=DROP") != std::string::npos);
    }
    {
        // Explicit path override that is not executable -> @warn.
        const std::string bad = "wireless=0\nwired=1\nwired_firewall_ip6tables=/opt/x/ip6tables\n";
        REQUIRE(plat::writeFileAtomic(
            conf_path, reinterpret_cast<const uint8_t*>(bad.data()), bad.size()));
        FakeCompatSystemOps ops;
        ops.executables.insert("/usr/sbin/ip6tables");
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "firewall");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(l->level));
        CHECK(l->detail.find("/opt/x/ip6tables is not executable") != std::string::npos);
    }
    {
        // wired=0 -> informational only.
        const std::string wl = "wireless=1\nwired=0\n";
        REQUIRE(plat::writeFileAtomic(
            conf_path, reinterpret_cast<const uint8_t*>(wl.data()), wl.size()));
        FakeCompatSystemOps ops;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "firewall");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo), static_cast<int>(l->level));
    }
    removeTempDir(dir);
}

TEST_CASE(compatUdevUsbcfgHoldRuleStates) {
    const std::string dir = makeTempDir("compat_udev");
    const std::string conf_path = plat::joinPath(dir, "carplay.conf");
    const std::string wired_body = "wireless=0\nwired=1\n";
    REQUIRE(plat::writeFileAtomic(
        conf_path, reinterpret_cast<const uint8_t*>(wired_body.data()), wired_body.size()));

    plat::CompatCheckConfig cfg;
    cfg.data_dir = dir;
    cfg.config_file = conf_path;
    cfg.state_file = plat::joinPath(dir, "state");
    CHECK_EQ(std::string("/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules"), cfg.usbcfg_rule_file);
    CHECK_EQ(std::string("/etc/udev/rules.d/99-ipod.rules"), cfg.bmw_ipod_rule_file);
    CHECK_EQ(std::string("/run/entry-carplayd-usbcfg-hold"), cfg.usbcfg_hold_file);

    {
        // Wired enabled, BMW rule present, override missing -> @warn with a clear message.
        FakeCompatSystemOps ops;
        ops.existing_paths.insert(cfg.bmw_ipod_rule_file);
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "udev_usbcfg");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(l->level));
        CHECK(l->detail.find("missing") != std::string::npos);
        CHECK(l->detail.find("6 to 2") != std::string::npos);
        CHECK(!r.hasBlockingFailure());
        CHECK(findLine(r, "udev_usbcfg_hold") == NULL);
    }
    {
        // Both rules installed, stale flag present -> @ok + @info.
        FakeCompatSystemOps ops;
        ops.existing_paths.insert(cfg.bmw_ipod_rule_file);
        ops.existing_paths.insert(cfg.usbcfg_rule_file);
        ops.existing_paths.insert(cfg.usbcfg_hold_file);
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(static_cast<int>(plat::kCompatLineOk),
                 static_cast<int>(findLine(r, "udev_usbcfg")->level));
        REQUIRE(findLine(r, "udev_usbcfg_hold") != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
                 static_cast<int>(findLine(r, "udev_usbcfg_hold")->level));
    }
    {
        // No BMW rule -> informational only.
        FakeCompatSystemOps ops;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
                 static_cast<int>(findLine(r, "udev_usbcfg")->level));
    }
    {
        // usb_cfg_hold=0 with the BMW rule and wired=1 -> @warn.
        const std::string off_body = "wireless=0\nwired=1\nusb_cfg_hold=0\n";
        REQUIRE(plat::writeFileAtomic(
            conf_path, reinterpret_cast<const uint8_t*>(off_body.data()), off_body.size()));
        FakeCompatSystemOps ops;
        ops.existing_paths.insert(cfg.bmw_ipod_rule_file);
        ops.existing_paths.insert(cfg.usbcfg_rule_file);
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "udev_usbcfg");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(l->level));
        CHECK(l->detail.find("usb_cfg_hold=0") != std::string::npos);
    }
    {
        // Wireless-only config: a missing override is informational, not a warning.
        const std::string wl_body = "wireless=1\nwired=0\n";
        REQUIRE(plat::writeFileAtomic(
            conf_path, reinterpret_cast<const uint8_t*>(wl_body.data()), wl_body.size()));
        FakeCompatSystemOps ops;
        ops.existing_paths.insert(cfg.bmw_ipod_rule_file);
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
                 static_cast<int>(findLine(r, "udev_usbcfg")->level));
    }
    removeTempDir(dir);
}


TEST_CASE(compatUsbOwnIsolationRuleStates) {
    // alpha.10 Path A: --compat verifies that the installed rule file carries the ownership rule.
    const std::string dir = makeTempDir("compat_usbown");
    const std::string conf_path = plat::joinPath(dir, "carplay.conf");
    plat::CompatCheckConfig cfg;
    cfg.data_dir = dir;
    cfg.config_file = conf_path;
    cfg.state_file = plat::joinPath(dir, "state");
    CHECK_EQ(std::string("/run/entry-carplayd-usbown"), cfg.usb_own_file);
    const std::string old_rule =
        "SUBSYSTEM==\"usb\", TEST==\"/run/entry-carplayd-usbcfg-hold\", RUN=\"/bin/bash -c 'exit 0'\"\n";
    const std::string new_rule = old_rule +
        "ACTION==\"add|change\", SUBSYSTEM==\"usb\", TEST==\"/run/entry-carplayd-usbown\", "
        "OWNER:=\"root\", GROUP:=\"root\", MODE:=\"0600\"\n";
    const std::string wired_body = "wireless=0\nwired=1\nddp_handoff=0\n";
    REQUIRE(plat::writeFileAtomic(
        conf_path, reinterpret_cast<const uint8_t*>(wired_body.data()), wired_body.size()));
    {
        // alpha.10 rule installed + flag present -> @ok + @info; config line shows the keys.
        FakeCompatSystemOps ops;
        ops.existing_paths.insert(cfg.usbcfg_rule_file);
        ops.existing_paths.insert(cfg.usb_own_file);
        ops.text_files[cfg.usbcfg_rule_file] = new_rule;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "usb_own");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(l->level));
        CHECK(l->detail.find("0600 root:root") != std::string::npos);
        CHECK(l->detail.find("usb_own_return=reset") != std::string::npos);
        REQUIRE(findLine(r, "usb_own_flag") != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
                 static_cast<int>(findLine(r, "usb_own_flag")->level));
        const plat::CompatLine* c = findLine(r, "config");
        REQUIRE(c != NULL);
        CHECK(c->detail.find("usb_own_isolate=1 usb_own_return=reset wired_current_ma=1000 "
                             "fast_reattach=1") != std::string::npos);
    }
    {
        // Pre-alpha.10 rule (hold only) -> @warn naming the missing ownership rule.
        FakeCompatSystemOps ops;
        ops.existing_paths.insert(cfg.usbcfg_rule_file);
        ops.text_files[cfg.usbcfg_rule_file] = old_rule;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        const plat::CompatLine* l = findLine(r, "usb_own");
        REQUIRE(l != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(l->level));
        CHECK(l->detail.find("pre-alpha.10") != std::string::npos);
        CHECK(l->detail.find("--reload-rules") != std::string::npos);
        CHECK(findLine(r, "usb_own_flag") == NULL);
        CHECK(!r.hasBlockingFailure());
    }
    {
        // Rule file missing / unreadable -> @warn.
        FakeCompatSystemOps ops;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn),
                 static_cast<int>(findLine(r, "usb_own")->level));
        CHECK(findLine(r, "usb_own")->detail.find("missing") != std::string::npos);
        FakeCompatSystemOps ops2;
        ops2.existing_paths.insert(cfg.usbcfg_rule_file);
        const plat::CompatReport r2 = plat::runCompatChecks(cfg, &ops2);
        CHECK(findLine(r2, "usb_own")->detail.find("unreadable") != std::string::npos);
    }
    {
        // usb_own_isolate=0 with ddp_handoff=0 and wired -> @warn; with ddp_handoff=1 -> @info.
        const std::string off = "wireless=0\nwired=1\nusb_own_isolate=0\nusb_own_return=chmod\n"
                                "wired_available_current_ma=1000\nwired_fast_reattach=0\n";
        REQUIRE(plat::writeFileAtomic(conf_path, reinterpret_cast<const uint8_t*>(off.data()),
                                      off.size()));
        FakeCompatSystemOps ops;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn),
                 static_cast<int>(findLine(r, "usb_own")->level));
        CHECK(findLine(r, "usb_own")->detail.find("Test A/A2") != std::string::npos);
        CHECK(findLine(r, "config")->detail.find("usb_own_isolate=0 usb_own_return=chmod "
                                                 "wired_current_ma=1000 fast_reattach=0") !=
              std::string::npos);
        const std::string off_ddp = "wireless=0\nwired=1\nusb_own_isolate=0\nddp_handoff=1\n";
        REQUIRE(plat::writeFileAtomic(conf_path, reinterpret_cast<const uint8_t*>(off_ddp.data()),
                                      off_ddp.size()));
        const plat::CompatReport r2 = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
                 static_cast<int>(findLine(r2, "usb_own")->level));
    }
    {
        // Wireless only: missing rule is informational.
        const std::string wl = "wireless=1\nwired=0\n";
        REQUIRE(plat::writeFileAtomic(conf_path, reinterpret_cast<const uint8_t*>(wl.data()),
                                      wl.size()));
        FakeCompatSystemOps ops;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo),
                 static_cast<int>(findLine(r, "usb_own")->level));
    }
    removeTempDir(dir);
}

TEST_CASE(compatRuntimeLibGroupTableCoversManifest) {
    size_t n = 0U;
    const plat::CompatLibGroupSpec* groups = plat::compatRuntimeLibGroups(n);
    CHECK_EQ(10U, n);
    size_t total_req_syms = 0U;
    for (size_t i = 0; i < n; ++i) {
        CHECK(groups[i].soname_count > 0U);
        total_req_syms += groups[i].required_symbol_count;
    }
    // 10 (asound) + 14 (xsvideo) + 2 (drm) + 6 (drm_omap) + 7 (vmost) + 4 (dns_sd) + 40 (dbus)
    // + 16 (wayland-client) + 2 (ivi-application) = 101
    CHECK_EQ(101U, total_req_syms);
}

#ifndef _WIN32
// Issue #58: every path that was tried has to be in the message, not only the first.
TEST_CASE(compatOpenLibraryListsEveryPathTried) {
    plat::PosixCompatSystemOps ops;
    const char* const names[2] = {"libentrycarplay-none.so.1", "libentrycarplay-none.so"};
    std::vector<std::string> dirs;
    dirs.push_back("/nonexistent-a");
    dirs.push_back("/nonexistent-b");
    void* handle = NULL;
    std::string loaded;
    std::string error;
    CHECK(!ops.openLibrary(names, 2U, dirs, handle, loaded, error));
    CHECK_EQ(0U, error.find("libentrycarplay-none.so.1: "));
    CHECK(error.find("; /nonexistent-a/libentrycarplay-none.so.1: ") != std::string::npos);
    CHECK(error.find("; /nonexistent-b/libentrycarplay-none.so.1: ") != std::string::npos);
    CHECK(error.find("; libentrycarplay-none.so: ") != std::string::npos);
    CHECK(error.find("; /nonexistent-b/libentrycarplay-none.so: ") != std::string::npos);
    // The path is not said twice.
    CHECK(error.find("libentrycarplay-none.so.1: libentrycarplay") == std::string::npos);

    for (int i = 0; i < 100; ++i) {
        dirs.push_back("/nonexistent-more");
    }
    CHECK(!ops.openLibrary(names, 2U, dirs, handle, loaded, error));
    CHECK(error.size() <= 1603U);
}

TEST_CASE(compatSaysWhenLibraryPathIsNotSet) {
    std::vector<uint8_t> raw;
    REQUIRE(plat::readFileBounded("scripts/deploy/entry-carplay.service", 16384U, raw) ==
            plat::kFileReadOk);
    const std::string unit(raw.begin(), raw.end());
    const std::string key = "Environment=LD_LIBRARY_PATH=";
    const size_t at = unit.find(key);
    REQUIRE(at != std::string::npos);
    const size_t from = at + key.size();
    const std::string value = unit.substr(from, unit.find('\n', from) - from);

    const char* old = getenv("LD_LIBRARY_PATH");
    const std::string saved = old != NULL ? old : "";
    FakeCompatSystemOps ops;
    plat::CompatCheckConfig cfg;
    cfg.config_file.clear();
    unsetenv("LD_LIBRARY_PATH");
    const plat::CompatReport without = plat::runCompatChecks(cfg, &ops);
    setenv("LD_LIBRARY_PATH", "/usr/lib", 1);
    const plat::CompatReport with = plat::runCompatChecks(cfg, &ops);
    if (old != NULL) {
        setenv("LD_LIBRARY_PATH", saved.c_str(), 1);
    } else {
        unsetenv("LD_LIBRARY_PATH");
    }
    const plat::CompatLine* line = findLine(without, "library_path");
    REQUIRE(line != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineInfo), static_cast<int>(line->level));
    CHECK_EQ("LD_LIBRARY_PATH is not set here; the service uses " + value, line->detail);
    CHECK(findLine(with, "library_path") == NULL);
}
#endif

TEST_CASE(compatDaemonBinaryCliSmoke) {
#ifdef _WIN32
    return;
#else
    const std::string dir = makeTempDir("compat_cli");
    const std::string state_file = plat::joinPath(dir, "state");
    std::vector<std::string> args;
    args.push_back("--self-check");
    args.push_back("--data-dir");
    args.push_back(dir);
    args.push_back("--state-file");
    args.push_back(state_file);
    args.push_back("--no-ilm-size");

    std::string out;
    plat::CommandReport rep;
    plat::runCommand(siblingDaemonPath(), args, out, 5000, &rep);
    CHECK_EQ(0, rep.spawn_error);
    // On a host box without car libs, exit_code is 1 due to @block lines; output must still be formatted.
    CHECK(rep.text.find("@ok|data_dir|") != std::string::npos);
    CHECK(rep.text.find("@ok|state_dir|") != std::string::npos);
    CHECK(rep.text.find("|libxsvideo|") != std::string::npos);
    CHECK(rep.text.find("@info|mfi_default|") != std::string::npos);
    CHECK(rep.text.find("|mfi|") != std::string::npos);

    // Passing --mfi-i2c /dev/null triggers @block|mfi| (not a character I2C device; no bus transaction)
    args.push_back("--mfi-i2c");
    args.push_back("/dev/null");
    std::string out_mfi;
    plat::CommandReport rep_mfi;
    plat::runCommand(siblingDaemonPath(), args, out_mfi, 5000, &rep_mfi);
    CHECK_EQ(0, rep_mfi.spawn_error);
    CHECK(rep_mfi.text.find("@block|mfi|") != std::string::npos);

    removeTempDir(dir);
#endif
}

TEST_CASE(compatMfiConfiguredAndOptInReadStates) {
    const std::string dir = makeTempDir("compat_mfi");
    const std::string conf_path = plat::joinPath(dir, "carplay.conf");
    const std::string cfg_body = "wired=1\nmfi_i2c=/dev/i2c-0:0x10\n";
    REQUIRE(plat::writeFileAtomic(
        conf_path, reinterpret_cast<const uint8_t*>(cfg_body.data()), cfg_body.size()));

    // 1. Configured via carplay.conf without compat_mfi_read -> @ok without bus read
    {
        FakeCompatSystemOps ops;
        plat::CompatCheckConfig cfg;
        cfg.data_dir = dir;
        cfg.config_file = conf_path;
        cfg.state_file = plat::joinPath(dir, "state");
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK(!r.hasBlockingFailure());
        CHECK(ops.mfi_query_called);
        CHECK(!ops.mfi_read_requested);
        const plat::CompatLine* mfi = findLine(r, "mfi");
        REQUIRE(mfi != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineOk), static_cast<int>(mfi->level));
    }

    // 1b. Not configured: wireless, also when only the menu switches it on, gets the default coprocessor
    // like wired; an empty value opts out
    for (int i = 0; i < 4; ++i) {
        const char* const bodies[] = {"wired=1\n", "wireless=1\n", "wireless=0\nwired=0\n",
                                      "wireless=1\nmfi_i2c=\n"};
        const bool expect_default = i < 3;
        const std::string body(bodies[i]);
        const std::string path = plat::joinPath(dir, "default.conf");
        REQUIRE(plat::writeFileAtomic(path, reinterpret_cast<const uint8_t*>(body.data()), body.size()));
        FakeCompatSystemOps ops;
        plat::CompatCheckConfig cfg;
        cfg.data_dir = dir;
        cfg.config_file = path;
        cfg.state_file = plat::joinPath(dir, "state");
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK_EQ(expect_default, findLine(r, "mfi_default") != NULL);
        CHECK_EQ(expect_default, ops.mfi_query_called);
    }

    // 2. Explicit CLI --no-mfi-i2c override suppresses carplay.conf mfi_i2c
    {
        FakeCompatSystemOps ops;
        plat::CompatCheckConfig cfg;
        cfg.data_dir = dir;
        cfg.config_file = conf_path;
        cfg.state_file = plat::joinPath(dir, "state");
        cfg.has_mfi_i2c_override = true;
        cfg.mfi_i2c_config.enabled = false;
        const plat::CompatReport r = plat::runCompatChecks(cfg, &ops);
        CHECK(!ops.mfi_query_called);
        const plat::CompatLine* mfi = findLine(r, "mfi");
        REQUIRE(mfi != NULL);
        CHECK_EQ(static_cast<int>(plat::kCompatLineInfo), static_cast<int>(mfi->level));
    }

    // 3. Explicit --compat-mfi-read succeeds -> @ok; fails reg read -> @warn
    {
        FakeCompatSystemOps ops;
        plat::CompatCheckConfig cfg;
        cfg.data_dir = dir;
        cfg.config_file = conf_path;
        cfg.state_file = plat::joinPath(dir, "state");
        cfg.compat_mfi_read = true;
        const plat::CompatReport r_ok = plat::runCompatChecks(cfg, &ops);
        CHECK(ops.mfi_read_requested);
        CHECK(!r_ok.hasBlockingFailure());
        CHECK_EQ(static_cast<int>(plat::kCompatLineOk),
                 static_cast<int>(findLine(r_ok, "mfi")->level));

        ops.mfi_read_ok = false;
        const plat::CompatReport r_warn = plat::runCompatChecks(cfg, &ops);
        CHECK(!r_warn.hasBlockingFailure());
        CHECK_EQ(static_cast<int>(plat::kCompatLineWarn),
                 static_cast<int>(findLine(r_warn, "mfi")->level));
    }

    // 4. Inaccessible device or failed I2C_FUNCS -> @block
    {
        FakeCompatSystemOps ops;
        ops.mfi_accessible = false;
        plat::CompatCheckConfig cfg;
        cfg.data_dir = dir;
        cfg.config_file = conf_path;
        cfg.state_file = plat::joinPath(dir, "state");
        const plat::CompatReport r_missing = plat::runCompatChecks(cfg, &ops);
        CHECK(r_missing.hasBlockingFailure());
        CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
                 static_cast<int>(findLine(r_missing, "mfi")->level));

        ops.mfi_accessible = true;
        ops.mfi_funcs_ok = false;
        const plat::CompatReport r_nofunc = plat::runCompatChecks(cfg, &ops);
        CHECK(r_nofunc.hasBlockingFailure());
        CHECK_EQ(static_cast<int>(plat::kCompatLineBlock),
                 static_cast<int>(findLine(r_nofunc, "mfi")->level));
    }

    removeTempDir(dir);
}

TEST_CASE(compatLockdownSslWarnsNonUsbAndBlocksUsb) {
    FakeCompatSystemOps ops;
    ops.lockdown_ssl_ok = false;

    plat::CompatCheckConfig cfg;
    cfg.config_file.clear();
    cfg.usb_mode = false;
    const plat::CompatReport r_non_usb = plat::runCompatChecks(cfg, &ops);
    CHECK(!r_non_usb.hasBlockingFailure());
    const plat::CompatLine* ssl_warn = findLine(r_non_usb, "lockdown_ssl");
    REQUIRE(ssl_warn != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineWarn), static_cast<int>(ssl_warn->level));

    cfg.usb_mode = true;
    const plat::CompatReport r_usb = plat::runCompatChecks(cfg, &ops);
    CHECK(r_usb.hasBlockingFailure());
    const plat::CompatLine* ssl_blk = findLine(r_usb, "lockdown_ssl");
    REQUIRE(ssl_blk != NULL);
    CHECK_EQ(static_cast<int>(plat::kCompatLineBlock), static_cast<int>(ssl_blk->level));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 0 && argv != NULL && argv[0] != NULL) {
        g_argv0_exe = argv[0];
    }
    return test_support::runAll("test_compat_check");
}
