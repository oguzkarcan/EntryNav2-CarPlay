#include "carplay/platform/wired_usbmux_session.hpp"

#include <cstdio>
#include <ctime>

#include "carplay/platform/log.hpp"

namespace carplay {
namespace platform {

namespace {

const char kTag[] = "wired-mux";
const char kFallbackDeviceId[] = "usb-default";
const char kFallbackWifiMac[] = "00:00:00:00:00:00";

bool isStaleRecordError(const std::string& err) {
    return err == "InvalidPairRecord" ||
           err == "InvalidHostID" ||
           err == "MissingPairRecord";
}

bool extractLockdownError(const lockdown::PlistValue& dict, std::string& err_out) {
    err_out.clear();
    const lockdown::PlistValue* err_val = dict.find("Error");
    if (err_val == NULL) {
        return false;
    }
    if (err_val->isString()) {
        err_out = err_val->asString();
        return !err_out.empty();
    }
    if (err_val->isInt()) {
        if (dict.getString("ErrorString", err_out) && !err_out.empty()) {
            return true;
        }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(err_val->asInt()));
        err_out = buf;
        return true;
    }
    err_out = "unknown Lockdown error";
    return true;
}

bool extractBlobOrStringBytes(const lockdown::PlistValue& dict,
                              const char* key,
                              std::vector<uint8_t>& out) {
    out.clear();
    const lockdown::PlistValue* val = dict.find(key);
    if (val == NULL) {
        return false;
    }
    if (val->isData()) {
        out = val->asData();
        return !out.empty();
    }
    if (val->isString()) {
        const std::string& s = val->asString();
        out.assign(s.begin(), s.end());
        return !out.empty();
    }
    return false;
}

}  // namespace

WiredUsbmuxSession::WiredUsbmuxSession()
    : reactor_(NULL),
      listener_(NULL),
      state_(kIdle),
      session_gen_(0U),
      rng_override_(NULL),
      crypto_override_(NULL),
      tls_factory_(NULL),
      tls_factory_ctx_(NULL),
      lockdown_port_(0U),
      carkit_port_(0U),
      lockdown_tls_enabled_(false),
      carkit_tls_enabled_(false),
      have_pending_pair_record_(false),
      repaired_stale_record_(false),
      trust_prompt_active_(false),
      usb_rx_bytes_(0U),
      usb_tx_queued_bytes_(0U),
      usb_tx_completed_bytes_(0U),
      usb_rx_chunks_(0U),
      timer_bridge_(this),
      step_timer_id_(0U),
      trust_retry_timer_id_(0U),
      trust_deadline_timer_id_(0U) {}

WiredUsbmuxSession::~WiredUsbmuxSession() {
    stop();
}

void WiredUsbmuxSession::setCryptoProviderForTest(lockdown::LockdownCryptoProvider* provider) {
    crypto_override_ = provider;
}

void WiredUsbmuxSession::setTlsSessionFactoryForTest(TlsSessionFactoryFn fn, void* ctx) {
    tls_factory_ = fn;
    tls_factory_ctx_ = ctx;
}

void WiredUsbmuxSession::setRandomSourceForTest(pairing::RandomSource* rng) {
    rng_override_ = rng;
}

lockdown::LockdownCryptoProvider& WiredUsbmuxSession::cryptoProvider() {
    return crypto_override_ != NULL ? *crypto_override_ : default_crypto_;
}

pairing::RandomSource& WiredUsbmuxSession::randomSource() {
    return rng_override_ != NULL ? *rng_override_ : default_rng_;
}

lockdown::LockdownTlsSession* WiredUsbmuxSession::createTlsSession() {
    if (tls_factory_ != NULL) {
        return tls_factory_(tls_factory_ctx_);
    }
    return new OpenSslLockdownTlsSession();
}

const char* WiredUsbmuxSession::stateName(State st) {
    switch (st) {
    case kIdle: return "IDLE";
    case kMuxHandshake: return "MUX_HANDSHAKE";
    case kConnectingLockdown: return "CONNECTING_LOCKDOWN";
    case kLockdownQueryType: return "QUERY_TYPE";
    case kLockdownGetUdid: return "GET_UDID";
    case kLockdownSetUntrustedBuid: return "SET_UNTRUSTED_BUID";
    case kLockdownGetDevicePubKey: return "GET_DEVICE_PUBKEY";
    case kLockdownGetWifiAddress: return "GET_WIFI_MAC";
    case kLockdownPair: return "PAIR";
    case kWaitTrustRetry: return "WAIT_TRUST_RETRY";
    case kLockdownStartSession: return "START_SESSION";
    case kLockdownTlsHandshake: return "LOCKDOWN_TLS";
    case kLockdownStartService: return "START_SERVICE";
    case kConnectingCarkit: return "CONNECTING_CARKIT";
    case kCarkitTlsHandshake: return "CARKIT_TLS";
    case kReady: return "READY";
    case kFailed: return "FAILED";
    }
    return "UNKNOWN";
}

void WiredUsbmuxSession::prewarm(const std::string& data_dir) {
    if (crypto_override_ != NULL) {
        return;
    }
    if (!data_dir.empty() && !store_.isOpen()) {
        const StorageStatus st = store_.open(data_dir, randomSource());
        if (st != kStorageLoaded && st != kStorageCreated) {
            CARPLAY_LOG_WARN(kTag, "prewarm: failed to open Lockdown pairing store in %s",
                             data_dir.c_str());
        }
    }
    if (store_.isOpen()) {
        lockdown::LockdownPairRecord existing;
        if (store_.anyCompleteRecord(existing) &&
            default_crypto_.seedHostMaterial(existing.root_private_key_pem,
                                             existing.root_certificate_pem,
                                             existing.host_private_key_pem,
                                             existing.host_certificate_pem)) {
            existing.wipe();
            CARPLAY_LOG_INFO(kTag,
                             "Lockdown RSA-2048 host pairing keys seeded from stored record "
                             "(%llu paired device(s))",
                             static_cast<unsigned long long>(store_.size()));
            return;
        }
        existing.wipe();
    }
    // Empty store (brand-new vehicle): pre-generate Root/Host RSA-2048 keys in the background
    // while waiting for a phone so first-time Pair does not stall the reactor for 3-8 seconds.
    if (default_crypto_.isAvailable()) {
        default_crypto_.prewarmHostMaterialAsync(static_cast<int64_t>(std::time(NULL)));
    }
}

bool WiredUsbmuxSession::start(Reactor& reactor,
                               const WiredUsbmuxConfig& config,
                               WiredUsbmuxListener* listener) {
    stop();
    if (listener == NULL) {
        return false;
    }

    reactor_ = &reactor;
    config_ = config;
    listener_ = listener;
    ++session_gen_;

    if (config_.label.empty()) {
        config_.label = "EntryNav2CarPlay";
    }
    if (config_.service_name.empty()) {
        config_.service_name = "com.apple.carkit.service";
    }

    std::string crypto_reason;
    if (!cryptoProvider().isAvailable(&crypto_reason)) {
        last_error_ = "Lockdown crypto unavailable: " + crypto_reason;
        CARPLAY_LOG_ERROR(kTag, "%s", last_error_.c_str());
        state_ = kFailed;
        return false;
    }
    last_error_.clear();

    if (!config_.data_dir.empty()) {
        const StorageStatus st = store_.open(config_.data_dir, randomSource());
        if (st != kStorageLoaded && st != kStorageCreated) {
            CARPLAY_LOG_WARN(kTag, "failed to open Lockdown pairing store in %s; using ephemeral identity",
                             config_.data_dir.c_str());
        } else if (crypto_override_ == NULL && !default_crypto_.hasCachedHostMaterial()) {
            lockdown::LockdownPairRecord existing;
            if (store_.anyCompleteRecord(existing)) {
                default_crypto_.seedHostMaterial(existing.root_private_key_pem,
                                                 existing.root_certificate_pem,
                                                 existing.host_private_key_pem,
                                                 existing.host_certificate_pem);
                existing.wipe();
            }
        }
    }
    if (!store_.isOpen()) {
        if (fallback_host_id_.empty()) {
            lockdown::generateUuidUppercase(randomSource(), fallback_host_id_);
        }
        if (fallback_system_buid_.empty()) {
            lockdown::generateUuidUppercase(randomSource(), fallback_system_buid_);
        }
    }

    usb_rx_bytes_ = 0U;
    usb_tx_queued_bytes_ = 0U;
    usb_tx_completed_bytes_ = 0U;
    usb_rx_chunks_ = 0U;

    state_ = kMuxHandshake;
    armStepTimer(config_.mux_handshake_timeout_ms);
    if (!mux_.start(this, this)) {
        failSession("USBMUX v2 handshake start failed");
        return false;
    }
    CARPLAY_LOG_INFO(kTag,
                     "USBMUX -> VERSION request v%u (%llu bytes queued for Bulk OUT); waiting <= %lld ms "
                     "for the VERSION reply on Bulk IN",
                     static_cast<unsigned>(usbmux::kUsbmuxVersion),
                     static_cast<unsigned long long>(usb_tx_queued_bytes_),
                     static_cast<long long>(config_.mux_handshake_timeout_ms));
    return state_ != kFailed;
}

void WiredUsbmuxSession::stop() {
    ++session_gen_;
    cancelAllTimers();

    const bool had_trust_prompt = trust_prompt_active_;
    WiredUsbmuxListener* const prev_listener = listener_;
    trust_prompt_active_ = false;
    state_ = kIdle;
    listener_ = NULL;

    if (carkit_tls_) {
        carkit_tls_->shutdown();
        carkit_tls_.reset();
    }
    if (lockdown_tls_) {
        lockdown_tls_->shutdown();
        lockdown_tls_.reset();
    }

    if (carkit_port_ != 0U) {
        mux_.closeTcp(carkit_port_, false);
        carkit_port_ = 0U;
    }
    if (lockdown_port_ != 0U) {
        mux_.closeTcp(lockdown_port_, false);
        lockdown_port_ = 0U;
    }
    mux_.reset();
    lockdown_framer_.reset();

    lockdown_tls_enabled_ = false;
    carkit_tls_enabled_ = false;
    device_id_.clear();
    wifi_mac_.clear();
    session_id_.clear();
    device_pub_pem_.clear();
    active_record_.wipe();
    have_pending_pair_record_ = false;
    repaired_stale_record_ = false;
    reactor_ = NULL;

    if (had_trust_prompt && prev_listener != NULL) {
        prev_listener->onTrustPromptChanged(false);
    }
}

void WiredUsbmuxSession::feedUsbRx(const uint8_t* data, size_t len) {
    if (state_ == kIdle || state_ == kFailed || data == NULL || len == 0U) {
        return;
    }
    usb_rx_bytes_ += len;
    ++usb_rx_chunks_;
    if (state_ != kReady && usb_rx_chunks_ <= 64U) {
        CARPLAY_LOG_INFO(kTag, "USBMUX <- Bulk IN %llu bytes in state %s (total %llu)",
                         static_cast<unsigned long long>(len), stateName(state_),
                         static_cast<unsigned long long>(usb_rx_bytes_));
    }
    mux_.feed(data, len);
}

void WiredUsbmuxSession::noteUsbTxCompleted(size_t len) {
    if (state_ == kIdle) {
        return;
    }
    usb_tx_completed_bytes_ += len;
    if (state_ != kReady && state_ != kFailed) {
        CARPLAY_LOG_INFO(kTag, "USBMUX -> Bulk OUT completed %llu bytes in state %s (total %llu/%llu)",
                         static_cast<unsigned long long>(len), stateName(state_),
                         static_cast<unsigned long long>(usb_tx_completed_bytes_),
                         static_cast<unsigned long long>(usb_tx_queued_bytes_));
    }
}

bool WiredUsbmuxSession::writeCarkit(const uint8_t* data, size_t len) {
    if (state_ != kReady || carkit_port_ == 0U || data == NULL) {
        return false;
    }
    if (len == 0U) {
        return true;
    }
    if (carkit_tls_enabled_) {
        if (!carkit_tls_) {
            return false;
        }
        std::string err;
        if (!sendTlsPlaintext(carkit_tls_.get(), carkit_port_, data, len, err)) {
            failSession("carkit TLS write failed: " + err);
            return false;
        }
        return true;
    }
    return mux_.sendTcpData(carkit_port_, data, len);
}

bool WiredUsbmuxSession::sendUsbmuxBytes(const uint8_t* data, size_t len) {
    if (listener_ == NULL || state_ == kIdle || state_ == kFailed) {
        return false;
    }
    if (!listener_->onUsbmuxTxBytes(data, len)) {
        return false;
    }
    usb_tx_queued_bytes_ += len;
    return true;
}

void WiredUsbmuxSession::cancelAllTimers() {
    if (reactor_ == NULL) {
        step_timer_id_ = 0U;
        trust_retry_timer_id_ = 0U;
        trust_deadline_timer_id_ = 0U;
        return;
    }
    if (step_timer_id_ != 0U) {
        reactor_->cancelTimer(step_timer_id_);
        step_timer_id_ = 0U;
    }
    if (trust_retry_timer_id_ != 0U) {
        reactor_->cancelTimer(trust_retry_timer_id_);
        trust_retry_timer_id_ = 0U;
    }
    if (trust_deadline_timer_id_ != 0U) {
        reactor_->cancelTimer(trust_deadline_timer_id_);
        trust_deadline_timer_id_ = 0U;
    }
}

void WiredUsbmuxSession::armStepTimer(int64_t timeout_ms) {
    if (reactor_ == NULL) {
        return;
    }
    if (step_timer_id_ != 0U) {
        reactor_->cancelTimer(step_timer_id_);
        step_timer_id_ = 0U;
    }
    if (timeout_ms > 0) {
        step_timer_id_ = reactor_->startTimer(timeout_ms, 0, &timer_bridge_);
    }
}

void WiredUsbmuxSession::clearTrustPromptIfActive() {
    if (reactor_ != NULL && trust_deadline_timer_id_ != 0U) {
        reactor_->cancelTimer(trust_deadline_timer_id_);
        trust_deadline_timer_id_ = 0U;
    }
    if (reactor_ != NULL && trust_retry_timer_id_ != 0U) {
        reactor_->cancelTimer(trust_retry_timer_id_);
        trust_retry_timer_id_ = 0U;
    }
    if (!trust_prompt_active_) {
        return;
    }
    trust_prompt_active_ = false;
    if (listener_ != NULL) {
        const uint64_t my_gen = session_gen_;
        listener_->onTrustPromptChanged(false);
        if (session_gen_ != my_gen) {
            return;
        }
    }
}

void WiredUsbmuxSession::failSession(const std::string& reason) {
    if (state_ == kIdle || state_ == kFailed) {
        return;
    }
    last_error_ = reason;
    CARPLAY_LOG_WARN(kTag, "session failed in state %s: %s", stateName(state_), reason.c_str());

    const uint64_t my_gen = session_gen_;
    WiredUsbmuxListener* const listener = listener_;

    clearTrustPromptIfActive();
    if (session_gen_ != my_gen) {
        return;
    }

    cancelAllTimers();
    if (carkit_port_ != 0U) {
        mux_.closeTcp(carkit_port_, false);
        carkit_port_ = 0U;
    }
    if (lockdown_port_ != 0U) {
        mux_.closeTcp(lockdown_port_, false);
        lockdown_port_ = 0U;
    }
    carkit_tls_.reset();
    lockdown_tls_.reset();
    state_ = kFailed;

    if (listener != NULL) {
        listener->onWiredUsbmuxFailed(reason);
    }
}

void WiredUsbmuxSession::handleTimer(uint32_t timer_id) {
    if (state_ == kIdle || state_ == kFailed) {
        return;
    }
    if (timer_id == step_timer_id_) {
        step_timer_id_ = 0U;
        failSession(std::string("timed out in state ") + stateName(state_));
        return;
    }
    if (timer_id == trust_deadline_timer_id_) {
        trust_deadline_timer_id_ = 0U;
        failSession("timed out waiting for iPhone Trust confirmation");
        return;
    }
    if (timer_id == trust_retry_timer_id_) {
        trust_retry_timer_id_ = 0U;
        if (state_ != kWaitTrustRetry) {
            return;
        }
        lockdown_framer_.reset();
        lockdown_tls_.reset();
        lockdown_tls_enabled_ = false;
        lockdown_port_ = mux_.connectTcp(usbmux::kLockdownPort);
        if (lockdown_port_ == 0U) {
            failSession("failed to reconnect to lockdownd for Trust retry");
            return;
        }
        state_ = kConnectingLockdown;
        armStepTimer(config_.step_timeout_ms);
    }
}

void WiredUsbmuxSession::onUsbmuxReady() {
    if (state_ != kMuxHandshake) {
        return;
    }
    // UsbmuxHost only reports ready after parsing a VERSION reply out of feedUsbRx() bytes; keep
    // an explicit guard so "ready" can never be logged without real Bulk IN traffic.
    if (usb_rx_bytes_ == 0U) {
        failSession("USBMUX reported ready without any Bulk IN bytes");
        return;
    }
    CARPLAY_LOG_INFO(kTag,
                     "USBMUX <- VERSION reply v%u after %llu Bulk IN bytes (Bulk OUT completed %llu of "
                     "%llu queued bytes); SETUP sent",
                     static_cast<unsigned>(usbmux::kUsbmuxVersion),
                     static_cast<unsigned long long>(usb_rx_bytes_),
                     static_cast<unsigned long long>(usb_tx_completed_bytes_),
                     static_cast<unsigned long long>(usb_tx_queued_bytes_));
    CARPLAY_LOG_INFO(kTag, "USBMUX v2 ready; connecting to lockdownd:%u",
                     static_cast<unsigned>(usbmux::kLockdownPort));
    lockdown_port_ = mux_.connectTcp(usbmux::kLockdownPort);
    if (lockdown_port_ == 0U) {
        failSession("failed to open TCP connection to lockdownd");
        return;
    }
    state_ = kConnectingLockdown;
    armStepTimer(config_.step_timeout_ms);
}

void WiredUsbmuxSession::onUsbmuxDiagnostic(const std::string& text) {
    CARPLAY_LOG_INFO(kTag, "usbmuxd diagnostic: %s", text.c_str());
}

void WiredUsbmuxSession::onUsbmuxTcpConnected(uint16_t local_port, uint16_t remote_port) {
    CARPLAY_LOG_INFO(kTag, "USBMUX TCP connected: local port %u -> iPhone port %u (state %s)",
                     static_cast<unsigned>(local_port), static_cast<unsigned>(remote_port),
                     stateName(state_));
    if (local_port == lockdown_port_ && state_ == kConnectingLockdown) {
        lockdown_framer_.reset();
        sendQueryType();
        return;
    }
    if (local_port == carkit_port_ && state_ == kConnectingCarkit) {
        if (carkit_tls_enabled_) {
            carkit_tls_.reset(createTlsSession());
            std::string err;
            if (!carkit_tls_ || !carkit_tls_->startHandshake(active_record_, err)) {
                failSession("carkit TLS init failed: " + err);
                return;
            }
            state_ = kCarkitTlsHandshake;
            armStepTimer(config_.step_timeout_ms);
            bool established = false;
            if (!pumpTlsHandshake(carkit_tls_.get(), carkit_port_, established, err)) {
                failSession("carkit TLS handshake failed: " + err);
                return;
            }
            if (established) {
                armStepTimer(0);
                state_ = kReady;
                CARPLAY_LOG_INFO(kTag, "carkit TLS session established; CarPlay iAP2 pipe ready");
                if (listener_ != NULL) {
                    listener_->onCarkitReady();
                }
            }
            return;
        }
        armStepTimer(0);
        state_ = kReady;
        CARPLAY_LOG_INFO(kTag, "carkit plaintext stream ready; CarPlay iAP2 pipe ready");
        if (listener_ != NULL) {
            listener_->onCarkitReady();
        }
    }
}

void WiredUsbmuxSession::onUsbmuxTcpData(uint16_t local_port, const uint8_t* data, size_t len) {
    if (state_ == kIdle || state_ == kFailed || data == NULL || len == 0U) {
        return;
    }
    if (local_port == lockdown_port_) {
        if (lockdown_tls_enabled_ && lockdown_tls_) {
            const uint64_t my_gen = session_gen_;
            lockdown_tls_->feedEncrypted(data, len);
            if (state_ == kLockdownTlsHandshake) {
                bool established = false;
                std::string err;
                if (!pumpTlsHandshake(lockdown_tls_.get(), lockdown_port_, established, err)) {
                    failSession("Lockdown TLS handshake failed: " + err);
                    return;
                }
                if (!established || session_gen_ != my_gen ||
                    state_ == kIdle || state_ == kFailed) {
                    return;
                }
                sendStartService();
                if (session_gen_ != my_gen || state_ == kIdle || state_ == kFailed ||
                    !lockdown_tls_) {
                    return;
                }
            }
            std::vector<uint8_t> plain;
            bool eof = false;
            std::string err;
            const lockdown::TlsStepStatus st = lockdown_tls_->readPlaintext(plain, eof, err);
            std::vector<uint8_t> out;
            lockdown_tls_->takeEncrypted(out);
            if (!out.empty()) {
                mux_.sendTcpData(lockdown_port_, &out[0], out.size());
                if (session_gen_ != my_gen || state_ == kIdle || state_ == kFailed) {
                    return;
                }
            }
            if (!plain.empty()) {
                handleLockdownPlaintext(&plain[0], plain.size());
                if (session_gen_ != my_gen || state_ == kIdle || state_ == kFailed) {
                    return;
                }
            }
            if (st == lockdown::kTlsError) {
                failSession("Lockdown TLS read failed: " + err);
                return;
            }
            if (eof && state_ != kReady) {
                failSession("Lockdown TLS EOF before carkit ready");
                return;
            }
            return;
        }
        handleLockdownPlaintext(data, len);
        return;
    }

    if (local_port == carkit_port_) {
        if (carkit_tls_enabled_ && carkit_tls_) {
            const uint64_t my_gen = session_gen_;
            carkit_tls_->feedEncrypted(data, len);
            if (state_ == kCarkitTlsHandshake) {
                bool established = false;
                std::string err;
                if (!pumpTlsHandshake(carkit_tls_.get(), carkit_port_, established, err)) {
                    failSession("carkit TLS handshake failed: " + err);
                    return;
                }
                if (!established || session_gen_ != my_gen ||
                    state_ == kIdle || state_ == kFailed) {
                    return;
                }
                armStepTimer(0);
                state_ = kReady;
                CARPLAY_LOG_INFO(kTag, "carkit TLS session established; CarPlay iAP2 pipe ready");
                if (listener_ != NULL) {
                    listener_->onCarkitReady();
                }
                if (session_gen_ != my_gen || state_ != kReady || !carkit_tls_) {
                    return;
                }
            }
            std::vector<uint8_t> plain;
            bool eof = false;
            std::string err;
            const lockdown::TlsStepStatus st = carkit_tls_->readPlaintext(plain, eof, err);
            std::vector<uint8_t> out;
            carkit_tls_->takeEncrypted(out);
            if (!out.empty()) {
                mux_.sendTcpData(carkit_port_, &out[0], out.size());
                if (session_gen_ != my_gen || state_ == kIdle || state_ == kFailed) {
                    return;
                }
            }
            if (!plain.empty() && state_ == kReady && listener_ != NULL) {
                listener_->onCarkitData(&plain[0], plain.size());
                if (session_gen_ != my_gen || state_ == kIdle || state_ == kFailed) {
                    return;
                }
            }
            if (st == lockdown::kTlsError) {
                failSession("carkit TLS read failed: " + err);
                return;
            }
            if (eof) {
                failSession("carkit TLS stream closed by peer");
                return;
            }
            return;
        }
        if (state_ == kReady && listener_ != NULL) {
            listener_->onCarkitData(data, len);
        }
    }
}

void WiredUsbmuxSession::onUsbmuxTcpClosed(uint16_t local_port, bool by_reset) {
    if (state_ == kIdle || state_ == kFailed) {
        return;
    }
    if (local_port == carkit_port_) {
        carkit_port_ = 0U;
        failSession(by_reset ? "carkit stream reset by iPhone" : "carkit stream closed by iPhone");
        return;
    }
    if (local_port == lockdown_port_) {
        lockdown_port_ = 0U;
        if (state_ == kWaitTrustRetry) {
            return;
        }
        if (state_ == kReady) {
            CARPLAY_LOG_WARN(kTag, "lockdownd session closed while carkit active (reset=%d)",
                             by_reset ? 1 : 0);
            return;
        }
        failSession(by_reset ? "lockdownd connection reset by iPhone"
                             : "lockdownd connection closed by iPhone");
    }
}

void WiredUsbmuxSession::onUsbmuxError(const std::string& reason) {
    failSession("USBMUX error: " + reason);
}

bool WiredUsbmuxSession::pumpTlsHandshake(lockdown::LockdownTlsSession* tls,
                                          uint16_t local_port,
                                          bool& established_out,
                                          std::string& error_out) {
    established_out = false;
    if (tls == NULL || local_port == 0U) {
        error_out = "missing TLS session";
        return false;
    }
    const lockdown::TlsStepStatus st = tls->stepHandshake(error_out);
    std::vector<uint8_t> out;
    tls->takeEncrypted(out);
    if (!out.empty() && !mux_.sendTcpData(local_port, &out[0], out.size())) {
        error_out = "failed to send TLS handshake bytes";
        return false;
    }
    if (st == lockdown::kTlsError) {
        return false;
    }
    if (st == lockdown::kTlsEstablished) {
        established_out = true;
    }
    return true;
}

bool WiredUsbmuxSession::sendTlsPlaintext(lockdown::LockdownTlsSession* tls,
                                          uint16_t local_port,
                                          const uint8_t* data,
                                          size_t len,
                                          std::string& error_out) {
    if (tls == NULL || local_port == 0U) {
        error_out = "missing TLS session";
        return false;
    }
    if (!tls->sendPlaintext(data, len, error_out)) {
        return false;
    }
    std::vector<uint8_t> out;
    tls->takeEncrypted(out);
    if (!out.empty() && !mux_.sendTcpData(local_port, &out[0], out.size())) {
        error_out = "failed to write encrypted TLS record";
        return false;
    }
    return true;
}

bool WiredUsbmuxSession::sendLockdownDict(const lockdown::PlistValue& dict) {
    if (lockdown_port_ == 0U) {
        return false;
    }
    std::vector<uint8_t> frame;
    std::string err;
    if (!lockdown::encodeLockdownFrame(dict, frame, &err)) {
        failSession("Lockdown plist encode failed: " + err);
        return false;
    }
    {
        std::string request;
        dict.getString("Request", request);
        CARPLAY_LOG_INFO(kTag, "lockdown -> %s (%llu bytes, %s) in state %s",
                         request.empty() ? "?" : request.c_str(),
                         static_cast<unsigned long long>(frame.size()),
                         lockdown_tls_enabled_ ? "TLS" : "plaintext", stateName(state_));
    }
    if (lockdown_tls_enabled_) {
        if (!sendTlsPlaintext(lockdown_tls_.get(), lockdown_port_, &frame[0], frame.size(), err)) {
            failSession("Lockdown TLS send failed: " + err);
            return false;
        }
        return true;
    }
    if (!mux_.sendTcpData(lockdown_port_, &frame[0], frame.size())) {
        failSession("Lockdown TCP send failed");
        return false;
    }
    return true;
}

void WiredUsbmuxSession::sendQueryType() {
    state_ = kLockdownQueryType;
    armStepTimer(config_.step_timeout_ms);
    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("QueryType"));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::sendGetUdid() {
    state_ = kLockdownGetUdid;
    armStepTimer(config_.step_timeout_ms);
    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("Key", lockdown::PlistValue::makeString("UniqueDeviceID"));
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("GetValue"));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::sendSetUntrustedBuid() {
    state_ = kLockdownSetUntrustedBuid;
    armStepTimer(config_.step_timeout_ms);
    const std::string& buid = store_.isOpen() ? store_.systemBuid() : fallback_system_buid_;
    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("Domain", lockdown::PlistValue::makeString("com.apple.mobile.lockdown"));
    req.set("Key", lockdown::PlistValue::makeString("UntrustedHostBUID"));
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("SetValue"));
    req.set("Value", lockdown::PlistValue::makeString(buid));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::sendGetDevicePublicKey() {
    state_ = kLockdownGetDevicePubKey;
    armStepTimer(config_.step_timeout_ms);
    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("Key", lockdown::PlistValue::makeString("DevicePublicKey"));
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("GetValue"));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::sendGetWifiAddress() {
    state_ = kLockdownGetWifiAddress;
    armStepTimer(config_.step_timeout_ms);
    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("Key", lockdown::PlistValue::makeString("WiFiAddress"));
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("GetValue"));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::sendPair() {
    if (!have_pending_pair_record_) {
        const std::string& host_id = store_.isOpen() ? store_.hostId() : fallback_host_id_;
        const std::string& buid = store_.isOpen() ? store_.systemBuid() : fallback_system_buid_;
        const int64_t now_epoch = static_cast<int64_t>(std::time(NULL));
        const int64_t t0_ms = monotonicMillis();
        std::string err;
        if (!cryptoProvider().generatePairRecord(device_pub_pem_,
                                                 wifi_mac_,
                                                 host_id,
                                                 buid,
                                                 device_id_,
                                                 now_epoch,
                                                 active_record_,
                                                 err)) {
            failSession("failed to generate Lockdown pairing certificates: " + err);
            return;
        }
        const int64_t elapsed_ms = monotonicMillis() - t0_ms;
        CARPLAY_LOG_INFO(kTag, "prepared Lockdown PairRecord for %s in %lld ms",
                         device_id_.c_str(), static_cast<long long>(elapsed_ms));
        have_pending_pair_record_ = true;
    }

    state_ = kLockdownPair;
    armStepTimer(config_.step_timeout_ms);

    lockdown::PlistValue opts = lockdown::PlistValue::makeDict();
    opts.set("ExtendedPairingErrors", lockdown::PlistValue::makeBool(true));

    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("PairRecord", active_record_.toPairRequestDict());
    req.set("PairingOptions", opts);
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("Pair"));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::sendStartSession() {
    state_ = kLockdownStartSession;
    armStepTimer(config_.step_timeout_ms);
    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("HostID", lockdown::PlistValue::makeString(active_record_.host_id));
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("StartSession"));
    req.set("SystemBUID", lockdown::PlistValue::makeString(active_record_.system_buid));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::sendStartService() {
    state_ = kLockdownStartService;
    armStepTimer(config_.step_timeout_ms);
    lockdown::PlistValue req = lockdown::PlistValue::makeDict();
    req.set("Label", lockdown::PlistValue::makeString(config_.label));
    req.set("ProtocolVersion", lockdown::PlistValue::makeString("2"));
    req.set("Request", lockdown::PlistValue::makeString("StartService"));
    req.set("Service", lockdown::PlistValue::makeString(config_.service_name));
    sendLockdownDict(req);
}

void WiredUsbmuxSession::beginLockdownTlsOrStartService() {
    if (!lockdown_tls_enabled_) {
        sendStartService();
        return;
    }
    if (crypto_override_ == NULL) {
        default_crypto_.waitForPrewarm();
    }
    lockdown_tls_.reset(createTlsSession());
    std::string err;
    if (!lockdown_tls_ || !lockdown_tls_->startHandshake(active_record_, err)) {
        failSession("Lockdown TLS init failed: " + err);
        return;
    }
    state_ = kLockdownTlsHandshake;
    armStepTimer(config_.step_timeout_ms);
    bool established = false;
    if (!pumpTlsHandshake(lockdown_tls_.get(), lockdown_port_, established, err)) {
        failSession("Lockdown TLS handshake failed: " + err);
        return;
    }
    if (established) {
        sendStartService();
    }
}

void WiredUsbmuxSession::handleLockdownPlaintext(const uint8_t* data, size_t len) {
    CARPLAY_LOG_INFO(kTag, "lockdown <- %llu plaintext bytes in state %s",
                     static_cast<unsigned long long>(len), stateName(state_));
    lockdown_framer_.append(data, len);
    const uint64_t my_gen = session_gen_;
    for (;;) {
        lockdown::PlistValue msg;
        bool fatal = false;
        std::string err;
        if (!lockdown_framer_.popMessage(msg, fatal, err)) {
            if (fatal) {
                failSession("Lockdown framing/plist error: " + err);
            }
            return;
        }
        handleLockdownMessage(msg);
        if (session_gen_ != my_gen || state_ == kIdle || state_ == kFailed) {
            return;
        }
    }
}

void WiredUsbmuxSession::handleLockdownMessage(const lockdown::PlistValue& msg) {
    std::string reply_err;
    extractLockdownError(msg, reply_err);

    switch (state_) {
    case kLockdownQueryType: {
        if (!reply_err.empty()) {
            failSession("Lockdown QueryType failed: " + reply_err);
            return;
        }
        if (trust_prompt_active_ && have_pending_pair_record_) {
            sendPair();
        } else {
            sendGetUdid();
        }
        return;
    }
    case kLockdownGetUdid: {
        std::string udid;
        if (reply_err.empty() && msg.getString("Value", udid) && !udid.empty()) {
            device_id_ = udid;
        } else {
            device_id_ = kFallbackDeviceId;
        }
        lockdown::LockdownPairRecord stored;
        if (store_.isOpen() && store_.find(device_id_, stored) && stored.isComplete()) {
            active_record_ = stored;
            have_pending_pair_record_ = true;
            CARPLAY_LOG_INFO(kTag, "reusing stored Lockdown pairing record for %s",
                             device_id_.c_str());
            sendStartSession();
        } else {
            active_record_.wipe();
            have_pending_pair_record_ = false;
            sendSetUntrustedBuid();
        }
        return;
    }
    case kLockdownSetUntrustedBuid: {
        // Best-effort just like DiPlay; proceed to fetch DevicePublicKey either way.
        sendGetDevicePublicKey();
        return;
    }
    case kLockdownGetDevicePubKey: {
        if (!reply_err.empty()) {
            failSession("Lockdown GetValue(DevicePublicKey) failed: " + reply_err);
            return;
        }
        if (!extractBlobOrStringBytes(msg, "Value", device_pub_pem_)) {
            failSession("Lockdown DevicePublicKey missing from GetValue reply");
            return;
        }
        std::vector<uint8_t> unused_der;
        std::string pub_err;
        if (!lockdown::extractDevicePkcs1PublicKeyDer(device_pub_pem_, unused_der, &pub_err)) {
            failSession("Lockdown DevicePublicKey invalid: " + pub_err);
            return;
        }
        sendGetWifiAddress();
        return;
    }
    case kLockdownGetWifiAddress: {
        std::string mac;
        if (reply_err.empty() && msg.getString("Value", mac) && !mac.empty()) {
            wifi_mac_ = mac;
        } else {
            wifi_mac_ = kFallbackWifiMac;
        }
        sendPair();
        return;
    }
    case kLockdownPair: {
        if (reply_err == "PairingDialogResponsePending") {
            armStepTimer(0);
            const uint64_t my_gen = session_gen_;
            if (!trust_prompt_active_) {
                trust_prompt_active_ = true;
                CARPLAY_LOG_INFO(kTag, "iPhone requires 'Trust This Computer' confirmation");
                if (reactor_ != NULL && config_.trust_prompt_timeout_ms > 0) {
                    trust_deadline_timer_id_ = reactor_->startTimer(
                        config_.trust_prompt_timeout_ms, 0, &timer_bridge_);
                }
                if (listener_ != NULL) {
                    listener_->onTrustPromptChanged(true);
                    if (session_gen_ != my_gen || state_ == kIdle || state_ == kFailed) {
                        return;
                    }
                }
            }
            if (lockdown_port_ != 0U) {
                mux_.closeTcp(lockdown_port_, false);
                lockdown_port_ = 0U;
            }
            state_ = kWaitTrustRetry;
            if (reactor_ != NULL) {
                const int64_t retry_ms =
                    config_.trust_retry_interval_ms > 0 ? config_.trust_retry_interval_ms : 1000;
                trust_retry_timer_id_ = reactor_->startTimer(retry_ms, 0, &timer_bridge_);
            }
            return;
        }
        if (reply_err == "UserDeniedPairing") {
            failSession("iPhone user denied Trust dialog");
            return;
        }
        if (reply_err == "PasswordProtected") {
            failSession("Unlock iPhone before pairing for CarPlay");
            return;
        }
        if (!reply_err.empty()) {
            failSession("Lockdown Pair failed: " + reply_err);
            return;
        }

        std::vector<uint8_t> escrow;
        if (extractBlobOrStringBytes(msg, "EscrowBag", escrow)) {
            active_record_.escrow_bag = escrow;
        }
        if (store_.isOpen()) {
            if (!store_.save(active_record_)) {
                CARPLAY_LOG_WARN(kTag, "failed to persist Lockdown pairing record for %s",
                                 device_id_.c_str());
            } else {
                CARPLAY_LOG_INFO(kTag, "saved Lockdown pairing record for %s", device_id_.c_str());
            }
        }
        clearTrustPromptIfActive();
        sendStartSession();
        return;
    }
    case kLockdownStartSession: {
        if (isStaleRecordError(reply_err)) {
            CARPLAY_LOG_WARN(kTag, "Lockdown StartSession rejected stored record (%s)",
                             reply_err.c_str());
            if (store_.isOpen()) {
                store_.remove(device_id_);
            }
            active_record_.wipe();
            have_pending_pair_record_ = false;
            if (!repaired_stale_record_) {
                repaired_stale_record_ = true;
                sendSetUntrustedBuid();
                return;
            }
            failSession("Lockdown StartSession failed after re-pairing: " + reply_err);
            return;
        }
        if (!reply_err.empty()) {
            failSession("Lockdown StartSession failed: " + reply_err);
            return;
        }
        msg.getString("SessionID", session_id_);
        bool session_ssl = false;
        msg.getBool("EnableSessionSSL", session_ssl);
        lockdown_tls_enabled_ = session_ssl;
        CARPLAY_LOG_INFO(kTag, "Lockdown StartSession ok (EnableSessionSSL=%d)",
                         lockdown_tls_enabled_ ? 1 : 0);
        beginLockdownTlsOrStartService();
        return;
    }
    case kLockdownStartService: {
        if (!reply_err.empty()) {
            failSession("Lockdown StartService(" + config_.service_name + ") failed: " + reply_err);
            return;
        }
        int64_t port = 0;
        if (!msg.getInt("Port", port) || port <= 0 || port > 65535) {
            failSession("Lockdown StartService reply missing valid Port");
            return;
        }
        bool service_ssl = false;
        msg.getBool("EnableServiceSSL", service_ssl);
        carkit_tls_enabled_ = service_ssl;

        CARPLAY_LOG_INFO(kTag, "Lockdown started %s on port %u (EnableServiceSSL=%d)",
                         config_.service_name.c_str(),
                         static_cast<unsigned>(port),
                         carkit_tls_enabled_ ? 1 : 0);

        carkit_port_ = mux_.connectTcp(static_cast<uint16_t>(port));
        if (carkit_port_ == 0U) {
            failSession("failed to connect USBMUX TCP to carkit port");
            return;
        }
        state_ = kConnectingCarkit;
        armStepTimer(config_.step_timeout_ms);
        return;
    }
    default:
        return;
    }
}

}  // namespace platform
}  // namespace carplay
