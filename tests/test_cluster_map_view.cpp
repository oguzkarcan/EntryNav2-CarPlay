// The phone's map beside the maneuver on an Ethernet cluster: its messages, and the worker against a fake cluster.

#include "carplay/platform/cluster_map_view.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "carplay/platform/file_util.hpp"
#include "carplay/platform/kombi_nav.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "kombi_fake_kombi.hpp"
#include "test_support.hpp"

namespace iap2 = carplay::iap2;
namespace plat = carplay::platform;
namespace kombi = carplay::platform::kombi;

using kombi::readBE32;
using kombi::Request;
using kombitest::FakeKombi;
using kombitest::Seen;

namespace {

typedef std::vector<uint8_t> Bytes;

double doubleAt(const Bytes& b, size_t at) {
    uint64_t bits = 0U;
    for (size_t i = 0; i < 8U; ++i) bits = bits << 8 | b[at + i];
    double value = 0.0;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

/// The length field counts what follows it and the variant.
bool wellFormed(const Request& r) {
    return r.method == 0x0004U || (r.body.size() > 17U && readBE32(&r.body[9]) == r.body.size() - 17U);
}

bool isDescription(uint16_t method, const Bytes& b) {
    return method == 0x000AU && b.size() > 46U && readBE32(&b[4]) == 0x0F000000U;
}

}  // namespace

// ---- The messages ----

TEST_CASE(mapMessagesNameThePicture) {
    const kombi::ClusterManeuver shown(kombi::kLeft, "ELM ST", "300", kombi::kClusterMetres);
    const kombi::RouteGraph graph;
    const Bytes drawn(5000U, 0x42U);
    static const kombi::RouteGraph::Extent kExtents[] = {kombi::RouteGraph::kWholeRoute,
                                                         kombi::RouteGraph::kNextManeuver};
    for (size_t e = 0; e < 2U; ++e) {
        std::vector<Request> block, r;
        plat::ClusterMapChange change;
        REQUIRE(graph.maneuverUpdate(shown, true, block, kExtents[e]));
        CHECK(!plat::clusterMapChange(graph, shown, kExtents[e], Bytes(), true, 1, change));  // no picture
        for (int first = 0; first < 2; ++first) {
            for (uint32_t slot = 0; slot < 2U; ++slot) {
                REQUIRE(plat::clusterMapChange(graph, shown, kExtents[e], drawn, first == 1, static_cast<int>(slot),
                                               change));
                REQUIRE(change.ahead.size() == (first == 1 ? 4U : 3U));
                for (size_t i = 0; i < change.ahead.size(); ++i) {
                    CHECK(wellFormed(change.ahead[i]));
                    CHECK_EQ(first == 1 && i == 0U, plat::setsSwitchPoints(change.ahead[i]));
                    CHECK(change.ahead[i].method != 0x0004U);  // nothing of it is shown yet
                }
                if (first == 1) {
                    const Bytes& s = change.ahead[0].body;
                    CHECK(doubleAt(s, 22U) == 10000.0 && doubleAt(s, 30U) == 3000.0 && doubleAt(s, 38U) == 2000.0 &&
                          doubleAt(s, 46U) == 0.0);
                }
                const size_t at = change.ahead.size() - 3U;
                const Bytes& p = change.ahead[at].body;
                CHECK_EQ(0x0003, static_cast<int>(change.ahead[at].method));
                CHECK_EQ(0x0B000000U + slot, readBE32(&p[4]));
                CHECK_EQ(12U, readBE32(&p[13]));
                CHECK_EQ(0x01CC00EDU, readBE32(&p[22]));  // 460x237
                CHECK_EQ(drawn.size(), static_cast<size_t>(readBE32(&p[26])));
                CHECK_EQ(drawn.size(), p.size() - 30U);
                const Bytes& m = change.ahead[at + 1U].body;
                CHECK_EQ(0x0009, static_cast<int>(change.ahead[at + 1U].method));
                REQUIRE(m.size() == 32U);
                CHECK_EQ(0x1E000000U + slot, readBE32(&m[4]));
                CHECK_EQ(0x01CB00ECU, readBE32(&m[22]));  // the cluster's own car: on the last pixel
                const Bytes& d = change.ahead[at + 2U].body;
                CHECK_EQ(0x000B, static_cast<int>(change.ahead[at + 2U].method));
                REQUIRE(d.size() == 27U);
                CHECK_EQ(0x03000000U + slot, readBE32(&d[4]));
                CHECK_EQ(3, static_cast<int>(d[22]));
                CHECK_EQ(0x0B000000U + slot, readBE32(&d[23]));

                CHECK_EQ(static_cast<size_t>(first == 1 ? 0 : 2), change.out.size());
                if (first == 0) {
                    CHECK_EQ(static_cast<int>(kombi::kLeft), static_cast<int>(change.out[0].body[33]));  // the turn
                    CHECK_EQ(0xFFFFFFFFU, readBE32(&change.out[0].body[42]));
                    CHECK_EQ(0x0004, static_cast<int>(change.out[1].method));
                }
                REQUIRE(change.in.size() == 2U);
                CHECK_EQ(static_cast<int>(kombi::kLeft), static_cast<int>(change.in[0].body[33]));
                CHECK_EQ(0x03000000U + slot, readBE32(&change.in[0].body[42]));
                CHECK_EQ(0x0004, static_cast<int>(change.in[1].method));
            }
        }
        // Taken away: what the arrow's own graph holds, byte for byte.
        REQUIRE(plat::clusterMapRemoval(graph, shown, kExtents[e], r));
        REQUIRE(r.size() == 3U);
        for (size_t i = 0; i < r.size(); ++i) {
            bool same = false;
            for (size_t k = 0; k < block.size(); ++k) {
                same = same || (block[k].method == r[i].method && block[k].body == r[i].body);
            }
            CHECK(same);
        }
    }
}

TEST_CASE(endsWithoutAWordAreCounted) {
    char path_name[64];
    snprintf(path_name, sizeof(path_name), "cluster_map_bad_ends.%d.tmp", static_cast<int>(getpid()));
    const std::string path = path_name;
    plat::removeFile(path);
    CHECK_EQ(0, plat::clusterMapBadEnds(path));
    for (int i = 1; i <= plat::kClusterMapBadEnds; ++i) {
        CHECK(plat::noteClusterMapUp(path));
        CHECK_EQ(i, plat::clusterMapBadEnds(path));
    }
    CHECK(!plat::noteClusterMapUp(path));
    plat::removeFile(path);
    CHECK_EQ(0, plat::clusterMapBadEnds(path));
    const uint8_t junk = 'x';
    plat::writeFileAtomic(path, &junk, 1U);
    CHECK_EQ(plat::kClusterMapBadEnds, plat::clusterMapBadEnds(path));
    plat::removeFile(path);
    CHECK(!plat::noteClusterMapUp("no-such-directory/x"));
}

// ---- The worker ----

namespace {

/// A map of one brightness, a new picture every 100 ms.
class FakeMap : public plat::ClusterMapSource {
public:
    FakeMap() : there(true), frozen(false), wanted_(0), last_(0U) {}
    virtual void want(bool w) { __sync_lock_test_and_set(&wanted_, w ? 1 : 0); }
    virtual bool newest(uint64_t after, plat::ClusterFrame& out) {
        if (!frozen) last_ = static_cast<uint64_t>(plat::monotonicMillis() / 100);
        if (!wanted() || !there || last_ <= after) return false;
        out.width = 480;
        out.height = 240;
        out.serial = last_;
        out.y.assign(480U * 240U, 150U);
        out.u.assign(240U * 120U, 128U);
        out.v.assign(240U * 120U, 128U);
        return true;
    }
    bool wanted() { return __sync_fetch_and_add(&wanted_, 0) != 0; }
    volatile bool there, frozen;

private:
    int wanted_;
    uint64_t last_;
};

class Offers : public kombi::OfferSource {
public:
    explicit Offers(uint16_t port) : port_(port) {}
    virtual uint16_t offeredPort(int) { return port_; }
    virtual std::string unreadable() const { return std::string(); }

private:
    const uint16_t port_;
};

/// A car without BMW navigation, the map switched on, near a turn only.
struct Rig {
    FakeKombi cluster;
    std::string dir;
    plat::KombiEthernetConfig config;
    Offers offers;
    FakeMap map;
    plat::KombiEthernetHud* hud;

