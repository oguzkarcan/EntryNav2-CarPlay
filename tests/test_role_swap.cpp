// Host tests for the USB role swap wrapper (role_swap.hpp). The helper process is replaced by the
// far ends of the socketpairs, so the kernel side (role_swap_helper.cpp) is not exercised here.

#include "test_support.hpp"

#ifndef __linux__
int main() { return 0; }  // the feature is Linux only
#else

#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "carplay/cdc_ncm.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/reactor.hpp"
#include "carplay/platform/role_swap.hpp"
#include "carplay/platform/usb_carplay_bridge.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace carplay;
using namespace carplay::platform;

namespace {

// ---- fakes ----------------------------------------------------------------------------------------

class FakeRealHost : public UsbHostInterface {
public:
    FakeRealHost()
        : starts(0),
          stops(0),
          open(true),
          accept_carplay_switch(false),
          switch_requests(0),
          accept_from_request(0),
          offer_role_swap(true),
          role_swap_queries(0),
          listener(NULL) {}

    int starts;
    int stops;
    bool open;
    bool accept_carplay_switch;
    int switch_requests;
    int accept_from_request;  // 0 = never
    bool offer_role_swap;
    int role_swap_queries;
    UsbDeviceInfo info;
    usb::DeviceDescriptor desc;
    std::vector<usb::ConfigurationDescriptor> configs;

    UsbHostListener* listener;
    virtual bool start(Reactor&, UsbHostListener* l) {
        ++starts;
        listener = l;
        return true;
    }
    virtual void stop() {
        ++stops;
        open = false;
    }
    virtual bool isDeviceOpen() const { return open; }
    virtual const UsbDeviceInfo& currentDevice() const { return info; }
    virtual const usb::DeviceDescriptor& deviceDescriptor() const { return desc; }
    virtual const std::vector<usb::ConfigurationDescriptor>& configurations() const {
        return configs;
    }
    virtual bool setConfiguration(uint8_t) { return true; }
    virtual bool switchConfiguration(uint8_t, uint8_t, bool, bool, UsbClaimStatus& st,
                                     std::string& drv) {
        st = kUsbClaimOk;
        drv.clear();
        return true;
    }
    virtual bool claimInterface(uint8_t, bool) { return true; }
    virtual bool claimInterfaceWithStatus(uint8_t, bool, bool, UsbClaimStatus& st,
                                          std::string& drv) {
        st = kUsbClaimOk;
        drv.clear();
        return true;
    }
    virtual bool releaseInterface(uint8_t) { return true; }
    virtual bool setInterface(uint8_t, uint8_t) { return true; }
    virtual bool resetDevice() { return true; }
    virtual bool controlTransfer(uint8_t type, uint8_t req, uint16_t, uint16_t,
                                 std::vector<uint8_t>& data, uint32_t, int* actual) {
        if (type == kUsbVendorDeviceIn && req == 0x53U) {
            ++role_swap_queries;
            if (!offer_role_swap) {
                return false;  // stall
            }
            data.assign(4U, 0U);
            data[0] = 1U;
            if (actual != NULL) {
                *actual = 4;
            }
            return true;
        }
        return false;
    }
    virtual bool readStringDescriptor(uint8_t, std::string&) { return false; }
    virtual bool queryActiveConfiguration(uint8_t& v) {
        v = 2U;
        return true;
    }
    virtual bool queryAppleUsbMode(std::vector<uint8_t>&) { return false; }
    virtual bool requestCarPlayModeSwitch(const AppleCarPlaySwitchRequest&) {
        ++switch_requests;
        return accept_carplay_switch ||
               (accept_from_request != 0 && switch_requests >= accept_from_request);
    }
    virtual uint64_t submitBulkIn(uint8_t, size_t, void*) { return 77U; }
    virtual uint64_t submitBulkOut(uint8_t, const uint8_t*, size_t, bool, void*) { return 78U; }
    virtual bool discardUrb(uint64_t) { return true; }
    virtual void ignoreCurrentDevice() {}
    virtual void closeCurrentDevice() { open = false; }
};

/// Keeps the helper ends of the three socketpairs.
class FakeLauncher : public RoleSwapLauncher {
public:
    FakeLauncher() : launches(0), is_busy(false), fail(false), has_udc(true) {
        for (int i = 0; i < 3; ++i) {
            helper[i] = -1;
        }
    }
    ~FakeLauncher() { closeHelper(); }

    int launches;
    bool is_busy;
    bool fail;
    bool has_udc;
    int helper[3];  // control, iAP2, NCM

    virtual bool launch(int fds_out[3]) {
        ++launches;
        if (fail) {
            return false;
        }
        closeHelper();
        for (int i = 0; i < 3; ++i) {
            int sv[2];
            if (::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) != 0) {
                return false;
            }
            ::fcntl(sv[0], F_SETFL, O_NONBLOCK);
            ::fcntl(sv[1], F_SETFL, O_NONBLOCK);
            fds_out[i] = sv[0];
            helper[i] = sv[1];
        }
        return true;
    }
    virtual bool busy() { return is_busy; }
    virtual bool supported() { return has_udc; }

    void closeHelper() {
        for (int i = 0; i < 3; ++i) {
            if (helper[i] >= 0) {
                ::close(helper[i]);
                helper[i] = -1;
            }
        }
    }
    bool send(int which, const std::vector<uint8_t>& m) {
        return ::send(helper[which], &m[0], m.size(), MSG_NOSIGNAL) ==
               static_cast<ssize_t>(m.size());
    }
    /// Next message on a helper end, empty if none.
    std::vector<uint8_t> recv(int which) {
        uint8_t b[role_swap::kMaxTransfer + 8U];
        const ssize_t n = ::recv(helper[which], b, sizeof(b), MSG_DONTWAIT);
        if (n <= 0) {
            return std::vector<uint8_t>();
        }
        return std::vector<uint8_t>(b, b + n);
    }
};

struct Completion {
    uint64_t id;
    uint8_t ep;
    bool in;
    int status;
    std::vector<uint8_t> data;
};

