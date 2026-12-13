package io.github.oguzkarcan.entrynav2installer.net

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive
import kotlinx.coroutines.joinAll
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withPermit
import kotlinx.coroutines.withContext
import java.io.BufferedInputStream
import java.io.File
import java.io.IOException
import java.net.InetSocketAddress
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import javax.net.SocketFactory

enum class DiscoveryTier(val label: String) {
    DEFAULT_HOST("default 169.254.1.0"),
    ARP_NEIGHBOUR("ARP neighbour"),
    SUBNET_SCAN("/24 subnet scan"),
}

data class DiscoveryPlan(
    val interfaceName: String,
    val localIpv4: String,
    val tier1Default: List<String>,
    val tier2ArpNeighbours: List<String>,
    val tier3SubnetScan: List<String>,
) {
    val orderedCandidates: List<String>
        get() = tier1Default + tier2ArpNeighbours + tier3SubnetScan
}

data class DiscoveryProgress(
    val tier: DiscoveryTier,
    val probedCount: Int,
    val totalCount: Int,
    val detail: String,
)

data class DiscoveredHeadUnit(
    val host: String,
    val port: Int,
    val banner: String,
    val tier: DiscoveryTier,
)

/**
 * Discovers a BMW HU_ENTRYNAV2 SSH endpoint strictly over the active ENET or
 * Android Ethernet-tethering interface. Never scans Wi-Fi, cellular, or VPN networks.
 *
 * Probe order:
 * 1. `169.254.1.0` (standard ENET link-local head unit address)
 * 2. Active neighbours / DHCP leases on the ENET/tether interface from `/proc/net/arp`
 * 3. Bounded `/24` scan of the active interface's subnet (max 254 hosts, 300 ms timeout,
 *    32 parallel probes, cancellable)
 */
object HeadUnitDiscovery {
    const val MAX_SUBNET_HOSTS = 254
    const val DEFAULT_PROBE_TIMEOUT_MS = 300
    const val MAX_PARALLEL_PROBES = 32
    private const val PROC_NET_ARP = "/proc/net/arp"

    /**
     * Parses `/proc/net/arp` and returns complete IPv4 neighbours strictly matching [interfaceName].
     */
    fun parseArpNeighbours(
        arpTableContent: String,
        interfaceName: String,
        excludeIpv4: String? = null,
    ): List<String> {
        if (interfaceName.isBlank()) return emptyList()
        val result = LinkedHashSet<String>()
        arpTableContent.lineSequence().forEachIndexed { idx, rawLine ->
            val line = rawLine.trim()
            if (line.isEmpty() || (idx == 0 && line.startsWith("IP", ignoreCase = true))) {
                return@forEachIndexed
            }
            val cols = line.split(Regex("\\s+"))
            if (cols.size < 6) return@forEachIndexed
            val ip = cols[0]
            val flags = cols[2]
            val hwAddr = cols[3]
            val device = cols[5]

            if (device != interfaceName) return@forEachIndexed
            if (!CarNetworkDiagnostics.isUsableIpv4(ip)) return@forEachIndexed
            if (ip == excludeIpv4) return@forEachIndexed
            if (hwAddr == "00:00:00:00:00:00") return@forEachIndexed

            // ATF_COM (0x2) indicates a completed ARP entry; skip incomplete (0x0) entries.
            val flagsInt = flags.removePrefix("0x").removePrefix("0X").toIntOrNull(16) ?: 0
            if ((flagsInt and 0x2) == 0) return@forEachIndexed

            result.add(ip)
        }
        return result.toList()
    }

    /**
     * Generates the bounded `/24` host list (`.1`..`.254`, max 254 hosts) for [localIpv4],
     * excluding [localIpv4] itself. Even if the interface is `/16` (e.g. `169.254.x.x/16`),
     * scanning is strictly capped to the local `/24` block.
     */
    fun buildBoundedSlash24Hosts(localIpv4: String): List<String> {
        if (!CarNetworkDiagnostics.isUsableIpv4(localIpv4)) return emptyList()
        val parts = localIpv4.trim().split('.')
        if (parts.size != 4) return emptyList()
        val prefix = "${parts[0]}.${parts[1]}.${parts[2]}"
        val hosts = ArrayList<String>(MAX_SUBNET_HOSTS)
        for (lastOctet in 1..MAX_SUBNET_HOSTS) {
            val candidate = "$prefix.$lastOctet"
            if (candidate != localIpv4) {
                hosts.add(candidate)
            }
        }
        return hosts
    }

