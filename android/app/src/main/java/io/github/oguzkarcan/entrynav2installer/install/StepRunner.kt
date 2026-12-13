package io.github.oguzkarcan.entrynav2installer.install

import io.github.oguzkarcan.entrynav2installer.ssh.ExecResult
import io.github.oguzkarcan.entrynav2installer.ssh.RemoteExecutor
import java.io.IOException

data class StepRunSummary(
    val allSucceeded: Boolean,
    val failedStepId: String?,
    val failureReason: String?,
    val stepStates: List<StepUiState>,
    val fullLog: String,
)

/**
 * Executes an ordered list of [InstallStep]s over a [RemoteExecutor].
 * - Always asks [confirmWriteStep] before any step where `writesToCar == true`.
 * - Stops immediately on the first failed step or declined confirmation.
 * - Streams live output and accumulates the complete session log.
 */
class StepRunner(
    private val executor: RemoteExecutor,
) {
    suspend fun run(
        steps: List<InstallStep>,
        confirmWriteStep: suspend (InstallStep) -> Boolean = { false },
        onStepState: (StepUiState) -> Unit = {},
        onLogLine: (String) -> Unit = {},
    ): StepRunSummary {
        val states = steps.map {
            StepUiState(
                id = it.id,
                title = it.title,
                command = it.command,
                writesToCar = it.writesToCar,
                status = StepStatus.PENDING,
            )
        }.toMutableList()

        val fullLog = StringBuilder()
        // stdout and stderr callbacks arrive on different threads: serialize every append.
        val logLock = Any()
        fun log(line: String) {
            synchronized(logLock) {
                fullLog.appendLine(line)
                onLogLine(line)
            }
        }

        states.forEach { onStepState(it) }

        for ((index, step) in steps.withIndex()) {
            if (step.writesToCar) {
                log("[${step.id}] Waiting for user confirmation before writing to car...")
                val approved = confirmWriteStep(step)
                if (!approved) {
                    val reason = "Cancelled by user before executing writing step ${step.id}."
                    log("[${step.id}] CANCELLED: $reason")
                    val updated = states[index].copy(status = StepStatus.FAILED, summary = reason)
                    states[index] = updated
                    onStepState(updated)
                    return StepRunSummary(
                        allSucceeded = false,
                        failedStepId = step.id,
                        failureReason = reason,
                        stepStates = states.toList(),
                        fullLog = fullLog.toString(),
                    )
                }
            }

            val stepOut = StringBuilder()
            fun updateRunning(summary: String = "") = synchronized(stepOut) {
                val updated = states[index].copy(
                    status = StepStatus.RUNNING,
                    summary = summary,
                    output = stepOut.toString(),
                )
                states[index] = updated
                onStepState(updated)
            }

            log("=== [${step.id}] ${step.title} ===")
            log("$ ${step.command}")
            updateRunning("Running...")

            val outcome: StepCheckOutcome = when (val action = step.action) {
                is StepAction.Upload -> runUpload(step, action, stepOut, ::log, ::updateRunning)
                is StepAction.Exec -> runExec(step, action, stepOut, ::log, ::updateRunning)
            }

            val finalState = when (outcome) {
                is StepCheckOutcome.Ok -> {
                    log("[${step.id}] OK: ${outcome.summary}")
                    states[index].copy(
                        status = StepStatus.OK,
                        summary = outcome.summary,
                        output = stepOut.toString(),
                    )
                }

                is StepCheckOutcome.Warn -> {
                    log("[${step.id}] WARN: ${outcome.summary}")
                    states[index].copy(
                        status = StepStatus.WARN,
                        summary = outcome.summary,
                        output = stepOut.toString(),
                    )
                }

                is StepCheckOutcome.Failed -> {
                    log("[${step.id}] FAILED: ${outcome.reason}")
                    states[index].copy(
                        status = StepStatus.FAILED,
                        summary = outcome.reason,
                        output = stepOut.toString(),
                    )
                }
            }
            states[index] = finalState
            onStepState(finalState)

            if (outcome is StepCheckOutcome.Failed) {
                return StepRunSummary(
                    allSucceeded = false,
                    failedStepId = step.id,
                    failureReason = outcome.reason,
                    stepStates = states.toList(),
                    fullLog = fullLog.toString(),
                )
            }
        }

        return StepRunSummary(
            allSucceeded = true,
            failedStepId = null,
            failureReason = null,
            stepStates = states.toList(),
            fullLog = fullLog.toString(),
        )
    }

    private suspend fun runUpload(
        step: InstallStep,
        action: StepAction.Upload,
        stepOut: StringBuilder,
        log: (String) -> Unit,
        updateRunning: (String) -> Unit,
    ): StepCheckOutcome {
        if (!action.localFile.isFile) {
            return StepCheckOutcome.Failed("Local verified archive not found: ${action.localFile.name}")
        }
        val expectedSize = action.localFile.length()
        return try {
            var lastReportedPct = -1
            val remoteSize = executor.upload(action.localFile, action.remotePath) { sent, total ->
                val pct = if (total > 0) ((sent * 100) / total).toInt() else 0
                if (pct != lastReportedPct && (pct % 10 == 0 || pct == 100)) {
                    lastReportedPct = pct
                    updateRunning("Uploading $pct% (${sent / 1024} KB / ${total / 1024} KB)")
                }
            }
            val msg = "Uploaded ${action.localFile.name} -> ${action.remotePath} (local=$expectedSize B, remote=$remoteSize B)"
            stepOut.appendLine(msg)
            log(msg)
            if (remoteSize != expectedSize) {
                StepCheckOutcome.Failed("Size mismatch after upload: local=$expectedSize B, remote=$remoteSize B")
            } else {
                StepCheckOutcome.Ok("size matches ($remoteSize B)")
            }
        } catch (e: IOException) {
            val err = "Upload error: ${e.message ?: e.javaClass.simpleName}"
            stepOut.appendLine(err)
            log(err)
            StepCheckOutcome.Failed(err)
        }
    }

    private suspend fun runExec(
        step: InstallStep,
        action: StepAction.Exec,
        stepOut: StringBuilder,
        log: (String) -> Unit,
        updateRunning: (String) -> Unit,
    ): StepCheckOutcome {
        return try {
            var result: ExecResult = executor.exec(action.command) { line ->
                synchronized(stepOut) {
                    stepOut.appendLine(line)
                    log(line)
                    updateRunning("Running...")
                }
            }

            if (result.exitCode != 0 && !action.fallbackCommand.isNullOrBlank()) {
                val note = "Primary command failed (exit ${result.exitCode}); retrying with BusyBox fallback..."
                stepOut.appendLine(note)
                log(note)
                log("$ ${action.fallbackCommand}")
                result = executor.exec(action.fallbackCommand) { line ->
                    synchronized(stepOut) {
                        stepOut.appendLine(line)
                        log(line)
                        updateRunning("Running fallback...")
                    }
                }
            }

            if (step.expectDisconnect) {
                // Exit -1 means no exit status came back because the link dropped: the expected reboot case.
                // A real non-zero exit (e.g. 127 command not found) means the reboot did not happen.
                if (result.exitCode > 0) {
                    StepCheckOutcome.Failed("Reboot command failed (exit ${result.exitCode}); the head unit did not restart.")
                } else {
                    StepCheckOutcome.Ok("Reboot command sent (exit ${result.exitCode}).")
                }
            } else {
                step.check(result)
            }
        } catch (e: IOException) {
            if (step.expectDisconnect) {
                val note = "Connection dropped during reboot (expected): ${e.message ?: e.javaClass.simpleName}"
                stepOut.appendLine(note)
                log(note)
                StepCheckOutcome.Ok("Reboot sent (connection dropped as expected).")
            } else {
                val err = "SSH execution error: ${e.message ?: e.javaClass.simpleName}"
                stepOut.appendLine(err)
                log(err)
                StepCheckOutcome.Failed(err)
            }
        }
    }
}
