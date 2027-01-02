// BMW HU_ENTRYNAV2 HmiMain3D RHMI plugin (`libEntryCarPlay.so`).
//
// Zero link-time dependency on BMW's proprietary `libAppFramework.A.so` / `libCoreFramework.A.so`:
// all framework symbols are resolved at runtime from `HmiMain3D`'s global symbol table via
// `dlsym(RTLD_DEFAULT, ...)` (or injected via `entryCarPlaySetFrameworkApiForTest` in unit tests).
//
// Exception safety: this library is dlopen()'d into `HmiMain3D`. Every host-callable function,
// registered RHMI/CDS delegate, posted runnable, and pthread entry point catches `...` so no C++
// exception can ever unwind into the host or terminate the process. Global path configuration uses
// static constant pointers and fixed buffers so dlopen() static initialization cannot throw.

#include "carplay/platform/entry_carplay_plugin.hpp"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef _WIN32
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <new>
#include <string>

#include "carplay/platform/car_heading.hpp"
#include "carplay/platform/evo_control.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/hold_machine.hpp"
#include "carplay/platform/idrive_touch.hpp"
#include "carplay/platform/kept_log.hpp"
#include "carplay/platform/log_copy.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/peek_timing.hpp"
#include "carplay/platform/role_swap.hpp"
#include "carplay/platform/service_contract.hpp"
#include "carplay/platform/speakers_setting.hpp"
#include "carplay/platform/update_flow.hpp"
#include "carplay/platform/vehicle_coding.hpp"

namespace carplay {
namespace platform {
namespace hmi {

namespace {

static const size_t kPluginAppStorage = 0x200U;
static const int kSlotOnError = 21;
static const int kSlotOnInit = 22;
static const int kSlotOnFinalize = 23;
static const unsigned kStatusPollMs = 1000U;
static const unsigned kSpinMs = 120U;
static const unsigned kMenuReturnPollMs = 100U;
static const long kCopyMessageHoldSec = 15L;

static const long kDefaultStopTermMs = 3000L;
static const long kDefaultStopKillMs = 8000L;
static const long kDefaultStopGiveupMs = 15000L;
static const long kDefaultLaunchDebounceMs = 3000L;

struct AppRunnable {
    void** vptr;
    void* vtbl[5];
};

BmwFrameworkApi g_fw;
bool g_fw_injected = false;
bool g_key_kept = false;  // iDrive did not get the last key press

// Trivial static initialization only (pointers to literals + zero-filled buffers)
// so dlopen() never executes throwing heap allocations.
const char* g_data_dir = contract::kDataDir;
const char* g_control_name = contract::kControlName;
const char* g_state_file = contract::kStateFile;
const char* g_app_key_file = contract::kAppKeyFile;
const char* g_hard_key_file = contract::kHardKeyFile;
const char* g_day_night_file = contract::kDayNightFile;
const char* g_media_recall_file = contract::kMediaRecallFile;
const char* g_settings_restart_file = contract::kSettingsRestartFile;
const char* g_car_source_file = contract::kCarSourceFile;
const char* g_ddp_needs_reboot_file = contract::kDdpNeedsRebootFile;
const char* g_usbcfg_hold_file = contract::kUsbCfgHoldFile;
const char* g_voice_version_file = "/etc/version";
void* (*g_voice_resolve_sym)(const char*) = NULL;
const char* g_stop_file = contract::kServiceStop;
const char* g_service_bin = contract::kService;
const char* g_supervisor_bin = contract::kSupervisor;
const char* g_service_log = contract::kServiceLog;

char g_data_dir_buf[512] = "";
char g_control_name_buf[128] = "";
char g_state_file_buf[576] = "";
char g_app_key_file_buf[576] = "";
char g_hard_key_file_buf[576] = "";
char g_day_night_file_buf[576] = "";
char g_media_recall_file_buf[576] = "";
char g_settings_restart_file_buf[576] = "";
char g_car_source_file_buf[576] = "";
char g_ddp_needs_reboot_file_buf[576] = "";
char g_usbcfg_hold_file_buf[576] = "";
char g_stop_file_buf[576] = "";
char g_service_bin_buf[576] = "";
char g_supervisor_bin_buf[576] = "";
char g_service_log_buf[576] = "";

void* g_app = NULL;
void* g_run_app = NULL;
void* g_vtbl[36];
void* g_cp_entry_vtbl[62];
bool g_home_bar_registered = false;
int g_home_bar_visible = -1;
typedef uintptr_t (*HomeBarGetUsageFn)();
typedef void* (*HomeBarUsageGetFn)(const uintptr_t* usage);
typedef void* (*HomeBarUiGetFn)(void* factory, unsigned id, bool load);
typedef void (*HomeBarSetAvailFn)(void* self, int availability);
typedef void (*HomeBarSetVisMmFn)(void* unused_self, bool visible);
typedef void (*HomeBarUiSetVisFn)(void* ui_obj, bool visible);
HomeBarGetUsageFn g_home_bar_uif_get = NULL;
HomeBarUsageGetFn g_home_bar_uif_use = NULL;
HomeBarUiGetFn g_home_bar_ui_get = NULL;
HomeBarSetAvailFn g_home_bar_set_avail = NULL;
HomeBarSetVisMmFn g_home_bar_set_vis_mm = NULL;
HomeBarUiSetVisFn g_home_bar_ui_set_vis = NULL;
void* g_home_bar_ui10 = NULL;
void* g_home_bar_entry = NULL;
void* g_cp_svc_vtbl[20];
struct HomeCarPlayServiceStub {
    void** vptr;
    unsigned char conn_delegate[12];
    unsigned char state_delegate[12];
    unsigned char popup_delegate[12];
    unsigned int empty_hmi_string[4];
};
HomeCarPlayServiceStub g_cp_svc_stub;
typedef void* (*HmiStrCopyCtorFn)(void* dst, const void* src);
HmiStrCopyCtorFn g_hmi_str_copy_ctor = NULL;
bool g_home_svc_registered = false;
volatile sig_atomic_t g_home_bar_clicked = 0;
// 10 s after iDrive app onInit (reduced from 30 s per EntryNav2-AA 0.13.0-rc.18 #302).
static const long kAutostartDelaySec = 10L;
// An autostarted carplayd that gives up during the busy boot (issue #12: the MFi chip did not
// answer in time) is started again this long after it ended, then not any more.
static const unsigned kAutostartRelaunches = 2U;
static const long kAutostartRelaunchMs[kAutostartRelaunches] = {5000L, 15000L};

long g_init_time = 0;
long g_autostart_at = 0;
bool g_stable_marked = false;
bool g_load_lived = false;
bool g_autostart_lived = false;
bool g_autostart_done = false;
long g_autostart_delay_sec = kAutostartDelaySec;
long g_autostart_relaunch_ms[kAutostartRelaunches] = {5000L, 15000L};
uint64_t g_autostart_gen = 0ULL;     // g_child_gen of the autostarted child, 0 = not watched
unsigned g_autostart_relaunches = 0U;

#ifndef CARPLAY_START_ON_OPEN
#define CARPLAY_START_ON_OPEN 0
#endif

#if CARPLAY_START_ON_OPEN
// Compile-time START_ON_OPEN=1: see startOnMenuEntry().
static const int64_t kOwnPageBackMs = 1000;
bool g_menu_focused = false;
bool g_menu_stopped = false;   // Stop was pressed and the menu has not been opened anew since
bool g_menu_covered = false;   // a call or the camera took the focus, not the driver
bool g_own_page_focused = false;  // Help or the CarPlay page
int64_t g_own_page_left_ms = -1;
#endif
#ifndef _WIN32
pthread_mutex_t g_touch_mu = PTHREAD_MUTEX_INITIALIZER;
#endif
class TouchLock {
public:
    TouchLock() {
#ifndef _WIN32
        pthread_mutex_lock(&g_touch_mu);
#endif
    }
    ~TouchLock() {
#ifndef _WIN32
        pthread_mutex_unlock(&g_touch_mu);
#endif
    }

private:
    TouchLock(const TouchLock&);
    TouchLock& operator=(const TouchLock&);
};
TouchSwitchHolder g_touch;
bool g_page_visible = false;
int g_touch_port_kept = -1;
unsigned g_touch_logs = 0U;
void touchPictureBack();
bool g_ddp_reboot_logged = false;
unsigned g_shown_text = rhmi::kTextDefault;
unsigned g_shown_row = rhmi::kTextStart;
unsigned g_shown_image = rhmi::kImgEntryIcon;
int g_stop_shown = -1;
bool g_spin_wanted = false;
bool g_spin_running = false;
unsigned g_spin_frame = 0U;
unsigned g_copy_text = rhmi::kTextCopyLogs;
long g_copy_until_sec = 0L;
UpdateFlow g_update_flow;
unsigned g_update_text = rhmi::kTextUpdate;
bool g_call_line[2] = {false, false};
int g_call_state[2] = {-1000, -1000};
int g_last_gear = kGearUnknown;
bool g_no_navigation = false;  // by the coding: carplayd turns the cluster's compass
CarHeading g_car_heading;
unsigned g_heading_lines = 0U;
int g_last_pdc = kPdcUnknown;
volatile int g_noted_gear = kGearUnknown;
// For noteSensors(): iDrive's callbacks can run beside the status poll, and must not wait. One word, so
// that it is never half written: the state's place in kNotedStates, and the two bits.
const unsigned kNotedOnScreen = 0x100U;
const unsigned kNotedKeepLogs = 0x200U;
volatile unsigned g_noted_service = 0U;
volatile unsigned g_sensor_lines = 0U;
int g_last_screen = -1000;
const int kMediaScreen = 20;     // visibleContext of Media/Radio
bool g_from_media = false;  // the Media/Radio screen was the last one before our menu
int g_last_day_night = -1000;
char g_ignition_text[2][160] = {"", ""};
unsigned g_ignition_lines = 0U;
int g_last_drive_mode[2] = {-1000, -1000};
long g_drive_mode_sub_at = -1;
int g_reset_drive_mode = -1;  // a change that may come without a popup, until the popup is there
long g_reset_drive_mode_at = 0;

AppRunnable g_status_runnable;
AppRunnable g_sub_runnable;
AppRunnable g_spin_runnable;
AppRunnable g_menu_return_runnable;
AppRunnable g_media_retry_runnable;
bool g_media_retry_posted = false;
bool g_menu_return_posted = false;
AppRunnable g_home_bar_runnable;

#ifndef _WIN32
pthread_mutex_t g_child_mu = PTHREAD_MUTEX_INITIALIZER;
pid_t g_child_pid = 0;
bool g_child_is_supervisor = false;
uint64_t g_child_gen = 0ULL;
uint64_t g_failed_gen = 0ULL;  // the last child that failed (childFailed()), once cleaned up after
int64_t g_failed_ms = 0;
pid_t g_copy_pid = 0;
pid_t g_update_pid = 0;
#endif

int64_t g_last_launch_ms = -1;
long g_stop_term_ms = kDefaultStopTermMs;
long g_stop_kill_ms = kDefaultStopKillMs;
long g_stop_giveup_ms = kDefaultStopGiveupMs;
long g_launch_debounce_ms = kDefaultLaunchDebounceMs;

bool g_stop_pending = false;
bool g_restart_after_stop = false;
bool g_settings_restart = false;  // a setting changed: start CarPlay again when possible
int64_t g_stop_start_ms = 0;
int g_stop_stage = 0;
#ifndef _WIN32
pid_t g_stop_pid = 0;
#endif
bool g_stop_from_child = false;
uint64_t g_stop_child_gen = 0ULL;

long monoSeconds() {
    return static_cast<long>(monotonicMillis() / 1000);
}

// Stack-only path formatting: safe to call from catch(...) without throwing.
void appLog(const char* fmt, ...) {
    if (g_data_dir == NULL || g_data_dir[0] == '\0') {
        return;
    }
    char log_path[576];
    const int n = snprintf(log_path, sizeof(log_path), "%s/app.log", g_data_dir);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(log_path)) {
        return;
    }
    FILE* f = fopen(log_path, "a");
    if (!f) {
        return;
    }
#ifndef _WIN32
    // Bounded like carplayd.log (kept_log.hpp): over the cap -> app.old.log, then a new app.log.
    // Runs inside HmiMain3D, possibly on several threads: stack buffers and plain syscalls only,
    // every failure is ignored. Only the file this call opened (same inode) is ever renamed.
    struct stat open_st;
    if (fstat(fileno(f), &open_st) == 0 && open_st.st_size > kKeptLogMaxBytes) {
        char old_path[576];
        const int m = snprintf(old_path, sizeof(old_path), "%s/app.old.log", g_data_dir);
        struct stat path_st;
        if (m > 0 && static_cast<size_t>(m) < sizeof(old_path) && stat(log_path, &path_st) == 0 &&
            path_st.st_dev == open_st.st_dev && path_st.st_ino == open_st.st_ino) {
            rename(log_path, old_path);
        }
        FILE* fresh = fopen(log_path, "a");
        if (fresh) {
            fclose(f);
            f = fresh;
        }
    }
#endif
    fprintf(f, "[%ld] ", monoSeconds());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

void copyPathOverride(char* buf, size_t cap, const char* src, const char*& target) {
    if (src == NULL) {
        return;
    }
    const int n = snprintf(buf, cap, "%s", src);
    if (n >= 0 && static_cast<size_t>(n) < cap) {
        target = buf;
    }
}

void resetPluginConfigToDefaults() {
    g_data_dir = contract::kDataDir;
    g_control_name = contract::kControlName;
    g_state_file = contract::kStateFile;
    g_app_key_file = contract::kAppKeyFile;
    g_key_kept = false;
    g_hard_key_file = contract::kHardKeyFile;
    g_day_night_file = contract::kDayNightFile;
    g_media_recall_file = contract::kMediaRecallFile;
    g_settings_restart_file = contract::kSettingsRestartFile;
    g_car_source_file = contract::kCarSourceFile;
    g_ddp_needs_reboot_file = contract::kDdpNeedsRebootFile;
    g_usbcfg_hold_file = contract::kUsbCfgHoldFile;
    g_voice_version_file = "/etc/version";
    g_voice_resolve_sym = NULL;
    g_stop_file = contract::kServiceStop;
    g_service_bin = contract::kService;
    g_supervisor_bin = contract::kSupervisor;
    g_service_log = contract::kServiceLog;
    g_stop_term_ms = kDefaultStopTermMs;
    g_stop_kill_ms = kDefaultStopKillMs;
    g_stop_giveup_ms = kDefaultStopGiveupMs;
    g_launch_debounce_ms = kDefaultLaunchDebounceMs;
    g_autostart_delay_sec = kAutostartDelaySec;
    for (unsigned i = 0U; i < kAutostartRelaunches; ++i) {
        g_autostart_relaunch_ms[i] = kAutostartRelaunchMs[i];
    }
}

void clearPendingStop() {
    g_stop_pending = false;
    g_stop_start_ms = 0;
    g_stop_stage = 0;
#ifndef _WIN32
    g_stop_pid = 0;
#endif
    g_stop_from_child = false;
    g_stop_child_gen = 0ULL;
}

void resetVoiceListenerStateForTest();

void resetSessionRuntimeState() {
    clearPendingStop();
    resetVoiceListenerStateForTest();
    g_restart_after_stop = false;
    g_settings_restart = false;
    g_menu_return_posted = false;
    g_last_launch_ms = -1;
    g_init_time = 0;
    g_autostart_at = 0;
    g_stable_marked = false;
    g_load_lived = false;
    g_autostart_lived = false;
    g_autostart_done = false;
    g_autostart_gen = 0ULL;
    g_autostart_relaunches = 0U;
#if CARPLAY_START_ON_OPEN
    g_menu_focused = false;
    g_menu_stopped = false;
    g_menu_covered = false;
    g_own_page_focused = false;
    g_own_page_left_ms = -1;
#endif
    {
        TouchLock lock;
        g_touch.release();
        g_touch = TouchSwitchHolder();
        g_page_visible = false;
        g_touch_port_kept = -1;
        g_touch_logs = 0U;
    }
    g_ddp_reboot_logged = false;
    g_shown_text = rhmi::kTextDefault;
    g_shown_row = rhmi::kTextStart;
    g_shown_image = rhmi::kImgEntryIcon;
    g_stop_shown = -1;
    g_spin_wanted = false;
    g_spin_running = false;
    g_spin_frame = 0U;
    g_copy_text = rhmi::kTextCopyLogs;
    g_copy_until_sec = 0L;
    g_update_flow = UpdateFlow();
    g_update_text = rhmi::kTextUpdate;
#ifndef _WIN32
    g_copy_pid = 0;
    g_update_pid = 0;
#endif
    g_call_line[0] = false;
    g_call_line[1] = false;
    g_call_state[0] = -1000;
    g_call_state[1] = -1000;
    g_ignition_text[0][0] = '\0';
    g_ignition_text[1][0] = '\0';
    g_ignition_lines = 0U;
    g_last_gear = kGearUnknown;
    g_no_navigation = false;
    g_car_heading = CarHeading();
    g_heading_lines = 0U;
    g_last_pdc = kPdcUnknown;
    g_noted_gear = kGearUnknown;
    g_sensor_lines = 0U;
    g_noted_service = 0U;
    g_media_retry_posted = false;
    g_last_screen = -1000;
    g_from_media = false;
    g_last_day_night = -1000;
    g_last_drive_mode[0] = -1000;
    g_last_drive_mode[1] = -1000;
    g_drive_mode_sub_at = -1;
    g_reset_drive_mode = -1;
    g_reset_drive_mode_at = 0;
    g_home_bar_clicked = 0;
}

void runnableNoop(void*) {
    try {
    } catch (...) {
    }
}

void makeRunnable(AppRunnable& r, void (*run_fn)(void*)) {
    memset(&r, 0, sizeof(r));
    if (g_fw.runnable_vtable != NULL) {
        memcpy(r.vtbl, g_fw.runnable_vtable, 5 * sizeof(void*));
    }
    r.vtbl[2] = reinterpret_cast<void*>(&runnableNoop);
    r.vtbl[3] = reinterpret_cast<void*>(&runnableNoop);
    r.vtbl[4] = reinterpret_cast<void*>(run_fn);
    r.vptr = r.vtbl + 2;
}

void narrowU16(const BmwBasicStringU16& value, char* text, size_t cap) {
    size_t n = 0U;
    const uint16_t* p = value.data;
    while (p != NULL && p[n] != 0U && n + 1U < cap) {
        text[n] = (p[n] < 0x80U) ? static_cast<char>(p[n]) : '?';
        ++n;
    }
    if (cap > 0U) {
        text[n] = '\0';
    }
}

/// Reading moves on in the parcel: call this once per parcel, a second read gives false.
bool parcelBool(const BmwParcelStorage& parcel) {
    bool b = false;
    if (g_fw.parcel_read_bool != NULL) {
        g_fw.parcel_read_bool(&parcel, b);
    }
    return b;
}

void triggerFocusEvent(void* app, unsigned event_id) {
    if (app != NULL && g_fw.trigger_event != NULL) {
        g_fw.trigger_event(app, event_id);
    }
}

void triggerPopupEvent(void* app, unsigned event_id, bool open) {
    if (app != NULL && g_fw.parcel_ctor_bool != NULL &&
        g_fw.trigger_event_parcel != NULL && g_fw.parcel_dtor != NULL) {
        BmwParcelStorage p;
        memset(&p, 0, sizeof(p));
        g_fw.parcel_ctor_bool(&p, open);
        g_fw.trigger_event_parcel(app, event_id, p);
        g_fw.parcel_dtor(&p);
    }
}

void updateTextModel(void* app, unsigned model_id, unsigned text_id) {
    if (app != NULL && g_fw.text_id_ctor != NULL && g_fw.update_model_text != NULL) {
        BmwTextIdStorage t;
        memset(&t, 0, sizeof(t));
        g_fw.text_id_ctor(&t, text_id);
        g_fw.update_model_text(app, model_id, t);
    }
}

void updateImageModel(void* app, unsigned model_id, unsigned image_id) {
    if (app != NULL && g_fw.image_id_ctor != NULL && g_fw.update_model_image != NULL) {
        BmwImageIdStorage img;
        memset(&img, 0, sizeof(img));
        g_fw.image_id_ctor(&img, image_id);
        g_fw.update_model_image(app, model_id, img);
    }
}

void spinRun(void*) {
    try {
        if (!g_spin_wanted || g_run_app == NULL) {
            g_spin_running = false;
            return;
        }
        const unsigned frame_id = rhmi::kImgSpinFirst + (g_spin_frame % rhmi::kSpinFrames);
        ++g_spin_frame;
        if (frame_id != g_shown_image) {
            updateImageModel(g_run_app, rhmi::kEntryImageModel, frame_id);
            g_shown_image = frame_id;
        }
        if (g_fw.post_runnable != NULL) {
            g_fw.post_runnable(g_run_app, &g_spin_runnable, kSpinMs);
        } else {
            g_spin_running = false;
        }
    } catch (...) {
        g_spin_running = false;
        appLog("spinRun: caught unexpected exception");
    }
}

void setConnectingSpinner(bool want) {
    g_spin_wanted = want;
    if (want) {
        if (!g_spin_running && g_run_app != NULL) {
            g_spin_running = true;
            g_spin_frame = 0U;
            const unsigned first = rhmi::kImgSpinFirst;
            if (first != g_shown_image) {
                updateImageModel(g_run_app, rhmi::kEntryImageModel, first);
                g_shown_image = first;
            }
            g_spin_frame = 1U;
            if (g_fw.post_runnable != NULL) {
                g_fw.post_runnable(g_run_app, &g_spin_runnable, kSpinMs);
            } else {
                g_spin_running = false;
            }
        }
        return;
    }
    if (g_run_app != NULL && g_shown_image != rhmi::kImgEntryIcon) {
        updateImageModel(g_run_app, rhmi::kEntryImageModel, rhmi::kImgEntryIcon);
        g_shown_image = rhmi::kImgEntryIcon;
    }
}

void setComponentVisible(void* app, unsigned comp_id, bool visible) {
    if (app != NULL && g_fw.parcel_ctor_bool != NULL &&
        g_fw.set_property != NULL && g_fw.parcel_dtor != NULL) {
        BmwParcelStorage p;
        memset(&p, 0, sizeof(p));
        g_fw.parcel_ctor_bool(&p, visible);
        g_fw.set_property(app, comp_id, rhmi::kPropVisible, p);
        g_fw.parcel_dtor(&p);
    }
}

void addCdsProperty(void* app,
                    const char* prop_name,
                    bool (*stub)(void*, const BmwBasicStringU16&)) {
    if (app != NULL && g_fw.bstr_ctor_cstr != NULL &&
        g_fw.cds_add_handler != NULL && g_fw.bstr_dtor != NULL) {
        BmwBasicStringChar s;
        s.data = NULL;
        g_fw.bstr_ctor_cstr(&s, prop_name);
        BmwCdsDelegate d;
        d.object = app;
        d.stub = stub;
        g_fw.cds_add_handler(app, s, 0U, d);
        g_fw.bstr_dtor(&s);
    }
}

#ifndef _WIN32
const char* pathBasename(const char* p) {
    if (!p) {
        return "";
    }
    const char* slash = strrchr(p, '/');
    return slash ? (slash + 1) : p;
}

bool isZombiePid(pid_t pid) {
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

bool pidAliveNotZombie(pid_t pid) {
    if (pid <= 1) {
        return false;
    }
    if (kill(pid, 0) != 0 && errno != EPERM) {
        return false;
    }
    return !isZombiePid(pid);
}

// Verify a PID obtained from the state file before sending SIGTERM/SIGKILL,
// guarding against PID reuse or a stale/corrupted state file.
bool verifyDaemonPid(pid_t pid) {
    if (pid <= 1 || pid == getpid()) {
        return false;
    }
    if (!pidAliveNotZombie(pid)) {
        return false;
    }
    const char* expected = pathBasename(
        (g_service_bin != NULL && g_service_bin[0] != '\0') ? g_service_bin : contract::kService);
    if (expected[0] == '\0') {
        expected = "carplayd";
    }

    char proc_exe[64];
    snprintf(proc_exe, sizeof(proc_exe), "/proc/%d/exe", static_cast<int>(pid));
    char exe_buf[512];
    const ssize_t rlen = readlink(proc_exe, exe_buf, sizeof(exe_buf) - 1U);
    bool under_qemu = false;
    if (rlen > 0) {
        exe_buf[rlen] = '\0';
        static const char kDeleted[] = " (deleted)";
        const size_t del_len = sizeof(kDeleted) - 1U;
        const size_t elen = static_cast<size_t>(rlen);
        if (elen > del_len && strcmp(exe_buf + elen - del_len, kDeleted) == 0) {
            exe_buf[elen - del_len] = '\0';
        }
        const char* exe_base = pathBasename(exe_buf);
        if (strcmp(exe_base, expected) == 0) {
            return true;
        }
        if (strncmp(exe_base, "qemu-", 5) == 0) {
            under_qemu = true;
        } else {
            return false;
        }
    }

    // Fallback to /proc/<pid>/cmdline only when running under QEMU user emulation
    // (where /proc/<pid>/exe points to qemu-arm*) or when /proc/<pid>/exe was unreadable.
    char proc_cmd[64];
    snprintf(proc_cmd, sizeof(proc_cmd), "/proc/%d/cmdline", static_cast<int>(pid));
    FILE* f = fopen(proc_cmd, "r");
    if (!f) {
        return false;
    }
    char cmd_buf[512];
    const size_t cn = fread(cmd_buf, 1, sizeof(cmd_buf) - 1U, f);
    fclose(f);
    if (cn == 0U) {
        return false;
    }
    cmd_buf[cn] = '\0';
    if (strcmp(pathBasename(cmd_buf), expected) == 0) {
        return true;
    }
    if (under_qemu) {
        const size_t arg0_len = strlen(cmd_buf);
        if (arg0_len + 1U < cn) {
            const char* arg1 = cmd_buf + arg0_len + 1U;
            if (strcmp(pathBasename(arg1), expected) == 0) {
                return true;
            }
        }
    }
    return false;
}

void ensureParentDir(const char* path) {
    if (!path || !path[0]) {
        return;
    }
    const char* slash = strrchr(path, '/');
    if (slash == NULL || slash == path) {
        return;
    }
    const size_t len = static_cast<size_t>(slash - path);
    if (len >= 512U) {
        return;
    }
    char dir[512];
    memcpy(dir, path, len);
    dir[len] = '\0';
    mkdir(dir, 0755);
}

void createStopFile(const char* path) {
    if (!path || !path[0]) {
        return;
    }
    ensureParentDir(path);
    const int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) {
        close(fd);
    }
}

const char* const kServiceEnv[] = {
    "PATH=/bin:/usr/bin:/sbin:/usr/sbin:/usr/local/bin",
    "LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib",
    "XDG_RUNTIME_DIR=/run/system/0",
    "WAYLAND_DISPLAY=wayland-0",
    "HOME=/tmp",
    NULL
};

// After carplayd died abnormally (signal, SIGKILL escalation, crash exit) its wired ip6tables
// ACCEPT hole (ENTRYCARPLAY_IN/OUT) may remain. Runs `carplayd --firewall-cleanup` (bounded
// internally to ~6 s) from the detached reaper thread; never blocks the HMI thread.
void runFirewallCleanupAfter(pid_t dead_pid) {
    const char* bin = g_service_bin;
    struct stat st;
    if (bin == NULL || bin[0] == '\0' || stat(bin, &st) != 0 || !S_ISREG(st.st_mode)) {
        return;
    }
    // Only the real daemon understands --firewall-cleanup. Any other service binary (test
    // doubles run their own executable as the "service") would re-run itself here, and every
    // abnormal exit would spawn another copy: never spawn anything but `carplayd`.
    const char* base = strrchr(bin, '/');
    base = (base != NULL) ? base + 1 : bin;
    if (strcmp(base, "carplayd") != 0) {
        return;
    }
    char* argv[] = {const_cast<char*>(bin), const_cast<char*>("--firewall-cleanup"), NULL};
    const int in_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int out_fd = open(g_service_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (in_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, in_fd, 0);
    }
    if (out_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
        posix_spawn_file_actions_adddup2(&fa, out_fd, 2);
    }
    pid_t pid = -1;
    posix_spawnattr_t at;
    int rc = -1;
    if (initServiceSpawnAttr(&at) == 0) {
        rc = posix_spawn(&pid, bin, &fa, &at, argv, const_cast<char* const*>(kServiceEnv));
        posix_spawnattr_destroy(&at);
    }
    posix_spawn_file_actions_destroy(&fa);
    if (in_fd >= 0) close(in_fd);
    if (out_fd >= 0) close(out_fd);
    if (rc != 0) {
        appLog("launch: firewall cleanup spawn after pid %d failed: %s",
               static_cast<int>(dead_pid), strerror(rc > 0 ? rc : EINVAL));
        return;
    }
    int status = 0;
    bool reaped = false;
    for (int waited_ms = 0; waited_ms < 12000 && !reaped; waited_ms += 50) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            reaped = (r == pid);
            break;
        }
        usleep(50000);
    }
    if (!reaped) {
        kill(pid, SIGTERM);
        for (int i = 0; i < 20 && !reaped; ++i) {
            usleep(50000);
            reaped = waitpid(pid, &status, WNOHANG) == pid;
        }
    }
    appLog("launch: firewall cleanup after pid %d: %s", static_cast<int>(dead_pid),
           !reaped ? "no exit status (timeout)"
                   : (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? "ok" : "failed");
}

/// Whether starting again can help: carplayd refuses with 75/78 (crash-loop guard, settings, kill
/// switch) and 127 means it could not be executed at all.
bool childFailed(int status) {
    if (!WIFEXITED(status)) {
        return false;
    }
    const int code = WEXITSTATUS(status);
    return code != 0 && code != 75 && code != 78 && code != 127;
}

// The daemon/supervisor is our child: without a waitpid() it stays a zombie after it exits,
// and kill(pid, 0) on a zombie still succeeds, so the menu would keep showing a dead service
// as running until HmiMain3D restarts.
void* reapDaemonChild(void* arg) {
    try {
        const pid_t pid = static_cast<pid_t>(reinterpret_cast<intptr_t>(arg));
        int status = 0;
        pid_t r = -1;
        do {
            r = waitpid(pid, &status, 0);
        } while (r < 0 && errno == EINTR);
        if (r == pid) {
            pthread_mutex_lock(&g_child_mu);
            const bool was_supervisor = (g_child_pid == pid) && g_child_is_supervisor;
            const uint64_t gen = (g_child_pid == pid) ? g_child_gen : 0ULL;
            if (g_child_pid == pid) {
                g_child_pid = 0;
                g_child_is_supervisor = false;
            }
            pthread_mutex_unlock(&g_child_mu);
            appLog("launch: child pid %d ended (%s %d)%s",
                   static_cast<int>(pid),
                   WIFEXITED(status) ? "exit" : "signal",
                   WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status),
                   (WIFEXITED(status) && WEXITSTATUS(status) == 127)
                       ? " : 127 = start refused before/at exec"
                       : "");
            // carplayd removes its USB configuration hold flag itself on a clean exit; after a
            // crash it would keep BMW's udev revert rule suppressed until the next start.
            if (g_usbcfg_hold_file != NULL && g_usbcfg_hold_file[0] != '\0' &&
                unlink(g_usbcfg_hold_file) == 0) {
                appLog("launch: removed USB configuration hold flag %s left by pid %d",
                       g_usbcfg_hold_file, static_cast<int>(pid));
            }
            // 0 = clean exit (carplayd removed its rules), 75/78 = start refused before any
            // wired session, 127 = exec failed: nothing to clean.
            const bool clean_exit =
                WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 75 ||
                                      WEXITSTATUS(status) == 78 || WEXITSTATUS(status) == 127);
            if (!clean_exit && !was_supervisor) {
                runFirewallCleanupAfter(pid);
            }
            // Only now: the cleanup would take a new carplayd's firewall rules away.
            if (gen != 0ULL && childFailed(status)) {
                pthread_mutex_lock(&g_child_mu);
                g_failed_gen = gen;
                g_failed_ms = monotonicMillis();
                pthread_mutex_unlock(&g_child_mu);
            }
        }
    } catch (...) {
    }
    return NULL;
}

void startDaemonReaper(pid_t pid) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        return;
    }
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t tid;
    const int rc = pthread_create(&tid, &attr, &reapDaemonChild,
                                  reinterpret_cast<void*>(static_cast<intptr_t>(pid)));
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        appLog("launch: reaper thread for pid %d failed: %s", static_cast<int>(pid), strerror(rc));
    }
}
#endif

