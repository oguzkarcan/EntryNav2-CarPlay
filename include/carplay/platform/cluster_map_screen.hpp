#ifndef CARPLAY_PLATFORM_CLUSTER_MAP_SCREEN_HPP
#define CARPLAY_PLATFORM_CLUSTER_MAP_SCREEN_HPP

// The phone's instrument cluster screen (CarPlay stream type 111): how it is asked for, and the part of its picture that
// goes to the cluster. Pure logic.

#include <string>

#include "carplay/airplay_info.hpp"
#include "carplay/platform/cluster_map_decoder.hpp"

namespace carplay {
namespace platform {

/// Asks for the map alone, without the phone's own turn cards.
void askForClusterMap(info::AirPlayConfig& config);

/// Whose map it is, by the name the phone gives the app that guides.
enum class ClusterMapApp { kUnknown = 0, kGoogle, kOther };
ClusterMapApp clusterMapApp(const std::string& name);

/// Cuts the phone's picture down to 480x240, the car near its middle. By the app alone: nothing is looked for in the
/// picture, so the cut stays where it is for the whole route. False, and nothing done, for one that is not larger or not
/// whole.
bool cutClusterMap(ClusterFrame& frame, ClusterMapApp app);

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_CLUSTER_MAP_SCREEN_HPP
