# Architecture & Implementation Decisions

This file records every non-obvious choice made while implementing `EntryNav2 Installer`
according to `docs/ANDROID_INSTALLER_PLAN.md`.

## P0 — Toolchain & Ethernet Network Spike

### 1. Build toolchain versions
- **AGP `8.13.2`** + **Gradle `8.14.9`** + **Kotlin `2.2.21`** + **Compose BOM `2025.12.01`** +
  **compileSdk / targetSdk `36`** + **minSdk `26`** + **JDK `17`**.
- Reason: The spec's CI workflow specifies JDK 17. AGP 8.13.2 is the latest stable 8.x release
  that runs cleanly on JDK 17 while supporting Android 16 (API 36) and Kotlin 2.2 Compose Compiler.

### 2. Ethernet socket binding & link diagnostics (`CarNetwork.kt`)
- Requests a network with `NetworkCapabilities.TRANSPORT_ETHERNET` and explicitly calls
  `removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)` (and does not require
  `NET_CAPABILITY_VALIDATED`) so Android returns the offline ENET link even while Wi-Fi or
  cellular is the system default network.
- All TCP probes and SSH sockets are created through `network.socketFactory.createSocket()`
  so traffic never leaks onto Wi-Fi or mobile data.
- Also enumerates all active Android networks (`ConnectivityManager.allNetworks`) plus
  `java.net.NetworkInterface` IPv4 addresses on the P0 debug Network screen so the user can
  immediately see whether Android assigned an IPv4 address to `eth0` / the USB Ethernet adapter.

### 3. How to test P0 in the car (not yet run on hardware)
1. Install `app-debug.apk` on an Android phone (Android 8.0+ / API 26+).
2. Connect the USB-C Ethernet adapter to the phone and the ENET cable to the car's OBD-II port
   (car parked, ignition ON).
3. Open **EntryNav2 Installer** (or tap the **Network** diagnostics button in the top bar) and
   observe:
   - **Ethernet adapter status**: confirms `TRANSPORT_ETHERNET` is detected by Android.
   - **Ethernet IPv4 address**: check whether Android assigned a `169.254.x.x/16` link-local
     (APIPA) address to the Ethernet interface.
   - **All networks list**: confirms the Ethernet interface name (usually `eth0`), link
     addresses, and capabilities alongside Wi-Fi/cellular.
4. Tap **Probe TCP :22** (default host `169.254.1.0`, port `22`).
   - Expected pass result: `TCP 169.254.1.0:22 reachable via Ethernet (<phone-ip>)`.

### 4. Static IP fallback note (if Android gets no `169.254.x.x` address)
- Because `HU_ENTRYNAV2` over ENET has no DHCP server, a PC falls back to IPv4 link-local
  (APIPA, `169.254.x.x/16`), whereas many Android builds leave an Ethernet interface without
  an IPv4 address when DHCP times out.
- Android apps **cannot** assign a static IP to an Ethernet interface without root or
  `MANAGE_ETHERNET_NETWORKS` (system-only permission).
- If P0 reports **"Link up, no IPv4 address"**, the user must configure a static IP on the
  Ethernet interface in Android Settings (available on some OEM ROMs under
  *Settings → Network & internet → Ethernet → Static IP*, e.g. IP `169.254.1.10`,
  prefix length `16` / mask `255.255.0.0`, gateway blank or `169.254.1.1`), or use a USB-C
  adapter / travel router / rooted shell (`ip addr add 169.254.1.10/16 dev eth0`) that provides
  an IPv4 address on the `169.254.0.0/16` subnet. The app surfaces this guidance directly in
  the diagnostic UI whenever `LINK_UP_NO_IPV4` is detected.

## P1 — Scaffold & CI

### 5. Keep P0 diagnostics reachable from the top bar
- The bottom navigation exposes the three spec tabs (**CarPlay**, **Android Auto**, **SSH**).
- The P0 Ethernet Network diagnostics screen stays reachable via the top-bar Info icon so
  in-car ENET testing does not require switching branches or builds.

### 6. CI workflow & lightweight icon set
- `.github/workflows/android.yml` runs on `push` / `pull_request` touching `android/**` (plus
  `workflow_dispatch`), verifies `scripts/ci/check_repo_content.sh`, builds with Temurin JDK 17
  via `./gradlew test assembleDebug`, and uploads `app-debug.apk`.
