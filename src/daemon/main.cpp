// EntryNav2-CarPlay daemon (`carplayd`) entry point.

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dlfcn.h>
#include <stdarg.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <string>
#include <vector>

#include "carplay/platform/audio_route.hpp"
#include "carplay/platform/audio_source_helper.hpp"
#include "carplay/platform/bt_music_return.hpp"
#include "carplay/platform/carplay_daemon.hpp"
#include "carplay/platform/compat_check.hpp"
#include "carplay/platform/evo_audio.hpp"
#include "carplay/platform/evo_wlan.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/kept_log.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/log_copy.hpp"
#include "carplay/platform/menu_gate.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/role_swap.hpp"
#include "carplay/platform/usb_config_hold.hpp"
#include "carplay/platform/usb_update.hpp"
#include "carplay/platform/wired_firewall.hpp"
#include "carplay/platform/safe_mode.hpp"
#include "carplay/platform/speakers_setting.hpp"
#include "carplay/platform/sched_policy.hpp"
#include "carplay/platform/sem_guard.hpp"
#include "carplay/platform/service_contract.hpp"

#ifndef _WIN32
// Issue #51 (sem_guard.hpp): carplayd's own semctl(). The linker puts it into the dynamic symbol
// table (src/daemon/carplayd.dynlist), so the car's libasound, loaded later with dlopen(), calls
// this one and not libc's. Everything but a harmful removal goes to libc unchanged.
extern "C" int semctl(int semid, int semnum, int cmd, ...) {
    typedef int (*SemctlFn)(int, int, int, ...);
    static SemctlFn libc_semctl = NULL;
    if (libc_semctl == NULL) {
        void* const sym = dlsym(RTLD_NEXT, "semctl");
        if (sym == NULL) {
            errno = ENOSYS;
            return -1;
        }
        memcpy(&libc_semctl, &sym, sizeof(libc_semctl));
    }
    // The fourth argument is a union of an int and three pointers: one machine word.
    va_list ap;
    va_start(ap, cmd);
    void* const arg = va_arg(ap, void*);
    va_end(ap);
    if (cmd == IPC_RMID) {
        long key = 0L;
        unsigned long users = 0UL;
        const bool keep = carplay::platform::semRemovalHarmsOthers(
            semid, carplay::platform::systemSemGuardOps(), key, users);
        carplay::platform::semGuardNote(keep, semid, key, users);
        if (keep) {
            errno = EBUSY;
            return -1;
        }
    }
    return libc_semctl(semid, semnum, cmd, arg);
}
#endif

