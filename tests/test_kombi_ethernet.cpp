// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 tests/test_kombi_nav.cpp and tests/test_kombi_guide.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Apple Maps' arrows on an Ethernet cluster, from the iPhone's route guidance to the bytes a fake cluster receives:
// direction table, frozen frames, the worker, finding the cluster, the setting, stop and fatal signals.

#include "carplay/platform/kombi_nav.hpp"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "carplay/iap2_wire.hpp"
#include "carplay/platform/carplay_daemon.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/kombi_most.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "kombi_fake_kombi.hpp"
#include "kombi_golden_frames.hpp"
#include "test_support.hpp"

namespace iap2 = carplay::iap2;
namespace plat = carplay::platform;
namespace kombi = carplay::platform::kombi;

using kombi::Bytes;
using kombi::Request;
using kombitest::FakeKombi;
using kombitest::Seen;
using plat::monotonicMillis;

namespace {

const size_t kWhole = 97;  // requests of a route start
const size_t kCancel = 6;

// ---- What the phone says ----

iap2::RouteGuidanceSnapshot turn(iap2::KombiDirection direction, const std::string& street, const char* distance,
                                 const char* unit) {
    iap2::RouteGuidanceSnapshot s;
    s.active = true;
    s.route_state = 1U;
    s.maneuver_known = true;
    s.direction = direction;
    s.street = street;
    s.distance = distance;
    s.unit = unit;
    return s;
}

iap2::RouteGuidanceSnapshot roundabout(int exit, bool left_traffic, const std::string& street) {
    iap2::RouteGuidanceSnapshot s = turn(iap2::kKombiDirRoundabout, street, "0.2", "mi");
    s.roundabout.exit_number = static_cast<uint8_t>(exit);
    s.roundabout.left_traffic = left_traffic;
    return s;
}

// ---- Frames ----

std::string text(const Request& r) {
    char method[8];
    snprintf(method, sizeof(method), "%04X:", r.method);
    return method + test_support::bytesToHex(r.body);
}

std::string text(const Seen& s) {
    Request r;
    r.method = s.method;
    r.body = s.body;
    return text(r);
}

std::string golden(uint16_t frame) {
    char method[8];
    snprintf(method, sizeof(method), "%04X:", kombi_golden::kFrames[frame].method);
    return std::string(method) + kombi_golden::kFrames[frame].body;
}

template <typename T>
void checkGolden(const char* what, const uint16_t* frames, size_t count, const std::vector<T>& got, size_t from) {
    if (got.size() < from + count) {
        CHECK_EQ(from + count, got.size());
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        if (golden(frames[i]) != text(got[from + i])) {
            fprintf(stderr, "  %s, request %u\n", what, static_cast<unsigned>(i + 1));
            CHECK_EQ(golden(frames[i]), text(got[from + i]));
            return;
        }
    }
}

// The way the car points in a position message, and the way left to the destination in metres; -1: not one.
int headingIn(const Bytes& b) { return b.size() < 32U || b[8] != 0x11U ? -1 : b[30] * 256 + b[31]; }
double metresLeftIn(const Bytes& b) {
    uint64_t bits = 0U;
    for (size_t i = 22U; i < 30U && i < b.size(); ++i) {
        bits = bits << 8 | b[i];
    }
    double metres = 0.0;
    memcpy(&metres, &bits, sizeof(metres));
    return metres;
}

// Records what the guide sends.
class Recorder : public kombi::GuideOutput {
public:
    Recorder() : sent(), cancels(0) {}
    virtual kombi::SendOutcome send(const std::vector<Request>& requests, std::string*, size_t* failedAt) {
        sent.insert(sent.end(), requests.begin(), requests.end());
        *failedAt = 0;
        return kombi::kSent;
    }
    virtual bool cancel(std::string*) {
        ++cancels;
        return true;
    }
    std::vector<Request> sent;
    int cancels;
};

kombi::GuideSettings showAtOnce() {
    kombi::GuideSettings s;
    s.approachMiles = 0;
    s.distanceEveryS = 0;
    return s;
}

struct Rig {
    kombi::RouteGraph graph;
    Recorder out;
    kombi::Guide guide;
    double now;
    explicit Rig(const kombi::GuideSettings& settings = showAtOnce())
        : graph(), out(), guide(graph, out, settings), now(100.0) {}
    // The requests this snapshot makes the guide send, a second after the last one.
    std::vector<Request> tell(const iap2::RouteGuidanceSnapshot& snap) {
        out.sent.clear();
        kombi::Maneuver m;
        const bool any = kombi::maneuverFromSnapshot(snap, m);
        now += 1.0;
        guide.step(any ? &m : NULL, now, 8.0);
        return out.sent;
    }
};

// ---- The worker against a fake cluster ----

// The cluster's announcements, as the test sets them.
class Offers : public kombi::OfferSource {
public:
    explicit Offers(uint16_t port) : port_(port) {}
    void set(uint16_t port) { __sync_lock_test_and_set(&port_, port); }
    virtual uint16_t offeredPort(int) { return static_cast<uint16_t>(__sync_fetch_and_add(&port_, 0)); }
    virtual std::string unreadable() const { return std::string(); }

private:
    int port_;
};

int g_bmw = -1;
int g_bmw_asked = 0;
void bmwSays(int state) { __sync_lock_test_and_set(&g_bmw, state); }
int bmwAsked() { return __sync_fetch_and_add(&g_bmw_asked, 0); }
int bmwProbe() {
    __sync_fetch_and_add(&g_bmw_asked, 1);
    return __sync_fetch_and_add(&g_bmw, 0);
}

plat::Mutex g_log_mu;
std::string g_log;
void logSink(void*, plat::LogLevel, const char* tag, const char* message) {
    plat::LockGuard lock(g_log_mu);
    g_log += std::string(tag) + ": " + message + "\n";
}
std::string logText() {
    plat::LockGuard lock(g_log_mu);
    return g_log;
}
bool logged(const char* what) { return logText().find(what) != std::string::npos; }
size_t loggedTimes(const std::string& what) {
    const std::string all = logText();
    size_t n = 0;
    for (size_t at = all.find(what); at != std::string::npos; at = all.find(what, at + what.size())) {
        ++n;
    }
    return n;
}

void put(const std::string& path, const std::string& what) {
    plat::writeFileAtomic(path, reinterpret_cast<const uint8_t*>(what.data()), what.size());
}

std::string contents(const std::string& path) {
    std::vector<uint8_t> raw;
    return plat::readFileBounded(path, 64U, raw) == plat::kFileReadOk ? std::string(raw.begin(), raw.end())
                                                                      : std::string();
}

// A temporary folder with the setting, marker, coding and neighbour files, and the log of one test.
struct Place {
    std::string dir, off, marker, navigation, arp, found;
    Place() {
        char name[] = "/tmp/kombi-ethXXXXXX";
        dir = mkdtemp(name) != NULL ? name : "/tmp";
        off = dir + "/kombi-off";
        marker = dir + "/kombi-up";
        navigation = dir + "/navigation";
        arp = dir + "/arp";
        found = dir + "/found";
        put(navigation, "0\n");  // no BMW navigation, as in the car of issue #73
        bmwSays(-1);
        g_bmw_asked = 0;
        {
            plat::LockGuard lock(g_log_mu);
            g_log.clear();
        }
        plat::setLogSink(&logSink, NULL);
    }
    ~Place() {
        plat::setLogSink(NULL, NULL);
        plat::removeFile(off);
        plat::removeFile(marker);
        plat::removeFile(navigation);
        plat::removeFile(arp);
        plat::removeFile(found);
        plat::removeDirectory(dir);
    }
    plat::KombiEthernetConfig config() const {
        plat::KombiEthernetConfig c;
        c.off_file = off;
        c.marker_file = marker;
        c.navigation_file = navigation;
        c.arp_file = arp;
        c.found_file = found;
        c.cluster_address = "127.0.0.1";
        c.fallback_port = 1;  // nobody there
        c.link_timeout_ms = 500;
        c.exit_ms = 1000;
        return c;
    }
    void neighbour(const char* flags) const {
        put(arp, std::string("IP address       HW type     Flags       HW address            Mask     Device\n"
                             "127.0.0.1        0x1         ") +
                     flags + "         02:00:00:00:00:01     *        eth0\n");
    }
};

struct Hud {
    Offers offers;
    plat::KombiEthernetHud hud;
    Hud(const plat::KombiEthernetConfig& config, uint16_t announced) : offers(announced), hud(config) {
        hud.setOffersForTest(&offers);
        hud.setBmwProbeForTest(&bmwProbe);
    }
};

template <typename Fn>
bool eventually(Fn done, double seconds) {
    const double end = kombitest::secondsNow() + seconds;
    while (!done()) {
        if (kombitest::secondsNow() > end) {
            return false;
        }
        usleep(5000);
    }
    return true;
}

bool settles(FakeKombi& k, size_t count, double seconds = 5.0) {
    if (!k.waitFor(count, seconds)) {
        return false;
    }
    usleep(400000);
    return k.count() == count;
}

// What KombiMostHud sends to vmostd, as text.
class MostPort : public plat::VmostPort {
public:
    std::vector<std::string> calls;
    uint16_t last_fkt;
    MostPort() : calls(), last_fkt(0U) {}
    void add(const char* what, unsigned a, unsigned b, unsigned c, const std::string& data) {
        char line[64];
        snprintf(line, sizeof(line), "%s %x %x %x ", what, a, b, c);
        calls.push_back(line + data);
    }
    virtual bool shadowRegister(uint8_t f, uint8_t i) {
        add("shadow", f, i, 0U, "");
        return true;
    }
    virtual void shadowDeregister(uint8_t f, uint8_t i) { add("unshadow", f, i, 0U, ""); }
    virtual bool send(plat::VmostMsgOut& m) {
        last_fkt = m.fkt;
        add("send", m.fblock, m.inst, m.fkt,
            m.data != NULL && m.len > 0U ? test_support::bytesToHex(m.data, m.len) : std::string());
        return true;
    }
    virtual int fblock(uint8_t f, uint8_t i, bool on) {
        add("fblock", f, i, on ? 1U : 0U, "");
        return 0;
    }
    virtual int flush(uint16_t, uint8_t f, uint8_t i) {
        add("flush", f, i, 0U, "");
        return 0;
    }
    virtual void pump(int) {}
};

// A cluster on MOST from the registry lookup to the drawn arrow.
void driveMost(plat::KombiMostHud& hud, MostPort& port) {
    hud.updateGuidance(turn(iap2::kKombiDirLeft, "Broadway", "150", "m"));
    hud.tick(1000U, port);
    const uint8_t reg[] = {0x01U, 0x09U, 0x82U, 0x00U};
    plat::VmostMsgView rm;
    rm.fblock = plat::kMostRegistryFblock;
    rm.inst = plat::kMostRegistryInst;
    rm.fkt = plat::kMostRegistryFkt;
    rm.op = 0x0CU;
    rm.data = reg;
    rm.len = sizeof(reg);
    hud.onMessage(rm);
    for (uint16_t f = 1U; f <= 6U; ++f) {
        hud.tick(1000U + f * 30U, port);
        const uint8_t wide = f >= 5U ? 120U : 160U;
        const uint8_t high = f >= 5U ? 120U : 30U;
        const uint8_t size[6] = {0x00U, static_cast<uint8_t>(f), 0x00U, wide, 0x00U, high};
        plat::VmostMsgView sm;
        sm.fblock = plat::kMostHudFblock;
        sm.inst = plat::kMostHudInst;
        sm.fkt = plat::kMostHudSize;
        sm.op = plat::kMostOpResultAck;
        sm.data = size;
        sm.len = sizeof(size);
        hud.onMessage(sm);
    }
    for (uint32_t t = 2000U; t < 3000U; t += 25U) {
        const size_t before = port.calls.size();
        hud.tick(t, port);
        if (port.calls.size() > before) {
            plat::VmostMsgView ack;
            ack.fblock = plat::kMostHudFblock;
            ack.inst = plat::kMostHudInst;
            ack.fkt = port.last_fkt;
            ack.op = plat::kMostOpResultAck;
            hud.onMessage(ack);
        }
    }
}

plat::KombiMostConfig mostConfig() {
    plat::KombiMostConfig c;
    c.off_file = "/tmp/no-such-kombi-off";
    c.marker_file = "";
    c.navigation_file = "";
    c.ethernet_kombi_ip = "";
    return c;
}

}  // namespace

