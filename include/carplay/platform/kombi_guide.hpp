// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_guide.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the Ethernet cluster shows, tick by tick: the state machine between the phone's maneuver and the requests.

//   first maneuver           -> the whole route start, maneuver 0 patched (direction, distance and unit, road)
//   distance text changes    -> one distance update, at most every distanceEveryS
//   next maneuver            -> maneuver 0 updated in place (the factory's update block, the route stays); the whole
//                               route start after a gap in the guidance (a reroute) or once the cluster refused an
//                               update in place, until the next clear
//   no guidance for graceS   -> the factory cancel (the arrow is cleared)
// A request the cluster refuses, or a link that fails, stops the machine until resumeAfterStop(); it clears first. A
// whole route start refused past its next maneuver's part, every request of which the cluster acknowledged, says so:
// the caller may then build that part alone (RouteGraph::Extent, useExtent()).
// Single-threaded; now is in seconds of a monotonic clock.
#ifndef CARPLAY_PLATFORM_KOMBI_GUIDE_HPP
#define CARPLAY_PLATFORM_KOMBI_GUIDE_HPP

#include <stddef.h>

#include <string>
#include <vector>

#include "carplay/platform/kombi_client.hpp"
#include "carplay/platform/kombi_display.hpp"
#include "carplay/platform/kombi_graph.hpp"

namespace carplay {
namespace platform {
namespace kombi {

struct GuideSettings {
    double approachMiles;   // a maneuver shows only this close (0: at once), as a production navigation's HUD
    double hysteresis;      // once shown, the same maneuver hides again only past approachMiles * hysteresis
    size_t distanceChars;   // with the approach on: the distance text has at most this many characters
    bool hideBar;           // the red distance bar hidden: without a factory route its percentage means nothing
    double graceS;          // no guidance this long before the clear: rerouting blips keep the arrow
    double firstDistanceS;  // a first maneuver without a distance waits this long, then shows "-"
    double distanceEveryS;  // distance updates at most this often

    GuideSettings();
};

// Where the guide's requests go: the cluster link, a recorder in tests.
class GuideOutput {
public:
    virtual ~GuideOutput() {}
    // why: a short reason when it fails; failedAt: the number of the request it failed at, from 1 (0: unknown). Neither
    // is null.
    virtual SendOutcome send(const std::vector<Request>& requests, std::string* why, size_t* failedAt) = 0;
    // The factory cancel; true: acknowledged, or nothing was there to cancel (why is then Guide::nothingToCancel()).
    virtual bool cancel(std::string* why) = 0;
};

class Guide {
public:
    enum Stop { kRunning = 0, kStoppedLink, kStoppedRefused };
    static const char* nothingToCancel() { return "nothing to cancel"; }

    Guide(const RouteGraph& graph, GuideOutput& output, const GuideSettings& settings);

    // One tick. next: the phone's next maneuver; null when there is no guidance (whyNone says why, for the log), which
    // clears the arrow after graceS.
    void step(const Maneuver* next, double now, double graceS, const char* whyNone = "guidance ended");
    // Clears the arrow when anything was sent.
    void clear(const char* why);
    // The BMW navigation guides: forget the arrow without a cancel, its graph replaces ours.
    void yieldToFactory();
    // The cluster moved to another port (it restarted): what it shows is unknown, the next step draws the whole graph
    // again, without a cancel.
    void restartOnNewLink() { forget(); }

    // The graphs from the next one on: the whole route start (the default) or its next maneuver's part.
    void useExtent(RouteGraph::Extent extent) { extent_ = extent; }
    // A new CarPlay session: what the cluster refused is tried again.
    void newSession() {
        resumeAfterStop();
        extent_ = RouteGraph::kWholeRoute;
        lastFailure_.clear();
    }

    bool showing() const { return showing_; }
    // The maneuver on the cluster, and how much of the graph it went out with. Only while showing().
    ClusterManeuver shownManeuver() const {
        return ClusterManeuver(shown_.direction, shown_.road, shown_.distanceText, shown_.distanceUnit);
    }
    RouteGraph::Extent extent() const { return extent_; }
    bool sentAny() const { return sentAny_; }
    bool lastCancelOk() const { return cancelOk_; }
    Stop stopped() const { return stop_; }
    // Stopped by a whole route start refused past its next maneuver's part, all of which the cluster acknowledged.
    bool refusedPastNextManeuver() const { return refusedPast_; }
    void resumeAfterStop() {
        stop_ = kRunning;
        refusedPast_ = false;
    }

private:
    // A condition and when it began.
    struct Since {
        bool on;
        double at;
        Since() : on(false), at(0) {}
        void begin(double now) {
            if (!on) {
                on = true;
                at = now;
            }
        }
        void end() { on = false; }
    };

    Guide(const Guide&);
    Guide& operator=(const Guide&);

    void noManeuver(double now, double graceS, const char* why);
    bool holdForApproach(const Maneuver& m);
    bool settleDistance(Maneuver& m, double now);
    void fitForCluster(Maneuver& m) const;
    void show(const Maneuver& m, double now);
    bool pastNextManeuver(const ClusterManeuver& m, size_t failedAt) const;
    bool updateDistance(const Maneuver& m, double now);
    SendOutcome deliver(const char* what, const std::vector<Request>& requests, size_t* failedAt);
    bool sendOrStop(const char* what, const std::vector<Request>& requests, size_t* failedAt);
    void logFailure(const std::string& text);
    void forget();

    const RouteGraph& graph_;
    GuideOutput& output_;
    const GuideSettings settings_;
    RouteGraph::Extent extent_;

    // On the cluster
    bool showing_;
    Maneuver shown_;    // as shown: distance, road and caps applied
    bool rebuildNext_;  // the next maneuver gets the whole route start: there was a gap in the guidance
    bool inPlaceOk_;    // false once the cluster refused an update in place, until the next clear
    Maneuver lastDistance_;
    double distanceAt_;
    Since gap_;         // no guidance
    Since noDistance_;  // a maneuver without a distance yet

    // The link
    bool sentAny_;
    bool cancelOk_;  // the last clear's cancel was acknowledged
    Stop stop_;
    bool refusedPast_;  // refusedPastNextManeuver()

    // For the log
    bool farLogged_;           // the maneuver now ahead was said to be too far to show
    std::string lastFailure_;  // the same failure is written once
};

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