namespace {

#ifndef _WIN32
/// True when a library that is loaded with dlopen() gets carplayd's semctl().
bool semGuardIsBound() {
    void* const seen = dlsym(RTLD_DEFAULT, "semctl");
    int (*const mine)(int, int, int, ...) = &semctl;
    void* mine_ptr = NULL;
    memcpy(&mine_ptr, &mine, sizeof(mine_ptr));
    return seen != NULL && seen == mine_ptr;
}

/// `carplayd --sem-guard-check`: tries the guard on a semaphore and a segment of its own.
/// Prints one line and returns 0 when a removal is refused while a second process is attached
/// and goes through once that process has let go.
int semGuardCheckMain() {
    const key_t key = static_cast<key_t>(0x43500000L | (static_cast<long>(getpid()) & 0xffffL));
    const int semid = semget(key, 1, IPC_CREAT | IPC_EXCL | 0600);
    const int shmid = semid >= 0 ? shmget(key, 64, IPC_CREAT | IPC_EXCL | 0600) : -1;
    void* const mem = shmid >= 0 ? shmat(shmid, NULL, 0) : reinterpret_cast<void*>(-1);
    const char* fail = NULL;
    if (semid < 0 || shmid < 0 || mem == reinterpret_cast<void*>(-1)) {
        fail = "cannot make the test objects";
    } else if (!semGuardIsBound()) {
        fail = "semctl is not carplayd's own";
    } else {
        // "Another user" of the device: the same segment, attached once more.
        void* const other = shmat(shmid, NULL, 0);
        shmdt(mem);  // as alsa-lib does before it removes the semaphore
        errno = 0;
        if (other == reinterpret_cast<void*>(-1)) {
            fail = "cannot attach twice";
        } else if (semctl(semid, 0, IPC_RMID, NULL) == 0 || errno != EBUSY) {
            fail = "removed the semaphore of another user";
        } else if (semctl(semid, 0, GETVAL, NULL) != 0) {
            fail = "the semaphore is gone";
        }
        if (other != reinterpret_cast<void*>(-1)) {
            shmdt(other);
        }
        shmctl(shmid, IPC_RMID, NULL);
        if (fail == NULL && semctl(semid, 0, IPC_RMID, NULL) != 0) {
            fail = "kept a semaphore nobody else uses";
        }
    }
    if (fail != NULL) {
        if (mem != reinterpret_cast<void*>(-1)) {
            shmdt(mem);
        }
        if (shmid >= 0) {
            shmctl(shmid, IPC_RMID, NULL);
        }
        if (semid >= 0) {
            semctl(semid, 0, IPC_RMID, NULL);
        }
        printf("@fail|sem_guard|%s\n", fail);
        return 1;
    }
    const carplay::platform::SemGuardStats st = carplay::platform::semGuardStats();
    printf("@ok|sem_guard|kept=%lu removed=%lu\n", st.kept, st.removed);
    return 0;
}

/// `carplayd --sem-guard-check alsa`: the same with the sound library itself. A `dshare` device of
/// our own (its own key, a sound card that does not exist) cannot be opened; the library then
/// wants to remove the semaphore while a second user is attached. Touches none of the car's
/// devices.
int semGuardAlsaCheckMain(const char* library) {
    // The library adds the slave's card number, shifted by 12 bits, to the key (seen with the car's
    // libasound: key 1024 stays 1024 for card 0). Card 31 does not exist.
    const long conf_key = 0x43500000L | (static_cast<long>(getpid()) & 0xfffL);
    const key_t key = static_cast<key_t>(conf_key + (31L << 12));
    char conf_path[96];
    snprintf(conf_path, sizeof(conf_path), "/tmp/carplayd-semguard-%ld.conf",
             static_cast<long>(getpid()));
    char conf[320];
    snprintf(conf, sizeof(conf),
             "pcm.semguard {\n\ttype dshare\n\tipc_key %ld\n\tipc_perm 0600\n"
             "\tslave {\n\t\tpcm {\n\t\t\ttype hw\n\t\t\tcard 31\n\t\t}\n\t\tchannels 2\n\t}\n"
             "\tbindings.0 0\n\tbindings.1 1\n}\n",
             conf_key);
    if (!carplay::platform::writeFileAtomic(conf_path, reinterpret_cast<const uint8_t*>(conf),
                                            strlen(conf))) {
        printf("@fail|sem_guard_alsa|cannot write %s\n", conf_path);
        return 1;
    }
    setenv("ALSA_CONFIG_PATH", conf_path, 1);
    // The "other user": attached to the segment the library will find under this key.
    const int shmid = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    void* const other = shmid >= 0 ? shmat(shmid, NULL, 0) : reinterpret_cast<void*>(-1);
    std::string detail;
    bool ok = false;
    if (other == reinterpret_cast<void*>(-1)) {
        detail = "cannot make the test segment";
    } else if (!semGuardIsBound()) {
        detail = "semctl is not carplayd's own";
    } else {
        carplay::platform::AlsaLoader loader;
        std::string err;
        if (!loader.load(library, &err)) {
            detail = err;
        } else {
            const carplay::platform::SemGuardStats before = carplay::platform::semGuardStats();
            void* pcm = NULL;
            const int rc = loader.api().snd_pcm_open(
                &pcm, "semguard", carplay::platform::alsa::kStreamPlayback,
                carplay::platform::alsa::kOpenBlock);
            const carplay::platform::SemGuardStats after = carplay::platform::semGuardStats();
            const bool sem_there = semget(key, 0, 0) >= 0;
            unsigned long users_now = 0UL;
            const bool seg_there =
                carplay::platform::systemSemGuardOps().shmUsers(static_cast<long>(key), users_now);
            char line[240];
            snprintf(line, sizeof(line), "open=%d kept=%lu removed=%lu semaphore=%s "
                     "(key %ld; the guard saw key %ld with %lu user(s); segment %s, %lu user(s))",
                     rc, after.kept - before.kept, after.removed - before.removed,
                     sem_there ? "there" : "gone", static_cast<long>(key), after.last_key,
                     after.last_users, seg_there ? "there" : "gone", users_now);
            detail = line;
            if (rc >= 0 && pcm != NULL) {
                loader.api().snd_pcm_close(pcm);
                detail += " (the test device opened: nothing was tried)";
            } else {
                ok = after.kept == before.kept + 1UL && after.removed == before.removed && sem_there;
            }
        }
    }
    if (other != reinterpret_cast<void*>(-1)) {
        shmdt(other);
    }
    if (shmid >= 0) {
        shmctl(shmid, IPC_RMID, NULL);
    }
    const int semid = semget(key, 0, 0);
    if (semid >= 0) {
        semctl(semid, 0, IPC_RMID, NULL);
    }
    const int conf_semid = semget(static_cast<key_t>(conf_key), 0, 0);
    if (conf_semid >= 0) {
        semctl(conf_semid, 0, IPC_RMID, NULL);  // had the library not moved the key
    }
    carplay::platform::removeFile(conf_path);
    printf("@%s|sem_guard_alsa|%s\n", ok ? "ok" : "fail", detail.c_str());
    return ok ? 0 : 1;
}
#endif

// Only async-signal-safe work in the handler: the daemon tick polls this flag.
volatile sig_atomic_t g_stop_requested = 0;

void onSignal(int /*sig*/) { g_stop_requested = 1; }

bool parseUint(const char* s, unsigned long max_val, unsigned long& out) {
    if (!s || !*s || *s == '-') {
        return false;
    }
    char* end = NULL;
    errno = 0;
    const unsigned long v = strtoul(s, &end, 0);
    if (errno != 0 || !end || *end != '\0' || v > max_val) {
        return false;
    }
    out = v;
    return true;
}

class StableGuardTimer : public carplay::platform::TimerHandler {
public:
    explicit StableGuardTimer(carplay::platform::CrashLoopGuard& guard) : guard_(guard) {}
    virtual void onTimer(uint32_t /*timer_id*/) {
        const int64_t now_sec = carplay::platform::monotonicMillis() / 1000;
        if (guard_.markStable(now_sec)) {
            CARPLAY_LOG_INFO("safe_mode", "carplayd stable uptime reached; crash-loop guard cleared");
        }
    }

private:
    carplay::platform::CrashLoopGuard& guard_;
};

void printUsage(const char* argv0) {
    printf(
        "Usage: %s [options]\n"
        "  --port N               AirPlay control TCP port (default: 7000)\n"
        "  --data-dir PATH        Persistent data directory (default: %s)\n"
        "  --config PATH          Config file path (default: <data-dir>/carplay.conf)\n"
        "  --runtime-dir PATH     Runtime guard directory (default: /tmp)\n"
        "  --control-name NAME    Abstract Unix control socket name (default: %s)\n"
        "  --state-file PATH      Runtime state file path (default: %s)\n"
        "  --width W              Fallback display width in pixels (default: 800)\n"
        "  --height H             Fallback display height in pixels (default: 480)\n"
        "  --no-ilm-size          Do not query LayerManager for screen dimensions\n"
        "  --no-video             Disable hardware video sink (EvoVideo)\n"
        "  --no-audio             Disable ALSA audio playback & microphone capture\n"
        "  --no-input             Disable vMOST controller & UDP 30567 touchscreen\n"
        "  --no-control           Disable abstract Unix control channel\n"
        "  --no-touch             Advertise knob-only display profile\n"
        "  --volume-pill          Enable Wayland/IVI volume pill overlay (default, conf volume_pill=1)\n"
        "  --no-volume-pill       Disable Wayland/IVI volume pill overlay (fall back to dim/peek)\n"
        "  --wireless             Enable Wireless CarPlay (BT ALPS/RFCOMM + Wi-Fi AP + mDNS)\n"
        "  --no-wireless          Disable Wireless CarPlay (default)\n"
        "  --wired                Enable Wired USB CarPlay (usbfs + CDC-NCM/TAP)\n"
        "  --no-wired             Disable Wired USB CarPlay (default)\n"
        "  --mfi-i2c DEV[:ADDR]   Enable I2C MFi coprocessor auth (e.g. /dev/i2c-0:0x10; default off)\n"
        "  --no-mfi-i2c           Disable I2C MFi coprocessor auth (default)\n"
        "  --ddp-handoff          Opt-in: stop DDPServer cleanly before opening /dev/i2c-0\n"
        "  --no-ddp-handoff       Disable DDPServer handoff (default)\n"
        "  --ddp-restore MODE     DDP behavior on end: reboot_prompt (default) or none\n"
        "  --compat               Run dry-run vehicle compatibility self-check and exit\n"
        "  --self-check           Alias for --compat\n"
        "  --compat-mfi-read      With --compat and --mfi-i2c/mfi_i2c=, read CP reg 0x00 (risk: bus contention)\n"
        "  --vmost-audio-route    Ask vMOST for OEM CarPlay audio routes 0x315/0x31A (default, conf vmost_audio_route=1)\n"
        "  --no-vmost-audio-route Do not request vMOST audio routes\n"
        "  --audio-route build|remove HEX  Internal helper: one vMOST ConnectionMaster route request, then exit\n"
        "  --wlan-ap on|off WAIT_MS        Internal helper: one vMOST WLAN 0xA0.01 SelectWLANState3 request, then exit\n"
        "  --copy-logs            Copy diagnostic logs to a mounted USB stick and exit\n"
        "  --check-update         Verify a signed USB update archive without modifying / and exit\n"
        "  --install-update       Verify and atomically install a signed USB update archive, then reboot\n"
        "  --sem-guard-check [alsa [LIB]]  Try the guard for the sound devices' semaphore (#51) and exit;\n"
        "                         with alsa: on a failing open by the sound library itself\n"
        "  --firewall-cleanup     Remove the wired CarPlay ip6tables/iptables ACCEPT hole (ENTRYCARPLAY_IN/OUT) and exit\n"
        "  --service              Supervisor compatibility flag (default mode)\n"
        "  --without-menu         Start only where iDrive cannot show the CarPlay menu; otherwise the\n"
        "                         menu starts CarPlay, and this ends at once\n"
        "  --version              Show version information and exit\n"
        "  --help                 Show this help message and exit\n",
        argv0,
        carplay::platform::contract::kDataDir,
        carplay::platform::contract::kControlName,
        carplay::platform::contract::kStateFile);
}

struct CliOverrides {
    bool firewall_cleanup;
    bool copy_logs;
    bool check_update;
    bool install_update;
    bool compat_mode;
    bool compat_mfi_read;
    bool service_mode;
    bool without_menu;
    bool has_port;
    uint16_t port;
    bool has_data_dir;
    std::string data_dir;
    bool has_config_path;
    std::string config_path;
    bool has_runtime_dir;
    std::string runtime_dir;
    bool has_control_name;
    std::string control_name;
    bool has_state_file;
    std::string state_file;
    bool has_width;
    uint32_t width;
    bool has_height;
    uint32_t height;
    bool no_ilm_size;
    bool no_video;
    bool no_audio;
    bool no_input;
    bool no_control;
    bool no_touch;
    bool has_volume_pill;
    bool volume_pill;
    bool has_wireless;
    bool wireless;
    bool has_wired;
    bool wired;
    bool has_mfi_i2c;
    carplay::platform::MfiI2cConfig mfi_i2c_config;
    bool has_ddp_handoff;
    bool has_vmost_audio_route;
    bool vmost_audio_route;
    bool ddp_handoff;
    bool has_ddp_restore;
    carplay::platform::DdpRestoreMode ddp_restore;

