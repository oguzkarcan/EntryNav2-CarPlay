// EntryNav2-CarPlay F-series 6WA/KOMBI MOST HUD_Terminal navigation arrow implementation.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/kombi_most.hpp"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <sstream>

#include "carplay/byte_order.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/vehicle_coding.hpp"

namespace carplay {
namespace platform {

namespace {

static const uint32_t kMinCallSpacingMs = 20U;
static const size_t kMaxInFlightCalls = 8U;
static const uint32_t kAnswerTimeoutMs = 10000U;
static const uint32_t kPolicyRecheckMs = 5000U;
static const unsigned kMaxConsecutiveTimeouts = 5U;
static const uint32_t kPauseRetryMs = 30000U;
static const uint32_t kOfferRetryMs = 1000U;   // fields may come right after the cluster's offer
static const unsigned kMaxSizeRetries = 40U;   // per CarPlay session
static const unsigned kSizeRefusalsLogged = 12U;
static const uint8_t kMostWrongParameter = 0x05U;  // MOST error code
static const uint8_t kMostUnavailable = 0x41U;     // a MINI cluster's, for a call not sent in a packet
static const uint32_t kHiddenMs = 1000U;     // another program hid the frame: drawn again after its last call
static const uint32_t kInsistsMs = 5000U;    // hidden again this soon after that: twice the wait
static const uint32_t kHiddenMaxMs = 60000U;
// The phone reports "no route" (0) for a moment within a route, and "loading" / "locating" (3, 4) for
// longer. Hiding and showing the frame again at each of them would bring the navigation page back
// over the page the driver picked, so the display stays through such a gap.
static const uint32_t kGuidanceGapMs = 8000U;
static const uint32_t kGuidanceLoadingMs = 60000U;
static const uint32_t kStatusLogMs = 60000U;
static const unsigned kClusterMsgsLoggedLimit = 40U;

// 6WA cluster guidance field creation/adoption constants (verified on F20 6WA without BMW nav,
// matching EntryNav2-Android-Auto PR #381).
static const uint8_t kFrameAddKind = 0x14U;
static const uint32_t kPacketChannel = 2U;
static const uint16_t kCreateHandles[6] = {
    0x0100U, 0x0102U, 0x0103U, 0x0104U, 0x0105U, 0x0106U
};
static const uint8_t kCreateTypes[6] = {8U, 1U, 1U, 1U, 4U, 4U};
static const uint16_t kCreateContexts[6] = {0U, 3U, 5U, 2U, 4U, 4U};
static const char* const kCreateNames[6] = {
    "TopFrame", "ComingStreet", "Distance", "Unit", "1.GuidingIcon", "2.GuidingIcon"
};
static const uint8_t kPacketFblock = 0xF1U;
static const uint8_t kPacketInstance = 0x05U;
static const uint16_t kHeadUnitAddr = 0x0100U;
static const uint32_t kCreateCffMs = 10000U;
static const uint32_t kCreateOpenMs = 800U;
static const uint32_t kCreateAnswerMs = 12000U;
static const uint32_t kReleaseMs = 300U;
static const uint32_t kCloseMs = 200U;
static const uint32_t kStopAnswerMs = 2000U;
static const unsigned kCreatesLoggedLimit = 8U;
static const unsigned kFailuresLoggedLimit = 3U;

bool registryHasAnyFblock(const uint8_t* data, size_t len, uint8_t fblock) {
    if (data == NULL || len < 4U) {
        return false;
    }
    for (size_t i = 0U; i + 4U <= len; i += 4U) {
        if (data[i + 2U] == fblock) {
            return true;
        }
    }
    return false;
}

std::string hexBytes(const uint8_t* data, size_t len) {
    std::string out;
    char buf[4];
    for (size_t i = 0U; data != NULL && i < len && i < 16U; ++i) {
        snprintf(buf, sizeof(buf), "%s%02x", i == 0U ? "" : " ", static_cast<unsigned>(data[i]));
        out += buf;
    }
    return out;
}

// SetVisibility only when it changes, as BMW's navigation does: a text refresh must not ask the
// cluster to show a field that is already shown.
void appendTextCalls(uint16_t field,
                     const std::string& text,
                     const std::string* prev,
                     std::vector<MostHudCall>& out) {
    if (prev != NULL && *prev == text) {
        return;
    }
    out.push_back(makeHudTextCall(field, text));
    if (prev == NULL || prev->empty() != text.empty()) {
        out.push_back(makeHudShowCall(field, !text.empty()));
    }
}

void pushBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

// Encodes UTF-8 string into UTF-16BE bytes; code points above U+FFFF become '?'.
void appendUtf16Be(std::vector<uint8_t>& out, const std::string& utf8, size_t max_chars) {
    size_t i = 0U;
    size_t chars = 0U;
    while (i < utf8.size() && chars < max_chars) {
        const unsigned char b0 = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0x3FU;
        if (b0 < 0x80U) {
            cp = b0;
            i += 1U;
        } else if ((b0 & 0xE0U) == 0xC0U && i + 1U < utf8.size()) {
            const unsigned char b1 = static_cast<unsigned char>(utf8[i + 1U]);
            cp = ((static_cast<uint32_t>(b0 & 0x1FU) << 6) | static_cast<uint32_t>(b1 & 0x3FU));
            i += 2U;
        } else if ((b0 & 0xF0U) == 0xE0U && i + 2U < utf8.size()) {
            const unsigned char b1 = static_cast<unsigned char>(utf8[i + 1U]);
            const unsigned char b2 = static_cast<unsigned char>(utf8[i + 2U]);
            cp = ((static_cast<uint32_t>(b0 & 0x0FU) << 12) |
                  (static_cast<uint32_t>(b1 & 0x3FU) << 6) |
                  static_cast<uint32_t>(b2 & 0x3FU));
            i += 3U;
        } else if ((b0 & 0xF8U) == 0xF0U && i + 3U < utf8.size()) {
            cp = 0x3FU;  // outside BMP
            i += 4U;
        } else {
            i += 1U;
        }
        if (cp > 0xFFFFU) {
            cp = 0x3FU;
        }
        pushBe16(out, static_cast<uint16_t>(cp));
        ++chars;
    }
}

MostHudPoint scalePt(double nx, double ny, uint16_t w, uint16_t h) {
    // Leave a small right margin for 6WA shaded bezel edge.
    const double usable_w = static_cast<double>(w) * 0.88;
    const double usable_h = static_cast<double>(h);
    const int16_t px = static_cast<int16_t>(usable_w * nx + 0.5);
    const int16_t py = static_cast<int16_t>(usable_h * ny + 0.5);
    return MostHudPoint(px, py);
}

MostHudShape makeQuad(uint8_t color,
                      double x0, double y0,
                      double x1, double y1,
                      double x2, double y2,
                      double x3, double y3,
                      uint16_t w, uint16_t h) {
    MostHudShape s;
    s.color = color;
    s.points.push_back(scalePt(x0, y0, w, h));
    s.points.push_back(scalePt(x1, y1, w, h));
    s.points.push_back(scalePt(x2, y2, w, h));
    s.points.push_back(scalePt(x3, y3, w, h));
    return s;
}

MostHudShape makeTri(uint8_t color,
                     double x0, double y0,
                     double x1, double y1,
                     double x2, double y2,
                     uint16_t w, uint16_t h) {
    MostHudShape s;
    s.color = color;
    s.points.push_back(scalePt(x0, y0, w, h));
    s.points.push_back(scalePt(x1, y1, w, h));
    s.points.push_back(scalePt(x2, y2, w, h));
    return s;
}

static const double kPi = 3.14159265358979323846;
static const double kRoadHalf = 8.0;  // half the width of a road
static const double kHeadHalf = 20.0;

/// Draws in a box 126 units high (one pixel each on a 176x126 picture): x from the middle, positive to
/// the right, y from the top. Angles are degrees from straight up, positive to the right. `mirror`
/// swaps left and right. Only convex polygons, and neighbours overlap so that no gap shows.
class PictureBox {
public:
    PictureBox(std::vector<MostHudShape>& shapes, uint16_t w, uint16_t h, bool mirror)
        : shapes_(shapes), mid_x_(0.0), top_(0.0), scale_(0.0), mirror_(mirror) {
        // The same right margin as scalePt.
        const double usable_w = static_cast<double>(w) * 0.88;
        scale_ = static_cast<double>(h) / 126.0;
        if (usable_w < 126.0 * scale_) {
            scale_ = usable_w / 126.0;
        }
        mid_x_ = usable_w / 2.0;
        top_ = (static_cast<double>(h) - 126.0 * scale_) / 2.0;
    }

    void quad(uint8_t color, double x0, double y0, double x1, double y1,
              double x2, double y2, double x3, double y3) const {
        MostHudShape s;
        s.color = color;
        add(s, x0, y0);
        add(s, x1, y1);
        add(s, x2, y2);
        add(s, x3, y3);
        shapes_.push_back(s);
    }

    void rect(uint8_t color, double x0, double y0, double x1, double y1) const {
        quad(color, x0, y0, x1, y0, x1, y1, x0, y1);
    }

    /// A straight road between two points.
    void band(uint8_t color, double x0, double y0, double x1, double y1) const {
        const double dx = x1 - x0;
        const double dy = y1 - y0;
        const double len = sqrt(dx * dx + dy * dy);
        const double nx = -dy / len * kRoadHalf;
        const double ny = dx / len * kRoadHalf;
        quad(color, x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny);
    }

    void disc(uint8_t color, double x, double y, double r) const {
        MostHudShape s;
        s.color = color;
        for (int i = 0; i < 16; ++i) {
            const double a = static_cast<double>(i) * kPi / 8.0;
            add(s, x + r * sin(a), y - r * cos(a));
        }
        shapes_.push_back(s);
    }

    /// An arrow head whose base is centred on (x, y); its length is 1.2 times half its width.
    void head(double x, double y, double angle, double half = kHeadHalf) const {
        const double sa = sin(angle * kPi / 180.0);
        const double ca = cos(angle * kPi / 180.0);
        MostHudShape s;
        add(s, x + 1.2 * half * sa, y - 1.2 * half * ca);
        add(s, x + half * ca, y + half * sa);
        add(s, x - half * ca, y - half * sa);
        shapes_.push_back(s);
    }

