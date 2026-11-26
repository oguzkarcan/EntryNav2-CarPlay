// Unit tests for signed USB update verifier, atomic swap/recovery, and 2-press UpdateFlow.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/airplay_crypto.hpp"
#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/update_flow.hpp"
#include "carplay/platform/usb_update.hpp"
#include "test_support.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    return d ? std::string(d) : std::string("/tmp/usb_update_test_fallback");
#else
    (void)prefix;
    return "build/usb_update_tmp";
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

void appendUstarEntry(std::string& tar,
                      const std::string& name,
                      const std::string& data,
                      bool is_dir,
                      unsigned mode) {
    char hdr[512];
    memset(hdr, 0, sizeof(hdr));
    snprintf(hdr, 100, "%s", name.c_str());
    snprintf(hdr + 100, 8, "%07o", mode);
    snprintf(hdr + 108, 8, "%07o", 0U);
    snprintf(hdr + 116, 8, "%07o", 0U);
    snprintf(hdr + 124, 12, "%011o",
             static_cast<unsigned>(is_dir ? 0U : (data.size() & 0x3FFFFFFFU)));
    snprintf(hdr + 136, 12, "%011o", 0U);
    memset(hdr + 148, ' ', 8);
    hdr[156] = is_dir ? '5' : '0';
    memcpy(hdr + 257, "ustar", 6);
    memcpy(hdr + 263, "00", 2);
    unsigned sum = 0U;
    for (size_t i = 0; i < 512U; ++i) {
        sum += static_cast<unsigned char>(hdr[i]);
    }
    snprintf(hdr + 148, 7, "%06o", sum);
    hdr[155] = ' ';
    tar.append(hdr, 512U);
    if (!is_dir && !data.empty()) {
        tar.append(data);
        const size_t pad = (512U - (data.size() % 512U)) % 512U;
        tar.append(pad, '\0');
    }
}

std::string makeFakeArm32Elf(bool shared_lib, const char* interp) {
    // Minimal valid ARM32 little-endian EABI5 ELF with 1 PT_INTERP program header (for exec).
    std::string elf(256U, '\0');
    elf[0] = 0x7f;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 1;  // ELFCLASS32
    elf[5] = 1;  // ELFDATA2LSB
    elf[6] = 1;  // EV_CURRENT
    // e_type (offset 16): ET_EXEC=2, ET_DYN=3
    elf[16] = shared_lib ? 3 : 2;
    // e_machine (offset 18): EM_ARM=40
    elf[18] = 40;
    // e_version (offset 20): 1
    elf[20] = 1;
    // e_phoff (offset 28): 52
    elf[28] = 52;
    // e_flags (offset 36): EF_ARM_EABI_VER5 = 0x05000000
    elf[39] = 0x05;
    // e_ehsize (offset 40): 52
    elf[40] = 52;
    // e_phentsize (offset 42): 32
    elf[42] = 32;
    // e_phnum (offset 44): always 1 program header (PT_INTERP for exec, PT_LOAD for .so).
    elf[44] = 1;

    if (!shared_lib && interp != NULL) {
        const size_t str_off = 128U;
        const size_t str_len = strlen(interp) + 1U;
        // PT_INTERP = 3 at offset 52
        elf[52] = 3;
        // p_offset = 128 at offset 56
        elf[56] = static_cast<char>(str_off);
        // p_filesz at offset 68
        elf[68] = static_cast<char>(str_len);
        memcpy(&elf[str_off], interp, str_len);
    } else {
        // PT_LOAD = 1 at offset 52, p_offset = 0, p_filesz = 64
        elf[52] = 1;
        elf[68] = 64;
    }
    return elf;
}

std::string buildSignedTestArchive(const std::string& version,
                                   const uint8_t secret_key[64],
                                   const std::string& bin_bytes,
                                   const std::string& so_bytes,
                                   const std::string& xml_bytes,
                                   bool tamper_sig = false) {
    const std::string root = "entrynav2-carplay-" + version;
    std::string manifest;
    manifest += "entrynav2-carplay update 1\n";
    manifest += "version " + version + "\n";

    char line[256];
    snprintf(line, sizeof(line), "file 0755 %lu %s opt/carplay/carplayd\n",
             static_cast<unsigned long>(bin_bytes.size()),
             plat::computeSha256Hex(bin_bytes.data(), bin_bytes.size()).c_str());
    manifest += line;
    snprintf(line, sizeof(line), "file 0755 %lu %s opt/hmi/data/ro/Plugins/EntryCarPlay/libEntryCarPlay.so\n",
             static_cast<unsigned long>(so_bytes.size()),
             plat::computeSha256Hex(so_bytes.data(), so_bytes.size()).c_str());
    manifest += line;
    snprintf(line, sizeof(line), "file 0644 %lu %s opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml\n",
             static_cast<unsigned long>(xml_bytes.size()),
             plat::computeSha256Hex(xml_bytes.data(), xml_bytes.size()).c_str());
    manifest += line;

    uint8_t sig[64];
    crypto_ed25519_sign(sig, secret_key,
                        reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size());
    if (tamper_sig) {
        sig[0] ^= 0xFFU;
    }

    std::string tar;
    appendUstarEntry(tar, root + "/", "", true, 0755U);
    appendUstarEntry(tar, root + "/UPDATE", manifest, false, 0644U);
    appendUstarEntry(tar, root + "/UPDATE.sig",
                     std::string(reinterpret_cast<const char*>(sig), sizeof(sig)), false, 0644U);
    appendUstarEntry(tar, root + "/opt/carplay/carplayd", bin_bytes, false, 0755U);
    appendUstarEntry(tar, root + "/opt/hmi/data/ro/Plugins/EntryCarPlay/libEntryCarPlay.so",
                     so_bytes, false, 0644U);
    appendUstarEntry(tar, root + "/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml",
                     xml_bytes, false, 0644U);
    tar.append(1024U, '\0');
    return tar;
}

}  // namespace

