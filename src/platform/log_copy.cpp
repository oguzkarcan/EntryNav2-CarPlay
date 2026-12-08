// EntryNav2-CarPlay USB stick discovery and diagnostic log copy implementation.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/log_copy.hpp"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __linux__
#include <sys/klog.h>
#endif

#include <sstream>

#include "carplay/platform/log.hpp"
#include "carplay/platform/service_contract.hpp"

namespace carplay {
namespace platform {

namespace {

static const char kLogFolderName[] = "EntryCarPlay-logs";
static const off_t kMaxCopyFileBytes = 32 * 1024 * 1024;

bool isUsbStickFsType(const std::string& fs_type) {
    static const char* const kTypes[] = {
        "tfat", "texfat", "tntfs", "vfat", "exfat", "ntfs", "msdos"
    };
    for (size_t i = 0; i < sizeof(kTypes) / sizeof(kTypes[0]); ++i) {
        if (fs_type == kTypes[i]) {
            return true;
        }
    }
    return false;
}

bool isRwMountOption(const std::string& opts) {
    return opts == "rw" || opts.compare(0U, 3U, "rw,") == 0;
}

std::string unescapeProcMountPath(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0U; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3U < raw.size() &&
            raw[i + 1U] >= '0' && raw[i + 1U] <= '3' &&
            raw[i + 2U] >= '0' && raw[i + 2U] <= '7' &&
            raw[i + 3U] >= '0' && raw[i + 3U] <= '7') {
            const unsigned v = static_cast<unsigned>((raw[i + 1U] - '0') * 64 +
                                                     (raw[i + 2U] - '0') * 8 +
                                                     (raw[i + 3U] - '0'));
            out.push_back(static_cast<char>(v));
            i += 3U;
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

std::string formatInt64(long long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lld", v);
    return std::string(buf);
}

#ifndef _WIN32
bool writeAllFd(int fd, const char* data, size_t len) {
    while (len > 0U) {
        const ssize_t w = write(fd, data, len);
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w <= 0) {
            return false;
        }
        data += w;
        len -= static_cast<size_t>(w);
    }
    return true;
}

bool copyOneFileSynced(int src_fd, const std::string& dst_path, off_t& bytes_out) {
    bytes_out = 0;
    const int out_fd = open(dst_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        return false;
    }
    char buf[16384];
    bool ok = true;
    while (ok && bytes_out < kMaxCopyFileBytes) {
        const ssize_t r = read(src_fd, buf, sizeof(buf));
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            ok = (r == 0);
            break;
        }
        ok = writeAllFd(out_fd, buf, static_cast<size_t>(r));
        bytes_out += r;
    }
    if (ok && fsync(out_fd) != 0) {
        ok = false;
    }
    if (close(out_fd) != 0) {
        ok = false;
    }
    return ok;
}
#endif

}  // namespace

std::vector<UsbMountEntry> parseUsbStickMounts(const std::string& proc_mounts,
                                               const std::string& prefix) {
    std::vector<UsbMountEntry> out;
    std::istringstream iss(proc_mounts);
    std::string line;
    while (std::getline(iss, line)) {
        std::istringstream fields(line);
        std::string dev, mp, fstype, opts;
        if (!(fields >> dev >> mp >> fstype >> opts)) {
            continue;
        }
        mp = unescapeProcMountPath(mp);
        if (mp.size() > prefix.size() &&
            mp.compare(0U, prefix.size(), prefix) == 0 &&
            isUsbStickFsType(fstype)) {
            out.push_back(UsbMountEntry(mp, isRwMountOption(opts)));
        }
    }
    return out;
}

std::string findWritableUsbStick(const std::string& proc_mounts, const std::string& prefix) {
    const std::vector<UsbMountEntry> mounts = parseUsbStickMounts(proc_mounts, prefix);
    for (size_t i = 0; i < mounts.size(); ++i) {
        if (mounts[i].writable) {
            return mounts[i].mount_point;
        }
    }
    return std::string();
}

std::string detectWritableUsbStick(const std::string& prefix) {
#ifdef _WIN32
    (void)prefix;
    return std::string();
#else
    std::string mounts;
    const int fd = open("/proc/mounts", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char buf[4096];
        ssize_t n = 0;
        while ((n = read(fd, buf, sizeof(buf))) > 0 && mounts.size() < 256U * 1024U) {
            mounts.append(buf, static_cast<size_t>(n));
        }
        close(fd);
    }
    return findWritableUsbStick(mounts, prefix);
#endif
}

std::vector<LogCopySource> defaultCarPlayLogSources(const std::string& data_dir) {
    const std::string base = data_dir.empty() ? std::string(contract::kDataDir) : data_dir;
    std::vector<LogCopySource> sources;
    sources.push_back(LogCopySource(base + "/app.log", "app.log", true));
    sources.push_back(LogCopySource(base + "/app.old.log", "app.old.log", true));
    sources.push_back(LogCopySource(base + "/carplayd.log", "carplayd.log", true));
    sources.push_back(LogCopySource(base + "/carplayd.old.log", "carplayd.old.log", true));
#ifndef _WIN32
    struct stat ram;
    if (lstat(contract::kServiceLog, &ram) == 0 && S_ISREG(ram.st_mode)) {
        sources.push_back(LogCopySource(contract::kServiceLog, "service-tmp.log", true));
    }
#endif
    sources.push_back(LogCopySource(base + "/last_run.txt", "last_run.txt", false));
    sources.push_back(LogCopySource(base + "/carplay.conf", "carplay.conf", false));
    sources.push_back(LogCopySource(base + "/update-report.txt", "update-report.txt", false));
    sources.push_back(LogCopySource("/etc/version", "head-unit-version.txt", false));
    return sources;
}

LogCopyStatus copyLogsToStickDir(const std::string& stick_root,
                                 const std::vector<LogCopySource>& sources,
                                 const std::string& stamp,
                                 std::string& folder_out) {
    folder_out.clear();
#ifdef _WIN32
    (void)stick_root;
    (void)sources;
    (void)stamp;
    return kLogCopyWriteFailed;
#else
    if (stick_root.empty() || stamp.empty()) {
        return kLogCopyWriteFailed;
    }
    const std::string parent = stick_root + "/" + kLogFolderName;
    if (mkdir(parent.c_str(), 0755) != 0 && errno != EEXIST) {
        return kLogCopyWriteFailed;
    }
    for (int attempt = 1; attempt <= 9 && folder_out.empty(); ++attempt) {
        const std::string candidate =
            parent + "/" + stamp + (attempt > 1 ? ("-" + formatInt64(attempt)) : std::string());
        if (mkdir(candidate.c_str(), 0755) == 0) {
            folder_out = candidate;
        } else if (errno != EEXIST) {
            return kLogCopyWriteFailed;
        }
    }
    if (folder_out.empty()) {
        return kLogCopyWriteFailed;
    }

    std::string manifest = "EntryNav2-CarPlay logs (" + std::string(contract::kVersion) +
                           "), " + stamp + "\n";
    bool any_log = false;
    bool write_failed = false;
    for (size_t i = 0; i < sources.size(); ++i) {
        const LogCopySource& src = sources[i];
        const int in_fd = open(src.source_path.c_str(), O_RDONLY | O_CLOEXEC);
        if (in_fd < 0) {
            manifest += src.dest_name + ": absent (" + src.source_path + ")\n";
            continue;
        }
        off_t bytes = 0;
        const bool ok = copyOneFileSynced(in_fd, folder_out + "/" + src.dest_name, bytes);
        close(in_fd);
        if (!ok) {
            write_failed = true;
            manifest += src.dest_name + ": write failed\n";
            continue;
        }
        if (src.counts_as_log) {
            any_log = true;
        }
        manifest += src.dest_name + ": " + formatInt64(static_cast<long long>(bytes)) +
                    " bytes from " + src.source_path + "\n";
    }

    const int info_fd = open((folder_out + "/info.txt").c_str(),
                             O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    const bool info_ok = (info_fd >= 0) &&
                         writeAllFd(info_fd, manifest.data(), manifest.size()) &&
                         fsync(info_fd) == 0;
    if (info_fd >= 0) {
        close(info_fd);
    }
    if (write_failed || !info_ok) {
        return kLogCopyWriteFailed;
    }
    return any_log ? kLogCopyOk : kLogCopyNoLogs;
#endif
}

#ifdef __linux__
void writeKernelDmesgBestEffort(const std::string& folder) {
    if (folder.empty()) {
        return;
    }
    static const size_t kMaxDmesgBytes = 128U * 1024U;
    std::vector<char> buf(kMaxDmesgBytes, '\0');
    // SYSLOG_ACTION_READ_ALL (3): non-destructive read of kernel ring buffer.
    const int n = klogctl(3, &buf[0], static_cast<int>(buf.size()));
    if (n <= 0) {
        return;
    }
    const int out_fd = open((folder + "/dmesg.txt").c_str(),
                            O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        return;
    }
    if (writeAllFd(out_fd, &buf[0], static_cast<size_t>(n))) {
        (void)fsync(out_fd);
    }
    (void)close(out_fd);
}
#endif

int copyLogsToUsbMain(const std::string& data_dir) {
#ifdef _WIN32
    (void)data_dir;
    return static_cast<int>(kLogCopyNoStick);
#else
    const std::string stick = detectWritableUsbStick();
    if (stick.empty()) {
        CARPLAY_LOG_INFO("log_copy", "no writable USB stick mounted under /media");
        return static_cast<int>(kLogCopyNoStick);
    }
    char stamp[32];
    const time_t now = time(NULL);
    struct tm local_tm;
    localtime_r(&now, &local_tm);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local_tm);
    std::string folder;
    const LogCopyStatus status =
        copyLogsToStickDir(stick, defaultCarPlayLogSources(data_dir), stamp, folder);
#ifdef __linux__
    if (!folder.empty()) {
        writeKernelDmesgBestEffort(folder);
    }
#endif
    sync();
    CARPLAY_LOG_INFO("log_copy", "copy to %s -> status=%d",
                     folder.empty() ? stick.c_str() : folder.c_str(),
                     static_cast<int>(status));
    return static_cast<int>(status);
#endif
}

}  // namespace platform
}  // namespace carplay
