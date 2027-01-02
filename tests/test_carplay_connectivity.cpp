// Unit tests for CarPlayConnectivity state machine, defaults, timeouts, and AuthProvider fallback.

#include "carplay/iap2_link.hpp"
#include "carplay/iap2_session.hpp"
#include "carplay/iap2_wire.hpp"
#include "carplay/pairing.hpp"
#include "carplay/platform/bt_transport.hpp"
#include "carplay/platform/carplay_connectivity.hpp"
#include "carplay/platform/carplay_daemon.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/media_engine.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/os_random.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/session_server.hpp"
#include "carplay/platform/spp_snapshot.hpp"
#include "carplay/platform/tap_iface.hpp"
#include "carplay/platform/usb_host.hpp"
#include "fake_netfilter.hpp"
#include "test_support.hpp"

#include <string.h>
#ifndef _WIN32
#include <stdlib.h>
#include <unistd.h>
#endif

#include <string>
#include <vector>

namespace {

namespace info = carplay::info;
namespace iap2 = carplay::iap2;
namespace pairing = carplay::pairing;
namespace plat = carplay::platform;
namespace session = carplay::session;

typedef std::vector<uint8_t> Bytes;

int64_t g_fake_now_ns = 10000000000LL;
int64_t fakeClockNs() { return g_fake_now_ns; }

class NoopSessionListener : public session::SessionListener {};
class NoopMediaHandler : public session::MediaHandler {};

class RecordingConnListener : public plat::CarPlayConnectivityListener {
public:
    struct Transition {
        plat::ConnectivityState from;
        plat::ConnectivityState to;
        plat::ActiveTransportMode mode;
    };

    virtual void onConnectivityStateChanged(plat::ConnectivityState old_state,
                                            plat::ConnectivityState new_state,
                                            plat::ActiveTransportMode mode) {
        Transition t;
        t.from = old_state;
        t.to = new_state;
        t.mode = mode;
        transitions.push_back(t);
    }

    virtual void onConnectivityError(const std::string& reason) {
        errors.push_back(reason);
    }

    virtual void onWirelessCredentialsReady(const plat::WifiCredentials& creds) {
        creds_list.push_back(creds);
    }

    std::vector<Transition> transitions;
    std::vector<std::string> errors;
    std::vector<plat::WifiCredentials> creds_list;
};

class MockBtTransport : public plat::BtTransport {
public:
    MockBtTransport()
        : listener_(NULL),
          started_(false),
          connected_(false),
          start_calls(0),
          stop_calls(0),
          failing_starts(0),
          disconnect_calls(0),
          calls_paused(false),
          fresh_calls(0),
          return_calls(0),
          phone_playing(false) {}

    virtual void callWhenPhoneReturns() { ++return_calls; }
    virtual void setPhonePlaying(bool playing) { phone_playing = playing; }

    virtual void setCallsPaused(bool paused, bool fresh) {
        calls_paused = paused;
        fresh_calls += fresh ? 1 : 0;
    }
    virtual plat::BtBackendKind backendKind() const { return plat::kBtBackendAlpsSpp; }
    virtual const char* backendName() const { return "mock-bt"; }
    virtual bool start(std::string* /*error_out*/ = NULL) {
        ++start_calls;
        started_ = start_calls > failing_starts;
        return started_;
    }
    virtual void stop() {
        ++stop_calls;
        connected_ = false;
        started_ = false;
    }
    virtual void disconnect(const std::string& reason = "local") {
        ++disconnect_calls;
        if (connected_) {
            connected_ = false;
            if (listener_ != NULL) {
                listener_->onBtTransportDisconnected(reason);
            }
        }
    }
    virtual bool sendBytes(const uint8_t* data, size_t len) {
        if (!started_ || !connected_ || data == NULL || len == 0U) {
            return false;
        }
        tx.insert(tx.end(), data, data + len);
        return true;
    }
    virtual void setListener(plat::BtTransportListener* listener) { listener_ = listener; }
    virtual bool isStarted() const { return started_; }
    virtual bool isConnected() const { return connected_; }
    virtual const plat::BtAddr& peerAddress() const { return peer_; }

    void connectPeer(const plat::BtAddr& p) {
        peer_ = p;
        connected_ = true;
        if (listener_ != NULL) {
            listener_->onBtTransportConnected(p);
        }
    }

    void rx(const Bytes& bytes) {
        if (connected_ && listener_ != NULL && !bytes.empty()) {
            listener_->onBtTransportData(&bytes[0], bytes.size());
        }
    }

    plat::BtTransportListener* listener_;
    plat::BtAddr peer_;
    bool started_;
    bool connected_;
    int start_calls;
    int stop_calls;
    int failing_starts;  // that many first starts fail
    int disconnect_calls;
    bool calls_paused;
    int fresh_calls;
    int return_calls;
    bool phone_playing;
    Bytes tx;
};

class MockAuthProvider : public iap2::AuthProvider {
public:
    virtual bool getCertificate(Bytes& out) {
        out.assign(32U, 0xABU);
        return true;
    }
    virtual bool signChallenge(const uint8_t* c, size_t n, Bytes& sig) {
        if (c == NULL || n == 0U) return false;
        sig.assign(c, c + n);
        return true;
    }
};

class MockWlanCtrl : public plat::IWlanController {
public:
    MockWlanCtrl() : listener_(NULL), enable_ok(true), enable_calls(0), restore_calls(0) {}
    virtual void setListener(plat::WlanControllerListener* listener) { listener_ = listener; }
    virtual bool isAvailable() const { return true; }
    virtual bool isBusy() const { return false; }
    virtual bool beginEnable(unsigned /*timeout_ms*/, std::string* /*error_out*/ = NULL) {
        ++enable_calls;
        plat::WlanRequestResult r;
        if (!enable_ok) {
            if (listener_ != NULL) {
                listener_->onWlanEnableResult(false, r, "no wlan0");
            }
            return true;
        }
        r.connected = true;
        r.state_before = 0;
        r.sent = true;
        r.state_after = 1;
        r.switched_on_by_us = true;
        if (listener_ != NULL) {
            listener_->onWlanEnableResult(true, r, "");
        }
        return true;
    }
    virtual bool beginDisable(unsigned /*timeout_ms*/, std::string* /*error_out*/ = NULL) {
        return true;
    }
    virtual void cancel() {}
    virtual bool restoreSync(unsigned /*timeout_ms*/, std::string* /*error_out*/ = NULL) {
        ++restore_calls;
        return true;
    }
    plat::WlanControllerListener* listener_;
    bool enable_ok;
    int enable_calls;
    int restore_calls;
};

class MockApReader : public plat::IAccessPointReader {
public:
    virtual bool isNativeEnvironmentPresent(const plat::NativeWlanPaths&) const { return true; }
    virtual bool readAccessPoint(const plat::NativeWlanPaths&,
                                 plat::EvoApInfo& out,
                                 std::string& src,
                                 std::string* /*err*/ = NULL) {
        out = plat::EvoApInfo();
        out.ssid = "BMW-Mock-AP";
        out.passphrase = "SecretPass123";
        out.bssid = "02:11:22:33:44:55";
        out.channel = 36;
        out.security_type = plat::kIap2WifiSecurityWpa2;
        src = "mock-ap";
        return true;
    }
    virtual bool readFrequencyMhz(const std::string&, unsigned& mhz) {
        mhz = 5180U;
        return true;
    }
    virtual bool readConnectedStations(const std::string&, std::vector<std::string>& macs) {
        macs.clear();
        return true;
    }
};

class MockHostapdCtrl : public plat::IHostapdCtrl {
public:
    virtual void setListener(plat::HostapdCtrlListener*) {}
    virtual bool open(const std::string&, const std::string&, std::string* err) {
        if (err) *err = "unused";
        return false;
    }
    virtual void close() {}
    virtual bool isOpen() const { return false; }
    virtual bool sendPing(int) { return false; }
    virtual bool sendAttach(int) { return false; }
    virtual bool sendDetach(int) { return false; }
    virtual bool sendStatus(int) { return false; }
    virtual bool sendGetConfig(int) { return false; }
    virtual bool sendAllSta(int) { return false; }
    virtual bool sendEnable(int) { return false; }
    virtual bool sendDisable(int) { return false; }
    virtual bool sendCommand(plat::HostapdCommandKind, const std::string&, int) { return false; }
};

Bytes buildPeerFramePacket(uint8_t& dev_seq,
                           uint8_t ack,
                           uint8_t session_id,
                           uint16_t msg_id,
                           const iap2::ParameterList& params = iap2::ParameterList()) {
    iap2::Frame f;
    CHECK(iap2::Frame::build(msg_id, params, f));
    Bytes csm;
    CHECK(f.encode(csm));
    dev_seq = static_cast<uint8_t>(dev_seq + 1U);
    iap2::LinkPacket pkt;
    pkt.control = iap2::kCtrlAck;
    pkt.seq = dev_seq;
    pkt.ack = ack;
    pkt.session_id = session_id;
    pkt.payload = csm;
    Bytes raw;
    CHECK(pkt.encode(raw));
    return raw;
}

TEST_CASE(safeDefaultsAndStateNames) {
    plat::CarPlayDaemonConfig dcfg;
    CHECK(!dcfg.enable_wireless);
    CHECK(!dcfg.enable_wired);
    CHECK(!dcfg.connectivity_config.enable_wireless);
    CHECK(!dcfg.connectivity_config.enable_wired);
    CHECK(!dcfg.connectivity_config.usb_host_config.detach_usbfs_driver);
    CHECK(!dcfg.connectivity_config.usb_bridge_config.detach_usbfs_driver);

    CHECK_EQ(std::string("stopped"), std::string(plat::connectivityStateName(plat::kConnStopped)));
    CHECK_EQ(std::string("waiting"), std::string(plat::connectivityStateName(plat::kConnWaiting)));
    CHECK_EQ(std::string("wireless_iap2"),
             std::string(plat::connectivityStateName(plat::kConnWirelessIap2)));
    CHECK_EQ(std::string("wireless_ap_starting"),
             std::string(plat::connectivityStateName(plat::kConnWirelessApStarting)));
    CHECK_EQ(std::string("wireless_waiting_airplay"),
             std::string(plat::connectivityStateName(plat::kConnWirelessWaitingAirPlay)));
    CHECK_EQ(std::string("wired_configuring"),
             std::string(plat::connectivityStateName(plat::kConnWiredConfiguring)));
    CHECK_EQ(std::string("wired_iap2"),
             std::string(plat::connectivityStateName(plat::kConnWiredIap2)));
    CHECK_EQ(std::string("wired_waiting_airplay"),
             std::string(plat::connectivityStateName(plat::kConnWiredWaitingAirPlay)));
    CHECK_EQ(std::string("active_session"),
             std::string(plat::connectivityStateName(plat::kConnActiveSession)));

    CHECK_EQ(std::string("none"), std::string(plat::activeTransportModeName(plat::kActiveNone)));
    CHECK_EQ(std::string("wireless"),
             std::string(plat::activeTransportModeName(plat::kActiveWireless)));
    CHECK_EQ(std::string("wired"), std::string(plat::activeTransportModeName(plat::kActiveWired)));
}

TEST_CASE(disabledTransportsStayStoppedWithoutErrors) {
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener listener;
    conn.setListener(&listener);

    plat::CarPlayConnectivityConfig ccfg;
    CHECK(conn.start(server, ap_cfg, id, ccfg));
    CHECK(!conn.isStarted());
    CHECK_EQ(plat::kConnStopped, conn.state());
    CHECK_EQ(plat::kActiveNone, conn.activeTransport());
    CHECK(listener.errors.empty());

    // AirPlay session notifications are safe no-ops when connectivity is stopped.
    conn.onAirPlaySessionStarted();
    conn.onAirPlaySessionEnded();
    CHECK_EQ(plat::kConnStopped, conn.state());

    conn.stop();
    server.stop();
}

TEST_CASE(unavailableAuthProviderFailsAuthCleanly) {
    g_fake_now_ns = 10000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener listener;
    MockBtTransport mock_bt;
    conn.setListener(&listener);
    conn.setBtTransportForTest(&mock_bt);
    // Intentionally leave iap2 AuthProvider unset (NULL -> UnavailableAuthProvider).

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = true;
    ccfg.iap2_tick_interval_ms = 0;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK(conn.isStarted());
    CHECK_EQ(plat::kConnWaiting, conn.state());
    CHECK_EQ(1, mock_bt.start_calls);

    plat::BtAddr peer;
    REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:01", peer));
    mock_bt.connectPeer(peer);
    CHECK_EQ(plat::kConnWirelessIap2, conn.state());

    // Drive iAP2 detect + SYN/ACK + RequestAuthCert (0xAA00).
    Bytes detect(iap2::kDetectSequence, iap2::kDetectSequence + iap2::kDetectSequenceBytes);
    mock_bt.rx(detect);
    CHECK(mock_bt.tx.size() > iap2::kDetectSequenceBytes);
    // Extract accessory SYN seq from tx.
    const size_t syn_off = iap2::kDetectSequenceBytes;
    iap2::LinkPacket acc_syn;
    REQUIRE(iap2::LinkPacket::decode(&mock_bt.tx[syn_off], mock_bt.tx.size() - syn_off, acc_syn));

    iap2::SynPayload dev_syn;
    dev_syn.sessions.push_back(iap2::SynSession(10U, iap2::kSessionTypeControl, 2U));
    iap2::LinkPacket syn_ack;
    syn_ack.control = static_cast<uint8_t>(iap2::kCtrlSyn | iap2::kCtrlAck);
    syn_ack.seq = 50U;
    syn_ack.ack = acc_syn.seq;
    REQUIRE(dev_syn.encode(syn_ack.payload));
    Bytes raw_syn_ack;
    REQUIRE(syn_ack.encode(raw_syn_ack));
    mock_bt.rx(raw_syn_ack);

    uint8_t dev_seq = 50U;
    const Bytes req_cert = buildPeerFramePacket(dev_seq, acc_syn.seq, 10U,
                                                iap2::msg::kRequestAuthenticationCertificate);
    mock_bt.rx(req_cert);

    // UnavailableAuthProvider returns false -> connectivity tears down cleanly back to kConnWaiting!
    CHECK_EQ(plat::kConnWaiting, conn.state());
    CHECK_EQ(plat::kActiveNone, conn.activeTransport());
    CHECK_EQ(1, mock_bt.disconnect_calls);
    CHECK_EQ(1ULL, conn.failureTeardowns());

    conn.stop();
    CHECK_EQ(plat::kConnStopped, conn.state());
    CHECK_EQ(1, mock_bt.stop_calls);
    server.stop();
}

// alpha.9: the HU's ip6tables policy is DROP with nothing accepted on wlan0, so wireless CarPlay
// (AirPlay over IPv6 link-local on the car AP) needs the same scoped hole as carplay0, on the
// active AP interface, in its own chains, removed on teardown and at stop().
TEST_CASE(wirelessSessionOpensAndClosesApFirewallHole) {
    g_fake_now_ns = 20000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener listener;
    MockBtTransport mock_bt;
    MockAuthProvider mock_auth;
    MockWlanCtrl mock_wlan;
    MockApReader mock_ap_reader;
    MockHostapdCtrl mock_ctrl;

    fake_netfilter::FakeNetfilter nf;
    nf.loadBmwVisit7();
    const std::string bmw = nf.dumpS();
    nf.chains["ENTRYCARPLAY_WIN"];  // stale chain from a crashed run
    conn.setFirewallExecOpsForTest(&nf);
    conn.setListener(&listener);
    conn.setBtTransportForTest(&mock_bt);
    conn.setIap2AuthProvider(&mock_auth);
    conn.wifiAp().setWlanControllerForTest(&mock_wlan);
    conn.wifiAp().setAccessPointReaderForTest(&mock_ap_reader);
    conn.wifiAp().setHostapdCtrlForTest(&mock_ctrl);
    conn.wifiAp().setNativeCapabilityForTest(1);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = true;
    ccfg.iap2_tick_interval_ms = 20;
    ccfg.handoff_timeout_ms = 200;
    ccfg.start_mdns_on_wireless = false;
    ccfg.wifi_ap_config.backend = plat::kWifiApBackendNative;
    CHECK(!ccfg.wireless_firewall_config.enabled);  // library default off; carplay.conf enables it
    CHECK_EQ(std::string("ENTRYCARPLAY_WIN"), ccfg.wireless_firewall_config.chain_in);
    CHECK_EQ(std::string("ENTRYCARPLAY_WOUT"), ccfg.wireless_firewall_config.chain_out);
    CHECK(ccfg.wireless_firewall_config.ipv4);
    ccfg.wireless_firewall_config.enabled = true;
    ccfg.wireless_firewall_config.ipv4 = false;  // one fake table
    ccfg.wireless_firewall_config.ip6tables_path = "/bin/sh";  // never executed (fake ops)
    ccfg.handoff_timeout_ms = 2000;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK(conn.wirelessFirewall() == NULL);  // created once the AP interface is known

    plat::BtAddr peer;
    REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:02", peer));
    mock_bt.connectPeer(peer);

    // Complete detect + SYN/ACK + Ident + Auth -> brings up AP -> kConnWirelessWaitingAirPlay.
    mock_bt.rx(Bytes(iap2::kDetectSequence, iap2::kDetectSequence + iap2::kDetectSequenceBytes));
    iap2::LinkPacket acc_syn;
    REQUIRE(iap2::LinkPacket::decode(&mock_bt.tx[iap2::kDetectSequenceBytes],
                                     mock_bt.tx.size() - iap2::kDetectSequenceBytes, acc_syn));
    iap2::SynPayload dev_syn;
    dev_syn.sessions.push_back(iap2::SynSession(10U, iap2::kSessionTypeControl, 2U));
    iap2::LinkPacket syn_ack;
    syn_ack.control = static_cast<uint8_t>(iap2::kCtrlSyn | iap2::kCtrlAck);
    syn_ack.seq = 10U;
    syn_ack.ack = acc_syn.seq;
    REQUIRE(dev_syn.encode(syn_ack.payload));
    Bytes raw_syn_ack;
    REQUIRE(syn_ack.encode(raw_syn_ack));
    mock_bt.rx(raw_syn_ack);

    uint8_t dev_seq = 10U;
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kStartIdentification));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kIdentificationAccepted));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kRequestAuthenticationCertificate));
    iap2::ParameterList chal;
    chal.addRaw(iap2::param::kAuthChallengeData, Bytes(16U, 0x11U));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U,
                                    iap2::msg::kRequestAuthenticationChallengeResponse, chal));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kAuthenticationSucceeded));

    CHECK_EQ(plat::kConnWirelessWaitingAirPlay, conn.state());
    CHECK_EQ(plat::kWifiApRunning, conn.wifiAp().state());
    REQUIRE(conn.wirelessFirewall() != NULL);
    for (int i = 0; i < 40; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen),
             static_cast<int>(conn.wirelessFirewall()->state()));
    CHECK_EQ(std::string("-j ENTRYCARPLAY_WIN"), nf.chains["INPUT"][0]);
    CHECK_EQ(1U, nf.countRule("INPUT", "-j ENTRYCARPLAY_WIN"));
    CHECK_EQ(1U, nf.countRule("OUTPUT", "-j ENTRYCARPLAY_WOUT"));
    CHECK_EQ(1U, nf.countRule("ENTRYCARPLAY_WIN", "-i wlan0 -j ACCEPT"));
    CHECK_EQ(1U, nf.countRule("ENTRYCARPLAY_WOUT", "-o wlan0 -j ACCEPT"));
    CHECK_EQ(0U, nf.countRule("INPUT", "-j ENTRYCARPLAY_IN"));  // the wired hole stays closed

    // Handoff timeout -> wireless teardown closes the hole (no linger).
    for (int i = 0; i < 260; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK_EQ(plat::kWifiApStopped, conn.wifiAp().state());
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed),
             static_cast<int>(conn.wirelessFirewall()->state()));
    CHECK_EQ(bmw, nf.dumpS());
    CHECK(nf.policy_changes.empty());

    conn.stop();
    CHECK(conn.wirelessFirewall() == NULL);
    CHECK_EQ(bmw, nf.dumpS());
    server.stop();
}

