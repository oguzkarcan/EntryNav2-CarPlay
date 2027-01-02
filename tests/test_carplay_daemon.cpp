// Phase 3 Wave C (F3-P7) unit and end-to-end tests:
//   * service_contract, parseControlCommand, EvoControl abstract Unix datagram socket & state file
//   * PeekTiming & MediaDoublePress / writeMediaRecall / takeMediaRecall
//   * HoldMachine, PopupPeek, CDS JSON parsers, initServiceSpawnAttr
//   * libEntryCarPlay.so HMI plugin ABI (pluginAppInfo layout, dlopen, vtable hooks, crash/boot guards)
//   * Full CarPlayDaemon end-to-end integration over real loopback sockets + mock HALs

#include <stddef.h>

#include "test_support.hpp"
#include "park_orders.hpp"

#include "carplay/airplay_crypto.hpp"
#include "carplay/airplay_hid.hpp"
#include "carplay/airplay_info.hpp"
#include "carplay/audio_rtp.hpp"
#include "carplay/bplist_codec.hpp"
#include "carplay/control_cipher.hpp"
#include "carplay/platform/carplay_daemon.hpp"
#include "carplay/platform/entry_carplay_plugin.hpp"
#include "carplay/platform/evo_control.hpp"
#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/evo_splash.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/hold_machine.hpp"
#include "carplay/platform/now_playing_log.hpp"
#include "carplay/platform/kept_log.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/sched_policy.hpp"

#ifdef __linux__
#include <sched.h>
#endif
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/peek_timing.hpp"
#include "carplay/platform/service_contract.hpp"
#include "carplay/rtsp_message.hpp"
#include "carplay/screen_stream.hpp"
#include "carplay/tlv8_codec.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <memory>
#include <new>
#include <string>
#include <vector>
#include <utility>

namespace {

using namespace carplay;
namespace plat = carplay::platform;
typedef std::vector<uint8_t> Bytes;
typedef std::vector<tlv8::Item> Items;

std::string g_argv0_exe;

void sleepMs(int ms) {
    if (ms <= 0) return;
#ifndef _WIN32
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

std::string makeTempDir(const char* prefix) {
#ifndef _WIN32
    char tmpl[128];
    snprintf(tmpl, sizeof(tmpl), "/tmp/%s_XXXXXX", prefix ? prefix : "cp_test");
    char* d = mkdtemp(tmpl);
    return d ? std::string(d) : std::string("/tmp/cp_test_fallback");
#else
    (void)prefix;
    return "build/cp_test_tmp";
#endif
}

void removeTempDir(const std::string& dir) {
    if (dir.empty()) {
        return;
    }
#ifndef _WIN32
    std::string cmd = "rm -rf \"" + dir + "\"";
    const int rc = system(cmd.c_str());
    (void)rc;
#endif
}

#ifndef _WIN32
std::string selfExePath() {
    char buf[512] = "";
    const ssize_t rlen = readlink("/proc/self/exe", buf, sizeof(buf) - 1U);
    if (rlen > 0) {
        buf[rlen] = '\0';
        const std::string exe(buf);
        const size_t slash = exe.find_last_of('/');
        const std::string base = (slash != std::string::npos) ? exe.substr(slash + 1U) : exe;
        if (base.compare(0U, 5U, "qemu-") != 0) {
            return exe;
        }
    }
    if (!g_argv0_exe.empty()) {
        char resolved[512] = "";
        if (realpath(g_argv0_exe.c_str(), resolved) != NULL) {
            return std::string(resolved);
        }
        return g_argv0_exe;
    }
    return "build/host/test_carplay_daemon";
}

std::string siblingBinaryPath(const char* name) {
    const std::string self = selfExePath();
    const size_t slash = self.find_last_of('/');
    if (slash != std::string::npos) {
        return self.substr(0, slash + 1U) + name;
    }
    return std::string("build/host/") + name;
}

std::string readTextFile(const std::string& path) {
    std::vector<uint8_t> data;
    if (plat::readFileBounded(path, 262144U, data) != plat::kFileReadOk || data.empty()) {
        return std::string();
    }
    return std::string(reinterpret_cast<const char*>(&data[0]), data.size());
}

size_t countNonEmptyLines(const std::string& text) {
    size_t lines = 0U;
    size_t pos = 0U;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? text.size() : nl;
        if (end > pos) {
            ++lines;
        }
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 1U;
    }
    return lines;
}

bool testIsZombiePid(pid_t pid) {
    char stat_path[64];
    snprintf(stat_path, sizeof(stat_path), "/proc/%d/stat", static_cast<int>(pid));
    FILE* f = fopen(stat_path, "r");
    if (!f) {
        return false;
    }
    char buf[256];
    const size_t n = fread(buf, 1, sizeof(buf) - 1U, f);
    fclose(f);
    buf[n] = '\0';
    const char* rparen = strrchr(buf, ')');
    return (rparen != NULL && rparen[1] == ' ' && rparen[2] == 'Z');
}

bool testPidAliveNotZombie(pid_t pid) {
    if (pid <= 1) {
        return false;
    }
    if (kill(pid, 0) != 0 && errno != EPERM) {
        return false;
    }
    return !testIsZombiePid(pid);
}

pid_t waitForMockPidInLog(const std::string& log_path, pid_t after_pid, int timeout_ms) {
    const int64_t dl = plat::monotonicMillis() + timeout_ms;
    while (plat::monotonicMillis() < dl) {
        const std::string txt = readTextFile(log_path);
        const char* tag = "MOCK_SERVICE_PID=";
        const size_t pos = txt.rfind(tag);
        if (pos != std::string::npos) {
            const pid_t pid = static_cast<pid_t>(atoi(txt.c_str() + pos + strlen(tag)));
            if (pid > 1 && pid != after_pid && testPidAliveNotZombie(pid)) {
                return pid;
            }
        }
        sleepMs(10);
    }
    return 0;
}

bool waitForLogSubstring(const std::string& log_path, const char* needle, int timeout_ms) {
    const int64_t dl = plat::monotonicMillis() + timeout_ms;
    while (plat::monotonicMillis() < dl) {
        if (readTextFile(log_path).find(needle) != std::string::npos) {
            return true;
        }
        sleepMs(10);
    }
    return false;
}

bool waitForPidReaped(pid_t pid, const std::string& app_log, int timeout_ms) {
    char ended_tag[64];
    snprintf(ended_tag, sizeof(ended_tag), "child pid %d ended", static_cast<int>(pid));
    const int64_t dl = plat::monotonicMillis() + timeout_ms;
    while (plat::monotonicMillis() < dl) {
        if (!testPidAliveNotZombie(pid) &&
            readTextFile(app_log).find(ended_tag) != std::string::npos) {
            // Give the detached reaper thread a brief moment to return out of library code.
            sleepMs(20);
            return true;
        }
        sleepMs(10);
    }
    return false;
}

struct ControlCapture {
    plat::Mutex mu;
    std::vector<std::string> verbs;

    static void onCmd(const plat::ControlCommand& cmd, void* user) {
        ControlCapture* self = static_cast<ControlCapture*>(user);
        if (self != NULL) {
            plat::LockGuard lock(self->mu);
            self->verbs.push_back(cmd.verb);
        }
    }

    bool hasVerb(const char* verb) {
        plat::LockGuard lock(mu);
        for (size_t i = 0; i < verbs.size(); ++i) {
            if (verbs[i] == verb) {
                return true;
            }
        }
        return false;
    }
};
#endif

// =================================================================================================
// 1. Service Contract & Control Command Parser
// =================================================================================================

TEST_CASE(testServiceContractAndControlParser) {
    CHECK(strcmp(plat::contract::kService, "/opt/carplay/carplayd") == 0);
    CHECK(strcmp(plat::contract::kPluginDir, "/opt/hmi/data/ro/Plugins/EntryCarPlay") == 0);
    CHECK(strcmp(plat::contract::kDataDir, "/var/local/data/CarPlay") == 0);
    CHECK(strcmp(plat::contract::kStateFile, "/tmp/entry-carplayd-state") == 0);
    CHECK(strcmp(plat::contract::kControlName, "entry-carplayd-control") == 0);

    plat::ControlCommand cmd;
    CHECK(plat::parseControlCommand("ping", 4, cmd));
    CHECK_EQ(std::string("ping"), cmd.verb);
    CHECK(!cmd.has_arg);

    CHECK(plat::parseControlCommand("show\n", 5, cmd));
    CHECK_EQ(std::string("show"), cmd.verb);
    CHECK(!cmd.has_arg);

    CHECK(plat::parseControlCommand("hide\r\n", 6, cmd));
    CHECK_EQ(std::string("hide"), cmd.verb);

    CHECK(plat::parseControlCommand("await", 5, cmd));
    CHECK_EQ(std::string("await"), cmd.verb);

    CHECK(plat::parseControlCommand("quit", 4, cmd));
    CHECK_EQ(std::string("quit"), cmd.verb);

    CHECK(plat::parseControlCommand("gear 2", 6, cmd));
    CHECK_EQ(std::string("gear"), cmd.verb);
    CHECK(cmd.has_arg);
    CHECK_EQ(2, cmd.arg);

    CHECK(plat::parseControlCommand("daynight 2", 10, cmd));
    CHECK_EQ(std::string("daynight"), cmd.verb);
    CHECK(cmd.has_arg);
    CHECK_EQ(2, cmd.arg);

    CHECK(plat::parseControlCommand("call 1", 6, cmd));
    CHECK_EQ(std::string("call"), cmd.verb);
    CHECK(cmd.has_arg);
    CHECK_EQ(1, cmd.arg);

    CHECK(plat::parseControlCommand("popup 0", 7, cmd));
    CHECK_EQ(std::string("popup"), cmd.verb);
    CHECK(cmd.has_arg);
    CHECK_EQ(0, cmd.arg);

    CHECK(plat::parseControlCommand("drivemode", 9, cmd));
    CHECK_EQ(std::string("drivemode"), cmd.verb);
    CHECK(!cmd.has_arg);

    CHECK(plat::parseControlCommand("drivemode 4", 11, cmd));
    CHECK_EQ(std::string("drivemode"), cmd.verb);
    CHECK(cmd.has_arg);
    CHECK_EQ(4, cmd.arg);

    CHECK(plat::parseControlCommand("pdc 1", 5, cmd));
    CHECK_EQ(std::string("pdc"), cmd.verb);
    CHECK(cmd.has_arg);
    CHECK_EQ(1, cmd.arg);

    CHECK(plat::parseControlCommand("heading 270", 11, cmd));
    CHECK_EQ(std::string("heading"), cmd.verb);
    CHECK_EQ(270, cmd.arg);

    // Reject malformed commands
    CHECK(!plat::parseControlCommand("", 0, cmd));
    CHECK(!plat::parseControlCommand("heading", 7, cmd));
    CHECK(!plat::parseControlCommand("unknown", 7, cmd));
    CHECK(!plat::parseControlCommand("gear", 4, cmd));
    CHECK(!plat::parseControlCommand("show 1", 6, cmd));
    CHECK(!plat::parseControlCommand("gear 1 2", 8, cmd));

    // State line parser
    plat::ServiceState st;
    CHECK(plat::parseServiceStateLine("connected 1234 1\n", st));
    CHECK(st.is("connected"));
    CHECK_EQ(1234, st.pid);
    CHECK_EQ(1, st.overlay);
    CHECK(st.onScreen());
    CHECK(!st.asks());
    CHECK(st.picture);  // an older carplayd does not say

    CHECK(plat::parseServiceStateLine("connected 1234 1 0\n", st));
    CHECK(st.onScreen() && !st.picture);
    CHECK(plat::parseServiceStateLine("connected 1234 2\n", st));
    CHECK(!st.onScreen());
    CHECK(st.asks());

    // AppKey & DayNight file helpers
    const std::string dir = makeTempDir("cp_ctrl_files");
    const std::string dn_file = dir + "/daynight";
    const std::string ak_file = dir + "/appkey";
    CHECK(plat::writeDayNightFile(dn_file.c_str(), 2));
    int dn_val = 0;
    CHECK(plat::readDayNightFile(dn_file.c_str(), dn_val));
    CHECK_EQ(2, dn_val);
    CHECK(!plat::writeDayNightFile(dn_file.c_str(), 99));

    CHECK(plat::writeAppKeyFile(ak_file.c_str(), "MEDIA"));
    CHECK(plat::pathExists(ak_file));
    removeTempDir(dir);
}

// =================================================================================================
// 2. EvoControl Abstract Unix Datagram Socket & State File Lifecycle
// =================================================================================================

struct ControlRecorder {
    plat::Mutex mu;
    std::vector<plat::ControlCommand> cmds;

    static void onCmd(const plat::ControlCommand& c, void* user) {
        ControlRecorder* r = static_cast<ControlRecorder*>(user);
        plat::LockGuard lock(r->mu);
        r->cmds.push_back(c);
    }
};

TEST_CASE(testEvoControlSocketAndStateFile) {
#ifdef _WIN32
    return;
#else
    const std::string dir = makeTempDir("cp_evo_ctrl");
    const std::string state_file = dir + "/state";
    char sock_name[64];
    snprintf(sock_name, sizeof(sock_name), "cp-test-ctrl-%d-%u",
             static_cast<int>(getpid()),
             static_cast<unsigned>(plat::monotonicMillis() & 0xFFFFU));

    CHECK(!plat::controlAnswers(sock_name, 50));

    ControlRecorder rec;
    plat::EvoControl ctrl1;
    REQUIRE(ctrl1.start(sock_name, state_file.c_str(), &ControlRecorder::onCmd, &rec));
    CHECK(ctrl1.running());
    CHECK(plat::controlAnswers(sock_name, 200));

    // Single-instance lock: second EvoControl on the same abstract name must fail.
    plat::EvoControl ctrl2;
    CHECK(!ctrl2.start(sock_name, state_file.c_str(), &ControlRecorder::onCmd, &rec));

    // Write state and read back
    ctrl1.writeState("connecting", 0);
    plat::ServiceState s0 = plat::readServiceStateFile(state_file.c_str(), sock_name);
    CHECK(s0.is("connecting"));
    CHECK_EQ(static_cast<int>(getpid()), s0.pid);
    CHECK_EQ(0, s0.overlay);

    ctrl1.writeState("connected", 1);
    plat::ServiceState s1 = plat::readServiceStateFile(state_file.c_str(), sock_name);
    CHECK(s1.is("connected"));
    CHECK(s1.onScreen());

    // Send commands over abstract Unix datagram socket
    CHECK(plat::sendControl(sock_name, "await"));
    CHECK(plat::sendControl(sock_name, "gear 2"));
    CHECK(plat::sendControl(sock_name, "daynight 2"));
    CHECK(plat::sendControl(sock_name, "call 1"));
    CHECK(plat::sendControl(sock_name, "popup 1"));
    CHECK(plat::sendControl(sock_name, "drivemode 3"));
    CHECK(plat::sendControl(sock_name, "show"));
    CHECK(plat::sendControl(sock_name, "quit"));

    const int64_t deadline = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < deadline) {
        {
            plat::LockGuard lock(rec.mu);
            if (rec.cmds.size() >= 8U) {
                break;
            }
        }
        sleepMs(5);
    }

    {
        plat::LockGuard lock(rec.mu);
        REQUIRE(rec.cmds.size() == 8U);
        CHECK_EQ(std::string("await"), rec.cmds[0].verb);
        CHECK_EQ(std::string("gear"), rec.cmds[1].verb);
        CHECK_EQ(2, rec.cmds[1].arg);
        CHECK_EQ(std::string("daynight"), rec.cmds[2].verb);
        CHECK_EQ(2, rec.cmds[2].arg);
        CHECK_EQ(std::string("call"), rec.cmds[3].verb);
        CHECK_EQ(1, rec.cmds[3].arg);
        CHECK_EQ(std::string("popup"), rec.cmds[4].verb);
        CHECK_EQ(1, rec.cmds[4].arg);
        CHECK_EQ(std::string("drivemode"), rec.cmds[5].verb);
        CHECK_EQ(3, rec.cmds[5].arg);
        CHECK_EQ(std::string("show"), rec.cmds[6].verb);
        CHECK_EQ(std::string("quit"), rec.cmds[7].verb);
    }

    ctrl1.stop();
    CHECK(!plat::pathExists(state_file));
    CHECK(!plat::controlAnswers(sock_name, 50));
    removeTempDir(dir);
#endif
}

// =================================================================================================
// 3. PeekTiming & MediaDoublePress / MediaRecall
// =================================================================================================

TEST_CASE(testPeekTimingAndMediaDoublePress) {
    plat::PeekTiming peek;

    // Initially on screen at full opacity
    plat::PeekTiming::Picture p = peek.turn(1000U, true);
    CHECK(p.shown);
    CHECK_EQ(1.0f, p.opacity);

    // Volume step without pill -> dims to 0.25 for 2500 ms
    CHECK(peek.volumeKey(1000U, false));
    p = peek.turn(1100U, true);
    CHECK(p.shown);
    CHECK_EQ(plat::kVolumeDim, p.opacity);

    p = peek.turn(3501U, true);
    CHECK(p.shown);
    CHECK_EQ(1.0f, p.opacity);

    // Compositor refuses opacity -> volume step hides picture instead
    CHECK(peek.volumeKey(4000U, false));
    p = peek.turn(4000U, true);
    peek.refuseOpacity(4000U, 4000U);
    CHECK(peek.dimRefused());
    p = peek.turn(4100U, true);
    CHECK(!p.shown);
    p = peek.turn(6501U, true);
    CHECK(p.shown);

    // Driving mode change -> hidden after 400 ms delay for 3500 ms
    CHECK(peek.driveMode(10000U));
    p = peek.turn(10200U, true);
    CHECK(p.shown);  // before 400 ms delay
    p = peek.turn(10500U, true);
    CHECK(!p.shown);  // inside 3500 ms window
    p = peek.turn(13901U, true);
    CHECK(p.shown);  // after 400 + 3500 ms

    // iDrive popup -> hidden immediately until popup(false)
    CHECK_EQ(static_cast<int>(plat::PeekTiming::kPopupShown),
             static_cast<int>(peek.popup(20000U, true)));
    p = peek.turn(20100U, true);
    CHECK(!p.shown);
    CHECK_EQ(static_cast<int>(plat::PeekTiming::kPopupGone),
             static_cast<int>(peek.popup(25000U, false)));
    p = peek.turn(25000U, true);
    CHECK(p.shown);

    // The splash is drawn over CarPlay's layer, so it goes when the picture steps aside.
    CHECK(plat::splashAllowed(true, true, true));
    CHECK(!plat::splashAllowed(true, false, true));
    CHECK(!plat::splashAllowed(false, true, true));
    CHECK(plat::splashAllowed(true, false, false));  // no video yet: it is what holds the screen

    // Hard key cancels active peek immediately
    CHECK(peek.driveMode(30000U));
    p = peek.turn(30500U, true);
    CHECK(!p.shown);
    CHECK(peek.hardKey());
    p = peek.turn(30500U, true);
    CHECK(p.shown);

    // MediaDoublePress: two short clicks within 500 ms while allowed
    plat::MediaDoublePress mdp;
    const bool allow = plat::mediaRecallAllowed(true, false, false, false, false);
    CHECK(allow);
    CHECK(!plat::mediaRecallAllowed(true, true, false, false, false));   // already on screen
    CHECK(!plat::mediaRecallAllowed(true, false, false, true, false));   // in call
    CHECK(!plat::mediaRecallAllowed(true, false, false, false, true));   // reverse gear

    // First observation establishes baseline state
    CHECK(!mdp.feed(0U, 100U, allow));
    // Click 1: down at 200, up at 350 (150 ms <= 500 ms)
    CHECK(!mdp.feed(1U, 200U, allow));
    CHECK(!mdp.feed(0U, 350U, allow));
    // Capacitive rest (4) counts as released
    CHECK(!mdp.feed(4U, 400U, allow));
    // Click 2: down at 500, up at 650 (300 ms after first up <= 500 ms) -> triggers!
    CHECK(!mdp.feed(1U, 500U, allow));
    CHECK(mdp.feed(0U, 650U, allow));

    // Long press (> 500 ms) does not count as short click
    CHECK(!mdp.feed(1U, 1000U, allow));
    CHECK(!mdp.feed(0U, 1600U, allow));
    CHECK(!mdp.feed(1U, 1700U, allow));
    CHECK(!mdp.feed(0U, 1800U, allow));

    // Another physical key (kOtherInput = 8) cancels a single click without resetting baseline
    // (upstream #65), so the next two quick clicks succeed cleanly.
    CHECK(!mdp.feed(1U, 3000U, allow));
    CHECK(!mdp.feed(0U, 3100U, allow));
    CHECK(!mdp.feed(plat::MediaDoublePress::kOtherInput, 3150U, allow));
    CHECK(!mdp.feed(1U, 3200U, allow));
    CHECK(!mdp.feed(0U, 3250U, allow));
    CHECK(!mdp.feed(1U, 3300U, allow));
    CHECK(mdp.feed(0U, 3350U, allow));

    // writeMediaRecall / takeMediaRecall atomic file lifecycle
    const std::string dir = makeTempDir("cp_recall");
    const std::string rfile = dir + "/recall";
    CHECK(plat::writeMediaRecall(rfile.c_str(), 4321, 5000U));
    CHECK(plat::takeMediaRecall(rfile.c_str(), 4321, 6000U));
    CHECK(!plat::takeMediaRecall(rfile.c_str(), 4321, 6000U));  // already consumed

    // Stale (> 2000 ms) or wrong PID rejected and file removed
    CHECK(plat::writeMediaRecall(rfile.c_str(), 4321, 5000U));
    CHECK(!plat::takeMediaRecall(rfile.c_str(), 4321, 7500U));
    CHECK(!plat::pathExists(rfile));
    removeTempDir(dir);
}

// =================================================================================================
// 4. HoldMachine, PopupPeek, CDS Parsers & Spawn Attributes
// =================================================================================================

struct MockHoldIo : public plat::HoldIo {
    std::vector<unsigned> events;
    std::vector<bool> popups;
    std::vector<std::string> sent;
    std::vector<std::string> logs;
    plat::ServiceState service;
    bool has_app_key;
    long app_key_age;
    bool has_tel_key;
    long tel_key_age;
    bool media_key;

    MockHoldIo()
        : service(), has_app_key(false), app_key_age(0), has_tel_key(false), tel_key_age(0),
          media_key(false) {}
    virtual bool appKeyIsMedia() { return has_app_key && media_key; }

    virtual void triggerEvent(unsigned event) { events.push_back(event); }
    virtual void ownPopup(bool open) { popups.push_back(open); }
    virtual void send(const char* message) { sent.push_back(message ? message : ""); }
    virtual void log(const char* line) { logs.push_back(line ? line : ""); }
    virtual plat::ServiceState readService() { return service; }
    virtual bool appKeyAge(long* seconds) {
        if (!has_app_key) return false;
        if (seconds) *seconds = app_key_age;
        return true;
    }
    virtual void removeAppKey() { has_app_key = false; }
    virtual bool telKeyAge(long* seconds) {
        if (!has_tel_key) return false;
        if (seconds) *seconds = tel_key_age;
        return true;
    }
    virtual void removeTelKey() { has_tel_key = false; }

    void clearOutputs() {
        events.clear();
        popups.clear();
        sent.clear();
    }
};

TEST_CASE(emptyServiceStateHoldsNoOldBytes) {
    unsigned char raw[sizeof(plat::ServiceState)];
    memset(raw, 0xa5, sizeof(raw));
    const plat::ServiceState* d = new (raw) plat::ServiceState();
    CHECK(d->is("idle"));
    for (size_t i = strlen("idle"); i < sizeof(d->state); ++i) {
        CHECK_EQ(0, static_cast<int>(d->state[i]));
    }
}

TEST_CASE(testHoldMachineAndCdsParsers) {
    CHECK_EQ(2, plat::cdsIntField("{\"gear\":2}", "gear", -1));
    CHECK_EQ(2, plat::cdsGearValue("{\"driving.gear\":2}", -1));
    CHECK(plat::cdsCallActive("{\"state\":1,\"name\":\"Alice\"}"));
    CHECK(!plat::cdsCallActive("{\"state\":0}"));
    CHECK(!plat::cdsCallActive("malformed"));
    CHECK_EQ(2, plat::cdsIntField("{\"dayNightChangeOver\": 2}", "dayNightChangeOver", -1));

#ifndef _WIN32
    posix_spawnattr_t attr;
    CHECK_EQ(0, plat::initServiceSpawnAttr(&attr));
    posix_spawnattr_destroy(&attr);
#endif

    MockHoldIo io;
    plat::HoldMachine hold(io);

    // 1. Service becomes reachable -> sends "await", "call 0"
    io.service = plat::ServiceState("connecting", 1001, 0);
    hold.gearChanged(0);
    hold.tellService(io.service);
    REQUIRE(io.sent.size() == 3U);
    CHECK_EQ(std::string("await"), io.sent[0]);
    CHECK_EQ(std::string("call 0"), io.sent[1]);
    CHECK_EQ(std::string("gear 0"), io.sent[2]);
    io.clearOutputs();

    // 2. Phone connects and waits aside (overlay == 2 -> asks() == true)
    io.service = plat::ServiceState("connected", 1001, 2);
    hold.tellService(io.service);
    hold.poll(io.service, 10L);
    CHECK(hold.waiting());
    REQUIRE(io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvOpenMenu, io.events[0]);
    io.clearOutputs();

    // Menu opens -> sends "show" and fires kEvHoldCarPlay (52) immediately
    hold.menuFocus(plat::rhmi::kMenuState, true, 10L, 10000L);
    REQUIRE(io.sent.size() == 1U);
    CHECK_EQ(std::string("show"), io.sent[0]);
    REQUIRE(io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, io.events[0]);
    io.clearOutputs();

    // Blank state 13 becomes visible and focused; service reports overlay == 1
    hold.carPlayVisible(true, 11L);
    hold.carPlayFocus(true);
    io.service = plat::ServiceState("connected", 1001, 1);
    hold.poll(io.service, 11L);
    CHECK(hold.holding());
    CHECK(hold.blankShown());
    io.clearOutputs();

    // 3. iDrive popup takes focus over our visible blank state -> sends "popup 1", then "popup 0"
    hold.carPlayFocus(false);
    hold.poll(io.service, 12L);
    REQUIRE(io.sent.size() == 1U);
    CHECK_EQ(std::string("popup 1"), io.sent[0]);
    CHECK(hold.popupPeek());
    io.clearOutputs();

    hold.carPlayFocus(true);
    hold.poll(io.service, 13L);
    REQUIRE(io.sent.size() == 1U);
    CHECK_EQ(std::string("popup 0"), io.sent[0]);
    CHECK(!hold.popupPeek());
    io.clearOutputs();

    // 4. App key (e.g. MEDIA/BACK) pressed when iDrive leaves state 13 -> keeps CarPlay on screen
    io.has_app_key = true;
    io.app_key_age = 1L;
    hold.carPlayVisible(false, 14L);
    CHECK(!io.has_app_key);
    REQUIRE(io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, io.events[0]);
    hold.carPlayVisible(true, 14L);
    hold.carPlayFocus(true);
    io.clearOutputs();

    // 5. Hard key (e.g. MAP/NAV on iDrive) leaves blank state without appkey -> after 2 polls sends "hide"
    hold.carPlayFocus(false);
    hold.carPlayVisible(false, 20L);
    hold.poll(io.service, 20L);
    CHECK(io.sent.empty());
    hold.poll(io.service, 21L);
    REQUIRE(io.sent.size() == 1U);
    CHECK_EQ(std::string("hide"), io.sent[0]);

    // 6. Park assist (PDC) and deferred reverse exit (#93, #114)
    {
        MockHoldIo io2;
        plat::HoldMachine h2(io2);
        io2.service = plat::ServiceState("connected", 2002, 1);
        h2.gearChanged(0, 100L);
        h2.tellService(io2.service);
        h2.showAndHold("start", 100L);
        h2.carPlayVisible(true, 101L);
        h2.carPlayFocus(true);
        h2.poll(io2.service, 101L);
        io2.clearOutputs();

        // Engaging reverse keeps hold state; losing focus and shifting back to 0 defers
        // forwarding gear 0 while cameraWins() remains true until focus returns or timeout.
        CHECK(h2.gearChanged(plat::kReverseGear, 102L));
        h2.carPlayFocus(false);
        CHECK(!h2.gearChanged(0, 103L));
        CHECK(h2.cameraWins());
        CHECK(io2.sent.empty());
        // Regaining focus flushes the pending gear immediately.
        h2.carPlayFocus(true);
        REQUIRE(io2.sent.size() == 1U);
        CHECK_EQ(std::string("gear 0"), io2.sent[0]);
        CHECK(!h2.cameraWins());
        io2.clearOutputs();

        // Park assist (sensors.PDCStatus = 1) owns the screen without reverse; choosing CarPlay
        // via showAndHold dismisses it until PDCStatus changes or the view is needed again.
        h2.pdcChanged(plat::kParkAssistOn);
        CHECK(h2.parkAssistOwns());
        REQUIRE(io2.sent.size() == 1U);
        CHECK_EQ(std::string("pdc 1"), io2.sent[0]);
        io2.clearOutputs();

        h2.showAndHold("user picked CarPlay", 105L);
        CHECK(!h2.parkAssistOwns());
        REQUIRE(io2.sent.size() == 2U);
        CHECK_EQ(std::string("pdc 0"), io2.sent[0]);
        CHECK_EQ(std::string("show"), io2.sent[1]);
        io2.clearOutputs();

        h2.pdcChanged(0);
        h2.pdcChanged(plat::kParkAssistOn);
        CHECK(h2.parkAssistOwns());
        REQUIRE(io2.sent.size() == 1U);
        CHECK_EQ(std::string("pdc 1"), io2.sent[0]);
    }
}

// A native Bluetooth call. iDrive raises its call screens (510 ringing, 508 "Active calls") over our
// blank state and takes the controller, so a press meant for CarPlay would hang up (issue #24).
struct CallRig {
    MockHoldIo io;
    plat::HoldMachine hold;

    CallRig() : io(), hold(io) {
        io.service = plat::ServiceState("connected", 3003, 1);
        hold.gearChanged(0, 100L);
        hold.tellService(io.service);
        hold.showAndHold("start", 100L);
        hold.carPlayVisible(true, 101L);
        hold.carPlayFocus(true);
        hold.screenChanged(50004);
        hold.poll(io.service, 101L);
        io.clearOutputs();
    }
    void poll(long now) { hold.poll(io.service, now); }
    void callScreen(int screen) {
        hold.screenChanged(screen);
        hold.carPlayFocus(false);
    }
    size_t count(const char* msg) const {
        size_t n = 0U;
        for (size_t i = 0; i < io.sent.size(); ++i) {
            n += io.sent[i] == msg ? 1U : 0U;
        }
        return n;
    }
    size_t popupsOpened() const {
        size_t n = 0U;
        for (size_t i = 0; i < io.popups.size(); ++i) {
            n += io.popups[i] ? 1U : 0U;
        }
        return n;
    }
    size_t holdsAsked() const {
        size_t n = 0U;
        for (size_t i = 0; i < io.events.size(); ++i) {
            n += io.events[i] == plat::rhmi::kEvHoldCarPlay ? 1U : 0U;
        }
        return n;
    }
};

TEST_CASE(mediaPopupIsAskedTwiceThenShown) {
    CallRig r;
    r.io.has_app_key = r.io.media_key = true;
    r.callScreen(plat::kMediaPopupScreen);
    r.poll(102);
    CHECK(r.hold.mediaRetryPending());
    CHECK_EQ(1U, r.holdsAsked());
    CHECK_EQ(0U, r.count("popup 1"));
    CHECK(!r.io.has_app_key);
    r.io.has_app_key = true;  // pressed again: the window does not start again
    r.hold.retryMediaFocus(r.io.service, 102500);
    CHECK_EQ(2U, r.holdsAsked());
    CHECK_EQ(0U, r.count("popup 1"));
    r.hold.retryMediaFocus(r.io.service, 102000 + plat::HoldMachine::kMediaWindowMs);
    CHECK(!r.hold.mediaRetryPending());
    r.poll(103);
    CHECK_EQ(2U, r.holdsAsked());
    CHECK_EQ(1U, r.count("popup 1"));

    // Without the timer the 1 Hz poll ends it.
    CallRig slow;
    slow.io.has_app_key = slow.io.media_key = true;
    slow.callScreen(plat::kMediaPopupScreen);
    slow.poll(102);
    slow.poll(103);
    CHECK_EQ(1U, slow.holdsAsked());
    CHECK_EQ(1U, slow.count("popup 1"));

    CallRig ok;
    ok.io.has_app_key = ok.io.media_key = true;
    ok.callScreen(plat::kMediaPopupScreen);
    ok.poll(102);
    ok.hold.carPlayFocus(true);
    ok.poll(103);
    CHECK_EQ(1U, ok.holdsAsked());
    CHECK_EQ(0U, ok.count("popup 1"));
}

TEST_CASE(mediaPopupRetryStopsForFocusCallsAndParking) {
    for (int i = 0; i < 8; ++i) {
        CallRig r;
        r.io.has_app_key = r.io.media_key = true;
        r.callScreen(plat::kMediaPopupScreen);
        r.poll(102);
        REQUIRE(r.hold.mediaRetryPending());
        if (i == 0) r.hold.carPlayFocus(true);
        if (i == 1) r.hold.screenChanged(1234);
        if (i == 2) r.hold.callChanged(true, 102);
        if (i == 3) r.hold.gearChanged(plat::kReverseGear, 102);
        if (i == 4) r.hold.pdcChanged(plat::kParkAssistOn);
        if (i == 5) r.io.service = plat::ServiceState("connected", 3003, 0);
        if (i == 6) r.hold.carPlayVisible(false, 102);
        if (i == 7) r.hold.screenChanged(plat::kIncomingCallScreen);
        const size_t before = r.holdsAsked();
        r.hold.retryMediaFocus(r.io.service, 102500);
        CHECK(!r.hold.mediaRetryPending());
        CHECK_EQ(before, r.holdsAsked());
    }
}

TEST_CASE(otherPopupsAreShownAtOnce) {
    for (int i = 0; i < 7; ++i) {
        CallRig r;
        r.io.has_app_key = i != 0;
        r.io.media_key = i != 1;
        if (i == 2) r.io.app_key_age = 5;
        if (i == 4) r.hold.callChanged(true, 102);
        if (i == 5) r.hold.gearChanged(plat::kReverseGear, 102);
        if (i == 6) r.hold.pdcChanged(plat::kParkAssistOn);
        r.callScreen(i == 3 ? 1234 : plat::kMediaPopupScreen);
        r.poll(102);
        CHECK(!r.hold.mediaRetryPending());
        CHECK_EQ(0U, r.holdsAsked());
        if (i < 5) CHECK_EQ(1U, r.count("popup 1"));
    }
}

namespace {

/// Our menu lost the focus at 10000 ms and iDrive shows `screen`.
struct LeftMenu {
    MockHoldIo io;
    plat::HoldMachine hold;
    explicit LeftMenu(int screen) : hold(io) {
        hold.screenChanged(plat::kOurScreensFrom + 2);
        hold.menuFocus(plat::rhmi::kMenuState, true, 5, 5000);
        hold.screenChanged(screen);
        hold.menuFocus(plat::rhmi::kMenuState, false, 10, 10000);
        io.clearOutputs();
    }
};

}  // namespace

TEST_CASE(menuComesBackAfterTheSourceJump) {
    typedef plat::HoldMachine HM;
    {
        // The helper's note arrives a moment later: wait for it, then open the menu, once.
        LeftMenu m(plat::kMediaMenuScreen);
        CHECK_EQ(HM::kMenuAskAgain, m.hold.returnToMenu(0, 10100));
        CHECK_EQ(HM::kMenuReturned, m.hold.returnToMenu(9700, 10200));
        REQUIRE(m.io.events.size() == 1U);
        CHECK_EQ(plat::rhmi::kEvOpenMenu, m.io.events[0]);
        CHECK_EQ(HM::kMenuStays, m.hold.returnToMenu(9700, 10300));
        // BACK right after that is the driver's.
        m.hold.menuFocus(plat::rhmi::kMenuState, true, 10, 10400);
        m.hold.menuFocus(plat::rhmi::kMenuState, false, 10, 10900);
        CHECK_EQ(HM::kMenuAskAgain, m.hold.returnToMenu(9700, 11000));
        CHECK_EQ(HM::kMenuStays, m.hold.returnToMenu(9700, 13400));
        CHECK_EQ(1U, m.io.events.size());
    }
    {
        // BACK with no source change, or long after one; a source picked in Media/Radio later on.
        LeftMenu m(plat::kMediaMenuScreen);
        CHECK_EQ(HM::kMenuAskAgain, m.hold.returnToMenu(8000, 10100));
        CHECK_EQ(HM::kMenuAskAgain, m.hold.returnToMenu(11000, 11100));
        CHECK_EQ(HM::kMenuStays, m.hold.returnToMenu(11000, 12500));
        CHECK(m.io.events.empty());
    }
    {
        LeftMenu m(1);  // another iDrive screen
        CHECK_EQ(HM::kMenuStays, m.hold.returnToMenu(9700, 10100));
        LeftMenu call(plat::kMediaMenuScreen);
        call.hold.callChanged(true, 10);
        CHECK_EQ(HM::kMenuStays, call.hold.returnToMenu(9700, 10100));
        LeftMenu reverse(plat::kMediaMenuScreen);
        reverse.hold.gearChanged(plat::kReverseGear, 10);
        CHECK_EQ(HM::kMenuStays, reverse.hold.returnToMenu(9700, 10100));
        LeftMenu parking(plat::kMediaMenuScreen);
        parking.hold.pdcChanged(plat::kParkAssistOn);
        CHECK_EQ(HM::kMenuStays, parking.hold.returnToMenu(9700, 10100));
        CHECK(m.io.events.empty() && call.io.events.empty() && reverse.io.events.empty() &&
              parking.io.events.empty());
    }
    {
        LeftMenu m(plat::kOurScreensFrom + 2);  // the focus went first, the screen follows
        CHECK_EQ(HM::kMenuAskAgain, m.hold.returnToMenu(9700, 10100));
        m.hold.screenChanged(plat::kMediaMenuScreen);
        CHECK_EQ(HM::kMenuReturned, m.hold.returnToMenu(9700, 10200));
    }
}

TEST_CASE(ringingStaysInCarPlay) {
    for (int order = 0; order < 2; ++order) {  // iDrive's popup can come before the call status
        CallRig r;
        if (order == 0) {
            r.hold.callChanged(true, 102L);
        }
        r.callScreen(plat::kIncomingCallScreen);
        r.hold.callChanged(true, 102L);
        // Our own popup takes the controller at once; iDrive's answer / decline is never shown.
        REQUIRE(r.io.popups.size() == 1U);
        CHECK(r.io.popups[0]);
        CHECK_EQ(0U, r.holdsAsked());
        CHECK(r.hold.pictureOnTop(r.io.service));
        r.hold.screenChanged(50006);  // our own popup
        r.poll(102L);
        CHECK_EQ(0U, r.holdsAsked());  // the popup gets a full second, whenever the poll comes
        r.poll(103L);
        CHECK_EQ(1U, r.holdsAsked());
        REQUIRE(r.io.popups.size() == 2U);
        CHECK(!r.io.popups[1]);
        r.hold.carPlayFocus(true);
        for (long t = 104L; t < 110L; ++t) {
            r.poll(t);
        }
        CHECK_EQ(0U, r.count("popup 1"));
        CHECK_EQ(1U, r.holdsAsked());
        CHECK_EQ(2U, r.io.popups.size());
        CHECK(r.hold.pictureOnTop(r.io.service));
    }
}

