// alpha.10 / Visit 12 "Path A": USB ownership isolation (flag lifecycle, node stat logging,
// give-back modes, udev rule content).
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/usb_config_hold.hpp"
#include "carplay/platform/usb_own_isolate.hpp"
#include "test_support.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <map>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace plat = carplay::platform;

namespace {

class FakeNodeOps : public plat::UsbNodeOps {
public:
    FakeNodeOps() : restore_calls(0), reset_calls(0), reset_ok(true), restore_ok(true) {}
    void set(const std::string& path, unsigned mode, unsigned uid, unsigned gid) {
        plat::UsbNodeStat st;
        st.ok = true;
        st.mode = mode;
        st.uid = uid;
        st.gid = gid;
        nodes[path] = st;
    }
    virtual plat::UsbNodeStat statNode(const std::string& path) {
        std::map<std::string, plat::UsbNodeStat>::const_iterator it = nodes.find(path);
        if (it == nodes.end()) {
            plat::UsbNodeStat st;
            st.err = ENOENT;
            return st;
        }
        return it->second;
    }
    virtual bool restoreNode(const std::string& path, unsigned uid, unsigned gid, unsigned mode,
                             std::string& error_out) {
        ++restore_calls;
        if (!restore_ok) {
            error_out = "chown: injected";
            return false;
        }
        set(path, mode, uid, gid);
        return true;
    }
    virtual bool resetNode(const std::string&, std::string& error_out) {
        ++reset_calls;
        if (!reset_ok) {
            error_out = "USBDEVFS_RESET: injected";
        }
        return reset_ok;
    }
    std::map<std::string, plat::UsbNodeStat> nodes;
    int restore_calls;
    int reset_calls;
    bool reset_ok;
    bool restore_ok;
};

struct CapturedLogs {
    std::vector<std::string> lines;
    static void sink(void* ctx, plat::LogLevel level, const char* tag, const char* msg) {
        CapturedLogs* self = static_cast<CapturedLogs*>(ctx);
        self->lines.push_back(std::string(level == plat::kLogWarn ? "W " : "I ") + tag + ": " + msg);
    }
    bool contains(const std::string& needle) const {
        for (size_t i = 0U; i < lines.size(); ++i) {
            if (lines[i].find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

plat::UsbDeviceInfo appleDevice(const std::string& dev_path, uint8_t dev_num) {
    plat::UsbDeviceInfo info;
    info.vendor_id = 0x05acU;
    info.product_id = 0x12a8U;
    info.bus_num = 3U;
    info.dev_num = dev_num;
    info.configuration_value = 2U;
    info.sysfs_name = "3-1";
    info.dev_path = dev_path;
    return info;
}

std::string makeTempDir() {
#ifdef _WIN32
    return std::string();
#else
    char tmpl[] = "/tmp/carplay_usbown_XXXXXX";
    char* root = mkdtemp(tmpl);
    return root != NULL ? std::string(root) : std::string();
#endif
}

bool exists(const std::string& path) { return plat::pathExists(path); }

}  // namespace

TEST_CASE(returnModeParsingAndNodeStatFormatting) {
    plat::UsbOwnReturn r = plat::kUsbOwnReturnNone;
    CHECK(plat::parseUsbOwnReturn("reset", r));
    CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnReset), static_cast<int>(r));
    CHECK(plat::parseUsbOwnReturn("chmod", r));
    CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnChmod), static_cast<int>(r));
    CHECK(plat::parseUsbOwnReturn("none", r));
    CHECK_EQ(static_cast<int>(plat::kUsbOwnReturnNone), static_cast<int>(r));
    CHECK(!plat::parseUsbOwnReturn("RESET", r));
    CHECK(!plat::parseUsbOwnReturn("", r));
    CHECK_EQ(std::string("reset"), std::string(plat::usbOwnReturnName(plat::kUsbOwnReturnReset)));
    CHECK_EQ(std::string("chmod"), std::string(plat::usbOwnReturnName(plat::kUsbOwnReturnChmod)));
    CHECK_EQ(std::string("none"), std::string(plat::usbOwnReturnName(plat::kUsbOwnReturnNone)));

