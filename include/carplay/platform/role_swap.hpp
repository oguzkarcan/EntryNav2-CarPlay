#ifndef CARPLAY_PLATFORM_ROLE_SWAP_HPP
#define CARPLAY_PLATFORM_ROLE_SWAP_HPP

// USB role swap for 2-in-1 wireless CarPlay dongles (05ac:12a8 that reject 0xC0/0x52 but answer
// 0xC0/0x53): the head unit becomes the USB device (iAP2 + CDC-NCM gadget), the dongle the host.
//
// RoleSwapUsbHost wraps the normal UsbHost. UsbCarPlayBridge keeps using one UsbHostInterface: when
// the device rejects the CarPlay mode switch but offers a role swap, the wrapper answers "accepted",
// closes every handle on the device, and later reports a synthetic device that has the iAP2 and NCM
// interfaces. Endpoint traffic goes through socketpairs to a helper process
// (`carplayd --role-swap-helper`), which owns all kernel state and always restores host mode.
//
// Only with the menu setting "Wireless dongle" (<data_dir>/wireless_dongle). A file, not a
// carplay.conf key: older carplayd builds refuse to start on unknown keys, and going back to one
// must stay possible. <data_dir>/role_swap.disabled: the head unit restarted during two attempts
// with no stable session in between; ticking the setting again deletes it.

#include <stddef.h>
#include <stdint.h>

#include <deque>
#include <string>
#include <vector>

#include "carplay/platform/reactor.hpp"
#include "carplay/platform/usb_host.hpp"

