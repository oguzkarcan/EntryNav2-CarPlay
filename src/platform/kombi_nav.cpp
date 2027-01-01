// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_nav.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The arrows on an Ethernet cluster: worker thread, finding the cluster, setting and marker files, session hooks.
#include "carplay/platform/kombi_nav.hpp"

#ifndef _WIN32

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <vector>

#include "carplay/platform/car_heading.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/kombi_bmw_guidance.hpp"
#include "carplay/platform/kombi_most.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/vehicle_coding.hpp"

namespace carplay {
namespace platform {

using kombi::ClusterLink;
using kombi::Guide;
using kombi::Maneuver;
using kombi::RouteGraph;

namespace {

const int kTickMs = 250;
const int kIdleTickMs = 1000;       // no cluster found and nothing to show
const int kMapTickMs = 15;          // while the map is up: its pictures come more often than ticks
const double kSettingEveryS = 1.0;  // how often the off file is looked at
const double kBmwEveryS = 2.0;      // how often the BMW navigation is asked
const int kLinkTries = 5;           // failed sends in a row without ever drawing, and tries of the fallback port
const double kFallbackEveryS = 30.0;
const double kCancelRetryForS = 60.0;  // the cancel goes on through a link blip, except when stopping
const double kCancelPauseS = 5.0;
const double kCompassRetryS = 60.0;    // after a cluster that did not answer: it may be asleep
const double kGapS = 8.0;       // how long the arrow stays through a gap, as KombiMostHud
const double kLoadingS = 60.0;  // while the phone loads or locates (route states 3 and 4), as KombiMostHud
const char kMarkerText[] = "ethernet\n";  // KombiMostHud writes "1"

volatile sig_atomic_t g_arrow_may_be_up = 0;
volatile sig_atomic_t g_owner_pid = 0;

double nowS() {
    return static_cast<double>(monotonicMillis()) / 1000.0;
}

// The signal is blocked while its handler runs and its action is the default again (SA_RESETHAND): raised here, it ends
// the process as if there were no handler, once this one returns.
void onFatal(int sig) {
    KombiEthernetHud::onFatalSignal();
    raise(sig);
}

// Set when the first arrow goes up: a car without an Ethernet cluster never gets them. Only where nobody handles the
// signal already.
void installFatalHandlers() {
    const sig_atomic_t pid = static_cast<sig_atomic_t>(getpid());
    if (g_owner_pid == pid) {
        return;
    }
    g_owner_pid = pid;  // a child of carplayd that crashes cancels nothing
    static const int kSignals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT};
    for (size_t i = 0; i < sizeof(kSignals) / sizeof(kSignals[0]); ++i) {
        struct sigaction old;
        if (sigaction(kSignals[i], NULL, &old) != 0 || (old.sa_flags & SA_SIGINFO) != 0 ||
            old.sa_handler != SIG_DFL) {
            continue;
        }
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = &onFatal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = static_cast<int>(SA_RESETHAND);
        sigaction(kSignals[i], &sa, NULL);
    }
}

bool openPipe(int fds[2]) {
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
}

void closePipe(int fds[2]) {
    for (int i = 0; i < 2; ++i) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
        fds[i] = -1;
    }
}

void poke(int fd) {
    const char one = 1;
    if (fd >= 0 && write(fd, &one, 1) < 0) {
        return;  // full: it is readable already
    }
}

}  // namespace

KombiEthernetConfig::KombiEthernetConfig()
    : enabled(true),
      off_file(contract::kKombiOff),
      marker_file(contract::kKombiMarker),
      navigation_file(contract::kNavigationFile),
      found_file(contract::kEthernetCluster),
      arp_file("/proc/net/arp"),
      cluster_address("160.48.199.96"),
      fallback_port(30502),
      handle(0xC8),
      offer_wait_s(10.0),
      retry_link_s(30.0),
      link_timeout_ms(ClusterLink::kTimeoutMs),
      exit_ms(2000),
      guide(),
      map() {}

kombi::SendOutcome KombiEthernetHud::Output::send(const std::vector<kombi::Request>& requests, std::string* why,
                                                  size_t* failedAt) {
    KombiEthernetHud& h = hud_;
    h.nothing_there_ = h.new_instance_ = false;
    // Before the first request, not after the last: a crash or a kill in between leaves something to cancel too.
    h.markArrow(true, false);
    for (size_t i = 0; i < requests.size(); ++i) {
        if (setsSwitchPoints(requests[i])) {
            h.map_.arrowSent();
        }
    }
    const kombi::SendOutcome outcome = h.link_.send(requests, why, failedAt);
    if (outcome == kombi::kRefused && h.link_.handleRefused()) {
        h.instanceMissing(why);
    }
    return outcome;
}

