package io.github.oguzkarcan.entrynav2installer.ui.carplay

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import io.github.oguzkarcan.entrynav2installer.install.InstallStep
import io.github.oguzkarcan.entrynav2installer.install.StepRunner
import io.github.oguzkarcan.entrynav2installer.install.StepUiState
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayScript
import io.github.oguzkarcan.entrynav2installer.release.DownloadProgress
import io.github.oguzkarcan.entrynav2installer.release.Downloader
import io.github.oguzkarcan.entrynav2installer.release.GitHubReleases
import io.github.oguzkarcan.entrynav2installer.release.ReleaseAsset
import io.github.oguzkarcan.entrynav2installer.release.ReleaseInfo
import io.github.oguzkarcan.entrynav2installer.release.VerifiedDownloadResult
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import kotlinx.coroutines.CompletableDeferred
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

    private val _uiState = MutableStateFlow(CarPlayUiState())
    val uiState: StateFlow<CarPlayUiState> = _uiState.asStateFlow()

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
                    StepRunner(session).run(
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
                }
            } catch (e: IOException) {
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun checkInstalledVersion(connectionViewModel: ConnectionViewModel) {
        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            try {
                connectionViewModel.withSshSession { session ->
                    val res = session.exec(CarPlayScript.CMD_CHECK_INSTALLED_VERSION)
                    val ver = CarPlayScript.parseInstalledVersion(res.stdout)
                    _uiState.update { it.copy(installedVersion = ver) }
                    appendLog("[version] Installed CarPlay version: $ver")
                }
            } catch (e: IOException) {
                appendLog("[version] Failed to query installed version: ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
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
    }
}
