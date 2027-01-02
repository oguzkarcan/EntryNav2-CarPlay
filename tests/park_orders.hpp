#ifndef CARPLAY_TESTS_PARK_ORDERS_HPP
#define CARPLAY_TESTS_PARK_ORDERS_HPP

// CarPlay's picture against the reverse camera and the parking sensors (#79, #19): a model of what
// carplayd shows, and a simulated car. The car knows which page, popup or sensor view is really open;
// the plugin only gets messages about it, up to two seconds late and with the two kinds (focus,
// screen number) overtaking each other. What CarPlay may cover is judged by the car's truth, never by
// the messages. The car does not react to the plugin, so one seed is the same drive for any version of
// HoldMachine and two versions can be compared step by step.

#include <stdint.h>
#include <stdio.h>
#include <algorithm>
#include <deque>
#include <string>
#include <vector>

#include "carplay/platform/hold_machine.hpp"

namespace park_orders {

namespace plat = carplay::platform;

/// carplayd's side: which of the plugin's messages keep the picture off the screen.
struct Picture {
    bool running;
    bool connected;  // the phone's session
    bool await;      // a new session asks first instead of taking the screen
    bool asking;
    bool focus;
    bool pdc;
    bool reverse;
    bool popup;
    long popup_since;

    Picture()
        : running(true), connected(true), await(false), asking(false), focus(true), pdc(false),
          reverse(false), popup(false), popup_since(0) {}

    void stop() {
        *this = Picture();
        running = connected = focus = false;
    }
    void session(bool on) {
        connected = on;
        focus = on && !await;
        asking = on && await;
    }
    plat::ServiceState state() const {
        if (!running) return plat::ServiceState();
        return plat::ServiceState(connected ? "connected" : "connecting", 3003,
                                  onScreen() ? 1 : (connected && asking && !focus ? 2 : 0));
    }

    void apply(std::vector<std::string>& sent, long now) {
        for (size_t i = 0; running && i < sent.size(); ++i) {
            const std::string& m = sent[i];
            if (m == "await") await = true;
            if (m == "pdc 1") pdc = true;
            if (m == "pdc 0") pdc = false;
            if (m.compare(0, 5, "gear ") == 0) reverse = m == "gear 2";
            if (m == "show") focus = true;
            if (m == "hide") focus = false;
            if (m == "show" || m == "hide") asking = false;
            if (m == "popup 1") {
                popup = true;
                popup_since = now;
            }
            if (m == "popup 0") popup = false;
        }
        sent.clear();
        tick(now);
    }
    void tick(long now) {
        if (popup && now - popup_since >= 120) popup = false;
    }
    /// What the state file says: a popup only takes the picture away for a moment.
    bool onScreen() const { return connected && focus && !pdc && !reverse; }
    bool shown() const { return onScreen() && !popup; }
};

class OrderIo : public plat::HoldIo {
public:
    std::vector<std::string> sent;
    plat::ServiceState service;

    OrderIo() : service("connected", 3003, 1) {}
    virtual void triggerEvent(unsigned) {}
    virtual void ownPopup(bool) {}
    virtual void send(const char* message) { sent.push_back(message); }
    virtual void log(const char*) {}
    virtual plat::ServiceState readService() { return service; }
    virtual bool appKeyAge(long*) { return false; }
    virtual void removeAppKey() {}
};

class Player {
public:
    explicit Player(uint32_t seed)
        : hold_(io_), read_early_(false), rnd_(seed | 1U), now_(1000L), gear_(5), sensors_(false),
          top_(kPage), view_(false), number_(0), told_(false), popup_(false), had_page_(true),
          had_menu_(false), page_visible_(true), view_opens_at_(0L), view_closes_at_(0L),
          popup_closes_at_(0L), page_at_(0L), menu_at_(0L), call_ends_at_(0L), session_at_(0L),
          stopped_at_(0L), left_(false), asked_(true), started_(false), right_(false), regained_(false),
          revealed_(false), settled_(false), quick_(false), away_since_(1000L),
          ready_since_(1000L), chosen_(false), clear_choice_(false), chosen_at_(0L), given_(false),
          unsure_until_(0L), late_camera_(false), sensors_off_at_(0L), view_since_(0L), view_gone_at_(0L),
          no_picture_at_(0L), page_since_(1000L), page_last_at_(1000L),
          news_at_(1000L), calm_since_(1000L), harmless_(false) {
        view_number_ = below(4U) == 0U ? 0 : plat::kSensorViewScreen;  // 0: a car that sends no 692
        says_closing_ = view_number_ != 0 && below(3U) != 0U;
        hold_.gearChanged(5, now_);
        hold_.tellService(io_.service);
        hold_.pdcChanged(2);
        hold_.showAndHold("start", now_);
        hold_.carPlayVisible(true, now_);
        hold_.carPlayFocus(true);
        judge("start");
        second();
    }

