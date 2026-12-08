#include "carplay/bplist_codec.hpp"
#include "carplay/iap2_wire.hpp"
#include "carplay/lockdown_crypto.hpp"
#include "carplay/lockdown_plist.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/carplay_connectivity.hpp"
#include "carplay/platform/lockdown_openssl.hpp"
#include "carplay/platform/lockdown_storage.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/session_server.hpp"
#include "carplay/platform/tap_iface.hpp"
#include "carplay/platform/usb_carplay_bridge.hpp"
#include "carplay/platform/usb_host.hpp"
#include "carplay/platform/wired_usbmux_session.hpp"
#include "carplay/usb_descriptors.hpp"
#include "carplay/usbmux.hpp"
#include "test_support.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#ifndef _WIN32
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using namespace carplay;
using namespace carplay::platform;

int64_t g_fake_clock_ns = 1000000000LL;
int64_t fakeClockNs() { return g_fake_clock_ns; }

void pushU16Be(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffU));
    out.push_back(static_cast<uint8_t>(v & 0xffU));
}

void pushU32Be(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xffU));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xffU));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffU));
    out.push_back(static_cast<uint8_t>(v & 0xffU));
}

void pushU16Le(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffU));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffU));
}

void pushU32Le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffU));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffU));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xffU));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xffU));
}

uint16_t readU16Be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readU32Be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

std::vector<uint8_t> buildMuxFrame(uint32_t proto,
                                   uint32_t word8,
                                   uint16_t seq,
                                   uint16_t ack,
                                   const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    const uint32_t total = static_cast<uint32_t>(usbmux::kMuxHeaderBytes + payload.size());
    pushU32Be(out, proto);
    pushU32Be(out, total);
    pushU32Be(out, word8);
    pushU16Be(out, seq);
    pushU16Be(out, ack);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> buildMuxTcpSegment(uint32_t magic,
                                        uint16_t mux_seq,
                                        uint16_t mux_ack,
                                        uint16_t src_port,
                                        uint16_t dst_port,
                                        uint32_t seq,
                                        uint32_t ack,
                                        uint8_t flags,
                                        const std::vector<uint8_t>& body) {
    std::vector<uint8_t> payload;
    pushU16Be(payload, src_port);
    pushU16Be(payload, dst_port);
    pushU32Be(payload, seq);
    pushU32Be(payload, ack);
    payload.push_back(0x50U);
    payload.push_back(flags);
    pushU16Be(payload, usbmux::kTcpWindowBytes);
    pushU16Be(payload, 0U);
    pushU16Be(payload, 0U);
    payload.insert(payload.end(), body.begin(), body.end());
    return buildMuxFrame(usbmux::kProtoTcp, magic, mux_seq, mux_ack, payload);
}

std::string makeTempDirPath() {
#ifndef _WIN32
    char tmpl[] = "/tmp/carplay_mux_test_XXXXXX";
    char* res = ::mkdtemp(tmpl);
    if (res != NULL) {
        return std::string(res);
    }
#endif
    return std::string();
}

void removeTempDirFile(const std::string& dir, const char* file) {
#ifndef _WIN32
    if (!dir.empty()) {
        std::remove((dir + "/" + file).c_str());
        ::rmdir(dir.c_str());
    }
#else
    (void)dir;
    (void)file;
#endif
}

class DeterministicRandom : public pairing::RandomSource {
public:
    DeterministicRandom() : next_(0x17U) {}
    virtual bool fill(uint8_t* out, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            out[i] = static_cast<uint8_t>(next_);
            next_ = static_cast<uint8_t>(next_ * 73U + 41U);
        }
        return true;
    }

private:
    uint8_t next_;
};

class MockCryptoProvider : public lockdown::LockdownCryptoProvider {
public:
    MockCryptoProvider() : generate_calls(0), available(true) {}

    virtual bool isAvailable(std::string* reason_out = NULL) const {
        if (!available && reason_out != NULL) {
            *reason_out = "disabled by test";
        }
        return available;
    }

    virtual bool generatePairRecord(const std::vector<uint8_t>& device_public_key_pkcs1_pem,
                                    const std::string& wifi_mac,
                                    const std::string& host_id,
                                    const std::string& system_buid,
                                    const std::string& device_id,
                                    int64_t /*now_epoch_sec*/,
                                    lockdown::LockdownPairRecord& out,
                                    std::string& /*error_out*/) {
        ++generate_calls;
        out.wipe();
        out.device_id = device_id;
        out.host_id = host_id;
        out.system_buid = system_buid;
        out.wifi_mac = wifi_mac;
        out.device_public_key_pem = device_public_key_pkcs1_pem;
        const std::string host_cert = "-----BEGIN CERTIFICATE-----\nAQID\n-----END CERTIFICATE-----\n";
        const std::string host_key = "-----BEGIN PRIVATE KEY-----\nBAUG\n-----END PRIVATE KEY-----\n";
        const std::string root_cert = "-----BEGIN CERTIFICATE-----\nBwgJ\n-----END CERTIFICATE-----\n";
        const std::string root_key = "-----BEGIN PRIVATE KEY-----\nCgsM\n-----END PRIVATE KEY-----\n";
        const std::string dev_cert = "-----BEGIN CERTIFICATE-----\nDQ4P\n-----END CERTIFICATE-----\n";
        out.host_certificate_pem.assign(host_cert.begin(), host_cert.end());
        out.host_private_key_pem.assign(host_key.begin(), host_key.end());
        out.root_certificate_pem.assign(root_cert.begin(), root_cert.end());
        out.root_private_key_pem.assign(root_key.begin(), root_key.end());
        out.device_certificate_pem.assign(dev_cert.begin(), dev_cert.end());
        return true;
    }

    int generate_calls;
    bool available;
};

// Simple prefix-framing mock TLS wrapper (`['T','L','S','1'] + len_u32_be + payload`) so unit
// tests can deterministically exercise EnableSessionSSL=true and EnableServiceSSL=true handshakes
// and encrypted framing even in containers without libssl installed.
class MockTlsSession : public lockdown::LockdownTlsSession {
public:
    explicit MockTlsSession(int* instance_counter = NULL)
        : started_(false), established_(false), counter_(instance_counter) {
        if (counter_ != NULL) {
            ++(*counter_);
        }
    }

    virtual bool startHandshake(const lockdown::LockdownPairRecord& record,
                                std::string& error_out) {
        if (!record.isComplete()) {
            error_out = "incomplete pair record";
            return false;
        }
        started_ = true;
        established_ = false;
        const char ch[] = "CLIENT_HELLO";
        tx_buf_.insert(tx_buf_.end(), ch, ch + sizeof(ch) - 1U);
        return true;
    }

    virtual void feedEncrypted(const uint8_t* data, size_t len) {
        if (data != NULL && len > 0U) {
            rx_buf_.insert(rx_buf_.end(), data, data + len);
        }
    }

    virtual void takeEncrypted(std::vector<uint8_t>& out) {
        out.swap(tx_buf_);
        tx_buf_.clear();
    }

    virtual lockdown::TlsStepStatus stepHandshake(std::string& error_out) {
        if (!started_) {
            error_out = "not started";
            return lockdown::kTlsError;
        }
        if (established_) {
            return lockdown::kTlsEstablished;
        }
        const std::string want = "SERVER_HELLO";
        if (rx_buf_.size() < want.size()) {
            return lockdown::kTlsWantIo;
        }
        if (std::string(rx_buf_.begin(), rx_buf_.begin() + want.size()) != want) {
            error_out = "unexpected server hello";
            return lockdown::kTlsError;
        }
        rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + want.size());
        established_ = true;
        return lockdown::kTlsEstablished;
    }

    virtual bool sendPlaintext(const uint8_t* data, size_t len, std::string& error_out) {
        if (!established_) {
            error_out = "TLS not established";
            return false;
        }
        tx_buf_.push_back('T');
        tx_buf_.push_back('L');
        tx_buf_.push_back('S');
        tx_buf_.push_back('1');
        pushU32Be(tx_buf_, static_cast<uint32_t>(len));
        if (data != NULL && len > 0U) {
            tx_buf_.insert(tx_buf_.end(), data, data + len);
        }
        return true;
    }

    virtual lockdown::TlsStepStatus readPlaintext(std::vector<uint8_t>& out,
                                                bool& eof_out,
                                                std::string& error_out) {
        out.clear();
        eof_out = false;
        while (rx_buf_.size() >= 8U) {
            if (rx_buf_[0] != 'T' || rx_buf_[1] != 'L' ||
                rx_buf_[2] != 'S' || rx_buf_[3] != '1') {
                error_out = "bad mock TLS record header";
                return lockdown::kTlsError;
            }
            const uint32_t plen = readU32Be(&rx_buf_[4]);
            if (rx_buf_.size() - 8U < plen) {
                break;
            }
            out.insert(out.end(), rx_buf_.begin() + 8U, rx_buf_.begin() + 8U + plen);
            rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + 8U + plen);
        }
        return lockdown::kTlsWantIo;
    }

    virtual void shutdown() {}

private:
    bool started_;
    bool established_;
    int* counter_;
    std::vector<uint8_t> rx_buf_;
    std::vector<uint8_t> tx_buf_;
};

lockdown::LockdownTlsSession* createMockTlsSession(void* ctx) {
    return new MockTlsSession(reinterpret_cast<int*>(ctx));
}

// Synthetic RSAPublicKey PEM (valid PKCS#1 ASN.1 DER structure).
std::vector<uint8_t> makeTestDevicePublicKeyPem() {
    std::vector<uint8_t> mod(8U, 0x11U);
    mod[0] = 0x81U;
    std::vector<uint8_t> exp;
    exp.push_back(0x01U);
    exp.push_back(0x00U);
    exp.push_back(0x01U);

    std::vector<uint8_t> inner;
    inner.push_back(0x02U);
    inner.push_back(static_cast<uint8_t>(1U + mod.size()));
    inner.push_back(0x00U);
    inner.insert(inner.end(), mod.begin(), mod.end());
    inner.push_back(0x02U);
    inner.push_back(static_cast<uint8_t>(exp.size()));
    inner.insert(inner.end(), exp.begin(), exp.end());

    std::vector<uint8_t> der;
    der.push_back(0x30U);
    der.push_back(static_cast<uint8_t>(inner.size()));
    der.insert(der.end(), inner.begin(), inner.end());
    return lockdown::pemEncode("RSA PUBLIC KEY", &der[0], der.size());
}

// Fake iPhone USBMUX v2 + Lockdown + carkit peer responder.
class FakeIphoneMuxPeer {
public:
    FakeIphoneMuxPeer()
        : mux_ready(false),
          lockdown_port(0U),
          carkit_port(0U),
          host_lockdown_seq(0U),
          dev_lockdown_seq(100U),
          host_carkit_seq(0U),
          dev_carkit_seq(200U),
          lockdown_tls_active(false),
          carkit_tls_active(false),
          enable_session_ssl(true),
          enable_service_ssl(true),
          carkit_service_port(1234U),
          trust_pending_remaining(0),
          pair_error_override(),
          fail_first_start_session_invalid_record(false),
          pair_requests_seen(0),
          start_session_requests_seen(0),
          start_service_requests_seen(0),
          udid("00008110-0011223344556677"),
          wifi_mac("aa:bb:cc:dd:ee:ff"),
          inject_4byte_padding(true),
          start_service_int_error(0) {}

    void onHostUsbmuxTx(const uint8_t* data, size_t len) {
        tx_framer_.append(data, len);
        for (;;) {
            usbmux::UsbmuxFrame f;
            bool fatal = false;
            std::string err;
            if (!tx_framer_.popFrame(f, fatal, err)) {
                return;
            }
            handleFrame(f);
        }
    }

    void pushRxFrame(const std::vector<uint8_t>& frame, bool pad = false) {
        rx_to_host.insert(rx_to_host.end(), frame.begin(), frame.end());
        if (pad) {
            rx_to_host.push_back(0x00U);
            rx_to_host.push_back(0x00U);
            rx_to_host.push_back(0x00U);
            rx_to_host.push_back(0x00U);
        }
    }

