#ifndef CARPLAY_PLATFORM_USB_CONFIG_HOLD_HPP
#define CARPLAY_PLATFORM_USB_CONFIG_HOLD_HPP

// USB configuration "hold" flag for the BMW udev revert rule (Visit 6).
//
// The head unit's /etc/udev/rules.d/99-ipod.rules runs a RUN= command for every `usb` uevent of
// an Apple 05ac:12[0-9a][0-9a-f] device whose bConfigurationValue is not 2, and that command
// writes 2 back to sysfs. It reverts our SET_CONFIGURATION(6) within ~50 ms. The installer adds
// an override rule (scripts/deploy/99-ipod_entrycarplay-usbcfg.rules) that sorts AFTER
// 99-ipod.rules and, ONLY while the flag file below exists, replaces the event's RUN list with a
// no-op for the same Apple devices. udev 206 evaluates `TEST=="<flag>"` per event, so creating
// the flag right before the configuration switch and removing it when the wired session ends
// restores BMW's exact behaviour.
//
// The flag lives on tmpfs (/run), so a crash can never leave it behind across a reboot.
// carplayd also removes any stale flag at startup, and the HMI app and the systemd unit remove
// it when carplayd exits.

#include <string>

#include "carplay/platform/service_contract.hpp"

namespace carplay {
namespace platform {

namespace usbcfg_hold {
// The hold flag itself is contract::kUsbCfgHoldFile ("/run/entry-carplayd-usbcfg-hold").
/// Override rule installed by scripts/deploy/install.sh.
static const char* const kRuleFile = "/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules";
/// BMW rule that reverts the Apple device to configuration 2 (never modified by us).
static const char* const kBmwIpodRuleFile = "/etc/udev/rules.d/99-ipod.rules";
}  // namespace usbcfg_hold

/// Creates / removes the hold flag. Not thread-safe (Reactor thread only). An empty path
/// disables the hold: acquire() and release() then do nothing.
class UsbConfigHold {
public:
    /// `tag` is the log tag (default "usbcfg-hold"; the USB ownership flag uses "usbown").
    explicit UsbConfigHold(const std::string& path = std::string(), const char* tag = NULL);
    ~UsbConfigHold();  // releases a held flag ("daemon exit")

    void setPath(const std::string& path);
    const std::string& path() const { return path_; }
    bool enabled() const { return !path_.empty(); }
    bool held() const { return held_; }

    /// Atomically creates the flag (temp file + rename) with a short diagnostic text. Idempotent:
    /// an already-held flag is rewritten. Returns false (and logs a warning) if it cannot be
    /// written; the caller continues and BMW's revert rule then applies as before.
    bool acquire(const std::string& detail);

    /// Removes the flag if this object created it. Logs the reason.
    void release(const char* reason);

    /// Startup / crash recovery: removes `path` if it exists (logs a warning). Returns true if a
    /// stale flag was found and removed.
    static bool removeStale(const std::string& path, const char* who, const char* tag = NULL);

private:
    UsbConfigHold(const UsbConfigHold&) = delete;
    UsbConfigHold& operator=(const UsbConfigHold&) = delete;

    std::string path_;
    const char* tag_;
    bool held_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_USB_CONFIG_HOLD_HPP
