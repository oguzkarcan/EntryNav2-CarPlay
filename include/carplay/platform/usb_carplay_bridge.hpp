#ifndef CARPLAY_PLATFORM_USB_CARPLAY_BRIDGE_HPP
#define CARPLAY_PLATFORM_USB_CARPLAY_BRIDGE_HPP

// Reactor-driven glue state machine bridging an Apple USB device (usbfs) to:
//   1. An iAP2 byte stream (Bulk IN callback + writeIap2() Bulk OUT)
//   2. A Linux TAP virtual Ethernet interface via CDC-NCM NTB-16 framing (when NCM is present)
//
// Provenance:
//   * Apple CarPlay mode switch / iOS 17+ configuration fallback / NCM stream resync & pre-ready
//     Bulk OUT NAK handling derived in part from DiPlay-main:
//       shared/src/main/java/com/shilapi/xcertplay/transport/IphoneUsbHost.kt
//       shared/src/main/java/com/shilapi/xcertplay/orchestration/WiredConfigurationAction.kt
//       shared/src/main/java/com/shilapi/xcertplay/transport/NcmUsbBridge.kt
//       shared/src/main/java/com/shilapi/xcertplay/transport/UsbConfigurationSelection.kt
//     GPL-3.0, Copyright (c) DiPlay contributors.
//   * Safe usbfs ownership/EBUSY policy & ignored-device anti-retry logic derived from
//     EntryNav2-Android-Auto 0.12.0 platform/usb_loop.cpp, platform/usb_bridge.cpp,
//     PolyForm Noncommercial License 1.0.0.
//
// Fully testable on the host with fake UsbHostInterface and fake TapPortInterface.

#include <stddef.h>
#include <stdint.h>

#include <deque>
#include <string>
#include <vector>

#include "carplay/cdc_ncm.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/usb_config_hold.hpp"
#include "carplay/platform/usb_own_isolate.hpp"
#include "carplay/platform/tap_iface.hpp"
#include "carplay/platform/usb_host.hpp"
#include "carplay/platform/wired_usbmux_session.hpp"
#include "carplay/usb_descriptors.hpp"

namespace carplay {
namespace platform {

enum BridgeState {
    kBridgeStopped = 0,
    kBridgeWaiting = 1,
    kBridgeConfiguring = 2,
    kBridgeIap2Only = 3,
    kBridgeActive = 4
};

struct UsbBridgeStats {
    uint64_t device_arrivals;
    uint64_t device_removals;
    uint64_t ownership_conflicts;
    uint64_t iap2_rx_bytes;
    uint64_t iap2_tx_bytes;
    uint64_t ncm_rx_ntbs;
    uint64_t ncm_rx_frames;
    uint64_t ncm_rx_errors;
    uint64_t ncm_tx_ntbs;
    uint64_t ncm_tx_frames;
    uint64_t ncm_out_not_ready_drops;
    uint64_t tap_rx_frames;
    uint64_t tap_tx_frames;
    uint64_t tap_tx_drops;
    uint64_t usb_tx_drops;
    // Visit 9: per-endpoint URB accounting for the CDC-NCM data path and its notifications.
    uint64_t ncm_in_urbs_submitted;
    uint64_t ncm_in_urbs_ok;
    uint64_t ncm_in_urbs_failed;
    uint64_t ncm_out_urbs_submitted;
    uint64_t ncm_out_urbs_ok;
    uint64_t ncm_out_urbs_failed;
    uint64_t ncm_notify_urbs_submitted;
    uint64_t ncm_notifications;
    uint64_t ncm_pre_ready_drops;   // TAP frames dropped while the iPhone NAKs NCM Bulk OUT
    uint64_t ncm_out_discarded;     // stale NCM OUT URBs cancelled while NAKed

    UsbBridgeStats()
        : device_arrivals(0),
          device_removals(0),
          ownership_conflicts(0),
          iap2_rx_bytes(0),
          iap2_tx_bytes(0),
          ncm_rx_ntbs(0),
          ncm_rx_frames(0),
          ncm_rx_errors(0),
          ncm_tx_ntbs(0),
          ncm_tx_frames(0),
          ncm_out_not_ready_drops(0),
          tap_rx_frames(0),
          tap_tx_frames(0),
          tap_tx_drops(0),
          usb_tx_drops(0),
          ncm_in_urbs_submitted(0),
          ncm_in_urbs_ok(0),
          ncm_in_urbs_failed(0),
          ncm_out_urbs_submitted(0),
          ncm_out_urbs_ok(0),
          ncm_out_urbs_failed(0),
          ncm_notify_urbs_submitted(0),
          ncm_notifications(0),
          ncm_pre_ready_drops(0),
          ncm_out_discarded(0) {}
};

struct UsbCarPlayBridgeConfig {
    usb::Iap2SelectionCriteria iap2_criteria;
    bool detach_kernel_driver;
    bool detach_usbfs_driver;  // MUST stay false by default to coexist with MediaPlayer/CARPLAY
    bool auto_request_carplay_switch;
    bool ncm_allow_control_fallback;  // Fallback to USBMUX+NCM without Apple Ethernet if 0x52 rejected
    AppleCarPlaySwitchRequest switch_request;