class RecordingListener : public UsbHostListener {
public:
    RecordingListener() : arrivals(0), removals(0) {}
    int arrivals;
    int removals;
    std::vector<usb::ConfigurationDescriptor> last_configs;
    UsbDeviceInfo last_info;
    std::vector<Completion> completions;

    virtual void onUsbDeviceArrived(const UsbDeviceInfo& info, const usb::DeviceDescriptor&,
                                    const std::vector<usb::ConfigurationDescriptor>& configs) {
        ++arrivals;
        last_info = info;
        last_configs = configs;
    }
    virtual void onUsbDeviceRemoved() { ++removals; }
    virtual void onUsbUrbComplete(uint64_t id, uint8_t ep, bool in, int status,
                                  const uint8_t* data, size_t len, void*) {
        Completion c;
        c.id = id;
        c.ep = ep;
        c.in = in;
        c.status = status;
        if (data != NULL) {
            c.data.assign(data, data + len);
        }
        completions.push_back(c);
    }
};

void pump(Reactor& r, int rounds = 6) {
    for (int i = 0; i < rounds; ++i) {
        r.runOnce(20);
    }
}

std::vector<uint8_t> bytes(const char* s) {
    return std::vector<uint8_t>(s, s + strlen(s));
}

std::vector<uint8_t> readyMessage(uint32_t ntb) {
    std::vector<uint8_t> m(5U);
    m[0] = role_swap::kMsgReady;
    for (int i = 0; i < 4; ++i) {
        m[1 + i] = static_cast<uint8_t>(ntb >> (8 * i));
    }
    return m;
}

struct Rig {
    Reactor reactor;
    FakeRealHost real;
    FakeLauncher launcher;
    RecordingListener listener;
    RoleSwapUsbHost host;

    Rig() : host(real, launcher) {
        reactor.init();
    }

    /// Up to the synthetic device: swap accepted, helper started, helper reports ready.
    bool toGadget(uint32_t ntb = 8192U) {
        if (!host.start(reactor, &listener)) {
            return false;
        }
        AppleCarPlaySwitchRequest req;
        if (!host.requestCarPlayModeSwitch(req)) {
            return false;
        }
        pump(reactor);
        if (launcher.launches != 1) {
            return false;
        }
        launcher.send(0, readyMessage(ntb));
        pump(reactor);
        return listener.arrivals == 1;
    }
};

std::string makeTempDir() {
    char tmpl[] = "/tmp/test_role_swap.XXXXXX";
    const char* d = ::mkdtemp(tmpl);
    return d != NULL ? std::string(d) : std::string();
}

}  // namespace

// ---- pure helpers -----------------------------------------------------------------------------------

TEST_CASE(iap2FirstPartSplitsOnlyPacketMultiples) {
    CHECK_EQ(static_cast<size_t>(0U), role_swap::iap2FirstPart(0U));
    CHECK_EQ(static_cast<size_t>(100U), role_swap::iap2FirstPart(100U));
    CHECK_EQ(static_cast<size_t>(511U), role_swap::iap2FirstPart(512U));
    CHECK_EQ(static_cast<size_t>(1023U), role_swap::iap2FirstPart(1024U));
    CHECK_EQ(static_cast<size_t>(1025U), role_swap::iap2FirstPart(1025U));
}

TEST_CASE(ntbPaddedLengthAddsOneByteBelowTheLimit) {
    CHECK_EQ(static_cast<size_t>(0U), role_swap::ntbPaddedLength(0U, 16384U));
    CHECK_EQ(static_cast<size_t>(1000U), role_swap::ntbPaddedLength(1000U, 16384U));
    CHECK_EQ(static_cast<size_t>(1025U), role_swap::ntbPaddedLength(1024U, 16384U));
    // At the dongle's limit no pad byte fits: sent as is.
    CHECK_EQ(static_cast<size_t>(16384U), role_swap::ntbPaddedLength(16384U, 16384U));
}

TEST_CASE(resetGuardDisablesAfterTwoRestartsInARow) {
    const std::string dir = makeTempDir();
    REQUIRE(!dir.empty());
    CHECK(!role_swap::checkDisabled(dir, "boot-a"));

    const std::string trial = joinPath(dir, role_swap::kTrialFile);
    const std::string disabled = joinPath(dir, role_swap::kDisabledFile);
    const std::string reset = joinPath(dir, role_swap::kResetFile);
    REQUIRE(writeFileAtomic(trial, reinterpret_cast<const uint8_t*>("boot-a"), 6U));
    CHECK(!role_swap::checkDisabled(dir, "boot-a"));  // same boot: an attempt is running
    CHECK(pathExists(trial));

    // Car log 2026-12-19 14:12: the head unit restarted 20 s into a working session, and CarPlay
    // then refused the dongle until the driver ticked the setting again. One restart is allowed.
    CHECK(!role_swap::checkDisabled(dir, "boot-b"));
    CHECK(!pathExists(trial));
    CHECK(!pathExists(disabled));
    CHECK(pathExists(reset));
    CHECK(!role_swap::checkDisabled(dir, "boot-b"));  // carplayd started again: not counted twice

    REQUIRE(writeFileAtomic(trial, reinterpret_cast<const uint8_t*>("boot-b"), 6U));
    CHECK(role_swap::checkDisabled(dir, "boot-c"));  // second restart in a row
    CHECK(!pathExists(trial));
    CHECK(!pathExists(reset));
    CHECK(pathExists(disabled));
    CHECK(role_swap::checkDisabled(dir, "boot-c"));  // stays off

    removeFile(disabled);
    CHECK(!role_swap::checkDisabled(dir, "boot-c"));
    ::rmdir(dir.c_str());
}

TEST_CASE(stableSessionForgetsAnEarlierRestart) {
    const std::string dir = makeTempDir();
    REQUIRE(!dir.empty());
    const std::string trial = joinPath(dir, role_swap::kTrialFile);
    REQUIRE(writeFileAtomic(trial, reinterpret_cast<const uint8_t*>("boot-a"), 6U));
    CHECK(!role_swap::checkDisabled(dir, "boot-b"));
    REQUIRE(writeFileAtomic(trial, reinterpret_cast<const uint8_t*>("boot-b"), 6U));
    role_swap::markStable(dir);
    CHECK(!pathExists(trial));
    CHECK(!pathExists(joinPath(dir, role_swap::kResetFile)));
    REQUIRE(writeFileAtomic(trial, reinterpret_cast<const uint8_t*>("boot-b"), 6U));
    CHECK(!role_swap::checkDisabled(dir, "boot-c"));  // again the first one
    removeFile(joinPath(dir, role_swap::kResetFile));
    ::rmdir(dir.c_str());
}

