# Wired CarPlay over USBMUX v2, Apple Lockdown & `com.apple.carkit.service`

This document specifies the wired USB CarPlay protocol stack implemented in `EntryNav2-CarPlay` for modern iOS devices (iOS 17+), compares it with the GPL-3.0 reference implementation (`DiPlay`), and records remaining hardware verification risks.

---

## 1. Background & Visit-4 Evidence

On older iOS USB configurations, iAP2 ran over a dedicated vendor bulk interface (`ff/f0`). During Visit 4 (`05ac:12a8`), after issuing the Apple vendor mode switch (`0xc0/0x52`, `wValue=0x0002`, `wIndex=0x0002`), the re-enumerated iPhone presented **Configuration 6** (`bNumInterfaces=7`):

| Interface | Class/Sub/Proto | Function | Endpoints |
|---|---|---|---|
| `0` | `06/01/01` | PTP / Still Image | `0x81`, `0x02`, `0x83` |
| `1` | `ff/fe/02` | **USBMUX** | Bulk OUT `0x04` (512), Bulk IN `0x85` (512) |
| `2` | `ff/fd/01` | Apple Ethernet | alt 0: none; alt 1 and alt 2: Bulk IN `0x86`, OUT `0x05` |
| `3` + `4` | `02/0d/00` + `0a/00/01` alt `1` | CDC-NCM #1 (used, like DiPlay) | Int `0x87` (16 B), Bulk IN `0x88`, OUT `0x06`; `iMACAddress` #`0x12` |
| `5` + `6` | `02/0d/00` + `0a/00/01` alt `1` | CDC-NCM #2 | no interrupt endpoint, Bulk IN `0x89`, OUT `0x07`; `iMACAddress` #`0x15` |

*(Corrected after Visit 8 from the raw Visit 4 descriptor dump; both NCM functions report `bmNetworkCapabilities=0x3b` and `wMaxSegmentSize=16014`.)*

There is **no** `ff/f0` bulk iAP2 interface in Configuration 6. Previously, `UsbCarPlayBridge` emitted `onNcmReady()` without `onIap2Ready()`, and `CarPlayConnectivity::handleUsbNcmReady()` discarded `onNcmReady()` because `active_mode_ != kActiveWired`. Consequently, iAP2 identification, MFi authentication, and CarPlay start (`0x4301`) never ran.

On modern iOS, wired CarPlay tunnels the raw iAP2 link stream through Apple's Lockdown service `com.apple.carkit.service` inside a USBMUX v2 connection over Interface `1` (`ff/fe/02`).

---

## 2. End-to-End Wired Sequence

1. **USB Enumeration & Mode Switch (`UsbHost` + `UsbCarPlayBridge`)**
   - Unswitched iPhone enumerates without NCM/CarPlay config -> send `0xc0/0x52`, wait for re-enumeration.
   - Re-enumerated iPhone exposes Config 6 -> detach kernel drivers (`USBDEVFS_DISCONNECT`), select `bConfigurationValue=6`, claim USBMUX (`ff/fe/02`, EP `0x04`/`0x85`) and CDC-NCM (`tap0` / `carplay0`).
   - Do **not** declare the bridge ready yet; stay in `kBridgeConfiguring` until `com.apple.carkit.service` opens, so `onIap2Ready()` always precedes `onNcmReady()`.

2. **USBMUX v2 Handshake & TCP-like Multiplexing (`include/carplay/usbmux.hpp`, `src/core/usbmux.cpp`)**
   - Send `VERSION` request (protocol `0`, 20 bytes big-endian): `[len=20, proto=0, word8=2, seq=0, ack=0, payload=0]`.
   - Accept device `VERSION` reply (`proto=0, len=20, word8=2`; may include an optional 4-byte trailer on iOS 26/27; `UsbmuxFrameBuffer` resyncs when followed by `0xfaceface` reply or `VERSION`). Discard up to 32 stale pre-existing `TCP (6)` frames from a previous host session.
   - Transmit `SETUP (2)` (`word8=0xfeedface`, payload `[0x07]`), transitioning mux state to `kMuxReady`.
   - Handle `DIAGNOSTIC (1)` informational messages.
   - Maintain per-port TCP-like connections (`protocol = 6`, 20-byte pseudo-TCP header: `srcPort`, `dstPort`, `seq`, `ack`, `flags`, `window=512`, `checksum=0`, `urgent=0`):
     - `SYN` -> `SYN|ACK` -> `ACK` 3-way handshake tracking sequence numbers cleanly across split/coalesced USB Bulk IN/OUT URBs (`16 KiB` max TX payload per mux frame).

