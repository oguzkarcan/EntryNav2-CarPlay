# EntryNav2 Installer (Android)

**EntryNav2 Installer** is an Android app (Android 8.0+ / API 26+) for checking, installing, and
managing **EntryNav2-CarPlay** and **EntryNav2-Android-Auto** on a BMW `HU_ENTRYNAV2` head unit
directly from a phone, without a PC.

> [!CAUTION]
> **Car parked, ignition on. Do not switch the ignition off during install.**
> Always download and verify the release archive while you have internet **before** going to the
> car. The ENET cable has no internet access.

## What the app is (and is not)

- **Installer only:** the app does **not** bundle or redistribute binaries for either project. It
  downloads official releases directly from each project's GitHub Releases page and verifies
  SHA-256 checksums before anything can be uploaded to the head unit.
- **Exact documented commands:** remote commands match `README.md` (CarPlay) and
  `Jiraiya43/EntryNav2-Android-Auto`'s `docs/INSTALLATION.md` (Android Auto, `v1.0.0`) verbatim.
- **No hardcoded root password:** you enter your head unit's root SSH password yourself. It stays
  in memory by default and is only persisted (Android Keystore AES-256-GCM) if you explicitly
  tick **Remember (Keystore)**. Unchecking **Remember** deletes the stored ciphertext and Keystore
  key immediately. Both the credential store and TOFU host-key store are explicitly excluded from
  Android cloud backup and device-to-device transfer (`backup_rules.xml` and
  `data_extraction_rules.xml`).
- **Trust-On-First-Use (TOFU) host keys:** on first connect, the app shows the head unit's
  `SHA256:...` host key fingerprint for your approval. If the key ever changes later, the
  connection is refused with a warning.

## What you need

1. An Android phone running **Android 8.0 (API 26) or newer** with USB OTG / USB-C host support.
2. A **USB-C (or OTG) Gigabit/Fast Ethernet adapter** (e.g. Realtek RTL8153 / ASIX AX88179
   chipsets supported by Android's kernel).
3. A BMW **ENET cable** (OBD-II to RJ45).
4. Your head unit's **root SSH password** (not provided by this project).

```text
Android phone ── USB-C Ethernet adapter ── ENET cable (OBD-II) ── HU_ENTRYNAV2 (root@169.254.1.0:22)
```

## Before going to the car (with internet)

1. Install `app-debug.apk` from the Android CI artifact (or build locally with
   `cd android && ./gradlew test assembleDebug`).
2. Open **EntryNav2 Installer** and pick the **CarPlay** or **Android Auto** tab.
3. Select the release you want (latest stable is selected by default; older releases are available
   in the picker) and tap **Download & Verify SHA-256**.
4. Confirm the card shows **`Verified ✓ (ready offline)`**. If it shows **`Checksum mismatch ✗`**,
   uploads remain blocked.

## At the car (offline over ENET)

1. Park the car and turn the **ignition ON** (engine idling or battery charger recommended).
2. Plug the ENET cable into the OBD-II port and connect it to your phone through the USB-C
   Ethernet adapter.
3. Choose one of the two supported ENET connection methods:
   - **Method A — Plain USB-C Ethernet adapter (APIPA / static IP):** if Android assigns a
     `169.254.x.x/16` address on `eth0`, the app binds every socket strictly to Android's
     `TRANSPORT_ETHERNET` `Network` and connects to `169.254.1.0`.
   - **Method B — Android Ethernet tethering (recommended if Android gives no IPv4):** tap
     **Tethering settings** on the Connection Card and turn on **Ethernet tethering** in Android's
     Hotspot & tethering settings. Your phone then acts as a DHCP server on the ENET cable. Wait
     5–10 seconds for the head unit to lease an IP, return to the app, and tap **Refresh IP**.
     The app detects the tethered interface (`eth*`/`enx*`/`usb*`/`rndis*`) and binds sockets to
     that interface's local IPv4 address.
4. Tap **Find head unit** (especially when using Ethernet tethering, where the head unit gets a
   DHCP IP instead of `169.254.1.0`). Auto-discovery probes TCP `:22` for an `SSH-` banner strictly
   on the active ENET/tethering interface in order:
   1. `169.254.1.0`
   2. Active neighbours / DHCP leases from `/proc/net/arp` on that interface
   3. A bounded `/24` scan of that interface's subnet (max 254 hosts, 300 ms timeout, 32 parallel,
      cancellable)
   It **never** scans Wi-Fi, cellular, or VPN networks.
