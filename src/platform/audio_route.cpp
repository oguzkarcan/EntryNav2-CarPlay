#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

#include "carplay/platform/audio_route.hpp"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <string>
#include <vector>

#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {

namespace {

static const char* const kTag = "audio_route";

#ifndef _WIN32
std::string hexRoute(uint16_t route) {
    char buf[8];
    snprintf(buf, sizeof(buf), "%x", static_cast<unsigned>(route));
    return buf;
}
#endif

#if defined(__GNUC__)
void appendLine(std::string& out, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
#endif
void appendLine(std::string& out, const char* fmt, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    out += buf;
    out += '\n';
}

// Mutex + condition variable with a millisecond timed wait (pthread / Win32).
struct TimedCond {
#ifdef _WIN32
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    TimedCond() {
        InitializeCriticalSection(&cs);
        InitializeConditionVariable(&cv);
    }
    ~TimedCond() { DeleteCriticalSection(&cs); }
    void lock() { EnterCriticalSection(&cs); }
    void unlock() { LeaveCriticalSection(&cs); }
    void wait() { SleepConditionVariableCS(&cv, &cs, INFINITE); }
    void waitMs(uint32_t ms) { SleepConditionVariableCS(&cv, &cs, ms); }
    void broadcast() { WakeAllConditionVariable(&cv); }
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
    TimedCond() {
        pthread_mutex_init(&mu, NULL);
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
#ifdef __linux__
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
#endif
        pthread_cond_init(&cv, &attr);
        pthread_condattr_destroy(&attr);
    }
    ~TimedCond() {
        pthread_cond_destroy(&cv);
        pthread_mutex_destroy(&mu);
    }
    void lock() { pthread_mutex_lock(&mu); }
    void unlock() { pthread_mutex_unlock(&mu); }
    void wait() { pthread_cond_wait(&cv, &mu); }
    void waitMs(uint32_t ms) {
        struct timespec ts;
#ifdef __linux__
        clock_gettime(CLOCK_MONOTONIC, &ts);
#else
        clock_gettime(CLOCK_REALTIME, &ts);
#endif
        ts.tv_sec += static_cast<time_t>(ms / 1000U);
        ts.tv_nsec += static_cast<long>(ms % 1000U) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&cv, &mu, &ts);
    }
    void broadcast() { pthread_cond_broadcast(&cv); }
#endif

private:
    TimedCond(const TimedCond&) = delete;
    TimedCond& operator=(const TimedCond&) = delete;
};

struct TimedLock {
    explicit TimedLock(TimedCond& c) : c_(c) { c_.lock(); }
    ~TimedLock() { c_.unlock(); }

private:
    TimedLock(const TimedLock&) = delete;
    TimedLock& operator=(const TimedLock&) = delete;
    TimedCond& c_;
};

#ifndef _WIN32
struct CallbackContext {
    AudioRouteExchange* exchange;
};

void onVmostMessage(void* msg, void* user) {
    CallbackContext* ctx = static_cast<CallbackContext*>(user);
    VmostMsgView v;
    if (ctx == NULL || ctx->exchange == NULL || !parseVmostMsg(msg, v)) {
        return;
    }
    ctx->exchange->onMessage(v);
}
#endif

}  // namespace

const char* audioRouteResultName(AudioRouteResult r) {
    switch (r) {
        case kAudioRouteGranted:
            return "granted";
        case kAudioRouteRefused:
            return "refused";
        case kAudioRouteNoAnswer:
            return "no-answer";
        case kAudioRouteUnavailable:
            return "vmost-unavailable";
        case kAudioRouteHelperFailed:
        default:
            return "helper-failed";
    }
}

const char* audioRouteStateName(AudioRouteState s) {
    switch (s) {
        case kRouteIdle:
            return "idle";
        case kRouteBuilding:
            return "building";
        case kRouteHeld:
            return "held";
        case kRouteRefused:
            return "refused";
        case kRouteFailed:
            return "failed";
        case kRouteRemoving:
        default:
            return "removing";
    }
}

void buildAudioRoutePayload(uint8_t out[4], uint16_t handle, uint16_t route) {
    out[0] = static_cast<uint8_t>(handle >> 8);
    out[1] = static_cast<uint8_t>(handle & 0xFFU);
    out[2] = static_cast<uint8_t>(route >> 8);
    out[3] = static_cast<uint8_t>(route & 0xFFU);
}

