package io.github.oguzkarcan.entrynav2installer.install

enum class CompatLevel {
    OK,
    INFO,
    WARN,
    BLOCK,
}

data class CompatItem(
    val level: CompatLevel,
    val key: String,
    val detail: String,
    val rawLine: String,
)

data class CompatResult(
    val items: List<CompatItem>,
    val blockingItems: List<CompatItem>,
    val wirelessOnlyWarnings: List<CompatItem>,
    val warningItems: List<CompatItem>,
) {
    val isBlocked: Boolean get() = blockingItems.isNotEmpty()
    val hasWarnings: Boolean get() = warningItems.isNotEmpty() || wirelessOnlyWarnings.isNotEmpty()
}

/**
 * Parses `@ok|key|detail`, `@info|key|detail`, `@warn|key|detail` and `@block|key|detail`
 * lines printed by `carplayd --compat` and `aa-supervisor --compat`.
 */
object CompatParser {
    private val WIRELESS_ONLY_KEYS = setOf("alps", "uuid", "spp")

    fun parse(
        output: String,
        allowAndroidAutoWirelessOnlyException: Boolean = false,
    ): CompatResult {
        val items = mutableListOf<CompatItem>()
        val blocking = mutableListOf<CompatItem>()
        val wirelessWarnings = mutableListOf<CompatItem>()
        val warnings = mutableListOf<CompatItem>()

        output.lineSequence().forEach { raw ->
            val line = raw.trim()
            if (!line.startsWith("@")) return@forEach
            val firstPipe = line.indexOf('|')
            if (firstPipe <= 1) return@forEach
            val tag = line.substring(1, firstPipe).lowercase()
            val level = when (tag) {
                "ok" -> CompatLevel.OK
                "info" -> CompatLevel.INFO
                "warn" -> CompatLevel.WARN
                "block" -> CompatLevel.BLOCK
                else -> return@forEach
            }
            val rest = line.substring(firstPipe + 1)
            val secondPipe = rest.indexOf('|')
            val key: String
            val detail: String
            if (secondPipe >= 0) {
                key = rest.substring(0, secondPipe).trim()
                detail = rest.substring(secondPipe + 1).trim()
            } else {
                key = rest.trim()
                detail = ""
            }
            val item = CompatItem(level = level, key = key, detail = detail, rawLine = line)
            items.add(item)

            when (level) {
                CompatLevel.WARN -> warnings.add(item)
                CompatLevel.BLOCK -> {
                    if (allowAndroidAutoWirelessOnlyException && isWirelessOnlyException(item)) {
                        wirelessWarnings.add(item)
                    } else {
                        blocking.add(item)
                    }
                }
                CompatLevel.OK, CompatLevel.INFO -> Unit
            }
        }

        return CompatResult(
            items = items,
            blockingItems = blocking,
            wirelessOnlyWarnings = wirelessWarnings,
            warningItems = warnings,
        )
    }

    private fun isWirelessOnlyException(item: CompatItem): Boolean {
        val keyLower = item.key.lowercase()
        val detailLower = item.detail.lowercase()
        return keyLower in WIRELESS_ONLY_KEYS && detailLower.contains("wireless only")
    }
}
