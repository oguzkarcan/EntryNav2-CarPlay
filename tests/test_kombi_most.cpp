// Unit tests for CarPlay iAP2 RouteGuidance decoding and F-series 6WA MOST HUD_Terminal driver.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/iap2_route_guidance.hpp"
#include "carplay/iap2_wire.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/kombi_most.hpp"
#include "test_support.hpp"

#include <string>
#include <vector>

namespace iap2 = carplay::iap2;
namespace plat = carplay::platform;

namespace {

struct SentVmostMsg {
    uint16_t addr;
    uint8_t fblock;
    uint8_t inst;
    uint16_t fkt;
    uint8_t op;
    uint32_t channel;
    std::vector<uint8_t> data;
};

struct FblockEvent {
    uint8_t fblock;
    uint8_t inst;
    bool on;
};

class MockVmostPort : public plat::VmostPort {
public:
    std::vector<uint16_t> shadowed;
    std::vector<uint16_t> unshadowed;
    std::vector<SentVmostMsg> sent;
    std::vector<FblockEvent> fblocks;
    unsigned flushes;
    int pumped_ms;
    bool deregistered_before_first_pump;

    MockVmostPort()
        : flushes(0U), pumped_ms(0), deregistered_before_first_pump(false) {}

    virtual bool shadowRegister(uint8_t fblock_id, uint8_t inst) {
        shadowed.push_back(static_cast<uint16_t>((static_cast<uint16_t>(fblock_id) << 8) | inst));
        return true;
    }
    virtual void shadowDeregister(uint8_t fblock_id, uint8_t inst) {
        unshadowed.push_back(static_cast<uint16_t>((static_cast<uint16_t>(fblock_id) << 8) | inst));
    }
    virtual bool send(plat::VmostMsgOut& msg) {
        SentVmostMsg m;
        m.addr = msg.addr;
        m.fblock = msg.fblock;
        m.inst = msg.inst;
        m.fkt = msg.fkt;
        m.op = static_cast<uint8_t>(msg.op);
        m.channel = msg.channel;
        if (msg.data != NULL && msg.len > 0U) {
            m.data.assign(msg.data, msg.data + msg.len);
        }
        sent.push_back(m);
        return true;
    }
    virtual int fblock(uint8_t fblock_id, uint8_t inst, bool on) {
        FblockEvent ev;
        ev.fblock = fblock_id;
        ev.inst = inst;
        ev.on = on;
        fblocks.push_back(ev);
        if (!on && fblock_id == plat::kMostNavFblock && pumped_ms == 0) {
            deregistered_before_first_pump = true;
        }
        return 0;
    }
    virtual int flush(uint16_t /*addr*/, uint8_t /*fblock_id*/, uint8_t /*inst*/) {
        ++flushes;
        return 0;
    }
    virtual void pump(int ms) {
        pumped_ms += ms;
    }
};

}  // namespace

TEST_CASE(iap2RouteGuidanceTrackerDecodesCsmStream) {
    iap2::RouteGuidanceTracker tracker;
    CHECK(!tracker.active());

    // Build ManeuverUpdate (0x5202): index=1, type=2 (RightTurn), afterRoad="Main St".
    iap2::ParameterList mp;
    mp.addU16(1U, 1U);
    mp.addU8(3U, 2U);
    mp.addString(4U, "Main St");
    iap2::Frame mf;
    REQUIRE(iap2::Frame::build(iap2::msg::kRouteGuidanceManeuverUpdate, mp, mf));
    std::vector<uint8_t> mbytes;
    REQUIRE(iap2::CsmFramer::encodeFrame(mf, mbytes));

    // Build RouteGuidanceUpdate (0x5201): state=1 (RouteActive), dist="250", unit=2 (m), activeIdx=1.
    iap2::ParameterList gp;
    gp.addU8(1U, 1U);
    gp.addString(8U, "250");
    gp.addU8(9U, 2U);
    gp.addU16(15U, 1U);
    iap2::Frame gf;
    REQUIRE(iap2::Frame::build(iap2::msg::kRouteGuidanceUpdate, gp, gf));
    std::vector<uint8_t> gbytes;
    REQUIRE(iap2::CsmFramer::encodeFrame(gf, gbytes));

    std::vector<uint8_t> combined = mbytes;
    combined.insert(combined.end(), gbytes.begin(), gbytes.end());
    REQUIRE(tracker.feedCsmBytes(&combined[0], combined.size()));

    const iap2::RouteGuidanceSnapshot& s = tracker.snapshot();
    CHECK(s.active);
    CHECK_EQ(static_cast<int>(iap2::kKombiDirRight), static_cast<int>(s.direction));
    CHECK_EQ(std::string("250"), s.distance);
    CHECK_EQ(std::string("m"), s.unit);
    CHECK_EQ(std::string("Main St"), s.street);

    // Stop guidance clears active state.
    iap2::Frame stop_f(iap2::msg::kStopRouteGuidanceUpdates, std::vector<uint8_t>());
    REQUIRE(tracker.feedFrame(stop_f));
    CHECK(!tracker.active());
}

