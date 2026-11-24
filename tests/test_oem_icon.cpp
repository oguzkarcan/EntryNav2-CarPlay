// Unit tests for CarPlay OEM home-screen icons (PNG validator, built-in clean-room
// roundel set, custom file override precedence, and AirPlay /info serialization).

#include "carplay/airplay_info.hpp"
#include "carplay/bplist_codec.hpp"
#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/oem_icon.hpp"
#include "test_support.hpp"

#include <stdio.h>
#include <stdlib.h>

#include <string>
#include <vector>

namespace info = carplay::info;
namespace bplist = carplay::bplist;
namespace plat = carplay::platform;

namespace {

std::string makeTempDir(const char* prefix) {
#ifndef _WIN32
    char tmpl[128];
    snprintf(tmpl, sizeof(tmpl), "/tmp/%s_XXXXXX", prefix ? prefix : "oem_icon_test");
    char* d = mkdtemp(tmpl);
    return d ? std::string(d) : std::string("/tmp/oem_icon_fallback");
#else
    (void)prefix;
    return "build/oem_icon_tmp";
#endif
}

void removeTempDir(const std::string& dir) {
#ifndef _WIN32
    if (dir.empty()) return;
    std::vector<std::string> args;
    args.push_back("-rf");
    args.push_back(dir);
    std::string out;
    plat::runCommand("rm", args, out, 5000);
#else
    (void)dir;
#endif
}

}  // namespace

TEST_CASE(defaultOemIconsValidAndCompact) {
    std::vector<info::OemIcon> icons;
    plat::defaultOemIcons(icons);
    REQUIRE(icons.size() == 3U);

    const int32_t expected[3] = {120, 180, 256};
    size_t total_bytes = 0U;
    for (size_t i = 0U; i < 3U; ++i) {
        CHECK_EQ(expected[i], icons[i].width_pixels);
        CHECK_EQ(expected[i], icons[i].height_pixels);
        REQUIRE(!icons[i].data.empty());
        int32_t w = 0;
        int32_t h = 0;
        CHECK(plat::parsePngDimensions(&icons[i].data[0], icons[i].data.size(), w, h));
        CHECK_EQ(expected[i], w);
        CHECK_EQ(expected[i], h);
        total_bytes += icons[i].data.size();
    }
    CHECK(total_bytes > 4096U);
    CHECK(total_bytes < 96U * 1024U);

    // Verify /info bplist includes oemIconVisible, oemIconLabel, and all 3 prerendered oemIcons.
    info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    cfg.icons = icons;
    const bplist::Value v = info::buildInfo(cfg);
    const bplist::Value* vis = v.find("oemIconVisible");
    const bplist::Value* lbl = v.find("oemIconLabel");
    const bplist::Value* arr = v.find("oemIcons");
    REQUIRE(vis != NULL && vis->isBool() && vis->asBool());
    REQUIRE(lbl != NULL && lbl->isString());
    CHECK_EQ(std::string("BMW"), lbl->asString());
    REQUIRE(arr != NULL && arr->isArray());
    REQUIRE(arr->asArray().size() == 3U);
    for (size_t i = 0U; i < 3U; ++i) {
        const bplist::Value& entry = arr->asArray()[i];
        REQUIRE(entry.isDict());
        const bplist::Value* wp = entry.find("widthPixels");
        const bplist::Value* hp = entry.find("heightPixels");
        const bplist::Value* pre = entry.find("prerendered");
        const bplist::Value* img = entry.find("imageData");
        REQUIRE(wp != NULL && wp->isInt());
        REQUIRE(hp != NULL && hp->isInt());
        REQUIRE(pre != NULL && pre->isBool() && pre->asBool());
        REQUIRE(img != NULL && img->isData());
        CHECK_EQ(static_cast<int64_t>(expected[i]), wp->asInt());
        CHECK_EQ(static_cast<int64_t>(expected[i]), hp->asInt());
        CHECK_EQ(icons[i].data.size(), img->asData().size());
    }
}

