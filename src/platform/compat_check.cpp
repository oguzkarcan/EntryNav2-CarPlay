// Dry-run vehicle compatibility self-check (`carplayd --compat` / `--self-check`).
//
// Derived from EntryNav2-Android-Auto 0.13.0-rc.6 tools/aa_supervisor.cpp
// (PolyForm Noncommercial License 1.0.0) for the `@ok|@info|@warn|@block|<check>|detail`
// output contract, ALPS/USB mode downgrading, and `bmw::PluginApp` vtable ABI check.

#include "carplay/platform/compat_check.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

#include <sstream>

#include "carplay/platform/elf_symbols.hpp"
#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/evo_ilm.hpp"
#include "carplay/platform/evo_wlan.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/lockdown_openssl.hpp"
#include "carplay/platform/safe_mode.hpp"
#include "carplay/platform/usb_config_hold.hpp"
#include "carplay/platform/usb_host.hpp"
#include "carplay/platform/vmost_client.hpp"
#include "carplay/platform/wired_firewall.hpp"

namespace carplay {
namespace platform {

namespace {

static const uint32_t kExpectedPluginAppVtableBytes = 172U;

// As in scripts/deploy/entry-carplay.service.
static const char kServiceLibraryPath[] = "/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib";

static const char* const kLibAsoundSonames[] = {"libasound.so.2"};
static const char* const kLibAsoundSyms[] = {
    "snd_pcm_open",
    "snd_pcm_set_params",
    "snd_pcm_writei",
    "snd_pcm_readi",
    "snd_pcm_recover",
    "snd_pcm_prepare",
    "snd_pcm_drop",
    "snd_pcm_drain",
    "snd_pcm_close",
    "snd_strerror"
};

static const char* const kLibXsvideoSonames[] = {"libxsvideo.so.4"};
static const char* const kLibXsvideoSyms[] = {
    "xsv_open",
    "xsv_close",
    "xsv_configure_stream",
    "xsv_set_output_dimension",
    "xsv_set_input_viewport",
    "xsv_decode_video_frame",
    "xsv_start",
    "xsv_stop",
    "xsv_pause",
    "xsv_update",
    "xsv_enable_frame_events",
    "xsv_disable_frame_events",
    "xsv_receive_event",
    "xsv_get_event_queue_fd"
};

static const char* const kLibDrmSonames[] = {"libdrm.so.2"};
static const char* const kLibDrmSyms[] = {
    "drmOpen",
    "drmClose"
};

static const char* const kLibDrmOmapSonames[] = {"libdrm_omap.so.1"};
static const char* const kLibDrmOmapSyms[] = {
    "omap_device_new",
    "omap_device_del",
    "omap_bo_new",
    "omap_bo_del",
    "omap_bo_dmabuf",
    "omap_bo_map"
};

static const char* const kLibVmostSonames[] = {"libvmostclient.so.1"};
static const char* const kLibVmostSyms[] = {
    "vmostConnect",
    "vmostFblockShadowRegister",
    "vmostFblockShadowDeregister",
    "vmostFileDescriptorGet",
    "vmostProcessMessages",
    "vmostDisconnect",
    "vmostMostMsgSend"
};

static const char* const kLibDnsSdSonames[] = {"libdns_sd.so.0", "libdns_sd.so.1", "libdns_sd.so"};
static const char* const kLibDnsSdReqSyms[] = {
    "DNSServiceRegister",
    "DNSServiceRefSockFD",
    "DNSServiceProcessResult",
    "DNSServiceRefDeallocate"
};
static const char* const kLibDnsSdOptSyms[] = {"DNSServiceUpdateRecord"};

static const char* const kLibBluetoothSonames[] = {"libbluetooth.so.3", "libbluetooth.so"};

static const char* const kLibWaylandClientSonames[] = {"libwayland-client.so.0"};
static const char* const kLibWaylandClientSyms[] = {
    "wl_display_connect",
    "wl_display_disconnect",
    "wl_display_roundtrip",
    "wl_display_dispatch",
    "wl_display_flush",
    "wl_display_get_fd",
    "wl_proxy_marshal",
    "wl_proxy_marshal_constructor",
    "wl_proxy_add_listener",
    "wl_proxy_destroy",
    "wl_registry_interface",
    "wl_compositor_interface",
    "wl_surface_interface",
    "wl_shm_interface",
    "wl_shm_pool_interface",
    "wl_buffer_interface"
};

static const char* const kLibIviApplicationSonames[] = {"libivi-application.so.0"};
static const char* const kLibIviApplicationSyms[] = {
    "ivi_application_interface",
    "ivi_surface_interface"
};

static const char* const kLibDbusSonames[] = {"libdbus-1.so.3", "libdbus-1.so"};
static const char* const kLibDbusSyms[] = {
    "dbus_threads_init_default",
    "dbus_error_init",
    "dbus_error_is_set",
    "dbus_error_free",
    "dbus_bus_get_private",
    "dbus_bus_add_match",
    "dbus_connection_set_exit_on_disconnect",
    "dbus_connection_close",
    "dbus_connection_unref",
    "dbus_connection_add_filter",
    "dbus_connection_remove_filter",
    "dbus_connection_send",
    "dbus_connection_send_with_reply_and_block",
    "dbus_connection_read_write_dispatch",
    "dbus_message_new_method_call",
    "dbus_message_unref",
    "dbus_message_set_no_reply",
    "dbus_message_get_type",
    "dbus_message_get_member",
    "dbus_message_get_interface",
    "dbus_message_get_signature",
    "dbus_message_has_interface",
    "dbus_message_has_path",
    "dbus_message_has_sender",
    "dbus_message_has_signature",
    "dbus_message_is_signal",
    "dbus_message_iter_init",
    "dbus_message_iter_next",
    "dbus_message_iter_get_arg_type",
    "dbus_message_iter_get_element_type",
    "dbus_message_iter_get_basic",
    "dbus_message_iter_recurse",
    "dbus_message_iter_get_fixed_array",
    "dbus_message_iter_init_append",
    "dbus_message_iter_append_basic",
    "dbus_message_iter_open_container",
    "dbus_message_iter_close_container",
    "dbus_message_iter_abandon_container",
    "dbus_message_iter_append_fixed_array",
    "dbus_validate_path"
};

static const char* const kHmiFrameworkReqSyms[] = {
    "_ZN3bmw6ParcelC1Eb",
    "_ZN3bmw6ParcelD1Ev",
    "_ZNK3bmw6Parcel8readBoolERb",
    "_ZN3bmw11BasicStringIcEC1EPKc",
    "_ZN3bmw11BasicStringIcED1Ev",
    "_ZN3bmw6TextIDC1Ej",
    "_ZN3bmw7ImageIDC1Ej",
    "_ZN3bmw9PluginAppC1ERNS_11IDispatcherENS_11BasicStringIcEEjjNS_20RHMIInterfaceVersionERKNS_6BundleES8_",
    "_ZN3bmw9PluginApp10addHandlerEjRKNS_8DelegateIbRKNS_6ParcelEvvvEE",
    "_ZN3bmw9PluginApp10addHandlerEjjRKNS_8DelegateIbRKNS_6ParcelEvvvEE",
    "_ZN3bmw9PluginApp12triggerEventEj",
    "_ZN3bmw9PluginApp12triggerEventEjRKNS_6ParcelE",
    "_ZN3bmw9PluginApp4postEPNS_8RunnableEj",
    "_ZN3bmw9PluginApp11updateModelEjRKNS_6TextIDE",
    "_ZN3bmw9PluginApp11updateModelEjRKNS_7ImageIDE",
    "_ZN3bmw9PluginApp11updateModelEjb",
    "_ZN3bmw9PluginApp11setPropertyEjjRKNS_6ParcelE",
    "_ZN3bmw9PluginApp33cdsAddPropertyChangedEventHandlerERNS_11BasicStringIcEEjRKNS_8DelegateIbRKNS1_ItEEvvvEE",
    "_ZN3bmw9PluginApp6onInitEv",
    "_ZN3bmw9PluginApp10onFinalizeEv"
};

#define ARRAY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))

static const CompatLibGroupSpec kRuntimeLibGroups[] = {
    {"libasound", true, kLibAsoundSonames, ARRAY_LEN(kLibAsoundSonames),
     kLibAsoundSyms, ARRAY_LEN(kLibAsoundSyms), NULL, 0U},
    {"libxsvideo", true, kLibXsvideoSonames, ARRAY_LEN(kLibXsvideoSonames),
     kLibXsvideoSyms, ARRAY_LEN(kLibXsvideoSyms), NULL, 0U},
    {"libdrm", true, kLibDrmSonames, ARRAY_LEN(kLibDrmSonames),
     kLibDrmSyms, ARRAY_LEN(kLibDrmSyms), NULL, 0U},
    {"libdrm_omap", true, kLibDrmOmapSonames, ARRAY_LEN(kLibDrmOmapSonames),
     kLibDrmOmapSyms, ARRAY_LEN(kLibDrmOmapSyms), NULL, 0U},
    {"libvmostclient", true, kLibVmostSonames, ARRAY_LEN(kLibVmostSonames),
     kLibVmostSyms, ARRAY_LEN(kLibVmostSyms), NULL, 0U},
    {"libdns_sd", true, kLibDnsSdSonames, ARRAY_LEN(kLibDnsSdSonames),
     kLibDnsSdReqSyms, ARRAY_LEN(kLibDnsSdReqSyms),
     kLibDnsSdOptSyms, ARRAY_LEN(kLibDnsSdOptSyms)},
    {"libdbus", true, kLibDbusSonames, ARRAY_LEN(kLibDbusSonames),
     kLibDbusSyms, ARRAY_LEN(kLibDbusSyms), NULL, 0U},
    {"libbluetooth", false, kLibBluetoothSonames, ARRAY_LEN(kLibBluetoothSonames),
     NULL, 0U, NULL, 0U},
    {"libwayland_client", false, kLibWaylandClientSonames, ARRAY_LEN(kLibWaylandClientSonames),
     kLibWaylandClientSyms, ARRAY_LEN(kLibWaylandClientSyms), NULL, 0U},
    {"libivi_application", false, kLibIviApplicationSonames, ARRAY_LEN(kLibIviApplicationSonames),
     kLibIviApplicationSyms, ARRAY_LEN(kLibIviApplicationSyms), NULL, 0U}
};

CompatLineLevel mapAlpsCompatLevel(CompatStatusLevel lvl) {
    switch (lvl) {
        case kCompatPass: return kCompatLineOk;
        case kCompatInfo: return kCompatLineInfo;
        case kCompatWarn: return kCompatLineWarn;
        case kCompatFail: return kCompatLineBlock;
    }
    return kCompatLineBlock;
}

std::string parentDirOf(const std::string& path) {
    const size_t pos = path.find_last_of('/');
    if (pos == std::string::npos) {
        return ".";
    }
    if (pos == 0U) {
        return "/";
    }
    return path.substr(0, pos);
}

int readUsbFlagFile(const std::string& path, std::string& port_out) {
    port_out.clear();
    std::vector<uint8_t> raw;
    const FileReadResult rr = readFileBounded(path, 256U, raw);
    if (rr == kFileMissing) {
        return 0;
    }
    if (rr != kFileReadOk) {
        return -1;
    }
    std::string val(raw.empty() ? std::string()
                                : std::string(reinterpret_cast<const char*>(&raw[0]), raw.size()));
    while (!val.empty() && (val[val.size() - 1U] == '\n' || val[val.size() - 1U] == '\r' ||
                            val[val.size() - 1U] == ' ' || val[val.size() - 1U] == '\t')) {
        val.erase(val.size() - 1U);
    }
    size_t b = 0U;
    while (b < val.size() && (val[b] == ' ' || val[b] == '\t')) {
        ++b;
    }
    val = val.substr(b);
    if (val.empty()) {
        return 1;
    }
    if (!isValidUsbPortName(val)) {
        return -1;
    }
    port_out = val;
    return 1;
}

#ifndef _WIN32
void sleepMsCompat(int64_t ms) {
    if (ms <= 0) {
        return;
    }
    struct timespec req;
    req.tv_sec = static_cast<time_t>(ms / 1000LL);
    req.tv_nsec = static_cast<long>((ms % 1000LL) * 1000000LL);
    while (::nanosleep(&req, &req) < 0 && errno == EINTR) {
    }
}

/// The all-digit entries of `dir`: processes in /proc, threads in /proc/<pid>/task.
void numberedEntries(const std::string& dir, std::vector<std::string>& out) {
    DIR* d = ::opendir(dir.c_str());
    if (d == NULL) {
        return;
    }
    struct dirent* ent = NULL;
    while ((ent = ::readdir(d)) != NULL) {
        if (ent->d_name[0] >= '0' && ent->d_name[0] <= '9') {
            out.push_back(ent->d_name);
        }
    }
    ::closedir(d);
}

/// The name in `<dir>/comm`, or "" when it cannot be read.
std::string readComm(const std::string& dir) {
    std::vector<uint8_t> raw;
    if (readFileBounded(joinPath(dir, "comm"), 128U, raw) != kFileReadOk || raw.empty()) {
        return std::string();
    }
    std::string comm(reinterpret_cast<const char*>(&raw[0]), raw.size());
    while (!comm.empty() && (comm[comm.size() - 1U] == '\n' || comm[comm.size() - 1U] == '\r')) {
        comm.erase(comm.size() - 1U);
    }
    return comm;
}

bool processNameRunning(const char* name) {
    std::vector<std::string> pids;
    numberedEntries("/proc", pids);
    for (size_t i = 0; i < pids.size(); ++i) {
        if (readComm(joinPath("/proc", pids[i])) == name) {
            return true;
        }
    }
    return false;
}
#endif

}  // namespace

const char* compatLineLevelTag(CompatLineLevel level) {
    switch (level) {
        case kCompatLineOk: return "@ok";
        case kCompatLineInfo: return "@info";
        case kCompatLineWarn: return "@warn";
        case kCompatLineBlock: return "@block";
    }
    return "@block";
}

std::string CompatLine::format() const {
    return std::string(compatLineLevelTag(level)) + "|" + check + "|" + detail;
}

void CompatReport::add(CompatLineLevel level, const std::string& check, const std::string& detail) {
    lines.push_back(CompatLine(level, check, detail));
}

bool CompatReport::hasBlockingFailure() const {
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].level == kCompatLineBlock) {
            return true;
        }
    }
    return false;
}

