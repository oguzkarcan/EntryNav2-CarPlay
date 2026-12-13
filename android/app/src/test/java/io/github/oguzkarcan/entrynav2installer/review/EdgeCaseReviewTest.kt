package io.github.oguzkarcan.entrynav2installer.review

import io.github.oguzkarcan.entrynav2installer.install.FakeRemoteExecutor
import io.github.oguzkarcan.entrynav2installer.install.InstallStep
import io.github.oguzkarcan.entrynav2installer.install.LogRedactor
import io.github.oguzkarcan.entrynav2installer.install.StepAction
import io.github.oguzkarcan.entrynav2installer.install.StepRunner
import io.github.oguzkarcan.entrynav2installer.install.StepStatus
import io.github.oguzkarcan.entrynav2installer.install.androidauto.AndroidAutoScript
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayConfigDocument
import io.github.oguzkarcan.entrynav2installer.install.carplay.CarPlayScript
import io.github.oguzkarcan.entrynav2installer.net.CarConnectionMethod
import io.github.oguzkarcan.entrynav2installer.net.CarNetworkDiagnostics
import io.github.oguzkarcan.entrynav2installer.net.EthernetLinkState
import io.github.oguzkarcan.entrynav2installer.net.HeadUnitDiscovery
import io.github.oguzkarcan.entrynav2installer.net.NetworkSummary
import io.github.oguzkarcan.entrynav2installer.net.RawInterfaceInfo
import io.github.oguzkarcan.entrynav2installer.release.ChecksumFiles
import io.github.oguzkarcan.entrynav2installer.release.Downloader
import io.github.oguzkarcan.entrynav2installer.release.ReleaseAsset
import io.github.oguzkarcan.entrynav2installer.release.VerifiedDownloadResult
import io.github.oguzkarcan.entrynav2installer.ssh.ExecResult
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.awaitCancellation
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.IOException
import java.net.ServerSocket
import java.security.MessageDigest
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread

/** REVIEW-ONLY edge-case tests (pure JVM). Tests named `observed_*` pin CURRENT behaviour that the review reports. */
class EdgeCaseReviewTest {
    @get:Rule
    val tmp = TemporaryFolder()

    // ---------------- carplay.conf round-trip ----------------

    private fun edit(text: String, vararg kv: Pair<String, String>): String {
        val doc = CarPlayConfigDocument.parse(text)
        val m = doc.initialEditorValues().toMutableMap(); kv.forEach { m[it.first] = it.second }
        return doc.serializeWithEdits(m)
    }

    @Test fun conf_noEdits_isByteIdentical_forTrickyInputs() {
        val inputs = listOf(
            "", "\n", "wired=1", "wired=1\r\n# c\r\n\r\nfoo=bar\r\n", "a=b\rwired=0\r", "  wired = 1  # inline\n\tlog_level=\tdebug\t\n",
            "garbage line without equals\n=novalue\nkey_only=\n", "wired=0\nwired=1\nwired=yes\n", "﻿wired=1\n",
        )
        inputs.forEach { assertEquals(it, edit(it)) }
    }

    @Test fun conf_crlf_noTrailingNewline_append_usesCrlf() {
        assertEquals("wired=1\r\nfoo=x\r\nlog_level=debug\r\n", edit("wired=1\r\nfoo=x", "log_level" to "debug"))
    }

    @Test fun conf_duplicateKeys_lastWins_andOnlyLastIsEdited() {
        val t = "wired=0 # first\nwired=1 # last\n"
        assertEquals("1", CarPlayConfigDocument.parse(t).initialEditorValues()["wired"])
        assertEquals("wired=0 # first\nwired=0 # last\n", edit(t, "wired" to "0"))
    }

    @Test fun conf_inlineComment_whitespace_unknownKeys_preserved() {
        val t = "# header\n  log_level =  info   # verbose?\nfoo_unknown = 1 # keep\n"
        assertEquals("# header\n  log_level =  debug   # verbose?\nfoo_unknown = 1 # keep\n", edit(t, "log_level" to "debug"))
    }

    @Test fun conf_emptyValue_edit() {
        assertEquals("oem_label=Mine\n", edit("oem_label=\n", "oem_label" to "Mine"))
    }

    @Test fun conf_rightHandDrive_backToAuto_removesAllOccurrences() {
        assertEquals("a=1\n", edit("right_hand_drive=1\na=1\nright_hand_drive=0\n", "right_hand_drive" to ""))
    }