    void play(int steps) {
        for (int i = 0; i < steps; ++i) {
            step();
        }
    }

    /// The first fault that matters. CarPlay back a little early or late only counts without one.
    const std::string& error() const { return error_; }

    /// One line per event or message. view: iDrive's camera or sensor view is really open; page: ours
    /// is really on top; aside: what keeps CarPlay off, Reverse, Sensors, a Popup, or Hidden on
    /// request; reason: the driver Chose CarPlay over the sensors, or iDrive Gave the page back.
    std::vector<std::string> trace;

private:
    enum Page { kPage, kMenu, kOther };
    static const int kMaxDelay = 2;
    // The last message, then two polls until iDrive's popup rule hides the picture.
    static const int kNoticeS = kMaxDelay + 3;
    // A choice over a view that iDrive does not close: kParkAwayPolls, and the last message.
    static const int kChoiceS = 10 + kMaxDelay + 1;
    // The last message, then until our page counts as given back without a 693, then the picture.
    static const int kReturnS = kMaxDelay + 4 + 2;
    // The last message and a poll, when there is nothing to wait for: iDrive said that the view closes,
    // or only a popup came and went.
    static const int kQuickS = kMaxDelay + 2;
    // Longer than this away from our pages may end a choice: kParkAwayPolls without the last message.
    static const int kAwayS = 10 - kMaxDelay;

    struct Message {
        int kind;
        int value;
        long due;
        Message(int k, int v, long d) : kind(k), value(v), due(d) {}
    };
    enum { kPageFocus, kPageVisible, kMenuFocus, kScreen };

    unsigned below(unsigned n) {
        rnd_ ^= rnd_ << 13;
        rnd_ ^= rnd_ >> 17;
        rnd_ ^= rnd_ << 5;
        return rnd_ % n;
    }
    bool sometimes(unsigned percent) { return below(100U) < percent; }

    // ---- the car ----
    bool reverse() const { return gear_ == plat::kReverseGear; }
    bool pageOnTop() const { return top_ == kPage && !view_ && !popup_; }
    bool menuOnTop() const { return top_ == kMenu && !view_ && !popup_; }
    /// Something new about the sensors, their view or reverse: from now on nothing is settled.
    void news() {
        news_at_ = now_;
        settled_ = quick_ = false;
    }

