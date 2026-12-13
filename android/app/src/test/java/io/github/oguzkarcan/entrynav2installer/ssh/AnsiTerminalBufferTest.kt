package io.github.oguzkarcan.entrynav2installer.ssh

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class AnsiTerminalBufferTest {
    @Test
    fun handlesSgrColorsBoldAndReset() {
        val buf = AnsiTerminalBuffer()
        buf.feed("\u001b[1;32mOK\u001b[0m plain")

        val lines = buf.snapshotLines()
        assertEquals(1, lines.size)
        assertEquals(2, lines[0].size)
        assertEquals(TerminalSpan("OK", fgCode = 32, bold = true), lines[0][0])
        assertEquals(TerminalSpan(" plain", fgCode = null, bold = false), lines[0][1])
    }

    @Test
    fun handlesCarriageReturnAndBackspaceOverwrite() {
        val buf = AnsiTerminalBuffer()
        buf.feed("10%\r50%\r100%")
        assertEquals("100%", buf.plainText())

        val buf2 = AnsiTerminalBuffer()
        buf2.feed("abx\bc")
        assertEquals("abc", buf2.plainText())
    }

    @Test
    fun handlesClearScreenAndStripsUnsupportedEscapes() {
        val buf = AnsiTerminalBuffer()
        buf.feed("old line\n\u001b[2Jfresh\u001b]0;root@hu\u0007!")
        assertEquals("fresh!", buf.plainText())
    }

    @Test
    fun handlesEscapeSequenceSplitAcrossChunks() {
        val buf = AnsiTerminalBuffer()
        buf.feed("hi \u001b[")
        buf.feed("31mred\u001b[0m")

        val spans = buf.snapshotLines()[0]
        assertTrue(spans.any { it.text == "red" && it.fgCode == 31 })
        assertEquals("hi red", buf.plainText())
    }
}
