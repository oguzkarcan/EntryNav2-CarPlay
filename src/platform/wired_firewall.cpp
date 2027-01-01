#include "carplay/platform/wired_firewall.hpp"

#include <errno.h>
#include <stddef.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"

namespace carplay {
namespace platform {

namespace {

const char* const kTag = "firewall";
const size_t kMaxCapturedOutput = 512U;
const int kTerminateGraceMs = 1000;
const int kExecFailedExit = 127;

void sleepMillis(int ms) {
    if (ms <= 0) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

std::string oneLine(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n' || c == '\r') {
            if (!out.empty() && out[out.size() - 1] != ' ') {
                out += " | ";
            }
        } else if (static_cast<unsigned char>(c) < 0x20U) {
            out += '?';
        } else {
            out += c;
        }
    }
    while (!out.empty() && (out[out.size() - 1] == ' ' || out[out.size() - 1] == '|')) {
        out.erase(out.size() - 1);
    }
    return out;
}

FirewallCommand makeCmd(const std::string& binary, FirewallCmdKind kind, const char* a0,
                        const char* a1 = NULL, const char* a2 = NULL, const char* a3 = NULL,
                        const char* a4 = NULL, const char* a5 = NULL, const char* a6 = NULL,
                        const char* a7 = NULL) {
    FirewallCommand cmd;
    cmd.kind = kind;
    cmd.argv.push_back(binary);
    const char* args[] = {a0, a1, a2, a3, a4, a5, a6, a7};
    for (size_t i = 0; i < sizeof(args) / sizeof(args[0]); ++i) {
        if (args[i] == NULL) {
            break;
        }
        cmd.argv.push_back(args[i]);
    }
    return cmd;
}

bool setCloexec(int fd) {
    const int flags = fcntl(fd, F_GETFD, 0);
    return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

bool setNonBlock(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

}  // namespace

std::string FirewallCommand::toString() const {
    std::string out;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i != 0U) {
            out += ' ';
        }
        out += argv[i];
    }
    return out;
}

WiredFirewallConfig makeWirelessFirewallConfig() {
    WiredFirewallConfig c;
    c.enabled = true;
    c.ipv6 = true;
    c.ipv4 = true;
    c.interface_name = "wlan0";
    c.chain_in = wired_firewall::kWirelessChainIn;
    c.chain_out = wired_firewall::kWirelessChainOut;
    c.close_linger_ms = 0;
    return c;
}

WiredFirewallConfig makeTouchFirewallConfig(uint16_t touch_port) {
    WiredFirewallConfig c;
    c.enabled = true;
    c.ipv6 = false;
    c.ipv4 = true;
    c.interface_name = "every interface";  // for the log only
    c.chain_in = wired_firewall::kTouchChain;
    c.chain_out.clear();
    c.drop_udp_port = touch_port;
    c.close_linger_ms = 0;
    return c;
}

WiredFirewallConfig::WiredFirewallConfig()
    : enabled(false),
      ipv6(true),
      ipv4(false),
      ip6tables_path(),
      iptables_path(),
      ip6tables_candidates(),
      iptables_candidates(),
      interface_name(wired_firewall::kDefaultInterface),
      chain_in(wired_firewall::kChainIn),
      chain_out(wired_firewall::kChainOut),
      drop_udp_port(0U),
      command_timeout_ms(3000),
      poll_interval_ms(20),
      must_succeed_retries(2),
      retry_delay_ms(250),
      max_delete_repeats(8),
      close_linger_ms(2000) {
    // BMW CARPLAY.service uses /usr/sbin/iptables; ip6tables ships next to it.
    ip6tables_candidates.push_back("/usr/sbin/ip6tables");
    ip6tables_candidates.push_back("/sbin/ip6tables");
    ip6tables_candidates.push_back("/usr/bin/ip6tables");
    iptables_candidates.push_back("/usr/sbin/iptables");
    iptables_candidates.push_back("/sbin/iptables");
    iptables_candidates.push_back("/usr/bin/iptables");
}

bool firewallPathIsExecutable(const std::string& path) {
    if (path.empty() || path[0] != '/') {
        return false;
    }
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    return access(path.c_str(), X_OK) == 0;
}

std::string resolveFirewallBinary(const std::string& explicit_path,
                                  const std::vector<std::string>& candidates,
                                  FirewallExecutableProbe is_executable) {
    if (!explicit_path.empty()) {
        return (is_executable == NULL || is_executable(explicit_path)) ? explicit_path
                                                                       : std::string();
    }
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (is_executable == NULL || is_executable(candidates[i])) {
            return candidates[i];
        }
    }
    return std::string();
}