TEST_CASE(ringingShowsTheCarsPopupOnlyWhenRefused) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.callScreen(plat::kIncomingCallScreen);
    for (long t = 102L; t < 125L; ++t) {
        r.poll(t);
        const bool own = !r.io.popups.empty() && r.io.popups.back();
        r.hold.screenChanged(own ? 50006 : plat::kIncomingCallScreen);
    }
    CHECK_EQ(1U, r.count("popup 1"));
    CHECK(!r.hold.pictureOnTop(r.io.service));
    // Asked once under our popup, then the answer / decline buttons are left alone.
    CHECK_EQ(1U, r.holdsAsked());
    REQUIRE(r.io.popups.size() == 2U);
    CHECK(!r.io.popups[1]);
    r.hold.callChanged(false, 125L);
    r.hold.carPlayFocus(true);
    r.poll(125L);
    CHECK_EQ(1U, r.count("popup 0"));
    CHECK(r.hold.pictureOnTop(r.io.service));
    // The next call is tried again.
    r.io.clearOutputs();
    r.hold.callChanged(true, 200L);
    r.callScreen(plat::kIncomingCallScreen);
    CHECK_EQ(1U, r.popupsOpened());
    CHECK(r.hold.pictureOnTop(r.io.service));
}

// 2026-12-22, F20: TEL on the wheel answered the CarPlay call, and iDrive put "Phone not connected"
// (666) over it for over a minute.
TEST_CASE(phoneWarningAfterTheWheelKeyIsClosed) {
    for (int late = 0; late < 2; ++late) {  // the key's note can come after iDrive's screen
        CallRig r;
        r.io.has_tel_key = late == 0;
        r.callScreen(plat::kPhoneWarningScreen);
        if (late != 0) {
            CHECK(r.io.popups.empty());
            r.io.has_tel_key = true;
            r.poll(102L);
        }
        CHECK(!r.io.has_tel_key);  // one press, one attempt
        REQUIRE(r.io.popups.size() == 1U);
        CHECK(r.io.popups[0]);
        CHECK(r.hold.pictureOnTop(r.io.service));
        r.hold.screenChanged(50006);  // our own popup
        r.poll(103L);
        r.poll(104L);
        CHECK_EQ(1U, r.holdsAsked());
        REQUIRE(r.io.popups.size() == 2U);
        CHECK(!r.io.popups[1]);
        r.hold.carPlayFocus(true);
        for (long t = 105L; t < 110L; ++t) {
            r.poll(t);
        }
        CHECK_EQ(1U, r.holdsAsked());
        CHECK_EQ(2U, r.io.popups.size());
        CHECK_EQ(0U, r.count("popup 1"));
        CHECK(r.hold.pictureOnTop(r.io.service));
    }
}

TEST_CASE(phoneWarningIsClosedForEveryPress) {
    CallRig r;
    for (long at = 200L; at <= 700L; at += 100L) {
        r.io.clearOutputs();
        r.io.has_tel_key = true;
        r.poll(at);
        r.callScreen(plat::kPhoneWarningScreen);
        r.poll(at + 1L);
        r.poll(at + 2L);
        CHECK_EQ(1U, r.popupsOpened());
        CHECK_EQ(1U, r.holdsAsked());
        r.hold.carPlayFocus(true);
        r.poll(at + 3L);
        CHECK(r.hold.pictureOnTop(r.io.service));
    }
}

TEST_CASE(phoneWarningStaysWhenIdriveRefuses) {
    CallRig r;
    for (int press = 1; press <= 4; ++press) {  // every press gets its one attempt
        const long at = 100L * press + 2L;
        r.io.clearOutputs();
        r.io.has_tel_key = true;
        r.callScreen(plat::kPhoneWarningScreen);
        for (long t = at; t < at + 20L; ++t) {
            r.poll(t);
            const bool own = !r.io.popups.empty() && r.io.popups.back();
            r.hold.screenChanged(own ? 50006 : plat::kPhoneWarningScreen);
        }
        CHECK_EQ(1U, r.popupsOpened());
        CHECK_EQ(1U, r.holdsAsked());
        CHECK_EQ(1U, r.count("popup 1"));
        CHECK(!r.hold.pictureOnTop(r.io.service));
        r.hold.carPlayFocus(true);  // the driver closes it
        r.poll(at + 20L);
        CHECK_EQ(1U, r.count("popup 0"));
        CHECK(r.hold.pictureOnTop(r.io.service));
    }
}

TEST_CASE(otherIdrivePopupsAreLeftAlone) {
    for (int c = 0; c < 7; ++c) {
        CallRig r;
        int screen = plat::kPhoneWarningScreen;
        r.io.has_tel_key = c != 0;  // 0: the warning without the key
        r.io.tel_key_age = c == 1 ? 3L : 0L;
        if (c == 2) {
            screen = 679;  // Check Control
        } else if (c == 3) {
            screen = plat::kDriveModeScreen;
        } else if (c == 4) {
            screen = 1796;
        } else if (c == 5) {
            r.hold.gearChanged(plat::kReverseGear, 102L);
        } else if (c == 6) {
            r.hold.pdcChanged(plat::kParkAssistOn);
        }
        r.callScreen(screen);
        for (long t = 102L; t < 110L; ++t) {
            r.poll(t);
        }
        CHECK(r.io.popups.empty());
        CHECK_EQ(0U, r.holdsAsked());
        CHECK(!r.hold.pictureOnTop(r.io.service));
    }
    // CarPlay is not on screen: the driver wants the car's phone.
    CallRig r;
    r.io.service = plat::ServiceState("connected", 3003, 0);
    r.poll(102L);
    r.io.clearOutputs();
    r.io.has_tel_key = true;
    r.callScreen(plat::kPhoneWarningScreen);
    r.poll(103L);
    CHECK(r.io.popups.empty());
    CHECK_EQ(0U, r.holdsAsked());
}

TEST_CASE(phoneWarningGivesWayToReverse) {
    CallRig r;
    r.io.has_tel_key = true;
    r.callScreen(plat::kPhoneWarningScreen);
    REQUIRE(r.io.popups.size() == 1U);
    r.hold.gearChanged(plat::kReverseGear, 102L);
    r.poll(102L);
    REQUIRE(r.io.popups.size() == 2U);
    CHECK(!r.io.popups[1]);
    for (long t = 103L; t < 110L; ++t) {
        r.poll(t);
    }
    CHECK_EQ(0U, r.holdsAsked());
    CHECK_EQ(2U, r.io.popups.size());
}

TEST_CASE(activeCallTakesTheControllerBack) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.callScreen(plat::kActiveCallsScreen);
    // At once, not at the next poll: the driver may press the controller right away.
    REQUIRE(r.io.popups.size() == 1U);
    CHECK(r.io.popups[0]);
    CHECK_EQ(0U, r.holdsAsked());
    // Our popup has the controller, so nothing pressed reaches the call: no black screen (#66).
    CHECK(r.hold.pictureOnTop(r.io.service));
    r.hold.carPlayFocus(true);
    CHECK_EQ(0U, r.count("popup 1"));
    CHECK(r.hold.pictureOnTop(r.io.service));
    REQUIRE(r.io.popups.size() == 2U);
    CHECK(!r.io.popups[1]);
}

TEST_CASE(activeCallFocusAndScreenInEitherOrder) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.hold.carPlayFocus(false);
    r.hold.screenChanged(plat::kActiveCallsScreen);
    CHECK_EQ(1U, r.popupsOpened());
    CHECK_EQ(0U, r.count("popup 1"));
    CHECK(r.hold.pictureOnTop(r.io.service));
}

// app.log of 2026-12-29 (#66): twice in one call CarPlay was gone for 1.7 to 2 s, until iDrive gave the
// controller back.
TEST_CASE(activeCallLeavesNoBlackScreenWhileTheControllerIsAsked) {
    CallRig r;
    for (long at = 133L; at <= 143L; at += 10L) {
        r.hold.callChanged(true, at);
        r.callScreen(plat::kActiveCallsScreen);
        r.hold.screenChanged(50004);  // our own popup
        r.poll(at);
        CHECK(r.hold.pictureOnTop(r.io.service));
        r.poll(at + 1L);  // asked, popup closed: the focus follows within the second
        CHECK(r.hold.pictureOnTop(r.io.service));
        r.hold.carPlayFocus(true);
        r.poll(at + 2L);
        CHECK(r.hold.pictureOnTop(r.io.service));
    }
    CHECK_EQ(2U, r.holdsAsked());
    CHECK_EQ(0U, r.count("popup 1"));
}

// A press must never reach a call screen that CarPlay covers: it would end the call (#24).
TEST_CASE(activeCallScreenWithTheControllerIsAlwaysShown) {
    for (int i = 0; i < 4; ++i) {
        CallRig r;
        r.hold.callChanged(true, 102L);
        r.callScreen(plat::kActiveCallsScreen);
        if (i == 0) {  // iDrive's screen pushes our popup away
            r.hold.screenChanged(50004);
            r.hold.screenChanged(plat::kActiveCallsScreen);
        } else if (i == 1) {  // iDrive refuses and shows its screen again
            r.hold.screenChanged(50004);
            r.poll(102L);
            r.poll(103L);
            r.hold.screenChanged(plat::kActiveCallsScreen);
        } else if (i == 2) {  // refused without a word
            r.hold.screenChanged(50004);
            r.poll(102L);
            r.poll(103L);
            r.poll(104L);
        } else {  // our popup never came
            r.poll(102L);
            r.poll(103L);
        }
        CHECK(!r.hold.pictureOnTop(r.io.service));
        CHECK_EQ(1U, r.count("popup 1"));
    }
}

TEST_CASE(activeCallAsksUnderOurPopupThenStaysAside) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.callScreen(plat::kActiveCallsScreen);
    bool under_popup = false;
    for (long t = 102L; t < 400L; ++t) {
        r.poll(t);
        if (t > 103L) {
            CHECK(!r.hold.pictureOnTop(r.io.service));  // never over a call screen with the focus
        }
        if (!r.io.popups.empty() && r.io.popups.back()) {
            r.hold.screenChanged(50006);  // our own popup
        } else {
            r.hold.screenChanged(plat::kActiveCallsScreen);
        }
        under_popup = under_popup || (!r.io.popups.empty() && r.io.popups.back());
    }
    CHECK(under_popup);
    REQUIRE(!r.io.popups.empty());
    CHECK(!r.io.popups.back());
    // Bounded: iDrive is not pestered for the whole call.
    CHECK_EQ(static_cast<size_t>(plat::HoldMachine::kCallReclaims), r.holdsAsked());
    CHECK_EQ(static_cast<size_t>(plat::HoldMachine::kCallReclaims), r.popupsOpened());
    // The service shows CarPlay again after 120 s unless it is told again.
    CHECK(r.count("popup 1") >= 3U);
    CHECK_EQ(0U, r.count("popup 0"));
    // The next call starts afresh.
    r.hold.callChanged(false, 400L);
    r.hold.carPlayFocus(true);
    r.poll(400L);
    CHECK(r.hold.pictureOnTop(r.io.service));
    r.io.clearOutputs();
    r.hold.callChanged(true, 500L);
    r.callScreen(plat::kActiveCallsScreen);
    r.poll(500L);
    CHECK_EQ(1U, r.popupsOpened());
}

// Issue #24 (uif2 app.log 874-905): screen 508 displaces our own popup on try 1, then returns
// on the next call (or stays after our popup closes) without a fresh CDS visibleContext=508.
TEST_CASE(activeCallReclaimsWhen508DisplacesOwnPopupOrCdsRepeats) {
    // 1. uif2 Call #1 (874-879): 508 opens -> our popup opens (50004) -> 508 populates and steals
    //    focus back before event 52 -> try 1 refused -> try 2 succeeds and returns CarPlay.
    {
        CallRig r;
        r.hold.callChanged(true, 874L);
        r.callScreen(plat::kActiveCallsScreen);
        CHECK_EQ(1U, r.popupsOpened());
        r.hold.screenChanged(50004);
        r.poll(874L);
        CHECK(r.hold.pictureOnTop(r.io.service));
        r.hold.screenChanged(plat::kActiveCallsScreen);  // 508 displaces our popup
        CHECK(!r.hold.pictureOnTop(r.io.service));
        r.poll(875L);
        CHECK_EQ(1U, r.holdsAsked());
        r.poll(876L);
        r.poll(877L);
        r.poll(878L);
        CHECK_EQ(2U, r.popupsOpened());
        r.hold.screenChanged(50004);
        r.poll(879L);
        CHECK_EQ(2U, r.holdsAsked());
        r.hold.carPlayFocus(true);
        CHECK(r.hold.pictureOnTop(r.io.service));
        CHECK_EQ(1U, r.count("popup 0"));

        // 2. uif2 Call #2 (893-905): state 13 regained focus without CDS 50002; if the next call's
        //    508 also arrives without a new CDS visibleContext, poll() still reclaims (bounded).
        r.hold.callChanged(false, 884L);
        r.poll(885L);
        r.io.clearOutputs();
        r.hold.callChanged(true, 893L);
        r.hold.carPlayFocus(false);
        r.poll(893L);
        CHECK_EQ(1U, r.popupsOpened());
        CHECK(r.hold.pictureOnTop(r.io.service));
        r.hold.screenChanged(50004);
        r.poll(894L);
        CHECK_EQ(1U, r.holdsAsked());
        r.hold.carPlayFocus(true);
        CHECK(r.hold.pictureOnTop(r.io.service));
        CHECK_EQ(0U, r.count("popup 1"));
    }

    // 3. Refused try 1 where iDrive does not re-emit 508 after our popup closes (screen_ stays
    //    50004): tries 2 and 3 still run and remain bounded at kCallReclaims.
    {
        CallRig r;
        r.hold.callChanged(true, 102L);
        r.callScreen(plat::kActiveCallsScreen);
        r.hold.screenChanged(50004);
        for (long t = 102L; t < 130L; ++t) {
            r.poll(t);
            if (t > 103L) {
                CHECK(!r.hold.pictureOnTop(r.io.service));
            }
        }
        CHECK_EQ(static_cast<size_t>(plat::HoldMachine::kCallReclaims), r.popupsOpened());
        CHECK_EQ(static_cast<size_t>(plat::HoldMachine::kCallReclaims), r.holdsAsked());
    }

    // 4. Ringing refused without iDrive re-emitting 510 (screen_ stays 50004): must not retry
    //    ringing; once answered (508), active-call retries still work even without re-emitting 508.
    {
        CallRig r;
        r.hold.callChanged(true, 102L);
        r.callScreen(plat::kIncomingCallScreen);
        r.hold.screenChanged(50004);
        for (long t = 102L; t < 115L; ++t) {
            r.poll(t);
        }
        CHECK_EQ(1U, r.popupsOpened());
        CHECK_EQ(1U, r.holdsAsked());
        CHECK(!r.hold.pictureOnTop(r.io.service));

        r.hold.screenChanged(plat::kActiveCallsScreen);
        r.hold.screenChanged(50004);
        for (long t = 115L; t < 140L; ++t) {
            r.poll(t);
        }
        CHECK_EQ(static_cast<size_t>(1 + plat::HoldMachine::kCallReclaims), r.popupsOpened());
        CHECK_EQ(static_cast<size_t>(1 + plat::HoldMachine::kCallReclaims), r.holdsAsked());
    }
}

namespace {

/// iDrive's call screen 508 takes the focus at `t`; returns true when CarPlay asked for the
/// controller again (our popup, then the hold event) and got it back.
bool callScreenTakenBack(CallRig& r, long t) {
    const size_t asked = r.holdsAsked();
    r.callScreen(plat::kActiveCallsScreen);
    r.poll(t);
    r.hold.screenChanged(50004);  // our own popup
    r.poll(t + 1L);
    r.poll(t + 2L);
    if (r.holdsAsked() == asked) {
        return false;
    }
    r.hold.carPlayFocus(true);
    r.poll(t + 2L);
    return r.hold.pictureOnTop(r.io.service);
}

}  // namespace

// Issue #24: the three tries are for a fight over the focus, not for the whole call. Once CarPlay
// has had the controller for a while, a later return of screen 508 is a new event.
TEST_CASE(longCallTakesEachLaterCallScreenBack) {
    CallRig r;
    r.hold.callChanged(true, 1000L);
    long t = 1000L;
    for (int round = 0; round < 6; ++round) {
        CHECK(callScreenTakenBack(r, t));
        for (long held = t + 3L; held < t + 13L; ++held) {  // CarPlay keeps the controller
            r.poll(held);
        }
        t += 20L;
    }
    CHECK_EQ(6U, r.holdsAsked());

    // A second call arriving while the first is still up (no call end in between) gets its tries.
    r.hold.callChanged(true, t);
    CHECK(callScreenTakenBack(r, t));
}

// The limit still holds when iDrive takes the focus right back each time.
// Issue #49: "next" sometimes starts the same song again. The log has to show whether the iPhone
// reported another track or the same one from the start, without flooding at one update a second.
static carplay::iap2::Frame nowPlayingFrame(const char* title, int status, long elapsed_ms) {
    carplay::iap2::ParameterList root;
    if (title != NULL) {
        carplay::iap2::ParameterList item;
        item.addString(1, title);
        item.addU32(4, 200000U);
        root.addGroup(0, item);
    }
    carplay::iap2::ParameterList playback;
    if (status >= 0) {
        playback.addU8(0, static_cast<uint8_t>(status));
    }
    if (elapsed_ms >= 0) {
        playback.addU32(1, static_cast<uint32_t>(elapsed_ms));
    }
    root.addGroup(1, playback);
    carplay::iap2::Frame frame;
    CHECK(carplay::iap2::Frame::build(carplay::iap2::msg::kNowPlayingUpdate, root, frame));
    return frame;
}

TEST_CASE(nowPlayingLogShowsTrackChangesAndRestarts) {
    carplay::platform::NowPlayingLog log;
    std::string line;
    CHECK(!log.playing());
    CHECK(log.feed(nowPlayingFrame("First song", 1, 0), line));
    CHECK(log.playing());
    CHECK(line.find("track ") != std::string::npos);
    CHECK(line.find("First song") == std::string::npos);  // titles stay out of a log people post
    const std::string first = line;

    // The clock running on is not news.
    for (long ms = 1000; ms <= 60000; ms += 1000) {
        CHECK(!log.feed(nowPlayingFrame(NULL, -1, ms), line));
    }
    // Pause and play are.
    CHECK(log.feed(nowPlayingFrame(NULL, 2, 61000), line));
    CHECK(line.find("status 2") != std::string::npos);
    CHECK(!log.playing());
    CHECK(log.feed(nowPlayingFrame(NULL, 1, 61000), line));
    CHECK(log.playing());

    // "Next" that starts the same song again: same track, clock back at the start. At a real
    // skip the iPhone also sends the clock first and the new title a moment later (car log of
    // 2026-12-25), so the verdict waits for the update after it.
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 0), line));
    CHECK(log.feed(nowPlayingFrame(NULL, -1, 1000), line));
    CHECK(line.find("same track from the start") != std::string::npos);
    CHECK(line.find("was at 61 s") != std::string::npos);
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 2000), line));  // said once

    // A real skip: the clock goes back, then the new title comes. One line, "another track".
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 50000), line));
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 0), line));
    CHECK(log.feed(nowPlayingFrame("Second song", -1, 0), line));
    CHECK(line.find("another track") != std::string::npos);
    CHECK(line.find("same track") == std::string::npos);
    CHECK(line != first);
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 1000), line));

    // The same title sent again is not another track; seeking forward is not a restart.
    CHECK(!log.feed(nowPlayingFrame("Second song", -1, 1000), line));
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 90000), line));

    // Something that is not a parameter list is said once, then left alone.
    carplay::iap2::Frame junk(carplay::iap2::msg::kNowPlayingUpdate, std::vector<uint8_t>(3U, 0xffU));
    CHECK(log.feed(junk, line));
    CHECK(!log.feed(junk, line));

    log.reset();
    // Before any title was seen a clock that goes back says nothing about the track.
    CHECK(log.feed(nowPlayingFrame(NULL, 1, 70000), line));  // status only
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 0), line));
    CHECK(!log.feed(nowPlayingFrame(NULL, -1, 1000), line));
    CHECK(log.feed(nowPlayingFrame("Second song", 1, 2000), line));
    CHECK(line.find("another track") != std::string::npos);
}

TEST_CASE(quickFightOverTheCallScreenStaysBounded) {
    CallRig r;
    r.hold.callChanged(true, 1000L);
    long t = 1000L;
    size_t back = 0U;
    for (int round = 0; round < 8; ++round) {
        back += callScreenTakenBack(r, t) ? 1U : 0U;
        r.poll(t + 3L);  // focus held for a second or two only
        t += 4L;
    }
    CHECK_EQ(static_cast<size_t>(plat::HoldMachine::kCallReclaims), back);
    CHECK_EQ(static_cast<size_t>(plat::HoldMachine::kCallReclaims), r.popupsOpened());
}

TEST_CASE(answeredOnTheWheelDuringTheAttempt) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.callScreen(plat::kIncomingCallScreen);
    CHECK(r.hold.pictureOnTop(r.io.service));
    r.hold.screenChanged(plat::kActiveCallsScreen);  // now a press would end the call
    CHECK(!r.hold.pictureOnTop(r.io.service));
    r.hold.carPlayFocus(true);
    CHECK(r.hold.pictureOnTop(r.io.service));
}

TEST_CASE(answeredRightAfterTheControllerCameBack) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.callScreen(plat::kIncomingCallScreen);
    r.hold.screenChanged(50006);
    r.poll(102L);
    r.poll(103L);
    r.hold.carPlayFocus(true);
    CHECK_EQ(1U, r.popupsOpened());
    // "Active calls" before the next poll: not left with the controller until the ringing attempt
    // would have timed out.
    r.callScreen(plat::kActiveCallsScreen);
    CHECK_EQ(2U, r.popupsOpened());
    CHECK(r.io.popups.back());
    r.poll(104L);
    r.poll(105L);
    CHECK_EQ(2U, r.holdsAsked());
    CHECK(!r.io.popups.back());
}

TEST_CASE(callEndsDuringTheAttempt) {
    for (int focus_back = 0; focus_back < 2; ++focus_back) {
        CallRig r;
        r.hold.callChanged(true, 102L);
        r.callScreen(plat::kIncomingCallScreen);
        REQUIRE(r.popupsOpened() == 1U);
        r.hold.screenChanged(50006);
        r.poll(102L);
        r.hold.callChanged(false, 102L);
        if (focus_back != 0) {
            r.hold.carPlayFocus(true);  // the popup must not stay over CarPlay
            CHECK(!r.io.popups.back());
        }
        r.poll(103L);
        r.poll(104L);
        CHECK_EQ(1U, r.popupsOpened());
        CHECK_EQ(2U, r.io.popups.size());
        CHECK(!r.io.popups.back());
        CHECK_EQ(focus_back != 0 ? 0U : 1U, r.holdsAsked());
        CHECK_EQ(0U, r.count("popup 1"));
    }
    // CarPlay itself goes while our popup is open.
    CallRig q;
    q.hold.callChanged(true, 102L);
    q.callScreen(plat::kActiveCallsScreen);
    REQUIRE(q.popupsOpened() == 1U);
    q.io.service = plat::ServiceState("connecting", 3003, 0);
    q.poll(102L);
    CHECK(!q.io.popups.back());
}

// Parking sensors and the reverse camera against CarPlay (#79, #19). Screen 692 is iDrive's sensor view,
// 693 its closing. The orders of the messages are the ones in car logs (F20, F39, F48).
struct ParkRig {
    CallRig car;
    MockHoldIo& io;
    plat::HoldMachine& hold;
    long now;
    park_orders::Picture picture;  // what carplayd makes of the plugin's messages

    ParkRig() : car(), io(car.io), hold(car.hold), now(200L), picture() {}

    void poll(bool greet = false) {
        picture.apply(io.sent, now);
        ++now;
        picture.tick(now);
        io.service = picture.state();
        if (greet) hold.tellService(io.service);
        hold.poll(io.service, now);
    }
    /// With the plugin's greeting for a service that was away.
    void pollAndGreet() { poll(true); }
    void polls(int n) {
        for (int i = 0; i < n; ++i) poll();
    }
    /// At this moment, without waiting for a poll.
    bool shown() {
        picture.apply(io.sent, now);
        return picture.shown();
    }
    /// As the plugin does it: the gear goes on to carplayd when the machine says so.
    void gear(int g) {
        if (hold.gearChanged(g, now)) {
            char msg[32];
            snprintf(msg, sizeof(msg), "gear %d", g);
            io.send(msg);
        }
    }
    void menuFocus(bool on) {
        hold.menuFocus(plat::rhmi::kMenuState, on, now, now * 1000L);
    }
    void sensorsOn() {
        hold.screenChanged(plat::kSensorViewScreen);
        hold.pdcChanged(plat::kParkAssistOn);
        hold.carPlayFocus(false);
        poll();
    }
    void viewClosesToCarPlay() {
        hold.screenChanged(693);
        hold.screenChanged(50002);
        hold.carPlayFocus(true);
        poll();
    }
    /// The driver leaves the sensor view with a key and opens CarPlay from our menu.
    void reopenFromMenu() {
        hold.screenChanged(3);
        hold.carPlayVisible(false, now);
        poll();
        hold.screenChanged(50000);
        hold.menuFocus(plat::rhmi::kMenuState, true, now, now * 1000L);
        hold.showAndHold("menu Open row", now);
        hold.screenChanged(50002);
        hold.menuFocus(plat::rhmi::kMenuState, false, now, now * 1000L);
        hold.carPlayVisible(true, now);
        hold.carPlayFocus(true);
        poll();
    }
};

TEST_CASE(sensorsWithoutReverseTakeTheScreenAndGiveItBack) {
    ParkRig r;
    r.sensorsOn();
    CHECK(!r.shown());
    r.polls(200);  // however long they stay on
    CHECK(!r.shown());
    r.hold.screenChanged(693);
    r.hold.pdcChanged(2);
    r.poll();
    CHECK(r.shown());
    r.hold.carPlayFocus(true);
    r.poll();

    r.sensorsOn();  // off, then on again
    CHECK(!r.shown());
    r.polls(10);

    // The "off" never comes, but iDrive closed its view: CarPlay is back.
    r.viewClosesToCarPlay();
    CHECK(r.shown());
}

TEST_CASE(carPlayReopenedOverTheSensorsGivesWayAgain) {
    // The driver's choice holds while nothing new happens, or CarPlay could not be used in a jam.
    ParkRig r;
    r.sensorsOn();
    r.reopenFromMenu();
    CHECK(r.shown());
    r.polls(300);
    CHECK(r.shown());

    // iDrive raises its sensor view again, the status stays at "on" (#79). Either order of messages.
    for (int order = 0; order < 2; ++order) {
        if (order == 0) {
            r.hold.screenChanged(plat::kSensorViewScreen);
            r.hold.carPlayFocus(false);
        } else {
            r.hold.carPlayFocus(false);
            r.hold.screenChanged(plat::kSensorViewScreen);
        }
        CHECK(r.hold.parkAssistOwns());
        r.polls(200);
        CHECK(!r.shown());
        r.viewClosesToCarPlay();
        CHECK(r.shown());
    }

    // Off and on again.
    r.hold.pdcChanged(2);
    r.poll();
    CHECK(r.shown());
    r.sensorsOn();
    CHECK(!r.shown());
}

TEST_CASE(reverseEndsTheChoiceOfCarPlayOverTheSensors) {
    ParkRig r;
    r.sensorsOn();
    r.reopenFromMenu();
    CHECK(r.shown());
    r.gear(plat::kReverseGear);
    CHECK(r.hold.parkAssistOwns());  // at once, not only when iDrive opens its view
    r.hold.screenChanged(plat::kSensorViewScreen);
    r.hold.carPlayFocus(false);
    r.poll();
    CHECK(!r.shown());
    // Forward again with the sensors still on: their view stays until iDrive closes it.
    r.gear(5);
    r.polls(100);
    CHECK(!r.shown());
    r.viewClosesToCarPlay();
    CHECK(r.shown());

    // A car that sends no 692.
    ParkRig q;
    q.sensorsOn();
    q.reopenFromMenu();
    CHECK(q.shown());
    q.gear(plat::kReverseGear);
    q.hold.carPlayFocus(false);
    q.poll();
    q.gear(5);
    q.polls(100);
    CHECK(!q.shown());
}

TEST_CASE(carPlayDoesNotStayOnASensorViewIDriveKeeps) {
    // F39 log of 2026-12: double MEDIA over the sensor view, iDrive refused every request to leave it,
    // and CarPlay covered it for 78 s. iDrive sent no message at all in that time (way 0). In other logs
    // it does send a screen number for our own popup; it depends on the other plugins (ways 1 and 2).
    for (int way = 0; way < 3; ++way) {
        ParkRig r;
        r.sensorsOn();
        r.hold.carPlayVisible(false, r.now);
        r.hold.showAndHold("double MEDIA", r.now);
        r.poll();
        CHECK(r.shown());
        size_t popups = r.io.popups.size();
        for (int i = 0; i < 15; ++i) {
            r.poll();
            if (way != 0 && r.io.popups.size() != popups) {
                popups = r.io.popups.size();
                r.hold.screenChanged(way == 1 ? 50004 : 50011);
            }
        }
        CHECK(!r.io.popups.empty());
        CHECK(!r.shown());
        r.polls(200);
        CHECK(!r.shown());
        r.hold.pdcChanged(2);
        r.poll();
        CHECK(r.shown());
    }

    // Chosen again in the same second: a full new wait, not the rest of the old one.
    ParkRig again;
    again.sensorsOn();
    again.hold.showAndHold("double MEDIA", again.now);
    again.polls(plat::HoldMachine::kParkAwayPolls);
    again.hold.showAndHold("double MEDIA", again.now);
    again.poll();
    CHECK(again.shown());

    // The CarPlay page stays "visible" under the view, as on an F20: iDrive's popup rule hides the
    // picture, but only for two minutes.
    ParkRig v;
    v.sensorsOn();
    v.hold.showAndHold("double MEDIA", v.now);
    v.polls(12);
    CHECK(!v.shown());
    for (int i = 0; i < 300; ++i) {
        v.poll();
        REQUIRE(!v.shown());
    }
}

TEST_CASE(ourMenuIsNotTakenForTheSensorView) {
    // iDrive does not always send a screen number for our own pages.
    ParkRig r;
    r.sensorsOn();
    r.hold.carPlayVisible(false, r.now);
    r.hold.menuFocus(plat::rhmi::kMenuState, true, r.now, r.now * 1000L);
    r.hold.showAndHold("menu Open row", r.now);
    CHECK(r.shown());
    r.hold.menuFocus(plat::rhmi::kMenuState, false, r.now, r.now * 1000L);
    CHECK(r.shown());  // no blink before our page gets the focus
    r.poll();
    CHECK(r.shown());
    r.hold.carPlayVisible(true, r.now);
    r.hold.carPlayFocus(true);
    r.polls(20);
    CHECK(r.shown());
    r.hold.screenChanged(plat::kSensorViewScreen);
    r.hold.carPlayFocus(false);
    CHECK(!r.shown());
}

TEST_CASE(carPlayChosenInReverseWaitsForTheCamera) {
    ParkRig r;
    r.hold.screenChanged(3);  // the driver left CarPlay
    r.hold.carPlayFocus(false);
    r.hold.carPlayVisible(false, r.now);
    r.picture.focus = false;
    r.polls(3);
    r.gear(plat::kReverseGear);
    r.hold.showAndHold("menu Open row", r.now);
    r.hold.carPlayVisible(true, r.now);
    r.polls(6);
    CHECK(!r.shown());
    r.gear(5);
    CHECK(!r.shown());
    r.polls(plat::HoldMachine::kCameraWaitS - 1);
    CHECK(!r.shown());
}

/// The choice only runs out over a picture: the driver stops CarPlay, does something else in iDrive and
/// starts it again from our menu, all with the sensors on.
TEST_CASE(carPlayStartedAgainWithTheSensorsOnComesUp) {
    ParkRig r;
    r.sensorsOn();
    r.reopenFromMenu();
    CHECK(r.shown());
    r.picture.stop();
    r.hold.screenChanged(3);
    r.hold.carPlayVisible(false, r.now);
    r.hold.carPlayFocus(false);
    for (int i = 0; i < 12; ++i) r.pollAndGreet();
    r.hold.screenChanged(50000);
    r.hold.menuFocus(plat::rhmi::kMenuState, true, r.now, r.now * 1000L);
    r.picture.running = true;
    r.pollAndGreet();
    r.pollAndGreet();
    r.picture.session(true);
    r.pollAndGreet();
    CHECK(!r.picture.focus);  // it asks for the screen
    r.pollAndGreet();
    r.pollAndGreet();
    CHECK(r.shown());

    // Not over a sensor view that iDrive never closed.
    ParkRig v;
    v.sensorsOn();
    v.hold.showAndHold("menu Open row", v.now);
    v.pollAndGreet();
    CHECK(v.shown());
    v.picture.session(false);
    for (int i = 0; i < 12; ++i) v.pollAndGreet();
    v.picture.session(true);
    for (int i = 0; i < 6; ++i) {
        v.pollAndGreet();
        CHECK(!v.shown());
    }
}

/// iDrive opens its view again just after our page got the focus back, and its number overtakes the
/// lost focus.
TEST_CASE(sensorViewOpenedAgainRestartsTheWaitForOurPage) {
    ParkRig r;
    r.sensorsOn();
    r.hold.carPlayFocus(true);
    r.polls(3);
    r.hold.screenChanged(plat::kSensorViewScreen);
    r.polls(2);
    CHECK(!r.shown());
    r.hold.carPlayFocus(false);
    r.polls(20);
    CHECK(!r.shown());
}

/// The view closed to another iDrive screen or to our menu. Our page getting the focus later is a new
/// story: that view may be open again under a number we do not know. Our page had lost the focus when the
/// view opened, so no message about that comes a second time.
TEST_CASE(anOldClosingMessageIsNoSignForOurPage) {
    // To another iDrive screen, to our menu, and to our menu with its focus before the closing.
    for (int way = 0; way < 3; ++way) {
        ParkRig r;
        r.sensorsOn();
        r.polls(5);
        if (way == 2) r.menuFocus(true);
        r.hold.screenChanged(plat::kSensorViewClosingScreen);
        if (way == 0) r.hold.screenChanged(3);
        if (way == 1) r.menuFocus(true);
        r.polls(2);
        if (way != 0) r.menuFocus(false);
        r.hold.carPlayFocus(true);
        r.poll();
        CHECK(!r.shown());
        r.polls(5);
        CHECK(r.shown());
    }

    // To our page: at once, in either order.
    for (int way = 0; way < 2; ++way) {
        ParkRig r;
        r.sensorsOn();
        r.polls(5);
        if (way == 1) r.hold.carPlayFocus(true);
        r.hold.screenChanged(plat::kSensorViewClosingScreen);
        r.hold.screenChanged(50002);
        if (way == 0) r.hold.carPlayFocus(true);
        CHECK(r.shown());
    }

    // The closing of the view before, and the sensors come on once more: they open a new one.
    for (int way = 0; way < 2; ++way) {
        ParkRig q;
        q.sensorsOn();
        q.polls(5);
        if (way == 0) q.hold.screenChanged(plat::kSensorViewClosingScreen);
        q.hold.pdcChanged(2);
        if (way == 1) q.hold.screenChanged(plat::kSensorViewClosingScreen);
        q.hold.pdcChanged(plat::kParkAssistOn);
        q.hold.carPlayFocus(true);
        q.poll();
        CHECK(!q.shown());
    }

    // It closed to our page in reverse, and our page lost the focus again before D.
    ParkRig p;
    p.sensorsOn();
    p.gear(plat::kReverseGear);
    p.polls(10);
    p.viewClosesToCarPlay();
    p.hold.carPlayFocus(false);
    p.polls(3);
    p.gear(5);
    p.hold.carPlayFocus(true);
    p.poll();
    CHECK(!p.shown());
    p.polls(5);
    CHECK(p.shown());
}

/// iDrive's number for the view (692) can come after our page has the focus back. It must not end a
/// choice of CarPlay later, when a popup takes the focus before its own number.
TEST_CASE(aLateNumberOfAClosedSensorViewIsForgotten) {
    // CarPlay came back with the sensors on, and the sensors went off in between.
    for (int way = 0; way < 2; ++way) {
        ParkRig r;
        r.hold.pdcChanged(plat::kParkAssistOn);
        r.hold.carPlayFocus(false);
        r.polls(5);
        r.hold.carPlayFocus(true);
        r.hold.screenChanged(plat::kSensorViewScreen);
        if (way == 0) {
            r.polls(5);
        } else {
            r.hold.pdcChanged(2);
            r.poll();
            r.hold.pdcChanged(plat::kParkAssistOn);
            r.polls(5);
            r.hold.showAndHold("double MEDIA", r.now);
            r.poll();
        }
        CHECK(r.shown());
        r.hold.carPlayFocus(false);
        CHECK(!r.hold.parkAssistOwns());
        r.hold.screenChanged(plat::kDriveModeScreen);
        r.polls(8);
        CHECK(!r.shown());
        r.hold.screenChanged(50002);
        r.hold.carPlayFocus(true);
        r.poll();
        CHECK(r.shown());
    }

    // The driver chose CarPlay just as the view opened: the number comes after our page.
    ParkRig c;
    c.hold.pdcChanged(plat::kParkAssistOn);
    c.hold.carPlayFocus(false);
    c.hold.showAndHold("double MEDIA", c.now);
    c.hold.carPlayFocus(true);
    c.hold.screenChanged(plat::kSensorViewScreen);
    c.polls(5);
    CHECK(c.shown());
    c.hold.carPlayFocus(false);
    CHECK(c.shown());

    // The view closed to our menu, and the driver opens CarPlay there.
    ParkRig m;
    m.hold.pdcChanged(plat::kParkAssistOn);
    m.hold.carPlayFocus(false);
    m.menuFocus(true);
    m.hold.screenChanged(plat::kSensorViewScreen);
    m.polls(5);
    m.hold.showAndHold("menu Open row", m.now);
    m.poll();
    CHECK(m.shown());
    m.menuFocus(false);
    CHECK(m.shown());

    // But a view that is open stays open when the sensors go off and on under it, and when a focus from
    // before it comes after its number: a choice of CarPlay over it runs out, also while there is no
    // picture.
    for (int way = 0; way < 3; ++way) {
        ParkRig v;
        v.sensorsOn();
        if (way == 0) {
            v.hold.pdcChanged(2);
            v.hold.pdcChanged(plat::kParkAssistOn);
        } else if (way == 1) {
            v.hold.carPlayFocus(true);
            v.hold.carPlayFocus(false);
        } else {
            v.menuFocus(true);
            v.menuFocus(false);
        }
        v.hold.showAndHold("double MEDIA", v.now);
        v.pollAndGreet();
        v.picture.session(false);
        for (int i = 0; i < 12; ++i) v.pollAndGreet();
        v.picture.session(true);
        for (int i = 0; i < 6; ++i) {
            v.pollAndGreet();
            CHECK(!v.shown());
        }
    }
}

/// The sensor view the driver has just chosen CarPlay over is no news, although iDrive did not say that it
/// closed. BACK two seconds later goes to our menu: CarPlay stays, as without the sensors.
TEST_CASE(theViewUnderTheChoiceIsNoNewsAtBack) {
    ParkRig r;
    r.sensorsOn();
    r.polls(5);
    r.hold.showAndHold("double MEDIA", r.now);
    r.hold.carPlayFocus(true);
    r.polls(2);
    r.io.events.clear();
    r.hold.carPlayFocus(false);
    CHECK(r.shown());
    r.io.service = r.picture.state();
    r.menuFocus(true);
    REQUIRE(r.io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, r.io.events[0]);
    r.menuFocus(false);
    r.hold.carPlayFocus(true);
    r.poll();
    CHECK(r.shown());
}

