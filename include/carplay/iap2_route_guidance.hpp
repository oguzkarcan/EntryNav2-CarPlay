// EntryNav2-CarPlay iAP2 RouteGuidance (0x5201 / 0x5202) decoder for cluster turn-by-turn.
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef CARPLAY_IAP2_ROUTE_GUIDANCE_HPP
#define CARPLAY_IAP2_ROUTE_GUIDANCE_HPP

#include <stddef.h>
#include <stdint.h>

#include <map>
#include <string>

#include "carplay/iap2_wire.hpp"

namespace carplay {
namespace iap2 {

enum KombiDirection {
    kKombiDirNone = 0,
    kKombiDirStraight = 1,
    kKombiDirSlightLeft = 2,
    kKombiDirLeft = 3,
    kKombiDirSharpLeft = 4,
    kKombiDirSlightRight = 5,
    kKombiDirRight = 6,
    kKombiDirSharpRight = 7,
    kKombiDirUTurnLeft = 8,
    kKombiDirUTurnRight = 9,
    kKombiDirRoundabout = 10,
    kKombiDirDestination = 11,
    kKombiDirKeepLeft = 12,
    kKombiDirKeepRight = 13,
    kKombiDirExitLeft = 14,
    kKombiDirExitRight = 15,
    kKombiDirMergeFromLeft = 16,
    kKombiDirMergeFromRight = 17,
    kKombiDirLeftAtEnd = 18,
    kKombiDirRightAtEnd = 19,
    kKombiDirDestinationLeft = 20,
    kKombiDirDestinationRight = 21,
    kKombiDirFerry = 22
};

/// What the picture of a roundabout needs besides kKombiDirRoundabout; default values otherwise.
struct KombiRoundabout {
    bool left_traffic;    ///< Left-hand traffic: the roundabout runs clockwise.
    uint8_t exit_number;  ///< 1..19; 0 when the phone names no number.
    bool has_exit_angle;
    int16_t exit_angle;   ///< Degrees -180..180: 0 straight on, positive to the right.

    KombiRoundabout() : left_traffic(false), exit_number(0U), has_exit_angle(false), exit_angle(0) {}
    bool operator==(const KombiRoundabout& o) const {
        return left_traffic == o.left_traffic && exit_number == o.exit_number &&
               has_exit_angle == o.has_exit_angle && exit_angle == o.exit_angle;
    }
    bool operator!=(const KombiRoundabout& o) const { return !(*this == o); }
};

struct RouteGuidanceManeuver {
    uint16_t index;
    uint8_t iap2_maneuver_type;
    KombiDirection direction;
    KombiRoundabout roundabout;
    std::string after_road_name;
    std::string description;
    uint32_t step_meters;       ///< Length of the step that ends at this maneuver (parameter 5).
    bool has_step_meters;
    std::string distance_text;  ///< The same step length as text (parameter 6).
    uint8_t distance_units;
    bool has_distance_units;

    RouteGuidanceManeuver()
        : index(0U),
          iap2_maneuver_type(0U),
          direction(kKombiDirNone),
          roundabout(),
          after_road_name(),
          description(),
          step_meters(0U),
          has_step_meters(false),
          distance_text(),
          distance_units(0U),
          has_distance_units(false) {}
};

struct RouteGuidanceSnapshot {
    bool active;
    uint8_t route_state;
    uint16_t active_maneuver_index;
    bool maneuver_known;  ///< False while 0x5201 names a maneuver whose 0x5202 has not arrived.
    KombiDirection direction;
    KombiRoundabout roundabout;
    std::string distance;
    std::string unit;
    std::string street;
    std::string source;  ///< The app that guides, as the phone names it; empty: not told. No change by itself.

