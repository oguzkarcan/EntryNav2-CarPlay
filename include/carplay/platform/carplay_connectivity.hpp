#ifndef CARPLAY_PLATFORM_CARPLAY_CONNECTIVITY_HPP
#define CARPLAY_PLATFORM_CARPLAY_CONNECTIVITY_HPP

// Transport-to-SessionServer orchestration layer for BMW HU_ENTRYNAV2 CarPlay.
//
// Wires the standalone Phase 4 Wave A/B transport modules into CarPlayDaemon / SessionServer
// on the single-threaded Reactor:
//   * Wireless: BtTransport (ALPS SPP preferred, kernel RFCOMM fallback) -> BtSessionAdapter ->
//     iap2::Session (wirelessBluetooth profile + AuthProvider) -> WifiAp (car-native EVO AP
//     preferred, hostapd fallback) -> toIap2WiFiConfiguration / 0x5703 / 0x4301 ->
//     MdnsAdvertiser (_airplay._tcp) -> SessionServer TCP (:7000).
//   * Wired: UsbHost (coexistence-safe: detach_usbfs_driver = false by default) ->
//     UsbCarPlayBridge (CDC-NCM <-> TapIface) -> UsbBridgeSessionAdapter -> iap2::Session
//     (wiredUsb profile + AuthProvider) -> 0x4301 with TAP IPv6 link-local -> SessionServer.
//
// Enforces:
//   * One active phone at a time across wireless and wired transports.
//   * Explicit state machine with logged transitions.
//   * Clean teardown/restore on every failure path and on stop() (restore borrowed ALPS slot 5,
//     stop/restore Wi-Fi AP, unregister mDNS, close TAP, release USB interfaces).
//   * Purely Reactor-thread execution; all vehicle backends sit behind interfaces for host fakes.

#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <string>
#include <vector>

#include "carplay/airplay_info.hpp"
#include "carplay/auth_provider.hpp"
#include "carplay/iap2_session.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/alps_spp.hpp"
#include "carplay/platform/bt_transport.hpp"
#include "carplay/platform/mdns_advertiser.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/role_swap.hpp"
#include "carplay/platform/session_server.hpp"
#include "carplay/platform/tap_iface.hpp"
#include "carplay/platform/transport_adapters.hpp"
#include "carplay/platform/usb_carplay_bridge.hpp"
#include "carplay/platform/usb_host.hpp"
#include "carplay/platform/usb_presence.hpp"
#include "carplay/platform/wifi_ap.hpp"
#include "carplay/platform/wifi_link.hpp"
#include "carplay/platform/wired_firewall.hpp"

namespace carplay {
namespace platform {

enum ConnectivityState {
    kConnStopped = 0,
    kConnWaiting = 1,
    kConnWirelessIap2 = 2,
    kConnWirelessApStarting = 3,
    kConnWirelessWaitingAirPlay = 4,
    kConnWiredConfiguring = 5,
    kConnWiredIap2 = 6,
    kConnWiredWaitingAirPlay = 7,
    kConnActiveSession = 8
};

enum ActiveTransportMode {
    kActiveNone = 0,
    kActiveWireless = 1,
    kActiveWired = 2
};

const char* connectivityStateName(ConnectivityState state);
const char* activeTransportModeName(ActiveTransportMode mode);

/// Exponential backoff + cap + bounded retry limit for wired USB bridge retries.
struct WiredRetryBackoffConfig {
    int64_t initial_ms;
    int64_t max_ms;
    unsigned max_attempts;  // 0 = unlimited retries

    WiredRetryBackoffConfig()
        : initial_ms(1000), max_ms(30000), max_attempts(8U) {}
};

class WiredRetryBackoff {
public:
    explicit WiredRetryBackoff(const WiredRetryBackoffConfig& cfg = WiredRetryBackoffConfig());

    void configure(const WiredRetryBackoffConfig& cfg);
    void reset();

    /// Records one failure. Returns true and outputs the delay (ms) if another retry should be
    /// scheduled; returns false if retries are disabled (initial_ms <= 0) or max_attempts is
    /// exhausted (sets exhausted() == true when max_attempts > 0 and initial_ms > 0).
    bool onFailure(int64_t& delay_ms_out);