bool KombiEthernetHud::Output::cancel(std::string* why) {
    hud_.heading_shown_ = -1;
    hud_.map_.arrowSent();
    if (hud_.nothing_there_) {
        *why = Guide::nothingToCancel();
        return true;  // the cluster would refuse it, for a minute
    }
    if (hud_.quitting()) {
        hud_.limitExit();
        return hud_.link_.cancel(hud_.graph_, 0.0, kCancelPauseS, why);
    }
    return hud_.link_.cancel(hud_.graph_, kCancelRetryForS, kCancelPauseS, why);
}

KombiEthernetHud::KombiEthernetHud(const KombiEthernetConfig& config)
    : config_(config),
      graph_(config_.handle, config_.guide.hideBar ? 255 : static_cast<int>(RouteGraph::kTemplateBar)),
      link_(config_.cluster_address, config_.fallback_port, config_.link_timeout_ms),
      output_(*this),
      guide_(graph_, output_, config_.guide),
      map_(config_.map, graph_, link_),
      most_(NULL),
      tap_(config_.cluster_address),
      offers_(NULL),
      probe_(&kombi::probeBmwGuidance),
      mu_(),
      input_(),
      worker_(),
      on_(false),
      setting_checked_at_(-1e9),
      listening_(false),
      listening_since_(0.0),
      found_(false),
      not_found_logged_(false),
      fallback_tries_(0),
      fallback_at_(-1e9),
      off_until_next_session_(false),
      retry_at_(-1e9),
      link_failures_(0),
      marked_(false),
      exit_limited_(false),
      left_arrow_(false),
      nothing_there_(false),
      new_instance_(false),
      bmw_state_(-2),
      bmw_checked_at_(-1e9),
      no_navigation_(false),
      coding_checked_at_(-1e9),
      heading_shown_(-1),
      compass_retry_at_(-1e9),
      compass_off_(false),
      compass_logged_(false) {
    quit_pipe_[0] = quit_pipe_[1] = -1;
    wake_pipe_[0] = wake_pipe_[1] = -1;
}

KombiEthernetHud::~KombiEthernetHud() {
    stop();
}

bool KombiEthernetHud::start() {
    if (!config_.enabled || worker_.running()) {
        return false;
    }
    if (!openPipe(quit_pipe_) || !openPipe(wake_pipe_) || !worker_.start(&KombiEthernetHud::workerMain, this)) {
        CARPLAY_LOG_WARN("kombi", "Ethernet cluster: the worker thread did not start");
        closePipe(quit_pipe_);
        closePipe(wake_pipe_);
        return false;
    }
    return true;
}

void KombiEthernetHud::requestStop() {
    poke(quit_pipe_[1]);
}

void KombiEthernetHud::stop() {
    if (!worker_.running()) {
        return;
    }
    requestStop();
    worker_.join();
    LockGuard lock(mu_);  // wake() may still be called
    closePipe(quit_pipe_);
    closePipe(wake_pipe_);
}

void KombiEthernetHud::updateGuidance(const iap2::RouteGuidanceSnapshot& snap) {
    LockGuard lock(mu_);
    if (!snap.source.empty()) {
        input_.app = clusterMapApp(snap.source);
    }
    if (snap.active && snap.direction == iap2::kKombiDirNone && !snap.maneuver_known && input_.guiding) {
        return;  // the next maneuver is named but its data is still on the way: keep the last one
    }
    Maneuver next;
    input_.guiding = kombi::maneuverFromSnapshot(snap, next);
    if (input_.guiding) {
        input_.next = next;
    } else {
        input_.hold_s = (snap.route_state == 3U || snap.route_state == 4U) ? kLoadingS : kGapS;
    }
    wake();
}

void KombiEthernetHud::onSessionEnded() {
    LockGuard lock(mu_);
    const int heading = input_.heading;
    input_ = Input();
    input_.heading = heading;
    input_.session_ended = true;
    wake();
}

void KombiEthernetHud::updateHeading(int degrees) {
    if (degrees >= 0 && degrees < 360) {
        LockGuard lock(mu_);
        input_.heading = degrees;  // the next tick takes it
    }
}