int CompatReport::exitCode() const {
    return hasBlockingFailure() ? 1 : 0;
}

std::string CompatReport::format() const {
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        out += lines[i].format();
        out += "\n";
    }
    return out;
}

const CompatLibGroupSpec* compatRuntimeLibGroups(size_t& count_out) {
    count_out = ARRAY_LEN(kRuntimeLibGroups);
    return kRuntimeLibGroups;
}

// ------------------------------------------------------------------------------------------------
// PosixCompatSystemOps
// ------------------------------------------------------------------------------------------------

#ifndef _WIN32
namespace {

const size_t kOpenErrorMax = 120U;    // for one path
const size_t kOpenErrorsMax = 1600U;  // for all of a library

/// Adds "path: why" of a dlopen() that failed. dlerror() mostly starts with the path itself.
void addOpenError(std::string& all, const std::string& path, const char* err) {
    std::string why = err != NULL ? err : "dlopen failed";
    if (why.compare(0U, path.size() + 2U, path + ": ") == 0) {
        why.erase(0U, path.size() + 2U);
    }
    if (why.size() > kOpenErrorMax) {
        why = why.substr(0U, kOpenErrorMax) + "...";
    }
    if (all.size() >= kOpenErrorsMax) {
        return;
    }
    if (!all.empty()) {
        all += "; ";
    }
    all += path + ": " + why;
    if (all.size() > kOpenErrorsMax) {
        all = all.substr(0U, kOpenErrorsMax) + "...";
    }
}

}  // namespace
#endif