std::vector<FirewallCommand> buildFirewallSetupCommands(const WiredFirewallConfig& cfg,
                                                        const std::string& bin) {
    std::vector<FirewallCommand> out;
    const char* in = cfg.chain_in.c_str();
    const char* outc = cfg.chain_out.c_str();
    const char* ifn = cfg.interface_name.c_str();
    if (cfg.drop_udp_port != 0U) {
        char port[8];
        snprintf(port, sizeof(port), "%u", static_cast<unsigned>(cfg.drop_udp_port));
        out.push_back(makeCmd(bin, kFwCmdMayFail, "-N", in));
        out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-F", in));
        out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-A", in, "-p", "udp", "--dport", port, "-j", "DROP"));
        out.push_back(makeCmd(bin, kFwCmdRepeatUntilFail, "-D", "INPUT", "-j", in));
        out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-I", "INPUT", "1", "-j", in));
        return out;
    }
    // Our chains, re-created from scratch (idempotent; never touches BMW chains).
    out.push_back(makeCmd(bin, kFwCmdMayFail, "-N", in));
    out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-F", in));
    out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-A", in, "-i", ifn, "-j", "ACCEPT"));
    out.push_back(makeCmd(bin, kFwCmdMayFail, "-N", outc));
    out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-F", outc));
    out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-A", outc, "-o", ifn, "-j", "ACCEPT"));
    // Exactly one jump at position 1 of INPUT / OUTPUT, ahead of BMW's filter chains.
    out.push_back(makeCmd(bin, kFwCmdRepeatUntilFail, "-D", "INPUT", "-j", in));
    out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-I", "INPUT", "1", "-j", in));
    out.push_back(makeCmd(bin, kFwCmdRepeatUntilFail, "-D", "OUTPUT", "-j", outc));
    out.push_back(makeCmd(bin, kFwCmdMustSucceed, "-I", "OUTPUT", "1", "-j", outc));
    return out;
}

std::vector<FirewallCommand> buildFirewallTeardownCommands(const WiredFirewallConfig& cfg,
                                                           const std::string& bin) {
    std::vector<FirewallCommand> out;
    const char* in = cfg.chain_in.c_str();
    const char* outc = cfg.chain_out.c_str();
    if (cfg.drop_udp_port != 0U) {
        // Emptied first and again at the end: one refused command must not leave iDrive without touch.
        out.push_back(makeCmd(bin, kFwCmdMayFail, "-F", in));
        out.push_back(makeCmd(bin, kFwCmdRepeatUntilFail, "-D", "INPUT", "-j", in));
        out.push_back(makeCmd(bin, kFwCmdMayFail, "-F", in));
        out.push_back(makeCmd(bin, kFwCmdMayFail, "-X", in));
        return out;
    }
    out.push_back(makeCmd(bin, kFwCmdRepeatUntilFail, "-D", "INPUT", "-j", in));
    out.push_back(makeCmd(bin, kFwCmdRepeatUntilFail, "-D", "OUTPUT", "-j", outc));
    out.push_back(makeCmd(bin, kFwCmdMayFail, "-F", in));
    out.push_back(makeCmd(bin, kFwCmdMayFail, "-X", in));
    out.push_back(makeCmd(bin, kFwCmdMayFail, "-F", outc));
    out.push_back(makeCmd(bin, kFwCmdMayFail, "-X", outc));
    return out;
}

// ------------------------------------------------------------------------------------------------
// PosixFirewallExecOps
// ------------------------------------------------------------------------------------------------

