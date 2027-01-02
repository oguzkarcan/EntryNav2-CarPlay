#include "carplay/platform/evo_knob.hpp"

#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#endif

#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {

namespace {

const uint8_t kCcsInstances[] = {0x01U, 0x03U, 0x05U};
const uint16_t kCcs35upFunctions[] = {0xC46U, 0xC47U, 0xC4FU};
const uint16_t kOlderCcsFunctions[] = {0xC10U, 0xC20U};

/// The controller's touch surface (#54), used through touchpad.hpp and logged while the log is kept. It reports gestures (0xC43) and the finger's position (0xC44) on E5.01, but only while touch
/// control (0xC41) is switched on; a 2019 F20 did so with iDrive's own map on the screen and never
/// with CarPlay. The others are their neighbours.
const uint16_t kTouchControlFkt = 0xC41U;
const uint16_t kTouchGestureFkt = 0xC43U;
const uint16_t kTouchPositionFkt = 0xC44U;
const uint16_t kTouchProbeFunctions[] = {kTouchControlFkt, 0xC42U, kTouchGestureFkt,
                                         kTouchPositionFkt, 0xC45U};
const size_t kTouchGestureLen = 11U;
const size_t kTouchPositionLen = 13U;
const uint8_t kTouchCounters = 15U;  // the counter of the 0xC41 Set runs from 0 to 14

const unsigned kControllerLogBurst = 10U;
const unsigned kKeyLogBurst = 5U;
const unsigned kRollerLogBurst = 5U;
// Both touch functions come every 80 ms while a finger moves, 25 lines a second: six seconds of that.
const unsigned kTouchLogBurst = 150U;
const uint32_t kTouchLogWindowMs = 10000U;
const size_t kLogPayloadMax = 16U;
const unsigned kKeyNotAvailable = 3U;  // what a key reports at start-up, before it was pressed

/// The gear, for #58. 2 is reverse in both.
const uint8_t kVehicleFblock = 0x05U;
const uint8_t kVehicleInstance = 0x00U;
struct GearFunction {
    uint16_t fkt;
    const char* name;
    const char* reverse;
};
const GearFunction kGearFunctions[] = {
    {0x228U, "gear box", "reverse"},
    {0x22CU, "reverse gear", "engaged"}
};
const size_t kGearFunctionCount = sizeof(kGearFunctions) / sizeof(kGearFunctions[0]);
const uint8_t kGearReverse = 2U;
const uint32_t kGearAnswerMs = 10000U;
const unsigned kGearLogBurst = 10U;

/// The functions of the radio panel and the steering wheel that are read, and the highest first
/// byte that means something here (0xFF: any, the byte is part of a count).
struct KeyFunction {
    uint8_t inst;
    uint16_t fkt;
    uint8_t max_value;
};
const KeyFunction kKeyFunctions[] = {
    {kVolumeCsInstance, kVolumeCsFkt, 0xFFU},
    {kVolumeCsInstance, kAudioButtonFkt, 1U},
    {kVolumeCsInstance, kPanelSearchFkt, 2U},
    {kVolumeMflInstance, kVolumeMflFkt, 0xFFU},
    {kVolumeMflInstance, kMflTelephoneFkt, 1U},
    {kVolumeMflInstance, kMflSearchFkt, 2U},
    {kVolumeMflInstance, kMflPttFkt, 1U},
    {kVolumeMflInstance, kMflModeFkt, 1U},
    {kVolumeMflInstance, kMflRotaryStepsFkt, 0xFFU},
    {kVolumeMflInstance, kMflRotaryPressFkt, 1U}
};

uint32_t monoMs32() {
    return static_cast<uint32_t>(monotonicMillis());
}

/// Payload for the log: "3 bytes: 01 02 ff", with " ..." after the first kLogPayloadMax bytes.
struct PayloadText {
    char text[32U + 3U * kLogPayloadMax];

    explicit PayloadText(const VmostMsgView& m) {
        size_t at = static_cast<size_t>(snprintf(text, sizeof(text), "%u bytes%s",
                                                 static_cast<unsigned>(m.len),
                                                 (m.data != NULL && m.len > 0U) ? ":" : ""));
        if (m.data == NULL) {
            return;
        }
        for (size_t i = 0; i < m.len && i < kLogPayloadMax; ++i) {
            at += static_cast<size_t>(snprintf(text + at, sizeof(text) - at, " %02x",
                                               static_cast<unsigned>(m.data[i])));
        }
        if (m.len > kLogPayloadMax) {
            snprintf(text + at, sizeof(text) - at, " ...");
        }
    }
};

const char* touchGestureName(uint8_t gesture) {
    switch (gesture) {
        case 1U: return "tap";
        case 2U: return "long press";
        case 3U: return "pan";
        case 4U: return "swipe";
        case 5U: return "spread";
        case 6U: return "pinch";
        case 7U: return "scroll";
        case 8U: return "double tap";
        case 9U: return "rotate";
        case 0xFFU: return "none";
        default: return "not known";
    }
}

const char* touchStateName(uint8_t state) {
    switch (state) {
        case 1U: return "start";
        case 2U: return "move";
        case 4U: return "end";
        case 0xFU: return "none";
        default: return "not known";
    }
}

/// A distance from where the finger was put down: "+36", or "none".
struct TouchDistanceText {
    char text[12];

    explicit TouchDistanceText(const uint8_t* be) {
        const int raw = (be[0] << 8) | be[1];
        if (raw == 0x0FFF) {
            snprintf(text, sizeof(text), "none");
        } else {
            snprintf(text, sizeof(text), "%+d", raw - 0x7FF);
        }
    }
};

bool isCarPlayKnobBit(uint8_t bit) {
    return bit == kCcsBtnMenu || bit == kCcsBtnBack || bit == kCcsBtnMedia || bit == kCcsBtnCom;
}

uint8_t hardKeyBit(CcsKey key) {
    switch (key) {
        case kCcsKeyMenu: return kCcsBtnMenu;
        case kCcsKeyBack: return kCcsBtnBack;
        case kCcsKeyOption: return kCcsBtnOption;
        case kCcsKeyMedia: return kCcsBtnMedia;
        case kCcsKeyNav: return kCcsBtnNav;
        case kCcsKeyMap: return kCcsBtnMap;
        case kCcsKeyCom: return kCcsBtnCom;
        default: return 0U;
    }
}

bool classifyAppKey(CcsKey key, bool phone_idrive, bool& keep_carplay) {
    if (key == kCcsKeyBack || key == kCcsKeyLeft || key == kCcsKeyMedia ||
        key == kCcsKeyNav || key == kCcsKeyMap || (key == kCcsKeyCom && !phone_idrive)) {
        keep_carplay = true;
        return true;
    }
    if (key == kCcsKeyMenu || key == kCcsKeyOption ||
        (key == kCcsKeyCom && phone_idrive)) {
        keep_carplay = false;
        return true;
    }
    return false;
}

int decodeMflButton(const VmostMsgView& m, uint16_t fkt) {
    if (m.fblock != kVolumeFblock || m.inst != kVolumeMflInstance || m.fkt != fkt ||
        m.op != kMostOpStatus || m.data == NULL || m.len < 1U) {
        return -1;
    }
    if (m.data[0] == 1U) return 1;
    if (m.data[0] == 0U) return 0;
    return -1;
}

}  // namespace

void normalizePushButtons(const uint8_t* in, size_t n, uint8_t* prev, uint8_t* out) {
    if (in == NULL || prev == NULL || out == NULL) {
        return;
    }
    for (size_t i = 0; i < n && i < 8U; ++i) {
        const uint8_t v = in[i];
        if (v == 1U || v == 2U || v == 3U) {
            prev[i] = 1U;
        } else if (v == 0U || v == 4U) {
            prev[i] = 0U;
        }
        out[i] = prev[i];
    }
}

int decodeTelephoneButton(const VmostMsgView& m) {
    return decodeMflButton(m, kMflTelephoneFkt);
}

