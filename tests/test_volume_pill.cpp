// Derived from EntryNav2-Android-Auto 0.13.0-rc.6 tests/test_volume_state.cpp & test_volume_pill.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Unit tests for VolumeState, pill::draw (software SDF ARGB8888 renderer),
// decodeAudioButton (0x15.0C fkt 0xC04), and EvoPill config validation.

#include "carplay/platform/evo_knob.hpp"
#include "carplay/platform/evo_pill.hpp"
#include "carplay/platform/volume_pill.hpp"
#include "carplay/platform/volume_state.hpp"
#include "test_support.hpp"

#include <stdint.h>

#include <vector>

namespace plat = carplay::platform;

namespace {

plat::VolumeLevel lvl(unsigned v, unsigned lo, unsigned hi) {
    plat::VolumeLevel out;
    out.value = v;
    out.min = lo;
    out.max = hi;
    return out;
}

unsigned countOpaqueOrVisible(const std::vector<uint32_t>& buf, int x0, int x1, int y0, int y1) {
    unsigned n = 0U;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const uint32_t px = buf[static_cast<size_t>(y) * static_cast<size_t>(plat::pill::kWidth) +
                                    static_cast<size_t>(x)];
            const uint32_t a = (px >> 24) & 0xFFU;
            const uint32_t r = (px >> 16) & 0xFFU;
            const uint32_t g = (px >> 8) & 0xFFU;
            const uint32_t b = px & 0xFFU;
            // Bright foreground pixel (white/blue bar or glyph).
            if (a > 128U && (r > 120U || g > 120U || b > 160U)) {
                ++n;
            }
        }
    }
    return n;
}

}  // namespace

TEST_CASE(volumeStateMainAndSpuriousSources) {
    plat::VolumeState st;
    CHECK(!st.known());
    CHECK(!st.muted());

    // Spurious secondary source (min > 0, e.g. MINI F57 BT connect) is ignored outside a call.
    plat::VolumeState::Shown s = st.level(lvl(25U, 25U, 100U), 100U);
    CHECK(!s.show);
    CHECK(!st.known());

    // First main level learns known=true and shows.
    s = st.level(lvl(12U, 0U, 40U), 200U);
    CHECK(s.show);
    CHECK(st.known());
    CHECK_EQ(12U, s.level.value);
    CHECK_EQ(0U, s.level.min);
    CHECK_EQ(40U, s.level.max);

    // Unsolicited duplicate does not re-show.
    s = st.level(lvl(12U, 0U, 40U), 500U);
    CHECK(!s.show);

    // Volume step within kKeyWindowMs allows duplicate (e.g., hitting end-stop) to show.
    st.volumeKey(1000U);
    s = st.level(lvl(12U, 0U, 40U), 1500U);
    CHECK(s.show);
    CHECK_EQ(12U, s.level.value);

    // Past kKeyWindowMs, duplicate is suppressed again.
    s = st.level(lvl(12U, 0U, 40U), 2500U);
    CHECK(!s.show);

    // Real change shows immediately even without a preceding volume key.
    s = st.level(lvl(15U, 0U, 40U), 3000U);
    CHECK(s.show);
    CHECK_EQ(15U, s.level.value);
}

TEST_CASE(volumeStateMuteAndUnmuteByKnob) {
    plat::VolumeState st;
    // Before level is known, audio button toggles mute silently.
    plat::VolumeState::Shown s = st.audioButton(100U);
    CHECK(!s.show);
    CHECK(st.muted());

    // Once level arrives while muted, displayed value is clamped to min (crossed speaker).
    s = st.level(lvl(18U, 0U, 40U), 200U);
    CHECK(s.show);
    CHECK_EQ(0U, s.level.value);

    // Pressing audio button again unmutes and restores 18 immediately.
    s = st.audioButton(500U);
    CHECK(s.show);
    CHECK(!st.muted());
    CHECK_EQ(18U, s.level.value);

    // Pressing audio button mutes again, then turning volume clears mute.
    s = st.audioButton(900U);
    CHECK(s.show);
    CHECK(st.muted());
    CHECK_EQ(0U, s.level.value);

    st.volumeKey(1200U);
    CHECK(!st.muted());
    s = st.level(lvl(19U, 0U, 40U), 1250U);
    CHECK(s.show);
    CHECK_EQ(19U, s.level.value);
}

TEST_CASE(volumeStateCallVolumeAndClockWrap) {
    plat::VolumeState st;
    CHECK(st.level(lvl(10U, 0U, 100U), 100U).show);

    // Call starts: initial unsolicited call level (min > 0) does NOT flash a popup.
    st.call(true);
    CHECK(st.inCall());
    plat::VolumeState::Shown s = st.level(lvl(53U, 25U, 100U), 350U);
    CHECK(!s.show);

    // Subsequent call volume change DOES show call level.
    s = st.level(lvl(58U, 25U, 100U), 900U);
    CHECK(s.show);
    CHECK_EQ(58U, s.level.value);
    CHECK_EQ(25U, s.level.min);

    // Volume key near uint32_t wrap-around keeps 1000 ms window accurate.
    st.volumeKey(0xFFFFFF00U);
    s = st.level(lvl(58U, 25U, 100U), 0x00000100U);
    CHECK(s.show);
    CHECK_EQ(58U, s.level.value);

    // Call ends: min > 0 ignored again; previous main level (10) remembered so duplicate suppressed.
    st.call(false);
    CHECK(!st.inCall());
    CHECK(!st.level(lvl(60U, 25U, 100U), 0x00002000U).show);
    CHECK(!st.level(lvl(10U, 0U, 100U), 0x00002100U).show);
}

