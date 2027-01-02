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
    bool can_flush;

    MockVmostPort()
        : flushes(0U), pumped_ms(0), deregistered_before_first_pump(false), can_flush(true) {}

    virtual bool canFlush() const { return can_flush; }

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

bool feedManeuver(iap2::RouteGuidanceTracker& t, uint16_t index, uint8_t type, const char* road,
                  uint32_t step_meters) {
    iap2::ParameterList p;
    p.addU16(1U, index);
    p.addU8(3U, type);
    p.addString(4U, road);
    p.addU32(5U, step_meters);
    iap2::Frame f;
    return iap2::Frame::build(iap2::msg::kRouteGuidanceManeuverUpdate, p, f) && t.feedFrame(f);
}

bool feedUpdate(iap2::RouteGuidanceTracker& t, const iap2::ParameterList& p) {
    iap2::Frame f;
    return iap2::Frame::build(iap2::msg::kRouteGuidanceUpdate, p, f) && t.feedFrame(f);
}

void addList(iap2::ParameterList& p, uint16_t current, uint16_t next) {
    std::vector<uint16_t> list;
    list.push_back(current);
    list.push_back(next);
    p.addU16List(13U, list);
}

/// The distance to the destination (parameters 7..9), as the phone sends it next to 10..12.
void addTotal(iap2::ParameterList& p, uint32_t meters, const char* text) {
    p.addU32(7U, meters);
    p.addString(8U, text);
    p.addU8(9U, 0U);
}

void addNext(iap2::ParameterList& p, uint32_t meters, const char* text, uint8_t units) {
    p.addU32(10U, meters);
    p.addString(11U, text);
    p.addU8(12U, units);
}

iap2::RouteGuidanceSnapshot viewSnapshot(iap2::KombiDirection dir, const char* distance) {
    iap2::RouteGuidanceSnapshot s;
    s.active = true;
    s.route_state = 1U;
    s.maneuver_known = true;
    s.direction = dir;
    s.distance = distance;
    s.unit = "m";
    s.street = "Main St";
    return s;
}

iap2::RouteGuidanceSnapshot gapSnapshot(uint8_t route_state) {
    iap2::RouteGuidanceSnapshot s;
    s.route_state = route_state;
    return s;
}

plat::VmostMsgView hudAnswer(uint16_t fkt) {
    plat::VmostMsgView m;
    m.addr = 0x0101U;
    m.fblock = plat::kMostHudFblock;
    m.inst = plat::kMostHudInst;
    m.fkt = fkt;
    m.op = plat::kMostOpResultAck;
    return m;
}

/// Runs the driver from `now` for `ms`, answering every HUD_Terminal call it sends.
void runHud(plat::KombiMostHud& hud, MockVmostPort& port, uint32_t& now, uint32_t ms) {
    const uint32_t end = now + ms;
    while (now < end) {
        now += 25U;
        const size_t before = port.sent.size();
        hud.tick(now, port);
        for (size_t i = before; i < port.sent.size(); ++i) {
            if (port.sent[i].fblock == plat::kMostHudFblock) {
                hud.onMessage(hudAnswer(port.sent[i].fkt));
            }
        }
    }
}

/// A cluster that already has its six fields, guidance drawn and every call answered.
void showGuidance(plat::KombiMostHud& hud, MockVmostPort& port, uint32_t& now,
                  const iap2::RouteGuidanceSnapshot& snap) {
    hud.updateGuidance(snap);
    hud.tick(now, port);
    const uint8_t reg[] = {0x01U, 0x01U, 0x82U, 0x00U};
    plat::VmostMsgView rm;
    rm.fblock = plat::kMostRegistryFblock;
    rm.inst = plat::kMostRegistryInst;
    rm.fkt = plat::kMostRegistryFkt;
    rm.op = plat::kMostOpStatus;
    rm.data = reg;
    rm.len = sizeof(reg);
    hud.onMessage(rm);
    for (uint8_t f = 1U; f <= 6U; ++f) {
        now += 30U;
        hud.tick(now, port);
        const uint8_t sz[6] = {0x00U, f, 0x00U, 120U, 0x00U, 120U};
        plat::VmostMsgView m = hudAnswer(plat::kMostHudSize);
        m.data = sz;
        m.len = sizeof(sz);
        hud.onMessage(m);
    }
    runHud(hud, port, now, 2000U);
}

size_t countSent(const MockVmostPort& port, size_t from, uint16_t fkt) {
    size_t n = 0U;
    for (size_t i = from; i < port.sent.size(); ++i) {
        if (port.sent[i].fblock == plat::kMostHudFblock && port.sent[i].fkt == fkt) {
            ++n;
        }
    }
    return n;
}

plat::KombiMostConfig plainConfig() {
    plat::KombiMostConfig cfg;
    cfg.enabled = true;
    cfg.off_file = "/tmp/nonexistent-kombi-off-test-file";
    cfg.marker_file = "";
    cfg.navigation_file = "";
    cfg.ethernet_kombi_ip = "";
    return cfg;
}

}  // namespace

