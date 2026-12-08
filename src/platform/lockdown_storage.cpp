#include "carplay/platform/lockdown_storage.hpp"

#include <cstring>

#include "carplay/airplay_crypto.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"

namespace carplay {
namespace platform {

const char* const kLockdownPairingsFileName = "lockdown_pairings.bin";

namespace {

const char kTag[] = "lockdown-store";
const uint8_t kMagic[4] = {'C', 'P', 'L', 'D'};
const uint16_t kVersion = 1U;
const size_t kCheckBytes = 16U;

void putU16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xffU));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xffU));
}

void putU32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) {
        v.push_back(static_cast<uint8_t>((x >> (8 * i)) & 0xffU));
    }
}

void putStr(std::vector<uint8_t>& v, const std::string& s) {
    putU32(v, static_cast<uint32_t>(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

void putBlob(std::vector<uint8_t>& v, const std::vector<uint8_t>& b) {
    putU32(v, static_cast<uint32_t>(b.size()));
    v.insert(v.end(), b.begin(), b.end());
}

class Reader {
public:
    Reader(const std::vector<uint8_t>& v, size_t end) : v_(v), pos_(0U), end_(end), ok_(true) {}

    bool ok() const { return ok_; }
    bool atEnd() const { return pos_ == end_; }

    bool bytes(uint8_t* out, size_t n) {
        if (!ok_ || end_ - pos_ < n) {
            ok_ = false;
            return false;
        }
        if (n > 0U) {
            std::memcpy(out, &v_[pos_], n);
        }
        pos_ += n;
        return true;
    }

    uint16_t u16() {
        uint8_t b[2] = {0, 0};
        if (!bytes(b, 2U)) return 0U;
        return static_cast<uint16_t>(b[0] | (static_cast<uint16_t>(b[1]) << 8));
    }

    uint32_t u32() {
        uint8_t b[4] = {0, 0, 0, 0};
        if (!bytes(b, 4U)) return 0U;
        return static_cast<uint32_t>(b[0]) |
               (static_cast<uint32_t>(b[1]) << 8) |
               (static_cast<uint32_t>(b[2]) << 16) |
               (static_cast<uint32_t>(b[3]) << 24);
    }

    bool str(size_t max_len, std::string& out) {
        const uint32_t n = u32();
        if (!ok_ || n > max_len || end_ - pos_ < n) {
            ok_ = false;
            return false;
        }
        out.assign(reinterpret_cast<const char*>(&v_[pos_]), n);
        pos_ += n;
        return true;
    }

    bool blob(size_t max_len, std::vector<uint8_t>& out) {
        const uint32_t n = u32();
        if (!ok_ || n > max_len || end_ - pos_ < n) {
            ok_ = false;
            return false;
        }
        out.assign(v_.begin() + static_cast<ptrdiff_t>(pos_),
                   v_.begin() + static_cast<ptrdiff_t>(pos_ + n));
        pos_ += n;
        return true;
    }

private:
    const std::vector<uint8_t>& v_;
    size_t pos_;
    size_t end_;
    bool ok_;
};

}  // namespace

LockdownPairingStore::LockdownPairingStore() : open_(false) {}

LockdownPairingStore::~LockdownPairingStore() {
    for (size_t i = 0U; i < records_.size(); ++i) {
        records_[i].wipe();
    }
    records_.clear();
}

StorageStatus LockdownPairingStore::open(const std::string& dir, pairing::RandomSource& rng) {
    open_ = false;
    records_.clear();
    host_id_.clear();
    system_buid_.clear();
    if (dir.empty()) {
        return kStorageBadArgument;
    }
    if (!ensurePrivateDirectory(dir)) {
        return kStorageIoError;
    }

    path_ = joinPath(dir, kLockdownPairingsFileName);

    std::vector<uint8_t> raw;
    const FileReadResult rr = readFileBounded(path_, kLockdownFileMaxBytes, raw);
    if (rr == kFileReadOk) {
        if (decode(raw)) {
            open_ = true;
            return kStorageLoaded;
        }
        CARPLAY_LOG_WARN(kTag, "corrupt %s; resetting Lockdown pairing store", path_.c_str());
    } else if (rr != kFileMissing) {
        return kStorageIoError;
    }

    if (!lockdown::generateUuidUppercase(rng, host_id_) ||
        !lockdown::generateUuidUppercase(rng, system_buid_)) {
        return kStorageRngError;
    }
    if (!persist()) {
        return kStorageIoError;
    }
    open_ = true;
    return (rr == kFileReadOk) ? kStorageReset : kStorageCreated;
}

bool LockdownPairingStore::find(const std::string& device_id,
                                lockdown::LockdownPairRecord& out) const {
    if (!open_) {
        return false;
    }
    const std::string key = device_id.empty() ? std::string("default") : device_id;
    for (size_t i = 0U; i < records_.size(); ++i) {
        if (records_[i].device_id == key && records_[i].isComplete()) {
            out = records_[i];
            return true;
        }
    }
    return false;
}

bool LockdownPairingStore::anyCompleteRecord(lockdown::LockdownPairRecord& out) const {
    if (!open_) {
        return false;
    }
    for (size_t i = 0U; i < records_.size(); ++i) {
        if (records_[i].isComplete()) {
            out = records_[i];
            return true;
        }
    }
    return false;
}

bool LockdownPairingStore::save(const lockdown::LockdownPairRecord& record) {
    if (!open_ || !record.isComplete()) {
        return false;
    }
    lockdown::LockdownPairRecord entry = record;
    if (entry.device_id.empty()) {
        entry.device_id = "default";
    }
    for (size_t i = 0U; i < records_.size(); ++i) {
        if (records_[i].device_id == entry.device_id) {
            records_[i].wipe();
            records_.erase(records_.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    }
    while (records_.size() >= kMaxLockdownPairRecords) {
        records_.front().wipe();
        records_.erase(records_.begin());
    }
    records_.push_back(entry);
    return persist();
}

bool LockdownPairingStore::remove(const std::string& device_id) {
    if (!open_) {
        return false;
    }
    const std::string key = device_id.empty() ? std::string("default") : device_id;
    bool found = false;
    for (size_t i = 0U; i < records_.size(); ++i) {
        if (records_[i].device_id == key) {
            records_[i].wipe();
            records_.erase(records_.begin() + static_cast<ptrdiff_t>(i));
            found = true;
            break;
        }
    }
    if (!found) {
        return true;
    }
    return persist();
}

bool LockdownPairingStore::persist() const {
    std::vector<uint8_t> buf;
    buf.reserve(4096U);
    buf.insert(buf.end(), kMagic, kMagic + 4);
    putU16(buf, kVersion);
    putU16(buf, 0U);
    putStr(buf, host_id_);
    putStr(buf, system_buid_);
    putU32(buf, static_cast<uint32_t>(records_.size()));
    for (size_t i = 0U; i < records_.size(); ++i) {
        const lockdown::LockdownPairRecord& r = records_[i];
        putStr(buf, r.device_id);
        putStr(buf, r.wifi_mac);
        putBlob(buf, r.device_public_key_pem);
        putBlob(buf, r.device_certificate_pem);
        putBlob(buf, r.host_private_key_pem);
        putBlob(buf, r.host_certificate_pem);
        putBlob(buf, r.root_private_key_pem);
        putBlob(buf, r.root_certificate_pem);
        putBlob(buf, r.escrow_bag);
    }
    uint8_t digest[crypto::kSha512Bytes];
    crypto::sha512(&buf[0], buf.size(), digest);
    buf.insert(buf.end(), digest, digest + kCheckBytes);

    const bool ok = writeFileAtomic(path_, &buf[0], buf.size());
    crypto::wipe(&buf[0], buf.size());
    return ok;
}

bool LockdownPairingStore::decode(const std::vector<uint8_t>& file) {
    if (file.size() < 4U + 2U + 2U + kCheckBytes) {
        return false;
    }
    if (std::memcmp(&file[0], kMagic, 4U) != 0) {
        return false;
    }
    uint8_t digest[crypto::kSha512Bytes];
    crypto::sha512(&file[0], file.size() - kCheckBytes, digest);
    if (std::memcmp(digest, &file[file.size() - kCheckBytes], kCheckBytes) != 0) {
        return false;
    }

    Reader r(file, file.size() - kCheckBytes);
    uint8_t hdr[4];
    r.bytes(hdr, 4U);
    if (r.u16() != kVersion || r.u16() != 0U) {
        return false;
    }
    std::string hid, buid;
    if (!r.str(128U, hid) || !r.str(128U, buid) || hid.empty() || buid.empty()) {
        return false;
    }
    const uint32_t count = r.u32();
    if (!r.ok() || count > kMaxLockdownPairRecords) {
        return false;
    }
    std::vector<lockdown::LockdownPairRecord> parsed;
    for (uint32_t i = 0U; i < count; ++i) {
        lockdown::LockdownPairRecord rec;
        rec.host_id = hid;
        rec.system_buid = buid;
        if (!r.str(256U, rec.device_id) ||
            !r.str(64U, rec.wifi_mac) ||
            !r.blob(32768U, rec.device_public_key_pem) ||
            !r.blob(32768U, rec.device_certificate_pem) ||
            !r.blob(32768U, rec.host_private_key_pem) ||
            !r.blob(32768U, rec.host_certificate_pem) ||
            !r.blob(32768U, rec.root_private_key_pem) ||
            !r.blob(32768U, rec.root_certificate_pem) ||
            !r.blob(32768U, rec.escrow_bag) ||
            !rec.isComplete()) {
            return false;
        }
        parsed.push_back(rec);
    }
    if (!r.ok() || !r.atEnd()) {
        return false;
    }
    host_id_ = hid;
    system_buid_ = buid;
    records_.swap(parsed);
    return true;
}

}  // namespace platform
}  // namespace carplay
