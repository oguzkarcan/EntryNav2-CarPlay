#include "carplay/platform/carplay_connectivity.hpp"

#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "carplay/dnssd_txt.hpp"
#include "carplay/iap2_wire.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/hostapd_ctrl.hpp"
#include "carplay/platform/log.hpp"

namespace carplay {
namespace platform {

namespace {

const char* const kTag = "conn";
const int64_t kWirelessStartRetryMs = 15000;
const unsigned kWirelessStartRetries = 10U;

std::string lowercaseHex(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    if (data == NULL || len == 0U) {
        return out;
    }
    out.reserve(len * 2U);
    for (size_t i = 0U; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0fU]);
        out.push_back(kHex[data[i] & 0x0fU]);
    }
    return out;
}

std::string stripIpv6Scope(const Address& addr) {
    if (!addr.valid()) {
        return std::string();
    }
    if (addr.family() == Address::kIPv6) {
        return Address::ipv6(addr.bytes(), 0U, 0U).hostString();
    }
    return addr.hostString();
}

void appendUnique(std::vector<std::string>& dst, const std::string& val) {
    if (val.empty()) {
        return;
    }
    for (size_t i = 0U; i < dst.size(); ++i) {
        if (dst[i] == val) {
            return;
        }
    }
    dst.push_back(val);
}

void queryInterfaceIpAddresses(const std::string& ifname, std::vector<std::string>& out) {
#ifdef _WIN32
    (void)ifname;
    (void)out;
#else
    if (ifname.empty() || ifname.size() >= IFNAMSIZ) {
        return;
    }
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct ifreq req;
        memset(&req, 0, sizeof(req));
        memcpy(req.ifr_name, ifname.c_str(), ifname.size());
        if (::ioctl(fd, SIOCGIFADDR, &req) == 0) {
            char ip_buf[INET_ADDRSTRLEN];
            const struct sockaddr_in* sin = reinterpret_cast<const struct sockaddr_in*>(&req.ifr_addr);
            if (::inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf)) != NULL) {
                appendUnique(out, std::string(ip_buf));
            }
        }
        ::close(fd);
    }

    std::vector<uint8_t> raw;
    if (readFileBounded("/proc/net/if_inet6", 65536U, raw) == kFileReadOk && !raw.empty()) {
        Address ll;
        const std::string content(raw.begin(), raw.end());
        if (parseProcNetIfInet6(content, ifname, ll)) {
            appendUnique(out, stripIpv6Scope(ll));
        }
    }
#endif
}

const char* iap2SessionStateName(iap2::SessionState s) {
    switch (s) {
        case iap2::kSessionIdle: return "idle";
        case iap2::kSessionDetecting: return "detecting";
        case iap2::kSessionSyncing: return "syncing";
        case iap2::kSessionConnected: return "connected";
        case iap2::kSessionIdentifying: return "identifying";
        case iap2::kSessionIdentified: return "identified";
        case iap2::kSessionAuthenticating: return "authenticating";
        case iap2::kSessionAuthenticated: return "authenticated";
        case iap2::kSessionReady: return "ready";
        case iap2::kSessionFailed: return "failed";
    }
    return "unknown";
}

}  // namespace

const char* connectivityStateName(ConnectivityState state) {
    switch (state) {
        case kConnStopped: return "stopped";
        case kConnWaiting: return "waiting";
        case kConnWirelessIap2: return "wireless_iap2";
        case kConnWirelessApStarting: return "wireless_ap_starting";
        case kConnWirelessWaitingAirPlay: return "wireless_waiting_airplay";
        case kConnWiredConfiguring: return "wired_configuring";
        case kConnWiredIap2: return "wired_iap2";
        case kConnWiredWaitingAirPlay: return "wired_waiting_airplay";
        case kConnActiveSession: return "active_session";
    }
    return "unknown";
}

const char* activeTransportModeName(ActiveTransportMode mode) {
    switch (mode) {
        case kActiveNone: return "none";
        case kActiveWireless: return "wireless";
        case kActiveWired: return "wired";
    }
    return "unknown";
}

WiredRetryBackoff::WiredRetryBackoff(const WiredRetryBackoffConfig& cfg)
    : config_(cfg),
      attempts_(0U),
      next_delay_ms_(cfg.initial_ms),
      last_delay_ms_(0),
      exhausted_(false) {}

void WiredRetryBackoff::configure(const WiredRetryBackoffConfig& cfg) {
    config_ = cfg;
    reset();
}

void WiredRetryBackoff::reset() {
    attempts_ = 0U;
    next_delay_ms_ = config_.initial_ms;
    last_delay_ms_ = 0;
    exhausted_ = false;
}

bool WiredRetryBackoff::onFailure(int64_t& delay_ms_out) {
    delay_ms_out = 0;
    if (config_.initial_ms <= 0) {
        return false;
    }
    ++attempts_;
    if (config_.max_attempts > 0U && attempts_ >= config_.max_attempts) {
        exhausted_ = true;
        return false;
    }
    int64_t d = next_delay_ms_ > 0 ? next_delay_ms_ : 1;
    if (config_.max_ms > 0 && d > config_.max_ms) {
        d = config_.max_ms;
    }
    last_delay_ms_ = d;
    delay_ms_out = d;
    if (config_.max_ms > 0) {
        next_delay_ms_ = (d > config_.max_ms / 2) ? config_.max_ms : (d * 2);
    } else {
        next_delay_ms_ = d * 2;
    }
    return true;
}

CarPlayConnectivityConfig::CarPlayConnectivityConfig()
    : enable_wireless(false),
      enable_wired(false),
      accessory_name("BMW EntryNav2"),
      accessory_model("EntryNav2"),
      accessory_manufacturer("BMW"),
      accessory_serial("00000001"),
      accessory_firmware_version("1.0.0"),
      accessory_hardware_version("HU_ENTRYNAV2"),
      language("en"),
      ea_protocol("com.shilapi.xcertplay"),
      wired_available_current_ma(1000U),
      iap2_tick_interval_ms(50),
      handoff_timeout_ms(30000),
      wired_failure_retry_ms(1000),
      wired_failure_retry_max_ms(30000),
      wired_failure_max_attempts(8U),
      wired_bus_drop_retry_ms(1000),
      wired_bus_drop_retry_max_ms(5000),
      wired_fast_reattach(true),
      wired_fast_reattach_poll_ms(250),
      wired_fast_reattach_min_interval_ms(1000),
      start_mdns_on_wireless(true),
      wired_device_identifier_from_mac(true),
      wired_short_session_ms(10000),
      wired_max_short_sessions(5U),
      sdp_socket_path("/var/run/sdp"),
      usb_own_flag_path(),
      usb_own_return(kUsbOwnReturnReset),
      wireless_firewall_config(makeWirelessFirewallConfig()) {
    // Like wired_firewall_config: off unless carplay.conf (applyDaemonFileConfig, default
    // wireless_firewall=1) enables it, so host tests never run the real ip6tables.
    wireless_firewall_config.enabled = false;
    usb_bridge_config.auto_request_carplay_switch = true;
    usb_host_config.detach_kernel_driver = true;
    usb_bridge_config.detach_kernel_driver = true;
}

bool CarPlayConnectivity::UnavailableAuthProvider::getCertificate(
    std::vector<uint8_t>& certificate_out) {
    certificate_out.clear();
    CARPLAY_LOG_ERROR(kTag, "iAP2 auth requested but no AuthProvider is configured (Phase 5)");
    return false;
}

bool CarPlayConnectivity::UnavailableAuthProvider::signChallenge(
    const uint8_t* /*challenge*/,
    size_t /*challenge_len*/,
    std::vector<uint8_t>& signature_out) {
    signature_out.clear();
    CARPLAY_LOG_ERROR(kTag, "iAP2 challenge sign requested but no AuthProvider is configured");
    return false;
}

CarPlayConnectivity::CarPlayConnectivity(Reactor& reactor, pairing::RandomSource& rng)
    : reactor_(reactor),
      rng_(rng),
      listener_(NULL),
      server_(NULL),
      identity_(NULL),
      iap2_auth_(NULL),
      bt_downstream_(this),
      usb_downstream_(this),
      wifi_downstream_(this),
      mdns_downstream_(this),
      wireless_iap2_listener_(this),
      wired_iap2_listener_(this),
      timer_handler_(this),
      bt_transport_override_(NULL),
      bt_cap_override_(),
      has_bt_cap_override_(false),
      spp_mem_override_(NULL),
      alps_link_override_(NULL),
      rfcomm_socket_ops_override_(NULL),
      bt_transport_(NULL),
      bt_adapter_(NULL, NULL, &bt_downstream_),
      wireless_iap2_session_(NULL),
      has_compat_report_(false),
      last_compat_report_(),
      alps_snapshot_safe_(false),
      wifi_link_log_(),
      wifi_ap_(reactor_, rng_),
      wifi_creds_adapter_(&wifi_ap_, &wifi_downstream_),
      mdns_(reactor_),
      usb_host_override_(NULL),
      tap_port_override_(NULL),
      owned_usb_host_(NULL),
      role_swap_launcher_(NULL),
      role_swap_host_(NULL),
      owned_tap_port_(NULL),
      usb_host_(NULL),
      tap_port_(NULL),
      usb_bridge_(NULL),
      usb_own_(),
      usb_node_ops_override_(NULL),
      usb_adapter_(NULL, NULL, &usb_downstream_),
      wired_iap2_session_(NULL),
      firewall_ops_override_(NULL),
      wired_firewall_(NULL),
      wireless_firewall_(NULL),
      state_(kConnStopped),
      active_mode_(kActiveNone),
      state_entered_ms_(0),
      keep_bt_link_(false),
      session_ran_(false),
      iap2_tick_timer_(Reactor::kNoTimer),
      wired_retry_timer_(Reactor::kNoTimer),
      started_(false),
      stopping_(false),
      in_teardown_(false),
      wireless_transport_ready_(false),
      wireless_start_retries_(0U),
      wireless_start_failed_ms_(0),
      wired_transport_ready_(false),
      pending_wifi_config_request_(false),
      pending_wireless_start_session_(false),
      wireless_station_seen_(false),
      wired_ncm_ready_(false),
      pending_wired_start_session_(false),
      wired_bridge_busy_(false),
      wired_gave_up_(false),
      wireless_wifi_failed_(false),
      wired_permanent_giveup_(false),
      wired_trust_prompt_active_(false),
      wired_backoff_(),
      wired_bus_backoff_(),
      wired_reattach_timer_(Reactor::kNoTimer),
      wired_teardown_sig_(),
      wired_last_start_ms_(-1),
      wired_fast_reattaches_(0ULL),
      presence_override_(NULL),
      owned_presence_(),
      wired_tap_ifindex_(0U),
      wired_start_sent_ms_(-1),
      wired_link_opened_ms_(-1),
      wired_start_repeated_(false),
      wired_session_started_ms_(-1),
      wired_short_sessions_(0U),
      wired_effective_current_ma_(1000U),
      wired_iap2_ready_ms_(-1),
      rejected_concurrent_attempts_(0U),
      failure_teardowns_(0U) {
    memset(wired_tap_mac_, 0, sizeof(wired_tap_mac_));
    wifi_link_log_.setAppsProbe(&CarPlayConnectivity::appsProbeThunk, this);
}