namespace {

int decodeSkip(const VmostMsgView& m, uint8_t inst, uint16_t fkt) {
    if (m.fblock != kVolumeFblock || m.inst != inst || m.fkt != fkt || m.op != kMostOpStatus ||
        m.data == NULL || m.len < 1U || m.data[0] > 2U) {
        return -1;
    }
    return static_cast<int>(m.data[0]);
}

}  // namespace

int decodeSearchSwitch(const VmostMsgView& m) {
    return decodeSkip(m, kVolumeMflInstance, kMflSearchFkt);
}

int decodePanelSearch(const VmostMsgView& m) {
    return decodeSkip(m, kVolumeCsInstance, kPanelSearchFkt);
}

int decodePttButton(const VmostMsgView& m) {
    return decodeMflButton(m, kMflPttFkt);
}

int decodeMflRotaryPress(const VmostMsgView& m) {
    return decodeMflButton(m, kMflRotaryPressFkt);
}

int decodeVolumeButton(const VmostMsgView& m, unsigned* steps, uint8_t* raw_dir) {
    if (m.fblock != kVolumeFblock || m.op != kMostOpStatus || m.data == NULL) {
        return 0;
    }
    unsigned raw = 0U;
    unsigned n = 0U;
    if (m.inst == kVolumeCsInstance && m.fkt == kVolumeCsFkt && m.len >= 2U) {
        raw = m.data[0];
        n = m.data[1];
    } else if (m.inst == kVolumeMflInstance && m.fkt == kVolumeMflFkt && m.len >= 4U) {
        raw = m.data[2];
        n = m.data[3];
    } else {
        return 0;
    }
    if (raw != 1U && raw != 2U) {
        return 0;
    }
    if (steps != NULL) {
        *steps = n;
    }
    if (raw_dir != NULL) {
        *raw_dir = static_cast<uint8_t>(raw);
    }
    return 1;
}

int decodeAudioButton(const VmostMsgView& m) {
    if (m.fblock != kVolumeFblock || m.inst != kVolumeCsInstance ||
        m.fkt != kAudioButtonFkt || m.op != kMostOpStatus ||
        m.data == NULL || m.len < 1U) {
        return 0;
    }
    return m.data[0] == 1U ? 1 : 0;
}

bool decodeVolumeLevel(const VmostMsgView& m, VolumeLevel& out) {
    if (m.fblock != kAudioMasterFblock || m.inst != kAudioMasterInstance ||
        m.fkt != kVolumeLevelFkt || m.op != kMostOpStatus || m.data == NULL || m.len < 5U) {
        return false;
    }
    if (m.data[0] > 1U || m.data[1] != 0U) {  // another display's record, or not a whole record
        return false;
    }
    const unsigned value = m.data[2];
    const unsigned min = m.data[3];
    const unsigned max = m.data[4];
    if (max <= min || value < min || value > max) {
        return false;
    }
    out.value = value;
    out.min = min;
    out.max = max;
    return true;
}

EvoKnob::EvoKnob()
    : mode_(kInputOff),
      query_older_immediately_(false),
      running_(false),
      owned_(false),
      phone_to_idrive_(false),
      log_kept_(false),
      touchpad_(false),
      touch_reports_due_(false),
      started_(false),
      connected_(false),
      n_registered_(0),
      n_vol_registered_(0),
      level_registered_(false),
      touch_asked_(false),
      touch_surface_(false),
      touch_reports_asked_(false),
      touch_reports_refused_(false),
      touch_counter_(1U),
      screen_logged_(false),
      gear_asked_(false),
      gear_registered_(false),
      gear_waiting_(false),
      gear_asked_ms_(0U),
      gear_errors_(0U),
      gear_reverse_(0U),
      other_protocol_logged_(false),
      tel_down_(false),
      tel_forwarded_(false),
      ptt_down_(false),
      ptt_forwarded_(false),
      mfl_skip_state_(0U),
      panel_skip_state_(0U),
      rotary_press_down_(false),
      sent_push_(false),
      sent_buttons_(0U),
      hard_key_down_(0U),
      gets_(0U),
      messages_(0U),
      e5_messages_(0U),
      peer_(NULL),
      clock_(&monoMs32),
      controller_log_("controller messages not handled", kControllerLogBurst),
      key_log_("keys not known", kKeyLogBurst),
      roller_log_("wheel roller lines", kRollerLogBurst),
      touch_log_("touch messages", kTouchLogBurst, kTouchLogWindowMs),
      gear_log_("gear lines", kGearLogBurst) {
    memset(registered_, 0, sizeof(registered_));
    memset(vol_registered_, 0, sizeof(vol_registered_));
    memset(push_prev_, 0, sizeof(push_prev_));
}

EvoKnob::~EvoKnob() {
    stop();
}

