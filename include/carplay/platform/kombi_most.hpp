// EntryNav2-CarPlay F-series 6WA/KOMBI MOST HUD_Terminal navigation arrow driver.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Rides on EvoKnob's single vMOST client connection (VmostPeer) to draw CarPlay iAP2
// RouteGuidance turn-by-turn arrows, distance, unit, and street name on F-series MOST
// instrument clusters (HUD_Terminal FBlock 0x82, Inst 0x00).
//
// Safety guarantees:
//   - Never touches G-series Ethernet KOMBI (checks /proc/net/arp for 160.48.199.98).
//   - Respects `/var/local/data/CarPlay/kombi-off` opt-out file.
//   - On cars coded WITH BMW navigation (or unknown coding), never creates fields; verifies all 6
//     existing field sizes via 0xC04 first. A cluster that refuses all six as a wrong parameter is asked again
//     with the field's handle alone (#91). One that refuses all six with 0x41 (MINIs) is asked again in packets, as
//     BMW's navigation sends its calls, and is drawn on that way; the packet connection is that navigation's.
//   - On cars coded WITHOUT BMW navigation (coding/NAVIGATION) and with no 0x52 entry in the MOST
//     registry, creates the 6 cluster guidance fields (or adopts fields left on the cluster by a
//     previous run), keeps FBlock 52/00 registered while drawing, and releases/deregisters cleanly
//     on stop (N1 bounded stop: 52/00 given back first, max 2 s answer wait).
//   - Yields immediately without clearing if BMW OEM navigation draws on HUD_Terminal.
//   - Draws everything again when another program hid the frame or a text (head-up display in night mode), less and
//     less often if it insists.
//   - Handles cold-boot slow cluster latency (10 s answer wait, 20 ms pacing, max 8 in flight).
//   - Monitors FBlock 0x52 Inst 0x00 Fkt 0xCFF to re-read picture sizes on cluster/HUD switch.

#ifndef CARPLAY_PLATFORM_KOMBI_MOST_HPP
#define CARPLAY_PLATFORM_KOMBI_MOST_HPP

#include <stddef.h>
#include <stdint.h>

#include <deque>
#include <string>
#include <vector>

#include "carplay/iap2_route_guidance.hpp"
#include "carplay/platform/evo_knob.hpp"
#include "carplay/platform/service_contract.hpp"
#include "carplay/platform/thread.hpp"

namespace carplay {
namespace platform {

static const uint8_t kMostHudFblock = 0x82U;
static const uint8_t kMostHudInst = 0x00U;
static const uint8_t kMostRegistryFblock = 0x02U;
static const uint8_t kMostRegistryInst = 0x00U;
static const uint16_t kMostRegistryAddr = 0x0100U;
static const uint16_t kMostRegistryFkt = 0xA01U;
static const uint8_t kMostNavFblock = 0x52U;
static const uint8_t kMostNavInst = 0x00U;
static const uint16_t kMostNavMovedFkt = 0xCFFU;

enum MostHudFkt {
    kMostHudCreate = 0x200U,
    kMostHudRelease = 0x203U,
    kMostHudShow = 0x204U,
    kMostHudSwap = 0x20EU,
    kMostHudText = 0x210U,
    kMostHudLineWidth = 0x219U,
    kMostHudColor = 0x21BU,
    kMostHudPolygon = 0x21DU,
    kMostHudEmpty = 0x220U,
    kMostHudFrameAdd = 0x22BU,
    kMostHudSize = 0xC04U
};

struct MostHudLayout {
    uint16_t frame;
    uint16_t street;
    uint16_t distance;
    uint16_t unit;
    uint16_t pic_a;
    uint16_t pic_b;

    MostHudLayout()
        : frame(1U), street(2U), distance(3U), unit(4U), pic_a(5U), pic_b(6U) {}
};

static const uint8_t kMostHudColorGrey = 3U;
static const uint8_t kMostHudColorWhite = 4U;

struct MostHudFieldSize {
    uint16_t w;
    uint16_t h;

    MostHudFieldSize() : w(0U), h(0U) {}
    MostHudFieldSize(uint16_t width, uint16_t height) : w(width), h(height) {}
};

struct MostHudCall {
    uint16_t fkt;
    std::vector<uint8_t> data;

    MostHudCall() : fkt(0U), data() {}
    MostHudCall(uint16_t f, const std::vector<uint8_t>& d) : fkt(f), data(d) {}
    bool operator==(const MostHudCall& o) const { return fkt == o.fkt && data == o.data; }
};

struct MostHudPoint {
    int16_t x;
    int16_t y;

    MostHudPoint() : x(0), y(0) {}
    MostHudPoint(int16_t px, int16_t py) : x(px), y(py) {}
};

struct MostHudShape {
    uint8_t color;
    std::vector<MostHudPoint> points;

    MostHudShape() : color(kMostHudColorWhite), points() {}
};

struct MostHudView {
    iap2::KombiDirection direction;
    iap2::KombiRoundabout roundabout;
    std::string distance;
    std::string unit;
    std::string street;