bool PosixFirewallExecOps::spawn(const std::vector<std::string>& argv,
                                 int64_t& pid_out,
                                 int& fd_out,
                                 std::string& error_out) {
    pid_out = -1;
    fd_out = -1;
    if (argv.empty() || argv[0].empty() || argv[0][0] != '/') {
        error_out = "firewall binary path is empty or not absolute";
        return false;
    }
    // Everything the child needs is prepared before fork(): the child only calls
    // async-signal-safe functions (open/dup2/close/execv/_exit).
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1U);
    for (size_t i = 0; i < argv.size(); ++i) {
        cargv.push_back(const_cast<char*>(argv[i].c_str()));
    }
    cargv.push_back(NULL);

    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) != 0) {
        error_out = std::string("pipe failed: ") + strerror(errno);
        return false;
    }
    if (!setCloexec(pipefd[0]) || !setCloexec(pipefd[1]) || !setNonBlock(pipefd[0])) {
        const int saved = errno;
        close(pipefd[0]);
        close(pipefd[1]);
        error_out = std::string("fcntl on firewall pipe failed: ") + strerror(saved);
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        const int saved = errno;
        close(pipefd[0]);
        close(pipefd[1]);
        error_out = std::string("fork failed: ") + strerror(saved);
        return false;
    }
    if (pid == 0) {
        const int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
        }
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        // Do not leak USB / socket / DRM descriptors into ip6tables.
        for (int fd = STDERR_FILENO + 1; fd < 1024; ++fd) {
            close(fd);
        }
        execv(cargv[0], &cargv[0]);
        _exit(kExecFailedExit);
    }
    close(pipefd[1]);
    pid_out = static_cast<int64_t>(pid);
    fd_out = pipefd[0];
    return true;
}

bool PosixFirewallExecOps::poll(int64_t pid,
                                int fd,
                                bool& exited_out,
                                int& exit_code_out,
                                std::string& output_inout,
                                std::string& error_out) {
    exited_out = false;
    exit_code_out = -1;
    if (fd >= 0) {
        for (int i = 0; i < 16; ++i) {
            char buf[256];
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                const size_t room = output_inout.size() < kMaxCapturedOutput
                                        ? kMaxCapturedOutput - output_inout.size()
                                        : 0U;
                output_inout.append(buf, static_cast<size_t>(n) < room ? static_cast<size_t>(n)
                                                                       : room);
                continue;
            }
            break;  // 0 = EOF, <0 = EAGAIN/EINTR/error: nothing more right now
        }
    }
    if (pid <= 0) {
        error_out = "invalid firewall child pid";
        return false;
    }
    int status = 0;
    const pid_t r = waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
    if (r == 0) {
        return true;
    }
    if (r < 0) {
        if (errno == EINTR) {
            return true;
        }
        error_out = std::string("waitpid failed: ") + strerror(errno);
        return false;
    }
    exited_out = true;
    if (WIFEXITED(status)) {
        exit_code_out = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        exit_code_out = 128 + WTERMSIG(status);
    } else {
        exit_code_out = 1;
    }
    return true;
}

void PosixFirewallExecOps::terminate(int64_t pid) {
    if (pid > 0) {
        kill(static_cast<pid_t>(pid), SIGTERM);
    }
}

bool PosixFirewallExecOps::release(int64_t pid, int& fd_inout) {
    if (fd_inout >= 0) {
        close(fd_inout);
        fd_inout = -1;
    }
    if (pid <= 0) {
        return true;
    }
    int status = 0;
    const pid_t r = waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
    return r == static_cast<pid_t>(pid) || (r < 0 && errno == ECHILD);
}

// ------------------------------------------------------------------------------------------------
// WiredFirewall
// ------------------------------------------------------------------------------------------------

const char* firewallStateName(FirewallState s) {
    switch (s) {
        case kFirewallUnknown: return "unknown";
        case kFirewallClosed: return "closed";
        case kFirewallOpen: return "open";
        case kFirewallFailed: return "failed";
    }
    return "?";
}