void EvoKnob::setEventCallback(EventCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    event_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setZbe3Callback(Zbe3Callback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    zbe3_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setMflTelephoneCallback(MflButtonCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    mfl_tel_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setMflPttCallback(MflButtonCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    mfl_ptt_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setMflSkipCallback(MflSkipCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    mfl_skip_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setMflRotaryTurnCallback(MflRotaryTurnCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    mfl_rotary_turn_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setMflRotaryPressCallback(MflButtonCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    mfl_rotary_press_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setHardKeyCallback(HardKeyCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    if (cb != hard_key_slot_.fn || user != hard_key_slot_.user || cb == NULL) {
        hard_key_down_ = 0U;
    }
    hard_key_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setAppKeyCallback(AppKeyCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    app_key_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setVolumeCallback(VolumeCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    vol_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setVolumeLevelCallback(VolumeLevelCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    level_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setAudioButtonCallback(AudioButtonCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    audio_btn_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setDroppedCallback(DroppedCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    dropped_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setGearCallback(GearCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    gear_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setTouchpadCallback(TouchpadCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    touchpad_ = cb != NULL;
    touchpad_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::setQueryOlderImmediately(bool immediate) {
    query_older_immediately_ = immediate;
    protocol_.setQueryOlderImmediately(immediate);
}

void EvoKnob::setApiOverride(const VmostApi* api) {
    vmost_.setApiOverride(api);
}

void EvoKnob::setControllerCoding(const ControllerCoding& coding) {
    decoder_.setControllerCoding(coding);
}

void EvoKnob::setPeer(VmostPeer* peer) {
    peer_ = peer;
}

void EvoKnob::setOwned(bool owned) {
    detail::EvoStateLock lock(state_sync_);
    if (owned != owned_) {
        touch_reports_due_ = owned;
    }
    owned_ = owned;
}

bool EvoKnob::owned() const {
    detail::EvoStateLock lock(state_sync_);
    return owned_;
}

void EvoKnob::setLogKept(bool kept) {
    detail::EvoStateLock lock(state_sync_);
    log_kept_ = kept;
}

void EvoKnob::setPhoneToIdrive(bool phone_to_idrive) {
    detail::EvoStateLock lock(state_sync_);
    phone_to_idrive_ = phone_to_idrive;
}

bool EvoKnob::phoneToIdrive() const {
    detail::EvoStateLock lock(state_sync_);
    return phone_to_idrive_;
}

CcsProtocol::Kind EvoKnob::protocol() const {
    return protocol_.kind();
}

void EvoKnob::attachForTest(InputMode mode, EventCallback cb, void* user) {
    detail::EvoStateLock lock(state_sync_);
    mode_ = mode;
    event_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
}

void EvoKnob::pollTurnForTest() {
    if (!owned()) {
        releaseHeldKeys("picture gone");
    }
    closeLogBursts(false);
}

bool EvoKnob::load() {
    switch (vmost_.load()) {
        case VmostClient::kLoaded:
            return true;
        case VmostClient::kNoDaemon:
            CARPLAY_LOG_WARN("knob", "vmostd socket missing: controller not read");
            return false;
        case VmostClient::kNoLibrary:
            CARPLAY_LOG_WARN("knob", "libvmostclient.so.1: %s", vmost_.error().c_str());
            return false;
        case VmostClient::kNoSymbols:
            CARPLAY_LOG_WARN("knob", "vMOST functions missing: controller not read");
            return false;
    }
    return false;
}

bool EvoKnob::start(InputMode mode, EventCallback cb, void* user) {
    EvoKnobConfig cfg;
    cfg.mode = mode;
    cfg.query_older_immediately = query_older_immediately_;
    return start(cfg, cb, user);
}

bool EvoKnob::start(const EvoKnobConfig& cfg, EventCallback cb, void* user) {
    if (started_ || cfg.mode == kInputOff) {
        return cfg.mode == kInputOff;
    }
    query_older_immediately_ = cfg.query_older_immediately;
    protocol_.setQueryOlderImmediately(cfg.query_older_immediately);
    if (cfg.controller_coding.known) {
        decoder_.setControllerCoding(cfg.controller_coding);
    }
    if (cfg.use_api_override) {
        vmost_.setApiOverride(&cfg.api_override);
    }
    {
        detail::EvoStateLock lock(state_sync_);
        mode_ = cfg.mode;
        event_slot_.setAndWaitLocked(cb, user, detail::currentCallbackThreadId(), state_sync_);
    }
    if (!load()) {
        return false;
    }
    {
        detail::EvoStateLock lock(state_sync_);
        running_ = true;
    }
    if (!thread_.start(&EvoKnob::threadEntry, this)) {
        detail::EvoStateLock lock(state_sync_);
        running_ = false;
        CARPLAY_LOG_ERROR("knob", "cannot start vMOST reader thread");
        return false;
    }
    started_ = true;
    return true;
}

void EvoKnob::stop() {
    if (!started_) {
        return;
    }
    {
        detail::EvoStateLock lock(state_sync_);
        running_ = false;
    }
    thread_.join();
    started_ = false;
}

void EvoKnob::threadEntry(void* self) {
    static_cast<EvoKnob*>(self)->run();
}

void EvoKnob::vmostCallback(void* msg, void* user) {
    VmostMsgView v;
    if (user != NULL && parseVmostMsg(msg, v)) {
        static_cast<EvoKnob*>(user)->onMessage(v);
    }
}

void EvoKnob::emitZbe3(const hid::Zbe3Event& hw) {
    Zbe3Callback cb = NULL;
    void* user = NULL;
    uint64_t gen = 0U;
    const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
    bool entered = false;
    {
        detail::EvoStateLock lock(state_sync_);
        entered = zbe3_slot_.tryEnterLocked(tid, cb, user, gen);
    }
    if (entered) {
        cb(hw, user);
        detail::EvoStateLock lock(state_sync_);
        zbe3_slot_.exitLocked(tid, gen, state_sync_);
    }
}

/// `reason`: why, when it is neither the screen nor a call; a string literal.
void EvoKnob::noteDropped(const char* name, int delta, bool phone_key, const char* reason) {
    DroppedCallback cb = NULL;
    void* user = NULL;
    uint64_t gen = 0U;
    const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
    const char* why = "dropped: not a CarPlay key";
    bool entered = false;
    {
        detail::EvoStateLock lock(state_sync_);
        if (mode_ != kInputForward) {
            return;
        }
        if (reason != NULL) {
            why = reason;
        } else if (!owned_) {
            why = "dropped: CarPlay does not have the screen";
        } else if (phone_key && phone_to_idrive_) {
            why = "dropped: call, the key stays with iDrive";
        }
        entered = dropped_slot_.tryEnterLocked(tid, cb, user, gen);
    }
    if (entered) {
        cb(name, delta, why, user);
        detail::EvoStateLock lock(state_sync_);
        dropped_slot_.exitLocked(tid, gen, state_sync_);
    }
}

/// Says how many lines were left out once the burst's window is over, or right `now`.
void EvoKnob::closeLogBurst(LogBurst& burst, bool now) {
    if (!burst.open ||
        (!now && static_cast<uint32_t>(clock_() - burst.since_ms) < burst.window_ms)) {
        return;
    }
    if (burst.skipped > 0U) {
        CARPLAY_LOG_INFO("knob", "%s: %u more not shown", burst.what, burst.skipped);
    }
    burst.open = false;
    burst.lines = 0U;
    burst.skipped = 0U;
}

void EvoKnob::closeLogBursts(bool now) {
    closeLogBurst(controller_log_, now);
    closeLogBurst(key_log_, now);
    closeLogBurst(roller_log_, now);
    closeLogBurst(touch_log_, now);
    closeLogBurst(gear_log_, now);
}

bool EvoKnob::mayLog(LogBurst& burst) {
    closeLogBurst(burst, false);
    if (!burst.open) {
        burst.open = true;
        burst.since_ms = clock_();
    }
    if (burst.lines >= burst.max_lines) {
        ++burst.skipped;
        return false;
    }
    ++burst.lines;
    return true;
}

/// The touch probe (#54): notes that the controller has a touch surface and what it says to the Set
/// of askTouchReports(), and logs the gestures while the log is kept. True: the message is logged.
bool EvoKnob::readTouchSurface(const VmostMsgView& m) {
    if (m.inst != CcsDecoder::kCcsInstance) {
        return false;
    }
    if (m.fkt == kTouchControlFkt && (m.op == kMostOpError || m.op == kMostOpErrorAck) &&
        touch_reports_asked_ && !touch_reports_refused_) {
        touch_reports_refused_ = true;
        const PayloadText payload(m);
        CARPLAY_LOG_INFO("knob", "the controller refused to report touch, not asked again: op 0x%x, %s",
                         static_cast<unsigned>(m.op), payload.text);
        return true;
    }
    const bool gesture = m.fkt == kTouchGestureFkt && m.len >= kTouchGestureLen;
    const bool position = m.fkt == kTouchPositionFkt && m.len >= kTouchPositionLen;
    if (m.op != kMostOpStatus || m.data == NULL || (!gesture && !position)) {
        return false;
    }
    bool log_kept = false;
    TouchpadGesture finger;
    TouchpadCallback cb = NULL;
    void* user = NULL;
    uint64_t gen = 0U;
    const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
    bool entered = false;
    {
        detail::EvoStateLock lock(state_sync_);
        if (!log_kept_ && !touchpad_) {
            return false;
        }
        log_kept = log_kept_;
        if (gesture && mode_ == kInputForward && owned_ &&
            decodeTouchpad(m.data, m.len, finger)) {
            entered = touchpad_slot_.tryEnterLocked(tid, cb, user, gen);
        }
    }
    if (entered) {
        cb(finger, user);
        detail::EvoStateLock lock(state_sync_);
        touchpad_slot_.exitLocked(tid, gen, state_sync_);
    }
    if (!touch_surface_) {
        touch_surface_ = true;
        CARPLAY_LOG_INFO("knob", "the controller has a touch surface: status of E5.%02x fkt 0x%03x (#54)",
                         m.inst, m.fkt);
    }
    if (!log_kept || !mayLog(touch_log_)) {
        return true;
    }
    const PayloadText payload(m);
    if (position) {
        CARPLAY_LOG_INFO("knob", "touch position: %s", payload.text);
        return true;
    }
    const uint8_t* d = m.data;
    char fingers[24];
    if (d[10] == 0x0FU || d[10] == 0xFFU) {
        snprintf(fingers, sizeof(fingers), "no fingers");
    } else {
        snprintf(fingers, sizeof(fingers), "%u finger%s", static_cast<unsigned>(d[10]),
                 d[10] == 1U ? "" : "s");
    }
    CARPLAY_LOG_INFO("knob", "touch gesture: %s, state %s, dx %s, dy %s, %s; %s",
                     touchGestureName(d[0]), touchStateName(d[5]), TouchDistanceText(d + 1).text,
                     TouchDistanceText(d + 3).text, fingers, payload.text);
    return true;
}

/// What the car says about its gear (#58). While it changes, its two functions can disagree for a
/// moment: either of them is enough for reverse. An error or a status without a value changes nothing.
void EvoKnob::readGear(const VmostMsgView& m) {
    if (m.inst != kVehicleInstance) {
        return;
    }
    size_t i = 0;
    while (i < kGearFunctionCount && kGearFunctions[i].fkt != m.fkt) {
        ++i;
    }
    const bool error = m.op == kMostOpError || m.op == kMostOpErrorAck;
    if (i == kGearFunctionCount || (!error && m.op != kMostOpStatus)) {
        return;
    }
    gear_waiting_ = false;
    const unsigned bit = 1U << i;
    // Also when the log is no longer kept: the car goes on reporting, and a reverse that nobody took
    // back would keep CarPlay off the screen.
    if (!error && m.data != NULL && m.len > 0U) {
        setGearReverse(m.data[0] == kGearReverse ? (gear_reverse_ | bit) : (gear_reverse_ & ~bit));
    }
    {
        detail::EvoStateLock lock(state_sync_);
        if (!log_kept_) {
            return;
        }
    }
    const PayloadText payload(m);
    if (error) {
        if ((gear_errors_ & bit) == 0U) {
            gear_errors_ |= bit;
            CARPLAY_LOG_INFO("knob", "%s: the car answered with an error, op 0x%x, %s",
                             kGearFunctions[i].name, static_cast<unsigned>(m.op), payload.text);
        }
        return;
    }
    if (!mayLog(gear_log_)) {
        return;
    }
    const char* bytes = strstr(payload.text, ": ");
    if (bytes == NULL) {
        CARPLAY_LOG_INFO("knob", "%s: no value", kGearFunctions[i].name);
    } else if (m.data[0] == kGearReverse) {
        CARPLAY_LOG_INFO("knob", "%s: %s (%s)", kGearFunctions[i].name, kGearFunctions[i].reverse,
                         bytes + 2);
    } else {
        CARPLAY_LOG_INFO("knob", "%s: %u (%s)", kGearFunctions[i].name,
                         static_cast<unsigned>(m.data[0]), bytes + 2);
    }
}

void EvoKnob::setGearReverse(unsigned reverse) {
    const bool was = gear_reverse_ != 0U;
    const bool now = reverse != 0U;
    gear_reverse_ = reverse;
    if (now == was) {
        return;
    }
    GearCallback cb = NULL;
    void* user = NULL;
    uint64_t gen = 0U;
    const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
    bool entered = false;
    {
        detail::EvoStateLock lock(state_sync_);
        entered = gear_slot_.tryEnterLocked(tid, cb, user, gen);
    }
    if (entered) {
        cb(now, user);
        detail::EvoStateLock lock(state_sync_);
        gear_slot_.exitLocked(tid, gen, state_sync_);
    }
}

/// For the log only: a function of the controller that is not decoded.
void EvoKnob::logUnhandledController(const VmostMsgView& m) {
    if (CcsProtocol::of(m.inst, m.fkt) != CcsProtocol::kUnknown || !mayLog(controller_log_)) {
        return;
    }
    const PayloadText payload(m);
    CARPLAY_LOG_INFO("knob", "controller message not handled: E5.%02x fkt 0x%03x op 0x%x, %s",
                     m.inst, m.fkt, static_cast<unsigned>(m.op), payload.text);
}

/// For the log only: a key of the radio panel or the steering wheel with a function that is not read,
/// or with a value that is not decoded (#47). 0xFF is "no information", not a key; so is
/// kKeyNotAvailable for the functions that are read.
void EvoKnob::logUnknownKey(const VmostMsgView& m) {
    if (m.op != kMostOpStatus || m.data == NULL || m.len < 1U) {
        return;
    }
    const unsigned value = m.data[0];
    const char* state = (value == 0U) ? "up" : (value == 0xFFU) ? "no information" : "down";
    for (size_t i = 0; i < sizeof(kKeyFunctions) / sizeof(kKeyFunctions[0]); ++i) {
        if (kKeyFunctions[i].inst == m.inst && kKeyFunctions[i].fkt == m.fkt) {
            if (value <= kKeyFunctions[i].max_value || value == kKeyNotAvailable ||
                value == 0xFFU) {
                return;
            }
            state = "value not known";
            break;
        }
    }
    if (!mayLog(key_log_)) {
        return;
    }
    const PayloadText payload(m);
    CARPLAY_LOG_INFO("knob", "%s key not known: 15.%02x fkt 0x%03x %s, %s",
                     m.inst == kVolumeCsInstance ? "panel" : "wheel", m.inst, m.fkt, state,
                     payload.text);
}

/// For the log only: the raw value of the steering wheel roller and what is made of it (#49).
void EvoKnob::logWheelRoller(const VmostMsgView& m, Thumbwheel::Reading reading) {
    if (m.inst != kVolumeMflInstance || m.fkt != kMflRotaryStepsFkt || m.op != kMostOpStatus ||
        !mayLog(roller_log_)) {
        return;
    }
    const char* read_as = "nothing";
    switch (reading) {
        case Thumbwheel::kOther: break;
        case Thumbwheel::kRest: read_as = "rest"; break;
        case Thumbwheel::kNoInformation: read_as = "no information"; break;
        case Thumbwheel::kNext: read_as = "next"; break;
        case Thumbwheel::kPrevious: read_as = "previous"; break;
        case Thumbwheel::kSameTurn: read_as = "part of the same turn"; break;
        case Thumbwheel::kList: read_as = "a turn in the cluster's list"; break;
        case Thumbwheel::kCall: read_as = "a turn during a call, left to iDrive"; break;
    }
    const PayloadText payload(m);
    CARPLAY_LOG_INFO("knob", "wheel roller raw: %s, read as %s", payload.text, read_as);
}

void EvoKnob::releaseHeldKeys(const char* why) {
    CcsEvent rel_evs[8];
    int rel_n = 0;
    if (sent_push_) {
        sent_push_ = false;
        CcsEvent& ev = rel_evs[rel_n++];
        ev.kind = CcsEvent::kKey;
        ev.key = kCcsKeyCenter;
        ev.down = false;
        ev.name = "RELEASE";
    }
    if (sent_buttons_ != 0U) {
        struct BitKey {
            uint8_t bit;
            CcsKey key;
        };
        static const BitKey kBits[] = {
            {kCcsBtnMenu, kCcsKeyMenu},
            {kCcsBtnBack, kCcsKeyBack},
            {kCcsBtnOption, kCcsKeyOption},
            {kCcsBtnMedia, kCcsKeyMedia},
            {kCcsBtnNav, kCcsKeyNav},
            {kCcsBtnMap, kCcsKeyMap},
            {kCcsBtnCom, kCcsKeyCom}
        };
        for (size_t i = 0; i < sizeof(kBits) / sizeof(kBits[0]); ++i) {
            if ((sent_buttons_ & kBits[i].bit) != 0U) {
                sent_buttons_ &= static_cast<uint8_t>(~kBits[i].bit);
                CcsEvent& ev = rel_evs[rel_n++];
                ev.kind = CcsEvent::kKey;
                ev.key = kBits[i].key;
                ev.btn_mask = kBits[i].bit;
                ev.down = false;
                ev.name = "RELEASE";
            }
        }
    }
    if (rel_n == 0) {
        return;
    }

    CARPLAY_LOG_DEBUG("knob", "released held ZBE3 keys (%s)", why != NULL ? why : "");
    const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
    EventCallback ecb = NULL;
    void* euser = NULL;
    uint64_t egen = 0U;
    bool e_entered = false;
    Zbe3Callback zcb = NULL;
    void* zuser = NULL;
    uint64_t zgen = 0U;
    bool z_entered = false;
    {
        detail::EvoStateLock lock(state_sync_);
        e_entered = event_slot_.tryEnterLocked(tid, ecb, euser, egen);
        if (!e_entered) {
            z_entered = zbe3_slot_.tryEnterLocked(tid, zcb, zuser, zgen);
        }
    }
    if (e_entered) {
        for (int i = 0; i < rel_n; ++i) {
            ecb(rel_evs[i], euser);
        }
        detail::EvoStateLock lock(state_sync_);
        event_slot_.exitLocked(tid, egen, state_sync_);
        z_entered = zbe3_slot_.tryEnterLocked(tid, zcb, zuser, zgen);
    }
    if (z_entered) {
        const hid::Zbe3Event zero;
        zcb(zero, zuser);
        detail::EvoStateLock lock(state_sync_);
        zbe3_slot_.exitLocked(tid, zgen, state_sync_);
    }
}

void EvoKnob::onMessage(const VmostMsgView& m) {
    ++messages_;

    if (peer_ != NULL && peer_->wants(m)) {
        peer_->onMessage(m);
        if (m.fblock != kControllerFblock && m.fblock != kVolumeFblock &&
            m.fblock != kAudioMasterFblock) {
            return;
        }
    }

    if (m.fblock == kAudioMasterFblock) {
        VolumeLevel level;
        if (decodeVolumeLevel(m, level)) {
            VolumeLevelCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                entered = level_slot_.tryEnterLocked(tid, cb, user, gen);
            }
            if (entered) {
                cb(level, user);
                detail::EvoStateLock lock(state_sync_);
                level_slot_.exitLocked(tid, gen, state_sync_);
            }
        }
        return;
    }

    if (m.fblock == kVolumeFblock) {
        logUnknownKey(m);
        // Before anything below returns: the thumbwheel has to see every status of the wheel.
        Thumbwheel::Reading turned = Thumbwheel::kOther;
        if (m.inst == kVolumeMflInstance && m.op == kMostOpStatus && m.data != NULL &&
            m.len >= 1U) {
            turned = thumbwheel_.status(m.fkt, m.data[0], phoneToIdrive(), clock_());
        }
        logWheelRoller(m, turned);
        unsigned steps = 0U;
        uint8_t dir = 0U;
        if (decodeVolumeButton(m, &steps, &dir)) {
            VolumeCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                entered = vol_slot_.tryEnterLocked(tid, cb, user, gen);
            }
            if (entered) {
                cb(steps, dir, user);
                detail::EvoStateLock lock(state_sync_);
                vol_slot_.exitLocked(tid, gen, state_sync_);
            }
            return;
        }

        if (decodeAudioButton(m) == 1) {
            AudioButtonCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                entered = audio_btn_slot_.tryEnterLocked(tid, cb, user, gen);
            }
            if (entered) {
                cb(user);
                detail::EvoStateLock lock(state_sync_);
                audio_btn_slot_.exitLocked(tid, gen, state_sync_);
            }
            return;
        }

        const int tel = decodeTelephoneButton(m);
        if (tel == 1 && !tel_down_) {
            tel_down_ = true;
            MflButtonCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward && owned_ && !phone_to_idrive_) {
                    entered = mfl_tel_slot_.tryEnterLocked(tid, cb, user, gen);
                }
            }
            if (entered) {
                tel_forwarded_ = true;
                cb(true, user);
                detail::EvoStateLock lock(state_sync_);
                mfl_tel_slot_.exitLocked(tid, gen, state_sync_);
            } else {
                noteDropped("wheel TEL", 0, true);
            }
            return;
        } else if (tel == 0 && tel_down_) {
            tel_down_ = false;
            if (tel_forwarded_) {
                tel_forwarded_ = false;
                MflButtonCallback cb = NULL;
                void* user = NULL;
                uint64_t gen = 0U;
                const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
                bool entered = false;
                {
                    detail::EvoStateLock lock(state_sync_);
                    entered = mfl_tel_slot_.tryEnterLocked(tid, cb, user, gen);
                }
                if (entered) {
                    cb(false, user);
                    detail::EvoStateLock lock(state_sync_);
                    mfl_tel_slot_.exitLocked(tid, gen, state_sync_);
                }
            }
            return;
        }

        const int ptt = decodePttButton(m);
        if (ptt == 1 && !ptt_down_) {
            ptt_down_ = true;
            MflButtonCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward && owned_) {
                    entered = mfl_ptt_slot_.tryEnterLocked(tid, cb, user, gen);
                }
            }
            if (entered) {
                ptt_forwarded_ = true;
                cb(true, user);
                detail::EvoStateLock lock(state_sync_);
                mfl_ptt_slot_.exitLocked(tid, gen, state_sync_);
            } else {
                noteDropped("wheel VOICE", 0, false);
            }
        } else if (ptt == 0 && ptt_down_) {
            ptt_down_ = false;
            if (ptt_forwarded_) {
                ptt_forwarded_ = false;
                MflButtonCallback cb = NULL;
                void* user = NULL;
                uint64_t gen = 0U;
                const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
                bool entered = false;
                {
                    detail::EvoStateLock lock(state_sync_);
                    entered = mfl_ptt_slot_.tryEnterLocked(tid, cb, user, gen);
                }
                if (entered) {
                    cb(false, user);
                    detail::EvoStateLock lock(state_sync_);
                    mfl_ptt_slot_.exitLocked(tid, gen, state_sync_);
                }
            }
            return;
        }

        const int panel_skip = decodePanelSearch(m);
        const bool panel = panel_skip >= 0;
        const int skip = panel ? panel_skip : decodeSearchSwitch(m);
        uint8_t& skip_state = panel ? panel_skip_state_ : mfl_skip_state_;
        if (skip >= 0 && static_cast<uint8_t>(skip) != skip_state) {
            skip_state = static_cast<uint8_t>(skip);
            MflSkipCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward) {
                    entered = mfl_skip_slot_.tryEnterLocked(tid, cb, user, gen);
                }
            }
            if (entered) {
                cb(skip, panel, user);
                detail::EvoStateLock lock(state_sync_);
                mfl_skip_slot_.exitLocked(tid, gen, state_sync_);
            }
            return;
        }

        if (turned == Thumbwheel::kNext || turned == Thumbwheel::kPrevious) {
            MflRotaryTurnCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward) {
                    entered = mfl_rotary_turn_slot_.tryEnterLocked(tid, cb, user, gen);
                }
            }
            if (entered) {
                cb(turned == Thumbwheel::kPrevious ? 1 : 2, user);
                detail::EvoStateLock lock(state_sync_);
                mfl_rotary_turn_slot_.exitLocked(tid, gen, state_sync_);
            }
            return;
        }

        const int rotary_press = decodeMflRotaryPress(m);
        if (rotary_press == 1 && !rotary_press_down_) {
            rotary_press_down_ = true;
            if (turned == Thumbwheel::kList) {
                // It picks from the list. The release that follows is ignored without its press.
                noteDropped("wheel roller PRESS", 0, false,
                            "dropped: picks from the instrument cluster's list");
                return;
            }
            MflButtonCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward) {
                    entered = mfl_rotary_press_slot_.tryEnterLocked(tid, cb, user, gen);
                }
            }
            if (entered) {
                cb(true, user);
                detail::EvoStateLock lock(state_sync_);
                mfl_rotary_press_slot_.exitLocked(tid, gen, state_sync_);
            }
        } else if (rotary_press == 0 && rotary_press_down_) {
            rotary_press_down_ = false;
            MflButtonCallback cb = NULL;
            void* user = NULL;
            uint64_t gen = 0U;
            const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
            bool entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward) {
                    entered = mfl_rotary_press_slot_.tryEnterLocked(tid, cb, user, gen);
                }
            }
            if (entered) {
                cb(false, user);
                detail::EvoStateLock lock(state_sync_);
                mfl_rotary_press_slot_.exitLocked(tid, gen, state_sync_);
            }
        }
        return;
    }

    if (m.fblock == kVehicleFblock) {
        readGear(m);
        return;
    }

    if (m.fblock != kControllerFblock) {
        return;
    }
    ++e5_messages_;
    if (!readTouchSurface(m)) {
        logUnhandledController(m);
    }

    if (m.op == kMostOpStatus) {
        const bool chosen = (protocol_.kind() != CcsProtocol::kUnknown);
        if (!protocol_.accept(m.inst, m.fkt)) {
            if (!other_protocol_logged_) {
                other_protocol_logged_ = true;
                CARPLAY_LOG_INFO("knob",
                                 "E5.%02x fkt 0x%03x ignored: active protocol is %s",
                                 m.inst,
                                 m.fkt,
                                 CcsProtocol::name(protocol_.kind()));
            }
            return;
        }
        if (!chosen && protocol_.kind() != CcsProtocol::kUnknown) {
            CARPLAY_LOG_INFO("knob", "controller protocol locked: %s",
                             CcsProtocol::name(protocol_.kind()));
        }
    }

    const uint8_t* data = m.data;
    uint8_t keys[8];
    if (m.inst == CcsDecoder::kInstance &&
        (m.fkt == 0xC47U || m.fkt == 0xC4FU) &&
        m.op == kMostOpStatus &&
        m.data != NULL &&
        m.len <= sizeof(keys)) {
        normalizePushButtons(m.data, m.len, push_prev_, keys);
        data = keys;
    }

    CcsEvent ev[8];
    const int n = decoder_.feed(m.fblock,
                                m.inst,
                                m.fkt,
                                static_cast<uint8_t>(m.op),
                                data,
                                m.len,
                                ev,
                                8);
    if (n <= 0) {
        // Older CCS (E5.01, 0xC20) repeats status=2 while TILT_LEFT or BACK is held. Refresh
        // the synchronous app-key marker so a long tilt/hold never ages past kAppKeyS and
        // drops iDrive out of blank state 13, without emitting duplicate HID events.
        if (m.inst == CcsDecoder::kCcsInstance && m.fkt == 0xC20U &&
            m.op == kMostOpStatus && m.data != NULL && m.len >= 7U &&
            m.data[2] != 0xFFU && m.data[3] == 2U) {
            CcsKey held_key = kCcsKeyNone;
            const char* held_name = NULL;
            if (m.data[5] == 0x1DU && m.data[4] == 8U) {
                held_key = kCcsKeyLeft;
                held_name = "TILT_LEFT";
            } else if (m.data[5] == 0x00U && (m.data[6] & kCcsBtnBack) != 0U) {
                held_key = kCcsKeyBack;
                held_name = "BACK";
            }
            if (held_key != kCcsKeyNone) {
                const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
                AppKeyCallback acb = NULL;
                void* auser = NULL;
                uint64_t agen = 0U;
                bool a_entered = false;
                {
                    detail::EvoStateLock lock(state_sync_);
                    if (mode_ == kInputForward && owned_) {
                        a_entered = app_key_slot_.tryEnterLocked(tid, acb, auser, agen);
                    }
                }
                if (a_entered) {
                    acb(held_key, true, held_name, auser);
                    detail::EvoStateLock lock(state_sync_);
                    app_key_slot_.exitLocked(tid, agen, state_sync_);
                }
            }
        }
        return;
    }

    const detail::CallbackThreadId tid = detail::currentCallbackThreadId();
    for (int i = 0; i < n; ++i) {
        if (ev[i].kind == CcsEvent::kRotary) {
            EventCallback ecb = NULL;
            void* euser = NULL;
            uint64_t egen = 0U;
            bool e_entered = false;
            Zbe3Callback zcb = NULL;
            void* zuser = NULL;
            uint64_t zgen = 0U;
            bool z_entered = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward && owned_) {
                    e_entered = event_slot_.tryEnterLocked(tid, ecb, euser, egen);
                    z_entered = zbe3_slot_.tryEnterLocked(tid, zcb, zuser, zgen);
                }
            }
            if (e_entered) {
                ecb(ev[i], euser);
            }
            if (z_entered) {
                int rem = ev[i].delta;
                while (rem != 0) {
                    int chunk = rem;
                    if (chunk > 127) chunk = 127;
                    if (chunk < -127) chunk = -127;
                    rem -= chunk;
                    hid::Zbe3Event hw;
                    hw.center_pressed = sent_push_;
                    hw.button_mask = sent_buttons_;
                    hw.dir_mask = 0U;
                    hw.rotary_delta = static_cast<int8_t>(chunk);
                    zcb(hw, zuser);
                }
            }
            if (e_entered || z_entered) {
                detail::EvoStateLock lock(state_sync_);
                if (z_entered) {
                    zbe3_slot_.exitLocked(tid, zgen, state_sync_);
                }
                if (e_entered) {
                    event_slot_.exitLocked(tid, egen, state_sync_);
                }
            } else {
                noteDropped(ev[i].name, ev[i].delta, false);
            }
            continue;
        }

        if (ev[i].kind != CcsEvent::kKey) {
            continue;
        }

        if (ev[i].down) {
            AppKeyCallback acb = NULL;
            void* auser = NULL;
            uint64_t agen = 0U;
            bool a_entered = false;
            bool keep_carplay = false;
            {
                detail::EvoStateLock lock(state_sync_);
                if (mode_ == kInputForward && owned_ &&
                    classifyAppKey(ev[i].key, phone_to_idrive_, keep_carplay)) {
                    a_entered = app_key_slot_.tryEnterLocked(tid, acb, auser, agen);
                }
            }
            if (a_entered) {
                acb(ev[i].key, keep_carplay, ev[i].name, auser);
                detail::EvoStateLock lock(state_sync_);
                app_key_slot_.exitLocked(tid, agen, state_sync_);
            }
        }

        const uint8_t hbit = hardKeyBit(ev[i].key);
        HardKeyCallback hcb = NULL;
        void* huser = NULL;
        uint64_t hgen = 0U;
        bool h_entered = false;

        EventCallback ecb = NULL;
        void* euser = NULL;
        uint64_t egen = 0U;
        bool e_entered = false;
        Zbe3Callback zcb = NULL;
        void* zuser = NULL;
        uint64_t zgen = 0U;
        bool z_entered = false;

        bool forward_ccs = false;
        bool emit_zbe3 = false;
        hid::Zbe3Event zbe3_hw;

        {
            detail::EvoStateLock lock(state_sync_);
            const bool send = (mode_ == kInputForward && owned_);
            const bool phone_idrive = phone_to_idrive_;

            if (hbit != 0U) {
                if (ev[i].down) {
                    if (send || (mode_ == kInputForward && ev[i].key == kCcsKeyMedia)) {
                        h_entered = hard_key_slot_.tryEnterLocked(tid, hcb, huser, hgen);
                        if (h_entered) {
                            hard_key_down_ |= hbit;
                        }
                    }
                } else if ((hard_key_down_ & hbit) != 0U) {
                    hard_key_down_ &= static_cast<uint8_t>(~hbit);
                    h_entered = hard_key_slot_.tryEnterLocked(tid, hcb, huser, hgen);
                }
            }

            if (!h_entered) {
                if (ev[i].dir_mask != 0U) {
                    if (send) {
                        forward_ccs = true;
                        if (ev[i].down) {
                            emit_zbe3 = true;
                            zbe3_hw.center_pressed = sent_push_;
                            zbe3_hw.button_mask = sent_buttons_;
                            zbe3_hw.dir_mask = ev[i].dir_mask;
                            zbe3_hw.rotary_delta = 0;
                        } else {
                            // Back to the middle: the iPhone sees the stick's position, so without
                            // this the next tilt to the same side would change nothing.
                            emit_zbe3 = true;
                            zbe3_hw.center_pressed = sent_push_;
                            zbe3_hw.button_mask = sent_buttons_;
                        }
                    }
                } else if (ev[i].key == kCcsKeyCenter) {
                    if (ev[i].down) {
                        if (send) {
                            sent_push_ = true;
                            forward_ccs = true;
                        }
                    } else if (sent_push_) {
                        sent_push_ = false;
                        forward_ccs = true;
                    }
                    if (forward_ccs) {
                        emit_zbe3 = true;
                        zbe3_hw.center_pressed = sent_push_;
                        zbe3_hw.button_mask = sent_buttons_;
                    }
                } else {
                    const uint8_t bit = ev[i].btn_mask;
                    if (bit != 0U && isCarPlayKnobBit(bit) &&
                        !(bit == kCcsBtnCom && phone_idrive && ev[i].down)) {
                        if (ev[i].down) {
                            if (send) {
                                sent_buttons_ |= bit;
                                forward_ccs = true;
                            }
                        } else if ((sent_buttons_ & bit) != 0U) {
                            sent_buttons_ &= static_cast<uint8_t>(~bit);
                            forward_ccs = true;
                        }
                        if (forward_ccs) {
                            emit_zbe3 = true;
                            zbe3_hw.center_pressed = sent_push_;
                            zbe3_hw.button_mask = sent_buttons_;
                        }
                    }
                }
                if (forward_ccs) {
                    e_entered = event_slot_.tryEnterLocked(tid, ecb, euser, egen);
                }
                if (emit_zbe3) {
                    z_entered = zbe3_slot_.tryEnterLocked(tid, zcb, zuser, zgen);
                }
            }
        }

        if (h_entered) {
            hcb(ev[i].key, ev[i].down, ev[i].name, huser);
            detail::EvoStateLock lock(state_sync_);
            hard_key_slot_.exitLocked(tid, hgen, state_sync_);

            const bool send = (mode_ == kInputForward && owned_);
            const bool phone_idrive = phone_to_idrive_;
            const uint8_t bit = ev[i].btn_mask;
            if (bit != 0U && isCarPlayKnobBit(bit) &&
                !(bit == kCcsBtnCom && phone_idrive && ev[i].down)) {
                if (ev[i].down) {
                    if (send) {
                        sent_buttons_ |= bit;
                        forward_ccs = true;
                    }
                } else if ((sent_buttons_ & bit) != 0U) {
                    sent_buttons_ &= static_cast<uint8_t>(~bit);
                    forward_ccs = true;
                }
                if (forward_ccs) {
                    emit_zbe3 = true;
                    zbe3_hw.center_pressed = sent_push_;
                    zbe3_hw.button_mask = sent_buttons_;
                    e_entered = event_slot_.tryEnterLocked(tid, ecb, euser, egen);
                    z_entered = zbe3_slot_.tryEnterLocked(tid, zcb, zuser, zgen);
                }
            }
        }

        if (e_entered) {
            ecb(ev[i], euser);
        }
        if (z_entered) {
            zcb(zbe3_hw, zuser);
        }
        if (e_entered || z_entered) {
            detail::EvoStateLock lock(state_sync_);
            if (z_entered) {
                zbe3_slot_.exitLocked(tid, zgen, state_sync_);
            }
            if (e_entered) {
                event_slot_.exitLocked(tid, egen, state_sync_);
            }
        }
        // MAP and NAV have no HID report; the hard key callback opens Maps with them.
        const bool opens_maps =
            h_entered && (ev[i].key == kCcsKeyMap || ev[i].key == kCcsKeyNav);
        if (ev[i].down && !emit_zbe3 && !opens_maps) {
            noteDropped(ev[i].name, 0, ev[i].key == kCcsKeyCom);
        }
    }
}

