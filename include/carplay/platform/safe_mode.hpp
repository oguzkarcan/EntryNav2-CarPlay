#ifndef CARPLAY_PLATFORM_SAFE_MODE_HPP
#define CARPLAY_PLATFORM_SAFE_MODE_HPP

// Safe-mode startup guards and persistent configuration for `carplayd`:
//   * `DaemonFileConfig` (`carplay.conf`): key=value settings defaulting wireless & wired
//     transports to DISABLED (`false`) and `detach_usbfs_driver` to `false`.
//   * Kill switch check (`killswitch` / `app.disable`): refuses startup immediately with a
//     clear diagnostic when present.
//   * `CrashLoopGuard`: records rapid startup timestamps in `/tmp` (cleared automatically on
//     reboot) and disables the daemon until reboot after N rapid crashes within a time window.

#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/platform/carplay_daemon.hpp"
#include "carplay/platform/ddp_handoff.hpp"
#include "carplay/platform/service_contract.hpp"
#include "carplay/platform/usb_own_isolate.hpp"

namespace carplay {
namespace platform {

struct DaemonFileConfig {
    bool loaded_from_file;
    bool enabled;
    bool wireless;
    bool wired;
    bool detach_usbfs_driver;
    bool usb_sysfs_config_fallback;   // `usb_sysfs_config_fallback` (default 0 since visit 6)
    bool usb_cfg_hold;                // `usb_cfg_hold` (default 1): udev revert-rule hold flag
    bool usb_own_isolate;             // `usb_own_isolate` (default 1, alpha.10): udev 0600 ownership
    UsbOwnReturn usb_own_return;      // `usb_own_return` reset|chmod|none (default reset, alpha.10)
    uint32_t wired_available_current_ma;  // `wired_available_current_ma` 500..2400 (default 1000)
    bool wired_fast_reattach;         // `wired_fast_reattach` (default 1, alpha.11)
    uint32_t usb_config_stable_ms;    // `usb_config_stable_ms` (0..5000, default 750)
    bool wired_firewall;              // `wired_firewall` (default 1; only acts when wired=1)
    bool wired_firewall_ipv4;         // `wired_firewall_ipv4` (default 0): also iptables
    bool wireless_firewall;           // `wireless_firewall` (default 1, alpha.9; only when wireless=1)
    bool wireless_firewall_ipv4;      // `wireless_firewall_ipv4` (default 1, alpha.9)
    bool bt_music_return;             // `bt_music_return` (default 0): sound again after coming back
    bool bt_dial;                     // `bt_dial` (default 1; wireless only): call the phone for CarPlay
    bool bt_dial_takeover;            // `bt_dial_takeover` (default 1): drop BMW Apps' link first
    std::string wired_firewall_ip6tables;  // `wired_firewall_ip6tables` absolute path override
    bool wired_ncm_class_requests;    // `wired_ncm_class_requests` (default 1, visit 9)
    bool wired_ncm_device_mac;        // `wired_ncm_device_mac` (default 1, visit 9)
    int log_level;                    // `log_level` debug|info|warn (default info, visit 9b)
    bool audio_over_bluetooth;        // `audio_output=bluetooth|carplay` (default bluetooth)
    std::vector<std::string> audio_main_pcm;  // `audio_main_pcm` comma list (empty = built-in)
    std::vector<std::string> audio_alt_pcm;   // `audio_alt_pcm` comma list (empty = built-in)
    bool vmost_audio_route;           // `vmost_audio_route` (default 1, alpha.9): OEM 0x315/0x31A
    uint32_t call_gain_db;            // `call_gain_db` (0..15, default 15): "Car speakers" calls only
    bool echo_cancel;                 // `echo_cancel` (default 1): "Car speakers" calls only
    uint32_t mic_gain_db;             // `mic_gain_db` (0..20, default 0): "Car speakers" calls only
    bool controller_touch;            // `controller_touch` (default 1): touch surface moves CarPlay (#54)
    bool release_bt_music;            // `release_bt_music` (default 0): "Car speakers" sessions only (#47)
    bool ddp_lend_back;               // `ddp_lend_back` (default 0 until verified, visit 10)
    uint32_t ddp_max_stopped_sec;     // `ddp_max_stopped_sec` (30..300, default 180, visit 10)

    bool has_control_port;
    uint16_t control_port;

    bool has_width;
    uint32_t width;
    bool has_height;
    uint32_t height;
    int32_t display_width_mm;   // 0 = auto from display profile
    int32_t display_height_mm;  // 0 = auto from display profile

    bool enable_video;
    bool enable_audio;
    bool enable_input;
    bool enable_control;
    bool touch_enabled;
    bool volume_pill;                 // `volume_pill` (default 1, alpha.12): Wayland/IVI pill
    bool oem_icon_visible;            // `oem_icon_visible` (default 1, alpha.12)
    std::string oem_icon;             // `oem_icon` custom square PNG path override (alpha.12)
    std::string oem_label;            // `oem_label` custom OEM icon label override (alpha.12)
    bool has_right_hand_drive;
    bool right_hand_drive;            // `right_hand_drive` optional override (alpha.13)
    std::string vehicle_model;        // `vehicle_model` optional override (alpha.13)
    bool kombi_nav;                   // `kombi_nav` (default 1, alpha.13): F-series MOST arrows
    uint32_t wireless_frame_pacing_ms;// `wireless_frame_pacing_ms` 0..50 (default 25, alpha.13)