    /// A road along a circle, from one angle down to a smaller one.
    void arc(uint8_t color, double x, double y, double r, double from, double to,
             double half = kRoadHalf) const {
        const int n = static_cast<int>(ceil((from - to) / 30.0 - 0.01));
        for (int i = 0; i < n; ++i) {
            const double a = (from - (from - to) * i / n) * kPi / 180.0;
            const double b = (from - (from - to) * (i + 1) / n - (i + 1 < n ? 2.0 : 0.0)) * kPi / 180.0;
            const double out = r + half;
            const double in = r - half;
            quad(color, x + out * sin(a), y - out * cos(a), x + out * sin(b), y - out * cos(b),
                 x + in * sin(b), y - in * cos(b), x + in * sin(a), y - in * cos(a));
        }
    }

private:
    void add(MostHudShape& s, double x, double y) const {
        const double px = mid_x_ + (mirror_ ? -x : x) * scale_;
        const double py = top_ + y * scale_;
        s.points.push_back(MostHudPoint(static_cast<int16_t>(floor(px + 0.5)),
                                        static_cast<int16_t>(floor(py + 0.5))));
    }

    std::vector<MostHudShape>& shapes_;
    double mid_x_;
    double top_;
    double scale_;
    bool mirror_;
};

void drawSharpTurn(const PictureBox& box) {  // to the right
    box.band(kMostHudColorWhite, -20.0, 114.0, -20.0, 30.0);
    box.disc(kMostHudColorWhite, -20.0, 30.0, kRoadHalf);
    box.band(kMostHudColorWhite, -20.0, 30.0, 17.0, 67.0);
    box.head(15.0, 65.0, 135.0);
}

void drawUTurn(const PictureBox& box) {  // to the left
    box.band(kMostHudColorWhite, 24.0, 114.0, 24.0, 42.0);
    box.arc(kMostHudColorWhite, 0.0, 43.0, 24.0, 90.0, -90.0);
    box.band(kMostHudColorWhite, -24.0, 42.0, -24.0, 72.0);
    box.head(-24.0, 70.0, 180.0);
}

void drawFork(const PictureBox& box) {  // the right branch
    box.band(kMostHudColorGrey, 0.0, 80.0, -34.0, 18.0);
    box.band(kMostHudColorWhite, 0.0, 114.0, 0.0, 80.0);
    box.disc(kMostHudColorWhite, 0.0, 80.0, kRoadHalf);
    box.band(kMostHudColorWhite, 0.0, 80.0, 24.0, 36.2);
    box.head(23.0, 38.0, 28.7);
}

void drawExit(const PictureBox& box) {  // off the road to the right
    box.band(kMostHudColorGrey, -20.0, 90.0, -20.0, 12.0);
    box.band(kMostHudColorWhite, -20.0, 114.0, -20.0, 84.0);
    box.disc(kMostHudColorWhite, -20.0, 84.0, kRoadHalf);
    box.band(kMostHudColorWhite, -20.0, 84.0, 18.0, 46.0);
    box.head(16.0, 48.0, 45.0);
}

void drawMerge(const PictureBox& box) {  // onto the road from the right
    box.band(kMostHudColorGrey, -10.0, 114.0, -10.0, 60.0);
    box.band(kMostHudColorWhite, 30.0, 114.0, -10.0, 66.0);
    box.disc(kMostHudColorWhite, -10.0, 66.0, kRoadHalf);
    box.band(kMostHudColorWhite, -10.0, 66.0, -10.0, 30.0);
    box.head(-10.0, 32.0, 0.0);
}

void drawPin(const PictureBox& box, double x) {
    box.quad(kMostHudColorWhite, x - 24.0, 52.0, x + 24.0, 52.0, x + 1.0, 108.0, x - 1.0, 108.0);
    box.disc(kMostHudColorWhite, x, 42.0, 26.0);
    box.disc(kMostHudColorGrey, x, 42.0, 11.0);
}

void drawFerry(const PictureBox& box) {
    box.rect(kMostHudColorWhite, -4.0, 22.0, 8.0, 44.0);
    box.rect(kMostHudColorWhite, -26.0, 42.0, 26.0, 60.0);
    box.quad(kMostHudColorWhite, -50.0, 64.0, 50.0, 64.0, 34.0, 92.0, -34.0, 92.0);
    box.rect(kMostHudColorGrey, -54.0, 98.0, 54.0, 106.0);
}

/// A digit of a seven-segment display, 12 x 22 units, centred on (x, y).
void drawDigit(const PictureBox& box, unsigned digit, double x, double y) {
    static const uint8_t kSegments[10] = {
        0x3FU, 0x06U, 0x5BU, 0x4FU, 0x66U, 0x6DU, 0x7DU, 0x07U, 0x7FU, 0x6FU
    };
    static const double kBars[7][4] = {
        {-6.0, -11.0, 6.0, -7.0}, {2.0, -11.0, 6.0, 1.0}, {2.0, -1.0, 6.0, 11.0},
        {-6.0, 7.0, 6.0, 11.0}, {-6.0, -1.0, -2.0, 11.0}, {-6.0, -11.0, -2.0, 1.0},
        {-6.0, -2.0, 6.0, 2.0}
    };
    if (digit == 1U) {
        box.rect(kMostHudColorWhite, x - 2.0, y - 11.0, x + 2.0, y + 11.0);
        return;
    }
    for (unsigned i = 0U; i < 7U; ++i) {
        if ((kSegments[digit % 10U] & (1U << i)) != 0U) {
            box.rect(kMostHudColorWhite, x + kBars[i][0], y + kBars[i][1], x + kBars[i][2],
                     y + kBars[i][3]);
        }
    }
}

/// `box` is mirrored in left-hand traffic, so the way always runs counter-clockwise in it, from the
/// entry at 180 degrees down to the exit. `plain` is not mirrored: for the exit number.
void drawRoundabout(const PictureBox& box, const PictureBox& plain, const iap2::KombiRoundabout& r) {
    static const double kY = 62.0;
    static const double kRing = 24.0;
    static const double kRingHalf = 6.0;
    static const double kHead = 18.0;
    // The exit road stays this far from the entry, so that the two do not run into each other.
    static const int kSteepest = 140;
    int exit = r.left_traffic ? -r.exit_angle : r.exit_angle;
    if (exit > 175) {
        exit = -180;  // the way back, whatever its sign
    }
    if (exit > kSteepest) {
        exit = kSteepest;
    } else if (exit < -kSteepest) {
        exit = -kSteepest;
    }
    const double end = r.has_exit_angle ? static_cast<double>(exit) : -70.0;
    box.arc(kMostHudColorGrey, 0.0, kY, kRing, end, -180.0, kRingHalf);
    box.band(kMostHudColorWhite, 0.0, 118.0, 0.0, kY + kRing);
    box.arc(kMostHudColorWhite, 0.0, kY, kRing, 180.0, end, kRingHalf);
    const double sa = sin(end * kPi / 180.0);
    const double ca = cos(end * kPi / 180.0);
    if (r.has_exit_angle) {
        box.band(kMostHudColorWhite, kRing * sa, kY - kRing * ca, 40.0 * sa, kY - 40.0 * ca);
        box.head(38.0 * sa, kY - 38.0 * ca, end, kHead);
    } else {
        box.head(kRing * sa, kY - kRing * ca, end - 90.0, kHead);  // exit not known: round the ring
    }
    if (r.exit_number >= 10U) {
        drawDigit(plain, r.exit_number / 10U, -7.0, kY);
        drawDigit(plain, r.exit_number % 10U, 5.0, kY);
    } else if (r.exit_number > 0U) {
        drawDigit(plain, r.exit_number, 0.0, kY);
    }
}

bool ethernetKombiPresent(const std::string& ip) {
#ifdef _WIN32
    (void)ip;
    return false;
#else
    if (ip.empty()) {
        return false;
    }
    std::vector<uint8_t> raw;
    if (readFileBounded("/proc/net/arp", 65536U, raw) != kFileReadOk || raw.empty()) {
        return false;
    }
    return arpTableHasCompleteEntry(std::string(raw.begin(), raw.end()), ip);
#endif
}

}  // namespace

bool parseMostCentralRegistry(const uint8_t* data,
                              size_t len,
                              uint8_t fblock,
                              uint8_t inst,
                              uint16_t& addr_out) {
    if (data == NULL || len < 4U) {
        return false;
    }
    for (size_t off = 0U; off + 4U <= len; off += 4U) {
        if (data[off + 2U] == fblock && data[off + 3U] == inst) {
            addr_out = readU16Be(data + off);
            return addr_out != 0U;
        }
    }
    return false;
}

bool parseMostHudFieldSize(const uint8_t* data,
                           size_t len,
                           uint16_t& field_out,
                           MostHudFieldSize& size_out) {
    if (data == NULL || len < 6U) {
        return false;
    }
    field_out = readU16Be(data);
    size_out.w = readU16Be(data + len - 4U);
    size_out.h = readU16Be(data + len - 2U);
    return field_out >= 1U && field_out <= 6U;
}

bool validateMostHudSizes(const MostHudFieldSize sizes[6], std::string* reason_out) {
    for (size_t i = 0U; i < 6U; ++i) {
        if (sizes[i].w == 0U || sizes[i].h == 0U) {
            if (reason_out != NULL) {
                char buf[64];
                snprintf(buf, sizeof(buf), "field %u has zero dimensions",
                         static_cast<unsigned>(i + 1U));
                *reason_out = buf;
            }
            return false;
        }
    }
    const MostHudFieldSize& a = sizes[4];
    const MostHudFieldSize& b = sizes[5];
    if (a.w != b.w || a.h != b.h) {
        if (reason_out != NULL) {
            *reason_out = "picture buffers 5 and 6 have mismatched dimensions";
        }
        return false;
    }
    if (a.w < 64U || a.h < 48U) {
        if (reason_out != NULL) {
            *reason_out = "picture buffers too small for arrow rendering";
        }
        return false;
    }
    return true;
}

bool arpTableHasCompleteEntry(const std::string& arp_text, const std::string& ip) {
    if (ip.empty()) {
        return false;
    }
    std::istringstream iss(arp_text);
    std::string line;
    while (std::getline(iss, line)) {
        std::istringstream cols(line);
        std::string addr, hw_type, flags;
        if (!(cols >> addr >> hw_type >> flags)) {
            continue;
        }
        if (addr == ip) {
            unsigned fl = 0U;
            if (sscanf(flags.c_str(), "%x", &fl) == 1 && (fl & 0x2U) != 0U) {
                return true;
            }
        }
    }
    return false;
}

MostHudCall makeHudShowCall(uint16_t field, bool visible) {
    std::vector<uint8_t> d;
    pushBe16(d, field);
    d.push_back(visible ? 1U : 0U);
    return MostHudCall(static_cast<uint16_t>(kMostHudShow), d);
}

MostHudCall makeHudSwapCall(uint16_t hide_field, uint16_t show_field) {
    std::vector<uint8_t> d;
    pushBe16(d, hide_field);
    pushBe16(d, show_field);
    return MostHudCall(static_cast<uint16_t>(kMostHudSwap), d);
}

MostHudCall makeHudTextCall(uint16_t field, const std::string& utf8) {
    std::vector<uint8_t> d;
    pushBe16(d, field);
    d.push_back(0x00U);  // UTF-16BE string prefix
    appendUtf16Be(d, utf8, 48U);
    d.push_back(0x00U);
    d.push_back(0x00U);
    return MostHudCall(static_cast<uint16_t>(kMostHudText), d);
}

MostHudCall makeHudEmptyCall(uint16_t field) {
    std::vector<uint8_t> d;
    pushBe16(d, field);
    return MostHudCall(static_cast<uint16_t>(kMostHudEmpty), d);
}

MostHudCall makeHudSizeCall(uint16_t field) {
    std::vector<uint8_t> d;
    pushBe16(d, field);
    d.push_back(0x01U);
    return MostHudCall(static_cast<uint16_t>(kMostHudSize), d);
}

/// A 2018 F31 with factory navigation refused the call above and answered this one (#91).
MostHudCall makeHudBareSizeCall(uint16_t field) {
    std::vector<uint8_t> d;
    pushBe16(d, field);
    return MostHudCall(static_cast<uint16_t>(kMostHudSize), d);
}

std::vector<MostHudShape> buildKombiArrowShapes(iap2::KombiDirection dir, uint16_t w, uint16_t h,
                                                const iap2::KombiRoundabout& roundabout) {
    std::vector<MostHudShape> shapes;
    if (dir == iap2::kKombiDirNone || w < 32U || h < 32U) {
        return shapes;
    }
    switch (dir) {
        case iap2::kKombiDirStraight:
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.44, 0.36, 0.56, 0.36, 0.56, 0.88, 0.44, 0.88, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.50, 0.12, 0.72, 0.40, 0.28, 0.40, w, h));
            break;
        case iap2::kKombiDirLeft:
        case iap2::kKombiDirLeftAtEnd:
            if (dir == iap2::kKombiDirLeftAtEnd) {
                shapes.push_back(makeQuad(kMostHudColorGrey, 0.62, 0.36, 0.86, 0.36, 0.86, 0.50, 0.62, 0.50, w, h));
            }
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.54, 0.36, 0.66, 0.36, 0.66, 0.88, 0.54, 0.88, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.34, 0.36, 0.66, 0.36, 0.66, 0.50, 0.34, 0.50, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.14, 0.43, 0.38, 0.22, 0.38, 0.64, w, h));
            break;
        case iap2::kKombiDirRight:
        case iap2::kKombiDirRightAtEnd:
            if (dir == iap2::kKombiDirRightAtEnd) {
                shapes.push_back(makeQuad(kMostHudColorGrey, 0.14, 0.36, 0.38, 0.36, 0.38, 0.50, 0.14, 0.50, w, h));
            }
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.34, 0.36, 0.46, 0.36, 0.46, 0.88, 0.34, 0.88, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.34, 0.36, 0.66, 0.36, 0.66, 0.50, 0.34, 0.50, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.86, 0.43, 0.62, 0.22, 0.62, 0.64, w, h));
            break;
        case iap2::kKombiDirSlightLeft:
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.48, 0.52, 0.60, 0.52, 0.60, 0.88, 0.48, 0.88, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.30, 0.28, 0.42, 0.24, 0.60, 0.54, 0.48, 0.58, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.20, 0.16, 0.48, 0.20, 0.28, 0.44, w, h));
            break;
        case iap2::kKombiDirSlightRight:
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.40, 0.52, 0.52, 0.52, 0.52, 0.88, 0.40, 0.88, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.58, 0.24, 0.70, 0.28, 0.52, 0.58, 0.40, 0.54, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.80, 0.16, 0.72, 0.44, 0.52, 0.20, w, h));
            break;
        case iap2::kKombiDirSharpLeft:
        case iap2::kKombiDirSharpRight:
            drawSharpTurn(PictureBox(shapes, w, h, dir == iap2::kKombiDirSharpLeft));
            break;
        case iap2::kKombiDirUTurnLeft:
        case iap2::kKombiDirUTurnRight:
            drawUTurn(PictureBox(shapes, w, h, dir == iap2::kKombiDirUTurnRight));
            break;
        case iap2::kKombiDirKeepLeft:
        case iap2::kKombiDirKeepRight:
            drawFork(PictureBox(shapes, w, h, dir == iap2::kKombiDirKeepLeft));
            break;
        case iap2::kKombiDirExitLeft:
        case iap2::kKombiDirExitRight:
            drawExit(PictureBox(shapes, w, h, dir == iap2::kKombiDirExitLeft));
            break;
        case iap2::kKombiDirMergeFromLeft:
        case iap2::kKombiDirMergeFromRight:
            drawMerge(PictureBox(shapes, w, h, dir == iap2::kKombiDirMergeFromLeft));
            break;
        case iap2::kKombiDirRoundabout:
            drawRoundabout(PictureBox(shapes, w, h, roundabout.left_traffic),
                           PictureBox(shapes, w, h, false), roundabout);
            break;
        case iap2::kKombiDirDestination:
            drawPin(PictureBox(shapes, w, h, false), 0.0);
            break;
        case iap2::kKombiDirDestinationLeft:
        case iap2::kKombiDirDestinationRight: {
            const PictureBox box(shapes, w, h, dir == iap2::kKombiDirDestinationLeft);
            box.band(kMostHudColorGrey, -34.0, 114.0, -34.0, 12.0);
            drawPin(box, 14.0);
            break;
        }
        case iap2::kKombiDirFerry:
            drawFerry(PictureBox(shapes, w, h, false));
            break;
        default:
            break;
    }
    return shapes;
}

