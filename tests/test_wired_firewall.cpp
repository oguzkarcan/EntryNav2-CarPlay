// WiredFirewall (Visit 7): scoped ip6tables ACCEPT hole for carplay0.

#include "carplay/platform/wired_firewall.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <string>
#include <vector>

#include "carplay/platform/file_util.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/reactor.hpp"
#include "fake_netfilter.hpp"
#include "test_support.hpp"

namespace {

namespace plat = carplay::platform;
using fake_netfilter::FakeNetfilter;

int64_t g_now_ns = 0;
int64_t fakeClock() { return g_now_ns; }

void pump(plat::Reactor& r, int ms) {
    for (int t = 0; t < ms; t += 5) {
        g_now_ns += 5LL * 1000000LL;
        r.runOnce(0);
    }
}

bool alwaysExecutable(const std::string& /*path*/) { return true; }
bool onlySbin(const std::string& path) { return path == "/sbin/ip6tables"; }
bool neverExecutable(const std::string& /*path*/) { return false; }

plat::WiredFirewallConfig fakeConfig() {
    plat::WiredFirewallConfig cfg;
    cfg.enabled = true;
    cfg.ip6tables_path = "/bin/sh";  // any executable: FakeNetfilter never executes it
    cfg.close_linger_ms = 100;
    return cfg;
}

const std::string kBin = "/bin/sh";

std::string bmwSnapshot() {
    FakeNetfilter nf;
    nf.loadBmwVisit7();
    return nf.dumpS();
}

TEST_CASE(setupAndTeardownCommandsAreScopedAndIdempotent) {
    plat::WiredFirewallConfig cfg;
    CHECK(!cfg.enabled);
    CHECK(cfg.ipv6);
    CHECK(!cfg.ipv4);
    CHECK_EQ(std::string("carplay0"), cfg.interface_name);
    CHECK_EQ(std::string("ENTRYCARPLAY_IN"), cfg.chain_in);
    CHECK_EQ(std::string("ENTRYCARPLAY_OUT"), cfg.chain_out);
    REQUIRE(!cfg.ip6tables_candidates.empty());
    CHECK_EQ(std::string("/usr/sbin/ip6tables"), cfg.ip6tables_candidates[0]);

    const std::vector<plat::FirewallCommand> up = plat::buildFirewallSetupCommands(cfg, "/x/ip6tables");
    REQUIRE(up.size() == 10U);
    CHECK_EQ(std::string("/x/ip6tables -N ENTRYCARPLAY_IN"), up[0].toString());
    CHECK_EQ(static_cast<int>(plat::kFwCmdMayFail), static_cast<int>(up[0].kind));
    CHECK_EQ(std::string("/x/ip6tables -A ENTRYCARPLAY_IN -i carplay0 -j ACCEPT"), up[2].toString());
    CHECK_EQ(std::string("/x/ip6tables -A ENTRYCARPLAY_OUT -o carplay0 -j ACCEPT"), up[5].toString());
    CHECK_EQ(std::string("/x/ip6tables -D INPUT -j ENTRYCARPLAY_IN"), up[6].toString());
    CHECK_EQ(static_cast<int>(plat::kFwCmdRepeatUntilFail), static_cast<int>(up[6].kind));
    CHECK_EQ(std::string("/x/ip6tables -I INPUT 1 -j ENTRYCARPLAY_IN"), up[7].toString());
    CHECK_EQ(std::string("/x/ip6tables -I OUTPUT 1 -j ENTRYCARPLAY_OUT"), up[9].toString());

    const std::vector<plat::FirewallCommand> down =
        plat::buildFirewallTeardownCommands(cfg, "/x/ip6tables");
    REQUIRE(down.size() == 6U);
    CHECK_EQ(std::string("/x/ip6tables -D INPUT -j ENTRYCARPLAY_IN"), down[0].toString());
    CHECK_EQ(std::string("/x/ip6tables -D OUTPUT -j ENTRYCARPLAY_OUT"), down[1].toString());
    CHECK_EQ(std::string("/x/ip6tables -X ENTRYCARPLAY_OUT"), down[5].toString());

    // Never a policy change, never a flush/delete of anything but our two chains.
    std::vector<plat::FirewallCommand> all = up;
    all.insert(all.end(), down.begin(), down.end());
    for (size_t i = 0; i < all.size(); ++i) {
        const std::vector<std::string>& a = all[i].argv;
        REQUIRE(a.size() >= 3U);
        CHECK(a[1] != "-P");
        CHECK(a[1] != "-Z");
        if (a[1] == "-F" || a[1] == "-X" || a[1] == "-N" || a[1] == "-A") {
            CHECK(a[2] == "ENTRYCARPLAY_IN" || a[2] == "ENTRYCARPLAY_OUT");
        }
        if (a[1] == "-I" || a[1] == "-D") {
            CHECK(a[2] == "INPUT" || a[2] == "OUTPUT");
            CHECK(a[a.size() - 1] == "ENTRYCARPLAY_IN" || a[a.size() - 1] == "ENTRYCARPLAY_OUT");
        }
        CHECK(all[i].toString().find("comment") == std::string::npos);
    }
}

TEST_CASE(touchFirewallDropsOnlyTheTouchscreenPort) {
    const plat::WiredFirewallConfig cfg = plat::makeTouchFirewallConfig(30567U);
    CHECK(cfg.enabled);
    CHECK(!cfg.ipv6);
    CHECK(cfg.ipv4);
    const std::vector<plat::FirewallCommand> up = plat::buildFirewallSetupCommands(cfg, "/x/iptables");
    REQUIRE(up.size() == 5U);
    CHECK_EQ(std::string("/x/iptables -N ENTRYCARPLAY_TOUCH"), up[0].toString());
    CHECK_EQ(std::string("/x/iptables -F ENTRYCARPLAY_TOUCH"), up[1].toString());
    CHECK_EQ(std::string("/x/iptables -A ENTRYCARPLAY_TOUCH -p udp --dport 30567 -j DROP"), up[2].toString());
    CHECK_EQ(std::string("/x/iptables -D INPUT -j ENTRYCARPLAY_TOUCH"), up[3].toString());
    CHECK_EQ(std::string("/x/iptables -I INPUT 1 -j ENTRYCARPLAY_TOUCH"), up[4].toString());
    const std::vector<plat::FirewallCommand> down = plat::buildFirewallTeardownCommands(cfg, "/x/iptables");
    REQUIRE(down.size() == 4U);
    CHECK_EQ(std::string("/x/iptables -F ENTRYCARPLAY_TOUCH"), down[0].toString());
    CHECK_EQ(std::string("/x/iptables -D INPUT -j ENTRYCARPLAY_TOUCH"), down[1].toString());
    CHECK_EQ(std::string("/x/iptables -F ENTRYCARPLAY_TOUCH"), down[2].toString());
    CHECK_EQ(std::string("/x/iptables -X ENTRYCARPLAY_TOUCH"), down[3].toString());
}

TEST_CASE(binaryResolution) {
    std::vector<std::string> cands;
    cands.push_back("/usr/sbin/ip6tables");
    cands.push_back("/sbin/ip6tables");
    CHECK_EQ(std::string("/usr/sbin/ip6tables"),
             plat::resolveFirewallBinary("", cands, &alwaysExecutable));
    CHECK_EQ(std::string("/sbin/ip6tables"), plat::resolveFirewallBinary("", cands, &onlySbin));
    CHECK_EQ(std::string(""), plat::resolveFirewallBinary("", cands, &neverExecutable));
    CHECK_EQ(std::string("/opt/x"), plat::resolveFirewallBinary("/opt/x", cands, &alwaysExecutable));
    CHECK_EQ(std::string(""), plat::resolveFirewallBinary("/opt/x", cands, &neverExecutable));
#ifndef _WIN32
    CHECK(plat::firewallPathIsExecutable("/bin/sh"));
    CHECK(!plat::firewallPathIsExecutable("/etc/passwd"));
    CHECK(!plat::firewallPathIsExecutable("relative/ip6tables"));
    CHECK(!plat::firewallPathIsExecutable("/nonexistent/ip6tables"));
#endif
}

TEST_CASE(startCleansStaleRulesThenOpensAndClosesWithLinger) {
    g_now_ns = 1000000000LL;
    plat::Reactor reactor(&fakeClock);
    REQUIRE(reactor.init());
    FakeNetfilter nf;
    nf.loadBmwVisit7();
    // Stale leftovers of a crashed carplayd: chains + two duplicate jumps.
    nf.chains["ENTRYCARPLAY_IN"].push_back("-i carplay0 -j ACCEPT");
    nf.chains["ENTRYCARPLAY_OUT"].push_back("-o carplay0 -j ACCEPT");
    nf.chains["INPUT"].insert(nf.chains["INPUT"].begin(), "-j ENTRYCARPLAY_IN");
    nf.chains["INPUT"].push_back("-j ENTRYCARPLAY_IN");
    nf.chains["OUTPUT"].insert(nf.chains["OUTPUT"].begin(), "-j ENTRYCARPLAY_OUT");

    plat::WiredFirewall fw(reactor, fakeConfig(), &nf);
    CHECK_EQ(static_cast<int>(plat::kFirewallUnknown), static_cast<int>(fw.state()));
    REQUIRE(fw.start());
    CHECK(fw.busy());
    pump(reactor, 300);
    CHECK(!fw.busy());
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));
    CHECK_EQ(bmwSnapshot(), nf.dumpS());
    CHECK_EQ(3U, nf.countLog("-D INPUT -j ENTRYCARPLAY_IN"));  // 2 deleted + 1 failing probe

    // Open: one jump at position 1 of INPUT / OUTPUT, BMW rules after it, unchanged.
    fw.requestOpen("test session");
    pump(reactor, 300);
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen), static_cast<int>(fw.state()));
    REQUIRE(!nf.chains["INPUT"].empty());
    CHECK_EQ(std::string("-j ENTRYCARPLAY_IN"), nf.chains["INPUT"][0]);
    CHECK_EQ(std::string("-j ENTRYCARPLAY_OUT"), nf.chains["OUTPUT"][0]);
    CHECK_EQ(1U, nf.countRule("INPUT", "-j ENTRYCARPLAY_IN"));
    CHECK_EQ(1U, nf.countRule("OUTPUT", "-j ENTRYCARPLAY_OUT"));
    CHECK_EQ(1U, nf.countRule("ENTRYCARPLAY_IN", "-i carplay0 -j ACCEPT"));
    CHECK_EQ(1U, nf.countRule("ENTRYCARPLAY_OUT", "-o carplay0 -j ACCEPT"));
    CHECK_EQ(5U, nf.chains["INPUT"].size());
    CHECK_EQ(std::string("-i lo -j ACCEPT"), nf.chains["INPUT"][4]);
    CHECK(nf.policy_changes.empty());
    CHECK_EQ(std::string("DROP"), nf.policies["INPUT"]);

    // Idempotent: a second request while open runs nothing.
    const size_t before = nf.log.size();
    fw.requestOpen("again");
    pump(reactor, 100);
    CHECK_EQ(before, nf.log.size());

    // Close lingers 100 ms; a re-open inside the window cancels it (no churn).
    fw.requestClose("session ended");
    pump(reactor, 50);
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen), static_cast<int>(fw.state()));
    fw.requestOpen("retry");
    pump(reactor, 300);
    CHECK_EQ(before, nf.log.size());
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen), static_cast<int>(fw.state()));

    fw.requestClose("session ended");
    pump(reactor, 400);
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));
    CHECK_EQ(bmwSnapshot(), nf.dumpS());

    // Re-open after a close re-creates the same state (setup is idempotent).
    fw.requestOpen("second session");
    pump(reactor, 300);
    fw.requestOpen("third");
    pump(reactor, 50);
    CHECK_EQ(1U, nf.countRule("INPUT", "-j ENTRYCARPLAY_IN"));
    CHECK_EQ(1U, nf.countRule("ENTRYCARPLAY_IN", "-i carplay0 -j ACCEPT"));

    // Immediate close (give-up) does not linger.
    fw.requestClose("gave up", 0);
    pump(reactor, 200);
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));
    CHECK_EQ(bmwSnapshot(), nf.dumpS());
    fw.stopSync(1000);  // already closed: no commands
    CHECK(!fw.active());
}

