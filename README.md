<div align="center">

[<img src="docs/images/install-video.jpg" alt="Watch the installation video on YouTube" width="60%">](https://youtu.be/QbVBfGoI7BE)

**[▶ Watch the installation video](https://youtu.be/QbVBfGoI7BE)**

[![Download for Windows](https://img.shields.io/badge/Download-Windows-2272c4?style=for-the-badge)](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/download/installer-v1.0.1/EntryNav2-CarPlay-Installer-1.0.1-windows-amd64.exe)
[![Download for macOS](https://img.shields.io/badge/Download-macOS-2272c4?style=for-the-badge)](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/download/installer-v1.0.1/EntryNav2-CarPlay-Installer-1.0.1-macos-universal.dmg)
[![Download for Linux](https://img.shields.io/badge/Download-Linux-2272c4?style=for-the-badge)](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/download/installer-v1.0.1/EntryNav2-CarPlay-Installer-1.0.1-linux-amd64.AppImage)

<sub>Desktop app that installs CarPlay over an ENET cable. Needs open SSH access. [Read this first](#desktop-app): most of it has not been tested in a car yet.</sub>

# Apple CarPlay for BMW and MINI (EntryNav2 / EntryEvo)

**Apple CarPlay for BMW and MINI cars with the EntryNav2 (`HU_ENTRYNAV2`) head unit, over USB or wireless.**<br>
No MMI box and no extra screen. Runs alongside the car's own Bluetooth and [`EntryNav2-Android-Auto`](https://github.com/Jiraiya43/EntryNav2-Android-Auto).

[![CI](https://github.com/oguzkarcan/EntryNav2-CarPlay/actions/workflows/ci.yml/badge.svg)](https://github.com/oguzkarcan/EntryNav2-CarPlay/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/oguzkarcan/EntryNav2-CarPlay?sort=semver)](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases)
[![Downloads](https://img.shields.io/github/downloads/oguzkarcan/EntryNav2-CarPlay/total?color=success)](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases)
[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-blue)](LICENSE)
[![Sponsor](https://img.shields.io/badge/Sponsor-GitHub-EA4AAA?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/oguzkarcan)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/oguzkarcan)

[Is my car supported?](docs/COMPATIBILITY.md) · [Quick start](#quick-start) · [Versions](#versions) · [Installation](#installation) · [Building](#building-from-source) · [Support](#support) · [Acknowledgements](#acknowledgements)

</div>


> **📱 iPhone app in the works:** I'm building an app that installs CarPlay on the head unit straight from an iPhone, and I would like to publish it on the App Store. Apple charges $99 a year for a developer account, so [donations](#support) will go toward that first. The app is not ready yet, and Apple has to approve it, so I can't promise a release or a date.

## Features

- **USB CarPlay:** works on the reference car, with the controller, steering wheel buttons and reversing camera.
- **Displays:** supports `6.5"` (`800×480`), `8.8"` (`1280×480`), and `10.25"` (`1440×540`) EntryNav2 screens automatically.
- **Wireless CarPlay:** built in, but still being tested. Needs a head unit with Wi-Fi. From `v0.4.5-beta.3` the head unit calls the iPhone itself. My BMW can lose its connection to the car meanwhile.
- **Wireless CarPlay dongles:** experimental support for 2-in-1 USB dongles, off by default. Not every dongle works: see [Before you buy a dongle](#before-you-buy-a-dongle).
- **Sound:** music and calls play through the car's own Bluetooth. CarPlay can also play directly on the car's speakers, which is experimental and off by default.
- **Phone calls:** answer or decline with the iDrive controller or the telephone key on the steering wheel. With Bluetooth sound, iDrive's own call screen can show over CarPlay for a moment.
- **Native controls:** the iDrive controller on F- and G-series, hard keys, touchscreen, and a short press on the steering wheel voice button for Siri.
- **Fits into iDrive:** opens from **Media → Apple CarPlay**, steps aside for the reversing camera and parking sensors, and can be installed next to Android Auto. Where iDrive cannot show the CarPlay menu, CarPlay (from `v0.4.5-beta.3`) starts by itself about a minute after the head unit and waits for the iPhone on the USB cable. It steps aside for the reversing camera if the car reports the gear, but not for the parking sensors, and iDrive reacts to the controller and the touchscreen at the same time. [Coding](docs/COMPATIBILITY.md) can bring the menu back.
- **Cluster arrows:** turn arrows from Apple Maps in the instrument cluster on F-series cars with the 6WA display. Waze does not send the data this needs. Still being tested on the road. *Cluster navigation (experimental)* in the CarPlay menu turns them off and on.
- **Cluster arrows on Ethernet clusters:** the same arrows for cars whose cluster is on the car's Ethernet, such as the F40, the F44 and the G-series. Not tested by us in a car yet. An arrow shows from one mile before the turn. A car without factory navigation also needs its cluster coded for navigation. On a DKOMBI5 cluster these are `NAVI_ENABLE`, `CB_NAVI`, `WIDGET_NAVI_ENABLE` and `CB_WIDGET_NAVI` in FDL coding 3000, and `PIA_KI_NAVI`, `PIA_KI_NAVI_PORTIERUNG`, `PIA_WIDGET_NAVI` and `PIA_WIDGET_NAVI_PORTIERUNG` in 3007. On such a car CarPlay also turns the compass in the cluster, while *Cluster navigation (experimental)* is on; without it the compass always shows N.
- **Map in an Ethernet cluster (experimental):** the iPhone's own map beside the arrow, from Apple Maps or Google Maps. Off by default. *Cluster map (experimental)* in the CarPlay menu turns it on; CarPlay then starts again. The menu has this setting only on a car with such a cluster, once CarPlay has found it. It shows from 300 m before a turn. While the map is up, the cluster stays on its map page: the other pages of the on-board computer open only for a moment. Tried in one car, an F44 with a DKOMBI5 cluster. It needs the arrows above, and about a third to a half of one of the head unit's two processor cores while it shows.
- **Updates from a USB stick:** from `v0.4.0` on, later versions install without a laptop.
- **Logs on a USB stick:** copy logs from the iDrive menu, no laptop needed.
- **Reversible:** the installer backs up every file it changes, and `uninstall.sh` puts them back.

## Buttons

| Button | What it does |
|---|---|
| **MEDIA**, two quick presses | Goes back to CarPlay while it is connected in the background |
| **MENU** or **OPTION** | Leaves CarPlay and shows iDrive. CarPlay stays connected |
| **MAP** or **NAV**, in CarPlay | Opens Apple Maps |
| **MEDIA**, in CarPlay | Opens Now Playing |
| **COM**, in CarPlay | Opens the iPhone's Phone app. During a call through the car's own Bluetooth it opens iDrive's phone page |
| Previous and next on the radio panel | Changes the song, with *Car speakers* on |
| Controller's touch surface | One finger scrolls lists, turns pages and moves the map; two fingers zoom the map. On controllers that have one |
| Steering wheel thumbwheel, turned | Changes the song, one per turn, with *Car speakers* on: down for next, up for previous. During a call, and while the instrument cluster shows a list after the telephone (4 seconds after your last input), MODE or voice button (10 to 12 seconds), it only scrolls that list |
| Steering wheel thumbwheel, short press | Play or pause, with *Car speakers* on. While the cluster shows a list, it only picks from the list |
| Steering wheel voice button, short press | Siri |
| Steering wheel voice button, long press | BMW's own voice assistant, from `v0.4.5-beta.3` |
| Steering wheel telephone key | Answers a call. A second press hangs up |

## Experimental settings

Both are in the CarPlay menu and off by default. If CarPlay is running, it restarts by itself when you change one. During a call or in reverse it waits until that is over.

| Setting | What it does |
|---|---|
| **Wireless dongle** | For 2-in-1 wireless CarPlay USB dongles. Also turns on *USB cable instead of wireless* and *Car speakers*: a dongle sends calls and music through CarPlay only, so with Bluetooth sound a call can stay silent. If calls work over the car's Bluetooth with your dongle, you can untick *Car speakers* again. Screen, music and calls worked with one dongle in our F20; [other models may not work](#before-you-buy-a-dongle). Leave it off if you use a cable |
| **Car speakers** | Plays CarPlay sound directly on the car's speakers instead of over Bluetooth. No FSC code needed. Music and calls worked in our F20 with `v0.4.3`; other cars are still reporting ([#13](https://github.com/oguzkarcan/EntryNav2-CarPlay/issues/13), [#51](https://github.com/oguzkarcan/EntryNav2-CarPlay/issues/51)). If the car refuses, CarPlay goes back to Bluetooth by itself |

Try these while parked first.

### Before you buy a dongle

A USB cable is the safest choice. Most wireless dongles have never been tried with this project, and some do not work, so we can't recommend a model.

- **Buy a 2-in-1 wireless CarPlay dongle that you can return.** Some worked in our tests; others stayed on *Connecting to iPhone…*, even in the same car.
- **Do not buy a USB Wi-Fi adapter.** It is not a CarPlay dongle and is not supported.
- **Use `v0.4.4` or newer.** If music comes late, turn *Car speakers* off and use the car's Bluetooth for sound.

**Check your head unit first.** On some older software no dongle can work, because the USB port cannot change its role. This was the case on `201705111141` and `201708081739`. With SSH open, this command only reads:

```sh
ssh root@169.254.1.0 'ls /sys/class/udc'
```

If `48890000.usb` is not in the list, do not buy a dongle. If it is, the port is fine, but the dongle itself may still not work.

## Screenshots

| iDrive Media menu | CarPlay menu |
| :---: | :---: |
| <img src="docs/images/idrive-media-menu.svg" alt="Drawing of the iDrive Media menu with Android Auto and Apple CarPlay" width="380"> | <img src="docs/images/idrive-carplay-menu.svg" alt="Drawing of the CarPlay menu in iDrive" width="380"> |

## Quick start

Not sure your car has the right head unit? See **[Is my car supported?](docs/COMPATIBILITY.md)** first.

**You need:** a BMW or MINI with the EntryNav2 (EntryEvo, `HU_ENTRYNAV2`) head unit, root SSH access to it, an ENET cable, and a USB **data** cable for the iPhone.

1. **Download** the file ending in `-armhf.tar.gz` from the [latest release](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/latest).
2. **Install** it over SSH with the [steps below](#installation). Park the car and keep the ignition on.
3. **For sound:** pair the iPhone with the car's Bluetooth.
4. **For USB:** open **Media → Apple CarPlay**, turn on *USB cable instead of wireless*, and plug in the iPhone.<br>
   **For wireless:** leave that option off and connect the iPhone to the car's Bluetooth. Up to `v0.4.5-beta.1` you also have to change `wireless=0` to `wireless=1` in `/var/local/data/CarPlay/carplay.conf`. If the menu shows *Connection failed - use USB cable*, the car's Wi-Fi is probably missing or too weak: use the cable.
5. Select **Start Apple CarPlay**.

More settings are in [docs/CONNECTIVITY.md](docs/CONNECTIVITY.md).

## Versions

| | |
|---|---|
| **Stable** | [Latest release](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/latest), recommended for most people |
| **Older and test versions** | [All releases](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases) |

Head unit restarts have been reported by some users ([#11](https://github.com/oguzkarcan/EntryNav2-CarPlay/issues/11)). If it happens to you, please send the logs.

The development history is in [PROGRESS.md](PROGRESS.md).

## Installation

Park the car and leave the ignition on until the head unit has restarted.

The [installation video](https://youtu.be/QbVBfGoI7BE) (6 minutes, English with Turkish subtitles) shows the desktop app and the SSH steps.

<a id="desktop-app-beta"></a>

### Desktop app

An app for Windows, macOS and Linux that installs, updates and removes CarPlay over the ENET cable, without a terminal. It needs root SSH access that already works.

**[Download Desktop installer 1.0.1](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/installer-v1.0.1)** · [Guide](docs/DESKTOP_INSTALLER.md)

A first install with the macOS app worked in our F20. Updating and removing with the app, and the Windows and Linux versions, have not been tested in a car yet. The SSH steps below are still the proven way.

### First install

On your computer, in the folder with the downloaded file (replace `VERSION` with the one in its name):

```sh
mkdir -p carplay-stage
tar -xzf entrynav2-carplay-VERSION-armhf.tar.gz -C carplay-stage
ssh root@169.254.1.0 'mkdir -p /tmp/carplay-stage'
scp -r carplay-stage/install-root carplay-stage/deploy root@169.254.1.0:/tmp/carplay-stage/
```

If `scp` complains about `sftp`, use `scp -O -r` instead.

Then run these one at a time:

```sh
# 1. Check the head unit. Changes nothing. Stop here if a line starts with @block.
ssh root@169.254.1.0 '
  LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
  XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 \
  /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat
'

# 2. Show what would be installed. Changes nothing.
ssh root@169.254.1.0 'sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run'

# 3. Install and restart.
ssh root@169.254.1.0 'sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe && systemctl reboot'
```

The screen can stay black for about three minutes during the restart. This is normal.

### Update

- **From `v0.4.2-beta.6` or newer:** use a USB stick. Settings are kept. See [the steps](docs/USB_UPDATE.md).
- **From `v0.4.0` through `v0.4.2-beta.5` (or older):** the update signing key changed in `v0.4.2-beta.6`, so this step requires a one-time SSH install. Note down your settings, [uninstall](#uninstall) the old version without restarting, then follow [First install](#first-install) with the new file. Future updates from `v0.4.2` onward can use a USB stick again.

### Uninstall

Run on the head unit:

```sh
sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run   # shows what it will do
sh /var/local/data/CarPlay/.install-backup/uninstall.sh
systemctl reboot
```

### Turn CarPlay off without uninstalling

Select **Stop Apple CarPlay** in the menu. To also keep it from starting again, run this on the head unit:

```sh
touch /var/local/data/CarPlay/killswitch   # delete this file to allow CarPlay again
kill $(pidof carplayd)                     # stops it now, if it is running
```

### Collecting logs for bug reports

Easiest way: turn on **Keep logs** in the CarPlay menu, repeat the problem, plug in a FAT32 USB stick, and select **Copy logs to USB stick**.

Over SSH:

```sh
scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
scp root@169.254.1.0:/var/local/data/CarPlay/carplayd.log .   # only there if Keep logs was on
scp root@169.254.1.0:/tmp/entry-carplay-service.log .
```

> [!CAUTION]
> Before posting logs publicly, remove VINs, Bluetooth/Wi-Fi MACs, device names, serial numbers, UDIDs, keys, and IP addresses other than `169.254.x.x`.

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
    D -- SOME/IP over Ethernet --> E[Ethernet Cluster]
```

- **Protocol core** (`src/core/`, `include/carplay/`): C++11 (`-std=gnu++0x`, GCC 4.7 compatible) iAP2, USBMUX/Lockdown, HAP/AirPlay crypto (vendored Monocypher 4.0.3), RTSP/bplist/TLV8, HID, H.264 screen stream, and audio/NTP.
- **Platform & HMI layer** (`src/platform/`, `src/hmi/`, `src/daemon/`, `hmiapp/`): `dlopen()`-only bindings for `libxsvideo`, `omapdrm`, `LayerManager`, `libvmostclient`, `libasound`, `usbfs`/TAP, ALPS SPP, `wland`, `/dev/i2c-0` MFi coprocessor, and the `HmiMain3D` RHMI plugin.

## Building from source

No BMW headers or car sysroot are required to build (all vehicle libraries are loaded via `dlopen()`). See [docs/BUILD.md](docs/BUILD.md) for Linux, Windows, Docker Debian 7 `wheezy` (GCC 4.7.2 ARMv7), and fuzzing details.

```sh
make test-host                                           # build & run the host tests
make arm-daemon arm-hmiapp                               # cross-compile ARMv7 binaries (GCC 4.7.2 armhf)
make BUILD_DIR=build/arm-entrynav2 hmiapp-res install-layout
```

## Support

EntryNav2-CarPlay is free and open source. If it helped you and you would like to support ongoing development and vehicle testing:

[![GitHub Sponsors](https://img.shields.io/badge/Sponsor%20on-GitHub%20Sponsors-EA4AAA?style=for-the-badge&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/oguzkarcan)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-oguzkarcan-FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/oguzkarcan)

## Acknowledgements

- **[EntryNav2-Android-Auto](https://github.com/Jiraiya43/EntryNav2-Android-Auto)** by **Jiraiya43** (`PolyForm-Noncommercial-1.0.0`) — huge thanks for the foundational `HU_ENTRYNAV2` research and platform integration reference: RHMI HMI plugin ABI, Wayland/IVI Volume Pill overlay, vehicle coding auto-detection, safe-mode deployment guards, 6WA/KOMBI MOST navigation integration, turn arrows on Ethernet clusters, and VMOST/ALPS/OMAP platform bindings.
  > Required Notice: Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
- **[deathwalker80/entry-carplay](https://github.com/deathwalker80/entry-carplay)** and **[zukica/Entrynav2-wired-carplay-no-wifi-port](https://github.com/zukica/Entrynav2-wired-carplay-no-wifi-port)** — worked out how CarPlay sound reaches the car's speakers without the FSC. The code here is an independent implementation.
- **[LIVI](https://github.com/f-io/LIVI)** by Lasse Heitgres (`GPL-3.0-or-later`) — the original CarPlay stack that the CarPlay protocol code here derives from.

## License & Disclaimer

© 2026 Oğuz Karcan. EntryNav2-CarPlay is released under the **[GNU General Public License v3.0 or later](LICENSE)**, with one exception:

> **Not for commercial use as a whole:** some files in the BMW platform layer derive from [EntryNav2-Android-Auto](https://github.com/Jiraiya43/EntryNav2-Android-Auto) by Jiraiya43 and stay under the PolyForm Noncommercial License 1.0.0, until the author agrees to GPL-3.0 relicensing or the files are rewritten. Each of those files says so in its header.

The CarPlay core derives from LIVI (GPL-3.0-or-later) through xcertplay and DiPlay. All third-party notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

> Required Notice: Copyright (c) 2026 Oğuz Karcan - EntryNav2-CarPlay

Apple, CarPlay, and iPhone are registered trademarks of Apple Inc. BMW, MINI, and iDrive are registered trademarks of BMW AG. This software comes as is, without warranty; use it only on a vehicle you own or have permission to modify.
