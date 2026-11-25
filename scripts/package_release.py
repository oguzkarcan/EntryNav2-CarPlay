#!/usr/bin/env python3
# EntryNav2-CarPlay signed USB update release packager (pure Python 3 stdlib, RFC 8032 Ed25519).
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a deterministic USTAR release archive for USB updates (`entrynav2-carplay-<version>.tar`).

Examples:
    # Generate a new 32-byte Ed25519 seed (private key) + 32-byte public key hex:
    python3 scripts/package_release.py --gen-key /path/outside/repo/update-seed.hex

    # Package & sign a staged ARMv7 install-root:
    python3 scripts/package_release.py --version 0.1.0-alpha.13 \
        --stage build/arm-stage/install-root --sign-key /path/outside/repo/update-seed.hex \
        --out dist/entrynav2-carplay-0.1.0-alpha.13.tar

    # Package unsigned (for SSH-only testing):
    python3 scripts/package_release.py --version 0.1.0-alpha.13 \
        --stage build/arm-stage/install-root --unsigned \
        --out dist/entrynav2-carplay-0.1.0-alpha.13.tar
"""

import argparse
import hashlib
import io
import os
import secrets
import sys
import tarfile
from pathlib import Path

# ---- Minimal RFC 8032 Ed25519 (stdlib-only, zero external dependencies) ----
_P = (1 << 255) - 19
_L = (1 << 252) + 27742317777372353535851937790883648493
_D = (-121665 * pow(121666, _P - 2, _P)) % _P
_I = pow(2, (_P - 1) // 4, _P)


def _ed_xrecover(y):
    xx = (y * y - 1) * pow(_D * y * y + 1, _P - 2, _P)
    x = pow(xx, (_P + 3) // 8, _P)
    if (x * x - xx) % _P != 0:
        x = (x * _I) % _P
    if x % 2 != 0:
        x = _P - x
    return x


_BY = (4 * pow(5, _P - 2, _P)) % _P
_BX = _ed_xrecover(_BY)
_B = (_BX % _P, _BY % _P, 1, (_BX * _BY) % _P)


def _ed_add(p1, p2):
    x1, y1, z1, t1 = p1
    x2, y2, z2, t2 = p2
    a = ((y1 - x1) * (y2 - x2)) % _P
    b = ((y1 + x1) * (y2 + x2)) % _P
    c = (2 * _D * t1 * t2) % _P
    d = (2 * z1 * z2) % _P
    e = (b - a) % _P
    f = (d - c) % _P
    g = (d + c) % _P
    h = (b + a) % _P
    return ((e * f) % _P, (g * h) % _P, (f * g) % _P, (e * h) % _P)


def _ed_scalarmult(pt, e):
    res = (0, 1, 1, 0)
    cur = pt
    while e > 0:
        if e & 1:
            res = _ed_add(res, cur)
        cur = _ed_add(cur, cur)
        e >>= 1
    return res


def _ed_encode_point(pt):
    x, y, z, _ = pt
    zi = pow(z, _P - 2, _P)
    x = (x * zi) % _P
    y = (y * zi) % _P
    bits = y | ((x & 1) << 255)
    return bits.to_bytes(32, "little")


def ed25519_pubkey(seed32):
    h = hashlib.sha512(seed32).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return _ed_encode_point(_ed_scalarmult(_B, a))


def ed25519_sign(seed32, message):
    h = hashlib.sha512(seed32).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    prefix = h[32:]
    pk = _ed_encode_point(_ed_scalarmult(_B, a))
    r = int.from_bytes(hashlib.sha512(prefix + message).digest(), "little") % _L
    r_enc = _ed_encode_point(_ed_scalarmult(_B, r))
    k = int.from_bytes(hashlib.sha512(r_enc + pk + message).digest(), "little") % _L
    s = (r + k * a) % _L
    return r_enc + s.to_bytes(32, "little")


ALLOWED_DIRS = ("opt/carplay", "opt/hmi/data/ro/Plugins/EntryCarPlay")
EXEC_NAMES = ("carplayd", "EntryCarPlay", "libEntryCarPlay.so")


def collect_payload_files(stage_dir):
    files = []
    for rel_dir in ALLOWED_DIRS:
        dpath = stage_dir / rel_dir
        if not dpath.is_dir():
            continue
        for entry in sorted(dpath.iterdir()):
            if not entry.is_file() or entry.is_symlink():
                continue
            name = entry.name
            if name.startswith(".") or name.endswith(".new"):
                continue
            mode = 0o755 if (name in EXEC_NAMES or name.endswith(".so")) else 0o644
            data = entry.read_bytes()
            sha = hashlib.sha256(data).hexdigest()
            files.append((rel_dir + "/" + name, mode, data, sha))
    return files


def add_tar_dir(tf, name):
    ti = tarfile.TarInfo(name=name)
    ti.type = tarfile.DIRTYPE
    ti.mode = 0o755
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    ti.mtime = 1767225600
    tf.addfile(ti)


def add_tar_file(tf, name, data, mode):
    ti = tarfile.TarInfo(name=name)
    ti.type = tarfile.REGTYPE
    ti.mode = mode
    ti.size = len(data)
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    ti.mtime = 1767225600
    tf.addfile(ti, io.BytesIO(data))


def main(argv=None):
    ap = argparse.ArgumentParser(description="Package EntryNav2-CarPlay USB update archive")
    ap.add_argument("--gen-key", type=Path, help="Generate 32-byte Ed25519 seed hex file and print pubkey")
    ap.add_argument("--version", help="SemVer release version (default: VERSION file)")
    ap.add_argument("--stage", type=Path, help="Staged install-root directory")
    ap.add_argument("--out", type=Path, help="Output .tar file path")
    ap.add_argument("--sign-key", type=Path, help="Path to 32-byte Ed25519 seed hex file")
    ap.add_argument("--unsigned", action="store_true", help="Build unsigned SSH-only archive")
    args = ap.parse_args(argv)

    if args.gen_key:
        seed = secrets.token_bytes(32)
        pk = ed25519_pubkey(seed)
        args.gen_key.parent.mkdir(parents=True, exist_ok=True)
        args.gen_key.write_text(seed.hex() + "\n", encoding="utf-8")
        os.chmod(str(args.gen_key), 0o600)
        print("Wrote private seed (0600):", args.gen_key)
        print("Ed25519 public key hex (put in update-pubkey.hex):", pk.hex())
        return 0

    if not args.stage or not args.out:
        ap.error("--stage and --out are required unless --gen-key is passed")
    if not args.unsigned and not args.sign_key:
        ap.error("pass either --sign-key SEED_HEX or --unsigned")

    version = args.version
    if not version:
        vfile = Path(__file__).resolve().parent.parent / "VERSION"
        version = vfile.read_text(encoding="utf-8").strip()

    files = collect_payload_files(args.stage)
    rel_paths = {p for p, _, _, _ in files}
    for req in ("opt/carplay/carplayd", "opt/hmi/data/ro/Plugins/EntryCarPlay/libEntryCarPlay.so"):
        if req not in rel_paths:
            raise SystemExit("FAIL: missing required staged file: {}".format(req))

    lines = ["entrynav2-carplay update 1\n", "version {}\n".format(version)]
    for rel_path, mode, data, sha in files:
        lines.append("file {:03o} {} {} {}\n".format(mode, len(data), sha, rel_path))
    manifest_bytes = "".join(lines).encode("utf-8")

    sig_bytes = None
    if args.sign_key:
        seed_hex = args.sign_key.read_text(encoding="utf-8").strip()
        seed = bytes.fromhex(seed_hex)
        if len(seed) != 32:
            raise SystemExit("FAIL: sign-key must be 32 bytes (64 hex chars)")
        sig_bytes = ed25519_sign(seed, manifest_bytes)

    top = "entrynav2-carplay-{}".format(version)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(str(args.out), "w", format=tarfile.USTAR_FORMAT) as tf:
        add_tar_dir(tf, top)
        add_tar_file(tf, top + "/UPDATE", manifest_bytes, 0o644)
        if sig_bytes is not None:
            add_tar_file(tf, top + "/UPDATE.sig", sig_bytes, 0o644)
        created_dirs = {top}
        for rel_path, mode, data, _ in files:
            parts = rel_path.split("/")
            cur = top
            for d in parts[:-1]:
                cur = cur + "/" + d
                if cur not in created_dirs:
                    add_tar_dir(tf, cur)
                    created_dirs.add(cur)
            add_tar_file(tf, top + "/" + rel_path, data, mode)

    print("Wrote {} ({} files, {})".format(
        args.out, len(files), "signed Ed25519" if sig_bytes is not None else "UNSIGNED"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
