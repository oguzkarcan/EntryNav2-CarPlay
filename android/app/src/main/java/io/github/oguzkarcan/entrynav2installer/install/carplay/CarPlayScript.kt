package io.github.oguzkarcan.entrynav2installer.install.carplay

import io.github.oguzkarcan.entrynav2installer.install.CompatParser
import io.github.oguzkarcan.entrynav2installer.install.InstallStep
import io.github.oguzkarcan.entrynav2installer.install.StepAction
import io.github.oguzkarcan.entrynav2installer.install.StepCheckOutcome
import io.github.oguzkarcan.entrynav2installer.release.ReleaseAsset
import io.github.oguzkarcan.entrynav2installer.release.ReleaseInfo
import java.io.File

/**
 * Exact remote commands for EntryNav2-CarPlay, matching README.md ("Installation")
 * and docs/ANDROID_INSTALLER_PLAN.md §6.1 line-for-line.
 */
object CarPlayScript {
    const val REPO_OWNER = "oguzkarcan"
    const val REPO_NAME = "EntryNav2-CarPlay"
    const val REPO_URL = "https://github.com/oguzkarcan/EntryNav2-CarPlay"
    const val PROJECT_NAME = "EntryNav2-CarPlay"
    const val AUTHOR = "Oğuz Karcan"
    const val LICENSE = "GPL-3.0-or-later"

    const val REMOTE_ARCHIVE_PATH = "/tmp/entrynav2-carplay.tar.gz"

    const val CMD_C2_UNPACK =
        "rm -rf /tmp/carplay-stage && mkdir -p /tmp/carplay-stage && tar -xzf /tmp/entrynav2-carplay.tar.gz -C /tmp/carplay-stage"

    const val CMD_C2_UNPACK_BUSYBOX_FALLBACK =
        "rm -rf /tmp/carplay-stage && mkdir -p /tmp/carplay-stage && gzip -dc /tmp/entrynav2-carplay.tar.gz | tar -xf - -C /tmp/carplay-stage"

    const val CMD_C3_COMPAT =
        "LD_LIBRARY_PATH=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 /tmp/carplay-stage/install-root/opt/carplay/carplayd --compat"

    const val CMD_C4_DRY_RUN =
        "sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe --dry-run"

    const val CMD_C5_INSTALL =
        "sh /tmp/carplay-stage/deploy/install.sh --stage /tmp/carplay-stage/install-root --mode safe"

    const val CMD_C6_REBOOT = "systemctl reboot"

    const val KILL_SWITCH_PATH = "/var/local/data/CarPlay/killswitch"

    const val CMD_KILL_SWITCH =
        "touch /var/local/data/CarPlay/killswitch && " +
            "{ [ ! -d /tmp/entry-carplay-service ] || touch /tmp/entry-carplay-service/STOP; }"

    const val CMD_CHECK_KILL_SWITCH =
        "if [ -e /var/local/data/CarPlay/killswitch ]; then echo ON; else echo OFF; fi"

    const val CMD_UNDO_KILL_SWITCH = "rm -f /var/local/data/CarPlay/killswitch"

    const val LOG_PATH_APP = "/var/local/data/CarPlay/app.log"
    const val LOG_PATH_SERVICE = "/tmp/entry-carplay-service.log"

    fun liveTailCommand(logPath: String): String {
        require(logPath == LOG_PATH_APP || logPath == LOG_PATH_SERVICE) {
            "Unsupported live-tail log path: $logPath"
        }
        return "tail -n 200 -f $logPath"
    }

    const val REMOTE_CONFIG_PATH = CarPlayConfigDocument.REMOTE_PATH
    const val REMOTE_CONFIG_TMP_PATH = CarPlayConfigDocument.REMOTE_TMP_PATH
    const val REMOTE_CONFIG_BAK_PATH = CarPlayConfigDocument.REMOTE_BAK_PATH

    /** Run before uploading carplay.conf.tmp: the folder may not exist before the first save. */
    const val CMD_PREPARE_CONFIG_DIR = "mkdir -p /var/local/data/CarPlay"

    const val CMD_COMMIT_CONFIG =
        "mkdir -p /var/local/data/CarPlay && " +
            "if [ -f /var/local/data/CarPlay/carplay.conf ]; then cp -p /var/local/data/CarPlay/carplay.conf /var/local/data/CarPlay/carplay.conf.bak; fi && " +
            "chmod 0644 /var/local/data/CarPlay/carplay.conf.tmp && " +
            "mv /var/local/data/CarPlay/carplay.conf.tmp /var/local/data/CarPlay/carplay.conf && sync"

    const val CMD_CHECK_INSTALLED_VERSION =
        "if [ -f /opt/carplay/VERSION ]; then cat /opt/carplay/VERSION; elif [ -f /var/local/data/CarPlay/VERSION ]; then cat /var/local/data/CarPlay/VERSION; else echo unknown; fi"

    val LOG_PATHS = listOf(
        "/var/local/data/CarPlay/app.log",
        "/tmp/entry-carplay-service.log",
    )

    fun uninstallDryRunCommand(keepData: Boolean): String =
        if (keepData) {
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh --keep-data --dry-run"
        } else {
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh --dry-run"
        }