void appendPictureDrawCalls(const std::vector<MostHudShape>& shapes,
                            uint16_t buffer_field,
                            std::vector<MostHudCall>& out) {
    out.push_back(makeHudEmptyCall(buffer_field));
    {
        std::vector<uint8_t> lw;
        pushBe16(lw, buffer_field);
        lw.push_back(0x00U);  // zero border line width on 6WA
        out.push_back(MostHudCall(static_cast<uint16_t>(kMostHudLineWidth), lw));
    }
    uint8_t active_color = 0xFFU;
    for (size_t i = 0U; i < shapes.size(); ++i) {
        const MostHudShape& s = shapes[i];
        if (s.points.size() < 3U || s.points.size() > 32U) {
            continue;
        }
        if (s.color != active_color) {
            std::vector<uint8_t> c;
            pushBe16(c, buffer_field);
            c.push_back(s.color);
            out.push_back(MostHudCall(static_cast<uint16_t>(kMostHudColor), c));
            active_color = s.color;
        }
        std::vector<uint8_t> p;
        pushBe16(p, buffer_field);
        pushBe16(p, static_cast<uint16_t>(i));  // 16-bit polygon index
        p.push_back(0x03U);                     // filled polygon
        p.push_back(static_cast<uint8_t>(s.points.size()));
        for (size_t j = 0U; j < s.points.size(); ++j) {
            pushBe16(p, static_cast<uint16_t>(s.points[j].x));
            pushBe16(p, static_cast<uint16_t>(s.points[j].y));
        }
        out.push_back(MostHudCall(static_cast<uint16_t>(kMostHudPolygon), p));
    }
}

void buildHudViewCalls(const MostHudView& view,
                       const MostHudView* prev_shown,
                       MostHudFieldSize pic_size,
                       uint16_t& visible_pic_in_out,
                       std::vector<MostHudCall>& out,
                       const MostHudLayout& layout) {
    if (prev_shown == NULL || !prev_shown->samePicture(view)) {
        const uint16_t cur_vis = (visible_pic_in_out == layout.pic_b) ? layout.pic_b : layout.pic_a;
        const uint16_t hidden = (cur_vis == layout.pic_a) ? layout.pic_b : layout.pic_a;
        const std::vector<MostHudShape> shapes =
            buildKombiArrowShapes(view.direction, pic_size.w, pic_size.h, view.roundabout);
        if (shapes.empty()) {
            out.push_back(makeHudShowCall(layout.pic_a, false));
            out.push_back(makeHudShowCall(layout.pic_b, false));
        } else {
            appendPictureDrawCalls(shapes, hidden, out);
            out.push_back(makeHudSwapCall(cur_vis, hidden));
            out.push_back(makeHudEmptyCall(cur_vis));
            visible_pic_in_out = hidden;
        }
    }
    appendTextCalls(layout.street, view.street, prev_shown != NULL ? &prev_shown->street : NULL, out);
    appendTextCalls(layout.distance, view.distance,
                    prev_shown != NULL ? &prev_shown->distance : NULL, out);
    appendTextCalls(layout.unit, view.unit, prev_shown != NULL ? &prev_shown->unit : NULL, out);
    if (prev_shown == NULL) {
        out.push_back(makeHudShowCall(layout.frame, true));
    }
}

void buildHudClearCalls(std::vector<MostHudCall>& out, const MostHudLayout& layout) {
    out.push_back(makeHudShowCall(layout.frame, false));
    out.push_back(makeHudShowCall(layout.pic_a, false));
    out.push_back(makeHudShowCall(layout.pic_b, false));
    out.push_back(makeHudEmptyCall(layout.pic_a));
    out.push_back(makeHudEmptyCall(layout.pic_b));
    out.push_back(makeHudShowCall(layout.street, false));
    out.push_back(makeHudShowCall(layout.distance, false));
    out.push_back(makeHudShowCall(layout.unit, false));
}

