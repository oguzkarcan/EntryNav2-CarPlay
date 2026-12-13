package io.github.oguzkarcan.entrynav2installer.release

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.net.HttpURLConnection
import java.net.URL
import kotlin.coroutines.coroutineContext

data class DownloadProgress(
    val bytesDownloaded: Long,
    val totalBytes: Long,
) {
    val fraction: Float?
        get() = if (totalBytes > 0L) (bytesDownloaded.toFloat() / totalBytes.toFloat()).coerceIn(0f, 1f) else null
}

sealed class VerifiedDownloadResult {
    data class Verified(
        val archiveFile: File,
        val checksumFile: File,
        val sha256: String,
    ) : VerifiedDownloadResult()

    data class ChecksumMismatch(
        val expected: String,
        val actual: String,
    ) : VerifiedDownloadResult()

    data class Failed(
        val message: String,
    ) : VerifiedDownloadResult()
}

/**
 * Downloads release archives + checksum files into app-private storage with progress,
 * HTTP Range resume support, redirect handling, and mandatory SHA-256 verification.
 */
class Downloader(
    private val storageRoot: File,
) {
    fun releaseDir(projectId: String, tagName: String): File {
        val safeProj = projectId.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val safeTag = tagName.replace(Regex("[^A-Za-z0-9._-]"), "_")
        return File(File(storageRoot, safeProj), safeTag)
    }

    /**
     * Checks whether a previously downloaded archive in app-private storage still exists
     * and passes SHA-256 verification against its saved checksum file (works offline at the car).
     */
    fun checkOfflineVerified(
        projectId: String,
        tagName: String,
        archiveName: String,
        checksumName: String,
    ): VerifiedDownloadResult? {
        val dir = releaseDir(projectId, tagName)
        val archiveFile = File(dir, archiveName)
        val checksumFile = File(dir, checksumName)
        if (!archiveFile.isFile || !checksumFile.isFile) return null
        val checksumContent = runCatching { checksumFile.readText(Charsets.UTF_8) }.getOrNull() ?: return null
        return when (val verdict = ChecksumFiles.verifyFile(archiveFile, checksumContent, archiveName)) {
            is ChecksumVerification.Verified -> VerifiedDownloadResult.Verified(
                archiveFile = archiveFile,
                checksumFile = checksumFile,
                sha256 = verdict.sha256,
            )

            is ChecksumVerification.Mismatch -> VerifiedDownloadResult.ChecksumMismatch(
                expected = verdict.expected,
                actual = verdict.actual,
            )

            is ChecksumVerification.MissingExpected -> VerifiedDownloadResult.Failed(verdict.reason)
        }
    }

    /**
     * Lists tags that already have a verified archive stored locally for offline use.
     */
    fun listOfflineTags(projectId: String): List<String> {
        val safeProj = projectId.replace(Regex("[^A-Za-z0-9._-]"), "_")
        val projDir = File(storageRoot, safeProj)
        if (!projDir.isDirectory) return emptyList()
        return projDir.listFiles()
            ?.filter { it.isDirectory }
            ?.map { it.name }
            ?.sortedDescending()
            .orEmpty()
    }

    suspend fun downloadAndVerify(
        projectId: String,
        tagName: String,
        archiveAsset: ReleaseAsset,
        checksumAsset: ReleaseAsset,
        onProgress: (DownloadProgress) -> Unit = {},
    ): VerifiedDownloadResult = withContext(Dispatchers.IO) {
        val dir = releaseDir(projectId, tagName)
        requireSafeFileName(archiveAsset.name)
        requireSafeFileName(checksumAsset.name)
        dir.mkdirs()

        val archiveFile = File(dir, archiveAsset.name)
        val checksumFile = File(dir, checksumAsset.name)
        val partFile = File(dir, "${archiveAsset.name}.part")

        try {
            // 1. Download checksum file first (small text file, no resume needed).
            downloadFile(
                urlString = checksumAsset.downloadUrl,
                destFile = checksumFile,
                allowResume = false,
                expectedSize = checksumAsset.sizeBytes,
                onProgress = {},
            )
            val checksumContent = checksumFile.readText(Charsets.UTF_8)
            val expectedSha = ChecksumFiles.findExpectedSha256(checksumContent, archiveAsset.name)
                ?: return@withContext VerifiedDownloadResult.Failed(
                    "Checksum file '${checksumAsset.name}' does not list '${archiveAsset.name}'.",
                )

            // 2. If final archive already exists and matches SHA-256, reuse it immediately.
            if (archiveFile.isFile) {
                val existingSha = ChecksumFiles.sha256Hex(archiveFile)
                if (existingSha.equals(expectedSha, ignoreCase = true)) {
                    onProgress(DownloadProgress(archiveFile.length(), archiveFile.length()))
                    return@withContext VerifiedDownloadResult.Verified(archiveFile, checksumFile, existingSha)
                }
                archiveFile.delete()
            }

            // 3. Download archive with resume support into .part file.
            downloadFile(
                urlString = archiveAsset.downloadUrl,
                destFile = partFile,
                allowResume = true,
                expectedSize = archiveAsset.sizeBytes,
                onProgress = onProgress,
            )

            // 4. Verify SHA-256 BEFORE promoting to verified archiveFile.
            val actualSha = ChecksumFiles.sha256Hex(partFile)
            if (!actualSha.equals(expectedSha, ignoreCase = true)) {
                partFile.delete()
                return@withContext VerifiedDownloadResult.ChecksumMismatch(
                    expected = expectedSha.lowercase(),
                    actual = actualSha.lowercase(),
                )
            }

            if (archiveFile.exists()) archiveFile.delete()
            if (!partFile.renameTo(archiveFile)) {
                partFile.copyTo(archiveFile, overwrite = true)
                partFile.delete()
            }

            VerifiedDownloadResult.Verified(
                archiveFile = archiveFile,
                checksumFile = checksumFile,
                sha256 = actualSha.lowercase(),
            )
        } catch (e: IOException) {
            VerifiedDownloadResult.Failed(e.message ?: "Download failed (${e.javaClass.simpleName})")
        }
    }

    private suspend fun downloadFile(
        urlString: String,
        destFile: File,
        allowResume: Boolean,
        expectedSize: Long,
        onProgress: (DownloadProgress) -> Unit,
    ) {
        val existingBytes = if (allowResume && destFile.isFile) destFile.length() else 0L
        val conn = openFollowingRedirects(urlString, existingBytes)
        try {
            val code = conn.responseCode
            val append: Boolean
            val startOffset: Long

            when {
                code == HttpURLConnection.HTTP_PARTIAL && existingBytes > 0L -> {
                    append = true
                    startOffset = existingBytes
                }

                code in 200..299 -> {
                    append = false
                    startOffset = 0L
                }

                code == 416 && existingBytes > 0L -> {
                    // Range not satisfiable: restart from byte 0 cleanly.
                    conn.disconnect()
                    destFile.delete()
                    downloadFile(urlString, destFile, allowResume = false, expectedSize = expectedSize, onProgress = onProgress)
                    return
                }

                else -> {
                    throw IOException("HTTP $code downloading $urlString")
                }
            }

            val contentLength = conn.contentLengthLong
            val totalBytes = when {
                contentLength > 0L -> startOffset + contentLength
                expectedSize > 0L -> expectedSize
                else -> -1L
            }

            var downloaded = startOffset
            onProgress(DownloadProgress(downloaded, totalBytes))

            conn.inputStream.use { input ->
                FileOutputStream(destFile, append).use { output ->
                    val buf = ByteArray(32 * 1024)
                    while (true) {
                        coroutineContext.ensureActive()
                        val n = input.read(buf)
                        if (n <= 0) break
                        output.write(buf, 0, n)
                        downloaded += n
                        onProgress(DownloadProgress(downloaded, totalBytes))
                    }
                    output.flush()
                }
            }
        } finally {
            conn.disconnect()
        }
    }

    private fun openFollowingRedirects(
        initialUrl: String,
        rangeStart: Long,
        maxRedirects: Int = 5,
    ): HttpURLConnection {
        var currentUrl = initialUrl
        repeat(maxRedirects) {
            val conn = (URL(currentUrl).openConnection() as HttpURLConnection).apply {
                instanceFollowRedirects = false
                requestMethod = "GET"
                connectTimeout = 10_000
                readTimeout = 30_000
                setRequestProperty("User-Agent", GitHubReleases.USER_AGENT)
                if (rangeStart > 0L) {
                    setRequestProperty("Range", "bytes=$rangeStart-")
                }
            }
            val code = conn.responseCode
            if (code in setOf(301, 302, 303, 307, 308)) {
                val location = conn.getHeaderField("Location")
                conn.disconnect()
                if (location.isNullOrBlank()) {
                    throw IOException("Redirect without Location header from $currentUrl")
                }
                currentUrl = URL(URL(currentUrl), location).toString()
            } else {
                return conn
            }
        }
        throw IOException("Too many HTTP redirects downloading $initialUrl")
    }

    /** Asset names come from the GitHub API: refuse anything that could leave the download folder. */
    private fun requireSafeFileName(name: String) {
        if (name.isBlank() || name == "." || name == ".." || name.contains('/') || name.contains('\\') ||
            name.contains("..") || name.any { it.code < 0x20 }
        ) {
            throw IOException("Refusing unsafe release asset name: $name")
        }
    }
}