    unsigned attempts() const { return attempts_; }
    bool exhausted() const { return exhausted_; }
    int64_t lastDelayMs() const { return last_delay_ms_; }
    const WiredRetryBackoffConfig& config() const { return config_; }

private:
    WiredRetryBackoffConfig config_;
    unsigned attempts_;
    int64_t next_delay_ms_;
    int64_t last_delay_ms_;
    bool exhausted_;
};

class CarPlayConnectivityListener {
public:
    virtual ~CarPlayConnectivityListener() {}

    virtual void onConnectivityStateChanged(ConnectivityState /*old_state*/,
                                            ConnectivityState /*new_state*/,
                                            ActiveTransportMode /*mode*/) {}
    virtual void onConnectivityError(const std::string& /*reason*/) {}
    virtual void onWirelessCredentialsReady(const WifiCredentials& /*creds*/) {}
    virtual void onWiredTrustPromptChanged(bool /*required*/) {}
    virtual void onIap2Frame(const iap2::Frame& /*frame*/) {}
};

struct CarPlayConnectivityConfig {
    /// Independent transport enables. Both default to false as safe defaults:
    ///   * enable_wireless=false avoids borrowing ALPS SPP slot 5 or toggling car-native
    ///     Wi-Fi AP (`vmostd`/`wland`) until wireless CarPlay + an AuthProvider are enabled.
    ///   * enable_wired=false avoids touching Apple USB devices alongside BMW MediaPlayer/CARPLAY
    ///     unless explicitly enabled (and even when enabled, detach_usbfs_driver stays false).
    bool enable_wireless;
    bool enable_wired;

    // Accessory identification strings for iAP2 0x1D01.
    std::string accessory_name;
    std::string accessory_model;
    std::string accessory_manufacturer;
    std::string accessory_serial;
    std::string accessory_firmware_version;
    std::string accessory_hardware_version;
    std::string language;
    std::string ea_protocol;

    uint16_t wired_available_current_ma;
    int64_t iap2_tick_interval_ms;
    /// Timeout (ms) while waiting for AP startup or AirPlay TCP connect after 0x4301 (0 = off).
    int64_t handoff_timeout_ms;
    /// Directory for persisted state (e.g. wired Lockdown pairing records).
    std::string data_dir;
    /// Initial delay (ms) before restarting UsbCarPlayBridge after a wired failure (0 = no auto-restart).
    int64_t wired_failure_retry_ms;
    /// Maximum backoff cap (ms) for wired failure retries (e.g. 30000 ms).
    int64_t wired_failure_retry_max_ms;
    /// Maximum consecutive wired failure attempts before giving up (0 = unlimited).
    unsigned wired_failure_max_attempts;
    /// alpha.11 (Visit 12): bus-level drop-offs of the iPhone (`consecutive USB URB errors`,
    /// `iPhone left the bus`, `disconnected before session ready`; see isWiredBusDropReason())
    /// use their own backoff (initial .. max, default 1 s .. 5 s) and never count toward
    /// wired_failure_max_attempts. The short-session AirPlay cap still applies to sessions that
    /// end on their own.
    int64_t wired_bus_drop_retry_ms;
    int64_t wired_bus_drop_retry_max_ms;
    /// alpha.11: while a wired retry timer is pending, poll sysfs every `poll_ms` and retry at
    /// once when a NEW Apple USB device instance appears (re-enumeration = new devnum), at most
    /// once per `min_interval_ms`. `carplay.conf` `wired_fast_reattach` (default 1).
    bool wired_fast_reattach;
    int64_t wired_fast_reattach_poll_ms;
    int64_t wired_fast_reattach_min_interval_ms;
    bool start_mdns_on_wireless;

    /// Optional 6-byte local Bluetooth MAC for iAP2 identification (empty = omit).
    std::vector<uint8_t> bluetooth_mac;
    /// Optional explicit IP addresses advertised in wireless 0x4301 (empty = query AP interface).
    std::vector<std::string> wireless_ips_override;
    /// Optional explicit IPv6 link-local literal for wired 0x4301 (empty = query TAP / EUI-64).
    std::string wired_ipv6_override;
    /// Wired 0x4301 deviceIdentifier = the TAP (host) MAC on the CDC-NCM link (visit 9, DiPlay
    /// `ncm.hostMac`); false = AirPlay deviceID (visit 8 behaviour). Follows `wired_ncm_device_mac`.
    bool wired_device_identifier_from_mac;
    /// Visit 9b: give up (state usb_error) after `wired_max_short_sessions` consecutive wired
    /// AirPlay sessions that each ended within `wired_short_session_ms` (0 = no cap).
    int64_t wired_short_session_ms;
    unsigned wired_max_short_sessions;

