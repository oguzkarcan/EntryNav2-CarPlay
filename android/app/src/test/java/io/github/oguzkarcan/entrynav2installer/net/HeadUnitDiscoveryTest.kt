package io.github.oguzkarcan.entrynav2installer.net

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.atomic.AtomicInteger

class HeadUnitDiscoveryTest {
    private val sampleArpTable = """
        IP address       HW type     Flags       HW address            Mask     Device
        192.168.1.1      0x1         0x2         aa:bb:cc:dd:ee:01     *        wlan0
        192.168.42.99    0x1         0x0         00:00:00:00:00:00     *        eth0
        192.168.42.44    0x1         0x2         aa:bb:cc:dd:ee:44     *        eth0
        192.168.42.129   0x1         0x2         aa:bb:cc:dd:ee:ff     *        eth0
        192.168.42.55    0x1         0x6         aa:bb:cc:dd:ee:55     *        eth0
        10.0.0.5         0x1         0x2         aa:bb:cc:dd:ee:05     *        usb0
    """.trimIndent()

    @Test
    fun parseArpNeighboursFiltersByInterfaceFlagsAndMac() {
        val neighbours = HeadUnitDiscovery.parseArpNeighbours(
            arpTableContent = sampleArpTable,
            interfaceName = "eth0",
            excludeIpv4 = "192.168.42.129",
        )
        assertEquals(listOf("192.168.42.44", "192.168.42.55"), neighbours)
    }

    @Test
    fun discoveryPlanOrdersDefaultThenArpThenBoundedSlash24() {
        val plan = HeadUnitDiscovery.buildDiscoveryPlan(
            interfaceName = "eth0",
            localIpv4 = "192.168.42.129",
            arpTableContent = sampleArpTable,
        )

        assertEquals(listOf("169.254.1.0"), plan.tier1Default)
        assertEquals(listOf("192.168.42.44", "192.168.42.55"), plan.tier2ArpNeighbours)

        // /24 has 254 usable host addresses (.1..254), minus local (.129) and 2 ARP entries (.44, .55) = 251
        assertEquals(251, plan.tier3SubnetScan.size)
        assertTrue(plan.tier3SubnetScan.all { it.startsWith("192.168.42.") })
        assertFalse("192.168.42.129" in plan.orderedCandidates)
        assertFalse("192.168.42.0" in plan.orderedCandidates)
        assertFalse("192.168.42.255" in plan.orderedCandidates)

        // Overall ordering check and no duplicates
        val all = plan.orderedCandidates
        assertEquals("169.254.1.0", all[0])
        assertEquals("192.168.42.44", all[1])
        assertEquals("192.168.42.55", all[2])
        assertEquals("192.168.42.1", all[3])
        assertEquals(all.size, all.toSet().size)
    }

    @Test
    fun boundedSlash24NeverExceeds254HostsEvenOnApipaSlash16() {
        val hosts = HeadUnitDiscovery.buildBoundedSlash24Hosts("169.254.1.10")
        assertTrue(hosts.size <= HeadUnitDiscovery.MAX_SUBNET_HOSTS)
        assertEquals(253, hosts.size) // 1..254 excluding .10
        assertTrue(hosts.all { it.startsWith("169.254.1.") })
        assertFalse("169.254.1.10" in hosts)
        assertFalse("169.254.2.1" in hosts)

        val plan = HeadUnitDiscovery.buildDiscoveryPlan(
            interfaceName = "eth0",
            localIpv4 = "169.254.1.10",
            arpTableContent = "",
        )
        assertEquals(listOf("169.254.1.0"), plan.tier1Default)
        assertTrue(plan.tier2ArpNeighbours.isEmpty())
        assertTrue(plan.tier3SubnetScan.size <= HeadUnitDiscovery.MAX_SUBNET_HOSTS)
    }

    @Test(expected = IllegalArgumentException::class)
    fun refusesToBuildPlanForWifiInterface() {
        HeadUnitDiscovery.buildDiscoveryPlan(
            interfaceName = "wlan0",
            localIpv4 = "192.168.1.50",
            arpTableContent = sampleArpTable,
        )
    }

