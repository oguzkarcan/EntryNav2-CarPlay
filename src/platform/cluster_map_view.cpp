#include "carplay/platform/cluster_map_view.hpp"

#include <string.h>

#include <algorithm>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "carplay/platform/cluster_picture.hpp"
#include "carplay/platform/file_util.hpp"
#include "carplay/platform/log.hpp"
#include "carplay/platform/net_compat.hpp"
#include "carplay/platform/service_contract.hpp"

namespace carplay {
namespace platform {

using kombi::ClusterManeuver;
using kombi::Request;
using kombi::RouteGraph;

namespace {

const double kHold = 1.3;        // near a turn only: once there, the map stays up to this many times that distance
const double kStayS = 0.26;      // each picture stays at least this long: with 0.2 s the map was away at times
const double kBusy = 1.5;        // the next one begins this many times the last one's time after it, at the earliest
const double kMissingS = 5.0;    // a map that is wanted and does not come from the phone: in the log
const int kRefusals = 3;         // so many in a session, and the arrows go on without the map

const uint16_t kResourceMethod = 0x0003;
const uint16_t kInitMethod = 0x0004;
const uint16_t kControlMethod = 0x0009;
const uint16_t kModelMethod = 0x000A;
const uint16_t kDetailMethod = 0x000B;
const uint8_t kPictureType = 0x0B;
const uint32_t kPictureId = 0x0B000000U;
const uint32_t kPictureVariant = 12U;
const uint8_t kDetailType = 0x03;
const uint32_t kDetailId = 0x03000000U;
const uint32_t kDetailVariant = 5U;
const uint8_t kDetailKind = 3U;      // of the kinds there are, the one an F44 draws
const uint8_t kMarkerType = 0x1E;    // the cluster's own car on the picture: the map has one already
const uint32_t kMarkerId = 0x1E000000U;
const uint32_t kMarkerVariant = 4U;
const uint8_t kDescriptionType = 0x0F;
const uint8_t kSwitchPointsType = 0x22;
const uint32_t kNoId = 0xFFFFFFFFU;
const size_t kHeaderBytes = 17U;
const size_t kDetailRefAt = 42U;     // in the maneuver description
const size_t kSwitchPointsAt = 22U;  // four f64, in metres: from how far on the cluster shows what
const double kSwitchPoints[] = {10000.0, 3000.0, 2000.0, 0.0};
// How long the maneuver stays without a picture, beside the 18 ms its requests take. The shortest time known to work
// every time is about 70 ms: every third picture gets that, so the map moves even if the cluster passes over the others.
const unsigned kGapMs = 35U, kLongGapMs = 65U;

double nowS() { return static_cast<double>(monotonicMillis()) / 1000.0; }

void pauseMs(double ms) {
#ifndef _WIN32
    if (ms > 0.0) usleep(static_cast<useconds_t>(ms * 1000.0));
#else
    (void)ms;
#endif
}

void add16(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v >> 8));
    b.push_back(static_cast<uint8_t>(v));
}

void add32(std::vector<uint8_t>& b, uint32_t v) {
    add16(b, v >> 16);
    add16(b, v & 0xFFFFU);
}

void setDouble(std::vector<uint8_t>& b, size_t at, double value) {
    uint64_t bits = 0U;
    memcpy(&bits, &value, sizeof(bits));
    for (size_t i = 0; i < 8U; ++i) b[at + i] = static_cast<uint8_t>(bits >> (56U - 8U * i));
}

/// Instance, id and type, length of the content, its variant; the content starts with id and type again.
Request model(uint16_t method, uint32_t handle, uint32_t id, uint8_t type, uint32_t variant,
              const std::vector<uint8_t>& rest) {
    Request r;
    r.method = method;
    r.body.reserve(kHeaderBytes + 5U + rest.size());
    add32(r.body, handle);
    add32(r.body, id);
    r.body.push_back(type);
    add32(r.body, static_cast<uint32_t>(5U + rest.size()));
    add32(r.body, variant);
    add32(r.body, id);
    r.body.push_back(type);
    r.body.insert(r.body.end(), rest.begin(), rest.end());
    return r;
}

/// The model of that type that belongs to the next maneuver.
bool isFirst(const Request& r, uint8_t type, size_t size) {
    return r.method == kModelMethod && r.body.size() >= size && r.body[8] == type &&
           (kombi::readBE32(&r.body[4]) & 0xFFFFFFU) == 0U;
}

/// The parts of the arrow's own update block that the map changes.
struct Parts {
    Request points, description, init;