bool parseAudioRouteHex(const char* text, uint16_t& route) {
    if (text == NULL || *text == '\0' || *text == '-' || *text == '+' || *text == ' ') {
        return false;
    }
    const char* p = text;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    if (*p == '\0' || strlen(p) > 4U) {
        return false;
    }
    char* end = NULL;
    const unsigned long v = strtoul(p, &end, 16);
    if (end == NULL || *end != '\0' || v == 0UL || v > 0xFFFFUL) {
        return false;
    }
    route = static_cast<uint16_t>(v);
    return true;
}

bool AudioRouteExchange::onMessage(const VmostMsgView& v) {
    if (v.fblock != kConnectionMasterFblock || v.inst != kConnectionMasterInst || v.fkt != fkt ||
        v.len < 2U || v.data == NULL ||
        static_cast<uint16_t>((static_cast<uint16_t>(v.data[0]) << 8) | v.data[1]) != handle) {
        ++ignored;
        return false;
    }
    if (answer >= 0) {
        return true;  // late duplicate after the final answer
    }
    if (v.op == kMostOpProcessingAck) {
        ++processing;
    } else if (v.op == kMostOpResultAck || v.op == kMostOpError || v.op == kMostOpErrorAck) {
        answer = static_cast<int>(v.op);
        size_t n = v.len;
        if (n > kMaxAnswerBytes) {
            n = kMaxAnswerBytes;
        }
        answer_data.assign(v.data, v.data + n);
    }
    return true;
}

std::string formatAudioRouteErrorReply(const uint8_t* data, size_t len) {
    std::string out("payload ");
    if (data == NULL || len == 0U) {
        out += "(empty)";
        return out;
    }
    char b[8];
    for (size_t i = 0; i < len; ++i) {
        snprintf(b, sizeof(b), "%02x", static_cast<unsigned>(data[i]));
        out += b;
    }
    if (len < 3U) {
        out += " (too short for [SenderHandle u16][ErrorCode u8])";
        return out;
    }
    char head[96];
    const uint8_t code = data[2];
    const char* name = mostErrorCodeName(code);
    snprintf(head, sizeof(head), " (SenderHandle 0x%02x%02x; ErrorCode 0x%02x %s; ErrorInfo ",
             static_cast<unsigned>(data[0]), static_cast<unsigned>(data[1]),
             static_cast<unsigned>(code), name != NULL ? name : "unknown");
    out += head;
    if (len == 3U) {
        out += "none";
    } else {
        for (size_t i = 3; i < len; ++i) {
            snprintf(b, sizeof(b), "%02x", static_cast<unsigned>(data[i]));
            out += b;
        }
    }
    out += ")";
    return out;
}

