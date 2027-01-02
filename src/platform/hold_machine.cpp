#include "carplay/platform/hold_machine.hpp"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace carplay {
namespace platform {

HoldMachine::HoldMachine(HoldIo& io)
    : io_(io),
      media_deadline_ms_(0),
      popup_since_(0),
      popup_lapsed_(false),
      menu_focused_(false),
      cp_visible_(false),
      cp_focused_(false),
      holding_(false),
      hide_sent_(false),
      cp_seen_(false),
      hold_gave_up_(false),
      prev_overlay_(false),
      hold_time_(0),
      hold_shown_at_(0),
      hold_tries_(0),
      menu_route_tries_(0),
      popup_tried_(false),
      unfocused_polls_(0),
      empty_polls_(0),
      left_seen_(0),
      menu_hold_ms_(-1000),
      menu_left_ms_(-1),
      menu_return_for_(0),
      waiting_(false),
      unheld_(false),
      popup_open_(false),
      under_popup_(false),
      wait_since_(0),
      asked_at_(0),
      asks_(0),
      in_call_(false),
      call_end_(0),
      call_step_(kCallIdle),
      call_step_at_(0),
      call_tries_(0),
      call_held_since_(-1),
      ring_tries_(0),
      ring_attempt_(false),
      popup_holds_(false),
      ring_refused_(false),
      phone_warning_(false),
      now_(0),
      gear_(kGearUnknown),
      reverse_held_(0),
      gear_pending_(false),
      gear_pending_since_(0),
      pdc_(kPdcUnknown),
      park_polls_(0),
      park_dismissed_(false),
      view_(kViewNone),
      closing_polls_(0),
      page_back_(false),
      page_back_polls_(0),
      away_polls_(0),
      drive_mode_at_(0),
      screen_(kScreenUnknown),
      radio_backs_(0),
      radio_since_(0),
      service_reachable_(false) {
    memset(prev_state_, 0, sizeof(prev_state_));
    strcpy(prev_state_, "idle");
}

void HoldMachine::say(const char* fmt, ...) {
    char line[384];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    io_.log(line);
}

void HoldMachine::callChanged(bool in_call, long now) {
    if (in_call_ && !in_call) {
        call_end_ = now;
        call_tries_ = 0;
        ring_tries_ = 0;
        ring_refused_ = false;
    }
    in_call_ = in_call;
    now_ = now;
    callScreenTakesOver();
}

void HoldMachine::gearChanged(int gear) {
    gear_ = gear;
    if (gear == kReverseGear) {
        gear_pending_ = false;
    }
}

bool HoldMachine::gearChanged(int gear, long now) {
    const bool was_reverse = (gear_ == kReverseGear);
    gear_ = gear;
    if (gear == kReverseGear) {
        if (!was_reverse) {
            // The sensors, or the wait for the camera that is still on, can have ended the hold.
            if (holding_ || gear_pending_ || park_polls_ != 0) {
                reverse_held_ = kHeldPolls;
            }
            if (pdc_ == kParkAssistOn) {
                park_polls_ = 1;
            }
            if (view_ == kViewClosing) {
                view_ = kViewNone;
            }
            // CarPlay had the page before, or was just getting it back: if the page keeps the focus
            // through reverse, no message will say so again.
            page_back_ = (park_dismissed_ || page_back_) && cp_focused_;
            page_back_polls_ = 0;
        }
        gear_pending_ = false;
        sensorsTakeBack("reverse engaged");
        return true;
    }
    if (gear_pending_) {
        return false;  // R -> N -> D: still the same wait for the camera
    }
    if (was_reverse && (reverse_held_ != 0 || holding_) && !cp_focused_ && !menu_focused_) {
        gear_pending_ = true;
        gear_pending_since_ = now;
        say("hold: left reverse (gear %d): keeping picture aside until camera lets go", gear);
        return false;
    }
    gear_pending_ = false;
    if (was_reverse) {
        letPictureBack();
    }
    return true;
}

void HoldMachine::pdcChanged(int status) {
    if (status == pdc_) {
        return;
    }
    const bool owned = parkAssistOwns();
    pdc_ = status;
    if (status == kParkAssistOn) {
        park_polls_ = 1;
    } else if (gear_ != kReverseGear && park_polls_ != 0) {
        reverse_held_ = kHeldPolls;  // the picture comes back, but R can come first
    }
    park_dismissed_ = false;
    if (view_ == kViewClosing) {
        view_ = kViewNone;
    }
    page_back_ = false;
    if (parkAssistOwns() != owned) {
        if (owned) {
            letPictureBack();
            flushGear("park assist ended");
        }
        io_.send(owned ? "pdc 0" : "pdc 1");
        say("park assist %s: CarPlay picture %s",
            owned ? "ended" : "on",
            owned ? "back" : "aside");
    }
}

void HoldMachine::flushGear(const char* why) {
    if (!gear_pending_) {
        return;
    }
    gear_pending_ = false;
    reverse_held_ = kHeldPolls;  // the picture comes back, but R can come first
    letPictureBack();
    char msg[32];
    snprintf(msg, sizeof(msg), "gear %d", gear_);
    io_.send(msg);
    say("hold: reverse wait ended (%s): forwarded gear %d%s", why, gear_,
        parkAssistOwns() ? ", the parking sensors are still on" : "");
}

void HoldMachine::leaveParkAssist(const char* why) {
    if (!parkAssistOwns()) {
        return;
    }
    park_dismissed_ = true;
    away_polls_ = 0;
    if (view_ == kViewOpen) {
        view_ = kViewChosenOver;
    }
    letPictureBack();
    io_.send("pdc 0");
    say("park assist: %s: CarPlay kept until park assist changes", why);
}

/// The driver's choice of CarPlay over the sensors ends with the next sign that their view is needed,
/// not only when they go off and on again (#79).
void HoldMachine::sensorsTakeBack(const char* why) {
    if (!park_dismissed_ || pdc_ != kParkAssistOn) {
        return;
    }
    park_dismissed_ = false;
    io_.send("pdc 1");
    say("park assist: %s: CarPlay picture aside again", why);
}

/// iDrive's screen and focus messages come in either order.
void HoldMachine::noteSensorView() {
    if (view_ == kViewOpen && !cp_focused_ && !menu_focused_) {
        sensorsTakeBack("iDrive opened its sensor view again");
    }
}

/// iDrive gave our page the focus back although the sensors are on. Only its own word that the view
/// closes counts at once; without it the page has to keep the focus for a while (poll()).
void HoldMachine::leaveParkAssistWhenBack() {
    if (cp_focused_ && page_back_ && gear_ != kReverseGear &&
        (view_ == kViewClosing || page_back_polls_ >= kParkSettlePolls)) {
        leaveParkAssist("its view closed, iDrive back on the CarPlay page");
    }
}

void HoldMachine::driveModeChanged(long now) {
    drive_mode_at_ = now;
}

void HoldMachine::screenChanged(int screen) {
    if (screen != kMediaPopupScreen) {
        media_deadline_ms_ = 0;
    }
    if (screen == kIncomingCallScreen && screen_ != screen && call_step_ == kCallIdle) {
        ring_tries_ = 0;  // another call
        ring_refused_ = false;
    }
    if (screen == kActiveCallsScreen && screen_ != screen) {
        popup_holds_ = false;  // a press would reach the call
    }
    screen_ = screen;
    if (screen != kPhoneWarningScreen && screen < kOurScreensFrom) {
        phone_warning_ = false;  // the driver went on in iDrive
    }
    if (screen == kSensorViewScreen) {
        view_ = kViewOpen;
        page_back_polls_ = 0;  // one of our pages has the focus? Then see whether it keeps it
        noteSensorView();
    } else if (screen == kSensorViewClosingScreen) {
        // Right after the sensors or reverse came on it is late and about the view before. With the
        // focus on our menu the view closed to that.
        view_ = park_polls_ > kParkSettlePolls && !menu_focused_ ? kViewClosing : kViewNone;
        closing_polls_ = 0;
        leaveParkAssistWhenBack();
    } else if (screen >= 0 && screen < kOurScreensFrom) {
        view_ = kViewNone;
    }
    callScreenTakesOver();
}

void HoldMachine::fireHold(const char* why, long now) {
    if (hold_tries_ >= kMaxHoldTries) {
        say("hold: not entering state %u (%s): already tried %d times",
            rhmi::kCarPlayState, why, hold_tries_);
        return;
    }
    ++hold_tries_;
    cp_seen_ = false;
    hold_time_ = now;
    io_.triggerEvent(rhmi::kEvHoldCarPlay);
    say("hold: event %u -> state %u (%s, try %d)",
        rhmi::kEvHoldCarPlay, rhmi::kCarPlayState, why, hold_tries_);
}

void HoldMachine::holdViaMenu(const char* why, long now) {
    ++menu_route_tries_;
    cp_seen_ = false;
    hold_time_ = now;
    io_.triggerEvent(rhmi::kEvOpenMenu);
    say("hold: event %u -> our menu, then state %u (%s, try %d)",
        rhmi::kEvOpenMenu, rhmi::kCarPlayState, why, menu_route_tries_);
}

void HoldMachine::closeOwnPopup() {
    if (popup_open_) {
        popup_open_ = false;
        io_.ownPopup(false);
    }
}

void HoldMachine::dropOwnPopup() {
    if (!popup_open_) {
        return;
    }
    closeOwnPopup();
    popup_tried_ = false;
    if (waiting_) {
        asks_ = 0;
    }
    say("hold: our own popup closed: %s on top",
        in_call_ ? "iDrive's call screen" : "the camera");
}

void HoldMachine::showAndHold(const char* why, long now) {
    flushGear("driver chose CarPlay");
    leaveParkAssist("CarPlay chosen over it");
    waiting_ = false;
    unheld_ = false;
    closeOwnPopup();
    letPictureBack();
    io_.send("show");
    prev_overlay_ = false;
    holding_ = true;
    hide_sent_ = false;
    hold_tries_ = 0;
    hold_shown_at_ = now;
    if (gear_ == kReverseGear) {
        reverse_held_ = kHeldPolls;  // chosen in reverse: the camera still gets its time to leave
    }
    fireHold(why, now);
}

void HoldMachine::requestShow() {
    waiting_ = false;
    unheld_ = false;
    closeOwnPopup();
    letPictureBack();
    io_.send("show");
    prev_overlay_ = false;
    hide_sent_ = false;
    reverse_held_ = kHeldPolls;  // held once a poll sees the picture, but R can come first
}

bool HoldMachine::appKeyRecent() {
    long age = 0;
    return io_.appKeyAge(&age) && age <= kAppKeyS;
}

bool HoldMachine::winBackRadioPage(long now) {
    if (screen_ != kRadioStationScreen && screen_ != kDabStationScreen &&
        screen_ != kBluetoothAudioScreen && screen_ != kMediaMenuScreen) {
        return false;
    }
    long age = 0;
    if (io_.hardKeyAge(&age) && age <= kHardKeyS) {
        if (!left_seen_) {
            say("hold: iDrive's audio page %ld s after a key left to iDrive: driver's choice", age);
        }
        return false;
    }
    if (radio_since_ == 0 || now - radio_since_ >= kRadioWindowS) {
        radio_since_ = now;
        radio_backs_ = 0;
    }
    if (radio_backs_ >= kRadioBacksMax) {
        if (!left_seen_) {
            say("hold: iDrive's audio page again, %d times in %d s: CarPlay steps aside this time",
                radio_backs_, kRadioWindowS);
        }
        return false;
    }
    ++radio_backs_;
    left_seen_ = 0;
    hold_tries_ = 0;
    menu_route_tries_ = 0;
    popup_tried_ = false;
    say("hold: iDrive raised its audio page (screen %d) without a key: back to state %u, %d of %d in %d s",
        screen_, rhmi::kCarPlayState, radio_backs_, kRadioBacksMax, kRadioWindowS);
    fireHold("iDrive raised its audio page", now);
    return true;
}

bool HoldMachine::keepForAppKey(const char* why, long now) {
    if (!appKeyRecent() || screen_ == kIncomingCallScreen || cameraWins()) {
        return false;
    }
    const ServiceState d = io_.readService();
    if (!d.onScreen()) {
        return false;
    }
    // Consume appkey so a subsequent unmonitored dashboard key (e.g. RADIO/CD) is not
    // falsely kept. Clear left_seen_/route counters and let fireHold() set cp_seen_=false
    // so poll() escalates through holdViaMenu if iDrive refuses direct event 52 from a
    // BMW root screen; a follow-up TILT_LEFT/BACK writes a fresh appkey synchronously.
    io_.removeAppKey();
    left_seen_ = 0;
    hold_tries_ = 0;
    menu_route_tries_ = 0;
    popup_tried_ = false;
    hold_gave_up_ = false;
    fireHold(why, now);
    return true;
}

void HoldMachine::carPlayFocus(bool focused) {
    if (focused && !cp_focused_) {
        page_back_ = true;
        page_back_polls_ = 0;
    } else if (!focused) {
        page_back_ = false;
        if (view_ == kViewClosing) {
            view_ = kViewNone;
        }
    }
    cp_focused_ = focused;
    call_held_since_ = -1;
    if (focused) {
        media_deadline_ms_ = 0;
        closeOwnPopup();
        call_step_ = kCallIdle;
        screen_ = kScreenUnknown;
        menu_focused_ = false;
        cp_visible_ = true;
        cp_seen_ = true;
        hold_tries_ = 0;
        menu_route_tries_ = 0;
        popup_tried_ = false;
        hold_gave_up_ = false;
        under_popup_ = false;
        if (phone_warning_) {
            phone_warning_ = false;
            call_tries_ = 0;
        }
        left_seen_ = 0;
        menu_hold_ms_ = 0;
        flushGear("blank state regained focus");
        // Out of reverse while park assist stays on: iDrive gave focus back to our blank
        // state when its camera/PDC view closed (BACK or by itself), so CarPlay returns.
        leaveParkAssistWhenBack();
    } else {
        noteSensorView();
    }
    say("hold: state %u focus -> %d", rhmi::kCarPlayState, static_cast<int>(focused));
    if (focused && in_call_ && popup_.active()) {
        updatePopupPeek(false, prev_overlay_, now_);
    }
    callScreenTakesOver();
}

void HoldMachine::carPlayVisible(bool visible, long now) {
    cp_visible_ = visible;
    if (!visible) {
        media_deadline_ms_ = 0;
    }
    if (visible) {
        if (popup_open_) {
            closeOwnPopup();
            under_popup_ = true;
        }
        screen_ = kScreenUnknown;
        cp_seen_ = true;
        hold_tries_ = 0;
        menu_route_tries_ = 0;
        popup_tried_ = false;
    }
    say("hold: state %u visible -> %d", rhmi::kCarPlayState, static_cast<int>(visible));
    if (!visible && keepForAppKey("a key kept CarPlay on screen", now)) {
        return;
    }
    if (visible && !holding_ && !in_call_ && !cameraWins()) {
        const ServiceState d = io_.readService();
        if (d.pid > 0 && !d.onScreen() && d.is("connected")) {
            say("hold: iDrive went back to the CarPlay screen: asking the service to come to the front");
            requestShow();
        }
    }
}

void HoldMachine::menuFocus(unsigned state, bool focused, long now, long now_ms) {
    menu_left_ms_ = (menu_focused_ && !focused) ? now_ms : -1;
    menu_focused_ = focused;
    if (focused) {
        if (view_ == kViewClosing) {
            view_ = kViewNone;
        }
        cp_focused_ = false;
        closeOwnPopup();
        flushGear("our menu has the focus");
    } else {
        noteSensorView();
    }
    say("menu state %u focus -> %d", state, static_cast<int>(focused));
    if (focused && unheld_ && !waiting_) {
        say("hold: iDrive opened our menu after %d request(s): taking the hold", asks_);
    }
    if (focused && waiting_ && !in_call_ && !cameraWins()) {
        say("hold: our menu is open after %ld s and %d request(s): CarPlay comes up",
            now - wait_since_, asks_);
        showAndHold("our menu opened for CarPlay", now);
        return;
    }
    if (focused && holding_ && !in_call_) {
        const ServiceState d = io_.readService();
        if (d.onScreen() && now_ms - menu_hold_ms_ >= kMenuRefireMs) {
            menu_hold_ms_ = now_ms;
            fireHold("BACK/tilt popped to our menu (immediate)", now);
        }
    }
}

HoldMachine::MenuReturn HoldMachine::returnToMenu(long source_ms, long now_ms) {
    if (menu_left_ms_ < 0) {
        return kMenuStays;
    }
    // A call, the camera, CarPlay itself or another page the driver opened keeps the screen.
    if (menu_focused_ || cp_focused_ || cp_visible_ || holding_ || waiting_ || prev_overlay_ ||
        in_call_ || cameraWins() || (screen_ != kMediaMenuScreen && screen_ < kOurScreensFrom)) {
        menu_left_ms_ = -1;
        return kMenuStays;
    }
    const long after = menu_left_ms_ - source_ms;
    const bool jumped = source_ms > 0 && source_ms != menu_return_for_ &&
                        after >= -kSourceJumpEarlyMs && after <= kSourceJumpMs;
    if (!jumped || screen_ != kMediaMenuScreen) {
        if (now_ms - menu_left_ms_ < kMenuReturnMs) {
            return kMenuAskAgain;
        }
        if (screen_ == kMediaMenuScreen) {
            say("menu: left for iDrive's Media/Radio at %ld ms, music last connected at %ld ms: "
                "driver's choice", menu_left_ms_, source_ms);
        }
        menu_left_ms_ = -1;
        return kMenuStays;
    }
    menu_return_for_ = source_ms;
    menu_left_ms_ = -1;
    io_.triggerEvent(rhmi::kEvOpenMenu);
    say("menu: iDrive opened Media/Radio %ld ms after the car connected CarPlay's music: "
        "event %u -> our menu", after, rhmi::kEvOpenMenu);
    return kMenuReturned;
}

void HoldMachine::tellService(const ServiceState& service) {
    const bool reachable = service.pid > 0;
    if (reachable && !service_reachable_) {
        io_.send("await");
    }
    if ((reachable && !service_reachable_) ||
        (service.is("connected") && strcmp(prev_state_, "connected") != 0)) {
        io_.send(in_call_ ? "call 1" : "call 0");
        if (gear_ != kGearUnknown) {
            char msg[32];
            snprintf(msg, sizeof(msg), "gear %d", gear_pending_ ? kReverseGear : gear_);
            io_.send(msg);
        }
        if (pdc_ != kPdcUnknown) {
            io_.send(parkAssistOwns() ? "pdc 1" : "pdc 0");
        }
    }
    service_reachable_ = reachable;
    // Bounded copy by hand: GCC 16 rejects the strncpy + explicit NUL idiom
    // under -Werror=stringop-truncation.
    size_t n = 0;
    while (n < sizeof(prev_state_) - 1 && service.state[n] != '\0') {
        prev_state_[n] = service.state[n];
        ++n;
    }
    prev_state_[n] = '\0';
}

void HoldMachine::updatePopupPeek(bool covered, bool overlay, long now) {
    const PopupPeek::Action a = popup_.step(covered, now, in_call_ ? 0 : drive_mode_at_);
    if (a == PopupPeek::kStart) {
        popup_since_ = now;
        popup_lapsed_ = false;
        io_.send("popup 1");
        say("popup: iDrive took the focus over state %u (gear %d): CarPlay picture removed",
            rhmi::kCarPlayState, gear_);
    } else if (a == PopupPeek::kEnd) {
        popup_lapsed_ = false;
        if (overlay) {
            letPictureBack();
        }
        io_.send("popup 0");
        say("popup: focus given back: CarPlay picture back");
    } else if (popup_.active() && in_call_) {
        // The service shows CarPlay again after 120 s, but a call can take longer.
        if (popup_lapsed_ || now - popup_since_ >= kPopupAsideS - 15) {
            popup_since_ = now;
            popup_lapsed_ = false;
            io_.send("popup 1");
        }
    } else if (popup_.active() && !popup_lapsed_ && now - popup_since_ >= kPopupAsideS) {
        popup_lapsed_ = true;
        letPictureBack();
        say("popup: still open after %ld s: CarPlay picture returning soon",
            now - popup_since_);
    }
}

/// CarPlay is on screen, but the controller drives an iDrive screen: the picture has to go.
bool HoldMachine::steppingAside(bool overlay) const {
    if (!overlay || !holding_ || cp_focused_ || menu_focused_ || cameraWins()) {
        return false;
    }
    return callUp() || (cp_visible_ && !under_popup_ && !popup_open_);
}

/// While it rings CarPlay shows the iPhone's own answer / decline, so the picture stays while iDrive
/// is asked for the controller. Only when iDrive refuses does its popup have to be seen.
bool HoldMachine::ringStaysInCarPlay() const {
    if (phone_warning_) {
        return !popup_.active();
    }
    return screen_ != kActiveCallsScreen && !ring_refused_ && !popup_.active() &&
           (screen_ == kIncomingCallScreen || (ring_attempt_ && call_step_ != kCallIdle));
}

/// The same for the call screen: with the picture gone the driver saw black for up to 2 s (#66). It stays
/// while our popup has the controller, and for the second in which iDrive hands it back.
bool HoldMachine::callStaysInCarPlay() const {
    return popup_holds_ && !popup_.active() &&
           (call_step_ == kCallOwnPopup ||
            (call_step_ == kCallAskedUnder && now_ <= call_step_at_));
}

/// The wheel's telephone key was for CarPlay's call, but iDrive answered it with its own warning. Taken
/// from iDrive the same way as a call screen, once per press; if iDrive refuses, the warning stays.
void HoldMachine::notePhoneWarning() {
    if (cameraWins() || !prev_overlay_ || !holding_ || in_call_) {
        phone_warning_ = false;
        return;
    }
    long age = 0;
    if (phone_warning_ || screen_ != kPhoneWarningScreen || cp_focused_ || !cp_visible_ ||
        call_step_ != kCallIdle || !io_.telKeyAge(&age) || age > kAppKeyS) {
        return;
    }
    io_.removeTelKey();
    phone_warning_ = true;
    call_tries_ = 0;
    say("call: iDrive's phone warning (screen %d) after the wheel's telephone key: CarPlay stays",
        screen_);
}

/// Does not wait for the next poll: until our blank state has the controller again (or the picture
/// is gone), a press meant for CarPlay also reaches iDrive's call screen.
void HoldMachine::callScreenTakesOver() {
    notePhoneWarning();
    if ((screen_ == kIncomingCallScreen || screen_ == kActiveCallsScreen || phone_warning_) &&
        steppingAside(prev_overlay_)) {
        const bool ring_stays = ringStaysInCarPlay();
        if (screen_ == kActiveCallsScreen && ring_attempt_ && !popup_open_) {
            call_step_ = kCallIdle;  // the call was answered: do not sit out the ringing attempt
        }
        if (call_step_ == kCallIdle) {
            stepCall(true, now_);
            // now_ is as old as the latest poll: our popup still gets its full second.
            call_step_at_ = -1;
        }
        if (!ring_stays && !callStaysInCarPlay()) {
            updatePopupPeek(true, true, now_);
        }
    }
}

/// A call screen has the focus: our own popup (which iDrive allows over its screens) takes the
/// controller from it at once, then iDrive is asked for our blank state under it. Asking directly
/// first was refused every time in the logs, and a press reached the call screen meanwhile (#24).
void HoldMachine::stepCall(bool covered, long now) {
    if (!callUp() || !covered) {
        if (call_step_ == kCallOwnPopup) {
            closeOwnPopup();
        }
        call_step_ = kCallIdle;
        return;
    }
    if (call_step_ != kCallIdle && call_step_at_ < 0) {
        call_step_at_ = now;
    }
    const long waited = now - call_step_at_;
    const bool ringing = screen_ == kIncomingCallScreen;
    int& tries = ringing ? ring_tries_ : call_tries_;
    switch (call_step_) {
        case kCallIdle: {
            // Any other iDrive popup over our blank state is the car's business; a leftover
            // own-popup screen or an unchanged CDS screen during an active call is not (#24).
            const bool other_popup =
                !ringing && !phone_warning_ && cp_visible_ && screen_ != kActiveCallsScreen &&
                ((ring_refused_ && ring_attempt_) ||
                 (screen_ != kScreenUnknown && screen_ < kOurScreensFrom));
            if (tries >= kCallReclaims || (ringing && ring_refused_) || other_popup) {
                ring_refused_ = ring_refused_ || ringing;
                return;
            }
            ++tries;
            ring_attempt_ = ringing;
            popup_open_ = true;
            popup_holds_ = true;
            io_.ownPopup(true);
            say("call: iDrive screen %d has the controller: our own popup opened (event %u) to ask "
                "under it (try %d of %d)",
                screen_, rhmi::kEvOwnPopup, tries, kCallReclaims);
            call_step_ = kCallOwnPopup;
            break;
        }
        case kCallOwnPopup:
            if (waited < 1) {
                return;
            }
            if (screen_ == kActiveCallsScreen) {
                popup_holds_ = false;  // our popup never came up
            }
            io_.triggerEvent(rhmi::kEvHoldCarPlay);
            closeOwnPopup();
            say("call: event %u -> state %u asked under our popup (screen %d), popup closed",
                rhmi::kEvHoldCarPlay, rhmi::kCarPlayState, screen_);
            call_step_ = kCallAskedUnder;
            break;
        case kCallAskedUnder:
            if (waited < 2) {
                return;
            }
            if (phone_warning_) {
                phone_warning_ = false;
                call_tries_ = 0;
                say("call: iDrive keeps its phone warning: shown instead of CarPlay");
            } else if (ring_attempt_) {
                ring_refused_ = true;  // do not disturb the answer / decline popup any more
                say("call: iDrive keeps its call popup: shown instead of CarPlay");
            } else if (call_tries_ >= kCallReclaims) {
                say("call: iDrive keeps its call screen: CarPlay picture aside until the call ends");
            }
            call_step_ = kCallIdle;
            break;
    }
    call_step_at_ = now;
}

void HoldMachine::letPictureBack() {
    if (!pictureKeptAside()) {
        io_.pictureBack();
    }
}

void HoldMachine::beginWait(long now) {
    waiting_ = true;
    wait_since_ = now;
    asked_at_ = 0;
    asks_ = 0;
}

void HoldMachine::bringIdrive(const ServiceState& service, long now) {
    if (service.onScreen() || service.pid <= 0 || !service.is("connected") || !service.asks()) {
        waiting_ = false;
        closeOwnPopup();
        return;
    }
    if (in_call_ || cameraWins()) {
        return;
    }
    if (menu_focused_ || cp_focused_) {
        say("hold: one of our pages has the focus: CarPlay comes up");
        showAndHold("CarPlay was waiting aside", now);
        return;
    }
    if (asked_at_ != 0 && now - asked_at_ < 1) {
        return;
    }
    if (asks_ == 1) {
        asked_at_ = now;
        ++asks_;
        popup_open_ = true;
        io_.ownPopup(true);
        say("hold: iDrive refused our menu: our own popup opened (event %u) to ask under it",
            rhmi::kEvOwnPopup);
        return;
    }
    if (asks_ >= 2) {
        io_.triggerEvent(rhmi::kEvHoldCarPlay);
        closeOwnPopup();
        under_popup_ = true;
        asked_at_ = now;
        waiting_ = false;
        unheld_ = true;
        holding_ = true;
        hide_sent_ = false;
        hold_gave_up_ = false;
        prev_overlay_ = false;
        letPictureBack();
        io_.send("show");
        say("hold: event %u -> state %u asked under our popup, popup closed: CarPlay comes up after %ld s",
            rhmi::kEvHoldCarPlay, rhmi::kCarPlayState, now - wait_since_);
        return;
    }
    asked_at_ = now;
    ++asks_;
    io_.triggerEvent(rhmi::kEvOpenMenu);
    if (asks_ == 1) {
        say("hold: CarPlay waits aside: event %u -> our menu", rhmi::kEvOpenMenu);
    }
}

void HoldMachine::askWithoutHold(long now) {
    if (in_call_ || cameraWins() || (asked_at_ != 0 && now - asked_at_ < 1)) {
        return;
    }
    asked_at_ = now;
    ++asks_;
    if (menu_focused_) {
        hold_tries_ = 0;
        fireHold("our menu opened under CarPlay", now);
        return;
    }
    io_.triggerEvent(rhmi::kEvOpenMenu);
}

bool HoldMachine::mediaPopupCovers(const ServiceState& service) const {
    return screen_ == kMediaPopupScreen && !callUp() && !popup_.active() &&
           service.is("connected") && steppingAside(service.onScreen());
}

void HoldMachine::retryMediaFocus(const ServiceState& service, int64_t now_ms) {
    if (!mediaRetryPending()) {
        return;
    }
    if (!mediaPopupCovers(service)) {
        media_deadline_ms_ = 0;
        return;
    }
    if (now_ms >= media_deadline_ms_) {
        media_deadline_ms_ = 0;
        say("hold: MEDIA popup kept the controller: showing it");
        updatePopupPeek(true, true, static_cast<long>(now_ms / 1000));
        return;
    }
    io_.triggerEvent(rhmi::kEvHoldCarPlay);
    say("hold: event %u -> state %u (MEDIA popup, again)", rhmi::kEvHoldCarPlay,
        rhmi::kCarPlayState);
}

void HoldMachine::poll(const ServiceState& service, long now, int64_t now_ms) {
    now_ = now;
    if (now_ms < 0) {
        now_ms = static_cast<int64_t>(now) * 1000;
    }
    if (gear_ != kReverseGear && !gear_pending_ && reverse_held_ != 0) {
        reverse_held_ = service.onScreen() ? 0 : reverse_held_ - 1;
    }
    if (gear_pending_ && now - gear_pending_since_ >= kCameraWaitS) {
        flushGear("camera focus wait timed out");
    }
    if (pdc_ != kParkAssistOn) {
        park_polls_ = 0;
    } else if (park_polls_ <= kParkSettlePolls) {
        ++park_polls_;
    }
    // Without a picture on screen nothing is covered: the choice is still good when the service comes
    // back, unless the sensor view is open. In reverse the picture is only off for the moment.
    const bool covers = service.onScreen() || view_ == kViewOpen || view_ == kViewChosenOver ||
                        gear_ == kReverseGear || gear_pending_;
    if (cp_focused_ || menu_focused_ || !park_dismissed_ || !covers) {
        away_polls_ = 0;
    } else if (++away_polls_ >= kParkAwayPolls) {
        sensorsTakeBack("iDrive is not on our page");
    }
    if (view_ == kViewClosing && !cp_focused_ && ++closing_polls_ >= kParkSettlePolls) {
        view_ = kViewNone;  // it closed to some other page
    }
    if ((cp_focused_ || menu_focused_) && gear_ != kReverseGear &&
        page_back_polls_ < kParkSettlePolls) {
        if (++page_back_polls_ == kParkSettlePolls) {
            view_ = kViewNone;  // it would have taken the focus: a 692 after that was late
        }
        leaveParkAssistWhenBack();
    }
    if ((in_call_ && call_step_ != kCallOwnPopup) || cameraWins()) {
        dropOwnPopup();
    }
    const bool overlay = service.onScreen();
    const bool rose = overlay && !prev_overlay_;
    const bool fell = !overlay && prev_overlay_;
    prev_overlay_ = overlay;
    const bool blank = blankShown();
    if (blank) {
        // iDrive is back on our blank state: an earlier departure was transient, not a hard key.
        left_seen_ = 0;
    }
    // During a call the picture only stays while our blank state or our popup has the controller:
    // otherwise a press meant for CarPlay would end the call.
    notePhoneWarning();
    // The tries bound a fight over the focus. Once CarPlay has kept the controller for a while,
    // iDrive's call screen returning is a new event: a long or a second call gets tries again.
    if (!in_call_ || !overlay || !cp_focused_) {
        call_held_since_ = -1;
    } else if (call_held_since_ < 0) {
        call_held_since_ = now;
    } else if (call_tries_ != 0 && now - call_held_since_ >= kCallHeldS) {
        call_tries_ = 0;
    }
    const bool covered = !rose && !fell && steppingAside(overlay);
    if (mediaRetryPending()) {
        // Another MEDIA press meanwhile does not start the window again.
        if (covered && mediaPopupCovers(service) && now_ms < media_deadline_ms_) {
            return;
        }
        media_deadline_ms_ = 0;
    } else if (covered && mediaPopupCovers(service) && io_.appKeyIsMedia() &&
               keepForAppKey("MEDIA popup over CarPlay", now)) {
        media_deadline_ms_ = now_ms + kMediaWindowMs;
        unfocused_polls_ = 0;
        return;
    }
    stepCall(covered, now);
    updatePopupPeek(covered && !ringStaysInCarPlay() && !callStaysInCarPlay(), overlay, now);
    if (rose) {
        waiting_ = false;
        if (unheld_) {
            holding_ = true;
            return;
        }
        hold_tries_ = 0;
        menu_route_tries_ = 0;
        popup_tried_ = false;
        hide_sent_ = false;
        hold_gave_up_ = false;
        holding_ = true;
        if (menu_focused_) {
            fireHold("CarPlay came on screen over our menu", now);
        } else if (!cp_visible_ && in_call_) {
            fireHold("CarPlay came on screen during a call", now);
        } else if (!cp_visible_) {
            holdViaMenu("CarPlay came on screen over an iDrive screen", now);
        }
        return;
    }
    if (fell) {
        closeOwnPopup();
        if (blank && !cp_focused_ && !cameraWins()) {
            io_.triggerEvent(rhmi::kEvOpenMenu);
            say("hold: OPTION: event %u -> CarPlay menu", rhmi::kEvOpenMenu);
        } else if (blank && !cameraWins() && !service.is("connected")) {
            // The phone's session dropped, the driver did not leave: wait in our menu.
            io_.triggerEvent(rhmi::kEvOpenMenu);
            say("hold: CarPlay session lost (%s): event %u -> CarPlay menu", service.state,
                rhmi::kEvOpenMenu);
        } else if (blank && !hide_sent_ && !cameraWins()) {
            io_.triggerEvent(rhmi::kEvGoHome);
            say("hold: CarPlay stepped aside: event %u -> iDrive main menu", rhmi::kEvGoHome);
        } else {
            say("hold: CarPlay stepped aside (state %u visible %d, hard key %d, gear %d)",
                rhmi::kCarPlayState, static_cast<int>(cp_visible_),
                static_cast<int>(hide_sent_), gear_);
        }
        holding_ = false;
        unheld_ = false;
        under_popup_ = false;
        return;
    }
    if (unheld_) {
        if (service.pid <= 0 || !service.is("connected")) {
            unheld_ = false;
        } else if (blank || cp_focused_) {
            unheld_ = false;
            say("hold: iDrive is on our blank state after %d request(s): CarPlay is held", asks_);
        } else {
            if (overlay) {
                askWithoutHold(now);
            }
            return;
        }
    }
    if (service.asks() && !waiting_) {
        beginWait(now);
    }
    if (waiting_) {
        bringIdrive(service, now);
        return;
    }
    if (covered && callUp()) {
        return;
    }
    if (blank && call_end_ != 0) {
        const bool unfocused = overlay && holding_ && !cp_focused_ && !cameraWins() && !in_call_ &&
                               screen_ != kIncomingCallScreen && now - call_end_ < kCallEndS;
        if (unfocused && now - call_end_ < 2) {
            return;
        }
        call_end_ = 0;
        if (unfocused) {
            fireHold("call ended, blank state without the focus", now);
            return;
        }
    }
    if (overlay && holding_ && blank && !cp_focused_ && !in_call_) {
        if (under_popup_) {
            return;
        }
        if (popup_.active() || (drive_mode_at_ != 0 && now - drive_mode_at_ < kDriveModeQuietS)) {
            return;
        }
        if (cameraWins()) {
            unfocused_polls_ = 0;
            return;
        }
        if (++unfocused_polls_ >= 2 && now - hold_time_ >= 1) {
            unfocused_polls_ = 0;
            fireHold("state lost focus", now);
        }
        return;
    }
    unfocused_polls_ = 0;
    if (!overlay && holding_ && blank && hold_shown_at_ != 0 && now - hold_shown_at_ >= 3) {
        hold_shown_at_ = 0;
        holding_ = false;
        io_.triggerEvent(rhmi::kEvOpenMenu);
        say("hold: CarPlay did not come up after the blank state: event %u -> menu",
            rhmi::kEvOpenMenu);
        return;
    }
    if (overlay) {
        hold_shown_at_ = 0;
    }
    if (hide_sent_ && blank && cp_focused_ && !overlay && !holding_ && !in_call_ && !cameraWins() &&
        service.is("connected")) {
        // carPlayVisible() asks for this itself, but not while the camera or the sensors have the screen.
        say("hold: iDrive is on the CarPlay screen again: asking the service to come to the front");
        requestShow();
        return;
    }
    // iDrive can bring our blank state back from its history when there is no CarPlay to show.
    const bool empty = !overlay && !holding_ && blank && !in_call_ && !cameraWins() &&
                       (screen_ == kScreenUnknown || screen_ >= kOurScreensFrom);
    if (!empty) {
        empty_polls_ = 0;
    } else if (++empty_polls_ >= 3) {
        empty_polls_ = 0;
        io_.triggerEvent(rhmi::kEvOpenMenu);
        say("hold: blank state without CarPlay: event %u -> menu", rhmi::kEvOpenMenu);
        return;
    }
    if (!overlay || !holding_ || blank) {
        return;
    }
    if (now - hold_time_ < 1) {
        return;
    }
    if (menu_focused_) {
        fireHold("BACK returned to our menu", now);
        return;
    }
    if (in_call_) {
        cp_seen_ = true;
        return;
    }
    if (call_end_ != 0 && now - call_end_ < kCallEndS) {
        call_end_ = 0;
        fireHold("call ended", now);
        return;
    }
    if (cameraWins()) {
        return;
    }
    if (!cp_seen_) {
        if (popup_open_) {
            io_.triggerEvent(rhmi::kEvHoldCarPlay);
            closeOwnPopup();
            under_popup_ = true;
            cp_seen_ = false;
            hold_time_ = now;
            say("hold: event %u -> state %u asked under our popup over an iDrive screen, popup closed",
                rhmi::kEvHoldCarPlay, rhmi::kCarPlayState);
        } else if (menu_route_tries_ == 1 && !popup_tried_) {
            popup_tried_ = true;
            popup_open_ = true;
            hold_time_ = now;
            io_.ownPopup(true);
            say("hold: iDrive refused our menu over its screen: our own popup opened (event %u) to ask under it",
                rhmi::kEvOwnPopup);
        } else if (menu_route_tries_ < kMenuRouteTries) {
            holdViaMenu("state not shown over an iDrive screen", now);
        } else if (hold_tries_ == 0) {
            fireHold("our menu did not open: state directly", now);
        } else if (!hold_gave_up_) {
            hold_gave_up_ = true;
            unheld_ = true;
            asked_at_ = now;
            asks_ = 0;
            say("hold: iDrive did not show state %u, even through our menu: CarPlay stays, without the hold",
                rhmi::kCarPlayState);
        }
        return;
    }
    if (keepForAppKey("a key kept CarPlay on screen (poll)", now)) {
        return;
    }
    if (winBackRadioPage(now)) {
        return;
    }
    if (left_seen_ == 0 || now - left_seen_ > 3) {
        left_seen_ = now;
        return;
    }
    left_seen_ = 0;
    hide_sent_ = true;
    holding_ = false;
    io_.send("hide");
    say("hold: iDrive left state %u (hard key): asked the service to step aside",
        rhmi::kCarPlayState);
}

}  // namespace platform
}  // namespace carplay
