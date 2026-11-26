// EntryNav2-CarPlay daemon (`carplayd`) entry point.

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <string>
#include <vector>

#include "carplay/platform/audio_route.hpp"
#include "carplay/platform/carplay_daemon.hpp"
#include "carplay/platform/compat_check.hpp"
#include "carplay/platform/evo_wlan.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/log_copy.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/usb_config_hold.hpp"
#include "carplay/platform/usb_update.hpp"
#include "carplay/platform/vehicle_license.hpp"
#include "carplay/platform/wired_firewall.hpp"
#include "carplay/platform/safe_mode.hpp"
#include "carplay/platform/sched_policy.hpp"
#include "carplay/platform/service_contract.hpp"

namespace {

// Only async-signal-safe work in the handler: the daemon tick polls this flag.
volatile sig_atomic_t g_stop_requested = 0;

void onSignal(int /*sig*/) { g_stop_requested = 1; }

bool parseUint(const char* s, unsigned long max_val, unsigned long& out) {
    if (!s || !*s || *s == '-') {
        return false;
    }
    char* end = NULL;
    errno = 0;
    const unsigned long v = strtoul(s, &end, 0);
    if (errno != 0 || !end || *end != '\0' || v > max_val) {
        return false;
    }
    out = v;
    return true;
}

class StableGuardTimer : public carplay::platform::TimerHandler {
public:
    explicit StableGuardTimer(carplay::platform::CrashLoopGuard& guard) : guard_(guard) {}
    virtual void onTimer(uint32_t /*timer_id*/) {
        const int64_t now_sec = carplay::platform::monotonicMillis() / 1000;
        if (guard_.markStable(now_sec)) {
            CARPLAY_LOG_INFO("safe_mode", "carplayd stable uptime reached; crash-loop guard cleared");
        }
    }

private:
    carplay::platform::CrashLoopGuard& guard_;
};

void printUsage(const char* argv0) {
    printf(
        "Usage: %s [options]\n"
        "  --port N               AirPlay control TCP port (default: 7000)\n"
        "  --data-dir PATH        Persistent data directory (default: %s)\n"
        "  --config PATH          Config file path (default: <data-dir>/carplay.conf)\n"
        "  --runtime-dir PATH     Runtime guard directory (default: /tmp)\n"
        "  --control-name NAME    Abstract Unix control socket name (default: %s)\n"
        "  --state-file PATH      Runtime state file path (default: %s)\n"
        "  --width W              Fallback display width in pixels (default: 800)\n"
        "  --height H             Fallback display height in pixels (default: 480)\n"
        "  --no-ilm-size          Do not query LayerManager for screen dimensions\n"
        "  --no-video             Disable hardware video sink (EvoVideo)\n"
        "  --no-audio             Disable ALSA audio playback & microphone capture\n"
        "  --no-input             Disable vMOST controller & UDP 30567 touchscreen\n"
        "  --no-control           Disable abstract Unix control channel\n"
        "  --no-touch             Advertise knob-only display profile\n"
        "  --volume-pill          Enable Wayland/IVI volume pill overlay (default, conf volume_pill=1)\n"
        "  --no-volume-pill       Disable Wayland/IVI volume pill overlay (fall back to dim/peek)\n"
        "  --wireless             Enable Wireless CarPlay (BT ALPS/RFCOMM + Wi-Fi AP + mDNS)\n"
        "  --no-wireless          Disable Wireless CarPlay (default)\n"
        "  --wired                Enable Wired USB CarPlay (usbfs + CDC-NCM/TAP)\n"
        "  --no-wired             Disable Wired USB CarPlay (default)\n"
        "  --mfi-i2c DEV[:ADDR]   Enable I2C MFi coprocessor auth (e.g. /dev/i2c-0:0x10; default off)\n"
        "  --no-mfi-i2c           Disable I2C MFi coprocessor auth (default)\n"
        "  --ddp-handoff          Opt-in: stop DDPServer cleanly before opening /dev/i2c-0\n"
        "  --no-ddp-handoff       Disable DDPServer handoff (default)\n"
        "  --ddp-restore MODE     DDP behavior on end: reboot_prompt (default) or none\n"
        "  --compat               Run dry-run vehicle compatibility self-check and exit\n"
        "  --self-check           Alias for --compat\n"
        "  --compat-mfi-read      With --compat and --mfi-i2c/mfi_i2c=, read CP reg 0x00 (risk: bus contention)\n"
        "  --vmost-audio-route    Ask vMOST for OEM CarPlay audio routes 0x315/0x31A (default, conf vmost_audio_route=1)\n"
        "  --no-vmost-audio-route Do not request vMOST audio routes\n"
        "  --audio-route build|remove HEX  Internal helper: one vMOST ConnectionMaster route request, then exit\n"
        "  --wlan-ap on|off WAIT_MS        Internal helper: one vMOST WLAN 0xA0.01 SelectWLANState3 request, then exit\n"
        "  --copy-logs            Copy diagnostic logs to a mounted USB stick and exit\n"
        "  --check-update         Verify a signed USB update archive without modifying / and exit\n"
        "  --install-update       Verify and atomically install a signed USB update archive, then reboot\n"
        "  --hwid                 Print this head unit's hardware fingerprint (HWID) and exit\n"
        "  --check-license        Verify <data-dir>/license.lic against this head unit and exit\n"
        "  --license-file PATH    Override license.lic path (default: <data-dir>/license.lic)\n"
        "  --firewall-cleanup     Remove the wired CarPlay ip6tables/iptables ACCEPT hole (ENTRYCARPLAY_IN/OUT) and exit\n"
        "  --service              Supervisor compatibility flag (default mode)\n"
        "  --version              Show version information and exit\n"
        "  --help                 Show this help message and exit\n",
        argv0,
        carplay::platform::contract::kDataDir,
        carplay::platform::contract::kControlName,
        carplay::platform::contract::kStateFile);
}

struct CliOverrides {
    bool firewall_cleanup;
    bool copy_logs;
    bool check_update;
    bool install_update;
    bool show_hwid;
    bool check_license;
    bool has_license_file;
    std::string license_file;
    bool has_sysfs_root;
    std::string sysfs_root;
    bool compat_mode;
    bool compat_mfi_read;
    bool has_port;
    uint16_t port;
    bool has_data_dir;
    std::string data_dir;
    bool has_config_path;
    std::string config_path;
    bool has_runtime_dir;
    std::string runtime_dir;
    bool has_control_name;
    std::string control_name;
    bool has_state_file;
    std::string state_file;
    bool has_width;
    uint32_t width;
    bool has_height;
    uint32_t height;
    bool no_ilm_size;
    bool no_video;
    bool no_audio;
    bool no_input;
    bool no_control;
    bool no_touch;
    bool has_volume_pill;
    bool volume_pill;
    bool has_wireless;
    bool wireless;
    bool has_wired;
    bool wired;
    bool has_mfi_i2c;
    carplay::platform::MfiI2cConfig mfi_i2c_config;
    bool has_ddp_handoff;
    bool has_vmost_audio_route;
    bool vmost_audio_route;
    bool ddp_handoff;
    bool has_ddp_restore;
    carplay::platform::DdpRestoreMode ddp_restore;

