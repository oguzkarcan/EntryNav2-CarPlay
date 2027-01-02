#ifndef CARPLAY_PLATFORM_NOW_PLAYING_LOG_HPP
#define CARPLAY_PLATFORM_NOW_PLAYING_LOG_HPP

// What the iPhone says is playing, as log lines (issue #49: "next" that starts the same song
// again). The iPhone sends an update about once a second while the clock runs; only a change is
// worth a line: another track, the same track from the start, play / pause.
//
// At a skip the clock goes back first and the new title comes in a later update, so a clock that
// goes back is only called "same track" once the next update has brought no new title.
//
// The title itself stays out of the log, which people post in public: a short number made from
// it is enough to tell two tracks apart.

#include <stdint.h>
#include <stdio.h>
#include <string>

#include "carplay/iap2_wire.hpp"

namespace carplay {
namespace platform {

class NowPlayingLog {
public:
    NowPlayingLog() { reset(); }

    void reset() {
        track_known_ = false;
        track_ = 0U;
        status_ = -1;
        elapsed_ms_ = -1;
        restart_was_ms_ = -1;
        undecodable_said_ = false;
    }

    /// The iPhone says that it plays (0 stopped, 1 playing, 2 paused). False until it has said so.
    bool playing() const { return status_ == 1; }

    /// Feeds one iAP2 NowPlayingUpdate (0x5001). True when `line_out` holds a line to log.
    bool feed(const iap2::Frame& frame, std::string& line_out) {
        // iAP2 NowPlayingUpdate: group 0 = media item (1 title, 4 duration in ms),
        // group 1 = playback (0 status, 1 elapsed time in ms). Updates carry only what changed.
        static const long kRestartMs = 3000;  // the clock fell back to within this of the start
        static const long kBackMs = 5000;     // ... from at least this much further on
        iap2::ParameterList root;
        if (!iap2::ParameterList::decode(frame.payload, root)) {
            if (undecodable_said_) {
                return false;
            }
            undecodable_said_ = true;
            char buf[96];
            snprintf(buf, sizeof(buf), "now playing: update of %u bytes could not be read",
                     static_cast<unsigned>(frame.payload.size()));
            line_out = buf;
            return true;
        }
        bool new_track = false;
        iap2::ParameterList item;
        std::string title;
        if (root.readGroup(0U, item) && item.readString(1U, title)) {
            const unsigned track = number(title);
            new_track = !track_known_ || track != track_;
            track_known_ = true;
            track_ = track;
        }
        int status = status_;
        long elapsed = -1;
        iap2::ParameterList playback;
        if (root.readGroup(1U, playback)) {
            uint8_t u8 = 0U;
            uint32_t u32 = 0U;
            if (playback.readU8(0U, u8)) {
                status = static_cast<int>(u8);
            }
            if (playback.readU32(1U, u32)) {
                elapsed = static_cast<long>(u32);
            }
        }
        const bool went_back = track_known_ && !new_track && elapsed >= 0 &&
                               elapsed <= kRestartMs && elapsed_ms_ >= elapsed + kBackMs;
        const bool status_changed = status != status_;
        const long was_ms = restart_was_ms_;  // from the update before this one
        const bool restarted = !new_track && was_ms >= 0;
        restart_was_ms_ = went_back ? elapsed_ms_ : -1;
        status_ = status;
        if (elapsed >= 0) {
            elapsed_ms_ = elapsed;
        } else if (new_track) {
            elapsed_ms_ = -1;
        }
        if (!new_track && !restarted && !status_changed) {
            return false;
        }
        char buf[160];
        if (new_track) {
            snprintf(buf, sizeof(buf), "now playing: another track, track %04x, status %d", track_,
                     status_);
        } else if (restarted) {
            snprintf(buf, sizeof(buf),
                     "now playing: same track from the start, track %04x (was at %ld s), status %d",
                     track_, was_ms / 1000, status_);
        } else {
            snprintf(buf, sizeof(buf), "now playing: status %d, track %04x at %ld s", status_,
                     track_, elapsed_ms_ < 0 ? -1L : elapsed_ms_ / 1000);
        }
        line_out = buf;
        return true;
    }

private:
    /// 16 bits of FNV-1a over the title: tells tracks apart, gives nothing away.
    static unsigned number(const std::string& title) {
        uint32_t h = 2166136261U;
        for (size_t i = 0U; i < title.size(); ++i) {
            h ^= static_cast<uint8_t>(title[i]);
            h *= 16777619U;
        }
        return static_cast<unsigned>((h ^ (h >> 16)) & 0xffffU);
    }

    bool track_known_;
    unsigned track_;
    int status_;
    long elapsed_ms_;
    long restart_was_ms_;  // where the clock was before it went back, not logged yet; -1: nothing
    bool undecodable_said_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_NOW_PLAYING_LOG_HPP