3. **Lockdown Pairing & Session Setup (`port 62078`)**
   - Connect USBMUX TCP to port `62078` (`lockdownd`).
   - Framing: `[uint32 BE length][UTF-8 XML plist]` (decoder also falls back to `bplist00` via `carplay::bplist::decode`, bounded to `1 MiB` default / `4 MiB` max and `64` nesting depth).
   - Step 3a: `QueryType` (`ProtocolVersion="2"`, `Label`).
   - Step 3b: `GetValue("UniqueDeviceID")` -> look up persisted pairing record in `<data_dir>/lockdown_pairings.bin`.
   - Step 3c (if no record found, or `StartSession` fails with `InvalidPairRecord` / `InvalidHostID` / `MissingPairRecord`):
     1. `SetValue(Domain="com.apple.mobile.lockdown", Key="UntrustedHostBUID", Value=SystemBUID)` (best-effort).
     2. `GetValue("DevicePublicKey")` -> validate `-----BEGIN RSA PUBLIC KEY-----` PKCS#1 PEM.
     3. `GetValue("WiFiAddress")` -> MAC string (best-effort, `"00:00:00:00:00:00"` fallback).
     4. Generate RSA-2048 Host and Root keypairs + self-signed X.509 v3 DER certificates (`RootCA` + `Host` + iPhone `DeviceCertificate` signed by Root CA). If head-unit RTC is before `2024-01-01T00:00:00Z`, `notBefore` clamps to `1704067200` (`10`-year validity).
     5. Send `Pair` (`ProtocolVersion="2"`, `PairingOptions={"ExtendedPairingErrors": true}`).
     6. If `Error == "PairingDialogResponsePending"`: assert Trust prompt (`onTrustPromptChanged(true)`, daemon state `"trust_iphone"` -> HMI `"Apple CarPlay: Trust iPhone"` / `"Tap Trust on your iPhone"`), close TCP, retry `connect(62078) -> QueryType -> Pair` every `1 s` up to `60 s` while pausing `CarPlayConnectivity`'s `30 s` `handoff_timeout_ms`.
     7. Fail immediately on `UserDeniedPairing` or `PasswordProtected`.
     8. Persist complete record (including optional `EscrowBag`) atomically (`0600`) to `lockdown_pairings.bin`.
   - Step 3d: `StartSession` (`HostID`, `SystemBUID`, `ProtocolVersion="2"`).
   - Step 3e: If `EnableSessionSSL == true`, upgrade Lockdown TCP port to client TLS (`TLSv1.2`) using `RootCertificate` and `RootPrivateKey` via in-memory OpenSSL `BIO_s_mem`.

4. **CarKit Service Launch (`com.apple.carkit.service`)**
   - Over the authenticated (TLS) Lockdown session, send `StartService(Service="com.apple.carkit.service", Label)`.
   - Extract `Port` and `EnableServiceSSL` from the reply.
   - **Keep the Lockdown TCP/TLS session open** while `carkit` runs (closing Lockdown tears down started services on iOS).
   - Connect a second USBMUX TCP stream to `Port`, upgrading to TLS (`RootCertificate` / `RootPrivateKey`) if `EnableServiceSSL == true`.
   - Once ready, `UsbCarPlayBridge` transitions to `kBridgeActive` (or `kBridgeIap2Only` if NCM absent), submits NCM Bulk IN URBs, emits `onIap2Ready()`, and then emits `onNcmReady()`.
   - From this point on, `iap2::Session` runs identically over `carkit` (`0xff 0x55 ...` / `0xff 0x5a ...`), completing MFi auth, Identification, `0x4300`/`0x4301` CarPlay start, and AirPlay over `carplay0`.

---

## 3. Wire Layouts