/// The same with a popup two seconds after the choice.
TEST_CASE(theViewUnderTheChoiceIsNoNewsAtAPopup) {
    ParkRig r;
    r.sensorsOn();
    r.polls(5);
    r.hold.showAndHold("double MEDIA", r.now);
    r.hold.carPlayFocus(true);
    r.polls(2);
    r.hold.carPlayFocus(false);
    r.hold.screenChanged(plat::kDriveModeScreen);
    r.polls(8);
    CHECK(!r.shown());
    r.hold.screenChanged(50002);
    r.hold.carPlayFocus(true);
    r.poll();
    CHECK(r.shown());
}

/// The number of a view that closed to our menu comes late, and the driver opens CarPlay there at once.
TEST_CASE(aLateNumberDoesNotEndAChoiceInOurMenu) {
    ParkRig r;
    r.hold.pdcChanged(plat::kParkAssistOn);
    r.hold.carPlayFocus(false);
    r.menuFocus(true);
    r.hold.screenChanged(plat::kSensorViewScreen);
    r.polls(2);
    r.hold.showAndHold("menu Open row", r.now);
    CHECK(r.shown());
    r.menuFocus(false);
    CHECK(r.shown());
    r.hold.carPlayFocus(true);
    for (int i = 0; i < 12; ++i) {
        r.poll();
        CHECK(r.shown());
    }
}

/// The view closed while still in reverse, without a word. The driver chooses CarPlay right after it.
TEST_CASE(theViewFromReverseIsNoNewsAfterTheChoice) {
    ParkRig r;
    r.gear(plat::kReverseGear);
    r.sensorsOn();
    r.polls(2);
    r.hold.carPlayFocus(true);
    r.polls(11);
    r.gear(5);
    r.polls(2);
    CHECK(!r.shown());
    r.hold.showAndHold("double MEDIA", r.now);
    r.poll();
    CHECK(r.shown());
    r.hold.carPlayFocus(false);
    CHECK(r.shown());
}

/// The closing of the view (693) counts for our page only as long as its focus can still be on the way.
TEST_CASE(aClosingMessageIsForgottenWithoutOurPage) {
    // To another plugin's page, whose number says nothing, and to ours for a moment, told after it.
    for (int way = 0; way < 2; ++way) {
        ParkRig r;
        r.sensorsOn();
        r.polls(5);
        if (way == 1) {
            r.hold.carPlayFocus(true);
            r.hold.carPlayFocus(false);
        }
        r.hold.screenChanged(plat::kSensorViewClosingScreen);
        if (way == 0) r.hold.screenChanged(50011);
        r.polls(20);
        r.hold.carPlayFocus(true);
        CHECK(!r.shown());
        r.polls(plat::HoldMachine::kParkSettlePolls - 1);
        CHECK(!r.shown());
        r.poll();
        CHECK(r.shown());
    }

    // Our page's focus comes three seconds after it, in R too.
    for (int way = 0; way < 2; ++way) {
        ParkRig r;
        r.sensorsOn();
        r.polls(5);
        if (way == 1) {
            r.gear(plat::kReverseGear);
            r.polls(5);
        }
        r.hold.screenChanged(plat::kSensorViewClosingScreen);
        r.polls(3);
        r.hold.carPlayFocus(true);
        if (way == 1) {
            r.polls(20);
            r.gear(5);
            r.poll();
        }
        CHECK(r.shown());
    }
}

/// iDrive opens its view over the driver's choice and our page goes, but the number of the view comes
/// late. Until then that looks like a key that left CarPlay, and carplayd is asked to hide.
TEST_CASE(carPlayComesBackAfterASensorViewWithALateNumber) {
    // The view closes with 693, without it, and the sensors go off while our page settles.
    for (int way = 0; way < 3; ++way) {
        ParkRig r;
        r.sensorsOn();
        r.reopenFromMenu();
        r.polls(5);
        CHECK(r.shown());
        r.hold.carPlayFocus(false);
        r.hold.carPlayVisible(false, r.now);
        r.polls(2);
        CHECK(!r.shown());
        CHECK(!r.picture.focus);
        r.hold.screenChanged(plat::kSensorViewScreen);
        r.polls(20);
        CHECK(!r.shown());
        r.hold.carPlayVisible(true, r.now);
        if (way == 0) r.hold.screenChanged(plat::kSensorViewClosingScreen);
        r.hold.screenChanged(50002);
        r.hold.carPlayFocus(true);
        if (way == 2) {
            r.poll();
            r.hold.pdcChanged(2);
        }
        r.polls(way == 1 ? plat::HoldMachine::kParkSettlePolls + 1 : 2);
        CHECK(r.shown());
        r.io.events.clear();
        r.polls(10);
        CHECK(r.shown());
        CHECK(r.io.events.empty());  // iDrive is not sent to our menu
    }

    // The driver went on in iDrive: the view closes to another screen and CarPlay stays away.
    for (int way = 0; way < 2; ++way) {
        ParkRig r;
        r.sensorsOn();
        r.reopenFromMenu();
        r.polls(5);
        r.hold.carPlayFocus(false);
        r.hold.carPlayVisible(false, r.now);
        r.polls(3);
        r.hold.screenChanged(plat::kSensorViewScreen);
        r.polls(5);
        r.hold.screenChanged(plat::kSensorViewClosingScreen);
        r.hold.screenChanged(3);
        r.polls(5);
        if (way == 1) r.hold.pdcChanged(2);
        r.polls(20);
        CHECK(!r.shown());
        CHECK(!r.picture.focus);
    }

    // Hidden under a popup, then R: our page is visible again, but the camera still has the focus.
    ParkRig c;
    c.hold.carPlayFocus(false);
    c.hold.carPlayVisible(false, c.now);
    c.polls(3);
    c.gear(plat::kReverseGear);
    c.hold.carPlayVisible(true, c.now);
    c.poll();
    c.gear(5);
    c.polls(2);
    CHECK(!c.shown());
    c.hold.carPlayFocus(true);
    c.polls(2);
    CHECK(c.shown());

    // carplayd cannot come up: asked once, then iDrive goes to our menu instead of the empty page.
    MockHoldIo& io = c.io;
    c.hold.carPlayFocus(false);
    c.hold.carPlayVisible(false, c.now);
    c.polls(3);
    CHECK(!c.shown());
    CHECK(!c.picture.focus);
    c.hold.pdcChanged(plat::kParkAssistOn);
    c.hold.carPlayVisible(true, c.now);
    c.hold.carPlayFocus(true);
    c.hold.pdcChanged(2);
    io.clearOutputs();
    const plat::ServiceState hidden("connected", 3003, 0);
    for (long i = 1; i <= 6; ++i) c.hold.poll(hidden, c.now + i);
    CHECK_EQ(1, static_cast<int>(std::count(io.sent.begin(), io.sent.end(), std::string("show"))));
    REQUIRE(!io.events.empty());
    CHECK_EQ(plat::rhmi::kEvOpenMenu, io.events.back());
}

/// R only touched, the sensors stay on and iDrive opens no view: our page never loses the focus, so no
/// message says that CarPlay can come back.
TEST_CASE(carPlayComesBackAfterAReverseThatOpenedNoView) {
    ParkRig r;
    r.sensorsOn();
    r.reopenFromMenu();
    r.polls(5);
    CHECK(r.shown());
    r.gear(plat::kReverseGear);
    r.polls(2);
    CHECK(!r.shown());
    r.gear(5);
    CHECK(!r.shown());  // the camera may still come
    r.polls(6);
    CHECK(r.shown());
}

/// Back and forth while parking, faster than our page counts as given back. It keeps the focus all the
/// time, so no message says that CarPlay can come back.
TEST_CASE(carPlayComesBackAfterGoingBackAndForth) {
    // From the driver's choice.
    ParkRig r;
    r.sensorsOn();
    r.reopenFromMenu();
    r.polls(5);
    for (int i = 0; i < 3; ++i) {
        r.gear(plat::kReverseGear);
        r.polls(2);
        CHECK(!r.shown());
        r.gear(5);
        r.polls(2);
        CHECK(!r.shown());
    }
    r.polls(4);
    CHECK(r.shown());

    // The view closed while still in reverse, then N, R, D.
    ParkRig c;
    c.gear(plat::kReverseGear);
    c.sensorsOn();
    c.polls(10);
    c.viewClosesToCarPlay();
    c.gear(1);
    c.gear(plat::kReverseGear);
    c.poll();
    c.gear(5);
    CHECK(!c.shown());  // the camera may still come
    c.polls(6);
    CHECK(c.shown());

    // It does come, after the last R, and iDrive tells it as late as it can: R never lets CarPlay over it.
    ParkRig v;
    v.sensorsOn();
    v.reopenFromMenu();
    v.polls(5);
    v.gear(plat::kReverseGear);
    v.poll();
    v.gear(5);
    v.polls(2);
    v.gear(plat::kReverseGear);
    v.gear(5);
    v.polls(plat::HoldMachine::kParkSettlePolls - 1);
    CHECK(!v.shown());
    v.hold.carPlayFocus(false);
    for (int i = 0; i < 100; ++i) {
        CHECK(!v.shown());
        v.poll();
    }

    // Our page gets the focus from a popup just before R, and the view opens in reverse.
    ParkRig p;
    p.sensorsOn();
    p.polls(5);
    p.hold.carPlayFocus(true);
    p.gear(plat::kReverseGear);
    p.polls(2);
    p.hold.carPlayFocus(false);
    p.polls(2);
    p.gear(5);
    p.polls(100);
    CHECK(!p.shown());
}

/// The driving mode popup keeps the focus for 8 or 9 s.
TEST_CASE(aPopupDoesNotEndTheChoiceOfCarPlayOverTheSensors) {
    ParkRig r;
    r.sensorsOn();
    r.reopenFromMenu();
    r.poll();
    CHECK(r.shown());
    r.hold.screenChanged(plat::kDriveModeScreen);
    r.hold.carPlayFocus(false);
    r.polls(9);
    CHECK(!r.shown());
    r.hold.screenChanged(50002);
    r.hold.carPlayFocus(true);
    r.poll();
    CHECK(r.shown());
}

/// Random orders of all the messages, repeated and missing ones too; park_orders.hpp has the rules. The known
/// faults of these runs are listed one by one, so that a new one shows, and so does one that is gone.
TEST_CASE(randomParkingOrdersKeepTheCameraAndTheSensorsVisible) {
    static const struct {
        uint32_t run;
        const char* fault;
    } kKnown[] = {
        // 693, another page, BACK: CarPlay is there before iDrive has kept our page for two seconds, as
        // before #79. In run 188 iDrive opens its view again in that moment.
        {124U, "CarPlay comes back early"},
        {188U, "CarPlay over the sensors without a reason"},
        // Several quick R without sensors, our page with the focus at D, and polls that still read what
        // carplayd said before: no wait for the camera in the last one, as before #79.
        {1893U, "CarPlay stays over an open view"},
        {1944U, "CarPlay stays over an open view"},
        // The driver's choice of CarPlay ran out during a popup.
        {1968U, "CarPlay comes back late"},
    };
    size_t known = 0;
    for (uint32_t run = 0; run < 2000U; ++run) {
        park_orders::Player p(0x9e3779b9U * (run + 1U));
        p.play(60);
        const std::string fault = p.error().substr(0, p.error().find('.'));
        std::string expected;
        if (known < sizeof(kKnown) / sizeof(kKnown[0]) && kKnown[known].run == run) {
            expected = kKnown[known++].fault;
        }
        if (fault != expected) {
            printf("run %u, expected \"%s\": %s\n", static_cast<unsigned>(run), expected.c_str(),
                   p.error().empty() ? "no fault" : p.error().c_str());
        }
        REQUIRE(fault == expected);
    }
}

TEST_CASE(carPlayComesBackAfterReverse) {
    // Sensors off with the gear, as in 54 of 57 cases on an F20.
    ParkRig a;
    a.gear(plat::kReverseGear);
    a.sensorsOn();
    CHECK(!a.shown());
    a.gear(5);
    a.poll();
    CHECK(!a.shown());
    a.hold.pdcChanged(2);
    a.poll();
    CHECK(a.shown());

    // Sensors stay on in D: their view keeps the screen beyond the camera's 15 s, then gives it back.
    ParkRig b;
    b.gear(plat::kReverseGear);
    b.sensorsOn();
    b.gear(5);
    b.polls(100);
    CHECK(!b.shown());
    b.hold.pdcChanged(2);
    b.poll();
    CHECK(b.shown());

    // iDrive closed the view while still in reverse and the "off" never comes: nothing would ever
    // bring CarPlay back over its empty page.
    ParkRig c;
    c.gear(plat::kReverseGear);
    c.sensorsOn();
    c.polls(10);
    c.viewClosesToCarPlay();
    CHECK(!c.shown());  // still in reverse
    CHECK(c.picture.pdc);  // and not only because of the gear
    c.gear(5);
    c.poll();
    CHECK(c.shown());

    // The lever only passes through reverse and the view comes after it: the view wins.
    // Not every car may call its view 692. CarPlay's page still has the focus at first, which is no
    // sign that iDrive gave it back.
    for (int with_view = 0; with_view < 2; ++with_view) {
        ParkRig d;
        d.gear(plat::kReverseGear);
        d.hold.pdcChanged(plat::kParkAssistOn);
        d.gear(5);
        CHECK(!d.shown());
        d.poll();
        CHECK(!d.shown());
        if (with_view != 0) {
            d.hold.screenChanged(plat::kSensorViewScreen);
        }
        d.hold.carPlayFocus(false);
        d.polls(100);
        CHECK(!d.shown());
    }

    // The view closed in reverse, then the sensors came on once more just before D: they open a new one,
    // and that our page has the focus is older than that.
    ParkRig e;
    e.gear(plat::kReverseGear);
    e.sensorsOn();
    e.polls(10);
    e.viewClosesToCarPlay();
    e.hold.pdcChanged(2);
    e.hold.pdcChanged(plat::kParkAssistOn);
    e.gear(5);
    e.polls(10);
    CHECK(!e.shown());
}

TEST_CASE(lateFocusMessageIsNoSignOfAClosedView) {
    // A popup closed just before reverse and iDrive tells it late: our page seems to get the focus back
    // from a sensor view that has not even opened. With the numbers of a 692 car and without any.
    for (int with_view = 0; with_view < 2; ++with_view) {
        ParkRig r;
        r.hold.carPlayFocus(false);
        r.gear(plat::kReverseGear);
        r.hold.pdcChanged(plat::kParkAssistOn);
        r.hold.carPlayFocus(true);
        r.gear(5);
        CHECK(!r.shown());
        r.poll();
        CHECK(!r.shown());
        if (with_view != 0) {
            r.hold.screenChanged(plat::kSensorViewScreen);
        }
        r.hold.carPlayFocus(false);
        for (int i = 0; i < 200; ++i) {
            CHECK(!r.shown());
            r.poll();
        }

        // The same without reverse.
        ParkRig q;
        q.hold.carPlayFocus(false);
        q.hold.pdcChanged(plat::kParkAssistOn);
        q.hold.carPlayFocus(true);
        CHECK(!q.shown());
        q.poll();
        q.hold.carPlayFocus(false);
        q.polls(200);
        CHECK(!q.shown());
    }

    // A view that really closed, in reverse, on a car that says nothing about it but the focus: the
    // empty page of #19 stays for a moment only.
    ParkRig c;
    c.gear(plat::kReverseGear);
    c.hold.pdcChanged(plat::kParkAssistOn);
    c.hold.carPlayFocus(false);
    c.polls(10);
    c.hold.carPlayFocus(true);
    c.polls(10);
    c.gear(5);
    CHECK(!c.shown());
    c.polls(plat::HoldMachine::kParkSettlePolls);
    CHECK(c.shown());
}

TEST_CASE(cameraWaitAlsoWhenTheSensorsHadTheScreen) {
    // The sensors came on before reverse, which ends the hold, and went off during it.
    ParkRig r;
    r.sensorsOn();
    r.polls(5);
    r.gear(plat::kReverseGear);
    r.polls(5);
    r.hold.pdcChanged(2);
    r.polls(5);
    r.gear(5);
    CHECK(!r.shown());
    r.poll();
    CHECK(!r.shown());
    r.hold.carPlayFocus(true);
    CHECK(r.shown());
}

/// R comes right after the sensors went off, before a poll has seen CarPlay on screen again.
TEST_CASE(cameraWaitAlsoRightAfterTheSensorsWentOff) {
    ParkRig r;
    r.sensorsOn();
    r.polls(5);
    const plat::ServiceState before = r.picture.state();
    r.hold.pdcChanged(2);
    r.hold.tellService(before);
    r.hold.poll(before, ++r.now);  // carplayd has not answered yet
    r.gear(plat::kReverseGear);
    r.hold.screenChanged(plat::kSensorViewScreen);
    r.polls(5);
    r.gear(5);
    CHECK(!r.shown());
    r.polls(plat::HoldMachine::kCameraWaitS - 1);
    CHECK(!r.shown());
    r.hold.carPlayFocus(true);
    CHECK(r.shown());

    // The driver had left CarPlay: a moment later there is nothing to wait for.
    ParkRig q;
    q.hold.screenChanged(3);
    q.hold.carPlayFocus(false);
    q.hold.carPlayVisible(false, q.now);
    q.picture.focus = false;
    q.polls(3);
    q.hold.pdcChanged(plat::kParkAssistOn);
    q.polls(5);
    q.hold.pdcChanged(2);
    q.polls(3);
    q.gear(plat::kReverseGear);
    q.polls(3);
    q.gear(5);
    CHECK(!q.hold.cameraWins());
}

/// The lever goes back and forth, and each poll after the camera closed still reads what carplayd said
/// before that. First the sensors go off, then the same without sensors.
TEST_CASE(cameraWaitInEachOfSeveralQuickReverses) {
    for (int with_sensors = 1; with_sensors >= 0; --with_sensors) {
        ParkRig r;
        if (with_sensors != 0) {
            r.sensorsOn();
            r.polls(5);
            const plat::ServiceState before = r.picture.state();
            r.hold.pdcChanged(2);
            CHECK(r.shown());
            r.hold.poll(before, ++r.now);
        }
        for (int n = 0; n < 4; ++n) {
            r.gear(plat::kReverseGear);
            r.hold.screenChanged(plat::kSensorViewScreen);
            r.hold.carPlayFocus(false);
            r.poll();
            r.gear(5);
            CHECK(!r.shown());  // the camera is still open
            const plat::ServiceState before = r.picture.state();
            r.hold.screenChanged(plat::kSensorViewClosingScreen);
            r.hold.carPlayFocus(true);
            CHECK(r.shown());
            r.hold.poll(before, ++r.now);
        }

        // Nothing to wait for: the camera closes before D, or the driver has left CarPlay.
        r.gear(plat::kReverseGear);
        r.hold.carPlayFocus(false);
        r.poll();
        r.hold.carPlayFocus(true);
        r.gear(5);
        CHECK(r.shown());
        r.hold.screenChanged(3);
        r.hold.carPlayFocus(false);
        r.hold.carPlayVisible(false, r.now);
        r.picture.focus = false;
        r.polls(2);
        r.gear(plat::kReverseGear);
        r.poll();
        r.gear(5);
        CHECK(!r.hold.cameraWins());
    }
}

TEST_CASE(cameraWaitAlsoRightAfterOurPageAskedForThePicture) {
    ParkRig r;
    r.picture.focus = false;
    r.hold.carPlayVisible(false, r.now);
    r.polls(3);
    r.hold.carPlayVisible(true, r.now);  // iDrive goes back to our page: "show"
    CHECK(r.shown());
    r.gear(plat::kReverseGear);  // before the next poll
    r.hold.screenChanged(plat::kSensorViewScreen);
    r.hold.carPlayFocus(false);
    r.poll();
    r.gear(5);
    r.poll();
    CHECK(!r.shown());  // the camera is still open
}

TEST_CASE(cameraWaitOutlastsTheNextGear) {
    // R -> N -> D: the second change must not end the wait for the camera.
    ParkRig r;
    r.gear(plat::kReverseGear);
    r.hold.carPlayFocus(false);
    r.poll();
    r.gear(1);
    r.gear(5);
    r.poll();
    CHECK(!r.shown());
    r.hold.carPlayFocus(true);
    r.poll();
    CHECK(r.shown());

    // No sign from iDrive: the wait ends by itself, counted from leaving reverse.
    r.gear(plat::kReverseGear);
    r.hold.carPlayFocus(false);
    r.poll();
    r.gear(1);
    r.polls(5);
    r.gear(5);
    r.polls(plat::HoldMachine::kCameraWaitS - 7);
    CHECK(!r.shown());
    r.polls(3);
    CHECK(r.shown());
}

/// The phone connects just as R is engaged: one poll still sees CarPlay on screen and takes the hold, the
/// next one drops it. The wait that D started is still on when the lever goes back to R.
TEST_CASE(cameraWaitGoesOnThroughASecondReverse) {
    ParkRig r;
    r.hold.screenChanged(3);  // the driver is in iDrive, without a phone
    r.hold.carPlayFocus(false);
    r.hold.carPlayVisible(false, r.now);
    r.picture.session(false);
    r.polls(3);
    r.hold.gearChanged(plat::kReverseGear, r.now);
    r.hold.poll(plat::ServiceState("connected", 3003, 1), r.now);
    r.picture.session(true);
    r.picture.reverse = true;
    r.gear(5);
    r.poll();
    CHECK(!r.shown());
    r.gear(plat::kReverseGear);
    r.poll();
    r.gear(5);
    r.polls(plat::HoldMachine::kCameraWaitS - 1);
    CHECK(!r.shown());
    r.polls(2);
    CHECK(r.shown());
}

TEST_CASE(sensorsDoNotOpenACarPlayTheDriverLeft) {
    ParkRig r;
    r.hold.screenChanged(3);  // MENU
    r.hold.carPlayFocus(false);
    r.hold.carPlayVisible(false, r.now);
    r.picture.focus = false;  // carplayd gives the screen back at the key itself
    r.polls(3);
    r.io.events.clear();
    r.hold.screenChanged(plat::kSensorViewScreen);
    r.hold.pdcChanged(plat::kParkAssistOn);
    r.polls(5);
    r.hold.pdcChanged(2);
    r.hold.screenChanged(3);
    r.polls(5);
    CHECK(!r.shown());
    CHECK(r.io.events.empty());
}

TEST_CASE(cameraWinsOverTheCallAttempt) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.callScreen(plat::kActiveCallsScreen);
    REQUIRE(!r.io.popups.empty());
    CHECK(r.io.popups.back());
    CHECK(r.hold.gearChanged(plat::kReverseGear, 102L));
    r.poll(103L);
    CHECK(!r.io.popups.back());
    r.poll(104L);
    r.poll(105L);
    CHECK_EQ(0U, r.holdsAsked());
    CHECK_EQ(1U, r.popupsOpened());
}

TEST_CASE(otherPopupDuringACallIsLeftAlone) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.poll(102L);
    r.hold.screenChanged(777);  // e.g. a Check Control message
    r.hold.carPlayFocus(false);
    for (long t = 103L; t < 110L; ++t) {
        r.poll(t);
    }
    CHECK(!r.hold.pictureOnTop(r.io.service));
    CHECK(r.io.events.empty());
    CHECK(r.io.popups.empty());
}

TEST_CASE(popupPastItsLimitIsNotShownOverInACall) {
    CallRig r;
    r.hold.screenChanged(777);
    r.hold.carPlayFocus(false);
    for (long t = 102L; t < 240L; ++t) {
        r.poll(t);
    }
    CHECK(r.hold.pictureOnTop(r.io.service));  // outside a call the picture returns
    r.hold.callChanged(true, 240L);
    r.hold.screenChanged(plat::kActiveCallsScreen);
    r.poll(240L);
    CHECK(!r.hold.pictureOnTop(r.io.service));
}

TEST_CASE(blankStateUnfocusedAfterTheCallIsTakenBack) {
    CallRig r;
    r.hold.callChanged(true, 102L);
    r.callScreen(plat::kIncomingCallScreen);
    r.poll(102L);
    r.poll(103L);
    r.hold.callChanged(false, 110L);
    r.hold.screenChanged(50004);
    r.io.clearOutputs();
    r.poll(110L);
    r.poll(112L);
    r.poll(113L);
    CHECK_EQ(1U, r.holdsAsked());
    CHECK(r.io.popups.empty());
}

TEST_CASE(lostSessionGoesToOurMenuNotHome) {
    CallRig r;
    r.io.service = plat::ServiceState("connecting", 3003, 0);
    r.poll(102L);
    REQUIRE(r.io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvOpenMenu, r.io.events[0]);
    // The phone is back: CarPlay returns from our menu.
    r.hold.carPlayFocus(false);
    r.hold.carPlayVisible(false, 102L);
    r.hold.menuFocus(plat::rhmi::kMenuState, true, 102L, 102000L);
    r.io.service = plat::ServiceState("connected", 3003, 1);
    r.poll(104L);
    CHECK_EQ(1U, r.holdsAsked());

    // Leaving on purpose (CarPlay's own BMW icon) still ends on the iDrive main menu.
    CallRig q;
    q.io.service.overlay = 0;
    q.poll(102L);
    REQUIRE(q.io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvGoHome, q.io.events[0]);
}

TEST_CASE(emptyPageWithoutCarPlayIsLeft) {
    CallRig r;
    r.io.service = plat::ServiceState("connecting", 3003, 0);
    r.poll(102L);
    r.hold.carPlayVisible(false, 102L);
    r.poll(103L);
    r.io.clearOutputs();
    // iDrive's history brings the empty state back while the phone is away.
    r.hold.carPlayVisible(true, 110L);
    r.hold.carPlayFocus(true);
    r.poll(110L);
    CHECK(r.io.events.empty());
    r.poll(111L);
    r.poll(112L);
    REQUIRE(r.io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvOpenMenu, r.io.events[0]);

    // An iDrive screen over it, a call or the camera is never interrupted.
    for (int i = 0; i < 3; ++i) {
        r.hold.carPlayVisible(true, 120L);
        r.io.clearOutputs();
        if (i == 0) r.hold.screenChanged(3);
        if (i == 1) r.hold.callChanged(true, 120L);
        if (i == 2) r.hold.gearChanged(2);
        for (long t = 120L; t < 130L; ++t) {
            r.poll(t);
        }
        CHECK(r.io.events.empty());
        if (i == 1) r.hold.callChanged(false, 130L);
    }
}

TEST_CASE(evoSplashIntegrityAndRender) {
    CHECK(plat::EvoSplash::verifyIntegrity());

    uint8_t d1[32];
    uint8_t d2[32];
    const uint8_t glyph[4] = {0x01, 0x02, 0x03, 0x04};
    plat::EvoSplash::computeAssetDigest("Apple CarPlay", "github.com/oguzkarcan",
                                        "notice", glyph, sizeof(glyph), d1);
    plat::EvoSplash::computeAssetDigest("Apple CarPlay", "github.com/stolen",
                                        "notice", glyph, sizeof(glyph), d2);
    CHECK(memcmp(d1, d2, sizeof(d1)) != 0);

    std::vector<uint32_t> frame(800U * 480U, 0U);
    plat::EvoSplash::renderFrame(&frame[0], 800U, 480U, 256U, 256U);
    const uint32_t black = 0xff000000U;
    size_t title = 0U;
    size_t below = 0U;  // between the subtitle and the credit: no loading bar
    for (size_t i = 0U; i < frame.size(); ++i) {
        const size_t y = i / 800U;
        title += (y < 244U && frame[i] != black) ? 1U : 0U;
        below += (y >= 300U && y < 410U && frame[i] != black) ? 1U : 0U;
    }
    CHECK(title > 0U);
    CHECK_EQ(0U, below);

    // It fades in, then keeps dimming and brightening without ever going dark.
    CHECK_EQ(0U, plat::EvoSplash::titleLevel(0U));
    CHECK_EQ(256U, plat::EvoSplash::titleLevel(500U));
    CHECK_EQ(106U, plat::EvoSplash::titleLevel(1700U));
    CHECK_EQ(256U, plat::EvoSplash::titleLevel(2900U));
    for (uint64_t ms = 500U; ms < 10000U; ms += 50U) {
        const uint32_t a = plat::EvoSplash::titleLevel(ms);
        const uint32_t b = plat::EvoSplash::titleLevel(ms + 50U);
        CHECK(a >= 106U && a <= 256U);
        CHECK(a > b ? a - b < 12U : b - a < 12U);
    }
    // Half transparent: every pixel lets CarPlay through, none is brighter than its alpha.
    plat::EvoSplash::renderFrame(&frame[0], 800U, 480U, 256U, 128U);
    for (size_t i = 0U; i < frame.size(); ++i) {
        if ((frame[i] >> 24) != 127U || (frame[i] & 0xffU) > 127U) {
            CHECK(false);
            break;
        }
    }

    // It waits for the picture, keeps its minimum time, and never comes up over a ready picture.
    CHECK(plat::EvoSplash::staysUp(true, false, 60000U, 3000U));
    CHECK(plat::EvoSplash::staysUp(true, true, 2999U, 3000U));
    CHECK(!plat::EvoSplash::staysUp(true, true, 3000U, 3000U));
    CHECK(!plat::EvoSplash::staysUp(false, true, 100U, 3000U));
    CHECK(!plat::EvoSplash::staysUp(true, true, 0U, 0U));
}

TEST_CASE(evoSplashRedrawsOnlyTheTitleAtAFixedPace) {
    // A breathing frame drawn over an older one is the same picture as a whole new frame.
    const uint32_t sizes[3][2] = {{800U, 480U}, {1280U, 480U}, {320U, 240U}};
    for (size_t s = 0U; s < 3U; ++s) {
        const uint32_t w = sizes[s][0];
        const uint32_t h = sizes[s][1];
        std::vector<uint32_t> cached(w * h, 0x12345678U);
        std::vector<uint32_t> whole(w * h, 0U);
        plat::EvoSplash::renderFrame(&cached[0], w, h, 256U, 256U);
        const uint32_t levels[4] = {106U, 200U, 0U, 256U};
        for (size_t i = 0U; i < 4U; ++i) {
            plat::EvoSplash::repaintTitle(&cached[0], w, h, levels[i]);
            plat::EvoSplash::renderFrame(&whole[0], w, h, levels[i], 256U);
            CHECK(cached == whole);
        }
        const plat::EvoSplash::Area area = plat::EvoSplash::titleArea(w, h);
        CHECK(area.w > 0U && area.h > 0U);
        CHECK(area.x + area.w <= w && area.y + area.h <= h);
        CHECK(s == 2U || area.w * area.h < w * h / 8U);
    }

    // The next frame keeps the clock's pace; frames missed while busy are left out.
    CHECK_EQ(1040ULL, static_cast<unsigned long long>(plat::EvoSplash::nextFrameDue(1000U, 1000U)));
    CHECK_EQ(1040ULL, static_cast<unsigned long long>(plat::EvoSplash::nextFrameDue(1000U, 1015U)));
    CHECK_EQ(1540ULL, static_cast<unsigned long long>(plat::EvoSplash::nextFrameDue(1000U, 1500U)));
    CHECK_EQ(1540ULL, static_cast<unsigned long long>(plat::EvoSplash::nextFrameDue(0U, 1500U)));

    // Never a buffer the compositor still reads.
    CHECK_EQ(0, plat::EvoSplash::freeBuffer(false, false, 0));
    CHECK_EQ(1, plat::EvoSplash::freeBuffer(false, false, 1));
    CHECK_EQ(1, plat::EvoSplash::freeBuffer(true, false, 0));
    CHECK_EQ(0, plat::EvoSplash::freeBuffer(false, true, 1));
    CHECK_EQ(-1, plat::EvoSplash::freeBuffer(true, true, 0));
    CHECK_EQ(-1, plat::EvoSplash::freeBuffer(true, true, 1));
}

TEST_CASE(evoSplashNeverShowsAnOldBufferAroundTheTitle) {
    // The car's compositor keeps its own copy of each buffer and reads only the damaged part again.
    // The first commit is transparent, so a title-only damage of that buffer let CarPlay through
    // around a black box on every second frame.
    const uint32_t w = 800U;
    const uint32_t h = 480U;
    const uint32_t alphas[13] = {0U, 256U, 256U, 256U, 256U, 208U, 104U,
                                 0U, 256U, 256U, 256U, 52U,  256U};
    std::vector<uint32_t> drawn[2];
    std::vector<uint32_t> read[2];
    bool buffer_full[2] = {false, false};
    for (int i = 0; i < 2; ++i) {
        drawn[i].assign(w * h, 0U);
        read[i].assign(w * h, 0U);
    }
    bool shown_full = false;
    size_t title_only = 0U;
    for (size_t n = 0U; n < 13U; ++n) {
        const size_t b = n % 2U;
        const bool full = alphas[n] == 256U;
        const uint32_t level = 100U + static_cast<uint32_t>(n) * 10U;
        plat::EvoSplash::renderFrame(&drawn[b][0], w, h, level, alphas[n]);
        const plat::EvoSplash::Area a =
            plat::EvoSplash::changedArea(w, h, full, buffer_full[b], shown_full);
        for (uint32_t y = a.y; y < a.y + a.h; ++y) {
            for (uint32_t x = a.x; x < a.x + a.w; ++x) {
                read[b][y * w + x] = drawn[b][y * w + x];
            }
        }
        CHECK(read[b] == drawn[b]);
        title_only += a.w < w ? 1U : 0U;
        buffer_full[b] = full;
        shown_full = full;
    }
    CHECK_EQ(3U, title_only);  // breathing frames stay cheap once both buffers are whole
}

// =================================================================================================
// 5. HMI Plugin Shared Library (libEntryCarPlay.so) ABI, Guards & Mock Framework Lifecycle
// =================================================================================================

struct MockBmwEnv {
    void* fake_vtable_alloc[38];
    void* fake_runnable_vtbl[5];
    unsigned last_action_id;
    unsigned action_ids[16];
    plat::BmwActionDelegate actions[16];
    size_t action_count;
    unsigned state_ids[8];
    unsigned state_kinds[8];
    plat::BmwActionDelegate state_handlers[8];
    size_t state_count;
    plat::BmwCdsDelegate cds[12];
    size_t cds_count;
    std::vector<unsigned> triggered_events;
    std::vector<unsigned> updated_text_models;
    std::vector<void*> posted_runnables;
    bool base_on_init_called;
    bool base_on_finalize_called;
    bool dtor_called;

    MockBmwEnv()
        : last_action_id(0U),
          action_count(0U),
          state_count(0U),
          cds_count(0U),
          base_on_init_called(false),
          base_on_finalize_called(false),
          dtor_called(false) {
        memset(fake_vtable_alloc, 0, sizeof(fake_vtable_alloc));
        memset(fake_runnable_vtbl, 0, sizeof(fake_runnable_vtbl));
        memset(action_ids, 0, sizeof(action_ids));
        memset(actions, 0, sizeof(actions));
        memset(state_ids, 0, sizeof(state_ids));
        memset(state_kinds, 0, sizeof(state_kinds));
        memset(state_handlers, 0, sizeof(state_handlers));
        memset(cds, 0, sizeof(cds));
    }

    const plat::BmwActionDelegate* findAction(unsigned action_id) const {
        for (size_t i = 0U; i < action_count; ++i) {
            if (action_ids[i] == action_id) {
                return &actions[i];
            }
        }
        return NULL;
    }

    const plat::BmwActionDelegate* findState(unsigned state_id, unsigned kind) const {
        for (size_t i = 0U; i < state_count; ++i) {
            if (state_ids[i] == state_id && state_kinds[i] == kind) {
                return &state_handlers[i];
            }
        }
        return NULL;
    }

    bool invokeAction(unsigned action_id) const {
        const plat::BmwActionDelegate* d = findAction(action_id);
        if (d == NULL || d->stub == NULL) {
            return false;
        }
        plat::BmwParcelStorage p;
        memset(&p, 0, sizeof(p));
        return d->stub(d->object, p);
    }
};

static MockBmwEnv* g_mock_bmw = NULL;

void mockDeletingDtor(void* self) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->dtor_called = true;
    }
    ::operator delete(self);
}

void mockParcelCtorBool(plat::BmwParcelStorage* self, bool value) {
    self->storage[0] = value ? 1U : 0U;
}
void mockParcelDtor(plat::BmwParcelStorage*) {}
/// Like the car's: reading moves on, a second read of the same parcel gives false.
void mockParcelReadBool(const plat::BmwParcelStorage* self, bool& out) {
    out = (self->storage[0] != 0U);
    const_cast<plat::BmwParcelStorage*>(self)->storage[0] = 0U;
}
void mockBstrCtor(plat::BmwBasicStringChar* self, const char* s) {
    self->data = const_cast<char*>(s);
}
void mockBstrDtor(plat::BmwBasicStringChar* self) {
    self->data = NULL;
}
void mockTextIdCtor(plat::BmwTextIdStorage* self, unsigned id) {
    self->id = id;
    self->type = 0U;
}
void mockImageIdCtor(plat::BmwImageIdStorage* self, unsigned id) {
    self->id = id;
    self->type = 0U;
}
void mockPluginAppCtor(void* self,
                       void* /*dispatcher*/,
                       plat::BmwBasicStringChar* /*name*/,
                       unsigned /*major*/,
                       unsigned /*minor*/,
                       int /*rhmi_ver*/,
                       const void* /*params*/,
                       const void* /*config*/) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->fake_vtable_alloc[3] = reinterpret_cast<void*>(&mockDeletingDtor);
        *reinterpret_cast<void***>(self) = g_mock_bmw->fake_vtable_alloc + 2;
    }
}
void mockAddAction(void*, unsigned action_id, const plat::BmwActionDelegate& d) {
    if (g_mock_bmw != NULL && g_mock_bmw->action_count < 16U) {
        g_mock_bmw->last_action_id = action_id;
        g_mock_bmw->action_ids[g_mock_bmw->action_count] = action_id;
        g_mock_bmw->actions[g_mock_bmw->action_count] = d;
        ++g_mock_bmw->action_count;
    }
}
void mockAddState(void*, unsigned state_id, unsigned kind, const plat::BmwActionDelegate& d) {
    if (g_mock_bmw != NULL && g_mock_bmw->state_count < 8U) {
        g_mock_bmw->state_ids[g_mock_bmw->state_count] = state_id;
        g_mock_bmw->state_kinds[g_mock_bmw->state_count] = kind;
        g_mock_bmw->state_handlers[g_mock_bmw->state_count] = d;
        ++g_mock_bmw->state_count;
    }
}
void mockTriggerEvent(void*, unsigned ev) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->triggered_events.push_back(ev);
    }
}
void mockTriggerEventParcel(void*, unsigned ev, const plat::BmwParcelStorage&) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->triggered_events.push_back(ev);
    }
}
void mockPostRunnable(void*, void* r, unsigned) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->posted_runnables.push_back(r);
    }
}
void mockUpdateText(void*, unsigned /*model_id*/, const plat::BmwTextIdStorage& t) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->updated_text_models.push_back(t.id);
    }
}
void mockUpdateImage(void*, unsigned, const plat::BmwImageIdStorage&) {}
void mockUpdateBool(void*, unsigned, bool) {}
void mockSetProperty(void*, unsigned, unsigned, const plat::BmwParcelStorage&) {}
void mockCdsAdd(void*, plat::BmwBasicStringChar&, unsigned, const plat::BmwCdsDelegate& d) {
    if (g_mock_bmw != NULL && g_mock_bmw->cds_count < 12U) {
        g_mock_bmw->cds[g_mock_bmw->cds_count++] = d;
    }
}
bool mockOnInit(void*) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->base_on_init_called = true;
    }
    return true;
}
void mockOnFinalize(void*) {
    if (g_mock_bmw != NULL) {
        g_mock_bmw->base_on_finalize_called = true;
    }
}