TEST_CASE(openRequestDuringStaleCleanupRunsAfterIt) {
    g_now_ns = 1000000000LL;
    plat::Reactor reactor(&fakeClock);
    REQUIRE(reactor.init());
    FakeNetfilter nf;
    nf.loadBmwVisit7();
    nf.polls_per_command = 3;
    plat::WiredFirewall fw(reactor, fakeConfig(), &nf);
    REQUIRE(fw.start());
    fw.requestOpen("session while cleaning");
    CHECK(fw.busy());
    pump(reactor, 1000);
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen), static_cast<int>(fw.state()));
    CHECK_EQ(1U, nf.countRule("INPUT", "-j ENTRYCARPLAY_IN"));

    // Close requested in the middle of a setup: setup completes, then teardown runs.
    fw.requestClose("x", 0);
    fw.requestOpen("y");
    fw.requestClose("z", 0);
    pump(reactor, 1000);
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));
    CHECK_EQ(bmwSnapshot(), nf.dumpS());
}

TEST_CASE(mustSucceedRetriesThenRollsBackAndLatches) {
    g_now_ns = 1000000000LL;
    plat::Reactor reactor(&fakeClock);
    REQUIRE(reactor.init());
    FakeNetfilter nf;
    nf.loadBmwVisit7();
    plat::WiredFirewall fw(reactor, fakeConfig(), &nf);
    REQUIRE(fw.start());
    pump(reactor, 200);

    // xtables lock contention once: retried and succeeds.
    nf.fail_counts["-I INPUT 1 -j ENTRYCARPLAY_IN"] = 1;
    fw.requestOpen("s1");
    pump(reactor, 1000);
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen), static_cast<int>(fw.state()));
    CHECK_EQ(2U, nf.countLog("-I INPUT 1 -j ENTRYCARPLAY_IN"));
    CHECK_EQ(1U, nf.countRule("INPUT", "-j ENTRYCARPLAY_IN"));
    fw.requestClose("e1", 0);
    pump(reactor, 300);
    CHECK_EQ(bmwSnapshot(), nf.dumpS());

    // Persistent failure: 3 attempts, then rollback leaves BMW state intact and latches.
    nf.log.clear();
    nf.fail_counts["-I OUTPUT 1 -j ENTRYCARPLAY_OUT"] = 100;
    fw.requestOpen("s2");
    pump(reactor, 2000);
    CHECK_EQ(static_cast<int>(plat::kFirewallFailed), static_cast<int>(fw.state()));
    CHECK_EQ(3U, nf.countLog("-I OUTPUT 1 -j ENTRYCARPLAY_OUT"));
    CHECK_EQ(bmwSnapshot(), nf.dumpS());
    CHECK_EQ(1U, fw.sequencesFailed());
    const size_t n = nf.log.size();
    fw.requestOpen("same session");  // still desired open: no retry storm
    pump(reactor, 1000);
    CHECK_EQ(n, nf.log.size());

    // A new session (close -> open) retries.
    nf.fail_counts.clear();
    fw.requestClose("e2", 0);
    pump(reactor, 300);
    fw.requestOpen("s3");
    pump(reactor, 1000);
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen), static_cast<int>(fw.state()));
    fw.stopSync(1000);
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));
    CHECK_EQ(bmwSnapshot(), nf.dumpS());
}