bool PosixCompatSystemOps::openLibrary(const char* const* sonames,
                                       size_t soname_count,
                                       const std::vector<std::string>& extra_dirs,
                                       void*& handle_out,
                                       std::string& loaded_name_out,
                                       std::string& error_out) {
    handle_out = NULL;
    loaded_name_out.clear();
    error_out.clear();
#ifdef _WIN32
    (void)sonames;
    (void)soname_count;
    (void)extra_dirs;
    error_out = "dlopen unsupported on Windows";
    return false;
#else
    std::string errors;
    for (size_t i = 0; i < soname_count; ++i) {
        if (sonames[i] == NULL) {
            continue;
        }
        ::dlerror();
        void* h = ::dlopen(sonames[i], RTLD_NOW | RTLD_LOCAL);
        if (h != NULL) {
            handle_out = h;
            loaded_name_out = sonames[i];
            return true;
        }
        addOpenError(errors, sonames[i], ::dlerror());

        for (size_t d = 0; d < extra_dirs.size(); ++d) {
            if (extra_dirs[d].empty()) {
                continue;
            }
            const std::string full = joinPath(extra_dirs[d], sonames[i]);
            ::dlerror();
            h = ::dlopen(full.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (h != NULL) {
                handle_out = h;
                loaded_name_out = full;
                return true;
            }
            addOpenError(errors, full, ::dlerror());
        }
    }
    error_out = errors.empty() ? std::string("no candidate soname") : errors;
    return false;
#endif
}

bool PosixCompatSystemOps::resolveSymbol(void* handle, const char* symbol_name) {
#ifdef _WIN32
    (void)handle;
    (void)symbol_name;
    return false;
#else
    if (handle == NULL || symbol_name == NULL) {
        return false;
    }
    ::dlerror();
    void* sym = ::dlsym(handle, symbol_name);
    const char* err = ::dlerror();
    return sym != NULL && err == NULL;
#endif
}

void PosixCompatSystemOps::closeLibrary(void* handle) {
#ifndef _WIN32
    if (handle != NULL) {
        ::dlclose(handle);
    }
#else
    (void)handle;
#endif
}

bool PosixCompatSystemOps::readElfSymbolSize(const std::string& elf_path,
                                             const char* symbol_name,
                                             uint32_t& size_out,
                                             std::string& error_out) {
    size_out = 0U;
    ElfSymbols elf;
    if (!elf.loadFromFile(elf_path)) {
        error_out = std::string("cannot load ELF ") + elf_path;
        return false;
    }
    ElfSymbolInfo sym;
    if (!elf.findSymbol(symbol_name, sym)) {
        error_out = std::string("symbol ") + symbol_name + " absent in " + elf_path;
        return false;
    }
    size_out = sym.size;
    return true;
}

bool PosixCompatSystemOps::checkElfSymbols(const std::vector<std::string>& elf_paths,
                                           const char* const* symbols,
                                           size_t symbol_count,
                                           std::string& missing_out,
                                           std::string& error_out) {
    missing_out.clear();
    error_out.clear();
    std::vector<ElfSymbols> loaded(elf_paths.size());
    for (size_t i = 0; i < elf_paths.size(); ++i) {
        if (!loaded[i].loadFromFile(elf_paths[i])) {
            error_out = std::string("cannot load ELF ") + elf_paths[i];
            return false;
        }
    }
    for (size_t s = 0; s < symbol_count; ++s) {
        bool found = false;
        ElfSymbolInfo sym;
        for (size_t i = 0; i < loaded.size(); ++i) {
            if (loaded[i].findSymbol(symbols[s], sym)) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (!missing_out.empty()) {
                missing_out += " ";
            }
            missing_out += symbols[s];
        }
    }
    return true;
}

BtTransportCapability PosixCompatSystemOps::probeBtCapability() {
    return probeBtTransportCapability();
}

AlpsCompatReport PosixCompatSystemOps::probeAlpsCompat(const BtTransportCapability& cap,
                                                       bool usb_mode) {
    return probeAlpsSppCompat(cap, NULL, usb_mode);
}

bool PosixCompatSystemOps::queryApWland(std::string& detail_out,
                                        bool& active_out,
                                        bool& capable_out) {
    detail_out.clear();
    active_out = false;
    capable_out = false;
#ifdef _WIN32
    detail_out = "unsupported on Windows";
    return false;
#else
    const bool vmost = isVmostDaemonPresent();
    const bool wlan0 = pathExists("/sys/class/net/wlan0");
    const bool wlan1 = pathExists("/sys/class/net/wlan1");
    const bool hostapd_sock = pathExists("/var/run/hostapd/wlan0");
    const bool ap_conf = pathExists("/tmp/wland/ap.conf");
    const bool hostapd_bin = pathExists("/usr/sbin/hostapd");
    const bool wpa_lib = pathExists("/usr/local/lib/libwpa_client.so.1");

    active_out = hostapd_sock || ap_conf;
    capable_out = (vmost && wlan0) || active_out || (hostapd_bin && (wlan0 || wlan1));

    std::ostringstream oss;
    oss << "vmostd=" << (vmost ? "yes" : "no")
        << " wlan0=" << (wlan0 ? "yes" : "no")
        << " wlan1=" << (wlan1 ? "yes" : "no")
        << " hostapd_sock=" << (hostapd_sock ? "yes" : "no")
        << " ap_conf=" << (ap_conf ? "yes" : "no")
        << " hostapd_bin=" << (hostapd_bin ? "yes" : "no")
        << " libwpa_client=" << (wpa_lib ? "yes" : "no");
    detail_out = oss.str();
    return capable_out;
#endif
}

bool PosixCompatSystemOps::queryMdnsDaemon(std::string& detail_out) {
    detail_out.clear();
#ifdef _WIN32
    detail_out = "unsupported on Windows";
    return false;
#else
    const bool bin = pathExists("/usr/local/bin/mdnsd") || pathExists("/usr/sbin/mdnsd");
    const bool running = processNameRunning("mdnsd");
    detail_out = std::string("mdnsd_bin=") + (bin ? "yes" : "no") +
                 " running=" + (running ? "yes" : "no");
    return bin || running;
#endif
}

bool PosixCompatSystemOps::queryUsbfs(const std::string& usbfs_dir,
                                      std::string& detail_out,
                                      bool& accessible_out,
                                      bool& writable_out) {
    detail_out.clear();
    accessible_out = false;
    writable_out = false;
#ifdef _WIN32
    (void)usbfs_dir;
    detail_out = "usbfs unsupported on Windows";
    return false;
#else
    struct stat st;
    if (::stat(usbfs_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        detail_out = usbfs_dir + " missing or not a directory";
        return false;
    }
    if (::access(usbfs_dir.c_str(), R_OK | X_OK) != 0) {
        detail_out = usbfs_dir + " not readable (" + strerror(errno) + ")";
        return false;
    }
    accessible_out = true;

    unsigned bus_count = 0U;
    unsigned dev_count = 0U;
    unsigned rw_count = 0U;
    DIR* top = ::opendir(usbfs_dir.c_str());
    if (top != NULL) {
        struct dirent* b_ent = NULL;
        while ((b_ent = ::readdir(top)) != NULL) {
            if (b_ent->d_name[0] == '.') {
                continue;
            }
            const std::string bus_dir = joinPath(usbfs_dir, b_ent->d_name);
            struct stat bst;
            if (::stat(bus_dir.c_str(), &bst) != 0 || !S_ISDIR(bst.st_mode)) {
                continue;
            }
            ++bus_count;
            DIR* sub = ::opendir(bus_dir.c_str());
            if (sub == NULL) {
                continue;
            }
            struct dirent* d_ent = NULL;
            while ((d_ent = ::readdir(sub)) != NULL) {
                if (d_ent->d_name[0] == '.') {
                    continue;
                }
                const std::string dev_node = joinPath(bus_dir, d_ent->d_name);
                struct stat dst;
                if (::stat(dev_node.c_str(), &dst) == 0 && S_ISCHR(dst.st_mode)) {
                    ++dev_count;
                    if (::access(dev_node.c_str(), R_OK | W_OK) == 0) {
                        ++rw_count;
                    }
                }
            }
            ::closedir(sub);
        }
        ::closedir(top);
    }

    if (dev_count > 0U) {
        writable_out = (rw_count > 0U);
    } else {
        writable_out = (::geteuid() == 0) || (::access(usbfs_dir.c_str(), W_OK) == 0);
    }

    std::ostringstream oss;
    oss << usbfs_dir << " buses=" << bus_count << " nodes=" << dev_count
        << " rw_nodes=" << rw_count;
    detail_out = oss.str();
    return accessible_out && writable_out;
#endif
}

IdriveAppSystem idriveAppSystem(const std::string& proc_root) {
#ifndef _WIN32
    std::vector<std::string> pids;
    numberedEntries(proc_root, pids);
    for (size_t i = 0; i < pids.size(); ++i) {
        const std::string process = joinPath(proc_root, pids[i]);
        if (readComm(process) != "HmiMain3D") {
            continue;
        }
        const std::string tasks = joinPath(process, "task");
        std::vector<std::string> tids;
        numberedEntries(tasks, tids);
        for (size_t t = 0; t < tids.size(); ++t) {
            if (readComm(joinPath(tasks, tids[t])) == "tHMI_Remoting") {
                return kIdriveAppsOn;
            }
        }
        return tids.empty() ? kIdriveAppsUnknown : kIdriveAppsOff;
    }
#else
    (void)proc_root;
#endif
    return kIdriveAppsUnknown;
}

bool otherProcessRunning(const char* name, const std::string& proc_root) {
#ifndef _WIN32
    std::ostringstream self;
    self << ::getpid();
    std::vector<std::string> pids;
    numberedEntries(proc_root, pids);
    for (size_t i = 0; i < pids.size(); ++i) {
        if (pids[i] != self.str() && readComm(joinPath(proc_root, pids[i])) == name) {
            return true;
        }
    }
#else
    (void)name;
    (void)proc_root;
#endif
    return false;
}

IdriveAppSystem PosixCompatSystemOps::queryIdriveApps() { return idriveAppSystem(); }

bool PosixCompatSystemOps::isExecutableFile(const std::string& path) {
#ifdef _WIN32
    (void)path;
    return false;
#else
    return firewallPathIsExecutable(path);
#endif
}

bool PosixCompatSystemOps::readTextFile(const std::string& path, size_t max_bytes,
                                        std::string& out) {
    out.clear();
    std::vector<uint8_t> raw;
    if (readFileBounded(path, max_bytes, raw) != kFileReadOk) {
        return false;
    }
    out.assign(raw.begin(), raw.end());
    return true;
}

bool PosixCompatSystemOps::readFirewallRules(const std::string& binary, std::string& rules_out,
                                             std::string& error_out) {
    rules_out.clear();
    std::vector<std::string> args;
    args.push_back("-S");  // read-only listing
    CommandReport rep;
    if (runCommand(binary, args, rules_out, 2000, &rep)) {
        return true;
    }
    std::ostringstream err;
    err << binary << " -S failed (exit=" << rep.exit_code;
    if (rep.timed_out) {
        err << ", timeout";
    }
    if (rep.spawn_error != 0) {
        err << ", " << strerror(rep.spawn_error);
    }
    std::string text = rep.text;
    if (text.size() > 120U) {
        text.resize(120U);
    }
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\n' || text[i] == '\r') {
            text[i] = ' ';
        }
    }
    if (!text.empty()) {
        err << ": " << text;
    }
    err << ")";
    error_out = err.str();
    return false;
}