TEST_CASE(wirelessHandoffTimeoutTearsDownApAndReturnsToWaiting) {
    g_fake_now_ns = 20000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener listener;
    MockBtTransport mock_bt;
    MockAuthProvider mock_auth;
    MockWlanCtrl mock_wlan;
    MockApReader mock_ap_reader;
    MockHostapdCtrl mock_ctrl;

    conn.setListener(&listener);
    conn.setBtTransportForTest(&mock_bt);
    conn.setIap2AuthProvider(&mock_auth);
    conn.wifiAp().setWlanControllerForTest(&mock_wlan);
    conn.wifiAp().setAccessPointReaderForTest(&mock_ap_reader);
    conn.wifiAp().setHostapdCtrlForTest(&mock_ctrl);
    conn.wifiAp().setNativeCapabilityForTest(1);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = true;
    ccfg.iap2_tick_interval_ms = 20;
    ccfg.handoff_timeout_ms = 200;
    ccfg.start_mdns_on_wireless = false;
    ccfg.wifi_ap_config.backend = plat::kWifiApBackendNative;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));

    plat::BtAddr peer;
    REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:02", peer));
    mock_bt.connectPeer(peer);

    // Complete detect + SYN/ACK + Ident + Auth -> brings up AP -> kConnWirelessWaitingAirPlay.
    mock_bt.rx(Bytes(iap2::kDetectSequence, iap2::kDetectSequence + iap2::kDetectSequenceBytes));
    iap2::LinkPacket acc_syn;
    REQUIRE(iap2::LinkPacket::decode(&mock_bt.tx[iap2::kDetectSequenceBytes],
                                     mock_bt.tx.size() - iap2::kDetectSequenceBytes, acc_syn));
    iap2::SynPayload dev_syn;
    dev_syn.sessions.push_back(iap2::SynSession(10U, iap2::kSessionTypeControl, 2U));
    iap2::LinkPacket syn_ack;
    syn_ack.control = static_cast<uint8_t>(iap2::kCtrlSyn | iap2::kCtrlAck);
    syn_ack.seq = 10U;
    syn_ack.ack = acc_syn.seq;
    REQUIRE(dev_syn.encode(syn_ack.payload));
    Bytes raw_syn_ack;
    REQUIRE(syn_ack.encode(raw_syn_ack));
    mock_bt.rx(raw_syn_ack);

    uint8_t dev_seq = 10U;
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kStartIdentification));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kIdentificationAccepted));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kRequestAuthenticationCertificate));
    iap2::ParameterList chal;
    chal.addRaw(iap2::param::kAuthChallengeData, Bytes(16U, 0x11U));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U,
                                    iap2::msg::kRequestAuthenticationChallengeResponse, chal));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kAuthenticationSucceeded));

    CHECK_EQ(plat::kConnWirelessWaitingAirPlay, conn.state());
    CHECK_EQ(plat::kWifiApRunning, conn.wifiAp().state());
    CHECK_EQ(1, mock_wlan.enable_calls);
    CHECK(!conn.wirelessWifiFailed());

    // Advance fake clock past handoff_timeout_ms (200 ms) and pump reactor timer -> AP must be restored!
    g_fake_now_ns += 250LL * 1000000LL;
    reactor.runOnce(0);

    CHECK_EQ(plat::kConnWaiting, conn.state());
    CHECK_EQ(plat::kActiveNone, conn.activeTransport());
    CHECK_EQ(plat::kWifiApStopped, conn.wifiAp().state());
    CHECK_EQ(1, mock_wlan.restore_calls);
    CHECK_EQ(1ULL, conn.failureTeardowns());
    // CarPlay never ran: the calls go on, but are not counted anew.
    CHECK(!mock_bt.calls_paused);
    CHECK_EQ(0, mock_bt.fresh_calls);
    CHECK(conn.wirelessWifiFailed());

    // The next attempt does not hide it; a session that starts does.
    mock_bt.connectPeer(peer);
    CHECK(conn.wirelessWifiFailed());
    conn.onAirPlaySessionStarted();
    CHECK(!conn.wirelessWifiFailed());

    conn.stop();
    server.stop();
}

