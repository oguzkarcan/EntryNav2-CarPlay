#ifndef CARPLAY_PLATFORM_EVO_KNOB_HPP
#define CARPLAY_PLATFORM_EVO_KNOB_HPP

// BMW iDrive controller (ZBE3 E5.01 / CCS35up E5.03), steering wheel MFL (15.02),
// and volume (15.0C / 15.02 / 20.00) reader over vMOST (libvmostclient.so.1).
//
// Filter-opening Get strategy:
//   vmostd runs with EnableFunctionBasedFiltering=true. On connect, EvoKnob shadow-registers
//   0xE5.{01,03,05}, 0x15.{0C,02}, and 0x20.00, then sends read-only Get (OpType 1) requests
//   for CCS35up (0xC46, 0xC47, 0xC4F), MFL/Volume, and AudioMaster volume level.
//   If query_older_immediately is true (recommended for 2017 F20 LCI), E5.01 (0xC10, 0xC20)
//   Gets are sent immediately on connect; otherwise they are sent after CcsProtocol::kSilenceMs
//   (2000 ms) of silence from E5.03. CcsProtocol locks onto the first protocol that answers.
//   Functions nobody asked for may be filtered out by vmostd and never get here.
//   While the log is kept, the touch functions of E5.01 and E5.03 are asked for as well (#54), and a
//   controller with a touch surface is told to report it while CarPlay has the screen; only to see
//   the gestures in the log. The gear (05.00) is asked for then, too, so that CarPlay can step aside
//   for the reversing camera where the iDrive plugin does not load (#58).

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "carplay/airplay_hid.hpp"
#include "carplay/platform/evo_callback_slot.hpp"
#include "carplay/platform/evo_ccs.hpp"
#include "carplay/platform/thread.hpp"
#include "carplay/platform/thumbwheel.hpp"
#include "carplay/platform/touchpad.hpp"
#include "carplay/platform/vmost_client.hpp"

namespace carplay {
namespace platform {

#ifndef CARPLAY_PLATFORM_EVO_INPUT_MODE_DEFINED
#define CARPLAY_PLATFORM_EVO_INPUT_MODE_DEFINED
enum InputMode {
    kInputOff = 0,
    kInputObserve = 1,
    kInputForward = 2
};
#endif

static const uint8_t kControllerFblock = 0xE5U;
static const uint8_t kVolumeFblock = 0x15U;
static const uint8_t kVolumeCsInstance = 0x0CU;
static const uint8_t kVolumeMflInstance = 0x02U;
static const uint16_t kVolumeCsFkt = 0xC01U;
static const uint16_t kAudioButtonFkt = 0xC04U;
static const uint16_t kPanelSearchFkt = 0xC07U;
static const uint16_t kVolumeMflFkt = 0x401U;
static const uint16_t kMflSearchFkt = 0x511U;
static const uint8_t kAudioMasterFblock = 0x20U;
static const uint8_t kAudioMasterInstance = 0x00U;
static const uint16_t kVolumeLevelFkt = 0xC08U;

/// Normalizes CCS35up PushButtonsState (0xC47/0xC4F):
///   1/2/3 -> 1 (pressed / long press)
///   0/4   -> 0 (released / finger resting on capacitive key)
///   other -> retains prev[i] (e.g. 7 = no information)
void normalizePushButtons(const uint8_t* in, size_t n, uint8_t* prev, uint8_t* out);

/// Decodes MFL 0x15.02 fkt 0x400 TelephoneButton: 1=pressed, 0=released, -1=other/no-info.
int decodeTelephoneButton(const VmostMsgView& m);

/// Decodes MFL 0x15.02 fkt 0x511 SearchSwitch1 (skip): 0=released, 1=previous, 2=next, -1=other.
int decodeSearchSwitch(const VmostMsgView& m);

/// Decodes the previous/next keys of the radio panel, 0x15.0C fkt 0xC07 (seen on an F20, 2026-12-22):
/// 0=released, 1=previous, 2=next, -1=other.
int decodePanelSearch(const VmostMsgView& m);

/// Decodes MFL 0x15.02 fkt 0x512 PTTButton1 (voice/Siri): 1=pressed, 0=released, -1=other/no-info.
int decodePttButton(const VmostMsgView& m);

/// Decodes MFL 0x15.02 fkt 0xC31 CRotaryPress (thumbwheel press): 1=pressed, 0=released, -1=other/no-info.
int decodeMflRotaryPress(const VmostMsgView& m);

/// Decodes volume steps from CECenterStack (15.0C.C01) or MFL (15.02.401).
/// Returns 1 when a valid step is present (AudioVolume 1 or 2), 0 otherwise.
int decodeVolumeButton(const VmostMsgView& m, unsigned* steps, uint8_t* raw_dir = NULL);

/// Decodes center-console audio knob press / mute toggle (CECenterStack 15.0C.C04).
/// Returns 1 when pressed (data[0] == 1), 0 otherwise.
int decodeAudioButton(const VmostMsgView& m);

struct VolumeLevel {
    unsigned value;
    unsigned min;
    unsigned max;