    CliOverrides()
        : firewall_cleanup(false),
          copy_logs(false),
          check_update(false),
          install_update(false),
          show_hwid(false),
          check_license(false),
          has_license_file(false),
          license_file(),
          has_sysfs_root(false),
          sysfs_root(),
          compat_mode(false),
          compat_mfi_read(false),
          has_port(false),
          port(7000U),
          has_data_dir(false),
          data_dir(carplay::platform::contract::kDataDir),
          has_config_path(false),
          config_path(),
          has_runtime_dir(false),
          runtime_dir("/tmp"),
          has_control_name(false),
          control_name(carplay::platform::contract::kControlName),
          has_state_file(false),
          state_file(carplay::platform::contract::kStateFile),
          has_width(false),
          width(800U),
          has_height(false),
          height(480U),
          no_ilm_size(false),
          no_video(false),
          no_audio(false),
          no_input(false),
          no_control(false),
          no_touch(false),
          has_volume_pill(false),
          volume_pill(true),
          has_wireless(false),
          wireless(false),
          has_wired(false),
          wired(false),
          has_mfi_i2c(false),
          mfi_i2c_config(),
          has_ddp_handoff(false),
          has_vmost_audio_route(false),
          vmost_audio_route(true),
          ddp_handoff(false),
          has_ddp_restore(false),
          ddp_restore(carplay::platform::kDdpRestoreRebootPrompt) {}
};

}  // namespace

