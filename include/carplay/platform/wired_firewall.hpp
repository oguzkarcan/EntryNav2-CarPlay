#ifndef CARPLAY_PLATFORM_WIRED_FIREWALL_HPP
#define CARPLAY_PLATFORM_WIRED_FIREWALL_HPP

// Scoped netfilter hole for the wired CarPlay TAP interface (Visit 7).
//
// HU_ENTRYNAV2 boots with `ip6tables` INPUT/FORWARD/OUTPUT policy DROP and only `lo` accepted
// (iptables.service / iptables-firewall.service). Wired CarPlay runs over IPv6 link-local on our
// CDC-NCM TAP (`carplay0`): NDP, MLD, mDNS (UDP 5353), AirPlay control (TCP 7000), event/data
// TCP ports and RTP/timing UDP ports, all negotiated dynamically. With the BMW policy every packet
// the kernel tries to send on carplay0 is dropped in OUTPUT, so the iPhone never reaches our
// AirPlay server (Visit 7: carplay0 RX/TX 0 bytes, `wired handoff timeout` after 30 s).
//
// BMW's own CARPLAY.service does the same for wireless CarPlay: its ExecStartPost appends
// `iptables -A INPUT -i wlan0 ... -j ACCEPT` rules. We follow that precedent but stay strictly
// additive and scoped:
//   * two dedicated chains, ENTRYCARPLAY_IN (`-i carplay0 -j ACCEPT`) and ENTRYCARPLAY_OUT
//     (`-o carplay0 -j ACCEPT`), jumped to from position 1 of INPUT / OUTPUT;
//   * only our own chains are ever flushed or deleted; BMW chains and policies are never flushed,
//     replaced or changed (we only insert/delete our single jump rule in INPUT and OUTPUT);
//   * no `-m comment` (xt_comment is not in the target's module list), the chain name is the
//     marker;
//   * idempotent: setup deletes any previous jump rules before inserting one at position 1, and
//     re-creates our chains from scratch;
//   * opened when a wired session starts (before carplay0 comes up), closed when it ends, on
//     give-up and at daemon exit; stale rules are removed at carplayd startup, by the systemd unit
//     (ExecStopPost) and by uninstall.sh. Netfilter rules are not persistent across reboots.
//
// Every command runs via fork/execv (no shell) with a bounded per-command timeout, driven by
// Reactor timers so the reactor never blocks; each command line and its exit code are logged.

#include <stdint.h>

#include <deque>
#include <string>
#include <vector>

#include "carplay/platform/reactor.hpp"

namespace carplay {
namespace platform {

namespace wired_firewall {
static const char* const kChainIn = "ENTRYCARPLAY_IN";
static const char* const kChainOut = "ENTRYCARPLAY_OUT";
static const char* const kDefaultInterface = "carplay0";
// alpha.9: wireless CarPlay hole on the AP interface (wlan0 for the car-native AP, wlan1 for
// hostapd). Separate chains so the wired and wireless holes never clobber each other.
static const char* const kWirelessChainIn = "ENTRYCARPLAY_WIN";
static const char* const kWirelessChainOut = "ENTRYCARPLAY_WOUT";
static const char* const kTouchChain = "ENTRYCARPLAY_TOUCH";
}  // namespace wired_firewall

/// alpha.9: defaults for the wireless AP hole (enabled, IPv6 + IPv4, ENTRYCARPLAY_WIN/WOUT, no
/// linger). IPv6 is needed because the HU's ip6tables policy is DROP with nothing accepted on
/// wlan0 (wireless CarPlay runs AirPlay over IPv6 link-local); IPv4 because BMW's CARPLAY.service
/// wlan0 rules cover only fixed ports and 49152:65535 while our ephemeral AirPlay data ports come
/// from ip_local_port_range (32768..), and the hostapd backend's udhcpd needs DHCP (UDP 67).
struct WiredFirewallConfig;
WiredFirewallConfig makeWirelessFirewallConfig();

/// The other way round: a rule that drops the touchscreen's packets before iDrive gets them, while CarPlay has the
/// screen. EvoTouch reads them from an AF_PACKET socket, which is served first. Only for a car without our menu
/// (#110); with it, the plugin switches iDrive's touchscreen off itself (idrive_touch.hpp).
WiredFirewallConfig makeTouchFirewallConfig(uint16_t touch_port);

enum FirewallCmdKind {
    kFwCmdMustSucceed = 0,   // non-zero exit fails the sequence (retried a bounded number of times)
    kFwCmdMayFail = 1,       // non-zero exit is logged and ignored (e.g. -N on an existing chain)
    kFwCmdRepeatUntilFail = 2  // repeated until a non-zero exit (bounded): deletes every duplicate
};

struct FirewallCommand {
    std::vector<std::string> argv;  // argv[0] is the absolute binary path
    FirewallCmdKind kind;

