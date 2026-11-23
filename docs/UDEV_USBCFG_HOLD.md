# udev USB Configuration Hold (Visit 6 → Visit 7) and USB Ownership (alpha.10)

Wired CarPlay needs the iPhone in USB configuration 6 (USBMUX + CDC-NCM). On `HU_ENTRYNAV2`
(`/etc/version` `202402191339`), a BMW udev rule switches every Apple device back to
configuration 2 within ~50 ms. This document describes the revert, the udev semantics we checked
for the head unit's udev version, and the additive override that carplayd uses. **BMW's rule file
is never modified.**

## 1. What reverts configuration 6 (Visit 6 evidence)

`/etc/udev/rules.d/99-ipod.rules` (BMW, 3 rules, read on the car; described, not copied):

| Line | Matches | Action |
| --- | --- | --- |
| 16 | `SUBSYSTEM=="usb"`, `ACTION=="add"`, Apple `05ac` + iPod/iPhone product pattern `12[0-9a][0-9a-f]` | Writes `ATTR{bConfigurationValue}="2"` during rule processing, sets `MODE="0666"`, `GROUP="plugdev"` |
| 17 | `block` `sd*` devices of the same Apple products, `add|change` | `ENV{UDISKS_PRESENTATION_NOPOLICY}="1"` (no automount policy) |
| 18 | `SUBSYSTEM=="usb"`, same Apple products, **any action**, `ATTRS{bConfigurationValue}!="2"` | `RUN="/bin/bash -c 'echo 2 > /sys/bus/usb/devices/%b/bConfigurationValue'"` |

Line 18 is the reverter. A configuration switch emits `remove` uevents for the old `3-1:2.*`
interfaces and `add` uevents for `3-1:6.*`. Each of these events has the device as its parent,
the parent's `bConfigurationValue` is now `6`, so line 18 runs `echo 2` and the kernel re-selects
configuration 2. Visit 6 `v6_revert` timeline (uptime seconds, from `udev_monitor.txt` and the
carplayd log):

- `266.663` carplayd `USBDEVFS_SETCONFIGURATION(6)`. `266.663–266.669` `remove 3-1:2.0..2.2`. `266.685–266.697` `add 3-1:6.0..6.6`.
- `266.741` `remove 3-1:6.*`. `266.752` `add 3-1:2.*`. carplayd: `kernel view reverted (50 ms after the ioctl)`.
- The same happened after every ioctl and after every sysfs fallback write. In the 120 s
  window: 13 device re-enumerations, 652 interface `add` and 649 `remove` uevents (~100
  configuration re-selections), load average 7.40 afterwards.

Line 16 also fires on every **device** `add`. At `266.386` the device was added and its
`3-1:2.*` interfaces were removed and re-added within 15 ms, so rewriting the same value
reconfigures the device. For interface `add` events, line 16 writes to
`<interface>/bConfigurationValue`, which does not exist, so it has no effect there.

The Visit 5 hypothesis (Cinemo/`vmostAuxInUSB` or the supplier kernel quirk) is superseded. The
holder snapshots showed no other process holding the usbfs node at the revert. The revert also
hit the root-only sysfs fallback write, which is consistent with a root udev `RUN`.

## 2. Head-unit udev version

| Evidence | Value |
| --- | --- |
| Car, Visit 6 `static.txt` | `udevadm: /bin/udevadm version 206`; running daemon `/lib/systemd/systemd-udevd` (pid 192/195) |
| Extracted firmware `lib/systemd/systemd-udevd` | string `starting version 206`; `libudev.so.1.3.7` |
| Rules directories compiled in | `/etc/udev/rules.d`, `/run/udev/rules.d`, `/lib/udev/rules.d` |

## 3. udev 206 semantics this design relies on

1. **Rule file order.** All `*.rules` files from the three directories are merged by base name
   (a file in `/etc` hides a file of the same name in `/run` or `/lib`). They are then sorted with
   `strcmp()` on the base name and parsed into one rule list. On the car the 99-* order is
   `99-carlife`, `99-fuse`, `99-ipod`, `99-security`, `99-systemd`, `99-usbkbd-sensing`. The
   files without a number prefix (`additional-wlan-interface`, `automount`, ...) come after them.