    void queue(std::deque<Message>& channel, int kind, int value) {
        long due = now_ + (sometimes(60U) ? 0 : 1 + static_cast<long>(below(kMaxDelay)));
        if (!channel.empty() && channel.back().due > due) {
            due = channel.back().due;
        }
        channel.push_back(Message(kind, value, due));
    }
    void tellScreen(int number) {
        if (number != 0) {
            queue(screens_, kScreen, number);
        }
    }
    /// Another plugin's pages have numbers like ours.
    void tellOtherPage() { tellScreen(sometimes(30U) ? 50011 : 3); }
    /// The messages for whatever changed on the screen.
    void tellFocus() {
        const bool page = pageOnTop();
        const bool menu = menuOnTop();
        if (had_page_ && !page) queue(focus_, kPageFocus, 0);
        if (had_menu_ && !menu) queue(focus_, kMenuFocus, 0);
        if (!page || !had_page_) page_since_ = now_;
        if (!page) regained_ = revealed_ = quick_ = false;
        if (page || had_page_) page_last_at_ = now_;
        if (page && !had_page_) {
            regained_ = sensors_;
            revealed_ = sensors_ && now_ - view_gone_at_ <= kMaxDelay;  // nobody can tell the order
        }
        if (top_ != kPage) settled_ = false;
        const bool visible = page || (page_visible_ && top_ == kPage && !sometimes(30U));
        if (visible != page_visible_) queue(focus_, kPageVisible, visible ? 1 : 0);
        if (!had_page_ && page) queue(focus_, kPageFocus, 1);
        if (!had_menu_ && menu) queue(focus_, kMenuFocus, 1);
        if (page && !had_page_ && sometimes(10U)) queue(focus_, kPageFocus, 1);  // repeated
        if ((page && !had_page_) || (menu && !had_menu_)) {
            if (sometimes(70U)) tellScreen(page ? 50002 : 50000);
        }
        had_page_ = page;
        had_menu_ = menu;
        page_visible_ = visible;
    }
    void openView() {
        view_opens_at_ = 0L;
        if (view_) return;
        view_ = true;
        right_ = clear_choice_ = false;
        view_since_ = now_;
        popup_ = false;
        news();
        // Not every view of a 692 car has that number.
        number_ = view_number_ == 0 || !sometimes(10U) ? view_number_ : (sometimes(50U) ? 0 : 700);
        told_ = number_ == plat::kSensorViewScreen;
        tellScreen(number_);
        tellFocus();
        judge("the view opens");
    }
    void closeView(const char* why) {
        view_closes_at_ = 0L;
        if (!view_) return;
        view_ = false;
        // Long enough after the last news, so that the closing cannot be about an older view.
        const bool said = says_closing_ && told_ && !reverse() && now_ - news_at_ > kReturnS;
        const long page_before = page_last_at_;
        news();
        view_gone_at_ = now_;
        if (says_closing_ && number_ == plat::kSensorViewScreen) {
            tellScreen(plat::kSensorViewClosingScreen);
        }
        if (top_ == kOther) {
            tellOtherPage();
        }
        page_since_ = now_;
        tellFocus();
        revealed_ = pageOnTop();
        // To another page, but ours was there just before the view: its focus can come after the closing,
        // and then nobody can tell the difference until that ends like a choice iDrive does not follow.
        if (sensors_ && !reverse() && now_ - page_before <= kMaxDelay) unsure_until_ = now_ + kChoiceS;
        quick_ = revealed_ && said;
        judge(why);
    }
    void setSensors(bool on) {
        if (on != sensors_) {
            sensors_ = on;
            if (!on) sensors_off_at_ = now_;
            chosen_ = given_ = late_camera_ = right_ = regained_ = revealed_ = false;
            unsure_until_ = 0L;
            page_since_ = now_;
            news();
        }
        hold_.pdcChanged(on ? 1 : 2);
        judge(on ? "PDC 1" : "PDC 2");
    }
    void setGear(int gear) {
        const bool was_reverse = reverse();
        gear_ = gear;
        if (reverse()) {
            if (!was_reverse) {
                // Our page had the screen with the sensors on. If it keeps it through reverse, no message
                // will ever tell.
                regained_ = sensors_ && pageOnTop() &&
                            (right_ || regained_ || (given_ && now_ - page_since_ > kReturnS));
                right_ = given_ = revealed_ = false;
                unsure_until_ = 0L;
            }
            chosen_ = false;
        }
        if (was_reverse != reverse()) {
            page_since_ = now_;
            news();
            // Known gap, as before #79: without sensors a camera that only opens as R ends is not
            // noticed, so CarPlay can cover it until it closes by itself.
            late_camera_ = !reverse() && !sensors_ &&
                           (view_opens_at_ != 0L || (view_ && now_ - view_since_ <= kMaxDelay));
        }
        char msg[32];
        snprintf(msg, sizeof(msg), "gear %d", gear);
        if (hold_.gearChanged(gear, now_)) {
            io_.send(msg);
        }
        judge(msg);
    }
    void viewSoon() {
        if (sometimes(95U) && !view_) view_opens_at_ = now_ + static_cast<long>(below(3U));
        if (view_opens_at_ == now_) openView();
    }
    void sensorsOn() {
        const bool view_first = sometimes(30U);
        if (view_first) openView();
        setSensors(true);
        if (!view_first) viewSoon();
    }
    void sensorsOff() {
        setSensors(false);
        if (!reverse()) {
            view_opens_at_ = 0L;
            if (view_) view_closes_at_ = now_ + static_cast<long>(below(3U));
        }
    }
    void shiftGear() {
        static const int kGears[] = {0, 1, 2, 2, 2, 3, 5, 5, 6};
        const int gear = kGears[below(9U)];
        const bool was_reverse = reverse();
        const bool enter = gear == plat::kReverseGear && !was_reverse;
        const bool with_sensors = enter && !sensors_ && sometimes(60U);
        const bool sensors_first = sometimes(50U);
        if (with_sensors && sensors_first) setSensors(true);
        if (enter) view_closes_at_ = 0L;
        setGear(gear);
        if (with_sensors && !sensors_first) setSensors(true);
        if (enter) viewSoon();
        if (was_reverse && !reverse()) {
            if (sensors_ && sometimes(60U)) {
                sensorsOff();
            } else if (!sensors_) {
                view_opens_at_ = view_opens_at_ != 0L && sometimes(50U) ? view_opens_at_ : 0L;
                view_closes_at_ = now_ + 2L + static_cast<long>(below(10U));
            }
        }
    }
    /// The driver switches the sensors off and backs up at once. The camera opens without them.
    void sensorsOffThenReverse() {
        if (!sensors_ || reverse()) return;
        sensorsOff();
        if (sometimes(70U)) second();
        view_closes_at_ = 0L;
        setGear(plat::kReverseGear);
        viewSoon();
    }
    /// Parking: the lever goes back and forth faster than anything settles. iDrive does not open its view
    /// each time.
    void backAndForth() {
        if (!sensors_ && sometimes(70U)) sensorsOn();
        for (unsigned n = 2U + below(4U); n > 0U; --n) {
            static const int kForward[] = {1, 1, 5, 5, 5, 3};
            nextPollEarly(30U);
            view_closes_at_ = 0L;
            setGear(reverse() ? kForward[below(6U)] : plat::kReverseGear);
            if (reverse() && sometimes(30U)) viewSoon();
            if (view_ && sometimes(30U)) closeView("the view closes between the gears");
            for (unsigned wait = below(4U); wait > 0U; --wait) {
                second();
                nextPollEarly(30U);  // before the messages of the next second
            }
        }
        if (!sensors_ && !reverse()) {
            view_closes_at_ = now_ + 2L + static_cast<long>(below(10U));
        }
    }
    /// A key takes the driver from the sensor view to another iDrive screen, or to our menu. CarPlay was
    /// not on screen, so carplayd does not take that for leaving it.
    void leaveView() {
        if (!view_ || reverse()) return;
        if (picture_.onScreen()) {
            picture_.focus = false;
            asked_ = false;
        }
        top_ = sometimes(50U) ? kOther : kMenu;
        page_at_ = menu_at_ = 0L;
        closeView("a key closes the view");
    }
    /// iDrive goes back to our page from its history.
    void back() {
        if (view_ || popup_ || top_ == kPage) return;
        top_ = kPage;
        page_at_ = menu_at_ = 0L;
        tellFocus();
        judge("BACK to our page");
        if (sensors_ && sometimes(20U)) openView();
    }
    /// A key by mistake: back at once.
    void leaveViewAndBack() {
        leaveView();
        for (unsigned n = below(8U); n > 0U; --n) second();
        back();
    }
    /// From the menu, or with a double press of MEDIA over whatever is open.
    void choose() {
        if (menuOnTop() || !sometimes(40U)) {
            if (!view_ && !popup_ && top_ != kMenu) {
                top_ = kMenu;
                tellFocus();
            }
        }
        const bool goes = sometimes(75U);
        const long after = static_cast<long>(below(3U));
        if (!picture_.running) {
            if (menuOnTop() && now_ > stopped_at_) start();
            return;
        }
        if (!picture_.connected) return;
        chosen_ = true;
        chosen_at_ = now_;
        asked_ = true;
        left_ = false;
        // A 692 on its way still counts as the view: when in doubt the sensors win.
        if (!right_) away_since_ = now_;
        right_ = sensors_ && !view_ && !reverse() && now_ - view_gone_at_ > kMaxDelay;
        clear_choice_ = now_ - view_since_ > kMaxDelay;
        hold_.showAndHold("driver", now_);
        judge("the driver chooses CarPlay");
        page_at_ = goes ? now_ + after : 0L;
        if (page_at_ == now_) arrive();
    }
    /// A popup right after the choice, before anything about the view has settled.
    void chooseThenPopup() {
        if (sensors_ && !reverse() && sometimes(30U)) openView();
        choose();
        for (unsigned n = 1U + below(8U); n > 0U; --n) second();
        openPopup();
    }
    /// The Start row while carplayd does not run.
    void start() {
        picture_.stop();
        picture_.running = true;
        started_ = asked_ = true;
        left_ = false;
        session_at_ = now_ + 2L + static_cast<long>(below(8U));
        judge("the driver starts CarPlay");
    }
    void stopService() {
        if (!menuOnTop() || !picture_.running) return;
        picture_.stop();
        stopped_at_ = now_;
        asked_ = started_ = false;
        left_ = true;
        session_at_ = page_at_ = 0L;
        judge("the driver stops CarPlay");
    }
    /// The phone goes and comes back by itself. iDrive opens our menu meanwhile (event 51).
    void loseSession() {
        if (!picture_.connected) return;
        picture_.session(false);
        session_at_ = now_ + 2L + static_cast<long>(below(8U));
        if (pageOnTop()) menu_at_ = now_ + 1L;
        page_at_ = 0L;
        judge("the phone's session ends");
    }
    void newSession() {
        session_at_ = 0L;
        if (!picture_.running) return;
        picture_.session(true);
        started_ = true;
        if (menuOnTop() && !left_ && sometimes(75U)) {
            page_at_ = now_ + kReturnS + 2L;  // late, so that nothing but the plugin brings CarPlay
        }
        judge("the phone's session begins");
    }
    void openMenu() {
        menu_at_ = 0L;
        if (view_ || popup_) return;
        top_ = kMenu;
        page_at_ = 0L;
        tellFocus();
        judge("our menu opens");
    }
    /// iDrive does what the driver's choice asked for.
    void arrive() {
        page_at_ = 0L;
        if (reverse()) return;  // the camera stays
        popup_ = false;
        top_ = kPage;
        view_opens_at_ = 0L;
        if (view_) {
            closeView("iDrive goes to our page");
        } else {
            tellFocus();
            judge("iDrive goes to our page");
        }
    }
    void leave() {
        if (view_ || popup_) return;
        top_ = kOther;
        page_at_ = menu_at_ = 0L;
        asked_ = false;
        left_ = true;
        picture_.focus = false;  // carplayd does it at the key
        tellOtherPage();
        tellFocus();
        judge("the driver leaves CarPlay");
    }
    /// The driver stops CarPlay, does something in iDrive, comes back by our menu and starts it.
    void errand() {
        openMenu();
        if (!menuOnTop()) return;
        stopService();
        leave();
        for (unsigned n = 1U + below(20U); n > 0U; --n) second();
        openMenu();
        if (menuOnTop() && !picture_.running) start();
    }
    void openPopup() {
        if (view_ || popup_) return;
        popup_ = true;
        static const int kNumbers[] = {2026, 1013, plat::kDriveModeScreen};
        popup_closes_at_ = now_ + static_cast<long>(below(11U));
        tellScreen(kNumbers[below(3U)]);
        tellFocus();
        judge("a popup opens");
        if (popup_closes_at_ == now_) closePopup();
    }
    /// A call over the car's Bluetooth, with iDrive's call screen for as long as it lasts.
    void openCall() {
        if (call_ends_at_ != 0L) return;
        call_ends_at_ = now_ + 2L + static_cast<long>(below(30U));
        const bool state_first = sometimes(50U);
        if (state_first) hold_.callChanged(true, now_);
        if (!view_ && !popup_) {
            popup_ = true;
            popup_closes_at_ = call_ends_at_;
            tellScreen(sometimes(50U) ? plat::kIncomingCallScreen : plat::kActiveCallsScreen);
            tellFocus();
        }
        if (!state_first) hold_.callChanged(true, now_);
        judge("a call begins");
    }
    void endCall() {
        call_ends_at_ = 0L;
        hold_.callChanged(false, now_);
        judge("the call ends");
    }
    void closePopup() {
        popup_closes_at_ = 0L;
        if (!popup_) return;
        popup_ = false;
        tellFocus();
        judge("the popup closes");
    }