void KombiEthernetHud::onFatalSignal() {
    if (g_arrow_may_be_up && g_owner_pid == static_cast<sig_atomic_t>(getpid())) {
        g_arrow_may_be_up = 0;
        ClusterLink::emergencyCancel();
    }
}

// ---- The worker ----

void KombiEthernetHud::wake() {
    poke(wake_pipe_[1]);
}

bool KombiEthernetHud::quitting() const {
    struct pollfd p;
    p.fd = quit_pipe_[0];
    p.events = POLLIN;
    p.revents = 0;
    return poll(&p, 1, 0) > 0;
}

void KombiEthernetHud::waitForWork(int ms) {
    struct pollfd p[2];
    p[0].fd = quit_pipe_[0];
    p[1].fd = wake_pipe_[0];
    p[0].events = p[1].events = POLLIN;
    p[0].revents = p[1].revents = 0;
    if (poll(p, 2, ms) > 0 && p[1].revents != 0) {
        char junk[64];
        while (read(wake_pipe_[0], junk, sizeof(junk)) > 0) {
        }
    }
}

void KombiEthernetHud::workerMain(void* self) {
    static_cast<KombiEthernetHud*>(self)->work();
}

void KombiEthernetHud::work() {
    link_.setInterruptFd(quit_pipe_[0]);
    link_.setDeadlineMs(0);
    exit_limited_ = false;
    std::vector<uint8_t> marker;
    if (!config_.marker_file.empty() && readFileBounded(config_.marker_file, 32U, marker) == kFileReadOk) {
        left_arrow_ = std::string(marker.begin(), marker.end()) == kMarkerText;
    }
    while (!quitting()) {
        tick(nowS());
        bool idle = !found_;
        if (idle) {
            LockGuard lock(mu_);
            idle = !input_.guiding;
        }
        waitForWork(idle ? kIdleTickMs : map_.placed() ? kMapTickMs : kTickMs);
    }
    finish();
}

// carplayd stops: from here on the link no longer gives up at once, but has exit_ms left for everything.
void KombiEthernetHud::limitExit() {
    if (!exit_limited_) {
        exit_limited_ = true;
        link_.setInterruptFd(-1);
        link_.setDeadlineMs(monotonicMillis() + config_.exit_ms);
    }
}

void KombiEthernetHud::finish() {
    limitExit();
    if (arrowUp()) {
        clearArrow("carplayd stops");
    } else if (marked_) {  // the last cancel failed, or the stop came in the middle of it
        cancelLeftArrow();
    }
    map_.down();
    link_.disconnect();
    if (found_) {
        CARPLAY_LOG_INFO("kombi", "Ethernet cluster: stopped, %u requests acknowledged and %u refused in this run",
                         link_.acknowledged(), link_.refused());
    }
    kombi::closeBmwGuidance();
}

void KombiEthernetHud::tick(double now) {
    const bool on = readSetting(now);
    readOffers(now);

    Input input;
    {
        LockGuard lock(mu_);
        input = input_;
        input_.session_ended = false;
    }
    if (input.session_ended) {
        clearArrow("CarPlay session ended");
        guide_.newSession();
        map_.newSession();
        off_until_next_session_ = false;
        retry_at_ = -1e9;
        link_failures_ = 0;
        fallback_tries_ = 0;
        compass_off_ = false;
        compass_retry_at_ = -1e9;
    }
    if (on) {
        tickArrow(input, now);
    }
    tickMap(input, now);
}

void KombiEthernetHud::tickArrow(const Input& input, double now) {
    if (!found_) {
        tryFallback(now, input.guiding);
    }
    if (!found_ || off_until_next_session_ || now < retry_at_) {
        return;
    }
    const int heading = headingForCluster(input.heading, now);
    graph_.setHeading(heading);
    if (!input.guiding && !arrowUp() && !left_arrow_) {
        turnCompass(heading, now);
        return;
    }
    if (leftToBmw(now)) {
        return;
    }
    if (left_arrow_) {
        cancelLeftArrow();
    }
    guide_.step(input.guiding ? &input.next : NULL, now, input.hold_s);
    afterStep();
    if (!off_until_next_session_ && now >= retry_at_) {
        turnCompass(heading, now);
    }
}

// The map stands beside the maneuver as the cluster has it, and goes with it.
void KombiEthernetHud::tickMap(const Input& input, double now) {
    if (!guide_.showing()) {
        map_.down();
        return;
    }
    double metres = -1.0;
    if (!input.guiding || !kombi::metresToManeuver(input.next, metres)) {
        metres = -1.0;
    }
    map_.step(guide_.shownManeuver(), guide_.extent(), metres, input.app, now);
    if (map_.takeInstanceLost()) {
        guide_.restartOnNewLink();  // now, not when the phone's values change: the car may stand at a light
    }
}