bool PosixCompatSystemOps::queryTap(const std::string& tun_path, std::string& detail_out) {
    detail_out.clear();
#ifdef _WIN32
    (void)tun_path;
    detail_out = "TAP unsupported on Windows";
    return false;
#else
    struct stat st;
    if (::stat(tun_path.c_str(), &st) != 0) {
        detail_out = tun_path + " missing (" + strerror(errno) + ")";
        return false;
    }
    if (!S_ISCHR(st.st_mode)) {
        detail_out = tun_path + " is not a character device";
        return false;
    }
    const int fd = ::open(tun_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        detail_out = tun_path + " open(O_RDWR) failed (" + strerror(errno) + ")";
        return false;
    }
    ::close(fd);
    detail_out = tun_path + " present and openable (IFF_TAP ready)";
    return true;
#endif
}

bool PosixCompatSystemOps::queryIlmScreen(const std::string& ilm_ctl_path,
                                          const std::string& compositor_conf_path,
                                          uint32_t& width_out,
                                          uint32_t& height_out,
                                          bool& top_first_out,
                                          std::string& detail_out) {
    width_out = 0U;
    height_out = 0U;
    top_first_out = false;
    detail_out.clear();
    EvoIlm ilm(ilm_ctl_path, compositor_conf_path);
    if (!ilm.screenSize(width_out, height_out) || width_out == 0U || height_out == 0U) {
        detail_out = "LayerManagerControl screen size unavailable";
        return false;
    }
    const bool have_order = ilm.renderOrderTopFirst(top_first_out);
    std::ostringstream oss;
    oss << width_out << "x" << height_out
        << " top_first=" << (have_order ? (top_first_out ? "1" : "0") : "unknown");
    detail_out = oss.str();
    return true;
}

bool PosixCompatSystemOps::checkWritableDir(const std::string& dir_path,
                                            std::string& detail_out) {
    detail_out.clear();
#ifdef _WIN32
    (void)dir_path;
    detail_out = "POSIX writable check skipped on Windows";
    return true;
#else
    if (dir_path.empty()) {
        detail_out = "empty path";
        return false;
    }
    struct stat st;
    if (::stat(dir_path.c_str(), &st) == 0) {
        if (!S_ISDIR(st.st_mode)) {
            detail_out = dir_path + " exists but is not a directory";
            return false;
        }
        char probe_name[64];
        snprintf(probe_name, sizeof(probe_name), ".compat_probe.%ld",
                 static_cast<long>(::getpid()));
        const std::string probe = joinPath(dir_path, probe_name);
        const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            detail_out = dir_path + " not writable (" + strerror(errno) + ")";
            return false;
        }
        ::close(fd);
        ::unlink(probe.c_str());
        detail_out = dir_path + " writable";
        return true;
    }

    const std::string parent = parentDirOf(dir_path);
    if (::stat(parent.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        detail_out = dir_path + " and parent " + parent + " do not exist";
        return false;
    }
    if (::access(parent.c_str(), W_OK | X_OK) != 0) {
        detail_out = parent + " not writable (" + strerror(errno) + ")";
        return false;
    }
    detail_out = dir_path + " not created yet; parent " + parent + " is writable";
    return true;
#endif
}