TEST_CASE(mostRegistrySizeValidationAndArpHelpers) {
    // CentralRegistry reply: [0x01, 0x05, 0x82, 0x00] -> HUD_Terminal at 0x0105.
    const uint8_t reg[] = {0x01U, 0x01U, 0x52U, 0x00U, 0x01U, 0x05U, 0x82U, 0x00U};
    uint16_t addr = 0U;
    REQUIRE(plat::parseMostCentralRegistry(reg, sizeof(reg), 0x82U, 0x00U, addr));
    CHECK_EQ(static_cast<uint16_t>(0x0105U), addr);

    // Field size reply: field=1, w=120, h=120.
    const uint8_t sz[] = {0x00U, 0x01U, 0x00U, 0x78U, 0x00U, 0x78U};
    uint16_t field = 0U;
    plat::MostHudFieldSize fsz;
    REQUIRE(plat::parseMostHudFieldSize(sz, sizeof(sz), field, fsz));
    CHECK_EQ(static_cast<uint16_t>(1U), field);
    CHECK_EQ(static_cast<uint16_t>(120U), fsz.w);
    CHECK_EQ(static_cast<uint16_t>(120U), fsz.h);

    // Fields 1..4 are text fields; fields 5 & 6 (indices 4 & 5) are double-buffered arrow pictures.
    plat::MostHudFieldSize ok_sizes[6] = {
        plat::MostHudFieldSize(200U, 30U),
        plat::MostHudFieldSize(80U, 30U),
        plat::MostHudFieldSize(40U, 30U),
        plat::MostHudFieldSize(80U, 20U),
        plat::MostHudFieldSize(120U, 120U),
        plat::MostHudFieldSize(120U, 120U)
    };
    std::string reason;
    CHECK(plat::validateMostHudSizes(ok_sizes, &reason));

    ok_sizes[5].w = 100U;  // mismatched picture buffers 5 & 6
    CHECK(!plat::validateMostHudSizes(ok_sizes, &reason));

    const std::string arp =
        "IP address       HW type     Flags       HW address            Mask     Device\n"
        "160.48.199.98    0x1         0x2         aa:bb:cc:dd:ee:ff     *        eth0\n"
        "160.48.199.99    0x1         0x0         00:00:00:00:00:00     *        eth0\n";
    CHECK(plat::arpTableHasCompleteEntry(arp, "160.48.199.98"));
    CHECK(!plat::arpTableHasCompleteEntry(arp, "160.48.199.99"));
}