ServiceState readCurrentServiceState() {
    ServiceState d = readServiceStateFile(g_state_file, g_control_name);
#ifndef _WIN32
    if (d.pid == 0) {
        pthread_mutex_lock(&g_child_mu);
        const pid_t cur_child = g_child_pid;
        const bool cur_is_sup = g_child_is_supervisor;
        pthread_mutex_unlock(&g_child_mu);
        if (cur_child > 1 && pidAliveNotZombie(cur_child)) {
            snprintf(d.state, sizeof(d.state), "%s", "connecting");
            d.pid = cur_is_sup ? -1 : static_cast<int>(cur_child);
            d.overlay = 0;
        }
    }
#endif
    return d;
}

void launchDaemonProcess() {
#ifndef _WIN32
    if (g_update_flow.blocksCarPlayStart()) {
        appLog("launch: suppressed while USB update is in progress");
        return;
    }
    // The state file appears only once the daemon is up; a second Start press
    // inside the debounce window must not spawn a second instance.
    const int64_t launch_now_ms = monotonicMillis();
    if (g_last_launch_ms >= 0 && launch_now_ms - g_last_launch_ms < g_launch_debounce_ms) {
        return;
    }

    pthread_mutex_lock(&g_child_mu);
    const pid_t existing_child = g_child_pid;
    pthread_mutex_unlock(&g_child_mu);
    if (existing_child > 1 && pidAliveNotZombie(existing_child)) {
        appLog("launch: child pid %d still running", static_cast<int>(existing_child));
        return;
    }

    const char* bin = g_supervisor_bin;
    bool is_supervisor = true;
    struct stat st;
    if (bin == NULL || bin[0] == '\0' || stat(bin, &st) != 0 || !S_ISREG(st.st_mode)) {
        bin = g_service_bin;
        is_supervisor = false;
        if (bin == NULL || bin[0] == '\0' || stat(bin, &st) != 0 || !S_ISREG(st.st_mode)) {
            appLog("launch: neither %s nor %s exists",
                   g_supervisor_bin ? g_supervisor_bin : "(null)",
                   g_service_bin ? g_service_bin : "(null)");
            return;
        }
    }

    // Clear any prior stop request before spawning so a fresh Start is never killed
    // by a leftover STOP file or pending escalation state.
    if (g_stop_file != NULL && g_stop_file[0] != '\0') {
        unlink(g_stop_file);
    }
    clearPendingStop();
    g_restart_after_stop = false;

    char* argv[] = {
        const_cast<char*>(bin),
        const_cast<char*>("--service"),
        NULL
    };
    int in_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    const std::string data_dir_str = (g_data_dir != NULL) ? std::string(g_data_dir) : std::string();
    const std::string keep_marker = data_dir_str.empty() ? std::string() : (data_dir_str + "/keep_logs");
    const std::string maint_marker = data_dir_str.empty() ? std::string() : (data_dir_str + "/maintenance");
    const std::string kept_log = data_dir_str.empty() ? std::string() : (data_dir_str + "/carplayd.log");
    const std::string kept_old = data_dir_str.empty() ? std::string() : (data_dir_str + "/carplayd.old.log");
    const char* chosen_log = g_service_log;
    int out_fd = openServiceLogFd(keep_marker.c_str(),
                                  maint_marker.c_str(),
                                  kept_log.c_str(),
                                  kept_old.c_str(),
                                  g_service_log,
                                  &chosen_log);
    if (in_fd < 0 || out_fd < 0) {
        if (in_fd >= 0) close(in_fd);
        if (out_fd >= 0) close(out_fd);
        return;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_fd, 0);
    posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
    posix_spawn_file_actions_adddup2(&fa, out_fd, 2);

    posix_spawnattr_t at;
    if (initServiceSpawnAttr(&at) == 0) {
        pid_t pid = -1;
        const int rc = posix_spawn(
            &pid, bin, &fa, &at, argv, const_cast<char* const*>(kServiceEnv));
        posix_spawnattr_destroy(&at);
        if (rc == 0) {
            g_last_launch_ms = launch_now_ms;
            pthread_mutex_lock(&g_child_mu);
            g_child_pid = pid;
            g_child_is_supervisor = is_supervisor;
            ++g_child_gen;
            pthread_mutex_unlock(&g_child_mu);
            appLog("launch: spawned %s pid %d (supervisor=%d)",
                   bin, static_cast<int>(pid), is_supervisor ? 1 : 0);
            startDaemonReaper(pid);
        } else {
            appLog("launch: posix_spawn(%s) failed: %s", bin, strerror(rc));
        }
    }
    posix_spawn_file_actions_destroy(&fa);
    close(in_fd);
    close(out_fd);
#endif
}

uint64_t childGen() {
#ifndef _WIN32
    pthread_mutex_lock(&g_child_mu);
    const uint64_t gen = g_child_gen;
    pthread_mutex_unlock(&g_child_mu);
    return gen;
#else
    return 0ULL;
#endif
}

/// Starts carplayd without the driver asking, and watches that child for stepAutostartRelaunch().
void launchAutostart(long up_sec) {
    const uint64_t before = childGen();
    g_autostart_at = up_sec;
    g_autostart_lived = false;
    launchDaemonProcess();
    const uint64_t after = childGen();
    g_autostart_gen = (after != before) ? after : 0ULL;
}

/// Starts an autostarted carplayd that failed again, up to kAutostartRelaunches times. Any stop
/// request ends this (beginDaemonStop()), and so does any other start.
void stepAutostartRelaunch(long now_sec, long up_sec) {
#ifndef _WIN32
    if (g_autostart_gen == 0ULL) {
        return;
    }
    pthread_mutex_lock(&g_child_mu);
    const uint64_t gen = g_child_gen;
    const uint64_t failed_gen = g_failed_gen;
    const int64_t failed_ms = g_failed_ms;
    pthread_mutex_unlock(&g_child_mu);
    if (gen != g_autostart_gen) {
        g_autostart_gen = 0ULL;  // started by hand since
        return;
    }
    if (failed_gen != gen) {
        return;
    }
    if (g_autostart_relaunches >= kAutostartRelaunches) {
        appLog("autostart: failed again after %u more starts; use Start Apple CarPlay",
               g_autostart_relaunches);
        g_autostart_gen = 0ULL;
        return;
    }
    if (monotonicMillis() - failed_ms < g_autostart_relaunch_ms[g_autostart_relaunches] ||
        g_stop_pending || g_restart_after_stop || g_update_flow.blocksCarPlayStart()) {
        return;
    }
    if (!pathExists(std::string(g_data_dir) + "/autostart") || readCurrentServiceState().pid != 0) {
        g_autostart_gen = 0ULL;
        return;
    }
    if (!bootGuardAllowsInDir(g_data_dir, now_sec)) {
        appLog("autostart: not started again: blocked by the boot guard");
        g_autostart_gen = 0ULL;
        return;
    }
    ++g_autostart_relaunches;
    appLog("autostart: CarPlay failed to start; starting it again (%u of %u)",
           g_autostart_relaunches, kAutostartRelaunches);
    launchAutostart(up_sec);
#else
    (void)now_sec;
    (void)up_sec;
#endif
}

