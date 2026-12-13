package io.github.oguzkarcan.entrynav2installer.ui.common

import android.content.Intent
import android.net.Uri
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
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
import androidx.compose.ui.unit.dp
import io.github.oguzkarcan.entrynav2installer.release.DownloadProgress
import io.github.oguzkarcan.entrynav2installer.release.ReleaseInfo
import io.github.oguzkarcan.entrynav2installer.release.VerifiedDownloadResult

data class ProjectCredit(
    val projectName: String,
    val author: String,
    val license: String,
    val repoUrl: String,
)

@Composable
fun ReleaseCard(
    credit: ProjectCredit,
    releases: List<ReleaseInfo>,
    selectedRelease: ReleaseInfo?,
    loadingReleases: Boolean,
    releasesError: String?,
    downloading: Boolean,
    downloadProgress: DownloadProgress?,
    downloadResult: VerifiedDownloadResult?,
    offlineNotice: String?,
    onRefreshReleases: () -> Unit,
    onSelectRelease: (ReleaseInfo) -> Unit,
    onDownloadSelected: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    var pickerExpanded by remember { mutableStateOf(false) }

    fun openUrl(url: String) {
        if (url.isBlank()) return
        runCatching {
            context.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url)))
        }
    }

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
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = credit.projectName,
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.Bold,
                    )
                    Text(
                        text = "By ${credit.author} · License: ${credit.license}",
                        style = MaterialTheme.typography.bodySmall,
                    )
                }
                TextButton(onClick = { openUrl(credit.repoUrl) }) {
                    Text("Repo")
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Box(modifier = Modifier.weight(1f)) {
                    OutlinedButton(
                        onClick = { if (releases.isNotEmpty()) pickerExpanded = true },
                        enabled = releases.isNotEmpty() && !downloading,
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(
                            text = selectedRelease?.let { r ->
                                val tag = r.tagName
                                if (r.isPrerelease) "$tag (pre-release)" else tag
                            } ?: if (loadingReleases) "Loading releases..." else "No release selected",
                        )
                    }
                    DropdownMenu(
                        expanded = pickerExpanded,
                        onDismissRequest = { pickerExpanded = false },
                    ) {
                        releases.forEach { rel ->
                            DropdownMenuItem(
                                text = {
                                    Text(
                                        if (rel.isPrerelease) "${rel.tagName} (pre-release)" else rel.tagName,
                                    )
                                },
                                onClick = {
                                    pickerExpanded = false
                                    onSelectRelease(rel)
                                },
                            )
                        }
                    }
                }

                OutlinedButton(
                    onClick = onRefreshReleases,
                    enabled = !loadingReleases && !downloading,
                ) {
                    Text("Refresh")
                }
            }

            if (selectedRelease != null && selectedRelease.htmlUrl.isNotBlank()) {
                TextButton(
                    onClick = { openUrl(selectedRelease.htmlUrl) },
                ) {
                    Text("View release notes (${selectedRelease.tagName})")
                }
            }

            if (!offlineNotice.isNullOrBlank()) {
                Text(
                    text = offlineNotice,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.secondary,
                )
            }

            if (!releasesError.isNullOrBlank()) {
                Text(
                    text = releasesError,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.error,
                )
            }

            Button(
                onClick = onDownloadSelected,
                enabled = selectedRelease != null && !downloading,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    when {
                        downloading -> "Downloading & verifying..."
                        downloadResult is VerifiedDownloadResult.Verified -> "Re-verify / Download"
                        else -> "Download & Verify SHA-256"
                    },
                )
            }

            if (downloading) {
                val frac = downloadProgress?.fraction
                if (frac != null) {
                    LinearProgressIndicator(
                        progress = { frac },
                        modifier = Modifier.fillMaxWidth(),
                    )
                    Text(
                        text = "${downloadProgress.bytesDownloaded / 1024} KB / ${downloadProgress.totalBytes / 1024} KB",
                        style = MaterialTheme.typography.bodySmall,
                        fontFamily = FontFamily.Monospace,
                    )
                } else {
                    LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                }
            }

            when (downloadResult) {
                is VerifiedDownloadResult.Verified -> {
                    Card(
                        colors = CardDefaults.cardColors(
                            containerColor = MaterialTheme.colorScheme.primaryContainer,
                        ),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column(modifier = Modifier.padding(10.dp)) {
                            Text(
                                text = "Verified ✓ (ready offline)",
                                fontWeight = FontWeight.Bold,
                                style = MaterialTheme.typography.bodyMedium,
                            )
                            Text(
                                text = "${downloadResult.archiveFile.name}\nSHA-256: ${downloadResult.sha256.take(16)}...",
                                style = MaterialTheme.typography.bodySmall,
                                fontFamily = FontFamily.Monospace,
                            )
                        }
                    }
                }

                is VerifiedDownloadResult.ChecksumMismatch -> {
                    Card(
                        colors = CardDefaults.cardColors(
                            containerColor = MaterialTheme.colorScheme.errorContainer,
                        ),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column(modifier = Modifier.padding(10.dp)) {
                            Text(
                                text = "Checksum mismatch ✗ (upload blocked)",
                                fontWeight = FontWeight.Bold,
                                style = MaterialTheme.typography.bodyMedium,
                            )
                            Text(
                                text = "Expected: ${downloadResult.expected}\nActual:   ${downloadResult.actual}",
                                style = MaterialTheme.typography.bodySmall,
                                fontFamily = FontFamily.Monospace,
                            )
                        }
                    }
                }

                is VerifiedDownloadResult.Failed -> {
                    Card(
                        colors = CardDefaults.cardColors(
                            containerColor = MaterialTheme.colorScheme.errorContainer,
                        ),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(
                            text = "Download error: ${downloadResult.message}",
                            style = MaterialTheme.typography.bodySmall,
                            modifier = Modifier.padding(10.dp),
                        )
                    }
                }

                null -> Unit
            }
        }
    }
}
