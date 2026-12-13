package io.github.oguzkarcan.entrynav2installer.net

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.provider.Settings
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.io.IOException
import java.net.Inet4Address
import java.net.Inet6Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.Socket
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
    val ipv4PrefixLength: Int? = null,
)

data class RawInterfaceInfo(
    val name: String,
    val isUp: Boolean,
    val ipv4Addresses: List<String>,
    val isLoopback: Boolean = false,
    val ipv4PrefixLength: Int? = null,
)

enum class EthernetLinkState {
    NO_ADAPTER,
    LINK_UP_NO_IPV4,
    READY,
}

enum class CarConnectionMethod(val label: String) {
    NONE("None"),
    ETHERNET_NETWORK("Plain Ethernet adapter"),
    ETHERNET_TETHERING("Ethernet tethering (DHCP)"),
}

data class EthernetDiagnostics(
    val state: EthernetLinkState,
    val interfaceName: String?,
    val ipv4Address: String?,
    val allIpv4Addresses: List<String>,
    val isLinkLocal: Boolean,
    val allNetworks: List<NetworkSummary>,
    val rawEthernetInterfaces: List<RawInterfaceInfo>,
    val method: CarConnectionMethod = CarConnectionMethod.NONE,
    val ipv4PrefixLength: Int? = null,
)

data class CarLink(
    val method: CarConnectionMethod,
    val interfaceName: String,
    val localIpv4: String,
    val prefixLength: Int?,
    val socketFactory: SocketFactory,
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
    val method: CarConnectionMethod = CarConnectionMethod.NONE,
)

/**
 * [SocketFactory] that binds every created TCP [Socket] to [localAddress] (ephemeral port 0)
 * so traffic to a head unit over Android Ethernet tethering exits on the tethered interface
 * rather than Wi-Fi or cellular.
 */
class LocalAddressSocketFactory(
    val localAddress: InetAddress,
) : SocketFactory() {
    override fun createSocket(): Socket = Socket().apply {
        bind(InetSocketAddress(localAddress, 0))
    }

    override fun createSocket(host: String, port: Int): Socket =
        Socket(host, port, localAddress, 0)

    override fun createSocket(
        host: String,
        port: Int,
        localHost: InetAddress,
        localPort: Int,
    ): Socket = Socket(host, port, localAddress, localPort)

    override fun createSocket(host: InetAddress, port: Int): Socket =
        Socket(host, port, localAddress, 0)

    override fun createSocket(
        address: InetAddress,
        port: Int,
        localAddress: InetAddress,
        localPort: Int,
    ): Socket = Socket(address, port, this.localAddress, localPort)
}