    VolumeLevel() : value(0), min(0), max(0) {}
};

/// Decodes AudioMaster 20.00.C08 Status [PosX, PosY, value, min, max].
bool decodeVolumeLevel(const VmostMsgView& m, VolumeLevel& out);

/// Narrow interface exposing EvoKnob's single vMOST client connection to co-resident peers
/// (such as F-series 6WA MOST HUD_Terminal navigation arrows).
class VmostPort {
public:
    virtual ~VmostPort() {}
    virtual bool shadowRegister(uint8_t fblock, uint8_t inst) = 0;
    virtual void shadowDeregister(uint8_t fblock, uint8_t inst) = 0;
    virtual bool send(VmostMsgOut& msg) = 0;
    // Register/deregister an owned FBlock (e.g. 52/00); returns 0 on success, -1 if unavailable.
    virtual int fblock(uint8_t fblock_id, uint8_t inst, bool on) {
        (void)fblock_id;
        (void)inst;
        (void)on;
        return -1;
    }
    // Flush queued channel-2 packetizer calls as one 0x300 Start to addr's fblock/inst.
    virtual int flush(uint16_t addr, uint8_t fblock_id, uint8_t inst) {
        (void)addr;
        (void)fblock_id;
        (void)inst;
        return -1;
    }
    // Whether the head unit's library can flush the packetizer.
    virtual bool canFlush() const { return false; }
    // Pump incoming vMOST messages for up to `ms` milliseconds (only during finish()).
    virtual void pump(int ms) { (void)ms; }
};

class VmostPeer {
public:
    virtual ~VmostPeer() {}
    virtual bool wants(const VmostMsgView& m) const = 0;
    virtual void onMessage(const VmostMsgView& m) = 0;
    virtual int dueInMs(uint32_t now_ms) const = 0;
    virtual void tick(uint32_t now_ms, VmostPort& port) = 0;
    virtual void finish(VmostPort& port) = 0;
};

struct EvoKnobConfig {
    InputMode mode;
    bool query_older_immediately;
    bool use_api_override;
    VmostApi api_override;
    ControllerCoding controller_coding;

    EvoKnobConfig()
        : mode(kInputForward),
          query_older_immediately(false),
          use_api_override(false),
          controller_coding(defaultControllerCoding()) {}
};

class EvoKnob {
public:
    typedef void (*EventCallback)(const CcsEvent& ev, void* user);
    typedef void (*Zbe3Callback)(const hid::Zbe3Event& hw, void* user);
    typedef void (*MflButtonCallback)(bool pressed, void* user);
    /// panel: the key of the radio panel, not of the steering wheel.
    typedef void (*MflSkipCallback)(int direction, bool panel, void* user);
    /// A turn of the thumbwheel that changes the track (see thumbwheel.hpp), once per turn.
    /// direction as decodeSearchSwitch(): 1=previous, 2=next.
    typedef void (*MflRotaryTurnCallback)(int direction, void* user);
    typedef void (*HardKeyCallback)(CcsKey key, bool pressed, const char* name, void* user);
    /// Synchronous callback invoked on the vMOST receive thread as soon as an app-keeping
    /// key (`keep_carplay == true`: BACK, TILT_LEFT, MEDIA, NAV, COM outside call, or held
    /// BACK/TILT_LEFT repeat) or a leave key (`keep_carplay == false`: MENU, MAP, OPTION,
    /// COM during call) arrives while owned. Allows writing/removing `kAppKeyFile` before
    /// HmiMain3D finishes processing the same vMOST message.
    typedef void (*AppKeyCallback)(CcsKey key, bool keep_carplay, const char* name, void* user);
    typedef void (*VolumeCallback)(unsigned steps, uint8_t direction, void* user);
    typedef void (*VolumeLevelCallback)(const VolumeLevel& level, void* user);
    typedef void (*AudioButtonCallback)(void* user);
    /// For the log only: a key press (`delta` 0) or controller turn (`delta` detents) that was not
    /// passed on, and why. `name` and `why` are string literals.
    typedef void (*DroppedCallback)(const char* name, int delta, const char* why, void* user);

