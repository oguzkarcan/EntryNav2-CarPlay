#ifndef CARPLAY_PLATFORM_WIFI_AP_HPP
#define CARPLAY_PLATFORM_WIFI_AP_HPP

// Wireless CarPlay Wi-Fi Access Point (hostapd + optional udhcpd) configuration, credential
// generation, and Reactor-driven orchestrator.
//
// Design constraints:
//   * NEVER reads or modifies `/etc/hostapd.conf`. Writes its own isolated config under
//     `runtime_dir` (default `/var/run/carplay/hostapd-carplay.conf`, mode 0600 inside 0700 dir).
//   * Uses `pairing::RandomSource` (`OsRandomSource` in production) for random SSID suffix and
//     WPA2-PSK passphrase generation; NEVER logs passphrases.
//   * Spawns `hostapd` (and optional `udhcpd -f`) via `IChildProcess` (`SupervisedProcess` by
//     default; no shell, `posix_spawnp`, SIGTERM->SIGKILL escalation, waitpid reaping).
//   * Integrates with `HostapdCtrl` over `Reactor` to detect readiness, track station
//     connect/disconnect events, and supervise/restart `hostapd` on unexpected exit.
//   * CarPlay primarily communicates over IPv6 link-local (`fe80::/64`) + mDNS; `udhcpd` IPv4
//     subnet support is optional (`enable_udhcpd`, disabled by default).

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/iap2_wire.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/evo_ap.hpp"
#include "carplay/platform/evo_supervisor.hpp"
#include "carplay/platform/evo_wlan.hpp"
#include "carplay/platform/hostapd_ctrl.hpp"
#include "carplay/platform/reactor.hpp"

namespace carplay {
namespace platform {

/// iAP2 AccessoryWiFiConfigurationInformation (0x5703) WiFiSecurityType for WPA2-PSK.
/// Matches `iap2::kWirelessSecurityWpaWpa2` (2U, verified against DiPlay Iap2WirelessSecurity.WPA_WPA2).
static const uint8_t kIap2WifiSecurityWpa2 = iap2::kWirelessSecurityWpaWpa2;

enum WifiBand {
    kWifiBandAuto = 0,
    kWifiBand24GHz = 1,
    kWifiBand5GHz = 2
};

enum WifiApBackend {
    /// Prefer the vehicle's car-native Wi-Fi AP (vMOST 0xA0.01 + wland/wlan0) when present;
    /// otherwise fall back to our own isolated hostapd backend. Never runs both.
    kWifiApBackendAuto = 0,
    /// Require the car-native Wi-Fi AP (fails closed if unavailable; never spawns hostapd).
    kWifiApBackendNative = 1,
    /// Require our own isolated hostapd (+ optional udhcpd) backend.
    kWifiApBackendHostapd = 2
};

const char* wifiApBackendName(WifiApBackend backend);

struct WifiApConfig {
    /// Target wireless interface for our own hostapd fallback. Assumption: TI wl18xx on
    /// HU_ENTRYNAV2 exposes `wlan0` and `wlan1`; `wlan1` is used when running our own hostapd
    /// fallback (unverified on vehicle). Car-native mode uses `native_interface_name` (`wlan0`).
    std::string interface_name;
    std::string runtime_dir;
    /// Empty -> `<runtime_dir>/hostapd-carplay.conf`. Must never be `/etc/hostapd.conf`.
    std::string hostapd_conf_path;
    /// Empty -> `<runtime_dir>/hostapd_ctrl`.
    std::string ctrl_interface_dir;
    std::string ctrl_interface_group;

    std::string ssid_prefix;
    /// Empty -> generated as `<ssid_prefix><random hex>` via RandomSource (<= 32 bytes).
    std::string ssid;
    /// Empty -> generated as random alphanumeric passphrase via RandomSource (8..63 bytes).
    std::string passphrase;
    size_t random_ssid_suffix_hex_chars;
    size_t random_passphrase_length;