WiredFirewall::WiredFirewall(Reactor& reactor, const WiredFirewallConfig& config,
                             FirewallExecOps* ops_override)
    : reactor_(reactor),
      config_(config),
      default_ops_(),
      ops_(ops_override != NULL ? ops_override : &default_ops_),
      started_(false),
      desired_open_(false),
      state_(kFirewallUnknown),
      running_(kSeqNone),
      current_attempt_(0),
      current_repeats_(0),
      child_pid_(-1),
      child_fd_(-1),
      child_started_ms_(0),
      child_terminating_(false),
      child_term_ms_(0),
      sequence_ok_(true),
      rollback_pending_(false),
      poll_timer_(Reactor::kNoTimer),
      close_timer_(Reactor::kNoTimer),
      commands_run_(0U),
      sequences_failed_(0U),
      timer_(this) {
    if (config_.command_timeout_ms <= 0) {
        config_.command_timeout_ms = 3000;
    }
    if (config_.poll_interval_ms <= 0) {
        config_.poll_interval_ms = 20;
    }
    if (config_.max_delete_repeats <= 0) {
        config_.max_delete_repeats = 1;
    }
    if (config_.must_succeed_retries < 0) {
        config_.must_succeed_retries = 0;
    }
    if (config_.close_linger_ms < 0) {
        config_.close_linger_ms = 0;
    }
}

WiredFirewall::~WiredFirewall() {
    if (started_) {
        stopSync(2000);
    }
    cancelPollTimer();
    if (close_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(close_timer_);
        close_timer_ = Reactor::kNoTimer;
    }
    reapOrphans();
}

int64_t WiredFirewall::nowMs() const { return reactor_.now() / 1000000LL; }

void WiredFirewall::resolveBinaries() {
    ip6tables_.clear();
    iptables_.clear();
    if (config_.ipv6) {
        ip6tables_ = resolveFirewallBinary(config_.ip6tables_path, config_.ip6tables_candidates,
                                           &firewallPathIsExecutable);
    }
    if (config_.ipv4) {
        iptables_ = resolveFirewallBinary(config_.iptables_path, config_.iptables_candidates,
                                          &firewallPathIsExecutable);
    }
}

bool WiredFirewall::start() {
    if (started_) {
        return true;
    }
    if (!config_.enabled) {
        CARPLAY_LOG_INFO(kTag, "wired firewall hole disabled (wired_firewall=0)");
        return false;
    }
    resolveBinaries();
    if (ip6tables_.empty() && iptables_.empty()) {
        CARPLAY_LOG_WARN(kTag,
                         "no ip6tables%s binary found; wired CarPlay traffic on %s stays subject "
                         "to the head unit's netfilter policy",
                         config_.ipv4 ? "/iptables" : "", config_.interface_name.c_str());
        return false;
    }
    if (config_.ipv6 && ip6tables_.empty()) {
        CARPLAY_LOG_WARN(kTag, "ip6tables not found; only IPv4 rules will be managed");
    }
    if (config_.ipv4 && iptables_.empty()) {
        CARPLAY_LOG_WARN(kTag, "iptables not found; only IPv6 rules will be managed");
    }
    started_ = true;
    CARPLAY_LOG_INFO(kTag,
                     "managing %s/%s for -i/-o %s (ip6tables=%s iptables=%s); removing stale "
                     "rules first",
                     config_.chain_in.c_str(), config_.chain_out.c_str(),
                     config_.interface_name.c_str(),
                     ip6tables_.empty() ? "-" : ip6tables_.c_str(),
                     iptables_.empty() ? "-" : iptables_.c_str());
    pending_reason_ = "carplayd startup (stale cleanup)";
    reconcile();
    return true;
}

bool WiredFirewall::cleanupSync(int budget_ms) {
    if (started_) {
        stopSync(budget_ms);
        return state_ == kFirewallClosed;
    }
    resolveBinaries();
    if (ip6tables_.empty() && iptables_.empty()) {
        CARPLAY_LOG_INFO(kTag, "cleanup: no ip6tables/iptables binary found; nothing to remove");
        state_ = kFirewallClosed;
        return true;
    }
    CARPLAY_LOG_INFO(kTag, "cleanup: removing %s/%s (ip6tables=%s iptables=%s, budget %d ms)",
                     config_.chain_in.c_str(), config_.chain_out.c_str(),
                     ip6tables_.empty() ? "-" : ip6tables_.c_str(),
                     iptables_.empty() ? "-" : iptables_.c_str(), budget_ms);
    const int64_t deadline = monotonicMillis() + (budget_ms > 0 ? budget_ms : 1);
    const bool ok = runSequenceSync(buildSequence(kSeqTeardown), deadline);
    state_ = ok ? kFirewallClosed : kFirewallFailed;
    reapOrphans();
    return ok;
}

