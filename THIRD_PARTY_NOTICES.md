# Legal & Third-Party Notices

## License (Noncommercial Use Only)

EntryNav2-CarPlay is made available under the **PolyForm Noncommercial License 1.0.0** (see [LICENSE](LICENSE)).

> Required Notice: Copyright (c) 2026 Oğuz Karcan - EntryNav2-CarPlay

Personal, educational, and other noncommercial uses are permitted under the terms of the PolyForm Noncommercial License 1.0.0. Commercial use, resale, or commercial distribution is prohibited without separate written authorization from all relevant rights holders.

---

## Third-Party Components & Upstreams

### EntryNav2-Android-Auto
- **Source:** <https://github.com/Jiraiya43/EntryNav2-Android-Auto>
- **License:** PolyForm Noncommercial License 1.0.0
- **Notice:**
  > Required Notice: Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
- **Scope:** BMW `HU_ENTRYNAV2` platform/HAL integration patterns, RHMI HMI integration, Wayland/IVI Volume Pill overlay, safe-mode deployment guards, vehicle coding detection, 6WA/KOMBI MOST navigation integration, and VMOST/ALPS/OMAP bindings.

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

> **License status:** the CarPlay core derives from GPL-3.0 code (LIVI → xcertplay → DiPlay), while parts of the BMW platform layer derive from EntryNav2-Android-Auto (PolyForm Noncommercial 1.0.0). We are working with the upstream authors to resolve this, with the goal of releasing the project under GPL-3.0.

### Monocypher (`4.0.3`)
- **Source:** <https://monocypher.org/> (`third_party/monocypher/`)
- **License:** Dual-licensed under **BSD-2-Clause OR CC0-1.0** ([third_party/monocypher/LICENCE.md](third_party/monocypher/LICENCE.md))
- **Copyright:** Copyright (c) 2017-2023 Loup Vaillant, Michael Savage, Fabio Scotoni
- Redistribution and use in source and binary forms, with or without modification, are permitted provided that the above copyright notice and disclaimer are retained.

---

## Trademark & Independence Notice

- **Apple**, **CarPlay**, and **iPhone** are registered trademarks of Apple Inc.
- **BMW**, **MINI**, and **iDrive** are registered trademarks of Bayerische Motoren Werke AG.
- EntryNav2-CarPlay is an independent, unofficial project and is not affiliated with, endorsed by, or sponsored by Apple Inc. or BMW AG.
