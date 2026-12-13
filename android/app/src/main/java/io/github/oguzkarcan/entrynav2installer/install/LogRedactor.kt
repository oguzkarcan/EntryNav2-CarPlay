package io.github.oguzkarcan.entrynav2installer.install

/**
 * Redacts sensitive identifiers before sharing session logs publicly (see `docs/CAR_VISIT.md`):
 * - Bluetooth / Wi-Fi / Ethernet MAC addresses
 * - BMW / ISO 17-character VINs
 * - Serial numbers & Apple UDIDs
 * - IPv4 addresses outside `169.254.x.x` (and loopback `127.0.0.1`)
 * - Password fields if present in output
 */
object LogRedactor {
    private val MAC_REGEX = Regex("""\b(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}\b""")

    // Standard 17-char ISO 3779 VINs (excluding I, O, Q) starting with common BMW/MINI WMI prefixes
    // or explicitly labeled as VIN.
    private val LABELED_VIN_REGEX = Regex(
        """(?i)\b(vin\s*[:=]\s*)([A-HJ-NPR-Z0-9]{17})\b""",
    )
    private val BMW_VIN_REGEX = Regex(
        """\b(?:WBA|WBS|WBY|WBX|WMW|WMZ|5UX|5YM|3MW|4US)[A-HJ-NPR-Z0-9]{14}\b""",
    )

    // Apple iPhone UDIDs (40-hex legacy or 8-16 hyphenated newer format)
    private val APPLE_UDID_HYPHEN_REGEX = Regex("""\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{16}\b""")
    private val LABELED_UDID_REGEX = Regex("""(?i)\b(udid\s*[:=]\s*|for\s+)([0-9A-Fa-f]{40})\b""")

    // Labeled serial numbers
    private val LABELED_SERIAL_REGEX = Regex(
        """(?i)\b((?:serial(?:[\s_-]?number)?|ser(?:no)?|sn)\s*[:=]\s*)([A-Za-z0-9._-]{5,})\b""",
    )

    // IPv4 addresses (redacted unless 169.254.x.x or 127.0.0.1)
    private val IPV4_REGEX = Regex("""\b(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})\b""")

    // Passwords if ever echoed
    private val PASSWORD_REGEX = Regex("""(?i)\b(password\s*[:=]\s*)(\S+)""")

    fun redact(input: String): String {
        var out = input
        out = PASSWORD_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-SECRET]" }
        out = MAC_REGEX.replace(out, "[REDACTED-MAC]")
        out = LABELED_VIN_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-VIN]" }
        out = BMW_VIN_REGEX.replace(out, "[REDACTED-VIN]")
        out = APPLE_UDID_HYPHEN_REGEX.replace(out, "[REDACTED-UDID]")
        out = LABELED_UDID_REGEX.replace(out) { "${it.groupValues[1]}[REDACTED-UDID]" }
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