    Rig() : offers(cluster.port()), hud(NULL) {
        char name[] = "/tmp/cluster-mapXXXXXX";
        dir = mkdtemp(name) != NULL ? name : "/tmp";
        config.off_file = dir + "/kombi-off";
        config.marker_file = dir + "/kombi-up";
        config.navigation_file = dir + "/navigation";
        config.arp_file = dir + "/arp";
        config.cluster_address = "127.0.0.1";
        config.fallback_port = 1;
        config.exit_ms = 1000;
        config.map.on_file = dir + "/map";
        config.found_file = dir + "/found";
        config.map.up_file = dir + "/map-up";
        const uint8_t none[] = {'0', '\n'};
        plat::writeFileAtomic(config.navigation_file, none, sizeof(none));
        touch(config.map.on_file);
    }
    ~Rig() {
        delete hud;
        const std::string files[] = {config.off_file, config.marker_file, config.navigation_file, config.map.on_file,
                                     config.found_file, config.map.up_file};
        for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) plat::removeFile(files[i]);
        plat::removeDirectory(dir);
    }
    static void touch(const std::string& path) { plat::writeFileAtomic(path, NULL, 0U); }
    bool start() {
        hud = new plat::KombiEthernetHud(config);
        hud->setOffersForTest(&offers);
        hud->setMap(&map);
        return hud->start();
    }
    void turn(iap2::KombiDirection direction, const char* distance, const char* unit, const char* street = "ELM ST") {
        iap2::RouteGuidanceSnapshot s;
        s.active = true;
        s.route_state = 1U;
        s.maneuver_known = true;
        s.direction = direction;
        s.street = street;
        s.distance = distance;
        s.unit = unit;
        hud->updateGuidance(s);
    }
    size_t pictures(size_t from = 0U) {
        const std::vector<Seen> seen = cluster.seen();
        size_t n = 0U;
        for (size_t i = from; i < seen.size(); ++i) {
            n += seen[i].method == 0x0003U && seen[i].body.size() > 22U && seen[i].body[8] == 0x0BU ? 1U : 0U;
        }
        return n;
    }
    /// The arrow on the cluster has the map beside it, by its last description. None, as for a moment between two
    /// pictures, does not count.
    bool mapShown() {
        const std::vector<Seen> seen = cluster.seen();
        uint32_t id = 0U;
        for (size_t i = 0; i < seen.size(); ++i) {
            if (isDescription(seen[i].method, seen[i].body)) {
                const uint32_t named = readBE32(&seen[i].body[42]);
                id = named == 0xFFFFFFFFU ? id : named;
            }
        }
        return (id & 0xFFFFFFFEU) == 0x03000000U;
    }
    int direction() {
        const std::vector<Seen> seen = cluster.seen();
        for (size_t i = seen.size(); i-- > 0U;) {
            if (isDescription(seen[i].method, seen[i].body)) return seen[i].body[33];
        }
        return -1;
    }

private:
    Rig(const Rig&);
    Rig& operator=(const Rig&);
};

template <typename Fn>
bool eventually(Fn done, double seconds) {
    const double end = kombitest::secondsNow() + seconds;
    while (!done()) {
        if (kombitest::secondsNow() > end) return false;
        usleep(20000);
    }
    return true;
}

/// Each picture went ahead under the ids not shown; only then did the old one go and the new one come.
void checkMapOrder(const std::vector<Seen>& seen) {
    uint32_t sent = 0U, named = 0U;
    bool gone = true;  // no picture is shown
    size_t shown = 0U;
    for (size_t i = 0; i < seen.size(); ++i) {
        const Bytes& b = seen[i].body;
        if (seen[i].method == 0x0003U && b.size() > 22U && b[8] == 0x0BU) {
            sent = readBE32(&b[4]) & 0xFFU;
            CHECK(shown == 0U || sent != named);
        } else if (isDescription(seen[i].method, b)) {
            const uint32_t id = readBE32(&b[42]);
            gone = (id & 0xFFFFFFFEU) != 0x03000000U || !gone;
            if ((id & 0xFFFFFFFEU) == 0x03000000U) {
                CHECK(!gone);  // the one before was taken out
                named = id & 0xFFU;
                CHECK_EQ(sent, named);
                ++shown;
                gone = false;
            }
        }
    }
    CHECK(shown >= 2U);
}

}  // namespace