TEST_CASE(kombiMostStateMachineDrawsAndYieldsToBmwNav) {
    plat::KombiMostConfig cfg;
    cfg.enabled = true;
    cfg.off_file = "/tmp/nonexistent-kombi-off-test-file";
    cfg.marker_file = "";
    cfg.ethernet_kombi_ip = "";  // disable host /proc/net/arp check in unit test

    plat::KombiMostHud hud(cfg);
    MockVmostPort port;

    iap2::RouteGuidanceSnapshot snap;
    snap.active = true;
    snap.direction = iap2::kKombiDirLeft;
    snap.distance = "150";
    snap.unit = "m";
    snap.street = "Broadway";
    hud.updateGuidance(snap);

    // Tick 1 -> starts NetworkMaster CentralRegistry lookup (0x02.00 / 0xA01).
    hud.tick(1000U, port);
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseLookup), static_cast<int>(hud.phase()));
    REQUIRE(!port.sent.empty());
    CHECK_EQ(static_cast<uint16_t>(plat::kMostRegistryFkt), port.sent.back().fkt);

    // Deliver CentralRegistry Status containing HUD_Terminal 0x82.00 at 0x0109.
    const uint8_t reg[] = {0x01U, 0x09U, 0x82U, 0x00U};
    plat::VmostMsgView rm;
    rm.fblock = plat::kMostRegistryFblock;
    rm.inst = plat::kMostRegistryInst;
    rm.fkt = plat::kMostRegistryFkt;
    rm.op = 0x0CU;  // Status
    rm.data = reg;
    rm.len = sizeof(reg);
    CHECK(hud.wants(rm));
    hud.onMessage(rm);
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseSizing), static_cast<int>(hud.phase()));

    // Pump size queries and respond with ResultAck (0x0D) for all 6 fields (5 & 6 are picture buffers).
    for (uint16_t f = 1U; f <= 6U; ++f) {
        hud.tick(1000U + f * 30U, port);
        const uint8_t sz[6] = {
            0x00U, static_cast<uint8_t>(f),
            0x00U, static_cast<uint8_t>(f >= 5U ? 120U : 160U),
            0x00U, static_cast<uint8_t>(f >= 5U ? 120U : 30U)
        };
        plat::VmostMsgView sm;
        sm.fblock = plat::kMostHudFblock;
        sm.inst = plat::kMostHudInst;
        sm.fkt = plat::kMostHudSize;
        sm.op = plat::kMostOpResultAck;
        sm.data = sz;
        sm.len = sizeof(sz);
        hud.onMessage(sm);
    }
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseReady), static_cast<int>(hud.phase()));

    // Tick renders arrow + text to 0x0109.
    const size_t before_draw = port.sent.size();
    hud.tick(2000U, port);
    CHECK(hud.isShowing());
    REQUIRE(port.sent.size() > before_draw);

    // Ack our in-flight call, then deliver an unsolicited HUD_Terminal StartResultAck (BMW OEM nav).
    plat::VmostMsgView ack;
    ack.fblock = plat::kMostHudFblock;
    ack.inst = plat::kMostHudInst;
    ack.fkt = port.sent.back().fkt;
    ack.op = plat::kMostOpResultAck;
    hud.onMessage(ack);

    const uint8_t nav_draw[] = {0x00U, 0x05U, 0x01U};
    plat::VmostMsgView bm;
    bm.fblock = plat::kMostHudFblock;
    bm.inst = plat::kMostHudInst;
    bm.fkt = plat::kMostHudShow;
    bm.op = plat::kMostOpStartResultAck;
    bm.data = nav_draw;
    bm.len = sizeof(nav_draw);
    hud.onMessage(bm);
    CHECK(!hud.isShowing());

    hud.finish(port);
    CHECK(!port.unshadowed.empty());
}