TEST_CASE(wirelessWithoutWifiAccessPointIsReported) {
    g_fake_now_ns = 20000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener listener;
    MockBtTransport mock_bt;
    MockAuthProvider mock_auth;
    MockWlanCtrl mock_wlan;
    mock_wlan.enable_ok = false;
    MockApReader mock_ap_reader;
    MockHostapdCtrl mock_ctrl;

    conn.setListener(&listener);
    conn.setBtTransportForTest(&mock_bt);
    conn.setIap2AuthProvider(&mock_auth);
    conn.wifiAp().setWlanControllerForTest(&mock_wlan);
    conn.wifiAp().setAccessPointReaderForTest(&mock_ap_reader);
    conn.wifiAp().setHostapdCtrlForTest(&mock_ctrl);
    conn.wifiAp().setNativeCapabilityForTest(1);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = true;
    ccfg.iap2_tick_interval_ms = 20;
    ccfg.handoff_timeout_ms = 200;
    ccfg.start_mdns_on_wireless = false;
    ccfg.wifi_ap_config.backend = plat::kWifiApBackendNative;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));

    plat::BtAddr peer;
    REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:02", peer));
    mock_bt.connectPeer(peer);

    // Complete detect + SYN/ACK + Ident + Auth -> brings up AP -> kConnWirelessWaitingAirPlay.
    mock_bt.rx(Bytes(iap2::kDetectSequence, iap2::kDetectSequence + iap2::kDetectSequenceBytes));
    iap2::LinkPacket acc_syn;
    REQUIRE(iap2::LinkPacket::decode(&mock_bt.tx[iap2::kDetectSequenceBytes],
                                     mock_bt.tx.size() - iap2::kDetectSequenceBytes, acc_syn));
    iap2::SynPayload dev_syn;
    dev_syn.sessions.push_back(iap2::SynSession(10U, iap2::kSessionTypeControl, 2U));
    iap2::LinkPacket syn_ack;
    syn_ack.control = static_cast<uint8_t>(iap2::kCtrlSyn | iap2::kCtrlAck);
    syn_ack.seq = 10U;
    syn_ack.ack = acc_syn.seq;
    REQUIRE(dev_syn.encode(syn_ack.payload));
    Bytes raw_syn_ack;
    REQUIRE(syn_ack.encode(raw_syn_ack));
    mock_bt.rx(raw_syn_ack);

    uint8_t dev_seq = 10U;
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kStartIdentification));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kIdentificationAccepted));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kRequestAuthenticationCertificate));
    iap2::ParameterList chal;
    chal.addRaw(iap2::param::kAuthChallengeData, Bytes(16U, 0x11U));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U,
                                    iap2::msg::kRequestAuthenticationChallengeResponse, chal));
    mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kAuthenticationSucceeded));

    CHECK_EQ(1, mock_wlan.enable_calls);
    CHECK_EQ(plat::kConnWaiting, conn.state());
    CHECK_EQ(plat::kActiveNone, conn.activeTransport());
    CHECK(conn.wirelessWifiFailed());

    conn.stop();
    server.stop();
}

class FakeGateSppMemory : public plat::SppMemoryBackend {
public:
    FakeGateSppMemory()
        : open_calls(0),
          is_open_(false),
          pid_(777),
          base_(0x10000000U),
          identity_("999999") {
        layout_.app = 0x20000U;
        layout_.info = 0x24000U;
        layout_.connections = 0x25000U;
        layout_.app_got = 0x1000U;
        layout_.info_got = 0x1004U;
        layout_.connections_got = 0x1008U;
        mem_.assign(0x26000U, 0U);
        writeU32(layout_.app_got, base_ + layout_.app);
        writeU32(layout_.info_got, base_ + layout_.info);
        writeU32(layout_.connections_got, base_ + layout_.connections);
        setSlot(plat::kAlpsBmwAppsSlot, plat::genericSppUuidPair(), 1U, 0U);
        setSlot(plat::kAlpsNativeCarPlaySlot, plat::genericSppUuidPair(), 1U, 0U);
        setSlot(plat::kAlpsSpareSlot, plat::genericSppUuidPair(), 1U, 0U);
    }

    virtual bool openProcess(plat::SppProcessTarget& target_out, std::string* /*error_out*/) {
        ++open_calls;
        is_open_ = true;
        target_out.pid = pid_;
        target_out.base_address = base_;
        target_out.layout = layout_;
        target_out.identity = identity_;
        return true;
    }
    virtual void closeProcess() { is_open_ = false; }
    virtual bool isOpen() const { return is_open_; }
    virtual bool readStartIdentity(int req_pid, std::string& identity_out) {
        if (req_pid != pid_) return false;
        identity_out = identity_;
        return true;
    }
    virtual bool readBytes(uint32_t address, void* out, size_t len) {
        if (!is_open_ || address < base_) return false;
        const uint32_t rel = address - base_;
        if (rel >= mem_.size() || len > mem_.size() - rel) return false;
        memcpy(out, &mem_[rel], len);
        return true;
    }
    virtual void sleepMs(uint32_t /*ms*/) {}

    void writeU32(uint32_t rel, uint32_t v) {
        mem_[rel + 0U] = static_cast<uint8_t>(v & 0xffU);
        mem_[rel + 1U] = static_cast<uint8_t>((v >> 8) & 0xffU);
        mem_[rel + 2U] = static_cast<uint8_t>((v >> 16) & 0xffU);
        mem_[rel + 3U] = static_cast<uint8_t>((v >> 24) & 0xffU);
    }

    void setSlot(unsigned slot, const Bytes& uuid_pair, uint32_t app_state, uint32_t conn_flag) {
        writeU32(layout_.app + plat::kAlpsAppStateOffset + slot * 4U, app_state);
        uint8_t* rec = &mem_[layout_.app + plat::kAlpsAppRecordOffset + slot * plat::kAlpsAppRecordStride];
        memset(rec, 0, plat::kAlpsAppRecordStride);
        uint8_t* inf = &mem_[layout_.info + slot * plat::kAlpsSppInfoStride];
        memset(inf, 0, plat::kAlpsSppInfoStride);
        uint8_t* conn = &mem_[layout_.connections + slot * plat::kAlpsSppConnectedStride];
        memset(conn, 0, plat::kAlpsSppConnectedStride);
        conn[0] = conn_flag ? 1U : 0U;

        static const size_t kLen[4] = {0U, 2U, 4U, 16U};
        static const uint8_t kTag[4] = {0U, 1U, 2U, 4U};
        size_t pos = 0U;
        for (unsigned i = 0U; i < 2U && pos < uuid_pair.size(); ++i) {
            const uint8_t kind = uuid_pair[pos++];
            if (kind < 1U || kind > 3U || kLen[kind] > uuid_pair.size() - pos) return;
            rec[32U + i] = kind;
            memcpy(rec + 16U * i, &uuid_pair[pos], kLen[kind]);
            const unsigned tag_off = (i == 0U) ? 38U : 55U;
            const unsigned dat_off = (i == 0U) ? 39U : 56U;
            inf[tag_off] = kTag[kind];
            memcpy(inf + dat_off, &uuid_pair[pos], kLen[kind]);
            pos += kLen[kind];
        }
    }

    int open_calls;
    bool is_open_;
    int pid_;
    uint32_t base_;
    plat::SppLayout layout_;
    std::string identity_;
    Bytes mem_;
};

class FakeGateBtSocketOps : public plat::BtSocketOps {
public:
    FakeGateBtSocketOps() : create_calls(0), bound_channel(5U) {}

    virtual plat::SocketHandle createRfcommSocket(int& err_out) {
        ++create_calls;
        err_out = 0;
        return plat::socketOpen(plat::Address::kIPv4, plat::kSockStream);
    }
    virtual bool bindRfcomm(plat::SocketHandle /*fd*/,
                            const plat::BtAddr& /*addr*/,
                            uint8_t channel,
                            int& err_out) {
        if (channel != 0U) {
            bound_channel = channel;
        }
        err_out = 0;
        return true;
    }
    virtual bool getRfcommChannel(plat::SocketHandle /*fd*/,
                                  uint8_t& channel_out,
                                  int& err_out) {
        channel_out = bound_channel;
        err_out = 0;
        return true;
    }
    virtual bool listenSocket(plat::SocketHandle /*fd*/, int /*backlog*/, int& err_out) {
        err_out = 0;
        return true;
    }
    virtual plat::IoStatus acceptRfcomm(plat::SocketHandle /*listen_fd*/,
                                        plat::SocketHandle& client_fd_out,
                                        plat::BtAddr& /*peer_addr_out*/,
                                        uint8_t& /*peer_channel_out*/,
                                        int& err_out) {
        client_fd_out = plat::kInvalidSocket;
        err_out = 0;
        return plat::kIoWouldBlock;
    }
    virtual plat::IoStatus recvBytes(plat::SocketHandle /*fd*/,
                                     uint8_t* /*buf*/,
                                     size_t /*cap*/,
                                     size_t& got_out,
                                     int& err_out) {
        got_out = 0;
        err_out = 0;
        return plat::kIoWouldBlock;
    }
    virtual plat::IoStatus sendBytes(plat::SocketHandle /*fd*/,
                                     const uint8_t* /*data*/,
                                     size_t /*len*/,
                                     size_t& sent_out,
                                     int& err_out) {
        sent_out = 0;
        err_out = 0;
        return plat::kIoWouldBlock;
    }
    virtual void closeSocket(plat::SocketHandle fd) {
        plat::socketClose(fd);
    }
    virtual std::string errorString(int err) const {
        return plat::socketErrorString(err);
    }

    int create_calls;
    uint8_t bound_channel;
};

class FakeGateUsbHost : public plat::UsbHostInterface {
public:
    FakeGateUsbHost() : started(false) {}
    virtual bool start(plat::Reactor&, plat::UsbHostListener*) { started = true; return true; }
    virtual void stop() { started = false; }
    virtual bool isDeviceOpen() const { return false; }
    virtual const plat::UsbDeviceInfo& currentDevice() const { return info_; }
    virtual const carplay::usb::DeviceDescriptor& deviceDescriptor() const { return dev_desc_; }
    virtual const std::vector<carplay::usb::ConfigurationDescriptor>& configurations() const {
        return configs_;
    }
    virtual bool setConfiguration(uint8_t) { return true; }
    virtual bool switchConfiguration(uint8_t, uint8_t, bool, bool,
                                     plat::UsbClaimStatus& status_out,
                                     std::string& driver_out) {
        status_out = plat::kUsbClaimOk;
        driver_out.clear();
        return true;
    }
    virtual bool claimInterface(uint8_t, bool) { return true; }
    virtual bool claimInterfaceWithStatus(uint8_t, bool, bool,
                                          plat::UsbClaimStatus& status_out,
                                          std::string& driver_out) {
        status_out = plat::kUsbClaimOk;
        driver_out.clear();
        return true;
    }
    virtual bool releaseInterface(uint8_t) { return true; }
    virtual bool setInterface(uint8_t, uint8_t) { return true; }
    virtual bool resetDevice() { return true; }
    virtual bool controlTransfer(uint8_t, uint8_t, uint16_t, uint16_t, Bytes&, uint32_t, int*) { return true; }
    virtual bool readStringDescriptor(uint8_t, std::string&) { return false; }
    virtual bool queryActiveConfiguration(uint8_t& out) { out = 0U; return true; }
    virtual bool queryAppleUsbMode(Bytes&) { return false; }
    virtual bool requestCarPlayModeSwitch(const plat::AppleCarPlaySwitchRequest&) { return true; }
    virtual uint64_t submitBulkIn(uint8_t, size_t, void*) { return 0U; }
    virtual uint64_t submitBulkOut(uint8_t, const uint8_t*, size_t, bool, void*) { return 0U; }
    virtual bool discardUrb(uint64_t) { return true; }
    virtual void ignoreCurrentDevice() {}
    virtual void closeCurrentDevice() {}
    bool started;
    plat::UsbDeviceInfo info_;
    carplay::usb::DeviceDescriptor dev_desc_;
    std::vector<carplay::usb::ConfigurationDescriptor> configs_;
};

class FakeGateTapPort : public plat::TapPortInterface {
public:
    virtual bool open(plat::Reactor&, plat::TapListener*) { return true; }
    virtual void close() {}
    virtual bool isOpen() const { return false; }
    virtual const std::string& interfaceName() const { return name_; }
    virtual uint32_t ifIndex() const { return 1U; }
    virtual void getMacAddress(uint8_t mac_out[6]) const { memset(mac_out, 0, 6U); }
    virtual plat::TapWriteResult writeFrame(const uint8_t*, size_t) { return plat::kTapWriteSent; }
    virtual bool queryIpv6LinkLocal(plat::Address&) const { return false; }
    std::string name_;
};