CarPlayConnectivity::~CarPlayConnectivity() {
    stop();
    delete wireless_iap2_session_;
    wireless_iap2_session_ = NULL;
    delete wired_iap2_session_;
    wired_iap2_session_ = NULL;
}

void CarPlayConnectivity::setFirewallExecOpsForTest(FirewallExecOps* ops) {
    if (!started_) {
        firewall_ops_override_ = ops;
    }
}

void CarPlayConnectivity::setIap2AuthProvider(iap2::AuthProvider* auth) {
    if (!started_) {
        iap2_auth_ = auth;
    }
}

void CarPlayConnectivity::setBtTransportForTest(BtTransport* transport) {
    if (!started_) {
        bt_transport_override_ = transport;
    }
}

void CarPlayConnectivity::setBtCapabilityForTest(const BtTransportCapability& cap) {
    if (!started_) {
        bt_cap_override_ = cap;
        has_bt_cap_override_ = true;
    }
}

void CarPlayConnectivity::clearBtCapabilityForTest() {
    if (!started_) {
        bt_cap_override_ = BtTransportCapability();
        has_bt_cap_override_ = false;
    }
}

void CarPlayConnectivity::setSppMemoryBackendForTest(SppMemoryBackend* mem) {
    if (!started_) {
        spp_mem_override_ = mem;
    }
}

void CarPlayConnectivity::setAlpsLinkForTest(AlpsSppLink* link) {
    if (!started_) {
        alps_link_override_ = link;
    }
}

void CarPlayConnectivity::setRfcommSocketOpsForTest(BtSocketOps* ops) {
    if (!started_) {
        rfcomm_socket_ops_override_ = ops;
    }
}

void CarPlayConnectivity::setUsbHostForTest(UsbHostInterface* usb) {
    if (!started_) {
        usb_host_override_ = usb;
    }
}

void CarPlayConnectivity::setTapPortForTest(TapPortInterface* tap) {
    if (!started_) {
        tap_port_override_ = tap;
    }
}

BtBackendKind CarPlayConnectivity::activeBtBackend() const {
    return bt_transport_ != NULL ? bt_transport_->backendKind() : kBtBackendNone;
}

void CarPlayConnectivity::setPhonePlaying(bool playing) {
    if (bt_transport_ != NULL) {
        bt_transport_->setPhonePlaying(playing);
    }
}

iap2::AuthProvider& CarPlayConnectivity::effectiveAuthProvider() {
    return iap2_auth_ != NULL ? *iap2_auth_ : default_auth_;
}

void CarPlayConnectivity::setState(ConnectivityState next, const char* reason) {
    if (state_ == next) {
        return;
    }
    const ConnectivityState prev = state_;
    state_ = next;
    state_entered_ms_ = reactor_.now() / 1000000LL;
    if (next == kConnActiveSession) {
        session_ran_ = true;
    }
    if (bt_transport_ != NULL) {
        const bool waiting = next == kConnWaiting;
        bt_transport_->setCallsPaused(!waiting, waiting && session_ran_);
        if (waiting) {
            session_ran_ = false;
        }
    }
    CARPLAY_LOG_INFO(kTag, "state %s -> %s (mode=%s%s%s)",
                     connectivityStateName(prev),
                     connectivityStateName(next),
                     activeTransportModeName(active_mode_),
                     (reason != NULL && reason[0] != '\0') ? ", " : "",
                     (reason != NULL && reason[0] != '\0') ? reason : "");
    if (listener_ != NULL) {
        listener_->onConnectivityStateChanged(prev, next, active_mode_);
    }
}

void CarPlayConnectivity::reportError(const std::string& msg) {
    last_error_ = msg;
    CARPLAY_LOG_ERROR(kTag, "%s", msg.c_str());
    if (listener_ != NULL) {
        listener_->onConnectivityError(msg);
    }
}

iap2::IdentificationConfig CarPlayConnectivity::makeWirelessIdent(const std::string& ssid) const {
    std::vector<uint8_t> bt_mac = config_.bluetooth_mac;
    if (bt_mac.empty() && !airplay_cfg_.bt_mac.empty()) {
        uint8_t parsed[6];
        if (parseMacAddressBytes(airplay_cfg_.bt_mac, parsed)) {
            bt_mac.assign(parsed, parsed + 6);
        }
    }
    return iap2::IdentificationConfig::wirelessBluetooth(
        config_.accessory_name,
        config_.accessory_model,
        config_.accessory_manufacturer,
        config_.accessory_serial,
        config_.accessory_firmware_version,
        config_.accessory_hardware_version,
        bt_mac,
        ssid,
        config_.language,
        config_.ea_protocol);
}

iap2::IdentificationConfig CarPlayConnectivity::makeWiredIdent(uint8_t usb_interface_number) const {
    return iap2::IdentificationConfig::wiredUsb(
        config_.accessory_name,
        config_.accessory_model,
        config_.accessory_manufacturer,
        config_.accessory_serial,
        config_.accessory_firmware_version,
        config_.accessory_hardware_version,
        usb_interface_number,
        config_.language,
        config_.ea_protocol);
}

bool CarPlayConnectivity::start(SessionServer& server,
                                const info::AirPlayConfig& airplay_cfg,
                                const pairing::Identity& identity,
                                const CarPlayConnectivityConfig& config) {
    if (started_) {
        return true;
    }
    if (!reactor_.initialized() || !server.isListening()) {
        reportError("CarPlayConnectivity::start requires initialized Reactor and listening SessionServer");
        return false;
    }

    // Sessions from a previous run are kept allocated by stop() (see there) and deleted here,
    // outside any Session callback.
    delete wireless_iap2_session_;
    wireless_iap2_session_ = NULL;
    delete wired_iap2_session_;
    wired_iap2_session_ = NULL;

    stopping_ = false;
    in_teardown_ = false;
    config_ = config;
    server_ = &server;
    airplay_cfg_ = airplay_cfg;
    identity_ = &identity;
    last_error_.clear();
    wireless_start_retries_ = 0U;
    wireless_transport_ready_ = false;
    wired_transport_ready_ = false;
    pending_wifi_config_request_ = false;
    pending_wireless_start_session_ = false;
    wireless_station_seen_ = false;
    wired_ncm_ready_ = false;
    pending_wired_start_session_ = false;
    wired_start_sent_ms_ = -1;
    wired_link_opened_ms_ = -1;
    wired_iap2_ready_ms_ = -1;
    wired_start_repeated_ = false;
    wired_bridge_busy_ = false;
    handleUsbTrustPromptChanged(false);
    wired_gave_up_ = false;
    wireless_wifi_failed_ = false;
    wired_permanent_giveup_ = false;
    wired_short_sessions_ = 0U;
    wired_session_started_ms_ = -1;
    wired_effective_current_ma_ = config_.wired_available_current_ma;
    wired_iap2_ready_ms_ = -1;
    wired_trust_prompt_active_ = false;
    {
        WiredRetryBackoffConfig bcfg;
        bcfg.initial_ms = config_.wired_failure_retry_ms;
        bcfg.max_ms = config_.wired_failure_retry_max_ms;
        bcfg.max_attempts = config_.wired_failure_max_attempts;
        wired_backoff_.configure(bcfg);
        WiredRetryBackoffConfig bus;
        bus.initial_ms = config_.wired_bus_drop_retry_ms;
        bus.max_ms = config_.wired_bus_drop_retry_max_ms;
        bus.max_attempts = 0U;  // bus-level drop-offs never exhaust the wired retries
        wired_bus_backoff_.configure(bus);
    }
    active_mode_ = kActiveNone;
    active_wifi_creds_ = WifiCredentials();
    last_advertised_wireless_ssid_.clear();
    has_compat_report_ = false;
    last_compat_report_ = AlpsCompatReport();
    alps_snapshot_safe_ = false;

    if (!config_.enable_wireless && !config_.enable_wired) {
        CARPLAY_LOG_INFO(kTag, "wireless and wired transports both disabled by config");
        server_ = NULL;
        identity_ = NULL;
        return true;
    }

    started_ = true;
    server_->setWifiVideoQos(false);

    if (config_.enable_wireless) {
        startWirelessSubsystem();
    } else if (config_.enable_wired) {
        const BtTransportCapability cap =
            has_bt_cap_override_ ? bt_cap_override_ : probeBtTransportCapability();
        last_compat_report_ = probeAlpsSppCompat(
            cap, spp_mem_override_, true, config_.alps_config.slot_policy);
        has_compat_report_ = true;
        CARPLAY_LOG_INFO(kTag, "BT/ALPS compat (wired-only informational): %s",
                         formatAlpsCompatReport(last_compat_report_).c_str());
    }
    if (config_.enable_wired) {
        startWiredSubsystem();
    }

    if (config_.iap2_tick_interval_ms > 0) {
        iap2_tick_timer_ = reactor_.startTimer(config_.iap2_tick_interval_ms,
                                               config_.iap2_tick_interval_ms,
                                               &timer_handler_);
    }

    setState(kConnWaiting, "connectivity started");
    return true;
}

