// Per-vehicle hardware-bound Ed25519 offline license verifier & mutual binary integrity checker.

#include "carplay/platform/vehicle_license.hpp"

#include <stdio.h>
#include <string.h>

#include <sstream>
#include <vector>

#include "carplay/airplay_crypto.hpp"
#include "carplay/platform/file_util.hpp"

namespace carplay {
namespace platform {

namespace {

#if defined(CARPLAY_COMMERCIAL_LOCK) && (CARPLAY_COMMERCIAL_LOCK != 0)
#define CARPLAY_LIC_ERR(code_str, detail_str) (code_str)
#else
#define CARPLAY_LIC_ERR(code_str, detail_str) (detail_str)
#endif

// Masked official Ed25519 license verification public key (32 bytes).
// Private seed is stored strictly offline on the licensing server.
static const uint8_t kMaskedLicensePubKey[32] = {
    0xB3U, 0xC7U, 0x5DU, 0x54U, 0x03U, 0x05U, 0xEFU, 0xB5U,
    0xD3U, 0xFEU, 0xA2U, 0x3CU, 0x88U, 0xA5U, 0x33U, 0x9FU,
    0x08U, 0x1AU, 0x6AU, 0x15U, 0xB0U, 0x84U, 0x1BU, 0x09U,
    0x04U, 0x3AU, 0x77U, 0xAAU, 0x00U, 0x36U, 0x37U, 0x08U
};

// Masked official Ed25519 release/integrity verification public key (32 bytes).
// Private seed is stored strictly offline outside this repository and server.
static const uint8_t kMaskedReleasePubKey[32] = {
    0x3BU, 0xA9U, 0xF3U, 0x66U, 0xC3U, 0x41U, 0x10U, 0xECU,
    0x63U, 0x81U, 0xB6U, 0x41U, 0x75U, 0x2BU, 0x33U, 0xB7U,
    0xF8U, 0x82U, 0x00U, 0x49U, 0x02U, 0x2DU, 0x1EU, 0x6EU,
    0x4EU, 0x43U, 0x3CU, 0x45U, 0x39U, 0x11U, 0xEAU, 0x3CU
};

char toLowerAscii(char c) {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

char toUpperAscii(char c) {
    if (c >= 'a' && c <= 'z') {
        return static_cast<char>(c - 'a' + 'A');
    }
    return c;
}

bool isHexChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int hexNibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

std::string trimAscii(const std::string& in) {
    size_t start = 0U;
    while (start < in.size() &&
           (in[start] == ' ' || in[start] == '\t' || in[start] == '\r' || in[start] == '\n')) {
        ++start;
    }
    size_t end = in.size();
    while (end > start &&
           (in[end - 1U] == ' ' || in[end - 1U] == '\t' || in[end - 1U] == '\r' ||
            in[end - 1U] == '\n')) {
        --end;
    }
    return in.substr(start, end - start);
}

bool normalizeMmcId(const std::string& raw, std::string& out) {
    std::string s = trimAscii(raw);
    if (s.size() >= 2U && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s = s.substr(2U);
    }
    if (s.size() < 4U || s.size() > 64U) {
        return false;
    }
    bool all_zero = true;
    std::string norm;
    norm.reserve(s.size());
    for (size_t i = 0U; i < s.size(); ++i) {
        if (!isHexChar(s[i])) {
            return false;
        }
        const char lc = toLowerAscii(s[i]);
        if (lc != '0') {
            all_zero = false;
        }
        norm.push_back(lc);
    }
    if (all_zero) {
        return false;
    }
    out = norm;
    return true;
}

bool normalizeMacAddress(const std::string& raw, std::string& out) {
    const std::string s = trimAscii(raw);
    if (s.size() != 17U) {
        return false;
    }
    std::string norm(17U, ':');
    bool all_zero = true;
    bool all_ff = true;
    for (size_t i = 0U; i < 6U; ++i) {
        const size_t base = i * 3U;
        if (!isHexChar(s[base]) || !isHexChar(s[base + 1U])) {
            return false;
        }
        if (i < 5U && s[base + 2U] != ':' && s[base + 2U] != '-') {
            return false;
        }
        const char h0 = toLowerAscii(s[base]);
        const char h1 = toLowerAscii(s[base + 1U]);
        norm[base] = h0;
        norm[base + 1U] = h1;
        if (h0 != '0' || h1 != '0') {
            all_zero = false;
        }
        if (h0 != 'f' || h1 != 'f') {
            all_ff = false;
        }
    }
    if (all_zero || all_ff) {
        return false;
    }
    out = norm;
    return true;
}

bool parseExactHexBytes(const std::string& hex, uint8_t* out, size_t byte_count) {
    if (hex.size() != byte_count * 2U) {
        return false;
    }
    for (size_t i = 0U; i < byte_count; ++i) {
        const int hi = hexNibble(hex[i * 2U]);
        const int lo = hexNibble(hex[i * 2U + 1U]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

bool isLowerHex64(const std::string& s) {
    if (s.size() != 64U) {
        return false;
    }
    for (size_t i = 0U; i < 64U; ++i) {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool isValidToken(const std::string& s, size_t max_len, bool allow_comma) {
    if (s.empty() || s.size() > max_len) {
        return false;
    }
    for (size_t i = 0U; i < s.size(); ++i) {
        const char c = s[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                        (allow_comma && c == ',');
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool constantTimeEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0U;
    for (size_t i = 0U; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0U;
}

std::string sha256LowerHexBytes(const uint8_t* data, size_t len) {
    uint8_t digest[crypto::kSha256Bytes];
    static const uint8_t kEmpty = 0U;
    crypto::sha256((data != NULL && len > 0U) ? data : &kEmpty, len, digest);
    static const char kHex[] = "0123456789abcdef";
    std::string out(64U, '0');
    for (size_t i = 0U; i < 32U; ++i) {
        out[i * 2U] = kHex[(digest[i] >> 4) & 0x0FU];
        out[i * 2U + 1U] = kHex[digest[i] & 0x0FU];
    }
    return out;
}

std::string sha256LowerHex(const std::string& input) {
    return sha256LowerHexBytes(
        input.empty() ? NULL : reinterpret_cast<const uint8_t*>(input.data()),
        input.size());
}

std::string formatShortHwid(const std::string& hwid_hex) {
    if (hwid_hex.size() < 16U) {
        return std::string();
    }
    std::string s;
    s.reserve(19U);
    for (size_t i = 0U; i < 16U; ++i) {
        if (i > 0U && (i % 4U) == 0U) {
            s.push_back('-');
        }
        s.push_back(toUpperAscii(hwid_hex[i]));
    }
    return s;
}

bool readSysfsText(const std::string& path, std::string& out) {
    std::vector<uint8_t> raw;
    if (readFileBounded(path, 256U, raw) != kFileReadOk || raw.empty()) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(&raw[0]), raw.size());
    return true;
}

std::string stripTrailingCr(const std::string& line) {
    if (!line.empty() && line[line.size() - 1U] == '\r') {
        return line.substr(0U, line.size() - 1U);
    }
    return line;
}

}  // namespace

VehicleLicense::VehicleLicense()
    : hwid_hex(), license_id(), dealer_id(), issued(), features(), signed_payload() {
    memset(signature, 0, sizeof(signature));
}

BinaryIntegrityManifest::BinaryIntegrityManifest()
    : version(), daemon_sha256(), plugin_sha256(), signed_payload() {
    memset(signature, 0, sizeof(signature));
}

bool isLicenseEnforcementCompiledIn() {
#if defined(CARPLAY_ENFORCE_LICENSE) && (CARPLAY_ENFORCE_LICENSE != 0)
    return true;
#else
    return false;
#endif
}

bool isCommercialLockCompiledIn() {
#if defined(CARPLAY_COMMERCIAL_LOCK) && (CARPLAY_COMMERCIAL_LOCK != 0)
    return true;
#else
    return false;
#endif
}

const char* licenseVerifyResultName(LicenseVerifyResult result) {
#if defined(CARPLAY_COMMERCIAL_LOCK) && (CARPLAY_COMMERCIAL_LOCK != 0)
    switch (result) {
        case kLicenseValid:           return "ok";
        case kLicenseMissingFile:     return "e1";
        case kLicenseParseError:      return "e2";
        case kLicenseBadSignature:    return "e3";
        case kLicenseHwidUnavailable: return "e4";
        case kLicenseHwidMismatch:    return "e5";
        case kLicenseIntegrityFailed: return "e6";
    }
    return "e0";
#else
    switch (result) {
        case kLicenseValid:
            return "valid";
        case kLicenseMissingFile:
            return "missing_file";
        case kLicenseParseError:
            return "parse_error";
        case kLicenseBadSignature:
            return "bad_signature";
        case kLicenseHwidUnavailable:
            return "hwid_unavailable";
        case kLicenseHwidMismatch:
            return "hwid_mismatch";
        case kLicenseIntegrityFailed:
            return "integrity_failed";
    }
    return "unknown";
#endif
}

void getBuiltInLicensePublicKey(uint8_t pubkey_out[32]) {
    for (size_t i = 0U; i < 32U; ++i) {
        const uint8_t mask = static_cast<uint8_t>((i * 37U + 0x5AU) & 0xFFU);
        pubkey_out[i] = static_cast<uint8_t>(kMaskedLicensePubKey[i] ^ mask);
    }
}

void getBuiltInReleasePublicKey(uint8_t pubkey_out[32]) {
    for (size_t i = 0U; i < 32U; ++i) {
        const uint8_t mask = static_cast<uint8_t>((i * 53U + 0xA3U) & 0xFFU);
        pubkey_out[i] = static_cast<uint8_t>(kMaskedReleasePubKey[i] ^ mask);
    }
}

bool computeFileSha256Hex(const std::string& path, std::string& sha256_hex_out) {
    sha256_hex_out.clear();
    std::vector<uint8_t> raw;
    if (readFileBounded(path, kIntegrityMaxBinaryBytes, raw) != kFileReadOk || raw.empty()) {
        return false;
    }
    sha256_hex_out = sha256LowerHexBytes(&raw[0], raw.size());
    return true;
}

bool computeVehicleHwid(const std::string& mmc_id_raw,
                        const std::string& eth_mac_raw,
                        VehicleHardwareFingerprint& out,
                        std::string& error_out) {
    out = VehicleHardwareFingerprint();
    error_out.clear();

    std::string mmc_norm;
    if (!normalizeMmcId(mmc_id_raw, mmc_norm)) {
        error_out = CARPLAY_LIC_ERR("h1", "invalid or empty eMMC CID/serial");
        return false;
    }
    std::string eth_norm;
    if (!normalizeMacAddress(eth_mac_raw, eth_norm)) {
        error_out = CARPLAY_LIC_ERR("h2", "invalid or empty eth0 MAC address");
        return false;
    }

    const std::string canonical =
        "entrynav2-carplay-hwid-v1\nmmc=" + mmc_norm + "\neth=" + eth_norm + "\n";
    out.mmc_id = mmc_norm;
    out.eth_mac = eth_norm;
    out.hwid_hex = sha256LowerHex(canonical);
    out.hwid_short = formatShortHwid(out.hwid_hex);
    return true;
}

bool readVehicleHardwareFingerprint(const std::string& sysfs_root,
                                    VehicleHardwareFingerprint& out,
                                    std::string& error_out) {
    out = VehicleHardwareFingerprint();
    error_out.clear();

    std::string root = sysfs_root;
    while (!root.empty() && root[root.size() - 1U] == '/') {
        root.erase(root.size() - 1U);
    }

    std::string mmc_raw;
    if (!readSysfsText(root + "/sys/block/mmcblk0/device/cid", mmc_raw)) {
        if (!readSysfsText(root + "/sys/block/mmcblk0/device/serial", mmc_raw)) {
            error_out = CARPLAY_LIC_ERR("h3", "cannot read /sys/block/mmcblk0/device/cid or serial");
            return false;
        }
    }

    static const char* const kNetIfaces[] = {"eth0", "icec0", "vbr0", "eth1"};
    std::string eth_raw;
    bool eth_ok = false;
    for (size_t i = 0U; i < sizeof(kNetIfaces) / sizeof(kNetIfaces[0]); ++i) {
        std::string cand;
        std::string norm;
        if (readSysfsText(root + "/sys/class/net/" + kNetIfaces[i] + "/address", cand) &&
            normalizeMacAddress(cand, norm)) {
            eth_raw = cand;
            eth_ok = true;
            break;
        }
    }
    if (!eth_ok) {
        error_out = CARPLAY_LIC_ERR("h4", "cannot read Ethernet MAC from /sys/class/net/{eth0,icec0,vbr0,eth1}/address");
        return false;
    }

    return computeVehicleHwid(mmc_raw, eth_raw, out, error_out);
}

bool parseVehicleLicense(const std::string& text,
                         VehicleLicense& out,
                         std::string& error_out) {
    out = VehicleLicense();
    error_out.clear();

    if (text.empty() || text.size() > kLicenseMaxBytes) {
        error_out = CARPLAY_LIC_ERR("p1", "license file empty or exceeds size limit");
        return false;
    }

    std::istringstream iss(text);
    std::string raw_line;
    std::vector<std::string> lines;
    while (std::getline(iss, raw_line)) {
        const std::string line = stripTrailingCr(raw_line);
        if (line.empty()) {
            continue;
        }
        lines.push_back(line);
    }

    if (lines.size() != 7U) {
        error_out = CARPLAY_LIC_ERR("p2", "license must contain exactly 7 non-empty lines");
        return false;
    }
    if (lines[0] != kLicenseHeader) {
        error_out = CARPLAY_LIC_ERR("p3", "license header mismatch");
        return false;
    }
    if (lines[1].compare(0U, 5U, "hwid ") != 0) {
        error_out = CARPLAY_LIC_ERR("p4", "missing hwid field");
        return false;
    }
    const std::string hwid = lines[1].substr(5U);
    if (!isLowerHex64(hwid)) {
        error_out = CARPLAY_LIC_ERR("p5", "invalid hwid hex");
        return false;
    }

    if (lines[2].compare(0U, 11U, "license_id ") != 0) {
        error_out = CARPLAY_LIC_ERR("p6", "missing license_id field");
        return false;
    }
    const std::string lic_id = lines[2].substr(11U);
    if (!isValidToken(lic_id, 64U, false)) {
        error_out = CARPLAY_LIC_ERR("p7", "invalid license_id");
        return false;
    }

    if (lines[3].compare(0U, 10U, "dealer_id ") != 0) {
        error_out = CARPLAY_LIC_ERR("p8", "missing dealer_id field");
        return false;
    }
    const std::string dealer_id = lines[3].substr(10U);
    if (!isValidToken(dealer_id, 64U, false)) {
        error_out = CARPLAY_LIC_ERR("p9", "invalid dealer_id");
        return false;
    }

    if (lines[4].compare(0U, 7U, "issued ") != 0) {
        error_out = CARPLAY_LIC_ERR("p10", "missing issued field");
        return false;
    }
    const std::string issued = lines[4].substr(7U);
    if (!isValidToken(issued, 32U, false)) {
        error_out = CARPLAY_LIC_ERR("p11", "invalid issued date");
        return false;
    }

    if (lines[5].compare(0U, 9U, "features ") != 0) {
        error_out = CARPLAY_LIC_ERR("p12", "missing features field");
        return false;
    }
    const std::string features = lines[5].substr(9U);
    if (!isValidToken(features, 64U, true)) {
        error_out = CARPLAY_LIC_ERR("p13", "invalid features list");
        return false;
    }

    if (lines[6].compare(0U, 4U, "sig ") != 0) {
        error_out = CARPLAY_LIC_ERR("p14", "missing sig field");
        return false;
    }
    const std::string sig_hex = lines[6].substr(4U);
    uint8_t sig_bytes[64];
    if (!parseExactHexBytes(sig_hex, sig_bytes, sizeof(sig_bytes))) {
        error_out = CARPLAY_LIC_ERR("p15", "invalid Ed25519 signature hex");
        return false;
    }

    out.hwid_hex = hwid;
    out.license_id = lic_id;
    out.dealer_id = dealer_id;
    out.issued = issued;
    out.features = features;
    out.signed_payload = lines[0] + "\n" + lines[1] + "\n" + lines[2] + "\n" +
                         lines[3] + "\n" + lines[4] + "\n" + lines[5] + "\n";
    memcpy(out.signature, sig_bytes, sizeof(out.signature));
    return true;
}

LicenseVerifyResult verifyVehicleLicenseText(const std::string& license_text,
                                             const std::string& live_hwid_hex,
                                             const uint8_t pubkey[32],
                                             VehicleLicense& out,
                                             std::string& error_out) {
    out = VehicleLicense();
    error_out.clear();

    if (!isLowerHex64(live_hwid_hex)) {
        error_out = CARPLAY_LIC_ERR("v1", "invalid live HWID");
        return kLicenseHwidUnavailable;
    }
    if (!parseVehicleLicense(license_text, out, error_out)) {
        return kLicenseParseError;
    }
    if (!crypto::ed25519Verify(
            pubkey,
            reinterpret_cast<const uint8_t*>(out.signed_payload.data()),
            out.signed_payload.size(),
            out.signature)) {
        error_out = CARPLAY_LIC_ERR("v2", "Ed25519 license signature verification failed");
        return kLicenseBadSignature;
    }
    if (!constantTimeEquals(out.hwid_hex, live_hwid_hex)) {
        error_out = CARPLAY_LIC_ERR("v3", "license is bound to a different head unit (HWID mismatch)");
        return kLicenseHwidMismatch;
    }
    return kLicenseValid;
}

LicenseVerifyResult verifyVehicleLicenseFile(const std::string& license_path,
                                             const std::string& sysfs_root,
                                             VehicleLicense& out,
                                             std::string& error_out,
                                             const uint8_t* pubkey_override) {
    out = VehicleLicense();
    error_out.clear();

    VehicleHardwareFingerprint fp;
    if (!readVehicleHardwareFingerprint(sysfs_root, fp, error_out)) {
        return kLicenseHwidUnavailable;
    }

    std::vector<uint8_t> raw;
    if (readFileBounded(license_path, kLicenseMaxBytes, raw) != kFileReadOk || raw.empty()) {
        error_out = CARPLAY_LIC_ERR("v4", "missing or unreadable license file: " + license_path);
        return kLicenseMissingFile;
    }

    uint8_t pubkey[32];
    if (pubkey_override != NULL) {
        memcpy(pubkey, pubkey_override, sizeof(pubkey));
    } else {
        getBuiltInLicensePublicKey(pubkey);
    }

    const std::string text(reinterpret_cast<const char*>(&raw[0]), raw.size());
    return verifyVehicleLicenseText(text, fp.hwid_hex, pubkey, out, error_out);
}

bool parseIntegrityManifest(const std::string& text,
                            BinaryIntegrityManifest& out,
                            std::string& error_out) {
    out = BinaryIntegrityManifest();
    error_out.clear();

    if (text.empty() || text.size() > kLicenseMaxBytes) {
        error_out = CARPLAY_LIC_ERR("i1", "integrity manifest empty or too large");
        return false;
    }

    std::istringstream iss(text);
    std::string raw_line;
    std::vector<std::string> lines;
    while (std::getline(iss, raw_line)) {
        const std::string line = stripTrailingCr(raw_line);
        if (line.empty()) {
            continue;
        }
        lines.push_back(line);
    }

    if (lines.size() != 5U) {
        error_out = CARPLAY_LIC_ERR("i2", "integrity manifest must contain 5 non-empty lines");
        return false;
    }
    if (lines[0] != kIntegrityHeader) {
        error_out = CARPLAY_LIC_ERR("i3", "integrity manifest header mismatch");
        return false;
    }
    if (lines[1].compare(0U, 8U, "version ") != 0) {
        error_out = CARPLAY_LIC_ERR("i4", "missing version in integrity manifest");
        return false;
    }
    const std::string ver = lines[1].substr(8U);
    if (!isValidToken(ver, 64U, false)) {
        error_out = CARPLAY_LIC_ERR("i5", "invalid version in integrity manifest");
        return false;
    }
    if (lines[2].compare(0U, 14U, "daemon_sha256 ") != 0) {
        error_out = CARPLAY_LIC_ERR("i6", "missing daemon_sha256 in integrity manifest");
        return false;
    }
    const std::string dsha = lines[2].substr(14U);
    if (!isLowerHex64(dsha)) {
        error_out = CARPLAY_LIC_ERR("i7", "invalid daemon_sha256 hex");
        return false;
    }
    if (lines[3].compare(0U, 14U, "plugin_sha256 ") != 0) {
        error_out = CARPLAY_LIC_ERR("i8", "missing plugin_sha256 in integrity manifest");
        return false;
    }
    const std::string psha = lines[3].substr(14U);
    if (!isLowerHex64(psha)) {
        error_out = CARPLAY_LIC_ERR("i9", "invalid plugin_sha256 hex");
        return false;
    }
    if (lines[4].compare(0U, 4U, "sig ") != 0) {
        error_out = CARPLAY_LIC_ERR("i10", "missing sig in integrity manifest");
        return false;
    }
    uint8_t sig_bytes[64];
    if (!parseExactHexBytes(lines[4].substr(4U), sig_bytes, sizeof(sig_bytes))) {
        error_out = CARPLAY_LIC_ERR("i11", "invalid signature hex in integrity manifest");
        return false;
    }

    out.version = ver;
    out.daemon_sha256 = dsha;
    out.plugin_sha256 = psha;
    out.signed_payload = lines[0] + "\n" + lines[1] + "\n" + lines[2] + "\n" + lines[3] + "\n";
    memcpy(out.signature, sig_bytes, sizeof(out.signature));
    return true;
}

bool verifyPeerBinaryIntegrity(const std::string& integrity_path,
                               const std::string& peer_binary_path,
                               bool peer_is_daemon,
                               std::string& error_out,
                               const uint8_t* release_pubkey_override) {
    error_out.clear();
    std::vector<uint8_t> raw;
    if (readFileBounded(integrity_path, kLicenseMaxBytes, raw) != kFileReadOk || raw.empty()) {
        error_out = CARPLAY_LIC_ERR("i12", "missing or unreadable integrity file: " + integrity_path);
        return false;
    }

    BinaryIntegrityManifest mf;
    const std::string text(reinterpret_cast<const char*>(&raw[0]), raw.size());
    if (!parseIntegrityManifest(text, mf, error_out)) {
        return false;
    }

    uint8_t pubkey[32];
    if (release_pubkey_override != NULL) {
        memcpy(pubkey, release_pubkey_override, sizeof(pubkey));
    } else {
        getBuiltInReleasePublicKey(pubkey);
    }

    if (!crypto::ed25519Verify(
            pubkey,
            reinterpret_cast<const uint8_t*>(mf.signed_payload.data()),
            mf.signed_payload.size(),
            mf.signature)) {
        error_out = CARPLAY_LIC_ERR("i13", "integrity manifest Ed25519 signature verification failed");
        return false;
    }

    std::string actual_sha;
    if (!computeFileSha256Hex(peer_binary_path, actual_sha)) {
        error_out = CARPLAY_LIC_ERR("i14", "cannot read peer binary for integrity check: " + peer_binary_path);
        return false;
    }

    const std::string& expected = peer_is_daemon ? mf.daemon_sha256 : mf.plugin_sha256;
    if (!constantTimeEquals(actual_sha, expected)) {
        error_out = CARPLAY_LIC_ERR("i15", "peer binary SHA-256 mismatch (tampered binary)");
        return false;
    }
    return true;
}

bool licenseAllowsFeature(const VehicleLicense& lic, const char* feature) {
    if (feature == NULL || *feature == '\0' || lic.features.empty()) {
        return false;
    }
    const std::string want(feature);
    size_t pos = 0U;
    while (pos <= lic.features.size()) {
        const size_t comma = lic.features.find(',', pos);
        const std::string tok = (comma == std::string::npos)
                                    ? lic.features.substr(pos)
                                    : lic.features.substr(pos, comma - pos);
        if (tok == "all" || tok == want) {
            return true;
        }
        if (comma == std::string::npos) {
            break;
        }
        pos = comma + 1U;
    }
    return false;
}

}  // namespace platform
}  // namespace carplay