TEST_CASE(iap2GuidanceFollowsTheNextManeuverNotTheDestination) {
    // The car log of 2026-12-19: "3,4 km straight ahead" for a whole drive. That was the distance to
    // the destination and the start marker, the first maneuver the phone sends.
    iap2::RouteGuidanceTracker t;
    feedManeuver(t, 0U, 11U, "Start St", 0U);   // start marker
    feedManeuver(t, 1U, 1U, "First St", 350U);  // left
    feedManeuver(t, 2U, 2U, "Second St", 800U);  // right

    iap2::ParameterList start;
    start.addU8(1U, 1U);
    addTotal(start, 3400U, "3,4");
    addNext(start, 0U, "0", 2U);
    addList(start, 0U, 1U);
    start.addU8(15U, 1U);  // guidance visible in the phone's app: not a maneuver index
    REQUIRE(feedUpdate(t, start));
    CHECK_EQ(static_cast<int>(iap2::kKombiDirLeft), static_cast<int>(t.snapshot().direction));
    CHECK_EQ(std::string("350"), t.snapshot().distance);
    CHECK_EQ(std::string("m"), t.snapshot().unit);
    CHECK_EQ(std::string("First St"), t.snapshot().street);

    iap2::ParameterList under_way;
    addNext(under_way, 300U, "300", 2U);
    addList(under_way, 1U, 2U);
    REQUIRE(feedUpdate(t, under_way));
    CHECK_EQ(std::string("300"), t.snapshot().distance);

    // Partial updates: only the distance, then only the list.
    iap2::ParameterList closer;
    closer.addU32(10U, 150U);
    closer.addString(11U, "150");
    REQUIRE(feedUpdate(t, closer));
    CHECK_EQ(std::string("150"), t.snapshot().distance);
    CHECK_EQ(static_cast<int>(iap2::kKombiDirLeft), static_cast<int>(t.snapshot().direction));

    iap2::ParameterList passed;
    passed.addU16(13U, 2U);
    REQUIRE(feedUpdate(t, passed));
    CHECK_EQ(static_cast<int>(iap2::kKombiDirRight), static_cast<int>(t.snapshot().direction));
    CHECK_EQ(std::string("Second St"), t.snapshot().street);

    // The destination coming closer changes nothing on the cluster.
    iap2::ParameterList total;
    addTotal(total, 2900U, "2,9");
    CHECK(!feedUpdate(t, total));
}

TEST_CASE(iap2GuidanceCountsDownTheFirstStepByTheWayToTheDestination) {
    // Car log of 2026-12-22: no distance to the first turn for 30 s, the cluster stayed at "1 km".
    iap2::RouteGuidanceTracker t;
    feedManeuver(t, 0U, 11U, "Start St", 0U);
    feedManeuver(t, 1U, 3U, "First St", 1000U);
    iap2::ParameterList start;
    start.addU8(1U, 1U);
    addTotal(start, 9900U, "9,9");
    addList(start, 0U, 1U);
    REQUIRE(feedUpdate(t, start));
    CHECK_EQ(std::string("1.0"), t.snapshot().distance);

    iap2::ParameterList on;
    addTotal(on, 9700U, "9,7");
    REQUIRE(feedUpdate(t, on));
    CHECK_EQ(std::string("800"), t.snapshot().distance);
    CHECK_EQ(std::string("m"), t.snapshot().unit);

    // The phone's own distance wins as soon as it comes.
    iap2::ParameterList own;
    addTotal(own, 9600U, "9,6");
    addNext(own, 500U, "500", 2U);
    addList(own, 1U, 2U);
    REQUIRE(feedUpdate(t, own));
    CHECK_EQ(std::string("500"), t.snapshot().distance);
}

TEST_CASE(iap2GuidanceShowsNoDistanceRatherThanAWrongOne) {
    iap2::RouteGuidanceTracker t;
    feedManeuver(t, 0U, 11U, "Start St", 0U);
    feedManeuver(t, 1U, 1U, "First St", 800U);
    iap2::ParameterList start;
    start.addU8(1U, 1U);
    addTotal(start, 11000U, "11");  // rounded to 1 km
    addList(start, 0U, 1U);
    REQUIRE(feedUpdate(t, start));
    CHECK_EQ(std::string(""), t.snapshot().distance);
    CHECK_EQ(static_cast<int>(iap2::kKombiDirLeft), static_cast<int>(t.snapshot().direction));

    // The next route: neither the old total nor the old start may count.
    iap2::ParameterList none;
    none.addU8(1U, 0U);
    REQUIRE(feedUpdate(t, none));
    iap2::ParameterList again;
    again.addU8(1U, 1U);
    REQUIRE(feedUpdate(t, again));
    CHECK_EQ(std::string("800"), t.snapshot().distance);
    iap2::ParameterList first;
    addTotal(first, 5000U, "5");
    CHECK(!feedUpdate(t, first));
    // A detour makes the route longer: count from there.
    iap2::ParameterList longer;
    addTotal(longer, 5400U, "5,4");
    CHECK(!feedUpdate(t, longer));
    iap2::ParameterList on;
    addTotal(on, 5200U, "5,2");
    REQUIRE(feedUpdate(t, on));
    CHECK_EQ(std::string("600"), t.snapshot().distance);
    // Farther than the step is long: unknown, not 0 m.
    iap2::ParameterList past;
    addTotal(past, 4500U, "4,5");
    REQUIRE(feedUpdate(t, past));
    CHECK_EQ(std::string(""), t.snapshot().distance);
}

TEST_CASE(iap2GuidanceWatchdogHidesOldGuidanceWhenThePhoneIsSilent) {
    typedef iap2::GuidanceWatchdog Dog;
    Dog d;
    CHECK_EQ(static_cast<int>(Dog::kNothing), static_cast<int>(d.step(99000, true)));  // no message yet
    CHECK(!d.onMessage(100000, true));
    CHECK_EQ(static_cast<int>(Dog::kNothing), static_cast<int>(d.step(114900, true)));
    CHECK_EQ(static_cast<int>(Dog::kAskAgain), static_cast<int>(d.step(115000, true)));
    CHECK_EQ(static_cast<int>(Dog::kNothing), static_cast<int>(d.step(115100, true)));
    CHECK_EQ(static_cast<int>(Dog::kAskAgain), static_cast<int>(d.step(130000, true)));
    CHECK_EQ(static_cast<int>(Dog::kHide), static_cast<int>(d.step(145000, true)));
    CHECK(d.hidden());
    CHECK_EQ(static_cast<int>(Dog::kNothing), static_cast<int>(d.step(200000, true)));
    CHECK_EQ(static_cast<int>(Dog::kAskAgain), static_cast<int>(d.step(265000, true)));

    // Another message shows only that the link lives; guidance brings the picture back, once.
    CHECK(!d.onMessage(266000, false));
    CHECK(d.hidden());
    CHECK(d.onMessage(267000, true));
    CHECK(!d.hidden());
    CHECK(!d.onMessage(268000, true));

    // Other messages keep a quiet route on the cluster; without a route nothing is asked.
    CHECK(!d.onMessage(290000, false));
    CHECK_EQ(static_cast<int>(Dog::kNothing), static_cast<int>(d.step(304000, true)));
    CHECK_EQ(static_cast<int>(Dog::kNothing), static_cast<int>(d.step(900000, false)));
}