    @Test fun oemLabelWithHash_isRejectedByValidation() {
        // '#' starts a comment in carplay.conf, so "My#Car" would re-read as "My".
        assertTrue(CarPlayConfigDocument.validate(mapOf("oem_label" to "My#Car")).containsKey("oem_label"))
    }

    @Test fun oemLabelWithSurroundingSpaces_isRejectedByValidation() {
        assertTrue(CarPlayConfigDocument.validate(mapOf("oem_label" to "  A  ")).containsKey("oem_label"))
        assertTrue(CarPlayConfigDocument.validate(mapOf("oem_label" to "My Car")).isEmpty())
    }

    @Test fun conf_newlineInjection_rejectedByValidation() {
        assertTrue(CarPlayConfigDocument.validate(mapOf("oem_label" to "x\nenabled=0")).isNotEmpty())
        assertTrue(CarPlayConfigDocument.validate(mapOf("mfi_i2c" to "/dev/i2c-0\nwired=1")).isNotEmpty())
        assertTrue(CarPlayConfigDocument.validate(mapOf("log_level" to "debug\nenabled=0")).isNotEmpty())
    }

    @Test fun conf_commitCommand_isAtomicSequence() {
        val c = CarPlayScript.CMD_COMMIT_CONFIG
        val i = listOf("mkdir -p", "cp -p /var/local/data/CarPlay/carplay.conf /var/local/data/CarPlay/carplay.conf.bak", "chmod 0644", "mv /var/local/data/CarPlay/carplay.conf.tmp /var/local/data/CarPlay/carplay.conf", "sync")
            .map { c.indexOf(it) }
        assertTrue(i.all { it >= 0 } && i == i.sorted())
        assertTrue("each step chained with &&", c.contains("; fi && chmod") && c.contains(" && mv ") && c.endsWith("&& sync"))
    }

    // ---------------- discovery bounds ----------------

    @Test fun discovery_slash16_isCappedToLocalSlash24() {
        val plan = HeadUnitDiscovery.buildDiscoveryPlan("eth0", "169.254.77.5", "")
        assertEquals(listOf("169.254.1.0"), plan.tier1Default)
        assertEquals(253, plan.tier3SubnetScan.size)
        assertTrue(plan.tier3SubnetScan.all { it.startsWith("169.254.77.") && it != "169.254.77.5" })
        assertTrue(plan.orderedCandidates.size <= 1 + 254)
    }

    @Test fun discovery_rejectsNonEthernetInterfaces() {
        for (name in listOf("wlan0", "rmnet_data0", "tun0", "ccmni0", "p2p0", "lo")) {
            try { HeadUnitDiscovery.buildDiscoveryPlan(name, "192.168.1.5", ""); fail(name) } catch (_: IllegalArgumentException) { }
        }
    }

    @Test fun discovery_arpTier_onlyMatchingInterface_completeEntries() {
        val arp = buildString {
            appendLine("IP address       HW type     Flags       HW address            Mask     Device")
            appendLine("192.168.42.7     0x1         0x2         aa:bb:cc:dd:ee:01     *        eth0")
            appendLine("192.168.1.1      0x1         0x2         aa:bb:cc:dd:ee:02     *        wlan0")
            appendLine("192.168.42.9     0x1         0x0         00:00:00:00:00:00     *        eth0")
        }
        assertEquals(listOf("192.168.42.7"), HeadUnitDiscovery.parseArpNeighbours(arp, "eth0"))
    }

    @Test fun discovery_parallelism_neverExceeds32_andStopsAtFirstBanner() = runBlocking {
        val plan = HeadUnitDiscovery.buildDiscoveryPlan("eth0", "192.168.42.129", "")
        val inFlight = AtomicInteger(); val maxSeen = AtomicInteger(); val probed = AtomicInteger()
        val found = HeadUnitDiscovery.executePlan(plan, maxParallelism = 500) { host, _ ->
            val n = inFlight.incrementAndGet(); maxSeen.accumulateAndGet(n) { a, b -> maxOf(a, b) }
            probed.incrementAndGet()
            delay(20); inFlight.decrementAndGet()
            if (host == "192.168.42.200") "SSH-2.0-dropbear" else null
        }
        println("max parallel=${maxSeen.get()} probed=${probed.get()} found=$found")
        assertEquals("192.168.42.200", found!!.host)
        assertTrue(maxSeen.get() <= 32)
    }