TEST_CASE(theMapStandsBesideTheArrow) {
    Rig rig;
    rig.config.map.stale_s = 1.0;
    REQUIRE(rig.start());
    usleep(700000);
    CHECK(!rig.map.wanted());  // no arrow, no map
    CHECK_EQ(static_cast<size_t>(0), rig.cluster.count());

    const double began = kombitest::secondsNow();
    rig.turn(iap2::kKombiDirLeft, "250", "m");
    CHECK(eventually([&rig]() { return rig.pictures() >= 10U; }, 20.0));  // slower on a busy computer
    const size_t pictures = rig.pictures();
    CHECK(pictures <= 2.0 + 3.25 * (kombitest::secondsNow() - began));  // about three a second, not all ten
    CHECK(rig.map.wanted());
    CHECK(plat::pathExists(rig.config.map.up_file));
    checkMapOrder(rig.cluster.seen());
    CHECK(rig.mapShown());
    CHECK_EQ(static_cast<int>(kombi::kLeft), rig.direction());

    // The next turn: the arrow's graph, then the map beside it again.
    size_t from = rig.cluster.count();
    rig.turn(iap2::kKombiDirRight, "150", "m", "MAIN ST");
    CHECK(eventually([&rig, from]() { return rig.pictures(from) >= 3U; }, 5.0));
    CHECK_EQ(static_cast<int>(kombi::kRight), rig.direction());
    CHECK(rig.mapShown());

    // The phone's stream ends: the arrow alone, until it is back.
    rig.map.there = false;
    CHECK(eventually([&rig]() { return !rig.mapShown(); }, 3.0));
    CHECK_EQ(static_cast<int>(kombi::kRight), rig.direction());
    rig.map.there = true;
    CHECK(eventually([&rig]() { return rig.mapShown(); }, 3.0));

    // The guidance ends: no map, and the end is a clean one.
    rig.hud->onSessionEnded();
    CHECK(eventually([&rig]() { return !rig.map.wanted() && !plat::pathExists(rig.config.map.up_file); }, 5.0));
    usleep(500000);
    from = rig.cluster.count();
    usleep(700000);
    CHECK_EQ(from, rig.cluster.count());
}

