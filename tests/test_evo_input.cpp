// Unit + socket + end-to-end tests for Phase 3 F3-P6:
//   * vmost_client (wire parsing, Get builder, dlopen error states, VmostApi override)
//   * evo_ccs (E5.01 older CCS + E5.03 CCS35up + CcsProtocol locking & timing)
//   * evo_knob (MFL 15.02 / 15.0C / 20.00 decoders, worker thread with fake VmostApi)
//   * evo_touch_frame & evo_touch (reassembly, TouchTracker state machine, localhost UDP reader)
//   * evo_input_bridge + SessionServer + encrypted EventChannel loopback client E2E

#include "carplay/airplay_crypto.hpp"
#include "carplay/airplay_hid.hpp"
#include "carplay/airplay_info.hpp"
#include "carplay/airplay_session.hpp"
#include "carplay/bplist_codec.hpp"
#include "carplay/control_cipher.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/evo_ccs.hpp"
#include "carplay/platform/evo_input_bridge.hpp"
#include "carplay/platform/evo_knob.hpp"
#include "carplay/platform/evo_touch.hpp"
#include "carplay/platform/evo_touch_frame.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/session_server.hpp"
#include "carplay/platform/tcp.hpp"
#include "carplay/platform/thread.hpp"
#include "carplay/platform/udp.hpp"
#include "carplay/platform/vmost_client.hpp"
#include "carplay/rtsp_message.hpp"
#include "carplay/tlv8_codec.hpp"
#include "test_support.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <vector>

#ifndef _WIN32
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace crypto = carplay::crypto;
namespace bplist = carplay::bplist;
namespace rtsp = carplay::rtsp;
namespace hid = carplay::hid;
namespace info = carplay::info;
namespace tlv8 = carplay::tlv8;
namespace pairing = carplay::pairing;
namespace session = carplay::session;
namespace plat = carplay::platform;
using carplay::ControlCipher;

typedef std::vector<uint8_t> Bytes;
typedef std::vector<tlv8::Item> Items;

namespace {

// ---- Raw vMOST message struct matching parseVmostMsg offsets ----

struct RawVmostMsg {
    uint16_t addr;
    uint8_t fblock;
    uint8_t inst;
    uint16_t fkt;
    uint16_t pad;
    uint32_t op;
    uint16_t len;
    uint16_t pad2;
    const uint8_t* data;
};

plat::VmostMsgView msgView(uint8_t fblock,
                           uint8_t inst,
                           uint16_t fkt,
                           uint32_t op,
                           const uint8_t* data,
                           uint16_t len) {
    plat::VmostMsgView m;
    m.addr = 0x0100U;
    m.fblock = fblock;
    m.inst = inst;
    m.fkt = fkt;
    m.op = op;
    m.len = len;
    m.data = data;
    return m;
}

// Build a synthetic unfragmented IPv4/UDP packet for parseIpv4Udp tests.
Bytes buildIpv4Udp(uint32_t src_ip,
                   uint32_t dst_ip,
                   uint16_t sport,
                   uint16_t dport,
                   const uint8_t* payload,
                   size_t plen,
                   uint16_t frag_field = 0U,
                   uint8_t proto = 17U) {
    const size_t total = 20U + 8U + plen;
    Bytes p(total, 0U);
    p[0] = 0x45U;
    p[2] = static_cast<uint8_t>((total >> 8) & 0xFFU);
    p[3] = static_cast<uint8_t>(total & 0xFFU);
    p[6] = static_cast<uint8_t>((frag_field >> 8) & 0xFFU);
    p[7] = static_cast<uint8_t>(frag_field & 0xFFU);
    p[8] = 64U;
    p[9] = proto;
    p[12] = static_cast<uint8_t>((src_ip >> 24) & 0xFFU);
    p[13] = static_cast<uint8_t>((src_ip >> 16) & 0xFFU);
    p[14] = static_cast<uint8_t>((src_ip >> 8) & 0xFFU);
    p[15] = static_cast<uint8_t>(src_ip & 0xFFU);
    p[16] = static_cast<uint8_t>((dst_ip >> 24) & 0xFFU);
    p[17] = static_cast<uint8_t>((dst_ip >> 16) & 0xFFU);
    p[18] = static_cast<uint8_t>((dst_ip >> 8) & 0xFFU);
    p[19] = static_cast<uint8_t>(dst_ip & 0xFFU);

    const size_t ulen = 8U + plen;
    p[20] = static_cast<uint8_t>((sport >> 8) & 0xFFU);
    p[21] = static_cast<uint8_t>(sport & 0xFFU);
    p[22] = static_cast<uint8_t>((dport >> 8) & 0xFFU);
    p[23] = static_cast<uint8_t>(dport & 0xFFU);
    p[24] = static_cast<uint8_t>((ulen >> 8) & 0xFFU);
    p[25] = static_cast<uint8_t>(ulen & 0xFFU);
    if (plen > 0U && payload != NULL) {
        memcpy(&p[28], payload, plen);
    }
    return p;
}

// ---- Fake in-memory VmostApi server over socketpair (no external .so needed) ----

struct FakeVmostServer {
    struct SentMsg {
        uint16_t addr;
        uint8_t fblock;
        uint8_t inst;
        uint16_t fkt;
        uint32_t op;
        Bytes data;
    };
    struct RegEntry {
        uint8_t fblock;
        uint8_t inst;
    };
    struct WireMsg {
        uint8_t fblock;
        uint8_t inst;
        uint16_t fkt;
        uint32_t op;
        uint16_t len;
        uint8_t data[64];
    };

    plat::Mutex mutex;
    int fds[2];  // fds[0] = client, fds[1] = server inject side
    plat::VmostCallback cb;
    void* user;
    bool connected;
    bool disconnect_called;
    std::vector<RegEntry> registered;
    std::vector<RegEntry> deregistered;
    std::vector<SentMsg> sent_gets;

    FakeVmostServer() : cb(NULL), user(NULL), connected(false), disconnect_called(false) {
        fds[0] = -1;
        fds[1] = -1;
    }

    ~FakeVmostServer() { closeSockets(); }

    bool init() {
        closeSockets();
#ifndef _WIN32
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            return false;
        }
        return true;
#else
        return false;
#endif
    }

    void closeSockets() {
#ifndef _WIN32
        if (fds[0] >= 0) {
            close(fds[0]);
            fds[0] = -1;
        }
        if (fds[1] >= 0) {
            close(fds[1]);
            fds[1] = -1;
        }
#endif
    }

    bool inject(uint8_t fblock,
                uint8_t inst,
                uint16_t fkt,
                uint32_t op,
                const uint8_t* data,
                uint16_t len) {
#ifndef _WIN32
        if (fds[1] < 0 || len > sizeof(((WireMsg*)0)->data)) {
            return false;
        }
        WireMsg w;
        memset(&w, 0, sizeof(w));
        w.fblock = fblock;
        w.inst = inst;
        w.fkt = fkt;
        w.op = op;
        w.len = len;
        if (len > 0U && data != NULL) {
            memcpy(w.data, data, len);
        }
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&w);
        size_t off = 0U;
        while (off < sizeof(w)) {
            const ssize_t n = write(fds[1], p + off, sizeof(w) - off);
            if (n <= 0) {
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
#else
        (void)fblock;
        (void)inst;
        (void)fkt;
        (void)op;
        (void)data;
        (void)len;
        return false;
#endif
    }
};

static FakeVmostServer* g_fake_vmost = NULL;

int fakeConnect(plat::VmostCallback cb, void* user, int /*flags*/) {
    if (g_fake_vmost == NULL) return -1;
    plat::LockGuard lock(g_fake_vmost->mutex);
    g_fake_vmost->cb = cb;
    g_fake_vmost->user = user;
    g_fake_vmost->connected = true;
    return 0;
}

int fakeShadowRegister(uint8_t fblock, uint8_t inst) {
    if (g_fake_vmost == NULL) return -1;
    plat::LockGuard lock(g_fake_vmost->mutex);
    FakeVmostServer::RegEntry e;
    e.fblock = fblock;
    e.inst = inst;
    g_fake_vmost->registered.push_back(e);
    return 0;
}

int fakeShadowDeregister(uint8_t fblock, uint8_t inst) {
    if (g_fake_vmost == NULL) return -1;
    plat::LockGuard lock(g_fake_vmost->mutex);
    FakeVmostServer::RegEntry e;
    e.fblock = fblock;
    e.inst = inst;
    g_fake_vmost->deregistered.push_back(e);
    return 0;
}

int fakeFdGet(int* fd) {
    if (g_fake_vmost == NULL || fd == NULL) return -1;
    *fd = g_fake_vmost->fds[0];
    return (*fd >= 0) ? 0 : -1;
}

int fakeProcessMessages() {
#ifndef _WIN32
    if (g_fake_vmost == NULL || g_fake_vmost->fds[0] < 0) return -1;
    FakeVmostServer::WireMsg w;
    uint8_t* p = reinterpret_cast<uint8_t*>(&w);
    size_t off = 0U;
    while (off < sizeof(w)) {
        const ssize_t n = read(g_fake_vmost->fds[0], p + off, sizeof(w) - off);
        if (n <= 0) {
            return -1;
        }
        off += static_cast<size_t>(n);
    }
    plat::VmostCallback cb = NULL;
    void* user = NULL;
    {
        plat::LockGuard lock(g_fake_vmost->mutex);
        cb = g_fake_vmost->cb;
        user = g_fake_vmost->user;
    }
    if (cb != NULL) {
        RawVmostMsg raw;
        memset(&raw, 0, sizeof(raw));
        raw.addr = 0x0100U;
        raw.fblock = w.fblock;
        raw.inst = w.inst;
        raw.fkt = w.fkt;
        raw.op = w.op;
        raw.len = w.len;
        raw.data = w.len > 0U ? w.data : NULL;
        cb(&raw, user);
    }
    return 0;
#else
    return -1;
#endif
}

int fakeDisconnect() {
    if (g_fake_vmost == NULL) return -1;
    plat::LockGuard lock(g_fake_vmost->mutex);
    g_fake_vmost->connected = false;
    g_fake_vmost->disconnect_called = true;
    return 0;
}

int fakeSend(void* msg) {
    if (g_fake_vmost == NULL || msg == NULL) return -1;
    const plat::VmostMsgOut* m = static_cast<const plat::VmostMsgOut*>(msg);
    FakeVmostServer::SentMsg s;
    s.addr = m->addr;
    s.fblock = m->fblock;
    s.inst = m->inst;
    s.fkt = m->fkt;
    s.op = m->op;
    if (m->len > 0U && m->data != NULL) {
        s.data.assign(m->data, m->data + m->len);
    }
    plat::LockGuard lock(g_fake_vmost->mutex);
    g_fake_vmost->sent_gets.push_back(s);
    return 0;
}

plat::VmostApi makeFakeVmostApi() {
    plat::VmostApi api;
    api.connect = &fakeConnect;
    api.shadowRegister = &fakeShadowRegister;
    api.shadowDeregister = &fakeShadowDeregister;
    api.fileDescriptorGet = &fakeFdGet;
    api.processMessages = &fakeProcessMessages;
    api.disconnect = &fakeDisconnect;
    api.send = &fakeSend;
    return api;
}

// ---- Loopback CarPlay Phone EventChannel Client ----

Bytes sha512(const Bytes& data) {
    Bytes out(64);
    crypto::sha512(data.empty() ? NULL : &data[0], data.size(), &out[0]);
    return out;
}

Bytes strBytes(const std::string& s) {
    return Bytes(s.begin(), s.end());
}

Bytes shaStr(const std::string& s) {
    return sha512(strBytes(s));
}

Bytes prefix(const Bytes& v, size_t n) {
    return Bytes(v.begin(), v.begin() + static_cast<ptrdiff_t>(n));
}

Bytes hkdf(const Bytes& ikm, const std::string& salt, const std::string& info_label) {
    Bytes out;
    crypto::hkdfSha512(ikm, salt, info_label, 32, out);
    return out;
}

std::string dec(uint64_t v) {
    if (v == 0) return "0";
    std::string s;
    while (v != 0) {
        s.insert(s.begin(), static_cast<char>('0' + static_cast<int>(v % 10U)));
        v /= 10U;
    }
    return s;
}

Bytes labelNonce(const char* label) {
    Bytes n(12, 0);
    memcpy(&n[4], label, 8);
    return n;
}

Bytes sealWith(const Bytes& key, const Bytes& nonce, const Bytes& plain) {
    Bytes out;
    crypto::chacha20Poly1305Seal(&key[0], &nonce[0], NULL, 0, plain.empty() ? NULL : &plain[0],
                                 plain.size(), out);
    return out;
}

bool openWith(const Bytes& key, const Bytes& nonce, const Bytes& sealed, Bytes& plain) {
    return crypto::chacha20Poly1305Open(&key[0], &nonce[0], NULL, 0,
                                        sealed.empty() ? NULL : &sealed[0], sealed.size(), plain);
}

Bytes valueOf(const Items& items, uint8_t t) {
    const tlv8::Item* it = tlv8::findFirst(items, t);
    return it == NULL ? Bytes() : it->value;
}

Bytes encodePlist(const bplist::Value& v) {
    Bytes b;
    bplist::encode(v, b);
    return b;
}

int64_t intAt(const bplist::Value& d, const char* key) {
    int64_t v = -1;
    d.getInt(key, v);
    return v;
}

std::string strAt(const bplist::Value& d, const char* key) {
    std::string s;
    d.getString(key, s);
    return s;
}

class DetRng : public pairing::RandomSource {
public:
    explicit DetRng(const std::string& label) : label_(label), counter_(0) {}
    virtual bool fill(uint8_t* out, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            if (pool_.empty()) refill();
            out[i] = pool_[0];
            pool_.erase(pool_.begin());
        }
        return true;
    }

private:
    void refill() {
        Bytes in = strBytes(label_);
        in.push_back(static_cast<uint8_t>(counter_ >> 24));
        in.push_back(static_cast<uint8_t>(counter_ >> 16));
        in.push_back(static_cast<uint8_t>(counter_ >> 8));
        in.push_back(static_cast<uint8_t>(counter_));
        ++counter_;
        pool_ = sha512(in);
    }

    std::string label_;
    uint32_t counter_;
    Bytes pool_;
};

void sleepMs(int ms) {
#ifndef _WIN32
    usleep(static_cast<useconds_t>(ms) * 1000U);
#else
    (void)ms;
#endif
}

bool waitConnected(plat::Reactor& reactor, plat::TcpConnection& conn) {
    const int64_t deadline = plat::monotonicMillis() + 2000;
    while (conn.connecting()) {
        reactor.runOnce(5);
        const plat::IoStatus st = conn.finishConnect();
        if (st == plat::kIoOk) return true;
        if (st == plat::kIoError || plat::monotonicMillis() >= deadline) return false;
    }
    reactor.runOnce(5);
    return conn.isOpen();
}

struct LoopbackPhone {
    plat::Reactor& reactor;
    crypto::Ed25519KeyPair ltsk;
    std::string id;
    crypto::X25519KeyPair eph;
    std::string acc_id;
    Bytes acc_ltpk;
    ControlCipher* control_cipher;
    ControlCipher* event_cipher;
    rtsp::Parser ctrl_parser;
    rtsp::Parser event_parser;
    uint32_t cseq;
    plat::TcpConnection ctrl_conn;
    plat::TcpConnection event_conn;

    LoopbackPhone(plat::Reactor& r, const std::string& label, const std::string& ctrl_id)
        : reactor(r), id(ctrl_id), control_cipher(NULL), event_cipher(NULL), cseq(0) {
        const Bytes seed = prefix(shaStr(label), 32);
        crypto::ed25519FromSeed(&seed[0], ltsk);
        const Bytes eseed = prefix(shaStr(label + "-eph"), 32);
        crypto::x25519FromSecret(&eseed[0], eph);
    }

    ~LoopbackPhone() {
        event_conn.close();
        ctrl_conn.close();
        delete control_cipher;
        delete event_cipher;
    }

    bool connectControl(const plat::Address& addr) {
        if (!ctrl_conn.connect(addr) || !waitConnected(reactor, ctrl_conn)) return false;
        for (int i = 0; i < 4; ++i) reactor.runOnce(5);
        return true;
    }

    bool connectEvent(const plat::Address& addr) {
        if (!event_conn.connect(addr) || !waitConnected(reactor, event_conn)) return false;
        for (int i = 0; i < 4; ++i) reactor.runOnce(5);
        return true;
    }

    bool sendAll(plat::TcpConnection& conn, const Bytes& wire) {
        size_t off = 0;
        const int64_t deadline = plat::monotonicMillis() + 2000;
        while (off < wire.size()) {
            size_t sent = 0;
            const plat::IoStatus st =
                plat::socketSend(conn.handle(), &wire[off], wire.size() - off, sent);
            if (st == plat::kIoOk) {
                off += sent;
                reactor.runOnce(1);
                continue;
            }
            if (st == plat::kIoWouldBlock && plat::monotonicMillis() < deadline) {
                reactor.runOnce(5);
                continue;
            }
            return false;
        }
        return true;
    }

    bool call(const std::string& method,
              const std::string& path,
              const std::string& ctype,
              const Bytes& body,
              int& status_out,
              rtsp::Request& raw_out) {
        rtsp::HeaderList h;
        if (!ctype.empty()) {
            h.push_back(rtsp::Header("Content-Type", ctype));
        }
        const uint32_t my_cseq = ++cseq;
        h.push_back(rtsp::Header("CSeq", dec(my_cseq)));
        h.push_back(rtsp::Header("User-Agent", "AirPlay/770.8.1"));
        Bytes plain_req;
        rtsp::buildRequest(method, path, "RTSP/1.0", h, body, plain_req);

        Bytes wire_req;
        if (control_cipher != NULL) {
            if (!control_cipher->encrypt(plain_req, wire_req)) return false;
        } else {
            wire_req = plain_req;
        }
        if (!sendAll(ctrl_conn, wire_req)) return false;

        std::vector<rtsp::Request> msgs;
        const int64_t deadline = plat::monotonicMillis() + 3000;
        uint8_t buf[16 * 1024];
        while (msgs.empty()) {
            reactor.runOnce(5);
            size_t got = 0;
            const plat::IoStatus st = ctrl_conn.read(buf, sizeof(buf), got);
            if (st == plat::kIoOk && got > 0) {
                Bytes raw(buf, buf + got);
                Bytes plain;
                if (control_cipher != NULL) {
                    if (!control_cipher->feed(raw, plain)) return false;
                } else {
                    plain = raw;
                }
                if (!ctrl_parser.feed(plain, msgs)) return false;
                continue;
            }
            if (st == plat::kIoWouldBlock && plat::monotonicMillis() < deadline) {
                continue;
            }
            return false;
        }
        if (msgs.size() != 1U || !msgs[0].isResponse()) return false;
        raw_out = msgs[0];
        status_out = atoi(raw_out.path.c_str());
        return raw_out.header("cseq") == dec(my_cseq);
    }

    bool pairVerify() {
        const Bytes eph_pub(eph.public_key, eph.public_key + 32);
        Items m1;
        m1.push_back(tlv8::Item::fromByte(tlv8::kTagState, 1));
        m1.push_back(tlv8::Item(tlv8::kTagPublicKey, eph_pub));
        int status = 0;
        rtsp::Request raw;
        if (!call("POST", "/pair-verify", rtsp::kContentTypePairingTlv8, tlv8::encode(m1), status,
                  raw) ||
            status != 200) {
            return false;
        }
        Items m2;
        if (!tlv8::decode(raw.body, m2)) return false;
        const Bytes acc_eph = valueOf(m2, tlv8::kTagPublicKey);
        if (acc_eph.size() != 32U || acc_ltpk.size() != 32U) return false;
        Bytes shared(32, 0);
        if (!crypto::x25519SharedSecret(eph.secret_key, &acc_eph[0], &shared[0])) return false;

        const Bytes pv_key = hkdf(shared, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");
        Bytes m2_plain;
        if (!openWith(pv_key, labelNonce("PV-Msg02"), valueOf(m2, tlv8::kTagEncryptedData), m2_plain)) {
            return false;
        }
        Items sub2;
        if (!tlv8::decode(m2_plain, sub2)) return false;
        if (valueOf(sub2, tlv8::kTagIdentifier) != strBytes(acc_id)) return false;
        const Bytes sig = valueOf(sub2, tlv8::kTagSignature);
        Bytes signed2 = acc_eph;
        signed2.insert(signed2.end(), acc_id.begin(), acc_id.end());
        signed2.insert(signed2.end(), eph_pub.begin(), eph_pub.end());
        if (sig.size() != 64U ||
            !crypto::ed25519Verify(&acc_ltpk[0], &signed2[0], signed2.size(), &sig[0])) {
            return false;
        }

        Bytes mine = eph_pub;
        mine.insert(mine.end(), id.begin(), id.end());
        mine.insert(mine.end(), acc_eph.begin(), acc_eph.end());
        uint8_t my_sig[64];
        crypto::ed25519Sign(ltsk.secret_key, &mine[0], mine.size(), my_sig);

        Items sub3;
        sub3.push_back(tlv8::Item(tlv8::kTagIdentifier, strBytes(id)));
        sub3.push_back(tlv8::Item(tlv8::kTagSignature, Bytes(my_sig, my_sig + 64)));
        Items m3;
        m3.push_back(tlv8::Item::fromByte(tlv8::kTagState, 3));
        m3.push_back(tlv8::Item(tlv8::kTagEncryptedData,
                                sealWith(pv_key, labelNonce("PV-Msg03"), tlv8::encode(sub3))));
        if (!call("POST", "/pair-verify", rtsp::kContentTypePairingTlv8, tlv8::encode(m3), status,
                  raw) ||
            status != 200) {
            return false;
        }
        Items m4;
        if (!tlv8::decode(raw.body, m4)) return false;
        const Bytes st4 = valueOf(m4, tlv8::kTagState);
        if (st4.size() != 1U || st4[0] != 4) return false;

        const Bytes c_read = hkdf(shared, "Control-Salt", "Control-Read-Encryption-Key");
        const Bytes c_write = hkdf(shared, "Control-Salt", "Control-Write-Encryption-Key");
        control_cipher = new ControlCipher(&c_read[0], &c_write[0]);

        const Bytes e_read = hkdf(shared, "Events-Salt", "Events-Write-Encryption-Key");
        const Bytes e_write = hkdf(shared, "Events-Salt", "Events-Read-Encryption-Key");
        event_cipher = new ControlCipher(&e_read[0], &e_write[0]);
        return true;
    }

    bool setupSession(uint16_t timing_port, int64_t& event_port_out) {
        bplist::Value req = bplist::Value::makeDict();
        req.set("timingPort", bplist::Value::makeInt(timing_port));
        req.set("name", bplist::Value::makeString("Test iPhone"));
        req.set("deviceID", bplist::Value::makeString("AA:BB:CC:DD:EE:FF"));
        req.set("model", bplist::Value::makeString("iPhone16,2"));

        int status = 0;
        rtsp::Request raw;
        if (!call("SETUP", "rtsp://127.0.0.1/session", rtsp::kContentTypeBinaryPlist,
                  encodePlist(req), status, raw) ||
            status != 200) {
            return false;
        }
        bplist::Value resp;
        if (!bplist::decode(raw.body, resp)) return false;
        event_port_out = intAt(resp, "eventPort");
        return event_port_out > 0;
    }

    bool readEventCommands(size_t min_count,
                           std::vector<bplist::Value>& cmds_out,
                           int timeout_ms = 2000) {
        const int64_t deadline = plat::monotonicMillis() + timeout_ms;
        uint8_t buf[8192];
        while (cmds_out.size() < min_count) {
            reactor.runOnce(5);
            size_t got = 0;
            const plat::IoStatus st = event_conn.read(buf, sizeof(buf), got);
            if (st == plat::kIoOk && got > 0) {
                Bytes raw(buf, buf + got);
                Bytes plain;
                if (!event_cipher->feed(raw, plain)) return false;
                std::vector<rtsp::Request> reqs;
                if (!event_parser.feed(plain, reqs)) return false;
                for (size_t i = 0; i < reqs.size(); ++i) {
                    bplist::Value cmd;
                    if (!bplist::decode(reqs[i].body, cmd)) return false;
                    cmds_out.push_back(cmd);
                    const std::string resp = "RTSP/1.0 200 OK\r\nCSeq: " +
                                             reqs[i].header("cseq") +
                                             "\r\nContent-Length: 0\r\n\r\n";
                    Bytes wire;
                    if (!event_cipher->encrypt(strBytes(resp), wire)) return false;
                    if (!sendAll(event_conn, wire)) return false;
                }
                continue;
            }
            if (st == plat::kIoWouldBlock && plat::monotonicMillis() < deadline) {
                continue;
            }
            return false;
        }
        return true;
    }
};

// ---- Recording helpers for callbacks ----

struct TouchRecord {
    plat::Mutex mutex;
#ifndef _WIN32
    pthread_mutex_t cv_mu;
    pthread_cond_t cv;
#endif
    std::vector<plat::TouchEventOut> events;

    TouchRecord() {
#ifndef _WIN32
        pthread_mutex_init(&cv_mu, NULL);
        pthread_cond_init(&cv, NULL);
#endif
    }
    ~TouchRecord() {
#ifndef _WIN32
        pthread_cond_destroy(&cv);
        pthread_mutex_destroy(&cv_mu);
#endif
    }

    static void cb(const plat::TouchEventOut& ev, void* user) {
        TouchRecord* r = static_cast<TouchRecord*>(user);
        {
            plat::LockGuard lock(r->mutex);
            r->events.push_back(ev);
        }
#ifndef _WIN32
        pthread_mutex_lock(&r->cv_mu);
        pthread_cond_broadcast(&r->cv);
        pthread_mutex_unlock(&r->cv_mu);
#endif
    }

    size_t waitCount(size_t target) {
#ifndef _WIN32
        pthread_mutex_lock(&cv_mu);
        for (;;) {
            size_t cur = 0U;
            {
                plat::LockGuard lock(mutex);
                cur = events.size();
            }
            if (cur >= target) {
                pthread_mutex_unlock(&cv_mu);
                return cur;
            }
            pthread_cond_wait(&cv, &cv_mu);
        }
#else
        plat::LockGuard lock(mutex);
        return events.size();
#endif
    }
};

struct KnobRecord {
    plat::Mutex mutex;
    std::vector<plat::CcsEvent> ccs;
    std::vector<hid::Zbe3Event> zbe3;
    std::vector<bool> tel;
    std::vector<bool> ptt;
    struct HardKey {
        plat::CcsKey key;
        bool pressed;
        std::string name;
    };
    std::vector<HardKey> hard_keys;
    struct VolStep {
        unsigned steps;
        uint8_t dir;
    };
    std::vector<VolStep> vol_steps;
    std::vector<plat::VolumeLevel> vol_levels;

    static void onCcs(const plat::CcsEvent& ev, void* user) {
        KnobRecord* r = static_cast<KnobRecord*>(user);
        plat::LockGuard lock(r->mutex);
        r->ccs.push_back(ev);
    }
    static void onZbe3(const hid::Zbe3Event& hw, void* user) {
        KnobRecord* r = static_cast<KnobRecord*>(user);
        plat::LockGuard lock(r->mutex);
        r->zbe3.push_back(hw);
    }
    static void onTel(bool pressed, void* user) {
        KnobRecord* r = static_cast<KnobRecord*>(user);
        plat::LockGuard lock(r->mutex);
        r->tel.push_back(pressed);
    }
    static void onPtt(bool pressed, void* user) {
        KnobRecord* r = static_cast<KnobRecord*>(user);
        plat::LockGuard lock(r->mutex);
        r->ptt.push_back(pressed);
    }
    static void onHardKey(plat::CcsKey key, bool pressed, const char* name, void* user) {
        KnobRecord* r = static_cast<KnobRecord*>(user);
        plat::LockGuard lock(r->mutex);
        HardKey hk;
        hk.key = key;
        hk.pressed = pressed;
        hk.name = name != NULL ? name : "";
        r->hard_keys.push_back(hk);
    }
    static void onVolStep(unsigned steps, uint8_t dir, void* user) {
        KnobRecord* r = static_cast<KnobRecord*>(user);
        plat::LockGuard lock(r->mutex);
        VolStep vs;
        vs.steps = steps;
        vs.dir = dir;
        r->vol_steps.push_back(vs);
    }
    static void onVolLevel(const plat::VolumeLevel& level, void* user) {
        KnobRecord* r = static_cast<KnobRecord*>(user);
        plat::LockGuard lock(r->mutex);
        r->vol_levels.push_back(level);
    }
};

struct ListenerRecord : public plat::EvoInputListener {
    std::vector<KnobRecord::HardKey> ui_keys;
    std::vector<KnobRecord::VolStep> vol_steps;
    std::vector<plat::VolumeLevel> vol_levels;

