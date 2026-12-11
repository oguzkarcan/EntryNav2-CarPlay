// Unit tests for EntryNav2 202402191339 touchscreen fixes:
//   * TouchSwitchHolder (PR #286): disabling iDrive's hidden touchscreen while CarPlay shows
//   * carriesTouchData (PR #283): skipping non-touch-data F45 frames during swipes/pinches

#include <stdint.h>
#include <string.h>

#ifndef _WIN32
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "carplay/platform/entry_carplay_plugin.hpp"
#include "carplay/platform/evo_touch.hpp"
#include "carplay/platform/evo_touch_frame.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/hold_machine.hpp"
#include "carplay/platform/idrive_touch.hpp"
#include "test_support.hpp"

using namespace carplay::platform;

namespace {

struct FakeInputManager {
    bool on[6];
    unsigned calls;
};

void fakeEnable(void* self, bool on, int device) {
    FakeInputManager* m = static_cast<FakeInputManager*>(self);
    m->on[device] = on;
    ++m->calls;
}

bool fakeIsEnabled(void* self, int device) {
    return static_cast<FakeInputManager*>(self)->on[device];
}

unsigned g_port_asked = 0;

bool portKeptYes() {
    ++g_port_asked;
    return true;
}

bool portKeptNo() {
    ++g_port_asked;
    return false;
}

IdriveTouchSwitch makeSwitch(FakeInputManager& m, int speed_lock_coded) {
    for (int i = 0; i < 6; ++i) {
        m.on[i] = true;
    }
    m.calls = 0U;
    IdriveTouchSwitch sw;
    sw.manager = &m;
    sw.enable = &fakeEnable;
    sw.is_enabled = &fakeIsEnabled;
    sw.speed_lock_coded = speed_lock_coded;
    return sw;
}

#ifndef _WIN32
int bindUdpTestPort(uint16_t port, bool share, uint16_t* bound_port) {
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return -1;
    }
    const int one = 1;
    if (share) {
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    }
    sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        close(s);
        return -1;
    }
    if (bound_port != NULL) {
        socklen_t len = sizeof(a);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0) {
            *bound_port = ntohs(a.sin_port);
        }
    }
    return s;
}
#endif

// Helper to build one 112-byte touch frame with 1 contact.
int feedOneContact(TouchTracker& tr, int x, int y, int state, uint8_t seq0, TouchEventOut* ev) {
    uint8_t d[touchpdu::kFrameBytes];
    memset(d, 0, sizeof(d));
    d[0] = 0xB0U;
    d[1] = 0x04U;
    d[2] = 0x80U;
    d[3] = 0x02U;
    d[7] = static_cast<uint8_t>(sizeof(d) - 8U);
    d[12] = 0x01U;
    d[13] = 0x01U;
    d[14] = 0x02U;
    for (int r = 0; r < touchpdu::kFrameRecords; ++r) {
        uint8_t* rec = d + touchpdu::kHeader + static_cast<size_t>(r) * touchpdu::kRecord;
        rec[1] = (r == 0) ? 0xC5U : ((r == touchpdu::kFrameRecords - 1) ? 0xC3U : 0xC1U);
        rec[2] = 0x40U;
        rec[3] = static_cast<uint8_t>(seq0 + r);
    }
    // Stream starts at record 4: [0]=counter, [1]=count=1, [2..7]=contact
    uint8_t* r4 = d + touchpdu::kHeader + 4U * touchpdu::kRecord + 4U;
    uint8_t* r5 = d + touchpdu::kHeader + 5U * touchpdu::kRecord + 4U;
    r4[0] = 0x80U;
    r4[1] = 1U;
    r4[2] = static_cast<uint8_t>((x >> 8) & 0xFF);
    r4[3] = static_cast<uint8_t>(x & 0xFF);
    r5[0] = static_cast<uint8_t>((y >> 8) & 0xFF);
    r5[1] = static_cast<uint8_t>(y & 0xFF);
    r5[2] = 0x10U;
    r5[3] = static_cast<uint8_t>((state << 4) | 0);
    return tr.feed(d, sizeof(d), ev, 16);
}

}  // namespace