TEST_CASE(semVerValidationAndOrdering) {
    CHECK(plat::isValidSemVer("0.1.0-alpha.13"));
    CHECK(plat::isValidSemVer("1.2.3"));
    CHECK(!plat::isValidSemVer("v1.2.3"));
    CHECK(!plat::isValidSemVer("1.2"));
    CHECK(!plat::isValidSemVer("01.2.3"));

    CHECK(plat::compareSemVer("0.1.0-alpha.12", "0.1.0-alpha.13") < 0);
    CHECK(plat::compareSemVer("0.1.0-alpha.13", "0.1.0-alpha.13") == 0);
    CHECK(plat::compareSemVer("0.1.0-alpha.13", "0.1.0") < 0);
    CHECK(plat::compareSemVer("0.1.0", "0.2.0") < 0);
    CHECK(plat::compareSemVer("0.1.0-alpha.9", "0.1.0-alpha.10") < 0);
}

TEST_CASE(arm32ElfValidation) {
    std::string err;
    const std::string good_bin = makeFakeArm32Elf(false, plat::kEntryNav2Interpreter);
    CHECK(plat::checkArm32ElfForEntryNav2(good_bin, false, err));

    const std::string good_so = makeFakeArm32Elf(true, NULL);
    CHECK(plat::checkArm32ElfForEntryNav2(good_so, true, err));

    const std::string wrong_interp = makeFakeArm32Elf(false, "/lib/ld-linux.so.2");
    CHECK(!plat::checkArm32ElfForEntryNav2(wrong_interp, false, err));

    std::string wrong_arch = good_so;
    wrong_arch[18] = 62;  // EM_X86_64
    CHECK(!plat::checkArm32ElfForEntryNav2(wrong_arch, true, err));
}

TEST_CASE(verifySignedArchiveAndAtomicInstall) {
    uint8_t seed[32];
    for (size_t i = 0; i < 32U; ++i) seed[i] = static_cast<uint8_t>(i + 1U);
    uint8_t secret[64];
    uint8_t pub[32];
    crypto_ed25519_key_pair(secret, pub, seed);

    plat::Ed25519PublicKeyBytes pub_key;
    memcpy(pub_key.bytes, pub, 32U);
    std::vector<plat::Ed25519PublicKeyBytes> keys;
    keys.push_back(pub_key);

    const std::string bin = makeFakeArm32Elf(false, plat::kEntryNav2Interpreter);
    const std::string so = makeFakeArm32Elf(true, NULL);
    const std::string xml = "<plugin>EntryCarPlay</plugin>\n";

    const std::string good_tar = buildSignedTestArchive("0.1.0-alpha.14", secret, bin, so, xml, false);
    plat::VerifiedUpdatePackage pkg;
    std::string err;
    REQUIRE(plat::verifyUpdateArchive(good_tar, keys, pkg, err, true));
    CHECK_EQ(std::string("0.1.0-alpha.14"), pkg.manifest.version);
    CHECK_EQ(static_cast<size_t>(3U), pkg.manifest.files.size());

    // Tampered signature must fail.
    const std::string bad_tar = buildSignedTestArchive("0.1.0-alpha.14", secret, bin, so, xml, true);
    plat::VerifiedUpdatePackage bad_pkg;
    CHECK(!plat::verifyUpdateArchive(bad_tar, keys, bad_pkg, err, true));

    // Apply atomically to temp root and verify installed files + cleaned pending marker.
    const std::string root = makeTempDir("usb_install");
    const std::string pending = root + "/update-pending";
    std::string report;
    CHECK_EQ(static_cast<int>(plat::kUpdateInstalled),
             static_cast<int>(plat::applyVerifiedUpdateToRoot(pkg, root, pending, report)));
    CHECK(!plat::pathExists(pending));
    CHECK(plat::pathExists(root + "/opt/carplay/carplayd"));
    CHECK(plat::pathExists(root + "/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml"));

    // Simulate power loss mid-swap: write `.new` + `update-pending`, then finishPendingUpdateInRoot.
    const std::string new_xml = "<plugin>Resumed</plugin>\n";
    REQUIRE(plat::writeFileAtomic(
        root + "/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml.new",
        reinterpret_cast<const uint8_t*>(new_xml.data()), new_xml.size()));
    const std::string pending_line =
        "opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml\n";
    REQUIRE(plat::writeFileAtomic(
        pending, reinterpret_cast<const uint8_t*>(pending_line.data()), pending_line.size()));
    CHECK_EQ(static_cast<int>(plat::kUpdateInstalled),
             static_cast<int>(plat::finishPendingUpdateInRoot(root, pending, report)));
    CHECK(!plat::pathExists(pending));
    std::vector<uint8_t> read_xml;
    CHECK_EQ(static_cast<int>(plat::kFileReadOk),
             static_cast<int>(plat::readFileBounded(
                 root + "/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml", 1024U, read_xml)));
    CHECK_EQ(new_xml, std::string(reinterpret_cast<const char*>(&read_xml[0]), read_xml.size()));

    removeTempDir(root);
}