    void sendCarkitToHost(const uint8_t* data, size_t len) {
        if (carkit_port == 0U || data == NULL || len == 0U) {
            return;
        }
        std::vector<uint8_t> body;
        if (carkit_tls_active) {
            body.push_back('T');
            body.push_back('L');
            body.push_back('S');
            body.push_back('1');
            pushU32Be(body, static_cast<uint32_t>(len));
        }
        body.insert(body.end(), data, data + len);
        const std::vector<uint8_t> seg = buildMuxTcpSegment(
            usbmux::kRxMagic, 0U, 0U, carkit_service_port, carkit_port,
            dev_carkit_seq, host_carkit_seq, usbmux::kTcpPsh | usbmux::kTcpAck, body);
        dev_carkit_seq += static_cast<uint32_t>(body.size());
        pushRxFrame(seg, false);
    }

    bool mux_ready;
    uint16_t lockdown_port;
    uint16_t carkit_port;
    uint32_t host_lockdown_seq;
    uint32_t dev_lockdown_seq;
    uint32_t host_carkit_seq;
    uint32_t dev_carkit_seq;
    bool lockdown_tls_active;
    bool carkit_tls_active;
    bool enable_session_ssl;
    bool enable_service_ssl;
    uint16_t carkit_service_port;
    int trust_pending_remaining;
    std::string pair_error_override;
    bool fail_first_start_session_invalid_record;
    int pair_requests_seen;
    int start_session_requests_seen;
    int start_service_requests_seen;
    std::string udid;
    std::string wifi_mac;
    bool inject_4byte_padding;

    std::vector<uint8_t> rx_to_host;
    std::vector<uint8_t> carkit_rx_from_host;
    std::vector<std::string> lockdown_requests_seen;
    std::vector<uint8_t> coalesced_carkit_reply;
    int start_service_int_error;

private:
    void handleFrame(const usbmux::UsbmuxFrame& f) {
        if (f.protocol == usbmux::kProtoVersion) {
            std::vector<uint8_t> ver(4U, 0U);
            pushRxFrame(buildMuxFrame(usbmux::kProtoVersion, usbmux::kUsbmuxVersion, 0U, 0U, ver),
                        inject_4byte_padding);
            return;
        }
        if (f.protocol == usbmux::kProtoSetup) {
            mux_ready = true;
            return;
        }
        if (f.protocol != usbmux::kProtoTcp || f.payload.size() < usbmux::kTcpHeaderBytes) {
            return;
        }
        const uint16_t src_port = readU16Be(&f.payload[0]);
        const uint16_t dst_port = readU16Be(&f.payload[2]);
        const uint32_t seq = readU32Be(&f.payload[4]);
        const uint8_t flags = f.payload[13];
        const size_t body_len = f.payload.size() - usbmux::kTcpHeaderBytes;
        const uint8_t* body = body_len > 0U ? &f.payload[usbmux::kTcpHeaderBytes] : NULL;

        if (dst_port == usbmux::kLockdownPort) {
            if ((flags & usbmux::kTcpSyn) != 0U) {
                lockdown_port = src_port;
                host_lockdown_seq = seq + 1U;
                lockdown_tls_active = false;
                lockdown_tls_rx_.clear();
                lockdown_rx_framer_.reset();
                pushRxFrame(buildMuxTcpSegment(usbmux::kRxMagic, 0U, 0U, dst_port, src_port,
                                               dev_lockdown_seq, host_lockdown_seq,
                                               usbmux::kTcpSyn | usbmux::kTcpAck,
                                               std::vector<uint8_t>()),
                            false);
                dev_lockdown_seq += 1U;
                return;
            }
            if ((flags & (usbmux::kTcpFin | usbmux::kTcpRst)) != 0U) {
                lockdown_port = 0U;
                return;
            }
            if (body_len == 0U || src_port != lockdown_port) {
                return;
            }
            host_lockdown_seq += static_cast<uint32_t>(body_len);
            if (lockdown_tls_active) {
                handleLockdownTlsData(body, body_len);
            } else {
                handleLockdownPlainData(body, body_len);
            }
            return;
        }

        if (dst_port == carkit_service_port) {
            if ((flags & usbmux::kTcpSyn) != 0U) {
                carkit_port = src_port;
                host_carkit_seq = seq + 1U;
                carkit_tls_active = false;
                carkit_tls_rx_.clear();
                pushRxFrame(buildMuxTcpSegment(usbmux::kRxMagic, 0U, 0U, dst_port, src_port,
                                               dev_carkit_seq, host_carkit_seq,
                                               usbmux::kTcpSyn | usbmux::kTcpAck,
                                               std::vector<uint8_t>()),
                            false);
                dev_carkit_seq += 1U;
                return;
            }
            if ((flags & (usbmux::kTcpFin | usbmux::kTcpRst)) != 0U) {
                carkit_port = 0U;
                return;
            }
            if (body_len == 0U || src_port != carkit_port) {
                return;
            }
            host_carkit_seq += static_cast<uint32_t>(body_len);
            if (!carkit_tls_active && enable_service_ssl) {
                carkit_tls_rx_.insert(carkit_tls_rx_.end(), body, body + body_len);
                const std::string ch = "CLIENT_HELLO";
                if (carkit_tls_rx_.size() >= ch.size() &&
                    std::string(carkit_tls_rx_.begin(), carkit_tls_rx_.begin() + ch.size()) == ch) {
                    carkit_tls_rx_.erase(carkit_tls_rx_.begin(), carkit_tls_rx_.begin() + ch.size());
                    carkit_tls_active = true;
                    const char sh[] = "SERVER_HELLO";
                    std::vector<uint8_t> sh_vec(sh, sh + sizeof(sh) - 1U);
                    if (!coalesced_carkit_reply.empty()) {
                        sh_vec.push_back('T');
                        sh_vec.push_back('L');
                        sh_vec.push_back('S');
                        sh_vec.push_back('1');
                        pushU32Be(sh_vec, static_cast<uint32_t>(coalesced_carkit_reply.size()));
                        sh_vec.insert(sh_vec.end(),
                                      coalesced_carkit_reply.begin(),
                                      coalesced_carkit_reply.end());
                        coalesced_carkit_reply.clear();
                    }
                    pushRxFrame(buildMuxTcpSegment(usbmux::kRxMagic, 0U, 0U, dst_port, src_port,
                                                   dev_carkit_seq, host_carkit_seq,
                                                   usbmux::kTcpPsh | usbmux::kTcpAck, sh_vec));
                    dev_carkit_seq += static_cast<uint32_t>(sh_vec.size());
                }
                return;
            }
            if (carkit_tls_active) {
                carkit_tls_rx_.insert(carkit_tls_rx_.end(), body, body + body_len);
                while (carkit_tls_rx_.size() >= 8U && carkit_tls_rx_[0] == 'T') {
                    const uint32_t plen = readU32Be(&carkit_tls_rx_[4]);
                    if (carkit_tls_rx_.size() - 8U < plen) {
                        break;
                    }
                    carkit_rx_from_host.insert(carkit_rx_from_host.end(),
                                               carkit_tls_rx_.begin() + 8U,
                                               carkit_tls_rx_.begin() + 8U + plen);
                    carkit_tls_rx_.erase(carkit_tls_rx_.begin(), carkit_tls_rx_.begin() + 8U + plen);
                }
            } else {
                carkit_rx_from_host.insert(carkit_rx_from_host.end(), body, body + body_len);
            }
        }
    }

    void handleLockdownTlsData(const uint8_t* body, size_t len) {
        lockdown_tls_rx_.insert(lockdown_tls_rx_.end(), body, body + len);
        if (!lockdown_tls_established_) {
            const std::string ch = "CLIENT_HELLO";
            if (lockdown_tls_rx_.size() >= ch.size() &&
                std::string(lockdown_tls_rx_.begin(), lockdown_tls_rx_.begin() + ch.size()) == ch) {
                lockdown_tls_rx_.erase(lockdown_tls_rx_.begin(),
                                       lockdown_tls_rx_.begin() + ch.size());
                lockdown_tls_established_ = true;
                const char sh[] = "SERVER_HELLO";
                std::vector<uint8_t> sh_vec(sh, sh + sizeof(sh) - 1U);
                pushRxFrame(buildMuxTcpSegment(usbmux::kRxMagic, 0U, 0U,
                                               usbmux::kLockdownPort, lockdown_port,
                                               dev_lockdown_seq, host_lockdown_seq,
                                               usbmux::kTcpPsh | usbmux::kTcpAck, sh_vec));
                dev_lockdown_seq += static_cast<uint32_t>(sh_vec.size());
            }
            if (lockdown_tls_rx_.empty()) {
                return;
            }
        }
        while (lockdown_tls_rx_.size() >= 8U && lockdown_tls_rx_[0] == 'T') {
            const uint32_t plen = readU32Be(&lockdown_tls_rx_[4]);
            if (lockdown_tls_rx_.size() - 8U < plen) {
                break;
            }
            const std::vector<uint8_t> plain(lockdown_tls_rx_.begin() + 8U,
                                             lockdown_tls_rx_.begin() + 8U + plen);
            lockdown_tls_rx_.erase(lockdown_tls_rx_.begin(),
                                   lockdown_tls_rx_.begin() + 8U + plen);
            handleLockdownPlainData(&plain[0], plain.size());
        }
    }

    void sendLockdownReply(const lockdown::PlistValue& dict) {
        std::vector<uint8_t> frame;
        std::string err;
        REQUIRE(lockdown::encodeLockdownFrame(dict, frame, &err));
        std::vector<uint8_t> wire;
        if (lockdown_tls_active && lockdown_tls_established_) {
            wire.push_back('T');
            wire.push_back('L');
            wire.push_back('S');
            wire.push_back('1');
            pushU32Be(wire, static_cast<uint32_t>(frame.size()));
            wire.insert(wire.end(), frame.begin(), frame.end());
        } else {
            wire = frame;
        }
        pushRxFrame(buildMuxTcpSegment(usbmux::kRxMagic, 0U, 0U,
                                       usbmux::kLockdownPort, lockdown_port,
                                       dev_lockdown_seq, host_lockdown_seq,
                                       usbmux::kTcpPsh | usbmux::kTcpAck, wire),
                    inject_4byte_padding);
        dev_lockdown_seq += static_cast<uint32_t>(wire.size());
    }

    void handleLockdownPlainData(const uint8_t* data, size_t len) {
        lockdown_rx_framer_.append(data, len);
        for (;;) {
            lockdown::PlistValue req;
            bool fatal = false;
            std::string err;
            if (!lockdown_rx_framer_.popMessage(req, fatal, err)) {
                CHECK(!fatal);
                return;
            }
            std::string req_name;
            req.getString("Request", req_name);
            lockdown_requests_seen.push_back(req_name);

            lockdown::PlistValue rep = lockdown::PlistValue::makeDict();
            rep.set("Request", lockdown::PlistValue::makeString(req_name));

            if (req_name == "QueryType") {
                rep.set("Type", lockdown::PlistValue::makeString("com.apple.mobile.lockdown"));
                sendLockdownReply(rep);
            } else if (req_name == "GetValue") {
                std::string key;
                req.getString("Key", key);
                if (key == "UniqueDeviceID") {
                    rep.set("Key", lockdown::PlistValue::makeString("UniqueDeviceID"));
                    rep.set("Value", lockdown::PlistValue::makeString(udid));
                } else if (key == "DevicePublicKey") {
                    rep.set("Key", lockdown::PlistValue::makeString("DevicePublicKey"));
                    rep.set("Value", lockdown::PlistValue::makeData(makeTestDevicePublicKeyPem()));
                } else if (key == "WiFiAddress") {
                    rep.set("Key", lockdown::PlistValue::makeString("WiFiAddress"));
                    rep.set("Value", lockdown::PlistValue::makeString(wifi_mac));
                }
                sendLockdownReply(rep);
            } else if (req_name == "SetValue") {
                sendLockdownReply(rep);
            } else if (req_name == "Pair") {
                ++pair_requests_seen;
                if (!pair_error_override.empty()) {
                    rep.set("Error", lockdown::PlistValue::makeString(pair_error_override));
                    sendLockdownReply(rep);
                } else if (trust_pending_remaining > 0) {
                    --trust_pending_remaining;
                    rep.set("Error",
                            lockdown::PlistValue::makeString("PairingDialogResponsePending"));
                    sendLockdownReply(rep);
                } else {
                    const uint8_t escrow[4] = {0xdeU, 0xadU, 0xbeU, 0xefU};
                    rep.set("EscrowBag", lockdown::PlistValue::makeData(escrow, 4U));
                    sendLockdownReply(rep);
                }
            } else if (req_name == "StartSession") {
                ++start_session_requests_seen;
                if (fail_first_start_session_invalid_record) {
                    fail_first_start_session_invalid_record = false;
                    rep.set("Error", lockdown::PlistValue::makeString("InvalidPairRecord"));
                    sendLockdownReply(rep);
                } else {
                    rep.set("EnableSessionSSL", lockdown::PlistValue::makeBool(enable_session_ssl));
                    rep.set("SessionID", lockdown::PlistValue::makeString("SESSION-1"));
                    sendLockdownReply(rep);
                    if (enable_session_ssl) {
                        lockdown_tls_active = true;
                        lockdown_tls_established_ = false;
                    }
                }
            } else if (req_name == "StartService") {
                ++start_service_requests_seen;
                std::string svc;
                req.getString("Service", svc);
                rep.set("Service", lockdown::PlistValue::makeString(svc));
                if (start_service_int_error != 0) {
                    rep.set("Error", lockdown::PlistValue::makeInt(start_service_int_error));
                    sendLockdownReply(rep);
                    continue;
                }
                rep.set("Port", lockdown::PlistValue::makeInt(carkit_service_port));
                rep.set("EnableServiceSSL", lockdown::PlistValue::makeBool(enable_service_ssl));
                sendLockdownReply(rep);
            }
        }
    }