// While Siri or a route prompt speaks, the knob turns the voice's own volume (min > 0), also outside a call.
TEST_CASE(volumeStateVoiceVolumeTurnedByTheKnob) {
    plat::VolumeState st;
    CHECK(st.level(lvl(12U, 0U, 40U), 100U).show);

    // The car's own reports, and the mute button, show nothing.
    CHECK(!st.level(lvl(50U, 25U, 100U), 5000U).show);
    CHECK(!st.level(lvl(60U, 25U, 100U), 6000U).show);
    st.audioButton(7000U);
    CHECK(!st.level(lvl(61U, 25U, 100U), 7100U).show);
    st.audioButton(7200U);

    st.volumeKey(20000U);
    plat::VolumeState::Shown s = st.level(lvl(64U, 25U, 100U), 20080U);
    CHECK(s.show);
    CHECK_EQ(64U, s.level.value);
    CHECK_EQ(25U, s.level.min);
    CHECK(!st.level(lvl(64U, 25U, 100U), 20100U).show);  // sent twice
    CHECK(!st.level(lvl(70U, 25U, 100U), 22000U).show);  // long after the knob

    // The music's volume is still the one known.
    CHECK(!st.level(lvl(12U, 0U, 40U), 23000U).show);
}

TEST_CASE(volumePillRenderInvariantsAndMonotonicity) {
    const size_t n = static_cast<size_t>(plat::pill::kWidth) *
                     static_cast<size_t>(plat::pill::kHeight);
    std::vector<uint32_t> low(n, 0U);
    std::vector<uint32_t> mid(n, 0U);
    std::vector<uint32_t> high(n, 0U);

    plat::pill::draw(&low[0], plat::pill::kWidth, 0U, 0U, 100U);
    plat::pill::draw(&mid[0], plat::pill::kWidth, 40U, 0U, 100U);
    plat::pill::draw(&high[0], plat::pill::kWidth, 90U, 0U, 100U);

    // Transparent outer corners (pill is rounded with R = H/2 = 30).
    CHECK_EQ(0U, low[0]);
    CHECK_EQ(0U, low[static_cast<size_t>(plat::pill::kWidth - 1)]);
    CHECK_EQ(0U, low[n - 1U]);

    // Premultiplied ARGB8888 invariant: R, G, B <= A for every pixel.
    for (size_t i = 0U; i < n; ++i) {
        const uint32_t px = high[i];
        const uint32_t a = (px >> 24) & 0xFFU;
        const uint32_t r = (px >> 16) & 0xFFU;
        const uint32_t g = (px >> 8) & 0xFFU;
        const uint32_t b = px & 0xFFU;
        CHECK(r <= a);
        CHECK(g <= a);
        CHECK(b <= a);
    }

    // Progress bar fill increases monotonically from 0 -> 40 -> 90.
    const unsigned bar_low = countOpaqueOrVisible(low, 76, 276, 20, 40);
    const unsigned bar_mid = countOpaqueOrVisible(mid, 76, 276, 20, 40);
    const unsigned bar_high = countOpaqueOrVisible(high, 76, 276, 20, 40);
    CHECK(bar_low < bar_mid);
    CHECK(bar_mid < bar_high);

    // Muted vs active speaker area differs (mute cross vs waves).
    bool speaker_diff = false;
    for (int y = 12; y < 48 && !speaker_diff; ++y) {
        for (int x = 40; x < 68; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(plat::pill::kWidth) +
                               static_cast<size_t>(x);
            if (low[idx] != high[idx]) {
                speaker_diff = true;
                break;
            }
        }
    }
    CHECK(speaker_diff);

    // Clamping out-of-range values never crashes or violates premultiplied invariant.
    std::vector<uint32_t> clamped(n, 0U);
    plat::pill::draw(&clamped[0], plat::pill::kWidth, 5000U, 25U, 100U);
    CHECK_EQ(0U, clamped[0]);
}

TEST_CASE(decodeAudioButtonAndEvoPillGeometryValidation) {
    const uint8_t pressed[1] = {1U};
    const uint8_t released[1] = {0U};
    plat::VmostMsgView m;
    m.fblock = plat::kVolumeFblock;
    m.inst = plat::kVolumeCsInstance;
    m.fkt = plat::kAudioButtonFkt;
    m.op = plat::kMostOpStatus;
    m.data = pressed;
    m.len = 1U;
    CHECK_EQ(1, plat::decodeAudioButton(m));

    m.data = released;
    CHECK_EQ(0, plat::decodeAudioButton(m));

    m.data = pressed;
    m.inst = plat::kVolumeMflInstance;
    CHECK_EQ(0, plat::decodeAudioButton(m));

    // EvoPill rejects zero surface id or undersized screen cleanly without spawning.
    plat::EvoPill pill;
    plat::EvoPillConfig bad;
    bad.surface_id = 0U;
    CHECK(!pill.start(bad));
    CHECK(!pill.ready());

    bad.surface_id = plat::kDefaultOverlaySurfaceId;
    bad.screen_w = 200U;
    CHECK(!pill.start(bad));
    CHECK(!pill.ready());
}

int main() {
    return test_support::runAll("test_volume_pill");
}
