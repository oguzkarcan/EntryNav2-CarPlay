// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_nav.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Apple Maps' turn arrows on an instrument cluster that is on the car's Ethernet (KombiMostHud draws on the others).

// The daemon's thread hands over the iPhone's route guidance (updateGuidance(), which only copies it: the latest one
// wins) and a worker thread of its own drives the guide (kombi_guide.hpp), whose requests go straight to the cluster
// (kombi_client.hpp). Every blocking call is on the worker.
//   - Only with the setting on, exactly as for KombiMostHud: enabled, and no kombi-off file (looked at once a second).
//   - Only once an Ethernet cluster is found. The cluster announces its guidance service and the port (SOME/IP service
//     discovery, kombi_offer.hpp): read from a read-only copy, nothing is sent. Without an announcement for offerWaitS,
//     and only when the kernel's neighbour table already holds the cluster's address, the G20's port is tried while
//     there is guidance to show. KombiMostHud then stays off (noteEthernetCluster()).
//   - The guidance instance is the one BMW's navigation creates on the cluster, handle 0xC8 on every car seen. Without
//     that navigation nobody creates one, and the cluster refuses the first request with 0x21, invalid handle: the
//     worker then creates one (ClusterLink::createInstance) and sends the whole graph again on it. Only when the car's
//     coding says it has no BMW navigation: otherwise the navigation may only be late, and an instance taken before it
//     could cost the driver BMW's own guidance. The instance is never disposed of, as the navigation leaves its own.
//   - The BMW navigation wins: on a car not known to be without it, nothing is drawn unless it says that it does not
//     guide (kombi_bmw_guidance.hpp), and once it guides the arrows stop without a cancel.
//   - The compass: the car's heading goes into the position message, on a route and without one. Only on a car whose
//     coding says that it has no BMW navigation, which turns the compass itself; there it stands still without this. A
//     refusal costs the compass alone until the next CarPlay session, a cluster that does not answer gets it again
//     after a minute.
//   - The phone's map beside the maneuver, when it is switched on: cluster_map_view.hpp.
//   - Cleared when the guidance stops for 8 s (60 s while the phone loads a route, as KombiMostHud), the CarPlay session
//     ends, the setting goes off, carplayd stops, or a fatal signal arrives (async-signal-safe cancel, its handlers set
//     only when the first arrow goes up).
//   - Fail closed: a request the cluster refuses stops the arrows until the next CarPlay session, except when an
//     instance was just created, or when the whole route start is refused past its next maneuver's part (kombi_graph.hpp),
//     which then gets that part alone. Five link failures in a row without an arrow do the same.
//   - The marker file kombi-up says "ethernet" while an arrow may be up: it survives a SIGKILL, and the next start
//     cancels that arrow first.
#ifndef CARPLAY_PLATFORM_KOMBI_NAV_HPP
#define CARPLAY_PLATFORM_KOMBI_NAV_HPP

#include <stdint.h>

#include <string>

#include "carplay/iap2_route_guidance.hpp"
#include "carplay/platform/cluster_map_view.hpp"
#include "carplay/platform/kombi_client.hpp"
#include "carplay/platform/kombi_graph.hpp"
#include "carplay/platform/kombi_guide.hpp"
#include "carplay/platform/kombi_offer.hpp"
#include "carplay/platform/service_contract.hpp"
#include "carplay/platform/thread.hpp"

namespace carplay {
namespace platform {

class KombiMostHud;

// Where the arrows go and where their files are; the defaults are the car's.
struct KombiEthernetConfig {
    bool enabled;
    std::string off_file;         // present: the arrows are off
    std::string marker_file;      // holds "ethernet" while an arrow may be up
    std::string navigation_file;  // the car's navigation variant, written by the menu
    std::string found_file;       // left for the menu once a cluster is found
    std::string arp_file;
    std::string cluster_address;
    uint16_t fallback_port;       // tried when the cluster announces none
    uint32_t handle;              // the guidance instance of BMW's navigation
    double offer_wait_s;          // how long an announcement is waited for before the fallback
    double retry_link_s;          // between two tries of a link that failed
    int link_timeout_ms;          // to connect, and per answer
    int exit_ms;                  // for the cancel when carplayd stops, all of it
    kombi::GuideSettings guide;
    ClusterMapConfig map;

    KombiEthernetConfig();
};

class KombiEthernetHud {
public:
    // 1: the BMW navigation guides, 0: it doesn't, -1: unknown.
    typedef int (*BmwProbe)();

    explicit KombiEthernetHud(const KombiEthernetConfig& config);
    ~KombiEthernetHud();