// ---- The direction table ----

TEST_CASE(everyDirectionHasAClusterDirection) {
    static const struct {
        iap2::KombiDirection from;
        int to;
    } kTable[] = {
        {iap2::kKombiDirNone, kombi::kNoDirection},
        {iap2::kKombiDirStraight, 1},
        {iap2::kKombiDirSlightLeft, 2},
        {iap2::kKombiDirLeft, 6},
        {iap2::kKombiDirSharpLeft, 4},
        {iap2::kKombiDirSlightRight, 3},
        {iap2::kKombiDirRight, 7},
        {iap2::kKombiDirSharpRight, 5},
        {iap2::kKombiDirUTurnLeft, 8},
        {iap2::kKombiDirUTurnRight, 9},
        {iap2::kKombiDirRoundabout, 15},
        {iap2::kKombiDirDestination, 10},
        {iap2::kKombiDirKeepLeft, 2},
        {iap2::kKombiDirKeepRight, 3},
        {iap2::kKombiDirExitLeft, 28},
        {iap2::kKombiDirExitRight, 29},
        {iap2::kKombiDirMergeFromLeft, 25},
        {iap2::kKombiDirMergeFromRight, 26},
        {iap2::kKombiDirLeftAtEnd, 6},
        {iap2::kKombiDirRightAtEnd, 7},
        {iap2::kKombiDirDestinationLeft, 10},
        {iap2::kKombiDirDestinationRight, 10},
        {iap2::kKombiDirFerry, 1},
    };
    const int count = static_cast<int>(sizeof(kTable) / sizeof(kTable[0]));
    CHECK_EQ(static_cast<int>(iap2::kKombiDirFerry) + 1, count);  // a new direction needs a line here
    for (int i = 0; i < count; ++i) {
        CHECK_EQ(i, static_cast<int>(kTable[i].from));
        CHECK_EQ(kTable[i].to, kombi::clusterDirection(kTable[i].from, false));
    }
    CHECK_EQ(14, kombi::clusterDirection(iap2::kKombiDirRoundabout, true));
    CHECK_EQ(6, kombi::clusterDirection(iap2::kKombiDirLeft, true));
    // Whatever maneuver type the phone names, the cluster gets a direction exactly when there is one.
    for (int type = 0; type < 256; ++type) {
        const iap2::KombiDirection d = iap2::mapIap2ManeuverType(static_cast<uint8_t>(type));
        CHECK_EQ(d == iap2::kKombiDirNone, kombi::clusterDirection(d, false) == kombi::kNoDirection);
    }
}

