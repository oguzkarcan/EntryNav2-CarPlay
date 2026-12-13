package io.github.oguzkarcan.entrynav2installer.net

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.io.IOException
import java.net.Inet4Address
import java.net.Inet6Address
import java.net.InetSocketAddress
import java.net.NetworkInterface
import javax.net.SocketFactory
import kotlin.coroutines.resume

data class NetworkSummary(
    val interfaceName: String,
    val transports: List<String>,
    val ipv4Addresses: List<String>,
    val ipv6Addresses: List<String>,
    val hasInternet: Boolean,
    val isValidated: Boolean,
    val isEthernet: Boolean,
)

data class RawInterfaceInfo(
    val name: String,
    val isUp: Boolean,
    val ipv4Addresses: List<String>,
)

enum class EthernetLinkState {
    NO_ADAPTER,
    LINK_UP_NO_IPV4,
    READY,
}

data class EthernetDiagnostics(
    val state: EthernetLinkState,
    val interfaceName: String?,
    val ipv4Address: String?,
    val allIpv4Addresses: List<String>,
    val isLinkLocal: Boolean,
    val allNetworks: List<NetworkSummary>,
    val rawEthernetInterfaces: List<RawInterfaceInfo>,
)

enum class TcpProbeStatus {
    NO_ETHERNET_ADAPTER,
    LINK_UP_NO_IPV4,
    TCP_UNREACHABLE,
    TCP_REACHABLE,
}

data class TcpProbeResult(
    val status: TcpProbeStatus,
    val host: String,
    val port: Int,
    val localIpv4: String?,
    val latencyMs: Long? = null,
    val detail: String,
)

/**
 * Pure-Kotlin diagnostic classification helpers (tested on JVM without Android framework).
 */
object CarNetworkDiagnostics {
    const val DEFAULT_CAR_HOST = "169.254.1.0"
    const val DEFAULT_CAR_PORT = 22
    const val DEFAULT_CAR_USER = "root"

    fun isLinkLocalIpv4(address: String?): Boolean {
        if (address.isNullOrBlank()) return false
        val parts = address.trim().split('.')
        if (parts.size != 4) return false
        val first = parts[0].toIntOrNull() ?: return false
        val second = parts[1].toIntOrNull() ?: return false
        val third = parts[2].toIntOrNull() ?: return false
        val fourth = parts[3].toIntOrNull() ?: return false
        return first == 169 && second == 254 && third in 0..255 && fourth in 0..255
    }

    fun looksLikeEthernetInterfaceName(name: String): Boolean {
        val lower = name.lowercase()
        return lower.startsWith("eth") ||
            lower.startsWith("enx") ||
            lower.startsWith("usb") ||
            lower.startsWith("rndis")
    }

    fun classifyEthernet(
        networks: List<NetworkSummary>,
        rawInterfaces: List<RawInterfaceInfo>,
    ): EthernetDiagnostics {
        val ethNet = networks.firstOrNull { it.isEthernet }
        val rawEth = rawInterfaces.filter { looksLikeEthernetInterfaceName(it.name) }

        if (ethNet != null) {
            val ipv4s = ethNet.ipv4Addresses.ifEmpty {
                rawEth.firstOrNull { it.name == ethNet.interfaceName }?.ipv4Addresses.orEmpty()
            }
            val preferredIp = ipv4s.firstOrNull { isLinkLocalIpv4(it) } ?: ipv4s.firstOrNull()
            return EthernetDiagnostics(
                state = if (preferredIp != null) EthernetLinkState.READY else EthernetLinkState.LINK_UP_NO_IPV4,
                interfaceName = ethNet.interfaceName.ifBlank { rawEth.firstOrNull()?.name },
                ipv4Address = preferredIp,
                allIpv4Addresses = ipv4s,
                isLinkLocal = isLinkLocalIpv4(preferredIp),
                allNetworks = networks,
                rawEthernetInterfaces = rawEth,
            )
        }

        val upRawEth = rawEth.firstOrNull { it.isUp }
        if (upRawEth != null) {
            val preferredIp = upRawEth.ipv4Addresses.firstOrNull { isLinkLocalIpv4(it) }
                ?: upRawEth.ipv4Addresses.firstOrNull()
            return EthernetDiagnostics(
                state = if (preferredIp != null) EthernetLinkState.READY else EthernetLinkState.LINK_UP_NO_IPV4,
                interfaceName = upRawEth.name,
                ipv4Address = preferredIp,
                allIpv4Addresses = upRawEth.ipv4Addresses,
                isLinkLocal = isLinkLocalIpv4(preferredIp),
                allNetworks = networks,
                rawEthernetInterfaces = rawEth,
            )
        }

        return EthernetDiagnostics(
            state = EthernetLinkState.NO_ADAPTER,
            interfaceName = null,
            ipv4Address = null,
            allIpv4Addresses = emptyList(),
            isLinkLocal = false,
            allNetworks = networks,
            rawEthernetInterfaces = rawEth,
        )
    }

