#ifndef CARPLAY_PLATFORM_CLUSTER_PICTURE_HPP
#define CARPLAY_PLATFORM_CLUSTER_PICTURE_HPP

// One decoded video picture in the form an Ethernet instrument cluster takes beside a maneuver:
// 460x237, run-length encoded, bytes A,B,G,R, top row first. A header byte 0x80|n stands for n equal
// pixels, n for n single ones, n = 1..127. Measured on an F40 by arthurf40 (EntryNav2-Android-Auto
// issue #305), where pictures up to 311 KB worked. Nothing here sends it.

#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace carplay {
namespace platform {

static const int kClusterPictureWidth = 460;
static const int kClusterPictureHeight = 237;
static const size_t kClusterPictureMaxBytes = 311U * 1000U;
static const size_t kClusterPictureQuickBytes = 160U * 1000U;  ///< Aimed at: about 0.1 s on the way.

struct YuvPicture {
    const uint8_t* y;
    const uint8_t* u;
    const uint8_t* v;
    int width;
    int height;
    int stride_y;
    int stride_uv;
};

/// Crops the middle of a 4:2:0 picture and encodes it. A picture over kClusterPictureQuickBytes is
/// tried again with coarser colours. False when the source is too small or it still does not fit.
bool encodeClusterPicture(const YuvPicture& in, std::vector<uint8_t>& out,
                          size_t max_bytes = kClusterPictureMaxBytes);

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_CLUSTER_PICTURE_HPP