    CliOverrides()
        : firewall_cleanup(false),
          copy_logs(false),
          check_update(false),
          install_update(false),
          compat_mode(false),
          compat_mfi_read(false),
          service_mode(false),
          without_menu(false),
          has_port(false),
          port(7000U),
          has_data_dir(false),
          data_dir(carplay::platform::contract::kDataDir),
          has_config_path(false),
          config_path(),
          has_runtime_dir(false),
          runtime_dir("/tmp"),
          has_control_name(false),
          control_name(carplay::platform::contract::kControlName),
          has_state_file(false),
          state_file(carplay::platform::contract::kStateFile),
          has_width(false),
          width(800U),
          has_height(false),
          height(480U),
          no_ilm_size(false),
          no_video(false),
          no_audio(false),
          no_input(false),
          no_control(false),
          no_touch(false),
          has_volume_pill(false),
          volume_pill(true),
          has_wireless(false),
          wireless(false),
          has_wired(false),
          wired(false),
          has_mfi_i2c(false),
          mfi_i2c_config(),
          has_ddp_handoff(false),
          has_vmost_audio_route(false),
          vmost_audio_route(true),
          ddp_handoff(false),
          has_ddp_restore(false),
          ddp_restore(carplay::platform::kDdpRestoreRebootPrompt) {}
};

}  // namespace