struct CapturedLogs {
    std::vector<std::string> lines;
    static void sink(void* ctx, plat::LogLevel /*level*/, const char* tag, const char* msg) {
        CapturedLogs* self = static_cast<CapturedLogs*>(ctx);
        self->lines.push_back(std::string(tag) + ": " + msg);
    }
    bool contains(const std::string& needle) const {
        for (size_t i = 0U; i < lines.size(); ++i) {
            if (lines[i].find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

TEST_CASE(alpsCompatGateFallsBackToRfcommOnUnknownBuildAndFailedChecks) {
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    // 1. Unknown libevo_btappl.so build (15024/480/36): must NOT open/read offsets,
    //    must log formatted report, and must fall back to kernel RFCOMM.
    {
        CapturedLogs logs;
        plat::setLogSink(&CapturedLogs::sink, &logs);

        plat::CarPlayConnectivity conn(reactor, rng);
        FakeGateSppMemory spp_mem;
        FakeGateBtSocketOps rfcomm_ops;

        plat::BtTransportCapability cap;
        cap.alps_library_present = false;
        cap.alps_detail = "unknown ALPS structure (app=15024, spp_info=480, spp_connected=36)";
        cap.alps_dbus_ready = true;
        cap.rfcomm.af_bluetooth_supported = true;
        cap.rfcomm.has_hci_device = true;
        cap.rfcomm.hci_devices.push_back("hci0");

        conn.setBtCapabilityForTest(cap);
        conn.setSppMemoryBackendForTest(&spp_mem);
        conn.setRfcommSocketOpsForTest(&rfcomm_ops);

        plat::CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = true;
        ccfg.iap2_tick_interval_ms = 0;
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));

        CHECK(conn.hasAlpsCompatReport());
        CHECK(!conn.lastAlpsCompatReport().wireless_ready);
        CHECK_EQ(plat::kCompatFail, conn.lastAlpsCompatReport().alps.level);
        CHECK_EQ(0, spp_mem.open_calls);  // Never read offsets of an unknown build!
        CHECK(conn.wirelessTransportReady());
        CHECK_EQ(plat::kBtBackendRfcomm, conn.activeBtBackend());
        CHECK_EQ(1, rfcomm_ops.create_calls);
        CHECK(logs.contains("ALPS compat gate failed"));
        CHECK(logs.contains("15024"));

        conn.stop();
        plat::setLogSink(NULL, NULL);
    }

    // 2. Known ALPS library sizes, but D-Bus/SPP check fails (alps_dbus_ready = false)
    //    with RFCOMM available -> gate rejects ALPS SPP and falls back to RFCOMM.
    {
        plat::CarPlayConnectivity conn(reactor, rng);
        FakeGateSppMemory spp_mem;
        FakeGateBtSocketOps rfcomm_ops;

        plat::BtTransportCapability cap;
        cap.alps_library_present = true;
        cap.alps_dbus_ready = false;
        cap.alps_detail = "dbus_service_missing";
        cap.rfcomm.af_bluetooth_supported = true;
        cap.rfcomm.has_hci_device = true;
        cap.rfcomm.hci_devices.push_back("hci0");

        conn.setBtCapabilityForTest(cap);
        conn.setSppMemoryBackendForTest(&spp_mem);
        conn.setRfcommSocketOpsForTest(&rfcomm_ops);

        plat::CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = true;
        ccfg.iap2_tick_interval_ms = 0;
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));

        CHECK(conn.hasAlpsCompatReport());
        CHECK(!conn.lastAlpsCompatReport().wireless_ready);
        CHECK_EQ(plat::kCompatFail, conn.lastAlpsCompatReport().spp.level);
        CHECK(conn.wirelessTransportReady());
        CHECK_EQ(plat::kBtBackendRfcomm, conn.activeBtBackend());
        CHECK_EQ(1, rfcomm_ops.create_calls);

        conn.stop();
    }

    // 3. Slot 5 busy & slot 0 protected -> alps/uuid checks fail; with RFCOMM absent,
    //    wireless is disabled cleanly while wired USB still starts.
    {
        plat::CarPlayConnectivity conn(reactor, rng);
        FakeGateSppMemory spp_mem;
        spp_mem.setSlot(plat::kAlpsSpareSlot, plat::genericSppUuidPair(), 2U, 1U);  // busy
        FakeGateUsbHost fake_usb;
        FakeGateTapPort fake_tap;

        plat::BtTransportCapability cap;
        cap.alps_library_present = true;
        cap.alps_dbus_ready = true;
        cap.rfcomm.af_bluetooth_supported = false;
        cap.rfcomm.has_hci_device = false;

        conn.setBtCapabilityForTest(cap);
        conn.setSppMemoryBackendForTest(&spp_mem);
        conn.setUsbHostForTest(&fake_usb);
        conn.setTapPortForTest(&fake_tap);

        plat::CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = true;
        ccfg.enable_wired = true;
        ccfg.iap2_tick_interval_ms = 0;
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));

        CHECK(conn.hasAlpsCompatReport());
        CHECK(!conn.lastAlpsCompatReport().wireless_ready);
        CHECK_EQ(plat::kCompatFail, conn.lastAlpsCompatReport().alps.level);
        CHECK_EQ(plat::kCompatFail, conn.lastAlpsCompatReport().uuid.level);
        CHECK(!conn.wirelessTransportReady());
        CHECK_EQ(plat::kBtBackendNone, conn.activeBtBackend());
        CHECK(conn.btTransport() == NULL);
        CHECK(conn.wiredTransportReady());
        CHECK(fake_usb.started);

        conn.stop();
    }

    server.stop();
}

TEST_CASE(wiredOnlyModeRunsAlpsCompatAsInformational) {
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    CapturedLogs logs;
    plat::setLogSink(&CapturedLogs::sink, &logs);

    plat::CarPlayConnectivity conn(reactor, rng);
    FakeGateSppMemory spp_mem;
    FakeGateUsbHost fake_usb;
    FakeGateTapPort fake_tap;

    plat::BtTransportCapability cap;
    cap.alps_library_present = false;
    cap.alps_detail = "unknown ALPS structure (app=15024, spp_info=480, spp_connected=36)";
    cap.alps_dbus_ready = false;
    cap.rfcomm.af_bluetooth_supported = false;
    cap.rfcomm.has_hci_device = false;

    conn.setBtCapabilityForTest(cap);
    conn.setSppMemoryBackendForTest(&spp_mem);
    conn.setUsbHostForTest(&fake_usb);
    conn.setTapPortForTest(&fake_tap);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = false;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));

    CHECK(conn.isStarted());
    CHECK(conn.wiredTransportReady());
    CHECK(!conn.wirelessTransportReady());
    CHECK_EQ(plat::kBtBackendNone, conn.activeBtBackend());
    CHECK_EQ(0, spp_mem.open_calls);
    CHECK(conn.hasAlpsCompatReport());
    CHECK(conn.lastAlpsCompatReport().usb_mode);
    CHECK_EQ(plat::kCompatInfo, conn.lastAlpsCompatReport().alps.level);
    CHECK_EQ(plat::kCompatInfo, conn.lastAlpsCompatReport().spp.level);
    CHECK(logs.contains("wired-only informational"));
    CHECK(logs.contains("usb_mode=yes"));

    conn.stop();
    plat::setLogSink(NULL, NULL);
    server.stop();
}

class StopOnErrorListener : public plat::CarPlayConnectivityListener {
public:
    explicit StopOnErrorListener(plat::CarPlayConnectivity* conn)
        : conn_(conn), stop_on_error(false), stop_on_creds(false), errors(0), creds(0) {}

    virtual void onConnectivityError(const std::string& /*reason*/) {
        ++errors;
        if (stop_on_error && conn_ != NULL) {
            conn_->stop();
        }
    }
    virtual void onWirelessCredentialsReady(const plat::WifiCredentials& /*c*/) {
        ++creds;
        if (stop_on_creds && conn_ != NULL) {
            conn_->stop();
        }
    }

    plat::CarPlayConnectivity* conn_;
    bool stop_on_error;
    bool stop_on_creds;
    int errors;
    int creds;
};

class FailingStartUsbHost : public FakeGateUsbHost {
public:
    virtual bool start(plat::Reactor&, plat::UsbHostListener*) {
        started = false;
        return false;
    }
};

class ReadyBulkUsbHost : public FakeGateUsbHost {
public:
    ReadyBulkUsbHost() : next_urb_(1U) {}
    virtual uint64_t submitBulkIn(uint8_t, size_t, void*) { return next_urb_++; }
    virtual uint64_t submitBulkOut(uint8_t, const uint8_t*, size_t, bool, void*) { return next_urb_++; }
    uint64_t next_urb_;
};

// The car's Bluetooth can say nothing for some seconds while the head unit starts. Wireless CarPlay then stayed off
// until CarPlay was started again.
TEST_CASE(wirelessStartsOnceTheCarsBluetoothAnswers) {
    g_fake_now_ns = 30000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = true;
    ccfg.iap2_tick_interval_ms = 20;
    {
        plat::CarPlayConnectivity conn(reactor, rng);
        MockBtTransport mock_bt;
        mock_bt.failing_starts = 2;
        conn.setBtTransportForTest(&mock_bt);
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));
        CHECK(!conn.wirelessTransportReady());

        // Not while a session runs over the cable.
        conn.onAirPlaySessionStarted();
        for (int i = 0; i < 40; ++i) {
            g_fake_now_ns += 1000000000LL;
            reactor.runOnce(0);
        }
        CHECK_EQ(1, mock_bt.start_calls);
        conn.onAirPlaySessionEnded();
        for (int i = 0; i < 60; ++i) {
            g_fake_now_ns += 1000000000LL;
            reactor.runOnce(0);
        }
        CHECK(conn.wirelessTransportReady());
        CHECK_EQ(3, mock_bt.start_calls);

        plat::BtAddr peer;
        REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:03", peer));
        mock_bt.connectPeer(peer);
        CHECK(!mock_bt.tx.empty());
        conn.stop();
    }
    {
        // A Bluetooth that never answers is left alone in the end.
        plat::CarPlayConnectivity conn(reactor, rng);
        MockBtTransport mock_bt;
        mock_bt.failing_starts = 1000;
        conn.setBtTransportForTest(&mock_bt);
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));
        for (int i = 0; i < 900; ++i) {
            g_fake_now_ns += 1000000000LL;
            reactor.runOnce(0);
        }
        CHECK(!conn.wirelessTransportReady());
        CHECK_EQ(11, mock_bt.start_calls);
        conn.stop();
    }
}

