// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_guide.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The guidance state machine: see kombi_guide.hpp.
#include "carplay/platform/kombi_guide.hpp"

#include <stdio.h>

#include "carplay/platform/log.hpp"

namespace carplay {
namespace platform {
namespace kombi {

namespace {
const size_t kMaxRoadChars = 40;  // the cluster shows far fewer
const size_t kMaxDistanceChars = 8;
const double kMetresPerMile = 1609.344;
}  // namespace

GuideSettings::GuideSettings()
    : approachMiles(1.0),
      hysteresis(1.15),
      distanceChars(3),
      hideBar(true),
      graceS(8.0),
      firstDistanceS(3.0),
      distanceEveryS(0.5) {}

Guide::Guide(const RouteGraph& graph, GuideOutput& output, const GuideSettings& settings)
    : graph_(graph),
      output_(output),
      settings_(settings),
      extent_(RouteGraph::kWholeRoute),
      showing_(false),
      shown_(),
      rebuildNext_(false),
      inPlaceOk_(true),
      lastDistance_(),
      distanceAt_(0),
      gap_(),
      noDistance_(),
      sentAny_(false),
      cancelOk_(true),
      stop_(kRunning),
      refusedPast_(false),
      farLogged_(false),
      lastFailure_() {}

void Guide::step(const Maneuver* next, double now, double graceS, const char* whyNone) {
    if (stop_ != kRunning) {
        return;
    }
    if (!next) {
        noManeuver(now, graceS, whyNone);
        return;
    }
    gap_.end();
    Maneuver m = *next;
    if (holdForApproach(m) || !settleDistance(m, now)) {
        return;
    }
    fitForCluster(m);
    if (!showing_ || !m.sameTurn(shown_)) {
        show(m, now);
        return;
    }
    rebuildNext_ = false;  // the guidance came back on the same maneuver: nothing to rebuild
    if (updateDistance(m, now)) {
        shown_ = m;
    }
}

void Guide::noManeuver(double now, double graceS, const char* why) {
    noDistance_.end();
    farLogged_ = false;
    if (!showing_) {
        return;
    }
    rebuildNext_ = true;  // a gap is likely a reroute: the next maneuver gets the whole route start
    gap_.begin(now);
    if (now - gap_.at >= graceS) {
        clear(why);
    }
}

// True when the maneuver is still too far to show (the arrow is cleared if one is up). An unknown distance shows.
// Hysteresis keeps the same maneuver; it is compared as the phone sent it with the one shown.
bool Guide::holdForApproach(const Maneuver& m) {
    if (settings_.approachMiles <= 0) {
        return false;
    }
    double metres = 0.0;
    if (!metresToManeuver(m, metres)) {
        return false;
    }
    const bool same = showing_ && m.sameTurn(shown_);
    const double limit = settings_.approachMiles * kMetresPerMile * (same ? settings_.hysteresis : 1.0);
    if (metres <= limit) {
        farLogged_ = false;
        return false;
    }
    if (!farLogged_) {
        farLogged_ = true;
        CARPLAY_LOG_INFO("kombi", "Ethernet cluster: next maneuver %.1f km away, shown from %.1f km on",
                         metres / 1000.0, settings_.approachMiles * kMetresPerMile / 1000.0);
    }
    if (showing_) {
        clear("the next maneuver is far");
    }
    noDistance_.end();
    return true;
}

// Fills a missing distance: the one shown when the phone sent the step before its distance, else "-" after
// firstDistanceS (never the template's own "600"). False while still waiting.
bool Guide::settleDistance(Maneuver& m, double now) {
    if (m.distanceText.empty() && showing_ && !shown_.distanceText.empty() && shown_.distanceText != "-") {
        m.distanceText = shown_.distanceText;
        m.distanceUnit = shown_.distanceUnit;
    }
    if (!m.distanceText.empty()) {
        noDistance_.end();
        return true;
    }
    noDistance_.begin(now);
    if (!showing_ && now - noDistance_.at < settings_.firstDistanceS) {
        return false;
    }
    m.distanceText = "-";
    return true;
}

// The distance in a unit the cluster has, short enough; the roundabout exit and the caps on the road line.
void Guide::fitForCluster(Maneuver& m) const {
    if (settings_.approachMiles > 0 && m.distanceText != "-") {
        std::string text;
        int unit = kNoClusterUnit;
        shortDistance(m, settings_.distanceChars, text, unit);
        m.distanceText = text;
        m.distanceUnit = unit;
    }
    if (m.roundaboutExit > 0) {
        // On the road line, as the template has no roundabout model.
        const std::string label = exitLabel(m.roundaboutExit);
        m.road = m.road.empty() ? label : label + " - " + m.road;
    }
    m.road = utf8Prefix(m.road.empty() ? std::string(" ") : m.road, kMaxRoadChars);
    m.distanceText = utf8Prefix(m.distanceText, kMaxDistanceChars);
}

void Guide::show(const Maneuver& m, double now) {
    const ClusterManeuver shown(m.direction, m.road, m.distanceText, m.distanceUnit);
    std::vector<Request> requests;
    bool sent = false;
    bool inPlace = false;
    size_t failedAt = 0;
    if (showing_ && !rebuildNext_ && inPlaceOk_ && graph_.maneuverUpdate(shown, true, requests, extent_)) {
        const SendOutcome outcome = deliver("maneuver", requests, &failedAt);
        if (outcome == kSent) {
            sent = inPlace = true;
        } else if (outcome == kRefused) {
            CARPLAY_LOG_INFO("kombi", "Ethernet cluster: update in place refused, whole graphs until the next clear");
            inPlaceOk_ = false;
        } else {
            stop_ = kStoppedLink;
            clear("link failed");
            return;
        }
    }
    if (!sent) {
        if (!graph_.routeStart(shown, requests, extent_)) {
            logFailure("internal error, the graph template has an unexpected layout");
            stop_ = kStoppedRefused;
            clear("template layout");
            return;
        }
        if (!sendOrStop("graph", requests, &failedAt)) {
            refusedPast_ = stop_ == kStoppedRefused && extent_ == RouteGraph::kWholeRoute &&
                           pastNextManeuver(shown, failedAt);
            return;
        }
    }
    // The street says where the driver is: its length is enough here.
    CARPLAY_LOG_INFO("kombi",
                     "Ethernet cluster: guidance shown (%s), direction %d, %s %s, exit %d, road of %u byte(s): "
                     "%u of %u requests acknowledged",
                     inPlace ? "new maneuver" : extent_ == RouteGraph::kWholeRoute ? "whole graph" : "short graph",
                     m.direction, m.distanceText.c_str(), clusterUnitName(m.distanceUnit), m.roundaboutExit,
                     static_cast<unsigned>(m.road.size()), static_cast<unsigned>(requests.size()),
                     static_cast<unsigned>(requests.size()));
    lastFailure_.clear();
    rebuildNext_ = false;
    showing_ = true;
    shown_ = m;
    lastDistance_ = m;
    distanceAt_ = now;
}

// The request refused at `failedAt` of a whole route start comes after the next maneuver's part: that part's requests
// are the first ones of the whole route start, byte for byte, so the cluster acknowledged every one of them.
bool Guide::pastNextManeuver(const ClusterManeuver& m, size_t failedAt) const {
    std::vector<Request> part;
    return graph_.routeStart(m, part, RouteGraph::kNextManeuver) && failedAt > part.size();
}

// False when the machine stopped.
bool Guide::updateDistance(const Maneuver& m, double now) {
    if (m.sameDistance(lastDistance_) || now - distanceAt_ < settings_.distanceEveryS) {
        return true;
    }
    std::vector<Request> requests;
    if (!graph_.distanceUpdate(m.distanceText, m.distanceUnit, requests, extent_)) {
        logFailure("internal error, the distance template has an unexpected layout");
        stop_ = kStoppedRefused;
        clear("template layout");
        return false;
    }
    size_t failedAt = 0;
    if (!sendOrStop("distance", requests, &failedAt)) {
        return false;
    }
    lastDistance_ = m;
    distanceAt_ = now;
    return true;
}

SendOutcome Guide::deliver(const char* what, const std::vector<Request>& requests, size_t* failedAt) {
    std::string why;
    size_t at = 0;
    const SendOutcome outcome = output_.send(requests, &why, &at);
    // Only what reached a connection can be on the cluster: nothing to cancel after a cluster that cannot be reached.
    sentAny_ = sentAny_ || outcome != kUnreachable;
    if (outcome != kSent) {
        char head[96];
        snprintf(head, sizeof(head), "%s failed at request %u of %u: ", what, static_cast<unsigned>(at),
                 static_cast<unsigned>(requests.size()));
        logFailure(head + why);
    }
    *failedAt = outcome == kSent ? 0 : at;
    return outcome;
}

bool Guide::sendOrStop(const char* what, const std::vector<Request>& requests, size_t* failedAt) {
    const SendOutcome outcome = deliver(what, requests, failedAt);
    if (outcome == kSent) {
        return true;
    }
    stop_ = outcome == kRefused ? kStoppedRefused : kStoppedLink;
    clear(outcome == kRefused ? "request refused" : "link failed");
    return false;
}

void Guide::clear(const char* why) {
    if (sentAny_ || showing_) {
        std::string detail;
        cancelOk_ = output_.cancel(&detail);
        if (cancelOk_ && detail == nothingToCancel()) {
            // The refusal was written already.
        } else if (cancelOk_) {
            CARPLAY_LOG_INFO("kombi", "Ethernet cluster: guidance cancelled (%s)", why);
        } else {
            logFailure(std::string("cancel failed (") + why + "): " + detail);
        }
    }
    forget();
}

void Guide::yieldToFactory() {
    if (showing_ || sentAny_) {
        CARPLAY_LOG_INFO("kombi", "Ethernet cluster: the BMW navigation guides, the cluster is left to it");
    }
    forget();
}

void Guide::logFailure(const std::string& text) {
    if (text == lastFailure_) {
        return;
    }
    lastFailure_ = text;
    CARPLAY_LOG_WARN("kombi", "Ethernet cluster: %s", text.c_str());
}

void Guide::forget() {
    showing_ = false;
    shown_ = Maneuver();
    lastDistance_ = Maneuver();
    gap_.end();
    noDistance_.end();
    sentAny_ = false;
    rebuildNext_ = false;
    inPlaceOk_ = true;
}

}  // namespace kombi
}  // namespace platform
}  // namespace carplay