    virtual void onUiKey(plat::CcsKey key, bool pressed, const char* name) {
        KnobRecord::HardKey hk;
        hk.key = key;
        hk.pressed = pressed;
        hk.name = name != NULL ? name : "";
        ui_keys.push_back(hk);
    }
    virtual void onVolumeStep(unsigned steps, uint8_t direction) {
        KnobRecord::VolStep vs;
        vs.steps = steps;
        vs.dir = direction;
        vol_steps.push_back(vs);
    }
    virtual void onVolumeLevel(const plat::VolumeLevel& level) {
        vol_levels.push_back(level);
    }

    unsigned tel_keys;
    ListenerRecord() : tel_keys(0U) {}
    virtual void onTelephoneKey() { ++tel_keys; }
};

}  // namespace

// =============================================================================================
// 1. Touch packet parsing, reassembly, and TouchTracker state machine
// =============================================================================================

TEST_CASE(testIpv4UdpAndTouchMagic) {
    const uint8_t payload[6] = {0xB0U, 0x04U, 0x80U, 0x02U, 0x11U, 0x22U};
    CHECK(plat::isTouchPdu(payload, sizeof(payload)));
    CHECK(!plat::isTouchPdu(payload, 3U));
    const uint8_t bad[4] = {0xB0U, 0x04U, 0x80U, 0x03U};
    CHECK(!plat::isTouchPdu(bad, sizeof(bad)));

    const Bytes pkt = buildIpv4Udp(0xA030C773U, 0xA030C763U, 30501U, 30567U, payload, sizeof(payload));
    plat::UdpView u;
    CHECK(plat::parseIpv4Udp(&pkt[0], pkt.size(), u));
    CHECK_EQ(0xA030C773U, u.src);
    CHECK_EQ(static_cast<uint16_t>(30501U), u.sport);
    CHECK_EQ(static_cast<uint16_t>(30567U), u.dport);
    CHECK_EQ(sizeof(payload), u.len);
    CHECK(memcmp(u.data, payload, sizeof(payload)) == 0);

    // Fragmented or non-UDP packets must be rejected.
    const Bytes frag = buildIpv4Udp(0x7F000001U, 0x7F000001U, 1U, 30567U, payload, 6U, 0x2000U);
    CHECK(!plat::parseIpv4Udp(&frag[0], frag.size(), u));
    const Bytes tcp = buildIpv4Udp(0x7F000001U, 0x7F000001U, 1U, 30567U, payload, 6U, 0U, 6U);
    CHECK(!plat::parseIpv4Udp(&tcp[0], tcp.size(), u));
}

TEST_CASE(testTouchReassemblerSingleSplitAndDropRecovery) {
    plat::RawTouchContact c[2];
    c[0].id = 0;
    c[0].state = 1;
    c[0].x = 400;
    c[0].y = 240;
    c[0].size = 12;
    c[1].id = 1;
    c[1].state = 2;
    c[1].x = 600;
    c[1].y = 120;
    c[1].size = 8;

    uint8_t frame[plat::touchpdu::kFrameBytes];
    plat::buildTouchFrame(frame, c, 2, 0x11U, 0xFAU);

    // 1. Single 112-byte datagram
    plat::TouchReassembler r;
    plat::TouchMsg msgs[plat::kTouchMaxMsgs];
    CHECK_EQ(1, r.feed(frame, sizeof(frame), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(static_cast<uint8_t>(0xFAU), msgs[0].seq0);
    CHECK_EQ(static_cast<uint8_t>(0x05U), msgs[0].seq1);

    plat::RawTouchContact parsed[plat::kTouchMaxContacts];
    int declared = 0;
    CHECK_EQ(2, plat::parseTouchStream(msgs[0], parsed, plat::kTouchMaxContacts, &declared));
    CHECK_EQ(2, declared);
    CHECK_EQ(400, parsed[0].x);
    CHECK_EQ(240, parsed[0].y);
    CHECK_EQ(1, parsed[0].state);
    CHECK_EQ(0, parsed[0].id);
    CHECK_EQ(600, parsed[1].x);
    CHECK_EQ(120, parsed[1].y);
    CHECK_EQ(2, parsed[1].state);
    CHECK_EQ(1, parsed[1].id);

    // 2. 3-part split datagram
    const int recs[3] = {4, 4, 4};
    uint8_t dg[plat::touchpdu::kFrameBytes * 3];
    int sizes[3] = {0, 0, 0};
    const int parts = plat::splitTouchFrame(frame, recs, 3, dg, sizes);
    REQUIRE(parts == 3);
    r.reset();
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(0, r.feed(dg + plat::touchpdu::kFrameBytes, static_cast<size_t>(sizes[1]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(1, r.feed(dg + plat::touchpdu::kFrameBytes * 2, static_cast<size_t>(sizes[2]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(0U, r.dropped());

    // 3. Dropped middle part followed by recovery on next 0xC5 start record
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(0, r.feed(dg + plat::touchpdu::kFrameBytes * 2, static_cast<size_t>(sizes[2]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(1U, r.dropped());
    CHECK_EQ(1, r.feed(frame, sizeof(frame), msgs, plat::kTouchMaxMsgs));
}

TEST_CASE(testTouchTrackerPressMoveReleaseMultitouchAndPictureGate) {
    plat::TouchTracker tr(1.0, 1.0, 0.0, 0.0, 799, 479);
    plat::TouchEventOut ev[8];
    uint8_t frame[plat::touchpdu::kFrameBytes];
    plat::RawTouchContact c[2];

    // Pre-picture touch is blocked until finger lifts.
    tr.setPictureStarted(false);
    c[0].id = 0;
    c[0].state = 1;
    c[0].x = 100;
    c[0].y = 100;
    plat::buildTouchFrame(frame, c, 1, 1U, 0x00U);
    CHECK_EQ(0, tr.feed(frame, sizeof(frame), ev, 8));
    CHECK_EQ(0, tr.activeCount());

    tr.setPictureStarted(true);
    // Same finger moving while still blocked stays blocked until explicit up (state=3).
    c[0].state = 2;
    c[0].x = 120;
    plat::buildTouchFrame(frame, c, 1, 2U, 0x0CU);
    CHECK_EQ(0, tr.feed(frame, sizeof(frame), ev, 8));
    c[0].state = 3;
    plat::buildTouchFrame(frame, c, 1, 3U, 0x18U);
    CHECK_EQ(0, tr.feed(frame, sizeof(frame), ev, 8));

    // Fresh press works now.
    c[0].state = 1;
    c[0].x = 950;  // Clamped to 799
    c[0].y = 200;
    plat::buildTouchFrame(frame, c, 1, 4U, 0x24U);
    CHECK_EQ(1, tr.feed(frame, sizeof(frame), ev, 8));
    CHECK_EQ(static_cast<int>(plat::TouchEventOut::kPress), ev[0].action);
    CHECK_EQ(1, ev[0].n);
    CHECK_EQ(799, ev[0].p[0].x);
    CHECK_EQ(200, ev[0].p[0].y);

    // Duplicate seq0 is suppressed.
    CHECK_EQ(0, tr.feed(frame, sizeof(frame), ev, 8));

    // Repeated state=1 on contiguous seq treated as kMove.
    c[0].x = 400;
    c[0].y = 240;
    plat::buildTouchFrame(frame, c, 1, 5U, 0x30U);
    CHECK_EQ(1, tr.feed(frame, sizeof(frame), ev, 8));
    CHECK_EQ(static_cast<int>(plat::TouchEventOut::kMove), ev[0].action);
    CHECK_EQ(400, ev[0].p[0].x);

    // Second finger joins -> kPointerDown.
    c[0].state = 2;
    c[1].id = 1;
    c[1].state = 1;
    c[1].x = 500;
    c[1].y = 300;
    plat::buildTouchFrame(frame, c, 2, 6U, 0x3CU);
    CHECK_EQ(1, tr.feed(frame, sizeof(frame), ev, 8));
    CHECK_EQ(static_cast<int>(plat::TouchEventOut::kPointerDown), ev[0].action);
    CHECK_EQ(2, ev[0].n);
    CHECK_EQ(1, ev[0].index);

    // Finger 1 lifts -> kPointerUp.
    c[1].state = 3;
    plat::buildTouchFrame(frame, c, 2, 7U, 0x48U);
    CHECK_EQ(1, tr.feed(frame, sizeof(frame), ev, 8));
    CHECK_EQ(static_cast<int>(plat::TouchEventOut::kPointerUp), ev[0].action);
    CHECK_EQ(1, tr.activeCount());

    // Mid-gesture picture loss releases active finger at last position.
    tr.setPictureStarted(false);
    c[0].state = 2;
    c[0].x = 450;
    plat::buildTouchFrame(frame, c, 1, 8U, 0x54U);
    CHECK_EQ(1, tr.feed(frame, sizeof(frame), ev, 8));
    CHECK_EQ(static_cast<int>(plat::TouchEventOut::kRelease), ev[0].action);
    CHECK_EQ(400, ev[0].p[0].x);
    CHECK_EQ(0, tr.activeCount());
}

// =============================================================================================
// 2. vmost_client & CcsProtocol & CcsDecoder & MFL/AudioMaster
// =============================================================================================

TEST_CASE(testVmostClientParsingAndLoadStates) {
    const uint8_t data[4] = {0x11U, 0x22U, 0x33U, 0x44U};
    RawVmostMsg raw;
    memset(&raw, 0, sizeof(raw));
    raw.addr = 0x0210U;
    raw.fblock = 0xE5U;
    raw.inst = 0x01U;
    raw.fkt = 0xC20U;
    raw.op = plat::kMostOpStatus;
    raw.len = 4U;
    raw.data = data;

    plat::VmostMsgView view;
    CHECK(plat::parseVmostMsg(&raw, view));
    CHECK_EQ(static_cast<uint16_t>(0x0210U), view.addr);
    CHECK_EQ(static_cast<uint8_t>(0xE5U), view.fblock);
    CHECK_EQ(static_cast<uint8_t>(0x01U), view.inst);
    CHECK_EQ(static_cast<uint16_t>(0xC20U), view.fkt);
    CHECK_EQ(plat::kMostOpStatus, view.op);
    CHECK_EQ(static_cast<uint16_t>(4U), view.len);

    raw.op = 0x99U;
    CHECK(!plat::parseVmostMsg(&raw, view));
    CHECK(!plat::parseVmostMsg(NULL, view));

    plat::VmostMsgOut out;
    plat::buildVmostGet(out, 0x15U, 0x02U, 0x512U, data, 4U);
    CHECK_EQ(static_cast<uint16_t>(0xFFFFU), out.addr);
    CHECK_EQ(plat::kMostOpGet, out.op);
    CHECK_EQ(static_cast<uint8_t>(0x15U), out.fblock);
    CHECK_EQ(static_cast<uint16_t>(0x512U), out.fkt);

    // kNoDaemon for missing socket path
    plat::setVmostForTest("/tmp/nonexistent_vmost_sock_test_12345", NULL);
    plat::VmostClient client;
    CHECK_EQ(static_cast<int>(plat::VmostClient::kNoDaemon), static_cast<int>(client.load()));
    plat::setVmostForTest(NULL, NULL);

    // kNoSymbols for incomplete VmostApi override; kLoaded for complete override
    plat::VmostApi bad_api;
    client.setApiOverride(&bad_api);
    CHECK_EQ(static_cast<int>(plat::VmostClient::kNoSymbols), static_cast<int>(client.load()));
    const plat::VmostApi good_api = makeFakeVmostApi();
    client.setApiOverride(&good_api);
    CHECK_EQ(static_cast<int>(plat::VmostClient::kLoaded), static_cast<int>(client.load()));

#ifndef _WIN32
    // Bind a real UNIX socket in /tmp to verify kNoLibrary on missing .so
    const std::string sock_path = "/tmp/test_vmost_sock_" + dec(static_cast<uint64_t>(getpid()));
    unlink(sock_path.c_str());
    const int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd >= 0) {
        sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path.c_str());
        if (bind(sfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            plat::VmostClient lib_client;
            plat::setVmostForTest(sock_path.c_str(), "/tmp/nonexistent_vmostclient_lib.so.1");
            CHECK_EQ(static_cast<int>(plat::VmostClient::kNoLibrary),
                     static_cast<int>(lib_client.load()));
            plat::setVmostForTest(NULL, NULL);
        }
        close(sfd);
        unlink(sock_path.c_str());
    }
#endif
}

TEST_CASE(testCcsProtocolArbitrationAndTiming) {
    // Wait-2000ms mode (default)
    plat::CcsProtocol p(false);
    p.ccs35upAsked(0xFFFFFF00U);  // test 32-bit wrap
    CHECK(!p.olderDue(0xFFFFFFFFU));
    CHECK(p.olderDue(0xFFFFFF00U + 2000U));
    CHECK(!p.olderDue(0xFFFFFF00U + 2500U));  // asked once only

    // Immediate E5.01 query mode (for 2017 F20 LCI)
    plat::CcsProtocol imm(true);
    imm.ccs35upAsked(100U);
    CHECK(imm.olderDue(100U));
    CHECK(imm.accept(0x01U, 0xC20U));
    CHECK_EQ(static_cast<int>(plat::CcsProtocol::kOlder), static_cast<int>(imm.kind()));
    CHECK(!imm.accept(0x03U, 0xC46U));  // E5.03 ignored after locking E5.01

    plat::CcsProtocol newer(false);
    CHECK(newer.accept(0x03U, 0xC47U));
    CHECK_EQ(static_cast<int>(plat::CcsProtocol::kCcs35up), static_cast<int>(newer.kind()));
    CHECK(!newer.accept(0x01U, 0xC10U));
}

TEST_CASE(testCcsDecoderE501AndE503) {
    plat::CcsDecoder dec;
    plat::CcsEvent ev[8];

    // 1. E5.01 7-byte BE16 rotary (d[5] == 0x1E)
    const uint8_t r7_base[7] = {0x00U, 0x01U, 0x01U, 0xFFU, 0xFEU, 0x1EU, 0x00U};
    CHECK_EQ(0, dec.feed(0xE5U, 0x01U, 0xC10U, 0xCU, r7_base, 7U, ev, 8));  // baseline
    const uint8_t r7_wrap[7] = {0x00U, 0x01U, 0x02U, 0x00U, 0x02U, 0x1EU, 0x00U};
    CHECK_EQ(1, dec.feed(0xE5U, 0x01U, 0xC10U, 0xCU, r7_wrap, 7U, ev, 8));
    CHECK_EQ(static_cast<int>(plat::CcsEvent::kRotary), ev[0].kind);
    CHECK_EQ(4, ev[0].delta);
    // Overflow d[6] != 0 rebases silently
    const uint8_t r7_ovf[7] = {0x00U, 0x01U, 0x03U, 0x00U, 0x10U, 0x1EU, 0x01U};
    CHECK_EQ(0, dec.feed(0xE5U, 0x01U, 0xC10U, 0xCU, r7_ovf, 7U, ev, 8));

    // 2. E5.01 4-byte compact 8-bit rotary
    const uint8_t r4_base[4] = {0x00U, 0x01U, 0x01U, 0xFEU};
    CHECK_EQ(0, dec.feed(0xE5U, 0x01U, 0xC10U, 0xCU, r4_base, 4U, ev, 8));
    const uint8_t r4_step[4] = {0x00U, 0x01U, 0x02U, 0x02U};
    CHECK_EQ(1, dec.feed(0xE5U, 0x01U, 0xC10U, 0xCU, r4_step, 4U, ev, 8));
    CHECK_EQ(4, ev[0].delta);

    // 3. E5.01 0xC20 center push, 4-way tilt, and all 7 hard keys
    const uint8_t push_dn[7] = {0, 0, 1, 1, 0, 0x1EU, 1};
    CHECK_EQ(1, dec.feed(0xE5U, 0x01U, 0xC20U, 0xCU, push_dn, 7U, ev, 8));
    CHECK_EQ(static_cast<int>(plat::kCcsKeyCenter), static_cast<int>(ev[0].key));
    CHECK(ev[0].down);
    CHECK(dec.centerPressed(true));

    const uint8_t tilt_left[7] = {0, 0, 2, 1, 8, 0x1DU, 0};
    CHECK_EQ(1, dec.feed(0xE5U, 0x01U, 0xC20U, 0xCU, tilt_left, 7U, ev, 8));
    CHECK_EQ(static_cast<int>(plat::kCcsKeyLeft), static_cast<int>(ev[0].key));
    CHECK_EQ(hid::zbe3::kDirLeft, ev[0].dir_mask);
    CHECK(ev[0].down);

    const uint8_t tilt_up[7] = {0, 0, 3, 0, 0, 0x1DU, 0};
    CHECK_EQ(1, dec.feed(0xE5U, 0x01U, 0xC20U, 0xCU, tilt_up, 7U, ev, 8));
    CHECK(!ev[0].down);

    // MENU (0x01) + COM (0x40) + OPTION (0x04)
    const uint8_t hk_dn[7] = {0, 0, 4, 1, 0, 0x00U, 0x45U};
    CHECK_EQ(3, dec.feed(0xE5U, 0x01U, 0xC20U, 0xCU, hk_dn, 7U, ev, 8));
    CHECK_EQ(static_cast<uint8_t>(0x45U), dec.buttonMask(true));
    const uint8_t hk_up[7] = {0, 0, 5, 0, 0, 0x00U, 0x00U};
    CHECK_EQ(3, dec.feed(0xE5U, 0x01U, 0xC20U, 0xCU, hk_up, 7U, ev, 8));
    CHECK_EQ(static_cast<uint8_t>(0x00U), dec.buttonMask(true));

    // 4. E5.03 0xC46 rotary/tilt/push & 0xC47 normalized capacitive buttons
    const uint8_t c46_0[5] = {0, 0x00U, 0x10U, 0x00U, 0x00U};
    CHECK_EQ(0, dec.feed(0xE5U, 0x03U, 0xC46U, 0xCU, c46_0, 5U, ev, 8));
    const uint8_t c46_1[5] = {0, 0x00U, 0x13U, 0x01U, 0x04U};  // +3 steps, push, 4 o'clock -> Right
    CHECK_EQ(3, dec.feed(0xE5U, 0x03U, 0xC46U, 0xCU, c46_1, 5U, ev, 8));
    CHECK_EQ(3, ev[0].delta);
    CHECK_EQ(static_cast<int>(plat::kCcsKeyRight), static_cast<int>(ev[1].key));
    CHECK_EQ(static_cast<int>(plat::kCcsKeyCenter), static_cast<int>(ev[2].key));

    // NormalizePushButtons: 4=finger rest -> 0, 1/2/3 -> 1, 7 -> keep prev
    uint8_t prev[8] = {1, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t raw_btns[7] = {7, 4, 1, 2, 3, 0, 4};  // MENU kept(1), BACK rest(0), OPTION/COM/MEDIA pressed(1)
    uint8_t norm[8];
    memset(norm, 0, sizeof(norm));
    plat::normalizePushButtons(raw_btns, 7U, prev, norm);
    CHECK_EQ(static_cast<uint8_t>(1U), norm[0]);
    CHECK_EQ(static_cast<uint8_t>(0U), norm[1]);
    CHECK_EQ(static_cast<uint8_t>(1U), norm[2]);
    CHECK_EQ(static_cast<uint8_t>(1U), norm[3]);
    CHECK_EQ(static_cast<uint8_t>(1U), norm[4]);
    CHECK_EQ(static_cast<uint8_t>(0U), norm[5]);
}

TEST_CASE(testMflAndAudioMasterDecoders) {
    const uint8_t down[1] = {1U};
    const uint8_t up[1] = {0U};
    const uint8_t noinfo[1] = {7U};
    CHECK_EQ(1, plat::decodeTelephoneButton(msgView(0x15U, 0x02U, 0x400U, 0xCU, down, 1U)));
    CHECK_EQ(0, plat::decodeTelephoneButton(msgView(0x15U, 0x02U, 0x400U, 0xCU, up, 1U)));
    CHECK_EQ(-1, plat::decodeTelephoneButton(msgView(0x15U, 0x02U, 0x400U, 0xCU, noinfo, 1U)));

    CHECK_EQ(1, plat::decodePttButton(msgView(0x15U, 0x02U, 0x512U, 0xCU, down, 1U)));
    CHECK_EQ(0, plat::decodePttButton(msgView(0x15U, 0x02U, 0x512U, 0xCU, up, 1U)));

    const uint8_t vol_cs[2] = {2U, 3U};
    unsigned steps = 0U;
    uint8_t dir = 0U;
    CHECK_EQ(1, plat::decodeVolumeButton(msgView(0x15U, 0x0CU, 0xC01U, 0xCU, vol_cs, 2U),
                                         &steps, &dir));
    CHECK_EQ(3U, steps);
    CHECK_EQ(static_cast<uint8_t>(2U), dir);

    const uint8_t vol_mfl[4] = {0U, 0U, 1U, 2U};
    CHECK_EQ(1, plat::decodeVolumeButton(msgView(0x15U, 0x02U, 0x401U, 0xCU, vol_mfl, 4U),
                                         &steps, &dir));
    CHECK_EQ(2U, steps);
    CHECK_EQ(static_cast<uint8_t>(1U), dir);

    const uint8_t lvl_raw[5] = {0U, 0U, 25U, 0U, 64U};
    plat::VolumeLevel lvl;
    CHECK(plat::decodeVolumeLevel(msgView(0x20U, 0x00U, 0xC08U, 0xCU, lvl_raw, 5U), lvl));
    CHECK_EQ(25U, lvl.value);
    CHECK_EQ(0U, lvl.min);
    CHECK_EQ(64U, lvl.max);
}

// =============================================================================================
// 3. EvoKnob worker thread (fake VmostApi + socketpair) & EvoTouch localhost UDP worker
// =============================================================================================

TEST_CASE(testEvoKnobWorkerThreadWithFakeVmost) {
#ifdef _WIN32
    return;
#endif
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;

    KnobRecord rec;
    plat::EvoKnob knob;
    knob.setOwned(true);
    knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
    knob.setMflTelephoneCallback(&KnobRecord::onTel, &rec);
    knob.setMflPttCallback(&KnobRecord::onPtt, &rec);
    knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
    knob.setVolumeCallback(&KnobRecord::onVolStep, &rec);
    knob.setVolumeLevelCallback(&KnobRecord::onVolLevel, &rec);

    plat::EvoKnobConfig cfg;
    cfg.mode = plat::kInputForward;
    cfg.query_older_immediately = true;
    cfg.use_api_override = true;
    cfg.api_override = makeFakeVmostApi();
    REQUIRE(knob.start(cfg, &KnobRecord::onCcs, &rec));

    // Wait until filter-opening Gets complete (3 CCS35up + 2 E5.01 + 2 vol + 2 panel keys + 6 MFL + 1 AudioMaster = 16)
    const int64_t deadline = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < deadline) {
        {
            plat::LockGuard lock(fake.mutex);
            if (fake.sent_gets.size() >= 16U) {
                break;
            }
        }
        sleepMs(5);
    }
    {
        plat::LockGuard lock(fake.mutex);
        CHECK_EQ(16U, fake.sent_gets.size());
        CHECK_EQ(6U, fake.registered.size());
        bool saw_ptt_get = false;
        bool saw_audio_btn_get = false;
        bool saw_e501_rot = false;
        bool saw_e501_btn = false;
        for (size_t i = 0; i < fake.sent_gets.size(); ++i) {
            if (fake.sent_gets[i].fblock == 0x15U && fake.sent_gets[i].inst == 0x02U &&
                fake.sent_gets[i].fkt == 0x512U) {
                saw_ptt_get = true;
            }
            if (fake.sent_gets[i].fblock == 0x15U && fake.sent_gets[i].inst == 0x0CU &&
                fake.sent_gets[i].fkt == 0xC04U) {
                saw_audio_btn_get = true;
            }
            if (fake.sent_gets[i].fblock == 0xE5U && fake.sent_gets[i].inst == 0x01U &&
                fake.sent_gets[i].fkt == 0xC10U) {
                saw_e501_rot = true;
            }
            if (fake.sent_gets[i].fblock == 0xE5U && fake.sent_gets[i].inst == 0x01U &&
                fake.sent_gets[i].fkt == 0xC20U) {
                saw_e501_btn = true;
            }
        }
        CHECK(saw_ptt_get);
        CHECK(saw_audio_btn_get);
        CHECK(saw_e501_rot);
        CHECK(saw_e501_btn);
    }

    // Inject E5.01 push, MFL PTT, Volume, AudioMaster level, then drop ownership while button held.
    const uint8_t menu_dn[7] = {0, 0, 1, 1, 0, 0x00U, 0x01U};
    const uint8_t ptt_dn[1] = {1U};
    const uint8_t ptt_up[1] = {0U};
    const uint8_t vol[2] = {1U, 2U};
    const uint8_t lvl[5] = {0U, 0U, 30U, 0U, 64U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn, 7U));
    REQUIRE(fake.inject(0x15U, 0x02U, 0x512U, 0xCU, ptt_dn, 1U));
    REQUIRE(fake.inject(0x15U, 0x02U, 0x512U, 0xCU, ptt_up, 1U));
    REQUIRE(fake.inject(0x15U, 0x0CU, 0xC01U, 0xCU, vol, 2U));
    REQUIRE(fake.inject(0x20U, 0x00U, 0xC08U, 0xCU, lvl, 5U));

    const int64_t wait_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < wait_dl) {
        {
            plat::LockGuard lock(rec.mutex);
            if (!rec.zbe3.empty() && rec.ptt.size() >= 2U && !rec.vol_steps.empty() &&
                !rec.vol_levels.empty()) {
                break;
            }
        }
        sleepMs(5);
    }
    {
        plat::LockGuard lock(rec.mutex);
        REQUIRE(!rec.zbe3.empty());
        CHECK_EQ(hid::zbe3::kBtnMenu, rec.zbe3[0].button_mask);
        REQUIRE(rec.ptt.size() >= 2U);
        CHECK(rec.ptt[0]);
        CHECK(!rec.ptt[1]);
        REQUIRE(!rec.vol_steps.empty());
        CHECK_EQ(2U, rec.vol_steps[0].steps);
        REQUIRE(!rec.vol_levels.empty());
        CHECK_EQ(30U, rec.vol_levels[0].value);
    }

    // Losing ownership releases held MENU key automatically within ~100ms poll cycle.
    knob.setOwned(false);
    const int64_t rel_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < rel_dl) {
        {
            plat::LockGuard lock(rec.mutex);
            if (rec.zbe3.size() >= 2U) {
                break;
            }
        }
        sleepMs(5);
    }
    {
        plat::LockGuard lock(rec.mutex);
        REQUIRE(rec.zbe3.size() >= 2U);
        CHECK_EQ(static_cast<uint8_t>(0U), rec.zbe3[1].button_mask);
    }

    knob.stop();
    CHECK(fake.disconnect_called);
    g_fake_vmost = NULL;
}

TEST_CASE(testEvoTouchUdpWorkerAndTimeout) {
    TouchRecord rec;
    plat::EvoTouch touch;
    touch.setDisplaySize(800, 480);
    touch.setOwned(true);
    REQUIRE(touch.startUdpForTest(0, plat::kInputForward, &TouchRecord::cb, &rec));
    const uint16_t port = touch.boundUdpPort();
    REQUIRE(port > 0U);

    plat::UdpSocket sender;
    REQUIRE(sender.open(plat::Address::ipv4Loopback(0)));

    uint8_t frame[plat::touchpdu::kFrameBytes];
    plat::RawTouchContact c;
    c.id = 0;
    c.state = 1;
    c.x = 250;
    c.y = 180;
    plat::buildTouchFrame(frame, &c, 1, 1U, 0x10U);
    CHECK_EQ(static_cast<int>(plat::kIoOk),
             static_cast<int>(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port))));

    // Wait for kPress via UDP worker
    REQUIRE(rec.waitCount(1U) >= 1U);
    touch.stop();
    {
        plat::LockGuard lock(rec.mutex);
        REQUIRE(!rec.events.empty());
        CHECK_EQ(static_cast<int>(plat::TouchEventOut::kPress), rec.events[0].action);
        CHECK_EQ(250, rec.events[0].p[0].x);
        CHECK_EQ(180, rec.events[0].p[0].y);
    }

    // Timeout release check (synchronous test helper)
    TouchRecord rec2;
    plat::EvoTouch t2;
    t2.setDisplaySize(800, 480);
    t2.setOwned(true);
    t2.attachForTest(plat::kInputForward, &TouchRecord::cb, &rec2);
    t2.feedUdpPayload(frame, sizeof(frame), 0x7F000001U, 30501U, 1000U);
    t2.checkTimeoutForTest(1200U);
    {
        plat::LockGuard lock(rec2.mutex);
        CHECK_EQ(1U, rec2.events.size());
    }
    t2.checkTimeoutForTest(1400U);
    {
        plat::LockGuard lock(rec2.mutex);
        REQUIRE(rec2.events.size() == 2U);
        CHECK_EQ(static_cast<int>(plat::TouchEventOut::kRelease), rec2.events[1].action);
    }
}

// =============================================================================================
// 4. End-to-End EvoInputBridge + SessionServer + Encrypted EventChannel Loopback Client
// =============================================================================================

static uint64_t g_fake_ptt_ms = 0U;
static uint64_t fakePttClock() {
    return g_fake_ptt_ms;
}

static void pumpMs(plat::Reactor& reactor, int64_t ms) {
    const int64_t until = plat::monotonicMillis() + ms;
    while (plat::monotonicMillis() < until) {
        reactor.runOnce(5);
    }
}

TEST_CASE(testEvoInputBridgeE2eOverEncryptedEventChannel) {
#ifdef _WIN32
    return;
#endif
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;

    plat::Reactor reactor;
    REQUIRE(reactor.init());

    DetRng rng("evo-input-e2e");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));

    pairing::InMemoryPairingStore store;
    LoopbackPhone phone(reactor, "phone-e2e-ltsk", "11223344-5566-4777-8888-99AABBCCDDEE");
    phone.acc_id = identity.pairing_id;
    phone.acc_ltpk.assign(identity.keys.public_key, identity.keys.public_key + 32);
    REQUIRE(store.save(phone.id, phone.ltsk.public_key));

    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    const info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, cfg, identity, store, rng, sess_listener, media_handler,
                               NULL, srv_cfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0)));

    REQUIRE(phone.connectControl(plat::Address::ipv4Loopback(server.controlPort())));
    REQUIRE(phone.pairVerify());

    plat::UdpSocket phone_timing;
    REQUIRE(phone_timing.open(plat::Address::ipv4Loopback(0)));
    int64_t srv_event_port = 0;
    REQUIRE(phone.setupSession(phone_timing.port(), srv_event_port));
    REQUIRE(phone.connectEvent(plat::Address::ipv4Loopback(static_cast<uint16_t>(srv_event_port))));
    REQUIRE(server.hasEventConnection());

    ListenerRecord ui_listener;
    plat::EvoInputBridgeConfig br_cfg;
    br_cfg.display_width = 800;
    br_cfg.display_height = 480;
    br_cfg.menu_to_carplay = true;
    br_cfg.phone_to_idrive = false;
    plat::EvoInputBridge bridge(reactor, server, br_cfg, &ui_listener);

    plat::EvoKnob knob;
    plat::EvoTouch touch;
    bridge.attach(&knob, &touch);
    bridge.setOwned(true);

    plat::EvoKnobConfig kcfg;
    kcfg.mode = plat::kInputForward;
    kcfg.query_older_immediately = true;
    kcfg.use_api_override = true;
    kcfg.api_override = makeFakeVmostApi();
    REQUIRE(knob.start(kcfg, NULL, NULL));
    REQUIRE(touch.startUdpForTest(0, plat::kInputForward, NULL, NULL));

    // Wait for EvoKnob init Gets before injecting messages
    const int64_t knob_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < knob_dl) {
        {
            plat::LockGuard lock(fake.mutex);
            if (fake.sent_gets.size() >= 10U) break;
        }
        sleepMs(5);
    }

    // 1. E5.01 Rotary baseline + +2 detents -> 2 knob reports (+2 then 0)
    const uint8_t r_base[7] = {0, 1, 1, 0x00U, 0x10U, 0x1EU, 0x00U};
    const uint8_t r_plus2[7] = {0, 1, 2, 0x00U, 0x12U, 0x1EU, 0x00U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, r_base, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, r_plus2, 7U));

    // 2. E5.01 COM button press/release -> requestUI mobilephone:, no telephony report
    const uint8_t com_dn[7] = {0, 0, 1, 1, 0, 0x00U, 0x40U};
    const uint8_t com_up[7] = {0, 0, 2, 0, 0, 0x00U, 0x00U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, com_dn, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, com_up, 7U));

    // 3. E5.01 MEDIA button press/release -> requestUI nowplaying:, no media report
    const uint8_t med_dn[7] = {0, 0, 3, 1, 0, 0x00U, 0x08U};
    const uint8_t med_up[7] = {0, 0, 4, 0, 0, 0x00U, 0x00U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, med_dn, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, med_up, 7U));

    // 4. MFL PTT press -> requestSiri
    const uint8_t ptt_dn[1] = {1U};
    const uint8_t ptt_up[1] = {0U};
    REQUIRE(fake.inject(0x15U, 0x02U, 0x512U, 0xCU, ptt_dn, 1U));
    REQUIRE(fake.inject(0x15U, 0x02U, 0x512U, 0xCU, ptt_up, 1U));

    // 5. Real UDP touch press + release -> 2 touchscreen reports
    plat::UdpSocket touch_sender;
    REQUIRE(touch_sender.open(plat::Address::ipv4Loopback(0)));
    uint8_t tframe[plat::touchpdu::kFrameBytes];
    plat::RawTouchContact tc;
    tc.id = 0;
    tc.state = 1;
    tc.x = 321;
    tc.y = 222;
    plat::buildTouchFrame(tframe, &tc, 1, 1U, 0x00U);
    REQUIRE(touch_sender.sendTo(tframe, sizeof(tframe),
                                plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);

    tc.state = 3;
    plat::buildTouchFrame(tframe, &tc, 1, 2U, 0x0CU);
    REQUIRE(touch_sender.sendTo(tframe, sizeof(tframe),
                                plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);

    // Expect 8 commands on encrypted EventChannel:
    //   2 knob (wheel +2, 0), 2 requestUI (Phone, Now Playing),
    //   2 requestSiri (siriAction 2, 3), 2 touch (down, up)
    std::vector<bplist::Value> cmds;
    REQUIRE(phone.readEventCommands(8U, cmds, 3000));

    int knob_cnt = 0;
    int tel_cnt = 0;
    int media_cnt = 0;
    int touch_cnt = 0;
    int siri_cnt = 0;
    std::string apps;
    std::vector<int64_t> siri_actions;
    bool saw_wheel_plus2 = false;
    bool saw_touch_down_321_222 = false;
    bool saw_touch_up = false;

    for (size_t i = 0; i < cmds.size(); ++i) {
        const std::string type = strAt(cmds[i], "type");
        if (type == "requestSiri") {
            ++siri_cnt;
            const bplist::Value* p = cmds[i].find("params");
            REQUIRE(p != NULL);
            siri_actions.push_back(intAt(*p, "siriAction"));
        } else if (type == "requestUI") {
            const bplist::Value* p = cmds[i].find("params");
            REQUIRE(p != NULL);
            apps += strAt(*p, "url") + " ";
        } else if (type == "hidSendReport") {
            const std::string uid = strAt(cmds[i], "uuid");
            const bplist::Value* rep = cmds[i].find("hidReport");
            REQUIRE(rep != NULL && rep->isData());
            const Bytes& b = rep->asData();
            if (uid == "2a2a2a2b") {
                ++knob_cnt;
                REQUIRE(b.size() == 4U);
                if (static_cast<int8_t>(b[3]) == 2) {
                    saw_wheel_plus2 = true;
                }
            } else if (uid == "2a2a2a2d") {
                ++tel_cnt;
                REQUIRE(b.size() == 1U);
            } else if (uid == "2a2a2a2c") {
                ++media_cnt;
                REQUIRE(b.size() == 1U);
            } else if (uid == "2a2a2a2a") {
                ++touch_cnt;
                REQUIRE(b.size() == 12U);
                const uint16_t x = static_cast<uint16_t>(b[2] | (b[3] << 8));
                const uint16_t y = static_cast<uint16_t>(b[4] | (b[5] << 8));
                if (b[1] == 1U && x == 321U && y == 222U) {
                    saw_touch_down_321_222 = true;
                } else if (b[1] == 0U) {
                    saw_touch_up = true;
                }
            }
        }
    }

    CHECK_EQ(2, knob_cnt);
    CHECK(saw_wheel_plus2);
    CHECK_EQ(0, tel_cnt);
    CHECK_EQ(0, media_cnt);
    CHECK_EQ(std::string("mobilephone: nowplaying: "), apps);
    CHECK_EQ(2, siri_cnt);
    REQUIRE(siri_actions.size() == 2U);
    CHECK_EQ(static_cast<int64_t>(2), siri_actions[0]);
    CHECK_EQ(static_cast<int64_t>(3), siri_actions[1]);
    CHECK_EQ(2, touch_cnt);
    CHECK(saw_touch_down_321_222);
    CHECK(saw_touch_up);

    // 6. Test phone_to_idrive = true suppresses COM & MFL Tel, and setOwned(false) releases held touch & knob
    bridge.setPhoneToIdrive(true);
    hid::Zbe3Event com_ev;
    com_ev.button_mask = hid::zbe3::kBtnCom;
    bridge.handleZbe3(com_ev);
    bridge.handleHardKey(plat::kCcsKeyCom, true, "COM");
    bridge.handleMflTelephone(true);
    CHECK_EQ(0ULL, bridge.telephonyReportsSent());
    CHECK_EQ(0U, ui_listener.tel_keys);

    // Hold MENU and Touch down, then setOwned(false) -> sends zero knob + touch up on wire
    hid::Zbe3Event menu_ev;
    menu_ev.button_mask = hid::zbe3::kBtnMenu;
    bridge.handleZbe3(menu_ev);

    plat::TouchEventOut tdown;
    tdown.action = plat::TouchEventOut::kPress;
    tdown.n = 1;
    tdown.p[0].id = 0;
    tdown.p[0].x = 100;
    tdown.p[0].y = 100;
    bridge.handleTouch(tdown);
    CHECK(bridge.touchDown());

    bridge.setOwned(false);
    CHECK(!bridge.touchDown());
    CHECK(!bridge.lastKnobState().home);

    std::vector<bplist::Value> rel_cmds;
    REQUIRE(phone.readEventCommands(4U, rel_cmds, 2000));
    CHECK_EQ(4U, rel_cmds.size());

    // 7. Steering wheel voice key: a long hold stays iDrive's, a short press starts Siri on release.
    bridge.setOwned(true);
    bridge.setClockForTest(&fakePttClock);
    const uint64_t siri_before = bridge.siriRequestsSent();
    g_fake_ptt_ms = 1000U;
    bridge.handleMflPtt(true);
    g_fake_ptt_ms = 1000U + plat::EvoInputBridge::kPttLongPressMs;
    bridge.handleMflPtt(false);
    CHECK_EQ(siri_before, bridge.siriRequestsSent());
    g_fake_ptt_ms = 5000U;
    bridge.handleMflPtt(true);
    CHECK_EQ(siri_before, bridge.siriRequestsSent());  // nothing on the press itself
    g_fake_ptt_ms = 5200U;
    bridge.handleMflPtt(false);
    CHECK_EQ(siri_before + 1U, bridge.siriRequestsSent());
    bridge.handleMflPtt(false);  // a repeated release sends nothing more
    CHECK_EQ(siri_before + 1U, bridge.siriRequestsSent());
    std::vector<bplist::Value> ptt_cmds;
    REQUIRE(phone.readEventCommands(2U, ptt_cmds, 2000));
    CHECK_EQ(2U, ptt_cmds.size());

    // 8. Controller tilts (#20): a flick is one nudge with a full kNudgeMs at the end of the axis,
    // a held tilt repeats until it is let go.
    hid::Zbe3Event left;
    left.dir_mask = hid::zbe3::kDirLeft;
    const hid::Zbe3Event centred;
    uint64_t sent = bridge.knobReportsSent();
    const uint64_t pressed_at = bridge.lastPressMs();
    bridge.handleZbe3(left);
    bridge.handleZbe3(centred);
    CHECK_EQ(sent + 1U, bridge.knobReportsSent());  // still at the end of the axis
    CHECK_EQ(pressed_at, bridge.lastPressMs());     // moving is not pressing
    CHECK_EQ(-127, bridge.lastKnobState().x);
    pumpMs(reactor, 700);
    CHECK_EQ(sent + 2U, bridge.knobReportsSent());  // back to rest, no repeat
    CHECK_EQ(0, bridge.lastKnobState().x);

    sent = bridge.knobReportsSent();
    bridge.handleZbe3(left);
    pumpMs(reactor, 300);
    CHECK_EQ(sent + 2U, bridge.knobReportsSent());  // one nudge, no repeat yet
    pumpMs(reactor, 900);                           // repeats at 500 and 850 ms (next 1200)
    CHECK(bridge.knobReportsSent() >= sent + 4U && bridge.knobReportsSent() <= sent + 8U);
    bridge.handleZbe3(centred);
    pumpMs(reactor, 120);
    CHECK_EQ(0, bridge.lastKnobState().x);
    sent = bridge.knobReportsSent();
    pumpMs(reactor, 700);
    CHECK_EQ(sent, bridge.knobReportsSent());  // let go: nothing more

    // Turning the knob, or iDrive taking the controller, ends a held tilt.
    bridge.handleZbe3(left);
    hid::Zbe3Event turn;
    turn.rotary_delta = 1;
    bridge.handleZbe3(turn);
    CHECK_EQ(0, bridge.lastKnobState().x);
    bridge.handleZbe3(left);
    bridge.setOwned(false);
    CHECK_EQ(0, bridge.lastKnobState().x);
    sent = bridge.knobReportsSent();
    pumpMs(reactor, 700);
    CHECK_EQ(sent, bridge.knobReportsSent());

    knob.stop();
    touch.stop();
    bridge.detach();
    server.stop();
    g_fake_vmost = NULL;
}

// =============================================================================================
// 5. Barriers, cancelPosted, enqueue failure, reassembly, 0xC47/0xC4F, hard-key pairing, TSan
// =============================================================================================

#ifndef _WIN32
struct TestCondSignal {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool flag;

    TestCondSignal() : flag(false) {
        pthread_mutex_init(&mu, NULL);
        pthread_cond_init(&cv, NULL);
    }
    ~TestCondSignal() {
        pthread_cond_destroy(&cv);
        pthread_mutex_destroy(&mu);
    }
    void set() {
        pthread_mutex_lock(&mu);
        flag = true;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    void reset() {
        pthread_mutex_lock(&mu);
        flag = false;
        pthread_mutex_unlock(&mu);
    }
    bool isSet() {
        pthread_mutex_lock(&mu);
        const bool v = flag;
        pthread_mutex_unlock(&mu);
        return v;
    }
    void wait() {
        pthread_mutex_lock(&mu);
        while (!flag) {
            pthread_cond_wait(&cv, &mu);
        }
        pthread_mutex_unlock(&mu);
    }
};

struct BarrierCbState {
    TestCondSignal entered;
    TestCondSignal allow_return;
    TestCondSignal exited;
    TestCondSignal clearer_started;
    TestCondSignal clearer_returned;
    plat::Mutex count_mu;
    int calls;
    bool reentrant_clear;
    plat::EvoTouch* touch;
    plat::EvoKnob* knob;
    int which_knob_cb;  // 0=zbe3, 1=hard_key, 2=vol, 3=level, 4=tel, 5=ptt, 6=event

    BarrierCbState()
        : calls(0), reentrant_clear(false), touch(NULL), knob(NULL), which_knob_cb(0) {}

    static void touchCb(const plat::TouchEventOut& /*ev*/, void* user) {
        BarrierCbState* s = static_cast<BarrierCbState*>(user);
        {
            plat::LockGuard lock(s->count_mu);
            ++s->calls;
        }
        if (s->reentrant_clear && s->touch != NULL) {
            s->touch->setCallback(NULL, NULL);
            s->exited.set();
            return;
        }
        s->entered.set();
        s->allow_return.wait();
        s->exited.set();
    }

    void handleKnobEnter() {
        {
            plat::LockGuard lock(count_mu);
            ++calls;
        }
        if (reentrant_clear && knob != NULL) {
            switch (which_knob_cb) {
                case 0: knob->setZbe3Callback(NULL, NULL); break;
                case 1: knob->setHardKeyCallback(NULL, NULL); break;
                case 2: knob->setVolumeCallback(NULL, NULL); break;
                case 3: knob->setVolumeLevelCallback(NULL, NULL); break;
                case 4: knob->setMflTelephoneCallback(NULL, NULL); break;
                case 5: knob->setMflPttCallback(NULL, NULL); break;
                case 6: knob->setEventCallback(NULL, NULL); break;
            }
            exited.set();
            return;
        }
        entered.set();
        allow_return.wait();
        exited.set();
    }

    static void knobZbe3Cb(const hid::Zbe3Event& /*hw*/, void* user) {
        static_cast<BarrierCbState*>(user)->handleKnobEnter();
    }
    static void knobHardKeyCb(plat::CcsKey /*k*/, bool /*p*/, const char* /*n*/, void* user) {
        static_cast<BarrierCbState*>(user)->handleKnobEnter();
    }
    static void knobVolCb(unsigned /*steps*/, uint8_t /*dir*/, void* user) {
        static_cast<BarrierCbState*>(user)->handleKnobEnter();
    }
    static void knobLevelCb(const plat::VolumeLevel& /*lvl*/, void* user) {
        static_cast<BarrierCbState*>(user)->handleKnobEnter();
    }
    static void knobMflCb(bool /*pressed*/, void* user) {
        static_cast<BarrierCbState*>(user)->handleKnobEnter();
    }
    static void knobEventCb(const plat::CcsEvent& /*ev*/, void* user) {
        static_cast<BarrierCbState*>(user)->handleKnobEnter();
    }

    static void clearTouchThread(void* arg) {
        BarrierCbState* s = static_cast<BarrierCbState*>(arg);
        s->clearer_started.set();
        s->touch->setCallback(NULL, NULL);
        s->clearer_returned.set();
    }

    static void clearKnobThread(void* arg) {
        BarrierCbState* s = static_cast<BarrierCbState*>(arg);
        s->clearer_started.set();
        switch (s->which_knob_cb) {
            case 0: s->knob->setZbe3Callback(NULL, NULL); break;
            case 1: s->knob->setHardKeyCallback(NULL, NULL); break;
            case 2: s->knob->setVolumeCallback(NULL, NULL); break;
            case 3: s->knob->setVolumeLevelCallback(NULL, NULL); break;
            case 4: s->knob->setMflTelephoneCallback(NULL, NULL); break;
            case 5: s->knob->setMflPttCallback(NULL, NULL); break;
            case 6: s->knob->setEventCallback(NULL, NULL); break;
        }
        s->clearer_returned.set();
    }
};

void waitFakeGets(FakeVmostServer& fake, size_t target) {
    const int64_t dl = plat::monotonicMillis() + 3000;
    while (plat::monotonicMillis() < dl) {
        {
            plat::LockGuard lock(fake.mutex);
            if (fake.sent_gets.size() >= target) {
                return;
            }
        }
        sleepMs(1);
    }
}

void noopPostedTask(void* /*ctx*/) {}

struct ConcurrentEnqueueArgs {
    plat::EvoInputBridge* bridge;
    pthread_mutex_t* mu;
    pthread_cond_t* cv;
    int* ready_count;
    bool* go;
    unsigned steps;
    uint8_t dir;
    bool result;

    static void run(void* p) {
        ConcurrentEnqueueArgs* a = static_cast<ConcurrentEnqueueArgs*>(p);
        pthread_mutex_lock(a->mu);
        ++(*a->ready_count);
        pthread_cond_broadcast(a->cv);
        while (!(*a->go)) {
            pthread_cond_wait(a->cv, a->mu);
        }
        pthread_mutex_unlock(a->mu);
        a->result = a->bridge->submitVolumeStep(a->steps, a->dir);
    }
};

struct DisplayScaleWorkerArgs {
    plat::EvoTouch* touch;
    TestCondSignal start;
    TestCondSignal stop;
    int mode;  // 0 = scale/offset, 1 = displaySize

    static void run(void* p) {
        DisplayScaleWorkerArgs* a = static_cast<DisplayScaleWorkerArgs*>(p);
        a->start.wait();
        bool alt = false;
        while (!a->stop.isSet()) {
            alt = !alt;
            if (a->mode == 0) {
                if (alt) {
                    a->touch->setScaleOffset(2.0, 2.0, 1000.0, 1000.0);
                } else {
                    a->touch->setScaleOffset(1.0, 1.0, 0.0, 0.0);
                }
            } else {
                if (alt) {
                    a->touch->setDisplaySize(1200U, 720U);
                } else {
                    a->touch->setDisplaySize(800U, 480U);
                }
            }
            const int cnt = a->touch->activeCount();
            (void)cnt;
        }
    }
};

bool expectEventReports(LoopbackPhone& phone,
                        size_t expected_count,
                        std::vector<bplist::Value>& out_cmds) {
    return phone.readEventCommands(expected_count, out_cmds, 3000);
}

void injectKnobBarrierMsg(FakeVmostServer& fake, int kind, bool first) {
    const uint8_t menu_dn[7] = {0, 0, 1, 1, 0, 0x00U, 0x01U};
    const uint8_t menu_up[7] = {0, 0, 2, 0, 0, 0x00U, 0x00U};
    const uint8_t vol_dn[2] = {1U, 1U};
    const uint8_t lvl_msg[5] = {0U, 0U, 20U, 0U, 64U};
    const uint8_t btn_dn[1] = {1U};
    const uint8_t btn_up[1] = {0U};

    switch (kind) {
        case 0:
        case 1:
        case 6:
            REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, first ? menu_dn : menu_up, 7U));
            break;
        case 2:
            REQUIRE(fake.inject(0x15U, 0x0CU, 0xC01U, 0xCU, vol_dn, 2U));
            break;
        case 3:
            REQUIRE(fake.inject(0x20U, 0x00U, 0xC08U, 0xCU, lvl_msg, 5U));
            break;
        case 4:
            REQUIRE(fake.inject(0x15U, 0x02U, 0x400U, 0xCU, first ? btn_dn : btn_up, 1U));
            break;
        case 5:
            REQUIRE(fake.inject(0x15U, 0x02U, 0x512U, 0xCU, first ? btn_dn : btn_up, 1U));
            break;
    }
}
#endif  // !_WIN32

