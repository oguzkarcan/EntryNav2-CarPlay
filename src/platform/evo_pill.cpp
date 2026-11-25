// Derived from EntryNav2-Android-Auto 0.13.0-rc.6 platform/evo_pill.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include "carplay/platform/evo_pill.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/volume_pill.hpp"

namespace carplay {
namespace platform {

#ifndef _WIN32

namespace {

struct wl_proxy;
struct wl_display;

// Only the first field is read; full interface definitions come from the car's libraries.
struct WlInterface {
    const char* name;
};

// Wayland 1.x / ivi-application request opcodes (car's libwayland-client predates marshal_flags).
static const uint32_t kDisplayGetRegistry = 1U;
static const uint32_t kRegistryBind = 0U;
static const uint32_t kCompositorCreateSurface = 0U;
static const uint32_t kShmCreatePool = 0U;
static const uint32_t kPoolCreateBuffer = 0U;
static const uint32_t kPoolDestroy = 1U;
static const uint32_t kBufferDestroy = 0U;
static const uint32_t kSurfaceDestroy = 0U;
static const uint32_t kSurfaceAttach = 1U;
static const uint32_t kSurfaceDamage = 2U;
static const uint32_t kSurfaceCommit = 6U;
static const uint32_t kIviApplicationSurfaceCreate = 0U;
static const uint32_t kIviSurfaceDestroy = 0U;
static const uint32_t kShmFormatArgb8888 = 0U;

template <typename T>
bool loadDlsym(void* handle, const char* symbol, T& out) {
    (void)dlerror();
    void* p = dlsym(handle, symbol);
    const char* err = dlerror();
    if (err != NULL || p == NULL) {
        out = NULL;
        return false;
    }
    memcpy(&out, &p, sizeof(out));
    return true;
}

void setCloexec(int fd) {
    if (fd < 0) {
        return;
    }
    const int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void setNonblock(int fd) {
    if (fd < 0) {
        return;
    }
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

}  // namespace

struct EvoPill::Wayland {
    void* wl_lib_;
    void* ivi_lib_;

    wl_display* (*connect)(const char*);
    void (*disconnect)(wl_display*);
    int (*roundtrip)(wl_display*);
    int (*dispatch)(wl_display*);
    int (*flush)(wl_display*);
    int (*getFd)(wl_display*);
    void (*marshal)(wl_proxy*, uint32_t, ...);
    wl_proxy* (*construct)(wl_proxy*, uint32_t, const WlInterface*, ...);
    int (*addListener)(wl_proxy*, void (**)(void), void*);
    void (*destroy)(wl_proxy*);

    const WlInterface* registry_i;
    const WlInterface* compositor_i;
    const WlInterface* surface_i;
    const WlInterface* shm_i;
    const WlInterface* pool_i;
    const WlInterface* buffer_i;
    const WlInterface* ivi_app_i;
    const WlInterface* ivi_surface_i;

    wl_display* display;
    wl_proxy* registry;
    wl_proxy* compositor;
    wl_proxy* shm;
    wl_proxy* ivi_app;
    wl_proxy* surface;
    wl_proxy* ivi_surface;
    wl_proxy* pool;
    wl_proxy* buffers[2];
    bool busy[2];
    int last_committed;
    uint32_t* pixels;
    size_t mapped;

    Wayland()
        : wl_lib_(NULL),
          ivi_lib_(NULL),
          connect(NULL),
          disconnect(NULL),
          roundtrip(NULL),
          dispatch(NULL),
          flush(NULL),
          getFd(NULL),
          marshal(NULL),
          construct(NULL),
          addListener(NULL),
          destroy(NULL),
          registry_i(NULL),
          compositor_i(NULL),
          surface_i(NULL),
          shm_i(NULL),
          pool_i(NULL),
          buffer_i(NULL),
          ivi_app_i(NULL),
          ivi_surface_i(NULL),
          display(NULL),
          registry(NULL),
          compositor(NULL),
          shm(NULL),
          ivi_app(NULL),
          surface(NULL),
          ivi_surface(NULL),
          pool(NULL),
          last_committed(0),
          pixels(NULL),
          mapped(0U) {
        buffers[0] = NULL;
        buffers[1] = NULL;
        busy[0] = false;
        busy[1] = false;
    }

    bool load() {
        int flags = RTLD_NOW | RTLD_LOCAL;
#ifdef RTLD_NODELETE
        flags |= RTLD_NODELETE;
#endif
        wl_lib_ = dlopen("libwayland-client.so.0", flags);
        if (wl_lib_ == NULL) {
            CARPLAY_LOG_WARN("pill", "libwayland-client.so.0 missing (%s): volume pill disabled",
                             dlerror());
            return false;
        }
        ivi_lib_ = dlopen("libivi-application.so.0", flags);
        if (ivi_lib_ == NULL) {
            CARPLAY_LOG_WARN("pill", "libivi-application.so.0 missing (%s): volume pill disabled",
                             dlerror());
            unloadLibs();
            return false;
        }
        const bool ok =
            loadDlsym(wl_lib_, "wl_display_connect", connect) &&
            loadDlsym(wl_lib_, "wl_display_disconnect", disconnect) &&
            loadDlsym(wl_lib_, "wl_display_roundtrip", roundtrip) &&
            loadDlsym(wl_lib_, "wl_display_dispatch", dispatch) &&
            loadDlsym(wl_lib_, "wl_display_flush", flush) &&
            loadDlsym(wl_lib_, "wl_display_get_fd", getFd) &&
            loadDlsym(wl_lib_, "wl_proxy_marshal", marshal) &&
            loadDlsym(wl_lib_, "wl_proxy_marshal_constructor", construct) &&
            loadDlsym(wl_lib_, "wl_proxy_add_listener", addListener) &&
            loadDlsym(wl_lib_, "wl_proxy_destroy", destroy) &&
            loadDlsym(wl_lib_, "wl_registry_interface", registry_i) &&
            loadDlsym(wl_lib_, "wl_compositor_interface", compositor_i) &&
            loadDlsym(wl_lib_, "wl_surface_interface", surface_i) &&
            loadDlsym(wl_lib_, "wl_shm_interface", shm_i) &&
            loadDlsym(wl_lib_, "wl_shm_pool_interface", pool_i) &&
            loadDlsym(wl_lib_, "wl_buffer_interface", buffer_i) &&
            loadDlsym(ivi_lib_, "ivi_application_interface", ivi_app_i) &&
            loadDlsym(ivi_lib_, "ivi_surface_interface", ivi_surface_i);
        if (!ok) {
            CARPLAY_LOG_WARN("pill", "Wayland/IVI symbols missing: volume pill disabled");
            unloadLibs();
        }
        return ok;
    }

    void unloadLibs() {
        if (ivi_lib_ != NULL) {
            dlclose(ivi_lib_);
            ivi_lib_ = NULL;
        }
        if (wl_lib_ != NULL) {
            dlclose(wl_lib_);
            wl_lib_ = NULL;
        }
    }

    static void onGlobal(void* data, wl_proxy* reg, uint32_t name, const char* iface, uint32_t) {
        Wayland* w = static_cast<Wayland*>(data);
        if (iface == NULL) {
            return;
        }
        const WlInterface* want = NULL;
        wl_proxy** slot = NULL;
        if (strcmp(iface, "wl_compositor") == 0) {
            want = w->compositor_i;
            slot = &w->compositor;
        } else if (strcmp(iface, "wl_shm") == 0) {
            want = w->shm_i;
            slot = &w->shm;
        } else if (strcmp(iface, "ivi_application") == 0) {
            want = w->ivi_app_i;
            slot = &w->ivi_app;
        }
        if (slot != NULL && *slot == NULL) {
            *slot = w->construct(reg, kRegistryBind, want, name, want->name, 1U, NULL);
        }
    }

    static void onGlobalRemove(void*, wl_proxy*, uint32_t) {}

    static void onRelease(void* data, wl_proxy* buffer) {
        Wayland* w = static_cast<Wayland*>(data);
        for (int i = 0; i < 2; ++i) {
            if (w->buffers[i] == buffer) {
                w->busy[i] = false;
            }
        }
    }

    bool open(uint32_t surface_id) {
        display = connect(NULL);
        if (display == NULL) {
            CARPLAY_LOG_WARN("pill", "Wayland compositor refused connection: volume pill disabled");
            return false;
        }
        registry = construct(reinterpret_cast<wl_proxy*>(display), kDisplayGetRegistry,
                             registry_i, NULL);
        static void (*const kRegistryListener[2])(void) = {
            reinterpret_cast<void (*)(void)>(&onGlobal),
            reinterpret_cast<void (*)(void)>(&onGlobalRemove)
        };
        if (registry == NULL ||
            addListener(registry, const_cast<void (**)(void)>(kRegistryListener), this) != 0 ||
            roundtrip(display) < 0 || roundtrip(display) < 0) {
            CARPLAY_LOG_WARN("pill", "Wayland registry roundtrip failed: volume pill disabled");
            return false;
        }
        if (compositor == NULL || shm == NULL || ivi_app == NULL) {
            CARPLAY_LOG_WARN("pill", "Wayland compositor missing %s: volume pill disabled",
                             compositor == NULL ? "wl_compositor"
                                                : (shm == NULL ? "wl_shm" : "ivi_application"));
            return false;
        }
        surface = construct(compositor, kCompositorCreateSurface, surface_i, NULL);
        ivi_surface = (surface != NULL)
                          ? construct(ivi_app, kIviApplicationSurfaceCreate, ivi_surface_i,
                                      surface_id, surface, NULL)
                          : NULL;
        if (ivi_surface == NULL || !makeBuffers()) {
            return false;
        }
        return roundtrip(display) >= 0;
    }

    bool makeBuffers() {
        const size_t one = static_cast<size_t>(pill::kWidth) *
                           static_cast<size_t>(pill::kHeight) * 4U;
        mapped = one * 2U;
        const char* dir = getenv("XDG_RUNTIME_DIR");
        if (dir == NULL || dir[0] == '\0') {
            dir = "/tmp";
        }
        char tmpl[256];
        const int n = snprintf(tmpl, sizeof(tmpl), "%s/entry-carplayd-pill-XXXXXX", dir);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(tmpl)) {
            return false;
        }
        const int fd = mkstemp(tmpl);
        if (fd < 0) {
            CARPLAY_LOG_WARN("pill", "mkstemp(%s) failed (%s): volume pill disabled",
                             tmpl, strerror(errno));
            return false;
        }
        setCloexec(fd);
        (void)unlink(tmpl);
        void* p = (ftruncate(fd, static_cast<off_t>(mapped)) == 0)
                      ? mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)
                      : MAP_FAILED;
        if (p == MAP_FAILED) {
            ::close(fd);
            CARPLAY_LOG_WARN("pill", "mmap(%zu) failed: volume pill disabled", mapped);
            return false;
        }
        pixels = static_cast<uint32_t*>(p);
        memset(pixels, 0, mapped);
        pool = construct(shm, kShmCreatePool, pool_i, NULL, fd, static_cast<int32_t>(mapped));
        ::close(fd);
        if (pool == NULL) {
            return false;
        }
        static void (*const kBufferListener[1])(void) = {
            reinterpret_cast<void (*)(void)>(&onRelease)
        };
        for (int i = 0; i < 2; ++i) {
            buffers[i] = construct(pool, kPoolCreateBuffer, buffer_i, NULL,
                                   static_cast<int32_t>(one * static_cast<size_t>(i)),
                                   pill::kWidth, pill::kHeight, pill::kWidth * 4,
                                   kShmFormatArgb8888);
            if (buffers[i] == NULL ||
                addListener(buffers[i], const_cast<void (**)(void)>(kBufferListener), this) != 0) {
                return false;
            }
        }
        return true;
    }