TEST_CASE(hungCommandIsTerminatedWithinTimeout) {
    g_now_ns = 1000000000LL;
    plat::Reactor reactor(&fakeClock);
    REQUIRE(reactor.init());
    FakeNetfilter nf;
    nf.loadBmwVisit7();
    plat::WiredFirewallConfig cfg = fakeConfig();
    cfg.command_timeout_ms = 200;
    cfg.must_succeed_retries = 0;
    plat::WiredFirewall fw(reactor, cfg, &nf);
    REQUIRE(fw.start());
    pump(reactor, 200);
    nf.hang_commands.insert("-F ENTRYCARPLAY_IN");
    fw.requestOpen("s");
    pump(reactor, 150);
    CHECK_EQ(0, nf.terminate_calls);
    pump(reactor, 200);
    CHECK_EQ(1, nf.terminate_calls);  // SIGTERM only (no SIGKILL path exists)
    pump(reactor, 1000);
    CHECK_EQ(static_cast<int>(plat::kFirewallFailed), static_cast<int>(fw.state()));
    CHECK_EQ(bmwSnapshot(), nf.dumpS());  // rollback removed the half-created chain

    // A child that ignores SIGTERM is abandoned after the grace period (orphan, not blocking).
    nf.hang_commands.clear();
    nf.hang_commands.insert("-N ENTRYCARPLAY_IN");
    nf.terminate_kills = false;
    fw.requestClose("e", 0);
    pump(reactor, 300);
    fw.requestOpen("s2");
    pump(reactor, 3000);
    CHECK(!fw.busy());
    CHECK_EQ(static_cast<int>(plat::kFirewallFailed), static_cast<int>(fw.state()));
    nf.terminate_kills = true;  // lets the orphan be reaped
    fw.stopSync(1000);
}