TEST_CASE(interfaceNumberOverride) {
    const std::string dir = makeTempDir();
    REQUIRE(!dir.empty());
    const std::string f = joinPath(dir, role_swap::kOptionsFile);
    CHECK_EQ(1, static_cast<int>(role_swap::carPlayInterface(dir, 1U)));
    REQUIRE(writeFileAtomic(f, reinterpret_cast<const uint8_t*>("iface=0\n"), 8U));
    CHECK_EQ(0, static_cast<int>(role_swap::carPlayInterface(dir, 1U)));
    REQUIRE(writeFileAtomic(f, reinterpret_cast<const uint8_t*>("junk\n"), 5U));
    CHECK_EQ(1, static_cast<int>(role_swap::carPlayInterface(dir, 1U)));
    removeFile(f);
    ::rmdir(dir.c_str());
}

TEST_CASE(resetGuardTreatsUnknownBootAsReset) {
    const std::string dir = makeTempDir();
    REQUIRE(!dir.empty());
    REQUIRE(writeFileAtomic(joinPath(dir, role_swap::kTrialFile),
                            reinterpret_cast<const uint8_t*>("boot-a"), 6U));
    CHECK(role_swap::checkDisabled(dir, ""));
    removeFile(joinPath(dir, role_swap::kDisabledFile));
    ::rmdir(dir.c_str());
}

// ---- wrapper: host path unchanged ------------------------------------------------------------------

TEST_CASE(iphoneKeepsTheNormalHostPath) {
    Rig rig;
    rig.real.accept_carplay_switch = true;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    CHECK_EQ(1, rig.real.starts);
    AppleCarPlaySwitchRequest req;
    CHECK(rig.host.requestCarPlayModeSwitch(req));
    pump(rig.reactor);
    CHECK(!rig.host.swapped());
    CHECK_EQ(0, rig.real.role_swap_queries);
    CHECK_EQ(0, rig.launcher.launches);
    // Pass-through
    CHECK_EQ(static_cast<uint64_t>(77U), rig.host.submitBulkIn(0x81U, 512U, NULL));
}

TEST_CASE(busyIphoneIsNotTakenForADongle) {
    Rig rig;
    rig.real.accept_from_request = 2;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    AppleCarPlaySwitchRequest req;
    CHECK(rig.host.requestCarPlayModeSwitch(req));
    pump(rig.reactor);
    CHECK_EQ(2, rig.real.switch_requests);
    CHECK_EQ(0, rig.real.role_swap_queries);
    CHECK_EQ(0, rig.launcher.launches);
}

TEST_CASE(deviceWithoutRoleSwapIsRejected) {
    Rig rig;
    rig.real.offer_role_swap = false;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    AppleCarPlaySwitchRequest req;
    CHECK(!rig.host.requestCarPlayModeSwitch(req));
    pump(rig.reactor);
    CHECK_EQ(1, rig.real.role_swap_queries);
    CHECK(!rig.host.swapped());
    CHECK_EQ(0, rig.launcher.launches);
}

// ---- wrapper: swap ---------------------------------------------------------------------------------

TEST_CASE(swapStopsHostAndAnnouncesSyntheticDevice) {
    Rig rig;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    AppleCarPlaySwitchRequest req;
    CHECK(rig.host.requestCarPlayModeSwitch(req));
    CHECK(rig.host.swapped());
    CHECK_EQ(0, rig.launcher.launches);  // deferred until the bridge closed the device
    pump(rig.reactor);
    CHECK_EQ(1, rig.launcher.launches);
    CHECK_EQ(1, rig.real.stops);
    CHECK_EQ(0, rig.listener.arrivals);
    CHECK(!rig.host.isDeviceOpen());

    rig.launcher.send(0, readyMessage(8192U));
    pump(rig.reactor);
    REQUIRE(rig.listener.arrivals == 1);
    CHECK(rig.host.isDeviceOpen());
    CHECK_EQ(static_cast<uint16_t>(0x05acU), rig.listener.last_info.vendor_id);
    REQUIRE(rig.listener.last_configs.size() == 1U);

    const usb::CarPlayUsbSelection sel =
        usb::selectCarPlayInterfaces(rig.listener.last_configs, usb::Iap2SelectionCriteria());
    CHECK(sel.found_config);
    CHECK(sel.iap2.found);
    CHECK(sel.ncm.found);
    CHECK_EQ(static_cast<uint8_t>(1U), sel.ncm.control_interface);
}

TEST_CASE(ntbParametersReflectDongleLimit) {
    Rig rig;
    REQUIRE(rig.toGadget(4096U));
    std::vector<uint8_t> d(28U, 0U);
    int actual = 0;
    CHECK(rig.host.controlTransfer(ncm::kReqTypeClassIn, ncm::kReqGetNtbParameters, 0U, 1U, d,
                                   1000U, &actual));
    CHECK_EQ(28, actual);
    ncm::NtbParameters p;
    REQUIRE(ncm::parseNtbParameters(&d[0], d.size(), p));
    CHECK_EQ(static_cast<uint32_t>(4096U), p.ntb_out_max_size);
    CHECK_EQ(static_cast<uint32_t>(role_swap::kMaxTransfer), p.ntb_in_max_size);

    std::vector<uint8_t> four(4U, 0U);
    CHECK(rig.host.controlTransfer(ncm::kReqTypeClassOut, 0x86U, 0U, 1U, four, 1000U, NULL));
}