    AlpsSppManagerConfig alps_config;
    RfcommBtTransportConfig rfcomm_config;
    std::string sdp_socket_path;
    WifiApConfig wifi_ap_config;
    UsbHostConfig usb_host_config;
    TapConfig tap_config;
    UsbCarPlayBridgeConfig usb_bridge_config;
    /// Visit 12 Path A (`usb_own_isolate`, `usb_own_return`): flag that makes the udev ownership
    /// rule give new Apple USB nodes 0600 root:root, so DDPServer never claims the CarPlay-mode
    /// iPhone (see usb_own_isolate.hpp). Created before the 0xC0/0x52 mode switch, kept across
    /// wired retries, removed on stop / give-up. Empty = disabled (the default here; carplay.conf
    /// `usb_own_isolate=1` sets usb_own::kFlagFile).
    std::string usb_own_flag_path;
    UsbOwnReturn usb_own_return;
    /// Scoped ip6tables ACCEPT hole for the wired TAP (Visit 7; `wired_firewall`, enabled by
    /// carplay.conf when wired=1). interface_name follows tap_config.interface_name.
    WiredFirewallConfig wired_firewall_config;
    /// alpha.9: scoped ACCEPT hole on the Wi-Fi AP interface for wireless CarPlay
    /// (`wireless_firewall`, `wireless_firewall_ipv4`; chains ENTRYCARPLAY_WIN/WOUT). Opened once
    /// the AP backend is known (interface = the active AP interface), closed on wireless teardown
    /// and daemon stop. Only used when enable_wireless. Disabled by default here; carplay.conf
    /// (`wireless_firewall`, default 1) enables it.
    WiredFirewallConfig wireless_firewall_config;

    CarPlayConnectivityConfig();
};

class CarPlayConnectivity {
public:
    CarPlayConnectivity(Reactor& reactor, pairing::RandomSource& rng);
    virtual ~CarPlayConnectivity();

    // ---- Pre-start configuration / test injection hooks (must be called while kConnStopped) ----
    void setListener(CarPlayConnectivityListener* listener) { listener_ = listener; }
    void setIap2AuthProvider(iap2::AuthProvider* auth);
    void setBtTransportForTest(BtTransport* transport);
    void setBtCapabilityForTest(const BtTransportCapability& cap);
    void clearBtCapabilityForTest();
    void setSppMemoryBackendForTest(SppMemoryBackend* mem);
    void setAlpsLinkForTest(AlpsSppLink* link);
    void setRfcommSocketOpsForTest(BtSocketOps* ops);
    void setUsbHostForTest(UsbHostInterface* usb);
    void setTapPortForTest(TapPortInterface* tap);
    void setFirewallExecOpsForTest(FirewallExecOps* ops);
    void setUsbNodeOpsForTest(UsbNodeOps* ops) { usb_node_ops_override_ = ops; }
    void setUsbPresenceProbeForTest(UsbPresenceProbe* probe) { presence_override_ = probe; }

    /// alpha.11: true for wired teardown reasons that are bus-level drop-offs of the iPhone.
    static bool isWiredBusDropReason(const std::string& reason);
    const UsbOwnIsolation& usbOwnIsolation() const { return usb_own_; }

    WifiAp& wifiAp() { return wifi_ap_; }
    const WifiAp& wifiAp() const { return wifi_ap_; }
    MdnsAdvertiser& mdnsAdvertiser() { return mdns_; }
    const MdnsAdvertiser& mdnsAdvertiser() const { return mdns_; }
    WifiLinkLog& wifiLinkLog() { return wifi_link_log_; }
    const WifiLinkLog& wifiLinkLog() const { return wifi_link_log_; }

    // ---- Lifecycle (Reactor thread) ----
    bool start(SessionServer& server,
               const info::AirPlayConfig& airplay_cfg,
               const pairing::Identity& identity,
               const CarPlayConnectivityConfig& config = CarPlayConnectivityConfig());
    void stop();

    // ---- AirPlay SessionServer notifications (Reactor thread) ----
    void onAirPlaySessionStarted();
    void onAirPlaySessionEnded();
    /// Asks the phone for route guidance again on the active iAP2 session. False if there is none.
    bool resubscribeRouteGuidance();
    /// Visit 10: ends an in-progress or active wired session as a failure (normal retry backoff
    /// applies), e.g. when the DDPServer downtime ceiling is reached. No-op otherwise.
    void abandonWiredSession(const std::string& reason);
    void onAirPlayIapMessage(const uint8_t* data, size_t len);

