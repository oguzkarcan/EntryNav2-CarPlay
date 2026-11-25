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
    kKombiDirDestination = 11
};

struct RouteGuidanceManeuver {
    uint16_t index;
    uint8_t iap2_maneuver_type;
    KombiDirection direction;
    std::string after_road_name;
    std::string description;
    std::string distance_text;
    uint8_t distance_units;
    bool has_distance_units;

    RouteGuidanceManeuver()
        : index(0U),
          iap2_maneuver_type(0U),
          direction(kKombiDirNone),
          after_road_name(),
          description(),
          distance_text(),
          distance_units(0U),
          has_distance_units(false) {}
};

struct RouteGuidanceSnapshot {
    bool active;
    uint8_t route_state;
    uint16_t active_maneuver_index;
    KombiDirection direction;
    std::string distance;
    std::string unit;
    std::string street;

    RouteGuidanceSnapshot()
        : active(false),
          route_state(0U),
          active_maneuver_index(0U),
          direction(kKombiDirNone),
          distance(),
          unit(),
          street() {}
};

/// Maps Apple iAP2 RouteGuidance maneuver type enum (0..53) to KombiDirection.
KombiDirection mapIap2ManeuverType(uint8_t iap2_type);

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

private:
    bool handleGuidanceUpdate(const ParameterList& params);
    bool handleManeuverUpdate(const ParameterList& params);
    void rebuildSnapshot();

    CsmFramer framer_;
    bool route_active_;
    uint8_t route_state_;
    bool has_active_index_;
    uint16_t active_index_;
    std::string current_road_;
    std::string distance_str_;
    uint32_t distance_raw_;
    bool has_distance_raw_;
    uint8_t distance_units_;
    bool has_distance_units_;
    std::map<uint16_t, RouteGuidanceManeuver> maneuvers_;
    RouteGuidanceSnapshot current_;
};

}  // namespace iap2
}  // namespace carplay

#endif  // CARPLAY_IAP2_ROUTE_GUIDANCE_HPP
