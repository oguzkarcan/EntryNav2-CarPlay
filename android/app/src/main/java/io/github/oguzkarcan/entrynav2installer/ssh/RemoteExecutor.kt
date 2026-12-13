package io.github.oguzkarcan.entrynav2installer.ssh

import kotlinx.coroutines.flow.Flow
import java.io.Closeable
import java.io.File

data class ExecResult(
    val exitCode: Int,
    val stdout: String,
    val stderr: String,
) {
    val combinedOutput: String
        get() = buildString {
            if (stdout.isNotEmpty()) append(stdout)
            if (stderr.isNotEmpty()) {
                if (isNotEmpty() && !endsWith('\n')) append('\n')
                append(stderr)
            }
        }
}

interface InteractiveShell : Closeable {
    val output: Flow<ByteArray>
    suspend fun write(bytes: ByteArray)
    suspend fun resize(cols: Int, rows: Int)
}

/**
 * Minimal remote execution abstraction over [SshSession] so all step-runner and script
 * tests run cleanly against an in-memory fake.
 */
interface RemoteExecutor {
    suspend fun exec(
        command: String,
        onLine: (String) -> Unit = {},
    ): ExecResult

    /**
     * Uploads [localFile] to [remotePath] and returns the verified remote size in bytes.
     */
    suspend fun upload(
        localFile: File,
        remotePath: String,
        onProgress: (bytesTransferred: Long, totalBytes: Long) -> Unit = { _, _ -> },
    ): Long

    /**
     * Downloads [remotePath] to [localFile]. Returns true if downloaded, false if missing/failed.
     */
    suspend fun download(
        remotePath: String,
        localFile: File,
    ): Boolean

    suspend fun openShell(
        term: String = "xterm",
        cols: Int = 80,
        rows: Int = 24,
    ): InteractiveShell
}
