#include "test_support.hpp"

#include <vector>

#include "carplay/platform/bt_music_return.hpp"

#ifdef __linux__
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <deque>
#endif

namespace plat = carplay::platform;

namespace {
std::vector<uint16_t> table(uint16_t extra) {
    std::vector<uint16_t> t;
    t.push_back(0x84U);
    t.push_back(0x85U);
    if (extra != 0U) t.push_back(extra);
    return t;
}
}  // namespace

// As recorded in the car on 2026-12-27.
TEST_CASE(musicIsAskedForOnlyAfterThePhoneLeftWithIt) {
    enum Case { kWalkAway, kLinkFirst, kRadioChosen, kNoLinkLoss, kRadioBefore, kGong, kCarDoesIt, kCases };
    for (int c = 0; c < kCases; ++c) {
        plat::BtMusicKeeper k;
        k.onPhonePlaying(true, 1000000);
        int asked = 0;
        int64_t first = 0;
        for (int64_t s = 0; s < 120; ++s) {
            const int64_t ms = 1000000 + s * 1000;
            if (c != kNoLinkLoss) {
                if (s == (c == kLinkFirst ? 9 : 12)) k.onLink(false, ms);
                if (s == 50) k.onLink(true, ms);
            }
            uint16_t extra = s < 11 ? 0xC7U : 0U;
            if (c == kRadioBefore) extra = 0x01U;
            if (c == kRadioChosen && s >= 20) extra = 0x01U;
            if (c == kGong && s >= 13 && s < 15) extra = 0x33U;
            if (c == kCarDoesIt && s >= 55) extra = 0xC7U;
            k.onTable(table(extra), ms);
            if (k.takeRequest(ms)) {
                if (++asked == 1) first = s;
            }
        }
        const bool wanted = c == kWalkAway || c == kLinkFirst || c == kGong;
        CHECK_EQ(wanted ? 3 : 0, asked);  // the car never answers here: three tries, no more
        if (wanted) CHECK_EQ(static_cast<int64_t>(58), first);
    }
}

TEST_CASE(musicIsAskedForAgainOnTheNextWalk) {
    plat::BtMusicKeeper k;
    int64_t ms = 1000000;
    k.onPhonePlaying(true, ms);
    for (int walk = 0; walk < 3; ++walk) {
        k.onTable(table(0xC7U), ms += 1000);
        k.onLink(false, ms += 1000);
        k.onTable(table(0U), ms += 1000);
        CHECK(k.waiting());
        k.onLink(true, ms += 60000);
        k.onTable(table(0U), ms);
        CHECK(!k.takeRequest(ms));
        k.onTable(table(0U), ms += 8000);
        CHECK(k.takeRequest(ms));
        k.onTable(table(0xC7U), ms += 1000);
        CHECK(!k.waiting());
        CHECK(!k.takeRequest(ms += 9000));
    }
}

// As recorded in the car on 2026-12-28: only 0x84 and 0x85 as CarPlay opened.
TEST_CASE(musicIsAskedForOnceWhenCarPlayOpensWithoutASource) {
    enum Case { kNoSource, kRadio, kMusicThere, kNoCarPlay, kVoiceFirst, kVoiceLong, kPhoneGone, kNoTable, kCases };
    for (int c = 0; c < kCases; ++c) {
        plat::BtMusicKeeper k;
        k.onPhonePlaying(true, 1000000);
        int asked = 0;
        int64_t at = -1;
        for (int64_t s = 0; s < 120; ++s) {
            const int64_t ms = 1000000 + s * 1000;
            if (s >= 5 && c != kNoCarPlay) k.onCarPlay(ms);
            if (s == 6 && c == kPhoneGone) k.onLink(false, ms);
            uint16_t extra = 0U;
            if (c == kRadio) extra = 0x01U;
            if (c == kMusicThere && s < 60) extra = 0xC7U;
            if (c == kVoiceFirst && s < 20) extra = 0x36U;
            if (c == kVoiceLong && s < 50) extra = 0x36U;
            k.onTable(c == kNoTable ? std::vector<uint16_t>() : table(extra), ms);
            if (k.takeOpenRequest(ms)) {
                ++asked;
                at = s;
                k.onOpenAnswer(true, ms);
            }
            CHECK(!k.takeRequest(ms));
        }
        CHECK_EQ(c == kNoSource || c == kVoiceFirst ? 1 : 0, asked);
        if (c == kNoSource) CHECK_EQ(static_cast<int64_t>(13), at);
        if (c == kVoiceFirst) CHECK_EQ(static_cast<int64_t>(23), at);
    }
}

