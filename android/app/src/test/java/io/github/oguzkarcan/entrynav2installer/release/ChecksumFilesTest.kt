package io.github.oguzkarcan.entrynav2installer.release

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class ChecksumFilesTest {
    @get:Rule
    val tempFolder = TemporaryFolder()

    // Real SHA256SUMS sample from oguzkarcan/EntryNav2-CarPlay v0.3.1
    private val realCarPlaySha256Sums =
        "28e73055cc9e3175b9fb2c8cb03b9e905cd54c1bc253be5bf4610a4d03108088  entrynav2-carplay-v0.3.1-armhf.tar.gz\n"

    // Real .sha256 sample from Jiraiya43/EntryNav2-Android-Auto v1.0.0
    private val realAndroidAutoSha256 =
        "789ff7b1cfdafc2ad8d1a0705bb5d33717774b706aba948ec1bb147a948559fa  entrynav2-android-auto-1.0.0-armhf.tar\n"

    @Test
    fun parsesRealCarPlaySha256SumsSample() {
        val hash = ChecksumFiles.findExpectedSha256(
            realCarPlaySha256Sums,
            "entrynav2-carplay-v0.3.1-armhf.tar.gz",
        )
        assertEquals("28e73055cc9e3175b9fb2c8cb03b9e905cd54c1bc253be5bf4610a4d03108088", hash)
    }

    @Test
    fun parsesRealAndroidAutoSha256Sample() {
        val hash = ChecksumFiles.findExpectedSha256(
            realAndroidAutoSha256,
            "entrynav2-android-auto-1.0.0-armhf.tar",
        )
        assertEquals("789ff7b1cfdafc2ad8d1a0705bb5d33717774b706aba948ec1bb147a948559fa", hash)
    }

    @Test
    fun parsesBinaryMarkerAndRelativePathsAndComments() {
        val multi = """
            # Release checksums
            AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA *./dist/other.tar.gz
            BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB  dist/entrynav2-carplay-v0.3.1-armhf.tar.gz
        """.trimIndent()

        assertEquals(
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
            ChecksumFiles.findExpectedSha256(multi, "other.tar.gz"),
        )
        assertEquals(
            "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            ChecksumFiles.findExpectedSha256(multi, "entrynav2-carplay-v0.3.1-armhf.tar.gz"),
        )
        assertNull(ChecksumFiles.findExpectedSha256(multi, "missing.tar.gz"))
    }

    @Test
    fun parsesBareSingleHashSha256File() {
        val bare = "789FF7B1CFDAFC2AD8D1A0705BB5D33717774B706ABA948EC1BB147A948559FA\n"
        assertEquals(
            "789ff7b1cfdafc2ad8d1a0705bb5d33717774b706aba948ec1bb147a948559fa",
            ChecksumFiles.findExpectedSha256(bare, "entrynav2-android-auto-1.0.0-armhf.tar"),
        )
    }

    @Test
    fun verifyFileDetectsMatchAndMismatch() {
        val file = File(tempFolder.root, "entrynav2-carplay-v0.3.1-armhf.tar.gz")
        file.writeText("entrynav2-payload", Charsets.UTF_8)
        val actualHash = ChecksumFiles.sha256Hex(file)

        val goodSums = "$actualHash  entrynav2-carplay-v0.3.1-armhf.tar.gz\n"
        val goodResult = ChecksumFiles.verifyFile(file, goodSums)
        assertTrue(goodResult is ChecksumVerification.Verified)
        assertEquals(actualHash, (goodResult as ChecksumVerification.Verified).sha256)

        val badSums = "0000000000000000000000000000000000000000000000000000000000000000  entrynav2-carplay-v0.3.1-armhf.tar.gz\n"
        val badResult = ChecksumFiles.verifyFile(file, badSums)
        assertTrue(badResult is ChecksumVerification.Mismatch)
        badResult as ChecksumVerification.Mismatch
        assertEquals("0000000000000000000000000000000000000000000000000000000000000000", badResult.expected)
        assertEquals(actualHash, badResult.actual)
    }
}