    MostHudView()
        : direction(iap2::kKombiDirNone), roundabout(), distance(), unit(), street() {}
    bool samePicture(const MostHudView& o) const {
        return direction == o.direction && roundabout == o.roundabout;
    }
    bool operator==(const MostHudView& o) const {
        return samePicture(o) && distance == o.distance &&
               unit == o.unit && street == o.street;
    }
    bool operator!=(const MostHudView& o) const { return !(*this == o); }
};

/// Pure protocol helpers (unit-tested without vMOST daemon).
bool parseMostCentralRegistry(const uint8_t* data,
                              size_t len,
                              uint8_t fblock,
                              uint8_t inst,
                              uint16_t& addr_out);
bool parseMostHudFieldSize(const uint8_t* data,
                           size_t len,
                           uint16_t& field_out,
                           MostHudFieldSize& size_out);
bool validateMostHudSizes(const MostHudFieldSize sizes[6], std::string* reason_out);
bool arpTableHasCompleteEntry(const std::string& arp_text, const std::string& ip);

MostHudCall makeHudShowCall(uint16_t field, bool visible);
MostHudCall makeHudSwapCall(uint16_t hide_field, uint16_t show_field);
MostHudCall makeHudTextCall(uint16_t field, const std::string& utf8);
MostHudCall makeHudEmptyCall(uint16_t field);
MostHudCall makeHudSizeCall(uint16_t field);
MostHudCall makeHudBareSizeCall(uint16_t field);

/// The maneuver picture as filled convex polygons, white for the way to take and grey for the other
/// roads. `roundabout` is used for kKombiDirRoundabout only.
std::vector<MostHudShape> buildKombiArrowShapes(
    iap2::KombiDirection dir, uint16_t w, uint16_t h,
    const iap2::KombiRoundabout& roundabout = iap2::KombiRoundabout());
void appendPictureDrawCalls(const std::vector<MostHudShape>& shapes,
                            uint16_t buffer_field,
                            std::vector<MostHudCall>& out);
void buildHudViewCalls(const MostHudView& view,
                       const MostHudView* prev_shown,
                       MostHudFieldSize pic_size,
                       uint16_t& visible_pic_in_out,
                       std::vector<MostHudCall>& out,
                       const MostHudLayout& layout = MostHudLayout());
void buildHudClearCalls(std::vector<MostHudCall>& out,
                        const MostHudLayout& layout = MostHudLayout());

struct KombiMostConfig {
    bool enabled;
    std::string off_file;
    std::string marker_file;
    std::string navigation_file;
    std::string ethernet_kombi_ip;

    KombiMostConfig()
        : enabled(true),
          off_file(contract::kKombiOff),
          marker_file(contract::kKombiMarker),
          navigation_file(contract::kNavigationFile),
          ethernet_kombi_ip("160.48.199.98") {}
};

class KombiMostHud : public VmostPeer {
public:
    enum Phase {
        kPhaseIdle = 0,
        kPhaseLookup = 1,
        kPhaseSizing = 2,
        kPhaseReady = 3,
        kPhaseAbsent = 4,
        kPhaseStopped = 5,
        kPhaseCreating = 6
    };

    explicit KombiMostHud(const KombiMostConfig& cfg = KombiMostConfig());
    virtual ~KombiMostHud();

    /// Thread-safe: called from daemon/session thread when CarPlay iAP2 RouteGuidance updates.
    void updateGuidance(const iap2::RouteGuidanceSnapshot& snap);
    void onSessionEnded();
    /// Thread-safe, for the status log only: an iAP2 message arrived (route guidance or another one).
    void noteIap2Message(bool route_guidance);
    /// Thread-safe: an Ethernet cluster was found (KombiEthernetHud draws there); this one stays off from now on.
    void noteEthernetCluster();

    // VmostPeer (invoked on EvoKnob's vMOST thread)
    virtual bool wants(const VmostMsgView& m) const;
    virtual void onMessage(const VmostMsgView& m);
    virtual int dueInMs(uint32_t now_ms) const;
    virtual void tick(uint32_t now_ms, VmostPort& port);
    virtual void finish(VmostPort& port);

    Phase phase() const { return phase_; }
    bool isShowing() const { return showing_; }
    bool fieldsCreated() const { return fields_created_; }
    bool navRegistered() const { return nav_registered_; }

private:
    enum CreatedObjState {
        kObjNone = 0,
        kObjSent = 1,
        kObjCreated = 2,
        kObjRefused = 3
    };

    struct PendingCall {
        MostHudCall call;
        uint32_t sent_ms;
    };

    void enqueueCalls(const std::vector<MostHudCall>& calls);
    void flushQueue(uint32_t now_ms, VmostPort& port);
    void expireTimeouts(uint32_t now_ms);
    void setMarker(bool up);
    void logStatus(uint32_t now_ms, uint32_t guidance_msgs, uint32_t other_msgs);
    void logClusterMessage(const char* what, const VmostMsgView& m);
    bool isAllowedNow(uint32_t now_ms);
    bool withoutNavigation() const;
    void loadNavigationVariant();
    void startLookup(uint32_t now_ms, VmostPort& port);
    void askAllSizes();
    void askNextBareSize();
    void onSizesComplete(uint32_t now_ms);
    bool mayAskInPackets() const;
    bool hidesOurs(const VmostMsgView& m) const;
    void noteHidden();
    void stopWithReason(const char* why);
    void pauseForTimeouts(const char* why, uint32_t now_ms);
    void resumeAfterPause(uint32_t now_ms, bool want_guidance);
    void deregisterShadows(VmostPort& port);

