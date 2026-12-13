package io.github.oguzkarcan.entrynav2installer.ui.carplay

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import io.github.oguzkarcan.entrynav2installer.install.InstallStep
import io.github.oguzkarcan.entrynav2installer.install.StepRunner
import io.github.oguzkarcan.entrynav2installer.install.StepUiState
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayConfigDocument
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayScript
import io.github.oguzkarcan.entrynav2installer.install.carplay.DiagnosticReportBuilder
import io.github.oguzkarcan.entrynav2installer.install.carplay.KillSwitchState
import io.github.oguzkarcan.entrynav2installer.release.DownloadProgress
import io.github.oguzkarcan.entrynav2installer.release.Downloader
import io.github.oguzkarcan.entrynav2installer.release.GitHubReleases
import io.github.oguzkarcan.entrynav2installer.release.ReleaseAsset
import io.github.oguzkarcan.entrynav2installer.release.ReleaseInfo
import io.github.oguzkarcan.entrynav2installer.release.VerifiedDownloadResult
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import java.io.File
import java.io.IOException

data class PendingWriteConfirmation(
    val title: String,
    val command: String,
    val extraWarning: String? = null,
    private val deferred: CompletableDeferred<Boolean>,
) {
    fun confirm() {
        deferred.complete(true)
    }

    fun cancel() {
        deferred.complete(false)
    }
}

data class CarPlayUiState(
    val releases: List<ReleaseInfo> = emptyList(),
    val selectedRelease: ReleaseInfo? = null,
    val loadingReleases: Boolean = false,
    val releasesError: String? = null,
    val offlineNotice: String? = null,
    val downloading: Boolean = false,
    val downloadProgress: DownloadProgress? = null,
    val downloadResult: VerifiedDownloadResult? = null,
    val runningAction: Boolean = false,
    val checkPassedForTag: String? = null,
    val installedVersion: String = "unknown",
    val keepDataOnUninstall: Boolean = false,
    val steps: List<StepUiState> = emptyList(),
    val sessionLog: String = "",
    val pendingConfirmation: PendingWriteConfirmation? = null,
    val settings: CarPlaySettingsUiState = CarPlaySettingsUiState(),
    val diagnostics: CarPlayDiagnosticsUiState = CarPlayDiagnosticsUiState(),
) {
    val canCheckCar: Boolean
        get() = !runningAction && downloadResult is VerifiedDownloadResult.Verified

    val canInstall: Boolean
        get() = !runningAction &&
            downloadResult is VerifiedDownloadResult.Verified &&
            selectedRelease != null &&
            checkPassedForTag == selectedRelease.tagName
}

class CarPlayViewModel(application: Application) : AndroidViewModel(application) {
    private val releasesClient = GitHubReleases(File(application.filesDir, "releases"))
    private val downloader = Downloader(File(application.filesDir, "downloads"))
    private val logsDir = File(application.filesDir, "pulled_logs/carplay")
    private val configWorkDir = File(application.filesDir, "config_work/carplay")

    private val _uiState = MutableStateFlow(CarPlayUiState())
    val uiState: StateFlow<CarPlayUiState> = _uiState.asStateFlow()
    private var liveTailJob: Job? = null

    init {
        loadCachedAndRefresh()
    }

    private fun loadCachedAndRefresh() {
        val cached = releasesClient.loadCachedReleases(CarPlayScript.REPO_OWNER, CarPlayScript.REPO_NAME)
        val offlineTags = downloader.listOfflineTags(PROJECT_ID)
        if (cached.isNotEmpty()) {
            applyReleases(cached, offlineNotice = null)
        } else if (offlineTags.isNotEmpty()) {
            val synthetic = offlineTags.map { tag ->
                val dir = downloader.releaseDir(PROJECT_ID, tag)
                val files = dir.listFiles().orEmpty()
                val assets = files.filter { it.isFile && !it.name.endsWith(".part") }.map { f ->
                    ReleaseAsset(name = f.name, downloadUrl = "", sizeBytes = f.length())
                }
                ReleaseInfo(
                    tagName = tag,
                    name = "$tag (offline cache)",
                    htmlUrl = "${CarPlayScript.REPO_URL}/releases/tag/$tag",
                    publishedAt = "",
                    isPrerelease = false,
                    isDraft = false,
                    assets = assets,
                )
            }
            applyReleases(synthetic, offlineNotice = "Offline mode: showing downloaded releases.")
        }
        refreshReleases()
    }