void WiredFirewall::requestOpen(const char* reason) {
    if (!started_) {
        return;
    }
    if (close_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(close_timer_);
        close_timer_ = Reactor::kNoTimer;
    }
    if (!desired_open_) {
        CARPLAY_LOG_INFO(kTag, "open requested (%s)", reason != NULL ? reason : "-");
        pending_reason_ = reason != NULL ? reason : "";
        if (state_ == kFirewallFailed && running_ == kSeqNone) {
            state_ = kFirewallUnknown;  // a new session retries after an earlier failure
        }
    }
    desired_open_ = true;
    reconcile();
}

void WiredFirewall::requestClose(const char* reason, int linger_ms) {
    if (!started_) {
        return;
    }
    const int linger = linger_ms < 0 ? config_.close_linger_ms : linger_ms;
    if (close_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(close_timer_);
        close_timer_ = Reactor::kNoTimer;
    }
    if (desired_open_ && linger > 0) {
        close_timer_ = reactor_.startTimer(linger, 0, &timer_);
        if (close_timer_ != Reactor::kNoTimer) {
            pending_reason_ = reason != NULL ? reason : "";
            return;
        }
    }
    if (desired_open_) {
        CARPLAY_LOG_INFO(kTag, "close requested (%s)", reason != NULL ? reason : "-");
        pending_reason_ = reason != NULL ? reason : "";
        if (state_ == kFirewallFailed && running_ == kSeqNone) {
            state_ = kFirewallUnknown;
        }
    }
    desired_open_ = false;
    reconcile();
}

void WiredFirewall::handleTimer(uint32_t timer_id) {
    if (timer_id == close_timer_) {
        close_timer_ = Reactor::kNoTimer;
        if (desired_open_) {
            CARPLAY_LOG_INFO(kTag, "close requested (%s)", pending_reason_.c_str());
            if (state_ == kFirewallFailed && running_ == kSeqNone) {
                state_ = kFirewallUnknown;
            }
        }
        desired_open_ = false;
        reconcile();
        return;
    }
    if (timer_id != poll_timer_) {
        return;
    }
    poll_timer_ = Reactor::kNoTimer;
    reapOrphans();
    if (running_ == kSeqNone) {
        return;
    }
    if (child_pid_ > 0) {
        pollChild();
    } else {
        startNextCommand();  // delayed retry of current_
    }
}

void WiredFirewall::reconcile() {
    if (!started_ || running_ != kSeqNone) {
        return;
    }
    if (state_ == kFirewallFailed) {
        return;  // latched until the next requestOpen()/requestClose()
    }
    if (desired_open_ && state_ != kFirewallOpen) {
        beginSequence(kSeqSetup);
    } else if (!desired_open_ && state_ != kFirewallClosed) {
        beginSequence(kSeqTeardown);
    }
}

std::vector<FirewallCommand> WiredFirewall::buildSequence(Sequence seq) const {
    std::vector<FirewallCommand> cmds;
    const std::string bins[2] = {ip6tables_, iptables_};
    for (size_t b = 0; b < 2U; ++b) {
        if (bins[b].empty()) {
            continue;
        }
        const std::vector<FirewallCommand> part =
            seq == kSeqSetup ? buildFirewallSetupCommands(config_, bins[b])
                             : buildFirewallTeardownCommands(config_, bins[b]);
        cmds.insert(cmds.end(), part.begin(), part.end());
    }
    return cmds;
}

void WiredFirewall::beginSequence(Sequence seq) {
    const std::vector<FirewallCommand> cmds = buildSequence(seq);
    queue_.assign(cmds.begin(), cmds.end());
    running_ = seq;
    sequence_ok_ = true;
    sequence_error_.clear();
    current_ = FirewallCommand();
    CARPLAY_LOG_INFO(kTag, "%s %s on %s (%u commands; %s)",
                     seq == kSeqSetup ? "opening" : "closing",
                     config_.drop_udp_port != 0U
                         ? "iDrive touch block"
                         : (seq == kSeqSetup ? "ACCEPT hole" : "ACCEPT hole / removing our chains"),
                     config_.interface_name.c_str(), static_cast<unsigned>(queue_.size()),
                     pending_reason_.empty() ? "-" : pending_reason_.c_str());
    current_attempt_ = 0;
    current_repeats_ = 0;
    if (queue_.empty()) {
        finishSequence(true, "no commands");
        return;
    }
    current_ = queue_.front();
    queue_.pop_front();
    startNextCommand();
}

