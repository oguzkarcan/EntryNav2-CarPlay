// alpha.9: vMOST ConnectionMaster audio routes (0x315 / 0x31A): payload encoding, reply matching,
// the in-process exchange against a fake libvmostclient, the `--audio-route` helper entry point,
// the subprocess runner's exit-code mapping and the ordered, cancellable route manager.

#include "carplay/platform/audio_route.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/thread.hpp"
#include "carplay/platform/udp.hpp"
#include "carplay/platform/vmost_client.hpp"
#include "test_support.hpp"

#include <stdio.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <string>
#include <vector>

namespace plat = carplay::platform;

namespace {

void sleepMillis(int ms) {
    plat::PollSet ps;
    ps.wait(NULL, 0, ms);
}

plat::VmostMsgView view(uint8_t fblock, uint8_t inst, uint16_t fkt, uint32_t op, const uint8_t* data,
                        uint16_t len) {
    plat::VmostMsgView v;
    v.addr = 0x0100U;
    v.fblock = fblock;
    v.inst = inst;
    v.fkt = fkt;
    v.op = op;
    v.len = len;
    v.data = data;
    return v;
}

// ---- Fake libvmostclient (VmostApi override) ----

struct FakeReply {
    uint8_t fblock;
    uint8_t inst;
    uint16_t fkt;
    uint32_t op;
    bool echo_handle;  // payload = handle of the sent request (else 0xBEEF)
    std::vector<uint8_t> tail;  // bytes after the handle (ErrorCode + ErrorInfo for errors)
};

struct FakeVmost {
    plat::VmostCallback cb;
    void* user;
    int connect_rc;
    int register_rc;
    int send_rc;
    int fd_pipe[2];
    unsigned connects;
    unsigned registers;
    unsigned deregisters;
    unsigned disconnects;
    std::vector<uint8_t> sent_header;  // fblock, inst, fkt lo/hi, op lo, len lo
    std::vector<uint8_t> sent_payload;
    uint16_t sent_fkt;
    uint32_t sent_op;
    uint16_t sent_addr;
    uint16_t sent_handle;
    std::vector<FakeReply> replies;  // delivered one per processMessages() after send
    size_t next_reply;