KombiMostHud::KombiMostHud(const KombiMostConfig& cfg)
    : cfg_(cfg),
      input_mu_(),
      has_guidance_(false),
      pending_view_(),
      input_gen_(0U),
      session_ended_flag_(false),
      hold_ms_(0U),
      guidance_msgs_(0U),
      other_msgs_(0U),
      ethernet_cluster_(false),
      phase_(kPhaseIdle),
      hud_addr_(0U),
      reg_shadowed_(false),
      hud_shadowed_(false),
      nav_shadowed_(false),
      nav_variant_loaded_(false),
      nav_variant_(-1),
      registry_has_nav_(false),
      layout_(),
      sizes_refused_(0U),
      sizes_wrong_parameter_(0U),
      sizes_unavailable_(0U),
      bare_sizes_(false),
      can_flush_(false),
      phase_since_ms_(0U),
      last_tick_ms_(0U),
      last_send_ms_(0U),
      last_policy_check_ms_(0U),
      seen_input_gen_(0U),
      gap_since_ms_(0U),
      consecutive_timeouts_(0U),
      allowed_(true),
      showing_(false),
      has_shown_view_(false),
      shown_view_(),
      visible_pic_(layout_.pic_b),
      hidden_(false),
      hidden_at_ms_(0U),
      hidden_wait_ms_(kHiddenMs),
      restored_(false),
      restored_at_ms_(0U),
      last_moved_payload_(),
      status_since_ms_(0U),
      status_guidance_base_(0U),
      status_other_base_(0U),
      status_redraws_(0U),
      status_shows_(0U),
      status_calls_(0U),
      status_answers_(0U),
      status_timeouts_(0U),
      status_offers_(0U),
      cluster_msgs_logged_(0U),
      create_step_(0),
      create_at_ms_(0U),
      create_sent_at_ms_(0U),
      create_tried_(false),
      create_undone_(false),
      nav_registered_(false),
      packet_copies_(false),
      packet_open_(false),
      cff_pending_(false),
      cff_answered_(false),
      fields_created_(false),
      adopting_(false),
      tearing_(false),
      tear_step_(0),
      tear_at_ms_(0U),
      tear_why_(),
      released_count_(0U),
      releases_ok_(0U),
      releases_refused_(0U),
      retry_after_undo_(false),
      resume_after_off_(false),
      paused_by_timeouts_(false),
      paused_at_ms_(0U),
      sizes_missing_(false),
      offered_while_stopped_(false),
      size_retries_(0U),
      size_refusals_logged_(0U),
      create_sent_(false),
      adds_sent_(false),
      channel_(0U),
      creates_logged_(0U),
      send_failures_(0U),
      flush_failures_(0U),
      send_queue_(),
      in_flight_() {
    for (size_t i = 0U; i < 6U; ++i) {
        sizes_received_[i] = false;
        created_id_[i] = 0U;
        created_state_[i] = kObjNone;
        add_state_[i] = kObjNone;
    }
}

KombiMostHud::~KombiMostHud() {}

void KombiMostHud::updateGuidance(const iap2::RouteGuidanceSnapshot& snap) {
    LockGuard lock(input_mu_);
    ++input_gen_;
    if (snap.active && snap.direction == iap2::kKombiDirNone && !snap.maneuver_known && has_guidance_) {
        return;  // the next maneuver is named but its data is still on the way: keep the last one
    }
    has_guidance_ = snap.active && snap.direction != iap2::kKombiDirNone;
    if (!has_guidance_) {
        hold_ms_ = (snap.route_state == 3U || snap.route_state == 4U) ? kGuidanceLoadingMs
                                                                      : kGuidanceGapMs;
        return;
    }
    hold_ms_ = 0U;
    pending_view_.direction = snap.direction;
    pending_view_.roundabout = snap.roundabout;
    pending_view_.distance = snap.distance;
    pending_view_.unit = snap.unit;
    pending_view_.street = snap.street;
}

void KombiMostHud::noteIap2Message(bool route_guidance) {
    LockGuard lock(input_mu_);
    ++(route_guidance ? guidance_msgs_ : other_msgs_);
}

void KombiMostHud::noteEthernetCluster() {
    LockGuard lock(input_mu_);
    ethernet_cluster_ = true;
}

void KombiMostHud::onSessionEnded() {
    LockGuard lock(input_mu_);
    has_guidance_ = false;
    hold_ms_ = 0U;
    pending_view_ = MostHudView();
    session_ended_flag_ = true;
    ++input_gen_;
}

int KombiMostHud::fieldIndexForId(uint16_t field_id) const {
    if (field_id == layout_.frame) return 0;
    if (field_id == layout_.street) return 1;
    if (field_id == layout_.distance) return 2;
    if (field_id == layout_.unit) return 3;
    if (field_id == layout_.pic_a) return 4;
    if (field_id == layout_.pic_b) return 5;
    return -1;
}

bool KombiMostHud::wants(const VmostMsgView& m) const {
    if (m.fblock == kMostRegistryFblock && m.inst == kMostRegistryInst &&
        m.fkt == kMostRegistryFkt) {
        return true;
    }
    if (m.fblock == kMostHudFblock && m.inst == kMostHudInst) {
        return true;
    }
    if (m.fblock == kMostNavFblock && m.inst == kMostNavInst &&
        m.fkt == kMostNavMovedFkt) {
        return true;
    }
    // Whatever else the cluster sends to the 52/00 we registered: read for the log only.
    return nav_registered_ && m.fblock == kMostNavFblock && m.inst == kMostNavInst &&
           hud_addr_ != 0U && m.addr == hud_addr_;
}

void KombiMostHud::logClusterMessage(const char* what, const VmostMsgView& m) {
    if (cluster_msgs_logged_ >= kClusterMsgsLoggedLimit) {
        return;
    }
    ++cluster_msgs_logged_;
    CARPLAY_LOG_INFO("kombi", "%s: %02x/%02x fkt=0x%03x op=0x%x len=%u data=[%s]%s", what,
                     static_cast<unsigned>(m.fblock),
                     static_cast<unsigned>(m.inst),
                     static_cast<unsigned>(m.fkt),
                     static_cast<unsigned>(m.op),
                     static_cast<unsigned>(m.len),
                     hexBytes(m.data, m.len).c_str(),
                     cluster_msgs_logged_ == kClusterMsgsLoggedLimit ? " (suppressing further logs)"
                                                                     : "");
}

void KombiMostHud::logStatus(uint32_t now_ms, uint32_t guidance_msgs, uint32_t other_msgs) {
    if (status_since_ms_ != 0U && static_cast<uint32_t>(now_ms - status_since_ms_) < kStatusLogMs) {
        return;
    }
    if (status_since_ms_ != 0U) {
        CARPLAY_LOG_INFO("kombi",
                         "last %u s: phone sent %u guidance / %u other messages; cluster: %u redraws, "
                         "%u show calls, %u calls sent, %u answers, %u timeouts, %u queued, %u offers",
                         static_cast<unsigned>((now_ms - status_since_ms_) / 1000U),
                         static_cast<unsigned>(guidance_msgs - status_guidance_base_),
                         static_cast<unsigned>(other_msgs - status_other_base_),
                         status_redraws_, status_shows_, status_calls_, status_answers_,
                         status_timeouts_, static_cast<unsigned>(send_queue_.size()), status_offers_);
    }
    status_since_ms_ = now_ms != 0U ? now_ms : 1U;
    status_guidance_base_ = guidance_msgs;
    status_other_base_ = other_msgs;
    status_redraws_ = 0U;
    status_shows_ = 0U;
    status_calls_ = 0U;
    status_answers_ = 0U;
    status_timeouts_ = 0U;
    status_offers_ = 0U;
}