void EvoKnob::readOlderProtocol() {
    static const uint8_t dummy[4] = {0U, 0U, 0U, 0U};
    for (size_t i = 0; i < sizeof(kOlderCcsFunctions) / sizeof(kOlderCcsFunctions[0]); ++i) {
        VmostMsgOut m;
        buildVmostGet(m, kControllerFblock, CcsDecoder::kCcsInstance, kOlderCcsFunctions[i], dummy);
        if (vmost_.send(&m) == 0) {
            ++gets_;
        }
    }
}

/// Opens vmostd's filter for the touch functions (#54), once per connection and only while the touch
/// surface is used or the log is kept. readTouchSurface() and logUnhandledController() show the answers.
void EvoKnob::askTouchFunctions() {
    if (touch_asked_) {
        return;
    }
    {
        detail::EvoStateLock lock(state_sync_);
        if (!log_kept_ && !touchpad_) {
            return;
        }
    }
    touch_asked_ = true;
    static const uint8_t dummy[4] = {0U, 0U, 0U, 0U};
    bool sent = false;
    for (int r = 0; r < n_registered_; ++r) {
        if (registered_[r] != CcsDecoder::kCcsInstance && registered_[r] != CcsDecoder::kInstance) {
            continue;  // no controller protocol is known on E5.05
        }
        for (size_t i = 0; i < sizeof(kTouchProbeFunctions) / sizeof(kTouchProbeFunctions[0]); ++i) {
            VmostMsgOut m;
            buildVmostGet(m, kControllerFblock, registered_[r], kTouchProbeFunctions[i], dummy);
            if (vmost_.send(&m) == 0) {
                ++gets_;
                sent = true;
            }
        }
    }
    if (sent) {
        CARPLAY_LOG_INFO("knob",
                         "asked the controller for its touch functions (#54)");
    }
}