    bool read(const RouteGraph& graph, const ClusterManeuver& shown, RouteGraph::Extent extent) {
        std::vector<Request> block;
        if (!graph.maneuverUpdate(shown, true, block, extent)) return false;
        bool has_points = false, has_description = false, has_init = false;
        for (size_t i = 0; i < block.size(); ++i) {
            if (setsSwitchPoints(block[i])) {
                points = block[i];
                has_points = true;
            } else if (isFirst(block[i], kDescriptionType, kDetailRefAt + 4U)) {
                description = block[i];
                has_description = true;
            } else if (block[i].method == kInitMethod) {
                init = block[i];
                has_init = true;
            }
        }
        return has_points && has_description && has_init;
    }

    void addManeuver(uint32_t detail, std::vector<Request>& out) const {
        out.push_back(description);
        kombi::writeBE32(&out.back().body[kDetailRefAt], detail);
        out.push_back(init);
    }
};

}  // namespace

// ---- The messages ----

bool setsSwitchPoints(const Request& r) { return isFirst(r, kSwitchPointsType, kSwitchPointsAt + 32U); }

bool clusterMapChange(const RouteGraph& graph, const ClusterManeuver& shown, RouteGraph::Extent extent,
                      const std::vector<uint8_t>& drawn, bool first, int slot, ClusterMapChange& change) {
    change = ClusterMapChange();
    Parts parts;
    if (drawn.empty() || !parts.read(graph, shown, extent)) return false;
    const uint32_t n = slot != 0 ? 1U : 0U;

    if (first) {
        change.ahead.push_back(parts.points);
        for (size_t k = 0; k < 4U; ++k) {
            setDouble(change.ahead.back().body, kSwitchPointsAt + 8U * k, kSwitchPoints[k]);
        }
    }
    std::vector<uint8_t> picture;
    picture.reserve(drawn.size() + 8U);
    add16(picture, static_cast<uint32_t>(kClusterPictureWidth));
    add16(picture, static_cast<uint32_t>(kClusterPictureHeight));
    add32(picture, static_cast<uint32_t>(drawn.size()));
    picture.insert(picture.end(), drawn.begin(), drawn.end());
    change.ahead.push_back(
        model(kResourceMethod, graph.handle(), kPictureId + n, kPictureType, kPictureVariant, picture));
    std::vector<uint8_t> marker;  // on the last pixel, where it is not seen
    add16(marker, static_cast<uint32_t>(kClusterPictureWidth - 1));
    add16(marker, static_cast<uint32_t>(kClusterPictureHeight - 1));
    add32(marker, kNoId);  // no picture of its own
    add16(marker, 0U);     // turned by
    change.ahead.push_back(model(kControlMethod, graph.handle(), kMarkerId + n, kMarkerType, kMarkerVariant, marker));
    std::vector<uint8_t> detail;
    detail.reserve(5U);  // also keeps GCC 15 from seeing a write past the end (-Warray-bounds)
    detail.push_back(kDetailKind);
    add32(detail, kPictureId + n);
    change.ahead.push_back(model(kDetailMethod, graph.handle(), kDetailId + n, kDetailType, kDetailVariant, detail));

    if (!first) parts.addManeuver(kNoId, change.out);
    parts.addManeuver(kDetailId + n, change.in);
    return true;
}

bool clusterMapRemoval(const RouteGraph& graph, const ClusterManeuver& shown, RouteGraph::Extent extent,
                       std::vector<Request>& out) {
    out.clear();
    Parts parts;
    if (!parts.read(graph, shown, extent)) return false;
    out.push_back(parts.points);
    out.push_back(parts.description);
    out.push_back(parts.init);
    return true;
}

// ---- The guard ----