bool CarPlayConnectivity::startWirelessSubsystem() {
    std::string init_ssid = config_.wifi_ap_config.ssid;
    if (init_ssid.empty()) {
        init_ssid = config_.wifi_ap_config.ssid_prefix;
    }
    if (init_ssid.empty()) {
        init_ssid = "BMW-CarPlay";
    }
    last_advertised_wireless_ssid_ = init_ssid;

    const iap2::IdentificationConfig ident = makeWirelessIdent(init_ssid);
    const iap2::SessionConfig scfg = iap2::SessionConfig::wirelessBluetooth(ident);
    wireless_iap2_session_ = new iap2::Session(bt_adapter_,
                                               effectiveAuthProvider(),
                                               wireless_iap2_listener_,
                                               scfg);
    bt_adapter_.setSession(wireless_iap2_session_);
    bt_adapter_.setDownstreamListener(&bt_downstream_);

    wifi_creds_adapter_.setWifiAp(&wifi_ap_);
    wifi_creds_adapter_.setDownstreamListener(&wifi_downstream_);
    wifi_creds_adapter_.clearCredentials();
    wifi_ap_.setListener(&wifi_creds_adapter_);
    mdns_.setListener(&mdns_downstream_);

    if (bt_transport_override_ != NULL) {
        bt_transport_ = bt_transport_override_;
        bt_transport_->setListener(&bt_adapter_);
        if (has_bt_cap_override_) {
            last_compat_report_ = probeAlpsSppCompat(
                bt_cap_override_, spp_mem_override_, false, config_.alps_config.slot_policy);
            has_compat_report_ = true;
            alps_snapshot_safe_ = last_compat_report_.wireless_ready &&
                                  (last_compat_report_.alps.level == kCompatPass ||
                                   last_compat_report_.alps.level == kCompatWarn);
        }
    } else {
        const BtTransportCapability cap =
            has_bt_cap_override_ ? bt_cap_override_ : probeBtTransportCapability();
        logBtTransportCapability(cap);
        last_compat_report_ = probeAlpsSppCompat(
            cap, spp_mem_override_, false, config_.alps_config.slot_policy);
        has_compat_report_ = true;

        if (last_compat_report_.wireless_ready) {
            alps_snapshot_safe_ = true;
            CARPLAY_LOG_INFO(kTag, "ALPS compat gate passed: %s",
                             formatAlpsCompatReport(last_compat_report_).c_str());
            if (spp_mem_override_ != NULL || alps_link_override_ != NULL) {
                owned_bt_transport_.reset(new AlpsBtTransport(
                    reactor_,
                    bt_adapter_,
                    config_.alps_config,
                    spp_mem_override_,
                    alps_link_override_));
            } else {
                owned_bt_transport_ = createBtTransport(reactor_,
                                                        bt_adapter_,
                                                        cap,
                                                        config_.alps_config,
                                                        config_.rfcomm_config,
                                                        config_.sdp_socket_path);
            }
        } else {
            alps_snapshot_safe_ = false;
            CARPLAY_LOG_WARN(kTag,
                             "ALPS compat gate failed (%s); falling back to kernel RFCOMM if available",
                             formatAlpsCompatReport(last_compat_report_).c_str());
            if (cap.rfcommCapable()) {
                if (rfcomm_socket_ops_override_ != NULL) {
                    owned_bt_transport_.reset(new RfcommBtTransport(
                        reactor_,
                        bt_adapter_,
                        config_.rfcomm_config,
                        rfcomm_socket_ops_override_,
                        createBtSdpRegistrar(cap.rfcomm, config_.sdp_socket_path)));
                } else {
                    BtTransportCapability rfcomm_cap = cap;
                    rfcomm_cap.alps_library_present = false;
                    rfcomm_cap.alps_dbus_ready = false;
                    rfcomm_cap.alps_service_owned = false;
                    owned_bt_transport_ = createBtTransport(reactor_,
                                                            bt_adapter_,
                                                            rfcomm_cap,
                                                            config_.alps_config,
                                                            config_.rfcomm_config,
                                                            config_.sdp_socket_path);
                }
            } else {
                owned_bt_transport_.reset();
            }
        }
        bt_transport_ = owned_bt_transport_.get();
    }
    bt_adapter_.setTransport(bt_transport_);

    std::string bt_err;
    if (bt_transport_ == NULL || !bt_transport_->start(&bt_err)) {
        if (bt_transport_ == NULL) {
            CARPLAY_LOG_WARN(kTag,
                             "wireless disabled: ALPS incompatible/unavailable and kernel RFCOMM unavailable");
        } else {
            CARPLAY_LOG_WARN(kTag, "BT transport (%s) failed to start: %s",
                             bt_transport_->backendName(), bt_err.c_str());
        }
        bt_adapter_.setSession(NULL);
        bt_adapter_.setDownstreamListener(NULL);
        bt_adapter_.setTransport(NULL);
        if (wireless_iap2_session_ != NULL) {
            delete wireless_iap2_session_;
            wireless_iap2_session_ = NULL;
        }
        bt_transport_ = NULL;
        owned_bt_transport_.reset();
        alps_snapshot_safe_ = false;
        wireless_transport_ready_ = false;
        wireless_start_failed_ms_ = reactor_.now() / 1000000LL;
        return false;
    }

    wireless_transport_ready_ = true;
    CARPLAY_LOG_INFO(kTag, "wireless BT transport started (backend=%s)",
                     bt_transport_->backendName());
    return true;
}

bool CarPlayConnectivity::startWiredSubsystem() {
    // Visit 7: the head unit's ip6tables policy is DROP for everything except `lo`. Start the
    // scoped hole manager first so the stale cleanup runs before any wired session.
    if (config_.wired_firewall_config.enabled && wired_firewall_ == NULL) {
        WiredFirewallConfig fw_cfg = config_.wired_firewall_config;
        if (!config_.tap_config.interface_name.empty()) {
            fw_cfg.interface_name = config_.tap_config.interface_name;
        }
        wired_firewall_ = new WiredFirewall(reactor_, fw_cfg, firewall_ops_override_);
        if (!wired_firewall_->start()) {
            delete wired_firewall_;
            wired_firewall_ = NULL;
        }
    }

    const iap2::IdentificationConfig ident = makeWiredIdent(0U);
    const iap2::SessionConfig scfg =
        iap2::SessionConfig::wiredUsb(ident, wired_effective_current_ma_);
    wired_iap2_session_ = new iap2::Session(usb_adapter_,
                                            effectiveAuthProvider(),
                                            wired_iap2_listener_,
                                            scfg);
    usb_adapter_.setSession(wired_iap2_session_);
    usb_adapter_.setDownstreamListener(&usb_downstream_);

    if (usb_host_override_ != NULL) {
        usb_host_ = usb_host_override_;
    } else {
        owned_usb_host_ = new UsbHost(config_.usb_host_config);
        usb_host_ = owned_usb_host_;
        maybeEnableRoleSwap();
    }

    if (tap_port_override_ != NULL) {
        tap_port_ = tap_port_override_;
    } else {
        owned_tap_port_ = new TapIface(config_.tap_config);
        tap_port_ = owned_tap_port_;
    }

    UsbCarPlayBridgeConfig usb_cfg = config_.usb_bridge_config;
    if (usb_cfg.lockdown_data_dir.empty() && !config_.data_dir.empty()) {
        usb_cfg.lockdown_data_dir = config_.data_dir;
    }
    usb_bridge_ = new UsbCarPlayBridge(*usb_host_, *tap_port_, usb_cfg);
    usb_adapter_.setBridge(usb_bridge_);
    usb_own_.configure(config_.usb_own_flag_path, config_.usb_own_return, usb_node_ops_override_);
    if (usb_own_.enabled()) {
        usb_bridge_->setUsbOwnIsolation(&usb_own_);
        CARPLAY_LOG_INFO(kTag,
                         "wired USB ownership isolation on (usb_own_isolate=1, flag %s, "
                         "usb_own_return=%s): DDPServer is kept away from the CarPlay-mode iPhone",
                         config_.usb_own_flag_path.c_str(), usbOwnReturnName(config_.usb_own_return));
    }

    if (!usb_bridge_->start(reactor_, &usb_adapter_)) {
        CARPLAY_LOG_WARN(kTag, "wired UsbCarPlayBridge failed to start");
        usb_adapter_.setSession(NULL);
        usb_adapter_.setDownstreamListener(NULL);
        usb_adapter_.setBridge(NULL);
        delete wired_iap2_session_;
        wired_iap2_session_ = NULL;
        delete usb_bridge_;
        usb_bridge_ = NULL;
        deleteOwnedUsbHost();
        if (owned_tap_port_ != NULL) {
            delete owned_tap_port_;
            owned_tap_port_ = NULL;
        }
        usb_host_ = NULL;
        tap_port_ = NULL;
        wired_transport_ready_ = false;
        return false;
    }

    wired_transport_ready_ = true;
    wired_last_start_ms_ = reactor_.now() / 1000000LL;
    CARPLAY_LOG_INFO(kTag, "wired USB CarPlay bridge started (detach_usbfs=%s)",
                     config_.usb_bridge_config.detach_usbfs_driver ? "true" : "false");
    CARPLAY_LOG_INFO(kTag,
                     "wired iAP2 PowerSourceUpdate: %u mA available to the iPhone "
                     "(wired_available_current_ma); fast re-attach %s; bus drop-off retry %lld..%lld "
                     "ms, not counted toward the %u-attempt give-up",
                     static_cast<unsigned>(wired_effective_current_ma_),
                     config_.wired_fast_reattach ? "on" : "off",
                     static_cast<long long>(config_.wired_bus_drop_retry_ms),
                     static_cast<long long>(config_.wired_bus_drop_retry_max_ms),
                     config_.wired_failure_max_attempts);
    return true;
}

void CarPlayConnectivity::maybeEnableRoleSwap() {
#ifdef __linux__
    if (config_.data_dir.empty()) {
        return;
    }
    const std::string flag = joinPath(config_.data_dir, contract::kDongleFlagName);
    if (!pathExists(flag)) {
        // Off in the menu. The guard below also unticks it: say so at every later start too.
        if (pathExists(joinPath(config_.data_dir, role_swap::kDisabledFile))) {
            CARPLAY_LOG_WARN(kTag,
                             "USB role swap for wireless CarPlay dongles is still off since the head "
                             "unit restarted during it (%s/%s). Tick \"Wireless dongle\" in the menu "
                             "to try again",
                             config_.data_dir.c_str(), role_swap::kDisabledFile);
        }
        return;
    }
    if (role_swap::checkDisabled(config_.data_dir, role_swap::readBootId())) {
        CARPLAY_LOG_WARN(kTag,
                         "USB role swap for wireless CarPlay dongles is off: the head unit "
                         "restarted during an earlier attempt (%s/%s). Tick \"Wireless dongle\" in "
                         "the menu to try again",
                         config_.data_dir.c_str(), role_swap::kDisabledFile);
        removeFile(flag);
        return;
    }
    role_swap_launcher_ = new ProcessRoleSwapLauncher(config_.data_dir);
    role_swap_host_ = new RoleSwapUsbHost(*owned_usb_host_, *role_swap_launcher_);
    usb_host_ = role_swap_host_;
    CARPLAY_LOG_INFO(kTag, "USB role swap for wireless CarPlay dongles enabled (menu)");
#endif
}

void CarPlayConnectivity::deleteOwnedUsbHost() {
    delete role_swap_host_;
    role_swap_host_ = NULL;
    delete role_swap_launcher_;
    role_swap_launcher_ = NULL;
    delete owned_usb_host_;
    owned_usb_host_ = NULL;
}

void CarPlayConnectivity::ensureWiredRestartIfEnabled() {
    if (!started_ || stopping_ || !config_.enable_wired || wired_gave_up_ || usb_bridge_ == NULL) {
        return;
    }
    if (wired_retry_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(wired_retry_timer_);
        wired_retry_timer_ = Reactor::kNoTimer;
    }
    stopReattachWatch();
    if (usb_bridge_->state() == kBridgeStopped) {
        if (usb_bridge_->start(reactor_, &usb_adapter_)) {
            wired_transport_ready_ = true;
            wired_last_start_ms_ = reactor_.now() / 1000000LL;
        }
    }
}