TEST_CASE(touchSwitchHolderStateMachineAndPortCheck) {
    FakeInputManager m;

    // 1. Unit that keeps port (202402191339): off while shown, restored on hide or finalize.
    {
        TouchSwitchHolder t;
        t.set(makeSwitch(m, 0));
        CHECK(t.usable());
        CHECK_EQ(TouchSwitchHolder::kTurnedOff, t.shown(true, &portKeptYes));
        CHECK(!m.on[1]);
        CHECK(t.holding());
        CHECK(m.on[0] && m.on[2]);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(true, &portKeptYes));
        CHECK_EQ(1U, m.calls);
        CHECK_EQ(TouchSwitchHolder::kTurnedOn, t.shown(false, &portKeptYes));
        CHECK(m.on[1]);
        CHECK(!t.holding());
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(false, &portKeptYes));
        CHECK_EQ(2U, m.calls);

        CHECK_EQ(TouchSwitchHolder::kTurnedOff, t.shown(true, &portKeptYes));
        CHECK_EQ(TouchSwitchHolder::kTurnedOn, t.release());
        CHECK(m.on[1]);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.release());
    }

    // 1b. CarPlay on screen without the blank page (iDrive refused it, #266): off from the second
    //     consecutive status poll, back on when the picture goes; shown() owns it when visible.
    {
        FakeInputManager m2;
        TouchSwitchHolder t;
        t.set(makeSwitch(m2, 0));
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, true, &portKeptYes));
        CHECK(m2.on[1]);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, false, &portKeptYes));
        CHECK(m2.on[1]);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, true, &portKeptYes));
        CHECK(m2.on[1]);
        CHECK_EQ(TouchSwitchHolder::kTurnedOff, t.poll(false, true, &portKeptYes));
        CHECK(!m2.on[1]);
        CHECK(t.holding());
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, true, &portKeptYes));
        CHECK_EQ(1U, m2.calls);
        CHECK_EQ(TouchSwitchHolder::kTurnedOn, t.poll(false, false, &portKeptYes));
        CHECK(m2.on[1]);
        CHECK(!t.holding());

        // Blank page appears -> shown() turns touch off, poll() leaves it alone, shown(false) restores.
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, true, &portKeptYes));
        CHECK_EQ(TouchSwitchHolder::kTurnedOff, t.shown(true, &portKeptYes));
        CHECK(!m2.on[1]);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(true, true, &portKeptYes));
        CHECK(!m2.on[1]);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(true, false, &portKeptYes));
        CHECK(!m2.on[1]);
        CHECK_EQ(TouchSwitchHolder::kTurnedOn, t.shown(false, &portKeptYes));
        CHECK(m2.on[1]);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, false, &portKeptYes));
        CHECK(m2.on[1]);

        // Shared port or speed lock coded: poll() changes nothing.
        g_port_asked = 0U;
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, true, &portKeptNo));
        CHECK_EQ(TouchSwitchHolder::kNothing, t.poll(false, true, &portKeptNo));
        CHECK(m2.on[1]);
        CHECK_EQ(1U, g_port_asked);

        FakeInputManager m_locked;
        TouchSwitchHolder locked;
        locked.set(makeSwitch(m_locked, 1));
        CHECK_EQ(TouchSwitchHolder::kNothing, locked.poll(false, true, &portKeptYes));
        CHECK_EQ(TouchSwitchHolder::kNothing, locked.poll(false, true, &portKeptYes));
        CHECK(m_locked.on[1]);
        CHECK_EQ(0U, m_locked.calls);
    }

    // 2. Unit that shares port (e.g. G20): never touches switch.
    {
        TouchSwitchHolder t;
        t.set(makeSwitch(m, 0));
        g_port_asked = 0U;
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(true, &portKeptNo));
        CHECK(m.on[1]);
        CHECK_EQ(0U, m.calls);
        CHECK_EQ(1U, g_port_asked);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(false, &portKeptNo));
        CHECK_EQ(1U, g_port_asked);
    }

    // 3. Speed lock coded (1) or unreadable (-1): never touches switch, never probes port.
    for (int coded = -1; coded <= 1; coded += 2) {
        TouchSwitchHolder t;
        t.set(makeSwitch(m, coded));
        g_port_asked = 0U;
        CHECK(!t.usable());
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(true, &portKeptYes));
        CHECK(m.on[1]);
        CHECK_EQ(0U, m.calls);
        CHECK_EQ(0U, g_port_asked);
    }

    // 4. Already disabled by iDrive: left disabled on hide.
    {
        TouchSwitchHolder t;
        t.set(makeSwitch(m, 0));
        m.on[1] = false;
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(true, &portKeptYes));
        CHECK(!t.holding());
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(false, &portKeptYes));
        CHECK(!m.on[1]);
        CHECK_EQ(0U, m.calls);
    }

    // 5. Missing symbols or null port callback: never touches switch.
    {
        TouchSwitchHolder t;
        CHECK(!t.usable());
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(true, &portKeptYes));
        IdriveTouchSwitch broken = makeSwitch(m, 0);
        broken.enable = NULL;
        t.set(broken);
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(true, &portKeptYes));
        CHECK(m.on[1]);
        t.set(makeSwitch(m, 0));
        CHECK_EQ(TouchSwitchHolder::kNothing, t.shown(true, NULL));
    }