void KombiMostHud::onMessage(const VmostMsgView& m) {
    if (phase_ == kPhaseLookup && m.fblock == kMostRegistryFblock &&
        m.fkt == kMostRegistryFkt && m.op == kMostOpStatus) {
        registry_has_nav_ = registryHasAnyFblock(m.data, m.len, kMostNavFblock);
        uint16_t addr = 0U;
        if (parseMostCentralRegistry(m.data, m.len, kMostHudFblock, kMostHudInst, addr)) {
            hud_addr_ = addr;
            phase_ = kPhaseSizing;
            phase_since_ms_ = last_tick_ms_;
            CARPLAY_LOG_INFO("kombi",
                             "MOST HUD_Terminal found at 0x%04x (registry 0x52=%d, nav_var=%d); querying field sizes",
                             static_cast<unsigned>(hud_addr_),
                             registry_has_nav_ ? 1 : 0,
                             nav_variant_);
            askAllSizes();
        } else {
            phase_ = kPhaseAbsent;
            CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal not present in CentralRegistry");
        }
        return;
    }

    if (m.fblock == kMostNavFblock && m.inst == kMostNavInst && m.fkt != kMostNavMovedFkt) {
        logClusterMessage("cluster message to our 52/00, not answered", m);
        return;
    }
    if (m.fblock == kMostNavFblock && m.inst == kMostNavInst && m.fkt == kMostNavMovedFkt) {
        // Cluster's guidance display offer to our registered 52/00: match cluster address & inst 0 only.
        if (nav_registered_ && m.op == kMostOpStartResult && hud_addr_ != 0U &&
            m.addr == hud_addr_) {
            cff_pending_ = true;
            ++status_offers_;
            logClusterMessage("cluster offers its guidance display", m);
            return;
        }
        if (phase_ != kPhaseCreating && hud_addr_ != 0U && m.addr == hud_addr_ &&
            m.data != NULL && m.len > 0U) {
            if (phase_ == kPhaseStopped && sizes_missing_ && !offered_while_stopped_) {
                offered_while_stopped_ = true;
                paused_at_ms_ = last_tick_ms_;
            }
            std::vector<uint8_t> cur(m.data, m.data + m.len);
            if (!last_moved_payload_.empty() && cur != last_moved_payload_ &&
                phase_ == kPhaseReady) {
                CARPLAY_LOG_INFO("kombi", "cluster/HUD guidance display switched; re-querying sizes");
                phase_ = kPhaseSizing;
                phase_since_ms_ = last_tick_ms_;
                has_shown_view_ = false;
                askAllSizes();
            }
            last_moved_payload_.swap(cur);
        }
        return;
    }

    if (m.fblock != kMostHudFblock || m.inst != kMostHudInst) {
        return;
    }

    const bool is_answer =
        (m.op == kMostOpResultAck || m.op == kMostOpErrorAck || m.op == kMostOpError);

    if (hidesOurs(m)) {
        logClusterMessage("another program hid the guidance", m);
        noteHidden();
        return;
    }

    // Creation answers (0x200): also processed after undo started so late arrivals get released.
    if (m.fkt == kMostHudCreate && is_answer && create_sent_) {
        const uint16_t handle = (m.data != NULL && m.len >= 2U) ? readU16Be(m.data) : 0U;
        for (size_t i = 0U; i < 6U; ++i) {
            if (handle != kCreateHandles[i] || created_state_[i] != kObjSent) {
                continue;
            }
            if (m.op == kMostOpResultAck && m.data != NULL && m.len >= 4U) {
                created_id_[i] = readU16Be(m.data + 2U);
                created_state_[i] = kObjCreated;
            } else if (m.op != kMostOpResultAck) {
                created_state_[i] = kObjRefused;
            }
            break;
        }
        return;
    }

    // FrameAddItem answers (0x22B): match echoed [frame][child] or oldest waiting on refusal.
    if (m.fkt == kMostHudFrameAdd && is_answer && adds_sent_) {
        for (size_t i = 1U; i < 6U; ++i) {
            if (add_state_[i] != kObjSent) {
                continue;
            }
            if (m.op != kMostOpResultAck) {
                add_state_[i] = kObjRefused;
                break;
            }
            if (m.data != NULL && m.len >= 4U &&
                readU16Be(m.data) == created_id_[0] &&
                readU16Be(m.data + 2U) == created_id_[i]) {
                add_state_[i] = kObjCreated;
                break;
            }
        }
        return;
    }

    // Release answers (0x203): counted for the undo summary log.
    if (m.fkt == kMostHudRelease && is_answer &&
        (create_sent_ || adopting_ || fields_created_ || released_count_ > 0U)) {
        if (m.op == kMostOpResultAck) {
            ++releases_ok_;
        } else {
            ++releases_refused_;
        }
        return;
    }

    if (is_answer) {
        // One lost answer must not keep every later call waiting: match the oldest of this function.
        for (std::deque<PendingCall>::iterator it = in_flight_.begin(); it != in_flight_.end(); ++it) {
            if (it->call.fkt == m.fkt) {
                in_flight_.erase(it);
                break;
            }
        }
        ++status_answers_;
        consecutive_timeouts_ = 0U;

        if (m.fkt == kMostHudSize && phase_ == kPhaseSizing) {
            if (m.op == kMostOpResultAck) {
                uint16_t field = 0U;
                MostHudFieldSize sz;
                if (parseMostHudFieldSize(m.data, m.len, field, sz)) {
                    const int idx = fieldIndexForId(field);
                    if (idx >= 0 && idx < 6) {
                        CARPLAY_LOG_INFO("kombi", "HUD_Terminal field %u size %ux%u",
                                         static_cast<unsigned>(field),
                                         static_cast<unsigned>(sz.w),
                                         static_cast<unsigned>(sz.h));
                        sizes_[idx] = sz;
                        sizes_received_[idx] = true;
                    }
                }
            } else {
                ++sizes_refused_;
                if (m.op == kMostOpError && m.data != NULL && m.len == 1U &&
                    m.data[0] == kMostWrongParameter) {
                    ++sizes_wrong_parameter_;
                }
                // The code comes after the field's handle, or alone.
                if (m.data != NULL && ((m.len == 3U && m.data[2] == kMostUnavailable) ||
                                       (m.len == 1U && m.data[0] == kMostUnavailable))) {
                    ++sizes_unavailable_;
                }
                if (size_refusals_logged_ < kSizeRefusalsLogged) {
                    ++size_refusals_logged_;
                    CARPLAY_LOG_INFO("kombi", "HUD_Terminal refused a field size: op=0x%x data=[%s]",
                                     static_cast<unsigned>(m.op), hexBytes(m.data, m.len).c_str());
                }
            }
            size_t received = 0U;
            for (size_t i = 0U; i < 6U; ++i) {
                if (sizes_received_[i]) {
                    ++received;
                }
            }
            if (bare_sizes_) {
                if (received >= 6U || sizes_refused_ > 0U) {
                    onSizesComplete(last_tick_ms_);
                } else {
                    askNextBareSize();
                }
            } else if (sizes_wrong_parameter_ >= 6U && !fields_created_ && !mayCreate()) {
                CARPLAY_LOG_INFO("kombi", "HUD_Terminal: asking for the field sizes by handle alone");
                bare_sizes_ = true;
                sizes_refused_ = 0U;
                phase_since_ms_ = last_tick_ms_;
                askNextBareSize();
            } else if (mayAskInPackets()) {
                CARPLAY_LOG_INFO("kombi", "HUD_Terminal: asking for the field sizes in packets");
                channel_ = kPacketChannel;
                phase_since_ms_ = last_tick_ms_;
                askAllSizes();
            } else if (received + sizes_refused_ >= 6U) {
                onSizesComplete(last_tick_ms_);
            }
            return;
        }

        if (m.op == kMostOpErrorAck || m.op == kMostOpError) {
            CARPLAY_LOG_WARN("kombi",
                             "HUD_Terminal error: addr=0x%04x fkt=0x%03x op=0x%x len=%u data=[%s]",
                             static_cast<unsigned>(m.addr),
                             static_cast<unsigned>(m.fkt),
                             static_cast<unsigned>(m.op),
                             static_cast<unsigned>(m.len),
                             hexBytes(m.data, m.len).c_str());
            // N2: if the cluster refused a drawing call while using fields we created/adopted,
            // undo them so the next session can create or re-adopt cleanly.
            if (fields_created_) {
                showing_ = false;
                has_shown_view_ = false;
                setMarker(false);
                send_queue_.clear();
                in_flight_.clear();
                undoCreate("removed after a cluster refusal");
                phase_ = kPhaseStopped;
            } else {
                stopWithReason("cluster refused HUD_Terminal call");
            }
            return;
        }
    } else if (m.op == kMostOpStartResultAck && phase_ == kPhaseReady && showing_) {
        // Another client (BMW OEM navigation) is writing to HUD_Terminal: yield without clearing.
        if (in_flight_.empty() || in_flight_.front().call.fkt != m.fkt) {
            showing_ = false;
            has_shown_view_ = false;
            setMarker(false);
            stopWithReason("external navigation active on HUD_Terminal");
        }
    } else if (m.addr == hud_addr_ && hud_addr_ != 0U && m.op != kMostOpStartResultAck &&
               m.op != kMostOpProcessingAck) {
        logClusterMessage("cluster message without a call of ours", m);
    }
}

int KombiMostHud::dueInMs(uint32_t now_ms) const {
    if (cff_pending_ || tearing_ || phase_ == kPhaseCreating) {
        return 20;
    }
    if (!send_queue_.empty() && in_flight_.size() < kMaxInFlightCalls) {
        const uint32_t elapsed = static_cast<uint32_t>(now_ms - last_send_ms_);
        return (elapsed >= kMinCallSpacingMs) ? 0 : static_cast<int>(kMinCallSpacingMs - elapsed);
    }
    return 100;
}

void KombiMostHud::loadNavigationVariant() {
    if (nav_variant_loaded_) {
        return;
    }
    nav_variant_loaded_ = true;
    nav_variant_ = -1;
    if (cfg_.navigation_file.empty()) {
        return;
    }
    std::vector<uint8_t> raw;
    if (readFileBounded(cfg_.navigation_file, 32U, raw) == kFileReadOk && !raw.empty()) {
        const std::string text(raw.begin(), raw.end());
        int v = -1;
        if (parseNavigationVariant(text.c_str(), v)) {
            nav_variant_ = v;
        }
    }
}

bool KombiMostHud::withoutNavigation() const {
    return nav_variant_ >= 0 && !factoryNavigation(nav_variant_);
}

bool KombiMostHud::isAllowedNow(uint32_t now_ms) {
    if (!cfg_.enabled) {
        return false;
    }
    {
        LockGuard lock(input_mu_);
        if (ethernet_cluster_) {
            allowed_ = false;
            return false;
        }
    }
    if (last_policy_check_ms_ != 0U &&
        static_cast<uint32_t>(now_ms - last_policy_check_ms_) < kPolicyRecheckMs) {
        return allowed_;
    }
    last_policy_check_ms_ = now_ms;
    if (!cfg_.off_file.empty() && pathExists(cfg_.off_file)) {
        allowed_ = false;
        return false;
    }
    if (ethernetKombiPresent(cfg_.ethernet_kombi_ip)) {
        allowed_ = false;
        return false;
    }
    allowed_ = true;
    return true;
}

void KombiMostHud::setMarker(bool up) {
    if (cfg_.marker_file.empty()) {
        return;
    }
    if (up) {
        const uint8_t one[2] = {'1', '\n'};
        writeFileAtomic(cfg_.marker_file, one, sizeof(one));
    } else {
        removeFile(cfg_.marker_file);
    }
}

void KombiMostHud::enqueueCalls(const std::vector<MostHudCall>& calls) {
    for (size_t i = 0U; i < calls.size(); ++i) {
        send_queue_.push_back(calls[i]);
    }
}

void KombiMostHud::askAllSizes() {
    for (size_t i = 0U; i < 6U; ++i) {
        sizes_received_[i] = false;
        sizes_[i] = MostHudFieldSize();
    }
    sizes_refused_ = 0U;
    sizes_wrong_parameter_ = 0U;
    sizes_unavailable_ = 0U;
    bare_sizes_ = false;
    const uint16_t ids[6] = {
        layout_.frame, layout_.street, layout_.distance,
        layout_.unit, layout_.pic_a, layout_.pic_b
    };
    std::vector<MostHudCall> calls;
    for (size_t i = 0U; i < 6U; ++i) {
        calls.push_back(makeHudSizeCall(ids[i]));
    }
    enqueueCalls(calls);
}

