// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 tests/test_kombi_offer.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Tests platform/kombi_offer.cpp: the cluster's SOME/IP-SD offers of its guidance service, and their read-only copy.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "carplay/platform/kombi_offer.hpp"
#include "carplay/platform/kombi_someip.hpp"
#include "test_support.hpp"

namespace {

using namespace carplay::platform::kombi;

const uint32_t kKombi = 0xA030C760;     // 160.48.199.96, the cluster
const uint32_t kHeadUnit = 0xA030C777;  // 160.48.199.119
const uint8_t kTcpProto = 6, kUdpProto = 17;

void put16(Bytes& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v));
}

// An IPv4 endpoint option (type 0x04, length 9): address, L4 protocol, port.
Bytes endpoint(uint32_t ip, uint8_t proto, uint16_t port, uint8_t type = 0x04) {
    Bytes o;
    put16(o, 9);
    o.push_back(type);
    o.push_back(0);
    appendBE32(o, ip);
    o.push_back(0);
    o.push_back(proto);
    put16(o, port);
    return o;
}

// A service entry: type (1 offer, 0 find), two option runs, service, instance, major, TTL (3 bytes), minor.
Bytes entry(uint8_t type, uint8_t first, uint8_t count1, uint8_t second, uint8_t count2, uint16_t service,
            uint32_t ttl = 3) {
    Bytes e;
    e.push_back(type);
    e.push_back(first);
    e.push_back(second);
    e.push_back(static_cast<uint8_t>((count1 << 4) | count2));
    put16(e, service);
    put16(e, 0x0001);                              // instance
    appendBE32(e, (1u << 24) | (ttl & 0xFFFFFF));  // major 1, TTL
    appendBE32(e, 4);                              // minor
    return e;
}

typedef std::vector<Bytes> List;
List list(const Bytes& a) { return List(1, a); }
List list(const Bytes& a, const Bytes& b) {
    List l(1, a);
    l.push_back(b);
    return l;
}
List operator+(List l, const Bytes& more) {
    l.push_back(more);
    return l;
}

// One SD message: SOME/IP header (0xFFFF8100, notification), flags, entries, options.
Bytes sd(const std::vector<Bytes>& entries, const std::vector<Bytes>& options, uint8_t protocol = 1) {
    Bytes body;
    body.push_back(0xC0);
    body.insert(body.end(), 3, 0);
    Bytes e, o;
    for (size_t i = 0; i < entries.size(); ++i) {
        e.insert(e.end(), entries[i].begin(), entries[i].end());
    }
    for (size_t i = 0; i < options.size(); ++i) {
        o.insert(o.end(), options[i].begin(), options[i].end());
    }
    appendBE32(body, static_cast<uint32_t>(e.size()));
    body.insert(body.end(), e.begin(), e.end());
    appendBE32(body, static_cast<uint32_t>(o.size()));
    body.insert(body.end(), o.begin(), o.end());
    Bytes m;
    put16(m, 0xFFFF);
    put16(m, 0x8100);
    appendBE32(m, static_cast<uint32_t>(8 + body.size()));
    put16(m, 0x0000);  // client
    put16(m, 0x0001);  // session
    m.push_back(protocol);
    m.push_back(1);     // interface version
    m.push_back(0x02);  // notification
    m.push_back(0x00);
    m.insert(m.end(), body.begin(), body.end());
    return m;
}

OfferNews read(const Bytes& b, uint16_t* port, uint32_t cluster = kKombi) {
    *port = 0;
    return readGuidanceOffer(b.empty() ? NULL : &b[0], b.size(), cluster, port);
}

// The G20's offer as captured on the car (03/11): service 0xB006 instance 1, version 1.4, TCP 160.48.199.96:30502.
Bytes g20Offer() {
    return sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService)), list(endpoint(kKombi, kTcpProto, 30502)));
}

// The F44's ports from its head unit's connections (#305, 32501-32503, UDP 30504), laid out as several offers: the
// guidance service's run holds a UDP endpoint before its TCP one.
Bytes f44Offers() {
    return sd(list(entry(0x01, 0, 1, 0, 0, 0xB004), entry(0x01, 1, 2, 0, 0, kGuidanceService)) +
                  entry(0x01, 3, 1, 0, 0, 0xB00A),
              list(endpoint(kKombi, kTcpProto, 32501), endpoint(kKombi, kUdpProto, 30504)) +
                  endpoint(kKombi, kTcpProto, 32502) + endpoint(kKombi, kTcpProto, 32503));
}

