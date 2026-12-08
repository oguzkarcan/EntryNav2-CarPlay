// EntryNav2-CarPlay F-series 6WA/KOMBI MOST HUD_Terminal navigation arrow implementation.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/kombi_most.hpp"

#include <stdio.h>
#include <string.h>

#include <sstream>

#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {

namespace {

static const uint16_t kFieldFrame = 1U;
static const uint16_t kFieldStreet = 2U;
static const uint16_t kFieldDistance = 3U;
static const uint16_t kFieldUnit = 4U;
static const uint16_t kFieldPicA = 5U;
static const uint16_t kFieldPicB = 6U;

static const uint32_t kMinCallSpacingMs = 20U;
static const size_t kMaxInFlightCalls = 8U;
static const uint32_t kAnswerTimeoutMs = 10000U;
static const uint32_t kPolicyRecheckMs = 5000U;
static const unsigned kMaxConsecutiveTimeouts = 5U;

void pushBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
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
            addr_out = readBe16(data + off);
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
    field_out = readBe16(data);
    size_out.w = readBe16(data + len - 4U);
    size_out.h = readBe16(data + len - 2U);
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

std::vector<MostHudShape> buildKombiArrowShapes(iap2::KombiDirection dir, uint16_t w, uint16_t h) {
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
        case iap2::kKombiDirSharpLeft:
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.54, 0.36, 0.66, 0.36, 0.66, 0.88, 0.54, 0.88, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.34, 0.36, 0.66, 0.36, 0.66, 0.50, 0.34, 0.50, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.14, 0.43, 0.38, 0.22, 0.38, 0.64, w, h));
            break;
        case iap2::kKombiDirRight:
        case iap2::kKombiDirSharpRight:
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
        case iap2::kKombiDirUTurnLeft:
        case iap2::kKombiDirUTurnRight:
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.58, 0.24, 0.70, 0.24, 0.70, 0.88, 0.58, 0.88, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.28, 0.20, 0.70, 0.20, 0.70, 0.34, 0.28, 0.34, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.28, 0.24, 0.40, 0.24, 0.40, 0.56, 0.28, 0.56, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.34, 0.76, 0.16, 0.52, 0.52, 0.52, w, h));
            break;
        case iap2::kKombiDirRoundabout:
            shapes.push_back(makeQuad(kMostHudColorGrey, 0.30, 0.34, 0.70, 0.34, 0.70, 0.44, 0.30, 0.44, w, h));
            shapes.push_back(makeQuad(kMostHudColorGrey, 0.30, 0.62, 0.70, 0.62, 0.70, 0.72, 0.30, 0.72, w, h));
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.44, 0.28, 0.56, 0.28, 0.56, 0.88, 0.44, 0.88, w, h));
            shapes.push_back(makeTri(kMostHudColorWhite, 0.50, 0.10, 0.70, 0.34, 0.30, 0.34, w, h));
            break;
        case iap2::kKombiDirDestination:
            shapes.push_back(makeQuad(kMostHudColorWhite, 0.30, 0.24, 0.70, 0.24, 0.70, 0.64, 0.30, 0.64, w, h));
            shapes.push_back(makeQuad(kMostHudColorGrey, 0.44, 0.64, 0.56, 0.64, 0.56, 0.88, 0.44, 0.88, w, h));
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
                       std::vector<MostHudCall>& out) {
    if (prev_shown == NULL || prev_shown->direction != view.direction) {
        const uint16_t cur_vis = (visible_pic_in_out == kFieldPicB) ? kFieldPicB : kFieldPicA;
        const uint16_t hidden = (cur_vis == kFieldPicA) ? kFieldPicB : kFieldPicA;
        const std::vector<MostHudShape> shapes =
            buildKombiArrowShapes(view.direction, pic_size.w, pic_size.h);
        if (shapes.empty()) {
            out.push_back(makeHudShowCall(kFieldPicA, false));
            out.push_back(makeHudShowCall(kFieldPicB, false));
        } else {
            appendPictureDrawCalls(shapes, hidden, out);
            out.push_back(makeHudSwapCall(cur_vis, hidden));
            out.push_back(makeHudEmptyCall(cur_vis));
            visible_pic_in_out = hidden;
        }
    }
    if (prev_shown == NULL || prev_shown->street != view.street) {
        out.push_back(makeHudTextCall(kFieldStreet, view.street));
        out.push_back(makeHudShowCall(kFieldStreet, !view.street.empty()));
    }
    if (prev_shown == NULL || prev_shown->distance != view.distance) {
        out.push_back(makeHudTextCall(kFieldDistance, view.distance));
        out.push_back(makeHudShowCall(kFieldDistance, !view.distance.empty()));
    }
    if (prev_shown == NULL || prev_shown->unit != view.unit) {
        out.push_back(makeHudTextCall(kFieldUnit, view.unit));
        out.push_back(makeHudShowCall(kFieldUnit, !view.unit.empty()));
    }
    if (prev_shown == NULL) {
        out.push_back(makeHudShowCall(kFieldFrame, true));
    }
}

