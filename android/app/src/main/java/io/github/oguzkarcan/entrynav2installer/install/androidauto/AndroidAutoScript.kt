package io.github.oguzkarcan.entrynav2installer.install.androidauto

import io.github.oguzkarcan.entrynav2installer.install.CompatParser
import io.github.oguzkarcan.entrynav2installer.install.InstallStep
import io.github.oguzkarcan.entrynav2installer.install.StepAction
import io.github.oguzkarcan.entrynav2installer.install.StepCheckOutcome
import io.github.oguzkarcan.entrynav2installer.release.ReleaseAsset
import io.github.oguzkarcan.entrynav2installer.release.ReleaseInfo
import java.io.File

/**
 * Exact remote commands for Jiraiya43/EntryNav2-Android-Auto, matching
 * `docs/INSTALLATION.md` at tag `v1.0.0` and `docs/ANDROID_INSTALLER_PLAN.md` §6.2.
 */
object AndroidAutoScript {
    const val REPO_OWNER = "Jiraiya43"
    const val REPO_NAME = "EntryNav2-Android-Auto"
    const val REPO_URL = "https://github.com/Jiraiya43/EntryNav2-Android-Auto"
    const val PROJECT_NAME = "EntryNav2-Android-Auto"
    const val AUTHOR = "Jiraiya43"
    const val LICENSE = "PolyForm-Noncommercial-1.0.0"

    const val SCRIPT_TARGET_VERSION = "1.0.0"
    const val MIN_FREE_KB_ON_ROOT = 16_384L

    const val CMD_A3_CAR_INFO = "head -n 1 /etc/version; df -k /"

    val LOG_PATHS = listOf(
        "/var/local/data/AA/app.log",
        "/var/local/data/AA/service.log",
        "/tmp/entry-aa-service.log",
        "/var/local/data/AA/update-report.txt",
    )

    private val SAFE_VERSION_REGEX = Regex("""^[0-9A-Za-z._-]+$""")

    fun validateVersion(version: String): String {
        val clean = version.trim().removePrefix("v").removePrefix("V")
        require(clean.isNotEmpty() && SAFE_VERSION_REGEX.matches(clean)) {
            "Unsafe Android Auto version string: '$version'"
        }
        return clean
    }

    fun remoteArchivePath(version: String): String {
        val v = validateVersion(version)
        return "/tmp/entrynav2-android-auto-$v-armhf.tar"
    }

    fun cmdA2UnpackAndMd5(version: String): String {
        val v = validateVersion(version)
        return "cd /tmp && rm -rf entrynav2-android-auto-$v && tar -xf entrynav2-android-auto-$v-armhf.tar && cd entrynav2-android-auto-$v && md5sum -c MD5SUMS"
    }

    fun cmdA4LoaderCheck(version: String): String {
        val v = validateVersion(version)
        return """
            cd /tmp/entrynav2-android-auto-$v && L=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib
            for f in opt/aa/entry-aad opt/aa/aa-supervisor opt/hmi/data/ro/Plugins/EntryAad/libEntryAad.so; do
                LD_TRACE_LOADED_OBJECTS=1 LD_WARN=yes LD_BIND_NOW=yes LD_LIBRARY_PATH=${'$'}L /lib/ld-linux-armhf.so.3 ./${'$'}f 2>&1 |
                    grep -E 'not found|undefined symbol|not defined in file'
            done
        """.trimIndent()
    }

    fun cmdA5Compat(version: String): String {
        val v = validateVersion(version)
        return "cd /tmp/entrynav2-android-auto-$v && L=/usr/local/lib:/opt/hmi/lib:/usr/lib:/lib && LD_LIBRARY_PATH=\$L XDG_RUNTIME_DIR=/run/system/0 WAYLAND_DISPLAY=wayland-0 HOME=/tmp busybox timeout -t 60 ./opt/aa/aa-supervisor --compat"
    }

    /** Printed by A6 when `/` stays writable after the copy; the step then reports WARN, not OK. */
    const val REMOUNT_RO_FAILED_MARKER = "@remount-ro-failed"

    fun cmdA6Install(version: String): String {
        val v = validateVersion(version)
        return """
            set -e
            REMOUNTED_RW=0
            cleanup_ro() {
                if [ "${'$'}REMOUNTED_RW" -eq 1 ]; then
                    sync || true
                    mount -o remount,ro / || true
                fi
            }
            trap cleanup_ro EXIT
            trap 'cleanup_ro; exit 1' INT TERM HUP PIPE
            cd /tmp/entrynav2-android-auto-$v
            REMOUNTED_RW=1
            mount -o remount,rw /
            mkdir -p /opt/hmi/data/ro/Plugins/EntryAad /opt/aa
            rm -f /opt/hmi/data/ro/Plugins/EntryAad/* /opt/aa/*
            cp opt/hmi/data/ro/Plugins/EntryAad/* /opt/hmi/data/ro/Plugins/EntryAad/
            cp opt/aa/* /opt/aa/
            chmod 755 /opt/aa/entry-aad /opt/aa/aa-supervisor /opt/hmi/data/ro/Plugins/EntryAad/libEntryAad.so
            touch /opt/aa/.installed-by-entryaad /opt/hmi/data/ro/Plugins/EntryAad/.installed-by-entryaad
            sync
            mount -o remount,ro / || echo "$REMOUNT_RO_FAILED_MARKER mount -o remount,ro / failed; reboot to restore read-only"
            REMOUNTED_RW=0
            cd / && md5sum -c /tmp/entrynav2-android-auto-$v/MD5SUMS
        """.trimIndent()
    }