    usbmux::UsbmuxFrameBuffer tx_framer_;
    lockdown::LockdownFrameFramer lockdown_rx_framer_;
    std::vector<uint8_t> lockdown_tls_rx_;
    bool lockdown_tls_established_;
    std::vector<uint8_t> carkit_tls_rx_;
};

class SessionProbeListener : public WiredUsbmuxListener {
public:
    explicit SessionProbeListener(FakeIphoneMuxPeer& peer)
        : peer_(peer), carkit_ready(false) {}

    virtual bool onUsbmuxTxBytes(const uint8_t* data, size_t len) {
        peer_.onHostUsbmuxTx(data, len);
        return true;
    }
    virtual void onTrustPromptChanged(bool required) { trust_events.push_back(required); }
    virtual void onCarkitReady() { carkit_ready = true; }
    virtual void onCarkitData(const uint8_t* data, size_t len) {
        carkit_rx.insert(carkit_rx.end(), data, data + len);
    }
    virtual void onWiredUsbmuxFailed(const std::string& reason) { errors.push_back(reason); }

    FakeIphoneMuxPeer& peer_;
    std::vector<bool> trust_events;
    bool carkit_ready;
    std::vector<uint8_t> carkit_rx;
    std::vector<std::string> errors;
};

void driveSessionPeerExchange(Reactor& reactor,
                              WiredUsbmuxSession& session,
                              FakeIphoneMuxPeer& peer,
                              int max_iters = 64) {
    for (int i = 0; i < max_iters; ++i) {
        if (!peer.rx_to_host.empty()) {
            const std::vector<uint8_t> chunk = peer.rx_to_host;
            peer.rx_to_host.clear();
            session.feedUsbRx(&chunk[0], chunk.size());
        } else {
            reactor.runOnce(0);
            if (peer.rx_to_host.empty()) {
                return;
            }
        }
    }
}

std::vector<uint8_t> buildVisit4Config6DescriptorBlob() {
    std::vector<uint8_t> body;
    // Interface 0: PTP (06/01/01)
    body.push_back(9U); body.push_back(usb::kDescTypeInterface); body.push_back(0U);
    body.push_back(0U); body.push_back(3U); body.push_back(0x06U); body.push_back(0x01U);
    body.push_back(0x01U); body.push_back(0U);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x81U);
    body.push_back(usb::kEpTypeBulk); pushU16Le(body, 512U); body.push_back(0U);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x02U);
    body.push_back(usb::kEpTypeBulk); pushU16Le(body, 512U); body.push_back(0U);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x83U);
    body.push_back(usb::kEpTypeInterrupt); pushU16Le(body, 64U); body.push_back(10U);

    // Interface 1: USBMUX (ff/fe/02, EP 0x04 OUT, EP 0x85 IN)
    body.push_back(9U); body.push_back(usb::kDescTypeInterface); body.push_back(1U);
    body.push_back(0U); body.push_back(2U); body.push_back(usb::kAppleUsbmuxClass);
    body.push_back(usb::kAppleUsbmuxSubClass); body.push_back(usb::kAppleUsbmuxProtocol);
    body.push_back(0U);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x04U);
    body.push_back(usb::kEpTypeBulk); pushU16Le(body, 512U); body.push_back(0U);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x85U);
    body.push_back(usb::kEpTypeBulk); pushU16Le(body, 512U); body.push_back(0U);

    // Interface 2: Apple Ethernet (ff/fd/01)
    body.push_back(9U); body.push_back(usb::kDescTypeInterface); body.push_back(2U);
    body.push_back(0U); body.push_back(0U); body.push_back(usb::kAppleEthernetClass);
    body.push_back(usb::kAppleEthernetSubClass); body.push_back(usb::kAppleEthernetProtocol);
    body.push_back(0U);

    // Interface 3: CDC-NCM Control
    body.push_back(9U); body.push_back(usb::kDescTypeInterface); body.push_back(3U);
    body.push_back(0U); body.push_back(1U); body.push_back(usb::kClassCommunications);
    body.push_back(usb::kSubClassCdcNcm); body.push_back(0U); body.push_back(0U);
    body.push_back(5U); body.push_back(usb::kDescTypeCsInterface); body.push_back(usb::kCdcSubtypeHeader);
    pushU16Le(body, 0x0120U);
    body.push_back(5U); body.push_back(usb::kDescTypeCsInterface); body.push_back(usb::kCdcSubtypeUnion);
    body.push_back(3U); body.push_back(4U);
    body.push_back(13U); body.push_back(usb::kDescTypeCsInterface); body.push_back(usb::kCdcSubtypeEthernet);
    body.push_back(0U); pushU32Le(body, 0U); pushU16Le(body, 1514U); pushU16Le(body, 0U); body.push_back(0U);
    body.push_back(6U); body.push_back(usb::kDescTypeCsInterface); body.push_back(usb::kCdcSubtypeNcm);
    pushU16Le(body, 0x0100U); body.push_back(0x0fU);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x87U);
    body.push_back(usb::kEpTypeInterrupt); pushU16Le(body, 16U); body.push_back(9U);

    // Interface 4 alt 0 & alt 1: CDC-NCM Data (EP 0x86 IN, EP 0x05 OUT)
    body.push_back(9U); body.push_back(usb::kDescTypeInterface); body.push_back(4U);
    body.push_back(0U); body.push_back(0U); body.push_back(usb::kClassCdcData);
    body.push_back(0U); body.push_back(usb::kProtocolCdcNcmData); body.push_back(0U);
    body.push_back(9U); body.push_back(usb::kDescTypeInterface); body.push_back(4U);
    body.push_back(1U); body.push_back(2U); body.push_back(usb::kClassCdcData);
    body.push_back(0U); body.push_back(usb::kProtocolCdcNcmData); body.push_back(0U);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x86U);
    body.push_back(usb::kEpTypeBulk); pushU16Le(body, 512U); body.push_back(0U);
    body.push_back(7U); body.push_back(usb::kDescTypeEndpoint); body.push_back(0x05U);
    body.push_back(usb::kEpTypeBulk); pushU16Le(body, 512U); body.push_back(0U);

    std::vector<uint8_t> blob;
    blob.push_back(18U); blob.push_back(usb::kDescTypeDevice); pushU16Le(blob, 0x0200U);
    blob.push_back(0U); blob.push_back(0U); blob.push_back(0U); blob.push_back(64U);
    pushU16Le(blob, usb::kAppleVendorId); pushU16Le(blob, 0x12a8U); pushU16Le(blob, 0x0100U);
    blob.push_back(1U); blob.push_back(2U); blob.push_back(3U); blob.push_back(1U);
    blob.push_back(9U); blob.push_back(usb::kDescTypeConfiguration);
    pushU16Le(blob, static_cast<uint16_t>(9U + body.size()));
    blob.push_back(5U);
    blob.push_back(6U);
    blob.push_back(0U);
    blob.push_back(0xc0U);
    blob.push_back(250U);
    blob.insert(blob.end(), body.begin(), body.end());
    return blob;
}

class SimUsbHost : public UsbHostInterface {
public:
    explicit SimUsbHost(FakeIphoneMuxPeer& peer)
        : peer_(peer),
          listener_(NULL),
          device_open_(false),
          next_urb_id_(1U) {}

    void simulateArrival(const std::vector<uint8_t>& blob, uint8_t active_config) {
        std::string err;
        REQUIRE(usb::parseUsbfsDescriptors(
            blob.empty() ? NULL : &blob[0], blob.size(), dev_desc_, configs_, &err));
        current_info_ = UsbDeviceInfo();
        current_info_.vendor_id = dev_desc_.id_vendor;
        current_info_.product_id = dev_desc_.id_product;
        current_info_.bus_num = 3U;
        current_info_.dev_num = 3U;
        current_info_.configuration_value = active_config;
        device_open_ = true;
        if (listener_ != NULL) {
            listener_->onUsbDeviceArrived(current_info_, dev_desc_, configs_);
        }
    }

    void simulateRemoval() {
        device_open_ = false;
        in_urbs_.clear();
        if (listener_ != NULL) {
            listener_->onUsbDeviceRemoved();
        }
    }

    bool pumpMuxUrbs() {
        if (!device_open_ || listener_ == NULL || peer_.rx_to_host.empty()) {
            return false;
        }
        bool delivered = false;
        while (!peer_.rx_to_host.empty()) {
            size_t idx = 0U;
            bool found = false;
            for (; idx < in_urbs_.size(); ++idx) {
                if (in_urbs_[idx].ep == 0x85U) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                break;
            }
            PendingUrb urb = in_urbs_[idx];
            in_urbs_.erase(in_urbs_.begin() + static_cast<ptrdiff_t>(idx));
            const size_t n = peer_.rx_to_host.size() > urb.max_bytes ? urb.max_bytes
                                                                     : peer_.rx_to_host.size();
            const std::vector<uint8_t> chunk(peer_.rx_to_host.begin(),
                                             peer_.rx_to_host.begin() + static_cast<ptrdiff_t>(n));
            peer_.rx_to_host.erase(peer_.rx_to_host.begin(),
                                   peer_.rx_to_host.begin() + static_cast<ptrdiff_t>(n));
            delivered = true;
            listener_->onUsbUrbComplete(urb.id, urb.ep, true, 0,
                                        chunk.empty() ? NULL : &chunk[0], chunk.size(),
                                        urb.user_ctx);
        }
        return delivered;
    }

