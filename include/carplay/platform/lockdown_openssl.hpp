#ifndef CARPLAY_PLATFORM_LOCKDOWN_OPENSSL_HPP
#define CARPLAY_PLATFORM_LOCKDOWN_OPENSSL_HPP

// Runtime dlopen()-based OpenSSL backend for Apple Lockdown pairing crypto and TLS.
//
// Avoids link-time DT_NEEDED dependencies on libssl / libcrypto so binaries stay portable
// across HU_ENTRYNAV2 (OpenSSL 1.0.1u / eglibc 2.15), Debian wheezy CI, and modern hosts
// (OpenSSL 1.1 / 3.x) without versioned symbol conflicts.

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/lockdown_crypto.hpp"
#include "carplay/platform/thread.hpp"

namespace carplay {
namespace platform {

/// Loads libcrypto & libssl once via dlopen() and exposes Lockdown RSA/X.509 crypto + TLS.
class OpenSslLockdownApi {
public:
    static OpenSslLockdownApi& instance();

    bool ensureLoaded(std::string* error_out = NULL);
    bool isLoaded() const { return loaded_; }
    const std::string& loadError() const { return load_error_; }

    // Crypto operations
    bool generateRsa2048KeyPair(std::vector<uint8_t>& pkcs1_pub_der_out,
                                std::vector<uint8_t>& pkcs8_priv_der_out,
                                std::string& error_out);
    bool signSha256WithRsaPkcs8(const std::vector<uint8_t>& pkcs8_priv_der,
                                const std::vector<uint8_t>& data,
                                std::vector<uint8_t>& sig_out,
                                std::string& error_out);

    // Opaque TLS handle helpers (used by OpenSslLockdownTlsSession)
    void* createClientSslCtx(std::string& error_out);
    void freeSslCtx(void* ctx);
    bool createMemorySsl(void* ctx,
                         const std::vector<uint8_t>& cert_der,
                         const std::vector<uint8_t>& priv_der,
                         void*& ssl_out,
                         void*& rbio_out,
                         void*& wbio_out,
                         std::string& error_out);
    void freeSsl(void* ssl);
    void bioWrite(void* bio, const uint8_t* data, size_t len);
    void bioDrain(void* bio, std::vector<uint8_t>& out);
    int sslDoHandshake(void* ssl);
    int sslRead(void* ssl, uint8_t* buf, int cap);
    int sslWrite(void* ssl, const uint8_t* buf, int len);
    int sslGetError(void* ssl, int ret);
    void sslShutdown(void* ssl);
    void clearOpenSslErrors();
    std::string lastOpenSslError();

private:
    OpenSslLockdownApi();
    ~OpenSslLockdownApi();
    OpenSslLockdownApi(const OpenSslLockdownApi&) = delete;
    OpenSslLockdownApi& operator=(const OpenSslLockdownApi&) = delete;

    struct Symbols;
    Symbols* sym_;
    bool attempted_;
    bool loaded_;
    std::string load_error_;
};

class OpenSslLockdownCryptoProvider : public lockdown::LockdownCryptoProvider {
public:
    OpenSslLockdownCryptoProvider();
    virtual ~OpenSslLockdownCryptoProvider();

    virtual bool isAvailable(std::string* reason_out = NULL) const;
    virtual bool generatePairRecord(const std::vector<uint8_t>& device_public_key_pkcs1_pem,
                                    const std::string& wifi_mac,
                                    const std::string& host_id,
                                    const std::string& system_buid,
                                    const std::string& device_id,
                                    int64_t now_epoch_sec,
                                    lockdown::LockdownPairRecord& out,
                                    std::string& error_out);

    /// Seeds cached Root CA + Host RSA-2048 key/cert material from an already-persisted
    /// LockdownPairRecord so pairing a new iPhone only needs one RSA-2048 signature (~5 ms)
    /// instead of generating two fresh RSA-2048 keypairs (3-8 s on EntryNav2 ARMv7).
    bool seedHostMaterial(const std::vector<uint8_t>& root_private_key_pem,
                          const std::vector<uint8_t>& root_certificate_pem,
                          const std::vector<uint8_t>& host_private_key_pem,
                          const std::vector<uint8_t>& host_certificate_pem);

    /// Pre-generates Root CA + Host RSA-2048 keypairs and certificates on a background thread
    /// (no-op if host material is already cached or prewarm is already in progress).
    void prewarmHostMaterialAsync(int64_t now_epoch_sec);

    /// Joins any in-flight background prewarm thread (safe to call repeatedly).
    void waitForPrewarm();

    bool hasCachedHostMaterial() const;

private:
    OpenSslLockdownCryptoProvider(const OpenSslLockdownCryptoProvider&) = delete;
    OpenSslLockdownCryptoProvider& operator=(const OpenSslLockdownCryptoProvider&) = delete;

    static void prewarmThreadEntry(void* arg);
    void runPrewarm();
    static bool generateHostMaterial(int64_t now_epoch_sec,
                                     std::vector<uint8_t>& root_priv_der_out,
                                     std::vector<uint8_t>& root_priv_pem_out,
                                     std::vector<uint8_t>& root_cert_pem_out,
                                     std::vector<uint8_t>& host_priv_pem_out,
                                     std::vector<uint8_t>& host_cert_pem_out,
                                     std::string& error_out);

    mutable Mutex cache_mu_;
    bool host_cached_;
    std::vector<uint8_t> cached_root_priv_der_;
    std::vector<uint8_t> cached_root_priv_pem_;
    std::vector<uint8_t> cached_root_cert_pem_;
    std::vector<uint8_t> cached_host_priv_pem_;
    std::vector<uint8_t> cached_host_cert_pem_;

    Thread prewarm_thread_;
    int64_t prewarm_epoch_sec_;
};

class OpenSslLockdownTlsSession : public lockdown::LockdownTlsSession {
public:
    OpenSslLockdownTlsSession();
    virtual ~OpenSslLockdownTlsSession();

    virtual bool startHandshake(const lockdown::LockdownPairRecord& record,
                                std::string& error_out);
    virtual void feedEncrypted(const uint8_t* data, size_t len);
    virtual void takeEncrypted(std::vector<uint8_t>& out);
    virtual lockdown::TlsStepStatus stepHandshake(std::string& error_out);
    virtual bool sendPlaintext(const uint8_t* data, size_t len, std::string& error_out);
    virtual lockdown::TlsStepStatus readPlaintext(std::vector<uint8_t>& out,
                                                  bool& eof_out,
                                                  std::string& error_out);
    virtual void shutdown();

private:
    OpenSslLockdownTlsSession(const OpenSslLockdownTlsSession&) = delete;
    OpenSslLockdownTlsSession& operator=(const OpenSslLockdownTlsSession&) = delete;

    void cleanup();
    bool flushPendingPlaintext(std::string& error_out);

    void* ctx_;
    void* ssl_;
    void* rbio_;  // owned by ssl_ once SSL_set_bio is called
    void* wbio_;  // owned by ssl_ once SSL_set_bio is called
    bool established_;
    std::vector<uint8_t> tx_encrypted_;
    std::vector<uint8_t> pending_tx_plain_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_LOCKDOWN_OPENSSL_HPP
