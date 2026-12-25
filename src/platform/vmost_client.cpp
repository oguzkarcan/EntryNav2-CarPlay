#include "carplay/platform/vmost_client.hpp"

#include <string.h>

#ifndef _WIN32
#include <dlfcn.h>
#include <sys/stat.h>
#endif

namespace carplay {
namespace platform {

const char kVmostLibrary[] = "libvmostclient.so.1";
const char kVmostLibraryAbsolutePath[] = "/usr/local/lib/libvmostclient.so.1";

const char* const kVmostFunctions[] = {
    "vmostConnect",
    "vmostFblockShadowRegister",
    "vmostFblockShadowDeregister",
    "vmostFileDescriptorGet",
    "vmostProcessMessages",
    "vmostDisconnect",
    "vmostMostMsgSend"
};

namespace {

std::string g_test_socket;
std::string g_test_library;

#ifndef _WIN32
bool isSocketPath(const char* path) {
    if (path == NULL || *path == '\0') {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

bool daemonPresent() {
    if (!g_test_socket.empty()) {
        return isSocketPath(g_test_socket.c_str());
    }
    return isSocketPath("/var/run/vmost_sockstream") || isSocketPath("/tmp/vmost_sockstream");
}

template <typename Fn>
bool resolveSymbol(void* lib, const char* name, Fn& fn) {
    if (sizeof(Fn) != sizeof(void*)) {
        return false;
    }
    void* p = dlsym(lib, name);
    if (p == NULL) {
        fn = NULL;
        return false;
    }
    memcpy(&fn, &p, sizeof(p));
    return true;
}
#endif

}  // namespace

bool isVmostDaemonPresent() {
#ifdef _WIN32
    return false;
#else
    return daemonPresent();
#endif
}

void setVmostForTest(const char* socket_path, const char* library_path) {
    g_test_socket = socket_path != NULL ? socket_path : "";
    g_test_library = library_path != NULL ? library_path : "";
}

const char* mostErrorCodeName(uint8_t code) {
    // MOST Specification, "Error codes" of the Error / ErrorAck OpTypes.
    switch (code) {
    case 0x01U: return "FBlockID not available";
    case 0x02U: return "InstID not available";
    case 0x03U: return "FktID not available";
    case 0x04U: return "OPType not available";
    case 0x05U: return "invalid length";
    case 0x06U: return "parameter wrong/out of range";
    case 0x07U: return "parameter not available";
    case 0x0BU: return "device malfunction";
    case 0x0CU: return "segmentation error";
    case 0x20U: return "function specific";
    case 0x40U: return "busy";
    case 0x41U: return "not available";
    case 0x42U: return "processing error";
    case 0x43U: return "method aborted";
    default: return NULL;
    }
}

bool parseVmostMsg(const void* msg, VmostMsgView& out) {
    if (msg == NULL) {
        return false;
    }
    const uint8_t* b = static_cast<const uint8_t*>(msg);
    memcpy(&out.addr, b + 0, sizeof(out.addr));
    out.fblock = b[2];
    out.inst = b[3];
    memcpy(&out.fkt, b + 4, sizeof(out.fkt));
    memcpy(&out.op, b + 8, sizeof(out.op));
    memcpy(&out.len, b + 12, sizeof(out.len));
    memcpy(&out.data, b + 16, sizeof(out.data));
    if (out.len > 4096U || (out.len > 0U && out.data == NULL) || out.op > 0xFU) {
        return false;
    }
    return true;
}

void buildVmostGet(VmostMsgOut& m,
                   uint8_t fblock,
                   uint8_t inst,
                   uint16_t fkt,
                   const uint8_t* data,
                   uint16_t len) {
    memset(&m, 0, sizeof(m));
    m.addr = 0xFFFFU;
    m.fblock = fblock;
    m.inst = inst;
    m.fkt = fkt;
    m.op = kMostOpGet;
    m.len = len;
    m.data = data;
    m.channel = 0U;
}

void buildVmostSet(VmostMsgOut& m,
                   uint8_t fblock,
                   uint8_t inst,
                   uint16_t fkt,
                   const uint8_t* data,
                   uint16_t len) {
    buildVmostGet(m, fblock, inst, fkt, data, len);
    m.op = kMostOpSet;
}

void buildVmostStartResultAck(VmostMsgOut& m,
                              uint8_t fblock,
                              uint8_t inst,
                              uint16_t fkt,
                              const uint8_t* data,
                              uint16_t len) {
    memset(&m, 0, sizeof(m));
    m.addr = 0xFFFFU;
    m.fblock = fblock;
    m.inst = inst;
    m.fkt = fkt;
    m.op = kMostOpStartResultAck;
    m.len = len;
    m.data = data;
    m.channel = 0U;
}

VmostClient::VmostClient()
    : connect(NULL),
      shadowRegister(NULL),
      shadowDeregister(NULL),
      fileDescriptorGet(NULL),
      processMessages(NULL),
      disconnect(NULL),
      send(NULL),
      fblockRegister(NULL),
      fblockDeregister(NULL),
      packetizerFlush(NULL),
      lib_(NULL),
      has_override_(false) {}

VmostClient::~VmostClient() {
    // Intentionally does not dlclose() automatically on destruction: libvmostclient.so.1 keeps
    // GLib static state across the process lifetime unless unload() is called explicitly.
}

void VmostClient::clearFunctions() {
    connect = NULL;
    shadowRegister = NULL;
    shadowDeregister = NULL;
    fileDescriptorGet = NULL;
    processMessages = NULL;
    disconnect = NULL;
    send = NULL;
    fblockRegister = NULL;
    fblockDeregister = NULL;
    packetizerFlush = NULL;
}

void VmostClient::setApiOverride(const VmostApi* api) {
    if (api == NULL) {
        has_override_ = false;
        override_api_ = VmostApi();
    } else {
        has_override_ = true;
        override_api_ = *api;
    }
}

VmostClient::Load VmostClient::load() {
    error_.clear();
    clearFunctions();

    if (has_override_) {
        if (!override_api_.complete()) {
            error_ = "incomplete test VmostApi override";
            return kNoSymbols;
        }
        connect = override_api_.connect;
        shadowRegister = override_api_.shadowRegister;
        shadowDeregister = override_api_.shadowDeregister;
        fileDescriptorGet = override_api_.fileDescriptorGet;
        processMessages = override_api_.processMessages;
        disconnect = override_api_.disconnect;
        send = override_api_.send;
        fblockRegister = override_api_.fblockRegister;
        fblockDeregister = override_api_.fblockDeregister;
        packetizerFlush = override_api_.packetizerFlush;
        return kLoaded;
    }

#ifdef _WIN32
    error_ = "vmostd IPC is not available on Windows";
    return kNoDaemon;
#else
    if (!daemonPresent()) {
        return kNoDaemon;
    }
    const char* path = !g_test_library.empty() ? g_test_library.c_str() : kVmostLibrary;
    // The handle is never dlclose'd (GLib static state), so a retry after a
    // failed start must reuse it instead of taking another reference.
    if (lib_ == NULL) {
        lib_ = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }
    if (lib_ == NULL && g_test_library.empty()) {
        // alpha.9: the library lives in /usr/local/lib, which is not in the loader's default
        // path (Visit 1: vmostctl failed rc=127 without LD_LIBRARY_PATH). The service and the
        // HMI launcher export LD_LIBRARY_PATH; a manual run or a helper with a scrubbed
        // environment falls back to the absolute path.
        const char* why = dlerror();
        error_ = why != NULL ? why : "";
        lib_ = dlopen(kVmostLibraryAbsolutePath, RTLD_NOW | RTLD_LOCAL);
    }
    if (lib_ == NULL) {
        const char* why = dlerror();
        if (why != NULL) {
            error_ = error_.empty() ? std::string(why) : (error_ + "; " + why);
        }
        return kNoLibrary;
    }
    error_.clear();

    bool complete = resolveSymbol(lib_, kVmostFunctions[0], connect);
    complete &= resolveSymbol(lib_, kVmostFunctions[1], shadowRegister);
    complete &= resolveSymbol(lib_, kVmostFunctions[2], shadowDeregister);
    complete &= resolveSymbol(lib_, kVmostFunctions[3], fileDescriptorGet);
    complete &= resolveSymbol(lib_, kVmostFunctions[4], processMessages);
    complete &= resolveSymbol(lib_, kVmostFunctions[5], disconnect);
    complete &= resolveSymbol(lib_, kVmostFunctions[6], send);
    if (!complete) {
        unload();
        return kNoSymbols;
    }
    resolveSymbol(lib_, "vmostFblockRegister", fblockRegister);
    resolveSymbol(lib_, "vmostFblockDeregister", fblockDeregister);
    resolveSymbol(lib_, "vmostMostPacketizerFlush", packetizerFlush);
    return kLoaded;
#endif
}

void VmostClient::unload() {
    clearFunctions();
#ifndef _WIN32
    if (lib_ != NULL) {
        dlclose(lib_);
        lib_ = NULL;
    }
#endif
}

}  // namespace platform
}  // namespace carplay