    std::string usb_port;
    MfiI2cConfig mfi_i2c_config;
    bool mfi_i2c_set;                 // `mfi_i2c` key present (an empty value is an explicit opt-out)
    bool ddp_handoff;
    DdpRestoreMode ddp_restore;
    int crash_guard_max;
    int64_t crash_guard_window_sec;
    int64_t crash_guard_stable_sec;

    DaemonFileConfig()
        : loaded_from_file(false),
          enabled(true),
          wireless(false),
          wired(false),
          detach_usbfs_driver(false),
          usb_sysfs_config_fallback(false),
          usb_cfg_hold(true),
          usb_own_isolate(true),
          usb_own_return(kUsbOwnReturnReset),
          wired_available_current_ma(1000U),
          wired_fast_reattach(true),
          usb_config_stable_ms(750U),
          wired_firewall(true),
          wired_firewall_ipv4(false),
          wireless_firewall(true),
          wireless_firewall_ipv4(true),
          bt_music_return(false),
          bt_dial(true),
          bt_dial_takeover(true),
          wired_firewall_ip6tables(),
          wired_ncm_class_requests(true),
          wired_ncm_device_mac(true),
          log_level(2),
          audio_over_bluetooth(true),
          audio_main_pcm(),
          audio_alt_pcm(),
          vmost_audio_route(true),
          call_gain_db(15U),
          echo_cancel(true),
          mic_gain_db(0U),
          controller_touch(true),
          release_bt_music(false),
          ddp_lend_back(false),
          ddp_max_stopped_sec(180U),
          has_control_port(false),
          control_port(7000U),
          has_width(false),
          width(800U),
          has_height(false),
          height(480U),
          display_width_mm(0),
          display_height_mm(0),
          enable_video(true),
          enable_audio(true),
          enable_input(true),
          enable_control(true),
          touch_enabled(true),
          volume_pill(true),
          oem_icon_visible(true),
          oem_icon(),
          oem_label(),
          has_right_hand_drive(false),
          right_hand_drive(false),
          vehicle_model(),
          kombi_nav(true),
          wireless_frame_pacing_ms(25U),
          usb_port(),
          mfi_i2c_config(),
          mfi_i2c_set(false),
          ddp_handoff(false),
          ddp_restore(kDdpRestoreRebootPrompt),
          crash_guard_max(3),
          crash_guard_window_sec(120),
          crash_guard_stable_sec(120) {}
};

/// Parses a `key=value` configuration file (`#` comments, whitespace trimmed).
/// If the file does not exist, returns `true` leaving `out` at safe defaults
/// (`loaded_from_file = false`). Returns `false` on read/syntax/range errors.
bool loadDaemonConfigFile(const std::string& path,
                          DaemonFileConfig& out,
                          std::string& error_out);

/// Applies `DaemonFileConfig` fields onto `CarPlayDaemonConfig` (CLI flags should be
/// re-applied or parsed afterwards so explicit command-line overrides win).
void applyDaemonFileConfig(const DaemonFileConfig& file_cfg, CarPlayDaemonConfig& daemon_cfg);

/// Default MFi coprocessor used for CarPlay on HU_ENTRYNAV2 (verified on the reference car).
extern const char* const kDefaultMfiI2cSpec;

/// CarPlay cannot authenticate without the MFi coprocessor. When wired or wireless is enabled and
/// neither carplay.conf (`mfi_i2c` key, an empty value opts out) nor the CLI chose an MFi
/// setting, enable kDefaultMfiI2cSpec. Returns true when the default was applied.
bool applyMfiDefault(bool mfi_set_by_file, bool mfi_set_by_cli, CarPlayDaemonConfig& daemon_cfg);

/// Returns true if any kill-switch path exists on disk (`matched_path_out` receives it).
bool checkKillSwitch(const std::vector<std::string>& paths, std::string& matched_path_out);

struct CrashLoopGuardConfig {
    std::string guard_file;
    std::string disabled_file;
    int max_rapid_restarts;   // <= 0 disables the guard
    int64_t window_sec;       // sliding window for counting rapid restarts
    int64_t stable_sec;       // uptime after which rapid-restart history clears

    CrashLoopGuardConfig()
        : guard_file(contract::kCrashGuardFile),
          disabled_file(contract::kCrashDisabledFile),
          max_rapid_restarts(3),
          window_sec(120),
          stable_sec(120) {}
};

class CrashLoopGuard {
public:
    explicit CrashLoopGuard(const CrashLoopGuardConfig& config = CrashLoopGuardConfig());

    /// Called at daemon startup with monotonic seconds (`monotonicMillis() / 1000`).
    /// Returns false (with explanation in `reason_out`) if already disabled until reboot
    /// or if this start trips `max_rapid_restarts` inside `window_sec`.
    bool enterStartup(int64_t now_mono_sec, std::string& reason_out);

    /// Called once uptime >= `stable_sec`: clears rapid-restart history.
    bool markStable(int64_t now_mono_sec);

    /// Called on clean daemon shutdown (`SIGTERM`/`SIGINT`/`quit`/STOP): clears history.
    bool clearOnCleanExit();

    const CrashLoopGuardConfig& config() const { return config_; }

private:
    CrashLoopGuardConfig config_;
    int64_t start_sec_;
    bool stable_marked_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_SAFE_MODE_HPP
