package io.github.oguzkarcan.entrynav2installer.ui.common

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import io.github.oguzkarcan.entrynav2installer.net.CarConnectionMethod
import io.github.oguzkarcan.entrynav2installer.net.CarNetwork
import io.github.oguzkarcan.entrynav2installer.net.CarNetworkDiagnostics
import io.github.oguzkarcan.entrynav2installer.net.EthernetLinkState
import io.github.oguzkarcan.entrynav2installer.net.HeadUnitDiscovery
import io.github.oguzkarcan.entrynav2installer.net.TcpProbeStatus
import io.github.oguzkarcan.entrynav2installer.ssh.CredentialStore
import io.github.oguzkarcan.entrynav2installer.ssh.FileHostKeyStorage
import io.github.oguzkarcan.entrynav2installer.ssh.HostKeyApprovalHandler
import io.github.oguzkarcan.entrynav2installer.ssh.HostKeyChangedException
import io.github.oguzkarcan.entrynav2installer.ssh.HostKeyRejectedException
import io.github.oguzkarcan.entrynav2installer.ssh.HostKeyStore
import io.github.oguzkarcan.entrynav2installer.ssh.SshAuthenticationFailedException
import io.github.oguzkarcan.entrynav2installer.ssh.SshEndpoint
import io.github.oguzkarcan.entrynav2installer.ssh.SshSession
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.io.IOException
import java.net.InetSocketAddress
import javax.net.SocketFactory

enum class ConnectionTestOutcome {
    IDLE,
    TESTING,
    NO_ETHERNET_ADAPTER,
    LINK_UP_NO_IPV4,
    TCP_UNREACHABLE,
    HOST_KEY_CHANGED,
    HOST_KEY_REJECTED,
    SSH_AUTH_FAILED,
    OK,
}

data class PendingHostKeyPrompt(
    val host: String,
    val port: Int,
    val algorithm: String,
    val fingerprint: String,
    private val decision: CompletableDeferred<Boolean>,
) {
    fun accept() {
        decision.complete(true)
    }

    fun reject() {
        decision.complete(false)
    }
}

data class HostKeyChangedAlert(
    val host: String,
    val port: Int,
    val expectedFingerprint: String,
    val actualFingerprint: String,
)

data class ConnectionUiState(
    val host: String = CarNetworkDiagnostics.DEFAULT_CAR_HOST,
    val portText: String = CarNetworkDiagnostics.DEFAULT_CAR_PORT.toString(),
    val username: String = CarNetworkDiagnostics.DEFAULT_CAR_USER,
    val password: String = "",
    val rememberPassword: Boolean = false,
    val allowNonEthernetForTesting: Boolean = false,
    val ethernetIp: String? = null,
    val ethernetInterface: String? = null,
    val ethernetState: EthernetLinkState = EthernetLinkState.NO_ADAPTER,
    val connectionMethod: CarConnectionMethod = CarConnectionMethod.NONE,
    val testOutcome: ConnectionTestOutcome = ConnectionTestOutcome.IDLE,
    val testMessage: String = "",
    val discoveringHeadUnit: Boolean = false,
    val discoveryMessage: String = "",
    val pendingHostKeyPrompt: PendingHostKeyPrompt? = null,
    val hostKeyChangedAlert: HostKeyChangedAlert? = null,
    val storedHostFingerprint: String? = null,
) {
    val port: Int get() = portText.toIntOrNull()?.coerceIn(1, 65535) ?: CarNetworkDiagnostics.DEFAULT_CAR_PORT

    fun toEndpoint(): SshEndpoint = SshEndpoint(
        host = host.trim(),
        port = port,
        username = username.trim(),
        password = password,
    )
}

class ConnectionViewModel(application: Application) : AndroidViewModel(application) {
    private val carNetwork = CarNetwork(application)
    private val credentialStore = CredentialStore(application)
    val hostKeyStore = HostKeyStore(FileHostKeyStorage(File(application.filesDir, "known_hosts.tsv")))

    private val _uiState = MutableStateFlow(loadInitialState())
    val uiState: StateFlow<ConnectionUiState> = _uiState.asStateFlow()
    private var discoveryJob: Job? = null

    init {
        refreshEthernetInfo()
    }

