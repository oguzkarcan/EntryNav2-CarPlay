package io.github.oguzkarcan.entrynav2installer.release

import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.BufferedReader
import java.io.File
import java.io.InputStreamReader
import java.net.InetAddress
import java.net.ServerSocket
import java.net.SocketException
import java.security.MessageDigest
import kotlin.concurrent.thread

class DownloaderTest {
    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var serverSocket: ServerSocket
    private var serverThread: Thread? = null
    private var port: Int = 0
    private val payload = ByteArray(128 * 1024) { (it % 251).toByte() }
    private val payloadSha256: String by lazy {
        MessageDigest.getInstance("SHA-256").digest(payload).joinToString("") { "%02x".format(it) }
    }

    @Before
    fun setUp() {
        serverSocket = ServerSocket(0, 16, InetAddress.getByName("127.0.0.1"))
        port = serverSocket.localPort
        serverThread = thread(isDaemon = true, name = "test-http-server") {
            while (!serverSocket.isClosed) {
                val client = try {
                    serverSocket.accept()
                } catch (_: SocketException) {
                    break
                }
                client.use { sock ->
                    val reader = BufferedReader(InputStreamReader(sock.getInputStream(), Charsets.ISO_8859_1))
                    val requestLine = reader.readLine() ?: return@use
                    val path = requestLine.split(' ').getOrNull(1) ?: "/"
                    val headers = mutableMapOf<String, String>()
                    while (true) {
                        val line = reader.readLine() ?: break
                        if (line.isEmpty()) break
                        val idx = line.indexOf(':')
                        if (idx > 0) {
                            headers[line.substring(0, idx).trim().lowercase()] = line.substring(idx + 1).trim()
                        }
                    }

                    val out = sock.getOutputStream()
                    when (path) {
                        "/redirect-archive" -> {
                            val resp = "HTTP/1.1 302 Found\r\n" +
                                "Location: http://127.0.0.1:$port/archive.tar.gz\r\n" +
                                "Content-Length: 0\r\nConnection: close\r\n\r\n"
                            out.write(resp.toByteArray(Charsets.ISO_8859_1))
                        }

                        "/archive.tar.gz" -> {
                            val range = headers["range"]
                            if (range != null && range.startsWith("bytes=")) {
                                val start = range.removePrefix("bytes=").substringBefore("-").toInt()
                                val slice = payload.copyOfRange(start, payload.size)
                                val head = "HTTP/1.1 206 Partial Content\r\n" +
                                    "Content-Range: bytes $start-${payload.size - 1}/${payload.size}\r\n" +
                                    "Content-Length: ${slice.size}\r\nConnection: close\r\n\r\n"
                                out.write(head.toByteArray(Charsets.ISO_8859_1))
                                out.write(slice)
                            } else {
                                val head = "HTTP/1.1 200 OK\r\n" +
                                    "Content-Length: ${payload.size}\r\nConnection: close\r\n\r\n"
                                out.write(head.toByteArray(Charsets.ISO_8859_1))
                                out.write(payload)
                            }
                        }

                        "/SHA256SUMS" -> {
                            val body = "$payloadSha256  entrynav2-carplay-v0.3.1-armhf.tar.gz\n".toByteArray()
                            val head = "HTTP/1.1 200 OK\r\nContent-Length: ${body.size}\r\nConnection: close\r\n\r\n"
                            out.write(head.toByteArray(Charsets.ISO_8859_1))
                            out.write(body)
                        }

                        "/SHA256SUMS.bad" -> {
                            val body = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff  entrynav2-carplay-v0.3.1-armhf.tar.gz\n".toByteArray()
                            val head = "HTTP/1.1 200 OK\r\nContent-Length: ${body.size}\r\nConnection: close\r\n\r\n"
                            out.write(head.toByteArray(Charsets.ISO_8859_1))
                            out.write(body)
                        }

                        else -> {
                            out.write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".toByteArray())
                        }
                    }
                    out.flush()
                }
            }
        }
    }

    @After
    fun tearDown() {
        runCatching { serverSocket.close() }
        serverThread?.join(1_000)
    }