int main(int argc, char** argv) {
#ifdef __linux__
    // The USB stick menu entries run in iDrive's mount namespace. Where that is not the system's own,
    // a stick that was plugged in later is not mounted there: "No USB stick found" (#72).
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--copy-logs") == 0 || strcmp(argv[i], "--check-update") == 0 ||
            strcmp(argv[i], "--install-update") == 0) {
            std::string moved;
            carplay::platform::role_swap::enterMountNamespace("/proc/1/ns/mnt", moved);
            if (!moved.empty()) {
                CARPLAY_LOG_INFO("daemon", "%s", moved.c_str());
            }
            break;
        }
    }
#endif
    // alpha.9: vMOST route helper, spawned by carplayd itself (audio_route.hpp). libvmostclient
    // allows one connection per process and the daemon's belongs to EvoKnob. Nothing else of the
    // daemon starts here: no config, no crash guard, no hardware.
    if (argc == 4 && strcmp(argv[1], "--audio-route") == 0) {
        return carplay::platform::audioRouteHelperMain(argv[2], argv[3]);
    }
    // alpha.9: car-native Wi-Fi AP switch (vMOST WLAN 0xA0.01), same one-connection reason.
    if (argc == 4 && strcmp(argv[1], "--wlan-ap") == 0) {
        return carplay::platform::wlanApHelperMain(argv[2], argv[3]);
    }
    // USB role swap for wireless dongles (role_swap.hpp): owns and restores the USB controller.
    if (argc >= 6 && strcmp(argv[1], carplay::platform::role_swap::kHelperFlag) == 0) {
        return carplay::platform::roleSwapHelperMain(argc - 2, argv + 2);
    }
    // Menu "Car speakers": long-lived audio source 24.70 (audio_source_helper.hpp).
    if (argc == 3 && strcmp(argv[1], carplay::platform::audio_source::kHelperFlag) == 0) {
        return carplay::platform::audioSourceHelperMain(argv[2]);
    }
    // The iPhone's Bluetooth music after coming back (bt_music_return.hpp).
    if (argc == 3 && strcmp(argv[1], "--bt-music") == 0) {
        return carplay::platform::btMusicHelperMain(argv[2]);
    }
#ifndef _WIN32
    if (argc == 2 && strcmp(argv[1], "--sem-guard-check") == 0) {
        return semGuardCheckMain();
    }
    if (argc >= 3 && argc <= 4 && strcmp(argv[1], "--sem-guard-check") == 0 &&
        strcmp(argv[2], "alsa") == 0) {
        return semGuardAlsaCheckMain(argc == 4 ? argv[3]
                                               : carplay::platform::AlsaLoader::kDefaultLibrary);
    }