#ifndef _WIN32
    // 6. Real UDP socket probe: shared vs exclusive bind.
    {
        uint16_t port = 0U;
        const int s_shared = bindUdpTestPort(0U, true, &port);
        REQUIRE(s_shared >= 0 && port != 0U);
        CHECK(!touchPortKeptOnHost(port));
        close(s_shared);

        const int s_excl = bindUdpTestPort(port, false, NULL);
        if (s_excl >= 0) {
            CHECK(touchPortKeptOnHost(port));
            close(s_excl);
        }
    }
#endif
}

TEST_CASE(f45EmptyNonTouchDataFramesDoNotBreakSwipesOrPinches) {
    // Captured F45 (202402191339) press + non-touch message + two-finger pinch frames.
    static const uint8_t press[112] = {
        0xb0, 0x04, 0x80, 0x02, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x00,
        0x00, 0xc5, 0x40, 0xe0, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0xe1, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xc1, 0x40, 0xe2, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0xe3, 0x00, 0x00, 0x40, 0x0d,
        0x00, 0xc1, 0x40, 0xe4, 0x80, 0x01, 0x02, 0x6b, 0x00, 0xc1, 0x40, 0xe5, 0x00, 0x60, 0x26, 0x10,
        0x00, 0xc1, 0x40, 0xe6, 0x00, 0xfa, 0x00, 0x04, 0x00, 0xc1, 0x40, 0xe7, 0xfe, 0xfe, 0x03, 0xfd,
        0x00, 0xc1, 0x40, 0xe8, 0x00, 0xfe, 0x04, 0x00, 0x00, 0xc1, 0x40, 0xe9, 0xfa, 0xf8, 0xf6, 0xfa,
        0x00, 0xc1, 0x40, 0xea, 0xf6, 0xf8, 0xfa, 0x00, 0x00, 0xc3, 0x40, 0xeb, 0xfb, 0xfb, 0xf9, 0x01,
    };
    static const uint8_t other[112] = {
        0xb0, 0x04, 0x80, 0x02, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x00,
        0x00, 0xc5, 0x40, 0xec, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0xed, 0x00, 0x00, 0x2a, 0x00,
        0x00, 0xc1, 0x40, 0xee, 0x4f, 0xc0, 0x00, 0x00, 0x00, 0xc1, 0x40, 0xef, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xc1, 0x40, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0xf1, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xc1, 0x40, 0xf2, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0xf3, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xc1, 0x40, 0xf4, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0xf5, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xc1, 0x40, 0xf6, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x40, 0xf7, 0x00, 0x00, 0x00, 0x00,
    };
    static const uint8_t two_fingers[112] = {
        0xb0, 0x04, 0x80, 0x02, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x00,
        0x00, 0xc5, 0x40, 0x68, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0x69, 0x00, 0x00, 0x00, 0x00,
        0x00, 0xc1, 0x40, 0x6a, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc1, 0x40, 0x6b, 0x00, 0x00, 0x40, 0x17,
        0x00, 0xc1, 0x40, 0x6c, 0x40, 0x02, 0x02, 0x3d, 0x00, 0xc1, 0x40, 0x6d, 0x00, 0xfb, 0x25, 0x20,
        0x00, 0xc1, 0x40, 0x6e, 0x01, 0xf1, 0x01, 0x43, 0x00, 0xc1, 0x40, 0x6f, 0x2a, 0x11, 0x01, 0xfc,
        0x00, 0xc1, 0x40, 0x70, 0xff, 0xfd, 0x03, 0xff, 0x00, 0xc1, 0x40, 0x71, 0xfb, 0xf9, 0xf7, 0xfb,
        0x00, 0xc1, 0x40, 0x72, 0xf7, 0xf8, 0xf9, 0xff, 0x00, 0xc3, 0x40, 0x73, 0xfa, 0xfb, 0xf8, 0xff,
    };

    TouchEventOut ev[16];
    TouchTracker swipe;
    CHECK_EQ(1, swipe.feed(press, sizeof(press), ev, 16));
    CHECK_EQ(TouchEventOut::kPress, ev[0].action);
    CHECK_EQ(619, ev[0].p[0].x);
    CHECK_EQ(96, ev[0].p[0].y);

    CHECK_EQ(0, swipe.feed(other, sizeof(other), ev, 16));
    CHECK_EQ(1, swipe.activeCount());
    CHECK_EQ(1U, swipe.skipped());

    CHECK_EQ(1, feedOneContact(swipe, 640, 90, 2, 0xF8U, ev));
    CHECK_EQ(TouchEventOut::kMove, ev[0].action);
    CHECK_EQ(640, ev[0].p[0].x);
    CHECK_EQ(1, feedOneContact(swipe, 700, 80, 3, 0x04U, ev));
    CHECK_EQ(TouchEventOut::kRelease, ev[0].action);
    CHECK_EQ(0, swipe.activeCount());

    // Pinch: finger 1 down, non-touch message in between, then two-finger frame -> kPointerDown.
    TouchTracker pinch;
    CHECK_EQ(1, feedOneContact(pinch, 574, 251, 1, 0xE0U, ev));
    CHECK_EQ(0, pinch.feed(other, sizeof(other), ev, 16));
    CHECK_EQ(1, pinch.activeCount());
    CHECK_EQ(2, pinch.feed(two_fingers, sizeof(two_fingers), ev, 16));
    CHECK_EQ(TouchEventOut::kPointerDown, ev[0].action);
    CHECK_EQ(2, ev[0].n);
    CHECK_EQ(497, ev[0].p[ev[0].index].x);
    CHECK_EQ(TouchEventOut::kMove, ev[1].action);
    CHECK_EQ(2, pinch.activeCount());
}

