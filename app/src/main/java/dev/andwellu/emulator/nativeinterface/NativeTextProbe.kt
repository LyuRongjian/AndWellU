package dev.andwellu.emulator.nativeinterface

object NativeTextProbe {
    /**
     * Walks guest MEM2 looking for NUL terminated Japanese text runs (UTF-8 or Shift-JIS).
     * Returns a header line followed by "offset|byteLength|jpChars|kanaChars|encoding|text"
     * rows. Pass a non-positive [maxSamples] to dump every run it finds. Diagnostic only.
     */
    external fun scanGuestText(maxSamples: Int): String

    /**
     * Raw byte search across guest MEM2. Returns "hits=N len=N" followed by
     * "offset|beforeStart|beforeHex|matchHex|afterHex" rows, used to find out in which
     * form a string that is on screen actually lives in memory.
     */
    external fun searchGuestText(needle: String): String

    /**
     * Guards one 4KB page of MEM2 against reads. The first load that touches it traps and
     * is recorded with its exact address, which is how a pointer table lookup (and thus
     * the string the game is about to draw) can be observed instead of guessed.
     */
    external fun armReadWatch(mem2Offset: Int, length: Int): String

    external fun disarmReadWatch(): String

    external fun readWatchLog(): String

    /**
     * Scans MEM2 for runs of big-endian pointers whose targets decode as Japanese text,
     * i.e. candidate message tables, without knowing anything about the specific game.
     */
    external fun discoverTextTables(scanLength: Int): String

    /** Arms the read watch on one discovered table so hits resolve to index + string. */
    external fun armTableWatch(tableIndex: Int): String

    /** Arms several discovered tables at once (up to the native range budget). */
    external fun armAllTableWatch(tableLimit: Int): String

    /** Newest line resolved by the armed watch, or "" when nothing new was read. */
    external fun latestWatchText(): String

    /**
     * Renderside probe: newest small-drawcall records (texture size/format, viewport, screen
     * rect of the position attribute). Draining clears the buffer. Diagnostic only.
     */
    external fun drawProbeLog(): String

    external fun setDrawProbeEnabled(enabled: Boolean)
}