UsbPresenceProbe* CarPlayConnectivity::presenceProbe() {
    if (presence_override_ != NULL) {
        return presence_override_;
    }
    if (usb_host_override_ != NULL) {
        return NULL;  // host tests with a fake USB host: never scan the build machine's sysfs
    }
    if (!owned_presence_) {
        owned_presence_.reset(new SysfsUsbPresenceProbe(config_.usb_host_config.sysfs_devices_root));
    }
    return owned_presence_.get();
}

void CarPlayConnectivity::startReattachWatch() {
    stopReattachWatch();
    UsbPresenceProbe* probe = presenceProbe();
    if (!config_.wired_fast_reattach || probe == NULL || config_.wired_fast_reattach_poll_ms <= 0) {
        return;
    }
    wired_teardown_sig_ = probe->appleDeviceSignature();
    const int64_t poll_ms =
        wired_gave_up_
            ? (config_.wired_fast_reattach_poll_ms < 1000 ? 1000 : config_.wired_fast_reattach_poll_ms)
            : config_.wired_fast_reattach_poll_ms;
    wired_reattach_timer_ = reactor_.startTimer(poll_ms, poll_ms, &timer_handler_);
}

void CarPlayConnectivity::stopReattachWatch() {
    if (wired_reattach_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(wired_reattach_timer_);
        wired_reattach_timer_ = Reactor::kNoTimer;
    }
}

void CarPlayConnectivity::onReattachPoll() {
    const bool watching_after_giveup = wired_gave_up_ && !wired_permanent_giveup_;
    if (active_mode_ != kActiveNone ||
        (!watching_after_giveup && wired_retry_timer_ == Reactor::kNoTimer)) {
        stopReattachWatch();
        return;
    }
    UsbPresenceProbe* probe = presenceProbe();
    if (probe == NULL) {
        stopReattachWatch();
        return;
    }
    const std::string sig = probe->appleDeviceSignature();
    if (sig.empty()) {
        wired_teardown_sig_.clear();  // gone: whatever appears next is a new instance
        return;
    }
    if (sig == wired_teardown_sig_) {
        return;
    }
    const int64_t now_ms = reactor_.now() / 1000000LL;
    if (wired_last_start_ms_ >= 0 &&
        now_ms - wired_last_start_ms_ < config_.wired_fast_reattach_min_interval_ms) {
        return;  // rate limit: retried on a later poll (or by the backoff timer)
    }
    ++wired_fast_reattaches_;
    if (watching_after_giveup) {
        CARPLAY_LOG_INFO(kTag,
                         "wired recovery: new Apple USB device %s after give-up (was %s); "
                         "resetting retry budget and reconnecting",
                         sig.c_str(), wired_teardown_sig_.empty() ? "none" : wired_teardown_sig_.c_str());
        wired_gave_up_ = false;
        wired_backoff_.reset();
        wired_bus_backoff_.reset();
        wired_short_sessions_ = 0U;
    } else {
        CARPLAY_LOG_INFO(kTag,
                         "wired fast re-attach: new Apple USB device %s (was %s); retrying now "
                         "instead of waiting for the backoff timer",
                         sig.c_str(), wired_teardown_sig_.empty() ? "none" : wired_teardown_sig_.c_str());
    }
    wired_teardown_sig_ = sig;
    if (wired_retry_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(wired_retry_timer_);
        wired_retry_timer_ = Reactor::kNoTimer;
    }
    ensureWiredRestartIfEnabled();
}

bool CarPlayConnectivity::isWiredBusDropReason(const std::string& reason) {
    return reason.find("consecutive USB URB errors") != std::string::npos ||
           reason.find("left the bus") != std::string::npos ||
           reason.find("disconnected before session ready") != std::string::npos;
}

void CarPlayConnectivity::stop() {
    if (!started_ && state_ == kConnStopped) {
        return;
    }
    stopping_ = true;
    in_teardown_ = true;

    if (iap2_tick_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(iap2_tick_timer_);
        iap2_tick_timer_ = Reactor::kNoTimer;
    }
    if (wired_retry_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(wired_retry_timer_);
        wired_retry_timer_ = Reactor::kNoTimer;
    }
    stopReattachWatch();

    if (server_ != NULL && server_->hasActiveSession()) {
        server_->closeActiveSession();
    }
    if (server_ != NULL) {
        server_->setWifiVideoQos(false);
    }

    // Tear down wireless side (Wi-Fi link log, mDNS, AP restore, iAP2, BT + ALPS slot 5 restore).
    wifi_link_log_.turn(static_cast<uint32_t>(reactor_.now() / 1000000LL), false);
    wifi_link_log_.enable("");
    alps_snapshot_safe_ = false;
    mdns_.setListener(NULL);
    mdns_.stop();

    wifi_ap_.setListener(NULL);
    wifi_creds_adapter_.setDownstreamListener(NULL);
    wifi_creds_adapter_.setWifiAp(NULL);
    wifi_creds_adapter_.clearCredentials();
    wifi_ap_.stopSync();
    active_wifi_creds_ = WifiCredentials();

    bt_adapter_.setSession(NULL);
    bt_adapter_.setDownstreamListener(NULL);
    bt_adapter_.setTransport(NULL);
    // Do NOT delete the sessions here: stop() can be called reentrantly from a connectivity or
    // listener callback while Session::onLinkPayload()/tick() is still on the stack, and deleting
    // it would be a use-after-free. They stay allocated (reset + detached) and are deleted by
    // start() or ~CarPlayConnectivity().
    if (wireless_iap2_session_ != NULL) {
        if (wireless_iap2_session_->state() != iap2::kSessionIdle) {
            wireless_iap2_session_->reset(false);
        }
    }
    if (bt_transport_ != NULL) {
        bt_transport_->stop();
        bt_transport_->setListener(NULL);
        bt_transport_ = NULL;
    }
    owned_bt_transport_.reset();

    // Tear down wired side (iAP2, USB bridge -> TAP close & USB interface release).
    usb_adapter_.setSession(NULL);
    usb_adapter_.setDownstreamListener(NULL);
    usb_adapter_.setBridge(NULL);
    if (wired_iap2_session_ != NULL) {
        if (wired_iap2_session_->state() != iap2::kSessionIdle) {
            wired_iap2_session_->reset(false);
        }
    }
    if (usb_bridge_ != NULL) {
        usb_bridge_->stop();
        delete usb_bridge_;
        usb_bridge_ = NULL;
    }
    usb_own_.release("carplayd stopping", true);
    deleteOwnedUsbHost();
    if (owned_tap_port_ != NULL) {
        delete owned_tap_port_;
        owned_tap_port_ = NULL;
    }
    usb_host_ = NULL;
    tap_port_ = NULL;
    if (wired_firewall_ != NULL) {
        // Daemon exit: bounded synchronous removal (the reactor is shutting down anyway).
        wired_firewall_->stopSync(4000);
        delete wired_firewall_;
        wired_firewall_ = NULL;
    }
    if (wireless_firewall_ != NULL) {
        wireless_firewall_->stopSync(4000);
        delete wireless_firewall_;
        wireless_firewall_ = NULL;
        wireless_firewall_interface_.clear();
    }

    active_mode_ = kActiveNone;
    wireless_transport_ready_ = false;
    wired_transport_ready_ = false;
    pending_wifi_config_request_ = false;
    pending_wireless_start_session_ = false;
    wireless_station_seen_ = false;
    wired_ncm_ready_ = false;
    pending_wired_start_session_ = false;
    wired_start_sent_ms_ = -1;
    wired_link_opened_ms_ = -1;
    wired_iap2_ready_ms_ = -1;
    wired_start_repeated_ = false;
    wired_bridge_busy_ = false;
    handleUsbTrustPromptChanged(false);
    wired_gave_up_ = false;
    wired_permanent_giveup_ = false;
    wired_short_sessions_ = 0U;
    wired_session_started_ms_ = -1;
    wired_trust_prompt_active_ = false;
    wired_backoff_.reset();
    wired_bus_backoff_.reset();
    server_ = NULL;
    identity_ = NULL;
    started_ = false;
    in_teardown_ = false;

    setState(kConnStopped, "connectivity stopped");
}

void CarPlayConnectivity::onAirPlaySessionStarted() {
    if (!started_ || stopping_ || state_ == kConnStopped) {
        return;
    }
    if (active_mode_ == kActiveWired) {
        wired_backoff_.reset();
        wired_bus_backoff_.reset();
        wired_gave_up_ = false;
    }
    wireless_wifi_failed_ = false;
    const bool entering_active = (state_ != kConnActiveSession);
    if (entering_active && active_mode_ == kActiveWired) {
        wired_session_started_ms_ = reactor_.now() / 1000000LL;
    }
    setState(kConnActiveSession, "AirPlay session active");
    if (entering_active && active_mode_ == kActiveWireless && server_ != NULL) {
        const SocketHandle sock = server_->controlSocketHandle();
        if (sock != kInvalidSocket) {
            wifi_link_log_.connected(static_cast<int>(sock));
            wifi_link_log_.turn(static_cast<uint32_t>(reactor_.now() / 1000000LL), true);
        }
    }
}

void CarPlayConnectivity::onAirPlaySessionEnded() {
    if (!started_ || stopping_ || in_teardown_ || state_ == kConnStopped) {
        return;
    }
    if (active_mode_ == kActiveWireless) {
        teardownWirelessSession("AirPlay session ended", false);
    } else if (active_mode_ == kActiveWired) {
        // Visit 9b: sessions that reach active and end within seconds reset the retry backoff
        // every time, so the loop never ended and DDPServer stayed stopped. Cap it.
        if (wired_session_started_ms_ >= 0) {
            const int64_t lasted_ms = reactor_.now() / 1000000LL - wired_session_started_ms_;
            wired_session_started_ms_ = -1;
            if (lasted_ms < config_.wired_short_session_ms) {
                ++wired_short_sessions_;
            } else {
                wired_short_sessions_ = 0U;
            }
            CARPLAY_LOG_WARN(kTag, "wired AirPlay session ended after %lld ms (%u short in a row)",
                             static_cast<long long>(lasted_ms), wired_short_sessions_);
            if (config_.wired_max_short_sessions > 0U &&
                wired_short_sessions_ >= config_.wired_max_short_sessions) {
                wired_short_sessions_ = 0U;
                wired_gave_up_ = true;
                char msg_buf[160];
                snprintf(msg_buf, sizeof(msg_buf),
                         "wired USB gave up: %u AirPlay sessions in a row ended within %lld ms",
                         config_.wired_max_short_sessions,
                         static_cast<long long>(config_.wired_short_session_ms));
                teardownWiredSession(msg_buf, true, false);
                return;
            }
        }
        if (usb_bridge_ != NULL &&
            usb_bridge_->state() != kBridgeStopped &&
            usb_bridge_->state() != kBridgeWaiting) {
            teardownWiredSession("AirPlay session ended", false, true);
        } else {
            active_mode_ = kActiveNone;
            if (server_ != NULL) {
                server_->setWifiVideoQos(false);
            }
            setState(kConnWaiting, "AirPlay session ended");
        }
    } else {
        if (server_ != NULL) {
            server_->setWifiVideoQos(false);
        }
        setState(kConnWaiting, "direct AirPlay session ended");
        if (started_ && !stopping_) {
            ensureWiredRestartIfEnabled();
        }
    }
}

