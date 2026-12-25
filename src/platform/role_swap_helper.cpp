// `carplayd --role-swap-helper`: owns the kernel side of a USB role swap (see role_swap.hpp).
//
// Same sequence as the probe that passed on the car (2026-12-15): reload g_ffs
// with one changed instruction so that FunctionFS accepts CDC class descriptors, ask the dongle to
// swap roles, put the dwc3 controller into device mode, bind the gadget. Everything is in RAM; a
// reboot restores the stock state.
//
// Two processes: the worker does the work and moves endpoint data, the supervisor undoes everything
// when the worker ends for any reason (carplayd closed the sockets or died, dongle gone, crash).

#include "carplay/byte_order.hpp"
#include "carplay/platform/role_swap.hpp"

#include <stdio.h>
#include <string.h>

namespace carplay {
namespace platform {
namespace role_swap {

namespace {

const size_t kPinnedKoSize = 33672U;
const uint64_t kPinnedKoFnv = 0xc30303e191e96133ULL;
const size_t kPinnedKoPatchOffset = 0x34U + 0x1c4U;
const uint32_t kKoWordOld = 0xea00001fU;
const uint32_t kKoWordNew = 0xea000024U;

uint64_t fnv1a64(const std::vector<uint8_t>& b) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < b.size(); ++i) {
        h = (h ^ b[i]) * 1099511628211ULL;
    }
    return h;
}

bool sectionRangeValid(size_t off, size_t sz, size_t total) {
    return off <= total && sz <= (total - off);
}

std::string elfStringAt(const std::vector<uint8_t>& b, size_t str_off, size_t str_sz,
                        uint32_t name_off) {
    if (name_off >= str_sz || !sectionRangeValid(str_off, str_sz, b.size())) {
        return std::string();
    }
    const size_t start = str_off + name_off;
    const size_t max_len = str_sz - name_off;
    const void* nul = memchr(&b[start], '\0', max_len);
    const size_t len = nul ? static_cast<size_t>(static_cast<const uint8_t*>(nul) - &b[start])
                           : max_len;
    return std::string(reinterpret_cast<const char*>(&b[start]), len);
}

}  // namespace

bool patchGffsModuleBuffer(std::vector<uint8_t>& b, std::string& error_out) {
    error_out.clear();
    if (b.size() == kPinnedKoSize && fnv1a64(b) == kPinnedKoFnv) {
        const uint32_t w = readU32Le(&b[kPinnedKoPatchOffset]);
        if (w != kKoWordOld) {
            char msg[80];
            snprintf(msg, sizeof(msg), "unexpected instruction %08x in pinned g_ffs", w);
            error_out = msg;
            return false;
        }
        memcpy(&b[kPinnedKoPatchOffset], &kKoWordNew, 4U);
        return true;
    }

    // Fallback for other 3.12.25-FR21.0 builds: parse ELF32 ARM ET_REL and locate the single
    // matching branch instruction inside ffs_do_descs() / .text.
    if (b.size() < 52U || b[0] != 0x7fU || b[1] != 'E' || b[2] != 'L' || b[3] != 'F' ||
        b[4] != 1U || b[5] != 1U) {
        error_out = "not a little-endian ELF32 module";
        return false;
    }
    const uint16_t e_type = readU16Le(&b[16]);
    const uint16_t e_machine = readU16Le(&b[18]);
    const uint32_t e_shoff = readU32Le(&b[32]);
    const uint16_t e_shentsize = readU16Le(&b[46]);
    const uint16_t e_shnum = readU16Le(&b[48]);
    const uint16_t e_shstrndx = readU16Le(&b[50]);
    if (e_type != 1U || e_machine != 40U || e_shentsize < 40U || e_shnum == 0U ||
        e_shnum > 4096U || e_shoff > b.size() ||
        (b.size() - e_shoff) / e_shentsize < e_shnum) {
        error_out = "invalid ELF32 ARM relocatable header";
        return false;
    }

    size_t shstr_off = 0U;
    size_t shstr_sz = 0U;
    if (e_shstrndx < e_shnum) {
        const size_t sh = static_cast<size_t>(e_shoff) +
                          static_cast<size_t>(e_shstrndx) * e_shentsize;
        shstr_off = readU32Le(&b[sh + 16U]);
        shstr_sz = readU32Le(&b[sh + 20U]);
    }

    int text_idx = -1;
    size_t text_off = 0U;
    size_t text_sz = 0U;
    for (uint16_t i = 0; i < e_shnum; ++i) {
        const size_t sh = static_cast<size_t>(e_shoff) + static_cast<size_t>(i) * e_shentsize;
        const uint32_t sh_name = readU32Le(&b[sh]);
        const uint32_t sh_type = readU32Le(&b[sh + 4U]);
        const uint32_t sh_flags = readU32Le(&b[sh + 8U]);
        const uint32_t off = readU32Le(&b[sh + 16U]);
        const uint32_t sz = readU32Le(&b[sh + 20U]);
        if (sh_type != 1U || (sh_flags & 0x6U) != 0x6U || !sectionRangeValid(off, sz, b.size())) {
            continue;
        }
        const std::string name = elfStringAt(b, shstr_off, shstr_sz, sh_name);
        if (name == ".text") {
            text_idx = static_cast<int>(i);
            text_off = off;
            text_sz = sz;
            break;
        }
        if (text_idx < 0 && name != ".init.text" && name != ".exit.text") {
            text_idx = static_cast<int>(i);
            text_off = off;
            text_sz = sz;
        }
    }
    if (text_idx < 0 || text_sz < 4U) {
        error_out = "no executable .text section in g_ffs.ko";
        return false;
    }

    size_t scan_start = text_off;
    size_t scan_end = text_off + text_sz;

    // Narrow to ffs_do_descs() when .symtab is present.
    for (uint16_t i = 0; i < e_shnum; ++i) {
        const size_t sh = static_cast<size_t>(e_shoff) + static_cast<size_t>(i) * e_shentsize;
        if (readU32Le(&b[sh + 4U]) != 2U) {  // SHT_SYMTAB
            continue;
        }
        const uint32_t sym_off = readU32Le(&b[sh + 16U]);
        const uint32_t sym_sz = readU32Le(&b[sh + 20U]);
        const uint32_t str_idx = readU32Le(&b[sh + 24U]);  // sh_link
        const uint32_t entsz = readU32Le(&b[sh + 36U]);
        if (entsz < 16U || str_idx >= e_shnum || !sectionRangeValid(sym_off, sym_sz, b.size())) {
            continue;
        }
        const size_t str_sh = static_cast<size_t>(e_shoff) + static_cast<size_t>(str_idx) * e_shentsize;
        const size_t str_off = readU32Le(&b[str_sh + 16U]);
        const size_t str_sz = readU32Le(&b[str_sh + 20U]);
        for (size_t s = 0; s + entsz <= sym_sz; s += entsz) {
            const size_t p = sym_off + s;
            const uint32_t st_name = readU32Le(&b[p]);
            const uint32_t st_value = readU32Le(&b[p + 4U]);
            const uint32_t st_size = readU32Le(&b[p + 8U]);
            const uint16_t st_shndx = readU16Le(&b[p + 14U]);
            if (static_cast<int>(st_shndx) == text_idx && st_size >= 4U &&
                sectionRangeValid(st_value, st_size, text_sz) &&
                elfStringAt(b, str_off, str_sz, st_name) == "ffs_do_descs") {
                scan_start = text_off + st_value;
                scan_end = scan_start + st_size;
                break;
            }
        }
        break;
    }

    size_t matches = 0U;
    size_t match_off = 0U;
    for (size_t off = scan_start; off + 4U <= scan_end; off += 4U) {
        if (readU32Le(&b[off]) == kKoWordOld) {
            ++matches;
            match_off = off;
        }
    }
    if (matches != 1U) {
        char msg[96];
        snprintf(msg, sizeof(msg), "expected 1 ffs_do_descs branch match in g_ffs.ko, found %u",
                 static_cast<unsigned>(matches));
        error_out = msg;
        return false;
    }

    memcpy(&b[match_off], &kKoWordNew, 4U);
    return true;
}

}  // namespace role_swap
}  // namespace platform
}  // namespace carplay