AudioRouteResult runAudioRouteExchange(VmostClient& client,
                                       bool build,
                                       uint16_t route,
                                       uint16_t handle,
                                       uint32_t wait_ms,
                                       std::string& log_out) {
    const char* verb = build ? "BuildHighSyncConnection" : "RemoveHighSyncConnection";
#ifdef _WIN32
    (void)client;
    (void)handle;
    (void)wait_ms;
    appendLine(log_out, "route 0x%x %s: vMOST is not available on Windows",
               static_cast<unsigned>(route), verb);
    return kAudioRouteUnavailable;
#else
    const VmostClient::Load load = client.load();
    if (load != VmostClient::kLoaded) {
        appendLine(log_out, "route 0x%x %s: vMOST unavailable (%s%s%s)",
                 static_cast<unsigned>(route), verb,
                 load == VmostClient::kNoDaemon ? "no vmostd socket"
                 : load == VmostClient::kNoLibrary ? "libvmostclient.so.1 not loadable"
                                                   : "libvmostclient symbols missing",
                 client.error().empty() ? "" : ": ", client.error().c_str());
        return kAudioRouteUnavailable;
    }
    AudioRouteExchange x(build, handle);
    CallbackContext ctx;
    ctx.exchange = &x;
    if (client.connect(&onVmostMessage, &ctx, 0) != 0) {
        appendLine(log_out, "route 0x%x: vmostd refused the connection", static_cast<unsigned>(route));
        return kAudioRouteUnavailable;
    }
    const int reg = client.shadowRegister(kConnectionMasterFblock, kConnectionMasterInst);
    int fd = -1;
    if (reg != 0 || client.fileDescriptorGet(&fd) != 0 || fd < 0) {
        appendLine(log_out, "route 0x%x: ConnectionMaster 0x03.00 registration refused (rc=%d, fd=%d)",
                   static_cast<unsigned>(route), reg, fd);
        if (reg == 0) {
            client.shadowDeregister(kConnectionMasterFblock, kConnectionMasterInst);
        }
        client.disconnect();
        return kAudioRouteUnavailable;
    }
    uint8_t payload[4];
    buildAudioRoutePayload(payload, handle, route);
    VmostMsgOut m;
    buildVmostStartResultAck(m, kConnectionMasterFblock, kConnectionMasterInst, x.fkt, payload,
                             static_cast<uint16_t>(sizeof(payload)));
    appendLine(log_out,
               "route 0x%x: %s 0x03.00.%03x StartResultAck handle 0x%04x payload %02x%02x%02x%02x",
               static_cast<unsigned>(route), verb, static_cast<unsigned>(x.fkt),
               static_cast<unsigned>(handle), payload[0], payload[1], payload[2], payload[3]);
    const int64_t begin = monotonicMillis();
    bool sent = client.send(&m) == 0;
    if (sent) {
        while (!x.done() && monotonicMillis() - begin < static_cast<int64_t>(wait_ms)) {
            struct pollfd p;
            p.fd = fd;
            p.events = POLLIN;
            p.revents = 0;
            const int r = poll(&p, 1, 50);
            if (r < 0 && errno != EINTR) {
                break;
            }
            if (r > 0 && (p.revents & POLLIN) != 0 && client.processMessages() != 0) {
                break;
            }
            if (r > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                break;
            }
        }
    }
    const unsigned elapsed = static_cast<unsigned>(monotonicMillis() - begin);
    client.shadowDeregister(kConnectionMasterFblock, kConnectionMasterInst);
    client.disconnect();
    if (!sent) {
        appendLine(log_out, "route 0x%x: vmostMostMsgSend failed", static_cast<unsigned>(route));
        return kAudioRouteUnavailable;
    }
    if (x.granted()) {
        appendLine(log_out, "route 0x%x: ResultAck after %u ms (%u ProcessingAck)%s",
                   static_cast<unsigned>(route), elapsed, x.processing, build ? " -> connected to the speakers" : " -> given back");
        return kAudioRouteGranted;
    }
    if (x.done()) {
        const char* op_name = x.answer == static_cast<int>(kMostOpErrorAck) ? "ErrorAck"
                              : x.answer == static_cast<int>(kMostOpError)  ? "Error"
                                                                             : "?";
        appendLine(log_out, "route 0x%x: refused by the car (OpType 0x%x %s) after %u ms (%u ProcessingAck)",
                   static_cast<unsigned>(route), static_cast<unsigned>(x.answer), op_name, elapsed,
                   x.processing);
        const std::string detail = formatAudioRouteErrorReply(
            x.answer_data.empty() ? NULL : &x.answer_data[0], x.answer_data.size());
        appendLine(log_out, "route 0x%x: %s %s", static_cast<unsigned>(route), op_name,
                   detail.c_str());
        return kAudioRouteRefused;
    }
    appendLine(log_out, "route 0x%x: no final answer after %u ms (%u ProcessingAck, %u unrelated "
               "vMOST messages received)",
               static_cast<unsigned>(route), elapsed, x.processing, x.ignored);
    return kAudioRouteNoAnswer;
#endif
}