TEST_CASE(nightWakeupsDoNotTripCrashOrBootGuard) {
#ifndef _WIN32
    char tmpl[] = "/tmp/cp_guard_night_XXXXXX";
    char* dir_raw = mkdtemp(tmpl);
    REQUIRE(dir_raw != NULL);
    const std::string dir(dir_raw);

    const char* kBoot1 = "1b4e28ba-2fa1-11d2-883f-0016d3cca427";
    const char* kBoot2 = "6fa459ea-ee8a-3ca4-894e-db77e160355e";
    const char* kBoot3 = "16fd2706-8baf-433b-82eb-8c7fada847da";
    const char* kBoot4 = "886313e1-3b8a-5372-9b90-0c9aee199e5d";
    const long kNow = 1795000000L;

    // 1. Parked car wakes 4 times overnight with frozen RTC, each living >= 30 s: never trips!
    const char* boots[4] = {kBoot1, kBoot2, kBoot3, kBoot4};
    for (int i = 0; i < 4; ++i) {
        CHECK(crashGuardAllowsInDirWithBoot(dir.c_str(), kNow, boots[i]));
        bool load_lived = false;
        bool auto_lived = false;
        markGuardsLivedInDir(dir.c_str(), 10L, 0L, 45L, load_lived, auto_lived, boots[i]);
        CHECK(load_lived);
    }

    // 2. Three rapid crashes (< 30 s, never marked lived) across boots DO trip the guard.
    removeFile(dir + "/app-guard");
    CHECK(crashGuardAllowsInDirWithBoot(dir.c_str(), kNow, kBoot1));
    CHECK(crashGuardAllowsInDirWithBoot(dir.c_str(), kNow + 10L, kBoot2));
    CHECK(crashGuardAllowsInDirWithBoot(dir.c_str(), kNow + 20L, kBoot3));
    CHECK(!crashGuardAllowsInDirWithBoot(dir.c_str(), kNow + 30L, kBoot4));

    // 3. After 15 minutes the old crashes expire and loading is allowed again.
    CHECK(crashGuardAllowsInDirWithBoot(dir.c_str(), kNow + 16L * 60L, kBoot4));

    // 4. Three HmiMain3D restarts inside the SAME unit boot DO trip even if each lived 30 s.
    removeFile(dir + "/app-guard");
    for (int i = 0; i < 3; ++i) {
        CHECK(crashGuardAllowsInDirWithBoot(dir.c_str(), kNow + i * 40L, kBoot1));
        bool load_lived = false;
        bool auto_lived = false;
        markGuardsLivedInDir(dir.c_str(), 10L, 0L, 45L, load_lived, auto_lived, kBoot1);
        CHECK(load_lived);
    }
    CHECK(!crashGuardAllowsInDirWithBoot(dir.c_str(), kNow + 150L, kBoot1));

    // 5. Bootguard allows autostart across wake-ups once each autostart lives >= 15 s.
    removeFile(dir + "/bootguard");
    for (int i = 0; i < 4; ++i) {
        CHECK(bootGuardAllowsInDirWithBoot(dir.c_str(), kNow, boots[i]));
        bool load_lived = false;
        bool auto_lived = false;
        markGuardsLivedInDir(dir.c_str(), 0L, 40L, 60L, load_lived, auto_lived, boots[i]);
        CHECK(auto_lived);
    }

    removeFile(dir + "/app-guard");
    removeFile(dir + "/bootguard");
    rmdir(dir.c_str());
#endif
}