    RouteGuidanceSnapshot()
        : active(false),
          route_state(0U),
          active_maneuver_index(0U),
          maneuver_known(false),
          direction(kKombiDirNone),
          roundabout(),
          distance(),
          unit(),
          street(),
          source() {}
};

/// Maps Apple iAP2 RouteGuidance maneuver type enum (0..53) to KombiDirection.
/// The traffic side decides where an unsided ramp, merge or U-turn goes.
KombiDirection mapIap2ManeuverType(uint8_t iap2_type, bool left_traffic = false);

/// Roundabout picture data of a maneuver: the exit number comes from its type (28..46), the angle and
/// the traffic side from 0x5202. Default values for a type that is not drawn as a roundabout.
KombiRoundabout makeKombiRoundabout(uint8_t iap2_type, bool left_traffic, bool has_exit_angle,
                                    int16_t exit_angle);

/// Maps Apple iAP2 distance display units enum (0=km, 1=mi, 2=m, 3=yd, 4=ft) to short label.
const char* iap2DistanceUnitText(uint8_t unit_code);

/// Stateful tracker combining iAP2 RouteGuidanceUpdate (0x5201) and
/// RouteGuidanceManeuverUpdate (0x5202) control messages into a single cluster view.
class RouteGuidanceTracker {
public:
    RouteGuidanceTracker();

    void reset();

    /// Feeds an inbound iAP2 control frame (`0x5201`, `0x5202`, or `0x5203`).
    /// Returns true if the active guidance snapshot changed.
    bool feedFrame(const Frame& frame);

    /// Feeds raw iAP2 Control Session Message (0x4040-framed) bytes from AirPlay type-130
    /// or USB iAP2 streams. Returns true if the active guidance snapshot changed.
    bool feedCsmBytes(const uint8_t* data, size_t len);

    const RouteGuidanceSnapshot& snapshot() const { return current_; }
    bool active() const { return current_.active; }

    /// One line for the log about a 0x5201 / 0x5202 frame: the parameter ids present and the values
    /// that drive the cluster. No names, texts or arrival times.
    static std::string describeFrame(const Frame& frame);

private:
    bool handleGuidanceUpdate(const ParameterList& params);
    bool handleManeuverUpdate(const ParameterList& params);
    void rebuildSnapshot();
    /// The distance to `turn` while the phone sends only the length of the step that ends there.
    void stepDistance(const RouteGuidanceManeuver& turn, std::string& text, std::string& unit);
    const RouteGuidanceManeuver* findManeuver(uint16_t index) const;

    CsmFramer framer_;
    bool route_active_;
    uint8_t route_state_;
    bool has_active_index_;
    uint16_t active_index_;
    bool has_next_index_;
    uint16_t next_index_;
    std::string current_road_;
    std::string source_;
    std::string distance_str_;
    uint32_t distance_raw_;
    bool has_distance_raw_;
    uint8_t distance_units_;
    bool has_distance_units_;
    uint32_t total_m_;        // distance to the destination
    bool has_total_;
    uint32_t step_base_m_;    // total_m_ when the step in step_index_ was first shown
    bool has_step_base_;
    uint16_t step_index_;
    std::map<uint16_t, RouteGuidanceManeuver> maneuvers_;
    RouteGuidanceSnapshot current_;
};

/// Notices that the phone went silent while a route is shown: the cluster would keep the last arrow
/// and distance for good. Any iAP2 message counts as a sign of life, not only route guidance: a phone
/// may have nothing new to say about the route.
class GuidanceWatchdog {
public:
    enum Action {
        kNothing,
        kAskAgain,  ///< Subscribe to route guidance again.
        kHide       ///< Take the old guidance off the cluster (and ask again).
    };

    GuidanceWatchdog();

    void reset();

    /// A message arrived. Returns true if the guidance was hidden and has to be drawn again.
    bool onMessage(int64_t now_ms, bool guidance);

    /// Call regularly; `active` is whether a route is being shown.
    Action step(int64_t now_ms, bool active);

    bool hidden() const { return hidden_; }

private:
    int64_t last_ms_;
    int64_t next_ask_ms_;
    bool hidden_;
};

}  // namespace iap2
}  // namespace carplay

#endif  // CARPLAY_IAP2_ROUTE_GUIDANCE_HPP