    bool present(unsigned value, unsigned min, unsigned max, bool clear_buf) {
        const int idx = !busy[0] ? 0 : (!busy[1] ? 1 : (1 - last_committed));
        uint32_t* px = pixels +
                       static_cast<size_t>(pill::kWidth) * static_cast<size_t>(pill::kHeight) *
                           static_cast<size_t>(idx);
        if (clear_buf) {
            memset(px, 0,
                   static_cast<size_t>(pill::kWidth) * static_cast<size_t>(pill::kHeight) * 4U);
        } else {
            pill::draw(px, pill::kWidth, value, min, max);
        }
        marshal(surface, kSurfaceAttach, buffers[idx], 0, 0);
        marshal(surface, kSurfaceDamage, 0, 0, pill::kWidth, pill::kHeight);
        marshal(surface, kSurfaceCommit);
        busy[idx] = true;
        last_committed = idx;
        flush(display);
        return true;
    }

    void shutdown(bool connected) {
        if (display != NULL) {
            // Only send protocol destroy requests and flush while the compositor socket is
            // still alive; after POLLHUP/POLLERR during unit reboot, marshaling into a dead
            // libwayland 1.2 display can corrupt proxy cleanup in wl_display_disconnect().
            for (int i = 0; i < 2; ++i) {
                if (buffers[i] != NULL) {
                    if (connected) {
                        marshal(buffers[i], kBufferDestroy);
                    }
                    destroy(buffers[i]);
                    buffers[i] = NULL;
                }
            }
            if (pool != NULL) {
                if (connected) {
                    marshal(pool, kPoolDestroy);
                }
                destroy(pool);
                pool = NULL;
            }
            if (ivi_surface != NULL) {
                if (connected) {
                    marshal(ivi_surface, kIviSurfaceDestroy);
                }
                destroy(ivi_surface);
                ivi_surface = NULL;
            }
            if (surface != NULL) {
                if (connected) {
                    marshal(surface, kSurfaceDestroy);
                }
                destroy(surface);
                surface = NULL;
            }
            if (ivi_app != NULL) {
                destroy(ivi_app);
                ivi_app = NULL;
            }
            if (shm != NULL) {
                destroy(shm);
                shm = NULL;
            }
            if (compositor != NULL) {
                destroy(compositor);
                compositor = NULL;
            }
            if (registry != NULL) {
                destroy(registry);
                registry = NULL;
            }
            if (connected) {
                flush(display);
            }
            disconnect(display);
            display = NULL;
        }
        if (pixels != NULL) {
            munmap(pixels, mapped);
            pixels = NULL;
            mapped = 0U;
        }
        unloadLibs();
    }
};

#endif  // !_WIN32

EvoPill::EvoPill()
    : mu_(),
      thread_(),
      started_(false),
      running_(false),
      ready_(false),
      cfg_(),
      show_pending_(false),
      hide_pending_(false),
      value_(0U),
      min_(0U),
      max_(0U) {
    wake_fd_[0] = -1;
    wake_fd_[1] = -1;
}

EvoPill::~EvoPill() {
    stop();
}

bool EvoPill::start(const EvoPillConfig& cfg) {
#ifdef _WIN32
    (void)cfg;
    return false;
#else
    if (started_ || cfg.surface_id == 0U ||
        cfg.screen_w < static_cast<uint32_t>(pill::kWidth) ||
        cfg.screen_h < static_cast<uint32_t>(pill::kHeight + pill::kBottomMargin)) {
        return false;
    }
    if (pipe(wake_fd_) != 0) {
        wake_fd_[0] = -1;
        wake_fd_[1] = -1;
        return false;
    }
    setCloexec(wake_fd_[0]);
    setCloexec(wake_fd_[1]);
    setNonblock(wake_fd_[0]);
    setNonblock(wake_fd_[1]);

    {
        LockGuard lock(mu_);
        cfg_ = cfg;
        if (cfg_.show_ms == 0U) {
            cfg_.show_ms = kDefaultShowMs;
        }
        running_ = true;
        ready_ = false;
        show_pending_ = false;
        hide_pending_ = false;
    }
    if (!thread_.start(&EvoPill::threadEntry, this)) {
        {
            LockGuard lock(mu_);
            running_ = false;
        }
        ::close(wake_fd_[0]);
        ::close(wake_fd_[1]);
        wake_fd_[0] = -1;
        wake_fd_[1] = -1;
        return false;
    }
    started_ = true;
    return true;
#endif
}

void EvoPill::stop() {
#ifndef _WIN32
    if (!started_) {
        return;
    }
    {
        LockGuard lock(mu_);
        running_ = false;
    }
    wake();
    thread_.join();
    started_ = false;
    if (wake_fd_[0] >= 0) {
        ::close(wake_fd_[0]);
        wake_fd_[0] = -1;
    }
    if (wake_fd_[1] >= 0) {
        ::close(wake_fd_[1]);
        wake_fd_[1] = -1;
    }
#endif
}

void EvoPill::show(unsigned value, unsigned min, unsigned max) {
    {
        LockGuard lock(mu_);
        show_pending_ = true;
        hide_pending_ = false;
        value_ = value;
        min_ = min;
        max_ = max;
    }
    wake();
}

void EvoPill::hide() {
    bool needed = false;
    {
        LockGuard lock(mu_);
        needed = !hide_pending_;
        show_pending_ = false;
        hide_pending_ = true;
    }
    if (needed) {
        wake();
    }
}

bool EvoPill::ready() const {
    LockGuard lock(mu_);
    return ready_;
}

void EvoPill::wake() {
#ifndef _WIN32
    if (wake_fd_[1] >= 0) {
        const char c = 1;
        const ssize_t w = ::write(wake_fd_[1], &c, 1U);
        (void)w;
    }
#endif
}

void EvoPill::threadEntry(void* self) {
    static_cast<EvoPill*>(self)->run();
}

void EvoPill::run() {
#ifndef _WIN32
    Wayland w;
    EvoIlm ilm(cfg_.ilm_ctl_path, cfg_.compositor_conf_path);
    const uint32_t x = (cfg_.screen_w - static_cast<uint32_t>(pill::kWidth)) / 2U;
    const uint32_t y = cfg_.screen_h - static_cast<uint32_t>(pill::kHeight + pill::kBottomMargin);
    bool placed = false;

    if (!ilm.surfaceAbsent(cfg_.surface_id)) {
        CARPLAY_LOG_WARN("pill",
                         "surface 0x%x already taken or LayerManager inventory unreadable: no pill",
                         cfg_.surface_id);
    } else if (w.load() && w.open(cfg_.surface_id) && w.present(0U, 0U, 0U, true)) {
        for (int i = 0; i < 20; ++i) {
            {
                LockGuard lock(mu_);
                if (!running_) {
                    break;
                }
            }
            if (ilm.surfaceExists(cfg_.surface_id)) {
                break;
            }
            usleep(100000);
        }
        bool still_running = false;
        {
            LockGuard lock(mu_);
            still_running = running_;
        }
        if (still_running) {
            placed = ilm.attachOverlay(cfg_.surface_id, cfg_.layer_id, x, y,
                                       static_cast<uint32_t>(pill::kWidth),
                                       static_cast<uint32_t>(pill::kHeight));
            CARPLAY_LOG_INFO("pill",
                             "volume pill 0x%x %s (%ux%u at %u,%u on layer 0x%x)",
                             cfg_.surface_id,
                             placed ? "ready" : "refused by LayerManager",
                             static_cast<unsigned>(pill::kWidth),
                             static_cast<unsigned>(pill::kHeight),
                             x, y, cfg_.layer_id);
        }
    }

    {
        LockGuard lock(mu_);
        ready_ = placed;
    }

    bool visible = false;
    bool wl_connected = (w.display != NULL);
    uint32_t hide_at = 0U;
    const int wl_fd = (w.display != NULL) ? w.getFd(w.display) : -1;

    while (placed) {
        {
            LockGuard lock(mu_);
            if (!running_) {
                break;
            }
        }
        struct pollfd p[2];
        p[0].fd = wake_fd_[0];
        p[0].events = POLLIN;
        p[0].revents = 0;
        p[1].fd = wl_fd;
        p[1].events = POLLIN;
        p[1].revents = 0;
        const int r = poll(p, wl_fd >= 0 ? 2 : 1, 100);
        if (r < 0 && errno != EINTR) {
            break;
        }
        if ((p[0].revents & POLLIN) != 0) {
            char buf[32];
            while (::read(wake_fd_[0], buf, sizeof(buf)) > 0) {
            }
        }
        if (wl_fd >= 0 &&
            (((p[1].revents & (POLLERR | POLLHUP)) != 0) ||
             (((p[1].revents & POLLIN) != 0) && w.dispatch(w.display) < 0))) {
            wl_connected = false;
            CARPLAY_LOG_WARN("pill", "Wayland compositor disconnected: falling back to dim/peek");
            break;
        }

        bool want_show = false;
        bool want_hide = false;
        unsigned v = 0U;
        unsigned lo = 0U;
        unsigned hi = 0U;
        {
            LockGuard lock(mu_);
            want_show = show_pending_;
            want_hide = hide_pending_;
            v = value_;
            lo = min_;
            hi = max_;
        }

        const uint32_t now = static_cast<uint32_t>(monotonicMillis());
        if (want_show && w.present(v, lo, hi, false)) {
            {
                LockGuard lock(mu_);
                show_pending_ = (value_ != v || min_ != lo || max_ != hi);
            }
            if (!visible) {
                visible = ilm.raiseSurface(cfg_.surface_id, cfg_.layer_id) &&
                          ilm.setSurfaceVisibility(cfg_.surface_id, true);
            }
            hide_at = now + cfg_.show_ms;
        }
        if (visible && (want_hide || static_cast<int32_t>(now - hide_at) >= 0)) {
            ilm.setSurfaceVisibility(cfg_.surface_id, false);
            visible = false;
        }
        if (want_hide) {
            LockGuard lock(mu_);
            hide_pending_ = false;
        }
    }

    {
        LockGuard lock(mu_);
        ready_ = false;
    }
    if (placed && wl_connected) {
        ilm.setSurfaceVisibility(cfg_.surface_id, false);
        ilm.detachSurface(cfg_.surface_id, cfg_.layer_id);
    }
    w.shutdown(wl_connected);
#endif
}

}  // namespace platform
}  // namespace carplay