int audioRouteHelperMain(const char* verb, const char* route_hex, VmostClient* client) {
    const bool build = verb != NULL && strcmp(verb, "build") == 0;
    const bool remove = verb != NULL && strcmp(verb, "remove") == 0;
    uint16_t route = 0U;
    if ((!build && !remove) || !parseAudioRouteHex(route_hex, route)) {
        printf("audio-route: usage: --audio-route build|remove <hex route>\n");
        return kAudioRouteExitBadArgs;
    }
    VmostClient local;
    VmostClient& c = client != NULL ? *client : local;
    const uint16_t handle =
        static_cast<uint16_t>(kAudioRouteHandleBase | (static_cast<uint64_t>(monotonicMillis()) & 0xFFU));
    std::string lines;
    const AudioRouteResult r = runAudioRouteExchange(
        c, build, route, handle, build ? kAudioRouteBuildWaitMs : kAudioRouteRemoveWaitMs, lines);
    fwrite(lines.data(), 1U, lines.size(), stdout);
    fflush(stdout);
    switch (r) {
        case kAudioRouteGranted:
            return kAudioRouteExitGranted;
        case kAudioRouteRefused:
            return kAudioRouteExitRefused;
        case kAudioRouteNoAnswer:
            return kAudioRouteExitNoAnswer;
        case kAudioRouteUnavailable:
        case kAudioRouteHelperFailed:
        default:
            return kAudioRouteExitUnavailable;
    }
}

// ---- SubprocessAudioRouteRunner ----

SubprocessAudioRouteRunner::SubprocessAudioRouteRunner(const std::string& executable)
    : executable_(executable) {}

AudioRouteResult SubprocessAudioRouteRunner::resultForExit(int exit_code) {
    switch (exit_code) {
        case kAudioRouteExitGranted:
            return kAudioRouteGranted;
        case kAudioRouteExitRefused:
            return kAudioRouteRefused;
        case kAudioRouteExitNoAnswer:
            return kAudioRouteNoAnswer;
        case kAudioRouteExitUnavailable:
            return kAudioRouteUnavailable;
        default:
            return kAudioRouteHelperFailed;
    }
}

AudioRouteResult SubprocessAudioRouteRunner::run(bool build, uint16_t route, std::string& detail) {
    detail.clear();
#ifdef _WIN32
    (void)build;
    (void)route;
    detail = "audio route helper not available on Windows";
    return kAudioRouteHelperFailed;
#else
    std::string exe = executable_;
    if (exe.empty()) {
        // Only carplayd understands `--audio-route`: never re-run another host binary (a test
        // runner would recurse into its own suite).
        exe = selfHelperExecutable(&detail);
    }
    if (exe.empty()) {
        return kAudioRouteHelperFailed;
    }
    std::vector<std::string> args;
    args.push_back("--audio-route");
    args.push_back(build ? "build" : "remove");
    args.push_back(hexRoute(route));
    const uint32_t timeout_ms =
        (build ? kAudioRouteBuildWaitMs : kAudioRouteRemoveWaitMs) + kAudioRouteHelperMarginMs;
    std::string output;
    CommandReport report;
    runCommand(exe, args, output, static_cast<int>(timeout_ms), &report);
    detail = report.text;
    while (!detail.empty() && (detail[detail.size() - 1U] == '\n' || detail[detail.size() - 1U] == '\r')) {
        detail.erase(detail.size() - 1U);
    }
    if (report.spawn_error != 0 || report.timed_out || report.signal != 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%shelper %s (spawn_error=%d timed_out=%d signal=%d, bound %u ms)",
                 detail.empty() ? "" : "; ", report.timed_out ? "timed out" : "did not finish",
                 report.spawn_error, report.timed_out ? 1 : 0, report.signal,
                 static_cast<unsigned>(timeout_ms));
        detail += buf;
        return kAudioRouteHelperFailed;
    }
    const AudioRouteResult r = resultForExit(report.exit_code);
    if (r == kAudioRouteHelperFailed) {
        // e.g. exit 127 from an older libc's posix_spawn when the binary is missing.
        char buf[96];
        snprintf(buf, sizeof(buf), "%shelper exit %d (not a route result)", detail.empty() ? "" : "; ",
                 report.exit_code);
        detail += buf;
    }
    return r;
#endif
}

// ---- AudioRouteManager ----

struct AudioRouteManager::Impl {
    struct Op {
        bool build;
        uint16_t route;
    };
    struct Entry {
        uint16_t route;
        bool asked;
        AudioRouteState state;
    };

    AudioRouteRunner* runner;
    SubprocessAudioRouteRunner default_runner;
    mutable TimedCond sync;
    Thread worker;
    bool started;
    bool quit;
    bool busy;
    std::deque<Op> queue;
    std::vector<Entry> entries;
    Stats stats;