TEST_CASE(theMapIsOffUntilSwitchedOn) {
    Rig rig;
    plat::removeFile(rig.config.map.on_file);
    REQUIRE(rig.start());
    rig.turn(iap2::kKombiDirLeft, "9", "km");
    usleep(1500000);
    CHECK_EQ(static_cast<size_t>(0), rig.cluster.count());  // the arrow waits for its mile, as without a map
    rig.turn(iap2::kKombiDirLeft, "250", "m");
    usleep(2000000);
    CHECK_EQ(static_cast<int>(kombi::kLeft), rig.direction());
    CHECK_EQ(static_cast<size_t>(0), rig.pictures());
    CHECK(!rig.map.wanted());
}

TEST_CASE(nearATurnOnly) {
    Rig rig;
    REQUIRE(rig.start());
    rig.turn(iap2::kKombiDirLeft, "800", "m");
    usleep(1500000);
    CHECK_EQ(static_cast<int>(kombi::kLeft), rig.direction());
    CHECK(!rig.map.wanted());  // nothing is decoded that far away
    CHECK_EQ(static_cast<size_t>(0), rig.pictures());
    rig.turn(iap2::kKombiDirLeft, "300", "m");
    CHECK(eventually([&rig]() { return rig.mapShown(); }, 3.0));
    rig.turn(iap2::kKombiDirLeft, "350", "m");  // jitter
    usleep(800000);
    CHECK(rig.mapShown());
    rig.turn(iap2::kKombiDirRight, "900", "m", "MAIN ST");  // the next turn is far
    CHECK(eventually([&rig]() { return !rig.mapShown() && !rig.map.wanted(); }, 3.0));
    CHECK_EQ(static_cast<int>(kombi::kRight), rig.direction());
}

