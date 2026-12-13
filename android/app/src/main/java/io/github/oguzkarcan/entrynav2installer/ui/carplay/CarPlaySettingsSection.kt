package io.github.oguzkarcan.entrynav2installer.ui.carplay

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilterChip
import androidx.compose.material3.HorizontalDivider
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
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayConfigDocument
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayConfigSpec
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayScript
import io.github.oguzkarcan.entrynav2installer.install.carplay.ConfigCategory
import io.github.oguzkarcan.entrynav2installer.install.carplay.ConfigFieldType
import io.github.oguzkarcan.entrynav2installer.ui.common.IGNITION_WARNING_TEXT

data class CarPlaySettingsUiState(
    val loaded: Boolean = false,
    val fileExistedOnCar: Boolean = false,
    val loading: Boolean = false,
    val saving: Boolean = false,
    val document: CarPlayConfigDocument? = null,
    val editorValues: Map<String, String> = emptyMap(),
    val validationErrors: Map<String, String> = emptyMap(),
    val statusMessage: String? = null,
    val restartRequiredNotice: Boolean = false,
    val pendingDiffPreview: String? = null,
) {
    val serializedPreview: String?
        get() = document?.serializeWithEdits(editorValues)

    val hasChanges: Boolean
        get() {
            val doc = document ?: return false
            return doc.serializeWithEdits(editorValues) != doc.rawText
        }

    val canReviewAndSave: Boolean
        get() = loaded && !loading && !saving && hasChanges && validationErrors.isEmpty()
}

