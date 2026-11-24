// Derived from EntryNav2-Android-Auto 0.13.0-rc.6 platform/volume_pill.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Software SDF renderer for the CarPlay volume pill overlay (`EvoPill`).
// Renders into a premultiplied ARGB8888 buffer (wl_shm format 0, 0xAARRGGBB words)
// with zero external font, Cairo, or EGL dependencies.

#ifndef CARPLAY_PLATFORM_VOLUME_PILL_HPP
#define CARPLAY_PLATFORM_VOLUME_PILL_HPP

#include <math.h>
#include <stdint.h>

namespace carplay {
namespace platform {
namespace pill {

static const int kWidth = 360;
static const int kHeight = 60;
static const int kBottomMargin = 28;

struct Rgba {
    float r;
    float g;
    float b;
    float a;  // 0..1, straight (non-premultiplied)
};

inline float clamp01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

inline uint32_t floatToByte(float v) {
    const float c = clamp01(v);
    const int iv = static_cast<int>(c * 255.0f + 0.5f);
    return static_cast<uint32_t>(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
}

// Signed distance from (px, py) to a box of half-size (hx, hy) centered on (cx, cy), corners rounded by r.
inline float roundBoxDistance(float px, float py, float cx, float cy, float hx, float hy, float r) {
    const float qx = fabsf(px - cx) - (hx - r);
    const float qy = fabsf(py - cy) - (hy - r);
    const float ox = qx > 0.0f ? qx : 0.0f;
    const float oy = qy > 0.0f ? qy : 0.0f;
    const float inside = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (inside < 0.0f ? inside : 0.0f) - r;
}

class Canvas {
public:
    Canvas(uint32_t* px, int w, int h, int stride_px)
        : px_(px), w_(w), h_(h), stride_(stride_px) {}

    void clear() {
        for (int y = 0; y < h_; ++y) {
            for (int x = 0; x < w_; ++x) {
                px_[y * stride_ + x] = 0U;
            }
        }
    }

    // Rounded box from (x0, y0) to (x1, y1). ring > 0 draws only a border of that width.
    void roundBox(float x0, float y0, float x1, float y1, float r, const Rgba& c, float ring = 0.0f) {
        const float cx = (x0 + x1) * 0.5f;
        const float cy = (y0 + y1) * 0.5f;
        const float hx = (x1 - x0) * 0.5f;
        const float hy = (y1 - y0) * 0.5f;
        for (int y = clampY(y0 - 1.0f); y <= clampY(y1 + 1.0f); ++y) {
            for (int x = clampX(x0 - 1.0f); x <= clampX(x1 + 1.0f); ++x) {
                float d = roundBoxDistance(static_cast<float>(x) + 0.5f,
                                           static_cast<float>(y) + 0.5f,
                                           cx, cy, hx, hy, r);
                if (ring > 0.0f) {
                    d = fabsf(d + ring * 0.5f) - ring * 0.5f;
                }
                blend(x, y, c, clamp01(0.5f - d));
            }
        }
    }

    void disc(float cx, float cy, float r, const Rgba& c) {
        for (int y = clampY(cy - r - 1.0f); y <= clampY(cy + r + 1.0f); ++y) {
            for (int x = clampX(cx - r - 1.0f); x <= clampX(cx + r + 1.0f); ++x) {
                const float dx = static_cast<float>(x) + 0.5f - cx;
                const float dy = static_cast<float>(y) + 0.5f - cy;
                blend(x, y, c, clamp01(0.5f - (sqrtf(dx * dx + dy * dy) - r)));
            }
        }
    }

    // Arc of radius rad and width t, on the right of (cx, cy), within +/- 50 degrees.
    void wave(float cx, float cy, float rad, float t, const Rgba& c) {
        for (int y = clampY(cy - rad - t); y <= clampY(cy + rad + t); ++y) {
            for (int x = clampX(cx); x <= clampX(cx + rad + t); ++x) {
                const float dx = static_cast<float>(x) + 0.5f - cx;
                const float dy = static_cast<float>(y) + 0.5f - cy;
                const float ring = fabsf(sqrtf(dx * dx + dy * dy) - rad) - t * 0.5f;
                const float side = dx * 0.766f - fabsf(dy) * 0.643f;  // 50-degree cone
                blend(x, y, c, clamp01(0.5f - ring) * clamp01(side + 0.5f));
            }
        }
    }

    // Convex polygon, vertices in either winding order.
    void polygon(const float* xs, const float* ys, int n, const Rgba& c) {
        if (xs == NULL || ys == NULL || n < 3) {
            return;
        }
        float x0 = xs[0], x1 = xs[0], y0 = ys[0], y1 = ys[0], area = 0.0f;
        for (int i = 0; i < n; ++i) {
            const int j = (i + 1) % n;
            area += xs[i] * ys[j] - xs[j] * ys[i];
            if (xs[i] < x0) x0 = xs[i];
            if (xs[i] > x1) x1 = xs[i];
            if (ys[i] < y0) y0 = ys[i];
            if (ys[i] > y1) y1 = ys[i];
        }
        const float side = area < 0.0f ? -1.0f : 1.0f;
        for (int y = clampY(y0 - 1.0f); y <= clampY(y1 + 1.0f); ++y) {
            for (int x = clampX(x0 - 1.0f); x <= clampX(x1 + 1.0f); ++x) {
                float d = -1e9f;
                for (int i = 0; i < n; ++i) {
                    const int j = (i + 1) % n;
                    const float ex = xs[j] - xs[i];
                    const float ey = ys[j] - ys[i];
                    const float len = sqrtf(ex * ex + ey * ey);
                    const float dist =
                        side * ((static_cast<float>(x) + 0.5f - xs[i]) * -ey +
                                (static_cast<float>(y) + 0.5f - ys[i]) * ex) /
                        (len > 0.0f ? len : 1.0f);
                    if (-dist > d) {
                        d = -dist;
                    }
                }
                blend(x, y, c, clamp01(0.5f - d));
            }
        }
    }

    uint32_t at(int x, int y) const { return px_[y * stride_ + x]; }

private:
    int clampX(float v) const {
        return v < 0.0f ? 0 : (v > static_cast<float>(w_ - 1) ? w_ - 1 : static_cast<int>(v));
    }

    int clampY(float v) const {
        return v < 0.0f ? 0 : (v > static_cast<float>(h_ - 1) ? h_ - 1 : static_cast<int>(v));
    }

    void blend(int x, int y, const Rgba& c, float cov) {
        if (cov <= 0.0f) {
            return;
        }
        const float a = clamp01(c.a * cov);
        uint32_t& d = px_[y * stride_ + x];
        const float k = 1.0f - a;
        const float da = static_cast<float>(d >> 24) / 255.0f;
        const float dr = static_cast<float>((d >> 16) & 0xFFU) / 255.0f;
        const float dg = static_cast<float>((d >> 8) & 0xFFU) / 255.0f;
        const float db = static_cast<float>(d & 0xFFU) / 255.0f;
        const float oa = clamp01(a + da * k);
        const uint32_t ia = floatToByte(oa);
        uint32_t ir = floatToByte(c.r * a + dr * k);
        uint32_t ig = floatToByte(c.g * a + dg * k);
        uint32_t ib = floatToByte(c.b * a + db * k);
        if (ir > ia) ir = ia;
        if (ig > ia) ig = ia;
        if (ib > ia) ib = ia;
        d = (ia << 24) | (ir << 16) | (ig << 8) | ib;
    }

    uint32_t* px_;
    int w_;
    int h_;
    int stride_;
};

// Seven segments a..g for 0..9 (bit 0 = a top; b, c clockwise; d bottom; e, f; g middle).
inline unsigned digitSegments(unsigned d) {
    static const unsigned char kSegments[10] = {
        0x3FU, 0x06U, 0x5BU, 0x4FU, 0x66U, 0x6DU, 0x7DU, 0x07U, 0x7FU, 0x6FU
    };
    return d < 10U ? kSegments[d] : 0U;
}

inline void digit(Canvas& c, float x, float y, float w, float h, float t, unsigned d, const Rgba& col) {
    const unsigned s = digitSegments(d);
    const float mid = y + h * 0.5f;
    const float r = t * 0.5f;
    const float g = t * 0.12f;
    const float hx0 = x + r + g;
    const float hx1 = x + w - r - g;
    if (s & 0x01U) c.roundBox(hx0, y, hx1, y + t, r, col);
    if (s & 0x02U) c.roundBox(x + w - t, y + r + g, x + w, mid - g, r, col);
    if (s & 0x04U) c.roundBox(x + w - t, mid + g, x + w, y + h - r - g, r, col);
    if (s & 0x08U) c.roundBox(hx0, y + h - t, hx1, y + h, r, col);
    if (s & 0x10U) c.roundBox(x, mid + g, x + t, y + h - r - g, r, col);
    if (s & 0x20U) c.roundBox(x, y + r + g, x + t, mid - g, r, col);
    if (s & 0x40U) c.roundBox(hx0, mid - t * 0.5f, hx1, mid + t * 0.5f, r, col);
}

// Draws the volume pill for value in [min, max] into a kWidth x kHeight premultiplied ARGB8888 buffer.
inline void draw(uint32_t* px, int stride_px, unsigned value, unsigned min, unsigned max) {
    Canvas c(px, kWidth, kHeight, stride_px);
    c.clear();
    const float W = static_cast<float>(kWidth);
    const float H = static_cast<float>(kHeight);
    const float R = H * 0.5f;
    const Rgba body = {14.0f / 255.0f, 17.0f / 255.0f, 22.0f / 255.0f, 0.88f};
    const Rgba edge = {1.0f, 1.0f, 1.0f, 0.12f};
    const Rgba white = {1.0f, 1.0f, 1.0f, 0.95f};
    const Rgba track = {1.0f, 1.0f, 1.0f, 0.18f};
    const Rgba fill = {0.27f, 0.58f, 1.0f, 1.0f};

    c.roundBox(0.0f, 0.0f, W, H, R, body);
    c.roundBox(0.0f, 0.0f, W, H, R, edge, 1.0f);

    const float frac = max > min
                           ? (value > max
                                  ? 1.0f
                                  : (value < min
                                         ? 0.0f
                                         : static_cast<float>(value - min) /
                                               static_cast<float>(max - min)))
                           : 0.0f;

    // Speaker glyph: body + cone, plus sound waves or mute cross when value <= min.
    const float sx = 26.0f;
    const float sy = H * 0.5f;
    c.roundBox(sx, sy - 6.0f, sx + 7.0f, sy + 6.0f, 1.5f, white);
    const float cx[4] = {sx + 6.0f, sx + 16.0f, sx + 16.0f, sx + 6.0f};
    const float cy[4] = {sy - 6.0f, sy - 13.0f, sy + 13.0f, sy + 6.0f};
    c.polygon(cx, cy, 4, white);
    if (value <= min) {
        const float mx = sx + 27.0f;
        const float ax[4] = {mx - 6.0f, mx - 4.0f, mx + 6.0f, mx + 4.0f};
        const float ay[4] = {sy - 6.0f, sy - 8.0f, sy + 6.0f, sy + 8.0f};
        const float bx[4] = {mx + 4.0f, mx + 6.0f, mx - 4.0f, mx - 6.0f};
        const float by[4] = {sy - 8.0f, sy - 6.0f, sy + 8.0f, sy + 6.0f};
        c.polygon(ax, ay, 4, white);
        c.polygon(bx, by, 4, white);
    } else {
        c.wave(sx + 17.0f, sy, 8.0f, 2.6f, white);
        if (frac > 0.5f) {
            c.wave(sx + 17.0f, sy, 15.0f, 2.6f, white);
        }
    }

    // Progress bar + knob dot.
    const float bx0 = 76.0f;
    const float bx1 = W - 84.0f;
    const float by = H * 0.5f;
    c.roundBox(bx0, by - 3.0f, bx1, by + 3.0f, 3.0f, track);
    const float end = bx0 + (bx1 - bx0) * frac;
    if (frac > 0.0f) {
        c.roundBox(bx0, by - 3.0f, end > bx0 + 6.0f ? end : bx0 + 6.0f, by + 3.0f, 3.0f, fill);
    }
    c.disc(end, by, 7.0f, white);

    // Numeric level, right-aligned (up to 3 digits).
    const float dh = 24.0f;
    const float dw = 14.0f;
    const float t = 3.8f;
    const float gap = 5.0f;
    const float right = W - 26.0f;
    const float top = (H - dh) * 0.5f;
    unsigned v = value > 999U ? 999U : value;
    float x = right - dw;
    do {
        digit(c, x, top, dw, dh, t, v % 10U, white);
        v /= 10U;
        x -= dw + gap;
    } while (v != 0U);
}

}  // namespace pill
}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_VOLUME_PILL_HPP