TEST_CASE(iap2GuidanceKeepsManeuversThroughAGapAndOnLongRoutes) {
    iap2::RouteGuidanceTracker t;
    for (uint16_t i = 0U; i < 60U; ++i) {
        feedManeuver(t, i, i == 1U ? 1U : 2U, "Any St", 100U);
    }
    iap2::ParameterList p;
    p.addU8(1U, 1U);
    addList(p, 1U, 2U);
    p.addU32(10U, 1250U);  // no text from the phone: metres are formatted
    REQUIRE(feedUpdate(t, p));
    CHECK_EQ(static_cast<int>(iap2::kKombiDirLeft), static_cast<int>(t.snapshot().direction));
    CHECK_EQ(std::string("1.3"), t.snapshot().distance);
    CHECK_EQ(std::string("km"), t.snapshot().unit);

    // "No route" for a moment: the phone does not send the maneuvers again.
    iap2::ParameterList none;
    none.addU8(1U, 0U);
    REQUIRE(feedUpdate(t, none));
    CHECK(!t.active());
    iap2::ParameterList again;
    again.addU8(1U, 1U);
    REQUIRE(feedUpdate(t, again));
    CHECK_EQ(static_cast<int>(iap2::kKombiDirLeft), static_cast<int>(t.snapshot().direction));

    // Rerouting is still guiding.
    iap2::ParameterList reroute;
    reroute.addU8(1U, 5U);
    REQUIRE(feedUpdate(t, reroute));
    CHECK(t.active());

    // A maneuver named before its data: unknown, not another maneuver's arrow.
    iap2::ParameterList ahead;
    ahead.addU16(13U, 70U);
    REQUIRE(feedUpdate(t, ahead));
    CHECK(!t.snapshot().maneuver_known);
    CHECK_EQ(static_cast<int>(iap2::kKombiDirNone), static_cast<int>(t.snapshot().direction));

    // The log line has ids and metres, never a name.
    iap2::ParameterList d;
    d.addString(4U, "Home");
    d.addU32(10U, 120U);
    addList(d, 3U, 4U);
    iap2::Frame f;
    REQUIRE(iap2::Frame::build(iap2::msg::kRouteGuidanceUpdate, d, f));
    CHECK_EQ(std::string("0x5201 params=4,10,13 next=120m list=3,4"),
             iap2::RouteGuidanceTracker::describeFrame(f));
}

TEST_CASE(kombiMostRefreshesTextWithoutShowingFieldsAgain) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    showGuidance(hud, port, now, viewSnapshot(iap2::kKombiDirLeft, "300"));
    REQUIRE(hud.isShowing());
    CHECK(countSent(port, 0U, plat::kMostHudShow) > 0U);

    // The driver picked another page; the distance goes on: text only, no SetVisibility, no swap.
    size_t from = port.sent.size();
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "250"));
    runHud(hud, port, now, 1000U);
    CHECK_EQ(static_cast<size_t>(1U), countSent(port, from, plat::kMostHudText));
    CHECK_EQ(static_cast<size_t>(1U), port.sent.size() - from);

    // Nothing new from the phone: nothing is sent at all.
    from = port.sent.size();
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "250"));
    runHud(hud, port, now, 70000U);
    CHECK_EQ(from, port.sent.size());

    // A field that becomes empty is hidden, and shown again when it has text.
    from = port.sent.size();
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, ""));
    runHud(hud, port, now, 1000U);
    CHECK_EQ(static_cast<size_t>(1U), countSent(port, from, plat::kMostHudShow));
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "90"));
    runHud(hud, port, now, 1000U);
    CHECK_EQ(static_cast<size_t>(2U), countSent(port, from, plat::kMostHudShow));
}

/// The tip of the last arrow head (the only white triangle).
plat::MostHudPoint arrowTip(const std::vector<plat::MostHudShape>& shapes) {
    for (size_t i = shapes.size(); i > 0U; --i) {
        if (shapes[i - 1U].points.size() == 3U) {
            return shapes[i - 1U].points[0];
        }
    }
    return plat::MostHudPoint(-1, -1);
}

plat::MostHudPoint roundaboutTip(uint8_t type, bool left_traffic, bool has_angle, int16_t angle) {
    return arrowTip(plat::buildKombiArrowShapes(
        iap2::mapIap2ManeuverType(type, left_traffic), 176U, 126U,
        iap2::makeKombiRoundabout(type, left_traffic, has_angle, angle)));
}

/// Every polygon inside the field, convex, and of a size the cluster takes.
bool shapesDrawable(const std::vector<plat::MostHudShape>& shapes, int w, int h) {
    for (size_t i = 0U; i < shapes.size(); ++i) {
        const std::vector<plat::MostHudPoint>& p = shapes[i].points;
        if (p.size() < 3U || p.size() > 32U) {
            return false;
        }
        int sign = 0;
        for (size_t j = 0U; j < p.size(); ++j) {
            const plat::MostHudPoint& a = p[j];
            const plat::MostHudPoint& b = p[(j + 1U) % p.size()];
            const plat::MostHudPoint& c = p[(j + 2U) % p.size()];
            if (a.x < 0 || a.y < 0 || a.x >= w || a.y >= h) {
                return false;
            }
            const int cross = (b.x - a.x) * (c.y - b.y) - (b.y - a.y) * (c.x - b.x);
            if (cross != 0) {
                const int s = cross > 0 ? 1 : -1;
                if (sign != 0 && s != sign) {
                    return false;
                }
                sign = s;
            }
        }
    }
    return !shapes.empty() && shapes.size() <= 32U;
}

