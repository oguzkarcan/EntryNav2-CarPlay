#ifndef CARPLAY_PLATFORM_DDP_HANDOFF_HPP
#define CARPLAY_PLATFORM_DDP_HANDOFF_HPP

// Non-blocking DDPServer (DistributedDeviceProtocol.service) handoff for /dev/i2c-0.
//
// Visit 3 hardware findings on BMW HU_ENTRYNAV2 (verified 2026-11-21):
//   * DistributedDeviceProtocol.service has KillMode=none, no ExecStop, Restart=no,
//     WatchdogSec=75, User=auxmms, Group=mplayer.
//   * `systemctl stop DistributedDeviceProtocol.service` alone leaves DDPServer alive and
//     holding /dev/i2c-0.
//   * Sending SIGTERM to the verified DDPServer process (.../MediaPlayer/bin/DDPServer)
//     makes it exit cleanly within ~1s, freeing /dev/i2c-0. Never use SIGKILL (-9).
//   * Restarting DDPServer afterward does NOT recover /dev/i2c-0 or Bluetooth audio; only a
//     full `systemctl reboot` restores them. Therefore we never restart DDPServer after handoff
//     and instead record `ddp_needs_reboot` when configured (`ddp_restore=reboot_prompt`).
//
// Everything runs on the single-threaded Reactor using fork/execv + O_NONBLOCK pipe + timer,
// with zero system()/popen() calls and zero blocking sleeps.

#include <stdint.h>

#include <string>
#include <vector>

#include "carplay/platform/reactor.hpp"

namespace carplay {
namespace platform {

enum DdpRestoreMode {
    kDdpRestoreRebootPrompt = 0,
    kDdpRestoreNone = 1
};

/// Parses "reboot_prompt" or "none". Returns false on any other string.
bool parseDdpRestoreMode(const std::string& text, DdpRestoreMode& out);
const char* ddpRestoreModeName(DdpRestoreMode mode);

/// Returns true if `exe_path` resolves to a binary ending in `suffix`
/// (stripping any Linux " (deleted)" suffix from /proc/<pid>/exe).
bool isDdpServerExePath(const std::string& exe_path, const std::string& suffix);

struct DdpProcHolder {
    int64_t pid;
    std::string exe_or_comm;

    DdpProcHolder() : pid(0) {}
    DdpProcHolder(int64_t p, const std::string& label) : pid(p), exe_or_comm(label) {}
};

struct DdpHandoffConfig {
    bool enabled;                  // default: false (opt-in)
    std::string systemctl_path;    // default: "/bin/systemctl"
    std::string service_name;      // default: "DistributedDeviceProtocol.service"
    std::string ddp_exe_suffix;    // default: "/MediaPlayer/bin/DDPServer"
    std::string proc_root;         // default: "/proc"
    std::string i2c_device_path;   // default: "/dev/i2c-0"
    int64_t wait_exit_timeout_ms;  // clamped to [50, 5000], default: 5000
    int64_t poll_interval_ms;      // default: 50
    DdpRestoreMode restore_mode;   // default: kDdpRestoreRebootPrompt
    // Visit 10: the head unit reset ~5.5-6.5 min after DDPServer was stopped (3 data points), so
    // DDPServer is only kept down while /dev/i2c-0 is needed (conf `ddp_lend_back`, default 1).
    bool lend_back;                // restart DDPServer when MFi is no longer needed
    int64_t max_stopped_ms;        // hard ceiling per stop window (conf `ddp_max_stopped_sec`)
    int64_t idle_lend_ms;          // restart after this long with no wired session in progress
    int64_t active_lend_ms;        // restart this long after the AirPlay session became active
    int64_t restart_timeout_ms;    // bound for `systemctl start`

