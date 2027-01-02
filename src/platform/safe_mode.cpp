#include "carplay/platform/safe_mode.hpp"

#include "carplay/platform/usb_config_hold.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sstream>

#include "carplay/platform/evo_mic.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/usb_host.hpp"

namespace carplay {
namespace platform {

namespace {

static const size_t kMaxConfigFileBytes = 65536U;
static const size_t kMaxGuardFileBytes = 16384U;

std::string trimAscii(const std::string& s) {
    size_t b = 0U;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1U] == ' ' || s[e - 1U] == '\t' || s[e - 1U] == '\r' || s[e - 1U] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

bool parseBoolValue(const std::string& v, bool& out) {
    if (v == "1" || v == "true" || v == "TRUE" || v == "yes" || v == "YES" || v == "on" || v == "ON") {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "FALSE" || v == "no" || v == "NO" || v == "off" || v == "OFF") {
        out = false;
        return true;
    }
    return false;
}

bool parseUintRange(const std::string& v, unsigned long min_val, unsigned long max_val, unsigned long& out) {
    if (v.empty() || v[0] == '-') {
        return false;
    }
    char* end = NULL;
    errno = 0;
    const unsigned long val = strtoul(v.c_str(), &end, 10);
    if (errno != 0 || end == NULL || *end != '\0' || val < min_val || val > max_val) {
        return false;
    }
    out = val;
    return true;
}

}  // namespace

namespace {
// Comma list of ALSA PCM names: [A-Za-z0-9_.:-], 1..8 entries, each 1..64 chars.
bool parsePcmList(const std::string& val, std::vector<std::string>& out) {
    out.clear();
    std::string cur;
    for (size_t i = 0; i <= val.size(); ++i) {
        const char ch = (i < val.size()) ? val[i] : ',';
        if (ch == ',') {
            if (cur.empty() || cur.size() > 64U) {
                return false;
            }
            out.push_back(cur);
            cur.clear();
            continue;
        }
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == ':' ||
                        ch == '-';
        if (!ok) {
            return false;
        }
        cur += ch;
    }
    return !out.empty() && out.size() <= 8U;
}
}  // namespace

/// Settings that only test versions had. An update keeps carplay.conf, so they can still be in it.
static bool isTestVersionKey(const std::string& key) {
    static const char* const kKeys[] = {"cluster_title", "voice_key_idrive", "wifi_backend",
                                        "wifi_channel",  "wifi_country",     "wifi_dhcp",
                                        "wifi_interface"};
    for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) {
        if (key == kKeys[i]) {
            return true;
        }
    }
    return false;
}

bool loadDaemonConfigFile(const std::string& path,
                          DaemonFileConfig& out,
                          std::string& error_out) {
    out = DaemonFileConfig();
    error_out.clear();
    if (path.empty()) {
        return true;
    }

    std::vector<uint8_t> bytes;
    const FileReadResult rr = readFileBounded(path, kMaxConfigFileBytes, bytes);
    if (rr == kFileMissing) {
        return true;
    }
    if (rr == kFileTooLarge) {
        error_out = path + " exceeds max config size";
        return false;
    }
    if (rr != kFileReadOk) {
        error_out = path + " unreadable";
        return false;
    }

    out.loaded_from_file = true;
    const std::string content(bytes.empty() ? std::string()
                                            : std::string(reinterpret_cast<const char*>(&bytes[0]), bytes.size()));
    std::istringstream iss(content);
    std::string raw_line;
    unsigned lineno = 0U;
    while (std::getline(iss, raw_line)) {
        ++lineno;
        // Strip inline comments only if preceded by start of line or whitespace.
        std::string line = raw_line;
        const size_t hash = line.find('#');
        if (hash != std::string::npos) {
            line.erase(hash);
        }
        line = trimAscii(line);
        if (line.empty()) {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            std::ostringstream err;
            err << path << ":" << lineno << ": expected key=value";
            error_out = err.str();
            return false;
        }
        const std::string key = trimAscii(line.substr(0, eq));
        const std::string val = trimAscii(line.substr(eq + 1U));
        if (key.empty()) {
            std::ostringstream err;
            err << path << ":" << lineno << ": empty key";
            error_out = err.str();
            return false;
        }

        bool b = false;
        unsigned long u = 0UL;
        if (key == "enabled") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for enabled";
                return false;
            }
            out.enabled = b;
        } else if (key == "wireless") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wireless";
                return false;
            }
            out.wireless = b;
        } else if (key == "wired") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wired";
                return false;
            }
            out.wired = b;
        } else if (key == "detach_usbfs_driver") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for detach_usbfs_driver";
                return false;
            }
            out.detach_usbfs_driver = b;
        } else if (key == "usb_sysfs_config_fallback") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for usb_sysfs_config_fallback";
                return false;
            }
            out.usb_sysfs_config_fallback = b;
        } else if (key == "usb_cfg_hold") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for usb_cfg_hold";
                return false;
            }
            out.usb_cfg_hold = b;
        } else if (key == "usb_own_isolate") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for usb_own_isolate";
                return false;
            }
            out.usb_own_isolate = b;
        } else if (key == "usb_own_return") {
            UsbOwnReturn r = kUsbOwnReturnReset;
            if (!parseUsbOwnReturn(val, r)) {
                error_out = path + ": invalid usb_own_return (reset|chmod|none)";
                return false;
            }
            out.usb_own_return = r;
        } else if (key == "wired_available_current_ma") {
            if (!parseUintRange(val, 500UL, 2400UL, u)) {
                error_out = path + ": invalid wired_available_current_ma (500..2400)";
                return false;
            }
            out.wired_available_current_ma = static_cast<uint32_t>(u);
        } else if (key == "wired_fast_reattach") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wired_fast_reattach";
                return false;
            }
            out.wired_fast_reattach = b;
        } else if (key == "usb_config_stable_ms") {
            if (!parseUintRange(val, 0UL, 5000UL, u)) {
                error_out = path + ": invalid usb_config_stable_ms (0..5000)";
                return false;
            }
            out.usb_config_stable_ms = static_cast<uint32_t>(u);
        } else if (key == "wired_firewall") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wired_firewall";
                return false;
            }
            out.wired_firewall = b;
        } else if (key == "wired_firewall_ipv4") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wired_firewall_ipv4";
                return false;
            }
            out.wired_firewall_ipv4 = b;
        } else if (key == "wireless_firewall") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wireless_firewall";
                return false;
            }
            out.wireless_firewall = b;
        } else if (key == "wireless_firewall_ipv4") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wireless_firewall_ipv4";
                return false;
            }
            out.wireless_firewall_ipv4 = b;
        } else if (key == "wired_firewall_ip6tables") {
            if (!val.empty() && (val[0] != '/' || val.find("..") != std::string::npos ||
                                 val.find_first_of(" \t;|&$`'\"") != std::string::npos)) {
                error_out = path + ": invalid wired_firewall_ip6tables (absolute path expected)";
                return false;
            }
            out.wired_firewall_ip6tables = val;
        } else if (key == "wired_ncm_class_requests") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wired_ncm_class_requests";
                return false;
            }
            out.wired_ncm_class_requests = b;
        } else if (key == "audio_output") {
            if (val == "carplay") {
                out.audio_over_bluetooth = false;
            } else if (val == "bluetooth") {
                out.audio_over_bluetooth = true;
            } else {
                error_out = path + ": invalid audio_output (carplay|bluetooth)";
                return false;
            }
        } else if (key == "audio_main_pcm" || key == "audio_alt_pcm") {
            std::vector<std::string> list;
            if (!parsePcmList(val, list)) {
                error_out = path + ": invalid " + key + " (comma list of ALSA PCM names)";
                return false;
            }
            (key == "audio_main_pcm" ? out.audio_main_pcm : out.audio_alt_pcm) = list;
        } else if (key == "vmost_audio_route") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for vmost_audio_route";
                return false;
            }
            out.vmost_audio_route = b;
        } else if (key == "call_gain_db") {
            if (!parseUintRange(val, 0UL, static_cast<unsigned long>(kMaxCallGainDb), u)) {
                error_out = path + ": invalid call_gain_db (0..15)";
                return false;
            }
            out.call_gain_db = static_cast<uint32_t>(u);
        } else if (key == "release_bt_music") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for release_bt_music";
                return false;
            }
            out.release_bt_music = b;
        } else if (key == "echo_cancel") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for echo_cancel";
                return false;
            }
            out.echo_cancel = b;
        } else if (key == "mic_gain_db") {
            if (!parseUintRange(val, 0UL, static_cast<unsigned long>(kMaxMicGainDb), u)) {
                error_out = path + ": invalid mic_gain_db (0..20)";
                return false;
            }
            out.mic_gain_db = static_cast<uint32_t>(u);
        } else if (key == "controller_touch") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for controller_touch";
                return false;
            }
            out.controller_touch = b;
        } else if (key == "ddp_lend_back") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for ddp_lend_back";
                return false;
            }
            out.ddp_lend_back = b;
        } else if (key == "ddp_max_stopped_sec") {
            if (!parseUintRange(val, 30UL, 300UL, u)) {
                error_out = path + ": invalid ddp_max_stopped_sec (30..300)";
                return false;
            }
            out.ddp_max_stopped_sec = static_cast<uint32_t>(u);
        } else if (key == "log_level") {
            if (val == "debug") {
                out.log_level = 3;
            } else if (val == "info") {
                out.log_level = 2;
            } else if (val == "warn") {
                out.log_level = 1;
            } else {
                error_out = path + ": invalid log_level (debug|info|warn)";
                return false;
            }
        } else if (key == "wired_ncm_device_mac") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for wired_ncm_device_mac";
                return false;
            }
            out.wired_ncm_device_mac = b;
        } else if (key == "port") {
            if (!parseUintRange(val, 1UL, 65535UL, u)) {
                error_out = path + ": invalid port";
                return false;
            }
            out.has_control_port = true;
            out.control_port = static_cast<uint16_t>(u);
        } else if (key == "width") {
            if (!parseUintRange(val, 320UL, 2560UL, u)) {
                error_out = path + ": invalid width";
                return false;
            }
            out.has_width = true;
            out.width = static_cast<uint32_t>(u);
        } else if (key == "height") {
            if (!parseUintRange(val, 240UL, 1600UL, u)) {
                error_out = path + ": invalid height";
                return false;
            }
            out.has_height = true;
            out.height = static_cast<uint32_t>(u);
        } else if (key == "display_width_mm") {
            if (!parseUintRange(val, 10UL, 1000UL, u)) {
                error_out = path + ": invalid display_width_mm";
                return false;
            }
            out.display_width_mm = static_cast<int32_t>(u);
        } else if (key == "display_height_mm") {
            if (!parseUintRange(val, 10UL, 1000UL, u)) {
                error_out = path + ": invalid display_height_mm";
                return false;
            }
            out.display_height_mm = static_cast<int32_t>(u);
        } else if (key == "video") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for video";
                return false;
            }
            out.enable_video = b;
        } else if (key == "audio") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for audio";
                return false;
            }
            out.enable_audio = b;
        } else if (key == "input") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for input";
                return false;
            }
            out.enable_input = b;
        } else if (key == "control") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for control";
                return false;
            }
            out.enable_control = b;
        } else if (key == "touch") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for touch";
                return false;
            }
            out.touch_enabled = b;
        } else if (key == "volume_pill") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for volume_pill";
                return false;
            }
            out.volume_pill = b;
        } else if (key == "oem_icon_visible") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for oem_icon_visible";
                return false;
            }
            out.oem_icon_visible = b;
        } else if (key == "oem_icon") {
            if (!val.empty() && (val[0] != '/' || val.find("..") != std::string::npos ||
                                 val.find_first_of("\t\r\n") != std::string::npos)) {
                error_out = path + ": invalid oem_icon (absolute path expected)";
                return false;
            }
            out.oem_icon = val;
        } else if (key == "oem_label") {
            if (val.size() > 32U) {
                error_out = path + ": invalid oem_label (max 32 characters)";
                return false;
            }
            for (size_t i = 0; i < val.size(); ++i) {
                const unsigned char ch = static_cast<unsigned char>(val[i]);
                if (ch < 0x20U || ch > 0x7EU) {
                    error_out = path + ": invalid oem_label (printable ASCII expected)";
                    return false;
                }
            }
            out.oem_label = val;
        } else if (key == "right_hand_drive") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for right_hand_drive";
                return false;
            }
            out.has_right_hand_drive = true;
            out.right_hand_drive = b;
        } else if (key == "vehicle_model") {
            if (val.size() > 48U) {
                error_out = path + ": invalid vehicle_model (max 48 characters)";
                return false;
            }
            for (size_t i = 0; i < val.size(); ++i) {
                const unsigned char ch = static_cast<unsigned char>(val[i]);
                if (ch < 0x20U || ch > 0x7EU) {
                    error_out = path + ": invalid vehicle_model (printable ASCII expected)";
                    return false;
                }
            }
            out.vehicle_model = val;
        } else if (key == "kombi_nav") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for kombi_nav";
                return false;
            }
            out.kombi_nav = b;
        } else if (key == "bt_music_return") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for bt_music_return";
                return false;
            }
            out.bt_music_return = b;
        } else if (key == "bt_dial") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for bt_dial";
                return false;
            }
            out.bt_dial = b;
        } else if (key == "bt_dial_takeover") {
            if (!parseBoolValue(val, b)) {
                error_out = path + ": invalid boolean for bt_dial_takeover";
                return false;
            }
            out.bt_dial_takeover = b;
        } else if (key == "wireless_frame_pacing_ms") {
            if (!parseUintRange(val, 0UL, 50UL, u)) {
                error_out = path + ": invalid wireless_frame_pacing_ms (0..50)";
                return false;
            }
            out.wireless_frame_pacing_ms = static_cast<uint32_t>(u);
        } else if (key == "usb_port") {
            if (!val.empty() && !isValidUsbPortName(val)) {
                error_out = path + ": invalid usb_port (" + val + ")";
                return false;
            }
            out.usb_port = val;
        } else if (key == "mfi_i2c") {
            out.mfi_i2c_set = true;
            if (val.empty()) {
                out.mfi_i2c_config = MfiI2cConfig();
                out.mfi_i2c_config.enabled = false;
            } else {
                std::string mfi_err;
                if (!parseMfiI2cSpec(val, out.mfi_i2c_config, &mfi_err)) {
                    error_out = path + ": invalid mfi_i2c (" + mfi_err + ")";
                    return false;
                }
            }
        } else if (key == "ddp_handoff") {
            if (!parseBoolValue(val, out.ddp_handoff)) {
                error_out = path + ": invalid ddp_handoff value '" + val + "'";
                return false;
            }
        } else if (key == "ddp_restore") {
            if (!parseDdpRestoreMode(val, out.ddp_restore)) {
                error_out = path + ": invalid ddp_restore '" + val + "' (expected reboot_prompt|none)";
                return false;
            }
        } else if (key == "crash_guard_max") {
            if (!parseUintRange(val, 0UL, 20UL, u)) {
                error_out = path + ": invalid crash_guard_max";
                return false;
            }
            out.crash_guard_max = static_cast<int>(u);
        } else if (key == "crash_guard_window_sec") {
            if (!parseUintRange(val, 1UL, 86400UL, u)) {
                error_out = path + ": invalid crash_guard_window_sec";
                return false;
            }
            out.crash_guard_window_sec = static_cast<int64_t>(u);
        } else if (key == "crash_guard_stable_sec") {
            if (!parseUintRange(val, 1UL, 86400UL, u)) {
                error_out = path + ": invalid crash_guard_stable_sec";
                return false;
            }
            out.crash_guard_stable_sec = static_cast<int64_t>(u);
        } else if (isTestVersionKey(key)) {
            CARPLAY_LOG_WARN("safe_mode", "%s:%u: '%s' is a setting of a test version, ignored",
                             path.c_str(), static_cast<unsigned>(lineno), key.c_str());
        } else {
            std::ostringstream err;
            err << path << ":" << lineno << ": unknown config key '" << key << "'";
            error_out = err.str();
            return false;
        }
    }

    return true;
}