void WiredFirewall::startNextCommand() {
    if (running_ == kSeqNone) {
        return;
    }
    child_output_.clear();
    child_terminating_ = false;
    CARPLAY_LOG_INFO(kTag, "exec %s", current_.toString().c_str());
    std::string err;
    int64_t pid = -1;
    int fd = -1;
    if (!ops_->spawn(current_.argv, pid, fd, err)) {
        CARPLAY_LOG_ERROR(kTag, "cannot start %s: %s", current_.argv.empty() ? "?" :
                          current_.argv[0].c_str(), err.c_str());
        onCommandExited(-1, true);
        return;
    }
    child_pid_ = pid;
    child_fd_ = fd;
    child_started_ms_ = nowMs();
    schedulePoll(config_.poll_interval_ms);
}

void WiredFirewall::pollChild() {
    bool exited = false;
    int code = -1;
    std::string err;
    if (!ops_->poll(child_pid_, child_fd_, exited, code, child_output_, err)) {
        CARPLAY_LOG_ERROR(kTag, "polling pid %lld failed: %s",
                          static_cast<long long>(child_pid_), err.c_str());
        if (!ops_->release(child_pid_, child_fd_)) {
            orphans_.push_back(child_pid_);
        }
        child_pid_ = -1;
        onCommandExited(-1, true);
        return;
    }
    if (exited) {
        ops_->release(child_pid_, child_fd_);
        child_pid_ = -1;
        if (child_terminating_) {
            // Ended by our SIGTERM: never counts as success, and never repeated.
            sequence_ok_ = false;
            sequence_error_ = "timeout: " + current_.toString();
            if (current_.kind == kFwCmdRepeatUntilFail) {
                current_repeats_ = config_.max_delete_repeats;
            }
            if (code == 0) {
                code = 128 + 15;
            }
        }
        onCommandExited(code, false);
        return;
    }
    const int64_t now = nowMs();
    if (!child_terminating_ && now - child_started_ms_ >= config_.command_timeout_ms) {
        CARPLAY_LOG_ERROR(kTag, "timeout after %d ms: %s; sending SIGTERM to pid %lld",
                          config_.command_timeout_ms, current_.toString().c_str(),
                          static_cast<long long>(child_pid_));
        ops_->terminate(child_pid_);
        child_terminating_ = true;
        child_term_ms_ = now;
    } else if (child_terminating_ && now - child_term_ms_ >= kTerminateGraceMs) {
        CARPLAY_LOG_ERROR(kTag, "pid %lld still running %d ms after SIGTERM; abandoning it",
                          static_cast<long long>(child_pid_), kTerminateGraceMs);
        if (!ops_->release(child_pid_, child_fd_)) {
            orphans_.push_back(child_pid_);
        }
        child_pid_ = -1;
        onCommandExited(-1, true);
        return;
    }
    schedulePoll(config_.poll_interval_ms);
}