    fun refreshReleases() {
        viewModelScope.launch {
            _uiState.update { it.copy(loadingReleases = true, releasesError = null) }
            try {
                val list = releasesClient.fetchReleases(CarPlayScript.REPO_OWNER, CarPlayScript.REPO_NAME)
                applyReleases(list, offlineNotice = null)
            } catch (e: IOException) {
                val hasCached = _uiState.value.releases.isNotEmpty()
                _uiState.update {
                    it.copy(
                        loadingReleases = false,
                        offlineNotice = if (hasCached) {
                            "Offline (no internet): using cached release list. Install works offline."
                        } else {
                            null
                        },
                        releasesError = if (hasCached) null else "Could not fetch releases: ${e.message}",
                    )
                }
            }
        }
    }

    private fun applyReleases(list: List<ReleaseInfo>, offlineNotice: String?) {
        val currentTag = _uiState.value.selectedRelease?.tagName
        val selected = list.firstOrNull { it.tagName == currentTag }
            ?: list.firstOrNull { !it.isPrerelease }
            ?: list.firstOrNull()
        _uiState.update {
            it.copy(
                releases = list,
                selectedRelease = selected,
                loadingReleases = false,
                offlineNotice = offlineNotice,
                releasesError = null,
            )
        }
        selected?.let { checkLocalVerification(it) }
    }

    fun selectRelease(release: ReleaseInfo) {
        _uiState.update {
            it.copy(
                selectedRelease = release,
                downloadResult = null,
                downloadProgress = null,
                checkPassedForTag = if (it.checkPassedForTag == release.tagName) it.checkPassedForTag else null,
            )
        }
        checkLocalVerification(release)
    }

    private fun checkLocalVerification(release: ReleaseInfo) {
        val archive = CarPlayScript.findArchiveAsset(release) ?: return
        val checksum = CarPlayScript.findChecksumAsset(release) ?: return
        val existing = downloader.checkOfflineVerified(
            projectId = PROJECT_ID,
            tagName = release.tagName,
            archiveName = archive.name,
            checksumName = checksum.name,
        )
        if (existing != null) {
            _uiState.update { it.copy(downloadResult = existing) }
        }
    }

    fun downloadSelectedRelease() {
        val release = _uiState.value.selectedRelease ?: return
        val archive = CarPlayScript.findArchiveAsset(release)
        val checksum = CarPlayScript.findChecksumAsset(release)
        if (archive == null || checksum == null) {
            _uiState.update {
                it.copy(
                    downloadResult = VerifiedDownloadResult.Failed(
                        "Release ${release.tagName} is missing its .tar.gz archive or SHA256SUMS asset.",
                    ),
                )
            }
            return
        }

        viewModelScope.launch {
            _uiState.update {
                it.copy(
                    downloading = true,
                    downloadProgress = DownloadProgress(0L, archive.sizeBytes),
                    downloadResult = null,
                )
            }
            val result = downloader.downloadAndVerify(
                projectId = PROJECT_ID,
                tagName = release.tagName,
                archiveAsset = archive,
                checksumAsset = checksum,
                onProgress = { p -> _uiState.update { it.copy(downloadProgress = p) } },
            )
            _uiState.update { it.copy(downloading = false, downloadResult = result) }
        }
    }