#ifdef __linux__

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "carplay/platform/file_util.hpp"

namespace carplay {
namespace platform {
namespace role_swap {

// ---- why g_ffs cannot be unloaded (read-only) ---------------------------------------------------

namespace {

const size_t kMaxUseLines = 8U;  // each of: mount namespaces, open files

std::string readProcFile(const std::string& path) {
    std::string out;
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    char b[4096];
    ssize_t n = 0;
    while (fd >= 0 && out.size() < 256U * 1024U && (n = read(fd, b, sizeof(b))) > 0) {
        out.append(b, static_cast<size_t>(n));
    }
    if (fd >= 0) {
        close(fd);
    }
    return out;
}

std::string firstLine(const std::string& text) { return text.substr(0U, text.find('\n')); }

std::string linkTarget(const std::string& path) {
    char b[512];
    const ssize_t n = readlink(path.c_str(), b, sizeof(b));
    return n > 0 ? std::string(b, static_cast<size_t>(n)) : std::string();
}

std::vector<std::string> entryNames(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = opendir(dir.c_str());
    if (d == NULL) {
        return out;
    }
    for (struct dirent* e = readdir(d); e != NULL; e = readdir(d)) {
        if (e->d_name[0] != '.') {
            out.push_back(e->d_name);
        }
    }
    closedir(d);
    return out;
}

bool isUnder(const std::string& path, const std::string& dir) {
    return path.compare(0U, dir.size(), dir) == 0 &&
           (path.size() == dir.size() || path[dir.size()] == '/' || path[dir.size()] == ' ');
}

/// Also "/ep0" and the like: what the kernel shows for a file on a mount that was detached.
bool isFfsPath(const std::string& path, const std::string& ffs_dir) {
    if (isUnder(path, ffs_dir)) {
        return true;
    }
    const size_t slash = path.rfind('/');
    return slash != std::string::npos && path.compare(slash, 3U, "/ep") == 0 &&
           path.size() > slash + 3U && path[slash + 3U] >= '0' && path[slash + 3U] <= '9';
}

/// FunctionFS mounts, and anything mounted below ffs_dir, of one /proc/<pid>/mountinfo.
std::string ffsMounts(const std::string& mountinfo, const std::string& ffs_dir) {
    std::string out;
    for (size_t pos = 0U; pos < mountinfo.size();) {
        size_t end = mountinfo.find('\n', pos);
        end = end == std::string::npos ? mountinfo.size() : end;
        const std::string line = mountinfo.substr(pos, end - pos);
        pos = end + 1U;
        char dev[24], dir[256], type[32];
        const size_t sep = line.find(" - ");
        if (sep == std::string::npos ||
            sscanf(line.c_str(), "%*s %*s %23s %*s %255s", dev, dir) != 2 ||
            sscanf(line.c_str() + sep, " - %31s", type) != 1 ||
            (strcmp(type, "functionfs") != 0 && !isUnder(dir, ffs_dir))) {
            continue;
        }
        out += std::string(out.empty() ? "" : ", ") + type + " " + dev + " on " + dir;
    }
    return out.empty() ? std::string("no functionfs") : out;
}

}  // namespace

std::string moduleUseCount(const std::string& proc_modules, const std::string& name) {
    const std::string text = "\n" + proc_modules;
    const size_t at = text.find("\n" + name + " ");
    char count[16];
    if (at == std::string::npos ||
        sscanf(text.c_str() + at + 1U, "%*s %*s %15s", count) != 1) {
        return "not loaded";
    }
    return count;
}

std::string summarizeErrnos(const std::vector<int>& results) {
    std::string out;
    unsigned runs = 0U;
    for (size_t i = 0U; i < results.size();) {
        size_t end = i;
        while (end < results.size() && results[end] == results[i]) {
            ++end;
        }
        if (++runs > 6U) {
            return out + ", ...";
        }
        char times[16];
        snprintf(times, sizeof(times), " x%u", static_cast<unsigned>(end - i));
        out += std::string(out.empty() ? "" : ", ") +
               (results[i] == 0 ? "ok" : strerror(results[i])) + times;
        i = end;
    }
    return out;
}

std::vector<std::string> describeGffsUse(const std::string& proc, const std::string& sys,
                                         const std::string& ffs_dir) {
    std::vector<std::string> out;
    std::string holders;
    const std::vector<std::string> mods = entryNames(sys + "/module/g_ffs/holders");
    for (size_t i = 0U; i < mods.size(); ++i) {
        holders += " " + mods[i];
    }
    const std::string udc = firstLine(readProcFile(sys + "/class/udc/48890000.usb/state"));
    out.push_back("g_ffs use count " + moduleUseCount(readProcFile(proc + "/modules"), "g_ffs") +
                  ", modules using it:" + (holders.empty() ? " none" : holders) +
                  ", USB device controller: " + (udc.empty() ? "unknown" : udc));

    // The module stays in use while its FunctionFS is mounted in any mount namespace.
    const std::string own_ns = linkTarget(proc + "/self/ns/mnt");
    out.push_back("own mount namespace " + own_ns + ": " +
                  ffsMounts(readProcFile(proc + "/self/mountinfo"), ffs_dir));
    std::vector<std::string> seen(1U, own_ns);
    std::vector<std::string> files;
    size_t other_ns = 0U;
    const std::vector<std::string> pids = entryNames(proc);
    for (size_t i = 0U; i < pids.size(); ++i) {
        if (pids[i][0] < '0' || pids[i][0] > '9') {
            continue;
        }
        const std::string base = proc + "/" + pids[i];
        const std::string who = "pid " + pids[i] + " " + firstLine(readProcFile(base + "/comm"));
        const std::string ns = linkTarget(base + "/ns/mnt");
        bool known = ns.empty();
        for (size_t k = 0U; k < seen.size() && !known; ++k) {
            known = seen[k] == ns;
        }
        if (!known) {
            seen.push_back(ns);
            const std::string mounts = ffsMounts(readProcFile(base + "/mountinfo"), ffs_dir);
            if (mounts != "no functionfs" && ++other_ns <= kMaxUseLines) {
                out.push_back("other mount namespace " + ns + " (" + who + "): " + mounts);
            }
        }
        std::vector<std::string> links = entryNames(base + "/fd");
        for (size_t k = 0U; k < links.size(); ++k) {
            links[k] = "fd/" + links[k];
        }
        links.push_back("cwd");
        links.push_back("root");
        for (size_t k = 0U; k < links.size(); ++k) {
            const std::string target = linkTarget(base + "/" + links[k]);
            if (isFfsPath(target, ffs_dir)) {
                files.push_back(who + ": " + links[k] + " -> " + target);
            }
        }
    }
    if (files.empty()) {
        out.push_back("no process has a file or directory of " + ffs_dir + " open");
    }
    for (size_t i = 0U; i < files.size() && i < kMaxUseLines; ++i) {
        out.push_back(files[i]);
    }
    return out;
}

}  // namespace role_swap

using namespace role_swap;

namespace {

const char* const kStockKo = "/lib/modules/3.12.25-FR21.0/kernel/drivers/usb/gadget/g_ffs.ko";
const char* const kPatchedKo = "/tmp/rswap_g_ffs.ko";
const char* const kStockFfsDir = "/dev/ffs-carlife";
#define DWC3_DEBUG "/sys/kernel/debug/48890000.usb/"

// Bound module reads to 256 KiB so any 3.12.25-FR21.0 g_ffs.ko build fits safely.
const size_t kMaxKoBytes = 256U * 1024U;

// khubd debounces the disconnect (>= 100 ms) and BMW's hub_release() then still touches the root
// hub; switching the controller to device mode removes that hub, so let khubd finish first.
const int kHubSettleMs = 300;
const int kReadyTimeoutMs = 10000;    // dongle has to configure the gadget within this time
const int kSuspendLostMs = 3000;      // bus idle this long = dongle unplugged
const int kTrialStableMs = 60000;     // after this the attempt no longer counts as risky
const int kKernelLogMs = 90000;       // kernel messages are logged (synchronously) this long
const size_t kMaxLogBytes = 512U * 1024U;

enum { kEpIapIn = 1, kEpIapOut, kEpNcmInt, kEpNcmIn, kEpNcmOut };

struct Shared {  // supervisor <-> worker
    volatile int module_changed;
    volatile int stock_module_was_loaded;
    volatile int mode_changed;
    volatile int ready;
};

Shared* g_shared = NULL;
int g_ctl = -1;
int g_iap = -1;
int g_ncm = -1;
int g_log_fd = -1;
const char* g_ffs_dir = kStockFfsDir;
struct timespec g_t0;
volatile sig_atomic_t g_stop = 0;
volatile int g_lost = 0;
volatile int g_enabled = 0;        // generation, 0 = not configured
volatile int g_setup_done = 0;     // dongle has sent SET_NTB_INPUT_SIZE
volatile int g_suspended = 0;
volatile uint32_t g_dongle_ntb_max = kMaxTransfer;
pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

int64_t elapsedMs() {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec - g_t0.tv_sec) * 1000 +
           (now.tv_nsec - g_t0.tv_nsec) / 1000000;
}

void sleepMs(int ms) { usleep(static_cast<useconds_t>(ms) * 1000U); }
void onSignal(int) { g_stop = 1; }

void sendControl(uint8_t type, const char* text) {
    char b[400];
    b[0] = static_cast<char>(type);
    const size_t n = strnlen(text, sizeof(b) - 1U);
    memcpy(b + 1, text, n);
    if (g_ctl >= 0) {
        (void)send(g_ctl, b, n + 1U, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
}

void writeLog(const char* text) {
    char line[1100];
    const int64_t ms = elapsedMs();
    int n = snprintf(line, sizeof(line), "[%5d.%03d] %s\n", static_cast<int>(ms / 1000),
                     static_cast<int>(ms % 1000), text);
    if (n >= static_cast<int>(sizeof(line))) {
        n = static_cast<int>(sizeof(line)) - 1;
        line[n - 1] = '\n';
    }
    pthread_mutex_lock(&g_log_lock);
    if (g_log_fd >= 0 && write(g_log_fd, line, static_cast<size_t>(n)) != n) {
        g_log_fd = -1;  // disk full or gone: keep working without the file
    }
    pthread_mutex_unlock(&g_log_lock);
}

void note(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char* fmt, ...) {
    char text[380];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    writeLog(text);
    sendControl(kMsgLog, text);
}

bool writeText(const char* path, const char* v) {
    const int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const ssize_t n = write(fd, v, strlen(v));
    close(fd);
    return n == static_cast<ssize_t>(strlen(v));
}

std::string readText(const std::string& path) {
    char b[256];
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::string();
    }
    const ssize_t n = read(fd, b, sizeof(b) - 1U);
    close(fd);
    if (n <= 0) {
        return std::string();
    }
    b[n] = '\0';
    b[strcspn(b, "\n")] = '\0';
    return std::string(b);
}

// ---- kernel module ------------------------------------------------------------------------------

bool writePatchedModule() {
    std::vector<uint8_t> b;
    if (readFileBounded(kStockKo, kMaxKoBytes, b) != kFileReadOk || b.empty()) {
        note("cannot read %s", kStockKo);
        return false;
    }
    std::string err;
    if (!patchGffsModuleBuffer(b, err)) {
        note("REFUSED: %s (%s)", kStockKo, err.c_str());
        return false;
    }
    if (!writeFileAtomic(kPatchedKo, &b[0], b.size())) {
        note("cannot write %s", kPatchedKo);
        return false;
    }
    return true;
}

bool insertModule(const char* path, const char* params) {
    std::vector<uint8_t> b;
    if (readFileBounded(path, kMaxKoBytes, b) != kFileReadOk || b.empty()) {
        note("cannot read %s", path);
        return false;
    }
    if (syscall(__NR_init_module, &b[0], static_cast<unsigned long>(b.size()), params) != 0) {
        note("init_module(%s): %s", path, strerror(errno));
        return false;
    }
    return true;
}

bool isModuleLoaded(const char* name) {
    return access((std::string("/sys/module/") + name).c_str(), F_OK) == 0;
}

bool runModprobeGffs() {
    const char* bins[] = {"/sbin/modprobe", "/usr/sbin/modprobe", "/bin/modprobe"};
    const char* bin = NULL;
    for (size_t i = 0; i < sizeof(bins) / sizeof(bins[0]); ++i) {
        if (access(bins[i], X_OK) == 0) {
            bin = bins[i];
            break;
        }
    }
    if (bin == NULL) {
        note("modprobe not found; cannot preload g_ffs dependencies");
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        note("fork(modprobe): %s", strerror(errno));
        return false;
    }
    if (pid == 0) {
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execl(bin, "modprobe", "g_ffs", static_cast<char*>(NULL));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            note("waitpid(modprobe): %s", strerror(errno));
            return false;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        note("modprobe g_ffs failed (status=%d)", status);
        return false;
    }
    return true;
}

// The car's udev rules mount/unmount /dev/ffs-carlife on module add/remove; unmount first because a
// mount holds a module reference.
bool removeModule() {
    const std::string before = moduleUseCount(readProcFile("/proc/modules"), "g_ffs");
    std::vector<int> umounts;
    int err = 0;
    for (int i = 0; i < 30; ++i) {
        umounts.push_back(umount(kStockFfsDir) == 0 ? 0 : errno);
        if (syscall(__NR_delete_module, "g_ffs", O_NONBLOCK) == 0 || errno == ENOENT) {
            note("g_ffs unloaded (use count before: %s; umount: %s)", before.c_str(),
                 summarizeErrnos(umounts).c_str());
            return true;
        }
        err = errno;
        sleepMs(100);
    }
    note("cannot unload g_ffs: %s", strerror(err));
    note("umount %s: %s; g_ffs use count before: %s", kStockFfsDir,
         summarizeErrnos(umounts).c_str(), before.c_str());
    const std::vector<std::string> use = describeGffsUse("/proc", "/sys", kStockFfsDir);
    for (size_t i = 0; i < use.size(); ++i) {
        note("%s", use[i].c_str());
    }
    return false;
}

void mountFfs() {
    mkdir(g_ffs_dir, 0755);
    mount("carlife", g_ffs_dir, "functionfs", 0, "mode=0770");  // fails if udev was faster
}

/// `udev_mounts`: the car had g_ffs loaded, so its udev rules normally mount FunctionFS. On
/// firmware that does not load g_ffs (201708081739) they did not: mount right away.
bool waitForEp0(bool udev_mounts) {
    const std::string ep0 = std::string(g_ffs_dir) + "/ep0";
    if (!udev_mounts) {
        mountFfs();
    }
    for (int i = 0; i < 40 && !g_stop; ++i) {
        if (access(ep0.c_str(), F_OK) == 0) {
            return true;
        }
        if (i == 20) {  // udev did not do it, or undid ours while handling the module unload
            mountFfs();
        }
        sleepMs(100);
    }
    return false;
}

// ---- dongle and controller ----------------------------------------------------------------------

struct UsbfsControl {
    uint8_t type, req;
    uint16_t value, index, length;
    uint32_t timeout;
    void* data;
};
#define RSWAP_USBFS_CONTROL _IOWR('U', 0, struct UsbfsControl)

/// The Apple device behind the OTG controller; no other port can swap roles.
bool findDongle(std::string& node, std::string& sysfs) {
    DIR* d = opendir("/sys/bus/usb/devices");
    if (d == NULL) {
        return false;
    }
    bool found = false;
    for (struct dirent* e = readdir(d); e != NULL && !found; e = readdir(d)) {
        if (e->d_name[0] == '.' || strchr(e->d_name, ':') != NULL) {
            continue;
        }
        const std::string base = std::string("/sys/bus/usb/devices/") + e->d_name;
        if (readText(base + "/idVendor") != "05ac") {
            continue;
        }
        char* real = realpath(base.c_str(), NULL);
        const bool on_otg = real != NULL && strstr(real, "/48890000.usb/") != NULL;
        free(real);
        if (!on_otg) {
            continue;
        }
        char p[64];
        snprintf(p, sizeof(p), "/dev/bus/usb/%03d/%03d", atoi(readText(base + "/busnum").c_str()),
                 atoi(readText(base + "/devnum").c_str()));
        node = p;
        sysfs = base;
        found = true;
    }
    closedir(d);
    return found;
}

/// After a failed mode change: without a UDC the kernel has no device-mode side on this port (host
/// only); with one, it ignored or undid the request.
void noteControllerState() {
    const std::string mode = readText(DWC3_DEBUG "mode");
    note("controller state: mode reads '%s', %s %s", mode.c_str(), kUdcNode,
         access(kUdcNode, F_OK) == 0 ? "exists" : "is missing");
}

bool setControllerMode(const char* want) {
    if (!writeText(DWC3_DEBUG "mode", want)) {
        const int err = errno;
        note("controller mode write '%s': %s", want, strerror(err));
        noteControllerState();
        return false;
    }
    for (int i = 0; i < 20; ++i) {
        sleepMs(50);
        if (readText(DWC3_DEBUG "mode").find(want) != std::string::npos) {
            return true;
        }
    }
    note("controller did not switch to %s", want);
    noteControllerState();
    return false;
}

bool swapRoles() {
    std::string node, sysfs;
    if (!findDongle(node, sysfs)) {
        note("no Apple device on the OTG port");
        return false;
    }
    if (readText(DWC3_DEBUG "mode").find("host") == std::string::npos) {
        note("controller is not in host mode");
        return false;
    }
    if (!writePatchedModule()) {
        return false;
    }
    const bool was_loaded = isModuleLoaded("g_ffs");
    g_shared->stock_module_was_loaded = was_loaded ? 1 : 0;
    if (!was_loaded) {
        // Preload g_ffs via modprobe so its modules.dep prerequisites (libcomposite, u_ether,
        // RNDIS) are in the kernel before we swap in the patched g_ffs.ko via init_module().
        (void)runModprobeGffs();
    }
    if (!removeModule()) {
        return false;
    }
    if (was_loaded) {
        g_shared->module_changed = 1;
    }
    if (!insertModule(kPatchedKo, "idVendor=0x1d6b idProduct=0x0105 iManufacturer=EntryNav2 iProduct=CarPlay")) {
        return false;
    }
    g_shared->module_changed = 1;
    if (!waitForEp0(was_loaded)) {
        note("FunctionFS did not mount");
        return false;
    }

    const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        note("open %s: %s", node.c_str(), strerror(errno));
        return false;
    }
    struct UsbfsControl c;
    memset(&c, 0, sizeof(c));
    c.type = 0x40;
    c.req = 0x51;
    c.value = 1;
    c.timeout = 1000;
    const int r = ioctl(fd, RSWAP_USBFS_CONTROL, &c);
    const int err = errno;
    close(fd);
    if (r < 0) {
        note("role swap request rejected: %s", strerror(err));
        return false;
    }
    int waited = 0;
    while (access(sysfs.c_str(), F_OK) == 0 && waited < 1500 && !g_stop) {
        sleepMs(10);
        waited += 10;
    }
    if (waited >= 1500) {
        note("dongle accepted the role swap but stayed on the host bus");
        return false;
    }
    sleepMs(kHubSettleMs);
    if (g_stop) {
        return false;
    }
    g_shared->mode_changed = 1;
    if (!setControllerMode("device")) {
        return false;
    }
    note("role swapped: controller in device mode");
    return true;
}

// ---- descriptors --------------------------------------------------------------------------------

// FunctionFS renumbers iInterface but not bytes inside class descriptors. g_ffs itself takes string
// ids 1-4, so "iAP Interface" becomes 5 and the MAC 6. The kernel drops strings that no interface
// refers to, hence the MAC string on the data interface.
const uint8_t kStrIap = 1;
const uint8_t kStrMac = 2;
const uint8_t kRawIdMac = 6;

template <size_t N>
void put(std::vector<uint8_t>& b, const uint8_t (&d)[N], unsigned& count) {
    b.insert(b.end(), d, d + N);
    ++count;
}

void putEndpoint(std::vector<uint8_t>& b, int num, bool in, uint8_t attr, unsigned mps,
                 uint8_t interval, unsigned& count) {
    const uint8_t d[7] = {7, 5, static_cast<uint8_t>(num | (in ? 0x80 : 0)), attr,
                          static_cast<uint8_t>(mps & 0xffU), static_cast<uint8_t>(mps >> 8),
                          interval};
    put(b, d, count);
}

void putSpeed(std::vector<uint8_t>& b, bool hs, unsigned& n) {
    static const uint8_t iap[] = {9, 4, 0, 0, 2, 0xff, 0xf0, 0x00, kStrIap};
    static const uint8_t iad[] = {8, 11, 1, 2, 0x02, 0x0d, 0x00, 0};
    static const uint8_t ctl[] = {9, 4, 1, 0, 1, 0x02, 0x0d, 0x00, 0};
    static const uint8_t hdr[] = {5, 0x24, 0x00, 0x10, 0x01};
    static const uint8_t uni[] = {5, 0x24, 0x06, 1, 2};
    static const uint8_t eth[] = {13, 0x24, 0x0f, kRawIdMac, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0};
    static const uint8_t ncm[] = {6, 0x24, 0x1a, 0x00, 0x01, 0x01};  // SET_ETHERNET_PACKET_FILTER
    static const uint8_t dat0[] = {9, 4, 2, 0, 0, 0x0a, 0x00, 0x01, kStrMac};
    static const uint8_t dat1[] = {9, 4, 2, 1, 2, 0x0a, 0x00, 0x01, 0};
    const unsigned bulk = hs ? 512U : 64U;
    put(b, iap, n);
    putEndpoint(b, kEpIapIn, true, 2, bulk, 0, n);
    putEndpoint(b, kEpIapOut, false, 2, bulk, 0, n);
    put(b, iad, n);
    put(b, ctl, n);
    put(b, hdr, n);
    put(b, uni, n);
    put(b, eth, n);
    put(b, ncm, n);
    putEndpoint(b, kEpNcmInt, true, 3, 16, hs ? 9 : 32, n);
    put(b, dat0, n);
    put(b, dat1, n);
    putEndpoint(b, kEpNcmIn, true, 2, bulk, 0, n);
    putEndpoint(b, kEpNcmOut, false, 2, bulk, 0, n);
}

void storeLe32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<uint8_t>(v >> (8 * i));
    }
}

