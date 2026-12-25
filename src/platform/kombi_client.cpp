// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_client.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// TCP client of the cluster's route-guidance service: the shared connection, the cancel, the emergency cancel.
#include "carplay/platform/kombi_client.hpp"

#ifndef _WIN32

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {
namespace kombi {

namespace {

const int kMaxCookies = 4;                // skipped while waiting for one answer
const int64_t kEmergencyMs = 2000;        // for the whole cancel from a fatal signal
const uint16_t kCancelSession = 400;      // first session number of the cancel
const uint16_t kFallbackSession = 500;    // of its guidance-state-0 fallback
const uint16_t kEmergencySession = 700;   // of the cancel from a fatal signal
const uint32_t kMaxCreateLength = 65536;  // the length field of the answer that lists what an instance may hold
const size_t kShownBytes = 64;            // of that answer in the log: a line holds 511 characters
const int kClosed = -1;                   // readExactly(), readMessage(): the cluster closed the connection
const int kBadLength = -2;                // readMessage(): a length field out of bounds
const int kInterrupted = -3;              // a wait: the interrupt descriptor is readable

void explain(std::string* why, const char* what, int err = 0) {
    if (!why) {
        return;
    }
    char text[160];
    if (err == kInterrupted) {
        snprintf(text, sizeof(text), "%s (interrupted)", what);
    } else if (err > 0) {
        snprintf(text, sizeof(text), "%s (%s)", what, strerror(err));
    } else {
        snprintf(text, sizeof(text), "%s", what);
    }
    *why = text;
}

// Milliseconds from now until untilMs, for poll().
int msUntil(int64_t untilMs) {
    const int64_t left = untilMs - monotonicMillis();
    return left <= 0 ? 0 : left > 60000 ? 60000 : static_cast<int>(left);
}

bool readable(int fd) {
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    return poll(&p, 1, 0) > 0;
}

// The cancel a fatal-signal handler sends: its requests, encoded beforehand, and the cluster's address.
struct Emergency {
    uint8_t bytes[2048];
    size_t sizes[8];
    size_t count;
    struct sockaddr_in to;
};
Emergency g_emergency;
volatile int g_emergencyArmed = 0;
volatile int g_emergencyBegun = 0;  // no link sends any more

// ---- async-signal-safe: system calls only, no allocation ----

int64_t signalSafeMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool emergencyWait(int fd, short events, int64_t until) {
    for (;;) {
        const int64_t left = until - signalSafeMs();
        if (left <= 0) {
            return false;
        }
        struct pollfd p;
        p.fd = fd;
        p.events = events;
        p.revents = 0;
        const int ready = poll(&p, 1, static_cast<int>(left));
        if (ready > 0) {
            return true;
        }
        if (ready == 0 || errno != EINTR) {
            return false;
        }
    }
}

bool emergencyRead(int fd, uint8_t* p, size_t n, int64_t until) {
    while (n) {
        const ssize_t got = recv(fd, p, n, MSG_DONTWAIT);
        if (got > 0) {
            p += got;
            n -= static_cast<size_t>(got);
        } else if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            return false;
        } else if (!emergencyWait(fd, POLLIN, until)) {
            return false;
        }
    }
    return true;
}

bool emergencyWrite(int fd, const uint8_t* p, size_t n, int64_t until) {
    while (n) {
        const ssize_t put = send(fd, p, n, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (put >= 0) {
            p += put;
            n -= static_cast<size_t>(put);
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return false;
        } else if (!emergencyWait(fd, POLLOUT, until)) {
            return false;
        }
    }
    return true;
}

// The answer to one emergency request, whatever it says: false when the connection failed. After four magic cookies
// the fifth counts as the answer.
bool skipAnswer(int fd, int64_t until) {
    for (int cookies = 0;;) {
        uint8_t header[kHeaderSize];
        if (!emergencyRead(fd, header, sizeof(header), until)) {
            return false;
        }
        const uint32_t length = readBE32(header + 4);
        if (length < 8 || length > kMaxLength) {
            return false;
        }
        uint8_t chunk[64];
        for (size_t left = length - 8; left;) {
            const size_t n = left < sizeof(chunk) ? left : sizeof(chunk);
            if (!emergencyRead(fd, chunk, n, until)) {
                return false;
            }
            left -= n;
        }
        if (!isMagicCookie(decodeHeader(header)) || ++cookies > kMaxCookies) {
            return true;
        }
    }
}

}  // namespace

ClusterLink::ClusterLink(const std::string& address, uint16_t port, int timeoutMs)
    : address_(address),
      port_(port),
      timeoutMs_(timeoutMs),
      deadlineMs_(0),
      interruptFd_(-1),
      fd_(-1),
      session_(0),
      handleRefused_(false),
      createdHere_(false),
      creates_(0),
      acknowledged_(0U),
      refused_(0U) {}

ClusterLink::~ClusterLink() {
    disconnect();
}

void ClusterLink::setPort(uint16_t port) {
    if (port != port_) {
        disconnect();
        port_ = port;
    }
}

void ClusterLink::disconnect() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = -1;
    createdHere_ = false;
}

// When a wait that begins now ends at the latest.
int64_t ClusterLink::waitEnd() const {
    const int64_t end = monotonicMillis() + timeoutMs_;
    return deadlineMs_ > 0 && deadlineMs_ < end ? deadlineMs_ : end;
}

bool ClusterLink::interrupted() const {
    return interruptFd_ >= 0 && readable(interruptFd_);
}

// 0 when the socket is ready, else kInterrupted, ETIMEDOUT or an errno value.
int ClusterLink::waitFor(int fd, short events, int64_t untilMs) const {
    for (;;) {
        struct pollfd p[2];
        p[0].fd = fd;
        p[0].events = events;
        p[0].revents = 0;
        p[1].fd = interruptFd_;  // ignored by poll() when negative
        p[1].events = POLLIN;
        p[1].revents = 0;
        const int ready = poll(p, 2, msUntil(untilMs));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return errno;
        }
        if (p[1].revents != 0) {
            return kInterrupted;
        }
        if (p[0].revents != 0) {
            return 0;
        }
        if (monotonicMillis() >= untilMs) {
            return ETIMEDOUT;
        }
    }
}