    void reset() {
        cb = NULL;
        user = NULL;
        connect_rc = 0;
        register_rc = 0;
        send_rc = 0;
        connects = registers = deregisters = disconnects = 0U;
        sent_header.clear();
        sent_payload.clear();
        sent_fkt = 0U;
        sent_op = 0U;
        sent_addr = 0U;
        sent_handle = 0U;
        replies.clear();
        next_reply = 0U;
    }
};

FakeVmost g_fake;

int fakeConnect(plat::VmostCallback cb, void* user, int /*flags*/) {
    ++g_fake.connects;
    g_fake.cb = cb;
    g_fake.user = user;
    return g_fake.connect_rc;
}
int fakeRegister(uint8_t fblock, uint8_t inst) {
    ++g_fake.registers;
    return (fblock == 0x03U && inst == 0x00U) ? g_fake.register_rc : -1;
}
int fakeDeregister(uint8_t, uint8_t) {
    ++g_fake.deregisters;
    return 0;
}
int fakeFd(int* fd) {
    *fd = g_fake.fd_pipe[0];
    return 0;
}
int fakeProcess() {
    if (g_fake.sent_payload.empty() || g_fake.next_reply >= g_fake.replies.size() || g_fake.cb == NULL) {
        return 0;
    }
    const FakeReply& r = g_fake.replies[g_fake.next_reply++];
    // Callback layout: +0 addr, +2 fblock, +3 inst, +4 fkt, +8 op, +12 len, +16 data pointer.
    uint8_t msg[48];
    memset(msg, 0, sizeof(msg));
    uint8_t payload[40];
    const uint16_t h = r.echo_handle ? g_fake.sent_handle : 0xBEEFU;
    payload[0] = static_cast<uint8_t>(h >> 8);
    payload[1] = static_cast<uint8_t>(h & 0xFFU);
    size_t n = 2U;
    for (size_t i = 0; i < r.tail.size() && n < sizeof(payload); ++i) {
        payload[n++] = r.tail[i];
    }
    const uint16_t addr = 0x0100U;
    const uint16_t len = static_cast<uint16_t>(n);
    const uint8_t* dp = payload;
    memcpy(msg + 0, &addr, 2);
    msg[2] = r.fblock;
    msg[3] = r.inst;
    memcpy(msg + 4, &r.fkt, 2);
    memcpy(msg + 8, &r.op, 4);
    memcpy(msg + 12, &len, 2);
    memcpy(msg + 16, &dp, sizeof(dp));
    g_fake.cb(msg, g_fake.user);
    return 0;
}
int fakeDisconnect() {
    ++g_fake.disconnects;
    return 0;
}
int fakeSend(void* msg) {
    const plat::VmostMsgOut* m = static_cast<const plat::VmostMsgOut*>(msg);
    g_fake.sent_addr = m->addr;
    g_fake.sent_fkt = m->fkt;
    g_fake.sent_op = m->op;
    g_fake.sent_header.clear();
    g_fake.sent_header.push_back(m->fblock);
    g_fake.sent_header.push_back(m->inst);
    g_fake.sent_payload.assign(m->data, m->data + m->len);
    if (m->len >= 2U) {
        g_fake.sent_handle = static_cast<uint16_t>((m->data[0] << 8) | m->data[1]);
    }
    return g_fake.send_rc;
}

plat::VmostApi fakeApi() {
    plat::VmostApi api;
    api.connect = &fakeConnect;
    api.shadowRegister = &fakeRegister;
    api.shadowDeregister = &fakeDeregister;
    api.fileDescriptorGet = &fakeFd;
    api.processMessages = &fakeProcess;
    api.disconnect = &fakeDisconnect;
    api.send = &fakeSend;
    return api;
}

FakeReply reply(uint16_t fkt, uint32_t op, bool echo = true, uint8_t fblock = 0x03U) {
    FakeReply r;
    r.fblock = fblock;
    r.inst = 0x00U;
    r.fkt = fkt;
    r.op = op;
    r.echo_handle = echo;
    return r;
}

FakeReply errorReply(uint16_t fkt, uint32_t op, const char* tail_hex) {
    FakeReply r = reply(fkt, op);
    r.tail = test_support::hexToBytes(tail_hex);
    return r;
}

// ---- Manager mock runner (optionally gated) ----

struct ManagerCall {
    bool build;
    uint16_t route;
};

class GatedRunner : public plat::AudioRouteRunner {
public:
    GatedRunner() : gate_closed(false), inside(false), result(plat::kAudioRouteGranted) {}
    virtual plat::AudioRouteResult run(bool build, uint16_t route, std::string& detail) {
        {
            plat::LockGuard lock(mu);
            ManagerCall c;
            c.build = build;
            c.route = route;
            calls.push_back(c);
            inside = true;
        }
        for (;;) {
            {
                plat::LockGuard lock(mu);
                if (!gate_closed) {
                    inside = false;
                    break;
                }
            }
            sleepMillis(2);
        }
        detail = "gated";
        plat::LockGuard lock(mu);
        return result;
    }
    void setGate(bool closed) {
        plat::LockGuard lock(mu);
        gate_closed = closed;
    }
    bool isInside() {
        plat::LockGuard lock(mu);
        return inside;
    }
    std::vector<ManagerCall> snapshot() {
        plat::LockGuard lock(mu);
        return calls;
    }
    void setResult(plat::AudioRouteResult r) {
        plat::LockGuard lock(mu);
        result = r;
    }

    plat::Mutex mu;
    bool gate_closed;
    bool inside;
    plat::AudioRouteResult result;
    std::vector<ManagerCall> calls;
};

bool waitInside(GatedRunner& r, int timeout_ms = 2000) {
    const int64_t deadline = plat::monotonicMillis() + timeout_ms;
    while (plat::monotonicMillis() < deadline) {
        if (r.isInside()) {
            return true;
        }
        sleepMillis(2);
    }
    return r.isInside();
}

}  // namespace

