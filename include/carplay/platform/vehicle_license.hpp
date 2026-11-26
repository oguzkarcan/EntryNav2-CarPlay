// Per-vehicle hardware-bound Ed25519 offline license verifier & mutual binary integrity
// checker for BMW HU_ENTRYNAV2.
//
// Hardware fingerprint (HWID) anchors:
//   * <sysfs_root>/sys/block/mmcblk0/device/cid    (128-bit factory eMMC CID; fallback: serial)
//   * <sysfs_root>/sys/class/net/eth0/address      (factory Alpine ENET Ethernet MAC)
//
// Canonical HWID = SHA-256("entrynav2-carplay-hwid-v1\nmmc=<mmc>\neth=<eth>\n")
//
// License v2 format (/var/local/data/CarPlay/license.lic, signed by license-ed25519.key):
//   entrynav2-carplay license 2
//   hwid <64-lowercase-hex>
//   license_id <alnum-dash-underscore-id>
//   dealer_id <alnum-dash-underscore-watermark>
//   issued <YYYY-MM-DD>
//   features <all|wired|wireless|wired,wireless>
//   sig <128-lowercase-hex-ed25519-signature-over-first-6-lines-with-LF>
//
// Mutual integrity manifest (/opt/carplay/integrity.sig, signed by release-ed25519.key):
//   entrynav2-carplay integrity 1
//   version <semver>
//   daemon_sha256 <64-lowercase-hex>
//   plugin_sha256 <64-lowercase-hex>
//   sig <128-lowercase-hex-ed25519-signature-over-first-4-lines-with-LF>

#ifndef CARPLAY_PLATFORM_VEHICLE_LICENSE_HPP
#define CARPLAY_PLATFORM_VEHICLE_LICENSE_HPP

#include <stddef.h>
#include <stdint.h>

#include <string>

namespace carplay {
namespace platform {

static const char kLicenseHeader[] = "entrynav2-carplay license 2";
static const char kIntegrityHeader[] = "entrynav2-carplay integrity 1";
static const char kLicenseFileName[] = "license.lic";
static const char kIntegrityFileName[] = "integrity.sig";
static const size_t kLicenseMaxBytes = 4096U;
static const size_t kIntegrityMaxBinaryBytes = 16U * 1024U * 1024U;
static const int kLicenseExitDenied = 77;

enum LicenseVerifyResult {
    kLicenseValid = 0,
    kLicenseMissingFile = 1,
    kLicenseParseError = 2,
    kLicenseBadSignature = 3,
    kLicenseHwidUnavailable = 4,
    kLicenseHwidMismatch = 5,
    kLicenseIntegrityFailed = 6
};

struct VehicleHardwareFingerprint {
    std::string mmc_id;
    std::string eth_mac;
    std::string hwid_hex;
    std::string hwid_short;
};

struct VehicleLicense {
    std::string hwid_hex;
    std::string license_id;
    std::string dealer_id;
    std::string issued;
    std::string features;
    std::string signed_payload;
    uint8_t signature[64];

    VehicleLicense();
};

struct BinaryIntegrityManifest {
    std::string version;
    std::string daemon_sha256;
    std::string plugin_sha256;
    std::string signed_payload;
    uint8_t signature[64];

    BinaryIntegrityManifest();
};

/// Returns true when this binary was compiled with `-DCARPLAY_ENFORCE_LICENSE=1`.
bool isLicenseEnforcementCompiledIn();

/// Returns true when this binary was compiled with `-DCARPLAY_COMMERCIAL_LOCK=1`.
bool isCommercialLockCompiledIn();

/// Returns a short status label for a LicenseVerifyResult.
const char* licenseVerifyResultName(LicenseVerifyResult result);

/// Decodes the built-in Ed25519 license verification public key (32 bytes).
void getBuiltInLicensePublicKey(uint8_t pubkey_out[32]);

/// Decodes the built-in Ed25519 release/integrity verification public key (32 bytes).
void getBuiltInReleasePublicKey(uint8_t pubkey_out[32]);

/// Computes lowercase SHA-256 hex digest of a file on disk (bounded to `kIntegrityMaxBinaryBytes`).
bool computeFileSha256Hex(const std::string& path, std::string& sha256_hex_out);

/// Normalizes and validates raw eMMC ID and Ethernet MAC and computes the canonical HWID.
bool computeVehicleHwid(const std::string& mmc_id_raw,
                        const std::string& eth_mac_raw,
                        VehicleHardwareFingerprint& out,
                        std::string& error_out);

/// Reads the live HU_ENTRYNAV2 hardware identifiers under `sysfs_root` ("" for real "/sys").
bool readVehicleHardwareFingerprint(const std::string& sysfs_root,
                                    VehicleHardwareFingerprint& out,
                                    std::string& error_out);

/// Parses a `license.lic` v2 text payload without verifying its cryptographic signature.
bool parseVehicleLicense(const std::string& text,
                         VehicleLicense& out,
                         std::string& error_out);

/// Verifies `license_text` against `live_hwid_hex` using `pubkey` (32-byte Ed25519 public key).
LicenseVerifyResult verifyVehicleLicenseText(const std::string& license_text,
                                             const std::string& live_hwid_hex,
                                             const uint8_t pubkey[32],
                                             VehicleLicense& out,
                                             std::string& error_out);

/// End-to-end verification: reads live HWID from `sysfs_root`, loads `license_path`,
/// checks the Ed25519 signature (built-in key unless `pubkey_override != NULL`), and matches HWID.
LicenseVerifyResult verifyVehicleLicenseFile(const std::string& license_path,
                                             const std::string& sysfs_root,
                                             VehicleLicense& out,
                                             std::string& error_out,
                                             const uint8_t* pubkey_override = NULL);

/// Parses an `integrity.sig` manifest without verifying its Ed25519 signature.
bool parseIntegrityManifest(const std::string& text,
                            BinaryIntegrityManifest& out,
                            std::string& error_out);

/// Verifies `integrity_path` (Ed25519 signed by release key) and checks that `peer_binary_path`
/// matches the signed `daemon_sha256` (if `peer_is_daemon`) or `plugin_sha256`.
bool verifyPeerBinaryIntegrity(const std::string& integrity_path,
                               const std::string& peer_binary_path,
                               bool peer_is_daemon,
                               std::string& error_out,
                               const uint8_t* release_pubkey_override = NULL);

/// Returns true if `lic.features` grants `feature` ("wired", "wireless", etc.) or "all".
bool licenseAllowsFeature(const VehicleLicense& lic, const char* feature);

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_VEHICLE_LICENSE_HPP