TEST_CASE(bulkInWaitsForHelperDataAndViceVersa) {
    Rig rig;
    REQUIRE(rig.toGadget());

    // Submit first, data later.
    const uint64_t id1 = rig.host.submitBulkIn(0x81U, 16384U, NULL);
    CHECK(id1 != 0U);
    std::vector<uint8_t> m = bytes("diap2");
    m[0] = role_swap::kDataIn;
    rig.launcher.send(1, m);
    pump(rig.reactor);
    REQUIRE(rig.listener.completions.size() == 1U);
    CHECK_EQ(id1, rig.listener.completions[0].id);
    CHECK(rig.listener.completions[0].in);
    CHECK_EQ(0, rig.listener.completions[0].status);
    CHECK_BYTES_EQ(bytes("iap2"), rig.listener.completions[0].data);

    // Data first, submit later: completes on the next reactor turn, never inside submit.
    std::vector<uint8_t> n = bytes("dNTB!");
    n[0] = role_swap::kDataIn;
    rig.launcher.send(2, n);
    pump(rig.reactor);
    CHECK_EQ(static_cast<size_t>(1U), rig.listener.completions.size());
    const uint64_t id2 = rig.host.submitBulkIn(0x83U, 16384U, NULL);
    CHECK_EQ(static_cast<size_t>(1U), rig.listener.completions.size());
    pump(rig.reactor);
    REQUIRE(rig.listener.completions.size() == 2U);
    CHECK_EQ(id2, rig.listener.completions[1].id);
    CHECK_BYTES_EQ(bytes("NTB!"), rig.listener.completions[1].data);
}

TEST_CASE(bulkOutReachesHelperAndCompletesOnAck) {
    Rig rig;
    REQUIRE(rig.toGadget());
    const std::vector<uint8_t> payload = bytes("hello dongle");
    const uint64_t id = rig.host.submitBulkOut(0x01U, &payload[0], payload.size(), false, NULL);
    CHECK(id != 0U);
    CHECK_BYTES_EQ(payload, rig.launcher.recv(1));
    CHECK(rig.listener.completions.empty());

    std::vector<uint8_t> ack(1U, role_swap::kDataSent);
    rig.launcher.send(1, ack);
    pump(rig.reactor);
    REQUIRE(rig.listener.completions.size() == 1U);
    CHECK_EQ(id, rig.listener.completions[0].id);
    CHECK(!rig.listener.completions[0].in);
    CHECK_EQ(0, rig.listener.completions[0].status);

    // A failed write reports an error status.
    const uint64_t id2 = rig.host.submitBulkOut(0x03U, &payload[0], payload.size(), false, NULL);
    CHECK_BYTES_EQ(payload, rig.launcher.recv(2));
    ack[0] = role_swap::kDataFailed;
    rig.launcher.send(2, ack);
    pump(rig.reactor);
    REQUIRE(rig.listener.completions.size() == 2U);
    CHECK_EQ(id2, rig.listener.completions[1].id);
    CHECK(rig.listener.completions[1].status != 0);

    // Oversized and unknown endpoints are refused.
    std::vector<uint8_t> big(role_swap::kMaxTransfer + 1U, 0U);
    CHECK_EQ(static_cast<uint64_t>(0U), rig.host.submitBulkOut(0x03U, &big[0], big.size(), false, NULL));
    CHECK_EQ(static_cast<uint64_t>(0U), rig.host.submitBulkOut(0x05U, &payload[0], payload.size(), false, NULL));
}

TEST_CASE(sessionLossRemovesDeviceAndRestartsHost) {
    Rig rig;
    REQUIRE(rig.toGadget());
    rig.launcher.is_busy = true;  // helper still restoring host mode
    std::vector<uint8_t> lost = bytes("Xdongle unplugged");
    lost[0] = role_swap::kMsgLost;
    rig.launcher.send(0, lost);
    pump(rig.reactor);
    CHECK_EQ(1, rig.listener.removals);
    CHECK(rig.host.swapped());
    CHECK(!rig.host.isDeviceOpen());
    CHECK_EQ(1, rig.real.starts);  // not yet

    rig.launcher.is_busy = false;
    for (int i = 0; i < 30 && rig.real.starts < 2; ++i) {
        rig.reactor.runOnce(20);
    }
    CHECK_EQ(2, rig.real.starts);
    CHECK(!rig.host.swapped());
}

TEST_CASE(helperExitWithoutMessageEndsSession) {
    Rig rig;
    REQUIRE(rig.toGadget());
    rig.launcher.closeHelper();  // helper crashed: end of file on every socket
    pump(rig.reactor);
    CHECK_EQ(1, rig.listener.removals);
    for (int i = 0; i < 30 && rig.real.starts < 2; ++i) {
        rig.reactor.runOnce(20);
    }
    CHECK_EQ(2, rig.real.starts);
}

TEST_CASE(bridgeCloseEndsSessionWithoutRemovalCallback) {
    Rig rig;
    REQUIRE(rig.toGadget());
    rig.host.closeCurrentDevice();
    CHECK_EQ(0, rig.listener.removals);  // the bridge asked for it
    std::vector<uint8_t> probe(1U, 0U);
    // The helper end sees end of file.
    CHECK(::recv(rig.launcher.helper[0], &probe[0], 1U, MSG_DONTWAIT) == 0);
    for (int i = 0; i < 30 && rig.real.starts < 2; ++i) {
        rig.reactor.runOnce(20);
    }
    CHECK_EQ(2, rig.real.starts);
}

TEST_CASE(launchFailureFallsBackToHostMode) {
    Rig rig;
    rig.launcher.fail = true;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    AppleCarPlaySwitchRequest req;
    CHECK(rig.host.requestCarPlayModeSwitch(req));
    for (int i = 0; i < 80 && rig.real.starts < 2; ++i) {
        rig.reactor.runOnce(20);
    }
    CHECK_EQ(1, rig.launcher.launches);
    CHECK_EQ(2, rig.real.starts);
    CHECK(!rig.host.swapped());
    CHECK_EQ(0, rig.listener.arrivals);
}

