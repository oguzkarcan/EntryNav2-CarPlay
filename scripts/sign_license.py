#!/usr/bin/env python3
"""EntryNav2-CarPlay per-vehicle Ed25519 license v2 & binary integrity signer/verifier (stdlib only).

Examples:
    # Compute canonical HWID from raw eMMC CID and eth0 MAC:
    python3 scripts/sign_license.py --calc-hwid --mmc <cid_hex> --eth 00:0a:08:f5:15:99

    # Sign a per-vehicle license.lic (v2, with dealer_id watermark):
    python3 scripts/sign_license.py \
        --sign-key ~/.config/entrynav2-carplay-keys/license-ed25519.key \
        --hwid <64-hex-hwid> \
        --license-id LIC-2026-0001 \
        --dealer-id DLR-ANKARA-01 \
        --features all \
        --out license.lic

    # Verify a license.lic against public key & HWID:
    python3 scripts/sign_license.py \
        --verify license.lic \
        --pub-key ~/.config/entrynav2-carplay-keys/license-ed25519.pub \
        --hwid <64-hex-hwid>

    # Sign mutual binary integrity manifest (integrity.sig) with offline release key:
    python3 scripts/sign_license.py \
        --sign-integrity \
        --sign-key ~/.config/entrynav2-carplay-keys/release-ed25519.key \
        --version 0.1.0-beta.1 \
        --daemon build/arm-release/carplayd \
        --plugin build/arm-release/libEntryCarPlay.so \
        --out build/arm-release/install-root/opt/carplay/integrity.sig

    # Verify integrity.sig against binaries:
    python3 scripts/sign_license.py \
        --verify-integrity build/arm-release/install-root/opt/carplay/integrity.sig \
        --pub-key ~/.config/entrynav2-carplay-keys/release-ed25519.pub \
        --daemon build/arm-release/carplayd \
        --plugin build/arm-release/libEntryCarPlay.so
"""

import argparse
import datetime
import hashlib
import re
import sys
from pathlib import Path

from package_release import _B, _L, _P, _ed_add, _ed_encode_point, _ed_scalarmult, _ed_xrecover, ed25519_pubkey, ed25519_sign

LICENSE_HEADER = "entrynav2-carplay license 2"
INTEGRITY_HEADER = "entrynav2-carplay integrity 1"


def _ed_decode_point(enc):
    if len(enc) != 32:
        return None
    bits = int.from_bytes(enc, "little")
    y = bits & ((1 << 255) - 1)
    sign = (bits >> 255) & 1
    if y >= _P:
        return None
    x = _ed_xrecover(y)
    d_const = (-121665 * pow(121666, _P - 2, _P)) % _P
    if (x * x - ((y * y - 1) * pow(d_const * y * y + 1, _P - 2, _P))) % _P != 0:
        return None
    if (x & 1) != sign:
        if x == 0:
            return None
        x = _P - x
    return (x, y, 1, (x * y) % _P)


def ed25519_verify(pubkey32, message, sig64):
    if len(pubkey32) != 32 or len(sig64) != 64:
        return False
    a_pt = _ed_decode_point(pubkey32)
    r_pt = _ed_decode_point(sig64[:32])
    if a_pt is None or r_pt is None:
        return False
    s = int.from_bytes(sig64[32:], "little")
    if s >= _L:
        return False
    k = int.from_bytes(hashlib.sha512(sig64[:32] + pubkey32 + message).digest(), "little") % _L
    lhs = _ed_encode_point(_ed_scalarmult(_B, s))
    rhs = _ed_encode_point(_ed_add(r_pt, _ed_scalarmult(a_pt, k)))
    return lhs == rhs


def normalize_mmc(raw):
    s = raw.strip().lower()
    if s.startswith("0x"):
        s = s[2:]
    if not re.fullmatch(r"[0-9a-f]{4,64}", s) or set(s) == {"0"}:
        raise ValueError("invalid eMMC CID/serial: {}".format(raw))
    return s


def normalize_mac(raw):
    s = raw.strip().lower().replace("-", ":")
    if not re.fullmatch(r"([0-9a-f]{2}:){5}[0-9a-f]{2}", s):
        raise ValueError("invalid MAC address: {}".format(raw))
    if s in ("00:00:00:00:00:00", "ff:ff:ff:ff:ff:ff"):
        raise ValueError("rejected placeholder MAC address: {}".format(raw))
    return s