/**
 * Pure-Kotlin diagnostic classification and interface selection helpers
 * (tested on JVM without Android framework).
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

    fun isUsableIpv4(address: String?): Boolean {
        if (address.isNullOrBlank()) return false
        val parts = address.trim().split('.')
        if (parts.size != 4) return false
        val octets = parts.map { it.toIntOrNull() ?: return false }
        if (octets.any { it !in 0..255 }) return false
        // Exclude loopback 127.0.0.0/8 and unspecified 0.0.0.0
        if (octets[0] == 127 || octets.all { it == 0 }) return false
        return true
    }

    fun looksLikeEthernetInterfaceName(name: String): Boolean {
        val lower = name.lowercase()
        return lower.startsWith("eth") ||
            lower.startsWith("enx") ||
            lower.startsWith("usb") ||
            lower.startsWith("rndis")
    }

    private fun interfacePriority(name: String): Int {
        val lower = name.lowercase()
        return when {
            lower.startsWith("eth") -> 0
            lower.startsWith("enx") -> 1
            lower.startsWith("usb") -> 2
            lower.startsWith("rndis") -> 3
            else -> 10
        }
    }

    /**
     * Selects an active Ethernet tethering interface from raw [NetworkInterface] entries.
     *
     * When Android Ethernet tethering is enabled, Android removes the adapter from
     * [ConnectivityManager] networks and assigns it a local DHCP-server IPv4 address.
     * Interfaces already claimed by a [ConnectivityManager] network (e.g., WAN Ethernet, Wi-Fi,
     * cellular, VPN) and loopback interfaces are excluded.
     */
    fun selectTetheringInterface(
        networks: List<NetworkSummary>,
        rawInterfaces: List<RawInterfaceInfo>,
    ): RawInterfaceInfo? {
        val cmClaimedInterfaces = networks
            .map { it.interfaceName }
            .filter { it.isNotBlank() }
            .toSet()

        return rawInterfaces
            .asSequence()
            .filter { !it.isLoopback }
            .filter { it.isUp }
            .filter { looksLikeEthernetInterfaceName(it.name) }
            .filter { it.name !in cmClaimedInterfaces }
            .filter { iface -> iface.ipv4Addresses.any { isUsableIpv4(it) } }
            .sortedWith(compareBy<RawInterfaceInfo> { interfacePriority(it.name) }.thenBy { it.name })
            .firstOrNull()
    }

    fun classifyEthernet(
        networks: List<NetworkSummary>,
        rawInterfaces: List<RawInterfaceInfo>,
    ): EthernetDiagnostics {
        val ethNet = networks.firstOrNull { it.isEthernet }
        val rawEth = rawInterfaces.filter { !it.isLoopback && looksLikeEthernetInterfaceName(it.name) }
        val tetherIface = selectTetheringInterface(networks, rawInterfaces)
        // Interfaces owned by a non-Ethernet network (Wi-Fi, cellular, VPN), whatever they are named.
        val nonEthernetClaimed = networks
            .filter { !it.isEthernet }
            .map { it.interfaceName }
            .filter { it.isNotBlank() }
            .toSet()

        if (ethNet != null) {
            val matchingRaw = rawEth.firstOrNull { it.name == ethNet.interfaceName }
            val ipv4s = ethNet.ipv4Addresses.filter { isUsableIpv4(it) }.ifEmpty {
                matchingRaw?.ipv4Addresses?.filter { isUsableIpv4(it) }.orEmpty()
            }
            val preferredIp = ipv4s.firstOrNull { isLinkLocalIpv4(it) } ?: ipv4s.firstOrNull()
            if (preferredIp != null) {
                return EthernetDiagnostics(
                    state = EthernetLinkState.READY,
                    interfaceName = ethNet.interfaceName.ifBlank { matchingRaw?.name ?: rawEth.firstOrNull()?.name },
                    ipv4Address = preferredIp,
                    allIpv4Addresses = ipv4s,
                    isLinkLocal = isLinkLocalIpv4(preferredIp),
                    allNetworks = networks,
                    rawEthernetInterfaces = rawEth,
                    method = CarConnectionMethod.ETHERNET_NETWORK,
                    ipv4PrefixLength = ethNet.ipv4PrefixLength ?: matchingRaw?.ipv4PrefixLength,
                )
            }

            // If ConnectivityManager Ethernet has no IPv4, still allow a separate active tethering interface.
            if (tetherIface != null) {
                val tetherIpv4s = tetherIface.ipv4Addresses.filter { isUsableIpv4(it) }
                val tetherIp = tetherIpv4s.firstOrNull { !isLinkLocalIpv4(it) } ?: tetherIpv4s.first()
                return EthernetDiagnostics(
                    state = EthernetLinkState.READY,
                    interfaceName = tetherIface.name,
                    ipv4Address = tetherIp,
                    allIpv4Addresses = tetherIpv4s,
                    isLinkLocal = isLinkLocalIpv4(tetherIp),
                    allNetworks = networks,
                    rawEthernetInterfaces = rawEth,
                    method = CarConnectionMethod.ETHERNET_TETHERING,
                    ipv4PrefixLength = tetherIface.ipv4PrefixLength,
                )
            }

            return EthernetDiagnostics(
                state = EthernetLinkState.LINK_UP_NO_IPV4,
                interfaceName = ethNet.interfaceName.ifBlank { rawEth.firstOrNull()?.name },
                ipv4Address = null,
                allIpv4Addresses = emptyList(),
                isLinkLocal = false,
                allNetworks = networks,
                rawEthernetInterfaces = rawEth,
                method = CarConnectionMethod.ETHERNET_NETWORK,
                ipv4PrefixLength = ethNet.ipv4PrefixLength ?: matchingRaw?.ipv4PrefixLength,
            )
        }

        if (tetherIface != null) {
            val tetherIpv4s = tetherIface.ipv4Addresses.filter { isUsableIpv4(it) }
            val preferredIp = tetherIpv4s.firstOrNull { !isLinkLocalIpv4(it) } ?: tetherIpv4s.first()
            return EthernetDiagnostics(
                state = EthernetLinkState.READY,
                interfaceName = tetherIface.name,
                ipv4Address = preferredIp,
                allIpv4Addresses = tetherIpv4s,
                isLinkLocal = isLinkLocalIpv4(preferredIp),
                allNetworks = networks,
                rawEthernetInterfaces = rawEth,
                method = CarConnectionMethod.ETHERNET_TETHERING,
                ipv4PrefixLength = tetherIface.ipv4PrefixLength,
            )
        }

        val upRawEth = rawEth
            // An interface owned by a Wi-Fi/cellular/VPN network (Wi-Fi named eth0 on some
            // ChromeOS/ARC devices, for example) must never be mistaken for the car link.
            .filter { it.isUp && it.name !in nonEthernetClaimed }
            .sortedWith(compareBy<RawInterfaceInfo> { interfacePriority(it.name) }.thenBy { it.name })
            .firstOrNull()
        if (upRawEth != null) {
            val ipv4s = upRawEth.ipv4Addresses.filter { isUsableIpv4(it) }
            val preferredIp = ipv4s.firstOrNull { isLinkLocalIpv4(it) } ?: ipv4s.firstOrNull()
            return EthernetDiagnostics(
                state = if (preferredIp != null) EthernetLinkState.READY else EthernetLinkState.LINK_UP_NO_IPV4,
                interfaceName = upRawEth.name,
                ipv4Address = preferredIp,
                allIpv4Addresses = ipv4s,
                isLinkLocal = isLinkLocalIpv4(preferredIp),
                allNetworks = networks,
                rawEthernetInterfaces = rawEth,
                method = if (preferredIp != null) CarConnectionMethod.ETHERNET_TETHERING else CarConnectionMethod.NONE,
                ipv4PrefixLength = upRawEth.ipv4PrefixLength,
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
            method = CarConnectionMethod.NONE,
            ipv4PrefixLength = null,
        )
    }

    fun staticIpGuidance(): String =
        "Android detected the Ethernet link but did not assign an IPv4 address. " +
            "ENET has no DHCP server. Easiest fix: open Hotspot & tethering settings and turn on " +
            "'Ethernet tethering' so the phone runs DHCP on the ENET link. Alternatively, set a " +
            "static IP in Settings -> Network & internet -> Ethernet (169.254.1.10 / prefix 16), " +
            "try another USB-C Ethernet adapter, or use a PC."
}