TEST_CASE(acceptedSwapStopsHostBeforeTheHelperStarts) {
    Rig rig;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    AppleCarPlaySwitchRequest req;
    REQUIRE(rig.host.requestCarPlayModeSwitch(req));
    // Before the reactor runs: a running host would open the dongle again (issue #17).
    CHECK_EQ(1, rig.real.stops);
    CHECK(!rig.host.isDeviceOpen());
    rig.host.closeCurrentDevice();  // the bridge does this next; must not cancel the swap
    pump(rig.reactor);
    CHECK_EQ(1, rig.launcher.launches);
    CHECK_EQ(1, rig.real.stops);
}

TEST_CASE(failedSwapIsReportedAsRemoval) {
    for (int launch_fails = 0; launch_fails < 2; ++launch_fails) {
        Rig rig;
        rig.launcher.fail = launch_fails != 0;
        REQUIRE(rig.host.start(rig.reactor, &rig.listener));
        AppleCarPlaySwitchRequest req;
        REQUIRE(rig.host.requestCarPlayModeSwitch(req));
        pump(rig.reactor);
        rig.launcher.closeHelper();  // ended before the dongle configured the gadget
        for (int i = 0; i < 80 && rig.host.swapped(); ++i) {
            rig.reactor.runOnce(20);
        }
        CHECK(!rig.host.swapped());
        CHECK_EQ(0, rig.listener.arrivals);
        CHECK_EQ(1, rig.listener.removals);
    }
}

TEST_CASE(givesUpAfterRepeatedSwapsWithoutNetworkData) {
    Rig rig;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    AppleCarPlaySwitchRequest req;
    for (int attempt = 0; attempt < 4; ++attempt) {
        rig.real.open = true;
        REQUIRE(rig.host.requestCarPlayModeSwitch(req));
        pump(rig.reactor);
        rig.launcher.closeHelper();
        for (int i = 0; i < 30 && rig.host.swapped(); ++i) {
            rig.reactor.runOnce(20);
        }
        REQUIRE(!rig.host.swapped());
    }
    CHECK_EQ(4, rig.launcher.launches);
    rig.real.open = true;
    CHECK(!rig.host.requestCarPlayModeSwitch(req));
    CHECK_EQ(4, rig.launcher.launches);
}

TEST_CASE(hostOnlyPortNeverSwapsAlsoAfterRestart) {
    // Issue #17, firmware 201708081739: no UDC. Each Rig is a fresh carplayd.
    for (int run = 0; run < 2; ++run) {
        Rig rig;
        rig.launcher.has_udc = false;
        REQUIRE(rig.host.start(rig.reactor, &rig.listener));
        AppleCarPlaySwitchRequest req;
        for (int i = 0; i < 6; ++i) {
            CHECK(!rig.host.requestCarPlayModeSwitch(req));
            pump(rig.reactor, 1);
        }
        CHECK(!rig.host.swapped());
        CHECK_EQ(0, rig.launcher.launches);
        CHECK_EQ(0, rig.real.stops);  // the dongle stays connected
        // An iPhone on the same port still works.
        rig.real.accept_carplay_switch = true;
        CHECK(rig.host.requestCarPlayModeSwitch(req));
        CHECK(!rig.host.swapped());
    }
}

TEST_CASE(launcherSupportFollowsTheUdcNode) {
    const std::string dir = makeTempDir();
    REQUIRE(!dir.empty());
    const std::string udc = joinPath(dir, "48890000.usb");
    ProcessRoleSwapLauncher launcher(dir, udc);
    CHECK(!launcher.supported());
    REQUIRE(writeFileAtomic(udc, NULL, 0U));
    CHECK(launcher.supported());
    removeFile(udc);
    ::rmdir(dir.c_str());
}

TEST_CASE(networkDataResetsTheFailureCount) {
    Rig rig;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    AppleCarPlaySwitchRequest req;
    for (int attempt = 0; attempt < 6; ++attempt) {
        rig.real.open = true;
        REQUIRE(rig.host.requestCarPlayModeSwitch(req));
        pump(rig.reactor);
        rig.launcher.send(0, readyMessage(16384U));
        std::vector<uint8_t> n = bytes("dx");
        n[0] = role_swap::kDataIn;
        rig.launcher.send(2, n);
        pump(rig.reactor);
        rig.launcher.closeHelper();
        for (int i = 0; i < 30 && rig.host.swapped(); ++i) {
            rig.reactor.runOnce(20);
        }
        REQUIRE(!rig.host.swapped());
    }
    CHECK_EQ(6, rig.launcher.launches);
}

TEST_CASE(busyHelperAtStartDelaysHostMode) {
    Rig rig;
    rig.launcher.is_busy = true;
    REQUIRE(rig.host.start(rig.reactor, &rig.listener));
    CHECK_EQ(0, rig.real.starts);
    CHECK(rig.host.swapped());
    pump(rig.reactor);
    CHECK_EQ(0, rig.real.starts);
    rig.launcher.is_busy = false;
    for (int i = 0; i < 30 && rig.real.starts < 1; ++i) {
        rig.reactor.runOnce(20);
    }
    CHECK_EQ(1, rig.real.starts);
    CHECK(!rig.host.swapped());
}

TEST_CASE(stopClosesHelperSockets) {
    Rig rig;
    REQUIRE(rig.toGadget());
    rig.host.stop();
    std::vector<uint8_t> probe(1U, 0U);
    CHECK(::recv(rig.launcher.helper[0], &probe[0], 1U, MSG_DONTWAIT) == 0);
    CHECK(::recv(rig.launcher.helper[1], &probe[0], 1U, MSG_DONTWAIT) == 0);
    CHECK(::recv(rig.launcher.helper[2], &probe[0], 1U, MSG_DONTWAIT) == 0);
}

// ---- with the real UsbCarPlayBridge on top ------------------------------------------------------------

