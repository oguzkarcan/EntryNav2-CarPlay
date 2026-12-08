#include "carplay/platform/entry_carplay_plugin.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <string>

#include "carplay/platform/file_util.hpp"

namespace carplay {
namespace platform {

namespace {

static const int kCrashGuardMax = 3;
static const long kCrashGuardWindowSec = 15 * 60;
static const long kStableAfterSec = 120;
static const long kLoadLivedAfterSec = 30;
static const long kAutostartLivedAfterSec = 15;
static const int kBootGuardMax = 3;
static const long kBootGuardWindowSec = 15 * 60;
static const int kGuardEntriesMax = 8;
static const size_t kBootIdMax = 40U;

struct GuardEntry {
    long date;
    char boot[kBootIdMax];
    bool lived;
};

bool validBootId(const char* id) {
    if (id == NULL) {
        return false;
    }
    const size_t n = strlen(id);
    if (n >= kBootIdMax) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        const char c = id[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '-')) {
            return false;
        }
    }
    return true;
}

const char* currentBootId() {
    static char id[kBootIdMax] = "";
    static bool read_once = false;
    if (!read_once) {
        read_once = true;
#ifndef _WIN32
        FILE* f = fopen("/proc/sys/kernel/random/boot_id", "r");
        if (f != NULL) {
            if (fgets(id, sizeof(id), f) != NULL) {
                id[strcspn(id, "\r\n")] = '\0';
            }
            fclose(f);
        }
        if (!validBootId(id)) {
            id[0] = '\0';
        }
#endif
    }
    return id;
}

bool guardDateRecent(long date, long now, long window) {
    const long long d = static_cast<long long>(now) - static_cast<long long>(date);
    return d < window && -d < window;
}

bool guardEntryCounts(const GuardEntry& e, const char* boot) {
    return !e.lived || (boot != NULL && boot[0] != '\0' && strcmp(e.boot, boot) == 0);
}

bool parseGuardLine(const char* line, GuardEntry& e) {
    char* end = NULL;
    errno = 0;
    const long date = strtol(line, &end, 10);
    if (end == line || errno != 0) {
        return false;
    }
    e.date = date;
    e.boot[0] = '\0';
    e.lived = false;
    if (*end == '\n' || *end == '\r' || *end == '\0') {
        return true;  // legacy "<date>" line
    }
    char boot[kBootIdMax + 1];
    int lived = -1;
    char rest = '\0';
    if (*end != ' ' || sscanf(end, " %40s %d%c", boot, &lived, &rest) < 2 ||
        (rest != '\0' && rest != '\n' && rest != '\r') ||
        (lived != 0 && lived != 1) || !validBootId(boot)) {
        return false;
    }
    if (strcmp(boot, "-") != 0) {
        memcpy(e.boot, boot, strlen(boot) + 1U);
    }
    e.lived = (lived == 1);
    return true;
}

int readGuardEntries(const std::string& path, long now, long window, GuardEntry* out) {
    FILE* f = fopen(path.c_str(), "r");
    if (f == NULL) {
        return 0;
    }
    int n = 0;
    char line[128];
    while (n < kGuardEntriesMax && fgets(line, sizeof(line), f) != NULL) {
        GuardEntry e;
        if (parseGuardLine(line, e) && guardDateRecent(e.date, now, window)) {
            out[n++] = e;
        }
    }
    fclose(f);
    return n;
}

bool writeGuardEntries(const std::string& path, const GuardEntry* entries, int n) {
    std::string out;
    char line[96];
    for (int i = 0; i < n && i < kGuardEntriesMax; ++i) {
        snprintf(line, sizeof(line), "%ld %s %d\n",
                 entries[i].date,
                 entries[i].boot[0] ? entries[i].boot : "-",
                 entries[i].lived ? 1 : 0);
        out += line;
    }
    return writeFileAtomic(path, reinterpret_cast<const uint8_t*>(out.data()), out.size());
}

bool guardTurnFile(const std::string& path, long now_sec, long window_sec, int max_count, const char* boot) {
    GuardEntry entries[kGuardEntriesMax];
    const int n = readGuardEntries(path, now_sec, window_sec, entries);
    int kept = 0;
    for (int i = 0; i < n; ++i) {
        if (guardEntryCounts(entries[i], boot)) {
            entries[kept++] = entries[i];
        }
    }
    if (kept >= max_count || kept >= kGuardEntriesMax) {
        return false;
    }
    GuardEntry& e = entries[kept++];
    e.date = now_sec;
    e.boot[0] = '\0';
    if (boot != NULL && validBootId(boot)) {
        memcpy(e.boot, boot, strlen(boot) + 1U);
    }
    e.lived = false;
    writeGuardEntries(path, entries, kept);
    return true;
}

void markGuardFileLived(const std::string& path, const char* boot) {
    if (boot == NULL || boot[0] == '\0' || !validBootId(boot)) {
        return;
    }
    GuardEntry entries[kGuardEntriesMax];
    const long kAnyDate = 0x7fffffffL;
    const int n = readGuardEntries(path, 0L, kAnyDate, entries);
    bool changed = false;
    for (int i = 0; i < n; ++i) {
        if (!entries[i].lived && strcmp(entries[i].boot, boot) == 0) {
            entries[i].lived = true;
            changed = true;
        }
    }
    if (changed) {
        writeGuardEntries(path, entries, n);
    }
}

#ifndef _WIN32
template <typename FnPtr>
bool resolveDefaultSym(const char* sym_name, FnPtr& out) {
    void* raw = dlsym(RTLD_DEFAULT, sym_name);
    if (!raw) {
        out = NULL;
        return false;
    }
    memcpy(&out, &raw, sizeof(out));
    return true;
}
#endif

}  // namespace