/**
 * Discovers the offline Ethernet link used for the BMW ENET cable — supporting both:
 * 1. Plain USB-C Ethernet adapter via [ConnectivityManager] (`TRANSPORT_ETHERNET`, socket-bound
 *    with [Network.getSocketFactory]), and
 * 2. Android **Ethernet tethering** via [NetworkInterface] (`eth*`/`enx*`/`usb*`/`rndis*`),
 *    where the phone serves DHCP and sockets bind to the tethered interface's local IPv4 address.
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
     * Lists all currently active Android networks plus raw Ethernet/tethering interfaces from [NetworkInterface].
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
            val ipv4Links = props?.linkAddresses
                ?.filter { it.address is Inet4Address }
                .orEmpty()
            val ipv4 = ipv4Links.mapNotNull { it.address.hostAddress }
            val ipv4Prefix = ipv4Links.firstOrNull()?.prefixLength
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
                ipv4PrefixLength = ipv4Prefix,
            )
        }

        val rawInterfaces = runCatching {
            NetworkInterface.getNetworkInterfaces()?.toList().orEmpty().map { iface ->
                val ipv4IfAddrs = runCatching { iface.interfaceAddresses }.getOrDefault(emptyList())
                    .filter { it.address is Inet4Address }
                val ipv4 = if (ipv4IfAddrs.isNotEmpty()) {
                    ipv4IfAddrs.mapNotNull { it.address.hostAddress }
                } else {
                    iface.inetAddresses.toList()
                        .filterIsInstance<Inet4Address>()
                        .mapNotNull { it.hostAddress }
                }
                val prefixLen = ipv4IfAddrs.firstOrNull()?.networkPrefixLength?.toInt()
                    ?.takeIf { it in 1..32 }
                RawInterfaceInfo(
                    name = iface.name,
                    isUp = runCatching { iface.isUp }.getOrDefault(false),
                    ipv4Addresses = ipv4,
                    isLoopback = runCatching { iface.isLoopback }.getOrDefault(false),
                    ipv4PrefixLength = prefixLen,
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

    /**
     * Runs [block] with an active [CarLink] bound strictly to either:
     * - the [ConnectivityManager] `TRANSPORT_ETHERNET` [Network], or
     * - the Android Ethernet tethering [NetworkInterface]'s local IPv4 address.
     *
     * Passes `null` to [block] when no usable ENET/tethering link with an IPv4 address is present.
     */
    suspend fun <T> withCarLink(
        timeoutMs: Long = 3_000L,
        block: suspend (CarLink?) -> T,
    ): T {
        val diag = inspectNetworks()
        if (diag.state == EthernetLinkState.NO_ADAPTER) {
            return block(null)
        }

        if (diag.method == CarConnectionMethod.ETHERNET_TETHERING &&
            diag.state == EthernetLinkState.READY &&
            !diag.ipv4Address.isNullOrBlank() &&
            !diag.interfaceName.isNullOrBlank()
        ) {
            val localAddr = withContext(Dispatchers.IO) {
                runCatching { InetAddress.getByName(diag.ipv4Address) }.getOrNull()
            }
            if (localAddr != null) {
                val link = CarLink(
                    method = CarConnectionMethod.ETHERNET_TETHERING,
                    interfaceName = diag.interfaceName,
                    localIpv4 = diag.ipv4Address,
                    prefixLength = diag.ipv4PrefixLength,
                    socketFactory = LocalAddressSocketFactory(localAddr),
                )
                return block(link)
            }
        }

        return withEthernetNetwork(timeoutMs = timeoutMs) { network ->
            if (network != null) {
                val ip = getIpv4Address(network) ?: diag.ipv4Address
                if (!ip.isNullOrBlank()) {
                    val props = connectivityManager.getLinkProperties(network)
                    val ifName = props?.interfaceName.orEmpty().ifBlank { diag.interfaceName ?: "eth0" }
                    val prefix = props?.linkAddresses
                        ?.firstOrNull { it.address is Inet4Address }
                        ?.prefixLength
                        ?: diag.ipv4PrefixLength
                    return@withEthernetNetwork block(
                        CarLink(
                            method = CarConnectionMethod.ETHERNET_NETWORK,
                            interfaceName = ifName,
                            localIpv4 = ip,
                            prefixLength = prefix,
                            socketFactory = socketFactoryFor(network),
                        ),
                    )
                }
            }
            block(null)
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
     * Probes TCP connectivity to [host]:[port] strictly bound to the active ENET or
     * Ethernet-tethering interface.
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
                detail = "No USB-C Ethernet adapter or Ethernet tethering interface detected.",
                method = CarConnectionMethod.NONE,
            )
        }

        withCarLink(timeoutMs = timeoutMs.toLong()) { link ->
            if (link == null) {
                return@withCarLink TcpProbeResult(
                    status = TcpProbeStatus.LINK_UP_NO_IPV4,
                    host = host,
                    port = port,
                    localIpv4 = diag.ipv4Address,
                    detail = CarNetworkDiagnostics.staticIpGuidance(),
                    method = diag.method,
                )
            }

            val startNs = System.nanoTime()
            try {
                link.socketFactory.createSocket().use { socket ->
                    socket.connect(InetSocketAddress(host, port), timeoutMs)
                }
                val elapsedMs = (System.nanoTime() - startNs) / 1_000_000L
                TcpProbeResult(
                    status = TcpProbeStatus.TCP_REACHABLE,
                    host = host,
                    port = port,
                    localIpv4 = link.localIpv4,
                    latencyMs = elapsedMs,
                    detail = "TCP $host:$port reachable in ${elapsedMs} ms via ${link.method.label} " +
                        "(${link.interfaceName}: ${link.localIpv4}).",
                    method = link.method,
                )
            } catch (e: IOException) {
                TcpProbeResult(
                    status = TcpProbeStatus.TCP_UNREACHABLE,
                    host = host,
                    port = port,
                    localIpv4 = link.localIpv4,
                    detail = "TCP $host:$port unreachable via ${link.method.label} " +
                        "(${link.interfaceName}: ${link.localIpv4}): ${e.message ?: e.javaClass.simpleName}",
                    method = link.method,
                )
            }
        }
    }

    companion object {
        private const val ACTION_TETHER_SETTINGS = "android.settings.TETHER_SETTINGS"

        /**
         * Opens Android's Hotspot & tethering settings where Ethernet tethering is toggled,
         * falling back to [Settings.ACTION_WIRELESS_SETTINGS] and finally [Settings.ACTION_SETTINGS].
         */
        fun openTetheringSettings(context: Context) {
            val candidates = listOf(
                Intent(ACTION_TETHER_SETTINGS),
                Intent(Settings.ACTION_WIRELESS_SETTINGS),
                Intent(Settings.ACTION_SETTINGS),
            )
            for (intent in candidates) {
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                try {
                    context.startActivity(intent)
                    return
                } catch (_: ActivityNotFoundException) {
                    // Try next fallback
                } catch (_: SecurityException) {
                    // Try next fallback
                }
            }
        }
    }
}