    @Test fun wifiNetworkWhoseInterfaceIsNamedEth0_isNeverTreatedAsCarLink() {
        // e.g. devices/ChromeOS-ARC builds where the Wi-Fi (or cellular) interface is named eth0/usb0.
        val wifi = NetworkSummary(
            interfaceName = "eth0", transports = listOf("WIFI"), ipv4Addresses = listOf("192.168.1.23"),
            ipv6Addresses = emptyList(), hasInternet = true, isValidated = true, isEthernet = false, ipv4PrefixLength = 24,
        )
        val raw = RawInterfaceInfo(name = "eth0", isUp = true, ipv4Addresses = listOf("192.168.1.23"), ipv4PrefixLength = 24)
        val d = CarNetworkDiagnostics.classifyEthernet(listOf(wifi), listOf(raw))
        println("Wi-Fi on eth0 classified as: ${d.state} / ${d.method} / ${d.interfaceName} ${d.ipv4Address}")
        assertFalse(d.state == EthernetLinkState.READY)
        assertEquals(null, d.ipv4Address)
    }

    // ---------------- checksum / downloader ----------------

    private fun sha(b: ByteArray) = MessageDigest.getInstance("SHA-256").digest(b).joinToString("") { "%02x".format(it) }

    /** Minimal HTTP/1.1 server: path -> (status, headers, body). */
    private fun httpServer(routes: Map<String, Triple<Int, Map<String, String>, ByteArray>>): Pair<Int, () -> Unit> {
        val ss = ServerSocket(0)
        val t = thread(isDaemon = true) {
            while (!ss.isClosed) {
                val s = runCatching { ss.accept() }.getOrNull() ?: break
                thread(isDaemon = true) {
                    s.use {
                        val r = s.getInputStream().bufferedReader()
                        val req = r.readLine() ?: return@thread
                        while (true) { val l = r.readLine() ?: break; if (l.isEmpty()) break }
                        val path = req.split(" ")[1]
                        val (code, hdrs, body) = routes[path] ?: Triple(404, emptyMap(), ByteArray(0))
                        val o = s.getOutputStream()
                        o.write("HTTP/1.1 $code X\r\nContent-Length: ${body.size}\r\nConnection: close\r\n".toByteArray())
                        hdrs.forEach { (k, v) -> o.write("$k: $v\r\n".toByteArray()) }
                        o.write("\r\n".toByteArray()); o.write(body); o.flush()
                    }
                }
            }
        }
        return ss.localPort to { ss.close(); t.interrupt() }
    }

    @Test fun downloader_mismatch_blocks_andLeavesNoArchive() = runBlocking {
        val archive = ByteArray(5000) { it.toByte() }
        val (port, stop) = httpServer(mapOf(
            "/a.tar.gz" to Triple(200, emptyMap(), archive),
            "/SHA256SUMS" to Triple(200, emptyMap(), "${"0".repeat(64)}  a.tar.gz\n".toByteArray()),
        ))
        try {
            val d = Downloader(tmp.newFolder("dl"))
            val r = d.downloadAndVerify("carplay", "v1", ReleaseAsset("a.tar.gz", "http://127.0.0.1:$port/a.tar.gz", 5000), ReleaseAsset("SHA256SUMS", "http://127.0.0.1:$port/SHA256SUMS", 10))
            assertTrue(r is VerifiedDownloadResult.ChecksumMismatch)
            val dir = d.releaseDir("carplay", "v1")
            assertFalse(File(dir, "a.tar.gz").exists()); assertFalse(File(dir, "a.tar.gz.part").exists())
            assertEquals(null, d.checkOfflineVerified("carplay", "v1", "a.tar.gz", "SHA256SUMS"))
        } finally { stop() }
    }

    @Test fun downloader_checksumMissingEntry_failsBeforeArchiveDownload() = runBlocking {
        var archiveHits = 0
        val (port, stop) = httpServer(mapOf(
            "/SHA256SUMS" to Triple(200, emptyMap(), "${"a".repeat(64)}  other.tar.gz\n${"b".repeat(64)}  more.tar.gz\n".toByteArray()),
        ))
        try {
            val r = Downloader(tmp.newFolder("dl")).downloadAndVerify("carplay", "v1",
                ReleaseAsset("a.tar.gz", "http://127.0.0.1:$port/a.tar.gz", 5), ReleaseAsset("SHA256SUMS", "http://127.0.0.1:$port/SHA256SUMS", 5))
            assertTrue(r.toString(), r is VerifiedDownloadResult.Failed)
        } finally { stop() }
    }