- Replaced `material-icons-extended` with `material-icons-core` to keep the debug APK small and
  CI builds fast.

## P2 — SSH Core & Connection Card

### 7. `DefaultConfig` + BouncyCastle instead of `AndroidConfig`
- `sshj`'s built-in `AndroidConfig` still tries to load SpongyCastle and strips modern host key
  algorithms (`rsa-sha2-256`, `rsa-sha2-512`, `ecdsa-sha2-*`).
- Instead, `SshConfigFactory` replaces Android's stripped `"BC"` provider with full
  `org.bouncycastle.jce.provider.BouncyCastleProvider` (`bcprov-jdk18on` bundled with `sshj:0.41.2`),
  starts from `DefaultConfig`, and appends legacy algorithms (`ssh-rsa`, `ssh-dss`,
  `diffie-hellman-group14-sha1`, `diffie-hellman-group-exchange-sha1`,
  `diffie-hellman-group1-sha1`, `aes128-cbc`, `aes192-cbc`, `aes256-cbc`, `3des-cbc`,
  `hmac-sha1`) **after** the modern defaults.

### 8. Optional Keystore password storage
- Passwords stay strictly in memory by default.
- If the user checks **Remember (Keystore)**, `CredentialStore` wraps the password with an
  Android Keystore AES-256-GCM key (`AES/GCM/NoPadding`, API 26+) rather than depending on the
  deprecated `androidx.security:security-crypto` artifact. Unchecking clears the stored ciphertext.

### 9. Strict Ethernet binding with explicit opt-in test mode
- All head-unit sockets bind strictly to the Ethernet `Network` via `network.socketFactory`.
- An opt-in **Allow non-Ethernet network (dev/test SSH server)** switch (OFF by default, inside
  Advanced) allows verifying the Connection Card against any LAN/Wi-Fi SSH server during testing
  without weakening the car default.

## P3 — GitHub Releases & Verified Downloader

### 10. Zero extra HTTP/JSON dependencies & offline-first cache
- Uses standard `java.net.HttpURLConnection` (explicit redirect loop for GitHub's 302 to
  `objects.githubusercontent.com` + HTTP `Range` resume) and Android's built-in `org.json`
  (`testImplementation("org.json:json:20240303")` for JVM tests).
- Release metadata is cached in app-private storage (`filesDir/releases/`) and downloaded
  archives + checksum files live in `filesDir/downloads/<project>/<tag>/`, re-verified offline
  via SHA-256 before any upload to the car.
- On a SHA-256 mismatch, the `.part` file is deleted immediately and never promoted, blocking
  any upload.

## P4 — Step Engine, Compat Parser & Log Redactor

### 11. Strict confirmation gate inside `StepRunner`
- `StepRunner` defaults `confirmWriteStep` to `{ false }` so any step marked `writesToCar = true`
  can never run silently even if a caller forgets to wire a confirmation dialog.
- Any `FAILED` step halts the pipeline immediately so later steps never run on an inconsistent
  head unit state.
- `LogRedactor` always runs automatically before sharing session logs via `FileProvider`,
  preserving `169.254.x.x` ENET link-local addresses and `127.0.0.1` while scrubbing MACs,
  VINs, Apple UDIDs, serial numbers, passwords, and non-link-local IPv4 addresses.

## P5 — CarPlay Installer Tab

### 12. Installed version detection
- `scripts/deploy/install.sh` currently writes a timestamp into `/opt/carplay/.installed-by-entrycarplay`
  and does not write a version file.
- Per §6.1 ("show it if the install leaves a version file. Otherwise show 'unknown'. Do not guess."),
  `CarPlayScript.CMD_CHECK_INSTALLED_VERSION` checks `/opt/carplay/VERSION` and
  `/var/local/data/CarPlay/VERSION` and otherwise displays `unknown`.

### 13. BusyBox `tar -z` fallback
- Step C2 tries `tar -xzf /tmp/entrynav2-carplay.tar.gz -C /tmp/carplay-stage` first and, if
  BusyBox returns non-zero, automatically falls back to
  `gzip -dc /tmp/entrynav2-carplay.tar.gz | tar -xf - -C /tmp/carplay-stage`.

## P6 — Android Auto Installer Tab

