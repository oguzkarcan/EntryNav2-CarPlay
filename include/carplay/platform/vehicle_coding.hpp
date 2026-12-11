// EntryNav2-CarPlay vehicle coding helpers (controller layout, brand, RHD/LHD, series).
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads BMW HU_ENTRYNAV2 HmiMain3D IHmiVariantServer coding flags (without ever reading VIN)
// and translates them for carplayd:
//   - Controller button mapping (F-series 5-key ZBE3 vs 7-key / G-series CCS35up)
//   - Brand (BMW vs MINI, including MINI round-bezel horizontal display/touch margin)
//   - Driver side (LHD vs RHD for CarPlay dock placement)
//   - Vehicle series (e.g. "F20", "G20", "F56" -> "BMW F20" / "MINI F56")
//
// Pure header, no I/O, GCC 4.7.2 -std=gnu++0x compatible.

#ifndef CARPLAY_PLATFORM_VEHICLE_CODING_HPP
#define CARPLAY_PLATFORM_VEHICLE_CODING_HPP

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>

namespace carplay {
namespace platform {

// ---- Controller layout coding (IHmiVariantServer) ----

struct ControllerCoding {
    bool known;   // true when read from HmiMain3D coding; false = G-style default
    bool g_style; // variant 0xB80 (G-series COM/MAP layout)
    bool v5141;   // variant 0x5141 (small F-series 5-key ZBE3)
    bool v4e59;   // variant 0x4E59 (COM key present)
    bool v4f1e;   // variant 0x4F1E (NAV key present)
    bool v5486;   // variant 0x5486 (alt NAV coding)
    int role;     // IHmiVariantServer::getRole() (vtable slot 21)

