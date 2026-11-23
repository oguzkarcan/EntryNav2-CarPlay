#ifndef CARPLAY_PLATFORM_USB_OWN_ISOLATE_HPP
#define CARPLAY_PLATFORM_USB_OWN_ISOLATE_HPP

// Visit 12 "Path A": keep BMW's DDPServer away from the iPhone's USB node while wired CarPlay
// owns it, so DDPServer (and with it BMW Bluetooth audio and the ResetMgr supervisor) can stay
// alive (ddp_handoff=0) without carplayd ever detaching DDPServer's usbfs claim.
//
// Visit 10 Test A2 (DDPServer alive, detach_usbfs_driver=1): 8/8 attempts lost the iPhone
// 175-250 ms after USBDEVFS_SETCONFIGURATION(6) (sysfs node gone, new devnum in default mode),
// while the same flow with DDPServer stopped kept configuration 6. DDPServer (uid auxmms, no
// capabilities) opens /dev/bus/usb/BBB/DDD itself, mode 0666 from BMW's 99-ipod.rules.
//
// Mechanism:
//   1. carplayd creates /run/entry-carplayd-usbown right BEFORE it sends the Apple 0xC0/0x52
//      CarPlay mode switch. The phone then re-enumerates as a NEW device node.
//   2. scripts/deploy/99-ipod_entrycarplay-usbcfg.rules gives every new Apple 05ac:12[0-9a][0-9a-f]
//      usb_device node `OWNER:="root", GROUP:="root", MODE:="0600"` while the flag exists (`:=`
//      is final for OWNER/GROUP/MODE in udev 206, so 99-security's GROUP="usbdev" cannot widen
//      it). devtmpfs already creates the node 0600 root, so DDPServer never gets a window.
//   3. carplayd (root) opens the 6-configuration device, nobody else holds a usbfs claim, and
//      SET_CONFIGURATION(6) needs no detach.
//   4. The flag stays across mode-switch re-enumeration, iPhone drop-outs and wired retries. It
//      is removed when carplayd stops (STOP, SIGTERM/SIGINT, daemon exit), when the wired bridge
//      gives up, and by the startup stale-flag cleanup.
//   5. Giving the device back (usb_own_return): the node permissions recorded from the iPhone's
//      pre-switch (BMW) node are restored on the current node (never seen: BMW's MODE 0666 with
//      the owner/group of the bus root hub node BBB/001), then, for `reset` (default), one
//      bounded USBDEVFS_RESET is issued so the phone re-enumerates under BMW's stock rules and
//      DDPServer sees a fresh device. If the phone stays in CarPlay mode after the reset, or with
//      `chmod`, BMW's iPod/USB audio source comes back at the next replug.

#include <stdint.h>

#include <string>

#include "carplay/platform/usb_config_hold.hpp"
#include "carplay/platform/usb_host.hpp"

namespace carplay {
namespace platform {

namespace usb_own {
/// Flag tested by the udev ownership rule (tmpfs: never survives a reboot).
static const char* const kFlagFile = "/run/entry-carplayd-usbown";
/// Marker that `carplayd --compat` looks for in the installed rule file.
static const char* const kRuleMarker = "entry-carplayd-usbown";
}  // namespace usb_own

enum UsbOwnReturn {
    kUsbOwnReturnReset = 0,  // restore BMW node permissions, then one USBDEVFS_RESET
    kUsbOwnReturnChmod,      // restore BMW node permissions only (BMW gets it at the next replug)
    kUsbOwnReturnNone        // leave the node as it is (replug needed)
};

const char* usbOwnReturnName(UsbOwnReturn r);
/// "reset" | "chmod" | "none".
bool parseUsbOwnReturn(const std::string& text, UsbOwnReturn& out);

struct UsbNodeStat {
    bool ok;
    unsigned uid;
    unsigned gid;
    unsigned mode;  // permission bits (& 07777)
    int err;        // errno when !ok