BmwFrameworkApi::BmwFrameworkApi()
    : parcel_ctor_bool(NULL),
      parcel_dtor(NULL),
      parcel_read_bool(NULL),
      bstr_ctor_cstr(NULL),
      bstr_dtor(NULL),
      text_id_ctor(NULL),
      image_id_ctor(NULL),
      plugin_app_ctor(NULL),
      add_action_handler(NULL),
      add_state_handler(NULL),
      trigger_event(NULL),
      trigger_event_parcel(NULL),
      post_runnable(NULL),
      update_model_text(NULL),
      update_model_image(NULL),
      update_model_bool(NULL),
      set_property(NULL),
      cds_add_handler(NULL),
      on_init(NULL),
      on_finalize(NULL),
      runnable_vtable(NULL) {}

bool BmwFrameworkApi::isComplete() const {
    return parcel_ctor_bool != NULL &&
           parcel_dtor != NULL &&
           parcel_read_bool != NULL &&
           bstr_ctor_cstr != NULL &&
           bstr_dtor != NULL &&
           text_id_ctor != NULL &&
           image_id_ctor != NULL &&
           plugin_app_ctor != NULL &&
           add_action_handler != NULL &&
           add_state_handler != NULL &&
           trigger_event != NULL &&
           trigger_event_parcel != NULL &&
           post_runnable != NULL &&
           update_model_text != NULL &&
           update_model_image != NULL &&
           update_model_bool != NULL &&
           set_property != NULL &&
           cds_add_handler != NULL &&
           on_init != NULL &&
           on_finalize != NULL;
}

bool BmwFrameworkApi::resolveFromDefault() {
    try {
#ifndef _WIN32
        resolveDefaultSym("_ZN3bmw6ParcelC1Eb", parcel_ctor_bool);
        resolveDefaultSym("_ZN3bmw6ParcelD1Ev", parcel_dtor);
        resolveDefaultSym("_ZNK3bmw6Parcel8readBoolERb", parcel_read_bool);
        resolveDefaultSym("_ZN3bmw11BasicStringIcEC1EPKc", bstr_ctor_cstr);
        resolveDefaultSym("_ZN3bmw11BasicStringIcED1Ev", bstr_dtor);
        resolveDefaultSym("_ZN3bmw6TextIDC1Ej", text_id_ctor);
        resolveDefaultSym("_ZN3bmw7ImageIDC1Ej", image_id_ctor);
        resolveDefaultSym(
            "_ZN3bmw9PluginAppC1ERNS_11IDispatcherENS_11BasicStringIcEEjjNS_20RHMIInterfaceVersionERKNS_6BundleES8_",
            plugin_app_ctor);
        resolveDefaultSym(
            "_ZN3bmw9PluginApp10addHandlerEjRKNS_8DelegateIbRKNS_6ParcelEvvvEE",
            add_action_handler);
        resolveDefaultSym(
            "_ZN3bmw9PluginApp10addHandlerEjjRKNS_8DelegateIbRKNS_6ParcelEvvvEE",
            add_state_handler);
        resolveDefaultSym("_ZN3bmw9PluginApp12triggerEventEj", trigger_event);
        resolveDefaultSym("_ZN3bmw9PluginApp12triggerEventEjRKNS_6ParcelE", trigger_event_parcel);
        resolveDefaultSym("_ZN3bmw9PluginApp4postEPNS_8RunnableEj", post_runnable);
        resolveDefaultSym("_ZN3bmw9PluginApp11updateModelEjRKNS_6TextIDE", update_model_text);
        resolveDefaultSym("_ZN3bmw9PluginApp11updateModelEjRKNS_7ImageIDE", update_model_image);
        resolveDefaultSym("_ZN3bmw9PluginApp11updateModelEjb", update_model_bool);
        resolveDefaultSym("_ZN3bmw9PluginApp11setPropertyEjjRKNS_6ParcelE", set_property);
        resolveDefaultSym(
            "_ZN3bmw9PluginApp33cdsAddPropertyChangedEventHandlerERNS_11BasicStringIcEEjRKNS_8DelegateIbRKNS1_ItEEvvvEE",
            cds_add_handler);
        resolveDefaultSym("_ZN3bmw9PluginApp6onInitEv", on_init);
        resolveDefaultSym("_ZN3bmw9PluginApp10onFinalizeEv", on_finalize);
        runnable_vtable = reinterpret_cast<void**>(dlsym(RTLD_DEFAULT, "_ZTVN3bmw8RunnableE"));
        return isComplete();
#else
        return false;
#endif
    } catch (...) {
        return false;
    }
}