    virtual bool start(Reactor& /*reactor*/, UsbHostListener* listener) {
        listener_ = listener;
        return true;
    }
    virtual void stop() {
        closeCurrentDevice();
        listener_ = NULL;
    }
    virtual bool isDeviceOpen() const { return device_open_; }
    virtual const UsbDeviceInfo& currentDevice() const { return current_info_; }
    virtual const usb::DeviceDescriptor& deviceDescriptor() const { return dev_desc_; }
    virtual const std::vector<usb::ConfigurationDescriptor>& configurations() const {
        return configs_;
    }
    virtual bool setConfiguration(uint8_t c) {
        current_info_.configuration_value = c;
        return true;
    }
    virtual bool switchConfiguration(uint8_t target_config_value,
                                     uint8_t /*hint_active_config_value*/,
                                     bool /*detach_kernel_driver*/,
                                     bool /*detach_usbfs_driver*/,
                                     UsbClaimStatus& status_out,
                                     std::string& driver_out) {
        status_out = kUsbClaimOk;
        driver_out.clear();
        current_info_.configuration_value = target_config_value;
        return true;
    }
    virtual bool claimInterface(uint8_t /*i*/, bool /*d*/) { return true; }
    virtual bool claimInterfaceWithStatus(uint8_t /*i*/,
                                          bool /*detach_kernel_driver*/,
                                          bool /*detach_usbfs_driver*/,
                                          UsbClaimStatus& status_out,
                                          std::string& driver_out) {
        status_out = kUsbClaimOk;
        driver_out.clear();
        return true;
    }
    virtual bool releaseInterface(uint8_t /*i*/) { return true; }
    virtual bool setInterface(uint8_t /*i*/, uint8_t /*a*/) { return true; }
    virtual bool resetDevice() { return true; }
    virtual bool controlTransfer(uint8_t request_type,
                                 uint8_t request,
                                 uint16_t /*value*/,
                                 uint16_t /*index*/,
                                 std::vector<uint8_t>& data_io,
                                 uint32_t /*timeout_ms*/,
                                 int* actual_len_out = NULL) {
        if ((request_type & 0x80U) != 0U && request == 0x80U && data_io.size() >= 28U) {
            std::memset(&data_io[0], 0, 28U);
            data_io[0] = 0x1cU;
            data_io[2] = 0x01U;   // bmNtbFormatsSupported = 0x0001 (NTB-16)
            data_io[4] = 0x00U;
            data_io[5] = 0x08U;   // dwNtbInMaxSize = 2048
            data_io[8] = 0x04U;   // wNdpInDivisor = 4
            data_io[12] = 0x04U;  // wNdpInAlignment = 4
            data_io[16] = 0x00U;
            data_io[17] = 0x08U;  // dwNtbOutMaxSize = 2048
            data_io[20] = 0x04U;  // wNdpOutDivisor = 4
            data_io[24] = 0x04U;  // wNdpOutAlignment = 4
            if (actual_len_out != NULL) {
                *actual_len_out = 28;
            }
            return true;
        }
        if (actual_len_out != NULL) {
            *actual_len_out = static_cast<int>(data_io.size());
        }
        return true;
    }
    virtual bool readStringDescriptor(uint8_t /*idx*/, std::string& out) {
        out = "000081100011223344";
        return true;
    }
    virtual bool queryActiveConfiguration(uint8_t& c) {
        c = current_info_.configuration_value;
        return true;
    }
    virtual bool queryAppleUsbMode(std::vector<uint8_t>& out) {
        out.assign(4U, 0U);
        return true;
    }
    virtual bool requestCarPlayModeSwitch(const AppleCarPlaySwitchRequest& /*req*/) {
        return true;
    }
    virtual uint64_t submitBulkIn(uint8_t ep, size_t max_bytes, void* user_ctx) {
        if (!device_open_) {
            return 0U;
        }
        PendingUrb urb;
        urb.id = next_urb_id_++;
        urb.ep = ep;
        urb.max_bytes = max_bytes;
        urb.user_ctx = user_ctx;
        in_urbs_.push_back(urb);
        return urb.id;
    }
    virtual uint64_t submitBulkOut(uint8_t ep,
                                   const uint8_t* data,
                                   size_t len,
                                   bool /*zlp*/,
                                   void* user_ctx) {
        if (!device_open_) {
            return 0U;
        }
        const uint64_t id = next_urb_id_++;
        if (ep == 0x04U && data != NULL && len > 0U) {
            peer_.onHostUsbmuxTx(data, len);
        }
        if (listener_ != NULL) {
            listener_->onUsbUrbComplete(id, ep, false, 0, NULL, len, user_ctx);
        }
        return id;
    }
    virtual bool discardUrb(uint64_t /*id*/) { return true; }
    virtual void ignoreCurrentDevice() {}
    virtual void closeCurrentDevice() {
        device_open_ = false;
        in_urbs_.clear();
    }

private:
    struct PendingUrb {
        uint64_t id;
        uint8_t ep;
        size_t max_bytes;
        void* user_ctx;
    };

    FakeIphoneMuxPeer& peer_;
    UsbHostListener* listener_;
    bool device_open_;
    UsbDeviceInfo current_info_;
    usb::DeviceDescriptor dev_desc_;
    std::vector<usb::ConfigurationDescriptor> configs_;
    std::vector<PendingUrb> in_urbs_;
    uint64_t next_urb_id_;
};

class SimTapPort : public TapPortInterface {
public:
    SimTapPort() : open_(false), listener_(NULL), name_("carplay0") {
        mac_[0] = 0x02U;
        mac_[1] = 0xaaU;
        mac_[2] = 0xbbU;
        mac_[3] = 0xccU;
        mac_[4] = 0xddU;
        mac_[5] = 0xeeU;
    }

    virtual bool open(Reactor& /*reactor*/, TapListener* listener) {
        open_ = true;
        listener_ = listener;
        return true;
    }
    virtual void close() {
        open_ = false;
        listener_ = NULL;
    }
    virtual bool isOpen() const { return open_; }
    virtual const std::string& interfaceName() const { return name_; }
    virtual uint32_t ifIndex() const { return 7U; }
    virtual void getMacAddress(uint8_t mac_out[6]) const { std::memcpy(mac_out, mac_, 6U); }
    virtual TapWriteResult writeFrame(const uint8_t* /*data*/, size_t /*len*/) {
        return open_ ? kTapWriteSent : kTapWriteError;
    }
    virtual bool queryIpv6LinkLocal(Address& out) const {
        return Address::parse("fe80::2aa:bbff:fecc:ddee%carplay0", out);
    }

private:
    bool open_;
    TapListener* listener_;
    std::string name_;
    uint8_t mac_[6];
};

class FakeConnAuth : public session::AuthProvider {
public:
    virtual bool getCertificate(std::vector<uint8_t>& out) {
        out.assign(32U, 0x42U);
        return true;
    }
    virtual bool signChallenge(const uint8_t* /*data*/,
                               size_t /*len*/,
                               std::vector<uint8_t>& sig_out) {
        sig_out.assign(64U, 0x55U);
        return true;
    }
};

class RecordingConnListener : public CarPlayConnectivityListener {
public:
    virtual void onWiredTrustPromptChanged(bool required) { trust_events.push_back(required); }
    virtual void onConnectivityError(const std::string& reason) { errors.push_back(reason); }

    std::vector<bool> trust_events;
    std::vector<std::string> errors;
};

class RecordingBridgeListener : public UsbCarPlayBridgeListener {
public:
    RecordingBridgeListener() : iap2_ready(false), ncm_ready(false), removals(0) {}
    virtual void onTrustPromptChanged(bool required) { trust_events.push_back(required); }
    virtual void onIap2Ready(const usb::Iap2InterfaceSelection& /*iap2*/) {
        iap2_ready = true;
        events.push_back("iap2_ready");
    }
    virtual void onIap2Data(const uint8_t* data, size_t len) {
        iap2_rx.insert(iap2_rx.end(), data, data + len);
    }
    virtual void onNcmReady(const std::string& /*ifname*/,
                            uint32_t /*ifindex*/,
                            const uint8_t /*mac*/[6]) {
        ncm_ready = true;
        events.push_back("ncm_ready");
    }
    virtual void onDeviceRemoved() {
        ++removals;
        events.push_back("removed");
    }
    virtual void onBridgeError(const std::string& reason) { errors.push_back(reason); }

    bool iap2_ready;
    bool ncm_ready;
    int removals;
    std::vector<bool> trust_events;
    std::vector<std::string> events;
    std::vector<std::string> errors;
    std::vector<uint8_t> iap2_rx;
};

}  // namespace

TEST_CASE(usbmuxFramingAndTcpStateMachine) {
    // 1. FrameBuffer: split feed, 4-byte optional reply trailer after VERSION, coalesced DIAGNOSTIC.
    {
        usbmux::UsbmuxFrameBuffer fb;
        std::vector<uint8_t> ver(4U, 0U);
        std::vector<uint8_t> stream =
            buildMuxFrame(usbmux::kProtoVersion, usbmux::kUsbmuxVersion, 0U, 0U, ver);
        stream.push_back(0x00U);
        stream.push_back(0x00U);
        stream.push_back(0x00U);
        stream.push_back(0x00U);  // 4-byte reply pad
        std::vector<uint8_t> diag_pl;
        diag_pl.push_back(4U);
        diag_pl.push_back('O');
        diag_pl.push_back('K');
        const std::vector<uint8_t> diag =
            buildMuxFrame(usbmux::kProtoDiagnostic, usbmux::kRxMagic, 0U, 0U, diag_pl);
        stream.insert(stream.end(), diag.begin(), diag.end());

        // Feed byte-by-byte / partial chunks
        fb.append(&stream[0], 11U);
        usbmux::UsbmuxFrame out;
        bool fatal = false;
        std::string err;
        CHECK(!fb.popFrame(out, fatal, err));
        CHECK(!fatal);

        fb.append(&stream[11], stream.size() - 11U);
        CHECK(fb.popFrame(out, fatal, err));
        CHECK(!fatal);
        CHECK_EQ(usbmux::kProtoVersion, out.protocol);
        CHECK(fb.popFrame(out, fatal, err));
        CHECK(!fatal);
        CHECK_EQ(usbmux::kProtoDiagnostic, out.protocol);
        CHECK_EQ(1U, fb.skippedPaddingCount());
    }

    // 2. Host handshake, stale TCP discard, 3-way SYN/SYN-ACK/ACK, >16 KiB chunk split, FIN.
    struct SinkAndListener : public usbmux::UsbmuxOutputSink, public usbmux::UsbmuxHostListener {
        SinkAndListener() : ready(false), connected_port(0U), closed(false), closed_rst(false) {}
        virtual bool sendUsbmuxBytes(const uint8_t* data, size_t len) {
            tx.insert(tx.end(), data, data + len);
            return true;
        }
        virtual void onUsbmuxReady() { ready = true; }
        virtual void onUsbmuxDiagnostic(const std::string& t) { diag = t; }
        virtual void onUsbmuxTcpConnected(uint16_t lp, uint16_t /*rp*/) { connected_port = lp; }
        virtual void onUsbmuxTcpData(uint16_t /*lp*/, const uint8_t* data, size_t len) {
            rx.insert(rx.end(), data, data + len);
        }
        virtual void onUsbmuxTcpClosed(uint16_t /*lp*/, bool by_reset) {
            closed = true;
            closed_rst = by_reset;
        }
        std::vector<uint8_t> tx;
        bool ready;
        std::string diag;
        uint16_t connected_port;
        std::vector<uint8_t> rx;
        bool closed;
        bool closed_rst;
    } io;

    usbmux::UsbmuxHost mux;
    REQUIRE(mux.start(&io, &io));
    CHECK_EQ(usbmux::kMuxAwaitingVersion, mux.state());
    CHECK_EQ(usbmux::kVersionMessageBytes, io.tx.size());
    io.tx.clear();

    // Inject stale TCP frame before VERSION -> ignored cleanly
    const std::vector<uint8_t> stale = buildMuxTcpSegment(
        usbmux::kRxMagic, 0U, 0U, 999U, 1234U, 1U, 1U, usbmux::kTcpPsh, std::vector<uint8_t>(3U, 0xaaU));
    mux.feed(&stale[0], stale.size());
    CHECK(!io.ready);

    // Feed VERSION + DIAGNOSTIC
    io.tx.clear();
    const std::vector<uint8_t> vframe = buildMuxFrame(
        usbmux::kProtoVersion, usbmux::kUsbmuxVersion, 0U, 0U, std::vector<uint8_t>(4U, 0U));
    mux.feed(&vframe[0], vframe.size());
    std::vector<uint8_t> diag_body;
    diag_body.push_back(4U);
    diag_body.push_back('O');
    diag_body.push_back('O');
    const std::vector<uint8_t> dframe =
        buildMuxFrame(usbmux::kProtoDiagnostic, usbmux::kRxMagic, 0U, 0U, diag_body);
    mux.feed(&dframe[0], dframe.size());
    CHECK(io.ready);
    CHECK_EQ(std::string("OO"), io.diag);
    // Verify SETUP (proto=2, word8=0xfeedface, payload=0x07) was transmitted by host
    REQUIRE(!io.tx.empty());
    {
        usbmux::UsbmuxFrameBuffer setup_parse;
        setup_parse.append(&io.tx[0], io.tx.size());
        usbmux::UsbmuxFrame sf;
        bool sf_fatal = false;
        std::string sf_err;
        REQUIRE(setup_parse.popFrame(sf, sf_fatal, sf_err));
        CHECK_EQ(usbmux::kProtoSetup, sf.protocol);
        CHECK_EQ(usbmux::kSetupValue, sf.payload[0]);
    }
    io.tx.clear();

    const uint16_t lp = mux.connectTcp(usbmux::kLockdownPort);
    REQUIRE(lp != 0U);
    CHECK(!io.tx.empty());
    usbmux::UsbmuxFrameBuffer parse_tx;
    parse_tx.append(&io.tx[0], io.tx.size());
    usbmux::UsbmuxFrame syn_f;
    bool fatal = false;
    std::string err;
    REQUIRE(parse_tx.popFrame(syn_f, fatal, err));
    CHECK_EQ(usbmux::kTcpSyn, syn_f.payload[13]);
    const uint32_t syn_seq = readU32Be(&syn_f.payload[4]);
    io.tx.clear();

    // Peer responds SYN|ACK -> host sends ACK
    const std::vector<uint8_t> sa = buildMuxTcpSegment(
        usbmux::kRxMagic, 0U, 0U, usbmux::kLockdownPort, lp, 500U, syn_seq + 1U,
        usbmux::kTcpSyn | usbmux::kTcpAck, std::vector<uint8_t>());
    mux.feed(&sa[0], sa.size());
    CHECK_EQ(lp, io.connected_port);
    CHECK(!io.tx.empty());
    io.tx.clear();

    // Send 20 KiB payload -> must split into 16384 + 4096 chunks
    const std::vector<uint8_t> big(20480U, 0x5aU);
    CHECK(mux.sendTcpData(lp, &big[0], big.size()));
    parse_tx.reset();
    parse_tx.append(&io.tx[0], io.tx.size());
    usbmux::UsbmuxFrame f1, f2;
    REQUIRE(parse_tx.popFrame(f1, fatal, err));
    REQUIRE(parse_tx.popFrame(f2, fatal, err));
    CHECK_EQ(16384U, f1.payload.size() - usbmux::kTcpHeaderBytes);
    CHECK_EQ(4096U, f2.payload.size() - usbmux::kTcpHeaderBytes);
    CHECK_EQ(readU32Be(&f1.payload[4]) + 16384U, readU32Be(&f2.payload[4]));

    // Peer sends data + FIN
    const std::vector<uint8_t> pdata = buildMuxTcpSegment(
        usbmux::kRxMagic, 0U, 0U, usbmux::kLockdownPort, lp, 501U, syn_seq + 1U,
        usbmux::kTcpPsh | usbmux::kTcpAck, std::vector<uint8_t>(4U, 0x77U));
    mux.feed(&pdata[0], pdata.size());
    CHECK_EQ(4U, io.rx.size());
    const std::vector<uint8_t> pfin = buildMuxTcpSegment(
        usbmux::kRxMagic, 0U, 0U, usbmux::kLockdownPort, lp, 505U, syn_seq + 1U,
        usbmux::kTcpFin | usbmux::kTcpAck, std::vector<uint8_t>());
    mux.feed(&pfin[0], pfin.size());
    CHECK(io.closed);
    CHECK(!io.closed_rst);
}