bool PosixCompatSystemOps::pathExists(const std::string& path) {
    return carplay::platform::pathExists(path);
}

bool PosixCompatSystemOps::queryI2cMfi(const MfiI2cConfig& mfi_cfg,
                                       bool probe_version_reg,
                                       std::string& detail_out,
                                       bool& accessible_out,
                                       bool& funcs_ok_out) {
    detail_out.clear();
    accessible_out = false;
    funcs_ok_out = false;
#ifdef _WIN32
    (void)mfi_cfg;
    (void)probe_version_reg;
    detail_out = "Linux i2c-dev unsupported on Windows";
    return false;
#else
    if (mfi_cfg.device_path.empty()) {
        detail_out = "empty I2C device path";
        return false;
    }
    struct stat st;
    if (::stat(mfi_cfg.device_path.c_str(), &st) != 0) {
        detail_out = mfi_cfg.device_path + " missing (" + strerror(errno) + ")";
        return false;
    }
    if (!S_ISCHR(st.st_mode)) {
        detail_out = mfi_cfg.device_path + " is not a character device";
        return false;
    }

    LinuxI2cBackend backend;
    std::string open_err;
    if (!backend.openDevice(mfi_cfg.device_path, &open_err)) {
        if (open_err.find("ioctl(I2C_FUNCS)") != std::string::npos) {
            accessible_out = true;
            funcs_ok_out = false;
        }
        detail_out = open_err;
        return false;
    }

    accessible_out = true;
    funcs_ok_out = true;

    if (!probe_version_reg) {
        std::ostringstream oss;
        oss << mfi_cfg.device_path << " accessible, I2C_FUNCS ok (I2C_RDWR="
            << (backend.supportsI2cRdwr() ? "yes" : "no")
            << "; bus read skipped, pass --compat-mfi-read to probe 0x00)";
        detail_out = oss.str();
        backend.closeDevice();
        return true;
    }

    std::vector<uint8_t> addrs;
    if (mfi_cfg.address7 != 0U) {
        addrs.push_back(mfi_cfg.address7);
    } else {
        addrs.push_back(mfi_reg::kCandidateAddrPrimary);
        addrs.push_back(mfi_reg::kCandidateAddrSecondary);
    }

    std::string last_fail;
    for (size_t i = 0; i < addrs.size(); ++i) {
        const uint8_t addr = addrs[i];
        for (int attempt = 0; attempt < 2; ++attempt) {
            const uint8_t reg = mfi_reg::kDeviceVersion;
            int sys_err = 0;
            const I2cStatus st_tx = backend.transfer(addr, &reg, 1U, NULL, 0U, &sys_err);
            if (st_tx == kI2cNack && attempt == 0) {
                sleepMsCompat(20);
                continue;
            }
            if (st_tx != kI2cOk) {
                char buf[64];
                snprintf(buf, sizeof(buf), "0x%02x select failed (status=%d errno=%d)",
                         static_cast<unsigned>(addr), static_cast<int>(st_tx), sys_err);
                last_fail = buf;
                break;
            }
            const int64_t gap_ms =
                (mfi_cfg.select_to_read_gap_ms > 0) ? mfi_cfg.select_to_read_gap_ms : 5;
            sleepMsCompat(gap_ms);
            uint8_t dev_ver = 0U;
            const I2cStatus st_rx = backend.transfer(addr, NULL, 0U, &dev_ver, 1U, &sys_err);
            if (st_rx == kI2cNack && attempt == 0) {
                sleepMsCompat(20);
                continue;
            }
            if (st_rx != kI2cOk) {
                char buf[64];
                snprintf(buf, sizeof(buf), "0x%02x read failed (status=%d errno=%d)",
                         static_cast<unsigned>(addr), static_cast<int>(st_rx), sys_err);
                last_fail = buf;
                break;
            }
            if (dev_ver == 0x00U || dev_ver == 0xffU) {
                char buf[64];
                snprintf(buf, sizeof(buf), "0x%02x invalid dev_ver=0x%02x",
                         static_cast<unsigned>(addr), static_cast<unsigned>(dev_ver));
                last_fail = buf;
                break;
            }
            char okbuf[160];
            snprintf(okbuf, sizeof(okbuf), "%s I2C_FUNCS ok, addr=0x%02x dev_ver=0x%02x",
                     mfi_cfg.device_path.c_str(),
                     static_cast<unsigned>(addr),
                     static_cast<unsigned>(dev_ver));
            detail_out = okbuf;
            backend.closeDevice();
            return true;
        }
    }

    backend.closeDevice();
    detail_out = mfi_cfg.device_path + " accessible, I2C_FUNCS ok, CP version read failed: " +
                 (last_fail.empty() ? std::string("no response") : last_fail);
    return false;
#endif
}

bool PosixCompatSystemOps::queryLockdownSsl(std::string& detail_out) {
    std::string err;
    if (!OpenSslLockdownApi::instance().ensureLoaded(&err)) {
        detail_out = err.empty() ? std::string("libcrypto/libssl unavailable") : err;
        return false;
    }
    detail_out = "libcrypto + libssl loaded via dlopen (RSA-2048/TLSv1.2 ready)";
    return true;
}

// ------------------------------------------------------------------------------------------------
// Main compatibility check orchestration
// ------------------------------------------------------------------------------------------------