TEST_CASE(roundaboutExitFollowsTheAngleTheNumberAndTheTrafficSide) {
    // The car log of 2026-12-21: type 30 with parameters 0,1,2,3,4,8,9,11.
    iap2::ParameterList p;
    p.addU16(1U, 2U);
    p.addU8(3U, 30U);
    p.addString(4U, "Second St");
    p.addU8(8U, 0U);
    p.addU8(9U, 1U);
    p.addU16(11U, static_cast<uint16_t>(-75));
    iap2::Frame f;
    REQUIRE(iap2::Frame::build(iap2::msg::kRouteGuidanceManeuverUpdate, p, f));
    CHECK_EQ(std::string("0x5202 params=1,3,4,8,9,11 index=2 type=30 side=0 junction=1 exit_angle=-75"),
             iap2::RouteGuidanceTracker::describeFrame(f));
    iap2::RouteGuidanceTracker t;
    t.feedFrame(f);
    iap2::ParameterList u;
    u.addU8(1U, 1U);
    addNext(u, 100U, "100", 2U);
    addList(u, 2U, 3U);
    REQUIRE(feedUpdate(t, u));
    CHECK_EQ(static_cast<int>(iap2::kKombiDirRoundabout), static_cast<int>(t.snapshot().direction));
    CHECK_EQ(3, static_cast<int>(t.snapshot().roundabout.exit_number));
    CHECK(t.snapshot().roundabout.has_exit_angle);
    CHECK_EQ(-75, static_cast<int>(t.snapshot().roundabout.exit_angle));
    CHECK(!t.snapshot().roundabout.left_traffic);

    // The same maneuver again with another angle is a change.
    iap2::ParameterList again;
    again.addU16(1U, 2U);
    again.addU8(3U, 30U);
    again.addString(4U, "Second St");
    again.addU16(11U, static_cast<uint16_t>(-100));
    REQUIRE(iap2::Frame::build(iap2::msg::kRouteGuidanceManeuverUpdate, again, f));
    CHECK(t.feedFrame(f));

    // The middle of the picture is x 77 (12 % of its width is kept free at the right).
    CHECK(roundaboutTip(28U, false, true, 90).x > 120);
    CHECK(roundaboutTip(30U, false, true, -90).x < 30);
    CHECK_EQ(77, static_cast<int>(roundaboutTip(30U, false, true, 0).x));
    // Without an angle (or with 1000, "none"): right, straight on, left; the other way round on the left.
    CHECK(roundaboutTip(28U, false, false, 0).x > 120);
    CHECK_EQ(77, static_cast<int>(roundaboutTip(29U, false, true, 1000).x));
    CHECK(roundaboutTip(30U, false, false, 0).x < 30);
    CHECK(roundaboutTip(28U, true, false, 0).x < 30);
    CHECK(roundaboutTip(30U, true, false, 0).x > 120);
    // The way back is beside the entry, on the side of the oncoming traffic, whatever the sign.
    CHECK(roundaboutTip(19U, false, false, 0).x < 60);
    CHECK(roundaboutTip(31U, false, true, 180).x < 60);
    CHECK(roundaboutTip(31U, true, true, 180).x > 95);

    // A turn has no roundabout data, so the driving side alone never redraws it.
    CHECK(iap2::makeKombiRoundabout(2U, true, true, 90) == iap2::KombiRoundabout());
    CHECK_EQ(static_cast<int>(iap2::kKombiDirUTurnRight),
             static_cast<int>(iap2::mapIap2ManeuverType(4U, true)));
    CHECK_EQ(static_cast<int>(iap2::kKombiDirExitLeft),
             static_cast<int>(iap2::mapIap2ManeuverType(8U, true)));
}

TEST_CASE(everyManeuverPictureIsDrawable) {
    static const uint16_t kSizes[3][2] = {{176U, 126U}, {120U, 120U}, {64U, 48U}};
    for (unsigned type = 0U; type <= 53U; ++type) {
        for (unsigned side = 0U; side < 2U; ++side) {
            for (int angle = -195; angle <= 180; angle += 15) {  // -195: none
                const std::vector<plat::MostHudShape> shapes = plat::buildKombiArrowShapes(
                    iap2::mapIap2ManeuverType(static_cast<uint8_t>(type), side == 1U), 176U, 126U,
                    iap2::makeKombiRoundabout(static_cast<uint8_t>(type), side == 1U, angle >= -180,
                                              static_cast<int16_t>(angle)));
                CHECK(shapesDrawable(shapes, 176, 126));
            }
            for (size_t i = 1U; i < 3U; ++i) {
                const std::vector<plat::MostHudShape> shapes = plat::buildKombiArrowShapes(
                    iap2::mapIap2ManeuverType(static_cast<uint8_t>(type), side == 1U), kSizes[i][0],
                    kSizes[i][1],
                    iap2::makeKombiRoundabout(static_cast<uint8_t>(type), side == 1U, false, 0));
                CHECK(!shapes.empty());
            }
        }
    }
}

