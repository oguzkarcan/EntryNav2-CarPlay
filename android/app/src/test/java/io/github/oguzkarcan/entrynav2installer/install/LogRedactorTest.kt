package io.github.oguzkarcan.entrynav2installer.install

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class LogRedactorTest {
    @Test
    fun redactsSensitiveFieldsWhilePreservingLinkLocalIps() {
        val sample = """
            Connected to root@169.254.1.0 from 169.254.1.10
            Wi-Fi IP: 192.168.1.42, WAN: 203.0.113.9, loopback: 127.0.0.1
            BT MAC: AA:BB:CC:DD:EE:FF  wlan0: 11-22-33-44-55-66
            VIN: WBA1A110X0J123456
            saved Lockdown pairing record for 00008110-001A2B3C4D5E6F78
            SerialNumber=C02XYZ123456
            password=supersecret
        """.trimIndent()

        val redacted = LogRedactor.redact(sample)
        assertTrue(redacted.contains("169.254.1.0"))
        assertTrue(redacted.contains("169.254.1.10"))
        assertTrue(redacted.contains("127.0.0.1"))
        assertFalse(redacted.contains("192.168.1.42"))
        assertFalse(redacted.contains("203.0.113.9"))
        assertFalse(redacted.contains("AA:BB:CC:DD:EE:FF"))
        assertFalse(redacted.contains("11-22-33-44-55-66"))
        assertFalse(redacted.contains("WBA1A110X0J123456"))
        assertFalse(redacted.contains("00008110-001A2B3C4D5E6F78"))
        assertFalse(redacted.contains("C02XYZ123456"))
        assertFalse(redacted.contains("supersecret"))
    }
}