    FirewallCommand() : kind(kFwCmdMustSucceed) {}
    std::string toString() const;
};

struct WiredFirewallConfig {
    bool enabled;
    bool ipv6;                       // ip6tables (wired CarPlay is IPv6 link-local only)
    bool ipv4;                       // iptables (off by default; carplay0 has no IPv4 address)
    std::string ip6tables_path;      // empty: first executable of ip6tables_candidates
    std::string iptables_path;       // empty: first executable of iptables_candidates
    std::vector<std::string> ip6tables_candidates;
    std::vector<std::string> iptables_candidates;
    std::string interface_name;      // default "carplay0"
    std::string chain_in;            // default ENTRYCARPLAY_IN
    std::string chain_out;           // default ENTRYCARPLAY_OUT
    uint16_t drop_udp_port;          // not 0: chain_in drops this port on every interface, nothing else
    int command_timeout_ms;          // per command (default 3000)
    int poll_interval_ms;            // child poll period (default 20)
    int must_succeed_retries;        // extra attempts for a failed must-succeed command (default 2)
    int retry_delay_ms;              // delay before such a retry (default 250)
    int max_delete_repeats;          // bound for repeat-until-fail commands (default 8)
    int close_linger_ms;             // default delay before closing after a session ends (2000)

    WiredFirewallConfig();
};

/// Resolves the binary for one family: `explicit_path` if non-empty, else the first candidate
/// accepted by `is_executable`. Returns an empty string if none is found.
typedef bool (*FirewallExecutableProbe)(const std::string& path);
std::string resolveFirewallBinary(const std::string& explicit_path,
                                  const std::vector<std::string>& candidates,
                                  FirewallExecutableProbe is_executable);
bool firewallPathIsExecutable(const std::string& path);

/// Command sequences (pure; host-testable). `binary` is the resolved ip6tables/iptables path.
std::vector<FirewallCommand> buildFirewallSetupCommands(const WiredFirewallConfig& cfg,
                                                        const std::string& binary);
std::vector<FirewallCommand> buildFirewallTeardownCommands(const WiredFirewallConfig& cfg,
                                                           const std::string& binary);

/// Process boundary (fork/execv/waitpid) for host fake injection.
class FirewallExecOps {
public:
    virtual ~FirewallExecOps() {}

    /// Starts argv[0] with argv (no shell); stdout+stderr go to a non-blocking pipe.
    virtual bool spawn(const std::vector<std::string>& argv,
                       int64_t& pid_out,
                       int& fd_out,
                       std::string& error_out) = 0;

    /// Non-blocking: appends available output (bounded by the caller) and checks waitpid(WNOHANG).
    /// exit_code_out is the exit status, 128+signal for a signalled child.
    virtual bool poll(int64_t pid,
                      int fd,
                      bool& exited_out,
                      int& exit_code_out,
                      std::string& output_inout,
                      std::string& error_out) = 0;

    /// Sends SIGTERM (never SIGKILL).
    virtual void terminate(int64_t pid) = 0;