    // ---- State & Diagnostics ----
    ConnectivityState state() const { return state_; }
    ActiveTransportMode activeTransport() const { return active_mode_; }
    bool isStarted() const { return started_; }
    bool wirelessTransportReady() const { return wireless_transport_ready_; }
    bool wiredTransportReady() const { return wired_transport_ready_; }

    BtBackendKind activeBtBackend() const;
    /// The iPhone says whether it plays; passed on to the Bluetooth part.
    void setPhonePlaying(bool playing);
    WifiApBackend activeWifiApBackend() const { return wifi_ap_.activeBackend(); }
    bool hasAlpsCompatReport() const { return has_compat_report_; }
    const AlpsCompatReport& lastAlpsCompatReport() const { return last_compat_report_; }
    bool hasActiveWifiCredentials() const { return wifi_creds_adapter_.hasCredentials(); }
    const WifiCredentials& activeWifiCredentials() const { return active_wifi_creds_; }

    const iap2::Session* wirelessIap2Session() const { return wireless_iap2_session_; }
    const iap2::Session* wiredIap2Session() const { return wired_iap2_session_; }
    const UsbCarPlayBridge* usbBridge() const { return usb_bridge_; }
    const WiredFirewall* wiredFirewall() const { return wired_firewall_; }
    const WiredFirewall* wirelessFirewall() const { return wireless_firewall_; }
    const BtTransport* btTransport() const { return bt_transport_; }

    uint64_t rejectedConcurrentAttempts() const { return rejected_concurrent_attempts_; }
    uint64_t failureTeardowns() const { return failure_teardowns_; }
    bool wiredGaveUp() const { return wired_gave_up_; }
    /// The phone was ready for wireless CarPlay but the car's Wi-Fi did not carry it (no access
    /// point, or the phone never got through). Stays until a session starts; attempts go on.
    bool wirelessWifiFailed() const {
        return wireless_wifi_failed_ && active_mode_ != kActiveWired;
    }
    bool wiredTrustPromptActive() const { return wired_trust_prompt_active_; }
    unsigned wiredRetryAttempts() const { return wired_backoff_.attempts(); }
    unsigned wiredBusDropRetries() const { return wired_bus_backoff_.attempts(); }
    uint64_t wiredFastReattaches() const { return wired_fast_reattaches_; }
    uint16_t wiredEffectiveCurrentMa() const { return wired_effective_current_ma_; }
    const std::string& lastError() const { return last_error_; }

private:
    CarPlayConnectivity(const CarPlayConnectivity&) = delete;
    CarPlayConnectivity& operator=(const CarPlayConnectivity&) = delete;

    class BtDownstream : public BtTransportListener {
    public:
        explicit BtDownstream(CarPlayConnectivity* owner) : owner_(owner) {}
        virtual void onBtTransportConnected(const BtAddr& peer) {
            owner_->handleBtConnected(peer);
        }
        virtual void onBtTransportData(const uint8_t* data, size_t len) {
            (void)data;
            (void)len;
        }
        virtual void onBtTransportDisconnected(const std::string& reason) {
            owner_->handleBtDisconnected(reason);
        }
    private:
        CarPlayConnectivity* owner_;
    };

    class UsbDownstream : public UsbCarPlayBridgeListener {
    public:
        explicit UsbDownstream(CarPlayConnectivity* owner) : owner_(owner) {}
        virtual void onBridgeStateChanged(BridgeState state) {
            owner_->handleUsbBridgeStateChanged(state);
        }
        virtual void onTrustPromptChanged(bool required) {
            owner_->handleUsbTrustPromptChanged(required);
        }
        virtual void onIap2Ready(const usb::Iap2InterfaceSelection& iap2) {
            owner_->handleUsbIap2Ready(iap2);
        }
        virtual void onIap2Data(const uint8_t* data, size_t len) {
            (void)data;
            (void)len;
        }
        virtual void onNcmReady(const std::string& tap_ifname,
                                uint32_t tap_ifindex,
                                const uint8_t tap_mac[6]) {
            owner_->handleUsbNcmReady(tap_ifname, tap_ifindex, tap_mac);
        }
        virtual void onNcmLinkOpened() { owner_->handleUsbNcmLinkOpened(); }
        virtual void onDeviceRemoved() { owner_->handleUsbDeviceRemoved(); }
        virtual void onBridgeError(const std::string& reason) {
            owner_->handleUsbBridgeError(reason);
        }
    private:
        CarPlayConnectivity* owner_;
    };