TEST_CASE(testTouchReassemblyAndMalformedIpv4Udp) {
    plat::RawTouchContact c;
    c.id = 0;
    c.state = 1;
    c.x = 320;
    c.y = 240;
    c.size = 10;

    uint8_t frame[plat::touchpdu::kFrameBytes];
    plat::buildTouchFrame(frame, &c, 1, 1U, 0xFAU);  // 12 recs: 0xFA..0xFF, 0x00..0x05

    const int recs[3] = {4, 4, 4};
    uint8_t dg[plat::touchpdu::kFrameBytes * 3];
    int sizes[3] = {0, 0, 0};
    REQUIRE(plat::splitTouchFrame(frame, recs, 3, dg, sizes) == 3);

    plat::TouchReassembler r;
    plat::TouchMsg msgs[plat::kTouchMaxMsgs];

    // 1. Sequence wrap from 0xFF to 0x00 across fragment boundary (part 0 has FA..FD, part 1 has FE..01).
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(0, r.feed(dg + plat::touchpdu::kFrameBytes, static_cast<size_t>(sizes[1]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(1, r.feed(dg + plat::touchpdu::kFrameBytes * 2, static_cast<size_t>(sizes[2]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(static_cast<uint8_t>(0xFAU), msgs[0].seq0);
    CHECK_EQ(static_cast<uint8_t>(0x05U), msgs[0].seq1);
    CHECK_EQ(0U, r.dropped());

    // 2. Out-of-order fragments: part 2 before part 1 -> dropped, then part 1 ignored, then recovery.
    r.reset();
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(0, r.feed(dg + plat::touchpdu::kFrameBytes * 2, static_cast<size_t>(sizes[2]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(1U, r.dropped());
    CHECK_EQ(0, r.feed(dg + plat::touchpdu::kFrameBytes, static_cast<size_t>(sizes[1]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(1, r.feed(frame, sizeof(frame), msgs, plat::kTouchMaxMsgs));

    // 3. Duplicate fragment -> seq != last_seq + 1 drops incomplete frame, next frame recovers.
    r.reset();
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(1U, r.dropped());
    CHECK_EQ(1, r.feed(frame, sizeof(frame), msgs, plat::kTouchMaxMsgs));

    // 4. Missing middle fragment followed by recovery on next frame.
    r.reset();
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(0, r.feed(dg + plat::touchpdu::kFrameBytes * 2, static_cast<size_t>(sizes[2]), msgs,
                       plat::kTouchMaxMsgs));
    CHECK_EQ(1U, r.dropped());
    CHECK_EQ(1, r.feed(frame, sizeof(frame), msgs, plat::kTouchMaxMsgs));

    // 5. Bad record header mid-frame increments dropped() and returns -1.
    r.reset();
    CHECK_EQ(0, r.feed(dg, static_cast<size_t>(sizes[0]), msgs, plat::kTouchMaxMsgs));
    uint8_t bad_rec[plat::touchpdu::kHeader + plat::touchpdu::kRecord];
    memcpy(bad_rec, dg + plat::touchpdu::kFrameBytes, sizeof(bad_rec));
    bad_rec[7] = static_cast<uint8_t>(sizeof(bad_rec) - 8U);
    bad_rec[plat::touchpdu::kHeader] = 0x01U;  // record[0] != 0x00
    CHECK_EQ(-1, r.feed(bad_rec, sizeof(bad_rec), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(1U, r.dropped());

    uint8_t bad_type[plat::touchpdu::kHeader + plat::touchpdu::kRecord];
    memcpy(bad_type, frame, sizeof(bad_type));
    bad_type[7] = static_cast<uint8_t>(sizeof(bad_type) - 8U);
    bad_type[plat::touchpdu::kHeader + 1] = 0x05U;  // (type & 0xC0) != 0xC0
    CHECK_EQ(-1, r.feed(bad_type, sizeof(bad_type), msgs, plat::kTouchMaxMsgs));

    // 6. More than 32 records (33 records) drops cleanly without buffer overflow.
    r.reset();
    const size_t n33 = plat::touchpdu::kHeader + plat::touchpdu::kRecord * 33U;
    Bytes long_frame(n33, 0U);
    long_frame[0] = 0xB0U;
    long_frame[1] = 0x04U;
    long_frame[2] = 0x80U;
    long_frame[3] = 0x02U;
    long_frame[6] = static_cast<uint8_t>(((n33 - 8U) >> 8) & 0xFFU);
    long_frame[7] = static_cast<uint8_t>((n33 - 8U) & 0xFFU);
    for (int i = 0; i < 33; ++i) {
        uint8_t* rec_p = &long_frame[plat::touchpdu::kHeader + plat::touchpdu::kRecord * i];
        rec_p[0] = 0x00U;
        rec_p[1] = (i == 0) ? 0xC5U : (i == 32 ? 0xC3U : 0xC1U);
        rec_p[2] = 0x40U;
        rec_p[3] = static_cast<uint8_t>(i);
    }
    CHECK_EQ(0, r.feed(&long_frame[0], long_frame.size(), msgs, plat::kTouchMaxMsgs));
    CHECK_EQ(1U, r.dropped());

    // 7. Malformed IPv4/UDP inputs to parseIpv4Udp.
    const uint8_t payload[4] = {0xB0U, 0x04U, 0x80U, 0x02U};
    plat::UdpView u;
    CHECK(!plat::parseIpv4Udp(NULL, 32U, u));

    Bytes base = buildIpv4Udp(0x7F000001U, 0x7F000001U, 30501U, 30567U, payload, sizeof(payload));
    // IHL < 20 (version=4, IHL=4 => 16 bytes)
    Bytes bad_ihl = base;
    bad_ihl[0] = 0x44U;
    CHECK(!plat::parseIpv4Udp(&bad_ihl[0], bad_ihl.size(), u));

    // UDP length < 8
    Bytes bad_ulen_small = base;
    bad_ulen_small[24] = 0U;
    bad_ulen_small[25] = 7U;
    CHECK(!plat::parseIpv4Udp(&bad_ulen_small[0], bad_ulen_small.size(), u));

    // UDP length > IP payload
    Bytes bad_ulen_big = base;
    bad_ulen_big[24] = 0U;
    bad_ulen_big[25] = 64U;
    CHECK(!plat::parseIpv4Udp(&bad_ulen_big[0], bad_ulen_big.size(), u));

    // Fragmented IPv4: MF bit and non-zero fragment offset
    const Bytes mf_frag = buildIpv4Udp(0x7F000001U, 0x7F000001U, 1U, 30567U, payload, 4U, 0x2000U);
    CHECK(!plat::parseIpv4Udp(&mf_frag[0], mf_frag.size(), u));
    const Bytes off_frag = buildIpv4Udp(0x7F000001U, 0x7F000001U, 1U, 30567U, payload, 4U, 0x0001U);
    CHECK(!plat::parseIpv4Udp(&off_frag[0], off_frag.size(), u));

    // Truncated datagram (total > n, and n < 20)
    CHECK(!plat::parseIpv4Udp(&base[0], base.size() - 1U, u));
    CHECK(!plat::parseIpv4Udp(&base[0], 19U, u));
}

TEST_CASE(testKnobC47C4fRealDecodeAndMalformedPayloads) {
    // 1. Real decode path through CcsDecoder::feed() and EvoKnob::onMessage() for 0xC47 and 0xC4F.
    for (int fkt_idx = 0; fkt_idx < 2; ++fkt_idx) {
        const uint16_t fkt = (fkt_idx == 0) ? 0xC47U : 0xC4FU;
        const uint16_t len = (fkt_idx == 0) ? 7U : 8U;

        plat::CcsDecoder dec;
        plat::CcsEvent ev[8];
        // Press MENU(1), rest BACK(4 -> 0), no-info OPTION(7 -> keeps 0)
        const uint8_t d1[8] = {1U, 4U, 7U, 0U, 0U, 0U, 0U, 0U};
        CHECK_EQ(1, dec.feed(0xE5U, 0x03U, fkt, 0xCU, d1, len, ev, 8));
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMenu), static_cast<int>(ev[0].key));
        CHECK(ev[0].down);
        // No-info(7) on MENU keeps pressed; 4 on COM (from 0) emits nothing; 2 on BACK presses BACK
        const uint8_t d2[8] = {7U, 2U, 0U, 4U, 0U, 0U, 0U, 0U};
        CHECK_EQ(1, dec.feed(0xE5U, 0x03U, fkt, 0xCU, d2, len, ev, 8));
        CHECK_EQ(static_cast<int>(plat::kCcsKeyBack), static_cast<int>(ev[0].key));
        CHECK(ev[0].down);
        // 4 on MENU (rest) releases MENU; 7 on BACK keeps BACK down
        const uint8_t d3[8] = {4U, 7U, 0U, 0U, 0U, 0U, 0U, 0U};
        CHECK_EQ(1, dec.feed(0xE5U, 0x03U, fkt, 0xCU, d3, len, ev, 8));
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMenu), static_cast<int>(ev[0].key));
        CHECK(!ev[0].down);
        // 0 on BACK releases BACK
        const uint8_t d4[8] = {0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
        CHECK_EQ(1, dec.feed(0xE5U, 0x03U, fkt, 0xCU, d4, len, ev, 8));
        CHECK_EQ(static_cast<int>(plat::kCcsKeyBack), static_cast<int>(ev[0].key));
        CHECK(!ev[0].down);

        // Full EvoKnob::onMessage() path with 0xC47 / 0xC4F
        KnobRecord rec;
        plat::EvoKnob knob;
        knob.setOwned(true);
        knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
        knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
        knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);

        knob.onMessage(msgView(0xE5U, 0x03U, fkt, 0xCU, d1, len));
        knob.onMessage(msgView(0xE5U, 0x03U, fkt, 0xCU, d2, len));
        knob.onMessage(msgView(0xE5U, 0x03U, fkt, 0xCU, d3, len));
        knob.onMessage(msgView(0xE5U, 0x03U, fkt, 0xCU, d4, len));

        REQUIRE(rec.hard_keys.size() == 4U);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMenu), static_cast<int>(rec.hard_keys[0].key));
        CHECK(rec.hard_keys[0].pressed);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyBack), static_cast<int>(rec.hard_keys[1].key));
        CHECK(rec.hard_keys[1].pressed);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMenu), static_cast<int>(rec.hard_keys[2].key));
        CHECK(!rec.hard_keys[2].pressed);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyBack), static_cast<int>(rec.hard_keys[3].key));
        CHECK(!rec.hard_keys[3].pressed);
    }

    // 2. Short, oversized, and malformed payloads across all handled message IDs (ASan coverage).
    KnobRecord mal_rec;
    plat::EvoKnob mal_knob;
    mal_knob.setOwned(true);
    mal_knob.setZbe3Callback(&KnobRecord::onZbe3, &mal_rec);
    mal_knob.setMflTelephoneCallback(&KnobRecord::onTel, &mal_rec);
    mal_knob.setMflPttCallback(&KnobRecord::onPtt, &mal_rec);
    mal_knob.setHardKeyCallback(&KnobRecord::onHardKey, &mal_rec);
    mal_knob.setVolumeCallback(&KnobRecord::onVolStep, &mal_rec);
    mal_knob.setVolumeLevelCallback(&KnobRecord::onVolLevel, &mal_rec);
    mal_knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &mal_rec);

    const uint8_t junk[16] = {
        0xFFU, 0x07U, 0xFFU, 0x09U, 0x00U, 0x00U, 0x00U, 0x00U,
        0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U
    };
    const uint8_t bad_lvl_bounds[5] = {0U, 0U, 10U, 20U, 20U};  // max <= min
    const uint8_t bad_lvl_low[5] = {0U, 0U, 5U, 10U, 50U};     // value < min
    const uint8_t bad_lvl_high[5] = {0U, 0U, 60U, 10U, 50U};   // value > max
    const uint8_t bad_vol_dir[4] = {3U, 1U, 0U, 1U};           // dir != 1 && dir != 2
    const uint8_t bad_mfl_val[1] = {2U};

    // Non-status ops & NULL payloads (including non-zero len with NULL data)
    mal_knob.onMessage(msgView(0xE5U, 0x03U, 0xC46U, 0xCU, NULL, 0U));
    mal_knob.onMessage(msgView(0xE5U, 0x03U, 0xC46U, 0xCU, NULL, 5U));
    mal_knob.onMessage(msgView(0xE5U, 0x03U, 0xC46U, 0xCU, junk, 4U));  // < 5
    mal_knob.onMessage(msgView(0xE5U, 0x03U, 0xC47U, 0xCU, NULL, 7U));
    mal_knob.onMessage(msgView(0xE5U, 0x03U, 0xC47U, 0xCU, junk, 0U));
    mal_knob.onMessage(msgView(0xE5U, 0x03U, 0xC4FU, 0xCU, junk, 12U)); // > 8
    mal_knob.onMessage(msgView(0xE5U, 0x03U, 0xC46U, 0x1U, junk, 5U));  // OpGet ignored
    mal_knob.onMessage(msgView(0x15U, 0x0CU, 0xC01U, 0xCU, junk, 1U));  // < 2
    mal_knob.onMessage(msgView(0x15U, 0x0CU, 0xC01U, 0xCU, bad_vol_dir, 2U));
    mal_knob.onMessage(msgView(0x15U, 0x02U, 0x401U, 0xCU, junk, 3U));  // < 4
    mal_knob.onMessage(msgView(0x15U, 0x02U, 0x401U, 0xCU, bad_vol_dir, 4U));
    mal_knob.onMessage(msgView(0x15U, 0x02U, 0x400U, 0xCU, NULL, 1U));
    mal_knob.onMessage(msgView(0x15U, 0x02U, 0x400U, 0xCU, bad_mfl_val, 1U));
    mal_knob.onMessage(msgView(0x15U, 0x02U, 0x512U, 0xCU, junk, 0U));
    mal_knob.onMessage(msgView(0x15U, 0x02U, 0x512U, 0xCU, bad_mfl_val, 1U));
    mal_knob.onMessage(msgView(0x20U, 0x00U, 0xC08U, 0xCU, junk, 4U));  // < 5
    mal_knob.onMessage(msgView(0x20U, 0x00U, 0xC08U, 0xCU, bad_lvl_bounds, 5U));
    mal_knob.onMessage(msgView(0x20U, 0x00U, 0xC08U, 0xCU, bad_lvl_low, 5U));
    mal_knob.onMessage(msgView(0x20U, 0x00U, 0xC08U, 0xCU, bad_lvl_high, 5U));

    // Separate knob for older E5.01 protocol malformed payloads (protocol locks onto E5.01)
    KnobRecord e501_rec;
    plat::EvoKnob e501_knob;
    e501_knob.setOwned(true);
    e501_knob.setHardKeyCallback(&KnobRecord::onHardKey, &e501_rec);
    e501_knob.setZbe3Callback(&KnobRecord::onZbe3, &e501_rec);
    e501_knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &e501_rec);
    e501_knob.onMessage(msgView(0xE5U, 0x01U, 0xC10U, 0xCU, NULL, 7U));
    e501_knob.onMessage(msgView(0xE5U, 0x01U, 0xC10U, 0xCU, junk, 3U));  // < 4
    e501_knob.onMessage(msgView(0xE5U, 0x01U, 0xC10U, 0xCU, junk, 7U));  // d[2]==0xFF
    e501_knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, junk, 6U));  // < 7
    e501_knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, junk, 7U));  // d[2]==0xFF

    CHECK(mal_rec.ccs.empty());
    CHECK(mal_rec.zbe3.empty());
    CHECK(mal_rec.tel.empty());
    CHECK(mal_rec.ptt.empty());
    CHECK(mal_rec.hard_keys.empty());
    CHECK(mal_rec.vol_steps.empty());
    CHECK(mal_rec.vol_levels.empty());
    CHECK(e501_rec.ccs.empty());
    CHECK(e501_rec.hard_keys.empty());
}

