# EntryNav2-CarPlay

C++11 (`-std=gnu++0x`, GCC 4.7 compatible) Apple CarPlay receiver core and platform daemon targeting BMW `HU_ENTRYNAV2` (EntryEVO / OMAP5 / Linux 3.12), supporting **both Wired USB (iAP2 over USB + CDC-NCM TAP IPv6)** and **Wireless (Bluetooth ALPS SPP iAP2 + Wi-Fi AP/mDNS)** transports.

> [!NOTE]
> **Noncommercial Use Only:** This project is licensed under the **PolyForm Noncommercial License 1.0.0** ([LICENSE](LICENSE)) — free for personal and noncommercial use; commercial use and resale are prohibited.

> [!NOTE]
> **Current Version (`v0.2.9`):** Live wired CarPlay video, iDrive ZBE3 controller & hard keys (including short-press steering wheel voice key for Siri), shared MFi I2C coprocessor auth (with `DDPServer` and BMW Bluetooth audio uninterrupted), Volume Pill overlay, reverse/PDC exit & recovery, OEM BMW return icon, ID6L Home Screen CarPlay bar while iPhone is connected, vehicle coding auto-detection, persistent logs & USB export, signed USB updates, and clean `EntryNav2-Android-Auto` coexistence are verified on a real `2017 BMW F20 HU_ENTRYNAV2` head unit (`/etc/version` `202402191339`) with zero resets and zero CoreDumps.

## Screenshots

![Live Apple CarPlay on BMW F20 HU_ENTRYNAV2](docs/images/carplay-live.jpg)

| iDrive Media Menu (`EntryAad` + `EntryCarPlay` Coexistence) | `EntryCarPlay` Plugin Menu |
| :---: | :---: |
| ![iDrive Media Menu with Android Auto and Apple CarPlay](docs/images/idrive-media-coexistence.jpg) | ![EntryCarPlay iDrive Menu](docs/images/idrive-carplay-menu.jpg) |

## Status

- **Latest Stable Release:** [`v0.1.0-beta.2`](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/v0.1.0-beta.2) *(recommended)*
- **Latest Pre-release:** [`v0.2.9`](https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/v0.2.9) *(experimental — includes ID6L Home Screen CarPlay bar, which has a known crash issue)*
- **Verified on real hardware (`2017 BMW F20 HU_ENTRYNAV2`, `/etc/version` `202402191339`):**
  - End-to-end wired USB CarPlay sessions (`usbfs` + `carplay0` CDC-NCM TAP IPv6 + shared `/dev/i2c-0` MFi auth, `ddp_handoff=0`, `audio_output=bluetooth` keeping `DDPServer` and BMW Bluetooth speaker audio uninterrupted, 0 resets, 0 CoreDumps).
  - Full `HmiMain3D` `EntryCarPlay` plugin (`entryButtonFocusID="32753"`): CarPlay C+Play icon, animated circular arc connecting spinner, active Stop menu, Keep logs / Copy logs to USB stick / Update from USB stick, 6-line Help screen, USB mode checkbox, and side-by-side coexistence with `EntryAad` (`32752`).
  - Automatic vehicle coding detection (`IHmiVariantServer`, never reads VIN): F-series 5-key ZBE3 vs G-series controller mapping, BMW/MINI brand + MINI round-bezel margin, LHD/RHD, and `BAUREIHE` vehicle series.
  - Hardware H.264 video (`libxsvideo.so.4` + `omapdrm` dma-buf + LayerManager), Wayland/IVI Volume Pill overlay (`0x7ec00002`), reverse/PDC exit & recovery, and driving-mode popup detection.
- **Additional features (host + ARMv7 QEMU verified; vehicle verification ongoing):**
  - Wireless CarPlay (ALPS SPP + `wland` AP U-APSD withdrawal + 25 ms wireless video frame pacing) and F-series 6WA/KOMBI MOST `HUD_Terminal` turn-by-turn navigation arrows. See [docs/CAR_VISIT.md](docs/CAR_VISIT.md) and [docs/VEHICLE_FACTS.md](docs/VEHICLE_FACTS.md).

## Requirements

