# Android installer app: plan and spec

Status: **plan**, branch `feat/android-installer`. Idea from @audibert987 in issue #6.

This file is the full spec. An implementer (human or AI) builds from it **without asking
questions**. Where something is unclear, choose the safest option and write the choice in
`android/DECISIONS.md`.

## 1. Goal

An Android app, `EntryNav2 Installer`. It installs, checks and uninstalls the two EntryNav2
projects on a BMW `HU_ENTRYNAV2` head unit from a phone, without a PC. It has three tabs:

| Tab | What it does |
|---|---|
| **CarPlay** | Installs this repo's release (`entrynav2-carplay-vX.Y.Z-armhf.tar.gz`) |
| **Android Auto** | Installs [`Jiraiya43/EntryNav2-Android-Auto`](https://github.com/Jiraiya43/EntryNav2-Android-Auto)'s release (`entrynav2-android-auto-X.Y.Z-armhf.tar`) |
| **SSH** | A plain SSH terminal to the head unit |

The app is **only an installer**. It never redistributes either project's binaries. It downloads
each release from that project's own GitHub Releases page and verifies the checksum. Each tab shows
the project name, its author, its license and a link to its repo.

## 2. Hard constraints (do not break)

1. **Same commands as the docs.** The app runs exactly the commands of `README.md` (CarPlay
   "Installation" section) and of Android Auto's `docs/INSTALLATION.md` **at the release tag** being
   installed. Do not invent other install steps. Put every remote command in one file per project
   (`CarPlayScript.kt`, `AndroidAutoScript.kt`) so a reviewer can compare it line by line with the docs.
2. **No root password in the app or repo.** The user types it. Keep it in memory by default. Store
   it only if the user ticks "Remember", and then only with Android Keystore
   (`EncryptedSharedPreferences` or a Keystore-wrapped AES key).
3. **Stop on `@block`.** If a compat check prints a `@block|…` line, the Install button stays
   disabled. Exception, Android Auto only: `@block` on `alps`, `uuid` or `spp` with detail
   `wireless only` shows a warning and allows install (as its docs say).
4. **Explicit confirmation** before each step that writes to the car (install, uninstall, reboot,
   kill switch). The dialog shows the exact command text. First screen and each install dialog say:
   "Car parked, ignition on. Do not switch the ignition off during install."
5. **Checksum before upload.** CarPlay: check against `SHA256SUMS` from the same release. Android
   Auto: check against `<archive>.sha256`. A mismatch blocks the upload.
6. **Offline at the car.** ENET has no internet. Download and verify the archives **before**
   connecting to the car, into app-private storage. The install flow works with no internet.
7. **Host key trust on first use.** On first connect, show the SHA-256 host key fingerprint and ask
   the user to accept it. Store it per host. If the key changes later, refuse and show a warning.
   Never accept all host keys without asking.
8. **Repo rules.** Do not commit `.so`, `.tar.gz`, keystores, keys or files over 2 MB (see
   `scripts/ci/check_repo_content.sh`). Do not change anything outside `android/`,
   `.github/workflows/android.yml`, `docs/ANDROID_INSTALLER*.md` and one README link.
9. **License.** The app source is GPL-3.0-or-later, like this repo. Each project tab credits its
   project and states its license.

## 3. How the phone reaches the car

```
Android phone ── USB-C Ethernet adapter ── ENET cable (OBD) ── HU_ENTRYNAV2  root@169.254.1.0:22
```

- The head unit uses a link-local address (`169.254.1.0` on the reference car). A PC finds it with
  automatic (APIPA) addressing. **Android may not give itself a 169.254.x.x address on Ethernet
  when there is no DHCP.** That is the main technical risk: see Phase 0.
- An Ethernet network without internet is never Android's default network. Every socket to the car
  must be **bound to the Ethernet `Network`**:
  `ConnectivityManager.requestNetwork(NetworkRequest.Builder().addTransportType(TRANSPORT_ETHERNET)
  .removeCapability(NET_CAPABILITY_INTERNET).build(), callback)`, then create the SSH socket with
  `network.socketFactory`.
- The host address is editable (default `169.254.1.0`, port 22, user `root`).
- A "Test connection" button reports one of: no Ethernet adapter, link up but no IPv4 address,
  TCP port 22 unreachable, SSH auth failed, OK. Show the phone's current Ethernet IP.

## 4. Tech stack (fixed, do not ask)

| Item | Choice |
|---|---|
| Location in repo | `android/` (own Gradle project, Gradle wrapper committed) |
| Language / UI | Kotlin, Jetpack Compose, Material 3, one Activity, bottom navigation with 3 tabs |
| minSdk / targetSdk | 26 / latest stable |
| SSH | `com.hierynomus:sshj` (exec channel, SFTP upload with SCP fallback, PTY shell) |
| HTTP | `HttpURLConnection` or OkHttp. GitHub REST API without a token |
| Async | Kotlin coroutines + `StateFlow` ViewModels |
| Tests | JUnit, unit tests on pure-Kotlin logic. No emulator in CI |
| Application id | `io.github.oguzkarcan.entrynav2installer` |

The head unit's SSH server may be old. Turn on the older key exchange, cipher and host key
algorithms in the sshj config (for example `ssh-rsa`, `diffie-hellman-group14-sha1`,
`diffie-hellman-group1-sha1`, `aes128-cbc`). Keep them after the modern ones.

## 5. Module layout

```
android/
  settings.gradle.kts, build.gradle.kts, gradle/, gradlew, gradlew.bat
  DECISIONS.md                      choices made while building
  app/src/main/java/io/github/oguzkarcan/entrynav2installer/
    MainActivity.kt                 Compose host, bottom nav: CarPlay | Android Auto | SSH
    net/CarNetwork.kt               finds the Ethernet Network, binds sockets, link diagnostics
    ssh/SshSession.kt               connect, exec(cmd) -> (exitCode, stdout, stderr) streamed, upload(file, remotePath), shell()
    ssh/HostKeyStore.kt             TOFU fingerprints per host
    ssh/RemoteExecutor.kt           interface over SshSession (faked in tests)
    release/GitHubReleases.kt       latest release + asset list for owner/repo
    release/Downloader.kt           download with progress, resume, SHA-256 verify
    release/ChecksumFiles.kt        parses SHA256SUMS and *.sha256
    install/CompatParser.kt         parses @ok|… @warn|… @block|… lines into a result
    install/InstallStep.kt          step model: id, title, command, writesToCar, check(output)
    install/StepRunner.kt           runs steps in order, stops on first failure, keeps full log
    install/carplay/CarPlayScript.kt
    install/androidauto/AndroidAutoScript.kt
    ui/carplay/…  ui/androidauto/…  ui/ssh/…  ui/common/ (ConfirmDialog, LogView, ConnectionCard)
  app/src/test/…                    unit tests
```

## 6. Tab flows

Every project tab has the same screen:

1. **Release card**: latest version, release notes link, `Download` button, then `Verified ✓` or
   `Checksum mismatch ✗`. You can also pick an older release from a list.
2. **Connection card** (shared by all tabs): host, user, password, Test connection.
3. **Steps list**: each step shows pending / running / ok / warn / failed, with live output.
   Buttons: `Check car` (read-only steps), then `Install` (writing steps), `Uninstall`, `Get logs`.
4. **Log**: the full session log. You can share it as a text file. Before sharing, redact MACs,
   serial numbers, VINs and non-`169.254.x.x` IPs (see `docs/CAR_VISIT.md`).

### 6.1 CarPlay script (source: this repo's `README.md`, "Installation")

Archive layout: `install-root/…` and `deploy/install.sh`, `deploy/uninstall.sh`, … at the top level.

| # | Step | Writes? | Remote command / action | Pass rule |
|---|---|---|---|---|
| C1 | Upload | /tmp only | upload archive to `/tmp/entrynav2-carplay.tar.gz` | size matches |
| C2 | Unpack | /tmp only | `rm -rf /tmp/carplay-stage && mkdir -p /tmp/carplay-stage && tar -xzf /tmp/entrynav2-carplay.tar.gz -C /tmp/carplay-stage` | exit 0 (if BusyBox `tar -z` fails, use `gzip -dc … \| tar -xf - -C …`) |
| C3 | Compat | no | `LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat` | no `@block` line |
| C4 | Dry run | no | `sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run` | exit 0 |
| C5 | Install | **yes** | `sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe` | exit 0 |
| C6 | Reboot | **yes** | `systemctl reboot` (the connection drops: that is expected) | — |

Other actions:
- Uninstall: `sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run`, confirm, run it
  without `--dry-run`, then reboot. Option: `--keep-data`.
- Kill switch: `touch /var/local/data/CarPlay/killswitch; touch /tmp/entry-carplay-service/STOP`.
- Get logs: download `/var/local/data/CarPlay/app.log` and `/tmp/entry-carplay-service.log`.
- Installed version: show it if the install leaves a version file. Otherwise show "unknown". Do not guess.

### 6.2 Android Auto script (source: `Jiraiya43/EntryNav2-Android-Auto` `docs/INSTALLATION.md` at the release tag, v1.0.0 when written)

Archive: `entrynav2-android-auto-$V-armhf.tar`, which unpacks to the folder `entrynav2-android-auto-$V/`.

| # | Step | Writes? | Remote command | Pass rule |
|---|---|---|---|---|
| A1 | Upload | /tmp only | upload to `/tmp/entrynav2-android-auto-$V-armhf.tar` | size matches |
| A2 | Unpack + MD5 | /tmp only | `cd /tmp && rm -rf entrynav2-android-auto-$V && tar -xf entrynav2-android-auto-$V-armhf.tar && cd entrynav2-android-auto-$V && md5sum -c MD5SUMS` | every line `OK` |
| A3 | Car info | no | `head -n 1 /etc/version; df -k /` | ≥ 16384 KB available on `/` (else warn and block) |
| A4 | Loader check | no | the `LD_TRACE_LOADED_OBJECTS` loop of step 2, verbatim | prints **nothing** |
| A5 | Compat | no | `LD_LIBRARY_PATH=$L XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 HOME=/tmp busybox timeout -t 60 ./opt/aa/aa-supervisor --compat` | no `@block` (wireless-only exception, see §2.3) |
| A6 | Install | **yes** | the step 3 block, verbatim (`mount -o remount,rw /` … `md5sum -c`). Run it as one script with `set -e` and a `trap` that always runs `mount -o remount,ro /` | readback all `OK` |
| A7 | Reboot | **yes** | `rm -rf /tmp/entrynav2-android-auto-$V /tmp/entrynav2-android-auto-$V-armhf.tar; reboot` | — |

- Before A6, tell the user to stop a running Android Auto from iDrive (*Stop Android Auto*). Ask
  them to confirm.
- Uninstall: only show it if the upstream docs at that tag describe it (`docs/MAINTENANCE.md`).
  Otherwise link to the doc and do not run anything.
- The script is tied to the upstream doc version. If the release is newer than the version this
  script was written for (1.0.0), show "Install steps were written for 1.0.0. Check the upstream
  guide" and ask for an extra confirmation.

### 6.3 SSH tab

- Interactive PTY shell (`xterm`, 80×24, resizes with the screen) on the shared connection card.
- Output: monospace scrollback with basic ANSI colour/cursor handling. A full emulator is not
  required: handle colours, `\r`, `\b` and clear-screen, and strip other escapes.
- Input line plus a keys row: `Ctrl-C`, `Tab`, `↑`, `↓`, `Esc`.
- Quick commands (paste them, do not run them): `cat /etc/version`, `df -k /`, `uptime`,
  the CarPlay and AA log paths.
- No SFTP browser in v1.

## 7. Phases (do them in order, commit after each one)

| Phase | Deliverable | Done when |
|---|---|---|
| **P0 Spike** | `CarNetwork.kt` + a debug "Network" screen: list networks, Ethernet link/IP, TCP probe to host:22 bound to the Ethernet network | builds. Write in `DECISIONS.md` how to test it in the car. If Android gets no 169.254 address, add an advanced "static IP" note (adapter/OS limit) |
| P1 Scaffold + CI | Gradle project, 3 empty tabs, `.github/workflows/android.yml` (JDK 17, `./gradlew test assembleDebug`, upload `app-debug.apk` artifact, `paths: android/**`) | `./gradlew test assembleDebug` passes |
| P2 SSH core | `SshSession`, `HostKeyStore`, `RemoteExecutor`, connection card | unit tests for HostKeyStore. Connection card works against any SSH server |
| P3 Releases | `GitHubReleases`, `Downloader`, `ChecksumFiles` | tests: parse real `SHA256SUMS` and `.sha256` samples, mismatch detection |
| P4 Step engine | `InstallStep`, `StepRunner`, `CompatParser` | tests: `@block` stops, the wireless-only exception, a failed step stops the rest, the remount-ro trap is in the A6 script |
| P5 CarPlay tab | §6.1 | tests: generated commands match the §6.1 table exactly (golden strings) |
| P6 Android Auto tab | §6.2 | golden-string tests for A2–A7 |
| P7 SSH tab | §6.3 | manual |
| P8 Docs | `docs/ANDROID_INSTALLER.md` user guide (adapter, cable, steps, screenshots placeholder), README link in "Installation" | — |

## 8. Out of scope for v1

USB-stick update flows, which both projects already have in iDrive. Getting or unlocking root SSH.
Publishing to the Play Store. Release signing: debug builds only, signed later by the maintainer.
Wireless CarPlay settings editing.

## 9. Open items for the maintainer (not for the implementer)

- Ask Jiraiya43 whether the app may download their releases and show their install steps
  (their license is PolyForm, not GPL).
- Decide whether @audibert987 gets credit or co-maintainership of the app (proposed in #6).
- First in-car test of P0 on the reference F20 with a USB-C Ethernet adapter.

## 10. v1.1 additions (ideas from Flare Drive)

[Flare Drive](https://github.com/CallMeLewis/flare-drive-app) is a closed-source Android companion
app for EntryNav2 (Android Auto plus plugins). We take **ideas only** from its public README. We copy
no code, assets or text from it. Same rules as §2. Do them in order and commit after each one.

| Phase | Feature | Done when |
|---|---|---|
| **P9 Ethernet tethering** | Second connection method, next to the plain adapter: the user turns on **Ethernet tethering** in Android's hotspot settings, so the phone serves DHCP on the ENET link. `CarNetwork` must then find the tethering interface (`NetworkInterface`, name like `eth*`/`usb*`/`rndis*`, not a `ConnectivityManager` network) and bind sockets to that interface's local address. The connection card gets a short guided checklist with a button that opens the tethering settings (`Settings.ACTION_WIRELESS_SETTINGS` fallback). Diagnostics show which method is active | unit tests for interface selection logic. `DECISIONS.md` says how to test both methods in the car |
| **P10 Auto-discovery** | "Find head unit" button: probe TCP :22 on `169.254.1.0` first, then on the DHCP leases/neighbours of the active ENET/tether interface (read `/proc/net/arp`), then on a bounded scan of that interface's /24 (max 254 hosts, 300 ms timeout, 32 parallel, cancellable). Fill in the host field with the first SSH banner found. Never scan any network that is not ENET/tether | unit tests for candidate ordering and the /24 bound |
| **P11 CarPlay settings** | A "Settings" section in the CarPlay tab. It reads `/var/local/data/CarPlay/carplay.conf`, shows the known keys as switches/fields with one line of help each, and shows a **diff review** before it writes the file back. Take the key names, defaults and meanings from this repo's code and docs (`docs/COEXISTENCE.md`, `docs/CONNECTIVITY.md`, `docs/CAR_VISIT.md`, the config parser in `src/`). Keep unknown keys and comments unchanged. Write atomically (`.tmp` then `mv`), keep a `.bak`, and say that a CarPlay restart or reboot is needed | golden tests: parse → edit → serialize keeps unknown lines and comments byte-for-byte |
| **P12 Diagnostics** | (a) live tail of `app.log` / `entry-carplay-service.log` (`tail -n 200 -f`, stops when you leave the screen). (b) "Export diagnostic report": `/etc/version`, `df -k /`, `uptime`, `carplayd --compat` output, carplay.conf, the last 500 log lines, kill-switch/crash-guard state, all passed through `LogRedactor`, then shared as one `.txt`. (c) Show whether the kill switch is on (file `/var/local/data/CarPlay/killswitch` exists), with an "Undo kill switch" button (`rm -f` that file, with confirmation) | unit test for report assembly + redaction |
| **P13 Offline help** | A Help screen with the troubleshooting text bundled in the APK: no Ethernet, no IPv4, port 22 closed, wrong password, host key changed, `@block` meanings (link to `docs/CAR_VISIT.md` topics), how to undo with the kill switch / uninstall. Plain Compose text, works offline | manual |
| **P14 Backup hygiene** | Exclude the credential store and host-key store from cloud backup and device transfer (`android:dataExtractionRules` + `android:fullBackupContent`). Turning "Remember" off deletes the stored password at once. Unit test that it is deleted | test passes |

Not taken (for now): car Wi-Fi + QR code (needs an iDrive-side change), app lock, telemetry.