    UsbNodeStat() : ok(false), uid(0U), gid(0U), mode(0U), err(0) {}
    /// 0600 root:root: no BMW MediaPlayer process (auxmms/auxusb, no capabilities) can open it.
    bool isolated() const { return ok && uid == 0U && gid == 0U && (mode & 0077U) == 0U; }
};

/// "0600 0:0" style text (or "stat failed: <errno text>").
std::string formatUsbNodeStat(const UsbNodeStat& st);

/// File-system operations on /dev/bus/usb nodes (fakeable for host tests).
class UsbNodeOps {
public:
    virtual ~UsbNodeOps() {}
    virtual UsbNodeStat statNode(const std::string& path) = 0;
    /// chown + chmod. False + errno text on failure.
    virtual bool restoreNode(const std::string& path, unsigned uid, unsigned gid, unsigned mode,
                             std::string& error_out) = 0;
    /// open(O_RDWR) + USBDEVFS_RESET + close. False + errno text on failure.
    virtual bool resetNode(const std::string& path, std::string& error_out) = 0;
};

class PosixUsbNodeOps : public UsbNodeOps {
public:
    virtual UsbNodeStat statNode(const std::string& path);
    virtual bool restoreNode(const std::string& path, unsigned uid, unsigned gid, unsigned mode,
                             std::string& error_out);
    virtual bool resetNode(const std::string& path, std::string& error_out);
};

/// Owns the ownership flag and the give-back. Reactor thread only. An empty flag path disables
/// everything (conf `usb_own_isolate=0`, and the default for host tests).
class UsbOwnIsolation {
public:
    UsbOwnIsolation();
    ~UsbOwnIsolation();  // release("daemon exit", true)

    /// `ops` NULL = PosixUsbNodeOps (owned internally). Releases a held flag first.
    void configure(const std::string& flag_path, UsbOwnReturn give_back, UsbNodeOps* ops = NULL);

    bool enabled() const { return flag_.enabled(); }
    bool held() const { return flag_.held(); }
    UsbOwnReturn giveBackMode() const { return give_back_; }
    /// Node permissions recorded from the last non-isolated (BMW-owned) Apple node.
    const UsbNodeStat& bmwNodeStat() const { return bmw_stat_; }
    const std::string& currentNode() const { return current_node_; }

    /// Right before the Apple CarPlay mode switch on `info` (the pre-switch device): records the
    /// BMW permissions of its node and creates the flag.
    void beforeModeSwitch(const UsbDeviceInfo& info);

    /// Right before SET_CONFIGURATION on `info` (covers a phone that arrived in CarPlay mode
    /// without our switch: protects the next re-enumerations). Idempotent.
    void beforeConfigurationSwitch(const UsbDeviceInfo& info);

    /// Every Apple device the bridge opened. While held, logs the node's uid:gid mode so the car
    /// log proves 0600 root:root (or warns that DDPServer can open it). Returns the stat.
    UsbNodeStat onDeviceOpened(const UsbDeviceInfo& info, size_t config_count);

    /// End of ownership. Removes the flag; with `give_back`, restores the recorded BMW node
    /// permissions on the current node (if it still exists and is still isolated) and, for
    /// kUsbOwnReturnReset, issues one USBDEVFS_RESET. No-op if the flag is not held.
    void release(const char* reason, bool give_back);

private:
    UsbOwnIsolation(const UsbOwnIsolation&) = delete;
    UsbOwnIsolation& operator=(const UsbOwnIsolation&) = delete;

    void acquire(const UsbDeviceInfo& info, const char* why);
    void rememberBmwNode(const UsbDeviceInfo& info);
    UsbNodeOps& ops();

    UsbConfigHold flag_;
    UsbOwnReturn give_back_;
    UsbNodeOps* ops_;
    PosixUsbNodeOps posix_ops_;
    UsbNodeStat bmw_stat_;
    std::string bmw_node_;
    std::string current_node_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_USB_OWN_ISOLATE_HPP