void ClusterLink::pause(double seconds) const {
    const int64_t end = monotonicMillis() + static_cast<int64_t>(seconds * 1000.0);
    while (monotonicMillis() < end) {
        struct pollfd p;
        p.fd = interruptFd_;
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, msUntil(end)) > 0) {
            return;
        }
    }
}

// 0, kClosed, kInterrupted or an errno value.
int ClusterLink::readExactly(int fd, uint8_t* p, size_t n, int64_t untilMs) const {
    while (n) {
        const ssize_t got = recv(fd, p, n, 0);
        if (got > 0) {
            p += got;
            n -= static_cast<size_t>(got);
            continue;
        }
        if (got == 0) {
            return kClosed;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return errno;
        }
        const int e = waitFor(fd, POLLIN, untilMs);
        if (e) {
            return e;
        }
    }
    return 0;
}

int ClusterLink::writeAll(int fd, const uint8_t* p, size_t n, int64_t untilMs) const {
    while (n) {
        if (g_emergencyBegun) {
            return ECANCELED;
        }
        const ssize_t put = ::send(fd, p, n, MSG_NOSIGNAL);
        if (put >= 0) {
            p += put;
            n -= static_cast<size_t>(put);
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return errno;
        }
        const int e = waitFor(fd, POLLOUT, untilMs);
        if (e) {
            return e;
        }
    }
    return 0;
}

// One message from the cluster, header and body: 0, kClosed, kBadLength, kInterrupted or an errno value.
int ClusterLink::readMessage(int fd, Bytes& message, uint32_t maxLength, int64_t untilMs) const {
    message.resize(kHeaderSize);
    const int e = readExactly(fd, &message[0], kHeaderSize, untilMs);
    if (e) {
        return e;
    }
    const uint32_t length = readBE32(&message[4]);
    if (length < 8 || length > maxLength) {
        return kBadLength;
    }
    message.resize(8 + static_cast<size_t>(length));
    return length > 8 ? readExactly(fd, &message[kHeaderSize], length - 8, untilMs) : 0;
}

// A non-blocking connection to the cluster, connected within the timeout, or -1 with errno set.
int ClusterLink::open() const {
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(port_);
    if (inet_pton(AF_INET, address_.c_str(), &to.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    if (g_emergencyBegun || interrupted()) {
        errno = ECANCELED;
        return -1;
    }
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return -1;
    }
    int err = 0;
    if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&to), sizeof(to)) < 0) {
        err = errno;
        if (err == EINPROGRESS) {
            err = waitFor(fd, POLLOUT, waitEnd());
            if (err == kInterrupted) {
                err = ECANCELED;
            } else if (err == 0) {
                socklen_t size = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size) < 0) {
                    err = errno;
                }
            }
        }
    }
    if (err) {
        ::close(fd);
        errno = err;
        return -1;
    }
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

bool ClusterLink::connect(std::string* why) {
    if (fd_ < 0) {
        fd_ = open();
        if (fd_ < 0) {
            explain(why, "connect failed", errno);
        }
    }
    return fd_ >= 0;
}