bool isAppDisabledInDir(const char* data_dir) {
    try {
        if (!data_dir || !data_dir[0]) {
            return false;
        }
        const std::string path = std::string(data_dir) + "/app.disable";
        return pathExists(path);
    } catch (...) {
        return false;
    }
}

bool crashGuardAllowsInDirWithBoot(const char* data_dir, long now_sec, const char* boot_id) {
    try {
        if (!data_dir || !data_dir[0]) {
            return true;
        }
        const std::string path = std::string(data_dir) + "/app-guard";
        return guardTurnFile(path, now_sec, kCrashGuardWindowSec, kCrashGuardMax,
                             boot_id != NULL ? boot_id : currentBootId());
    } catch (...) {
        return false;
    }
}

bool crashGuardAllowsInDir(const char* data_dir, long now_sec) {
    return crashGuardAllowsInDirWithBoot(data_dir, now_sec, NULL);
}

void markGuardsLivedInDir(const char* data_dir,
                          long init_sec,
                          long autostart_sec,
                          long now_sec,
                          bool& load_lived,
                          bool& autostart_lived,
                          const char* boot_id) {
    try {
        if (!data_dir || !data_dir[0]) {
            return;
        }
        const char* boot = (boot_id != NULL) ? boot_id : currentBootId();
        if (!load_lived && init_sec > 0 && now_sec - init_sec >= kLoadLivedAfterSec) {
            load_lived = true;
            markGuardFileLived(std::string(data_dir) + "/app-guard", boot);
        }
        if (!autostart_lived && autostart_sec > 0 &&
            now_sec - autostart_sec >= kAutostartLivedAfterSec) {
            autostart_lived = true;
            markGuardFileLived(std::string(data_dir) + "/bootguard", boot);
        }
    } catch (...) {
    }
}

void resetGuardsWhenStableInDir(const char* data_dir,
                                long init_sec,
                                long now_sec,
                                bool& stable_marked) {
    try {
        if (!data_dir || !data_dir[0] || stable_marked || init_sec <= 0) {
            return;
        }
        if (now_sec - init_sec >= kStableAfterSec) {
            stable_marked = true;
            removeFile(std::string(data_dir) + "/app-guard");
            removeFile(std::string(data_dir) + "/bootguard");
        }
    } catch (...) {
    }
}

bool bootGuardAllowsInDirWithBoot(const char* data_dir, long now_sec, const char* boot_id) {
    try {
        if (!data_dir || !data_dir[0]) {
            return true;
        }
        const std::string path = std::string(data_dir) + "/bootguard";
        return guardTurnFile(path, now_sec, kBootGuardWindowSec, kBootGuardMax,
                             boot_id != NULL ? boot_id : currentBootId());
    } catch (...) {
        return false;
    }
}

bool bootGuardAllowsInDir(const char* data_dir, long now_sec) {
    return bootGuardAllowsInDirWithBoot(data_dir, now_sec, NULL);
}

}  // namespace platform
}  // namespace carplay