    class WifiDownstream : public WifiApListener {
    public:
        explicit WifiDownstream(CarPlayConnectivity* owner) : owner_(owner) {}
        virtual void onWifiApStarted(const WifiCredentials& creds) {
            owner_->handleWifiApStarted(creds);
        }
        virtual void onWifiApStopped() { owner_->handleWifiApStopped(); }
        virtual void onWifiApRestarting(int attempt, const std::string& reason) {
            owner_->handleWifiApRestarting(attempt, reason);
        }
        virtual void onWifiApFailed(const std::string& reason) {
            owner_->handleWifiApFailed(reason);
        }
        virtual void onStationConnected(const std::string& mac) {
            owner_->handleWifiStationConnected(mac);
        }
        virtual void onStationDisconnected(const std::string& mac) {
            owner_->handleWifiStationDisconnected(mac);
        }
    private:
        CarPlayConnectivity* owner_;
    };

    class MdnsDownstream : public MdnsAdvertiserListener {
    public:
        explicit MdnsDownstream(CarPlayConnectivity* owner) : owner_(owner) {}
        virtual void onMdnsRegistered(const std::string& assigned_name,
                                      const std::string& regtype,
                                      const std::string& domain) {
            owner_->handleMdnsRegistered(assigned_name, regtype, domain);
        }
        virtual void onMdnsNameConflictRenamed(const std::string& old_name,
                                               const std::string& new_name) {
            owner_->handleMdnsRenamed(old_name, new_name);
        }
        virtual void onMdnsError(DnsServiceErrorType code, const std::string& message) {
            owner_->handleMdnsError(code, message);
        }
        virtual void onMdnsStopped() {}
    private:
        CarPlayConnectivity* owner_;
    };

    class WirelessIap2Listener : public iap2::SessionListener {
    public:
        explicit WirelessIap2Listener(CarPlayConnectivity* owner) : owner_(owner) {}
        virtual void onStateChanged(iap2::SessionState old_state, iap2::SessionState new_state) {
            owner_->handleIap2StateChanged(true, old_state, new_state);
        }
        virtual void onAuthenticationFailed(const std::string& reason) {
            owner_->handleWirelessIap2Failure(reason);
        }
        virtual void onReady() { owner_->handleWirelessIap2Ready(); }
        virtual bool onWiFiCredentialsRequested(iap2::WiFiConfiguration& out) {
            return owner_->handleWirelessWifiRequested(out);
        }
        virtual bool onCarPlayStartSessionRequested(const iap2::CarPlayAvailability& avail,
                                                    iap2::StartSessionConfig& out) {
            return owner_->handleWirelessStartSessionRequested(avail, out);
        }
        virtual void onError(const std::string& message) {
            owner_->handleWirelessIap2Error(message);
        }
        virtual void onUnhandledMessage(const iap2::Frame& frame) {
            owner_->handleIap2UnhandledMessage(frame);
        }
    private:
        CarPlayConnectivity* owner_;
    };

    class WiredIap2Listener : public iap2::SessionListener {
    public:
        explicit WiredIap2Listener(CarPlayConnectivity* owner) : owner_(owner) {}
        virtual void onStateChanged(iap2::SessionState old_state, iap2::SessionState new_state) {
            owner_->handleIap2StateChanged(false, old_state, new_state);
        }
        virtual void onAuthenticationFailed(const std::string& reason) {
            owner_->handleWiredIap2Failure(reason);
        }
        virtual void onReady() { owner_->handleWiredIap2Ready(); }
        virtual bool onCarPlayStartSessionRequested(const iap2::CarPlayAvailability& avail,
                                                    iap2::StartSessionConfig& out) {
            return owner_->handleWiredStartSessionRequested(avail, out);
        }
        virtual void onError(const std::string& message) {
            owner_->handleWiredIap2Failure(message);
        }
        virtual void onUnhandledMessage(const iap2::Frame& frame) {
            owner_->handleIap2UnhandledMessage(frame);
        }
    private:
        CarPlayConnectivity* owner_;
    };