TEST_CASE(snapshotsWithoutAManeuverShowNothing) {
    kombi::Maneuver m;
    CHECK(!kombi::maneuverFromSnapshot(iap2::RouteGuidanceSnapshot(), m));
    iap2::RouteGuidanceSnapshot s = turn(iap2::kKombiDirNone, "R", "100", "m");
    CHECK(!kombi::maneuverFromSnapshot(s, m));
    s.direction = iap2::kKombiDirLeft;
    CHECK(kombi::maneuverFromSnapshot(s, m));
    s.active = false;
    CHECK(!kombi::maneuverFromSnapshot(s, m));
}

TEST_CASE(distancesFitTheCluster) {
    static const struct {
        const char* text;
        const char* unit;
        const char* shown;
        int shown_unit;
    } kCases[] = {
        {"300", "m", "300", kombi::kClusterMetres},     {"0.3", "mi", "0.3", kombi::kClusterMiles},
        {"1,5", "km", "1,5", kombi::kClusterKilometres}, {"450", "ft", "450", kombi::kClusterFeet},
        {"200", "yd", "200", kombi::kClusterYards},     {"1,500", "m", "1.5", kombi::kClusterKilometres},
        {"1.500", "m", "1.5", kombi::kClusterKilometres}, {"1000", "ft", "0.2", kombi::kClusterMiles},
        {"0,25", "mi", "0.2", kombi::kClusterMiles},    {"12.4", "km", "12", kombi::kClusterKilometres},
        {"soon", "m", "-", kombi::kClusterMetres},      {"inf", "km", "-", kombi::kClusterKilometres},
        {"-5", "m", "-", kombi::kClusterMetres},        {"300", "", "-", kombi::kNoClusterUnit},
    };
    for (size_t i = 0; i < sizeof(kCases) / sizeof(kCases[0]); ++i) {
        kombi::Maneuver m;
        CHECK(kombi::maneuverFromSnapshot(turn(iap2::kKombiDirLeft, "R", kCases[i].text, kCases[i].unit), m));
        std::string shown;
        int unit = 99;
        kombi::shortDistance(m, 3U, shown, unit);
        CHECK_EQ(std::string(kCases[i].shown), shown);
        CHECK_EQ(kCases[i].shown_unit, unit);
    }
}

// ---- The bytes, against the frames the source project froze ----

TEST_CASE(goldenFramesForEveryKindOfTurn) {
    static const struct {
        int type;  // the source's maneuver type of the frozen frames
        iap2::KombiDirection direction;
        bool left_traffic;
    } kTurns[] = {
        {7, iap2::kKombiDirLeft, false},           {8, iap2::kKombiDirRight, false},
        {36, iap2::kKombiDirStraight, false},      {39, iap2::kKombiDirDestination, false},
        {5, iap2::kKombiDirSlightLeft, false},     {6, iap2::kKombiDirSlightRight, false},
        {9, iap2::kKombiDirSharpLeft, false},      {10, iap2::kKombiDirSharpRight, false},
        {11, iap2::kKombiDirUTurnLeft, false},     {12, iap2::kKombiDirUTurnRight, false},
        {13, iap2::kKombiDirMergeFromLeft, false}, {14, iap2::kKombiDirMergeFromRight, false},
        {21, iap2::kKombiDirExitLeft, false},      {22, iap2::kKombiDirExitRight, false},
        {3, iap2::kKombiDirKeepLeft, false},       {4, iap2::kKombiDirKeepRight, false},
        {34, iap2::kKombiDirRoundabout, false},    {32, iap2::kKombiDirRoundabout, true},
    };
    Rig rig;
    const std::vector<Request> first = rig.tell(turn(iap2::kKombiDirStraight, "TYPE 0", "0.2", "mi"));
    CHECK_EQ(kWhole, first.size());
    checkGolden("route start, straight on", kombi_golden::kStraightType0, kWhole, first, 0U);
    for (size_t i = 0; i < sizeof(kTurns) / sizeof(kTurns[0]); ++i) {
        const kombi_golden::Update* expected = NULL;
        for (size_t k = 0; k < sizeof(kombi_golden::kUpdates) / sizeof(kombi_golden::kUpdates[0]); ++k) {
            if (kombi_golden::kUpdates[k].type == kTurns[i].type) {
                expected = &kombi_golden::kUpdates[k];
            }
        }
        REQUIRE(expected != NULL);
        char road[16];
        snprintf(road, sizeof(road), "TYPE %d", kTurns[i].type);
        iap2::RouteGuidanceSnapshot s = turn(kTurns[i].direction, road, "0.2", "mi");
        s.roundabout.left_traffic = kTurns[i].left_traffic;
        const std::vector<Request> got = rig.tell(s);
        CHECK_EQ(static_cast<size_t>(9), got.size());
        checkGolden(road, expected->frames, 9U, got, 0U);
    }
}