namespace {

struct FakeTap : public TapPortInterface {
    FakeTap() : listener(NULL), opened(false), name("carplay0") {}
    TapListener* listener;
    bool opened;
    std::string name;
    std::vector<std::vector<uint8_t> > written;
    virtual bool open(Reactor&, TapListener* l) {
        listener = l;
        opened = true;
        return true;
    }
    virtual void close() { opened = false; }
    virtual bool isOpen() const { return opened; }
    virtual const std::string& interfaceName() const { return name; }
    virtual uint32_t ifIndex() const { return 9U; }
    virtual void getMacAddress(uint8_t mac[6]) const { memset(mac, 2, 6U); }
    virtual TapWriteResult writeFrame(const uint8_t* d, size_t n) {
        written.push_back(std::vector<uint8_t>(d, d + n));
        return kTapWriteSent;
    }
    virtual bool queryIpv6LinkLocal(Address&) const { return false; }
};

struct BridgeEvents : public UsbCarPlayBridgeListener {
    BridgeEvents() : iap2(0), ncm(0), removed(0), errors(0) {}
    int iap2, ncm, removed, errors;
    std::vector<uint8_t> rx;
    virtual void onIap2Ready(const usb::Iap2InterfaceSelection&) { ++iap2; }
    virtual void onIap2Data(const uint8_t* d, size_t n) { rx.insert(rx.end(), d, d + n); }
    virtual void onNcmReady(const std::string&, uint32_t, const uint8_t[6]) { ++ncm; }
    virtual void onDeviceRemoved() { ++removed; }
    virtual void onBridgeError(const std::string&) { ++errors; }
};

}  // namespace

// Issue #17: after a failed swap the bridge skipped the mode switch for the returning dongle and
// reported an error, which cost a wired retry and doubled the backoff.
TEST_CASE(bridgeRetriesSwapRightAfterAFailedOne) {
    Rig rig;
    FakeTap tap;
    BridgeEvents ev;
    UsbCarPlayBridgeConfig cfg;
    cfg.auto_request_carplay_switch = true;
    UsbCarPlayBridge bridge(rig.host, tap, cfg);
    REQUIRE(bridge.start(rig.reactor, &ev));
    std::vector<usb::ConfigurationDescriptor> plain(1U);
    plain[0].configuration_value = 1U;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        rig.real.open = true;
        rig.real.listener->onUsbDeviceArrived(rig.real.info, rig.real.desc, plain);
        pump(rig.reactor);
        CHECK_EQ(attempt, rig.launcher.launches);
        rig.launcher.closeHelper();
        for (int i = 0; i < 30 && rig.host.swapped(); ++i) {
            rig.reactor.runOnce(20);
        }
        REQUIRE(!rig.host.swapped());
    }
    CHECK_EQ(0, ev.errors);
    CHECK_EQ(0, ev.removed);  // there was no session
    bridge.stop();
}

TEST_CASE(bridgeRunsIap2AndNetworkOverSwappedRoles) {
    Rig rig;
    FakeTap tap;
    BridgeEvents ev;
    UsbCarPlayBridgeConfig cfg;
    cfg.auto_request_carplay_switch = true;
    UsbCarPlayBridge bridge(rig.host, tap, cfg);
    REQUIRE(bridge.start(rig.reactor, &ev));
    REQUIRE(rig.real.listener != NULL);

    for (int round = 1; round <= 2; ++round) {  // second round: dongle replugged
        rig.real.open = true;
        rig.real.info.vendor_id = 0x05acU;
        rig.real.info.product_id = 0x12a8U;
        std::vector<usb::ConfigurationDescriptor> plain(1U);  // neither iAP2 nor NCM
        plain[0].configuration_value = 1U;
        rig.real.listener->onUsbDeviceArrived(rig.real.info, rig.real.desc, plain);
        pump(rig.reactor);
        REQUIRE(rig.launcher.launches == round);
        rig.launcher.send(0, readyMessage(16384U));
        pump(rig.reactor);
        CHECK_EQ(round, ev.iap2);
        CHECK_EQ(round, ev.ncm);
        CHECK_EQ(static_cast<int>(kBridgeActive), static_cast<int>(bridge.state()));

        // iAP2 both ways
        const std::vector<uint8_t> hello = bytes("hello");
        CHECK(bridge.writeIap2(&hello[0], hello.size()));
        pump(rig.reactor, 2);
        CHECK_BYTES_EQ(hello, rig.launcher.recv(1));
        ev.rx.clear();
        rig.launcher.send(1, bytes("dworld"));
        pump(rig.reactor, 2);
        CHECK_BYTES_EQ(bytes("world"), ev.rx);

        // Ethernet frames both ways
        const std::vector<uint8_t> frame(100U, static_cast<uint8_t>(0x40 + round));
        std::vector<std::vector<uint8_t> > frames(1U, frame);
        std::vector<uint8_t> ntb;
        size_t packed = 0;
        REQUIRE(ncm::packNtb16Batch(frames, 0U, 0U, ncm::NtbBuildOptions(), ntb, packed));
        ntb.insert(ntb.begin(), role_swap::kDataIn);
        tap.written.clear();
        rig.launcher.send(2, ntb);
        pump(rig.reactor, 3);
        REQUIRE(tap.written.size() == 1U);
        CHECK_BYTES_EQ(frame, tap.written[0]);
        bridge.onTapFrame(&frame[0], frame.size());
        pump(rig.reactor, 2);
        const std::vector<uint8_t> out = rig.launcher.recv(2);
        ncm::Ntb16Frame parsed;
        REQUIRE(!out.empty());
        CHECK(ncm::parseNtb16(&out[0], out.size(), ncm::NtbParseOptions(), parsed));

        rig.launcher.closeHelper();
        for (int i = 0; i < 30 && rig.host.swapped(); ++i) {
            rig.reactor.runOnce(20);
        }
        CHECK_EQ(round, ev.removed);
        CHECK_EQ(round + 1, rig.real.starts);
    }
    bridge.stop();
}

static void putLe16(std::vector<uint8_t>& b, size_t off, uint16_t v) {
    b[off] = static_cast<uint8_t>(v & 0xffU);
    b[off + 1U] = static_cast<uint8_t>((v >> 8U) & 0xffU);
}

static void putLe32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    b[off] = static_cast<uint8_t>(v & 0xffU);
    b[off + 1U] = static_cast<uint8_t>((v >> 8U) & 0xffU);
    b[off + 2U] = static_cast<uint8_t>((v >> 16U) & 0xffU);
    b[off + 3U] = static_cast<uint8_t>((v >> 24U) & 0xffU);
}

