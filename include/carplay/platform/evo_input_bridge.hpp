#ifndef CARPLAY_PLATFORM_EVO_INPUT_BRIDGE_HPP
#define CARPLAY_PLATFORM_EVO_INPUT_BRIDGE_HPP

// Bridges BMW EvoKnob (vMOST ZBE3/MFL/volume) and EvoTouch (UDP 30567 touchscreen) into
// SessionServer's encrypted CarPlay EventChannel (hidSendReport / requestSiri) on the
// Reactor thread.
//
// Threading:
//   * submit*() methods are thread-safe and may be called from EvoKnob / EvoTouch worker
//     threads; they enqueue under a Mutex and wake the Reactor via Reactor::post().
//   * handle*(), setOwned(), setPictureStarted(), setPhoneToIdrive(), setDisplaySize(),
//     setKeyLog(), onSessionEnded(), attach(), detach(), and the destructor run on the Reactor thread.
//   * Lifetime: detach() clears every EvoKnob and EvoTouch callback through their quiescent
//     barriers, so when detach() returns no worker thread is inside or can enter any submit*()
//     of this bridge even if EvoKnob / EvoTouch workers are still running. ~EvoInputBridge()
//     calls detach() before reactor_.cancelPosted() so no queued task or late post can
//     outlive the bridge.

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "carplay/airplay_hid.hpp"
#include "carplay/platform/evo_ccs.hpp"
#include "carplay/platform/evo_knob.hpp"
#include "carplay/platform/evo_touch.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/session_server.hpp"
#include "carplay/platform/thread.hpp"

namespace carplay {
namespace platform {

struct EvoInputBridgeConfig {
    int32_t display_width;
    int32_t display_height;
    bool menu_to_carplay;
    bool phone_to_idrive;
    size_t max_queued_events;

    EvoInputBridgeConfig()
        : display_width(800),
          display_height(480),
          menu_to_carplay(true),
          phone_to_idrive(false),
          max_queued_events(256U) {}
};

class EvoInputListener {
public:
    virtual ~EvoInputListener() {}

    virtual void onUiKey(CcsKey /*key*/, bool /*pressed*/, const char* /*name*/) {}
    virtual void onVolumeStep(unsigned /*steps*/, uint8_t /*direction*/) {}
    virtual void onVolumeLevel(const VolumeLevel& /*level*/) {}
    virtual void onAudioButton() {}
    /// The wheel's telephone key was pressed and goes to the iPhone.
    virtual void onTelephoneKey() {}
};

class EvoInputBridge : private TimerHandler {
public:
    EvoInputBridge(Reactor& reactor,
                   SessionServer& server,
                   const EvoInputBridgeConfig& config = EvoInputBridgeConfig(),
                   EvoInputListener* listener = NULL);
    ~EvoInputBridge();

    void attach(EvoKnob* knob, EvoTouch* touch);
    void detach();

    void setDisplaySize(int32_t width_pixels, int32_t height_pixels);
    void setOwned(bool owned);
    void setPictureStarted(bool started);
    void setPhoneToIdrive(bool phone_to_idrive);
    void setMediaSkipEnabled(bool enabled);
    /// An answered CarPlay call: the wheel's telephone key hangs up instead of answering.
    void setCallAnswered(bool answered) { call_answered_ = answered; }
    void onSessionEnded();
    /// Log every key press and what became of it (off by default; the daemon turns it on while the
    /// log is kept). Edges only; turns are added up over kTurnLogMs. The knob is told too:
    /// EvoKnob::setLogKept().
    void setKeyLog(bool on);

    // Thread-safe submission (worker threads -> Reactor::post()).
    bool submitTouch(const TouchEventOut& ev);
    bool submitZbe3(const hid::Zbe3Event& hw);
    bool submitMflTelephone(bool pressed);
    bool submitMflPtt(bool pressed);
    bool submitMflSkip(int direction, bool panel = false);
    bool submitMflRotaryTurn(int direction);
    bool submitMflRotaryPress(bool pressed);
    bool submitHardKey(CcsKey key, bool pressed, const char* name);
    bool submitVolumeStep(unsigned steps, uint8_t direction);
    bool submitVolumeLevel(const VolumeLevel& level);
    bool submitAudioButton();
    bool submitDropped(const char* name, int delta, const char* why);

    // Reactor-thread direct handlers.
    void handleTouch(const TouchEventOut& ev);
    void handleZbe3(const hid::Zbe3Event& hw);
    void handleMflTelephone(bool pressed);
    void handleMflPtt(bool pressed);
    void handleMflSkip(int direction, bool panel = false);
    /// One track per call: 1=previous, 2=next.
    void handleMflRotaryTurn(int direction);
    void handleMflRotaryPress(bool pressed);
    void handleHardKey(CcsKey key, bool pressed, const char* name);

    bool owned() const { return owned_; }
    bool touchDown() const { return touch_down_; }
    const hid::KnobState& lastKnobState() const { return last_knob_state_; }

    /// When a touch or a controller press last went to the phone (CLOCK_MONOTONIC ms), 0 = never.
    uint64_t lastPressMs() const { return last_press_ms_; }

    uint64_t touchReportsSent() const { return touch_reports_sent_; }
    uint64_t knobReportsSent() const { return knob_reports_sent_; }
    uint64_t mediaReportsSent() const { return media_reports_sent_; }
    uint64_t telephonyReportsSent() const { return telephony_reports_sent_; }
    uint64_t siriRequestsSent() const { return siri_requests_sent_; }