bool bindGadget(int ep0) {
    static const char strings[] = "\x09\x04" "iAP Interface\0" "02454E435001";  // MAC for the dongle
    std::vector<uint8_t> b(16U, 0U);
    unsigned fs = 0, hs = 0;
    putSpeed(b, false, fs);
    putSpeed(b, true, hs);
    storeLe32(&b[0], 1U);
    storeLe32(&b[4], static_cast<uint32_t>(b.size()));
    storeLe32(&b[8], fs);
    storeLe32(&b[12], hs);
    if (write(ep0, &b[0], b.size()) != static_cast<ssize_t>(b.size())) {
        note("descriptors rejected: %s", strerror(errno));
        return false;
    }
    b.assign(16U, 0U);
    b.insert(b.end(), strings, strings + sizeof(strings));
    storeLe32(&b[0], 2U);
    storeLe32(&b[4], static_cast<uint32_t>(b.size()));
    storeLe32(&b[8], 2U);
    storeLe32(&b[12], 1U);
    if (write(ep0, &b[0], b.size()) != static_cast<ssize_t>(b.size())) {
        note("strings rejected: %s", strerror(errno));
        return false;
    }
    return true;
}

// ---- ep0 ----------------------------------------------------------------------------------------

void handleSetup(int ep0, const uint8_t* s) {
    static const uint8_t ntb[28] = {28, 0, 1, 0, 0x00, 0x40, 0, 0, 4, 0, 0, 0, 4, 0, 0, 0,
                                    0x00, 0x40, 0, 0, 4, 0, 0, 0, 4, 0, 0, 0};
    static const uint8_t ntb16[2] = {0, 0};
    uint8_t in_size[4];
    storeLe32(in_size, g_dongle_ntb_max);
    const uint8_t type = s[0], req = s[1];
    const size_t wlen = static_cast<size_t>(s[6] | (s[7] << 8));
    const uint8_t* reply = NULL;
    size_t rlen = 0;
    if (type == 0xa1 && req == 0x80) {
        reply = ntb;
        rlen = sizeof(ntb);
    } else if (type == 0xa1 && req == 0x85) {
        reply = in_size;
        rlen = sizeof(in_size);
    } else if (type == 0xa1 && req == 0x83) {
        reply = ntb16;
        rlen = sizeof(ntb16);
    }
    uint8_t b[256];
    if (reply != NULL) {
        if (write(ep0, reply, rlen < wlen ? rlen : wlen) < 0) {
            note("ep0 reply to 0x%02x: %s", req, strerror(errno));
        }
    } else if (type == 0x21 && (req == 0x86 || req == 0x43 || req == 0x84 || req == 0x8a) &&
               wlen <= sizeof(b)) {
        const ssize_t n = read(ep0, b, wlen);
        if (n < 0) {
            note("ep0 data of 0x%02x: %s", req, strerror(errno));
        }
        if (req == 0x86 && n >= 4) {
            const uint32_t v = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
                               (static_cast<uint32_t>(b[2]) << 16) |
                               (static_cast<uint32_t>(b[3]) << 24);
            if (v >= 2048U) {
                g_dongle_ntb_max = v < kMaxTransfer ? v : static_cast<uint32_t>(kMaxTransfer);
            }
            g_setup_done = 1;
        }
    } else {  // stall = I/O against the direction of the request
        const ssize_t r = (type & 0x80) ? read(ep0, b, 0) : write(ep0, b, 0);
        (void)r;
        note("stalled request %02x %02x", type, req);
    }
}