    DdpHandoffConfig()
        : enabled(false),
          systemctl_path("/bin/systemctl"),
          service_name("DistributedDeviceProtocol.service"),
          ddp_exe_suffix("/MediaPlayer/bin/DDPServer"),
          proc_root("/proc"),
          i2c_device_path("/dev/i2c-0"),
          wait_exit_timeout_ms(5000),
          poll_interval_ms(50),
          restore_mode(kDdpRestoreRebootPrompt),
          lend_back(false),
          max_stopped_ms(180000),
          idle_lend_ms(15000),
          active_lend_ms(2000),
          restart_timeout_ms(15000) {}
};

/// OS process & /proc inspection boundary for host fake injection.
class DdpHandoffOps {
public:
    virtual ~DdpHandoffOps() {}

    /// Spawns `systemctl_path stop service_name` non-blockingly via fork/execv.
    /// `pipe_fd_out` may be -1 in test doubles that poll solely via pollSystemctlStop().
    virtual bool startSystemctlStop(const std::string& systemctl_path,
                                    const std::string& service_name,
                                    int64_t& child_pid_out,
                                    int& pipe_fd_out,
                                    std::string& error_out) = 0;

    /// Visit 10: spawns `systemctl_path start service_name` the same way (default: unsupported,
    /// so older test doubles keep compiling). Polled with pollSystemctlStop() / cleaned up with
    /// cleanupSystemctlStop(), which are verb-agnostic.
    virtual bool startSystemctlStart(const std::string& systemctl_path,
                                     const std::string& service_name,
                                     int64_t& child_pid_out,
                                     int& pipe_fd_out,
                                     std::string& error_out) {
        (void)systemctl_path;
        (void)service_name;
        child_pid_out = -1;
        pipe_fd_out = -1;
        error_out = "systemctl start not supported by this DdpHandoffOps";
        return false;
    }

    /// Non-blocking waitpid(WNOHANG) check for the systemctl child process.
    virtual bool pollSystemctlStop(int64_t child_pid,
                                   bool& exited_out,
                                   int& exit_code_out,
                                   std::string& error_out) = 0;

    /// Best-effort cleanup of an in-flight systemctl child/pipe (on timeout or cancel()).
    virtual void cleanupSystemctlStop(int64_t& child_pid_inout, int& pipe_fd_inout) = 0;

    /// Finds live non-zombie PIDs in `proc_root` whose /proc/<pid>/exe ends with `exe_suffix`.
    virtual bool findDdpServerPids(const std::string& proc_root,
                                   const std::string& exe_suffix,
                                   std::vector<int64_t>& pids_out,
                                   std::string& error_out) = 0;

    /// Sends SIGTERM (never SIGKILL) to `pid`.
    virtual bool sendSigTerm(int64_t pid, int& errno_out) = 0;

    /// Finds live PIDs in `proc_root` (excluding self) holding any open fd on `i2c_device_path`.
    virtual bool findI2cHolders(const std::string& proc_root,
                                const std::string& i2c_device_path,
                                std::vector<DdpProcHolder>& holders_out,
                                std::string& error_out) = 0;
};

class PosixDdpHandoffOps : public DdpHandoffOps {
public:
    virtual bool startSystemctlStop(const std::string& systemctl_path,
                                    const std::string& service_name,
                                    int64_t& child_pid_out,
                                    int& pipe_fd_out,
                                    std::string& error_out);

    virtual bool startSystemctlStart(const std::string& systemctl_path,
                                     const std::string& service_name,
                                     int64_t& child_pid_out,
                                     int& pipe_fd_out,
                                     std::string& error_out);

    virtual bool pollSystemctlStop(int64_t child_pid,
                                   bool& exited_out,
                                   int& exit_code_out,
                                   std::string& error_out);

    virtual void cleanupSystemctlStop(int64_t& child_pid_inout, int& pipe_fd_inout);

    virtual bool findDdpServerPids(const std::string& proc_root,
                                   const std::string& exe_suffix,
                                   std::vector<int64_t>& pids_out,
                                   std::string& error_out);

    virtual bool sendSigTerm(int64_t pid, int& errno_out);

