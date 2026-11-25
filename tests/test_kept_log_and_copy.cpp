// Unit tests for bounded persistent daemon log rotation and USB stick log export.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "carplay/platform/evo_process.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/kept_log.hpp"
#include "carplay/platform/log_copy.hpp"
#include "test_support.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <string>
#include <vector>

namespace plat = carplay::platform;

namespace {

std::string makeTempDir(const char* prefix) {
#ifndef _WIN32
    char tmpl[128];
    snprintf(tmpl, sizeof(tmpl), "/tmp/%s_XXXXXX", prefix);
    char* d = mkdtemp(tmpl);
    return d ? std::string(d) : std::string("/tmp/carplay_log_test_fallback");
#else
    (void)prefix;
    return "build/log_copy_tmp";
#endif
}

void removeTempDir(const std::string& dir) {
#ifndef _WIN32
    if (dir.empty()) return;
    std::vector<std::string> args;
    args.push_back("-rf");
    args.push_back(dir);
    std::string out;
    plat::runCommand("rm", args, out, 5000);
#else
    (void)dir;
#endif
}

}  // namespace

#ifndef _WIN32
TEST_CASE(keptLogOpenAndRotationCap) {
    const std::string dir = makeTempDir("kept_log");
    const std::string keep_marker = dir + "/keep_logs";
    const std::string maint_marker = dir + "/maintenance";
    const std::string kept = dir + "/carplayd.log";
    const std::string kept_old = dir + "/carplayd.old.log";
    const std::string ram = dir + "/service.log";

    // Without keep_logs marker: writes to RAM file directly.
    const char* chosen = NULL;
    int fd = plat::openServiceLogFd(keep_marker.c_str(), maint_marker.c_str(),
                                    kept.c_str(), kept_old.c_str(), ram.c_str(), &chosen, 64);
    REQUIRE(fd >= 0);
    CHECK_EQ(ram, std::string(chosen));
    CHECK_EQ(static_cast<int>(plat::kKeptLogNotKept),
             static_cast<int>(plat::rotateKeptLogIfNeeded(fd, kept.c_str(), kept_old.c_str(), 64)));
    close(fd);

    // Enable keep_logs marker: opens kept log and symlinks RAM path -> kept log.
    const uint8_t one[2] = {'1', '\n'};
    REQUIRE(plat::writeFileAtomic(keep_marker, one, sizeof(one)));
    fd = plat::openServiceLogFd(keep_marker.c_str(), maint_marker.c_str(),
                                kept.c_str(), kept_old.c_str(), ram.c_str(), &chosen, 64);
    REQUIRE(fd >= 0);
    CHECK_EQ(kept, std::string(chosen));
    struct stat lst;
    REQUIRE(lstat(ram.c_str(), &lst) == 0);
    CHECK(S_ISLNK(lst.st_mode));

    // Under limit -> WithinLimit.
    const char* small = "hello\n";
    REQUIRE(write(fd, small, strlen(small)) == static_cast<ssize_t>(strlen(small)));
    CHECK_EQ(static_cast<int>(plat::kKeptLogWithinLimit),
             static_cast<int>(plat::rotateKeptLogIfNeeded(fd, kept.c_str(), kept_old.c_str(), 64)));

    // Exceed limit -> copies to .old and truncates current fd to 0.
    std::string big(100U, 'A');
    REQUIRE(write(fd, big.data(), big.size()) == static_cast<ssize_t>(big.size()));
    CHECK_EQ(static_cast<int>(plat::kKeptLogRotated),
             static_cast<int>(plat::rotateKeptLogIfNeeded(fd, kept.c_str(), kept_old.c_str(), 64)));

    struct stat cur_st, old_st;
    REQUIRE(fstat(fd, &cur_st) == 0);
    REQUIRE(stat(kept_old.c_str(), &old_st) == 0);
    CHECK_EQ(static_cast<off_t>(0), cur_st.st_size);
    CHECK(old_st.st_size >= 100);
    close(fd);

    // Turning off keep_logs unlinks stale symlink and opens regular RAM file.
    REQUIRE(plat::removeFile(keep_marker));
    fd = plat::openServiceLogFd(keep_marker.c_str(), maint_marker.c_str(),
                                kept.c_str(), kept_old.c_str(), ram.c_str(), &chosen, 64);
    REQUIRE(fd >= 0);
    CHECK_EQ(ram, std::string(chosen));
    REQUIRE(lstat(ram.c_str(), &lst) == 0);
    CHECK(S_ISREG(lst.st_mode));
    close(fd);

    removeTempDir(dir);
}
#endif