TEST_CASE(testKnobHardKeyPairingAndComToggle) {
    const uint8_t menu_dn[7] = {0, 0, 1, 1, 0, 0x00U, 0x01U};
    const uint8_t menu_up[7] = {0, 0, 2, 0, 0, 0x00U, 0x00U};
    const uint8_t med_dn[7] = {0, 0, 3, 1, 0, 0x00U, 0x08U};
    const uint8_t med_up[7] = {0, 0, 4, 0, 0, 0x00U, 0x00U};
    const uint8_t com_dn[7] = {0, 0, 5, 1, 0, 0x00U, 0x40U};
    const uint8_t com_up[7] = {0, 0, 6, 0, 0, 0x00U, 0x00U};

    // 1. Observe mode: press and release suppress BOTH press and release for all hard keys incl MEDIA.
    {
        KnobRecord rec;
        plat::EvoKnob knob;
        knob.setOwned(true);
        knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
        knob.attachForTest(plat::kInputObserve, &KnobRecord::onCcs, &rec);
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn, 7U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_up, 7U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, med_dn, 7U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, med_up, 7U));
        CHECK(rec.hard_keys.empty());
        CHECK(rec.ccs.empty());
    }

    // 2. Forward mode while not owned: MENU/COM suppressed cleanly (no unpaired release), MEDIA paired.
    {
        KnobRecord rec;
        plat::EvoKnob knob;
        knob.setOwned(false);
        knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
        knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
        knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);

        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn, 7U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_up, 7U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, com_dn, 7U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, com_up, 7U));
        CHECK(rec.hard_keys.empty());

        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, med_dn, 7U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, med_up, 7U));
        REQUIRE(rec.hard_keys.size() == 2U);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMedia), static_cast<int>(rec.hard_keys[0].key));
        CHECK(rec.hard_keys[0].pressed);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMedia), static_cast<int>(rec.hard_keys[1].key));
        CHECK(!rec.hard_keys[1].pressed);
        CHECK(rec.zbe3.empty());
    }

    // 3. Press started while not owned -> setOwned(true) -> release: no lone release on hard_key or zbe3.
    {
        KnobRecord rec;
        plat::EvoKnob knob;
        knob.setOwned(false);
        knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
        knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
        knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);

        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn, 7U));
        knob.setOwned(true);
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_up, 7U));
        CHECK(rec.hard_keys.empty());
        CHECK(rec.zbe3.empty());

        // MEDIA press started while !owned -> setOwned(true) -> release: paired hard_key, no lone zbe3 release.
        knob.setOwned(false);
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, med_dn, 7U));
        knob.setOwned(true);
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, med_up, 7U));
        REQUIRE(rec.hard_keys.size() == 2U);
        CHECK(rec.hard_keys[0].pressed);
        CHECK(!rec.hard_keys[1].pressed);
        CHECK(rec.zbe3.empty());
    }

    // 4. Ownership lost mid-hold: zbe3 releases on pollTurnForTest (once), hard_key pairs on physical release.
    {
        KnobRecord rec;
        plat::EvoKnob knob;
        knob.setOwned(true);
        knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
        knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
        knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);

        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn, 7U));
        REQUIRE(rec.zbe3.size() == 1U);
        CHECK_EQ(hid::zbe3::kBtnMenu, rec.zbe3[0].button_mask);

        knob.setOwned(false);
        knob.pollTurnForTest();
        REQUIRE(rec.zbe3.size() == 2U);
        CHECK_EQ(static_cast<uint8_t>(0U), rec.zbe3[1].button_mask);

        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_up, 7U));
        CHECK_EQ(2U, rec.zbe3.size());  // no duplicate zbe3 release
        REQUIRE(rec.hard_keys.size() == 2U);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMenu), static_cast<int>(rec.hard_keys[0].key));
        CHECK(rec.hard_keys[0].pressed);
        CHECK_EQ(static_cast<int>(plat::kCcsKeyMenu), static_cast<int>(rec.hard_keys[1].key));
        CHECK(!rec.hard_keys[1].pressed);
    }

    // 5. COM phone_to_idrive toggled mid-hold keeps COM release unblocked, and replacing hard_key_cb drops old down state.
    {
        KnobRecord rec;
        plat::EvoKnob knob;
        knob.setOwned(true);
        knob.setPhoneToIdrive(false);
        knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
        knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
        knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);

        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, com_dn, 7U));
        REQUIRE(rec.zbe3.size() == 1U);
        CHECK_EQ(hid::zbe3::kBtnCom, rec.zbe3[0].button_mask);

        knob.setPhoneToIdrive(true);
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, com_up, 7U));
        REQUIRE(rec.zbe3.size() == 2U);
        CHECK_EQ(static_cast<uint8_t>(0U), rec.zbe3[1].button_mask);
        REQUIRE(rec.hard_keys.size() == 2U);
        CHECK(rec.hard_keys[0].pressed);
        CHECK(!rec.hard_keys[1].pressed);

        // Replacing hard_key callback mid-hold must not give new observer an unpaired release.
        KnobRecord rec2;
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn, 7U));
        knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec2);
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, 0xCU, menu_up, 7U));
        CHECK(rec2.hard_keys.empty());
    }
}

TEST_CASE(testEvoKnobAndEvoTouchCallbackBarriers) {
#ifdef _WIN32
    return;
#endif
    // 1. EvoTouch UDP worker barrier: clear waits for blocked cb, ignores subsequent frames, and supports re-entrancy.
    {
        plat::EvoTouch touch;
        touch.setDisplaySize(800, 480);
        touch.setOwned(true);

        BarrierCbState state;
        state.touch = &touch;
        REQUIRE(touch.startUdpForTest(0, plat::kInputForward, &BarrierCbState::touchCb, &state));
        const uint16_t port = touch.boundUdpPort();
        REQUIRE(port > 0U);

        plat::UdpSocket sender;
        REQUIRE(sender.open(plat::Address::ipv4Loopback(0)));

        uint8_t frame[plat::touchpdu::kFrameBytes];
        plat::RawTouchContact c;
        c.id = 0;
        c.state = 1;
        c.x = 120;
        c.y = 220;
        plat::buildTouchFrame(frame, &c, 1, 1U, 0x00U);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);

        state.entered.wait();

        plat::Thread clearer;
        REQUIRE(clearer.start(&BarrierCbState::clearTouchThread, &state));
        state.clearer_started.wait();
        // Callback has not returned yet; clearer must still be blocked on the barrier.
        CHECK(!state.exited.isSet());
        CHECK(!state.clearer_returned.isSet());

        state.allow_return.set();
        state.clearer_returned.wait();
        clearer.join();
        CHECK(state.exited.isSet());

        // Keep sending frames while callback is NULL, then install TouchRecord and send a fresh frame.
        c.state = 3;
        plat::buildTouchFrame(frame, &c, 1, 2U, 0x0CU);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);

        TouchRecord post_rec;
        touch.setCallback(&TouchRecord::cb, &post_rec);
        c.state = 1;
        c.x = 300;
        c.y = 310;
        plat::buildTouchFrame(frame, &c, 1, 3U, 0x18U);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);
        REQUIRE(post_rec.waitCount(1U) >= 1U);

        {
            plat::LockGuard lock(state.count_mu);
            CHECK_EQ(1, state.calls);
        }

        // Re-entrant clear from inside EvoTouch callback on UDP worker thread does not deadlock.
        BarrierCbState re_state;
        re_state.touch = &touch;
        re_state.reentrant_clear = true;
        touch.setCallback(&BarrierCbState::touchCb, &re_state);
        c.state = 3;
        plat::buildTouchFrame(frame, &c, 1, 4U, 0x24U);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);
        re_state.exited.wait();

        touch.stop();
    }

    // 2. EvoKnob worker barriers across callback kinds + re-entrant clear.
    for (int kind = 0; kind < 7; ++kind) {
        FakeVmostServer fake;
        REQUIRE(fake.init());
        g_fake_vmost = &fake;

        plat::EvoKnob knob;
        knob.setOwned(true);

        BarrierCbState state;
        state.knob = &knob;
        state.which_knob_cb = kind;

        plat::EvoKnobConfig kcfg;
        kcfg.mode = plat::kInputForward;
        kcfg.query_older_immediately = true;
        kcfg.use_api_override = true;
        kcfg.api_override = makeFakeVmostApi();

        plat::EvoKnob::EventCallback init_ecb = NULL;
        void* init_euser = NULL;
        switch (kind) {
            case 0: knob.setZbe3Callback(&BarrierCbState::knobZbe3Cb, &state); break;
            case 1: knob.setHardKeyCallback(&BarrierCbState::knobHardKeyCb, &state); break;
            case 2: knob.setVolumeCallback(&BarrierCbState::knobVolCb, &state); break;
            case 3: knob.setVolumeLevelCallback(&BarrierCbState::knobLevelCb, &state); break;
            case 4: knob.setMflTelephoneCallback(&BarrierCbState::knobMflCb, &state); break;
            case 5: knob.setMflPttCallback(&BarrierCbState::knobMflCb, &state); break;
            case 6:
                init_ecb = &BarrierCbState::knobEventCb;
                init_euser = &state;
                break;
        }
        REQUIRE(knob.start(kcfg, init_ecb, init_euser));
        waitFakeGets(fake, 10U);

        injectKnobBarrierMsg(fake, kind, true);
        state.entered.wait();

        plat::Thread clearer;
        REQUIRE(clearer.start(&BarrierCbState::clearKnobThread, &state));
        state.clearer_started.wait();
        CHECK(!state.exited.isSet());
        CHECK(!state.clearer_returned.isSet());

        state.allow_return.set();
        state.clearer_returned.wait();
        clearer.join();
        CHECK(state.exited.isSet());

        // Inject another matching message while cleared, then a different sentinel message to wait on.
        injectKnobBarrierMsg(fake, kind, false);
        BarrierCbState sentinel;
        sentinel.knob = &knob;
        sentinel.allow_return.set();
        const int sentinel_kind = (kind == 2) ? 3 : 2;
        if (sentinel_kind == 2) {
            knob.setVolumeCallback(&BarrierCbState::knobVolCb, &sentinel);
        } else {
            knob.setVolumeLevelCallback(&BarrierCbState::knobLevelCb, &sentinel);
        }
        injectKnobBarrierMsg(fake, sentinel_kind, true);
        sentinel.exited.wait();

        {
            plat::LockGuard lock(state.count_mu);
            CHECK_EQ(1, state.calls);
        }

        // Re-entrant clear on worker thread for zbe3 (0) and hard_key (1).
        if (kind == 0 || kind == 1) {
            BarrierCbState re_state;
            re_state.knob = &knob;
            re_state.which_knob_cb = kind;
            re_state.reentrant_clear = true;
            if (kind == 0) {
                knob.setZbe3Callback(&BarrierCbState::knobZbe3Cb, &re_state);
            } else {
                knob.setHardKeyCallback(&BarrierCbState::knobHardKeyCb, &re_state);
            }
            const uint8_t opt_dn[7] = {0, 0, 3, 1, 0, 0x00U, 0x04U};
            const uint8_t rot1[7] = {0, 1, 1, 0x00U, 0x10U, 0x1EU, 0x00U};
            const uint8_t rot2[7] = {0, 1, 2, 0x00U, 0x11U, 0x1EU, 0x00U};
            if (kind == 1) {
                REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, opt_dn, 7U));
            } else {
                REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, rot1, 7U));
                REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, rot2, 7U));
            }
            re_state.exited.wait();
        }

        knob.stop();
        g_fake_vmost = NULL;
    }
}

TEST_CASE(testBridgeDetachDestroyWhileWorkersBusyAndCancelPosted) {
#ifdef _WIN32
    return;
#endif
    plat::Reactor reactor;
    REQUIRE(reactor.init());

    DetRng rng("evo-barrier-cancel");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));
    pairing::InMemoryPairingStore store;
    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    const info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, cfg, identity, store, rng, sess_listener, media_handler,
                               NULL, srv_cfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0)));

    // 1. cancelPosted with a drain task pending in Reactor queue when bridge is destroyed (ASan check).
    {
        ListenerRecord listener;
        plat::EvoInputBridge* bridge =
            new plat::EvoInputBridge(reactor, server, plat::EvoInputBridgeConfig(), &listener);
        REQUIRE(bridge->submitVolumeStep(3U, 1U));
        REQUIRE(bridge->submitHardKey(plat::kCcsKeyMenu, true, "MENU"));
        delete bridge;
        // Pending drain task must have been cancelled; running the reactor must not touch freed bridge.
        CHECK_EQ(0, reactor.runOnce(0));
        CHECK(listener.vol_steps.empty());
        CHECK(listener.ui_keys.empty());
    }

    // 2. detach() and ~EvoInputBridge() while EvoKnob and EvoTouch workers are actively running (not stopped first).
    for (int mode = 0; mode < 2; ++mode) {
        FakeVmostServer fake;
        REQUIRE(fake.init());
        g_fake_vmost = &fake;

        ListenerRecord listener;
        plat::EvoInputBridge* bridge =
            new plat::EvoInputBridge(reactor, server, plat::EvoInputBridgeConfig(), &listener);
        plat::EvoKnob knob;
        plat::EvoTouch touch;
        bridge->attach(&knob, &touch);
        bridge->setOwned(true);

        plat::EvoKnobConfig kcfg;
        kcfg.mode = plat::kInputForward;
        kcfg.query_older_immediately = true;
        kcfg.use_api_override = true;
        kcfg.api_override = makeFakeVmostApi();
        REQUIRE(knob.start(kcfg, NULL, NULL));
        REQUIRE(touch.startUdpForTest(0, plat::kInputForward, NULL, NULL));
        waitFakeGets(fake, 10U);

        plat::UdpSocket sender;
        REQUIRE(sender.open(plat::Address::ipv4Loopback(0)));
        uint8_t frame[plat::touchpdu::kFrameBytes];
        plat::RawTouchContact c;
        c.id = 0;
        c.state = 1;
        c.x = 150;
        c.y = 150;

        for (int i = 0; i < 20; ++i) {
            const uint8_t rot[7] = {0, 1, static_cast<uint8_t>(i + 1), 0x00U,
                                    static_cast<uint8_t>(0x10U + i), 0x1EU, 0x00U};
            REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, rot, 7U));
            plat::buildTouchFrame(frame, &c, 1, static_cast<uint8_t>(i + 1),
                                  static_cast<uint8_t>((i * 12) & 0xFF));
            REQUIRE(sender.sendTo(frame, sizeof(frame),
                                  plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);
        }

        // Pump reactor briefly so some events arrive, then detach/destroy while workers are still active.
        reactor.runOnce(10);

        // Keep feeding input right up to and around detach/delete without stopping workers first.
        const uint8_t rot_more[7] = {0, 1, 25, 0x00U, 0x30U, 0x1EU, 0x00U};
        REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, rot_more, 7U));
        plat::buildTouchFrame(frame, &c, 1, 25U, 0xF0U);
        REQUIRE(sender.sendTo(frame, sizeof(frame),
                              plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);

        if (mode == 0) {
            bridge->detach();
            // Workers are STILL running; inject more input to verify detached bridge receives nothing.
            const uint8_t rot_after[7] = {0, 1, 26, 0x00U, 0x32U, 0x1EU, 0x00U};
            REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, rot_after, 7U));
            delete bridge;
        } else {
            // Destroy directly without prior detach() while workers still run.
            delete bridge;
        }

        reactor.runOnce(0);
        knob.stop();
        touch.stop();
        g_fake_vmost = NULL;
    }

    server.stop();
}