    private fun loadInitialState(): ConnectionUiState {
        val remembered = credentialStore.isRemembered()
        val savedPassword = if (remembered) credentialStore.loadPassword().orEmpty() else ""
        val host = CarNetworkDiagnostics.DEFAULT_CAR_HOST
        val port = CarNetworkDiagnostics.DEFAULT_CAR_PORT
        return ConnectionUiState(
            host = host,
            portText = port.toString(),
            username = CarNetworkDiagnostics.DEFAULT_CAR_USER,
            password = savedPassword,
            rememberPassword = remembered,
            storedHostFingerprint = hostKeyStore.getStored(host, port)?.sha256Fingerprint,
        )
    }

    fun updateHost(value: String) {
        val trimmed = value.trim()
        _uiState.update { state ->
            state.copy(
                host = trimmed,
                storedHostFingerprint = hostKeyStore.getStored(trimmed, state.port)?.sha256Fingerprint,
            )
        }
    }

    fun updatePort(value: String) {
        val digits = value.filter(Char::isDigit).take(5)
        _uiState.update { state ->
            val p = digits.toIntOrNull() ?: CarNetworkDiagnostics.DEFAULT_CAR_PORT
            state.copy(
                portText = digits,
                storedHostFingerprint = hostKeyStore.getStored(state.host, p)?.sha256Fingerprint,
            )
        }
    }

    fun updateUsername(value: String) {
        _uiState.update { it.copy(username = value.trim()) }
    }

    fun updatePassword(value: String) {
        _uiState.update { state ->
            if (state.rememberPassword && value.isNotEmpty()) {
                credentialStore.savePassword(value)
            }
            state.copy(password = value)
        }
    }

    fun updateRememberPassword(remember: Boolean) {
        val currentPassword = _uiState.value.password
        if (remember) {
            if (currentPassword.isNotEmpty()) {
                credentialStore.savePassword(currentPassword)
            }
        } else {
            credentialStore.clearPassword()
        }
        _uiState.update { it.copy(rememberPassword = remember) }
    }

    fun updateAllowNonEthernetForTesting(allow: Boolean) {
        _uiState.update { it.copy(allowNonEthernetForTesting = allow) }
    }

    fun dismissHostKeyChangedAlert() {
        _uiState.update { it.copy(hostKeyChangedAlert = null) }
    }

    fun forgetHostKeyForCurrentHost() {
        val s = _uiState.value
        hostKeyStore.forget(s.host, s.port)
        _uiState.update {
            it.copy(
                storedHostFingerprint = null,
                hostKeyChangedAlert = null,
                testMessage = "Cleared stored host key for ${s.host}:${s.port}. Next connect will ask for approval.",
            )
        }
    }

    fun refreshEthernetInfo() {
        val diag = carNetwork.inspectNetworks()
        _uiState.update {
            it.copy(
                ethernetIp = diag.ipv4Address,
                ethernetInterface = diag.interfaceName,
                ethernetState = diag.state,
                connectionMethod = diag.method,
            )
        }
    }

    private val approvalHandler = HostKeyApprovalHandler { host, port, algorithm, fingerprint ->
        val deferred = CompletableDeferred<Boolean>()
        _uiState.update {
            it.copy(
                pendingHostKeyPrompt = PendingHostKeyPrompt(
                    host = host,
                    port = port,
                    algorithm = algorithm,
                    fingerprint = fingerprint,
                    decision = deferred,
                ),
            )
        }
        try {
            deferred.await()
        } finally {
            _uiState.update { it.copy(pendingHostKeyPrompt = null) }
        }
    }

    /**
     * Runs [block] with an authenticated [SshSession] strictly bound to the active ENET
     * or Android Ethernet-tethering link (unless the user explicitly opted into non-Ethernet
     * test mode).
     */
    suspend fun <T> withSshSession(block: suspend (SshSession) -> T): T {
        val state = _uiState.value
        val endpoint = state.toEndpoint()
        if (endpoint.host.isBlank()) {
            throw IOException("Head unit host address is empty.")
        }

        val diag = carNetwork.inspectNetworks()
        _uiState.update {
            it.copy(
                ethernetIp = diag.ipv4Address,
                ethernetInterface = diag.interfaceName,
                ethernetState = diag.state,
                connectionMethod = diag.method,
            )
        }

        return if (state.allowNonEthernetForTesting && diag.state != EthernetLinkState.READY) {
            val session = connectAndTrackHostKey(endpoint, SocketFactory.getDefault())
            try {
                block(session)
            } finally {
                session.close()
            }
        } else {
            if (diag.state == EthernetLinkState.NO_ADAPTER) {
                throw IOException("No Ethernet adapter or Ethernet tethering interface detected.")
            }
            carNetwork.withCarLink { link ->
                if (link == null) {
                    throw IOException(CarNetworkDiagnostics.staticIpGuidance())
                }
                _uiState.update {
                    it.copy(
                        ethernetIp = link.localIpv4,
                        ethernetInterface = link.interfaceName,
                        connectionMethod = link.method,
                    )
                }
                val session = connectAndTrackHostKey(endpoint, link.socketFactory)
                try {
                    block(session)
                } finally {
                    session.close()
                }
            }
        }
    }

