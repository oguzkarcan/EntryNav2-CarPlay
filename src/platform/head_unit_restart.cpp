// Restart of the head unit after a USB update (see the header for origin and fallback).
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/head_unit_restart.hpp"

#include <errno.h>
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

#include <vector>

#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"

namespace carplay {
namespace platform {

namespace {

const uint16_t kM4Address = 0x0100U;
const uint8_t kDiagFblock = 0xFDU;
const uint8_t kDiagInstance = 0x04U;
const uint8_t kDiagReplyInstance = 0x41U;
const uint16_t kDiagFunction = 0xC00U;

const uint8_t kTester = 0xF4U;
const uint8_t kUnit = 0x63U;
const uint8_t kEcuReset = 0x11U;
const uint8_t kHardReset = 0x01U;
const uint8_t kPositiveEcuReset = 0x51U;
const uint8_t kNegativeResponse = 0x7FU;
const uint8_t kResponsePending = 0x78U;

#ifndef _WIN32
const unsigned kMenuGraceSec = 4U;  // lets the menu show "restarting"
const int kAnswerMs = 2000;
const int kPendingMs = 5000;

int64_t nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void onReply(void* raw, void* user) {
    VmostMsgView msg;
    HardResetReply* reply = static_cast<HardResetReply*>(user);
    if (reply == NULL || *reply == kHardResetAccepted || *reply == kHardResetRefused ||
        !parseVmostMsg(raw, msg)) {
        return;
    }
    const HardResetReply r = classifyHardResetReply(msg);
    if (r != kHardResetNoReply) {
        *reply = r;
    }
}

void appendReport(const std::string& path, const std::string& line) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return;
    }
    const std::string text = "restart: " + line + "\n";
    if (write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size())) {
        fsync(fd);
    }
    close(fd);
}

void plainReboot() {
    sync();
    std::string out;
    runCommand("/sbin/reboot", std::vector<std::string>(), out, 3000);
}

const char* describe(HardResetReply reply) {
    switch (reply) {
        case kHardResetNotSent: return "fast restart request could not be sent";
        case kHardResetNoReply: return "no answer to the fast restart request";
        case kHardResetPending: return "fast restart request pending";
        case kHardResetAccepted: return "fast restart request accepted";
        case kHardResetRefused: return "fast restart request refused";
    }
    return "unknown answer";
}
#endif

}  // namespace

HardResetReply classifyHardResetReply(const VmostMsgView& msg) {
    if (msg.addr != kM4Address || msg.fblock != kDiagFblock || msg.fkt != kDiagFunction ||
        (msg.inst != kDiagInstance && msg.inst != kDiagReplyInstance)) {
        return kHardResetNoReply;
    }
    if (msg.op == kMostOpError || msg.op == kMostOpErrorAck) {
        return kHardResetRefused;
    }
    const uint8_t* d = msg.data;
    if (d == NULL || msg.len < 3U || d[0] != kTester || d[1] != kUnit) {
        return kHardResetNoReply;
    }
    if (d[2] == kPositiveEcuReset) {
        return (msg.len == 3U || d[3] == kHardReset) ? kHardResetAccepted : kHardResetNoReply;
    }
    if (d[2] == kNegativeResponse && msg.len >= 5U && d[3] == kEcuReset) {
        return d[4] == kResponsePending ? kHardResetPending : kHardResetRefused;
    }
    return kHardResetNoReply;
}

int restartFallbackDelaySec(HardResetReply reply) {
    switch (reply) {
        case kHardResetAccepted:
        case kHardResetPending:
            return 120;
        case kHardResetNoReply:
            return 30;
        default:
            return 0;
    }
}

HardResetReply requestHardReset(VmostClient& vmost, int answer_ms, int pending_ms) {
#ifdef _WIN32
    (void)vmost;
    (void)answer_ms;
    (void)pending_ms;
    return kHardResetNotSent;
#else
    if (vmost.load() != VmostClient::kLoaded) {
        return kHardResetNotSent;
    }
    HardResetReply reply = kHardResetNoReply;
    if (vmost.connect(&onReply, &reply, 0) != 0) {
        return kHardResetNotSent;
    }
    // Only needed to see the answer; the request is valid without them.
    const bool own = vmost.shadowRegister(kDiagFblock, kDiagInstance) == 0;
    const bool other = vmost.shadowRegister(kDiagFblock, kDiagReplyInstance) == 0;
    int fd = -1;
    if (vmost.fileDescriptorGet(&fd) != 0) {
        fd = -1;
    }

    static const uint8_t kRequest[4] = {kTester, kUnit, kEcuReset, kHardReset};
    VmostMsgOut msg;
    memset(&msg, 0, sizeof(msg));
    msg.addr = kM4Address;
    msg.fblock = kDiagFblock;
    msg.inst = kDiagInstance;
    msg.fkt = kDiagFunction;
    msg.op = kMostOpSet;
    msg.len = sizeof(kRequest);
    msg.data = kRequest;
    const bool sent = vmost.send(&msg) == 0;

    bool linked = fd >= 0;
    int64_t deadline = nowMs() + answer_ms;
    bool extended = false;
    while (sent && linked && reply != kHardResetAccepted && reply != kHardResetRefused) {
        if (reply == kHardResetPending && !extended) {
            extended = true;
            deadline = nowMs() + pending_ms;
        }
        const int64_t left = deadline - nowMs();
        if (left <= 0) {
            break;
        }
        struct pollfd p;
        p.fd = fd;
        p.events = POLLIN;
        p.revents = 0;
        const int rc = poll(&p, 1, static_cast<int>(left));
        if (rc < 0 && errno != EINTR) {
            break;
        }
        if (rc > 0 && ((p.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 ||
                       vmost.processMessages() != 0)) {
            linked = false;  // the library has dropped the connection itself
        }
    }
    if (linked) {
        if (own) {
            vmost.shadowDeregister(kDiagFblock, kDiagInstance);
        }
        if (other) {
            vmost.shadowDeregister(kDiagFblock, kDiagReplyInstance);
        }
        vmost.disconnect();
    }
    return sent ? reply : kHardResetNotSent;
#endif
}

void restartHeadUnitDetached(const std::string& data_dir, const std::string& report_path) {
#ifdef _WIN32
    (void)data_dir;
    (void)report_path;
#else
    const pid_t pid = fork();
    if (pid > 0) {
        return;
    }
    if (pid < 0) {
        plainReboot();
        return;
    }
    setsid();
    sleep(kMenuGraceSec);
    if (pathExists(data_dir + "/" + kFastRestartDisabledFile)) {
        appendReport(report_path, "fast restart is turned off, using /sbin/reboot");
    } else {
        appendReport(report_path, "asking for a fast restart");
        sync();  // the unit can go down within a second, without stopping any service
        VmostClient vmost;
        const HardResetReply reply = requestHardReset(vmost, kAnswerMs, kPendingMs);
        appendReport(report_path, describe(reply));
        sleep(static_cast<unsigned>(restartFallbackDelaySec(reply)));
        appendReport(report_path, "still running, using /sbin/reboot");
    }
    plainReboot();
    _exit(0);
#endif
}

}  // namespace platform
}  // namespace carplay