/// The next field without a size; the one after it only follows its answer.
void KombiMostHud::askNextBareSize() {
    const uint16_t ids[6] = {
        layout_.frame, layout_.street, layout_.distance,
        layout_.unit, layout_.pic_a, layout_.pic_b
    };
    for (size_t i = 0U; i < 6U; ++i) {
        if (!sizes_received_[i]) {
            send_queue_.push_back(makeHudBareSizeCall(ids[i]));
            return;
        }
    }
}

/// Only where BMW's navigation is not known to be missing: the packet connection to the cluster is its own.
bool KombiMostHud::mayAskInPackets() const {
    return sizes_unavailable_ >= 6U && channel_ == 0U && can_flush_ && !fields_created_ && !withoutNavigation();
}

/// The cluster's answer to a call that hides the frame or a text we show, and no such call of ours waits for one. It
/// repeats the call's parameters. The other program's calls themselves are not passed on to us.
bool KombiMostHud::hidesOurs(const VmostMsgView& m) const {
    if (phase_ != kPhaseReady || !showing_ || m.fkt != kMostHudShow || m.op != kMostOpResultAck ||
        m.data == NULL || m.len < 3U || m.data[2] != 0U) {
        return false;
    }
    const uint16_t field = readU16Be(m.data);
    if (field != layout_.frame && !(field == layout_.street && !shown_view_.street.empty()) &&
        !(field == layout_.distance && !shown_view_.distance.empty()) &&
        !(field == layout_.unit && !shown_view_.unit.empty())) {
        return false;
    }
    for (std::deque<PendingCall>::const_iterator it = in_flight_.begin(); it != in_flight_.end(); ++it) {
        const MostHudCall& c = it->call;
        if (c.fkt == kMostHudShow && c.data.size() >= 3U && readU16Be(&c.data[0]) == field && c.data[2] == 0U) {
            return false;
        }
    }
    return true;
}

void KombiMostHud::noteHidden() {
    if (!hidden_) {
        const bool insists =
            restored_ && static_cast<uint32_t>(last_tick_ms_ - restored_at_ms_) < kInsistsMs;
        hidden_wait_ms_ = insists ? std::min(2U * hidden_wait_ms_, kHiddenMaxMs) : kHiddenMs;
    }
    hidden_ = true;
    hidden_at_ms_ = last_tick_ms_;
}

void KombiMostHud::onSizesComplete(uint32_t now_ms) {
    bool all_in = true;
    for (size_t i = 0U; i < 6U; ++i) {
        if (!sizes_received_[i]) {
            all_in = false;
            break;
        }
    }
    std::string why;
    const bool valid = all_in && validateMostHudSizes(sizes_, &why);
    if (valid && mayAdopt()) {
        // Fields already exist on a car coded without BMW navigation (left by a previous run):
        // register 52/00 and open the packet connection so the cluster displays them.
        startCreate(now_ms, true);
        return;
    }
    if (valid) {
        phase_ = kPhaseReady;
        CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal ready (pic %ux%u, created=%d)",
                         static_cast<unsigned>(sizes_[4].w),
                         static_cast<unsigned>(sizes_[4].h),
                         fields_created_ ? 1 : 0);
        return;
    }
    if (why.empty()) {
        why = "field sizes missing or refused";
    }
    if (fields_created_) {
        undoCreate("removed, their sizes unusable: " + why);
        layout_ = MostHudLayout();
        phase_ = kPhaseStopped;
        return;
    }
    if (mayCreate()) {
        startCreate(now_ms, false);
        return;
    }
    stopWithReason(why.c_str());
    // BMW's navigation makes the fields, perhaps later than CarPlay's guidance starts (#91).
    sizes_missing_ = true;
    paused_at_ms_ = now_ms;
}

void KombiMostHud::startLookup(uint32_t now_ms, VmostPort& port) {
    loadNavigationVariant();
    can_flush_ = port.canFlush();
    if (!fields_created_) {
        channel_ = 0U;
    }
    if (!reg_shadowed_) {
        reg_shadowed_ = port.shadowRegister(kMostRegistryFblock, kMostRegistryInst);
    }
    if (!hud_shadowed_) {
        hud_shadowed_ = port.shadowRegister(kMostHudFblock, kMostHudInst);
    }
    if (!nav_shadowed_ && !nav_registered_) {
        nav_shadowed_ = port.shadowRegister(kMostNavFblock, kMostNavInst);
    }
    static const uint8_t dummy[2] = {0U, 0U};
    VmostMsgOut m;
    buildVmostGet(m, kMostRegistryFblock, kMostRegistryInst, kMostRegistryFkt, dummy, 0U);
    m.addr = kMostRegistryAddr;
    if (port.send(m)) {
        phase_ = kPhaseLookup;
        phase_since_ms_ = now_ms;
    } else {
        phase_ = kPhaseAbsent;
    }
}

void KombiMostHud::expireTimeouts(uint32_t now_ms) {
    while (!in_flight_.empty() &&
           static_cast<uint32_t>(now_ms - in_flight_.front().sent_ms) >= kAnswerTimeoutMs) {
        in_flight_.pop_front();
        ++status_timeouts_;
        ++consecutive_timeouts_;
        if (consecutive_timeouts_ >= kMaxConsecutiveTimeouts) {
            pauseForTimeouts("5 consecutive HUD_Terminal calls timed out", now_ms);
            return;
        }
    }
    if (phase_ == kPhaseLookup &&
        static_cast<uint32_t>(now_ms - phase_since_ms_) >= kAnswerTimeoutMs) {
        pauseForTimeouts("CentralRegistry lookup timed out", now_ms);
    } else if (phase_ == kPhaseSizing &&
               static_cast<uint32_t>(now_ms - phase_since_ms_) >= kAnswerTimeoutMs) {
        onSizesComplete(now_ms);
    }
}

void KombiMostHud::noteSendFailure(const char* what) {
    unsigned& n = (strcmp(what, "call") == 0) ? send_failures_ : flush_failures_;
    if (++n <= kFailuresLoggedLimit) {
        CARPLAY_LOG_WARN("kombi", "vmostd refused %s%s", what,
                         n == kFailuresLoggedLimit ? " (suppressing further logs)" : "");
    }
}

bool KombiMostHud::sendTo(VmostPort& port,
                          uint16_t addr,
                          uint8_t fblock,
                          uint8_t inst,
                          uint16_t fkt,
                          uint32_t op,
                          const std::vector<uint8_t>& data,
                          uint32_t channel) {
    VmostMsgOut m;
    memset(&m, 0, sizeof(m));
    m.addr = addr;
    m.fblock = fblock;
    m.inst = inst;
    m.fkt = fkt;
    m.op = op;
    m.len = static_cast<uint16_t>(data.size());
    m.data = data.empty() ? NULL : &data[0];
    m.channel = channel;
    const bool ok = port.send(m);
    if (!ok) {
        noteSendFailure("call");
    }
    return ok;
}

bool KombiMostHud::mayCreate() const {
    return withoutNavigation() && !registry_has_nav_ && hud_addr_ != 0U && !create_tried_ &&
           !fields_created_ && !tearing_ && !nav_registered_ && allowed_;
}

bool KombiMostHud::mayAdopt() const {
    return !fields_created_ && mayCreate();
}

void KombiMostHud::startCreate(uint32_t now_ms, bool adopt) {
    adopting_ = adopt;
    create_tried_ = true;
    create_step_ = 0;
    create_at_ms_ = now_ms;
    cff_answered_ = false;
    cff_pending_ = false;
    send_queue_.clear();
    in_flight_.clear();
    phase_ = kPhaseCreating;
}