    /**
     * Builds the ordered, deduplicated 3-tier candidate plan for an ENET/tether interface.
     * Throws [IllegalArgumentException] if [interfaceName] does not look like an ENET/tether interface.
     */
    fun buildDiscoveryPlan(
        interfaceName: String,
        localIpv4: String,
        arpTableContent: String,
        defaultHost: String = CarNetworkDiagnostics.DEFAULT_CAR_HOST,
    ): DiscoveryPlan {
        require(CarNetworkDiagnostics.looksLikeEthernetInterfaceName(interfaceName)) {
            "Refusing to scan non-Ethernet interface '$interfaceName'."
        }
        require(CarNetworkDiagnostics.isUsableIpv4(localIpv4)) {
            "Local interface '$interfaceName' has no usable IPv4 address."
        }

        val seen = HashSet<String>()
        seen.add(localIpv4)

        val tier1 = buildList {
            if (CarNetworkDiagnostics.isUsableIpv4(defaultHost) && seen.add(defaultHost)) {
                add(defaultHost)
            }
        }

        val tier2 = parseArpNeighbours(
            arpTableContent = arpTableContent,
            interfaceName = interfaceName,
            excludeIpv4 = localIpv4,
        ).filter { seen.add(it) }

        val tier3 = buildBoundedSlash24Hosts(localIpv4)
            .take(MAX_SUBNET_HOSTS)
            .filter { seen.add(it) }

        return DiscoveryPlan(
            interfaceName = interfaceName,
            localIpv4 = localIpv4,
            tier1Default = tier1,
            tier2ArpNeighbours = tier2,
            tier3SubnetScan = tier3,
        )
    }

    fun readSystemArpTable(): String = runCatching {
        val file = File(PROC_NET_ARP)
        if (file.canRead()) file.readText(Charsets.UTF_8) else ""
    }.getOrDefault("")

    /**
     * Connects to [host]:[port] through [socketFactory] and reads the initial SSH banner line
     * (RFC 4253 `SSH-...`). Returns the trimmed banner if valid, or `null` otherwise.
     */
    suspend fun probeSshBanner(
        socketFactory: SocketFactory,
        host: String,
        port: Int,
        timeoutMs: Int = DEFAULT_PROBE_TIMEOUT_MS,
    ): String? = withContext(Dispatchers.IO) {
        try {
            socketFactory.createSocket().use { socket ->
                socket.soTimeout = timeoutMs
                socket.connect(InetSocketAddress(host, port), timeoutMs)
                val input = BufferedInputStream(socket.getInputStream())
                val buf = ByteArray(256)
                val read = input.read(buf)
                if (read <= 0) return@withContext null
                val firstLine = String(buf, 0, read, Charsets.US_ASCII)
                    .lineSequence()
                    .firstOrNull()
                    ?.trim()
                    .orEmpty()
                if (firstLine.startsWith("SSH-")) firstLine else null
            }
        } catch (_: IOException) {
            null
        }
    }

    /**
     * Executes [plan] strictly tier-by-tier (Tier 1 -> Tier 2 -> Tier 3), returning the first host
     * that answers with an `SSH-...` banner. Cancels remaining probes as soon as a banner is found
     * or when the caller's coroutine is cancelled.
     */
    suspend fun executePlan(
        plan: DiscoveryPlan,
        port: Int = CarNetworkDiagnostics.DEFAULT_CAR_PORT,
        maxParallelism: Int = MAX_PARALLEL_PROBES,
        onProgress: (DiscoveryProgress) -> Unit = {},
        probeBanner: suspend (host: String, port: Int) -> String?,
    ): DiscoveredHeadUnit? {
        val total = plan.orderedCandidates.size
        val probed = AtomicInteger(0)

        val tiers = listOf(
            DiscoveryTier.DEFAULT_HOST to plan.tier1Default,
            DiscoveryTier.ARP_NEIGHBOUR to plan.tier2ArpNeighbours,
            DiscoveryTier.SUBNET_SCAN to plan.tier3SubnetScan,
        )

        for ((tier, hosts) in tiers) {
            if (hosts.isEmpty()) continue
            val found = probeTier(
                tier = tier,
                hosts = hosts,
                port = port,
                maxParallelism = maxParallelism.coerceIn(1, MAX_PARALLEL_PROBES),
                probedCounter = probed,
                totalCount = total,
                onProgress = onProgress,
                probeBanner = probeBanner,
            )
            if (found != null) return found
        }
        return null
    }

