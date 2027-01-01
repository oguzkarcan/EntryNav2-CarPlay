// The phone's cluster map as pictures: key frames, the decoder's thread.

#include <stdlib.h>
#include <unistd.h>

#include <vector>

#include "carplay/platform/cluster_map_decoder.hpp"
#include "cluster_clip.hpp"
#include "test_support.hpp"

namespace plat = carplay::platform;

namespace {

typedef std::vector<uint8_t> Bytes;

struct Clip {
    Bytes config;              // SPS and PPS
    std::vector<Bytes> units;  // as the phone's stream gives them: without the parameter sets
};

Clip clip() {
    Clip c;
    const size_t n = sizeof(kClusterClip);
    std::vector<size_t> at;
    for (size_t i = 0; i + 4U <= n; ++i) {
        if (kClusterClip[i] == 0U && kClusterClip[i + 1U] == 0U && kClusterClip[i + 2U] == 1U) {
            at.push_back(i);
            i += 2U;
        }
    }
    at.push_back(n);
    for (size_t i = 0; i + 1U < at.size(); ++i) {
        const Bytes nal(kClusterClip + at[i], kClusterClip + at[i + 1U]);
        const int type = nal[3] & 0x1F;
        if (type == 9) {
            c.units.push_back(nal);
        } else if (type == 7 || type == 8) {
            if (c.units.size() == 1U) c.config.insert(c.config.end(), nal.begin(), nal.end());
        } else {
            c.units.back().insert(c.units.back().end(), nal.begin(), nal.end());
        }
    }
    return c;
}

void feed(plat::ClusterMapDecoder& d, const Bytes& unit) { d.onFrame(&unit[0], unit.size()); }

bool waitFor(plat::ClusterMapDecoder& d, uint64_t after, plat::ClusterFrame& f) {
    for (int i = 0; i < 1000; ++i) {
        if (d.newest(after, f)) return true;
        usleep(10000);
    }
    return false;
}

int luma(const plat::ClusterFrame& f, int x, int y) { return f.y[static_cast<size_t>(y * f.width + x)]; }

}  // namespace

TEST_CASE(keyFramesAreFound) {
    const Clip c = clip();
    REQUIRE(c.units.size() == 12U);
    for (size_t i = 0; i < c.units.size(); ++i) {
        CHECK_EQ(i % 6U == 0U, plat::holdsKeyFrame(&c.units[i][0], c.units[i].size()));
    }
    CHECK(!plat::holdsKeyFrame(NULL, 0U));
    CHECK(!plat::holdsKeyFrame(&c.config[0], c.config.size()));
}

TEST_CASE(picturesComeOnlyWhenWanted) {
#ifdef __linux__
    const Clip c = clip();
    plat::ClusterMapDecoder d;
    plat::ClusterFrame f;
    d.onConfig(&c.config[0], c.config.size());
    REQUIRE(d.start());
    CHECK(!d.needsKeyFrame(1000));
    for (size_t i = 0; i < c.units.size(); ++i) feed(d, c.units[i]);
    usleep(100000);
    CHECK(!d.newest(0U, f));  // nobody asked for them

    d.want(true);
    CHECK(d.needsKeyFrame(1000));
    CHECK(!d.needsKeyFrame(2000));  // not again at once
    CHECK(d.needsKeyFrame(3000));
    for (size_t i = 1; i < 6U; ++i) feed(d, c.units[i]);
    usleep(100000);
    CHECK(!d.newest(0U, f));  // a picture that needs others is no start
    for (size_t i = 6; i < 12U; ++i) feed(d, c.units[i]);
    CHECK(!d.needsKeyFrame(9000));
    REQUIRE(waitFor(d, 4U, f));  // the decoder keeps the last one back until the next comes
    CHECK_EQ(480, f.width);
    CHECK_EQ(240, f.height);
    REQUIRE(f.y.size() == 480U * 240U && f.u.size() == 240U * 120U && f.v.size() == 240U * 120U);
    const plat::YuvPicture view = f.view();
    CHECK_EQ(480, view.stride_y);
    CHECK_EQ(240, view.stride_uv);
    const size_t row = 60U * 240U;
    CHECK(f.v[row + 60U] > 200 && f.u[row + 60U] < 130);   // red
    CHECK(f.u[row + 180U] > 200 && f.v[row + 180U] < 130);  // blue
    int bright = 0;
    for (int x = 0; x < 480; ++x) bright += luma(f, x, 170) > 200 ? 1 : 0;
    CHECK(bright > 30 && bright < 50);  // the white square

    // Rubbish ends the picture until the next key frame, not the thread.
    Bytes bad(c.units[7]);
    for (size_t i = 6; i < bad.size(); ++i) bad[i] = static_cast<uint8_t>(i * 37U);
    for (int i = 0; i < 20; ++i) feed(d, bad);
    usleep(100000);
    d.onConfig(&c.config[0], c.config.size());
    const uint64_t before = f.serial;
    for (size_t i = 0; i < 6U; ++i) feed(d, c.units[i]);
    REQUIRE(waitFor(d, before, f));

    d.want(false);
    usleep(100000);
    CHECK(!d.newest(0U, f));  // an old map is not shown the next time
    d.want(true);
    CHECK(d.needsKeyFrame(10000));
    for (size_t i = 0; i < 6U; ++i) feed(d, c.units[i]);
    REQUIRE(waitFor(d, 0U, f));
    CHECK(f.serial > before);
    d.onClosed();
    CHECK(!d.needsKeyFrame(20000));  // nothing to ask for without a stream
    CHECK(!d.newest(0U, f));
    d.stop();
    d.stop();
#endif
}