// The exit goes on the road line. The frozen frames say it in French, so its text is written here by hand:
// length 43, mark, "Exit 2 - RUE A", terminator.
TEST_CASE(goldenRoundaboutExit) {
    Rig rig;
    rig.tell(turn(iap2::kKombiDirStraight, "TYPE 0", "0.2", "mi"));
    const std::vector<Request> got = rig.tell(roundabout(2, false, "RUE A"));
    REQUIRE(got.size() == 9U);
    CHECK_EQ(std::string("0003:000000c803000000030000002b000000040300000003656e00000020feff"
                         "0045007800690074002000320020002d0020005200550045002000410000"),
             text(got[0]));
    for (size_t k = 0; k < sizeof(kombi_golden::kUpdates) / sizeof(kombi_golden::kUpdates[0]); ++k) {
        if (kombi_golden::kUpdates[k].type == 34) {
            checkGolden("roundabout", kombi_golden::kUpdates[k].frames + 1, 8U, got, 1U);
        }
    }
    // Another exit of the same roundabout is another turn; no exit named, no label.
    CHECK_EQ(static_cast<size_t>(9), rig.tell(roundabout(3, false, "RUE A")).size());
    const std::vector<Request> none = rig.tell(roundabout(0, false, "RUE A"));
    REQUIRE(none.size() == 9U);
    CHECK(text(none[0]).find("feff0052005500450020004100") != std::string::npos);
}

TEST_CASE(goldenDistanceUpdateAlone) {
    Rig rig;
    rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "0.2", "mi"));
    CHECK(rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "0.2", "mi")).empty());  // nothing new, nothing sent
    const std::vector<Request> got = rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "450", "ft"));
    REQUIRE(got.size() == 1U);
    CHECK_EQ(golden(kombi_golden::kDistance450ft), text(got[0]));
}

// ---- The guide's timing ----

TEST_CASE(aGapKeepsTheArrowThenClearsIt) {
    Rig rig;
    rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "0.2", "mi"));
    const iap2::RouteGuidanceSnapshot none;
    for (int s = 0; s < 8; ++s) {
        rig.tell(none);
    }
    CHECK_EQ(0, rig.out.cancels);
    rig.tell(none);  // 8 s after the first tick without guidance
    CHECK_EQ(1, rig.out.cancels);
    for (int s = 0; s < 20; ++s) {
        rig.tell(none);
    }
    CHECK_EQ(1, rig.out.cancels);
    // Within a gap: the next maneuver gets the whole route start.
    rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "0.2", "mi"));
    rig.tell(none);
    CHECK_EQ(kWhole, rig.tell(turn(iap2::kKombiDirRight, "MAIN ST", "0.2", "mi")).size());
}

TEST_CASE(aFarManeuverWaitsUntilOneMile) {
    kombi::GuideSettings s;  // the defaults, as in the car
    Rig rig(s);
    CHECK(rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "12", "km")).empty());
    CHECK(rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "1.7", "km")).empty());
    CHECK_EQ(kWhole, rig.tell(turn(iap2::kKombiDirLeft, "ELM ST", "1.6", "km")).size());
    CHECK_EQ(0, rig.out.cancels);
    rig.tell(turn(iap2::kKombiDirRight, "MAIN ST", "5", "km"));  // the next one is far: the arrow goes
    CHECK_EQ(1, rig.out.cancels);
}

// ---- The worker ----

TEST_CASE(announcedClusterGetsTheArrowAndTheCancel) {
    FakeKombi k;
    Place p;
    plat::KombiEthernetConfig c = p.config();
    c.handle = 0xC9;
    plat::KombiMostHud most(mostConfig());
    Hud h(c, k.port());
    h.hud.attachMost(&most);
    REQUIRE(h.hud.start());
    usleep(300000);
    CHECK_EQ(static_cast<size_t>(0), k.count());  // found, but nothing to show: not even a connection
    CHECK_EQ(0, k.connections());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "0.4", "mi"));
    REQUIRE(settles(k, kWhole));
    checkGolden("route start on the wire", kombi_golden::kLeftHandleC9, kWhole, k.seen(), 0U);
    CHECK_EQ(std::string("ethernet\n"), contents(p.marker));
    h.hud.onSessionEnded();
    REQUIRE(settles(k, kWhole + kCancel));
    checkGolden("cancel on the wire", kombi_golden::kCancelHandleC9, kCancel, k.seen(), kWhole);
    CHECK(!plat::pathExists(p.marker));
    h.hud.stop();
    CHECK_EQ(kWhole + kCancel, k.count());  // nothing was up any more
    char found[96];
    snprintf(found, sizeof(found), "kombi: cluster found on Ethernet at 127.0.0.1:%u (announced by the cluster)",
             static_cast<unsigned>(k.port()));
    CHECK_EQ(static_cast<size_t>(1), loggedTimes(found));
    CHECK(logged("97 of 97 requests acknowledged"));
    CHECK(logged("guidance cancelled (CarPlay session ended)"));
    CHECK(logged("103 requests acknowledged and 0 refused"));
    CHECK(!logged("ELM"));  // no street in these lines
    // The other driver was told: it sends nothing, whatever the phone says.
    MostPort port;
    driveMost(most, port);
    CHECK(port.calls.empty());
}