    fun cmdA7Reboot(version: String): String {
        val v = validateVersion(version)
        return "rm -rf /tmp/entrynav2-android-auto-$v /tmp/entrynav2-android-auto-$v-armhf.tar; reboot"
    }

    fun upstreamInstallationDocUrl(tagName: String): String =
        "$REPO_URL/blob/$tagName/docs/INSTALLATION.md#uninstalling"

    fun upstreamMaintenanceDocUrl(tagName: String): String =
        "$REPO_URL/blob/$tagName/docs/MAINTENANCE.md"

    fun findArchiveAsset(release: ReleaseInfo): ReleaseAsset? =
        release.assets.firstOrNull {
            it.name.startsWith("entrynav2-android-auto-") && it.name.endsWith("-armhf.tar")
        } ?: release.assets.firstOrNull { it.name.endsWith(".tar") }

    fun findChecksumAsset(release: ReleaseInfo, archiveAsset: ReleaseAsset? = null): ReleaseAsset? {
        if (archiveAsset != null) {
            release.assets.firstOrNull { it.name == "${archiveAsset.name}.sha256" }?.let { return it }
        }
        return release.assets.firstOrNull { it.name.endsWith(".tar.sha256") }
            ?: release.assets.firstOrNull { it.name.endsWith(".sha256") }
    }

    /**
     * Returns true if [version] is strictly newer than [SCRIPT_TARGET_VERSION] (1.0.0).
     */
    fun isNewerThanScriptTarget(version: String): Boolean {
        val current = parseSemverCore(version) ?: return false
        val target = parseSemverCore(SCRIPT_TARGET_VERSION) ?: return false
        for (i in 0 until 3) {
            if (current[i] != target[i]) return current[i] > target[i]
        }
        return false
    }

    private fun parseSemverCore(version: String): IntArray? {
        val core = version.trim().removePrefix("v").removePrefix("V").substringBefore('-')
        val parts = core.split('.')
        if (parts.isEmpty()) return null
        val major = parts.getOrNull(0)?.toIntOrNull() ?: return null
        val minor = parts.getOrNull(1)?.toIntOrNull() ?: 0
        val patch = parts.getOrNull(2)?.toIntOrNull() ?: 0
        return intArrayOf(major, minor, patch)
    }

    /**
     * Verifies `md5sum -c` output: every checksum line must end with `: OK` and at least one
     * checksum line must be present. Ignores our non-fatal `WARNING:` remount line.
     */
    fun isAllMd5Ok(stdout: String): Boolean {
        val lines = stdout.lineSequence()
            .map { it.trim() }
            .filter { it.isNotEmpty() && !it.startsWith("WARNING:") && !it.startsWith(REMOUNT_RO_FAILED_MARKER) }
            .toList()
        if (lines.isEmpty()) return false
        return lines.all { it.endsWith(": OK") }
    }

    /**
     * Extracts the `Available` column (in 1K-blocks) for `/` from `df -k /` output.
     * Supports both single-line rows and BusyBox two-line wrapped rows.
     */
    fun parseAvailableKbOnRoot(output: String): Long? {
        val lines = output.lineSequence().map { it.trim() }.filter { it.isNotEmpty() }.toList()
        for (line in lines) {
            if (line.startsWith("Filesystem", ignoreCase = true)) continue
            val tokens = line.split(Regex("\\s+"))
            // Standard row: <fs> <1k-blocks> <used> <avail> <use%> <mounted-on>
            if (tokens.size >= 6 && tokens.last() == "/") {
                tokens[3].toLongOrNull()?.let { return it }
            }
            // BusyBox wrapped second row: <1k-blocks> <used> <avail> <use%> /
            if (tokens.size == 5 && tokens.last() == "/") {
                tokens[2].toLongOrNull()?.let { return it }
            }
        }
        return null
    }