def compute_hwid(mmc_raw, eth_raw):
    mmc = normalize_mmc(mmc_raw)
    eth = normalize_mac(eth_raw)
    canonical = "entrynav2-carplay-hwid-v1\nmmc={}\neth={}\n".format(mmc, eth).encode("utf-8")
    hwid = hashlib.sha256(canonical).hexdigest()
    short = "-".join(hwid[:16].upper()[i:i + 4] for i in range(0, 16, 4))
    return hwid, short


def build_license_text(seed32, hwid_hex, license_id, dealer_id, issued, features):
    hwid = hwid_hex.strip().lower()
    if not re.fullmatch(r"[0-9a-f]{64}", hwid):
        raise ValueError("hwid must be 64 lowercase hex chars")
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", license_id):
        raise ValueError("invalid license_id")
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", dealer_id):
        raise ValueError("invalid dealer_id")
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,32}", issued):
        raise ValueError("invalid issued date")
    if not re.fullmatch(r"[A-Za-z0-9._,-]{1,64}", features):
        raise ValueError("invalid features")

    payload = (
        "{}\n"
        "hwid {}\n"
        "license_id {}\n"
        "dealer_id {}\n"
        "issued {}\n"
        "features {}\n"
    ).format(LICENSE_HEADER, hwid, license_id, dealer_id, issued, features)
    sig = ed25519_sign(seed32, payload.encode("utf-8"))
    return payload + "sig {}\n".format(sig.hex())


def build_integrity_text(seed32, version, daemon_path, plugin_path):
    ver = version.strip()
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", ver):
        raise ValueError("invalid version")
    daemon_sha = hashlib.sha256(Path(daemon_path).read_bytes()).hexdigest()
    plugin_sha = hashlib.sha256(Path(plugin_path).read_bytes()).hexdigest()
    payload = (
        "{}\n"
        "version {}\n"
        "daemon_sha256 {}\n"
        "plugin_sha256 {}\n"
    ).format(INTEGRITY_HEADER, ver, daemon_sha, plugin_sha)
    sig = ed25519_sign(seed32, payload.encode("utf-8"))
    return payload + "sig {}\n".format(sig.hex()), daemon_sha, plugin_sha