TEST_CASE(usbStickMountParsing) {
    const std::string mounts =
        "/dev/root / ext4 ro,relatime 0 0\n"
        "tmpfs /tmp tmpfs rw,nosuid 0 0\n"
        "/dev/sda1 /media/usb0 vfat ro,relatime 0 0\n"
        "/dev/sdb1 /media/usb\\040stick vfat rw,relatime,fmask=0022 0 0\n"
        "/dev/sdc1 /media/usb2 exfat rw,nosuid 0 0\n";

    const std::vector<plat::UsbMountEntry> entries = plat::parseUsbStickMounts(mounts);
    REQUIRE(entries.size() == 3U);
    CHECK_EQ(std::string("/media/usb0"), entries[0].mount_point);
    CHECK(!entries[0].writable);
    CHECK_EQ(std::string("/media/usb stick"), entries[1].mount_point);
    CHECK(entries[1].writable);
    CHECK_EQ(std::string("/media/usb2"), entries[2].mount_point);
    CHECK(entries[2].writable);

    CHECK_EQ(std::string("/media/usb stick"), plat::findWritableUsbStick(mounts));
    CHECK_EQ(std::string(""), plat::findWritableUsbStick("/dev/root / ext4 ro 0 0\n"));
}

TEST_CASE(copyLogsToStickDirCopiesFilesAndHandlesEmpty) {
    const std::string root = makeTempDir("log_copy");
    const std::string src_dir = root + "/src";
    const std::string stick = root + "/stick";
    REQUIRE(plat::ensurePrivateDirectory(src_dir));
    REQUIRE(plat::ensurePrivateDirectory(stick));

    std::vector<plat::LogCopySource> sources;
    sources.push_back(plat::LogCopySource(src_dir + "/app.log", "app.log", true));
    sources.push_back(plat::LogCopySource(src_dir + "/carplay.conf", "carplay.conf", false));

    // Only config file present, no actual log files -> kLogCopyNoLogs.
    const char* conf_txt = "wireless=1\n";
    REQUIRE(plat::writeFileAtomic(src_dir + "/carplay.conf",
                                  reinterpret_cast<const uint8_t*>(conf_txt), strlen(conf_txt)));
    std::string folder;
    CHECK_EQ(static_cast<int>(plat::kLogCopyNoLogs),
             static_cast<int>(plat::copyLogsToStickDir(stick, sources, "20261125-120000", folder)));

    // Add an actual log file -> kLogCopyOk and both files copied.
    const char* log_txt = "[10] CarPlay started\n";
    REQUIRE(plat::writeFileAtomic(src_dir + "/app.log",
                                  reinterpret_cast<const uint8_t*>(log_txt), strlen(log_txt)));
    CHECK_EQ(static_cast<int>(plat::kLogCopyOk),
             static_cast<int>(plat::copyLogsToStickDir(stick, sources, "20261125-120001", folder)));
    CHECK_EQ(stick + "/EntryCarPlay-logs/20261125-120001", folder);

    std::vector<uint8_t> copied;
    CHECK_EQ(static_cast<int>(plat::kFileReadOk),
             static_cast<int>(plat::readFileBounded(folder + "/app.log", 1024U, copied)));
    CHECK_EQ(std::string(log_txt),
             std::string(reinterpret_cast<const char*>(&copied[0]), copied.size()));

    removeTempDir(root);
}

int main() {
    return test_support::runAll("test_kept_log_and_copy");
}