2. **`RUN` and `RUN:=` are not final in 206.** We disassembled the `RUN` token handler in the
   car's `systemd-udevd` (ARM, `.text` `0xde7c`, the case that logs `RUN '%s' %s:%u`):
   `ldrb r3,[r10,#1]` (token op) `; sub r3,r3,#5 ; cmp r3,#1 ; bls` → `udev_list_cleanup(run_list)`
   for op 5 (`=`) and 6 (`:=`), then always `udev_list_entry_add(run_list, …)`. Nothing records
   a "final" flag and nothing checks one. This matches the systemd 206 source, where only
   `OWNER/GROUP/MODE/NAME/...` honour `:=`. A per-event `run_final` flag only appeared in later
   systemd releases. Consequences:
   - A `RUN:=` in an *earlier* file (e.g. `98-*.rules`) does **not** stop BMW's later `RUN=`:
     `RUN=` clears the list and adds `echo 2` again. **`98-*` cannot work on this head unit.**
   - The **last** `RUN=`/`RUN:=` that matches wins, because `RUN` programs run only after all
     rules were processed.
   - `GOTO`/`LABEL` only work inside one file, so they cannot skip a rule in `99-ipod.rules`.
3. **`TEST=="<absolute path>"`** is a `stat()` existence test evaluated for every event when the
   rule is processed (strings `TEST`, `invalid TEST operation`). The car's own
   `90-alsa-restore.rules` uses `TEST=="/etc/alsa/state-daemon.conf"`, which confirms the absolute
   form works.