TEST_CASE(waveCReviewRegressionGuards) {
    g_fake_now_ns = 30000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    // 1. Rejected BT peer while direct AirPlay is active must NOT start wireless iAP2 session.
    //    Also, wired USB arrival while direct AirPlay is active must be rejected and later restart.
    {
        plat::CarPlayConnectivity conn(reactor, rng);
        MockBtTransport mock_bt;
        ReadyBulkUsbHost fake_usb;
        FakeGateTapPort fake_tap;
        conn.setBtTransportForTest(&mock_bt);
        conn.setUsbHostForTest(&fake_usb);
        conn.setTapPortForTest(&fake_tap);

        plat::CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = true;
        ccfg.enable_wired = true;
        ccfg.iap2_tick_interval_ms = 20;
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));
        CHECK_EQ(plat::kConnWaiting, conn.state());
        CHECK(fake_usb.started);

        // Simulate direct AirPlay session active (active_mode == kActiveNone, state == kConnActiveSession).
        conn.onAirPlaySessionStarted();
        CHECK_EQ(plat::kConnActiveSession, conn.state());

        plat::BtAddr peer;
        REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:03", peer));
        mock_bt.connectPeer(peer);
        CHECK_EQ(1ULL, conn.rejectedConcurrentAttempts());
        CHECK_EQ(1, mock_bt.disconnect_calls);
        CHECK(mock_bt.tx.empty());
        REQUIRE(conn.wirelessIap2Session() != NULL);
        CHECK_EQ(carplay::iap2::kSessionIdle, conn.wirelessIap2Session()->state());

        // Wired USB interface arriving during direct AirPlay is also rejected.
        carplay::usb::ConfigurationDescriptor cfg;
        cfg.configuration_value = 1U;
        carplay::usb::InterfaceDescriptor iface;
        iface.number = 2U;
        iface.interface_class = carplay::usb::kAppleIap2Class;
        iface.interface_subclass = carplay::usb::kAppleIap2SubClass;
        iface.interface_protocol = carplay::usb::kAppleIap2Protocol;
        carplay::usb::EndpointDescriptor ep_in;
        ep_in.address = 0x81U;
        ep_in.attributes = carplay::usb::kEpTypeBulk;
        ep_in.max_packet_size = 512U;
        carplay::usb::EndpointDescriptor ep_out;
        ep_out.address = 0x01U;
        ep_out.attributes = carplay::usb::kEpTypeBulk;
        ep_out.max_packet_size = 512U;
        iface.endpoints.push_back(ep_in);
        iface.endpoints.push_back(ep_out);
        cfg.interfaces.push_back(iface);
        std::vector<carplay::usb::ConfigurationDescriptor> cfgs(1U, cfg);
        const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceArrived(
            plat::UsbDeviceInfo(), carplay::usb::DeviceDescriptor(), cfgs);
        CHECK_EQ(2ULL, conn.rejectedConcurrentAttempts());
        CHECK(!conn.wiredTransportReady());
        CHECK_EQ(plat::kConnActiveSession, conn.state());

        // Ending direct AirPlay restarts wired scanning and allows subsequent BT connect.
        conn.onAirPlaySessionEnded();
        CHECK_EQ(plat::kConnWaiting, conn.state());
        CHECK(conn.wiredTransportReady());

        mock_bt.connectPeer(peer);
        CHECK_EQ(plat::kConnWirelessIap2, conn.state());
        CHECK(!mock_bt.tx.empty());
        CHECK_EQ(carplay::iap2::kSessionDetecting, conn.wirelessIap2Session()->state());

        conn.stop();
    }

    // 2. Reentrant stop() from onConnectivityError() during teardown must stay kConnStopped.
    {
        plat::CarPlayConnectivity conn(reactor, rng);
        StopOnErrorListener listener(&conn);
        listener.stop_on_error = true;
        MockBtTransport mock_bt;
        conn.setListener(&listener);
        conn.setBtTransportForTest(&mock_bt);

        plat::CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = true;
        ccfg.iap2_tick_interval_ms = 0;
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));

        plat::BtAddr peer;
        REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:04", peer));
        mock_bt.connectPeer(peer);
        CHECK_EQ(plat::kConnWirelessIap2, conn.state());

        mock_bt.disconnect("unexpected drop");
        CHECK_EQ(1, listener.errors);
        CHECK(!conn.isStarted());
        CHECK_EQ(plat::kConnStopped, conn.state());
        CHECK_EQ(plat::kActiveNone, conn.activeTransport());
    }

    // 3. Reentrant stop() from onWirelessCredentialsReady() must stay kConnStopped.
    {
        plat::CarPlayConnectivity conn(reactor, rng);
        StopOnErrorListener listener(&conn);
        listener.stop_on_creds = true;
        MockBtTransport mock_bt;
        MockAuthProvider mock_auth;
        MockWlanCtrl mock_wlan;
        MockApReader mock_ap_reader;
        MockHostapdCtrl mock_ctrl;
        conn.setListener(&listener);
        conn.setBtTransportForTest(&mock_bt);
        conn.setIap2AuthProvider(&mock_auth);
        conn.wifiAp().setWlanControllerForTest(&mock_wlan);
        conn.wifiAp().setAccessPointReaderForTest(&mock_ap_reader);
        conn.wifiAp().setHostapdCtrlForTest(&mock_ctrl);
        conn.wifiAp().setNativeCapabilityForTest(1);

        plat::CarPlayConnectivityConfig ccfg;
        ccfg.enable_wireless = true;
        ccfg.iap2_tick_interval_ms = 0;
        ccfg.start_mdns_on_wireless = false;
        ccfg.wifi_ap_config.backend = plat::kWifiApBackendNative;
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));

        plat::BtAddr peer;
        REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:05", peer));
        mock_bt.connectPeer(peer);
        mock_bt.rx(Bytes(iap2::kDetectSequence, iap2::kDetectSequence + iap2::kDetectSequenceBytes));
        iap2::LinkPacket acc_syn;
        REQUIRE(iap2::LinkPacket::decode(&mock_bt.tx[iap2::kDetectSequenceBytes],
                                         mock_bt.tx.size() - iap2::kDetectSequenceBytes, acc_syn));
        iap2::SynPayload dev_syn;
        dev_syn.sessions.push_back(iap2::SynSession(10U, iap2::kSessionTypeControl, 2U));
        iap2::LinkPacket syn_ack;
        syn_ack.control = static_cast<uint8_t>(iap2::kCtrlSyn | iap2::kCtrlAck);
        syn_ack.seq = 12U;
        syn_ack.ack = acc_syn.seq;
        REQUIRE(dev_syn.encode(syn_ack.payload));
        Bytes raw_syn_ack;
        REQUIRE(syn_ack.encode(raw_syn_ack));
        mock_bt.rx(raw_syn_ack);

        uint8_t dev_seq = 12U;
        mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kStartIdentification));
        mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kIdentificationAccepted));
        mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kRequestAuthenticationCertificate));
        iap2::ParameterList chal;
        chal.addRaw(iap2::param::kAuthChallengeData, Bytes(16U, 0x22U));
        mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U,
                                        iap2::msg::kRequestAuthenticationChallengeResponse, chal));
        mock_bt.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kAuthenticationSucceeded));

        CHECK_EQ(1, listener.creds);
        CHECK(!conn.isStarted());
        CHECK_EQ(plat::kConnStopped, conn.state());
        CHECK_EQ(plat::kWifiApStopped, conn.wifiAp().state());
    }

    // 4. Failed wired start cleans up half-initialized bridge/session pointers.
    {
        plat::CarPlayConnectivity conn(reactor, rng);
        FailingStartUsbHost fail_usb;
        FakeGateTapPort fake_tap;
        conn.setUsbHostForTest(&fail_usb);
        conn.setTapPortForTest(&fake_tap);

        plat::CarPlayConnectivityConfig ccfg;
        ccfg.enable_wired = true;
        ccfg.iap2_tick_interval_ms = 0;
        REQUIRE(conn.start(server, ap_cfg, id, ccfg));
        CHECK(!conn.wiredTransportReady());
        CHECK(conn.usbBridge() == NULL);
        CHECK(conn.wiredIap2Session() == NULL);
        conn.stop();
    }

    server.stop();
}

class AlwaysFailControlUsbHost : public FakeGateUsbHost {
public:
    AlwaysFailControlUsbHost() : start_calls(0), stop_calls(0) {}
    virtual bool start(plat::Reactor& r, plat::UsbHostListener* l) {
        ++start_calls;
        listener_ = l;
        return FakeGateUsbHost::start(r, l);
    }
    virtual void stop() {
        ++stop_calls;
        FakeGateUsbHost::stop();
    }
    virtual bool controlTransfer(uint8_t, uint8_t, uint16_t, uint16_t, Bytes&, uint32_t, int*) {
        return false;  // force CDC-NCM GET_NTB_PARAMETERS failure on every attempt
    }
    void triggerFakeNcmArrival() {
        if (listener_ == NULL) {
            return;
        }
        carplay::usb::ConfigurationDescriptor cfg;
        cfg.configuration_value = 6U;
        // Interface 1: USBMUX (ff/fe/02)
        carplay::usb::InterfaceDescriptor mux;
        mux.number = 1U;
        mux.interface_class = carplay::usb::kAppleUsbmuxClass;
        mux.interface_subclass = carplay::usb::kAppleUsbmuxSubClass;
        mux.interface_protocol = carplay::usb::kAppleUsbmuxProtocol;
        carplay::usb::EndpointDescriptor mux_in, mux_out;
        mux_in.address = 0x85U; mux_in.attributes = carplay::usb::kEpTypeBulk; mux_in.max_packet_size = 512U;
        mux_out.address = 0x04U; mux_out.attributes = carplay::usb::kEpTypeBulk; mux_out.max_packet_size = 512U;
        mux.endpoints.push_back(mux_in);
        mux.endpoints.push_back(mux_out);
        cfg.interfaces.push_back(mux);
        // Interface 2: Apple Ethernet (ff/fd/01)
        carplay::usb::InterfaceDescriptor eth;
        eth.number = 2U;
        eth.interface_class = carplay::usb::kAppleEthernetClass;
        eth.interface_subclass = carplay::usb::kAppleEthernetSubClass;
        eth.interface_protocol = carplay::usb::kAppleEthernetProtocol;
        cfg.interfaces.push_back(eth);
        // Interface 3 & 4: CDC-NCM
        carplay::usb::InterfaceDescriptor ncm_ctrl;
        ncm_ctrl.number = 3U;
        ncm_ctrl.interface_class = carplay::usb::kClassCommunications;
        ncm_ctrl.interface_subclass = carplay::usb::kSubClassCdcNcm;
        ncm_ctrl.cdc_union.present = true;
        ncm_ctrl.cdc_union.control_interface = 3U;
        ncm_ctrl.cdc_union.subordinate_interfaces.push_back(4U);
        cfg.interfaces.push_back(ncm_ctrl);
        carplay::usb::InterfaceDescriptor ncm_data;
        ncm_data.number = 4U;
        ncm_data.alternate_setting = 1U;
        ncm_data.interface_class = carplay::usb::kClassCdcData;
        ncm_data.interface_protocol = carplay::usb::kProtocolCdcNcmData;
        carplay::usb::EndpointDescriptor ncm_in, ncm_out;
        ncm_in.address = 0x88U; ncm_in.attributes = carplay::usb::kEpTypeBulk; ncm_in.max_packet_size = 512U;
        ncm_out.address = 0x06U; ncm_out.attributes = carplay::usb::kEpTypeBulk; ncm_out.max_packet_size = 512U;
        ncm_data.endpoints.push_back(ncm_in);
        ncm_data.endpoints.push_back(ncm_out);
        cfg.interfaces.push_back(ncm_data);

        plat::UsbDeviceInfo uinfo;
        uinfo.vendor_id = carplay::usb::kAppleVendorId;
        uinfo.product_id = 0x12a8U;
        uinfo.configuration_value = 2U;
        uinfo.dev_path = dev_path;
        carplay::usb::DeviceDescriptor ddesc;
        ddesc.id_vendor = carplay::usb::kAppleVendorId;
        ddesc.id_product = 0x12a8U;
        std::vector<carplay::usb::ConfigurationDescriptor> cfgs(1U, cfg);
        listener_->onUsbDeviceArrived(uinfo, ddesc, cfgs);
    }

    plat::UsbHostListener* listener_;
    int start_calls;
    int stop_calls;
    std::string dev_path;
};

TEST_CASE(wiredRetryBackoffScheduleAndConnectivityGiveUp) {
    // 1. Pure WiredRetryBackoff schedule: 1s -> 2s -> 4s -> 8s -> 16s -> 30s -> 30s -> give up
    {
        plat::WiredRetryBackoffConfig bcfg;
        bcfg.initial_ms = 1000;
        bcfg.max_ms = 30000;
        bcfg.max_attempts = 8U;
        plat::WiredRetryBackoff backoff(bcfg);

        const int64_t expected[7] = {1000, 2000, 4000, 8000, 16000, 30000, 30000};
        for (int i = 0; i < 7; ++i) {
            int64_t delay = -1;
            CHECK(backoff.onFailure(delay));
            CHECK_EQ(expected[i], delay);
            CHECK(!backoff.exhausted());
            CHECK_EQ(static_cast<unsigned>(i + 1), backoff.attempts());
        }
        int64_t final_delay = -1;
        CHECK(!backoff.onFailure(final_delay));
        CHECK(backoff.exhausted());
        CHECK_EQ(8U, backoff.attempts());

        backoff.reset();
        CHECK(!backoff.exhausted());
        CHECK_EQ(0U, backoff.attempts());
        int64_t first_again = 0;
        CHECK(backoff.onFailure(first_again));
        CHECK_EQ(1000, first_again);
    }

    // 2. CarPlayConnectivity stops bridge during exponential backoff and gives up after N attempts
    g_fake_now_ns = 100000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener cl;
    AlwaysFailControlUsbHost fail_usb;
    FakeGateTapPort fake_tap;
    conn.setListener(&cl);
    conn.setUsbHostForTest(&fail_usb);
    conn.setTapPortForTest(&fake_tap);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_failure_retry_ms = 1000;
    ccfg.wired_failure_retry_max_ms = 4000;
    ccfg.wired_failure_max_attempts = 4U;
    // Defaults in CarPlayConnectivityConfig must enable kernel driver detach (not usbfs!)
    CHECK(ccfg.usb_host_config.detach_kernel_driver);
    CHECK(ccfg.usb_bridge_config.detach_kernel_driver);
    CHECK(!ccfg.usb_host_config.detach_usbfs_driver);
    CHECK(!ccfg.usb_bridge_config.detach_usbfs_driver);

    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK_EQ(1, fail_usb.start_calls);

    // Attempt 1 fails -> stops bridge and schedules 1000 ms timer
    fail_usb.triggerFakeNcmArrival();
    CHECK(!conn.wiredTransportReady());
    CHECK(!conn.wiredGaveUp());
    CHECK_EQ(1U, conn.wiredRetryAttempts());
    CHECK_EQ(1, fail_usb.stop_calls);

    // Before 1000 ms elapses, no restart occurs (no tight loop!)
    g_fake_now_ns += 500LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(1, fail_usb.start_calls);

    // At 1000 ms -> restarts bridge (attempt 2), fails -> schedules 2000 ms
    g_fake_now_ns += 500LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(2, fail_usb.start_calls);
    fail_usb.triggerFakeNcmArrival();
    CHECK_EQ(2U, conn.wiredRetryAttempts());
    CHECK(!conn.wiredGaveUp());

    // Before 2000 ms -> still stopped
    g_fake_now_ns += 1500LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(2, fail_usb.start_calls);

    // At 2000 ms -> restarts bridge (attempt 3), fails -> schedules 4000 ms (capped)
    g_fake_now_ns += 500LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(3, fail_usb.start_calls);
    fail_usb.triggerFakeNcmArrival();
    CHECK_EQ(3U, conn.wiredRetryAttempts());
    CHECK(!conn.wiredGaveUp());

    // At 4000 ms -> restarts bridge (attempt 4), fails -> gives up!
    g_fake_now_ns += 4000LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(4, fail_usb.start_calls);
    fail_usb.triggerFakeNcmArrival();
    CHECK_EQ(4U, conn.wiredRetryAttempts());
    CHECK(conn.wiredGaveUp());
    CHECK(!conn.wiredTransportReady());

    // Advancing time further must NOT restart again
    g_fake_now_ns += 60000LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(4, fail_usb.start_calls);

    // Restarting connectivity (stop -> start) clears wiredGaveUp and resets backoff.
    conn.stop();
    CHECK(!conn.wiredGaveUp());
    CHECK_EQ(0U, conn.wiredRetryAttempts());
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK(!conn.wiredGaveUp());
    CHECK_EQ(5, fail_usb.start_calls);

    // Trigger 1 failure, then stop() mid-backoff to verify timer cleanup (advancing time must not fire).
    fail_usb.triggerFakeNcmArrival();
    CHECK_EQ(1U, conn.wiredRetryAttempts());
    conn.stop();
    g_fake_now_ns += 10000LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(5, fail_usb.start_calls);

    server.stop();
}