/// Tells a controller with a touch surface to report it (#54), once each time CarPlay takes the
/// screen, only while the surface is used or the log is kept. It is the message iDrive sends when one of its own
/// screens wants touch. Without an answer to the Get of 0xC43 or 0xC44 nothing is sent, so a controller
/// without a touch surface never gets it.
///
/// It is never switched off from here: iDrive remembers its own last setting and does not send the
/// same one again, so an "off" from carplayd could leave iDrive's map without touch until iDrive
/// changes the mode. Left on, nothing happens: iDrive ignores the gestures while its own mode is off.
void EvoKnob::askTouchReports() {
    bool log_kept = false;
    bool on_screen = false;
    bool screen_changed = false;
    bool ask = false;
    {
        detail::EvoStateLock lock(state_sync_);
        if (!log_kept_ && !touchpad_) {
            return;
        }
        log_kept = log_kept_;
        on_screen = owned_;
        screen_changed = on_screen != screen_logged_;
        if (touch_reports_due_ && mode_ == kInputForward && touch_surface_ &&
            !touch_reports_refused_) {
            touch_reports_due_ = false;
            ask = true;
        }
    }
    if (screen_changed) {
        screen_logged_ = on_screen;
    }
    if (screen_changed && log_kept) {
        CARPLAY_LOG_INFO("knob", "CarPlay %s the screen", on_screen ? "has" : "left");
    }
    if (!ask) {
        return;
    }
    // Counter, character mode, character set, gesture mask (32 bit, big-endian), position on.
    const uint8_t on[8] = {touch_counter_, 0x00U, 0xFFU, 0x00U, 0x00U, 0x00U, 0xBFU, 0x01U};
    touch_counter_ = static_cast<uint8_t>((touch_counter_ + 1U) % kTouchCounters);
    VmostMsgOut m;
    buildVmostSet(m, kControllerFblock, CcsDecoder::kCcsInstance, kTouchControlFkt, on, sizeof(on));
    if (vmost_.send(&m) != 0) {
        CARPLAY_LOG_INFO("knob", "could not ask the controller to report touch (#54)");
        return;
    }
    touch_reports_asked_ = true;
    CARPLAY_LOG_INFO("knob",
                     "asked the controller to report touch (counter %u; #54)",
                     static_cast<unsigned>(on[0]));
}