void CarPlayConnectivity::abandonWiredSession(const std::string& reason) {
    if (!started_ || stopping_ || in_teardown_ || active_mode_ != kActiveWired) {
        return;
    }
    wired_session_started_ms_ = -1;
    teardownWiredSession(reason, true, true);
}

bool CarPlayConnectivity::resubscribeRouteGuidance() {
    iap2::Session* session = NULL;
    if (active_mode_ == kActiveWired) {
        session = wired_iap2_session_;
    } else if (active_mode_ == kActiveWireless) {
        session = wireless_iap2_session_;
    }
    return session != NULL && session->resubscribeRouteGuidance();
}

void CarPlayConnectivity::onAirPlayIapMessage(const uint8_t* data, size_t len) {
    (void)data;
    CARPLAY_LOG_DEBUG(kTag, "received AirPlay type-130 iAP2 payload (%zu bytes)", len);
}

// ------------------------------------------------------------------------------------------------
// Wireless flow
// ------------------------------------------------------------------------------------------------

void CarPlayConnectivity::handleBtConnected(const BtAddr& peer) {
    if (!started_ || stopping_) {
        return;
    }
    // The phone was out of Bluetooth range for a while and is back: start CarPlay anew. Seen in a
    // car: without this the music stays silent and the phone leaves the Wi-Fi a minute later.
    // Only with bt_dial, the one way this was tried.
    if (config_.alps_config.dial_phone && active_mode_ == kActiveWireless &&
        state_ == kConnActiveSession && wireless_iap2_session_ != NULL &&
        wireless_iap2_session_->state() == iap2::kSessionIdle &&
        peer.toString() == wireless_peer_.toString()) {
        keep_bt_link_ = true;
        teardownWirelessSession("the phone's Bluetooth is back; starting CarPlay again", false);
        keep_bt_link_ = false;
        if (!started_ || stopping_) {
            return;
        }
    }
    if (active_mode_ != kActiveNone || state_ != kConnWaiting) {
        ++rejected_concurrent_attempts_;
        CARPLAY_LOG_WARN(kTag, "rejecting BT peer %s: busy in state %s (%s)",
                         peer.toString().c_str(),
                         connectivityStateName(state_),
                         activeTransportModeName(active_mode_));
        if (bt_transport_ != NULL) {
            bt_adapter_.setSession(NULL);
            bt_transport_->disconnect("busy with another CarPlay session");
        }
        return;
    }

    CARPLAY_LOG_INFO(kTag, "BT peer connected (%s); starting wireless iAP2 bootstrap",
                     peer.toString().c_str());
    if (wireless_iap2_session_ != NULL &&
        wireless_iap2_session_->state() != iap2::kSessionIdle) {
        wireless_iap2_session_->reset(false);
    }
    bt_adapter_.setSession(wireless_iap2_session_);
    active_mode_ = kActiveWireless;
    wireless_peer_ = peer;
    if (server_ != NULL) {
        server_->setWifiVideoQos(true);
    }
    pending_wifi_config_request_ = false;
    pending_wireless_start_session_ = false;
    wireless_station_seen_ = false;
    setState(kConnWirelessIap2, "BT SPP connected");
}

void CarPlayConnectivity::handleBtDisconnected(const std::string& reason) {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    if (active_mode_ != kActiveWireless) {
        return;
    }
    if (state_ == kConnWirelessIap2 || state_ == kConnWirelessApStarting) {
        teardownWirelessSession("BT disconnected before Wi-Fi handoff: " + reason, true);
    } else {
        CARPLAY_LOG_INFO(kTag,
                         "BT RFCOMM disconnected after Wi-Fi handoff (%s); keeping AP/AirPlay alive",
                         reason.c_str());
        if (state_ == kConnActiveSession && bt_transport_ != NULL) {
            bt_transport_->callWhenPhoneReturns();
        }
    }
}

void CarPlayConnectivity::handleWirelessIap2Ready() {
    if (!started_ || stopping_ || active_mode_ != kActiveWireless) {
        return;
    }
    setState(kConnWirelessApStarting, "iAP2 identified & authenticated; starting Wi-Fi AP");

    if (wifi_ap_.state() == kWifiApRunning) {
        handleWifiApStarted(wifi_ap_.credentials());
        return;
    }

    std::string err;
    if (!wifi_ap_.start(config_.wifi_ap_config, &err)) {
        failWirelessWifi("WifiAp start failed: " + err);
        return;
    }
    // alpha.9: the backend is resolved in start(): open the hole on the AP interface before the
    // phone joins (0x5703 / 0x4301 follow once the AP is up).
    openWirelessFirewall((wifi_ap_.activeBackend() == kWifiApBackendNative)
                             ? config_.wifi_ap_config.native_interface_name
                             : config_.wifi_ap_config.interface_name,
                         "wireless Wi-Fi AP starting");
}

void CarPlayConnectivity::openWirelessFirewall(const std::string& iface, const char* reason) {
    if (!config_.wireless_firewall_config.enabled || iface.empty() || !started_ || stopping_) {
        return;
    }
    if (wireless_firewall_ != NULL &&
        wireless_firewall_->wantOpen() == false && wireless_firewall_->busy() == false &&
        wireless_firewall_interface_ != iface) {
        // A different AP backend/interface than last time: rebuild for the new interface.
        wireless_firewall_->stopSync(4000);
        delete wireless_firewall_;
        wireless_firewall_ = NULL;
    }
    if (wireless_firewall_ == NULL) {
        WiredFirewallConfig fw_cfg = config_.wireless_firewall_config;
        fw_cfg.interface_name = iface;
        wireless_firewall_ = new WiredFirewall(reactor_, fw_cfg, firewall_ops_override_);
        wireless_firewall_interface_ = iface;
        if (!wireless_firewall_->start()) {
            delete wireless_firewall_;
            wireless_firewall_ = NULL;
            CARPLAY_LOG_WARN(kTag, "wireless firewall: no ip6tables/iptables; %s traffic stays subject "
                             "to the head unit's DROP policy", iface.c_str());
            return;
        }
    } else if (wireless_firewall_interface_ != iface) {
        CARPLAY_LOG_WARN(kTag, "wireless firewall: hole is on %s, AP now on %s (rebuilt next session)",
                         wireless_firewall_interface_.c_str(), iface.c_str());
    }
    CARPLAY_LOG_INFO(kTag, "wireless firewall: opening ACCEPT hole on %s (%s)", iface.c_str(), reason);
    wireless_firewall_->requestOpen(reason);
}

void CarPlayConnectivity::closeWirelessFirewall(const char* reason) {
    if (wireless_firewall_ != NULL && started_ && !stopping_) {
        wireless_firewall_->requestClose(reason, 0);
    }
}

void CarPlayConnectivity::handleWirelessIap2Error(const std::string& reason) {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    // If 0x5702 arrived while WifiAp was still starting asynchronously, wait for onWifiApStarted().
    if (pending_wifi_config_request_ &&
        wifi_ap_.state() == kWifiApStartingWaitCtrl &&
        reason.find("0x5702") != std::string::npos) {
        CARPLAY_LOG_INFO(kTag, "deferring 0x5703 response until Wi-Fi AP finishes starting");
        return;
    }
    handleWirelessIap2Failure(reason);
}

void CarPlayConnectivity::handleWirelessIap2Failure(const std::string& reason) {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    if (active_mode_ != kActiveWireless) {
        return;
    }
    if (state_ == kConnWirelessIap2 || state_ == kConnWirelessApStarting) {
        teardownWirelessSession("wireless iAP2 failure: " + reason, true);
    } else {
        CARPLAY_LOG_WARN(kTag, "ignoring late BT iAP2 error after handoff: %s", reason.c_str());
    }
}

bool CarPlayConnectivity::handleWirelessWifiRequested(iap2::WiFiConfiguration& out) {
    if (!started_ || stopping_ || active_mode_ != kActiveWireless) {
        return false;
    }
    if (wifi_creds_adapter_.provideWiFiConfiguration(out)) {
        return true;
    }
    if (wifi_ap_.state() == kWifiApStartingWaitCtrl) {
        pending_wifi_config_request_ = true;
    }
    return false;
}

bool CarPlayConnectivity::populateWirelessStartSession(iap2::StartSessionConfig& out) const {
    if (server_ == NULL || !wifi_creds_adapter_.hasCredentials()) {
        return false;
    }
    iap2::WiFiConfiguration wcfg;
    if (!wifi_creds_adapter_.provideWiFiConfiguration(wcfg)) {
        return false;
    }

    out = iap2::StartSessionConfig();
    out.wireless_ssid = wcfg.ssid;
    out.wireless_passphrase = wcfg.passphrase;
    out.has_wireless_passphrase =
        !wcfg.passphrase.empty() || wcfg.security_type == iap2::kWirelessSecurityNone;
    out.has_wireless_channel = true;
    out.wireless_channel = wcfg.channel;
    out.has_wireless_security_type = true;
    out.wireless_security_type = wcfg.security_type;

    out.wireless_ips = config_.wireless_ips_override;
    if (out.wireless_ips.empty()) {
        const std::string& ap_iface = (wifi_ap_.activeBackend() == kWifiApBackendNative)
            ? config_.wifi_ap_config.native_interface_name
            : config_.wifi_ap_config.interface_name;
        queryInterfaceIpAddresses(ap_iface, out.wireless_ips);
    }
    if (out.wireless_ips.empty() && active_wifi_creds_.has_bssid) {
        appendUnique(out.wireless_ips,
                     stripIpv6Scope(computeEui64LinkLocal(active_wifi_creds_.bssid)));
    }
    if (out.wireless_ips.empty()) {
        CARPLAY_LOG_WARN(kTag, "no wireless host IP discovered for 0x4301; using 127.0.0.1 fallback");
        out.wireless_ips.push_back("127.0.0.1");
    }

    out.has_airplay_port = true;
    out.airplay_port = server_->controlPort();
    out.device_identifier = airplay_cfg_.device_id;
    if (identity_ != NULL) {
        out.public_key = lowercaseHex(identity_->keys.public_key, sizeof(identity_->keys.public_key));
    }
    out.source_version = airplay_cfg_.source_version;
    return true;
}

