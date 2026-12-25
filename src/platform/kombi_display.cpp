// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_display.cpp and platform/kombi_phone.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The iPhone's maneuver in the cluster's terms: direction table, distance texts, roundabout exit.
#include "carplay/platform/kombi_display.hpp"

#include <stdio.h>
#include <stdlib.h>

namespace carplay {
namespace platform {
namespace kombi {

namespace {

const double kMetresPerMile = 1609.344;
const double kMetresPerYard = 0.9144;
const double kMetresPerFoot = 0.3048;
const double kFeetPerMetre = 3.28084;
const double kMilesShownAsTenth = 0.095;  // the least distance written "0.1" mi
const double kMetresShownAsKm = 999.5;    // the least distance written "1.0" km

std::string oneDecimal(double value) {
    char text[32];
    snprintf(text, sizeof(text), "%.1f", value);
    return text;
}

std::string whole(int64_t value) {
    char text[32];
    snprintf(text, sizeof(text), "%lld", static_cast<long long>(value));
    return text;
}

// value rounded down to a multiple of step, and at least `least`.
int64_t steppedDown(double value, int64_t step, int64_t least) {
    const int64_t rounded = static_cast<int64_t>(value / static_cast<double>(step)) * step;
    return rounded < least ? least : rounded;
}

// From 0 to kFarthestMetres; NaN fails both comparisons.
bool usableMetres(double metres) {
    return metres >= 0.0 && metres <= static_cast<double>(kFarthestMetres);
}

// Digits with their separators, as the phone writes a short distance ("0.3", "1,5", "600"): what is shown as sent.
bool plainNumber(const std::string& text) {
    bool digit = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c >= '0' && c <= '9') {
            digit = true;
        } else if (c != '.' && c != ',') {
            return false;
        }
    }
    return digit;
}

// The number in the phone's language: "1,5" and "1.5" are one and a half, "1,500" and "1.500" fifteen hundred (the
// phone writes at most two decimals). False when the text is anything else.
bool readNumber(const std::string& text, double& value) {
    if (!plainNumber(text)) {
        return false;
    }
    const size_t last = text.find_last_of(".,");
    const bool decimal = last != std::string::npos && text.size() - last - 1 != 3;
    std::string digits;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '.' && text[i] != ',') {
            digits += text[i];
        } else if (decimal && i == last) {
            digits += '.';
        }
    }
    value = strtod(digits.c_str(), NULL);
    return true;
}

// Metres in the unit system of `unit`: from 1 km one-decimal kilometres, below that metres (10 m steps under 100 m,
// then 50 m steps); from 0.1 mi one-decimal miles, below that yards or feet rounded down to 50.
void inUnitSystem(double metres, int unit, std::string& text, int& shownUnit) {
    if (unit == kClusterMetres || unit == kClusterKilometres) {
        if (metres >= kMetresShownAsKm) {
            text = oneDecimal(metres / 1000.0);
            shownUnit = kClusterKilometres;
        } else {
            text = whole(steppedDown(metres, metres < 100.0 ? 10 : 50, 10));
            shownUnit = kClusterMetres;
        }
        return;
    }
    const double miles = metres / kMetresPerMile;
    if (miles >= kMilesShownAsTenth) {
        text = oneDecimal(miles);
        shownUnit = kClusterMiles;
    } else if (unit == kClusterYards) {
        text = whole(steppedDown(metres / kMetresPerYard, 50, 50));
        shownUnit = kClusterYards;
    } else {
        text = whole(steppedDown(metres * kFeetPerMetre, 50, 50));
        shownUnit = kClusterFeet;
    }
}

}  // namespace

Maneuver::Maneuver()
    : direction(kNoDirection),
      road(),
      roundaboutExit(0),
      hasExitAngle(false),
      exitAngle(0),
      distanceText(),
      distanceUnit(kNoClusterUnit) {}

bool Maneuver::sameTurn(const Maneuver& other) const {
    return direction == other.direction && road == other.road && roundaboutExit == other.roundaboutExit &&
           hasExitAngle == other.hasExitAngle && exitAngle == other.exitAngle;
}

bool Maneuver::sameDistance(const Maneuver& other) const {
    return distanceText == other.distanceText && distanceUnit == other.distanceUnit;
}