// g_ffs keeps only 4 events and loses queued ENABLE events when a SETUP arrives: read promptly, and
// take an NCM class request as proof that the dongle has configured the gadget.
void* ep0Loop(void* arg) {
    const int ep0 = *static_cast<int*>(arg);
    int gen = 0;
    for (;;) {
        uint8_t ev[12];
        const ssize_t n = read(ep0, ev, sizeof(ev));
        if (n != static_cast<ssize_t>(sizeof(ev))) {
            if (n < 0 && errno != EINTR && errno != EIDRM) {
                sleepMs(50);
            }
            continue;
        }
        switch (ev[8]) {
            case 2:  // ENABLE
                g_suspended = 0;
                g_enabled = ++gen;
                break;
            case 4:  // SETUP
                g_suspended = 0;
                if (g_enabled == 0) {
                    g_enabled = ++gen;
                }
                handleSetup(ep0, ev);
                break;
            case 1:  // UNBIND
            case 3:  // DISABLE
                writeLog(ev[8] == 1 ? "event UNBIND" : "event DISABLE");
                g_enabled = 0;
                g_setup_done = 0;
                if (g_shared->ready) {
                    g_lost = 1;
                }
                break;
            case 5:
                writeLog("event SUSPEND");
                g_suspended = 1;
                break;
            case 6:
                writeLog("event RESUME");
                g_suspended = 0;
                break;
            default:
                break;
        }
    }
    return NULL;
}