// As recorded in the car on 2026-12-28 after a restart of the head unit: CarPlay opened 17 s before
// the phone's music link, and the request in between was refused.
TEST_CASE(musicAtTheOpeningWaitsForThePhonesMusicLink) {
    enum Case { kLate, kNever, kVeryLate, kRadioMeanwhile, kCases };
    for (int c = 0; c < kCases; ++c) {
        plat::BtMusicKeeper k;
        k.onPhonePlaying(true, 1000000);
        std::vector<int64_t> at;
        for (int64_t s = 0; s < 300; ++s) {
            const int64_t ms = 1000000 + s * 1000;
            if (s == 0) k.onLink(false, ms);
            if (s == 5) k.onCarPlay(ms);
            if (s == (c == kVeryLate ? 200 : 22) && c != kNever) k.onLink(true, ms);
            k.onTable(table(c == kRadioMeanwhile && s >= 15 ? 0x01U : 0U), ms);
            if (k.takeOpenRequest(ms)) {
                at.push_back(s);
                k.onOpenAnswer(true, ms);
            }
        }
        REQUIRE(at.size() == (c == kLate || c == kVeryLate ? 1U : 0U));
        if (c == kLate) CHECK_EQ(static_cast<int64_t>(25), at[0]);
        if (c == kVeryLate) CHECK_EQ(static_cast<int64_t>(203), at[0]);
    }
}

TEST_CASE(musicAtTheOpeningIsAskedForAgainAfterARefusal) {
    // Refused `c` times, each answer 2 s after the request.
    for (unsigned c = 0; c <= 3U; ++c) {
        plat::BtMusicKeeper k;
        k.onPhonePlaying(true, 990000);
        unsigned asked = 0U;
        int64_t last = -1;
        for (int64_t s = 0; s < 120; ++s) {
            const int64_t ms = 1000000 + s * 1000;
            k.onCarPlay(ms);
            k.onTable(table(0U), ms);
            if (k.takeOpenRequest(ms)) {
                if (last >= 0) CHECK(s - last >= 5);
                const bool granted = asked++ >= c;
                s += granted ? 0 : 2;
                last = s;
                k.onOpenAnswer(granted, 1000000 + s * 1000);
            }
        }
        CHECK_EQ(c < 3U ? c + 1U : 3U, asked);
    }
    // A source the driver chose after the refusal is left alone.
    plat::BtMusicKeeper k;
    k.onPhonePlaying(true, 990000);
    k.onCarPlay(1000000);
    k.onTable(table(0U), 1000000);
    REQUIRE(k.takeOpenRequest(1008000));
    k.onOpenAnswer(false, 1009000);
    k.onTable(table(0x01U), 1010000);
    CHECK(!k.takeOpenRequest(1015000));
}

// The iPhone says whether it plays (iAP2 NowPlayingUpdate). A paused phone is left alone; Play in a silent
// car asks, however long CarPlay has been open.
TEST_CASE(musicIsAskedForOnlyWhileThePhonePlays) {
    enum Case { kPaused, kPlayLater, kWalkPaused, kWalkPlayLater, kSwitchedOff, kSwitchedOffPlayAgain,
                kShortGap, kRadioThenOff, kCases };
    for (int c = 0; c < kCases; ++c) {
        plat::BtMusicKeeper k;
        std::vector<int64_t> at;
        const bool walk = c == kWalkPaused || c == kWalkPlayLater;
        const bool off = c == kSwitchedOff || c == kSwitchedOffPlayAgain || c == kShortGap;
        for (int64_t s = 0; s < 400; ++s) {
            const int64_t ms = 1000000 + s * 1000;
            if (s == 1) k.onCarPlay(ms);
            bool plays = true;
            if (c == kPaused) plays = false;
            if (c == kPlayLater) plays = s >= 300;
            if (c == kWalkPaused) plays = s < 50;
            if (c == kWalkPlayLater) plays = s < 50 || s >= 300;
            if (c == kSwitchedOffPlayAgain) plays = s < 200 || s >= 300;
            if (c == kShortGap) plays = s != 200;  // between two songs
            k.onPhonePlaying(plays, ms);
            if (walk && s == 50) k.onLink(false, ms);
            if (walk && s == 110) k.onLink(true, ms);
            uint16_t extra = 0U;
            if (walk || off) extra = s < 50 ? 0xC7U : 0U;  // `off`: the driver switched the sound off
            if (c == kRadioThenOff) extra = s < 100 ? 0x01U : 0U;
            if (!at.empty()) extra = 0xC7U;
            k.onTable(table(extra), ms);
            const bool open = k.takeOpenRequest(ms);
            if (k.takeRequest(ms) || open) {
                at.push_back(s);
                k.onOpenAnswer(true, ms);
            }
        }
        const bool wanted = c == kPlayLater || c == kWalkPlayLater || c == kSwitchedOffPlayAgain;
        CHECK_EQ(wanted ? 1U : 0U, static_cast<unsigned>(at.size()));
        if (wanted && !at.empty()) CHECK_EQ(static_cast<int64_t>(302), at[0]);
    }
}