namespace {

struct RecordingHoldIo : public HoldIo {
    std::vector<unsigned> events;
    std::vector<bool> popups;
    std::vector<std::string> sends;
    ServiceState svc;
    bool has_hard_key;
    long hard_key_age_s;

    RecordingHoldIo() : has_hard_key(false), hard_key_age_s(0L) {
        svc.pid = 100;
        svc.overlay = 1;
        strcpy(svc.state, "connected");
    }

    virtual void triggerEvent(unsigned event) { events.push_back(event); }
    virtual void ownPopup(bool open) { popups.push_back(open); }
    virtual void send(const char* message) { sends.push_back(message ? message : ""); }
    virtual void log(const char*) {}
    virtual ServiceState readService() { return svc; }
    virtual bool appKeyAge(long*) { return false; }
    virtual void removeAppKey() {}
    virtual bool hardKeyAge(long* seconds) {
        if (!has_hard_key) {
            return false;
        }
        if (seconds != NULL) {
            *seconds = hard_key_age_s;
        }
        return true;
    }
};

}  // namespace

TEST_CASE(holdMachineFmRadioAfWinBackAndOwnPopupCleanup) {
    // 1. FM radio station page (523) raised without a recent hard key -> immediately won back.
    {
        RecordingHoldIo io;
        HoldMachine hm(io);
        hm.showAndHold("open", 10L);
        hm.carPlayVisible(true, 10L);
        hm.carPlayFocus(true);
        hm.poll(io.svc, 11L);  // rose
        io.events.clear();
        io.sends.clear();

        // iDrive AF tuner switches to screen 523 without any hard key.
        hm.carPlayFocus(false);
        hm.carPlayVisible(false, 20L);
        hm.screenChanged(kRadioStationScreen);
        hm.poll(io.svc, 20L);
        REQUIRE(!io.events.empty());
        CHECK_EQ(rhmi::kEvHoldCarPlay, io.events.back());
        CHECK(io.sends.empty());  // did NOT send "hide"

        // If a hard key WAS pressed 2 s ago, radio page is driver's choice -> steps aside.
        hm.carPlayVisible(true, 21L);
        hm.carPlayFocus(true);
        io.events.clear();
        io.has_hard_key = true;
        io.hard_key_age_s = 2L;
        hm.carPlayFocus(false);
        hm.carPlayVisible(false, 25L);
        hm.screenChanged(kRadioStationScreen);
        hm.poll(io.svc, 25L);
        hm.poll(io.svc, 26L);
        CHECK(io.events.empty());
        REQUIRE(!io.sends.empty());
        CHECK_EQ(std::string("hide"), io.sends.back());
    }

    // 2. Own popup closed immediately when blank state shows underneath, and never treated as iDrive popup.
    {
        RecordingHoldIo io;
        HoldMachine hm(io);
        hm.poll(io.svc, 10L);  // rose over iDrive screen -> holdViaMenu (try 1)
        hm.poll(io.svc, 11L);  // opens own popup
        REQUIRE(!io.popups.empty());
        CHECK(io.popups.back());
        io.popups.clear();
        io.sends.clear();

        hm.carPlayVisible(true, 12L);
        REQUIRE(!io.popups.empty());
        CHECK(!io.popups.back());  // ownPopup(false) immediately!
        hm.poll(io.svc, 13L);
        CHECK(!hm.popupPeek());
        CHECK(io.sends.empty());
    }
}