TEST_CASE(payloadEncodingAndRouteParsing) {
    uint8_t p[4];
    plat::buildAudioRoutePayload(p, 0xA512U, plat::kAudioRouteMedia);
    CHECK_BYTES_EQ(test_support::hexToBytes("a5120315"), std::vector<uint8_t>(p, p + 4));
    plat::buildAudioRoutePayload(p, 0xA5FFU, plat::kAudioRouteAlt);
    CHECK_BYTES_EQ(test_support::hexToBytes("a5ff031a"), std::vector<uint8_t>(p, p + 4));
    CHECK_EQ(0x315U, static_cast<unsigned>(plat::kAudioRouteMedia));
    CHECK_EQ(0x31AU, static_cast<unsigned>(plat::kAudioRouteAlt));
    CHECK_EQ(0x053U, static_cast<unsigned>(plat::kFktBuildHighSyncConnection));
    CHECK_EQ(0x054U, static_cast<unsigned>(plat::kFktRemoveHighSyncConnection));

    uint16_t r = 0U;
    CHECK(plat::parseAudioRouteHex("315", r));
    CHECK_EQ(0x315U, static_cast<unsigned>(r));
    CHECK(plat::parseAudioRouteHex("0x31a", r));
    CHECK_EQ(0x31AU, static_cast<unsigned>(r));
    CHECK(plat::parseAudioRouteHex("FFFF", r));
    r = 7U;
    CHECK(!plat::parseAudioRouteHex("", r));
    CHECK(!plat::parseAudioRouteHex(NULL, r));
    CHECK(!plat::parseAudioRouteHex("0", r));
    CHECK(!plat::parseAudioRouteHex("10000", r));
    CHECK(!plat::parseAudioRouteHex("-315", r));
    CHECK(!plat::parseAudioRouteHex("31g", r));
    CHECK(!plat::parseAudioRouteHex("0x", r));
    CHECK(!plat::parseAudioRouteHex(" 315", r));
    CHECK_EQ(7U, static_cast<unsigned>(r));
}

TEST_CASE(exchangeMatchesFblockFunctionAndHandle) {
    plat::AudioRouteExchange x(true, 0xA542U);
    CHECK_EQ(0x053U, static_cast<unsigned>(x.fkt));
    const uint8_t ours[2] = {0xA5, 0x42};
    const uint8_t bmw[2] = {0xC3, 0x01};
    // Other FBlock / instance / function / handle / too short: ignored.
    CHECK(!x.onMessage(view(0xE5, 0x00, 0x053, 0xD, ours, 2)));
    CHECK(!x.onMessage(view(0x03, 0x01, 0x053, 0xD, ours, 2)));
    CHECK(!x.onMessage(view(0x03, 0x00, 0x054, 0xD, ours, 2)));
    CHECK(!x.onMessage(view(0x03, 0x00, 0x053, 0xD, bmw, 2)));
    CHECK(!x.onMessage(view(0x03, 0x00, 0x053, 0xD, ours, 1)));
    CHECK_EQ(5U, x.ignored);
    CHECK(!x.done());
    CHECK(x.onMessage(view(0x03, 0x00, 0x053, plat::kMostOpProcessingAck, ours, 2)));
    CHECK(x.onMessage(view(0x03, 0x00, 0x053, plat::kMostOpProcessingAck, ours, 2)));
    CHECK_EQ(2U, x.processing);
    CHECK(!x.done());
    CHECK(x.onMessage(view(0x03, 0x00, 0x053, plat::kMostOpResultAck, ours, 2)));
    CHECK(x.done());
    CHECK(x.granted());
    // A late error after the result does not change it.
    CHECK(x.onMessage(view(0x03, 0x00, 0x053, plat::kMostOpErrorAck, ours, 2)));
    CHECK(x.granted());

    plat::AudioRouteExchange e9(false, 0xA542U);
    CHECK_EQ(0x054U, static_cast<unsigned>(e9.fkt));
    e9.onMessage(view(0x03, 0x00, 0x054, plat::kMostOpErrorAck, ours, 2));
    CHECK(e9.done());
    CHECK(!e9.granted());
    plat::AudioRouteExchange ef(false, 0xA542U);
    ef.onMessage(view(0x03, 0x00, 0x054, plat::kMostOpError, ours, 2));
    CHECK(ef.done());
    CHECK(!ef.granted());
}