class OwnNodeOps : public plat::UsbNodeOps {
public:
    OwnNodeOps() : resets(0), restores(0) {}
    virtual plat::UsbNodeStat statNode(const std::string& path) {
        plat::UsbNodeStat st;
        if (path != node) {
            st.err = 2;
            return st;
        }
        st.ok = true;
        st.mode = 0600U;
        return st;
    }
    virtual bool restoreNode(const std::string&, unsigned, unsigned, unsigned, std::string&) {
        ++restores;
        return true;
    }
    virtual bool resetNode(const std::string&, std::string&) {
        ++resets;
        return true;
    }
    std::string node;
    int resets;
    int restores;
};

TEST_CASE(wiredUsbOwnFlagSurvivesRetriesAndIsReleasedOnGiveUpAndStop) {
#ifndef _WIN32
    char tmpl[] = "/tmp/carplay_conn_own_XXXXXX";
    char* root = mkdtemp(tmpl);
    REQUIRE(root != NULL);
    const std::string flag = std::string(root) + "/entry-carplayd-usbown";

    g_fake_now_ns = 200000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener cl;
    AlwaysFailControlUsbHost fail_usb;
    fail_usb.dev_path = "/dev/bus/usb/003/007";
    FakeGateTapPort fake_tap;
    OwnNodeOps ops;
    ops.node = fail_usb.dev_path;
    conn.setListener(&cl);
    conn.setUsbHostForTest(&fail_usb);
    conn.setTapPortForTest(&fake_tap);
    conn.setUsbNodeOpsForTest(&ops);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_failure_retry_ms = 1000;
    ccfg.wired_failure_retry_max_ms = 1000;
    ccfg.wired_failure_max_attempts = 2U;
    ccfg.usb_own_flag_path = flag;
    ccfg.usb_own_return = plat::kUsbOwnReturnReset;

    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK(conn.usbOwnIsolation().enabled());
    CHECK(access(flag.c_str(), F_OK) != 0);  // nothing before a device

    // Attempt 1: the phone arrives in CarPlay mode; the flag is taken before SET_CONFIGURATION,
    // the NCM setup fails, the bridge stops for the retry and the flag stays.
    fail_usb.triggerFakeNcmArrival();
    CHECK_EQ(1, fail_usb.stop_calls);
    CHECK(!conn.wiredGaveUp());
    CHECK(access(flag.c_str(), F_OK) == 0);
    CHECK(conn.usbOwnIsolation().held());
    CHECK_EQ(0, ops.resets);

    // Attempt 2 fails -> give up -> flag removed and the iPhone handed back (one reset).
    g_fake_now_ns += 1000LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(2, fail_usb.start_calls);
    fail_usb.triggerFakeNcmArrival();
    CHECK(conn.wiredGaveUp());
    CHECK(access(flag.c_str(), F_OK) != 0);
    CHECK(!conn.usbOwnIsolation().held());
    CHECK_EQ(1, ops.resets);

    // A new start re-arms it; stop() (STOP / SIGTERM / daemon exit) releases it again.
    conn.stop();
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    fail_usb.triggerFakeNcmArrival();
    CHECK(access(flag.c_str(), F_OK) == 0);
    conn.stop();
    CHECK(access(flag.c_str(), F_OK) != 0);
    CHECK_EQ(2, ops.resets);

    // Disabled (usb_own_isolate=0): never created.
    ccfg.usb_own_flag_path.clear();
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK(!conn.usbOwnIsolation().enabled());
    fail_usb.triggerFakeNcmArrival();
    CHECK(access(flag.c_str(), F_OK) != 0);
    conn.stop();
    CHECK_EQ(2, ops.resets);

    server.stop();
    rmdir(root);
#endif
}


// alpha.11: a USB host whose configuration switch loses the iPhone (bus-level drop-off).
class LeftBusUsbHost : public AlwaysFailControlUsbHost {
public:
    virtual bool switchConfiguration(uint8_t, uint8_t, bool, bool,
                                     plat::UsbClaimStatus& status_out,
                                     std::string& driver_out) {
        status_out = plat::kUsbClaimConfigNotApplied;
        driver_out.clear();
        return false;
    }
    virtual bool lastSwitchLeftBus() const { return true; }
};

class FakePresenceProbe : public plat::UsbPresenceProbe {
public:
    FakePresenceProbe() : calls(0) {}
    virtual std::string appleDeviceSignature() {
        ++calls;
        return sig;
    }
    std::string sig;
    int calls;
};

TEST_CASE(wiredBusDropsDoNotGiveUpAndFastReattachRetriesOnNewDevice) {
    CHECK(plat::CarPlayConnectivity::isWiredBusDropReason(
        "USB bridge error: consecutive USB URB errors exceeded threshold"));
    CHECK(plat::CarPlayConnectivity::isWiredBusDropReason(
        "USB bridge error: USB SET_CONFIGURATION(6) lost: the iPhone left the bus (see usb log)"));
    CHECK(plat::CarPlayConnectivity::isWiredBusDropReason(
        "USB bridge disconnected before session ready"));
    CHECK(!plat::CarPlayConnectivity::isWiredBusDropReason(
        "USB bridge error: failed to submit initial USBMUX Bulk IN URBs"));
    CHECK(!plat::CarPlayConnectivity::isWiredBusDropReason(
        "USB bridge error: USB SET_CONFIGURATION(6) not applied by the kernel"));

    g_fake_now_ns = 300000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener cl;
    LeftBusUsbHost usb;
    FakeGateTapPort fake_tap;
    FakePresenceProbe probe;
    probe.sig = "3-1@3/80";
    conn.setListener(&cl);
    conn.setUsbHostForTest(&usb);
    conn.setTapPortForTest(&fake_tap);
    conn.setUsbPresenceProbeForTest(&probe);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_failure_retry_ms = 1000;
    ccfg.wired_failure_retry_max_ms = 30000;
    ccfg.wired_failure_max_attempts = 2U;  // a protocol failure would give up on the 2nd attempt
    CHECK_EQ(1000, static_cast<int>(ccfg.wired_bus_drop_retry_ms));
    CHECK_EQ(5000, static_cast<int>(ccfg.wired_bus_drop_retry_max_ms));
    CHECK(ccfg.wired_fast_reattach);
    ccfg.wired_available_current_ma = 1000U;  // carplay.conf wired_available_current_ma
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK_EQ(1, usb.start_calls);
    REQUIRE(conn.wiredIap2Session() != NULL);
    CHECK_EQ(1000U, static_cast<unsigned>(conn.wiredIap2Session()->config().wired_available_current_ma));

    // 1. Eight drop-offs in a row: never gives up, never uses the protocol budget, and the wait
    //    is capped at 5 s (1, 2, 4, 5, 5, ... s). The presence probe keeps reporting the same
    //    device, so only the backoff timer restarts the bridge.
    const int64_t expected[8] = {1000, 2000, 4000, 5000, 5000, 5000, 5000, 5000};
    for (int i = 0; i < 8; ++i) {
        usb.triggerFakeNcmArrival();
        CHECK(!conn.wiredGaveUp());
        CHECK_EQ(0U, conn.wiredRetryAttempts());
        CHECK_EQ(static_cast<unsigned>(i + 1), conn.wiredBusDropRetries());
        const int starts = usb.start_calls;
        g_fake_now_ns += (expected[i] - 1) * 1000000LL;
        reactor.runOnce(0);
        CHECK_EQ(starts, usb.start_calls);  // not yet (polls ran: same signature)
        g_fake_now_ns += 1000000LL;
        reactor.runOnce(0);
        CHECK_EQ(starts + 1, usb.start_calls);
    }
    CHECK_EQ(0ULL, conn.wiredFastReattaches());
    CHECK(probe.calls > 8);

    // 2. Fast re-attach: after a drop-off the iPhone re-enumerates (new devnum) -> the bridge
    //    restarts on the next 250 ms poll instead of after the 5 s timer. (The session ran for
    //    a while first, so the 1 s rate limit is not involved.)
    g_fake_now_ns += 2000LL * 1000000LL;
    reactor.runOnce(0);
    usb.triggerFakeNcmArrival();
    int starts = usb.start_calls;
    probe.sig = "3-1@3/83";
    g_fake_now_ns += 250LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts + 1, usb.start_calls);
    CHECK_EQ(1ULL, conn.wiredFastReattaches());

    // 3. Rate limit: a drop-off right after that restart, and another new device 250 ms later,
    //    waits until 1 s has passed since the last bridge start.
    usb.triggerFakeNcmArrival();
    starts = usb.start_calls;
    probe.sig = "3-1@3/85";
    g_fake_now_ns += 250LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts, usb.start_calls);
    g_fake_now_ns += 500LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts, usb.start_calls);
    g_fake_now_ns += 250LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts + 1, usb.start_calls);
    CHECK_EQ(2ULL, conn.wiredFastReattaches());

    // 4. Device gone, then back with the SAME signature text it had at the drop: the empty
    //    reading in between marks it as a new instance.
    g_fake_now_ns += 2000LL * 1000000LL;
    reactor.runOnce(0);
    usb.triggerFakeNcmArrival();
    starts = usb.start_calls;
    probe.sig.clear();
    g_fake_now_ns += 250LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts, usb.start_calls);  // nothing there: keep waiting
    probe.sig = "3-1@3/85";
    g_fake_now_ns += 250LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts + 1, usb.start_calls);
    CHECK_EQ(3ULL, conn.wiredFastReattaches());
    conn.stop();

    // 5. wired_fast_reattach=0: only the backoff timer restarts the bridge.
    ccfg.wired_fast_reattach = false;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    probe.sig = "3-1@3/90";
    usb.triggerFakeNcmArrival();
    starts = usb.start_calls;
    const int calls_before = probe.calls;
    probe.sig = "3-1@3/91";
    g_fake_now_ns += 500LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts, usb.start_calls);
    CHECK_EQ(calls_before, probe.calls);
    g_fake_now_ns += 500LL * 1000000LL;
    reactor.runOnce(0);
    CHECK_EQ(starts + 1, usb.start_calls);
    conn.stop();
    server.stop();
}