void buildHudClearCalls(std::vector<MostHudCall>& out) {
    out.push_back(makeHudShowCall(kFieldFrame, false));
    out.push_back(makeHudShowCall(kFieldPicA, false));
    out.push_back(makeHudShowCall(kFieldPicB, false));
    out.push_back(makeHudEmptyCall(kFieldPicA));
    out.push_back(makeHudEmptyCall(kFieldPicB));
    out.push_back(makeHudShowCall(kFieldStreet, false));
    out.push_back(makeHudShowCall(kFieldDistance, false));
    out.push_back(makeHudShowCall(kFieldUnit, false));
}

KombiMostHud::KombiMostHud(const KombiMostConfig& cfg)
    : cfg_(cfg),
      input_mu_(),
      has_guidance_(false),
      pending_view_(),
      input_gen_(0U),
      session_ended_flag_(false),
      phase_(kPhaseIdle),
      hud_addr_(0U),
      reg_shadowed_(false),
      hud_shadowed_(false),
      nav_shadowed_(false),
      phase_since_ms_(0U),
      last_tick_ms_(0U),
      last_send_ms_(0U),
      last_policy_check_ms_(0U),
      seen_input_gen_(0U),
      consecutive_timeouts_(0U),
      allowed_(true),
      showing_(false),
      has_shown_view_(false),
      shown_view_(),
      visible_pic_(kFieldPicA),
      last_moved_payload_(),
      send_queue_(),
      in_flight_() {
    for (size_t i = 0U; i < 6U; ++i) {
        sizes_received_[i] = false;
    }
}

KombiMostHud::~KombiMostHud() {}

void KombiMostHud::updateGuidance(const iap2::RouteGuidanceSnapshot& snap) {
    LockGuard lock(input_mu_);
    has_guidance_ = snap.active && snap.direction != iap2::kKombiDirNone;
    pending_view_.direction = snap.direction;
    pending_view_.distance = snap.distance;
    pending_view_.unit = snap.unit;
    pending_view_.street = snap.street;
    ++input_gen_;
}

void KombiMostHud::onSessionEnded() {
    LockGuard lock(input_mu_);
    has_guidance_ = false;
    pending_view_ = MostHudView();
    session_ended_flag_ = true;
    ++input_gen_;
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
    return false;
}

