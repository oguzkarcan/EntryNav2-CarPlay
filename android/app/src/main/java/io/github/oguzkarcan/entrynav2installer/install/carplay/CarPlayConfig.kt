package io.github.oguzkarcan.entrynav2installer.install.carplay

enum class ConfigCategory(val title: String) {
    TRANSPORT_AUDIO("Transport & Audio"),
    USB_COEXISTENCE("Wired USB & Coexistence"),
    DISPLAY_CONTROLS("Display & Controls"),
    SAFETY_LOGGING("Firewall, Logging & Crash Guard"),
}

sealed class ConfigFieldType {
    data object BoolToggle : ConfigFieldType()
    data class Choice(val options: List<String>) : ConfigFieldType()
    data class IntRange(val min: Int, val max: Int) : ConfigFieldType()
    data class Text(
        val placeholder: String = "",
        val maxLength: Int = 64,
        val asciiPrintableOnly: Boolean = false,
        val isMfiSpec: Boolean = false,
    ) : ConfigFieldType()

    /**
     * Optional boolean key where empty/absent means "auto" (use car coding) and "0"/"1" overrides.
     */
    data object OptionalBool : ConfigFieldType()
}

data class CarPlayConfigSpec(
    val key: String,
    val label: String,
    val help: String,
    val category: ConfigCategory,
    val type: ConfigFieldType,
    val defaultValue: String,
    val sourceRef: String,
)

/**
 * Lossless line-preserving representation of `/var/local/data/CarPlay/carplay.conf`.
 *
 * Unknown keys, comments (full-line and inline), blank lines, and untouched lines are preserved
 * byte-for-byte across parse -> edit -> serialize.
 */