void applyDaemonFileConfig(const DaemonFileConfig& file_cfg, CarPlayDaemonConfig& daemon_cfg) {
    daemon_cfg.enable_wireless = file_cfg.wireless;
    daemon_cfg.connectivity_config.enable_wireless = file_cfg.wireless;
    daemon_cfg.enable_wired = file_cfg.wired;
    daemon_cfg.connectivity_config.enable_wired = file_cfg.wired;
    daemon_cfg.connectivity_config.usb_host_config.detach_usbfs_driver = file_cfg.detach_usbfs_driver;
    daemon_cfg.connectivity_config.usb_bridge_config.detach_usbfs_driver = file_cfg.detach_usbfs_driver;
    daemon_cfg.connectivity_config.usb_host_config.sysfs_config_fallback =
        file_cfg.usb_sysfs_config_fallback;
    daemon_cfg.connectivity_config.usb_host_config.config_stable_ms = file_cfg.usb_config_stable_ms;
    daemon_cfg.connectivity_config.usb_bridge_config.usbcfg_hold_path =
        file_cfg.usb_cfg_hold ? std::string(contract::kUsbCfgHoldFile) : std::string();
    daemon_cfg.connectivity_config.usb_own_flag_path =
        file_cfg.usb_own_isolate ? std::string(usb_own::kFlagFile) : std::string();
    daemon_cfg.connectivity_config.usb_own_return = file_cfg.usb_own_return;
    daemon_cfg.connectivity_config.wired_available_current_ma =
        static_cast<uint16_t>(file_cfg.wired_available_current_ma);
    daemon_cfg.connectivity_config.wired_fast_reattach = file_cfg.wired_fast_reattach;
    daemon_cfg.connectivity_config.wired_firewall_config.enabled = file_cfg.wired_firewall;
    daemon_cfg.connectivity_config.wired_firewall_config.ipv4 = file_cfg.wired_firewall_ipv4;
    daemon_cfg.connectivity_config.wired_firewall_config.ip6tables_path =
        file_cfg.wired_firewall_ip6tables;
    daemon_cfg.connectivity_config.wireless_firewall_config.enabled = file_cfg.wireless_firewall;
    daemon_cfg.connectivity_config.wireless_firewall_config.ipv4 = file_cfg.wireless_firewall_ipv4;
    daemon_cfg.connectivity_config.alps_config.music_return = file_cfg.bt_music_return;
    daemon_cfg.connectivity_config.alps_config.dial_phone = file_cfg.bt_dial;
    daemon_cfg.connectivity_config.alps_config.dial_takeover = file_cfg.bt_dial_takeover;
    daemon_cfg.connectivity_config.wireless_firewall_config.ip6tables_path =
        file_cfg.wired_firewall_ip6tables;
    daemon_cfg.connectivity_config.usb_bridge_config.ncm_class_requests =
        file_cfg.wired_ncm_class_requests;
    daemon_cfg.connectivity_config.usb_bridge_config.ncm_use_device_mac =
        file_cfg.wired_ncm_device_mac;
    daemon_cfg.connectivity_config.wired_device_identifier_from_mac = file_cfg.wired_ncm_device_mac;
    if (file_cfg.has_control_port) {
        daemon_cfg.control_port = file_cfg.control_port;
    }
    if (file_cfg.has_width) {
        daemon_cfg.fallback_width = file_cfg.width;
    }
    if (file_cfg.has_height) {
        daemon_cfg.fallback_height = file_cfg.height;
    }
    daemon_cfg.display_width_mm = file_cfg.display_width_mm;
    daemon_cfg.display_height_mm = file_cfg.display_height_mm;
    daemon_cfg.enable_video = file_cfg.enable_video;
    daemon_cfg.enable_audio = file_cfg.enable_audio;
    daemon_cfg.enable_input = file_cfg.enable_input;
    daemon_cfg.enable_control = file_cfg.enable_control;
    daemon_cfg.touch_enabled = file_cfg.touch_enabled;
    daemon_cfg.controller_touch = file_cfg.controller_touch;
    daemon_cfg.enable_volume_pill = file_cfg.volume_pill;
    daemon_cfg.oem_icon_visible = file_cfg.oem_icon_visible;
    daemon_cfg.oem_icon_path = file_cfg.oem_icon;
    daemon_cfg.oem_label = file_cfg.oem_label;
    daemon_cfg.has_right_hand_drive = file_cfg.has_right_hand_drive;
    daemon_cfg.right_hand_drive = file_cfg.right_hand_drive;
    daemon_cfg.vehicle_model = file_cfg.vehicle_model;
    daemon_cfg.kombi_config.enabled = file_cfg.kombi_nav;
    daemon_cfg.wireless_frame_pacing_ms = file_cfg.wireless_frame_pacing_ms;
    if (!file_cfg.usb_port.empty()) {
        daemon_cfg.connectivity_config.usb_host_config.usb_port_filter = file_cfg.usb_port;
    }
    daemon_cfg.mfi_i2c_config = file_cfg.mfi_i2c_config;
    daemon_cfg.ddp_handoff_config.enabled = file_cfg.ddp_handoff;
    daemon_cfg.ddp_handoff_config.restore_mode = file_cfg.ddp_restore;
    daemon_cfg.ddp_handoff_config.lend_back = file_cfg.ddp_lend_back;
    daemon_cfg.audio_over_bluetooth = file_cfg.audio_over_bluetooth;
    daemon_cfg.vmost_audio_route = file_cfg.vmost_audio_route;
    daemon_cfg.release_bt_music = file_cfg.release_bt_music;
    if (!file_cfg.audio_main_pcm.empty()) {
        daemon_cfg.audio_config.media_device = file_cfg.audio_main_pcm[0];
        daemon_cfg.audio_config.media_fallback_devices.assign(file_cfg.audio_main_pcm.begin() + 1,
                                                              file_cfg.audio_main_pcm.end());
    }
    if (!file_cfg.audio_alt_pcm.empty()) {
        daemon_cfg.audio_config.alt_device = file_cfg.audio_alt_pcm[0];
        daemon_cfg.audio_config.alt_fallback_devices.assign(file_cfg.audio_alt_pcm.begin() + 1,
                                                            file_cfg.audio_alt_pcm.end());
    }
    daemon_cfg.ddp_handoff_config.max_stopped_ms =
        static_cast<int64_t>(file_cfg.ddp_max_stopped_sec) * 1000LL;
    if (file_cfg.mfi_i2c_config.enabled && !file_cfg.mfi_i2c_config.device_path.empty()) {
        daemon_cfg.ddp_handoff_config.i2c_device_path = file_cfg.mfi_i2c_config.device_path;
    }
}