TEST_CASE(execFailureAndSpawnFailureFailCleanly) {
    g_now_ns = 1000000000LL;
    plat::Reactor reactor(&fakeClock);
    REQUIRE(reactor.init());
    FakeNetfilter nf;
    nf.spawn_fails = true;
    plat::WiredFirewall fw(reactor, fakeConfig(), &nf);
    REQUIRE(fw.start());
    pump(reactor, 100);
    CHECK_EQ(static_cast<int>(plat::kFirewallFailed), static_cast<int>(fw.state()));
    CHECK(!fw.busy());
    fw.stopSync(200);  // spawn still fails: bounded, returns
    CHECK(!fw.active());

    plat::WiredFirewallConfig off = fakeConfig();
    off.enabled = false;
    plat::WiredFirewall disabled(reactor, off, &nf);
    CHECK(!disabled.start());
    disabled.requestOpen("ignored");
    CHECK(!disabled.busy());

    plat::WiredFirewallConfig missing = fakeConfig();
    missing.ip6tables_path = "/nonexistent/ip6tables";
    plat::WiredFirewall nobin(reactor, missing, &nf);
    CHECK(!nobin.start());
}

TEST_CASE(stopSyncAndCleanupSyncRemoveRulesWithoutReactorLoop) {
    g_now_ns = 1000000000LL;
    plat::Reactor reactor(&fakeClock);
    REQUIRE(reactor.init());
    FakeNetfilter nf;
    nf.loadBmwVisit7();
    {
        plat::WiredFirewall fw(reactor, fakeConfig(), &nf);
        REQUIRE(fw.start());
        pump(reactor, 200);
        fw.requestOpen("s");
        pump(reactor, 300);
        REQUIRE(fw.state() == plat::kFirewallOpen);
        fw.stopSync(2000);  // daemon exit
        CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));
        CHECK_EQ(bmwSnapshot(), nf.dumpS());
    }
    {
        // Exit while a setup command is in flight: aborted, then cleaned synchronously.
        nf.polls_per_command = 1000000;
        plat::WiredFirewall fw(reactor, fakeConfig(), &nf);
        REQUIRE(fw.start());
        pump(reactor, 20);
        CHECK(fw.busy());
        nf.polls_per_command = 1;
        fw.stopSync(2000);
        CHECK(!fw.busy());
        CHECK_EQ(bmwSnapshot(), nf.dumpS());
    }
    {
        // `carplayd --firewall-cleanup` after a crash (both families configured).
        nf.chains["ENTRYCARPLAY_IN"].push_back("-i carplay0 -j ACCEPT");
        nf.chains["INPUT"].insert(nf.chains["INPUT"].begin(), "-j ENTRYCARPLAY_IN");
        nf.chains["ENTRYCARPLAY_OUT"];
        plat::WiredFirewallConfig cfg = fakeConfig();
        cfg.ipv4 = true;
        cfg.iptables_path = "/bin/sh";
        plat::Reactor idle_reactor;
        plat::WiredFirewall fw(idle_reactor, cfg, &nf);
        nf.log.clear();
        CHECK(fw.cleanupSync(2000));
        CHECK_EQ(bmwSnapshot(), nf.dumpS());
        CHECK_EQ(13U, nf.log.size());  // 2 x 6 teardown commands + 1 successful -D repeat
        // Nothing left: cleanup is still fine (absent chains are not an error).
        CHECK(fw.cleanupSync(2000));
    }
}