    plat::UsbNodeStat st;
    st.ok = true;
    st.mode = 0600U;
    CHECK(st.isolated());
    CHECK_EQ(std::string("0600 0:0"), plat::formatUsbNodeStat(st));
    st.mode = 0660U;
    CHECK(!st.isolated());  // group-readable: a gid could open it
    st.mode = 0600U;
    st.gid = 1004U;
    CHECK(!st.isolated());
    st.gid = 0U;
    st.uid = 1025U;
    CHECK(!st.isolated());
    st.uid = 0U;
    st.mode = 0666U;
    st.gid = 1004U;
    CHECK_EQ(std::string("0666 0:1004"), plat::formatUsbNodeStat(st));
    plat::UsbNodeStat bad;
    bad.err = ENOENT;
    CHECK(!bad.isolated());
    CHECK(plat::formatUsbNodeStat(bad).find("stat failed") == 0U);
}

TEST_CASE(flagLifecycleNodeLoggingAndGiveBackModes) {
#ifndef _WIN32
    const std::string dir = makeTempDir();
    REQUIRE(!dir.empty());
    const std::string flag = dir + "/entry-carplayd-usbown";
    const std::string bmw_node = "/dev/bus/usb/003/010";
    const std::string cp_node = "/dev/bus/usb/003/011";
    CapturedLogs logs;
    plat::setLogSink(&CapturedLogs::sink, &logs);

    // reset (default): restore + one reset.
    {
        FakeNodeOps ops;
        ops.set(bmw_node, 0666U, 0U, 1004U);
        ops.set(cp_node, 0600U, 0U, 0U);
        plat::UsbOwnIsolation own;
        own.configure(flag, plat::kUsbOwnReturnReset, &ops);
        CHECK(own.enabled());
        CHECK(!own.held());

        // An arrival before any switch only records the BMW node (no flag, no log line).
        CHECK(!own.onDeviceOpened(appleDevice(bmw_node, 10U), 4U).isolated());
        CHECK(!own.held());
        CHECK(!exists(flag));
        CHECK_EQ(0666U, own.bmwNodeStat().mode);

        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        CHECK(own.held());
        CHECK(exists(flag));
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));  // idempotent
        CHECK(own.held());

        const plat::UsbNodeStat st = own.onDeviceOpened(appleDevice(cp_node, 11U), 6U);
        CHECK(st.isolated());
        CHECK(logs.contains("I usbown: /dev/bus/usb/003/011 (6 configs): node 0600 0:0 -> isolated"));
        CHECK_EQ(cp_node, own.currentNode());

        own.release("carplayd stopping", true);
        CHECK(!own.held());
        CHECK(!exists(flag));
        CHECK_EQ(1, ops.restore_calls);
        CHECK_EQ(1, ops.reset_calls);
        CHECK_EQ(0666U, ops.statNode(cp_node).mode);
        CHECK(logs.contains("restored BMW permissions 0666 0:1004"));
        CHECK(logs.contains("USBDEVFS_RESET issued"));
    }

    // chmod: restore only. Not-isolated node while held -> warning.
    {
        logs.lines.clear();
        FakeNodeOps ops;
        ops.set(bmw_node, 0666U, 0U, 1004U);
        ops.set(cp_node, 0666U, 0U, 1004U);  // rule missing / not reloaded
        plat::UsbOwnIsolation own;
        own.configure(flag, plat::kUsbOwnReturnChmod, &ops);
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        CHECK(!own.onDeviceOpened(appleDevice(cp_node, 11U), 6U).isolated());
        CHECK(logs.contains("W usbown: /dev/bus/usb/003/011 (6 configs): node 0666 0:1004 while"));
        CHECK(logs.contains("NOT isolated"));
        // The node is not ours (not 0600 root), so nothing is restored or reset.
        own.release("test", true);
        CHECK_EQ(0, ops.restore_calls);
        CHECK_EQ(0, ops.reset_calls);
        CHECK(logs.contains("(not ours): left as is"));

        ops.set(cp_node, 0600U, 0U, 0U);
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        own.onDeviceOpened(appleDevice(cp_node, 11U), 6U);
        own.release("test", true);
        CHECK_EQ(1, ops.restore_calls);
        CHECK_EQ(0, ops.reset_calls);
        CHECK(logs.contains("usb_own_return=chmod"));
    }

    // none / give_back=false / node gone / reset failure / restore failure.
    {
        logs.lines.clear();
        FakeNodeOps ops;
        ops.set(bmw_node, 0666U, 0U, 1004U);
        ops.set(cp_node, 0600U, 0U, 0U);
        plat::UsbOwnIsolation own;
        own.configure(flag, plat::kUsbOwnReturnNone, &ops);
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        own.onDeviceOpened(appleDevice(cp_node, 11U), 6U);
        own.release("none", true);
        CHECK_EQ(0, ops.restore_calls);
        CHECK_EQ(0, ops.reset_calls);
        CHECK(logs.contains("usb_own_return=none"));

        own.configure(flag, plat::kUsbOwnReturnReset, &ops);
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        own.onDeviceOpened(appleDevice(cp_node, 11U), 6U);
        own.release("no give back", false);
        CHECK(!exists(flag));
        CHECK_EQ(0, ops.restore_calls);

        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        own.onDeviceOpened(appleDevice("/dev/bus/usb/003/099", 99U), 6U);  // unplugged since
        own.release("gone", true);
        CHECK_EQ(0, ops.restore_calls);
        CHECK(logs.contains("nothing to give back"));

        ops.reset_ok = false;
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        own.onDeviceOpened(appleDevice(cp_node, 11U), 6U);
        own.release("reset fails", true);
        CHECK_EQ(1, ops.restore_calls);
        CHECK_EQ(1, ops.reset_calls);
        CHECK(logs.contains("USBDEVFS_RESET failed: USBDEVFS_RESET: injected; replug"));

        ops.restore_ok = false;
        ops.reset_ok = true;
        ops.set(cp_node, 0600U, 0U, 0U);
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        own.onDeviceOpened(appleDevice(cp_node, 11U), 6U);
        own.release("restore fails", true);
        CHECK(logs.contains("restoring BMW permissions 0666 0:1004 failed: chown: injected"));
        CHECK_EQ(2, ops.reset_calls);  // the reset still re-enumerates under BMW's rules
    }

    // Phone arrived already in CarPlay mode: protected from the configuration switch on, and
    // the BMW permissions stay unknown -> no restore, reset still issued.
    {
        logs.lines.clear();
        FakeNodeOps ops;
        ops.set(cp_node, 0600U, 0U, 0U);
        plat::UsbOwnIsolation own;
        own.configure(flag, plat::kUsbOwnReturnReset, &ops);
        own.beforeConfigurationSwitch(appleDevice(cp_node, 11U));
        CHECK(own.held());
        own.release("test", true);
        CHECK_EQ(0, ops.restore_calls);
        CHECK_EQ(1, ops.reset_calls);
        CHECK(logs.contains("BMW permissions unknown"));
    }

    // Same, but the bus root hub node exists: BMW's MODE=0666 with the hub's owner/group.
    {
        logs.lines.clear();
        FakeNodeOps ops;
        ops.set(cp_node, 0600U, 0U, 0U);
        ops.set("/dev/bus/usb/003/001", 0664U, 0U, 1004U);
        plat::UsbOwnIsolation own;
        own.configure(flag, plat::kUsbOwnReturnChmod, &ops);
        own.beforeConfigurationSwitch(appleDevice(cp_node, 11U));
        own.release("test", true);
        CHECK_EQ(1, ops.restore_calls);
        CHECK_EQ(0666U, ops.statNode(cp_node).mode);
        CHECK_EQ(1004U, ops.statNode(cp_node).gid);
        CHECK(logs.contains("restored BMW permissions 0666 0:1004 (from /dev/bus/usb/003/001 group"));
    }

    // Disabled (usb_own_isolate=0): never touches the flag or the nodes.
    {
        FakeNodeOps ops;
        ops.set(bmw_node, 0666U, 0U, 1004U);
        plat::UsbOwnIsolation own;
        own.configure(std::string(), plat::kUsbOwnReturnReset, &ops);
        CHECK(!own.enabled());
        own.beforeModeSwitch(appleDevice(bmw_node, 10U));
        own.beforeConfigurationSwitch(appleDevice(bmw_node, 10U));
        CHECK(!own.onDeviceOpened(appleDevice(bmw_node, 10U), 4U).ok);
        own.release("test", true);
        CHECK(!own.held());
        CHECK(!exists(flag));
        CHECK_EQ(0, ops.restore_calls + ops.reset_calls);
    }

    // Destructor = daemon exit: flag removed, device given back.
    {
        FakeNodeOps ops;
        ops.set(bmw_node, 0666U, 0U, 1004U);
        ops.set(cp_node, 0600U, 0U, 0U);
        {
            plat::UsbOwnIsolation own;
            own.configure(flag, plat::kUsbOwnReturnReset, &ops);
            own.beforeModeSwitch(appleDevice(bmw_node, 10U));
            own.onDeviceOpened(appleDevice(cp_node, 11U), 6U);
            CHECK(exists(flag));
        }
        CHECK(!exists(flag));
        CHECK_EQ(1, ops.reset_calls);
    }

    // Stale flag from a crashed carplayd is removed at startup (tag "usbown").
    {
        logs.lines.clear();
        const std::string stale = "pid=999999 mono_ms=1 stale\n";
        REQUIRE(plat::writeFileAtomic(flag, reinterpret_cast<const uint8_t*>(stale.data()),
                                      stale.size()));
        CHECK(plat::UsbConfigHold::removeStale(flag, "carplayd startup", "usbown"));
        CHECK(!exists(flag));
        CHECK(logs.contains("W usbown: removed stale hold flag"));
    }

    plat::setLogSink(NULL, NULL);
    rmdir(dir.c_str());