// ---- endpoint data: blocking endpoint files on one side, sockets to carplayd on the other --------

int openEndpoint(int num) {
    char p[256];
    snprintf(p, sizeof(p), "%s/ep%d", g_ffs_dir, num);
    const int fd = open(p, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        note("open %s: %s", p, strerror(errno));
        g_lost = 1;
    }
    return fd;
}

struct Pump {
    int ep;
    int sock;
    bool ncm;
};

void* fromDongle(void* arg) {
    const Pump& p = *static_cast<Pump*>(arg);
    static const size_t kBuf = kMaxTransfer + 1U;
    uint8_t* b = static_cast<uint8_t*>(malloc(kBuf));
    const int fd = openEndpoint(p.ep);
    // A read ends at a short packet or when it is full. An iAP2 chunk of exactly n * 512 bytes may
    // have no short packet, so read that byte stream packet by packet. NTBs always end properly.
    const size_t want = p.ncm ? kMaxTransfer : 512U;
    uint64_t total = 0;
    while (b != NULL && fd >= 0) {
        const ssize_t n = read(fd, b + 1, want);
        if (n <= 0) {
            sleepMs(20);
            continue;
        }
        if (total == 0U) {
            note("first %s data from the dongle (%d bytes)", p.ncm ? "network" : "iAP2",
                 static_cast<int>(n));
        }
        total += static_cast<uint64_t>(n);
        b[0] = kDataIn;
        if (send(p.sock, b, static_cast<size_t>(n) + 1U, MSG_NOSIGNAL) < 0) {
            break;  // carplayd is gone; the control socket ends the worker
        }
    }
    return NULL;
}

