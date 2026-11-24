#include "carplay/platform/oem_icon.hpp"

#include <string.h>

#include <sstream>

#include "carplay/platform/file_util.hpp"

namespace carplay {
namespace platform {

namespace detail {
extern const uint8_t kDefaultOemIcon120[];
extern const size_t kDefaultOemIcon120Size;
extern const uint8_t kDefaultOemIcon180[];
extern const size_t kDefaultOemIcon180Size;
extern const uint8_t kDefaultOemIcon256[];
extern const size_t kDefaultOemIcon256Size;
}  // namespace detail

namespace {

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

bool validPngBitDepthAndColor(uint8_t bit_depth, uint8_t color_type) {
    switch (color_type) {
        case 0U:  // Grayscale
            return bit_depth == 1U || bit_depth == 2U || bit_depth == 4U ||
                   bit_depth == 8U || bit_depth == 16U;
        case 2U:  // Truecolour RGB
        case 4U:  // Grayscale + alpha
        case 6U:  // Truecolour RGBA
            return bit_depth == 8U || bit_depth == 16U;
        case 3U:  // Indexed-colour
            return bit_depth == 1U || bit_depth == 2U || bit_depth == 4U || bit_depth == 8U;
        default:
            return false;
    }
}

}  // namespace

bool parsePngDimensions(const uint8_t* data,
                        size_t len,
                        int32_t& width_out,
                        int32_t& height_out) {
    width_out = 0;
    height_out = 0;
    // Minimum valid PNG: 8-byte signature + 25-byte IHDR + 12-byte IEND = 45 bytes.
    if (data == NULL || len < 45U) {
        return false;
    }
    static const uint8_t kSig[8] = {0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU};
    if (memcmp(data, kSig, sizeof(kSig)) != 0) {
        return false;
    }
    // First chunk must be 13-byte IHDR.
    if (readBe32(data + 8U) != 13U || memcmp(data + 12U, "IHDR", 4U) != 0) {
        return false;
    }
    const uint32_t w = readBe32(data + 16U);
    const uint32_t h = readBe32(data + 20U);
    if (w == 0U || h == 0U || w > 0x7FFFFFFFU || h > 0x7FFFFFFFU) {
        return false;
    }
    const uint8_t bit_depth = data[24U];
    const uint8_t color_type = data[25U];
    const uint8_t compression = data[26U];
    const uint8_t filter = data[27U];
    const uint8_t interlace = data[28U];
    if (!validPngBitDepthAndColor(bit_depth, color_type) ||
        compression != 0U || filter != 0U || (interlace != 0U && interlace != 1U)) {
        return false;
    }

    // Walk chunk headers to ensure the file is not truncated and terminates with IEND.
    size_t pos = 8U;
    bool saw_iend = false;
    while (pos + 12U <= len) {
        const uint32_t clen = readBe32(data + pos);
        const uint8_t* ctype = data + pos + 4U;
        if (static_cast<size_t>(clen) > len - pos - 12U) {
            return false;
        }
        if (memcmp(ctype, "IEND", 4U) == 0) {
            if (clen != 0U) {
                return false;
            }
            saw_iend = true;
            break;
        }
        pos += 12U + static_cast<size_t>(clen);
    }
    if (!saw_iend) {
        return false;
    }

    width_out = static_cast<int32_t>(w);
    height_out = static_cast<int32_t>(h);
    return true;
}

bool loadOemIconFile(const std::string& path,
                     info::OemIcon& out,
                     std::string& error_out) {
    out = info::OemIcon();
    error_out.clear();
    if (path.empty()) {
        error_out = "empty icon path";
        return false;
    }
    std::vector<uint8_t> bytes;
    const FileReadResult rr = readFileBounded(path, kMaxOemIconBytes, bytes);
    if (rr == kFileMissing) {
        error_out = "file not found";
        return false;
    }
    if (rr == kFileTooLarge) {
        error_out = "icon exceeds 256 KiB limit";
        return false;
    }
    if (rr != kFileReadOk || bytes.empty()) {
        error_out = "file unreadable";
        return false;
    }
    int32_t w = 0;
    int32_t h = 0;
    if (!parsePngDimensions(&bytes[0], bytes.size(), w, h)) {
        error_out = "not a valid complete PNG";
        return false;
    }
    if (w != h) {
        std::ostringstream oss;
        oss << "icon must be square (got " << w << "x" << h << ")";
        error_out = oss.str();
        return false;
    }
    if (w < kMinOemIconPixels || w > kMaxOemIconPixels) {
        std::ostringstream oss;
        oss << "icon size " << w << "x" << h << " outside " << kMinOemIconPixels
            << ".." << kMaxOemIconPixels;
        error_out = oss.str();
        return false;
    }
    out.width_pixels = w;
    out.height_pixels = h;
    out.data.swap(bytes);
    return true;
}

void defaultOemIcons(std::vector<info::OemIcon>& out) {
    out.clear();
    out.reserve(3U);

    info::OemIcon i120;
    i120.width_pixels = 120;
    i120.height_pixels = 120;
    i120.data.assign(detail::kDefaultOemIcon120,
                     detail::kDefaultOemIcon120 + detail::kDefaultOemIcon120Size);
    out.push_back(i120);

    info::OemIcon i180;
    i180.width_pixels = 180;
    i180.height_pixels = 180;
    i180.data.assign(detail::kDefaultOemIcon180,
                     detail::kDefaultOemIcon180 + detail::kDefaultOemIcon180Size);
    out.push_back(i180);

    info::OemIcon i256;
    i256.width_pixels = 256;
    i256.height_pixels = 256;
    i256.data.assign(detail::kDefaultOemIcon256,
                     detail::kDefaultOemIcon256 + detail::kDefaultOemIcon256Size);
    out.push_back(i256);
}

std::string resolveOemIcons(const std::string& data_dir,
                            const std::string& configured_path,
                            bool visible,
                            std::vector<info::OemIcon>& out,
                            std::string& warning_out) {
    out.clear();
    warning_out.clear();
    if (!visible) {
        return "disabled";
    }

    if (!configured_path.empty()) {
        info::OemIcon custom;
        std::string err;
        if (loadOemIconFile(configured_path, custom, err)) {
            out.push_back(custom);
            return "custom:" + configured_path;
        }
        warning_out = "custom oem_icon '" + configured_path + "' rejected (" + err +
                      "); falling back to built-in roundel";
        defaultOemIcons(out);
        return "builtin:120,180,256";
    }

    if (!data_dir.empty()) {
        const std::string auto_path = joinPath(data_dir, "oem_icon.png");
        if (pathExists(auto_path)) {
            info::OemIcon custom;
            std::string err;
            if (loadOemIconFile(auto_path, custom, err)) {
                out.push_back(custom);
                return "custom:" + auto_path;
            }
            warning_out = "auto oem_icon '" + auto_path + "' rejected (" + err +
                          "); falling back to built-in roundel";
        }
    }

    defaultOemIcons(out);
    return "builtin:120,180,256";
}

}  // namespace platform
}  // namespace carplay