void driveDaemonStop() {
#ifndef _WIN32
    if (!g_stop_pending) {
        return;
    }

    pthread_mutex_lock(&g_child_mu);
    const pid_t cur_child = g_child_pid;
    const bool cur_is_sup = g_child_is_supervisor;
    const uint64_t cur_gen = g_child_gen;
    pthread_mutex_unlock(&g_child_mu);

    const bool child_alive = (cur_child > 1) && pidAliveNotZombie(cur_child);

    // 1. Direct child mode (`contract::kService` spawned by us).
    if (g_stop_from_child) {
        if (cur_child <= 1 || cur_gen != g_stop_child_gen || !child_alive) {
            appLog("stop: spawned daemon pid %d exited", static_cast<int>(g_stop_pid));
            clearPendingStop();
            return;
        }
        const pid_t target = cur_child;
        const int64_t elapsed = monotonicMillis() - g_stop_start_ms;
        if (g_stop_stage == 0 && elapsed >= g_stop_term_ms) {
            appLog("stop: daemon pid %d still alive after %ld ms -> SIGTERM",
                   static_cast<int>(target), static_cast<long>(elapsed));
            if (target > 1 && target != getpid()) {
                kill(target, SIGTERM);
            }
            g_stop_stage = 1;
        } else if (g_stop_stage == 1 && elapsed >= g_stop_kill_ms) {
            appLog("stop: daemon pid %d still alive after %ld ms -> SIGKILL",
                   static_cast<int>(target), static_cast<long>(elapsed));
            if (target > 1 && target != getpid()) {
                kill(target, SIGKILL);
            }
            g_stop_stage = 2;
        } else if (g_stop_stage == 2 && elapsed >= g_stop_giveup_ms) {
            appLog("stop: daemon pid %d survived SIGKILL; clearing pending stop",
                   static_cast<int>(target));
            g_restart_after_stop = false;
            clearPendingStop();
        }
        return;
    }

    // 2. Supervisor mode (`contract::kSupervisor` child, `carplayd` PID from state file)
    //    or pre-existing daemon discovered only via state file.
    const ServiceState d = readServiceStateFile(g_state_file, NULL);
    const pid_t state_pid = (d.pid > 1) ? static_cast<pid_t>(d.pid) : g_stop_pid;
    bool state_pid_verified = false;
    if (state_pid > 1) {
        if (cur_child > 1 && !cur_is_sup && cur_child == state_pid && child_alive) {
            state_pid_verified = true;
        } else {
            state_pid_verified = verifyDaemonPid(state_pid);
        }
    }

    const bool daemon_alive = state_pid_verified && pidAliveNotZombie(state_pid);
    const bool sup_alive = (cur_child > 1 && cur_is_sup && child_alive);

    if (!daemon_alive && !sup_alive && !controlAnswers(g_control_name, 50)) {
        appLog("stop: service exited");
        clearPendingStop();
        return;
    }

    const int64_t elapsed = monotonicMillis() - g_stop_start_ms;
    if (!daemon_alive) {
        // Supervisor is still finishing cleanup (never signalled directly), or daemon PID unknown.
        if (elapsed >= g_stop_giveup_ms) {
            appLog("stop: giving up after %ld ms (sup_alive=%d)",
                   static_cast<long>(elapsed), sup_alive ? 1 : 0);
            g_restart_after_stop = false;
            clearPendingStop();
        }
        return;
    }

    if (g_stop_stage == 0 && elapsed >= g_stop_term_ms) {
        appLog("stop: verified daemon pid %d still alive after %ld ms -> SIGTERM",
               static_cast<int>(state_pid), static_cast<long>(elapsed));
        if (state_pid > 1 && state_pid != getpid() && verifyDaemonPid(state_pid)) {
            kill(state_pid, SIGTERM);
        }
        g_stop_stage = 1;
    } else if (g_stop_stage == 1 && elapsed >= g_stop_kill_ms) {
        appLog("stop: verified daemon pid %d still alive after %ld ms -> SIGKILL",
               static_cast<int>(state_pid), static_cast<long>(elapsed));
        if (state_pid > 1 && state_pid != getpid() && verifyDaemonPid(state_pid)) {
            kill(state_pid, SIGKILL);
        }
        g_stop_stage = 2;
    } else if (g_stop_stage == 2 && elapsed >= g_stop_giveup_ms) {
        appLog("stop: verified daemon pid %d survived SIGKILL; clearing pending stop",
               static_cast<int>(state_pid));
        g_restart_after_stop = false;
        clearPendingStop();
    }
#endif
}

class AppHoldIo : public HoldIo {
public:
    virtual void triggerEvent(unsigned event) {
        triggerFocusEvent(g_run_app, event);
    }
    virtual void ownPopup(bool open) {
        triggerPopupEvent(g_run_app, rhmi::kEvOwnPopup, open);
    }
    virtual void send(const char* message) {
        sendControl(g_control_name, message);
    }
    virtual void log(const char* line) {
        appLog("%s", line ? line : "");
    }
    virtual ServiceState readService() {
        return readCurrentServiceState();
    }
    static bool fileAgeSec(const char* path, long* seconds) {
#ifndef _WIN32
        struct stat st;
        if (path == NULL || stat(path, &st) != 0) {
            return false;
        }
        const time_t now = time(NULL);
        if (seconds != NULL) {
            *seconds = (now >= st.st_mtime) ? static_cast<long>(now - st.st_mtime) : 0L;
        }
        return true;
#else
        (void)path;
        (void)seconds;
        return false;
#endif
    }
    virtual bool appKeyAge(long* seconds) {
        return !noteIsForNothing(appKeyNote(), g_key_kept) && fileAgeSec(g_app_key_file, seconds);
    }
    virtual bool appKeyIsMedia() {
        return appKeyNote() == "appkey MEDIA\n";
    }
    static std::string appKeyNote() {
        std::vector<uint8_t> bytes;
        if (g_app_key_file == NULL || readFileBounded(g_app_key_file, 63U, bytes) != kFileReadOk) {
            return std::string();
        }
        return std::string(bytes.begin(), bytes.end());
    }
    virtual void removeAppKey() {
        removeFile(g_app_key_file);
    }
    virtual bool hardKeyAge(long* seconds) {
        return fileAgeSec(g_hard_key_file, seconds);
    }
    virtual bool telKeyAge(long* seconds) {
        return fileAgeSec(contract::kTelKeyFile, seconds);
    }
    virtual void removeTelKey() {
        removeFile(contract::kTelKeyFile);
    }
    virtual void pictureBack() {
        touchPictureBack();
    }
};

AppHoldIo g_hold_io;
HoldMachine g_hold(g_hold_io);

bool callActive() {
    return g_call_line[0] || g_call_line[1];
}

bool readyToShow(const ServiceState& d) {
    return d.is("connected") && !g_stop_pending && !callActive() && g_last_gear != kReverseGear;
}

bool guardedByOverlay() {
    const ServiceState d = readCurrentServiceState();
    if (d.onScreen()) {
        appLog("menu: ignored click while CarPlay overlay is on screen");
        return true;
    }
    return false;
}

bool entryDirectEnabled() {
    if (g_data_dir == NULL || g_data_dir[0] == '\0') {
        return false;
    }
    return pathExists(std::string(g_data_dir) + "/entry-direct");
}

std::string dataPath(const char* name) { return std::string(g_data_dir) + "/" + name; }

void syncSettingsModels(void* app) {
    if (app == NULL || g_fw.update_model_bool == NULL ||
        g_data_dir == NULL || g_data_dir[0] == '\0') {
        return;
    }
    g_fw.update_model_bool(app, rhmi::kAutostartModel,
                           pathExists(std::string(g_data_dir) + "/autostart"));
    g_fw.update_model_bool(app, rhmi::kUsbCableModel,
                           pathExists(std::string(g_data_dir) + "/usb"));
    g_fw.update_model_bool(app, rhmi::kKeepLogsModel,
                           pathExists(std::string(g_data_dir) + "/keep_logs"));
    g_fw.update_model_bool(app, rhmi::kDongleModel, pathExists(dataPath(contract::kDongleFlagName)));
    g_fw.update_model_bool(app, rhmi::kSpeakersModel,
                           carSpeakersSetting(g_data_dir) != kSpeakersOff);
    g_fw.update_model_bool(app, rhmi::kKombiModel, !pathExists(dataPath(contract::kKombiOffName)));
}

#ifndef _WIN32
bool spawnHelperSubprocess(const char* flag, pid_t& pid_out) {
    pid_out = 0;
    const char* bin = g_service_bin;
    struct stat st;
    if (bin == NULL || bin[0] == '\0' || stat(bin, &st) != 0 || !S_ISREG(st.st_mode)) {
        appLog("helper %s: binary %s missing", flag ? flag : "", bin ? bin : "(null)");
        return false;
    }
    const char* data_dir = (g_data_dir != NULL && g_data_dir[0] != '\0') ? g_data_dir : contract::kDataDir;
    char* argv[] = {
        const_cast<char*>(bin),
        const_cast<char*>(flag),
        const_cast<char*>("--data-dir"),
        const_cast<char*>(data_dir),
        NULL
    };
    const int in_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    const int out_fd = open(g_service_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (in_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, in_fd, 0);
    }
    if (out_fd >= 0) {
        posix_spawn_file_actions_adddup2(&fa, out_fd, 1);
        posix_spawn_file_actions_adddup2(&fa, out_fd, 2);
    }
    posix_spawnattr_t at;
    int rc = -1;
    pid_t pid = -1;
    if (initServiceSpawnAttr(&at) == 0) {
        rc = posix_spawn(&pid, bin, &fa, &at, argv, const_cast<char* const*>(kServiceEnv));
        posix_spawnattr_destroy(&at);
    }
    posix_spawn_file_actions_destroy(&fa);
    if (in_fd >= 0) close(in_fd);
    if (out_fd >= 0) close(out_fd);
    if (rc != 0 || pid <= 0) {
        appLog("helper %s: posix_spawn failed: %s", flag ? flag : "", strerror(rc > 0 ? rc : EINVAL));
        return false;
    }
    pid_out = pid;
    appLog("helper %s: spawned pid %d", flag ? flag : "", static_cast<int>(pid));
    return true;
}
#endif

void setCopyLogsText(unsigned text_id) {
    if (text_id != g_copy_text) {
        g_copy_text = text_id;
        if (g_run_app != NULL) {
            updateTextModel(g_run_app, rhmi::kCopyLogsModel, text_id);
        }
    }
}

void syncUpdateModelText() {
    const unsigned want = g_update_flow.textId();
    if (want != g_update_text) {
        g_update_text = want;
        if (g_run_app != NULL) {
            updateTextModel(g_run_app, rhmi::kUpdateModel, want);
        }
    }
}

void beginDaemonStop(const char* reason_tag);

void executeUpdateAction(UpdateFlow::Action act, long up_sec) {
    if (act == UpdateFlow::kActionNone) {
        syncUpdateModelText();
        return;
    }
    if (act == UpdateFlow::kActionStopCarPlay) {
        g_restart_after_stop = false;
        beginDaemonStop("usb update");
        syncUpdateModelText();
        return;
    }
#ifndef _WIN32
    const char* flag = (act == UpdateFlow::kActionStartCheck) ? "--check-update" : "--install-update";
    if (!spawnHelperSubprocess(flag, g_update_pid)) {
        g_update_flow.spawnFailed(up_sec);
    }
#else
    g_update_flow.spawnFailed(up_sec);
#endif
    syncUpdateModelText();
}

void pollCopyLogsHelper(long up_sec) {
#ifndef _WIN32
    if (g_copy_pid > 0) {
        int status = 0;
        const pid_t r = waitpid(g_copy_pid, &status, WNOHANG);
        if (r == g_copy_pid) {
            g_copy_pid = 0;
            unsigned tid = rhmi::kTextCopyLogsFailed;
            if (WIFEXITED(status)) {
                const int ec = WEXITSTATUS(status);
                if (ec == static_cast<int>(kLogCopyOk)) {
                    tid = rhmi::kTextCopyLogsDone;
                } else if (ec == static_cast<int>(kLogCopyNoStick)) {
                    tid = rhmi::kTextCopyLogsNoStick;
                } else if (ec == static_cast<int>(kLogCopyNoLogs)) {
                    tid = rhmi::kTextCopyLogsNone;
                }
            }
            g_copy_until_sec = up_sec + kCopyMessageHoldSec;
            setCopyLogsText(tid);
            return;
        } else if (r < 0 && errno != EINTR) {
            g_copy_pid = 0;
            g_copy_until_sec = up_sec + kCopyMessageHoldSec;
            setCopyLogsText(rhmi::kTextCopyLogsFailed);
            return;
        }
        return;
    }
#endif
    if (g_copy_until_sec > 0L && up_sec >= g_copy_until_sec) {
        g_copy_until_sec = 0L;
        setCopyLogsText(rhmi::kTextCopyLogs);
    }
}

void pollUpdateHelper(long up_sec, const ServiceState& d) {
#ifndef _WIN32
    if (g_update_pid > 0) {
        int status = 0;
        const pid_t r = waitpid(g_update_pid, &status, WNOHANG);
        if (r == g_update_pid) {
            g_update_pid = 0;
            const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            g_update_flow.helperExited(code, up_sec);
        } else if (r < 0 && errno != EINTR) {
            g_update_pid = 0;
            g_update_flow.helperExited(-1, up_sec);
        }
    }
#endif
    const UpdateFlow::VehicleState car(d.pid != 0, !callActive() && g_last_gear != kReverseGear);
    const UpdateFlow::Action act = g_update_flow.poll(up_sec, car);
    executeUpdateAction(act, up_sec);
    if (g_update_flow.takeRestartCarPlay() && d.pid == 0) {
        launchDaemonProcess();
    }
}

#ifndef _WIN32
// Runs 10 ms after the Home Screen red "Apple CarPlay" bar click on AppFramework's
// runnable thread, outside HmiMain3D's synchronous CHmiMainMenuCommand::click() lock.
void homeBarClickRun(void*) {
    try {
        if (!g_home_bar_clicked) {
            return;
        }
        g_home_bar_clicked = 0;
        appLog("home-carplay-bar: deferred click opening EntryCarPlay");
        const ServiceState d = readCurrentServiceState();
        if (readyToShow(d)) {
            g_hold.showAndHold("home carplay bar", monoSeconds());
        } else if (g_run_app != NULL) {
            triggerFocusEvent(g_run_app, rhmi::kEvOpenMenu);
        }
    } catch (...) {
        appLog("homeBarClickRun: caught unexpected exception");
    }
}

// ID6L Home Screen red "Apple CarPlay" bar click path (proven from HmiMain3D core dump):
// ID56SeeNowTablet -> eSignal_clickCarPlayPad -> ID_SIGNAL_CLICKAPPLECARPLAYTOUCHHOOK ->
// CHmiHomeTouchHandling::catchWidgetSignals -> hmiplugin::get<IHmiCarPlayService>() ->
// vtable+0x1c (IHmiCarPlayService::requestCarPlayUI). Without a registered IHmiCarPlayService,
// catchWidgetSignals dereferences NULL and SIGSEGVs HmiMain3D.
// We register a minimal benign IHmiCarPlayService stub (only when factory CarPlay is absent)
// where requestCarPlayUI defers opening EntryCarPlay and all other slots report inactive/empty.
void cpSvcNoop(void*) {}
bool cpSvcReturnFalse(void*) { return false; }
int cpSvcWhoControlsNative(void*, int) { return 0; }
bool cpSvcProcessHardKey(void*, unsigned) { return false; }
void* cpSvcGetPhoneString(void* out_sret, void* self) {
    HomeCarPlayServiceStub* const stub = static_cast<HomeCarPlayServiceStub*>(self);
    if (out_sret != NULL && stub != NULL && g_hmi_str_copy_ctor != NULL) {
        g_hmi_str_copy_ctor(out_sret, stub->empty_hmi_string);
    }
    return out_sret;
}
void* cpSvcGetConnDelegate(void* self) {
    return static_cast<HomeCarPlayServiceStub*>(self)->conn_delegate;
}
void* cpSvcGetStateDelegate(void* self) {
    return static_cast<HomeCarPlayServiceStub*>(self)->state_delegate;
}
void* cpSvcGetPopupDelegate(void* self) {
    return static_cast<HomeCarPlayServiceStub*>(self)->popup_delegate;
}
void cpSvcRequestCarPlayUI(void*, const void*) {
    try {
        appLog("home-carplay-bar: requestCarPlayUI called, deferring 10 ms");
        g_home_bar_clicked = 1;
        if (g_run_app != NULL && g_fw.post_runnable != NULL) {
            g_fw.post_runnable(g_run_app, &g_home_bar_runnable, 10U);
        }
    } catch (...) {
        appLog("home-carplay-bar: requestCarPlayUI caught unexpected exception");
    }
}

bool registerHomeCarPlayServiceStub() {
    if (g_home_svc_registered) {
        return true;
    }
    typedef void* (*PmGetInstanceFn)();
    typedef void* (*RegStaticCpFn)(void* plugin_mgr, void* svc_ref, void* empty_shared_ptr);
    typedef void* (*HmiStrCharCtorFn)(void* dst, const char* s);

    void* sym_pm_inst = dlsym(RTLD_DEFAULT, "_ZN9hmiplugin17CHmiPluginManager11getInstanceEv");
    void* sym_reg_cp = dlsym(
        RTLD_DEFAULT,
        "_ZN9hmiplugin17CHmiPluginManager20registerStaticPluginI18IHmiCarPlayServiceS2_EEPN15PluginFramework16StaticClassProxyERT_N5boost10shared_ptrINS3_16PluginProxyScopeEEE");
    void* sym_vtv_cp = dlsym(RTLD_DEFAULT, "_ZTV18CHmiCarPlayService");
    void* sym_ti_icp = dlsym(RTLD_DEFAULT, "_ZTI18IHmiCarPlayService");
    void* sym_is_conn = dlsym(RTLD_DEFAULT, "_ZNK18CHmiCarPlayService18isCarPlayConnectedEv");
    void* sym_req_ui = dlsym(
        RTLD_DEFAULT, "_ZN18CHmiCarPlayService16requestCarPlayUIERK10THmiStringItE");
    void* sym_conn_del = dlsym(
        RTLD_DEFAULT, "_ZN18CHmiCarPlayService28getConnectionChangedDelegateEv");
    void* sym_notif_done = dlsym(RTLD_DEFAULT, "_ZN18CHmiCarPlayService19setNotificationDoneEv");
    void* sym_str_char = dlsym(RTLD_DEFAULT, "_ZN10THmiStringItEC1ItvEEPKc");
    void* sym_str_copy = dlsym(RTLD_DEFAULT, "_ZN10THmiStringItEC1ERKS0_");

    if (sym_pm_inst == NULL || sym_reg_cp == NULL || sym_vtv_cp == NULL || sym_ti_icp == NULL ||
        sym_is_conn == NULL || sym_req_ui == NULL || sym_conn_del == NULL ||
        sym_notif_done == NULL || sym_str_char == NULL || sym_str_copy == NULL) {
        appLog("home-carplay-svc: symbols missing (pm=%d reg=%d vtv=%d ti=%d req=%d str=%d/%d); skipped",
               sym_pm_inst != NULL ? 1 : 0, sym_reg_cp != NULL ? 1 : 0,
               sym_vtv_cp != NULL ? 1 : 0, sym_ti_icp != NULL ? 1 : 0,
               sym_req_ui != NULL ? 1 : 0, sym_str_char != NULL ? 1 : 0,
               sym_str_copy != NULL ? 1 : 0);
        return false;
    }

    // Verify exact 18-slot IHmiCarPlayService vtable layout against HmiMain3D's CHmiCarPlayService.
    void** const tv = static_cast<void**>(sym_vtv_cp);
    const bool vt_ok = tv[2 + 2] == sym_is_conn && tv[2 + 7] == sym_req_ui &&
                       tv[2 + 13] == sym_conn_del && tv[2 + 17] == sym_notif_done;
    if (!vt_ok) {
        appLog("home-carplay-svc: CHmiCarPlayService vtable layout mismatch; skipped");
        return false;
    }

    PmGetInstanceFn pm_inst_fn = NULL;
    RegStaticCpFn reg_cp_fn = NULL;
    HmiStrCharCtorFn str_char_fn = NULL;
    memcpy(&pm_inst_fn, &sym_pm_inst, sizeof(pm_inst_fn));
    memcpy(&reg_cp_fn, &sym_reg_cp, sizeof(reg_cp_fn));
    memcpy(&str_char_fn, &sym_str_char, sizeof(str_char_fn));
    memcpy(&g_hmi_str_copy_ctor, &sym_str_copy, sizeof(g_hmi_str_copy_ctor));

    void* const pm = pm_inst_fn();
    if (pm == NULL) {
        appLog("home-carplay-svc: CHmiPluginManager::getInstance() returned NULL; skipped");
        return false;
    }

    memset(&g_cp_svc_stub, 0, sizeof(g_cp_svc_stub));
    str_char_fn(g_cp_svc_stub.empty_hmi_string, "");

    g_cp_svc_vtbl[0] = NULL;
    g_cp_svc_vtbl[1] = sym_ti_icp;
    g_cp_svc_vtbl[2 + 0] = reinterpret_cast<void*>(&cpSvcNoop);
    g_cp_svc_vtbl[2 + 1] = reinterpret_cast<void*>(&cpSvcNoop);
    g_cp_svc_vtbl[2 + 2] = reinterpret_cast<void*>(&cpSvcReturnFalse);
    g_cp_svc_vtbl[2 + 3] = reinterpret_cast<void*>(&cpSvcReturnFalse);
    g_cp_svc_vtbl[2 + 4] = reinterpret_cast<void*>(&cpSvcReturnFalse);
    g_cp_svc_vtbl[2 + 5] = reinterpret_cast<void*>(&cpSvcReturnFalse);
    g_cp_svc_vtbl[2 + 6] = reinterpret_cast<void*>(&cpSvcReturnFalse);
    g_cp_svc_vtbl[2 + 7] = reinterpret_cast<void*>(&cpSvcRequestCarPlayUI);
    g_cp_svc_vtbl[2 + 8] = reinterpret_cast<void*>(&cpSvcWhoControlsNative);
    g_cp_svc_vtbl[2 + 9] = reinterpret_cast<void*>(&cpSvcNoop);
    g_cp_svc_vtbl[2 + 10] = reinterpret_cast<void*>(&cpSvcProcessHardKey);
    g_cp_svc_vtbl[2 + 11] = reinterpret_cast<void*>(&cpSvcGetPhoneString);
    g_cp_svc_vtbl[2 + 12] = reinterpret_cast<void*>(&cpSvcGetPhoneString);
    g_cp_svc_vtbl[2 + 13] = reinterpret_cast<void*>(&cpSvcGetConnDelegate);
    g_cp_svc_vtbl[2 + 14] = reinterpret_cast<void*>(&cpSvcGetStateDelegate);
    g_cp_svc_vtbl[2 + 15] = reinterpret_cast<void*>(&cpSvcGetPopupDelegate);
    g_cp_svc_vtbl[2 + 16] = reinterpret_cast<void*>(&cpSvcNoop);
    g_cp_svc_vtbl[2 + 17] = reinterpret_cast<void*>(&cpSvcNoop);
    g_cp_svc_stub.vptr = &g_cp_svc_vtbl[2];

    void* empty_scope[2] = {NULL, NULL};
    void* const proxy = reg_cp_fn(pm, &g_cp_svc_stub, empty_scope);
    g_home_svc_registered = (proxy != NULL);
    appLog("home-carplay-svc: registered IHmiCarPlayService stub (proxy=%d)", proxy != NULL ? 1 : 0);
    return g_home_svc_registered;
}