#ifndef _WIN32
TEST_CASE(inProcessExchangeAgainstFakeVmostClient) {
    g_fake.reset();
    REQUIRE(pipe(g_fake.fd_pipe) == 0);
    REQUIRE(write(g_fake.fd_pipe[1], "x", 1) == 1);  // always readable
    const plat::VmostApi api = fakeApi();

    // Granted: two ProcessingAck (plus noise for other handles), then ResultAck.
    {
        g_fake.reset();
        g_fake.replies.push_back(reply(0x053, plat::kMostOpProcessingAck));
        g_fake.replies.push_back(reply(0x053, plat::kMostOpResultAck, false));  // BMW's handle
        g_fake.replies.push_back(reply(0x053, plat::kMostOpProcessingAck));
        g_fake.replies.push_back(reply(0x053, plat::kMostOpResultAck));
        plat::VmostClient client;
        client.setApiOverride(&api);
        std::string log;
        const plat::AudioRouteResult r =
            plat::runAudioRouteExchange(client, true, plat::kAudioRouteMedia, 0xA577U, 2000U, log);
        CHECK_EQ(static_cast<int>(plat::kAudioRouteGranted), static_cast<int>(r));
        CHECK_EQ(1U, g_fake.connects);
        CHECK_EQ(1U, g_fake.registers);
        CHECK_EQ(1U, g_fake.deregisters);
        CHECK_EQ(1U, g_fake.disconnects);
        REQUIRE(g_fake.sent_header.size() == 2U);
        CHECK_EQ(0x03U, static_cast<unsigned>(g_fake.sent_header[0]));
        CHECK_EQ(0x00U, static_cast<unsigned>(g_fake.sent_header[1]));
        CHECK_EQ(0x053U, static_cast<unsigned>(g_fake.sent_fkt));
        CHECK_EQ(plat::kMostOpStartResultAck, g_fake.sent_op);
        CHECK_EQ(0xFFFFU, static_cast<unsigned>(g_fake.sent_addr));
        CHECK_BYTES_EQ(test_support::hexToBytes("a5770315"), g_fake.sent_payload);
        CHECK(log.find("ResultAck") != std::string::npos);
        CHECK(log.find("2 ProcessingAck") != std::string::npos);
    }
    // Refused (ErrorAck 0x9) on remove 0x31A.
    {
        g_fake.reset();
        g_fake.replies.push_back(reply(0x054, plat::kMostOpErrorAck));
        plat::VmostClient client;
        client.setApiOverride(&api);
        std::string log;
        const plat::AudioRouteResult r =
            plat::runAudioRouteExchange(client, false, plat::kAudioRouteAlt, 0xA501U, 2000U, log);
        CHECK_EQ(static_cast<int>(plat::kAudioRouteRefused), static_cast<int>(r));
        CHECK_EQ(0x054U, static_cast<unsigned>(g_fake.sent_fkt));
        CHECK_BYTES_EQ(test_support::hexToBytes("a501031a"), g_fake.sent_payload);
        CHECK_EQ(1U, g_fake.disconnects);
    }
    // No final answer within the wait.
    {
        g_fake.reset();
        g_fake.replies.push_back(reply(0x053, plat::kMostOpProcessingAck));
        plat::VmostClient client;
        client.setApiOverride(&api);
        std::string log;
        const int64_t t0 = plat::monotonicMillis();
        const plat::AudioRouteResult r =
            plat::runAudioRouteExchange(client, true, plat::kAudioRouteMedia, 0xA502U, 150U, log);
        CHECK_EQ(static_cast<int>(plat::kAudioRouteNoAnswer), static_cast<int>(r));
        CHECK(plat::monotonicMillis() - t0 >= 140);
        CHECK(log.find("no final answer") != std::string::npos);
        CHECK_EQ(1U, g_fake.deregisters);
        CHECK_EQ(1U, g_fake.disconnects);
    }
    // vmostd refuses the connection / the registration / the send.
    {
        g_fake.reset();
        g_fake.connect_rc = -1;
        plat::VmostClient client;
        client.setApiOverride(&api);
        std::string log;
        CHECK_EQ(static_cast<int>(plat::kAudioRouteUnavailable),
                 static_cast<int>(plat::runAudioRouteExchange(client, true, 0x315U, 0xA503U, 100U, log)));
        CHECK_EQ(0U, g_fake.registers);
        g_fake.reset();
        g_fake.register_rc = -1;
        CHECK_EQ(static_cast<int>(plat::kAudioRouteUnavailable),
                 static_cast<int>(plat::runAudioRouteExchange(client, true, 0x315U, 0xA503U, 100U, log)));
        CHECK_EQ(0U, g_fake.deregisters);
        CHECK_EQ(1U, g_fake.disconnects);
        CHECK(g_fake.sent_payload.empty());
        g_fake.reset();
        g_fake.send_rc = -1;
        CHECK_EQ(static_cast<int>(plat::kAudioRouteUnavailable),
                 static_cast<int>(plat::runAudioRouteExchange(client, true, 0x315U, 0xA503U, 100U, log)));
        CHECK_EQ(1U, g_fake.deregisters);
        CHECK_EQ(1U, g_fake.disconnects);
    }
    // No vmostd socket at all (real loader, test socket path that does not exist).
    {
        plat::setVmostForTest("/nonexistent/vmost_sockstream", "/nonexistent/libvmostclient.so.1");
        plat::VmostClient client;
        std::string log;
        CHECK_EQ(static_cast<int>(plat::kAudioRouteUnavailable),
                 static_cast<int>(plat::runAudioRouteExchange(client, true, 0x315U, 0xA504U, 100U, log)));
        CHECK(log.find("no vmostd socket") != std::string::npos);
        plat::setVmostForTest(NULL, NULL);
    }
    close(g_fake.fd_pipe[0]);
    close(g_fake.fd_pipe[1]);
}