    @Test fun downloader_redirect_thenVerified_andTamperDetectedOffline() = runBlocking {
        val archive = "payload".toByteArray()
        val (port, stop) = httpServer(mapOf(
            "/rel/a.tar.gz" to Triple(302, mapOf("Location" to "/objects/blob"), ByteArray(0)),
            "/objects/blob" to Triple(200, emptyMap(), archive),
            "/SHA256SUMS" to Triple(200, emptyMap(), "${sha(archive)} *./dist/a.tar.gz\n".toByteArray()),
        ))
        try {
            val d = Downloader(tmp.newFolder("dl"))
            val r = d.downloadAndVerify("carplay", "v1", ReleaseAsset("a.tar.gz", "http://127.0.0.1:$port/rel/a.tar.gz", 7), ReleaseAsset("SHA256SUMS", "http://127.0.0.1:$port/SHA256SUMS", 7))
            assertTrue(r.toString(), r is VerifiedDownloadResult.Verified)
            File(d.releaseDir("carplay", "v1"), "a.tar.gz").appendText("X")
            assertTrue(d.checkOfflineVerified("carplay", "v1", "a.tar.gz", "SHA256SUMS") is VerifiedDownloadResult.ChecksumMismatch)
        } finally { stop() }
    }

    @Test fun assetNameTraversal_isRefused() = runBlocking {
        val archive = "payload".toByteArray()
        val (port, stop) = httpServer(mapOf(
            "/a" to Triple(200, emptyMap(), archive),
            "/s" to Triple(200, emptyMap(), "${sha(archive)}  evil.tar.gz\n".toByteArray()),
        ))
        try {
            val storage = tmp.newFolder("files", "downloads")
            val d = Downloader(storage)
            try {
                d.downloadAndVerify("carplay", "v1",
                    ReleaseAsset("../../../evil.tar.gz", "http://127.0.0.1:$port/a", 7),
                    ReleaseAsset("../../../x.sha256", "http://127.0.0.1:$port/s", 7))
                fail("unsafe asset name accepted")
            } catch (_: java.io.IOException) { /* refused */ }
            assertFalse(java.io.File(storage.parentFile.parentFile, "evil.tar.gz").exists())
        } finally { stop() }
    }

    @Test fun checksum_bareHashFile_and_namedFile() {
        val h = "ab".repeat(32)
        assertEquals(h, ChecksumFiles.findExpectedSha256("$h\n", "x.tar"))
        assertEquals(h, ChecksumFiles.findExpectedSha256("$h  entrynav2-android-auto-1.0.0-armhf.tar\n", "entrynav2-android-auto-1.0.0-armhf.tar"))
        assertEquals(null, ChecksumFiles.findExpectedSha256("$h  other.tar\n", "x.tar"))
    }

    // ---------------- StepRunner edge cases ----------------

    private fun exec(id: String, cmd: String, writes: Boolean = false, reboot: Boolean = false) =
        InstallStep(id, id, cmd, writes, StepAction.Exec(cmd), expectDisconnect = reboot)

    @Test fun rebootStep_failsWhenCommandFails() = runBlocking {
        val fake = FakeRemoteExecutor(execHandler = { ExecResult(127, "", "sh: systemctl: not found") })
        val r = StepRunner(fake).run(listOf(exec("C6", "systemctl reboot", writes = true, reboot = true)), confirmWriteStep = { true })
        println("reboot exit 127 -> ${r.stepStates.single().status}: ${r.stepStates.single().summary}")
        assertEquals(StepStatus.FAILED, r.stepStates.single().status)
    }

    @Test fun rebootStep_ioExceptionOnDisconnect_isOk() = runBlocking {
        val fake = FakeRemoteExecutor(throwOnCommand = "reboot")
        assertTrue(StepRunner(fake).run(listOf(exec("A7", "reboot", true, true)), confirmWriteStep = { true }).allSucceeded)
    }

    @Test fun cancellationWhileAwaitingConfirmation_runsNothing() = runBlocking {
        val fake = FakeRemoteExecutor()
        val job = launch { StepRunner(fake).run(listOf(exec("C5", "install", writes = true)), confirmWriteStep = { awaitCancellation() }) }
        delay(100); job.cancel(); job.join()
        assertTrue(fake.executedCommands.isEmpty())
    }