int main(int argc, char** argv) {
    // alpha.9: vMOST route helper, spawned by carplayd itself (audio_route.hpp). libvmostclient
    // allows one connection per process and the daemon's belongs to EvoKnob. Nothing else of the
    // daemon starts here: no config, no crash guard, no hardware.
    if (argc == 4 && strcmp(argv[1], "--audio-route") == 0) {
        return carplay::platform::audioRouteHelperMain(argv[2], argv[3]);
    }
    // alpha.9: car-native Wi-Fi AP switch (vMOST WLAN 0xA0.01), same one-connection reason.
    if (argc == 4 && strcmp(argv[1], "--wlan-ap") == 0) {
        return carplay::platform::wlanApHelperMain(argv[2], argv[3]);
    }
    CliOverrides cli;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        const char* val = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            printUsage(argv[0]);
            return 0;
        } else if (strcmp(arg, "--version") == 0 || strcmp(arg, "-V") == 0) {
            printf("carplayd (EntryNav2-CarPlay) %s\n", carplay::platform::contract::kVersion);
            return 0;
        } else if (strcmp(arg, "--copy-logs") == 0) {
            cli.copy_logs = true;
        } else if (strcmp(arg, "--check-update") == 0) {
            cli.check_update = true;
        } else if (strcmp(arg, "--install-update") == 0) {
            cli.install_update = true;
        } else if (strcmp(arg, "--hwid") == 0) {
            cli.show_hwid = true;
        } else if (strcmp(arg, "--check-license") == 0) {
            cli.check_license = true;
        } else if (strcmp(arg, "--license-file") == 0 && val != NULL) {
            cli.has_license_file = true;
            cli.license_file = val;
            ++i;
        } else if (strcmp(arg, "--sysfs-root") == 0 && val != NULL &&
                   !carplay::platform::isCommercialLockCompiledIn()) {
            cli.has_sysfs_root = true;
            cli.sysfs_root = val;
            ++i;
        } else if (strcmp(arg, "--compat") == 0 || strcmp(arg, "--self-check") == 0) {
            cli.compat_mode = true;
        } else if (strcmp(arg, "--firewall-cleanup") == 0) {
            cli.firewall_cleanup = true;
        } else if (strcmp(arg, "--compat-mfi-read") == 0) {
            cli.compat_mfi_read = true;
        } else if (strcmp(arg, "--service") == 0) {
            // Accepted for supervisor invocation (`carplayd --service`).
        } else if (strcmp(arg, "--port") == 0 && val != NULL) {
            unsigned long p = 0;
            if (!parseUint(val, 65535UL, p)) {
                printUsage(argv[0]);
                return 2;
            }
            cli.has_port = true;
            cli.port = static_cast<uint16_t>(p);
            ++i;
        } else if (strcmp(arg, "--data-dir") == 0 && val != NULL) {
            cli.has_data_dir = true;
            cli.data_dir = val;
            ++i;
        } else if (strcmp(arg, "--config") == 0 && val != NULL) {
            cli.has_config_path = true;
            cli.config_path = val;
            ++i;
        } else if (strcmp(arg, "--runtime-dir") == 0 && val != NULL) {
            cli.has_runtime_dir = true;
            cli.runtime_dir = val;
            ++i;
        } else if (strcmp(arg, "--control-name") == 0 && val != NULL) {
            cli.has_control_name = true;
            cli.control_name = val;
            ++i;
        } else if (strcmp(arg, "--state-file") == 0 && val != NULL) {
            cli.has_state_file = true;
            cli.state_file = val;
            ++i;
        } else if (strcmp(arg, "--width") == 0 && val != NULL) {
            unsigned long w = 0;
            if (!parseUint(val, 2560UL, w) || w < 320UL) {
                printUsage(argv[0]);
                return 2;
            }
            cli.has_width = true;
            cli.width = static_cast<uint32_t>(w);
            ++i;
        } else if (strcmp(arg, "--height") == 0 && val != NULL) {
            unsigned long h = 0;
            if (!parseUint(val, 1600UL, h) || h < 240UL) {
                printUsage(argv[0]);
                return 2;
            }
            cli.has_height = true;
            cli.height = static_cast<uint32_t>(h);
            ++i;
        } else if (strcmp(arg, "--no-ilm-size") == 0) {
            cli.no_ilm_size = true;
        } else if (strcmp(arg, "--no-video") == 0) {
            cli.no_video = true;
        } else if (strcmp(arg, "--no-audio") == 0) {
            cli.no_audio = true;
        } else if (strcmp(arg, "--no-input") == 0) {
            cli.no_input = true;
        } else if (strcmp(arg, "--no-control") == 0) {
            cli.no_control = true;
        } else if (strcmp(arg, "--no-touch") == 0) {
            cli.no_touch = true;
        } else if (strcmp(arg, "--volume-pill") == 0) {
            cli.has_volume_pill = true;
            cli.volume_pill = true;
        } else if (strcmp(arg, "--no-volume-pill") == 0) {
            cli.has_volume_pill = true;
            cli.volume_pill = false;
        } else if (strcmp(arg, "--wireless") == 0) {
            cli.has_wireless = true;
            cli.wireless = true;
        } else if (strcmp(arg, "--no-wireless") == 0) {
            cli.has_wireless = true;
            cli.wireless = false;
        } else if (strcmp(arg, "--wired") == 0) {
            cli.has_wired = true;
            cli.wired = true;
        } else if (strcmp(arg, "--no-wired") == 0) {
            cli.has_wired = true;
            cli.wired = false;
        } else if (strncmp(arg, "--mfi-i2c=", 10) == 0 || (strcmp(arg, "--mfi-i2c") == 0 && val != NULL)) {
            const char* spec = (strncmp(arg, "--mfi-i2c=", 10) == 0) ? (arg + 10) : val;
            std::string mfi_err;
            if (!carplay::platform::parseMfiI2cSpec(spec, cli.mfi_i2c_config, &mfi_err)) {
                fprintf(stderr, "carplayd: invalid --mfi-i2c: %s\n", mfi_err.c_str());
                return 2;
            }
            cli.has_mfi_i2c = true;
            if (strncmp(arg, "--mfi-i2c=", 10) != 0) {
                ++i;
            }
        } else if (strcmp(arg, "--no-mfi-i2c") == 0) {
            cli.has_mfi_i2c = true;
            cli.mfi_i2c_config = carplay::platform::MfiI2cConfig();
            cli.mfi_i2c_config.enabled = false;
        } else if (strcmp(arg, "--ddp-handoff") == 0) {
            cli.has_ddp_handoff = true;
            cli.ddp_handoff = true;
        } else if (strcmp(arg, "--vmost-audio-route") == 0) {
            cli.has_vmost_audio_route = true;
            cli.vmost_audio_route = true;
        } else if (strcmp(arg, "--no-vmost-audio-route") == 0) {
            cli.has_vmost_audio_route = true;
            cli.vmost_audio_route = false;
        } else if (strcmp(arg, "--no-ddp-handoff") == 0) {
            cli.has_ddp_handoff = true;
            cli.ddp_handoff = false;
        } else if (strncmp(arg, "--ddp-restore=", 14) == 0 ||
                   (strcmp(arg, "--ddp-restore") == 0 && val != NULL)) {
            const char* mode_str = (strncmp(arg, "--ddp-restore=", 14) == 0) ? (arg + 14) : val;
            if (!carplay::platform::parseDdpRestoreMode(mode_str, cli.ddp_restore)) {
                fprintf(stderr, "carplayd: invalid --ddp-restore '%s' (expected reboot_prompt|none)\n",
                        mode_str);
                return 2;
            }
            cli.has_ddp_restore = true;
            if (strncmp(arg, "--ddp-restore=", 14) != 0) {
                ++i;
            }
        } else {
            fprintf(stderr, "carplayd: unknown option: %s\n", arg);
            printUsage(argv[0]);
            return 2;
        }
    }