    /// Closes the pipe and reaps the child if it already exited. Returns true when the child is
    /// fully reaped (or pid <= 0); false leaves an orphan the caller keeps reaping.
    virtual bool release(int64_t pid, int& fd_inout) = 0;
};

class PosixFirewallExecOps : public FirewallExecOps {
public:
    virtual bool spawn(const std::vector<std::string>& argv,
                       int64_t& pid_out,
                       int& fd_out,
                       std::string& error_out);
    virtual bool poll(int64_t pid,
                      int fd,
                      bool& exited_out,
                      int& exit_code_out,
                      std::string& output_inout,
                      std::string& error_out);
    virtual void terminate(int64_t pid);
    virtual bool release(int64_t pid, int& fd_inout);
};

enum FirewallState {
    kFirewallUnknown = 0,   // never cleaned this run (stale rules may exist)
    kFirewallClosed = 1,
    kFirewallOpen = 2,
    kFirewallFailed = 3     // last sequence failed; the next request retries
};

const char* firewallStateName(FirewallState s);

/// Reactor-driven reconciler: requestOpen()/requestClose() set the desired state, and the object
/// runs one command sequence at a time until the installed state matches. Not thread-safe
/// (Reactor thread only).
class WiredFirewall {
public:
    WiredFirewall(Reactor& reactor, const WiredFirewallConfig& config,
                  FirewallExecOps* ops_override = NULL);
    ~WiredFirewall();

    /// Resolves binaries and queues the stale-rule cleanup. false if disabled or no binary found
    /// (logged); the object then stays inert.
    bool start();

    /// Desired state: open. Cancels a pending (lingering) close.
    void requestOpen(const char* reason);
    /// Desired state: closed after `linger_ms` (< 0: config close_linger_ms; 0: immediately).
    void requestClose(const char* reason, int linger_ms = -1);

    /// Daemon exit: aborts the in-flight command (SIGTERM, short wait) and, unless the installed
    /// state is known closed, runs the teardown synchronously within `budget_ms`. Afterwards the
    /// object is inert. Safe to call twice.
    void stopSync(int budget_ms);

    /// `carplayd --firewall-cleanup` / crash recovery without a running reactor loop: resolves
    /// the binaries and synchronously runs the teardown commands (bounded by `budget_ms`).
    /// Returns true when every command completed (absent chains are not an error).
    bool cleanupSync(int budget_ms);

    bool active() const { return started_; }
    bool busy() const { return running_ != kSeqNone; }
    bool wantOpen() const { return desired_open_; }
    FirewallState state() const { return state_; }
    const std::string& ip6tablesPath() const { return ip6tables_; }
    const std::string& iptablesPath() const { return iptables_; }
    uint32_t commandsRun() const { return commands_run_; }
    uint32_t sequencesFailed() const { return sequences_failed_; }

private:
    WiredFirewall(const WiredFirewall&);
    WiredFirewall& operator=(const WiredFirewall&);

    enum Sequence { kSeqNone = 0, kSeqSetup = 1, kSeqTeardown = 2 };

    class Timer : public TimerHandler {
    public:
        explicit Timer(WiredFirewall* owner) : owner_(owner) {}
        virtual void onTimer(uint32_t timer_id) { owner_->handleTimer(timer_id); }

    private:
        WiredFirewall* owner_;
    };

    void handleTimer(uint32_t timer_id);
    void resolveBinaries();
    void reconcile();
    void beginSequence(Sequence seq);
    void startNextCommand();
    void pollChild();
    void onCommandExited(int exit_code, bool spawn_failed);
    void finishSequence(bool ok, const std::string& detail);
    void schedulePoll(int delay_ms);
    void cancelPollTimer();
    void abortChild();
    void reapOrphans();
    std::vector<FirewallCommand> buildSequence(Sequence seq) const;
    bool runSequenceSync(const std::vector<FirewallCommand>& cmds, int64_t deadline_ms);
    int64_t nowMs() const;

    Reactor& reactor_;
    WiredFirewallConfig config_;
    PosixFirewallExecOps default_ops_;
    FirewallExecOps* ops_;
    bool started_;
    std::string ip6tables_;
    std::string iptables_;

    bool desired_open_;
    FirewallState state_;
    Sequence running_;
    std::string pending_reason_;
    std::deque<FirewallCommand> queue_;
    FirewallCommand current_;
    int current_attempt_;
    int current_repeats_;
    int64_t child_pid_;
    int child_fd_;
    int64_t child_started_ms_;
    bool child_terminating_;
    int64_t child_term_ms_;
    std::string child_output_;
    bool sequence_ok_;
    std::string sequence_error_;
    bool rollback_pending_;

    uint32_t poll_timer_;
    uint32_t close_timer_;
    std::vector<int64_t> orphans_;
    uint32_t commands_run_;
    uint32_t sequences_failed_;
    Timer timer_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_WIRED_FIREWALL_HPP
