package io.github.oguzkarcan.entrynav2installer.ui.carplay

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayScript
import io.github.oguzkarcan.entrynav2installer.install.carplay.DiagnosticReportBuilder
import io.github.oguzkarcan.entrynav2installer.install.carplay.KillSwitchState
import io.github.oguzkarcan.entrynav2installer.ui.common.shareRedactedLog

data class CarPlayDiagnosticsUiState(
    val killSwitchState: KillSwitchState = KillSwitchState.UNKNOWN,
    val selectedTailLogPath: String = CarPlayScript.LOG_PATH_SERVICE,
    val liveTailRunning: Boolean = false,
    val liveTailStatus: String = "Stopped",
    val liveTailLines: List<String> = emptyList(),
    val exportingReport: Boolean = false,
    val exportStatus: String? = null,
    val readyDiagnosticReport: String? = null,
)

@Composable
fun CarPlayDiagnosticsCard(
    state: CarPlayDiagnosticsUiState,
    runningOtherAction: Boolean,
    onRefreshKillSwitch: () -> Unit,
    onUndoKillSwitch: () -> Unit,
    onSelectTailLog: (String) -> Unit,
    onStartLiveTail: () -> Unit,
    onStopLiveTail: () -> Unit,
    onClearLiveTail: () -> Unit,
    onExportDiagnosticReport: () -> Unit,
    onReportShared: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val tailScrollState = rememberScrollState()

    LaunchedEffect(state.liveTailLines.size) {
        if (state.liveTailLines.isNotEmpty()) {
            tailScrollState.scrollTo(tailScrollState.maxValue)
        }
    }

    LaunchedEffect(state.readyDiagnosticReport) {
        val report = state.readyDiagnosticReport
        if (report != null) {
            shareRedactedLog(context, DiagnosticReportBuilder.SHARE_FILE_NAME, report)
            onReportShared()
        }
    }

    Card(modifier = modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Text(
                text = "CarPlay Diagnostics",
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )

            // (c) Kill-switch status + Undo kill switch
            val ksBg = when (state.killSwitchState) {
                KillSwitchState.ON -> MaterialTheme.colorScheme.errorContainer
                KillSwitchState.OFF -> MaterialTheme.colorScheme.primaryContainer
                KillSwitchState.UNKNOWN -> MaterialTheme.colorScheme.surfaceVariant
            }
            Card(
                colors = CardDefaults.cardColors(containerColor = ksBg),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(
                    modifier = Modifier.padding(10.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = "Kill switch: ${state.killSwitchState.label}",
                            style = MaterialTheme.typography.bodySmall,
                            fontWeight = FontWeight.SemiBold,
                            modifier = Modifier.weight(1f),
                        )
                        TextButton(
                            enabled = !runningOtherAction,
                            onClick = onRefreshKillSwitch,
                        ) {
                            Text("Check")
                        }
                    }
                    if (state.killSwitchState == KillSwitchState.ON) {
                        Button(
                            enabled = !runningOtherAction,
                            onClick = onUndoKillSwitch,
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text("Undo kill switch (rm -f killswitch)")
                        }
                    }
                }
            }

            HorizontalDivider()

            // (b) Export diagnostic report
            Text(
                text = "Diagnostic Report",
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
            )
            Text(
                text = "Collects /etc/version, df -k /, uptime, carplayd --compat, carplay.conf, last 500 log lines, and kill-switch/crash-guard state, redacts PII, and shares one .txt.",
                style = MaterialTheme.typography.bodySmall,
            )
            OutlinedButton(
                enabled = !runningOtherAction && !state.exportingReport,
                onClick = onExportDiagnosticReport,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(if (state.exportingReport) "Collecting report..." else "Export diagnostic report")
            }
            state.exportStatus?.let { status ->
                Text(
                    text = status,
                    style = MaterialTheme.typography.bodySmall,
                    fontFamily = FontFamily.Monospace,
                )
            }

            HorizontalDivider()

            // (a) Live log tail (tail -n 200 -f, stops on screen leave)
            Text(
                text = "Live Log Tail (tail -n 200 -f)",
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                FilterChip(
                    selected = state.selectedTailLogPath == CarPlayScript.LOG_PATH_SERVICE,
                    onClick = { onSelectTailLog(CarPlayScript.LOG_PATH_SERVICE) },
                    enabled = !state.liveTailRunning,
                    label = { Text("entry-carplay-service.log") },
                )
                FilterChip(
                    selected = state.selectedTailLogPath == CarPlayScript.LOG_PATH_APP,
                    onClick = { onSelectTailLog(CarPlayScript.LOG_PATH_APP) },
                    enabled = !state.liveTailRunning,
                    label = { Text("app.log") },
                )
            }
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                if (state.liveTailRunning) {
                    Button(
                        onClick = onStopLiveTail,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Stop live tail")
                    }
                } else {
                    OutlinedButton(
                        enabled = !runningOtherAction,
                        onClick = onStartLiveTail,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Start live tail")
                    }
                }
                TextButton(
                    enabled = state.liveTailLines.isNotEmpty(),
                    onClick = onClearLiveTail,
                ) {
                    Text("Clear")
                }
            }
            Text(
                text = "Status: ${state.liveTailStatus} (stops automatically when leaving this screen)",
                style = MaterialTheme.typography.bodySmall,
            )
            if (state.liveTailLines.isNotEmpty() || state.liveTailRunning) {
                Card(
                    colors = CardDefaults.cardColors(
                        containerColor = MaterialTheme.colorScheme.surfaceVariant,
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = state.liveTailLines.joinToString("\n").ifBlank { "(waiting for log lines...)" },
                        fontFamily = FontFamily.Monospace,
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(min = 100.dp, max = 260.dp)
                            .verticalScroll(tailScrollState)
                            .padding(10.dp),
                    )
                }
            }
        }
    }
}