TEST_CASE(helperMainExitCodes) {
    g_fake.reset();
    REQUIRE(pipe(g_fake.fd_pipe) == 0);
    REQUIRE(write(g_fake.fd_pipe[1], "x", 1) == 1);
    const plat::VmostApi api = fakeApi();
    plat::VmostClient client;
    client.setApiOverride(&api);

    CHECK_EQ(static_cast<int>(plat::kAudioRouteExitBadArgs), plat::audioRouteHelperMain("make", "315", &client));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteExitBadArgs), plat::audioRouteHelperMain("build", "zz", &client));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteExitBadArgs), plat::audioRouteHelperMain(NULL, "315", &client));
    CHECK_EQ(0U, g_fake.connects);

    g_fake.reset();
    g_fake.replies.push_back(reply(0x053, plat::kMostOpResultAck));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteExitGranted), plat::audioRouteHelperMain("build", "315", &client));
    CHECK_EQ(0x053U, static_cast<unsigned>(g_fake.sent_fkt));
    CHECK_EQ(0xA5U, static_cast<unsigned>(g_fake.sent_handle >> 8));  // ours, not BMW's 0xC3nn
    CHECK_BYTES_EQ(test_support::hexToBytes("0315"),
                   std::vector<uint8_t>(g_fake.sent_payload.begin() + 2, g_fake.sent_payload.end()));

    g_fake.reset();
    g_fake.replies.push_back(reply(0x054, plat::kMostOpErrorAck));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteExitRefused), plat::audioRouteHelperMain("remove", "31a", &client));
    CHECK_EQ(0x054U, static_cast<unsigned>(g_fake.sent_fkt));

    g_fake.reset();
    g_fake.connect_rc = -1;
    CHECK_EQ(static_cast<int>(plat::kAudioRouteExitUnavailable),
             plat::audioRouteHelperMain("build", "315", &client));
    close(g_fake.fd_pipe[0]);
    close(g_fake.fd_pipe[1]);
}