// Issue #73: no BMW navigation, so no guidance instance: 0x21, one is created, the whole route again on it.
TEST_CASE(refusedHandleCreatesAnInstanceAndSendsAgain) {
    static const uint32_t kHandles[] = {0xC8U, 0x12CU};
    for (size_t i = 0; i < 2U; ++i) {
        FakeKombi k;
        Place p;
        k.loseInstance();
        Bytes body;
        kombi::appendBE32(body, kHandles[i]);
        kombi::appendBE32(body, 0U);
        k.answerCreate(0, body);
        Hud h(p.config(), k.port());
        REQUIRE(h.hud.start());
        h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
        REQUIRE(settles(k, 2U + kWhole));
        h.hud.stop();
        const std::vector<Seen> seen = k.seen();
        REQUIRE(seen.size() == 2U + kWhole + kCancel);
        CHECK_EQ(static_cast<int>(0x0009), static_cast<int>(seen[0].method));
        CHECK_EQ(static_cast<int>(0x0001), static_cast<int>(seen[1].method));
        CHECK_BYTES_EQ(kombi::createBody(), seen[1].body);
        for (size_t n = 0; n < seen.size(); ++n) {
            if (n != 1U) {
                CHECK_EQ(n == 0U ? 0xC8U : kHandles[i], kombi::readBE32(&seen[n].body[0]));
            }
        }
        CHECK_EQ(static_cast<size_t>(1),
                 loggedTimes("graph failed at request 1 of 97: method 0x0009: reply type 0x81 return code 0x21"));
        CHECK(logged("instance created: handle 0x"));
        CHECK_EQ(static_cast<size_t>(1), loggedTimes("guidance cancelled"));  // at the stop, not for the refusal
        CHECK(logged("97 of 97 requests acknowledged"));
        CHECK(!plat::pathExists(p.marker));
    }
}

TEST_CASE(refusedInstanceEndsTheSessionsArrows) {
    FakeKombi k;
    Place p;
    k.loseInstance();
    k.answerCreate(0x22, Bytes());
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    CHECK(settles(k, 2U));  // no cancel either: there is no instance it could be for
    h.hud.updateGuidance(turn(iap2::kKombiDirRight, "MAIN ST", "200", "m"));
    CHECK(settles(k, 2U));
    CHECK(logged("instance refused: method 0x0001: reply type 0x81 return code 0x22"));
    CHECK(logged("no arrows until the next CarPlay session"));
    CHECK(!plat::pathExists(p.marker));
}

// With BMW's navigation, or an unknown coding, its instance may only be late: none is created.
TEST_CASE(noInstanceUnlessTheCarHasNoNavigation) {
    static const char* const kCodings[] = {"4\n", ""};
    for (size_t i = 0; i < 2U; ++i) {
        FakeKombi k;
        Place p;
        put(p.navigation, kCodings[i]);
        bmwSays(0);
        k.loseInstance();
        Hud h(p.config(), k.port());
        REQUIRE(h.hud.start());
        h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
        CHECK(eventually([]() { return logged("no instance created"); }, 5.0));
        h.hud.stop();
        const std::vector<Seen> seen = k.seen();
        CHECK_EQ(static_cast<size_t>(1), seen.size());  // the refused one: no create, and no cancel for no instance
        CHECK(!seen.empty() && seen[0].method != 0x0001);
    }
}

TEST_CASE(aRefusalIsFinalUntilTheNextSession) {
    FakeKombi k;
    Place p;
    k.refuse(3, 0x26);
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    REQUIRE(settles(k, 3U + kCancel));
    h.hud.updateGuidance(turn(iap2::kKombiDirRight, "MAIN ST", "200", "m"));
    CHECK(settles(k, 3U + kCancel));
    CHECK_EQ(static_cast<size_t>(1), loggedTimes("return code 0x26"));
    h.hud.onSessionEnded();
    usleep(300000);
    h.hud.updateGuidance(turn(iap2::kKombiDirRight, "MAIN ST", "200", "m"));
    CHECK(settles(k, 3U + kCancel + kWhole));
}

// An X3 G01 refuses the second road of the captured route: the next maneuver's 14 requests go alone.
TEST_CASE(aLateRefusalLeavesTheNextManeuver) {
    FakeKombi k;
    Place p;
    k.refuse(18, 0x26);
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    CHECK(settles(k, 18U + kCancel + 14U));
    CHECK(logged("the next maneuver's graph alone"));
    CHECK(logged("short graph"));
}

TEST_CASE(bmwGuidanceWins) {
    FakeKombi k;
    Place p;
    put(p.navigation, "4\n");
    bmwSays(1);
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    CHECK(eventually([]() { return bmwAsked() > 0; }, 5.0));
    CHECK(settles(k, 0U));
    bmwSays(-1);  // it does not say: nothing either
    usleep(2500000);
    CHECK_EQ(static_cast<size_t>(0), k.count());
    bmwSays(0);
    CHECK(settles(k, kWhole));
    bmwSays(-1);  // one answer missing keeps the arrow
    usleep(2500000);
    CHECK_EQ(kWhole, k.count());
    bmwSays(1);
    CHECK(eventually([&p]() { return !plat::pathExists(p.marker); }, 5.0));
    h.hud.stop();
    CHECK_EQ(kWhole, k.count());  // the cluster is BMW's now: no cancel
}

TEST_CASE(noNavigationIsNeverAsked) {
    FakeKombi k;
    Place p;
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    CHECK(settles(k, kWhole));
    CHECK_EQ(0, bmwAsked());
}

// ---- The compass ----

TEST_CASE(theHeadingGoesIntoEveryPositionMessage) {
    const kombi::ClusterManeuver m(6, "ELM ST", "300", kombi::kClusterMetres);
    kombi::RouteGraph plain, turned;
    turned.setHeading(301);
    std::vector<Request> a, b;
    REQUIRE(plain.routeStart(m, a) && turned.routeStart(m, b));
    REQUIRE(a.size() == b.size());
    size_t positions = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (headingIn(a[i].body) >= 0) {
            ++positions;
            CHECK_EQ(301, headingIn(b[i].body));
            b[i].body[30] = a[i].body[30];
            b[i].body[31] = a[i].body[31];
        }
        CHECK_EQ(text(a[i]), text(b[i]));  // and nothing else
    }
    CHECK_EQ(static_cast<size_t>(4), positions);
    plain.cancel(a);
    turned.cancel(b);
    REQUIRE(a.size() == kCancel && b.size() == kCancel);
    CHECK_EQ(301, headingIn(b[5].body));
    turned.setHeading(-1);
    turned.cancel(b);
    CHECK_EQ(text(a[5]), text(b[5]));
}

