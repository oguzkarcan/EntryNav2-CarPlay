#ifndef CARPLAY_PLATFORM_OEM_ICON_HPP
#define CARPLAY_PLATFORM_OEM_ICON_HPP

// CarPlay home-screen OEM ("Return to Car") icon loader and clean-room default set.
//
// Zero external image library dependencies (libpng/zlib are not in the ARMv7 DT_NEEDED
// allowlist): validates PNG signature, IHDR dimensions/color type, and IEND presence
// directly in pure C++0x, and caps custom icon files to keep /info handshakes fast.

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/airplay_info.hpp"

namespace carplay {
namespace platform {

/// Upper bound on custom PNG files sent inline inside AirPlay `/info` (DiPlay #567).
static const size_t kMaxOemIconBytes = 256U * 1024U;
static const int32_t kMinOemIconPixels = 32;
static const int32_t kMaxOemIconPixels = 512;

/// Validates raw PNG bytes (signature, IHDR chunk, dimensions, color/bit-depth, IEND chunk)
/// and extracts pixel dimensions. Does not require libpng or zlib.
bool parsePngDimensions(const uint8_t* data,
                        size_t len,
                        int32_t& width_out,
                        int32_t& height_out);

/// Loads and validates a square custom PNG from `path` (bounded by kMaxOemIconBytes,
/// dimensions in [kMinOemIconPixels, kMaxOemIconPixels]).
bool loadOemIconFile(const std::string& path,
                     info::OemIcon& out,
                     std::string& error_out);

/// Populates the built-in clean-room roundel icon set (120x120, 180x180, 256x256 PNGs).
void defaultOemIcons(std::vector<info::OemIcon>& out);

/// Resolves the OEM icon list advertised in AirPlay `/info`:
///   1. If `!visible`, clears `out` and returns `"disabled"`.
///   2. If `!configured_path.empty()`, attempts `loadOemIconFile(configured_path)` and falls
///      back to `defaultOemIcons` (recording the warning in `warning_out`) on failure.
///   3. Otherwise checks `<data_dir>/oem_icon.png` if `data_dir` is non-empty; if present and
///      valid uses it, if present and invalid records `warning_out` and falls back to defaults.
///   4. Otherwise returns `defaultOemIcons` (`"builtin:120,180,256"`).
std::string resolveOemIcons(const std::string& data_dir,
                            const std::string& configured_path,
                            bool visible,
                            std::vector<info::OemIcon>& out,
                            std::string& warning_out);

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_OEM_ICON_HPP
