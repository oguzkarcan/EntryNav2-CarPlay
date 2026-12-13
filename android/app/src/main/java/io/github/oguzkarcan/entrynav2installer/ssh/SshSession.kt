package io.github.oguzkarcan.entrynav2installer.ssh

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.cancel
import kotlinx.coroutines.channels.awaitClose
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.callbackFlow
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.coroutines.withContext
import net.schmizz.sshj.SSHClient
import net.schmizz.sshj.common.StreamCopier
import net.schmizz.sshj.connection.channel.direct.Session
import net.schmizz.sshj.transport.verification.HostKeyVerifier
import net.schmizz.sshj.userauth.UserAuthException
import net.schmizz.sshj.xfer.FileSystemFile
import net.schmizz.sshj.xfer.TransferListener
import java.io.BufferedReader
import java.io.Closeable
import java.io.File
import java.io.IOException
import java.io.InputStreamReader
import java.security.PublicKey
import java.util.concurrent.TimeUnit
import javax.net.SocketFactory

data class SshEndpoint(
    val host: String,
    val port: Int,
    val username: String,
    val password: String,
)

class HostKeyRejectedException(
    val host: String,
    val port: Int,
    val fingerprint: String,
) : IOException("Host key rejected for $host:$port ($fingerprint)")

class HostKeyChangedException(
    val host: String,
    val port: Int,
    val expectedFingerprint: String,
    val actualFingerprint: String,
) : IOException(
    "HOST KEY CHANGED for $host:$port! Expected $expectedFingerprint, got $actualFingerprint. Connection refused.",
)