TEST_CASE(kombiMostRedrawsARoundaboutOnlyWhenItsPictureChanges) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    iap2::RouteGuidanceSnapshot s = viewSnapshot(iap2::kKombiDirRoundabout, "300");
    s.roundabout = iap2::makeKombiRoundabout(30U, false, true, -90);
    showGuidance(hud, port, now, s);
    REQUIRE(hud.isShowing());

    size_t from = port.sent.size();
    s.distance = "250";
    hud.updateGuidance(s);
    runHud(hud, port, now, 2000U);
    CHECK_EQ(static_cast<size_t>(0U), countSent(port, from, plat::kMostHudPolygon));

    // The next roundabout has the same direction value: another angle, then another number.
    s.roundabout = iap2::makeKombiRoundabout(30U, false, true, -45);
    hud.updateGuidance(s);
    runHud(hud, port, now, 2000U);
    CHECK_EQ(static_cast<size_t>(1U), countSent(port, from, plat::kMostHudSwap));
    s.roundabout = iap2::makeKombiRoundabout(29U, false, true, -45);
    hud.updateGuidance(s);
    runHud(hud, port, now, 2000U);
    CHECK_EQ(static_cast<size_t>(2U), countSent(port, from, plat::kMostHudSwap));
}

TEST_CASE(kombiMostKeepsTheFrameThroughGuidanceGaps) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    const iap2::RouteGuidanceSnapshot left = viewSnapshot(iap2::kKombiDirLeft, "300");
    showGuidance(hud, port, now, left);

    // Route states 1, 0, 3, 0, 3, 1 within one route: the frame is never hidden and shown again.
    size_t from = port.sent.size();
    hud.updateGuidance(gapSnapshot(0U));
    runHud(hud, port, now, 5000U);
    hud.updateGuidance(gapSnapshot(3U));
    runHud(hud, port, now, 20000U);
    hud.updateGuidance(gapSnapshot(0U));
    runHud(hud, port, now, 5000U);
    hud.updateGuidance(left);
    runHud(hud, port, now, 1000U);
    CHECK_EQ(from, port.sent.size());

    // The next maneuver is named before its data: keep the last picture.
    iap2::RouteGuidanceSnapshot unknown = viewSnapshot(iap2::kKombiDirNone, "700");
    unknown.maneuver_known = false;
    hud.updateGuidance(unknown);
    runHud(hud, port, now, 12000U);
    CHECK_EQ(from, port.sent.size());
    CHECK(hud.isShowing());

    // The route is over: hidden after the gap time, once.
    hud.updateGuidance(gapSnapshot(0U));
    runHud(hud, port, now, 9000U);
    CHECK(!hud.isShowing());
    CHECK(port.sent.size() > from);
    from = port.sent.size();
    runHud(hud, port, now, 9000U);
    CHECK_EQ(from, port.sent.size());

    // A session that ends does not wait.
    hud.updateGuidance(left);
    runHud(hud, port, now, 2000U);
    REQUIRE(hud.isShowing());
    hud.onSessionEnded();
    runHud(hud, port, now, 100U);
    CHECK(!hud.isShowing());
}

TEST_CASE(kombiMostOneLostAnswerDoesNotStopTheUpdates) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    showGuidance(hud, port, now, viewSnapshot(iap2::kKombiDirLeft, "300"));

    // The cluster never answers one text call; the calls after it are answered.
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "250"));
    now += 25U;
    hud.tick(now, port);
    size_t from = port.sent.size();
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirRight, "900"));
    runHud(hud, port, now, 2000U);
    CHECK_EQ(static_cast<size_t>(1U), countSent(port, from, plat::kMostHudSwap));
    CHECK_EQ(static_cast<size_t>(1U), countSent(port, from, plat::kMostHudText));
}

/// Runs for `ms` against a cluster of a car with BMW navigation that has fields only from `ready`.
unsigned runRefusingCluster(plat::KombiMostHud& hud, MockVmostPort& port, uint32_t& now,
                            uint32_t ms, bool ready) {
    unsigned asked = 0U;
    const uint32_t end = now + ms;
    while (now < end) {
        now += 25U;
        const size_t before = port.sent.size();
        hud.tick(now, port);
        for (size_t i = before; i < port.sent.size(); ++i) {
            const SentVmostMsg sent = port.sent[i];
            if (sent.fblock == plat::kMostRegistryFblock) {
                const uint8_t reg[] = {0x01U, 0x01U, 0x82U, 0x00U, 0x01U, 0x00U, 0x52U, 0x00U};
                plat::VmostMsgView rm;
                rm.fblock = plat::kMostRegistryFblock;
                rm.inst = plat::kMostRegistryInst;
                rm.fkt = plat::kMostRegistryFkt;
                rm.op = plat::kMostOpStatus;
                rm.data = reg;
                rm.len = sizeof(reg);
                hud.onMessage(rm);
            } else if (sent.fblock == plat::kMostHudFblock && sent.fkt == plat::kMostHudSize) {
                ++asked;
                plat::VmostMsgView m = hudAnswer(plat::kMostHudSize);
                const uint8_t sz[6] = {sent.data[0], sent.data[1], 0x00U, 120U, 0x00U, 120U};
                const uint8_t no[3] = {0x20U, 0x00U, 0x01U};
                m.op = ready ? plat::kMostOpResultAck : plat::kMostOpErrorAck;
                m.data = ready ? sz : no;
                m.len = ready ? sizeof(sz) : sizeof(no);
                hud.onMessage(m);
            } else if (sent.fblock == plat::kMostHudFblock) {
                hud.onMessage(hudAnswer(sent.fkt));
            }
        }
    }
    return asked;
}

// #91: an F30 whose cluster refused the size of every field once; the arrows then stayed away.
TEST_CASE(kombiMostAsksAgainAfterRefusedSizes) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    CHECK_EQ(6U, runRefusingCluster(hud, port, now, 5000U, false));
    CHECK_EQ(6U, runRefusingCluster(hud, port, now, 30000U, false));
    CHECK_EQ(0U, countSent(port, 0U, plat::kMostHudShow));
    CHECK(runRefusingCluster(hud, port, now, 32000U, true) >= 6U);
    CHECK(countSent(port, 0U, plat::kMostHudShow) > 0U);
}

