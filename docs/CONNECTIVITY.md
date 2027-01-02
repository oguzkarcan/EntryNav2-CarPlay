# Transport-to-Daemon Connectivity Orchestration (`CarPlayConnectivity`)

This document describes how `CarPlayDaemon` orchestrates the Phase 4 wireless and wired CarPlay transports into the existing AirPlay/CarPlay `SessionServer`.

## Overview

`CarPlayConnectivity` ([carplay_connectivity.hpp](../include/carplay/platform/carplay_connectivity.hpp), [carplay_connectivity.cpp](../src/platform/carplay_connectivity.cpp)) is owned by `CarPlayDaemon` and runs exclusively on the single-threaded `Reactor` loop. All vehicle-facing backends sit behind interfaces so the full pipeline runs unmodified under host simulation fakes. Vehicle-specific constants, ABI guards, QoS values, and live-car probe procedures referenced below are tracked in [docs/VEHICLE_FACTS.md](VEHICLE_FACTS.md).

```
                      +---------------------+
                      |    CarPlayDaemon    |
                      | (Reactor + Session) |
                      +----------+----------+
                                 |
                                 v
                      +---------------------+
                      | CarPlayConnectivity |
                      +---+-------------+---+
                          |             |
        Wireless (BT+WiFi)|             | Wired (USB+NCM)
                          v             v
     +-----------------------+       +-------------------------+
     | BtTransport           |       | UsbCarPlayBridge        |
     | (ALPS SPP preferred,  |       | (UsbHost + CDC-NCM      |
     |  kernel RFCOMM fb)    |       |  <-> TapIface)          |
     +-----------+-----------+       +------------+------------+
                 |                                |
                 v                                v
     +-----------------------+       +-------------------------+
     | BtSessionAdapter      |       | UsbBridgeSessionAdapter |
     +-----------+-----------+       +------------+------------+
                 |                                |
                 +---------------+----------------+
                                 |
                                 v
                  +-----------------------------+
                  | iap2::Session + AuthProvider|
                  | (Ident 0x1D01 + Auth 0xAA0x)|
                  +--------------+--------------+
                                 |
               +-----------------+-----------------+
               | Wireless                          | Wired
               v                                   v
    +-----------------------+           +-----------------------+
    | WifiAp (EVO native    |           | 0x4301 StartSession   |
    |  preferred, hostapd   |           | (TAP IPv6 link-local, |
    |  fallback)            |           |  no %ifindex scope)   |
    | -> 0x5703 + 0x4301    |           +-----------+-----------+
    | -> MdnsAdvertiser     |                       |
    |    (_airplay._tcp)    |                       |
    +----------+------------+                       |
               |                                    |
               +-----------------+------------------+
                                 |
                                 v
                   +---------------------------+
                   | SessionServer TCP (:7000) |
                   | HAP/RTSP + CarPlay Video  |
                   +---------------------------+
```

## Safe Configuration Defaults & CLI Switches

Both transports default to **disabled** (`false`) in `CarPlayDaemonConfig` and `CarPlayConnectivityConfig`. At start `carplayd` goes by the iDrive menu: *USB cable instead of wireless* ticked is USB only. Not ticked, `carplay.conf` counts, and when it has `wireless=0` and `wired=0`, as installed, wireless is switched on. `--wired`, `--wireless` and their `--no-` forms override all of this. The same rule applies when `entry-carplay.service` was enabled by hand: without a chosen cable, wireless is then on from boot.

When the iPhone is ready for wireless CarPlay but the car's Wi-Fi cannot carry it (no Wi-Fi in the car, no antenna, or the iPhone never gets through), the menu shows *Connection failed - use USB cable*. `carplayd` keeps accepting new attempts, and the message goes away when a session starts. Selecting that row restarts CarPlay.