namespace carplay {
namespace platform {

namespace role_swap {

static const char* const kOptionsFile = "role_swap";
static const char* const kTrialFile = "role_swap.trial";
static const char* const kDisabledFile = "role_swap.disabled";
static const char* const kResetFile = "role_swap.reset";  // one restart, no stable session since
static const char* const kLockFile = "/run/entry-carplayd-rswap.lock";
static const char* const kBootIdFile = "/proc/sys/kernel/random/boot_id";
// The kernel's device-mode side of the OTG port. Present in host mode too; missing on firmware
// that configures the port as host only (201708081739), where a role swap can never work.
static const char* const kUdcNode = "/sys/class/udc/48890000.usb";
static const char* const kHelperFlag = "--role-swap-helper";

// Control socket, helper -> carplayd: first byte of each message.
static const uint8_t kMsgReady = 'R';  // + u32 LE: largest NTB the dongle accepts
static const uint8_t kMsgLost = 'X';   // + reason text: session over, helper restores host mode
static const uint8_t kMsgLog = 'L';    // + text
// Data sockets, helper -> carplayd: first byte of each message (the other direction is raw data).
static const uint8_t kDataIn = 'd';
static const uint8_t kDataSent = 'k';
static const uint8_t kDataFailed = 'e';

static const size_t kMaxTransfer = 16384U;

/// True if role swaps are off. A trial file from another boot means that the head unit restarted in
/// the first minute of a session. The swap is not always the cause (a restart by the driver or a
/// power cut looks the same), so the first time only kResetFile is written and swaps stay allowed.
/// A second time without markStable() in between writes the disabled file. Also true if that file
/// already exists, and at once if a boot id is unknown.
bool checkDisabled(const std::string& data_dir, const std::string& boot_id);
/// The session outlived the risky time: deletes the trial file and forgets an earlier restart.
void markStable(const std::string& data_dir);
std::string readBootId(const std::string& path = kBootIdFile);

/// USB interface number to identify with in iAP2. The optional options file may contain "iface=N" to try
/// another number on the car without a new build; otherwise `def`.
uint8_t carPlayInterface(const std::string& data_dir, uint8_t def);

/// Bulk IN of an exact multiple of the packet size would not end the host's read, and FunctionFS
/// zero-length writes are untested on this kernel. An iAP2 chunk is sent as two transfers and an
/// NTB gets the one pad byte that NCM 1.0 allows; these return the first part / padded length.
size_t iap2FirstPart(size_t len);
size_t ntbPaddedLength(size_t len, size_t max_ntb);

/// Validates and patches `g_ffs.ko` in-place so `ffs_do_descs()` accepts unknown descriptors.
/// Supports the pinned reference build and other `3.12.25-FR21.0` builds via ELF32 `.text` /
/// `ffs_do_descs` matching (requiring a single unique match).
bool patchGffsModuleBuffer(std::vector<uint8_t>& bytes, std::string& error_out);

/// For the log when g_ffs cannot be unloaded (issue #72). Linux only; they only read.
/// Use count of a module in the text of /proc/modules, or "not loaded".
std::string moduleUseCount(const std::string& proc_modules, const std::string& name);
/// errno values of repeated calls (0 = success) as "ok x1, Invalid argument x29".
std::string summarizeErrnos(const std::vector<int>& results);
/// One line each: use count, modules using it and controller state; the FunctionFS mounts of the
/// own and of every other mount namespace; the processes with a file or directory of it open.
/// `proc` and `sys` are "/proc" and "/sys" except in tests.
std::vector<std::string> describeGffsUse(const std::string& proc, const std::string& sys,
                                         const std::string& ffs_dir);

}  // namespace role_swap

/// `carplayd --role-swap-helper CTL IAP NCM DATA_DIR [FFS_DIR]`. FFS_DIR: FunctionFS already
/// mounted, no module, role or mode step (QEMU dummy_hcd test).
int roleSwapHelperMain(int argc, char** argv);

/// Starts and watches the helper; faked in tests.
class RoleSwapLauncher {
public:
    virtual ~RoleSwapLauncher() {}
    /// fds_out: control, iAP2, NCM (SOCK_SEQPACKET, non-blocking), owned by the caller.
    virtual bool launch(int fds_out[3]) = 0;
    /// True while a helper (also one of an earlier carplayd) may still own the controller.
    virtual bool busy() = 0;
    /// False if the head unit's USB port has no device mode: a swap would only disconnect the dongle.
    virtual bool supported() = 0;
};

class ProcessRoleSwapLauncher : public RoleSwapLauncher {
public:
    explicit ProcessRoleSwapLauncher(const std::string& data_dir,
                                     const std::string& udc_node = role_swap::kUdcNode)
        : data_dir_(data_dir), udc_node_(udc_node), pid_(-1) {}
    virtual bool launch(int fds_out[3]);
    virtual bool busy();
    virtual bool supported();

private:
    std::string data_dir_;
    std::string udc_node_;
    int pid_;
};

class RoleSwapUsbHost : public UsbHostInterface, public TimerHandler {
public:
    /// `real` and `launcher` must outlive this object.
    RoleSwapUsbHost(UsbHostInterface& real, RoleSwapLauncher& launcher);
    virtual ~RoleSwapUsbHost();

    /// True from the accepted swap until host mode is back.
    bool swapped() const { return mode_ != kHost; }

    virtual bool start(Reactor& reactor, UsbHostListener* listener);
    virtual void stop();
    virtual bool isDeviceOpen() const;
    virtual const UsbDeviceInfo& currentDevice() const;
    virtual const usb::DeviceDescriptor& deviceDescriptor() const;
    virtual const std::vector<usb::ConfigurationDescriptor>& configurations() const;
    virtual bool setConfiguration(uint8_t config_value);
    virtual bool switchConfiguration(uint8_t target, uint8_t hint_active, bool detach_kernel,
                                     bool detach_usbfs, UsbClaimStatus& status_out,
                                     std::string& driver_out);
    virtual bool lastSwitchLeftBus() const;
    virtual bool claimInterface(uint8_t interface_number, bool detach_kernel_driver);
    virtual bool claimInterfaceWithStatus(uint8_t interface_number, bool detach_kernel,
                                          bool detach_usbfs, UsbClaimStatus& status_out,
                                          std::string& driver_out);
    virtual bool releaseInterface(uint8_t interface_number);
    virtual bool setInterface(uint8_t interface_number, uint8_t alt_setting);
    virtual bool resetDevice();
    virtual bool controlTransfer(uint8_t request_type, uint8_t request, uint16_t value,
                                 uint16_t index, std::vector<uint8_t>& data_io,
                                 uint32_t timeout_ms, int* actual_len_out = NULL);
    virtual bool readStringDescriptor(uint8_t string_index, std::string& out);
    virtual bool queryActiveConfiguration(uint8_t& config_value_out);
    virtual bool queryAppleUsbMode(std::vector<uint8_t>& mode_out);
    virtual bool requestCarPlayModeSwitch(const AppleCarPlaySwitchRequest& req);
    virtual uint64_t submitBulkIn(uint8_t endpoint, size_t max_bytes, void* user_ctx);
    virtual uint64_t submitBulkOut(uint8_t endpoint, const uint8_t* data, size_t len,
                                   bool zero_packet, void* user_ctx);
    virtual bool discardUrb(uint64_t urb_id);
    virtual void ignoreCurrentDevice();
    virtual void closeCurrentDevice();