#endif
    CliOverrides cli;

    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        const char* val = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            printUsage(argv[0]);
            return 0;
        } else if (strcmp(arg, "--version") == 0 || strcmp(arg, "-V") == 0) {
            printf("carplayd (EntryNav2-CarPlay) %s\n", carplay::platform::contract::kVersion);
            return 0;
        } else if (strcmp(arg, "--copy-logs") == 0) {
            cli.copy_logs = true;
        } else if (strcmp(arg, "--check-update") == 0) {
            cli.check_update = true;
        } else if (strcmp(arg, "--install-update") == 0) {
            cli.install_update = true;
        } else if (strcmp(arg, "--compat") == 0 || strcmp(arg, "--self-check") == 0) {
            cli.compat_mode = true;
        } else if (strcmp(arg, "--firewall-cleanup") == 0) {
            cli.firewall_cleanup = true;
        } else if (strcmp(arg, "--compat-mfi-read") == 0) {
            cli.compat_mfi_read = true;
        } else if (strcmp(arg, "--service") == 0) {
            // Accepted for supervisor invocation (`carplayd --service`).
            cli.service_mode = true;
        } else if (strcmp(arg, "--without-menu") == 0) {
            cli.without_menu = true;
        } else if (strcmp(arg, "--port") == 0 && val != NULL) {
            unsigned long p = 0;
            if (!parseUint(val, 65535UL, p)) {
                printUsage(argv[0]);
                return 2;
            }
            cli.has_port = true;
            cli.port = static_cast<uint16_t>(p);
            ++i;
        } else if (strcmp(arg, "--data-dir") == 0 && val != NULL) {
            cli.has_data_dir = true;
            cli.data_dir = val;
            ++i;
        } else if (strcmp(arg, "--config") == 0 && val != NULL) {
            cli.has_config_path = true;
            cli.config_path = val;
            ++i;
        } else if (strcmp(arg, "--runtime-dir") == 0 && val != NULL) {
            cli.has_runtime_dir = true;
            cli.runtime_dir = val;
            ++i;
        } else if (strcmp(arg, "--control-name") == 0 && val != NULL) {
            cli.has_control_name = true;
            cli.control_name = val;
            ++i;
        } else if (strcmp(arg, "--state-file") == 0 && val != NULL) {
            cli.has_state_file = true;
            cli.state_file = val;
            ++i;
        } else if (strcmp(arg, "--width") == 0 && val != NULL) {
            unsigned long w = 0;
            if (!parseUint(val, 2560UL, w) || w < 320UL) {
                printUsage(argv[0]);
                return 2;
            }
            cli.has_width = true;
            cli.width = static_cast<uint32_t>(w);
            ++i;
        } else if (strcmp(arg, "--height") == 0 && val != NULL) {
            unsigned long h = 0;
            if (!parseUint(val, 1600UL, h) || h < 240UL) {
                printUsage(argv[0]);
                return 2;
            }
            cli.has_height = true;
            cli.height = static_cast<uint32_t>(h);
            ++i;
        } else if (strcmp(arg, "--no-ilm-size") == 0) {
            cli.no_ilm_size = true;
        } else if (strcmp(arg, "--no-video") == 0) {
            cli.no_video = true;
        } else if (strcmp(arg, "--no-audio") == 0) {
            cli.no_audio = true;
        } else if (strcmp(arg, "--no-input") == 0) {
            cli.no_input = true;
        } else if (strcmp(arg, "--no-control") == 0) {
            cli.no_control = true;
        } else if (strcmp(arg, "--no-touch") == 0) {
            cli.no_touch = true;
        } else if (strcmp(arg, "--volume-pill") == 0) {
            cli.has_volume_pill = true;
            cli.volume_pill = true;
        } else if (strcmp(arg, "--no-volume-pill") == 0) {
            cli.has_volume_pill = true;
            cli.volume_pill = false;
        } else if (strcmp(arg, "--wireless") == 0) {
            cli.has_wireless = true;
            cli.wireless = true;
        } else if (strcmp(arg, "--no-wireless") == 0) {
            cli.has_wireless = true;
            cli.wireless = false;
        } else if (strcmp(arg, "--wired") == 0) {
            cli.has_wired = true;
            cli.wired = true;
        } else if (strcmp(arg, "--no-wired") == 0) {
            cli.has_wired = true;
            cli.wired = false;
        } else if (strncmp(arg, "--mfi-i2c=", 10) == 0 || (strcmp(arg, "--mfi-i2c") == 0 && val != NULL)) {
            const char* spec = (strncmp(arg, "--mfi-i2c=", 10) == 0) ? (arg + 10) : val;
            std::string mfi_err;
            if (!carplay::platform::parseMfiI2cSpec(spec, cli.mfi_i2c_config, &mfi_err)) {
                fprintf(stderr, "carplayd: invalid --mfi-i2c: %s\n", mfi_err.c_str());
                return 2;
            }
            cli.has_mfi_i2c = true;
            if (strncmp(arg, "--mfi-i2c=", 10) != 0) {
                ++i;
            }
        } else if (strcmp(arg, "--no-mfi-i2c") == 0) {
            cli.has_mfi_i2c = true;
            cli.mfi_i2c_config = carplay::platform::MfiI2cConfig();
            cli.mfi_i2c_config.enabled = false;
        } else if (strcmp(arg, "--ddp-handoff") == 0) {
            cli.has_ddp_handoff = true;
            cli.ddp_handoff = true;
        } else if (strcmp(arg, "--vmost-audio-route") == 0) {
            cli.has_vmost_audio_route = true;
            cli.vmost_audio_route = true;
        } else if (strcmp(arg, "--no-vmost-audio-route") == 0) {
            cli.has_vmost_audio_route = true;
            cli.vmost_audio_route = false;
        } else if (strcmp(arg, "--no-ddp-handoff") == 0) {
            cli.has_ddp_handoff = true;
            cli.ddp_handoff = false;
        } else if (strncmp(arg, "--ddp-restore=", 14) == 0 ||
                   (strcmp(arg, "--ddp-restore") == 0 && val != NULL)) {
            const char* mode_str = (strncmp(arg, "--ddp-restore=", 14) == 0) ? (arg + 14) : val;
            if (!carplay::platform::parseDdpRestoreMode(mode_str, cli.ddp_restore)) {
                fprintf(stderr, "carplayd: invalid --ddp-restore '%s' (expected reboot_prompt|none)\n",
                        mode_str);
                return 2;
            }
            cli.has_ddp_restore = true;
            if (strncmp(arg, "--ddp-restore=", 14) != 0) {
                ++i;
            }
        } else {
            fprintf(stderr, "carplayd: unknown option: %s\n", arg);
            printUsage(argv[0]);
            return 2;
        }
    }

#ifndef _WIN32
    setenv("XDG_RUNTIME_DIR", "/run/system/0", 0);
    signal(SIGPIPE, SIG_IGN);
#endif

    const std::string resolved_config =
        cli.has_config_path ? cli.config_path
                            : carplay::platform::joinPath(cli.data_dir, "carplay.conf");

    if (cli.copy_logs) {
        return carplay::platform::copyLogsToUsbMain(cli.data_dir);
    }
    if (cli.check_update) {
        return carplay::platform::checkUpdateFromUsbMain(cli.data_dir);
    }
    if (cli.install_update) {
        return carplay::platform::installUpdateFromUsbMain(cli.data_dir);
    }

    if (cli.firewall_cleanup) {
        // systemd ExecStopPost / HMI reaper after an abnormal exit / manual recovery. Removes only
        // our ENTRYCARPLAY_IN/OUT chains and their INPUT/OUTPUT jumps, for both families; BMW
        // chains and policies are never touched. Bounded (no reactor loop needed).
        carplay::platform::DaemonFileConfig fw_file_cfg;
        std::string fw_err;
        if (!carplay::platform::loadDaemonConfigFile(resolved_config, fw_file_cfg, fw_err)) {
            fprintf(stderr, "carplayd: --firewall-cleanup: ignoring invalid config (%s)\n",
                    fw_err.c_str());
            fw_file_cfg = carplay::platform::DaemonFileConfig();
        }
        carplay::platform::WiredFirewallConfig fw_cfg;
        fw_cfg.enabled = true;
        fw_cfg.ipv6 = true;
        fw_cfg.ipv4 = true;
        fw_cfg.ip6tables_path = fw_file_cfg.wired_firewall_ip6tables;
        carplay::platform::Reactor fw_reactor;
        carplay::platform::WiredFirewall fw(fw_reactor, fw_cfg);
        const bool wired_ok = fw.cleanupSync(6000);
        // alpha.9: the wireless AP hole (ENTRYCARPLAY_WIN/WOUT) as well.
        carplay::platform::WiredFirewallConfig wfw_cfg = carplay::platform::makeWirelessFirewallConfig();
        wfw_cfg.ip6tables_path = fw_file_cfg.wired_firewall_ip6tables;
        carplay::platform::WiredFirewall wfw(fw_reactor, wfw_cfg);
        const bool wireless_ok = wfw.cleanupSync(6000);
        carplay::platform::WiredFirewall tfw(
            fw_reactor, carplay::platform::makeTouchFirewallConfig(carplay::platform::kTouchPort));
        const bool touch_ok = tfw.cleanupSync(6000);
        return (wired_ok && wireless_ok && touch_ok) ? 0 : 1;
    }

    if (cli.compat_mode) {
        carplay::platform::CompatCheckConfig compat_cfg;
        compat_cfg.data_dir = cli.data_dir;
        compat_cfg.state_file = cli.state_file;
        compat_cfg.config_file = resolved_config;
        compat_cfg.check_ilm = !cli.no_ilm_size;
        if (cli.has_wired && cli.wired && (!cli.has_wireless || !cli.wireless)) {
            compat_cfg.usb_mode = true;
        }
        if (cli.has_mfi_i2c) {
            compat_cfg.has_mfi_i2c_override = true;
            compat_cfg.mfi_i2c_config = cli.mfi_i2c_config;
        }
        compat_cfg.compat_mfi_read = cli.compat_mfi_read;
        const carplay::platform::CompatReport report =
            carplay::platform::runCompatChecks(compat_cfg);
        const std::string text = report.format();
        fwrite(text.data(), 1U, text.size(), stdout);
        fflush(stdout);
        return report.exitCode();
    }

    // Before the log is opened: where the menu starts CarPlay, its log is not ours to rotate.
    if (cli.without_menu) {
        // The service cleans up after carplayd (ExecStopPost). When it only looked for the menu, that
        // would take the flags and firewall rules away from the CarPlay the menu has started.
        const std::string left = carplay::platform::joinPath(
            cli.has_runtime_dir ? cli.runtime_dir : std::string("/run"), "entry-carplayd-menu-starts");
        if (!carplay::platform::waitForMissingMenu()) {
            carplay::platform::writeFileAtomic(left, reinterpret_cast<const uint8_t*>("1\n"), 2U);
            return 0;
        }
        carplay::platform::removeFile(left);
    }