TEST_CASE(aMapWithoutNewPicturesGoes) {
    Rig rig;
    rig.config.map.stale_s = 1.5;
    REQUIRE(rig.start());
    rig.turn(iap2::kKombiDirLeft, "250", "m");
    CHECK(eventually([&rig]() { return rig.mapShown(); }, 4.0));
    rig.map.frozen = true;
    CHECK(eventually([&rig]() { return !rig.mapShown(); }, 4.0));
    rig.map.frozen = false;
    CHECK(eventually([&rig]() { return rig.mapShown(); }, 4.0));
}

// Three times everything ended without a word while the map had just come up: a crash, or the head unit's restart.
TEST_CASE(theMapStaysOffAfterBadEnds) {
    Rig rig;
    const uint8_t three = '3';
    plat::writeFileAtomic(rig.config.map.up_file, &three, 1U);
    REQUIRE(rig.start());
    rig.turn(iap2::kKombiDirLeft, "250", "m");
    usleep(2000000);
    CHECK_EQ(static_cast<int>(kombi::kLeft), rig.direction());  // the arrow is there
    CHECK_EQ(static_cast<size_t>(0), rig.pictures());
    CHECK(!rig.map.wanted());
    rig.hud->stop();
    CHECK_EQ(3, plat::clusterMapBadEnds(rig.config.map.up_file));  // the menu's switch wipes it out, nothing else
}

// Up for a while, it is not the map's fault when everything ends without a word: the driver turned the ignition off.
TEST_CASE(aMapThatStoodForAWhileIsNotBlamed) {
    Rig rig;
    rig.config.map.proven_s = 1.0;
    REQUIRE(rig.start());
    rig.turn(iap2::kKombiDirLeft, "250", "m");
    CHECK(eventually([&rig]() { return plat::pathExists(rig.config.map.up_file); }, 4.0));
    CHECK(eventually([&rig]() { return !plat::pathExists(rig.config.map.up_file); }, 4.0));
    CHECK(rig.mapShown());
}

// What the cluster does not take costs the map, not the arrow.
TEST_CASE(aRefusedMapLeavesTheArrow) {
    Rig rig;
    rig.config.map.retry_s = 0.3;
    rig.cluster.refuseModel(0x0003U, 0x0BU);
    REQUIRE(rig.start());
    rig.turn(iap2::kKombiDirLeft, "250", "m");
    CHECK(eventually([&rig]() { return rig.pictures() == 3U; }, 5.0));
    usleep(1000000);
    CHECK_EQ(static_cast<size_t>(3), rig.pictures());  // not again in this session
    CHECK(!rig.mapShown() && !rig.map.wanted());
    size_t from = rig.cluster.count();
    rig.turn(iap2::kKombiDirLeft, "200", "m");
    CHECK(rig.cluster.waitFor(from + 1U, 2.0));  // the distance goes on
    usleep(300000);
    CHECK_EQ(from + 1U, rig.cluster.count());
    rig.cluster.refuseModel(0U, 0U);
    rig.hud->onSessionEnded();
    usleep(500000);
    rig.turn(iap2::kKombiDirLeft, "200", "m");
    CHECK(eventually([&rig]() { return rig.mapShown(); }, 5.0));
}

// The cluster started anew while the car stands at a light: no value of the phone's changes, and the next picture is what
// finds out.
TEST_CASE(theMapComesBackAfterTheClusterStartedAnew) {
    Rig rig;
    rig.config.map.retry_s = 1.0;
    Bytes handle;
    kombi::appendBE32(handle, 0xC8U);
    kombi::appendBE32(handle, 0U);
    rig.cluster.loseInstance();
    rig.cluster.answerCreate(0U, handle);
    REQUIRE(rig.start());
    rig.turn(iap2::kKombiDirLeft, "250", "m");
    CHECK(eventually([&rig]() { return rig.mapShown(); }, 5.0));
    rig.cluster.loseInstance();
    rig.cluster.hangUpAll();
    const size_t from = rig.cluster.count();
    CHECK(eventually([&rig, from]() { return rig.pictures(from + 97U) >= 2U; }, 8.0));
    CHECK(rig.mapShown());
}

int main() { return test_support::runAll("test_cluster_map_view"); }