// One request of a graph or a cancel and its answer: see transact().
bool ClusterLink::exchange(int fd, const Request& request, uint16_t session, std::string* why, bool* refused) {
    if (!isAllowedMethod(request.method)) {
        *refused = true;
        handleRefused_ = false;
        explain(why, "method not allowed");
        return false;
    }
    Bytes answer;
    if (!transact(fd, request, session, kMaxLength, answer, why, refused)) {
        return false;
    }
    creates_ = 0;
    return true;
}

// One request and its answer, magic cookies skipped. False with *refused: the cluster answered something other than
// an acknowledgement; false alone: the connection failed.
bool ClusterLink::transact(int fd, const Request& request, uint16_t session, uint32_t maxLength, Bytes& answer,
                           std::string* why, bool* refused) {
    *refused = false;
    handleRefused_ = false;
    const int64_t until = waitEnd();
    const Bytes bytes = encodeRequest(request.method, request.body, session);
    int e = writeAll(fd, &bytes[0], bytes.size(), until);
    if (e) {
        explain(why, "send failed", e);
        return false;
    }
    Header reply = Header();
    for (int cookies = 0;; ++cookies) {
        e = readMessage(fd, answer, maxLength, until);
        if (e == kClosed) {
            explain(why, "connection closed by the cluster");
            return false;
        }
        if (e == kBadLength) {
            explain(why, "invalid SOME/IP length");
            return false;
        }
        if (e) {
            explain(why, "no reply", e);
            return false;
        }
        reply = decodeHeader(&answer[0]);
        if (!isMagicCookie(reply)) {
            break;
        }
        if (cookies >= kMaxCookies) {
            explain(why, "only magic cookies received");
            return false;
        }
    }
    if (!acknowledges(reply, request.method, session)) {
        ++refused_;
        *refused = true;
        handleRefused_ = refusesHandle(reply, request.method, session);
        if (why) {
            char text[120];
            snprintf(text, sizeof(text), "method 0x%04X: reply type 0x%02X return code 0x%02X (not a matching E_OK)",
                     request.method, reply.type, reply.code);
            *why = text;
        }
        return false;
    }
    ++acknowledged_;
    return true;
}

// Reads away what the cluster sent while we were idle. False: the connection is lost.
bool ClusterLink::readQueued(std::string* why) {
    while (readable(fd_)) {
        Bytes message;
        const int e = readMessage(fd_, message, kMaxLength, waitEnd());
        if (e) {
            explain(why, e == kClosed ? "connection closed by the cluster" : "drain failed");
            return false;
        }
    }
    return true;
}

uint16_t ClusterLink::nextSession() {
    session_ = static_cast<uint16_t>(session_ % 0xFFFE + 1);
    return session_;
}

SendOutcome ClusterLink::send(const std::vector<Request>& requests, std::string* why, size_t* failedAt) {
    bool wrote = false;  // a request went out on a connection, in this call
    handleRefused_ = false;
    for (size_t i = 0; i < requests.size(); ++i) {
        if (failedAt) {
            *failedAt = i + 1;  // until it is acknowledged
        }
        for (int attempt = 1;; ++attempt) {
            bool refused = false;
            if (connect(why) && readQueued(why)) {
                wrote = true;  // even when the write fails half-way: the cluster may have read some of it
                if (exchange(fd_, requests[i], nextSession(), why, &refused)) {
                    break;
                }
            }
            if (refused) {
                return kRefused;
            }
            disconnect();
            if (attempt == 2 || interrupted()) {
                return wrote ? kLinkDown : kUnreachable;
            }
        }
    }
    if (failedAt) {
        *failedAt = 0;
    }
    return kSent;
}

bool ClusterLink::createInstance(uint32_t* handle, std::string* said) {
    if (fd_ < 0 || createdHere_ || creates_ >= kMaxCreates) {
        *said = "no other instance asked for";
        return false;
    }
    createdHere_ = true;
    ++creates_;
    Request create;
    create.method = kCreateMethod;
    create.body = createBody();
    Bytes answer;
    std::string why;
    bool refused = false;
    const bool answered = transact(fd_, create, nextSession(), kMaxCreateLength, answer, &why, &refused);
    if (!answered && !refused) {
        disconnect();  // an answer that comes late must not pass for the next request's
        *said = "instance not created: " + why;
        return false;
    }
    const size_t size = answer.size() - kHeaderSize;
    const uint8_t* const body = &answer[0] + kHeaderSize;
    Instance made = Instance();
    const bool created = answered && readInstance(body, size, made);
    char text[120];
    if (created) {
        snprintf(text, sizeof(text), "instance created: handle 0x%X, %d configuration(s)%s", made.handle,
                 made.configurations, made.configurations < 0 ? " (list not understood)" : "");
        *handle = made.handle;
    } else {
        snprintf(text, sizeof(text), "instance %s", refused ? "refused: " : "created without a handle");
    }
    *said = text + why;
    snprintf(text, sizeof(text), ", answer of %u byte(s)%s", static_cast<unsigned>(size), size ? ": " : "");
    *said += text;
    for (size_t i = 0; i < size && i < kShownBytes; ++i) {
        snprintf(text, sizeof(text), "%02x", body[i]);
        *said += text;
    }
    return created;
}