4. **Empty `RUN:=""` is avoided.** It would add an empty program, which udevd tries and fails to
   execute (an error line per event). The override uses the same harmless form as BMW's rule:
   `RUN="/bin/bash -c 'exit 0'"` (`/bin/bash` exists: BMW's line 18 uses it).
5. **Reload.** udevd 206 checks the rules directories' timestamps (`udev_rules_check_timestamp`)
   and reloads changed rules by itself. `udevadm control --reload-rules` (alias `--reload`) forces
   it. A reboot always loads them.
6. **Parse check.** `udevadm test` logs `read rules file: <path>` for every file it parses and
   `unknown key` / `invalid rule` on errors.

## 4. The override rule

`scripts/deploy/99-ipod_entrycarplay-usbcfg.rules` → `/etc/udev/rules.d/`. It sorts directly
after `99-ipod.rules` because `_` (0x5f) > `.` (0x2e), and before `99-security.rules`. Since
alpha.10 the file holds two rule lines: the configuration hold below and the ownership rule of
§8. The first line is this one:

```
SUBSYSTEM=="usb", ATTRS{idVendor}=="05ac", ATTRS{idProduct}=="12[0-9a][0-9a-f]", ATTRS{bConfigurationValue}!="2", TEST=="/run/entry-carplayd-usbcfg-hold", RUN="/bin/bash -c 'exit 0'"
```

- Its match keys are BMW line 18's keys plus the flag test. So it only matches events where
  line 18 just ran `RUN=`, and then it replaces that `echo 2` with a no-op.
- **Without the flag file the rule never matches, so behaviour is exactly BMW's.**
- **What else is suppressed during a hold:** line 18's `RUN=` had already discarded every `RUN`
  added by earlier files for these events (for example `80-drivers.rules`
  `RUN{builtin}="kmod load $env{MODALIAS}"` for interface events). Our assignment additionally
  discards only `RUN` entries added *between* `99-ipod.rules` and our file, and no file sorts
  there. `RUN+=` entries from later files (`99-security`, `99-systemd`, `99-usbkbd-sensing`,
  the unnumbered files) are added after ours and still run. `MODE`/`GROUP`/`OWNER`/`ENV`/`TAG`
  are not touched.
- **Line 16 is not suppressed** (an `ATTR{}` write cannot be undone by a later rule). It only acts
  on the device `add` (fresh enumeration), where the kernel already selected configuration 2.
  carplayd switches to 6 afterwards. Line 17 (block devices) is unrelated.

## 5. carplayd side

- Flag: `/run/entry-carplayd-usbcfg-hold` (`contract::kUsbCfgHoldFile`). `/run` is a root-only
  tmpfs, so a crash can never leave the flag behind across a reboot, and non-root processes
  cannot create it.
- `UsbCarPlayBridge` creates the flag atomically (temp file + `rename`, content
  `pid=<pid> mono_ms=<ms> wired session: 05ac:<pid> port=… cfg 2 -> 6`) **right before**
  `switchConfiguration()`, and only when wired is enabled (the bridge exists only with
  `wired=1`). It removes the flag in `teardownDevice()` (device removal, switch failure, session
  error, give-up) and in `stop()` / the destructor (daemon exit). Log tag `usbcfg-hold`: `created`,
  `refreshed`, `removed hold flag … (<reason>)`. Each line carries the usual
  `<CLOCK_MONOTONIC> <UTC>` prefix.
- Crash safety: at startup carplayd removes a stale flag, unless it names another *live*
  `carplayd` pid. The HMI app removes it when it reaps the carplayd child. The systemd unit has
  `ExecStopPost=-/bin/rm -f /run/entry-carplayd-usbcfg-hold`. `uninstall.sh` removes it.
- `carplay.conf`: `usb_cfg_hold=1` (default; `0` = never create the flag, BMW behaviour).
  `usb_sysfs_config_fallback` now defaults to **`0`**. Its root sysfs write fed the Visit 6
  re-add storm, and with the hold the ioctl alone is expected to stick. The kernel-view
  verification (`usb_config_stable_ms`) is unchanged.
- `carplayd --compat` line `udev_usbcfg`: `@ok` when the rule is installed. `@warn` (wired
  enabled) or `@info` (wired disabled) when BMW's rule exists but ours is missing, or when
  `usb_cfg_hold=0`. `udev_usbcfg_hold` `@info` when the flag is present.

## 6. Installer

`install.sh` installs the rule (mode 0644, `REMOVE` entry in the manifest; a pre-existing file of
the same name is backed up and restored). It then runs `udevadm control --reload-rules`
(non-fatal; skipped for `--root` fake roots and printed in `--dry-run`). `--no-udev-rule` skips it.
`uninstall.sh` removes the rule and the flag, then reloads.

## 7. Residual risks

- If carplayd gives up while the iPhone stays in configuration 6, the flag is removed but no new
  uevent arrives, so BMW's rule does not switch the phone back to 2 until the next uevent or a
  replug. The native BMW iPod/CarPlay path then needs a replug.
- Unknown content of `99-usbkbd-sensing.rules` and the unnumbered `/etc` rule files. They sort
  after our rule, so their `RUN+=` still runs. A `RUN=` there would also win over ours (the
  Visit 7 `udevadm test` step shows the final RUN list).
- The supplier kernel option `CONFIG_USB_IAP_CONFIGURATION` (`use iap configuration`) still
  selects configuration 2 at enumeration. It was not seen reverting a running configuration in
  Visit 6.

## 8. USB ownership rule (alpha.10, Visit 12 "Path A")

**Problem (Visit 10 Test A/A2, Visit 11).** BMW's DDPServer (`User=auxmms`, `Group=mplayer`,
`CapabilityBoundingSet=` empty) opens the iPhone's `/dev/bus/usb/BBB/DDD` node itself (`99-ipod.rules`
line 16 sets `MODE="0666"`; `99-security.rules` sets `GROUP="usbdev"`, observed `crw-rw-rw- 0 1004`).
It does this when `vmostAuxInUSB` asks over `ddp://127.0.0.1:30001?PATH=iap://usb:///dev/bus/usb/…`,
and it claims interface 2 (HID iAP) of every new Apple device. That includes the 6-configuration
device that appears after our CarPlay mode switch.

Keeping DDPServer alive keeps BMW Bluetooth audio and avoids the ResetMgr reboot ~5.5 min after a
DDPServer stop. But then carplayd either meets a foreign usbfs claim (`detach_usbfs_driver=0`), or
detaches it and loses the phone 175–250 ms later (`detach_usbfs_driver=1`, 8/8 in Test A2).

