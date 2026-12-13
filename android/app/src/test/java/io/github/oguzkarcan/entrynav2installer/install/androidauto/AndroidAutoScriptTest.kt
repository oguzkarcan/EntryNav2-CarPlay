package io.github.oguzkarcan.entrynav2installer.install.androidauto

import io.github.oguzkarcan.entrynav2installer.install.FakeRemoteExecutor
import io.github.oguzkarcan.entrynav2installer.install.StepRunner
import io.github.oguzkarcan.entrynav2installer.install.StepStatus
import io.github.oguzkarcan.entrynav2installer.ssh.ExecResult
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class AndroidAutoScriptTest {
    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun goldenCommandsMatchSpecSection62AndUpstreamV100() {
        assertEquals(
            "/tmp/entrynav2-android-auto-1.0.0-armhf.tar",
            AndroidAutoScript.remoteArchivePath("v1.0.0"),
        )
        assertEquals(
            "cd /tmp && rm -rf entrynav2-android-auto-1.0.0 && tar -xf entrynav2-android-auto-1.0.0-armhf.tar && cd entrynav2-android-auto-1.0.0 && md5sum -c MD5SUMS",
            AndroidAutoScript.cmdA2UnpackAndMd5("1.0.0"),
        )
        assertEquals(
            "head -n 1 /etc/version; df -k /",
            AndroidAutoScript.CMD_A3_CAR_INFO,
        )
        assertEquals(
            """
                cd /tmp/entrynav2-android-auto-1.0.0 && L=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib
                for f in opt/aa/entry-aad opt/aa/aa-supervisor opt/hmi/data/ro/Plugins/EntryAad/libEntryAad.so; do
                    LD_TRACE_LOADED_OBJECTS=1 LD_WARN=yes LD_BIND_NOW=yes LD_LIBRARY_PATH=${'$'}L /lib/ld-linux-armhf.so.3 ./${'$'}f 2>&1 |
                        grep -E 'not found|undefined symbol|not defined in file'
                done
            """.trimIndent(),
            AndroidAutoScript.cmdA4LoaderCheck("1.0.0"),
        )
        assertEquals(
            "cd /tmp/entrynav2-android-auto-1.0.0 && L=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib && LD_LIBRARY_PATH=\$L XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 HOME=/tmp busybox timeout -t 60 ./opt/aa/aa-supervisor --compat",
            AndroidAutoScript.cmdA5Compat("1.0.0"),
        )
        assertEquals(
            "rm -rf /tmp/entrynav2-android-auto-1.0.0 /tmp/entrynav2-android-auto-1.0.0-armhf.tar; reboot",
            AndroidAutoScript.cmdA7Reboot("1.0.0"),
        )
    }

    @Test
    fun a6ScriptContainsVerbatimStep3SetEAndRemountRoTrap() {
        val a6 = AndroidAutoScript.cmdA6Install("1.0.0")
        assertTrue("set -e missing", a6.contains("set -e"))
        assertTrue("remount ro EXIT trap missing", a6.contains("trap cleanup_ro EXIT"))
        assertTrue(
            "signal trap must also cover HUP/PIPE (phone disconnect)",
            a6.contains("trap 'cleanup_ro; exit 1' INT TERM HUP PIPE"),
        )
        assertTrue(
            "REMOUNTED_RW must be set before remounting rw",
            a6.indexOf("REMOUNTED_RW=1") < a6.indexOf("mount -o remount,rw /"),
        )
        assertTrue("remount-ro failure marker missing", a6.contains(AndroidAutoScript.REMOUNT_RO_FAILED_MARKER))
        assertTrue("mount -o remount,ro / missing inside trap", a6.contains("mount -o remount,ro /"))
        assertTrue(a6.contains("mount -o remount,rw /"))
        assertTrue(a6.contains("mkdir -p /opt/hmi/data/ro/Plugins/EntryAad /opt/aa"))
        assertTrue(a6.contains("rm -f /opt/hmi/data/ro/Plugins/EntryAad/* /opt/aa/*"))
        assertTrue(a6.contains("cp opt/hmi/data/ro/Plugins/EntryAad/* /opt/hmi/data/ro/Plugins/EntryAad/"))
        assertTrue(a6.contains("cp opt/aa/* /opt/aa/"))
        assertTrue(a6.contains("chmod 755 /opt/aa/entry-aad /opt/aa/aa-supervisor /opt/hmi/data/ro/Plugins/EntryAad/libEntryAad.so"))
        assertTrue(a6.contains("touch /opt/aa/.installed-by-entryaad /opt/hmi/data/ro/Plugins/EntryAad/.installed-by-entryaad"))
        assertTrue(a6.contains("sync"))
        assertTrue(a6.contains("cd / && md5sum -c /tmp/entrynav2-android-auto-1.0.0/MD5SUMS"))
    }

    @Test
    fun parsesFreeSpaceOnRootSingleLineAndBusyBoxWrapped() {
        val singleLine = """
            202402191339
            Filesystem           1K-blocks      Used Available Use% Mounted on
            /dev/mmcblk0p2          512000    450000     62000  88% /
        """.trimIndent()
        assertEquals(62_000L, AndroidAutoScript.parseAvailableKbOnRoot(singleLine))

        val wrappedBusyBox = """
            202402191339
            Filesystem           1K-blocks      Used Available Use% Mounted on
            /dev/disk/by-label/rootfs
                                    512000    500000     12000  98% /
        """.trimIndent()
        assertEquals(12_000L, AndroidAutoScript.parseAvailableKbOnRoot(wrappedBusyBox))
    }

    @Test
    fun detectsVersionsNewerThanTarget100() {
        assertFalse(AndroidAutoScript.isNewerThanScriptTarget("1.0.0"))
        assertFalse(AndroidAutoScript.isNewerThanScriptTarget("v1.0.0"))
        assertFalse(AndroidAutoScript.isNewerThanScriptTarget("0.13.0"))
        assertTrue(AndroidAutoScript.isNewerThanScriptTarget("1.0.1"))
        assertTrue(AndroidAutoScript.isNewerThanScriptTarget("v1.1.0"))
        assertTrue(AndroidAutoScript.isNewerThanScriptTarget("2.0.0"))
    }

    @Test
    fun checkStepsAllowWirelessOnlyBlockAndStopOnLowDiskOrLoaderError() = runTest {
        val archive = File(tempFolder.root, "entrynav2-android-auto-1.0.0-armhf.tar").apply {
            writeBytes(ByteArray(512))
        }
        val steps = AndroidAutoScript.checkSteps("1.0.0", archive)
        assertEquals(listOf("A1", "A2", "A3", "A4", "A5"), steps.map { it.id })
        assertTrue(steps.none { it.writesToCar })

        // Passing flow where A4 grep exits 1 with empty output and A5 prints wireless-only block
        val wirelessOnlyExec = FakeRemoteExecutor(execHandler = { cmd ->
            when {
                cmd == AndroidAutoScript.cmdA2UnpackAndMd5("1.0.0") ->
                    ExecResult(0, "opt/aa/entry-aad: OK\nopt/aa/aa-supervisor: OK\n", "")
                cmd == AndroidAutoScript.CMD_A3_CAR_INFO ->
                    ExecResult(0, "202402191339\nFilesystem 1K-blocks Used Available Use% Mounted on\n/dev/root 500000 400000 100000 80% /\n", "")
                cmd == AndroidAutoScript.cmdA4LoaderCheck("1.0.0") ->
                    ExecResult(1, "", "")
                cmd == AndroidAutoScript.cmdA5Compat("1.0.0") ->
                    ExecResult(1, "@ok|libxsvideo|ok\n@block|spp|wireless only\n", "")
                else -> ExecResult(0, "", "")
            }
        })
        val summary = StepRunner(wirelessOnlyExec).run(steps)
        assertTrue("Wireless-only block should warn and allow install", summary.allSucceeded)
        assertEquals(StepStatus.WARN, summary.stepStates.last().status)

        // Low disk space on / (< 16384 KB) must fail A3 and stop before A4
        val lowDiskExec = FakeRemoteExecutor(execHandler = { cmd ->
            when (cmd) {
                AndroidAutoScript.cmdA2UnpackAndMd5("1.0.0") -> ExecResult(0, "opt/aa/entry-aad: OK\n", "")
                AndroidAutoScript.CMD_A3_CAR_INFO ->
                    ExecResult(0, "202402191339\nFilesystem 1K-blocks Used Available Use% Mounted on\n/dev/root 500000 490000 10000 98% /\n", "")
                else -> ExecResult(0, "", "")
            }
        })
        val lowDiskRun = StepRunner(lowDiskExec).run(steps)
        assertFalse(lowDiskRun.allSucceeded)
        assertEquals("A3", lowDiskRun.failedStepId)
    }

    @Test(expected = IllegalArgumentException::class)
    fun rejectsUnsafeVersionStrings() {
        AndroidAutoScript.cmdA7Reboot("1.0.0; rm -rf /")
    }
}