void KombiMostHud::stepCreate(uint32_t now_ms, VmostPort& port) {
    switch (create_step_) {
        case 0: {
            if (nav_shadowed_) {
                port.shadowDeregister(kMostNavFblock, kMostNavInst);
                nav_shadowed_ = false;
            }
            const int rc = port.fblock(kMostNavFblock, kMostNavInst, true);
            if (rc != 0) {
                char why[64];
                snprintf(why, sizeof(why), "FBlock 52/00 refused (%d)", rc);
                failCreate(now_ms, why);
                return;
            }
            nav_registered_ = true;
            create_at_ms_ = now_ms;
            create_step_ = 1;
            break;
        }
        case 1:
            if (cff_answered_) {
                create_step_ = 2;
            } else if (static_cast<uint32_t>(now_ms - create_at_ms_) >= kCreateCffMs) {
                failCreate(now_ms, "cluster did not offer its guidance display (0xCFF)");
            }
            break;
        case 2: {
            port.shadowRegister(kPacketFblock, 0x06U);
            port.shadowRegister(kPacketFblock, 0x00U);
            packet_copies_ = true;
            std::vector<uint8_t> open;
            pushBe16(open, hud_addr_);
            open.push_back(kMostHudFblock);
            open.push_back(kMostHudInst);
            pushBe16(open, 0x0300U);
            open.push_back(0x00U);
            if (!sendTo(port, kHeadUnitAddr, kPacketFblock, kPacketInstance, 0x000U,
                        kMostOpStatus, open, 0U)) {
                failCreate(now_ms, "packet connection open failed");
                return;
            }
            packet_open_ = true;
            create_at_ms_ = now_ms;
            create_step_ = 3;
            break;
        }
        case 3: {
            if (static_cast<uint32_t>(now_ms - create_at_ms_) < kCreateOpenMs) {
                break;
            }
            channel_ = kPacketChannel;
            if (adopting_) {
                const uint16_t ids[6] = {
                    layout_.frame, layout_.street, layout_.distance,
                    layout_.unit, layout_.pic_a, layout_.pic_b
                };
                for (size_t i = 0U; i < 6U; ++i) {
                    created_id_[i] = ids[i];
                    created_state_[i] = kObjCreated;
                }
                fields_created_ = true;
                adopting_ = false;
                if (++creates_logged_ <= kCreatesLoggedLimit) {
                    CARPLAY_LOG_INFO("kombi",
                                     "no BMW navigation (variant %d): adopted existing 6WA fields, FBlock 52/00 kept",
                                     nav_variant_);
                }
                visible_pic_ = layout_.pic_b;
                phase_ = kPhaseSizing;
                phase_since_ms_ = now_ms;
                askAllSizes();
                break;
            }
            create_sent_ = true;
            int failed = 0;
            for (size_t i = 0U; i < 6U; ++i) {
                std::vector<uint8_t> d;
                pushBe16(d, kCreateHandles[i]);
                d.push_back(kCreateTypes[i]);
                d.push_back(0x00U);
                d.push_back(0x00U);
                for (const char* c = kCreateNames[i]; *c != '\0'; ++c) {
                    pushBe16(d, static_cast<uint8_t>(*c));
                }
                pushBe16(d, 0U);
                const bool ok = sendTo(port, hud_addr_, kMostHudFblock, kMostHudInst,
                                       kMostHudCreate, kMostOpStartResultAck, d, channel_);
                created_state_[i] = ok ? kObjSent : kObjNone;
                if (!ok) {
                    ++failed;
                }
            }
            create_sent_at_ms_ = now_ms;
            const int fl = port.flush(hud_addr_, kMostHudFblock, kMostHudInst);
            if (fl != 0 || failed != 0) {
                if (fl != 0) {
                    noteSendFailure("packetizer flush");
                }
                failCreate(now_ms, "CreateInstance batch could not be sent");
                return;
            }
            create_at_ms_ = now_ms;
            create_step_ = 4;
            break;
        }
        case 4: {
            size_t in = 0U;
            for (size_t i = 0U; i < 6U; ++i) {
                if (created_state_[i] == kObjRefused) {
                    failCreate(now_ms, std::string("cluster refused CreateInstance for ") + kCreateNames[i]);
                    return;
                }
                if (created_state_[i] == kObjCreated) {
                    ++in;
                }
            }
            if (in < 6U) {
                if (static_cast<uint32_t>(now_ms - create_at_ms_) >= kCreateAnswerMs) {
                    failCreate(now_ms, "cluster did not answer every CreateInstance");
                }
                break;
            }
            adds_sent_ = true;
            int failed = 0;
            for (size_t i = 1U; i < 6U; ++i) {
                std::vector<uint8_t> d;
                pushBe16(d, created_id_[0]);
                pushBe16(d, created_id_[i]);
                d.push_back(kFrameAddKind);
                pushBe16(d, kCreateContexts[i]);
                const bool ok = sendTo(port, hud_addr_, kMostHudFblock, kMostHudInst,
                                       kMostHudFrameAdd, kMostOpStartResultAck, d, channel_);
                add_state_[i] = ok ? kObjSent : kObjNone;
                if (!ok) {
                    ++failed;
                }
            }
            const int fl = port.flush(hud_addr_, kMostHudFblock, kMostHudInst);
            if (fl != 0 || failed != 0) {
                if (fl != 0) {
                    noteSendFailure("packetizer flush");
                }
                failCreate(now_ms, "FrameAddItem batch could not be sent");
                return;
            }
            create_at_ms_ = now_ms;
            create_step_ = 5;
            break;
        }
        case 5: {
            size_t in = 0U;
            for (size_t i = 1U; i < 6U; ++i) {
                if (add_state_[i] == kObjRefused) {
                    failCreate(now_ms, std::string("cluster refused FrameAddItem for ") + kCreateNames[i]);
                    return;
                }
                if (add_state_[i] == kObjCreated) {
                    ++in;
                }
            }
            if (in < 5U) {
                if (static_cast<uint32_t>(now_ms - create_at_ms_) >= kCreateAnswerMs) {
                    failCreate(now_ms, "cluster did not answer every FrameAddItem");
                }
                break;
            }
            layout_.frame = created_id_[0];
            layout_.street = created_id_[1];
            layout_.distance = created_id_[2];
            layout_.unit = created_id_[3];
            layout_.pic_a = created_id_[4];
            layout_.pic_b = created_id_[5];
            fields_created_ = true;
            if (++creates_logged_ <= kCreatesLoggedLimit) {
                CARPLAY_LOG_INFO(
                    "kombi",
                    "no BMW navigation (variant %d): created 6WA fields frame=%u street=%u dist=%u unit=%u pic=%u/%u; FBlock 52/00 kept",
                    nav_variant_,
                    static_cast<unsigned>(layout_.frame),
                    static_cast<unsigned>(layout_.street),
                    static_cast<unsigned>(layout_.distance),
                    static_cast<unsigned>(layout_.unit),
                    static_cast<unsigned>(layout_.pic_a),
                    static_cast<unsigned>(layout_.pic_b));
            }
            visible_pic_ = layout_.pic_b;
            phase_ = kPhaseSizing;
            phase_since_ms_ = now_ms;
            askAllSizes();
            break;
        }
    }
}

void KombiMostHud::failCreate(uint32_t /*now_ms*/, const std::string& why) {
    adopting_ = false;
    undoCreate("not created: " + why);
    layout_ = MostHudLayout();
    phase_ = kPhaseStopped;
}

void KombiMostHud::undoCreate(const std::string& why) {
    fields_created_ = false;
    create_undone_ = true;
    if (!tearing_) {
        tearing_ = true;
        tear_step_ = 0;
        tear_at_ms_ = last_tick_ms_;
        tear_why_ = why;
        released_count_ = 0U;
        releases_ok_ = 0U;
        releases_refused_ = 0U;
    }
}

bool KombiMostHud::creationAnswersDue() const {
    for (size_t i = 0U; i < 6U; ++i) {
        if (created_state_[i] == kObjSent) {
            return true;
        }
    }
    return false;
}

void KombiMostHud::releaseCreated(VmostPort& port) {
    bool any = false;
    for (size_t i = 6U; i-- > 0U;) {
        if (created_state_[i] != kObjCreated) {
            continue;
        }
        std::vector<uint8_t> d;
        pushBe16(d, created_id_[i]);
        sendTo(port, hud_addr_, kMostHudFblock, kMostHudInst, kMostHudRelease,
               kMostOpStartResultAck, d, kPacketChannel);
        created_state_[i] = kObjNone;
        ++released_count_;
        any = true;
    }
    if (any && port.flush(hud_addr_, kMostHudFblock, kMostHudInst) != 0) {
        noteSendFailure("packetizer flush");
    }
}

void KombiMostHud::closePacket(VmostPort& port) {
    if (packet_open_) {
        std::vector<uint8_t> close;
        pushBe16(close, hud_addr_);
        close.push_back(kMostHudFblock);
        close.push_back(kMostHudInst);
        pushBe16(close, 0x0300U);
        close.push_back(0x00U);
        sendTo(port, kHeadUnitAddr, kPacketFblock, kPacketInstance, 0x001U,
               kMostOpStatus, close, 0U);
        packet_open_ = false;
    }
}

void KombiMostHud::giveGuidanceBack(VmostPort& port) {
    if (nav_registered_) {
        const int rc = port.fblock(kMostNavFblock, kMostNavInst, false);
        nav_registered_ = false;
        if (rc != 0 && ++creates_logged_ <= kCreatesLoggedLimit) {
            CARPLAY_LOG_WARN("kombi", "FBlock 52/00 deregister refused (%d)", rc);
        }
    }
    if (hud_shadowed_ && !nav_shadowed_ && phase_ != kPhaseAbsent) {
        nav_shadowed_ = port.shadowRegister(kMostNavFblock, kMostNavInst);
    }
}

void KombiMostHud::stepTeardown(uint32_t now_ms, VmostPort& port) {
    switch (tear_step_) {
        case 0:
            releaseCreated(port);
            if (creationAnswersDue() &&
                static_cast<uint32_t>(now_ms - create_sent_at_ms_) < kCreateAnswerMs) {
                return;
            }
            for (size_t i = 0U; i < 6U; ++i) {
                created_state_[i] = kObjNone;
                add_state_[i] = kObjNone;
            }
            tear_at_ms_ = now_ms;
            tear_step_ = 1;
            return;
        case 1:
            if (static_cast<uint32_t>(now_ms - tear_at_ms_) < kReleaseMs) {
                return;
            }
            closePacket(port);
            tear_at_ms_ = now_ms;
            tear_step_ = 2;
            return;
        default:
            if (static_cast<uint32_t>(now_ms - tear_at_ms_) < kCloseMs) {
                return;
            }
            break;
    }
    if (packet_copies_) {
        port.shadowDeregister(kPacketFblock, 0x00U);
        port.shadowDeregister(kPacketFblock, 0x06U);
        packet_copies_ = false;
    }
    giveGuidanceBack(port);
    channel_ = 0U;
    tearing_ = false;
    if (phase_ == kPhaseAbsent) {
        deregisterShadows(port);
    }
    if (retry_after_undo_ && create_undone_ && allowed_) {
        create_undone_ = false;
        create_tried_ = false;
        phase_ = kPhaseIdle;
    }
    retry_after_undo_ = false;
    if (!showing_) {
        setMarker(false);
    }
    if (++creates_logged_ <= kCreatesLoggedLimit) {
        CARPLAY_LOG_INFO("kombi",
                         "6WA cluster fields %s; %u object(s) released (%u taken, %u refused so far), done",
                         tear_why_.c_str(),
                         released_count_,
                         releases_ok_,
                         releases_refused_);
    }
}

void KombiMostHud::teardownNow(VmostPort& port) {
    if (!tearing_) {
        undoCreate("removed: service stopping");
    }
    phase_ = kPhaseAbsent;
    // N1: give 52/00 back first (does not wait on cluster objects), cap answer wait at 2 s.
    giveGuidanceBack(port);
    for (uint32_t waited = 0U; creationAnswersDue() && waited < kStopAnswerMs; waited += 100U) {
        port.pump(100);
    }
    releaseCreated(port);
    port.pump(static_cast<int>(kReleaseMs));
    closePacket(port);
    port.pump(static_cast<int>(kCloseMs));
    tear_step_ = 2;
    tear_at_ms_ = last_tick_ms_ - kCloseMs;
    stepTeardown(last_tick_ms_, port);
}

