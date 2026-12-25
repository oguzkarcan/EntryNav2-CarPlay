// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_graph.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The cluster's route-guidance graph (BMW.IC.Guidance), built from the captured factory route start. No I/O.

// Every request is a byte copy of the head unit's own route start (kombi_graph_template.hpp) in which only fields
// checked on the car change, so the cluster always gets a consistent graph. Only maneuver 0, the next one, changes:
//   - instance handle              body[0:4] of every request (0xC8 on every boot seen)
//   - ManeuverDescription (0x0F)   the direction, body[33]
//   - ManeuverDistance (0x1D)      the UTF-16BE text at its byte-order mark, the unit byte after its terminator, and
//                                  the red distance bar's percentage, body[22] (255 hides it)
//   - TextResource (0x03)          the road name, UTF-16BE at its byte-order mark
// Body of a model: [0:4] handle, [4:8] model id (type << 24 | index), [8] type, [9:13] length of what follows [17],
// [13:17] tag, [17:] the model.
//
// The iPhone's route guidance names no lanes: the template's own lane models go as the source sends them when the phone
// has none.
#ifndef CARPLAY_PLATFORM_KOMBI_GRAPH_HPP
#define CARPLAY_PLATFORM_KOMBI_GRAPH_HPP

#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/platform/kombi_display.hpp"
#include "carplay/platform/kombi_someip.hpp"

namespace carplay {
namespace platform {
namespace kombi {

// Maneuver 0 as the cluster shows it.
struct ClusterManeuver {
    int direction;         // Direction
    std::string road;      // "" keeps the template's
    std::string distance;  // "" keeps the template's
    int unit;              // ClusterUnit; negative (kNoClusterUnit) keeps the template's byte
    ClusterManeuver(int dir, const std::string& r, const std::string& d, int u)
        : direction(dir), road(r), distance(d), unit(u) {}
};

class RouteGraph {
public:
    static const int kTemplateBar = -1;
    // How much of the captured route start a graph holds. The next maneuver's part is its first requests, through the
    // first maneuver list, init and guidance state 2 (14), byte for byte the whole route start's: maneuver 0 alone, none of the template's other roads, texts and maneuvers. For a cluster that refuses what comes
    // after: an X3 G01 of software 146 refused the whole route at its second road, and showed the arrows with the part.
    enum Extent { kWholeRoute = 0, kNextManeuver = 1 };

    // handle: the guidance instance. bar: the red bar's percentage in maneuver 0's distance; negative (kTemplateBar)
    // keeps the template's.
    explicit RouteGraph(uint32_t handle = 0xC8, int bar = 255);
    // The instance the requests built from now on are for.
    void setHandle(uint32_t handle) { handle_ = handle; }
    uint32_t handle() const { return handle_; }

    // The route start of that extent, in the factory's order. False: the template doesn't have the layout this code
    // expects (nothing is to be sent).
    bool routeStart(const ClusterManeuver& m, std::vector<Request>& out, Extent extent = kWholeRoute) const;
    // A new maneuver 0 on a route already shown: the factory's own update block (text, road, thresholds, guiding model,
    // distance, description, list, init, guidance state 2), byte for byte the one routeStart() of the
    // same extent holds; the next maneuver's part has no guiding model. No route-start state 1, so the cluster keeps
    // its route. withGuiding false leaves the 0x07 guiding model out.
    bool maneuverUpdate(const ClusterManeuver& m, bool withGuiding, std::vector<Request>& out,
                        Extent extent = kWholeRoute) const;
    // Maneuver 0's distance alone: the last maneuver-0 ManeuverDistance of the extent's template.
    bool distanceUpdate(const std::string& text, int unit, std::vector<Request>& out,
                        Extent extent = kWholeRoute) const;
    // The factory cancel: guidance state 7, 5, 0, an empty maneuver list, init, the destination cleared.
    void cancel(std::vector<Request>& out) const;
    // When the cancel is refused: its two requests whose byte 30 is 0 (guidance state 0, destination cleared).
    void cancelGuidance(std::vector<Request>& out) const;

private:
    Request copied(size_t templateIndex) const;
    bool patch(Request& r, const ClusterManeuver& m) const;

    uint32_t handle_;
    int bar_;
};

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