    size_t iap2_in_urb_count;
    size_t iap2_in_urb_bytes;
    size_t iap2_max_out_urbs_inflight;
    size_t iap2_max_tx_queue_chunks;

    size_t ncm_in_urb_count;
    uint32_t ncm_max_ntb_in_bytes;
    uint32_t ncm_max_ntb_out_bytes;
    uint16_t ncm_usb_packet_size;  // 0 = auto from CDC-NCM bulk IN wMaxPacketSize (fallback 512)
    size_t ncm_max_out_urbs_inflight;
    size_t ncm_max_tx_queue_frames;
    bool ncm_set_ethernet_packet_filter;
    bool ncm_strict_in_alignment;
    // Visit 9 (conf `wired_ncm_class_requests`, default 1): issue the CDC-NCM parameter requests
    // (GET_NTB_PARAMETERS, SET_NTB_FORMAT, SET_NTB_INPUT_SIZE) while the data interface is in
    // alternate setting 0, before selecting alternate setting 1 (NCM 1.0 7.2, Linux cdc_ncm).
    // 0 = DiPlay behaviour: claim + SET_INTERFACE(data, 1) only, NTB defaults assumed.
    bool ncm_class_requests;
    // Visit 9 (conf `wired_ncm_device_mac`, default 1): use the NCM iMACAddress string as the
    // TAP (host) MAC and hence as the wired 0x4301 deviceIdentifier (DiPlay ncm.hostMac).
    bool ncm_use_device_mac;
    // Poll the NCM interrupt IN endpoint and log NETWORK_CONNECTION / CONNECTION_SPEED_CHANGE.
    bool ncm_poll_notifications;
    // While the iPhone NAKs NCM Bulk OUT (before StartCarPlaySession), keep at most one OUT URB
    // in flight and at most this many queued TAP frames (oldest dropped first).
    size_t ncm_pre_ready_max_queue_frames;
    // A NAKed NCM OUT URB older than this is cancelled and its NTB dropped (0 = never), so the
    // first frame through an opened link is current, not a stale DAD/RS from link-up.
    uint32_t ncm_pre_ready_out_timeout_ms;
    // Periodic "NCM link" status line while the data path stays closed (0 = off).
    uint32_t ncm_link_diag_interval_ms;
    size_t max_consecutive_urb_errors;

    UsbCarPlayBridgeConfig()
        : detach_kernel_driver(false),
          detach_usbfs_driver(false),
          auto_request_carplay_switch(false),
          ncm_allow_control_fallback(true),
          iap2_in_urb_count(2U),
          iap2_in_urb_bytes(4096U),
          iap2_max_out_urbs_inflight(2U),
          iap2_max_tx_queue_chunks(128U),
          ncm_in_urb_count(4U),
          ncm_max_ntb_in_bytes(16384U),
          ncm_max_ntb_out_bytes(16384U),
          ncm_usb_packet_size(0U),
          ncm_max_out_urbs_inflight(2U),
          ncm_max_tx_queue_frames(256U),
          ncm_set_ethernet_packet_filter(true),
          ncm_strict_in_alignment(false),
          ncm_class_requests(true),
          ncm_use_device_mac(true),
          ncm_poll_notifications(true),
          ncm_pre_ready_max_queue_frames(32U),
          ncm_pre_ready_out_timeout_ms(1000U),
          ncm_link_diag_interval_ms(5000U),
          max_consecutive_urb_errors(8U),
          enable_usbmux_iap2(true),
          lockdown_label("EntryNav2CarPlay"),
          usbmux_in_urb_count(4U),
          usbmux_in_urb_bytes(16384U),
          usbmux_max_out_urbs_inflight(4U),
          usbmux_max_tx_queue_chunks(128U) {}

