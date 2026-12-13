package io.github.oguzkarcan.entrynav2installer.ui.network

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import io.github.oguzkarcan.entrynav2installer.net.CarConnectionMethod
import io.github.oguzkarcan.entrynav2installer.net.CarNetwork
import io.github.oguzkarcan.entrynav2installer.net.CarNetworkDiagnostics
import io.github.oguzkarcan.entrynav2installer.net.EthernetDiagnostics
import io.github.oguzkarcan.entrynav2installer.net.EthernetLinkState
import io.github.oguzkarcan.entrynav2installer.net.TcpProbeResult
import io.github.oguzkarcan.entrynav2installer.net.TcpProbeStatus
import kotlinx.coroutines.launch

@Composable
fun NetworkSpikeScreen(
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val carNetwork = remember(context) { CarNetwork(context) }
    val scope = rememberCoroutineScope()

    var host by remember { mutableStateOf(CarNetworkDiagnostics.DEFAULT_CAR_HOST) }
    var portText by remember { mutableStateOf(CarNetworkDiagnostics.DEFAULT_CAR_PORT.toString()) }
    var diagnostics by remember { mutableStateOf<EthernetDiagnostics?>(null) }
    var probeResult by remember { mutableStateOf<TcpProbeResult?>(null) }
    var probing by remember { mutableStateOf(false) }

    fun refresh() {
        diagnostics = carNetwork.inspectNetworks()
    }

    LaunchedEffect(Unit) {
        refresh()
    }

    Column(
        modifier = modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Card(
            colors = CardDefaults.cardColors(
                containerColor = MaterialTheme.colorScheme.secondaryContainer,
            ),
            modifier = Modifier.fillMaxWidth(),
        ) {
            Text(
                text = "Car parked, ignition on. Do not switch the ignition off during install.",
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(12.dp),
            )
        }

        Text(
            text = "ENET & Tethering Diagnostics",
            style = MaterialTheme.typography.titleLarge,
        )

        Card(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(14.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                val diag = diagnostics
                val statusLabel = when (diag?.state) {
                    EthernetLinkState.READY -> "Ready (${diag.method.label})"
                    EthernetLinkState.LINK_UP_NO_IPV4 -> "Link up, no IPv4 address"
                    EthernetLinkState.NO_ADAPTER -> "No Ethernet adapter or tether link"
                    null -> "Scanning..."
                }
                Text("Status: $statusLabel", fontWeight = FontWeight.Bold)
                Text(
                    "Active method: ${diag?.method?.label ?: "None"}",
                    style = MaterialTheme.typography.bodySmall,
                    fontWeight = FontWeight.SemiBold,
                )
                Text(
                    "Interface: ${diag?.interfaceName ?: "none"}",
                    fontFamily = FontFamily.Monospace,
                )
                val prefixSuffix = diag?.ipv4PrefixLength?.let { "/$it" }.orEmpty()
                Text(
                    "Phone Ethernet IPv4: ${diag?.ipv4Address?.plus(prefixSuffix) ?: "none"}",
                    fontFamily = FontFamily.Monospace,
                )
                if (diag?.ipv4Address != null) {
                    Text(
                        text = when {
                            diag.method == CarConnectionMethod.ETHERNET_TETHERING ->
                                "Ethernet tethering active: phone serves DHCP and sockets bind to ${diag.ipv4Address}."
                            diag.isLinkLocal ->
                                "APIPA link-local (169.254.x.x) active on ConnectivityManager Ethernet network."
                            else ->
                                "Non-link-local IPv4 address on Ethernet network. Ensure route to $host exists."
                        },
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                if (diag?.state == EthernetLinkState.LINK_UP_NO_IPV4) {
                    Spacer(Modifier.height(4.dp))
                    Text(
                        text = CarNetworkDiagnostics.staticIpGuidance(),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.error,
                    )
                }
                OutlinedButton(
                    onClick = { CarNetwork.openTetheringSettings(context) },
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text("Open Android tethering settings")
                }
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            OutlinedTextField(
                value = host,
                onValueChange = { host = it.trim() },
                label = { Text("Head unit host") },
                singleLine = true,
                modifier = Modifier.weight(2f),
            )
            OutlinedTextField(
                value = portText,
                onValueChange = { portText = it.filter(Char::isDigit) },
                label = { Text("Port") },
                singleLine = true,
                modifier = Modifier.weight(1f),
            )
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            OutlinedButton(
                onClick = { refresh() },
                modifier = Modifier.weight(1f),
            ) {
                Text("Refresh networks")
            }
            Button(
                enabled = !probing,
                onClick = {
                    val port = portText.toIntOrNull() ?: CarNetworkDiagnostics.DEFAULT_CAR_PORT
                    probing = true
                    scope.launch {
                        refresh()
                        probeResult = carNetwork.probeTcpOverEthernet(host = host, port = port)
                        probing = false
                    }
                },
                modifier = Modifier.weight(1f),
            ) {
                Text(if (probing) "Probing..." else "Probe TCP :22")
            }
        }

        probeResult?.let { result ->
            Card(
                colors = CardDefaults.cardColors(
                    containerColor = if (result.status == TcpProbeStatus.TCP_REACHABLE) {
                        MaterialTheme.colorScheme.primaryContainer
                    } else {
                        MaterialTheme.colorScheme.errorContainer
                    },
                ),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(
                    modifier = Modifier.padding(12.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    Text(
                        text = "Probe result: ${result.status.name}",
                        fontWeight = FontWeight.Bold,
                    )
                    Text(result.detail, style = MaterialTheme.typography.bodySmall)
                }
            }
        }

        HorizontalDivider()

        Text(
            text = "Active Android Networks",
            style = MaterialTheme.typography.titleMedium,
        )
        val networks = diagnostics?.allNetworks.orEmpty()
        if (networks.isEmpty()) {
            Text("No active Android networks reported.", style = MaterialTheme.typography.bodySmall)
        } else {
            networks.forEach { net ->
                Card(modifier = Modifier.fillMaxWidth()) {
                    Column(
                        modifier = Modifier.padding(10.dp),
                        verticalArrangement = Arrangement.spacedBy(2.dp),
                    ) {
                        Text(
                            text = "${net.interfaceName.ifBlank { "(unnamed)" }}  [${net.transports.joinToString(", ")}]",
                            fontFamily = FontFamily.Monospace,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = "IPv4: ${net.ipv4Addresses.joinToString(", ").ifBlank { "none" }}",
                            fontFamily = FontFamily.Monospace,
                            style = MaterialTheme.typography.bodySmall,
                        )
                        Text(
                            text = "Internet=${net.hasInternet}, Validated=${net.isValidated}",
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                }
            }
        }

        val rawEth = diagnostics?.rawEthernetInterfaces.orEmpty()
        if (rawEth.isNotEmpty()) {
            Text(
                text = "Raw Ethernet Interfaces (NetworkInterface)",
                style = MaterialTheme.typography.titleMedium,
            )
            rawEth.forEach { iface ->
                Text(
                    text = "${iface.name} (up=${iface.isUp}): ${iface.ipv4Addresses.joinToString(", ").ifBlank { "no IPv4" }}",
                    fontFamily = FontFamily.Monospace,
                    style = MaterialTheme.typography.bodySmall,
                )
            }
        }
    }
}
