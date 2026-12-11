#ifndef CARPLAY_PLATFORM_IDRIVE_TOUCH_HPP
#define CARPLAY_PLATFORM_IDRIVE_TOUCH_HPP

// Derived from EntryNav2-Android-Auto 0.13.0-rc.16 & rc.18 hmiapp/idrive_touch.hpp & idrive_touch.cpp,
// PolyForm Noncommercial License 1.0.0.
//
// Switches iDrive's own touchscreen off while CarPlay is on screen (with its blank holder state
// or without it if iDrive refused the blank state over a screen such as Bluetooth audio), on
// head units that keep UDP port 30567 to themselves (software 202402191339). There, EvoTouch
// can only copy touches via AF_PACKET, so a tap on CarPlay also hit the hidden iDrive UI
// underneath. Uses CHmiInputManager::enableTouchDevice(bool, ETouchDevice(1)) — the switch
// iDrive itself uses for its speed lock (variant 0x5389). Never touched when speed lock is
// coded, when the port is shared, when already disabled, or when any symbol is missing.
// GCC 4.7.2 -std=gnu++0x compatible.

#include <stddef.h>
#include <stdint.h>

#ifndef _WIN32
#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#ifndef SO_REUSEPORT
#define SO_REUSEPORT 15
#endif

namespace carplay {
namespace platform {

// ETouchDevice index of the touchscreen (CTouchDataClient::speedlockTouchCID).
static const int kIdriveTouchScreenDevice = 1;

// Variant ID for touchscreen speed lock (CTouchService::onSpeedLockChanged).
static const unsigned kCodingVariantCidSpeedLock = 0x5389U;

struct IdriveTouchSwitch {
    void* manager;
    void (*enable)(void* manager, bool on, int device);
    bool (*is_enabled)(void* manager, int device);
    int speed_lock_coded;  // 0 = not coded, 1 = coded, -1 = unknown/unreadable

    IdriveTouchSwitch()
        : manager(NULL), enable(NULL), is_enabled(NULL), speed_lock_coded(-1) {}
};

/// Returns true when iDrive holds UDP 30567 exclusively (bind with SO_REUSEADDR|SO_REUSEPORT
/// fails with EADDRINUSE, as seen on software 202402191339).
inline bool touchPortKeptOnHost(uint16_t port = 30567U) {
#ifndef _WIN32
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return false;
    }
    const int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    const bool kept =
        (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 && errno == EADDRINUSE);
    close(s);
    return kept;
#else
    (void)port;
    return false;
#endif
}

class TouchSwitchHolder {
public:
    enum Action {
        kNothing = 0,
        kTurnedOff = 1,
        kTurnedOn = 2,
        kHandedBack = 3,
        kTakenAgain = 4
    };

    TouchSwitchHolder()
        : sw_(), holding_(false), handed_back_(false), unheld_polls_(0U), covered_polls_(0U) {}

    void set(const IdriveTouchSwitch& sw) { sw_ = sw; }

    // All symbols found and touchscreen speed lock is explicitly not coded.
    bool usable() const {
        return sw_.manager != NULL && sw_.enable != NULL && sw_.is_enabled != NULL &&
               sw_.speed_lock_coded == 0;
    }

    bool holding() const { return holding_; }
    bool handedBack() const { return handed_back_; }

    Action shown(bool visible, bool kept_aside, bool (*port_kept)()) {
        if (!visible) {
            covered_polls_ = 0U;
            handed_back_ = false;
            return release();
        }
        if (kept_aside) {
            return kNothing;
        }
        return takeOff(port_kept);
    }

    Action shown(bool visible, bool (*port_kept)()) {
        return shown(visible, false, port_kept);
    }

    // CarPlay's picture is about to come back on screen (HoldIo::pictureBack): turn iDrive touch
    // off immediately while the blank page is shown, before the picture appears.
    Action back(bool page_visible, bool (*port_kept)()) {
        if (!page_visible) {
            return kNothing;
        }
        return takeOff(port_kept);
    }

    // Status poll (once per second): whether state 13 is shown, and whether CarPlay's picture is
    // on top (HoldMachine::pictureOnTop). With the blank page shown: off while picture is on top,
    // handed back to iDrive at the second poll in a row with picture aside (camera/PDC/popup).
    // Without the blank page: off from the second poll in a row with picture on top; on otherwise.
    Action poll(bool page_visible, bool on_top, bool (*port_kept)()) {
        if (page_visible) {
            unheld_polls_ = 0U;
            if (on_top) {
                return takeOff(port_kept);
            }
            if (++covered_polls_ < 2U || !holding_) {
                return kNothing;
            }
            release();
            handed_back_ = true;
            return kHandedBack;
        }
        covered_polls_ = 0U;
        handed_back_ = false;
        if (!on_top) {
            unheld_polls_ = 0U;
            return release();
        }
        if (++unheld_polls_ < 2U) {
            return kNothing;
        }
        return takeOff(port_kept);
    }

    Action release() {
        handed_back_ = false;
        if (!holding_) {
            return kNothing;
        }
        sw_.enable(sw_.manager, true, kIdriveTouchScreenDevice);
        holding_ = false;
        return kTurnedOn;
    }

private:
    Action takeOff(bool (*port_kept)()) {
        covered_polls_ = 0U;
        const bool again = handed_back_;
        handed_back_ = false;
        if (holding_ || !usable() || port_kept == NULL || !port_kept() ||
            !sw_.is_enabled(sw_.manager, kIdriveTouchScreenDevice)) {
            return kNothing;
        }
        sw_.enable(sw_.manager, false, kIdriveTouchScreenDevice);
        holding_ = true;
        return again ? kTakenAgain : kTurnedOff;
    }

    IdriveTouchSwitch sw_;
    bool holding_;
    bool handed_back_;
    unsigned unheld_polls_;
    unsigned covered_polls_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_IDRIVE_TOUCH_HPP
