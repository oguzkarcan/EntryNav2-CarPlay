package io.github.oguzkarcan.entrynav2installer.install

import io.github.oguzkarcan.entrynav2installer.ssh.ExecResult
import io.github.oguzkarcan.entrynav2installer.ssh.InteractiveShell
import io.github.oguzkarcan.entrynav2installer.ssh.RemoteExecutor
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.IOException

class FakeRemoteExecutor(
    private val execHandler: (String) -> ExecResult = { ExecResult(0, "", "") },
    private val uploadSizeOverride: Long? = null,
    private val throwOnCommand: String? = null,
) : RemoteExecutor {
    val executedCommands = mutableListOf<String>()
    val uploadedFiles = mutableListOf<Pair<String, String>>()

    override suspend fun exec(command: String, onLine: (String) -> Unit): ExecResult {
        executedCommands.add(command)
        if (throwOnCommand != null && command == throwOnCommand) {
            throw IOException("Connection reset by peer")
        }
        val res = execHandler(command)
        res.stdout.lineSequence().filter { it.isNotEmpty() }.forEach(onLine)
        res.stderr.lineSequence().filter { it.isNotEmpty() }.forEach(onLine)
        return res
    }

    override suspend fun upload(
        localFile: File,
        remotePath: String,
        onProgress: (Long, Long) -> Unit,
    ): Long {
        uploadedFiles.add(localFile.name to remotePath)
        val size = uploadSizeOverride ?: localFile.length()
        onProgress(size, localFile.length())
        return size
    }

    override suspend fun download(remotePath: String, localFile: File): Boolean = false

    override suspend fun openShell(term: String, cols: Int, rows: Int): InteractiveShell {
        throw UnsupportedOperationException("Not used in StepRunnerTest")
    }
}

class StepRunnerTest {
    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun failedStepStopsRemainingSteps() = runTest {
        val fake = FakeRemoteExecutor(execHandler = { cmd ->
            if (cmd == "step2") ExecResult(1, "", "boom") else ExecResult(0, "ok\n", "")
        })
        val steps = listOf(
            InstallStep("S1", "First", "step1", writesToCar = false, action = StepAction.Exec("step1")),
            InstallStep("S2", "Second", "step2", writesToCar = false, action = StepAction.Exec("step2")),
            InstallStep("S3", "Third", "step3", writesToCar = false, action = StepAction.Exec("step3")),
        )

        val summary = StepRunner(fake).run(steps)
        assertFalse(summary.allSucceeded)
        assertEquals("S2", summary.failedStepId)
        assertEquals(listOf("step1", "step2"), fake.executedCommands)
        assertEquals(StepStatus.OK, summary.stepStates[0].status)
        assertEquals(StepStatus.FAILED, summary.stepStates[1].status)
        assertEquals(StepStatus.PENDING, summary.stepStates[2].status)
    }

    @Test
    fun writeStepRequiresConfirmationAndStopsIfDeclined() = runTest {
        val fake = FakeRemoteExecutor()
        val steps = listOf(
            InstallStep("W1", "Write flash", "install", writesToCar = true, action = StepAction.Exec("install")),
        )

        val declined = StepRunner(fake).run(steps, confirmWriteStep = { false })
        assertFalse(declined.allSucceeded)
        assertTrue(fake.executedCommands.isEmpty())

        val accepted = StepRunner(fake).run(steps, confirmWriteStep = { true })
        assertTrue(accepted.allSucceeded)
        assertEquals(listOf("install"), fake.executedCommands)
    }

    @Test
    fun fallbackCommandRunsWhenPrimaryExitsNonZero() = runTest {
        val fake = FakeRemoteExecutor(execHandler = { cmd ->
            if (cmd == "tar -xzf foo") ExecResult(1, "", "tar: invalid option -z")
            else ExecResult(0, "unpacked\n", "")
        })
        val steps = listOf(
            InstallStep(
                id = "C2",
                title = "Unpack",
                command = "tar -xzf foo",
                writesToCar = false,
                action = StepAction.Exec(command = "tar -xzf foo", fallbackCommand = "gzip -dc foo | tar -xf -"),
            ),
        )

        val summary = StepRunner(fake).run(steps)
        assertTrue(summary.allSucceeded)
        assertEquals(listOf("tar -xzf foo", "gzip -dc foo | tar -xf -"), fake.executedCommands)
    }

    @Test
    fun uploadChecksExactSizeMatch() = runTest {
        val local = File(tempFolder.root, "archive.tar.gz").apply { writeBytes(ByteArray(1234)) }
        val step = InstallStep(
            id = "C1",
            title = "Upload",
            command = "upload",
            writesToCar = false,
            action = StepAction.Upload(local, "/tmp/entrynav2-carplay.tar.gz"),
        )

        val mismatch = StepRunner(FakeRemoteExecutor(uploadSizeOverride = 1000)).run(listOf(step))
        assertFalse(mismatch.allSucceeded)

        val match = StepRunner(FakeRemoteExecutor()).run(listOf(step))
        assertTrue(match.allSucceeded)
    }

    @Test
    fun rebootStepTreatsConnectionDropAsExpected() = runTest {
        val fake = FakeRemoteExecutor(throwOnCommand = "systemctl reboot")
        val step = InstallStep(
            id = "C6",
            title = "Reboot",
            command = "systemctl reboot",
            writesToCar = true,
            expectDisconnect = true,
            action = StepAction.Exec("systemctl reboot"),
        )

        val summary = StepRunner(fake).run(listOf(step), confirmWriteStep = { true })
        assertTrue(summary.allSucceeded)
        assertEquals(StepStatus.OK, summary.stepStates[0].status)
    }
}