    private suspend fun probeTier(
        tier: DiscoveryTier,
        hosts: List<String>,
        port: Int,
        maxParallelism: Int,
        probedCounter: AtomicInteger,
        totalCount: Int,
        onProgress: (DiscoveryProgress) -> Unit,
        probeBanner: suspend (host: String, port: Int) -> String?,
    ): DiscoveredHeadUnit? = coroutineScope {
        val semaphore = Semaphore(maxParallelism)
        val winner = AtomicReference<DiscoveredHeadUnit?>(null)
        val tierJob = Job(coroutineContext[Job])

        onProgress(
            DiscoveryProgress(
                tier = tier,
                probedCount = probedCounter.get(),
                totalCount = totalCount,
                detail = "Probing ${tier.label} (${hosts.size} host(s))...",
            ),
        )

        val jobs = hosts.map { host ->
            launch(tierJob) {
                if (winner.get() != null || !isActive) return@launch
                semaphore.withPermit {
                    if (winner.get() != null) return@withPermit
                    ensureActive()
                    val banner = probeBanner(host, port)
                    val done = probedCounter.incrementAndGet()
                    if (banner != null && banner.startsWith("SSH-")) {
                        val discovered = DiscoveredHeadUnit(
                            host = host,
                            port = port,
                            banner = banner,
                            tier = tier,
                        )
                        if (winner.compareAndSet(null, discovered)) {
                            onProgress(
                                DiscoveryProgress(
                                    tier = tier,
                                    probedCount = done,
                                    totalCount = totalCount,
                                    detail = "Found $host ($banner)",
                                ),
                            )
                            tierJob.cancel()
                        }
                    } else if (done == totalCount || done % 8 == 0 || tier != DiscoveryTier.SUBNET_SCAN) {
                        onProgress(
                            DiscoveryProgress(
                                tier = tier,
                                probedCount = done,
                                totalCount = totalCount,
                                detail = "Scanning ${tier.label} ($done/$totalCount)...",
                            ),
                        )
                    }
                }
            }
        }

        try {
            jobs.joinAll()
        } catch (e: CancellationException) {
            tierJob.cancel()
            throw e
        } finally {
            tierJob.complete()
        }

        coroutineContext.ensureActive()
        winner.get()
    }

    /**
     * End-to-end discovery bound strictly to [link]. Rejects non-ENET/non-tether links.
     */
    suspend fun discoverOnCarLink(
        link: CarLink,
        port: Int = CarNetworkDiagnostics.DEFAULT_CAR_PORT,
        timeoutMs: Int = DEFAULT_PROBE_TIMEOUT_MS,
        arpTableContent: String = readSystemArpTable(),
        onProgress: (DiscoveryProgress) -> Unit = {},
    ): DiscoveredHeadUnit? {
        require(
            link.method == CarConnectionMethod.ETHERNET_NETWORK ||
                link.method == CarConnectionMethod.ETHERNET_TETHERING,
        ) {
            "Auto-discovery only runs on ENET or Ethernet-tethering links."
        }
        val plan = buildDiscoveryPlan(
            interfaceName = link.interfaceName,
            localIpv4 = link.localIpv4,
            arpTableContent = arpTableContent,
        )
        return executePlan(
            plan = plan,
            port = port,
            maxParallelism = MAX_PARALLEL_PROBES,
            onProgress = onProgress,
            probeBanner = { host, p ->
                probeSshBanner(
                    socketFactory = link.socketFactory,
                    host = host,
                    port = p,
                    timeoutMs = timeoutMs,
                )
            },
        )
    }
}
