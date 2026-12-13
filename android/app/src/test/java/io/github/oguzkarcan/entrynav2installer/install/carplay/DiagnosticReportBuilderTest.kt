package io.github.oguzkarcan.entrynav2installer.install.carplay

import io.github.oguzkarcan.entrynav2installer.install.FakeRemoteExecutor
import io.github.oguzkarcan.entrynav2installer.ssh.ExecResult
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DiagnosticReportBuilderTest {
    @Test
    fun collectAndRedactAssemblesAllSectionsAndScrubsPii() = runTest {
        val fake = FakeRemoteExecutor(execHandler = { cmd ->
            when (cmd) {
                DiagnosticReportBuilder.CMD_ETC_VERSION ->
                    ExecResult(0, "202402191339\n", "")

                DiagnosticReportBuilder.CMD_DF_ROOT ->
                    ExecResult(0, "Filesystem 1K-blocks Used Available Use% Mounted on\n/dev/root 524288 400000 124288 76% /\n", "")

                DiagnosticReportBuilder.CMD_UPTIME ->
                    ExecResult(0, " 12:34:56 up 15 min, load average: 0.42, 0.30, 0.20\n", "")

                DiagnosticReportBuilder.CMD_COMPAT_INSTALLED_OR_STAGED ->
                    ExecResult(0, "@ok|libxsvideo|ok\n@ok|mfi|/dev/i2c-0 addr=0x10\n", "")

                DiagnosticReportBuilder.CMD_CARPLAY_CONF ->
                    ExecResult(0, "enabled=1\nwired=1\nwireless=0\n", "")

                DiagnosticReportBuilder.CMD_GUARD_STATE ->
                    ExecResult(
                        0,
                        "PRESENT: /var/local/data/CarPlay/killswitch\nabsent:  /tmp/entry-carplay-crash-guard\n",
                        "",
                    )

                DiagnosticReportBuilder.CMD_APP_LOG_TAIL_500 ->
                    ExecResult(
                        0,
                        "BT peer aa:bb:cc:dd:ee:ff VIN=WBA1A11090J123456 host=169.254.1.0 peer=192.168.42.19\n",
                        "",
                    )

                DiagnosticReportBuilder.CMD_SERVICE_LOG_TAIL_500 ->
                    ExecResult(
                        0,
                        "saved pairing for 00008110-001A2B3C4D5E6F78 serial=C02XYZ12345 password=topsecret\n",
                        "",
                    )

                else -> ExecResult(1, "", "unexpected command: $cmd")
            }
        })

        val report = DiagnosticReportBuilder.collectAndRedact(fake)

        // All required sections present
        assertTrue(report.contains("--- /etc/version ---"))
        assertTrue(report.contains("202402191339"))
        assertTrue(report.contains("--- df -k / ---"))
        assertTrue(report.contains("124288"))
        assertTrue(report.contains("--- uptime ---"))
        assertTrue(report.contains("up 15 min"))
        assertTrue(report.contains("--- Kill-switch & Crash-guard state ---"))
        assertTrue(report.contains("PRESENT: /var/local/data/CarPlay/killswitch"))
        assertTrue(report.contains("--- carplayd --compat ---"))
        assertTrue(report.contains("@ok|mfi|/dev/i2c-0 addr=0x10"))
        assertTrue(report.contains("--- /var/local/data/CarPlay/carplay.conf ---"))
        assertTrue(report.contains("wired=1"))
        assertTrue(report.contains("--- /var/local/data/CarPlay/app.log (last 500 lines) ---"))
        assertTrue(report.contains("--- /tmp/entry-carplay-service.log (last 500 lines) ---"))

        // Sensitive data scrubbed by LogRedactor
        assertFalse(report.contains("aa:bb:cc:dd:ee:ff"))
        assertFalse(report.contains("WBA1A11090J123456"))
        assertFalse(report.contains("192.168.42.19"))
        assertFalse(report.contains("00008110-001A2B3C4D5E6F78"))
        assertFalse(report.contains("C02XYZ12345"))
        assertFalse(report.contains("topsecret"))
        assertTrue(report.contains("[REDACTED-MAC]"))
        assertTrue(report.contains("[REDACTED-VIN]"))
        assertTrue(report.contains("[REDACTED-IP]"))
        assertTrue(report.contains("[REDACTED-UDID]"))
        assertTrue(report.contains("[REDACTED-SERIAL]"))
        assertTrue(report.contains("[REDACTED-SECRET]"))

        // ENET link-local IP preserved
        assertTrue(report.contains("169.254.1.0"))
    }

    @Test
    fun killSwitchParsingAndUndoStepMatchSpec() {
        assertEquals(KillSwitchState.ON, DiagnosticReportBuilder.parseKillSwitchOutput("ON\n"))
        assertEquals(KillSwitchState.OFF, DiagnosticReportBuilder.parseKillSwitchOutput("OFF\n"))
        assertEquals(KillSwitchState.UNKNOWN, DiagnosticReportBuilder.parseKillSwitchOutput(""))

        val undoStep = CarPlayScript.undoKillSwitchStep()
        assertTrue(undoStep.writesToCar)
        assertEquals("rm -f /var/local/data/CarPlay/killswitch", undoStep.command)
    }

    @Test
    fun liveTailCommandAcceptsKnownLogsAndRejectsArbitraryPaths() {
        assertEquals(
            "tail -n 200 -f /var/local/data/CarPlay/app.log",
            CarPlayScript.liveTailCommand(CarPlayScript.LOG_PATH_APP),
        )
        assertEquals(
            "tail -n 200 -f /tmp/entry-carplay-service.log",
            CarPlayScript.liveTailCommand(CarPlayScript.LOG_PATH_SERVICE),
        )
    }

    @Test(expected = IllegalArgumentException::class)
    fun liveTailRejectsArbitraryPath() {
        CarPlayScript.liveTailCommand("/etc/shadow")
    }
}
