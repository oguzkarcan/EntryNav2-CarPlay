#include "carplay/platform/usb_presence.hpp"

#include <string>
#include <vector>

#ifndef _WIN32
#include <dirent.h>
#endif

#include "carplay/platform/file_util.hpp"

namespace carplay {
namespace platform {

namespace {

std::string readSmallAttr(const std::string& path) {
    std::vector<uint8_t> raw;
    if (readFileBounded(path, 64U, raw) != kFileReadOk) {
        return std::string();
    }
    std::string s(raw.begin(), raw.end());
    while (!s.empty() && (s[s.size() - 1U] == '\n' || s[s.size() - 1U] == '\r' ||
                          s[s.size() - 1U] == ' ')) {
        s.erase(s.size() - 1U);
    }
    return s;
}

/// "1-1", "3-1.2": a device port, not a root hub ("usb3") or an interface ("3-1:2.0").
bool isPortName(const std::string& name) {
    if (name.empty() || name[0] < '0' || name[0] > '9') {
        return false;
    }
    bool dash = false;
    for (size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '-') {
            dash = true;
        } else if (c != '.' && (c < '0' || c > '9')) {
            return false;
        }
    }
    return dash;
}

}  // namespace

SysfsUsbPresenceProbe::SysfsUsbPresenceProbe(const std::string& sysfs_devices_root)
    : root_(sysfs_devices_root) {}

std::string SysfsUsbPresenceProbe::appleDeviceSignature() {
#ifdef _WIN32
    return std::string();
#else
    DIR* dir = opendir(root_.c_str());
    if (dir == NULL) {
        return std::string();
    }
    std::string best_port;
    std::string best_sig;
    for (;;) {
        struct dirent* e = readdir(dir);
        if (e == NULL) {
            break;
        }
        const std::string name(e->d_name);
        if (!isPortName(name)) {
            continue;
        }
        const std::string base = joinPath(root_, name);
        if (readSmallAttr(joinPath(base, "idVendor")) != "05ac") {
            continue;
        }
        if (readSmallAttr(joinPath(base, "removable")) == "fixed") {
            continue;
        }
        if (!best_port.empty() && name > best_port) {
            continue;
        }
        best_port = name;
        best_sig = name + "@" + readSmallAttr(joinPath(base, "busnum")) + "/" +
                   readSmallAttr(joinPath(base, "devnum"));
    }
    closedir(dir);
    return best_sig;
#endif
}

}  // namespace platform
}  // namespace carplay