static uint32_t getLe32(const std::vector<uint8_t>& b, size_t off) {
    return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1U]) << 8U) |
           (static_cast<uint32_t>(b[off + 2U]) << 16U) |
           (static_cast<uint32_t>(b[off + 3U]) << 24U);
}

static void writeShdr(std::vector<uint8_t>& b, size_t off, uint32_t name, uint32_t type,
                      uint32_t flags, uint32_t sh_off, uint32_t size, uint32_t link,
                      uint32_t entsize) {
    putLe32(b, off + 0U, name);
    putLe32(b, off + 4U, type);
    putLe32(b, off + 8U, flags);
    putLe32(b, off + 16U, sh_off);
    putLe32(b, off + 20U, size);
    putLe32(b, off + 24U, link);
    putLe32(b, off + 36U, entsize);
}

static std::vector<uint8_t> buildSyntheticGffsElf(bool duplicate, bool with_symtab) {
    // Sections: 0=null, 1=.text, 2=.shstrtab [, 3=.symtab, 4=.strtab]
    const char shstr[] = "\0.text\0.shstrtab\0.symtab\0.strtab";
    const char strtab[] = "\0other_fn\0ffs_do_descs";
    const uint32_t text_off = 52U;
    const uint32_t text_sz = 32U;
    const uint32_t shstr_off = text_off + text_sz;
    const uint32_t shstr_sz = static_cast<uint32_t>(sizeof(shstr));
    uint32_t cur = shstr_off + shstr_sz;
    uint32_t sym_off = 0U;
    const uint32_t sym_sz = 32U;  // 2 * 16B Elf32_Sym
    uint32_t str_off = 0U;
    const uint32_t str_sz = static_cast<uint32_t>(sizeof(strtab));
    if (with_symtab) {
        sym_off = cur;
        cur += sym_sz;
        str_off = cur;
        cur += str_sz;
    }
    const uint32_t shoff = cur;
    const uint16_t shnum = with_symtab ? 5U : 3U;
    std::vector<uint8_t> b(shoff + shnum * 40U, 0U);

    b[0] = 0x7fU;
    b[1] = 'E';
    b[2] = 'L';
    b[3] = 'F';
    b[4] = 1U;  // ELFCLASS32
    b[5] = 1U;  // ELFDATA2LSB
    b[6] = 1U;
    putLe16(b, 16U, 1U);     // ET_REL
    putLe16(b, 18U, 40U);    // EM_ARM
    putLe32(b, 32U, shoff);
    putLe16(b, 42U, 52U);    // e_ehsize
    putLe16(b, 46U, 40U);    // e_shentsize
    putLe16(b, 48U, shnum);
    putLe16(b, 50U, 2U);     // e_shstrndx = .shstrtab

    // .text: two 16-byte halves; 0xea00001f at offset 8 (other_fn) if duplicate, and at 20 (ffs_do_descs)
    for (uint32_t i = 0; i < text_sz; i += 4U) {
        putLe32(b, text_off + i, 0xe1a00000U);  // nop
    }
    if (duplicate) {
        putLe32(b, text_off + 8U, 0xea00001fU);
    }
    putLe32(b, text_off + 20U, 0xea00001fU);

    memcpy(&b[shstr_off], shstr, shstr_sz);
    writeShdr(b, shoff + 40U, 1U, 1U, 0x6U, text_off, text_sz, 0U, 0U);       // .text
    writeShdr(b, shoff + 80U, 7U, 3U, 0x0U, shstr_off, shstr_sz, 0U, 0U);    // .shstrtab

    if (with_symtab) {
        memcpy(&b[str_off], strtab, str_sz);
        // sym 0: other_fn at [0, 16)
        putLe32(b, sym_off + 0U, 1U);
        putLe32(b, sym_off + 4U, 0U);
        putLe32(b, sym_off + 8U, 16U);
        putLe16(b, sym_off + 14U, 1U);
        // sym 1: ffs_do_descs at [16, 32)
        putLe32(b, sym_off + 16U + 0U, 10U);
        putLe32(b, sym_off + 16U + 4U, 16U);
        putLe32(b, sym_off + 16U + 8U, 16U);
        putLe16(b, sym_off + 16U + 14U, 1U);

        writeShdr(b, shoff + 120U, 17U, 2U, 0U, sym_off, sym_sz, 4U, 16U);  // .symtab
        writeShdr(b, shoff + 160U, 25U, 3U, 0U, str_off, str_sz, 0U, 0U);   // .strtab
    }
    return b;
}

TEST_CASE(PatchGffsElfTextSingleMatch) {
    std::vector<uint8_t> b = buildSyntheticGffsElf(false, false);
    std::string err;
    REQUIRE(role_swap::patchGffsModuleBuffer(b, err));
    CHECK(err.empty());
    CHECK_EQ(0xea000024U, getLe32(b, 52U + 20U));
}

TEST_CASE(PatchGffsElfRefusesDuplicateInText) {
    std::vector<uint8_t> b = buildSyntheticGffsElf(true, false);
    std::string err;
    CHECK(!role_swap::patchGffsModuleBuffer(b, err));
    CHECK(!err.empty());
    CHECK_EQ(0xea00001fU, getLe32(b, 52U + 8U));
    CHECK_EQ(0xea00001fU, getLe32(b, 52U + 20U));
}

TEST_CASE(PatchGffsElfSymtabNarrowsToFfsDoDescs) {
    std::vector<uint8_t> b = buildSyntheticGffsElf(true, true);
    std::string err;
    REQUIRE(role_swap::patchGffsModuleBuffer(b, err));
    CHECK(err.empty());
    CHECK_EQ(0xea00001fU, getLe32(b, 52U + 8U));
    CHECK_EQ(0xea000024U, getLe32(b, 52U + 20U));
}

// ---- why g_ffs cannot be unloaded (issue #72) -------------------------------------------------------