    bool enable_usbmux_iap2;
    std::string lockdown_data_dir;
    std::string lockdown_label;
    size_t usbmux_in_urb_count;
    size_t usbmux_in_urb_bytes;
    size_t usbmux_max_out_urbs_inflight;
    size_t usbmux_max_tx_queue_chunks;
    // Visit 6: hold flag that suppresses BMW's 99-ipod.rules revert (see usb_config_hold.hpp).
    // Created right before the configuration switch, removed on device teardown / stop.
    // Empty = disabled (conf `usb_cfg_hold=0`, and the default for host tests).
    std::string usbcfg_hold_path;
};

class UsbCarPlayBridgeListener {
public:
    virtual ~UsbCarPlayBridgeListener() {}

    virtual void onBridgeStateChanged(BridgeState /*state*/) {}
    virtual void onTrustPromptChanged(bool /*required*/) {}
    virtual void onIap2Ready(const usb::Iap2InterfaceSelection& /*iap2*/) {}
    virtual void onIap2Data(const uint8_t* data, size_t len) = 0;
    virtual void onNcmReady(const std::string& /*tap_ifname*/,
                            uint32_t /*tap_ifindex*/,
                            const uint8_t /*tap_mac*/[6]) {}
    /// First successful CDC-NCM Bulk OUT completion or first Bulk IN NTB of this device session:
    /// the iPhone stopped NAKing the NCM data path (DiPlay NcmUsbBridge.linkOpenedAtNanos).
    virtual void onNcmLinkOpened() {}
    virtual void onDeviceRemoved() {}
    virtual void onBridgeError(const std::string& /*reason*/) {}
};

class UsbCarPlayBridge : public UsbHostListener, public TapListener, public TimerHandler {
public:
    /// Caller retains ownership of `usb` and `tap` (must outlive the bridge).
    UsbCarPlayBridge(UsbHostInterface& usb,
                     TapPortInterface& tap,
                     const UsbCarPlayBridgeConfig& config = UsbCarPlayBridgeConfig());
    virtual ~UsbCarPlayBridge();

    bool start(Reactor& reactor, UsbCarPlayBridgeListener* listener);
    void stop();

    BridgeState state() const { return state_; }
    const UsbBridgeStats& stats() const { return stats_; }
    const usb::CarPlayUsbSelection& selection() const { return selection_; }
    const ncm::NtbParameters& ntbParameters() const { return ntb_params_; }
    bool usbConfigHoldHeld() const { return usbcfg_hold_.held(); }
    /// Visit 12 Path A: USB ownership isolation owned by the caller (CarPlayConnectivity), so the
    /// flag survives the bridge stop/start of wired retries. NULL = disabled.
    void setUsbOwnIsolation(UsbOwnIsolation* own) { usb_own_ = own; }
    bool hasDeviceNcmMac() const { return has_device_ncm_mac_; }
    bool ncmLinkOpen() const { return ncm_link_open_; }
    /// Last NETWORK_CONNECTION value: -1 = none received, 0 = disconnected, 1 = connected.
    int ncmNetworkConnection() const { return ncm_network_connection_; }
    void getDeviceNcmMac(uint8_t mac_out[6]) const;

    /// Queues raw iAP2 bytes onto the USB iAP2 Bulk OUT endpoint.
    bool writeIap2(const uint8_t* data, size_t len);

    /// Explicitly issues the Apple vendor control request to switch the device into CarPlay mode.
    bool sendCarPlayModeSwitch(const UsbDeviceInfo& info);

    void setLockdownCryptoForTest(lockdown::LockdownCryptoProvider* provider);
    void setLockdownTlsFactoryForTest(WiredUsbmuxSession::TlsSessionFactoryFn fn, void* ctx);
    void setLockdownRandomForTest(pairing::RandomSource* rng);
    void setUsbmuxTimeoutsForTest(int64_t mux_ms,
                                  int64_t step_ms,
                                  int64_t retry_ms,
                                  int64_t trust_ms);

    // UsbHostListener (Reactor thread)
    virtual void onUsbDeviceArrived(const UsbDeviceInfo& info,
                                    const usb::DeviceDescriptor& dev_desc,
                                    const std::vector<usb::ConfigurationDescriptor>& configs);
    virtual void onUsbDeviceRemoved();
    virtual void onUsbUrbComplete(uint64_t urb_id,
                                  uint8_t endpoint,
                                  bool is_in,
                                  int status,
                                  const uint8_t* data,
                                  size_t len,
                                  void* user_ctx);

    // TapListener (Reactor thread)
    virtual void onTapFrame(const uint8_t* frame, size_t len);
    virtual void onTapError();

    // TimerHandler (Reactor thread): NCM link diagnostics / NAKed OUT URB expiry.
    virtual void onTimer(uint32_t timer_id);

private:
    UsbCarPlayBridge(const UsbCarPlayBridge&) = delete;
    UsbCarPlayBridge& operator=(const UsbCarPlayBridge&) = delete;