TEST_CASE(wiredUsbErrorsDoNotClobberActiveWirelessSession) {
    g_fake_now_ns = 100000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener cl;
    MockBtTransport mock_bt;
    AlwaysFailControlUsbHost fail_usb;
    FakeGateTapPort fake_tap;
    conn.setListener(&cl);
    conn.setBtTransportForTest(&mock_bt);
    conn.setUsbHostForTest(&fail_usb);
    conn.setTapPortForTest(&fake_tap);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = true;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_failure_retry_ms = 1000;
    ccfg.wired_failure_retry_max_ms = 4000;
    ccfg.wired_failure_max_attempts = 4U;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));

    // Bring connectivity into an active wireless AirPlay session.
    plat::BtAddr peer;
    REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:09", peer));
    mock_bt.connectPeer(peer);
    CHECK_EQ(plat::kConnWirelessIap2, conn.state());
    CHECK_EQ(plat::kActiveWireless, conn.activeTransport());
    conn.onAirPlaySessionStarted();
    CHECK_EQ(plat::kConnActiveSession, conn.state());
    CHECK_EQ(plat::kActiveWireless, conn.activeTransport());

    // A wired USB error arriving during an active wireless session must NOT drop wireless state.
    fail_usb.triggerFakeNcmArrival();
    CHECK_EQ(plat::kConnActiveSession, conn.state());
    CHECK_EQ(plat::kActiveWireless, conn.activeTransport());
    CHECK_EQ(1U, conn.wiredRetryAttempts());

    // The phone is not called into a running session, and at once after it.
    CHECK(mock_bt.calls_paused);
    CHECK_EQ(0, mock_bt.fresh_calls);
    conn.onAirPlaySessionEnded();
    CHECK_EQ(plat::kConnWaiting, conn.state());
    CHECK(!mock_bt.calls_paused);
    CHECK_EQ(1, mock_bt.fresh_calls);

    conn.stop();
    server.stop();
}


static void phoneBluetoothBackDuringSession(bool dial) {
    // The driver walks away with the phone and returns while the Wi-Fi session still stands.
    g_fake_now_ns = 100000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener cl;
    MockBtTransport mock_bt;
    conn.setListener(&cl);
    conn.setBtTransportForTest(&mock_bt);
    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wireless = true;
    ccfg.iap2_tick_interval_ms = 20;
    ccfg.alps_config.dial_phone = dial;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));

    plat::BtAddr peer;
    plat::BtAddr other;
    REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:09", peer));
    REQUIRE(plat::BtAddr::parse("AA:BB:CC:DD:EE:0A", other));
    mock_bt.connectPeer(peer);
    g_fake_now_ns += 50LL * 1000000LL;
    reactor.runOnce(0);
    conn.onAirPlaySessionStarted();
    CHECK_EQ(plat::kConnActiveSession, conn.state());
    CHECK_EQ(0, mock_bt.return_calls);
    conn.setPhonePlaying(true);
    CHECK(mock_bt.phone_playing);

    mock_bt.disconnect("out of range");
    CHECK_EQ(plat::kConnActiveSession, conn.state());
    CHECK_EQ(1, mock_bt.return_calls);
    g_fake_now_ns += 100000LL * 1000000LL;
    reactor.runOnce(0);

    // Somebody else's phone does not end the session.
    mock_bt.connectPeer(other);
    CHECK_EQ(plat::kConnActiveSession, conn.state());
    CHECK(!mock_bt.isConnected());

    const int disconnects = mock_bt.disconnect_calls;
    mock_bt.connectPeer(peer);
    if (!dial) {  // as before bt_dial: the running session stays, the new link is turned away
        CHECK_EQ(plat::kConnActiveSession, conn.state());
        CHECK(!mock_bt.isConnected());
        conn.stop();
        server.stop();
        return;
    }
    CHECK_EQ(plat::kConnWirelessIap2, conn.state());
    CHECK_EQ(plat::kActiveWireless, conn.activeTransport());
    CHECK(mock_bt.isConnected());
    CHECK_EQ(disconnects, mock_bt.disconnect_calls);
    CHECK(mock_bt.calls_paused);
    // The new start has its own time limit: it is not over at the first tick.
    for (int i = 0; i < 5; ++i) {
        g_fake_now_ns += 25LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK_EQ(plat::kConnWirelessIap2, conn.state());

    conn.stop();
    server.stop();
}

TEST_CASE(phoneBluetoothBackDuringWirelessSessionStartsCarPlayAnew) {
    phoneBluetoothBackDuringSession(true);
    phoneBluetoothBackDuringSession(false);
}

