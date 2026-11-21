#include "carplay/lockdown_crypto.hpp"

#include <cstdio>
#include <cstring>

#include "carplay/airplay_crypto.hpp"

namespace carplay {
namespace lockdown {

namespace {

void setError(std::string* err, const std::string& msg) {
    if (err != NULL) {
        *err = msg;
    }
}

void wipeVec(std::vector<uint8_t>& v) {
    if (!v.empty()) {
        crypto::wipe(&v[0], v.size());
    }
    v.clear();
}

std::vector<uint8_t> derNode(uint8_t tag, const uint8_t* content, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(1U + 5U + len);
    out.push_back(tag);
    if (len < 0x80U) {
        out.push_back(static_cast<uint8_t>(len));
    } else {
        uint8_t len_bytes[4];
        size_t cnt = 0U;
        size_t tmp = len;
        while (tmp > 0U) {
            len_bytes[3U - cnt] = static_cast<uint8_t>(tmp & 0xffU);
            tmp >>= 8;
            ++cnt;
        }
        out.push_back(static_cast<uint8_t>(0x80U | cnt));
        out.insert(out.end(), len_bytes + (4U - cnt), len_bytes + 4U);
    }
    if (len > 0U && content != NULL) {
        out.insert(out.end(), content, content + len);
    }
    return out;
}

std::vector<uint8_t> derNode(uint8_t tag, const std::vector<uint8_t>& content) {
    return derNode(tag, content.empty() ? NULL : &content[0], content.size());
}

std::vector<uint8_t> derConcat(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    std::vector<uint8_t> out;
    out.reserve(a.size() + b.size());
    out.insert(out.end(), a.begin(), a.end());
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

std::vector<uint8_t> derConcat3(const std::vector<uint8_t>& a,
                                const std::vector<uint8_t>& b,
                                const std::vector<uint8_t>& c) {
    std::vector<uint8_t> out;
    out.reserve(a.size() + b.size() + c.size());
    out.insert(out.end(), a.begin(), a.end());
    out.insert(out.end(), b.begin(), b.end());
    out.insert(out.end(), c.begin(), c.end());
    return out;
}

std::vector<uint8_t> derSequence(const std::vector<uint8_t>& content) {
    return derNode(0x30U, content);
}

std::vector<uint8_t> derExplicit(int idx, const std::vector<uint8_t>& content) {
    return derNode(static_cast<uint8_t>(0xa0 + idx), content);
}

std::vector<uint8_t> derIntSmall(uint8_t v) {
    return derNode(0x02U, &v, 1U);
}

std::vector<uint8_t> derBool(bool v) {
    const uint8_t b = v ? 0xffU : 0x00U;
    return derNode(0x01U, &b, 1U);
}

std::vector<uint8_t> derOctetString(const std::vector<uint8_t>& v) {
    return derNode(0x04U, v);
}

std::vector<uint8_t> derBitString(const std::vector<uint8_t>& v, uint8_t unused_bits = 0U) {
    std::vector<uint8_t> payload;
    payload.reserve(1U + v.size());
    payload.push_back(unused_bits);
    payload.insert(payload.end(), v.begin(), v.end());
    return derNode(0x03U, payload);
}

// OID 1.2.840.113549.1.1.1 (rsaEncryption)
std::vector<uint8_t> oidRsaEncryption() {
    static const uint8_t kOid[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01};
    return derNode(0x06U, kOid, sizeof(kOid));
}

// OID 1.2.840.113549.1.1.11 (sha256WithRSAEncryption)
std::vector<uint8_t> oidSha256WithRsa() {
    static const uint8_t kOid[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b};
    return derNode(0x06U, kOid, sizeof(kOid));
}

// OID 2.5.29.19 (basicConstraints)
std::vector<uint8_t> oidBasicConstraints() {
    static const uint8_t kOid[] = {0x55, 0x1d, 0x13};
    return derNode(0x06U, kOid, sizeof(kOid));
}

// OID 2.5.29.14 (subjectKeyIdentifier)
std::vector<uint8_t> oidSubjectKeyId() {
    static const uint8_t kOid[] = {0x55, 0x1d, 0x0e};
    return derNode(0x06U, kOid, sizeof(kOid));
}

// OID 2.5.29.15 (keyUsage)
std::vector<uint8_t> oidKeyUsage() {
    static const uint8_t kOid[] = {0x55, 0x1d, 0x0f};
    return derNode(0x06U, kOid, sizeof(kOid));
}

std::vector<uint8_t> algId(const std::vector<uint8_t>& oid) {
    return derSequence(derConcat(oid, derNode(0x05U, NULL, 0U)));
}

std::vector<uint8_t> buildExtension(const std::vector<uint8_t>& oid,
                                    bool critical,
                                    const std::vector<uint8_t>& value_der) {
    const std::vector<uint8_t> oct = derOctetString(value_der);
    if (critical) {
        return derSequence(derConcat3(oid, derBool(true), oct));
    }
    return derSequence(derConcat(oid, oct));
}

bool readDerHeader(const uint8_t* data,
                   size_t len,
                   size_t& pos,
                   uint8_t expected_tag,
                   size_t& elem_len) {
    if (pos >= len || data[pos] != expected_tag) {
        return false;
    }
    ++pos;
    if (pos >= len) {
        return false;
    }
    const uint8_t first = data[pos++];
    if (first < 0x80U) {
        elem_len = first;
    } else {
        const size_t cnt = first & 0x7fU;
        if (cnt == 0U || cnt > 4U || pos + cnt > len) {
            return false;
        }
        if (data[pos] == 0U) {
            return false;
        }
        size_t val = 0U;
        for (size_t i = 0U; i < cnt; ++i) {
            val = (val << 8) | data[pos++];
        }
        if (val < 0x80U) {
            return false;
        }
        elem_len = val;
    }
    return (elem_len <= len - pos);
}

bool readPositiveDerInteger(const uint8_t* data, size_t len, size_t& pos) {
    size_t int_len = 0U;
    if (!readDerHeader(data, len, pos, 0x02U, int_len) || int_len == 0U) {
        return false;
    }
    if ((data[pos] & 0x80U) != 0U) {
        return false;
    }
    if (int_len > 1U && data[pos] == 0U && (data[pos + 1U] & 0x80U) == 0U) {
        return false;
    }
    pos += int_len;
    return true;
}

// Howard Hinnant's civil-from-days algorithm (pure integer math, no gmtime/locale).
void epochToUtcParts(int64_t epoch_sec,
                     int& year_out,
                     int& month_out,
                     int& day_out,
                     int& hour_out,
                     int& min_out,
                     int& sec_out) {
    if (epoch_sec < 0) {
        epoch_sec = 0;
    }
    const int64_t days = epoch_sec / 86400LL;
    const int64_t rem = epoch_sec % 86400LL;
    hour_out = static_cast<int>(rem / 3600LL);
    min_out = static_cast<int>((rem % 3600LL) / 60LL);
    sec_out = static_cast<int>(rem % 60LL);

    const int64_t z = days + 719468LL;
    const int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    const unsigned doe = static_cast<unsigned>(z - era * 146097LL);
    const unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int64_t y = static_cast<int64_t>(yoe) + era * 400LL;
    const unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    const unsigned mp = (5U * doy + 2U) / 153U;
    const unsigned d = doy - (153U * mp + 2U) / 5U + 1U;
    const unsigned m = mp + (mp < 10U ? 3U : static_cast<unsigned>(-9));
    y += (m <= 2U ? 1 : 0);

    year_out = static_cast<int>(y);
    month_out = static_cast<int>(m);
    day_out = static_cast<int>(d);
}

uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32U - n));
}

}  // namespace

