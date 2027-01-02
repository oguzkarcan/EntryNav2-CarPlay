#ifndef CARPLAY_PLATFORM_BT_MUSIC_RETURN_HPP
#define CARPLAY_PLATFORM_BT_MUSIC_RETURN_HPP

// The iPhone's music comes back after the driver has walked away and returned (wireless
// CarPlay with Bluetooth sound; no setting).
//
// iDrive stops its Bluetooth player when the phone goes out of range. Without CarPlay it starts it
// again by itself; with CarPlay running it does not, and the song plays without sound. Selecting the
// phone in Media connects route 0xC7 again, and so does the same request from here (seen in a car,
// 2026-12-27; the radio is 0x01).
//
// The same silence comes when the car has no source at all as CarPlay opens (seen in a car,
// 2026-12-28: iDrive had dropped the phone's music while carplayd was stopped). Then the route is
// asked for; a source that is there, such as the radio, is left alone. After a restart of the head unit
// CarPlay opens before the phone's music link is up, and a request at that moment is refused (seen in
// a car, 2026-12-28): so it waits for that link, and asks again after a refusal.
//
// Only while the iPhone says that it plays: a paused phone, or a driver who wants silence, is left alone.
// Pressing Play in a silent car asks too, however long CarPlay has been open. Music that stopped without
// the phone leaving was switched off in the car, so it stays off until Play is pressed again.
//
// libvmostclient keeps one connection per process, so a helper `carplayd --bt-music FD` watches the
// car's connection table and makes the request.

#include <stdint.h>
#include <sys/types.h>

#include <string>
#include <vector>

#include "carplay/platform/vmost_client.hpp"

namespace carplay {
namespace platform {

static const uint16_t kAudioRouteBtMusic = 0xC7U;

/// When to ask for the route. Pure state machine.
class BtMusicKeeper {
public:
    static const int64_t kLinkGoneMs = 10000;   // music and Bluetooth end within this: walked away
    static const int64_t kOtherSourceMs = 3000; // something new plays this long: the driver's choice
    static const int64_t kSettleMs = 8000;      // the phone is back for this long
    static const int64_t kRetryMs = 5000;
    static const unsigned kTries = 3U;
    static const int64_t kOpenSettleMs = 8000;   // CarPlay's link is up for this long
    static const int64_t kOpenQuietMs = 3000;    // and the car has had no source for this long
    static const int64_t kOpenLinkMs = 3000;     // and the phone's music link is up for this long
    static const int64_t kOtherLongMs = 30000;   // another source this long: silence after it is meant
    static const int64_t kPlayMs = 2000;         // the iPhone has been playing for this long
    static const int64_t kPauseMs = 3000;        // a shorter gap is only the next song

    BtMusicKeeper();
    void onLink(bool up, int64_t now_ms);
    /// CarPlay's own Bluetooth link is up. Only the first one since the start counts.
    void onCarPlay(int64_t now_ms);
    /// The iPhone says it plays. Nothing is asked for while it does not.
    void onPhonePlaying(bool playing, int64_t now_ms);
    void onTable(const std::vector<uint16_t>& table, int64_t now_ms);
    /// True when the request is due now; counts it.
    bool takeRequest(int64_t now_ms);
    /// The same for a car without any source while CarPlay runs; true at most kTries times, until Play
    /// is pressed again.
    bool takeOpenRequest(int64_t now_ms);
    /// The answer to that request. Only after a refusal, or none, it may be asked again.
    void onOpenAnswer(bool granted, int64_t now_ms);
    bool waiting() const { return lost_ && link_lost_; }

private:
    bool link_up_;
    int64_t link_since_ms_;
    bool playing_;
    std::vector<uint16_t> others_;  // connections beside the phone's music
    bool phonePlays(int64_t now_ms) const;

    bool phone_playing_;
    int64_t phone_since_ms_;
    int64_t source_since_ms_;  // -1 = the car has no source
    bool lost_;
    int64_t lost_ms_;
    bool link_lost_;  // the Bluetooth link ended together with the music
    int64_t other_since_ms_;
    unsigned tries_;
    int64_t next_ms_;
    int64_t open_since_ms_;   // -1 = CarPlay has not opened yet
    int64_t quiet_since_ms_;  // -1 = the car has a source, or the table was not read yet
    bool open_done_;
    unsigned open_tries_;
    int64_t open_next_ms_;
};

/// Serves `fd` until it closes. carplayd sends 'U' / 'D' (the phone's music link) and 'C' (CarPlay's link
/// is up), 'P' / 'S' (the iPhone plays or not), gets log text.
///
/// iDrive answers the request by opening its own Bluetooth player page over CarPlay (screen 1013). The
/// HMI plugin returns from it by itself (HoldMachine::winBackRadioPage, seen in a car, 2027-01-01).
int btMusicHelperLoop(int fd, const VmostApi* api = NULL);
/// `carplayd --bt-music FD`.
int btMusicHelperMain(const char* fd_text);

/// carplayd's end. All methods: one thread, none blocks except stop() (bounded).
class BtMusicReturn {
public:
    BtMusicReturn();
    ~BtMusicReturn();
    bool start();
    /// The phone's music link: 1 up, 0 down, -1 not known (nothing seen since the start).
    /// `carplay`: CarPlay's own Bluetooth link is up.
    void tick(int link, bool carplay, bool playing);
    void stop();

private:
    BtMusicReturn(const BtMusicReturn&);
    BtMusicReturn& operator=(const BtMusicReturn&);
    int fd_;
    pid_t pid_;
    int told_;  // -1 = nothing yet
    bool told_carplay_;
    bool told_playing_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_BT_MUSIC_RETURN_HPP