TEST_CASE(errorAckPayloadIsLoggedRaw) {
    // Visit 11: 0x315 build answered OpType 0x9 in 24 ms; alpha.10 logs the raw payload.
    g_fake.reset();
    REQUIRE(pipe(g_fake.fd_pipe) == 0);
    REQUIRE(write(g_fake.fd_pipe[1], "x", 1) == 1);
    const plat::VmostApi api = fakeApi();
    {
        g_fake.replies.push_back(errorReply(0x053, plat::kMostOpErrorAck, "410315"));
        plat::VmostClient client;
        client.setApiOverride(&api);
        std::string log;
        const plat::AudioRouteResult r =
            plat::runAudioRouteExchange(client, true, plat::kAudioRouteMedia, 0xA5A0U, 2000U, log);
        CHECK_EQ(static_cast<int>(plat::kAudioRouteRefused), static_cast<int>(r));
        CHECK(log.find("OpType 0x9 ErrorAck") != std::string::npos);
        CHECK(log.find("payload a5a0410315") != std::string::npos);
        CHECK(log.find("SenderHandle 0xa5a0") != std::string::npos);
        CHECK(log.find("ErrorCode 0x41 not available") != std::string::npos);
        CHECK(log.find("ErrorInfo 0315") != std::string::npos);
    }
    {
        g_fake.reset();
        g_fake.replies.push_back(errorReply(0x054, plat::kMostOpError, "06"));
        plat::VmostClient client;
        client.setApiOverride(&api);
        std::string log;
        plat::runAudioRouteExchange(client, false, plat::kAudioRouteAlt, 0xA501U, 2000U, log);
        CHECK(log.find("OpType 0xf Error") != std::string::npos);
        CHECK(log.find("ErrorCode 0x06 parameter wrong/out of range; ErrorInfo none") != std::string::npos);
    }
    close(g_fake.fd_pipe[0]);
    close(g_fake.fd_pipe[1]);
}
#endif

TEST_CASE(formatErrorReplyDecodesMostErrorCodes) {
    const std::vector<uint8_t> p = test_support::hexToBytes("c30140ff");
    CHECK_EQ(std::string("payload c30140ff (SenderHandle 0xc301; ErrorCode 0x40 busy; ErrorInfo ff)"),
             plat::formatAudioRouteErrorReply(&p[0], p.size()));
    const std::vector<uint8_t> unk = test_support::hexToBytes("a50199");
    CHECK(plat::formatAudioRouteErrorReply(&unk[0], unk.size()).find("ErrorCode 0x99 unknown") !=
          std::string::npos);
    const std::vector<uint8_t> shortp = test_support::hexToBytes("a501");
    CHECK(plat::formatAudioRouteErrorReply(&shortp[0], shortp.size()).find("too short") !=
          std::string::npos);
    CHECK_EQ(std::string("payload (empty)"), plat::formatAudioRouteErrorReply(NULL, 0U));
    CHECK_EQ(0x9U, plat::kMostOpErrorAck);
    CHECK_EQ(0xFU, plat::kMostOpError);
    CHECK(plat::mostErrorCodeName(0x41U) != NULL);
    CHECK(plat::mostErrorCodeName(0x00U) == NULL);
}