- **Head Unit:** BMW `HU_ENTRYNAV2` (EntryEVO, ARMv7 hard-float, Linux 3.12, eglibc 2.15).
- **Connection:** ENET (OBD-to-Ethernet) cable connected to a laptop; head unit default IP is `169.254.1.0` with `root` SSH/SCP access.
- **For Wired USB Testing:** Certified Lightning or USB-C **data** cable (not charge-only) and iPhone plugged into the center-console/armrest USB port.
- **Vehicle Safety:** Keep the vehicle parked with ignition ON (or engine idling / battery charger attached). **Never turn off ignition while `/` is mounted read-write (`rw`).**

## Installation

Follow this order on the head unit: read-only check -> `--compat` -> `--dry-run` -> safe-mode install -> `systemctl reboot`. See [docs/CAR_VISIT.md](docs/CAR_VISIT.md) for the full vehicle checklist.

1. **Copy the staged build and deploy scripts to `/tmp/carplay-stage` (RAM):**
   ```sh
   scp -r build/arm-entrynav2/install-root scripts/deploy root@169.254.1.0:/tmp/carplay-stage
   ```
   *(If using a release archive, unpack it first so `install-root/opt/carplay/carplayd` and `deploy/install.sh` are under `/tmp/carplay-stage`.)*

2. **(Recommended) Run the dry-run compatibility self-check from `/tmp` first:**
   ```sh
   ssh root@169.254.1.0 '
     LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
     XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 \
     /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat
   '
   ```
   Do **not** install if any core requirement (`libxsvideo`, `libasound`, `libvmostclient`, `libdrm`, `hmi_abi`, `tap`, `usbfs`, `data_dir`) prints `@block`.

3. **Preview the installation with `--dry-run` (makes zero changes):**
   ```sh
   ssh root@169.254.1.0 '
     sh /tmp/carplay-stage/deploy/install.sh \
       --stage /tmp/carplay-stage/install-root --mode safe --dry-run
   '
   ```

4. **Install in safe mode (`wireless=0`, `wired=0`, `detach_usbfs_driver=0`, `ddp_handoff=0`, `mfi_i2c` off) and reboot:**
   ```sh
   ssh root@169.254.1.0 '
     sh /tmp/carplay-stage/deploy/install.sh \
       --stage /tmp/carplay-stage/install-root --mode safe &&
     systemctl reboot
   '
   ```
   `install.sh` temporarily remounts `/` as `rw`, backs up any overwritten files byte-for-byte into `/var/local/data/CarPlay/.install-backup/`, `sync`s, and remounts `/` back to `ro`.

   > [!IMPORTANT]
   > **`systemctl reboot` is required** (~3 minutes) so `HmiMain3D` loads the new `EntryCarPlay` plugin. A normal ignition off/on cycle does **not** reboot `HU_ENTRYNAV2` or reload HMI plugins.

5. **Verify after reboot:** Open **Media -> Apple CarPlay** in iDrive and confirm the menu entry appears and starts/stops cleanly without affecting iDrive stability.

## Configuration (`/var/local/data/CarPlay/carplay.conf`)

`/var/local` is persistent and mounted `rw,noexec`, so you can edit `/var/local/data/CarPlay/carplay.conf` over SSH without remounting `/`. Safe-mode defaults keep all active transports disabled until you opt in.

| Key | Default | Description |
| --- | --- | --- |
| `enabled` | `1` | Master config enable (`0` refuses daemon start with exit code `78`). |
| `wireless` | `0` | `1` enables Wireless CarPlay (ALPS SPP + `wland` AP + mDNS). |
| `wired` | `0` | `1` enables Wired USB CarPlay (`usbfs` + `carplay0` CDC-NCM TAP IPv6). |
| `mfi_i2c` | *(commented out)* | MFi I2C coprocessor path & 7-bit address, e.g. `mfi_i2c=/dev/i2c-0:0x10`. Leave off unless `/dev/i2c-0` ownership is handled via `ddp_handoff=1`. |
| `ddp_handoff` | `0` | `1` stops BMW's `DDPServer` cleanly (`systemctl stop DistributedDeviceProtocol.service` + `SIGTERM` to `DDPServer`) before opening `/dev/i2c-0` (see Known Limitation below). |
| `ddp_restore` | `reboot_prompt` | `reboot_prompt` writes `/tmp/entry-carplayd-ddp-needs-reboot` and shows `"Apple CarPlay (Reboot for BT audio)"` in the idle iDrive menu when `DDPServer` was stopped; `none` skips the prompt. |
| `detach_usbfs_driver` | `0` | `1` allows detaching an active kernel USB driver on unclaimed interfaces (`0` is safest and recommended). |
| `usb_port` | *(empty)* | Optional sysfs USB port filter (e.g. `3-1` for the center-console port). |
| `crash_guard_max` / `window_sec` / `stable_sec` | `3` / `120` / `120` | Disables `carplayd` until reboot after more than `crash_guard_max` rapid restarts within `window_sec` seconds. |

