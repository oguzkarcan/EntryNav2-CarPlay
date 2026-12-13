package io.github.oguzkarcan.entrynav2installer.ui.carplay

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.lifecycle.viewmodel.compose.viewModel
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayScript
import io.github.oguzkarcan.entrynav2installer.ui.common.ConfirmCommandDialog
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionCard
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import io.github.oguzkarcan.entrynav2installer.ui.common.IGNITION_WARNING_TEXT
import io.github.oguzkarcan.entrynav2installer.ui.common.LogViewCard
import io.github.oguzkarcan.entrynav2installer.ui.common.ProjectCredit
import io.github.oguzkarcan.entrynav2installer.ui.common.ReleaseCard
import io.github.oguzkarcan.entrynav2installer.ui.common.StepsListCard

@Composable
fun CarPlayScreen(
    connectionViewModel: ConnectionViewModel,
    modifier: Modifier = Modifier,
    viewModel: CarPlayViewModel = viewModel(),
) {
    val state by viewModel.uiState.collectAsState()
    val connectionState by connectionViewModel.uiState.collectAsState()

    // Always stop the remote `tail -n 200 -f` session when leaving the CarPlay screen.
    DisposableEffect(Unit) {
        onDispose {
            viewModel.stopLiveTail()
        }
    }

    state.pendingConfirmation?.let { pending ->
        ConfirmCommandDialog(
            title = pending.title,
            commandText = pending.command,
            extraWarning = pending.extraWarning,
            onConfirm = pending::confirm,
            onDismiss = pending::cancel,
        )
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
                text = IGNITION_WARNING_TEXT,
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(12.dp),
            )
        }

        ReleaseCard(
            credit = ProjectCredit(
                projectName = CarPlayScript.PROJECT_NAME,
                author = CarPlayScript.AUTHOR,
                license = CarPlayScript.LICENSE,
                repoUrl = CarPlayScript.REPO_URL,
            ),
            releases = state.releases,
            selectedRelease = state.selectedRelease,
            loadingReleases = state.loadingReleases,
            releasesError = state.releasesError,
            downloading = state.downloading,
            downloadProgress = state.downloadProgress,
            downloadResult = state.downloadResult,
            offlineNotice = state.offlineNotice,
            onRefreshReleases = viewModel::refreshReleases,
            onSelectRelease = viewModel::selectRelease,
            onDownloadSelected = viewModel::downloadSelectedRelease,
        )

        ConnectionCard(
            state = connectionState,
            onHostChange = connectionViewModel::updateHost,
            onPortChange = connectionViewModel::updatePort,
            onUsernameChange = connectionViewModel::updateUsername,
            onPasswordChange = connectionViewModel::updatePassword,
            onRememberPasswordChange = connectionViewModel::updateRememberPassword,
            onAllowNonEthernetChange = connectionViewModel::updateAllowNonEthernetForTesting,
            onTestConnection = connectionViewModel::testConnection,
            onRefreshEthernet = connectionViewModel::refreshEthernetInfo,
            onForgetHostKey = connectionViewModel::forgetHostKeyForCurrentHost,
            onFindHeadUnit = connectionViewModel::findHeadUnit,
            onCancelFindHeadUnit = connectionViewModel::cancelFindHeadUnit,
        )

        Card(modifier = Modifier.fillMaxWidth()) {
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
                        text = "Installed version: ${state.installedVersion}",
                        style = MaterialTheme.typography.bodyMedium,
                        fontFamily = FontFamily.Monospace,
                    )
                    TextButton(
                        enabled = !state.runningAction,
                        onClick = { viewModel.checkInstalledVersion(connectionViewModel) },
                    ) {
                        Text("Check")
                    }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Button(
                        enabled = state.canCheckCar,
                        onClick = { viewModel.checkCar(connectionViewModel) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Check car")
                    }
                    Button(
                        enabled = state.canInstall,
                        onClick = { viewModel.install(connectionViewModel) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Install")
                    }
                }

                if (!state.canInstall) {
                    Text(
                        text = "Run 'Check car' (C1–C4) with a verified release archive first. Any @block keeps Install disabled.",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }

                Row(
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Checkbox(
                        checked = state.keepDataOnUninstall,
                        onCheckedChange = viewModel::setKeepDataOnUninstall,
                    )
                    Text(
                        text = "Keep /var/local/data/CarPlay on uninstall (--keep-data)",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    OutlinedButton(
                        enabled = !state.runningAction,
                        onClick = { viewModel.uninstall(connectionViewModel) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Uninstall")
                    }
                    OutlinedButton(
                        enabled = !state.runningAction,
                        onClick = { viewModel.triggerKillSwitch(connectionViewModel) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Kill switch")
                    }
                    OutlinedButton(
                        enabled = !state.runningAction,
                        onClick = { viewModel.fetchLogs(connectionViewModel) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Get logs")
                    }
                }
            }
        }

        StepsListCard(steps = state.steps)

        CarPlaySettingsCard(
            state = state.settings,
            runningOtherAction = state.runningAction,
            onLoadConfig = { viewModel.loadCarPlayConfig(connectionViewModel) },
            onValueChange = viewModel::updateConfigValue,
            onResetEdits = viewModel::resetConfigEdits,
            onRequestSaveReview = viewModel::requestConfigSaveReview,
            onConfirmSave = { viewModel.confirmSaveCarPlayConfig(connectionViewModel) },
            onDismissSaveReview = viewModel::dismissConfigSaveReview,
        )

        CarPlayDiagnosticsCard(
            state = state.diagnostics,
            runningOtherAction = state.runningAction,
            onRefreshKillSwitch = { viewModel.checkKillSwitchStatus(connectionViewModel) },
            onUndoKillSwitch = { viewModel.undoKillSwitch(connectionViewModel) },
            onSelectTailLog = viewModel::selectTailLog,
            onStartLiveTail = { viewModel.startLiveTail(connectionViewModel) },
            onStopLiveTail = viewModel::stopLiveTail,
            onClearLiveTail = viewModel::clearLiveTail,
            onExportDiagnosticReport = { viewModel.exportDiagnosticReport(connectionViewModel) },
            onReportShared = viewModel::markDiagnosticReportShared,
        )

        LogViewCard(
            logText = state.sessionLog,
            shareFileName = "entrynav2-carplay-session-redacted.txt",
            onClear = viewModel::clearLog,
        )
    }
}