TEST_CASE(theCompassTurnsWithoutARoute) {
    FakeKombi k;
    Place p;
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateHeading(-1);
    h.hud.updateHeading(360);
    CHECK(settles(k, 0U, 1.0));  // not a heading
    h.hud.updateHeading(90);
    REQUIRE(settles(k, 1U));
    h.hud.updateHeading(92);  // hardly turned
    CHECK(settles(k, 1U));
    h.hud.updateHeading(300);
    REQUIRE(settles(k, 2U));
    CHECK(!plat::pathExists(p.marker));  // no arrow
    h.hud.stop();
    const std::vector<Seen> seen = k.seen();
    REQUIRE(seen.size() == 2U);  // nothing to cancel
    CHECK_EQ(0x0009, static_cast<int>(seen[0].method));
    CHECK_EQ(90, headingIn(seen[0].body));
    CHECK_EQ(300, headingIn(seen[1].body));
    CHECK(metresLeftIn(seen[1].body) == 0.0);
    CHECK_EQ(1, k.connections());
    CHECK_EQ(static_cast<size_t>(1), loggedTimes("compass"));
    CHECK(!logged("300"));  // the way the car points stays out of the log
}

TEST_CASE(theCompassGoesOnDuringARouteAndAfterIt) {
    FakeKombi k;
    Place p;
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateHeading(90);
    REQUIRE(settles(k, 1U));
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    REQUIRE(settles(k, 1U + kWhole));  // it holds the heading already
    CHECK_EQ(90, headingIn(k.seen()[1U + 4U].body));
    h.hud.updateHeading(180);
    REQUIRE(settles(k, 2U + kWhole));
    CHECK_EQ(180, headingIn(k.seen().back().body));
    CHECK(metresLeftIn(k.seen().back().body) > 0.0);  // the route's own message: the route stays
    h.hud.onSessionEnded();
    REQUIRE(settles(k, 3U + kWhole + kCancel));
    const std::vector<Seen> seen = k.seen();
    CHECK_EQ(180, headingIn(seen[1U + kWhole + kCancel].body));  // the cancel's
    CHECK_EQ(180, headingIn(seen.back().body));
    CHECK(metresLeftIn(seen.back().body) == 0.0);
}

// Nobody has made an instance on a car without BMW's navigation: the compass does, and the arrow goes on it too.
TEST_CASE(theCompassGetsAnInstance) {
    FakeKombi k;
    Place p;
    k.loseInstance();
    Bytes body;
    kombi::appendBE32(body, 0x12CU);
    kombi::appendBE32(body, 0U);
    k.answerCreate(0, body);
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateHeading(90);
    REQUIRE(settles(k, 3U));
    std::vector<Seen> seen = k.seen();
    CHECK_EQ(0x0001, static_cast<int>(seen[1].method));
    CHECK_EQ(0x12CU, kombi::readBE32(&seen[2].body[0]));
    CHECK_EQ(90, headingIn(seen[2].body));
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    REQUIRE(settles(k, 3U + kWhole));
    CHECK_EQ(0x12CU, kombi::readBE32(&k.seen().back().body[0]));
    CHECK(logged("97 of 97 requests acknowledged"));
}

// Between two turns the route goes on without an arrow: the compass does too, on the instance it got before.
TEST_CASE(theCompassTurnsWhileTheNextTurnIsFar) {
    FakeKombi k;
    Place p;
    k.loseInstance();
    Bytes body;
    kombi::appendBE32(body, 0xC8U);
    k.answerCreate(0, body);
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "9", "km"));
    h.hud.updateHeading(90);
    REQUIRE(settles(k, 3U));
    h.hud.updateHeading(180);
    REQUIRE(settles(k, 4U));
    CHECK_EQ(180, headingIn(k.seen().back().body));
}

// What the cluster does not take costs the compass, not the arrows.
TEST_CASE(aRefusedCompassWaitsForTheNextSession) {
    FakeKombi k;
    Place p;
    k.refuse(1, 0x26);
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateHeading(90);
    REQUIRE(settles(k, 1U));
    h.hud.updateHeading(180);
    CHECK(settles(k, 1U));
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    CHECK(settles(k, 1U + kWhole));
    h.hud.updateHeading(270);
    CHECK(settles(k, 1U + kWhole));
    h.hud.onSessionEnded();
    REQUIRE(settles(k, 2U + kWhole + kCancel));
    CHECK_EQ(270, headingIn(k.seen().back().body));
}

TEST_CASE(aClusterThatFellAsleepIsLeftAlone) {
    FakeKombi k;
    Place p;
    k.hangUpAt(1);
    k.hangUpAt(2);  // the link tries once more by itself
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateHeading(90);
    REQUIRE(settles(k, 2U));
    usleep(1500000);
    CHECK_EQ(static_cast<size_t>(2), k.count());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));  // an arrow does not wait for that
    CHECK(settles(k, 2U + kWhole));
}

// BMW's navigation turns the compass itself, and an unknown coding may mean that it is there.
TEST_CASE(noCompassWithBmwNavigation) {
    static const char* const kCodings[] = {"4\n", ""};
    for (size_t i = 0; i < 2U; ++i) {
        FakeKombi k;
        Place p;
        put(p.navigation, kCodings[i]);
        bmwSays(0);
        plat::KombiEthernetConfig c = p.config();
        c.handle = 0xC9;
        Hud h(c, k.port());
        REQUIRE(h.hud.start());
        h.hud.updateHeading(90);
        CHECK(settles(k, 0U, 1.0));
        h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "0.4", "mi"));
        REQUIRE(settles(k, kWhole));
        checkGolden("route start beside BMW's navigation", kombi_golden::kLeftHandleC9, kWhole, k.seen(), 0U);
    }
}

