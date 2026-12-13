package io.github.oguzkarcan.entrynav2installer.ui.common

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.ui.text.input.VisualTransformation
import androidx.compose.ui.unit.dp
import io.github.oguzkarcan.entrynav2installer.net.CarConnectionMethod
import io.github.oguzkarcan.entrynav2installer.net.CarNetwork
import io.github.oguzkarcan.entrynav2installer.net.EthernetLinkState

@Composable
fun ConnectionCard(
    state: ConnectionUiState,
    onHostChange: (String) -> Unit,
    onPortChange: (String) -> Unit,
    onUsernameChange: (String) -> Unit,
    onPasswordChange: (String) -> Unit,
    onRememberPasswordChange: (Boolean) -> Unit,
    onAllowNonEthernetChange: (Boolean) -> Unit,
    onTestConnection: () -> Unit,
    onRefreshEthernet: () -> Unit,
    onForgetHostKey: () -> Unit,
    modifier: Modifier = Modifier,
    onFindHeadUnit: (() -> Unit)? = null,
    onCancelFindHeadUnit: (() -> Unit)? = null,
) {
    val context = LocalContext.current
    var showPassword by remember { mutableStateOf(false) }
    var showAdvanced by remember { mutableStateOf(false) }
    var showTetherGuide by remember { mutableStateOf(false) }

    Card(modifier = modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = "Head Unit SSH Connection",
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                )
                TextButton(onClick = onRefreshEthernet) {
                    Text("Refresh IP")
                }
            }

            val ifaceSuffix = state.ethernetInterface?.let { " ($it)" }.orEmpty()
            val ethLabel = when (state.ethernetState) {
                EthernetLinkState.READY ->
                    "${state.connectionMethod.label}$ifaceSuffix: ${state.ethernetIp}"
                EthernetLinkState.LINK_UP_NO_IPV4 ->
                    "Phone Ethernet$ifaceSuffix: link up, no IPv4"
                EthernetLinkState.NO_ADAPTER ->
                    "Phone Ethernet: no adapter / tether link"
            }
            Text(
                text = ethLabel,
                style = MaterialTheme.typography.bodySmall,
                fontFamily = FontFamily.Monospace,
            )

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                OutlinedButton(
                    onClick = { CarNetwork.openTetheringSettings(context) },
                    modifier = Modifier.weight(1f),
                ) {
                    Text("Tethering settings")
                }
                TextButton(onClick = { showTetherGuide = !showTetherGuide }) {
                    Text(if (showTetherGuide) "Hide checklist" else "Tethering guide")
                }
            }

            if (showTetherGuide || state.ethernetState == EthernetLinkState.LINK_UP_NO_IPV4) {
                Card(
                    colors = CardDefaults.cardColors(
                        containerColor = MaterialTheme.colorScheme.surfaceVariant,
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(
                        modifier = Modifier.padding(10.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Text(
                            text = "Ethernet tethering checklist (recommended if no 169.254.x.x IP):",
                            style = MaterialTheme.typography.labelMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = "1. Connect ENET cable to OBD-II (ignition ON) and USB-C Ethernet adapter to phone.\n" +
                                "2. Tap 'Tethering settings' and enable Ethernet tethering (phone serves DHCP).\n" +
                                "3. Wait 5–10 s for the head unit to lease an IP, then return here and tap 'Refresh IP'.",
                            style = MaterialTheme.typography.bodySmall,
                        )
                        if (state.connectionMethod == CarConnectionMethod.ETHERNET_TETHERING) {
                            Text(
                                text = "Active: Ethernet tethering detected on ${state.ethernetInterface} (${state.ethernetIp}).",
                                style = MaterialTheme.typography.bodySmall,
                                fontWeight = FontWeight.SemiBold,
                                color = MaterialTheme.colorScheme.primary,
                            )
                        }
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedTextField(
                    value = state.host,
                    onValueChange = onHostChange,
                    label = { Text("Host") },
                    singleLine = true,
                    modifier = Modifier.weight(2f),
                )
                OutlinedTextField(
                    value = state.portText,
                    onValueChange = onPortChange,
                    label = { Text("Port") },
                    singleLine = true,
                    modifier = Modifier.weight(1f),
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedTextField(
                    value = state.username,
                    onValueChange = onUsernameChange,
                    label = { Text("User") },
                    singleLine = true,
                    modifier = Modifier.weight(1f),
                )
                OutlinedTextField(
                    value = state.password,
                    onValueChange = onPasswordChange,
                    label = { Text("Root password") },
                    singleLine = true,
                    // Tell the keyboard this is a password so it does not learn or suggest it.
                    keyboardOptions = KeyboardOptions(
                        keyboardType = KeyboardType.Password,
                        autoCorrectEnabled = false,
                    ),
                    visualTransformation = if (showPassword) {
                        VisualTransformation.None
                    } else {
                        PasswordVisualTransformation()
                    },
                    trailingIcon = {
                        TextButton(onClick = { showPassword = !showPassword }) {
                            Text(if (showPassword) "Hide" else "Show")
                        }
                    },
                    modifier = Modifier.weight(2f),
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Checkbox(
                        checked = state.rememberPassword,
                        onCheckedChange = onRememberPasswordChange,
                    )
                    Text(
                        text = "Remember (Keystore)",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                TextButton(onClick = { showAdvanced = !showAdvanced }) {
                    Text(if (showAdvanced) "Hide advanced" else "Advanced")
                }
            }

            if (showAdvanced) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = "Allow non-Ethernet network (dev/test SSH server)",
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier.weight(1f),
                    )
                    Switch(
                        checked = state.allowNonEthernetForTesting,
                        onCheckedChange = onAllowNonEthernetChange,
                    )
                }
                if (state.storedHostFingerprint != null) {
                    Text(
                        text = "Trusted host key: ${state.storedHostFingerprint}",
                        style = MaterialTheme.typography.bodySmall,
                        fontFamily = FontFamily.Monospace,
                    )
                    OutlinedButton(onClick = onForgetHostKey) {
                        Text("Forget stored host key")
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                if (onFindHeadUnit != null) {
                    if (state.discoveringHeadUnit) {
                        OutlinedButton(
                            onClick = { onCancelFindHeadUnit?.invoke() },
                            modifier = Modifier.weight(1f),
                        ) {
                            Text("Cancel scan")
                        }
                    } else {
                        OutlinedButton(
                            onClick = onFindHeadUnit,
                            enabled = state.testOutcome != ConnectionTestOutcome.TESTING,
                            modifier = Modifier.weight(1f),
                        ) {
                            Text("Find head unit")
                        }
                    }
                }
                Button(
                    onClick = onTestConnection,
                    enabled = state.testOutcome != ConnectionTestOutcome.TESTING && !state.discoveringHeadUnit,
                    modifier = Modifier.weight(1f),
                ) {
                    Text(
                        if (state.testOutcome == ConnectionTestOutcome.TESTING) {
                            "Testing..."
                        } else {
                            "Test connection"
                        },
                    )
                }
            }

            if (state.discoveryMessage.isNotBlank()) {
                Text(
                    text = state.discoveryMessage,
                    style = MaterialTheme.typography.bodySmall,
                    fontFamily = FontFamily.Monospace,
                )
            }

            if (state.testMessage.isNotBlank()) {
                val containerColor = when (state.testOutcome) {
                    ConnectionTestOutcome.OK -> MaterialTheme.colorScheme.primaryContainer
                    ConnectionTestOutcome.TESTING, ConnectionTestOutcome.IDLE ->
                        MaterialTheme.colorScheme.surfaceVariant
                    else -> MaterialTheme.colorScheme.errorContainer
                }
                Card(
                    colors = CardDefaults.cardColors(containerColor = containerColor),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = state.testMessage,
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier.padding(10.dp),
                    )
                }
            }
        }
    }
}

@Composable
fun HostKeyDialogs(
    state: ConnectionUiState,
    onDismissChangedAlert: () -> Unit,
    onForgetHostKey: () -> Unit,
) {
    state.pendingHostKeyPrompt?.let { prompt ->
        AlertDialog(
            onDismissRequest = { prompt.reject() },
            title = { Text("Verify SSH Host Key") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(
                        "First connection to ${prompt.host}:${prompt.port}. " +
                            "Verify the head unit's host key fingerprint before trusting it:",
                    )
                    Text(
                        text = "Algorithm: ${prompt.algorithm}\n${prompt.fingerprint}",
                        fontFamily = FontFamily.Monospace,
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
            },
            confirmButton = {
                Button(onClick = { prompt.accept() }) {
                    Text("Trust & Connect")
                }
            },
            dismissButton = {
                OutlinedButton(onClick = { prompt.reject() }) {
                    Text("Refuse")
                }
            },
        )
    }

    state.hostKeyChangedAlert?.let { alert ->
        AlertDialog(
            onDismissRequest = onDismissChangedAlert,
            title = { Text("Warning: SSH Host Key Changed") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(
                        "The SSH host key for ${alert.host}:${alert.port} does not match the " +
                            "trusted key stored on this phone. Connection was refused.",
                        color = MaterialTheme.colorScheme.error,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = "Expected:\n${alert.expectedFingerprint}\n\nReceived:\n${alert.actualFingerprint}",
                        fontFamily = FontFamily.Monospace,
                        style = MaterialTheme.typography.bodySmall,
                    )
                    Text(
                        "Only clear the stored key if you intentionally connected to a different head unit.",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
            },
            confirmButton = {
                Button(onClick = onDismissChangedAlert) {
                    Text("Close")
                }
            },
            dismissButton = {
                TextButton(onClick = onForgetHostKey) {
                    Text("Forget old key")
                }
            },
        )
    }
}