TEST_CASE(wiredSessionOpensAndClosesScopedFirewallHole) {
    // Visit 7: ip6tables INPUT/OUTPUT policy DROP blocked carplay0. The hole opens when a wired
    // session starts, closes (lingered) when it ends, immediately on give-up, and at stop().
    g_fake_now_ns = 100000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    fake_netfilter::FakeNetfilter nf;
    nf.loadBmwVisit7();
    const std::string bmw = nf.dumpS();
    nf.chains["ENTRYCARPLAY_IN"];  // stale chain from a crashed run

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener cl;
    AlwaysFailControlUsbHost fail_usb;
    FakeGateTapPort fake_tap;
    conn.setListener(&cl);
    conn.setUsbHostForTest(&fail_usb);
    conn.setTapPortForTest(&fake_tap);
    conn.setFirewallExecOpsForTest(&nf);

    plat::CarPlayConnectivityConfig ccfg;
    CHECK(!ccfg.wired_firewall_config.enabled);  // library default off; carplay.conf enables it
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_failure_retry_ms = 3000;
    ccfg.wired_failure_retry_max_ms = 3000;
    ccfg.wired_failure_max_attempts = 2U;
    ccfg.wired_firewall_config.enabled = true;
    ccfg.wired_firewall_config.ip6tables_path = "/bin/sh";  // never executed (fake ops)
    ccfg.wired_firewall_config.close_linger_ms = 600;
    ccfg.tap_config.interface_name = "carplay0";

    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    REQUIRE(conn.wiredFirewall() != NULL);
    for (int i = 0; i < 40; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed),
             static_cast<int>(conn.wiredFirewall()->state()));
    CHECK_EQ(bmw, nf.dumpS());  // stale chain removed at startup

    // Attempt 1: bridge configures (hole requested), then fails -> lingering close.
    fail_usb.triggerFakeNcmArrival();
    CHECK(conn.wiredFirewall()->wantOpen() || conn.wiredFirewall()->busy());
    for (int i = 0; i < 30; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK_EQ(static_cast<int>(plat::kFirewallOpen),
             static_cast<int>(conn.wiredFirewall()->state()));
    CHECK_EQ(1U, nf.countRule("INPUT", "-j ENTRYCARPLAY_IN"));
    CHECK_EQ(std::string("-j ENTRYCARPLAY_IN"), nf.chains["INPUT"][0]);
    CHECK_EQ(1U, nf.countRule("ENTRYCARPLAY_IN", "-i carplay0 -j ACCEPT"));
    CHECK_EQ(1U, nf.countRule("ENTRYCARPLAY_OUT", "-o carplay0 -j ACCEPT"));
    for (int i = 0; i < 50; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    // 800 ms after the failure: the 600 ms lingering close ran (the 3000 ms retry has not).
    CHECK_EQ(1, fail_usb.start_calls);
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed),
             static_cast<int>(conn.wiredFirewall()->state()));
    CHECK_EQ(bmw, nf.dumpS());

    // Attempt 2 (retry) opens again, fails -> give-up closes immediately.
    for (int i = 0; i < 230; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK_EQ(2, fail_usb.start_calls);
    fail_usb.triggerFakeNcmArrival();
    CHECK(conn.wiredGaveUp());
    for (int i = 0; i < 40; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK_EQ(static_cast<int>(plat::kFirewallClosed),
             static_cast<int>(conn.wiredFirewall()->state()));
    CHECK_EQ(bmw, nf.dumpS());
    CHECK(nf.policy_changes.empty());

    // stop() while open removes the hole synchronously.
    conn.stop();
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    fail_usb.triggerFakeNcmArrival();
    for (int i = 0; i < 30; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    conn.stop();
    CHECK(conn.wiredFirewall() == NULL);
    CHECK_EQ(bmw, nf.dumpS());
    server.stop();
}

TEST_CASE(wiredShortSessionLoopGivesUp) {
    // Visit 9b: active wired sessions that end within seconds reset the retry backoff, so the
    // teardown/retry loop never ended. After 5 short sessions in a row connectivity gives up.
    g_fake_now_ns = 200000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    RecordingConnListener cl;
    ReadyBulkUsbHost fake_usb;
    FakeGateTapPort fake_tap;
    conn.setListener(&cl);
    conn.setUsbHostForTest(&fake_usb);
    conn.setTapPortForTest(&fake_tap);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_failure_retry_ms = 1000;
    ccfg.wired_failure_retry_max_ms = 1000;
    ccfg.wired_failure_max_attempts = 8U;
    CHECK_EQ(10000, static_cast<int>(ccfg.wired_short_session_ms));
    CHECK_EQ(5U, ccfg.wired_max_short_sessions);
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));

    carplay::usb::ConfigurationDescriptor cfg;
    cfg.configuration_value = 1U;
    carplay::usb::InterfaceDescriptor iface;
    iface.number = 2U;
    iface.interface_class = carplay::usb::kAppleIap2Class;
    iface.interface_subclass = carplay::usb::kAppleIap2SubClass;
    iface.interface_protocol = carplay::usb::kAppleIap2Protocol;
    carplay::usb::EndpointDescriptor ep_in;
    ep_in.address = 0x81U;
    ep_in.attributes = carplay::usb::kEpTypeBulk;
    ep_in.max_packet_size = 512U;
    carplay::usb::EndpointDescriptor ep_out;
    ep_out.address = 0x01U;
    ep_out.attributes = carplay::usb::kEpTypeBulk;
    ep_out.max_packet_size = 512U;
    iface.endpoints.push_back(ep_in);
    iface.endpoints.push_back(ep_out);
    cfg.interfaces.push_back(iface);
    const std::vector<carplay::usb::ConfigurationDescriptor> cfgs(1U, cfg);

    for (int round = 1; round <= 5; ++round) {
        REQUIRE(conn.usbBridge() != NULL);
        const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceArrived(
            plat::UsbDeviceInfo(), carplay::usb::DeviceDescriptor(), cfgs);
        REQUIRE(plat::kActiveWired == conn.activeTransport());
        conn.onAirPlaySessionStarted();
        CHECK_EQ(plat::kConnActiveSession, conn.state());
        g_fake_now_ns += 300LL * 1000000LL;  // the session lasts 300 ms
        conn.onAirPlaySessionEnded();
        if (round < 5) {
            CHECK(!conn.wiredGaveUp());
            for (int i = 0; i < 150; ++i) {  // 1.5 s: past the 1 s retry
                g_fake_now_ns += 10LL * 1000000LL;
                reactor.runOnce(0);
            }
        }
    }
    CHECK(conn.wiredGaveUp());
    for (int i = 0; i < 300; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK(conn.wiredGaveUp());
    CHECK(plat::kActiveWired != conn.activeTransport());
    conn.stop();
    server.stop();
}

TEST_CASE(wiredGiveUpRecoversOnPhysicalReplug) {
    struct FakePresence : public plat::UsbPresenceProbe {
        std::string sig;
        virtual std::string appleDeviceSignature() { return sig; }
    } probe;
    probe.sig = "3:12";

    g_fake_now_ns = 300000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    ReadyBulkUsbHost fake_usb;
    FakeGateTapPort fake_tap;
    conn.setUsbHostForTest(&fake_usb);
    conn.setTapPortForTest(&fake_tap);
    conn.setUsbPresenceProbeForTest(&probe);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_failure_retry_ms = 500;
    ccfg.wired_failure_retry_max_ms = 500;
    ccfg.wired_max_short_sessions = 2U;
    ccfg.wired_fast_reattach = true;
    ccfg.wired_fast_reattach_poll_ms = 250;
    ccfg.wired_fast_reattach_min_interval_ms = 500;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));

    carplay::usb::ConfigurationDescriptor cfg;
    cfg.configuration_value = 1U;
    carplay::usb::InterfaceDescriptor iface;
    iface.number = 2U;
    iface.interface_class = carplay::usb::kAppleIap2Class;
    iface.interface_subclass = carplay::usb::kAppleIap2SubClass;
    iface.interface_protocol = carplay::usb::kAppleIap2Protocol;
    carplay::usb::EndpointDescriptor ep_in;
    ep_in.address = 0x81U;
    ep_in.attributes = carplay::usb::kEpTypeBulk;
    ep_in.max_packet_size = 512U;
    carplay::usb::EndpointDescriptor ep_out;
    ep_out.address = 0x01U;
    ep_out.attributes = carplay::usb::kEpTypeBulk;
    ep_out.max_packet_size = 512U;
    iface.endpoints.push_back(ep_in);
    iface.endpoints.push_back(ep_out);
    cfg.interfaces.push_back(iface);
    const std::vector<carplay::usb::ConfigurationDescriptor> cfgs(1U, cfg);

    for (int round = 1; round <= 2; ++round) {
        REQUIRE(conn.usbBridge() != NULL);
        const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceArrived(
            plat::UsbDeviceInfo(), carplay::usb::DeviceDescriptor(), cfgs);
        conn.onAirPlaySessionStarted();
        g_fake_now_ns += 200LL * 1000000LL;
        conn.onAirPlaySessionEnded();
        if (round < 2) {
            for (int i = 0; i < 60; ++i) {
                g_fake_now_ns += 10LL * 1000000LL;
                reactor.runOnce(0);
            }
        }
    }
    REQUIRE(conn.wiredGaveUp());

    // Same USB device still attached: must stay in give-up.
    for (int i = 0; i < 150; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK(conn.wiredGaveUp());

    // Unplug then replug (new devnum 3:19): must clear wiredGaveUp() and restart bridge!
    probe.sig.clear();
    for (int i = 0; i < 120; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK(conn.wiredGaveUp());

    probe.sig = "3:19";
    for (int i = 0; i < 150; ++i) {
        g_fake_now_ns += 10LL * 1000000LL;
        reactor.runOnce(0);
    }
    CHECK(!conn.wiredGaveUp());
    CHECK(conn.usbBridge() != NULL && conn.usbBridge()->state() != plat::kBridgeStopped);

    conn.stop();
    server.stop();
}

TEST_CASE(wiredCurrentDefaultAndPowerSagStepDown) {
    struct Iap2BulkUsbHost : public ReadyBulkUsbHost {
        Iap2BulkUsbHost() : listener(NULL), in_ctx(NULL), in_ep(0U), open(false) {}
        virtual bool start(plat::Reactor&, plat::UsbHostListener* l) {
            started = true;
            listener = l;
            return true;
        }
        virtual bool isDeviceOpen() const { return open; }
        virtual void closeCurrentDevice() { open = false; }
        virtual uint64_t submitBulkIn(uint8_t ep, size_t, void* ctx) {
            in_ep = ep;
            in_ctx = ctx;
            return next_urb_++;
        }
        struct PendingOut {
            uint64_t id;
            uint8_t ep;
            size_t len;
            void* ctx;
        };
        virtual uint64_t submitBulkOut(uint8_t ep, const uint8_t* data, size_t len, bool, void* ctx) {
            const uint64_t id = next_urb_++;
            if (data != NULL && len > 0U) {
                tx.insert(tx.end(), data, data + len);
            }
            PendingOut p;
            p.id = id;
            p.ep = ep;
            p.len = len;
            p.ctx = ctx;
            pending_out.push_back(p);
            return id;
        }
        void flushTx() {
            while (!pending_out.empty()) {
                const PendingOut p = pending_out.front();
                pending_out.erase(pending_out.begin());
                if (listener != NULL) {
                    listener->onUsbUrbComplete(p.id, p.ep, false, 0, NULL, p.len, p.ctx);
                }
            }
        }
        void rx(const Bytes& b) {
            flushTx();
            REQUIRE(listener != NULL);
            REQUIRE(in_ctx != NULL);
            listener->onUsbUrbComplete(next_urb_++, in_ep, true, 0,
                                       b.empty() ? NULL : &b[0], b.size(), in_ctx);
            flushTx();
        }
        plat::UsbHostListener* listener;
        void* in_ctx;
        uint8_t in_ep;
        bool open;
        Bytes tx;
        std::vector<PendingOut> pending_out;
    };

    // Default current matches BMW EntryNav2 safe port limit (1000 mA).
    {
        plat::CarPlayConnectivityConfig def_cfg;
        CHECK_EQ(1000U, static_cast<unsigned>(def_cfg.wired_available_current_ma));
    }

    g_fake_now_ns = 400000000000LL;
    plat::Reactor reactor(&fakeClockNs);
    REQUIRE(reactor.init());
    plat::OsRandomSource rng;
    pairing::Identity id;
    REQUIRE(pairing::generateIdentity(rng, id));
    pairing::InMemoryPairingStore store;
    info::AirPlayConfig ap_cfg = info::bmwEntryNav2_800x480(false);
    NoopSessionListener sl;
    NoopMediaHandler mh;
    plat::SessionServerConfig scfg;
    scfg.control_port = 0U;
    plat::SessionServer server(reactor, ap_cfg, id, store, rng, sl, mh, NULL, scfg);
    REQUIRE(server.start(plat::Address::ipv4Loopback(0U)));

    plat::CarPlayConnectivity conn(reactor, rng);
    Iap2BulkUsbHost fake_usb;
    FakeGateTapPort fake_tap;
    MockAuthProvider fake_auth;
    conn.setIap2AuthProvider(&fake_auth);
    conn.setUsbHostForTest(&fake_usb);
    conn.setTapPortForTest(&fake_tap);

    plat::CarPlayConnectivityConfig ccfg;
    ccfg.enable_wired = true;
    ccfg.iap2_tick_interval_ms = 0;
    ccfg.wired_available_current_ma = 2400U;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    CHECK_EQ(2400U, static_cast<unsigned>(conn.wiredEffectiveCurrentMa()));

    carplay::usb::ConfigurationDescriptor cfg;
    cfg.configuration_value = 1U;
    carplay::usb::InterfaceDescriptor iface;
    iface.number = 2U;
    iface.interface_class = carplay::usb::kAppleIap2Class;
    iface.interface_subclass = carplay::usb::kAppleIap2SubClass;
    iface.interface_protocol = carplay::usb::kAppleIap2Protocol;
    carplay::usb::EndpointDescriptor ep_in;
    ep_in.address = 0x81U;
    ep_in.attributes = carplay::usb::kEpTypeBulk;
    ep_in.max_packet_size = 512U;
    carplay::usb::EndpointDescriptor ep_out;
    ep_out.address = 0x01U;
    ep_out.attributes = carplay::usb::kEpTypeBulk;
    ep_out.max_packet_size = 512U;
    iface.endpoints.push_back(ep_in);
    iface.endpoints.push_back(ep_out);
    cfg.interfaces.push_back(iface);
    const std::vector<carplay::usb::ConfigurationDescriptor> cfgs(1U, cfg);

    auto driveWiredIap2ToReady = [&]() {
        fake_usb.tx.clear();
        fake_usb.open = true;
        REQUIRE(conn.usbBridge() != NULL);
        const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceArrived(
            plat::UsbDeviceInfo(), carplay::usb::DeviceDescriptor(), cfgs);
        fake_usb.rx(Bytes(iap2::kDetectSequence, iap2::kDetectSequence + iap2::kDetectSequenceBytes));
        iap2::LinkPacket acc_syn;
        bool found_syn = false;
        for (size_t pos = 0U; pos + iap2::kLinkHeaderBytes <= fake_usb.tx.size(); ) {
            if (pos + iap2::kDetectSequenceBytes <= fake_usb.tx.size() &&
                memcmp(&fake_usb.tx[pos], iap2::kDetectSequence, iap2::kDetectSequenceBytes) == 0) {
                pos += iap2::kDetectSequenceBytes;
                continue;
            }
            if (fake_usb.tx[pos] == 0xffU && fake_usb.tx[pos + 1U] == 0x5aU) {
                const uint16_t pkt_len = static_cast<uint16_t>(
                    (static_cast<uint16_t>(fake_usb.tx[pos + 2U]) << 8) | fake_usb.tx[pos + 3U]);
                REQUIRE(pkt_len >= iap2::kLinkHeaderBytes && pos + pkt_len <= fake_usb.tx.size());
                REQUIRE(iap2::LinkPacket::decode(&fake_usb.tx[pos], pkt_len, acc_syn));
                if ((acc_syn.control & iap2::kCtrlSyn) != 0U) {
                    found_syn = true;
                    break;
                }
                pos += pkt_len;
                continue;
            }
            ++pos;
        }
        REQUIRE(found_syn);
        iap2::SynPayload dev_syn;
        dev_syn.sessions.push_back(iap2::SynSession(10U, iap2::kSessionTypeControl, 2U));
        iap2::LinkPacket syn_ack;
        syn_ack.control = static_cast<uint8_t>(iap2::kCtrlSyn | iap2::kCtrlAck);
        syn_ack.seq = 10U;
        syn_ack.ack = acc_syn.seq;
        REQUIRE(dev_syn.encode(syn_ack.payload));
        Bytes raw_syn_ack;
        REQUIRE(syn_ack.encode(raw_syn_ack));
        fake_usb.rx(raw_syn_ack);

        uint8_t dev_seq = 10U;
        fake_usb.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kStartIdentification));
        fake_usb.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kIdentificationAccepted));
        fake_usb.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kRequestAuthenticationCertificate));
        iap2::ParameterList chal;
        chal.addRaw(iap2::param::kAuthChallengeData, Bytes(16U, 0x22U));
        fake_usb.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U,
                                         iap2::msg::kRequestAuthenticationChallengeResponse, chal));
        fake_usb.rx(buildPeerFramePacket(dev_seq, acc_syn.seq, 10U, iap2::msg::kAuthenticationSucceeded));
        REQUIRE(conn.wiredIap2Session() != NULL);
        REQUIRE(conn.wiredIap2Session()->isReady());
    };

    // 1. Drop 220 ms after PowerSourceUpdate(2400 mA) before AirPlay starts -> steps down to 1000 mA.
    driveWiredIap2ToReady();
    CHECK_EQ(2400U, static_cast<unsigned>(conn.wiredIap2Session()->config().wired_available_current_ma));
    g_fake_now_ns += 220LL * 1000000LL;
    fake_usb.open = false;
    const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceRemoved();
    CHECK_EQ(1000U, static_cast<unsigned>(conn.wiredEffectiveCurrentMa()));

    // 2. Next attach uses 1000 mA; dropping 220 ms after PowerSourceUpdate(1000 mA) -> steps down to 500 mA.
    driveWiredIap2ToReady();
    CHECK_EQ(1000U, static_cast<unsigned>(conn.wiredIap2Session()->config().wired_available_current_ma));
    g_fake_now_ns += 220LL * 1000000LL;
    fake_usb.open = false;
    const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceRemoved();
    CHECK_EQ(500U, static_cast<unsigned>(conn.wiredEffectiveCurrentMa()));

    // 3. Next attach uses 500 mA and never steps below 500 mA.
    driveWiredIap2ToReady();
    CHECK_EQ(500U, static_cast<unsigned>(conn.wiredIap2Session()->config().wired_available_current_ma));
    g_fake_now_ns += 220LL * 1000000LL;
    fake_usb.open = false;
    const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceRemoved();
    CHECK_EQ(500U, static_cast<unsigned>(conn.wiredEffectiveCurrentMa()));

    conn.stop();

    // 4. Drop early in an active AirPlay session (5.5 s after PowerSourceUpdate, 3.3 s into
    // active session, when H.264 encoding + charging load peak) MUST step down 1000 -> 500 mA.
    ccfg.wired_available_current_ma = 1000U;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    driveWiredIap2ToReady();
    g_fake_now_ns += 2200LL * 1000000LL;
    conn.onAirPlaySessionStarted();
    g_fake_now_ns += 3300LL * 1000000LL;
    fake_usb.open = false;
    const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceRemoved();
    CHECK_EQ(500U, static_cast<unsigned>(conn.wiredEffectiveCurrentMa()));

    conn.stop();

    // 5. Normal unplug > 15 s after PowerSourceUpdate (while active) must NOT step down.
    ccfg.wired_available_current_ma = 1000U;
    REQUIRE(conn.start(server, ap_cfg, id, ccfg));
    driveWiredIap2ToReady();
    g_fake_now_ns += 2000LL * 1000000LL;
    conn.onAirPlaySessionStarted();
    g_fake_now_ns += 14000LL * 1000000LL;
    fake_usb.open = false;
    const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceRemoved();
    CHECK_EQ(1000U, static_cast<unsigned>(conn.wiredEffectiveCurrentMa()));

    // 6. Drop > 15 s after PowerSourceUpdate (before active) must NOT step down from 1000 mA.
    driveWiredIap2ToReady();
    g_fake_now_ns += 16000LL * 1000000LL;
    fake_usb.open = false;
    const_cast<plat::UsbCarPlayBridge*>(conn.usbBridge())->onUsbDeviceRemoved();
    CHECK_EQ(1000U, static_cast<unsigned>(conn.wiredEffectiveCurrentMa()));

    conn.stop();
    server.stop();
}

}  // namespace

int main() {
    return test_support::runAll("test_carplay_connectivity");
}