#ifndef _WIN32
    setenv("XDG_RUNTIME_DIR", "/run/system/0", 0);
    signal(SIGPIPE, SIG_IGN);
#endif

    const std::string resolved_config =
        cli.has_config_path ? cli.config_path
                            : carplay::platform::joinPath(cli.data_dir, "carplay.conf");

    if (cli.copy_logs) {
        return carplay::platform::copyLogsToUsbMain(cli.data_dir);
    }
    if (cli.check_update) {
        return carplay::platform::checkUpdateFromUsbMain(cli.data_dir);
    }
    if (cli.install_update) {
        return carplay::platform::installUpdateFromUsbMain(cli.data_dir);
    }

    const std::string resolved_license =
        cli.has_license_file ? cli.license_file
                             : carplay::platform::joinPath(cli.data_dir,
                                                           carplay::platform::kLicenseFileName);
    const std::string resolved_sysfs =
        carplay::platform::isCommercialLockCompiledIn() ? std::string() : cli.sysfs_root;

    if (cli.show_hwid) {
        carplay::platform::VehicleHardwareFingerprint fp;
        std::string err;
        if (!carplay::platform::readVehicleHardwareFingerprint(resolved_sysfs, fp, err)) {
            fprintf(stderr, "carplayd: --hwid failed: %s\n", err.c_str());
            return 1;
        }
        printf("HWID=%s\nSHORT=%s\nMMC=%s\nETH=%s\n",
               fp.hwid_hex.c_str(), fp.hwid_short.c_str(),
               fp.mmc_id.c_str(), fp.eth_mac.c_str());
        return 0;
    }

    if (cli.check_license) {
        carplay::platform::VehicleLicense lic;
        std::string err;
        const carplay::platform::LicenseVerifyResult lres =
            carplay::platform::verifyVehicleLicenseFile(resolved_license, resolved_sysfs, lic, err);
        if (lres != carplay::platform::kLicenseValid) {
            printf("@block|license|%s: %s\n",
                   carplay::platform::licenseVerifyResultName(lres), err.c_str());
            return carplay::platform::kLicenseExitDenied;
        }
        printf("@ok|license|id=%s dealer=%s hwid=%s features=%s issued=%s\n",
               lic.license_id.c_str(), lic.dealer_id.c_str(), lic.hwid_hex.c_str(),
               lic.features.c_str(), lic.issued.c_str());
        return 0;
    }

    if (cli.firewall_cleanup) {
        // systemd ExecStopPost / HMI reaper after an abnormal exit / manual recovery. Removes only
        // our ENTRYCARPLAY_IN/OUT chains and their INPUT/OUTPUT jumps, for both families; BMW
        // chains and policies are never touched. Bounded (no reactor loop needed).
        carplay::platform::DaemonFileConfig fw_file_cfg;
        std::string fw_err;
        if (!carplay::platform::loadDaemonConfigFile(resolved_config, fw_file_cfg, fw_err)) {
            fprintf(stderr, "carplayd: --firewall-cleanup: ignoring invalid config (%s)\n",
                    fw_err.c_str());
            fw_file_cfg = carplay::platform::DaemonFileConfig();
        }
        carplay::platform::WiredFirewallConfig fw_cfg;
        fw_cfg.enabled = true;
        fw_cfg.ipv6 = true;
        fw_cfg.ipv4 = true;
        fw_cfg.ip6tables_path = fw_file_cfg.wired_firewall_ip6tables;
        carplay::platform::Reactor fw_reactor;
        carplay::platform::WiredFirewall fw(fw_reactor, fw_cfg);
        const bool wired_ok = fw.cleanupSync(6000);
        // alpha.9: the wireless AP hole (ENTRYCARPLAY_WIN/WOUT) as well.
        carplay::platform::WiredFirewallConfig wfw_cfg = carplay::platform::makeWirelessFirewallConfig();
        wfw_cfg.ip6tables_path = fw_file_cfg.wired_firewall_ip6tables;
        carplay::platform::WiredFirewall wfw(fw_reactor, wfw_cfg);
        const bool wireless_ok = wfw.cleanupSync(6000);
        return (wired_ok && wireless_ok) ? 0 : 1;
    }

    if (cli.compat_mode) {
        carplay::platform::CompatCheckConfig compat_cfg;
        compat_cfg.data_dir = cli.data_dir;
        compat_cfg.state_file = cli.state_file;
        compat_cfg.config_file = resolved_config;
        compat_cfg.check_ilm = !cli.no_ilm_size;
        if (cli.has_wired && cli.wired && (!cli.has_wireless || !cli.wireless)) {
            compat_cfg.usb_mode = true;
        }
        if (cli.has_mfi_i2c) {
            compat_cfg.has_mfi_i2c_override = true;
            compat_cfg.mfi_i2c_config = cli.mfi_i2c_config;
        }
        compat_cfg.compat_mfi_read = cli.compat_mfi_read;
        const carplay::platform::CompatReport report =
            carplay::platform::runCompatChecks(compat_cfg);
        const std::string text = report.format();
        fwrite(text.data(), 1U, text.size(), stdout);
        fflush(stdout);
        return report.exitCode();
    }

    // 0. Never run real-time: drop an RT policy inherited from the spawning HMI thread before any
    //    worker thread exists (visit 5 RT throttling; carplayd is poll()/reactor driven).
    {
        const carplay::platform::SchedPolicyReport sched =
            carplay::platform::normalizeProcessScheduling();
        const std::string text = carplay::platform::formatSchedPolicyReport(sched);
        if (sched.was_realtime) {
            CARPLAY_LOG_WARN("daemon", "scheduling: %s", text.c_str());
        } else {
            CARPLAY_LOG_INFO("daemon", "scheduling: %s", text.c_str());
        }
    }

    // 0b. Crash recovery: a USB configuration hold flag left by a previous carplayd that died
    //     without cleaning up would keep BMW's udev revert rule suppressed (visit 6).
    const std::string usbcfg_hold_path =
        cli.has_runtime_dir
            ? carplay::platform::joinPath(cli.runtime_dir, "entry-carplayd-usbcfg-hold")
            : std::string(carplay::platform::contract::kUsbCfgHoldFile);
    carplay::platform::UsbConfigHold::removeStale(usbcfg_hold_path, "carplayd startup");
    // 0c. alpha.10 Path A: same for the USB ownership flag (while it exists, new Apple USB nodes
    //     are 0600 root:root and BMW MediaPlayer cannot open them).
    const std::string usb_own_path =
        cli.has_runtime_dir
            ? carplay::platform::joinPath(cli.runtime_dir, "entry-carplayd-usbown")
            : std::string(carplay::platform::usb_own::kFlagFile);
    carplay::platform::UsbConfigHold::removeStale(usb_own_path, "carplayd startup", "usbown");

    // 1. Load persistent configuration file (defaults: wireless=false, wired=false).
    carplay::platform::DaemonFileConfig file_cfg;
    std::string cfg_err;
    if (!carplay::platform::loadDaemonConfigFile(resolved_config, file_cfg, cfg_err)) {
        CARPLAY_LOG_ERROR("safe_mode", "carplayd: invalid config %s", cfg_err.c_str());
        fprintf(stderr, "carplayd: invalid config: %s\n", cfg_err.c_str());
        return 78;
    }

    // 2. Kill switch check (refuse immediately before touching hardware or crash-loop guard).
    if (!file_cfg.enabled) {
        CARPLAY_LOG_ERROR("safe_mode", "carplayd: disabled via enabled=0 in %s; exiting immediately",
                          resolved_config.c_str());
        fprintf(stderr, "carplayd: disabled via enabled=0 in %s\n", resolved_config.c_str());
        return 78;
    }
    {
        std::vector<std::string> ks_paths;
        ks_paths.push_back(carplay::platform::joinPath(cli.data_dir, "killswitch"));
        ks_paths.push_back(carplay::platform::joinPath(cli.data_dir, "app.disable"));
        if (!cli.has_data_dir) {
            ks_paths.push_back(carplay::platform::contract::kKillSwitch);
            ks_paths.push_back(carplay::platform::contract::kAppDisable);
        }
        std::string matched_ks;
        if (carplay::platform::checkKillSwitch(ks_paths, matched_ks)) {
            CARPLAY_LOG_ERROR("safe_mode",
                              "carplayd: kill switch file present (%s); exiting immediately",
                              matched_ks.c_str());
            fprintf(stderr, "carplayd: kill switch present (%s); exiting immediately\n",
                    matched_ks.c_str());
            return 78;
        }
    }

    // 2b. Per-vehicle hardware-bound Ed25519 license & mutual binary integrity check
    //     (enforced on commercial builds before crash-loop guard).
    if (carplay::platform::isLicenseEnforcementCompiledIn()) {
        carplay::platform::VehicleLicense lic;
        std::string lic_err;
        const carplay::platform::LicenseVerifyResult lres =
            carplay::platform::verifyVehicleLicenseFile(resolved_license, resolved_sysfs, lic, lic_err);
        if (lres != carplay::platform::kLicenseValid) {
#if defined(CARPLAY_COMMERCIAL_LOCK) && (CARPLAY_COMMERCIAL_LOCK != 0)
            CARPLAY_LOG_ERROR("daemon", "init check failed (%d)", static_cast<int>(lres));
#else
            CARPLAY_LOG_ERROR("license", "carplayd: license denied (%s): %s",
                              carplay::platform::licenseVerifyResultName(lres), lic_err.c_str());
            fprintf(stderr, "carplayd: license denied (%s): %s\n",
                    carplay::platform::licenseVerifyResultName(lres), lic_err.c_str());
#endif
            return carplay::platform::kLicenseExitDenied;
        }
        if (carplay::platform::isCommercialLockCompiledIn()) {
            std::string int_err;
            if (!carplay::platform::verifyPeerBinaryIntegrity(
                    carplay::platform::contract::kIntegrityFile,
                    carplay::platform::contract::kPluginSharedLib,
                    false, int_err, NULL)) {
                CARPLAY_LOG_ERROR("daemon", "init check failed (6:%s)", int_err.c_str());
                return carplay::platform::kLicenseExitDenied;
            }
        }
#if !defined(CARPLAY_COMMERCIAL_LOCK) || (CARPLAY_COMMERCIAL_LOCK == 0)
        CARPLAY_LOG_INFO("license", "carplayd: license valid id=%s dealer=%s features=%s",
                         lic.license_id.c_str(), lic.dealer_id.c_str(), lic.features.c_str());
#endif
    }

    // 3. Crash-loop guard (disables until reboot after N rapid starts within window).
    carplay::platform::CrashLoopGuardConfig guard_cfg;
    if (cli.has_runtime_dir) {
        guard_cfg.guard_file = carplay::platform::joinPath(cli.runtime_dir, "entry-carplay-crash-guard");
        guard_cfg.disabled_file =
            carplay::platform::joinPath(cli.runtime_dir, "entry-carplay-disabled-until-reboot");
    }
    guard_cfg.max_rapid_restarts = file_cfg.crash_guard_max;
    guard_cfg.window_sec = file_cfg.crash_guard_window_sec;
    guard_cfg.stable_sec = file_cfg.crash_guard_stable_sec;

    carplay::platform::CrashLoopGuard crash_guard(guard_cfg);
    {
        std::string guard_reason;
        const int64_t now_mono_sec = carplay::platform::monotonicMillis() / 1000;
        if (!crash_guard.enterStartup(now_mono_sec, guard_reason)) {
            CARPLAY_LOG_ERROR("safe_mode", "carplayd: %s", guard_reason.c_str());
            fprintf(stderr, "carplayd: %s\n", guard_reason.c_str());
            return 75;
        }
    }

    // 4. Assemble daemon config: safe defaults -> carplay.conf -> explicit CLI overrides.
    carplay::platform::CarPlayDaemonConfig cfg;
    carplay::platform::applyDaemonFileConfig(file_cfg, cfg);
    carplay::platform::setLogLevel(static_cast<carplay::platform::LogLevel>(file_cfg.log_level));
    if (file_cfg.log_level != carplay::platform::kLogInfo) {
        CARPLAY_LOG_WARN("daemon", "log_level=%s from %s",
                         file_cfg.log_level >= carplay::platform::kLogDebug ? "debug" : "warn",
                         resolved_config.c_str());
    }
    if (file_cfg.usb_cfg_hold) {
        cfg.connectivity_config.usb_bridge_config.usbcfg_hold_path = usbcfg_hold_path;
    }
    if (file_cfg.usb_own_isolate) {
        cfg.connectivity_config.usb_own_flag_path = usb_own_path;
    }

    if (cli.has_data_dir) {
        cfg.data_dir = cli.data_dir;
    }
    if (cli.has_license_file) {
        cfg.license_file = cli.license_file;
    }
    if (cli.has_sysfs_root && !carplay::platform::isCommercialLockCompiledIn()) {
        cfg.license_sysfs_root = cli.sysfs_root;
    }
    // iDrive menu "USB cable instead of wireless" checkbox writes <data_dir>/usb.
    // Honor it when explicit CLI --wired/--wireless flags were not supplied.
    if (!cli.has_wired && !cli.has_wireless) {
        const std::string usb_flag = carplay::platform::joinPath(cfg.data_dir, "usb");
        if (carplay::platform::pathExists(usb_flag)) {
            cfg.enable_wired = true;
            cfg.connectivity_config.enable_wired = true;
            cfg.enable_wireless = false;
            cfg.connectivity_config.enable_wireless = false;
            CARPLAY_LOG_INFO("daemon", "USB flag %s present: forcing wired=1 wireless=0",
                             usb_flag.c_str());
        }
    }
    if (cli.has_control_name) {
        cfg.control_name = cli.control_name;
    }
    if (cli.has_state_file) {
        cfg.state_file = cli.state_file;
    }
    if (cli.has_port) {
        cfg.control_port = cli.port;
    }
    if (cli.has_width) {
        cfg.fallback_width = cli.width;
    }
    if (cli.has_height) {
        cfg.fallback_height = cli.height;
    }
    if (cli.no_ilm_size) {
        cfg.query_display_from_ilm = false;
    }
    if (cli.no_video) {
        cfg.enable_video = false;
    }
    if (cli.no_audio) {
        cfg.enable_audio = false;
    }
    if (cli.no_input) {
        cfg.enable_input = false;
    }
    if (cli.no_control) {
        cfg.enable_control = false;
    }
    if (cli.no_touch) {
        cfg.touch_enabled = false;
    }
    if (cli.has_volume_pill) {
        cfg.enable_volume_pill = cli.volume_pill;
    }
    if (cli.has_wireless) {
        cfg.enable_wireless = cli.wireless;
        cfg.connectivity_config.enable_wireless = cli.wireless;
    }
    if (cli.has_wired) {
        cfg.enable_wired = cli.wired;
        cfg.connectivity_config.enable_wired = cli.wired;
    }
    if (cli.has_mfi_i2c) {
        cfg.mfi_i2c_config = cli.mfi_i2c_config;
        if (cli.mfi_i2c_config.enabled && !cli.mfi_i2c_config.device_path.empty()) {
            cfg.ddp_handoff_config.i2c_device_path = cli.mfi_i2c_config.device_path;
        }
    }
    if (cli.has_ddp_handoff) {
        cfg.ddp_handoff_config.enabled = cli.ddp_handoff;
    }
    if (cli.has_vmost_audio_route) {
        cfg.vmost_audio_route = cli.vmost_audio_route;
    }
    if (cli.has_ddp_restore) {
        cfg.ddp_handoff_config.restore_mode = cli.ddp_restore;
    }

    signal(SIGINT, &onSignal);
    signal(SIGTERM, &onSignal);

    cfg.stop_flag = &g_stop_requested;
    if (cfg.tick_interval_ms <= 0) {
        cfg.tick_interval_ms = 100;  // the tick is what observes stop_flag
    }

    carplay::platform::CarPlayDaemon daemon(cfg);
    if (!daemon.start()) {
        return 1;
    }

    StableGuardTimer stable_timer(crash_guard);
    uint32_t stable_tid = carplay::platform::Reactor::kNoTimer;
    if (guard_cfg.stable_sec > 0 && guard_cfg.max_rapid_restarts > 0) {
        stable_tid = daemon.reactor().startTimer(guard_cfg.stable_sec * 1000, 0, &stable_timer);
    }

    daemon.reactor().run();

    if (stable_tid != carplay::platform::Reactor::kNoTimer) {
        daemon.reactor().cancelTimer(stable_tid);
    }
    const bool startup_failed = daemon.hasStartupFailure();
    daemon.stop();
    if (startup_failed) {
        return 1;
    }
    crash_guard.clearOnCleanExit();
    return 0;
}
