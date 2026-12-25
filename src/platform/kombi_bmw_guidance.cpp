// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/evo_bmw_guidance.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Asks the BMW navigation over D-Bus whether it is guiding (one method call).
#include "carplay/platform/kombi_bmw_guidance.hpp"

#ifndef _WIN32
#include <dlfcn.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "carplay/platform/alps_spp.hpp"

namespace carplay {
namespace platform {
namespace kombi {

#ifndef _WIN32

namespace {
// Names, path and the "b" reply as the source project observed them on the car's session bus.
const char* const kDest = "com.bmw.navigation.guiding.Guiding.MainInstance";
const char* const kPath = "/com/bmw/navigation/guiding/Guiding/MainInstance";
const char* const kIface = "com.bmw.navigation.guiding.Guiding";
const char* const kGetter = "getGuidanceActiveAttribute";
const char* const kSessionBus = "unix:path=/tmp/session_bus_socket";
const int kTimeoutMs = 1000;
const int kTypeBoolean = static_cast<int>('b');

// What DbusApi leaves out.
typedef DbusConnection* (*OpenPrivateFn)(const char* address, DbusErrorRaw* error);
typedef dbus_bool_raw (*BusRegisterFn)(DbusConnection* conn, DbusErrorRaw* error);
typedef dbus_bool_raw (*IsConnectedFn)(DbusConnection* conn);
typedef DbusMessage* (*PopMessageFn)(DbusConnection* conn);

DbusApi g_api;
void* g_lib = NULL;
bool g_loadTried = false;
OpenPrivateFn g_openPrivate = NULL;
BusRegisterFn g_busRegister = NULL;
IsConnectedFn g_isConnected = NULL;
PopMessageFn g_popMessage = NULL;
DbusConnection* g_conn = NULL;

template <typename Fn>
bool resolve(const char* name, Fn& out) {
    void* const sym = dlsym(g_lib, name);
    memcpy(&out, &sym, sizeof(out));
    return sym != NULL;
}

bool loadOnce() {
    if (!g_loadTried) {
        g_loadTried = true;
        if (loadDbusApi(g_api, &g_lib) &&
            !(resolve("dbus_connection_open_private", g_openPrivate) && resolve("dbus_bus_register", g_busRegister) &&
              resolve("dbus_connection_get_is_connected", g_isConnected) &&
              resolve("dbus_connection_pop_message", g_popMessage))) {
            unloadDbusLibrary(g_lib);
            g_lib = NULL;
        }
        if (g_lib != NULL) {
            g_api.threads_init_default();
        }
    }
    return g_lib != NULL;
}

void drainQueued() {
    while (DbusMessage* queued = g_popMessage(g_conn)) {
        g_api.message_unref(queued);
    }
}

bool openBus() {
    if (g_conn != NULL && g_isConnected(g_conn)) {
        return true;
    }
    closeBmwGuidance();
    DbusErrorRaw e;
    g_api.error_init(&e);
    g_conn = g_openPrivate(kSessionBus, &e);
    if (g_conn != NULL) {
        // Set before registering, so that a disconnect never ends the daemon.
        g_api.connection_set_exit_on_disconnect(g_conn, 0U);
        if (!g_busRegister(g_conn, &e)) {
            closeBmwGuidance();
        }
    }
    g_api.error_free(&e);
    if (g_conn == NULL) {
        return false;
    }
    drainQueued();
    return true;
}
}  // namespace

void closeBmwGuidance() {
    if (g_conn != NULL) {
        g_api.connection_close(g_conn);
        g_api.connection_unref(g_conn);
        g_conn = NULL;
    }
}

int probeBmwGuidance() {
    if (!loadOnce() || !openBus()) {
        return -1;
    }
    DbusMessage* const call = g_api.message_new_method_call(kDest, kPath, kIface, kGetter);
    if (call == NULL) {
        return -1;
    }
    DbusErrorRaw e;
    g_api.error_init(&e);
    DbusMessage* const reply = g_api.connection_send_with_reply_and_block(g_conn, call, kTimeoutMs, &e);
    g_api.message_unref(call);
    int result = -1;
    if (reply != NULL) {
        DbusMessageIterRaw it;
        memset(&it, 0, sizeof(it));
        if (g_api.message_iter_init(reply, &it) && g_api.message_iter_get_arg_type(&it) == kTypeBoolean) {
            dbus_bool_raw value = 0U;
            g_api.message_iter_get_basic(&it, &value);
            result = value ? 1 : 0;
        }
        g_api.message_unref(reply);
    } else if (e.name != NULL && (strcmp(e.name, "org.freedesktop.DBus.Error.ServiceUnknown") == 0 ||
                                  strcmp(e.name, "org.freedesktop.DBus.Error.NameHasNoOwner") == 0)) {
        result = 0;  // nobody there who could guide
    }
    g_api.error_free(&e);
    drainQueued();
    return result;
}

#else

int probeBmwGuidance() {
    return -1;
}
void closeBmwGuidance() {}

#endif

}  // namespace kombi
}  // namespace platform
}  // namespace carplay
