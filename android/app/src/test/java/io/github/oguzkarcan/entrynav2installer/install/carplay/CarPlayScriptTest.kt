package io.github.oguzkarcan.entrynav2installer.install.carplay

import io.github.oguzkarcan.entrynav2installer.install.FakeRemoteExecutor
import io.github.oguzkarcan.entrynav2installer.install.StepAction
import io.github.oguzkarcan.entrynav2installer.install.StepRunner
import io.github.oguzkarcan.entrynav2installer.ssh.ExecResult
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class CarPlayScriptTest {
    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun goldenCommandsMatchSpecSection61Exactly() {
        assertEquals("/tmp/entrynav2-carplay.tar.gz", CarPlayScript.REMOTE_ARCHIVE_PATH)
        assertEquals(
            "rm -rf /tmp/carplay-stage && mkdir -p /tmp/carplay-stage && tar -xzf /tmp/entrynav2-carplay.tar.gz -C /tmp/carplay-stage",
            CarPlayScript.CMD_C2_UNPACK,
        )
        assertEquals(
            "rm -rf /tmp/carplay-stage && mkdir -p /tmp/carplay-stage && gzip -dc /tmp/entrynav2-carplay.tar.gz | tar -xf - -C /tmp/carplay-stage",
            CarPlayScript.CMD_C2_UNPACK_BUSYBOX_FALLBACK,
        )
        assertEquals(
            "LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat",
            CarPlayScript.CMD_C3_COMPAT,
        )
        assertEquals(
            "sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run",
            CarPlayScript.CMD_C4_DRY_RUN,
        )
        assertEquals(
            "sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe",
            CarPlayScript.CMD_C5_INSTALL,
        )
        assertEquals("systemctl reboot", CarPlayScript.CMD_C6_REBOOT)
        assertEquals(
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run",
            CarPlayScript.uninstallDryRunCommand(keepData = false),
        )
        assertEquals(
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh --keep-data --dry-run",
            CarPlayScript.uninstallDryRunCommand(keepData = true),
        )
        assertEquals(
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh",
            CarPlayScript.uninstallCommand(keepData = false),
        )
        assertEquals(
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh --keep-data",
            CarPlayScript.uninstallCommand(keepData = true),
        )
        assertEquals(
            "touch /var/local/data/CarPlay/killswitch && " +
                "{ [ ! -d /tmp/entry-carplay-service ] || touch /tmp/entry-carplay-service/STOP; }",
            CarPlayScript.CMD_KILL_SWITCH,
        )
        assertEquals(
            listOf("/var/local/data/CarPlay/app.log", "/tmp/entry-carplay-service.log"),
            CarPlayScript.LOG_PATHS,
        )
    }

    @Test
    fun checkStepsHaveCorrectWriteFlagsAndFailOnBlock() = runTest {
        val archive = File(tempFolder.root, "entrynav2-carplay-v0.3.1-armhf.tar.gz").apply {
            writeBytes(ByteArray(256))
        }
        val steps = CarPlayScript.checkSteps(archive)
        assertEquals(listOf("C1", "C2", "C3", "C4"), steps.map { it.id })
        assertTrue(steps.none { it.writesToCar })
        assertEquals(
            CarPlayScript.CMD_C2_UNPACK_BUSYBOX_FALLBACK,
            (steps[1].action as StepAction.Exec).fallbackCommand,
        )

        val blockedExec = FakeRemoteExecutor(execHandler = { cmd ->
            if (cmd == CarPlayScript.CMD_C3_COMPAT) {
                ExecResult(0, "@ok|libxsvideo|ok\n@block|hmi_abi|incompatible\n", "")
            } else {
                ExecResult(0, "", "")
            }
        })
        val blockedRun = StepRunner(blockedExec).run(steps)
        assertFalse(blockedRun.allSucceeded)
        assertEquals("C3", blockedRun.failedStepId)
        assertFalse("C4 must not run after C3 @block", CarPlayScript.CMD_C4_DRY_RUN in blockedExec.executedCommands)

        val okExec = FakeRemoteExecutor(execHandler = { cmd ->
            if (cmd == CarPlayScript.CMD_C3_COMPAT) {
                ExecResult(0, "@ok|libxsvideo|ok\n@info|mfi|disabled\n", "")
            } else {
                ExecResult(0, "ok\n", "")
            }
        })
        val okRun = StepRunner(okExec).run(steps)
        assertTrue(okRun.allSucceeded)
    }

    @Test
    fun installAndUninstallStepsRequireConfirmationForCarWrites() {
        val install = CarPlayScript.installSteps()
        assertEquals(listOf("C5", "C6"), install.map { it.id })
        assertTrue(install.all { it.writesToCar })
        assertTrue(install[1].expectDisconnect)

        val uninstall = CarPlayScript.uninstallSteps(keepData = false)
        assertEquals(listOf("U1", "U2", "U3"), uninstall.map { it.id })
        assertFalse(uninstall[0].writesToCar)
        assertTrue(uninstall[1].writesToCar)
        assertTrue(uninstall[2].writesToCar)
        assertTrue(uninstall[2].expectDisconnect)

        assertTrue(CarPlayScript.killSwitchStep().writesToCar)
    }

    @Test
    fun parseInstalledVersionReturnsUnknownWhenAbsent() {
        assertEquals("unknown", CarPlayScript.parseInstalledVersion(""))
        assertEquals("unknown", CarPlayScript.parseInstalledVersion("unknown\n"))
        assertEquals("v0.3.1", CarPlayScript.parseInstalledVersion("v0.3.1\n"))
    }
}