    class TickTimerHandler : public TimerHandler {
    public:
        explicit TickTimerHandler(CarPlayConnectivity* owner) : owner_(owner) {}
        virtual void onTimer(uint32_t timer_id) { owner_->handleTimer(timer_id); }
    private:
        CarPlayConnectivity* owner_;
    };

    class UnavailableAuthProvider : public iap2::AuthProvider {
    public:
        virtual bool getCertificate(std::vector<uint8_t>& certificate_out);
        virtual bool signChallenge(const uint8_t* challenge,
                                   size_t challenge_len,
                                   std::vector<uint8_t>& signature_out);
    };

    void setState(ConnectivityState next, const char* reason);
    void reportError(const std::string& msg);
    iap2::AuthProvider& effectiveAuthProvider();

    iap2::IdentificationConfig makeWirelessIdent(const std::string& ssid) const;
    iap2::IdentificationConfig makeWiredIdent(uint8_t usb_interface_number) const;
    bool populateWirelessStartSession(iap2::StartSessionConfig& out) const;
    bool populateWiredStartSession(iap2::StartSessionConfig& out) const;

    bool startWirelessSubsystem();
    void maybeEnableRoleSwap();
    void deleteOwnedUsbHost();
    bool startWiredSubsystem();
    void ensureWiredRestartIfEnabled();

    void handleBtConnected(const BtAddr& peer);
    void handleBtDisconnected(const std::string& reason);
    void handleWirelessIap2Ready();
    void handleWirelessIap2Error(const std::string& reason);
    void handleWirelessIap2Failure(const std::string& reason);
    bool handleWirelessWifiRequested(iap2::WiFiConfiguration& out);
    bool handleWirelessStartSessionRequested(const iap2::CarPlayAvailability& avail,
                                             iap2::StartSessionConfig& out);

    void openWirelessFirewall(const std::string& iface, const char* reason);
    void closeWirelessFirewall(const char* reason);
    void handleWifiApStarted(const WifiCredentials& creds);
    void handleWifiApStopped();
    void handleWifiApRestarting(int attempt, const std::string& reason);
    void handleWifiApFailed(const std::string& reason);
    void handleWifiStationConnected(const std::string& mac);
    void handleWifiStationDisconnected(const std::string& mac);

    void handleMdnsRegistered(const std::string& assigned_name,
                              const std::string& regtype,
                              const std::string& domain);
    void handleMdnsRenamed(const std::string& old_name, const std::string& new_name);
    void handleMdnsError(DnsServiceErrorType code, const std::string& message);

    void handleUsbBridgeStateChanged(BridgeState state);
    void handleUsbIap2Ready(const usb::Iap2InterfaceSelection& iap2);
    void handleUsbNcmLinkOpened();
    void maybeRepeatWiredStartSession(int64_t now_ms);
    void handleUsbNcmReady(const std::string& tap_ifname,
                           uint32_t tap_ifindex,
                           const uint8_t tap_mac[6]);
    void handleUsbDeviceRemoved();
    void handleUsbBridgeError(const std::string& reason);
    void handleUsbTrustPromptChanged(bool required);
    void handleWiredIap2Ready();
    void handleWiredIap2Failure(const std::string& reason);
    void maybeStepDownWiredCurrent(const std::string& reason);
    bool handleWiredStartSessionRequested(const iap2::CarPlayAvailability& avail,
                                          iap2::StartSessionConfig& out);

    void handleIap2StateChanged(bool wireless,
                                iap2::SessionState old_state,
                                iap2::SessionState new_state);
    void handleIap2UnhandledMessage(const iap2::Frame& frame);
    void handleTimer(uint32_t timer_id);

    void teardownWirelessSession(const std::string& reason, bool is_failure);
    void failWirelessWifi(const std::string& reason);
    void teardownWiredSession(const std::string& reason,
                              bool is_failure,
                              bool schedule_restart);
    void startMdnsForWireless(const WifiCredentials& creds);
    static bool appsProbeThunk(void* user, AppsSlot& out);

    Reactor& reactor_;
    pairing::RandomSource& rng_;
    CarPlayConnectivityListener* listener_;
    CarPlayConnectivityConfig config_;

    SessionServer* server_;
    info::AirPlayConfig airplay_cfg_;
    const pairing::Identity* identity_;

    UnavailableAuthProvider default_auth_;
    iap2::AuthProvider* iap2_auth_;

