#include "carplay/platform/usb_own_isolate.hpp"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#ifdef __linux__
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "carplay/platform/log.hpp"

namespace carplay {
namespace platform {

namespace {

const char* const kTag = "usbown";

std::string errnoText(int err) {
    char buf[96];
    snprintf(buf, sizeof(buf), "%s (%d)", strerror(err), err);
    return buf;
}

}  // namespace

const char* usbOwnReturnName(UsbOwnReturn r) {
    switch (r) {
    case kUsbOwnReturnReset: return "reset";
    case kUsbOwnReturnChmod: return "chmod";
    case kUsbOwnReturnNone: return "none";
    default: return "?";
    }
}

bool parseUsbOwnReturn(const std::string& text, UsbOwnReturn& out) {
    if (text == "reset") {
        out = kUsbOwnReturnReset;
    } else if (text == "chmod") {
        out = kUsbOwnReturnChmod;
    } else if (text == "none") {
        out = kUsbOwnReturnNone;
    } else {
        return false;
    }
    return true;
}

std::string formatUsbNodeStat(const UsbNodeStat& st) {
    char buf[128];
    if (!st.ok) {
        snprintf(buf, sizeof(buf), "stat failed: %s", errnoText(st.err).c_str());
    } else {
        snprintf(buf, sizeof(buf), "%04o %u:%u", st.mode, st.uid, st.gid);
    }
    return buf;
}

UsbNodeStat PosixUsbNodeOps::statNode(const std::string& path) {
    UsbNodeStat st;
#ifdef __linux__
    struct stat sb;
    if (::stat(path.c_str(), &sb) != 0) {
        st.err = errno;
        return st;
    }
    st.ok = true;
    st.uid = static_cast<unsigned>(sb.st_uid);
    st.gid = static_cast<unsigned>(sb.st_gid);
    st.mode = static_cast<unsigned>(sb.st_mode) & 07777U;
#else
    (void)path;
    st.err = ENOSYS;
#endif
    return st;
}

bool PosixUsbNodeOps::restoreNode(const std::string& path, unsigned uid, unsigned gid,
                                  unsigned mode, std::string& error_out) {
#ifdef __linux__
    if (::chown(path.c_str(), static_cast<uid_t>(uid), static_cast<gid_t>(gid)) != 0) {
        error_out = "chown: " + errnoText(errno);
        return false;
    }
    if (::chmod(path.c_str(), static_cast<mode_t>(mode & 07777U)) != 0) {
        error_out = "chmod: " + errnoText(errno);
        return false;
    }
    return true;
#else
    (void)path;
    (void)uid;
    (void)gid;
    (void)mode;
    error_out = "not supported on this platform";
    return false;
#endif
}

bool PosixUsbNodeOps::resetNode(const std::string& path, std::string& error_out) {
#ifdef __linux__
    int fd;
    do {
        fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOCTTY);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        error_out = "open: " + errnoText(errno);
        return false;
    }
    int rc;
    do {
        rc = ::ioctl(fd, USBDEVFS_RESET, 0);
    } while (rc < 0 && errno == EINTR);
    const int err = errno;
    ::close(fd);
    if (rc < 0) {
        error_out = "USBDEVFS_RESET: " + errnoText(err);
        return false;
    }
    return true;
#else
    (void)path;
    error_out = "not supported on this platform";
    return false;
#endif
}

UsbOwnIsolation::UsbOwnIsolation()
    : flag_(std::string(), kTag),
      give_back_(kUsbOwnReturnReset),
      ops_(NULL),
      posix_ops_(),
      bmw_stat_(),
      bmw_node_(),
      current_node_() {}

UsbOwnIsolation::~UsbOwnIsolation() { release("daemon exit", true); }

UsbNodeOps& UsbOwnIsolation::ops() {
    return ops_ != NULL ? *ops_ : static_cast<UsbNodeOps&>(posix_ops_);
}

void UsbOwnIsolation::configure(const std::string& flag_path, UsbOwnReturn give_back,
                                UsbNodeOps* ops) {
    release("reconfigured", true);
    flag_.setPath(flag_path);
    give_back_ = give_back;
    ops_ = ops;
    bmw_stat_ = UsbNodeStat();
    bmw_node_.clear();
    current_node_.clear();
}

void UsbOwnIsolation::rememberBmwNode(const UsbDeviceInfo& info) {
    if (info.dev_path.empty()) {
        return;
    }
    const UsbNodeStat st = ops().statNode(info.dev_path);
    if (st.ok && !st.isolated()) {
        bmw_stat_ = st;
        bmw_node_ = info.dev_path;
    }
}

void UsbOwnIsolation::acquire(const UsbDeviceInfo& info, const char* why) {
    if (!flag_.enabled()) {
        return;
    }
    if (!info.dev_path.empty()) {
        current_node_ = info.dev_path;
    }
    if (flag_.held()) {
        return;
    }
    char detail[200];
    snprintf(detail, sizeof(detail),
             "%s: %04x:%04x port=%s bus=%u dev=%u; new Apple USB nodes become 0600 root:root "
             "(BMW node was %s)",
             why, static_cast<unsigned>(info.vendor_id), static_cast<unsigned>(info.product_id),
             info.sysfs_name.empty() ? "?" : info.sysfs_name.c_str(),
             static_cast<unsigned>(info.bus_num), static_cast<unsigned>(info.dev_num),
             bmw_stat_.ok ? formatUsbNodeStat(bmw_stat_).c_str() : "unknown");
    if (!flag_.acquire(detail)) {
        CARPLAY_LOG_WARN(kTag,
                         "ownership flag not created: DDPServer may open and claim the iPhone "
                         "after the mode switch (wired CarPlay then needs ddp_handoff=1)");
    }
}

void UsbOwnIsolation::beforeModeSwitch(const UsbDeviceInfo& info) {
    if (!flag_.enabled()) {
        return;
    }
    rememberBmwNode(info);
    acquire(info, "before CarPlay mode switch");
}

void UsbOwnIsolation::beforeConfigurationSwitch(const UsbDeviceInfo& info) {
    if (!flag_.enabled()) {
        return;
    }
    acquire(info, "before SET_CONFIGURATION");
}

UsbNodeStat UsbOwnIsolation::onDeviceOpened(const UsbDeviceInfo& info, size_t config_count) {
    UsbNodeStat st;
    if (!flag_.enabled() || info.dev_path.empty()) {
        return st;
    }
    st = ops().statNode(info.dev_path);
    if (!flag_.held()) {
        if (st.ok && !st.isolated()) {
            bmw_stat_ = st;
            bmw_node_ = info.dev_path;
        }
        return st;
    }
    current_node_ = info.dev_path;
    if (st.isolated()) {
        CARPLAY_LOG_INFO(kTag,
                         "%s (%u configs): node %s -> isolated from BMW MediaPlayer (DDPServer "
                         "cannot open it)",
                         info.dev_path.c_str(), static_cast<unsigned>(config_count),
                         formatUsbNodeStat(st).c_str());
    } else {
        CARPLAY_LOG_WARN(kTag,
                         "%s (%u configs): node %s while %s exists -> NOT isolated (udev ownership "
                         "rule missing or not reloaded? `udevadm control --reload-rules`); "
                         "DDPServer can open and claim it",
                         info.dev_path.c_str(), static_cast<unsigned>(config_count),
                         formatUsbNodeStat(st).c_str(), flag_.path().c_str());
    }
    return st;
}

void UsbOwnIsolation::release(const char* reason, bool give_back) {
    if (!flag_.held()) {
        return;
    }
    const char* why = reason != NULL ? reason : "release";
    flag_.release(why);
    const std::string node = current_node_;
    current_node_.clear();
    if (!give_back || give_back_ == kUsbOwnReturnNone || node.empty()) {
        if (give_back && !node.empty()) {
            CARPLAY_LOG_INFO(kTag, "usb_own_return=none: %s left as is; replug the iPhone to give "
                                   "it back to BMW MediaPlayer",
                             node.c_str());
        }
        return;
    }
    const UsbNodeStat now = ops().statNode(node);
    if (!now.ok) {
        CARPLAY_LOG_INFO(kTag, "%s is gone (%s): nothing to give back", node.c_str(),
                         formatUsbNodeStat(now).c_str());
        return;
    }
    if (!now.isolated()) {
        CARPLAY_LOG_INFO(kTag, "%s is %s (not ours): left as is", node.c_str(),
                         formatUsbNodeStat(now).c_str());
        return;
    }
    UsbNodeStat target = bmw_stat_;
    std::string source = bmw_node_;
    if (!target.ok) {
        // Never saw a BMW-owned node (e.g. opened before udev's chmod). BMW's 99-ipod.rules gives
        // Apple nodes MODE="0666"; take owner/group from the bus's root hub node (same rules).
        const size_t slash = node.rfind('/');
        if (slash != std::string::npos) {
            const std::string hub = node.substr(0, slash) + "/001";
            const UsbNodeStat hub_st = ops().statNode(hub);
            if (hub_st.ok && hub != node) {
                target = hub_st;
                target.mode = 0666U;
                source = hub + " group, 99-ipod.rules MODE=0666";
            }
        }
    }
    if (target.ok) {
        std::string err;
        if (ops().restoreNode(node, target.uid, target.gid, target.mode, err)) {
            CARPLAY_LOG_INFO(kTag, "%s: restored BMW permissions %s (from %s)", node.c_str(),
                             formatUsbNodeStat(target).c_str(), source.c_str());
        } else {
            CARPLAY_LOG_WARN(kTag, "%s: restoring BMW permissions %s failed: %s", node.c_str(),
                             formatUsbNodeStat(target).c_str(), err.c_str());
        }
    } else {
        CARPLAY_LOG_WARN(kTag, "%s: BMW permissions unknown (never saw a BMW node); left %s",
                         node.c_str(), formatUsbNodeStat(now).c_str());
    }
    if (give_back_ != kUsbOwnReturnReset) {
        CARPLAY_LOG_INFO(kTag, "usb_own_return=chmod: BMW MediaPlayer gets the iPhone back at the "
                               "next replug");
        return;
    }
    std::string err;
    if (ops().resetNode(node, err)) {
        CARPLAY_LOG_INFO(kTag, "%s: USBDEVFS_RESET issued (one, bounded) so the iPhone "
                               "re-enumerates under BMW's udev rules (%s)",
                         node.c_str(), why);
    } else {
        CARPLAY_LOG_WARN(kTag, "%s: USBDEVFS_RESET failed: %s; replug the iPhone to give it back "
                               "to BMW MediaPlayer",
                         node.c_str(), err.c_str());
    }
}

}  // namespace platform
}  // namespace carplay