    explicit Impl(AudioRouteRunner* r)
        : runner(r), default_runner(), started(false), quit(false), busy(false) {
        if (runner == NULL) {
            runner = &default_runner;
        }
    }

    Entry& entryLocked(uint16_t route) {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].route == route) {
                return entries[i];
            }
        }
        Entry e;
        e.route = route;
        e.asked = false;
        e.state = kRouteIdle;
        entries.push_back(e);
        return entries.back();
    }

    const Entry* findLocked(uint16_t route) const {
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].route == route) {
                return &entries[i];
            }
        }
        return NULL;
    }

    void releaseLocked(uint16_t route) {
        Entry& e = entryLocked(route);
        if (!e.asked) {
            return;
        }
        e.asked = false;
        for (std::deque<Op>::iterator it = queue.begin(); it != queue.end(); ++it) {
            if (it->build && it->route == route) {
                // Never sent to the car: drop the pair instead of build-then-remove.
                queue.erase(it);
                e.state = kRouteIdle;
                stats.cancelled += 1U;
                CARPLAY_LOG_INFO(kTag, "vMOST route 0x%x: queued build cancelled before it ran",
                                 static_cast<unsigned>(route));
                return;
            }
        }
        Op op;
        op.build = false;
        op.route = route;
        queue.push_back(op);
        e.state = kRouteRemoving;
        CARPLAY_LOG_INFO(kTag, "vMOST route 0x%x: RemoveHighSyncConnection requested",
                         static_cast<unsigned>(route));
        sync.broadcast();
    }

    static void workerEntry(void* arg) { static_cast<Impl*>(arg)->workerLoop(); }

    void workerLoop() {
        for (;;) {
            Op op;
            {
                TimedLock lock(sync);
                while (queue.empty() && !quit) {
                    sync.wait();
                }
                if (queue.empty()) {
                    return;  // quit with nothing left to give back
                }
                op = queue.front();
                queue.pop_front();
                busy = true;
                if (op.build) {
                    stats.builds += 1U;
                } else {
                    stats.removes += 1U;
                }
            }
            const int64_t t0 = monotonicMillis();
            std::string detail;
            const AudioRouteResult r = runner->run(op.build, op.route, detail);
            const unsigned ms = static_cast<unsigned>(monotonicMillis() - t0);
            // Helper lines first, then the outcome.
            size_t from = 0U;
            while (from < detail.size()) {
                size_t end = detail.find('\n', from);
                if (end == std::string::npos) {
                    end = detail.size();
                }
                if (end > from) {
                    CARPLAY_LOG_INFO(kTag, "  %s", detail.substr(from, end - from).c_str());
                }
                from = end + 1U;
            }
            if (r == kAudioRouteGranted) {
                CARPLAY_LOG_INFO(kTag, "vMOST route 0x%x %s: %s in %u ms",
                                 static_cast<unsigned>(op.route), op.build ? "build" : "remove",
                                 audioRouteResultName(r), ms);
            } else {
                CARPLAY_LOG_WARN(kTag, "vMOST route 0x%x %s: %s in %u ms",
                                 static_cast<unsigned>(op.route), op.build ? "build" : "remove",
                                 audioRouteResultName(r), ms);
            }
            TimedLock lock(sync);
            Entry& e = entryLocked(op.route);
            if (r == kAudioRouteGranted) {
                stats.granted += 1U;
            } else if (r == kAudioRouteRefused) {
                stats.refused += 1U;
            } else {
                stats.failed += 1U;
            }
            if (op.build) {
                if (e.asked && e.state == kRouteBuilding) {
                    e.state = (r == kAudioRouteGranted) ? kRouteHeld
                              : (r == kAudioRouteRefused) ? kRouteRefused
                                                          : kRouteFailed;
                }
            } else if (!e.asked && e.state == kRouteRemoving) {
                e.state = kRouteIdle;
            }
            busy = false;
            sync.broadcast();
        }
    }
};

AudioRouteManager::AudioRouteManager(AudioRouteRunner* runner) : impl_(new Impl(runner)) {}

AudioRouteManager::~AudioRouteManager() {
    shutdown(0U);
    delete impl_;
    impl_ = NULL;
}

