package io.github.oguzkarcan.entrynav2installer.ssh

data class TerminalSpan(
    val text: String,
    val fgCode: Int? = null,
    val bold: Boolean = false,
)

private data class StyledChar(
    val ch: Char,
    val fgCode: Int?,
    val bold: Boolean,
)

/**
 * Lightweight ANSI terminal scrollback buffer for the SSH tab (§6.3):
 * handles SGR foreground colors & bold/reset, `\r`, `\b`, clear-screen (`ESC[2J`),
 * erase-to-EOL (`ESC[K`), and strips unsupported CSI/OSC escape sequences cleanly,
 * including sequences split across TCP reads.
 */
class AnsiTerminalBuffer(
    private val maxLines: Int = 2_000,
) {
    private val completedLines = ArrayDeque<List<TerminalSpan>>()
    private val currentLine = mutableListOf<StyledChar>()
    private var cursorCol = 0

    private var currentFg: Int? = null
    private var currentBold = false

    private enum class ParseState {
        NORMAL,
        ESC,
        CSI,
        OSC,
        OSC_ESC,
    }

    private var state = ParseState.NORMAL
    private val escapeBuf = StringBuilder()

    @Synchronized
    fun feed(text: String) {
        for (ch in text) {
            when (state) {
                ParseState.NORMAL -> handleNormal(ch)
                ParseState.ESC -> handleEsc(ch)
                ParseState.CSI -> handleCsi(ch)
                ParseState.OSC -> handleOsc(ch)
                ParseState.OSC_ESC -> handleOscEsc(ch)
            }
        }
    }

    @Synchronized
    fun clear() {
        completedLines.clear()
        currentLine.clear()
        cursorCol = 0
        state = ParseState.NORMAL
        escapeBuf.clear()
    }

    @Synchronized
    fun snapshotLines(): List<List<TerminalSpan>> {
        val result = ArrayList<List<TerminalSpan>>(completedLines.size + 1)
        result.addAll(completedLines)
        result.add(coalesce(currentLine))
        return result
    }

    @Synchronized
    fun plainText(): String {
        val sb = StringBuilder()
        completedLines.forEach { spans ->
            spans.forEach { sb.append(it.text) }
            sb.append('\n')
        }
        currentLine.forEach { sb.append(it.ch) }
        return sb.toString()
    }

    private fun handleNormal(ch: Char) {
        when (ch) {
            '\u001b' -> {
                state = ParseState.ESC
                escapeBuf.clear()
            }

            '\r' -> {
                cursorCol = 0
            }

            '\n' -> {
                completedLines.addLast(coalesce(currentLine))
                while (completedLines.size > maxLines) {
                    completedLines.removeFirst()
                }
                currentLine.clear()
                cursorCol = 0
            }

            '\b' -> {
                if (cursorCol > 0) {
                    cursorCol -= 1
                }
            }

            '\u0007' -> Unit // BEL ignored

            '\t' -> {
                val spaces = 8 - (cursorCol % 8)
                repeat(spaces) { putChar(' ') }
            }

            else -> {
                if (ch.code >= 0x20 || ch.code >= 0x80) {
                    putChar(ch)
                }
            }
        }
    }

    private fun putChar(ch: Char) {
        val styled = StyledChar(ch, currentFg, currentBold)
        if (cursorCol < currentLine.size) {
            currentLine[cursorCol] = styled
        } else {
            while (currentLine.size < cursorCol) {
                currentLine.add(StyledChar(' ', null, false))
            }
            currentLine.add(styled)
        }
        cursorCol += 1
    }

    private fun handleEsc(ch: Char) {
        when (ch) {
            '[' -> {
                state = ParseState.CSI
                escapeBuf.clear()
            }

            ']' -> {
                state = ParseState.OSC
                escapeBuf.clear()
            }

            'c' -> {
                // Full terminal reset (RIS)
                clear()
                currentFg = null
                currentBold = false
                state = ParseState.NORMAL
            }

            else -> {
                // Single-character escape (e.g. ESC =, ESC >, ESC M): strip
                state = ParseState.NORMAL
            }
        }
    }

    private fun handleCsi(ch: Char) {
        if (ch.code in 0x40..0x7E) {
            dispatchCsi(escapeBuf.toString(), ch)
            escapeBuf.clear()
            state = ParseState.NORMAL
        } else if (escapeBuf.length < 64) {
            escapeBuf.append(ch)
        } else {
            escapeBuf.clear()
            state = ParseState.NORMAL
        }
    }

    private fun handleOsc(ch: Char) {
        when (ch) {
            '\u0007' -> {
                escapeBuf.clear()
                state = ParseState.NORMAL
            }

            '\u001b' -> {
                state = ParseState.OSC_ESC
            }

            else -> {
                if (escapeBuf.length > 256) {
                    escapeBuf.clear()
                    state = ParseState.NORMAL
                } else {
                    escapeBuf.append(ch)
                }
            }
        }
    }

    private fun handleOscEsc(ch: Char) {
        if (ch == '\\') {
            escapeBuf.clear()
            state = ParseState.NORMAL
        } else {
            state = ParseState.NORMAL
        }
    }

    private fun dispatchCsi(params: String, finalChar: Char) {
        when (finalChar) {
            'm' -> applySgr(params)
            'J' -> {
                val mode = params.trim().toIntOrNull() ?: 0
                if (mode == 2 || mode == 3) {
                    completedLines.clear()
                    currentLine.clear()
                    cursorCol = 0
                }
            }

            'K' -> {
                val mode = params.trim().toIntOrNull() ?: 0
                if (mode == 0 && cursorCol < currentLine.size) {
                    while (currentLine.size > cursorCol) {
                        currentLine.removeAt(currentLine.lastIndex)
                    }
                } else if (mode == 2) {
                    currentLine.clear()
                    cursorCol = 0
                }
            }

            else -> Unit // Strip other cursor/mode escapes cleanly
        }
    }

    private fun applySgr(params: String) {
        if (params.isEmpty()) {
            currentFg = null
            currentBold = false
            return
        }
        params.split(';').forEach { raw ->
            val code = raw.trim().toIntOrNull() ?: 0
            when (code) {
                0 -> {
                    currentFg = null
                    currentBold = false
                }
                1 -> currentBold = true
                22 -> currentBold = false
                39 -> currentFg = null
                in 30..37, in 90..97 -> currentFg = code
                else -> Unit
            }
        }
    }

    private fun coalesce(chars: List<StyledChar>): List<TerminalSpan> {
        if (chars.isEmpty()) return emptyList()
        val spans = mutableListOf<TerminalSpan>()
        val sb = StringBuilder()
        var fg = chars[0].fgCode
        var bold = chars[0].bold

        for (c in chars) {
            if (c.fgCode == fg && c.bold == bold) {
                sb.append(c.ch)
            } else {
                spans.add(TerminalSpan(sb.toString(), fg, bold))
                sb.clear()
                sb.append(c.ch)
                fg = c.fgCode
                bold = c.bold
            }
        }
        if (sb.isNotEmpty()) {
            spans.add(TerminalSpan(sb.toString(), fg, bold))
        }
        return spans
    }
}