TEST_CASE(theCompassFollowsTheSetting) {
    FakeKombi k;
    Place p;
    put(p.off, "");
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateHeading(90);
    CHECK(settles(k, 0U, 1.0));
    plat::removeFile(p.off);
    CHECK(settles(k, 1U));
    put(p.off, "");
    usleep(1300000);
    h.hud.updateHeading(180);
    usleep(500000);
    CHECK_EQ(static_cast<size_t>(1), k.count());
}

// ---- Finding the cluster ----

// No announcement and no such neighbour: nothing goes to the network, and the MOST driver sends exactly what it sends
// without this one.
TEST_CASE(noEthernetClusterNothingSentAndMostUntouched) {
    static const char* const kNeighbour[] = {NULL, "0x0"};  // no table, an unanswered entry
    for (size_t i = 0; i < 2U; ++i) {
        FakeKombi k;
        Place p;
        if (kNeighbour[i] != NULL) {
            p.neighbour(kNeighbour[i]);
        }
        plat::KombiEthernetConfig c = p.config();
        c.fallback_port = k.port();  // somebody listens there, but nothing says that it is a cluster
        c.offer_wait_s = 0.1;
        plat::KombiMostHud alone(mostConfig());
        plat::KombiMostHud most(mostConfig());
        Hud h(c, 0);
        h.hud.attachMost(&most);
        REQUIRE(h.hud.start());
        h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "Broadway", "150", "m"));
        CHECK(eventually([]() { return logged("no Ethernet cluster found"); }, 5.0));
        usleep(1300000);
        MostPort with, without;
        driveMost(most, with);
        driveMost(alone, without);
        CHECK(most.isShowing());
        CHECK(with.calls.size() > 20U);
        CHECK(with.calls == without.calls);
        h.hud.stop();
        CHECK_EQ(0, k.connections());
        CHECK_EQ(static_cast<size_t>(1), loggedTimes("no Ethernet cluster found"));
        CHECK(!plat::pathExists(p.marker));
        CHECK(!plat::pathExists(p.found));  // the menu does not offer the map
    }
}

// The menu offers the map from then on, also while CarPlay is off.
TEST_CASE(anEthernetClusterIsNotedForTheMenu) {
    FakeKombi k;
    Place p;
    {
        Hud h(p.config(), k.port());
        REQUIRE(h.hud.start());
        CHECK(eventually([&p]() { return plat::pathExists(p.found); }, 5.0));
        h.hud.stop();
    }
    CHECK(plat::pathExists(p.found));
}

TEST_CASE(unannouncedClusterIsTriedAtTheUsualPort) {
    FakeKombi k;
    Place p;
    p.neighbour("0x2");
    plat::KombiEthernetConfig c = p.config();
    c.fallback_port = k.port();
    c.offer_wait_s = 0.1;
    Hud h(c, 0);
    REQUIRE(h.hud.start());
    usleep(1300000);
    CHECK_EQ(0, k.connections());  // nothing to show yet
    CHECK(!plat::pathExists(p.found));
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    CHECK(settles(k, kWhole));
    CHECK(logged("(not announced, the usual port answers)"));
    CHECK(plat::pathExists(p.found));
}