TEST_CASE(testBridgeEnqueueWhenReactorPostFailsConcurrentProducers) {
#ifdef _WIN32
    return;
#endif
    plat::Reactor reactor;
    REQUIRE(reactor.init());

    DetRng rng("evo-enqueue-fail");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));
    pairing::InMemoryPairingStore store;
    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    const info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, cfg, identity, store, rng, sess_listener, media_handler,
                               NULL, srv_cfg);

    ListenerRecord listener;
    plat::EvoInputBridge bridge(reactor, server, plat::EvoInputBridgeConfig(), &listener);

    // The wheel's telephone key is told once per press, and only while CarPlay has the screen.
    bridge.handleMflTelephone(true);
    bridge.handleMflTelephone(false);
    CHECK_EQ(0U, listener.tel_keys);
    bridge.setOwned(true);
    bridge.handleMflTelephone(true);
    bridge.handleMflTelephone(true);
    bridge.handleMflTelephone(false);
    CHECK_EQ(1U, listener.tel_keys);
    bridge.setOwned(false);

    // 1. Fill Reactor posted queue completely so both concurrent producers fail Reactor::post().
    for (size_t i = 0; i < plat::Reactor::kMaxPostedTasks; ++i) {
        REQUIRE(reactor.post(&noopPostedTask, NULL));
    }
    CHECK(!reactor.post(&noopPostedTask, NULL));

    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    int ready = 0;
    bool go = false;

    ConcurrentEnqueueArgs a1;
    a1.bridge = &bridge;
    a1.mu = &mu;
    a1.cv = &cv;
    a1.ready_count = &ready;
    a1.go = &go;
    a1.steps = 11U;
    a1.dir = 1U;
    a1.result = true;

    ConcurrentEnqueueArgs a2 = a1;
    a2.steps = 22U;
    a2.dir = 2U;

    plat::Thread t1;
    plat::Thread t2;
    REQUIRE(t1.start(&ConcurrentEnqueueArgs::run, &a1));
    REQUIRE(t2.start(&ConcurrentEnqueueArgs::run, &a2));

    pthread_mutex_lock(&mu);
    while (ready < 2) {
        pthread_cond_wait(&cv, &mu);
    }
    go = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);

    t1.join();
    t2.join();

    CHECK(!a1.result);
    CHECK(!a2.result);

    // Drain all dummy tasks: neither failed submission may be stranded in queue_.
    while (reactor.runOnce(0) > 0) {
    }
    CHECK(listener.vol_steps.empty());

    // Subsequent valid submission must succeed and deliver cleanly.
    REQUIRE(bridge.submitVolumeStep(42U, 1U));
    while (reactor.runOnce(0) > 0) {
    }
    REQUIRE(listener.vol_steps.size() == 1U);
    CHECK_EQ(42U, listener.vol_steps[0].steps);
    CHECK_EQ(static_cast<uint8_t>(1U), listener.vol_steps[0].dir);

    // 2. One slot free: two concurrent producers coalesce into one Reactor::post() and both arrive.
    listener.vol_steps.clear();
    for (size_t i = 0; i + 1U < plat::Reactor::kMaxPostedTasks; ++i) {
        REQUIRE(reactor.post(&noopPostedTask, NULL));
    }
    ready = 0;
    go = false;
    a1.result = false;
    a2.result = false;
    REQUIRE(t1.start(&ConcurrentEnqueueArgs::run, &a1));
    REQUIRE(t2.start(&ConcurrentEnqueueArgs::run, &a2));

    pthread_mutex_lock(&mu);
    while (ready < 2) {
        pthread_cond_wait(&cv, &mu);
    }
    go = true;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);

    t1.join();
    t2.join();

    CHECK(a1.result);
    CHECK(a2.result);

    while (reactor.runOnce(0) > 0) {
    }
    CHECK_EQ(2U, listener.vol_steps.size());

    pthread_cond_destroy(&cv);
    pthread_mutex_destroy(&mu);
}

TEST_CASE(testBridgeFocusLossHidBytesAndWorkerTouchPath) {
#ifdef _WIN32
    return;
#endif
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;

    plat::Reactor reactor;
    REQUIRE(reactor.init());

    DetRng rng("evo-focus-loss");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));
    pairing::InMemoryPairingStore store;
    LoopbackPhone phone(reactor, "phone-focus", "11223344-5566-4777-8888-99AABBCCDDEF");
    phone.acc_id = identity.pairing_id;
    phone.acc_ltpk.assign(identity.keys.public_key, identity.keys.public_key + 32);
    REQUIRE(store.save(phone.id, phone.ltsk.public_key));

    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    const info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, cfg, identity, store, rng, sess_listener, media_handler,
                               NULL, srv_cfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0)));

    REQUIRE(phone.connectControl(plat::Address::ipv4Loopback(server.controlPort())));
    REQUIRE(phone.pairVerify());
    plat::UdpSocket phone_timing;
    REQUIRE(phone_timing.open(plat::Address::ipv4Loopback(0)));
    int64_t srv_event_port = 0;
    REQUIRE(phone.setupSession(phone_timing.port(), srv_event_port));
    REQUIRE(phone.connectEvent(plat::Address::ipv4Loopback(static_cast<uint16_t>(srv_event_port))));

    ListenerRecord ui_listener;
    plat::EvoInputBridgeConfig br_cfg;
    br_cfg.display_width = 800;
    br_cfg.display_height = 480;
    plat::EvoInputBridge bridge(reactor, server, br_cfg, &ui_listener);

    plat::EvoKnob knob;
    plat::EvoTouch touch;
    bridge.attach(&knob, &touch);
    bridge.setOwned(true);

    plat::EvoKnobConfig kcfg;
    kcfg.mode = plat::kInputForward;
    kcfg.query_older_immediately = true;
    kcfg.use_api_override = true;
    kcfg.api_override = makeFakeVmostApi();
    REQUIRE(knob.start(kcfg, NULL, NULL));
    REQUIRE(touch.startUdpForTest(0, plat::kInputForward, NULL, NULL));
    waitFakeGets(fake, 10U);

    // 1. Hold MENU + center PUSH + UDP touch contact while owned.
    const uint8_t menu_dn[7] = {0, 0, 1, 1, 0, 0x00U, 0x01U};
    const uint8_t push_dn[7] = {0, 0, 2, 1, 0, 0x1EU, 0x01U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, push_dn, 7U));

    plat::UdpSocket sender;
    REQUIRE(sender.open(plat::Address::ipv4Loopback(0)));
    uint8_t frame[plat::touchpdu::kFrameBytes];
    plat::RawTouchContact tc;
    tc.id = 0;
    tc.state = 1;
    tc.x = 321;
    tc.y = 222;
    plat::buildTouchFrame(frame, &tc, 1, 1U, 0x00U);
    REQUIRE(sender.sendTo(frame, sizeof(frame),
                          plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);

    std::vector<bplist::Value> press_cmds;
    REQUIRE(expectEventReports(phone, 3U, press_cmds));
    CHECK_EQ(2ULL, bridge.knobReportsSent());
    CHECK_EQ(1ULL, bridge.touchReportsSent());
    CHECK(bridge.touchDown());
    CHECK(bridge.lastPressMs() > 0U);

    // 2. Focus loss produces exact zero knob report (2a2a2a2b) and exact touch-up report (2a2a2a2a).
    bridge.setOwned(false);
    std::vector<bplist::Value> rel_cmds;
    REQUIRE(expectEventReports(phone, 2U, rel_cmds));
    CHECK_EQ(3ULL, bridge.knobReportsSent());
    CHECK_EQ(2ULL, bridge.touchReportsSent());
    CHECK(!bridge.touchDown());

    bool saw_knob_release = false;
    bool saw_touch_release = false;
    for (size_t i = 0; i < rel_cmds.size(); ++i) {
        CHECK_EQ(std::string("hidSendReport"), strAt(rel_cmds[i], "type"));
        const std::string uid = strAt(rel_cmds[i], "uuid");
        const bplist::Value* rep = rel_cmds[i].find("hidReport");
        REQUIRE(rep != NULL && rep->isData());
        const Bytes& b = rep->asData();
        if (uid == "2a2a2a2b") {
            saw_knob_release = true;
            REQUIRE(b.size() == 4U);
            CHECK_EQ(static_cast<uint8_t>(0x00U), b[0]);
            CHECK_EQ(static_cast<uint8_t>(0x00U), b[1]);
            CHECK_EQ(static_cast<uint8_t>(0x00U), b[2]);
            CHECK_EQ(static_cast<uint8_t>(0x00U), b[3]);
        } else if (uid == "2a2a2a2a") {
            saw_touch_release = true;
            REQUIRE(b.size() == 12U);
            CHECK_EQ(static_cast<uint8_t>(0x00U), b[0]);
            CHECK_EQ(static_cast<uint8_t>(0x00U), b[1]);  // down = 0
            CHECK_EQ(static_cast<uint8_t>(321U & 0xFFU), b[2]);
            CHECK_EQ(static_cast<uint8_t>((321U >> 8) & 0xFFU), b[3]);
            CHECK_EQ(static_cast<uint8_t>(222U & 0xFFU), b[4]);
            CHECK_EQ(static_cast<uint8_t>((222U >> 8) & 0xFFU), b[5]);
            CHECK_EQ(static_cast<uint8_t>(0x01U), b[6]);  // slot 1 id
            for (size_t k = 7U; k < 12U; ++k) {
                CHECK_EQ(static_cast<uint8_t>(0x00U), b[k]);
            }
        }
    }
    CHECK(saw_knob_release);
    CHECK(saw_touch_release);

    // 3. While not owned, further input + physical releases produce zero HID reports.
    const uint8_t rot_step[7] = {0, 1, 1, 0x00U, 0x10U, 0x1EU, 0x00U};
    const uint8_t rot_step2[7] = {0, 1, 2, 0x00U, 0x14U, 0x1EU, 0x00U};
    const uint8_t menu_up[7] = {0, 0, 3, 0, 0, 0x00U, 0x00U};
    const uint8_t push_up[7] = {0, 0, 4, 0, 0, 0x1EU, 0x00U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, rot_step, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC10U, 0xCU, rot_step2, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, menu_up, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, push_up, 7U));

    tc.state = 2;
    tc.x = 350;
    tc.y = 230;
    plat::buildTouchFrame(frame, &tc, 1, 2U, 0x0CU);
    REQUIRE(sender.sendTo(frame, sizeof(frame),
                          plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);
    tc.state = 3;
    plat::buildTouchFrame(frame, &tc, 1, 3U, 0x18U);
    REQUIRE(sender.sendTo(frame, sizeof(frame),
                          plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);

    // Wait until EvoTouch worker finished processing frames 2 and 3.
    const int64_t up_dl = plat::monotonicMillis() + 2000;
    while ((touch.touchPdusReceived() < 3U || touch.activeCount() > 0) &&
           plat::monotonicMillis() < up_dl) {
        sleepMs(1);
    }
    REQUIRE(touch.touchPdusReceived() >= 3U);

    // 4. Press started while NOT owned -> regain ownership -> move/release -> no spurious press, no lone release.
    const uint8_t menu_dn2[7] = {0, 0, 5, 1, 0, 0x00U, 0x01U};
    const uint8_t push_dn2[7] = {0, 0, 6, 1, 0, 0x1EU, 0x01U};
    const uint8_t lvl_fence[5] = {0U, 0U, 25U, 0U, 64U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, menu_dn2, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, push_dn2, 7U));
    REQUIRE(fake.inject(0x20U, 0x00U, 0xC08U, 0xCU, lvl_fence, 5U));

    const int64_t fence_dl = plat::monotonicMillis() + 2000;
    while (ui_listener.vol_levels.empty() && plat::monotonicMillis() < fence_dl) {
        reactor.runOnce(10);
    }
    REQUIRE(!ui_listener.vol_levels.empty());

    tc.state = 1;
    tc.x = 110;
    tc.y = 140;
    plat::buildTouchFrame(frame, &tc, 1, 4U, 0x24U);
    REQUIRE(sender.sendTo(frame, sizeof(frame),
                          plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);
    const int64_t dn_dl = plat::monotonicMillis() + 2000;
    while (touch.touchPdusReceived() < 4U && plat::monotonicMillis() < dn_dl) {
        sleepMs(1);
    }
    REQUIRE(touch.touchPdusReceived() >= 4U);

    bridge.setOwned(true);
    const uint8_t menu_up2[7] = {0, 0, 7, 0, 0, 0x00U, 0x00U};
    const uint8_t push_up2[7] = {0, 0, 8, 0, 0, 0x1EU, 0x00U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, menu_up2, 7U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC20U, 0xCU, push_up2, 7U));

    tc.state = 2;
    tc.x = 130;
    tc.y = 160;
    plat::buildTouchFrame(frame, &tc, 1, 5U, 0x30U);
    REQUIRE(sender.sendTo(frame, sizeof(frame),
                          plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);
    tc.state = 3;
    plat::buildTouchFrame(frame, &tc, 1, 6U, 0x3CU);
    REQUIRE(sender.sendTo(frame, sizeof(frame),
                          plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);

    // Send a sentinel fresh touch press after ownership regain; if ANY spurious press or lone release
    // was generated beforehand, phone would receive it before this sentinel!
    tc.state = 1;
    tc.x = 500;
    tc.y = 300;
    plat::buildTouchFrame(frame, &tc, 1, 7U, 0x48U);
    REQUIRE(sender.sendTo(frame, sizeof(frame),
                          plat::Address::ipv4Loopback(touch.boundUdpPort())) == plat::kIoOk);

    std::vector<bplist::Value> sentinel_cmds;
    REQUIRE(expectEventReports(phone, 1U, sentinel_cmds));
    CHECK_EQ(std::string("2a2a2a2a"), strAt(sentinel_cmds[0], "uuid"));
    const bplist::Value* srep = sentinel_cmds[0].find("hidReport");
    REQUIRE(srep != NULL && srep->isData());
    const Bytes& sb = srep->asData();
    REQUIRE(sb.size() == 12U);
    CHECK_EQ(static_cast<uint8_t>(0x01U), sb[1]);
    CHECK_EQ(static_cast<uint8_t>(500U & 0xFFU), sb[2]);
    CHECK_EQ(static_cast<uint8_t>((500U >> 8) & 0xFFU), sb[3]);
    CHECK_EQ(static_cast<uint8_t>(300U & 0xFFU), sb[4]);
    CHECK_EQ(static_cast<uint8_t>((300U >> 8) & 0xFFU), sb[5]);

    CHECK_EQ(3ULL, bridge.knobReportsSent());
    CHECK_EQ(3ULL, bridge.touchReportsSent());

    // 5. Synchronous bridge.handleTouch focus-loss + release path check.
    touch.stop();
    knob.stop();
    bridge.detach();
    bridge.setOwned(false);
    // Step 4 left the sentinel finger pressed; setOwned(false) releases it cleanly.
    std::vector<bplist::Value> sentinel_rel;
    REQUIRE(expectEventReports(phone, 1U, sentinel_rel));
    REQUIRE(bridge.touchReportsSent() == 4ULL);

    // Press while !owned via direct handleTouch is ignored; setOwned(true) + release produces nothing.
    plat::TouchEventOut sync_ev;
    sync_ev.action = plat::TouchEventOut::kPress;
    sync_ev.n = 1;
    sync_ev.p[0].id = 0;
    sync_ev.p[0].x = 400;
    sync_ev.p[0].y = 200;
    bridge.handleTouch(sync_ev);
    bridge.setOwned(true);
    sync_ev.action = plat::TouchEventOut::kRelease;
    bridge.handleTouch(sync_ev);
    CHECK_EQ(4ULL, bridge.touchReportsSent());

    // Synchronous press while owned, then setOwned(false) sends exact 12-byte release.
    sync_ev.action = plat::TouchEventOut::kPress;
    sync_ev.p[0].x = 410;
    sync_ev.p[0].y = 210;
    bridge.handleTouch(sync_ev);
    REQUIRE(bridge.touchDown());
    bridge.setOwned(false);
    CHECK(!bridge.touchDown());
    CHECK_EQ(6ULL, bridge.touchReportsSent());
    std::vector<bplist::Value> sync_cmds;
    REQUIRE(expectEventReports(phone, 2U, sync_cmds));
    CHECK_EQ(std::string("2a2a2a2a"), strAt(sync_cmds[1], "uuid"));
    const bplist::Value* sr = sync_cmds[1].find("hidReport");
    REQUIRE(sr != NULL && sr->isData());
    const Bytes& srb = sr->asData();
    REQUIRE(srb.size() == 12U);
    CHECK_EQ(static_cast<uint8_t>(0x00U), srb[1]);
    CHECK_EQ(static_cast<uint8_t>(410U & 0xFFU), srb[2]);
    CHECK_EQ(static_cast<uint8_t>((410U >> 8) & 0xFFU), srb[3]);
    CHECK_EQ(static_cast<uint8_t>(210U & 0xFFU), srb[4]);
    CHECK_EQ(static_cast<uint8_t>((210U >> 8) & 0xFFU), srb[5]);

    server.stop();
    g_fake_vmost = NULL;
}

TEST_CASE(testEvoTouchConcurrentDisplaySizeAndScaleOffsetUnderWorker) {
#ifdef _WIN32
    return;
#endif
    TouchRecord rec;
    plat::EvoTouch touch;
    touch.setDisplaySize(2000U, 2000U);
    touch.setScaleOffset(1.0, 1.0, 0.0, 0.0);
    touch.setOwned(true);
    REQUIRE(touch.startUdpForTest(0, plat::kInputForward, &TouchRecord::cb, &rec));
    const uint16_t port = touch.boundUdpPort();
    REQUIRE(port > 0U);

    plat::UdpSocket sender;
    REQUIRE(sender.open(plat::Address::ipv4Loopback(0)));

    // Phase 1: concurrent setScaleOffset + activeCount while worker feeds press/release frames.
    DisplayScaleWorkerArgs wargs;
    wargs.touch = &touch;
    wargs.mode = 0;
    plat::Thread worker;
    REQUIRE(worker.start(&DisplayScaleWorkerArgs::run, &wargs));
    wargs.start.set();

    uint8_t seq = 0U;
    uint8_t counter = 1U;
    for (int i = 0; i < 60; ++i) {
        uint8_t frame[plat::touchpdu::kFrameBytes];
        plat::RawTouchContact c;
        c.id = 0;
        c.state = 1;
        c.x = 200;
        c.y = 100;
        plat::buildTouchFrame(frame, &c, 1, counter++, seq);
        seq = static_cast<uint8_t>(seq + 12U);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);

        c.state = 3;
        plat::buildTouchFrame(frame, &c, 1, counter++, seq);
        seq = static_cast<uint8_t>(seq + 12U);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);

        REQUIRE(rec.waitCount(static_cast<size_t>((i + 1) * 2)) >= static_cast<size_t>((i + 1) * 2));
    }

    wargs.stop.set();
    worker.join();

    {
        plat::LockGuard lock(rec.mutex);
        REQUIRE(rec.events.size() == 120U);
        for (size_t i = 0; i < rec.events.size(); ++i) {
            const int x = rec.events[i].p[0].x;
            const int y = rec.events[i].p[0].y;
            const bool cfg_a = (x == 200 && y == 100);
            const bool cfg_b = (x == 1400 && y == 1200);
            CHECK(cfg_a || cfg_b);
        }
    }

    // Phase 2: concurrent setDisplaySize + activeCount while worker feeds clamping frames.
    {
        plat::LockGuard lock(rec.mutex);
        rec.events.clear();
    }
    touch.setScaleOffset(1.0, 1.0, 0.0, 0.0);
    touch.setDisplaySize(800U, 480U);

    wargs.start.reset();
    wargs.stop.reset();
    wargs.mode = 1;
    REQUIRE(worker.start(&DisplayScaleWorkerArgs::run, &wargs));
    wargs.start.set();

    for (int i = 0; i < 60; ++i) {
        uint8_t frame[plat::touchpdu::kFrameBytes];
        plat::RawTouchContact c;
        c.id = 0;
        c.state = 1;
        c.x = 1500;
        c.y = 1500;
        plat::buildTouchFrame(frame, &c, 1, counter++, seq);
        seq = static_cast<uint8_t>(seq + 12U);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);

        c.state = 3;
        plat::buildTouchFrame(frame, &c, 1, counter++, seq);
        seq = static_cast<uint8_t>(seq + 12U);
        REQUIRE(sender.sendTo(frame, sizeof(frame), plat::Address::ipv4Loopback(port)) == plat::kIoOk);

        REQUIRE(rec.waitCount(static_cast<size_t>((i + 1) * 2)) >= static_cast<size_t>((i + 1) * 2));
    }

    wargs.stop.set();
    worker.join();

    {
        plat::LockGuard lock(rec.mutex);
        REQUIRE(rec.events.size() == 120U);
        for (size_t i = 0; i < rec.events.size(); ++i) {
            const int x = rec.events[i].p[0].x;
            const int y = rec.events[i].p[0].y;
            const bool sz_a = (x == 799 && y == 479);
            const bool sz_b = (x == 1199 && y == 719);
            CHECK(sz_a || sz_b);
        }
    }

    touch.stop();
}

TEST_CASE(touchDecodeMasksStateUpperBitsF45) {
    // Regression test for upstream #60 / F45 panel: CTouchDataClient sets bits 6-7 of at[5],
    // while bits 4-5 hold state (1=down, 2=move, 3=up) and bits 0-3 hold contact id.
    uint8_t frame[plat::touchpdu::kFrameBytes];
    plat::RawTouchContact c_out[plat::kTouchMaxContacts];
    plat::TouchReassembler reassembler;
    int got_counter = 0;

    // Raw state nibbles 0x5 (down | 4), 0x6 (move | 4), 0xB (up | 8) with id 2.
    const int expected_states[3] = {1, 2, 3};
    const int raw_states[3] = {0x5, 0x6, 0xB};
    for (int i = 0; i < 3; ++i) {
        plat::RawTouchContact c_in;
        c_in.x = 100 + i * 20;
        c_in.y = 200 + i * 10;
        c_in.size = 12;
        c_in.state = raw_states[i];
        c_in.id = 2;
        plat::buildTouchFrame(frame, &c_in, 1, static_cast<uint8_t>(i + 1),
                              static_cast<uint8_t>(i * 12));
        plat::TouchMsg m;
        REQUIRE(reassembler.feed(frame, sizeof(frame), &m, 1) == 1);
        CHECK_EQ(1, plat::parseTouchStream(m, c_out, plat::kTouchMaxContacts, &got_counter));
        CHECK_EQ(expected_states[i], c_out[0].state);
        CHECK_EQ(2, c_out[0].id);
    }
}

TEST_CASE(evoKnobTiltLeftHeldRepeatAppKeyAndAudioButton) {
    struct Rec {
        std::vector<plat::CcsKey> app_keys;
        std::vector<bool> app_keeps;
        std::vector<uint8_t> zbe3_dirs;
        unsigned audio_buttons;
        Rec() : audio_buttons(0U) {}
        static void onAppKey(plat::CcsKey key, bool keep, const char*, void* user) {
            Rec* r = static_cast<Rec*>(user);
            r->app_keys.push_back(key);
            r->app_keeps.push_back(keep);
        }
        static void onZbe3(const hid::Zbe3Event& hw, void* user) {
            static_cast<Rec*>(user)->zbe3_dirs.push_back(hw.dir_mask);
        }
        static void onAudioBtn(void* user) {
            ++static_cast<Rec*>(user)->audio_buttons;
        }
    } rec;

    plat::EvoKnob knob;
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    knob.setOwned(true);
    knob.setAppKeyCallback(&Rec::onAppKey, &rec);
    knob.setZbe3Callback(&Rec::onZbe3, &rec);
    knob.setAudioButtonCallback(&Rec::onAudioBtn, &rec);

    // Older CCS (E5.01, 0xC20): TILT_LEFT press (status=1), held repeat (status=2), release (status=0).
    const uint8_t tilt_press[7] = {0U, 0U, 1U, 1U, 8U, 0x1DU, 0U};
    const uint8_t tilt_hold[7] = {0U, 0U, 2U, 2U, 8U, 0x1DU, 0U};
    const uint8_t tilt_rel[7] = {0U, 0U, 3U, 0U, 8U, 0x1DU, 0U};
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, tilt_press, 7U));
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, tilt_hold, 7U));
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, tilt_rel, 7U));

    // Press + held repeat both fire AppKey(keep=true); ZBE3 gets one tilt-left and its release.
    REQUIRE(rec.app_keys.size() == 2U);
    CHECK_EQ(static_cast<int>(plat::kCcsKeyLeft), static_cast<int>(rec.app_keys[0]));
    CHECK(rec.app_keeps[0]);
    CHECK_EQ(static_cast<int>(plat::kCcsKeyLeft), static_cast<int>(rec.app_keys[1]));
    CHECK(rec.app_keeps[1]);
    REQUIRE(rec.zbe3_dirs.size() == 2U);
    CHECK_EQ(hid::zbe3::kDirLeft, rec.zbe3_dirs[0]);
    CHECK_EQ(0, static_cast<int>(rec.zbe3_dirs[1]));

    // MENU press fires AppKey(keep=false) to unlink stale appkey synchronously.
    const uint8_t menu_press[7] = {0U, 0U, 4U, 1U, 0U, 0x00U, plat::kCcsBtnMenu};
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, menu_press, 7U));
    REQUIRE(rec.app_keys.size() == 3U);
    CHECK_EQ(static_cast<int>(plat::kCcsKeyMenu), static_cast<int>(rec.app_keys[2]));
    CHECK(!rec.app_keeps[2]);

    // Audio knob press (0x15.0C fkt 0xC04 == 1) fires AudioButtonCallback.
    const uint8_t audio_btn[1] = {1U};
    knob.onMessage(msgView(plat::kVolumeFblock, plat::kVolumeCsInstance, plat::kAudioButtonFkt,
                           plat::kMostOpStatus, audio_btn, 1U));
    CHECK_EQ(1U, rec.audio_buttons);

    knob.setAppKeyCallback(NULL, NULL);
    knob.setZbe3Callback(NULL, NULL);
    knob.setAudioButtonCallback(NULL, NULL);
}

TEST_CASE(evoKnobMapStaysAndComReleaseDuringCallAndTouchReleaseOnHide) {
    // 1. MAP keeps CarPlay on screen (AppKey keep=true), unlike MENU/OPTIONS.
    struct Rec {
        std::vector<plat::CcsKey> app_keys;
        std::vector<bool> app_keeps;
        std::vector<hid::Zbe3Event> zbe3;
        static void onAppKey(plat::CcsKey key, bool keep, const char*, void* user) {
            Rec* r = static_cast<Rec*>(user);
            r->app_keys.push_back(key);
            r->app_keeps.push_back(keep);
        }
        static void onZbe3(const hid::Zbe3Event& hw, void* user) {
            static_cast<Rec*>(user)->zbe3.push_back(hw);
        }
    } rec;

    plat::EvoKnob knob;
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    knob.setOwned(true);
    knob.setAppKeyCallback(&Rec::onAppKey, &rec);
    knob.setZbe3Callback(&Rec::onZbe3, &rec);

    // MAP press on E5.01 0xC20 -> keep_carplay == true.
    const uint8_t map_press[7] = {0U, 0U, 1U, 1U, 0U, 0x00U, plat::kCcsBtnMap};
    const uint8_t map_rel[7] = {0U, 0U, 2U, 0U, 0U, 0x00U, 0U};
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, map_press, 7U));
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, map_rel, 7U));
    REQUIRE(rec.app_keys.size() == 1U);
    CHECK_EQ(static_cast<int>(plat::kCcsKeyMap), static_cast<int>(rec.app_keys[0]));
    CHECK(rec.app_keeps[0]);

    // COM pressed before call -> call starts (phone_to_idrive=true) -> COM release still delivered.
    rec.zbe3.clear();
    const uint8_t com_press[7] = {0U, 0U, 3U, 1U, 0U, 0x00U, plat::kCcsBtnCom};
    const uint8_t com_rel[7] = {0U, 0U, 4U, 0U, 0U, 0x00U, 0U};
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, com_press, 7U));
    REQUIRE(rec.zbe3.size() == 1U);
    CHECK_EQ(plat::kCcsBtnCom, rec.zbe3[0].button_mask);
    knob.setPhoneToIdrive(true);
    knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, com_rel, 7U));
    REQUIRE(rec.zbe3.size() == 2U);
    CHECK_EQ(0U, static_cast<unsigned>(rec.zbe3[1].button_mask));

    knob.setAppKeyCallback(NULL, NULL);
    knob.setZbe3Callback(NULL, NULL);

    // 2. Touch finger lifts right after picture hides (setOwned(false)): release still reaches callback.
    TouchRecord tr;
    plat::EvoTouch touch;
    touch.setDisplaySize(800U, 480U);
    touch.attachForTest(plat::kInputForward, &TouchRecord::cb, &tr);
    touch.setOwned(true);

    uint8_t frame_down[plat::touchpdu::kFrameBytes];
    uint8_t frame_up[plat::touchpdu::kFrameBytes];
    plat::RawTouchContact c;
    c.id = 0;
    c.x = 200;
    c.y = 150;
    c.size = 10;
    c.state = 1;
    plat::buildTouchFrame(frame_down, &c, 1, 1U, 10U);
    c.state = 3;
    plat::buildTouchFrame(frame_up, &c, 1, 2U, 20U);

    CHECK_EQ(1, touch.feedUdpPayload(frame_down, sizeof(frame_down), 0x7F000001U, 40000U, 100U));
    REQUIRE(tr.events.size() == 1U);
    CHECK_EQ(static_cast<int>(plat::TouchEventOut::kPress), static_cast<int>(tr.events[0].action));

    // Picture hides BEFORE finger lifts; finger-up PDU must still emit kRelease.
    touch.setOwned(false);
    CHECK_EQ(1, touch.feedUdpPayload(frame_up, sizeof(frame_up), 0x7F000001U, 40000U, 120U));
    REQUIRE(tr.events.size() == 2U);
    CHECK_EQ(static_cast<int>(plat::TouchEventOut::kRelease), static_cast<int>(tr.events[1].action));

    // Any new finger down while hidden must NOT be forwarded.
    c.state = 1;
    plat::buildTouchFrame(frame_down, &c, 1, 3U, 30U);
    touch.feedUdpPayload(frame_down, sizeof(frame_down), 0x7F000001U, 40000U, 140U);
    CHECK_EQ(static_cast<size_t>(2U), tr.events.size());
}

