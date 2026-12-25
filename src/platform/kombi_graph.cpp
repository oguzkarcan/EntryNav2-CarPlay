// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/kombi_graph.cpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Patches the captured route start for maneuver 0, cuts out the update blocks: see kombi_graph.hpp.
#include "carplay/platform/kombi_graph.hpp"

#include <string.h>

#include "carplay/platform/kombi_graph_template.hpp"

namespace carplay {
namespace platform {
namespace kombi {

namespace {

// Offsets in a model's body.
const size_t kHandleAt = 0;
const size_t kModelIdAt = 4;
const size_t kModelTypeAt = 8;
const size_t kLengthAt = 9;      // u32: the body's length after kModelAt
const size_t kModelAt = 17;      // the model itself
const size_t kTypeEchoAt = 21;   // maneuver models repeat their type here
const size_t kBarAt = 22;        // ManeuverDistance: the red bar's percentage
const size_t kStateAt = 30;      // guidance state; also 0 in the destination clear
const size_t kDirectionAt = 33;  // ManeuverDescription
const size_t kTextFrom = 18;     // where the search for a string's byte-order mark starts

enum ModelType : uint8_t {
    kTextModel = 3,
    kDescriptionModel = 15,
    kDistanceModel = 29,
    kStateModel = 33,
};

// The methods this file looks at, by what they carry in the template.
const uint16_t kTextMethod = 0x0003;      // text resources
const uint16_t kRouteMethod = 0x0009;     // destination info, guidance state
const uint16_t kManeuverMethod = 0x000A;  // maneuver models
const uint16_t kGuidingMethod = 0x000B;   // guiding model

// The next maneuver's part of the template: through its first maneuver list, init and guidance state 2.
const size_t kNextManeuverCount = 14;

// The template's requests a graph of that extent is made of.
size_t templateCount(RouteGraph::Extent extent) {
    return extent == RouteGraph::kNextManeuver ? kNextManeuverCount : tmpl::phase_b_count;
}

uint8_t modelType(const Bytes& b) {
    return b.size() > kModelTypeAt ? b[kModelTypeAt] : 0;
}

uint32_t modelIndex(const Bytes& b) {
    return b.size() >= kModelTypeAt ? readBE32(&b[kModelIdAt]) & 0xFFFFFF : 0;
}

bool isModel(const Request& r, uint16_t method, uint8_t type) {
    return r.method == method && modelType(r.body) == type;
}

void updateLength(Bytes& b) {
    writeBE32(&b[kLengthAt], static_cast<uint32_t>(b.size() - kModelAt));
}

void appendUtf16(Bytes& b, uint32_t unit) {
    b.push_back(static_cast<uint8_t>(unit >> 8));
    b.push_back(static_cast<uint8_t>(unit));
}

// UTF-8 to UTF-16BE. A byte that doesn't start a whole character becomes U+FFFD, and so does a character UTF-16
// cannot hold or that UTF-8 does not allow (past U+10FFFF, a surrogate, an overlong form); U+10000 and above a pair.
Bytes utf16(const std::string& s) {
    Bytes out;
    for (size_t i = 0; i < s.size();) {
        const uint8_t lead = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0xFFFD;
        size_t width = 1;
        if (lead < 0x80) {
            cp = lead;
        } else if ((lead & 0xE0) == 0xC0) {
            width = 2;
            cp = lead & 0x1F;
        } else if ((lead & 0xF0) == 0xE0) {
            width = 3;
            cp = lead & 0x0F;
        } else if ((lead & 0xF8) == 0xF0) {
            width = 4;
            cp = lead & 0x07;
        }
        if (width > s.size() - i) {
            cp = 0xFFFD;
            width = 1;
        }
        for (size_t k = 1; k < width; ++k) {
            const uint8_t next = static_cast<uint8_t>(s[i + k]);
            if ((next & 0xC0) != 0x80) {
                cp = 0xFFFD;
                width = 1;
                break;
            }
            cp = cp << 6 | (next & 0x3F);
        }
        static const uint32_t kLeast[] = {0, 0, 0x80, 0x800, 0x10000};  // by width: shorter is an overlong form
        if (cp < kLeast[width] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            cp = 0xFFFD;  // width kept: the whole bad sequence is one replacement character
        }
        i += width;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            appendUtf16(out, static_cast<uint16_t>(0xD800 | cp >> 10));
            appendUtf16(out, static_cast<uint16_t>(0xDC00 | (cp & 0x3FF)));
        } else {
            appendUtf16(out, cp);
        }
    }
    return out;
}

// Replaces the UTF-16BE string at the first byte-order mark from kTextFrom. Its length byte, just before the mark,
// counts the mark, the characters and the 2-byte terminator. *after: where the bytes after the new string start. False
// when there is no string or the text doesn't fit the length byte.
bool replaceText(Bytes& b, const std::string& text, size_t* after) {
    for (size_t mark = kTextFrom; mark + 1 < b.size(); ++mark) {
        if (b[mark] != 0xFE || b[mark + 1] != 0xFF) {
            continue;
        }
        const size_t lengthAt = mark - 1, restAt = mark + b[lengthAt];
        if (restAt > b.size()) {
            return false;
        }
        const Bytes chars = utf16(text);
        const size_t length = 2 + chars.size() + 2;
        if (length > 0xFF) {
            return false;
        }
        Bytes rebuilt(b.begin(), b.begin() + static_cast<long>(lengthAt));
        rebuilt.push_back(static_cast<uint8_t>(length));
        rebuilt.push_back(0xFE);
        rebuilt.push_back(0xFF);
        rebuilt.insert(rebuilt.end(), chars.begin(), chars.end());
        rebuilt.push_back(0);
        rebuilt.push_back(0);
        rebuilt.insert(rebuilt.end(), b.begin() + static_cast<long>(restAt), b.end());
        b.swap(rebuilt);
        updateLength(b);
        if (after) {
            *after = mark + length;
        }
        return true;
    }
    return false;
}

}  // namespace

RouteGraph::RouteGraph(uint32_t handle, int bar) : handle_(handle), bar_(bar) {}

Request RouteGraph::copied(size_t templateIndex) const {
    const tmpl::Frame& t = tmpl::phase_b[templateIndex];
    Request r;
    r.method = t.method;
    r.body.assign(t.body, t.body + t.len);
    writeBE32(&r.body[kHandleAt], handle_);
    return r;
}

// Maneuver 0's own requests get the maneuver; every request gets our handle. False: unexpected layout.
bool RouteGraph::patch(Request& r, const ClusterManeuver& m) const {
    Bytes& b = r.body;
    writeBE32(&b[kHandleAt], handle_);
    if (modelIndex(b) != 0) {
        return true;
    }
    if (isModel(r, kManeuverMethod, kDescriptionModel)) {
        if (b.size() <= kDirectionAt || b[kTypeEchoAt] != kDescriptionModel) {
            return false;
        }
        b[kDirectionAt] = static_cast<uint8_t>(m.direction);
    } else if (isModel(r, kManeuverMethod, kDistanceModel)) {
        if (bar_ >= 0) {
            // The template's bar is 0 or 100.
            if (b.size() <= kBarAt || b[kTypeEchoAt] != kDistanceModel ||
                (b[kBarAt] != 0 && b[kBarAt] != 100 && b[kBarAt] != bar_)) {
                return false;
            }
            b[kBarAt] = static_cast<uint8_t>(bar_);
        }
        if (!m.distance.empty()) {
            size_t unitAt = 0;
            if (!replaceText(b, m.distance, &unitAt)) {
                return false;
            }
            if (m.unit >= 0) {
                // The template was captured in miles and feet.
                if (unitAt >= b.size() || (b[unitAt] != kClusterMiles && b[unitAt] != kClusterFeet)) {
                    return false;
                }
                b[unitAt] = static_cast<uint8_t>(m.unit);
            }
        }
    } else if (isModel(r, kTextMethod, kTextModel) && !m.road.empty()) {
        return replaceText(b, m.road, NULL);
    }
    return true;
}

bool RouteGraph::routeStart(const ClusterManeuver& m, std::vector<Request>& out,
                            Extent extent) const {
    out.clear();
    const size_t count = templateCount(extent);
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        out.push_back(copied(i));
        if (!patch(out.back(), m)) {
            out.clear();
            return false;
        }
    }
    return true;
}

bool RouteGraph::maneuverUpdate(const ClusterManeuver& m, bool withGuiding, std::vector<Request>& out,
                                Extent extent) const {
    out.clear();
    std::vector<Request> all;
    if (!routeStart(m, all, extent)) {
        return false;
    }
    // The block opens with the last maneuver-0 text resource and closes with the next guidance state.
    size_t from = all.size();
    for (size_t i = 0; i < all.size(); ++i) {
        if (isModel(all[i], kTextMethod, kTextModel) && modelIndex(all[i].body) == 0) {
            from = i;
        }
    }
    bool described = false, distanced = false;
    for (size_t i = from; i < all.size(); ++i) {
        const Request& r = all[i];
        if (r.method == kGuidingMethod && !withGuiding) {
            continue;
        }
        out.push_back(r);
        if (r.method == kManeuverMethod && modelIndex(r.body) == 0) {
            described = described || modelType(r.body) == kDescriptionModel;
            distanced = distanced || modelType(r.body) == kDistanceModel;
        }
        if (isModel(r, kRouteMethod, kStateModel)) {
            break;
        }
    }
    if (!described || !distanced || out.empty() || out.back().method != kRouteMethod) {
        out.clear();
        return false;
    }
    return true;
}

bool RouteGraph::distanceUpdate(const std::string& text, int unit, std::vector<Request>& out, Extent extent) const {
    out.clear();
    const size_t count = templateCount(extent);
    for (size_t i = count; i-- > 0;) {
        if (tmpl::phase_b[i].method != kManeuverMethod) {
            continue;
        }
        Request r = copied(i);
        if (modelType(r.body) != kDistanceModel || modelIndex(r.body) != 0) {
            continue;
        }
        if (!patch(r, ClusterManeuver(0, std::string(), text, unit))) {
            return false;
        }
        out.push_back(r);
        return true;
    }
    return false;
}

void RouteGraph::cancel(std::vector<Request>& out) const {
    out.clear();
    for (size_t i = 0; i < tmpl::cancel_count; ++i) {
        Request r;
        r.method = tmpl::cancel[i].method;
        r.body.assign(tmpl::cancel[i].body, tmpl::cancel[i].body + tmpl::cancel[i].len);
        writeBE32(&r.body[kHandleAt], handle_);
        out.push_back(r);
    }
}

void RouteGraph::cancelGuidance(std::vector<Request>& out) const {
    std::vector<Request> all;
    cancel(all);
    out.clear();
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].method == kRouteMethod && all[i].body.size() > kStateAt && all[i].body[kStateAt] == 0) {
            out.push_back(all[i]);
        }
    }
}

}  // namespace kombi
}  // namespace platform
}  // namespace carplay