void initMockFrameworkApi(plat::BmwFrameworkApi& api, MockBmwEnv& env) {
    api.parcel_ctor_bool = &mockParcelCtorBool;
    api.parcel_dtor = &mockParcelDtor;
    api.parcel_read_bool = &mockParcelReadBool;
    api.bstr_ctor_cstr = &mockBstrCtor;
    api.bstr_dtor = &mockBstrDtor;
    api.text_id_ctor = &mockTextIdCtor;
    api.image_id_ctor = &mockImageIdCtor;
    api.plugin_app_ctor = &mockPluginAppCtor;
    api.add_action_handler = &mockAddAction;
    api.add_state_handler = &mockAddState;
    api.trigger_event = &mockTriggerEvent;
    api.trigger_event_parcel = &mockTriggerEventParcel;
    api.post_runnable = &mockPostRunnable;
    api.update_model_text = &mockUpdateText;
    api.update_model_image = &mockUpdateImage;
    api.update_model_bool = &mockUpdateBool;
    api.set_property = &mockSetProperty;
    api.cds_add_handler = &mockCdsAdd;
    api.on_init = &mockOnInit;
    api.on_finalize = &mockOnFinalize;
    api.runnable_vtable = env.fake_runnable_vtbl;
}

void sendCds(const MockBmwEnv& env, size_t index, const char* text) {
    std::vector<uint16_t> wide(text, text + strlen(text) + 1U);
    plat::BmwBasicStringU16 value;
    value.data = &wide[0];
    env.cds[index].stub(env.cds[index].object, value);
}

size_t countText(const std::string& in, const std::string& what) {
    size_t n = 0U;
    for (size_t p = in.find(what); p != std::string::npos; p = in.find(what, p + what.size())) {
        ++n;
    }
    return n;
}

typedef void (*SetApiFn)(const plat::BmwFrameworkApi*,
                         const char*,
                         const char*,
                         const char*,
                         const plat::EntryCarPlayTestOptions*);

void invokeRunnableObj(void* runnable) {
    void** vptr = *reinterpret_cast<void***>(runnable);
    void (*run_fn)(void*) = NULL;
    memcpy(&run_fn, &vptr[2], sizeof(run_fn));
    run_fn(runnable);
}

#ifndef _WIN32
struct ChildWaitGuard {
    pid_t pid;
    bool wait_locally;

    ChildWaitGuard() : pid(0), wait_locally(true) {}
    ~ChildWaitGuard() {
        if (pid > 1) {
            kill(pid, SIGKILL);
            if (wait_locally) {
                int st = 0;
                waitpid(pid, &st, 0);
            }
        }
    }
};
#endif

TEST_CASE(testHmiPluginAbiAndMockFramework) {
    // 1. Crash guard & boot guard tests
    const std::string dir = makeTempDir("cp_hmi_guards");
    CHECK(!plat::isAppDisabledInDir(dir.c_str()));

    CHECK(plat::crashGuardAllowsInDir(dir.c_str(), 100L));
    CHECK(plat::crashGuardAllowsInDir(dir.c_str(), 110L));
    CHECK(plat::crashGuardAllowsInDir(dir.c_str(), 120L));
    CHECK(!plat::crashGuardAllowsInDir(dir.c_str(), 130L));  // 4th load blocked!

    bool stable = false;
    plat::resetGuardsWhenStableInDir(dir.c_str(), 100L, 150L, stable);
    CHECK(!stable);
    plat::resetGuardsWhenStableInDir(dir.c_str(), 100L, 225L, stable);
    CHECK(stable);
    CHECK(plat::crashGuardAllowsInDir(dir.c_str(), 230L));  // allowed again after reset!

    CHECK(plat::bootGuardAllowsInDir(dir.c_str(), 1000L));
    CHECK(plat::bootGuardAllowsInDir(dir.c_str(), 1100L));
    CHECK(plat::bootGuardAllowsInDir(dir.c_str(), 1200L));
    CHECK(!plat::bootGuardAllowsInDir(dir.c_str(), 1300L));  // 4th within 15 min blocked!

    // Clean guard files before dlopen test
    plat::removeFile(dir + "/app-guard");
    plat::removeFile(dir + "/bootguard");

#ifndef _WIN32
    // 2. Verify ARM32 struct offsets when compiled on 32-bit target
    if (sizeof(void*) == 4U) {
        CHECK_EQ(static_cast<size_t>(0x10U), offsetof(EntryPluginAppInfo, create));
        CHECK_EQ(static_cast<size_t>(0x14U), offsetof(EntryPluginAppInfo, destroy));
    }

    const std::string so_path = siblingBinaryPath("libEntryCarPlay.so");
    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);

    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);
    CHECK_EQ(static_cast<uint16_t>(1U), info->versionMajor);
    CHECK_EQ(static_cast<uint16_t>(0U), info->versionMinor);
    CHECK(strcmp(info->name, "Apple CarPlay") == 0);
    CHECK(strcmp(info->vendor, "EntryCarPlay") == 0);
    CHECK_EQ(static_cast<uint32_t>(1U), info->rhmiInterfaceVersion);
    REQUIRE(info->create != NULL);
    REQUIRE(info->destroy != NULL);

    SetApiFn set_api = NULL;
    void* set_api_sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(set_api_sym != NULL);
    memcpy(&set_api, &set_api_sym, sizeof(set_api));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;

    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);
    CHECK(api.isComplete());

    const std::string state_file = dir + "/state";
    set_api(&api, dir.c_str(), "cp-test-hmi-ctrl", state_file.c_str(), NULL);

    int dummy_disp = 0;
    int dummy_params = 0;
    int dummy_cfg = 0;
    void* app = info->create(&dummy_disp, "EntryCarPlay", &dummy_params, &dummy_cfg);
    REQUIRE(app != NULL);

    // Invoke vtable slot 22 (onInit)
    void** vtbl = *reinterpret_cast<void***>(app);
    REQUIRE(vtbl != NULL);
    bool (*on_init_hook)(void*) = NULL;
    memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
    REQUIRE(on_init_hook != NULL);
    CHECK(on_init_hook(app));
    CHECK(mock_env.base_on_init_called);
    CHECK_EQ(static_cast<size_t>(10U), mock_env.action_count);
    CHECK_EQ(static_cast<size_t>(4U), mock_env.state_count);
    CHECK(mock_env.findAction(plat::rhmi::kActStart) != NULL);
    CHECK(mock_env.findAction(plat::rhmi::kActStop) != NULL);
    CHECK(mock_env.findAction(plat::rhmi::kActKeepLogs) != NULL);
    CHECK(mock_env.findAction(plat::rhmi::kActCopyLogs) != NULL);
    CHECK(mock_env.findAction(plat::rhmi::kActUpdate) != NULL);
    CHECK(mock_env.findAction(plat::rhmi::kActDongle) != NULL);
    CHECK(mock_env.findAction(plat::rhmi::kActSpeakers) != NULL);
    CHECK(mock_env.findState(plat::rhmi::kMenuState, plat::rhmi::kHandlerFocus) != NULL);
    CHECK(mock_env.findState(plat::rhmi::kCarPlayState, plat::rhmi::kHandlerVisible) != NULL);
    REQUIRE(mock_env.posted_runnables.size() == 2U);

    // Invoke posted subscribeRun runnable and statusRun runnable
    invokeRunnableObj(mock_env.posted_runnables[0]);
    CHECK_EQ(static_cast<size_t>(10U), mock_env.cds_count);

    // Issue #12: a call's state and the ignition values go to app.log when they change, but
    // nothing else the car sends about a call.
    {
        sendCds(mock_env, 3U, "{\"callStatus\":{\"id\":1,\"state\":0}}");
        sendCds(mock_env, 3U, "{\"callStatus\":{\"id\":1,\"state\":2,\"name\":\"Alice\"}}");
        sendCds(mock_env, 3U, "{\"callStatus\":{\"id\":2,\"state\":2}}");
        sendCds(mock_env, 4U, "{\"callStatus\":{\"id\":1,\"state\":0}}");
        sendCds(mock_env, 8U, "{\"keyPosition\":{\"terminalStatus\":10}}");
        sendCds(mock_env, 8U, "{\"keyPosition\":{\"terminalStatus\":10}}");
        sendCds(mock_env, 8U, "{\"keyPosition\":{\"terminalStatus\":13}}");
        sendCds(mock_env, 9U, "{\"status\":2}");
        const std::string log = readTextFile(dir + "/app.log");
        CHECK_EQ(1U, countText(log, "callStatus0: state 0 -> 2"));
        CHECK_EQ(2U, countText(log, "callStatus0: state"));
        CHECK_EQ(1U, countText(log, "callStatus1: state"));
        CHECK_EQ(0U, countText(log, "Alice"));
        CHECK_EQ(1U, countText(log, "driving.keyPosition = '{\"keyPosition\":{\"terminalStatus\":10}}'"));
        CHECK_EQ(2U, countText(log, "driving.keyPosition"));
        CHECK_EQ(1U, countText(log, "engine.status = '{\"status\":2}'"));
    }
    invokeRunnableObj(mock_env.posted_runnables[1]);

    // Invoke vtable slot 23 (onFinalize) and destroy
    void (*on_fin_hook)(void*) = NULL;
    memcpy(&on_fin_hook, &vtbl[23], sizeof(on_fin_hook));
    REQUIRE(on_fin_hook != NULL);
    on_fin_hook(app);
    CHECK(mock_env.base_on_finalize_called);

    info->destroy(app);
    CHECK(mock_env.dtor_called);

    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_bmw = NULL;
    dlclose(handle);
#endif
    removeTempDir(dir);
}

TEST_CASE(testHmiPluginErrorGuardsAndEdgeCases) {
#ifdef _WIN32
    return;
#else
    const std::string dir = makeTempDir("cp_hmi_errguards");
    const std::string state_file = dir + "/state";
    const std::string guard_file = dir + "/app-guard";
    const std::string disable_file = dir + "/app.disable";
    const std::string so_path = siblingBinaryPath("libEntryCarPlay.so");

    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);

    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);
    SetApiFn set_api = NULL;
    void* set_api_sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(set_api_sym != NULL);
    memcpy(&set_api, &set_api_sym, sizeof(set_api));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);

    int dummy_disp = 0;
    int dummy_params = 0;
    int dummy_cfg = 0;

    // 1. app.disable prevents createApp and does not create app-guard
    const uint8_t one[2] = {'1', '\n'};
    REQUIRE(plat::writeFileAtomic(disable_file, one, sizeof(one)));
    set_api(&api, dir.c_str(), "cp-test-err-ctrl", state_file.c_str(), NULL);
    CHECK(info->create(&dummy_disp, "EntryCarPlay", &dummy_params, &dummy_cfg) == NULL);
    CHECK(!plat::pathExists(guard_file));
    plat::removeFile(disable_file);

    // 2. app-guard with 3 recent entries blocks createApp
    const long now_sec = static_cast<long>(time(NULL));
    char three_guards[128];
    snprintf(three_guards, sizeof(three_guards), "%ld\n%ld\n%ld\n",
             now_sec - 30, now_sec - 20, now_sec - 10);
    REQUIRE(plat::writeFileAtomic(
        guard_file, reinterpret_cast<const uint8_t*>(three_guards), strlen(three_guards)));
    CHECK(info->create(&dummy_disp, "EntryCarPlay", &dummy_params, &dummy_cfg) == NULL);
    CHECK_EQ(static_cast<size_t>(3U), countNonEmptyLines(readTextFile(guard_file)));
    plat::removeFile(guard_file);

    // 3. Missing framework API returns NULL and does NOT consume an app-guard entry
    char one_guard[64];
    snprintf(one_guard, sizeof(one_guard), "%ld\n", now_sec - 10);
    REQUIRE(plat::writeFileAtomic(
        guard_file, reinterpret_cast<const uint8_t*>(one_guard), strlen(one_guard)));
    set_api(NULL, dir.c_str(), "cp-test-err-ctrl", state_file.c_str(), NULL);
    CHECK(info->create(&dummy_disp, "EntryCarPlay", &dummy_params, &dummy_cfg) == NULL);
    CHECK_EQ(static_cast<size_t>(1U), countNonEmptyLines(readTextFile(guard_file)));

    // 4. Successful createApp + duplicate createApp does NOT consume extra guard entry
    set_api(&api, dir.c_str(), "cp-test-err-ctrl", state_file.c_str(), NULL);
    void* app = info->create(&dummy_disp, "EntryCarPlay", &dummy_params, &dummy_cfg);
    REQUIRE(app != NULL);
    CHECK_EQ(static_cast<size_t>(2U), countNonEmptyLines(readTextFile(guard_file)));
    CHECK(info->create(&dummy_disp, "EntryCarPlay", &dummy_params, &dummy_cfg) == NULL);
    CHECK_EQ(static_cast<size_t>(2U), countNonEmptyLines(readTextFile(guard_file)));

    // 5. appOnError (vtable slot 21) handles non-NULL and NULL message cleanly
    void** vtbl = *reinterpret_cast<void***>(app);
    REQUIRE(vtbl != NULL);
    void (*on_error_hook)(void*, unsigned, const plat::BmwBasicStringChar&) = NULL;
    memcpy(&on_error_hook, &vtbl[21], sizeof(on_error_hook));
    REQUIRE(on_error_hook != NULL);

    plat::BmwBasicStringChar msg_ok;
    msg_ok.data = const_cast<char*>("rhmi test warning");
    on_error_hook(app, 42U, msg_ok);
    plat::BmwBasicStringChar msg_null;
    msg_null.data = NULL;
    on_error_hook(app, 43U, msg_null);

    const std::string app_log = readTextFile(dir + "/app.log");
    CHECK(app_log.find("onError 42: rhmi test warning") != std::string::npos);
    CHECK(app_log.find("onError 43: (null)") != std::string::npos);

    // 5b. app.log over the 512 KiB cap rotates to app.old.log; the new line starts a fresh app.log.
    {
        const std::string log_path = dir + "/app.log";
        const std::string old_path = dir + "/app.old.log";
        const std::string big(static_cast<size_t>(plat::kKeptLogMaxBytes) + 100U, 'Z');
        FILE* bf = fopen(log_path.c_str(), "wb");
        REQUIRE(bf != NULL);
        fwrite(big.data(), 1U, big.size(), bf);
        fclose(bf);
        on_error_hook(app, 44U, msg_ok);
        struct stat old_st;
        REQUIRE(stat(old_path.c_str(), &old_st) == 0);
        CHECK_EQ(static_cast<off_t>(big.size()), old_st.st_size);
        const std::string fresh = readTextFile(log_path);
        CHECK(fresh.find("onError 44: rhmi test warning") != std::string::npos);
        CHECK(fresh.find('Z') == std::string::npos);
        CHECK(fresh.size() < 1024U);
        // Under the cap nothing is rotated again.
        on_error_hook(app, 45U, msg_ok);
        REQUIRE(stat(old_path.c_str(), &old_st) == 0);
        CHECK_EQ(static_cast<off_t>(big.size()), old_st.st_size);
        CHECK(readTextFile(log_path).find("onError 45") != std::string::npos);
        CHECK(readTextFile(log_path).find("onError 44") != std::string::npos);
    }

    // 6. destroyApp(NULL) is a safe no-op, followed by normal destroy
    info->destroy(NULL);
    info->destroy(app);
    CHECK(mock_env.dtor_called);

    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

TEST_CASE(testHmiPluginStopEscalationAndPidGuard) {
#ifdef _WIN32
    return;
#else
    const std::string dir = makeTempDir("cp_hmi_stop");
    const std::string state_file = dir + "/state";
    const std::string stop_file = dir + "/stop/STOP";
    const std::string service_log = dir + "/service.log";
    const std::string app_log = dir + "/app.log";
    const std::string self_exe = selfExePath();
    const std::string carplayd_bin = siblingBinaryPath("carplayd");
    const std::string so_path = siblingBinaryPath("libEntryCarPlay.so");

    char ctrl_name[64];
    snprintf(ctrl_name, sizeof(ctrl_name), "cp-test-stop-%d", static_cast<int>(getpid()));

    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);
    SetApiFn set_api = NULL;
    void* set_api_sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(set_api_sym != NULL);
    memcpy(&set_api, &set_api_sym, sizeof(set_api));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);

    plat::EntryCarPlayTestOptions opts;
    opts.stop_file = stop_file.c_str();
    opts.service_bin = self_exe.c_str();
    opts.service_log = service_log.c_str();
    opts.stop_term_ms = 40L;
    opts.stop_kill_ms = 120L;
    opts.stop_giveup_ms = 500L;
    opts.launch_debounce_ms = 0L;

    // A0. onStopRow creates STOP file & sends "quit" over a bound EvoControl channel
    {
        ControlCapture cap;
        plat::EvoControl ctrl;
        REQUIRE(ctrl.start(ctrl_name, state_file.c_str(), &ControlCapture::onCmd, &cap));

        set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &opts);
        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        REQUIRE(on_init_hook(app));

        CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
        CHECK(plat::pathExists(stop_file));
        const int64_t q_dl = plat::monotonicMillis() + 1000;
        while (plat::monotonicMillis() < q_dl && !cap.hasVerb("quit")) {
            sleepMs(10);
        }
        CHECK(cap.hasVerb("quit"));

        info->destroy(app);
        ctrl.stop();
        plat::removeFile(state_file);
        plat::removeFile(stop_file);
    }

    // A. Direct child (`kService` ignoring SIGTERM) spawned via onStartRow escalates SIGTERM -> SIGKILL
    // B. Start after Stop unlinks STOP file and cancels pending escalation
    {
        plat::removeFile(dir + "/app-guard");
        mock_env = MockBmwEnv();
        set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &opts);
        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        REQUIRE(on_init_hook(app));
        REQUIRE(mock_env.posted_runnables.size() == 2U);
        void* status_runnable = mock_env.posted_runnables[1];

        // Spawn mock hung service (--service ignores SIGTERM)
        CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
        const pid_t svc_pid = waitForMockPidInLog(service_log, 0, 2000);
        REQUIRE(svc_pid > 1);
        CHECK(testPidAliveNotZombie(svc_pid));

        CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
        CHECK(plat::pathExists(stop_file));

        // Past stop_term_ms (40 ms), before stop_kill_ms (120 ms): SIGTERM sent, process ignores it
        sleepMs(55);
        invokeRunnableObj(status_runnable);
        CHECK(waitForLogSubstring(app_log, "-> SIGTERM", 500));
        CHECK(testPidAliveNotZombie(svc_pid));

        // Past stop_kill_ms (120 ms): SIGKILL sent and child reaped
        sleepMs(85);
        invokeRunnableObj(status_runnable);
        CHECK(waitForLogSubstring(app_log, "-> SIGKILL", 500));
        CHECK(waitForPidReaped(svc_pid, app_log, 2000));

        // B. Start after Stop unlinks STOP file and cancels pending escalation
        CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
        CHECK(plat::pathExists(stop_file));
        CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
        CHECK(!plat::pathExists(stop_file));
        const pid_t svc_pid2 = waitForMockPidInLog(service_log, svc_pid, 2000);
        REQUIRE(svc_pid2 > 1);
        sleepMs(150);  // Well past stop_kill_ms: must NOT kill newly started child!
        invokeRunnableObj(status_runnable);
        CHECK(testPidAliveNotZombie(svc_pid2));

        // Clean up svc_pid2 before resetting session
        kill(svc_pid2, SIGKILL);
        CHECK(waitForPidReaped(svc_pid2, app_log, 2000));

        info->destroy(app);
        plat::removeFile(state_file);
        plat::removeFile(stop_file);
    }

    // C. kSupervisor + frozen real carplayd: only verified carplayd receives SIGTERM -> SIGKILL
    {
        plat::removeFile(dir + "/app-guard");
        plat::removeFile(service_log);
        mock_env = MockBmwEnv();
        plat::EntryCarPlayTestOptions sup_opts = opts;
        sup_opts.supervisor_bin = self_exe.c_str();
        sup_opts.service_bin = NULL;  // expected basename stays "carplayd"

        const std::string daemon_data = dir + "/daemon_data";
        mkdir(daemon_data.c_str(), 0700);
        set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &sup_opts);

        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        REQUIRE(on_init_hook(app));
        REQUIRE(mock_env.posted_runnables.size() == 2U);
        void* status_runnable = mock_env.posted_runnables[1];

        // Spawn mock supervisor through launchDaemonProcess
        CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
        const pid_t sup_pid = waitForMockPidInLog(service_log, 0, 2000);
        REQUIRE(sup_pid > 1);

        // Spawn real carplayd as a direct child of the test so we can waitpid() and SIGSTOP it
        ChildWaitGuard carplayd_guard;
        const pid_t dpid = fork();
        REQUIRE(dpid >= 0);
        if (dpid == 0) {
            const char* dargv[] = {
                carplayd_bin.c_str(),
                "--no-ilm-size",
                "--no-wireless",  // no connection at all: this machine has no MFi chip
                "--no-video",
                "--no-audio",
                "--no-input",
                "--port", "0",
                "--data-dir", daemon_data.c_str(),
                "--control-name", ctrl_name,
                "--state-file", state_file.c_str(),
                NULL
            };
            execv(carplayd_bin.c_str(), const_cast<char* const*>(dargv));
            _exit(127);
        }
        carplayd_guard.pid = dpid;

        // Wait until carplayd writes its state file with its own PID
        const int64_t st_dl = plat::monotonicMillis() + 3000;
        bool state_ready = false;
        while (plat::monotonicMillis() < st_dl) {
            const plat::ServiceState st = plat::readServiceStateFile(state_file.c_str(), NULL);
            if (st.pid == static_cast<int>(dpid)) {
                state_ready = true;
                break;
            }
            sleepMs(20);
        }
        REQUIRE(state_ready);

        // Freeze carplayd so it cannot respond to STOP or "quit" or SIGTERM until SIGKILL
        REQUIRE(kill(dpid, SIGSTOP) == 0);

        CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
        CHECK(plat::pathExists(stop_file));

        sleepMs(55);
        invokeRunnableObj(status_runnable);
        CHECK(waitForLogSubstring(app_log, "verified daemon pid", 500));
        CHECK(testPidAliveNotZombie(sup_pid));

        sleepMs(85);
        invokeRunnableObj(status_runnable);

        const int64_t kill_dl = plat::monotonicMillis() + 2000;
        int dstatus = 0;
        pid_t wr = 0;
        while (plat::monotonicMillis() < kill_dl) {
            wr = waitpid(dpid, &dstatus, WNOHANG);
            if (wr == dpid) {
                break;
            }
            sleepMs(10);
        }
        CHECK_EQ(dpid, wr);
        CHECK(WIFSIGNALED(dstatus) && WTERMSIG(dstatus) == SIGKILL);
        carplayd_guard.pid = 0;  // already reaped
        CHECK(testPidAliveNotZombie(sup_pid));  // supervisor was never signalled!

        // Stop mock supervisor cleanly and wait for plugin reaper before next sub-case
        kill(sup_pid, SIGKILL);
        CHECK(waitForPidReaped(sup_pid, app_log, 2000));

        info->destroy(app);
        plat::removeFile(state_file);
        plat::removeFile(stop_file);
    }

    // D. Negative PID-verification test: unrelated process in state_file must NOT be signalled
    {
        plat::removeFile(dir + "/app-guard");
        mock_env = MockBmwEnv();
        plat::EntryCarPlayTestOptions neg_opts = opts;
        neg_opts.service_bin = NULL;  // expects "carplayd", whereas child is "test_carplay_daemon"

        ChildWaitGuard unrelated_guard;
        const pid_t other_pid = fork();
        REQUIRE(other_pid >= 0);
        if (other_pid == 0) {
            const char* uargv[] = {self_exe.c_str(), "--mock-hang", NULL};
            execv(self_exe.c_str(), const_cast<char* const*>(uargv));
            _exit(127);
        }
        unrelated_guard.pid = other_pid;
        sleepMs(40);
        REQUIRE(testPidAliveNotZombie(other_pid));

        char fake_state[64];
        snprintf(fake_state, sizeof(fake_state), "connected %d 0\n", static_cast<int>(other_pid));
        REQUIRE(plat::writeFileAtomic(
            state_file, reinterpret_cast<const uint8_t*>(fake_state), strlen(fake_state)));

        set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &neg_opts);
        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        REQUIRE(on_init_hook(app));
        REQUIRE(mock_env.posted_runnables.size() == 2U);
        void* status_runnable = mock_env.posted_runnables[1];

        CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
        sleepMs(55);
        invokeRunnableObj(status_runnable);
        sleepMs(85);
        invokeRunnableObj(status_runnable);
        sleepMs(50);

        // Unrelated process must STILL be alive (SIGTERM/SIGKILL refused)
        CHECK(testPidAliveNotZombie(other_pid));

        info->destroy(app);
        // unrelated_guard kills & reaps other_pid cleanly here
    }

    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

// =================================================================================================
// 6. Full CarPlayDaemon End-to-End Integration Test (Simulated iPhone + Mock HALs)
// =================================================================================================

struct DaemonMockHal {
    plat::Mutex mu;
    bool xsv_opened;
    unsigned xsv_opens;
    bool xsv_started;
    uint32_t decoded_frames;
    uint32_t alsa_opens;
    uint64_t alsa_frames_written;
    std::vector<std::string> alsa_devices;
    int vmost_fds[2];
    plat::VmostCallback vmost_cb;
    void* vmost_user;
    std::string vehicle_calls;  // what went to the car's fblock 0x05

    DaemonMockHal()
        : xsv_opened(false),
          xsv_opens(0U),
          xsv_started(false),
          decoded_frames(0U),
          alsa_opens(0U),
          alsa_frames_written(0ULL),
          vmost_cb(NULL),
          vmost_user(NULL) {
        vmost_fds[0] = -1;
        vmost_fds[1] = -1;
    }

    bool initVmostPipe() {
#ifndef _WIN32
        return pipe(vmost_fds) == 0;
#else
        return false;
#endif
    }

    void closeVmostPipe() {
#ifndef _WIN32
        if (vmost_fds[0] >= 0) close(vmost_fds[0]);
        if (vmost_fds[1] >= 0) close(vmost_fds[1]);
        vmost_fds[0] = -1;
        vmost_fds[1] = -1;
#endif
    }
};

static DaemonMockHal* g_hal = NULL;

struct MockXsvEvent {
    int words[5];
};

struct FakeXsvDecoder {
    std::vector<MockXsvEvent> pending_events;
};

int mockDrmOpen(const char*, const char*) { return 77; }
void mockDrmClose(int) {}
struct omap_device* mockOmapDevNew(int) {
    return reinterpret_cast<struct omap_device*>(0x1001);
}
void mockOmapDevDel(struct omap_device*) {}
struct omap_bo* mockOmapBoNew(struct omap_device*, uint32_t sz, uint32_t) {
    uint8_t* mem = new uint8_t[sz];
    memset(mem, 0, sz);
    return reinterpret_cast<struct omap_bo*>(mem);
}
void mockOmapBoDel(struct omap_bo* bo) { delete[] reinterpret_cast<uint8_t*>(bo); }
int mockOmapBoDmabuf(struct omap_bo*) {
#ifndef _WIN32
    return dup(0);
#else
    return 10;
#endif
}
void* mockOmapBoMap(struct omap_bo* bo) { return reinterpret_cast<void*>(bo); }

