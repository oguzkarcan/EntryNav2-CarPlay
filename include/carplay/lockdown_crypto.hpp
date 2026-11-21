#ifndef CARPLAY_LOCKDOWN_CRYPTO_HPP
#define CARPLAY_LOCKDOWN_CRYPTO_HPP

// Apple Lockdown pairing material structures, X.509 v3 DER certificate builders, PEM helpers,
// and abstract crypto/TLS interfaces (keeping core OS-agnostic and unit-testable without OpenSSL).
//
// Protocol reference (GPL-3.0):
//   DiPlay-main/shared/src/main/java/com/shilapi/xcertplay/transport/{LockdownPairRecord,LockdownTlsEngineFactory,TlsDuplexChannel}.kt

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/lockdown_plist.hpp"
#include "carplay/pairing.hpp"

namespace carplay {
namespace lockdown {

static const int64_t kMinimumCertNotBeforeEpochSec = 1704067200LL;  // 2024-01-01T00:00:00Z
static const int64_t kCertificateLifetimeSec = 10LL * 365LL * 24LL * 60LL * 60LL;

struct LockdownPairRecord {
    std::string device_id;
    std::string host_id;
    std::string system_buid;
    std::string wifi_mac;
    std::vector<uint8_t> device_public_key_pem;
    std::vector<uint8_t> device_certificate_pem;
    std::vector<uint8_t> host_private_key_pem;
    std::vector<uint8_t> host_certificate_pem;
    std::vector<uint8_t> root_private_key_pem;
    std::vector<uint8_t> root_certificate_pem;
    std::vector<uint8_t> escrow_bag;

    bool isComplete() const;
    void wipe();
    PlistValue toPairRequestDict() const;
};

enum TlsStepStatus {
    kTlsWantIo = 0,
    kTlsEstablished = 1,
    kTlsError = 2
};

/// Non-blocking memory-BIO client TLS session abstraction for Lockdown / carkit.
class LockdownTlsSession {
public:
    virtual ~LockdownTlsSession() {}

    virtual bool startHandshake(const LockdownPairRecord& record, std::string& error_out) = 0;
    virtual void feedEncrypted(const uint8_t* data, size_t len) = 0;
    virtual void takeEncrypted(std::vector<uint8_t>& out) = 0;
    virtual TlsStepStatus stepHandshake(std::string& error_out) = 0;
    virtual bool sendPlaintext(const uint8_t* data, size_t len, std::string& error_out) = 0;
    virtual TlsStepStatus readPlaintext(std::vector<uint8_t>& out,
                                        bool& eof_out,
                                        std::string& error_out) = 0;
    virtual void shutdown() = 0;
};

/// Abstract RSA-2048 key generation & X.509 signing provider for Lockdown pairing.
class LockdownCryptoProvider {
public:
    virtual ~LockdownCryptoProvider() {}

    virtual bool isAvailable(std::string* reason_out = NULL) const = 0;
    virtual bool generatePairRecord(const std::vector<uint8_t>& device_public_key_pkcs1_pem,
                                    const std::string& wifi_mac,
                                    const std::string& host_id,
                                    const std::string& system_buid,
                                    const std::string& device_id,
                                    int64_t now_epoch_sec,
                                    LockdownPairRecord& out,
                                    std::string& error_out) = 0;
};

/// Generates an uppercase RFC 4122 v4 UUID (XXXXXXXX-XXXX-4XXX-YXXX-XXXXXXXXXXXX).
bool generateUuidUppercase(pairing::RandomSource& rng, std::string& out);

/// RFC 3174 SHA-1 digest (20 bytes) used for X.509 SubjectKeyIdentifier (non-security identifier).
void sha1Digest(const uint8_t* data, size_t len, uint8_t out[20]);

/// Encodes DER bytes into PEM with 64-char wrapped lines.
std::vector<uint8_t> pemEncode(const char* label, const uint8_t* der, size_t der_len);

/// Extracts DER bytes from PEM matching `-----BEGIN <label>-----` ... `-----END <label>-----`.
bool pemDecode(const uint8_t* pem,
               size_t pem_len,
               const char* label,
               std::vector<uint8_t>& der_out,
               std::string* error_out = NULL);

/// Validates `-----BEGIN RSA PUBLIC KEY-----` PEM and returns its PKCS#1 RSAPublicKey DER.
bool extractDevicePkcs1PublicKeyDer(const std::vector<uint8_t>& pem,
                                    std::vector<uint8_t>& pkcs1_der_out,
                                    std::string* error_out = NULL);

/// Wraps a PKCS#1 RSAPrivateKey DER blob into a PKCS#8 PrivateKeyInfo DER blob.
void wrapPkcs1PrivateKeyInPkcs8(const std::vector<uint8_t>& pkcs1_priv_der,
                                 std::vector<uint8_t>& pkcs8_der_out);

/// Formats a UTC epoch second as ASN.1 DER UTCTime (year <= 2049) or GeneralizedTime (>= 2050).
std::vector<uint8_t> derCertificateTime(int64_t epoch_sec);

/// Builds the X.509 v3 TBSCertificate DER matching DiPlay's Lockdown certificate profile.
bool buildLockdownTbsCertificate(const std::vector<uint8_t>& subject_pkcs1_pub_der,
                                 int64_t not_before_epoch_sec,
                                 bool is_ca,
                                 bool include_subject_key_id,
                                 std::vector<uint8_t>& tbs_der_out,
                                 std::string* error_out = NULL);

/// Wraps a TBSCertificate DER and RSA-SHA256 signature into a complete X.509 Certificate DER.
void wrapSignedCertificateDer(const std::vector<uint8_t>& tbs_der,
                              const std::vector<uint8_t>& sha256_rsa_sig,
                              std::vector<uint8_t>& cert_der_out);

}  // namespace lockdown
}  // namespace carplay

#endif  // CARPLAY_LOCKDOWN_CRYPTO_HPP