    fun uninstallCommand(keepData: Boolean): String =
        if (keepData) {
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh --keep-data"
        } else {
            "sh /var/local/data/CarPlay/.install-backup/uninstall.sh"
        }

    fun findArchiveAsset(release: ReleaseInfo): ReleaseAsset? =
        release.assets.firstOrNull {
            it.name.startsWith("entrynav2-carplay-") && it.name.endsWith("-armhf.tar.gz")
        } ?: release.assets.firstOrNull { it.name.endsWith(".tar.gz") }

    fun findChecksumAsset(release: ReleaseInfo): ReleaseAsset? =
        release.assets.firstOrNull { it.name == "SHA256SUMS" }
            ?: release.assets.firstOrNull { it.name.endsWith(".sha256") }

    fun parseInstalledVersion(stdout: String): String {
        val line = stdout.lineSequence().map { it.trim() }.firstOrNull { it.isNotEmpty() } ?: return "unknown"
        return if (line.equals("unknown", ignoreCase = true)) "unknown" else line
    }

    /**
     * Read-only / `/tmp`-only verification steps C1–C4.
     */
    fun checkSteps(verifiedArchive: File): List<InstallStep> = listOf(
        InstallStep(
            id = "C1",
            title = "Upload archive to /tmp",
            command = "upload ${verifiedArchive.name} -> $REMOTE_ARCHIVE_PATH",
            writesToCar = false,
            action = StepAction.Upload(localFile = verifiedArchive, remotePath = REMOTE_ARCHIVE_PATH),
        ),
        InstallStep(
            id = "C2",
            title = "Unpack into /tmp/carplay-stage",
            command = CMD_C2_UNPACK,
            writesToCar = false,
            action = StepAction.Exec(
                command = CMD_C2_UNPACK,
                fallbackCommand = CMD_C2_UNPACK_BUSYBOX_FALLBACK,
            ),
        ),
        InstallStep(
            id = "C3",
            title = "Compatibility self-check (--compat)",
            command = CMD_C3_COMPAT,
            writesToCar = false,
            action = StepAction.Exec(CMD_C3_COMPAT),
            check = { res ->
                val compat = CompatParser.parse(
                    res.combinedOutput,
                    allowAndroidAutoWirelessOnlyException = false,
                )
                when {
                    compat.isBlocked -> {
                        val keys = compat.blockingItems.joinToString(", ") { "${it.key} (${it.detail})" }
                        StepCheckOutcome.Failed("Blocked by @block: $keys")
                    }

                    res.exitCode != 0 -> {
                        StepCheckOutcome.Failed("carplayd --compat exited with ${res.exitCode}")
                    }

                    compat.hasWarnings -> {
                        val keys = compat.warningItems.joinToString(", ") { it.key }
                        StepCheckOutcome.Warn("Passed with warnings: $keys")
                    }

                    else -> StepCheckOutcome.Ok("Compatibility check passed (no @block).")
                }
            },
        ),
        InstallStep(
            id = "C4",
            title = "Safe-mode dry run",
            command = CMD_C4_DRY_RUN,
            writesToCar = false,
            action = StepAction.Exec(CMD_C4_DRY_RUN),
        ),
    )

    /**
     * Car-writing install + reboot steps C5–C6. Each requires explicit user confirmation.
     */
    fun installSteps(): List<InstallStep> = listOf(
        InstallStep(
            id = "C5",
            title = "Install in safe mode",
            command = CMD_C5_INSTALL,
            writesToCar = true,
            action = StepAction.Exec(CMD_C5_INSTALL),
        ),
        InstallStep(
            id = "C6",
            title = "Reboot head unit",
            command = CMD_C6_REBOOT,
            writesToCar = true,
            expectDisconnect = true,
            action = StepAction.Exec(CMD_C6_REBOOT),
        ),
    )

    fun uninstallSteps(keepData: Boolean): List<InstallStep> = listOf(
        InstallStep(
            id = "U1",
            title = "Uninstall dry run",
            command = uninstallDryRunCommand(keepData),
            writesToCar = false,
            action = StepAction.Exec(uninstallDryRunCommand(keepData)),
        ),
        InstallStep(
            id = "U2",
            title = "Uninstall CarPlay",
            command = uninstallCommand(keepData),
            writesToCar = true,
            action = StepAction.Exec(uninstallCommand(keepData)),
        ),
        InstallStep(
            id = "U3",
            title = "Reboot head unit",
            command = CMD_C6_REBOOT,
            writesToCar = true,
            expectDisconnect = true,
            action = StepAction.Exec(CMD_C6_REBOOT),
        ),
    )

    fun killSwitchStep(): InstallStep = InstallStep(
        id = "K1",
        title = "Trigger CarPlay kill switch",
        command = CMD_KILL_SWITCH,
        writesToCar = true,
        action = StepAction.Exec(CMD_KILL_SWITCH),
    )

    fun undoKillSwitchStep(): InstallStep = InstallStep(
        id = "K2",
        title = "Undo CarPlay kill switch",
        command = CMD_UNDO_KILL_SWITCH,
        writesToCar = true,
        action = StepAction.Exec(CMD_UNDO_KILL_SWITCH),
    )
}
