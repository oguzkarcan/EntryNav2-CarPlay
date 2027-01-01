// EntryNav2-CarPlay iAP2 RouteGuidance (0x5201 / 0x5202) decoder implementation.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/iap2_route_guidance.hpp"

#include <stdio.h>

namespace carplay {
namespace iap2 {

namespace {

// RouteGuidanceUpdate (0x5201) parameters. 7..9 are the distance to the DESTINATION; the distance to
// the next maneuver is 10..12. 13 is the list of maneuvers shown now (the first is the current one),
// 15 is only a flag (guidance visible in the phone's app). See docs/IAP2.md section 5.5.
static const uint16_t kRgState = 1U;
static const uint16_t kRgCurrentRoad = 3U;
static const uint16_t kRgDistanceRemaining = 7U;
static const uint16_t kRgNextDistance = 10U;
static const uint16_t kRgNextDistanceText = 11U;
static const uint16_t kRgNextDistanceUnits = 12U;
static const uint16_t kRgManeuverList = 13U;
static const uint16_t kRgSource = 19U;  // the name of the app that guides

// RouteGuidanceManeuverUpdate (0x5202) geometry. The phone sends the exit angle for roundabouts; an
// angle of 1000 means "none".
static const uint16_t kRmDrivingSide = 8U;   // 0 right-hand traffic, 1 left-hand
static const uint16_t kRmJunctionType = 9U;  // 0 intersection, 1 roundabout
static const uint16_t kRmJunctionAngles = 10U;
static const uint16_t kRmExitAngle = 11U;

static const uint8_t kTypeExitRoundabout = 7U;
static const uint8_t kTypeStartRoute = 11U;
static const uint8_t kTypeUTurnAtRoundabout = 19U;
static const uint8_t kTypeRoundaboutExit1 = 28U;
static const uint8_t kTypeRoundaboutExit19 = 46U;
static const uint32_t kAtStartMeters = 30U;
static const size_t kMaxManeuvers = 128U;

// The phone rounds the distance to the destination: to 100 m below 10 km, to 1 km from there on.
static const uint32_t kCoarseTotalMeters = 10000U;
static const uint32_t kCoarseMinStepMeters = 5000U;

static const int64_t kSilenceAskMs = 15000;
static const int64_t kSilenceHideMs = 45000;
static const int64_t kSilenceLaterAskMs = 120000;

void formatMeters(uint32_t meters, bool imperial, std::string& text, std::string& unit) {
    char buf[32];
    if (imperial && meters < 161U) {
        snprintf(buf, sizeof(buf), "%u", static_cast<unsigned>((meters * 3281U + 500U) / 1000U));
        unit = "ft";
    } else if (!imperial && meters < 1000U) {
        snprintf(buf, sizeof(buf), "%u", static_cast<unsigned>(meters));
        unit = "m";
    } else {
        const unsigned per_tenth = imperial ? 161U : 100U;
        const unsigned tenths = static_cast<unsigned>(meters / per_tenth) +
                                ((meters % per_tenth) >= (per_tenth + 1U) / 2U ? 1U : 0U);
        snprintf(buf, sizeof(buf), "%u.%u", tenths / 10U, tenths % 10U);
        unit = imperial ? "mi" : "km";
    }
    text = buf;
}

bool isImperial(bool has_units, uint8_t units) {
    return has_units && (units == 1U || units == 3U || units == 4U);
}

bool snapshotsEqual(const RouteGuidanceSnapshot& a, const RouteGuidanceSnapshot& b) {
    return a.active == b.active &&
           a.route_state == b.route_state &&
           a.active_maneuver_index == b.active_maneuver_index &&
           a.maneuver_known == b.maneuver_known &&
           a.direction == b.direction &&
           a.roundabout == b.roundabout &&
           a.distance == b.distance &&
           a.unit == b.unit &&
           a.street == b.street;
}

}  // namespace

KombiDirection mapIap2ManeuverType(uint8_t t, bool left_traffic) {
    switch (t) {
        case 1U:   // LeftTurn
            return kKombiDirLeft;
        case 2U:   // RightTurn
            return kKombiDirRight;
        case 20U:  // LeftTurnAtEnd
            return kKombiDirLeftAtEnd;
        case 21U:  // RightTurnAtEnd
            return kKombiDirRightAtEnd;
        case 22U:  // HighwayOffRampLeft
            return kKombiDirExitLeft;
        case 23U:  // HighwayOffRampRight
            return kKombiDirExitRight;
        case 0U:   // NoTurn
        case 3U:   // StraightAhead
        case 5U:   // FollowRoad
        case 11U:  // StartRoute
        case 51U:  // ChangeHighway
            return kKombiDirStraight;
        case 9U:   // OnRamp
            return left_traffic ? kKombiDirMergeFromLeft : kKombiDirMergeFromRight;
        case 15U:  // EnterFerry
        case 16U:  // ExitFerry
        case 17U:  // ChangeFerry
            return kKombiDirFerry;
        case 4U:   // UTurn
        case 18U:  // StartRouteWithUTurn
        case 26U:  // UTurnWhenPossible
            return left_traffic ? kKombiDirUTurnRight : kKombiDirUTurnLeft;
        case 6U:   // EnterRoundabout
        case 7U:   // ExitRoundabout
        case 19U:  // UTurnAtRoundabout
            return kKombiDirRoundabout;
        case 8U:   // OffRamp
            return left_traffic ? kKombiDirExitLeft : kKombiDirExitRight;
        case 10U:  // ArriveEndOfNav
        case 12U:  // ArriveAtDest
        case 27U:  // ArriveEndOfDirections
            return kKombiDirDestination;
        case 24U:  // ArriveAtDestLeft
            return kKombiDirDestinationLeft;
        case 25U:  // ArriveAtDestRight
            return kKombiDirDestinationRight;
        case 13U:  // KeepLeft
        case 52U:  // ChangeHighwayLeft
            return kKombiDirKeepLeft;
        case 14U:  // KeepRight
        case 53U:  // ChangeHighwayRight
            return kKombiDirKeepRight;
        case 49U:  // SlightLeftTurn
            return kKombiDirSlightLeft;
        case 50U:  // SlightRightTurn
            return kKombiDirSlightRight;
        case 47U:  // SharpLeftTurn
            return kKombiDirSharpLeft;
        case 48U:  // SharpRightTurn
            return kKombiDirSharpRight;
        default:
            if (t >= kTypeRoundaboutExit1 && t <= kTypeRoundaboutExit19) {
                return kKombiDirRoundabout;
            }
            return kKombiDirNone;
    }
}

KombiRoundabout makeKombiRoundabout(uint8_t t, bool left_traffic, bool has_exit_angle,
                                    int16_t exit_angle) {
    KombiRoundabout r;
    if (mapIap2ManeuverType(t) != kKombiDirRoundabout) {
        return r;
    }
    r.left_traffic = left_traffic;
    if (t >= kTypeRoundaboutExit1 && t <= kTypeRoundaboutExit19) {
        r.exit_number = static_cast<uint8_t>(t - kTypeRoundaboutExit1 + 1U);
    }
    if (has_exit_angle && exit_angle >= -180 && exit_angle <= 180) {
        r.has_exit_angle = true;
        r.exit_angle = exit_angle;
        return r;
    }
    // No angle: the usual four-road junction, counted in the direction of travel. A higher exit than
    // the fourth is drawn as the last one before the way back; its number is in the picture.
    int right_hand = 0;
    if (t == kTypeUTurnAtRoundabout) {
        right_hand = -180;
    } else if (t == kTypeExitRoundabout) {
        right_hand = 45;
    } else if (r.exit_number == 0U) {
        return r;  // entering, exit not known yet
    } else if (r.exit_number <= 3U) {
        right_hand = 180 - 90 * static_cast<int>(r.exit_number);
    } else {
        right_hand = -135;
    }
    r.has_exit_angle = true;
    r.exit_angle = static_cast<int16_t>(left_traffic ? -right_hand : right_hand);
    return r;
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
      has_next_index_(false),
      next_index_(0U),
      current_road_(),
      source_(),
      distance_str_(),
      distance_raw_(0U),
      has_distance_raw_(false),
      distance_units_(0U),
      has_distance_units_(false),
      total_m_(0U),
      has_total_(false),
      step_base_m_(0U),
      has_step_base_(false),
      step_index_(0U),
      maneuvers_(),
      current_() {}

void RouteGuidanceTracker::reset() {
    framer_.reset();
    route_active_ = false;
    route_state_ = 0U;
    has_active_index_ = false;
    active_index_ = 0U;
    has_next_index_ = false;
    next_index_ = 0U;
    current_road_.clear();
    source_.clear();
    distance_str_.clear();
    distance_raw_ = 0U;
    has_distance_raw_ = false;
    distance_units_ = 0U;
    has_distance_units_ = false;
    total_m_ = 0U;
    has_total_ = false;
    step_base_m_ = 0U;
    has_step_base_ = false;
    step_index_ = 0U;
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
    // Updates are partial: a parameter that is absent keeps its last value.
    uint8_t st = 0U;
    if (params.readU8(kRgState, st)) {
        route_state_ = st;
        // 0 none, 1 set, 2 arrived, 3 loading, 4 locating, 5 rerouting, 6 proceed to route.
        // The phone also sends 0, 3 and 4 for a moment within a route and sends each maneuver only
        // once, so the maneuvers stay: a new route overwrites them by index.
        route_active_ = (st == 1U || st == 2U || st == 5U || st == 6U);
    }
    std::string road;
    if (params.readString(kRgCurrentRoad, road)) {
        current_road_ = road;
    }
    uint32_t total = 0U;
    if (params.readU32(kRgDistanceRemaining, total)) {
        total_m_ = total;
        has_total_ = true;
    } else if (!route_active_) {
        has_total_ = false;  // it belongs to the route that ended
    }
    uint32_t dist_raw = 0U;
    if (params.readU32(kRgNextDistance, dist_raw)) {
        distance_raw_ = dist_raw;
        has_distance_raw_ = true;
    }
    std::string dist_str;
    if (params.readString(kRgNextDistanceText, dist_str)) {
        distance_str_ = dist_str;
    }
    uint8_t units = 0U;
    if (params.readU8(kRgNextDistanceUnits, units)) {
        distance_units_ = units;
        has_distance_units_ = true;
    }
    std::string source;
    if (params.readString(kRgSource, source) && !source.empty()) {
        source_ = source;  // Google Maps gives it only as a route begins, Apple Maps with every message
    }
    std::vector<uint16_t> idx_list;
    if (params.readU16List(kRgManeuverList, idx_list) && !idx_list.empty() &&
        idx_list[0] != 0xFFFFU) {
        active_index_ = idx_list[0];
        has_active_index_ = true;
        has_next_index_ = idx_list.size() > 1U && idx_list[1] != 0xFFFFU;
        next_index_ = has_next_index_ ? idx_list[1] : 0U;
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
        uint8_t side = 0U;
        const bool left_traffic = params.readU8(kRmDrivingSide, side) && side == 1U;
        int16_t angle = 0;
        const bool has_angle = params.readI16(kRmExitAngle, angle);
        m.direction = mapIap2ManeuverType(m.iap2_maneuver_type, left_traffic);
        m.roundabout = makeKombiRoundabout(m.iap2_maneuver_type, left_traffic, has_angle, angle);
    }
    params.readString(4U, m.after_road_name);
    m.has_step_meters = params.readU32(5U, m.step_meters);
    params.readString(6U, m.distance_text);
    if (params.readU8(7U, m.distance_units)) {
        m.has_distance_units = true;
    }
    // Bound stored maneuvers to avoid unbounded growth on long routes: drop one already passed, else
    // the farthest ahead, never the current one (the phone does not send it again).
    if (maneuvers_.size() >= kMaxManeuvers && maneuvers_.find(idx) == maneuvers_.end()) {
        if (has_active_index_ && maneuvers_.begin()->first < active_index_) {
            maneuvers_.erase(maneuvers_.begin());
        } else {
            std::map<uint16_t, RouteGuidanceManeuver>::iterator last = maneuvers_.end();
            --last;
            if (idx > last->first) {
                return false;
            }
            maneuvers_.erase(last);
        }
    }
    maneuvers_[idx] = m;
    return true;
}

const RouteGuidanceManeuver* RouteGuidanceTracker::findManeuver(uint16_t index) const {
    const std::map<uint16_t, RouteGuidanceManeuver>::const_iterator it = maneuvers_.find(index);
    return it != maneuvers_.end() ? &it->second : NULL;
}

void RouteGuidanceTracker::stepDistance(const RouteGuidanceManeuver& turn, std::string& text,
                                        std::string& unit) {
    if (has_total_ && (!has_step_base_ || step_index_ != turn.index || total_m_ > step_base_m_)) {
        step_base_m_ = total_m_;
        step_index_ = turn.index;
        has_step_base_ = true;
    }
    const bool measured = turn.has_step_meters && has_total_;
    if (measured && step_base_m_ >= kCoarseTotalMeters && turn.step_meters < kCoarseMinStepMeters) {
        return;  // the way driven is not known well enough: no distance instead of a wrong one
    }
    const uint32_t driven = measured ? step_base_m_ - total_m_ : 0U;
    if (driven > 0U) {
        if (driven < turn.step_meters) {
            formatMeters(turn.step_meters - driven,
                         isImperial(turn.has_distance_units, turn.distance_units), text, unit);
        }
        return;
    }
    if (!turn.distance_text.empty()) {
        text = turn.distance_text;
        if (turn.has_distance_units) {
            unit = iap2DistanceUnitText(turn.distance_units);
        }
    } else if (turn.has_step_meters) {
        formatMeters(turn.step_meters, isImperial(has_distance_units_, distance_units_), text, unit);
    }
}

void RouteGuidanceTracker::rebuildSnapshot() {
    RouteGuidanceSnapshot next;
    next.active = route_active_;
    next.route_state = route_state_;
    next.active_maneuver_index = active_index_;
    next.source = source_;
    if (!route_active_) {
        has_step_base_ = false;
        current_ = next;
        return;
    }

    const RouteGuidanceManeuver* active_m = NULL;
    if (has_active_index_) {
        active_m = findManeuver(active_index_);
    } else if (!maneuvers_.empty()) {
        active_m = &maneuvers_.begin()->second;  // no list yet
        next.active_maneuver_index = active_m->index;
    }

    // After a route starts the list is [start marker, first turn]: at the marker, show the turn. Its
    // distance is the length of the step from the marker to it, less the way driven since.
    bool from_step = false;
    if (active_m != NULL && active_m->iap2_maneuver_type == kTypeStartRoute && has_next_index_ &&
        (!has_distance_raw_ || distance_raw_ <= kAtStartMeters)) {
        const RouteGuidanceManeuver* turn = findManeuver(next_index_);
        if (turn != NULL && turn->iap2_maneuver_type != kTypeStartRoute) {
            active_m = turn;
            next.active_maneuver_index = next_index_;
            from_step = turn->has_step_meters || !turn->distance_text.empty();
        }
    }
    next.maneuver_known = active_m != NULL;

    if (active_m != NULL) {
        next.direction = active_m->direction;
        next.roundabout = active_m->roundabout;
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

    if (!from_step && !distance_str_.empty()) {
        next.distance = distance_str_;
        if (has_distance_units_) {
            next.unit = iap2DistanceUnitText(distance_units_);
        }
    } else if (!from_step && has_distance_raw_) {
        formatMeters(distance_raw_, isImperial(has_distance_units_, distance_units_), next.distance,
                     next.unit);
    } else if (active_m != NULL) {
        stepDistance(*active_m, next.distance, next.unit);
    }

    current_ = next;
}

std::string RouteGuidanceTracker::describeFrame(const Frame& frame) {
    ParameterList params;
    std::string err;
    char buf[64];
    if (!ParameterList::decode(frame.payload, params, &err)) {
        snprintf(buf, sizeof(buf), "0x%04x undecodable (%u bytes): ",
                 static_cast<unsigned>(frame.message_id),
                 static_cast<unsigned>(frame.payload.size()));
        return std::string(buf) + err;
    }
    snprintf(buf, sizeof(buf), "0x%04x params=", static_cast<unsigned>(frame.message_id));
    std::string out(buf);
    const std::vector<Parameter>& items = params.items();
    for (size_t i = 0U; i < items.size() && i < 32U; ++i) {
        snprintf(buf, sizeof(buf), "%s%u", i == 0U ? "" : ",", static_cast<unsigned>(items[i].id));
        out += buf;
    }
    uint8_t u8 = 0U;
    uint16_t u16 = 0U;
    uint32_t u32 = 0U;
    if (frame.message_id == msg::kRouteGuidanceManeuverUpdate) {
        if (params.readU16(1U, u16)) {
            snprintf(buf, sizeof(buf), " index=%u", static_cast<unsigned>(u16));
            out += buf;
        }
        if (params.readU8(3U, u8)) {
            snprintf(buf, sizeof(buf), " type=%u", static_cast<unsigned>(u8));
            out += buf;
        }
        if (params.readU32(5U, u32)) {
            snprintf(buf, sizeof(buf), " step=%um", static_cast<unsigned>(u32));
            out += buf;
        }
        if (params.readU8(kRmDrivingSide, u8)) {
            snprintf(buf, sizeof(buf), " side=%u", static_cast<unsigned>(u8));
            out += buf;
        }
        if (params.readU8(kRmJunctionType, u8)) {
            snprintf(buf, sizeof(buf), " junction=%u", static_cast<unsigned>(u8));
            out += buf;
        }
        int16_t angle = 0;
        if (params.readI16(kRmExitAngle, angle)) {
            snprintf(buf, sizeof(buf), " exit_angle=%d", static_cast<int>(angle));
            out += buf;
        } else if (params.findFirst(kRmExitAngle) != NULL) {
            out += " exit_angle=?";
        }
        std::vector<uint16_t> roads;
        if (params.readU16List(kRmJunctionAngles, roads)) {
            out += " roads=";
            for (size_t i = 0U; i < roads.size() && i < 8U; ++i) {
                snprintf(buf, sizeof(buf), "%s%d", i == 0U ? "" : ",",
                         static_cast<int>(static_cast<int16_t>(roads[i])));
                out += buf;
            }
        }
        return out;
    }
    if (params.readU8(kRgState, u8)) {
        snprintf(buf, sizeof(buf), " state=%u", static_cast<unsigned>(u8));
        out += buf;
    }
    if (params.readU32(kRgNextDistance, u32)) {
        snprintf(buf, sizeof(buf), " next=%um", static_cast<unsigned>(u32));
        out += buf;
    }
    if (params.readU32(kRgDistanceRemaining, u32)) {
        snprintf(buf, sizeof(buf), " total=%um", static_cast<unsigned>(u32));
        out += buf;
    }
    std::vector<uint16_t> list;
    if (params.readU16List(kRgManeuverList, list)) {
        out += " list=";
        for (size_t i = 0U; i < list.size() && i < 4U; ++i) {
            snprintf(buf, sizeof(buf), "%s%u", i == 0U ? "" : ",", static_cast<unsigned>(list[i]));
            out += buf;
        }
    }
    std::string source;
    if (params.readString(kRgSource, source)) {
        out += " by=" + (source.empty() ? std::string("-") : source.substr(0U, 32U));
    }
    return out;
}

GuidanceWatchdog::GuidanceWatchdog() : last_ms_(-1), next_ask_ms_(-1), hidden_(false) {}

void GuidanceWatchdog::reset() {
    last_ms_ = -1;
    next_ask_ms_ = -1;
    hidden_ = false;
}

bool GuidanceWatchdog::onMessage(int64_t now_ms, bool guidance) {
    last_ms_ = now_ms;
    if (hidden_ && !guidance) {
        return false;  // the link is back, but what it said about the route is still old
    }
    next_ask_ms_ = -1;
    const bool redraw = hidden_;
    hidden_ = false;
    return redraw;
}

GuidanceWatchdog::Action GuidanceWatchdog::step(int64_t now_ms, bool active) {
    if (!active || last_ms_ < 0) {
        next_ask_ms_ = -1;
        return kNothing;
    }
    if (!hidden_ && now_ms - last_ms_ >= kSilenceHideMs) {
        hidden_ = true;
        next_ask_ms_ = now_ms + kSilenceLaterAskMs;
        return kHide;
    }
    if (next_ask_ms_ < 0) {
        next_ask_ms_ = last_ms_ + kSilenceAskMs;
    }
    if (now_ms < next_ask_ms_) {
        return kNothing;
    }
    next_ask_ms_ = now_ms + (hidden_ ? kSilenceLaterAskMs : kSilenceAskMs);
    return kAskAgain;
}

}  // namespace iap2
}  // namespace carplay