#ifndef _WIN32
TEST_CASE(subprocessRunnerMapsHelperExitCodes) {
    CHECK_EQ(static_cast<int>(plat::kAudioRouteGranted),
             static_cast<int>(plat::SubprocessAudioRouteRunner::resultForExit(0)));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteRefused),
             static_cast<int>(plat::SubprocessAudioRouteRunner::resultForExit(3)));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteNoAnswer),
             static_cast<int>(plat::SubprocessAudioRouteRunner::resultForExit(4)));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteUnavailable),
             static_cast<int>(plat::SubprocessAudioRouteRunner::resultForExit(5)));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteHelperFailed),
             static_cast<int>(plat::SubprocessAudioRouteRunner::resultForExit(2)));
    CHECK_EQ(static_cast<int>(plat::kAudioRouteHelperFailed),
             static_cast<int>(plat::SubprocessAudioRouteRunner::resultForExit(1)));

    // A stand-in helper: echoes its arguments, exits 3 (refused).
    char path[] = "/tmp/carplay_route_helper_XXXXXX";
    const int fd = mkstemp(path);
    REQUIRE(fd >= 0);
    const char script[] = "#!/bin/sh\necho \"helper $1 $2 $3\"\nexit 3\n";
    REQUIRE(write(fd, script, sizeof(script) - 1U) == static_cast<ssize_t>(sizeof(script) - 1U));
    close(fd);
    REQUIRE(chmod(path, 0700) == 0);
    {
        plat::SubprocessAudioRouteRunner runner(path);
        std::string detail;
        CHECK_EQ(static_cast<int>(plat::kAudioRouteRefused),
                 static_cast<int>(runner.run(true, plat::kAudioRouteAlt, detail)));
        CHECK_EQ(std::string("helper --audio-route build 31a"), detail);
        CHECK_EQ(static_cast<int>(plat::kAudioRouteRefused),
                 static_cast<int>(runner.run(false, plat::kAudioRouteMedia, detail)));
        CHECK_EQ(std::string("helper --audio-route remove 315"), detail);
    }
    unlink(path);
    {
        // Default executable = /proc/self/exe = this test binary: refused, never spawned.
        plat::SubprocessAudioRouteRunner runner;
        std::string detail;
        CHECK_EQ(static_cast<int>(plat::kAudioRouteHelperFailed),
                 static_cast<int>(runner.run(true, plat::kAudioRouteMedia, detail)));
        CHECK(detail.find("not carplayd") != std::string::npos);
    }
    {
        plat::SubprocessAudioRouteRunner runner("/nonexistent/carplayd");
        std::string detail;
        CHECK_EQ(static_cast<int>(plat::kAudioRouteHelperFailed),
                 static_cast<int>(runner.run(true, plat::kAudioRouteMedia, detail)));
        CHECK(!detail.empty());
    }
}
#endif

TEST_CASE(managerSerialisesDeduplicatesAndReleases) {
    GatedRunner runner;
    plat::AudioRouteManager m(&runner);
    // Not started: requests are ignored, nothing is asked.
    m.acquire(plat::kAudioRouteMedia);
    CHECK(!m.isAsked(plat::kAudioRouteMedia));
    REQUIRE(m.start());
    CHECK(m.running());

    m.acquire(plat::kAudioRouteMedia);
    m.acquire(plat::kAudioRouteMedia);  // already asked: no second build
    m.acquire(0U);                      // no route
    REQUIRE(m.waitIdle(2000U));
    CHECK_EQ(static_cast<int>(plat::kRouteHeld), static_cast<int>(m.state(plat::kAudioRouteMedia)));
    CHECK(m.isAsked(plat::kAudioRouteMedia));
    m.acquire(plat::kAudioRouteAlt);
    REQUIRE(m.waitIdle(2000U));
    m.release(plat::kAudioRouteAlt);
    m.release(plat::kAudioRouteAlt);  // not asked anymore: no second remove
    REQUIRE(m.waitIdle(2000U));
    CHECK_EQ(static_cast<int>(plat::kRouteIdle), static_cast<int>(m.state(plat::kAudioRouteAlt)));
    const std::vector<ManagerCall> c = runner.snapshot();
    REQUIRE(c.size() == 3U);
    CHECK(c[0].build && c[0].route == plat::kAudioRouteMedia);
    CHECK(c[1].build && c[1].route == plat::kAudioRouteAlt);
    CHECK(!c[2].build && c[2].route == plat::kAudioRouteAlt);
    const std::vector<uint16_t> asked = m.askedRoutes();
    REQUIRE(asked.size() == 1U);
    CHECK_EQ(0x315U, static_cast<unsigned>(asked[0]));

    // shutdown() gives back what is still asked (0x315), then stops.
    CHECK(m.shutdown(2000U));
    const std::vector<ManagerCall> c2 = runner.snapshot();
    REQUIRE(c2.size() == 4U);
    CHECK(!c2[3].build && c2[3].route == plat::kAudioRouteMedia);
    CHECK(!m.running());
    const plat::AudioRouteManager::Stats st = m.stats();
    CHECK_EQ(2U, st.builds);
    CHECK_EQ(2U, st.removes);
    CHECK_EQ(4U, st.granted);
}