TEST_CASE(aNewAnnouncementMovesTheArrow) {
    FakeKombi first, second;
    Place p;
    Hud h(p.config(), first.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    CHECK(settles(first, kWhole));
    h.offers.set(second.port());
    CHECK(settles(second, kWhole));
    h.hud.stop();
    CHECK_EQ(kWhole, first.count());
    CHECK_EQ(kWhole + kCancel, second.count());
}

// ---- The setting ----

TEST_CASE(theSettingIsTheOneOfTheMostCluster) {
    FakeKombi k;
    Place p;
    {
        plat::KombiEthernetConfig c = p.config();
        c.enabled = false;
        Hud h(c, k.port());
        CHECK(!h.hud.start());
        h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
        h.hud.stop();
    }
    put(p.off, "");
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    usleep(1300000);
    CHECK_EQ(0, k.connections());
    CHECK(logText().empty());
    plat::removeFile(p.off);
    CHECK(settles(k, kWhole));
    put(p.off, "");
    CHECK(settles(k, kWhole + kCancel));
    CHECK(logged("guidance cancelled (switched off)"));
    plat::removeFile(p.off);
    CHECK(settles(k, kWhole + kCancel + kWhole));
}

// ---- Never in the way of the caller ----

TEST_CASE(aSlowClusterNeverBlocksTheCallerAndTheLatestWins) {
    FakeKombi k;
    Place p;
    k.answerAfter(4);  // a whole graph takes 0.4 s
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    int64_t longest = 0;
    char road[16];
    for (int i = 1; i <= 300; ++i) {
        snprintf(road, sizeof(road), "ROAD %03d", i);
        const int64_t t0 = monotonicMillis();
        h.hud.updateGuidance(turn(i % 2 ? iap2::kKombiDirLeft : iap2::kKombiDirRight, road, "300", "m"));
        const int64_t took = monotonicMillis() - t0;
        longest = took > longest ? took : longest;
        usleep(3000);
    }
    CHECK(longest < 100);
    CHECK(eventually([]() { return logged("direction 7"); }, 10.0));
    usleep(1500000);
    const std::vector<Seen> seen = k.seen();
    std::string last;
    size_t roads = 0;
    for (size_t i = 0; i < seen.size(); ++i) {
        const std::string t = text(seen[i]);
        if (t.find("0052004f0041004400200") != std::string::npos) {  // "ROAD "
            last = t;
            ++roads;
        }
    }
    CHECK(last.find("0052004f004100440020003300300030") != std::string::npos);  // "ROAD 300"
    CHECK(roads < 60U);  // most of the 300 were never sent
}

TEST_CASE(aSilentClusterNeverBlocksTheCallerNorTheStop) {
    FakeKombi k;
    Place p;
    k.answerAfter(-1);
    plat::KombiEthernetConfig c = p.config();
    c.link_timeout_ms = 3000;  // the car's
    c.exit_ms = 2000;
    Hud h(c, k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    REQUIRE(k.waitFor(1U, 5.0));  // the worker now waits for an answer
    int64_t t0 = monotonicMillis();
    for (int i = 0; i < 1000; ++i) {
        h.hud.updateGuidance(turn(iap2::kKombiDirRight, "MAIN ST", "200", "m"));
    }
    h.hud.onSessionEnded();
    h.hud.requestStop();
    CHECK(monotonicMillis() - t0 < 300);
    t0 = monotonicMillis();
    h.hud.stop();
    CHECK(monotonicMillis() - t0 < 3000);
    CHECK_EQ(std::string("ethernet\n"), contents(p.marker));  // the cancel was not acknowledged: the next start tries
}

// ---- Leaving the cluster clean ----

TEST_CASE(aStopInTheMiddleOfAGraphStillCancels) {
    FakeKombi k;
    Place p;
    k.answerAfter(20);
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
    REQUIRE(k.waitFor(10U, 5.0));
    const int64_t t0 = monotonicMillis();
    h.hud.stop();
    CHECK(monotonicMillis() - t0 < 1500);
    const std::vector<Seen> seen = k.seen();
    REQUIRE(seen.size() >= 10U + kCancel);
    CHECK(seen.size() < kWhole);
    CHECK_EQ(400, static_cast<int>(seen[seen.size() - kCancel].session));
    CHECK_EQ(405, static_cast<int>(seen.back().session));
    CHECK(!plat::pathExists(p.marker));
}

TEST_CASE(anArrowLeftByAKilledRunIsCancelled) {
    FakeKombi k;
    Place p;
    {
        put(p.marker, "1\n");  // the MOST cluster's marker: not ours
        Hud h(p.config(), k.port());
        REQUIRE(h.hud.start());
        CHECK(settles(k, 0U, 1.0));
        h.hud.stop();
        CHECK_EQ(std::string("1\n"), contents(p.marker));
    }
    put(p.marker, "ethernet\n");
    Hud h(p.config(), k.port());
    REQUIRE(h.hud.start());
    CHECK(settles(k, kCancel));
    CHECK(!plat::pathExists(p.marker));
    CHECK(logged("an arrow may still be up from before, cancel acknowledged"));
}

// A crash with an arrow up: the cancel goes out of the signal handler, and the process still dies of its signal.
TEST_CASE(aFatalSignalCancelsTheArrow) {
    static const int kSignals[] = {SIGSEGV, SIGABRT};
    for (size_t i = 0; i < 2U; ++i) {
        FakeKombi k;
        Place p;
        const pid_t child = fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            Hud h(p.config(), k.port());
            h.hud.start();
            h.hud.updateGuidance(turn(iap2::kKombiDirLeft, "ELM ST", "300", "m"));
            if (!eventually([]() { return logged("guidance shown"); }, 10.0)) {
                _exit(1);
            }
            if (kSignals[i] == SIGABRT) {
                abort();
            }
            *static_cast<volatile int*>(NULL) = 1;
            _exit(2);
        }
        int status = 0;
        REQUIRE(waitpid(child, &status, 0) == child);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == kSignals[i]);
        const std::vector<Seen> seen = k.seen();
        REQUIRE(seen.size() == kWhole + kCancel);
        CHECK_EQ(700, static_cast<int>(seen[kWhole].session));
        kombi::RouteGraph graph;
        std::vector<Request> cancel;
        graph.cancel(cancel);
        for (size_t n = 0; n < kCancel; ++n) {
            CHECK_EQ(text(cancel[n]), text(seen[kWhole + n]));
        }
        CHECK_EQ(std::string("ethernet\n"), contents(p.marker));  // the next start makes sure
    }
}

// ---- In the daemon ----

namespace {
bool feed(plat::CarPlayDaemon& d, uint16_t message, const iap2::ParameterList& p) {
    iap2::Frame f;
    if (!iap2::Frame::build(message, p, f)) {
        return false;
    }
    d.onIap2Frame(f);
    return true;
}
}  // namespace

// The iPhone's messages reach both drivers, and stop() takes the arrow off. Off by configuration, nothing starts.
TEST_CASE(theDaemonFeedsAndStopsTheEthernetCluster) {
    for (int on = 0; on < 2; ++on) {
        FakeKombi k;
        Place p;
        p.neighbour("0x2");
        plat::CarPlayDaemonConfig cfg;
        cfg.data_dir = p.dir;
        cfg.control_port = 0U;
        cfg.bind_loopback_only = true;
        cfg.enable_video = false;
        cfg.enable_audio = false;
        cfg.enable_control = false;
        cfg.enable_input = true;
        cfg.use_test_touch_udp = true;
        cfg.test_touch_udp_port = 0U;
        cfg.query_display_from_ilm = false;
        cfg.kombi_config = mostConfig();
        cfg.kombi_config.enabled = on != 0;
        cfg.kombi_config.off_file = p.off;
        cfg.kombi_config.marker_file = p.marker;
        cfg.kombi_config.navigation_file = p.navigation;
        cfg.kombi_ethernet_config = p.config();
        cfg.kombi_ethernet_config.fallback_port = k.port();
        cfg.kombi_ethernet_config.offer_wait_s = 0.0;
        plat::CarPlayDaemon daemon(cfg);
        REQUIRE(daemon.start());
        iap2::ParameterList maneuver;
        maneuver.addU16(1U, 0U);
        maneuver.addU8(3U, 1U);  // left turn
        maneuver.addString(4U, "ELM ST");
        CHECK(feed(daemon, iap2::msg::kRouteGuidanceManeuverUpdate, maneuver));
        iap2::ParameterList update;
        update.addU8(1U, 1U);
        update.addU32(10U, 300U);
        update.addString(11U, "300");
        update.addU8(12U, 2U);
        update.addU16List(13U, std::vector<uint16_t>(1U, 0U));
        CHECK(feed(daemon, iap2::msg::kRouteGuidanceUpdate, update));
        if (on) {
            CHECK(settles(k, kWhole, 10.0));
        } else {
            usleep(1300000);
        }
        plat::ControlCommand heading;
        heading.verb = "heading";
        heading.arg = 270;
        daemon.handleControlCommand(heading);
        if (on) {
            REQUIRE(settles(k, kWhole + 1U));
            CHECK_EQ(270, headingIn(k.seen().back().body));
        }
        daemon.stop();
        CHECK_EQ(on ? kWhole + 1U + kCancel : static_cast<size_t>(0), k.count());
    }
}

int main() { return test_support::runAll("test_kombi_ethernet"); }
