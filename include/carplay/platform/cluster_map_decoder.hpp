#ifndef CARPLAY_PLATFORM_CLUSTER_MAP_DECODER_HPP
#define CARPLAY_PLATFORM_CLUSTER_MAP_DECODER_HPP

// The phone's cluster map (stream type 111) as pictures, decoded in software by a thread of its own at a low priority
// (third_party/openh264). The main screen's hardware decoder is not touched.
//
// onConfig() and onFrame() only copy and return, they never wait. Nothing is copied or decoded unless somebody wants
// pictures. Decoding starts at a key frame: needsKeyFrame() says when to ask the phone for one. When the thread falls
// behind, what waits is dropped up to the next key frame.

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "carplay/platform/cluster_picture.hpp"
#include "carplay/platform/thread.hpp"

namespace carplay {
namespace platform {

/// One decoded picture, 4:2:0, rows without gaps.
struct ClusterFrame {
    int width;
    int height;
    uint64_t serial;  ///< Counts the decoded pictures, from 1.
    std::vector<uint8_t> y, u, v;
    ClusterFrame() : width(0), height(0), serial(0U) {}
    YuvPicture view() const;
};

class ClusterMapSource {
public:
    virtual ~ClusterMapSource() {}
    /// Whether pictures are needed from now on.
    virtual void want(bool wanted) = 0;
    /// The newest picture when it is newer than `after`; false when there is none. One picture behind the stream.
    virtual bool newest(uint64_t after, ClusterFrame& out) = 0;
};

class ClusterMapDecoder : public ClusterMapSource {
public:
    static const size_t kMaxWaiting = 45U;             ///< Pictures, 1.5 s of them.
    static const size_t kMaxWaitingBytes = 1U << 20;
    static const int64_t kKeyFrameEveryMs = 2000;

    ClusterMapDecoder();
    virtual ~ClusterMapDecoder();

    bool start();
    void stop();

    /// The stream's parameter sets, Annex-B.
    void onConfig(const uint8_t* annexb, size_t len);
    void onFrame(const uint8_t* annexb, size_t len);
    /// The phone closed the stream.
    void onClosed();
    /// True when the phone is to be asked for a key frame now; at most every kKeyFrameEveryMs.
    bool needsKeyFrame(int64_t now_ms);

    virtual void want(bool wanted);
    virtual bool newest(uint64_t after, ClusterFrame& out);

private:
    ClusterMapDecoder(const ClusterMapDecoder&) = delete;
    ClusterMapDecoder& operator=(const ClusterMapDecoder&) = delete;
    struct Impl;
    Impl* impl_;
};

/// True when an access unit holds a key frame (NAL type 5).
bool holdsKeyFrame(const uint8_t* annexb, size_t len);

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_CLUSTER_MAP_DECODER_HPP