plat::xsv_handle mockXsvOpen(int, uint32_t, const char*) {
    FakeXsvDecoder* d = new FakeXsvDecoder();
    if (g_hal) {
        plat::LockGuard lock(g_hal->mu);
        g_hal->xsv_opened = true;
        g_hal->xsv_opens += 1U;
    }
    return reinterpret_cast<plat::xsv_handle>(d);
}
void mockXsvClose(plat::xsv_handle h) {
    delete static_cast<FakeXsvDecoder*>(h);
}
int mockXsvConfigureStream(plat::xsv_handle, uint32_t, uint32_t, float) { return 0; }
int mockXsvSetOutputDimension(plat::xsv_handle, uint32_t, uint32_t) { return 0; }
int mockXsvSetInputViewport(plat::xsv_handle, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
int mockXsvDecodeVideoFrame(plat::xsv_handle h, int dmabuf_fd, uint32_t) {
    if (!h) return -1;
    FakeXsvDecoder* d = static_cast<FakeXsvDecoder*>(h);
    if (g_hal) {
        plat::LockGuard lock(g_hal->mu);
        g_hal->decoded_frames += 1U;
        MockXsvEvent ev1;
        memset(&ev1, 0, sizeof(ev1));
        ev1.words[0] = plat::XSV_EVENT_DMABUF_COMPLETE;
        ev1.words[1] = dmabuf_fd;
        d->pending_events.push_back(ev1);
        MockXsvEvent ev2;
        memset(&ev2, 0, sizeof(ev2));
        ev2.words[0] = plat::XSV_EVENT_FRAME;
        d->pending_events.push_back(ev2);
    }
    return 0;
}
int mockXsvStart(plat::xsv_handle h) {
    if (g_hal) {
        plat::LockGuard lock(g_hal->mu);
        g_hal->xsv_started = true;
        if (h) {
            FakeXsvDecoder* d = static_cast<FakeXsvDecoder*>(h);
            MockXsvEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.words[0] = plat::XSV_EVENT_PLAYING;
            d->pending_events.push_back(ev);
        }
    }
    return 0;
}
int mockXsvStop(plat::xsv_handle) { return 0; }
int mockXsvPause(plat::xsv_handle) { return 0; }
int mockXsvUpdate(plat::xsv_handle) { return 0; }
int mockXsvEnableFrameEvents(plat::xsv_handle) { return 0; }
int mockXsvDisableFrameEvents(plat::xsv_handle) { return 0; }
int mockXsvReceiveEvent(plat::xsv_handle h, int* event_out, int) {
    if (!h || !event_out) return -1;
    FakeXsvDecoder* d = static_cast<FakeXsvDecoder*>(h);
    if (g_hal) {
        plat::LockGuard lock(g_hal->mu);
        if (!d->pending_events.empty()) {
            const MockXsvEvent ev = d->pending_events.front();
            d->pending_events.erase(d->pending_events.begin());
            memcpy(event_out, ev.words, sizeof(ev.words));
            return 0;
        }
    }
    sleepMs(5);
    memset(event_out, 0, 5U * sizeof(int));
    return 0;
}
int mockXsvGetEventQueueFd(plat::xsv_handle) { return -1; }

int mockAlsaOpen(void** pcm, const char* name, int, int) {
    *pcm = reinterpret_cast<void*>(0x2001);
    if (g_hal) {
        plat::LockGuard lock(g_hal->mu);
        g_hal->alsa_opens += 1U;
        g_hal->alsa_devices.push_back(name ? name : "");
    }
    return 0;
}
int mockAlsaSetParams(void*, int, int, unsigned int, unsigned int, int, unsigned int) { return 0; }
long mockAlsaWritei(void*, const void*, unsigned long frames) {
    if (g_hal) {
        plat::LockGuard lock(g_hal->mu);
        g_hal->alsa_frames_written += frames;
    }
    return static_cast<long>(frames);
}
long mockAlsaReadi(void*, void* buf, unsigned long frames) {
    memset(buf, 0, frames * 2U);
    sleepMs(10);
    return static_cast<long>(frames);
}
int mockAlsaRecover(void*, int, int) { return 0; }
int mockAlsaPrepare(void*) { return 0; }
int mockAlsaDrop(void*) { return 0; }
int mockAlsaDrain(void*) { return 0; }
int mockAlsaClose(void*) { return 0; }
const char* mockAlsaStrerror(int) { return "mock-alsa-ok"; }

int mockVmostConnect(plat::VmostCallback cb, void* user, int) {
    if (!g_hal) return -1;
    plat::LockGuard lock(g_hal->mu);
    g_hal->vmost_cb = cb;
    g_hal->vmost_user = user;
    return 0;
}
int mockVmostReg(uint8_t fblock, uint8_t) {
    if (g_hal && fblock == 0x05U) {
        plat::LockGuard lock(g_hal->mu);
        g_hal->vehicle_calls += "reg ";
    }
    return 0;
}
int mockVmostDereg(uint8_t, uint8_t) { return 0; }
int mockVmostFd(int* fd) {
    if (!g_hal || !fd) return -1;
    *fd = g_hal->vmost_fds[0];
    return (*fd >= 0) ? 0 : -1;
}
/// One message of the car's gear, as DaemonMockHal's pipe carries it.
struct GearWire {
    uint16_t fkt;
    uint8_t value;
};
int mockVmostProc() {
#ifndef _WIN32
    GearWire w;
    if (!g_hal || read(g_hal->vmost_fds[0], &w, sizeof(w)) != static_cast<ssize_t>(sizeof(w))) {
        return -1;
    }
    plat::VmostCallback cb = NULL;
    void* user = NULL;
    {
        plat::LockGuard lock(g_hal->mu);
        cb = g_hal->vmost_cb;
        user = g_hal->vmost_user;
    }
    plat::VmostMsgOut m;  // same layout as a received message
    plat::buildVmostGet(m, 0x05U, 0x00U, w.fkt, &w.value, 1U);
    m.op = plat::kMostOpStatus;
    cb(&m, user);
#endif
    return 0;
}
int mockVmostDisc() { return 0; }
int mockVmostSend(void* msg) {
    const plat::VmostMsgOut* m = static_cast<const plat::VmostMsgOut*>(msg);
    if (g_hal && m->fblock == 0x05U) {
        char one[32];
        snprintf(one, sizeof(one), "%03x.op%u ", static_cast<unsigned>(m->fkt),
                 static_cast<unsigned>(m->op));
        plat::LockGuard lock(g_hal->mu);
        g_hal->vehicle_calls += one;
    }
    return 0;
}

// ---- Simulated iPhone Helpers ----

Bytes sha512Bytes(const Bytes& data) {
    Bytes out(64);
    crypto::sha512(data.empty() ? NULL : &data[0], data.size(), &out[0]);
    return out;
}

Bytes strToBytes(const std::string& s) { return Bytes(s.begin(), s.end()); }

Bytes hkdf32(const Bytes& ikm, const std::string& salt, const std::string& info_label) {
    Bytes out;
    crypto::hkdfSha512(ikm, salt, info_label, 32, out);
    return out;
}

Bytes makeLabelNonce12(const char* label) {
    Bytes n(12, 0);
    memcpy(&n[4], label, 8);
    return n;
}

Bytes encodeBplist(const bplist::Value& v) {
    Bytes b;
    bplist::encode(v, b);
    return b;
}

struct SimPhone {
    plat::Reactor& reactor;
    std::string id;
    crypto::Ed25519KeyPair ltsk;
    std::string acc_id;
    Bytes acc_ltpk;

    plat::TcpConnection control_conn;
    plat::TcpConnection event_conn;
    plat::TcpConnection screen_conn;
    plat::UdpSocket audio_sock;
    plat::UdpSocket timing_sock;

    rtsp::Parser control_parser;
    rtsp::Parser event_parser;
    std::unique_ptr<ControlCipher> control_cipher;
    std::unique_ptr<ControlCipher> event_cipher;
    int cseq;
    Bytes shared_secret;

    std::vector<bplist::Value> event_commands;

    SimPhone(plat::Reactor& r, const std::string& ctrl_id)
        : reactor(r), id(ctrl_id), cseq(0) {
        const Bytes seed = sha512Bytes(strToBytes("sim-phone-seed-" + ctrl_id));
        crypto::ed25519FromSeed(&seed[0], ltsk);
    }

    ~SimPhone() {
        screen_conn.close();
        event_conn.close();
        control_conn.close();
        audio_sock.close();
        timing_sock.close();
    }

    bool connectTcp(plat::TcpConnection& conn, const plat::Address& dest) {
        if (!conn.connect(dest)) return false;
        const int64_t dl = plat::monotonicMillis() + 3000;
        while (conn.connecting() && plat::monotonicMillis() < dl) {
            reactor.runOnce(5);
            const plat::IoStatus st = conn.finishConnect();
            if (st == plat::kIoOk) break;
            if (st == plat::kIoError) return false;
        }
        for (int i = 0; i < 4; ++i) {
            reactor.runOnce(5);
        }
        return conn.isOpen();
    }

    bool sendRaw(plat::TcpConnection& conn, const Bytes& data) {
        if (data.empty()) return true;
        if (conn.send(&data[0], data.size()) != plat::TcpConnection::kSendOk) return false;
        const int64_t dl = plat::monotonicMillis() + 3000;
        while (conn.wantsWrite() && plat::monotonicMillis() < dl) {
            reactor.runOnce(5);
            conn.flush();
        }
        for (int i = 0; i < 2; ++i) {
            reactor.runOnce(5);
        }
        return !conn.wantsWrite();
    }

    bool request(const std::string& method,
                 const std::string& path,
                 const std::string& content_type,
                 const Bytes& body,
                 int& status_out,
                 rtsp::Request& resp_out) {
        ++cseq;
        rtsp::HeaderList hdrs;
        if (!content_type.empty()) {
            hdrs.push_back(rtsp::Header("Content-Type", content_type));
        }
        hdrs.push_back(rtsp::Header("CSeq", rtsp::toDecimal(cseq)));
        hdrs.push_back(rtsp::Header("User-Agent", "AirPlay/770.8.1"));

        Bytes wire;
        rtsp::buildRequest(method, path, "RTSP/1.0", hdrs, body, wire);
        Bytes to_send = wire;
        const bool encrypted = (control_cipher.get() != NULL);
        if (encrypted) {
            to_send.clear();
            if (!control_cipher->encrypt(wire, to_send)) return false;
        }
        if (!sendRaw(control_conn, to_send)) return false;

        std::vector<rtsp::Request> msgs;
        uint8_t buf[16384];
        const int64_t dl = plat::monotonicMillis() + 3000;
        while (msgs.empty() && plat::monotonicMillis() < dl) {
            reactor.runOnce(5);
            size_t n = 0;
            const plat::IoStatus st = control_conn.read(buf, sizeof(buf), n);
            if (st == plat::kIoOk && n > 0) {
                Bytes plain;
                if (encrypted) {
                    if (!control_cipher->feed(buf, n, plain)) return false;
                } else {
                    plain.assign(buf, buf + n);
                }
                if (!plain.empty()) {
                    if (!control_parser.feed(plain, msgs)) return false;
                }
            }
        }
        if (msgs.size() != 1U || !msgs[0].isResponse()) return false;
        resp_out = msgs[0];
        status_out = atoi(resp_out.path.c_str());
        return true;
    }

    bool pairVerify() {
        const Bytes eph_seed = sha512Bytes(strToBytes("sim-phone-eph-seed"));
        crypto::X25519KeyPair eph;
        crypto::x25519FromSecret(&eph_seed[0], eph);

        Items m1;
        m1.push_back(tlv8::Item::fromByte(tlv8::kTagState, 1));
        m1.push_back(tlv8::Item(tlv8::kTagPublicKey, Bytes(eph.public_key, eph.public_key + 32)));
        int status = 0;
        rtsp::Request m2_resp;
        if (!request("POST", "/pair-verify", rtsp::kContentTypePairingTlv8, tlv8::encode(m1), status, m2_resp) ||
            status != 200) {
            return false;
        }
        Items m2;
        if (!tlv8::decode(m2_resp.body, m2)) return false;
        const tlv8::Item* pk_it = tlv8::findFirst(m2, tlv8::kTagPublicKey);
        if (!pk_it || pk_it->value.size() != 32U) return false;
        const Bytes acc_eph = pk_it->value;

        shared_secret.assign(32, 0);
        if (!crypto::x25519SharedSecret(eph.secret_key, &acc_eph[0], &shared_secret[0])) {
            return false;
        }
        const Bytes session_key =
            hkdf32(shared_secret, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");

        Bytes info_bytes(eph.public_key, eph.public_key + 32);
        info_bytes.insert(info_bytes.end(), id.begin(), id.end());
        info_bytes.insert(info_bytes.end(), acc_eph.begin(), acc_eph.end());
        uint8_t sig[64];
        crypto::ed25519Sign(ltsk.secret_key, &info_bytes[0], info_bytes.size(), sig);

        Items sub;
        sub.push_back(tlv8::Item(tlv8::kTagIdentifier, strToBytes(id)));
        sub.push_back(tlv8::Item(tlv8::kTagSignature, Bytes(sig, sig + 64)));
        const Bytes sub_plain = tlv8::encode(sub);
        const Bytes nonce3 = makeLabelNonce12("PV-Msg03");
        Bytes sub_ct;
        crypto::chacha20Poly1305Seal(&session_key[0], &nonce3[0], NULL, 0,
                                     &sub_plain[0], sub_plain.size(), sub_ct);

        Items m3;
        m3.push_back(tlv8::Item::fromByte(tlv8::kTagState, 3));
        m3.push_back(tlv8::Item(tlv8::kTagEncryptedData, sub_ct));
        rtsp::Request m4_resp;
        if (!request("POST", "/pair-verify", rtsp::kContentTypePairingTlv8, tlv8::encode(m3), status, m4_resp) ||
            status != 200) {
            return false;
        }

        const Bytes c_read = hkdf32(shared_secret, "Control-Salt", "Control-Read-Encryption-Key");
        const Bytes c_write = hkdf32(shared_secret, "Control-Salt", "Control-Write-Encryption-Key");
        control_cipher.reset(new ControlCipher(&c_read[0], &c_write[0]));

        const Bytes e_read = hkdf32(shared_secret, "Events-Salt", "Events-Write-Encryption-Key");
        const Bytes e_write = hkdf32(shared_secret, "Events-Salt", "Events-Read-Encryption-Key");
        event_cipher.reset(new ControlCipher(&e_read[0], &e_write[0]));
        return true;
    }

    Bytes streamOutputKey(uint64_t id_val) const {
        return hkdf32(shared_secret,
                      "DataStream-Salt" + rtsp::toDecimalUnsigned(id_val),
                      "DataStream-Output-Encryption-Key");
    }

    void pumpEventChannel() {
        if (!event_conn.isOpen() || event_cipher.get() == NULL) return;
        uint8_t buf[16384];
        for (;;) {
            size_t n = 0;
            const plat::IoStatus rr = event_conn.read(buf, sizeof(buf), n);
            if (rr != plat::kIoOk || n == 0) break;
            Bytes plain;
            if (!event_cipher->feed(buf, n, plain)) break;
            std::vector<rtsp::Request> msgs;
            if (!plain.empty() && !event_parser.feed(plain, msgs)) break;
            for (size_t i = 0; i < msgs.size(); ++i) {
                if (!msgs[i].isResponse()) {
                    bplist::Value cmd;
                    if (bplist::decode(msgs[i].body, cmd)) {
                        event_commands.push_back(cmd);
                    }
                    rtsp::Response reply(200);
                    Bytes reply_plain;
                    rtsp::buildResponse(msgs[i], reply, reply_plain);
                    Bytes reply_ct;
                    if (event_cipher->encrypt(reply_plain, reply_ct) && !reply_ct.empty()) {
                        event_conn.send(&reply_ct[0], reply_ct.size());
                        event_conn.flush();
                    }
                }
            }
        }
    }
};

class RecordingRouteRunner : public plat::AudioRouteRunner {
public:
    RecordingRouteRunner() : refuse_(false) {}
    virtual plat::AudioRouteResult run(bool build, uint16_t route, std::string& detail) {
        detail = "recorded";
        plat::LockGuard lock(mu_);
        calls_.push_back(std::make_pair(build, route));
        return refuse_ ? plat::kAudioRouteRefused : plat::kAudioRouteGranted;
    }
    void setRefuse(bool refuse) {
        plat::LockGuard lock(mu_);
        refuse_ = refuse;
    }
    void clear() {
        plat::LockGuard lock(mu_);
        calls_.clear();
    }
    size_t count(bool build, uint16_t route) {
        plat::LockGuard lock(mu_);
        size_t n = 0U;
        for (size_t i = 0; i < calls_.size(); ++i) {
            if (calls_[i].first == build && calls_[i].second == route) {
                ++n;
            }
        }
        return n;
    }

private:
    plat::Mutex mu_;
    bool refuse_;
    std::vector<std::pair<bool, uint16_t> > calls_;
};

#ifndef _WIN32
/// The car reports its gear; carplayd's vMOST thread reads it.
void carGear(DaemonMockHal& hal, uint16_t fkt, uint8_t value) {
    GearWire w;
    memset(&w, 0, sizeof(w));
    w.fkt = fkt;
    w.value = value;
    CHECK(write(hal.vmost_fds[1], &w, sizeof(w)) == static_cast<ssize_t>(sizeof(w)));
}

std::string vehicleCalls(DaemonMockHal& hal) {
    plat::LockGuard lock(hal.mu);
    return hal.vehicle_calls;
}

void pumpFor(plat::CarPlayDaemon& daemon, SimPhone& phone, int ms) {
    const int64_t dl = plat::monotonicMillis() + ms;
    while (plat::monotonicMillis() < dl) {
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
    }
}

/// Until the picture is there and has the input, or neither.
bool pumpUntilShown(plat::CarPlayDaemon& daemon, SimPhone& phone, bool shown) {
    const int64_t dl = plat::monotonicMillis() + 3000;
    while (plat::monotonicMillis() < dl) {
        if (daemon.isPictureShown() == shown && daemon.inputBridge()->owned() == shown &&
            daemon.isReverseGear() == !shown) {
            return true;
        }
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
    }
    return false;
}
#endif

void doubleMedia(plat::CarPlayDaemon& daemon) {
    for (int i = 0; i < 2; ++i) {
        daemon.inputBridge()->handleHardKey(plat::kCcsKeyMedia, true, "MEDIA");
        daemon.inputBridge()->handleHardKey(plat::kCcsKeyMedia, false, "MEDIA");
    }
}

TEST_CASE(testCarPlayDaemonEndToEndIntegration) {
#ifdef _WIN32
    return;
#else
    const std::string dir = makeTempDir("cp_daemon_e2e");
    const std::string data_dir = dir + "/data";
    const std::string state_file = dir + "/state";
    const std::string appkey_file = dir + "/appkey";
    const std::string daynight_file = dir + "/daynight";
    const std::string recall_file = dir + "/recall";
    const std::string stop_file = dir + "/STOP";
    const std::string ilm_script = dir + "/mock_ilm.sh";
    const std::string ilm_order_file = dir + "/ilm_order";
    const std::string comp_conf = dir + "/compositor.conf";

    // Write a mock LayerManagerControl script that reports a 1280x480 screen and tracks layer render order
    {
        FILE* f = fopen(ilm_order_file.c_str(), "w");
        REQUIRE(f != NULL);
        fprintf(f, "0(0x0),");
        fclose(f);
    }
    {
        FILE* f = fopen(ilm_script.c_str(), "w");
        REQUIRE(f != NULL);
        fprintf(f,
                "#!/bin/sh\n"
                "ORDER_FILE=\"%s\"\n"
                "case \"$*\" in\n"
                "  *\"get screen\"*)\n"
                "    echo \"screen 0 (0x0)\"\n"
                "    echo \"- resolution: x=1280, y=480\"\n"
                "    echo \"- layer render order: 2147483648(0x80000000),\"\n"
                "    ;;\n"
                "  *\"get layer\"*)\n"
                "    ORDER=$(cat \"$ORDER_FILE\" 2>/dev/null || echo \"0(0x0),\")\n"
                "    echo \"layer 2147483648 (0x80000000)\"\n"
                "    echo \"- visibility: 1\"\n"
                "    echo \"- opacity: 1\"\n"
                "    echo \"- orientation: 0 (up is top)\"\n"
                "    echo \"- source region: x=0, y=0, w=1280, h=480\"\n"
                "    echo \"- destination region: x=0, y=0, w=1280, h=480\"\n"
                "    echo \"- surface render order: $ORDER\"\n"
                "    echo \"- on screen: 0(0x0)\"\n"
                "    ;;\n"
                "  *\"get surfaces\"*)\n"
                "    echo \"1 Surface(s):\"\n"
                "    echo \"- Surface 0 (0x0)\"\n"
                "    ;;\n"
                "  *\"set layer\"*\"render order\"*)\n"
                "    printf \"%%s\" \"$6\" > \"$ORDER_FILE\"\n"
                "    ;;\n"
                "esac\n"
                "exit 0\n",
                ilm_order_file.c_str());
        fclose(f);
        chmod(ilm_script.c_str(), 0755);
    }
    {
        FILE* f = fopen(comp_conf.c_str(), "w");
        REQUIRE(f != NULL);
        fprintf(f, "genivi-flip-renderorder = 1\n");
        fclose(f);
    }

    // Write initial daynight file (1 = day)
    CHECK(plat::writeDayNightFile(daynight_file.c_str(), 1));

    DaemonMockHal hal;
    REQUIRE(hal.initVmostPipe());
    g_hal = &hal;

    char ctrl_name[64];
    snprintf(ctrl_name, sizeof(ctrl_name), "cp-daemon-e2e-%d-%u",
             static_cast<int>(getpid()),
             static_cast<unsigned>(plat::monotonicMillis() & 0xFFFFU));

    plat::CarPlayDaemonConfig cfg;
    cfg.control_port = 0U;
    cfg.bind_loopback_only = true;
    cfg.data_dir = data_dir;
    cfg.control_name = ctrl_name;
    cfg.state_file = state_file;
    cfg.app_key_file = appkey_file;
    cfg.day_night_file = daynight_file;
    cfg.media_recall_file = recall_file;
    cfg.stop_file = stop_file;
    cfg.enable_video = true;
    cfg.enable_audio = true;
    cfg.enable_input = true;
    cfg.enable_control = true;
    cfg.query_display_from_ilm = true;
    cfg.fallback_width = 800U;
    cfg.fallback_height = 480U;
    cfg.touch_enabled = true;
    cfg.menu_exits_to_idrive = true;
    cfg.use_test_touch_udp = true;
    cfg.test_touch_udp_port = 0U;
    cfg.tick_interval_ms = 50;
    cfg.server_config.ntp_request_interval_ms = 0;
    cfg.camera_hold_ms = 400;

    cfg.video_config.ilm_ctl_path = ilm_script;
    cfg.video_config.compositor_conf_path = comp_conf;

    // #110: an iptables that keeps a file while iDrive's touch packets would be dropped.
    const std::string touch_blocked = dir + "/touch_blocked";
    const std::string fake_iptables = dir + "/iptables.sh";
    {
        const std::string script = "#!/bin/sh\ncase \"$1 $2\" in\n"
            "'-I INPUT') : > '" + touch_blocked + "' ;;\n"
            "'-D INPUT') rm '" + touch_blocked + "' 2>/dev/null || exit 1 ;;\nesac\nexit 0\n";
        REQUIRE(plat::writeFileAtomic(fake_iptables, reinterpret_cast<const uint8_t*>(script.data()),
                                      script.size()));
        chmod(fake_iptables.c_str(), 0755);
    }
    cfg.touch_firewall_config = plat::makeTouchFirewallConfig(plat::kTouchPort);
    cfg.touch_firewall_config.iptables_path = fake_iptables;

    cfg.knob_config.mode = plat::kInputForward;
    cfg.knob_config.query_older_immediately = true;
    cfg.knob_config.use_api_override = true;
    cfg.knob_config.api_override.connect = &mockVmostConnect;
    cfg.knob_config.api_override.shadowRegister = &mockVmostReg;
    cfg.knob_config.api_override.shadowDeregister = &mockVmostDereg;
    cfg.knob_config.api_override.fileDescriptorGet = &mockVmostFd;
    cfg.knob_config.api_override.processMessages = &mockVmostProc;
    cfg.knob_config.api_override.disconnect = &mockVmostDisc;
    cfg.knob_config.api_override.send = &mockVmostSend;

    cfg.own_audio_source = true;
    cfg.settings_restart_file = dir + "/settings-restart";
    const std::string speakers_flag = cfg.data_dir + "/car_speakers";
    plat::CarPlayDaemon daemon(cfg);

    // Inject mock video & audio APIs before start()
    plat::XsvApi xsv_api;
    xsv_api.xsv_open = &mockXsvOpen;
    xsv_api.xsv_close = &mockXsvClose;
    xsv_api.xsv_configure_stream = &mockXsvConfigureStream;
    xsv_api.xsv_set_output_dimension = &mockXsvSetOutputDimension;
    xsv_api.xsv_set_input_viewport = &mockXsvSetInputViewport;
    xsv_api.xsv_decode_video_frame = &mockXsvDecodeVideoFrame;
    xsv_api.xsv_start = &mockXsvStart;
    xsv_api.xsv_stop = &mockXsvStop;
    xsv_api.xsv_pause = &mockXsvPause;
    xsv_api.xsv_update = &mockXsvUpdate;
    xsv_api.xsv_enable_frame_events = &mockXsvEnableFrameEvents;
    xsv_api.xsv_disable_frame_events = &mockXsvDisableFrameEvents;
    xsv_api.xsv_receive_event = &mockXsvReceiveEvent;
    xsv_api.xsv_get_event_queue_fd = &mockXsvGetEventQueueFd;
    daemon.video().setXsvApiForTest(xsv_api);

    plat::DrmOmapApi drm_api;
    drm_api.drmOpen = &mockDrmOpen;
    drm_api.drmClose = &mockDrmClose;
    drm_api.omap_device_new = &mockOmapDevNew;
    drm_api.omap_device_del = &mockOmapDevDel;
    drm_api.omap_bo_new = &mockOmapBoNew;
    drm_api.omap_bo_del = &mockOmapBoDel;
    drm_api.omap_bo_dmabuf = &mockOmapBoDmabuf;
    drm_api.omap_bo_map = &mockOmapBoMap;
    daemon.video().setDrmOmapApiForTest(drm_api);

    plat::AlsaApi alsa_api;
    alsa_api.snd_pcm_open = &mockAlsaOpen;
    alsa_api.snd_pcm_set_params = &mockAlsaSetParams;
    alsa_api.snd_pcm_writei = &mockAlsaWritei;
    alsa_api.snd_pcm_readi = &mockAlsaReadi;
    alsa_api.snd_pcm_recover = &mockAlsaRecover;
    alsa_api.snd_pcm_prepare = &mockAlsaPrepare;
    alsa_api.snd_pcm_drop = &mockAlsaDrop;
    alsa_api.snd_pcm_drain = &mockAlsaDrain;
    alsa_api.snd_pcm_close = &mockAlsaClose;
    alsa_api.snd_strerror = &mockAlsaStrerror;
    daemon.audioSink().setAlsaApi(alsa_api);
    daemon.mic().setAlsaApi(alsa_api);
    // alpha.9: vMOST route requests go to a recorder instead of the `--audio-route` helper.
    RecordingRouteRunner route_runner;
    daemon.setAudioRouteRunnerForTest(&route_runner);

    REQUIRE(daemon.start());
    CHECK(daemon.isStarted());
    REQUIRE(daemon.audioRoutes() != NULL);
    // Verified dynamic display resolution from LayerManagerControl!
    CHECK_EQ(1280U, daemon.displayWidth());
    CHECK_EQ(480U, daemon.displayHeight());
    CHECK_EQ(1280, daemon.airplayConfig().main.width_pixels);
    CHECK_EQ(480, daemon.airplayConfig().main.height_pixels);
    REQUIRE(daemon.controlPort() > 0U);
    CHECK(plat::controlAnswers(ctrl_name, 200));

    // Initial state file is "connecting <pid> 0"
    plat::ServiceState st0 = plat::readServiceStateFile(state_file.c_str(), ctrl_name);
    CHECK(st0.is("connecting"));
    CHECK_EQ(0, st0.overlay);

    // "Car speakers" refused by the car: the setting goes off and iDrive is asked for a restart.
    REQUIRE(plat::writeFileAtomic(speakers_flag, NULL, 0U));
    route_runner.setRefuse(true);
    daemon.audioRoutes()->acquire(plat::kAudioRouteMedia);
    const int64_t refuse_dl = plat::monotonicMillis() + 3000;
    while (plat::monotonicMillis() < refuse_dl && !plat::pathExists(cfg.settings_restart_file)) {
        daemon.reactor().runOnce(10);
    }
    CHECK(plat::pathExists(cfg.settings_restart_file));
    CHECK(!plat::pathExists(speakers_flag));
    daemon.audioRoutes()->release(plat::kAudioRouteMedia);
    REQUIRE(daemon.audioRoutes()->waitIdle(2000U));
    route_runner.setRefuse(false);
    route_runner.clear();

    // Pre-register simulated iPhone pairing in daemon's FilePairingStore
    SimPhone phone(daemon.reactor(), "AA11BB22-CC33-44DD-88EE-FF0011223344");
    phone.acc_id = daemon.accessoryIdentity().pairing_id;
    phone.acc_ltpk.assign(daemon.accessoryIdentity().keys.public_key,
                          daemon.accessoryIdentity().keys.public_key + 32);
    REQUIRE(daemon.pairingStore() != NULL);
    REQUIRE(daemon.pairingStore()->save(phone.id, phone.ltsk.public_key));

    // Connect control TCP & pair-verify
    REQUIRE(phone.connectTcp(phone.control_conn, plat::Address::ipv4Loopback(daemon.controlPort())));
    REQUIRE(phone.pairVerify());

    // Fetch encrypted GET /info and verify 1280x480 display config
    int status = 0;
    rtsp::Request info_resp;
    REQUIRE(phone.request("GET", "/info", "", Bytes(), status, info_resp));
    CHECK_EQ(200, status);
    bplist::Value info_plist;
    REQUIRE(bplist::decode(info_resp.body, info_plist));
    const bplist::Value* displays = info_plist.find("displays");
    REQUIRE(displays != NULL && displays->isArray() && displays->asArray().size() == 1U);
    int64_t info_w = 0;
    int64_t info_h = 0;
    CHECK(displays->asArray()[0].getInt("widthPixels", info_w));
    CHECK(displays->asArray()[0].getInt("heightPixels", info_h));
    CHECK_EQ(static_cast<int64_t>(1280), info_w);
    CHECK_EQ(static_cast<int64_t>(480), info_h);

    // Session SETUP -> opens timing + event channel
    REQUIRE(phone.timing_sock.open(plat::Address::ipv4Loopback(0)));
    bplist::Value setup_sess = bplist::Value::makeDict();
    setup_sess.set("deviceID", bplist::Value::makeString("AA:BB:CC:DD:EE:FF"));
    setup_sess.set("name", bplist::Value::makeString("Test iPhone"));
    setup_sess.set("model", bplist::Value::makeString("iPhone15,2"));
    setup_sess.set("timingPort", bplist::Value::makeInt(phone.timing_sock.port()));
    rtsp::Request setup_resp;
    REQUIRE(phone.request("SETUP", "rtsp://127.0.0.1/session", rtsp::kContentTypeBinaryPlist,
                          encodeBplist(setup_sess), status, setup_resp));
    CHECK_EQ(200, status);
    bplist::Value setup_reply;
    REQUIRE(bplist::decode(setup_resp.body, setup_reply));
    int64_t ev_port = 0;
    REQUIRE(setup_reply.getInt("eventPort", ev_port) && ev_port > 0);
    REQUIRE(phone.connectTcp(phone.event_conn,
                             plat::Address::ipv4Loopback(static_cast<uint16_t>(ev_port))));

    // Pump reactor so EventChannel accepts and flushes initial night mode
    for (int i = 0; i < 20; ++i) {
        daemon.reactor().runOnce(5);
        phone.pumpEventChannel();
    }
    CHECK(daemon.hasActiveSession());
    CHECK(daemon.isPictureShown());
    plat::ServiceState st_conn = plat::readServiceStateFile(state_file.c_str(), ctrl_name);
    CHECK(st_conn.is("connected"));
    CHECK_EQ(1, st_conn.overlay);

    // SETUP screen stream (110) and main audio stream (100, 44.1kHz stereo LPCM = 0x4000)
    const uint64_t screen_conn_id = 0x1122334455667788ULL;
    const uint64_t audio_conn_id = 0x19AABBCCDDEEFF01ULL;
    bplist::Value s110 = bplist::Value::makeDict();
    s110.set("type", bplist::Value::makeInt(110));
    s110.set("streamConnectionID", bplist::Value::makeUInt(screen_conn_id));

    bplist::Value s100 = bplist::Value::makeDict();
    s100.set("type", bplist::Value::makeInt(100));
    s100.set("audioType", bplist::Value::makeString("media"));
    s100.set("audioFormat", bplist::Value::makeInt(0x4000));
    s100.set("streamConnectionID", bplist::Value::makeUInt(audio_conn_id));

    bplist::Value::Array streams_vec;
    streams_vec.push_back(s110);
    streams_vec.push_back(s100);
    bplist::Value setup_streams = bplist::Value::makeDict();
    setup_streams.set("streams", bplist::Value::makeArray(streams_vec));

    rtsp::Request st_resp;
    REQUIRE(phone.request("SETUP", "rtsp://127.0.0.1/streams", rtsp::kContentTypeBinaryPlist,
                          encodeBplist(setup_streams), status, st_resp));
    CHECK_EQ(200, status);
    bplist::Value st_reply;
    REQUIRE(bplist::decode(st_resp.body, st_reply));
    const bplist::Value* rstreams = st_reply.find("streams");
    REQUIRE(rstreams != NULL && rstreams->isArray() && rstreams->asArray().size() == 2U);
    int64_t screen_port = 0;
    int64_t audio_port = 0;
    REQUIRE(rstreams->asArray()[0].getInt("dataPort", screen_port) && screen_port > 0);
    REQUIRE(rstreams->asArray()[1].getInt("dataPort", audio_port) && audio_port > 0);

    // Connect screen TCP and send avcC config + encrypted IDR video frame
    REQUIRE(phone.connectTcp(phone.screen_conn,
                             plat::Address::ipv4Loopback(static_cast<uint16_t>(screen_port))));

    const uint8_t avcc_raw[] = {
        0x01U, 0x64U, 0x00U, 0x1FU, 0xFFU, 0xE1U, 0x00U, 0x04U,
        0x67U, 0x64U, 0x00U, 0x1FU, 0x01U, 0x00U, 0x04U, 0x68U,
        0xEBU, 0xECU, 0xB2U
    };
    Bytes cfg_pkt(128, 0);
    const uint32_t cfg_len = static_cast<uint32_t>(sizeof(avcc_raw));
    cfg_pkt[0] = static_cast<uint8_t>(cfg_len & 0xFFU);
    cfg_pkt[1] = static_cast<uint8_t>((cfg_len >> 8) & 0xFFU);
    cfg_pkt[2] = static_cast<uint8_t>((cfg_len >> 16) & 0xFFU);
    cfg_pkt[3] = static_cast<uint8_t>((cfg_len >> 24) & 0xFFU);
    cfg_pkt[4] = 1U;  // kOpVideoConfig = 1 (LE16)
    cfg_pkt[5] = 0U;
    const float cfg_w = 1280.0f;
    const float cfg_h = 480.0f;
    memcpy(&cfg_pkt[16], &cfg_w, 4);
    memcpy(&cfg_pkt[20], &cfg_h, 4);
    cfg_pkt.insert(cfg_pkt.end(), avcc_raw, avcc_raw + sizeof(avcc_raw));

    // Build one encrypted H.264 IDR NALU frame (type 5: 0x65), counter=0, AAD = 128-byte header
    const uint8_t idr_nalu[] = {0x00U, 0x00U, 0x00U, 0x04U, 0x65U, 0x88U, 0x84U, 0x21U};
    const Bytes screen_key = phone.streamOutputKey(screen_conn_id);
    Bytes frm_pkt(128, 0);
    const uint32_t frm_len = static_cast<uint32_t>(sizeof(idr_nalu) + 16U);
    frm_pkt[0] = static_cast<uint8_t>(frm_len & 0xFFU);
    frm_pkt[1] = static_cast<uint8_t>((frm_len >> 8) & 0xFFU);
    frm_pkt[2] = static_cast<uint8_t>((frm_len >> 16) & 0xFFU);
    frm_pkt[3] = static_cast<uint8_t>((frm_len >> 24) & 0xFFU);
    frm_pkt[4] = 0U;  // kOpVideoFrame = 0
    frm_pkt[5] = 0U;
    uint8_t frame_nonce[12];
    crypto::makeCounterNonce(0ULL, frame_nonce);
    Bytes sealed_idr;
    crypto::chacha20Poly1305Seal(&screen_key[0], frame_nonce, &frm_pkt[0], frm_pkt.size(),
                                 idr_nalu, sizeof(idr_nalu), sealed_idr);
    frm_pkt.insert(frm_pkt.end(), sealed_idr.begin(), sealed_idr.end());

    REQUIRE(phone.sendRaw(phone.screen_conn, cfg_pkt));
    REQUIRE(phone.sendRaw(phone.screen_conn, frm_pkt));

    // Send one encrypted RTP audio packet to audio_port
    REQUIRE(phone.audio_sock.open(plat::Address::ipv4Loopback(0)));
    const Bytes audio_out_key = phone.streamOutputKey(audio_conn_id);
    uint8_t rtp_hdr[audio::kRtpHeaderBytes];
    audio::buildRtpHeader(96U, true, 1U, 0U, 0x12345678U, rtp_hdr);
    const uint8_t pcm_be[16] = {0, 100, 0, 100, 0, 200, 0, 200, 0, 50, 0, 50, 0, 25, 0, 25};
    Bytes rtp_pkt;
    REQUIRE(audio::sealPacket(&audio_out_key[0], rtp_hdr, pcm_be, sizeof(pcm_be), 1ULL, rtp_pkt));
    CHECK_EQ(static_cast<int>(plat::kIoOk),
             static_cast<int>(phone.audio_sock.sendTo(
                 &rtp_pkt[0], rtp_pkt.size(),
                 plat::Address::ipv4Loopback(static_cast<uint16_t>(audio_port)))));

    // Pump reactor until frame is decoded, picture is ready, and input bridge owns the screen
    const int64_t frame_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < frame_dl) {
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
        if (daemon.video().firstFrameSeen() &&
            daemon.inputBridge() != NULL &&
            daemon.inputBridge()->owned()) {
            break;
        }
    }
    CHECK(daemon.video().firstFrameSeen());
    REQUIRE(daemon.inputBridge() != NULL);
    CHECK(daemon.inputBridge()->owned());
    pumpFor(daemon, phone, 800);
    CHECK(plat::pathExists(touch_blocked));  // on screen: iDrive gets no touches

    // Wait for ALSA worker thread to write the audio frames
    const int64_t audio_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < audio_dl) {
        {
            plat::LockGuard lock(hal.mu);
            if (hal.alsa_frames_written > 0ULL) break;
        }
        sleepMs(5);
    }
    {
        plat::LockGuard lock(hal.mu);
        CHECK(hal.alsa_frames_written > 0ULL);
    }
    // The main stream asked for OEM route 0x315 (entertainment) before its PCM opened.
    CHECK(daemon.audioRoutes()->waitIdle(2000U));
    CHECK_EQ(1U, static_cast<unsigned>(route_runner.count(true, plat::kAudioRouteMedia)));
    CHECK_EQ(0U, static_cast<unsigned>(route_runner.count(false, plat::kAudioRouteMedia)));

    // Send a touch UDP frame to daemon.touch().boundUdpPort() -> phone receives hidSendReport!
    const size_t cmds_before_touch = phone.event_commands.size();
    plat::UdpSocket touch_sender;
    REQUIRE(touch_sender.open(plat::Address::ipv4Loopback(0)));
    uint8_t touch_frame[plat::touchpdu::kFrameBytes];
    plat::RawTouchContact tc;
    tc.id = 0;
    tc.state = 1;
    tc.x = 640;
    tc.y = 240;
    plat::buildTouchFrame(touch_frame, &tc, 1, 1U, 0x10U);
    CHECK_EQ(static_cast<int>(plat::kIoOk),
             static_cast<int>(touch_sender.sendTo(
                 touch_frame, sizeof(touch_frame),
                 plat::Address::ipv4Loopback(daemon.touch().boundUdpPort()))));

    const int64_t touch_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < touch_dl) {
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
        if (phone.event_commands.size() > cmds_before_touch) {
            break;
        }
    }
    CHECK(phone.event_commands.size() > cmds_before_touch);
    CHECK(daemon.inputBridge()->touchReportsSent() >= 1ULL);

    // A dongle or iOS closes and reopens the screen stream shortly after connecting: the decoder
    // and the last picture stay, CarPlay does not leave the screen.
    {
        unsigned opens_before = 0U;
        {
            plat::LockGuard lock(hal.mu);
            opens_before = hal.xsv_opens;
        }
        bplist::Value gone = bplist::Value::makeDict();
        gone.set("type", bplist::Value::makeInt(110));
        bplist::Value::Array gone_vec(1U, gone);
        bplist::Value teardown = bplist::Value::makeDict();
        teardown.set("streams", bplist::Value::makeArray(gone_vec));
        rtsp::Request td_resp;
        REQUIRE(phone.request("TEARDOWN", "rtsp://127.0.0.1/streams", rtsp::kContentTypeBinaryPlist,
                              encodeBplist(teardown), status, td_resp));
        CHECK_EQ(200, status);
        CHECK(daemon.video().isStarted());
        CHECK(daemon.video().isVisible());
        CHECK(daemon.video().hasPicture());
        CHECK(daemon.isPictureShown());
        CHECK_EQ(1, plat::readServiceStateFile(state_file.c_str(), ctrl_name).overlay);

        bplist::Value again = bplist::Value::makeDict();
        bplist::Value::Array again_vec(1U, s110);
        again.set("streams", bplist::Value::makeArray(again_vec));
        rtsp::Request again_resp;
        REQUIRE(phone.request("SETUP", "rtsp://127.0.0.1/streams", rtsp::kContentTypeBinaryPlist,
                              encodeBplist(again), status, again_resp));
        CHECK_EQ(200, status);
        CHECK(daemon.video().isVisible());
        plat::LockGuard lock(hal.mu);
        CHECK_EQ(opens_before, hal.xsv_opens);
    }

    // Issue #58: no plugin has spoken yet, so nobody takes the request of a double MEDIA press.
    // carplayd brings CarPlay back itself, but only once the plugin would no longer have taken it.
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMenu, true, "MENU");
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMenu, false, "MENU");
    CHECK(!daemon.isPictureShown());
    doubleMedia(daemon);
    pumpFor(daemon, phone, 1500);
    CHECK(!daemon.isPictureShown());
    CHECK(plat::pathExists(recall_file));
    pumpFor(daemon, phone, 1500);
    CHECK(daemon.isPictureShown());
    CHECK(daemon.isFocusOwned());
    CHECK(daemon.inputBridge()->owned());
    CHECK(!plat::pathExists(recall_file));

    // A request somebody else took (the tester's own script) is not acted on a second time.
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMenu, true, "MENU");
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMenu, false, "MENU");
    CHECK(!daemon.isPictureShown());
    doubleMedia(daemon);
    CHECK(plat::removeFile(recall_file));
    pumpFor(daemon, phone, 2600);
    CHECK(!daemon.isPictureShown());
    CHECK(plat::sendControl(ctrl_name, "show"));
    CHECK(pumpUntilShown(daemon, phone, true));

    // Send "daynight 2" over EvoControl -> phone receives setNightMode(true)
    const size_t cmds_before_dn = phone.event_commands.size();
    CHECK(plat::sendControl(ctrl_name, "daynight 2"));
    const int64_t dn_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < dn_dl) {
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
        if (phone.event_commands.size() > cmds_before_dn) {
            break;
        }
    }
    CHECK(daemon.isNightMode());
    CHECK(phone.event_commands.size() > cmds_before_dn);

    // Issue #58: the car is asked for its gear, also while no log is kept.
    const std::string asked = "reg 228.op1 22c.op1 ";
    const int64_t ask_dl = plat::monotonicMillis() + 3000;
    while (plat::monotonicMillis() < ask_dl && vehicleCalls(hal) != asked) {
        pumpFor(daemon, phone, 20);
    }
    CHECK_EQ(asked, vehicleCalls(hal));
    // No plugin has sent a gear, the car itself reports reverse. Either function does.
    static const uint16_t kGearFkts[2] = {0x22CU, 0x228U};
    for (int i = 0; i < 2; ++i) {
        carGear(hal, kGearFkts[i], 2U);
        CHECK(pumpUntilShown(daemon, phone, false));
        CHECK_EQ(0, plat::readServiceStateFile(state_file.c_str(), ctrl_name).overlay);
        carGear(hal, kGearFkts[1 - i], 1U);  // the other one disagrees
        pumpFor(daemon, phone, 600);
        CHECK(!daemon.isPictureShown());
        // Reverse is left: BMW still shows the camera for a moment.
        const int64_t left_ms = plat::monotonicMillis();
        carGear(hal, kGearFkts[i], 1U);
        CHECK(pumpUntilShown(daemon, phone, true));
        CHECK(plat::monotonicMillis() - left_ms >= 400);
        CHECK_EQ(1, plat::readServiceStateFile(state_file.c_str(), ctrl_name).overlay);
    }

    // Send "gear 2" (reverse camera) -> surface hides immediately & touch is released
    CHECK(plat::sendControl(ctrl_name, "gear 2"));
    const int64_t gear_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < gear_dl) {
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
        if (daemon.isReverseGear()) {
            break;
        }
    }
    CHECK(daemon.isReverseGear());
    CHECK(!daemon.isPictureShown());
    CHECK(!daemon.inputBridge()->owned());
    pumpFor(daemon, phone, 800);
    CHECK(!plat::pathExists(touch_blocked));  // the camera: iDrive has its touchscreen back
    plat::ServiceState st_rev = plat::readServiceStateFile(state_file.c_str(), ctrl_name);
    CHECK_EQ(0, st_rev.overlay);

    // Send "gear 0" -> surface and input ownership restored
    CHECK(plat::sendControl(ctrl_name, "gear 0"));
    const int64_t gear0_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < gear0_dl) {
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
        if (!daemon.isReverseGear()) {
            break;
        }
    }
    CHECK(!daemon.isReverseGear());
    CHECK(daemon.isPictureShown());
    CHECK(daemon.inputBridge()->owned());

    // Both sources: reverse wins, whichever says it.
    CHECK(plat::sendControl(ctrl_name, "gear 2"));
    CHECK(pumpUntilShown(daemon, phone, false));
    carGear(hal, 0x22CU, 2U);
    carGear(hal, 0x22CU, 1U);
    pumpFor(daemon, phone, 600);
    CHECK(!daemon.isPictureShown());  // the car says no, the plugin yes
    CHECK_EQ(0, plat::readServiceStateFile(state_file.c_str(), ctrl_name).overlay);
    carGear(hal, 0x22CU, 2U);
    pumpFor(daemon, phone, 100);
    CHECK(plat::sendControl(ctrl_name, "gear 0"));
    pumpFor(daemon, phone, 600);
    CHECK(!daemon.isPictureShown());  // the plugin says no, the car yes
    CHECK(!daemon.inputBridge()->owned());
    // The plugin reads there what follows from its own gear, or it would open a menu.
    CHECK_EQ(1, plat::readServiceStateFile(state_file.c_str(), ctrl_name).overlay);
    carGear(hal, 0x22CU, 1U);
    CHECK(pumpUntilShown(daemon, phone, true));

    // Press BACK key -> writes appkey file while staying on screen
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyBack, true, "BACK");
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyBack, false, "BACK");
    CHECK(plat::pathExists(appkey_file));
    CHECK(daemon.isPictureShown());

    // Press MENU key -> steps CarPlay aside and removes appkey file
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMenu, true, "MENU");
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMenu, false, "MENU");
    CHECK(!daemon.isFocusOwned());
    CHECK(!daemon.isPictureShown());
    CHECK(!plat::pathExists(appkey_file));

    // Double-press MEDIA while CarPlay is hidden -> writes media recall file!
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMedia, true, "MEDIA");
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMedia, false, "MEDIA");
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMedia, true, "MEDIA");
    daemon.inputBridge()->handleHardKey(plat::kCcsKeyMedia, false, "MEDIA");
    CHECK(plat::takeMediaRecall(
        recall_file.c_str(),
        static_cast<int>(getpid()),
        static_cast<uint32_t>(plat::monotonicMillis())));

    // The plugin has spoken in this run: a request it leaves is its own business.
    doubleMedia(daemon);
    CHECK(plat::pathExists(recall_file));
    pumpFor(daemon, phone, 2600);
    CHECK(!daemon.isPictureShown());

    // Send "show" over EvoControl -> brings CarPlay back on screen and requests keyframe
    CHECK(plat::sendControl(ctrl_name, "show"));
    const int64_t show_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < show_dl) {
        daemon.reactor().runOnce(10);
        phone.pumpEventChannel();
        if (daemon.isFocusOwned() && daemon.isPictureShown()) {
            break;
        }
    }
    CHECK(daemon.isFocusOwned());
    CHECK(daemon.isPictureShown());

    // Clean stop gives 0x315 back (BMW radio/BT audio returns without a reboot).
    pumpFor(daemon, phone, 800);
    CHECK(!daemon.inputBridge()->owned() || plat::pathExists(touch_blocked));
    daemon.stop();
    CHECK(!plat::pathExists(touch_blocked));
    CHECK(!daemon.isStarted());
    CHECK(!plat::pathExists(state_file));
    CHECK(daemon.audioRoutes() == NULL);
    CHECK_EQ(1U, static_cast<unsigned>(route_runner.count(false, plat::kAudioRouteMedia)));

    hal.closeVmostPipe();
    g_hal = NULL;
    removeTempDir(dir);
#endif
}

TEST_CASE(testCarPlayDaemonCliBinary) {
#ifdef _WIN32
    return;
#else
    const std::string daemon_bin = siblingBinaryPath("carplayd");

    std::vector<std::string> help_args;
    help_args.push_back("--help");
    std::string out;
    CHECK(plat::runCommand(daemon_bin.c_str(), help_args, out));
    CHECK(out.find("Usage:") != std::string::npos);
    CHECK(out.find("--data-dir") != std::string::npos);

    std::vector<std::string> ver_args;
    ver_args.push_back("--version");
    out.clear();
    CHECK(plat::runCommand(daemon_bin.c_str(), ver_args, out));
    CHECK(out.find("carplayd") != std::string::npos);

    std::vector<std::string> bad_args;
    bad_args.push_back("--unknown-flag");
    out.clear();
    CHECK(!plat::runCommand(daemon_bin.c_str(), bad_args, out));
#endif
}