bool CarPlayConnectivity::handleWirelessStartSessionRequested(
    const iap2::CarPlayAvailability& avail,
    iap2::StartSessionConfig& out) {
    if (!started_ || stopping_ || active_mode_ != kActiveWireless) {
        return false;
    }
    if (avail.wireless.present && avail.wireless.has_available && !avail.wireless.available) {
        CARPLAY_LOG_WARN(kTag, "phone reported wireless CarPlay unavailable in 0x4300");
        return false;
    }
    if (!wifi_creds_adapter_.hasCredentials()) {
        if (wifi_ap_.state() == kWifiApStartingWaitCtrl) {
            pending_wireless_start_session_ = true;
        }
        return false;
    }
    if (!populateWirelessStartSession(out)) {
        return false;
    }
    if (state_ != kConnActiveSession) {
        setState(kConnWirelessWaitingAirPlay, "wireless 0x4301 CarPlayStartSession sent");
    }
    return true;
}

void CarPlayConnectivity::startMdnsForWireless(const WifiCredentials& creds) {
    if (!config_.start_mdns_on_wireless || server_ == NULL || identity_ == NULL) {
        return;
    }
    std::string err;
    if (!mdns_.available() && !mdns_.load(&err)) {
        CARPLAY_LOG_WARN(kTag, "mDNS advertiser unavailable (%s); continuing via iAP2 0x4301",
                         err.c_str());
        return;
    }
    MdnsServiceConfig mcfg;
    mcfg.service_name = !airplay_cfg_.device_name.empty() ? airplay_cfg_.device_name : creds.ssid;
    mcfg.regtype = dnssd::kAirPlayServiceType;
    mcfg.domain = dnssd::kAirPlayDefaultDomain;
    mcfg.port = server_->controlPort();
    if (!dnssd::buildAirPlayTxtRecord(airplay_cfg_, *identity_, mcfg.txt_record, &err)) {
        CARPLAY_LOG_WARN(kTag, "failed to build _airplay._tcp TXT record: %s", err.c_str());
        return;
    }
    if (!mdns_.start(mcfg, &err)) {
        CARPLAY_LOG_WARN(kTag, "MdnsAdvertiser::start failed: %s", err.c_str());
    }
}

void CarPlayConnectivity::handleWifiApStarted(const WifiCredentials& creds) {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    if (active_mode_ != kActiveWireless) {
        return;
    }
    active_wifi_creds_ = creds;
    const std::string& ap_iface = (wifi_ap_.activeBackend() == kWifiApBackendNative)
        ? config_.wifi_ap_config.native_interface_name
        : config_.wifi_ap_config.interface_name;
    wifi_link_log_.enable(ap_iface.c_str());
    openWirelessFirewall(ap_iface, "Wi-Fi AP ready");  // idempotent
    if (listener_ != NULL) {
        listener_->onWirelessCredentialsReady(creds);
    }
    if (!started_ || stopping_ || in_teardown_ || active_mode_ != kActiveWireless) {
        return;
    }

    startMdnsForWireless(creds);
    if (state_ != kConnActiveSession) {
        setState(kConnWirelessWaitingAirPlay, "Wi-Fi AP ready");
    }
    if (!started_ || stopping_ || in_teardown_ || active_mode_ != kActiveWireless) {
        return;
    }

    if (wireless_iap2_session_ != NULL && wireless_iap2_session_->isIdentified() &&
        creds.ssid != last_advertised_wireless_ssid_) {
        last_advertised_wireless_ssid_ = creds.ssid;
        wireless_iap2_session_->sendIdentificationUpdate(makeWirelessIdent(creds.ssid));
    }

    if (pending_wifi_config_request_ &&
        wireless_iap2_session_ != NULL &&
        wireless_iap2_session_->isReady()) {
        pending_wifi_config_request_ = false;
        iap2::Frame frame;
        std::string err;
        if (buildAccessoryWiFiConfigFrame(creds, frame, &err)) {
            wireless_iap2_session_->sendControlMessage(frame);
        } else {
            CARPLAY_LOG_ERROR(kTag, "failed to encode deferred 0x5703 frame: %s", err.c_str());
        }
    }

    if (pending_wireless_start_session_ &&
        wireless_iap2_session_ != NULL &&
        wireless_iap2_session_->isReady()) {
        pending_wireless_start_session_ = false;
        iap2::StartSessionConfig scfg;
        if (populateWirelessStartSession(scfg)) {
            wireless_iap2_session_->sendStartCarPlaySession(scfg);
        }
    }
}

void CarPlayConnectivity::handleWifiApStopped() {
    active_wifi_creds_ = WifiCredentials();
}

void CarPlayConnectivity::handleWifiApRestarting(int attempt, const std::string& reason) {
    CARPLAY_LOG_WARN(kTag, "Wi-Fi AP restarting (attempt=%d, reason=%s)", attempt, reason.c_str());
}

void CarPlayConnectivity::handleWifiApFailed(const std::string& reason) {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    if (active_mode_ == kActiveWireless) {
        failWirelessWifi("Wi-Fi AP failed: " + reason);
    }
}

void CarPlayConnectivity::handleWifiStationConnected(const std::string& mac) {
    CARPLAY_LOG_INFO(kTag, "Wi-Fi station connected: %s", mac.c_str());
    if (active_mode_ == kActiveWireless) {
        wireless_station_seen_ = true;
    }
}

void CarPlayConnectivity::handleWifiStationDisconnected(const std::string& mac) {
    CARPLAY_LOG_INFO(kTag, "Wi-Fi station disconnected: %s", mac.c_str());
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    if (active_mode_ == kActiveWireless &&
        wireless_station_seen_ &&
        wifi_ap_.connectedStations().empty() &&
        (state_ == kConnWirelessWaitingAirPlay || state_ == kConnActiveSession)) {
        const std::string reason = "Wi-Fi station disconnected: " + mac;
        if (state_ == kConnActiveSession) {
            teardownWirelessSession(reason, true);  // it worked until now: out of range, or parked
        } else {
            failWirelessWifi(reason);
        }
    }
}

void CarPlayConnectivity::handleMdnsRegistered(const std::string& assigned_name,
                                               const std::string& regtype,
                                               const std::string& domain) {
    CARPLAY_LOG_INFO(kTag, "mDNS registered \"%s.%s%s\"",
                     assigned_name.c_str(), regtype.c_str(), domain.c_str());
}

void CarPlayConnectivity::handleMdnsRenamed(const std::string& old_name,
                                            const std::string& new_name) {
    CARPLAY_LOG_WARN(kTag, "mDNS name conflict renamed \"%s\" -> \"%s\"",
                     old_name.c_str(), new_name.c_str());
}

void CarPlayConnectivity::handleMdnsError(DnsServiceErrorType code, const std::string& message) {
    CARPLAY_LOG_WARN(kTag, "mDNS error (%d): %s", static_cast<int>(code), message.c_str());
}

void CarPlayConnectivity::failWirelessWifi(const std::string& reason) {
    wireless_wifi_failed_ = true;
    teardownWirelessSession(reason, true);
}

void CarPlayConnectivity::teardownWirelessSession(const std::string& reason, bool is_failure) {
    if (in_teardown_) {
        return;
    }
    in_teardown_ = true;
    if (is_failure) {
        ++failure_teardowns_;
        reportError(reason);
        if (!started_ || stopping_) {
            in_teardown_ = false;
            return;
        }
    } else {
        CARPLAY_LOG_INFO(kTag, "tearing down wireless session: %s", reason.c_str());
    }

    if (server_ != NULL && server_->hasActiveSession()) {
        server_->closeActiveSession();
    }
    if (server_ != NULL) {
        server_->setWifiVideoQos(false);
    }

    wifi_link_log_.turn(static_cast<uint32_t>(reactor_.now() / 1000000LL), false);
    wifi_link_log_.enable("");
    mdns_.stop();
    wifi_creds_adapter_.clearCredentials();
    wifi_ap_.stopSync();
    active_wifi_creds_ = WifiCredentials();
    closeWirelessFirewall("wireless session torn down");

    bt_adapter_.setSession(NULL);
    if (wireless_iap2_session_ != NULL &&
        wireless_iap2_session_->state() != iap2::kSessionIdle) {
        const bool send_rst = bt_transport_ != NULL && bt_transport_->isConnected();
        wireless_iap2_session_->reset(send_rst);
    }
    if (bt_transport_ != NULL && bt_transport_->isConnected() && !keep_bt_link_) {
        bt_transport_->disconnect(reason);
    }

    pending_wifi_config_request_ = false;
    pending_wireless_start_session_ = false;
    wireless_station_seen_ = false;
    active_mode_ = kActiveNone;

    in_teardown_ = false;
    if (!started_ || stopping_) {
        return;
    }
    setState(kConnWaiting, reason.c_str());
    if (started_ && !stopping_) {
        ensureWiredRestartIfEnabled();
    }
}

// ------------------------------------------------------------------------------------------------
// Wired USB flow
// ------------------------------------------------------------------------------------------------

void CarPlayConnectivity::handleUsbBridgeStateChanged(BridgeState state) {
    if (state == kBridgeConfiguring || state == kBridgeIap2Only || state == kBridgeActive) {
        wired_bridge_busy_ = true;
        // Before carplay0 comes up (the bridge creates the TAP while configuring).
        if (wired_firewall_ != NULL && started_ && !stopping_) {
            wired_firewall_->requestOpen("wired USB session starting");
        }
    } else {
        if (state == kBridgeStopped) {
            wired_bridge_busy_ = false;
        }
        // Lingers (close_linger_ms) so a quick retry / re-enumeration does not churn rules.
        if (wired_firewall_ != NULL && started_ && !stopping_) {
            wired_firewall_->requestClose(state == kBridgeStopped ? "wired USB bridge stopped"
                                                                 : "wired USB session ended");
        }
    }
}