    ControllerCoding()
        : known(false),
          g_style(true),
          v5141(false),
          v4e59(true),
          v4f1e(true),
          v5486(true),
          role(0) {}
};

static const unsigned kCodingVariantGStyle = 0x0B80U;
static const unsigned kCodingVariant5141 = 0x5141U;
static const unsigned kCodingVariant4E59 = 0x4E59U;
static const unsigned kCodingVariant4F1E = 0x4F1EU;
static const unsigned kCodingVariant5486 = 0x5486U;

inline ControllerCoding defaultControllerCoding() {
    return ControllerCoding();
}

// Slot indices matching CcsDecoder::kSlots (0=MENU, 1=BACK, 2=OPTION, 3=COM, 4=MEDIA, 5=NAV, 6=MAP).
enum CodingButtonSlot {
    kCodingSlotNone = -1,
    kCodingSlotMenu = 0,
    kCodingSlotBack = 1,
    kCodingSlotOption = 2,
    kCodingSlotCom = 3,
    kCodingSlotMedia = 4,
    kCodingSlotNav = 5,
    kCodingSlotMap = 6
};

// Maps an older CCS E5.01 cluster-0x00 sensor bit to iDrive's internal keycode, or -1 if unmapped.
inline int idriveKeycodeForOlderSensor(unsigned sensor_bit, const ControllerCoding& c) {
    switch (sensor_bit) {
        case 0x01U: return 1;  // MENU
        case 0x02U: return 2;  // BACK
        case 0x04U: return 3;  // OPTION
        case 0x10U: return 4;  // MEDIA (standard 7-key)
        case 0x08U:
            if (c.v5141 && !c.g_style) {
                return 15;     // MEDIA on F-series 5-key ZBE3
            }
            if (!c.g_style) {
                return 5;      // RADIO
            }
            if (c.v4e59) {
                return 6;      // TEL/COM
            }
            return (c.role == 1) ? 5 : 6;
        case 0x20U:
            if (!c.v4f1e && !c.v5486) {
                return -1;
            }
            return c.g_style ? 7 : 17;  // NAV (G) or NAV/MAP (F)
        case 0x40U:
            if (c.g_style) {
                return 17;     // MAP
            }
            return c.v4e59 ? 6 : -1;    // COM on F-series
        default:
            return -1;
    }
}

// Maps a CCS35up (E5.03 C47/C4F) push-button byte index (0..6) to iDrive's keycode.
inline int idriveKeycodeForCcs35upByte(int byte_idx, const ControllerCoding& c) {
    switch (byte_idx) {
        case 0: return 1;
        case 1: return 2;
        case 2: return 3;
        case 3: return c.g_style ? 6 : 5;
        case 4: return 4;
        case 5: return c.g_style ? 7 : 17;
        case 6: return c.g_style ? 17 : 6;
        default: return -1;
    }
}

inline int codingSlotForIdriveKeycode(int keycode, bool g_style) {
    switch (keycode) {
        case 1: return kCodingSlotMenu;
        case 2: return kCodingSlotBack;
        case 3: return kCodingSlotOption;
        case 4:
        case 5:
        case 15:
            return kCodingSlotMedia;
        case 6: return kCodingSlotCom;
        case 7: return kCodingSlotNav;
        case 17: return g_style ? kCodingSlotMap : kCodingSlotNav;
        default: return kCodingSlotNone;
    }
}

inline int olderSensorToCodingSlot(unsigned sensor_bit, const ControllerCoding& c) {
    return codingSlotForIdriveKeycode(idriveKeycodeForOlderSensor(sensor_bit, c), c.g_style);
}

inline int ccs35upByteToCodingSlot(int byte_idx, const ControllerCoding& c) {
    return codingSlotForIdriveKeycode(idriveKeycodeForCcs35upByte(byte_idx, c), c.g_style);
}

inline void formatControllerCoding(const ControllerCoding& c, char* out, size_t cap) {
    if (out == NULL || cap == 0U) {
        return;
    }
    snprintf(out, cap, "coding b80=%d 5141=%d 4e59=%d 4f1e=%d 5486=%d role=%d",
             c.g_style ? 1 : 0, c.v5141 ? 1 : 0, c.v4e59 ? 1 : 0,
             c.v4f1e ? 1 : 0, c.v5486 ? 1 : 0, c.role);
}

inline bool parseControllerCoding(const char* text, ControllerCoding& out) {
    if (text == NULL) {
        return false;
    }
    int b80 = -1, v5141 = -1, v4e59 = -1, v4f1e = -1, v5486 = -1, role = -1;
    if (sscanf(text, "coding b80=%d 5141=%d 4e59=%d 4f1e=%d 5486=%d role=%d",
               &b80, &v5141, &v4e59, &v4f1e, &v5486, &role) != 6) {
        return false;
    }
    const int bits[5] = {b80, v5141, v4e59, v4f1e, v5486};
    for (size_t i = 0; i < 5U; ++i) {
        if (bits[i] != 0 && bits[i] != 1) {
            return false;
        }
    }
    if (role < 0 || role > 255) {
        return false;
    }
    out.known = true;
    out.g_style = (b80 == 1);
    out.v5141 = (v5141 == 1);
    out.v4e59 = (v4e59 == 1);
    out.v4f1e = (v4f1e == 1);
    out.v5486 = (v5486 == 1);
    out.role = role;
    return true;
}

// ---- Vehicle brand (BMW vs MINI) ----

enum VehicleBrand {
    kVehicleBrandBmw = 0,
    kVehicleBrandMini = 1
};

static const unsigned kCodingVariantBrandMini = 0x01F8U;  // va_HMI_BRAND_mini

inline const char* vehicleBrandName(VehicleBrand brand) {
    return (brand == kVehicleBrandMini) ? "MINI" : "BMW";
}

inline bool parseVehicleBrand(const char* text, VehicleBrand& out) {
    if (text == NULL) {
        return false;
    }
    const size_t len = strcspn(text, "\r\n");
    if (len == 4U && strncmp(text, "MINI", 4U) == 0) {
        out = kVehicleBrandMini;
        return true;
    }
    if (len == 3U && strncmp(text, "BMW", 3U) == 0) {
        out = kVehicleBrandBmw;
        return true;
    }
    return false;
}

// Horizontal margin obscured on each edge by the MINI circular central bezel (~40 px on 1280 px).
inline uint32_t miniRoundBezelMarginPx(VehicleBrand brand, uint32_t panel_width) {
    if (brand != kVehicleBrandMini || panel_width == 0U) {
        return 0U;
    }
    return (40U * panel_width + 640U) / 1280U;
}

// ---- Driver side (LHD / RHD) ----

static const unsigned kCodingVariantLhd = 0x0954U;  // va_TYP_LENKUNG_linkslenker
static const unsigned kCodingVariantRhd = 0x0955U;  // va_TYP_LENKUNG_rechtslenker

inline const char* driverSideLabel(bool right_hand_drive) {
    return right_hand_drive ? "right" : "left";
}

inline bool parseDriverSide(const char* text, bool& right_hand_drive_out) {
    if (text == NULL) {
        return false;
    }
    const size_t len = strcspn(text, "\r\n");
    if (len == 5U && strncmp(text, "right", 5U) == 0) {
        right_hand_drive_out = true;
        return true;
    }
    if (len == 4U && strncmp(text, "left", 4U) == 0) {
        right_hand_drive_out = false;
        return true;
    }
    return false;
}

// ---- Vehicle series (BAUREIHE coding byte; never reads VIN) ----

struct VehicleSeriesVariant {
    unsigned variant_id;
    const char* code;
};

static const unsigned kCodingVariantSeriesUnknown = 0x053CU;  // va_BAUREIHE_Unbekannt

static const VehicleSeriesVariant kVehicleSeriesVariants[] = {
    // BMW F-series
    {0x053DU, "F01"}, {0x053EU, "F02"}, {0x053FU, "F03"}, {0x0540U, "F04"},
    {0x0541U, "F06"}, {0x0542U, "F07"}, {0x0543U, "F10"}, {0x0544U, "F11"},
    {0x0545U, "F12"}, {0x0546U, "F13"}, {0x0547U, "F15"}, {0x0548U, "F16"},
    {0x0549U, "F18"}, {0x054AU, "F20"}, {0x054BU, "F21"}, {0x054CU, "F22"},
    {0x054DU, "F23"}, {0x054EU, "F25"}, {0x054FU, "F26"}, {0x0550U, "F30"},
    {0x0551U, "F31"}, {0x0552U, "F32"}, {0x0553U, "F33"}, {0x0554U, "F34"},
    {0x0555U, "F35"}, {0x0556U, "F36"}, {0x0EFFU, "F39"}, {0x0E9CU, "F40"},
    {0x0F50U, "F44"}, {0x0557U, "F45"}, {0x0558U, "F46"}, {0x0559U, "F47"},
    {0x055AU, "F48"}, {0x055BU, "F49"}, {0x0A52U, "F52"}, {0x0561U, "F80"},
    {0x0562U, "F82"}, {0x0563U, "F83"}, {0x0564U, "F85"}, {0x0565U, "F86"},
    {0x0C9BU, "F87"}, {0x0E9BU, "F88"}, {0x0DBBU, "F90"}, {0x0E10U, "F91"},
    {0x0E11U, "F92"}, {0x0E12U, "F97"}, {0x0E13U, "F98"},
    // MINI
    {0x055CU, "F54"}, {0x055DU, "F55"}, {0x055EU, "F56"}, {0x055FU, "F57"},
    {0x0560U, "F60"},
    // BMW G-series
    {0x0DCDU, "G01"}, {0x0DCEU, "G02"}, {0x0DBCU, "G05"}, {0x0DBDU, "G06"},
    {0x0DBEU, "G07"}, {0x0DBFU, "G08"}, {0x0956U, "G11"}, {0x0957U, "G12"},
    {0x0DC0U, "G14"}, {0x0DC1U, "G15"}, {0x0DC2U, "G16"}, {0x0DC3U, "G20"},
    {0x0DC4U, "G21"}, {0x0DC5U, "G22"}, {0x0DC6U, "G23"}, {0x0DC7U, "G24"},
    {0x0DC8U, "G26"}, {0x0DC9U, "G28"}, {0x0DCAU, "G29"}, {0x0B8FU, "G30"},
    {0x0B90U, "G31"}, {0x0DCCU, "G32"}, {0x0B91U, "G38"},
    // BMW i / Supra
    {0x056BU, "I01"}, {0x056CU, "I12"}, {0x0EE9U, "I15"}, {0x0DCBU, "J29"},
    // Rolls-Royce
    {0x0566U, "RR04"}, {0x0567U, "RR05"}, {0x0B68U, "RR06"}, {0x0568U, "RR11"},
    {0x0569U, "RR12"}, {0x056AU, "RR14"}, {0x0F56U, "RR21"}, {0x0F57U, "RR22"},
    {0x0E2DU, "RR24"}, {0x0E2EU, "RR25"}, {0x0E2CU, "RR31"}
};

static const size_t kVehicleSeriesVariantCount =
    sizeof(kVehicleSeriesVariants) / sizeof(kVehicleSeriesVariants[0]);

inline bool parseVehicleSeries(const char* text, std::string& out) {
    if (text == NULL) {
        return false;
    }
    const size_t len = strcspn(text, "\r\n");
    if (len < 2U || len > 5U) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const char ch = text[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))) {
            return false;
        }
    }
    out.assign(text, len);
    return true;
}