    /// What the car says about its gear changed (#58): `reverse` while either of its two gear
    /// functions reports reverse. On the vMOST receive thread. Once asked for, the gear is followed
    /// until the connection ends, also when the log is no longer kept.
    typedef void (*GearCallback)(bool reverse, void* user);

    /// A finger on the controller's touch surface while CarPlay is on screen (#54, touchpad.hpp).
    typedef void (*TouchpadCallback)(const TouchpadGesture& gesture, void* user);

    EvoKnob();
    ~EvoKnob();

    void setEventCallback(EventCallback cb, void* user);
    void setZbe3Callback(Zbe3Callback cb, void* user);
    void setMflTelephoneCallback(MflButtonCallback cb, void* user);
    void setMflPttCallback(MflButtonCallback cb, void* user);
    void setMflSkipCallback(MflSkipCallback cb, void* user);
    void setMflRotaryTurnCallback(MflRotaryTurnCallback cb, void* user);
    void setMflRotaryPressCallback(MflButtonCallback cb, void* user);
    void setHardKeyCallback(HardKeyCallback cb, void* user);
    void setAppKeyCallback(AppKeyCallback cb, void* user);
    void setVolumeCallback(VolumeCallback cb, void* user);
    void setVolumeLevelCallback(VolumeLevelCallback cb, void* user);
    void setAudioButtonCallback(AudioButtonCallback cb, void* user);
    void setDroppedCallback(DroppedCallback cb, void* user);
    void setGearCallback(GearCallback cb, void* user);
    /// With a callback the controller is asked for its touch surface, and to report touch each time
    /// CarPlay takes the screen, also when the log is not kept.
    void setTouchpadCallback(TouchpadCallback cb, void* user);

    void setQueryOlderImmediately(bool immediate);
    void setApiOverride(const VmostApi* api);
    void setControllerCoding(const ControllerCoding& coding);
    /// Attaches an optional vMOST peer (e.g. KombiMostHud); must be called before start()
    /// and cleared (NULL) only after stop().
    void setPeer(VmostPeer* peer);

    bool start(InputMode mode, EventCallback cb, void* user);
    bool start(const EvoKnobConfig& cfg, EventCallback cb, void* user);
    void stop();

    void setOwned(bool owned);
    bool owned() const;

    /// The log is kept: ask the controller for its touch functions too, once per connection, and
    /// switch its touch reports on when CarPlay takes the screen (#54). Off: nothing more is sent.
    /// The car is asked for its gear either way (#58).
    void setLogKept(bool kept);

    /// During an active iDrive phone call, COM, MFL telephone and the thumbwheel stay with iDrive.
    void setPhoneToIdrive(bool phone_to_idrive);
    bool phoneToIdrive() const;

    /// Direct message injection (vMOST callback thread or unit tests).
    void onMessage(const VmostMsgView& m);

    /// Unit test helper: configures mode/callbacks without loading libvmostclient or spawning thread.
    void attachForTest(InputMode mode, EventCallback cb, void* user);
    void pollTurnForTest();
    /// Host tests: clock of the log limits and the thumbwheel.
    void setClockForTest(uint32_t (*now_ms)()) { clock_ = now_ms; }

    CcsProtocol::Kind protocol() const;
    unsigned messagesReceived() const { return messages_; }
    unsigned e5MessagesReceived() const { return e5_messages_; }
    unsigned filterGetsSent() const { return gets_; }

private:
    EvoKnob(const EvoKnob&) = delete;
    EvoKnob& operator=(const EvoKnob&) = delete;

    /// Limits one kind of log line to `max_lines` in `window_ms`. vMOST receive thread only.
    struct LogBurst {
        const char* what;
        unsigned max_lines;
        uint32_t window_ms;
        bool open;
        uint32_t since_ms;
        unsigned lines;
        unsigned skipped;

        LogBurst(const char* name, unsigned max, uint32_t window = 1000U)
            : what(name), max_lines(max), window_ms(window), open(false), since_ms(0U), lines(0U), skipped(0U) {}
    };