    WifiBand band;
    uint8_t channel;  // hostapd backend only; default 6 (2.4 GHz: 5 GHz disabled under regdomain XA)
    std::string country_code;
    bool ieee80211n;
    int max_num_sta;
    bool ap_isolate;
    /// Optional 6-byte BSSID override; if empty, WifiAp reads sysfs / hostapd STATUS `bssid[0]`.
    std::vector<uint8_t> bssid;

    std::string hostapd_bin;
    std::string hostapd_log_path;

    /// Optional IPv4 DHCP server (`udhcpd -f`). CarPlay uses IPv6 link-local by default.
    bool enable_udhcpd;
    std::string udhcpd_bin;
    std::string udhcpd_conf_path;   // empty -> `<runtime_dir>/udhcpd-carplay.conf`
    std::string udhcpd_lease_file;  // empty -> `<runtime_dir>/udhcpd-carplay.leases`
    std::string udhcpd_log_path;
    std::string dhcp_start_ipv4;
    std::string dhcp_end_ipv4;
    std::string dhcp_subnet_mask;
    uint32_t dhcp_lease_sec;

    /// Supervision & Reactor timings.
    int ctrl_poll_interval_ms;
    int ctrl_wait_timeout_ms;
    int ctrl_cmd_timeout_ms;
    int health_check_interval_ms;
    bool auto_restart;
    int max_restarts;
    int restart_backoff_ms;
    int stop_term_timeout_ms;
    int stop_kill_timeout_ms;
    bool cleanup_files_on_stop;

    /// Backend selection & car-native WLAN (`wland` / vMOST 0xA0.01) configuration.
    WifiApBackend backend;
    std::string native_interface_name;      // default "wlan0"
    std::string native_ctrl_interface_dir;  // default "/var/run/hostapd"
    std::string native_ap_conf_path;        // default "/tmp/wland/ap.conf"
    std::string native_hostapd_cli_bin;     // default "/usr/sbin/hostapd_cli"
    uint8_t native_fallback_channel;        // 0 = require real channel from config/STATUS/nl80211
    int native_wlan_timeout_ms;             // default 2000
    int native_ready_timeout_ms;            // default 5000
    int native_poll_interval_ms;            // default 100
    bool native_restore_on_stop;            // default true: off on stop iff switched on by us

    WifiApConfig();

    std::string effectiveHostapdConfPath() const;
    std::string effectiveCtrlInterfaceDir() const;
    std::string effectiveRemoteCtrlSocketPath() const;
    std::string effectiveUdhcpdConfPath() const;
    std::string effectiveUdhcpdLeaseFile() const;
    std::string effectiveNativeRemoteCtrlSocketPath() const;
    NativeWlanPaths effectiveNativePaths() const;
};

struct WifiCredentials {
    std::string ssid;
    std::string passphrase;
    uint8_t channel;
    uint8_t security_type;
    bool has_bssid;
    uint8_t bssid[6];

    WifiCredentials();

