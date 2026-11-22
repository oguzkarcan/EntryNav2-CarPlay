#include "carplay/platform/sched_policy.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sstream>

#ifdef __linux__
#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace carplay {
namespace platform {

const char* schedPolicyName(int policy) {
#ifdef __linux__
    switch (policy) {
    case SCHED_OTHER: return "SCHED_OTHER";
    case SCHED_FIFO: return "SCHED_FIFO";
    case SCHED_RR: return "SCHED_RR";
#ifdef SCHED_BATCH
    case SCHED_BATCH: return "SCHED_BATCH";
#endif
#ifdef SCHED_IDLE
    case SCHED_IDLE: return "SCHED_IDLE";
#endif
    default: break;
    }
#endif
    return policy < 0 ? "unavailable" : "unknown";
}

bool isRealtimeSchedPolicy(int policy) {
#ifdef __linux__
    return policy == SCHED_FIFO || policy == SCHED_RR;
#else
    (void)policy;
    return false;
#endif
}

SchedPolicyReport normalizeProcessScheduling() {
    SchedPolicyReport r;
#ifdef __linux__
    // SCHED_RESET_ON_FORK may be OR-ed into the returned policy on newer kernels.
    const int raw = sched_getscheduler(0);
#ifdef SCHED_RESET_ON_FORK
    r.policy = raw < 0 ? raw : (raw & ~SCHED_RESET_ON_FORK);
#else
    r.policy = raw;
#endif
    struct sched_param sp;
    std::memset(&sp, 0, sizeof(sp));
    if (sched_getparam(0, &sp) == 0) {
        r.rt_priority = sp.sched_priority;
    }
    errno = 0;
    const int nv = getpriority(PRIO_PROCESS, 0);
    if (errno == 0) {
        r.nice_value = nv;
    }
    r.was_realtime = isRealtimeSchedPolicy(r.policy);
    if (r.was_realtime) {
        r.reset_attempted = true;
        struct sched_param other;
        std::memset(&other, 0, sizeof(other));
        // Lowering RT -> SCHED_OTHER never needs privileges.
        if (sched_setscheduler(0, SCHED_OTHER, &other) == 0) {
            r.reset_ok = true;
        } else {
            r.reset_errno = errno;
        }
    }
    int fd;
    do {
        fd = open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd >= 0) {
        char buf[256];
        ssize_t n;
        do {
            n = read(fd, buf, sizeof(buf) - 1U);
        } while (n < 0 && errno == EINTR);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            std::string line(buf, static_cast<size_t>(n));
            const size_t nl = line.find('\n');
            if (nl != std::string::npos) {
                line.erase(nl);
            }
            r.cgroup = line;
        }
    }
#endif
    return r;
}

std::string formatSchedPolicyReport(const SchedPolicyReport& report) {
    std::ostringstream oss;
    oss << "inherited " << schedPolicyName(report.policy) << " prio=" << report.rt_priority
        << " nice=" << report.nice_value;
    if (report.reset_attempted) {
        if (report.reset_ok) {
            oss << " -> reset to SCHED_OTHER";
        } else {
            oss << " -> reset to SCHED_OTHER FAILED: " << std::strerror(report.reset_errno) << " ("
                << report.reset_errno << ")";
        }
    }
    oss << " cgroup=" << (report.cgroup.empty() ? std::string("?") : report.cgroup);
    return oss.str();
}

}  // namespace platform
}  // namespace carplay
