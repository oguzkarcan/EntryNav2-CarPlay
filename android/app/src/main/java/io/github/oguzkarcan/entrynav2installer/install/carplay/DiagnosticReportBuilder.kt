package io.github.oguzkarcan.entrynav2installer.install.carplay

import io.github.oguzkarcan.entrynav2installer.install.LogRedactor
import io.github.oguzkarcan.entrynav2installer.ssh.RemoteExecutor

enum class KillSwitchState(val label: String) {
    UNKNOWN("Unknown (tap Check)"),
    OFF("OFF"),
    ON("ON (/var/local/data/CarPlay/killswitch present)"),
}

data class DiagnosticReportData(
    val etcVersion: String,
    val dfRoot: String,
    val uptime: String,
    val compatOutput: String,
    val carplayConf: String,
    val appLogTail: String,
    val serviceLogTail: String,
    val guardState: String,
)

/**
 * Collects read-only CarPlay diagnostics from the head unit, formats them into one text report,
 * and passes the entire output through [LogRedactor] before it can be shared.
 */
object DiagnosticReportBuilder {
    const val SHARE_FILE_NAME = "entrynav2-carplay-diagnostic-report-redacted.txt"

    const val CMD_ETC_VERSION = "cat /etc/version 2>&1 || true"
    const val CMD_DF_ROOT = "df -k / 2>&1 || true"
    const val CMD_UPTIME = "uptime 2>&1 || true"
    const val CMD_COMPAT_INSTALLED_OR_STAGED =
        "if [ -x /opt/carplay/carplayd ]; then " +
            "LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 /opt/carplay/carplayd --compat 2>&1 || true; " +
            "elif [ -x /tmp/carplay-stage/install-root/opt/carplay/carplayd ]; then " +
            "LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat 2>&1 || true; " +
            "else echo '(carplayd binary not found in /opt/carplay or /tmp/carplay-stage)'; fi"
    const val CMD_CARPLAY_CONF =
        "if [ -f /var/local/data/CarPlay/carplay.conf ]; then cat /var/local/data/CarPlay/carplay.conf 2>&1; else echo '(not present)'; fi"
    const val CMD_APP_LOG_TAIL_500 =
        "if [ -f /var/local/data/CarPlay/app.log ]; then tail -n 500 /var/local/data/CarPlay/app.log 2>&1; else echo '(not present)'; fi"
    const val CMD_SERVICE_LOG_TAIL_500 =
        "if [ -f /tmp/entry-carplay-service.log ]; then tail -n 500 /tmp/entry-carplay-service.log 2>&1; else echo '(not present)'; fi"
    const val CMD_GUARD_STATE =
        "for p in " +
            "/var/local/data/CarPlay/killswitch " +
            "/var/local/data/CarPlay/app.disable " +
            "/tmp/entry-carplay-service/STOP " +
            "/tmp/entry-carplay-crash-guard " +
            "/tmp/entry-carplay-disabled-until-reboot " +
            "/var/local/data/CarPlay/app-guard " +
            "/var/local/data/CarPlay/bootguard " +
            "/tmp/entry-carplayd-ddp-needs-reboot; do " +
            "if [ -e \"\$p\" ]; then " +
            "echo \"PRESENT: \$p\"; " +
            "if [ -s \"\$p\" ]; then head -n 20 \"\$p\" 2>&1 | sed 's/^/  /'; fi; " +
            "else echo \"absent:  \$p\"; fi; " +
            "done"

    fun parseKillSwitchOutput(stdout: String): KillSwitchState {
        val token = stdout.lineSequence().map { it.trim() }.firstOrNull { it.isNotEmpty() }
            ?: return KillSwitchState.UNKNOWN
        return when (token.uppercase()) {
            "ON" -> KillSwitchState.ON
            "OFF" -> KillSwitchState.OFF
            else -> KillSwitchState.UNKNOWN
        }
    }

    suspend fun collectAndRedact(
        executor: RemoteExecutor,
        onStatus: (String) -> Unit = {},
    ): String {
        onStatus("Reading /etc/version...")
        val etcVersion = executor.exec(CMD_ETC_VERSION).combinedOutput.trim()

        onStatus("Checking df -k / and uptime...")
        val dfRoot = executor.exec(CMD_DF_ROOT).combinedOutput.trim()
        val uptime = executor.exec(CMD_UPTIME).combinedOutput.trim()

        onStatus("Running carplayd --compat...")
        val compatOutput = executor.exec(CMD_COMPAT_INSTALLED_OR_STAGED).combinedOutput.trim()

        onStatus("Reading carplay.conf...")
        val carplayConf = executor.exec(CMD_CARPLAY_CONF).combinedOutput.trim()

        onStatus("Checking kill-switch and crash-guard state...")
        val guardState = executor.exec(CMD_GUARD_STATE).combinedOutput.trim()

        onStatus("Reading last 500 lines of app.log and entry-carplay-service.log...")
        val appLogTail = executor.exec(CMD_APP_LOG_TAIL_500).combinedOutput.trim()
        val serviceLogTail = executor.exec(CMD_SERVICE_LOG_TAIL_500).combinedOutput.trim()

        val data = DiagnosticReportData(
            etcVersion = etcVersion,
            dfRoot = dfRoot,
            uptime = uptime,
            compatOutput = compatOutput,
            carplayConf = carplayConf,
            appLogTail = appLogTail,
            serviceLogTail = serviceLogTail,
            guardState = guardState,
        )
        return assembleAndRedact(data)
    }

    fun assembleAndRedact(data: DiagnosticReportData): String {
        val raw = buildString {
            appendLine("=== EntryNav2-CarPlay Diagnostic Report ===")
            appendLine("Redaction: MACs, VINs, Apple UDIDs, serial numbers, passwords, and non-169.254.x.x IPs redacted.")
            appendLine()
            appendSection("/etc/version", data.etcVersion)
            appendSection("df -k /", data.dfRoot)
            appendSection("uptime", data.uptime)
            appendSection("Kill-switch & Crash-guard state", data.guardState)
            appendSection("carplayd --compat", data.compatOutput)
            appendSection("/var/local/data/CarPlay/carplay.conf", data.carplayConf)
            appendSection("/var/local/data/CarPlay/app.log (last 500 lines)", data.appLogTail)
            appendSection("/tmp/entry-carplay-service.log (last 500 lines)", data.serviceLogTail)
        }
        return LogRedactor.redact(raw)
    }

    private fun StringBuilder.appendSection(title: String, body: String) {
        appendLine("--- $title ---")
        appendLine(body.ifBlank { "(empty)" })
        appendLine()
    }
}