// ------------------------------------------------------------------------------------------------
// LockdownPairRecord
// ------------------------------------------------------------------------------------------------

bool LockdownPairRecord::isComplete() const {
    return !host_id.empty() &&
           !system_buid.empty() &&
           !device_public_key_pem.empty() &&
           !device_certificate_pem.empty() &&
           !host_private_key_pem.empty() &&
           !host_certificate_pem.empty() &&
           !root_private_key_pem.empty() &&
           !root_certificate_pem.empty();
}

void LockdownPairRecord::wipe() {
    wipeVec(device_public_key_pem);
    wipeVec(device_certificate_pem);
    wipeVec(host_private_key_pem);
    wipeVec(host_certificate_pem);
    wipeVec(root_private_key_pem);
    wipeVec(root_certificate_pem);
    wipeVec(escrow_bag);
}

PlistValue LockdownPairRecord::toPairRequestDict() const {
    PlistValue d = PlistValue::makeDict();
    d.set("DeviceCertificate", PlistValue::makeData(device_certificate_pem));
    d.set("HostCertificate", PlistValue::makeData(host_certificate_pem));
    d.set("HostID", PlistValue::makeString(host_id));
    d.set("RootCertificate", PlistValue::makeData(root_certificate_pem));
    d.set("SystemBUID", PlistValue::makeString(system_buid));
    return d;
}

