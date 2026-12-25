// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_client.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// TCP client of the cluster's route-guidance service: graph updates, the cancel, the cancel from a fatal signal.

// - The updates share one connection. A connection error (end of stream, reset, timeout) gets one reconnection and the
//   request again: updates can be repeated. An answer that isn't an acknowledgement is never retried.
// - Magic cookies that came in while idle are read away before each request, and up to four are skipped while waiting
//   for an answer.
// - The cancel always opens its own connection, then falls back to the guidance-state-0 requests alone.
// - Only allowed methods leave with a graph or a cancel (isAllowedMethod). createInstance() alone asks for a guidance
//   instance, for a cluster that refused the handle; nothing disposes of one.
// - Every wait has an end: the timeout, the overall deadline, or the interrupt descriptor becoming readable.
// - emergencyCancel() is async-signal-safe: system calls only, on bytes armed beforehand.
// One thread uses a link (the worker of kombi_nav.hpp); emergencyCancel() may come from any.
#ifndef CARPLAY_PLATFORM_KOMBI_CLIENT_HPP
#define CARPLAY_PLATFORM_KOMBI_CLIENT_HPP

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/platform/kombi_graph.hpp"
#include "carplay/platform/kombi_someip.hpp"

namespace carplay {
namespace platform {
namespace kombi {

// kLinkDown: the connection failed once a request had gone out on it. kUnreachable: no connection could be made, so
// nothing was written.
enum SendOutcome { kSent = 0, kLinkDown = 1, kRefused = 2, kUnreachable = 3 };

class ClusterLink {
public:
    static const int kTimeoutMs = 3000;  // to connect, and to wait for each answer

    ClusterLink(const std::string& address, uint16_t port, int timeoutMs = kTimeoutMs);
    ~ClusterLink();

    // Opens the shared connection, writing nothing. False: nobody listens there.
    bool connect(std::string* why);

    // The requests in order, on the shared connection. why: a short reason when it fails; failedAt: the number of the
    // request it failed at, counted from 1 (those before were acknowledged), 0 when every one was.
    SendOutcome send(const std::vector<Request>& requests, std::string* why = NULL, size_t* failedAt = NULL);

    // The factory cancel on a new connection, else its guidance-state-0 requests. When both fail, again every pauseS
    // until retryForS has passed or the link is interrupted. True: the cluster acknowledged it.
    bool cancel(const RouteGraph& graph, double retryForS = 0.0, double pauseS = 5.0, std::string* why = NULL);

    // send() ended with kRefused because the cluster knows no instance of the request's handle.
    bool handleRefused() const { return handleRefused_; }
    // Asks the cluster for a guidance instance, on the shared connection of the send() it just refused: at most once
    // per connection, and kMaxCreates times until a request is acknowledged after one; never retried. True: *handle is
    // the new instance's. said: what happened, with the first bytes of the cluster's answer.
    static const int kMaxCreates = 3;
    bool createInstance(uint32_t* handle, std::string* said);

    void disconnect();
    void setTimeoutMs(int ms) { timeoutMs_ = ms; }
    // No wait goes past this time (monotonicMillis()); 0: no such limit.
    void setDeadlineMs(int64_t at) { deadlineMs_ = at; }
    // While this descriptor is readable, every wait ends at once and the calls fail; -1: none. Never read here.
    void setInterruptFd(int fd) { interruptFd_ = fd; }
    // Another port for the next connections (the cluster announced it); the shared connection closes.
    void setPort(uint16_t port);
    uint16_t port() const { return port_; }

    // Requests answered since the link was made, for the log.
    unsigned acknowledged() const { return acknowledged_; }
    unsigned refused() const { return refused_; }

    // Writes the bytes emergencyCancel() sends; never at the same time as itself.
    void armEmergencyCancel(const RouteGraph& graph);
    // For a fatal-signal handler: the cancel once, 2 s for all of it. Nothing before it is armed. From then on no link
    // of this process sends anything else: another thread must not draw the arrow again.
    static void emergencyCancel();
    static void allowSendingForTest();

private:
    ClusterLink(const ClusterLink&);
    ClusterLink& operator=(const ClusterLink&);

    int open() const;
    int64_t waitEnd() const;
    int waitFor(int fd, short events, int64_t untilMs) const;
    bool interrupted() const;
    void pause(double seconds) const;
    int readExactly(int fd, uint8_t* p, size_t n, int64_t untilMs) const;
    int writeAll(int fd, const uint8_t* p, size_t n, int64_t untilMs) const;
    int readMessage(int fd, Bytes& message, uint32_t maxLength, int64_t untilMs) const;
    bool exchange(int fd, const Request& request, uint16_t session, std::string* why, bool* refused);
    bool transact(int fd, const Request& request, uint16_t session, uint32_t maxLength, Bytes& answer, std::string* why,
                  bool* refused);
    uint16_t nextSession();
    bool readQueued(std::string* why);
    bool sendAll(const std::vector<Request>& requests, uint16_t firstSession, std::string* why);

    std::string address_;
    uint16_t port_;
    int timeoutMs_;
    int64_t deadlineMs_;
    int interruptFd_;
    int fd_;              // the shared connection, -1 when closed
    uint16_t session_;    // the last session number used on it, 1 to 0xFFFE
    bool handleRefused_;  // the last answer said so (refusesHandle)
    bool createdHere_;    // an instance was asked for on the shared connection
    int creates_;         // since a request was last acknowledged
    unsigned acknowledged_;
    unsigned refused_;
};

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