// iap2::KombiDirection            the cluster draws              as the source does for (its Maneuver TYPE_*)
//   None                          nothing                        -
//   Straight                      1  straight on                 36 straight
//   SlightLeft / SlightRight      2 / 3   half left / right      5, 6 slight turn
//   Left / Right                  6 / 7   left / right           7, 8 normal turn
//   SharpLeft / SharpRight        4 / 5   tight left / right     9, 10 sharp turn
//   UTurnLeft / UTurnRight        8 / 9   U-turn                 11, 12 U-turn
//   Roundabout                    15 counter-clockwise, 14 clockwise with left-hand traffic   30-35, 43-46
//   Destination, -Left, -Right    10 the checkered flag          39-42 destination
//   KeepLeft / KeepRight          2 / 3   half left / right      3, 4 keep left / right
//   ExitLeft / ExitRight          28 / 29 leave the highway      21-24 off-ramps
//   MergeFromLeft / -Right        25 / 26 enter the highway from its left / right   13-20 on-ramps
//   LeftAtEnd / RightAtEnd        6 / 7   left / right           (no type of its own) normal turn
//   Ferry                         1  straight on                 37, 38 ferries
// Seen on a car: 6, 7 and 10 only; the others go by the names of the cluster's enum.
int clusterDirection(iap2::KombiDirection direction, bool leftTraffic) {
    switch (direction) {
        case iap2::kKombiDirNone:
            return kNoDirection;
        case iap2::kKombiDirStraight:
        case iap2::kKombiDirFerry:
            return kStraightOn;
        case iap2::kKombiDirSlightLeft:
        case iap2::kKombiDirKeepLeft:
            return kHalfLeft;
        case iap2::kKombiDirSlightRight:
        case iap2::kKombiDirKeepRight:
            return kHalfRight;
        case iap2::kKombiDirLeft:
        case iap2::kKombiDirLeftAtEnd:
            return kLeft;
        case iap2::kKombiDirRight:
        case iap2::kKombiDirRightAtEnd:
            return kRight;
        case iap2::kKombiDirSharpLeft:
            return kTightLeft;
        case iap2::kKombiDirSharpRight:
            return kTightRight;
        case iap2::kKombiDirUTurnLeft:
            return kUTurnLeft;
        case iap2::kKombiDirUTurnRight:
            return kUTurnRight;
        case iap2::kKombiDirRoundabout:
            return leftTraffic ? kRoundaboutClockwise : kRoundaboutCounterClockwise;
        case iap2::kKombiDirDestination:
        case iap2::kKombiDirDestinationLeft:
        case iap2::kKombiDirDestinationRight:
            return kDestination;
        case iap2::kKombiDirExitLeft:
            return kHighwayOutLeft;
        case iap2::kKombiDirExitRight:
            return kHighwayOutRight;
        case iap2::kKombiDirMergeFromLeft:
            return kHighwayInLeft;
        case iap2::kKombiDirMergeFromRight:
            return kHighwayInRight;
    }
    return kNoDirection;
}

bool maneuverFromSnapshot(const iap2::RouteGuidanceSnapshot& snap, Maneuver& out) {
    out = Maneuver();
    if (!snap.active) {
        return false;
    }
    out.direction = clusterDirection(snap.direction, snap.roundabout.left_traffic);
    if (out.direction == kNoDirection) {
        return false;
    }
    out.road = snap.street;
    if (snap.direction == iap2::kKombiDirRoundabout) {
        out.roundaboutExit = snap.roundabout.exit_number;
        out.hasExitAngle = snap.roundabout.has_exit_angle;
        out.exitAngle = snap.roundabout.exit_angle;
    }
    out.distanceText = snap.distance;
    out.distanceUnit = clusterUnit(snap.unit);
    return true;
}

int clusterUnit(const std::string& unitText) {
    if (unitText == "km") {
        return kClusterKilometres;
    }
    if (unitText == "mi") {
        return kClusterMiles;
    }
    if (unitText == "m") {
        return kClusterMetres;
    }
    if (unitText == "yd") {
        return kClusterYards;
    }
    if (unitText == "ft") {
        return kClusterFeet;
    }
    return kNoClusterUnit;
}

const char* clusterUnitName(int unit) {
    switch (unit) {
        case kClusterKilometres:
            return "km";
        case kClusterMiles:
            return "mi";
        case kClusterMetres:
            return "m";
        case kClusterYards:
            return "yd";
        case kClusterFeet:
            return "ft";
        default:
            return "(no unit)";
    }
}

std::string exitLabel(int exit) {
    char label[24];
    snprintf(label, sizeof(label), "Exit %d", exit);
    return label;
}

bool metresToManeuver(const Maneuver& m, double& metres) {
    double perUnit = 0.0;
    switch (m.distanceUnit) {
        case kClusterMetres:
            perUnit = 1.0;
            break;
        case kClusterKilometres:
            perUnit = 1000.0;
            break;
        case kClusterMiles:
            perUnit = kMetresPerMile;
            break;
        case kClusterFeet:
            perUnit = kMetresPerFoot;
            break;
        case kClusterYards:
            perUnit = kMetresPerYard;
            break;
        default:
            return false;
    }
    double value = 0.0;
    if (!readNumber(m.distanceText, value)) {
        return false;
    }
    metres = value * perUnit;
    return usableMetres(metres);
}

void shortDistance(const Maneuver& m, size_t maxChars, std::string& text, int& unit) {
    if (utf8Length(m.distanceText) <= maxChars && m.distanceUnit != kNoClusterUnit && plainNumber(m.distanceText)) {
        text = m.distanceText;
        unit = m.distanceUnit;
        return;
    }
    double metres = 0.0;
    if (!metresToManeuver(m, metres)) {
        text = "-";
        unit = m.distanceUnit;
        return;
    }
    inUnitSystem(metres, m.distanceUnit, text, unit);
    if (text.size() > maxChars) {  // too far for tenths: whole kilometres or miles
        const bool metric = m.distanceUnit == kClusterMetres || m.distanceUnit == kClusterKilometres;
        text = whole(static_cast<int64_t>(metres / (metric ? 1000.0 : kMetresPerMile) + 0.5));
        unit = metric ? kClusterKilometres : kClusterMiles;
    }
    text = utf8Prefix(text, maxChars);
}

std::string utf8Prefix(const std::string& s, size_t maxChars) {
    size_t end = 0;
    for (size_t chars = 0; end < s.size() && chars < maxChars; ++chars) {
        const unsigned char lead = static_cast<unsigned char>(s[end]);
        size_t width = 1;
        if ((lead & 0xE0) == 0xC0) {
            width = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            width = 3;
        } else if ((lead & 0xF8) == 0xF0) {
            width = 4;
        }
        end += width < s.size() - end ? width : s.size() - end;
    }
    return s.substr(0, end);
}

size_t utf8Length(const std::string& s) {
    size_t chars = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        chars += (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80;
    }
    return chars;
}

}  // namespace kombi
}  // namespace platform
}  // namespace carplay