// ------------------------------------------------------------------------------------------------
// Helpers
// ------------------------------------------------------------------------------------------------

bool generateUuidUppercase(pairing::RandomSource& rng, std::string& out) {
    uint8_t b[16];
    if (!rng.fill(b, sizeof(b))) {
        return false;
    }
    b[6] = static_cast<uint8_t>((b[6] & 0x0fU) | 0x40U);  // version 4
    b[8] = static_cast<uint8_t>((b[8] & 0x3fU) | 0x80U);  // RFC 4122 variant
    char buf[40];
    std::snprintf(
        buf, sizeof(buf),
        "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
        b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    out = buf;
    return true;
}

void sha1Digest(const uint8_t* data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301U;
    uint32_t h1 = 0xefcdab89U;
    uint32_t h2 = 0x98badcfeU;
    uint32_t h3 = 0x10325476U;
    uint32_t h4 = 0xc3d2e1f0U;

    std::vector<uint8_t> msg;
    if (data != NULL && len > 0U) {
        msg.assign(data, data + len);
    }
    const uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8ULL;
    msg.push_back(0x80U);
    while ((msg.size() % 64U) != 56U) {
        msg.push_back(0x00U);
    }
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xffU));
    }

    for (size_t off = 0U; off < msg.size(); off += 64U) {
        uint32_t w[80];
        for (size_t i = 0U; i < 16U; ++i) {
            const size_t idx = off + i * 4U;
            w[i] = (static_cast<uint32_t>(msg[idx]) << 24) |
                   (static_cast<uint32_t>(msg[idx + 1U]) << 16) |
                   (static_cast<uint32_t>(msg[idx + 2U]) << 8) |
                   static_cast<uint32_t>(msg[idx + 3U]);
        }
        for (size_t i = 16U; i < 80U; ++i) {
            w[i] = rotl32(w[i - 3U] ^ w[i - 8U] ^ w[i - 14U] ^ w[i - 16U], 1U);
        }
        uint32_t a = h0;
        uint32_t b = h1;
        uint32_t c = h2;
        uint32_t d = h3;
        uint32_t e = h4;
        for (size_t i = 0U; i < 80U; ++i) {
            uint32_t f = 0U;
            uint32_t k = 0U;
            if (i < 20U) {
                f = (b & c) | ((~b) & d);
                k = 0x5a827999U;
            } else if (i < 40U) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1U;
            } else if (i < 60U) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdcU;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6U;
            }
            const uint32_t temp = rotl32(a, 5U) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30U);
            b = a;
            a = temp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }

    const uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (size_t i = 0U; i < 5U; ++i) {
        out[i * 4U + 0U] = static_cast<uint8_t>((hs[i] >> 24) & 0xffU);
        out[i * 4U + 1U] = static_cast<uint8_t>((hs[i] >> 16) & 0xffU);
        out[i * 4U + 2U] = static_cast<uint8_t>((hs[i] >> 8) & 0xffU);
        out[i * 4U + 3U] = static_cast<uint8_t>(hs[i] & 0xffU);
    }
}

