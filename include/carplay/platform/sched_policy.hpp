#ifndef CARPLAY_PLATFORM_SCHED_POLICY_HPP
#define CARPLAY_PLATFORM_SCHED_POLICY_HPP

// carplayd is spawned by HmiMain3D (posix_spawn from an HMI plugin thread). Linux children inherit
// the parent thread's scheduling policy, so an HMI thread running SCHED_FIFO/SCHED_RR would make
// every carplayd thread real-time in the HMI's RT cgroup (visit 5: "RT throttling activated
// cgSystem/cgUserThree/cgInteraction"). carplayd never needs RT: it is reactor/poll() driven.
// normalizeProcessScheduling() records the inherited policy and drops RT to SCHED_OTHER before
// any thread is created (threads inherit the main thread's policy afterwards).

#include <string>

namespace carplay {
namespace platform {

struct SchedPolicyReport {
    int policy;          // sched_getscheduler(0), -1 when unavailable
    int rt_priority;     // sched_param.sched_priority
    int nice_value;      // getpriority(PRIO_PROCESS, 0)
    bool was_realtime;
    bool reset_attempted;
    bool reset_ok;
    int reset_errno;
    std::string cgroup;  // first line of /proc/self/cgroup (diagnostic, may be empty)

    SchedPolicyReport()
        : policy(-1),
          rt_priority(0),
          nice_value(0),
          was_realtime(false),
          reset_attempted(false),
          reset_ok(false),
          reset_errno(0) {}
};

const char* schedPolicyName(int policy);
bool isRealtimeSchedPolicy(int policy);

/// Reads the calling thread's policy; if it is SCHED_FIFO/SCHED_RR, switches it to SCHED_OTHER.
/// Call once at the top of main(), before any thread is spawned.
SchedPolicyReport normalizeProcessScheduling();

std::string formatSchedPolicyReport(const SchedPolicyReport& report);

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_SCHED_POLICY_HPP