@Composable
fun CarPlaySettingsCard(
    state: CarPlaySettingsUiState,
    runningOtherAction: Boolean,
    onLoadConfig: () -> Unit,
    onValueChange: (key: String, value: String) -> Unit,
    onResetEdits: () -> Unit,
    onRequestSaveReview: () -> Unit,
    onConfirmSave: () -> Unit,
    onDismissSaveReview: () -> Unit,
    modifier: Modifier = Modifier,
) {
    var expanded by remember { mutableStateOf(false) }

    state.pendingDiffPreview?.let { diffText ->
        ConfigDiffReviewDialog(
            diffText = diffText,
            onConfirm = onConfirmSave,
            onDismiss = onDismissSaveReview,
        )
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
                        text = "CarPlay Settings (carplay.conf)",
                        style = MaterialTheme.typography.titleMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = CarPlayConfigDocument.REMOTE_PATH,
                        style = MaterialTheme.typography.bodySmall,
                        fontFamily = FontFamily.Monospace,
                    )
                }
                TextButton(onClick = { expanded = !expanded }) {
                    Text(if (expanded) "Hide" else "Open")
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                OutlinedButton(
                    enabled = !runningOtherAction && !state.loading && !state.saving,
                    onClick = {
                        expanded = true
                        onLoadConfig()
                    },
                    modifier = Modifier.weight(1f),
                ) {
                    Text(
                        when {
                            state.loading -> "Reading..."
                            state.loaded -> "Reload carplay.conf"
                            else -> "Read carplay.conf"
                        },
                    )
                }
            }

            state.statusMessage?.let { msg ->
                Text(
                    text = msg,
                    style = MaterialTheme.typography.bodySmall,
                    color = if (msg.startsWith("Error") || msg.startsWith("Failed")) {
                        MaterialTheme.colorScheme.error
                    } else {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    },
                )
            }

            if (state.restartRequiredNotice) {
                Card(
                    colors = CardDefaults.cardColors(
                        containerColor = MaterialTheme.colorScheme.tertiaryContainer,
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = "Saved to ${CarPlayConfigDocument.REMOTE_PATH} (backup at carplay.conf.bak). " +
                            "A CarPlay restart (Stop + Start in iDrive) or head-unit reboot is needed for changes to take effect.",
                        style = MaterialTheme.typography.bodySmall,
                        fontWeight = FontWeight.SemiBold,
                        modifier = Modifier.padding(10.dp),
                    )
                }
            }

            if (expanded && state.loaded) {
                val unknownKeys = state.document?.unknownKeys.orEmpty()
                if (unknownKeys.isNotEmpty()) {
                    Text(
                        text = "Preserving additional keys unchanged: ${unknownKeys.joinToString(", ")}",
                        style = MaterialTheme.typography.bodySmall,
                        fontFamily = FontFamily.Monospace,
                    )
                }

                ConfigCategory.entries.forEach { category ->
                    val specs = CarPlayConfigDocument.KNOWN_SPECS.filter { it.category == category }
                    if (specs.isNotEmpty()) {
                        HorizontalDivider()
                        Text(
                            text = category.title,
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.Bold,
                        )
                        specs.forEach { spec ->
                            ConfigFieldRow(
                                spec = spec,
                                value = state.editorValues[spec.key] ?: spec.defaultValue,
                                error = state.validationErrors[spec.key],
                                onValueChange = { onValueChange(spec.key, it) },
                            )
                        }
                    }
                }

                HorizontalDivider()

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    OutlinedButton(
                        enabled = state.hasChanges && !state.saving,
                        onClick = onResetEdits,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text("Reset edits")
                    }
                    Button(
                        enabled = state.canReviewAndSave && !runningOtherAction,
                        onClick = onRequestSaveReview,
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(if (state.saving) "Saving..." else "Review diff & Save")
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ConfigFieldRow(
    spec: CarPlayConfigSpec,
    value: String,
    error: String?,
    onValueChange: (String) -> Unit,
) {
    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        when (val type = spec.type) {
            is ConfigFieldType.BoolToggle -> {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column(modifier = Modifier.weight(1f).padding(end = 8.dp)) {
                        Text(
                            text = "${spec.label} (${spec.key})",
                            style = MaterialTheme.typography.bodyMedium,
                            fontWeight = FontWeight.Medium,
                        )
                        Text(
                            text = spec.help,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Switch(
                        checked = CarPlayConfigDocument.normalizeBool(value) == "1",
                        onCheckedChange = { checked -> onValueChange(if (checked) "1" else "0") },
                    )
                }
            }

            is ConfigFieldType.Choice -> {
                Text(
                    text = "${spec.label} (${spec.key})",
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = spec.help,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    type.options.forEach { opt ->
                        FilterChip(
                            selected = value == opt,
                            onClick = { onValueChange(opt) },
                            label = { Text(opt) },
                        )
                    }
                }
            }

            is ConfigFieldType.OptionalBool -> {
                Text(
                    text = "${spec.label} (${spec.key})",
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = spec.help,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                val normalized = if (value.isEmpty()) "" else (CarPlayConfigDocument.normalizeBool(value) ?: "")
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    listOf("" to "Auto", "0" to "0 (LHD)", "1" to "1 (RHD)").forEach { (v, label) ->
                        FilterChip(
                            selected = normalized == v,
                            onClick = { onValueChange(v) },
                            label = { Text(label) },
                        )
                    }
                }
            }

            is ConfigFieldType.IntRange -> {
                Text(
                    text = "${spec.label} (${spec.key})",
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = spec.help,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                OutlinedTextField(
                    value = value,
                    onValueChange = { next -> onValueChange(next.filter(Char::isDigit)) },
                    singleLine = true,
                    isError = error != null,
                    supportingText = error?.let { { Text(it) } },
                    placeholder = { Text("${type.min}..${type.max} (default ${spec.defaultValue})") },
                    modifier = Modifier.fillMaxWidth(),
                )
            }

            is ConfigFieldType.Text -> {
                Text(
                    text = "${spec.label} (${spec.key})",
                    style = MaterialTheme.typography.bodyMedium,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = spec.help,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                OutlinedTextField(
                    value = value,
                    onValueChange = onValueChange,
                    singleLine = true,
                    isError = error != null,
                    supportingText = error?.let { { Text(it) } },
                    placeholder = if (type.placeholder.isNotEmpty()) {
                        { Text(type.placeholder) }
                    } else {
                        null
                    },
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        }
    }
}

@Composable
private fun ConfigDiffReviewDialog(
    diffText: String,
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
    AlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("Review carplay.conf Diff") },
        text = {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .heightIn(max = 380.dp)
                    .verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Text(
                    text = IGNITION_WARNING_TEXT,
                    color = MaterialTheme.colorScheme.error,
                    fontWeight = FontWeight.SemiBold,
                    style = MaterialTheme.typography.bodySmall,
                )
                Text(
                    text = "A CarPlay restart (Stop + Start in iDrive) or head-unit reboot is needed after saving.",
                    style = MaterialTheme.typography.bodySmall,
                    fontWeight = FontWeight.Medium,
                )
                Text(
                    text = "Changes:",
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                )
                Card(
                    colors = CardDefaults.cardColors(
                        containerColor = MaterialTheme.colorScheme.surfaceVariant,
                    ),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(
                        text = diffText,
                        fontFamily = FontFamily.Monospace,
                        style = MaterialTheme.typography.bodySmall,
                        modifier = Modifier.padding(10.dp),
                    )
                }
                Text(
                    text = "Atomic write command (writes .tmp, saves .bak, then mv):",
                    style = MaterialTheme.typography.labelMedium,
                )
                Text(
                    text = "upload -> ${CarPlayScript.REMOTE_CONFIG_TMP_PATH}\n${CarPlayScript.CMD_COMMIT_CONFIG}",
                    fontFamily = FontFamily.Monospace,
                    style = MaterialTheme.typography.bodySmall,
                )
            }
        },
        confirmButton = {
            Button(onClick = onConfirm) {
                Text("Write carplay.conf")
            }
        },
        dismissButton = {
            OutlinedButton(onClick = onDismiss) {
                Text("Cancel")
            }
        },
    )
}
