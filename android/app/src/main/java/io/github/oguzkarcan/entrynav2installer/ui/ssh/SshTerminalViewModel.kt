package io.github.oguzkarcan.entrynav2installer.ui.ssh

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import io.github.oguzkarcan.entrynav2installer.ssh.AnsiTerminalBuffer
import io.github.oguzkarcan.entrynav2installer.ssh.InteractiveShell
import io.github.oguzkarcan.entrynav2installer.ssh.TerminalSpan
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import java.io.IOException

data class SshTerminalUiState(
    val connected: Boolean = false,
    val connecting: Boolean = false,
    val statusMessage: String = "Disconnected",
    val inputLine: String = "",
    val lines: List<List<TerminalSpan>> = emptyList(),
    val cols: Int = 80,
    val rows: Int = 24,
)

class SshTerminalViewModel(application: Application) : AndroidViewModel(application) {
    private val buffer = AnsiTerminalBuffer()
    private val _uiState = MutableStateFlow(SshTerminalUiState())
    val uiState: StateFlow<SshTerminalUiState> = _uiState.asStateFlow()

    private var sessionJob: Job? = null
    private var activeShell: InteractiveShell? = null
    private var closeSignal: CompletableDeferred<Unit>? = null

    val quickCommands: List<Pair<String, String>> = listOf(
        "version" to "cat /etc/version",
        "df -k /" to "df -k /",
        "uptime" to "uptime",
        "CarPlay app.log" to "tail -n 100 /var/local/data/CarPlay/app.log",
        "CarPlay svc.log" to "tail -n 100 /tmp/entry-carplay-service.log",
        "AA app.log" to "tail -n 100 /var/local/data/AA/app.log",
        "AA svc.log" to "tail -n 100 /var/local/data/AA/service.log",
        "AA tmp log" to "tail -n 100 /tmp/entry-aa-service.log",
    )

    fun updateInputLine(text: String) {
        _uiState.update { it.copy(inputLine = text) }
    }

    /**
     * Pastes a quick command into the input field WITHOUT running it (§6.3).
     */
    fun pasteQuickCommand(command: String) {
        _uiState.update { it.copy(inputLine = command) }
    }

    fun clearScreen() {
        buffer.clear()
        _uiState.update { it.copy(lines = buffer.snapshotLines()) }
    }

    fun plainLogText(): String = buffer.plainText()

    fun connect(connectionViewModel: ConnectionViewModel) {
        if (_uiState.value.connected || _uiState.value.connecting) return
        val cols = _uiState.value.cols
        val rows = _uiState.value.rows

        sessionJob = viewModelScope.launch {
            _uiState.update {
                it.copy(
                    connecting = true,
                    statusMessage = "Connecting PTY (xterm ${cols}x$rows)...",
                )
            }
            val done = CompletableDeferred<Unit>()
            closeSignal = done
            try {
                connectionViewModel.withSshSession { session ->
                    val shell = session.openShell(term = "xterm", cols = cols, rows = rows)
                    activeShell = shell
                    _uiState.update {
                        it.copy(
                            connecting = false,
                            connected = true,
                            statusMessage = "Connected (${session.host}:${session.port})",
                        )
                    }

                    val readerJob = launch {
                        shell.output.collect { chunk ->
                            buffer.feed(String(chunk, Charsets.UTF_8))
                            _uiState.update { it.copy(lines = buffer.snapshotLines()) }
                        }
                        done.complete(Unit)
                    }

                    try {
                        done.await()
                    } finally {
                        readerJob.cancel()
                        shell.close()
                        activeShell = null
                    }
                }
            } catch (e: IOException) {
                buffer.feed("\r\n[SSH error: ${e.message ?: e.javaClass.simpleName}]\r\n")
                _uiState.update {
                    it.copy(
                        lines = buffer.snapshotLines(),
                        statusMessage = "Error: ${e.message ?: e.javaClass.simpleName}",
                    )
                }
            } finally {
                activeShell = null
                closeSignal = null
                _uiState.update {
                    it.copy(
                        connecting = false,
                        connected = false,
                        statusMessage = if (it.statusMessage.startsWith("Error:")) it.statusMessage else "Disconnected",
                    )
                }
            }
        }
    }

    fun disconnect() {
        closeSignal?.complete(Unit)
        sessionJob?.cancel()
    }

    fun sendInputLine() {
        val text = _uiState.value.inputLine
        _uiState.update { it.copy(inputLine = "") }
        sendRaw((text + "\n").toByteArray(Charsets.UTF_8))
    }

    fun sendCtrlC() = sendRaw(byteArrayOf(0x03))
    fun sendTab() = sendRaw(byteArrayOf(0x09))
    fun sendArrowUp() = sendRaw("\u001b[A".toByteArray(Charsets.US_ASCII))
    fun sendArrowDown() = sendRaw("\u001b[B".toByteArray(Charsets.US_ASCII))
    fun sendEsc() = sendRaw(byteArrayOf(0x1B))

    fun sendRaw(bytes: ByteArray) {
        val shell = activeShell ?: return
        viewModelScope.launch {
            runCatching { shell.write(bytes) }
        }
    }

    fun updateTerminalDimensions(cols: Int, rows: Int) {
        val clampedCols = cols.coerceIn(40, 160)
        val clampedRows = rows.coerceIn(12, 60)
        val cur = _uiState.value
        if (cur.cols == clampedCols && cur.rows == clampedRows) return
        _uiState.update { it.copy(cols = clampedCols, rows = clampedRows) }
        val shell = activeShell ?: return
        viewModelScope.launch {
            shell.resize(clampedCols, clampedRows)
        }
    }

    override fun onCleared() {
        disconnect()
        super.onCleared()
    }
}