#ifndef _WIN32
    // Redirect stdout/stderr to carplayd.log (when keep_logs/maintenance is present)
    // or /tmp/entry-carplay-service.log when launched by systemd (--service) without
    // an already-redirected file descriptor.
    if (cli.service_mode && !isatty(STDERR_FILENO)) {
        struct stat st;
        const bool already_file_or_pipe =
            (fstat(STDERR_FILENO, &st) == 0) && (S_ISREG(st.st_mode) || S_ISFIFO(st.st_mode));
        if (!already_file_or_pipe) {
            const std::string keep_marker = carplay::platform::joinPath(cli.data_dir, "keep_logs");
            const std::string maint_marker = carplay::platform::joinPath(cli.data_dir, "maintenance");
            const std::string kept_log = carplay::platform::joinPath(cli.data_dir, "carplayd.log");
            const std::string kept_old = carplay::platform::joinPath(cli.data_dir, "carplayd.old.log");
            const std::string ram_log = cli.has_runtime_dir
                ? carplay::platform::joinPath(cli.runtime_dir, "entry-carplay-service.log")
                : std::string("/tmp/entry-carplay-service.log");
            const char* chosen_log = NULL;
            const int log_fd = carplay::platform::openServiceLogFd(
                keep_marker.c_str(), maint_marker.c_str(), kept_log.c_str(), kept_old.c_str(),
                ram_log.c_str(), &chosen_log);
            if (log_fd >= 0) {
                dup2(log_fd, STDOUT_FILENO);
                dup2(log_fd, STDERR_FILENO);
                if (log_fd > STDERR_FILENO) {
                    close(log_fd);
                }
            }
        }
    }