TEST_CASE(managerOrderingCancelAndFailureStates) {
    GatedRunner runner;
    plat::AudioRouteManager m(&runner);
    REQUIRE(m.start());
    // Hold the worker inside the 0x315 build.
    runner.setGate(true);
    m.acquire(plat::kAudioRouteMedia);
    REQUIRE(waitInside(runner));
    // A queued 0x31A build released before it ran is cancelled (never sent to the car).
    m.acquire(plat::kAudioRouteAlt);
    CHECK_EQ(static_cast<int>(plat::kRouteBuilding), static_cast<int>(m.state(plat::kAudioRouteAlt)));
    m.release(plat::kAudioRouteAlt);
    CHECK_EQ(static_cast<int>(plat::kRouteIdle), static_cast<int>(m.state(plat::kAudioRouteAlt)));
    // Releasing the running build queues a remove that must run after it.
    m.release(plat::kAudioRouteMedia);
    CHECK_EQ(static_cast<int>(plat::kRouteRemoving), static_cast<int>(m.state(plat::kAudioRouteMedia)));
    runner.setGate(false);
    REQUIRE(m.waitIdle(2000U));
    std::vector<ManagerCall> c = runner.snapshot();
    REQUIRE(c.size() == 2U);
    CHECK(c[0].build && c[0].route == plat::kAudioRouteMedia);
    CHECK(!c[1].build && c[1].route == plat::kAudioRouteMedia);
    CHECK_EQ(1U, m.stats().cancelled);
    CHECK_EQ(static_cast<int>(plat::kRouteIdle), static_cast<int>(m.state(plat::kAudioRouteMedia)));

    // Refused and no-answer builds stay asked (given back later) and are not re-requested.
    runner.setResult(plat::kAudioRouteRefused);
    m.acquire(plat::kAudioRouteMedia);
    REQUIRE(m.waitIdle(2000U));
    CHECK_EQ(static_cast<int>(plat::kRouteRefused), static_cast<int>(m.state(plat::kAudioRouteMedia)));
    m.acquire(plat::kAudioRouteMedia);
    runner.setResult(plat::kAudioRouteNoAnswer);
    m.acquire(plat::kAudioRouteAlt);
    REQUIRE(m.waitIdle(2000U));
    CHECK_EQ(static_cast<int>(plat::kRouteFailed), static_cast<int>(m.state(plat::kAudioRouteAlt)));
    CHECK(m.isAsked(plat::kAudioRouteMedia));
    CHECK(m.isAsked(plat::kAudioRouteAlt));
    c = runner.snapshot();
    CHECK_EQ(4U, static_cast<unsigned>(c.size()));
    runner.setResult(plat::kAudioRouteGranted);
    m.releaseAll();
    REQUIRE(m.waitIdle(2000U));
    c = runner.snapshot();
    REQUIRE(c.size() == 6U);
    CHECK(!c[4].build);
    CHECK(!c[5].build);
    CHECK(m.askedRoutes().empty());
    CHECK(m.shutdown(1000U));
    CHECK_EQ(6U, static_cast<unsigned>(runner.snapshot().size()));
}

TEST_CASE(managerShutdownTimesOutButStillJoins) {
    GatedRunner runner;
    plat::AudioRouteManager m(&runner);
    REQUIRE(m.start());
    runner.setGate(true);
    m.acquire(plat::kAudioRouteMedia);
    REQUIRE(waitInside(runner));
    // Open the gate from another thread after the shutdown deadline.
    struct Opener {
        static void run(void* arg) {
            sleepMillis(150);
            static_cast<GatedRunner*>(arg)->setGate(false);
        }
    };
    plat::Thread t;
    REQUIRE(t.start(&Opener::run, &runner));
    const bool drained = m.shutdown(30U);
    t.join();
    CHECK(!drained);
    // The remove queued by shutdown still ran after the in-flight build.
    const std::vector<ManagerCall> c = runner.snapshot();
    REQUIRE(c.size() == 2U);
    CHECK(!c[1].build && c[1].route == plat::kAudioRouteMedia);
}

int main() { return test_support::runAll("test_audio_route"); }
