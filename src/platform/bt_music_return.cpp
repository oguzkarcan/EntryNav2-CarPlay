#include "carplay/platform/bt_music_return.hpp"

#include <algorithm>

#include "carplay/platform/log.hpp"
#include "carplay/platform/vmost_audio_session.hpp"

#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/net_compat.hpp"
#endif

namespace carplay {
namespace platform {

const int64_t BtMusicKeeper::kLinkGoneMs;
const int64_t BtMusicKeeper::kOtherSourceMs;
const int64_t BtMusicKeeper::kSettleMs;
const int64_t BtMusicKeeper::kRetryMs;
const unsigned BtMusicKeeper::kTries;
const int64_t BtMusicKeeper::kOpenSettleMs;
const int64_t BtMusicKeeper::kOpenQuietMs;
const int64_t BtMusicKeeper::kOpenLinkMs;
const int64_t BtMusicKeeper::kOtherLongMs;
const int64_t BtMusicKeeper::kPlayMs;
const int64_t BtMusicKeeper::kPauseMs;

BtMusicKeeper::BtMusicKeeper()
    : link_up_(true), link_since_ms_(0), playing_(false), others_(), phone_playing_(false),
      phone_since_ms_(-kPauseMs), source_since_ms_(-1), lost_(false), lost_ms_(0),
      link_lost_(false), other_since_ms_(-1), tries_(0U), next_ms_(0),
      open_since_ms_(-1), quiet_since_ms_(-1), open_done_(false), open_tries_(0U),
      open_next_ms_(0) {}

void BtMusicKeeper::onLink(bool up, int64_t now_ms) {
    if (up == link_up_) {
        return;
    }
    link_up_ = up;
    link_since_ms_ = now_ms;
    if (!up && lost_ && now_ms - lost_ms_ <= kLinkGoneMs) {
        link_lost_ = true;
    }
}

void BtMusicKeeper::onCarPlay(int64_t now_ms) {
    if (open_since_ms_ < 0) {
        open_since_ms_ = now_ms;
    }
}

void BtMusicKeeper::onPhonePlaying(bool playing, int64_t now_ms) {
    if (playing == phone_playing_) {
        return;
    }
    if (playing && now_ms - phone_since_ms_ >= kPauseMs) {
        // Play was pressed: whoever does that wants to hear it.
        open_done_ = false;
        open_tries_ = tries_ = 0U;
    }
    phone_playing_ = playing;
    phone_since_ms_ = now_ms;
}

bool BtMusicKeeper::phonePlays(int64_t now_ms) const {
    return phone_playing_ && now_ms - phone_since_ms_ >= kPlayMs;
}

void BtMusicKeeper::onTable(const std::vector<uint16_t>& table, int64_t now_ms) {
    // 0x84 and 0x85 are always there. An empty table is no answer to go by.
    bool quiet = !table.empty();
    for (size_t i = 0; i < table.size(); ++i) {
        quiet = quiet && (table[i] == 0x84U || table[i] == 0x85U);
    }
    if (quiet || table.empty()) {
        source_since_ms_ = -1;
    } else if (source_since_ms_ < 0) {
        source_since_ms_ = now_ms;
    } else if (open_since_ms_ >= 0 &&
               now_ms - std::max(open_since_ms_, source_since_ms_) >= kOtherLongMs) {
        open_done_ = true;
    }
    if (!quiet) {
        quiet_since_ms_ = -1;
    } else if (quiet_since_ms_ < 0) {
        quiet_since_ms_ = now_ms;
    }
    if (hasConnection(table, kAudioRouteBtMusic)) {
        playing_ = true;
        lost_ = link_lost_ = false;
        open_done_ = true;  // from here on it is about losing it, or about Play
        others_ = table;
        return;
    }
    if (playing_) {
        playing_ = false;
        lost_ = true;
        lost_ms_ = now_ms;
        link_lost_ = !link_up_ && now_ms - link_since_ms_ <= kLinkGoneMs;
        other_since_ms_ = -1;
        tries_ = 0U;
        next_ms_ = 0;
    }
    if (!lost_) {
        return;
    }
    bool other = false;
    for (size_t i = 0; i < table.size(); ++i) {
        other = other || !hasConnection(others_, table[i]);
    }
    if (!other) {
        other_since_ms_ = -1;  // a gong or a spoken hint is over
    } else if (other_since_ms_ < 0) {
        other_since_ms_ = now_ms;
    } else if (now_ms - other_since_ms_ >= kOtherSourceMs) {
        lost_ = link_lost_ = false;
    }
}

bool BtMusicKeeper::takeRequest(int64_t now_ms) {
    if (!phonePlays(now_ms) || !lost_ || !link_lost_ || !link_up_ || other_since_ms_ >= 0 || tries_ >= kTries ||
        now_ms - link_since_ms_ < kSettleMs || now_ms < next_ms_) {
        return false;
    }
    ++tries_;
    next_ms_ = now_ms + kRetryMs;
    return true;
}

bool BtMusicKeeper::takeOpenRequest(int64_t now_ms) {
    if (open_done_ || open_since_ms_ < 0) {
        return false;
    }
    if (!phonePlays(now_ms) || !link_up_ || now_ms - open_since_ms_ < kOpenSettleMs || now_ms - link_since_ms_ < kOpenLinkMs ||
        quiet_since_ms_ < 0 || now_ms - quiet_since_ms_ < kOpenQuietMs || now_ms < open_next_ms_) {
        return false;
    }
    if (++open_tries_ >= kTries) {
        open_done_ = true;
    }
    open_next_ms_ = now_ms + kRetryMs;
    return true;
}

void BtMusicKeeper::onOpenAnswer(bool granted, int64_t now_ms) {
    if (granted) {
        open_done_ = true;
    } else {
        open_next_ms_ = now_ms + kRetryMs;
    }
}

#ifdef __linux__

namespace {

const char kTag[] = "bt_music";
const int kTableEveryMs = 1000;

struct HelperLog {
    int fd;
    std::vector<std::string> recent;
};

/// The table is read every second: a line is only passed on when it is new.
void helperLog(const std::string& line, void* user) {
    HelperLog* l = static_cast<HelperLog*>(user);
    if (!l->recent.empty() && l->recent.back() == line) {
        return;
    }
    l->recent.assign(1U, line);
    const ssize_t ignored = ::send(l->fd, line.data(), std::min<size_t>(line.size(), 400U),
                                   MSG_NOSIGNAL | MSG_DONTWAIT);
    (void)ignored;
}

}  // namespace

int btMusicHelperLoop(int fd, const VmostApi* api) {
    HelperLog log;
    log.fd = fd;
    VmostAudioSession session(&helperLog, &log, NULL);
    if (api != NULL) {
        session.setApiOverride(api);
    }
    if (!session.open()) {
        session.close();
        return 1;
    }
    BtMusicKeeper keeper;
    int64_t next_table_ms = 0;
    bool alive = true;
    while (alive) {
        alive = session.pump(200, fd);
        uint8_t m[8];
        const ssize_t n = ::recv(fd, m, sizeof(m), MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            break;
        }
        int64_t now_ms = monotonicMillis();
        if (n == 1 && m[0] == 'C') {
            keeper.onCarPlay(now_ms);
        } else if (n == 1 && (m[0] == 'P' || m[0] == 'S')) {
            keeper.onPhonePlaying(m[0] == 'P', now_ms);
        } else if (n == 1) {
            keeper.onLink(m[0] == 'U', now_ms);
        }
        if (!alive || now_ms < next_table_ms) {
            continue;
        }
        next_table_ms = now_ms + kTableEveryMs;
        std::vector<uint16_t> table;
        if (!session.readTable(table, false)) {
            continue;
        }
        const bool waited = keeper.waiting();
        now_ms = monotonicMillis();
        keeper.onTable(table, now_ms);
        if (keeper.waiting() && !waited) {
            helperLog("the phone left while its music played: it gets the speakers back later", &log);
        }
        const bool at_open = keeper.takeOpenRequest(now_ms);
        if (at_open) {
            helperLog("the iPhone plays and the car has no source: asking for the phone's music", &log);
        }
        if (keeper.takeRequest(now_ms) || at_open) {
            const AudioRouteResult answer = session.request(true, kAudioRouteBtMusic, false);
            if (at_open) {
                keeper.onOpenAnswer(answer == kAudioRouteGranted, monotonicMillis());
            }
        }
    }
    session.close();
    return alive ? 0 : 1;
}

int btMusicHelperMain(const char* fd_text) {
    char* end = NULL;
    const long fd = fd_text != NULL ? strtol(fd_text, &end, 10) : -1;
    if (fd < 3 || fd > 1023 || end == NULL || *end != '\0') {
        return 2;
    }
    return btMusicHelperLoop(static_cast<int>(fd));
}

BtMusicReturn::BtMusicReturn() : fd_(-1), pid_(-1), told_(-1), told_carplay_(false),
                                 told_playing_(false) {}

BtMusicReturn::~BtMusicReturn() {
    stop();
}

bool BtMusicReturn::start() {
    stop();
    std::string why;
    const std::string exe = selfHelperExecutable(&why);
    int sv[2];
    if (exe.empty() || ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
        CARPLAY_LOG_WARN(kTag, "cannot start the music helper: %s",
                         exe.empty() ? why.c_str() : strerror(errno));
        return false;
    }
    char name[] = "cp-bt-music";
    char flag[] = "--bt-music";
    char number[] = "3";
    char* const argv[] = {name, flag, number, NULL};
    const pid_t child = ::fork();
    if (child == 0) {
        // Only async-signal-safe calls: carplayd has threads.
        if (sv[1] == 3) {
            if (::fcntl(3, F_SETFD, 0) != 0) {
                ::_exit(127);
            }
        } else if (::dup2(sv[1], 3) < 0) {
            ::_exit(127);
        }
        for (int f = 4; f < 1024; ++f) {
            ::close(f);
        }
        ::execv(exe.c_str(), argv);
        ::_exit(127);
    }
    ::close(sv[1]);
    if (child < 0) {
        CARPLAY_LOG_WARN(kTag, "cannot start the music helper: %s", strerror(errno));
        ::close(sv[0]);
        return false;
    }
    fd_ = sv[0];
    pid_ = child;
    told_ = -1;
    told_carplay_ = false;
    told_playing_ = false;
    return true;
}

void BtMusicReturn::tick(int link, bool carplay, bool playing) {
    if (fd_ < 0) {
        return;
    }
    for (int i = 0; i < 32; ++i) {
        char b[401];
        const ssize_t n = ::recv(fd_, b, sizeof(b), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
            break;
        }
        if (n <= 0) {
            CARPLAY_LOG_WARN(kTag, "the music helper has ended: select the phone in Media by hand");
            stop();
            return;
        }
        CARPLAY_LOG_INFO(kTag, "%s", std::string(b, static_cast<size_t>(n)).c_str());
    }
    if (link >= 0 && link != told_) {
        const char m = link != 0 ? 'U' : 'D';
        if (::send(fd_, &m, 1U, MSG_NOSIGNAL | MSG_DONTWAIT) == 1) {
            told_ = link;
        }
    }
    if (carplay && !told_carplay_) {
        const char m = 'C';
        told_carplay_ = ::send(fd_, &m, 1U, MSG_NOSIGNAL | MSG_DONTWAIT) == 1;
    }
    if (playing != told_playing_) {
        const char m = playing ? 'P' : 'S';
        if (::send(fd_, &m, 1U, MSG_NOSIGNAL | MSG_DONTWAIT) == 1) {
            told_playing_ = playing;
        }
    }
}

void BtMusicReturn::stop() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (pid_ > 0) {
        const int64_t end = monotonicMillis() + 1000;
        while (::waitpid(pid_, NULL, WNOHANG) == 0) {
            if (monotonicMillis() > end) {
                ::kill(pid_, SIGKILL);
                ::waitpid(pid_, NULL, 0);
                break;
            }
            ::usleep(20000);
        }
        pid_ = -1;
    }
}

#else

int btMusicHelperLoop(int, const VmostApi*, const char*) { return 1; }
int btMusicHelperMain(const char*) { return 1; }
BtMusicReturn::BtMusicReturn() : fd_(-1), pid_(-1), told_(-1), told_carplay_(false), told_playing_(false) {}
BtMusicReturn::~BtMusicReturn() {}
bool BtMusicReturn::start() { return false; }
void BtMusicReturn::tick(int, bool, bool) {}
void BtMusicReturn::stop() {}

#endif

}  // namespace platform
}  // namespace carplay