### 14. A6 `remount,ro` non-fatal readback + `EXIT INT TERM` trap
- `AndroidAutoScript.cmdA6Install` runs the verbatim step 3 commands from
  `Jiraiya43/EntryNav2-Android-Auto` `docs/INSTALLATION.md` (`v1.0.0`) under `set -e` with a
  `trap cleanup_ro EXIT INT TERM` that always runs `sync || true; mount -o remount,ro / || true`
  if any step aborts while `/` is mounted `rw`.
- On the normal path, `mount -o remount,ro /` logs a non-fatal warning if `/` is still busy
  (as upstream `INSTALLATION.md` documents when upgrading while `HmiMain3D` maps the old plugin)
  so the final `cd / && md5sum -c` readback still executes before reboot.

### 15. Android Auto uninstall links to upstream docs instead of running commands
- At `v1.0.0`, `docs/MAINTENANCE.md` does not specify an automated uninstall, and
  `docs/INSTALLATION.md#uninstalling` depends on whether `/opt/hmi/data/ro/Plugins` existed
  before installation. Per §6.2, the app links to the upstream doc for the selected tag and
  does not run an uninstall script automatically.

## P7 — Interactive SSH Terminal Tab

### 16. Lightweight ANSI buffer instead of a full VT100 library
- Implemented `AnsiTerminalBuffer` directly in pure Kotlin (~200 lines) with SGR color/bold
  support, `\r`, `\b`, `ESC[2J` clear screen, `ESC[K` erase-to-EOL, and safe stripping of other
  CSI/OSC escapes across chunk boundaries.
- Quick-command chips populate the input box without sending `\n`, preventing accidental
  execution on the head unit.

## P9 — Ethernet Tethering

### 17. Tethering interface selection and local-address socket binding
- When the user enables Android's **Ethernet tethering**, Android removes the USB-C Ethernet
  adapter from `ConnectivityManager` networks and runs a local DHCP server on the raw Linux
  interface (`eth*`, `enx*`, `usb*`, or `rndis*`).
- `CarNetworkDiagnostics.selectTetheringInterface` selects an active (`isUp`), non-loopback
  `NetworkInterface` matching `eth*`/`enx*`/`usb*`/`rndis*` that is **not** claimed by any
  `ConnectivityManager` network and holds a usable non-loopback IPv4 address (preferring `eth*`
  over `enx*` > `usb*` > `rndis*`).
- `LocalAddressSocketFactory` binds every outgoing TCP socket to that interface's local IPv4
  address (`InetSocketAddress(localAddress, 0)`) so SSH and TCP probes exit on the tethered ENET
  link instead of Wi-Fi or cellular.
- The **Tethering settings** button launches `android.settings.TETHER_SETTINGS`, falling back to
  `Settings.ACTION_WIRELESS_SETTINGS` and finally `Settings.ACTION_SETTINGS`.

### 18. How to test both connection methods in the car (not yet run on hardware)
1. **Method A — Plain USB-C Ethernet adapter (APIPA / static IP):**
   - Car parked, ignition ON. Plug ENET cable into OBD-II and connect via USB-C Ethernet adapter.
   - Leave Android Ethernet tethering OFF.
   - Open the **ENET & Tethering Diagnostics** screen (top-bar Info icon). Verify
     `Active method: Plain Ethernet adapter` and a `169.254.x.x/16` IPv4 address.
   - Tap **Probe TCP :22** against `169.254.1.0`, then return to CarPlay tab and tap
     **Test connection**.
2. **Method B — Android Ethernet tethering (DHCP server on phone):**
   - With the same ENET + USB-C Ethernet adapter connected, tap **Tethering settings** on the
     Connection Card and switch **Ethernet tethering** ON.
   - Wait 5–10 seconds for the head unit's DHCP client to obtain an address on the tethered subnet.
   - Tap **Refresh IP** (or open Diagnostics) and verify `Active method: Ethernet tethering (DHCP)`
     with the tethered interface (`eth0`/`usb0`/`rndis0`) and its local IPv4 (e.g. `192.168.x.x/24`).
   - Use **Find head unit** (P10) or enter the leased head-unit IP and tap **Test connection**.

## P10 — Head Unit Auto-Discovery

### 19. Tiered SSH-banner discovery strictly bounded to ENET / tethering
- `HeadUnitDiscovery` refuses to run on any interface whose name does not match
  `eth*`/`enx*`/`usb*`/`rndis*` or when `CarLink.method` is not `ETHERNET_NETWORK` or
  `ETHERNET_TETHERING` — it never scans Wi-Fi, cellular, or VPN networks, even when the dev
  "Allow non-Ethernet network" switch is turned on.