TEST_CASE(pluginShowsDdpRebootPromptWhenMarkerPresent) {
#if !defined(_WIN32) && defined(__linux__)
    const std::string dir = makeTempDir("carplay-ddp-hmi");
    const std::string state_file = dir + "/state";
    const std::string stop_file = dir + "/STOP";
    const std::string service_log = dir + "/service.log";
    const std::string reboot_marker = dir + "/ddp-needs-reboot";

    const size_t slash = g_argv0_exe.rfind('/');
    const std::string bin_dir = (slash == std::string::npos) ? std::string(".") : g_argv0_exe.substr(0, slash);
    const std::string so_path = bin_dir + "/libEntryCarPlay.so";
    char ctrl_name[64];
    snprintf(ctrl_name, sizeof(ctrl_name), "cp-test-ddp-%d", static_cast<int>(getpid()));

    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);
    SetApiFn set_api = NULL;
    void* set_api_sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(set_api_sym != NULL);
    memcpy(&set_api, &set_api_sym, sizeof(set_api));

    REQUIRE(plat::writeDdpNeedsRebootFile(reboot_marker, "test_handoff"));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);

    plat::EntryCarPlayTestOptions opts;
    opts.stop_file = stop_file.c_str();
    opts.service_bin = g_argv0_exe.c_str();
    opts.service_log = service_log.c_str();
    opts.ddp_needs_reboot_file = reboot_marker.c_str();
    opts.launch_debounce_ms = 0L;

    set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &opts);
    int dummy = 0;
    void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
    REQUIRE(app != NULL);
    void** vtbl = *reinterpret_cast<void***>(app);
    bool (*on_init_hook)(void*) = NULL;
    memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
    REQUIRE(on_init_hook(app));

    // Invoke posted statusRun runnable (posted_runnables[1])
    REQUIRE(mock_env.posted_runnables.size() == 2U);
    invokeRunnableObj(mock_env.posted_runnables[1]);
    bool saw_entry_reboot = false;
    bool saw_row_reboot = false;
    for (size_t i = 0U; i < mock_env.updated_text_models.size(); ++i) {
        if (mock_env.updated_text_models[i] == plat::rhmi::kTextRebootForBt) {
            saw_entry_reboot = true;
        }
        if (mock_env.updated_text_models[i] == plat::rhmi::kTextRowRebootForBt) {
            saw_row_reboot = true;
        }
    }
    CHECK(saw_entry_reboot);
    CHECK(saw_row_reboot);

    // Verify "usb_error" state updates entry text and start row to clear USB error status.
    char usb_err_state[64];
    snprintf(usb_err_state, sizeof(usb_err_state), "usb_error %d 0\n",
             static_cast<int>(getpid()));
    REQUIRE(plat::writeFileAtomic(
        state_file, reinterpret_cast<const uint8_t*>(usb_err_state), strlen(usb_err_state)));
    mock_env.updated_text_models.clear();
    invokeRunnableObj(mock_env.posted_runnables[1]);
    bool saw_entry_usb_err = false;
    bool saw_row_usb_err = false;
    for (size_t i = 0U; i < mock_env.updated_text_models.size(); ++i) {
        if (mock_env.updated_text_models[i] == plat::rhmi::kTextUsbError) {
            saw_entry_usb_err = true;
        }
        if (mock_env.updated_text_models[i] == plat::rhmi::kTextRowUsbError) {
            saw_row_usb_err = true;
        }
    }
    CHECK(saw_entry_usb_err);
    CHECK(saw_row_usb_err);

    // Verify "trust_iphone" state updates entry text and start row to iPhone Trust prompt.
    char trust_state[64];
    snprintf(trust_state, sizeof(trust_state), "trust_iphone %d 0\n",
             static_cast<int>(getpid()));
    REQUIRE(plat::writeFileAtomic(
        state_file, reinterpret_cast<const uint8_t*>(trust_state), strlen(trust_state)));
    mock_env.updated_text_models.clear();
    invokeRunnableObj(mock_env.posted_runnables[1]);
    bool saw_entry_trust = false;
    bool saw_row_trust = false;
    for (size_t i = 0U; i < mock_env.updated_text_models.size(); ++i) {
        if (mock_env.updated_text_models[i] == plat::rhmi::kTextTrustPrompt) {
            saw_entry_trust = true;
        }
        if (mock_env.updated_text_models[i] == plat::rhmi::kTextRowTrustPrompt) {
            saw_row_trust = true;
        }
    }
    CHECK(saw_entry_trust);
    CHECK(saw_row_trust);

    // "wifi_error": the menu says that the connection failed and names the cable.
    char wifi_state[64];
    snprintf(wifi_state, sizeof(wifi_state), "wifi_error %d 0\n", static_cast<int>(getpid()));
    REQUIRE(plat::writeFileAtomic(
        state_file, reinterpret_cast<const uint8_t*>(wifi_state), strlen(wifi_state)));
    mock_env.updated_text_models.clear();
    invokeRunnableObj(mock_env.posted_runnables[1]);
    bool saw_entry_wifi = false;
    bool saw_row_wifi = false;
    for (size_t i = 0U; i < mock_env.updated_text_models.size(); ++i) {
        saw_entry_wifi = saw_entry_wifi ||
                         mock_env.updated_text_models[i] == plat::rhmi::kTextWifiError;
        saw_row_wifi = saw_row_wifi ||
                       mock_env.updated_text_models[i] == plat::rhmi::kTextRowWifiError;
    }
    CHECK(saw_entry_wifi);
    CHECK(saw_row_wifi);

    // Pressing the Start/Error row while in "usb_error" or "wifi_error" must stop and relaunch CarPlay.
    static const char* const kRestartStates[] = {"usb_error", "wifi_error"};
    for (size_t n = 0U; n < 2U; ++n) {
        const std::string self_exe = g_argv0_exe;
        plat::EntryCarPlayTestOptions restart_opts = opts;
        restart_opts.service_bin = self_exe.c_str();
        restart_opts.stop_term_ms = 40L;
        restart_opts.stop_kill_ms = 120L;
        restart_opts.stop_giveup_ms = 500L;
        restart_opts.launch_debounce_ms = 0L;

        // Cleanly tear down previous app before re-configuring with mock service_bin
        void (*on_fin_prev)(void*) = NULL;
        memcpy(&on_fin_prev, &vtbl[23], sizeof(on_fin_prev));
        if (on_fin_prev != NULL) {
            on_fin_prev(app);
        }
        info->destroy(app);

        mock_env = MockBmwEnv();
        plat::removeFile(state_file);
        plat::removeFile(stop_file);
        plat::removeFile(service_log);
        set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &restart_opts);

        app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        vtbl = *reinterpret_cast<void***>(app);
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        REQUIRE(on_init_hook(app));
        REQUIRE(mock_env.posted_runnables.size() == 2U);
        void* status_run = mock_env.posted_runnables[1];

        // 1. Start mock daemon (--service), then write "<error> <pid> 0"
        CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
        const pid_t pid1 = waitForMockPidInLog(service_log, 0, 2000);
        REQUIRE(pid1 > 1);
        snprintf(usb_err_state, sizeof(usb_err_state), "%s %d 0\n", kRestartStates[n],
                 static_cast<int>(pid1));
        REQUIRE(plat::writeFileAtomic(
            state_file, reinterpret_cast<const uint8_t*>(usb_err_state), strlen(usb_err_state)));

        // 2. Click Start row in that state -> initiates stop, then relaunches once stopped.
        CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
        CHECK(plat::pathExists(stop_file));
        sleepMs(55);
        invokeRunnableObj(status_run);
        sleepMs(85);
        invokeRunnableObj(status_run);
        CHECK(waitForPidReaped(pid1, dir + "/app.log", 2000));
        plat::removeFile(state_file);
        invokeRunnableObj(status_run);
        const pid_t pid2 = waitForMockPidInLog(service_log, pid1, 2000);
        CHECK(pid2 > 1);
        CHECK(pid2 != pid1);
        if (pid2 > 1) {
            kill(pid2, SIGKILL);
            CHECK(waitForPidReaped(pid2, dir + "/app.log", 2000));
        }
    }

    void (*on_fin_hook)(void*) = NULL;
    memcpy(&on_fin_hook, &vtbl[23], sizeof(on_fin_hook));
    if (on_fin_hook != NULL) {
        on_fin_hook(app);
    }
    info->destroy(app);
    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

#if !defined(_WIN32) && defined(__linux__)
/// Runs the plugin's status poll until service `script` has started `runs` times.
static bool pollUntilRuns(void* status_run, const std::string& runs_file, size_t runs, int timeout_ms) {
    const int64_t dl = plat::monotonicMillis() + timeout_ms;
    while (plat::monotonicMillis() < dl) {
        invokeRunnableObj(status_run);
        if (countText(readTextFile(runs_file), "run") >= runs) {
            return true;
        }
        sleepMs(10);
    }
    return false;
}
#endif

TEST_CASE(failedAutostartIsStartedAgainTwice) {
#if !defined(_WIN32) && defined(__linux__)
    void* handle = dlopen(siblingBinaryPath("libEntryCarPlay.so").c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);
    SetApiFn set_api = NULL;
    void* set_api_sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(set_api_sym != NULL);
    memcpy(&set_api, &set_api_sym, sizeof(set_api));

    enum Scenario {
        kFailsAlways,     // started 3 times in all
        kRefuses,         // exit 78: once
        kEndsCleanly,     // exit 0: once
        kUserStop,        // Stop before the first relaunch: once
        kUserStart,       // started by hand meanwhile, which fails too: twice
        kSettingOff,      // autostart unticked meanwhile: once
        kGuardFull,       // the boot guard allows one start more: once
        kScenarios
    };
    for (int s = 0; s < kScenarios; ++s) {
        const std::string dir = makeTempDir("carplay-autostart");
        const std::string state_file = dir + "/state";
        const std::string stop_file = dir + "/STOP";
        const std::string service_log = dir + "/service.log";
        const std::string runs_file = dir + "/runs";
        const std::string script = dir + "/service.sh";
        const std::string text = "#!/bin/sh\necho run >> " + runs_file + "\nexit " +
                                 (s == kRefuses ? "78" : s == kEndsCleanly ? "0" : "1") + "\n";
        REQUIRE(plat::writeFileAtomic(script, reinterpret_cast<const uint8_t*>(text.data()),
                                      text.size()));
        REQUIRE(chmod(script.c_str(), 0755) == 0);
        REQUIRE(plat::writeFileAtomic(dir + "/autostart", NULL, 0U));
        if (s == kGuardFull) {
            CHECK(plat::bootGuardAllowsInDir(dir.c_str(), static_cast<long>(time(NULL))));
            CHECK(plat::bootGuardAllowsInDir(dir.c_str(), static_cast<long>(time(NULL))));
        }

        MockBmwEnv mock_env;
        g_mock_bmw = &mock_env;
        plat::BmwFrameworkApi api;
        initMockFrameworkApi(api, mock_env);
        plat::EntryCarPlayTestOptions opts;
        opts.stop_file = stop_file.c_str();
        opts.service_bin = script.c_str();
        opts.service_log = service_log.c_str();
        opts.launch_debounce_ms = 0L;
        opts.autostart_delay_sec = 0L;
        opts.autostart_relaunch_ms[0] = 200L;
        opts.autostart_relaunch_ms[1] = 400L;
        char ctrl_name[64];
        snprintf(ctrl_name, sizeof(ctrl_name), "cp-test-auto-%d-%d", static_cast<int>(getpid()), s);
        set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &opts);
        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        REQUIRE(on_init_hook(app));
        REQUIRE(mock_env.posted_runnables.size() == 2U);
        void* status_run = mock_env.posted_runnables[1];

        CHECK(pollUntilRuns(status_run, runs_file, 1U, 2000));
        CHECK(waitForLogSubstring(dir + "/app.log", " ended (exit ", 2000));
        const int64_t ended = plat::monotonicMillis();
        size_t want = 1U;
        if (s == kFailsAlways) {
            CHECK(pollUntilRuns(status_run, runs_file, 2U, 3000));
            CHECK(plat::monotonicMillis() - ended >= 150);
            const int64_t second = plat::monotonicMillis();
            CHECK(pollUntilRuns(status_run, runs_file, 3U, 3000));
            CHECK(plat::monotonicMillis() - second >= 350);
            want = 3U;
        } else if (s == kUserStop) {
            CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
        } else if (s == kUserStart) {
            CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
            want = 2U;
        } else if (s == kSettingOff) {
            plat::removeFile(dir + "/autostart");
        }
        CHECK(!pollUntilRuns(status_run, runs_file, want + 1U, 900));
        CHECK_EQ(want, countText(readTextFile(runs_file), "run"));

        void (*on_fin_hook)(void*) = NULL;
        memcpy(&on_fin_hook, &vtbl[23], sizeof(on_fin_hook));
        on_fin_hook(app);
        info->destroy(app);
        set_api(NULL, NULL, NULL, NULL, NULL);
        g_mock_bmw = NULL;
        sleepMs(50);
        removeTempDir(dir);
    }
    dlclose(handle);
#endif
}

TEST_CASE(experimentalSettingsRestartCarPlay) {
#if !defined(_WIN32) && defined(__linux__)
    const std::string dir = makeTempDir("carplay-settings-hmi");
    const std::string state_file = dir + "/state";
    const std::string stop_file = dir + "/STOP";
    const std::string service_log = dir + "/service.log";
    const std::string app_log = dir + "/app.log";
    const std::string dongle = dir + "/wireless_dongle";
    const std::string speakers = dir + "/car_speakers";
    char ctrl_name[64];
    snprintf(ctrl_name, sizeof(ctrl_name), "cp-test-set-%d", static_cast<int>(getpid()));

    void* handle = dlopen(siblingBinaryPath("libEntryCarPlay.so").c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);
    SetApiFn set_api = NULL;
    void* set_api_sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(set_api_sym != NULL);
    memcpy(&set_api, &set_api_sym, sizeof(set_api));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);
    plat::EntryCarPlayTestOptions opts;
    opts.stop_file = stop_file.c_str();
    opts.service_bin = g_argv0_exe.c_str();
    opts.service_log = service_log.c_str();
    opts.stop_term_ms = 40L;
    opts.stop_kill_ms = 120L;
    opts.stop_giveup_ms = 500L;
    opts.launch_debounce_ms = 0L;
    set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &opts);
    int dummy = 0;
    void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
    REQUIRE(app != NULL);
    void** vtbl = *reinterpret_cast<void***>(app);
    bool (*on_init_hook)(void*) = NULL;
    memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
    REQUIRE(on_init_hook(app));
    REQUIRE(mock_env.posted_runnables.size() == 2U);
    invokeRunnableObj(mock_env.posted_runnables[0]);
    void* status_run = mock_env.posted_runnables[1];

    // CarPlay off: only the files change. The dongle also needs the cable setting.
    REQUIRE(plat::writeFileAtomic(dir + "/role_swap.disabled", NULL, 0U));
    REQUIRE(plat::writeFileAtomic(dir + "/role_swap.reset", NULL, 0U));
    CHECK(mock_env.invokeAction(plat::rhmi::kActDongle));
    CHECK(plat::pathExists(dongle));
    CHECK(plat::pathExists(dir + "/usb"));
    CHECK(!plat::pathExists(dir + "/role_swap.disabled"));
    CHECK(!plat::pathExists(dir + "/role_swap.reset"));
    invokeRunnableObj(status_run);
    CHECK(!plat::pathExists(stop_file));
    CHECK(mock_env.invokeAction(plat::rhmi::kActDongle));
    CHECK(!plat::pathExists(dongle));
    CHECK(plat::pathExists(dir + "/usb"));
    invokeRunnableObj(status_run);

    // Cluster navigation is on without a file; the setting needs no restart.
    const std::string kombi_off = dir + "/kombi-off";
    CHECK(mock_env.invokeAction(plat::rhmi::kActKombi));
    CHECK(plat::pathExists(kombi_off));
    CHECK(mock_env.invokeAction(plat::rhmi::kActKombi));
    CHECK(!plat::pathExists(kombi_off));

    // CarPlay on, but the car is in reverse: wait, then stop and start again.
    CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
    const pid_t pid1 = waitForMockPidInLog(service_log, 0, 2000);
    REQUIRE(pid1 > 1);
    char state[64];
    snprintf(state, sizeof(state), "connected %d 0\n", static_cast<int>(pid1));
    REQUIRE(plat::writeFileAtomic(state_file, reinterpret_cast<const uint8_t*>(state), strlen(state)));
    const uint16_t reverse[] = {'{', '"', 'g', 'e', 'a', 'r', '"', ':',
                                static_cast<uint16_t>('0' + plat::kReverseGear), '}', 0U};
    const uint16_t drive[] = {'{', '"', 'g', 'e', 'a', 'r', '"', ':', '0', '}', 0U};
    plat::BmwBasicStringU16 gear;
    gear.data = reverse;
    mock_env.cds[0].stub(mock_env.cds[0].object, gear);
    CHECK(mock_env.invokeAction(plat::rhmi::kActSpeakers));
    CHECK(plat::pathExists(speakers));
    invokeRunnableObj(status_run);
    invokeRunnableObj(status_run);
    CHECK(!plat::pathExists(stop_file));
    gear.data = drive;
    mock_env.cds[0].stub(mock_env.cds[0].object, gear);
    invokeRunnableObj(status_run);
    CHECK(plat::pathExists(stop_file));
    sleepMs(55);
    invokeRunnableObj(status_run);
    sleepMs(85);
    invokeRunnableObj(status_run);
    CHECK(waitForPidReaped(pid1, app_log, 2000));
    plat::removeFile(state_file);
    invokeRunnableObj(status_run);
    const pid_t pid2 = waitForMockPidInLog(service_log, pid1, 2000);
    REQUIRE(pid2 > 1);
    CHECK(pid2 != pid1);

    // carplayd turned the speakers off itself: the same restart, once.
    snprintf(state, sizeof(state), "connected %d 0\n", static_cast<int>(pid2));
    REQUIRE(plat::writeFileAtomic(state_file, reinterpret_cast<const uint8_t*>(state), strlen(state)));
    plat::removeFile(speakers);
    invokeRunnableObj(status_run);
    CHECK(!plat::pathExists(stop_file));
    REQUIRE(plat::writeFileAtomic(dir + "/settings-restart", NULL, 0U));
    invokeRunnableObj(status_run);
    CHECK(!plat::pathExists(dir + "/settings-restart"));
    CHECK(plat::pathExists(stop_file));
    kill(pid2, SIGKILL);
    CHECK(waitForPidReaped(pid2, app_log, 2000));
    plat::removeFile(state_file);
    invokeRunnableObj(status_run);
    const pid_t pid3 = waitForMockPidInLog(service_log, pid2, 2000);
    CHECK(pid3 > 1);
    invokeRunnableObj(status_run);
    CHECK(!plat::pathExists(stop_file));
    if (pid3 > 1) {
        kill(pid3, SIGKILL);
        CHECK(waitForPidReaped(pid3, app_log, 2000));
    }

    void (*on_fin_hook)(void*) = NULL;
    memcpy(&on_fin_hook, &vtbl[23], sizeof(on_fin_hook));
    on_fin_hook(app);
    info->destroy(app);
    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

#if !defined(_WIN32) && defined(__linux__)
static void setFocus(const MockBmwEnv& env, unsigned state, bool focused) {
    const plat::BmwActionDelegate* d = env.findState(state, plat::rhmi::kHandlerFocus);
    REQUIRE(d != NULL);
    plat::BmwParcelStorage p;
    memset(&p, 0, sizeof(p));
    mockParcelCtorBool(&p, focused);
    d->stub(d->object, p);
}
#endif

TEST_CASE(startWhenOpeningMenu) {
#if !defined(_WIN32) && defined(__linux__)
    const std::string dir = makeTempDir("carplay-start-on-open");
    const std::string state_file = dir + "/state";
    const std::string stop_file = dir + "/STOP";
    const std::string service_log = dir + "/service.log";
    const std::string app_log = dir + "/app.log";
    char ctrl_name[64];
    snprintf(ctrl_name, sizeof(ctrl_name), "cp-test-open-%d", static_cast<int>(getpid()));

    void* handle = dlopen(siblingBinaryPath("libEntryCarPlay.so").c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);
    SetApiFn set_api = NULL;
    void* set_api_sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(set_api_sym != NULL);
    memcpy(&set_api, &set_api_sym, sizeof(set_api));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);
    plat::EntryCarPlayTestOptions opts;
    opts.stop_file = stop_file.c_str();
    opts.service_bin = g_argv0_exe.c_str();
    opts.service_log = service_log.c_str();
    opts.stop_term_ms = 40L;
    opts.stop_kill_ms = 120L;
    opts.stop_giveup_ms = 500L;
    opts.launch_debounce_ms = 0L;
    set_api(&api, dir.c_str(), ctrl_name, state_file.c_str(), &opts);
    int dummy = 0;
    void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
    REQUIRE(app != NULL);
    void** vtbl = *reinterpret_cast<void***>(app);
    bool (*on_init_hook)(void*) = NULL;
    memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
    REQUIRE(on_init_hook(app));
    REQUIRE(mock_env.posted_runnables.size() == 2U);
    invokeRunnableObj(mock_env.posted_runnables[0]);
    void* status_run = mock_env.posted_runnables[1];
    const unsigned menu = plat::rhmi::kMenuState;
    const unsigned help = plat::rhmi::kHelpState;

    // A focus parcel can be read once only; with START_ON_OPEN=1 both readers must see the value.
    const unsigned own_pages[2] = {help, plat::rhmi::kCarPlayState};
    const char* const focus_lines[2] = {"menu state 12 focus -> 1", "hold: state 13 focus -> 1"};
    for (int i = 0; i < 2; ++i) {
        setFocus(mock_env, own_pages[i], true);
        CHECK(readTextFile(app_log).find(focus_lines[i]) != std::string::npos);
        setFocus(mock_env, own_pages[i], false);
    }
    sleepMs(1100);  // past "back from our own page"

#if CARPLAY_START_ON_OPEN
    // Opening the menu starts CarPlay, once.
    setFocus(mock_env, menu, true);
    const pid_t pid1 = waitForMockPidInLog(service_log, 0, 2000);
    REQUIRE(pid1 > 1);
    char state[64];
    snprintf(state, sizeof(state), "connected %d 0\n", static_cast<int>(pid1));
    REQUIRE(plat::writeFileAtomic(state_file, reinterpret_cast<const uint8_t*>(state), strlen(state)));
    setFocus(mock_env, menu, false);
    setFocus(mock_env, menu, true);
    CHECK(!plat::pathExists(stop_file));

    // Stop keeps it stopped: in the menu, with another setting, back from Help, after a call.
    CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
    kill(pid1, SIGKILL);
    CHECK(waitForPidReaped(pid1, app_log, 2000));
    plat::removeFile(state_file);
    invokeRunnableObj(status_run);
    CHECK(mock_env.invokeAction(plat::rhmi::kActKeepLogs));
    CHECK(mock_env.invokeAction(plat::rhmi::kActKeepLogs));  // off again: it moves the service log
    setFocus(mock_env, menu, true);
    setFocus(mock_env, menu, false);
    setFocus(mock_env, help, true);
    setFocus(mock_env, help, false);
    setFocus(mock_env, menu, true);
    const uint16_t reverse[] = {'{', '"', 'g', 'e', 'a', 'r', '"', ':',
                                static_cast<uint16_t>('0' + plat::kReverseGear), '}', 0U};
    const uint16_t drive[] = {'{', '"', 'g', 'e', 'a', 'r', '"', ':', '0', '}', 0U};
    plat::BmwBasicStringU16 gear;
    setFocus(mock_env, menu, false);
    gear.data = reverse;
    mock_env.cds[0].stub(mock_env.cds[0].object, gear);
    invokeRunnableObj(status_run);
    gear.data = drive;
    mock_env.cds[0].stub(mock_env.cds[0].object, gear);
    setFocus(mock_env, menu, true);
    invokeRunnableObj(status_run);
    CHECK_EQ(0, static_cast<int>(waitForMockPidInLog(service_log, pid1, 300)));

    // Leaving and opening the menu again is a new visit.
    setFocus(mock_env, menu, false);
    setFocus(mock_env, menu, true);
    const pid_t pid2 = waitForMockPidInLog(service_log, pid1, 2000);
    REQUIRE(pid2 > 1);

    // Opened again while the old one is still stopping: starts when it is gone.
    snprintf(state, sizeof(state), "connected %d 0\n", static_cast<int>(pid2));
    REQUIRE(plat::writeFileAtomic(state_file, reinterpret_cast<const uint8_t*>(state), strlen(state)));
    CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
    setFocus(mock_env, menu, false);
    setFocus(mock_env, menu, true);
    kill(pid2, SIGKILL);
    CHECK(waitForPidReaped(pid2, app_log, 2000));
    plat::removeFile(state_file);
    invokeRunnableObj(status_run);
    const pid_t pid3 = waitForMockPidInLog(service_log, pid2, 2000);
    CHECK(pid3 > 1);
    if (pid3 > 1) {
        kill(pid3, SIGKILL);
        CHECK(waitForPidReaped(pid3, app_log, 2000));
    }
#else
    (void)status_run;
    (void)help;
    // Default START_ON_OPEN=0: opening the menu does not start CarPlay.
    setFocus(mock_env, menu, true);
    sleepMs(100);
    CHECK_EQ(0, static_cast<int>(waitForMockPidInLog(service_log, 0, 100)));
#endif

    void (*on_fin_hook)(void*) = NULL;
    memcpy(&on_fin_hook, &vtbl[23], sizeof(on_fin_hook));
    on_fin_hook(app);
    info->destroy(app);
    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

TEST_CASE(holdMachineRapidTiltLeftAndAppKeyRecovery) {
    MockHoldIo io;
    plat::HoldMachine hm(io);
    io.service.pid = 4242;
    snprintf(io.service.state, sizeof(io.service.state), "%s", "connected");
    io.service.overlay = 1;

    // Enter CarPlay hold state.
    hm.showAndHold("test", 10);
    hm.carPlayVisible(true, 10);
    hm.carPlayFocus(true);
    hm.poll(io.service, 10);
    io.events.clear();
    io.sent.clear();

    // Two rapid TILT_LEFT pops to our menu (100 ms apart, < old 300 ms debounce) with
    // state 13 regaining focus in between: BOTH must refire kEvHoldCarPlay immediately.
    hm.menuFocus(plat::rhmi::kMenuState, true, 11, 11000);
    REQUIRE(io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, io.events[0]);

    hm.carPlayFocus(true);
    hm.menuFocus(plat::rhmi::kMenuState, true, 11, 11100);
    REQUIRE(io.events.size() == 2U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, io.events[1]);

    // Now simulate rapid TILT_LEFT popping straight past state 10 (no menuFocus) with
    // fresh appkey: must keep CarPlay (fireHold -> holdViaMenu if refused) and NEVER send "hide".
    hm.carPlayFocus(true);
    io.events.clear();
    io.sent.clear();
    io.has_app_key = true;
    io.app_key_age = 0;

    hm.carPlayFocus(false);
    hm.carPlayVisible(false, 12);
    REQUIRE(io.events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, io.events[0]);
    CHECK(!io.has_app_key);  // consumed; cp_seen_=false drives poll() escalation if event 52 refused

    // Even if direct event 52 was refused over a BMW root screen, poll() escalates via
    // holdViaMenu instead of sending "hide".
    hm.poll(io.service, 13);
    hm.poll(io.service, 14);
    for (size_t i = 0U; i < io.sent.size(); ++i) {
        CHECK(io.sent[i] != "hide");
    }
    bool saw_menu_route = false;
    for (size_t i = 0U; i < io.events.size(); ++i) {
        if (io.events[i] == plat::rhmi::kEvOpenMenu) {
            saw_menu_route = true;
        }
    }
    CHECK(saw_menu_route);
}

#if !defined(_WIN32) && defined(__linux__)
/// iDrive shows `screen`, then our menu page.
void openMenuFromScreen(MockBmwEnv& env, const plat::BmwActionDelegate& focus, int screen) {
    const int shown[2] = {screen, 50010};
    plat::BmwParcelStorage p;
    memset(&p, 0, sizeof(p));
    focus.stub(focus.object, p);
    for (size_t i = 0U; i < 2U; ++i) {
        char text[64];
        snprintf(text, sizeof(text), "{\"graphicalContext\":{\"visibleContext\":%d}}", shown[i]);
        uint16_t wide[64];
        size_t n = 0U;
        for (; text[n] != '\0'; ++n) {
            wide[n] = static_cast<uint16_t>(text[n]);
        }
        wide[n] = 0U;
        plat::BmwBasicStringU16 value;
        value.data = wide;
        env.cds[2].stub(env.cds[2].object, value);
    }
    p.storage[0] = 1U;
    focus.stub(focus.object, p);
}
#endif

TEST_CASE(hmiEntryMenuDefaultAndEntryDirectOptIn) {
#if !defined(_WIN32) && defined(__linux__)
    const size_t slash = g_argv0_exe.rfind('/');
    const std::string bin_dir = (slash == std::string::npos) ? std::string(".") : g_argv0_exe.substr(0, slash);
    const std::string so_path = bin_dir + "/libEntryCarPlay.so";
    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    SetApiFn set_api = NULL;
    void* sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(sym != NULL);
    memcpy(&set_api, &sym, sizeof(set_api));
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);

    const std::string dir = makeTempDir("hmi_entry_menu");
    const std::string state_file = dir + "/state";
    const std::string stop_file = dir + "/STOP";
    const std::string autostart_file = dir + "/autostart";
    const uint8_t one[2] = {'1', '\n'};
    REQUIRE(plat::writeFileAtomic(autostart_file, one, sizeof(one)));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);
    plat::EntryCarPlayTestOptions opts;
    opts.stop_file = stop_file.c_str();
    set_api(&api, dir.c_str(), "test-entry-menu-ctrl", state_file.c_str(), &opts);

    int dummy = 0;
    void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
    REQUIRE(app != NULL);
    void** vtbl = *reinterpret_cast<void***>(app);
    bool (*on_init_hook)(void*) = NULL;
    memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
    REQUIRE(on_init_hook(app));

    // Connected, overlay=0, NO entry-direct -> entry click MUST open menu (kEvOpenMenu=51)
    // so the user can reach "Stop Apple CarPlay" without unplugging USB.
    char st_buf[64];
    snprintf(st_buf, sizeof(st_buf), "connected %d 0\n", static_cast<int>(getpid()));
    REQUIRE(plat::writeFileAtomic(state_file, reinterpret_cast<const uint8_t*>(st_buf), strlen(st_buf)));

    // iDrive opens the menu itself (hmiAction in EntryCarPlay.xml): the plugin sends nothing.
    REQUIRE(!mock_env.posted_runnables.empty());
    invokeRunnableObj(mock_env.posted_runnables[0]);  // subscribeRun
    REQUIRE(mock_env.cds_count > 2U);
    const plat::BmwActionDelegate* focus =
        mock_env.findState(plat::rhmi::kMenuState, plat::rhmi::kHandlerFocus);
    REQUIRE(focus != NULL);
    mock_env.triggered_events.clear();
    openMenuFromScreen(mock_env, *focus, 20);
    CHECK(mock_env.triggered_events.empty());

    // iDrive opens Media/Radio because CarPlay's audio source came back: our menu returns (51), and
    // that is not the entry in Media/Radio, so entry-direct does not open CarPlay.
    // Without a new source change the driver left the menu: nothing happens.
    REQUIRE(plat::writeFileAtomic(dir + "/entry-direct", one, sizeof(one)));
    for (int jump = 1; jump >= 0; --jump) {
        plat::BmwParcelStorage lost;
        memset(&lost, 0, sizeof(lost));
        mockParcelCtorBool(&lost, false);
        plat::BmwParcelStorage got;
        memset(&got, 0, sizeof(got));
        mockParcelCtorBool(&got, true);
        openMenuFromScreen(mock_env, *focus, 50010);
        invokeRunnableObj(mock_env.posted_runnables.back());  // from opening it: nothing to do
        const uint16_t media[] = {'{', '"', 'v', 'i', 's', 'i', 'b', 'l', 'e', 'C', 'o', 'n', 't',
                                  'e', 'x', 't', '"', ':', '2', '0', '}', 0U};
        plat::BmwBasicStringU16 value;
        value.data = media;
        mock_env.cds[2].stub(mock_env.cds[2].object, value);
        if (jump == 1) {
            char at[32];
            snprintf(at, sizeof(at), "%ld\n", static_cast<long>(plat::monotonicMillis()));
            REQUIRE(plat::writeFileAtomic(dir + "/car-source",
                                          reinterpret_cast<const uint8_t*>(at), strlen(at)));
        }
        mock_env.triggered_events.clear();
        const size_t posted = mock_env.posted_runnables.size();
        focus->stub(focus->object, lost);
        REQUIRE(mock_env.posted_runnables.size() == posted + 1U);
        invokeRunnableObj(mock_env.posted_runnables[posted]);
        CHECK_EQ(static_cast<size_t>(jump), mock_env.triggered_events.size());
        if (jump == 1 && !mock_env.triggered_events.empty()) {
            CHECK_EQ(plat::rhmi::kEvOpenMenu, mock_env.triggered_events[0]);
            focus->stub(focus->object, got);
            CHECK_EQ(1U, mock_env.triggered_events.size());
        }
    }
    plat::removeFile(dir + "/entry-direct");

    // Clicking Row 1 ("Open Apple CarPlay") while connected + overlay=0 enters CarPlay (52).
    mock_env.triggered_events.clear();
    CHECK(mock_env.invokeAction(plat::rhmi::kActStart));
    REQUIRE(mock_env.triggered_events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, mock_env.triggered_events[0]);

    // With entry-direct file present, opening the menu from Media/Radio goes on to CarPlay (52).
    // Coming from another iDrive screen, or back from our own pages, stays in the menu.
    const std::string direct_file = dir + "/entry-direct";
    REQUIRE(plat::writeFileAtomic(direct_file, one, sizeof(one)));
    mock_env.triggered_events.clear();
    openMenuFromScreen(mock_env, *focus, 1);
    openMenuFromScreen(mock_env, *focus, 50010);
    CHECK(mock_env.triggered_events.empty());
    openMenuFromScreen(mock_env, *focus, 20);
    REQUIRE(mock_env.triggered_events.size() == 1U);
    CHECK_EQ(plat::rhmi::kEvHoldCarPlay, mock_env.triggered_events[0]);

    // While CarPlay overlay is on screen (overlay=1), stray clicks on Stop/Start are ignored.
    snprintf(st_buf, sizeof(st_buf), "connected %d 1\n", static_cast<int>(getpid()));
    REQUIRE(plat::writeFileAtomic(state_file, reinterpret_cast<const uint8_t*>(st_buf), strlen(st_buf)));
    plat::removeFile(stop_file);
    CHECK(mock_env.invokeAction(plat::rhmi::kActStop));
    CHECK(!plat::pathExists(stop_file));

    // Issue #24 (uif2 875-893): state 13 regains focus after screen 508 without CDS emitting
    // 50002, so g_last_screen must be cleared; otherwise a second 508 is dropped by onScreenChanged.
    {
        const plat::BmwActionDelegate* cp_vis =
            mock_env.findState(plat::rhmi::kCarPlayState, plat::rhmi::kHandlerVisible);
        const plat::BmwActionDelegate* cp_focus =
            mock_env.findState(plat::rhmi::kCarPlayState, plat::rhmi::kHandlerFocus);
        REQUIRE(cp_vis != NULL && cp_focus != NULL);
        plat::BmwParcelStorage yes;
        memset(&yes, 0, sizeof(yes));
        mockParcelCtorBool(&yes, true);
        cp_vis->stub(cp_vis->object, yes);
        mockParcelCtorBool(&yes, true);
        cp_focus->stub(cp_focus->object, yes);
        REQUIRE(mock_env.posted_runnables.size() > 1U);
        invokeRunnableObj(mock_env.posted_runnables[1]);  // statusRun sees overlay=1

        // Call #1: 508 takes focus, then state 13 regains focus WITHOUT CDS visibleContext=50002.
        sendCds(mock_env, 3U, "{\"callStatus\":{\"id\":1,\"state\":2}}");
        sendCds(mock_env, 2U, "{\"graphicalContext\":{\"visibleContext\":508}}");
        plat::BmwParcelStorage no;
        memset(&no, 0, sizeof(no));
        mockParcelCtorBool(&no, false);
        cp_focus->stub(cp_focus->object, no);
        mockParcelCtorBool(&yes, true);
        cp_focus->stub(cp_focus->object, yes);
        sendCds(mock_env, 3U, "{\"callStatus\":{\"id\":1,\"state\":0}}");
        invokeRunnableObj(mock_env.posted_runnables[1]);  // statusRun between calls

        // Call #2: 508 opens again -> must NOT be dropped as a duplicate of stale g_last_screen.
        mock_env.triggered_events.clear();
        sendCds(mock_env, 3U, "{\"callStatus\":{\"id\":1,\"state\":2}}");
        sendCds(mock_env, 2U, "{\"graphicalContext\":{\"visibleContext\":508}}");
        mockParcelCtorBool(&no, false);
        cp_focus->stub(cp_focus->object, no);
        REQUIRE(!mock_env.triggered_events.empty());
        CHECK_EQ(plat::rhmi::kEvOwnPopup, mock_env.triggered_events[0]);
        const std::string log = readTextFile(dir + "/app.log");
        CHECK_EQ(2U, countText(log, "\"visibleContext\":508"));
        sendCds(mock_env, 3U, "{\"callStatus\":{\"id\":1,\"state\":0}}");
        mockParcelCtorBool(&yes, true);
        cp_focus->stub(cp_focus->object, yes);
    }

    void (*on_fin_hook)(void*) = NULL;
    memcpy(&on_fin_hook, &vtbl[23], sizeof(on_fin_hook));
    if (on_fin_hook != NULL) on_fin_hook(app);
    info->destroy(app);
    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

TEST_CASE(daemonAdvertisesOemIconsAndRequestUiReturnsToIdrive) {
    const std::string dir = makeTempDir("daemon_oem_req_ui");
    plat::CarPlayDaemonConfig cfg;
    cfg.data_dir = dir;
    cfg.control_port = 0U;
    cfg.bind_loopback_only = true;
    cfg.enable_video = false;
    cfg.enable_audio = false;
    cfg.enable_input = false;
    cfg.enable_control = false;
    cfg.query_display_from_ilm = false;
    cfg.tick_interval_ms = 0;
    cfg.request_ui_settle_ms = 60;

    plat::CarPlayDaemon daemon(cfg);
    REQUIRE(daemon.start());
    CHECK_EQ(static_cast<size_t>(3U), daemon.airplayConfig().icons.size());
    CHECK_EQ(std::string("BMW"), daemon.airplayConfig().oem_label);

    // Calling onHostUiRequested followed by onCommand("requestUI", ...) (the exact sequence
    // emitted by Session::handleCommand when iOS sends POST /command {type:"requestUI"})
    // must leave focus_ == false so tapping the OEM icon returns cleanly to iDrive.
    CHECK(daemon.isFocusOwned());
    carplay::session::Session* fake_sess = reinterpret_cast<carplay::session::Session*>(0x1);

    // Issue #12: a dongle sent one 42 ms after the first picture and CarPlay went away. Without a
    // screen stream, or with one just opened, it is not the driver.
    daemon.onHostUiRequested(*fake_sess);
    CHECK(daemon.isFocusOwned());
    daemon.onScreenStreamActive(110, true);
    daemon.onHostUiRequested(*fake_sess);
    CHECK(daemon.isFocusOwned());
    sleepMs(80);
    // The stream closed and opened again: the time starts anew.
    daemon.onScreenStreamActive(110, false);
    daemon.onHostUiRequested(*fake_sess);
    CHECK(daemon.isFocusOwned());
    daemon.onScreenStreamActive(110, true);
    daemon.onHostUiRequested(*fake_sess);
    CHECK(daemon.isFocusOwned());
    sleepMs(80);
    daemon.onHostUiRequested(*fake_sess);
    daemon.onCommand(*fake_sess, "requestUI", carplay::bplist::Value::makeDict());
    CHECK(!daemon.isFocusOwned());

    daemon.stop();
    removeTempDir(dir);
}

TEST_CASE(requestUiCountsAfterAPressOrOnASettledStream) {
    CHECK_EQ(3000LL, static_cast<long long>(plat::CarPlayDaemonConfig().request_ui_settle_ms));
    // (now, stream opened, last press, settle)
    CHECK(!plat::CarPlayDaemon::requestUiCounts(100000, 0, 0, 3000));
    CHECK(!plat::CarPlayDaemon::requestUiCounts(100042, 100000, 0, 3000));
    CHECK(!plat::CarPlayDaemon::requestUiCounts(102999, 100000, 0, 3000));
    CHECK(plat::CarPlayDaemon::requestUiCounts(103000, 100000, 0, 3000));
    // A tap on the BMW icon right after CarPlay came up.
    CHECK(plat::CarPlayDaemon::requestUiCounts(101200, 100000, 101000, 3000));
    // An old press does not vouch for it.
    CHECK(!plat::CarPlayDaemon::requestUiCounts(100042, 100000, 98000, 3000));
}

