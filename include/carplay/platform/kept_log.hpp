// EntryNav2-CarPlay bounded persistent daemon log rotation helpers.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// When `/var/local/data/CarPlay/keep_logs` (or `maintenance`) exists, daemon logs are stored
// on the persistent data partition (`carplayd.log` + `carplayd.old.log`, capped at 512 KiB
// each so BMW's data partition can never fill) and symlinked from `/tmp/entry-carplay-service.log`.
//
// GCC 4.7.2 -std=gnu++0x compatible.

#ifndef CARPLAY_PLATFORM_KEPT_LOG_HPP
#define CARPLAY_PLATFORM_KEPT_LOG_HPP

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace carplay {
namespace platform {

static const off_t kKeptLogMaxBytes = 512 * 1024;

enum KeptLogRotateResult {
    kKeptLogNotKept = 0,
    kKeptLogWithinLimit = 1,
    kKeptLogRotated = 2,
    kKeptLogTruncatedOnly = 3
};

#ifndef _WIN32

inline bool copyFdToFileAtomic(int src_fd, const char* dst_path) {
    if (src_fd < 0 || dst_path == NULL || dst_path[0] == '\0') {
        return false;
    }
    char tmp[320];
    const int n = snprintf(tmp, sizeof(tmp), "%s.tmp", dst_path);
    if (n < 0 || n >= static_cast<int>(sizeof(tmp))) {
        return false;
    }
    const int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        return false;
    }
    char buf[16384];
    off_t offset = 0;
    bool ok = true;
    while (ok) {
        const ssize_t r = pread(src_fd, buf, sizeof(buf), offset);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            ok = (r == 0);
            break;
        }
        offset += r;
        ssize_t written = 0;
        while (ok && written < r) {
            const ssize_t w = write(out, buf + written, static_cast<size_t>(r - written));
            if (w < 0 && errno == EINTR) {
                continue;
            }
            if (w <= 0) {
                ok = false;
                break;
            }
            written += w;
        }
    }
    if (close(out) != 0) {
        ok = false;
    }
    if (!ok || rename(tmp, dst_path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

inline bool keptLogSameInode(const struct stat& st, const char* path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
    struct stat named;
    return stat(path, &named) == 0 && named.st_dev == st.st_dev && named.st_ino == st.st_ino;
}

inline bool keepLogsMarkerPresent(const char* keep_marker, const char* maint_marker) {
    if (keep_marker != NULL && keep_marker[0] != '\0' && access(keep_marker, F_OK) == 0) {
        return true;
    }
    if (maint_marker != NULL && maint_marker[0] != '\0' && access(maint_marker, F_OK) == 0) {
        return true;
    }
    return false;
}

/// Opens the daemon output log descriptor.
/// When either `keep_marker` or `maint_marker` exists, opens `kept_path` (rotating to
/// `kept_old_path` if already over `max_bytes`) and points `ram_path` symlink at it.
/// Otherwise opens `ram_path` directly (RAM tmpfs, unlinking any stale symlink first).
inline int openServiceLogFd(const char* keep_marker,
                            const char* maint_marker,
                            const char* kept_path,
                            const char* kept_old_path,
                            const char* ram_path,
                            const char** chosen_out,
                            off_t max_bytes = kKeptLogMaxBytes) {
    if (chosen_out != NULL) {
        *chosen_out = "";
    }
    if (keepLogsMarkerPresent(keep_marker, maint_marker) &&
        kept_path != NULL && kept_path[0] != '\0') {
        struct stat st;
        if (stat(kept_path, &st) == 0 && st.st_size > max_bytes &&
            kept_old_path != NULL && kept_old_path[0] != '\0') {
            rename(kept_path, kept_old_path);
        }
        const int fd = open(kept_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) {
            if (ram_path != NULL && ram_path[0] != '\0') {
                unlink(ram_path);
                if (symlink(kept_path, ram_path) != 0) {
                    // Best-effort convenience symlink only.
                }
            }
            if (chosen_out != NULL) {
                *chosen_out = kept_path;
            }
            return fd;
        }
    }

    if (ram_path == NULL || ram_path[0] == '\0') {
        if (chosen_out != NULL) {
            *chosen_out = "/dev/null";
        }
        return open("/dev/null", O_WRONLY | O_CLOEXEC);
    }
    struct stat lst;
    if (lstat(ram_path, &lst) == 0 && S_ISLNK(lst.st_mode)) {
        unlink(ram_path);
    }
    if (chosen_out != NULL) {
        *chosen_out = ram_path;
    }
    return open(ram_path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0644);
}

/// Checks `fd` size and rotates `kept_path` -> `kept_old_path` + `ftruncate(fd, 0)` when over `max_bytes`.
inline KeptLogRotateResult rotateKeptLogIfNeeded(int fd,
                                                 const char* kept_path,
                                                 const char* kept_old_path,
                                                 off_t max_bytes = kKeptLogMaxBytes) {
    if (fd < 0) {
        return kKeptLogNotKept;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        return kKeptLogNotKept;
    }
    const bool is_current = keptLogSameInode(st, kept_path);
    if (!is_current && !keptLogSameInode(st, kept_old_path)) {
        return kKeptLogNotKept;
    }
    if (st.st_size <= max_bytes) {
        return kKeptLogWithinLimit;
    }
    if (!is_current) {
        return ftruncate(fd, 0) == 0 ? kKeptLogTruncatedOnly : kKeptLogWithinLimit;
    }
    const int in = open(kept_path, O_RDONLY | O_CLOEXEC);
    const bool copied = (in >= 0) && copyFdToFileAtomic(in, kept_old_path);
    if (in >= 0) {
        close(in);
    }
    if (ftruncate(fd, 0) != 0) {
        return kKeptLogWithinLimit;
    }
    return copied ? kKeptLogRotated : kKeptLogTruncatedOnly;
}

#endif  // _WIN32

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_KEPT_LOG_HPP
