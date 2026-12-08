#ifndef CARPLAY_PLATFORM_WIRED_USBMUX_SESSION_HPP
#define CARPLAY_PLATFORM_WIRED_USBMUX_SESSION_HPP

// Non-blocking USBMUX v2 + Apple Lockdown + com.apple.carkit.service session driver.
//
// Runs on the single-threaded Reactor and feeds raw USBMUX bulk frames into/out of
// UsbCarPlayBridge so wired CarPlay over USBMUX emits onCarkitReady()/onCarkitData()
// compatible with iAP2 link transport.
//
// Protocol reference (GPL-3.0):
//   DiPlay-main/shared/src/main/java/com/shilapi/xcertplay/transport/
//     {Iap2UsbMuxHost,LockdownPlistChannel,LockdownPairingClient,LockdownCarKitClient}.kt

#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <string>
#include <vector>

#include "carplay/lockdown_crypto.hpp"
#include "carplay/lockdown_plist.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/lockdown_openssl.hpp"
#include "carplay/platform/lockdown_storage.hpp"
#include "carplay/platform/os_random.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/usbmux.hpp"

namespace carplay {
namespace platform {

struct WiredUsbmuxConfig {
    std::string data_dir;
    std::string label;
    std::string service_name;
    int64_t mux_handshake_timeout_ms;
    int64_t step_timeout_ms;
    int64_t trust_retry_interval_ms;
    int64_t trust_prompt_timeout_ms;

    WiredUsbmuxConfig()
        : label("EntryNav2CarPlay"),
          service_name("com.apple.carkit.service"),
          mux_handshake_timeout_ms(5000),
          step_timeout_ms(5000),
          trust_retry_interval_ms(1000),
          trust_prompt_timeout_ms(60000) {}
};

class WiredUsbmuxListener {
public:
    virtual ~WiredUsbmuxListener() {}

    /// Raw USBMUX wire bytes to transmit on the USB USBMUX Bulk OUT endpoint.
    virtual bool onUsbmuxTxBytes(const uint8_t* data, size_t len) = 0;

    /// True while waiting for the iPhone user to tap "Trust This Computer".
    virtual void onTrustPromptChanged(bool /*required*/) {}

    /// Fired once com.apple.carkit.service is open (and TLS-established if required).
    virtual void onCarkitReady() {}

    /// Cleartext iAP2 bytes received from com.apple.carkit.service.
    virtual void onCarkitData(const uint8_t* data, size_t len) = 0;