- Probing runs strictly tier-by-tier:
  1. `169.254.1.0` (standard ENET APIPA head-unit address),
  2. completed ARP neighbours (`Flags & 0x2 != 0`, non-zero MAC) for the active interface from
     `/proc/net/arp`,
  3. bounded `/24` scan of the active interface's local `/24` block (`.1`–`.254`, strictly capped
     at 254 hosts even on a `/16` link-local interface, 300 ms timeout, max 32 parallel probes,
     cancellable).
- A candidate matches only when TCP `:22` (or the user's configured port) sends an RFC 4253
  `SSH-...` banner; the first match cancels remaining probes and populates the Host field.

## P11 — CarPlay Settings (`carplay.conf`)

### 20. Lossless config editing, diff review, and atomic write
- `CarPlayConfigDocument` preserves every untouched line, blank line, full-line comment, inline
  `#` comment, CRLF/LF line ending, and unknown key byte-for-byte.
- Editing only changes keys whose UI value differs from the loaded effective value; new keys are
  appended cleanly without altering existing commented templates (such as `# mfi_i2c=/dev/i2c-0:0x10`).
- Before writing to `/var/local/data/CarPlay/carplay.conf`, the app validates all fields against
  `src/platform/safe_mode.cpp` and `src/platform/mfi_i2c.cpp` rules, displays a minimal line diff
  plus the exact atomic write command (upload to `carplay.conf.tmp`, verify byte size, copy
  existing file to `carplay.conf.bak`, `chmod 0644`, `mv .tmp -> carplay.conf`, `sync`), and
  explicitly notifies the user that a CarPlay restart (Stop + Start in iDrive) or reboot is needed.

### 21. Exposed `carplay.conf` keys and authoritative repo sources
Every key exposed in `CarPlayConfigDocument.KNOWN_SPECS` comes directly from `src/platform/safe_mode.cpp`
and `include/carplay/platform/safe_mode.hpp` (plus `docs/COEXISTENCE.md`, `docs/CONNECTIVITY.md`,
and `docs/CAR_VISIT.md`):

| Key | Type / Range | Default | Source (`file:line`) |
|---|---|---|---|
| `enabled` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:149`, `include/carplay/platform/safe_mode.hpp:87` |
| `wired` | bool (`0`/`1`) | `0` | `src/platform/safe_mode.cpp:161`, `include/carplay/platform/safe_mode.hpp:89` |
| `wireless` | bool (`0`/`1`) | `0` | `src/platform/safe_mode.cpp:155`, `include/carplay/platform/safe_mode.hpp:88` |
| `audio_output` | `carplay\|bluetooth` | `carplay` | `src/platform/safe_mode.cpp:253`, `include/carplay/platform/safe_mode.hpp:106`, `docs/CONNECTIVITY.md:81` |
| `vmost_audio_route` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:269`, `include/carplay/platform/safe_mode.hpp:109`, `docs/CONNECTIVITY.md:83` |
| `mfi_i2c` | `<path>[:0xADDR]` or empty opt-out | auto `/dev/i2c-0:0x10` when `wired=1` | `src/platform/safe_mode.cpp:425`, `src/platform/safe_mode.cpp:556`, `src/platform/mfi_i2c.cpp:232` |
| `usb_cfg_hold` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:179`, `include/carplay/platform/safe_mode.hpp:92`, `docs/CONNECTIVITY.md:73` |
| `usb_own_isolate` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:185`, `include/carplay/platform/safe_mode.hpp:93`, `docs/COEXISTENCE.md:82` |
| `usb_own_return` | `reset\|chmod\|none` | `reset` | `src/platform/safe_mode.cpp:191`, `include/carplay/platform/safe_mode.hpp:94`, `docs/CONNECTIVITY.md:75` |
| `wired_available_current_ma` | int `500..2400` | `1000` | `src/platform/safe_mode.cpp:198`, `include/carplay/platform/safe_mode.hpp:95`, `docs/CONNECTIVITY.md:76` |
| `wired_fast_reattach` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:204`, `include/carplay/platform/safe_mode.hpp:96`, `docs/CONNECTIVITY.md:77` |
| `detach_usbfs_driver` | bool (`0`/`1`) | `0` | `src/platform/safe_mode.cpp:167`, `include/carplay/platform/safe_mode.hpp:90`, `docs/CONNECTIVITY.md:71` |
| `ddp_handoff` | bool (`0`/`1`) | `0` | `src/platform/safe_mode.cpp:437`, `include/carplay/platform/safe_mode.hpp:135`, `docs/COEXISTENCE.md:58` |
| `ddp_restore` | `reboot_prompt\|none` | `reboot_prompt` | `src/platform/safe_mode.cpp:442`, `include/carplay/platform/safe_mode.hpp:136`, `docs/COEXISTENCE.md:59` |
| `touch` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:349`, `include/carplay/platform/safe_mode.hpp:122` |
| `volume_pill` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:355`, `include/carplay/platform/safe_mode.hpp:123` |
| `oem_icon_visible` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:361`, `include/carplay/platform/safe_mode.hpp:124` |
| `oem_label` | printable ASCII, max 32 chars | `""` | `src/platform/safe_mode.cpp:374`, `include/carplay/platform/safe_mode.hpp:126` |
| `right_hand_drive` | optional bool (`auto`/`0`/`1`) | unset (car coding) | `src/platform/safe_mode.cpp:387`, `include/carplay/platform/safe_mode.hpp:127-128` |
| `kombi_nav` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:407`, `include/carplay/platform/safe_mode.hpp:130` |
| `wired_firewall` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:216`, `include/carplay/platform/safe_mode.hpp:98`, `docs/CONNECTIVITY.md:147` |
| `wireless_firewall` | bool (`0`/`1`) | `1` | `src/platform/safe_mode.cpp:228`, `include/carplay/platform/safe_mode.hpp:100`, `docs/CONNECTIVITY.md:84` |
| `log_level` | `debug\|info\|warn` | `info` | `src/platform/safe_mode.cpp:287`, `include/carplay/platform/safe_mode.hpp:105`, `docs/CONNECTIVITY.md:80` |
| `crash_guard_max` | int `0..20` | `3` | `src/platform/safe_mode.cpp:447`, `include/carplay/platform/safe_mode.hpp:137` |
| `crash_guard_window_sec` | int `1..86400` | `120` | `src/platform/safe_mode.cpp:453`, `include/carplay/platform/safe_mode.hpp:138` |
| `crash_guard_stable_sec` | int `1..86400` | `120` | `src/platform/safe_mode.cpp:459`, `include/carplay/platform/safe_mode.hpp:139` |

Low-level developer/bench keys (`audio_main_pcm`, `audio_alt_pcm`, `usb_sysfs_config_fallback`,
`usb_config_stable_ms`, `wired_firewall_ipv4`, `wireless_firewall_ipv4`, `wired_firewall_ip6tables`,
`wired_ncm_class_requests`, `wired_ncm_device_mac`, `ddp_lend_back`, `ddp_max_stopped_sec`,
`port`, `width`, `height`, `video`, `audio`, `input`, `control`, `oem_icon`, `vehicle_model`,
`wireless_frame_pacing_ms`, `usb_port`) are intentionally left out of the phone form to avoid
clutter and footguns; any of them present in `carplay.conf` are preserved byte-for-byte.

## P12 — CarPlay Diagnostics

### 22. Cancellation-safe live log tail and unified redacted diagnostic report
- `SshSession.exec` registers a `Job.invokeOnCompletion` hook that immediately closes the sshj
  exec channel when the caller's coroutine is cancelled, unblocking `readLine()` and closing the
  remote `tail -n 200 -f` session cleanly without orphaned channels.
- `CarPlayScreen` stops live tail automatically inside `DisposableEffect(Unit) { onDispose { ... } }`
  and `CarPlayViewModel.onCleared()`, and keeps a 500-line rolling buffer in memory.
- `DiagnosticReportBuilder.collectAndRedact` gathers `/etc/version`, `df -k /`, `uptime`,
  `carplayd --compat` (preferring installed `/opt/carplay/carplayd`, falling back to staged
  `/tmp/carplay-stage/install-root/opt/carplay/carplayd`), `/var/local/data/CarPlay/carplay.conf`,
  the last 500 lines of both `app.log` and `entry-carplay-service.log`, and kill-switch/crash-guard
  file states, then runs `LogRedactor.redact` over the entire report before sharing via `FileProvider`.
- Kill-switch status checks `/var/local/data/CarPlay/killswitch` (`ON`/`OFF`), and **Undo kill
  switch** runs `rm -f /var/local/data/CarPlay/killswitch` only after explicit user confirmation.

## P13 — Offline Help

### 23. Bundled plain-Compose troubleshooting screen in the top bar
- Added `HelpScreen` reachable via a top-bar **Help** action alongside the **Info** (ENET
  Network Diagnostics) button, keeping the 3-tab bottom bar (`CarPlay | Android Auto | SSH`)
  unchanged per §4.
- All troubleshooting topics (no Ethernet, no IPv4 / Ethernet tethering, port 22 closed, wrong
  password, host key changed, `@block` meanings with link to `docs/CAR_VISIT.md`, and kill-switch /
  crash-guard / full uninstall recovery) are compiled into the APK as plain Compose text so the
  screen works 100% offline in the car.

## P14 — Backup Hygiene

### 24. Explicit cloud-backup and device-transfer exclusions + immediate credential purge
- Kept `android:allowBackup="false"` and added explicit `android:fullBackupContent="@xml/backup_rules"`
  (API 26–30) and `android:dataExtractionRules="@xml/data_extraction_rules"` (API 31+, covering
  both `<cloud-backup>` and `<device-transfer>`) excluding `entrynav2_credentials.xml` and
  `known_hosts.tsv` (plus `known_hosts.tsv.tmp`).
- `CredentialStore.setRemembered(false, ...)` and `clearPassword()` immediately flush-clear the
  SharedPreferences entry synchronously (`commit()`) and delete the Android Keystore AES-256-GCM
  key alias (`entrynav2_ssh_password_aes_gcm`).
- Extracted `CredentialPersistence` and `PasswordCipher` interfaces so `CredentialStoreTest`
  verifies immediate deletion and XML exclusion consistency on the JVM.

### 25. Fixes from the functional and security review

Fixed after a review with an in-JVM fake head unit (Apache MINA sshd) and a security pass:

- `StepRunner`: stdout and stderr callbacks arrive on two threads, so every append to the step
  output and session log is serialized. A reboot step whose command returns a real non-zero exit
  (for example 127) is now FAILED; exit -1 (no status because the link dropped) stays OK.
- Kill switch: `touch .../killswitch && { [ ! -d /tmp/entry-carplay-service ] || touch .../STOP; }`.
  The kill switch file is what matters; the STOP file is only touched when the service folder exists.
- `carplay.conf` save runs `mkdir -p /var/local/data/CarPlay` before uploading `carplay.conf.tmp`.
- `oem_label` (and every text key) rejects `#` (starts a comment) and leading/trailing spaces
  (trimmed by the parser), instead of saving a value that reads back differently.
- First-use host key: the transport timeout is raised to the approval window (5 min) during
  connect and set back to 30 s afterwards; the dialog itself times out to "rejected" after 5 min.
- Android Auto A6: `trap cleanup_ro EXIT` plus `trap 'cleanup_ro; exit 1' INT TERM HUP PIPE`, and
  `REMOUNTED_RW=1` is set before the rw remount. A phone disconnect (SIGHUP/SIGPIPE) now puts `/`
  back to read-only. A failed ro remount prints `@remount-ro-failed` and A6 reports WARN.
- `LogRedactor` also covers MACs without separators next to a MAC label, BlueZ `dev_AA_BB_…`
  paths, IPv6 (except `::1`), unlabeled 40-hex UDIDs, lowercase VINs, `passwd=`/`psk=`/passphrases
  and `ssid=` values.
- `CarNetwork`: the raw-interface fallback ignores interfaces owned by a Wi-Fi/cellular/VPN
  network, so a Wi-Fi interface named `eth0` is never used as the car link or scanned.
- Bouncy Castle 1.84 → 1.87 (CVE-2026-8763, CVE-2026-13506), with bcpkix/bcutil pinned to the
  same version.
- Root password field uses `KeyboardType.Password` with autocorrect off.
- `Downloader` refuses asset names containing `/`, `\`, `..` or control characters.
- Android Auto ViewModel shows an invalid release tag as an error instead of crashing.
- `pulled_logs/` (unredacted car logs) is excluded from cloud backup and device transfer.

Not changed: the APK is still a debug build (release signing is the maintainer's decision).