    virtual bool findI2cHolders(const std::string& proc_root,
                                const std::string& i2c_device_path,
                                std::vector<DdpProcHolder>& holders_out,
                                std::string& error_out);
};

/// Writes the persistent/runtime reboot-required marker file atomically (`ddp_needs_reboot=1`).
bool writeDdpNeedsRebootFile(const std::string& path, const std::string& reason);

/// Non-blocking Reactor-driven handoff state machine.
class DdpHandoff {
public:
    class Callback {
    public:
        virtual ~Callback() {}
        virtual void onDdpHandoffFinished(bool ok,
                                          bool did_stop_ddp,
                                          const std::string& detail) = 0;
        /// Visit 10: result of beginRestart(). `ddp_pids` = live DDPServer processes afterwards,
        /// `ddp_holds_i2c` = one of them has the I2C device open (we must stop it again before
        /// the next MFi operation).
        virtual void onDdpRestartFinished(bool ok,
                                          size_t ddp_pids,
                                          bool ddp_holds_i2c,
                                          const std::string& detail) {
            (void)ok;
            (void)ddp_pids;
            (void)ddp_holds_i2c;
            (void)detail;
        }
    };

    DdpHandoff(Reactor& reactor, const DdpHandoffConfig& config, DdpHandoffOps* ops_override = NULL);
    ~DdpHandoff();

    /// Begins the asynchronous handoff sequence. Result is delivered once via `callback`
    /// (unless `cancel()` is called first).
    bool begin(Callback* callback);

    /// Visit 10: asynchronously runs `systemctl start <service>` (bounded by `restart_timeout_ms`,
    /// SIGTERM-only cleanup), then reports the live DDPServer PIDs and whether DDPServer holds the
    /// I2C device via Callback::onDdpRestartFinished(). Returns false if busy.
    bool beginRestart(Callback* callback, int64_t restart_timeout_ms = 15000);

    /// Spawns `systemctl start <service>` and does not wait (daemon exit path, never blocks).
    void startServiceDetached();

    /// Aborts any in-flight systemctl/wait sequence without delivering a completion callback.
    void cancel();

    bool isRunning() const { return state_ != kIdle; }

private:
    DdpHandoff(const DdpHandoff&);
    DdpHandoff& operator=(const DdpHandoff&);

    enum State {
        kIdle = 0,
        kStoppingService = 1,
        kWaitingExit = 2,
        kStartingService = 3
    };

    class PipeHandler : public IoHandler {
    public:
        explicit PipeHandler(DdpHandoff* owner) : owner_(owner) {}
        virtual void onReadable() { owner_->handlePipeEvent(false); }
        virtual void onError() { owner_->handlePipeEvent(true); }

    private:
        DdpHandoff* owner_;
    };

    class PollTimer : public TimerHandler {
    public:
        explicit PollTimer(DdpHandoff* owner) : owner_(owner) {}
        virtual void onTimer(uint32_t timer_id) { owner_->handleTimer(timer_id); }

    private:
        DdpHandoff* owner_;
    };

    void handlePipeEvent(bool is_error);
    void handleTimer(uint32_t timer_id);
    void checkSystemctlAndAdvance();
    void terminateDdpAndVerifyBus();
    void evaluateWaitExit();
    void finish(bool ok, const std::string& detail);
    void checkRestartAndFinish();
    void finishRestart(bool ok, const std::string& detail);
    void cleanupAsyncResources();
    int64_t effectiveTimeoutMs() const;
    int64_t effectivePollMs() const;

    Reactor& reactor_;
    DdpHandoffConfig config_;
    PosixDdpHandoffOps default_ops_;
    DdpHandoffOps* ops_;

    Callback* callback_;
    State state_;
    int64_t systemctl_pid_;
    int systemctl_fd_;
    bool systemctl_registered_;
    uint32_t timer_id_;
    int64_t deadline_ns_;
    bool saw_ddp_before_stop_;
    bool sent_sigterm_;
    std::vector<int64_t> signalled_pids_;

    PipeHandler pipe_handler_;
    PollTimer poll_timer_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_DDP_HANDOFF_HPP