    // ---- time and messages ----
    bool deliverOne(std::deque<Message>& channel) {
        if (channel.empty() || channel.front().due > now_) return false;
        const Message m = channel.front();
        channel.pop_front();
        char what[48];
        if (m.kind == kPageFocus) {
            hold_.carPlayFocus(m.value != 0);
            snprintf(what, sizeof(what), "  message: page focus %d", m.value);
        } else if (m.kind == kPageVisible) {
            hold_.carPlayVisible(m.value != 0, now_);
            snprintf(what, sizeof(what), "  message: page visible %d", m.value);
        } else if (m.kind == kMenuFocus) {
            hold_.menuFocus(plat::rhmi::kMenuState, m.value != 0, now_, now_ * 1000L);
            snprintf(what, sizeof(what), "  message: menu focus %d", m.value);
        } else {
            hold_.screenChanged(m.value);
            snprintf(what, sizeof(what), "  message: screen %d", m.value);
        }
        judge(what);
        return true;
    }
    void deliver() {
        for (bool more = true; more;) {
            const bool focus_first = sometimes(50U);
            more = deliverOne(focus_first ? focus_ : screens_);
            more = deliverOne(focus_first ? screens_ : focus_) || more;
        }
    }
    void second() {
        ++now_;
        picture_.tick(now_);
        if (view_opens_at_ != 0L && now_ >= view_opens_at_) openView();
        if (view_closes_at_ != 0L && now_ >= view_closes_at_) closeView("the view closes");
        const bool call_first = sometimes(50U);
        if (call_first && call_ends_at_ != 0L && now_ >= call_ends_at_) endCall();
        if (popup_closes_at_ != 0L && now_ >= popup_closes_at_) closePopup();
        if (call_ends_at_ != 0L && now_ >= call_ends_at_) endCall();
        if (session_at_ != 0L && now_ >= session_at_) newSession();
        if (menu_at_ != 0L && now_ >= menu_at_) openMenu();
        if (page_at_ != 0L && now_ >= page_at_) arrive();
        deliver();
        const plat::ServiceState service = read_early_ ? before_ : picture_.state();
        read_early_ = false;
        hold_.tellService(service);
        hold_.poll(service, now_);
        judge("poll");
    }
    /// The callbacks for the gear and the sensors can come between the poll's look at carplayd and its use
    /// of it: the next poll may go by what carplayd says now.
    void nextPollEarly(unsigned percent) {
        read_early_ = percent != 0U && sometimes(percent);
        before_ = picture_.state();
    }
    void step() {
        const unsigned event = below(24U);
        nextPollEarly(event < 5U ? 10U : event == 22U ? 50U : 0U);
        switch (event) {
            case 0:
            case 1:
            case 2: shiftGear(); break;
            case 3: if (!sensors_) sensorsOn(); break;
            case 4: if (sensors_) sensorsOff(); break;
            case 5: if (view_ && !reverse()) closeView("BACK closes the view"); break;
            case 6: if (view_ && reverse()) closeView("BACK closes the camera"); break;
            case 7: if (sensors_) openView(); break;  // iDrive opens it again
            case 8:
            case 9: openPopup(); break;
            case 10: choose(); break;
            case 11: if (sometimes(40U)) leave(); break;
            case 12: if (sometimes(50U)) openMenu(); break;
            case 13: stopService(); break;
            case 14: if (sometimes(30U)) loseSession(); break;
            case 15: if (sometimes(50U)) openCall(); break;
            case 16: if (sensors_ && !reverse()) errand(); break;
            case 17: backAndForth(); break;
            case 18: leaveView(); break;
            case 19: back(); break;
            case 20: chooseThenPopup(); break;
            case 21: leaveViewAndBack(); break;
            case 22: sensorsOffThenReverse(); break;
            default: break;
        }
        if (sometimes(50U)) deliver();
        static const unsigned kWaits[] = {0U, 0U, 1U, 1U, 2U, 5U, 12U, 25U, 130U};
        for (unsigned n = kWaits[below(sometimes(5U) ? 9U : 8U)]; n > 0U; --n) second();
    }

