#include "carplay/platform/usb_config_hold.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {

namespace {

const char* const kTag = "usbcfg-hold";

long currentPid() {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(getpid());
#endif
}

/// pid recorded in the flag ("pid=<n> ..."), or 0.
long flagOwnerPid(const std::string& path) {
    std::vector<uint8_t> raw;
    if (readFileBounded(path, 512U, raw) != kFileReadOk || raw.size() < 5U) {
        return 0;
    }
    const std::string text(raw.begin(), raw.end());
    if (text.compare(0, 4, "pid=") != 0) {
        return 0;
    }
    long pid = 0;
    for (size_t i = 4; i < text.size() && i < 16U; ++i) {
        const char c = text[i];
        if (c < '0' || c > '9') {
            break;
        }
        pid = pid * 10 + (c - '0');
    }
    return pid;
}

/// true if `pid` is another live carplayd process (its flag is not stale).
bool isOtherLiveCarplayd(long pid) {
#ifdef _WIN32
    (void)pid;
    return false;
#else
    if (pid <= 1 || pid == currentPid()) {
        return false;
    }
    char comm_path[48];
    std::snprintf(comm_path, sizeof(comm_path), "/proc/%ld/comm", pid);
    std::vector<uint8_t> raw;
    if (readFileBounded(comm_path, 64U, raw) != kFileReadOk) {
        return false;
    }
    std::string comm(raw.begin(), raw.end());
    while (!comm.empty() && (comm[comm.size() - 1] == '\n' || comm[comm.size() - 1] == '\r')) {
        comm.erase(comm.size() - 1);
    }
    return comm == "carplayd";
#endif
}

}  // namespace

UsbConfigHold::UsbConfigHold(const std::string& path, const char* tag)
    : path_(path), tag_(tag != NULL ? tag : kTag), held_(false) {}

UsbConfigHold::~UsbConfigHold() { release("daemon exit"); }

void UsbConfigHold::setPath(const std::string& path) {
    if (path == path_) {
        return;
    }
    release("hold path changed");
    path_ = path;
}

bool UsbConfigHold::acquire(const std::string& detail) {
    if (path_.empty()) {
        return false;
    }
    char head[96];
    std::snprintf(head, sizeof(head), "pid=%ld mono_ms=%lld ", currentPid(),
                  static_cast<long long>(monotonicMillis()));
    std::string text(head);
    text += detail;
    text += '\n';
    if (!writeFileAtomic(path_, reinterpret_cast<const uint8_t*>(text.data()), text.size())) {
        const int err = errno;
        CARPLAY_LOG_WARN(tag_,
                         "cannot create hold flag %s (%s); BMW 99-ipod.rules may revert the USB "
                         "configuration",
                         path_.c_str(), std::strerror(err));
        return false;
    }
    CARPLAY_LOG_INFO(tag_, "%s hold flag %s (%s)", held_ ? "refreshed" : "created", path_.c_str(),
                     detail.c_str());
    held_ = true;
    return true;
}

void UsbConfigHold::release(const char* reason) {
    if (!held_ || path_.empty()) {
        return;
    }
    held_ = false;
    if (removeFile(path_)) {
        CARPLAY_LOG_INFO(tag_, "removed hold flag %s (%s)", path_.c_str(),
                         reason != NULL ? reason : "release");
    } else {
        const int err = errno;
        CARPLAY_LOG_WARN(tag_, "cannot remove hold flag %s (%s): %s", path_.c_str(),
                         reason != NULL ? reason : "release", std::strerror(err));
    }
}

bool UsbConfigHold::removeStale(const std::string& path, const char* who, const char* tag) {
    const char* const log_tag = tag != NULL ? tag : kTag;
    if (path.empty() || !pathExists(path)) {
        return false;
    }
    const long owner = flagOwnerPid(path);
    if (isOtherLiveCarplayd(owner)) {
        CARPLAY_LOG_WARN(log_tag, "hold flag %s belongs to live carplayd pid %ld; leaving it (%s)",
                         path.c_str(), owner, who != NULL ? who : "startup");
        return false;
    }
    if (removeFile(path)) {
        CARPLAY_LOG_WARN(log_tag, "removed stale hold flag %s (%s; previous carplayd did not clean up)",
                         path.c_str(), who != NULL ? who : "startup");
        return true;
    }
    const int err = errno;
    CARPLAY_LOG_WARN(log_tag, "cannot remove stale hold flag %s (%s): %s", path.c_str(),
                     who != NULL ? who : "startup", std::strerror(err));
    return false;
}

}  // namespace platform
}  // namespace carplay
