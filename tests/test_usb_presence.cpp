// alpha.11: sysfs Apple USB presence signature used by the wired fast re-attach.
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/usb_presence.hpp"
#include "test_support.hpp"

#include <string>

#ifndef _WIN32
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace plat = carplay::platform;

namespace {

#ifndef _WIN32
void writeAttr(const std::string& dir, const char* name, const char* value) {
    const std::string v = std::string(value) + "\n";
    plat::writeFileAtomic(plat::joinPath(dir, name), reinterpret_cast<const uint8_t*>(v.data()),
                          v.size());
}

std::string makeDevice(const std::string& root, const char* port, const char* vid,
                       const char* busnum, const char* devnum, const char* removable) {
    const std::string d = plat::joinPath(root, port);
    mkdir(d.c_str(), 0700);
    writeAttr(d, "idVendor", vid);
    writeAttr(d, "busnum", busnum);
    writeAttr(d, "devnum", devnum);
    if (removable != NULL) {
        writeAttr(d, "removable", removable);
    }
    return d;
}

void removeDevice(const std::string& d) {
    const char* names[] = {"idVendor", "busnum", "devnum", "removable"};
    for (size_t i = 0; i < 4U; ++i) {
        unlink(plat::joinPath(d, names[i]).c_str());
    }
    rmdir(d.c_str());
}
#endif

}  // namespace

TEST_CASE(appleSignatureFromSysfsTree) {
#ifndef _WIN32
    char tmpl[] = "/tmp/carplay_presence_XXXXXX";
    char* r = mkdtemp(tmpl);
    REQUIRE(r != NULL);
    const std::string root(r);
    plat::SysfsUsbPresenceProbe probe(root);
    CHECK_EQ(std::string(), probe.appleDeviceSignature());

    // Root hub, an interface directory, a non-Apple device and a fixed Apple chip are ignored.
    const std::string hub = makeDevice(root, "usb3", "1d6b", "3", "1", NULL);
    const std::string kbd = makeDevice(root, "1-1", "046d", "1", "2", "removable");
    const std::string fixed = makeDevice(root, "2-1", "05ac", "2", "2", "fixed");
    mkdir(plat::joinPath(root, "3-1:2.0").c_str(), 0700);
    CHECK_EQ(std::string(), probe.appleDeviceSignature());

    const std::string phone = makeDevice(root, "3-1", "05ac", "3", "80", "removable");
    CHECK_EQ(std::string("3-1@3/80"), probe.appleDeviceSignature());
    // Re-enumeration changes devnum -> a different signature.
    writeAttr(phone, "devnum", "83");
    CHECK_EQ(std::string("3-1@3/83"), probe.appleDeviceSignature());
    // Unknown "removable" (older kernels) still counts; the lowest port name wins.
    const std::string second = makeDevice(root, "3-2", "05ac", "3", "90", NULL);
    CHECK_EQ(std::string("3-1@3/83"), probe.appleDeviceSignature());
    removeDevice(phone);
    CHECK_EQ(std::string("3-2@3/90"), probe.appleDeviceSignature());

    removeDevice(second);
    removeDevice(hub);
    removeDevice(kbd);
    removeDevice(fixed);
    rmdir(plat::joinPath(root, "3-1:2.0").c_str());
    rmdir(root.c_str());
    plat::SysfsUsbPresenceProbe missing("/nonexistent/sys/bus/usb/devices");
    CHECK_EQ(std::string(), missing.appleDeviceSignature());
#endif
}

int main() { return test_support::runAll("test_usb_presence"); }
