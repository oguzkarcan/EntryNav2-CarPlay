#ifndef CARPLAY_PLATFORM_USB_PRESENCE_HPP
#define CARPLAY_PLATFORM_USB_PRESENCE_HPP

// alpha.11 (Visit 12): cheap sysfs check for "a new Apple USB device appeared", used while the
// wired bridge sits in its retry wait. Visit 12 lost the CarPlay-mode iPhone to bus-level
// drop-offs (`error -71`); it usually re-enumerated within a second, but the bridge waited out a
// 16 s / 30 s backoff timer. The probe reads only /sys/bus/usb/devices/<port>/{idVendor,busnum,
// devnum,removable}; it never opens /dev/bus/usb nodes.

#include <string>

namespace carplay {
namespace platform {

class UsbPresenceProbe {
public:
    virtual ~UsbPresenceProbe() {}
    /// "<port>@<busnum>/<devnum>" of the first (by port name) non-fixed Apple (05ac) device, or ""
    /// if none is present. A re-enumeration always changes devnum, so a changed signature means a
    /// new device instance.
    virtual std::string appleDeviceSignature() = 0;
};

class SysfsUsbPresenceProbe : public UsbPresenceProbe {
public:
    explicit SysfsUsbPresenceProbe(const std::string& sysfs_devices_root = "/sys/bus/usb/devices");
    virtual std::string appleDeviceSignature();

private:
    std::string root_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_USB_PRESENCE_HPP