    @Test fun cancellationMidExec_propagates_andStopsLaterSteps() = runBlocking {
        val executed = mutableListOf<String>()
        val slow = object : io.github.oguzkarcan.entrynav2installer.ssh.RemoteExecutor by FakeRemoteExecutor() {
            override suspend fun exec(command: String, onLine: (String) -> Unit): ExecResult {
                executed += command; if (command == "slow") delay(10_000); return ExecResult(0, "", "")
            }
        }
        val job = launch { StepRunner(slow).run(listOf(exec("1", "slow"), exec("2", "next"))) }
        delay(100); job.cancel(); job.join()
        assertEquals(listOf("slow"), executed)
    }

    @Test fun observed_nonIoExceptionFromExecutor_escapesStepRunner() = runBlocking {
        val fake = FakeRemoteExecutor(execHandler = { throw IllegalStateException("Not connected") })
        try { StepRunner(fake).run(listOf(exec("C2", "x"))); fail() } catch (e: IllegalStateException) { /* escapes: VMs only catch IOException */ }
    }

    // ---------------- Android Auto version / tag handling ----------------

    @Test fun aaVersion_shellMetacharacters_rejected_withIllegalArgument_notIOException() {
        for (tag in listOf("1.0.0;reboot", "1.0.0\$(id)", "1.0.0`id`", "1.0.0 x", "1.0.0|x", "1.0.0&x", "1.0.0'x", "../1.0.0", "")) {
            try {
                AndroidAutoScript.checkSteps(tag, tmp.newFile())
                fail("accepted $tag")
            } catch (e: IllegalArgumentException) { /* rejected (but VM catches only IOException) */ }
        }
        assertNotNull(AndroidAutoScript.cmdA6Install("v1.2.3-rc.1"))
    }

    // ---------------- LogRedactor gaps ----------------

    @Test fun logRedactor_coversCarplaydIdentifiers() {
        val samples = mapOf(
            "no-separator MAC (carplayd iMACAddress)" to "iMACAddress string #18 = \"A1B2C3D4E5F6\"",
            "BlueZ object path MAC" to "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF connected",
            "IPv6 link-local EUI-64 (embeds MAC)" to "carplay0 fe80::809b:deff:fe3a:4eb/64",
            "IPv6 global" to "addr 2a02:810d:4b3f:1200:1c2e:7aff:fe00:1",
            "unlabeled 40-hex UDID" to "device 00a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3 attached",
            "passwd=" to "passwd=hunter2",
            "lowercase VIN" to "vin wba12345678901234",
            "Wi-Fi SSID (carplayd hostapd log)" to "started hostapd on wlan1 (ssid=\"Alice iPhone CarPlay\", channel=36)",
        )
        samples.forEach { (what, s) -> println("REDACTOR ${if (LogRedactor.redact(s) == s) "LEAKS " else "redacts"} [$what]: ${LogRedactor.redact(s)}") }
        samples.forEach { (what, s) -> assertNotEquals("leaks: $what", s, LogRedactor.redact(s)) }
        val r = LogRedactor.redact(samples.values.joinToString("\n"))
        listOf("A1B2C3D4E5F6", "AA_BB_CC", "fe80::", "2a02:810d", "00a1b2c3d4e5f607", "hunter2", "wba1234", "Alice iPhone").forEach {
            assertFalse("still contains $it", r.contains(it, ignoreCase = true))
        }
        // Must not eat ordinary log text.
        val plain = "12:34:56.789 carplay::Session started on 169.254.1.0 port 7000 ::1"
        assertEquals(plain, LogRedactor.redact(plain))
    }

    @Test fun logRedactor_coversDocumentedClasses() {
        val s = "mac 00:1A:2b:3c:4d:5e ip 192.168.1.20 keep 169.254.1.0 vin=WBA12345678901234 serial: C39ABCDE1234 udid 00008030-001A2C3E0E12802E password: x"
        val r = LogRedactor.redact(s)
        println(r)
        listOf("00:1A", "192.168.1.20", "WBA123", "C39ABCDE", "00008030-001A").forEach { assertFalse(it, r.contains(it)) }
        assertTrue(r.contains("169.254.1.0"))
    }
}
