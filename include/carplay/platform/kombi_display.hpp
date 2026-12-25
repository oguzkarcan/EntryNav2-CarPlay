// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_display.hpp and platform/kombi_phone.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// What the Ethernet cluster shows for the iPhone's next maneuver: direction, distance and unit, roundabout exit. No I/O.

// The cluster's values come from BMW.IC.Guidance. Checked on the car by the source project: the directions LEFT 6,
// RIGHT 7 and the flag 10, the lane arrows STRAIGHT 1, HALF_LEFT 2, LEFT 6 and RIGHT 7, the unit bytes 0 km, 1 mi, 3 m,
// 4 yd and 5 ft. The other values follow the names of the cluster's enums.
#ifndef CARPLAY_PLATFORM_KOMBI_DISPLAY_HPP
#define CARPLAY_PLATFORM_KOMBI_DISPLAY_HPP

#include <stddef.h>
#include <stdint.h>

#include <string>

#include "carplay/iap2_route_guidance.hpp"

namespace carplay {
namespace platform {
namespace kombi {

// The cluster's maneuver directions.
enum Direction {
    kNoDirection = 0,  // not the cluster's: nothing to show
    kStraightOn = 1,
    kHalfLeft = 2,
    kHalfRight = 3,
    kTightLeft = 4,
    kTightRight = 5,
    kLeft = 6,
    kRight = 7,
    kUTurnLeft = 8,
    kUTurnRight = 9,
    kDestination = 10,
    kRoundaboutClockwise = 14,
    kRoundaboutCounterClockwise = 15,
    kHighwayInLeft = 25,
    kHighwayInRight = 26,
    kHighwayOutLeft = 28,
    kHighwayOutRight = 29
};

// The unit byte after the cluster's distance text.
enum ClusterUnit {
    kNoClusterUnit = -1,  // keep the template's byte
    kClusterKilometres = 0,
    kClusterMiles = 1,
    kClusterMetres = 3,
    kClusterYards = 4,
    kClusterFeet = 5
};

// The farthest distance to a maneuver taken from the phone, in metres (100 000 km). A farther one, a negative one or
// one that is no number at all is no distance: never passed on to the cluster.
const int64_t kFarthestMetres = 100000000;

// The next maneuver, as the phone names it but for the direction.
struct Maneuver {
    int direction;  // Direction
    std::string road;
    int roundaboutExit;  // 1 to 19; 0: none named, or no roundabout
    bool hasExitAngle;
    int exitAngle;
    std::string distanceText;  // the phone's display value: "0.3", "600"; "" when it sent none
    int distanceUnit;          // ClusterUnit

    Maneuver();
    // Same direction, road and roundabout exit: the same turn, whatever its distance.
    bool sameTurn(const Maneuver& other) const;
    bool sameDistance(const Maneuver& other) const;
};

// The cluster's direction for each iap2::KombiDirection (table in kombi_display.cpp); kNoDirection for kKombiDirNone
// and for a value that is not in the enum.
int clusterDirection(iap2::KombiDirection direction, bool leftTraffic);
// The snapshot's maneuver in the cluster's terms. False when there is none to show.
bool maneuverFromSnapshot(const iap2::RouteGuidanceSnapshot& snap, Maneuver& out);

// "km", "mi", "m", "yd" or "ft" (iap2::iap2DistanceUnitText).
int clusterUnit(const std::string& unitText);
const char* clusterUnitName(int unit);  // for the log

// The roundabout exit as the road line starts with it: "Exit 2". carplayd does not know iDrive's language; the source
// project writes English too while it does not.
std::string exitLabel(int exit);

// Metres to the maneuver: its display text read in its unit.
bool metresToManeuver(const Maneuver& m, double& metres);

// A distance text of at most maxChars characters with a cluster unit ("0.5 mi", "450 ft", "1.2 km", "300 m"): the
// phone's text when it fits, else rewritten from the metres in the phone's unit system; "-" when the distance is
// unknown.
void shortDistance(const Maneuver& m, size_t maxChars, std::string& text, int& unit);

// UTF-8 helpers: the first maxChars code points (never half a character), and the number of code points.
std::string utf8Prefix(const std::string& s, size_t maxChars);
size_t utf8Length(const std::string& s);

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