namespace {

/// One macroblock of plain values: what stands before them, 384 times the value, what comes after.
Bytes plain(const char* before, uint8_t value) {
    Bytes b, end;
    if (!test_support::hexToBytes(before, b) || !test_support::hexToBytes("fe80", end)) return Bytes();
    b.insert(b.end(), 384U, value);
    b.insert(b.end(), end.begin(), end.end());
    return b;
}

}  // namespace

// The iPhone keeps long-term pictures and lets later ones start from them. OpenH264 took another one then, and every map was
// smeared (third_party/openh264/README.md). Hand-made, High profile with CABAC, 16x16: 40 (long-term 0), 90 (long-term 1, by MMCO 4 and 6),
// 140, one without anything of its own that names long-term 1, 200. ffmpeg gives 40, 90, 140, 90, 200.
TEST_CASE(aPictureStartsFromTheLongTermOneItNames) {
#ifdef __linux__
    Bytes config, named;
    REQUIRE(test_support::hexToBytes("000000016764000aacb2bc80 0000000168ee3c30", config));
    REQUIRE(test_support::hexToBytes("00000001619a6b446ba680", named));
    const Bytes units[] = {plain("00000001658885affef8", 40U), plain("00000001619a24acebaffdb1", 90U),
                           plain("00000001619a435ffdb1", 140U), named, plain("00000001619a835ffdb1", 200U)};
    const int expected[] = {40, 90, 140, 90};
    plat::ClusterMapDecoder d;
    d.onConfig(&config[0], config.size());
    REQUIRE(d.start());
    d.want(true);
    feed(d, units[0]);
    for (size_t i = 0; i < 4U; ++i) {
        plat::ClusterFrame f;
        feed(d, units[i + 1U]);  // each comes out with the next one
        REQUIRE(waitFor(d, i, f));
        CHECK_EQ(static_cast<uint64_t>(i + 1U), f.serial);
        CHECK_EQ(expected[i], luma(f, 8, 8));
    }
#endif
}

TEST_CASE(whatWaitsIsBounded) {
#ifdef __linux__
    const Clip c = clip();
    plat::ClusterMapDecoder d;
    d.onConfig(&c.config[0], c.config.size());
    REQUIRE(d.start());
    d.want(true);
    Bytes big(c.units[0]);
    big.resize(plat::ClusterMapDecoder::kMaxWaitingBytes + 1U, 0x55U);
    feed(d, big);
    CHECK(d.needsKeyFrame(1000));  // dropped
    for (int round = 0; round < 40; ++round) {
        for (size_t i = 0; i < c.units.size(); ++i) feed(d, c.units[i]);
    }
    // The stream goes on at its own pace: pictures come again, wherever the flood was cut.
    plat::ClusterFrame f;
    bool there = false;
    for (size_t n = 0; n < 500U && !there; ++n) {
        feed(d, c.units[n % c.units.size()]);
        usleep(20000);
        there = d.newest(0U, f);
    }
    CHECK(there);
#endif
}

int main() { return test_support::runAll("test_cluster_map_decoder"); }
