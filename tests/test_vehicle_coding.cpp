// Unit tests for vehicle coding auto-detection (controller layout, BMW/MINI brand + bezel,
// LHD/RHD driver side, and BAUREIHE vehicle series).
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/evo_ccs.hpp"
#include "carplay/platform/vehicle_coding.hpp"
#include "test_support.hpp"

#include <string.h>

#include <string>

namespace plat = carplay::platform;

TEST_CASE(controllerCodingFormatAndParse) {
    plat::ControllerCoding in;
    in.known = true;
    in.g_style = false;
    in.v5141 = true;
    in.v4e59 = false;
    in.v4f1e = true;
    in.v5486 = false;
    in.role = 2;

    char buf[96];
    plat::formatControllerCoding(in, buf, sizeof(buf));
    CHECK_EQ(std::string("coding b80=0 5141=1 4e59=0 4f1e=1 5486=0 role=2"), std::string(buf));

    plat::ControllerCoding out;
    REQUIRE(plat::parseControllerCoding(buf, out));
    CHECK(out.known);
    CHECK(!out.g_style);
    CHECK(out.v5141);
    CHECK(!out.v4e59);
    CHECK(out.v4f1e);
    CHECK(!out.v5486);
    CHECK_EQ(2, out.role);

    plat::ControllerCoding bad;
    CHECK(!plat::parseControllerCoding("coding b80=2 5141=0 4e59=0 4f1e=0 5486=0 role=0", bad));
    CHECK(!plat::parseControllerCoding("garbage", bad));
    CHECK(!plat::parseControllerCoding(NULL, bad));
}

TEST_CASE(fSeriesFiveKeyZbe3VsGSeriesMapping) {
    plat::ControllerCoding f20;
    f20.known = true;
    f20.g_style = false;
    f20.v5141 = true;
    f20.v4e59 = true;
    f20.v4f1e = true;
    f20.v5486 = true;
    f20.role = 0;

    // On F-series 5-key ZBE3: sensor 0x08 is MEDIA, 0x20 is NAV, 0x40 is COM.
    CHECK_EQ(static_cast<int>(plat::kCodingSlotMenu), plat::olderSensorToCodingSlot(0x01U, f20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotBack), plat::olderSensorToCodingSlot(0x02U, f20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotOption), plat::olderSensorToCodingSlot(0x04U, f20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotMedia), plat::olderSensorToCodingSlot(0x08U, f20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotNav), plat::olderSensorToCodingSlot(0x20U, f20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotCom), plat::olderSensorToCodingSlot(0x40U, f20));

    // CCS35up on F-series: byte 3 -> RADIO/MEDIA, byte 5 -> NAV, byte 6 -> COM.
    CHECK_EQ(static_cast<int>(plat::kCodingSlotMedia), plat::ccs35upByteToCodingSlot(3, f20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotNav), plat::ccs35upByteToCodingSlot(5, f20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotCom), plat::ccs35upByteToCodingSlot(6, f20));

    // On G-series: sensor 0x08 -> COM, 0x20 -> NAV, 0x40 -> MAP; CCS35up byte 3 -> COM, 6 -> MAP.
    plat::ControllerCoding g20;
    g20.known = true;
    g20.g_style = true;
    g20.v5141 = false;
    g20.v4e59 = true;
    g20.v4f1e = true;
    g20.v5486 = true;
    CHECK_EQ(static_cast<int>(plat::kCodingSlotCom), plat::olderSensorToCodingSlot(0x08U, g20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotNav), plat::olderSensorToCodingSlot(0x20U, g20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotMap), plat::olderSensorToCodingSlot(0x40U, g20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotCom), plat::ccs35upByteToCodingSlot(3, g20));
    CHECK_EQ(static_cast<int>(plat::kCodingSlotMap), plat::ccs35upByteToCodingSlot(6, g20));

    // Verify CcsDecoder honors coding for CCS35up packet (E5.03 C47): byte 3 pressed -> MEDIA on F20.
    plat::CcsDecoder dec;
    dec.setControllerCoding(f20);
    uint8_t pkt[7];
    memset(pkt, 0, sizeof(pkt));
    pkt[3] = 0x01U;  // byte 3 pressed -> RADIO/MEDIA on F-series coding
    plat::CcsEvent evs[8];
    const int n = dec.feed(0xE5U, 0x03U, 0xC47U, 0x0CU, pkt, sizeof(pkt), evs, 8);
    REQUIRE(n == 1);
    CHECK_EQ(static_cast<int>(plat::kCcsKeyMedia), static_cast<int>(evs[0].key));
    CHECK(evs[0].down);
}

TEST_CASE(brandBezelDriverSideAndSeries) {
    plat::VehicleBrand brand = plat::kVehicleBrandBmw;
    REQUIRE(plat::parseVehicleBrand("MINI\n", brand));
    CHECK_EQ(static_cast<int>(plat::kVehicleBrandMini), static_cast<int>(brand));
    CHECK_EQ(40U, plat::miniRoundBezelMarginPx(brand, 1280U));
    CHECK_EQ(25U, plat::miniRoundBezelMarginPx(brand, 800U));

    REQUIRE(plat::parseVehicleBrand("BMW\r\n", brand));
    CHECK_EQ(static_cast<int>(plat::kVehicleBrandBmw), static_cast<int>(brand));
    CHECK_EQ(0U, plat::miniRoundBezelMarginPx(brand, 1280U));
    CHECK(!plat::parseVehicleBrand("AUDI", brand));

    bool rhd = false;
    REQUIRE(plat::parseDriverSide("right\n", rhd));
    CHECK(rhd);
    REQUIRE(plat::parseDriverSide("left", rhd));
    CHECK(!rhd);
    CHECK(!plat::parseDriverSide("center", rhd));

    std::string series;
    REQUIRE(plat::parseVehicleSeries("F20\n", series));
    CHECK_EQ(std::string("F20"), series);
    CHECK_EQ(std::string("BMW F20"), plat::formatVehicleDisplayModel(plat::kVehicleBrandBmw, series));
    CHECK_EQ(std::string("MINI F56"), plat::formatVehicleDisplayModel(plat::kVehicleBrandMini, "F56"));
    CHECK(!plat::parseVehicleSeries("f20", series));
    CHECK(!plat::parseVehicleSeries("WBA1234567", series));
}

int main() {
    return test_support::runAll("test_vehicle_coding");
}