### Kill Switch & Immediate Stop

You can disable or stop `EntryNav2-CarPlay` at any time without remounting `/`:

```sh
# Prevent carplayd from starting (exits immediately with code 78):
touch /var/local/data/CarPlay/killswitch

# Stop a running carplayd session cleanly:
touch /tmp/entry-carplay-service/STOP

# Re-enable startup when ready:
rm -f /var/local/data/CarPlay/killswitch
```

*(If the crash-loop guard trips, remove `/tmp/entry-carplay-crash-guard /tmp/entry-carplay-disabled-until-reboot /var/local/data/CarPlay/app-guard /var/local/data/CarPlay/bootguard` or run `systemctl reboot`.)*

## Known Limitation

- **Bluetooth music stays off until reboot when `ddp_handoff=1`:** On `HU_ENTRYNAV2`, BMW's `DDPServer` (`DistributedDeviceProtocol.service`, `KillMode=none`) permanently holds `/dev/i2c-0` open. When `ddp_handoff=1` stops `DDPServer` so `carplayd` can access the MFi coprocessor, restarting `DistributedDeviceProtocol.service` or cycling ignition does **not** reopen `/dev/i2c-0` or restore Bluetooth audio. A full **`systemctl reboot`** (~3 minutes) is required to restore native `DDPServer` and Bluetooth music after ending a session that used `ddp_handoff=1`. See [docs/COEXISTENCE.md](docs/COEXISTENCE.md).

## Uninstall / Rollback

`install.sh` stores a persistent copy of `uninstall.sh` and `manifest.txt` in `/var/local/data/CarPlay/.install-backup/` (so uninstall keeps working even after `systemctl reboot` wipes `/tmp/carplay-stage`).

```sh
sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run
sh /var/local/data/CarPlay/.install-backup/uninstall.sh
systemctl reboot
```

Pass `--keep-data` to `uninstall.sh` if you want to preserve `/var/local/data/CarPlay/` files after restoring system binaries.

## Collecting Logs for a Bug Report

Connect to the head unit over ENET (`root@169.254.1.0`) and collect the files below from your laptop:

1. **Pull the HMI plugin and daemon logs:**
   ```sh
   scp root@169.254.1.0:/var/local/data/CarPlay/app.log .
   scp root@169.254.1.0:/tmp/entry-carplay-service.log .
   ```

2. **Capture `carplayd --compat` output:**
   ```sh
   ssh root@169.254.1.0 '
     LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib \
     XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 \
     /opt/carplay/carplayd --compat
   ' > compat.txt
   ```
   *(If `carplayd` is not installed yet, substitute `/tmp/carplayd` or `/tmp/carplay-stage/install-root/opt/carplay/carplayd`. Add `--wired` or `--mfi-i2c=/dev/i2c-0` if diagnosing wired USB or I2C access.)*

3. **Run the read-only `car_visit.sh` hardware probe and pull the archive:**
   ```sh
   scp scripts/probe/*.sh root@169.254.1.0:/tmp/
   ssh root@169.254.1.0 '
     chmod +x /tmp/car_visit.sh /tmp/bt_probe.sh /tmp/usb_probe.sh /tmp/native_carplay_probe.sh &&
     sh /tmp/car_visit.sh --daemon /opt/carplay/carplayd --out-dir /tmp/visit_out
   '
   scp root@169.254.1.0:/tmp/visit_out/carplay-visit-*.tar.gz .
   ```
   *(Pass `--native` for native `CARPLAY`/`DDPServer` inspection, or `--daemon /tmp/carplayd` if running before installation. Default `car_visit.sh` makes zero writes outside `/tmp/visit_out` and performs zero I2C transactions.)*