#ifndef _WIN32
namespace {

std::vector<std::string> g_captured_logs;
void captureLog(void*, plat::LogLevel, const char*, const char* message) {
    g_captured_logs.push_back(message);
}
void sleep40msTask(void*) { usleep(40000); }

std::string readWholeFile(const std::string& path) {
    std::string out;
    FILE* f = fopen(path.c_str(), "rb");
    if (f == NULL) {
        return out;
    }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1U, sizeof(buf), f)) > 0U) {
        out.append(buf, n);
    }
    fclose(f);
    return out;
}

// Points stderr at `path` (append, like the service's RAM log) and restores it on destruction.
class StderrRedirect {
public:
    explicit StderrRedirect(const std::string& path) : saved_(dup(STDERR_FILENO)) {
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
    }
    ~StderrRedirect() {
        if (saved_ >= 0) {
            dup2(saved_, STDERR_FILENO);
            close(saved_);
        }
    }

private:
    int saved_;
};

plat::CarPlayDaemonConfig quietDaemonConfig(const std::string& dir) {
    plat::CarPlayDaemonConfig cfg;
    cfg.data_dir = dir;
    cfg.control_port = 0U;
    cfg.bind_loopback_only = true;
    cfg.enable_video = false;
    cfg.enable_audio = false;
    cfg.enable_input = false;
    cfg.enable_control = false;
    cfg.query_display_from_ilm = false;
    cfg.tick_interval_ms = 10;
    return cfg;
}

}  // namespace

// Issue #58: every order of up to six events, against the rule written out once more.
TEST_CASE(reverseGearHidesWhileEitherSourceSaysReverse) {
    enum { kPlugin2, kPlugin0, kCar2, kCar0, kShortWait, kLongWait, kEvents };
    const int64_t hold = plat::ReverseGear::kCameraHoldMs;
    unsigned wrong = 0U;
    unsigned total = 1U;
    for (int length = 0; length <= 6; ++length, total *= kEvents) {
        for (unsigned code = 0; code < total; ++code) {
            plat::ReverseGear gear;
            int64_t now = 1000;
            bool plugin_seen = false;
            bool plugin = false;
            bool car = false;
            bool car_seen = false;
            int64_t left_at = -1;  // the car left reverse without the plugin
            unsigned rest = code;
            for (int i = 0; i < length; ++i, rest /= kEvents) {
                switch (rest % kEvents) {
                    case kPlugin2: gear.plugin(true); plugin = plugin_seen = true; break;
                    case kPlugin0: gear.plugin(false); plugin = false; plugin_seen = true; break;
                    case kCar2: gear.car(true, now); car = car_seen = true; break;
                    case kCar0:
                        gear.car(false, now);
                        if (car && !plugin_seen) {
                            left_at = now;
                        }
                        car = false;
                        car_seen = true;
                        break;
                    case kShortWait: now += hold - 1; break;
                    default: now += hold; break;
                }
                const bool waits = left_at >= 0 && now - left_at < hold;
                const bool aside = gear.aside(now);
                wrong += aside != (plugin || car || waits) ? 1U : 0U;
                wrong += plugin && !aside ? 1U : 0U;              // never shown where it was hidden before
                wrong += !car_seen && aside != plugin ? 1U : 0U;  // the car never answers: as before
                wrong += gear.asideForStateFile(now) != (plugin_seen ? plugin : aside) ? 1U : 0U;
            }
        }
    }
    CHECK_EQ(0U, wrong);
    // The car's gear has its own command, and nobody can send it over the control channel.
    plat::ControlCommand cmd;
    CHECK(!plat::parseControlCommand("cargear 0", 9, cmd));
}

TEST_CASE(daemonBoundsTheRamLogOnlyWhenStderrIsThatFile) {
    const std::string dir = makeTempDir("daemon_ram_log");
    const std::string ram = dir + "/service.log";
    const std::string ram_old = dir + "/service.old.log";
    const std::string other = dir + "/other.log";
    const std::string err = dir + "/err.log";
    {
        // stderr is the RAM log and it is over the cap: rotated to .old, newest content kept.
        plat::CarPlayDaemonConfig cfg = quietDaemonConfig(dir);
        cfg.ram_log_path = ram;
        cfg.log_max_bytes = 64;
        const StderrRedirect redirect(ram);
        const std::string big(200U, 'X');
        REQUIRE(write(STDERR_FILENO, big.data(), big.size()) == static_cast<ssize_t>(big.size()));
        plat::CarPlayDaemon daemon(cfg);
        REQUIRE(daemon.start());
        const int64_t dl = plat::monotonicMillis() + 3000;
        while (plat::monotonicMillis() < dl && !plat::pathExists(ram_old)) {
            daemon.reactor().runOnce(10);
        }
        daemon.stop();
    }
    CHECK(plat::pathExists(ram_old));
    CHECK_EQ(std::string(200U, 'X'), readWholeFile(ram_old).substr(0U, 200U));
    {
        // stderr is some other file: the configured RAM log is left alone.
        plat::CarPlayDaemonConfig cfg = quietDaemonConfig(dir);
        cfg.ram_log_path = other;
        cfg.log_max_bytes = 64;
        {
            FILE* f = fopen(other.c_str(), "wb");
            REQUIRE(f != NULL);
            const std::string y(200U, 'Y');
            fwrite(y.data(), 1U, y.size(), f);
            fclose(f);
        }
        const StderrRedirect redirect(err);
        plat::CarPlayDaemon daemon(cfg);
        REQUIRE(daemon.start());
        const int64_t dl = plat::monotonicMillis() + 300;
        while (plat::monotonicMillis() < dl) {
            daemon.reactor().runOnce(10);
        }
        daemon.stop();
    }
    CHECK(!plat::pathExists(dir + "/other.old.log"));
    CHECK_EQ(std::string(200U, 'Y'), readWholeFile(other));
    removeTempDir(dir);
}

// Issue #25: key presses are logged only while the log is kept ("Keep logs").
TEST_CASE(daemonLogsKeysOnlyInTheKeptLog) {
    const std::string dir = makeTempDir("daemon_key_log");
    const char* const names[2] = {"/service.log", "/carplayd.log"};
    for (int kept = 0; kept < 2; ++kept) {
        const std::string path = dir + names[kept];
        plat::CarPlayDaemonConfig cfg = quietDaemonConfig(dir);
        cfg.enable_input = true;
        cfg.use_test_touch_udp = true;
        cfg.test_touch_udp_port = 0U;
        cfg.ram_log_path = dir + "/service.log";
        {
            const StderrRedirect redirect(path);
            plat::CarPlayDaemon daemon(cfg);
            REQUIRE(daemon.start());
            const int64_t dl = plat::monotonicMillis() + 200;
            while (plat::monotonicMillis() < dl) {
                daemon.reactor().runOnce(10);
            }
            REQUIRE(daemon.inputBridge() != NULL);
            daemon.inputBridge()->handleMflTelephone(true);
            daemon.stop();
        }
        const bool logged = readWholeFile(path).find("wheel TEL: dropped") != std::string::npos;
        CHECK_EQ(kept != 0, logged);
    }
    removeTempDir(dir);
}

// The states are the ones the iPhone sent on 2026-12-22 for a call that rang, was answered and ended.
TEST_CASE(callAnsweredOnlyAfterTheCallIsPickedUp) {
    typedef carplay::bplist::Value Value;
    const int cases[4][4] = {
        // phone entity, speech entity, speechMode, answered
        {0, 0, -1, 0}, {1, 0, -1, 0}, {1, 1, 1, 1}, {0, 1, 1, 0}};
    for (size_t i = 0; i < 4U; ++i) {
        Value call = Value::makeDict();
        call.set("entity", Value::makeInt(cases[i][0]));
        call.set("appStateID", Value::makeInt(2));
        Value speech = Value::makeDict();
        speech.set("entity", Value::makeInt(cases[i][1]));
        speech.set("speechMode", Value::makeInt(cases[i][2]));
        speech.set("appStateID", Value::makeInt(1));
        Value::Array states;
        states.push_back(call);
        states.push_back(speech);
        Value modes = Value::makeDict();
        modes.set("appStates", Value::makeArray(states));
        CHECK_EQ(cases[i][3] != 0, plat::callAnswered(modes));
    }
    CHECK(!plat::callAnswered(Value::makeDict()));
    CHECK(!plat::callAnswered(Value::makeInt(1)));
}

int g_bus_opened = 0;
carplay::platform::dbus_bool_raw stubThreadsInit() { return 1U; }
void stubErrInit(plat::DbusErrorRaw*) {}
plat::DbusConnection* stubNoBus(int, plat::DbusErrorRaw*) {
    ++g_bus_opened;
    return NULL;
}

// Issue #47: the car's Bluetooth is touched only with "Car speakers" on and the setting left on.
TEST_CASE(daemonReleasesBluetoothMusicOnlyWithCarSpeakers) {
    plat::DbusApi api;
    api.threads_init_default = &stubThreadsInit;
    api.error_init = &stubErrInit;
    api.error_free = &stubErrInit;
    api.bus_get_private = &stubNoBus;
    carplay::session::Session* fake_sess = reinterpret_cast<carplay::session::Session*>(0x1);
    for (int i = 0; i < 4; ++i) {
        const std::string dir = makeTempDir("daemon_bt_music");
        plat::CarPlayDaemonConfig cfg = quietDaemonConfig(dir);
        cfg.own_audio_source = (i & 1) != 0;
        cfg.release_bt_music = (i & 2) != 0;
        g_bus_opened = 0;
        {
            plat::CarPlayDaemon daemon(cfg);
            daemon.setBtMusicDbusForTest(&api);
            daemon.onCommand(*fake_sess, "modesChanged", carplay::bplist::Value::makeDict());
            daemon.onCommand(*fake_sess, "disableBluetooth", carplay::bplist::Value::makeDict());
        }  // joins the worker
        CHECK_EQ(i == 3 ? 1 : 0, g_bus_opened);
        removeTempDir(dir);
    }
}

#ifndef _WIN32
struct BtDropState {
    plat::Mutex mu;
    std::vector<std::string> requests;
};

BtDropState* g_bt_drop = NULL;

plat::DbusConnection* btDropBusGet(int, plat::DbusErrorRaw*) {
    return reinterpret_cast<plat::DbusConnection*>(g_bt_drop);
}
void btDropNoopConn(plat::DbusConnection*) {}
void btDropNoopConnBool(plat::DbusConnection*, plat::dbus_bool_raw) {}
plat::DbusMessage* btDropNewCall(const char*, const char*, const char*, const char* method) {
    return reinterpret_cast<plat::DbusMessage*>(new std::string(method));
}
void btDropUnref(plat::DbusMessage* m) { delete reinterpret_cast<std::string*>(m); }
plat::DbusMessage* btDropSend(plat::DbusConnection*, plat::DbusMessage* m, int, plat::DbusErrorRaw*) {
    plat::LockGuard g(g_bt_drop->mu);
    g_bt_drop->requests.push_back(*reinterpret_cast<std::string*>(m));
    return NULL;  // no answer: the request itself still counts
}

class AnswerRouteRunner : public plat::AudioRouteRunner {
public:
    explicit AnswerRouteRunner(bool refuse) : refuse_(refuse) {}
    virtual plat::AudioRouteResult run(bool build, uint16_t, std::string&) {
        return (build && refuse_) ? plat::kAudioRouteRefused : plat::kAudioRouteGranted;
    }
private:
    bool refuse_;
};

// Issue #51: with Car speakers the phone's Bluetooth is dropped once, and never after the car
// refused its speakers.
TEST_CASE(aDongleIsOfferedOnlyCallRatesForCalls) {
    // Car logs of 2026-12-26 (#72): one dongle took 8000 Hz for every call from the full list and
    // 32000 Hz from the list of call rates alone. On 2026-12-27 it took 8000 Hz from that one too.
    for (int dongle = 0; dongle < 2; ++dongle) {
        const std::string dir = makeTempDir("daemon_dongle_calls");
        plat::CarPlayDaemonConfig cfg = quietDaemonConfig(dir);
        CHECK(!cfg.dongle_calls);
        cfg.dongle_calls = dongle != 0;
        plat::CarPlayDaemon daemon(cfg);
        REQUIRE(daemon.start());
        CHECK_EQ(dongle != 0, daemon.airplayConfig().call_at_call_rate);
        CHECK_EQ(dongle != 0, daemon.airplayConfig().without_8khz);
        daemon.stop();
        removeTempDir(dir);
    }
}

TEST_CASE(daemonDropsBluetoothUnlessTheCarRefusedItsSpeakers) {
    plat::DbusApi api;
    api.threads_init_default = &stubThreadsInit;
    api.error_init = &stubErrInit;
    api.error_free = &stubErrInit;
    api.bus_get_private = &btDropBusGet;
    api.connection_set_exit_on_disconnect = &btDropNoopConnBool;
    api.connection_close = &btDropNoopConn;
    api.connection_unref = &btDropNoopConn;
    api.connection_send_with_reply_and_block = &btDropSend;
    api.message_new_method_call = &btDropNewCall;
    api.message_unref = &btDropUnref;
    for (int refuse = 0; refuse < 2; ++refuse) {
        BtDropState st;
        g_bt_drop = &st;
        const std::string dir = makeTempDir("daemon_bt_drop");
        plat::CarPlayDaemonConfig cfg = quietDaemonConfig(dir);
        cfg.enable_audio = true;
        cfg.audio_over_bluetooth = false;
        cfg.vmost_audio_route = true;
        cfg.own_audio_source = true;
        cfg.release_bt_music = true;
        cfg.audio_config.media_device = "entertainment";
        cfg.audio_config.alt_device = "carplay_alt";
        cfg.settings_restart_file = plat::joinPath(dir, "restart");

        AnswerRouteRunner runner(refuse != 0);
        plat::CarPlayDaemon daemon(cfg);
        daemon.setAudioRouteRunnerForTest(&runner);
        daemon.setBtMusicDbusForTest(&api);
        REQUIRE(daemon.start());
        REQUIRE(daemon.audioRoutes() != NULL);
        daemon.audioRoutes()->acquire(plat::kAudioRouteMedia);
        const int64_t dl = plat::monotonicMillis() + (refuse != 0 ? 3000 : 300);
        while (plat::monotonicMillis() < dl && !plat::pathExists(cfg.settings_restart_file)) {
            daemon.reactor().runOnce(10);
        }
        CHECK_EQ(refuse != 0, plat::pathExists(cfg.settings_restart_file));
        // Remembered, so that a wireless dongle does not turn the speakers on again at each start.
        CHECK_EQ(refuse != 0, plat::pathExists(plat::joinPath(
                                  cfg.data_dir, plat::contract::kSpeakersRefusedName)));

        carplay::session::Session* fake_sess = reinterpret_cast<carplay::session::Session*>(0x1);
        // The iPhone says it again later, when Bluetooth has come back: once per session is
        // enough, or the car's Bluetooth would be dropped again and again.
        for (int again = 0; again < 3; ++again) {
            daemon.onCommand(*fake_sess, "disableBluetooth", carplay::bplist::Value::makeDict());
            const int64_t sent_by = plat::monotonicMillis() + 150;
            while (plat::monotonicMillis() < sent_by) {
                daemon.reactor().runOnce(10);
            }
        }
        {
            plat::LockGuard g(st.mu);
            CHECK_EQ(refuse != 0 ? 0U : 1U, static_cast<unsigned>(st.requests.size()));
        }
        // The next session asks again.
        daemon.onSessionEnded(*fake_sess);
        daemon.onCommand(*fake_sess, "disableBluetooth", carplay::bplist::Value::makeDict());
        daemon.onCommand(*fake_sess, "disableBluetooth", carplay::bplist::Value::makeDict());
        daemon.stop();  // joins the worker
        REQUIRE(st.requests.size() == (refuse != 0 ? 0U : 2U));
        if (refuse == 0) {
            CHECK_EQ(std::string("BtApplDevDisconnectAllReq"), st.requests[0]);
        }
        g_bt_drop = NULL;
        removeTempDir(dir);
    }
}
#endif

TEST_CASE(daemonLogsModesAndDisableBluetoothWithoutMacs) {
    typedef carplay::bplist::Value Value;
    const std::string dir = makeTempDir("daemon_cmd_log");
    plat::CarPlayDaemon daemon(quietDaemonConfig(dir));
    carplay::session::Session* fake_sess = reinterpret_cast<carplay::session::Session*>(0x1);
    g_captured_logs.clear();
    plat::setLogSink(&captureLog, NULL);

    Value audio = Value::makeDict();
    audio.set("resourceID", Value::makeInt(2));
    audio.set("entity", Value::makeInt(1));
    Value call = Value::makeDict();
    call.set("appStateID", Value::makeInt(2));
    call.set("state", Value::makeBool(true));
    Value modes = Value::makeDict();
    modes.set("resources", Value::makeArray(Value::Array(1U, audio)));
    modes.set("appStates", Value::makeArray(Value::Array(1U, call)));
    daemon.onCommand(*fake_sess, "modesChanged", modes);
    daemon.onCommand(*fake_sess, "modesChanged", modes);  // the same again: not logged
    daemon.onCommand(*fake_sess, "duckAudio", modes);

    const char* macs[3] = {"AA:bb:0C:dd:EE:0f", "aa-bb-0c-dd-ee-0f", "AABB0CDDEE0F"};
    for (int i = 0; i < 3; ++i) {
        Value off = Value::makeDict();
        off.set("deviceID", Value::makeString(macs[i]));
        const uint8_t raw[6] = {0xaaU, 0xbbU, 0x0cU, 0xddU, 0xeeU, 0x0fU};
        off.set("raw", Value::makeData(raw, sizeof(raw)));
        off.set("note", Value::makeString("line\nbreak 0123456789abcdef"));
        daemon.onCommand(*fake_sess, "disableBluetooth", off);
    }
    // Hostile sizes stay within one log line.
    Value deep = Value::makeInt(1);
    for (int i = 0; i < 40; ++i) {
        deep = Value::makeArray(Value::Array(3U, i < 8 ? deep : Value(deep.asArray()[0])));
    }
    Value big = Value::makeDict();
    big.set("deep", deep);
    big.set("long", Value::makeString(std::string(5000U, 'x')));
    daemon.onCommand(*fake_sess, "disableBluetooth", big);
    plat::setLogSink(NULL, NULL);

    REQUIRE(g_captured_logs.size() == 5U);
    CHECK_EQ(std::string("modesChanged {resources=[{resourceID=2, entity=1}], "
                         "appStates=[{appStateID=2, state=true}]}"),
             g_captured_logs[0]);
    for (size_t i = 1U; i < 4U; ++i) {
        CHECK_EQ(std::string("disableBluetooth {deviceID=<mac>, raw=<6 bytes>, "
                             "note=line?break 0123456789abcdef}"),
                 g_captured_logs[i]);
    }
    CHECK(g_captured_logs[4].size() < plat::kLogMaxMessage);
    removeTempDir(dir);
}

static const char kStallReport[] = "reactor: longest callback ";

static bool isStallReport(const std::string& line) {
    return line.compare(0U, sizeof(kStallReport) - 1U, kStallReport) == 0;
}

static int stallReportMs(const std::string& line) {
    return std::atoi(line.c_str() + sizeof(kStallReport) - 1U);
}

TEST_CASE(daemonReportsLongestReactorCallbackAndWritesBreadcrumbs) {
    const std::string dir = makeTempDir("daemon_stall");
    plat::CarPlayDaemonConfig cfg = quietDaemonConfig(dir);
    cfg.ram_log_path = "";
    cfg.stall_report_interval_ms = 30;
    g_captured_logs.clear();
    plat::setLogSink(&captureLog, NULL);
    {
        plat::CarPlayDaemon daemon(cfg);
        REQUIRE(daemon.start());
        // The first tick starts the window; then a 40 ms task must show up in the next report.
        const int64_t warm = plat::monotonicMillis() + 200;
        while (plat::monotonicMillis() < warm) {
            daemon.reactor().runOnce(10);
        }
        // A report that finds nothing over 20 ms logs nothing. A busy test machine can stall any
        // callback for longer, so a line is allowed only with a time that long.
        for (size_t i = 0; i < g_captured_logs.size(); ++i) {
            CHECK(!isStallReport(g_captured_logs[i]) || stallReportMs(g_captured_logs[i]) >= 20);
        }
        // The task is named with its time. Where the machine stalled another callback for longer in
        // the same window, that one is reported instead: post the task again.
        size_t from = g_captured_logs.size();
        REQUIRE(daemon.reactor().post(&sleep40msTask, NULL));
        const int64_t dl = plat::monotonicMillis() + 10000;
        bool seen = false;
        while (!seen && plat::monotonicMillis() < dl) {
            daemon.reactor().runOnce(10);
            bool other = false;
            for (; from < g_captured_logs.size(); ++from) {
                const std::string& line = g_captured_logs[from];
                if (!isStallReport(line)) {
                    continue;
                }
                CHECK(stallReportMs(line) >= 20);
                if (line.find("(task) in the last") != std::string::npos) {
                    seen = true;
                    CHECK(stallReportMs(line) >= 40);
                } else {
                    other = true;
                }
            }
            if (other && !seen) {
                REQUIRE(daemon.reactor().post(&sleep40msTask, NULL));
            }
        }
        CHECK(seen);
        daemon.stop();
    }
    plat::setLogSink(NULL, NULL);
    // The state-change breadcrumb (first tick) exists with the same private mode as before.
    unsigned mode = 0U;
    REQUIRE(plat::posixMode(dir + "/last_run.txt", mode));
    CHECK_EQ(0600U, mode);
    CHECK(readWholeFile(dir + "/last_run.txt").find("conn_state=") != std::string::npos);
    removeTempDir(dir);
}
#endif

TEST_CASE(pdcMapKeyDriveModePopupAndAaCoexistence) {
    // 1. Driving mode popup helper: only confirmed off (0) with no forced coding (0) skips peek.
    CHECK(!plat::driveModePopupExpected(0, 0));
    CHECK(plat::driveModePopupExpected(1, 0));
    CHECK(plat::driveModePopupExpected(0, 1));
    CHECK(plat::driveModePopupExpected(-1, -1));
    CHECK(plat::driveModePopupExpected(0, -1));

    // Engine switched off: the car goes back to its default mode by itself, in P and without a popup.
    CHECK(plat::driveModeResetByCar(3, 3, 50004));
    CHECK(plat::driveModeResetByCar(0, 0, 50004));
    CHECK(!plat::driveModeResetByCar(3, 3, plat::kDriveModeScreen));  // the driver, popup open
    CHECK(!plat::driveModeResetByCar(3, 7, 50004));                   // not the default mode
    CHECK(!plat::driveModeResetByCar(7, 3, 50004));                   // while driving

    // 2. HoldMachine empty-screen-after-reverse fix (AA rc.8): out of reverse with PDC still on,
    //    when iDrive returns focus to blank state 13, PDC is dismissed so CarPlay returns. Without
    //    iDrive's "view closing" (693) only once the state kept the focus: the message can be late.
    {
        MockHoldIo io;
        plat::HoldMachine hold(io);
        hold.gearChanged(plat::kReverseGear, 10L);
        hold.pdcChanged(plat::kParkAssistOn);
        CHECK(hold.parkAssistOwns());
        io.sent.clear();
        hold.gearChanged(0, 11L);
        hold.carPlayFocus(true);
        CHECK(hold.parkAssistOwns());
        for (long t = 0; t < plat::HoldMachine::kParkSettlePolls; ++t) {
            hold.poll(io.service, 12L + t);
        }
        CHECK(!hold.parkAssistOwns());
        bool saw_pdc0 = false;
        for (size_t i = 0; i < io.sent.size(); ++i) {
            if (io.sent[i] == "pdc 0") {
                saw_pdc0 = true;
            }
        }
        CHECK(saw_pdc0);

        // Transient single-poll departure followed by blank state returning must reset left_seen_
        // so another transient departure 2 s later does not trigger a spurious "hide".
        plat::ServiceState ov;
        ov.pid = 42;
        strcpy(ov.state, "connected");
        ov.overlay = 1;
        hold.poll(ov, 20L);
        hold.carPlayFocus(true);
        io.sent.clear();
        hold.carPlayVisible(false, 22L);
        hold.poll(ov, 23L);  // first unseen poll -> sets left_seen_
        hold.carPlayVisible(true, 23L);
        hold.poll(ov, 24L);  // blank returned -> clears left_seen_
        hold.carPlayVisible(false, 24L);
        hold.poll(ov, 25L);  // fresh single poll -> must NOT send "hide"
        bool saw_hide = false;
        for (size_t i = 0; i < io.sent.size(); ++i) {
            if (io.sent[i] == "hide") {
                saw_hide = true;
            }
        }
        CHECK(!saw_hide);
    }

    // 3. CarPlayDaemon PDC control, MAP stays in CarPlay, lazy video, and AA peer state yield.
    const std::string dir = makeTempDir("cp_coexist");
    const std::string peer_file = dir + "/entry-aad-state";
    const std::string appkey_file = dir + "/appkey";
    plat::CarPlayDaemonConfig cfg;
    cfg.control_port = 0U;
    cfg.bind_loopback_only = true;
    cfg.data_dir = dir;
    cfg.state_file = dir + "/state";
    cfg.app_key_file = appkey_file;
    cfg.peer_state_file = peer_file;
    cfg.enable_video = false;
    cfg.enable_audio = false;
    cfg.enable_input = false;
    cfg.enable_control = false;
    cfg.query_display_from_ilm = false;
    cfg.tick_interval_ms = 0;

    plat::CarPlayDaemon daemon(cfg);
    REQUIRE(daemon.start());
    // Lazy video: must never be started while idle (no iPhone session).
    CHECK(!daemon.video().isStarted());

    // PDC control command toggles pdc_active_.
    plat::ControlCommand cmd;
    CHECK(plat::parseControlCommand("pdc 1", 5U, cmd));
    daemon.handleControlCommand(cmd);
    CHECK(daemon.isPdcActive());
    CHECK(plat::parseControlCommand("pdc 0", 5U, cmd));
    daemon.handleControlCommand(cmd);
    CHECK(!daemon.isPdcActive());

    // Peer AA state file with live PID and overlay=1 yields gracefully.
#ifndef _WIN32
    {
        char buf[64];
        const int n = snprintf(buf, sizeof(buf), "connected %d 1\n", static_cast<int>(getpid()));
        REQUIRE(n > 0);
        REQUIRE(plat::writeFileAtomic(peer_file, reinterpret_cast<const uint8_t*>(buf),
                                      static_cast<size_t>(n)));
        daemon.stepVisibility();
        CHECK(!daemon.isPictureShown());
        // Clear peer overlay -> daemon can show again once a session is active.
        const int n0 = snprintf(buf, sizeof(buf), "connecting %d 0\n", static_cast<int>(getpid()));
        REQUIRE(n0 > 0);
        REQUIRE(plat::writeFileAtomic(peer_file, reinterpret_cast<const uint8_t*>(buf),
                                      static_cast<size_t>(n0)));
    }
#endif

    daemon.stop();
    removeTempDir(dir);
}

#if !defined(_WIN32) && defined(__linux__)
struct VoiceCallRecord {
    bool attach;
    void* unit;
    void* target;
    uintptr_t fn_ptr;
    intptr_t adj;
    unsigned group;
    unsigned subtype;
};

struct MockVoiceEnv {
    bool on_hmi_thread;
    bool return_null_unit;
    bool bad_vtbl_layout;
    bool missing_speech_sym;
    bool missing_reg_sym;
    bool missing_event_vtbl;
    bool a4a_missing;
    bool a4a_null_initially;
    int get_proc_unit_calls;
    int a4a_req_calls;
    uint16_t event_group;
    void* speech_inst;
    void* a4a_target_obj;
    void* event_vtbl[4];  // CHmiMFLControllerEvent's: offset to top, type info, functions
    void* app_target;     // the app's own wheel key listener, kept out of `calls`
    uintptr_t app_fn;
    unsigned app_changes;
    void* proc_unit_vtbl[16];
    void* proc_unit_obj;
    void* cache_vtbl[4];
    void* cache_obj;
    struct {
        char pad[8];
        void* inst;
    } a4a_tls_entry;
    int speech_dummy;
    int a4a_dummy;
    int a4a_dummy2;  // the session iDrive makes in place of the first
    std::vector<VoiceCallRecord> calls;
    int speech_starts;  // times BMW's voice dialog was started
    // IDevCarFES, which holds the driving mode popup setting.
    bool fes_present;
    bool fes_popup_on;
    int fes_req_calls;
    int fes_avail_calls;
    void* fes_cache_vtbl[4];
    void* fes_cache_obj;
    struct {
        char pad[8];
        void* inst;
    } fes_tls_entry;
    void* fes_dev_vtbl[24];
    void* fes_dev_obj;

    MockVoiceEnv()
        : on_hmi_thread(false),
          return_null_unit(false),
          bad_vtbl_layout(false),
          missing_speech_sym(false),
          missing_reg_sym(false),
          missing_event_vtbl(false),
          a4a_missing(false),
          a4a_null_initially(true),
          get_proc_unit_calls(0),
          a4a_req_calls(0),
          event_group(0x1cffU),
          speech_inst(&speech_dummy),
          a4a_target_obj(&a4a_dummy),
          app_target(NULL),
          app_fn(0U),
          app_changes(0U),
          proc_unit_obj(NULL),
          cache_obj(NULL),
          speech_dummy(1),
          a4a_dummy(2),
          a4a_dummy2(3),
          speech_starts(0),
          fes_present(false),
          fes_popup_on(false),
          fes_req_calls(0),
          fes_avail_calls(0),
          fes_cache_obj(NULL),
          fes_dev_obj(NULL) {
        memset(fes_cache_vtbl, 0, sizeof(fes_cache_vtbl));
        memset(fes_tls_entry.pad, 0, sizeof(fes_tls_entry.pad));
        fes_tls_entry.inst = NULL;
        memset(fes_dev_vtbl, 0, sizeof(fes_dev_vtbl));
        memset(event_vtbl, 0, sizeof(event_vtbl));
        memset(proc_unit_vtbl, 0, sizeof(proc_unit_vtbl));
        memset(cache_vtbl, 0, sizeof(cache_vtbl));
        memset(a4a_tls_entry.pad, 0, sizeof(a4a_tls_entry.pad));
        a4a_tls_entry.inst = NULL;
    }
};

MockVoiceEnv* g_mock_voice = NULL;

bool isIdriveVoiceTarget(const void* target) {
    return target == &g_mock_voice->speech_dummy || target == &g_mock_voice->a4a_dummy ||
           target == &g_mock_voice->a4a_dummy2;
}

void mockProcUnitRegister(void* unit,
                          void* target,
                          uintptr_t fn_ptr,
                          intptr_t adj,
                          unsigned group,
                          unsigned subtype) {
    if (g_mock_voice != NULL && !isIdriveVoiceTarget(target)) {
        CHECK(g_mock_voice->on_hmi_thread);
        CHECK(g_mock_voice->app_target == NULL);
        CHECK_EQ(static_cast<unsigned>(g_mock_voice->event_group), group);
        CHECK_EQ(0xFFFFU, subtype);
        CHECK(adj == 0);
        g_mock_voice->app_target = target;
        g_mock_voice->app_fn = fn_ptr;
        ++g_mock_voice->app_changes;
        return;
    }
    if (g_mock_voice != NULL) {
        VoiceCallRecord rec;
        rec.attach = true;
        rec.unit = unit;
        rec.target = target;
        rec.fn_ptr = fn_ptr;
        rec.adj = adj;
        rec.group = group;
        rec.subtype = subtype;
        g_mock_voice->calls.push_back(rec);
    }
}

void mockProcUnitUnregister(void* unit,
                            void* target,
                            uintptr_t fn_ptr,
                            intptr_t adj,
                            unsigned group,
                            unsigned subtype) {
    if (g_mock_voice != NULL && !isIdriveVoiceTarget(target)) {
        CHECK_EQ(g_mock_voice->app_target, target);
        CHECK(g_mock_voice->app_fn == fn_ptr);
        g_mock_voice->app_target = NULL;
        ++g_mock_voice->app_changes;
        return;
    }
    if (g_mock_voice != NULL) {
        VoiceCallRecord rec;
        rec.attach = false;
        rec.unit = unit;
        rec.target = target;
        rec.fn_ptr = fn_ptr;
        rec.adj = adj;
        rec.group = group;
        rec.subtype = subtype;
        g_mock_voice->calls.push_back(rec);
    }
}

void mockProcUnitWrongSlot(void*, void*, uintptr_t, intptr_t, unsigned, unsigned) {
    // Must never be called when vtable layout check rejects the slot.
    if (g_mock_voice != NULL) {
        VoiceCallRecord rec;
        rec.attach = false;
        rec.unit = NULL;
        rec.target = NULL;
        rec.fn_ptr = 0xdeadbeefU;
        rec.adj = 0;
        rec.group = 0U;
        rec.subtype = 0U;
        g_mock_voice->calls.push_back(rec);
    }
}

void* mockGetHmiProcUnit() {
    if (g_mock_voice == NULL) {
        return NULL;
    }
    ++g_mock_voice->get_proc_unit_calls;
    if (!g_mock_voice->on_hmi_thread || g_mock_voice->return_null_unit) {
        return NULL;
    }
    return &g_mock_voice->proc_unit_obj;
}

void* mockGetCacheEntry(void* cache) {
    // The thread that brings the driving mode has an entry here, so that a request is within reach.
    if (g_mock_voice != NULL && cache == &g_mock_voice->fes_cache_obj) {
        return &g_mock_voice->fes_tls_entry;
    }
    if (g_mock_voice == NULL || cache != &g_mock_voice->cache_obj) {
        return NULL;
    }
    if (!g_mock_voice->on_hmi_thread) {
        return NULL;
    }
    return &g_mock_voice->a4a_tls_entry;
}

void* mockCacheByName(const char* name) {
    if (g_mock_voice != NULL && name != NULL && strcmp(name, "IDevCarFES") == 0) {
        return g_mock_voice->fes_present ? &g_mock_voice->fes_cache_obj : NULL;
    }
    if (g_mock_voice == NULL || name == NULL || strcmp(name, "IDevA4AVoiceSession") != 0) {
        return NULL;
    }
    if (g_mock_voice->a4a_missing) {
        return NULL;
    }
    return &g_mock_voice->cache_obj;
}

void mockRequestA4A(void* entry) {
    if (g_mock_voice == NULL || entry != &g_mock_voice->a4a_tls_entry) {
        return;
    }
    // iDrive's request<T>() can wait on a semaphore and reach abort(): the app must never call it.
    ++g_mock_voice->a4a_req_calls;
}

/// As iDrive's request<IDevCarFES>() does when all goes well: it makes the device. Must never run.
void mockRequestFes(void* entry) {
    if (g_mock_voice == NULL || entry != &g_mock_voice->fes_tls_entry) {
        return;
    }
    ++g_mock_voice->fes_req_calls;
    g_mock_voice->fes_tls_entry.inst = &g_mock_voice->fes_dev_obj;
}

bool mockFesIsPopupAvailable(const void* dev) {
    if (g_mock_voice == NULL || dev != &g_mock_voice->fes_dev_obj) {
        return false;
    }
    ++g_mock_voice->fes_avail_calls;
    return g_mock_voice->fes_popup_on;
}

/// One wheel key as iDrive's dispatcher hands it to the app, on iDrive's own thread.
void wheelKeyEvent(MockVoiceEnv& venv, unsigned key, bool down, bool held, bool other_class = false) {
    if (venv.app_target == NULL) {
        return;
    }
    char event[0x40];
    memset(event, 0, sizeof(event));
    const void* const vptr = other_class ? &venv.event_vtbl[3] : &venv.event_vtbl[2];
    memcpy(event, &vptr, sizeof(vptr));
    const uint32_t key32 = key;
    memcpy(event + 0x18, &key32, sizeof(key32));
    event[0x1c] = down ? 1 : 0;
    event[0x24] = held ? 1 : 0;
    void (*handler)(void*, const void*) = NULL;
    memcpy(&handler, &venv.app_fn, sizeof(handler));
    venv.on_hmi_thread = true;
    handler(venv.app_target, event);
    venv.on_hmi_thread = false;
}

void voiceKeyPress(MockVoiceEnv& venv) {
    wheelKeyEvent(venv, 0x3aU, true, false);
}

void checkVoiceCalls(MockVoiceEnv& venv, bool attach) {
    REQUIRE(venv.calls.size() == static_cast<size_t>(2U));
    CHECK_EQ(attach, venv.calls[0].attach);
    CHECK_EQ(venv.speech_inst, venv.calls[0].target);
    CHECK_EQ(attach, venv.calls[1].attach);
    CHECK_EQ(venv.a4a_target_obj, venv.calls[1].target);
    for (size_t i = 0U; i < 2U; ++i) {
        CHECK(venv.calls[i].adj == 0);
        CHECK_EQ(static_cast<unsigned>(0x1cffU), venv.calls[i].group);
        CHECK_EQ(static_cast<unsigned>(0xFFFFU), venv.calls[i].subtype);
    }
    venv.calls.clear();
}

// iDrive's voice dialog: like iDrive's own, it only counts a short release of the voice key.
void mockSpeechOnMfl(void* self, const void* event) {
    const char* const e = static_cast<const char*>(event);
    uint32_t key = 0U;
    memcpy(&key, e + 0x18, sizeof(key));
    if (self == g_mock_voice->speech_inst && key == 0x3aU && e[0x1c] == 0 && e[0x24] == 0) {
        ++g_mock_voice->speech_starts;
    }
}
void mockA4AOnMfl() {}