TEST_CASE(lockdownPlistRoundtripAndLimits) {
    lockdown::PlistValue root = lockdown::PlistValue::makeDict();
    root.set("Request", lockdown::PlistValue::makeString("Pair & <Test>"));
    root.set("EnableSessionSSL", lockdown::PlistValue::makeBool(true));
    root.set("Port", lockdown::PlistValue::makeInt(-62078LL));
    const uint8_t blob[5] = {0x01U, 0x02U, 0x7fU, 0xfeU, 0xffU};
    root.set("EscrowBag", lockdown::PlistValue::makeData(blob, sizeof(blob)));
    lockdown::PlistValue::ArrayEntries arr;
    arr.push_back(lockdown::PlistValue::makeString("item0"));
    arr.push_back(lockdown::PlistValue::makeInt(42));
    root.set("Items", lockdown::PlistValue::makeArray(arr));

    std::vector<uint8_t> frame;
    std::string err;
    REQUIRE(lockdown::encodeLockdownFrame(root, frame, &err));
    CHECK(frame.size() > 4U);

    lockdown::LockdownFrameFramer framer;
    framer.append(&frame[0], 7U);
    lockdown::PlistValue out;
    bool fatal = false;
    CHECK(!framer.popMessage(out, fatal, err));
    CHECK(!fatal);
    framer.append(&frame[7], frame.size() - 7U);
    REQUIRE(framer.popMessage(out, fatal, err));
    CHECK(!fatal);

    std::string req;
    bool ssl = false;
    int64_t port = 0;
    std::vector<uint8_t> escrow;
    CHECK(out.getString("Request", req));
    CHECK_EQ(std::string("Pair & <Test>"), req);
    CHECK(out.getBool("EnableSessionSSL", ssl));
    CHECK(ssl);
    CHECK(out.getInt("Port", port));
    CHECK_EQ(-62078LL, port);
    CHECK(out.getData("EscrowBag", escrow));
    CHECK_EQ(5U, escrow.size());
    CHECK_EQ(0xffU, escrow[4]);
    const lockdown::PlistValue* items = out.find("Items");
    REQUIRE(items != NULL && items->isArray() && items->asArray().size() == 2U);
    CHECK_EQ(42LL, items->asArray()[1].asInt());

    // bplist00 decode fallback
    bplist::Value bp_root = bplist::Value::makeDict();
    bp_root.set("Result", bplist::Value::makeString("Success"));
    bp_root.set("Port", bplist::Value::makeInt(49152));
    std::vector<uint8_t> bp_bytes;
    REQUIRE(bplist::encode(bp_root, bp_bytes, &err));
    lockdown::PlistValue bp_decoded;
    REQUIRE(lockdown::decodePlist(&bp_bytes[0], bp_bytes.size(), bp_decoded, &err));
    std::string res_str;
    int64_t bp_port = 0;
    CHECK(bp_decoded.getString("Result", res_str));
    CHECK_EQ(std::string("Success"), res_str);
    CHECK(bp_decoded.getInt("Port", bp_port));
    CHECK_EQ(49152LL, bp_port);

    // Oversized frame rejected as fatal
    std::vector<uint8_t> bad;
    pushU32Be(bad, 99999999U);
    framer.reset();
    framer.append(&bad[0], bad.size());
    CHECK(!framer.popMessage(out, fatal, err));
    CHECK(fatal);
}

TEST_CASE(lockdownCryptoX509AndStorage) {
    DeterministicRandom rng;
    std::string u1, u2;
    REQUIRE(lockdown::generateUuidUppercase(rng, u1));
    REQUIRE(lockdown::generateUuidUppercase(rng, u2));
    CHECK_EQ(36U, u1.size());
    CHECK(u1 != u2);
    CHECK_EQ('-', u1[8]);
    CHECK_EQ('4', u1[14]);

    const std::vector<uint8_t> pub_pem = makeTestDevicePublicKeyPem();
    std::vector<uint8_t> pub_der;
    std::string err;
    REQUIRE(lockdown::extractDevicePkcs1PublicKeyDer(pub_pem, pub_der, &err));
    CHECK(!pub_der.empty());

    std::vector<uint8_t> tbs_der;
    REQUIRE(lockdown::buildLockdownTbsCertificate(pub_der, 100LL, false, true, tbs_der, &err));
    CHECK(!tbs_der.empty());
    // Must contain clamped 20240101000000Z UTCTime ("240101000000Z")
    const std::string tbs_str(tbs_der.begin(), tbs_der.end());
    CHECK(tbs_str.find("240101000000Z") != std::string::npos);

    const std::string tmp_dir = makeTempDirPath();
    REQUIRE(!tmp_dir.empty());

    {
        LockdownPairingStore store;
        CHECK_EQ(kStorageCreated, store.open(tmp_dir, rng));
        const std::string saved_host_id = store.hostId();
        const std::string saved_buid = store.systemBuid();
        CHECK_EQ(36U, saved_host_id.size());
        CHECK_EQ(36U, saved_buid.size());

        MockCryptoProvider mock_crypto;
        lockdown::LockdownPairRecord rec;
        REQUIRE(mock_crypto.generatePairRecord(pub_pem, "aa:bb:cc:dd:ee:ff", saved_host_id,
                                               saved_buid, "DEV-001", 1705000000LL, rec, err));
        rec.escrow_bag.assign(4U, 0xabU);
        CHECK(store.save(rec));
    }
    {
        LockdownPairingStore store2;
        CHECK_EQ(kStorageLoaded, store2.open(tmp_dir, rng));
        lockdown::LockdownPairRecord found;
        REQUIRE(store2.find("DEV-001", found));
        CHECK_EQ(store2.hostId(), found.host_id);
        CHECK_EQ(4U, found.escrow_bag.size());
        CHECK(store2.remove("DEV-001"));
        CHECK(!store2.find("DEV-001", found));
    }

    // Verify file permissions are 0600 (owner rw only)
#ifndef _WIN32
    {
        struct stat st;
        const std::string bin_path = tmp_dir + "/" + kLockdownPairingsFileName;
        REQUIRE(::stat(bin_path.c_str(), &st) == 0);
        CHECK_EQ(0600U, static_cast<unsigned>(st.st_mode & 0777U));
    }
#endif

    // If OpenSSL is available on this host, also exercise real RSA-2048 X.509 generation
    // and full OpenSSL TLS 1.2 client/server handshake with client-cert verification.
    OpenSslLockdownCryptoProvider real_crypto;
    if (real_crypto.isAvailable()) {
        lockdown::LockdownPairRecord real_rec;
        REQUIRE(real_crypto.generatePairRecord(
            pub_pem, "11:22:33:44:55:66", u1, u2, "REAL-DEV", 1705000000LL, real_rec, err));
        CHECK(real_rec.isComplete());

        OpenSslLockdownTlsSession tls;
        REQUIRE(tls.startHandshake(real_rec, err));
        CHECK_EQ(lockdown::kTlsWantIo, tls.stepHandshake(err));
        std::vector<uint8_t> client_hello;
        tls.takeEncrypted(client_hello);
        CHECK(client_hello.size() > 20U);
        CHECK_EQ(0x16U, client_hello[0]);  // TLS handshake record
        tls.shutdown();
    }

    removeTempDirFile(tmp_dir, kLockdownPairingsFileName);
}

#ifndef _WIN32
namespace {

bool g_test_saw_client_cert = false;
int testAcceptClientCertVerifyCb(int /*preverify_ok*/, void* /*x509_ctx*/) {
    g_test_saw_client_cert = true;
    return 1;
}

class OpenSslTestServer {
public:
    OpenSslTestServer()
        : ssl_h_(NULL),
          crypto_h_(NULL),
          ctx_(NULL),
          ssl_(NULL),
          rbio_(NULL),
          wbio_(NULL),
          loaded_(false) {}

    ~OpenSslTestServer() {
        if (ssl_ != NULL && fn_ssl_free_ != NULL) fn_ssl_free_(ssl_);
        if (ctx_ != NULL && fn_ctx_free_ != NULL) fn_ctx_free_(ctx_);
        if (ssl_h_ != NULL) ::dlclose(ssl_h_);
        if (crypto_h_ != NULL) ::dlclose(crypto_h_);
    }