4. **(If relevant) Capture recent system journal / kernel logs:**
   ```sh
   ssh root@169.254.1.0 'journalctl -b --no-pager -n 200' > journal_tail.txt
   ssh root@169.254.1.0 'dmesg | tail -n 100' > dmesg_tail.txt
   ```

> [!CAUTION]
> **Privacy — redact before posting logs or archives publicly:**
> Before uploading logs, `compat.txt`, or `carplay-visit-*.tar.gz` to a GitHub issue, inspect and redact:
> - **VIN** (Vehicle Identification Number)
> - **Bluetooth and Wi-Fi MAC addresses**
> - **Phone name / device name**
> - **Serial numbers** (head unit, iPhone, USB serial strings)
> - **UDID / IMEI**
> - **Accessory identity UUID** (and any keys, pairing tokens, or passphrases)
> - **IP addresses other than `169.254.x.x`**

## Architecture Overview

`EntryNav2-CarPlay` combines a portable C++11 protocol core with a BMW `HU_ENTRYNAV2` platform layer:

- **CarPlay & iAP2 Protocol Core** (`src/core/`, `include/carplay/`, informed by [shihabal3amri/DiPlay](https://github.com/shihabal3amri/DiPlay)):
  - `airplay_crypto`: X25519 key exchange, Ed25519 signing/verification, SHA-512, HKDF-SHA512, HAP counter/label nonces, and ChaCha20-Poly1305 (RFC 8439 IETF AEAD) backed by vendored [Monocypher 4.0.3](https://monocypher.org/).
  - `tlv8_codec` & `bplist_codec`: HAP TLV8 fragmentation/reassembly and bounds-hardened Apple `bplist00` encoder/decoder.
  - `iap2_wire`, `iap2_link`, `iap2_session`: Stateful `0x4040` CSM framer, iAP2 link/session state machines, `0x4301` `CarPlayStartSession` for Wired IPv6 and Wireless Wi-Fi, plus `0x4300`/`0x4e0d`/`0x4e0e`/`0x5701`/`0x5703`.
  - `pairing`, `srp6a`, `control_cipher`, `airplay_session`, `event_channel`: HAP Pair-Setup (SRP-6a) & Pair-Verify, encrypted RTSP/HTTP control & event channels, `/info` & `SETUP`/`RECORD`/`TEARDOWN` routing, and `/auth-setup` MFiSAP (`mfi_sap`).
  - `airplay_hid`, `screen_stream`, `audio_rtp`, `mic_uplink`, `ntp_timing`, `usb_descriptors`, `cdc_ncm`: HID descriptors & BMW `ZBE3` mapping, 128-byte AirPlay screen frame decryption + Annex B conversion, LPCM/RTP audio + mic uplink, NTP 32.32 clock sync, and USB/CDC-NCM NTB-16 framing.
- **BMW `HU_ENTRYNAV2` Platform & HMI Layer** (`src/platform/`, `src/hmi/`, `src/daemon/`, `hmiapp/`, aligned with [Jiraiya43/EntryNav2-Android-Auto](https://github.com/Jiraiya43/EntryNav2-Android-Auto)):
  - Runtime `dlopen()`-only HAL (`EvoVideo`/`omap_dmabuf`, `EvoIlm`, `EvoKnob` vMOST `ZBE3`, `EvoTouch`, `EvoAudio`/`EvoMic`), `SessionServer`, `CarPlayDaemon`, `CarPlayConnectivity`.
  - Wired `usbfs` + `carplay0` TAP bridge (`usb_host`, `usb_carplay_bridge`, `tap_iface`), Wireless ALPS SPP + `wland`/`hostapd` + `mdnsd` (`alps_spp`, `evo_ap`, `evo_wlan`, `mdns_advertiser`, `wifi_link`), I2C MFi coprocessor (`mfi_i2c`), opt-in `DdpHandoff`, safe-mode guards (`safe_mode`), and `libEntryCarPlay.so` RHMI plugin.

## Project Layout

```text
EntryNav2-CarPlay/
├── include/carplay/          # Public C++11 protocol & platform headers
├── src/
│   ├── core/                 # OS-agnostic CarPlay / AirPlay / iAP2 protocol core
│   ├── platform/             # Reactor, sockets, USB, BT/Wi-Fi, MFi I2C, EVO HAL
│   ├── hmi/                  # HmiMain3D RHMI plugin (libEntryCarPlay.so)
│   └── daemon/               # carplayd entry point & --compat self-check
├── hmiapp/                   # EntryCarPlay.xml, manifest & resource packer
├── scripts/
│   ├── ci/                   # Host/ARMv7 build, symbol, probe & repo content checks
│   ├── deploy/               # install.sh, uninstall.sh & systemd unit
│   └── probe/                # Read-only car_visit.sh, bt_probe.sh, usb_probe.sh, native_carplay_probe.sh
├── docs/                     # BUILD.md, CAR_VISIT.md, COEXISTENCE.md, VEHICLE_FACTS.md, etc.
├── third_party/monocypher/   # Vendored Monocypher 4.0.3 (BSD-2-Clause OR CC0-1.0)
├── tests/                    # Host & ARMv7 unit, e2e & fuzz test suites
├── Makefile                  # Host tests, daemon/plugin builds & ARMv7 targets
└── PROGRESS.md               # Development status & verification log
```

## Building & Running Tests

Requires `g++`, `gcc`, `ar`, and GNU `make` (see [docs/BUILD.md](docs/BUILD.md) for Windows `w64devkit`, Linux/Clang, and Docker Debian 7 `wheezy` GCC 4.7.2 ARMv7 details):

```sh
make test-host
```

On Windows PowerShell/CMD when `.exe` suffix is needed:

```sh
make test-host BIN_EXT=.exe
```

Cross-compile the ARMv7 binaries (`carplayd`, `libEntryCarPlay.so`) and stage the head-unit rootfs layout:

```sh
make arm-daemon
make arm-hmiapp
make BUILD_DIR=build/arm-entrynav2 hmiapp-res install-layout
```

## Licensing & Third-Party Attributions

- This project is licensed under the **PolyForm Noncommercial License 1.0.0** ([LICENSE](LICENSE)) — personal and noncommercial use is permitted; commercial use, resale, or commercial distribution is prohibited.
  > Required Notice: Copyright (c) 2026 Oğuz Karcan - EntryNav2-CarPlay
- Upstream attributions, required notices, and third-party license details are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **Monocypher 4.0.3** (`third_party/monocypher/`): Copyright (c) 2017–2023 Loup Vaillant, Michael Savage, Fabio Scotoni, dual-licensed under **BSD-2-Clause OR CC0-1.0** ([third_party/monocypher/LICENCE.md](third_party/monocypher/LICENCE.md)).
- Vehicle constants and coexistence findings are tracked in [docs/VEHICLE_FACTS.md](docs/VEHICLE_FACTS.md) and [docs/COEXISTENCE.md](docs/COEXISTENCE.md).

## Acknowledgements

- **[EntryNav2-Android-Auto](https://github.com/Jiraiya43/EntryNav2-Android-Auto)** by **Jiraiya43** (`PolyForm-Noncommercial-1.0.0`) — huge thanks for the foundational `HU_ENTRYNAV2` research and platform integration reference: RHMI HMI plugin ABI, Wayland/IVI Volume Pill overlay, vehicle coding auto-detection, safe-mode deployment guards, 6WA/KOMBI MOST navigation integration, and VMOST/ALPS/OMAP platform bindings.
  > Required Notice: Copyright (c) 2026 Jiraiya43 - EntryNav2 (EntryEvo) Android Auto
- **[DiPlay](https://github.com/shihabal3amri/DiPlay)** (`GPL-3.0`) — protocol reference for iOS wired USBMUX v2, Apple Lockdown pairing/`StartService("com.apple.carkit.service")`, iAP2 link/control sessions, and AirPlay CarPlay bring-up.
- **[Monocypher](https://monocypher.org/)** (`BSD-2-Clause OR CC0-1.0`) — Loup Vaillant, Michael Savage, and Fabio Scotoni for the clean, compact C cryptographic primitives used in the AirPlay/HAP stack.
