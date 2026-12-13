package io.github.oguzkarcan.entrynav2installer.install

import io.github.oguzkarcan.entrynav2installer.ssh.ExecResult
import java.io.File

enum class StepStatus {
    PENDING,
    RUNNING,
    OK,
    WARN,
    FAILED,
}

sealed class StepCheckOutcome {
    data class Ok(val summary: String = "OK") : StepCheckOutcome()
    data class Warn(val summary: String) : StepCheckOutcome()
    data class Failed(val reason: String) : StepCheckOutcome()
}

sealed class StepAction {
    data class Exec(
        val command: String,
        val fallbackCommand: String? = null,
    ) : StepAction()

    data class Upload(
        val localFile: File,
        val remotePath: String,
    ) : StepAction()
}

data class InstallStep(
    val id: String,
    val title: String,
    val command: String,
    val writesToCar: Boolean,
    val action: StepAction,
    val expectDisconnect: Boolean = false,
    val check: (ExecResult) -> StepCheckOutcome = { res ->
        if (res.exitCode == 0) {
            StepCheckOutcome.Ok("exit 0")
        } else {
            StepCheckOutcome.Failed("exit code ${res.exitCode}")
        }
    },
)

data class StepUiState(
    val id: String,
    val title: String,
    val command: String,
    val writesToCar: Boolean,
    val status: StepStatus = StepStatus.PENDING,
    val summary: String = "",
    val output: String = "",
)