// Invoked synchronously by HmiMain3D CHmiMainMenuCommand::click() when the user taps the
// ID6L Home Screen red "Apple CarPlay" bar (Main Menu focus ID 0x2535). Never call
// triggerEvent() synchronously here (deadlocks HmiMain3D); defer 10 ms via post_runnable.
void onHomeCarPlayExecute(void*, int reason) {
    try {
        appLog("home-carplay-bar: clicked (reason=%d), deferring 10 ms", reason);
        g_home_bar_clicked = 1;
        if (g_run_app != NULL && g_fw.post_runnable != NULL) {
            g_fw.post_runnable(g_run_app, &g_home_bar_runnable, 10U);
        }
    } catch (...) {
        appLog("home-carplay-bar: caught unexpected exception");
    }
}

void setHomeCarPlayBarVisible(bool visible) {
    if (!g_home_bar_registered) {
        return;
    }
    const int want = visible ? 1 : 0;
    if (want == g_home_bar_visible) {
        return;
    }
    try {
        if (g_home_bar_entry != NULL && g_home_bar_set_avail != NULL) {
            g_home_bar_set_avail(g_home_bar_entry, visible ? 2 : 0);
        }
        if (g_home_bar_set_vis_mm != NULL) {
            g_home_bar_set_vis_mm(NULL, visible);
        }
        void* ui10 = g_home_bar_ui10;
        if (g_home_bar_uif_get != NULL && g_home_bar_uif_use != NULL && g_home_bar_ui_get != NULL) {
            const uintptr_t uif_usage = g_home_bar_uif_get();
            void* const uif = (uif_usage != 0U) ? g_home_bar_uif_use(&uif_usage) : NULL;
            if (uif != NULL) {
                void* const fresh = g_home_bar_ui_get(uif, 10U, true);
                if (fresh != NULL) {
                    ui10 = fresh;
                }
            }
        }
        if (ui10 != NULL && g_home_bar_ui_set_vis != NULL) {
            g_home_bar_ui_set_vis(ui10, visible);
        }
        g_home_bar_visible = want;
        appLog("home-carplay-bar: visibility -> %d (%s)",
               want, visible ? "connected" : "disconnected");
    } catch (...) {
        appLog("home-carplay-bar: setHomeCarPlayBarVisible caught unexpected exception");
    }
}
#else
void setHomeCarPlayBarVisible(bool visible) {
    (void)visible;
}
#endif

void writeVehicleCodingFiles() {
#ifndef _WIN32
    if (g_fw_injected) {
        return;
    }
    typedef uintptr_t (*GetUsageFn)();
    typedef void* (*UsageGetFn)(const uintptr_t* usage);
    typedef bool (*IsVariantSetFn)(void* server, unsigned id);
    typedef int (*GetRoleFn)(void* server);

    void* sym_get = dlsym(
        RTLD_DEFAULT, "_ZN9hmiplugin3getI17IHmiVariantServerEENS_25CPluginInstanceCacheUsageIT_EEv");
    void* sym_use = dlsym(
        RTLD_DEFAULT, "_ZNK9hmiplugin25CPluginInstanceCacheUsageI17IHmiVariantServerE3getEv");
    if (sym_get == NULL || sym_use == NULL) {
        return;
    }
    GetUsageFn get_usage = NULL;
    UsageGetFn usage_get = NULL;
    memcpy(&get_usage, &sym_get, sizeof(get_usage));
    memcpy(&usage_get, &sym_use, sizeof(usage_get));
    const uintptr_t usage = get_usage();
    void* const srv = usage_get(&usage);
    void** const vtbl = srv ? *reinterpret_cast<void***>(srv) : NULL;
    if (vtbl == NULL || vtbl[3] == NULL) {
        appLog("coding: IHmiVariantServer unavailable (srv=%p)", srv);
        return;
    }
    appLog("coding: reading IHmiVariantServer (srv=%p, vtbl3=%p, vtbl21=%p)",
           srv, vtbl[3], vtbl[21]);
    IsVariantSetFn is_set = NULL;
    memcpy(&is_set, &vtbl[3], sizeof(is_set));

    // 1. Controller layout (F-series 5-key ZBE3 vs G-series CCS35up)
    ControllerCoding cc;
    cc.known = true;
    cc.g_style = is_set(srv, kCodingVariantGStyle);
    cc.v5141 = is_set(srv, kCodingVariant5141);
    cc.v4e59 = is_set(srv, kCodingVariant4E59);
    cc.v4f1e = is_set(srv, kCodingVariant4F1E);
    cc.v5486 = is_set(srv, kCodingVariant5486);
    if (vtbl[21] != NULL) {
        GetRoleFn get_role = NULL;
        memcpy(&get_role, &vtbl[21], sizeof(get_role));
        cc.role = get_role(srv);
    }
    char cbuf[96];
    formatControllerCoding(cc, cbuf, sizeof(cbuf));
    std::string cline(cbuf);
    cline += "\n";
    writeFileAtomic(contract::kControllerFile,
                    reinterpret_cast<const uint8_t*>(cline.data()), cline.size());

    // 2. Brand (BMW vs MINI)
    const VehicleBrand brand =
        is_set(srv, kCodingVariantBrandMini) ? kVehicleBrandMini : kVehicleBrandBmw;
    const std::string brand_line = std::string(vehicleBrandName(brand)) + "\n";
    writeFileAtomic(contract::kBrandFile,
                    reinterpret_cast<const uint8_t*>(brand_line.data()), brand_line.size());

    // 3. Driver side (LHD vs RHD)
    const bool lhd = is_set(srv, kCodingVariantLhd);
    const bool rhd = is_set(srv, kCodingVariantRhd);
    if (lhd != rhd) {
        const std::string side_line = std::string(driverSideLabel(rhd)) + "\n";
        writeFileAtomic(contract::kDriverSideFile,
                        reinterpret_cast<const uint8_t*>(side_line.data()), side_line.size());
    } else {
        removeFile(contract::kDriverSideFile);
    }

    // 4. Vehicle series (BAUREIHE coding byte; never reads VIN)
    const char* matched_series = NULL;
    if (!is_set(srv, kCodingVariantSeriesUnknown)) {
        for (size_t i = 0; i < kVehicleSeriesVariantCount; ++i) {
            if (is_set(srv, kVehicleSeriesVariants[i].variant_id)) {
                matched_series = kVehicleSeriesVariants[i].code;
                break;
            }
        }
    }
    if (matched_series != NULL) {
        const std::string series_line = std::string(matched_series) + "\n";
        writeFileAtomic(contract::kSeriesFile,
                        reinterpret_cast<const uint8_t*>(series_line.data()), series_line.size());
    } else {
        removeFile(contract::kSeriesFile);
    }
    appLog("coding: %s brand=%s side=%s series=%s",
           cbuf, vehicleBrandName(brand),
           (lhd != rhd) ? driverSideLabel(rhd) : "unknown",
           matched_series ? matched_series : "unknown");

    // 4b. Factory navigation coding (coding/NAVIGATION via pclKeyReadData; never reads VIN).
    {
        typedef int (*PclKeyReadDataFn)(unsigned int ldbid,
                                        const char* resource,
                                        unsigned int user,
                                        unsigned int seat,
                                        unsigned char* buffer,
                                        int size);
        void* sym_pcl = dlsym(RTLD_DEFAULT, "pclKeyReadData");
        PclKeyReadDataFn key_read = NULL;
        if (sym_pcl != NULL) {
            memcpy(&key_read, &sym_pcl, sizeof(key_read));
        }
        unsigned char nav_block[kNavigationCodingRead];
        memset(nav_block, 0, sizeof(nav_block));
        const int nav_sz = (key_read != NULL)
                               ? key_read(0U, kNavigationCodingKey, 0U, 0U,
                                          nav_block, static_cast<int>(sizeof(nav_block)))
                               : -1;
        const int nav_var = navigationVariant(nav_block, nav_sz);
        memset(nav_block, 0, sizeof(nav_block));
        g_no_navigation = nav_var >= 0 && !factoryNavigation(nav_var);
        if (nav_var >= 0) {
            char nav_line[8];
            const int nlen = snprintf(nav_line, sizeof(nav_line), "%d\n", nav_var);
            if (nlen > 0) {
                writeFileAtomic(contract::kNavigationFile,
                                reinterpret_cast<const uint8_t*>(nav_line),
                                static_cast<size_t>(nlen));
            }
            appLog("navigation coding: variant=%d (%s)", nav_var,
                   factoryNavigation(nav_var) ? "BMW factory nav" : "no BMW factory nav");
        } else {
            removeFile(contract::kNavigationFile);
            appLog("navigation coding: unread (%s, rc=%d)",
                   key_read != NULL ? "pclKeyReadData" : "no pcl symbol", nav_sz);
        }
    }

    // 5. iDrive touchscreen switch (CHmiInputManager::enableTouchDevice) + speed-lock variant
    //    0x5389 so software 202402191339 units that keep UDP 30567 do not react to touches
    //    behind CarPlay (EntryNav2-Android-Auto PR #286).
    IdriveTouchSwitch sw;
    sw.speed_lock_coded = is_set(srv, kCodingVariantCidSpeedLock) ? 1 : 0;
    void* sym_in_get = dlsym(
        RTLD_DEFAULT, "_ZN9hmiplugin3getI16CHmiInputManagerEENS_25CPluginInstanceCacheUsageIT_EEv");
    void* sym_in_use = dlsym(
        RTLD_DEFAULT, "_ZNK9hmiplugin25CPluginInstanceCacheUsageI16CHmiInputManagerE3getEv");
    if (sym_in_get != NULL && sym_in_use != NULL) {
        GetUsageFn in_get = NULL;
        UsageGetFn in_use = NULL;
        memcpy(&in_get, &sym_in_get, sizeof(in_get));
        memcpy(&in_use, &sym_in_use, sizeof(in_use));
        const uintptr_t in_usage = in_get();
        sw.manager = in_use(&in_usage);
    }
    void* sym_en = dlsym(RTLD_DEFAULT, "_ZN16CHmiInputManager17enableTouchDeviceEb12ETouchDevice");
    void* sym_is = dlsym(RTLD_DEFAULT, "_ZN16CHmiInputManager20isTouchDeviceEnabledE12ETouchDevice");
    if (sym_en != NULL) {
        memcpy(&sw.enable, &sym_en, sizeof(sw.enable));
    }
    if (sym_is != NULL) {
        memcpy(&sw.is_enabled, &sym_is, sizeof(sw.is_enabled));
    }
    {
        TouchLock lock;
        g_touch.set(sw);
    }
    appLog("iDrive touchscreen switch: %s, %s; speed lock coding (0x5389)=%d",
           sw.manager ? "manager found" : "no manager",
           (sw.enable && sw.is_enabled) ? "functions found" : "functions missing",
           sw.speed_lock_coded);

    // 6. ID6L Home Screen red "Apple CarPlay" bar (runs only on HmiMain3D main thread).
    //    Experimental — disabled by default due to a known HmiMain3D crash; opt in via
    //    /var/local/data/CarPlay/enable-home-bar. When enabled on ID6L (0x5383) without
    //    factory CarPlay (0x9c66), verifies exact concrete vtable overrides and ARMv7 ABI
    //    before registering Main Menu entry 0x2535 and enabling CarPlayVisible + UIObject(10).
    if (!pathExists(std::string(g_data_dir) + "/enable-home-bar")) {
        appLog("home-carplay-bar: disabled by default (create %s/enable-home-bar to opt in)",
               g_data_dir);
    } else {
        const int coded_id6l = is_set(srv, 0x5383U) ? 1 : 0;
        const int coded_cp = is_set(srv, 0x9c66U) ? 1 : 0;
        int has_cp_svc = -1;
        int has_ui10 = -1;
        int has_ui12115 = -1;
        int has_prov1 = -1;
        int has_entry2535 = -1;
        void* ui10 = NULL;
        HomeBarGetUsageFn saved_uif_get = NULL;
        HomeBarUsageGetFn saved_uif_use = NULL;
        HomeBarUiGetFn saved_ui_get = NULL;

        void* sym_cp_get = dlsym(
            RTLD_DEFAULT, "_ZN9hmiplugin3getI18IHmiCarPlayServiceEENS_25CPluginInstanceCacheUsageIT_EEv");
        void* sym_cp_use = dlsym(
            RTLD_DEFAULT, "_ZNK9hmiplugin25CPluginInstanceCacheUsageI18IHmiCarPlayServiceE3getEv");
        if (sym_cp_get != NULL && sym_cp_use != NULL) {
            GetUsageFn cp_get = NULL;
            UsageGetFn cp_use = NULL;
            memcpy(&cp_get, &sym_cp_get, sizeof(cp_get));
            memcpy(&cp_use, &sym_cp_use, sizeof(cp_use));
            const uintptr_t cp_usage = cp_get();
            has_cp_svc = (cp_usage != 0U && cp_use(&cp_usage) != NULL) ? 1 : 0;
        }

        void* sym_uif_get = dlsym(
            RTLD_DEFAULT, "_ZN9hmiplugin3getI13IHmiUIFactoryEENS_25CPluginInstanceCacheUsageIT_EEv");
        void* sym_uif_use = dlsym(
            RTLD_DEFAULT, "_ZNK9hmiplugin25CPluginInstanceCacheUsageI13IHmiUIFactoryE3getEv");
        void* sym_ui_get = dlsym(RTLD_DEFAULT, "_ZN13CHmiUIFactory3getEjb");
        if (sym_uif_get != NULL && sym_uif_use != NULL && sym_ui_get != NULL) {
            GetUsageFn uif_get = NULL;
            UsageGetFn uif_use = NULL;
            memcpy(&uif_get, &sym_uif_get, sizeof(uif_get));
            memcpy(&uif_use, &sym_uif_use, sizeof(uif_use));
            const uintptr_t uif_usage = uif_get();
            void* const uif = (uif_usage != 0U) ? uif_use(&uif_usage) : NULL;
            void** const uif_vtbl = uif ? *reinterpret_cast<void***>(uif) : NULL;
            if (uif_vtbl != NULL && uif_vtbl[2] == sym_ui_get) {
                typedef void* (*UiGetFn)(void* factory, unsigned id, bool load);
                UiGetFn ui_get = NULL;
                memcpy(&ui_get, &sym_ui_get, sizeof(ui_get));
                saved_uif_get = uif_get;
                saved_uif_use = uif_use;
                saved_ui_get = ui_get;
                ui10 = ui_get(uif, 10U, true);
                has_ui10 = (ui10 != NULL) ? 1 : 0;
                has_ui12115 = (ui_get(uif, 0x12115U, true) != NULL) ? 1 : 0;
            }
        }

        void* sym_reg_get = dlsym(
            RTLD_DEFAULT, "_ZN9hmiplugin3getI24CHmiMenuProviderRegistryEENS_25CPluginInstanceCacheUsageIT_EEv");
        void* sym_reg_use = dlsym(
            RTLD_DEFAULT, "_ZNK9hmiplugin25CPluginInstanceCacheUsageI24CHmiMenuProviderRegistryE3getEv");
        void* sym_get_prov = dlsym(RTLD_DEFAULT, "_ZN24CHmiMenuProviderRegistry15getMenuProviderERKi");
        void* sym_get_entry = dlsym(RTLD_DEFAULT, "_ZN20CHmiMenuProviderBase12getMenuEntryEj");
        void* sym_dtor_prov = dlsym(RTLD_DEFAULT, "_ZN5boost13intrusive_ptrI16IHmiMenuProviderED1Ev");
        void* sym_dtor_entry = dlsym(RTLD_DEFAULT, "_ZN5boost13intrusive_ptrI13IHmiMenuEntryED1Ev");
        if (sym_reg_get != NULL && sym_reg_use != NULL && sym_get_prov != NULL &&
            sym_get_entry != NULL && sym_dtor_prov != NULL && sym_dtor_entry != NULL) {
            GetUsageFn reg_get = NULL;
            UsageGetFn reg_use = NULL;
            memcpy(&reg_get, &sym_reg_get, sizeof(reg_get));
            memcpy(&reg_use, &sym_reg_use, sizeof(reg_use));
            const uintptr_t reg_usage = reg_get();
            void* const reg = (reg_usage != 0U) ? reg_use(&reg_usage) : NULL;
            if (reg != NULL) {
                typedef void (*GetProvSretFn)(void** out, void* self, const int* state_id);
                typedef void (*GetEntrySretFn)(void** out, void* self, unsigned entry_id);
                typedef void (*DtorPtrFn)(void** ptr);
                GetProvSretFn get_prov = NULL;
                GetEntrySretFn get_entry = NULL;
                DtorPtrFn dtor_prov = NULL;
                DtorPtrFn dtor_entry = NULL;
                memcpy(&get_prov, &sym_get_prov, sizeof(get_prov));
                memcpy(&get_entry, &sym_get_entry, sizeof(get_entry));
                memcpy(&dtor_prov, &sym_dtor_prov, sizeof(dtor_prov));
                memcpy(&dtor_entry, &sym_dtor_entry, sizeof(dtor_entry));

                void* out_prov = NULL;
                const int main_state_id = 1;
                get_prov(&out_prov, reg, &main_state_id);
                has_prov1 = (out_prov != NULL) ? 1 : 0;
                if (out_prov != NULL) {
                    void** const prov_vtbl = *reinterpret_cast<void***>(out_prov);
                    if (prov_vtbl != NULL && prov_vtbl[6] == sym_get_entry) {
                        void* out_entry = NULL;
                        get_entry(&out_entry, out_prov, 0x2535U);
                        has_entry2535 = (out_entry != NULL) ? 1 : 0;
                        if (out_entry != NULL) {
                            dtor_entry(&out_entry);
                        }
                    }

                    // Safe activation: ONLY on ID6L without factory CarPlay and free entry 0x2535.
                    if (!g_home_bar_registered && coded_id6l == 1 && coded_cp == 0 &&
                        has_cp_svc == 0 && ui10 != NULL && has_entry2535 == 0 &&
                        prov_vtbl != NULL) {
                        void* sym_set_vis_mm = dlsym(
                            RTLD_DEFAULT, "_ZN18CHmiCarPlayService25setCarPlayMainMenuVisibleEb");
                        void* sym_entry_ctor = dlsym(
                            RTLD_DEFAULT, "_ZN24CHmiCarPlayMainMenuEntryC1Eji18SHmiResourceHandle");
                        void* sym_entry_exec = dlsym(
                            RTLD_DEFAULT, "_ZN24CHmiCarPlayMainMenuEntry7executeE14EExecuteReason");
                        void* sym_entry_avail = dlsym(
                            RTLD_DEFAULT, "_ZN17CHmiMainMenuEntry15setAvailabilityE13EAvailability");
                        void** const ui10_vtbl = *reinterpret_cast<void***>(ui10);
                        Dl_info ui_vis_info;
                        Dl_info add_info;
                        memset(&ui_vis_info, 0, sizeof(ui_vis_info));
                        memset(&add_info, 0, sizeof(add_info));
                        const bool ui_vis_ok =
                            (ui10_vtbl != NULL && ui10_vtbl[23] != NULL &&
                             dladdr(ui10_vtbl[23], &ui_vis_info) != 0 &&
                             ui_vis_info.dli_sname != NULL &&
                             strstr(ui_vis_info.dli_sname, "setVisibleEb") != NULL);
                        const bool add_ok =
                            (prov_vtbl[2] != NULL &&
                             dladdr(prov_vtbl[2], &add_info) != 0 &&
                             add_info.dli_sname != NULL &&
                             strstr(add_info.dli_sname, "addMenuEntry") != NULL);
                        if (sym_set_vis_mm != NULL && sym_entry_ctor != NULL &&
                            sym_entry_exec != NULL && sym_entry_avail != NULL &&
                            ui_vis_ok && add_ok) {
                            void* mem = ::operator new(0x9cU, std::nothrow);
                            if (mem != NULL) {
                                typedef void* (*EntryCtorFn)(void* self, unsigned focus_id, int target_state, const uint32_t* name_handle);
                                typedef void (*SetAvailFn)(void* self, int availability);
                                typedef void (*AddEntryFn)(void* prov, void** entry_ptr);
                                typedef void (*SetVisMmFn)(void* unused_self, bool visible);
                                typedef void (*UiSetVisFn)(void* ui_obj, bool visible);
                                EntryCtorFn entry_ctor = NULL;
                                SetAvailFn set_avail = NULL;
                                AddEntryFn add_entry = NULL;
                                SetVisMmFn set_vis_mm = NULL;
                                UiSetVisFn ui_set_vis = NULL;
                                memcpy(&entry_ctor, &sym_entry_ctor, sizeof(entry_ctor));
                                memcpy(&set_avail, &sym_entry_avail, sizeof(set_avail));
                                memcpy(&add_entry, &prov_vtbl[2], sizeof(add_entry));
                                memcpy(&set_vis_mm, &sym_set_vis_mm, sizeof(set_vis_mm));
                                memcpy(&ui_set_vis, &ui10_vtbl[23], sizeof(ui_set_vis));

                                // Native BMW resource handle for localized "Apple CarPlay" (CHmiCarPlayApplication::getName).
                                const uint32_t cp_name_handle = 0x200148d0U;
                                entry_ctor(mem, 0x2535U, 0x8ef, &cp_name_handle);
                                void** const orig_vptr = *reinterpret_cast<void***>(mem);
                                if (orig_vptr != NULL && orig_vptr[2] == sym_entry_exec &&
                                    orig_vptr[13] == sym_entry_avail) {
                                    memcpy(g_cp_entry_vtbl, orig_vptr - 2, sizeof(g_cp_entry_vtbl));
                                    g_cp_entry_vtbl[2 + 2] = reinterpret_cast<void*>(&onHomeCarPlayExecute);
                                    *reinterpret_cast<void***>(mem) = &g_cp_entry_vtbl[2];

                                    // Start hidden; shown dynamically only while an iPhone CarPlay session is connected.
                                    set_avail(mem, 0);

                                    void* tmp_entry = mem;
                                    uint32_t* const refc =
                                        reinterpret_cast<uint32_t*>(static_cast<char*>(mem) + 4U);
                                    *refc += 2U;  // one ref for add_entry/dtor_entry, one retained by g_home_bar_entry
                                    add_entry(out_prov, &tmp_entry);
                                    dtor_entry(&tmp_entry);

                                    // Only enable dynamic bar toggling if IHmiCarPlayService stub registered cleanly;
                                    // otherwise clicking the bar would dereference NULL in HmiMain3D.
                                    if (registerHomeCarPlayServiceStub()) {
                                        g_home_bar_uif_get = saved_uif_get;
                                        g_home_bar_uif_use = saved_uif_use;
                                        g_home_bar_ui_get = saved_ui_get;
                                        g_home_bar_set_avail = set_avail;
                                        g_home_bar_set_vis_mm = set_vis_mm;
                                        g_home_bar_ui_set_vis = ui_set_vis;
                                        g_home_bar_ui10 = ui10;
                                        g_home_bar_entry = mem;
                                        g_home_bar_registered = true;
                                        g_home_bar_visible = -1;
                                        setHomeCarPlayBarVisible(false);
                                        appLog("home-carplay-bar: registered 0x2535 (%s) + IHmiCarPlayService stub (hidden until phone connects, ui=%s)",
                                               add_info.dli_sname, ui_vis_info.dli_sname);
                                    } else {
                                        appLog("home-carplay-bar: IHmiCarPlayService stub unavailable; leaving bar hidden");
                                    }
                                } else {
                                    appLog("home-carplay-bar: vtable mismatch on CHmiCarPlayMainMenuEntry; skipped");
                                }
                            }
                        } else {
                            appLog("home-carplay-bar: skipped (vis_mm=%d ui_vis=%d[%s] ctor=%d add=%d[%s])",
                                   sym_set_vis_mm != NULL ? 1 : 0,
                                   ui_vis_ok ? 1 : 0,
                                   ui_vis_info.dli_sname ? ui_vis_info.dli_sname : "null",
                                   sym_entry_ctor != NULL ? 1 : 0,
                                   add_ok ? 1 : 0,
                                   add_info.dli_sname ? add_info.dli_sname : "null");
                        }
                    }

                    dtor_prov(&out_prov);
                }
            }
        }

        appLog("carplay-tile-probe: id6l(0x5383)=%d cp_coded(0x9c66)=%d cp_svc=%d ui10=%d ui12115=%d prov1=%d entry2535=%d bar=%d",
               coded_id6l, coded_cp, has_cp_svc, has_ui10, has_ui12115, has_prov1, has_entry2535,
               g_home_bar_registered ? 1 : 0);
    }
#endif
}