    std::vector<uint8_t> bssidVector() const;
};

/// Pure channel / band helpers.
bool isValid24GHzChannel(uint8_t channel);
bool isValid5GHzChannel(uint8_t channel);
bool resolveWifiBandAndHwMode(WifiBand band,
                              uint8_t channel,
                              char& hw_mode_out,
                              std::string* error_out = NULL);

/// Pure validation of WifiApConfig (interface, paths, country code, channel/band, fixed SSID/PSK).
bool validateWifiApConfig(const WifiApConfig& cfg, std::string* error_out = NULL);

/// Generates runtime credentials from `cfg` + `rng` matching `iap2::buildAccessoryWiFiConfiguration`.
bool generateWifiCredentials(const WifiApConfig& cfg,
                             pairing::RandomSource& rng,
                             WifiCredentials& out,
                             std::string* error_out = NULL);

/// Generates our isolated WPA2-PSK CCMP `hostapd` config file text.
bool generateHostapdConfig(const WifiApConfig& cfg,
                           const WifiCredentials& creds,
                           std::string& out,
                           std::string* error_out = NULL);

/// Generates BusyBox `udhcpd` config text (intentionally omits router/DNS options).
bool generateUdhcpdConfig(const WifiApConfig& cfg,
                          std::string& out,
                          std::string* error_out = NULL);

/// Convenience wrapper over `iap2::buildAccessoryWiFiConfiguration` (0x5703).
bool buildAccessoryWiFiConfigFrame(const WifiCredentials& creds,
                                   iap2::Frame& frame_out,
                                   std::string* error_out = NULL);

enum WifiApState {
    kWifiApStopped = 0,
    kWifiApStartingWaitCtrl = 1,
    kWifiApRunning = 2,
    kWifiApRestarting = 3,
    kWifiApStopping = 4,
    kWifiApFailed = 5
};

const char* wifiApStateName(WifiApState state);

class WifiApListener {
public:
    virtual ~WifiApListener() {}
    virtual void onWifiApStarted(const WifiCredentials& creds) = 0;
    virtual void onWifiApStopped() = 0;
    virtual void onWifiApRestarting(int attempt, const std::string& reason) = 0;
    virtual void onWifiApFailed(const std::string& reason) = 0;
    virtual void onStationConnected(const std::string& mac) = 0;
    virtual void onStationDisconnected(const std::string& mac) = 0;
};

/// Ownership and lifetime contract:
///   * `reactor`, `rng`, any non-NULL `WifiApListener*`, and any non-NULL `IChildProcess*` or
///     `IHostapdCtrl*` test overrides are non-owning references/pointers and MUST outlive `WifiAp`
///     (or be detached via `setListener(NULL)` / `set*ForTest(NULL)` after `stopSync()` before
///     those objects are destroyed).
///   * Destructor `~WifiAp()` detaches the listener and invokes `stopSync()` without firing
///     listener callbacks; callers requiring `onWifiApStopped()` must call `stop()`/`stopSync()`
///     before destroying `WifiAp`.
class WifiAp : private TimerHandler,
               private HostapdCtrlListener,
               private WlanControllerListener {
public:
    WifiAp(Reactor& reactor, pairing::RandomSource& rng);
    virtual ~WifiAp();

    void setListener(WifiApListener* listener) { listener_ = listener; }

    /// Test injection hooks (must be called while kWifiApStopped or kWifiApFailed; caller retains
    /// ownership and must keep the target alive past ~WifiAp() unless cleared with NULL after
    /// stopping). Non-NULL calls while active are ignored.
    void setHostapdProcessForTest(IChildProcess* proc);
    void setUdhcpdProcessForTest(IChildProcess* proc);
    void setHostapdCtrlForTest(IHostapdCtrl* ctrl);
    void setWlanControllerForTest(IWlanController* wlan);
    void setAccessPointReaderForTest(IAccessPointReader* reader);
    /// -1: probe real/injected controller & reader; 0: force native absent; 1: force native present.
    void setNativeCapabilityForTest(int override_state);

    /// Probes car-native WLAN capability for `cfg` and returns what `start(cfg)` would select.
    bool isNativeCapable(const WifiApConfig& cfg) const;
    WifiApBackend resolveBackend(const WifiApConfig& cfg) const;

    bool start(const WifiApConfig& cfg, std::string* error_out = NULL);
    void stop();
    void stopSync();

    WifiApState state() const { return state_; }
    WifiApBackend activeBackend() const { return active_backend_; }
    bool nativeSwitchedOnByUs() const { return native_switched_on_by_us_; }
    const WifiApConfig& config() const { return config_; }
    const WifiCredentials& credentials() const { return credentials_; }
    const std::string& lastError() const { return last_error_; }
    int restartCount() const { return restart_count_; }
    const std::vector<std::string>& connectedStations() const { return connected_stations_; }
    bool isStationConnected(const std::string& mac) const;

private:
    WifiAp(const WifiAp&) = delete;
    WifiAp& operator=(const WifiAp&) = delete;

    virtual void onTimer(uint32_t timer_id);
    virtual void onHostapdCommandReply(HostapdCommandKind cmd,
                                       bool ok,
                                       const std::string& reply);
    virtual void onHostapdEvent(const HostapdEvent& event);
    virtual void onHostapdCtrlError(const std::string& error);
    virtual void onWlanEnableResult(bool ok,
                                    const WlanRequestResult& result,
                                    const std::string& error);
    virtual void onWlanDisableResult(bool ok,
                                     const WlanRequestResult& result,
                                     const std::string& error);

    IChildProcess* hostapdProc();
    IChildProcess* udhcpdProc();
    IHostapdCtrl* ctrl();
    IWlanController* wlanCtrl();
    const IWlanController* wlanCtrl() const;
    IAccessPointReader* apReader();
    const IAccessPointReader* apReader() const;

    bool prepareRuntimeFiles(std::string* error_out);
    void cleanupRuntimeFiles();
    bool spawnHostapd(std::string* error_out);
    bool spawnUdhcpd(std::string* error_out);
    void tryOpenAndProbeCtrl();
    void tryPollNativeReadiness();
    void mergeNativeApInfo(const EvoApInfo& parsed);
    void refreshNativeCredentials();
    void maybeCompleteNativeStart();
    void syncNativeStationsFromReader();
    void handleUnexpectedHostapdExit(const std::string& reason);
    void transitionToFailed(const std::string& reason);
    void finishStop();
    void clearConnectedStations();
    void addConnectedStation(const std::string& mac);
    void removeConnectedStation(const std::string& mac);
    void cancelTimer();
    void armTimer(int delay_ms, int period_ms);
    int64_t nowMs() const;

    Reactor& reactor_;
    pairing::RandomSource& rng_;
    WifiApListener* listener_;

    SupervisedProcess default_hostapd_proc_;
    SupervisedProcess default_udhcpd_proc_;
    HostapdCtrl default_ctrl_;
    // alpha.9: out-of-process (`carplayd --wlan-ap`): an in-process vMOST session would clobber
    // EvoKnob's libvmostclient connection (one per process).
    SubprocessWlanController default_wlan_ctrl_;
    EvoAccessPointReader default_ap_reader_;
    IChildProcess* hostapd_proc_override_;
    IChildProcess* udhcpd_proc_override_;
    IHostapdCtrl* ctrl_override_;
    IWlanController* wlan_ctrl_override_;
    IAccessPointReader* ap_reader_override_;
    int native_capability_override_;

    WifiApConfig config_;
    WifiCredentials credentials_;
    WifiApState state_;
    WifiApBackend active_backend_;
    std::string last_error_;
    int restart_count_;
    std::vector<std::string> connected_stations_;

    struct AliveState {
        int refs;
        bool alive;
        AliveState() : refs(1), alive(true) {}
    };

    struct AliveGuard {
        AliveState* state;
        explicit AliveGuard(AliveState* s) : state(s) {
            if (state != NULL) {
                ++state->refs;
            }
        }
        ~AliveGuard() {
            if (state != NULL && --state->refs == 0) {
                delete state;
            }
        }
        bool alive() const { return state != NULL && state->alive; }
    };

    uint32_t timer_id_;
    int64_t ctrl_wait_deadline_ms_;
    int64_t stop_term_deadline_ms_;
    int64_t stop_kill_deadline_ms_;
    bool stop_kill_sent_;
    bool ctrl_attached_;
    bool ctrl_status_ok_;
    bool ctrl_probe_pending_;
    bool native_wlan_pending_;
    bool native_wlan_done_;
    bool native_switched_on_by_us_;
    bool native_creds_ready_;
    bool native_got_get_config_;
    bool native_ap_read_ok_;
    EvoApInfo native_ap_info_;
    AliveState* alive_state_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_WIFI_AP_HPP
