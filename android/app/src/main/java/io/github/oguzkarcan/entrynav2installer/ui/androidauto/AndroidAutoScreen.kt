package io.github.oguzkarcan.entrynav2installer.ui.androidauto

import android.content.Intent
import android.net.Uri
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
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.lifecycle.viewmodel.compose.viewModel
import io.github.oguzkarcan.entrynav2installer.install.androidauto.AndroidAutoScript
import io.github.oguzkarcan.entrynav2installer.ui.common.ConfirmCommandDialog
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionCard
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import io.github.oguzkarcan.entrynav2installer.ui.common.IGNITION_WARNING_TEXT
import io.github.oguzkarcan.entrynav2installer.ui.common.LogViewCard
import io.github.oguzkarcan.entrynav2installer.ui.common.ProjectCredit
import io.github.oguzkarcan.entrynav2installer.ui.common.ReleaseCard
import io.github.oguzkarcan.entrynav2installer.ui.common.StepsListCard

@Composable
fun AndroidAutoScreen(
    connectionViewModel: ConnectionViewModel,
    modifier: Modifier = Modifier,
    viewModel: AndroidAutoViewModel = viewModel(),
) {
    val context = LocalContext.current
    val state by viewModel.uiState.collectAsState()
    val connectionState by connectionViewModel.uiState.collectAsState()

    fun openUrl(url: String) {
        runCatching {
            context.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url)))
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

        if (state.isNewerThanScriptTarget) {
            Card(
                colors = CardDefaults.cardColors(
                    containerColor = MaterialTheme.colorScheme.errorContainer,
                ),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = "Install steps were written for ${AndroidAutoScript.SCRIPT_TARGET_VERSION}. Check the upstream guide.",
                    style = MaterialTheme.typography.bodySmall,
                    fontWeight = FontWeight.SemiBold,
                    modifier = Modifier.padding(12.dp),
                )
            }
        }

        ReleaseCard(
            credit = ProjectCredit(
                projectName = AndroidAutoScript.PROJECT_NAME,
                author = AndroidAutoScript.AUTHOR,
                license = AndroidAutoScript.LICENSE,
                repoUrl = AndroidAutoScript.REPO_URL,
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
        )

        Card(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(14.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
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
                        text = "Run 'Check car' (A1–A5) with a verified release archive first. " +
                            "Any @block stops install (except wireless-only alps/uuid/spp).",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    val tag = state.selectedRelease?.tagName ?: "v${AndroidAutoScript.SCRIPT_TARGET_VERSION}"
                    OutlinedButton(
                        onClick = { openUrl(AndroidAutoScript.upstreamInstallationDocUrl(tag)) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Uninstall guide")
                    }
                    OutlinedButton(
                        enabled = !state.runningAction,
                        onClick = { viewModel.fetchLogs(connectionViewModel) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Get logs")
                    }
                }

                Text(
                    text = "Uninstall is not run automatically for Android Auto (see upstream docs for whether /opt/hmi/data/ro/Plugins existed prior to install).",
                    style = MaterialTheme.typography.bodySmall,
                )
            }
        }

        StepsListCard(steps = state.steps)

        LogViewCard(
            logText = state.sessionLog,
            shareFileName = "entrynav2-android-auto-session-redacted.txt",
            onClear = viewModel::clearLog,
        )
    }
}