#endif

    // 0. Never run real-time: drop an RT policy inherited from the spawning HMI thread before any
    //    worker thread exists (visit 5 RT throttling; carplayd is poll()/reactor driven).
    {
        const carplay::platform::SchedPolicyReport sched =
            carplay::platform::normalizeProcessScheduling();
        const std::string text = carplay::platform::formatSchedPolicyReport(sched);
        if (sched.was_realtime) {
            CARPLAY_LOG_WARN("daemon", "scheduling: %s", text.c_str());
        } else {
            CARPLAY_LOG_INFO("daemon", "scheduling: %s", text.c_str());
        }
    }

    // 0b. Crash recovery: a USB configuration hold flag left by a previous carplayd that died
    //     without cleaning up would keep BMW's udev revert rule suppressed (visit 6).
    const std::string usbcfg_hold_path =
        cli.has_runtime_dir
            ? carplay::platform::joinPath(cli.runtime_dir, "entry-carplayd-usbcfg-hold")
            : std::string(carplay::platform::contract::kUsbCfgHoldFile);
    carplay::platform::UsbConfigHold::removeStale(usbcfg_hold_path, "carplayd startup");
    // 0c. alpha.10 Path A: same for the USB ownership flag (while it exists, new Apple USB nodes
    //     are 0600 root:root and BMW MediaPlayer cannot open them).
    const std::string usb_own_path =
        cli.has_runtime_dir
            ? carplay::platform::joinPath(cli.runtime_dir, "entry-carplayd-usbown")
            : std::string(carplay::platform::usb_own::kFlagFile);
    carplay::platform::UsbConfigHold::removeStale(usb_own_path, "carplayd startup", "usbown");

    // 1. Load persistent configuration file (defaults: wireless=false, wired=false).
    carplay::platform::DaemonFileConfig file_cfg;
    std::string cfg_err;
    if (!carplay::platform::loadDaemonConfigFile(resolved_config, file_cfg, cfg_err)) {
        CARPLAY_LOG_ERROR("safe_mode", "carplayd: invalid config %s", cfg_err.c_str());
        fprintf(stderr, "carplayd: invalid config: %s\n", cfg_err.c_str());
        return 78;
    }

    if (!resolved_config.empty() && !carplay::platform::pathExists(resolved_config)) {
        CARPLAY_LOG_WARN("safe_mode",
                         "carplayd: no config file at %s: defaults apply (the iDrive menu "
                         "chooses USB cable or wireless)",
                         resolved_config.c_str());
    }

    // 2. Kill switch check (refuse immediately before touching hardware or crash-loop guard).
    if (!file_cfg.enabled) {
        CARPLAY_LOG_ERROR("safe_mode", "carplayd: disabled via enabled=0 in %s; exiting immediately",
                          resolved_config.c_str());
        fprintf(stderr, "carplayd: disabled via enabled=0 in %s\n", resolved_config.c_str());
        return 78;
    }
    {
        std::vector<std::string> ks_paths;
        ks_paths.push_back(carplay::platform::joinPath(cli.data_dir, "killswitch"));
        ks_paths.push_back(carplay::platform::joinPath(cli.data_dir, "app.disable"));
        if (!cli.has_data_dir) {
            ks_paths.push_back(carplay::platform::contract::kKillSwitch);
            ks_paths.push_back(carplay::platform::contract::kAppDisable);
        }
        std::string matched_ks;
        if (carplay::platform::checkKillSwitch(ks_paths, matched_ks)) {
            CARPLAY_LOG_ERROR("safe_mode",
                              "carplayd: kill switch file present (%s); exiting immediately",
                              matched_ks.c_str());
            fprintf(stderr, "carplayd: kill switch present (%s); exiting immediately\n",
                    matched_ks.c_str());
            return 78;
        }
    }

    // 3. Crash-loop guard (disables until reboot after N rapid starts within window).
    carplay::platform::CrashLoopGuardConfig guard_cfg;
    if (cli.has_runtime_dir) {
        guard_cfg.guard_file = carplay::platform::joinPath(cli.runtime_dir, "entry-carplay-crash-guard");
        guard_cfg.disabled_file =
            carplay::platform::joinPath(cli.runtime_dir, "entry-carplay-disabled-until-reboot");
    }
    guard_cfg.max_rapid_restarts = file_cfg.crash_guard_max;
    guard_cfg.window_sec = file_cfg.crash_guard_window_sec;
    guard_cfg.stable_sec = file_cfg.crash_guard_stable_sec;

    carplay::platform::CrashLoopGuard crash_guard(guard_cfg);
    {
        std::string guard_reason;
        const int64_t now_mono_sec = carplay::platform::monotonicMillis() / 1000;
        if (!crash_guard.enterStartup(now_mono_sec, guard_reason)) {
            CARPLAY_LOG_ERROR("safe_mode", "carplayd: %s", guard_reason.c_str());
            fprintf(stderr, "carplayd: %s\n", guard_reason.c_str());
            return 75;
        }
    }

    // 4. Assemble daemon config: safe defaults -> carplay.conf -> explicit CLI overrides.
    carplay::platform::CarPlayDaemonConfig cfg;
    carplay::platform::applyDaemonFileConfig(file_cfg, cfg);
    carplay::platform::setLogLevel(static_cast<carplay::platform::LogLevel>(file_cfg.log_level));
    if (file_cfg.log_level != carplay::platform::kLogInfo) {
        CARPLAY_LOG_WARN("daemon", "log_level=%s from %s",
                         file_cfg.log_level >= carplay::platform::kLogDebug ? "debug" : "warn",
                         resolved_config.c_str());
    }
    if (file_cfg.usb_cfg_hold) {
        cfg.connectivity_config.usb_bridge_config.usbcfg_hold_path = usbcfg_hold_path;
    }
    if (file_cfg.usb_own_isolate) {
        cfg.connectivity_config.usb_own_flag_path = usb_own_path;
    }

    if (cli.has_data_dir) {
        cfg.data_dir = cli.data_dir;
    }
    if (cli.has_runtime_dir) {
        cfg.ram_log_path =
            carplay::platform::joinPath(cli.runtime_dir, "entry-carplay-service.log");
    }
    // iDrive menu "USB cable instead of wireless" checkbox writes <data_dir>/usb.
    // Honor it when explicit CLI --wired/--wireless flags were not supplied.
    if (cli.without_menu) {
        // Our plugin is what switches iDrive's touchscreen off, and it is not loaded here (#110).
        cfg.touch_firewall_config =
            carplay::platform::makeTouchFirewallConfig(carplay::platform::kTouchPort);
    }
    if (!cli.has_wired && !cli.has_wireless) {
        const std::string usb_flag = carplay::platform::joinPath(cfg.data_dir, "usb");
        if (carplay::platform::pathExists(usb_flag)) {
            cfg.enable_wired = true;
            cfg.connectivity_config.enable_wired = true;
            cfg.enable_wireless = false;
            cfg.connectivity_config.enable_wireless = false;
            CARPLAY_LOG_INFO("daemon", "USB flag %s present: forcing wired=1 wireless=0",
                             usb_flag.c_str());
        } else if (!cfg.enable_wired && !cfg.enable_wireless && cli.without_menu) {
            cfg.enable_wired = true;
            cfg.connectivity_config.enable_wired = true;
            CARPLAY_LOG_INFO("daemon", "iDrive shows no CarPlay menu here: started by the service, "
                             "for the USB cable");
        } else if (!cfg.enable_wired && !cfg.enable_wireless) {
            // Unticked says wireless. carplay.conf is installed with both at 0, and nobody should have
            // to edit it over SSH.
            cfg.enable_wireless = true;
            cfg.connectivity_config.enable_wireless = true;
            CARPLAY_LOG_INFO("daemon", "wireless CarPlay is on: \"USB cable instead of wireless\" is "
                             "not ticked");
        }
    }
    // iDrive menu "Car speakers": CarPlay's own sound, played by the car itself.
    const carplay::platform::SpeakersSetting speakers =
        carplay::platform::carSpeakersSetting(cfg.data_dir);
    cfg.dongle_calls = carplay::platform::wirelessDongleTicked(cfg.data_dir);
    if (speakers != carplay::platform::kSpeakersOff) {
        cfg.audio_over_bluetooth = false;
        cfg.vmost_audio_route = true;
        cfg.own_audio_source = true;
        cfg.audio_config.media_device = "entertainment";
        cfg.audio_config.telephony_device = "entertainment";
        cfg.audio_config.telephony_channels = 2U;
        // Calls share the music's volume here: raise the quieter speech, not the car's volume.
        cfg.audio_config.call_gain_db = file_cfg.call_gain_db;
        // The car's hands-free unit is not in this call: its echo canceller is ours to replace.
        cfg.mic_config.echo_device = file_cfg.echo_cancel ? "barge_in" : "";
        // Older software has the microphone and the loudspeaker signal but not this name for the
        // two (#58, #69). The definition is that of newer software, found by frozturk to work there.
        cfg.mic_config.echo_needs = "asymed";
        cfg.mic_config.echo_definition =
            "pcm.barge_in {\n\ttype plug\n\tslave.pcm \"asymed\"\n\tslave.channels 8\n"
            "\tttable.0.0 1\n\tttable.1.2 1\n}\n";
        cfg.mic_config.call_gain_db = file_cfg.mic_gain_db;
        // Any other output is silent here: wait for the route instead of falling back.
        cfg.audio_config.media_fallback_devices.clear();
        cfg.audio_config.route_open_retry_ms = 45000U;
        cfg.audio_config.media_prebuffer_ms = 500U;
        cfg.audio_config.max_queue_ms = 1000U;
        CARPLAY_LOG_INFO("daemon", "car speakers are on%s: CarPlay audio on the car's speakers",
                         speakers == carplay::platform::kSpeakersForDongle
                             ? " for the wireless dongle (it sends calls and music through "
                               "CarPlay only)"
                             : "");
    }
    if (cli.has_control_name) {
        cfg.control_name = cli.control_name;
    }
    if (cli.has_state_file) {
        cfg.state_file = cli.state_file;
    }
    if (cli.has_port) {
        cfg.control_port = cli.port;
    }
    if (cli.has_width) {
        cfg.fallback_width = cli.width;
    }
    if (cli.has_height) {
        cfg.fallback_height = cli.height;
    }
    if (cli.no_ilm_size) {
        cfg.query_display_from_ilm = false;
    }
    if (cli.no_video) {
        cfg.enable_video = false;
    }
    if (cli.no_audio) {
        cfg.enable_audio = false;
    }
    if (cli.no_input) {
        cfg.enable_input = false;
    }
    if (cli.no_control) {
        cfg.enable_control = false;
    }
    if (cli.no_touch) {
        cfg.touch_enabled = false;
    }
    if (cli.has_volume_pill) {
        cfg.enable_volume_pill = cli.volume_pill;
    }
    if (cli.has_wireless) {
        cfg.enable_wireless = cli.wireless;
        cfg.connectivity_config.enable_wireless = cli.wireless;
    }
    if (cli.has_wired) {
        cfg.enable_wired = cli.wired;
        cfg.connectivity_config.enable_wired = cli.wired;
    }
    if (cli.has_mfi_i2c) {
        cfg.mfi_i2c_config = cli.mfi_i2c_config;
        if (cli.mfi_i2c_config.enabled && !cli.mfi_i2c_config.device_path.empty()) {
            cfg.ddp_handoff_config.i2c_device_path = cli.mfi_i2c_config.device_path;
        }
    }
    if (cli.has_ddp_handoff) {
        cfg.ddp_handoff_config.enabled = cli.ddp_handoff;
    }
    if (carplay::platform::applyMfiDefault(file_cfg.mfi_i2c_set, cli.has_mfi_i2c, cfg)) {
        CARPLAY_LOG_INFO("daemon",
                         "CarPlay: mfi_i2c not configured, using default %s "
                         "(set mfi_i2c= empty in carplay.conf to opt out)",
                         carplay::platform::kDefaultMfiI2cSpec);
    }
    if (cli.has_vmost_audio_route) {
        cfg.vmost_audio_route = cli.vmost_audio_route;
    }
    if (cli.has_ddp_restore) {
        cfg.ddp_handoff_config.restore_mode = cli.ddp_restore;
    }

    signal(SIGINT, &onSignal);
    signal(SIGTERM, &onSignal);

    cfg.stop_flag = &g_stop_requested;
    if (cfg.tick_interval_ms <= 0) {
        cfg.tick_interval_ms = 100;  // the tick is what observes stop_flag
    }