// Whether the arrows are switched on: the menu's off file, as for KombiMostHud.
bool KombiEthernetHud::readSetting(double now) {
    if (now - setting_checked_at_ < kSettingEveryS) {
        return on_;
    }
    setting_checked_at_ = now;
    map_.readSetting();
    const bool on = config_.off_file.empty() || !pathExists(config_.off_file);
    if (on == on_) {
        return on_;
    }
    on_ = on;
    if (found_) {
        CARPLAY_LOG_INFO("kombi", "Ethernet cluster: switched %s", on ? "on" : "off");
    }
    if (!on) {
        heading_shown_ = -1;
        clearArrow("switched off");
    } else if (!listening_) {
        if (offers_ == NULL) {
            tap_.open();
            offers_ = &tap_;
        }
        listening_ = true;
        listening_since_ = now;
    }
    return on_;
}

// The port the cluster announces; followed while carplayd runs (the cluster restarted, or its first offer came late).
void KombiEthernetHud::readOffers(double now) {
    if (!listening_) {
        return;
    }
    const uint16_t announced = offers_->offeredPort(0);
    if (announced != 0 && (!found_ || announced != link_.port())) {
        useCluster(announced, "announced by the cluster");
        guide_.restartOnNewLink();
        link_failures_ = 0;
        retry_at_ = -1e9;
        heading_shown_ = -1;
        compass_retry_at_ = -1e9;
        tellMost();
        return;
    }
    if (!found_ && !not_found_logged_ && now - listening_since_ >= config_.offer_wait_s) {
        not_found_logged_ = true;
        const std::string unreadable = offers_->unreadable();
        CARPLAY_LOG_INFO("kombi", "no Ethernet cluster found at %s: %s%s", config_.cluster_address.c_str(),
                         unreadable.empty() ? "it announces no guidance service"
                                            : "its announcements cannot be read, ",
                         unreadable.c_str());
    }
}

// No announcement: the G20's port, as the source project does, but only at an address the head unit already talks to,
// and only while there is something to show. On a car whose cluster is on MOST nothing is sent.
void KombiEthernetHud::tryFallback(double now, bool wanted) {
    if (!wanted || !listening_ || now - listening_since_ < config_.offer_wait_s || fallback_tries_ >= kLinkTries ||
        now - fallback_at_ < kFallbackEveryS) {
        return;
    }
    fallback_at_ = now;
    std::vector<uint8_t> arp;
    if (readFileBounded(config_.arp_file, 65536U, arp) != kFileReadOk ||
        !arpTableHasCompleteEntry(std::string(arp.begin(), arp.end()), config_.cluster_address)) {
        return;
    }
    ++fallback_tries_;
    std::string why;
    if (link_.connect(&why)) {
        useCluster(config_.fallback_port, "not announced, the usual port answers");
    } else if (fallback_tries_ == 1) {
        CARPLAY_LOG_INFO("kombi", "Ethernet cluster: %s is on the network but its port %u does not answer: %s",
                         config_.cluster_address.c_str(), static_cast<unsigned>(config_.fallback_port), why.c_str());
    }
}

void KombiEthernetHud::useCluster(uint16_t port, const char* how) {
    found_ = true;
    link_.setPort(port);
    link_.armEmergencyCancel(graph_);
    const int variant = navigationVariant();
    char coding[48];
    if (variant < 0) {
        snprintf(coding, sizeof(coding), "BMW navigation: coding unknown");
    } else {
        snprintf(coding, sizeof(coding), "BMW navigation: %s (variant %d)", factoryNavigation(variant) ? "yes" : "no",
                 variant);
    }
    CARPLAY_LOG_INFO("kombi", "cluster found on Ethernet at %s:%u (%s), handle 0x%X, %s",
                     config_.cluster_address.c_str(), static_cast<unsigned>(port), how,
                     static_cast<unsigned>(graph_.handle()), coding);
    if (!config_.found_file.empty() && !pathExists(config_.found_file) &&
        !writeFileAtomic(config_.found_file, NULL, 0U)) {
        CARPLAY_LOG_WARN("kombi", "Ethernet cluster: cannot write %s, so the menu does not offer the map",
                         config_.found_file.c_str());
    }
}

