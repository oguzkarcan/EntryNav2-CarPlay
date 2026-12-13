<div align="center">

<img src="docs/images/carplay-live.jpg" alt="Apple CarPlay running natively on a BMW F20 EntryNav2 iDrive screen" width="90%">

# EntryNav2 (EntryEvo) Apple CarPlay

**Apple CarPlay in BMW iDrive on the EntryNav2 (`HU_ENTRYNAV2`) head unit, over USB or wireless.**<br>
No MMI box, no extra screen, and runs cleanly alongside OEM BMW / MINI Bluetooth audio and [`EntryNav2-Android-Auto`](https://github.com/Jiraiya43/EntryNav2-Android-Auto).

[![CI](https://github.com/oguzkarcan/EntryNav2-CarPlay/actions/workflows/ci.yml/badge.svg)](https://github.com/oguzkarcan/EntryNav2-CarPlay/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/oguzkarcan/EntryNav2-CarPlay?sort=semver)](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases)
[![Downloads](https://img.shields.io/github/downloads/oguzkarcan/EntryNav2-CarPlay/total?color=success)](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases)
[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)](LICENSE)
[![Sponsor](https://img.shields.io/badge/Sponsor-GitHub-EA4AAA?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/oguzkarcan)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/oguzkarcan)

[Quick start](#quick-start) · [Screenshots](#screenshots) · [Status](#status) · [Installation](#installation) · [Building](#building-from-source) · [Support](#support) · [Acknowledgements](#acknowledgements)

</div>


## Features

<table>
<tr>
<td width="50%" valign="top">

**🔌 USB & Wireless CarPlay**<br>
Wired USB CarPlay (iAP2 over USB + CDC-NCM TAP IPv6 + shared `/dev/i2c-0` MFi auth) is verified live with zero resets and zero CoreDumps. Wireless CarPlay (Bluetooth ALPS SPP + `wland` AP) is implemented and under vehicle testing.

</td>
<td width="50%" valign="top">

**🎛️ Native BMW and MINI controls**<br>
F-series 5-key ZBE3 and G-series controller mapping (auto-detected without reading VIN), hard keys, touchscreen switch, and steering wheel voice button (short press starts Siri while keeping long-press vehicle voice).

</td>
</tr>
<tr>
<td valign="top">

**🚗 Lives alongside iDrive & Android Auto**<br>
Launched from **Media → Apple CarPlay** (`HmiMain3D` plugin) with OEM BMW Bluetooth audio uninterrupted, Wayland/IVI Volume Pill overlay, reverse/PDC exit & recovery, OEM BMW return icon, and side-by-side coexistence with `EntryAad`.

</td>
<td valign="top">

**🧭 6WA cluster guidance**<br>
Decodes CarPlay iAP2 turn-by-turn navigation onto F-series 6WA/KOMBI MOST `HUD_Terminal` (host + ARMv7 verified; live driving verification ongoing).

</td>
</tr>
<tr>
<td valign="top">

**🔄 USB logs & updates**<br>
Bounded rotating logs (`Keep logs`), one-click `Copy logs to USB stick`, and Ed25519-signed `Update from USB stick` right from the iDrive menu.

</td>
<td valign="top">

**↩️ Always reversible**<br>
`install.sh` backs up touched files byte-for-byte into `/var/local/data/CarPlay/.install-backup/` with a persistent `uninstall.sh`, safe-mode defaults, kill switch, and crash-loop guard.

</td>
</tr>
</table>

## Screenshots

| iDrive Media Menu (`EntryAad` + `EntryCarPlay` Coexistence) | `EntryCarPlay` Menu |
| :---: | :---: |
| ![iDrive Media Menu with Android Auto and Apple CarPlay](docs/images/idrive-media-coexistence.jpg) | ![EntryCarPlay iDrive Menu](docs/images/idrive-carplay-menu.jpg) |

## Quick start

1. **Requirements:** BMW `HU_ENTRYNAV2` (EntryEvo), ENET cable (`root@169.254.1.0` SSH access), and a certified Lightning or USB-C **data** cable for wired CarPlay.
2. **Download** the latest release archive (`entrynav2-carplay-v0.3.1-armhf.tar.gz`) from [Releases](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/latest).
3. **Check & install once over SSH** (`--compat` → `--dry-run` → `--mode safe` → `systemctl reboot`); see [Installation](#installation) below and [docs/CAR_VISIT.md](docs/CAR_VISIT.md).
4. **Enable wired or wireless** in `/var/local/data/CarPlay/carplay.conf` (or toggle *USB cable instead of wireless* in the iDrive menu). Wired mode uses the head unit's MFi chip (`mfi_i2c=/dev/i2c-0:0x10`) automatically; set `mfi_i2c=` (empty) only to opt out.
5. **Start:** In iDrive, open **Media → Apple CarPlay → Start Apple CarPlay**.

## Status

| | |
|---|---|
| **Latest stable release** | [`v0.3.1`](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/v0.3.1) — wired CarPlay enables the MFi coprocessor (`/dev/i2c-0:0x10`) by default, fixing "keeps connecting, then fails" after the iPhone's Trust prompt (#2, #4). [`v0.3.0`](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/v0.3.0) — automatic 6WA cluster guidance field creation & adoption on cars without BMW navigation (ported from `EntryNav2-Android-Auto` PR #381), iDrive touch hand-back under camera/PDC/pop-ups (#380), and commercial license lock removed |
| **Experimental pre-releases** | [`v0.2.5`](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/v0.2.5) – [`v0.2.9`](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/v0.2.9) — ID6L Home Screen CarPlay bar enabled by default (known `HmiMain3D` crash; in `v0.2.10` opt-in via `/var/local/data/CarPlay/enable-home-bar`) |
| **Reference car** | `2017 BMW F20 HU_ENTRYNAV2` (`/etc/version` `202402191339`) — wired CarPlay, ZBE3, Volume Pill, PDC recovery, coding auto-detect, and `EntryAad` coexistence verified with 0 resets / 0 CoreDumps |
| **Known limitation** | If `ddp_handoff=1` is used, a full `systemctl reboot` (~3 min) is required to restore native `DDPServer` / BMW Bluetooth audio ([docs/COEXISTENCE.md](docs/COEXISTENCE.md)). Default `ddp_handoff=0` keeps Bluetooth audio uninterrupted |
| **Development log** | [PROGRESS.md](PROGRESS.md) |

## Installation

Prefer installing from a phone instead of a PC? See [EntryNav2 Installer (Android)](docs/ANDROID_INSTALLER.md).

<details>
<summary><strong>SSH install, uninstall, kill switch &amp; bug-report logs</strong></summary>

### Install (from a release archive)

Unpack the release archive so `install-root/` and `deploy/` are staged on the head unit:

```sh
tar -xzf entrynav2-carplay-v0.3.1-armhf.tar.gz -C /tmp/carplay-stage-local
scp -r /tmp/carplay-stage-local/* root@169.254.1.0:/tmp/carplay-stage

# 1. Read-only compatibility self-check (abort if any core item prints @block)
ssh root@169.254.1.0 '
  LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
  XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 \
  /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat
'

# 2. Dry-run preview (makes zero changes)
ssh root@169.254.1.0 'sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run'

# 3. Safe-mode install + reboot (~3 min; ignition cycle alone does not reload HMI plugins)
ssh root@169.254.1.0 'sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe && systemctl reboot'
```

### Kill switch &amp; uninstall

```sh
# Disable carplayd immediately without remounting /:
touch /var/local/data/CarPlay/killswitch
touch /tmp/entry-carplay-service/STOP

# Full byte-for-byte rollback (add --keep-data to keep /var/local/data/CarPlay/):
sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run
sh /var/local/data/CarPlay/.install-backup/uninstall.sh
systemctl reboot
```

### Collecting logs for bug reports

```sh
scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
scp root@169.254.1.0:/tmp/entry-carplay-service.log .
```

> [!CAUTION]
> Before posting logs publicly, redact VINs, Bluetooth/Wi-Fi MACs, device names, serial numbers, UDIDs, keys, and non-`169.254.x.x` IPs. Full guide: [docs/CAR_VISIT.md](docs/CAR_VISIT.md).

</details>

## How it works

```mermaid
flowchart LR
    P[iPhone]
    subgraph HU[BMW HU_ENTRYNAV2]
        A[iDrive Plugin<br/>libEntryCarPlay.so] --> D[Daemon<br/>carplayd]
        D --> V[Hardware H.264<br/>libxsvideo + omapdrm + LayerManager]
        I[ZBE3, Touch, Steering Wheel] --> D
    end
    P -- USB iAP2 + CDC-NCM / BT + Wi-Fi --> D
    D -- MOST HUD_Terminal --> K[6WA Cluster]
```

- **Protocol core** (`src/core/`, `include/carplay/`): C++11 (`-std=gnu++0x`, GCC 4.7 compatible) iAP2, USBMUX/Lockdown, HAP/AirPlay crypto (vendored Monocypher 4.0.3), RTSP/bplist/TLV8, HID, H.264 screen stream, and audio/NTP.
- **Platform & HMI layer** (`src/platform/`, `src/hmi/`, `src/daemon/`, `hmiapp/`): `dlopen()`-only bindings for `libxsvideo`, `omapdrm`, `LayerManager`, `libvmostclient`, `libasound`, `usbfs`/TAP, ALPS SPP, `wland`, `/dev/i2c-0` MFi coprocessor, and the `HmiMain3D` RHMI plugin.

## Building from source

No BMW headers or car sysroot are required to build (all vehicle libraries are loaded via `dlopen()`). See [docs/BUILD.md](docs/BUILD.md) for Linux, Windows, Docker Debian 7 `wheezy` (GCC 4.7.2 ARMv7), and fuzzing details.

```sh
make test-host                                           # build & run all 55 host test suites + RHMI ID check
make arm-daemon arm-hmiapp                               # cross-compile ARMv7 binaries (GCC 4.7.2 armhf)
make BUILD_DIR=build/arm-entrynav2 hmiapp-res install-layout
```

## Support

EntryNav2-CarPlay is free and open source. If it helped you and you would like to support ongoing development and vehicle testing:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor%20on-GitHub%20Sponsors-EA4AAA?style=for-the-badge&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/oguzkarcan)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-oguzkarcan-FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/oguzkarcan)

## Acknowledgements

- **[EntryNav2-Android-Auto](https://github.com/Jiraiya43/EntryNav2-Android-Auto)** by **Jiraiya43** (`PolyForm-Noncommercial-1.0.0`) — huge thanks for the foundational `HU_ENTRYNAV2` research and platform integration reference: RHMI HMI plugin ABI, Wayland/IVI Volume Pill overlay, vehicle coding auto-detection, safe-mode deployment guards, 6WA/KOMBI MOST navigation integration, and VMOST/ALPS/OMAP platform bindings.
  > Required Notice: Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
- **[DiPlay](https://github.com/shihabal3amri/DiPlay)** (`GPL-3.0`) — protocol reference for iOS wired USBMUX v2, Apple Lockdown pairing/`StartService("com.apple.carkit.service")`, iAP2 link/control sessions, and AirPlay CarPlay bring-up.
- **[LIVI](https://github.com/f-io/LIVI)** by Lasse Heitgres (`GPL-3.0-or-later`) — the original CarPlay stack. xcertplay and DiPlay are ports of LIVI, so the CarPlay protocol code here derives from LIVI.
- **[xcertplay](https://github.com/shilapi/xcertplay)** (`GPL-3.0`) — the port of LIVI that DiPlay is based on.

## License & Disclaimer

© 2026 Oğuz Karcan. EntryNav2-CarPlay is free software under the **[GNU General Public License v3.0 or later](LICENSE)**. You may use, modify, and share it, including commercially, as long as you keep the license and notices, and anyone who distributes modified versions also publishes their source under the GPL.

The CarPlay core derives from [LIVI](https://github.com/f-io/LIVI) (GPL-3.0-or-later) through xcertplay and DiPlay.

> **Files derived from EntryNav2-Android-Auto:** some files in the BMW platform layer derive from [EntryNav2-Android-Auto](https://github.com/Jiraiya43/EntryNav2-Android-Auto) by Jiraiya43, which is licensed under PolyForm Noncommercial 1.0.0. Those files keep their original notice, and their noncommercial terms still apply, until the author agrees to GPL-3.0 relicensing or the files are rewritten. Do not use them commercially. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

> Required Notice: Copyright (c) 2026 Oğuz Karcan - EntryNav2-CarPlay

Third-party attributions and notices (including vendored **Monocypher 4.0.3**, `BSD-2-Clause OR CC0-1.0`) are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Apple, CarPlay, and iPhone are registered trademarks of Apple Inc. BMW, MINI, and iDrive are registered trademarks of BMW AG. This software comes as is, without warranty; use it only on a vehicle you own or have permission to modify.
