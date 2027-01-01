#include "carplay/platform/cluster_map_screen.hpp"

#include <string.h>

#include <algorithm>

namespace carplay {
namespace platform {

namespace {

// The cluster shows 460x237. The map is asked for larger and cut, because Google Maps keeps a place for a turn card
// beside its car: while it guides, its car stands 380 from the safe area's left and 130 below its upper edge, in every
// picture so far. Every other app keeps its car in the safe area; Apple Maps moves it about there, so that the coming
// turn can be seen. Without an initial URL the phone sends a black picture (DiPlay).
const int kWidth = 672, kHeight = 384;
const int kSafeLeft = 24, kSafeTop = 160, kSafeWidth = 432, kSafeHeight = 208;
const int kGoogleCarX = kSafeLeft + 380, kGoogleCarY = kSafeTop + 130;
const char kMapUrl[] = "maps:/car/instrumentcluster/map";

const int kCutWidth = 480, kCutHeight = 240;
const int kCutCarY = 182;  // the row Google's car comes to; the street's name stands 43 below

void cutPlane(std::vector<uint8_t>& plane, int from_width, int left, int top, int width, int rows) {
    for (int r = 0; r < rows; ++r) {
        memmove(&plane[static_cast<size_t>(r) * static_cast<size_t>(width)],
                &plane[static_cast<size_t>(top + r) * static_cast<size_t>(from_width) + static_cast<size_t>(left)],
                static_cast<size_t>(width));
    }
    plane.resize(static_cast<size_t>(width) * static_cast<size_t>(rows));
}

/// Inside the picture, and even: the colours are there for every second pixel only.
int cutFrom(int wanted, int size, int cut) { return std::max(0, std::min(size - cut, wanted)) & ~1; }

}  // namespace

void askForClusterMap(info::AirPlayConfig& config) {
    info::DisplayConfig d(kWidth, kHeight);
    // As many pixels to the millimetre as with 480 across, so streets and names are as large as for the cluster alone.
    d.has_width_physical_mm = true;
    d.width_physical_mm = info::kDefaultWidthPhysicalMm * kWidth / kCutWidth;
    d.fps = 30;
    d.primary_input_device = info::kPrimaryInputNone;
    d.has_features = true;
    d.features = 0;
    d.has_safe_area = true;
    d.safe_area = info::Insets(kSafeTop, kHeight - kSafeTop - kSafeHeight, kSafeLeft, kWidth - kSafeLeft - kSafeWidth);
    d.has_initial_url = true;
    d.initial_url = kMapUrl;
    config.cluster = d;
    config.has_cluster = true;
}

ClusterMapApp clusterMapApp(const std::string& name) {
    std::string low(name);
    for (size_t i = 0; i < low.size(); ++i) {
        if (low[i] >= 'A' && low[i] <= 'Z') low[i] = static_cast<char>(low[i] - 'A' + 'a');
    }
    if (low.empty()) return ClusterMapApp::kUnknown;
    return low.find("google") != std::string::npos ? ClusterMapApp::kGoogle : ClusterMapApp::kOther;
}

bool cutClusterMap(ClusterFrame& f, ClusterMapApp app) {
    const int half = (f.width + 1) / 2, rows = (f.height + 1) / 2;
    if (f.width < kCutWidth || f.height < kCutHeight || (f.width == kCutWidth && f.height == kCutHeight) ||
        f.y.size() < static_cast<size_t>(f.width) * static_cast<size_t>(f.height) ||
        f.u.size() < static_cast<size_t>(half) * static_cast<size_t>(rows) || f.v.size() < f.u.size()) {
        return false;
    }
    // Apple Maps names itself in every message, Google Maps only as a route begins: a route without a name is Google's.
    const bool google = app != ClusterMapApp::kOther;
    const int left = cutFrom(google ? kGoogleCarX - kCutWidth / 2 : kSafeLeft + (kSafeWidth - kCutWidth) / 2, f.width,
                             kCutWidth);
    const int top = cutFrom(google ? kGoogleCarY - kCutCarY : kSafeTop + kSafeHeight - kCutHeight, f.height, kCutHeight);
    cutPlane(f.y, f.width, left, top, kCutWidth, kCutHeight);
    cutPlane(f.u, half, left / 2, top / 2, kCutWidth / 2, kCutHeight / 2);
    cutPlane(f.v, half, left / 2, top / 2, kCutWidth / 2, kCutHeight / 2);
    f.width = kCutWidth;
    f.height = kCutHeight;
    return true;
}

}  // namespace platform
}  // namespace carplay
