// EntryNav2-CarPlay signed USB update verifier and atomic installer implementation.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/usb_update.hpp"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef _WIN32
#include <dirent.h>
#include <sys/mount.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <set>
#include <sstream>

#include "carplay/airplay_crypto.hpp"
#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/log_copy.hpp"
#include "carplay/platform/service_contract.hpp"
#include "carplay/platform/vehicle_license.hpp"

namespace carplay {
namespace platform {

namespace {

uint16_t readLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool isDigitStr(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    for (size_t i = 0U; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    return true;
}

bool parseSemVerParts(const std::string& v,
                      unsigned long nums[3],
                      std::vector<std::string>& prerelease) {
    prerelease.clear();
    if (v.empty() || v.size() > 64U) {
        return false;
    }
    const size_t dash = v.find('-');
    const std::string core = (dash == std::string::npos) ? v : v.substr(0U, dash);
    const std::string pre = (dash == std::string::npos) ? std::string() : v.substr(dash + 1U);
    if (dash != std::string::npos && pre.empty()) {
        return false;
    }

    size_t start = 0U;
    for (int part = 0; part < 3; ++part) {
        const size_t dot = core.find('.', start);
        if ((part < 2 && dot == std::string::npos) || (part == 2 && dot != std::string::npos)) {
            return false;
        }
        const std::string seg =
            (dot == std::string::npos) ? core.substr(start) : core.substr(start, dot - start);
        if (!isDigitStr(seg) || (seg.size() > 1U && seg[0] == '0')) {
            return false;
        }
        char* end = NULL;
        errno = 0;
        const unsigned long val = strtoul(seg.c_str(), &end, 10);
        if (errno != 0 || end == NULL || *end != '\0' || val > 999999UL) {
            return false;
        }
        nums[part] = val;
        if (dot != std::string::npos) {
            start = dot + 1U;
        }
    }

    if (!pre.empty()) {
        size_t p = 0U;
        while (p <= pre.size()) {
            const size_t dot = pre.find('.', p);
            const std::string id =
                (dot == std::string::npos) ? pre.substr(p) : pre.substr(p, dot - p);
            if (id.empty()) {
                return false;
            }
            for (size_t i = 0U; i < id.size(); ++i) {
                const char c = id[i];
                const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                                (c >= 'A' && c <= 'Z') || c == '-';
                if (!ok) {
                    return false;
                }
            }
            if (isDigitStr(id) && id.size() > 1U && id[0] == '0') {
                return false;
            }
            prerelease.push_back(id);
            if (dot == std::string::npos) {
                break;
            }
            p = dot + 1U;
        }
    }
    return true;
}

bool parseOctalField(const char* field, size_t len, unsigned long& out) {
    size_t i = 0U;
    while (i < len && (field[i] == ' ' || field[i] == '\0')) {
        ++i;
    }
    if (i == len) {
        out = 0UL;
        return true;
    }
    unsigned long v = 0UL;
    bool any = false;
    while (i < len && field[i] != '\0' && field[i] != ' ') {
        if (field[i] < '0' || field[i] > '7') {
            return false;
        }
        v = (v << 3) | static_cast<unsigned long>(field[i] - '0');
        any = true;
        ++i;
    }
    if (!any) {
        return false;
    }
    out = v;
    return true;
}

bool isSafeRelativeTarPath(const std::string& path) {
    if (path.empty() || path[0] == '/') {
        return false;
    }
    size_t pos = 0U;
    while (pos < path.size()) {
        const size_t slash = path.find('/', pos);
        const std::string seg =
            (slash == std::string::npos) ? path.substr(pos) : path.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == "..") {
            return false;
        }
        if (slash == std::string::npos) {
            break;
        }
        pos = slash + 1U;
    }
    return true;
}

bool isPlainFilename(const std::string& name) {
    if (name.empty() || name[0] == '.') {
        return false;
    }
    if (name.size() >= 4U && name.compare(name.size() - 4U, 4U, ".new") == 0) {
        return false;
    }
    for (size_t i = 0U; i < name.size(); ++i) {
        const char c = name[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool isAllowedUpdateRelPath(const std::string& rel) {
    static const char* const kDirs[2] = {kUpdateProgramDir, kUpdatePluginDir};
    for (size_t i = 0U; i < 2U; ++i) {
        const std::string prefix = std::string(kDirs[i]) + "/";
        if (rel.size() > prefix.size() && rel.compare(0U, prefix.size(), prefix) == 0) {
            const std::string file = rel.substr(prefix.size());
            if (file.find('/') == std::string::npos && isPlainFilename(file)) {
                return true;
            }
        }
    }
    return false;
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

bool endsWith(const std::string& s, const char* suffix) {
    const size_t sl = strlen(suffix);
    return s.size() >= sl && s.compare(s.size() - sl, sl, suffix) == 0;
}

#ifndef _WIN32
bool ensureParentDir(const std::string& full_path) {
    const size_t slash = full_path.rfind('/');
    if (slash == std::string::npos || slash == 0U) {
        return true;
    }
    const std::string dir = full_path.substr(0U, slash);
    std::string cur;
    size_t pos = 0U;
    while (pos < dir.size()) {
        const size_t next = dir.find('/', pos);
        const std::string part =
            (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (!part.empty()) {
            cur += "/" + part;
            if (mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
                return false;
            }
        }
        if (next == std::string::npos) {
            break;
        }
        pos = next + 1U;
    }
    return true;
}

bool writeFileSyncedMode(const std::string& path,
                         const void* data,
                         size_t len,
                         unsigned mode) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                        static_cast<mode_t>(mode));
    if (fd < 0) {
        return false;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t rem = len;
    bool ok = true;
    while (ok && rem > 0U) {
        const ssize_t w = write(fd, p, rem);
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w <= 0) {
            ok = false;
            break;
        }
        p += w;
        rem -= static_cast<size_t>(w);
    }
    if (ok && fchmod(fd, static_cast<mode_t>(mode)) != 0) {
        ok = false;
    }
    if (ok && fsync(fd) != 0) {
        ok = false;
    }
    if (close(fd) != 0) {
        ok = false;
    }
    return ok;
}

bool verifyFileSha256(const std::string& path, size_t expected_size, const std::string& expected_hex) {
    std::vector<uint8_t> raw;
    if (readFileBounded(path, kUpdateMaxFileBytes, raw) != kFileReadOk) {
        return false;
    }
    if (raw.size() != expected_size) {
        return false;
    }
    const std::string actual = computeSha256Hex(raw.empty() ? NULL : &raw[0], raw.size());
    return actual == expected_hex;
}

void writeReportFile(const std::string& path, const std::string& text) {
    if (path.empty()) {
        return;
    }
    writeFileAtomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

std::string findBestArchiveOnStick(const std::string& stick_root) {
    DIR* d = opendir(stick_root.c_str());
    if (d == NULL) {
        return std::string();
    }
    std::string best_ver;
    std::string best_path;
    const size_t pfx_len = strlen(kUpdateArchivePrefix);
    struct dirent* ent = NULL;
    while ((ent = readdir(d)) != NULL) {
        const std::string name = ent->d_name;
        if (name.size() <= pfx_len + 4U) {
            continue;
        }
        if (name.compare(0U, pfx_len, kUpdateArchivePrefix) != 0 || !endsWith(name, ".tar")) {
            continue;
        }
        const std::string ver = name.substr(pfx_len, name.size() - pfx_len - 4U);
        if (!isValidSemVer(ver)) {
            continue;
        }
        if (best_ver.empty() || compareSemVer(ver, best_ver) > 0) {
            best_ver = ver;
            best_path = stick_root + "/" + name;
        }
    }
    closedir(d);
    return best_path;
}
#endif

}  // namespace

bool isValidSemVer(const std::string& version) {
    unsigned long nums[3];
    std::vector<std::string> pre;
    return parseSemVerParts(version, nums, pre);
}

int compareSemVer(const std::string& a, const std::string& b) {
    unsigned long na[3] = {0UL, 0UL, 0UL};
    unsigned long nb[3] = {0UL, 0UL, 0UL};
    std::vector<std::string> pa, pb;
    if (!parseSemVerParts(a, na, pa) || !parseSemVerParts(b, nb, pb)) {
        return (a < b) ? -1 : ((a > b) ? 1 : 0);
    }
    for (int i = 0; i < 3; ++i) {
        if (na[i] != nb[i]) {
            return (na[i] < nb[i]) ? -1 : 1;
        }
    }
    if (pa.empty() && pb.empty()) {
        return 0;
    }
    if (pa.empty()) {
        return 1;  // release > pre-release
    }
    if (pb.empty()) {
        return -1;
    }
    const size_t n = std::min(pa.size(), pb.size());
    for (size_t i = 0U; i < n; ++i) {
        if (pa[i] == pb[i]) {
            continue;
        }
        const bool a_num = isDigitStr(pa[i]);
        const bool b_num = isDigitStr(pb[i]);
        if (a_num && b_num) {
            const unsigned long va = strtoul(pa[i].c_str(), NULL, 10);
            const unsigned long vb = strtoul(pb[i].c_str(), NULL, 10);
            if (va != vb) {
                return (va < vb) ? -1 : 1;
            }
        } else if (a_num != b_num) {
            return a_num ? -1 : 1;  // numeric < alphanumeric per SemVer 2.0.0
        } else {
            return (pa[i] < pb[i]) ? -1 : 1;
        }
    }
    if (pa.size() != pb.size()) {
        return (pa.size() < pb.size()) ? -1 : 1;
    }
    return 0;
}

bool parseUstarArchive(const std::string& archive,
                       std::vector<UstarEntry>& entries_out,
                       std::string& error_out) {
    entries_out.clear();
    error_out.clear();
    if (archive.size() < 1024U || (archive.size() % 512U) != 0U) {
        error_out = "tar archive size is not a valid multiple of 512 bytes";
        return false;
    }
    if (archive.size() > kUpdateMaxArchiveBytes) {
        error_out = "tar archive exceeds maximum allowed size";
        return false;
    }

    std::set<std::string> seen;
    size_t pos = 0U;
    while (pos + 512U <= archive.size()) {
        const char* hdr = archive.data() + pos;
        bool all_zero = true;
        for (size_t i = 0U; i < 512U; ++i) {
            if (hdr[i] != '\0') {
                all_zero = false;
                break;
            }
        }
        if (all_zero) {
            return true;
        }

        // Verify header checksum (bytes 148..155 treated as spaces).
        unsigned long stored_sum = 0UL;
        if (!parseOctalField(hdr + 148, 8U, stored_sum)) {
            error_out = "invalid USTAR checksum field";
            return false;
        }
        unsigned long calc_sum = 0UL;
        for (size_t i = 0U; i < 512U; ++i) {
            calc_sum += (i >= 148U && i < 156U)
                            ? static_cast<unsigned long>(' ')
                            : static_cast<unsigned long>(static_cast<unsigned char>(hdr[i]));
        }
        if (calc_sum != stored_sum) {
            error_out = "USTAR header checksum mismatch";
            return false;
        }
        if (memcmp(hdr + 257, "ustar", 5U) != 0) {
            error_out = "archive member is not USTAR format";
            return false;
        }

        const char typeflag = hdr[156];
        const bool is_dir = (typeflag == '5');
        const bool is_file = (typeflag == '0' || typeflag == '\0');
        if (!is_dir && !is_file) {
            error_out = "unsupported tar member type (only regular files and dirs allowed)";
            return false;
        }

        std::string name(hdr, strnlen(hdr, 100U));
        std::string prefix(hdr + 345, strnlen(hdr + 345, 155U));
        if (!prefix.empty()) {
            name = prefix + "/" + name;
        }
        while (!name.empty() && name[name.size() - 1U] == '/') {
            name.erase(name.size() - 1U);
        }
        if (!isSafeRelativeTarPath(name)) {
            error_out = "unsafe relative path in tar archive: " + name;
            return false;
        }
        if (!seen.insert(name).second) {
            error_out = "duplicate path in tar archive: " + name;
            return false;
        }

        unsigned long fsize = 0UL;
        if (!parseOctalField(hdr + 124, 12U, fsize)) {
            error_out = "invalid tar member size";
            return false;
        }
        if (is_dir && fsize != 0UL) {
            error_out = "directory tar member has non-zero size";
            return false;
        }
        if (fsize > kUpdateMaxFileBytes) {
            error_out = "tar member exceeds maximum file size";
            return false;
        }

        const size_t data_off = pos + 512U;
        const size_t padded = (static_cast<size_t>(fsize) + 511U) & ~static_cast<size_t>(511U);
        if (data_off + padded > archive.size()) {
            error_out = "tar archive truncated inside member: " + name;
            return false;
        }

        UstarEntry ent;
        ent.name = name;
        ent.is_dir = is_dir;
        ent.data_offset = data_off;
        ent.size = static_cast<size_t>(fsize);
        entries_out.push_back(ent);

        pos = data_off + padded;
    }
    return true;
}

bool parseUpdateManifest(const std::string& text,
                         UpdateManifest& out,
                         std::string& error_out) {
    out = UpdateManifest();
    error_out.clear();
    if (text.empty() || text.size() > kUpdateMaxManifestBytes) {
        error_out = "UPDATE manifest empty or too large";
        return false;
    }

    std::istringstream iss(text);
    std::string line;
    if (!std::getline(iss, line) || line != kUpdateManifestHeader) {
        error_out = "UPDATE manifest header mismatch";
        return false;
    }
    if (!std::getline(iss, line) || line.compare(0U, 8U, "version ") != 0) {
        error_out = "UPDATE manifest missing version line";
        return false;
    }
    out.version = line.substr(8U);
    if (!isValidSemVer(out.version)) {
        error_out = "UPDATE manifest version is not valid SemVer";
        return false;
    }

    std::set<std::string> seen_paths;
    bool has_daemon = false;
    bool has_plugin = false;
    while (std::getline(iss, line)) {
        if (line.empty()) {
            continue;
        }
        std::istringstream ls(line);
        std::string kind, mode_str, size_str, sha, path, extra;
        if (!(ls >> kind >> mode_str >> size_str >> sha >> path) || (ls >> extra) ||
            kind != "file") {
            error_out = "malformed file entry in UPDATE manifest";
            return false;
        }
        unsigned mode = 0U;
        if (mode_str == "755" || mode_str == "0755") {
            mode = 0755U;
        } else if (mode_str == "644" || mode_str == "0644") {
            mode = 0644U;
        } else {
            error_out = "disallowed file mode in UPDATE manifest: " + mode_str;
            return false;
        }
        if (!isDigitStr(size_str)) {
            error_out = "invalid file size in UPDATE manifest";
            return false;
        }
        const unsigned long sz = strtoul(size_str.c_str(), NULL, 10);
        if (sz > kUpdateMaxFileBytes) {
            error_out = "file size exceeds limit in UPDATE manifest";
            return false;
        }
        if (!isLowerHex64(sha)) {
            error_out = "invalid SHA-256 hex in UPDATE manifest";
            return false;
        }
        if (!isAllowedUpdateRelPath(path)) {
            error_out = "disallowed destination path in UPDATE manifest: " + path;
            return false;
        }
        if (!seen_paths.insert(path).second) {
            error_out = "duplicate file path in UPDATE manifest: " + path;
            return false;
        }
        if (out.files.size() >= kUpdateMaxFileCount) {
            error_out = "too many files in UPDATE manifest";
            return false;
        }
        if (path == "opt/carplay/carplayd" && mode == 0755U) {
            has_daemon = true;
        }
        if (path == "opt/hmi/data/ro/Plugins/EntryCarPlay/libEntryCarPlay.so" && mode == 0755U) {
            has_plugin = true;
        }
        UpdateManifestFile f;
        f.rel_path = path;
        f.mode = mode;
        f.size = static_cast<size_t>(sz);
        f.sha256_hex = sha;
        out.files.push_back(f);
    }

    if (!has_daemon || !has_plugin) {
        error_out = "UPDATE manifest must include executable carplayd and libEntryCarPlay.so";
        return false;
    }
    return true;
}

std::string computeSha256Hex(const void* data, size_t len) {
    uint8_t digest[crypto::kSha256Bytes];
    static const uint8_t kEmpty = 0U;
    crypto::sha256(data != NULL ? static_cast<const uint8_t*>(data) : &kEmpty, len, digest);
    static const char kHex[] = "0123456789abcdef";
    std::string out(64U, '0');
    for (size_t i = 0U; i < 32U; ++i) {
        out[i * 2U] = kHex[(digest[i] >> 4) & 0x0FU];
        out[i * 2U + 1U] = kHex[digest[i] & 0x0FU];
    }
    return out;
}

bool verifyEd25519AnyKey(const std::string& message,
                         const std::vector<uint8_t>& signature,
                         const std::vector<Ed25519PublicKeyBytes>& keys) {
    if (signature.size() != crypto::kEd25519SignatureBytes || keys.empty()) {
        return false;
    }
    const uint8_t* msg_ptr =
        message.empty() ? NULL : reinterpret_cast<const uint8_t*>(message.data());
    for (size_t i = 0U; i < keys.size(); ++i) {
        if (crypto::ed25519Verify(keys[i].bytes, msg_ptr, message.size(), &signature[0])) {
            return true;
        }
    }
    return false;
}

bool parseHexPublicKey32(const std::string& hex, Ed25519PublicKeyBytes& out) {
    std::string clean;
    for (size_t i = 0U; i < hex.size(); ++i) {
        const char c = hex[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        clean.push_back(c);
    }
    if (clean.size() != 64U) {
        return false;
    }
    for (size_t i = 0U; i < 32U; ++i) {
        unsigned byte_val = 0U;
        char pair[3] = {clean[i * 2U], clean[i * 2U + 1U], '\0'};
        for (int j = 0; j < 2; ++j) {
            const char c = pair[j];
            const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                                (c >= 'A' && c <= 'F');
            if (!is_hex) {
                return false;
            }
        }
        if (sscanf(pair, "%x", &byte_val) != 1) {
            return false;
        }
        out.bytes[i] = static_cast<uint8_t>(byte_val);
    }
    return true;
}

bool checkArm32ElfForEntryNav2(const std::string& bytes,
                               bool is_shared_lib,
                               std::string& error_out) {
    error_out.clear();
    if (bytes.size() < 52U) {
        error_out = "ELF binary too short";
        return false;
    }
    const uint8_t* b = reinterpret_cast<const uint8_t*>(bytes.data());
    if (b[0] != 0x7FU || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') {
        error_out = "missing ELF magic";
        return false;
    }
    if (b[4] != 1U || b[5] != 1U) {  // ELFCLASS32, ELFDATA2LSB
        error_out = "ELF is not 32-bit little-endian";
        return false;
    }
    const uint16_t e_type = readLe16(b + 16U);
    const uint16_t e_machine = readLe16(b + 18U);
    const uint32_t e_phoff = readLe32(b + 28U);
    const uint32_t e_flags = readLe32(b + 36U);
    const uint16_t e_phentsize = readLe16(b + 42U);
    const uint16_t e_phnum = readLe16(b + 44U);

    if (e_machine != 40U) {  // EM_ARM
        error_out = "ELF architecture is not ARM";
        return false;
    }
    if ((e_flags >> 24) != 5U) {  // EF_ARM_EABI_VER5
        error_out = "ELF is not ARM EABI5";
        return false;
    }
    if (is_shared_lib) {
        if (e_type != 3U) {  // ET_DYN
            error_out = "shared library ELF is not ET_DYN";
            return false;
        }
    } else if (e_type != 2U && e_type != 3U) {  // ET_EXEC or PIE ET_DYN
        error_out = "executable ELF is not ET_EXEC/ET_DYN";
        return false;
    }
    if (e_phentsize < 32U || e_phnum == 0U ||
        static_cast<size_t>(e_phoff) + static_cast<size_t>(e_phentsize) * e_phnum > bytes.size()) {
        error_out = "ELF program header table out of bounds";
        return false;
    }

    bool saw_interp = false;
    for (uint16_t i = 0U; i < e_phnum; ++i) {
        const uint8_t* ph = b + e_phoff + static_cast<size_t>(i) * e_phentsize;
        const uint32_t p_type = readLe32(ph + 0U);
        const uint32_t p_offset = readLe32(ph + 4U);
        const uint32_t p_filesz = readLe32(ph + 16U);
        if (static_cast<size_t>(p_offset) + static_cast<size_t>(p_filesz) > bytes.size()) {
            error_out = "ELF segment extends past end of file";
            return false;
        }
        if (p_type == 3U && !is_shared_lib) {  // PT_INTERP
            std::string interp(reinterpret_cast<const char*>(b + p_offset),
                               strnlen(reinterpret_cast<const char*>(b + p_offset), p_filesz));
            if (interp != kEntryNav2Interpreter) {
                error_out = "unexpected ELF interpreter: " + interp;
                return false;
            }
            saw_interp = true;
        }
    }
    if (!is_shared_lib && !saw_interp) {
        error_out = "executable ELF missing EntryNav2 armhf PT_INTERP";
        return false;
    }
    return true;
}

bool verifyUpdateArchive(const std::string& archive,
                         const std::vector<Ed25519PublicKeyBytes>& trusted_keys,
                         VerifiedUpdatePackage& pkg_out,
                         std::string& error_out,
                         bool check_arm_elf) {
    pkg_out = VerifiedUpdatePackage();
    error_out.clear();

    std::vector<UstarEntry> entries;
    if (!parseUstarArchive(archive, entries, error_out)) {
        return false;
    }

    // Find UPDATE and UPDATE.sig under the single top-level directory.
    const UstarEntry* update_ent = NULL;
    const UstarEntry* sig_ent = NULL;
    std::string top_dir;
    for (size_t i = 0U; i < entries.size(); ++i) {
        const std::string& name = entries[i].name;
        const size_t slash = name.find('/');
        const std::string root = (slash == std::string::npos) ? name : name.substr(0U, slash);
        if (top_dir.empty()) {
            top_dir = root;
        } else if (root != top_dir) {
            error_out = "tar archive contains multiple top-level directories";
            return false;
        }
        if (!entries[i].is_dir && slash != std::string::npos) {
            const std::string sub = name.substr(slash + 1U);
            if (sub == "UPDATE") {
                update_ent = &entries[i];
            } else if (sub == "UPDATE.sig") {
                sig_ent = &entries[i];
            }
        }
    }

    if (update_ent == NULL || sig_ent == NULL) {
        error_out = "archive missing signed UPDATE or UPDATE.sig";
        return false;
    }
    pkg_out.manifest_text.assign(archive.data() + update_ent->data_offset, update_ent->size);
    pkg_out.signature.assign(
        reinterpret_cast<const uint8_t*>(archive.data() + sig_ent->data_offset),
        reinterpret_cast<const uint8_t*>(archive.data() + sig_ent->data_offset + sig_ent->size));

    if (!verifyEd25519AnyKey(pkg_out.manifest_text, pkg_out.signature, trusted_keys)) {
        error_out = "UPDATE.sig Ed25519 signature verification failed";
        return false;
    }
    if (!parseUpdateManifest(pkg_out.manifest_text, pkg_out.manifest, error_out)) {
        return false;
    }
    const std::string expected_top = std::string(kUpdateArchivePrefix) + pkg_out.manifest.version;
    if (top_dir != expected_top) {
        error_out = "archive top directory does not match UPDATE version";
        return false;
    }

    pkg_out.contents.reserve(pkg_out.manifest.files.size());
    for (size_t i = 0U; i < pkg_out.manifest.files.size(); ++i) {
        const UpdateManifestFile& mf = pkg_out.manifest.files[i];
        const std::string want_name = top_dir + "/" + mf.rel_path;
        const UstarEntry* found = NULL;
        for (size_t j = 0U; j < entries.size(); ++j) {
            if (!entries[j].is_dir && entries[j].name == want_name) {
                found = &entries[j];
                break;
            }
        }
        if (found == NULL) {
            error_out = "missing payload file in archive: " + mf.rel_path;
            return false;
        }
        if (found->size != mf.size) {
            error_out = "payload size mismatch for: " + mf.rel_path;
            return false;
        }
        std::string content(archive.data() + found->data_offset, found->size);
        if (computeSha256Hex(content.data(), content.size()) != mf.sha256_hex) {
            error_out = "payload SHA-256 mismatch for: " + mf.rel_path;
            return false;
        }
        if (check_arm_elf && mf.mode == 0755U) {
            const bool is_lib = endsWith(mf.rel_path, ".so") ||
                                mf.rel_path == "opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay";
            if (!checkArm32ElfForEntryNav2(content, is_lib, error_out)) {
                error_out = mf.rel_path + ": " + error_out;
                return false;
            }
        }
        pkg_out.contents.push_back(content);
    }
    return true;
}

std::vector<Ed25519PublicKeyBytes> loadTrustedUpdateKeys(const std::string& data_dir) {
    std::vector<Ed25519PublicKeyBytes> keys;
    Ed25519PublicKeyBytes builtin_pk;
    getBuiltInReleasePublicKey(builtin_pk.bytes);
    keys.push_back(builtin_pk);
#if !defined(CARPLAY_COMMERCIAL_LOCK) || (CARPLAY_COMMERCIAL_LOCK == 0)
    const std::string base = data_dir.empty() ? std::string(contract::kDataDir) : data_dir;
    const std::string key_file = base + "/update-pubkey.hex";
    std::vector<uint8_t> raw;
    if (readFileBounded(key_file, 256U, raw) == kFileReadOk && !raw.empty()) {
        Ed25519PublicKeyBytes pk;
        if (parseHexPublicKey32(std::string(raw.begin(), raw.end()), pk)) {
            keys.push_back(pk);
        }
    }
#else
    (void)data_dir;
#endif
    return keys;
}

UsbUpdateResult applyVerifiedUpdateToRoot(const VerifiedUpdatePackage& pkg,
                                          const std::string& target_root,
                                          const std::string& pending_file,
                                          std::string& report_out) {
#ifdef _WIN32
    (void)pkg;
    (void)target_root;
    (void)pending_file;
    report_out = "USB update installation is unsupported on Windows\n";
    return kUpdateFailed;
#else
    const std::string root = (target_root == "/") ? std::string() : target_root;
    std::string staged_list;
    std::vector<std::pair<std::string, std::string> > swaps;

    // 1. Write all `.new` files alongside destinations and verify every byte back from disk.
    for (size_t i = 0U; i < pkg.manifest.files.size(); ++i) {
        const UpdateManifestFile& mf = pkg.manifest.files[i];
        const std::string dst = root + "/" + mf.rel_path;
        const std::string staged = dst + ".new";
        if (!ensureParentDir(staged) ||
            !writeFileSyncedMode(staged, pkg.contents[i].data(), pkg.contents[i].size(), mf.mode) ||
            !verifyFileSha256(staged, mf.size, mf.sha256_hex)) {
            for (size_t k = 0U; k < swaps.size(); ++k) {
                unlink(swaps[k].first.c_str());
            }
            unlink(staged.c_str());
            report_out += "staging failed before swap on " + mf.rel_path + "\n";
            return kUpdateFailed;
        }
        swaps.push_back(std::make_pair(staged, dst));
        staged_list += mf.rel_path + "\n";
    }

    // 2. Persist pending-swap journal so a power drop mid-rename can be resumed cleanly.
    if (!pending_file.empty()) {
        writeFileAtomic(pending_file,
                        reinterpret_cast<const uint8_t*>(staged_list.data()),
                        staged_list.size());
    }

    // 3. Atomic rename one-by-one (never truncates in-place, safe for running/mmap'd .so).
    bool any_swap_failed = false;
    for (size_t i = 0U; i < swaps.size(); ++i) {
        if (rename(swaps[i].first.c_str(), swaps[i].second.c_str()) != 0) {
            any_swap_failed = true;
            report_out += "rename failed for " + swaps[i].second + "\n";
        }
    }
    sync();
    if (any_swap_failed) {
        return kUpdateIncomplete;
    }
    if (!pending_file.empty()) {
        removeFile(pending_file);
    }
    report_out += "installed version " + pkg.manifest.version + " cleanly\n";
    return kUpdateInstalled;
#endif
}

UsbUpdateResult finishPendingUpdateInRoot(const std::string& target_root,
                                          const std::string& pending_file,
                                          std::string& report_out) {
#ifdef _WIN32
    (void)target_root;
    (void)pending_file;
    report_out = "unsupported on Windows\n";
    return kUpdateFailed;
#else
    std::vector<uint8_t> raw;
    if (readFileBounded(pending_file, kUpdateMaxManifestBytes, raw) != kFileReadOk || raw.empty()) {
        return kUpdateFailed;
    }
    const std::string root = (target_root == "/") ? std::string() : target_root;
    std::istringstream iss(std::string(raw.begin(), raw.end()));
    std::string rel;
    bool any_failed = false;
    while (std::getline(iss, rel)) {
        if (rel.empty() || !isAllowedUpdateRelPath(rel)) {
            continue;
        }
        const std::string dst = root + "/" + rel;
        const std::string staged = dst + ".new";
        if (pathExists(staged)) {
            if (rename(staged.c_str(), dst.c_str()) != 0) {
                any_failed = true;
                report_out += "resume rename failed for " + rel + "\n";
            }
        }
    }
    sync();
    if (any_failed) {
        return kUpdateIncomplete;
    }
    removeFile(pending_file);
    report_out += "finished previously interrupted update\n";
    return kUpdateInstalled;
#endif
}

int checkUpdateFromUsbMain(const std::string& data_dir) {
#ifdef _WIN32
    (void)data_dir;
    return static_cast<int>(kUpdateNoStick);
#else
    const std::string base = data_dir.empty() ? std::string(contract::kDataDir) : data_dir;
    const std::string pending = base + "/update-pending";
    if (pathExists(pending)) {
        CARPLAY_LOG_INFO("update", "pending interrupted update found at %s", pending.c_str());
        return static_cast<int>(kUpdatePending);
    }
    const std::string stick = detectWritableUsbStick();
    if (stick.empty()) {
        return static_cast<int>(kUpdateNoStick);
    }
    const std::string tar_path = findBestArchiveOnStick(stick);
    if (tar_path.empty()) {
        return static_cast<int>(kUpdateNoPackage);
    }
    std::vector<uint8_t> raw;
    if (readFileBounded(tar_path, kUpdateMaxArchiveBytes, raw) != kFileReadOk || raw.empty()) {
        return static_cast<int>(kUpdateInvalid);
    }
    const std::vector<Ed25519PublicKeyBytes> keys = loadTrustedUpdateKeys(base);
    VerifiedUpdatePackage pkg;
    std::string err;
    const std::string archive_str(raw.begin(), raw.end());
    if (!verifyUpdateArchive(archive_str, keys, pkg, err, true)) {
        CARPLAY_LOG_WARN("update", "USB archive %s rejected: %s", tar_path.c_str(), err.c_str());
        writeReportFile(base + "/update-report.txt", "check failed: " + err + "\n");
        return static_cast<int>(
            err.find("ELF") != std::string::npos ? kUpdateIncompatible : kUpdateInvalid);
    }
    const int cmp = compareSemVer(pkg.manifest.version, contract::kVersion);
    if (cmp > 0) {
        return static_cast<int>(kUpdateNewer);
    }
    if (cmp < 0) {
        return static_cast<int>(kUpdateOlder);
    }
    return static_cast<int>(kUpdateReinstall);
#endif
}

int installUpdateFromUsbMain(const std::string& data_dir) {
#ifdef _WIN32
    (void)data_dir;
    return static_cast<int>(kUpdateNoStick);
#else
    const std::string base = data_dir.empty() ? std::string(contract::kDataDir) : data_dir;
    const std::string pending = base + "/update-pending";
    const std::string report_path = base + "/update-report.txt";
    std::string report;

    if (!pathExists("/opt/carplay/.installed-by-entrycarplay")) {
        report = "install refused: /opt/carplay/.installed-by-entrycarplay marker absent\n";
        writeReportFile(report_path, report);
        return static_cast<int>(kUpdateNotInstalled);
    }

    const std::string stick = detectWritableUsbStick();
    if (pathExists(pending)) {
        if (mount(NULL, "/", NULL, MS_REMOUNT, NULL) != 0) {
            report = "failed to remount / rw to finish pending update\n";
            writeReportFile(report_path, report);
            return static_cast<int>(kUpdateFailed);
        }
        const UsbUpdateResult res = finishPendingUpdateInRoot("/", pending, report);
        sync();
        mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL);
        writeReportFile(report_path, report);
        if (!stick.empty()) {
            writeReportFile(stick + "/EntryCarPlay-update.txt", report);
            sync();
        }
        if (res == kUpdateInstalled) {
            std::string dummy;
            std::vector<std::string> rargs;
            runCommand("/sbin/reboot", rargs, dummy, 3000);
        }
        return static_cast<int>(res);
    }

    if (stick.empty()) {
        return static_cast<int>(kUpdateNoStick);
    }
    const std::string tar_path = findBestArchiveOnStick(stick);
    if (tar_path.empty()) {
        return static_cast<int>(kUpdateNoPackage);
    }
    std::vector<uint8_t> raw;
    if (readFileBounded(tar_path, kUpdateMaxArchiveBytes, raw) != kFileReadOk || raw.empty()) {
        return static_cast<int>(kUpdateInvalid);
    }
    const std::vector<Ed25519PublicKeyBytes> keys = loadTrustedUpdateKeys(base);
    VerifiedUpdatePackage pkg;
    std::string err;
    const std::string archive_str(raw.begin(), raw.end());
    if (!verifyUpdateArchive(archive_str, keys, pkg, err, true)) {
        report = "install refused: " + err + "\n";
        writeReportFile(report_path, report);
        writeReportFile(stick + "/EntryCarPlay-update.txt", report);
        sync();
        return static_cast<int>(
            err.find("ELF") != std::string::npos ? kUpdateIncompatible : kUpdateInvalid);
    }

    if (mount(NULL, "/", NULL, MS_REMOUNT, NULL) != 0) {
        report = "failed to remount / read-write\n";
        writeReportFile(report_path, report);
        return static_cast<int>(kUpdateFailed);
    }
    const UsbUpdateResult res = applyVerifiedUpdateToRoot(pkg, "/", pending, report);
    sync();
    mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL);
    writeReportFile(report_path, report);
    writeReportFile(stick + "/EntryCarPlay-update.txt", report);
    sync();

    if (res == kUpdateInstalled) {
        std::string dummy;
        std::vector<std::string> rargs;
        runCommand("/sbin/reboot", rargs, dummy, 3000);
    }
    return static_cast<int>(res);
#endif
}

}  // namespace platform
}  // namespace carplay
