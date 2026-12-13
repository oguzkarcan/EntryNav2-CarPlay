package io.github.oguzkarcan.entrynav2installer.ui.common

import android.content.Context
import android.content.Intent
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.core.content.FileProvider
import io.github.oguzkarcan.entrynav2installer.install.LogRedactor
import io.github.oguzkarcan.entrynav2installer.install.StepStatus
import io.github.oguzkarcan.entrynav2installer.install.StepUiState
import java.io.File

@Composable
fun StepsListCard(
    steps: List<StepUiState>,
    modifier: Modifier = Modifier,
) {
    if (steps.isEmpty()) return
    Card(modifier = modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(14.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                text = "Steps",
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            steps.forEach { step ->
                val badge = when (step.status) {
                    StepStatus.PENDING -> "PENDING"
                    StepStatus.RUNNING -> "RUNNING"
                    StepStatus.OK -> "OK ✓"
                    StepStatus.WARN -> "WARN !"
                    StepStatus.FAILED -> "FAILED ✗"
                }
                val bg = when (step.status) {
                    StepStatus.OK -> MaterialTheme.colorScheme.primaryContainer
                    StepStatus.WARN -> MaterialTheme.colorScheme.tertiaryContainer
                    StepStatus.FAILED -> MaterialTheme.colorScheme.errorContainer
                    StepStatus.RUNNING -> MaterialTheme.colorScheme.secondaryContainer
                    StepStatus.PENDING -> MaterialTheme.colorScheme.surfaceVariant
                }
                Card(
                    colors = CardDefaults.cardColors(containerColor = bg),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(
                        modifier = Modifier.padding(10.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                text = "${step.id} · ${step.title}" + if (step.writesToCar) " [writes]" else "",
                                fontWeight = FontWeight.SemiBold,
                                style = MaterialTheme.typography.bodyMedium,
                                modifier = Modifier.weight(1f),
                            )
                            Text(
                                text = badge,
                                fontWeight = FontWeight.Bold,
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                        if (step.summary.isNotBlank()) {
                            Text(
                                text = step.summary,
                                style = MaterialTheme.typography.bodySmall,
                            )
                        }
                        if (step.output.isNotBlank()) {
                            Text(
                                text = step.output.trimEnd().takeLast(1200),
                                fontFamily = FontFamily.Monospace,
                                style = MaterialTheme.typography.bodySmall,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
fun LogViewCard(
    logText: String,
    shareFileName: String,
    onClear: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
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
                    text = "Session Log",
                    style = MaterialTheme.typography.titleMedium,
                    fontWeight = FontWeight.SemiBold,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    TextButton(
                        enabled = logText.isNotBlank(),
                        onClick = onClear,
                    ) {
                        Text("Clear")
                    }
                    OutlinedButton(
                        enabled = logText.isNotBlank(),
                        onClick = { shareRedactedLog(context, shareFileName, logText) },
                    ) {
                        Text("Share (redacted)")
                    }
                }
            }
            Text(
                text = "MACs, VINs, serials, UDIDs, and non-169.254.x.x IPs are redacted automatically before sharing.",
                style = MaterialTheme.typography.bodySmall,
            )
            Card(
                colors = CardDefaults.cardColors(
                    containerColor = MaterialTheme.colorScheme.surfaceVariant,
                ),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Text(
                    text = logText.ifBlank { "(no output yet)" },
                    fontFamily = FontFamily.Monospace,
                    style = MaterialTheme.typography.bodySmall,
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(min = 80.dp, max = 260.dp)
                        .verticalScroll(rememberScrollState())
                        .padding(10.dp),
                )
            }
        }
    }
}

fun shareRedactedLog(context: Context, fileName: String, rawLog: String) {
    val redacted = LogRedactor.redact(rawLog)
    val dir = File(context.cacheDir, "logs").apply { mkdirs() }
    val safeName = fileName.replace(Regex("[^A-Za-z0-9._-]"), "_")
    val outFile = File(dir, safeName)
    outFile.writeText(redacted, Charsets.UTF_8)
    val uri = FileProvider.getUriForFile(
        context,
        "${context.packageName}.fileprovider",
        outFile,
    )
    val intent = Intent(Intent.ACTION_SEND).apply {
        type = "text/plain"
        putExtra(Intent.EXTRA_STREAM, uri)
        putExtra(Intent.EXTRA_SUBJECT, safeName)
        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
    }
    runCatching {
        context.startActivity(Intent.createChooser(intent, "Share redacted log"))
    }
}