static void putText(const std::string& path, const std::string& text) {
    REQUIRE(writeFileAtomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

/// Fake /proc and /sys below one temp dir.
struct FakeProc {
    std::string root;
    std::string proc;
    std::string sys;

    FakeProc() : root(makeTempDir()), proc(root + "/proc"), sys(root + "/sys") {
        const char* const dirs[] = {"/proc",        "/sys",
                                    "/sys/module",  "/sys/module/g_ffs",
                                    "/sys/module/g_ffs/holders", "/sys/class",
                                    "/sys/class/udc", "/sys/class/udc/48890000.usb"};
        for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
            REQUIRE(::mkdir((root + dirs[i]).c_str(), 0700) == 0);
        }
        putText(proc + "/modules", "g_ffs 17026 1 - Live 0xbf000000\n"
                                   "libcomposite 29153 1 g_ffs, Live 0xbf010000\n");
        putText(sys + "/class/udc/48890000.usb/state", "not attached\n");
    }
    ~FakeProc() { CHECK(::system(("rm -rf '" + root + "'").c_str()) == 0); }

    void add(const char* pid, const char* comm, const char* ns, const std::string& mountinfo) {
        const std::string base = proc + "/" + pid;
        REQUIRE(::mkdir(base.c_str(), 0700) == 0);
        REQUIRE(::mkdir((base + "/fd").c_str(), 0700) == 0);
        REQUIRE(::mkdir((base + "/ns").c_str(), 0700) == 0);
        putText(base + "/comm", std::string(comm) + "\n");
        putText(base + "/mountinfo", mountinfo);
        link(pid, "ns/mnt", ns);
        link(pid, "cwd", "/");
        link(pid, "root", "/");
        link(pid, "fd/0", "/dev/null");
    }
    void link(const char* pid, const char* name, const char* target) {
        const std::string path = proc + "/" + pid + "/" + name;
        ::unlink(path.c_str());
        REQUIRE(::symlink(target, path.c_str()) == 0);
    }
    std::string report() {
        const std::vector<std::string> v =
            role_swap::describeGffsUse(proc, sys, "/dev/ffs-carlife");
        std::string all;
        for (size_t i = 0; i < v.size(); ++i) {
            all += v[i] + "\n";
        }
        return all;
    }
};

static const char kRootMount[] = "15 0 179:2 / / ro,relatime shared:1 - ext4 /dev/root ro\n";
static const char kFfsMount[] =
    "40 16 0:33 / /dev/ffs-carlife rw,relatime shared:9 - functionfs carlife rw\n";

TEST_CASE(summarizeErrnosShowsRunsInOrder) {
    std::vector<int> r(1U, 0);
    CHECK_EQ(std::string("ok x1"), role_swap::summarizeErrnos(r));
    r.insert(r.end(), 29U, EINVAL);
    CHECK_EQ(std::string("ok x1, ") + strerror(EINVAL) + " x29", role_swap::summarizeErrnos(r));
    r.clear();
    for (int i = 0; i < 10; ++i) {
        r.push_back(i % 2 == 0 ? 0 : EBUSY);
    }
    const std::string many = role_swap::summarizeErrnos(r);
    CHECK_EQ(static_cast<size_t>(many.size() - 5U), many.rfind(", ..."));
}

TEST_CASE(moduleUseCountMatchesTheWholeName) {
    const std::string text = "xg_ffs 1 7 - Live 0x0\ng_ffs_x 1 8 - Live 0x0\ng_ffs 17026 1 - Live 0x0\n";
    CHECK_EQ(std::string("1"), role_swap::moduleUseCount(text, "g_ffs"));
    CHECK_EQ(std::string("not loaded"), role_swap::moduleUseCount("libcomposite 1 0 -", "g_ffs"));
}

TEST_CASE(gffsUseNamesAnotherMountNamespace) {
    FakeProc f;
    f.add("self", "rswap-helper", "mnt:[1]", kRootMount);
    f.add("50", "carplayd", "mnt:[1]", kRootMount);
    f.add("812", "someservice", "mnt:[2]", std::string(kRootMount) + kFfsMount);
    f.add("813", "sameservice", "mnt:[2]", std::string(kRootMount) + kFfsMount);
    f.add("900", "nomount", "mnt:[3]", kRootMount);
    const std::string all = f.report();
    CHECK_EQ(static_cast<size_t>(0U),
             all.find("g_ffs use count 1, modules using it: none, USB device controller: not "
                      "attached\n"
                      "own mount namespace mnt:[1]: no functionfs\n"
                      "other mount namespace mnt:[2] (pid 81"));
    CHECK(all.find("functionfs 0:33 on /dev/ffs-carlife\n") != std::string::npos);
    CHECK_EQ(all.find("other mount"), all.rfind("other mount"));  // one line per namespace
    CHECK(all.find("no process has a file or directory of /dev/ffs-carlife open\n") !=
          std::string::npos);
}

TEST_CASE(gffsUseNamesProcessesAndMountsBelow) {
    FakeProc f;
    f.add("self", "rswap-helper", "mnt:[1]",
          std::string(kRootMount) + kFfsMount +
              "41 40 0:34 / /dev/ffs-carlife/x rw - tmpfs tmpfs rw\n");
    f.add("885", "CARLIFE", "mnt:[1]", "");
    f.link("885", "fd/7", "/dev/ffs-carlife/ep0");
    f.add("886", "sh", "mnt:[1]", "");
    f.link("886", "cwd", "/dev/ffs-carlife");
    f.add("887", "detached", "mnt:[1]", "");
    f.link("887", "fd/4", "/ep0");
    f.add("888", "innocent", "mnt:[1]", "");
    f.link("888", "fd/4", "/dev/ffs-carlife2/epub");
    const std::string all = f.report();
    CHECK(all.find("own mount namespace mnt:[1]: functionfs 0:33 on /dev/ffs-carlife, tmpfs 0:34 "
                   "on /dev/ffs-carlife/x\n") != std::string::npos);
    CHECK(all.find("pid 885 CARLIFE: fd/7 -> /dev/ffs-carlife/ep0\n") != std::string::npos);
    CHECK(all.find("pid 886 sh: cwd -> /dev/ffs-carlife\n") != std::string::npos);
    CHECK(all.find("pid 887 detached: fd/4 -> /ep0\n") != std::string::npos);
    CHECK(all.find("innocent") == std::string::npos);
    CHECK(all.find("no process") == std::string::npos);
}

int main() { return test_support::runAll("test_role_swap"); }

#endif
