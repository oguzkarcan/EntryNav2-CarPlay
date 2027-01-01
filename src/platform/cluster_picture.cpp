#include "carplay/platform/cluster_picture.hpp"

namespace carplay {
namespace platform {

namespace {

const int kMaxRun = 127;

uint32_t clamp8(int v) { return static_cast<uint32_t>(v < 0 ? 0 : (v > 255 ? 255 : v)); }

// The phone's cluster map says of itself: full range, BT.601. 8 fraction bits. 0xAABBGGRR.
uint32_t pixel(int y, int u, int v) {
    const int c = 256 * y + 128;
    const int d = u - 128;
    const int e = v - 128;
    const uint32_t r = clamp8((c + 359 * e) >> 8);
    const uint32_t g = clamp8((c - 88 * d - 183 * e) >> 8);
    const uint32_t b = clamp8((c + 454 * d) >> 8);
    return 0xFF000000U | (b << 16) | (g << 8) | r;
}

// The nearest step; the one of the pixel to the left while the value is close to it, so noise makes no new colours.
// Steps are counted from 128: a grey stays a grey.
int stepped(int value, int step, int before) {
    if (step <= 1) return value;
    const int off = value - before;
    if (before >= 0 && 4 * (off < 0 ? -off : off) <= 3 * step) return before;
    const int from = value - 128;
    const int n = from >= 0 ? (from + step / 2) / step : -((-from + step / 2) / step);
    const int out = 128 + n * step;
    return out < 0 ? 0 : (out > 255 ? 255 : out);
}

void put(uint32_t p, std::vector<uint8_t>& out) {
    out.push_back(static_cast<uint8_t>(p >> 24));
    out.push_back(static_cast<uint8_t>(p >> 16));
    out.push_back(static_cast<uint8_t>(p >> 8));
    out.push_back(static_cast<uint8_t>(p));
}

// Runs end with the row: valid whether or not the cluster lets one go on into the next row.
void encodeRow(const uint32_t* row, int width, std::vector<uint8_t>& out) {
    int x = 0;
    while (x < width) {
        int n = 1;
        while (x + n < width && n < kMaxRun && row[x + n] == row[x]) ++n;
        if (n > 1) {
            out.push_back(static_cast<uint8_t>(0x80 | n));
            put(row[x], out);
            x += n;
            continue;
        }
        const int start = x++;
        while (x < width && x - start < kMaxRun && (x + 1 == width || row[x + 1] != row[x])) {
            ++x;
        }
        out.push_back(static_cast<uint8_t>(x - start));
        for (int k = start; k < x; ++k) put(row[k], out);
    }
}

}  // namespace

bool encodeClusterPicture(const YuvPicture& in, std::vector<uint8_t>& out, size_t max_bytes) {
    out.clear();
    if (in.y == NULL || in.u == NULL || in.v == NULL || in.width < kClusterPictureWidth ||
        in.height < kClusterPictureHeight || in.stride_y < in.width ||
        in.stride_uv < (in.width + 1) / 2) {
        return false;
    }
    const int left = (in.width - kClusterPictureWidth) / 2;
    const int top = (in.height - kClusterPictureHeight) / 2;
    // Brightness and colour steps, finer first: the first that is small enough to go out quickly, the last at any size
    // the cluster takes.
    static const int kSteps[][2] = {{1, 1}, {4, 4}, {6, 8}, {10, 12}, {16, 16}, {24, 24}, {40, 32}};
    const size_t kinds = sizeof(kSteps) / sizeof(kSteps[0]);
    std::vector<uint32_t> row(static_cast<size_t>(kClusterPictureWidth));
    const size_t quick = max_bytes < kClusterPictureQuickBytes ? max_bytes : kClusterPictureQuickBytes;
    std::vector<uint8_t> tried;
    tried.reserve(quick + 5U * static_cast<size_t>(kClusterPictureWidth));
    for (size_t k = 0; k < kinds; ++k) {
        tried.clear();
        const size_t limit = k + 1U == kinds || max_bytes > kClusterPictureMaxBytes ? max_bytes : quick;
        bool fits = true;
        for (int r = 0; r < kClusterPictureHeight && fits; ++r) {
            const int sy = top + r;
            const uint8_t* y = in.y + static_cast<ptrdiff_t>(sy) * in.stride_y;
            const uint8_t* u = in.u + static_cast<ptrdiff_t>(sy / 2) * in.stride_uv;
            const uint8_t* v = in.v + static_cast<ptrdiff_t>(sy / 2) * in.stride_uv;
            int yq = -1, uq = -1, vq = -1;
            for (int x = 0; x < kClusterPictureWidth; ++x) {
                const int sx = left + x;
                yq = stepped(y[sx], kSteps[k][0], yq);
                uq = stepped(u[sx / 2], kSteps[k][1], uq);
                vq = stepped(v[sx / 2], kSteps[k][1], vq);
                row[static_cast<size_t>(x)] = pixel(yq, uq, vq);
            }
            encodeRow(&row[0], kClusterPictureWidth, tried);
            fits = tried.size() <= limit;
        }
        if (fits) {
            out.swap(tried);
            return true;
        }
    }
    out.clear();
    return false;
}

}  // namespace platform
}  // namespace carplay