    // ---- the judge ----
    void judge(const char* what) {
        picture_.apply(io_.sent, now_);
        io_.service = picture_.state();
        // The view closed to our page, or two seconds of our page with the sensors on: iDrive's answer.
        if (pageOnTop() && (revealed_ || (sensors_ && !reverse() && now_ - page_since_ >= 2))) {
            given_ = true;
        }
        // Without a 692 only the lost focus tells: that ends like a choice iDrive does not follow, and
        // only while there is a picture to cover the view with.
        if (!(picture_.connected && picture_.focus)) no_picture_at_ = now_;
        const long seen_since = told_ ? view_since_ : std::max(view_since_, no_picture_at_);
        const long open_for = view_ ? now_ - seen_since : 0L;
        const long notice = !told_ && sensors_ ? kChoiceS : kNoticeS;
        if (open_for > notice) {
            given_ = false;
            unsure_until_ = 0L;
        }
        if (view_ && now_ - chosen_at_ > kChoiceS && open_for > notice) chosen_ = false;
        const bool shown = picture_.shown();
        char line[200];
        snprintf(line, sizeof(line),
                 "%ld shown=%d gear=%d sensors=%d view=%d page=%d reason=%s%s aside=%s%s%s%s, %s", now_,
                 shown ? 1 : 0, gear_, sensors_ ? 1 : 0, view_ ? 1 : 0, pageOnTop() ? 1 : 0,
                 chosen_ ? "C" : "", given_ ? "G" : "", picture_.reverse ? "R" : "",
                 picture_.pdc ? "S" : "", picture_.popup ? "P" : "", picture_.focus ? "" : "H", what);
        trace.push_back(line);
        if (shown && reverse()) {
            fail("CarPlay in reverse");
        }
        if (shown && sensors_ && !chosen_ && !given_ && now_ > unsure_until_) {
            // The closing (693) and our page's focus belong together for a few seconds. In between it can
            // have been another page: right now ours is there, but iDrive has not kept it yet.
            const bool early = pageOnTop();
            fail(early ? "CarPlay comes back early" : "CarPlay over the sensors without a reason", early);
        }
        // Known gap, as before #79: a new session asks for the screen as soon as R ends. Without sensors
        // nothing tells the plugin that the camera is still open, so CarPlay can cover its last seconds.
        if (shown && started_ && view_ && !sensors_) late_camera_ = true;
        // Sensors off: their view is on its way out, CarPlay may be quicker.
        if (shown && view_ && !chosen_ && !late_camera_ && open_for > notice &&
            now_ - sensors_off_at_ > kNoticeS) {
            fail("CarPlay stays over an open view");
        }
        if (sensors_ || reverse() || view_) {
            calm_since_ = now_;
        }
        if ((picture_.reverse || picture_.pdc) &&
            now_ - calm_since_ > plat::HoldMachine::kCameraWaitS + 1) {
            fail("CarPlay kept aside with nothing left to show");
        }
        // CarPlay has to come back: the driver wants it, the phone is there, nothing of iDrive's is
        // open, and iDrive is on our page, or on our menu after a start. With the sensors on also a
        // right to the screen: a choice that nothing ended, or our page got the focus since they are on.
        const bool ours = (pageOnTop() || menuOnTop()) && call_ends_at_ == 0L;
        if (ours || no_picture_at_ == now_) {
            away_since_ = now_;
        } else if (now_ - away_since_ >= kAwayS) {
            right_ = settled_ = false;
        }
        if (regained_ && !reverse() && now_ - page_since_ > kReturnS) right_ = true;
        const bool ready = asked_ && picture_.connected && !reverse() && ours &&
                           (pageOnTop() || started_) && (!sensors_ || right_ || regained_);
        if (!ready || shown) {
            ready_since_ = now_;
        } else if (now_ - ready_since_ > kReturnS) {
            fail("CarPlay does not come back");
        } else if ((quick_ || settled_) && pageOnTop() && now_ - ready_since_ > kQuickS) {
            fail("CarPlay comes back late", true);
        }
        if (shown) started_ = quick_ = false;
        // CarPlay is up, all is said about the view: a popup is no reason to ask for the page again. That
        // the view closes after the driver's choice over it is no news.
        if (shown && pageOnTop() && ((chosen_ && clear_choice_) ||
                                     now_ - std::max(news_at_, page_since_) > kMaxDelay)) {
            settled_ = true;
        }
    }
    void fail(const char* why, bool harmless = false) {
        if (!error_.empty() && (harmless || !harmless_)) {
            return;
        }
        harmless_ = harmless;
        error_ = std::string(why) + ". Last events:\n";
        const size_t from = trace.size() > 40U ? trace.size() - 40U : 0U;
        for (size_t i = from; i < trace.size(); ++i) {
            error_ += "  " + trace[i] + "\n";
        }
    }

