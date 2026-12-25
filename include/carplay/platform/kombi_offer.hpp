// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_offer.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Where the cluster's route-guidance service listens, as the cluster announces it (SOME/IP service discovery).

// The head unit has no cluster port written anywhere: its programs learn it from the cluster's SOME/IP-SD offers
// (sd-daemon, libSomeIP). The G20's cluster offers service 0xB006 instance 1 on TCP 160.48.199.96:30502 (car capture,
// 03/11); an F44's serves on 32502 (#305). The arrows read the same offers, never send any SD message, and never take
// UDP 30490 from sd-daemon: a read-only AF_PACKET copy of the datagrams the cluster sends to port 30490, as the touch
// copy does for 30567.
//
// An offer counts only from the cluster's address, on a wired interface (never the car's Wi-Fi), arriving at the head
// unit (not one it sends), with a TCP IPv4 endpoint at that same address. A stop offer forgets the port.
#ifndef CARPLAY_PLATFORM_KOMBI_OFFER_HPP
#define CARPLAY_PLATFORM_KOMBI_OFFER_HPP

#include <stddef.h>
#include <stdint.h>

#include <string>

namespace carplay {
namespace platform {
namespace kombi {

const uint16_t kSdPort = 30490;  // SOME/IP service discovery, the cluster's offers come from and to it

// What one SD datagram says about the guidance service, no I/O.
enum OfferNews {
    kNoNews,     // nothing about it (another service, a find, a malformed or cut message)
    kOffered,    // offered at a TCP endpoint of the cluster: *port
    kWithdrawn,  // stop offer
};
// payload: the UDP payload (one or more SOME/IP messages); cluster: the cluster's IPv4 address, host order.
// The last entry about the guidance service decides.
OfferNews readGuidanceOffer(const uint8_t* payload, size_t size, uint32_t cluster, uint16_t* port);

// The port the cluster last offered the guidance service on, 0 while none is known.
class OfferSource {
public:
    virtual ~OfferSource() {}
    // Reads what came in, waiting up to waitMs for a first datagram; never longer.
    virtual uint16_t offeredPort(int waitMs) = 0;
    // Why no offer can be read at all, empty when the offers are read.
    virtual std::string unreadable() const = 0;
};

// The car's: the AF_PACKET copy. open() once; the worker thread alone calls offeredPort().
class OfferTap : public OfferSource {
public:
    explicit OfferTap(const std::string& clusterAddress = "160.48.199.96");
    virtual ~OfferTap();
    // False when the copy cannot be read (unreadable() says why); offeredPort() then stays 0.
    bool open();
    virtual uint16_t offeredPort(int waitMs);
    virtual std::string unreadable() const { return why_; }

private:
    void readQueued();

    uint32_t cluster_;  // host order, 0 when the address is not IPv4
    int fd_;
    uint16_t port_;
    std::string why_;
};

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