    fun setKeepDataOnUninstall(keep: Boolean) {
        _uiState.update { it.copy(keepDataOnUninstall = keep) }
    }

    fun clearLog() {
        _uiState.update { it.copy(sessionLog = "") }
    }

    private fun appendLog(line: String) {
        _uiState.update { it.copy(sessionLog = it.sessionLog + line + "\n") }
    }

    private suspend fun requestWriteConfirmation(step: InstallStep, extraWarning: String? = null): Boolean {
        val deferred = CompletableDeferred<Boolean>()
        _uiState.update {
            it.copy(
                pendingConfirmation = PendingWriteConfirmation(
                    title = "Confirm ${step.id}: ${step.title}",
                    command = step.command,
                    extraWarning = extraWarning,
                    deferred = deferred,
                ),
            )
        }
        return try {
            deferred.await()
        } finally {
            _uiState.update { it.copy(pendingConfirmation = null) }
        }
    }

    private fun updateStepState(updated: StepUiState) {
        _uiState.update { state ->
            val current = state.steps.toMutableList()
            val idx = current.indexOfFirst { it.id == updated.id }
            if (idx >= 0) {
                current[idx] = updated
            } else {
                current.add(updated)
            }
            state.copy(steps = current)
        }
    }

    fun checkCar(connectionViewModel: ConnectionViewModel) {
        val verified = _uiState.value.downloadResult as? VerifiedDownloadResult.Verified ?: return
        val release = _uiState.value.selectedRelease ?: return

        viewModelScope.launch {
            _uiState.update {
                it.copy(
                    runningAction = true,
                    checkPassedForTag = null,
                    steps = emptyList(),
                )
            }
            try {
                connectionViewModel.withSshSession { session ->
                    val steps = CarPlayScript.checkSteps(verified.archiveFile)
                    val summary = StepRunner(session).run(
                        steps = steps,
                        confirmWriteStep = { false },
                        onStepState = ::updateStepState,
                        onLogLine = ::appendLog,
                    )
                    if (summary.allSucceeded) {
                        _uiState.update { it.copy(checkPassedForTag = release.tagName) }
                    }
                }
            } catch (e: IOException) {
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun install(connectionViewModel: ConnectionViewModel) {
        if (!_uiState.value.canInstall) return
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            try {
                connectionViewModel.withSshSession { session ->
                    StepRunner(session).run(
                        steps = CarPlayScript.installSteps(),
                        confirmWriteStep = { step -> requestWriteConfirmation(step) },
                        onStepState = ::updateStepState,
                        onLogLine = ::appendLog,
                    )
                }
            } catch (e: IOException) {
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun uninstall(connectionViewModel: ConnectionViewModel) {
        val keepData = _uiState.value.keepDataOnUninstall
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true, steps = emptyList()) }
            try {
                connectionViewModel.withSshSession { session ->
                    StepRunner(session).run(
                        steps = CarPlayScript.uninstallSteps(keepData),
                        confirmWriteStep = { step -> requestWriteConfirmation(step) },
                        onStepState = ::updateStepState,
                        onLogLine = ::appendLog,
                    )
                }
            } catch (e: IOException) {
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun triggerKillSwitch(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            try {
                connectionViewModel.withSshSession { session ->
                    val summary = StepRunner(session).run(
                        steps = listOf(CarPlayScript.killSwitchStep()),
                        confirmWriteStep = { step ->
                            requestWriteConfirmation(
                                step,
                                extraWarning = "Creates killswitch and STOP files to stop carplayd immediately without remounting /.",
                            )
                        },
                        onStepState = ::updateStepState,
                        onLogLine = ::appendLog,
                    )
                    if (summary.allSucceeded) {
                        _uiState.update {
                            it.copy(diagnostics = it.diagnostics.copy(killSwitchState = KillSwitchState.ON))
                        }
                    }
                }
            } catch (e: IOException) {
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun checkKillSwitchStatus(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            try {
                connectionViewModel.withSshSession { session ->
                    val res = session.exec(CarPlayScript.CMD_CHECK_KILL_SWITCH)
                    val state = DiagnosticReportBuilder.parseKillSwitchOutput(res.stdout)
                    _uiState.update {
                        it.copy(diagnostics = it.diagnostics.copy(killSwitchState = state))
                    }
                    appendLog("[diag] Kill switch status: ${state.label}")
                }
            } catch (e: IOException) {
                appendLog("[diag] Failed to check kill switch: ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun undoKillSwitch(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            try {
                connectionViewModel.withSshSession { session ->
                    val summary = StepRunner(session).run(
                        steps = listOf(CarPlayScript.undoKillSwitchStep()),
                        confirmWriteStep = { step ->
                            requestWriteConfirmation(
                                step,
                                extraWarning = "Removes /var/local/data/CarPlay/killswitch so CarPlay can be started again from iDrive.",
                            )
                        },
                        onStepState = ::updateStepState,
                        onLogLine = ::appendLog,
                    )
                    if (summary.allSucceeded) {
                        _uiState.update {
                            it.copy(diagnostics = it.diagnostics.copy(killSwitchState = KillSwitchState.OFF))
                        }
                    }
                }
            } catch (e: IOException) {
                appendLog("[diag] Failed to undo kill switch: ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun selectTailLog(logPath: String) {
        if (_uiState.value.diagnostics.liveTailRunning) return
        _uiState.update {
            it.copy(diagnostics = it.diagnostics.copy(selectedTailLogPath = logPath))
        }
    }

    fun startLiveTail(connectionViewModel: ConnectionViewModel) {
        stopLiveTail()
        val logPath = _uiState.value.diagnostics.selectedTailLogPath
        val cmd = CarPlayScript.liveTailCommand(logPath)
        liveTailJob = viewModelScope.launch {
            _uiState.update {
                it.copy(
                    diagnostics = it.diagnostics.copy(
                        liveTailRunning = true,
                        liveTailStatus = "Connecting ($cmd)...",
                        liveTailLines = emptyList(),
                    ),
                )
            }
            try {
                connectionViewModel.withSshSession { session ->
                    _uiState.update {
                        it.copy(
                            diagnostics = it.diagnostics.copy(
                                liveTailStatus = "Streaming $logPath",
                            ),
                        )
                    }
                    session.exec(cmd) { line ->
                        _uiState.update { state ->
                            val existing = state.diagnostics.liveTailLines
                            val updated = if (existing.size >= MAX_LIVE_TAIL_LINES) {
                                existing.drop(existing.size - MAX_LIVE_TAIL_LINES + 1) + line
                            } else {
                                existing + line
                            }
                            state.copy(
                                diagnostics = state.diagnostics.copy(liveTailLines = updated),
                            )
                        }
                    }
                }
                _uiState.update {
                    it.copy(
                        diagnostics = it.diagnostics.copy(
                            liveTailRunning = false,
                            liveTailStatus = "Stream ended",
                        ),
                    )
                }
            } catch (_: CancellationException) {
                _uiState.update {
                    it.copy(
                        diagnostics = it.diagnostics.copy(
                            liveTailRunning = false,
                            liveTailStatus = "Stopped",
                        ),
                    )
                }
            } catch (e: IOException) {
                _uiState.update {
                    it.copy(
                        diagnostics = it.diagnostics.copy(
                            liveTailRunning = false,
                            liveTailStatus = "Error: ${e.message ?: e.javaClass.simpleName}",
                        ),
                    )
                }
            } finally {
                liveTailJob = null
            }
        }
    }

    fun stopLiveTail() {
        liveTailJob?.cancel()
        liveTailJob = null
        _uiState.update { state ->
            if (!state.diagnostics.liveTailRunning) {
                state
            } else {
                state.copy(
                    diagnostics = state.diagnostics.copy(
                        liveTailRunning = false,
                        liveTailStatus = "Stopped",
                    ),
                )
            }
        }
    }

    fun clearLiveTail() {
        _uiState.update {
            it.copy(diagnostics = it.diagnostics.copy(liveTailLines = emptyList()))
        }
    }

    fun exportDiagnosticReport(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update {
                it.copy(
                    runningAction = true,
                    diagnostics = it.diagnostics.copy(
                        exportingReport = true,
                        exportStatus = "Connecting to head unit...",
                        readyDiagnosticReport = null,
                    ),
                )
            }
            try {
                val redactedReport = connectionViewModel.withSshSession { session ->
                    // Also refresh kill-switch status while connected
                    val ksOut = session.exec(CarPlayScript.CMD_CHECK_KILL_SWITCH).stdout
                    val ksState = DiagnosticReportBuilder.parseKillSwitchOutput(ksOut)
                    _uiState.update {
                        it.copy(diagnostics = it.diagnostics.copy(killSwitchState = ksState))
                    }
                    DiagnosticReportBuilder.collectAndRedact(session) { stepMsg ->
                        _uiState.update {
                            it.copy(diagnostics = it.diagnostics.copy(exportStatus = stepMsg))
                        }
                    }
                }
                appendLog("[diag] Diagnostic report assembled and redacted (${redactedReport.length} chars).")
                _uiState.update {
                    it.copy(
                        diagnostics = it.diagnostics.copy(
                            exportingReport = false,
                            exportStatus = "Redacted report ready (${redactedReport.toByteArray(Charsets.UTF_8).size} bytes).",
                            readyDiagnosticReport = redactedReport,
                        ),
                    )
                }
            } catch (e: IOException) {
                val msg = "Diagnostic export failed: ${e.message ?: e.javaClass.simpleName}"
                appendLog("[diag] $msg")
                _uiState.update {
                    it.copy(
                        diagnostics = it.diagnostics.copy(
                            exportingReport = false,
                            exportStatus = msg,
                        ),
                    )
                }
            } finally {
                _uiState.update {
                    it.copy(
                        runningAction = false,
                        diagnostics = it.diagnostics.copy(exportingReport = false),
                    )
                }
            }
        }
    }

    fun markDiagnosticReportShared() {
        _uiState.update {
            it.copy(diagnostics = it.diagnostics.copy(readyDiagnosticReport = null))
        }
    }

    override fun onCleared() {
        stopLiveTail()
        super.onCleared()
    }

    fun checkInstalledVersion(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            try {
                connectionViewModel.withSshSession { session ->
                    val res = session.exec(CarPlayScript.CMD_CHECK_INSTALLED_VERSION)
                    val ver = CarPlayScript.parseInstalledVersion(res.stdout)
                    val ksRes = session.exec(CarPlayScript.CMD_CHECK_KILL_SWITCH)
                    val ksState = DiagnosticReportBuilder.parseKillSwitchOutput(ksRes.stdout)
                    _uiState.update {
                        it.copy(
                            installedVersion = ver,
                            diagnostics = it.diagnostics.copy(killSwitchState = ksState),
                        )
                    }
                    appendLog("[version] Installed CarPlay version: $ver (kill switch: ${ksState.label})")
                }
            } catch (e: IOException) {
                appendLog("[version] Failed to query installed version: ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun loadCarPlayConfig(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update {
                it.copy(
                    settings = it.settings.copy(
                        loading = true,
                        statusMessage = "Reading ${CarPlayScript.REMOTE_CONFIG_PATH}...",
                        restartRequiredNotice = false,
                        pendingDiffPreview = null,
                    ),
                )
            }
            configWorkDir.mkdirs()
            val localFile = File(configWorkDir, "carplay.conf")
            localFile.delete()
            try {
                val (existed, rawText) = connectionViewModel.withSshSession { session ->
                    val ok = session.download(CarPlayScript.REMOTE_CONFIG_PATH, localFile)
                    if (ok && localFile.isFile) {
                        true to localFile.readText(Charsets.UTF_8)
                    } else {
                        false to ""
                    }
                }
                val doc = CarPlayConfigDocument.parse(rawText)
                val initial = doc.initialEditorValues()
                _uiState.update {
                    it.copy(
                        settings = CarPlaySettingsUiState(
                            loaded = true,
                            fileExistedOnCar = existed,
                            document = doc,
                            editorValues = initial,
                            validationErrors = CarPlayConfigDocument.validate(initial),
                            statusMessage = if (existed) {
                                "Loaded ${CarPlayScript.REMOTE_CONFIG_PATH} (${rawText.toByteArray(Charsets.UTF_8).size} bytes)."
                            } else {
                                "${CarPlayScript.REMOTE_CONFIG_PATH} not found on head unit; showing safe defaults (saving will create it)."
                            },
                        ),
                    )
                }
                appendLog("[settings] Read ${CarPlayScript.REMOTE_CONFIG_PATH} (existed=$existed)")
            } catch (e: IOException) {
                val msg = "Failed to read carplay.conf: ${e.message ?: e.javaClass.simpleName}"
                _uiState.update {
                    it.copy(
                        settings = it.settings.copy(
                            loading = false,
                            statusMessage = msg,
                        ),
                    )
                }
                appendLog("[settings] $msg")
            }
        }
    }

    fun updateConfigValue(key: String, value: String) {
        _uiState.update { state ->
            val updatedMap = state.settings.editorValues.toMutableMap().apply {
                put(key, value)
            }
            state.copy(
                settings = state.settings.copy(
                    editorValues = updatedMap,
                    validationErrors = CarPlayConfigDocument.validate(updatedMap),
                    restartRequiredNotice = false,
                ),
            )
        }
    }

    fun resetConfigEdits() {
        _uiState.update { state ->
            val doc = state.settings.document ?: return@update state
            val initial = doc.initialEditorValues()
            state.copy(
                settings = state.settings.copy(
                    editorValues = initial,
                    validationErrors = CarPlayConfigDocument.validate(initial),
                    pendingDiffPreview = null,
                ),
            )
        }
    }

    fun requestConfigSaveReview() {
        _uiState.update { state ->
            val doc = state.settings.document ?: return@update state
            val errors = CarPlayConfigDocument.validate(state.settings.editorValues)
            if (errors.isNotEmpty()) {
                return@update state.copy(
                    settings = state.settings.copy(
                        validationErrors = errors,
                        statusMessage = "Error: fix validation errors before saving.",
                    ),
                )
            }
            val updated = doc.serializeWithEdits(state.settings.editorValues)
            val diff = CarPlayConfigDocument.computeDiff(doc.rawText, updated)
            state.copy(
                settings = state.settings.copy(
                    pendingDiffPreview = diff,
                ),
            )
        }
    }

    fun dismissConfigSaveReview() {
        _uiState.update { state ->
            state.copy(settings = state.settings.copy(pendingDiffPreview = null))
        }
    }

    fun confirmSaveCarPlayConfig(connectionViewModel: ConnectionViewModel) {
        val currentSettings = _uiState.value.settings
        val doc = currentSettings.document ?: return
        val newText = doc.serializeWithEdits(currentSettings.editorValues)
        val errors = CarPlayConfigDocument.validate(currentSettings.editorValues)
        if (errors.isNotEmpty()) {
            _uiState.update {
                it.copy(
                    settings = it.settings.copy(
                        pendingDiffPreview = null,
                        validationErrors = errors,
                        statusMessage = "Error: fix validation errors before saving.",
                    ),
                )
            }
            return
        }

        viewModelScope.launch {
            _uiState.update {
                it.copy(
                    runningAction = true,
                    settings = it.settings.copy(
                        saving = true,
                        pendingDiffPreview = null,
                        statusMessage = "Writing ${CarPlayScript.REMOTE_CONFIG_TMP_PATH} and committing atomically...",
                    ),
                )
            }
            configWorkDir.mkdirs()
            val localTmp = File(configWorkDir, "carplay.conf.tmp")
            try {
                val bytes = newText.toByteArray(Charsets.UTF_8)
                localTmp.writeBytes(bytes)
                connectionViewModel.withSshSession { session ->
                    val prep = session.exec(CarPlayScript.CMD_PREPARE_CONFIG_DIR)
                    if (prep.exitCode != 0) {
                        throw IOException("Could not create /var/local/data/CarPlay (exit ${prep.exitCode}): ${prep.combinedOutput.trim()}")
                    }
                    appendLog("[settings] Uploading ${bytes.size} bytes to ${CarPlayScript.REMOTE_CONFIG_TMP_PATH}")
                    val remoteSize = session.upload(localTmp, CarPlayScript.REMOTE_CONFIG_TMP_PATH)
                    if (remoteSize != bytes.size.toLong()) {
                        throw IOException(
                            "Uploaded size mismatch for carplay.conf.tmp: expected ${bytes.size}, got $remoteSize",
                        )
                    }
                    appendLog("[settings] $ ${CarPlayScript.CMD_COMMIT_CONFIG}")
                    val res = session.exec(CarPlayScript.CMD_COMMIT_CONFIG) { line ->
                        appendLog("[settings] $line")
                    }
                    if (res.exitCode != 0) {
                        throw IOException(
                            "Atomic commit failed (exit ${res.exitCode}): ${res.combinedOutput.trim()}",
                        )
                    }
                }
                val savedDoc = CarPlayConfigDocument.parse(newText)
                val savedValues = savedDoc.initialEditorValues()
                _uiState.update {
                    it.copy(
                        settings = CarPlaySettingsUiState(
                            loaded = true,
                            fileExistedOnCar = true,
                            document = savedDoc,
                            editorValues = savedValues,
                            validationErrors = emptyMap(),
                            statusMessage = "Saved carplay.conf (${bytes.size} bytes). Backup kept at ${CarPlayScript.REMOTE_CONFIG_BAK_PATH}.",
                            restartRequiredNotice = true,
                        ),
                    )
                }
                appendLog("[settings] Saved ${CarPlayScript.REMOTE_CONFIG_PATH} atomically (backup at .bak). Restart CarPlay or reboot.")
            } catch (e: IOException) {
                val msg = "Failed to save carplay.conf: ${e.message ?: e.javaClass.simpleName}"
                _uiState.update {
                    it.copy(
                        settings = it.settings.copy(
                            saving = false,
                            statusMessage = msg,
                        ),
                    )
                }
                appendLog("[settings] $msg")
            } finally {
                localTmp.delete()
                _uiState.update {
                    it.copy(
                        runningAction = false,
                        settings = it.settings.copy(saving = false),
                    )
                }
            }
        }
    }

    fun fetchLogs(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            logsDir.mkdirs()
            try {
                connectionViewModel.withSshSession { session ->
                    CarPlayScript.LOG_PATHS.forEach { remotePath ->
                        val localName = remotePath.substringAfterLast('/')
                        val dest = File(logsDir, localName)
                        val ok = session.download(remotePath, dest)
                        if (ok && dest.isFile) {
                            appendLog("=== Downloaded $remotePath (${dest.length()} bytes) ===")
                            val tail = dest.readText(Charsets.UTF_8).takeLast(16_000)
                            appendLog(tail)
                        } else {
                            appendLog("=== $remotePath not found on head unit ===")
                        }
                    }
                }
            } catch (e: IOException) {
                appendLog("[logs] Error downloading logs: ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    companion object {
        private const val PROJECT_ID = "carplay"
        private const val MAX_LIVE_TAIL_LINES = 500
    }
}