#ifdef __linux__
namespace {
// The car's side: answers table reads and the request.
struct Car {
    struct Msg { uint16_t fkt; uint32_t op; std::vector<uint8_t> data; };
    pthread_mutex_t mu;
    plat::VmostCallback cb;
    void* user;
    int p[2];
    std::deque<Msg> out;
    bool music;
    std::vector<uint8_t> asked;
} car;

int carConnect(plat::VmostCallback cb, void* user, int) { car.cb = cb; car.user = user; return 0; }
int carReg(uint8_t, uint8_t) { return 0; }
int carFd(int* fd) { *fd = car.p[0]; return 0; }
int carDisconnect() { return 0; }
int carProcess() {
    char c[16];
    while (::read(car.p[0], c, sizeof(c)) > 0) {}
    for (;;) {
        pthread_mutex_lock(&car.mu);
        if (car.out.empty()) { pthread_mutex_unlock(&car.mu); return 0; }
        Car::Msg m = car.out.front();
        car.out.pop_front();
        pthread_mutex_unlock(&car.mu);
        struct Raw { uint16_t addr; uint8_t fb; uint8_t inst; uint16_t fkt; uint32_t op; uint16_t len; const uint8_t* data; } raw;
        memset(&raw, 0, sizeof(raw));
        raw.fb = 0x03U; raw.fkt = m.fkt; raw.op = m.op;
        raw.len = static_cast<uint16_t>(m.data.size()); raw.data = &m.data[0];
        car.cb(&raw, car.user);
    }
}
int carSend(void* v) {
    const plat::VmostMsgOut& m = *static_cast<plat::VmostMsgOut*>(v);
    pthread_mutex_lock(&car.mu);
    Car::Msg a;
    a.fkt = m.fkt;
    if (m.fkt == 0xC03U) {
        a.op = plat::kMostOpStatus;
        a.data = test_support::hexToBytes(car.music ? "0000008402008502" "00c700" : "0000008402008502");
    } else {
        a.op = plat::kMostOpResultAck;
        a.data.assign(m.data, m.data + m.len);
        car.asked = a.data;
        car.music = true;
    }
    car.out.push_back(a);
    pthread_mutex_unlock(&car.mu);
    const ssize_t ignored = ::write(car.p[1], "x", 1);
    (void)ignored;
    return 0;
}
plat::VmostApi g_api;
int g_helper_fd = -1;
void* helperThread(void*) { plat::btMusicHelperLoop(g_helper_fd, &g_api); return NULL; }
}  // namespace

TEST_CASE(musicHelperAsksTheCarForThePhonesRoute) {
    pthread_mutex_init(&car.mu, NULL);
    REQUIRE(::pipe(car.p) == 0);
    ::fcntl(car.p[0], F_SETFL, O_NONBLOCK);
    car.music = true;
    g_api.connect = &carConnect; g_api.shadowRegister = &carReg; g_api.shadowDeregister = &carReg;
    g_api.fileDescriptorGet = &carFd; g_api.processMessages = &carProcess; g_api.disconnect = &carDisconnect;
    g_api.send = &carSend; g_api.fblockRegister = &carReg; g_api.fblockDeregister = &carReg;
    int sv[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    g_helper_fd = sv[1];
    pthread_t t;
    REQUIRE(pthread_create(&t, NULL, &helperThread, NULL) == 0);
    ::usleep(1500000);
    REQUIRE(::send(sv[0], "D", 1, 0) == 1);
    pthread_mutex_lock(&car.mu);
    car.music = false;
    pthread_mutex_unlock(&car.mu);
    ::usleep(1500000);
    REQUIRE(::send(sv[0], "U", 1, 0) == 1);
    REQUIRE(::send(sv[0], "P", 1, 0) == 1);
    bool music = false;
    for (int i = 0; i < 140 && !music; ++i) {
        ::usleep(100000);
        pthread_mutex_lock(&car.mu);
        music = car.music;
        pthread_mutex_unlock(&car.mu);
        if (i < 60) CHECK(!music);  // not before the phone has settled
    }
    CHECK(music);
    ::close(sv[0]);
    pthread_join(t, NULL);
    REQUIRE(car.asked.size() == 4U);
    CHECK_EQ(0x00, static_cast<int>(car.asked[2]));
    CHECK_EQ(0xC7, static_cast<int>(car.asked[3]));
}

TEST_CASE(musicHelperAsksWhenCarPlayOpensWithoutASource) {
    ::close(car.p[0]);
    ::close(car.p[1]);
    REQUIRE(::pipe(car.p) == 0);
    ::fcntl(car.p[0], F_SETFL, O_NONBLOCK);
    car.music = false;
    car.asked.clear();
    car.out.clear();
    int sv[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    g_helper_fd = sv[1];
    pthread_t t;
    REQUIRE(pthread_create(&t, NULL, &helperThread, NULL) == 0);
    REQUIRE(::send(sv[0], "C", 1, 0) == 1);
    REQUIRE(::send(sv[0], "P", 1, 0) == 1);
    bool music = false;
    for (int i = 0; i < 140 && !music; ++i) {
        ::usleep(100000);
        pthread_mutex_lock(&car.mu);
        music = car.music;
        pthread_mutex_unlock(&car.mu);
        if (i < 60) CHECK(!music);
    }
    CHECK(music);
    ::close(sv[0]);
    pthread_join(t, NULL);
    REQUIRE(car.asked.size() == 4U);
    CHECK_EQ(0xC7, static_cast<int>(car.asked[3]));
}
#endif

int main() { return test_support::runAll("test_bt_music_return"); }
