// The phone's cluster screen: how it is asked for, which part of its picture is shown, and the cluster's picture format.

#include "carplay/platform/cluster_map_screen.hpp"

#include <stdlib.h>

#include <vector>

#include "carplay/platform/cluster_picture.hpp"
#include "test_support.hpp"

namespace info = carplay::info;
namespace plat = carplay::platform;

namespace {

struct Source {
    int w, h;
    std::vector<uint8_t> y, u, v;
    Source(int width, int height, uint8_t luma)
        : w(width), h(height), y(static_cast<size_t>(width * height), luma),
          u(static_cast<size_t>((width / 2) * (height / 2)), 128), v(u) {}
    plat::YuvPicture view() const {
        plat::YuvPicture p;
        p.y = &y[0];
        p.u = &u[0];
        p.v = &v[0];
        p.width = w;
        p.height = h;
        p.stride_y = w;
        p.stride_uv = w / 2;
        return p;
    }
};

// Decodes back to 0xAABBGGRR pixels; empty when the stream is malformed.
std::vector<uint32_t> decode(const std::vector<uint8_t>& in) {
    std::vector<uint32_t> px;
    size_t i = 0;
    while (i < in.size()) {
        const uint8_t head = in[i++];
        const size_t n = head & 0x7FU;
        const size_t values = (head & 0x80U) != 0U ? 1U : n;
        if (n == 0U || i + values * 4U > in.size()) return std::vector<uint32_t>();
        for (size_t k = 0; k < values; ++k, i += 4U) {
            const uint32_t p = (static_cast<uint32_t>(in[i]) << 24) | (static_cast<uint32_t>(in[i + 1]) << 16) |
                               (static_cast<uint32_t>(in[i + 2]) << 8) | in[i + 3];
            px.insert(px.end(), values == 1U && (head & 0x80U) != 0U ? n : 1U, p);
        }
    }
    return px;
}

const size_t kPixels = static_cast<size_t>(plat::kClusterPictureWidth * plat::kClusterPictureHeight);

}  // namespace

TEST_CASE(flatPictureIsTiny) {
    const Source s(480, 240, 255);
    std::vector<uint8_t> out;
    REQUIRE(plat::encodeClusterPicture(s.view(), out));
    CHECK_EQ(static_cast<size_t>(237 * 4 * 5), out.size());  // 460 = 127 * 3 + 79
    const std::vector<uint32_t> px = decode(out);
    REQUIRE(px.size() == kPixels);
    CHECK_EQ(0xFFFFFFFFU, px[0]);
    CHECK_EQ(0xFFFFFFFFU, px.back());
}

TEST_CASE(colourOrderAndCrop) {
    Source s(480, 240, 0);
    // Pure red in the top left of the visible part (10 columns and 1 row are cut off).
    for (int x = 10; x < 12; ++x) s.y[static_cast<size_t>(1 * 480 + x)] = 76;
    s.u[5] = 85;
    s.v[5] = 255;
    std::vector<uint8_t> out;
    REQUIRE(plat::encodeClusterPicture(s.view(), out));
    CHECK_EQ(0xFF, static_cast<int>(out[1]));  // A
    CHECK(out[2] < 4);                         // B
    CHECK(out[3] < 4);                         // G
    CHECK(out[4] > 250);                       // R
}

TEST_CASE(busyPictureLosesColoursNotPixels) {
    Source s(480, 240, 0);
    srand(7);
    for (size_t i = 0; i < s.y.size(); ++i) s.y[i] = static_cast<uint8_t>(120 + rand() % 24);
    std::vector<uint8_t> out;
    std::vector<uint8_t> full;
    REQUIRE(plat::encodeClusterPicture(s.view(), full, 1U << 20));
    CHECK(full.size() > plat::kClusterPictureMaxBytes);
    CHECK_EQ(kPixels, decode(full).size());
    REQUIRE(plat::encodeClusterPicture(s.view(), out));
    CHECK(out.size() <= plat::kClusterPictureMaxBytes);
    CHECK_EQ(kPixels, decode(out).size());
    CHECK(!plat::encodeClusterPicture(s.view(), out, 100U));
    CHECK(out.empty());
}

// Bright, noisy and without colour: coarser steps must not tint it.
TEST_CASE(greyStaysGrey) {
    Source s(480, 240, 0);
    srand(9);
    for (size_t i = 0; i < s.y.size(); ++i) s.y[i] = static_cast<uint8_t>(205 + rand() % 50);
    std::vector<uint8_t> out;
    REQUIRE(plat::encodeClusterPicture(s.view(), out));
    const std::vector<uint32_t> px = decode(out);
    REQUIRE(px.size() == kPixels);
    size_t tinted = 0U;
    for (size_t i = 0; i < px.size(); ++i) {
        const int r = static_cast<int>(px[i] & 255U), g = static_cast<int>((px[i] >> 8) & 255U), b = static_cast<int>((px[i] >> 16) & 255U);
        tinted += abs(r - g) > 1 || abs(b - g) > 1 ? 1U : 0U;
    }
    CHECK_EQ(static_cast<size_t>(0), tinted);
}