TEST_CASE(evoKnobDecodeMflRotaryPress) {
    // CRotaryPress (0xC31): 1=pressed, 0=released, 3=no-info -> -1
    const uint8_t press1[1] = {1U};
    const uint8_t press0[1] = {0U};
    const uint8_t press3[1] = {3U};
    CHECK_EQ(1, plat::decodeMflRotaryPress(
                    msgView(plat::kVolumeFblock, plat::kVolumeMflInstance,
                            plat::kMflRotaryPressFkt, plat::kMostOpStatus, press1, 1U)));
    CHECK_EQ(0, plat::decodeMflRotaryPress(
                    msgView(plat::kVolumeFblock, plat::kVolumeMflInstance,
                            plat::kMflRotaryPressFkt, plat::kMostOpStatus, press0, 1U)));
    CHECK_EQ(-1, plat::decodeMflRotaryPress(
                     msgView(plat::kVolumeFblock, plat::kVolumeMflInstance,
                             plat::kMflRotaryPressFkt, plat::kMostOpStatus, press3, 1U)));
}

namespace {

/// What the thumbwheel gives the bridge, as "next ", "previous ", "press ", "release ".
struct WheelRec {
    std::string got;
    static void onTurn(int direction, void* user) {
        static_cast<WheelRec*>(user)->got +=
            direction == 1 ? "previous " : direction == 2 ? "next " : "? ";
    }
    static void onPress(bool pressed, void* user) {
        static_cast<WheelRec*>(user)->got += pressed ? "press " : "release ";
    }
    std::string take() {
        std::string all;
        all.swap(got);
        return all;
    }
};

}  // namespace

TEST_CASE(evoKnobAndBridgeMflRotaryTurnTrackChange) {
    WheelRec rec;
    const uint8_t below[1] = {0x7DU};
    const uint8_t above[1] = {0x80U};

    plat::EvoKnob knob_obs;
    knob_obs.attachForTest(plat::kInputObserve, NULL, NULL);
    knob_obs.setMflRotaryTurnCallback(&WheelRec::onTurn, &rec);
    knob_obs.onMessage(msgView(plat::kVolumeFblock, plat::kVolumeMflInstance,
                               plat::kMflRotaryStepsFkt, plat::kMostOpStatus, below, 1U));
    CHECK_EQ(std::string(), rec.take());

    // In kInputForward, callback fires even when owned_ == false (audio-route skip works off-screen).
    // Two steps are still one turn.
    plat::EvoKnob knob_fwd;
    knob_fwd.attachForTest(plat::kInputForward, NULL, NULL);
    knob_fwd.setOwned(false);
    knob_fwd.setMflRotaryTurnCallback(&WheelRec::onTurn, &rec);
    knob_fwd.onMessage(msgView(plat::kVolumeFblock, plat::kVolumeMflInstance,
                               plat::kMflRotaryStepsFkt, plat::kMostOpStatus, below, 1U));
    CHECK_EQ(std::string("next "), rec.take());
    knob_fwd.setMflRotaryTurnCallback(NULL, NULL);

    // End-to-end through EvoKnob + FakeVmostState -> EvoInputBridge -> SessionServer HID kUidMedia.
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;

    plat::Reactor reactor;
    REQUIRE(reactor.init());

    DetRng rng("evo-mfl-rotary");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));

    pairing::InMemoryPairingStore store;
    LoopbackPhone phone(reactor, "phone-mfl-rotary-ltsk", "11223344-5566-4777-8888-99AABBCCDDEE");
    phone.acc_id = identity.pairing_id;
    phone.acc_ltpk.assign(identity.keys.public_key, identity.keys.public_key + 32);
    REQUIRE(store.save(phone.id, phone.ltsk.public_key));

    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    const info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, cfg, identity, store, rng, sess_listener, media_handler,
                               NULL, srv_cfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0)));

    REQUIRE(phone.connectControl(plat::Address::ipv4Loopback(server.controlPort())));
    REQUIRE(phone.pairVerify());

    plat::UdpSocket phone_timing;
    REQUIRE(phone_timing.open(plat::Address::ipv4Loopback(0)));
    int64_t srv_event_port = 0;
    REQUIRE(phone.setupSession(phone_timing.port(), srv_event_port));
    REQUIRE(phone.connectEvent(plat::Address::ipv4Loopback(static_cast<uint16_t>(srv_event_port))));
    REQUIRE(server.hasEventConnection());

    plat::EvoInputBridgeConfig br_cfg;
    plat::EvoInputBridge bridge(reactor, server, br_cfg);
    plat::EvoKnob knob;
    bridge.attach(&knob, NULL);

    plat::EvoKnobConfig kcfg;
    kcfg.mode = plat::kInputForward;
    kcfg.query_older_immediately = true;
    kcfg.use_api_override = true;
    kcfg.api_override = makeFakeVmostApi();
    REQUIRE(knob.start(kcfg, NULL, NULL));

    // Wait for EvoKnob init Gets and verify 0x15.02.C30 and 0x15.02.C31 filter-opening Gets were sent.
    bool saw_get_c30 = false;
    bool saw_get_c31 = false;
    const int64_t knob_dl = plat::monotonicMillis() + 2000;
    while (plat::monotonicMillis() < knob_dl) {
        {
            plat::LockGuard lock(fake.mutex);
            for (size_t i = 0; i < fake.sent_gets.size(); ++i) {
                if (fake.sent_gets[i].fblock == plat::kVolumeFblock &&
                    fake.sent_gets[i].inst == plat::kVolumeMflInstance) {
                    if (fake.sent_gets[i].fkt == plat::kMflRotaryStepsFkt) saw_get_c30 = true;
                    if (fake.sent_gets[i].fkt == plat::kMflRotaryPressFkt) saw_get_c31 = true;
                }
            }
            if (saw_get_c30 && saw_get_c31) break;
        }
        sleepMs(5);
    }
    CHECK(saw_get_c30);
    CHECK(saw_get_c31);

    // Disabled when media_skip_enabled_ == false.
    bridge.handleMflRotaryTurn(2);
    CHECK_EQ(0ULL, bridge.mediaReportsSent());

    // Enabled when media_skip_enabled_ == true even if owned_ == false.
    bridge.setMediaSkipEnabled(true);
    bridge.setOwned(false);
    REQUIRE(fake.inject(plat::kVolumeFblock, plat::kVolumeMflInstance,
                        plat::kMflRotaryStepsFkt, plat::kMostOpStatus, below, 1U));

    std::vector<bplist::Value> cmds;
    REQUIRE(phone.readEventCommands(2U, cmds, 2000));
    REQUIRE(cmds.size() == 2U);
    CHECK_EQ(2ULL, bridge.mediaReportsSent());
    const bplist::Value* rep_next = cmds[0].find("hidReport");
    REQUIRE(rep_next != NULL && rep_next->isData());
    CHECK(rep_next->asData() == hid::mediaReport(hid::MEDIA_NEXT));
    const bplist::Value* rep_rel = cmds[1].find("hidReport");
    REQUIRE(rep_rel != NULL && rep_rel->isData());
    CHECK(rep_rel->asData() == hid::mediaReport(hid::MEDIA_NONE));

    // The other way, once the wheel was still: MEDIA_PREVIOUS (the knob's own clock here).
    sleepMs(static_cast<int>(plat::Thumbwheel::kStillMs) + 50);
    REQUIRE(fake.inject(plat::kVolumeFblock, plat::kVolumeMflInstance,
                        plat::kMflRotaryStepsFkt, plat::kMostOpStatus, above, 1U));
    std::vector<bplist::Value> cmds_prev;
    REQUIRE(phone.readEventCommands(2U, cmds_prev, 2000));
    CHECK_EQ(4ULL, bridge.mediaReportsSent());
    const bplist::Value* rep_prev = cmds_prev[0].find("hidReport");
    REQUIRE(rep_prev != NULL && rep_prev->isData());
    CHECK(rep_prev->asData() == hid::mediaReport(hid::MEDIA_PREVIOUS));

    // Suppressed in the bridge too during an iDrive phone call (it may start while a turn is queued).
    bridge.setPhoneToIdrive(true);
    bridge.handleMflRotaryTurn(2);
    CHECK_EQ(4ULL, bridge.mediaReportsSent());
    bridge.setPhoneToIdrive(false);

    // Short press on thumbwheel (0xC31: 1 then 0) -> MEDIA_PLAY_PAUSE (2 HID reports).
    const uint8_t press_dn[1] = {1U};
    const uint8_t press_up[1] = {0U};
    REQUIRE(fake.inject(plat::kVolumeFblock, plat::kVolumeMflInstance,
                        plat::kMflRotaryPressFkt, plat::kMostOpStatus, press_dn, 1U));
    REQUIRE(fake.inject(plat::kVolumeFblock, plat::kVolumeMflInstance,
                        plat::kMflRotaryPressFkt, plat::kMostOpStatus, press_up, 1U));
    std::vector<bplist::Value> cmds_pp;
    REQUIRE(phone.readEventCommands(2U, cmds_pp, 2000));
    CHECK_EQ(6ULL, bridge.mediaReportsSent());
    const bplist::Value* rep_pp = cmds_pp[0].find("hidReport");
    REQUIRE(rep_pp != NULL && rep_pp->isData());
    CHECK(rep_pp->asData() == hid::mediaReport(hid::MEDIA_PLAY_PAUSE));
    const bplist::Value* rep_pp_rel = cmds_pp[1].find("hidReport");
    REQUIRE(rep_pp_rel != NULL && rep_pp_rel->isData());
    CHECK(rep_pp_rel->asData() == hid::mediaReport(hid::MEDIA_NONE));

    // Suppressed during active iDrive phone call (phone_to_idrive == true).
    bridge.setPhoneToIdrive(true);
    REQUIRE(fake.inject(plat::kVolumeFblock, plat::kVolumeMflInstance,
                        plat::kMflRotaryPressFkt, plat::kMostOpStatus, press_dn, 1U));
    REQUIRE(fake.inject(plat::kVolumeFblock, plat::kVolumeMflInstance,
                        plat::kMflRotaryPressFkt, plat::kMostOpStatus, press_up, 1U));
    reactor.runOnce(50);
    reactor.runOnce(50);
    CHECK_EQ(6ULL, bridge.mediaReportsSent());

    // The radio panel's next, then previous key (#47), with the values captured on the car.
    bridge.setPhoneToIdrive(false);
    const uint8_t panel_presses[5][1] = {{3U}, {2U}, {0U}, {1U}, {0U}};
    for (size_t i = 0; i < 5U; ++i) {
        REQUIRE(fake.inject(plat::kVolumeFblock, plat::kVolumeCsInstance, plat::kPanelSearchFkt,
                            plat::kMostOpStatus, panel_presses[i], 1U));
    }
    std::vector<bplist::Value> cmds_panel;
    REQUIRE(phone.readEventCommands(4U, cmds_panel, 2000));
    const hid::MediaIndex panel_keys[4] = {hid::MEDIA_NEXT, hid::MEDIA_NONE, hid::MEDIA_PREVIOUS,
                                           hid::MEDIA_NONE};
    for (size_t i = 0; i < 4U; ++i) {
        const bplist::Value* rep = cmds_panel[i].find("hidReport");
        REQUIRE(rep != NULL && rep->isData());
        CHECK(rep->asData() == hid::mediaReport(panel_keys[i]));
    }
    CHECK_EQ(10ULL, bridge.mediaReportsSent());
    // The wheel's release does not end a press on the panel.
    bridge.handleMflSkip(2, true);
    bridge.handleMflSkip(0);
    CHECK_EQ(10ULL, bridge.mediaReportsSent());
    bridge.handleMflSkip(0, true);
    CHECK_EQ(12ULL, bridge.mediaReportsSent());

    knob.stop();
    bridge.detach();
    server.stop();
    g_fake_vmost = NULL;
}

namespace {

struct InputLog {
    std::vector<std::string> lines;
    static void sink(void* ctx, plat::LogLevel, const char* tag, const char* message) {
        if (strcmp(tag, "input") == 0) {
            static_cast<InputLog*>(ctx)->lines.push_back(message);
        }
    }
    std::string take() {
        std::string all;
        for (size_t i = 0; i < lines.size(); ++i) {
            all += lines[i] + "\n";
        }
        lines.clear();
        return all;
    }
};

const char kNoPhone[] = ": not sent: no event connection to the iPhone\n";
const char kNoScreen[] = ": dropped: CarPlay does not have the screen\n";
const char kInCall[] = ": dropped: call, the key stays with iDrive\n";

}  // namespace

// Issue #25: what was pressed and what became of it, once per press; turns are added up.
TEST_CASE(keyLogEdgesOnlyAndTurnsAddedUp) {
#ifdef _WIN32
    return;
#endif
    plat::Reactor reactor;
    REQUIRE(reactor.init());
    DetRng rng("evo-key-log");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));
    pairing::InMemoryPairingStore store;
    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    plat::SessionServer server(reactor, info::bmwEntryNav2_800x480(true), identity, store, rng,
                               sess_listener, media_handler, NULL, plat::SessionServerConfig());
    InputLog log;
    plat::setLogSink(&InputLog::sink, &log);
    {
        plat::EvoInputBridge bridge(reactor, server);
        plat::EvoKnob knob;
        knob.attachForTest(plat::kInputForward, NULL, NULL);
        bridge.attach(&knob, NULL);
        bridge.setOwned(true);
        bridge.setClockForTest(&fakePttClock);

        hid::Zbe3Event left;
        left.dir_mask = hid::zbe3::kDirLeft;
        const hid::Zbe3Event centred;
        hid::Zbe3Event turn;
        turn.rotary_delta = 1;

        // Off (logs not kept): nothing, not even for a dropped key.
        bridge.handleZbe3(left);
        bridge.handleZbe3(centred);
        bridge.handleZbe3(turn);
        const uint8_t option_dn[7] = {0U, 0U, 1U, 1U, 0U, 0x00U, plat::kCcsBtnOption};
        const uint8_t option_up[7] = {0U, 0U, 2U, 0U, 0U, 0x00U, 0U};
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, option_dn, 7U));
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, option_up, 7U));
        pumpMs(reactor, 20);
        CHECK_EQ(std::string(), log.take());

        bridge.setKeyLog(true);
        // Held: the nudge repeats, the line does not. Tilted again: a new line.
        bridge.handleZbe3(left);
        bridge.handleZbe3(left);
        pumpMs(reactor, 700);
        CHECK_EQ(std::string("TILT_LEFT") + kNoPhone, log.take());
        bridge.handleZbe3(centred);
        bridge.handleZbe3(left);
        bridge.handleZbe3(centred);
        CHECK_EQ(std::string("TILT_LEFT") + kNoPhone, log.take());

        hid::Zbe3Event push;
        push.center_pressed = true;
        bridge.handleZbe3(push);
        bridge.handleZbe3(push);
        push.button_mask = hid::zbe3::kBtnBack;
        bridge.handleZbe3(push);
        bridge.handleZbe3(centred);
        CHECK_EQ(std::string("PUSH") + kNoPhone + "BACK" + kNoPhone, log.take());

        // Turns: one line for all of them, before the next key or after kTurnLogMs.
        for (int i = 0; i < 100; ++i) {
            bridge.handleZbe3(turn);
        }
        turn.rotary_delta = -3;
        bridge.handleZbe3(turn);
        CHECK_EQ(std::string(), log.take());
        push.button_mask = hid::zbe3::kBtnMenu;
        push.center_pressed = false;
        bridge.handleZbe3(push);
        bridge.handleZbe3(centred);
        CHECK_EQ(std::string("turned 100 right, 3 left") + kNoPhone + "MENU" + kNoPhone, log.take());
        bridge.handleZbe3(turn);
        pumpMs(reactor, plat::EvoInputBridge::kTurnLogMs + 100);
        CHECK_EQ(std::string("turned 0 right, 3 left") + kNoPhone, log.take());

        // Steering wheel.
        g_fake_ptt_ms = 1000U;
        bridge.handleMflPtt(true);
        g_fake_ptt_ms = 1200U;
        bridge.handleMflPtt(false);
        bridge.handleMflTelephone(true);
        bridge.handleMflTelephone(true);
        bridge.handleMflTelephone(false);
        bridge.setMediaSkipEnabled(true);
        bridge.handleMflSkip(2);
        bridge.handleMflSkip(0);
        CHECK_EQ(std::string("wheel VOICE") + kNoPhone + "wheel TEL" + kNoPhone + "wheel SKIP next" +
                     kNoPhone,
                 log.take());

        // The radio panel's previous/next keys (#47), with the values captured on the car.
        const uint8_t panel_next[1] = {2U};
        const uint8_t panel_back[1] = {1U};
        const uint8_t panel_up[1] = {0U};
        const uint8_t panel_unknown[1] = {3U};
        const uint8_t* const presses[] = {panel_unknown, panel_next, panel_next, panel_up,
                                          panel_up,      panel_back, panel_up};
        for (size_t i = 0; i < sizeof(presses) / sizeof(presses[0]); ++i) {
            knob.onMessage(msgView(plat::kVolumeFblock, plat::kVolumeCsInstance,
                                   plat::kPanelSearchFkt, plat::kMostOpStatus, presses[i], 1U));
        }
        pumpMs(reactor, 20);
        CHECK_EQ(std::string("panel SKIP next") + kNoPhone + "panel SKIP back" + kNoPhone,
                 log.take());
        // The wheel's release does not end a press on the panel.
        bridge.handleMflSkip(2, true);
        bridge.handleMflSkip(0);
        CHECK_EQ(std::string(), log.take());
        bridge.handleMflSkip(0, true);
        CHECK_EQ(std::string("panel SKIP next") + kNoPhone, log.take());

        // An answered call: the same key hangs up.
        bridge.setCallAnswered(true);
        bridge.handleMflTelephone(true);
        bridge.handleMflTelephone(false);
        bridge.setCallAnswered(false);
        bridge.handleMflTelephone(true);
        bridge.handleMflTelephone(false);
        CHECK_EQ(std::string("wheel TEL (hang up)") + kNoPhone + "wheel TEL" + kNoPhone, log.take());

        // Dropped by the knob itself: OPTION always, COM and TEL in a call.
        bridge.setPhoneToIdrive(true);
        const uint8_t com_dn[7] = {0U, 0U, 3U, 1U, 0U, 0x00U, plat::kCcsBtnCom};
        const uint8_t com_up[7] = {0U, 0U, 4U, 0U, 0U, 0x00U, 0U};
        const uint8_t option_again[7] = {0U, 0U, 5U, 1U, 0U, 0x00U, plat::kCcsBtnOption};
        const uint8_t option_rel[7] = {0U, 0U, 6U, 0U, 0U, 0x00U, 0U};
        const uint8_t one[1] = {1U};
        const uint8_t none[1] = {0U};
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, com_dn, 7U));
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, com_up, 7U));
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, option_again, 7U));
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, option_rel, 7U));
        knob.onMessage(msgView(plat::kVolumeFblock, plat::kVolumeMflInstance, plat::kMflTelephoneFkt,
                               plat::kMostOpStatus, one, 1U));
        knob.onMessage(msgView(plat::kVolumeFblock, plat::kVolumeMflInstance, plat::kMflTelephoneFkt,
                               plat::kMostOpStatus, one, 1U));
        knob.onMessage(msgView(plat::kVolumeFblock, plat::kVolumeMflInstance, plat::kMflTelephoneFkt,
                               plat::kMostOpStatus, none, 1U));
        pumpMs(reactor, 20);
        CHECK_EQ(std::string("COM") + kInCall + "OPTION: dropped: not a CarPlay key\n" + "wheel TEL" +
                     kInCall,
                 log.take());

        // The keys that open an app are logged once each, too.
        bridge.setPhoneToIdrive(false);
        const uint8_t app_keys[] = {plat::kCcsBtnMap, plat::kCcsBtnNav, plat::kCcsBtnMedia, plat::kCcsBtnCom};
        for (size_t i = 0; i < sizeof(app_keys); ++i) {
            const uint8_t n = static_cast<uint8_t>(20U + 2U * i);
            const uint8_t dn[7] = {0U, 0U, n, 1U, 0U, 0x00U, app_keys[i]};
            const uint8_t up[7] = {0U, 0U, static_cast<uint8_t>(n + 1U), 0U, 0U, 0x00U, 0U};
            knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, dn, 7U));
            knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, up, 7U));
        }
        pumpMs(reactor, 20);
        CHECK_EQ(std::string("MAP") + kNoPhone + "NAV" + kNoPhone + "MEDIA" + kNoPhone + "COM" + kNoPhone,
                 log.take());

        // Without the screen every key is dropped, and says so.
        bridge.setOwned(false);
        const uint8_t push_dn[7] = {0U, 0U, 7U, 1U, 0U, 0x1EU, 0x01U};
        const uint8_t push_up[7] = {0U, 0U, 8U, 0U, 0U, 0x1EU, 0x00U};
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, push_dn, 7U));
        knob.onMessage(msgView(plat::kControllerFblock, 0x01U, 0xC20U, plat::kMostOpStatus, push_up, 7U));
        pumpMs(reactor, 20);
        CHECK_EQ(std::string("PUSH") + kNoScreen, log.take());

        // Off again: silent.
        bridge.setKeyLog(false);
        bridge.setOwned(true);
        bridge.handleZbe3(left);
        CHECK_EQ(std::string(), log.take());
    }
    plat::setLogSink(NULL, NULL);
}

namespace {

struct AirPlayLog {
    std::vector<std::string> lines;
    static void sink(void* ctx, plat::LogLevel, const char* tag, const char* message) {
        if (strcmp(tag, "airplay") == 0 && strncmp(message, "hid media:", 10) == 0) {
            static_cast<AirPlayLog*>(ctx)->lines.push_back(message);
        }
    }
    std::string take() {
        std::string all;
        for (size_t i = 0; i < lines.size(); ++i) {
            all += lines[i] + "\n";
        }
        lines.clear();
        return all;
    }
};

}  // namespace

// Issue #49: one short log line per HID media key sent, without spamming repeats.
TEST_CASE(hidMediaKeyLogging) {
#ifdef _WIN32
    return;
#endif
    plat::Reactor reactor;
    REQUIRE(reactor.init());

    DetRng rng("evo-hid-media-log");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));

    pairing::InMemoryPairingStore store;
    LoopbackPhone phone(reactor, "phone-media-log-ltsk", "11223344-5566-4777-8888-99AABBCCDDEF");
    phone.acc_id = identity.pairing_id;
    phone.acc_ltpk.assign(identity.keys.public_key, identity.keys.public_key + 32);
    REQUIRE(store.save(phone.id, phone.ltsk.public_key));

    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    const info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, cfg, identity, store, rng, sess_listener, media_handler,
                               NULL, srv_cfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0)));

    REQUIRE(phone.connectControl(plat::Address::ipv4Loopback(server.controlPort())));
    REQUIRE(phone.pairVerify());

    plat::UdpSocket phone_timing;
    REQUIRE(phone_timing.open(plat::Address::ipv4Loopback(0)));
    int64_t srv_event_port = 0;
    REQUIRE(phone.setupSession(phone_timing.port(), srv_event_port));
    REQUIRE(phone.connectEvent(plat::Address::ipv4Loopback(static_cast<uint16_t>(srv_event_port))));
    REQUIRE(server.hasEventConnection());

    AirPlayLog log;
    plat::setLogSink(&AirPlayLog::sink, &log);
    {
        plat::EvoInputBridge bridge(reactor, server);
        bridge.setMediaSkipEnabled(true);
        bridge.setClockForTest(&fakePttClock);

        // Single wheel Next press+release logged even with key_log_ off.
        g_fake_ptt_ms = 1000U;
        bridge.handleMflSkip(2);
        g_fake_ptt_ms = 1100U;
        bridge.handleMflSkip(0);
        std::vector<bplist::Value> cmds;
        REQUIRE(phone.readEventCommands(2U, cmds, 2000));
        CHECK_EQ(std::string("hid media: next (press+release)\n"), log.take());

        // Wheel roller turns are logged individually, not coalesced.
        bridge.handleMflRotaryTurn(2);
        bridge.handleMflRotaryTurn(1);
        REQUIRE(phone.readEventCommands(4U, cmds, 2000));
        CHECK_EQ(std::string("hid media: next (press+release)\n"
                             "hid media: previous (press+release)\n"),
                 log.take());

        // Play/Pause and route-taken Pause.
        g_fake_ptt_ms = 2000U;
        bridge.handleMflRotaryPress(true);
        g_fake_ptt_ms = 2100U;
        bridge.handleMflRotaryPress(false);
        REQUIRE(server.sendHidReports(hid::kUidMedia, hid::mediaPressReports(hid::MEDIA_PAUSE)));
        REQUIRE(phone.readEventCommands(4U, cmds, 2000));
        CHECK_EQ(std::string("hid media: play_pause (press+release)\n"
                             "hid media: pause (press+release)\n"),
                 log.take());

        // Separate press / held repeats / release: repeats do not spam.
        REQUIRE(server.sendHidReport(hid::kUidMedia, hid::mediaReport(hid::MEDIA_NEXT)));
        REQUIRE(server.sendHidReport(hid::kUidMedia, hid::mediaReport(hid::MEDIA_NEXT)));
        REQUIRE(server.sendHidReport(hid::kUidMedia, hid::mediaReport(hid::MEDIA_NEXT)));
        REQUIRE(server.sendHidReport(hid::kUidMedia, hid::mediaReport(hid::MEDIA_NONE)));
        REQUIRE(server.sendHidReport(hid::kUidMedia, hid::mediaReport(hid::MEDIA_NONE)));
        REQUIRE(phone.readEventCommands(5U, cmds, 2000));
        CHECK_EQ(std::string("hid media: next (press)\n"
                             "hid media: next (release)\n"),
                 log.take());

        // Non-media HID reports are not logged here.
        hid::KnobState ks;
        ks.select = true;
        REQUIRE(server.sendHidReports(hid::kUidKnob, hid::momentaryKnobReports(ks)));
        REQUIRE(phone.readEventCommands(2U, cmds, 2000));
        CHECK_EQ(std::string(), log.take());

        // Unsent reports (after stop) are not logged.
        server.stop();
        CHECK(!server.sendHidReports(hid::kUidMedia, hid::mediaPressReports(hid::MEDIA_NEXT)));
        CHECK_EQ(std::string(), log.take());
    }
    plat::setLogSink(NULL, NULL);
}