std::vector<uint8_t> pemEncode(const char* label, const uint8_t* der, size_t der_len) {
    const std::string body = base64Encode(der, der_len, 64U);
    std::string full = std::string("-----BEGIN ") + label + "-----\n" +
                       body + "\n-----END " + label + "-----\n";
    return std::vector<uint8_t>(full.begin(), full.end());
}

bool pemDecode(const uint8_t* pem,
               size_t pem_len,
               const char* label,
               std::vector<uint8_t>& der_out,
               std::string* error_out) {
    der_out.clear();
    if (pem == NULL || pem_len == 0U || label == NULL) {
        setError(error_out, "empty PEM input");
        return false;
    }
    const std::string text(reinterpret_cast<const char*>(pem), pem_len);
    const std::string begin_marker = std::string("-----BEGIN ") + label + "-----";
    const std::string end_marker = std::string("-----END ") + label + "-----";
    const size_t bpos = text.find(begin_marker);
    if (bpos == std::string::npos) {
        setError(error_out, std::string("missing PEM header ") + begin_marker);
        return false;
    }
    const size_t body_start = bpos + begin_marker.size();
    const size_t epos = text.find(end_marker, body_start);
    if (epos == std::string::npos) {
        setError(error_out, std::string("missing PEM footer ") + end_marker);
        return false;
    }
    if (!base64Decode(text.data() + body_start, epos - body_start, der_out) || der_out.empty()) {
        der_out.clear();
        setError(error_out, "invalid base64 in PEM block");
        return false;
    }
    return true;
}

bool extractDevicePkcs1PublicKeyDer(const std::vector<uint8_t>& pem,
                                    std::vector<uint8_t>& pkcs1_der_out,
                                    std::string* error_out) {
    if (!pemDecode(pem.empty() ? NULL : &pem[0], pem.size(),
                   "RSA PUBLIC KEY", pkcs1_der_out, error_out)) {
        return false;
    }
    size_t pos = 0U;
    size_t seq_len = 0U;
    const uint8_t* p = &pkcs1_der_out[0];
    const size_t n = pkcs1_der_out.size();
    if (!readDerHeader(p, n, pos, 0x30U, seq_len) || pos + seq_len != n) {
        pkcs1_der_out.clear();
        setError(error_out, "invalid PKCS#1 RSA public key outer SEQUENCE");
        return false;
    }
    if (!readPositiveDerInteger(p, n, pos) ||
        !readPositiveDerInteger(p, n, pos) ||
        pos != n) {
        pkcs1_der_out.clear();
        setError(error_out, "invalid PKCS#1 RSA public key integers");
        return false;
    }
    return true;
}

void wrapPkcs1PrivateKeyInPkcs8(const std::vector<uint8_t>& pkcs1_priv_der,
                                 std::vector<uint8_t>& pkcs8_der_out) {
    const std::vector<uint8_t> ver = derIntSmall(0U);
    const std::vector<uint8_t> alg = algId(oidRsaEncryption());
    const std::vector<uint8_t> key_oct = derOctetString(pkcs1_priv_der);
    pkcs8_der_out = derSequence(derConcat3(ver, alg, key_oct));
}

std::vector<uint8_t> derCertificateTime(int64_t epoch_sec) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    epochToUtcParts(epoch_sec, y, mo, d, h, mi, s);
    char buf[32];
    if (y <= 2049) {
        std::snprintf(buf, sizeof(buf), "%02d%02d%02d%02d%02d%02dZ",
                      y % 100, mo, d, h, mi, s);
        return derNode(0x17U, reinterpret_cast<const uint8_t*>(buf), std::strlen(buf));
    }
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d%02d%02d%02dZ",
                  y, mo, d, h, mi, s);
    return derNode(0x18U, reinterpret_cast<const uint8_t*>(buf), std::strlen(buf));
}