### USBMUX v2 Multiplexer Header (16 bytes, Big-Endian)

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        protocol (u32 BE)                      |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         length (u32 BE)                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                    magic / word8 (u32 BE)                     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|        sequence (u16 BE)      |          ack (u16 BE)         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        payload (length - 16) ...              |
```

- `protocol`: `0` (`VERSION`), `1` (`DIAGNOSTIC`), `2` (`SETUP`), `6` (`TCP`).
- `VERSION`: `word8 = 2` (`kUsbmuxVersion`), `4`-byte zero payload (`len = 20`).
- `SETUP`: `word8 = 0xfeedface`, `1`-byte payload `0x07`.
- `word8`: `0xfeedface` (host TX) / `0xfaceface` (device RX) when `protocol == 6`, and `0xfaceface` on device `DIAGNOSTIC (1)` (`payload[0] == 4` text subtype).

### USBMUX v2 TCP Header (20 bytes inside `protocol = 6` payload, Big-Endian)

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|         srcPort (u16)         |         dstPort (u16)         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                            seq (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                            ack (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  off<<4 | rsv |     flags     |          window (u16)         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|         checksum (0)          |        urgentPtr (0)          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- Data offset nibble fixed at `5` (`header[12] = 0x50`), window fixed at `512`.

---

## 4. Comparison with DiPlay (`DiPlay-main`) & Intentional Differences

| Aspect | DiPlay Reference (Android / Kotlin) | `EntryNav2-CarPlay` (Embedded Linux / C++11) |
|---|---|---|
| Threading & I/O | Blocking socket/bulk threads & `PipedInputStream`/coros | Single-threaded non-blocking `Reactor` + sans-I/O state machines (`UsbmuxHost`, `LockdownFrameFramer`, `WiredUsbmuxSession`) |
| TLS & X.509 | BouncyCastle + Java `SSLEngine` | Zero-dependency DER/PEM builder (`src/core/lockdown_crypto.cpp`) + `dlopen()` `OpenSSL` (`libcrypto.so.1.0.0`/`libssl.so.1.0.0` on HU, `1.1`/`3.x` on host) with `BIO_s_mem` |
| Link-time dependencies | Bundled BouncyCastle JAR | **No** `DT_NEEDED` on `libssl`/`libcrypto` (keeps CI wheezy container & sysroot checks clean without extra packages) |
| Persistence | JSON in Android app files dir | Binary `CPLD` store (`/var/local/data/CarPlay/lockdown_pairings.bin`, atomic `0600` write, SHA-512 prefix checksum, max 16 records) |
| Time handling | Android RTC wall clock | Clamps X.509 `notBefore` to `>= 2024-01-01` (`kMinimumCertNotBeforeEpochSec`) if HU RTC is uninitialized; Reactor timers for all timeouts |
| NCM/iAP2 ordering | Separate coroutines | Explicit barrier in `UsbCarPlayBridge`: defers `onIap2Ready()` & `onNcmReady()` until `carkit` is open, preventing premature `onNcmReady()` drop |

---

## 5. Gaps & Visit-5 Verification Risks

- **Untested on physical iPhone hardware yet:** All USBMUX v2, Lockdown, and OpenSSL TLS tests so far use synthetic fixtures and loopback OpenSSL memory-BIO servers. Real iOS `lockdownd` edge cases still need Visit-5 log confirmation:
  1. `OpenSSL 1.0.1u` TLS handshake cipher negotiation and client-cert presentation (`HostCertificate` signed by `RootCertificate`) against real iOS `lockdownd`.
  2. Whether `StartService("com.apple.carkit.service")` sets `EnableServiceSSL=true` or `false` on the target iOS version.
  3. Real iPhone behavior during `PairingDialogResponsePending` ("Trust This Computer") and whether a locked iPhone reports `PasswordProtected` before or after Trust.
  4. Behavior if head-unit system time (`std::time(NULL)`) is way in the past (`2000`/`1970`) vs `2024-01-01` floor on X.509 cert validity checked by iOS.
  5. Exact timing between `onCarkitReady()` -> `0x4301` CarPlay start -> IPv6/AirPlay setup over `carplay0`.