    bool init(const std::vector<uint8_t>& cert_der, const std::vector<uint8_t>& priv_der) {
        static const char* const kSslNames[] = {
            "libssl.so.1.0.0", "libssl.so.1.1", "libssl.so.3", "libssl.so"
        };
        static const char* const kCryptoNames[] = {
            "libcrypto.so.1.0.0", "libcrypto.so.1.1", "libcrypto.so.3", "libcrypto.so"
        };
        for (size_t i = 0; i < sizeof(kCryptoNames) / sizeof(kCryptoNames[0]); ++i) {
            crypto_h_ = ::dlopen(kCryptoNames[i], RTLD_NOW | RTLD_LOCAL);
            if (crypto_h_ != NULL) break;
        }
        for (size_t i = 0; i < sizeof(kSslNames) / sizeof(kSslNames[0]); ++i) {
            ssl_h_ = ::dlopen(kSslNames[i], RTLD_NOW | RTLD_LOCAL);
            if (ssl_h_ != NULL) break;
        }
        if (crypto_h_ == NULL || ssl_h_ == NULL) return false;

        if (!loadSym(crypto_h_, "d2i_AutoPrivateKey", fn_d2i_priv_) ||
            !loadSym(crypto_h_, "EVP_PKEY_free", fn_pkey_free_) ||
            !loadSym(crypto_h_, "BIO_s_mem", fn_bio_s_mem_) ||
            !loadSym(crypto_h_, "BIO_new", fn_bio_new_) ||
            !loadSym(crypto_h_, "BIO_read", fn_bio_read_) ||
            !loadSym(crypto_h_, "BIO_write", fn_bio_write_) ||
            !loadSym(crypto_h_, "BIO_ctrl_pending", fn_bio_pending_) ||
            !loadSym(crypto_h_, "ERR_clear_error", fn_err_clear_) ||
            !loadSym(ssl_h_, "SSL_CTX_new", fn_ctx_new_) ||
            !loadSym(ssl_h_, "SSL_CTX_free", fn_ctx_free_) ||
            !loadSym(ssl_h_, "SSL_CTX_set_verify", fn_ctx_set_verify_) ||
            !loadSym(ssl_h_, "SSL_CTX_set_session_id_context", fn_ctx_set_sid_) ||
            !loadSym(ssl_h_, "SSL_new", fn_ssl_new_) ||
            !loadSym(ssl_h_, "SSL_free", fn_ssl_free_) ||
            !loadSym(ssl_h_, "SSL_set_bio", fn_ssl_set_bio_) ||
            !loadSym(ssl_h_, "SSL_set_accept_state", fn_ssl_accept_) ||
            !loadSym(ssl_h_, "SSL_use_certificate_ASN1", fn_use_cert_) ||
            !loadSym(ssl_h_, "SSL_use_PrivateKey", fn_use_pkey_) ||
            !loadSym(ssl_h_, "SSL_do_handshake", fn_do_handshake_) ||
            !loadSym(ssl_h_, "SSL_read", fn_ssl_read_) ||
            !loadSym(ssl_h_, "SSL_write", fn_ssl_write_) ||
            !loadSym(ssl_h_, "SSL_get_error", fn_ssl_get_error_) ||
            !loadSym(ssl_h_, "SSL_renegotiate", fn_ssl_renegotiate_)) {
            return false;
        }
        void* m = ::dlsym(ssl_h_, "TLSv1_2_server_method");
        if (m == NULL) m = ::dlsym(ssl_h_, "TLS_server_method");
        if (m == NULL) return false;
        const void* (*srv_method)(void) = NULL;
        std::memcpy(&srv_method, &m, sizeof(srv_method));

        ctx_ = fn_ctx_new_(srv_method());
        if (ctx_ == NULL) return false;
        static const unsigned char kSid[] = "lockdown-test";
        fn_ctx_set_sid_(ctx_, kSid, static_cast<unsigned int>(sizeof(kSid) - 1U));
        fn_ctx_set_verify_(ctx_, 0x03 /*SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT*/,
                           &testAcceptClientCertVerifyCb);
        ssl_ = fn_ssl_new_(ctx_);
        if (ssl_ == NULL) return false;
        if (fn_use_cert_(ssl_, &cert_der[0], static_cast<int>(cert_der.size())) != 1) return false;
        const unsigned char* kp = &priv_der[0];
        void* pkey = fn_d2i_priv_(NULL, &kp, static_cast<long>(priv_der.size()));
        if (pkey == NULL) return false;
        const int pok = fn_use_pkey_(ssl_, pkey);
        fn_pkey_free_(pkey);
        if (pok != 1) return false;

        rbio_ = fn_bio_new_(fn_bio_s_mem_());
        wbio_ = fn_bio_new_(fn_bio_s_mem_());
        if (rbio_ == NULL || wbio_ == NULL) return false;
        fn_ssl_set_bio_(ssl_, rbio_, wbio_);
        fn_ssl_accept_(ssl_);
        loaded_ = true;
        return true;
    }

    void feed(const std::vector<uint8_t>& data) {
        if (!loaded_ || data.empty()) return;
        fn_bio_write_(rbio_, &data[0], static_cast<int>(data.size()));
    }

    void drain(std::vector<uint8_t>& out) {
        out.clear();
        if (!loaded_) return;
        for (;;) {
            const size_t pend = fn_bio_pending_(wbio_);
            if (pend == 0U) break;
            const size_t old = out.size();
            out.resize(old + pend);
            const int n = fn_bio_read_(wbio_, &out[old], static_cast<int>(pend));
            if (n <= 0) { out.resize(old); break; }
            out.resize(old + static_cast<size_t>(n));
        }
    }

    int stepHandshake() {
        fn_err_clear_();
        const int rc = fn_do_handshake_(ssl_);
        return rc;
    }

    int readPlain(uint8_t* buf, int cap) {
        fn_err_clear_();
        return fn_ssl_read_(ssl_, buf, cap);
    }

    int writePlain(const uint8_t* buf, int len) {
        fn_err_clear_();
        return fn_ssl_write_(ssl_, buf, len);
    }

    bool wantsIo(int rc) const {
        const int e = fn_ssl_get_error_(ssl_, rc);
        return e == 2 || e == 3;
    }

    bool triggerRenegotiate(std::vector<uint8_t>& out) {
        if (!loaded_ || fn_ssl_renegotiate_ == NULL) return false;
        fn_err_clear_();
        if (fn_ssl_renegotiate_(ssl_) != 1) return false;
        fn_err_clear_();
        (void)fn_do_handshake_(ssl_);
        drain(out);
        return !out.empty();
    }

private:
    template <typename T>
    static bool loadSym(void* h, const char* name, T& out) {
        void* p = ::dlsym(h, name);
        if (p == NULL) return false;
        std::memcpy(&out, &p, sizeof(out));
        return true;
    }

    void* ssl_h_;
    void* crypto_h_;
    void* ctx_;
    void* ssl_;
    void* rbio_;
    void* wbio_;
    bool loaded_;

    void* (*fn_d2i_priv_)(void**, const unsigned char**, long);
    void (*fn_pkey_free_)(void*);
    const void* (*fn_bio_s_mem_)(void);
    void* (*fn_bio_new_)(const void*);
    int (*fn_bio_read_)(void*, void*, int);
    int (*fn_bio_write_)(void*, const void*, int);
    size_t (*fn_bio_pending_)(void*);
    void (*fn_err_clear_)(void);
    void* (*fn_ctx_new_)(const void*);
    void (*fn_ctx_free_)(void*);
    void (*fn_ctx_set_verify_)(void*, int, int (*)(int, void*));
    int (*fn_ctx_set_sid_)(void*, const unsigned char*, unsigned int);
    void* (*fn_ssl_new_)(void*);
    void (*fn_ssl_free_)(void*);
    void (*fn_ssl_set_bio_)(void*, void*, void*);
    void (*fn_ssl_accept_)(void*);
    int (*fn_use_cert_)(void*, const unsigned char*, int);
    int (*fn_use_pkey_)(void*, void*);
    int (*fn_do_handshake_)(void*);
    int (*fn_ssl_read_)(void*, void*, int);
    int (*fn_ssl_write_)(void*, const void*, int);
    int (*fn_ssl_get_error_)(const void*, int);
    int (*fn_ssl_renegotiate_)(void*);
};

}  // namespace
#endif

TEST_CASE(openSslRealTlsLoopbackWithClientCert) {
#ifndef _WIN32
    OpenSslLockdownCryptoProvider real_crypto;
    if (!real_crypto.isAvailable()) {
        return;
    }
    const std::vector<uint8_t> pub_pem = makeTestDevicePublicKeyPem();
    lockdown::LockdownPairRecord rec;
    std::string err;
    REQUIRE(real_crypto.generatePairRecord(
        pub_pem, "11:22:33:44:55:66", "11111111-1111-4111-8111-111111111111",
        "22222222-2222-4222-8222-222222222222", "TLS-DEV", 1705000000LL, rec, err));

    // Generate server key + cert
    std::vector<uint8_t> srv_pub_der, srv_priv_der, srv_tbs, srv_sig, srv_cert_der;
    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    REQUIRE(api.generateRsa2048KeyPair(srv_pub_der, srv_priv_der, err));
    REQUIRE(lockdown::buildLockdownTbsCertificate(srv_pub_der, 1705000000LL, false, false, srv_tbs, &err));
    REQUIRE(api.signSha256WithRsaPkcs8(srv_priv_der, srv_tbs, srv_sig, err));
    lockdown::wrapSignedCertificateDer(srv_tbs, srv_sig, srv_cert_der);

    OpenSslTestServer srv;
    if (!srv.init(srv_cert_der, srv_priv_der)) {
        return;
    }

    g_test_saw_client_cert = false;
    OpenSslLockdownTlsSession client;
    REQUIRE(client.startHandshake(rec, err));

    bool cli_done = false;
    bool srv_done = false;
    for (int round = 0; round < 32 && !(cli_done && srv_done); ++round) {
        if (!cli_done) {
            const lockdown::TlsStepStatus st = client.stepHandshake(err);
            CHECK(st != lockdown::kTlsError);
            if (st == lockdown::kTlsEstablished) {
                cli_done = true;
            }
        }
        std::vector<uint8_t> c2s;
        client.takeEncrypted(c2s);
        // Feed in 64-byte chunks to exercise partial TLS record handling
        for (size_t off = 0U; off < c2s.size(); off += 64U) {
            const size_t n = (c2s.size() - off > 64U) ? 64U : (c2s.size() - off);
            srv.feed(std::vector<uint8_t>(c2s.begin() + static_cast<ptrdiff_t>(off),
                                          c2s.begin() + static_cast<ptrdiff_t>(off + n)));
        }
        if (!srv_done) {
            const int src = srv.stepHandshake();
            if (src == 1) {
                srv_done = true;
            } else {
                CHECK(srv.wantsIo(src));
            }
        }
        std::vector<uint8_t> s2c;
        srv.drain(s2c);
        for (size_t off = 0U; off < s2c.size(); off += 64U) {
            const size_t n = (s2c.size() - off > 64U) ? 64U : (s2c.size() - off);
            client.feedEncrypted(&s2c[off], n);
        }
    }
    REQUIRE(cli_done);
    REQUIRE(srv_done);
    CHECK(g_test_saw_client_cert);

    // Bidirectional encrypted exchange
    const std::string ping = "hello-lockdown-tls-1.2";
    REQUIRE(client.sendPlaintext(reinterpret_cast<const uint8_t*>(ping.data()), ping.size(), err));
    std::vector<uint8_t> enc_up;
    client.takeEncrypted(enc_up);
    REQUIRE(!enc_up.empty());
    srv.feed(enc_up);
    uint8_t rbuf[128];
    const int rn = srv.readPlain(rbuf, sizeof(rbuf));
    REQUIRE(static_cast<int>(ping.size()) == rn);
    CHECK_EQ(ping, std::string(reinterpret_cast<const char*>(rbuf), static_cast<size_t>(rn)));

    const std::string pong = "carkit-ready-ok";
    REQUIRE(static_cast<int>(pong.size()) ==
            srv.writePlain(reinterpret_cast<const uint8_t*>(pong.data()),
                           static_cast<int>(pong.size())));
    std::vector<uint8_t> enc_down;
    srv.drain(enc_down);
    client.feedEncrypted(&enc_down[0], enc_down.size());
    std::vector<uint8_t> plain_down;
    bool eof = false;
    lockdown::TlsStepStatus rst = client.readPlaintext(plain_down, eof, err);
    CHECK_EQ(lockdown::kTlsWantIo, rst);
    CHECK(!eof);
    CHECK_EQ(pong, std::string(plain_down.begin(), plain_down.end()));

    // TLS 1.2 renegotiation: server sends HelloRequest; verify non-blocking read/write
    // completes cleanly without spinning on Reactor.
    std::vector<uint8_t> hello_req;
    if (srv.triggerRenegotiate(hello_req)) {
        client.feedEncrypted(&hello_req[0], hello_req.size());
        rst = client.readPlaintext(plain_down, eof, err);
        CHECK_EQ(lockdown::kTlsWantIo, rst);
        const std::string after_reneg = "after-renegotiation";
        REQUIRE(client.sendPlaintext(reinterpret_cast<const uint8_t*>(after_reneg.data()),
                                     after_reneg.size(), err));
        for (int round = 0; round < 16; ++round) {
            std::vector<uint8_t> up;
            client.takeEncrypted(up);
            if (!up.empty()) srv.feed(up);
            const int n = srv.readPlain(rbuf, sizeof(rbuf));
            if (n > 0) {
                CHECK_EQ(after_reneg,
                         std::string(reinterpret_cast<const char*>(rbuf), static_cast<size_t>(n)));
                break;
            }
            std::vector<uint8_t> down;
            srv.drain(down);
            if (down.empty()) break;
            client.feedEncrypted(&down[0], down.size());
            rst = client.readPlaintext(plain_down, eof, err);
            CHECK_EQ(lockdown::kTlsWantIo, rst);
        }
    }
    client.shutdown();
#endif
}