/// Where the iDrive plugin does not load, or iDrive does not pass the gear on to it, nobody else tells
/// carplayd that reverse is engaged and the picture covers the camera (#58). Asks the car itself, once
/// per connection; after the first answer it reports every change by itself.
void EvoKnob::askGear() {
    if (gear_asked_) {
        if (gear_waiting_ && static_cast<uint32_t>(clock_() - gear_asked_ms_) >= kGearAnswerMs) {
            gear_waiting_ = false;
            CARPLAY_LOG_INFO("knob", "the car did not answer the gear request");
        }
        return;
    }
    gear_asked_ = true;
    gear_registered_ = vmost_.shadowRegister(kVehicleFblock, kVehicleInstance) == 0;
    static const uint8_t dummy[4] = {0U, 0U, 0U, 0U};
    for (size_t i = 0; gear_registered_ && i < kGearFunctionCount; ++i) {
        VmostMsgOut m;
        buildVmostGet(m, kVehicleFblock, kVehicleInstance, kGearFunctions[i].fkt, dummy);
        if (vmost_.send(&m) == 0) {
            ++gets_;
            gear_waiting_ = true;
        }
    }
    if (!gear_waiting_) {
        CARPLAY_LOG_INFO("knob", "could not ask the car for its gear (#58)");
        return;
    }
    gear_asked_ms_ = clock_();
    CARPLAY_LOG_INFO("knob", "asked the car for its gear (#58)");
}