    static void threadEntry(void* self);
    static void vmostCallback(void* msg, void* user);

    void run();
    bool load();
    void readOlderProtocol();
    void askTouchFunctions();
    void askTouchReports();
    void askGear();
    void releaseHeldKeys(const char* why);
    void emitZbe3(const hid::Zbe3Event& hw);
    void noteDropped(const char* name, int delta, bool phone_key, const char* reason = NULL);
    bool mayLog(LogBurst& burst);
    void closeLogBurst(LogBurst& burst, bool now);
    void closeLogBursts(bool now);
    bool readTouchSurface(const VmostMsgView& m);
    void readGear(const VmostMsgView& m);
    void setGearReverse(unsigned reverse);
    void logUnhandledController(const VmostMsgView& m);
    void logUnknownKey(const VmostMsgView& m);
    void logWheelRoller(const VmostMsgView& m, Thumbwheel::Reading reading);

    InputMode mode_;
    bool query_older_immediately_;

    detail::EvoCallbackSlot<EventCallback> event_slot_;
    detail::EvoCallbackSlot<Zbe3Callback> zbe3_slot_;
    detail::EvoCallbackSlot<MflButtonCallback> mfl_tel_slot_;
    detail::EvoCallbackSlot<MflButtonCallback> mfl_ptt_slot_;
    detail::EvoCallbackSlot<MflSkipCallback> mfl_skip_slot_;
    detail::EvoCallbackSlot<MflRotaryTurnCallback> mfl_rotary_turn_slot_;
    detail::EvoCallbackSlot<MflButtonCallback> mfl_rotary_press_slot_;
    detail::EvoCallbackSlot<HardKeyCallback> hard_key_slot_;
    detail::EvoCallbackSlot<AppKeyCallback> app_key_slot_;
    detail::EvoCallbackSlot<VolumeCallback> vol_slot_;
    detail::EvoCallbackSlot<VolumeLevelCallback> level_slot_;
    detail::EvoCallbackSlot<AudioButtonCallback> audio_btn_slot_;
    detail::EvoCallbackSlot<DroppedCallback> dropped_slot_;
    detail::EvoCallbackSlot<GearCallback> gear_slot_;
    detail::EvoCallbackSlot<TouchpadCallback> touchpad_slot_;

    mutable detail::EvoStateSync state_sync_;
    bool running_;
    bool owned_;
    bool phone_to_idrive_;
    bool log_kept_;
    bool touchpad_;           // somebody wants the touch surface
    bool touch_reports_due_;  // CarPlay took the screen, the controller was not told yet

    bool started_;
    Thread thread_;
    VmostClient vmost_;
    bool connected_;

    uint8_t registered_[4];
    int n_registered_;
    uint8_t vol_registered_[2];
    int n_vol_registered_;
    bool level_registered_;
    // The touch probe (#54), vMOST thread only. The first four are for one connection.
    bool touch_asked_;
    bool touch_surface_;
    bool touch_reports_asked_;
    bool touch_reports_refused_;
    uint8_t touch_counter_;
    bool screen_logged_;
    // The gear (#58), vMOST thread only, for one connection.
    bool gear_asked_;
    bool gear_registered_;
    bool gear_waiting_;
    uint32_t gear_asked_ms_;
    unsigned gear_errors_;   // a bit per function that answered with an error
    unsigned gear_reverse_;  // a bit per function whose latest value is reverse

    uint8_t push_prev_[8];
    CcsDecoder decoder_;
    CcsProtocol protocol_;
    bool other_protocol_logged_;

    bool tel_down_;
    bool tel_forwarded_;
    bool ptt_down_;
    bool ptt_forwarded_;
    uint8_t mfl_skip_state_;
    uint8_t panel_skip_state_;
    bool rotary_press_down_;
    Thumbwheel thumbwheel_;  // fed by onMessage() only: vMOST receive thread

    bool sent_push_;
    uint8_t sent_buttons_;
    uint8_t hard_key_down_;

    unsigned gets_;
    unsigned messages_;
    unsigned e5_messages_;
    VmostPeer* peer_;

    uint32_t (*clock_)();
    LogBurst controller_log_;
    LogBurst key_log_;
    LogBurst roller_log_;
    LogBurst touch_log_;
    LogBurst gear_log_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_EVO_KNOB_HPP
