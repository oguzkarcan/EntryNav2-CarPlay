// EntryNav2-CarPlay hostapd U-APSD and 802.11n withdrawal helper for TI WL18xx wireless stability.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Derived from EntryNav2-Android-Auto 0.13.0-rc.12 (#255) and 0.13.0-rc.13 (#264),
// PolyForm Noncommercial License 1.0.0.
//
// BMW's wland writes `uapsd_advertisement_enabled=1` and `ieee80211n=1` to hostapd. On EntryNav2
// WL18xx chips, U-APSD power-save polling and 802.11n A-MPDU reordering can drop ~25% of frames
// or stall wireless media for seconds. We withdraw both via `hostapd_cli`:
//   1. `set uapsd_advertisement_enabled 0`
//   2. `set ieee80211n 0`
//   3. If beacon hasn't been rebuilt for this hostapd start (tracked by ctrl socket dev/ino and
//      persisted in /tmp/entry-carplayd-ap-rebuilt), issue `raw RELOAD` once — even if a phone
//      already auto-joined, so it disconnects once and rejoins without U-APSD or 802.11n. If the
//      hostapd start could not be identified (`start_known == false`), only RELOAD when `all_sta`
//      is empty so we never disconnect repeatedly.
//
// Pure header, GCC 4.7.2 -std=gnu++0x compatible.

#ifndef CARPLAY_PLATFORM_AP_UAPSD_HPP
#define CARPLAY_PLATFORM_AP_UAPSD_HPP

#include <stdio.h>

#ifndef _WIN32
#include <dirent.h>
#endif

#include <fstream>
#include <string>
#include <vector>

namespace carplay {
namespace platform {

enum UapsdWithdrawResult {
    kUapsdWithdrawnAndReloaded = 0,
    kUapsdAlreadyReloaded = 1,
    kUapsdSetOnlyStationPresent = 2,
    kUapsdReloadRefused = 3,
    kUapsdSetRefused = 4,
    kUapsdRejoined = 5
};

inline const char* uapsdWithdrawResultName(UapsdWithdrawResult r) {
    switch (r) {
        case kUapsdWithdrawnAndReloaded:
            return "U-APSD and 802.11n disabled, beacon rebuilt";
        case kUapsdRejoined:
            return "U-APSD and 802.11n disabled, beacon rebuilt (connected station rejoined)";
        case kUapsdAlreadyReloaded:
            return "U-APSD and 802.11n disabled (beacon already rebuilt for this hostapd start)";
        case kUapsdSetOnlyStationPresent:
            return "U-APSD and 802.11n disabled for new associations (station present; hostapd start unknown, skipped RELOAD)";
        case kUapsdReloadRefused:
            return "U-APSD and 802.11n disabled in memory (RELOAD refused)";
        case kUapsdSetRefused:
            return "hostapd refused U-APSD or 802.11n setting";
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

inline std::string formatHostapdSocketId(const HostapdSocketId& id) {
    if (!id.valid) {
        return std::string();
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%llu %llu\n", id.dev, id.ino);
    return std::string(buf);
}

inline bool parseHostapdSocketId(const std::string& text, HostapdSocketId& out) {
    unsigned long long d = 0ULL;
    unsigned long long i = 0ULL;
    char extra = '\0';
    if (sscanf(text.c_str(), "%llu %llu %c", &d, &i, &extra) != 2) {
        out = HostapdSocketId();
        return false;
    }
    out.dev = d;
    out.ino = i;
    out.valid = true;
    return true;
}

/// Counts stations on `wlan0` that still associated with 802.11n HT capabilities, reading
/// `<ieee80211_dir>/<phy>/netdev:wlan0/stations/<sta>/ht_capa` from mac80211 debugfs (kernel
/// memory only — never queries the WL18xx chip firmware). Returns -1 if unreadable.
inline int countHtStations(const std::string& ieee80211_dir,
                           const std::string& iface_name = "wlan0") {
#ifndef _WIN32
    DIR* phys = opendir(ieee80211_dir.c_str());
    if (phys == NULL) {
        return -1;
    }
    int count = -1;
    const dirent* phy = NULL;
    while ((phy = readdir(phys)) != NULL) {
        if (phy->d_name[0] == '.') {
            continue;
        }
        const std::string list =
            ieee80211_dir + "/" + phy->d_name + "/netdev:" + iface_name + "/stations";
        DIR* stations = opendir(list.c_str());
        if (stations == NULL) {
            continue;
        }
        if (count < 0) {
            count = 0;
        }
        const dirent* sta = NULL;
        while ((sta = readdir(stations)) != NULL) {
            if (sta->d_name[0] == '.') {
                continue;
            }
            std::ifstream cap((list + "/" + sta->d_name + "/ht_capa").c_str());
            std::string line;
            if (std::getline(cap, line)) {
                if (!line.empty() && line[line.size() - 1U] == '\r') {
                    line.erase(line.size() - 1U);
                }
                if (line == "ht supported") {
                    ++count;
                }
            }
        }
        closedir(stations);
    }
    closedir(phys);
    return count;
#else
    (void)ieee80211_dir;
    (void)iface_name;
    return -1;
#endif
}

namespace detail {

inline bool replyIsBlank(const std::string& reply) {
    return reply.find_first_not_of(" \t\r\n") == std::string::npos;
}

inline bool replyIsOk(const std::string& reply) {
    const size_t last = reply.find_last_not_of(" \t\r\n");
    return last != std::string::npos && reply.compare(0U, last + 1U, "OK") == 0;
}

}  // namespace detail

/// Runs up to 4 `hostapd_cli` commands via `cli_fn(args, reply_out)`:
///   1. `set uapsd_advertisement_enabled 0`
///   2. `set ieee80211n 0`
///   3. `all_sta` (unless `beacon_rebuilt` is already true)
///   4. `raw RELOAD` (when empty, OR once per known hostapd start even if a station is present)
template <typename CliFn>
UapsdWithdrawResult withdrawHostapdUapsd(CliFn cli_fn,
                                         bool beacon_rebuilt = false,
                                         bool start_known = true) {
    static const char* const kSettings[2] = {"uapsd_advertisement_enabled", "ieee80211n"};
    std::string reply;
    for (int i = 0; i < 2; ++i) {
        std::vector<std::string> set_args;
        set_args.push_back("set");
        set_args.push_back(kSettings[i]);
        set_args.push_back("0");
        reply.clear();
        if (!cli_fn(set_args, reply) || !detail::replyIsOk(reply)) {
            return kUapsdSetRefused;
        }
    }
    if (beacon_rebuilt) {
        return kUapsdAlreadyReloaded;
    }

    std::vector<std::string> sta_args;
    sta_args.push_back("all_sta");
    reply.clear();
    const bool sta_ok = cli_fn(sta_args, reply);
    const bool empty = sta_ok && detail::replyIsBlank(reply);
    if (!empty && !start_known) {
        return kUapsdSetOnlyStationPresent;
    }

    std::vector<std::string> reload_args;
    reload_args.push_back("raw");
    reload_args.push_back("RELOAD");
    reply.clear();
    if (!cli_fn(reload_args, reply) || !detail::replyIsOk(reply)) {
        return kUapsdReloadRefused;
    }
    return empty ? kUapsdWithdrawnAndReloaded : kUapsdRejoined;
}

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_AP_UAPSD_HPP