void EvoKnob::run() {
    if (vmost_.connect(&EvoKnob::vmostCallback, this, 0) != 0) {
        CARPLAY_LOG_WARN("knob", "vmostd refused connection");
        return;
    }
    connected_ = true;
    touch_asked_ = false;
    touch_surface_ = false;
    touch_reports_asked_ = false;
    touch_reports_refused_ = false;
    gear_asked_ = false;
    gear_registered_ = false;
    gear_waiting_ = false;
    gear_errors_ = 0U;

    n_registered_ = 0;
    for (size_t i = 0; i < sizeof(kCcsInstances); ++i) {
        if (vmost_.shadowRegister(kControllerFblock, kCcsInstances[i]) == 0) {
            registered_[n_registered_++] = kCcsInstances[i];
        }
    }

    static const uint8_t dummy[4] = {0U, 0U, 0U, 0U};
    if (n_registered_ > 0) {
        for (size_t i = 0; i < sizeof(kCcs35upFunctions) / sizeof(kCcs35upFunctions[0]); ++i) {
            VmostMsgOut m;
            buildVmostGet(m, kControllerFblock, CcsDecoder::kInstance, kCcs35upFunctions[i], dummy);
            if (vmost_.send(&m) == 0) {
                ++gets_;
            }
        }
        protocol_.ccs35upAsked(monoMs32());
        if (query_older_immediately_) {
            protocol_.markOlderAsked();
            readOlderProtocol();
        }
    }

    int fd = -1;
    if (n_registered_ > 0 && vmost_.fileDescriptorGet(&fd) == 0 && fd >= 0) {
        // Volume buttons + MFL telephone + MFL PTT + what the thumbwheel needs (thumbwheel.hpp)
        static const uint8_t vol_inst[2] = {kVolumeCsInstance, kVolumeMflInstance};
        static const uint16_t vol_fkt[2] = {kVolumeCsFkt, kVolumeMflFkt};
        n_vol_registered_ = 0;
        for (int i = 0; i < 2; ++i) {
            if (vmost_.shadowRegister(kVolumeFblock, vol_inst[i]) == 0) {
                vol_registered_[n_vol_registered_++] = vol_inst[i];
                VmostMsgOut vm;
                buildVmostGet(vm, kVolumeFblock, vol_inst[i], vol_fkt[i], dummy);
                if (vmost_.send(&vm) == 0) {
                    ++gets_;
                }
                if (vol_inst[i] == kVolumeCsInstance) {
                    VmostMsgOut am;
                    buildVmostGet(am, kVolumeFblock, kVolumeCsInstance, kAudioButtonFkt, dummy);
                    if (vmost_.send(&am) == 0) {
                        ++gets_;
                    }
                    VmostMsgOut pm;
                    buildVmostGet(pm, kVolumeFblock, kVolumeCsInstance, kPanelSearchFkt, dummy);
                    if (vmost_.send(&pm) == 0) {
                        ++gets_;
                    }
                }
                if (vol_inst[i] == kVolumeMflInstance) {
                    static const uint16_t mfl_fkts[] = {
                        kMflTelephoneFkt,
                        kMflPttFkt,
                        kMflModeFkt,
                        kMflSearchFkt,
                        kMflRotaryStepsFkt,
                        kMflRotaryPressFkt
                    };
                    for (size_t j = 0; j < sizeof(mfl_fkts) / sizeof(mfl_fkts[0]); ++j) {
                        VmostMsgOut mm;
                        buildVmostGet(mm, kVolumeFblock, kVolumeMflInstance, mfl_fkts[j], dummy);
                        if (vmost_.send(&mm) == 0) {
                            ++gets_;
                        }
                    }
                }
            }
        }

        // AudioMaster volume level (20.00.C08)
        level_registered_ = (vmost_.shadowRegister(kAudioMasterFblock, kAudioMasterInstance) == 0);
        if (level_registered_) {
            static const uint8_t record[2] = {0x01U, 0x00U};
            VmostMsgOut lm;
            buildVmostGet(lm, kAudioMasterFblock, kAudioMasterInstance, kVolumeLevelFkt, record,
                          sizeof(record));
            if (vmost_.send(&lm) == 0) {
                ++gets_;
            }
        }

#ifndef _WIN32
        class KnobVmostPort : public VmostPort {
        public:
            KnobVmostPort(VmostClient& client, int vmost_fd, bool& connected_ref)
                : client_(client), fd_(vmost_fd), connected_(connected_ref) {}
            virtual bool shadowRegister(uint8_t fblock_id, uint8_t inst) {
                return client_.shadowRegister(fblock_id, inst) == 0;
            }
            virtual void shadowDeregister(uint8_t fblock_id, uint8_t inst) {
                client_.shadowDeregister(fblock_id, inst);
            }
            virtual bool send(VmostMsgOut& msg) {
                return client_.send(&msg) == 0;
            }
            virtual int fblock(uint8_t fblock_id, uint8_t inst, bool on) {
                if (on) {
                    return client_.fblockRegister != NULL
                               ? client_.fblockRegister(fblock_id, inst)
                               : -1;
                }
                return client_.fblockDeregister != NULL
                           ? client_.fblockDeregister(fblock_id, inst)
                           : -1;
            }
            virtual int flush(uint16_t addr, uint8_t fblock_id, uint8_t inst) {
                if (client_.packetizerFlush == NULL) {
                    return -1;
                }
                return client_.packetizerFlush(addr, fblock_id, inst, 0x300U, 0);
            }
            virtual bool canFlush() const { return client_.packetizerFlush != NULL; }
            virtual void pump(int ms) {
                if (ms <= 0 || !connected_ || fd_ < 0) {
                    return;
                }
                const uint32_t start_ms = monoMs32();
                for (;;) {
                    const uint32_t elapsed = static_cast<uint32_t>(monoMs32() - start_ms);
                    if (elapsed >= static_cast<uint32_t>(ms)) {
                        break;
                    }
                    struct pollfd pf;
                    pf.fd = fd_;
                    pf.events = POLLIN;
                    pf.revents = 0;
                    const int rem = ms - static_cast<int>(elapsed);
                    const int pr = poll(&pf, 1, rem);
                    if (pr < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        break;
                    }
                    if (pr == 0) {
                        break;
                    }
                    if (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        connected_ = false;
                        break;
                    }
                    if (pf.revents & POLLIN) {
                        if (client_.processMessages() != 0) {
                            connected_ = false;
                            break;
                        }
                    }
                }
            }
        private:
            VmostClient& client_;
            int fd_;
            bool& connected_;
        };
        KnobVmostPort peer_port(vmost_, fd, connected_);

        for (;;) {
            {
                detail::EvoStateLock lock(state_sync_);
                if (!running_) {
                    break;
                }
            }
            int wait_ms = 100;
            if (peer_ != NULL) {
                const int due = peer_->dueInMs(monoMs32());
                if (due >= 0 && due < wait_ms) {
                    wait_ms = due;
                }
            }
            struct pollfd p;
            p.fd = fd;
            p.events = POLLIN;
            p.revents = 0;
            const int r = poll(&p, 1, wait_ms);
            if (r < 0 && errno != EINTR) {
                break;
            }
            if (r > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                break;
            }
            if (r > 0 && (p.revents & POLLIN)) {
                if (vmost_.processMessages() != 0) {
                    connected_ = false;
                    break;
                }
            }
            if (!owned()) {
                releaseHeldKeys("picture gone");
            }
            closeLogBursts(false);
            const uint32_t now_ms = monoMs32();
            if (protocol_.olderDue(now_ms)) {
                readOlderProtocol();
            }
            askTouchFunctions();
            askTouchReports();
            askGear();
            if (peer_ != NULL) {
                peer_->tick(now_ms, peer_port);
            }
        }
        if (peer_ != NULL && connected_) {
            peer_->finish(peer_port);
        }
#endif
    }

    releaseHeldKeys("controller stopped");
    setGearReverse(0U);  // nobody would take a reverse back any more
    closeLogBursts(true);
    if (connected_) {
        if (level_registered_) {
            vmost_.shadowDeregister(kAudioMasterFblock, kAudioMasterInstance);
            level_registered_ = false;
        }
        if (gear_registered_) {
            vmost_.shadowDeregister(kVehicleFblock, kVehicleInstance);
            gear_registered_ = false;
        }
        for (int i = 0; i < n_vol_registered_; ++i) {
            vmost_.shadowDeregister(kVolumeFblock, vol_registered_[i]);
        }
        n_vol_registered_ = 0;
        for (int i = 0; i < n_registered_; ++i) {
            vmost_.shadowDeregister(kControllerFblock, registered_[i]);
        }
        n_registered_ = 0;
        vmost_.disconnect();
        connected_ = false;
    }
}

}  // namespace platform
}  // namespace carplay
