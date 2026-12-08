// EntryNav2-CarPlay iAP2 RouteGuidance (0x5201 / 0x5202) decoder implementation.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/iap2_route_guidance.hpp"

#include <stdio.h>

namespace carplay {
namespace iap2 {

namespace {

std::string formatU32(uint32_t v) {
    char buf[24];
    snprintf(buf, sizeof(buf), "%u", static_cast<unsigned>(v));
    return std::string(buf);
}

bool snapshotsEqual(const RouteGuidanceSnapshot& a, const RouteGuidanceSnapshot& b) {
    return a.active == b.active &&
           a.route_state == b.route_state &&
           a.active_maneuver_index == b.active_maneuver_index &&
           a.direction == b.direction &&
           a.distance == b.distance &&
           a.unit == b.unit &&
           a.street == b.street;
}

}  // namespace

KombiDirection mapIap2ManeuverType(uint8_t t) {
    switch (t) {
        case 0U:   // NoTurn
            return kKombiDirNone;
        case 1U:   // LeftTurn
        case 20U:  // LeftTurnAtEnd
        case 22U:  // HighwayOffRampLeft
            return kKombiDirLeft;
        case 2U:   // RightTurn
        case 21U:  // RightTurnAtEnd
        case 23U:  // HighwayOffRampRight
            return kKombiDirRight;
        case 3U:   // StraightAhead
        case 5U:   // FollowRoad
        case 9U:   // OnRamp
        case 11U:  // StartRoute
        case 51U:  // ChangeHighway
            return kKombiDirStraight;
        case 4U:   // UTurn
        case 18U:  // StartRouteWithUTurn
        case 19U:  // UTurnAtRoundabout
        case 26U:  // UTurnWhenPossible
            return kKombiDirUTurnLeft;
        case 6U:   // EnterRoundabout
        case 7U:   // ExitRoundabout
            return kKombiDirRoundabout;
        case 8U:   // OffRamp
            return kKombiDirSlightRight;
        case 10U:  // ArriveEndOfNav
        case 12U:  // ArriveAtDest
        case 24U:  // ArriveAtDestLeft
        case 25U:  // ArriveAtDestRight
        case 27U:  // ArriveEndOfDirections
            return kKombiDirDestination;
        case 13U:  // KeepLeft
        case 49U:  // SlightLeftTurn
        case 52U:  // ChangeHighwayLeft
            return kKombiDirSlightLeft;
        case 14U:  // KeepRight
        case 50U:  // SlightRightTurn
        case 53U:  // ChangeHighwayRight
            return kKombiDirSlightRight;
        case 47U:  // SharpLeftTurn
            return kKombiDirSharpLeft;
        case 48U:  // SharpRightTurn
            return kKombiDirSharpRight;
        default:
            if (t >= 28U && t <= 46U) {
                return kKombiDirRoundabout;
            }
            return kKombiDirNone;
    }
}

const char* iap2DistanceUnitText(uint8_t unit_code) {
    switch (unit_code) {
        case 0U: return "km";
        case 1U: return "mi";
        case 2U: return "m";
        case 3U: return "yd";
        case 4U: return "ft";
        default: return "";
    }
}

RouteGuidanceTracker::RouteGuidanceTracker()
    : framer_(),
      route_active_(false),
      route_state_(0U),
      has_active_index_(false),
      active_index_(0U),
      current_road_(),
      distance_str_(),
      distance_raw_(0U),
      has_distance_raw_(false),
      distance_units_(0U),
      has_distance_units_(false),
      maneuvers_(),
      current_() {}

void RouteGuidanceTracker::reset() {
    framer_.reset();
    route_active_ = false;
    route_state_ = 0U;
    has_active_index_ = false;
    active_index_ = 0U;
    current_road_.clear();
    distance_str_.clear();
    distance_raw_ = 0U;
    has_distance_raw_ = false;
    distance_units_ = 0U;
    has_distance_units_ = false;
    maneuvers_.clear();
    current_ = RouteGuidanceSnapshot();
}

bool RouteGuidanceTracker::feedFrame(const Frame& frame) {
    const RouteGuidanceSnapshot prev = current_;
    bool touched = false;
    if (frame.message_id == msg::kRouteGuidanceUpdate) {
        ParameterList params;
        if (ParameterList::decode(frame.payload, params, NULL)) {
            touched = handleGuidanceUpdate(params);
        }
    } else if (frame.message_id == msg::kRouteGuidanceManeuverUpdate) {
        ParameterList params;
        if (ParameterList::decode(frame.payload, params, NULL)) {
            touched = handleManeuverUpdate(params);
        }
    } else if (frame.message_id == msg::kStopRouteGuidanceUpdates) {
        reset();
        touched = true;
    }
    if (!touched) {
        return false;
    }
    rebuildSnapshot();
    return !snapshotsEqual(prev, current_);
}

bool RouteGuidanceTracker::feedCsmBytes(const uint8_t* data, size_t len) {
    if (data == NULL || len == 0U) {
        return false;
    }
    std::vector<Frame> frames;
    if (!framer_.push(data, len, frames, NULL)) {
        framer_.reset();
        return false;
    }
    bool changed = false;
    for (size_t i = 0; i < frames.size(); ++i) {
        if (feedFrame(frames[i])) {
            changed = true;
        }
    }
    return changed;
}

bool RouteGuidanceTracker::handleGuidanceUpdate(const ParameterList& params) {
    uint8_t st = 0U;
    if (params.readU8(1U, st)) {
        route_state_ = st;
        // 1=RouteActive, 2=Arrived, 5=Rerouting, 6=ProceedToRoute
        route_active_ = (st == 1U || st == 2U || st == 6U);
        if (st == 0U) {
            maneuvers_.clear();
            has_active_index_ = false;
            distance_str_.clear();
            has_distance_raw_ = false;
            has_distance_units_ = false;
        }
    }
    std::string road;
    if (params.readString(3U, road)) {
        current_road_ = road;
    }
    uint32_t dist_raw = 0U;
    if (params.readU32(7U, dist_raw)) {
        distance_raw_ = dist_raw;
        has_distance_raw_ = true;
    }
    std::string dist_str;
    if (params.readString(8U, dist_str)) {
        distance_str_ = dist_str;
    }
    uint8_t units = 0U;
    if (params.readU8(9U, units)) {
        distance_units_ = units;
        has_distance_units_ = true;
    }
    std::vector<uint16_t> idx_list;
    if (params.readU16List(15U, idx_list) && !idx_list.empty() && idx_list[0] != 0xFFFFU) {
        active_index_ = idx_list[0];
        has_active_index_ = true;
    }
    return true;
}

bool RouteGuidanceTracker::handleManeuverUpdate(const ParameterList& params) {
    uint16_t idx = 0U;
    if (!params.readU16(1U, idx)) {
        return false;
    }
    RouteGuidanceManeuver m;
    m.index = idx;
    params.readString(2U, m.description);
    if (params.readU8(3U, m.iap2_maneuver_type)) {
        m.direction = mapIap2ManeuverType(m.iap2_maneuver_type);
    }
    params.readString(4U, m.after_road_name);
    params.readString(6U, m.distance_text);
    if (params.readU8(7U, m.distance_units)) {
        m.has_distance_units = true;
    }
    // Bound stored maneuvers to avoid unbounded growth on long routes.
    if (maneuvers_.size() >= 32U && maneuvers_.find(idx) == maneuvers_.end()) {
        maneuvers_.erase(maneuvers_.begin());
    }
    maneuvers_[idx] = m;
    if (!has_active_index_) {
        active_index_ = idx;
        has_active_index_ = true;
    }
    return true;
}

void RouteGuidanceTracker::rebuildSnapshot() {
    RouteGuidanceSnapshot next;
    next.active = route_active_;
    next.route_state = route_state_;
    next.active_maneuver_index = active_index_;
    if (!route_active_) {
        current_ = next;
        return;
    }

    const RouteGuidanceManeuver* active_m = NULL;
    if (has_active_index_) {
        std::map<uint16_t, RouteGuidanceManeuver>::const_iterator it = maneuvers_.find(active_index_);
        if (it != maneuvers_.end()) {
            active_m = &it->second;
        }
    }
    if (active_m == NULL && !maneuvers_.empty()) {
        active_m = &maneuvers_.begin()->second;
    }

    if (active_m != NULL) {
        next.direction = active_m->direction;
        if (!active_m->after_road_name.empty()) {
            next.street = active_m->after_road_name;
        } else if (!active_m->description.empty()) {
            next.street = active_m->description;
        } else {
            next.street = current_road_;
        }
    } else {
        next.street = current_road_;
    }

    if (!distance_str_.empty()) {
        next.distance = distance_str_;
    } else if (has_distance_raw_) {
        next.distance = formatU32(distance_raw_);
    } else if (active_m != NULL && !active_m->distance_text.empty()) {
        next.distance = active_m->distance_text;
    }

    if (has_distance_units_) {
        next.unit = iap2DistanceUnitText(distance_units_);
    } else if (active_m != NULL && active_m->has_distance_units) {
        next.unit = iap2DistanceUnitText(active_m->distance_units);
    }

    current_ = next;
}

}  // namespace iap2
}  // namespace carplay