    private suspend fun connectAndTrackHostKey(
        endpoint: SshEndpoint,
        socketFactory: SocketFactory,
    ): SshSession {
        return try {
            val session = SshSession.connect(
                endpoint = endpoint,
                socketFactory = socketFactory,
                hostKeyStore = hostKeyStore,
                approvalHandler = approvalHandler,
            )
            _uiState.update {
                it.copy(
                    storedHostFingerprint = session.hostFingerprint.ifBlank {
                        hostKeyStore.getStored(endpoint.host, endpoint.port)?.sha256Fingerprint
                    },
                )
            }
            session
        } catch (e: HostKeyChangedException) {
            _uiState.update {
                it.copy(
                    hostKeyChangedAlert = HostKeyChangedAlert(
                        host = e.host,
                        port = e.port,
                        expectedFingerprint = e.expectedFingerprint,
                        actualFingerprint = e.actualFingerprint,
                    ),
                )
            }
            throw e
        }
    }

    fun cancelFindHeadUnit() {
        discoveryJob?.cancel()
        discoveryJob = null
        _uiState.update {
            it.copy(
                discoveringHeadUnit = false,
                discoveryMessage = "Discovery cancelled.",
            )
        }
    }

    /**
     * Auto-discovers the head unit's SSH endpoint strictly on the active ENET or
     * Ethernet-tethering interface. Never scans Wi-Fi, cellular, or VPN networks.
     */
    fun findHeadUnit() {
        discoveryJob?.cancel()
        discoveryJob = viewModelScope.launch {
            _uiState.update {
                it.copy(
                    discoveringHeadUnit = true,
                    discoveryMessage = "Checking ENET / Ethernet tethering interface...",
                )
            }
            val port = _uiState.value.port
            try {
                val diag = carNetwork.inspectNetworks()
                _uiState.update {
                    it.copy(
                        ethernetIp = diag.ipv4Address,
                        ethernetInterface = diag.interfaceName,
                        ethernetState = diag.state,
                        connectionMethod = diag.method,
                    )
                }
                if (diag.state != EthernetLinkState.READY) {
                    _uiState.update {
                        it.copy(
                            discoveringHeadUnit = false,
                            discoveryMessage = if (diag.state == EthernetLinkState.LINK_UP_NO_IPV4) {
                                "Link up, no IPv4 address. Turn on Ethernet tethering or set a static IP first."
                            } else {
                                "No ENET or Ethernet tethering interface detected. Auto-discovery never scans Wi-Fi or cellular."
                            },
                        )
                    }
                    return@launch
                }

                val found = carNetwork.withCarLink { link ->
                    if (link == null) {
                        null
                    } else {
                        HeadUnitDiscovery.discoverOnCarLink(
                            link = link,
                            port = port,
                            onProgress = { progress ->
                                _uiState.update {
                                    it.copy(discoveryMessage = progress.detail)
                                }
                            },
                        )
                    }
                }

                if (found != null) {
                    updateHost(found.host)
                    _uiState.update {
                        it.copy(
                            discoveringHeadUnit = false,
                            discoveryMessage = "Found head unit at ${found.host}:${found.port} " +
                                "(${found.banner}) via ${found.tier.label}.",
                        )
                    }
                } else {
                    _uiState.update {
                        it.copy(
                            discoveringHeadUnit = false,
                            discoveryMessage = "No SSH server found on ${diag.interfaceName ?: "ENET"} " +
                                "(checked 169.254.1.0, ARP neighbours, and local /24).",
                        )
                    }
                }
            } catch (_: CancellationException) {
                _uiState.update {
                    it.copy(
                        discoveringHeadUnit = false,
                        discoveryMessage = "Discovery cancelled.",
                    )
                }
            } catch (e: Exception) {
                _uiState.update {
                    it.copy(
                        discoveringHeadUnit = false,
                        discoveryMessage = "Discovery failed: ${e.message ?: e.javaClass.simpleName}",
                    )
                }
            } finally {
                discoveryJob = null
            }
        }
    }