bool writeEndpoint(int fd, const uint8_t* p, size_t len) {
    return len == 0U || write(fd, p, len) == static_cast<ssize_t>(len);
}

void* toDongle(void* arg) {
    const Pump& p = *static_cast<Pump*>(arg);
    uint8_t* b = static_cast<uint8_t*>(malloc(kMaxTransfer + 1U));
    const int fd = openEndpoint(p.ep);
    while (b != NULL && fd >= 0) {
        const ssize_t n = recv(p.sock, b, kMaxTransfer, 0);
        if (n <= 0) {
            break;
        }
        const size_t len = static_cast<size_t>(n);
        bool ok;
        if (p.ncm) {
            const size_t padded = ntbPaddedLength(len, g_dongle_ntb_max);
            if (padded > len) {
                b[len] = 0U;
            }
            ok = writeEndpoint(fd, b, padded);
        } else {
            const size_t first = iap2FirstPart(len);
            ok = writeEndpoint(fd, b, first) && writeEndpoint(fd, b + first, len - first);
        }
        const uint8_t ack = ok ? kDataSent : kDataFailed;
        if (send(p.sock, &ack, 1U, MSG_NOSIGNAL) < 0) {
            break;
        }
    }
    return NULL;
}

void* ncmNotify(void*) {
    // CONNECTION_SPEED_CHANGE (400 Mbit/s both ways) and NETWORK_CONNECTION = connected.
    static const uint8_t speed[16] = {0xa1, 0x2a, 0, 0, 1, 0, 8, 0,
                                      0x00, 0x84, 0xd7, 0x17, 0x00, 0x84, 0xd7, 0x17};
    static const uint8_t conn[8] = {0xa1, 0x00, 1, 0, 1, 0, 0, 0};
    const int fd = openEndpoint(kEpNcmInt);
    int done = 0;
    while (fd >= 0) {
        const int gen = g_enabled;
        if (gen != 0 && gen != done && write(fd, speed, sizeof(speed)) == 16 &&
            write(fd, conn, sizeof(conn)) == 8) {
            done = gen;
            note("dongle took the network link-up notification");
        }
        sleepMs(100);
    }
    return NULL;
}