class SshAuthenticationFailedException(
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

fun interface HostKeyApprovalHandler {
    /**
     * Called on first connect for an unknown host key. Must return true only if the user
     * explicitly accepts [fingerprint].
     */
    suspend fun requestApproval(
        host: String,
        port: Int,
        algorithm: String,
        fingerprint: String,
    ): Boolean
}

/**
 * Concrete sshj-backed SSH session implementing [RemoteExecutor].
 * Every socket is created via the provided [SocketFactory] (the Ethernet [android.net.Network]'s
 * socket factory when talking to the car).
 */
class SshSession private constructor(
    private val client: SSHClient,
    val host: String,
    val port: Int,
    val hostFingerprint: String,
) : RemoteExecutor, Closeable {

    override suspend fun exec(
        command: String,
        onLine: (String) -> Unit,
    ): ExecResult = withContext(Dispatchers.IO) {
        val session = client.startSession()
        val cancelHandle = currentCoroutineContext()[Job]?.invokeOnCompletion { cause ->
            if (cause != null) {
                runCatching { session.close() }
            }
        }
        try {
            val cmd = session.exec(command)
            val stdoutBuilder = StringBuilder()
            val stderrBuilder = StringBuilder()

            val stdoutJob = async(Dispatchers.IO) {
                try {
                    BufferedReader(InputStreamReader(cmd.inputStream, Charsets.UTF_8)).use { reader ->
                        while (isActive) {
                            val line = reader.readLine() ?: break
                            stdoutBuilder.append(line).append('\n')
                            onLine(line)
                        }
                    }
                } catch (e: IOException) {
                    if (isActive) throw e
                }
            }

            val stderrJob = async(Dispatchers.IO) {
                try {
                    BufferedReader(InputStreamReader(cmd.errorStream, Charsets.UTF_8)).use { reader ->
                        while (isActive) {
                            val line = reader.readLine() ?: break
                            stderrBuilder.append(line).append('\n')
                            onLine(line)
                        }
                    }
                } catch (e: IOException) {
                    if (isActive) throw e
                }
            }

            stdoutJob.await()
            stderrJob.await()
            cmd.join(10, TimeUnit.SECONDS)
            val exitCode = cmd.exitStatus ?: -1
            ExecResult(
                exitCode = exitCode,
                stdout = stdoutBuilder.toString(),
                stderr = stderrBuilder.toString(),
            )
        } finally {
            cancelHandle?.dispose()
            runCatching { session.close() }
        }
    }

    override suspend fun upload(
        localFile: File,
        remotePath: String,
        onProgress: (bytesTransferred: Long, totalBytes: Long) -> Unit,
    ): Long = withContext(Dispatchers.IO) {
        require(localFile.isFile) { "Local file does not exist: ${localFile.absolutePath}" }
        val totalBytes = localFile.length()
        val listener = object : TransferListener {
            override fun directory(name: String): TransferListener = this
            override fun file(name: String, size: Long): StreamCopier.Listener =
                StreamCopier.Listener { transferred -> onProgress(transferred, totalBytes) }
        }

        // Try SFTP first, fall back to SCP for Dropbear / minimal BusyBox sshd images.
        var uploadedViaSftp = false
        try {
            client.newSFTPClient().use { sftp ->
                sftp.fileTransfer.transferListener = listener
                sftp.fileTransfer.upload(FileSystemFile(localFile), remotePath)
                uploadedViaSftp = true
                val attrs = sftp.statExistence(remotePath)
                if (attrs != null) {
                    return@withContext attrs.size
                }
            }
        } catch (_: IOException) {
            if (uploadedViaSftp) throw IOException("SFTP upload finished but stat failed for $remotePath")
        }

        if (!uploadedViaSftp) {
            val scp = client.newSCPFileTransfer()
            scp.transferListener = listener
            scp.upload(FileSystemFile(localFile), remotePath)
        }

        verifyRemoteFileSize(remotePath)
    }

    override suspend fun download(
        remotePath: String,
        localFile: File,
    ): Boolean = withContext(Dispatchers.IO) {
        localFile.parentFile?.mkdirs()
        try {
            client.newSFTPClient().use { sftp ->
                if (sftp.statExistence(remotePath) == null) {
                    return@withContext false
                }
                sftp.get(remotePath, FileSystemFile(localFile))
                return@withContext true
            }
        } catch (_: IOException) {
            // Fall back to SCP
        }

        try {
            val scp = client.newSCPFileTransfer()
            scp.download(remotePath, FileSystemFile(localFile))
            localFile.exists()
        } catch (_: IOException) {
            false
        }
    }

    override suspend fun openShell(
        term: String,
        cols: Int,
        rows: Int,
    ): InteractiveShell = withContext(Dispatchers.IO) {
        val session = client.startSession()
        session.allocatePTY(term, cols, rows, 0, 0, emptyMap())
        val shell = session.startShell()
        SshjInteractiveShell(session, shell)
    }

    private suspend fun verifyRemoteFileSize(remotePath: String): Long {
        val quoted = shellSingleQuote(remotePath)
        val res = exec("wc -c < $quoted")
        if (res.exitCode != 0) {
            throw IOException("Could not verify remote size of $remotePath: ${res.combinedOutput.trim()}")
        }
        return res.stdout.trim().toLongOrNull()
            ?: throw IOException("Unexpected wc -c output for $remotePath: '${res.stdout.trim()}'")
    }

    override fun close() {
        runCatching { client.disconnect() }
        runCatching { client.close() }
    }

    companion object {
        /** How long the first-use host-key dialog may stay open before the connection gives up. */
        const val HOST_KEY_APPROVAL_TIMEOUT_MS: Long = 5 * 60 * 1000L

        fun shellSingleQuote(value: String): String =
            "'" + value.replace("'", "'\\''") + "'"

        suspend fun connect(
            endpoint: SshEndpoint,
            socketFactory: SocketFactory,
            hostKeyStore: HostKeyStore,
            approvalHandler: HostKeyApprovalHandler,
            connectTimeoutMs: Int = 5_000,
        ): SshSession = withContext(Dispatchers.IO) {
            val client = SSHClient(SshConfigFactory.create())
            client.socketFactory = socketFactory
            client.connectTimeout = connectTimeoutMs
            client.timeout = 30_000

            var hostKeyError: IOException? = null
            var verifiedFingerprint = ""

            client.addHostKeyVerifier(object : HostKeyVerifier {
                override fun verify(hostname: String, port: Int, key: PublicKey): Boolean {
                    val alg = HostKeyStore.keyAlgorithmName(key)
                    val fp = HostKeyStore.sha256Fingerprint(key)
                    return when (val decision = hostKeyStore.verify(endpoint.host, endpoint.port, alg, fp)) {
                        is HostKeyDecision.Trusted -> {
                            verifiedFingerprint = fp
                            true
                        }

                        is HostKeyDecision.ChangedMismatch -> {
                            hostKeyError = HostKeyChangedException(
                                host = decision.host,
                                port = decision.port,
                                expectedFingerprint = decision.expectedFingerprint,
                                actualFingerprint = decision.actualFingerprint,
                            )
                            false
                        }

                        is HostKeyDecision.UnknownFirstUse -> {
                            val accepted = try {
                                runBlocking {
                                    withTimeoutOrNull(HOST_KEY_APPROVAL_TIMEOUT_MS) {
                                    approvalHandler.requestApproval(
                                        host = decision.host,
                                        port = decision.port,
                                        algorithm = decision.algorithm,
                                        fingerprint = decision.sha256Fingerprint,
                                    )
                                    } ?: false
                                }
                            } catch (_: CancellationException) {
                                false
                            }
                            if (accepted) {
                                hostKeyStore.trust(
                                    host = decision.host,
                                    port = decision.port,
                                    algorithm = decision.algorithm,
                                    sha256Fingerprint = decision.sha256Fingerprint,
                                )
                                verifiedFingerprint = fp
                                true
                            } else {
                                hostKeyError = HostKeyRejectedException(decision.host, decision.port, fp)
                                false
                            }
                        }
                    }
                }

                override fun findExistingAlgorithms(hostname: String, port: Int): List<String> {
                    val stored = hostKeyStore.getStored(endpoint.host, endpoint.port) ?: return emptyList()
                    return listOf(stored.algorithm)
                }
            })

            // Key exchange waits for the host-key verifier, which may wait for the user to read the
            // fingerprint. Give the transport as long as the approval dialog may stay open.
            client.transport.timeoutMs = HOST_KEY_APPROVAL_TIMEOUT_MS.toInt() + 10_000
            try {
                client.connect(endpoint.host, endpoint.port)
                client.transport.timeoutMs = 30_000
            } catch (e: IOException) {
                runCatching { client.close() }
                hostKeyError?.let { throw it }
                throw e
            }

            try {
                client.authPassword(endpoint.username, endpoint.password.toCharArray())
            } catch (e: UserAuthException) {
                runCatching { client.disconnect() }
                runCatching { client.close() }
                throw SshAuthenticationFailedException(
                    "SSH authentication failed for ${endpoint.username}@${endpoint.host}:${endpoint.port}",
                    e,
                )
            } catch (e: IOException) {
                runCatching { client.disconnect() }
                runCatching { client.close() }
                throw e
            }

            SshSession(
                client = client,
                host = endpoint.host,
                port = endpoint.port,
                hostFingerprint = verifiedFingerprint,
            )
        }
    }
}

private class SshjInteractiveShell(
    private val session: Session,
    private val shell: Session.Shell,
) : InteractiveShell {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    override val output: Flow<ByteArray> = callbackFlow {
        val stdoutJob = launch {
            val buf = ByteArray(4096)
            val stream = shell.inputStream
            try {
                while (true) {
                    val n = stream.read(buf)
                    if (n <= 0) break
                    trySend(buf.copyOf(n))
                }
            } catch (_: IOException) {
                // Stream closed
            } finally {
                close()
            }
        }
        val stderrJob = launch {
            val buf = ByteArray(4096)
            val stream = shell.errorStream
            try {
                while (true) {
                    val n = stream.read(buf)
                    if (n <= 0) break
                    trySend(buf.copyOf(n))
                }
            } catch (_: IOException) {
                // Stream closed
            }
        }
        awaitClose {
            stdoutJob.cancel()
            stderrJob.cancel()
        }
    }.flowOn(Dispatchers.IO)

    override suspend fun write(bytes: ByteArray) = withContext(Dispatchers.IO) {
        val out = shell.outputStream
        out.write(bytes)
        out.flush()
    }

    override suspend fun resize(cols: Int, rows: Int) = withContext(Dispatchers.IO) {
        runCatching {
            shell.changeWindowDimensions(cols.coerceAtLeast(20), rows.coerceAtLeast(8), 0, 0)
        }
        Unit
    }

    override fun close() {
        scope.cancel()
        runCatching { shell.close() }
        runCatching { session.close() }
    }
}