TEST_CASE(kombiMostPausesOnClusterErrorAck) {
    plat::KombiMostConfig cfg;
    cfg.enabled = true;
    cfg.off_file = "/tmp/nonexistent-kombi-off-test-file";
    cfg.marker_file = "/tmp/test-kombi-most-err-marker";
    cfg.ethernet_kombi_ip = "";
    plat::KombiMostHud hud(cfg);
    MockVmostPort port;

    // Also verify wired iAP2 direct Frame path (0x5202 + 0x5201 -> 0x5203).
    iap2::RouteGuidanceTracker tracker;
    iap2::ParameterList mp;
    mp.addU16(1U, 1U);
    mp.addU8(3U, 2U);  // RightTurn
    mp.addString(4U, "Bagdat Cd");
    iap2::Frame mf;
    REQUIRE(iap2::Frame::build(iap2::msg::kRouteGuidanceManeuverUpdate, mp, mf));
    CHECK(tracker.feedFrame(mf));

    iap2::ParameterList gp;
    gp.addU8(1U, 1U);  // Route guidance active
    gp.addString(8U, "200");
    gp.addU8(9U, 2U);  // meters
    std::vector<uint16_t> mlist;
    mlist.push_back(1U);
    mlist.push_back(2U);
    gp.addU16List(15U, mlist);
    iap2::Frame gf;
    REQUIRE(iap2::Frame::build(iap2::msg::kRouteGuidanceUpdate, gp, gf));
    CHECK(tracker.feedFrame(gf));
    CHECK(tracker.active());
    CHECK_EQ(static_cast<int>(iap2::kKombiDirRight), static_cast<int>(tracker.snapshot().direction));
    CHECK_EQ(std::string("200"), tracker.snapshot().distance);
    CHECK_EQ(std::string("m"), tracker.snapshot().unit);
    CHECK_EQ(std::string("Bagdat Cd"), tracker.snapshot().street);

    // Verify 6WA HUD_Terminal AddPolygon (0x21D) uses 16-bit idx + SetLineWidth(0).
    std::vector<plat::MostHudCall> draw_calls;
    const std::vector<plat::MostHudShape> shapes =
        plat::buildKombiArrowShapes(iap2::kKombiDirRight, 176U, 126U);
    REQUIRE(!shapes.empty());
    plat::appendPictureDrawCalls(shapes, 6U, draw_calls);
    REQUIRE(draw_calls.size() >= 4U);
    CHECK_EQ(static_cast<uint16_t>(plat::kMostHudEmpty), draw_calls[0].fkt);
    CHECK_EQ(static_cast<uint16_t>(plat::kMostHudLineWidth), draw_calls[1].fkt);
    REQUIRE(draw_calls[1].data.size() == 3U);
    CHECK_EQ(static_cast<uint8_t>(0x00U), draw_calls[1].data[2]);
    bool saw_poly = false;
    for (size_t i = 0U; i < draw_calls.size(); ++i) {
        if (draw_calls[i].fkt == static_cast<uint16_t>(plat::kMostHudPolygon)) {
            saw_poly = true;
            // [h16][idx16][0x03][k][x16 y16]*k => 6 + 4*k bytes
            REQUIRE(draw_calls[i].data.size() >= 6U);
            CHECK_EQ(static_cast<uint8_t>(0x03U), draw_calls[i].data[4]);
            const size_t k = draw_calls[i].data[5];
            CHECK_EQ(static_cast<size_t>(6U + 4U * k), draw_calls[i].data.size());
        }
    }
    CHECK(saw_poly);

    hud.updateGuidance(tracker.snapshot());

    hud.tick(1000U, port);
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseLookup), static_cast<int>(hud.phase()));

    const uint8_t reg_payload[] = {0x01U, 0x01U, 0x82U, 0x00U};
    plat::VmostMsgView reg_msg;
    reg_msg.fblock = plat::kMostRegistryFblock;
    reg_msg.inst = plat::kMostRegistryInst;
    reg_msg.fkt = plat::kMostRegistryFkt;
    reg_msg.op = plat::kMostOpStatus;
    reg_msg.data = reg_payload;
    reg_msg.len = sizeof(reg_payload);
    hud.onMessage(reg_msg);
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseSizing), static_cast<int>(hud.phase()));

    // Flush the 6 size queries and return ErrorAck for each (navigation file absent -> no create).
    for (uint16_t f = 1U; f <= 6U; ++f) {
        hud.tick(1020U + f * 30U, port);
        const uint8_t err_payload[] = {0x00U, static_cast<uint8_t>(f), 0x07U};
        plat::VmostMsgView err_msg;
        err_msg.addr = 0x0101U;
        err_msg.fblock = plat::kMostHudFblock;
        err_msg.inst = plat::kMostHudInst;
        err_msg.fkt = plat::kMostHudSize;
        err_msg.op = plat::kMostOpErrorAck;
        err_msg.data = err_payload;
        err_msg.len = sizeof(err_payload);
        hud.onMessage(err_msg);
    }
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseStopped), static_cast<int>(hud.phase()));
    CHECK(port.fblocks.empty());

    // StopRouteGuidanceUpdates (0x5203) clears tracker; session end resets HUD to idle.
    iap2::Frame sf;
    sf.message_id = iap2::msg::kStopRouteGuidanceUpdates;
    CHECK(tracker.feedFrame(sf));
    CHECK(!tracker.active());

    hud.onSessionEnded();
    hud.tick(1500U, port);
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseIdle), static_cast<int>(hud.phase()));
}