bool touchPortKeptOnce() {
    if (g_touch_port_kept < 0) {
        g_touch_port_kept = touchPortKeptOnHost(30567U) ? 1 : 0;
        appLog("iDrive touchscreen port %s",
               g_touch_port_kept
                   ? "kept by iDrive: disabling iDrive touch while CarPlay's picture is on top"
                   : "shared with service: leaving iDrive touch as-is");
    }
    return g_touch_port_kept == 1;
}

void logTouchAction(TouchSwitchHolder::Action a) {
    if ((a != TouchSwitchHolder::kHandedBack && a != TouchSwitchHolder::kTakenAgain) ||
        ++g_touch_logs > 40U) {
        return;
    }
    if (a == TouchSwitchHolder::kTakenAgain) {
        appLog("iDrive touchscreen: off again for iDrive, CarPlay back on top");
        return;
    }
    appLog("iDrive touchscreen: given back to iDrive, %s",
           g_hold.cameraWins()
               ? "the camera or park assist covers CarPlay"
               : (g_hold.popupAside()
                      ? "an iDrive pop-up covers CarPlay"
                      : "CarPlay's picture is not shown over its page"));
}

void touchPictureBack() {
    TouchLock lock;
    logTouchAction(g_touch.back(g_page_visible, &touchPortKeptOnce));
}

// ---- RHMI Action & State Handlers ----

void beginDaemonStop(const char* reason_tag) {
    g_autostart_gen = 0ULL;
#ifndef _WIN32
    createStopFile(g_stop_file);
#endif
    sendControl(g_control_name, "quit");
#ifndef _WIN32
    if (!g_stop_pending) {
        pthread_mutex_lock(&g_child_mu);
        const pid_t cur_child = g_child_pid;
        const bool cur_is_sup = g_child_is_supervisor;
        const uint64_t cur_gen = g_child_gen;
        pthread_mutex_unlock(&g_child_mu);

        const ServiceState d = readServiceStateFile(g_state_file, NULL);
        if (cur_child > 1 && !cur_is_sup) {
            g_stop_pid = cur_child;
            g_stop_from_child = true;
            g_stop_child_gen = cur_gen;
        } else if (d.pid > 1) {
            g_stop_pid = static_cast<pid_t>(d.pid);
            g_stop_from_child = false;
            g_stop_child_gen = 0ULL;
        } else {
            g_stop_pid = 0;
            g_stop_from_child = false;
            g_stop_child_gen = 0ULL;
        }
        g_stop_pending = true;
        g_stop_start_ms = monotonicMillis();
        g_stop_stage = 0;
        appLog("%s: requested (stop_file=%s, child=%d sup=%d state_pid=%d)",
               reason_tag ? reason_tag : "stop",
               g_stop_file ? g_stop_file : "(null)",
               static_cast<int>(cur_child),
               cur_is_sup ? 1 : 0,
               d.pid);
    }
#else
    (void)reason_tag;
#endif
}

bool onStartRow(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        const ServiceState d = readCurrentServiceState();
        appLog("menu: Start/Open row (service %s, pid %d)", d.state, d.pid);
        if (readyToShow(d)) {
            g_hold.showAndHold("menu Open row", monoSeconds());
        } else if (d.pid == 0) {
            g_restart_after_stop = false;
            removeFile(std::string(g_data_dir) + "/bootguard");
            launchDaemonProcess();
        } else if (d.is("usb_error") || d.is("wifi_error")) {
            g_restart_after_stop = true;
            beginDaemonStop(d.is("usb_error") ? "usb_error restart" : "wifi_error restart");
        }
        return true;
    } catch (...) {
        appLog("onStartRow: caught unexpected exception");
        return true;
    }
}

bool onStopRow(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        g_restart_after_stop = false;
#if CARPLAY_START_ON_OPEN
        g_menu_stopped = true;
#endif
        beginDaemonStop("stop");
        return true;
    } catch (...) {
        appLog("onStopRow: caught unexpected exception");
        return true;
    }
}

/// The entry in Media/Radio is an hmiAction: iDrive opens the menu itself. A focusEvent sent from
/// here can be refused by iDrive, and then nothing opened.
void menuOpenedFromMedia() {
    if (!g_from_media) {
        return;
    }
    g_from_media = false;
    const ServiceState d = readCurrentServiceState();
    appLog("entry: menu opened from Media/Radio (service %s, pid %d)", d.state, d.pid);
    if (entryDirectEnabled() && readyToShow(d)) {
        g_hold.showAndHold("entry button", monoSeconds());
    }
}

bool onAutostartToggle(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        const std::string path = std::string(g_data_dir) + "/autostart";
        if (pathExists(path)) {
            removeFile(path);
        } else {
            const uint8_t one[2] = {'1', '\n'};
            writeFileAtomic(path, one, sizeof(one));
        }
        if (g_run_app != NULL && g_fw.update_model_bool != NULL) {
            g_fw.update_model_bool(g_run_app, rhmi::kAutostartModel, pathExists(path));
        }
        return true;
    } catch (...) {
        appLog("onAutostartToggle: caught unexpected exception");
        return true;
    }
}

bool onUsbCableToggle(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        const std::string path = std::string(g_data_dir) + "/usb";
        if (pathExists(path)) {
            removeFile(path);
        } else {
            writeFileAtomic(path, NULL, 0U);
        }
        const bool enabled = pathExists(path);
        if (g_run_app != NULL && g_fw.update_model_bool != NULL) {
            g_fw.update_model_bool(g_run_app, rhmi::kUsbCableModel, enabled);
        }
        const ServiceState d = readCurrentServiceState();
        if (d.pid != 0) {
            g_restart_after_stop = true;
            beginDaemonStop("usb cable mode toggle");
        }
        return true;
    } catch (...) {
        appLog("onUsbCableToggle: caught unexpected exception");
        return true;
    }
}

/// Flips the flag file of an experimental setting. CarPlay is started again for it by
/// stepSettingsRestart(), once no call is active and the car is not in reverse.
bool toggleFlag(const char* name) {
    const std::string path = dataPath(name);
    if (pathExists(path)) {
        removeFile(path);
    } else {
        writeFileAtomic(path, NULL, 0U);
    }
    const bool on = pathExists(path);
    appLog("setting %s: %s", name, on ? "on" : "off");
    g_settings_restart = true;
    return on;
}

bool onDongleToggle(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        if (toggleFlag(contract::kDongleFlagName)) {
            // The dongle hangs on the USB cable, and ticking means "try again" after a reset.
            writeFileAtomic(dataPath("usb"), NULL, 0U);
            removeFile(dataPath(role_swap::kDisabledFile));
            removeFile(dataPath(role_swap::kResetFile));
            removeFile(dataPath(contract::kSpeakersRefusedName));
        }
        syncSettingsModels(g_run_app);
        return true;
    } catch (...) {
        appLog("onDongleToggle: caught unexpected exception");
        return true;
    }
}

bool onSpeakersToggle(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        const bool on = toggleCarSpeakers(g_data_dir);
        appLog("setting %s: %s", contract::kSpeakersFlagName, on ? "on" : "off");
        g_settings_restart = true;
        syncSettingsModels(g_run_app);
        return true;
    } catch (...) {
        appLog("onSpeakersToggle: caught unexpected exception");
        return true;
    }
}

/// carplayd looks at the file every few seconds, so CarPlay need not start again.
bool onKombiToggle(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        const std::string off = dataPath(contract::kKombiOffName);
        if (pathExists(off)) {
            removeFile(off);
        } else {
            writeFileAtomic(off, NULL, 0U);
        }
        appLog("setting cluster navigation: %s", pathExists(off) ? "off" : "on");
        syncSettingsModels(g_run_app);
        return true;
    } catch (...) {
        appLog("onKombiToggle: caught unexpected exception");
        return true;
    }
}

/// Starts a running CarPlay again after a setting changed here or carplayd turned one off.
void stepSettingsRestart(const ServiceState& d) {
    if (g_settings_restart_file != NULL && pathExists(g_settings_restart_file)) {
        removeFile(g_settings_restart_file);
        syncSettingsModels(g_run_app);
        g_settings_restart = true;
    }
    if (!g_settings_restart || g_stop_pending || g_restart_after_stop || callActive() ||
        g_last_gear == kReverseGear || g_update_flow.blocksCarPlayStart()) {
        return;
    }
    g_settings_restart = false;
    if (d.pid != 0) {
        g_restart_after_stop = true;
        beginDaemonStop("setting changed");
    }
}

bool onKeepLogsToggle(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
        const std::string path = std::string(g_data_dir) + "/keep_logs";
        if (pathExists(path)) {
            removeFile(path);
            if (!pathExists(path)) {
                __sync_fetch_and_and(&g_noted_service, ~kNotedKeepLogs);
            }
        } else {
            const uint8_t one[2] = {'1', '\n'};
            writeFileAtomic(path, one, sizeof(one));
        }
        if (g_run_app != NULL && g_fw.update_model_bool != NULL) {
            g_fw.update_model_bool(g_run_app, rhmi::kKeepLogsModel, pathExists(path));
        }
        return true;
    } catch (...) {
        appLog("onKeepLogsToggle: caught unexpected exception");
        return true;
    }
}

bool onCopyLogsRow(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
#ifndef _WIN32
        if (g_copy_pid > 0) {
            return true;
        }
        g_copy_until_sec = 0L;
        if (spawnHelperSubprocess("--copy-logs", g_copy_pid)) {
            setCopyLogsText(rhmi::kTextCopyLogsBusy);
        } else {
            g_copy_until_sec = monoSeconds() + kCopyMessageHoldSec;
            setCopyLogsText(rhmi::kTextCopyLogsFailed);
        }
#else
        g_copy_until_sec = monoSeconds() + kCopyMessageHoldSec;
        setCopyLogsText(rhmi::kTextCopyLogsFailed);
#endif
        return true;
    } catch (...) {
        appLog("onCopyLogsRow: caught unexpected exception");
        return true;
    }
}

bool onUpdateRow(void*, const BmwParcelStorage&) {
    try {
        if (guardedByOverlay()) {
            return true;
        }
#ifndef _WIN32
        if (g_update_pid > 0) {
            return true;
        }
#endif
        const ServiceState d = readCurrentServiceState();
        const long up_sec = monoSeconds();
        const UpdateFlow::VehicleState car(d.pid != 0, !callActive() && g_last_gear != kReverseGear);
        const UpdateFlow::Action act = g_update_flow.press(up_sec, car);
        executeUpdateAction(act, up_sec);
        return true;
    } catch (...) {
        appLog("onUpdateRow: caught unexpected exception");
        return true;
    }
}

#if CARPLAY_START_ON_OPEN
bool menuCoveredByCar() {
    return callActive() || g_last_gear == kReverseGear || g_last_pdc == kParkAssistOn ||
           g_last_screen == kIncomingCallScreen;
}

/// Compile-time START_ON_OPEN=1. The menu also regains the focus when the driver comes back
/// from Help or the CarPlay page, or when a call or camera screen closes: after Stop, those must
/// not start CarPlay again.
void startOnMenuEntry() {
    const int64_t now_ms = monotonicMillis();
    const bool back = g_own_page_focused ||
                      (g_own_page_left_ms >= 0 && now_ms - g_own_page_left_ms < kOwnPageBackMs);
    g_own_page_focused = false;
    g_own_page_left_ms = -1;
    const bool covered = g_menu_covered || menuCoveredByCar();
    g_menu_covered = false;
    if (back || (g_menu_stopped && covered)) {
        return;
    }
    g_menu_stopped = false;
    if (g_data_dir == NULL || g_data_dir[0] == '\0' || g_update_flow.blocksCarPlayStart()) {
        return;
    }
    if (g_stop_pending) {
        g_restart_after_stop = true;  // statusRun() starts it once the old one is gone
        return;
    }
    if (readCurrentServiceState().pid != 0) {
        return;
    }
    // iDrive can reopen the last menu by itself after a reset, so the boot guard applies here too.
    if (!bootGuardAllowsInDir(g_data_dir, static_cast<long>(time(NULL)))) {
        appLog("start on open: blocked by the boot guard; use Start Apple CarPlay");
        return;
    }
    g_autostart_at = monoSeconds();
    g_autostart_lived = false;
    appLog("start on open: menu opened");
    launchDaemonProcess();
}

void notePageFocus(bool focused) {
    g_own_page_focused = focused;
    if (!focused) {
        g_own_page_left_ms = monotonicMillis();
    }
}
#endif

/// When the car last connected CarPlay's music (monotonic ms), 0 = unknown.
long carSourceMs() {
    std::vector<uint8_t> text;
    if (g_car_source_file == NULL ||
        readFileBounded(g_car_source_file, 31U, text) != kFileReadOk) {
        return 0L;
    }
    text.push_back('\0');
    return strtol(reinterpret_cast<const char*>(&text[0]), NULL, 10);
}

void postMediaRetry() {
    if (g_hold.mediaRetryPending() && !g_media_retry_posted && g_run_app != NULL &&
        g_fw.post_runnable != NULL) {
        g_media_retry_posted = true;
        g_fw.post_runnable(g_run_app, &g_media_retry_runnable, HoldMachine::kMediaRetryMs);
    }
}

void mediaRetryRun(void*) {
    g_media_retry_posted = false;
    try {
        if (g_run_app == NULL || !g_hold.mediaRetryPending()) {
            return;
        }
        g_hold.retryMediaFocus(readCurrentServiceState(), monotonicMillis());
        postMediaRetry();
    } catch (...) {
        appLog("mediaRetryRun: caught unexpected exception");
    }
}

void postMenuReturn() {
    if (g_run_app != NULL && g_fw.post_runnable != NULL) {
        g_menu_return_posted = true;
        g_fw.post_runnable(g_run_app, &g_menu_return_runnable, kMenuReturnPollMs);
    }
}

/// When CarPlay starts again, its audio source comes back and iDrive opens Media/Radio for it, in
/// the middle of our settings. Opens the menu again then, but not when the driver left it.
void menuReturnRun(void*) {
    try {
        g_menu_return_posted = false;
        const HoldMachine::MenuReturn r =
            g_hold.returnToMenu(carSourceMs(), static_cast<long>(monotonicMillis()));
        if (r == HoldMachine::kMenuAskAgain) {
            postMenuReturn();
        } else if (r == HoldMachine::kMenuReturned) {
            g_from_media = false;  // not the entry in Media/Radio: do not open CarPlay
#if CARPLAY_START_ON_OPEN
            g_own_page_left_ms = monotonicMillis();  // nor start it
#endif
        }
    } catch (...) {
        appLog("menuReturnRun: caught unexpected exception");
    }
}

/// One of our pages has the focus, so iDrive's sensor view is closed. The next message about it is a
/// new one, also when iDrive sent no screen number for our page in between.
void forgetSensorView() {
    // Not over a number that another callback writes at this moment.
    __sync_bool_compare_and_swap(&g_last_screen, kSensorViewScreen, -1000);
}

bool onMenuFocus(void*, const BmwParcelStorage& p) {
    try {
        const bool focused = parcelBool(p);
        if (focused) {
            syncSettingsModels(g_run_app);
        }
#if CARPLAY_START_ON_OPEN
        const bool was_focused = g_menu_focused;
        g_menu_focused = focused;
        if (focused && !was_focused) {
            startOnMenuEntry();
        } else if (!focused) {
            g_menu_covered = menuCoveredByCar();
        }
#endif
        if (focused) {
            forgetSensorView();
        }
        g_hold.menuFocus(rhmi::kMenuState, focused, monoSeconds(),
                         static_cast<long>(monotonicMillis()));
        if (focused) {
            menuOpenedFromMedia();
        } else if (!g_menu_return_posted) {
            postMenuReturn();
        }
        return true;
    } catch (...) {
        appLog("onMenuFocus: caught unexpected exception");
        return true;
    }
}

bool onHelpFocus(void*, const BmwParcelStorage& p) {
    try {
        const bool focused = parcelBool(p);
#if CARPLAY_START_ON_OPEN
        notePageFocus(focused);
#endif
        if (focused) {
            forgetSensorView();
        }
        g_hold.menuFocus(rhmi::kHelpState, focused, monoSeconds(),
                         static_cast<long>(monotonicMillis()));
        return true;
    } catch (...) {
        appLog("onHelpFocus: caught unexpected exception");
        return true;
    }
}

bool onCarPlayFocus(void*, const BmwParcelStorage& p) {
    try {
        const bool focused = parcelBool(p);
#if CARPLAY_START_ON_OPEN
        notePageFocus(focused);
#endif
        if (focused) {
            // iDrive often returns focus to state 13 without emitting visibleContext=50002;
            // clear the dedup cache so the same popup (e.g. active-call screen 508) is not
            // dropped on the next call (#24).
            g_last_screen = -1000;
        }
        g_hold.carPlayFocus(focused);
        return true;
    } catch (...) {
        appLog("onCarPlayFocus: caught unexpected exception");
        return true;
    }
}