/// A cluster that refuses the three-byte size call with `code`. By the handle alone it answers up to `known` fields.
void runBareSizeCluster(plat::KombiMostHud& hud, MockVmostPort& port, uint32_t ms, uint8_t code,
                        uint8_t known, unsigned& full, unsigned& bare, bool& together) {
    uint32_t now = 1000U;
    while (now < 1000U + ms) {
        now += 25U;
        const size_t before = port.sent.size();
        hud.tick(now, port);
        unsigned bare_now = 0U;
        for (size_t i = before; i < port.sent.size(); ++i) {
            const SentVmostMsg sent = port.sent[i];
            if (sent.fblock == plat::kMostRegistryFblock) {
                const uint8_t reg[] = {0x01U, 0x01U, 0x82U, 0x00U, 0x01U, 0x00U, 0x52U, 0x00U};
                plat::VmostMsgView rm;
                rm.fblock = plat::kMostRegistryFblock;
                rm.inst = plat::kMostRegistryInst;
                rm.fkt = plat::kMostRegistryFkt;
                rm.op = plat::kMostOpStatus;
                rm.data = reg;
                rm.len = sizeof(reg);
                hud.onMessage(rm);
            } else if (sent.fblock == plat::kMostHudFblock && sent.fkt == plat::kMostHudSize) {
                const bool by_handle = sent.data.size() == 2U;
                ++(by_handle ? bare : full);
                bare_now += by_handle ? 1U : 0U;
                const bool ok = by_handle && sent.data[1] <= known;
                plat::VmostMsgView m = hudAnswer(plat::kMostHudSize);
                const uint8_t sz[6] = {sent.data[0], sent.data[1], 0x00U, 176U, 0x00U, 126U};
                m.op = ok ? plat::kMostOpResultAck : plat::kMostOpError;
                m.data = ok ? sz : &code;
                m.len = ok ? sizeof(sz) : 1U;
                hud.onMessage(m);
            } else if (sent.fblock == plat::kMostHudFblock) {
                hud.onMessage(hudAnswer(sent.fkt));
            }
        }
        together = together || bare_now > 1U;
    }
}

// #91: a 2018 F31 with factory navigation refused all six size calls with op 0xF, data 05.
TEST_CASE(kombiMostAsksForSizesByHandleAlone) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    unsigned full = 0U, bare = 0U;
    bool together = false;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    runBareSizeCluster(hud, port, 5000U, 0x05U, 6U, full, bare, together);
    CHECK_EQ(6U, full);
    CHECK_EQ(6U, bare);
    CHECK(!together);
    CHECK(hud.isShowing());
    CHECK(countSent(port, 0U, plat::kMostHudShow) > 0U);
    CHECK_EQ(static_cast<size_t>(0U), countSent(port, 0U, plat::kMostHudCreate));
}

TEST_CASE(kombiMostStopsAtTheFirstRefusedHandle) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    unsigned full = 0U, bare = 0U;
    bool together = false;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    runBareSizeCluster(hud, port, 5000U, 0x05U, 2U, full, bare, together);
    CHECK_EQ(6U, full);
    CHECK_EQ(3U, bare);
    CHECK_EQ(static_cast<size_t>(0U), countSent(port, 0U, plat::kMostHudShow));
}

TEST_CASE(kombiMostKeepsToTheUsualCallAfterAnotherRefusal) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    unsigned full = 0U, bare = 0U;
    bool together = false;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    runBareSizeCluster(hud, port, 5000U, 0x20U, 6U, full, bare, together);
    CHECK_EQ(6U, full);
    CHECK_EQ(0U, bare);
    CHECK_EQ(static_cast<size_t>(0U), countSent(port, 0U, plat::kMostHudShow));
}

/// A MINI's cluster: refuses each size call sent by itself with `code` and answers those sent in packets when
/// `packets`. Counts the size calls of both kinds.
void runPacketCluster(plat::KombiMostHud& hud, MockVmostPort& port, uint32_t& now, uint32_t ms, uint8_t code,
                      bool packets, unsigned& single, unsigned& packed) {
    const uint32_t end = now + ms;
    while (now < end) {
        now += 25U;
        const size_t before = port.sent.size();
        hud.tick(now, port);
        for (size_t i = before; i < port.sent.size(); ++i) {
            const SentVmostMsg sent = port.sent[i];
            if (sent.fblock == plat::kMostRegistryFblock) {
                const uint8_t reg[] = {0x01U, 0x01U, 0x82U, 0x00U, 0x01U, 0x00U, 0x52U, 0x00U};
                plat::VmostMsgView rm;
                rm.fblock = plat::kMostRegistryFblock;
                rm.inst = plat::kMostRegistryInst;
                rm.fkt = plat::kMostRegistryFkt;
                rm.op = plat::kMostOpStatus;
                rm.data = reg;
                rm.len = sizeof(reg);
                hud.onMessage(rm);
            } else if (sent.fblock == plat::kMostHudFblock && sent.fkt == plat::kMostHudSize) {
                const bool in_packet = sent.channel == 2U;
                ++(in_packet ? packed : single);
                const bool ok = in_packet && packets;
                plat::VmostMsgView m = hudAnswer(plat::kMostHudSize);
                const uint8_t sz[6] = {sent.data[0], sent.data[1], 0x00U, 120U, 0x00U, 72U};
                const uint8_t no[3] = {sent.data[0], sent.data[1], code};
                m.op = ok ? plat::kMostOpResultAck : plat::kMostOpErrorAck;
                m.data = ok ? sz : no;
                m.len = ok ? sizeof(sz) : sizeof(no);
                hud.onMessage(m);
            } else if (sent.fblock == plat::kMostHudFblock) {
                hud.onMessage(hudAnswer(sent.fkt));
            }
        }
    }
}