TEST_CASE(controllerKeysOpenCarPlayApps) {
    plat::Reactor reactor;
    REQUIRE(reactor.init());
    DetRng rng("evo-shortcuts");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));
    pairing::InMemoryPairingStore store;
    LoopbackPhone phone(reactor, "phone-shortcuts-ltsk", "11223344-5566-4777-8888-99AABBCCDDEE");
    phone.acc_id = identity.pairing_id;
    phone.acc_ltpk.assign(identity.keys.public_key, identity.keys.public_key + 32);
    REQUIRE(store.save(phone.id, phone.ltsk.public_key));

    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, info::bmwEntryNav2_800x480(true), identity, store, rng,
                               sess_listener, media_handler, NULL, srv_cfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0)));
    REQUIRE(phone.connectControl(plat::Address::ipv4Loopback(server.controlPort())));
    REQUIRE(phone.pairVerify());
    plat::UdpSocket phone_timing;
    REQUIRE(phone_timing.open(plat::Address::ipv4Loopback(0)));
    int64_t srv_event_port = 0;
    REQUIRE(phone.setupSession(phone_timing.port(), srv_event_port));
    REQUIRE(phone.connectEvent(plat::Address::ipv4Loopback(static_cast<uint16_t>(srv_event_port))));
    REQUIRE(server.hasEventConnection());

    plat::EvoInputBridgeConfig br_cfg;
    br_cfg.menu_to_carplay = false;
    plat::EvoInputBridge bridge(reactor, server, br_cfg);
    // Nothing is sent while CarPlay is hidden or has no picture yet, for COM in a call through the
    // car's Bluetooth, and for MENU and OPTION.
    bridge.handleHardKey(plat::kCcsKeyNav, true, "NAV");
    bridge.setOwned(true);
    bridge.setPictureStarted(false);
    bridge.handleHardKey(plat::kCcsKeyMedia, true, "MEDIA");
    bridge.setPictureStarted(true);
    bridge.setPhoneToIdrive(true);
    bridge.handleHardKey(plat::kCcsKeyCom, true, "COM");
    bridge.setPhoneToIdrive(false);
    bridge.handleHardKey(plat::kCcsKeyMenu, true, "MENU");
    bridge.handleHardKey(plat::kCcsKeyOption, true, "OPTION");

    const plat::CcsKey keys[] = {plat::kCcsKeyMap, plat::kCcsKeyNav, plat::kCcsKeyMedia, plat::kCcsKeyCom};
    const char* const urls[] = {"maps:", "maps:", "nowplaying:", "mobilephone:"};
    for (size_t i = 0; i < 4U; ++i) {
        bridge.handleHardKey(keys[i], true, "KEY");
        bridge.handleHardKey(keys[i], false, "KEY");
    }
    // The controller's own report of MEDIA and COM adds no play/pause and no hook switch.
    hid::Zbe3Event ev;
    ev.button_mask = static_cast<uint8_t>(hid::zbe3::kBtnMedia | hid::zbe3::kBtnCom);
    bridge.handleZbe3(ev);
    ev.button_mask = hid::zbe3::kBtnBack;
    bridge.handleZbe3(ev);

    std::vector<bplist::Value> cmds;
    REQUIRE(phone.readEventCommands(5U, cmds, 3000));
    REQUIRE(cmds.size() == 5U);
    for (size_t i = 0; i < 4U; ++i) {
        CHECK_EQ(std::string("requestUI"), strAt(cmds[i], "type"));
        const bplist::Value* params = cmds[i].find("params");
        REQUIRE(params != NULL);
        CHECK_EQ(std::string(urls[i]), strAt(*params, "url"));
    }
    CHECK_EQ(std::string("hidSendReport"), strAt(cmds[4], "type"));  // BACK
    CHECK_EQ(0ULL, bridge.mediaReportsSent());
    CHECK_EQ(0ULL, bridge.telephonyReportsSent());
    server.stop();
}

namespace {

struct KnobLog {
    std::vector<std::string> lines;
    static void sink(void* ctx, plat::LogLevel, const char* tag, const char* message) {
        if (strcmp(tag, "knob") == 0) {
            static_cast<KnobLog*>(ctx)->lines.push_back(message);
        }
    }
};

uint32_t g_knob_log_ms = 0U;
uint32_t knobLogClock() { return g_knob_log_ms; }

}  // namespace

// Issue #54: controller functions that are not decoded are logged and change nothing else.
TEST_CASE(knobLogsUnhandledControllerMessages) {
    KnobRecord rec;
    plat::EvoKnob knob;
    knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
    knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
    knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);
    knob.setOwned(true);
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);

    uint8_t data[20];
    for (size_t i = 0; i < sizeof(data); ++i) {
        data[i] = static_cast<uint8_t>(0xF0U + i);
    }
    knob.onMessage(msgView(0xE5U, 0x03U, 0xC41U, plat::kMostOpStatus, data, 3U));
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC45U, plat::kMostOpError, data, 16U));
    knob.onMessage(msgView(0xE5U, 0x05U, 0xC46U, plat::kMostOpStatus, data, 20U));
    knob.onMessage(msgView(0xE5U, 0x03U, 0xC42U, plat::kMostOpStatus, NULL, 0U));
    knob.onMessage(msgView(0xE5U, 0x03U, 0xC42U, plat::kMostOpStatus, NULL, 5U));
    CHECK_EQ(5U, log.lines.size());
    if (log.lines.size() == 5U) {
        const std::string head = "controller message not handled: ";
        CHECK_EQ(head + "E5.03 fkt 0xc41 op 0xc, 3 bytes: f0 f1 f2", log.lines[0]);
        CHECK_EQ(head + "E5.01 fkt 0xc45 op 0xf, 16 bytes: f0 f1 f2 f3 f4 f5 f6 f7 f8 f9 fa fb "
                        "fc fd fe ff", log.lines[1]);
        CHECK_EQ(head + "E5.05 fkt 0xc46 op 0xc, 20 bytes: f0 f1 f2 f3 f4 f5 f6 f7 f8 f9 fa fb "
                        "fc fd fe ff ...", log.lines[2]);
        CHECK_EQ(head + "E5.03 fkt 0xc42 op 0xc, 0 bytes", log.lines[3]);
        CHECK_EQ(head + "E5.03 fkt 0xc42 op 0xc, 5 bytes", log.lines[4]);
    }
    CHECK(rec.zbe3.empty());
    CHECK(knob.protocol() == plat::CcsProtocol::kUnknown);

    // A decoded function: only the line about the protocol, which was there before.
    log.lines.clear();
    const uint8_t rotary[5] = {0U, 0U, 1U, 0U, 0U};
    knob.onMessage(msgView(0xE5U, 0x03U, 0xC46U, plat::kMostOpStatus, rotary, 5U));
    CHECK_EQ(1U, log.lines.size());
    CHECK(knob.protocol() == plat::CcsProtocol::kCcs35up);
    plat::setLogSink(NULL, NULL);
}

#ifndef _WIN32
namespace {

/// What went to vmostd, as "e5.01.c43 " per read-only Get and "?" for anything else.
std::string sentGets(FakeVmostServer& fake) {
    plat::LockGuard lock(fake.mutex);
    std::string out;
    for (size_t i = 0; i < fake.sent_gets.size(); ++i) {
        const FakeVmostServer::SentMsg& s = fake.sent_gets[i];
        char one[32];
        snprintf(one, sizeof(one), "%02x.%02x.%03x ", s.fblock, s.inst, s.fkt);
        const bool volume_level = s.fblock == 0x20U;
        out += (s.op == plat::kMostOpGet && s.addr == 0xFFFFU &&
                s.data.size() == (volume_level ? 2U : 0U)) ? one : "?";
    }
    return out;
}

const char kUsualGets[] =
    "e5.03.c46 e5.03.c47 e5.03.c4f e5.01.c10 e5.01.c20 "
    "15.0c.c01 15.0c.c04 15.0c.c07 "
    "15.02.401 15.02.400 15.02.512 15.02.513 15.02.511 15.02.c30 15.02.c31 20.00.c08 ";
const char kTouchGets[] =
    "e5.01.c41 e5.01.c42 e5.01.c43 e5.01.c44 e5.01.c45 "
    "e5.03.c41 e5.03.c42 e5.03.c43 e5.03.c44 e5.03.c45 ";
const char kGearGets[] = "05.00.228 05.00.22c ";
const unsigned kKeptGets = 28U;  // all three together
const char kTouchAsked[] = "asked the controller for its touch functions (Keep logs is on, #54)";

/// The payloads of the Sets that switch touch reports on, one per line; "?" for any other message
/// that is not a read-only Get.
std::string sentTouchSets(FakeVmostServer& fake) {
    plat::LockGuard lock(fake.mutex);
    std::string out;
    for (size_t i = 0; i < fake.sent_gets.size(); ++i) {
        const FakeVmostServer::SentMsg& s = fake.sent_gets[i];
        if (s.op == plat::kMostOpGet) {
            continue;
        }
        if (s.op != 0U || s.addr != 0xFFFFU || s.fblock != 0xE5U || s.inst != 0x01U ||
            s.fkt != 0xC41U) {
            out += "?";
            continue;
        }
        for (size_t j = 0; j < s.data.size(); ++j) {
            char one[8];
            snprintf(one, sizeof(one), "%02x", s.data[j]);
            out += one;
        }
        out += "\n";
    }
    return out;
}

/// What a controller with a touch surface answers while nothing touches it.
const uint8_t kNoTouch[13] = {0xFFU, 0x0FU, 0xFFU, 0x0FU, 0xFFU, 0x0FU, 0x0FU,
                              0xFFU, 0xFFU, 0x03U, 0x0FU, 0xFFU, 0xFFU};

/// Until the reader has taken every message; the last one may still be in work.
void waitFakeRead(FakeVmostServer& fake) {
    const int64_t deadline = plat::monotonicMillis() + 3000;
    pollfd left;
    left.fd = fake.fds[0];
    left.events = POLLIN;
    do {
        sleepMs(5);
        left.revents = 0;
    } while (poll(&left, 1, 0) > 0 && plat::monotonicMillis() < deadline);
}

int countLines(const KnobLog& log, const std::string& line) {
    return static_cast<int>(std::count(log.lines.begin(), log.lines.end(), line));
}

/// A bridge with no phone behind it.
struct BridgeForKnob {
    plat::Reactor reactor;
    DetRng rng;
    pairing::Identity identity;
    pairing::InMemoryPairingStore store;
    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    plat::SessionServer server;
    plat::EvoInputBridge bridge;

    BridgeForKnob()
        : rng("evo-knob-touch"),
          server(reactor, info::bmwEntryNav2_800x480(true), identity, store, rng, sess_listener,
                 media_handler, NULL, plat::SessionServerConfig()),
          bridge(reactor, server) {}
};

plat::EvoKnobConfig fakeKnobConfig() {
    plat::EvoKnobConfig cfg;
    cfg.mode = plat::kInputForward;
    cfg.query_older_immediately = true;
    cfg.use_api_override = true;
    cfg.api_override = makeFakeVmostApi();
    return cfg;
}

}  // namespace

// Issue #54: without "Keep logs" exactly the usual Gets are sent. Turned on later, the touch
// functions are asked for once, and once more on a new connection.
TEST_CASE(knobAsksTouchFunctionsOnlyWhileLogIsKept) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    KnobLog log;  // read only while the vMOST thread is stopped
    plat::setLogSink(&KnobLog::sink, &log);
    BridgeForKnob b;
    REQUIRE(b.reactor.init());
    plat::EvoInputBridge& bridge = b.bridge;
    plat::EvoKnob knob;
    bridge.attach(&knob, NULL);

    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, 16U);
    sleepMs(350);  // more than three turns of the reader
    CHECK_EQ(std::string(kUsualGets), sentGets(fake));

    // The way the daemon turns it on.
    bridge.setKeyLog(true);
    waitFakeGets(fake, kKeptGets);
    sleepMs(350);
    CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
    bridge.setKeyLog(false);
    sleepMs(150);
    bridge.setKeyLog(true);
    sleepMs(350);
    CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
    knob.stop();
    CHECK_EQ(1, static_cast<int>(std::count(log.lines.begin(), log.lines.end(),
                                            std::string(kTouchAsked))));

    {
        plat::LockGuard lock(fake.mutex);
        fake.sent_gets.clear();
    }
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, kKeptGets);
    knob.stop();
    CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
    bridge.detach();
    plat::setLogSink(NULL, NULL);
    g_fake_vmost = NULL;
}

// Kept from the start, also when the bridge knew it before it got the knob: asked once.
TEST_CASE(knobAsksTouchFunctionsOnceWhenLogIsKeptFromTheStart) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    BridgeForKnob b;
    REQUIRE(b.reactor.init());
    plat::EvoInputBridge& bridge = b.bridge;
    plat::EvoKnob knob;
    bridge.setKeyLog(true);
    bridge.attach(&knob, NULL);
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, kKeptGets);
    sleepMs(350);
    CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
    CHECK_EQ(kKeptGets, knob.filterGetsSent());
    knob.stop();
    bridge.detach();
    g_fake_vmost = NULL;
}

// The car does not know a touch function: the Error is logged and changes nothing.
TEST_CASE(knobTouchFunctionErrorChangesNoInput) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);
    KnobRecord rec;
    plat::EvoKnob knob;
    knob.setOwned(true);
    knob.setLogKept(true);
    knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
    knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
    REQUIRE(knob.start(fakeKnobConfig(), &KnobRecord::onCcs, &rec));
    waitFakeGets(fake, kKeptGets);
    CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));

    // The payloads would be a pressed key and a turn if they were read as such.
    const uint8_t error[7] = {0x03U, 0U, 1U, 1U, 0U, 0U, 1U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC43U, plat::kMostOpError, error, 1U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC30U, plat::kMostOpError, error, 7U));
    REQUIRE(fake.inject(0xE5U, 0x03U, 0xC43U, plat::kMostOpError, error, 7U));
    waitFakeRead(fake);  // stop() then lets the reader finish the last one
    knob.stop();

    CHECK_EQ(3U, knob.e5MessagesReceived());
    CHECK(knob.protocol() == plat::CcsProtocol::kUnknown);
    CHECK(rec.ccs.empty());
    CHECK(rec.zbe3.empty());
    CHECK(rec.hard_keys.empty());
    const std::string line = "controller message not handled: E5.01 fkt 0xc43 op 0xf, 1 bytes: 03";
    CHECK_EQ(1, static_cast<int>(std::count(log.lines.begin(), log.lines.end(), line)));

    // The controller itself is still read.
    const uint8_t menu_dn[7] = {0U, 0U, 1U, 1U, 0U, 0x00U, 0x01U};
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC20U, plat::kMostOpStatus, menu_dn, 7U));
    CHECK(knob.protocol() == plat::CcsProtocol::kOlder);
    CHECK_EQ(1U, rec.hard_keys.size());
    plat::setLogSink(NULL, NULL);
    g_fake_vmost = NULL;
}

// Issue #54: a controller with a touch surface is told to report it, once each time CarPlay takes the
// screen, with a counter that runs from 0 to 14 and never with an "off".
TEST_CASE(knobSwitchesTouchReportsOnWhenCarPlayTakesTheScreen) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);
    plat::EvoKnob knob;
    knob.setLogKept(true);
    knob.setOwned(true);
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, kKeptGets);
    sleepMs(250);
    CHECK_EQ(std::string(), sentTouchSets(fake));  // not known yet to have a touch surface

    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, kNoTouch, 11U));
    waitFakeGets(fake, kKeptGets + 1U);
    knob.setOwned(true);  // not a new take
    sleepMs(350);
    std::string expected = "0100ff000000bf01\n";
    CHECK_EQ(expected, sentTouchSets(fake));

    for (unsigned i = 0; i < 16U; ++i) {
        knob.setOwned(false);
        if (i == 0U) {
            sleepMs(250);  // leaving the screen sends nothing
            CHECK_EQ(expected, sentTouchSets(fake));
        }
        knob.setOwned(true);
        waitFakeGets(fake, kKeptGets + 2U + i);
        char one[24];
        snprintf(one, sizeof(one), "%02x00ff000000bf01\n", (i + 2U) % 15U);
        expected += one;
    }
    CHECK_EQ(expected, sentTouchSets(fake));

    // "Keep logs" is turned off: no more of them.
    knob.setLogKept(false);
    knob.setOwned(false);
    knob.setOwned(true);
    sleepMs(250);
    knob.stop();
    CHECK_EQ(expected, sentTouchSets(fake));
    CHECK_EQ(1, countLines(log, "the controller has a touch surface: status of E5.01 fkt 0xc43 (#54)"));
    CHECK_EQ(2, countLines(log, "asked the controller to report touch (counter 1; Keep logs is on, #54)"));
    CHECK_EQ(1, countLines(log, "asked the controller to report touch (counter 0; Keep logs is on, #54)"));
    CHECK_EQ(1, countLines(log, "CarPlay left the screen"));
    CHECK_EQ(2, countLines(log, "CarPlay has the screen"));
    plat::setLogSink(NULL, NULL);
    g_fake_vmost = NULL;
}

// Without "Keep logs" not one message more or different goes out, whatever the controller reports.
TEST_CASE(knobSendsNothingNewWithoutKeptLog) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    plat::EvoKnob knob;
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, 16U);
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, kNoTouch, 11U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC44U, plat::kMostOpStatus, kNoTouch, 13U));
    waitFakeRead(fake);
    knob.setOwned(true);
    sleepMs(250);
    knob.setOwned(false);
    knob.setOwned(true);
    sleepMs(250);
    knob.stop();
    CHECK_EQ(std::string(kUsualGets), sentGets(fake));
    CHECK_EQ(6U, fake.registered.size());
    CHECK_EQ(6U, fake.deregistered.size());
    g_fake_vmost = NULL;
}

// Issue #58: with "Keep logs" the car is asked for its gear, and a missing answer is said once.
TEST_CASE(knobAsksForTheGearWhileLogIsKept) {
    for (int answered = 0; answered < 2; ++answered) {
        FakeVmostServer fake;
        REQUIRE(fake.init());
        g_fake_vmost = &fake;
        KnobLog log;
        plat::setLogSink(&KnobLog::sink, &log);
        plat::EvoKnob knob;
        g_knob_log_ms = 0xFFFFFF00U;  // wraps while waiting
        knob.setClockForTest(&knobLogClock);
        knob.setLogKept(true);
        REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
        waitFakeGets(fake, kKeptGets);
        sleepMs(250);
        CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
        if (answered != 0) {
            const uint8_t park[1] = {3U};
            REQUIRE(fake.inject(0x05U, 0x00U, 0x228U, plat::kMostOpStatus, park, 1U));
            waitFakeRead(fake);
            sleepMs(50);
        }
        g_knob_log_ms += 9999U;
        sleepMs(250);
        {
            plat::LockGuard lock(fake.mutex);
            REQUIRE(fake.registered.size() == 7U);
            CHECK_EQ(0x05U, static_cast<unsigned>(fake.registered[6].fblock));
            CHECK_EQ(0x00U, static_cast<unsigned>(fake.registered[6].inst));
        }
        g_knob_log_ms += 1U;
        sleepMs(250);
        g_knob_log_ms += 20000U;
        sleepMs(150);
        knob.stop();
        CHECK_EQ(1, countLines(log, "asked the car for its gear (Keep logs is on, #58)"));
        CHECK_EQ(answered, countLines(log, "gear box: 3 (03)"));
        CHECK_EQ(1 - answered, countLines(log, "the car did not answer the gear request"));
        CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
        CHECK_EQ(7U, fake.deregistered.size());
        plat::setLogSink(NULL, NULL);
        g_fake_vmost = NULL;
    }
}

namespace {

struct GearRecord {
    plat::Mutex mutex;
    std::string seen;  // R: reverse, d: not
    static void cb(bool reverse, void* user) {
        GearRecord* self = static_cast<GearRecord*>(user);
        plat::LockGuard lock(self->mutex);
        self->seen += reverse ? 'R' : 'd';
    }
    std::string get() {
        plat::LockGuard lock(mutex);
        return seen;
    }
    bool wait(const std::string& expected) {
        const int64_t dl = plat::monotonicMillis() + 3000;
        while (get() != expected && plat::monotonicMillis() < dl) {
            sleepMs(5);
        }
        return get() == expected;
    }
};

}  // namespace

// Issue #58: the log is no longer kept while the car is in reverse. The car is still listened to, so
// reverse ends when the car says so, or with the connection; it never stays for good.
TEST_CASE(knobFollowsTheGearUntilTheConnectionEnds) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    GearRecord rec;
    plat::EvoKnob knob;
    knob.setGearCallback(&GearRecord::cb, &rec);
    knob.setLogKept(true);
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, kKeptGets);
    const uint8_t reverse[1] = {2U};
    const uint8_t drive[1] = {5U};
    REQUIRE(fake.inject(0x05U, 0x00U, 0x22CU, plat::kMostOpStatus, reverse, 1U));
    CHECK(rec.wait("R"));
    knob.setLogKept(false);
    sleepMs(250);
    CHECK_EQ(std::string("R"), rec.get());
    {
        plat::LockGuard lock(fake.mutex);
        CHECK_EQ(0U, fake.deregistered.size());
    }
    REQUIRE(fake.inject(0x05U, 0x00U, 0x22CU, plat::kMostOpStatus, drive, 1U));
    CHECK(rec.wait("Rd"));
    REQUIRE(fake.inject(0x05U, 0x00U, 0x22CU, plat::kMostOpStatus, reverse, 1U));
    CHECK(rec.wait("RdR"));
    close(fake.fds[1]);  // vmostd is gone
    fake.fds[1] = -1;
    CHECK(rec.wait("RdRd"));
    knob.stop();
    CHECK_EQ(std::string("RdRd"), rec.get());
    CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
    g_fake_vmost = NULL;
}

// A controller without a touch surface answers with errors, or not at all: it never gets the Set.
TEST_CASE(knobNeverSwitchesTouchOnWithoutTouchSurface) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    plat::EvoKnob knob;
    knob.setLogKept(true);
    knob.setOwned(true);
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, kKeptGets);
    const uint8_t error[1] = {0x03U};
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC43U, plat::kMostOpError, error, 1U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC44U, plat::kMostOpError, error, 1U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC44U, plat::kMostOpStatus, NULL, 0U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC42U, plat::kMostOpStatus, kNoTouch, 13U));
    REQUIRE(fake.inject(0xE5U, 0x03U, 0xC43U, plat::kMostOpStatus, kNoTouch, 11U));
    waitFakeRead(fake);
    knob.setOwned(false);
    knob.setOwned(true);
    sleepMs(250);
    knob.stop();
    CHECK_EQ(std::string(kUsualGets) + kTouchGets + kGearGets, sentGets(fake));
    g_fake_vmost = NULL;
}

// The controller refuses the Set: said once, and not sent again before the next connection.
TEST_CASE(knobStopsAskingForTouchReportsAfterAnError) {
    FakeVmostServer fake;
    REQUIRE(fake.init());
    g_fake_vmost = &fake;
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);
    plat::EvoKnob knob;
    knob.setLogKept(true);
    knob.setOwned(true);
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, kKeptGets);
    const uint8_t error[1] = {0x04U};
    // The answer to the Get of the same function, before the Set: not a refusal of the Set.
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC41U, plat::kMostOpError, error, 1U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC44U, plat::kMostOpStatus, kNoTouch, 13U));
    waitFakeGets(fake, kKeptGets + 1U);
    CHECK_EQ(std::string("0100ff000000bf01\n"), sentTouchSets(fake));
    sleepMs(50);  // the reader notes the Set right after it was sent

    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC41U, plat::kMostOpError, error, 1U));
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC41U, plat::kMostOpError, error, 1U));
    waitFakeRead(fake);
    sleepMs(50);
    for (int i = 0; i < 3; ++i) {
        knob.setOwned(false);
        knob.setOwned(true);
        sleepMs(150);
    }
    CHECK_EQ(std::string("0100ff000000bf01\n"), sentTouchSets(fake));
    knob.stop();
    CHECK_EQ(1, countLines(log, "the controller refused to report touch, not asked again: op 0xf, "
                                "1 bytes: 04"));

    // A new connection: one more try.
    {
        plat::LockGuard lock(fake.mutex);
        fake.sent_gets.clear();
    }
    REQUIRE(knob.start(fakeKnobConfig(), NULL, NULL));
    waitFakeGets(fake, kKeptGets);
    REQUIRE(fake.inject(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, kNoTouch, 11U));
    waitFakeGets(fake, kKeptGets + 1U);
    knob.stop();
    CHECK_EQ(std::string("0200ff000000bf01\n"), sentTouchSets(fake));
    plat::setLogSink(NULL, NULL);
    g_fake_vmost = NULL;
}
#endif  // !_WIN32

// Issue #54: the gestures of the touch surface, in words and as they came. Nothing goes to the iPhone.
TEST_CASE(knobLogsTouchGestures) {
    KnobRecord rec;
    plat::EvoKnob knob;
    knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
    knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
    knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);
    knob.setOwned(true);
    knob.setLogKept(true);
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);
    const uint8_t pan[11] = {0x03U, 0x07U, 0xCFU, 0x07U, 0xE3U, 0x02U, 0U, 0U, 0U, 0U, 0x01U};
    const uint8_t swipe[11] = {0x04U, 0x07U, 0x87U, 0x08U, 0x23U, 0x04U, 0U, 0U, 0U, 0U, 0x02U};
    const uint8_t none[11] = {0xFFU, 0x0FU, 0xFFU, 0x0FU, 0xFFU, 0x0FU, 0x0FU, 0xFFU, 0xFFU, 0x03U,
                              0x0FU};
    const uint8_t odd[11] = {0x2AU, 0x07U, 0xFFU, 0x07U, 0xFFU, 0x03U, 0U, 0U, 0U, 0U, 0U};
    uint8_t position[13];
    for (size_t i = 0; i < sizeof(position); ++i) {
        position[i] = static_cast<uint8_t>(i);
    }
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, pan, 11U));
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, swipe, 11U));
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, none, 11U));
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, odd, 11U));
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC44U, plat::kMostOpStatus, position, 13U));
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, pan, 10U));  // too short
    CHECK_EQ(7U, log.lines.size());
    if (log.lines.size() == 7U) {
        CHECK_EQ(std::string("the controller has a touch surface: status of E5.01 fkt 0xc43 (#54)"),
                 log.lines[0]);
        CHECK_EQ(std::string("touch gesture: pan, state move, dx -48, dy -28, 1 finger; "
                             "11 bytes: 03 07 cf 07 e3 02 00 00 00 00 01"), log.lines[1]);
        CHECK_EQ(std::string("touch gesture: swipe, state end, dx -120, dy +36, 2 fingers; "
                             "11 bytes: 04 07 87 08 23 04 00 00 00 00 02"), log.lines[2]);
        CHECK_EQ(std::string("touch gesture: none, state none, dx none, dy none, no fingers; "
                             "11 bytes: ff 0f ff 0f ff 0f 0f ff ff 03 0f"), log.lines[3]);
        CHECK_EQ(std::string("touch gesture: not known, state not known, dx +0, dy +0, 0 fingers; "
                             "11 bytes: 2a 07 ff 07 ff 03 00 00 00 00 00"), log.lines[4]);
        CHECK_EQ(std::string("touch position: 13 bytes: 00 01 02 03 04 05 06 07 08 09 0a 0b 0c"),
                 log.lines[5]);
        CHECK_EQ(std::string("controller message not handled: E5.01 fkt 0xc43 op 0xc, "
                             "10 bytes: 03 07 cf 07 e3 02 00 00 00 00"), log.lines[6]);
    }
    // Without "Keep logs" they are what they were before.
    log.lines.clear();
    knob.setLogKept(false);
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, pan, 11U));
    CHECK_EQ(1U, log.lines.size());
    CHECK_EQ(std::string("controller message not handled: E5.01 fkt 0xc43 op 0xc, "
                         "11 bytes: 03 07 cf 07 e3 02 00 00 00 00 01"),
             log.lines.empty() ? std::string() : log.lines.back());
    CHECK(rec.ccs.empty());
    CHECK(rec.zbe3.empty());
    CHECK(rec.hard_keys.empty());
    plat::setLogSink(NULL, NULL);
}