5. In the **Head Unit SSH Connection** card, enter your root password (default user `root`,
   port `22`) and tap **Test connection**.
   - On first connect, verify and accept the head unit's `SHA256:...` SSH host key fingerprint.
   - If you see **Link up, no IPv4 address**, see [Ethernet IP / Tethering note](#ethernet-ip--tethering-note)
     below or tap **Help** in the top bar for offline troubleshooting.

### CarPlay tab

- **Check car** runs read-only / `/tmp`-only steps **C1–C4**: upload to `/tmp/entrynav2-carplay.tar.gz`
  (verifying remote size), unpack into `/tmp/carplay-stage` (with BusyBox `gzip -dc | tar -xf -`
  fallback), `carplayd --compat`, and `install.sh --mode safe --dry-run`.
- If any `@block|...` line appears, **Install** stays disabled.
- **Install** runs **C5** (`install.sh --mode safe`) and **C6** (`systemctl reboot`). Both steps
  show an explicit confirmation dialog with the exact command text and ignition warning.
- **Uninstall** runs `uninstall.sh --dry-run` first, then asks confirmation before running
  `uninstall.sh` (optional `--keep-data`) and `systemctl reboot`.
- **Kill switch** asks confirmation before creating `/var/local/data/CarPlay/killswitch` and
  `/tmp/entry-carplay-service/STOP`.
- **Get logs** pulls `/var/local/data/CarPlay/app.log` and `/tmp/entry-carplay-service.log`.
- **CarPlay Settings (`carplay.conf`)**:
  - Reads `/var/local/data/CarPlay/carplay.conf` and presents documented `carplayd` keys as
    switches, choice chips, and validated fields with one-line help text each.
  - Unknown keys, comments, inline comments, and untouched lines are preserved **byte-for-byte**.
  - Shows a **diff review** and exact command before writing atomically (`carplay.conf.tmp` →
    backup `carplay.conf.bak` → `mv` → `sync`), and reminds you to restart CarPlay in iDrive or
    reboot the head unit for changes to apply.
- **CarPlay Diagnostics**:
  - **Kill switch status & undo**: shows whether `/var/local/data/CarPlay/killswitch` is present,
    with a confirmed **Undo kill switch** (`rm -f /var/local/data/CarPlay/killswitch`) button.
  - **Export diagnostic report**: gathers `/etc/version`, `df -k /`, `uptime`, `carplayd --compat`,
    `carplay.conf`, the last 500 lines of `app.log` and `entry-carplay-service.log`, and
    kill-switch/crash-guard file states, runs everything through `LogRedactor`, and shares one `.txt`.
  - **Live log tail**: streams `tail -n 200 -f` for either `entry-carplay-service.log` or `app.log`
    and automatically closes the remote tail when you stop it or leave the screen.

### Android Auto tab

- **Check car** runs read-only / `/tmp`-only steps **A1–A5**: upload archive, unpack +
  `md5sum -c MD5SUMS`, `/etc/version` + `df -k /` (requires `>= 16384 KB` free on `/`), dynamic
  loader check (`LD_TRACE_LOADED_OBJECTS`, must print nothing), and `aa-supervisor --compat`.
- Any `@block` disables **Install**, except `@block` on `alps`, `uuid`, or `spp` with detail
  `wireless only`, which warns that wireless is unavailable and allows USB-mode installation.
- **Install** reminds you to stop any running Android Auto in iDrive (*Stop Android Auto*), shows
  an extra warning if the release is newer than `1.0.0`, then confirms and runs **A6** (with
  `set -e` and a `trap` that remounts `/` read-only on exit) and **A7** (cleanup `/tmp` + `reboot`).
- **Uninstall guide** links to the upstream documentation for the selected release tag.

### SSH tab

- Full interactive `xterm` PTY terminal on the shared connection card, resizing with the screen.
- Includes a keys bar (`Ctrl-C`, `Tab`, `↑`, `↓`, `Esc`) and quick-command chips that paste
  diagnostic commands (`cat /etc/version`, `df -k /`, `uptime`, CarPlay/AA log paths) into the
  input box without running them automatically.

### Sharing logs safely

Tapping **Share (redacted)** exports the session log as a `.txt` file after automatically
redacting MAC addresses, BMW VINs, Apple UDIDs, serial numbers, passwords, and any IPv4 address
outside `169.254.x.x`.

### Offline Help & Troubleshooting

Tap **Help** in the top bar at any time — including completely offline inside the car — for
bundled guidance on no Ethernet, no IPv4 / Ethernet tethering, port 22 closed, wrong password,
host key changed alerts, `@block` compatibility meanings, and recovering via kill switch,
crash-loop guard reset, or full uninstall.

## Ethernet IP / Tethering note

ENET does not run a DHCP server. Desktop OSes fall back to link-local IPv4 (`169.254.x.x/16`),
but some Android ROMs leave Ethernet without an IPv4 address when DHCP times out. Tap the top-bar
**Info** icon to open the **ENET & Tethering Diagnostics** screen and inspect the active method
(**Plain Ethernet adapter** vs **Ethernet tethering (DHCP)**) and interfaces.

If your phone does not assign a `169.254.x.x` address automatically:
- **Recommended:** tap **Tethering settings** on the Connection Card (or open Android's Hotspot &
  tethering settings) and enable **Ethernet tethering**, then tap **Refresh IP** and **Find head
  unit**.
- **Alternative (static IP):** check if your phone has *Settings → Network & internet → Ethernet →
  Static IP* (set IP `169.254.1.10`, prefix length `16` / mask `255.255.0.0`).
- Otherwise use another adapter/phone or a PC.

## Screenshots

<!-- Screenshots placeholder: capture on device and add under docs/images/ after first in-car test -->
_Screenshots will be added after the first in-car verification on a BMW F20 `HU_ENTRYNAV2`._

## Building from source

```sh
cd android
./gradlew test assembleDebug
```

Requires JDK 17 and an Android SDK with platform 36 installed (`ANDROID_HOME` or
`android/local.properties`). The debug APK is written to
`android/app/build/outputs/apk/debug/app-debug.apk`.

## License & credits

- **EntryNav2 Installer** and **EntryNav2-CarPlay**: GPL-3.0-or-later (Oğuz Karcan).
- **EntryNav2-Android-Auto**: PolyForm-Noncommercial-1.0.0 (Jiraiya43).