// A MINI Cooper SE refused all six size calls with 0x41 and answered them in packets (Android Auto project, #431).
TEST_CASE(kombiMostAsksAMiniClusterInPackets) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    unsigned single = 0U, packed = 0U;
    uint32_t now = 1000U;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    runPacketCluster(hud, port, now, 5000U, 0x41U, true, single, packed);
    CHECK_EQ(6U, single);
    CHECK_EQ(6U, packed);
    CHECK(hud.isShowing());
    size_t in_packets = 0U;
    for (size_t i = 0U; i < port.sent.size(); ++i) {
        if (port.sent[i].fblock != plat::kMostHudFblock) {
            CHECK_EQ(0U, port.sent[i].channel);  // no packet connection of our own: it is the navigation's
            continue;
        }
        if (port.sent[i].channel == 2U) {
            ++in_packets;
        } else {
            CHECK_EQ(static_cast<uint16_t>(plat::kMostHudSize), port.sent[i].fkt);
        }
    }
    CHECK(in_packets > 6U);
    CHECK_EQ(in_packets, static_cast<size_t>(port.flushes));
    CHECK_EQ(static_cast<size_t>(0U), countSent(port, 0U, plat::kMostHudCreate));
    CHECK(port.fblocks.empty());

    // The frame is hidden in packets too when the service stops.
    const size_t from = port.sent.size();
    hud.finish(port);
    REQUIRE(port.sent.size() > from);
    for (size_t i = from; i < port.sent.size(); ++i) {
        CHECK_EQ(2U, port.sent[i].channel);
    }
}

TEST_CASE(kombiMostStopsWhenPacketsAreRefusedToo) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    unsigned single = 0U, packed = 0U;
    uint32_t now = 1000U;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    runPacketCluster(hud, port, now, 5000U, 0x41U, false, single, packed);
    CHECK_EQ(6U, single);
    CHECK_EQ(6U, packed);
    CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseStopped), static_cast<int>(hud.phase()));
    CHECK_EQ(static_cast<size_t>(0U), countSent(port, 0U, plat::kMostHudShow));

    // The next try starts with single calls again.
    single = packed = 0U;
    runPacketCluster(hud, port, now, 32000U, 0x41U, true, single, packed);
    CHECK_EQ(6U, single);
    CHECK_EQ(6U, packed);
    CHECK(hud.isShowing());
}

TEST_CASE(kombiMostSendsNoPacketsWithoutNeed) {
    for (int i = 0; i < 3; ++i) {
        plat::KombiMostConfig cfg = plainConfig();
        const std::string nav = "/tmp/test-kombi-most-packets-nav";
        if (i == 2) {  // coded without BMW navigation: nobody has opened a packet connection
            const uint8_t none[2] = {'0', '\n'};
            REQUIRE(plat::writeFileAtomic(nav, none, sizeof(none)));
            cfg.navigation_file = nav;
        }
        plat::KombiMostHud hud(cfg);
        MockVmostPort port;
        port.can_flush = i != 1;  // a library without the packetizer
        unsigned single = 0U, packed = 0U;
        uint32_t now = 1000U;
        hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
        runPacketCluster(hud, port, now, 5000U, i == 0 ? 0x20U : 0x41U, true, single, packed);
        CHECK_EQ(6U, single);
        CHECK_EQ(0U, packed);
        CHECK(!hud.isShowing());
        plat::removeFile(nav);
    }
}

plat::VmostMsgView showAnswer(const uint8_t (&d)[3]) {
    plat::VmostMsgView m = hudAnswer(plat::kMostHudShow);
    m.data = d;
    m.len = sizeof(d);
    return m;
}

/// Like runHud, but a SetVisibility answer repeats the call's parameters, as the cluster's do.
void runEchoHud(plat::KombiMostHud& hud, MockVmostPort& port, uint32_t& now, uint32_t ms) {
    const uint32_t end = now + ms;
    while (now < end) {
        now += 25U;
        const size_t before = port.sent.size();
        hud.tick(now, port);
        for (size_t i = before; i < port.sent.size(); ++i) {
            plat::VmostMsgView m = hudAnswer(port.sent[i].fkt);
            const std::vector<uint8_t> d = port.sent[i].data;
            if (port.sent[i].fkt == plat::kMostHudShow) {
                m.data = &d[0];
                m.len = static_cast<uint16_t>(d.size());
            }
            hud.onMessage(m);
        }
    }
}

const uint8_t kFrameHidden[3] = {0x00U, 0x01U, 0x00U};

// An F45's head-up display lost the arrows when the car switched to night mode: another program had hidden the frame
// (Android Auto project, #79).
TEST_CASE(kombiMostDrawsAgainAfterAnotherProgramHidTheFrame) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    showGuidance(hud, port, now, viewSnapshot(iap2::kKombiDirLeft, "300"));
    REQUIRE(hud.isShowing());

    size_t from = port.sent.size();
    hud.onMessage(showAnswer(kFrameHidden));
    runEchoHud(hud, port, now, 900U);
    CHECK_EQ(from, port.sent.size());  // the other program first finishes what it does
    runEchoHud(hud, port, now, 2000U);
    CHECK(countSent(port, from, plat::kMostHudPolygon) > 0U);
    CHECK_EQ(static_cast<size_t>(3U), countSent(port, from, plat::kMostHudText));
    bool frame_shown = false;
    for (size_t i = from; i < port.sent.size(); ++i) {
        const SentVmostMsg& c = port.sent[i];
        frame_shown = frame_shown || (c.fkt == plat::kMostHudShow && c.data.size() == 3U && c.data[1] == 1U &&
                                      c.data[2] == 1U);
    }
    CHECK(frame_shown);

    // Once is enough.
    from = port.sent.size();
    runEchoHud(hud, port, now, 30000U);
    CHECK_EQ(from, port.sent.size());
}