#endif
}

TEST_CASE(posixNodeOpsOnRegularFile) {
#ifdef __linux__
    const std::string dir = makeTempDir();
    REQUIRE(!dir.empty());
    const std::string path = dir + "/node";
    const std::string text = "x";
    REQUIRE(plat::writeFileAtomic(path, reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    plat::PosixUsbNodeOps ops;
    std::string err;
    REQUIRE(ops.restoreNode(path, static_cast<unsigned>(getuid()), static_cast<unsigned>(getgid()),
                            0640U, err));
    const plat::UsbNodeStat st = ops.statNode(path);
    CHECK(st.ok);
    CHECK_EQ(0640U, st.mode);
    CHECK_EQ(static_cast<unsigned>(getuid()), st.uid);
    // USBDEVFS_RESET on a regular file fails cleanly (ENOTTY), never blocks.
    CHECK(!ops.resetNode(path, err));
    CHECK(err.find("USBDEVFS_RESET") != std::string::npos);
    CHECK(!ops.resetNode(dir + "/missing", err));
    CHECK(err.find("open") == 0U);
    CHECK(!ops.statNode(dir + "/missing").ok);
    unlink(path.c_str());
    rmdir(dir.c_str());
#endif
}

TEST_CASE(deployedUdevRuleCarriesBothFlagRules) {
    std::vector<uint8_t> raw;
    REQUIRE(plat::readFileBounded("scripts/deploy/99-ipod_entrycarplay-usbcfg.rules", 16384U, raw) ==
            plat::kFileReadOk);
    const std::string text(raw.begin(), raw.end());
    std::vector<std::string> rules;
    size_t pos = 0U;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string line = text.substr(pos, end - pos);
        if (!line.empty() && line[0] != '#') {
            rules.push_back(line);
        }
        pos = end + 1U;
    }
    REQUIRE(rules.size() == 2U);
    // 1. Unchanged Visit 6 hold rule.
    CHECK(rules[0].find("TEST==\"/run/entry-carplayd-usbcfg-hold\", RUN=\"/bin/bash -c 'exit 0'\"") !=
          std::string::npos);
    // 2. Ownership rule: device events only, final 0600 root:root, gated by the flag.
    const std::string& own = rules[1];
    CHECK(own.find("ACTION==\"add|change\"") == 0U);
    CHECK(own.find("ENV{DEVTYPE}==\"usb_device\"") != std::string::npos);
    CHECK(own.find("ATTR{idVendor}==\"05ac\"") != std::string::npos);
    CHECK(own.find("ATTR{idProduct}==\"12[0-9a][0-9a-f]\"") != std::string::npos);
    CHECK(own.find(std::string("TEST==\"") + plat::usb_own::kFlagFile + "\"") != std::string::npos);
    CHECK(own.find(plat::usb_own::kRuleMarker) != std::string::npos);
    CHECK(own.find("OWNER:=\"root\", GROUP:=\"root\", MODE:=\"0600\"") != std::string::npos);
    CHECK(own.find("RUN") == std::string::npos);  // never changes BMW's RUN list
}

int main() { return test_support::runAll("test_usb_own_isolate"); }