// ---- iDrive's own use of the wheel's voice key, set aside while CarPlay is on screen (#32) ----
// iDrive's voice dialog and its phone voice control listen to CHmiMFLControllerEvent on iDrive's proc
// unit. They are taken off and given back only inside a press of the voice key, by a listener of our
// own, so always on iDrive's thread and inside its dispatcher, which puts a removal off until the
// event is over (EntryNav2-Android-Auto, hmiapp/voice_key.hpp, tried on software 202402191339). Both
// ignore a short press and act on its release or on the long press that follows. Never change the
// list from our callbacks or the status poll: that waits for iDrive's dispatcher lock on another
// thread. Suspected, not proven, in iDrive's restart after a driving mode change on 2026-12-23.

/// Whether CarPlay's picture has the screen. Written by any callback, read at a press.
volatile bool g_voice_carplay_on_top = false;

typedef void (*ProcUnitEventFn)(void* unit,
                                void* target,
                                uintptr_t fn_ptr,
                                intptr_t adj,
                                unsigned group,
                                unsigned subtype);

struct VoiceListenerState {
    bool probed;
    bool available;
    bool speech_detached;
    bool a4a_detached;
    bool listening;  // our own listener is registered
    bool logged_speech_null;
    bool logged_call_fail;
    void* proc_unit;
    ProcUnitEventFn reg_fn;
    ProcUnitEventFn unreg_fn;
    const void* event_vptr;  // what the first word of a CHmiMFLControllerEvent holds
    const uint16_t* event_group;
    void* speech_fn;
    void** speech_inst_ptr;
    void* speech_detached_inst;
    void* a4a_fn;
    void* a4a_cache_fn;  // hmiplugin::getInstanceCacheByIdentifier
    void* a4a_detached_inst;
};

VoiceListenerState g_voice = {
    false, false, false, false, false, false, false,
    NULL,  NULL,  NULL,  NULL,  NULL,  NULL,  NULL,  NULL,  NULL,  NULL,  NULL
};
char g_voice_listener_target;  // only its address is used, as our listener's object

void resetVoiceListenerStateForTest() {
    g_voice_carplay_on_top = false;
    memset(&g_voice, 0, sizeof(g_voice));
}

void onWheelKeyEvent(void* target, const void* event);

void* voiceResolveSym(const char* name) {
#ifdef _WIN32
    (void)name;
    return NULL;
#else
    if (g_voice_resolve_sym != NULL) {
        return g_voice_resolve_sym(name);
    }
    return dlsym(RTLD_DEFAULT, name);
#endif
}

/// Whether /etc/version looks like the software this was written for.
bool isVoiceFirmwareKnown() {
    FILE* f = fopen(g_voice_version_file, "r");
    if (f == NULL) {
        appLog("voice_key: /etc/version unreadable; keeping iDrive voice listener");
        return false;
    }
    char buf[32];
    const size_t n = fread(buf, 1U, sizeof(buf) - 1U, f);
    fclose(f);
    buf[n] = '\0';
    size_t digits = 0U;
    while (digits < n && buf[digits] >= '0' && buf[digits] <= '9') {
        ++digits;
    }
    if (digits < 8U) {
        appLog("voice_key: /etc/version invalid; keeping iDrive voice listener");
        return false;
    }
    return true;
}

/// The IDevA4AVoiceSession that the calling thread's instance cache holds now, or NULL.
/// Only looks: CPluginInstanceCacheTLS::request<T>() can wait on a semaphore and can reach abort(),
/// so it is never called, and an instance that iDrive has not made yet stays absent. The cache entry
/// belongs to the calling thread, so neither it nor the instance is kept: each use looks again, on
/// the thread it runs on. `reason`, if given, says why there is none.
void* currentA4AVoiceSession(const char** reason) {
    const char* why = "";
    void* found = NULL;
#ifndef _WIN32
    if (g_voice.a4a_fn == NULL) {
        why = " (missing CDevA4AVoiceSession::onMFLEvent)";
    } else if (g_voice.a4a_cache_fn == NULL) {
        why = " (missing getInstanceCacheByIdentifier)";
    } else {
        typedef void* (*CacheByNameFn)(const char* name);
        typedef void* (*CacheEntryFn)(void* cache);
        CacheByNameFn by_name = NULL;
        memcpy(&by_name, &g_voice.a4a_cache_fn, sizeof(by_name));
        void* const cache = by_name("IDevA4AVoiceSession");
        void** const cache_vtbl = cache ? *static_cast<void***>(cache) : NULL;
        if (cache_vtbl == NULL || cache_vtbl[2] == NULL) {
            why = " (IDevA4AVoiceSession cache unavailable)";
        } else {
            CacheEntryFn get_entry = NULL;
            memcpy(&get_entry, &cache_vtbl[2], sizeof(get_entry));
            void* const entry = get_entry(cache);
            if (entry == NULL) {
                why = " (IDevA4AVoiceSession TLS entry null)";
            } else {
                found = *reinterpret_cast<void**>(static_cast<char*>(entry) + 8U);
                if (found == NULL) {
                    why = " (IDevA4AVoiceSession not made yet; looked for at each voice key press)";
                }
            }
        }
    }
#endif
    if (reason != NULL) {
        *reason = why;
    }
    return found;
}

bool callProcUnitEvent(bool attach, void* target, void* fn_ptr) {
#ifdef _WIN32
    (void)attach;
    (void)target;
    (void)fn_ptr;
    return false;
#else
    ProcUnitEventFn call_fn = attach ? g_voice.reg_fn : g_voice.unreg_fn;
    if (!g_voice.available || !g_voice.proc_unit || !target || !fn_ptr || !call_fn ||
        !g_voice.event_group) {
        if (!g_voice.logged_call_fail) {
            g_voice.logged_call_fail = true;
            appLog("voice_key: proc unit call skipped (avail=%d unit=%p target=%p fn=%p call=%d "
                   "group=%p)",
                   g_voice.available ? 1 : 0, g_voice.proc_unit, target, fn_ptr,
                   call_fn != NULL ? 1 : 0, static_cast<const void*>(g_voice.event_group));
        }
        return false;
    }
    call_fn(g_voice.proc_unit, target, reinterpret_cast<uintptr_t>(fn_ptr), 0,
            static_cast<unsigned>(*g_voice.event_group), 0xFFFFU);
    return true;
#endif
}

/// Probes and caches iDrive's proc unit and voice-listener pointers, and registers our listener.
/// Must be called from appOnInit() on HmiMain3D's CHmiAppProcUnit thread: getHmiProcUnit()
/// and CPluginInstanceCacheTLS are thread-local and return null in posted tasks / RHMI callbacks.
void initVoiceListenerApi() {
    if (g_voice.probed) {
        return;
    }
    g_voice.probed = true;
#ifndef _WIN32
    if (g_fw_injected && g_voice_resolve_sym == NULL) {
        return;
    }
    if (pathExists(dataPath(contract::kVoiceKeyOffName))) {
        appLog("voice_key: switched off by hand (%s)", contract::kVoiceKeyOffName);
        return;
    }
    if (!isVoiceFirmwareKnown()) {
        return;
    }
    void* s_pu = voiceResolveSym("_Z14getHmiProcUnitv");
    void* s_eg = voiceResolveSym("_ZN22CHmiMFLControllerEvent10EVENTGROUPE");
    void* s_ev_vt = voiceResolveSym("_ZTV22CHmiMFLControllerEvent");
    void* s_sp_fn = voiceResolveSym(
        "_ZN6Speech25CDevControllerInteraction20onMFLControllerEventEPK9CHmiEvent");
    void* s_sp_in = voiceResolveSym(
        "_ZN16TDeviceSingletonIN6Speech25CDevControllerInteractionEE11s_pInstanceE");
    void* s_reg = voiceResolveSym(
        "_ZN12CHmiProcUnit15doRegisterEventEPvM15CDelegateTargetFvPK9CHmiEventEtt");
    void* s_unreg = voiceResolveSym(
        "_ZN12CHmiProcUnit17doUnregisterEventEPvM15CDelegateTargetFvPK9CHmiEventEtt");
    void* s_a4_fn = voiceResolveSym("_ZN19CDevA4AVoiceSession10onMFLEventEPK9CHmiEvent");
    void* s_bn = voiceResolveSym("_ZN9hmiplugin28getInstanceCacheByIdentifierEPKc");

    if (!s_pu || !s_eg || !s_ev_vt || !s_sp_fn || !s_sp_in || !s_reg || !s_unreg) {
        char missing[256];
        size_t pos = 0U;
        missing[0] = '\0';
        const struct {
            void* sym;
            const char* name;
        } req_syms[] = {
            {s_pu, "getHmiProcUnit"},
            {s_eg, "CHmiMFLControllerEvent::EVENTGROUP"},
            {s_ev_vt, "CHmiMFLControllerEvent vtable"},
            {s_sp_fn, "Speech::CDevControllerInteraction::onMFLControllerEvent"},
            {s_sp_in, "TDeviceSingleton<Speech::CDevControllerInteraction>::s_pInstance"},
            {s_reg, "CHmiProcUnit::doRegisterEvent"},
            {s_unreg, "CHmiProcUnit::doUnregisterEvent"},
        };
        for (size_t i = 0U; i < sizeof(req_syms) / sizeof(req_syms[0]); ++i) {
            if (req_syms[i].sym == NULL) {
                const int n = snprintf(missing + pos, sizeof(missing) - pos, "%s%s",
                                       pos > 0U ? ", " : "", req_syms[i].name);
                if (n > 0 && static_cast<size_t>(n) < sizeof(missing) - pos) {
                    pos += static_cast<size_t>(n);
                }
            }
        }
        appLog("voice_key: unavailable; missing symbols: %s", missing);
        return;
    }

    typedef void* (*GetProcUnitFn)();
    GetProcUnitFn get_proc_unit = NULL;
    memcpy(&get_proc_unit, &s_pu, sizeof(get_proc_unit));
    void* const unit = get_proc_unit();
    if (unit == NULL) {
        appLog("voice_key: unavailable; getHmiProcUnit() returned null");
        return;
    }
    const uint16_t* const event_group = static_cast<const uint16_t*>(s_eg);
    if (*event_group == 0U) {
        appLog("voice_key: unavailable; CHmiMFLControllerEvent::EVENTGROUP is 0");
        return;
    }
    void** const vtbl = *reinterpret_cast<void***>(unit);
    if (vtbl == NULL) {
        appLog("voice_key: unavailable; proc unit %p vtable is null", unit);
        return;
    }
    if (vtbl[9] != s_reg || vtbl[10] != s_unreg) {
        appLog("voice_key: unavailable; proc unit vtable layout mismatch "
               "(slot9=%p exp=%p, slot10=%p exp=%p)",
               vtbl[9], s_reg, vtbl[10], s_unreg);
        return;
    }

    g_voice.proc_unit = unit;
    memcpy(&g_voice.reg_fn, &vtbl[9], sizeof(g_voice.reg_fn));
    memcpy(&g_voice.unreg_fn, &vtbl[10], sizeof(g_voice.unreg_fn));
    g_voice.event_vptr = static_cast<void**>(s_ev_vt) + 2;  // past offset to top and type info
    g_voice.event_group = event_group;
    g_voice.speech_fn = s_sp_fn;
    g_voice.speech_inst_ptr = static_cast<void**>(s_sp_in);
    g_voice.a4a_fn = s_a4_fn;
    g_voice.a4a_cache_fn = s_bn;

    g_voice.available = true;
    g_voice.listening =
        callProcUnitEvent(true, &g_voice_listener_target, reinterpret_cast<void*>(&onWheelKeyEvent));
    // Both instances are only what this thread sees now; a press reads them again.
    const char* a4a_reason = "";
    void* const a4a_now = currentA4AVoiceSession(&a4a_reason);
    appLog("voice_key: ready (unit=%p group=0x%x speech_inst=%p a4a_inst=%p%s listening=%d)",
           g_voice.proc_unit,
           static_cast<unsigned>(*g_voice.event_group),
           *g_voice.speech_inst_ptr,
           a4a_now,
           a4a_reason,
           g_voice.listening ? 1 : 0);
#endif
}

/// Takes iDrive's two listeners off or gives them back. Only inside a press of the voice key, or once
/// our own listener is off.
void setIdriveVoiceAside(bool aside) {
    if (aside != g_voice.speech_detached) {
        void* const cur_inst = *g_voice.speech_inst_ptr;
        if (aside) {
            if (cur_inst != NULL) {
                if (callProcUnitEvent(false, cur_inst, g_voice.speech_fn)) {
                    g_voice.speech_detached = true;
                    g_voice.speech_detached_inst = cur_inst;
                    appLog("voice_key: speech listener detached");
                }
            } else if (!g_voice.logged_speech_null) {
                g_voice.logged_speech_null = true;
                appLog("voice_key: Speech::CDevControllerInteraction singleton is null; "
                       "keeping iDrive voice listener");
            }
        } else {
            // Another object since then registered itself: the old one must not come back.
            if (cur_inst != NULL && cur_inst == g_voice.speech_detached_inst &&
                callProcUnitEvent(true, cur_inst, g_voice.speech_fn)) {
                appLog("voice_key: speech listener attached");
            }
            g_voice.speech_detached = false;
            g_voice.speech_detached_inst = NULL;
        }
    }
    if (aside != g_voice.a4a_detached && g_voice.a4a_fn != NULL) {
        void* const cur_a4a = currentA4AVoiceSession(NULL);
        if (aside) {
            if (cur_a4a != NULL && callProcUnitEvent(false, cur_a4a, g_voice.a4a_fn)) {
                g_voice.a4a_detached = true;
                g_voice.a4a_detached_inst = cur_a4a;
                appLog("voice_key: a4a listener detached");
            }
        } else {
            // Gone, replaced, or not to be seen from this thread: the old one must not come back.
            if (cur_a4a != NULL && cur_a4a == g_voice.a4a_detached_inst &&
                callProcUnitEvent(true, cur_a4a, g_voice.a4a_fn)) {
                appLog("voice_key: a4a listener attached");
            } else {
                appLog("voice_key: a4a listener not given back (session %p, set aside %p)", cur_a4a,
                       g_voice.a4a_detached_inst);
            }
            g_voice.a4a_detached = false;
            g_voice.a4a_detached_inst = NULL;
        }
    }
}

enum VoiceKeyMove {
    kVoiceKeyOther = 0,
    kVoiceKeyPressed,
    kVoiceKeyHeld,         // the same press again after 750 ms, as EvoInputBridge::kPttLongPressMs
    kVoiceKeyReleasedLong
};

/// What the voice key did: CHmiMFLControllerEvent holds the key at +0x18, pressed at +0x1c and
/// long at +0x24 (read there by CDevControllerInteraction::onMFLControllerEvent, 0x30253fc, and
/// CDevA4AVoiceSession::onMFLEvent, 0x36a0146).
VoiceKeyMove voiceKeyMove(const void* event) {
    static const uint32_t kVoiceKey = 0x3aU;
    if (event == NULL || g_voice.event_vptr == NULL) {
        return kVoiceKeyOther;
    }
    const char* const e = static_cast<const char*>(event);
    const void* vptr = NULL;
    uint32_t key = 0U;
    memcpy(&vptr, e, sizeof(vptr));
    if (vptr != g_voice.event_vptr) {
        return kVoiceKeyOther;
    }
    memcpy(&key, e + 0x18, sizeof(key));
    if (key != kVoiceKey) {
        return kVoiceKeyOther;
    }
    const bool pressed = e[0x1c] != 0;
    const bool is_long = e[0x24] != 0;
    if (pressed) {
        return is_long ? kVoiceKeyHeld : kVoiceKeyPressed;
    }
    return is_long ? kVoiceKeyReleasedLong : kVoiceKeyOther;
}

/// A long press over CarPlay is BMW's own assistant; the short one is Siri's. iDrive's listener starts
/// its dialog (or ends a running one) at a short release and ignores a long one
/// (Speech::DialogManager::onKeyPressedDelegate, 0x3006646), so it gets a short release as soon as
/// the press is long, with the key still held (#32). The real release reaches no listener of iDrive's.
/// Same thread and same place as iDrive's own call, inside its dispatcher.
void startIdriveVoice(const void* event) {
    void* const inst = *g_voice.speech_inst_ptr;
    if (!g_voice.speech_detached || inst == NULL || inst != g_voice.speech_detached_inst) {
        return;
    }
    // The listener reads the class (first word), the key, pressed and long, nothing after them.
    static const size_t kEventRead = 0x28U;
    uint64_t copy[8] = {0U};  // the size of a CHmiMFLControllerEvent
    memcpy(copy, event, kEventRead);
    reinterpret_cast<char*>(copy)[0x1c] = 0;
    reinterpret_cast<char*>(copy)[0x24] = 0;
    typedef void (*SpeechEventFn)(void* self, const void* event);
    SpeechEventFn fn = NULL;
    memcpy(&fn, &g_voice.speech_fn, sizeof(fn));
    appLog("voice_key: long press over CarPlay: BMW's assistant");
    fn(inst, copy);
}

/// Our own listener: called by iDrive's dispatcher, on iDrive's thread, with each wheel key.
void onWheelKeyEvent(void*, const void* event) {
    try {
        const VoiceKeyMove move = voiceKeyMove(event);
        static bool long_press_done = false;  // iDrive's thread only
        if (move == kVoiceKeyHeld || move == kVoiceKeyReleasedLong) {
            if (!long_press_done && g_voice_carplay_on_top) {
                long_press_done = true;
                startIdriveVoice(event);
            }
        } else if (move == kVoiceKeyPressed) {
            long_press_done = false;
            const bool aside = g_voice_carplay_on_top;
            if (aside != g_voice.speech_detached) {
                appLog("voice_key: press, CarPlay %s", aside ? "on screen" : "not on screen");
            }
            setIdriveVoiceAside(aside);
        }
    } catch (...) {
        appLog("onWheelKeyEvent: caught unexpected exception");
    }
}

void teardownVoiceListeners() {
    if (g_voice.listening) {
        // Once this returns, our listener is neither running nor called again.
        callProcUnitEvent(false, &g_voice_listener_target,
                          reinterpret_cast<void*>(&onWheelKeyEvent));
        setIdriveVoiceAside(false);
    }
    memset(&g_voice, 0, sizeof(g_voice));  // iDrive may make the app again
}

// ---- Controller keys before iDrive uses them ----
// CHmiHomeApplication::controllerEvent calls its own IHmiHome::processHardKey(key) for each short
// press of a key that nothing on screen used; that opens iDrive's page or changes its source. true
// means the key is used up. BACK does nothing there: its release goes one page back with
// IHmiStateManager::restoreLastStateFromHistory(), without asking. Five other places in iDrive use
// that function, so only the first call after a BACK press that belongs to CarPlay is left out.
// Only these two objects get a copy of their function table, with our function in place of that one;
// no BMW code or file is changed. Any thread may read an object, so the copy is complete before the
// pointer to it is written. Read on software 201806271558. Where anything looks different nothing is
// changed: iDrive then gets the keys too and HoldMachine brings CarPlay back afterwards.
static const size_t kHomeTableWords = 2U + 32U;     // two words before the functions
static const size_t kStatesTableWords = 2U + 111U;
static const size_t kHomeSymbolBytes = 328U;        // the whole tables, with those of the other bases
static const size_t kStatesSymbolBytes = 556U;
static const unsigned kIdriveKeyBack = 2U;
static const int64_t kBackHeldMs = 10000;           // longest time between BACK's press and release

struct TableHook {
    void** object;     // its first word is the function table
    void** bmw_table;
    void* bmw_fn;
    void* table[kStatesTableWords];
};
TableHook g_key_hook;
TableHook g_back_hook;
volatile int64_t g_back_pressed_ms = -1;   // both functions run on iDrive's own thread

/// Whether CarPlay's picture has the screen. The flag knows iDrive's popups but may be a poll behind;
/// the state file knows a picture that stepped aside for a moment and a CarPlay that died.
bool carPlayOwnsKeys(const ServiceState& d) {
    return g_voice_carplay_on_top && g_last_gear != kReverseGear && d.onScreen() && d.picture;
}

bool callIdriveHardKey(void* self, unsigned key) {
    typedef bool (*ProcessHardKeyFn)(void* self, unsigned key);
    ProcessHardKeyFn bmw = NULL;
    memcpy(&bmw, &g_key_hook.bmw_fn, sizeof(bmw));
    return bmw(self, key);
}

