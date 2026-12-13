package io.github.oguzkarcan.entrynav2installer.net

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class CarNetworkDiagnosticsTest {
    @Test
    fun linkLocalDetectionMatchesApipaRange() {
        assertTrue(CarNetworkDiagnostics.isLinkLocalIpv4("169.254.1.0"))
        assertTrue(CarNetworkDiagnostics.isLinkLocalIpv4("169.254.42.199"))
        assertFalse(CarNetworkDiagnostics.isLinkLocalIpv4("192.168.1.10"))
        assertFalse(CarNetworkDiagnostics.isLinkLocalIpv4("169.253.1.1"))
        assertFalse(CarNetworkDiagnostics.isLinkLocalIpv4("169.254.999.1"))
        assertFalse(CarNetworkDiagnostics.isLinkLocalIpv4(null))
        assertFalse(CarNetworkDiagnostics.isLinkLocalIpv4(""))
    }

    @Test
    fun classifyReportsNoAdapterWhenOnlyWifiPresent() {
        val wifi = NetworkSummary(
            interfaceName = "wlan0",
            transports = listOf("WIFI"),
            ipv4Addresses = listOf("192.168.1.50"),
            ipv6Addresses = emptyList(),
            hasInternet = true,
            isValidated = true,
            isEthernet = false,
        )
        val diag = CarNetworkDiagnostics.classifyEthernet(listOf(wifi), emptyList())
        assertEquals(EthernetLinkState.NO_ADAPTER, diag.state)
        assertNull(diag.ipv4Address)
    }

    @Test
    fun classifyReportsLinkUpNoIpv4WhenEthernetHasNoAddress() {
        val eth = NetworkSummary(
            interfaceName = "eth0",
            transports = listOf("ETHERNET"),
            ipv4Addresses = emptyList(),
            ipv6Addresses = listOf("fe80::1"),
            hasInternet = false,
            isValidated = false,
            isEthernet = true,
        )
        val diag = CarNetworkDiagnostics.classifyEthernet(listOf(eth), emptyList())
        assertEquals(EthernetLinkState.LINK_UP_NO_IPV4, diag.state)
        assertEquals("eth0", diag.interfaceName)
        assertNull(diag.ipv4Address)
    }

    @Test
    fun classifyPrefersLinkLocalIpv4OnEthernet() {
        val eth = NetworkSummary(
            interfaceName = "eth0",
            transports = listOf("ETHERNET"),
            ipv4Addresses = listOf("10.0.0.5", "169.254.1.10"),
            ipv6Addresses = emptyList(),
            hasInternet = false,
            isValidated = false,
            isEthernet = true,
        )
        val diag = CarNetworkDiagnostics.classifyEthernet(listOf(eth), emptyList())
        assertEquals(EthernetLinkState.READY, diag.state)
        assertEquals("169.254.1.10", diag.ipv4Address)
        assertTrue(diag.isLinkLocal)
    }

    @Test
    fun classifyFallsBackToRawUpEthInterfaceWhenAndroidOmitsLinkProperties() {
        val raw = RawInterfaceInfo(name = "eth0", isUp = true, ipv4Addresses = emptyList())
        val diag = CarNetworkDiagnostics.classifyEthernet(emptyList(), listOf(raw))
        assertEquals(EthernetLinkState.LINK_UP_NO_IPV4, diag.state)
        assertEquals("eth0", diag.interfaceName)
    }
}