void WiredFirewall::onCommandExited(int exit_code, bool spawn_failed) {
    ++commands_run_;
    const int64_t elapsed = nowMs() - child_started_ms_;
    const std::string out = oneLine(child_output_);
    if (!spawn_failed) {
        CARPLAY_LOG_INFO(kTag, "rc=%d (%lld ms)%s%s", exit_code, static_cast<long long>(elapsed),
                         out.empty() ? "" : ": ", out.c_str());
    }
    if (spawn_failed) {
        finishSequence(false, "command did not complete: " + current_.toString());
        return;
    }
    if (exit_code == kExecFailedExit) {
        finishSequence(false, "cannot execute " + current_.toString());
        return;
    }

    bool advance = true;
    switch (current_.kind) {
        case kFwCmdMustSucceed:
            if (exit_code != 0) {
                if (current_attempt_ < config_.must_succeed_retries) {
                    ++current_attempt_;
                    CARPLAY_LOG_WARN(kTag, "retrying in %d ms (attempt %d/%d): %s",
                                     config_.retry_delay_ms, current_attempt_ + 1,
                                     config_.must_succeed_retries + 1,
                                     current_.toString().c_str());
                    child_pid_ = -1;
                    schedulePoll(config_.retry_delay_ms > 0 ? config_.retry_delay_ms : 1);
                    return;
                }
                char buf[64];
                snprintf(buf, sizeof(buf), " failed with rc=%d", exit_code);
                finishSequence(false, current_.toString() + buf);
                return;
            }
            break;
        case kFwCmdMayFail:
            break;
        case kFwCmdRepeatUntilFail:
            if (exit_code == 0) {
                ++current_repeats_;
                if (current_repeats_ < config_.max_delete_repeats) {
                    advance = false;
                } else {
                    CARPLAY_LOG_WARN(kTag, "stopped repeating after %d successful runs: %s",
                                     current_repeats_, current_.toString().c_str());
                }
            }
            break;
    }
    if (!advance) {
        startNextCommand();
        return;
    }
    if (queue_.empty()) {
        finishSequence(sequence_ok_, sequence_ok_ ? std::string("ok") : sequence_error_);
        return;
    }
    current_ = queue_.front();
    queue_.pop_front();
    current_attempt_ = 0;
    current_repeats_ = 0;
    startNextCommand();
}

void WiredFirewall::finishSequence(bool ok, const std::string& detail) {
    const Sequence seq = running_;
    running_ = kSeqNone;
    queue_.clear();
    cancelPollTimer();
    if (seq == kSeqSetup) {
        if (ok) {
            state_ = kFirewallOpen;
            CARPLAY_LOG_INFO(kTag, "ACCEPT hole open: ip6tables INPUT/OUTPUT jump to %s/%s (-i/-o %s)",
                             config_.chain_in.c_str(), config_.chain_out.c_str(),
                             config_.interface_name.c_str());
        } else {
            ++sequences_failed_;
            CARPLAY_LOG_ERROR(kTag, "opening the ACCEPT hole failed (%s); rolling back",
                              detail.c_str());
            // Roll back partial rules once; the failure stays latched (kFirewallFailed) until
            // the desired state changes again.
            state_ = kFirewallUnknown;
            rollback_pending_ = true;
            pending_reason_ = "rollback after failed setup";
            beginSequence(kSeqTeardown);
            return;
        }
    } else if (seq == kSeqTeardown) {
        if (ok) {
            state_ = kFirewallClosed;
            CARPLAY_LOG_INFO(kTag, "ACCEPT hole closed (%s/%s removed)", config_.chain_in.c_str(),
                             config_.chain_out.c_str());
        } else {
            ++sequences_failed_;
            state_ = kFirewallFailed;
            CARPLAY_LOG_ERROR(kTag, "closing the ACCEPT hole failed (%s)", detail.c_str());
        }
        if (rollback_pending_) {
            rollback_pending_ = false;
            state_ = kFirewallFailed;  // latched: setup failed
            return;
        }
    }
    reconcile();
}

void WiredFirewall::schedulePoll(int delay_ms) {
    cancelPollTimer();
    poll_timer_ = reactor_.startTimer(delay_ms > 0 ? delay_ms : 1, 0, &timer_);
}

void WiredFirewall::cancelPollTimer() {
    if (poll_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(poll_timer_);
        poll_timer_ = Reactor::kNoTimer;
    }
}

void WiredFirewall::abortChild() {
    if (child_pid_ <= 0) {
        return;
    }
    ops_->terminate(child_pid_);
    for (int waited = 0; waited < 500; waited += 10) {
        bool exited = false;
        int code = -1;
        std::string err;
        if (!ops_->poll(child_pid_, child_fd_, exited, code, child_output_, err) || exited) {
            break;
        }
        sleepMillis(10);
    }
    if (!ops_->release(child_pid_, child_fd_)) {
        orphans_.push_back(child_pid_);
    }
    child_pid_ = -1;
}