void CarPlayConnectivity::handleUsbIap2Ready(const usb::Iap2InterfaceSelection& iap2) {
    if (!started_ || stopping_) {
        return;
    }
    if ((active_mode_ != kActiveNone && active_mode_ != kActiveWired) ||
        (active_mode_ == kActiveNone && state_ != kConnWaiting && state_ != kConnWiredConfiguring)) {
        ++rejected_concurrent_attempts_;
        CARPLAY_LOG_WARN(kTag, "rejecting wired USB device: busy in state %s (%s)",
                         connectivityStateName(state_),
                         activeTransportModeName(active_mode_));
        usb_adapter_.setSession(NULL);
        if (usb_bridge_ != NULL) {
            usb_bridge_->stop();
            wired_transport_ready_ = false;
        }
        return;
    }

    active_mode_ = kActiveWired;
    if (server_ != NULL) {
        server_->setWifiVideoQos(false);
    }
    wired_ncm_ready_ = false;
    pending_wired_start_session_ = false;

    usb_adapter_.setSession(NULL);
    if (wired_iap2_session_ != NULL) {
        if (wired_iap2_session_->state() != iap2::kSessionIdle) {
            wired_iap2_session_->reset(false);
        }
        delete wired_iap2_session_;
        wired_iap2_session_ = NULL;
    }

    // With swapped roles the dongle is the USB host and looks for the interface that carries
    // CarPlay: our NCM control interface.
    const bool swapped = role_swap_host_ != NULL && role_swap_host_->swapped() && usb_bridge_ != NULL;
    uint8_t carplay_iface = iap2.interface_number;
    if (swapped) {
        carplay_iface = role_swap::carPlayInterface(config_.data_dir,
                                                    usb_bridge_->selection().ncm.control_interface);
        CARPLAY_LOG_INFO(kTag, "iAP2 over swapped USB roles: CarPlay interface number %u",
                         static_cast<unsigned>(carplay_iface));
    }
    const iap2::IdentificationConfig ident = makeWiredIdent(carplay_iface);
    iap2::SessionConfig scfg = iap2::SessionConfig::wiredUsb(ident, wired_effective_current_ma_);
    if (swapped) {
        // One SYN, after the dongle's detect: it answers every SYN with a new sequence number.
        scfg.link.send_syn_with_detect = false;
        // The dongle may have to find and join the phone before it goes on.
        scfg.identification_timeout_ms = 120000U;
        scfg.authentication_timeout_ms = 30000U;
    }
    wired_iap2_ready_ms_ = -1;
    wired_iap2_session_ = new iap2::Session(usb_adapter_,
                                            effectiveAuthProvider(),
                                            wired_iap2_listener_,
                                            scfg);
    usb_adapter_.setSession(wired_iap2_session_);
    setState(kConnWiredIap2, "USB iAP2 interface ready");
}

void CarPlayConnectivity::handleUsbNcmReady(const std::string& tap_ifname,
                                            uint32_t tap_ifindex,
                                            const uint8_t tap_mac[6]) {
    if (!started_ || stopping_ || active_mode_ != kActiveWired) {
        return;
    }
    wired_ncm_ready_ = true;
    wired_tap_ifname_ = tap_ifname;
    wired_tap_ifindex_ = tap_ifindex;
    if (tap_mac != NULL) {
        memcpy(wired_tap_mac_, tap_mac, 6U);
    }
    CARPLAY_LOG_INFO(kTag, "wired NCM/TAP ready on %s (ifindex=%u)",
                     wired_tap_ifname_.c_str(),
                     static_cast<unsigned>(wired_tap_ifindex_));

    if (pending_wired_start_session_ &&
        wired_iap2_session_ != NULL &&
        wired_iap2_session_->isReady()) {
        pending_wired_start_session_ = false;
        iap2::StartSessionConfig scfg;
        if (populateWiredStartSession(scfg)) {
            if (wired_iap2_session_->sendStartCarPlaySession(scfg)) {
                wired_start_sent_ms_ = reactor_.now() / 1000000LL;
                if (state_ != kConnActiveSession) {
                    setState(kConnWiredWaitingAirPlay, "NCM ready & wired 0x4301 sent");
                }
            }
        }
    }
}

void CarPlayConnectivity::handleUsbDeviceRemoved() {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    handleUsbTrustPromptChanged(false);
    const bool was_busy = wired_bridge_busy_;
    wired_bridge_busy_ = false;
    wired_ncm_ready_ = false;
    pending_wired_start_session_ = false;
    if (active_mode_ == kActiveWired) {
        teardownWiredSession("USB device removed", false, false);
    } else if (was_busy) {
        teardownWiredSession("USB bridge disconnected before session ready", true, true);
    }
}

void CarPlayConnectivity::handleUsbBridgeError(const std::string& reason) {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    if (reason.find("Lockdown crypto unavailable") != std::string::npos) {
        wired_gave_up_ = true;
        wired_permanent_giveup_ = true;
        teardownWiredSession("USB bridge error: " + reason, true, false);
        return;
    }
    teardownWiredSession("USB bridge error: " + reason, true, true);
}

void CarPlayConnectivity::handleUsbTrustPromptChanged(bool required) {
    if (wired_trust_prompt_active_ == required) {
        return;
    }
    wired_trust_prompt_active_ = required;
    if (required) {
        CARPLAY_LOG_INFO(kTag, "wired USB pairing waiting for 'Trust This Computer' on iPhone");
    } else {
        state_entered_ms_ = reactor_.now() / 1000000LL;
        CARPLAY_LOG_INFO(kTag, "wired USB Trust prompt cleared");
    }
    if (listener_ != NULL) {
        listener_->onWiredTrustPromptChanged(required);
    }
}

void CarPlayConnectivity::handleWiredIap2Ready() {
    wired_iap2_ready_ms_ = reactor_.now() / 1000000LL;
    CARPLAY_LOG_INFO(kTag,
                     "wired iAP2 identified & authenticated (PowerSourceUpdate %u mA); "
                     "awaiting 0x4300",
                     static_cast<unsigned>(wired_effective_current_ma_));
}

void CarPlayConnectivity::maybeStepDownWiredCurrent(const std::string& reason) {
    static const int64_t kPowerSagWindowMs = 15000;
    if (wired_iap2_ready_ms_ < 0 || wired_effective_current_ma_ <= 500U) {
        return;
    }
    const bool is_usb_drop = (reason == "USB device removed") || isWiredBusDropReason(reason);
    if (!is_usb_drop) {
        return;
    }
    const int64_t now_ms = reactor_.now() / 1000000LL;
    const int64_t elapsed_ms = now_ms - wired_iap2_ready_ms_;
    if (elapsed_ms < 0 || elapsed_ms > kPowerSagWindowMs) {
        return;
    }
    const uint16_t prev = wired_effective_current_ma_;
    wired_effective_current_ma_ = (prev > 1000U) ? 1000U : 500U;
    if (state_ == kConnActiveSession && wired_session_started_ms_ >= 0) {
        const int64_t active_ms = now_ms - wired_session_started_ms_;
        CARPLAY_LOG_WARN(kTag,
                         "wired USB dropped %lld ms after PowerSourceUpdate(%u mA) "
                         "(%lld ms into active AirPlay session); stepping down to %u mA "
                         "for subsequent wired attempts",
                         static_cast<long long>(elapsed_ms),
                         static_cast<unsigned>(prev),
                         static_cast<long long>(active_ms),
                         static_cast<unsigned>(wired_effective_current_ma_));
    } else {
        CARPLAY_LOG_WARN(kTag,
                         "wired USB dropped %lld ms after PowerSourceUpdate(%u mA) before AirPlay "
                         "started; stepping down to %u mA for subsequent wired attempts",
                         static_cast<long long>(elapsed_ms),
                         static_cast<unsigned>(prev),
                         static_cast<unsigned>(wired_effective_current_ma_));
    }
}

void CarPlayConnectivity::handleWiredIap2Failure(const std::string& reason) {
    if (!started_ || stopping_ || in_teardown_) {
        return;
    }
    if (active_mode_ == kActiveWired) {
        teardownWiredSession("wired iAP2 failure: " + reason, true, true);
    }
}

bool CarPlayConnectivity::populateWiredStartSession(iap2::StartSessionConfig& out) const {
    if (server_ == NULL || !wired_ncm_ready_) {
        return false;
    }
    std::string ipv6_str;
    Address tap_ll;
    if (tap_port_ != NULL && tap_port_->queryIpv6LinkLocal(tap_ll) && tap_ll.valid()) {
        ipv6_str = stripIpv6Scope(tap_ll);
    } else if (!config_.wired_ipv6_override.empty()) {
        Address parsed;
        if (Address::parse(config_.wired_ipv6_override, parsed) &&
            parsed.family() == Address::kIPv6) {
            ipv6_str = stripIpv6Scope(parsed);
        } else {
            ipv6_str = config_.wired_ipv6_override;
        }
    } else {
        ipv6_str = stripIpv6Scope(computeEui64LinkLocal(wired_tap_mac_));
    }
    if (ipv6_str.empty()) {
        return false;
    }

    if (wired_firewall_ != NULL && wired_firewall_->state() != kFirewallOpen) {
        CARPLAY_LOG_WARN(kTag,
                         "sending wired 0x4301 while the %s ACCEPT hole is %s%s; the iPhone's "
                         "first packets may be dropped by the head unit's ip6tables policy",
                         wired_firewall_->ip6tablesPath().empty() ? "iptables" : "ip6tables",
                         firewallStateName(wired_firewall_->state()),
                         wired_firewall_->busy() ? " (commands still running)" : "");
    }
    out = iap2::StartSessionConfig();
    out.wired_ipv6_addresses.push_back(ipv6_str);
    out.has_airplay_port = true;
    out.airplay_port = server_->controlPort();
    // Visit 9: deviceIdentifier = the host MAC on the CDC-NCM link (the iMACAddress the TAP now
    // uses), as DiPlay sends `ncm.hostMac` (CarPlayController.kt). Visit 8 sent the AirPlay
    // placeholder 02:00:00:00:00:02, which matches no interface of the iPhone.
    const bool mac_known = (wired_tap_mac_[0] | wired_tap_mac_[1] | wired_tap_mac_[2] |
                            wired_tap_mac_[3] | wired_tap_mac_[4] | wired_tap_mac_[5]) != 0U;
    if (config_.wired_device_identifier_from_mac && mac_known) {
        out.device_identifier = formatMacAddress(wired_tap_mac_);
    } else {
        out.device_identifier = !airplay_cfg_.device_id.empty()
            ? airplay_cfg_.device_id
            : formatMacAddress(wired_tap_mac_);
    }
    if (identity_ != NULL) {
        out.public_key = lowercaseHex(identity_->keys.public_key, sizeof(identity_->keys.public_key));
    }
    out.source_version = airplay_cfg_.source_version;
    return true;
}

bool CarPlayConnectivity::handleWiredStartSessionRequested(
    const iap2::CarPlayAvailability& avail,
    iap2::StartSessionConfig& out) {
    if (!started_ || stopping_ || active_mode_ != kActiveWired) {
        return false;
    }
    if (avail.wired.present && avail.wired.has_available && !avail.wired.available) {
        CARPLAY_LOG_WARN(kTag, "phone reported wired CarPlay unavailable in 0x4300");
        return false;
    }
    if (!wired_ncm_ready_) {
        pending_wired_start_session_ = true;
        return false;
    }
    if (!populateWiredStartSession(out)) {
        return false;
    }
    wired_start_sent_ms_ = reactor_.now() / 1000000LL;
    if (state_ != kConnActiveSession) {
        setState(kConnWiredWaitingAirPlay, "wired 0x4301 CarPlayStartSession sent");
    }
    return true;
}

void CarPlayConnectivity::handleUsbNcmLinkOpened() {
    if (!started_ || stopping_ || active_mode_ != kActiveWired || wired_link_opened_ms_ >= 0) {
        return;
    }
    wired_link_opened_ms_ = reactor_.now() / 1000000LL;
    if (wired_start_sent_ms_ >= 0) {
        CARPLAY_LOG_INFO(kTag, "wired NCM data path opened %lld ms after 0x4301",
                         static_cast<long long>(wired_link_opened_ms_ - wired_start_sent_ms_));
    } else {
        CARPLAY_LOG_INFO(kTag, "wired NCM data path opened before 0x4301");
    }
}