    // Steering wheel voice key: a short press (released before kPttLongPressMs) starts Siri on its
    // release; a longer hold is left to iDrive (BMW's own long-press use), as factory CarPlay does.
    static const uint32_t kPttLongPressMs = 750U;
    static const uint32_t kSkipLongPressMs = 1000U;
    // A controller tilt reaches the iPhone as a nudge: the axis at its end for kNudgeMs, then back
    // to rest. While the controller is held, the nudge repeats (#20: hold left to get past the
    // widgets page to the sidebar), at most kNudgeMaxHoldMs in case the release never arrives.
    static const uint32_t kNudgeMs = 80U;
    static const uint32_t kNudgeFirstRepeatMs = 500U;
    static const uint32_t kNudgeRepeatMs = 350U;
    static const uint32_t kNudgeMaxHoldMs = 5000U;
    static const uint32_t kTurnLogMs = 2000U;
    typedef uint64_t (*MonoMsFn)();
    void setClockForTest(MonoMsFn fn) { now_ms_ = fn; }

private:
    EvoInputBridge(const EvoInputBridge&) = delete;
    EvoInputBridge& operator=(const EvoInputBridge&) = delete;

    struct QueuedItem {
        enum Type {
            kTouch = 0,
            kZbe3 = 1,
            kMflTel = 2,
            kMflPtt = 3,
            kHardKey = 4,
            kVolumeStep = 5,
            kVolumeLevel = 6,
            kAudioButton = 7,
            kMflSkip = 8,
            kMflRotaryTurn = 9,
            kMflRotaryPress = 10,
            kDropped = 11
        };
        Type type;
        TouchEventOut touch;
        hid::Zbe3Event zbe3;
        bool pressed;
        int skip_dir;
        bool skip_panel;
        CcsKey key;
        const char* name;
        const char* why;
        int delta;
        unsigned vol_steps;
        uint8_t vol_dir;
        VolumeLevel vol_level;

        QueuedItem()
            : type(kTouch),
              pressed(false),
              skip_dir(0),
              skip_panel(false),
              key(kCcsKeyNone),
              name(NULL),
              why(NULL),
              delta(0),
              vol_steps(0U),
              vol_dir(0U) {}
    };

    static void onPostedDrain(void* ctx);
    static uint64_t monoMs();
    static void touchThunk(const TouchEventOut& ev, void* user);
    static void zbe3Thunk(const hid::Zbe3Event& hw, void* user);
    static void mflTelThunk(bool pressed, void* user);
    static void mflPttThunk(bool pressed, void* user);
    static void mflSkipThunk(int direction, bool panel, void* user);
    static void mflRotaryTurnThunk(int direction, void* user);
    static void mflRotaryPressThunk(bool pressed, void* user);
    static void hardKeyThunk(CcsKey key, bool pressed, const char* name, void* user);
    static void volStepThunk(unsigned steps, uint8_t dir, void* user);
    static void volLevelThunk(const VolumeLevel& level, void* user);
    static void audioBtnThunk(void* user);
    static void droppedThunk(const char* name, int delta, const char* why, void* user);

    bool enqueue(const QueuedItem& item);
    void drainQueue();
    void releaseHeldInputs(bool send_hid);
    virtual void onTimer(uint32_t timer_id);
    /// False only when the report could not be sent.
    bool sendKnobState(const hid::KnobState& state);
    bool startNudge();
    void cancelNudge();
    void armNudgeTimer(uint32_t delay_ms);

    enum TurnSource { kTurnController = 0, kTurnWheel = 1, kTurnSources = 2 };
    struct TurnLog {
        unsigned right;  // the wheel roller: next
        unsigned left;   // the wheel roller: previous
        const char* outcome;  // string literal, NULL = nothing to log
        TurnLog() : right(0U), left(0U), outcome(NULL) {}
    };
    void logKey(const char* what, const char* outcome);
    void logZbe3Presses(const hid::Zbe3Event& hw, const char* knob, const char* menu,
                        const char* media, const char* com);
    void logTurn(TurnSource source, int delta, const char* outcome);
    void flushTurnLog();

    Reactor& reactor_;
    SessionServer& server_;
    EvoInputBridgeConfig config_;
    EvoInputListener* listener_;

    EvoKnob* knob_;
    EvoTouch* touch_;

    bool owned_;
    bool picture_started_;

    hid::TouchSlots touch_slots_;
    bool touch_down_;
    uint64_t last_press_ms_;
    hid::KnobState last_knob_state_;
    int32_t tilt_x_;  // direction the controller is held in, 0/0 = centred
    int32_t tilt_y_;
    bool nudging_;  // the axis is at its end right now
    uint32_t tilt_held_ms_;
    uint32_t nudge_timer_;
    bool media_down_;
    bool tel_down_;
    bool mfl_tel_down_;
    bool call_answered_;
    bool mfl_ptt_down_;
    uint64_t mfl_ptt_down_ms_;
    bool media_skip_enabled_;
    int mfl_skip_dir_;
    bool mfl_skip_panel_;  // the key held down is the radio panel's
    uint64_t mfl_skip_down_ms_;
    bool mfl_rotary_press_down_;
    uint64_t mfl_rotary_press_down_ms_;
    MonoMsFn now_ms_;

    bool key_log_;
    uint8_t logged_dirs_;  // held keys already in the log
    uint8_t logged_buttons_;
    bool logged_push_;
    TurnLog turn_log_[kTurnSources];
    uint32_t turn_log_timer_;

    uint64_t touch_reports_sent_;
    uint64_t knob_reports_sent_;
    uint64_t media_reports_sent_;
    uint64_t telephony_reports_sent_;
    uint64_t siri_requests_sent_;

    Mutex queue_mutex_;
    std::vector<QueuedItem> queue_;
    bool post_pending_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_EVO_INPUT_BRIDGE_HPP
