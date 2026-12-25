// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_offer.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// The cluster's SOME/IP-SD offers of the route-guidance service: reading them, and the read-only copy they come from.
#include "carplay/platform/kombi_offer.hpp"

#ifdef __linux__
#include <arpa/inet.h>
#include <errno.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <string.h>

#include <vector>

#include "carplay/platform/evo_touch.hpp"  // parseIpv4Udp()
#include "carplay/platform/kombi_someip.hpp"

namespace carplay {
namespace platform {
namespace kombi {

namespace {

const uint16_t kSdService = 0xFFFF;  // SOME/IP-SD: message id 0xFFFF8100
const uint16_t kSdMethod = 0x8100;
const uint8_t kOfferEntry = 0x01;    // OfferService, a stop offer when its TTL is 0 (0x00 is FindService)
const uint8_t kIpv4Endpoint = 0x04;  // option: length 9, reserved, IPv4 address, reserved, L4 protocol, port
const uint8_t kTcp = 0x06;
const size_t kEntrySize = 16;

uint16_t be16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

// One SD message's body (after the 16-byte SOME/IP header). news keeps its value when nothing is said.
void readSd(const uint8_t* b, size_t n, uint32_t cluster, OfferNews* news, uint16_t* port) {
    // flags, reserved[3], entries length, entries, options length, options
    if (n < 12) {
        return;
    }
    const size_t entriesSize = readBE32(b + 4);
    if (entriesSize > n - 12) {
        return;
    }
    const uint8_t* entries = b + 8;
    const size_t optionsSize = readBE32(entries + entriesSize);
    if (optionsSize > n - 12 - entriesSize) {
        return;
    }
    const uint8_t* options = entries + entriesSize + 4;
    std::vector<size_t> at;  // where each option starts, by its index
    for (size_t o = 0; o + 3 <= optionsSize;) {
        const size_t length = be16(options + o);  // what follows the type byte
        if (length > optionsSize - o - 3) {
            break;
        }
        at.push_back(o);
        o += 3 + length;
    }
    for (size_t e = 0; e + kEntrySize <= entriesSize; e += kEntrySize) {
        const uint8_t* q = entries + e;
        if (q[0] != kOfferEntry || be16(q + 4) != kGuidanceService) {
            continue;
        }
        if ((readBE32(q + 8) & 0xFFFFFF) == 0) {
            *news = kWithdrawn;
            continue;
        }
        // Two runs of options: first index q[1] with q[3] >> 4 options, second index q[2] with q[3] & 15 options.
        const size_t runs[2][2] = {{q[1], static_cast<size_t>(q[3] >> 4)}, {q[2], static_cast<size_t>(q[3] & 15)}};
        uint16_t found = 0;
        for (int r = 0; r < 2 && !found; ++r) {
            for (size_t k = 0; k < runs[r][1] && !found; ++k) {
                const size_t index = runs[r][0] + k;
                if (index >= at.size()) {
                    break;
                }
                const uint8_t* o = options + at[index];
                if (o[2] != kIpv4Endpoint || be16(o) != 9) {
                    continue;
                }
                const uint8_t* d = o + 4;  // IPv4[4] reserved[1] protocol[1] port[2]
                if (readBE32(d) == cluster && d[5] == kTcp && be16(d + 6) != 0) {
                    found = be16(d + 6);
                }
            }
        }
        if (found) {
            *news = kOffered;
            *port = found;
        }
    }
}

}  // namespace

OfferNews readGuidanceOffer(const uint8_t* payload, size_t size, uint32_t cluster, uint16_t* port) {
    OfferNews news = kNoNews;
    uint16_t offered = 0;
    // One datagram may carry several SOME/IP messages; a message cut short ends the reading.
    while (payload && size >= kHeaderSize) {
        const Header h = decodeHeader(payload);
        if (h.length < 8 || h.length > size - 8) {
            break;
        }
        const size_t total = 8 + static_cast<size_t>(h.length);
        if (h.service == kSdService && h.method == kSdMethod && payload[12] == 1) {
            readSd(payload + kHeaderSize, total - kHeaderSize, cluster, &news, &offered);
        }
        payload += total;
        size -= total;
    }
    if (news == kOffered && port) {
        *port = offered;
    }
    return news;
}

#ifdef __linux__

namespace {
// A Wi-Fi interface by its name: the cluster is never behind one.
bool isWifiInterface(const char* name) {
    return strncmp(name, "wlan", 4) == 0 || strncmp(name, "p2p", 3) == 0;
}
}  // namespace

OfferTap::OfferTap(const std::string& clusterAddress) : cluster_(0), fd_(-1), port_(0) {
    struct in_addr a;
    if (inet_pton(AF_INET, clusterAddress.c_str(), &a) == 1) {
        cluster_ = ntohl(a.s_addr);
    }
}

OfferTap::~OfferTap() {
    if (fd_ >= 0) {
        close(fd_);
    }
}

bool OfferTap::open() {
    if (fd_ >= 0) {
        return true;
    }
    if (!cluster_) {
        why_ = "the cluster's address is not IPv4";
        return false;
    }
    fd_ = socket(PF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(ETH_P_IP));
    if (fd_ < 0) {
        why_ = std::string("AF_PACKET: ") + strerror(errno);
        return false;
    }
    // IPv4/UDP from the cluster, not a fragment, destination port 30490 (offsets from the network header).
    struct sock_filter code[] = {
        {BPF_LD | BPF_B | BPF_ABS, 0, 0, 9},
        {BPF_JMP | BPF_JEQ | BPF_K, 0, 8, 17},
        {BPF_LD | BPF_W | BPF_ABS, 0, 0, 12},
        {BPF_JMP | BPF_JEQ | BPF_K, 0, 6, cluster_},
        {BPF_LD | BPF_H | BPF_ABS, 0, 0, 6},
        {BPF_JMP | BPF_JSET | BPF_K, 4, 0, 0x3fff},
        {BPF_LDX | BPF_B | BPF_MSH, 0, 0, 0},
        {BPF_LD | BPF_H | BPF_IND, 0, 0, 2},
        {BPF_JMP | BPF_JEQ | BPF_K, 0, 1, kSdPort},
        {BPF_RET | BPF_K, 0, 0, 0xffff},
        {BPF_RET | BPF_K, 0, 0, 0},
    };
    struct sock_fprog prog;
    prog.len = static_cast<unsigned short>(sizeof(code) / sizeof(code[0]));
    prog.filter = code;
    if (setsockopt(fd_, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog)) != 0) {
        why_ = std::string("BPF filter: ") + strerror(errno);
        close(fd_);
        fd_ = -1;
        return false;
    }
    // Packets queued before the filter was attached are checked again by readQueued(); drop them anyway.
    uint8_t junk[64];
    while (recv(fd_, junk, sizeof(junk), MSG_DONTWAIT) > 0) {
    }
    why_.clear();
    return true;
}

uint16_t OfferTap::offeredPort(int waitMs) {
    if (fd_ < 0) {
        return port_;
    }
    struct pollfd p;
    p.fd = fd_;
    p.events = POLLIN;
    p.revents = 0;
    if (poll(&p, 1, waitMs > 0 ? waitMs : 0) > 0 && (p.revents & POLLIN)) {
        readQueued();
    }
    return port_;
}

// Reads every queued datagram: the latest offer or stop offer decides.
void OfferTap::readQueued() {
    uint8_t buf[2048];
    for (;;) {
        struct sockaddr_ll from;
        socklen_t size = sizeof(from);
        const ssize_t got =
            recvfrom(fd_, buf, sizeof(buf), MSG_DONTWAIT, reinterpret_cast<struct sockaddr*>(&from), &size);
        if (got <= 0) {
            return;
        }
        if (from.sll_pkttype == PACKET_OUTGOING) {
            continue;
        }
        char name[IF_NAMESIZE];
        if (!if_indextoname(static_cast<unsigned>(from.sll_ifindex), name) || isWifiInterface(name)) {
            continue;
        }
        UdpView u;
        if (!parseIpv4Udp(buf, static_cast<size_t>(got), u) || u.src != cluster_ || u.dport != kSdPort) {
            continue;
        }
        uint16_t port = 0;
        switch (readGuidanceOffer(u.data, u.len, cluster_, &port)) {
            case kOffered:
                port_ = port;
                break;
            case kWithdrawn:
                port_ = 0;
                break;
            case kNoNews:
                break;
        }
    }
}

#else  // !__linux__

OfferTap::OfferTap(const std::string&) : cluster_(0), fd_(-1), port_(0), why_("Linux only") {}
OfferTap::~OfferTap() {}
bool OfferTap::open() {
    return false;
}
uint16_t OfferTap::offeredPort(int) {
    return 0;
}
void OfferTap::readQueued() {}

#endif

}  // namespace kombi
}  // namespace platform
}  // namespace carplay