TEST_CASE(updateFlowTwoPressAndSafetyGuards) {
    plat::UpdateFlow flow;
    CHECK_EQ(plat::rhmi::kTextUpdate, flow.textId());
    CHECK(!flow.blocksCarPlayStart());

    // Press 1 -> check.
    const plat::UpdateFlow::VehicleState running_ok(true, true);
    CHECK_EQ(static_cast<int>(plat::UpdateFlow::kActionStartCheck),
             static_cast<int>(flow.press(100L, running_ok)));
    CHECK_EQ(plat::rhmi::kTextUpdateChecking, flow.textId());

    // Helper finds newer update -> Ready.
    flow.helperExited(static_cast<int>(plat::kUpdateNewer), 102L);
    CHECK_EQ(plat::rhmi::kTextUpdateInstall, flow.textId());

    // Press 2 blocked while call or reverse gear active.
    const plat::UpdateFlow::VehicleState in_call(true, false);
    CHECK_EQ(static_cast<int>(plat::UpdateFlow::kActionNone),
             static_cast<int>(flow.press(105L, in_call)));
    CHECK_EQ(plat::rhmi::kTextUpdateNotNow, flow.textId());

    // Re-check -> Ready -> Press 2 stops CarPlay first.
    CHECK_EQ(static_cast<int>(plat::UpdateFlow::kActionStartCheck),
             static_cast<int>(flow.press(106L, running_ok)));
    flow.helperExited(static_cast<int>(plat::kUpdateNewer), 107L);
    CHECK_EQ(static_cast<int>(plat::UpdateFlow::kActionStopCarPlay),
             static_cast<int>(flow.press(108L, running_ok)));
    CHECK(flow.blocksCarPlayStart());
    CHECK_EQ(plat::rhmi::kTextUpdateStopping, flow.textId());

    // Once CarPlay exits, poll kicks off install.
    const plat::UpdateFlow::VehicleState stopped_ok(false, true);
    CHECK_EQ(static_cast<int>(plat::UpdateFlow::kActionStartInstall),
             static_cast<int>(flow.poll(110L, stopped_ok)));
    CHECK_EQ(plat::rhmi::kTextUpdateInstalling, flow.textId());

    // Install succeeds -> Restarting -> after 60 s switches to RestartByHand.
    flow.helperExited(static_cast<int>(plat::kUpdateInstalled), 115L);
    CHECK_EQ(plat::rhmi::kTextUpdateRestarting, flow.textId());
    CHECK(flow.blocksCarPlayStart());
    flow.poll(180L, stopped_ok);
    CHECK_EQ(plat::rhmi::kTextUpdateRestartByHand, flow.textId());
}

TEST_CASE(builtInReleaseUpdateKeyLoaded) {
    // Built-in release Ed25519 public key is always loaded even if data_dir does not exist.
    const std::string empty_dir = makeTempDir("usb_key_test");
    const std::vector<plat::Ed25519PublicKeyBytes> builtin = plat::loadTrustedUpdateKeys(empty_dir);
    REQUIRE(builtin.size() == 1U);

    plat::Ed25519PublicKeyBytes expected;
    REQUIRE(plat::parseHexPublicKey32(
        "9871fe24b4edf1fa280103ab6a7fba090baa5ddbc5d12f08d593397f56b53332", expected));
    CHECK(memcmp(expected.bytes, builtin[0].bytes, 32U) == 0);

    // Optional <data_dir>/update-pubkey.hex appends an additional trusted key.
    const std::string extra_hex =
        "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\n";
    REQUIRE(plat::writeFileAtomic(
        empty_dir + "/update-pubkey.hex",
        reinterpret_cast<const uint8_t*>(extra_hex.data()), extra_hex.size()));
    const std::vector<plat::Ed25519PublicKeyBytes> with_extra =
        plat::loadTrustedUpdateKeys(empty_dir);
    REQUIRE(with_extra.size() == 2U);
    CHECK(memcmp(expected.bytes, with_extra[0].bytes, 32U) == 0);
    CHECK_EQ(static_cast<uint8_t>(0x01U), with_extra[1].bytes[0]);
    CHECK_EQ(static_cast<uint8_t>(0x20U), with_extra[1].bytes[31]);

    removeTempDir(empty_dir);
}

int main() {
    return test_support::runAll("test_usb_update");
}
