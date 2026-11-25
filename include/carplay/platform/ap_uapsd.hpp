// EntryNav2-CarPlay hostapd U-APSD withdrawal helper for TI WL18xx wireless stability.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// BMW's wland writes `uapsd_advertisement_enabled=1` to hostapd. On EntryNav2 WL18xx chips,
// U-APSD power-save polling can stall wireless media frames for seconds. We withdraw U-APSD
// via `hostapd_cli`:
//   1. `set uapsd_advertisement_enabled 0` (immediate for new association responses)
//   2. If beacon hasn't been rebuilt for this hostapd instance (tracked by ctrl socket dev/ino)
//      AND `all_sta` returns blank (no station associated, so nobody is ever disconnected),
//      issue `raw RELOAD` to rebuild beacon/probe-response templates from in-memory config.
//
// Pure header, GCC 4.7.2 -std=gnu++0x compatible.

#ifndef CARPLAY_PLATFORM_AP_UAPSD_HPP
#define CARPLAY_PLATFORM_AP_UAPSD_HPP

#include <string>
#include <vector>

namespace carplay {
namespace platform {

enum UapsdWithdrawResult {
    kUapsdWithdrawnAndReloaded = 0,
    kUapsdAlreadyReloaded = 1,
    kUapsdSetOnlyStationPresent = 2,
    kUapsdReloadRefused = 3,
    kUapsdSetRefused = 4
};

inline const char* uapsdWithdrawResultName(UapsdWithdrawResult r) {
    switch (r) {
        case kUapsdWithdrawnAndReloaded:
            return "U-APSD disabled and beacon rebuilt";
        case kUapsdAlreadyReloaded:
            return "U-APSD disabled (beacon already rebuilt for this hostapd start)";
        case kUapsdSetOnlyStationPresent:
            return "U-APSD disabled for new associations (station present; skipped RELOAD)";
        case kUapsdReloadRefused:
            return "U-APSD disabled in memory (RELOAD refused)";
        case kUapsdSetRefused:
            return "hostapd refused U-APSD setting";
    }
    return "unknown";
}

struct HostapdSocketId {
    unsigned long long dev;
    unsigned long long ino;
    bool valid;

    HostapdSocketId() : dev(0ULL), ino(0ULL), valid(false) {}

    bool equals(const HostapdSocketId& other) const {
        return valid && other.valid && dev == other.dev && ino == other.ino;
    }
};

namespace detail {

inline bool replyIsBlank(const std::string& reply) {
    return reply.find_first_not_of(" \t\r\n") == std::string::npos;
}

inline bool replyIsOk(const std::string& reply) {
    const size_t last = reply.find_last_not_of(" \t\r\n");
    return last != std::string::npos && reply.compare(0U, last + 1U, "OK") == 0;
}

}  // namespace detail

/// Runs up to 3 `hostapd_cli` commands via `cli_fn(args, reply_out)`:
///   1. `set uapsd_advertisement_enabled 0`
///   2. `all_sta` (unless `beacon_rebuilt` is already true)
///   3. `raw RELOAD` (only if `all_sta` is empty)
template <typename CliFn>
UapsdWithdrawResult withdrawHostapdUapsd(CliFn cli_fn, bool beacon_rebuilt = false) {
    std::string reply;
    std::vector<std::string> set_args;
    set_args.push_back("set");
    set_args.push_back("uapsd_advertisement_enabled");
    set_args.push_back("0");
    if (!cli_fn(set_args, reply) || !detail::replyIsOk(reply)) {
        return kUapsdSetRefused;
    }
    if (beacon_rebuilt) {
        return kUapsdAlreadyReloaded;
    }

    std::vector<std::string> sta_args;
    sta_args.push_back("all_sta");
    reply.clear();
    if (!cli_fn(sta_args, reply) || !detail::replyIsBlank(reply)) {
        return kUapsdSetOnlyStationPresent;
    }

    std::vector<std::string> reload_args;
    reload_args.push_back("raw");
    reload_args.push_back("RELOAD");
    reply.clear();
    if (!cli_fn(reload_args, reply) || !detail::replyIsOk(reply)) {
        return kUapsdReloadRefused;
    }
    return kUapsdWithdrawnAndReloaded;
}

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_AP_UAPSD_HPP
