package io.github.oguzkarcan.entrynav2installer.ui.ssh

import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.AssistChip
import androidx.compose.material3.Button
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.withStyle
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.viewmodel.compose.viewModel
import io.github.oguzkarcan.entrynav2installer.ssh.TerminalSpan
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionCard
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import io.github.oguzkarcan.entrynav2installer.ui.common.shareRedactedLog

@Composable
fun SshTabScreen(
    connectionViewModel: ConnectionViewModel,
    modifier: Modifier = Modifier,
    viewModel: SshTerminalViewModel = viewModel(),
) {
    val context = LocalContext.current
    val density = LocalDensity.current
    val state by viewModel.uiState.collectAsState()
    val connectionState by connectionViewModel.uiState.collectAsState()
    var showConnectionCard by rememberSaveable { mutableStateOf(true) }
    val listState = rememberLazyListState()

    LaunchedEffect(state.lines.size) {
        if (state.lines.isNotEmpty()) {
            listState.scrollToItem(state.lines.lastIndex)
        }
    }

    Column(
        modifier = modifier
            .fillMaxSize()
            .padding(12.dp),
        verticalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = state.statusMessage,
                style = MaterialTheme.typography.bodySmall,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.weight(1f),
            )
            TextButton(onClick = { showConnectionCard = !showConnectionCard }) {
                Text(if (showConnectionCard) "Hide settings" else "Connection")
            }
            if (state.connected) {
                OutlinedButton(onClick = viewModel::disconnect) {
                    Text("Disconnect")
                }
            } else {
                Button(
                    enabled = !state.connecting,
                    onClick = {
                        showConnectionCard = false
                        viewModel.connect(connectionViewModel)
                    },
                ) {
                    Text(if (state.connecting) "Connecting..." else "Connect")
                }
            }
        }

        if (showConnectionCard) {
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
        }

        // Terminal viewport (dark monospace scrollback with basic ANSI colors & auto PTY resize)
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .weight(1f)
                .background(Color(0xFF0B1120))
                .onSizeChanged { size ->
                    val charWidthPx = with(density) { 7.5.dp.toPx() }
                    val lineHeightPx = with(density) { 16.dp.toPx() }
                    if (charWidthPx > 0f && lineHeightPx > 0f) {
                        val cols = (size.width / charWidthPx).toInt()
                        val rows = (size.height / lineHeightPx).toInt()
                        viewModel.updateTerminalDimensions(cols, rows)
                    }
                }
                .padding(8.dp),
        ) {
            LazyColumn(
                state = listState,
                modifier = Modifier.fillMaxSize(),
            ) {
                items(state.lines) { spans ->
                    Text(
                        text = spansToAnnotatedString(spans),
                        fontFamily = FontFamily.Monospace,
                        fontSize = 12.sp,
                        lineHeight = 16.sp,
                        color = Color(0xFFE2E8F0),
                    )
                }
            }
        }

        // Quick command chips (paste into input line without executing, per §6.3)
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            viewModel.quickCommands.forEach { (label, cmd) ->
                AssistChip(
                    onClick = { viewModel.pasteQuickCommand(cmd) },
                    label = { Text(label, style = MaterialTheme.typography.labelSmall) },
                )
            }
        }

        // Special keys row: Ctrl-C, Tab, ↑, ↓, Esc + Clear / Share
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            OutlinedButton(enabled = state.connected, onClick = viewModel::sendCtrlC) {
                Text("Ctrl-C")
            }
            OutlinedButton(enabled = state.connected, onClick = viewModel::sendTab) {
                Text("Tab")
            }
            OutlinedButton(enabled = state.connected, onClick = viewModel::sendArrowUp) {
                Text("↑")
            }
            OutlinedButton(enabled = state.connected, onClick = viewModel::sendArrowDown) {
                Text("↓")
            }
            OutlinedButton(enabled = state.connected, onClick = viewModel::sendEsc) {
                Text("Esc")
            }
            TextButton(onClick = viewModel::clearScreen) {
                Text("Clear")
            }
            TextButton(
                onClick = {
                    shareRedactedLog(context, "entrynav2-ssh-terminal-redacted.txt", viewModel.plainLogText())
                },
            ) {
                Text("Share log")
            }
        }

        // Command input row
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            OutlinedTextField(
                value = state.inputLine,
                onValueChange = viewModel::updateInputLine,
                placeholder = { Text("Command (or tap a quick command above)") },
                singleLine = true,
                keyboardOptions = KeyboardOptions(imeAction = ImeAction.Send),
                keyboardActions = KeyboardActions(onSend = { if (state.connected) viewModel.sendInputLine() }),
                modifier = Modifier.weight(1f),
            )
            Button(
                enabled = state.connected,
                onClick = viewModel::sendInputLine,
            ) {
                Text("Send")
            }
        }
    }
}

private fun spansToAnnotatedString(spans: List<TerminalSpan>) = buildAnnotatedString {
    if (spans.isEmpty()) {
        append(" ")
        return@buildAnnotatedString
    }
    spans.forEach { span ->
        withStyle(
            SpanStyle(
                color = ansiColor(span.fgCode),
                fontWeight = if (span.bold) FontWeight.Bold else FontWeight.Normal,
            ),
        ) {
            append(span.text)
        }
    }
}

private fun ansiColor(code: Int?): Color = when (code) {
    30 -> Color(0xFF64748B)
    31 -> Color(0xFFEF4444)
    32 -> Color(0xFF22C55E)
    33 -> Color(0xFFEAB308)
    34 -> Color(0xFF3B82F6)
    35 -> Color(0xFFD946EF)
    36 -> Color(0xFF06B6D4)
    37 -> Color(0xFFE2E8F0)
    90 -> Color(0xFF94A3B8)
    91 -> Color(0xFFF87171)
    92 -> Color(0xFF4ADE80)
    93 -> Color(0xFFFACC15)
    94 -> Color(0xFF60A5FA)
    95 -> Color(0xFFE879F9)
    96 -> Color(0xFF22D3EE)
    97 -> Color(0xFFFFFFFF)
    else -> Color(0xFFE2E8F0)
}
