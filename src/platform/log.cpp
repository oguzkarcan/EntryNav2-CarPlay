// Use MinGW's C99-conforming printf family so %zu / %lld / %llu work like glibc.
#if defined(_WIN32) && !defined(__USE_MINGW_ANSI_STDIO)
#define __USE_MINGW_ANSI_STDIO 1
#endif

#include <stdio.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sys/time.h>
#endif

#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {

namespace {

// Constant-initialised (no constructors run). Plain volatile words: written once at startup.
LogSink volatile g_sink = NULL;
void* volatile g_sink_ctx = NULL;
volatile int g_level = kLogInfo;

int64_t wallClockMicros() {
#ifdef _WIN32
    return static_cast<int64_t>(time(NULL)) * 1000000LL;
#else
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) {
        return 0;
    }
    return static_cast<int64_t>(tv.tv_sec) * 1000000LL + static_cast<int64_t>(tv.tv_usec);
#endif
}

void stderrSink(void*, LogLevel level, const char* tag, const char* message) {
    char ts[kLogTimestampMax];
    formatLogTimestamp(ts, sizeof(ts), monotonicNanos(), wallClockMicros());
    char line[kLogMaxMessage + 128];
    snprintf(line, sizeof(line), "%s [%c] %s: %s\n", ts, logLevelChar(level), tag, message);
    fputs(line, stderr);
    fflush(stderr);
}

}  // namespace

size_t formatLogTimestamp(char* out, size_t cap, int64_t mono_ns, int64_t wall_us) {
    if (out == NULL || cap == 0U) {
        return 0U;
    }
    if (mono_ns < 0) {
        mono_ns = 0;
    }
    if (wall_us < 0) {
        wall_us = 0;
    }
    const time_t wall_s = static_cast<time_t>(wall_us / 1000000LL);
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
#ifdef _WIN32
    const struct tm* g = gmtime(&wall_s);  // thread-local on the MSVC runtime
    if (g != NULL) {
        tmv = *g;
    }
#else
    gmtime_r(&wall_s, &tmv);
#endif
    const int n = snprintf(out, cap, "%lld.%06lld %04d-%02d-%02dT%02d:%02d:%02d.%03lldZ",
                           static_cast<long long>(mono_ns / 1000000000LL),
                           static_cast<long long>((mono_ns % 1000000000LL) / 1000LL),
                           tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
                           tmv.tm_min, tmv.tm_sec,
                           static_cast<long long>((wall_us % 1000000LL) / 1000LL));
    if (n < 0) {
        out[0] = '\0';
        return 0U;
    }
    return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1U;
}

void setLogSink(LogSink sink, void* ctx) {
    g_sink_ctx = ctx;
    g_sink = sink;
}

void setLogLevel(LogLevel level) { g_level = static_cast<int>(level); }

LogLevel logLevel() { return static_cast<LogLevel>(g_level); }

bool logEnabled(LogLevel level) { return static_cast<int>(level) <= g_level; }

char logLevelChar(LogLevel level) {
    switch (level) {
        case kLogError: return 'E';
        case kLogWarn: return 'W';
        case kLogInfo: return 'I';
        case kLogDebug: return 'D';
    }
    return '?';
}

void logWriteV(LogLevel level, const char* tag, const char* fmt, va_list ap) {
    if (!logEnabled(level) || fmt == NULL) {
        return;
    }
    char msg[kLogMaxMessage];
    const int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    if (n < 0) {
        strcpy(msg, "(log format error)");
    } else if (static_cast<size_t>(n) >= sizeof(msg)) {
        memcpy(msg + sizeof(msg) - 4, "...", 4);  // marks truncation, keeps the NUL
    }
    const LogSink sink = g_sink;
    if (sink != NULL) {
        sink(g_sink_ctx, level, tag != NULL ? tag : "", msg);
    } else {
        stderrSink(NULL, level, tag != NULL ? tag : "", msg);
    }
}

void logWrite(LogLevel level, const char* tag, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    logWriteV(level, tag, fmt, ap);
    va_end(ap);
}

}  // namespace platform
}  // namespace carplay