TEST_CASE(parsePngDimensionsRejectsMalformedInput) {
    int32_t w = 0, h = 0;
    CHECK(!plat::parsePngDimensions(NULL, 0U, w, h));

    std::vector<info::OemIcon> defaults;
    plat::defaultOemIcons(defaults);
    REQUIRE(!defaults.empty());

    // Truncated PNG (missing IEND) is rejected.
    std::vector<uint8_t> truncated = defaults[0].data;
    truncated.resize(truncated.size() - 8U);
    CHECK(!plat::parsePngDimensions(&truncated[0], truncated.size(), w, h));

    // Corrupted magic signature is rejected.
    std::vector<uint8_t> bad_sig = defaults[0].data;
    bad_sig[0] = 0x00U;
    CHECK(!plat::parsePngDimensions(&bad_sig[0], bad_sig.size(), w, h));

    // Non-IHDR first chunk is rejected.
    std::vector<uint8_t> bad_chunk = defaults[0].data;
    bad_chunk[12] = 'X';
    CHECK(!plat::parsePngDimensions(&bad_chunk[0], bad_chunk.size(), w, h));

    // Invalid color type is rejected.
    std::vector<uint8_t> bad_color = defaults[0].data;
    bad_color[25] = 9U;
    CHECK(!plat::parsePngDimensions(&bad_color[0], bad_color.size(), w, h));
}

TEST_CASE(resolveOemIconsPrecedenceAndFallback) {
    const std::string dir = makeTempDir("oem_icon_res");
    std::vector<info::OemIcon> defaults;
    plat::defaultOemIcons(defaults);
    REQUIRE(!defaults.empty());

    // 1. Disabled -> empty list.
    std::vector<info::OemIcon> out;
    std::string warn;
    CHECK_EQ(std::string("disabled"), plat::resolveOemIcons(dir, "", false, out, warn));
    CHECK(out.empty());
    CHECK(warn.empty());

    // 2. Default when no custom file present -> built-in 120/180/256.
    CHECK_EQ(std::string("builtin:120,180,256"), plat::resolveOemIcons(dir, "", true, out, warn));
    CHECK_EQ(static_cast<size_t>(3U), out.size());
    CHECK(warn.empty());

    // 3. Auto-discovered <data_dir>/oem_icon.png overrides built-in.
    const std::string auto_path = plat::joinPath(dir, "oem_icon.png");
    REQUIRE(plat::writeFileAtomic(auto_path, &defaults[1].data[0], defaults[1].data.size()));
    CHECK_EQ(std::string("custom:") + auto_path, plat::resolveOemIcons(dir, "", true, out, warn));
    REQUIRE(out.size() == 1U);
    CHECK_EQ(180, out[0].width_pixels);
    CHECK(warn.empty());

    // 4. Corrupt explicit configured_path warns and falls back to built-in.
    const std::string bad_path = plat::joinPath(dir, "bad.png");
    const uint8_t junk[8] = {'N', 'O', 'T', 'A', 'P', 'N', 'G', '!'};
    REQUIRE(plat::writeFileAtomic(bad_path, junk, sizeof(junk)));
    CHECK_EQ(std::string("builtin:120,180,256"),
             plat::resolveOemIcons(dir, bad_path, true, out, warn));
    CHECK_EQ(static_cast<size_t>(3U), out.size());
    CHECK(!warn.empty());

    // 5. Valid explicit configured_path wins over <data_dir>/oem_icon.png.
    const std::string custom_path = plat::joinPath(dir, "custom256.png");
    REQUIRE(plat::writeFileAtomic(custom_path, &defaults[2].data[0], defaults[2].data.size()));
    CHECK_EQ(std::string("custom:") + custom_path,
             plat::resolveOemIcons(dir, custom_path, true, out, warn));
    REQUIRE(out.size() == 1U);
    CHECK_EQ(256, out[0].width_pixels);
    CHECK(warn.empty());

    removeTempDir(dir);
}

int main() {
    return test_support::runAll("test_oem_icon");
}
