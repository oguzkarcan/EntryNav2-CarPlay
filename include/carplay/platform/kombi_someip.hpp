// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_someip.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// SOME/IP framing of the cluster's route-guidance service (BMW.IC.Guidance, service 0xB006). No I/O.

// A request is a 16-byte header and a body: service, method, length (8 + body), client, session, protocol version 1,
// interface version 1, message type, return code; all fields big-endian. The cluster answers each request with a
// RESPONSE (0x80) of the same method, client and session, return code E_OK (0) when it took it. Between answers it
// may send magic cookies (message id 0xFFFF8000), about every 10 s.
#ifndef CARPLAY_PLATFORM_KOMBI_SOMEIP_HPP
#define CARPLAY_PLATFORM_KOMBI_SOMEIP_HPP

#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace carplay {
namespace platform {
namespace kombi {

typedef std::vector<uint8_t> Bytes;

const uint16_t kGuidanceService = 0xB006;
const uint16_t kOurClient = 0x7E01;  // the head unit's own navigation uses another client id
const size_t kHeaderSize = 16;
const uint32_t kMaxLength = 4096;  // the largest length field accepted in a message from the cluster

// One request of the guidance service: its method and body; the header is added when it is sent.
struct Request {
    uint16_t method;
    Bytes body;
};

// The methods a graph or a cancel may hold. Not ric_create (0x0001), which only ClusterLink::createInstance() sends,
// nor ric_dispose (0x0007), never sent: BMW's instance is the navigation's, and the service's own is left for its next
// run.
bool isAllowedMethod(uint16_t method);

// The request as sent: header (REQUEST, E_OK, our client id) then body.
Bytes encodeRequest(uint16_t method, const Bytes& body, uint16_t session);

// The fields of a received header that the client checks.
struct Header {
    uint16_t service;
    uint16_t method;
    uint32_t length;  // of what follows the length field: 8 + body
    uint16_t client;
    uint16_t session;
    uint8_t type;
    uint8_t code;
};
Header decodeHeader(const uint8_t* header);
bool isMagicCookie(const Header& h);
// The cluster took the request: a RESPONSE to it with E_OK.
bool acknowledges(const Header& reply, uint16_t method, uint16_t session);

// The cluster knows no guidance instance of the request's handle (E_INVALID_HANDLE). An F40 without BMW's navigation
// says it with an ERROR (0x81) message and no body.
bool refusesHandle(const Header& reply, uint16_t method, uint16_t session);

// The guidance instance. Every request carries the handle the cluster gives in its answer to ric_create, which BMW's
// navigation sends once; without that navigation nobody does. Tested on PC only: no ric_create was ever captured, its
// bytes are deduced from the interface's description and from the navigation's own calls.
const uint16_t kCreateMethod = 0x0001;
// Its body, what the navigation says of itself: the application's id, its name, its vendor, then the version 3, 3, 1.
// A string is its length (u32, counting what follows), the byte-order mark, UTF-16BE characters and a 2-byte
// terminator, as the road names of the captured graph; nothing is padded.
Bytes createBody();

// The answer's body: the handle, then a list of what the instance may hold per model type (a u32 length in bytes, then
// entries of a u32 length, a u32 tag and that many bytes). Only the handle is used.
struct Instance {
    uint32_t handle;
    int configurations;  // entries of the list; -1: its lengths don't add up
};
// False when there is no handle: fewer than four bytes, or 0.
bool readInstance(const uint8_t* body, size_t size, Instance& out);

// Big-endian fields.
uint32_t readBE32(const uint8_t* p);
void writeBE32(uint8_t* p, uint32_t value);
void appendBE32(Bytes& b, uint32_t value);

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
