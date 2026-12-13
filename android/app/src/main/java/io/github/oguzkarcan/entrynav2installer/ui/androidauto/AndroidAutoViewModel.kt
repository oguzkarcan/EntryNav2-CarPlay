package io.github.oguzkarcan.entrynav2installer.ui.androidauto

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import io.github.oguzkarcan.entrynav2installer.install.InstallStep
import io.github.oguzkarcan.entrynav2installer.install.StepRunner
import io.github.oguzkarcan.entrynav2installer.install.StepUiState
import io.github.oguzkarcan.entrynav2installer.install.androidauto.AndroidAutoScript
import io.github.oguzkarcan.entrynav2installer.release.DownloadProgress
import io.github.oguzkarcan.entrynav2installer.release.Downloader
import io.github.oguzkarcan.entrynav2installer.release.GitHubReleases
import io.github.oguzkarcan.entrynav2installer.release.ReleaseAsset
import io.github.oguzkarcan.entrynav2installer.release.ReleaseInfo
import io.github.oguzkarcan.entrynav2installer.release.VerifiedDownloadResult
import io.github.oguzkarcan.entrynav2installer.ui.carplay.PendingWriteConfirmation
import io.github.oguzkarcan.entrynav2installer.ui.common.ConnectionViewModel
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import java.io.File
import java.io.IOException

data class AndroidAutoUiState(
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
    val steps: List<StepUiState> = emptyList(),
    val sessionLog: String = "",
    val pendingConfirmation: PendingWriteConfirmation? = null,
) {
    val isNewerThanScriptTarget: Boolean
        get() = selectedRelease?.let { AndroidAutoScript.isNewerThanScriptTarget(it.cleanVersion) } == true

    val canCheckCar: Boolean
        get() = !runningAction && downloadResult is VerifiedDownloadResult.Verified && selectedRelease != null

    val canInstall: Boolean
        get() = !runningAction &&
            downloadResult is VerifiedDownloadResult.Verified &&
            selectedRelease != null &&
            checkPassedForTag == selectedRelease.tagName
}

class AndroidAutoViewModel(application: Application) : AndroidViewModel(application) {
    private val releasesClient = GitHubReleases(File(application.filesDir, "releases"))
    private val downloader = Downloader(File(application.filesDir, "downloads"))
    private val logsDir = File(application.filesDir, "pulled_logs/androidauto")

    private val _uiState = MutableStateFlow(AndroidAutoUiState())
    val uiState: StateFlow<AndroidAutoUiState> = _uiState.asStateFlow()

    init {
        loadCachedAndRefresh()
    }

    private fun loadCachedAndRefresh() {
        val cached = releasesClient.loadCachedReleases(AndroidAutoScript.REPO_OWNER, AndroidAutoScript.REPO_NAME)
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
                    htmlUrl = "${AndroidAutoScript.REPO_URL}/releases/tag/$tag",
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
                val list = releasesClient.fetchReleases(AndroidAutoScript.REPO_OWNER, AndroidAutoScript.REPO_NAME)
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
        val archive = AndroidAutoScript.findArchiveAsset(release) ?: return
        val checksum = AndroidAutoScript.findChecksumAsset(release, archive) ?: return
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
        val archive = AndroidAutoScript.findArchiveAsset(release)
        val checksum = AndroidAutoScript.findChecksumAsset(release, archive)
        if (archive == null || checksum == null) {
            _uiState.update {
                it.copy(
                    downloadResult = VerifiedDownloadResult.Failed(
                        "Release ${release.tagName} is missing its -armhf.tar archive or .sha256 checksum asset.",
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

    fun clearLog() {
        _uiState.update { it.copy(sessionLog = "") }
    }

    private fun appendLog(line: String) {
        _uiState.update { it.copy(sessionLog = it.sessionLog + line + "\n") }
    }

    private suspend fun requestConfirmation(
        title: String,
        command: String,
        extraWarning: String? = null,
    ): Boolean {
        val deferred = CompletableDeferred<Boolean>()
        _uiState.update {
            it.copy(
                pendingConfirmation = PendingWriteConfirmation(
                    title = title,
                    command = command,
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
                    val steps = AndroidAutoScript.checkSteps(release.cleanVersion, verified.archiveFile)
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
            } catch (e: IllegalArgumentException) {
                // e.g. a release tag that fails AndroidAutoScript.validateVersion: show it, don't crash.
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
            } finally {
                _uiState.update { it.copy(runningAction = false) }
            }
        }
    }

    fun install(connectionViewModel: ConnectionViewModel) {
        val state = _uiState.value
        val release = state.selectedRelease ?: return
        if (!state.canInstall) return

        viewModelScope.launch {
            _uiState.update { it.copy(runningAction = true) }
            try {
                // Extra confirmation when installing a version newer than 1.0.0 (§6.2)
                if (AndroidAutoScript.isNewerThanScriptTarget(release.cleanVersion)) {
                    val proceedNewer = requestConfirmation(
                        title = "Newer release (${release.tagName})",
                        command = AndroidAutoScript.upstreamInstallationDocUrl(release.tagName),
                        extraWarning = "Install steps were written for ${AndroidAutoScript.SCRIPT_TARGET_VERSION}. " +
                            "Check the upstream guide before continuing.",
                    )
                    if (!proceedNewer) {
                        appendLog("[A6] Cancelled: user declined newer-version confirmation.")
                        return@launch
                    }
                }

                // Mandatory pre-A6 reminder to stop Android Auto in iDrive (§6.2)
                val stoppedInIdrive = requestConfirmation(
                    title = "Stop Android Auto in iDrive first",
                    command = "On iDrive: Media -> Android Auto -> Stop Android Auto",
                    extraWarning = "If an earlier version of Android Auto is running, stop it from iDrive " +
                        "(Stop Android Auto) before writing to flash. Confirm only after it is stopped.",
                )
                if (!stoppedInIdrive) {
                    appendLog("[A6] Cancelled before install (Android Auto not confirmed stopped).")
                    return@launch
                }

                connectionViewModel.withSshSession { session ->
                    StepRunner(session).run(
                        steps = AndroidAutoScript.installSteps(release.cleanVersion),
                        confirmWriteStep = { step: InstallStep ->
                            requestConfirmation(
                                title = "Confirm ${step.id}: ${step.title}",
                                command = step.command,
                            )
                        },
                        onStepState = ::updateStepState,
                        onLogLine = ::appendLog,
                    )
                }
            } catch (e: IOException) {
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
            } catch (e: IllegalArgumentException) {
                // e.g. a release tag that fails AndroidAutoScript.validateVersion: show it, don't crash.
                appendLog("[error] ${e.message ?: e.javaClass.simpleName}")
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
                    AndroidAutoScript.LOG_PATHS.forEach { remotePath ->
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
        private const val PROJECT_ID = "androidauto"
    }
}