    virtual void onTimer(uint32_t timer_id);

private:
    RoleSwapUsbHost(const RoleSwapUsbHost&) = delete;
    RoleSwapUsbHost& operator=(const RoleSwapUsbHost&) = delete;

    enum Mode {
        kHost,       // the wrapped UsbHost runs
        kPending,    // swap accepted, wrapped UsbHost stopped, helper not started yet
        kStarting,   // helper started, dongle has not configured the gadget yet
        kGadget,     // synthetic device reported
        kRestoring   // sockets closed, waiting for the helper to give the controller back
    };

    struct Urb {
        uint64_t id;
        uint8_t endpoint;
        void* ctx;
    };

    /// One data socket. All traffic of one endpoint pair.
    struct Channel : public IoHandler {
        RoleSwapUsbHost* owner;
        int fd;
        uint8_t in_ep;
        uint8_t out_ep;
        std::deque<Urb> in_waiting;                    // submitted Bulk IN without data yet
        std::deque<std::vector<uint8_t> > in_data;     // data without a Bulk IN yet
        std::deque<Urb> out_waiting;                   // sent or queued, not acknowledged
        std::deque<std::vector<uint8_t> > out_queue;   // not yet taken by the socket
        virtual void onReadable() { owner->onChannelReadable(*this); }
        virtual void onWritable() { owner->flushChannel(*this); }
        virtual void onError() { owner->onChannelReadable(*this); }
    };
    struct Control : public IoHandler {
        RoleSwapUsbHost* owner;
        int fd;
        virtual void onReadable() { owner->onControlReadable(); }
        virtual void onWritable() {}
        virtual void onError() { owner->onControlReadable(); }
    };

    void onControlReadable();
    void onChannelReadable(Channel& c);
    void flushChannel(Channel& c);
    void deliverIn(Channel& c);
    void launchHelper();
    void announceDevice(uint32_t dongle_ntb_max);
    void endSession(const char* why, bool notify);
    void closeSockets();
    void traceIap2(const char* dir, const uint8_t* data, size_t len);
    void scheduleTimer(int64_t delay_ms);
    void cancelTimer();
    Channel* channelFor(uint8_t endpoint);

    UsbHostInterface* real_;
    RoleSwapLauncher* launcher_;
    Reactor* reactor_;
    UsbHostListener* listener_;
    Mode mode_;
    uint32_t timer_;
    uint64_t next_id_;
    uint64_t session_;
    unsigned failed_swaps_;  // in a row without a byte from the dongle's network side
    bool gave_up_logged_;
    bool unsupported_logged_;
    uint32_t dongle_ntb_max_;
    unsigned traced_;  // iAP2 chunks logged in this session
    Control control_;
    Channel iap_;
    Channel ncm_;
    UsbDeviceInfo info_;
    usb::DeviceDescriptor desc_;
    std::vector<usb::ConfigurationDescriptor> configs_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_ROLE_SWAP_HPP