**Rule** (second line of the file):

```
ACTION=="add|change", SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="05ac", ATTR{idProduct}=="12[0-9a][0-9a-f]", TEST=="/run/entry-carplayd-usbown", OWNER:="root", GROUP:="root", MODE:="0600"
```

- **Only device nodes** (`ENV{DEVTYPE}=="usb_device"`; interface events have no node), only Apple
  iPod/iPhone product IDs, and **only while** `/run/entry-carplayd-usbown` exists. Without the
  flag the rule never matches, and BMW's `0666` applies unchanged.
- **`:=` is final** for `OWNER`, `GROUP` and `MODE` in udev 206 (the `mode_final` /
  `owner_final` / `group_final` event flags; unlike `RUN`, see §3). The later
  `99-security.rules` `GROUP="usbdev"` therefore cannot turn the node into `0660 root:usbdev`.
  BMW's earlier `MODE="0666"` / `GROUP="plugdev"` are overridden because this line is evaluated
  after them.
- **`add|change`**: udev re-applies permissions on `change` events whenever a rule sets a group, so
  the rule also covers them. `remove` is excluded.
- **No race at creation**: devtmpfs creates a `usb_device` node `0600 root:root` (the kernel's
  `usb_devnode()` sets no mode). BMW's rules would widen it to `0666`; with the flag present udev
  keeps it at `0600`, so DDPServer never gets a window in which it could open the node.
- **`RUN` is not touched**, so the first line's hold semantics (§3–§4) are unchanged and the two
  lines are independent. BMW's line 16 `ATTR{bConfigurationValue}="2"` still runs on `add`
  (expected: the phone enumerates in configuration 2 and carplayd switches to 6 itself).

**carplayd side** (`include/carplay/platform/usb_own_isolate.hpp`, `carplay.conf`
`usb_own_isolate=1` default, `usb_own_return=reset|chmod|none` default `reset`):

1. Every Apple device the bridge opens has its node `stat()`ed. Without the flag, the permissions
   are recorded as "BMW's" (normally `0666 0:1004`).
2. The flag is created atomically (`pid=… mono_ms=… before CarPlay mode switch: …`) **before** the
   `0xC0/0x52` request. If the phone arrived already in CarPlay mode, it is created before
   `SET_CONFIGURATION`.
3. The re-enumerated 6-configuration node is logged: `usbown: /dev/bus/usb/003/NNN (6 configs): node
   0600 0:0 -> isolated …`. If it is not `0600 root:root` (rule missing, or rules not reloaded),
   a `NOT isolated` warning is logged.
4. The flag belongs to the connectivity layer, not to the per-attempt bridge. It survives the
   mode-switch re-enumeration, phone drop-outs and the wired retry backoff.
5. Release happens on CarPlay stop (STOP file, SIGTERM/SIGINT, daemon exit), on wired give-up, and
   on startup stale cleanup of a flag left by a dead carplayd. Also on `uninstall.sh` and the
   systemd unit's `ExecStopPost`. On a release with give-back, the current node (if it still
   exists and is still `0600 root:root`) gets the recorded BMW permissions back (if none were
   seen: BMW's `MODE="0666"` with the owner/group of the bus root hub node `BBB/001`). With `reset`,
   it also gets one `USBDEVFS_RESET`, so a phone that falls back to default mode re-enumerates
   under BMW's rules and DDPServer sees a fresh device. With `chmod`, or a phone that stays in
   CarPlay mode, BMW's USB/iPod source returns at the next replug.

**Residual risks.**
- DDPServer's handling of `EACCES` on a new Apple node is unknown offline (no binary in the
  extracted tree). Visit 12 watches its pid, its `/tmp/Mediaplayer` trace and the ResetMgr
  CoreDump slots.
- `libEntryCarPlay.so` is kept byte-identical, so its child-reaping cleanup does not know
  `/run/entry-carplayd-usbown`. After a carplayd crash, Apple nodes created before the next
  carplayd start or a reboot stay `0600`.
- An unrelated Apple device plugged in while CarPlay runs also gets `0600`. It is not opened by
  carplayd unless it is the phone the bridge selects.