TEST_CASE(offersAreRead) {
    uint16_t port;
    CHECK(read(g20Offer(), &port) == kOffered && port == 30502);
    CHECK(read(f44Offers(), &port) == kOffered && port == 32502);
    // The endpoint in the entry's second run.
    CHECK(read(sd(list(entry(0x01, 0, 0, 1, 1, kGuidanceService)),
                  list(endpoint(kKombi, kUdpProto, 30504), endpoint(kKombi, kTcpProto, 32502))),
               &port) == kOffered &&
          port == 32502);
    // A stop offer forgets; the last entry about the service decides.
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService, 0)), list(endpoint(kKombi, kTcpProto, 30502))), &port) ==
          kWithdrawn);
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService), entry(0x01, 0, 1, 0, 0, kGuidanceService, 0)),
                  list(endpoint(kKombi, kTcpProto, 30502))),
               &port) == kWithdrawn);
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService, 0), entry(0x01, 0, 1, 0, 0, kGuidanceService)),
                  list(endpoint(kKombi, kTcpProto, 30502))),
               &port) == kOffered &&
          port == 30502);
    // Two messages in one datagram: the SD message after another one.
    Bytes two;
    put16(two, 0xFFFF);
    put16(two, 0x8000);  // a magic cookie
    appendBE32(two, 8);
    appendBE32(two, 0xDEADBEEF);
    two.push_back(1);
    two.push_back(1);
    two.push_back(0x01);
    two.push_back(0x00);
    const Bytes g20 = g20Offer();
    two.insert(two.end(), g20.begin(), g20.end());
    CHECK(read(two, &port) == kOffered && port == 30502);
}

// What is never taken for the guidance service's port.
TEST_CASE(otherMessagesAreNotOffers) {
    uint16_t port;
    const Bytes tcp = endpoint(kKombi, kTcpProto, 32502);
    CHECK(read(sd(list(entry(0x00, 0, 1, 0, 0, kGuidanceService)), list(tcp)), &port) == kNoNews);  // a find
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, 0xB004)), list(tcp)), &port) == kNoNews);            // another service
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService)), list(endpoint(kHeadUnit, kTcpProto, 32502))), &port) ==
          kNoNews);  // an endpoint at another address
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService)), list(endpoint(kKombi, kUdpProto, 32502))), &port) ==
          kNoNews);  // UDP only
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService)), list(endpoint(kKombi, kTcpProto, 32502, 0x14))), &port) ==
          kNoNews);  // a multicast option
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService)), list(endpoint(kKombi, kTcpProto, 0))), &port) == kNoNews);
    CHECK(read(sd(list(entry(0x01, 5, 1, 0, 0, kGuidanceService)), list(tcp)), &port) == kNoNews);     // no option 5
    CHECK(read(sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService)), list(tcp), 2), &port) == kNoNews);  // protocol version 2
    CHECK(read(g20Offer(), &port, kHeadUnit) == kNoNews);  // another cluster address
    CHECK(read(Bytes(), &port) == kNoNews);
}

// Cut or damaged datagrams are read without going past their end (the sanitizer build checks it).
TEST_CASE(damagedDatagramsAreSafe) {
    uint16_t port;
    const Bytes whole = f44Offers();
    for (size_t n = 0; n < whole.size(); ++n) {
        const Bytes cut(whole.begin(), whole.begin() + static_cast<long>(n));
        CHECK(read(cut, &port) == kNoNews);
    }
    // The entries' length, the options' length, an option's length: each too long.
    const size_t entriesLength = 16 + 4, optionsLength = 16 + 8 + 3 * 16;
    const size_t fields[] = {entriesLength, optionsLength, optionsLength + 4};
    for (size_t f = 0; f < sizeof(fields) / sizeof(fields[0]); ++f) {
        Bytes b = whole;
        b[fields[f]] = 0x7F;
        read(b, &port);
    }
    uint32_t seed = 12345;
    for (int i = 0; i < 20000; ++i) {
        Bytes b = whole;
        for (int k = 0; k < 3; ++k) {
            seed = seed * 1103515245u + 12345u;
            b[(seed >> 8) % b.size()] = static_cast<uint8_t>(seed >> 24);
        }
        if (read(b, &port) == kOffered) {
            CHECK(port != 0);
        }
    }
}

// The copy as a user (no AF_PACKET) says why and offers nothing. As root, over the loopback: datagrams to UDP 30490
// from the cluster's address are read, others are not.
TEST_CASE(offerTapReadsTheCopy) {
    if (geteuid() != 0) {
        OfferTap t("127.0.0.1");
        CHECK(!t.open() && !t.unreadable().empty() && t.offeredPort(0) == 0);
        puts("offer tap: live part skipped (root required for AF_PACKET)");
        return;
    }
    const uint32_t loopback = 0x7F000001;
    OfferTap t("127.0.0.1");
    REQUIRE(t.open());
    CHECK(t.unreadable().empty() && t.offeredPort(0) == 0);
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    REQUIRE(s >= 0);
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(loopback);
    const auto sendTo = [&](uint16_t port, const Bytes& b) {
        to.sin_port = htons(port);
        CHECK(sendto(s, &b[0], b.size(), 0, reinterpret_cast<struct sockaddr*>(&to), sizeof(to)) ==
              static_cast<ssize_t>(b.size()));
    };
    const Bytes offer = sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService)), list(endpoint(loopback, kTcpProto, 32502)));
    sendTo(30491, offer);  // not the SD port
    CHECK(t.offeredPort(300) == 0);
    sendTo(kSdPort, offer);
    CHECK(t.offeredPort(1000) == 32502);
    sendTo(kSdPort, sd(list(entry(0x01, 0, 1, 0, 0, kGuidanceService, 0)), list(endpoint(loopback, kTcpProto, 32502))));
    for (int i = 0; i < 10 && t.offeredPort(100) != 0; ++i) {
    }
    CHECK(t.offeredPort(0) == 0);
    close(s);
}

}  // namespace

int main() { return test_support::runAll("test_kombi_offer"); }
