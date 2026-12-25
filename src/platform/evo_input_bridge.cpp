#include "carplay/platform/evo_input_bridge.hpp"

#include "carplay/platform/log.hpp"

#include <string.h>
#include <time.h>

namespace carplay {
namespace platform {

namespace {

const char kSent[] = "sent to the iPhone";
const char kNotSent[] = "not sent: no event connection to the iPhone";
const char kDropNoScreen[] = "dropped: CarPlay does not have the screen";
const char kDropCall[] = "dropped: call, the key stays with iDrive";
const char kDropMenu[] = "dropped: MENU is set to leave CarPlay";
const char kDropNoSkip[] = "dropped: the car plays the music itself (no Car speakers route)";

const char* sentOrNot(bool sent) { return sent ? kSent : kNotSent; }

}  // namespace

EvoInputBridge::EvoInputBridge(Reactor& reactor,
                               SessionServer& server,
                               const EvoInputBridgeConfig& config,
                               EvoInputListener* listener)
    : reactor_(reactor),
      server_(server),
      config_(config),
      listener_(listener),
      knob_(NULL),
      touch_(NULL),
      owned_(false),
      picture_started_(true),
      touch_slots_(hid::kTouchContacts),
      touch_down_(false),
      last_press_ms_(0U),
      tilt_x_(0),
      tilt_y_(0),
      nudging_(false),
      tilt_held_ms_(0U),
      nudge_timer_(Reactor::kNoTimer),
      media_down_(false),
      tel_down_(false),
      mfl_tel_down_(false),
      call_answered_(false),
      mfl_ptt_down_(false),
      mfl_ptt_down_ms_(0U),
      media_skip_enabled_(false),
      mfl_skip_dir_(0),
      mfl_skip_panel_(false),
      mfl_skip_down_ms_(0U),
      mfl_rotary_press_down_(false),
      mfl_rotary_press_down_ms_(0U),
      now_ms_(&EvoInputBridge::monoMs),
      key_log_(false),
      logged_dirs_(0U),
      logged_buttons_(0U),
      logged_push_(false),
      turn_log_timer_(Reactor::kNoTimer),
      touch_reports_sent_(0U),
      knob_reports_sent_(0U),
      media_reports_sent_(0U),
      telephony_reports_sent_(0U),
      siri_requests_sent_(0U),
      post_pending_(false) {}

EvoInputBridge::~EvoInputBridge() {
    detach();
    cancelNudge();
    flushTurnLog();
    reactor_.cancelPosted(&EvoInputBridge::onPostedDrain, this);
}

void EvoInputBridge::attach(EvoKnob* knob, EvoTouch* touch) {
    detach();
    knob_ = knob;
    touch_ = touch;
    if (knob_ != NULL) {
        knob_->setOwned(owned_);
        knob_->setPhoneToIdrive(config_.phone_to_idrive);
        knob_->setZbe3Callback(&EvoInputBridge::zbe3Thunk, this);
        knob_->setMflTelephoneCallback(&EvoInputBridge::mflTelThunk, this);
        knob_->setMflPttCallback(&EvoInputBridge::mflPttThunk, this);
        knob_->setMflSkipCallback(&EvoInputBridge::mflSkipThunk, this);
        knob_->setMflRotaryTurnCallback(&EvoInputBridge::mflRotaryTurnThunk, this);
        knob_->setMflRotaryPressCallback(&EvoInputBridge::mflRotaryPressThunk, this);
        knob_->setHardKeyCallback(&EvoInputBridge::hardKeyThunk, this);
        knob_->setVolumeCallback(&EvoInputBridge::volStepThunk, this);
        knob_->setVolumeLevelCallback(&EvoInputBridge::volLevelThunk, this);
        knob_->setAudioButtonCallback(&EvoInputBridge::audioBtnThunk, this);
        knob_->setLogKept(key_log_);
        if (key_log_) {
            knob_->setDroppedCallback(&EvoInputBridge::droppedThunk, this);
        }
    }
    if (touch_ != NULL) {
        if (config_.display_width > 0 && config_.display_height > 0) {
            touch_->setDisplaySize(static_cast<uint32_t>(config_.display_width),
                                   static_cast<uint32_t>(config_.display_height));
        }
        touch_->setOwned(owned_);
        touch_->setPictureStarted(picture_started_);
        touch_->setCallback(&EvoInputBridge::touchThunk, this);
    }
}

void EvoInputBridge::detach() {
    if (knob_ != NULL) {
        knob_->setZbe3Callback(NULL, NULL);
        knob_->setMflTelephoneCallback(NULL, NULL);
        knob_->setMflPttCallback(NULL, NULL);
        knob_->setMflSkipCallback(NULL, NULL);
        knob_->setMflRotaryTurnCallback(NULL, NULL);
        knob_->setMflRotaryPressCallback(NULL, NULL);
        knob_->setHardKeyCallback(NULL, NULL);
        knob_->setVolumeCallback(NULL, NULL);
        knob_->setVolumeLevelCallback(NULL, NULL);
        knob_->setAudioButtonCallback(NULL, NULL);
        knob_->setDroppedCallback(NULL, NULL);
        knob_->setLogKept(false);
        knob_ = NULL;
    }
    if (touch_ != NULL) {
        touch_->setCallback(NULL, NULL);
        touch_ = NULL;
    }
}

void EvoInputBridge::setDisplaySize(int32_t width_pixels, int32_t height_pixels) {
    config_.display_width = width_pixels > 0 ? width_pixels : 0;
    config_.display_height = height_pixels > 0 ? height_pixels : 0;
    if (touch_ != NULL && width_pixels > 0 && height_pixels > 0) {
        touch_->setDisplaySize(static_cast<uint32_t>(width_pixels),
                               static_cast<uint32_t>(height_pixels));
    }
}

void EvoInputBridge::setOwned(bool owned) {
    if (owned_ == owned) {
        return;
    }
    owned_ = owned;
    if (knob_ != NULL) {
        knob_->setOwned(owned);
    }
    if (touch_ != NULL) {
        touch_->setOwned(owned);
    }
    if (!owned) {
        releaseHeldInputs(true);
    }
}

void EvoInputBridge::setPictureStarted(bool started) {
    picture_started_ = started;
    if (touch_ != NULL) {
        touch_->setPictureStarted(started);
    }
}

void EvoInputBridge::setPhoneToIdrive(bool phone_to_idrive) {
    config_.phone_to_idrive = phone_to_idrive;
    if (knob_ != NULL) {
        knob_->setPhoneToIdrive(phone_to_idrive);
    }
}

void EvoInputBridge::setMediaSkipEnabled(bool enabled) {
    media_skip_enabled_ = enabled;
    if (!enabled) {
        mfl_skip_dir_ = 0;
        mfl_rotary_press_down_ = false;
    }
}

void EvoInputBridge::onSessionEnded() {
    call_answered_ = false;
    releaseHeldInputs(false);
}

void EvoInputBridge::setKeyLog(bool on) {
    if (key_log_ == on) {
        return;
    }
    flushTurnLog();
    key_log_ = on;
    if (knob_ != NULL) {
        knob_->setLogKept(on);
        if (on) {
            knob_->setDroppedCallback(&EvoInputBridge::droppedThunk, this);
        } else {
            knob_->setDroppedCallback(NULL, NULL);
        }
    }
}

void EvoInputBridge::logKey(const char* what, const char* outcome) {
    if (!key_log_) {
        return;
    }
    flushTurnLog();  // keeps the order
    CARPLAY_LOG_INFO("input", "%s: %s", what, outcome);
}

/// Logs what is pressed in `hw` and was not in the event before; the arguments say what became of it.
void EvoInputBridge::logZbe3Presses(const hid::Zbe3Event& hw, const char* knob, const char* menu,
                                    const char* media, const char* com) {
    const uint8_t buttons = static_cast<uint8_t>(hw.button_mask & ~logged_buttons_);
    if (hw.center_pressed && !logged_push_) {
        logKey("PUSH", knob);
    }
    if ((buttons & hid::zbe3::kBtnMenu) != 0U) {
        logKey("MENU", menu);
    }
    if ((buttons & hid::zbe3::kBtnBack) != 0U) {
        logKey("BACK", knob);
    }
    if ((buttons & hid::zbe3::kBtnMedia) != 0U) {
        logKey("MEDIA", media);
    }
    if ((buttons & hid::zbe3::kBtnCom) != 0U) {
        logKey("COM", com);
    }
    logged_push_ = hw.center_pressed;
    logged_buttons_ = hw.button_mask;
    if (hw.rotary_delta != 0) {
        return;  // a turn says nothing about the tilt
    }
    const uint8_t dirs = static_cast<uint8_t>(hw.dir_mask & ~logged_dirs_);
    if ((dirs & hid::zbe3::kDirUp) != 0U) {
        logKey("TILT_UP", knob);
    }
    if ((dirs & hid::zbe3::kDirRight) != 0U) {
        logKey("TILT_RIGHT", knob);
    }
    if ((dirs & hid::zbe3::kDirDown) != 0U) {
        logKey("TILT_DOWN", knob);
    }
    if ((dirs & hid::zbe3::kDirLeft) != 0U) {
        logKey("TILT_LEFT", knob);
    }
    logged_dirs_ = hw.dir_mask;
}

void EvoInputBridge::logTurn(TurnSource source, int delta, const char* outcome) {
    if (!key_log_ || delta == 0) {
        return;
    }
    TurnLog& t = turn_log_[source];
    if (t.outcome != NULL && strcmp(t.outcome, outcome) != 0) {
        flushTurnLog();
    }
    t.outcome = outcome;
    if (delta > 0) {
        t.right += static_cast<unsigned>(delta);
    } else {
        t.left += static_cast<unsigned>(-delta);
    }
    if (turn_log_timer_ == Reactor::kNoTimer) {
        turn_log_timer_ = reactor_.startTimer(static_cast<int64_t>(kTurnLogMs), 0, this);
    }
}

void EvoInputBridge::flushTurnLog() {
    if (turn_log_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(turn_log_timer_);
        turn_log_timer_ = Reactor::kNoTimer;
    }
    for (int i = 0; i < kTurnSources; ++i) {
        const TurnLog t = turn_log_[i];
        if (t.outcome == NULL) {
            continue;
        }
        turn_log_[i] = TurnLog();
        if (i == kTurnController) {
            CARPLAY_LOG_INFO("input", "turned %u right, %u left: %s", t.right, t.left, t.outcome);
        } else {
            CARPLAY_LOG_INFO("input", "wheel roller: %u next, %u previous: %s", t.right, t.left,
                             t.outcome);
        }
    }
}

void EvoInputBridge::releaseHeldInputs(bool send_hid) {
    if (touch_down_) {
        const std::vector<hid::TouchContact> released =
            touch_slots_.assign(std::vector<hid::TouchContact>());
        if (send_hid && !released.empty()) {
            const std::vector<uint8_t> report =
                hid::touchReport(released, config_.display_width, config_.display_height);
            if (server_.sendHidReport(hid::kUidTouchscreen, report)) {
                ++touch_reports_sent_;
            }
        }
        touch_down_ = false;
    }
    touch_slots_.reset();

    cancelNudge();
    const hid::KnobState zero;
    if (!(last_knob_state_ == zero)) {
        if (send_hid && server_.sendHidReport(hid::kUidKnob, hid::knobReport(zero))) {
            ++knob_reports_sent_;
        }
        last_knob_state_ = zero;
    }
    media_down_ = false;
    tel_down_ = false;
    mfl_tel_down_ = false;
    if (mfl_ptt_down_) {
        logKey("wheel VOICE", "dropped: CarPlay lost the screen or the iPhone while it was held");
    }
    mfl_ptt_down_ = false;
    logged_dirs_ = 0U;
    logged_buttons_ = 0U;
    logged_push_ = false;
}

bool EvoInputBridge::enqueue(const QueuedItem& item) {
    // The post happens under queue_mutex_ so a second producer can never see
    // post_pending_ == true for a drain that then fails to get scheduled (its
    // event would sit in queue_ until some later input). Reactor::post() only
    // takes the reactor's own mutex and drainQueue() runs handlers unlocked,
    // so there is no lock-order inversion.
    LockGuard lock(queue_mutex_);
    if (config_.max_queued_events > 0U && queue_.size() >= config_.max_queued_events) {
        return false;
    }
    queue_.push_back(item);
    if (!post_pending_) {
        if (!reactor_.post(&EvoInputBridge::onPostedDrain, this)) {
            queue_.pop_back();
            return false;
        }
        post_pending_ = true;
    }
    return true;
}

void EvoInputBridge::onPostedDrain(void* ctx) {
    static_cast<EvoInputBridge*>(ctx)->drainQueue();
}

void EvoInputBridge::drainQueue() {
    std::vector<QueuedItem> local;
    {
        LockGuard lock(queue_mutex_);
        local.swap(queue_);
        post_pending_ = false;
    }
    for (size_t i = 0; i < local.size(); ++i) {
        const QueuedItem& it = local[i];
        switch (it.type) {
            case QueuedItem::kTouch:
                handleTouch(it.touch);
                break;
            case QueuedItem::kZbe3:
                handleZbe3(it.zbe3);
                break;
            case QueuedItem::kMflTel:
                handleMflTelephone(it.pressed);
                break;
            case QueuedItem::kMflPtt:
                handleMflPtt(it.pressed);
                break;
            case QueuedItem::kMflSkip:
                handleMflSkip(it.skip_dir, it.skip_panel);
                break;
            case QueuedItem::kMflRotaryTurn:
                handleMflRotaryTurn(it.skip_dir);
                break;
            case QueuedItem::kMflRotaryPress:
                handleMflRotaryPress(it.pressed);
                break;
            case QueuedItem::kHardKey:
                handleHardKey(it.key, it.pressed, it.name);
                break;
            case QueuedItem::kVolumeStep:
                if (listener_ != NULL) {
                    listener_->onVolumeStep(it.vol_steps, it.vol_dir);
                }
                break;
            case QueuedItem::kVolumeLevel:
                if (listener_ != NULL) {
                    listener_->onVolumeLevel(it.vol_level);
                }
                break;
            case QueuedItem::kAudioButton:
                if (listener_ != NULL) {
                    listener_->onAudioButton();
                }
                break;
            case QueuedItem::kDropped:
                if (it.delta != 0) {
                    logTurn(kTurnController, it.delta, it.why);
                } else {
                    logKey(it.name, it.why);
                }
                break;
        }
    }
}

bool EvoInputBridge::submitTouch(const TouchEventOut& ev) {
    QueuedItem it;
    it.type = QueuedItem::kTouch;
    it.touch = ev;
    return enqueue(it);
}

bool EvoInputBridge::submitZbe3(const hid::Zbe3Event& hw) {
    QueuedItem it;
    it.type = QueuedItem::kZbe3;
    it.zbe3 = hw;
    return enqueue(it);
}

bool EvoInputBridge::submitMflTelephone(bool pressed) {
    QueuedItem it;
    it.type = QueuedItem::kMflTel;
    it.pressed = pressed;
    return enqueue(it);
}

bool EvoInputBridge::submitMflPtt(bool pressed) {
    QueuedItem it;
    it.type = QueuedItem::kMflPtt;
    it.pressed = pressed;
    return enqueue(it);
}

bool EvoInputBridge::submitMflSkip(int direction, bool panel) {
    QueuedItem it;
    it.type = QueuedItem::kMflSkip;
    it.skip_dir = direction;
    it.skip_panel = panel;
    return enqueue(it);
}

bool EvoInputBridge::submitMflRotaryTurn(int direction) {
    QueuedItem it;
    it.type = QueuedItem::kMflRotaryTurn;
    it.skip_dir = direction;
    return enqueue(it);
}

bool EvoInputBridge::submitMflRotaryPress(bool pressed) {
    QueuedItem it;
    it.type = QueuedItem::kMflRotaryPress;
    it.pressed = pressed;
    return enqueue(it);
}

bool EvoInputBridge::submitHardKey(CcsKey key, bool pressed, const char* name) {
    QueuedItem it;
    it.type = QueuedItem::kHardKey;
    it.key = key;
    it.pressed = pressed;
    it.name = name;
    return enqueue(it);
}

bool EvoInputBridge::submitVolumeStep(unsigned steps, uint8_t direction) {
    QueuedItem it;
    it.type = QueuedItem::kVolumeStep;
    it.vol_steps = steps;
    it.vol_dir = direction;
    return enqueue(it);
}

bool EvoInputBridge::submitVolumeLevel(const VolumeLevel& level) {
    QueuedItem it;
    it.type = QueuedItem::kVolumeLevel;
    it.vol_level = level;
    return enqueue(it);
}

bool EvoInputBridge::submitAudioButton() {
    QueuedItem it;
    it.type = QueuedItem::kAudioButton;
    return enqueue(it);
}

bool EvoInputBridge::submitDropped(const char* name, int delta, const char* why) {
    QueuedItem it;
    it.type = QueuedItem::kDropped;
    it.name = name;
    it.delta = delta;
    it.why = why;
    return enqueue(it);
}

void EvoInputBridge::handleTouch(const TouchEventOut& ev) {
    if (!owned_) {
        return;
    }
    std::vector<hid::TouchContact> contacts;
    const bool is_up =
        (ev.action == TouchEventOut::kRelease || ev.action == TouchEventOut::kPointerUp);
    for (int i = 0; i < ev.n && i < kTouchMaxContacts; ++i) {
        const bool down = !(is_up && i == ev.index);
        contacts.push_back(hid::TouchContact(ev.p[i].id, down, ev.p[i].x, ev.p[i].y));
    }
    const std::vector<hid::TouchContact> slotted = touch_slots_.assign(contacts);
    if (slotted.empty()) {
        if (touch_down_) {
            touch_down_ = false;
        }
        return;
    }
    bool any_down = false;
    for (size_t i = 0; i < slotted.size(); ++i) {
        if (slotted[i].down) {
            any_down = true;
            break;
        }
    }
    const std::vector<uint8_t> report =
        hid::touchReport(slotted, config_.display_width, config_.display_height);
    if (server_.sendHidReport(hid::kUidTouchscreen, report)) {
        ++touch_reports_sent_;
        last_press_ms_ = now_ms_();
    }
    touch_down_ = any_down;
}

bool EvoInputBridge::sendKnobState(const hid::KnobState& state) {
    if (state == last_knob_state_) {
        return true;
    }
    const bool sent = server_.sendHidReport(hid::kUidKnob, hid::knobReport(state));
    if (sent) {
        ++knob_reports_sent_;
        if (state.select || last_knob_state_.select) {  // pressed or just let go
            last_press_ms_ = now_ms_();
        }
    }
    last_knob_state_ = state;
    return sent;
}

void EvoInputBridge::armNudgeTimer(uint32_t delay_ms) {
    if (nudge_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(nudge_timer_);
    }
    nudge_timer_ = reactor_.startTimer(static_cast<int64_t>(delay_ms), 0, this);
}

void EvoInputBridge::cancelNudge() {
    if (nudge_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(nudge_timer_);
        nudge_timer_ = Reactor::kNoTimer;
    }
    tilt_x_ = 0;
    tilt_y_ = 0;
    nudging_ = false;
}

bool EvoInputBridge::startNudge() {
    hid::KnobState state = last_knob_state_;
    state.x = tilt_x_;
    state.y = tilt_y_;
    nudging_ = true;
    const bool sent = sendKnobState(state);
    armNudgeTimer(kNudgeMs);
    return sent;
}

void EvoInputBridge::onTimer(uint32_t timer_id) {
    if (timer_id == turn_log_timer_) {
        turn_log_timer_ = Reactor::kNoTimer;
        flushTurnLog();
        return;
    }
    if (timer_id != nudge_timer_) {
        return;
    }
    nudge_timer_ = Reactor::kNoTimer;
    const bool held = (tilt_x_ != 0 || tilt_y_ != 0);
    if (!nudging_) {
        if (held) {
            startNudge();
        }
        return;
    }
    nudging_ = false;
    hid::KnobState rest = last_knob_state_;
    rest.x = 0;
    rest.y = 0;
    sendKnobState(rest);
    if (held && tilt_held_ms_ < kNudgeMaxHoldMs) {
        const uint32_t every = (tilt_held_ms_ == 0U) ? kNudgeFirstRepeatMs : kNudgeRepeatMs;
        tilt_held_ms_ += every;
        armNudgeTimer(every - kNudgeMs);
    }
}

void EvoInputBridge::handleZbe3(const hid::Zbe3Event& hw) {
    if (!owned_) {
        logZbe3Presses(hw, kDropNoScreen, kDropNoScreen, kDropNoScreen, kDropNoScreen);
        logged_dirs_ = 0U;  // the knob does not report the end of a tilt now
        logTurn(kTurnController, hw.rotary_delta, kDropNoScreen);
        return;
    }
    hid::Zbe3Event effective = hw;
    if (!config_.menu_to_carplay) {
        effective.button_mask = static_cast<uint8_t>(effective.button_mask & ~hid::zbe3::kBtnMenu);
    }

    hid::KnobState mapped;
    int32_t media_idx = hid::MEDIA_NONE;
    int32_t tel_idx = hid::TELEPHONY_NONE;
    hid::mapZbe3ToCarPlay(effective, mapped, media_idx, tel_idx);

    bool knob_sent = false;
    bool media_sent = false;
    bool tel_sent = false;
    if (mapped.wheel != 0) {
        cancelNudge();
        const hid::ReportSequence seq = hid::zbe3KnobReports(mapped);
        knob_sent = server_.sendHidReports(hid::kUidKnob, seq);
        if (knob_sent) {
            knob_reports_sent_ += seq.size();
        }
        logTurn(kTurnController, mapped.wheel, sentOrNot(knob_sent));
        last_knob_state_ = mapped;
        last_knob_state_.wheel = 0;
    } else {
        const int32_t x = mapped.x;
        const int32_t y = mapped.y;
        const bool new_tilt = (x != 0 || y != 0) && (x != tilt_x_ || y != tilt_y_);
        tilt_x_ = x;
        tilt_y_ = y;
        // A released tilt stays at the end of the axis until its kNudgeMs are over; a new one
        // starts from rest, or the iPhone would see no second movement to the same side.
        mapped.x = (nudging_ && !new_tilt) ? last_knob_state_.x : 0;
        mapped.y = (nudging_ && !new_tilt) ? last_knob_state_.y : 0;
        knob_sent = sendKnobState(mapped);
        if (new_tilt) {
            tilt_held_ms_ = 0U;
            knob_sent = startNudge();
        }
    }

    if (media_idx != hid::MEDIA_NONE) {
        if (!media_down_) {
            media_down_ = true;
            const hid::ReportSequence seq = hid::mediaPressReports(media_idx);
            media_sent = server_.sendHidReports(hid::kUidMedia, seq);
            if (media_sent) {
                media_reports_sent_ += seq.size();
            }
        }
    } else {
        media_down_ = false;
    }

    if (tel_idx != hid::TELEPHONY_NONE) {
        if (!tel_down_) {
            tel_down_ = true;
            if (!config_.phone_to_idrive) {
                const hid::ReportSequence seq = hid::telephonyPressReports(tel_idx);
                tel_sent = server_.sendHidReports(hid::kUidTelephony, seq);
                if (tel_sent) {
                    telephony_reports_sent_ += seq.size();
                }
            }
        }
    } else {
        tel_down_ = false;
    }
    logZbe3Presses(hw, sentOrNot(knob_sent),
                   config_.menu_to_carplay ? sentOrNot(knob_sent) : kDropMenu,
                   sentOrNot(media_sent),
                   config_.phone_to_idrive ? kDropCall : sentOrNot(tel_sent));
}

void EvoInputBridge::handleMflTelephone(bool pressed) {
    if (!owned_) {
        if (pressed) {
            logKey("wheel TEL", kDropNoScreen);
        }
        return;
    }
    if (pressed && !mfl_tel_down_) {
        mfl_tel_down_ = true;
        if (!config_.phone_to_idrive) {
            if (listener_ != NULL) {
                listener_->onTelephoneKey();
            }
            // Hook Switch answers, but puts an answered call on hold (F20, 2026-12-22).
            const bool hang_up = call_answered_;
            const hid::ReportSequence seq = hid::telephonyPressReports(
                hang_up ? hid::TELEPHONY_DROP : hid::TELEPHONY_HOOK_SWITCH);
            const bool sent = server_.sendHidReports(hid::kUidTelephony, seq);
            if (sent) {
                telephony_reports_sent_ += seq.size();
            }
            logKey(hang_up ? "wheel TEL (hang up)" : "wheel TEL", sentOrNot(sent));
        } else {
            logKey("wheel TEL", kDropCall);
        }
    } else if (!pressed) {
        mfl_tel_down_ = false;
    }
}

const uint32_t EvoInputBridge::kPttLongPressMs;
const uint32_t EvoInputBridge::kNudgeMs;
const uint32_t EvoInputBridge::kNudgeFirstRepeatMs;
const uint32_t EvoInputBridge::kNudgeRepeatMs;
const uint32_t EvoInputBridge::kNudgeMaxHoldMs;
const uint32_t EvoInputBridge::kTurnLogMs;

uint64_t EvoInputBridge::monoMs() {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0U;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000U + static_cast<uint64_t>(ts.tv_nsec) / 1000000U;
}

void EvoInputBridge::handleMflPtt(bool pressed) {
    if (!owned_) {
        if (pressed) {
            logKey("wheel VOICE", kDropNoScreen);
        }
        return;
    }
    if (pressed) {
        if (!mfl_ptt_down_) {
            mfl_ptt_down_ = true;
            mfl_ptt_down_ms_ = now_ms_();
        }
        return;
    }
    if (!mfl_ptt_down_) {
        return;
    }
    mfl_ptt_down_ = false;
    const uint64_t held = now_ms_() - mfl_ptt_down_ms_;
    if (held >= kPttLongPressMs) {
        logKey("wheel VOICE", "dropped: long press, left to iDrive");
        return;
    }
    const bool sent = server_.requestSiri();
    if (sent) {
        ++siri_requests_sent_;
    }
    logKey("wheel VOICE", sentOrNot(sent));
}

const uint32_t EvoInputBridge::kSkipLongPressMs;

void EvoInputBridge::handleMflSkip(int direction, bool panel) {
    const char* back = panel ? "panel SKIP back" : "wheel SKIP back";
    const char* next = panel ? "panel SKIP next" : "wheel SKIP next";
    if (!media_skip_enabled_ || config_.phone_to_idrive) {
        if (direction == 1 || direction == 2) {
            logKey(direction == 1 ? back : next,
                   media_skip_enabled_ ? kDropCall : kDropNoSkip);
        }
        mfl_skip_dir_ = 0;
        return;
    }
    if (direction == 1 || direction == 2) {
        if (mfl_skip_dir_ == 0) {
            mfl_skip_dir_ = direction;
            mfl_skip_panel_ = panel;
            mfl_skip_down_ms_ = now_ms_();
        }
        return;
    }
    if (direction == 0 && mfl_skip_dir_ != 0 && mfl_skip_panel_ == panel) {
        const int dir = mfl_skip_dir_;
        mfl_skip_dir_ = 0;
        const uint64_t held = now_ms_() - mfl_skip_down_ms_;
        if (held < kSkipLongPressMs) {
            const hid::MediaIndex key = (dir == 1) ? hid::MEDIA_PREVIOUS : hid::MEDIA_NEXT;
            const hid::ReportSequence seq = hid::mediaPressReports(key);
            const bool sent = server_.sendHidReports(hid::kUidMedia, seq);
            if (sent) {
                media_reports_sent_ += seq.size();
            }
            logKey(dir == 1 ? back : next, sentOrNot(sent));
        } else {
            logKey(dir == 1 ? back : next, "dropped: long press");
        }
    }
}

void EvoInputBridge::handleMflRotaryTurn(int direction) {
    if (direction != 1 && direction != 2) {
        return;
    }
    const int delta = (direction == 1) ? -1 : 1;
    if (!media_skip_enabled_ || config_.phone_to_idrive) {
        logTurn(kTurnWheel, delta, media_skip_enabled_ ? kDropCall : kDropNoSkip);
        return;
    }
    const hid::ReportSequence seq = hid::mediaPressReports(
        (direction == 1) ? hid::MEDIA_PREVIOUS : hid::MEDIA_NEXT);
    const bool sent = server_.sendHidReports(hid::kUidMedia, seq);
    if (sent) {
        media_reports_sent_ += seq.size();
    }
    logTurn(kTurnWheel, delta, sentOrNot(sent));
}

void EvoInputBridge::handleMflRotaryPress(bool pressed) {
    if (!media_skip_enabled_ || config_.phone_to_idrive) {
        if (pressed) {
            logKey("wheel roller PRESS", media_skip_enabled_ ? kDropCall : kDropNoSkip);
        }
        mfl_rotary_press_down_ = false;
        return;
    }
    if (pressed) {
        if (!mfl_rotary_press_down_) {
            mfl_rotary_press_down_ = true;
            mfl_rotary_press_down_ms_ = now_ms_();
        }
        return;
    }
    if (!mfl_rotary_press_down_) {
        return;
    }
    mfl_rotary_press_down_ = false;
    const uint64_t held = now_ms_() - mfl_rotary_press_down_ms_;
    if (held < kSkipLongPressMs) {
        const hid::ReportSequence seq = hid::mediaPressReports(hid::MEDIA_PLAY_PAUSE);
        const bool sent = server_.sendHidReports(hid::kUidMedia, seq);
        if (sent) {
            media_reports_sent_ += seq.size();
        }
        logKey("wheel roller PRESS", sentOrNot(sent));
    } else {
        logKey("wheel roller PRESS", "dropped: long press");
    }
}

void EvoInputBridge::handleHardKey(CcsKey key, bool pressed, const char* name) {
    if (listener_ != NULL) {
        listener_->onUiKey(key, pressed, name);
    }
}

void EvoInputBridge::touchThunk(const TouchEventOut& ev, void* user) {
    static_cast<EvoInputBridge*>(user)->submitTouch(ev);
}

void EvoInputBridge::zbe3Thunk(const hid::Zbe3Event& hw, void* user) {
    static_cast<EvoInputBridge*>(user)->submitZbe3(hw);
}

void EvoInputBridge::mflTelThunk(bool pressed, void* user) {
    static_cast<EvoInputBridge*>(user)->submitMflTelephone(pressed);
}

void EvoInputBridge::mflPttThunk(bool pressed, void* user) {
    static_cast<EvoInputBridge*>(user)->submitMflPtt(pressed);
}

void EvoInputBridge::mflSkipThunk(int direction, bool panel, void* user) {
    static_cast<EvoInputBridge*>(user)->submitMflSkip(direction, panel);
}

void EvoInputBridge::mflRotaryTurnThunk(int direction, void* user) {
    static_cast<EvoInputBridge*>(user)->submitMflRotaryTurn(direction);
}

void EvoInputBridge::mflRotaryPressThunk(bool pressed, void* user) {
    static_cast<EvoInputBridge*>(user)->submitMflRotaryPress(pressed);
}

void EvoInputBridge::hardKeyThunk(CcsKey key, bool pressed, const char* name, void* user) {
    static_cast<EvoInputBridge*>(user)->submitHardKey(key, pressed, name);
}

void EvoInputBridge::volStepThunk(unsigned steps, uint8_t dir, void* user) {
    static_cast<EvoInputBridge*>(user)->submitVolumeStep(steps, dir);
}

void EvoInputBridge::volLevelThunk(const VolumeLevel& level, void* user) {
    static_cast<EvoInputBridge*>(user)->submitVolumeLevel(level);
}

void EvoInputBridge::audioBtnThunk(void* user) {
    static_cast<EvoInputBridge*>(user)->submitAudioButton();
}

void EvoInputBridge::droppedThunk(const char* name, int delta, const char* why, void* user) {
    static_cast<EvoInputBridge*>(user)->submitDropped(name, delta, why);
}

}  // namespace platform
}  // namespace carplay