// DiPlay WiredStartAgain.kt: an iPhone that still holds an earlier CarPlay session keeps the NCM
// link NAKed for 15-26 s after `carplay-start-session` and does not retry its AirPlay connection
// once the link opens; a second request makes it connect at once. A link that was already open
// when the request went out let the iPhone's own attempt through, so no repeat in that case.
void CarPlayConnectivity::maybeRepeatWiredStartSession(int64_t now_ms) {
    static const int64_t kQuietMs = 2000;
    if (wired_start_repeated_ || state_ != kConnWiredWaitingAirPlay ||
        active_mode_ != kActiveWired || wired_start_sent_ms_ < 0 || wired_link_opened_ms_ < 0 ||
        wired_link_opened_ms_ < wired_start_sent_ms_ || now_ms - wired_link_opened_ms_ < kQuietMs ||
        wired_iap2_session_ == NULL || !wired_iap2_session_->isReady()) {
        return;
    }
    wired_start_repeated_ = true;
    iap2::StartSessionConfig scfg;
    if (!populateWiredStartSession(scfg)) {
        return;
    }
    const bool sent = wired_iap2_session_->sendStartCarPlaySession(scfg);
    CARPLAY_LOG_INFO(kTag,
                     "wired: no AirPlay connection %lld ms after the NCM link opened; repeated "
                     "0x4301 CarPlayStartSession (%s)",
                     static_cast<long long>(now_ms - wired_link_opened_ms_),
                     sent ? "sent" : "send failed");
}

void CarPlayConnectivity::teardownWiredSession(const std::string& reason,
                                               bool is_failure,
                                               bool schedule_restart) {
    if (in_teardown_) {
        return;
    }
    in_teardown_ = true;
    const bool preserve_other_mode = (active_mode_ != kActiveNone && active_mode_ != kActiveWired);
    if (is_failure) {
        ++failure_teardowns_;
        reportError(reason);
        if (!started_ || stopping_) {
            in_teardown_ = false;
            return;
        }
    } else {
        CARPLAY_LOG_INFO(kTag, "tearing down wired session: %s", reason.c_str());
    }

    if (!preserve_other_mode) {
        maybeStepDownWiredCurrent(reason);
        if (server_ != NULL && server_->hasActiveSession()) {
            server_->closeActiveSession();
        }
        if (server_ != NULL) {
            server_->setWifiVideoQos(false);
        }

        if (wired_iap2_session_ != NULL &&
            wired_iap2_session_->state() != iap2::kSessionIdle) {
            wired_iap2_session_->reset(false);
        }
    }

    if (usb_bridge_ != NULL && usb_bridge_->state() != kBridgeStopped) {
        if (schedule_restart || is_failure) {
            // Stop the bridge to synchronously close TAP and release all USB interfaces.
            usb_bridge_->stop();
            wired_transport_ready_ = false;
            if (started_ && !stopping_ &&
                !wired_gave_up_ &&
                config_.enable_wired && config_.wired_failure_retry_ms > 0 &&
                wired_retry_timer_ == Reactor::kNoTimer) {
                int64_t delay_ms = 0;
                const bool bus_drop = isWiredBusDropReason(reason);
                if (bus_drop && wired_bus_backoff_.onFailure(delay_ms)) {
                    // alpha.11: cable / port / phone drop-off. Not a protocol failure, so it
                    // does not use up the wired give-up budget; short capped wait plus the
                    // fast re-attach watch.
                    wired_session_started_ms_ = -1;
                    CARPLAY_LOG_WARN(kTag,
                                     "wired USB link drop-off #%u (bus-level, not counted toward "
                                     "the %u-attempt give-up; %u/%u used): retry in %lld ms or as "
                                     "soon as the iPhone re-enumerates",
                                     wired_bus_backoff_.attempts(),
                                     wired_backoff_.config().max_attempts,
                                     wired_backoff_.attempts(),
                                     wired_backoff_.config().max_attempts,
                                     static_cast<long long>(delay_ms));
                    wired_retry_timer_ = reactor_.startTimer(delay_ms, 0, &timer_handler_);
                    startReattachWatch();
                } else if (!bus_drop && wired_backoff_.onFailure(delay_ms)) {
                    CARPLAY_LOG_WARN(kTag,
                                     "wired USB retry %u/%u scheduled in %lld ms",
                                     wired_backoff_.attempts(),
                                     wired_backoff_.config().max_attempts,
                                     static_cast<long long>(delay_ms));
                    wired_retry_timer_ = reactor_.startTimer(delay_ms, 0, &timer_handler_);
                    startReattachWatch();
                } else if (!bus_drop && wired_backoff_.exhausted()) {
                    wired_gave_up_ = true;
                    char msg_buf[160];
                    snprintf(msg_buf, sizeof(msg_buf),
                             "wired USB bridge gave up after %u failed attempts (%s)",
                             wired_backoff_.attempts(), reason.c_str());
                    reportError(msg_buf);
                }
            }
        }
    }
    if (wired_gave_up_ && wired_firewall_ != NULL && started_ && !stopping_) {
        wired_firewall_->requestClose("wired USB gave up", 0);
    }
    if (wired_gave_up_) {
        // Path A: the wired side will not retry on the current USB instance, so BMW MediaPlayer
        // gets the iPhone back. Keep a low-rate sysfs presence watch (unless permanently
        // disabled by missing host crypto) so unplug/replug or unlocking recovers automatically.
        usb_own_.release("wired USB gave up", true);
        if (started_ && !stopping_ && config_.enable_wired && !wired_permanent_giveup_) {
            startReattachWatch();
        }
    }

    wired_ncm_ready_ = false;
    pending_wired_start_session_ = false;
    wired_start_sent_ms_ = -1;
    wired_link_opened_ms_ = -1;
    wired_iap2_ready_ms_ = -1;
    wired_start_repeated_ = false;
    wired_bridge_busy_ = false;
    handleUsbTrustPromptChanged(false);
    if (!preserve_other_mode) {
        active_mode_ = kActiveNone;
    }

    in_teardown_ = false;
    if (!started_ || stopping_) {
        return;
    }
    if (!preserve_other_mode) {
        setState(kConnWaiting, reason.c_str());
    }
}

// ------------------------------------------------------------------------------------------------
// Common iAP2 / Timer handlers
// ------------------------------------------------------------------------------------------------

void CarPlayConnectivity::handleIap2StateChanged(bool wireless,
                                                 iap2::SessionState old_state,
                                                 iap2::SessionState new_state) {
    CARPLAY_LOG_DEBUG(kTag, "%s iAP2 state %s -> %s",
                      wireless ? "wireless" : "wired",
                      iap2SessionStateName(old_state),
                      iap2SessionStateName(new_state));
}

void CarPlayConnectivity::handleIap2UnhandledMessage(const iap2::Frame& frame) {
    if (listener_ != NULL) {
        listener_->onIap2Frame(frame);
    }
}

void CarPlayConnectivity::handleTimer(uint32_t timer_id) {
    if (!started_ || stopping_) {
        return;
    }
    if (timer_id == wired_retry_timer_) {
        wired_retry_timer_ = Reactor::kNoTimer;
        stopReattachWatch();
        if (active_mode_ == kActiveNone) {
            ensureWiredRestartIfEnabled();
        }
        return;
    }
    if (timer_id == wired_reattach_timer_) {
        onReattachPoll();
        return;
    }
    if (timer_id != iap2_tick_timer_) {
        return;
    }

    const int64_t now_ms = reactor_.now() / 1000000LL;
    if (state_ == kConnActiveSession && active_mode_ == kActiveWireless) {
        wifi_link_log_.turn(static_cast<uint32_t>(now_ms), true);
    }
    if (wireless_iap2_session_ != NULL &&
        wireless_iap2_session_->state() != iap2::kSessionIdle &&
        wireless_iap2_session_->state() != iap2::kSessionFailed) {
        wireless_iap2_session_->tick(now_ms);
        if (!started_ || stopping_) {
            return;
        }
    }
    if (wired_iap2_session_ != NULL &&
        wired_iap2_session_->state() != iap2::kSessionIdle &&
        wired_iap2_session_->state() != iap2::kSessionFailed) {
        wired_iap2_session_->tick(now_ms);
        if (!started_ || stopping_) {
            return;
        }
    }

    // The car's Bluetooth can be silent for some seconds while the head unit starts. Each try can hold us for some
    // seconds too, so never during a session.
    if (config_.enable_wireless && !wireless_transport_ready_ && state_ == kConnWaiting &&
        active_mode_ == kActiveNone && wireless_start_retries_ < kWirelessStartRetries &&
        now_ms - wireless_start_failed_ms_ >= kWirelessStartRetryMs) {
        ++wireless_start_retries_;
        CARPLAY_LOG_INFO(kTag, "wireless: trying the car's Bluetooth again (%u of %u)", wireless_start_retries_,
                         kWirelessStartRetries);
        startWirelessSubsystem();
    }

    if (config_.handoff_timeout_ms > 0 &&
        !wired_trust_prompt_active_ &&
        (state_ == kConnWirelessApStarting ||
         state_ == kConnWirelessWaitingAirPlay ||
         state_ == kConnWiredConfiguring ||
         state_ == kConnWiredWaitingAirPlay)) {
        maybeRepeatWiredStartSession(now_ms);
        if (!started_ || stopping_) {
            return;
        }
        // A wireless dongle first has to find and join the phone; leaving device mode early would
        // only make it start over.
        static const int64_t kSwappedHandoffMs = 120000;
        const bool swapped = active_mode_ == kActiveWired && role_swap_host_ != NULL &&
                             role_swap_host_->swapped();
        const int64_t limit_ms = swapped && config_.handoff_timeout_ms < kSwappedHandoffMs
                                     ? kSwappedHandoffMs
                                     : config_.handoff_timeout_ms;
        if (now_ms - state_entered_ms_ >= limit_ms) {
            if (active_mode_ == kActiveWireless) {
                failWirelessWifi("wireless handoff timeout");
            } else if (active_mode_ == kActiveWired) {
                teardownWiredSession("wired handoff timeout", true, true);
            }
        }
    }
}

bool CarPlayConnectivity::appsProbeThunk(void* user, AppsSlot& out) {
    CarPlayConnectivity* self = static_cast<CarPlayConnectivity*>(user);
    if (self == NULL || self->bt_transport_ == NULL) {
        return false;
    }
    if (!self->alps_snapshot_safe_ && self->bt_transport_override_ == NULL) {
        return false;
    }
    return self->bt_transport_->readBmwAppsSlot(out);
}

}  // namespace platform
}  // namespace carplay