CompatReport runCompatChecks(const CompatCheckConfig& config, CompatSystemOps* ops_in) {
    PosixCompatSystemOps default_ops;
    CompatSystemOps& ops = (ops_in != NULL) ? *ops_in : static_cast<CompatSystemOps&>(default_ops);
    CompatReport report;

    // 1. Config file & USB mode detection
    DaemonFileConfig file_cfg;
    std::string cfg_err;
    bool usb_mode = config.usb_mode;
    if (!config.config_file.empty()) {
        if (!loadDaemonConfigFile(config.config_file, file_cfg, cfg_err)) {
            report.add(kCompatLineBlock, "config", cfg_err);
        } else if (file_cfg.loaded_from_file) {
            std::ostringstream oss;
            oss << config.config_file
                << " (enabled=" << (file_cfg.enabled ? "1" : "0")
                << " wireless=" << (file_cfg.wireless ? "1" : "0")
                << " wired=" << (file_cfg.wired ? "1" : "0")
                << " detach_usbfs=" << (file_cfg.detach_usbfs_driver ? "1" : "0")
                << " usb_sysfs_cfg=" << (file_cfg.usb_sysfs_config_fallback ? "1" : "0")
                << " ddp_handoff=" << (file_cfg.ddp_handoff ? "1" : "0")
                << " usb_own_isolate=" << (file_cfg.usb_own_isolate ? "1" : "0")
                << " usb_own_return=" << usbOwnReturnName(file_cfg.usb_own_return)
                << " wired_current_ma=" << file_cfg.wired_available_current_ma
                << " fast_reattach=" << (file_cfg.wired_fast_reattach ? "1" : "0")
                << " wired_firewall=" << (file_cfg.wired_firewall ? "1" : "0")
                << " ncm_class_requests=" << (file_cfg.wired_ncm_class_requests ? "1" : "0")
                << " ncm_device_mac=" << (file_cfg.wired_ncm_device_mac ? "1" : "0")
                << " audio_output=" << (file_cfg.audio_over_bluetooth ? "bluetooth" : "carplay")
                << " vmost_audio_route=" << (file_cfg.vmost_audio_route ? "1" : "0")
                << " wireless_firewall=" << (file_cfg.wireless_firewall ? "1" : "0")
                << " wireless_firewall_ipv4=" << (file_cfg.wireless_firewall_ipv4 ? "1" : "0")
                << " ddp_lend_back=" << (file_cfg.ddp_lend_back ? "1" : "0")
                << " mfi_i2c="
                << (file_cfg.mfi_i2c_config.enabled ? file_cfg.mfi_i2c_config.device_path
                                                    : std::string("off"))
                << ")";
            report.add(kCompatLineOk, "config", oss.str());
            if (!usb_mode && file_cfg.wired && !file_cfg.wireless) {
                usb_mode = true;
            }
        } else {
            report.add(kCompatLineInfo, "config",
                       config.config_file + " absent (the iDrive menu chooses USB or wireless)");
        }
    }

    const std::string usb_flag_path = joinPath(config.data_dir, "usb");
    std::string usb_port_filter;
    const int usb_setting = readUsbFlagFile(usb_flag_path, usb_port_filter);
    if (usb_setting < 0) {
        report.add(kCompatLineBlock, "usb_file",
                   usb_flag_path + " contains an invalid USB port name");
    } else if (usb_setting == 1) {
        usb_mode = true;
        report.add(kCompatLineInfo, "usb_file",
                   usb_port_filter.empty() ? std::string("any removable USB port")
                                           : ("pinned port " + usb_port_filter));
    }

    // Kill switch awareness (informational/warn in --compat)
    const std::string ks_path = joinPath(config.data_dir, "killswitch");
    const std::string dis_path = joinPath(config.data_dir, "app.disable");
    if (ops.pathExists(ks_path)) {
        report.add(kCompatLineWarn, "killswitch", ks_path + " present (daemon startup inhibited)");
    } else if (ops.pathExists(dis_path)) {
        report.add(kCompatLineWarn, "killswitch", dis_path + " present (plugin/daemon disabled)");
    } else {
        report.add(kCompatLineOk, "killswitch", "inactive");
    }

    // 2. Runtime shared library loadability (dlopen + dlsym across sysroot_symbols.txt groups)
    const char* library_path = ::getenv("LD_LIBRARY_PATH");
    if (library_path == NULL || *library_path == '\0') {
        report.add(kCompatLineInfo, "library_path",
                   std::string("LD_LIBRARY_PATH is not set here; the service uses ") +
                       kServiceLibraryPath);
    }
    size_t group_count = 0U;
    const CompatLibGroupSpec* groups = compatRuntimeLibGroups(group_count);
    for (size_t i = 0; i < group_count; ++i) {
        const CompatLibGroupSpec& g = groups[i];
        void* handle = NULL;
        std::string loaded_name;
        std::string open_err;
        if (!ops.openLibrary(g.sonames, g.soname_count, config.extra_lib_dirs,
                             handle, loaded_name, open_err)) {
            report.add(g.required ? kCompatLineBlock : kCompatLineInfo,
                       g.name,
                       g.required ? open_err : (std::string("optional absent: ") + open_err));
            continue;
        }

        std::string missing_req;
        for (size_t s = 0; s < g.required_symbol_count; ++s) {
            if (!ops.resolveSymbol(handle, g.required_symbols[s])) {
                if (!missing_req.empty()) {
                    missing_req += " ";
                }
                missing_req += g.required_symbols[s];
            }
        }
        std::string missing_opt;
        for (size_t s = 0; s < g.optional_symbol_count; ++s) {
            if (!ops.resolveSymbol(handle, g.optional_symbols[s])) {
                if (!missing_opt.empty()) {
                    missing_opt += " ";
                }
                missing_opt += g.optional_symbols[s];
            }
        }
        ops.closeLibrary(handle);

        if (!missing_req.empty()) {
            report.add(g.required ? kCompatLineBlock : kCompatLineWarn,
                       g.name,
                       loaded_name + " missing symbol(s): " + missing_req);
        } else {
            std::ostringstream oss;
            oss << loaded_name << " (" << g.required_symbol_count << "/"
                << g.required_symbol_count << " symbols)";
            if (!missing_opt.empty()) {
                oss << "; optional missing: " << missing_opt;
                report.add(kCompatLineWarn, g.name, oss.str());
            } else {
                report.add(kCompatLineOk, g.name, oss.str());
            }
        }
    }

    // 3. HMI Framework ELF ABI check (`libAppFramework.A.so` + `libCoreFramework.A.so`)
    {
        const std::string app_fw = config.hmi_lib_dir + "/libAppFramework.A.so";
        const std::string core_fw = config.hmi_lib_dir + "/libCoreFramework.A.so";
        uint32_t vtable_size = 0U;
        std::string abi_err;
        if (!ops.readElfSymbolSize(app_fw, "_ZTVN3bmw9PluginAppE", vtable_size, abi_err)) {
            report.add(kCompatLineBlock, "hmi_abi",
                       abi_err.empty() ? (app_fw + " unreadable") : abi_err);
        } else if (vtable_size != kExpectedPluginAppVtableBytes) {
            std::ostringstream oss;
            oss << "bmw::PluginApp vtable size " << vtable_size
                << " (expected " << kExpectedPluginAppVtableBytes << ")";
            report.add(kCompatLineBlock, "hmi_abi", oss.str());
        } else {
            std::vector<std::string> fw_paths;
            fw_paths.push_back(app_fw);
            fw_paths.push_back(core_fw);
            std::string missing_fw;
            std::string fw_err;
            if (!ops.checkElfSymbols(fw_paths, kHmiFrameworkReqSyms,
                                     ARRAY_LEN(kHmiFrameworkReqSyms),
                                     missing_fw, fw_err)) {
                report.add(kCompatLineBlock, "hmi_abi", fw_err);
            } else if (!missing_fw.empty()) {
                report.add(kCompatLineBlock, "hmi_abi", "missing symbol(s): " + missing_fw);
            } else {
                std::ostringstream oss;
                oss << "bmw::PluginApp vtable=" << vtable_size << " B ("
                    << ARRAY_LEN(kHmiFrameworkReqSyms) << "/"
                    << ARRAY_LEN(kHmiFrameworkReqSyms) << " symbols)";
                report.add(kCompatLineOk, "hmi_abi", oss.str());
            }
        }
    }

    // 3b. Whether iDrive loads added apps. Never blocks: CarPlay itself runs without the menu.
    switch (ops.queryIdriveApps()) {
        case kIdriveAppsOn:
            report.add(kCompatLineOk, "idrive_apps", "iDrive's app system is on");
            break;
        case kIdriveAppsOff:
            report.add(kCompatLineWarn, "idrive_apps",
                       "iDrive's app system is off in this unit's coding: the CarPlay menu will "
                       "probably not appear in iDrive. CarPlay then starts by itself, for the "
                       "iPhone on the USB cable");
            break;
        default:
            report.add(kCompatLineInfo, "idrive_apps",
                       "not checked: iDrive is not running or cannot be read");
            break;
    }

    // 4. ALPS Bluetooth & SPP compatibility report
    std::string ap_detail;
    bool ap_active = false;
    bool ap_capable = false;
    {
        const BtTransportCapability bt_cap = ops.probeBtCapability();
        report.add(kCompatLineInfo, "bt_backend", formatBtTransportCapability(bt_cap));
        // Without its own Wi-Fi the unit runs CarPlay over USB only, where Bluetooth does not matter:
        // an unknown Bluetooth module must not stop the installation (#88).
        ops.queryApWland(ap_detail, ap_active, ap_capable);
        const AlpsCompatReport alps_rep =
            ops.probeAlpsCompat(bt_cap, usb_mode || (!ap_active && !ap_capable));
        // Bluetooth only matters for wireless CarPlay. Unless carplay.conf asks for that, a module we do
        // not know leaves the cable, and must not stop the installation (#122).
        const CompatCheckResult* const bt_results[] = {&alps_rep.alps, &alps_rep.uuid, &alps_rep.spp};
        const char* const bt_names[] = {"alps", "uuid", "spp"};
        for (size_t i = 0; i < 3U; ++i) {
            CompatLineLevel level = mapAlpsCompatLevel(bt_results[i]->level);
            std::string detail = bt_results[i]->detail;
            if (level == kCompatLineBlock && !file_cfg.wireless) {
                level = kCompatLineWarn;
                detail += "; no wireless CarPlay, choose \"USB cable instead of wireless\" in the menu";
            }
            report.add(level, bt_names[i], detail);
        }
    }

    // 5. AP / wland + mDNS availability
    {
        if (ap_active) {
            report.add(kCompatLineOk, "ap", ap_detail);
        } else if (ap_capable) {
            report.add(kCompatLineOk, "ap", ap_detail + " (hotspot idle/off until started)");
        } else {
            report.add(kCompatLineWarn, "ap",
                       ap_detail.empty() ? std::string("no wland/hostapd AP capability")
                                         : ap_detail);
        }

        std::string mdns_detail;
        if (ops.queryMdnsDaemon(mdns_detail)) {
            report.add(kCompatLineOk, "mdnsd", mdns_detail);
        } else {
            report.add(kCompatLineWarn, "mdnsd",
                       mdns_detail.empty() ? std::string("mdnsd not found") : mdns_detail);
        }
    }

    // 6. usbfs access
    {
        std::string usb_detail;
        bool accessible = false;
        bool writable = false;
        if (ops.queryUsbfs(config.usbfs_dir, usb_detail, accessible, writable)) {
            report.add(kCompatLineOk, "usbfs", usb_detail);
        } else if (accessible) {
            report.add(kCompatLineWarn, "usbfs", usb_detail + " (not writable)");
        } else {
            report.add(kCompatLineBlock, "usbfs", usb_detail);
        }
    }

    // 6b. Visit 6: BMW's 99-ipod.rules reverts the iPhone from configuration 6 to 2 unless our
    //     udev override rule is installed and carplayd may create its hold flag.
    {
        const bool wired_wanted = usb_mode || file_cfg.wired;
        const CompatLineLevel missing_level = wired_wanted ? kCompatLineWarn : kCompatLineInfo;
        const bool bmw_rule = ops.pathExists(config.bmw_ipod_rule_file);
        const bool our_rule = ops.pathExists(config.usbcfg_rule_file);
        if (!file_cfg.usb_cfg_hold) {
            report.add(bmw_rule ? missing_level : kCompatLineInfo, "udev_usbcfg",
                       "usb_cfg_hold=0 in carplay.conf: carplayd will not create " +
                           config.usbcfg_hold_file +
                           (bmw_rule ? std::string("; BMW ") + config.bmw_ipod_rule_file +
                                           " will revert USB configuration 6 -> 2"
                                     : std::string()));
        } else if (!bmw_rule) {
            report.add(kCompatLineInfo, "udev_usbcfg",
                       config.bmw_ipod_rule_file + " absent (no BMW configuration revert rule)" +
                           (our_rule ? "; override " + config.usbcfg_rule_file + " installed"
                                     : std::string()));
        } else if (our_rule) {
            report.add(kCompatLineOk, "udev_usbcfg",
                       config.usbcfg_rule_file + " installed (suppresses the " +
                           config.bmw_ipod_rule_file + " revert RUN while " +
                           config.usbcfg_hold_file + " exists)");
        } else {
            report.add(missing_level, "udev_usbcfg",
                       config.usbcfg_rule_file + " missing: BMW " + config.bmw_ipod_rule_file +
                           " will revert the iPhone from USB configuration 6 to 2 within ~50 ms "
                           "and wired CarPlay cannot start; reinstall with install.sh (it adds "
                           "the udev override rule) and reboot or run `udevadm control "
                           "--reload-rules`");
        }
        if (ops.pathExists(config.usbcfg_hold_file)) {
            report.add(kCompatLineInfo, "udev_usbcfg_hold",
                       config.usbcfg_hold_file +
                           " present (a wired session is active, or a stale flag from a crashed "
                           "carplayd; it is removed at the next carplayd start)");
        }
    }

    // 6b2. alpha.10 Path A: the same rule file must also carry the USB ownership rule (new Apple
    //      USB nodes 0600 root:root while the ownership flag exists), or DDPServer opens and
    //      claims the CarPlay-mode iPhone when DDPServer is left running (ddp_handoff=0).
    {
        const bool wired_wanted = usb_mode || file_cfg.wired;
        const CompatLineLevel missing_level = wired_wanted ? kCompatLineWarn : kCompatLineInfo;
        std::string rule;
        const bool readable = ops.readTextFile(config.usbcfg_rule_file, 16384U, rule);
        const bool has_own_rule = readable && rule.find(usb_own::kRuleMarker) != std::string::npos &&
                                  rule.find("MODE:=\"0600\"") != std::string::npos;
        if (!file_cfg.usb_own_isolate) {
            report.add(wired_wanted && !file_cfg.ddp_handoff ? kCompatLineWarn : kCompatLineInfo,
                       "usb_own",
                       std::string("usb_own_isolate=0 in carplay.conf: new Apple USB nodes keep "
                                   "BMW's permissions") +
                           (file_cfg.ddp_handoff
                                ? std::string(" (ddp_handoff=1 stops DDPServer instead)")
                                : std::string("; with ddp_handoff=0 DDPServer claims the iPhone "
                                              "and wired CarPlay fails (Visit 10 Test A/A2)")));
        } else if (has_own_rule) {
            report.add(kCompatLineOk, "usb_own",
                       config.usbcfg_rule_file + " has the ownership rule (Apple USB nodes "
                       "0600 root:root while " + config.usb_own_file + " exists; usb_own_return=" +
                           usbOwnReturnName(file_cfg.usb_own_return) + ")");
        } else if (!ops.pathExists(config.usbcfg_rule_file)) {
            report.add(missing_level, "usb_own",
                       config.usbcfg_rule_file + " missing: carplayd creates " +
                           config.usb_own_file + " but nothing makes the iPhone's node 0600; "
                           "install the alpha.10 rule and run `udevadm control --reload-rules`");
        } else if (!readable) {
            report.add(missing_level, "usb_own",
                       config.usbcfg_rule_file + " unreadable: cannot verify the " +
                           usb_own::kRuleMarker + " ownership rule");
        } else {
            report.add(missing_level, "usb_own",
                       config.usbcfg_rule_file + " has no " + usb_own::kRuleMarker +
                           " ownership rule (pre-alpha.10 file): install the alpha.10 rule and run "
                           "`udevadm control --reload-rules`, or DDPServer keeps claiming the "
                           "iPhone while ddp_handoff=0");
        }
        if (ops.pathExists(config.usb_own_file)) {
            report.add(kCompatLineInfo, "usb_own_flag",
                       config.usb_own_file +
                           " present (wired CarPlay owns the iPhone, or a stale flag from a crashed "
                           "carplayd; it is removed at the next carplayd start)");
        }
    }

    // 6c. Visit 7: HU_ENTRYNAV2 ip6tables policy is DROP (only `lo` accepted). Wired CarPlay over
    //     carplay0 (IPv6 link-local) needs carplayd's scoped ENTRYCARPLAY_IN/OUT ACCEPT hole.
    {
        const bool wired_wanted = usb_mode || file_cfg.wired;
        std::string bin;
        if (!file_cfg.wired_firewall_ip6tables.empty()) {
            if (ops.isExecutableFile(file_cfg.wired_firewall_ip6tables)) {
                bin = file_cfg.wired_firewall_ip6tables;
            }
        } else {
            for (size_t i = 0; i < config.ip6tables_candidates.size(); ++i) {
                if (ops.isExecutableFile(config.ip6tables_candidates[i])) {
                    bin = config.ip6tables_candidates[i];
                    break;
                }
            }
        }
        std::string policy;
        bool stale = false;
        std::string rules;
        std::string rules_err;
        const bool have_rules = !bin.empty() && ops.readFirewallRules(bin, rules, rules_err);
        if (have_rules) {
            std::string in_pol = "?";
            std::string out_pol = "?";
            std::istringstream lines(rules);
            std::string line;
            while (std::getline(lines, line)) {
                if (line.compare(0, 9, "-P INPUT ") == 0) {
                    in_pol = line.substr(9);
                } else if (line.compare(0, 10, "-P OUTPUT ") == 0) {
                    out_pol = line.substr(10);
                } else if (line == std::string("-N ") + wired_firewall::kChainIn ||
                           line == std::string("-N ") + wired_firewall::kChainOut) {
                    stale = true;
                }
            }
            policy = " policy INPUT=" + in_pol + " OUTPUT=" + out_pol;
        }
        const std::string stale_note =
            stale ? std::string("; ") + wired_firewall::kChainIn + "/" + wired_firewall::kChainOut +
                        " present (active wired session or stale; removed at the next carplayd "
                        "start / `carplayd --firewall-cleanup`)"
                  : std::string();
        if (!wired_wanted) {
            report.add(kCompatLineInfo, "firewall",
                       (bin.empty() ? std::string("ip6tables not found") : "ip6tables=" + bin) +
                           policy + " (wired=0: no ACCEPT hole needed)" + stale_note);
        } else if (!file_cfg.wired_firewall) {
            report.add(kCompatLineWarn, "firewall",
                       "wired_firewall=0 in carplay.conf:" +
                           (policy.empty() ? std::string(" the head unit's") : policy + ";") +
                           " ip6tables DROP policy blocks wired CarPlay on carplay0 (Visit 7)" +
                           stale_note);
        } else if (bin.empty()) {
            report.add(kCompatLineWarn, "firewall",
                       file_cfg.wired_firewall_ip6tables.empty()
                           ? std::string("ip6tables not found (/usr/sbin, /sbin, /usr/bin); "
                                         "carplayd cannot open the carplay0 ACCEPT hole and the "
                                         "head unit's DROP policy blocks wired CarPlay")
                           : "wired_firewall_ip6tables=" + file_cfg.wired_firewall_ip6tables +
                                 " is not executable");
        } else if (!have_rules) {
            report.add(kCompatLineWarn, "firewall",
                       "ip6tables=" + bin + " present but the read-only listing failed (" +
                           rules_err + "); carplayd needs root to open the carplay0 ACCEPT hole");
        } else {
            report.add(kCompatLineOk, "firewall",
                       "ip6tables=" + bin + policy + "; carplayd inserts " +
                           wired_firewall::kChainIn + "/" + wired_firewall::kChainOut +
                           " (-i/-o carplay0 ACCEPT) at INPUT/OUTPUT position 1 during wired "
                           "sessions" + stale_note);
        }
    }

    // 7. TAP (/dev/net/tun) availability
    {
        std::string tap_detail;
        if (ops.queryTap(config.tun_path, tap_detail)) {
            report.add(kCompatLineOk, "tap", tap_detail);
        } else {
            report.add(kCompatLineBlock, "tap", tap_detail);
        }
    }

    // 8. LayerManager display geometry
    if (config.check_ilm) {
        uint32_t w = 0U;
        uint32_t h = 0U;
        bool top_first = false;
        std::string ilm_detail;
        if (ops.queryIlmScreen(config.ilm_ctl_path, config.compositor_conf_path,
                               w, h, top_first, ilm_detail)) {
            if ((w == 800U && h == 480U) || (w == 1280U && h == 480U) ||
                (w == 1440U && h == 540U)) {
                report.add(kCompatLineOk, "video", ilm_detail);
            } else {
                report.add(kCompatLineWarn, "video",
                           ilm_detail + " (untested resolution on car)");
            }
        } else {
            report.add(kCompatLineWarn, "video", ilm_detail);
        }
    }

    // 9. Writable persistent data dir & runtime state dir
    {
        std::string data_detail;
        if (ops.checkWritableDir(config.data_dir, data_detail)) {
            report.add(kCompatLineOk, "data_dir", data_detail);
        } else {
            report.add(kCompatLineBlock, "data_dir", data_detail);
        }

        const std::string state_dir = parentDirOf(config.state_file);
        std::string state_detail;
        if (ops.checkWritableDir(state_dir, state_detail)) {
            report.add(kCompatLineOk, "state_dir", state_detail);
        } else {
            report.add(kCompatLineBlock, "state_dir", state_detail);
        }
    }

    // 10. MFi I2C coprocessor check (never performs bus transactions unless compat_mfi_read=true)
    {
        MfiI2cConfig mfi_cfg = config.mfi_i2c_config;
        if (!config.has_mfi_i2c_override && file_cfg.loaded_from_file) {
            mfi_cfg = file_cfg.mfi_i2c_config;
        }
        // carplayd uses the default coprocessor unless mfi_i2c is set: one of the two connections is
        // always on, wireless when neither carplay.conf nor the menu says USB.
        if (!mfi_cfg.enabled && !config.has_mfi_i2c_override && !file_cfg.mfi_i2c_set &&
            parseMfiI2cSpec(kDefaultMfiI2cSpec, mfi_cfg, NULL)) {
            report.add(kCompatLineInfo, "mfi_default",
                       std::string("mfi_i2c not set, carplayd uses ") + kDefaultMfiI2cSpec +
                           " (set mfi_i2c= empty to opt out)");
        }
        if (!mfi_cfg.enabled) {
            report.add(kCompatLineInfo, "mfi",
                       "disabled (CarPlay uses /dev/i2c-0:0x10 unless mfi_i2c= is set empty; "
                       "or set mfi_i2c=... / --mfi-i2c=DEV[:ADDR])");
        } else {
            std::string mfi_detail;
            bool mfi_accessible = false;
            bool mfi_funcs_ok = false;
            if (ops.queryI2cMfi(mfi_cfg, config.compat_mfi_read,
                                mfi_detail, mfi_accessible, mfi_funcs_ok)) {
                report.add(kCompatLineOk, "mfi", mfi_detail);
            } else if (mfi_accessible && mfi_funcs_ok) {
                report.add(kCompatLineWarn, "mfi", mfi_detail);
            } else {
                report.add(kCompatLineBlock, "mfi", mfi_detail);
            }
        }
    }

    // 11. OpenSSL dlopen availability for wired USBMUX/Lockdown TLS
    {
        std::string ssl_detail;
        if (ops.queryLockdownSsl(ssl_detail)) {
            report.add(kCompatLineOk, "lockdown_ssl", ssl_detail);
        } else {
            report.add(usb_mode ? kCompatLineBlock : kCompatLineWarn, "lockdown_ssl", ssl_detail);
        }
    }

    return report;
}

}  // namespace platform
}  // namespace carplay