void KombiEthernetHud::tellMost() {
    if (most_ != NULL) {
        most_->noteEthernetCluster();
    }
}

int KombiEthernetHud::navigationVariant() const {
    std::vector<uint8_t> raw;
    int variant = -1;
    if (config_.navigation_file.empty() || readFileBounded(config_.navigation_file, 32U, raw) != kFileReadOk ||
        !parseNavigationVariant(std::string(raw.begin(), raw.end()).c_str(), variant)) {
        return -1;
    }
    return variant;
}

// True while the cluster is, or may be, the BMW navigation's. A state that cannot be read keeps an arrow that is up and
// starts none.
bool KombiEthernetHud::leftToBmw(double now) {
    if (now - bmw_checked_at_ >= kBmwEveryS) {
        bmw_checked_at_ = now;
        const int variant = navigationVariant();
        const int state = variant >= 0 && !factoryNavigation(variant) ? 0 : probe_();
        if (state != bmw_state_) {
            if (state != 0 || bmw_state_ != -2) {
                CARPLAY_LOG_INFO("kombi", "Ethernet cluster: BMW navigation %s",
                                 state == 1   ? "guides, no arrows meanwhile"
                                 : state == 0 ? "does not guide"
                                              : "does not say whether it guides, no new arrows meanwhile");
            }
            bmw_state_ = state;
        }
    }
    if (bmw_state_ == 1) {
        guide_.yieldToFactory();
        left_arrow_ = false;
        markArrow(false, true);
        return true;
    }
    return bmw_state_ != 0 && !arrowUp();
}

// An arrow left up by a killed carplayd, or by a cancel that failed: one cancel.
void KombiEthernetHud::cancelLeftArrow() {
    left_arrow_ = false;
    std::string why;
    const bool ok = link_.cancel(graph_, 0.0, kCancelPauseS, &why);
    CARPLAY_LOG_INFO("kombi", "Ethernet cluster: an arrow may still be up from before, cancel %s%s",
                     ok ? "acknowledged" : "failed: ", ok ? "" : why.c_str());
    if (ok) {
        marked_ = true;  // the file is there
        markArrow(false, true);
    }
}

// What came of the guide's step: a stop for a refusal or a link that failed.
void KombiEthernetHud::afterStep() {
    if (guide_.showing()) {
        link_failures_ = 0;
        tellMost();
    }
    if (guide_.stopped() == Guide::kStoppedRefused) {
        const bool part = !new_instance_ && guide_.refusedPastNextManeuver();
        CARPLAY_LOG_INFO("kombi", "Ethernet cluster: %s",
                         new_instance_ ? "sending the whole graph again on the new instance"
                         : part        ? "the next maneuver's graph alone until the next CarPlay session"
                                       : "no arrows until the next CarPlay session");
        if (part) {
            guide_.useExtent(RouteGraph::kNextManeuver);
        } else if (!new_instance_) {
            off_until_next_session_ = true;
        }
        guide_.resumeAfterStop();
    } else if (guide_.stopped() == Guide::kStoppedLink && !quitting()) {
        guide_.resumeAfterStop();
        if (++link_failures_ >= kLinkTries) {
            CARPLAY_LOG_WARN("kombi", "Ethernet cluster: %d failures in a row, no arrows until the next CarPlay session",
                             link_failures_);
            off_until_next_session_ = true;
        } else {
            retry_at_ = nowS() + config_.retry_link_s;  // from the end of the send: it may have waited seconds
        }
    }
    markArrow(arrowUp(), false);
}

// The cluster knows no instance of the graph's handle. Without BMW's navigation nobody else creates one, whether the
// car never had it or the cluster restarted. why gets what came of it, for the line that says the send failed.
void KombiEthernetHud::instanceMissing(std::string* why) {
    nothing_there_ = true;
    const int variant = navigationVariant();
    if (variant < 0 || factoryNavigation(variant)) {
        *why += "; no instance created: the car's coding does not say it has no BMW navigation";
        return;
    }
    uint32_t handle = 0;
    std::string said;
    new_instance_ = link_.createInstance(&handle, &said);
    if (new_instance_) {
        graph_.setHandle(handle);
        link_.armEmergencyCancel(graph_);
    }
    *why += "; " + said;
}

// The heading, or -1 where the compass is BMW's navigation's, or may be.
int KombiEthernetHud::headingForCluster(int heading, double now) {
    if (heading >= 0 && now - coding_checked_at_ >= kBmwEveryS) {
        coding_checked_at_ = now;
        const int variant = navigationVariant();
        no_navigation_ = variant >= 0 && !factoryNavigation(variant);
    }
    return no_navigation_ ? heading : -1;
}