void KombiMostHud::onMessage(const VmostMsgView& m) {
    if (phase_ == kPhaseLookup && m.fblock == kMostRegistryFblock &&
        m.fkt == kMostRegistryFkt && m.op == kMostOpStatus) {
        uint16_t addr = 0U;
        if (parseMostCentralRegistry(m.data, m.len, kMostHudFblock, kMostHudInst, addr)) {
            hud_addr_ = addr;
            phase_ = kPhaseSizing;
            phase_since_ms_ = last_tick_ms_;
            CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal found at 0x%04x; querying field sizes",
                             static_cast<unsigned>(hud_addr_));
            askAllSizes();
        } else {
            phase_ = kPhaseAbsent;
            CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal not present in CentralRegistry");
        }
        return;
    }

    if (m.fblock == kMostNavFblock && m.inst == kMostNavInst &&
        m.fkt == kMostNavMovedFkt && hud_addr_ != 0U && m.addr == hud_addr_ &&
        m.data != NULL && m.len > 0U) {
        std::vector<uint8_t> cur(m.data, m.data + m.len);
        if (!last_moved_payload_.empty() && cur != last_moved_payload_ && phase_ == kPhaseReady) {
            CARPLAY_LOG_INFO("kombi", "cluster/HUD guidance display switched; re-querying sizes");
            phase_ = kPhaseSizing;
            phase_since_ms_ = last_tick_ms_;
            has_shown_view_ = false;
            askAllSizes();
        }
        last_moved_payload_.swap(cur);
        return;
    }

    if (m.fblock != kMostHudFblock || m.inst != kMostHudInst) {
        return;
    }

    if (m.op == kMostOpResultAck || m.op == kMostOpErrorAck || m.op == kMostOpError) {
        if (!in_flight_.empty() && in_flight_.front().call.fkt == m.fkt) {
            in_flight_.pop_front();
        }
        consecutive_timeouts_ = 0U;

        if (m.op == kMostOpErrorAck || m.op == kMostOpError) {
            char hex[64];
            size_t pos = 0U;
            const size_t n = (m.data != NULL) ? (m.len < 16U ? m.len : 16U) : 0U;
            for (size_t i = 0U; i < n && pos + 3U < sizeof(hex); ++i) {
                pos += static_cast<size_t>(snprintf(hex + pos, sizeof(hex) - pos,
                                                    "%s%02x", i == 0U ? "" : " ",
                                                    static_cast<unsigned>(m.data[i])));
            }
            hex[pos] = '\0';
            CARPLAY_LOG_WARN("kombi",
                             "HUD_Terminal error: addr=0x%04x fkt=0x%03x op=0x%x len=%u data=[%s]",
                             static_cast<unsigned>(m.addr),
                             static_cast<unsigned>(m.fkt),
                             static_cast<unsigned>(m.op),
                             static_cast<unsigned>(m.len),
                             hex);
            stopWithReason("cluster refused HUD_Terminal call");
            return;
        }
        if (m.fkt == kMostHudSize) {
            uint16_t field = 0U;
            MostHudFieldSize sz;
            if (parseMostHudFieldSize(m.data, m.len, field, sz) && field >= 1U && field <= 6U) {
                CARPLAY_LOG_INFO("kombi", "HUD_Terminal field %u size %ux%u",
                                 static_cast<unsigned>(field),
                                 static_cast<unsigned>(sz.w),
                                 static_cast<unsigned>(sz.h));
                sizes_[field - 1U] = sz;
                sizes_received_[field - 1U] = true;
                bool all_in = true;
                for (size_t i = 0U; i < 6U; ++i) {
                    if (!sizes_received_[i]) {
                        all_in = false;
                        break;
                    }
                }
                if (all_in) {
                    std::string why;
                    if (validateMostHudSizes(sizes_, &why)) {
                        phase_ = kPhaseReady;
                        CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal ready (pic %ux%u)",
                                         static_cast<unsigned>(sizes_[4].w),
                                         static_cast<unsigned>(sizes_[4].h));
                    } else {
                        stopWithReason(why.c_str());
                    }
                }
            }
        }
    } else if (m.op == kMostOpStartResultAck && phase_ == kPhaseReady && showing_) {
        // Another client (BMW OEM navigation) is writing to HUD_Terminal: yield without clearing.
        if (in_flight_.empty() || in_flight_.front().call.fkt != m.fkt) {
            showing_ = false;
            has_shown_view_ = false;
            setMarker(false);
            stopWithReason("external navigation active on HUD_Terminal");
        }
    }
}

int KombiMostHud::dueInMs(uint32_t now_ms) const {
    if (!send_queue_.empty() && in_flight_.size() < kMaxInFlightCalls) {
        const uint32_t elapsed = static_cast<uint32_t>(now_ms - last_send_ms_);
        return (elapsed >= kMinCallSpacingMs) ? 0 : static_cast<int>(kMinCallSpacingMs - elapsed);
    }
    return 100;
}