inline std::string formatVehicleDisplayModel(VehicleBrand brand, const std::string& series) {
    if (series.empty()) {
        return std::string();
    }
    return std::string(vehicleBrandName(brand)) + " " + series;
}

// ---- Factory navigation coding (coding/NAVIGATION via pclKeyReadData) ----
// Matches EntryNav2-Android-Auto nav_coding.hpp: variants 1, 2, 4, 6, 7, 9 (bitmask 0x2D6)
// represent BMW factory navigation. Variant 0 (or any non-bitmask 0..15 value) = no BMW nav.

static const char kNavigationCodingKey[] = "coding/NAVIGATION";
static const int kNavigationCodingRead = 100;
static const int kNavigationVariantByte = 9;
static const unsigned kFactoryNavigationMask = 0x2D6U;

inline int navigationVariant(const uint8_t* block, int size) {
    if (block == NULL || size <= kNavigationVariantByte) {
        return -1;
    }
    return static_cast<int>(block[kNavigationVariantByte] & 0x0FU);
}

inline bool factoryNavigation(int variant) {
    return variant >= 0 && variant <= 15 && ((kFactoryNavigationMask >> variant) & 1U) != 0U;
}

inline bool parseNavigationVariant(const char* text, int& out) {
    if (text == NULL) {
        return false;
    }
    const size_t len = strcspn(text, "\r\n");
    if (len < 1U || len > 2U) {
        return false;
    }
    int v = 0;
    for (size_t i = 0; i < len; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        v = v * 10 + (text[i] - '0');
    }
    if (v < 0 || v > 15) {
        return false;
    }
    out = v;
    return true;
}

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_VEHICLE_CODING_HPP
