// Unit tests for per-vehicle HWID computation, Ed25519 offline license v2 (with dealer_id
// watermark), mutual binary integrity (`integrity.sig`), and CarPlayDaemon enforcement.

#include "carplay/platform/carplay_daemon.hpp"
#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/vehicle_license.hpp"
#include "test_support.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <string>
#include <vector>

extern "C" {
#include "monocypher-ed25519.h"
}

namespace plat = carplay::platform;

namespace {

std::string makeTempDir(const char* prefix) {
#ifndef _WIN32
    char tmpl[128];
    snprintf(tmpl, sizeof(tmpl), "/tmp/%s_XXXXXX", prefix);
    char* d = mkdtemp(tmpl);
    return d ? std::string(d) : std::string("/tmp/vehicle_license_test_fallback");
#else
    (void)prefix;
    return "build/vehicle_license_tmp";
#endif
}

void removeTempDir(const std::string& dir) {
#ifndef _WIN32
    if (dir.empty()) return;
    std::vector<std::string> args;
    args.push_back("-rf");
    args.push_back(dir);
    std::string out;
    plat::runCommand("rm", args, out, 5000);
#else
    (void)dir;
#endif
}

bool mkdirP(const std::string& dir) {
#ifndef _WIN32
    std::string cur;
    size_t pos = 0U;
    while (pos < dir.size()) {
        const size_t next = dir.find('/', pos);
        const std::string part =
            (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (!part.empty()) {
            cur += "/" + part;
            mkdir(cur.c_str(), 0755);
        }
        if (next == std::string::npos) {
            break;
        }
        pos = next + 1U;
    }
    return true;
#else
    (void)dir;
    return false;
#endif
}

std::string bytesToHex(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(len * 2U, '0');
    for (size_t i = 0U; i < len; ++i) {
        out[i * 2U] = kHex[(data[i] >> 4) & 0x0FU];
        out[i * 2U + 1U] = kHex[data[i] & 0x0FU];
    }
    return out;
}

std::string signLicenseV2Text(const uint8_t secret_key[64],
                              const std::string& hwid_hex,
                              const std::string& license_id,
                              const std::string& dealer_id,
                              const std::string& issued,
                              const std::string& features,
                              bool tamper_sig = false) {
    const std::string payload = std::string(plat::kLicenseHeader) + "\n" +
                                "hwid " + hwid_hex + "\n" +
                                "license_id " + license_id + "\n" +
                                "dealer_id " + dealer_id + "\n" +
                                "issued " + issued + "\n" +
                                "features " + features + "\n";
    uint8_t sig[64];
    crypto_ed25519_sign(sig, secret_key,
                        reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (tamper_sig) {
        sig[0] ^= 0xAAU;
    }
    return payload + "sig " + bytesToHex(sig, sizeof(sig)) + "\n";
}

std::string signIntegrityText(const uint8_t release_secret[64],
                              const std::string& version,
                              const std::string& daemon_sha,
                              const std::string& plugin_sha,
                              bool tamper_sig = false) {
    const std::string payload = std::string(plat::kIntegrityHeader) + "\n" +
                                "version " + version + "\n" +
                                "daemon_sha256 " + daemon_sha + "\n" +
                                "plugin_sha256 " + plugin_sha + "\n";
    uint8_t sig[64];
    crypto_ed25519_sign(sig, release_secret,
                        reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (tamper_sig) {
        sig[3] ^= 0x55U;
    }
    return payload + "sig " + bytesToHex(sig, sizeof(sig)) + "\n";
}

void writeFakeSysfs(const std::string& root,
                    const std::string& cid,
                    const std::string& mac,
                    bool use_serial_fallback = false) {
    mkdirP(root + "/sys/block/mmcblk0/device");
    mkdirP(root + "/sys/class/net/eth0");
    const std::string mmc_file =
        root + "/sys/block/mmcblk0/device/" + (use_serial_fallback ? "serial" : "cid");
    plat::writeFileAtomic(mmc_file, reinterpret_cast<const uint8_t*>(cid.data()), cid.size());
    plat::writeFileAtomic(root + "/sys/class/net/eth0/address",
                          reinterpret_cast<const uint8_t*>(mac.data()), mac.size());
}

}  // namespace

TEST_CASE(hwidNormalizationDeterminismAndRejection) {
    plat::VehicleHardwareFingerprint fp1;
    plat::VehicleHardwareFingerprint fp2;
    std::string err;

    REQUIRE(plat::computeVehicleHwid(
        "  0x110100303038473932108C0CB5BD5400 \n", "00:0A:08:F5:15:99\n", fp1, err));
    REQUIRE(plat::computeVehicleHwid(
        "110100303038473932108c0cb5bd5400", "00-0a-08-f5-15-99", fp2, err));
    CHECK_EQ(fp1.hwid_hex, fp2.hwid_hex);
    CHECK_EQ(fp1.hwid_short, fp2.hwid_short);
    CHECK_EQ(static_cast<size_t>(64U), fp1.hwid_hex.size());
    CHECK_EQ(static_cast<size_t>(19U), fp1.hwid_short.size());

    plat::VehicleHardwareFingerprint fp_other_car;
    REQUIRE(plat::computeVehicleHwid(
        "110100303038473932108c0cb5bd5401", "00:0a:08:f5:15:99", fp_other_car, err));
    CHECK(fp1.hwid_hex != fp_other_car.hwid_hex);

    plat::VehicleHardwareFingerprint bad;
    CHECK(!plat::computeVehicleHwid("00000000", "00:0a:08:f5:15:99", bad, err));
    CHECK(!plat::computeVehicleHwid("8c0cb5bd", "00:00:00:00:00:00", bad, err));
    CHECK(!plat::computeVehicleHwid("8c0cb5bd", "ff:ff:ff:ff:ff:ff", bad, err));
    CHECK(!plat::computeVehicleHwid("not-hex!", "00:0a:08:f5:15:99", bad, err));
}

TEST_CASE(builtInPublicKeysDecodeCleanly) {
    uint8_t lic_pk[32];
    plat::getBuiltInLicensePublicKey(lic_pk);
    CHECK_EQ(std::string("e9b8f99ded16d7e851596ecd9e9e531aa2d59e0c8ee793a4d6cd6beb66bd87dd"),
             bytesToHex(lic_pk, sizeof(lic_pk)));

    uint8_t rel_pk[32];
    plat::getBuiltInReleasePublicKey(rel_pk);
    CHECK_EQ(std::string("9871fe24b4edf1fa280103ab6a7fba090baa5ddbc5d12f08d593397f56b53332"),
             bytesToHex(rel_pk, sizeof(rel_pk)));
}

TEST_CASE(ed25519LicenseV2WatermarkAndTamperRejection) {
    uint8_t seed[32];
    for (size_t i = 0U; i < 32U; ++i) seed[i] = static_cast<uint8_t>(0x40U + i);
    uint8_t secret[64];
    uint8_t pub[32];
    crypto_ed25519_key_pair(secret, pub, seed);

    plat::VehicleHardwareFingerprint car_a;
    plat::VehicleHardwareFingerprint car_b;
    std::string err;
    REQUIRE(plat::computeVehicleHwid("110100303038473932108c0cb5bd5400", "00:0a:08:f5:15:99", car_a, err));
    REQUIRE(plat::computeVehicleHwid("11010030303847393210999999999999", "00:0a:08:11:22:33", car_b, err));

    const std::string valid_lic = signLicenseV2Text(
        secret, car_a.hwid_hex, "LIC-2026-0001", "DLR-ANKARA-07", "2026-11-25", "wired,wireless");

    plat::VehicleLicense parsed;
    CHECK_EQ(static_cast<int>(plat::kLicenseValid),
             static_cast<int>(plat::verifyVehicleLicenseText(valid_lic, car_a.hwid_hex, pub, parsed, err)));
    CHECK_EQ(std::string("LIC-2026-0001"), parsed.license_id);
    CHECK_EQ(std::string("DLR-ANKARA-07"), parsed.dealer_id);
    CHECK(plat::licenseAllowsFeature(parsed, "wired"));
    CHECK(plat::licenseAllowsFeature(parsed, "wireless"));
    CHECK(!plat::licenseAllowsFeature(parsed, "unknown"));

    // Copying Car A's valid license onto Car B MUST fail with kLicenseHwidMismatch.
    CHECK_EQ(static_cast<int>(plat::kLicenseHwidMismatch),
             static_cast<int>(plat::verifyVehicleLicenseText(valid_lic, car_b.hwid_hex, pub, parsed, err)));

    // Tampered signature MUST fail with kLicenseBadSignature.
    const std::string bad_sig = signLicenseV2Text(
        secret, car_a.hwid_hex, "LIC-2026-0001", "DLR-ANKARA-07", "2026-11-25", "all", true);
    CHECK_EQ(static_cast<int>(plat::kLicenseBadSignature),
             static_cast<int>(plat::verifyVehicleLicenseText(bad_sig, car_a.hwid_hex, pub, parsed, err)));

    // Modifying dealer_id watermark MUST fail signature verification.
    std::string tampered_dealer = valid_lic;
    const size_t dpos = tampered_dealer.find("DLR-ANKARA-07");
    REQUIRE(dpos != std::string::npos);
    tampered_dealer.replace(dpos, 13U, "DLR-FAKE00-99");
    CHECK_EQ(static_cast<int>(plat::kLicenseBadSignature),
             static_cast<int>(plat::verifyVehicleLicenseText(tampered_dealer, car_a.hwid_hex, pub, parsed, err)));

    // Editing features field after signing MUST fail with kLicenseBadSignature.
    std::string tampered_feat = signLicenseV2Text(
        secret, car_a.hwid_hex, "LIC-2026-0002", "DLR-ANKARA-07", "2026-11-25", "wired");
    const size_t fpos = tampered_feat.find("features wired");
    REQUIRE(fpos != std::string::npos);
    tampered_feat.replace(fpos, 14U, "features all");
    CHECK_EQ(static_cast<int>(plat::kLicenseBadSignature),
             static_cast<int>(plat::verifyVehicleLicenseText(tampered_feat, car_a.hwid_hex, pub, parsed, err)));
}

TEST_CASE(mutualBinaryIntegrityAndDaemonEnforcement) {
#ifndef _WIN32
    const std::string tmp = makeTempDir("veh_lic");
    const std::string sysfs_a = tmp + "/sysfs_a";
    const std::string sysfs_b = tmp + "/sysfs_b";
    const std::string data_dir = tmp + "/data";
    mkdirP(data_dir);

    writeFakeSysfs(sysfs_a, "110100303038473932108c0cb5bd5400\n", "00:0a:08:f5:15:99\n");
    writeFakeSysfs(sysfs_b, "0x99887766\n", "00:0a:08:aa:bb:cc\n", true);

    plat::VehicleHardwareFingerprint fp_a;
    plat::VehicleHardwareFingerprint fp_b;
    std::string err;
    REQUIRE(plat::readVehicleHardwareFingerprint(sysfs_a, fp_a, err));
    REQUIRE(plat::readVehicleHardwareFingerprint(sysfs_b, fp_b, err));
    CHECK(fp_a.hwid_hex != fp_b.hwid_hex);

    uint8_t lic_seed[32];
    uint8_t rel_seed[32];
    for (size_t i = 0U; i < 32U; ++i) {
        lic_seed[i] = static_cast<uint8_t>(0x70U + i);
        rel_seed[i] = static_cast<uint8_t>(0xA0U + i);
    }
    uint8_t lic_secret[64], lic_pub[32];
    uint8_t rel_secret[64], rel_pub[32];
    crypto_ed25519_key_pair(lic_secret, lic_pub, lic_seed);
    crypto_ed25519_key_pair(rel_secret, rel_pub, rel_seed);

    // Create fake daemon & plugin binaries and sign integrity.sig.
    const std::string fake_daemon = tmp + "/carplayd";
    const std::string fake_plugin = tmp + "/libEntryCarPlay.so";
    const std::string int_path = tmp + "/integrity.sig";
    const std::string daemon_bytes = "FAKE_ARMV7_CARPLAYD_BINARY_V1";
    const std::string plugin_bytes = "FAKE_ARMV7_PLUGIN_SO_V1";
    REQUIRE(plat::writeFileAtomic(fake_daemon, reinterpret_cast<const uint8_t*>(daemon_bytes.data()), daemon_bytes.size()));
    REQUIRE(plat::writeFileAtomic(fake_plugin, reinterpret_cast<const uint8_t*>(plugin_bytes.data()), plugin_bytes.size()));

    std::string daemon_sha, plugin_sha;
    REQUIRE(plat::computeFileSha256Hex(fake_daemon, daemon_sha));
    REQUIRE(plat::computeFileSha256Hex(fake_plugin, plugin_sha));
    const std::string int_text = signIntegrityText(rel_secret, "0.1.0-beta.1", daemon_sha, plugin_sha);
    REQUIRE(plat::writeFileAtomic(int_path, reinterpret_cast<const uint8_t*>(int_text.data()), int_text.size()));

    // Both peer directions verify cleanly.
    CHECK(plat::verifyPeerBinaryIntegrity(int_path, fake_daemon, true, err, rel_pub));
    CHECK(plat::verifyPeerBinaryIntegrity(int_path, fake_plugin, false, err, rel_pub));

    // Write valid v2 license for Car A.
    const std::string lic_path = data_dir + "/license.lic";
    const std::string lic_a = signLicenseV2Text(
        lic_secret, fp_a.hwid_hex, "LIC-TEST-A", "DLR-IST-01", "2026-11-25", "all");
    REQUIRE(plat::writeFileAtomic(
        lic_path, reinterpret_cast<const uint8_t*>(lic_a.data()), lic_a.size()));

    plat::CarPlayDaemonConfig cfg;
    cfg.data_dir = data_dir;
    cfg.bind_loopback_only = true;
    cfg.control_port = 0U;
    cfg.enable_video = false;
    cfg.enable_audio = false;
    cfg.enable_input = false;
    cfg.enable_control = false;
    cfg.enable_volume_pill = false;
    cfg.query_display_from_ilm = false;
    cfg.enforce_license = true;
    cfg.license_sysfs_root = sysfs_a;
    cfg.has_license_pubkey_override = true;
    memcpy(cfg.license_pubkey_override, lic_pub, sizeof(lic_pub));
    cfg.integrity_file = int_path;
    cfg.peer_plugin_path = fake_plugin;
    cfg.has_release_pubkey_override = true;
    memcpy(cfg.release_pubkey_override, rel_pub, sizeof(rel_pub));

    // 1. Valid license + valid integrity -> starts cleanly.
    {
        plat::CarPlayDaemon ok_daemon(cfg);
        REQUIRE(ok_daemon.start());
        CHECK(!ok_daemon.hasStartupFailure());
        ok_daemon.stop();
    }

    // 2. Patch 1 byte in libEntryCarPlay.so -> daemon MUST refuse to start!
    const std::string patched_plugin = "FAKE_ARMV7_PLUGIN_SO_V2";
    REQUIRE(plat::writeFileAtomic(
        fake_plugin, reinterpret_cast<const uint8_t*>(patched_plugin.data()), patched_plugin.size()));
    CHECK(!plat::verifyPeerBinaryIntegrity(int_path, fake_plugin, false, err, rel_pub));
    {
        plat::CarPlayDaemon patched_daemon(cfg);
        CHECK(!patched_daemon.start());
        CHECK(patched_daemon.hasStartupFailure());
    }

    // Restore plugin, patch 1 byte in carplayd -> plugin's check of daemon MUST fail!
    REQUIRE(plat::writeFileAtomic(
        fake_plugin, reinterpret_cast<const uint8_t*>(plugin_bytes.data()), plugin_bytes.size()));
    const std::string patched_daemon_bytes = "FAKE_ARMV7_CARPLAYD_BINARY_X1";
    REQUIRE(plat::writeFileAtomic(
        fake_daemon, reinterpret_cast<const uint8_t*>(patched_daemon_bytes.data()), patched_daemon_bytes.size()));
    CHECK(!plat::verifyPeerBinaryIntegrity(int_path, fake_daemon, true, err, rel_pub));

    // 3. Car B with Car A's valid license + valid integrity -> MUST refuse!
    {
        plat::CarPlayDaemonConfig cfg_b = cfg;
        cfg_b.license_sysfs_root = sysfs_b;
        plat::CarPlayDaemon car_b_daemon(cfg_b);
        CHECK(!car_b_daemon.start());
        CHECK(car_b_daemon.hasStartupFailure());
    }

    removeTempDir(tmp);
#endif
}

TEST_CASE(readFileBoundedHandlesLinuxSysfsPseudoFiles) {
#ifdef __linux__
    std::vector<uint8_t> raw;
    // /sys/class/net/lo/address reports st_size=4096 (st_blocks=0) on Linux while actual read()
    // returns 18 bytes ("00:00:00:00:00:00\n"). Must NOT fail with kFileTooLarge.
    if (plat::pathExists("/sys/class/net/lo/address")) {
        CHECK_EQ(plat::readFileBounded("/sys/class/net/lo/address", 64U, raw), plat::kFileReadOk);
        CHECK(raw.size() >= 17U && raw.size() <= 64U);
    }
#endif
}

TEST_CASE(readVehicleHardwareFingerprintFallsBackToIcec0AndVbr0) {
#ifndef _WIN32
    const std::string tmp = makeTempDir("lic_icec0_");
    REQUIRE(!tmp.empty());
    const std::string sysfs = tmp + "/sysfs_icec0";
    mkdirP(sysfs + "/sys/block/mmcblk0/device");
    mkdirP(sysfs + "/sys/class/net/lo");
    mkdirP(sysfs + "/sys/class/net/icec0");
    mkdirP(sysfs + "/sys/class/net/vbr0");
    const std::string cid = "11010030303847333004fb9c18a6c563\n";
    const std::string lo_mac = "00:00:00:00:00:00\n";
    const std::string icec_mac = "b8:24:10:2e:f9:c6\n";
    REQUIRE(plat::writeFileAtomic(sysfs + "/sys/block/mmcblk0/device/cid",
                                  reinterpret_cast<const uint8_t*>(cid.data()), cid.size()));
    REQUIRE(plat::writeFileAtomic(sysfs + "/sys/class/net/lo/address",
                                  reinterpret_cast<const uint8_t*>(lo_mac.data()), lo_mac.size()));
    REQUIRE(plat::writeFileAtomic(sysfs + "/sys/class/net/icec0/address",
                                  reinterpret_cast<const uint8_t*>(icec_mac.data()), icec_mac.size()));
    REQUIRE(plat::writeFileAtomic(sysfs + "/sys/class/net/vbr0/address",
                                  reinterpret_cast<const uint8_t*>(icec_mac.data()), icec_mac.size()));

    plat::VehicleHardwareFingerprint fp;
    std::string err;
    REQUIRE(plat::readVehicleHardwareFingerprint(sysfs, fp, err));
    CHECK_EQ(fp.mmc_id, "11010030303847333004fb9c18a6c563");
    CHECK_EQ(fp.eth_mac, "b8:24:10:2e:f9:c6");
    CHECK_EQ(fp.hwid_hex.size(), static_cast<size_t>(64U));

    removeTempDir(tmp);
#endif
}

int main() {
    return test_support::runAll("test_vehicle_license");
}