TEST_CASE(wiredUsbmuxLockdownStateMachine) {
    g_fake_clock_ns = 1000000000LL;
    Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());

    const std::string tmp_dir = makeTempDirPath();
    REQUIRE(!tmp_dir.empty());

    // 1. First-time pairing with Trust prompt -> EscrowBag saved -> Lockdown TLS -> carkit TLS
    {
        FakeIphoneMuxPeer peer;
        peer.trust_pending_remaining = 1;
        MockCryptoProvider crypto;
        DeterministicRandom rng;
        int tls_instances = 0;

        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        session.setTlsSessionFactoryForTest(&createMockTlsSession, &tls_instances);
        session.setRandomSourceForTest(&rng);

        WiredUsbmuxConfig cfg;
        cfg.data_dir = tmp_dir;
        cfg.trust_retry_interval_ms = 200;
        cfg.trust_prompt_timeout_ms = 5000;

        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        driveSessionPeerExchange(reactor, session, peer);

        // Must be waiting for Trust confirmation with Trust prompt active
        CHECK_EQ(WiredUsbmuxSession::kWaitTrustRetry, session.state());
        CHECK(session.trustPromptActive());
        REQUIRE(probe.trust_events.size() == 1U);
        CHECK(probe.trust_events[0]);

        // Advance past retry interval -> reconnects, pairs, persists, opens carkit over TLS
        g_fake_clock_ns += 250LL * 1000000LL;
        reactor.runOnce(0);
        driveSessionPeerExchange(reactor, session, peer);

        CHECK_EQ(WiredUsbmuxSession::kReady, session.state());
        CHECK(probe.carkit_ready);
        CHECK(!session.trustPromptActive());
        REQUIRE(probe.trust_events.size() == 2U);
        CHECK(!probe.trust_events[1]);
        CHECK_EQ(2, peer.pair_requests_seen);
        CHECK_EQ(1, crypto.generate_calls);
        CHECK_EQ(2, tls_instances);
        // Lockdown port remained open while carkit opened!
        CHECK(peer.lockdown_port != 0U);

        const uint8_t iap2_tx[4] = {0xffU, 0x5aU, 0x00U, 0x09U};
        CHECK(session.writeCarkit(iap2_tx, sizeof(iap2_tx)));
        CHECK_EQ(4U, peer.carkit_rx_from_host.size());

        const uint8_t iap2_rx[3] = {0xffU, 0x55U, 0x01U};
        peer.sendCarkitToHost(iap2_rx, sizeof(iap2_rx));
        driveSessionPeerExchange(reactor, session, peer);
        CHECK_EQ(3U, probe.carkit_rx.size());
        session.stop();
    }

    // 2. Second session reuses persisted pairing record -> skips Pair completely!
    {
        FakeIphoneMuxPeer peer;
        MockCryptoProvider crypto;
        DeterministicRandom rng;
        int tls_instances = 0;

        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        session.setTlsSessionFactoryForTest(&createMockTlsSession, &tls_instances);
        session.setRandomSourceForTest(&rng);

        WiredUsbmuxConfig cfg;
        cfg.data_dir = tmp_dir;

        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        driveSessionPeerExchange(reactor, session, peer);

        CHECK_EQ(WiredUsbmuxSession::kReady, session.state());
        CHECK(probe.carkit_ready);
        CHECK(probe.trust_events.empty());
        CHECK_EQ(0, peer.pair_requests_seen);
        CHECK_EQ(0, crypto.generate_calls);
        session.stop();
    }

    // 3. Stale record recovery (`InvalidPairRecord` -> deletes stale record & auto-repairs)
    {
        FakeIphoneMuxPeer peer;
        peer.fail_first_start_session_invalid_record = true;
        MockCryptoProvider crypto;
        DeterministicRandom rng;
        int tls_instances = 0;

        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        session.setTlsSessionFactoryForTest(&createMockTlsSession, &tls_instances);
        session.setRandomSourceForTest(&rng);

        WiredUsbmuxConfig cfg;
        cfg.data_dir = tmp_dir;

        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        driveSessionPeerExchange(reactor, session, peer);

        CHECK_EQ(WiredUsbmuxSession::kReady, session.state());
        CHECK(probe.carkit_ready);
        CHECK_EQ(1, peer.pair_requests_seen);
        CHECK_EQ(2, peer.start_session_requests_seen);
        CHECK_EQ(1, crypto.generate_calls);
        session.stop();
    }

    // 4. UserDeniedPairing + Trust timeout
    {
        FakeIphoneMuxPeer peer;
        peer.pair_error_override = "UserDeniedPairing";
        peer.fail_first_start_session_invalid_record = false;
        MockCryptoProvider crypto;
        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        WiredUsbmuxConfig cfg;
        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        driveSessionPeerExchange(reactor, session, peer);
        CHECK_EQ(WiredUsbmuxSession::kFailed, session.state());
        CHECK(!probe.carkit_ready);
        REQUIRE(probe.errors.size() == 1U);
        CHECK(probe.errors[0].find("denied Trust") != std::string::npos);
        session.stop();
    }
    {
        FakeIphoneMuxPeer peer;
        peer.trust_pending_remaining = 99;
        MockCryptoProvider crypto;
        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        WiredUsbmuxConfig cfg;
        cfg.trust_retry_interval_ms = 500;
        cfg.trust_prompt_timeout_ms = 1000;
        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        driveSessionPeerExchange(reactor, session, peer);
        CHECK(session.trustPromptActive());
        g_fake_clock_ns += 1100LL * 1000000LL;
        reactor.runOnce(0);
        CHECK_EQ(WiredUsbmuxSession::kFailed, session.state());
        CHECK(!session.trustPromptActive());
        CHECK(!probe.errors.empty());
        session.stop();
    }

    removeTempDirFile(tmp_dir, kLockdownPairingsFileName);
}

TEST_CASE(wiredUsbmuxReadyOnlyAfterBulkInVersionReply) {
    g_fake_clock_ns = 1000000000LL;
    Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());

    // 1. VERSION request queued, but no Bulk IN bytes yet: never "ready", lockdownd untouched,
    //    and Bulk OUT completions alone never advance the handshake.
    {
        FakeIphoneMuxPeer peer;
        MockCryptoProvider crypto;
        DeterministicRandom rng;
        int tls_instances = 0;
        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        session.setTlsSessionFactoryForTest(&createMockTlsSession, &tls_instances);
        session.setRandomSourceForTest(&rng);
        WiredUsbmuxConfig cfg;
        cfg.mux_handshake_timeout_ms = 3000;
        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));

        CHECK_EQ(WiredUsbmuxSession::kMuxHandshake, session.state());
        CHECK_EQ(static_cast<uint64_t>(usbmux::kVersionMessageBytes), session.usbTxQueuedBytes());
        CHECK_EQ(0U, session.usbRxBytes());
        session.noteUsbTxCompleted(usbmux::kVersionMessageBytes);
        CHECK_EQ(static_cast<uint64_t>(usbmux::kVersionMessageBytes), session.usbTxCompletedBytes());
        g_fake_clock_ns += 1000LL * 1000000LL;
        reactor.runOnce(0);
        CHECK_EQ(WiredUsbmuxSession::kMuxHandshake, session.state());
        CHECK_EQ(0U, static_cast<unsigned>(peer.lockdown_port));
        REQUIRE(!peer.rx_to_host.empty());  // the fake iPhone has a VERSION reply pending

        // A non-VERSION frame on Bulk IN is not a VERSION reply either.
        const std::vector<uint8_t> stale = buildMuxTcpSegment(
            usbmux::kRxMagic, 0U, 0U, 999U, 1234U, 1U, 1U, usbmux::kTcpPsh,
            std::vector<uint8_t>(3U, 0xaaU));
        session.feedUsbRx(&stale[0], stale.size());
        CHECK_EQ(WiredUsbmuxSession::kMuxHandshake, session.state());
        CHECK_EQ(static_cast<uint64_t>(stale.size()), session.usbRxBytes());

        // Deliver the real VERSION reply over Bulk IN -> handshake completes, lockdownd SYN sent.
        const std::vector<uint8_t> reply = peer.rx_to_host;
        peer.rx_to_host.clear();
        session.feedUsbRx(&reply[0], reply.size());
        CHECK(session.state() != WiredUsbmuxSession::kMuxHandshake);
        CHECK(session.state() != WiredUsbmuxSession::kFailed);
        CHECK(session.usbRxBytes() >= static_cast<uint64_t>(stale.size() + reply.size()));
        CHECK(peer.lockdown_port != 0U);
        session.stop();
    }

    // 2. No VERSION reply at all -> bounded handshake timeout, never ready.
    {
        FakeIphoneMuxPeer peer;
        MockCryptoProvider crypto;
        DeterministicRandom rng;
        int tls_instances = 0;
        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        session.setTlsSessionFactoryForTest(&createMockTlsSession, &tls_instances);
        session.setRandomSourceForTest(&rng);
        WiredUsbmuxConfig cfg;
        cfg.mux_handshake_timeout_ms = 500;
        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        g_fake_clock_ns += 600LL * 1000000LL;
        reactor.runOnce(0);
        CHECK_EQ(WiredUsbmuxSession::kFailed, session.state());
        REQUIRE(probe.errors.size() == 1U);
        CHECK(probe.errors[0].find("MUX_HANDSHAKE") != std::string::npos);
        CHECK_EQ(0U, session.usbRxBytes());
        session.stop();
    }
}