    @Test(expected = IllegalArgumentException::class)
    fun refusesToBuildPlanForCellularInterface() {
        HeadUnitDiscovery.buildDiscoveryPlan(
            interfaceName = "rmnet_data0",
            localIpv4 = "10.0.0.5",
            arpTableContent = "",
        )
    }

    @Test
    fun executePlanStopsAfterDefaultHostWhenSshBannerFound() = runTest {
        val plan = HeadUnitDiscovery.buildDiscoveryPlan(
            interfaceName = "eth0",
            localIpv4 = "192.168.42.129",
            arpTableContent = sampleArpTable,
        )
        val probed = mutableListOf<String>()
        val result = HeadUnitDiscovery.executePlan(plan) { host, _ ->
            probed.add(host)
            if (host == "169.254.1.0") "SSH-2.0-OpenSSH_7.2" else null
        }

        assertNotNull(result)
        assertEquals("169.254.1.0", result!!.host)
        assertEquals(DiscoveryTier.DEFAULT_HOST, result.tier)
        assertEquals("SSH-2.0-OpenSSH_7.2", result.banner)
        assertEquals(listOf("169.254.1.0"), probed)
    }

    @Test
    fun executePlanFindsArpNeighbourBeforeScanningSubnetAndIgnoresNonSshBanners() = runTest {
        val plan = HeadUnitDiscovery.buildDiscoveryPlan(
            interfaceName = "eth0",
            localIpv4 = "192.168.42.129",
            arpTableContent = sampleArpTable,
        )
        val probed = mutableListOf<String>()
        val result = HeadUnitDiscovery.executePlan(plan) { host, _ ->
            synchronized(probed) { probed.add(host) }
            when (host) {
                "192.168.42.44" -> "HTTP/1.1 200 OK" // Not SSH
                "192.168.42.55" -> "SSH-2.0-dropbear_2019.78"
                else -> null
            }
        }

        assertNotNull(result)
        assertEquals("192.168.42.55", result!!.host)
        assertEquals(DiscoveryTier.ARP_NEIGHBOUR, result.tier)
        // Subnet tier must not have been probed
        assertTrue(probed.none { it in plan.tier3SubnetScan })
    }

    @Test
    fun executePlanRespectsParallelismCapAndIsCancellable() = runTest {
        val plan = HeadUnitDiscovery.buildDiscoveryPlan(
            interfaceName = "eth0",
            localIpv4 = "192.168.42.129",
            arpTableContent = "",
        )
        val inFlight = AtomicInteger(0)
        val peakInFlight = AtomicInteger(0)

        val result = HeadUnitDiscovery.executePlan(
            plan = plan,
            maxParallelism = HeadUnitDiscovery.MAX_PARALLEL_PROBES,
        ) { host, _ ->
            val current = inFlight.incrementAndGet()
            peakInFlight.accumulateAndGet(current, Math::max)
            try {
                delay(5)
                if (host == "192.168.42.200") "SSH-2.0-OpenSSH_6.7" else null
            } finally {
                inFlight.decrementAndGet()
            }
        }

        assertNotNull(result)
        assertEquals("192.168.42.200", result!!.host)
        assertEquals(DiscoveryTier.SUBNET_SCAN, result.tier)
        assertTrue("Peak concurrency ${peakInFlight.get()} exceeded 32", peakInFlight.get() <= 32)

        // Verify cancellation propagates cleanly
        var cancelled = false
        val job = launch {
            try {
                HeadUnitDiscovery.executePlan(plan) { _, _ ->
                    delay(1_000)
                    null
                }
            } catch (_: CancellationException) {
                cancelled = true
            }
        }
        delay(20)
        job.cancel()
        job.join()
        assertTrue(cancelled)
    }

    @Test
    fun executePlanReturnsNullWhenNoSshBannerResponds() = runTest {
        val plan = DiscoveryPlan(
            interfaceName = "eth0",
            localIpv4 = "192.168.42.129",
            tier1Default = listOf("169.254.1.0"),
            tier2ArpNeighbours = listOf("192.168.42.20"),
            tier3SubnetScan = listOf("192.168.42.1", "192.168.42.2"),
        )
        val result = HeadUnitDiscovery.executePlan(plan) { _, _ -> null }
        assertNull(result)
    }
}