    // Before start(). most: told when an Ethernet cluster is found, NULL for nobody. offers: the announcements, not
    // owned, instead of the car's network (tests). probe: instead of the car's navigation (tests).
    void attachMost(KombiMostHud* most) { most_ = most; }
    void setOffersForTest(kombi::OfferSource* offers) { offers_ = offers; }
    void setBmwProbeForTest(BmwProbe probe) { probe_ = probe; }
    // Where the phone's map comes from, not owned; without it there is no map.
    void setMap(ClusterMapSource* source) { map_.setSource(source); }

    // Starts the worker; false when the setting is off in the configuration or the thread cannot start.
    bool start();
    // Tells the worker to clear the arrow and end; returns at once.
    void requestStop();
    // requestStop(), then waits for the worker: at most exit_ms plus one second. Safe to call twice.
    void stop();

    // Any thread, never blocks on the cluster: the same events as KombiMostHud gets.
    void updateGuidance(const iap2::RouteGuidanceSnapshot& snap);
    void onSessionEnded();
    // The way the car points, 0 to 359 degrees clockwise from north; anything else is ignored. Any thread.
    void updateHeading(int degrees);

    // What a fatal-signal handler runs: the emergency cancel when an arrow may be up. Async-signal-safe.
    static void onFatalSignal();

private:
    // What the phone last said, under mu_.
    struct Input {
        bool guiding;
        kombi::Maneuver next;
        double hold_s;  // how long the arrow stays once guiding is false
        bool session_ended;
        int heading;    // negative: not known
        ClusterMapApp app;
        Input()
            : guiding(false), next(), hold_s(0.0), session_ended(false), heading(-1), app(ClusterMapApp::kUnknown) {}
    };

    class Output : public kombi::GuideOutput {
    public:
        explicit Output(KombiEthernetHud& hud) : hud_(hud) {}
        virtual kombi::SendOutcome send(const std::vector<kombi::Request>& requests, std::string* why,
                                        size_t* failedAt);
        virtual bool cancel(std::string* why);

    private:
        KombiEthernetHud& hud_;
    };

    KombiEthernetHud(const KombiEthernetHud&);
    KombiEthernetHud& operator=(const KombiEthernetHud&);

    static void workerMain(void* self);
    bool quitting() const;
    void wake();
    void waitForWork(int ms);
    void work();
    void limitExit();
    void finish();
    void tick(double now);
    void tickArrow(const Input& input, double now);
    void tickMap(const Input& input, double now);
    bool readSetting(double now);
    void readOffers(double now);
    void tryFallback(double now, bool wanted);
    void useCluster(uint16_t port, const char* how);
    void tellMost();
    bool leftToBmw(double now);
    void cancelLeftArrow();
    void afterStep();
    int headingForCluster(int heading, double now);
    void turnCompass(int heading, double now);
    void instanceMissing(std::string* why);
    int navigationVariant() const;
    void clearArrow(const char* why);
    void markArrow(bool up, bool force);
    bool arrowUp() const { return guide_.showing() || guide_.sentAny(); }

    const KombiEthernetConfig config_;
    kombi::RouteGraph graph_;
    kombi::ClusterLink link_;
    Output output_;
    kombi::Guide guide_;
    ClusterMapView map_;
    KombiMostHud* most_;
    kombi::OfferTap tap_;
    kombi::OfferSource* offers_;
    BmwProbe probe_;

    Mutex mu_;
    Input input_;

    Thread worker_;
    int quit_pipe_[2];  // written once and never read: every wait of the worker and of its link ends
    int wake_pipe_[2];

    // The worker's own
    bool on_;
    double setting_checked_at_;
    bool listening_;          // the announcements are read, since listening_since_
    double listening_since_;
    bool found_;
    bool not_found_logged_;
    int fallback_tries_;      // in this session
    double fallback_at_;
    bool off_until_next_session_;
    double retry_at_;
    int link_failures_;
    bool marked_;
    bool exit_limited_;
    bool left_arrow_;         // a killed run's arrow may still be up
    bool nothing_there_;      // the last send found no instance: there is nothing to cancel on the cluster
    bool new_instance_;       // and one was created: the whole graph goes to it at the next tick
    int bmw_state_;           // as last logged, -2 before
    double bmw_checked_at_;
    bool no_navigation_;      // the coding says so, as of coding_checked_at_
    double coding_checked_at_;
    int heading_shown_;       // negative: the cluster is to get it
    double compass_retry_at_;
    bool compass_off_;        // refused in this session
    bool compass_logged_;
};

}  // namespace platform
}  // namespace carplay

#endif
