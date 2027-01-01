#ifndef CARPLAY_PLATFORM_CLUSTER_MAP_VIEW_HPP
#define CARPLAY_PLATFORM_CLUSTER_MAP_VIEW_HPP

// The phone's map beside the maneuver on an Ethernet cluster (kombi_nav.hpp draws the maneuver). The cluster has a place
// for a junction picture there; arthurf40 found it and its format on an F40 (EntryNav2-Android-Auto issue #305).
//
//   - Off unless switched on. Then near a turn only. Nothing is decoded while no map is to be seen.
//   - The cluster draws a new picture only after the old one was taken out. Each goes ahead under ids that are not shown;
//     then the maneuver goes out without a picture and, 35 to 65 ms later, with the new one. That is not seen, up to
//     about three pictures a second. Much more than that flickers and turns black.
//   - A cluster that is given a picture shows its map page: while the map is up the driver cannot stay on another page of
//     the on-board computer. Nothing the cluster sends tells which page is open.
//   - A refusal costs the map alone, three of them until the next CarPlay session. No new picture from the phone for
//     stale_s: the arrow alone.
//   - The file up_file is there while a map has just come up. Everything ended without a word meanwhile (a crash, the head
//     unit's restart) three times in a row: no map until the driver switches it on anew.
// The worker of kombi_nav.hpp uses it, nobody else.

#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/platform/cluster_map_decoder.hpp"
#include "carplay/platform/cluster_map_screen.hpp"
#include "carplay/platform/kombi_client.hpp"
#include "carplay/platform/kombi_graph.hpp"

namespace carplay {
namespace platform {

/// What one new picture sends.
struct ClusterMapChange {
    std::vector<kombi::Request> ahead;  ///< Nothing of it is seen: the picture, and the detail that names it.
    std::vector<kombi::Request> out;    ///< The maneuver without a picture. Empty for the first one.
    std::vector<kombi::Request> in;     ///< The maneuver with the new one, a moment after `out`.
};

/// The maneuver shown, with that picture (encodeClusterPicture) beside it. `first`: the arrow's graph went out since the
/// last picture, so its switch points go too and there is no picture to take out. `slot` 0 or 1: the ids to use, the other
/// ones than last time. False when the template is not as expected.
bool clusterMapChange(const kombi::RouteGraph& graph, const kombi::ClusterManeuver& shown,
                      kombi::RouteGraph::Extent extent, const std::vector<uint8_t>& picture, bool first, int slot,
                      ClusterMapChange& change);
/// The same maneuver as the arrow's own graph has it: the picture goes, the arrow stays.
bool clusterMapRemoval(const kombi::RouteGraph& graph, const kombi::ClusterManeuver& shown,
                       kombi::RouteGraph::Extent extent, std::vector<kombi::Request>& out);
/// True for the arrow's own request that undoes what the first picture sends: the arrow's graph went out again.
bool setsSwitchPoints(const kombi::Request& request);

static const int kClusterMapBadEnds = 3;
/// How many times in a row everything ended while the map had just come up.
int clusterMapBadEnds(const std::string& file);
/// Counts one more, before the first picture. False when there were too many or the file cannot be written: no map then.
bool noteClusterMapUp(const std::string& file);

struct ClusterMapConfig {
    std::string on_file;      ///< Present: the map is switched on.
    std::string up_file;
    double near_m;            ///< This far before a turn.
    double stale_s;
    double retry_s;           ///< After a picture that did not get through.
    double proven_s;          ///< Up for this long, an end without a word is no longer the map's.

    ClusterMapConfig();
};

class ClusterMapView {
public:
    ClusterMapView(const ClusterMapConfig& config, const kombi::RouteGraph& graph, kombi::ClusterLink& link);

    /// Before the worker starts; not owned. NULL: no map.
    void setSource(ClusterMapSource* source) { source_ = source; }
    void readSetting();

    /// One tick with an arrow up. `metres`: to the maneuver; negative: unknown.
    void step(const kombi::ClusterManeuver& shown, kombi::RouteGraph::Extent extent, double metres, ClusterMapApp app,
              double now);
    /// No arrow is up: no map either.
    void down();
    /// The arrow's own graph, or its cancel, went out: no map is beside it.
    void arrowSent() { placed_ = false; }
    /// The next picture is due soon.
    bool placed() const { return placed_; }
    /// Once, when a picture found out that the cluster has lost the guidance instance.
    bool takeInstanceLost();
    void newSession();

private:
    ClusterMapView(const ClusterMapView&);
    ClusterMapView& operator=(const ClusterMapView&);

    void want(bool wanted);
    bool goUp();
    void takeAway(const kombi::ClusterManeuver& shown, kombi::RouteGraph::Extent extent, const char* why);
    kombi::SendOutcome sendChange(const ClusterMapChange& change, double began, double* busy, std::string* why);
    void failed(kombi::SendOutcome outcome, const std::string& why, const kombi::ClusterManeuver& shown,
                kombi::RouteGraph::Extent extent);

    const ClusterMapConfig config_;
    const kombi::RouteGraph& graph_;
    kombi::ClusterLink& link_;
    ClusterMapSource* source_;

    bool on_;
    bool off_;             // until the next session
    bool wanted_;
    bool placed_;          // the cluster has the map beside this arrow
    bool up_;              // since it came up beside an arrow; up_file is there until proven_
    bool proven_;
    bool instance_lost_;
    int refusals_;
    int slot_;             // the ids the last picture went out with
    uint64_t serial_;      // the last picture sent
    double fresh_at_;      // when the phone's last new picture was seen
    double missing_since_; // wanted, and the phone sends none; negative: not so
    bool missing_told_;
    double retry_at_;
    double next_at_;       // the next picture is due
    double in_at_;         // when the last one was there
    double up_at_;
    unsigned sent_;        // since the map went up: pictures, their time and the largest
    double seconds_;
    size_t most_bytes_;
    std::vector<uint8_t> picture_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_CLUSTER_MAP_VIEW_HPP