bool buildLockdownTbsCertificate(const std::vector<uint8_t>& subject_pkcs1_pub_der,
                                 int64_t not_before_epoch_sec,
                                 bool is_ca,
                                 bool include_subject_key_id,
                                 std::vector<uint8_t>& tbs_der_out,
                                 std::string* error_out) {
    tbs_der_out.clear();
    if (subject_pkcs1_pub_der.empty()) {
        setError(error_out, "empty subject RSA public key DER");
        return false;
    }
    const int64_t not_before = (not_before_epoch_sec < kMinimumCertNotBeforeEpochSec)
                                   ? kMinimumCertNotBeforeEpochSec
                                   : not_before_epoch_sec;
    const int64_t not_after = not_before + kCertificateLifetimeSec;

    const std::vector<uint8_t> empty_dn = derSequence(std::vector<uint8_t>());
    const std::vector<uint8_t> version = derExplicit(0, derIntSmall(2U));
    const std::vector<uint8_t> serial = derIntSmall(0U);
    const std::vector<uint8_t> sig_alg = algId(oidSha256WithRsa());
    const std::vector<uint8_t> validity = derSequence(
        derConcat(derCertificateTime(not_before), derCertificateTime(not_after)));
    const std::vector<uint8_t> spki = derSequence(
        derConcat(algId(oidRsaEncryption()), derBitString(subject_pkcs1_pub_der, 0U)));

    std::vector<uint8_t> ext_items;
    if (is_ca) {
        const std::vector<uint8_t> bc_val = derSequence(derBool(true));
        ext_items = buildExtension(oidBasicConstraints(), true, bc_val);
    } else {
        const std::vector<uint8_t> bc_val = derSequence(std::vector<uint8_t>());
        ext_items = buildExtension(oidBasicConstraints(), true, bc_val);
        if (include_subject_key_id) {
            uint8_t sha1[20];
            sha1Digest(&subject_pkcs1_pub_der[0], subject_pkcs1_pub_der.size(), sha1);
            const std::vector<uint8_t> ski_val =
                derOctetString(std::vector<uint8_t>(sha1, sha1 + sizeof(sha1)));
            const std::vector<uint8_t> ski_ext = buildExtension(oidSubjectKeyId(), false, ski_val);
            ext_items.insert(ext_items.end(), ski_ext.begin(), ski_ext.end());
        }
        const uint8_t ku_byte = 0xa0U;  // digitalSignature | keyEncipherment
        const std::vector<uint8_t> ku_val =
            derBitString(std::vector<uint8_t>(1U, ku_byte), 5U);
        const std::vector<uint8_t> ku_ext = buildExtension(oidKeyUsage(), true, ku_val);
        ext_items.insert(ext_items.end(), ku_ext.begin(), ku_ext.end());
    }
    const std::vector<uint8_t> extensions = derExplicit(3, derSequence(ext_items));

    std::vector<uint8_t> tbs_body;
    tbs_body.reserve(256U + spki.size() + extensions.size());
    tbs_body.insert(tbs_body.end(), version.begin(), version.end());
    tbs_body.insert(tbs_body.end(), serial.begin(), serial.end());
    tbs_body.insert(tbs_body.end(), sig_alg.begin(), sig_alg.end());
    tbs_body.insert(tbs_body.end(), empty_dn.begin(), empty_dn.end());
    tbs_body.insert(tbs_body.end(), validity.begin(), validity.end());
    tbs_body.insert(tbs_body.end(), empty_dn.begin(), empty_dn.end());
    tbs_body.insert(tbs_body.end(), spki.begin(), spki.end());
    tbs_body.insert(tbs_body.end(), extensions.begin(), extensions.end());
    tbs_der_out = derSequence(tbs_body);
    return true;
}

void wrapSignedCertificateDer(const std::vector<uint8_t>& tbs_der,
                              const std::vector<uint8_t>& sha256_rsa_sig,
                              std::vector<uint8_t>& cert_der_out) {
    cert_der_out = derSequence(derConcat3(
        tbs_der, algId(oidSha256WithRsa()), derBitString(sha256_rsa_sig, 0U)));
}

}  // namespace lockdown
}  // namespace carplay