class CarPlayConfigDocument private constructor(
    val rawText: String,
    private val lines: List<RawLine>,
    private val defaultLineEnding: String,
    val parsedValues: Map<String, String>,
) {
    private data class RawLine(
        val content: String,
        val lineEnding: String,
        val parsedKey: String?,
        val keyPrefix: String,
        val inlineSuffix: String,
    )

    val unknownKeys: List<String>
        get() = parsedValues.keys.filter { it !in KNOWN_KEY_SET }

    fun effectiveValue(spec: CarPlayConfigSpec): String {
        val raw = parsedValues[spec.key] ?: return spec.defaultValue
        return when (spec.type) {
            is ConfigFieldType.BoolToggle -> normalizeBool(raw) ?: spec.defaultValue
            is ConfigFieldType.OptionalBool -> normalizeBool(raw) ?: ""
            else -> raw
        }
    }

    fun initialEditorValues(): Map<String, String> =
        KNOWN_SPECS.associate { spec -> spec.key to effectiveValue(spec) }

    /**
     * Applies [editedValues] (key -> new editor value) and returns the updated file text.
     * Keys whose editor value matches the initial loaded value are NOT touched, preserving
     * exact bytes (including original `true`/`yes`/`1`, spacing, or absence).
     */
    fun serializeWithEdits(editedValues: Map<String, String>): String {
        val initial = initialEditorValues()
        val changedKeys = LinkedHashMap<String, String>()
        for (spec in KNOWN_SPECS) {
            val newVal = editedValues[spec.key] ?: continue
            val oldVal = initial[spec.key] ?: spec.defaultValue
            if (newVal != oldVal) {
                changedKeys[spec.key] = newVal
            }
        }
        if (changedKeys.isEmpty()) {
            return rawText
        }

        // Map each key to its last active occurrence index (carplayd processes top-to-bottom, last wins).
        val lastLineIndexByKey = HashMap<String, Int>()
        lines.forEachIndexed { idx, line ->
            if (line.parsedKey != null) {
                lastLineIndexByKey[line.parsedKey] = idx
            }
        }

        val mutableLines = lines.toMutableList()
        val keysToAppend = mutableListOf<Pair<String, String>>()
        val indicesToRemove = HashSet<Int>()

        for ((key, newVal) in changedKeys) {
            val spec = SPEC_BY_KEY[key] ?: continue
            val existingIdx = lastLineIndexByKey[key]

            if (spec.type is ConfigFieldType.OptionalBool && newVal.isEmpty()) {
                // Switching an optional override (like right_hand_drive) back to auto removes the active key line(s).
                lines.forEachIndexed { idx, line ->
                    if (line.parsedKey == key) {
                        indicesToRemove.add(idx)
                    }
                }
                continue
            }

            if (existingIdx != null) {
                val orig = mutableLines[existingIdx]
                val updatedContent = "${orig.keyPrefix}$newVal${orig.inlineSuffix}"
                mutableLines[existingIdx] = orig.copy(content = updatedContent)
            } else {
                keysToAppend.add(key to newVal)
            }
        }

        val out = StringBuilder(rawText.length + keysToAppend.size * 32)
        val remaining = mutableLines.filterIndexed { idx, _ -> idx !in indicesToRemove }
        for ((idx, line) in remaining.withIndex()) {
            out.append(line.content)
            if (line.lineEnding.isNotEmpty()) {
                out.append(line.lineEnding)
            } else if (idx == remaining.lastIndex && keysToAppend.isNotEmpty()) {
                out.append(defaultLineEnding)
            }
        }

        for ((key, value) in keysToAppend) {
            out.append(key).append('=').append(value).append(defaultLineEnding)
        }

        return out.toString()
    }

    companion object {
        const val REMOTE_PATH = "/var/local/data/CarPlay/carplay.conf"
        const val REMOTE_TMP_PATH = "/var/local/data/CarPlay/carplay.conf.tmp"
        const val REMOTE_BAK_PATH = "/var/local/data/CarPlay/carplay.conf.bak"

        /**
         * Authoritative list of carplay.conf keys documented directly from
         * `include/carplay/platform/safe_mode.hpp`, `src/platform/safe_mode.cpp`,
         * `docs/COEXISTENCE.md`, `docs/CONNECTIVITY.md`, and `docs/CAR_VISIT.md`.
         */
        val KNOWN_SPECS: List<CarPlayConfigSpec> = listOf(
            // Transport & Audio
            CarPlayConfigSpec(
                key = "enabled",
                label = "Enable carplayd",
                help = "Master enable switch for carplayd startup (default 1).",
                category = ConfigCategory.TRANSPORT_AUDIO,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:149",
            ),
            CarPlayConfigSpec(
                key = "wired",
                label = "Wired USB CarPlay",
                help = "Enable wired USB CarPlay over CDC-NCM + USBMUX (default 0).",
                category = ConfigCategory.TRANSPORT_AUDIO,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "0",
                sourceRef = "src/platform/safe_mode.cpp:161",
            ),
            CarPlayConfigSpec(
                key = "wireless",
                label = "Wireless CarPlay",
                help = "Enable wireless CarPlay via ALPS BT SPP + Wi-Fi AP (default 0).",
                category = ConfigCategory.TRANSPORT_AUDIO,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "0",
                sourceRef = "src/platform/safe_mode.cpp:155",
            ),
            CarPlayConfigSpec(
                key = "audio_output",
                label = "Audio output",
                help = "Route audio via CarPlay PCM ('carplay') or keep BMW Bluetooth ('bluetooth', default carplay).",
                category = ConfigCategory.TRANSPORT_AUDIO,
                type = ConfigFieldType.Choice(listOf("carplay", "bluetooth")),
                defaultValue = "carplay",
                sourceRef = "src/platform/safe_mode.cpp:253",
            ),
            CarPlayConfigSpec(
                key = "vmost_audio_route",
                label = "vMOST OEM audio route",
                help = "Request BMW vMOST CarPlay audio routes 0x315/0x31A when audio_output=carplay (default 1).",
                category = ConfigCategory.TRANSPORT_AUDIO,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:269",
            ),
            CarPlayConfigSpec(
                key = "mfi_i2c",
                label = "MFi I2C coprocessor",
                help = "Bus/addr e.g. /dev/i2c-0:0x10; omitted auto-uses /dev/i2c-0:0x10 when wired=1; empty opts out.",
                category = ConfigCategory.TRANSPORT_AUDIO,
                type = ConfigFieldType.Text(
                    placeholder = "/dev/i2c-0:0x10 (auto when wired)",
                    maxLength = 64,
                    isMfiSpec = true,
                ),
                defaultValue = "",
                sourceRef = "src/platform/safe_mode.cpp:425",
            ),

            // Wired USB & Coexistence
            CarPlayConfigSpec(
                key = "usb_cfg_hold",
                label = "USB config hold (udev)",
                help = "Create /run/entry-carplayd-usbcfg-hold to prevent BMW 99-ipod.rules reverting USB config 6 (default 1).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:179",
            ),
            CarPlayConfigSpec(
                key = "usb_own_isolate",
                label = "USB ownership isolation",
                help = "Give new Apple USB nodes 0600 root:root so DDPServer stays running without conflict (default 1).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:185",
            ),
            CarPlayConfigSpec(
                key = "usb_own_return",
                label = "USB handback mode",
                help = "How iPhone USB node returns to BMW on stop: reset, chmod, or none (default reset).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.Choice(listOf("reset", "chmod", "none")),
                defaultValue = "reset",
                sourceRef = "src/platform/safe_mode.cpp:191",
            ),
            CarPlayConfigSpec(
                key = "wired_available_current_ma",
                label = "Wired USB current (mA)",
                help = "Current offered to iPhone in wired iAP2 PowerSourceUpdate, 500–2400 mA (default 1000).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.IntRange(500, 2400),
                defaultValue = "1000",
                sourceRef = "src/platform/safe_mode.cpp:198",
            ),
            CarPlayConfigSpec(
                key = "wired_fast_reattach",
                label = "Wired fast re-attach",
                help = "Poll sysfs during wired retry backoff and reconnect immediately on iPhone re-enumeration (default 1).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:204",
            ),
            CarPlayConfigSpec(
                key = "detach_usbfs_driver",
                label = "Detach usbfs driver",
                help = "Detach bound usbfs drivers (MediaPlayer/DDPServer) on USB interfaces; unsafe by default (default 0).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "0",
                sourceRef = "src/platform/safe_mode.cpp:167",
            ),
            CarPlayConfigSpec(
                key = "ddp_handoff",
                label = "DDPServer handoff",
                help = "Stop DDPServer before opening /dev/i2c-0 (disables BMW BT audio until reboot; default 0).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "0",
                sourceRef = "src/platform/safe_mode.cpp:437",
            ),
            CarPlayConfigSpec(
                key = "ddp_restore",
                label = "DDPServer restore policy",
                help = "Post-session notice when ddp_handoff=1: reboot_prompt or none (default reboot_prompt).",
                category = ConfigCategory.USB_COEXISTENCE,
                type = ConfigFieldType.Choice(listOf("reboot_prompt", "none")),
                defaultValue = "reboot_prompt",
                sourceRef = "src/platform/safe_mode.cpp:442",
            ),

            // Display & Controls
            CarPlayConfigSpec(
                key = "touch",
                label = "Touchscreen input",
                help = "Forward touch events to CarPlay (default 1).",
                category = ConfigCategory.DISPLAY_CONTROLS,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:349",
            ),
            CarPlayConfigSpec(
                key = "volume_pill",
                label = "Volume overlay pill",
                help = "Show Wayland/IVI volume indicator overlay while CarPlay is visible (default 1).",
                category = ConfigCategory.DISPLAY_CONTROLS,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:355",
            ),
            CarPlayConfigSpec(
                key = "oem_icon_visible",
                label = "Show BMW OEM icon",
                help = "Show the BMW return-to-iDrive icon on the CarPlay home screen (default 1).",
                category = ConfigCategory.DISPLAY_CONTROLS,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:361",
            ),
            CarPlayConfigSpec(
                key = "oem_label",
                label = "OEM icon label",
                help = "Custom label for the BMW home icon (max 32 printable ASCII chars, empty = default).",
                category = ConfigCategory.DISPLAY_CONTROLS,
                type = ConfigFieldType.Text(
                    placeholder = "BMW (default)",
                    maxLength = 32,
                    asciiPrintableOnly = true,
                ),
                defaultValue = "",
                sourceRef = "src/platform/safe_mode.cpp:374",
            ),
            CarPlayConfigSpec(
                key = "right_hand_drive",
                label = "Right-hand drive",
                help = "Override CarPlay driver side: auto (car coding), 0 (LHD), or 1 (RHD).",
                category = ConfigCategory.DISPLAY_CONTROLS,
                type = ConfigFieldType.OptionalBool,
                defaultValue = "",
                sourceRef = "src/platform/safe_mode.cpp:387",
            ),
            CarPlayConfigSpec(
                key = "kombi_nav",
                label = "Cluster navigation (KOMBI)",
                help = "Send CarPlay turn-by-turn arrows to the F-series instrument cluster over MOST (default 1).",
                category = ConfigCategory.DISPLAY_CONTROLS,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:407",
            ),

            // Firewall, Logging & Crash Guard
            CarPlayConfigSpec(
                key = "wired_firewall",
                label = "Wired IPv6 firewall rule",
                help = "Open scoped ip6tables ACCEPT rules on carplay0 during wired sessions (default 1).",
                category = ConfigCategory.SAFETY_LOGGING,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:216",
            ),
            CarPlayConfigSpec(
                key = "wireless_firewall",
                label = "Wireless AP firewall rule",
                help = "Open scoped firewall rules on the Wi-Fi AP interface during wireless sessions (default 1).",
                category = ConfigCategory.SAFETY_LOGGING,
                type = ConfigFieldType.BoolToggle,
                defaultValue = "1",
                sourceRef = "src/platform/safe_mode.cpp:228",
            ),
            CarPlayConfigSpec(
                key = "log_level",
                label = "Log level",
                help = "carplayd log verbosity: debug, info, or warn (default info).",
                category = ConfigCategory.SAFETY_LOGGING,
                type = ConfigFieldType.Choice(listOf("debug", "info", "warn")),
                defaultValue = "info",
                sourceRef = "src/platform/safe_mode.cpp:287",
            ),
            CarPlayConfigSpec(
                key = "crash_guard_max",
                label = "Crash guard max starts",
                help = "Rapid crashes before disabling carplayd until reboot, 0–20 (0 disables, default 3).",
                category = ConfigCategory.SAFETY_LOGGING,
                type = ConfigFieldType.IntRange(0, 20),
                defaultValue = "3",
                sourceRef = "src/platform/safe_mode.cpp:447",
            ),
            CarPlayConfigSpec(
                key = "crash_guard_window_sec",
                label = "Crash guard window (s)",
                help = "Sliding window in seconds for counting rapid restarts, 1–86400 (default 120).",
                category = ConfigCategory.SAFETY_LOGGING,
                type = ConfigFieldType.IntRange(1, 86400),
                defaultValue = "120",
                sourceRef = "src/platform/safe_mode.cpp:453",
            ),
            CarPlayConfigSpec(
                key = "crash_guard_stable_sec",
                label = "Crash guard stable (s)",
                help = "Uptime in seconds before clearing rapid-restart history, 1–86400 (default 120).",
                category = ConfigCategory.SAFETY_LOGGING,
                type = ConfigFieldType.IntRange(1, 86400),
                defaultValue = "120",
                sourceRef = "src/platform/safe_mode.cpp:459",
            ),
        )

        val SPEC_BY_KEY: Map<String, CarPlayConfigSpec> = KNOWN_SPECS.associateBy { it.key }
        val KNOWN_KEY_SET: Set<String> = SPEC_BY_KEY.keys

        fun parse(rawText: String): CarPlayConfigDocument {
            val rawLines = mutableListOf<RawLine>()
            val parsedValues = LinkedHashMap<String, String>()
            var crlfCount = 0
            var lfCount = 0

            var i = 0
            while (i < rawText.length) {
                var end = i
                while (end < rawText.length && rawText[end] != '\n' && rawText[end] != '\r') {
                    end++
                }
                val content = rawText.substring(i, end)
                val lineEnding = when {
                    end < rawText.length && rawText[end] == '\r' &&
                        end + 1 < rawText.length && rawText[end + 1] == '\n' -> {
                        crlfCount++
                        end += 2
                        "\r\n"
                    }

                    end < rawText.length && (rawText[end] == '\n' || rawText[end] == '\r') -> {
                        lfCount++
                        val ch = rawText[end].toString()
                        end += 1
                        ch
                    }

                    else -> ""
                }
                i = end

                val parsed = parseLine(content)
                if (parsed.key != null) {
                    parsedValues[parsed.key] = parsed.value
                }
                rawLines.add(
                    RawLine(
                        content = content,
                        lineEnding = lineEnding,
                        parsedKey = parsed.key,
                        keyPrefix = parsed.keyPrefix,
                        inlineSuffix = parsed.inlineSuffix,
                    ),
                )
            }

            val defaultEnding = if (crlfCount > lfCount) "\r\n" else "\n"
            return CarPlayConfigDocument(
                rawText = rawText,
                lines = rawLines,
                defaultLineEnding = defaultEnding,
                parsedValues = parsedValues,
            )
        }

        private data class ParsedLine(
            val key: String?,
            val value: String,
            val keyPrefix: String,
            val inlineSuffix: String,
        )

        private fun parseLine(content: String): ParsedLine {
            val hashIdx = content.indexOf('#')
            val codePart = if (hashIdx >= 0) content.substring(0, hashIdx) else content
            val trimmedCode = codePart.trim()
            if (trimmedCode.isEmpty()) {
                return ParsedLine(null, "", "", "")
            }
            val eqIdx = codePart.indexOf('=')
            if (eqIdx < 0) {
                return ParsedLine(null, "", "", "")
            }
            val key = codePart.substring(0, eqIdx).trim()
            if (key.isEmpty()) {
                return ParsedLine(null, "", "", "")
            }

            // Preserve everything up to the start of the value token, and trailing whitespace + inline comment after it.
            val afterEq = codePart.substring(eqIdx + 1)
            val valTrimStart = afterEq.indexOfFirst { it != ' ' && it != '\t' }
            val valueStartInContent = if (valTrimStart >= 0) eqIdx + 1 + valTrimStart else codePart.length
            val valueTrimEndRel = afterEq.indexOfLast { it != ' ' && it != '\t' }
            val valueEndInContent = if (valueTrimEndRel >= 0) eqIdx + 1 + valueTrimEndRel + 1 else valueStartInContent

            val value = content.substring(valueStartInContent, valueEndInContent)
            val keyPrefix = content.substring(0, valueStartInContent)
            val inlineSuffix = content.substring(valueEndInContent)
            return ParsedLine(
                key = key,
                value = value,
                keyPrefix = keyPrefix,
                inlineSuffix = inlineSuffix,
            )
        }

        fun normalizeBool(value: String): String? = when (value.trim()) {
            "1", "true", "TRUE", "yes", "YES", "on", "ON" -> "1"
            "0", "false", "FALSE", "no", "NO", "off", "OFF" -> "0"
            else -> null
        }

        /**
         * Validates edited values against `src/platform/safe_mode.cpp` and `src/platform/mfi_i2c.cpp` rules.
         * Returns a map of key -> error message (empty map means all valid).
         */
        fun validate(editedValues: Map<String, String>): Map<String, String> {
            val errors = LinkedHashMap<String, String>()
            for (spec in KNOWN_SPECS) {
                val value = editedValues[spec.key] ?: continue
                when (val t = spec.type) {
                    is ConfigFieldType.BoolToggle -> {
                        if (normalizeBool(value) == null) {
                            errors[spec.key] = "Expected 0 or 1"
                        }
                    }

                    is ConfigFieldType.OptionalBool -> {
                        if (value.isNotEmpty() && normalizeBool(value) == null) {
                            errors[spec.key] = "Expected auto (empty), 0, or 1"
                        }
                    }

                    is ConfigFieldType.Choice -> {
                        if (value !in t.options) {
                            errors[spec.key] = "Expected one of: ${t.options.joinToString(", ")}"
                        }
                    }

                    is ConfigFieldType.IntRange -> {
                        val n = value.toIntOrNull()
                        if (n == null || n < t.min || n > t.max) {
                            errors[spec.key] = "Must be an integer between ${t.min} and ${t.max}"
                        }
                    }

                    is ConfigFieldType.Text -> {
                        if (value.length > t.maxLength) {
                            errors[spec.key] = "Maximum ${t.maxLength} characters"
                        } else if (t.asciiPrintableOnly && value.any { it.code < 0x20 || it.code > 0x7E }) {
                            errors[spec.key] = "Printable ASCII characters only"
                        } else if (value.contains('#')) {
                            // carplay.conf treats '#' as the start of a comment, so the rest would be lost.
                            errors[spec.key] = "'#' is not allowed (it starts a comment in carplay.conf)"
                        } else if (value != value.trim()) {
                            errors[spec.key] = "No leading or trailing spaces (carplayd trims them)"
                        } else if (t.isMfiSpec && value.isNotEmpty()) {
                            val mfiErr = validateMfiI2cSpec(value)
                            if (mfiErr != null) {
                                errors[spec.key] = mfiErr
                            }
                        }
                    }
                }
            }
            return errors
        }

        /**
         * Matches `parseMfiI2cSpec` in `src/platform/mfi_i2c.cpp:232-270`.
         */
        fun validateMfiI2cSpec(spec: String): String? {
            if (spec.isEmpty()) return null
            if (spec.any { it == '\n' || it == '\r' || it == '\t' || it == ' ' }) {
                return "No spaces or control characters allowed"
            }
            val colon = spec.lastIndexOf(':')
            val path = if (colon >= 0) spec.substring(0, colon) else spec
            if (path.isEmpty() || !path.startsWith('/')) {
                return "Expected device path like /dev/i2c-0 or /dev/i2c-0:0x10"
            }
            if (colon >= 0) {
                val addrStr = spec.substring(colon + 1)
                if (addrStr.isEmpty() || addrStr.startsWith('-') || addrStr.startsWith('+')) {
                    return "Invalid I2C address after ':'"
                }
                val parsed = when {
                    addrStr.startsWith("0x", ignoreCase = true) ->
                        addrStr.substring(2).toIntOrNull(16)
                    else -> addrStr.toIntOrNull(10)
                }
                if (parsed == null || parsed !in 0x01..0x7F) {
                    return "I2C address must be 7-bit 0x01..0x7f (typically 0x10 or 0x11)"
                }
            }
            return null
        }

        /**
         * Produces a minimal line-by-line diff (LCS) for the user confirmation dialog before saving.
         */
        fun computeDiff(before: String, after: String): String {
            if (before == after) return "(no changes)"
            val oldLines = if (before.isEmpty()) emptyList() else before.split("\n").map { it.trimEnd('\r') }
            val newLines = if (after.isEmpty()) emptyList() else after.split("\n").map { it.trimEnd('\r') }

            val n = oldLines.size
            val m = newLines.size
            val dp = Array(n + 1) { IntArray(m + 1) }
            for (i in n - 1 downTo 0) {
                for (j in m - 1 downTo 0) {
                    dp[i][j] = if (oldLines[i] == newLines[j]) {
                        dp[i + 1][j + 1] + 1
                    } else {
                        maxOf(dp[i + 1][j], dp[i][j + 1])
                    }
                }
            }

            val sb = StringBuilder()
            sb.appendLine("--- $REMOTE_PATH (current)")
            sb.appendLine("+++ $REMOTE_PATH (new)")

            var i = 0
            var j = 0
            while (i < n && j < m) {
                when {
                    oldLines[i] == newLines[j] -> {
                        i++
                        j++
                    }
                    dp[i + 1][j] >= dp[i][j + 1] -> {
                        sb.appendLine("- ${oldLines[i]}")
                        i++
                    }
                    else -> {
                        sb.appendLine("+ ${newLines[j]}")
                        j++
                    }
                }
            }
            while (i < n) {
                sb.appendLine("- ${oldLines[i]}")
                i++
            }
            while (j < m) {
                sb.appendLine("+ ${newLines[j]}")
                j++
            }
            return sb.toString().trimEnd()
        }
    }
}
