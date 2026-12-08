#ifndef CARPLAY_PLATFORM_LOCKDOWN_STORAGE_HPP
#define CARPLAY_PLATFORM_LOCKDOWN_STORAGE_HPP

// Persistent storage for Lockdown host identity (HostID, SystemBUID) and per-device
// Lockdown pairing records in `/var/local/data/CarPlay/lockdown_pairings.bin`.
//
// Format (little-endian, atomic write 0600, 16-byte SHA-512 prefix integrity check):
//   "CPLD" | u16 version=1 | u16 reserved=0 | str host_id | str system_buid |
//   u32 count | count x { str device_id | str wifi_mac | blob dev_pub_pem | blob dev_cert_pem |
//                         blob host_key_pem | blob host_cert_pem | blob root_key_pem |
//                         blob root_cert_pem | blob escrow_bag } | check[16]

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/lockdown_crypto.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/pairing_storage.hpp"

namespace carplay {
namespace platform {

extern const char* const kLockdownPairingsFileName;  // "lockdown_pairings.bin"
static const size_t kMaxLockdownPairRecords = 16U;
static const size_t kLockdownFileMaxBytes = 512U * 1024U;

class LockdownPairingStore {
public:
    LockdownPairingStore();
    ~LockdownPairingStore();

    /// Loads or initializes `<dir>/lockdown_pairings.bin` with persistent HostID & SystemBUID.
    StorageStatus open(const std::string& dir, pairing::RandomSource& rng);
    bool isOpen() const { return open_; }

    const std::string& hostId() const { return host_id_; }
    const std::string& systemBuid() const { return system_buid_; }

    bool find(const std::string& device_id, lockdown::LockdownPairRecord& out) const;
    /// Returns any stored complete pairing record (used to seed reusable Root/Host keys).
    bool anyCompleteRecord(lockdown::LockdownPairRecord& out) const;
    bool save(const lockdown::LockdownPairRecord& record);
    bool remove(const std::string& device_id);
    size_t size() const { return records_.size(); }

private:
    LockdownPairingStore(const LockdownPairingStore&) = delete;
    LockdownPairingStore& operator=(const LockdownPairingStore&) = delete;

    bool persist() const;
    bool decode(const std::vector<uint8_t>& file);

    bool open_;
    std::string path_;
    std::string host_id_;
    std::string system_buid_;
    std::vector<lockdown::LockdownPairRecord> records_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_LOCKDOWN_STORAGE_HPP