TEST_CASE(kombiMostCreatesAndAdoptsFieldsWithoutNavigation) {
    const std::string nav_file = "/tmp/test-kombi-most-nav-0";
    const uint8_t zero_line[] = {'0', '\n'};
    REQUIRE(plat::writeFileAtomic(nav_file, zero_line, sizeof(zero_line)));

    // --- Run 1: sizes refused -> creates 6 objects, adds 5 children, keeps 52/00, draws on ch2 ---
    {
        plat::KombiMostConfig cfg;
        cfg.enabled = true;
        cfg.off_file = "/tmp/nonexistent-kombi-off-test-file";
        cfg.marker_file = "/tmp/test-kombi-most-create-marker";
        cfg.navigation_file = nav_file;
        cfg.ethernet_kombi_ip = "";
        plat::KombiMostHud hud(cfg);
        MockVmostPort port;

        iap2::RouteGuidanceSnapshot snap;
        snap.active = true;
        snap.direction = iap2::kKombiDirLeft;
        snap.distance = "150";
        snap.unit = "m";
        snap.street = "Istiklal Cd";
        hud.updateGuidance(snap);

        hud.tick(1000U, port);
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseLookup), static_cast<int>(hud.phase()));

        // Registry with HUD_Terminal 82/00 at 0x0101 and NO 0x52 entry.
        const uint8_t reg_payload[] = {0x01U, 0x01U, 0x82U, 0x00U};
        plat::VmostMsgView reg_msg;
        reg_msg.fblock = plat::kMostRegistryFblock;
        reg_msg.inst = plat::kMostRegistryInst;
        reg_msg.fkt = plat::kMostRegistryFkt;
        reg_msg.op = plat::kMostOpStatus;
        reg_msg.data = reg_payload;
        reg_msg.len = sizeof(reg_payload);
        hud.onMessage(reg_msg);
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseSizing), static_cast<int>(hud.phase()));

        // Cluster refuses all 6 size reads -> enters kPhaseCreating.
        for (uint16_t f = 1U; f <= 6U; ++f) {
            hud.tick(1020U + f * 30U, port);
            const uint8_t err_payload[] = {0x00U, static_cast<uint8_t>(f), 0x07U};
            plat::VmostMsgView err_msg;
            err_msg.addr = 0x0101U;
            err_msg.fblock = plat::kMostHudFblock;
            err_msg.inst = plat::kMostHudInst;
            err_msg.fkt = plat::kMostHudSize;
            err_msg.op = plat::kMostOpErrorAck;
            err_msg.data = err_payload;
            err_msg.len = sizeof(err_payload);
            hud.onMessage(err_msg);
        }
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseCreating), static_cast<int>(hud.phase()));

        // Step 0: registers FBlock 52/00.
        hud.tick(1300U, port);
        REQUIRE(port.fblocks.size() == 1U);
        CHECK_EQ(plat::kMostNavFblock, port.fblocks[0].fblock);
        CHECK(port.fblocks[0].on);
        CHECK(hud.navRegistered());

        // Foreign 0xCFF offer (wrong addr) is ignored; cluster's 0xCFF offer is answered [0x00].
        plat::VmostMsgView bad_cff;
        bad_cff.addr = 0x0140U;
        bad_cff.fblock = plat::kMostNavFblock;
        bad_cff.inst = plat::kMostNavInst;
        bad_cff.fkt = plat::kMostNavMovedFkt;
        bad_cff.op = plat::kMostOpStartResult;
        hud.onMessage(bad_cff);
        hud.tick(1350U, port);

        plat::VmostMsgView cff;
        cff.addr = 0x0101U;
        cff.fblock = plat::kMostNavFblock;
        cff.inst = plat::kMostNavInst;
        cff.fkt = plat::kMostNavMovedFkt;
        cff.op = plat::kMostOpStartResult;
        hud.onMessage(cff);
        hud.tick(1400U, port);  // replies to 0xCFF and advances to step 2
        hud.tick(1450U, port);  // step 2: opens F1/05 packet connection
        hud.tick(2300U, port);  // step 3 (after 800 ms): sends 6 CreateInstance (0x200) + flush

        // Answer all 6 CreateInstance calls with assigned IDs 1..6.
        const uint16_t handles[6] = {0x0100U, 0x0102U, 0x0103U, 0x0104U, 0x0105U, 0x0106U};
        for (size_t i = 0U; i < 6U; ++i) {
            const uint8_t ans[4] = {
                static_cast<uint8_t>(handles[i] >> 8),
                static_cast<uint8_t>(handles[i] & 0xFFU),
                0x00U,
                static_cast<uint8_t>(i + 1U)
            };
            plat::VmostMsgView m;
            m.addr = 0x0101U;
            m.fblock = plat::kMostHudFblock;
            m.inst = plat::kMostHudInst;
            m.fkt = plat::kMostHudCreate;
            m.op = plat::kMostOpResultAck;
            m.data = ans;
            m.len = sizeof(ans);
            hud.onMessage(m);
        }
        hud.tick(2350U, port);  // step 4 -> sends 5 FrameAddItem (0x22B) + flush

        // Answer all 5 FrameAddItem calls echoing [frame=1][child=2..6].
        for (uint8_t ch = 2U; ch <= 6U; ++ch) {
            const uint8_t ans[4] = {0x00U, 0x01U, 0x00U, ch};
            plat::VmostMsgView m;
            m.addr = 0x0101U;
            m.fblock = plat::kMostHudFblock;
            m.inst = plat::kMostHudInst;
            m.fkt = plat::kMostHudFrameAdd;
            m.op = plat::kMostOpResultAck;
            m.data = ans;
            m.len = sizeof(ans);
            hud.onMessage(m);
        }
        hud.tick(2400U, port);  // step 5 -> fieldsCreated_=true, 52/00 KEPT, transitions to Sizing
        CHECK(hud.fieldsCreated());
        CHECK(hud.navRegistered());
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseSizing), static_cast<int>(hud.phase()));

        // Answer the 6 size queries -> Ready!
        const uint16_t dims[6][2] = {
            {272U, 200U}, {272U, 30U}, {80U, 30U}, {80U, 30U}, {176U, 126U}, {176U, 126U}
        };
        for (size_t i = 0U; i < 6U; ++i) {
            hud.tick(2450U + static_cast<uint32_t>(i) * 30U, port);
            const uint8_t sz[6] = {
                0x00U, static_cast<uint8_t>(i + 1U),
                static_cast<uint8_t>(dims[i][0] >> 8), static_cast<uint8_t>(dims[i][0] & 0xFFU),
                static_cast<uint8_t>(dims[i][1] >> 8), static_cast<uint8_t>(dims[i][1] & 0xFFU)
            };
            plat::VmostMsgView m;
            m.addr = 0x0101U;
            m.fblock = plat::kMostHudFblock;
            m.inst = plat::kMostHudInst;
            m.fkt = plat::kMostHudSize;
            m.op = plat::kMostOpResultAck;
            m.data = sz;
            m.len = sizeof(sz);
            hud.onMessage(m);
        }
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseReady), static_cast<int>(hud.phase()));

        // Draw arrow and verify channel 2 + flush used.
        const unsigned flushes_before = port.flushes;
        hud.tick(2700U, port);
        CHECK(hud.isShowing());
        CHECK(port.flushes > flushes_before);

        // finish() releases objects and gives 52/00 back first.
        hud.finish(port);
        CHECK(!hud.navRegistered());
        CHECK(port.deregistered_before_first_pump);
        CHECK(port.pumped_ms <= 2500);
    }

    // --- Run 2: leftover fields on cluster -> adopted without sending 0x200 ---
    {
        plat::KombiMostConfig cfg;
        cfg.enabled = true;
        cfg.off_file = "/tmp/nonexistent-kombi-off-test-file";
        cfg.marker_file = "/tmp/test-kombi-most-adopt-marker";
        cfg.navigation_file = nav_file;
        cfg.ethernet_kombi_ip = "";
        plat::KombiMostHud hud(cfg);
        MockVmostPort port;

        iap2::RouteGuidanceSnapshot snap;
        snap.active = true;
        snap.direction = iap2::kKombiDirStraight;
        snap.distance = "500";
        snap.unit = "m";
        snap.street = "Moda Cd";
        hud.updateGuidance(snap);

        hud.tick(1000U, port);
        const uint8_t reg_payload[] = {0x01U, 0x01U, 0x82U, 0x00U};
        plat::VmostMsgView reg_msg;
        reg_msg.fblock = plat::kMostRegistryFblock;
        reg_msg.inst = plat::kMostRegistryInst;
        reg_msg.fkt = plat::kMostRegistryFkt;
        reg_msg.op = plat::kMostOpStatus;
        reg_msg.data = reg_payload;
        reg_msg.len = sizeof(reg_payload);
        hud.onMessage(reg_msg);

        // All 6 sizes read fine on a car without BMW nav -> adopt!
        const uint16_t dims[6][2] = {
            {272U, 200U}, {272U, 30U}, {80U, 30U}, {80U, 30U}, {176U, 126U}, {176U, 126U}
        };
        for (size_t i = 0U; i < 6U; ++i) {
            hud.tick(1030U + static_cast<uint32_t>(i) * 30U, port);
            const uint8_t sz[6] = {
                0x00U, static_cast<uint8_t>(i + 1U),
                static_cast<uint8_t>(dims[i][0] >> 8), static_cast<uint8_t>(dims[i][0] & 0xFFU),
                static_cast<uint8_t>(dims[i][1] >> 8), static_cast<uint8_t>(dims[i][1] & 0xFFU)
            };
            plat::VmostMsgView m;
            m.addr = 0x0101U;
            m.fblock = plat::kMostHudFblock;
            m.inst = plat::kMostHudInst;
            m.fkt = plat::kMostHudSize;
            m.op = plat::kMostOpResultAck;
            m.data = sz;
            m.len = sizeof(sz);
            hud.onMessage(m);
        }
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseCreating), static_cast<int>(hud.phase()));

        hud.tick(1300U, port);  // registers 52/00
        plat::VmostMsgView cff;
        cff.addr = 0x0101U;
        cff.fblock = plat::kMostNavFblock;
        cff.inst = plat::kMostNavInst;
        cff.fkt = plat::kMostNavMovedFkt;
        cff.op = plat::kMostOpStartResult;
        hud.onMessage(cff);
        hud.tick(1350U, port);
        hud.tick(1400U, port);
        hud.tick(2300U, port);  // adopts without sending 0x200!
        CHECK(hud.fieldsCreated());
        CHECK(hud.navRegistered());
        bool sent_create = false;
        for (size_t i = 0U; i < port.sent.size(); ++i) {
            if (port.sent[i].fkt == plat::kMostHudCreate) {
                sent_create = true;
            }
        }
        CHECK(!sent_create);
        hud.finish(port);
        CHECK(!hud.navRegistered());
    }

    // --- Run 3: bounded stop N1 on silent cluster after 6 CreateInstance ---
    {
        plat::KombiMostConfig cfg;
        cfg.enabled = true;
        cfg.off_file = "/tmp/nonexistent-kombi-off-test-file";
        cfg.marker_file = "/tmp/test-kombi-most-n1-marker";
        cfg.navigation_file = nav_file;
        cfg.ethernet_kombi_ip = "";
        plat::KombiMostHud hud(cfg);
        MockVmostPort port;

        iap2::RouteGuidanceSnapshot snap;
        snap.active = true;
        snap.direction = iap2::kKombiDirRight;
        snap.distance = "100";
        snap.unit = "m";
        hud.updateGuidance(snap);

        hud.tick(1000U, port);
        const uint8_t reg_payload[] = {0x01U, 0x01U, 0x82U, 0x00U};
        plat::VmostMsgView reg_msg;
        reg_msg.fblock = plat::kMostRegistryFblock;
        reg_msg.inst = plat::kMostRegistryInst;
        reg_msg.fkt = plat::kMostRegistryFkt;
        reg_msg.op = plat::kMostOpStatus;
        reg_msg.data = reg_payload;
        reg_msg.len = sizeof(reg_payload);
        hud.onMessage(reg_msg);
        for (uint16_t f = 1U; f <= 6U; ++f) {
            hud.tick(1020U + f * 30U, port);
            const uint8_t err_payload[] = {0x00U, static_cast<uint8_t>(f), 0x07U};
            plat::VmostMsgView m;
            m.addr = 0x0101U;
            m.fblock = plat::kMostHudFblock;
            m.inst = plat::kMostHudInst;
            m.fkt = plat::kMostHudSize;
            m.op = plat::kMostOpErrorAck;
            m.data = err_payload;
            m.len = sizeof(err_payload);
            hud.onMessage(m);
        }
        hud.tick(1300U, port);
        plat::VmostMsgView cff;
        cff.addr = 0x0101U;
        cff.fblock = plat::kMostNavFblock;
        cff.inst = plat::kMostNavInst;
        cff.fkt = plat::kMostNavMovedFkt;
        cff.op = plat::kMostOpStartResult;
        hud.onMessage(cff);
        hud.tick(1350U, port);
        hud.tick(1400U, port);
        hud.tick(2300U, port);  // 6 x 0x200 sent, cluster stays silent

        hud.finish(port);
        CHECK(!hud.navRegistered());
        CHECK(port.deregistered_before_first_pump);
        CHECK(port.pumped_ms <= 2500);
    }

    plat::removeFile(nav_file);
}

int main() {
    return test_support::runAll("test_kombi_most");
}