    /// Unrecoverable protocol, TLS, timeout, or peer-close error.
    virtual void onWiredUsbmuxFailed(const std::string& reason) = 0;
};

class WiredUsbmuxSession : public usbmux::UsbmuxOutputSink,
                           public usbmux::UsbmuxHostListener {
public:
    typedef lockdown::LockdownTlsSession* (*TlsSessionFactoryFn)(void* ctx);

    enum State {
        kIdle = 0,
        kMuxHandshake = 1,
        kConnectingLockdown = 2,
        kLockdownQueryType = 3,
        kLockdownGetUdid = 4,
        kLockdownSetUntrustedBuid = 5,
        kLockdownGetDevicePubKey = 6,
        kLockdownGetWifiAddress = 7,
        kLockdownPair = 8,
        kWaitTrustRetry = 9,
        kLockdownStartSession = 10,
        kLockdownTlsHandshake = 11,
        kLockdownStartService = 12,
        kConnectingCarkit = 13,
        kCarkitTlsHandshake = 14,
        kReady = 15,
        kFailed = 16
    };

    WiredUsbmuxSession();
    virtual ~WiredUsbmuxSession();

    /// Pre-loads or asynchronously pre-generates reusable Lockdown Root/Host RSA-2048 keys
    /// at bridge startup so first-time iPhone pairing does not stall the reactor for seconds.
    void prewarm(const std::string& data_dir);

    bool start(Reactor& reactor,
               const WiredUsbmuxConfig& config,
               WiredUsbmuxListener* listener);
    void stop();

    /// Bytes from a *completed* USBMUX Bulk IN URB (status 0). Only these can make the session
    /// "ready": the VERSION reply must arrive here before lockdownd is contacted.
    void feedUsbRx(const uint8_t* data, size_t len);
    /// Called by the bridge when a USBMUX Bulk OUT URB completed successfully (byte accounting).
    void noteUsbTxCompleted(size_t len);
    bool writeCarkit(const uint8_t* data, size_t len);

    uint64_t usbRxBytes() const { return usb_rx_bytes_; }
    uint64_t usbTxQueuedBytes() const { return usb_tx_queued_bytes_; }
    uint64_t usbTxCompletedBytes() const { return usb_tx_completed_bytes_; }

    State state() const { return state_; }
    bool isReady() const { return state_ == kReady; }
    bool trustPromptActive() const { return trust_prompt_active_; }
    const std::string& deviceId() const { return device_id_; }
    const std::string& lastError() const { return last_error_; }

    /// Test hooks (all optional; must be called before start()).
    void setCryptoProviderForTest(lockdown::LockdownCryptoProvider* provider);
    void setTlsSessionFactoryForTest(TlsSessionFactoryFn fn, void* ctx);
    void setRandomSourceForTest(pairing::RandomSource* rng);

    // UsbmuxOutputSink
    virtual bool sendUsbmuxBytes(const uint8_t* data, size_t len);

    // UsbmuxHostListener
    virtual void onUsbmuxReady();
    virtual void onUsbmuxDiagnostic(const std::string& text);
    virtual void onUsbmuxTcpConnected(uint16_t local_port, uint16_t remote_port);
    virtual void onUsbmuxTcpData(uint16_t local_port, const uint8_t* data, size_t len);
    virtual void onUsbmuxTcpClosed(uint16_t local_port, bool by_reset);
    virtual void onUsbmuxError(const std::string& reason);

private:
    WiredUsbmuxSession(const WiredUsbmuxSession&) = delete;
    WiredUsbmuxSession& operator=(const WiredUsbmuxSession&) = delete;

    class TimerBridge : public TimerHandler {
    public:
        explicit TimerBridge(WiredUsbmuxSession* owner) : owner_(owner) {}
        virtual void onTimer(uint32_t timer_id) { owner_->handleTimer(timer_id); }

    private:
        WiredUsbmuxSession* owner_;
    };

    void handleTimer(uint32_t timer_id);
    void cancelAllTimers();
    void armStepTimer(int64_t timeout_ms);
    void clearTrustPromptIfActive();
    void failSession(const std::string& reason);

    bool sendLockdownDict(const lockdown::PlistValue& dict);
    void sendQueryType();
    void sendGetUdid();
    void sendSetUntrustedBuid();
    void sendGetDevicePublicKey();
    void sendGetWifiAddress();
    void sendPair();
    void sendStartSession();
    void sendStartService();

    void handleLockdownPlaintext(const uint8_t* data, size_t len);
    void handleLockdownMessage(const lockdown::PlistValue& msg);
    void beginLockdownTlsOrStartService();
    bool pumpTlsHandshake(lockdown::LockdownTlsSession* tls,
                          uint16_t local_port,
                          bool& established_out,
                          std::string& error_out);
    bool sendTlsPlaintext(lockdown::LockdownTlsSession* tls,
                          uint16_t local_port,
                          const uint8_t* data,
                          size_t len,
                          std::string& error_out);
    lockdown::LockdownTlsSession* createTlsSession();
    lockdown::LockdownCryptoProvider& cryptoProvider();
    pairing::RandomSource& randomSource();

    static const char* stateName(State st);

    Reactor* reactor_;
    WiredUsbmuxConfig config_;
    WiredUsbmuxListener* listener_;
    State state_;
    uint64_t session_gen_;

    usbmux::UsbmuxHost mux_;
    lockdown::LockdownFrameFramer lockdown_framer_;
    LockdownPairingStore store_;
    OsRandomSource default_rng_;
    OpenSslLockdownCryptoProvider default_crypto_;
    pairing::RandomSource* rng_override_;
    lockdown::LockdownCryptoProvider* crypto_override_;
    TlsSessionFactoryFn tls_factory_;
    void* tls_factory_ctx_;

    uint16_t lockdown_port_;
    uint16_t carkit_port_;
    bool lockdown_tls_enabled_;
    bool carkit_tls_enabled_;
    std::unique_ptr<lockdown::LockdownTlsSession> lockdown_tls_;
    std::unique_ptr<lockdown::LockdownTlsSession> carkit_tls_;

    std::string fallback_host_id_;
    std::string fallback_system_buid_;
    std::string device_id_;
    std::string wifi_mac_;
    std::string session_id_;
    std::string last_error_;
    std::vector<uint8_t> device_pub_pem_;
    lockdown::LockdownPairRecord active_record_;
    bool have_pending_pair_record_;
    bool repaired_stale_record_;
    bool trust_prompt_active_;

    uint64_t usb_rx_bytes_;
    uint64_t usb_tx_queued_bytes_;
    uint64_t usb_tx_completed_bytes_;
    uint32_t usb_rx_chunks_;

    TimerBridge timer_bridge_;
    uint32_t step_timer_id_;
    uint32_t trust_retry_timer_id_;
    uint32_t trust_deadline_timer_id_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_WIRED_USBMUX_SESSION_HPP