bool KombiMostHud::isAllowedNow(uint32_t now_ms) {
    if (!cfg_.enabled) {
        return false;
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
    std::vector<MostHudCall> calls;
    for (uint16_t f = 1U; f <= 6U; ++f) {
        calls.push_back(makeHudSizeCall(f));
    }
    enqueueCalls(calls);
}

void KombiMostHud::startLookup(uint32_t now_ms, VmostPort& port) {
    if (!reg_shadowed_) {
        reg_shadowed_ = port.shadowRegister(kMostRegistryFblock, kMostRegistryInst);
    }
    if (!hud_shadowed_) {
        hud_shadowed_ = port.shadowRegister(kMostHudFblock, kMostHudInst);
    }
    if (!nav_shadowed_) {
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
        ++consecutive_timeouts_;
        if (consecutive_timeouts_ >= kMaxConsecutiveTimeouts) {
            stopWithReason("5 consecutive HUD_Terminal calls timed out");
            return;
        }
    }
    if ((phase_ == kPhaseLookup || phase_ == kPhaseSizing) &&
        static_cast<uint32_t>(now_ms - phase_since_ms_) >= kAnswerTimeoutMs) {
        stopWithReason(phase_ == kPhaseLookup ? "CentralRegistry lookup timed out"
                                              : "HUD_Terminal field size query timed out");
    }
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
    if (port.send(m)) {
        PendingCall pc;
        pc.call = next;
        pc.sent_ms = now_ms;
        in_flight_.push_back(pc);
        last_send_ms_ = now_ms;
    }
}

void KombiMostHud::stopWithReason(const char* why) {
    CARPLAY_LOG_INFO("kombi", "MOST HUD_Terminal paused: %s", why != NULL ? why : "");
    send_queue_.clear();
    in_flight_.clear();
    phase_ = kPhaseStopped;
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
    {
        LockGuard lock(input_mu_);
        want_guidance = has_guidance_;
        want_view = pending_view_;
        ended = session_ended_flag_;
        session_ended_flag_ = false;
        seen_input_gen_ = input_gen_;
    }

    if (ended && phase_ == kPhaseStopped) {
        phase_ = kPhaseIdle;
        consecutive_timeouts_ = 0U;
    }

    if (!isAllowedNow(now_ms)) {
        if (showing_ && phase_ == kPhaseReady) {
            std::vector<MostHudCall> clear;
            buildHudClearCalls(clear);
            enqueueCalls(clear);
            showing_ = false;
            has_shown_view_ = false;
            setMarker(false);
        }
        flushQueue(now_ms, port);
        return;
    }

    expireTimeouts(now_ms);

    const bool stale_marker = !cfg_.marker_file.empty() && pathExists(cfg_.marker_file);
    if (phase_ == kPhaseIdle && (want_guidance || stale_marker)) {
        startLookup(now_ms, port);
        return;
    }

    if (phase_ == kPhaseReady) {
        if (want_guidance) {
            if (!has_shown_view_ || shown_view_ != want_view) {
                std::vector<MostHudCall> calls;
                buildHudViewCalls(want_view,
                                  has_shown_view_ ? &shown_view_ : NULL,
                                  sizes_[4],
                                  visible_pic_,
                                  calls);
                enqueueCalls(calls);
                shown_view_ = want_view;
                has_shown_view_ = true;
                showing_ = true;
                setMarker(true);
            }
        } else if (showing_ || stale_marker) {
            std::vector<MostHudCall> clear;
            buildHudClearCalls(clear);
            enqueueCalls(clear);
            showing_ = false;
            has_shown_view_ = false;
            setMarker(false);
        }
    }

    flushQueue(now_ms, port);
}

void KombiMostHud::finish(VmostPort& port) {
    if (showing_ && phase_ == kPhaseReady && hud_addr_ != 0U) {
        std::vector<MostHudCall> clear;
        buildHudClearCalls(clear);
        for (size_t i = 0U; i < clear.size(); ++i) {
            VmostMsgOut m;
            buildVmostStartResultAck(m, kMostHudFblock, kMostHudInst, clear[i].fkt,
                                     clear[i].data.empty() ? NULL : &clear[i].data[0],
                                     static_cast<uint16_t>(clear[i].data.size()));
            m.addr = hud_addr_;
            port.send(m);
        }
        showing_ = false;
        has_shown_view_ = false;
        setMarker(false);
    }
    send_queue_.clear();
    in_flight_.clear();
    deregisterShadows(port);
}

}  // namespace platform
}  // namespace carplay
