#!/usr/bin/env python3
# EntryNav2-CarPlay RHMI resource database generator.
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build EntryCarPlay_ALL_Texts.zip and EntryCarPlay_ALL_Images.zip from hmiapp/EntryCarPlay.xml.

Both archives are deterministic (fixed ZipInfo timestamps and permissions) and
generated with only the Python 3 standard library. Every textId and imageId
referenced in the RHMI XML description is enumerated and verified against the
defined resources so missing IDs fail the build loudly.

Usage:
    make_db.py [--xml PATH] [--out-dir DIR] [--texts PATH] [--images PATH] [--check]
"""

import argparse
import math
import struct
import sys
import xml.etree.ElementTree as ET
import zipfile
import zlib
from pathlib import Path

FIXED_DATE = (2026, 1, 1, 0, 0, 0)


def read_project_version():
    vfile = Path(__file__).resolve().parent.parent / "VERSION"
    if vfile.is_file():
        v = vfile.read_text(encoding="utf-8").strip()
        if v:
            return v
    return "0.4.0"


VERSION = read_project_version()

# Language codes expected by BMW HU_ENTRYNAV2 HmiMain3D (matching PluginsCoded apps).
LANGS = (
    ("de", "Deutsch"),
    ("en-UK", "English (UK)"),
    ("en-US", "English (US)"),
    ("es-ES", "Espanol"),
    ("es-US", "Espanol (US)"),
    ("fr-FR", "Francais"),
    ("fr-CA", "Francais (CA)"),
    ("it", "Italiano"),
    ("pl", "Polski"),
    ("pt", "Portugues"),
    ("ru", "Russian"),
    ("tr", "Türkçe"),
)

# English base strings used across all language files (ASCII-only for iDrive safety).
TEXTS = {
    1: "Apple CarPlay",
    2: "Apple CarPlay: Connecting...",
    3: "Apple CarPlay (Reboot for BT audio)",
    4: "Apple CarPlay: USB Error",
    5: "Apple CarPlay: Trust iPhone",
    10: "Start Apple CarPlay",
    11: "Stop Apple CarPlay",
    13: "Connecting to iPhone...",
    14: "Open Apple CarPlay",
    15: "Start automatically",
    16: "Help",
    17: "USB cable instead of wireless",
    18: "Start CarPlay (Reboot for BT audio)",
    19: "USB failed - restart CarPlay",
    20: "NAV / MAP: CarPlay navigation",
    21: "MEDIA: CarPlay (2x MEDIA returns)",
    22: "COM / wheel phone: CarPlay phone",
    23: "MENU: iDrive  OPTION: this menu",
    24: "USB: plug iPhone data cable in",
    25: "EntryNav2-CarPlay " + VERSION,
    26: "github.com/oguzkarcan",
    28: "Tap Trust on your iPhone",
    29: "Help - " + VERSION,
    30: " ",
    31: "Keep logs",
    # Copy logs to USB button states
    40: "Copy logs to USB stick",
    41: "Copying logs...",
    42: "Logs copied to USB stick",
    43: "No USB stick found",
    44: "No logs: tick Keep logs",
    45: "Copy failed",
    # Update from USB stick button states
    46: "Update from USB stick",
    47: "Reading USB stick...",
    48: "Install the update",
    49: "Install the older version",
    50: "Reinstall this version",
    51: "Finish the update",
    52: "Already up to date",
    53: "No update on USB stick",
    54: "Update not valid",
    55: "Update not for this car",
    56: "Stopping CarPlay...",
    57: "Installing: keep ignition on",
    58: "Installed: iDrive restarting",
    59: "Installed: restart iDrive",
    60: "Update failed: nothing changed",
    61: "Incomplete: install it again",
    62: "Busy: try again shortly",
    63: "Installation not recognised",
    64: "Not during a call or in reverse",
    65: "Wireless dongle",
    66: "Car speakers",
    67: "Cluster navigation (experimental)",
    68: "Apple CarPlay: Connection failed",
    69: "Connection failed - use USB cable",
    70: "Cluster map (experimental)",
}

# Per-language overrides for iDrive OSD menus (falls back to English TEXTS for any omitted ID).
LANG_TEXTS = {
    "de": {
        2: "Apple CarPlay: Verbinde...",
        3: "Apple CarPlay (Neustart fuer BT-Audio)",
        4: "Apple CarPlay: USB-Fehler",
        5: "Apple CarPlay: iPhone vertrauen",
        10: "Starte Apple CarPlay",
        11: "Stoppe Apple CarPlay",
        13: "Verbinde mit iPhone...",
        14: "Oeffne Apple CarPlay",
        15: "Automatisch starten",
        16: "Hilfe",
        17: "USB-Kabel statt WLAN nutzen",
        18: "Starte CarPlay (Neustart fuer BT-Audio)",
        19: "USB fehlgeschlagen - Neustart",
        20: "NAV / MAP: CarPlay-Navigation",
        21: "MEDIA: CarPlay (zurueck: 2x MEDIA)",
        22: "COM / Lenkradtaste: CarPlay-Telefon",
        23: "MENU: iDrive  OPTION: Dieses Menue",
        24: "USB: iPhone-Datenkabel einstecken",
        28: "Waehle Vertrauen auf iPhone",
        29: "Hilfe - " + VERSION,
        31: "Logs behalten",
        40: "Logs auf USB-Stick kopieren",
        41: "Kopiere Logs...",
        42: "Logs auf USB-Stick kopiert",
        43: "Kein USB-Stick gefunden",
        44: "Kein Log: Logs behalten waehlen",
        45: "Kopierfehler",
        46: "Update ueber USB-Stick",
        47: "Lese USB-Stick...",
        48: "Installiere Update",
        49: "Installiere aeltere Version",
        50: "Version erneut installieren",
        51: "Update fertigstellen",
        52: "Version ist aktuell",
        53: "Kein Update auf USB-Stick",
        54: "Update ungueltig",
        55: "Update nicht kompatibel",
        56: "Stoppe CarPlay...",
        57: "Installiere: Zuendung anlassen",
        58: "Installiert: iDrive startet neu",
        59: "Installiert: iDrive neu starten",
        60: "Updatefehler: Nichts geaendert",
        61: "Unvollstaendig: Erneut installieren",
        62: "Beschaeftigt: Spaeter erneut versuchen",
        63: "Installation nicht erkannt",
        64: "Nicht bei Anruf / Rueckwaertsfahrt",
        65: "WLAN-Dongle",
        66: "Autolautsprecher",
        67: "Kombi-Navigation (experimentell)",
        68: "Apple CarPlay: Verbindungsfehler",
        69: "Verbindung fehlgeschlagen - USB-Kabel nutzen",
        70: "Kombi-Karte (experimentell)",
    },
    "it": {
        2: "Apple CarPlay: connessione...",
        3: "Apple CarPlay (riavvia: audio BT)",
        4: "Apple CarPlay: errore USB",
        5: "Apple CarPlay: autorizza iPhone",
        10: "Avvia Apple CarPlay",
        11: "Ferma Apple CarPlay",
        13: "Connessione all'iPhone...",
        14: "Apri Apple CarPlay",
        15: "Avvio automatico",
        16: "Aiuto",
        17: "Cavo USB invece del wireless",
        18: "Avvia CarPlay (riavvia: audio BT)",
        19: "Errore USB - riavvia CarPlay",
        20: "NAV / MAP: navigazione CarPlay",
        21: "MEDIA: CarPlay (2x MEDIA ritorna)",
        22: "COM/volante: telefono CarPlay",
        23: "MENU: iDrive  OPTION: questo menu",
        24: "USB: collega il cavo dati iPhone",
        28: "Tocca Autorizza sull'iPhone",
        29: "Aiuto - " + VERSION,
        31: "Conserva i log",
        40: "Copia log su chiavetta USB",
        41: "Copia dei log in corso...",
        42: "Log copiati sulla chiavetta",
        43: "Nessuna chiavetta trovata",
        44: "Nessun log: attiva Conserva i log",
        45: "Copia non riuscita",
        46: "Aggiorna da chiavetta USB",
        47: "Lettura chiavetta USB...",
        48: "Installa l'aggiornamento",
        49: "Installa la versione precedente",
        50: "Reinstalla questa versione",
        51: "Completa l'aggiornamento",
        52: "Gia' aggiornato",
        53: "Nessun aggiornamento su USB",
        54: "Aggiornamento non valido",
        55: "Aggiornamento non per questa auto",
        56: "Arresto di CarPlay...",
        57: "Installazione: quadro acceso",
        58: "Installato: riavvio iDrive",
        59: "Installato: riavvia l'iDrive",
        60: "Errore: nessuna modifica fatta",
        61: "Incompleto: installa di nuovo",
        62: "Occupato: riprova tra poco",
        63: "Installazione non riconosciuta",
        64: "Non in chiamata o in retromarcia",
        65: "Adattatore wireless",
        66: "Altoparlanti auto",
        67: "Navigatore nel cruscotto",
        68: "Apple CarPlay: connessione fallita",
        69: "Connessione fallita - usa il cavo USB",
        70: "Mappa nel cruscotto (sperimentale)",
    },
    "tr": {
        2: "Apple CarPlay: Bağlanıyor...",
        3: "Apple CarPlay (BT ses için yeniden başlat)",
        4: "Apple CarPlay: USB Hatası",
        5: "Apple CarPlay: iPhone'a Güven",
        10: "Apple CarPlay'i Başlat",
        11: "Apple CarPlay'i Durdur",
        13: "iPhone'a bağlanılıyor...",
        14: "Apple CarPlay'i Aç",
        15: "Otomatik başlat",
        16: "Yardım",
        17: "Kablosuz yerine USB kablo",
        18: "CarPlay'i Başlat (BT ses için yeniden başlat)",
        19: "USB başarısız - CarPlay'i yeniden başlat",
        20: "NAV / MAP: CarPlay navigasyon",
        21: "MEDIA: CarPlay (2x MEDIA geri döner)",
        22: "COM / direksiyon tuşu: CarPlay telefon",
        23: "MENU: iDrive  OPTION: bu menü",
        24: "USB: iPhone veri kablosunu takın",
        28: "iPhone'da Güven'e dokunun",
        29: "Yardım - " + VERSION,
        31: "Logları sakla",
        40: "Logları USB belleğe kopyala",
        41: "Loglar kopyalanıyor...",
        42: "Loglar USB belleğe kopyalandı",
        43: "USB bellek bulunamadı",
        44: "Log yok: Logları sakla seçin",
        45: "Kopyalama başarısız",
        46: "USB bellekten güncelle",
        47: "USB bellek okunuyor...",
        48: "Güncellemeyi kur",
        49: "Eski sürümü kur",
        50: "Bu sürümü yeniden kur",
        51: "Güncellemeyi tamamla",
        52: "Zaten güncel",
        53: "USB bellekte güncelleme yok",
        54: "Güncelleme geçersiz",
        55: "Güncelleme bu araç için değil",
        56: "CarPlay durduruluyor...",
        57: "Kuruluyor: kontağı açık tutun",
        58: "Kuruldu: iDrive yeniden başlıyor",
        59: "Kuruldu: iDrive'ı yeniden başlatın",
        60: "Güncelleme başarısız: değişiklik yok",
        61: "Eksik kurulum: tekrar kurun",
        62: "Meşgul: biraz sonra tekrar deneyin",
        63: "Kurulum tanınamadı",
        64: "Arama veya geri viteste olmaz",
        65: "Kablosuz dongle",
        66: "Araç hoparlörleri",
        67: "Kadranda navigasyon (deneysel)",
        68: "Apple CarPlay: Bağlantı başarısız",
        69: "Bağlantı başarısız - USB kablo kullan",
        70: "Kadranda harita (deneysel)",
    },
}

# Spinner animation IDs referenced by rhmi::kImgSpinFirst / kSpinFrames in hold_machine.hpp.
SPIN_FIRST_ID = 55010
SPIN_FRAMES = 8


def parse_xml_references(xml_path):
    """Return (text_ids, image_ids, image_dims) enumerated from EntryCarPlay.xml."""
    try:
        tree = ET.parse(str(xml_path))
    except ET.ParseError as exc:
        raise SystemExit("FAIL: cannot parse {}: {}".format(xml_path, exc))

    root = tree.getroot()
    text_ids = set()
    image_ids = set()
    image_model_to_id = {}

    for elem in root.iter():
        if "textId" in elem.attrib:
            raw = elem.attrib["textId"]
            try:
                text_ids.add(int(raw))
            except ValueError:
                raise SystemExit("FAIL: non-integer textId {!r} in {}".format(raw, xml_path))

        if "imageId" in elem.attrib:
            raw = elem.attrib["imageId"]
            try:
                img_id = int(raw)
            except ValueError:
                raise SystemExit("FAIL: non-integer imageId {!r} in {}".format(raw, xml_path))
            image_ids.add(img_id)
            if elem.tag == "imageIdModel" and "id" in elem.attrib:
                image_model_to_id[elem.attrib["id"]] = img_id

    # Extract explicit image component dimensions (property id="9" width, id="10" height).
    image_dims = {}
    for elem in root.iter("image"):
        model_ref = elem.attrib.get("model")
        if model_ref not in image_model_to_id:
            continue
        props = {}
        for prop in elem.findall("./properties/property"):
            pid = prop.attrib.get("id")
            val = prop.attrib.get("value")
            if pid in ("9", "10") and val is not None:
                try:
                    props[pid] = int(val)
                except ValueError:
                    pass
        if "9" in props and "10" in props:
            image_dims[image_model_to_id[model_ref]] = (props["9"], props["10"])

    return text_ids, image_ids, image_dims


def encode_rgba_png(width, height, rgba_rows):
    """Encode a 32-bit RGBA PNG (color_type=6, bit_depth=8) from row bytearrays."""
    def chunk(tag, data):
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        )

    raw = bytearray()
    for row in rgba_rows:
        raw.append(0)  # filter type 0 (None)
        raw.extend(row)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
        + chunk(b"IEND", b"")
    )


def _clamp_u8(v):
    if v <= 0:
        return 0
    if v >= 255:
        return 255
    return int(v)


def _blend_pixel(row, x, r, g, b, a):
    if a <= 0:
        return
    idx = x * 4
    if a >= 255:
        row[idx] = r
        row[idx + 1] = g
        row[idx + 2] = b
        row[idx + 3] = 255
        return
    src_a = a / 255.0
    dst_a = row[idx + 3] / 255.0
    out_a = src_a + dst_a * (1.0 - src_a)
    if out_a <= 0.0:
        return
    row[idx] = _clamp_u8((r * src_a + row[idx] * dst_a * (1.0 - src_a)) / out_a)
    row[idx + 1] = _clamp_u8((g * src_a + row[idx + 1] * dst_a * (1.0 - src_a)) / out_a)
    row[idx + 2] = _clamp_u8((b * src_a + row[idx + 2] * dst_a * (1.0 - src_a)) / out_a)
    row[idx + 3] = _clamp_u8(out_a * 255.0 + 0.5)


def _sd_round_box(px, py, cx, cy, hw, hh, rad):
    qx = abs(px - cx) - hw + rad
    qy = abs(py - cy) - hh + rad
    dx = max(qx, 0.0)
    dy = max(qy, 0.0)
    return math.hypot(dx, dy) + min(max(qx, qy), 0.0) - rad


def _sd_segment(px, py, ax, ay, bx, by):
    pax = px - ax
    pay = py - ay
    bax = bx - ax
    bay = by - ay
    denom = bax * bax + bay * bay
    h = 0.0 if denom < 1e-12 else max(0.0, min(1.0, (pax * bax + pay * bay) / denom))
    return math.hypot(pax - bax * h, pay - bay * h)


def _sd_triangle(px, py, ax, ay, bx, by, cx, cy):
    """Exact signed distance to a triangle (negative inside, positive outside)."""
    e0x, e0y = bx - ax, by - ay
    e1x, e1y = cx - bx, cy - by
    e2x, e2y = ax - cx, ay - cy
    v0x, v0y = px - ax, py - ay
    v1x, v1y = px - bx, py - by
    v2x, v2y = px - cx, py - cy

    d0 = _sd_segment(px, py, ax, ay, bx, by)
    d1 = _sd_segment(px, py, bx, by, cx, cy)
    d2 = _sd_segment(px, py, cx, cy, ax, ay)
    d = min(d0, d1, d2)

    s = 1.0 if (e0x * e2y - e0y * e2x) < 0.0 else -1.0
    c0 = s * (v0x * e0y - v0y * e0x)
    c1 = s * (v1x * e1y - v1y * e1x)
    c2 = s * (v2x * e2y - v2y * e2x)
    if c0 <= 0.0 and c1 <= 0.0 and c2 <= 0.0:
        return -d
    return d


def _sd_c_arc_beveled(px, py, cx, cy, r_mid, half_thick, open_half_rad, cap_round):
    """Exact SDF to a C-shaped ring open to the right (+x) with radial flat ends and softly
    rounded corners (matching the classic CarPlay C-ring silhouette).
    """
    dx = px - cx
    dy = abs(py - cy)  # symmetric across x-axis
    r = math.hypot(dx, dy)
    ang = math.atan2(dy, dx)

    inner_ht = max(0.0, half_thick - cap_round)
    r_in = r_mid - inner_ht
    r_out = r_mid + inner_ht

    # Closest point on the radial end-cap line segment at angle open_half_rad.
    ca = math.cos(open_half_rad)
    sa = math.sin(open_half_rad)
    ax, ay = r_in * ca, r_in * sa
    bx, by = r_out * ca, r_out * sa
    d_cap = _sd_segment(dx, dy, ax, ay, bx, by) - cap_round

    if ang < open_half_rad:
        return d_cap

    # Inside the angular span [open_half_rad, pi]: check radial ring distance and angular cut distance.
    d_radial = abs(r - r_mid) - inner_ht
    # Distance to the radial cut line (positive inside the arc, 0 on the cut line).
    # Unit normal pointing into the arc from the cut ray is (-sa, ca).
    dist_from_cut = -dx * sa + dy * ca
    if dist_from_cut < cap_round:
        # Near the radial end-cap: smoothly blend into the rounded corner cap.
        return min(d_cap, max(d_radial - cap_round, cap_round - dist_from_cut - cap_round))
    return d_radial - cap_round


def _sd_carplay_glyph(nx, ny):
    """Signed distance to the frameless CarPlay C-ring + play-triangle icon in normalized [-1, 1]
    coordinates (y down). Negative inside, positive outside.
    """
    # 1. Bold frameless C-ring open +/-21.5 deg on the right, with gently rounded radial end-caps.
    d_arc = _sd_c_arc_beveled(nx, ny, 0.0, 0.0, 0.855, 0.105, math.radians(21.5), 0.028)

    # 2. Large centered right-pointing play triangle with crisp gently rounded corners.
    d_play = _sd_triangle(nx, ny, -0.24, -0.44, -0.24, 0.44, 0.54, 0.0) - 0.035

    return min(d_arc, d_play)


def make_entry_icon(w=63, h=54):
    """Generate a 63x54 RGBA BMW iDrive monochrome white CarPlay C+Play icon with soft shadow."""
    rows = [bytearray(w * 4) for _ in range(h)]
    cx = (w - 1) * 0.5
    cy = (h - 1) * 0.5
    scale = 23.0

    # Pass 1: soft subtle drop shadow (matches BMW iDrive native menu icons).
    sh_ox, sh_oy = 1.2, 1.8
    for y in range(h):
        row = rows[y]
        for x in range(w):
            nx = (x - cx - sh_ox) / scale
            ny = (y - cy - sh_oy) / scale
            d_px = _sd_carplay_glyph(nx, ny) * scale
            if d_px < 3.5:
                t = max(0.0, min(1.0, (3.5 - d_px) / 4.2))
                sa = int(128.0 * t * t)
                if sa > 0:
                    _blend_pixel(row, x, 0, 0, 0, sa)

    # Pass 2: crisp iDrive UI white CarPlay glyph with subtle vertical luminance gradient.
    for y in range(h):
        row = rows[y]
        t_y = y / float(max(1, h - 1))
        lum = int(253 - 13 * t_y)
        for x in range(w):
            nx = (x - cx) / scale
            ny = (y - cy) / scale
            d_px = _sd_carplay_glyph(nx, ny) * scale
            if d_px < 0.85:
                cov = max(0.0, min(1.0, 0.55 - d_px))
                _blend_pixel(row, x, lum, lum, min(255, lum + 2), int(cov * 255.0 + 0.5))

    return encode_rgba_png(w, h, rows)


def make_preview_image(w=549, h=484):
    """Generate a 549x484 RGBA iDrive dark-vignette preview pane with silver-white CarPlay icon."""
    rows = [bytearray(w * 4) for _ in range(h)]
    cx = w * 0.5
    cy = h * 0.5

    # Soft dark rounded-square vignette fading smoothly to transparent edges (iDrive preview look).
    hw = 152.0
    hh = 132.0
    rad = 48.0
    feather = 88.0
    for y in range(h):
        row = rows[y]
        for x in range(w):
            d = _sd_round_box(x, y, cx, cy, hw, hh, rad)
            if d < feather:
                t = max(0.0, min(1.0, (feather - d) / (feather + 24.0)))
                sm = t * t * (3.0 - 2.0 * t)
                a = int(232.0 * sm)
                if a > 0:
                    _blend_pixel(row, x, 10, 11, 14, a)

    # Crisp silver-white CarPlay C+Play glyph centered in the preview card (matching iDrive palette).
    scale = 114.0
    x0 = max(0, int(cx - scale * 1.10))
    x1 = min(w - 1, int(cx + scale * 1.10))
    y0 = max(0, int(cy - scale * 1.10))
    y1 = min(h - 1, int(cy + scale * 1.10))
    for y in range(y0, y1 + 1):
        row = rows[y]
        t_y = (y - y0) / float(max(1, y1 - y0))
        lum = int(222 - 44 * t_y)
        for x in range(x0, x1 + 1):
            nx = (x - cx) / scale
            ny = (y - cy) / scale
            d_px = _sd_carplay_glyph(nx, ny) * scale
            if d_px < 1.2:
                cov = max(0.0, min(1.0, 0.65 - d_px * 0.7))
                _blend_pixel(row, x, lum, lum + 1, min(255, lum + 4), int(cov * 246.0 + 0.5))

    return encode_rgba_png(w, h, rows)


def make_clear_png(w=549, h=484):
    """Generate a fully transparent RGBA PNG for the blank hold state (state 13)."""
    zero_row = bytearray(w * 4)
    return encode_rgba_png(w, h, (zero_row for _ in range(h)))


def make_spinner_frame(frame_idx, total_frames=SPIN_FRAMES, w=63, h=54):
    """Generate one frame of a 63x54 RGBA BMW iDrive circular quarter-arc spinner.

    Clean dark-grey circular track with a crisp 90-degree bright white arc stepping
    45 degrees clockwise per frame (8 frames total).
    """
    rows = [bytearray(w * 4) for _ in range(h)]
    cx = (w - 1) * 0.5
    cy = (h - 1) * 0.5
    r_mid = 15.5
    half_thick = 2.65
    # Start angle steps clockwise 45 deg per frame from 12 o'clock (-pi/2).
    start_ang = (2.0 * math.pi * frame_idx) / float(total_frames) - math.pi * 0.5
    arc_sweep = math.pi * 0.5  # exact 90-degree white quarter arc

    # Supersample 4x4 per pixel for crisp, smooth edges on both ring and 90-deg cut lines.
    sub_offsets = (-0.375, -0.125, 0.125, 0.375)
    for y in range(h):
        row = rows[y]
        for x in range(w):
            # Quick bounding reject.
            approx_d = abs(math.hypot(x - cx, y - cy) - r_mid) - half_thick
            if approx_d > 1.5:
                continue
            ring_hits = 0
            white_hits = 0
            for sy in sub_offsets:
                dy = (y + sy) - cy
                for sx in sub_offsets:
                    dx = (x + sx) - cx
                    dist = math.hypot(dx, dy)
                    if abs(dist - r_mid) <= half_thick:
                        ring_hits += 1
                        rel = (math.atan2(dy, dx) - start_ang) % (2.0 * math.pi)
                        if rel <= arc_sweep:
                            white_hits += 1
            if ring_hits == 0:
                continue
            cov = ring_hits / 16.0
            frac_white = white_hits / float(ring_hits)
            # Dark grey track (78) + pure white 90-deg active arc (255).
            lum = int(78 + (255 - 78) * frac_white + 0.5)
            alpha = int(255.0 * cov + 0.5)
            _blend_pixel(row, x, lum, lum, lum, alpha)

    return encode_rgba_png(w, h, rows)


def build_images_dict():
    """Return {image_id: png_bytes} for all EntryCarPlay images."""
    images = {
        55001: make_entry_icon(63, 54),
        55002: make_preview_image(549, 484),
        55003: make_clear_png(549, 484),
    }
    for frame in range(SPIN_FRAMES):
        images[SPIN_FIRST_ID + frame] = make_spinner_frame(frame, SPIN_FRAMES, 63, 54)
    return images


def png_dimensions(png_bytes):
    if len(png_bytes) < 24 or png_bytes[:8] != b"\x89PNG\r\n\x1a\n" or png_bytes[12:16] != b"IHDR":
        raise SystemExit("FAIL: generated data is not a valid PNG")
    return struct.unpack(">II", png_bytes[16:24])


def validate_consistency(xml_path, images):
    """Fail loudly if EntryCarPlay.xml references any missing textId/imageId or mismatched image size."""
    xml_text_ids, xml_image_ids, xml_image_dims = parse_xml_references(xml_path)

    missing_texts = sorted(tid for tid in xml_text_ids if tid not in TEXTS)
    if missing_texts:
        raise SystemExit(
            "FAIL: {} references textId(s) with no defined text: {}".format(xml_path, missing_texts)
        )

    for lang_code, lang_name in LANGS:
        merged = dict(TEXTS)
        merged.update(LANG_TEXTS.get(lang_code, {}))
        for tid in sorted(xml_text_ids):
            val = merged.get(tid)
            if not isinstance(val, str) or len(val) == 0:
                raise SystemExit(
                    "FAIL: language {} has empty/missing text for XML textId {}".format(lang_code, tid)
                )
        for tid, val in [(100000, lang_name)] + sorted(merged.items()):
            if not all(" " <= c <= "~" or "\u00c0" <= c <= "\u017f" for c in val) or "\u00d7" in val or "\u00f7" in val:
                raise SystemExit(
                    "FAIL: language {} textId {} has unsupported iDrive font characters: {!r}".format(
                        lang_code, tid, val
                    )
                )

    missing_images = sorted(iid for iid in xml_image_ids if iid not in images)
    if missing_images:
        raise SystemExit(
            "FAIL: {} references imageId(s) with no generated image: {}".format(xml_path, missing_images)
        )

    for iid, (exp_w, exp_h) in sorted(xml_image_dims.items()):
        actual_w, actual_h = png_dimensions(images[iid])
        if (actual_w, actual_h) != (exp_w, exp_h):
            raise SystemExit(
                "FAIL: imageId {} is {}x{}, but {} specifies {}x{}".format(
                    iid, actual_w, actual_h, xml_path, exp_w, exp_h
                )
            )

    manifest_path = xml_path.parent / "EntryCarPlay.manifest"
    if manifest_path.is_file():
        manifest_text = manifest_path.read_text(encoding="utf-8")
        for expected_zip in ("EntryCarPlay_ALL_Texts.zip", "EntryCarPlay_ALL_Images.zip"):
            if expected_zip not in manifest_text:
                raise SystemExit(
                    "FAIL: {} does not reference {}".format(manifest_path, expected_zip)
                )

    return xml_text_ids, xml_image_ids


def add_zip_member(archive, name, data):
    info = zipfile.ZipInfo(name, FIXED_DATE)
    info.compress_type = zipfile.ZIP_DEFLATED
    info.create_system = 3  # Unix
    info.external_attr = 0o644 << 16
    archive.writestr(info, data)


def write_texts_zip(dest_path):
    dest_path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(str(dest_path), "w") as archive:
        for lang_code, lang_name in LANGS:
            merged = dict(TEXTS)
            merged.update(LANG_TEXTS.get(lang_code, {}))
            lines = ["100000={}\n".format(lang_name)]
            for key in sorted(merged.keys()):
                lines.append("{}={}\n".format(key, merged[key]))
            body = "".join(lines).encode("utf-8")
            add_zip_member(archive, "{}.txt".format(lang_code), body)


def write_images_zip(dest_path, images):
    dest_path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(str(dest_path), "w") as archive:
        for image_id in sorted(images.keys()):
            add_zip_member(archive, "{}.png".format(image_id), images[image_id])


def main(argv=None):
    default_xml = Path(__file__).resolve().parent / "EntryCarPlay.xml"
    parser = argparse.ArgumentParser(
        description="Generate EntryCarPlay_ALL_Texts.zip and EntryCarPlay_ALL_Images.zip"
    )
    parser.add_argument(
        "--xml",
        type=Path,
        default=default_xml,
        help="Path to EntryCarPlay.xml (default: %(default)s)",
    )
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=None,
        help="Output directory for both zip archives",
    )
    parser.add_argument(
        "--texts",
        type=Path,
        default=None,
        help="Explicit output path for EntryCarPlay_ALL_Texts.zip",
    )
    parser.add_argument(
        "--images",
        type=Path,
        default=None,
        help="Explicit output path for EntryCarPlay_ALL_Images.zip",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify XML/resource consistency without writing zip files",
    )
    args = parser.parse_args(argv)

    images = build_images_dict()
    xml_text_ids, xml_image_ids = validate_consistency(args.xml, images)

    if args.check:
        print(
            "check ok: {} textIds ({} total), {} imageIds ({} total) from {}".format(
                len(xml_text_ids), len(TEXTS), len(xml_image_ids), len(images), args.xml
            )
        )
        return 0

    texts_path = args.texts
    images_path = args.images
    if args.out_dir is not None:
        if texts_path is None:
            texts_path = args.out_dir / "EntryCarPlay_ALL_Texts.zip"
        if images_path is None:
            images_path = args.out_dir / "EntryCarPlay_ALL_Images.zip"

    if texts_path is None and images_path is None:
        raise SystemExit("FAIL: pass --out-dir DIR, --texts PATH, --images PATH, or --check")

    written = []
    if texts_path is not None:
        write_texts_zip(texts_path)
        written.append(str(texts_path))
    if images_path is not None:
        write_images_zip(images_path, images)
        written.append(str(images_path))

    print(
        "wrote {} (verified {} XML textIds, {} XML imageIds)".format(
            ", ".join(written), len(xml_text_ids), len(xml_image_ids)
        )
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