const char* const kDefaultMfiI2cSpec = "/dev/i2c-0:0x10";

bool applyMfiDefault(bool mfi_set_by_file, bool mfi_set_by_cli, CarPlayDaemonConfig& daemon_cfg) {
    if ((!daemon_cfg.enable_wired && !daemon_cfg.enable_wireless) || mfi_set_by_file ||
        mfi_set_by_cli || daemon_cfg.mfi_i2c_config.enabled) {
        return false;
    }
    MfiI2cConfig mfi;
    if (!parseMfiI2cSpec(kDefaultMfiI2cSpec, mfi, NULL)) {
        return false;
    }
    daemon_cfg.mfi_i2c_config = mfi;
    daemon_cfg.ddp_handoff_config.i2c_device_path = mfi.device_path;
    return true;
}

bool checkKillSwitch(const std::vector<std::string>& paths, std::string& matched_path_out) {
    matched_path_out.clear();
    for (size_t i = 0; i < paths.size(); ++i) {
        if (!paths[i].empty() && pathExists(paths[i])) {
            matched_path_out = paths[i];
            return true;
        }
    }
    return false;
}

CrashLoopGuard::CrashLoopGuard(const CrashLoopGuardConfig& config)
    : config_(config),
      start_sec_(0),
      stable_marked_(false) {}