    @Test
    fun downloadsFollowsRedirectAndVerifiesSha256() = runTest {
        val downloader = Downloader(tempFolder.root)
        val archive = ReleaseAsset(
            name = "entrynav2-carplay-v0.3.1-armhf.tar.gz",
            downloadUrl = "http://127.0.0.1:$port/redirect-archive",
            sizeBytes = payload.size.toLong(),
        )
        val sums = ReleaseAsset(
            name = "SHA256SUMS",
            downloadUrl = "http://127.0.0.1:$port/SHA256SUMS",
            sizeBytes = 104,
        )

        var lastBytes = 0L
        val res = downloader.downloadAndVerify("carplay", "v0.3.1", archive, sums) { p ->
            lastBytes = p.bytesDownloaded
        }
        assertTrue(res is VerifiedDownloadResult.Verified)
        res as VerifiedDownloadResult.Verified
        assertEquals(payloadSha256, res.sha256)
        assertEquals(payload.size.toLong(), lastBytes)
        assertTrue(res.archiveFile.isFile)

        // Offline verification succeeds without touching the network
        val offline = downloader.checkOfflineVerified(
            "carplay",
            "v0.3.1",
            archive.name,
            sums.name,
        )
        assertTrue(offline is VerifiedDownloadResult.Verified)
    }

    @Test
    fun resumesPartialDownloadAndVerifiesSha256() = runTest {
        val downloader = Downloader(tempFolder.root)
        val dir = downloader.releaseDir("carplay", "v0.3.1")
        dir.mkdirs()
        val partFile = File(dir, "entrynav2-carplay-v0.3.1-armhf.tar.gz.part")
        partFile.writeBytes(payload.copyOfRange(0, 40_000))

        val archive = ReleaseAsset(
            name = "entrynav2-carplay-v0.3.1-armhf.tar.gz",
            downloadUrl = "http://127.0.0.1:$port/archive.tar.gz",
            sizeBytes = payload.size.toLong(),
        )
        val sums = ReleaseAsset(
            name = "SHA256SUMS",
            downloadUrl = "http://127.0.0.1:$port/SHA256SUMS",
            sizeBytes = 104,
        )

        val res = downloader.downloadAndVerify("carplay", "v0.3.1", archive, sums)
        assertTrue(res is VerifiedDownloadResult.Verified)
        assertEquals(payloadSha256, (res as VerifiedDownloadResult.Verified).sha256)
        assertFalse(partFile.exists())
    }

    @Test
    fun blocksAndDeletesArchiveOnChecksumMismatch() = runTest {
        val downloader = Downloader(tempFolder.root)
        val archive = ReleaseAsset(
            name = "entrynav2-carplay-v0.3.1-armhf.tar.gz",
            downloadUrl = "http://127.0.0.1:$port/archive.tar.gz",
            sizeBytes = payload.size.toLong(),
        )
        val badSums = ReleaseAsset(
            name = "SHA256SUMS",
            downloadUrl = "http://127.0.0.1:$port/SHA256SUMS.bad",
            sizeBytes = 104,
        )

        val res = downloader.downloadAndVerify("carplay", "v0.3.1", archive, badSums)
        assertTrue(res is VerifiedDownloadResult.ChecksumMismatch)
        val archiveFile = File(downloader.releaseDir("carplay", "v0.3.1"), archive.name)
        assertFalse("Unverified archive must not be promoted", archiveFile.exists())
    }

    @Test
    fun parsesGitHubReleasesJsonAndSkipsDrafts() {
        val sampleJson = """
            [
              {
                "tag_name": "v0.3.1",
                "name": "v0.3.1 — Wired MFi default",
                "html_url": "https://github.com/oguzkarcan/EntryNav2-CarPlay/releases/tag/v0.3.1",
                "published_at": "2026-12-01T10:00:00Z",
                "prerelease": false,
                "draft": false,
                "assets": [
                  {
                    "name": "entrynav2-carplay-v0.3.1-armhf.tar.gz",
                    "browser_download_url": "https://example.invalid/carplay.tar.gz",
                    "size": 1026341
                  },
                  {
                    "name": "SHA256SUMS",
                    "browser_download_url": "https://example.invalid/SHA256SUMS",
                    "size": 104
                  }
                ]
              },
              {
                "tag_name": "v0.4.0-draft",
                "name": "Draft",
                "draft": true,
                "prerelease": true,
                "assets": []
              }
            ]
        """.trimIndent()

        val releases = GitHubReleases.parseReleasesJson(sampleJson)
        assertEquals(1, releases.size)
        assertEquals("v0.3.1", releases[0].tagName)
        assertEquals("0.3.1", releases[0].cleanVersion)
        assertEquals(2, releases[0].assets.size)
    }
}