void KombiEthernetHud::turnCompass(int heading, double now) {
    if (heading < 0 || compass_off_ || now < compass_retry_at_ ||
        (heading_shown_ >= 0 && headingApart(heading, heading_shown_) < CarHeading::kStepDeg)) {
        return;
    }
    std::vector<kombi::Request> requests;
    std::string why = "unexpected template layout";
    kombi::SendOutcome outcome = kombi::kRefused;
    if (graph_.headingUpdate(guide_.showing(), requests)) {
        outcome = link_.send(requests, &why);
        if (outcome == kombi::kRefused && link_.handleRefused()) {
            if (arrowUp()) {
                compass_retry_at_ = nowS() + kCompassRetryS;  // the arrow's next request sees to it
                return;
            }
            instanceMissing(&why);
            const bool created = new_instance_;
            nothing_there_ = new_instance_ = false;  // those are about the arrow
            if (created) {
                return;  // the next tick sends it on that one
            }
        }
    }
    if (outcome == kombi::kSent) {
        heading_shown_ = heading;
        if (!compass_logged_) {
            compass_logged_ = true;
            CARPLAY_LOG_INFO("kombi", "Ethernet cluster: the compass follows the car");
        }
    } else if (outcome == kombi::kRefused) {
        compass_off_ = true;
        CARPLAY_LOG_INFO("kombi", "Ethernet cluster: no compass until the next CarPlay session: %s", why.c_str());
    } else {
        compass_retry_at_ = nowS() + kCompassRetryS;
    }
}

void KombiEthernetHud::clearArrow(const char* why) {
    if (arrowUp()) {
        guide_.clear(why);
    }
    markArrow(false, false);
}

// The marker file and the fatal-signal flag follow whether an arrow may be up. They go only after an acknowledged
// cancel, or with force (a yield: the factory graph owns the cluster), so the next start retries a cancel that failed.
void KombiEthernetHud::markArrow(bool up, bool force) {
    if (up == marked_ || (!up && !force && !guide_.lastCancelOk())) {
        return;
    }
    marked_ = up;
    if (up) {
        installFatalHandlers();
        g_arrow_may_be_up = 1;
    } else {
        g_arrow_may_be_up = 0;
    }
    if (config_.marker_file.empty()) {
        return;
    }
    if (up) {
        writeFileAtomic(config_.marker_file, reinterpret_cast<const uint8_t*>(kMarkerText), sizeof(kMarkerText) - 1U);
    } else {
        removeFile(config_.marker_file);
    }
}

}  // namespace platform
}  // namespace carplay

#else  // _WIN32: host tests of the rest only, never started

namespace carplay {
namespace platform {

KombiEthernetConfig::KombiEthernetConfig()
    : enabled(true),
      off_file(contract::kKombiOff),
      marker_file(contract::kKombiMarker),
      navigation_file(contract::kNavigationFile),
      found_file(contract::kEthernetCluster),
      arp_file("/proc/net/arp"),
      cluster_address("160.48.199.96"),
      fallback_port(30502),
      handle(0xC8),
      offer_wait_s(10.0),
      retry_link_s(30.0),
      link_timeout_ms(kombi::ClusterLink::kTimeoutMs),
      exit_ms(2000),
      guide(),
      map() {}

kombi::SendOutcome KombiEthernetHud::Output::send(const std::vector<kombi::Request>&, std::string*, size_t*) {
    return kombi::kUnreachable;
}
bool KombiEthernetHud::Output::cancel(std::string*) {
    return true;
}
KombiEthernetHud::KombiEthernetHud(const KombiEthernetConfig& config)
    : config_(config),
      graph_(),
      link_(config_.cluster_address, config_.fallback_port),
      output_(*this),
      guide_(graph_, output_, config_.guide),
      map_(config_.map, graph_, link_),
      tap_(config_.cluster_address) {}
KombiEthernetHud::~KombiEthernetHud() {}
bool KombiEthernetHud::start() {
    return false;
}
void KombiEthernetHud::requestStop() {}
void KombiEthernetHud::stop() {}
void KombiEthernetHud::updateGuidance(const iap2::RouteGuidanceSnapshot&) {}
void KombiEthernetHud::onSessionEnded() {}
void KombiEthernetHud::updateHeading(int) {}

}  // namespace platform
}  // namespace carplay

#endif