bool CrashLoopGuard::enterStartup(int64_t now_mono_sec, std::string& reason_out) {
    reason_out.clear();
    start_sec_ = now_mono_sec;
    stable_marked_ = false;

    if (config_.max_rapid_restarts <= 0 || config_.guard_file.empty()) {
        return true;
    }

    // Check existing disabled-until-reboot marker.
    if (!config_.disabled_file.empty() && pathExists(config_.disabled_file)) {
        std::vector<uint8_t> raw;
        bool stale_reboot = false;
        if (readFileBounded(config_.disabled_file, 1024U, raw) == kFileReadOk && !raw.empty()) {
            const std::string text(reinterpret_cast<const char*>(&raw[0]), raw.size());
            char* end = NULL;
            const long long recorded = strtoll(text.c_str(), &end, 10);
            if (end != text.c_str() && recorded > now_mono_sec) {
                // Monotonic time went backwards -> new boot (when file survived on non-tmpfs).
                stale_reboot = true;
            }
        }
        if (stale_reboot) {
            removeFile(config_.disabled_file);
            removeFile(config_.guard_file);
        } else {
            reason_out = "crash-loop guard active (disabled until reboot): remove " +
                         config_.disabled_file + " or reboot";
            return false;
        }
    }

    std::vector<int64_t> stamps;
    std::vector<uint8_t> raw;
    if (readFileBounded(config_.guard_file, kMaxGuardFileBytes, raw) == kFileReadOk && !raw.empty()) {
        const std::string content(reinterpret_cast<const char*>(&raw[0]), raw.size());
        std::istringstream iss(content);
        std::string line;
        while (std::getline(iss, line)) {
            char* end = NULL;
            const long long v = strtoll(line.c_str(), &end, 10);
            if (end != line.c_str() && v >= 0 && v <= now_mono_sec &&
                (now_mono_sec - v) < config_.window_sec) {
                stamps.push_back(static_cast<int64_t>(v));
            }
        }
    }

    stamps.push_back(now_mono_sec);
    std::ostringstream oss;
    for (size_t i = 0; i < stamps.size(); ++i) {
        oss << static_cast<long long>(stamps[i]) << "\n";
    }
    const std::string out = oss.str();
    writeFileAtomic(config_.guard_file, reinterpret_cast<const uint8_t*>(out.data()), out.size());

    if (static_cast<int>(stamps.size()) > config_.max_rapid_restarts) {
        if (!config_.disabled_file.empty()) {
            std::ostringstream dis;
            dis << static_cast<long long>(now_mono_sec)
                << "\ncrash-loop guard tripped (" << stamps.size()
                << " starts in " << static_cast<long long>(config_.window_sec) << "s)\n";
            const std::string dis_str = dis.str();
            writeFileAtomic(config_.disabled_file,
                            reinterpret_cast<const uint8_t*>(dis_str.data()),
                            dis_str.size());
        }
        std::ostringstream msg;
        msg << "crash-loop guard tripped after " << stamps.size()
            << " rapid starts within " << static_cast<long long>(config_.window_sec)
            << "s; disabled until reboot";
        reason_out = msg.str();
        return false;
    }

    return true;
}

bool CrashLoopGuard::markStable(int64_t now_mono_sec) {
    if (stable_marked_ || config_.guard_file.empty()) {
        return false;
    }
    if (now_mono_sec - start_sec_ < config_.stable_sec) {
        return false;
    }
    stable_marked_ = true;
    removeFile(config_.guard_file);
    return true;
}

bool CrashLoopGuard::clearOnCleanExit() {
    if (config_.guard_file.empty()) {
        return true;
    }
    return removeFile(config_.guard_file);
}

}  // namespace platform
}  // namespace carplay