// ---- worker and supervisor ----------------------------------------------------------------------

bool controlClosed() {
    struct pollfd p;
    p.fd = g_ctl;
    p.events = POLLIN;
    p.revents = 0;
    return poll(&p, 1, 0) > 0;  // carplayd never sends on it: readable means end of file
}

int worker(bool local) {
    if (!local && !swapRoles()) {
        return 1;
    }
    static int ep0;
    ep0 = open((std::string(g_ffs_dir) + "/ep0").c_str(), O_RDWR | O_CLOEXEC);
    if (ep0 < 0) {
        note("open ep0: %s", strerror(errno));
        return 1;
    }
    if (!bindGadget(ep0)) {
        return 1;
    }
    note("gadget bound; waiting for the dongle");

    static Pump pumps[4] = {{kEpIapOut, -1, false}, {kEpIapIn, -1, false},
                            {kEpNcmOut, -1, true}, {kEpNcmIn, -1, true}};
    pthread_t t;
    bool threads = pthread_create(&t, NULL, ep0Loop, &ep0) == 0;
    for (int i = 0; i < 4; ++i) {
        pumps[i].sock = pumps[i].ncm ? g_ncm : g_iap;
        threads = threads &&
                  pthread_create(&t, NULL, (i & 1) ? toDongle : fromDongle, &pumps[i]) == 0;
    }
    threads = threads && pthread_create(&t, NULL, ncmNotify, NULL) == 0;
    if (!threads) {
        note("cannot start threads");
        return 1;
    }

    const int64_t bound = elapsedMs();
    int64_t enabled_at = -1, suspended_at = -1;
    while (!g_stop) {
        sleepMs(20);
        const int64_t now = elapsedMs();
        if (controlClosed()) {
            return 0;
        }
        if (g_lost) {
            note("dongle ended the USB session");
            return 0;
        }
        if (!g_shared->ready) {
            if (g_enabled == 0) {
                enabled_at = -1;
            } else if (enabled_at < 0) {
                enabled_at = now;
            }
            // A dongle that skips SET_NTB_INPUT_SIZE gets 500 ms, then the default size applies.
            if (enabled_at >= 0 && now - enabled_at >= (g_setup_done ? 100 : 500)) {
                uint8_t m[5];
                m[0] = kMsgReady;
                storeLe32(m + 1, g_dongle_ntb_max);
                note("dongle configured the gadget (its NTB limit: %u bytes)",
                     static_cast<unsigned>(g_dongle_ntb_max));
                g_shared->ready = 1;
                if (send(g_ctl, m, sizeof(m), MSG_NOSIGNAL) < 0) {
                    return 0;
                }
            } else if (now - bound > kReadyTimeoutMs) {
                note("dongle did not configure the gadget within %d s", kReadyTimeoutMs / 1000);
                return 1;
            }
        }
        if (!g_suspended) {
            suspended_at = -1;
        } else if (suspended_at < 0) {
            suspended_at = now;
        } else if (now - suspended_at > kSuspendLostMs) {
            note("USB bus idle for %d s: dongle unplugged", kSuspendLostMs / 1000);
            return 0;
        }
    }
    return 0;  // _exit by the caller: threads may be blocked in endpoint reads
}

