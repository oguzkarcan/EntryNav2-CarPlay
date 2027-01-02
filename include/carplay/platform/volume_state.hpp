// Derived from EntryNav2-Android-Auto 0.13.0-rc.6 platform/volume_state.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Pure volume-pill visibility state machine matching BMW HmiMain3D's
// CHmiVolumeIndicatorService / CDevVolumeControl semantics (no clock, no locks):
//   * AudioMaster (0x20.00 fkt 0xC08) reports front-display records in two slots
//     distinguished by `min`:
//       - min == 0 : main entertainment / Bluetooth volume controlled by the knob.
//       - min >  0 : interrupt/secondary source (ignored outside a call; call volume
//                    during an active HFP call, with its initial unsolicited status
//                    suppressed so starting a call never flashes a spurious pill). Outside a call it is the
//                    voice's volume (Siri, route prompts), shown only as a volume step changes it.
//   * Unchanged duplicate status frames are suppressed unless within kKeyWindowMs
//     (1000 ms) of a volume step or audio-knob press (so hitting min/max still shows).
//   * Pressing the center-console audio knob (0x15.0C fkt 0xC04, value 1) toggles
//     mute locally (AudioMaster does not change 0xC08 on mute); displayed value is
//     clamped to `min` so the pill renders the muted speaker. Any volume step clears mute.

#ifndef CARPLAY_PLATFORM_VOLUME_STATE_HPP
#define CARPLAY_PLATFORM_VOLUME_STATE_HPP

#include <stdint.h>

#include "carplay/platform/evo_knob.hpp"

namespace carplay {
namespace platform {

class VolumeState {
public:
    static const uint32_t kKeyWindowMs = 1000U;

    struct Shown {
        bool show;
        VolumeLevel level;

        Shown() : show(false), level() {}
    };

    VolumeState()
        : level_(),
          call_level_(),
          known_(false),
          muted_(false),
          in_call_(false),
          call_known_(false),
          voice_value_(0U),
          key_at_(0U),
          step_at_(0U) {}

    /// Processes a decoded AudioMaster 0x20.00 fkt 0xC08 front-display volume record.
    Shown level(const VolumeLevel& reported, uint32_t now_ms) {
        if (reported.min != 0U) {
            return in_call_ ? callLevel(reported, now_ms) : voiceLevel(reported, now_ms);
        }
        const bool changed = !known_ || reported.value != level_.value ||
                             reported.max != level_.max;
        level_ = reported;
        known_ = true;
        if (!changed && !recentKey(now_ms)) {
            return none();
        }
        return shown();
    }

    /// Processes a volume step from the center-console knob or steering wheel.
    void volumeKey(uint32_t now_ms) {
        muted_ = false;
        key_at_ = nz(now_ms);
        step_at_ = key_at_;
    }

    /// Processes an audio-knob press (0x15.0C fkt 0xC04 == 1): toggles mute.
    Shown audioButton(uint32_t now_ms) {
        muted_ = !muted_;
        key_at_ = nz(now_ms);
        return known_ ? shown() : none();
    }

    /// Updates active-call state from HMI CDS communication.callStatus0/1.
    void call(bool on) {
        if (on != in_call_) {
            call_known_ = false;
        }
        in_call_ = on;
    }

    bool known() const { return known_; }
    bool muted() const { return muted_; }
    bool inCall() const { return in_call_; }

private:
    Shown callLevel(const VolumeLevel& reported, uint32_t now_ms) {
        const bool changed = call_known_ &&
                             (reported.value != call_level_.value ||
                              reported.min != call_level_.min ||
                              reported.max != call_level_.max);
        call_level_ = reported;
        call_known_ = true;
        if (!changed && !recentKey(now_ms)) {
            return none();
        }
        Shown s;
        s.show = true;
        s.level = call_level_;
        return s;
    }

    Shown voiceLevel(const VolumeLevel& reported, uint32_t now_ms) {
        const bool changed = reported.value != voice_value_;
        voice_value_ = reported.value;
        if (!changed || step_at_ == 0U || static_cast<uint32_t>(now_ms - step_at_) > kKeyWindowMs) {
            return none();
        }
        Shown s;
        s.show = true;
        s.level = reported;
        return s;
    }

    static uint32_t nz(uint32_t t) { return t != 0U ? t : 1U; }

    bool recentKey(uint32_t now_ms) const {
        return key_at_ != 0U && static_cast<uint32_t>(now_ms - key_at_) <= kKeyWindowMs;
    }

    static Shown none() {
        return Shown();
    }

    Shown shown() const {
        Shown s;
        s.show = true;
        s.level = level_;
        if (muted_) {
            s.level.value = level_.min;
        }
        return s;
    }

    VolumeLevel level_;
    VolumeLevel call_level_;
    bool known_;
    bool muted_;
    bool in_call_;
    bool call_known_;
    unsigned voice_value_;
    uint32_t key_at_;   // last volume step or knob press
    uint32_t step_at_;  // last volume step
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_VOLUME_STATE_HPP