int clusterMapBadEnds(const std::string& file) {
    std::vector<uint8_t> raw;
    if (!pathExists(file)) return 0;
    if (readFileBounded(file, 8U, raw) != kFileReadOk || raw.empty() || raw[0] < '0' || raw[0] > '9') {
        return kClusterMapBadEnds;
    }
    return raw[0] - '0';
}

bool noteClusterMapUp(const std::string& file) {
    const int count = clusterMapBadEnds(file);
    const uint8_t digit = static_cast<uint8_t>('0' + count + 1);
    return count < kClusterMapBadEnds && writeFileAtomic(file, &digit, 1U);
}

// ---- The view ----

ClusterMapConfig::ClusterMapConfig()
    : on_file(contract::kClusterMap),
      up_file(contract::kClusterMapUp),
      near_m(300.0),
      stale_s(10.0),
      retry_s(5.0),
      proven_s(10.0) {}

ClusterMapView::ClusterMapView(const ClusterMapConfig& config, const RouteGraph& graph, kombi::ClusterLink& link)
    : config_(config),
      graph_(graph),
      link_(link),
      source_(NULL),
      on_(false),
      off_(false),
      wanted_(false),
      placed_(false),
      up_(false),
      proven_(false),
      instance_lost_(false),
      refusals_(0),
      slot_(0),
      serial_(0U),
      fresh_at_(-1e9),
      missing_since_(-1.0),
      missing_told_(false),
      retry_at_(-1e9),
      next_at_(-1e9),
      in_at_(-1e9),
      up_at_(-1e9),
      sent_(0U),
      seconds_(0.0),
      most_bytes_(0U),
      picture_() {}

void ClusterMapView::readSetting() {
    on_ = !config_.on_file.empty() && pathExists(config_.on_file);
}

void ClusterMapView::newSession() {
    down();
    off_ = false;
    refusals_ = 0;
    retry_at_ = -1e9;
}

bool ClusterMapView::takeInstanceLost() {
    const bool lost = instance_lost_;
    instance_lost_ = false;
    return lost;
}

void ClusterMapView::want(bool wanted) {
    if (source_ != NULL && wanted != wanted_) {
        wanted_ = wanted;
        missing_since_ = -1.0;
        source_->want(wanted);
    }
}

void ClusterMapView::down() {
    want(false);
    placed_ = false;
    if (!up_) return;
    up_ = false;
    if (!proven_) removeFile(config_.up_file);
    CARPLAY_LOG_INFO("cluster-map", "down after %u picture(s) in %.0f s, %.0f ms each, %u bytes at most", sent_,
                     std::max(0.0, in_at_ - up_at_), sent_ > 0U ? seconds_ * 1000.0 / sent_ : 0.0,
                     static_cast<unsigned>(most_bytes_));
}

/// Before the first picture beside an arrow. False: no map.
bool ClusterMapView::goUp() {
    if (up_) return true;
    if (!noteClusterMapUp(config_.up_file)) {
        off_ = true;
        CARPLAY_LOG_WARN("cluster-map", "stays off: the last %d times it had just come up when everything ended; the "
                         "menu's setting, off and on again, gives it another try", clusterMapBadEnds(config_.up_file));
        return false;
    }
    up_ = true;
    proven_ = false;
    up_at_ = in_at_ = nowS();
    sent_ = 0U;
    seconds_ = 0.0;
    most_bytes_ = 0U;
    return true;
}

void ClusterMapView::takeAway(const ClusterManeuver& shown, RouteGraph::Extent extent, const char* why) {
    std::vector<Request> requests;
    std::string said = "unexpected template layout";
    const bool ok = clusterMapRemoval(graph_, shown, extent, requests) && link_.send(requests, &said) == kombi::kSent;
    CARPLAY_LOG_INFO("cluster-map", "%s: the arrow alone%s%s", why, ok ? "" : ", but NOT taken: ",
                     ok ? "" : said.c_str());
    placed_ = false;
}