    fun testConnection() {
        viewModelScope.launch {
            _uiState.update {
                it.copy(
                    testOutcome = ConnectionTestOutcome.TESTING,
                    testMessage = "Checking Ethernet link and SSH...",
                )
            }
            val state = _uiState.value
            val endpoint = state.toEndpoint()
            val diag = carNetwork.inspectNetworks()
            _uiState.update {
                it.copy(
                    ethernetIp = diag.ipv4Address,
                    ethernetInterface = diag.interfaceName,
                    ethernetState = diag.state,
                    connectionMethod = diag.method,
                )
            }

            if (!state.allowNonEthernetForTesting || diag.state == EthernetLinkState.READY) {
                val probe = carNetwork.probeTcpOverEthernet(endpoint.host, endpoint.port)
                _uiState.update {
                    it.copy(
                        ethernetIp = probe.localIpv4 ?: it.ethernetIp,
                        connectionMethod = if (probe.method != CarConnectionMethod.NONE) probe.method else it.connectionMethod,
                    )
                }
                when (probe.status) {
                    TcpProbeStatus.NO_ETHERNET_ADAPTER -> {
                        _uiState.update {
                            it.copy(
                                testOutcome = ConnectionTestOutcome.NO_ETHERNET_ADAPTER,
                                testMessage = "No Ethernet adapter detected.",
                            )
                        }
                        return@launch
                    }

                    TcpProbeStatus.LINK_UP_NO_IPV4 -> {
                        _uiState.update {
                            it.copy(
                                testOutcome = ConnectionTestOutcome.LINK_UP_NO_IPV4,
                                testMessage = "Link up, no IPv4 address. ${CarNetworkDiagnostics.staticIpGuidance()}",
                            )
                        }
                        return@launch
                    }

                    TcpProbeStatus.TCP_UNREACHABLE -> {
                        _uiState.update {
                            it.copy(
                                testOutcome = ConnectionTestOutcome.TCP_UNREACHABLE,
                                testMessage = "TCP port ${endpoint.port} unreachable (${probe.detail}).",
                            )
                        }
                        return@launch
                    }

                    TcpProbeStatus.TCP_REACHABLE -> {
                        // Proceed to full SSH handshake + auth test
                    }
                }
            } else {
                // Non-Ethernet dev testing mode: probe TCP on default SocketFactory first
                val reachable = withContext(Dispatchers.IO) {
                    runCatching {
                        SocketFactory.getDefault().createSocket().use { s ->
                            s.connect(InetSocketAddress(endpoint.host, endpoint.port), 3_000)
                        }
                    }.isSuccess
                }
                if (!reachable) {
                    _uiState.update {
                        it.copy(
                            testOutcome = ConnectionTestOutcome.TCP_UNREACHABLE,
                            testMessage = "TCP port ${endpoint.port} unreachable at ${endpoint.host} (default network test mode).",
                        )
                    }
                    return@launch
                }
            }

            try {
                val fingerprint = withSshSession { session -> session.hostFingerprint }
                val latest = _uiState.value
                val ipLabel = latest.ethernetIp ?: "default network (test mode)"
                val methodLabel = if (latest.connectionMethod != CarConnectionMethod.NONE) {
                    latest.connectionMethod.label
                } else {
                    "default network (test mode)"
                }
                _uiState.update {
                    it.copy(
                        testOutcome = ConnectionTestOutcome.OK,
                        testMessage = "OK — connected to ${endpoint.username}@${endpoint.host}:${endpoint.port} ($methodLabel, local IP: $ipLabel, key: $fingerprint)",
                    )
                }
            } catch (e: HostKeyChangedException) {
                _uiState.update {
                    it.copy(
                        testOutcome = ConnectionTestOutcome.HOST_KEY_CHANGED,
                        testMessage = e.message ?: "Host key changed; connection refused.",
                    )
                }
            } catch (e: HostKeyRejectedException) {
                _uiState.update {
                    it.copy(
                        testOutcome = ConnectionTestOutcome.HOST_KEY_REJECTED,
                        testMessage = "Host key rejected by user.",
                    )
                }
            } catch (e: SshAuthenticationFailedException) {
                _uiState.update {
                    it.copy(
                        testOutcome = ConnectionTestOutcome.SSH_AUTH_FAILED,
                        testMessage = "SSH auth failed: check user/password.",
                    )
                }
            } catch (e: IOException) {
                _uiState.update {
                    it.copy(
                        testOutcome = ConnectionTestOutcome.TCP_UNREACHABLE,
                        testMessage = "SSH connection failed: ${e.message ?: e.javaClass.simpleName}",
                    )
                }
            }
        }
    }
}