void WiredFirewall::reapOrphans() {
    for (size_t i = 0; i < orphans_.size();) {
        int fd = -1;
        if (ops_->release(orphans_[i], fd)) {
            orphans_.erase(orphans_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

bool WiredFirewall::runSequenceSync(const std::vector<FirewallCommand>& cmds,
                                    int64_t deadline_ms) {
    bool ok = true;
    for (size_t i = 0; i < cmds.size(); ++i) {
        const FirewallCommand& cmd = cmds[i];
        int repeats = 0;
        for (;;) {
            if (monotonicMillis() >= deadline_ms) {
                CARPLAY_LOG_ERROR(kTag, "exit cleanup budget exhausted before: %s",
                                  cmd.toString().c_str());
                return false;
            }
            CARPLAY_LOG_INFO(kTag, "exec %s", cmd.toString().c_str());
            int64_t pid = -1;
            int fd = -1;
            std::string err;
            if (!ops_->spawn(cmd.argv, pid, fd, err)) {
                CARPLAY_LOG_ERROR(kTag, "cannot start %s: %s", cmd.argv[0].c_str(), err.c_str());
                return false;
            }
            const int64_t begin = monotonicMillis();
            std::string output;
            bool exited = false;
            int code = -1;
            bool term_sent = false;
            for (;;) {
                if (!ops_->poll(pid, fd, exited, code, output, err) || exited) {
                    break;
                }
                const int64_t now = monotonicMillis();
                if (!term_sent && (now - begin >= config_.command_timeout_ms || now >= deadline_ms)) {
                    ops_->terminate(pid);
                    term_sent = true;
                } else if (term_sent && now - begin >= config_.command_timeout_ms + kTerminateGraceMs) {
                    break;
                }
                sleepMillis(10);
            }
            if (!ops_->release(pid, fd)) {
                orphans_.push_back(pid);
            }
            ++commands_run_;
            if (term_sent) {
                ok = false;  // a command we had to terminate never counts as done
            }
            const std::string out = oneLine(output);
            if (!exited) {
                CARPLAY_LOG_ERROR(kTag, "no exit status (timeout): %s", cmd.toString().c_str());
                return false;
            }
            CARPLAY_LOG_INFO(kTag, "rc=%d (%lld ms)%s%s", code,
                             static_cast<long long>(monotonicMillis() - begin),
                             out.empty() ? "" : ": ", out.c_str());
            if (code == kExecFailedExit) {
                return false;
            }
            if (cmd.kind == kFwCmdRepeatUntilFail && code == 0 && !term_sent &&
                ++repeats < config_.max_delete_repeats) {
                continue;
            }
            if (cmd.kind == kFwCmdMustSucceed && code != 0) {
                ok = false;
            }
            break;
        }
    }
    return ok;
}

void WiredFirewall::stopSync(int budget_ms) {
    if (!started_) {
        return;
    }
    cancelPollTimer();
    if (close_timer_ != Reactor::kNoTimer) {
        reactor_.cancelTimer(close_timer_);
        close_timer_ = Reactor::kNoTimer;
    }
    if (running_ != kSeqNone) {
        state_ = kFirewallUnknown;  // an interrupted sequence may have left partial rules
    }
    abortChild();
    running_ = kSeqNone;
    rollback_pending_ = false;
    queue_.clear();
    desired_open_ = false;
    if (state_ != kFirewallClosed) {
        CARPLAY_LOG_INFO(kTag, "daemon exit: removing ACCEPT hole on %s (state %s, budget %d ms)",
                         config_.interface_name.c_str(), firewallStateName(state_), budget_ms);
        const int64_t deadline = monotonicMillis() + (budget_ms > 0 ? budget_ms : 1);
        const bool ok = runSequenceSync(buildSequence(kSeqTeardown), deadline);
        state_ = ok ? kFirewallClosed : kFirewallFailed;
        if (ok) {
            CARPLAY_LOG_INFO(kTag, "ACCEPT hole closed at daemon exit");
        } else {
            CARPLAY_LOG_ERROR(kTag,
                              "ACCEPT hole cleanup at daemon exit incomplete; the systemd "
                              "unit / next carplayd start / reboot removes it");
        }
    }
    reapOrphans();
    started_ = false;
}

}  // namespace platform
}  // namespace carplay