    bool claimBridgeInterface(uint8_t interface_number, const char* role);
    bool setupNcm();
    bool submitIap2InUrbs();
    bool submitUsbmuxInUrbs();
    bool submitNcmInUrbs();
    bool submitOneIap2In();
    bool submitOneUsbmuxIn();
    bool submitOneNcmIn();
    bool submitNcmNotifyUrb();
    bool ncmDataPathLive() const;
    void handleNcmNotification(const uint8_t* data, size_t len);
    void noteNcmLinkOpened(const char* how);
    void startNcmDiagTimer();
    void stopNcmDiagTimer();
    void logNcmLinkStatus(const char* why);
    void pumpUsbmuxOut();
    bool handleUsbmuxTxBytes(const uint8_t* data, size_t len);
    void handleUsbmuxTrustPromptChanged(bool required);
    void handleUsbmuxCarkitReady();
    void handleUsbmuxCarkitData(const uint8_t* data, size_t len);
    void handleUsbmuxFailed(const std::string& reason);
    void pumpIap2Out();
    void pumpNcmOut();
    void teardownDevice(bool notify_listener, bool close_usb);
    void setState(BridgeState s);
    void reportError(const std::string& msg);

    UsbHostInterface* usb_;
    TapPortInterface* tap_;
    UsbCarPlayBridgeConfig config_;

    Reactor* reactor_;
    UsbCarPlayBridgeListener* listener_;
    BridgeState state_;
    UsbBridgeStats stats_;

    uint64_t session_gen_;
    bool switch_sent_for_device_;
    bool awaiting_reenum_from_switch_;
    usb::CarPlayUsbSelection selection_;
    ncm::NtbParameters ntb_params_;
    ncm::Ntb16StreamDecoder ncm_rx_decoder_;
    uint32_t effective_ntb_in_bytes_;
    uint32_t effective_ntb_out_bytes_;
    bool has_device_ncm_mac_;
    uint8_t device_ncm_mac_[6];

    size_t iap2_out_inflight_;
    std::deque<std::vector<uint8_t> > iap2_tx_queue_;

    size_t ncm_out_inflight_;
    bool ncm_out_ready_;
    bool ncm_out_not_ready_logged_;
    uint16_t ncm_tx_seq_;
    std::deque<std::vector<uint8_t> > ncm_tx_frames_;
    struct NcmOutUrb {
        uint64_t id;
        int64_t submitted_ms;
    };
    std::deque<NcmOutUrb> ncm_out_urbs_;  // in submission order
    bool ncm_in_submitted_;
    bool ncm_notify_inflight_;
    bool ncm_link_open_;
    int ncm_network_connection_;
    int64_t ncm_setup_done_ms_;
    uint32_t ncm_diag_timer_;
    uint32_t ncm_diag_ticks_;

    class UsbmuxListenerBridge : public WiredUsbmuxListener {
    public:
        explicit UsbmuxListenerBridge(UsbCarPlayBridge* owner) : owner_(owner) {}
        virtual bool onUsbmuxTxBytes(const uint8_t* data, size_t len) {
            return owner_->handleUsbmuxTxBytes(data, len);
        }
        virtual void onTrustPromptChanged(bool required) {
            owner_->handleUsbmuxTrustPromptChanged(required);
        }
        virtual void onCarkitReady() {
            owner_->handleUsbmuxCarkitReady();
        }
        virtual void onCarkitData(const uint8_t* data, size_t len) {
            owner_->handleUsbmuxCarkitData(data, len);
        }
        virtual void onWiredUsbmuxFailed(const std::string& reason) {
            owner_->handleUsbmuxFailed(reason);
        }

    private:
        UsbCarPlayBridge* owner_;
    };

    WiredUsbmuxSession usbmux_session_;
    UsbmuxListenerBridge usbmux_listener_bridge_;
    bool usbmux_session_active_;
    bool usbmux_carkit_ready_;
    bool pending_ncm_ready_;
    size_t usbmux_out_inflight_;
    std::deque<size_t> usbmux_out_inflight_sizes_;  // byte size of each in-flight USBMUX OUT URB
    std::deque<std::vector<uint8_t> > usbmux_tx_queue_;
    bool has_usbmux_timeouts_override_;
    int64_t usbmux_mux_timeout_ms_;
    int64_t usbmux_step_timeout_ms_;
    int64_t usbmux_trust_retry_ms_;
    int64_t usbmux_trust_timeout_ms_;

    size_t consecutive_urb_errors_;
    UsbConfigHold usbcfg_hold_;
    UsbOwnIsolation* usb_own_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_USB_CARPLAY_BRIDGE_HPP
