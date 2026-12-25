#ifndef CARPLAY_PLATFORM_REVERSE_GEAR_HPP
#define CARPLAY_PLATFORM_REVERSE_GEAR_HPP

// Whether CarPlay steps aside for the reversing camera (#58).
//
// Two sources: the iDrive plugin ("gear <n>") and the car itself (EvoKnob, vMOST 05.00). Reverse
// wins: CarPlay is aside while either of them says so. Hidden without need is harmless, a covered
// camera is not, so neither source can bring the picture back against the other. Where the plugin
// does not load, the car is the only source; where the car does not answer, the plugin is.

#include <stdint.h>

namespace carplay {
namespace platform {

/// Reactor thread only.
class ReverseGear {
public:
    /// BMW keeps the camera picture for a while after reverse is left. The plugin waits until iDrive
    /// gives the focus back (at most HoldMachine::kCameraWaitS) before it passes the gear on. Without
    /// it nothing tells when the camera is gone, so CarPlay stays aside this long.
    static const int64_t kCameraHoldMs = 5000;

    explicit ReverseGear(int64_t camera_hold_ms = kCameraHoldMs)
        : camera_hold_ms_(camera_hold_ms),
          plugin_seen_(false),
          plugin_reverse_(false),
          car_reverse_(false),
          hold_until_ms_(0) {}

    void plugin(bool reverse) {
        plugin_seen_ = true;
        plugin_reverse_ = reverse;
    }

    void car(bool reverse, int64_t now_ms) {
        // With the plugin its own wait decides, as before.
        if (car_reverse_ && !reverse && !plugin_seen_) {
            hold_until_ms_ = now_ms + camera_hold_ms_;
        }
        car_reverse_ = reverse;
    }

    /// CarPlay steps aside.
    bool aside(int64_t now_ms) const {
        return plugin_reverse_ || car_reverse_ || now_ms < hold_until_ms_;
    }

    /// The same for the state file. The plugin takes a picture that goes away before it knows of
    /// reverse for the driver leaving CarPlay: it opens a menu and does not wait for the camera
    /// afterwards. It is told only what follows from its own gear.
    bool asideForStateFile(int64_t now_ms) const {
        return plugin_seen_ ? plugin_reverse_ : aside(now_ms);
    }

private:
    int64_t camera_hold_ms_;
    bool plugin_seen_;
    bool plugin_reverse_;
    bool car_reverse_;
    int64_t hold_until_ms_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_REVERSE_GEAR_HPP