    fun staticIpGuidance(): String =
        "Android detected the Ethernet link but did not assign a 169.254.x.x (APIPA) IPv4 address. " +
            "ENET has no DHCP server, and Android does not allow apps to assign static IPs without root. " +
            "Check Settings -> Network & internet -> Ethernet (Static IP: 169.254.1.10, prefix 16 / mask 255.255.0.0), " +
            "try another USB-C Ethernet adapter/phone, or use a PC."
}

/**
 * Discovers the offline Ethernet Network used for the BMW ENET cable, binds sockets to it
 * via [Network.getSocketFactory], and runs link + TCP :22 diagnostics.
 */
class CarNetwork(context: Context) {
    private val appContext = context.applicationContext
    private val connectivityManager =
        appContext.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager

    fun buildEthernetNetworkRequest(): NetworkRequest =
        NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_ETHERNET)
            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .build()

    /**
     * Lists all currently active Android networks plus raw Ethernet interfaces from [NetworkInterface].
     */
    fun inspectNetworks(): EthernetDiagnostics {
        val summaries = connectivityManager.allNetworks.mapNotNull { network ->
            val caps = connectivityManager.getNetworkCapabilities(network) ?: return@mapNotNull null
            val props = connectivityManager.getLinkProperties(network)
            val transports = buildList {
                if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) add("ETHERNET")
                if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) add("WIFI")
                if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) add("CELLULAR")
                if (caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) add("VPN")
                if (caps.hasTransport(NetworkCapabilities.TRANSPORT_USB)) add("USB")
                if (caps.hasTransport(NetworkCapabilities.TRANSPORT_BLUETOOTH)) add("BLUETOOTH")
            }
            val ipv4 = props?.linkAddresses
                ?.mapNotNull { (it.address as? Inet4Address)?.hostAddress }
                .orEmpty()
            val ipv6 = props?.linkAddresses
                ?.mapNotNull { (it.address as? Inet6Address)?.hostAddress }
                .orEmpty()
            NetworkSummary(
                interfaceName = props?.interfaceName.orEmpty(),
                transports = transports,
                ipv4Addresses = ipv4,
                ipv6Addresses = ipv6,
                hasInternet = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET),
                isValidated = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED),
                isEthernet = caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET),
            )
        }

        val rawInterfaces = runCatching {
            NetworkInterface.getNetworkInterfaces()?.toList().orEmpty().map { iface ->
                val ipv4 = iface.inetAddresses.toList()
                    .filterIsInstance<Inet4Address>()
                    .mapNotNull { it.hostAddress }
                RawInterfaceInfo(
                    name = iface.name,
                    isUp = runCatching { iface.isUp }.getOrDefault(false),
                    ipv4Addresses = ipv4,
                )
            }
        }.getOrDefault(emptyList())

        return CarNetworkDiagnostics.classifyEthernet(summaries, rawInterfaces)
    }

    /**
     * Runs [block] while holding an active [ConnectivityManager.NetworkCallback] for the
     * Ethernet network so Android keeps the offline Ethernet link alive for the duration
     * of the socket/SSH session.
     */
    suspend fun <T> withEthernetNetwork(
        timeoutMs: Long = 3_000L,
        block: suspend (Network?) -> T,
    ): T {
        val request = buildEthernetNetworkRequest()
        var registeredCallback: ConnectivityManager.NetworkCallback? = null
        return try {
            val network = withTimeoutOrNull(timeoutMs) {
                suspendCancellableCoroutine<Network> { cont ->
                    val callback = object : ConnectivityManager.NetworkCallback() {
                        override fun onAvailable(network: Network) {
                            if (cont.isActive) {
                                cont.resume(network)
                            }
                        }
                    }
                    registeredCallback = callback
                    try {
                        connectivityManager.requestNetwork(request, callback)
                    } catch (_: SecurityException) {
                        if (cont.isActive) {
                            cont.cancel()
                        }
                    }
                    cont.invokeOnCancellation {
                        runCatching { connectivityManager.unregisterNetworkCallback(callback) }
                        registeredCallback = null
                    }
                }
            } ?: findExistingEthernetNetwork()

            block(network)
        } finally {
            registeredCallback?.let { cb ->
                runCatching { connectivityManager.unregisterNetworkCallback(cb) }
            }
        }
    }

    private fun findExistingEthernetNetwork(): Network? =
        connectivityManager.allNetworks.firstOrNull { net ->
            connectivityManager.getNetworkCapabilities(net)
                ?.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) == true
        }

    fun getIpv4Address(network: Network): String? {
        val props = connectivityManager.getLinkProperties(network) ?: return null
        val ipv4s = props.linkAddresses.mapNotNull { (it.address as? Inet4Address)?.hostAddress }
        return ipv4s.firstOrNull { CarNetworkDiagnostics.isLinkLocalIpv4(it) } ?: ipv4s.firstOrNull()
    }

    fun socketFactoryFor(network: Network): SocketFactory = network.socketFactory

    /**
     * Probes TCP connectivity to [host]:[port] strictly bound to the Ethernet [Network].
     */
    suspend fun probeTcpOverEthernet(
        host: String,
        port: Int = CarNetworkDiagnostics.DEFAULT_CAR_PORT,
        timeoutMs: Int = 3_000,
    ): TcpProbeResult = withContext(Dispatchers.IO) {
        val diag = inspectNetworks()
        if (diag.state == EthernetLinkState.NO_ADAPTER) {
            return@withContext TcpProbeResult(
                status = TcpProbeStatus.NO_ETHERNET_ADAPTER,
                host = host,
                port = port,
                localIpv4 = null,
                detail = "No USB-C Ethernet adapter detected.",
            )
        }

        withEthernetNetwork(timeoutMs = timeoutMs.toLong()) { network ->
            if (network == null) {
                return@withEthernetNetwork TcpProbeResult(
                    status = TcpProbeStatus.LINK_UP_NO_IPV4,
                    host = host,
                    port = port,
                    localIpv4 = diag.ipv4Address,
                    detail = CarNetworkDiagnostics.staticIpGuidance(),
                )
            }
            val localIp = getIpv4Address(network) ?: diag.ipv4Address
            if (localIp.isNullOrBlank()) {
                return@withEthernetNetwork TcpProbeResult(
                    status = TcpProbeStatus.LINK_UP_NO_IPV4,
                    host = host,
                    port = port,
                    localIpv4 = null,
                    detail = CarNetworkDiagnostics.staticIpGuidance(),
                )
            }

            val startNs = System.nanoTime()
            try {
                network.socketFactory.createSocket().use { socket ->
                    socket.connect(InetSocketAddress(host, port), timeoutMs)
                }
                val elapsedMs = (System.nanoTime() - startNs) / 1_000_000L
                TcpProbeResult(
                    status = TcpProbeStatus.TCP_REACHABLE,
                    host = host,
                    port = port,
                    localIpv4 = localIp,
                    latencyMs = elapsedMs,
                    detail = "TCP $host:$port reachable in ${elapsedMs} ms (phone Ethernet IP: $localIp).",
                )
            } catch (e: IOException) {
                TcpProbeResult(
                    status = TcpProbeStatus.TCP_UNREACHABLE,
                    host = host,
                    port = port,
                    localIpv4 = localIp,
                    detail = "TCP $host:$port unreachable via Ethernet ($localIp): ${e.message ?: e.javaClass.simpleName}",
                )
            }
        }
    }
}
