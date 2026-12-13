package io.github.oguzkarcan.entrynav2installer.release

import java.io.File
import java.io.FileInputStream
import java.security.MessageDigest

data class ChecksumEntry(
    val sha256: String,
    val fileName: String?,
)

sealed class ChecksumVerification {
    data class Verified(val sha256: String) : ChecksumVerification()
    data class Mismatch(val expected: String, val actual: String) : ChecksumVerification()
    data class MissingExpected(val reason: String) : ChecksumVerification()
}

/**
 * Parses `SHA256SUMS` and `*.sha256` files and verifies local files against SHA-256 digests.
 */
object ChecksumFiles {
    private val LINE_WITH_NAME = Regex("""^([0-9a-fA-F]{64})\s+\*?(.+?)\s*$""")
    private val BARE_HASH = Regex("""^([0-9a-fA-F]{64})$""")

    fun parse(content: String): List<ChecksumEntry> {
        val entries = mutableListOf<ChecksumEntry>()
        content.lineSequence().forEach { raw ->
            val line = raw.trim()
            if (line.isEmpty() || line.startsWith("#")) return@forEach

            val named = LINE_WITH_NAME.matchEntire(line)
            if (named != null) {
                val hash = named.groupValues[1].lowercase()
                val rawName = named.groupValues[2].trim()
                val normalizedName = rawName.removePrefix("./").substringAfterLast('/')
                entries.add(ChecksumEntry(sha256 = hash, fileName = normalizedName))
                return@forEach
            }

            val bare = BARE_HASH.matchEntire(line)
            if (bare != null) {
                entries.add(ChecksumEntry(sha256 = bare.groupValues[1].lowercase(), fileName = null))
            }
        }
        return entries
    }

    fun findExpectedSha256(content: String, targetFileName: String): String? {
        val normalizedTarget = targetFileName.removePrefix("./").substringAfterLast('/')
        val entries = parse(content)
        entries.firstOrNull { it.fileName == normalizedTarget }?.let { return it.sha256 }
        // Accept a bare single-hash .sha256 file when no filename column is present.
        if (entries.size == 1 && entries[0].fileName == null) {
            return entries[0].sha256
        }
        return null
    }

    fun sha256Hex(file: File): String {
        val digest = MessageDigest.getInstance("SHA-256")
        FileInputStream(file).use { input ->
            val buf = ByteArray(64 * 1024)
            while (true) {
                val n = input.read(buf)
                if (n <= 0) break
                digest.update(buf, 0, n)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it) }
    }

    fun verifyFile(file: File, checksumContent: String, expectedFileName: String = file.name): ChecksumVerification {
        val expected = findExpectedSha256(checksumContent, expectedFileName)
            ?: return ChecksumVerification.MissingExpected(
                "No SHA-256 entry found for '$expectedFileName' in checksum file.",
            )
        val actual = sha256Hex(file)
        return if (actual.equals(expected, ignoreCase = true)) {
            ChecksumVerification.Verified(actual.lowercase())
        } else {
            ChecksumVerification.Mismatch(expected = expected.lowercase(), actual = actual.lowercase())
        }
    }
}