// Six seconds of a moving finger are shown whole; a finger that never stops is not.
TEST_CASE(knobTouchGestureLogIsLimited) {
    plat::EvoKnob knob;
    knob.setClockForTest(&knobLogClock);
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    knob.setLogKept(true);
    KnobLog log;
    const uint8_t pan[13] = {0x03U, 0x07U, 0xCFU, 0x07U, 0xE3U, 0x02U, 0U, 0U, 0U, 0U, 0x01U, 0U, 0U};
    g_knob_log_ms = 0xFFFFF000U;  // the clock wraps on the way
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC42U, plat::kMostOpStatus, pan, 1U));
    plat::setLogSink(&KnobLog::sink, &log);
    for (int i = 0; i < 100; ++i) {  // both functions, every 80 ms, for 8 s
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, pan, 11U));
        knob.onMessage(msgView(0xE5U, 0x01U, 0xC44U, plat::kMostOpStatus, pan, 13U));
        g_knob_log_ms += 80U;
    }
    CHECK_EQ(151U, log.lines.size());  // and the line about the touch surface
    g_knob_log_ms += 2000U;
    knob.pollTurnForTest();
    knob.pollTurnForTest();
    CHECK_EQ(152U, log.lines.size());
    CHECK_EQ(std::string("touch messages: 50 more not shown"),
             log.lines.empty() ? std::string() : log.lines.back());
    // The next finger is shown again.
    knob.onMessage(msgView(0xE5U, 0x01U, 0xC43U, plat::kMostOpStatus, pan, 11U));
    CHECK_EQ(153U, log.lines.size());
    plat::setLogSink(NULL, NULL);
}

#ifndef _WIN32
// Issue #58: either function is enough for reverse; one call per change.
TEST_CASE(knobReportsReverseWhenEitherGearFunctionDoes) {
    const uint8_t rev[1] = {2U};
    const uint8_t park[1] = {3U};
    const uint8_t none[1] = {15U};
    const struct {
        uint8_t inst;
        uint16_t fkt;
        uint32_t op;
        const uint8_t* data;
        const char* seen;
    } steps[] = {
        {0U, 0x22CU, plat::kMostOpStatus, park, ""},
        {0U, 0x22CU, plat::kMostOpStatus, rev, "R"},     // the other one has never answered
        {0U, 0x22CU, plat::kMostOpStatus, rev, "R"},
        {0U, 0x228U, plat::kMostOpStatus, rev, "R"},
        {0U, 0x22CU, plat::kMostOpStatus, park, "R"},    // they disagree
        {0U, 0x228U, plat::kMostOpStatus, NULL, "R"},    // no value: nothing new
        {0U, 0x228U, plat::kMostOpError, park, "R"},
        {0U, 0x229U, plat::kMostOpStatus, park, "R"},    // another function, another instance
        {1U, 0x228U, plat::kMostOpStatus, park, "R"},
        {0U, 0x228U, plat::kMostOpStatus, none, "Rd"},
        {0U, 0x228U, plat::kMostOpError, rev, "Rd"},
        {0U, 0x228U, plat::kMostOpStatus, rev, "RdR"},   // on its own
        {0U, 0x22CU, plat::kMostOpStatus, park, "RdR"},
        {0U, 0x228U, plat::kMostOpStatus, park, "RdRd"}
    };
    GearRecord rec;
    plat::EvoKnob knob;
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    knob.setGearCallback(&GearRecord::cb, &rec);
    knob.setLogKept(true);
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        knob.onMessage(msgView(0x05U, steps[i].inst, steps[i].fkt, steps[i].op, steps[i].data,
                               steps[i].data != NULL ? 1U : 0U));
        CHECK_EQ(std::string(steps[i].seen), rec.get());
    }
}
#endif

// Issue #58: what the car says about its gear, in the log.
TEST_CASE(knobLogsTheGear) {
    KnobRecord rec;
    plat::EvoKnob knob;
    knob.setClockForTest(&knobLogClock);
    knob.setZbe3Callback(&KnobRecord::onZbe3, &rec);
    knob.setHardKeyCallback(&KnobRecord::onHardKey, &rec);
    knob.attachForTest(plat::kInputForward, &KnobRecord::onCcs, &rec);
    knob.setOwned(true);
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);
    const uint8_t reverse[2] = {2U, 0x10U};
    const uint8_t other[1] = {15U};
    const uint8_t error[1] = {0x03U};

    knob.onMessage(msgView(0x05U, 0x00U, 0x228U, plat::kMostOpStatus, reverse, 1U));
    CHECK(log.lines.empty());  // the log is not kept
    knob.setLogKept(true);
    knob.onMessage(msgView(0x05U, 0x00U, 0x228U, plat::kMostOpStatus, reverse, 1U));
    knob.onMessage(msgView(0x05U, 0x00U, 0x22CU, plat::kMostOpStatus, reverse, 1U));
    knob.onMessage(msgView(0x05U, 0x00U, 0x228U, plat::kMostOpStatus, other, 1U));
    knob.onMessage(msgView(0x05U, 0x00U, 0x22CU, plat::kMostOpStatus, reverse, 2U));
    knob.onMessage(msgView(0x05U, 0x00U, 0x22CU, plat::kMostOpStatus, NULL, 0U));
    knob.onMessage(msgView(0x05U, 0x00U, 0x228U, plat::kMostOpError, error, 1U));
    knob.onMessage(msgView(0x05U, 0x00U, 0x228U, plat::kMostOpError, error, 1U));
    // Another function and another instance.
    knob.onMessage(msgView(0x05U, 0x00U, 0x229U, plat::kMostOpStatus, reverse, 1U));
    knob.onMessage(msgView(0x05U, 0x01U, 0x228U, plat::kMostOpStatus, reverse, 1U));
    CHECK_EQ(6U, log.lines.size());
    if (log.lines.size() == 6U) {
        CHECK_EQ(std::string("gear box: reverse (02)"), log.lines[0]);
        CHECK_EQ(std::string("reverse gear: engaged (02)"), log.lines[1]);
        CHECK_EQ(std::string("gear box: 15 (0f)"), log.lines[2]);
        CHECK_EQ(std::string("reverse gear: engaged (02 10)"), log.lines[3]);
        CHECK_EQ(std::string("reverse gear: no value"), log.lines[4]);
        CHECK_EQ(std::string("gear box: the car answered with an error, op 0xf, 1 bytes: 03"),
                 log.lines[5]);
    }
    CHECK(rec.ccs.empty());
    CHECK(rec.zbe3.empty());
    CHECK(rec.hard_keys.empty());
    plat::setLogSink(NULL, NULL);
}

// Any other function of the controller: ten lines a second, then the number left out.
TEST_CASE(knobUnhandledControllerLogIsLimited) {
    plat::EvoKnob knob;
    knob.setClockForTest(&knobLogClock);
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);
    const uint8_t data[2] = {1U, 2U};
    const std::string more = "controller messages not handled: ";

    g_knob_log_ms = 0xFFFFFF00U;  // the clock wraps within the second
    for (int i = 0; i < 100; ++i) {
        knob.onMessage(msgView(0xE5U, 0x03U, 0xC41U, plat::kMostOpStatus, data, 2U));
        g_knob_log_ms += 9U;
    }
    CHECK_EQ(10U, log.lines.size());
    knob.pollTurnForTest();
    CHECK_EQ(10U, log.lines.size());
    // The finger is gone: the number comes without another message, and once.
    g_knob_log_ms += 100U;
    knob.pollTurnForTest();
    knob.pollTurnForTest();
    CHECK_EQ(11U, log.lines.size());
    CHECK_EQ(more + "90 more not shown",
             log.lines.empty() ? std::string() : log.lines.back());

    // It keeps moving into the next second.
    log.lines.clear();
    for (int i = 0; i < 12; ++i) {
        knob.onMessage(msgView(0xE5U, 0x03U, 0xC41U, plat::kMostOpStatus, data, 2U));
    }
    g_knob_log_ms += 1000U;
    knob.onMessage(msgView(0xE5U, 0x03U, 0xC41U, plat::kMostOpStatus, data, 2U));
    CHECK_EQ(12U, log.lines.size());
    if (log.lines.size() == 12U) {
        CHECK_EQ(more + "2 more not shown", log.lines[10]);
    }
    CHECK_EQ(113U, knob.e5MessagesReceived());
    plat::setLogSink(NULL, NULL);
}

// The rules on their own; the statuses in the first block were captured on a car.
TEST_CASE(thumbwheelOneTrackPerTurn) {
    typedef plat::Thumbwheel T;
    const uint32_t still = T::kStillMs;
    const uint32_t list = T::kListMs;
    const uint16_t steps = plat::kMflRotaryStepsFkt;
    const uint16_t press = plat::kMflRotaryPressFkt;
    {
        // At the start, one turn in two bursts, one step the other way.
        T w;
        CHECK(w.status(steps, 0xFFU, false, 100U) == T::kNoInformation);
        CHECK(w.status(press, 3U, false, 100U) == T::kOther);
        CHECK(w.status(steps, 0x7FU, false, 200U) == T::kRest);
        CHECK(w.status(steps, 0x7DU, false, 6691U) == T::kNext);
        CHECK(w.status(steps, 0x7FU, false, 6792U) == T::kRest);
        CHECK(w.status(steps, 0x7EU, false, 6893U) == T::kSameTurn);
        CHECK(w.status(steps, 0x7FU, false, 6993U) == T::kRest);
        CHECK(w.status(steps, 0x80U, false, 9000U) == T::kPrevious);
        CHECK(w.status(steps, 0x7FU, false, 9101U) == T::kRest);
    }
    {
        // A long turn changes one track, however long; the next one after kStillMs still. The
        // clock wraps.
        T w;
        uint32_t t = 0xFFFFFE00U;
        CHECK(w.status(steps, 0x01U, false, t) == T::kNext);
        for (int i = 0; i < 20; ++i) {
            t += still - 1U;
            CHECK(w.status(steps, (i % 2) ? 0x7EU : 0x90U, false, t) == T::kSameTurn);
        }
        t += still;
        CHECK(w.status(steps, 0xFEU, false, t) == T::kPrevious);
    }
    const uint16_t openers[3] = {plat::kMflTelephoneFkt, plat::kMflModeFkt, plat::kMflPttFkt};
    for (size_t i = 0; i < 3U; ++i) {
        // A list on the cluster: its turns, and a press that picks, are iDrive's, kListMs after
        // the last one. A release opens none.
        T w;
        CHECK(w.status(openers[i], 0U, false, 500U) == T::kOther);
        CHECK(w.status(steps, 0x7EU, false, 1000U) == T::kNext);
        CHECK(w.status(openers[i], 1U, false, 5000U) == T::kOther);
        CHECK(w.status(openers[i], 0U, false, 5100U) == T::kOther);
        CHECK(w.status(steps, 0x7EU, false, 5000U + list - 1U) == T::kList);
        CHECK(w.status(press, 1U, false, 5000U + 2U * list - 2U) == T::kList);
        CHECK(w.status(press, 0U, false, 5000U + 2U * list) == T::kOther);
        CHECK(w.status(steps, 0x7EU, false, 5000U + 3U * list - 3U) == T::kList);
        CHECK(w.status(steps, 0x7EU, false, 5000U + 4U * list - 3U) == T::kNext);
    }
    {
        // A press with no list open opens none; during a call every turn is the cluster's, and
        // just after it too.
        T w;
        CHECK(w.status(press, 1U, false, 1000U) == T::kOther);
        CHECK(w.status(steps, 0x80U, false, 1500U) == T::kPrevious);
        CHECK(w.status(steps, 0x80U, true, 3000U) == T::kCall);
        CHECK(w.status(press, 1U, true, 3500U) == T::kCall);
        CHECK(w.status(steps, 0x80U, false, 5000U) == T::kList);
        CHECK(w.status(steps, 0x80U, false, 5000U + list) == T::kPrevious);
    }
}

namespace {

/// A status of the steering wheel at `at_ms` of the knob's clock.
void wheelStatus(plat::EvoKnob& knob, uint32_t at_ms, uint16_t fkt, uint8_t value) {
    g_knob_log_ms = at_ms;
    knob.onMessage(msgView(0x15U, 0x02U, fkt, plat::kMostOpStatus, &value, 1U));
}

}  // namespace

// Issue #49: a roller turned down was read as "up" in one car. The raw byte has to be in the log
// next to what was made of it, a few lines a second at most.
TEST_CASE(knobLogsWheelRollerRawValue) {
    plat::EvoKnob knob;
    knob.setClockForTest(&knobLogClock);
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    knob.setOwned(true);
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);

    const uint16_t steps = plat::kMflRotaryStepsFkt;
    const std::string raw = "wheel roller raw: 1 bytes: ";
    wheelStatus(knob, 1000U, steps, 0x7DU);
    wheelStatus(knob, 1100U, steps, 0x7FU);
    wheelStatus(knob, 1200U, steps, 0x7EU);
    wheelStatus(knob, 1300U, steps, 0xFFU);
    g_knob_log_ms = 3000U;
    const uint8_t above2[2] = {0x81U, 0x05U};
    knob.onMessage(msgView(0x15U, 0x02U, steps, plat::kMostOpStatus, above2, 2U));
    knob.onMessage(msgView(0x15U, 0x02U, steps, plat::kMostOpStatus, NULL, 0U));
    wheelStatus(knob, 5000U, plat::kMflModeFkt, 1U);
    wheelStatus(knob, 5500U, steps, 0x7EU);
    knob.setPhoneToIdrive(true);
    wheelStatus(knob, 7000U, steps, 0x7EU);
    knob.setPhoneToIdrive(false);
    CHECK_EQ(8U, log.lines.size());
    if (log.lines.size() == 8U) {
        CHECK_EQ(raw + "7d, read as next", log.lines[0]);
        CHECK_EQ(raw + "7f, read as rest", log.lines[1]);
        CHECK_EQ(raw + "7e, read as part of the same turn", log.lines[2]);
        CHECK_EQ(raw + "ff, read as no information", log.lines[3]);
        CHECK_EQ(std::string("wheel roller raw: 2 bytes: 81 05, read as previous"), log.lines[4]);
        CHECK_EQ(std::string("wheel roller raw: 0 bytes, read as nothing"), log.lines[5]);
        CHECK_EQ(raw + "7e, read as a turn in the cluster's list", log.lines[6]);
        CHECK_EQ(raw + "7e, read as a turn during a call, left to iDrive", log.lines[7]);
    }

    // A roller that is spun does not flood the log.
    log.lines.clear();
    for (int i = 0; i < 40; ++i) {
        wheelStatus(knob, 40000U, steps, 0x7EU);
    }
    CHECK_EQ(5U, log.lines.size());
    wheelStatus(knob, 41000U, steps, 0x7EU);
    CHECK_EQ(7U, log.lines.size());
    if (log.lines.size() == 7U) {
        CHECK_EQ(std::string("wheel roller lines: 35 more not shown"), log.lines[5]);
    }
    plat::setLogSink(NULL, NULL);
}

// The knob gives the thumbwheel every status of the wheel, also those of keys it handles itself,
// and nothing else.
TEST_CASE(knobThumbwheelTurnsListAndPress) {
    WheelRec rec;
    KnobRecord keys;
    plat::EvoKnob knob;
    knob.setClockForTest(&knobLogClock);
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    knob.setOwned(true);
    knob.setMflRotaryTurnCallback(&WheelRec::onTurn, &rec);
    knob.setMflRotaryPressCallback(&WheelRec::onPress, &rec);
    knob.setMflTelephoneCallback(&KnobRecord::onTel, &keys);
    knob.setMflPttCallback(&KnobRecord::onPtt, &keys);
    const uint16_t steps = plat::kMflRotaryStepsFkt;
    const uint16_t press = plat::kMflRotaryPressFkt;

    // Another instance, a Get's own echo and an empty status are no turns.
    const uint8_t below[1] = {0x7EU};
    g_knob_log_ms = 100U;
    knob.onMessage(msgView(0x15U, 0x0CU, steps, plat::kMostOpStatus, below, 1U));
    knob.onMessage(msgView(0x15U, 0x02U, steps, plat::kMostOpGet, below, 1U));
    knob.onMessage(msgView(0x15U, 0x02U, steps, plat::kMostOpStatus, below, 0U));
    CHECK_EQ(std::string(), rec.take());

    const uint16_t openers[3] = {plat::kMflTelephoneFkt, plat::kMflPttFkt, plat::kMflModeFkt};
    for (uint32_t i = 0; i < 3U; ++i) {
        const uint32_t t = 100000U * (i + 1U);
        // No list: the press plays or pauses.
        wheelStatus(knob, t, press, 1U);
        wheelStatus(knob, t + 100U, press, 0U);
        wheelStatus(knob, t + 1000U, steps, 0x7EU);
        CHECK_EQ(std::string("press release next "), rec.take());

        // The key opens a list: no turn for 12 s, longer with every turn and press, and the press
        // picks from it. A release alone does nothing in the bridge.
        wheelStatus(knob, t + 5000U, openers[i], 1U);
        wheelStatus(knob, t + 5100U, openers[i], 0U);
        wheelStatus(knob, t + 16900U, steps, 0x7EU);
        wheelStatus(knob, t + 17000U, steps, 0x7FU);
        wheelStatus(knob, t + 28800U, steps, 0x80U);
        wheelStatus(knob, t + 40700U, press, 1U);
        CHECK_EQ(std::string(), rec.take());
        wheelStatus(knob, t + 40800U, press, 0U);
        CHECK_EQ(std::string("release "), rec.take());
        wheelStatus(knob, t + 52600U, steps, 0x7EU);
        CHECK_EQ(std::string(), rec.take());
        // 12 s after the last turn the music is back.
        wheelStatus(knob, t + 64600U, steps, 0x7EU);
        CHECK_EQ(std::string("next "), rec.take());
    }
    // The keys themselves still go where they went.
    CHECK_EQ(2U, keys.tel.size());
    CHECK_EQ(2U, keys.ptt.size());

    // A call: nothing, however long, and the list may still be open after it.
    knob.setPhoneToIdrive(true);
    wheelStatus(knob, 500000U, steps, 0x7EU);
    wheelStatus(knob, 530000U, steps, 0x80U);
    knob.setPhoneToIdrive(false);
    wheelStatus(knob, 535000U, steps, 0x7EU);
    CHECK_EQ(std::string(), rec.take());
    wheelStatus(knob, 547000U, steps, 0x80U);
    CHECK_EQ(std::string("previous "), rec.take());
}

// From the wheel's status to the key the iPhone gets (#49, #75).
TEST_CASE(thumbwheelTurnsReachTheIphoneAsOneKeyEach) {
#ifdef _WIN32
    return;
#endif
    plat::Reactor reactor;
    REQUIRE(reactor.init());
    DetRng rng("evo-thumbwheel");
    pairing::Identity identity;
    REQUIRE(pairing::generateIdentity(rng, identity));
    pairing::InMemoryPairingStore store;
    LoopbackPhone phone(reactor, "phone-thumbwheel-ltsk", "11223344-5566-4777-8888-99AABBCCDDF0");
    phone.acc_id = identity.pairing_id;
    phone.acc_ltpk.assign(identity.keys.public_key, identity.keys.public_key + 32);
    REQUIRE(store.save(phone.id, phone.ltsk.public_key));
    session::SessionListener sess_listener;
    session::MediaHandler media_handler;
    const info::AirPlayConfig cfg = info::bmwEntryNav2_800x480(true);
    plat::SessionServerConfig srv_cfg;
    srv_cfg.control_port = 0;
    srv_cfg.ntp_request_interval_ms = 0;
    plat::SessionServer server(reactor, cfg, identity, store, rng, sess_listener, media_handler,
                               NULL, srv_cfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0)));
    REQUIRE(phone.connectControl(plat::Address::ipv4Loopback(server.controlPort())));
    REQUIRE(phone.pairVerify());
    plat::UdpSocket phone_timing;
    REQUIRE(phone_timing.open(plat::Address::ipv4Loopback(0)));
    int64_t srv_event_port = 0;
    REQUIRE(phone.setupSession(phone_timing.port(), srv_event_port));
    REQUIRE(phone.connectEvent(plat::Address::ipv4Loopback(static_cast<uint16_t>(srv_event_port))));
    REQUIRE(server.hasEventConnection());

    {
        plat::EvoInputBridge bridge(reactor, server);
        plat::EvoKnob knob;
        knob.setClockForTest(&knobLogClock);
        knob.attachForTest(plat::kInputForward, NULL, NULL);
        bridge.attach(&knob, NULL);
        bridge.setMediaSkipEnabled(true);
        bridge.setKeyLog(true);
        InputLog log;
        plat::setLogSink(&InputLog::sink, &log);

        const uint16_t steps = plat::kMflRotaryStepsFkt;
        // One click of the wheel (7d, 7f, 7e, 7f), another 500 ms after its last step, one the
        // other way.
        wheelStatus(knob, 1000U, steps, 0x7DU);
        wheelStatus(knob, 1100U, steps, 0x7FU);
        wheelStatus(knob, 1200U, steps, 0x7EU);
        wheelStatus(knob, 1300U, steps, 0x7FU);
        wheelStatus(knob, 1700U, steps, 0x7EU);
        wheelStatus(knob, 1800U, steps, 0x7FU);
        wheelStatus(knob, 3000U, steps, 0x80U);
        std::vector<bplist::Value> cmds;
        REQUIRE(phone.readEventCommands(6U, cmds, 2000));
        const hid::MediaIndex want[6] = {hid::MEDIA_NEXT, hid::MEDIA_NONE, hid::MEDIA_NEXT,
                                         hid::MEDIA_NONE, hid::MEDIA_PREVIOUS, hid::MEDIA_NONE};
        for (size_t i = 0; i < 6U; ++i) {
            const bplist::Value* rep = cmds[i].find("hidReport");
            REQUIRE(rep != NULL && rep->isData());
            CHECK(rep->asData() == hid::mediaReport(want[i]));
        }
        CHECK_EQ(6ULL, bridge.mediaReportsSent());
        bridge.setKeyLog(false);  // writes the turns added up so far
        CHECK_EQ(std::string("wheel roller: 2 next, 1 previous: sent to the iPhone\n"), log.take());
        bridge.setKeyLog(true);

        // The contact list on the cluster: turned and picked from, nothing for the iPhone.
        wheelStatus(knob, 10000U, plat::kMflModeFkt, 1U);
        wheelStatus(knob, 10100U, plat::kMflModeFkt, 0U);
        wheelStatus(knob, 12000U, steps, 0x7EU);
        wheelStatus(knob, 14000U, plat::kMflRotaryPressFkt, 1U);
        wheelStatus(knob, 14100U, plat::kMflRotaryPressFkt, 0U);
        // The call it starts.
        bridge.setPhoneToIdrive(true);
        wheelStatus(knob, 40000U, steps, 0x80U);
        bridge.setPhoneToIdrive(false);
        pumpMs(reactor, 20);
        CHECK_EQ(6ULL, bridge.mediaReportsSent());
        CHECK_EQ(std::string("wheel roller PRESS: dropped: picks from the instrument cluster's "
                             "list\n"),
                 log.take());

        // After it, the press plays or pauses again.
        wheelStatus(knob, 60000U, plat::kMflRotaryPressFkt, 1U);
        wheelStatus(knob, 60100U, plat::kMflRotaryPressFkt, 0U);
        std::vector<bplist::Value> cmds_press;
        REQUIRE(phone.readEventCommands(2U, cmds_press, 2000));
        CHECK_EQ(8ULL, bridge.mediaReportsSent());
        const bplist::Value* rep_press = cmds_press[0].find("hidReport");
        REQUIRE(rep_press != NULL && rep_press->isData());
        CHECK(rep_press->asData() == hid::mediaReport(hid::MEDIA_PLAY_PAUSE));
        plat::setLogSink(NULL, NULL);
        bridge.detach();
    }
    server.stop();
}

// Issue #47: keys of the panel and the wheel with a code that is not in the table.
TEST_CASE(knobLogsUnknownPanelAndWheelKeys) {
    KnobRecord rec;
    plat::EvoKnob knob;
    knob.setMflTelephoneCallback(&KnobRecord::onTel, &rec);
    knob.setMflPttCallback(&KnobRecord::onPtt, &rec);
    knob.setVolumeCallback(&KnobRecord::onVolStep, &rec);
    knob.setClockForTest(&knobLogClock);
    knob.attachForTest(plat::kInputForward, NULL, NULL);
    knob.setOwned(true);
    KnobLog log;
    plat::setLogSink(&KnobLog::sink, &log);

    const uint8_t v0[4] = {0U, 0U, 0U, 0U};
    const uint8_t v1[4] = {1U, 0U, 0U, 0U};
    const uint8_t v2[1] = {2U};
    const uint8_t v3[1] = {3U};
    const uint8_t none[1] = {0xFFU};
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC09U, plat::kMostOpStatus, v1, 1U));
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC09U, plat::kMostOpStatus, v0, 1U));
    knob.onMessage(msgView(0x15U, 0x02U, 0x514U, plat::kMostOpStatus, v2, 1U));
    const uint8_t v4[1] = {4U};
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC07U, plat::kMostOpStatus, v4, 1U));
    CHECK_EQ(4U, log.lines.size());
    if (log.lines.size() == 4U) {
        CHECK_EQ(std::string("panel key not known: 15.0c fkt 0xc09 down, 1 bytes: 01"),
                 log.lines[0]);
        CHECK_EQ(std::string("panel key not known: 15.0c fkt 0xc09 up, 1 bytes: 00"),
                 log.lines[1]);
        CHECK_EQ(std::string("wheel key not known: 15.02 fkt 0x514 down, 1 bytes: 02"),
                 log.lines[2]);
        CHECK_EQ(std::string("panel key not known: 15.0c fkt 0xc07 value not known, 1 bytes: 04"),
                 log.lines[3]);
    }
    CHECK(rec.tel.empty());
    CHECK(rec.ptt.empty());
    CHECK(rec.vol_steps.empty());

    // Codes that are in the table, "no information" and error replies: no line.
    log.lines.clear();
    g_knob_log_ms += 1000U;
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC07U, plat::kMostOpStatus, v2, 1U));
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC07U, plat::kMostOpStatus, v0, 1U));
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC07U, plat::kMostOpStatus, none, 1U));
    // 3 is what the keys report at every start before anything was pressed (seen on a 2019 F20 for
    // the panel's 0xc04 / 0xc07 and the wheel's 0x511 / 0xc31): "not available", not a key.
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC04U, plat::kMostOpStatus, v3, 1U));
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC07U, plat::kMostOpStatus, v3, 1U));
    knob.onMessage(msgView(0x15U, 0x02U, 0x511U, plat::kMostOpStatus, v3, 1U));
    knob.onMessage(msgView(0x15U, 0x02U, 0xC31U, plat::kMostOpStatus, v3, 1U));
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC09U, plat::kMostOpError, v1, 1U));
    knob.onMessage(msgView(0x15U, 0x0CU, 0xC09U, plat::kMostOpStatus, NULL, 1U));
    static const uint16_t kWheel[] = {0x400U, 0x401U, 0x511U, 0x512U, 0x513U, 0xC30U, 0xC31U};
    for (size_t i = 0; i < sizeof(kWheel) / sizeof(kWheel[0]); ++i) {
        knob.onMessage(msgView(0x15U, 0x02U, kWheel[i], plat::kMostOpStatus, v1, 4U));
        knob.onMessage(msgView(0x15U, 0x02U, kWheel[i], plat::kMostOpStatus, v0, 4U));
    }
    // Only the roller (0xc30) has lines of its own.
    CHECK_EQ(2U, log.lines.size());
    for (size_t i = 0; i < log.lines.size(); ++i) {
        CHECK_EQ(0U, log.lines[i].find("wheel roller raw: "));
    }
    log.lines.clear();

    // Five lines a second, then the number left out. The controller's limit is its own.
    for (int i = 0; i < 40; ++i) {
        knob.onMessage(msgView(0x15U, 0x0CU, 0xC09U, plat::kMostOpStatus, v1, 1U));
    }
    CHECK_EQ(5U, log.lines.size());
    knob.onMessage(msgView(0xE5U, 0x03U, 0xC41U, plat::kMostOpStatus, v1, 1U));
    CHECK_EQ(6U, log.lines.size());
    g_knob_log_ms += 1000U;
    knob.pollTurnForTest();
    CHECK_EQ(7U, log.lines.size());
    CHECK_EQ(std::string("keys not known: 35 more not shown"),
             log.lines.empty() ? std::string() : log.lines.back());
    plat::setLogSink(NULL, NULL);
}

int main() {
    return test_support::runAll("test_evo_input");
}