    // Automatic 6WA field creation/adoption for cars coded without BMW navigation (PR #381).
    bool mayCreate() const;
    bool mayAdopt() const;
    void startCreate(uint32_t now_ms, bool adopt);
    void stepCreate(uint32_t now_ms, VmostPort& port);
    void failCreate(uint32_t now_ms, const std::string& why);
    void undoCreate(const std::string& why);
    void stepTeardown(uint32_t now_ms, VmostPort& port);
    void teardownNow(VmostPort& port);
    void releaseCreated(VmostPort& port);
    void closePacket(VmostPort& port);
    void giveGuidanceBack(VmostPort& port);
    bool creationAnswersDue() const;
    bool sendTo(VmostPort& port,
                uint16_t addr,
                uint8_t fblock,
                uint8_t inst,
                uint16_t fkt,
                uint32_t op,
                const std::vector<uint8_t>& data,
                uint32_t channel);
    void noteSendFailure(const char* what);
    int fieldIndexForId(uint16_t field_id) const;

    KombiMostConfig cfg_;

    Mutex input_mu_;
    bool has_guidance_;
    MostHudView pending_view_;
    uint32_t input_gen_;
    bool session_ended_flag_;
    uint32_t hold_ms_;            // how long a gap in the guidance keeps the display
    uint32_t guidance_msgs_;
    uint32_t other_msgs_;
    bool ethernet_cluster_;

    Phase phase_;
    uint16_t hud_addr_;
    bool reg_shadowed_;
    bool hud_shadowed_;
    bool nav_shadowed_;
    bool nav_variant_loaded_;
    int nav_variant_;
    bool registry_has_nav_;
    MostHudLayout layout_;
    bool sizes_received_[6];
    unsigned sizes_refused_;
    unsigned sizes_wrong_parameter_;  // of those: the cluster did not like the request itself
    unsigned sizes_unavailable_;      // of those: the cluster wants its calls in packets
    bool bare_sizes_;                 // asking with the handle alone, one field at a time
    bool can_flush_;
    MostHudFieldSize sizes_[6];
    uint32_t phase_since_ms_;
    uint32_t last_tick_ms_;
    uint32_t last_send_ms_;
    uint32_t last_policy_check_ms_;
    uint32_t seen_input_gen_;
    uint32_t gap_since_ms_;
    unsigned consecutive_timeouts_;
    bool allowed_;
    bool showing_;
    bool has_shown_view_;
    MostHudView shown_view_;
    uint16_t visible_pic_;
    bool hidden_;                 // another program hid what we show
    uint32_t hidden_at_ms_;       // its last call
    uint32_t hidden_wait_ms_;     // quiet time before drawing again
    bool restored_;
    uint32_t restored_at_ms_;
    std::vector<uint8_t> last_moved_payload_;

    // Status log (once a minute while guidance is shown)
    uint32_t status_since_ms_;
    uint32_t status_guidance_base_;
    uint32_t status_other_base_;
    unsigned status_redraws_;
    unsigned status_shows_;
    unsigned status_calls_;
    unsigned status_answers_;
    unsigned status_timeouts_;
    unsigned status_offers_;
    unsigned cluster_msgs_logged_;

    // Creation / adoption / undo state
    int create_step_;
    uint32_t create_at_ms_;
    uint32_t create_sent_at_ms_;
    bool create_tried_;
    bool create_undone_;
    bool nav_registered_;
    bool packet_copies_;
    bool packet_open_;
    bool cff_pending_;
    bool cff_answered_;
    bool fields_created_;
    bool adopting_;
    bool tearing_;
    int tear_step_;
    uint32_t tear_at_ms_;
    std::string tear_why_;
    unsigned released_count_;
    unsigned releases_ok_;
    unsigned releases_refused_;
    bool retry_after_undo_;
    bool resume_after_off_;       // kombi-off removed our fields or met a paused display
    bool paused_by_timeouts_;     // kPhaseStopped only because answers were missing
    uint32_t paused_at_ms_;
    bool sizes_missing_;          // kPhaseStopped only because the cluster has no fields (yet)
    bool offered_while_stopped_;  // it offered its display since then
    unsigned size_retries_;
    unsigned size_refusals_logged_;
    bool create_sent_;
    bool adds_sent_;
    uint32_t channel_;
    uint16_t created_id_[6];
    uint8_t created_state_[6];
    uint8_t add_state_[6];
    unsigned creates_logged_;
    unsigned send_failures_;
    unsigned flush_failures_;

    std::deque<MostHudCall> send_queue_;
    std::deque<PendingCall> in_flight_;
};

}  // namespace platform
}  // namespace carplay

#endif  // CARPLAY_PLATFORM_KOMBI_MOST_HPP