// The requests on a connection of their own, numbered from firstSession.
bool ClusterLink::sendAll(const std::vector<Request>& requests, uint16_t firstSession, std::string* why) {
    const int fd = open();
    if (fd < 0) {
        explain(why, "connect failed", errno);
        return false;
    }
    bool ok = true;
    for (size_t i = 0; i < requests.size() && ok; ++i) {
        bool refused = false;
        ok = exchange(fd, requests[i], static_cast<uint16_t>(firstSession + i), why, &refused);
    }
    ::close(fd);
    return ok;
}

bool ClusterLink::cancel(const RouteGraph& graph, double retryForS, double pauseS, std::string* why) {
    std::vector<Request> full, fallback;
    graph.cancel(full);
    graph.cancelGuidance(fallback);
    const int64_t until = monotonicMillis() + static_cast<int64_t>(retryForS * 1000.0);
    for (;;) {
        disconnect();
        if (sendAll(full, kCancelSession, why) || sendAll(fallback, kFallbackSession, why)) {
            return true;
        }
        if (monotonicMillis() + static_cast<int64_t>(pauseS * 1000.0) > until || interrupted()) {
            return false;
        }
        pause(pauseS);
        if (interrupted()) {
            return false;
        }
    }
}

void ClusterLink::armEmergencyCancel(const RouteGraph& graph) {
    g_emergencyArmed = 0;
    __sync_synchronize();
    std::vector<Request> requests;
    graph.cancel(requests);
    Emergency& e = g_emergency;
    const size_t slots = sizeof(e.sizes) / sizeof(e.sizes[0]);
    size_t used = 0, n = 0;
    for (size_t i = 0; i < requests.size() && n < slots; ++i) {
        const Bytes bytes =
            encodeRequest(requests[i].method, requests[i].body, static_cast<uint16_t>(kEmergencySession + i));
        if (used + bytes.size() > sizeof(e.bytes)) {
            return;
        }
        memcpy(e.bytes + used, &bytes[0], bytes.size());
        used += bytes.size();
        e.sizes[n++] = bytes.size();
    }
    memset(&e.to, 0, sizeof(e.to));
    e.to.sin_family = AF_INET;
    e.to.sin_port = htons(port_);
    if (inet_pton(AF_INET, address_.c_str(), &e.to.sin_addr) != 1) {
        return;
    }
    e.count = n;
    __sync_synchronize();
    g_emergencyArmed = 1;
}

// System calls only (clock_gettime, socket, connect, poll, getsockopt, send, recv, close), no allocation.
void ClusterLink::emergencyCancel() {
    if (!g_emergencyArmed) {
        return;
    }
    g_emergencyBegun = 1;
    __sync_synchronize();
    const int64_t until = signalSafeMs() + kEmergencyMs;
    const Emergency& e = g_emergency;
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return;
    }
    bool ok = true;
    if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&e.to), sizeof(e.to)) < 0) {
        int err = 0;
        socklen_t size = sizeof(err);
        ok = errno == EINPROGRESS && emergencyWait(fd, POLLOUT, until) &&
             getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size) == 0 && err == 0;
    }
    size_t at = 0;
    for (size_t i = 0; ok && i < e.count; ++i) {
        ok = emergencyWrite(fd, e.bytes + at, e.sizes[i], until) && skipAnswer(fd, until);
        at += e.sizes[i];
    }
    ::close(fd);
}

void ClusterLink::allowSendingForTest() {
    g_emergencyBegun = 0;
}

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#else  // _WIN32: host tests of the rest only, nothing here connects

namespace carplay {
namespace platform {
namespace kombi {

ClusterLink::ClusterLink(const std::string& address, uint16_t port, int timeoutMs)
    : address_(address),
      port_(port),
      timeoutMs_(timeoutMs),
      deadlineMs_(0),
      interruptFd_(-1),
      fd_(-1),
      session_(0),
      handleRefused_(false),
      createdHere_(false),
      creates_(0),
      acknowledged_(0U),
      refused_(0U) {}
ClusterLink::~ClusterLink() {}

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