#ifndef _WIN32
    if (semGuardIsBound()) {
        CARPLAY_LOG_INFO("sem_guard", "active: a failed open of a sound device leaves the "
                         "car's semaphore alone (#51)");
    } else {
        CARPLAY_LOG_WARN("sem_guard", "NOT active: the car's library does not see carplayd's "
                         "semctl(); a failed open of a sound device can restart the head unit");
        cfg.mic_config.open_attempts = 1U;  // a busy microphone is not opened a second time
    }
#endif
    carplay::platform::CarPlayDaemon daemon(cfg);
    if (!daemon.start()) {
        return 1;
    }

    StableGuardTimer stable_timer(crash_guard);
    uint32_t stable_tid = carplay::platform::Reactor::kNoTimer;
    if (guard_cfg.stable_sec > 0 && guard_cfg.max_rapid_restarts > 0) {
        stable_tid = daemon.reactor().startTimer(guard_cfg.stable_sec * 1000, 0, &stable_timer);
    }

    daemon.reactor().run();

    if (stable_tid != carplay::platform::Reactor::kNoTimer) {
        daemon.reactor().cancelTimer(stable_tid);
    }
    const bool startup_failed = daemon.hasStartupFailure();
    daemon.stop();
    if (startup_failed) {
        return 1;
    }
    crash_guard.clearOnCleanExit();
    return 0;
}