void ClusterMapView::step(const ClusterManeuver& shown, RouteGraph::Extent extent, double metres, ClusterMapApp app,
                          double now) {
    const bool near = metres < 0.0 ? placed_ : metres <= config_.near_m * (placed_ ? kHold : 1.0);
    if (!on_ || off_ || source_ == NULL || !near) {
        if (placed_) takeAway(shown, extent, !on_ ? "switched off" : "not near the turn");
        down();
        return;
    }
    want(true);
    if ((placed_ && now < next_at_) || now < retry_at_) return;

    ClusterFrame frame;
    if (source_->newest(serial_, frame)) {
        fresh_at_ = now;
    } else {
        const bool fresh = now - fresh_at_ < config_.stale_s;
        if (placed_) {
            if (!fresh) takeAway(shown, extent, "no new pictures from the phone");
            return;
        }
        // Not beside this arrow yet: its graph went out again, and the same picture goes there once more.
        if (!fresh || !source_->newest(0U, frame)) {
            if (missing_since_ < 0.0) {
                missing_since_ = now;
                missing_told_ = false;
            } else if (!missing_told_ && now - missing_since_ >= kMissingS) {
                missing_told_ = true;
                CARPLAY_LOG_WARN("cluster-map", "wanted, and no picture from the phone for %.0f s", now - missing_since_);
            }
            return;
        }
    }
    missing_since_ = -1.0;

    const double began = nowS();
    const int ids = 1 - slot_;
    ClusterMapChange change;
    cutClusterMap(frame, app);
    if (!encodeClusterPicture(frame.view(), picture_) ||
        !clusterMapChange(graph_, shown, extent, picture_, !placed_, ids, change)) {
        off_ = true;
        CARPLAY_LOG_WARN("cluster-map", "off: a picture of %dx%d or the template is not as expected", frame.width,
                         frame.height);
        return;
    }
    if (!goUp()) return;
    serial_ = frame.serial;
    slot_ = ids;
    std::string why;
    double busy = 0.0;
    const kombi::SendOutcome outcome = sendChange(change, began, &busy, &why);
    // The next one is on its way when this one has stayed long enough.
    next_at_ = std::max(began + kBusy * busy, in_at_ + kStayS - busy);
    if (outcome != kombi::kSent) {
        failed(outcome, why, shown, extent);
        return;
    }
    if (sent_++ == 0U) {
        CARPLAY_LOG_INFO("cluster-map", "up beside the arrow: %u bytes, %.0f ms", static_cast<unsigned>(picture_.size()),
                         busy * 1000.0);
    }
    seconds_ += busy;
    most_bytes_ = std::max(most_bytes_, picture_.size());
    placed_ = true;
    if (!proven_ && in_at_ - up_at_ >= config_.proven_s) {
        proven_ = true;
        removeFile(config_.up_file);
    }
}

/// `busy`: the time it took, without what was only waited for.
kombi::SendOutcome ClusterMapView::sendChange(const ClusterMapChange& change, double began, double* busy,
                                              std::string* why) {
    kombi::SendOutcome outcome = link_.send(change.ahead, why);
    double now = nowS();
    *busy = now - began;
    if (outcome == kombi::kSent && !change.out.empty()) {
        pauseMs(std::min(in_at_ + kStayS - now, kStayS) * 1000.0);
        now = nowS();
        outcome = link_.send(change.out, why);
        *busy += nowS() - now;
        if (outcome == kombi::kSent) pauseMs(sent_ % 3U == 2U ? kLongGapMs : kGapMs);
        now = nowS();
    }
    if (outcome == kombi::kSent) {
        outcome = link_.send(change.in, why);
        in_at_ = nowS();
        *busy += in_at_ - now;
    }
    return outcome;
}

void ClusterMapView::failed(kombi::SendOutcome outcome, const std::string& why, const ClusterManeuver& shown,
                            RouteGraph::Extent extent) {
    CARPLAY_LOG_INFO("cluster-map", "a picture was NOT taken: %s", why.c_str());
    retry_at_ = nowS() + config_.retry_s;
    if (outcome != kombi::kRefused || link_.handleRefused()) {
        placed_ = false;
        instance_lost_ = outcome == kombi::kRefused;
        return;
    }
    takeAway(shown, extent, "refused");
    if (++refusals_ >= kRefusals) {
        off_ = true;
        CARPLAY_LOG_INFO("cluster-map", "off until the next CarPlay session");
    }
}

}  // namespace platform
}  // namespace carplay