void* mockResolveVoiceSym(const char* name) {
    if (g_mock_voice == NULL || name == NULL) {
        return NULL;
    }
    if (strcmp(name, "_Z14getHmiProcUnitv") == 0) {
        void* p = NULL;
        void* (*fn)() = &mockGetHmiProcUnit;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZN22CHmiMFLControllerEvent10EVENTGROUPE") == 0) {
        return &g_mock_voice->event_group;
    }
    if (strcmp(name, "_ZTV22CHmiMFLControllerEvent") == 0) {
        return g_mock_voice->missing_event_vtbl ? NULL : g_mock_voice->event_vtbl;
    }
    if (strcmp(name, "_ZN6Speech25CDevControllerInteraction20onMFLControllerEventEPK9CHmiEvent") == 0) {
        if (g_mock_voice->missing_speech_sym) {
            return NULL;
        }
        void* p = NULL;
        void (*fn)(void*, const void*) = &mockSpeechOnMfl;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZN16TDeviceSingletonIN6Speech25CDevControllerInteractionEE11s_pInstanceE") == 0) {
        return &g_mock_voice->speech_inst;
    }
    if (strcmp(name, "_ZN12CHmiProcUnit15doRegisterEventEPvM15CDelegateTargetFvPK9CHmiEventEtt") == 0) {
        if (g_mock_voice->missing_reg_sym) {
            return NULL;
        }
        void* p = NULL;
        void (*fn)(void*, void*, uintptr_t, intptr_t, unsigned, unsigned) = &mockProcUnitRegister;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZN12CHmiProcUnit17doUnregisterEventEPvM15CDelegateTargetFvPK9CHmiEventEtt") == 0) {
        void* p = NULL;
        void (*fn)(void*, void*, uintptr_t, intptr_t, unsigned, unsigned) = &mockProcUnitUnregister;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZN19CDevA4AVoiceSession10onMFLEventEPK9CHmiEvent") == 0) {
        if (g_mock_voice->a4a_missing) {
            return NULL;
        }
        void* p = NULL;
        void (*fn)() = &mockA4AOnMfl;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZN9hmiplugin28getInstanceCacheByIdentifierEPKc") == 0) {
        void* p = NULL;
        void* (*fn)(const char*) = &mockCacheByName;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZN9hmiplugin23CPluginInstanceCacheTLS7requestI19IDevA4AVoiceSessionEEvv") == 0) {
        void* p = NULL;
        void (*fn)(void*) = &mockRequestA4A;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZN9hmiplugin23CPluginInstanceCacheTLS7requestI10IDevCarFESEEvv") == 0) {
        void* p = NULL;
        void (*fn)(void*) = &mockRequestFes;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    if (strcmp(name, "_ZThn28_NK10CDevCarFES16isPopupAvailableEv") == 0) {
        if (!g_mock_voice->fes_present) {
            return NULL;
        }
        void* p = NULL;
        bool (*fn)(const void*) = &mockFesIsPopupAvailable;
        memcpy(&p, &fn, sizeof(p));
        return p;
    }
    return NULL;
}

void initMockVoiceEnv(MockVoiceEnv& venv) {
    void (*reg_fn)(void*, void*, uintptr_t, intptr_t, unsigned, unsigned) =
        venv.bad_vtbl_layout ? &mockProcUnitWrongSlot : &mockProcUnitRegister;
    void (*unreg_fn)(void*, void*, uintptr_t, intptr_t, unsigned, unsigned) =
        &mockProcUnitUnregister;
    memcpy(&venv.proc_unit_vtbl[9], &reg_fn, sizeof(reg_fn));
    memcpy(&venv.proc_unit_vtbl[10], &unreg_fn, sizeof(unreg_fn));
    venv.proc_unit_obj = venv.proc_unit_vtbl;

    void* (*get_entry)(void*) = &mockGetCacheEntry;
    memcpy(&venv.cache_vtbl[2], &get_entry, sizeof(get_entry));
    venv.cache_obj = venv.cache_vtbl;
    venv.a4a_tls_entry.inst = venv.a4a_null_initially ? NULL : venv.a4a_target_obj;

    memcpy(&venv.fes_cache_vtbl[2], &get_entry, sizeof(get_entry));
    venv.fes_cache_obj = venv.fes_cache_vtbl;
    bool (*avail_fn)(const void*) = &mockFesIsPopupAvailable;
    memcpy(&venv.fes_dev_vtbl[23], &avail_fn, sizeof(avail_fn));
    venv.fes_dev_obj = venv.fes_dev_vtbl;
}

std::string readAppLogText(const std::string& dir) {
    std::vector<uint8_t> bytes;
    if (plat::readFileBounded(dir + "/app.log", 262144U, bytes) != plat::kFileReadOk) {
        return std::string();
    }
    return std::string(reinterpret_cast<const char*>(&bytes[0]), bytes.size());
}

size_t countInAppLog(const std::string& dir, const char* what) {
    const std::string text = readAppLogText(dir);
    size_t n = 0U;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1U)) {
        ++n;
    }
    return n;
}

void writeDaemonState(const std::string& state_file, const char* state, int overlay) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%s %d %d\n", state, static_cast<int>(getpid()), overlay);
    REQUIRE(plat::writeFileAtomic(state_file, reinterpret_cast<const uint8_t*>(buf), strlen(buf)));
}
#endif

TEST_CASE(hmiVoiceListenersChangeOnlyInsideAVoiceKeyPress) {
#if !defined(_WIN32) && defined(__linux__)
    const std::string so_path = siblingBinaryPath("libEntryCarPlay.so");
    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    SetApiFn set_api = NULL;
    void* sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(sym != NULL);
    memcpy(&set_api, &sym, sizeof(set_api));
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);

    const std::string dir = makeTempDir("hmi_voice_listener");
    const std::string state_file = dir + "/state";
    const std::string version_file = dir + "/version";
    const char ver[] = "202207190806\n";
    REQUIRE(plat::writeFileAtomic(version_file, reinterpret_cast<const uint8_t*>(ver), strlen(ver)));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);

    MockVoiceEnv venv;
    initMockVoiceEnv(venv);
    g_mock_voice = &venv;

    plat::VoiceListenerTestApi vapi;
    vapi.version_file = version_file.c_str();
    vapi.resolve_sym = &mockResolveVoiceSym;
    plat::EntryCarPlayTestOptions opts;
    opts.voice_api = &vapi;
    set_api(&api, dir.c_str(), "test-voice-ctrl", state_file.c_str(), &opts);

    int dummy = 0;
    void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
    REQUIRE(app != NULL);
    void** vtbl = *reinterpret_cast<void***>(app);
    bool (*on_init_hook)(void*) = NULL;
    void (*on_finalize_hook)(void*) = NULL;
    memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
    memcpy(&on_finalize_hook, &vtbl[23], sizeof(on_finalize_hook));

    // Only onInit runs on iDrive's CHmiAppProcUnit thread; posted tasks and RHMI callbacks do not.
    venv.on_hmi_thread = true;
    REQUIRE(on_init_hook(app));
    venv.on_hmi_thread = false;

    CHECK_EQ(1, venv.get_proc_unit_calls);
    CHECK_EQ(0, venv.a4a_req_calls);
    CHECK(readAppLogText(dir).find("voice_key: ready") != std::string::npos);
    CHECK(readAppLogText(dir).find("listening=1") != std::string::npos);
    // iDrive makes its A4A session only after onInit: it is still found at the first press.
    venv.a4a_tls_entry.inst = venv.a4a_target_obj;

    REQUIRE(mock_env.posted_runnables.size() >= 2U);
    void* sub_run = mock_env.posted_runnables[0];
    void* status_run = mock_env.posted_runnables[1];
    invokeRunnableObj(sub_run);
    REQUIRE(mock_env.cds_count >= 7U);
    const plat::BmwActionDelegate* vis =
        mock_env.findState(plat::rhmi::kCarPlayState, plat::rhmi::kHandlerVisible);
    const plat::BmwActionDelegate* cp_focus =
        mock_env.findState(plat::rhmi::kCarPlayState, plat::rhmi::kHandlerFocus);
    REQUIRE(vis != NULL);
    REQUIRE(cp_focus != NULL);

    CHECK(venv.app_target != NULL);
    CHECK_EQ(1U, venv.app_changes);
    plat::BmwParcelStorage p_false;
    memset(&p_false, 0, sizeof(p_false));
    mockParcelCtorBool(&p_false, false);
    plat::BmwParcelStorage p_true;
    memset(&p_true, 0, sizeof(p_true));

    // 1. CarPlay on screen: nothing changes until the voice key is pressed, then once.
    writeDaemonState(state_file, "connected", 1);
    invokeRunnableObj(status_run);
    mockParcelCtorBool(&p_true, true);
    vis->stub(vis->object, p_true);
    mockParcelCtorBool(&p_true, true);
    cp_focus->stub(cp_focus->object, p_true);
    CHECK(venv.calls.empty());
    wheelKeyEvent(venv, 0x3bU, true, false);        // another key
    wheelKeyEvent(venv, 0x3aU, true, true);         // held
    wheelKeyEvent(venv, 0x3aU, false, false);       // released
    wheelKeyEvent(venv, 0x3aU, true, false, true);  // another kind of event
    CHECK(venv.calls.empty());
    voiceKeyPress(venv);
    checkVoiceCalls(venv, false);
    wheelKeyEvent(venv, 0x3aU, false, false);
    CHECK_EQ(0, venv.speech_starts);  // a short press is Siri's alone
    voiceKeyPress(venv);
    CHECK(venv.calls.empty());
    // A long press starts BMW's assistant while the key is still held, once per press (#32).
    wheelKeyEvent(venv, 0x3bU, true, true);  // another key
    CHECK_EQ(0, venv.speech_starts);
    wheelKeyEvent(venv, 0x3aU, true, true);
    CHECK_EQ(1, venv.speech_starts);
    wheelKeyEvent(venv, 0x3aU, true, true);
    wheelKeyEvent(venv, 0x3aU, false, true);
    CHECK_EQ(1, venv.speech_starts);
    // Software that does not say "held" gets it at the release, as before.
    voiceKeyPress(venv);
    wheelKeyEvent(venv, 0x3aU, false, true);
    CHECK_EQ(2, venv.speech_starts);
    CHECK(venv.calls.empty());
    // Not with an object that iDrive has replaced or removed since.
    void* const speech_was = venv.speech_inst;
    venv.speech_inst = NULL;
    voiceKeyPress(venv);
    wheelKeyEvent(venv, 0x3aU, true, true);
    wheelKeyEvent(venv, 0x3aU, false, true);
    venv.speech_inst = speech_was;
    CHECK_EQ(2, venv.speech_starts);

    // 2. A driving mode change with its popup leaves iDrive's listeners alone (2026-12-23 restart).
    sendCds(mock_env, 6, "{\"mode\":3}");  // baseline
    sendCds(mock_env, 6, "{\"mode\":4}");
    sendCds(mock_env, 2, "{\"visibleContext\":1695}");
    cp_focus->stub(cp_focus->object, p_false);
    mockParcelCtorBool(&p_false, false);
    invokeRunnableObj(status_run);
    sendCds(mock_env, 6, "{\"mode\":3}");  // a second press of the switch
    invokeRunnableObj(status_run);
    CHECK(venv.calls.empty());
    CHECK(readAppLogText(dir).find("drive mode 3 -> 4") != std::string::npos);
    sendCds(mock_env, 2, "{\"visibleContext\":50004}");
    mockParcelCtorBool(&p_true, true);
    cp_focus->stub(cp_focus->object, p_true);
    invokeRunnableObj(status_run);
    CHECK(venv.calls.empty());

    // 3. Every way off the screen: given back at the next press, not before; then set aside again.
    for (int way = 0; way < 5; ++way) {
        if (way == 0) {
            vis->stub(vis->object, p_false);
        } else if (way == 1) {
            sendCds(mock_env, 0, "{\"gear\":2}");
            sendCds(mock_env, 0, "{\"gear\":null}");  // unreadable: still in reverse
            invokeRunnableObj(status_run);
        } else if (way == 2) {
            // The parking log is only written with "Keep logs" on.
            CHECK(readAppLogText(dir).find("sensors: ") == std::string::npos);
            const uint8_t one = '1';
            REQUIRE(plat::writeFileAtomic(dir + "/keep_logs", &one, 1U));
            invokeRunnableObj(status_run);
            sendCds(mock_env, 1, "{\"PDCStatus\":1}");
            CHECK(readAppLogText(dir).find("sensors: park assist 1, gear 5, screen -1000, CarPlay "
                                           "connected, on screen 1, ") != std::string::npos);
            sendCds(mock_env, 1, "{\"PDCStatus\":null}");  // unreadable: still on
            invokeRunnableObj(status_run);
        } else {
            writeDaemonState(state_file, way == 3 ? "connected" : "idle", 0);
            invokeRunnableObj(status_run);
        }
        CHECK(venv.calls.empty());
        voiceKeyPress(venv);
        checkVoiceCalls(venv, true);
        wheelKeyEvent(venv, 0x3aU, false, true);  // not over CarPlay: iDrive gets the key itself
        CHECK_EQ(2, venv.speech_starts);

        if (way == 0) {
            mockParcelCtorBool(&p_true, true);
            vis->stub(vis->object, p_true);
        } else if (way == 1) {  // out of reverse through park assist, as on the road
            sendCds(mock_env, 1, "{\"PDCStatus\":1}");
            sendCds(mock_env, 0, "{\"gear\":5}");
            sendCds(mock_env, 1, "{\"PDCStatus\":2}");
        } else if (way == 2) {
            sendCds(mock_env, 1, "{\"PDCStatus\":2}");
        } else {
            writeDaemonState(state_file, "connected", 1);
        }
        invokeRunnableObj(status_run);
        CHECK(venv.calls.empty());
        voiceKeyPress(venv);
        checkVoiceCalls(venv, false);
    }

    // 4. iDrive replaced its speech object: the old one is not registered again.
    writeDaemonState(state_file, "connected", 0);
    invokeRunnableObj(status_run);
    venv.speech_inst = NULL;
    voiceKeyPress(venv);
    REQUIRE(venv.calls.size() == static_cast<size_t>(1U));
    CHECK(venv.calls[0].attach);
    CHECK_EQ(venv.a4a_target_obj, venv.calls[0].target);
    venv.calls.clear();
    venv.speech_inst = &venv.speech_dummy;
    writeDaemonState(state_file, "connected", 1);
    invokeRunnableObj(status_run);
    voiceKeyPress(venv);
    checkVoiceCalls(venv, false);

    // 4b. iDrive replaced its A4A session while it was set aside: the old one is not registered again,
    // and the new one is set aside at the next press on CarPlay.
    writeDaemonState(state_file, "connected", 0);
    invokeRunnableObj(status_run);
    venv.a4a_target_obj = &venv.a4a_dummy2;
    venv.a4a_tls_entry.inst = venv.a4a_target_obj;
    voiceKeyPress(venv);
    REQUIRE(venv.calls.size() == static_cast<size_t>(1U));
    CHECK(venv.calls[0].attach);
    CHECK_EQ(venv.speech_inst, venv.calls[0].target);
    venv.calls.clear();
    voiceKeyPress(venv);
    CHECK(venv.calls.empty());
    writeDaemonState(state_file, "connected", 1);
    invokeRunnableObj(status_run);
    voiceKeyPress(venv);
    checkVoiceCalls(venv, false);

    // 4c. The A4A session is gone when the listeners are given back: nothing is registered for it.
    writeDaemonState(state_file, "connected", 0);
    invokeRunnableObj(status_run);
    venv.a4a_tls_entry.inst = NULL;
    voiceKeyPress(venv);
    REQUIRE(venv.calls.size() == static_cast<size_t>(1U));
    CHECK(venv.calls[0].attach);
    CHECK_EQ(venv.speech_inst, venv.calls[0].target);
    venv.calls.clear();
    venv.a4a_tls_entry.inst = venv.a4a_target_obj;
    voiceKeyPress(venv);
    CHECK(venv.calls.empty());
    writeDaemonState(state_file, "connected", 1);
    invokeRunnableObj(status_run);
    voiceKeyPress(venv);
    checkVoiceCalls(venv, false);

    // 4d. The parking log runs in iDrive's callbacks: a carplayd that does not answer must not hold
    // them up. No state file, and a control socket that takes the question and stays silent.
    const int silent = socket(AF_UNIX, SOCK_DGRAM, 0);
    REQUIRE(silent >= 0);
    struct sockaddr_un control;
    memset(&control, 0, sizeof(control));
    control.sun_family = AF_UNIX;
    const char control_name[] = "test-voice-ctrl";
    memcpy(control.sun_path + 1, control_name, sizeof(control_name) - 1U);
    REQUIRE(bind(silent, reinterpret_cast<struct sockaddr*>(&control),
                 static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) +
                                        sizeof(control_name))) == 0);
    REQUIRE(unlink(state_file.c_str()) == 0);
    const size_t noted = countInAppLog(dir, "sensors: ");
    const int64_t before_ms = plat::monotonicMillis();
    sendCds(mock_env, 1, "{\"PDCStatus\":1}");
    sendCds(mock_env, 1, "{\"PDCStatus\":2}");
    sendCds(mock_env, 1, "{\"PDCStatus\":1}");
    sendCds(mock_env, 1, "{\"PDCStatus\":2}");
    CHECK(plat::monotonicMillis() - before_ms < 400);  // each question would take 200 ms
    CHECK_EQ(noted + 4U, countInAppLog(dir, "sensors: "));
    close(silent);
    writeDaemonState(state_file, "connected", 1);
    invokeRunnableObj(status_run);

    // Keep logs switched off in the menu: no line from then on, not only from the next poll on.
    writeDaemonState(state_file, "connected", 0);
    invokeRunnableObj(status_run);
    const size_t before_off = countInAppLog(dir, "sensors: ");
    REQUIRE(mock_env.invokeAction(plat::rhmi::kActKeepLogs));
    CHECK(!plat::pathExists(dir + "/keep_logs"));
    sendCds(mock_env, 1, "{\"PDCStatus\":1}");
    sendCds(mock_env, 1, "{\"PDCStatus\":2}");
    CHECK_EQ(before_off, countInAppLog(dir, "sensors: "));
    REQUIRE(mock_env.invokeAction(plat::rhmi::kActKeepLogs));
    writeDaemonState(state_file, "no_such_state", 1);
    invokeRunnableObj(status_run);
    sendCds(mock_env, 1, "{\"PDCStatus\":1}");
    CHECK(readAppLogText(dir).find("CarPlay other, on screen 1, ") != std::string::npos);
    sendCds(mock_env, 1, "{\"PDCStatus\":2}");
    writeDaemonState(state_file, "connected", 1);
    invokeRunnableObj(status_run);

    // The log has an end.
    for (int i = 0; i < 150; ++i) {
        sendCds(mock_env, 1, "{\"PDCStatus\":1}");
        sendCds(mock_env, 1, "{\"PDCStatus\":2}");
    }
    CHECK_EQ(200U, countInAppLog(dir, "sensors: "));
    CHECK_EQ(1U, countInAppLog(dir, "UTC (further changes are not logged)"));

    // The sensor view opens, our menu comes without a screen number of its own, the view opens again:
    // the second 692 is news.
    const plat::BmwActionDelegate* menu_focus =
        mock_env.findState(plat::rhmi::kMenuState, plat::rhmi::kHandlerFocus);
    REQUIRE(menu_focus != NULL);
    const size_t views = countInAppLog(dir, "\"visibleContext\":692");
    sendCds(mock_env, 2, "{\"visibleContext\":692}");
    mockParcelCtorBool(&p_true, true);
    menu_focus->stub(menu_focus->object, p_true);
    sendCds(mock_env, 2, "{\"visibleContext\":692}");
    CHECK_EQ(views + 2U, countInAppLog(dir, "\"visibleContext\":692"));
    sendCds(mock_env, 2, "{\"visibleContext\":692}");  // the same view, repeated
    CHECK_EQ(views + 2U, countInAppLog(dir, "\"visibleContext\":692"));
    mockParcelCtorBool(&p_true, true);
    cp_focus->stub(cp_focus->object, p_true);
    invokeRunnableObj(status_run);

    // 5. appOnFinalize takes the app's own listener off and gives both back; a late poll does nothing.
    venv.on_hmi_thread = true;
    on_finalize_hook(app);
    venv.on_hmi_thread = false;
    checkVoiceCalls(venv, true);
    CHECK(venv.app_target == NULL);
    invokeRunnableObj(status_run);
    info->destroy(app);
    CHECK(venv.calls.empty());
    CHECK_EQ(2U, venv.app_changes);

    // 6. destroyApp without appOnFinalize does the same, and iDrive can make the app again. The
    // second time it is torn down on a thread whose instance cache has no A4A entry: the session
    // cannot be checked there, so it is not registered again. The speech listener, a plain
    // singleton, is.
    for (int round = 0; round < 2; ++round) {
        mock_env.posted_runnables.clear();
        venv.get_proc_unit_calls = 0;
        void* again = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(again != NULL);
        void** again_vtbl = *reinterpret_cast<void***>(again);
        memcpy(&on_init_hook, &again_vtbl[22], sizeof(on_init_hook));
        venv.on_hmi_thread = true;
        REQUIRE(on_init_hook(again));
        venv.on_hmi_thread = false;
        CHECK_EQ(1, venv.get_proc_unit_calls);
        CHECK(venv.app_target != NULL);
        REQUIRE(mock_env.posted_runnables.size() >= 2U);
        invokeRunnableObj(mock_env.posted_runnables[1]);
        voiceKeyPress(venv);
        checkVoiceCalls(venv, false);
        venv.on_hmi_thread = round == 0;
        info->destroy(again);
        venv.on_hmi_thread = false;
        if (round == 0) {
            checkVoiceCalls(venv, true);
        } else {
            REQUIRE(venv.calls.size() == static_cast<size_t>(1U));
            CHECK(venv.calls[0].attach);
            CHECK_EQ(venv.speech_inst, venv.calls[0].target);
            venv.calls.clear();
        }
        CHECK(venv.app_target == NULL);
    }
    CHECK_EQ(0, venv.a4a_req_calls);

    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_voice = NULL;
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

TEST_CASE(driveModePopupReadNeverAsksIdriveForTheDevice) {
#if !defined(_WIN32) && defined(__linux__)
    const std::string so_path = siblingBinaryPath("libEntryCarPlay.so");
    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    SetApiFn set_api = NULL;
    void* sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(sym != NULL);
    memcpy(&set_api, &sym, sizeof(set_api));
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);

    const std::string dir = makeTempDir("hmi_drive_mode_popup");
    const std::string state_file = dir + "/state";
    const std::string version_file = dir + "/version";
    const char ver[] = "202207190806\n";
    REQUIRE(plat::writeFileAtomic(version_file, reinterpret_cast<const uint8_t*>(ver), strlen(ver)));

    MockBmwEnv mock_env;
    g_mock_bmw = &mock_env;
    plat::BmwFrameworkApi api;
    initMockFrameworkApi(api, mock_env);

    MockVoiceEnv venv;
    venv.fes_present = true;
    initMockVoiceEnv(venv);
    g_mock_voice = &venv;

    plat::VoiceListenerTestApi vapi;
    vapi.version_file = version_file.c_str();
    vapi.resolve_sym = &mockResolveVoiceSym;
    plat::EntryCarPlayTestOptions opts;
    opts.voice_api = &vapi;
    set_api(&api, dir.c_str(), "test-drive-popup", state_file.c_str(), &opts);

    int dummy = 0;
    void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
    REQUIRE(app != NULL);
    void** vtbl = *reinterpret_cast<void***>(app);
    bool (*on_init_hook)(void*) = NULL;
    memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
    venv.on_hmi_thread = true;
    REQUIRE(on_init_hook(app));
    venv.on_hmi_thread = false;
    REQUIRE(mock_env.posted_runnables.size() >= 2U);
    invokeRunnableObj(mock_env.posted_runnables[0]);
    REQUIRE(mock_env.cds_count >= 7U);

    // 1. iDrive has not made the device: the app does not ask for it and reads nothing.
    sendCds(mock_env, 6, "{\"mode\":3}");  // baseline
    sendCds(mock_env, 6, "{\"mode\":4}");
    CHECK_EQ(0, venv.fes_req_calls);
    CHECK_EQ(0, venv.fes_avail_calls);
    CHECK(venv.fes_tls_entry.inst == NULL);
    std::string log = readAppLogText(dir);
    CHECK_EQ(static_cast<size_t>(1U), countText(log, "drive mode popup: setting=-1 forced=-1"));
    // What a crash is read by: the change is logged before the read, its result after.
    const size_t change_at = log.find("drive mode 3 -> 4");
    const size_t read_at = log.find("drive mode popup: setting=-1 forced=-1");
    REQUIRE(change_at != std::string::npos);
    REQUIRE(read_at != std::string::npos);
    CHECK(change_at < read_at);
    // Not known whether a popup comes (#92): CarPlay makes room only once it is there.
    const char* const room = "CarPlay makes room for iDrive's popup";
    CHECK_EQ(static_cast<size_t>(0U), countText(log, room));
    sendCds(mock_env, 2, "{\"visibleContext\":1695}");
    CHECK_EQ(static_cast<size_t>(1U), countText(readAppLogText(dir), room));
    // The popup is still open for the next press of the switch, and gone later.
    sendCds(mock_env, 6, "{\"mode\":5}");
    CHECK_EQ(static_cast<size_t>(2U), countText(readAppLogText(dir), room));
    sendCds(mock_env, 2, "{\"visibleContext\":50002}");
    sendCds(mock_env, 6, "{\"mode\":4}");
    CHECK_EQ(static_cast<size_t>(2U), countText(readAppLogText(dir), room));

    // 2. iDrive made the device itself: the setting is read from it.
    venv.fes_tls_entry.inst = &venv.fes_dev_obj;
    sendCds(mock_env, 6, "{\"mode\":5}");
    CHECK_EQ(1, venv.fes_avail_calls);
    venv.fes_popup_on = true;
    sendCds(mock_env, 6, "{\"mode\":4}");
    CHECK_EQ(2, venv.fes_avail_calls);
    log = readAppLogText(dir);
    CHECK_EQ(static_cast<size_t>(1U), countText(log, "drive mode popup: setting=0 forced=-1"));
    CHECK_EQ(static_cast<size_t>(1U), countText(log, "drive mode popup: setting=1 forced=-1"));

    // 3. Another firmware's device, with something else in that slot: left alone.
    venv.fes_dev_vtbl[23] = NULL;
    sendCds(mock_env, 6, "{\"mode\":5}");
    CHECK_EQ(2, venv.fes_avail_calls);
    CHECK_EQ(static_cast<size_t>(4U),
             countText(readAppLogText(dir), "drive mode popup: setting=-1 forced=-1"));
    CHECK_EQ(0, venv.fes_req_calls);

    info->destroy(app);
    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_voice = NULL;
    g_mock_bmw = NULL;
    dlclose(handle);
    removeTempDir(dir);
#endif
}

TEST_CASE(hmiVoiceListenerLogsEachFailurePathOnce) {
#if !defined(_WIN32) && defined(__linux__)
    const std::string so_path = siblingBinaryPath("libEntryCarPlay.so");
    void* handle = dlopen(so_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    REQUIRE(handle != NULL);
    SetApiFn set_api = NULL;
    void* sym = dlsym(handle, "entryCarPlaySetFrameworkApiForTest");
    REQUIRE(sym != NULL);
    memcpy(&set_api, &sym, sizeof(set_api));
    const EntryPluginAppInfo* info =
        reinterpret_cast<const EntryPluginAppInfo*>(dlsym(handle, "pluginAppInfo"));
    REQUIRE(info != NULL);

    // Subcase A: missing required symbols -> logged once with names, not repeated.
    {
        const std::string dir = makeTempDir("hmi_voice_fail_sym");
        const std::string state_file = dir + "/state";
        const std::string ver_file = dir + "/version";
        const char ver[] = "202207190806\n";
        REQUIRE(plat::writeFileAtomic(ver_file, reinterpret_cast<const uint8_t*>(ver), strlen(ver)));

        MockBmwEnv mock_env;
        g_mock_bmw = &mock_env;
        plat::BmwFrameworkApi api;
        initMockFrameworkApi(api, mock_env);
        MockVoiceEnv venv;
        venv.missing_speech_sym = true;
        venv.missing_reg_sym = true;
        venv.missing_event_vtbl = true;
        initMockVoiceEnv(venv);
        g_mock_voice = &venv;

        plat::VoiceListenerTestApi vapi;
        vapi.version_file = ver_file.c_str();
        vapi.resolve_sym = &mockResolveVoiceSym;
        plat::EntryCarPlayTestOptions opts;
        opts.voice_api = &vapi;
        set_api(&api, dir.c_str(), "test-voice-fsym", state_file.c_str(), &opts);

        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        venv.on_hmi_thread = true;
        REQUIRE(on_init_hook(app));
        venv.on_hmi_thread = false;

        writeDaemonState(state_file, "connected", 0);
        invokeRunnableObj(mock_env.posted_runnables[1]);
        invokeRunnableObj(mock_env.posted_runnables[1]);

        const std::string log = readAppLogText(dir);
        CHECK_EQ(static_cast<size_t>(1U), countText(log, "voice_key: unavailable; missing symbols:"));
        CHECK(log.find("Speech::CDevControllerInteraction::onMFLControllerEvent") != std::string::npos);
        CHECK(log.find("CHmiProcUnit::doRegisterEvent") != std::string::npos);
        CHECK(log.find("CHmiMFLControllerEvent vtable") != std::string::npos);
        CHECK(venv.calls.empty());
        CHECK_EQ(0U, venv.app_changes);
        info->destroy(app);
        removeTempDir(dir);
    }

    // Subcase B: getHmiProcUnit() returns NULL -> logged once, not repeated.
    {
        const std::string dir = makeTempDir("hmi_voice_fail_null");
        const std::string state_file = dir + "/state";
        const std::string ver_file = dir + "/version";
        const char ver[] = "202207190806\n";
        REQUIRE(plat::writeFileAtomic(ver_file, reinterpret_cast<const uint8_t*>(ver), strlen(ver)));

        MockBmwEnv mock_env;
        g_mock_bmw = &mock_env;
        plat::BmwFrameworkApi api;
        initMockFrameworkApi(api, mock_env);
        MockVoiceEnv venv;
        venv.return_null_unit = true;
        initMockVoiceEnv(venv);
        g_mock_voice = &venv;

        plat::VoiceListenerTestApi vapi;
        vapi.version_file = ver_file.c_str();
        vapi.resolve_sym = &mockResolveVoiceSym;
        plat::EntryCarPlayTestOptions opts;
        opts.voice_api = &vapi;
        set_api(&api, dir.c_str(), "test-voice-fnull", state_file.c_str(), &opts);

        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        venv.on_hmi_thread = true;
        REQUIRE(on_init_hook(app));
        venv.on_hmi_thread = false;

        writeDaemonState(state_file, "connected", 0);
        invokeRunnableObj(mock_env.posted_runnables[1]);
        invokeRunnableObj(mock_env.posted_runnables[1]);

        const std::string log = readAppLogText(dir);
        CHECK_EQ(static_cast<size_t>(1U),
                 countText(log, "voice_key: unavailable; getHmiProcUnit() returned null"));
        CHECK(venv.calls.empty());
        info->destroy(app);
        removeTempDir(dir);
    }

    // Subcase C: vtable mismatch -> refuses safely, never calls slot, logged once.
    {
        const std::string dir = makeTempDir("hmi_voice_fail_vtbl");
        const std::string state_file = dir + "/state";
        const std::string ver_file = dir + "/version";
        const char ver[] = "202207190806\n";
        REQUIRE(plat::writeFileAtomic(ver_file, reinterpret_cast<const uint8_t*>(ver), strlen(ver)));

        MockBmwEnv mock_env;
        g_mock_bmw = &mock_env;
        plat::BmwFrameworkApi api;
        initMockFrameworkApi(api, mock_env);
        MockVoiceEnv venv;
        venv.bad_vtbl_layout = true;
        initMockVoiceEnv(venv);
        g_mock_voice = &venv;

        plat::VoiceListenerTestApi vapi;
        vapi.version_file = ver_file.c_str();
        vapi.resolve_sym = &mockResolveVoiceSym;
        plat::EntryCarPlayTestOptions opts;
        opts.voice_api = &vapi;
        set_api(&api, dir.c_str(), "test-voice-fvtbl", state_file.c_str(), &opts);

        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        venv.on_hmi_thread = true;
        REQUIRE(on_init_hook(app));
        venv.on_hmi_thread = false;

        writeDaemonState(state_file, "connected", 0);
        invokeRunnableObj(mock_env.posted_runnables[1]);

        const std::string log = readAppLogText(dir);
        CHECK_EQ(static_cast<size_t>(1U),
                 countText(log, "voice_key: unavailable; proc unit vtable layout mismatch"));
        CHECK(venv.calls.empty());
        info->destroy(app);
        removeTempDir(dir);
    }

    // Subcase D: speech singleton NULL initially -> logged once across presses, then works when non-NULL;
    // also a4a missing -> logged in ready line, does not block speech.
    {
        const std::string dir = makeTempDir("hmi_voice_null_inst");
        const std::string state_file = dir + "/state";
        const std::string ver_file = dir + "/version";
        const char ver[] = "202207190806\n";
        REQUIRE(plat::writeFileAtomic(ver_file, reinterpret_cast<const uint8_t*>(ver), strlen(ver)));

        MockBmwEnv mock_env;
        g_mock_bmw = &mock_env;
        plat::BmwFrameworkApi api;
        initMockFrameworkApi(api, mock_env);
        MockVoiceEnv venv;
        venv.speech_inst = NULL;
        venv.a4a_missing = true;
        initMockVoiceEnv(venv);
        g_mock_voice = &venv;

        plat::VoiceListenerTestApi vapi;
        vapi.version_file = ver_file.c_str();
        vapi.resolve_sym = &mockResolveVoiceSym;
        plat::EntryCarPlayTestOptions opts;
        opts.voice_api = &vapi;
        set_api(&api, dir.c_str(), "test-voice-ninst", state_file.c_str(), &opts);

        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        venv.on_hmi_thread = true;
        REQUIRE(on_init_hook(app));
        venv.on_hmi_thread = false;

        writeDaemonState(state_file, "connected", 1);
        invokeRunnableObj(mock_env.posted_runnables[1]);
        voiceKeyPress(venv);
        voiceKeyPress(venv);
        CHECK(venv.calls.empty());
        const std::string log = readAppLogText(dir);
        CHECK_EQ(static_cast<size_t>(1U),
                 countText(log, "voice_key: Speech::CDevControllerInteraction singleton is null"));
        CHECK(log.find("missing CDevA4AVoiceSession::onMFLEvent") != std::string::npos);

        // Once singleton appears, speech detaches cleanly.
        venv.speech_inst = &venv.speech_dummy;
        voiceKeyPress(venv);
        REQUIRE(venv.calls.size() == static_cast<size_t>(1U));
        CHECK(!venv.calls[0].attach);
        CHECK_EQ(venv.speech_inst, venv.calls[0].target);
        info->destroy(app);
        removeTempDir(dir);
    }

    // Subcase E: 2018 firmware -> works too; voice_key_off leaves the key to iDrive.
    {
        const std::string dir = makeTempDir("hmi_voice_pre2019");
        const std::string state_file = dir + "/state";
        const std::string ver_file = dir + "/version";
        const char ver[] = "201811150004\n";
        REQUIRE(plat::writeFileAtomic(ver_file, reinterpret_cast<const uint8_t*>(ver), strlen(ver)));

        MockBmwEnv mock_env;
        g_mock_bmw = &mock_env;
        plat::BmwFrameworkApi api;
        initMockFrameworkApi(api, mock_env);
        MockVoiceEnv venv;
        initMockVoiceEnv(venv);
        g_mock_voice = &venv;

        plat::VoiceListenerTestApi vapi;
        vapi.version_file = ver_file.c_str();
        vapi.resolve_sym = &mockResolveVoiceSym;
        plat::EntryCarPlayTestOptions opts;
        opts.voice_api = &vapi;
        set_api(&api, dir.c_str(), "test-voice-pre19", state_file.c_str(), &opts);

        REQUIRE(plat::writeFileAtomic(dir + "/voice_key_off", NULL, 0U));
        int dummy = 0;
        void* app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        void** vtbl = *reinterpret_cast<void***>(app);
        bool (*on_init_hook)(void*) = NULL;
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        venv.on_hmi_thread = true;
        REQUIRE(on_init_hook(app));
        venv.on_hmi_thread = false;

        CHECK_EQ(0, venv.get_proc_unit_calls);
        CHECK_EQ(static_cast<size_t>(1U),
                 countText(readAppLogText(dir), "voice_key: switched off by hand (voice_key_off)"));
        info->destroy(app);

        // #32: without that file it runs on software of 2018 as well.
        REQUIRE(remove((dir + "/voice_key_off").c_str()) == 0);
        mock_env.posted_runnables.clear();
        app = info->create(&dummy, "EntryCarPlay", &dummy, &dummy);
        REQUIRE(app != NULL);
        vtbl = *reinterpret_cast<void***>(app);
        memcpy(&on_init_hook, &vtbl[22], sizeof(on_init_hook));
        venv.on_hmi_thread = true;
        REQUIRE(on_init_hook(app));
        venv.on_hmi_thread = false;
        CHECK_EQ(1, venv.get_proc_unit_calls);
        CHECK(readAppLogText(dir).find("voice_key: ready") != std::string::npos);
        writeDaemonState(state_file, "connected", 1);
        REQUIRE(mock_env.posted_runnables.size() >= 2U);
        invokeRunnableObj(mock_env.posted_runnables[1]);
        venv.a4a_tls_entry.inst = venv.a4a_target_obj;
        voiceKeyPress(venv);
        checkVoiceCalls(venv, false);
        info->destroy(app);
        removeTempDir(dir);
    }

    set_api(NULL, NULL, NULL, NULL, NULL);
    g_mock_voice = NULL;
    g_mock_bmw = NULL;
    dlclose(handle);
#endif
}

}  // namespace

TEST_CASE(schedPolicyNeverRealtime) {
    // carplayd must never run SCHED_FIFO/RR (visit 5 RT throttling); the host test runner is
    // SCHED_OTHER, so normalization is a no-op that still reports the policy.
    const plat::SchedPolicyReport r = plat::normalizeProcessScheduling();
#ifdef __linux__
    CHECK(r.policy >= 0);
    CHECK(!plat::isRealtimeSchedPolicy(r.policy));
    CHECK(!r.reset_attempted);
    CHECK(plat::isRealtimeSchedPolicy(SCHED_FIFO));
    CHECK(plat::isRealtimeSchedPolicy(SCHED_RR));
    CHECK(!plat::isRealtimeSchedPolicy(SCHED_OTHER));
    CHECK_EQ(std::string("SCHED_FIFO"), std::string(plat::schedPolicyName(SCHED_FIFO)));
#endif
    const std::string text = plat::formatSchedPolicyReport(r);
    CHECK(text.find("inherited ") == 0U);
    plat::SchedPolicyReport fake;
    fake.policy = 1;
    fake.was_realtime = true;
    fake.reset_attempted = true;
    fake.reset_ok = true;
    CHECK(plat::formatSchedPolicyReport(fake).find("reset to SCHED_OTHER") != std::string::npos);
}

TEST_CASE(idriveDoesNotGetTheKeysThatOpenCarPlayApps) {
    const unsigned carplay[] = {4U, 5U, 15U, 7U, 17U};
    for (size_t i = 0; i < 5U; ++i) {
        CHECK(plat::opensCarPlayApp(carplay[i], false));
        CHECK(plat::opensCarPlayApp(carplay[i], true));
    }
    CHECK(plat::opensCarPlayApp(6U, false));  // COM
    CHECK(!plat::opensCarPlayApp(6U, true));  // iDrive's phone page during a Bluetooth call
    const unsigned idrive[] = {0U, 1U, 2U, 3U, 11U};  // among them MENU, BACK, OPTION, tilt left
    for (size_t i = 0; i < 5U; ++i) {
        CHECK(!plat::opensCarPlayApp(idrive[i], false));
    }
    // A key iDrive never got does not hold back its next page; MEDIA's popup and a tilt still do.
    CHECK(plat::noteIsForNothing("appkey NAV\n", true));
    CHECK(plat::noteIsForNothing("appkey BACK\n", true));
    CHECK(!plat::noteIsForNothing("appkey MEDIA\n", true));
    CHECK(!plat::noteIsForNothing("appkey TILT_LEFT\n", true));
    CHECK(!plat::noteIsForNothing("appkey NAV\n", false));
    CHECK(!plat::noteIsForNothing("", true));
}

int main(int argc, char** argv) {
    if (argc > 0 && argv != NULL && argv[0] != NULL) {
        g_argv0_exe = argv[0];
    }
#ifndef _WIN32
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--service") == 0) {
            // Mock hung service / supervisor spawned by launchDaemonProcess(): ignores SIGTERM.
            signal(SIGTERM, SIG_IGN);
            printf("MOCK_SERVICE_PID=%d\n", static_cast<int>(getpid()));
            fflush(stdout);
            for (int tick = 0; tick < 300; ++tick) {
                sleepMs(100);
            }
            return 0;
        }
        if (strcmp(argv[i], "--mock-hang") == 0) {
            for (int tick = 0; tick < 300; ++tick) {
                sleepMs(100);
            }
            return 0;
        }
    }
#endif
    return test_support::runAll("test_carplay_daemon");
}
