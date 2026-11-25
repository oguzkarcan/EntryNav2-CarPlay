// EntryNav2-CarPlay USB stick discovery and diagnostic log copy helper.
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef CARPLAY_PLATFORM_LOG_COPY_HPP
#define CARPLAY_PLATFORM_LOG_COPY_HPP

#include <string>
#include <vector>

namespace carplay {
namespace platform {

enum LogCopyStatus {
    kLogCopyOk = 0,
    kLogCopyNoStick = 1,
    kLogCopyNoLogs = 2,
    kLogCopyWriteFailed = 3
};

struct UsbMountEntry {
    std::string mount_point;
    bool writable;

    UsbMountEntry() : mount_point(), writable(false) {}
    UsbMountEntry(const std::string& mp, bool rw) : mount_point(mp), writable(rw) {}
};

struct LogCopySource {
    std::string source_path;
    std::string dest_name;
    bool counts_as_log;

    LogCopySource() : source_path(), dest_name(), counts_as_log(false) {}
    LogCopySource(const std::string& src, const std::string& dst, bool is_log)
        : source_path(src), dest_name(dst), counts_as_log(is_log) {}
};

/// Parses `/proc/mounts` text and returns all USB-stick filesystem mounts under `prefix`.
std::vector<UsbMountEntry> parseUsbStickMounts(const std::string& proc_mounts,
                                               const std::string& prefix = "/media/");

/// Returns the first read-write USB stick mount point under `prefix`, or empty string.
std::string findWritableUsbStick(const std::string& proc_mounts,
                                 const std::string& prefix = "/media/");

/// Reads `/proc/mounts` on Linux and returns the first writable USB stick mount point.
std::string detectWritableUsbStick(const std::string& prefix = "/media/");

/// Builds the default list of EntryNav2-CarPlay log and metadata files to copy.
std::vector<LogCopySource> defaultCarPlayLogSources(const std::string& data_dir);

/// Copies `sources` into `<stick_root>/EntryCarPlay-logs/<stamp>` with `fsync` per file.
LogCopyStatus copyLogsToStickDir(const std::string& stick_root,
                                 const std::vector<LogCopySource>& sources,
                                 const std::string& stamp,
                                 std::string& folder_out);

/// CLI helper entry point for `carplayd --copy-logs [--data-dir PATH]`.
int copyLogsToUsbMain(const std::string& data_dir);

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_LOG_COPY_HPP