void drainKernelLog(int fd) {
    char b[2048];
    for (int i = 0; fd >= 0 && i < 400; ++i) {
        const ssize_t n = read(fd, b, sizeof(b) - 1U);
        if (n < 0 && errno == EPIPE) {
            continue;  // records were overwritten: go on with the oldest one
        }
        if (n <= 0) {
            return;
        }
        b[n] = '\0';
        const char* m = strchr(b, ';');
        std::string text = std::string("kernel: ") + (m != NULL ? m + 1 : b);
        const size_t nl = text.find('\n');
        if (nl != std::string::npos) {
            text.resize(nl);
        }
        writeLog(text.substr(0U, 900U).c_str());
    }
}

void syncDirectory(const std::string& dir) {
    const int fd = open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

void openLog(const std::string& dir) {
    const std::string path = joinPath(dir, "role_swap.log");
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && static_cast<size_t>(st.st_size) > kMaxLogBytes) {
        rename(path.c_str(), joinPath(dir, "role_swap.old.log").c_str());
    }
    g_log_fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_SYNC | O_CLOEXEC, 0600);
    syncDirectory(dir);
    char now[48];
    const time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(now, sizeof(now), "==== %Y-%m-%dT%H:%M:%SZ role swap", &tm);
    writeLog(now);
}

int supervise(const std::string& data_dir, bool local) {
    const std::string trial = joinPath(data_dir, kTrialFile);
    const std::string boot = readBootId();
    if (!writeFileAtomic(trial, reinterpret_cast<const uint8_t*>(boot.data()), boot.size())) {
        note("cannot write %s: not starting without the reset guard", trial.c_str());
        return 1;
    }
    syncDirectory(data_dir);

    const int kmsg = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (kmsg >= 0) {
        lseek(kmsg, 0, SEEK_END);
    }
    const pid_t pid = fork();
    if (pid < 0) {
        note("fork: %s", strerror(errno));
        removeFile(trial);
        return 1;
    }
    if (pid == 0) {
        _exit(worker(local));
    }
    close(g_iap);
    close(g_ncm);

    int status = 0;
    int64_t ready_at = -1, kill_at = -1;
    bool trial_open = true;
    bool stuck = false;
    while (waitpid(pid, &status, WNOHANG) != pid) {
        const int64_t now = elapsedMs();
        if (now < kKernelLogMs) {
            drainKernelLog(kmsg);
        }
        if (ready_at < 0 && g_shared->ready) {
            ready_at = now;
        }
        if (trial_open && ready_at >= 0 && now - ready_at > kTrialStableMs) {
            markStable(data_dir);
            syncDirectory(data_dir);
            trial_open = false;
        }
        const bool overdue = ready_at < 0 && now > 25000;
        if (kill_at < 0 && (g_stop || overdue || controlClosed())) {
            kill(pid, SIGTERM);
            kill_at = now + 3000;
        } else if (kill_at >= 0 && now > kill_at + 10000) {
            stuck = true;
            break;
        } else if (kill_at >= 0 && now > kill_at) {
            kill(pid, SIGKILL);
        }
        sleepMs(50);
    }
    if (stuck) {
        note("worker cannot be killed, nothing restored: reboot the head unit");
        return 1;  // the trial file stays: no new attempt after the reboot
    }
    if (WIFSIGNALED(status)) {
        note("worker died from signal %d", WTERMSIG(status));
    }
    sendControl(kMsgLost, WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "session ended"
                                                                        : "role swap failed");
    close(g_ctl);
    g_ctl = -1;

    // All endpoint files are closed now, which unregistered the gadget.
    bool restored = true;
    if (!local) {
        sleepMs(300);
        if (g_shared->mode_changed) {
            restored = setControllerMode("host");
        }
        if (g_shared->module_changed) {
            restored = removeModule() && restored;
            if (g_shared->stock_module_was_loaded) {
                restored = insertModule(kStockKo, "") && restored;
            }
            unlink(kPatchedKo);
        }
        sleepMs(1000);
        drainKernelLog(kmsg);
    }
    if (!restored) {
        note("NOT restored: reboot the head unit");
    } else if (!g_shared->module_changed) {
        note("nothing to restore: controller mode and stock module were not changed");
    } else if (g_shared->stock_module_was_loaded) {
        note("host mode and stock module restored");
    } else {
        note("host mode restored, patched module removed (g_ffs was not loaded before)");
    }
    if (restored && trial_open) {
        removeFile(trial);
        syncDirectory(data_dir);
    }
    return restored ? 0 : 1;
}

}  // namespace

int roleSwapHelperMain(int argc, char** argv) {
    if (argc < 4) {
        return 2;
    }
    prctl(PR_SET_NAME, "rswap-helper", 0, 0, 0);
    setsid();  // a signal to carplayd's process group must not hit the process that restores
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
    g_ctl = atoi(argv[0]);
    g_iap = atoi(argv[1]);
    g_ncm = atoi(argv[2]);
    const std::string data_dir = argv[3];
    const bool local = argc > 4;
    if (local) {
        g_ffs_dir = argv[4];
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = &onSignal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    const int lock = open(kLockFile, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
        sendControl(kMsgLost, "another role-swap helper is running");
        return 1;
    }
    void* m = mmap(NULL, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        return 1;
    }
    g_shared = static_cast<Shared*>(m);
    openLog(data_dir);
    return supervise(data_dir, local);
}

}  // namespace platform
}  // namespace carplay

#else  // !__linux__

namespace carplay {
namespace platform {
int roleSwapHelperMain(int, char**) { return 2; }
}  // namespace platform
}  // namespace carplay

#endif