    BtDownstream bt_downstream_;
    UsbDownstream usb_downstream_;
    WifiDownstream wifi_downstream_;
    MdnsDownstream mdns_downstream_;
    WirelessIap2Listener wireless_iap2_listener_;
    WiredIap2Listener wired_iap2_listener_;
    TickTimerHandler timer_handler_;

    BtTransport* bt_transport_override_;
    BtTransportCapability bt_cap_override_;
    bool has_bt_cap_override_;
    SppMemoryBackend* spp_mem_override_;
    AlpsSppLink* alps_link_override_;
    BtSocketOps* rfcomm_socket_ops_override_;
    std::unique_ptr<BtTransport> owned_bt_transport_;
    BtTransport* bt_transport_;
    BtSessionAdapter bt_adapter_;
    iap2::Session* wireless_iap2_session_;
    bool has_compat_report_;
    AlpsCompatReport last_compat_report_;
    bool alps_snapshot_safe_;
    WifiLinkLog wifi_link_log_;

    WifiAp wifi_ap_;
    WifiApCredentialsAdapter wifi_creds_adapter_;
    WifiCredentials active_wifi_creds_;
    MdnsAdvertiser mdns_;

    UsbHostInterface* usb_host_override_;
    TapPortInterface* tap_port_override_;
    UsbHostInterface* owned_usb_host_;
    // Wraps owned_usb_host_ when <data_dir>/role_swap exists (wireless dongles); else NULL.
    RoleSwapLauncher* role_swap_launcher_;
    RoleSwapUsbHost* role_swap_host_;
    TapPortInterface* owned_tap_port_;
    UsbHostInterface* usb_host_;
    TapPortInterface* tap_port_;
    UsbCarPlayBridge* usb_bridge_;
    UsbOwnIsolation usb_own_;
    UsbNodeOps* usb_node_ops_override_;
    UsbBridgeSessionAdapter usb_adapter_;
    iap2::Session* wired_iap2_session_;
    FirewallExecOps* firewall_ops_override_;
    WiredFirewall* wired_firewall_;
    WiredFirewall* wireless_firewall_;
    std::string wireless_firewall_interface_;

    ConnectivityState state_;
    ActiveTransportMode active_mode_;
    int64_t state_entered_ms_;
    BtAddr wireless_peer_;  // the phone of the current wireless session
    bool keep_bt_link_;     // teardown for a restart over a Bluetooth link that has just come back
    bool session_ran_;  // since the last wait: then the phone may be called again at once
    uint32_t iap2_tick_timer_;
    uint32_t wired_retry_timer_;

    bool started_;
    bool stopping_;
    bool in_teardown_;
    bool wireless_transport_ready_;
    unsigned wireless_start_retries_;
    int64_t wireless_start_failed_ms_;
    bool wired_transport_ready_;
    bool pending_wifi_config_request_;
    bool pending_wireless_start_session_;
    bool wireless_station_seen_;
    std::string last_advertised_wireless_ssid_;

    bool wired_ncm_ready_;
    bool pending_wired_start_session_;
    bool wired_bridge_busy_;
    bool wired_gave_up_;
    bool wireless_wifi_failed_;
    bool wired_permanent_giveup_;
    bool wired_trust_prompt_active_;
    WiredRetryBackoff wired_backoff_;
    WiredRetryBackoff wired_bus_backoff_;
    uint32_t wired_reattach_timer_;
    std::string wired_teardown_sig_;
    int64_t wired_last_start_ms_;
    uint64_t wired_fast_reattaches_;
    UsbPresenceProbe* presence_override_;
    std::unique_ptr<UsbPresenceProbe> owned_presence_;
    UsbPresenceProbe* presenceProbe();
    void startReattachWatch();
    void stopReattachWatch();
    void onReattachPoll();
    std::string wired_tap_ifname_;
    uint32_t wired_tap_ifindex_;
    uint8_t wired_tap_mac_[6];
    // Visit 9: DiPlay WiredStartAgain. -1 = not yet in this wired session.
    int64_t wired_start_sent_ms_;
    int64_t wired_link_opened_ms_;
    bool wired_start_repeated_;
    int64_t wired_session_started_ms_;
    unsigned wired_short_sessions_;
    uint16_t wired_effective_current_ma_;
    int64_t wired_iap2_ready_ms_;

    uint64_t rejected_concurrent_attempts_;
    uint64_t failure_teardowns_;
    std::string last_error_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_CARPLAY_CONNECTIVITY_HPP