TEST_CASE(wiredUsbmuxEndToEndFakeIphone) {
    g_fake_clock_ns = 1000000000LL;
    Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());

    const std::string tmp_dir = makeTempDirPath();
    REQUIRE(!tmp_dir.empty());

    // Part A: Direct UsbCarPlayBridge verification with Visit-4 Config 6 descriptor
    {
        FakeIphoneMuxPeer peer;
        peer.enable_session_ssl = false;
        peer.enable_service_ssl = false;
        SimUsbHost usb(peer);
        SimTapPort tap;
        MockCryptoProvider crypto;

        UsbCarPlayBridgeConfig bcfg;
        bcfg.auto_request_carplay_switch = true;
        bcfg.enable_usbmux_iap2 = true;
        bcfg.lockdown_data_dir = tmp_dir;
        UsbCarPlayBridge bridge(usb, tap, bcfg);
        bridge.setLockdownCryptoForTest(&crypto);

        RecordingBridgeListener blist;
        REQUIRE(bridge.start(reactor, &blist));
        usb.simulateArrival(buildVisit4Config6DescriptorBlob(), 6U);

        // Pump USBMUX/Lockdown exchanges until carkit opens
        for (int i = 0; i < 32 && usb.pumpMuxUrbs(); ++i) {
        }
        CHECK_EQ(kBridgeActive, bridge.state());
        CHECK(blist.iap2_ready);
        CHECK(blist.ncm_ready);
        REQUIRE(blist.events.size() >= 2U);
        CHECK_EQ(std::string("iap2_ready"), blist.events[0]);
        CHECK_EQ(std::string("ncm_ready"), blist.events[1]);

        const uint8_t tx[5] = {0xffU, 0x5aU, 0x00U, 0x05U, 0x42U};
        CHECK(bridge.writeIap2(tx, sizeof(tx)));
        CHECK_EQ(5U, peer.carkit_rx_from_host.size());

        const uint8_t rx[3] = {0xffU, 0x5aU, 0x01U};
        peer.sendCarkitToHost(rx, sizeof(rx));
        CHECK(usb.pumpMuxUrbs());
        CHECK_EQ(3U, blist.iap2_rx.size());

        usb.simulateRemoval();
        CHECK_EQ(kBridgeWaiting, bridge.state());
        CHECK_EQ(1, blist.removals);
        bridge.stop();
    }

    // Part B: Full CarPlayConnectivity end-to-end with Trust prompt pausing handoff timeout
    {
        FakeIphoneMuxPeer peer;
        peer.trust_pending_remaining = 1;
        peer.udid = "CONN-E2E-UDID";
        SimUsbHost usb(peer);
        SimTapPort tap;
        DeterministicRandom rng;
        MockCryptoProvider crypto;
        int tls_instances = 0;

        info::AirPlayConfig ap_cfg;
        pairing::Identity ident;
        REQUIRE(pairing::generateIdentity(rng, ident));
        pairing::InMemoryPairingStore pairing_store;
        session::SessionListener sess_listener;
        session::MediaHandler media_handler;
        FakeConnAuth auth;
        SessionServerConfig srv_cfg;
        srv_cfg.control_port = 0U;
        SessionServer server(reactor, ap_cfg, ident, pairing_store, rng,
                             sess_listener, media_handler, &auth, srv_cfg);
        REQUIRE(server.start());

        CarPlayConnectivity conn(reactor, rng);
        conn.setUsbHostForTest(&usb);
        conn.setTapPortForTest(&tap);
        CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = false;
        ccfg.enable_wired = true;
        ccfg.data_dir = tmp_dir;
        ccfg.handoff_timeout_ms = 5000;
        RecordingConnListener conn_list;
        conn.setListener(&conn_list);
        REQUIRE(conn.start(server, ap_cfg, ident, ccfg));

        UsbCarPlayBridge* bridge = const_cast<UsbCarPlayBridge*>(conn.usbBridge());
        REQUIRE(bridge != NULL);
        bridge->setLockdownCryptoForTest(&crypto);
        bridge->setLockdownTlsFactoryForTest(&createMockTlsSession, &tls_instances);
        bridge->setUsbmuxTimeoutsForTest(5000, 5000, 8000, 60000);

        usb.simulateArrival(buildVisit4Config6DescriptorBlob(), 6U);
        while (usb.pumpMuxUrbs()) {
        }

        // Currently blocked at iPhone Trust prompt; NCM & iAP2 must NOT be active yet
        CHECK(conn.wiredTrustPromptActive());
        CHECK_EQ(kBridgeConfiguring, bridge->state());
        CHECK_EQ(kActiveNone, conn.activeTransport());
        REQUIRE(conn_list.trust_events.size() == 1U);
        CHECK(conn_list.trust_events[0]);

        // Advance past handoff_timeout_ms (5s) -> must NOT abort while waiting for iPhone Trust!
        g_fake_clock_ns += 6000LL * 1000000LL;
        reactor.runOnce(0);
        CHECK(conn.wiredTrustPromptActive());
        CHECK(conn_list.errors.empty());

        // Advance past retry interval (8s total) -> iPhone user confirms Trust!
        g_fake_clock_ns += 2500LL * 1000000LL;
        reactor.runOnce(0);
        while (usb.pumpMuxUrbs()) {
        }

        CHECK(!conn.wiredTrustPromptActive());
        CHECK_EQ(kBridgeActive, bridge->state());
        CHECK_EQ(kActiveWired, conn.activeTransport());
        REQUIRE(conn_list.trust_events.size() == 2U);
        CHECK(!conn_list.trust_events[1]);

        // Tick iap2::Session -> initial iAP2 Link Detect sequence (ff 55 ...) reaches carkit pipe!
        g_fake_clock_ns += 60LL * 1000000LL;
        reactor.runOnce(0);
        CHECK(!peer.carkit_rx_from_host.empty());
        CHECK_EQ(0xffU, peer.carkit_rx_from_host[0]);
        CHECK_EQ(0x55U, peer.carkit_rx_from_host[1]);

        // Unplug cleanly resets connectivity back to waiting
        usb.simulateRemoval();
        CHECK_EQ(kActiveNone, conn.activeTransport());
        CHECK(!conn.wiredTrustPromptActive());
        CHECK_EQ(kBridgeWaiting, bridge->state());

        conn.stop();
        server.stop();
    }

    // Part C: Coalesced SERVER_HELLO + initial carkit data, integer Error handling, and missing OpenSSL immediate usb_error
    {
        FakeIphoneMuxPeer peer;
        peer.coalesced_carkit_reply.push_back(0xffU);
        peer.coalesced_carkit_reply.push_back(0x55U);
        peer.coalesced_carkit_reply.push_back(0x02U);
        MockCryptoProvider crypto;
        DeterministicRandom rng;
        int tls_instances = 0;

        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        session.setTlsSessionFactoryForTest(&createMockTlsSession, &tls_instances);
        session.setRandomSourceForTest(&rng);

        WiredUsbmuxConfig cfg;
        cfg.data_dir = tmp_dir;
        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        driveSessionPeerExchange(reactor, session, peer);

        CHECK_EQ(WiredUsbmuxSession::kReady, session.state());
        CHECK(probe.carkit_ready);
        REQUIRE(3U == probe.carkit_rx.size());
        CHECK_EQ(0xffU, probe.carkit_rx[0]);
        CHECK_EQ(0x55U, probe.carkit_rx[1]);
        CHECK_EQ(0x02U, probe.carkit_rx[2]);
        session.stop();
    }
    {
        FakeIphoneMuxPeer peer;
        peer.start_service_int_error = -123;
        MockCryptoProvider crypto;
        DeterministicRandom rng;
        int tls_instances = 0;

        WiredUsbmuxSession session;
        session.setCryptoProviderForTest(&crypto);
        session.setTlsSessionFactoryForTest(&createMockTlsSession, &tls_instances);
        session.setRandomSourceForTest(&rng);

        WiredUsbmuxConfig cfg;
        cfg.data_dir = tmp_dir;
        SessionProbeListener probe(peer);
        REQUIRE(session.start(reactor, cfg, &probe));
        driveSessionPeerExchange(reactor, session, peer);

        CHECK_EQ(WiredUsbmuxSession::kFailed, session.state());
        CHECK(!probe.carkit_ready);
        REQUIRE(!probe.errors.empty());
        CHECK(probe.errors[0].find("-123") != std::string::npos);
        session.stop();
    }
    {
        FakeIphoneMuxPeer peer;
        SimUsbHost usb(peer);
        SimTapPort tap;
        DeterministicRandom rng;
        MockCryptoProvider crypto;
        crypto.available = false;

        info::AirPlayConfig ap_cfg;
        pairing::Identity ident;
        REQUIRE(pairing::generateIdentity(rng, ident));
        pairing::InMemoryPairingStore pairing_store;
        session::SessionListener sess_listener;
        session::MediaHandler media_handler;
        FakeConnAuth auth;
        SessionServerConfig srv_cfg;
        srv_cfg.control_port = 0U;
        SessionServer server(reactor, ap_cfg, ident, pairing_store, rng,
                             sess_listener, media_handler, &auth, srv_cfg);
        REQUIRE(server.start());

        CarPlayConnectivity conn(reactor, rng);
        conn.setUsbHostForTest(&usb);
        conn.setTapPortForTest(&tap);
        CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = false;
        ccfg.enable_wired = true;
        ccfg.data_dir = tmp_dir;
        ccfg.wired_failure_retry_ms = 1000;
        RecordingConnListener conn_list;
        conn.setListener(&conn_list);
        REQUIRE(conn.start(server, ap_cfg, ident, ccfg));

        UsbCarPlayBridge* bridge = const_cast<UsbCarPlayBridge*>(conn.usbBridge());
        REQUIRE(bridge != NULL);
        bridge->setLockdownCryptoForTest(&crypto);

        usb.simulateArrival(buildVisit4Config6DescriptorBlob(), 6U);
        CHECK(conn.wiredGaveUp());
        CHECK(conn.lastError().find("Lockdown crypto unavailable") != std::string::npos);

        conn.stop();
        server.stop();
    }

    removeTempDirFile(tmp_dir, kLockdownPairingsFileName);
}

TEST_CASE(openSslHostKeyCachingAndBackgroundPrewarm) {
    OpenSslLockdownCryptoProvider first_provider;
    if (!first_provider.isAvailable()) {
        return;
    }

    const std::vector<uint8_t> pub_pem_1 = makeTestDevicePublicKeyPem();
    lockdown::LockdownPairRecord rec1;
    std::string err;
    REQUIRE(first_provider.generatePairRecord(
        pub_pem_1, "11:22:33:44:55:66", "11111111-1111-4111-8111-111111111111",
        "22222222-2222-4222-8222-222222222222", "IPHONE-ONE", 1705000000LL, rec1, err));
    CHECK(rec1.isComplete());
    CHECK(first_provider.hasCachedHostMaterial());

    // Persist rec1 into a LockdownPairingStore and verify anyCompleteRecord() seeds a fresh
    // provider so pairing a 2nd iPhone reuses Root/Host keys without RSA-2048 keygen.
    const std::string tmp_dir = makeTempDirPath();
    DeterministicRandom rng;
    {
        LockdownPairingStore store;
        REQUIRE(kStorageCreated == store.open(tmp_dir, rng));
        lockdown::LockdownPairRecord empty_out;
        CHECK(!store.anyCompleteRecord(empty_out));
        REQUIRE(store.save(rec1));
    }

    OpenSslLockdownCryptoProvider seeded_provider;
    CHECK(!seeded_provider.hasCachedHostMaterial());
    {
        LockdownPairingStore store;
        REQUIRE(kStorageLoaded == store.open(tmp_dir, rng));
        lockdown::LockdownPairRecord stored;
        REQUIRE(store.anyCompleteRecord(stored));
        REQUIRE(seeded_provider.seedHostMaterial(stored.root_private_key_pem,
                                                 stored.root_certificate_pem,
                                                 stored.host_private_key_pem,
                                                 stored.host_certificate_pem));
        CHECK(seeded_provider.hasCachedHostMaterial());
    }

    lockdown::LockdownPairRecord rec2;
    REQUIRE(seeded_provider.generatePairRecord(
        pub_pem_1, "aa:bb:cc:dd:ee:ff", "11111111-1111-4111-8111-111111111111",
        "22222222-2222-4222-8222-222222222222", "IPHONE-TWO", 1705000100LL, rec2, err));
    CHECK(rec2.isComplete());
    CHECK(rec2.root_certificate_pem == rec1.root_certificate_pem);
    CHECK(rec2.host_certificate_pem == rec1.host_certificate_pem);
    CHECK(rec2.host_private_key_pem == rec1.host_private_key_pem);
    CHECK(rec2.device_certificate_pem != rec1.device_certificate_pem);

    // Background prewarm path for a brand-new head unit with an empty pairing store.
    OpenSslLockdownCryptoProvider bg_provider;
    CHECK(!bg_provider.hasCachedHostMaterial());
    bg_provider.prewarmHostMaterialAsync(1705000200LL);
    bg_provider.waitForPrewarm();
    CHECK(bg_provider.hasCachedHostMaterial());
    lockdown::LockdownPairRecord rec3;
    REQUIRE(bg_provider.generatePairRecord(
        pub_pem_1, "22:33:44:55:66:77", "11111111-1111-4111-8111-111111111111",
        "22222222-2222-4222-8222-222222222222", "IPHONE-THREE", 1705000205LL, rec3, err));
    CHECK(rec3.isComplete());

    // Invalid PEM seed must be rejected without poisoning the cache.
    OpenSslLockdownCryptoProvider bad_provider;
    std::vector<uint8_t> junk(16U, 'X');
    CHECK(!bad_provider.seedHostMaterial(junk, junk, junk, junk));
    CHECK(!bad_provider.hasCachedHostMaterial());

    removeTempDirFile(tmp_dir, kLockdownPairingsFileName);
}

int main() { return test_support::runAll("test_usbmux_lockdown"); }