#ifndef _WIN32
// Real fork/execv path with a stand-in "ip6tables" script (never the host's real binary).
TEST_CASE(posixExecOpsRunRealChildProcess) {
    char tmpl[] = "/tmp/fwtest-XXXXXX";
    char* dir = mkdtemp(tmpl);
    REQUIRE(dir != NULL);
    const std::string script = std::string(dir) + "/ip6tables";
    const std::string logf = std::string(dir) + "/calls.log";
    const std::string body = "#!/bin/sh\necho \"$*\" >> " + logf +
                             "\ncase \"$1\" in -D) exit 1;; -N) echo exists >&2; exit 1;; esac\nexit 0\n";
    REQUIRE(plat::writeFileAtomic(script, reinterpret_cast<const uint8_t*>(body.data()), body.size()));
    REQUIRE(chmod(script.c_str(), 0755) == 0);

    plat::PosixFirewallExecOps ops;
    {
        std::vector<std::string> argv;
        argv.push_back(script);
        argv.push_back("-N");
        argv.push_back("ENTRYCARPLAY_IN");
        int64_t pid = -1;
        int fd = -1;
        std::string err;
        REQUIRE(ops.spawn(argv, pid, fd, err));
        bool exited = false;
        int code = -1;
        std::string out;
        for (int i = 0; i < 400 && !exited; ++i) {
            REQUIRE(ops.poll(pid, fd, exited, code, out, err));
            if (!exited) {
                usleep(5000);
            }
        }
        CHECK(exited);
        CHECK_EQ(1, code);
        CHECK(ops.release(pid, fd));
    }

    // End-to-end with a real reactor clock: startup cleanup + open + stopSync.
    plat::Reactor reactor;
    REQUIRE(reactor.init());
    plat::WiredFirewallConfig cfg;
    cfg.enabled = true;
    cfg.ip6tables_path = script;
    plat::WiredFirewall fw(reactor, cfg);
    REQUIRE(fw.start());
    const int64_t until = plat::monotonicMillis() + 5000;
    while (fw.busy() && plat::monotonicMillis() < until) {
        reactor.runOnce(10);
    }
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));
    fw.requestOpen("real");
    while (fw.busy() && plat::monotonicMillis() < until + 5000) {
        reactor.runOnce(10);
    }
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen), static_cast<int>(fw.state()));
    fw.stopSync(3000);
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed), static_cast<int>(fw.state()));

    std::vector<uint8_t> raw;
    REQUIRE(plat::readFileBounded(logf, 65536U, raw) == plat::kFileReadOk);
    const std::string calls(raw.begin(), raw.end());
    CHECK(calls.find("-I INPUT 1 -j ENTRYCARPLAY_IN\n") != std::string::npos);
    CHECK(calls.find("-A ENTRYCARPLAY_OUT -o carplay0 -j ACCEPT\n") != std::string::npos);
    CHECK(calls.find("-X ENTRYCARPLAY_OUT\n") != std::string::npos);
    CHECK(calls.find("-P ") == std::string::npos);

    // A command that hangs is terminated (SIGTERM) within the timeout.
    const std::string slow = std::string(dir) + "/slow";
    const std::string slow_body = "#!/bin/sh\nsleep 5\n";
    REQUIRE(plat::writeFileAtomic(slow, reinterpret_cast<const uint8_t*>(slow_body.data()),
                                  slow_body.size()));
    REQUIRE(chmod(slow.c_str(), 0755) == 0);
    plat::WiredFirewallConfig slow_cfg;
    slow_cfg.enabled = true;
    slow_cfg.ip6tables_path = slow;
    slow_cfg.command_timeout_ms = 200;
    plat::WiredFirewall slow_fw(reactor, slow_cfg);
    const int64_t t0 = plat::monotonicMillis();
    CHECK(!slow_fw.cleanupSync(1500));
    CHECK(plat::monotonicMillis() - t0 < 2500);

    const std::string rm = std::string("rm -rf '") + dir + "'";
    CHECK(system(rm.c_str()) == 0);
}
#endif

}  // namespace

int main() { return test_support::runAll("test_wired_firewall"); }