/// carplayd gets every key by itself and opens the CarPlay app (EvoInputBridge::handleHardKey). Here
/// iDrive is only kept from using the same press.
bool onIdriveHardKey(void* self, unsigned key) {
    try {
        g_back_pressed_ms = -1;
        g_key_kept = false;
        if (carPlayOwnsKeys(readCurrentServiceState())) {
            if (key == kIdriveKeyBack && g_back_hook.object != NULL) {
                g_back_pressed_ms = monotonicMillis();
                g_key_kept = true;
                return true;
            }
            if (opensCarPlayApp(key, callActive())) {
                g_key_kept = true;
                appLog("buttons: key %u stays with CarPlay", key);
                return true;
            }
        }
    } catch (...) {
    }
    return callIdriveHardKey(self, key);
}

/// Returns whatever BMW's function returns; its caller for BACK does not look at it.
uintptr_t onIdriveGoBack(void* self) {
    try {
        const int64_t pressed = g_back_pressed_ms;
        g_back_pressed_ms = -1;
        if (pressed >= 0 && monotonicMillis() - pressed <= kBackHeldMs &&
            carPlayOwnsKeys(readCurrentServiceState())) {
            appLog("buttons: BACK stays with CarPlay");
            return 1U;
        }
    } catch (...) {
    }
    typedef uintptr_t (*GoBackFn)(void* self);
    GoBackFn bmw = NULL;
    memcpy(&bmw, &g_back_hook.bmw_fn, sizeof(bmw));
    return bmw(self);
}

#ifndef _WIN32
/// The size of the table `name` at `table` as iDrive's symbols give it, 0 if they do not.
size_t tableBytes(const void* table, const char* name) {
    Dl_info info;
    void* sym = NULL;
    memset(&info, 0, sizeof(info));
    if (dladdr1(table, &info, &sym, RTLD_DL_SYMENT) == 0 || sym == NULL ||
        info.dli_saddr != table || info.dli_sname == NULL || strcmp(info.dli_sname, name) != 0) {
        return 0U;
    }
    return static_cast<const ElfW(Sym)*>(sym)->st_size;
}

/// Puts `ours` in place of the function `fn_name` for iDrive's one object behind `getter_name`. Leaves
/// everything alone if anything looks different. On iDrive's own thread only (appOnInit).
bool hookTable(TableHook& hook, const char* what, const char* getter_name, const char* table_name,
               const char* fn_name, void* ours, size_t words, size_t symbol_bytes) {
    void* const sym_get = dlsym(RTLD_DEFAULT, getter_name);
    void* const sym_table = dlsym(RTLD_DEFAULT, table_name);
    void* const sym_fn = dlsym(RTLD_DEFAULT, fn_name);
    if (sym_get == NULL || sym_table == NULL || sym_fn == NULL) {
        appLog("buttons: %s not available, functions missing", what);
        return false;
    }
    // Another size is another table: a call past our copy would crash iDrive.
    const size_t bytes = tableBytes(sym_table, table_name);
    if (bytes != symbol_bytes) {
        appLog("buttons: %s not available, table has %u bytes instead of %u", what,
               static_cast<unsigned>(bytes), static_cast<unsigned>(symbol_bytes));
        return false;
    }
    typedef char* (*GetEntryFn)();
    GetEntryFn get_entry = NULL;
    memcpy(&get_entry, &sym_get, sizeof(get_entry));
    char* const entry = get_entry();
    void** const object = entry != NULL ? *reinterpret_cast<void***>(entry + 8) : NULL;
    void** const table = static_cast<void**>(sym_table);
    if (object == NULL || *object != static_cast<void*>(table + 2)) {
        appLog("buttons: %s not available, object %s", what, object ? "differs" : "missing");
        return false;
    }
    size_t at = 2U;
    while (at < words && table[at] != sym_fn) {
        ++at;
    }
    if (at == words) {
        appLog("buttons: %s not available, function not in the table", what);
        return false;
    }
    memcpy(hook.table, table, words * sizeof(void*));
    hook.table[at] = ours;
    hook.bmw_fn = sym_fn;
    hook.bmw_table = table + 2;
    hook.object = object;
    __sync_synchronize();
    *object = &hook.table[2];
    appLog("buttons: %s asked before iDrive (function %u)", what, static_cast<unsigned>(at - 2U));
    return true;
}

/// Our copy and functions stay valid, for a call that is already under way.
void unhookTable(TableHook& hook) {
    if (hook.object != NULL && *hook.object == static_cast<void*>(&hook.table[2])) {
        *hook.object = hook.bmw_table;
        __sync_synchronize();
    }
    hook.object = NULL;
}
#endif

void hookIdriveKeys() {
#ifndef _WIN32
    if (g_fw_injected || g_key_hook.object != NULL) {
        return;
    }
    if (hookTable(g_key_hook, "keys",
                  "_ZN9hmiplugin3getI8IHmiHomeEENS_25CPluginInstanceCacheUsageIT_EEv",
                  "_ZTV19CHmiHomeApplication", "_ZN19CHmiHomeApplication14processHardKeyEj",
                  reinterpret_cast<void*>(&onIdriveHardKey), kHomeTableWords,
                  kHomeSymbolBytes)) {
        hookTable(g_back_hook, "BACK",
                  "_ZN9hmiplugin3getI16IHmiStateManagerEENS_25CPluginInstanceCacheUsageIT_EEv",
                  "_ZTV16CHmiStateManager", "_ZN16CHmiStateManager27restoreLastStateFromHistoryEv",
                  reinterpret_cast<void*>(&onIdriveGoBack), kStatesTableWords,
                  kStatesSymbolBytes);
    }
#endif
}

void unhookIdriveKeys() {
#ifndef _WIN32
    unhookTable(g_back_hook);
    unhookTable(g_key_hook);
#endif
}

bool onCarPlayVisible(void*, const BmwParcelStorage& p) {
    try {
        const bool visible = parcelBool(p);
        g_hold.carPlayVisible(visible, monoSeconds());
        {
            TouchLock lock;
            g_page_visible = visible;
            logTouchAction(g_touch.shown(visible, g_hold.pictureKeptAside(), &touchPortKeptOnce));
        }
        g_voice_carplay_on_top = visible && g_hold.pictureOnTop(readCurrentServiceState());
        return true;
    } catch (...) {
        appLog("onCarPlayVisible: caught unexpected exception");
        return true;
    }
}

// ---- iDrive driving-mode popup setting probe (derived from EntryNav2-Android-Auto 0.13.0-rc.5) ----
struct DriveModePopupSetting {
    int setting;  // 1=on, 0=off, -1=unread
    int forced;   // 1=variant 0x519d forces popup, 0=not forced, -1=unread
};

DriveModePopupSetting readDriveModePopup() {
    DriveModePopupSetting out;
    out.setting = -1;
    out.forced = -1;
#ifndef _WIN32
    if (g_fw_injected && g_voice_resolve_sym == NULL) {
        return out;
    }
    typedef uintptr_t (*GetUsageFn)();
    typedef void* (*UsageGetFn)(const uintptr_t* usage);
    typedef bool (*IsVariantSetFn)(void* server, unsigned id);
    typedef void* (*CacheByNameFn)(const char* name);
    typedef void* (*CacheEntryFn)(void* cache);
    typedef bool (*IsPopupAvailableFn)(const void* device);

    // 1. Driving mode popup user setting: IDevCarFES::isPopupAvailable() (vtable slot 23).
    // Only invoked if the live device's vtable slot holds this exact thunk symbol, and only on a
    // device that this thread's instance cache already holds: CPluginInstanceCacheTLS::request<T>()
    // can wait on a semaphore and can reach abort(), so it is never called. Without the device the
    // setting stays unread and the popup is expected.
    {
        CacheByNameFn by_name = NULL;
        void* sym_by_name = voiceResolveSym("_ZN9hmiplugin28getInstanceCacheByIdentifierEPKc");
        void* sym_avail = voiceResolveSym("_ZThn28_NK10CDevCarFES16isPopupAvailableEv");
        if (sym_by_name != NULL && sym_avail != NULL) {
            memcpy(&by_name, &sym_by_name, sizeof(by_name));
            void* const cache = by_name("IDevCarFES");
            void** const cache_vtbl = cache ? *static_cast<void***>(cache) : NULL;
            if (cache_vtbl != NULL && cache_vtbl[2] != NULL) {
                CacheEntryFn get_entry = NULL;
                memcpy(&get_entry, &cache_vtbl[2], sizeof(get_entry));
                void* const entry = get_entry(cache);
                if (entry != NULL) {
                    void** const inst =
                        reinterpret_cast<void**>(static_cast<char*>(entry) + 8U);
                    void* const dev = *inst;
                    void** const vtbl = dev ? *static_cast<void***>(dev) : NULL;
                    if (vtbl != NULL && vtbl[23] == sym_avail) {
                        IsPopupAvailableFn avail_fn = NULL;
                        memcpy(&avail_fn, &sym_avail, sizeof(avail_fn));
                        out.setting = avail_fn(dev) ? 1 : 0;
                    }
                }
            }
        }
    }

    // 2. Forced-popup coding variant 0x519d via IHmiVariantServer::isVariantSet (vtable slot 3).
    {
        void* sym_get = voiceResolveSym(
            "_ZN9hmiplugin3getI17IHmiVariantServerEENS_25CPluginInstanceCacheUsageIT_EEv");
        void* sym_use = voiceResolveSym(
            "_ZNK9hmiplugin25CPluginInstanceCacheUsageI17IHmiVariantServerE3getEv");
        if (sym_get != NULL && sym_use != NULL) {
            GetUsageFn get_usage = NULL;
            UsageGetFn usage_get = NULL;
            memcpy(&get_usage, &sym_get, sizeof(get_usage));
            memcpy(&usage_get, &sym_use, sizeof(usage_get));
            const uintptr_t usage = get_usage();
            void* const srv = usage_get(&usage);
            void** const vtbl = srv ? *reinterpret_cast<void***>(srv) : NULL;
            if (vtbl != NULL && vtbl[3] != NULL) {
                IsVariantSetFn is_set = NULL;
                memcpy(&is_set, &vtbl[3], sizeof(is_set));
                out.forced = is_set(srv, 0x519dU) ? 1 : 0;
            }
        }
    }
#endif
    return out;
}

// ---- CDS Property Handlers ----

static const char* const kNotedStates[] = {"stopped",   "idle",         "connecting",
                                           "connected", "trust_iphone", "usb_error", "other"};

/// The status poll leaves behind what noteSensors() may need.
void rememberForNotes(const ServiceState& d) {
    const std::string keep_logs = std::string(g_data_dir) + "/keep_logs";
    const unsigned other = sizeof(kNotedStates) / sizeof(kNotedStates[0]) - 1U;
    unsigned word = 0U;
    if (d.pid > 0) {
        word = 1U;
        while (word < other && !d.is(kNotedStates[word])) {
            ++word;
        }
    }
    word |= d.onScreen() ? kNotedOnScreen : 0U;
    word |= pathExists(keep_logs) ? kNotedKeepLogs : 0U;
    __sync_synchronize();
    g_noted_service = word;
    __sync_synchronize();
    if ((word & kNotedKeepLogs) != 0U && !pathExists(keep_logs)) {
        // Switched off in the menu in this very moment: do not undo that.
        __sync_fetch_and_and(&g_noted_service, ~kNotedKeepLogs);
    }
}

/// Issue #79: do the sensors stay off while CarPlay is connected, or are they on without their view?
/// One line per change of the sensors or of P / R / N / D (5 and up are the forward gears), with the
/// clock, so that it can be matched with the time the driver wrote down. Screen -1000: no number yet, or
/// none since CarPlay's page got the focus, or since our menu or Help got it after the sensor view (692).
/// Only with "Keep logs" on: app.log outlives the trip and is attached to public reports. Runs in
/// iDrive's callbacks, so the service's state is the latest poll's: reading it can wait. Two callbacks
/// at once can at worst swap or repeat a line.
void noteSensors(bool sensors_changed) {
    static const unsigned kMaxLines = 200U;
    const int gear = g_last_gear > 5 ? 5 : g_last_gear;
    if (__sync_lock_test_and_set(&g_noted_gear, gear) == gear && !sensors_changed) {
        return;
    }
    const unsigned service = g_noted_service;
    if ((service & kNotedKeepLogs) == 0U || g_sensor_lines >= kMaxLines) {
        return;
    }
    const unsigned line = __sync_add_and_fetch(&g_sensor_lines, 1U);
    if (line > kMaxLines) {
        return;
    }
    // By hand: glibc's calendar functions take a lock for the time zone.
    const int second = static_cast<int>(time(NULL) % 86400);
    appLog("sensors: park assist %d, gear %d, screen %d, CarPlay %s, on screen %d, "
           "%02d:%02d:%02d UTC%s", g_last_pdc,
           g_last_gear, g_last_screen, kNotedStates[service & 7U],
           (service & kNotedOnScreen) != 0U ? 1 : 0, second / 3600, second / 60 % 60, second % 60,
           line == kMaxLines ? " (further changes are not logged)" : "");
}

bool onGearChanged(void*, const BmwBasicStringU16& value) {
    try {
        char text[160];
        narrowU16(value, text, sizeof(text));
        const int gear = cdsGearValue(text, -1);
        if (gear < 0) {
            return true;  // unreadable: that does not end reverse
        }
        if (gear != g_last_gear) {
            g_last_gear = gear;
            if (g_hold.gearChanged(gear, monoSeconds())) {
                char msg[32];
                snprintf(msg, sizeof(msg), "gear %d", gear);
                sendControl(g_control_name, msg);
            }
            if (g_hold.pictureKeptAside()) {
                g_voice_carplay_on_top = false;
            }
            noteSensors(false);
        }
        return true;
    } catch (...) {
        appLog("onGearChanged: caught unexpected exception");
        return true;
    }
}

bool onPdcChanged(void*, const BmwBasicStringU16& value) {
    try {
        char text[160];
        narrowU16(value, text, sizeof(text));
        const int pdc = cdsIntField(text, "PDCStatus", -1);
        if (pdc < 0) {
            return true;  // unreadable: that does not switch the sensors off
        }
        if (pdc != g_last_pdc) {
            appLog("CDS sensors.PDCStatus = '%s' -> park assist %d", text, pdc);
            g_last_pdc = pdc;
            g_hold.pdcChanged(pdc);
            if (g_hold.pictureKeptAside()) {
                g_voice_carplay_on_top = false;
            }
            noteSensors(true);
        }
        return true;
    } catch (...) {
        appLog("onPdcChanged: caught unexpected exception");
        return true;
    }
}

/// The driver changed the driving mode: CarPlay makes room for iDrive's popup.
void announceDriveMode(int mode) {
    g_reset_drive_mode = -1;
    char msg[32];
    snprintf(msg, sizeof(msg), "drivemode %d", mode);
    sendControl(g_control_name, msg);
    g_hold.driveModeChanged(monoSeconds());
    appLog("drive mode %d: CarPlay makes room for iDrive's popup", mode);
}

bool onScreenChanged(void*, const BmwBasicStringU16& value) {
    try {
        char text[240];
        narrowU16(value, text, sizeof(text));
        const int screen = cdsIntField(text, "visibleContext", -1);
        if (screen != g_last_screen) {
            g_last_screen = screen;
            if (screen == kMediaScreen) {
                g_from_media = true;
            } else if (screen < kOurScreensFrom) {
                g_from_media = false;  // plugin pages, ours included, keep it until our menu opens
            }
            appLog("CDS hmi.graphicalContext = '%s'", text);
            g_hold.screenChanged(screen);
            if (screen == kDriveModeScreen && g_reset_drive_mode >= 0 &&
                monoSeconds() - g_reset_drive_mode_at <= 2) {
                announceDriveMode(g_reset_drive_mode);
            }
        }
        return true;
    } catch (...) {
        appLog("onScreenChanged: caught unexpected exception");
        return true;
    }
}

bool onCallStatusLine(int line, const BmwBasicStringU16& value) {
    char text[200];
    narrowU16(value, text, sizeof(text));
    const bool active = cdsCallActive(text);
    const bool was = callActive();
    g_call_line[line] = active;
    const int state = cdsIntField(text, "state", -1);
    if (state != g_call_state[line]) {
        // Only the number: whatever else the car sends about a call stays out of the log.
        appLog("CDS communication.callStatus%d: state %d -> %d", line, g_call_state[line], state);
        g_call_state[line] = state;
    }
    g_hold.callChanged(callActive(), monoSeconds());
    if (was != callActive()) {
        sendControl(g_control_name, callActive() ? "call 1" : "call 0");
    }
    return true;
}

bool onCallStatus0(void*, const BmwBasicStringU16& v) {
    try {
        return onCallStatusLine(0, v);
    } catch (...) {
        appLog("onCallStatus0: caught unexpected exception");
        return true;
    }
}

bool onCallStatus1(void*, const BmwBasicStringU16& v) {
    try {
        return onCallStatusLine(1, v);
    } catch (...) {
        appLog("onCallStatus1: caught unexpected exception");
        return true;
    }
}

bool onDayNightChanged(void*, const BmwBasicStringU16& value) {
    try {
        char text[160];
        narrowU16(value, text, sizeof(text));
        const int v = cdsIntField(text, "dayNightChangeOver", -1);
        if (v == g_last_day_night) {
            return true;
        }
        g_last_day_night = v;
        if (v != 1 && v != 2) {
            return true;
        }
        writeDayNightFile(g_day_night_file, v);
        char msg[32];
        snprintf(msg, sizeof(msg), "daynight %d", v);
        sendControl(g_control_name, msg);
        return true;
    } catch (...) {
        appLog("onDayNightChanged: caught unexpected exception");
        return true;
    }
}

bool onDriveModeProp(int prop, const BmwBasicStringU16& value) {
    char text[160];
    narrowU16(value, text, sizeof(text));
    const int v = cdsIntField(text, "mode", -1);
    const int was = g_last_drive_mode[prop];
    if (v == was) {
        return true;
    }
    const int invalid = (prop == 1) ? 63 : 15;
    g_last_drive_mode[prop] = v;
    const bool valid = v >= 0 && v != invalid;
    const bool change =
        valid && ((was >= 0 && was != invalid) ||
                  (was < 0 && g_drive_mode_sub_at >= 0 && monoSeconds() - g_drive_mode_sub_at >= 5));
    if (!change) {
        return true;
    }
    appLog("drive mode %d -> %d", was, v);
    const DriveModePopupSetting popup = readDriveModePopup();
    appLog("drive mode popup: setting=%d forced=%d", popup.setting, popup.forced);
    if (!driveModePopupExpected(popup.setting, popup.forced)) {
        appLog("drive mode change: iDrive driving mode popup is off; CarPlay stays on screen");
        return true;
    }
    if (popup.setting < 0 && popup.forced != 1 && g_last_screen != kDriveModeScreen) {
        // iDrive's setting cannot be read every time. With its popup off, room for it is a black
        // screen (#92).
        appLog("drive mode change: popup setting unknown; CarPlay stays on screen until it opens");
        g_reset_drive_mode = v;
        g_reset_drive_mode_at = monoSeconds();
        return true;
    }
    if (driveModeResetByCar(g_last_gear, v, g_last_screen)) {
        appLog("drive mode %d -> %d in gear %d without a popup: the car's own reset, CarPlay stays "
               "on screen", was, v, g_last_gear);
        g_reset_drive_mode = v;
        g_reset_drive_mode_at = monoSeconds();
        return true;
    }
    announceDriveMode(v);
    return true;
}

bool onDriveMode0(void*, const BmwBasicStringU16& v) {
    try {
        return onDriveModeProp(0, v);
    } catch (...) {
        appLog("onDriveMode0: caught unexpected exception");
        return true;
    }
}

bool onDriveMode1(void*, const BmwBasicStringU16& v) {
    try {
        return onDriveModeProp(1, v);
    } catch (...) {
        appLog("onDriveMode1: caught unexpected exception");
        return true;
    }
}

/// Issue #12: which value tells that the ignition is off? Only logged, nothing acts on it yet.
/// Seen on an EntryNav2: keyPosition terminalStatus 10/13, vehicleConditionStatus 5/7/11,
/// terminalStatus30b 13; engine.status 0 -> 1 -> 2 when the engine starts.
void logIgnitionValue(int prop, const char* name, const BmwBasicStringU16& value) {
    static const unsigned kMaxLines = 100U;
    char text[sizeof(g_ignition_text[0])];
    narrowU16(value, text, sizeof(text));
    if (strcmp(text, g_ignition_text[prop]) == 0 || g_ignition_lines >= kMaxLines) {
        return;
    }
    ++g_ignition_lines;
    memcpy(g_ignition_text[prop], text, sizeof(text));
    appLog("CDS %s = '%s'%s", name, text,
           g_ignition_lines == kMaxLines ? " (further changes are not logged)" : "");
}

bool onKeyPosition(void*, const BmwBasicStringU16& v) {
    try {
        logIgnitionValue(0, "driving.keyPosition", v);
    } catch (...) {
        appLog("onKeyPosition: caught unexpected exception");
    }
    return true;
}

bool onEngineStatus(void*, const BmwBasicStringU16& v) {
    try {
        logIgnitionValue(1, "engine.status", v);
    } catch (...) {
        appLog("onEngineStatus: caught unexpected exception");
    }
    return true;
}