| Setting / CLI Flag | Default | Purpose / Safe-Default Rationale |
| --- | --- | --- |
| `enable_wireless` (`--wireless` / `--no-wireless`) | `false` | Avoids borrowing ALPS SPP slot 5 or bringing up the car-native Wi-Fi AP (`vmostd`/`wland`) until wireless CarPlay and an `AuthProvider` are explicitly enabled. |
| `enable_wired` (`--wired` / `--no-wired`) | `false` | Avoids probing or claiming Apple USB interfaces alongside existing BMW HU infotainment/MediaPlayer processes unless explicitly enabled. |
| `usb_host_config.detach_kernel_driver` / `usb_bridge_config.detach_kernel_driver` | `false` | Preserves kernel USB drivers (HID/Audio) unless explicitly overridden; switches cleanly via `0xc0/0x52`. |
| `usb_host_config.detach_usbfs_driver` / `usb_bridge_config.detach_usbfs_driver` | `false` | Enforces USB coexistence: never calls `USBDEVFS_DISCONNECT` to detach bound `usbfs` (`MediaPlayer`/`vmostAuxInUSB`/`CARPLAY`) drivers by default. |
| `usb_sysfs_config_fallback` (`carplay.conf`) | `0` | Opt-in fallback (`1`) to write sysfs `bConfigurationValue` directly when `USBDEVFS_SETCONFIGURATION` does not stick. Default `0` since Visit 6 (the sysfs write fed the `99-ipod.rules` re-add storm). |
| `usb_cfg_hold` (`carplay.conf`) | `1` | Creates `/run/entry-carplayd-usbcfg-hold` right before switching an Apple USB device to configuration 6 (removed on wired teardown/exit) so `/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules` suppresses BMW's `99-ipod.rules` revert (`docs/UDEV_USBCFG_HOLD.md`). |
| `usb_own_isolate` (`carplay.conf`) | `1` | alpha.10 Path A: creates `/run/entry-carplayd-usbown` right before the Apple `0xC0/0x52` mode switch (and before `SET_CONFIGURATION` if the phone arrived in CarPlay mode). While it exists, the ownership line of `99-ipod_entrycarplay-usbcfg.rules` gives every new Apple USB node `0600 root:root`, so DDPServer (`auxmms`, no capabilities) cannot open or claim the CarPlay-mode iPhone and can stay running (`ddp_handoff=0`, BMW Bluetooth audio kept, no ResetMgr reset). Kept across re-enumeration, drop-outs and wired retries; removed on CarPlay stop, SIGTERM/SIGINT, daemon exit, wired give-up and by the startup stale cleanup. `0` = BMW permissions (rollback; wired then needs `ddp_handoff=1`). |
| `usb_own_return` (`carplay.conf`) | `reset` | How the iPhone goes back to BMW when the ownership flag is released: `reset` restores the node permissions recorded from the pre-switch BMW node and issues one `USBDEVFS_RESET` (re-enumeration under BMW's rules if the phone drops CarPlay mode); `chmod` restores the permissions only (BMW USB/iPod source returns at the next replug); `none` leaves the node as it is. |
| `wired_available_current_ma` (`carplay.conf`) | `1000` | Current (mA, 500..2400) offered to the iPhone in the wired iAP2 PowerSourceUpdate. Defaults to `1000` mA to stay within BMW EntryNav2 USB port limits (avoiding VBUS over-current drop-offs on low-battery USB-C iPhones). If the USB link drops within 15 s of PowerSourceUpdate (before AirPlay starts or early in an active session as video encoding + charging peak), `carplayd` automatically steps down (`>1000 -> 1000 -> 500` mA) for subsequent attempts. Logged at start and in `--compat` (`wired_current_ma=`). |
| `wired_fast_reattach` (`carplay.conf`) | `1` | alpha.11: while a wired retry is pending, read `/sys/bus/usb/devices/<port>/{idVendor,busnum,devnum}` every 250 ms and retry at once (≤ 1/s) when a new Apple device instance appears, instead of waiting out the backoff timer. `0` = timer only. |
| `wired_ncm_class_requests` (`carplay.conf`) | `1` | Sends the CDC-NCM parameter requests (`GET_NTB_PARAMETERS`, `SET_NTB_FORMAT` if NTB-32 is offered, `SET_NTB_INPUT_SIZE` if needed) while the data interface is in alternate setting 0, before `SET_INTERFACE(data, 1)` (NCM 1.0 / Linux `cdc_ncm` order). `0` = DiPlay behaviour: claim + `SET_INTERFACE(data, 1)` only, NTB-16 defaults assumed (Visit 9). |
| `wired_ncm_device_mac` (`carplay.conf`) | `1` | Uses the NCM `iMACAddress` as the TAP (host) MAC and as the wired `0x4301` `deviceIdentifier` (DiPlay `ncm.hostMac`). `0` = derived TAP MAC + AirPlay `deviceID` (Visit 8 behaviour). |
| `log_level` (`carplay.conf`) | `info` | `debug`, `info` or `warn`; applied with `setLogLevel()` at carplayd start (Visit 9b). |
| `audio_output` (`carplay.conf`) | `bluetooth` | Default `carplay` up to v0.3.1; set `audio_output=carplay` to opt in to CarPlay audio over vMOST/ALSA. `bluetooth` offers no CarPlay audio in `/info` so the iPhone keeps audio on the car's Bluetooth link (needs `ddp_handoff=0`, Visit 10). The wired iAP2 identification declares no `BluetoothTransportComponent`, so iOS has no iAP2 link between BMW's A2DP connection and the CarPlay accessory (alpha.10 test); whether iOS keeps A2DP during an active wired session is measured in Visit 12. |
| `audio_main_pcm` / `audio_alt_pcm` (`carplay.conf`) | `entertainment,plug:7ch` / `carplay_alt` | ALSA PCM chains tried in order (2 ch, then 1 ch), every attempt logged. Bare `7ch` is an `S32_LE` dshare without `plug` and fails `S16_LE` (Visit 10), hence `plug:7ch` since alpha.9. |
| `vmost_audio_route` (`--vmost-audio-route` / `--no-vmost-audio-route` / `carplay.conf`) | `1` | alpha.9: with `audio_output=carplay`, asks BMW's vMOST `ConnectionMaster` (`0x03.00`) for the OEM CarPlay routes before opening the PCM: `0x315` (main -> `entertainment`, makes `auxbt` release `01ch`, Dirana speakers, volume knob) and `0x31A` (alt -> `carplay_alt`, ducks the radio). Each request runs in a short `carplayd --audio-route build|remove <hex>` child (libvmostclient allows one connection per process; EvoKnob owns carplayd's). `0x315` is held for the AirPlay session, `0x31A` until 2 s after the last prompt; every held route is removed on session end, `STOP`, daemon exit and signal exit. |
| `call_gain_db` (`carplay.conf`, `0..15`) | `15` | "Car speakers" mode only, where calls and music share the car's entertainment volume: raises the sound of calls (`audioType` `telephony`; not Siri, prompts, navigation or music) by this many dB, so the volume need not be turned up for a call and down again afterwards. Speech at the usual level (-18 to -15 dBFS RMS) gets exactly this gain; an automatic level control gives quieter callers up to 9 dB more and louder ones less (never more than twice the setting, never an attenuation). It follows speech only, so the gain holds in a pause and background noise is not pumped up. A 150 Hz high-pass and a +2 dB shelf above 1.5 kHz put the level where speech is understood over road noise. A limiter keeps peaks below -1 dBFS: it sees them 5 ms ahead and turns the volume down smoothly instead of bending them, which adds 6 ms of delay. `0` = samples unchanged. At `15` a normal call is close to the loudest that fits below full scale: a larger number would only distort. Every call logs one `evo_audio: call sound:` line: gain set and applied (average, lowest..highest), peak, RMS and median level of the speech before and after, share of limited samples, RMS of the last music played before the call, the car volume at its start and end, and how much sound was left out to catch up (sound that waited while the speakers opened, #72) and how often it ran out. With the call's `out` level at or above the music's and the call still too quiet, the difference is made outside carplayd. |
| `release_bt_music` (`carplay.conf`) | `0` | "Car speakers" mode over the cable or a dongle only (#47, #51). `1`: when the iPhone sends `disableBluetooth`, asks the car's Bluetooth stack once per session to drop every Bluetooth link (`BtApplDevDisconnectAllReq`; the stack refuses to drop music alone). A call over the car's Bluetooth and a second phone are dropped too, and nothing connects them again but the phones themselves. It was the first answer to #51 (BMW's Bluetooth player aborts when CarPlay takes the speakers from it, and the head unit restarts) and is off since carplayd keeps the car's sound semaphore itself and opens a sound device only after the car granted its route. |
| `echo_cancel` (`carplay.conf`, `0`/`1`) | `1` | "Car speakers" mode only, calls only (not Siri): takes the car's loudspeakers out of the microphone signal, so the other side does not hear itself. Uses the head unit's `libspeexdsp.so.1` and its ALSA device `barge_in` (microphone and loudspeaker reference). Older software has no `barge_in` (#58, #69): carplayd then defines it from the car's `asymed`, in its own memory only (not tried in a car yet). When something is missing, the call goes on without the canceller and the log says why. Every call logs one `evo_mic: call echo:` line with the microphone level before and after, over the time in which the car was heard (the driver's own voice in that time counts too). |
| `mic_gain_db` (`carplay.conf`, `0..20`) | `0` | "Car speakers" mode, calls only: raises your voice for the other side by this many dB, with peaks kept below -1 dBFS. For cars where the driver sounds distant. Every call logs one `evo_mic: call microphone:` line with the level of the speech before and after. |
| `controller_touch` (`carplay.conf`, `0`/`1`) | `1` | The touch surface on the iDrive controller, where there is one (#54): one finger scrolls lists, turns pages and moves maps, as on a touchscreen, and two fingers zoom maps. Taps do nothing, and neither does a hand that turns or presses the controller. `0` = the surface does nothing in CarPlay. |
| `wireless_firewall` / `wireless_firewall_ipv4` (`carplay.conf`) | `1` / `1` | alpha.9: scoped `ACCEPT` hole on the active Wi-Fi AP interface (`wlan0` native, `wlan1` hostapd) in chains `ENTRYCARPLAY_WIN/WOUT` while a wireless session runs (ip6tables policy is `DROP` with nothing accepted on `wlan0`; BMW's IPv4 `wlan0` rules do not cover our `32768..` ephemeral data ports). Removed on wireless teardown, daemon stop and by `carplayd --firewall-cleanup`. Only acts when `wireless=1`. |
| `bt_music_return` (`carplay.conf`) | `0` | With `audio_output=bluetooth` and wireless CarPlay (ignored with "Car speakers"): when the phone left Bluetooth range while its music was the car's source and nothing else was chosen since, asks the ConnectionMaster for route `0xC7` (the phone's Bluetooth music) 8 s after the phone is back, at most 3 times. Worked in one car. Also asks when CarPlay opens and the car has no source at all: 8 s after CarPlay's Bluetooth link opened and 3 s after the phone's music link is up, at most 3 times while the car refuses (only `0x84` and `0x85` in its connection table); the radio or any other source is left alone. |
| `bt_dial` (`carplay.conf`) | `1` | Wireless only: once a phone is connected to the car for calls or music, ask the ALPS stack to open the CarPlay SPP link to it (`BtApplDeviceConnectReq`, function 1), at most 5 times per connection. A phone that was connected before CarPlay started is found by reading the stack's calls table (`hfp`, read-only) and called after 3 s. With `0` the car only waits for the phone. Worked in two cars (software 202207190806 and 201801170829), always together with `bt_dial_takeover=1`. When the phone's Bluetooth drops during a wireless session (the driver walks away) and returns, CarPlay is started again over the new link. Seen in a car without this: the music stayed silent and the iPhone left the hotspot 47 s after it came back. |
| `bt_dial_takeover` (`carplay.conf`) | `1` | Only with `bt_dial=1`: drops BMW's own phone links (function 1, slots 0 and 1) right before each call, because the iPhone seems to give its one iAP2 link to BMW Apps first. My BMW and other BMW phone apps lose their link to the car meanwhile. |
| `ddp_lend_back` / `ddp_max_stopped_sec` (`carplay.conf`) | `0` / `180` | Optional: restart DDPServer once MFi is not needed and cap each stop window (Visit 10, unverified). |
| `usb_config_stable_ms` (`carplay.conf`, `0..5000`) | `750` | How long the target configuration must stay in sysfs after a switch before it counts as applied (revert detector). |
| `ddp_handoff` (`--ddp-handoff` / `carplay.conf`) | `false` | Never touches `DistributedDeviceProtocol.service` (`DDPServer`) unless explicitly enabled with `mfi_i2c`. On end (`ddp_restore=reboot_prompt`), records `ddp_needs_reboot` instead of restarting `DDPServer`. |
| `handoff_timeout_ms` | `30000` | Maximum wait during AP startup / AirPlay TCP handoff (`0` disables). |
| `wired_failure_retry_ms` | `2000` | Delay before restarting `UsbCarPlayBridge` waiting state after a wired failure (`0` disables auto-restart). |
| `iap2_tick_interval_ms` | `50` | `Reactor` timer cadence driving iAP2 link retransmission/ACKs. |
| `start_mdns_on_wireless` | `true` | Starts `MdnsAdvertiser` (`_airplay._tcp`) alongside wireless `WifiAp` startup. |

If no `iap2::AuthProvider` is injected (`setIap2AuthProvider(...)`), `CarPlayConnectivity` uses an internal `UnavailableAuthProvider` that logs an explicit Phase 5 diagnostic error on `0xAA00`/`0xAA02` requests instead of crashing or silently succeeding.

## State Machine (`ConnectivityState`)

Every transition between states is logged via `CARPLAY_LOG_INFO` (`[conn] state <old> -> <new> (mode=<none|wireless|wired>, <reason>)`) and emitted to `CarPlayConnectivityListener::onConnectivityStateChanged(...)`.

| State | `ActiveTransportMode` | Description |
| --- | --- | --- |
| `kConnStopped` | `kActiveNone` | Initial state and post-`stop()` state. All transports torn down. |
| `kConnWaiting` | `kActiveNone` | Enabled listeners active (BT SPP waiting / USB host scanning); idle for a phone. |
| `kConnWirelessIap2` | `kActiveWireless` | BT peer connected; iAP2 link sync, identification (`wirelessBluetooth`), and MFi auth running. |
| `kConnWirelessApStarting` | `kActiveWireless` | iAP2 identified & authenticated; `WifiAp` starting (native EVO AP preferred, `hostapd` fallback). Any `0x5702` request arriving mid-start is deferred and answered with `0x5703` once AP credentials are ready. |
| `kConnWirelessWaitingAirPlay` | `kActiveWireless` | `WifiAp` running, `0x5703`/`0x4301` ready, `MdnsAdvertiser` active; waiting for iPhone TCP connect + `SETUP /session` on `SessionServer`. Normal BT RFCOMM disconnect during handoff keeps AP and mDNS alive. |
| `kConnWiredConfiguring` | `kActiveWired` | Apple USB device detected and CarPlay mode switch / NCM configuration in progress. |
| `kConnWiredIap2` | `kActiveWired` | USB iAP2 bulk interface ready (`kConnWiredIap2` entered via `onIap2Ready`); `iap2::Session` (`wiredUsb`) running alongside NCM/TAP setup (`onNcmReady`). |
| `kConnWiredWaitingAirPlay` | `kActiveWired` | iAP2 identified & authenticated and `0x4300` handled with `0x4301` carrying the TAP IPv6 link-local address (scope `%ifindex` stripped); waiting for `SETUP /session` on `SessionServer`. |
| `kConnActiveSession` | `kActiveWireless` or `kActiveWired` | `SessionServer` reported an active CarPlay `SETUP /session`. |

## Single-Phone Concurrency & Failure Teardown Invariants

- **One active phone at a time:** While `active_mode_ != kActiveNone` (any state outside `kConnStopped`/`kConnWaiting`), incoming connections from the *other* transport are rejected immediately (`rejectedConcurrentAttempts()` incremented) without disturbing the active phone.
- **Wireless failure / disconnect:**
  - If BT disconnects before `kConnWirelessWaitingAirPlay` (or during iAP2/AP startup), `WifiAp` and `MdnsAdvertiser` are stopped, BT is disconnected, and state returns to `kConnWaiting`.
  - If BT disconnects *after* entering `kConnWirelessWaitingAirPlay` or `kConnActiveSession`, Wi-Fi AP, mDNS, and AirPlay remain active until AirPlay ends or `handoff_timeout_ms` expires.
  - On `stop()` or destruction, `AlpsBtTransport` runs `AlpsSppManager::stop()` so borrowed ALPS SPP slot 5 UUID and `0x6203` are restored whenever `AlpsSppManager` borrowed the slot (including after AP startup failure or mid-session daemon stop).
- **Wired failure / removal:**
  - On iAP2 error, bridge error, AirPlay session end, USB removal, or `stop()`, `UsbCarPlayBridge::stop()` closes the `TapIface` and releases/closes USB interfaces.
  - Wired `0x4301` strips `%<ifindex>` from IPv6 link-local addresses before sending `StartSessionConfig` (required by iOS over USB NCM).

## Vehicle Compatibility Gate, QoS & Coexistence Diagnostics ([VEHICLE_FACTS.md](VEHICLE_FACTS.md))

- **ALPS compatibility gate (`probeAlpsSppCompat`):**
  - When wireless CarPlay is enabled, `CarPlayConnectivity::startWirelessSubsystem()` runs `probeBtTransportCapability()` and `probeAlpsSppCompat(..., usb_mode=false)` before instantiating or starting `AlpsBtTransport`, and logs `formatAlpsCompatReport(...)`.
  - On unknown `libevo_btappl.so` builds (such as the `15024/480/36` variant) or failed `alps` / `uuid` / `spp` checks, it **never opens `/proc/<pid>/mem` or reads offsets of an unknown build**, logs the formatted report, and falls back to kernel `RfcommBtTransport` (if `AF_BLUETOOTH` + HCI is capable) or disables wireless cleanly while leaving wired USB / AirPlay running.
  - In wired-only mode (`enable_wired && !enable_wireless`), `probeAlpsSppCompat(..., usb_mode=true)` runs as an informational check (downgrading absent/unknown ALPS to `kCompatInfo` `"wireless only"`).
- **Per-transport socket QoS (`wifi_video_qos`):**
  - `SessionServer::setWifiVideoQos(...)` delegates to `MediaEngine::setWifiVideoQos(...)` and is updated per active transport by `CarPlayConnectivity`: enabled (`true`) when entering `kActiveWireless` (so accepted control TCP, event TCP, screen TCP, and audio data UDP sockets carry `IP_TOS` / `IPV6_TCLASS = 0x80`, WMM `AC_VI`, matching BMW's `libNmeCarPlay.so` `SocketSetQoS`) and disabled (`false`, `0`) for `kActiveWired` USB sessions and idle/waiting states.
- **Read-only BMW Apps BT-coex logging (`WifiLinkLog` + `readBmwAppsSlot`):**
  - `CarPlayConnectivity` owns a `WifiLinkLog` instance wired with a read-only `setAppsProbe` callback (`BtTransport::readBmwAppsSlot()` -> `AlpsSppManager::readBmwAppsSlot()` -> `readBmwAppsSlot()`, active only when ALPS snapshot probing is verified safe).
  - When wireless `WifiAp` starts and an AirPlay session enters `kConnActiveSession`, `WifiLinkLog` is enabled on the active AP interface (`wlan0` or fallback `wlan1`), attached to the accepted control socket, and ticked on the `Reactor` to emit `[wifi-link]` `nl80211`, `TCP_INFO`, and read-only ALPS slot `0` diagnostics without mutating state.

## Verification Status

Host simulation unit and end-to-end tests verify all state transitions, wire exchanges, ALPS compatibility gating, per-transport `wifi_video_qos` (`0x80` wireless vs `0` wired), read-only `WifiLinkLog` BMW Apps slot-0 probing, concurrency rejections, and failure/restore paths against fake BT/ALPS/WLAN/mDNS/USB/TAP/AuthProvider backends:
- [test_carplay_connectivity.cpp](../tests/test_carplay_connectivity.cpp) — safe defaults, disabled-transport no-op, missing `AuthProvider` error path, wireless handoff timeout cleanup, ALPS compatibility gate fallback to RFCOMM / wireless disable on unknown `15024/480/36` & failed `spp`/`alps` checks, wired-only informational compat logging.
- [test_carplay_e2e_sim.cpp](../tests/test_carplay_e2e_sim.cpp) — scripted wireless E2E (ALPS SPP slot 5 borrow -> iAP2 -> EVO AP -> mDNS -> TCP AirPlay `SETUP /session` -> teardown & ALPS slot 5 restore), scripted wired E2E (USB `detach_usbfs=false` -> NCM/TAP -> iAP2 -> `0x4301` IPv6 -> TCP AirPlay `SETUP /session` -> USB removal teardown), dynamic wireless (`0x80`) vs wired (`0`) `getSocketTrafficClass` E2E verification across control/event/screen/audio sockets + read-only `[wifi-link]` BMW Apps slot-0 logging, and failure injection (AP failure with ALPS restore, wireless/wired auth failures, mid-session BT/daemon stop, and concurrent-phone rejection).

Vehicle hardware execution on EntryNav2 / HU_EVO (`ALPS` D-Bus/memory, real `vmostd`/`wland`, real `libdns_sd.so.0`, real iPhone USB CDC-NCM) and Phase 5 MFi coprocessor `AuthProvider` remain untested on live sessions.

## Visit 1–3 Vehicle Observations (verified 2026-11-21 visit 1 / visit 2 / visit 3)

Read-only `car_visit.sh` (+ `--native --watch`), `carplayd --compat`, and Visit 3 live safe-mode deploy tests on the target 2017 F20 `HU_ENTRYNAV2` (`/etc/version` `202402191339`) confirmed:
- **ALPS BT:** `alps-spp` selected (`evo_hli_socket`), `libevo_btappl.so` layout valid, slot `0` (BMW Apps / `DDPServer` BT iAP2) connected, slot `1` does not carry iAP2 UUID, and spare slot `5` is idle and borrowable (`borrow_slot5`). **Visit 2 (`verified 2026-11-21 visit 2`):** `DDPServer` (`NmeIAP2Link` / `NmeIAPDBusEntryEvoAudio`) runs over ALPS **Slot 0**, so it does **not** collide with our Slot `5` borrow.
- **Wi-Fi, Firewall & mDNS:** `vmostd`, `wland`, `mdnsd`, `wlan0`, `wlan1`, `hostapd`, `libwpa_client.so.1`, and `libdns_sd.so.0` (4/4 symbols) are present; idle `wlan0`/`wlan1` are `DOWN` and `iw list` reports all 5 GHz channels disabled under regdomain `XA`. `mdnsd` has `0` connected client sockets; `CARPLAY.service` (`ExecStartPost`) opens `wlan0` CarPlay/AirPlay/mDNS ports via `iptables`.
- **Wired IPv6 firewall (`verified 2026-11-22 visit 7`):** `ip6tables` INPUT/FORWARD/OUTPUT policies are `DROP` with only `lo` accepted, so all CarPlay traffic on the wired TAP `carplay0` (NDP/MLD, mDNS, AirPlay TCP 7000 and the dynamic event/data/RTP/timing ports) is dropped. carplayd opens a scoped hole for the duration of a wired session: chains `ENTRYCARPLAY_IN` (`-i carplay0 -j ACCEPT`) / `ENTRYCARPLAY_OUT` (`-o carplay0 -j ACCEPT`) jumped to from INPUT/OUTPUT position 1 (`wired_firewall=1`, see [wired_firewall.hpp](../include/carplay/platform/wired_firewall.hpp) and [CAR_VISIT.md](CAR_VISIT.md) §16).
- **Wired USB & MFi / `DDPServer` (`verified 2026-11-21 visit 1–3`):** `/dev/bus/usb` (`rw_nodes=4`/`5`) and `/dev/net/tun` (`IFF_TAP ready`) are openable, and an attached iPhone (`05ac:12a8` on `3-1`) enumerates in `cfg=2/4` while `vmostAuxInUSB` reacts on plug (`*/USBC_*.txt`). **Visit 3 (`verified 2026-11-21 visit 3`):** MFi CP verified on `/dev/i2c-0` at **`addr=0x10`, `dev_ver=0x05`** (`@ok|mfi|...`); `DistributedDeviceProtocol.service` uses `KillMode=none` (ignores `systemctl stop` alone) and does **not** recover `/dev/i2c-0` or BT music after `SIGTERM` + `systemctl start` until `systemctl reboot`. Therefore opt-in **`ddp_handoff=1`** performs `systemctl stop` + verified `SIGTERM` (`.../MediaPlayer/bin/DDPServer`) + `<= 5 s` `/dev/i2c-0` empty-holder gate before opening I2C, and records `ddp_needs_reboot` (`ddp_restore=reboot_prompt`) on session end instead of restarting `DDPServer`. `detach_kernel_driver` and `detach_usbfs_driver` both default to `false`, while `auto_request_carplay_switch=true` handles `0xc0/0x52` switching cleanly without spurious error.
- **Safe-Mode Daemon, Compositor, vMOST & HMI (`verified 2026-11-21 visit 2 / visit 3`):** `EntryCarPlay` (`32753`) loads cleanly after `systemctl reboot` (note: normal ignition off/on does **not** reload plugins), coexists with `EntryAad` (`32752`), spawns `/opt/carplay/carplayd`, initializes `800x480` video surface `0x7ec00001` on layer `0x80000000` with `/etc/wayland/compositor.conf` (`genivi-flip-renderorder = 1` confirmed; `omapdrm` dma-buf works alongside `CARPLAY` `authenticated_uid=1081`), locks `older CCS (E5.01, C10/C20)`, and shuts down cleanly via `STOP` (exit `0`, 3 s relaunch). Safe-mode run confirmed `conn: wireless and wired transports both disabled by config` as designed; Visit 4 tests `wired=1` + `mfi_i2c=/dev/i2c-0:0x10` + `ddp_handoff=1`.

## Wireless readiness audit (alpha.9, 2026-11-23)

Audit of the wireless path (`alps_spp`, `bt_transport`, `wifi_ap`/`evo_wlan`/`evo_ap`, `mdns_advertiser`, `carplay_connectivity`, `carplay_daemon`, `wired_firewall`, `mfi_i2c`) against `AA-EntryNav/platform` and DiPlay. Fixed in alpha.9:

| Finding | Severity | Fix |
| --- | --- | --- |
| `WifiAp`'s default `EvoWlanController` opened a **second libvmostclient session inside carplayd**. libvmostclient keeps one connection and one message callback per process, and EvoKnob already owns it: the hotspot request would replace the knob's callback, and its `disconnect()`/`dlclose()` would tear the iDrive controller's connection down. AA-EntryNav only switches the hotspot from a separate process (`evo-trial`). | Blocker | `SubprocessWlanController` (default for `WifiAp`) runs every `SelectWLANState3` request in `carplayd --wlan-ap on|off <wait_ms>` via `runCommand()` (no shell, hard timeout) and posts the parsed `wlan-ap-result ...` line back to the Reactor. `EvoWlanController` stays for host tests. |
| `ip6tables` policy `DROP` with nothing accepted on `wlan0` (Visit 7); BMW `CARPLAY.service` only opens fixed IPv4 ports + `49152:65535` on `wlan0`, while our AirPlay event/screen/audio/timing ports are kernel ephemeral (`32768..`). | Blocker | Wireless hole `ENTRYCARPLAY_WIN/WOUT` (`-i/-o <AP iface> -j ACCEPT`, IPv6 + IPv4) opened when the AP starts, closed on wireless teardown / stop / `--firewall-cleanup`. |
| `vmostctl`/`libvmostclient.so.1` live in `/usr/local/lib`, not on the default loader path (Visit 1, `rc=127`). We never exec `vmostctl`; the service and HMI launcher export `LD_LIBRARY_PATH`. | Robustness | `VmostClient::load()` falls back to `/usr/local/lib/libvmostclient.so.1` when the soname is not found. |
| hostapd fallback backend defaulted to 5 GHz channel 36, but regdomain `XA` disables every 5 GHz channel (Visit 1 `iw list`). | Robustness | Default channel 6 (2.4 GHz). The car-native backend keeps wland's channel; `0x5703`/`0x4301` report the channel read from the running AP. |
| `ddp_handoff=1` + `wireless=1` silently stops DDPServer (BT audio lost, ResetMgr reset after ~5.5–6.5 min, Visit 10). | Logging | Warning at start; with `ddp_handoff=0` the log states that DDPServer is left running and the MFi bus is shared (Visit 10: probe ok, 0 resets in 16 min). |

Checked and unchanged: `0x5701`/`0x5702`→`0x5703`/`0x4300`→`0x4301` ordering (deferred until the AP is up, covered by `test_carplay_e2e_sim`), AP IP discovery for `0x4301` (interface addresses, else EUI-64 link-local from the BSSID), ALPS slot 5 borrow/restore, MFi I2C NACK/busy retries on the shared bus (`mfi_i2c.cpp`), mDNS `_airplay._tcp` via `libdns_sd.so.0`.

## Wired coexistence with DDPServer (alpha.10, 2026-11-24)

The car has no Wi-Fi antenna (Visit 11), so wired USB CarPlay is the target. Until alpha.9 it needed `ddp_handoff=1`. That stops DDPServer, which loses BMW Bluetooth audio until a reboot and triggers a ResetMgr reboot after ~5.5 min (`ddp_stopped_total_s` 324–343).

With DDPServer running (Visit 10 Test A/A2), the phone in CarPlay mode was opened and claimed by DDPServer (usbfs on interface 2) within ~1 s of every mode switch. With `detach_usbfs_driver=0` that blocked us. With `detach_usbfs_driver=1` the phone left the bus 175–250 ms after `SET_CONFIGURATION(6)` on 8/8 attempts.

alpha.10 takes the device away from DDPServer before DDPServer can open it (`usb_own_isolate`, see the table above and [UDEV_USBCFG_HOLD.md](UDEV_USBCFG_HOLD.md) §8). Wired CarPlay then needs neither a detach nor a DDPServer stop.

Recommended Visit 12 wired configuration: `wired=1`, `mfi_i2c=/dev/i2c-0:0x10`, `ddp_handoff=0`, `detach_usbfs_driver=0`, `usb_own_isolate=1`, `audio_output=bluetooth`.

| Risk | Mitigation / evidence |
| --- | --- |
| MFi coprocessor shared with DDPServer (`/dev/i2c-0`, DDPServer's BT iAP2 on ALPS slot 0) | Visit 10: probe OK with DDPServer alive. Non-blocking 20 ms NACK retry for up to 2 s per register transaction. alpha.10 counts and logs EREMOTEIO (121) retries per operation (`mfi-i2c: … NACK/busy retries`). |
| DDPServer's reaction to an Apple node it cannot open (`EACCES`) | Unknown (no binary offline). Visit 12 watches the DDPServer pid, `/tmp/Mediaplayer/*_DDPS_*` / `*_USBC_*` traces and the CoreDump slots for ≥ 20 min. |
| BMW USB/iPod source after CarPlay | `usb_own_return=reset` restores the BMW node permissions and resets the phone once. Otherwise replug. |
| carplayd crash while the flag exists | `/run` is tmpfs. The next carplayd start removes the stale flag; the systemd unit's `ExecStopPost` removes it. The HMI plugin (byte-identical since alpha.6) does not know this flag. |

## Wired USB link drop-off recovery (alpha.11, 2026-11-24)

Visit 12 showed physical-layer drop-offs of the iPhone: `NCM Bulk IN URB status=-71`, then `USB disconnect`, then `device not accepting address … error -71`. They also appeared before carplayd ran, with no port reset and no OTG role switch.

The 1 s → 30 s / 8-attempt backoff treated them like protocol failures. After the 570 s drop it kept CarPlay down for about 113 s while the phone re-enumerated many times.

| Failure class | Examples | Retry | Give-up |
| --- | --- | --- | --- |
| Bus-level drop-off (`CarPlayConnectivity::isWiredBusDropReason`) | `consecutive USB URB errors exceeded threshold`, `USB SET_CONFIGURATION(6) lost: the iPhone left the bus`, `USB bridge disconnected before session ready` | 1 s, 2 s, 4 s, then 5 s (`wired_bus_drop_retry_ms` / `_max_ms`), plus fast re-attach | never (does not use the 8 attempts) |
| `USB device removed` during a session | unplug, drop-off of an active session | the bridge keeps waiting for the next arrival (immediate) | never |
| Protocol / configuration failure | `failed to submit initial USBMUX Bulk IN URBs`, `not applied by the kernel`, `no CarPlay iAP2 or CDC-NCM interfaces`, iAP2 failures | 1 s → 30 s backoff, plus fast re-attach | after `wired_failure_max_attempts` (8) |
| Short AirPlay sessions that end on their own | 5 sessions < 10 s in a row | — | `wired_max_short_sessions` |

The fast re-attach only reads sysfs attributes. It never opens `/dev/bus/usb` nodes, so it does not compete with DDPServer or the USB ownership isolation. It runs only while a retry timer is pending, at most one restart per `wired_fast_reattach_min_interval_ms` (1 s), and it is off in host tests that inject a fake USB host.
