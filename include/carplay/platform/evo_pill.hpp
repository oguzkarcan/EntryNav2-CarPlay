// Derived from EntryNav2-Android-Auto 0.13.0-rc.6 platform/evo_pill.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Wayland wl_shm + ivi_application volume pill overlay stacked above the CarPlay video
// surface on LayerManager layer 0x80000000.
//
// Zero link-time dependency on libwayland-client or libivi-application (both are loaded
// via dlopen() on the worker thread). If Wayland, IVI, or LayerManager rejects the surface,
// ready() stays false and CarPlayDaemon seamlessly falls back to PeekTiming dim/peek.

#ifndef CARPLAY_PLATFORM_EVO_PILL_HPP
#define CARPLAY_PLATFORM_EVO_PILL_HPP

#include <stdint.h>

#include <string>

#include "carplay/platform/evo_ilm.hpp"
#include "carplay/platform/thread.hpp"

namespace carplay {
namespace platform {

struct EvoPillConfig {
    uint32_t surface_id;
    uint32_t layer_id;
    uint32_t screen_w;
    uint32_t screen_h;
    uint32_t show_ms;
    std::string ilm_ctl_path;
    std::string compositor_conf_path;

    EvoPillConfig()
        : surface_id(kDefaultOverlaySurfaceId),
          layer_id(kDefaultCarPlayLayerId),
          screen_w(800U),
          screen_h(480U),
          show_ms(1500U),
          ilm_ctl_path(),
          compositor_conf_path() {}
};

class EvoPill {
public:
    static const uint32_t kDefaultShowMs = 1500U;

    EvoPill();
    ~EvoPill();

    /// Starts the Wayland/ILM overlay worker thread. Returns false immediately on
    /// invalid geometry, Windows hosts, or thread creation failure.
    bool start(const EvoPillConfig& cfg);
    void stop();

    /// Requests displaying (or updating) the volume pill for value in [min, max].
    /// Thread-safe and non-blocking (safe to call from the Reactor thread).
    void show(unsigned value, unsigned min, unsigned max);

    /// Requests hiding the volume pill immediately (e.g. when CarPlay steps aside).
    void hide();

    /// True once the Wayland surface is committed and placed on the ILM layer.
    bool ready() const;

private:
    EvoPill(const EvoPill&) = delete;
    EvoPill& operator=(const EvoPill&) = delete;

    struct Wayland;

    static void threadEntry(void* self);
    void run();
    void wake();

    mutable Mutex mu_;
    Thread thread_;
    bool started_;
    bool running_;
    bool ready_;

    EvoPillConfig cfg_;
    int wake_fd_[2];

    bool show_pending_;
    bool hide_pending_;
    unsigned value_;
    unsigned min_;
    unsigned max_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_EVO_PILL_HPP
