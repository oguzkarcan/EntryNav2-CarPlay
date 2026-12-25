// Derived from EntryNav2-Android-Auto 1.2.0-rc.7 platform/evo_bmw_guidance.hpp.
// Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Is the BMW navigation guiding? One attribute getter on the head unit's session bus; it changes nothing.

// Lets the arrows on an Ethernet cluster give way to BMW guidance (kombi_nav.hpp). Asked only on a car that is not known
// to be without BMW navigation. libdbus is loaded at run time, as alps_spp.hpp does.
#ifndef CARPLAY_PLATFORM_KOMBI_BMW_GUIDANCE_HPP
#define CARPLAY_PLATFORM_KOMBI_BMW_GUIDANCE_HPP

namespace carplay {
namespace platform {
namespace kombi {

// 1 = BMW guidance active, 0 = not active or no BMW navigation on the bus, -1 = unknown (no bus, no answer in time).
// May block for up to 1 s. Call from one thread only; reconnects by itself.
int probeBmwGuidance();
// Closes the private D-Bus connection (same thread, or after it has ended).
void closeBmwGuidance();

}  // namespace kombi
}  // namespace platform
}  // namespace carplay

#endif
