package io.github.oguzkarcan.entrynav2installer.install

/**
 * Redacts sensitive identifiers before sharing session logs publicly (see `docs/CAR_VISIT.md`):
 * - Bluetooth / Wi-Fi / Ethernet MAC addresses
 * - BMW / ISO 17-character VINs
 * - Serial numbers & Apple UDIDs
 * - IPv4 addresses outside `169.254.x.x` (and loopback `127.0.0.1`)
 * - IPv6 addresses except loopback `::1` (link-local ones embed the MAC)
 * - Password / passphrase fields and Wi-Fi SSIDs if present in output
 */
object LogRedactor {
    private val MAC_REGEX = Regex("""\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b""")

    // BlueZ object paths write MACs with underscores: /org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF
    private val MAC_UNDERSCORE_REGEX = Regex("""(?<![0-9A-Fa-f])(?:[0-9A-Fa-f]{2}_){5}[0-9A-Fa-f]{2}(?![0-9A-Fa-f])""")

    // MACs without separators next to a MAC label, e.g. iMACAddress string #3 = "A1B2C3D4E5F6"
    private val MAC_PLAIN_LABELED_REGEX = Regex("""(?i)(mac[^\n]{0,40}?)(?<![0-9A-F])([0-9A-F]{12})(?![0-9A-F])""")

    // IPv6: full 8-group form, or any compressed form containing "::" (optional %zone).
    private val IPV6_FULL_REGEX = Regex("""(?<![\w:])(?:[0-9A-Fa-f]{1,4}:){7}[0-9A-Fa-f]{1,4}(?:%[\w.]+)?(?![\w:])""")
    private val IPV6_COMPRESSED_REGEX = Regex(
        """(?<![\w:])(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?::(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?(?:%[\w.]+)?(?![\w:])""",
    )

    // Standard 17-char ISO 3779 VINs (excluding I, O, Q) starting with common BMW/MINI WMI prefixes
    // or explicitly labeled as VIN.
    private val LABELED_VIN_REGEX = Regex(
        """(?i)\b(vin\s*[:=]\s*)([A-HJ-NPR-Z0-9]{17})\b""",
    )
    private val BMW_VIN_REGEX = Regex(
        """(?i)\b(?:WBA|WBS|WBY|WBX|WMW|WMZ|5UX|5YM|3MW|4US)[A-HJ-NPR-Z0-9]{14}\b""",
    )

    // Apple iPhone UDIDs (40-hex legacy or 8-16 hyphenated newer format)
    private val APPLE_UDID_HYPHEN_REGEX = Regex("""\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{16}\b""")
    private val UDID_40HEX_REGEX = Regex("""\b[0-9A-Fa-f]{40}\b""")
    private val LABELED_UDID_REGEX = Regex("""(?i)\b(udid\s*[:=]\s*|for\s+)([0-9A-Fa-f]{40})\b""")

    // Labeled serial numbers
    private val LABELED_SERIAL_REGEX = Regex(
        """(?i)\b((?:serial(?:[\s_-]?number)?|ser(?:no)?|sn)\s*[:=]\s*)([A-Za-z0-9._-]{5,})\b""",
    )

    // IPv4 addresses (redacted unless 169.254.x.x or 127.0.0.1)
    private val IPV4_REGEX = Regex("""\b(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})\b""")

    // Passwords if ever echoed
    private val PASSWORD_REGEX = Regex("""(?i)\b((?:password|passwd|passphrase|wpa_passphrase|psk)\s*[:=]\s*)(\S+)""")

    // Wi-Fi network names (hostapd / wpa_supplicant style), quoted or bare
    private val SSID_REGEX = Regex("""(?i)\b(ssid\s*[:=]\s*)("[^"\n]*"|\S+)""")

    fun redact(input: String): String {
        var out = input
        out = PASSWORD_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-SECRET]" }
        out = SSID_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-SSID]" }
        out = MAC_REGEX.replace(out, "[REDACTED-MAC]")
        out = MAC_UNDERSCORE_REGEX.replace(out, "[REDACTED-MAC]")
        out = MAC_PLAIN_LABELED_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-MAC]" }
        out = IPV6_FULL_REGEX.replace(out, "[REDACTED-IPV6]")
        out = IPV6_COMPRESSED_REGEX.replace(out) { m ->
            if (m.value == "::1" || m.value == "::") m.value else "[REDACTED-IPV6]"
        }
        out = LABELED_VIN_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-VIN]" }
        out = BMW_VIN_REGEX.replace(out, "[REDACTED-VIN]")
        out = APPLE_UDID_HYPHEN_REGEX.replace(out, "[REDACTED-UDID]")
        out = LABELED_UDID_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-UDID]" }
        out = UDID_40HEX_REGEX.replace(out, "[REDACTED-UDID]")
        out = LABELED_SERIAL_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-SERIAL]" }
        out = IPV4_REGEX.replace(out) { match ->
            val a = match.groupValues[1].toIntOrNull()
            val b = match.groupValues[2].toIntOrNull()
            val c = match.groupValues[3].toIntOrNull()
            val d = match.groupValues[4].toIntOrNull()
            if (a == null || b == null || c == null || d == null ||
                a !in 0..255 || b !in 0..255 || c !in 0..255 || d !in 0..255
            ) {
                match.value
            } else if ((a == 169 && b == 254) || (a == 127 && b == 0 && c == 0 && d == 1)) {
                match.value
            } else {
                "[REDACTED-IP]"
            }
        }
        return out
    }
}