bool AudioRouteManager::start() {
    TimedLock lock(impl_->sync);
    if (impl_->started) {
        return true;
    }
    impl_->quit = false;
    if (!impl_->worker.start(&Impl::workerEntry, impl_)) {
        CARPLAY_LOG_ERROR(kTag, "cannot start the vMOST audio route thread");
        return false;
    }
    impl_->started = true;
    return true;
}

bool AudioRouteManager::running() const {
    TimedLock lock(impl_->sync);
    return impl_->started && !impl_->quit;
}

void AudioRouteManager::acquire(uint16_t route) {
    if (route == 0U) {
        return;
    }
    TimedLock lock(impl_->sync);
    if (!impl_->started || impl_->quit) {
        return;
    }
    Impl::Entry& e = impl_->entryLocked(route);
    if (e.asked) {
        return;
    }
    e.asked = true;
    e.state = kRouteBuilding;
    Impl::Op op;
    op.build = true;
    op.route = route;
    impl_->queue.push_back(op);
    CARPLAY_LOG_INFO(kTag, "vMOST route 0x%x: BuildHighSyncConnection requested (ConnectionMaster 0x03.00)",
                     static_cast<unsigned>(route));
    impl_->sync.broadcast();
}

void AudioRouteManager::release(uint16_t route) {
    if (route == 0U) {
        return;
    }
    TimedLock lock(impl_->sync);
    impl_->releaseLocked(route);
}

void AudioRouteManager::releaseAll() {
    TimedLock lock(impl_->sync);
    for (size_t i = 0; i < impl_->entries.size(); ++i) {
        if (impl_->entries[i].asked) {
            impl_->releaseLocked(impl_->entries[i].route);
        }
    }
}

bool AudioRouteManager::shutdown(uint32_t timeout_ms) {
    bool drained = true;
    {
        TimedLock lock(impl_->sync);
        if (!impl_->started) {
            return true;
        }
        for (size_t i = 0; i < impl_->entries.size(); ++i) {
            if (impl_->entries[i].asked) {
                impl_->releaseLocked(impl_->entries[i].route);
            }
        }
        impl_->quit = true;
        impl_->sync.broadcast();
        const int64_t deadline = monotonicMillis() + static_cast<int64_t>(timeout_ms);
        while (!impl_->queue.empty() || impl_->busy) {
            const int64_t now = monotonicMillis();
            if (now >= deadline) {
                drained = false;
                break;
            }
            impl_->sync.waitMs(static_cast<uint32_t>(deadline - now));
        }
        if (!drained) {
            CARPLAY_LOG_WARN(kTag, "vMOST route shutdown: %u request(s) still pending after %u ms; "
                             "waiting for the bounded helper to finish",
                             static_cast<unsigned>(impl_->queue.size() + (impl_->busy ? 1U : 0U)),
                             static_cast<unsigned>(timeout_ms));
        }
    }
    impl_->worker.join();
    TimedLock lock(impl_->sync);
    impl_->started = false;
    return drained;
}

bool AudioRouteManager::isAsked(uint16_t route) const {
    TimedLock lock(impl_->sync);
    const Impl::Entry* e = impl_->findLocked(route);
    return e != NULL && e->asked;
}

AudioRouteState AudioRouteManager::state(uint16_t route) const {
    TimedLock lock(impl_->sync);
    const Impl::Entry* e = impl_->findLocked(route);
    return e != NULL ? e->state : kRouteIdle;
}

std::vector<uint16_t> AudioRouteManager::askedRoutes() const {
    TimedLock lock(impl_->sync);
    std::vector<uint16_t> out;
    for (size_t i = 0; i < impl_->entries.size(); ++i) {
        if (impl_->entries[i].asked) {
            out.push_back(impl_->entries[i].route);
        }
    }
    return out;
}

AudioRouteManager::Stats AudioRouteManager::stats() const {
    TimedLock lock(impl_->sync);
    return impl_->stats;
}

bool AudioRouteManager::waitIdle(uint32_t timeout_ms) const {
    TimedLock lock(impl_->sync);
    const int64_t deadline = monotonicMillis() + static_cast<int64_t>(timeout_ms);
    while (!impl_->queue.empty() || impl_->busy) {
        const int64_t now = monotonicMillis();
        if (now >= deadline) {
            return false;
        }
        impl_->sync.waitMs(static_cast<uint32_t>(deadline - now));
    }
    return true;
}

}  // namespace platform
}  // namespace carplay