    /**
     * Read-only / `/tmp`-only verification steps A1–A5.
     */
    fun checkSteps(version: String, verifiedArchive: File): List<InstallStep> {
        val v = validateVersion(version)
        val remoteArchive = remoteArchivePath(v)
        val a2Cmd = cmdA2UnpackAndMd5(v)
        val a4Cmd = cmdA4LoaderCheck(v)
        val a5Cmd = cmdA5Compat(v)

        return listOf(
            InstallStep(
                id = "A1",
                title = "Upload archive to /tmp",
                command = "upload ${verifiedArchive.name} -> $remoteArchive",
                writesToCar = false,
                action = StepAction.Upload(localFile = verifiedArchive, remotePath = remoteArchive),
            ),
            InstallStep(
                id = "A2",
                title = "Unpack + MD5 check in /tmp",
                command = a2Cmd,
                writesToCar = false,
                action = StepAction.Exec(a2Cmd),
                check = { res ->
                    when {
                        res.exitCode != 0 -> StepCheckOutcome.Failed("Unpack/MD5 failed (exit ${res.exitCode})")
                        !isAllMd5Ok(res.stdout) -> StepCheckOutcome.Failed("Not all MD5SUMS lines reported OK")
                        else -> StepCheckOutcome.Ok("Unpacked and all MD5SUMS OK.")
                    }
                },
            ),
            InstallStep(
                id = "A3",
                title = "Car info & free space on /",
                command = CMD_A3_CAR_INFO,
                writesToCar = false,
                action = StepAction.Exec(CMD_A3_CAR_INFO),
                check = { res ->
                    if (res.exitCode != 0) {
                        StepCheckOutcome.Failed("Car info command failed (exit ${res.exitCode})")
                    } else {
                        val availKb = parseAvailableKbOnRoot(res.stdout)
                        when {
                            availKb == null -> StepCheckOutcome.Failed("Could not parse free KB on / from df -k /")
                            availKb < MIN_FREE_KB_ON_ROOT -> StepCheckOutcome.Failed(
                                "Insufficient space on /: $availKb KB available (need >= $MIN_FREE_KB_ON_ROOT KB).",
                            )
                            else -> StepCheckOutcome.Ok("Available on /: $availKb KB (>= $MIN_FREE_KB_ON_ROOT KB).")
                        }
                    }
                },
            ),
            InstallStep(
                id = "A4",
                title = "Dynamic loader check",
                command = a4Cmd,
                writesToCar = false,
                action = StepAction.Exec(a4Cmd),
                check = { res ->
                    val trimmed = res.combinedOutput.trim()
                    if (trimmed.isNotEmpty()) {
                        StepCheckOutcome.Failed("Missing libraries or symbols reported by loader.")
                    } else if (res.exitCode != 0 && res.exitCode != 1) {
                        // grep returns exit 1 when nothing matches (which is the passing case).
                        StepCheckOutcome.Failed("Loader check failed unexpectedly (exit ${res.exitCode}).")
                    } else {
                        StepCheckOutcome.Ok("Loader check printed nothing (all symbols resolved).")
                    }
                },
            ),
            InstallStep(
                id = "A5",
                title = "Compatibility check (--compat)",
                command = a5Cmd,
                writesToCar = false,
                action = StepAction.Exec(a5Cmd),
                check = { res ->
                    val compat = CompatParser.parse(
                        res.combinedOutput,
                        allowAndroidAutoWirelessOnlyException = true,
                    )
                    when {
                        compat.isBlocked -> {
                            val keys = compat.blockingItems.joinToString(", ") { "${it.key} (${it.detail})" }
                            StepCheckOutcome.Failed("Blocked by @block: $keys")
                        }

                        compat.wirelessOnlyWarnings.isNotEmpty() -> {
                            val keys = compat.wirelessOnlyWarnings.joinToString(", ") { it.key }
                            StepCheckOutcome.Warn(
                                "Wireless-only @block on $keys — wireless unavailable, USB mode install allowed.",
                            )
                        }

                        res.exitCode != 0 -> {
                            StepCheckOutcome.Failed("aa-supervisor --compat exited with ${res.exitCode}")
                        }

                        compat.hasWarnings -> {
                            val keys = compat.warningItems.joinToString(", ") { it.key }
                            StepCheckOutcome.Warn("Passed with warnings: $keys")
                        }

                        else -> StepCheckOutcome.Ok("Compatibility check passed (no @block).")
                    }
                },
            ),
        )
    }

    /**
     * Car-writing install + reboot steps A6–A7. Each requires explicit user confirmation.
     */
    fun installSteps(version: String): List<InstallStep> {
        val v = validateVersion(version)
        val a6Cmd = cmdA6Install(v)
        val a7Cmd = cmdA7Reboot(v)
        return listOf(
            InstallStep(
                id = "A6",
                title = "Install Android Auto onto /",
                command = a6Cmd,
                writesToCar = true,
                action = StepAction.Exec(a6Cmd),
                check = { res ->
                    when {
                        res.exitCode != 0 -> StepCheckOutcome.Failed("Install/readback failed (exit ${res.exitCode})")
                        !isAllMd5Ok(res.stdout) -> StepCheckOutcome.Failed("Readback md5sum -c did not report all OK")
                        res.combinedOutput.contains(REMOUNT_RO_FAILED_MARKER) -> StepCheckOutcome.Warn(
                            "Installed and readback OK, but / could not be remounted read-only. The reboot (A7) restores it.",
                        )
                        else -> StepCheckOutcome.Ok("Installed and readback MD5SUMS all OK.")
                    }
                },
            ),
            InstallStep(
                id = "A7",
                title = "Clean /tmp & reboot head unit",
                command = a7Cmd,
                writesToCar = true,
                expectDisconnect = true,
                action = StepAction.Exec(a7Cmd),
            ),
        )
    }
}