void KombiMostHud::flushQueue(uint32_t now_ms, VmostPort& port) {
    if (send_queue_.empty() || in_flight_.size() >= kMaxInFlightCalls || hud_addr_ == 0U) {
        return;
    }
    if (last_send_ms_ != 0U &&
        static_cast<uint32_t>(now_ms - last_send_ms_) < kMinCallSpacingMs) {
        return;
    }
    const MostHudCall next = send_queue_.front();
    send_queue_.pop_front();
    VmostMsgOut m;
    buildVmostStartResultAck(m, kMostHudFblock, kMostHudInst, next.fkt,
                             next.data.empty() ? NULL : &next.data[0],
                             static_cast<uint16_t>(next.data.size()));
    m.addr = hud_addr_;
    m.channel = channel_;
    if (port.send(m)) {
        if (channel_ == kPacketChannel &&
            port.flush(hud_addr_, kMostHudFblock, kMostHudInst) != 0) {
            noteSendFailure("packetizer flush");
        }
        PendingCall pc;
        pc.call = next;
        pc.sent_ms = now_ms;
        in_flight_.push_back(pc);
        ++status_calls_;
        if (next.fkt == static_cast<uint16_t>(kMostHudShow) && next.data.size() == 3U &&
            next.data[2] != 0U) {
            ++status_shows_;
        }
        last_send_ms_ = now_ms;
    } else {
        noteSendFailure("call");
    }
}

void KombiMostHud::stopWithReason(const char* why) {
    CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal paused: %s", why != NULL ? why : "");
    send_queue_.clear();
    in_flight_.clear();
    paused_by_timeouts_ = false;
    sizes_missing_ = false;
    offered_while_stopped_ = false;
    phase_ = kPhaseStopped;
}

void KombiMostHud::pauseForTimeouts(const char* why, uint32_t now_ms) {
    stopWithReason(why);
    paused_by_timeouts_ = true;
    paused_at_ms_ = now_ms;
}

/// Looks for the cluster again after kombi-off is gone, or some time after missing answers.
/// Without this the cluster would stay empty until the next CarPlay session.
void KombiMostHud::resumeAfterPause(uint32_t now_ms, bool want_guidance) {
    if (phase_ != kPhaseStopped && phase_ != kPhaseAbsent) {
        resume_after_off_ = false;
        return;
    }
    if (resume_after_off_) {
        CARPLAY_LOG_INFO("kombi", "cluster navigation switched on again");
        if (!fields_created_) {
            create_tried_ = false;
            create_undone_ = false;
            layout_ = MostHudLayout();
        }
    } else if (phase_ == kPhaseStopped && paused_by_timeouts_ && want_guidance &&
               static_cast<uint32_t>(now_ms - paused_at_ms_) >= kPauseRetryMs) {
        CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal: trying again after the pause");
    } else if (phase_ == kPhaseStopped && sizes_missing_ && want_guidance &&
               size_retries_ < kMaxSizeRetries &&
               static_cast<uint32_t>(now_ms - paused_at_ms_) >=
                   (offered_while_stopped_ ? kOfferRetryMs : kPauseRetryMs)) {
        ++size_retries_;
    } else {
        return;
    }
    resume_after_off_ = false;
    paused_by_timeouts_ = false;
    sizes_missing_ = false;
    offered_while_stopped_ = false;
    consecutive_timeouts_ = 0U;
    has_shown_view_ = false;  // draw everything again
    phase_ = kPhaseIdle;
}

void KombiMostHud::deregisterShadows(VmostPort& port) {
    if (nav_shadowed_) {
        port.shadowDeregister(kMostNavFblock, kMostNavInst);
        nav_shadowed_ = false;
    }
    if (hud_shadowed_) {
        port.shadowDeregister(kMostHudFblock, kMostHudInst);
        hud_shadowed_ = false;
    }
    if (reg_shadowed_) {
        port.shadowDeregister(kMostRegistryFblock, kMostRegistryInst);
        reg_shadowed_ = false;
    }
}

void KombiMostHud::tick(uint32_t now_ms, VmostPort& port) {
    last_tick_ms_ = now_ms;
    bool want_guidance = false;
    MostHudView want_view;
    bool ended = false;
    uint32_t hold_ms = 0U;
    uint32_t guidance_msgs = 0U;
    uint32_t other_msgs = 0U;
    {
        LockGuard lock(input_mu_);
        hold_ms = hold_ms_;
        guidance_msgs = guidance_msgs_;
        other_msgs = other_msgs_;
        if (input_gen_ != seen_input_gen_) {
            gap_since_ms_ = now_ms;
        }
        want_guidance = has_guidance_;
        want_view = pending_view_;
        ended = session_ended_flag_;
        session_ended_flag_ = false;
        seen_input_gen_ = input_gen_;
    }

    // Reply to cluster's 0xCFF guidance display offer on our registered 52/00.
    if (cff_pending_) {
        cff_pending_ = false;
        if (nav_registered_ && hud_addr_ != 0U) {
            const std::vector<uint8_t> taken(1U, 0x00U);
            if (sendTo(port, hud_addr_, kMostNavFblock, kMostNavInst, kMostNavMovedFkt,
                       kMostOpStatus, taken, 0U)) {
                cff_answered_ = true;
            }
        }
    }

    if (ended) {
        size_retries_ = 0U;
        if (tearing_) {
            retry_after_undo_ = true;
        } else if (phase_ == kPhaseStopped) {
            phase_ = kPhaseIdle;
            create_tried_ = false;
            consecutive_timeouts_ = 0U;
        }
    }

    if (!isAllowedNow(now_ms)) {
        if (showing_ && phase_ == kPhaseReady) {
            std::vector<MostHudCall> clear;
            buildHudClearCalls(clear, layout_);
            enqueueCalls(clear);
            showing_ = false;
            has_shown_view_ = false;
            setMarker(false);
        }
        // N4: kombi-off cancels active batch and tears down created fields.
        if ((fields_created_ || phase_ == kPhaseCreating) && !tearing_) {
            send_queue_.clear();
            in_flight_.clear();
            undoCreate("removed: kombi-off");
            phase_ = kPhaseAbsent;
            resume_after_off_ = true;
        } else if (phase_ == kPhaseStopped) {
            resume_after_off_ = true;
        }
        if (tearing_) {
            stepTeardown(now_ms, port);
        } else {
            flushQueue(now_ms, port);
        }
        return;
    }

    if (tearing_) {
        stepTeardown(now_ms, port);
        return;
    }

    expireTimeouts(now_ms);
    resumeAfterPause(now_ms, want_guidance);

    const bool stale_marker = !cfg_.marker_file.empty() && pathExists(cfg_.marker_file);
    if (phase_ == kPhaseIdle && (want_guidance || stale_marker)) {
        startLookup(now_ms, port);
        return;
    }

    if (phase_ == kPhaseCreating) {
        stepCreate(now_ms, port);
        if (phase_ == kPhaseAbsent) {
            deregisterShadows(port);
        }
        return;
    }

    if (hidden_ && (!showing_ || !has_shown_view_)) {
        hidden_ = false;  // taken down since, or about to be drawn as a whole anyway
    }
    if (phase_ == kPhaseReady) {
        if (want_guidance && hidden_ &&
            static_cast<uint32_t>(now_ms - hidden_at_ms_) < hidden_wait_ms_) {
            // The other program may not be done yet.
        } else if (want_guidance) {
            if (hidden_) {
                CARPLAY_LOG_INFO("kombi", "cluster: drawn again, another program had hidden it");
                hidden_ = false;
                has_shown_view_ = false;
                restored_ = true;
                restored_at_ms_ = now_ms;
            }
            if (!has_shown_view_ || shown_view_ != want_view) {
                const bool first = !has_shown_view_;
                const bool picture = first || !shown_view_.samePicture(want_view);
                if (picture) {
                    // Text-only refreshes are counted in the status line.
                    CARPLAY_LOG_INFO("kombi", "cluster: %s, direction %d, exit %u, angle %d%s",
                                     first ? "guidance frame shown" : "new picture",
                                     static_cast<int>(want_view.direction),
                                     static_cast<unsigned>(want_view.roundabout.exit_number),
                                     static_cast<int>(want_view.roundabout.exit_angle),
                                     want_view.roundabout.left_traffic ? ", left-hand traffic" : "");
                }
                ++status_redraws_;
                std::vector<MostHudCall> calls;
                buildHudViewCalls(want_view,
                                  has_shown_view_ ? &shown_view_ : NULL,
                                  sizes_[4],
                                  visible_pic_,
                                  calls,
                                  layout_);
                enqueueCalls(calls);
                shown_view_ = want_view;
                has_shown_view_ = true;
                showing_ = true;
                setMarker(true);
            }
        } else if (showing_ && static_cast<uint32_t>(now_ms - gap_since_ms_) < hold_ms) {
            // A gap within the route: the cluster keeps what it shows and nothing is sent.
        } else if (showing_ || stale_marker) {
            CARPLAY_LOG_INFO("kombi", "cluster: guidance frame hidden");
            std::vector<MostHudCall> clear;
            buildHudClearCalls(clear, layout_);
            enqueueCalls(clear);
            showing_ = false;
            has_shown_view_ = false;
            setMarker(false);
        }
        if (showing_) {
            logStatus(now_ms, guidance_msgs, other_msgs);
        } else {
            status_since_ms_ = 0U;
        }
    }

    flushQueue(now_ms, port);
}

void KombiMostHud::finish(VmostPort& port) {
    if (showing_ && phase_ == kPhaseReady && hud_addr_ != 0U) {
        std::vector<MostHudCall> clear;
        buildHudClearCalls(clear, layout_);
        for (size_t i = 0U; i < clear.size(); ++i) {
            VmostMsgOut m;
            buildVmostStartResultAck(m, kMostHudFblock, kMostHudInst, clear[i].fkt,
                                     clear[i].data.empty() ? NULL : &clear[i].data[0],
                                     static_cast<uint16_t>(clear[i].data.size()));
            m.addr = hud_addr_;
            m.channel = channel_;
            if (port.send(m) && channel_ == kPacketChannel) {
                port.flush(hud_addr_, kMostHudFblock, kMostHudInst);
            }
        }
        showing_ = false;
        has_shown_view_ = false;
        setMarker(false);
    }
    send_queue_.clear();
    in_flight_.clear();
    if (nav_registered_ || packet_open_ || packet_copies_ || fields_created_ ||
        tearing_ || creationAnswersDue()) {
        teardownNow(port);
    }
    deregisterShadows(port);
}

}  // namespace platform
}  // namespace carplay