/// The compass of an Ethernet cluster. The first values are logged as the car gave them: other cars may count them
/// differently.
bool onGpsExtended(void*, const BmwBasicStringU16& v) {
    static const unsigned kMaxLines = 3U;
    try {
        char text[256];
        narrowU16(v, text, sizeof(text));
        const int degrees = g_car_heading.feed(text, monotonicMillis());
        if (degrees >= 0) {
            if (g_heading_lines < kMaxLines) {
                ++g_heading_lines;
                appLog("CDS navigation.GPSExtendedInfo: heading %d, speed %d -> %d degrees", g_car_heading.raw(),
                       cdsIntField(text, "speed", -1), degrees);
            }
            char msg[32];
            snprintf(msg, sizeof(msg), "heading %d", degrees);
            sendControl(g_control_name, msg);
        }
    } catch (...) {
        appLog("onGpsExtended: caught unexpected exception");
    }
    return true;
}

void subscribeRun(void*) {
    try {
        if (g_run_app == NULL) {
            return;
        }
        addCdsProperty(g_run_app, "driving.gear", &onGearChanged);
        addCdsProperty(g_run_app, "sensors.PDCStatus", &onPdcChanged);
        addCdsProperty(g_run_app, "hmi.graphicalContext", &onScreenChanged);
        addCdsProperty(g_run_app, "communication.callStatus0", &onCallStatus0);
        addCdsProperty(g_run_app, "communication.callStatus1", &onCallStatus1);
        addCdsProperty(g_run_app, "vehicle.dayNightChangeOver", &onDayNightChanged);
        g_drive_mode_sub_at = monoSeconds();
        addCdsProperty(g_run_app, "driving.mode", &onDriveMode0);
        addCdsProperty(g_run_app, "driving.mode35up", &onDriveMode1);
        addCdsProperty(g_run_app, "driving.keyPosition", &onKeyPosition);
        addCdsProperty(g_run_app, "engine.status", &onEngineStatus);
        if (g_no_navigation) {
            addCdsProperty(g_run_app, "navigation.GPSExtendedInfo", &onGpsExtended);
        }
    } catch (...) {
        appLog("subscribeRun: caught unexpected exception");
    }
}

void statusRun(void*) {
    try {
        if (g_run_app == NULL) {
            return;
        }
        // Uptime checks run on the monotonic clock: the wall clock jumps when the
        // head unit syncs time, which would clear the guards early or stall autostart.
        // Only the persisted boot-guard timestamps need wall-clock seconds.
        const long now_sec = static_cast<long>(time(NULL));
        const long up_sec = monoSeconds();
        markGuardsLivedInDir(g_data_dir, g_init_time, g_autostart_at, up_sec,
                             g_load_lived, g_autostart_lived);
        resetGuardsWhenStableInDir(g_data_dir, g_init_time, up_sec, g_stable_marked);

        driveDaemonStop();
#if CARPLAY_START_ON_OPEN
        if (!g_menu_focused && menuCoveredByCar()) {
            g_menu_covered = true;
        }
#endif

        if (g_restart_after_stop && !g_stop_pending && !g_update_flow.blocksCarPlayStart()) {
            const ServiceState d_restart = readCurrentServiceState();
            const int64_t now_ms = monotonicMillis();
            if (d_restart.pid == 0 &&
                (g_last_launch_ms < 0 || now_ms - g_last_launch_ms >= g_launch_debounce_ms)) {
                g_restart_after_stop = false;
                removeFile(std::string(g_data_dir) + "/bootguard");
                launchDaemonProcess();
            }
        }

        if (!g_autostart_done && g_init_time > 0 && up_sec - g_init_time >= g_autostart_delay_sec &&
            !g_update_flow.blocksCarPlayStart()) {
            g_autostart_done = true;
            if (pathExists(std::string(g_data_dir) + "/autostart")) {
                const ServiceState d0 = readCurrentServiceState();
                if (d0.pid == 0 && bootGuardAllowsInDir(g_data_dir, now_sec)) {
                    launchAutostart(up_sec);
                }
            }
        }
        stepAutostartRelaunch(now_sec, up_sec);

        const ServiceState d = readCurrentServiceState();
        rememberForNotes(d);
        pollCopyLogsHelper(up_sec);
        pollUpdateHelper(up_sec, d);
        stepSettingsRestart(d);

        const bool connecting = d.is("connecting");
        const bool connected = d.is("connected");
        const bool trust_iphone = d.is("trust_iphone");
        const bool usb_error = d.is("usb_error");
        const bool wifi_error = d.is("wifi_error");
        setConnectingSpinner(connecting && !connected);
        setHomeCarPlayBarVisible(connected);
        bool ddp_needs_reboot = false;
#ifndef _WIN32
        ddp_needs_reboot =
            (g_ddp_needs_reboot_file != NULL && g_ddp_needs_reboot_file[0] != '\0' &&
             access(g_ddp_needs_reboot_file, F_OK) == 0);
#endif
        if (ddp_needs_reboot && !g_ddp_reboot_logged) {
            g_ddp_reboot_logged = true;
            appLog("ddp_needs_reboot (%s): DDPServer stopped; reboot headunit to restore BT audio",
                   g_ddp_needs_reboot_file);
        }
        const unsigned want_text =
            trust_iphone
                ? rhmi::kTextTrustPrompt
                : (connecting
                       ? rhmi::kTextConnecting
                       : (usb_error
                              ? rhmi::kTextUsbError
                              : (wifi_error
                                     ? rhmi::kTextWifiError
                                     : ((!connected && ddp_needs_reboot)
                                            ? rhmi::kTextRebootForBt
                                            : rhmi::kTextDefault))));
        if (want_text != g_shown_text) {
            updateTextModel(g_run_app, rhmi::kEntryTextModel, want_text);
            g_shown_text = want_text;
        }

        const int stop_wanted = (d.pid != 0) ? 1 : 0;
        if (stop_wanted != g_stop_shown) {
            setComponentVisible(g_run_app, rhmi::kStopButton, stop_wanted != 0);
            g_stop_shown = stop_wanted;
        }

        g_hold.tellService(d);

        if (takeMediaRecall(g_media_recall_file, d.pid, static_cast<uint32_t>(monotonicMillis()))) {
            const ServiceState cur = readCurrentServiceState();
            if (cur.pid == d.pid && cur.overlay == 0 && cur.is("connected") &&
                !callActive() && g_last_gear != kReverseGear) {
                g_hold.showAndHold("double MEDIA", monoSeconds());
            }
        }

        const unsigned row =
            connected
                ? rhmi::kTextRowOpen
                : (trust_iphone
                       ? rhmi::kTextRowTrustPrompt
                       : (connecting
                              ? rhmi::kTextRowConnecting
                              : (usb_error
                                     ? rhmi::kTextRowUsbError
                                     : (wifi_error
                                            ? rhmi::kTextRowWifiError
                                            : (ddp_needs_reboot ? rhmi::kTextRowRebootForBt
                                                                : rhmi::kTextStart)))));
        if (row != g_shown_row) {
            updateTextModel(g_run_app, rhmi::kStartRowModel, row);
            g_shown_row = row;
        }

        g_hold.poll(d, monoSeconds(), monotonicMillis());
        postMediaRetry();
        const bool on_top = g_hold.pictureOnTop(d);
        g_voice_carplay_on_top = on_top;
        {
            TouchLock lock;
            logTouchAction(g_touch.poll(g_page_visible, on_top, &touchPortKeptOnce));
        }
        if (g_fw.post_runnable != NULL) {
            g_fw.post_runnable(g_run_app, &g_status_runnable, kStatusPollMs);
        }
    } catch (...) {
        appLog("statusRun: caught unexpected exception");
    }
}

// ---- PluginApp vtable hooks (slots 21, 22, 23) ----

bool appOnInit(void* self) {
    try {
        if (g_fw.add_action_handler != NULL) {
            BmwActionDelegate d;
            d.object = self;
            d.stub = &onStartRow;
            g_fw.add_action_handler(self, rhmi::kActStart, d);
            d.stub = &onStopRow;
            g_fw.add_action_handler(self, rhmi::kActStop, d);
            d.stub = &onAutostartToggle;
            g_fw.add_action_handler(self, rhmi::kActAutostart, d);
            d.stub = &onUsbCableToggle;
            g_fw.add_action_handler(self, rhmi::kActUsbCable, d);
            d.stub = &onKeepLogsToggle;
            g_fw.add_action_handler(self, rhmi::kActKeepLogs, d);
            d.stub = &onCopyLogsRow;
            g_fw.add_action_handler(self, rhmi::kActCopyLogs, d);
            d.stub = &onUpdateRow;
            g_fw.add_action_handler(self, rhmi::kActUpdate, d);
            d.stub = &onDongleToggle;
            g_fw.add_action_handler(self, rhmi::kActDongle, d);
            d.stub = &onSpeakersToggle;
            g_fw.add_action_handler(self, rhmi::kActSpeakers, d);
            d.stub = &onKombiToggle;
            g_fw.add_action_handler(self, rhmi::kActKombi, d);
        }
        if (g_fw.add_state_handler != NULL) {
            BmwActionDelegate d;
            d.object = self;
            d.stub = &onMenuFocus;
            g_fw.add_state_handler(self, rhmi::kMenuState, rhmi::kHandlerFocus, d);
            d.stub = &onHelpFocus;
            g_fw.add_state_handler(self, rhmi::kHelpState, rhmi::kHandlerFocus, d);
            d.stub = &onCarPlayFocus;
            g_fw.add_state_handler(self, rhmi::kCarPlayState, rhmi::kHandlerFocus, d);
            d.stub = &onCarPlayVisible;
            g_fw.add_state_handler(self, rhmi::kCarPlayState, rhmi::kHandlerVisible, d);
        }
        g_init_time = monoSeconds();
        if (g_init_time <= 0) {
            g_init_time = 1;  // 0 means "not initialised" to the guard reset
        }
        const bool ok = (g_fw.on_init != NULL) ? g_fw.on_init(self) : true;
        g_run_app = self;
        writeVehicleCodingFiles();
        initVoiceListenerApi();
        hookIdriveKeys();
        syncSettingsModels(self);
        makeRunnable(g_spin_runnable, &spinRun);
        makeRunnable(g_menu_return_runnable, &menuReturnRun);
        makeRunnable(g_media_retry_runnable, &mediaRetryRun);
        makeRunnable(g_sub_runnable, &subscribeRun);
#ifndef _WIN32
        makeRunnable(g_home_bar_runnable, &homeBarClickRun);
#endif
        if (g_fw.post_runnable != NULL) {
            g_fw.post_runnable(self, &g_sub_runnable, 1500U);
        }
        makeRunnable(g_status_runnable, &statusRun);
        if (g_fw.post_runnable != NULL) {
            g_fw.post_runnable(self, &g_status_runnable, 2000U);
        }
        return ok;
    } catch (...) {
        appLog("appOnInit: caught unexpected exception");
        return false;
    }
}

void appOnError(void*, unsigned code, const BmwBasicStringChar& text) {
    try {
        appLog("onError %u: %s", code, text.data ? text.data : "(null)");
    } catch (...) {
    }
}

void appOnFinalize(void* self) {
    try {
        unhookIdriveKeys();
        teardownVoiceListeners();
        setHomeCarPlayBarVisible(false);
        g_run_app = NULL;
        {
            TouchLock lock;
            g_page_visible = false;
            g_touch.release();
        }
        if (g_fw.on_finalize != NULL) {
            g_fw.on_finalize(self);
        }
    } catch (...) {
        appLog("appOnFinalize: caught unexpected exception");
    }
}

void* createApp(void* dispatcher, const char* name, const void* params, const void* config) {
    try {
#ifndef _WIN32
        mkdir(g_data_dir, 0755);
#endif
        if (isAppDisabledInDir(g_data_dir)) {
            appLog("createApp: disabled via app.disable");
            return NULL;
        }
        // Refusals that cannot crash the host come before the crash guard, so they
        // do not burn guard attempts and disable the plugin for good.
        if (g_app != NULL) {
            return NULL;
        }
        if ((!g_fw_injected && !g_fw.resolveFromDefault()) || !g_fw.isComplete()) {
            appLog("createApp: BMW framework symbols unavailable in process");
            return NULL;
        }
        if (!crashGuardAllowsInDir(g_data_dir, static_cast<long>(time(NULL)))) {
            appLog("createApp: blocked by crash guard");
            return NULL;
        }

        // Never let std::bad_alloc unwind into HmiMain3D.
        void* mem = ::operator new(kPluginAppStorage, std::nothrow);
        if (mem == NULL) {
            return NULL;
        }
        memset(mem, 0, kPluginAppStorage);

        BmwBasicStringChar app_name;
        app_name.data = NULL;
        appLog("createApp: constructing PluginApp (name=%s)", name ? name : "EntryCarPlay");
        g_fw.bstr_ctor_cstr(&app_name, name ? name : "EntryCarPlay");
        g_fw.plugin_app_ctor(mem, dispatcher, &app_name, 1U, 0U, 1, params, config);
        g_fw.bstr_dtor(&app_name);
        appLog("createApp: PluginApp constructed (%p)", mem);

        void** base = *reinterpret_cast<void***>(mem);
        if (base != NULL) {
            memcpy(g_vtbl, base - 2, sizeof(g_vtbl));
        } else {
            memset(g_vtbl, 0, sizeof(g_vtbl));
        }
        g_vtbl[2 + kSlotOnError] = reinterpret_cast<void*>(&appOnError);
        g_vtbl[2 + kSlotOnInit] = reinterpret_cast<void*>(&appOnInit);
        g_vtbl[2 + kSlotOnFinalize] = reinterpret_cast<void*>(&appOnFinalize);
        *reinterpret_cast<void***>(mem) = g_vtbl + 2;

        g_app = mem;
        return mem;
    } catch (...) {
        appLog("createApp: caught unexpected exception");
        return NULL;
    }
}

void destroyApp(void* app) {
    try {
        if (!app) {
            return;
        }
        unhookIdriveKeys();
        teardownVoiceListeners();
        void** vt = *reinterpret_cast<void***>(app);
        if (vt != NULL && vt[1] != NULL) {
            void (*deleting_dtor)(void*) = NULL;
            memcpy(&deleting_dtor, &vt[1], sizeof(deleting_dtor));
            deleting_dtor(app);
        } else {
            ::operator delete(app);
        }
        if (app == g_app) {
            g_app = NULL;
            g_run_app = NULL;
        }
    } catch (...) {
        appLog("destroyApp: caught unexpected exception");
    }
}

}  // namespace
}  // namespace hmi
}  // namespace platform
}  // namespace carplay

extern "C" {

__attribute__((visibility("default"))) EntryPluginAppInfo pluginAppInfo = {
    1U,
    0U,
    "Apple CarPlay",
    "EntryCarPlay",
    1U,
    &carplay::platform::hmi::createApp,
    &carplay::platform::hmi::destroyApp
};

__attribute__((visibility("default"))) void entryCarPlaySetFrameworkApiForTest(
    const carplay::platform::BmwFrameworkApi* api,
    const char* data_dir,
    const char* control_name,
    const char* state_file,
    const carplay::platform::EntryCarPlayTestOptions* test_opts) {
    try {
        using namespace carplay::platform::hmi;
        if (api != NULL) {
            g_fw = *api;
            g_fw_injected = true;
        } else {
            g_fw = carplay::platform::BmwFrameworkApi();
            g_fw_injected = false;
        }

        if (api == NULL && data_dir == NULL && control_name == NULL &&
            state_file == NULL && test_opts == NULL) {
            resetPluginConfigToDefaults();
            resetSessionRuntimeState();
            g_app = NULL;
            g_run_app = NULL;
            return;
        }

        resetSessionRuntimeState();

        if (data_dir != NULL) {
            copyPathOverride(g_data_dir_buf, sizeof(g_data_dir_buf), data_dir, g_data_dir);
            // Keep all secondary runtime/service files out of /opt and /tmp/entry-carplay* in tests.
            snprintf(g_stop_file_buf, sizeof(g_stop_file_buf), "%s/STOP", g_data_dir);
            g_stop_file = g_stop_file_buf;
            snprintf(g_service_log_buf, sizeof(g_service_log_buf), "%s/service.log", g_data_dir);
            g_service_log = g_service_log_buf;
            snprintf(g_app_key_file_buf, sizeof(g_app_key_file_buf), "%s/appkey", g_data_dir);
            g_app_key_file = g_app_key_file_buf;
            snprintf(g_hard_key_file_buf, sizeof(g_hard_key_file_buf), "%s/hardkey", g_data_dir);
            g_hard_key_file = g_hard_key_file_buf;
            snprintf(g_day_night_file_buf, sizeof(g_day_night_file_buf), "%s/daynight", g_data_dir);
            g_day_night_file = g_day_night_file_buf;
            snprintf(g_media_recall_file_buf, sizeof(g_media_recall_file_buf),
                     "%s/media-recall", g_data_dir);
            g_media_recall_file = g_media_recall_file_buf;
            snprintf(g_settings_restart_file_buf, sizeof(g_settings_restart_file_buf),
                     "%s/settings-restart", g_data_dir);
            g_settings_restart_file = g_settings_restart_file_buf;
            snprintf(g_car_source_file_buf, sizeof(g_car_source_file_buf),
                     "%s/car-source", g_data_dir);
            g_car_source_file = g_car_source_file_buf;
            snprintf(g_ddp_needs_reboot_file_buf, sizeof(g_ddp_needs_reboot_file_buf),
                     "%s/ddp-needs-reboot", g_data_dir);
            g_ddp_needs_reboot_file = g_ddp_needs_reboot_file_buf;
            snprintf(g_usbcfg_hold_file_buf, sizeof(g_usbcfg_hold_file_buf),
                     "%s/usbcfg-hold", g_data_dir);
            g_usbcfg_hold_file = g_usbcfg_hold_file_buf;
            g_supervisor_bin = "";
            g_service_bin = "";
        }
        if (control_name != NULL) {
            copyPathOverride(
                g_control_name_buf, sizeof(g_control_name_buf), control_name, g_control_name);
        }
        if (state_file != NULL) {
            copyPathOverride(g_state_file_buf, sizeof(g_state_file_buf), state_file, g_state_file);
        }

        if (test_opts != NULL) {
            copyPathOverride(g_stop_file_buf, sizeof(g_stop_file_buf),
                             test_opts->stop_file, g_stop_file);
            copyPathOverride(g_service_bin_buf, sizeof(g_service_bin_buf),
                             test_opts->service_bin, g_service_bin);
            copyPathOverride(g_supervisor_bin_buf, sizeof(g_supervisor_bin_buf),
                             test_opts->supervisor_bin, g_supervisor_bin);
            copyPathOverride(g_service_log_buf, sizeof(g_service_log_buf),
                             test_opts->service_log, g_service_log);
            copyPathOverride(g_app_key_file_buf, sizeof(g_app_key_file_buf),
                             test_opts->app_key_file, g_app_key_file);
            copyPathOverride(g_day_night_file_buf, sizeof(g_day_night_file_buf),
                             test_opts->day_night_file, g_day_night_file);
            copyPathOverride(g_media_recall_file_buf, sizeof(g_media_recall_file_buf),
                             test_opts->media_recall_file, g_media_recall_file);
            copyPathOverride(g_settings_restart_file_buf, sizeof(g_settings_restart_file_buf),
                             test_opts->settings_restart_file, g_settings_restart_file);
            copyPathOverride(g_ddp_needs_reboot_file_buf, sizeof(g_ddp_needs_reboot_file_buf),
                             test_opts->ddp_needs_reboot_file, g_ddp_needs_reboot_file);
            g_voice_version_file = "/etc/version";
            g_voice_resolve_sym = NULL;
            if (test_opts->voice_api != NULL) {
                if (test_opts->voice_api->version_file != NULL) {
                    g_voice_version_file = test_opts->voice_api->version_file;
                }
                g_voice_resolve_sym = test_opts->voice_api->resolve_sym;
            }
            if (test_opts->stop_term_ms > 0L) {
                g_stop_term_ms = test_opts->stop_term_ms;
            }
            if (test_opts->stop_kill_ms > 0L) {
                g_stop_kill_ms = test_opts->stop_kill_ms;
            }
            if (test_opts->stop_giveup_ms > 0L) {
                g_stop_giveup_ms = test_opts->stop_giveup_ms;
            }
            if (test_opts->launch_debounce_ms >= 0L) {
                g_launch_debounce_ms = test_opts->launch_debounce_ms;
            }
            if (test_opts->autostart_delay_sec >= 0L) {
                g_autostart_delay_sec = test_opts->autostart_delay_sec;
            }
            for (unsigned i = 0U; i < kAutostartRelaunches; ++i) {
                if (test_opts->autostart_relaunch_ms[i] >= 0L) {
                    g_autostart_relaunch_ms[i] = test_opts->autostart_relaunch_ms[i];
                }
            }
        }
    } catch (...) {
    }
}

}  // extern "C"