def main(argv=None):
    ap = argparse.ArgumentParser(description="Sign or verify EntryNav2-CarPlay licenses & integrity manifests")
    ap.add_argument("--calc-hwid", action="store_true", help="Compute canonical HWID from --mmc and --eth")
    ap.add_argument("--mmc", help="eMMC CID or serial hex")
    ap.add_argument("--eth", help="eth0 MAC address (xx:xx:xx:xx:xx:xx)")
    ap.add_argument("--sign-key", type=Path, help="Path to 32-byte Ed25519 seed hex file")
    ap.add_argument("--pub-key", type=Path, help="Path to 32-byte Ed25519 public key hex file")
    ap.add_argument("--hwid", help="64-char hex HWID of target head unit")
    ap.add_argument("--license-id", default="LIC-0001", help="Unique license identifier")
    ap.add_argument("--dealer-id", default="DLR-0001", help="Dealer watermark identifier")
    ap.add_argument("--issued", default=datetime.date.today().isoformat(), help="Issue date (YYYY-MM-DD)")
    ap.add_argument("--features", default="all", help="Feature set (all | wired | wireless | wired,wireless)")
    ap.add_argument("--out", type=Path, help="Output file path")
    ap.add_argument("--verify", type=Path, help="Verify an existing license.lic file")
    ap.add_argument("--sign-integrity", action="store_true", help="Sign binary integrity.sig manifest")
    ap.add_argument("--verify-integrity", type=Path, help="Verify an existing integrity.sig manifest")
    ap.add_argument("--version", help="Release SemVer (default: VERSION file)")
    ap.add_argument("--daemon", type=Path, help="Path to carplayd binary")
    ap.add_argument("--plugin", type=Path, help="Path to libEntryCarPlay.so binary")
    args = ap.parse_args(argv)

    if args.calc_hwid:
        if not args.mmc or not args.eth:
            ap.error("--calc-hwid requires --mmc and --eth")
        hwid, short = compute_hwid(args.mmc, args.eth)
        print("HWID={}".format(hwid))
        print("SHORT={}".format(short))
        return 0

    if args.sign_integrity:
        if not args.sign_key or not args.daemon or not args.plugin:
            ap.error("--sign-integrity requires --sign-key, --daemon, and --plugin")
        version = args.version or (Path(__file__).resolve().parent.parent / "VERSION").read_text(encoding="utf-8").strip()
        seed = bytes.fromhex(args.sign_key.read_text(encoding="utf-8").strip())
        if len(seed) != 32:
            raise SystemExit("FAIL: sign-key must be 32 bytes (64 hex chars)")
        text, dsha, psha = build_integrity_text(seed, version, args.daemon, args.plugin)
        if args.out:
            args.out.parent.mkdir(parents=True, exist_ok=True)
            args.out.write_text(text, encoding="utf-8")
            print("Wrote {} (version={}, daemon={}..., plugin={}...)".format(
                args.out, version, dsha[:12], psha[:12]))
        else:
            sys.stdout.write(text)
        return 0

    if args.verify_integrity:
        if not args.pub_key or not args.daemon or not args.plugin:
            ap.error("--verify-integrity requires --pub-key, --daemon, and --plugin")
        pub = bytes.fromhex(args.pub_key.read_text(encoding="utf-8").strip())
        lines = [ln.rstrip("\r") for ln in args.verify_integrity.read_text(encoding="utf-8").splitlines() if ln.strip()]
        if len(lines) != 5 or lines[0] != INTEGRITY_HEADER or not lines[4].startswith("sig "):
            print("FAIL: malformed integrity manifest", file=sys.stderr)
            return 1
        payload = ("\n".join(lines[:4]) + "\n").encode("utf-8")
        sig = bytes.fromhex(lines[4][4:])
        if not ed25519_verify(pub, payload, sig):
            print("FAIL: invalid integrity Ed25519 signature", file=sys.stderr)
            return 1
        dsha = hashlib.sha256(args.daemon.read_bytes()).hexdigest()
        psha = hashlib.sha256(args.plugin.read_bytes()).hexdigest()
        if lines[2] != "daemon_sha256 {}".format(dsha):
            print("FAIL: daemon SHA-256 mismatch", file=sys.stderr)
            return 1
        if lines[3] != "plugin_sha256 {}".format(psha):
            print("FAIL: plugin SHA-256 mismatch", file=sys.stderr)
            return 1
        print("OK: valid integrity manifest ({}, daemon={}..., plugin={}...)".format(
            lines[1], dsha[:12], psha[:12]))
        return 0

    if args.verify:
        if not args.pub_key or not args.hwid:
            ap.error("--verify requires --pub-key and --hwid")
        pub = bytes.fromhex(args.pub_key.read_text(encoding="utf-8").strip())
        lines = [ln.rstrip("\r") for ln in args.verify.read_text(encoding="utf-8").splitlines() if ln.strip()]
        if len(lines) != 7 or lines[0] != LICENSE_HEADER or not lines[6].startswith("sig "):
            print("FAIL: malformed license file", file=sys.stderr)
            return 1
        payload = ("\n".join(lines[:6]) + "\n").encode("utf-8")
        sig = bytes.fromhex(lines[6][4:])
        if not ed25519_verify(pub, payload, sig):
            print("FAIL: invalid Ed25519 signature", file=sys.stderr)
            return 1
        if lines[1] != "hwid {}".format(args.hwid.strip().lower()):
            print("FAIL: HWID mismatch", file=sys.stderr)
            return 1
        print("OK: valid license ({}, {}, {}, {})".format(lines[2], lines[3], lines[4], lines[5]))
        return 0

    if not args.sign_key or not args.hwid:
        ap.error("--sign-key and --hwid are required to issue a license")
    seed = bytes.fromhex(args.sign_key.read_text(encoding="utf-8").strip())
    if len(seed) != 32:
        raise SystemExit("FAIL: sign-key must be 32 bytes (64 hex chars)")

    text = build_license_text(seed, args.hwid, args.license_id, args.dealer_id, args.issued, args.features)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding="utf-8")
        print("Wrote {} (pubkey={}, license_id={}, dealer_id={}, hwid={}...)".format(
            args.out, ed25519_pubkey(seed).hex()[:16], args.license_id, args.dealer_id, args.hwid[:16]))
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
