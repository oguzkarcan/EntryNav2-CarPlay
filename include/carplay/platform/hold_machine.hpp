#ifndef CARPLAY_PLATFORM_HOLD_MACHINE_HPP
#define CARPLAY_PLATFORM_HOLD_MACHINE_HPP

// Pure, testable iDrive RHMI screen-hold state machine, CDS JSON property parsers,
// and glibc-2.15-safe posix_spawn attribute helper for the EntryCarPlay HMI plugin.
//
// While CarPlay is drawn in its own LayerManager layer above iDrive, the physical knob and
// hard keys still reach whatever iDrive screen sits underneath unless iDrive is held on
// our inert blank state (state 13 in EntryCarPlay.xml).
//
// Pure logic: no BMW framework call, no file I/O, no wall-clock dependency. All side effects
// go through HoldIo so unit tests can drive every transition deterministically.

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#ifndef _WIN32
#include <signal.h>
#include <spawn.h>
#endif

#include "carplay/platform/evo_control.hpp"

namespace carplay {
namespace platform {

// ---- RHMI IDs matching hmiapp/EntryCarPlay.xml ----
namespace rhmi {

static const unsigned kMenuState = 10U;
static const unsigned kPreviewState = 11U;
static const unsigned kHelpState = 12U;
static const unsigned kCarPlayState = 13U;
static const unsigned kPopupState = 14U;

static const unsigned kHandlerFocus = 1U;
static const unsigned kHandlerVisible = 11U;

static const unsigned kEvGoHome = 50U;       // -> NativeStateID 1 (iDrive main menu)
static const unsigned kEvOpenMenu = 51U;     // -> state 10 (EntryCarPlay menu)
static const unsigned kEvHoldCarPlay = 52U;  // -> state 13 (blank hold state)
static const unsigned kEvOwnPopup = 53U;     // -> popupState 14

static const unsigned kActStart = 21U;
static const unsigned kActStop = 22U;
static const unsigned kActAutostart = 24U;
static const unsigned kActUsbCable = 26U;
static const unsigned kActKeepLogs = 27U;
static const unsigned kActCopyLogs = 28U;
static const unsigned kActUpdate = 29U;
static const unsigned kActDongle = 33U;
static const unsigned kActSpeakers = 49U;
static const unsigned kActKombi = 54U;

static const unsigned kEntryTextModel = 3U;
static const unsigned kEntryImageModel = 4U;
static const unsigned kTextDefault = 1U;
static const unsigned kTextConnecting = 2U;
static const unsigned kTextRebootForBt = 3U;
static const unsigned kTextUsbError = 4U;
static const unsigned kTextTrustPrompt = 5U;
static const unsigned kTextWifiError = 68U;
static const unsigned kImgEntryIcon = 55001U;
static const unsigned kImgSpinFirst = 55010U;
static const unsigned kSpinFrames = 8U;

static const unsigned kStartRowModel = 31U;
static const unsigned kTextStart = 10U;
static const unsigned kTextRowConnecting = 13U;
static const unsigned kTextRowOpen = 14U;
static const unsigned kTextRowRebootForBt = 18U;
static const unsigned kTextRowUsbError = 19U;
static const unsigned kTextRowTrustPrompt = 28U;
static const unsigned kTextRowWifiError = 69U;
static const unsigned kAutostartModel = 34U;
static const unsigned kUsbCableModel = 38U;
static const unsigned kKeepLogsModel = 41U;
static const unsigned kCopyLogsModel = 43U;
static const unsigned kUpdateModel = 44U;
static const unsigned kDongleModel = 45U;
static const unsigned kSpeakersModel = 47U;
static const unsigned kKombiModel = 55U;
static const unsigned kStartButton = 61U;
static const unsigned kStopButton = 62U;

static const unsigned kTextCopyLogs = 40U;
static const unsigned kTextCopyLogsBusy = 41U;
static const unsigned kTextCopyLogsDone = 42U;
static const unsigned kTextCopyLogsNoStick = 43U;
static const unsigned kTextCopyLogsNone = 44U;
static const unsigned kTextCopyLogsFailed = 45U;

static const unsigned kTextUpdate = 46U;
static const unsigned kTextUpdateChecking = 47U;
static const unsigned kTextUpdateInstall = 48U;
static const unsigned kTextUpdateOlder = 49U;
static const unsigned kTextUpdateReinstall = 50U;
static const unsigned kTextUpdateFinish = 51U;
static const unsigned kTextUpToDate = 52U;
static const unsigned kTextNoUpdate = 53U;
static const unsigned kTextUpdateInvalid = 54U;
static const unsigned kTextUpdateIncompatible = 55U;
static const unsigned kTextUpdateStopping = 56U;
static const unsigned kTextUpdateInstalling = 57U;
static const unsigned kTextUpdateRestarting = 58U;
static const unsigned kTextUpdateRestartByHand = 59U;
static const unsigned kTextUpdateFailed = 60U;
static const unsigned kTextUpdateIncomplete = 61U;
static const unsigned kTextUpdateBusy = 62U;
static const unsigned kTextUpdateNotOurs = 63U;
static const unsigned kTextUpdateNotNow = 64U;

static const unsigned kPropVisible = 3U;
static const unsigned kPropWaiting = 8U;

}  // namespace rhmi

// ---- CDS JSON integer field parser (no heap, safe on malformed input) ----
inline int cdsIntField(const char* text, const char* key, int def) {
    if (!text || !key) {
        return def;
    }
    char pat[48];
    const size_t kl = strlen(key);
    if (kl + 3U > sizeof(pat)) {
        return def;
    }
    pat[0] = '"';
    memcpy(pat + 1, key, kl);
    pat[kl + 1] = '"';
    pat[kl + 2] = '\0';
    const char* p = strstr(text, pat);
    if (!p) {
        return def;
    }
    p += kl + 2U;
    while (*p == ' ' || *p == ':') {
        ++p;
    }
    if (!(*p == '-' || (*p >= '0' && *p <= '9'))) {
        return def;
    }
    return atoi(p);
}

inline bool cdsCallActive(const char* text) {
    return cdsIntField(text, "state", 0) != 0;
}

inline int cdsGearValue(const char* text, int def = -1) {
    if (!text) {
        return def;
    }
    const int by_key = cdsIntField(text, "gear", -9999);
    if (by_key != -9999) {
        return by_key;
    }
    for (size_t i = 0; text[i] != '\0'; ++i) {
        if (text[i] >= '0' && text[i] <= '9') {
            return atoi(text + i);
        }
    }
    return def;
}

// ---- glibc 2.15 safe posix_spawnattr_t setup (excludes SIGKILL/SIGSTOP from sigdefault) ----
#ifndef _WIN32
inline int initServiceSpawnAttr(posix_spawnattr_t* at) {
    if (!at) {
        return -1;
    }
    int rc = posix_spawnattr_init(at);
    if (rc != 0) {
        return rc;
    }
    sigset_t none;
    sigset_t def;
    sigemptyset(&none);
    sigemptyset(&def);
    for (int s = 1; s < 32; ++s) {
        if (s != SIGKILL && s != SIGSTOP) {
            sigaddset(&def, s);
        }
    }
    rc = posix_spawnattr_setsigmask(at, &none);
    if (rc == 0) {
        rc = posix_spawnattr_setsigdefault(at, &def);
    }
    if (rc == 0) {
        rc = posix_spawnattr_setpgroup(at, 0);
    }
    if (rc == 0) {
        rc = posix_spawnattr_setflags(
            at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    }
    if (rc != 0) {
        posix_spawnattr_destroy(at);
    }
    return rc;
}
#endif

// ---- PopupPeek: detects when an iDrive popup covers our visible blank state ----
class PopupPeek {
public:
    enum Action {
        kNone = 0,
        kStart = 1,
        kEnd = -1
    };
    static const int kDriveModeSeconds = 6;

    PopupPeek() : peek_(false), decided_(false) {}

    Action step(bool covered, long now, long last_drive_mode) {
        if (!covered) {
            decided_ = false;
            if (!peek_) {
                return kNone;
            }
            peek_ = false;
            return kEnd;
        }
        // Passed over because of a driving mode change, but that no longer counts (a call came in).
        if (decided_ && (peek_ || last_drive_mode != 0)) {
            return kNone;
        }
        decided_ = true;
        if (last_drive_mode != 0 && now - last_drive_mode < kDriveModeSeconds) {
            return kNone;
        }
        peek_ = true;
        return kStart;
    }

    bool active() const { return peek_; }

private:
    bool peek_;
    bool decided_;
};

// iDrive's driving mode popup setting & forced-popup coding variant (0x519d).
// Each is 1 (on), 0 (off), or -1 (unread). Only when the setting is confirmed off and
// nothing forces the popup do we skip stepping CarPlay aside on driving mode changes.
inline bool driveModePopupExpected(int setting, int forced) {
    return !(setting == 0 && forced == 0);
}

/// visibleContext of iDrive's driving mode popup.
static const int kDriveModeScreen = 1695;

/// When the engine is switched off the car itself goes back to its default mode, without a popup. Car
/// logs of 2026-12-21/22 (F20): driving.mode 7 -> 3 in P, three times; 0 -> 3 with the gear unread (0).
/// Only the driver's own change brings the popup on screen.
inline bool driveModeResetByCar(int gear, int mode, int screen) {
    const bool parked = gear == 3 || gear == 0;
    return parked && (mode == 3 || mode == 0) && screen != kDriveModeScreen;
}

// ---- HoldMachine: keeps iDrive on blank state 13 while CarPlay is on screen ----
static const int kReverseGear = 2;
static const int kGearUnknown = -1000;
static const int kPdcUnknown = -1000;
static const int kParkAssistOn = 1;
static const int kScreenUnknown = -1;
/// iDrive numbers the screens of added apps from here (ours: 50002, 50004, 50006).
static const int kOurScreensFrom = 50000;
// hmi.graphicalContext visibleContext of iDrive's FM station page (auto-raised by AF tuner).
static const int kRadioStationScreen = 523;
// The same for DAB: iDrive opened it when Siri closed while the car's radio played (#32).
static const int kDabStationScreen = 883;
// iDrive's Bluetooth audio page. iDrive opened it over CarPlay at a cold start, when the phone's
// Bluetooth connected (#63).
static const int kBluetoothAudioScreen = 1013;
// hmi.graphicalContext visibleContext of iDrive's Media/Radio menu (auto-raised when audio leaves FM).
static const int kMediaMenuScreen = 20;
// iDrive's audio source popup after a MEDIA press. It takes the controller, CarPlay stays visible under it.
static const int kMediaPopupScreen = 2026;
// iDrive's incoming call popup (answer / decline), drawn over our blank state (issue #12).
static const int kIncomingCallScreen = 510;
// iDrive's "Active calls" page. While it has the focus a controller press ends the call (issue #24).
static const int kActiveCallsScreen = 508;
// iDrive's "Phone not connected" warning. The wheel's telephone key raises it over CarPlay, because
// iDrive gets the key as well and the phone is not paired with the car (F20 log of 2026-12-22).
static const int kPhoneWarningScreen = 666;
// iDrive's view of the parking sensors. It opens within the same second as sensors.PDCStatus 1 (logs of
// F20, F39 and F48); 693 follows while it closes.
static const int kSensorViewScreen = 692;
static const int kSensorViewClosingScreen = 693;

/// Whether a press of iDrive's key `code` (vehicle_coding.hpp) is CarPlay's alone while CarPlay's
/// picture is on top: carplayd opens an app with it. BACK is handled on its own (onIdriveGoBack).
inline bool opensCarPlayApp(unsigned code, bool in_call) {
    switch (code) {
        case 4: case 5: case 15: return true;  // MEDIA
        case 7: case 17: return true;          // NAV, MAP
        case 6: return !in_call;               // COM: iDrive's during a call over the car's Bluetooth
        default: return false;                 // MENU, OPTION and the tilts stay as they are
    }
}

/// carplayd's note about a key makes iDrive's next page give way to CarPlay, because it came from that
/// key. Not when iDrive never got the key: then the page is the driver's own wish. MEDIA counts
/// anyway, its popup can open by itself.
inline bool noteIsForNothing(const std::string& note, bool kept_from_idrive) {
    return kept_from_idrive && (note == "appkey BACK\n" || note == "appkey NAV\n" ||
                                note == "appkey MAP\n" || note == "appkey COM\n");
}

class HoldIo {
public:
    virtual void triggerEvent(unsigned event) = 0;
    virtual void ownPopup(bool open) = 0;
    virtual void send(const char* message) = 0;
    virtual void log(const char* line) = 0;
    virtual ServiceState readService() = 0;
    virtual bool appKeyAge(long* seconds) = 0;
    virtual bool appKeyIsMedia() { return false; }
    virtual void removeAppKey() = 0;
    virtual bool hardKeyAge(long* seconds) {
        (void)seconds;
        return false;
    }
    /// The wheel's telephone key was forwarded to the iPhone this long ago.
    virtual bool telKeyAge(long* seconds) {
        (void)seconds;
        return false;
    }
    virtual void removeTelKey() {}
    /// Called right before a control message that may let CarPlay's picture back on screen
    /// so iDrive's touchscreen can be turned off before the picture appears.
    virtual void pictureBack() {}

protected:
    ~HoldIo() {}
};

class HoldMachine {
public:
    static const int kMaxHoldTries = 8;
    static const int kMenuRouteTries = 3;
    static const int kDriveModeQuietS = 15;
    static const int kAppKeyS = 2;
    static const int kCallEndS = 10;
    static const int kCameraWaitS = 15;
    // With the sensors on CarPlay needs iDrive to be on one of our pages: after this many polls (1 Hz)
    // on something else, which may be their view under any number, they win over the driver's choice.
    // In the F39 log every request to leave the view had been refused 7 s after the choice. The driving
    // mode popup (1695) had the focus for 8 or 9 s in every log: it must not end the choice.
    static const int kParkAwayPolls = 10;
    // Our page has to keep the focus for this many polls before that means "the sensor view is gone"
    // when iDrive did not say so (693). A focus message can be late and tell of a popup that closed
    // before the view opened.
    static const int kParkSettlePolls = 4;
    // CarPlay's picture was let back, but holding_ waits for the poll that sees it. The first one can
    // still have read what carplayd said before. R in between must not lose the wait for the camera.
    static const int kHeldPolls = 2;
    static const long kMenuRefireMs = 80;
    static const int kHardKeyS = 6;
    static const int kRadioBacksMax = 4;
    static const int kRadioWindowS = 10;
    // Slightly before the daemon's 120 s popup safety limit returns CarPlay over an open popup.
    static const int kPopupAsideS = 115;
    // During a call: how often iDrive is asked to give the controller back to CarPlay.
    static const int kCallReclaims = 3;
    // ...and how long CarPlay must have kept the controller in a call for a later return of the
    // call screen to count as new, with its own tries (#24).
    static const int kCallHeldS = 5;
    // iDrive opens Media/Radio this soon after the car connected CarPlay's music (the 8 times in
    // logs: within about a second); the margin before it covers the two arriving out of order.
    static const long kSourceJumpMs = 1500;
    static const long kSourceJumpEarlyMs = 500;
    // The audio helper may tell about it late, but later than this the menu stays closed.
    static const long kMenuReturnMs = 2500;

    explicit HoldMachine(HoldIo& io);

    // CDS car signals
    void callChanged(bool in_call, long now);
    void gearChanged(int gear);
    /// Returns true if the caller should forward `gear` immediately; false while waiting
    /// for the reverse camera to finish leaving the screen (upstream #114).
    bool gearChanged(int gear, long now);
    void pdcChanged(int status);
    void driveModeChanged(long now);
    void screenChanged(int screen);

    // User / menu requests
    void showAndHold(const char* why, long now);
    void requestShow();

    // RHMI state focus / visibility notifications
    void carPlayFocus(bool focused);
    void carPlayVisible(bool visible, long now);
    void menuFocus(unsigned state, bool focused, long now, long now_ms);

    /// Our menu lost the focus: was it iDrive, opening Media/Radio because the car connected
    /// CarPlay's music at `source_ms` (0 = unknown)? Then the menu is opened again, once.
    enum MenuReturn {
        kMenuStays,    // nothing (more) to do
        kMenuAskAgain, // not known yet
        kMenuReturned
    };
    MenuReturn returnToMenu(long source_ms, long now_ms);

    // 1 Hz status poll
    void tellService(const ServiceState& service);
    void poll(const ServiceState& service, long now, int64_t now_ms = -1);

    /// iDrive's MEDIA popup is asked to give the controller back: once by poll(), then by this, called
    /// every kMediaRetryMs while mediaRetryPending(). The CarPlay picture hides the popup meanwhile and
    /// a press would reach it unseen, so after kMediaWindowMs the popup is shown instead.
    static const unsigned kMediaRetryMs = 500U;
    static const unsigned kMediaWindowMs = 1000U;
    bool mediaRetryPending() const { return media_deadline_ms_ != 0; }
    void retryMediaFocus(const ServiceState& service, int64_t now_ms);

    bool holding() const { return holding_; }
    bool blankShown() const { return cp_visible_ && !menu_focused_; }
    bool popupPeek() const { return popup_.active(); }
    bool waiting() const { return waiting_; }
    bool parkAssistOwns() const { return pdc_ == kParkAssistOn && !park_dismissed_; }
    bool cameraWins() const { return gear_ == kReverseGear || gear_pending_ || parkAssistOwns(); }
    bool popupAside() const { return popup_.active() && !popup_lapsed_; }
    bool pictureKeptAside() const { return cameraWins() || popupAside(); }
    bool pictureOnTop(const ServiceState& service) const {
        return service.onScreen() && !pictureKeptAside();
    }

private:
    /// What iDrive last said about its sensor view. Another iDrive screen ends it at once, our page or menu
    /// ends an open view once it has kept the focus.
    enum SensorView {
        kViewNone = 0,
        kViewOpen,        // 692. Not the same as screen_: our own popup changes that one under the view
        kViewChosenOver,  // ...and CarPlay came back over it since: only another 692 is news
        kViewClosing      // 693, and our page may get the focus back now
    };
    enum CallStep {
        kCallIdle = 0,
        kCallOwnPopup,    // our own popup is open over iDrive's call screen
        kCallAskedUnder   // event 52 sent under our popup, popup closed
    };

    void fireHold(const char* why, long now);
    void holdViaMenu(const char* why, long now);
    void closeOwnPopup();
    void dropOwnPopup();
    bool appKeyRecent();
    bool keepForAppKey(const char* why, long now);
    bool winBackRadioPage(long now);
    void flushGear(const char* why);
    void leaveParkAssist(const char* why);
    void sensorsTakeBack(const char* why);
    void noteSensorView();
    void leaveParkAssistWhenBack();
    bool steppingAside(bool overlay) const;
    void callScreenTakesOver();
    bool callUp() const {
        return in_call_ || screen_ == kIncomingCallScreen || call_step_ != kCallIdle ||
               phone_warning_;
    }
    bool ringStaysInCarPlay() const;
    bool callStaysInCarPlay() const;
    void notePhoneWarning();
    void stepCall(bool covered, long now);
    void updatePopupPeek(bool covered, bool overlay, long now);
    void letPictureBack();
    void beginWait(long now);
    void askWithoutHold(long now);
    void bringIdrive(const ServiceState& service, long now);
    void say(const char* fmt, ...);

    bool mediaPopupCovers(const ServiceState& service) const;

    HoldIo& io_;
    int64_t media_deadline_ms_;  // 0 = no MEDIA popup is being asked to go
    PopupPeek popup_;
    long popup_since_;
    bool popup_lapsed_;

    bool menu_focused_;
    bool cp_visible_;
    bool cp_focused_;

    bool holding_;
    bool hide_sent_;  // iDrive left our page and carplayd was asked to hide, not yet to show again
    bool cp_seen_;
    bool hold_gave_up_;
    bool prev_overlay_;
    long hold_time_;
    long hold_shown_at_;
    int hold_tries_;
    int menu_route_tries_;
    bool popup_tried_;
    int unfocused_polls_;
    int empty_polls_;
    long left_seen_;
    long menu_hold_ms_;
    long menu_left_ms_;      // when our menu lost the focus, -1 = settled
    long menu_return_for_;   // source_ms already answered with our menu

    bool waiting_;
    bool unheld_;
    bool popup_open_;
    bool under_popup_;
    long wait_since_;
    long asked_at_;
    int asks_;

    bool in_call_;
    long call_end_;
    CallStep call_step_;
    long call_step_at_;   // -1 = the step was taken between polls: the next poll starts its clock
    int call_tries_;
    long call_held_since_;  // CarPlay has had the controller in this call since then; -1 = not
    int ring_tries_;
    bool ring_attempt_;   // the attempt in progress began while it rang
    bool popup_holds_;    // our popup took the controller from the call screen, which has not come back
    bool ring_refused_;   // iDrive keeps its answer / decline popup: let the driver see it
    bool phone_warning_;  // iDrive's phone warning, raised by a key meant for CarPlay, is being closed
    long now_;  // of the latest call that carried a time
    int gear_;
    int reverse_held_;     // CarPlay had the screen, or was getting it: polls until that is forgotten
    bool gear_pending_;
    long gear_pending_since_;
    int pdc_;
    int park_polls_;       // polls since the sensors or reverse came on; 0 once a poll finds them off
    bool park_dismissed_;  // CarPlay stays although the sensors are on, until sensorsTakeBack()
    SensorView view_;
    int closing_polls_;    // without the focus on our page since 693
    bool page_back_;       // our page got the focus back while the sensors or reverse had the screen
    int page_back_polls_;  // with the focus on one of our pages, since then, since reverse or since 692
    int away_polls_;       // CarPlay chosen over the sensors, but iDrive is not on our page
    long drive_mode_at_;
    int screen_;
    int radio_backs_;
    long radio_since_;

    bool service_reachable_;
    char prev_state_[24];
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_HOLD_MACHINE_HPP
