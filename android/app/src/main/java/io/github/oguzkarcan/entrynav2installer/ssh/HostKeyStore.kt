package io.github.oguzkarcan.entrynav2installer.ssh

import net.schmizz.sshj.common.Buffer
import net.schmizz.sshj.common.KeyType
import java.io.File
import java.security.MessageDigest
import java.security.PublicKey
import java.util.Base64

data class StoredHostKey(
    val host: String,
    val port: Int,
    val algorithm: String,
    val sha256Fingerprint: String,
)

sealed class HostKeyDecision {
    data class Trusted(val entry: StoredHostKey) : HostKeyDecision()
    data class UnknownFirstUse(
        val host: String,
        val port: Int,
        val algorithm: String,
        val sha256Fingerprint: String,
    ) : HostKeyDecision()

    data class ChangedMismatch(
        val host: String,
        val port: Int,
        val algorithm: String,
        val expectedFingerprint: String,
        val actualFingerprint: String,
    ) : HostKeyDecision()
}

interface HostKeyStorage {
    fun load(): Map<String, StoredHostKey>
    fun save(entries: Map<String, StoredHostKey>)
}

class InMemoryHostKeyStorage : HostKeyStorage {
    private var data: Map<String, StoredHostKey> = emptyMap()
    override fun load(): Map<String, StoredHostKey> = data
    override fun save(entries: Map<String, StoredHostKey>) {
        data = entries.toMap()
    }
}

class FileHostKeyStorage(private val file: File) : HostKeyStorage {
    override fun load(): Map<String, StoredHostKey> {
        if (!file.exists()) return emptyMap()
        val map = LinkedHashMap<String, StoredHostKey>()
        file.readLines(Charsets.UTF_8).forEach { raw ->
            val line = raw.trim()
            if (line.isEmpty() || line.startsWith("#")) return@forEach
            val parts = line.split('\t')
            if (parts.size == 4) {
                val host = parts[0]
                val port = parts[1].toIntOrNull() ?: return@forEach
                val alg = parts[2]
                val fp = parts[3]
                map[HostKeyStore.hostKeyId(host, port)] = StoredHostKey(host, port, alg, fp)
            }
        }
        return map
    }

    override fun save(entries: Map<String, StoredHostKey>) {
        file.parentFile?.mkdirs()
        val tmp = File(file.parentFile, "${file.name}.tmp")
        val content = buildString {
            appendLine("# EntryNav2 Installer TOFU SSH host keys (host\\tport\\talgorithm\\tsha256)")
            entries.values.sortedWith(compareBy({ it.host }, { it.port })).forEach { entry ->
                append(entry.host)
                append('\t')
                append(entry.port)
                append('\t')
                append(entry.algorithm)
                append('\t')
                appendLine(entry.sha256Fingerprint)
            }
        }
        tmp.writeText(content, Charsets.UTF_8)
        if (!tmp.renameTo(file)) {
            file.writeText(content, Charsets.UTF_8)
            tmp.delete()
        }
    }
}

/**
 * Trust-On-First-Use (TOFU) host key store keyed per (host, port).
 * Never silently accepts unknown keys and always rejects changed keys.
 */
class HostKeyStore(private val storage: HostKeyStorage) {
    private val lock = Any()

    fun verify(
        host: String,
        port: Int,
        algorithm: String,
        sha256Fingerprint: String,
    ): HostKeyDecision = synchronized(lock) {
        val entries = storage.load()
        val key = hostKeyId(host, port)
        val existing = entries[key]
        when {
            existing == null -> HostKeyDecision.UnknownFirstUse(
                host = host.trim().lowercase(),
                port = port,
                algorithm = algorithm,
                sha256Fingerprint = sha256Fingerprint,
            )

            existing.sha256Fingerprint == sha256Fingerprint -> HostKeyDecision.Trusted(existing)

            else -> HostKeyDecision.ChangedMismatch(
                host = host.trim().lowercase(),
                port = port,
                algorithm = algorithm,
                expectedFingerprint = existing.sha256Fingerprint,
                actualFingerprint = sha256Fingerprint,
            )
        }
    }

    fun trust(host: String, port: Int, algorithm: String, sha256Fingerprint: String): StoredHostKey =
        synchronized(lock) {
            val normalizedHost = host.trim().lowercase()
            val key = hostKeyId(normalizedHost, port)
            val entries = storage.load().toMutableMap()
            val entry = StoredHostKey(normalizedHost, port, algorithm, sha256Fingerprint)
            entries[key] = entry
            storage.save(entries)
            entry
        }

    fun forget(host: String, port: Int): Boolean = synchronized(lock) {
        val key = hostKeyId(host, port)
        val entries = storage.load().toMutableMap()
        val removed = entries.remove(key) != null
        if (removed) {
            storage.save(entries)
        }
        removed
    }

    fun getStored(host: String, port: Int): StoredHostKey? = synchronized(lock) {
        storage.load()[hostKeyId(host, port)]
    }

    fun listAll(): List<StoredHostKey> = synchronized(lock) {
        storage.load().values.toList()
    }

    companion object {
        const val KNOWN_HOSTS_FILE_NAME = "known_hosts.tsv"

        fun hostKeyId(host: String, port: Int): String = "${host.trim().lowercase()}:$port"

        fun sha256Fingerprint(publicKey: PublicKey): String {
            val wireBytes = Buffer.PlainBuffer().putPublicKey(publicKey).compactData
            return sha256Fingerprint(wireBytes)
        }

        fun sha256Fingerprint(wireBytes: ByteArray): String {
            val digest = MessageDigest.getInstance("SHA-256").digest(wireBytes)
            val b64 = Base64.getEncoder().withoutPadding().encodeToString(digest)
            return "SHA256:$b64"
        }

        fun keyAlgorithmName(publicKey: PublicKey): String =
            runCatching { KeyType.fromKey(publicKey).toString() }
                .getOrElse { publicKey.algorithm }
    }
}
