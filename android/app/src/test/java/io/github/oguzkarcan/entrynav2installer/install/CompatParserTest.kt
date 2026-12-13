package io.github.oguzkarcan.entrynav2installer.install

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class CompatParserTest {
    @Test
    fun parsesAllLevelsAndBlocksOnAnyBlockLine() {
        val output = """
            @ok|libxsvideo|dlopen ok
            @info|mfi|disabled
            @warn|ap|wlan0 idle
            @block|hmi_abi|missing symbol
        """.trimIndent()

        val result = CompatParser.parse(output, allowAndroidAutoWirelessOnlyException = false)
        assertEquals(4, result.items.size)
        assertTrue(result.isBlocked)
        assertEquals(1, result.blockingItems.size)
        assertEquals("hmi_abi", result.blockingItems[0].key)
        assertEquals(1, result.warningItems.size)
    }

    @Test
    fun androidAutoWirelessOnlyExceptionDowngradesAlpsUuidSppToWarning() {
        val output = """
            @ok|libxsvideo|loaded
            @block|alps|wireless only: symbol missing
            @block|uuid|wireless only: not present
            @block|spp|wireless only: no slot
        """.trimIndent()

        // Android Auto allows install with warning for these wireless-only blocks
        val aaResult = CompatParser.parse(output, allowAndroidAutoWirelessOnlyException = true)
        assertFalse(aaResult.isBlocked)
        assertEquals(0, aaResult.blockingItems.size)
        assertEquals(3, aaResult.wirelessOnlyWarnings.size)
        assertTrue(aaResult.hasWarnings)

        // CarPlay does NOT apply the Android Auto exception
        val cpResult = CompatParser.parse(output, allowAndroidAutoWirelessOnlyException = false)
        assertTrue(cpResult.isBlocked)
        assertEquals(3, cpResult.blockingItems.size)
    }

    @Test
    fun androidAutoStillBlocksNonWirelessOnlyOrOtherKeys() {
        val missingDetail = "@block|alps|fatal init error"
        val res1 = CompatParser.parse(missingDetail, allowAndroidAutoWirelessOnlyException = true)
        assertTrue(res1.isBlocked)

        val coreBlock = """
            @block|spp|wireless only
            @block|libdrm|device missing
        """.trimIndent()
        val res2 = CompatParser.parse(coreBlock, allowAndroidAutoWirelessOnlyException = true)
        assertTrue(res2.isBlocked)
        assertEquals(1, res2.blockingItems.size)
        assertEquals("libdrm", res2.blockingItems[0].key)
        assertEquals(1, res2.wirelessOnlyWarnings.size)
    }
}