TEST_CASE(touchGivenBackUnderReverseAndPopupAndTakenBackBeforePictureReturns) {
    struct FakeMgr {
        bool enabled;
        int off_calls;
        int on_calls;
        static void enableFn(void* self, bool on, int /*dev*/) {
            FakeMgr* m = static_cast<FakeMgr*>(self);
            m->enabled = on;
            if (on) {
                ++m->on_calls;
            } else {
                ++m->off_calls;
            }
        }
        static bool isEnabledFn(void* self, int /*dev*/) {
            return static_cast<FakeMgr*>(self)->enabled;
        }
        static bool portKept() { return true; }
    };

    FakeMgr mgr;
    mgr.enabled = true;
    mgr.off_calls = 0;
    mgr.on_calls = 0;

    IdriveTouchSwitch sw;
    sw.manager = &mgr;
    sw.enable = &FakeMgr::enableFn;
    sw.is_enabled = &FakeMgr::isEnabledFn;
    sw.speed_lock_coded = 0;

    TouchSwitchHolder touch;
    touch.set(sw);

    struct WiredHoldIo : public RecordingHoldIo {
        TouchSwitchHolder* touch_ptr;
        bool page_visible;
        int picture_back_calls;
        WiredHoldIo() : touch_ptr(NULL), page_visible(false), picture_back_calls(0) {}
        virtual void pictureBack() {
            ++picture_back_calls;
            if (touch_ptr != NULL) {
                touch_ptr->back(page_visible, &FakeMgr::portKept);
            }
        }
    };

    WiredHoldIo io;
    io.touch_ptr = &touch;
    HoldMachine hm(io);

    // 1. CarPlay opens on blank page -> iDrive touch turned off.
    hm.showAndHold("open", 10L);
    io.page_visible = true;
    hm.carPlayVisible(true, 10L);
    hm.carPlayFocus(true);
    CHECK_EQ(static_cast<int>(TouchSwitchHolder::kTurnedOff),
             static_cast<int>(touch.shown(true, hm.pictureKeptAside(), &FakeMgr::portKept)));
    CHECK(!mgr.enabled);
    hm.poll(io.svc, 11L);
    CHECK(hm.pictureOnTop(io.svc));

    // 2. Shift into reverse -> camera covers blank page (page still visible, focus lost).
    hm.gearChanged(kReverseGear, 20L);
    hm.carPlayFocus(false);
    CHECK(!hm.pictureOnTop(io.svc));
    // First poll: waits for service to remove picture.
    CHECK_EQ(static_cast<int>(TouchSwitchHolder::kNothing),
             static_cast<int>(touch.poll(true, hm.pictureOnTop(io.svc), &FakeMgr::portKept)));
    CHECK(!mgr.enabled);
    // Second poll: hands touch back to iDrive so driver can tap camera buttons.
    CHECK_EQ(static_cast<int>(TouchSwitchHolder::kHandedBack),
             static_cast<int>(touch.poll(true, hm.pictureOnTop(io.svc), &FakeMgr::portKept)));
    CHECK(mgr.enabled);
    CHECK(touch.handedBack());

    // 3. Leave reverse -> focus returns -> pictureBack turns iDrive touch OFF before picture returns.
    hm.carPlayFocus(true);
    hm.gearChanged(1, 25L);
    CHECK(io.picture_back_calls > 0);
    CHECK(!mgr.enabled);
    CHECK(!touch.handedBack());
}

int main() {
    return test_support::runAll("test_idrive_touch");
}