TEST_CASE(kombiMostGivesWayToAProgramThatKeepsHidingTheFrame) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    showGuidance(hud, port, now, viewSnapshot(iap2::kKombiDirLeft, "300"));
    size_t redraws = 0U;
    for (unsigned s = 0U; s < 120U; ++s) {
        const size_t from = port.sent.size();
        runEchoHud(hud, port, now, 1000U);
        if (countSent(port, from, plat::kMostHudSwap) > 0U) {
            ++redraws;
            hud.onMessage(showAnswer(kFrameHidden));  // hidden again at once
        } else if (s == 0U) {
            hud.onMessage(showAnswer(kFrameHidden));
        }
    }
    CHECK(redraws >= 3U);
    CHECK(redraws <= 9U);
}

TEST_CASE(kombiMostKnowsItsOwnHiding) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    showGuidance(hud, port, now, viewSnapshot(iap2::kKombiDirLeft, "300"));

    // A text field hidden by us because it became empty: nothing is drawn again.
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, ""));
    size_t from = port.sent.size();
    runEchoHud(hud, port, now, 10000U);
    CHECK_EQ(static_cast<size_t>(1U), countSent(port, from, plat::kMostHudShow));
    CHECK_EQ(static_cast<size_t>(0U), countSent(port, from, plat::kMostHudSwap));

    // The end of the route, and an answer about the hidden frame after it.
    hud.updateGuidance(gapSnapshot(0U));
    runEchoHud(hud, port, now, 15000U);
    CHECK(!hud.isShowing());
    from = port.sent.size();
    hud.onMessage(showAnswer(kFrameHidden));
    runEchoHud(hud, port, now, 10000U);
    CHECK_EQ(from, port.sent.size());
}

TEST_CASE(kombiMostAsksAgainWhenTheClusterOffersItsDisplay) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    runRefusingCluster(hud, port, now, 5000U, false);
    const uint8_t on[1] = {0x01U};
    plat::VmostMsgView m;
    m.addr = 0x0101U;
    m.fblock = plat::kMostNavFblock;
    m.inst = plat::kMostNavInst;
    m.fkt = plat::kMostNavMovedFkt;
    m.op = plat::kMostOpStartResult;
    m.data = on;
    m.len = sizeof(on);
    hud.onMessage(m);
    CHECK_EQ(6U, runRefusingCluster(hud, port, now, 4000U, true));
    CHECK(countSent(port, 0U, plat::kMostHudShow) > 0U);
}

TEST_CASE(kombiMostStopsAskingAClusterThatAlwaysRefuses) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirLeft, "300"));
    runRefusingCluster(hud, port, now, 1500000U, false);
    CHECK_EQ(0U, runRefusingCluster(hud, port, now, 120000U, false));
}

TEST_CASE(kombiMostTriesAgainAfterMissingAnswers) {
    plat::KombiMostHud hud(plainConfig());
    MockVmostPort port;
    uint32_t now = 1000U;
    showGuidance(hud, port, now, viewSnapshot(iap2::kKombiDirLeft, "300"));
    REQUIRE(hud.isShowing());

    // The cluster goes silent: the driver pauses.
    hud.updateGuidance(viewSnapshot(iap2::kKombiDirRight, "900"));
    for (unsigned i = 0U; i < 1200U && hud.phase() != plat::KombiMostHud::kPhaseStopped; ++i) {
        now += 25U;
        hud.tick(now, port);
    }
    REQUIRE(hud.phase() == plat::KombiMostHud::kPhaseStopped);
    const size_t from = port.sent.size();
    runHud(hud, port, now, 25000U);
    CHECK_EQ(from, port.sent.size());

    // Same CarPlay session, cluster back: guidance is drawn again.
    for (unsigned i = 0U; i < 400U && hud.phase() == plat::KombiMostHud::kPhaseStopped; ++i) {
        now += 25U;
        hud.tick(now, port);
    }
    REQUIRE(hud.phase() != plat::KombiMostHud::kPhaseStopped);
    const size_t redraw = port.sent.size();
    showGuidance(hud, port, now, viewSnapshot(iap2::kKombiDirRight, "900"));
    CHECK(hud.isShowing());
    CHECK(countSent(port, redraw, plat::kMostHudShow) > 0U);
}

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

    // Build RouteGuidanceUpdate (0x5201): state=1 (RouteActive), next maneuver 1 in "250" m (unit 2).
    iap2::ParameterList gp;
    gp.addU8(1U, 1U);
    gp.addString(11U, "250");
    gp.addU8(12U, 2U);
    gp.addU16(13U, 1U);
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
    CHECK(!tracker.feedFrame(mf));  // stored; nothing to show before the route is active

    iap2::ParameterList gp;
    gp.addU8(1U, 1U);  // Route guidance active
    gp.addString(11U, "200");
    gp.addU8(12U, 2U);  // meters
    std::vector<uint16_t> mlist;
    mlist.push_back(1U);
    mlist.push_back(2U);
    gp.addU16List(13U, mlist);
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
        cfg.off_file = "/tmp/test-kombi-most-adopt-off";
        plat::removeFile(cfg.off_file);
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

        // The menu setting off: our fields go away. On again: the cluster is looked up again.
        uint32_t now = 2300U;
        REQUIRE(plat::writeFileAtomic(cfg.off_file, NULL, 0U));
        for (unsigned i = 0U; i < 1000U; ++i) {
            now += 25U;
            hud.tick(now, port);
        }
        CHECK(!hud.fieldsCreated());
        CHECK(!hud.navRegistered());
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseAbsent), static_cast<int>(hud.phase()));
        plat::removeFile(cfg.off_file);
        for (unsigned i = 0U; i < 210U; ++i) {
            now += 25U;
            hud.tick(now, port);
        }
        CHECK_EQ(static_cast<int>(plat::KombiMostHud::kPhaseLookup), static_cast<int>(hud.phase()));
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
