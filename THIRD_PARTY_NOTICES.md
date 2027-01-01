# Legal & Third-Party Notices

## License

EntryNav2-CarPlay is free software: you can redistribute it and/or modify it under the terms of the **GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version** (see [LICENSE](LICENSE)).

Copyright (c) 2026 Oğuz Karcan - EntryNav2-CarPlay

This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

**Exception pending:** files whose header says they are derived from EntryNav2-Android-Auto remain under the PolyForm Noncommercial License 1.0.0 until their author agrees to GPL-3.0 relicensing or they are rewritten.

---

## Third-Party Components & Upstreams

### EntryNav2-Android-Auto
- **Source:** <https://github.com/Jiraiya43/EntryNav2-Android-Auto>
- **License:** PolyForm Noncommercial License 1.0.0
- **Notice:**
  > Required Notice: Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
- **Scope:** BMW `HU_ENTRYNAV2` platform/HAL integration patterns, RHMI HMI integration, Wayland/IVI Volume Pill overlay, safe-mode deployment guards, vehicle coding detection, 6WA/KOMBI MOST navigation integration, route guidance on Ethernet clusters (SOME/IP), steering wheel thumbwheel rules (`thumbwheel.hpp`), and VMOST/ALPS/OMAP bindings.
- **Derived files of the Ethernet cluster (from 1.2.0-rc.7):** `kombi_someip`, `kombi_client`, `kombi_offer`, `kombi_graph`, `kombi_display`, `kombi_guide`, `kombi_nav`, `kombi_bmw_guidance` (each `.hpp` in `include/carplay/platform/` and `.cpp` in `src/platform/`), `include/carplay/platform/kombi_graph_template.hpp`, and in `tests/`: `kombi_fake_kombi.hpp`, `kombi_golden_frames.hpp`, `test_kombi_client.cpp`, `test_kombi_offer.cpp`, `test_kombi_ethernet.cpp`.
- **Method only (no code copied):** the fast head unit restart over vMOST in `head_unit_restart.cpp` and the loader check before a USB update follow the approach found and described by Jiraiya43; they are independent GPL-3.0-or-later implementations.
- **Method only (no code copied):** reading the gear over vMOST (`evo_knob.cpp`): the ids of its two functions and the value that means reverse were taken as facts from Jiraiya43's `platform/car_vehicle.cpp`.

### entry-carplay and Entrynav2-wired-carplay-no-wifi-port
- **Source:** <https://github.com/deathwalker80/entry-carplay>, <https://github.com/zukica/Entrynav2-wired-carplay-no-wifi-port>
- **Method only (no code copied):** how CarPlay's audio source is announced on vMOST, so the car connects it to its speakers without the FSC. `carplay_audio_source.cpp`, `vmost_audio_session.cpp` and `audio_source_helper.cpp` are independent GPL-3.0-or-later implementations.

### DiPlay
- **Source:** <https://github.com/shihabal3amri/DiPlay>
- **License:** GNU General Public License v3.0 (`GPL-3.0`)
- **Copyright:** Copyright (c) DiPlay contributors
- **Scope:** Reference and derived C++11 protocol implementations for iOS wired USBMUX v2, Apple Lockdown pairing, iAP2 link/session state machines, and AirPlay CarPlay bring-up.

### xcertplay
- **Source:** <https://github.com/shilapi/xcertplay>
- **License:** GNU General Public License v3.0 (`GPL-3.0`)
- **Scope:** DiPlay is derived from xcertplay. Several CarPlay core files still carry xcertplay source paths and identifiers (for example `com.shilapi.xcertplay`).

### LIVI
- **Source:** <https://github.com/f-io/LIVI>
- **License:** GNU General Public License v3.0 or later (`GPL-3.0-or-later`)
- **Copyright:** Copyright (C) 2025-2026 Lasse Heitgres
- **Scope:** LIVI is the original CarPlay stack that xcertplay and DiPlay were ported from. The CarPlay protocol code in this project (iAP2, AirPlay/CarPlay session, wired USB transport) therefore derives from LIVI through those ports.

> **License status:** the project is GPL-3.0-or-later because its CarPlay core derives from LIVI (via xcertplay and DiPlay). The EntryNav2-Android-Auto-derived files listed above keep their PolyForm Noncommercial notice while GPL-3.0 relicensing permission is requested from their author.

### Monocypher (`4.0.3`)
- **Source:** <https://monocypher.org/> (`third_party/monocypher/`)
- **License:** Dual-licensed under **BSD-2-Clause OR CC0-1.0** ([third_party/monocypher/LICENCE.md](third_party/monocypher/LICENCE.md))
- **Copyright:** Copyright (c) 2017-2023 Loup Vaillant, Michael Savage, Fabio Scotoni
- Redistribution and use in source and binary forms, with or without modification, are permitted provided that the above copyright notice and disclaimer are retained.

### OpenH264 (`v2.6.0`, decoder only)
- **Source:** <https://github.com/cisco/openh264> (`third_party/openh264/`), built from source; Cisco's own binary is not used
- **License:** BSD-2-Clause ([third_party/openh264/LICENSE](third_party/openh264/LICENSE))
- **Copyright:** Copyright (c) 2013, Cisco Systems
- **Scope:** decodes the iPhone's cluster map. One change of ours, described in [third_party/openh264/README.md](third_party/openh264/README.md).

### Roboto Condensed
- **Source:** <https://github.com/googlefonts/roboto-classic>
- **License:** SIL Open Font License 1.1 (<https://openfontlicense.org>)
- **Copyright:** Copyright 2011 The Roboto Project Authors
- **Scope:** the letters of the startup screen are pictures drawn from this font (`src/platform/splash_font.inc`). The font file itself is not included.

---

## Trademark & Independence Notice

- **Apple**, **CarPlay**, and **iPhone** are registered trademarks of Apple Inc.
- **BMW**, **MINI**, and **iDrive** are registered trademarks of Bayerische Motoren Werke AG.
- EntryNav2-CarPlay is an independent, unofficial project and is not affiliated with, endorsed by, or sponsored by Apple Inc. or BMW AG.