TEST_CASE(smallOrBrokenSourceIsRefused) {
    std::vector<uint8_t> out;
    CHECK(!plat::encodeClusterPicture(Source(458, 240, 0).view(), out));
    CHECK(!plat::encodeClusterPicture(Source(480, 236, 0).view(), out));
    plat::YuvPicture p = Source(480, 240, 0).view();
    p.y = NULL;
    CHECK(!plat::encodeClusterPicture(p, out));
}

// ---- What the phone is asked for ----

TEST_CASE(theMapAloneIsAskedFor) {
    info::AirPlayConfig c = info::bmwEntryNav2_1280x480();
    CHECK(!c.has_cluster);
    plat::askForClusterMap(c);
    CHECK(c.has_cluster);
    CHECK_EQ(672, c.cluster.width_pixels);
    CHECK_EQ(384, c.cluster.height_pixels);
    CHECK_EQ(280, c.cluster.width_physical_mm);
    CHECK_EQ(160, c.cluster.safe_area.top);
    CHECK_EQ(16, c.cluster.safe_area.bottom);
    CHECK_EQ(24, c.cluster.safe_area.left);
    CHECK_EQ(216, c.cluster.safe_area.right);
    CHECK_EQ(std::string("maps:/car/instrumentcluster/map"), c.cluster.initial_url);
}

// ---- Which part of it is shown ----

namespace {

// Every pixel tells where it came from: even columns their own number, odd ones the row, both by four; and the colours
// the same for each 2x2 block.
plat::ClusterFrame numbered(int width, int height) {
    plat::ClusterFrame f;
    f.width = width;
    f.height = height;
    f.serial = 1U;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) f.y.push_back(static_cast<uint8_t>((x % 2 != 0 ? y : x) / 4));
    }
    for (int y = 0; y < height / 2; ++y) {
        for (int x = 0; x < width / 2; ++x) {
            f.u.push_back(static_cast<uint8_t>(x / 2));
            f.v.push_back(static_cast<uint8_t>(y / 2));
        }
    }
    return f;
}

/// Cuts for that app and says from where, by what is left.
void checkCut(plat::ClusterMapApp app, int left, int top) {
    plat::ClusterFrame f = numbered(672, 384);
    REQUIRE(plat::cutClusterMap(f, app));
    REQUIRE(f.width == 480 && f.height == 240 && f.y.size() == 480U * 240U && f.u.size() == 240U * 120U &&
            f.v.size() == f.u.size());
    CHECK_EQ(left / 4, static_cast<int>(f.y[0]));
    CHECK_EQ(top / 4, static_cast<int>(f.y[1]));
    CHECK_EQ((left + 478) / 4, static_cast<int>(f.y[478]));
    CHECK_EQ((top + 239) / 4, static_cast<int>(f.y[239U * 480U + 1U]));
    CHECK_EQ(left / 4, static_cast<int>(f.u[0]));
    CHECK_EQ(top / 4, static_cast<int>(f.v[0]));
}

}  // namespace

TEST_CASE(theAppIsKnownByItsName) {
    CHECK(plat::clusterMapApp("Google Maps") == plat::ClusterMapApp::kGoogle);
    CHECK(plat::clusterMapApp("google haritalar") == plat::ClusterMapApp::kGoogle);
    CHECK(plat::clusterMapApp("Maps") == plat::ClusterMapApp::kOther);
    CHECK(plat::clusterMapApp("") == plat::ClusterMapApp::kUnknown);
}

// Google's car, at 404,290 while it guides, comes to the middle; every other app gets the safe area. Apple Maps names
// itself in every message, so a route without a name is Google's.
TEST_CASE(theCutGoesByTheApp) {
    checkCut(plat::ClusterMapApp::kGoogle, 164, 108);
    checkCut(plat::ClusterMapApp::kUnknown, 164, 108);
    checkCut(plat::ClusterMapApp::kOther, 0, 128);
}

TEST_CASE(aPictureOfTheClustersSizeIsNotCut) {
    plat::ClusterFrame small = numbered(480, 240);
    const std::vector<uint8_t> was = small.y;
    CHECK(!plat::cutClusterMap(small, plat::ClusterMapApp::kGoogle));
    CHECK(small.width == 480 && small.height == 240 && small.y == was);
    plat::ClusterFrame torn = numbered(672, 384);
    torn.v.resize(100U);
    CHECK(!plat::cutClusterMap(torn, plat::ClusterMapApp::kGoogle));
    CHECK_EQ(672, torn.width);
    plat::ClusterFrame none;
    CHECK(!plat::cutClusterMap(none, plat::ClusterMapApp::kOther));
}

int main() { return test_support::runAll("test_cluster_map_screen"); }