    OrderIo io_;
    plat::HoldMachine hold_;
    Picture picture_;
    plat::ServiceState before_;  // carplayd's state before the latest events
    bool read_early_;            // ...which is what the next poll goes by
    uint32_t rnd_;
    long now_;

    int view_number_;
    bool says_closing_;
    int gear_;
    bool sensors_;
    Page top_;  // under the view and the popup
    bool view_;
    int number_;  // the open view's, 0 = iDrive sends none
    bool told_;   // that number says that it is open
    bool popup_;
    bool had_page_;
    bool had_menu_;
    bool page_visible_;
    long view_opens_at_;  // 0 = not planned
    long view_closes_at_;
    long popup_closes_at_;
    long page_at_;
    long menu_at_;
    long call_ends_at_;
    long session_at_;
    long stopped_at_;
    std::deque<Message> focus_;
    std::deque<Message> screens_;

    bool left_;      // the driver left or stopped CarPlay. For the car: asked_ can differ with the plugin
    bool asked_;     // the driver wants CarPlay: only their own key or Stop ends that
    bool started_;   // it asks for the screen: a new session
    bool right_;     // to the screen with the sensors on, by choice or because our page kept it
    bool regained_;  // our page came on top since the sensors are on, and still is, also through reverse
    bool revealed_;  // ...because the view closed
    bool settled_;   // CarPlay is up and nothing is new about the sensors, their view or reverse
    bool quick_;     // iDrive said that the view closes, to our page
    long away_since_;
    long ready_since_;
    bool chosen_;    // CarPlay over the sensors, since they or reverse came on
    bool clear_choice_;  // ...with nothing on its way about a view that opened before
    long chosen_at_;
    bool given_;     // the view really closed and our page is there, or our page stayed
    long unsure_until_;  // the same, but told as if it closed to our page
    bool late_camera_;
    long sensors_off_at_;
    long view_since_;
    long view_gone_at_;
    long no_picture_at_;
    long page_since_;
    long page_last_at_;  // when our page was last on top
    long news_at_;  // see news()
    long calm_since_;
    std::string error_;
    bool harmless_;  // that fault
};

}  // namespace park_orders

#endif  // CARPLAY_TESTS_PARK_ORDERS_HPP
