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

    /**
     * "offset|text" rows for the entries of one discovered table, used to translate a whole
     * message table up front instead of reacting to reads one at a time.
     */
    external fun tableEntryTexts(tableIndex: Int, maxEntries: Int): String

    /**
     * "tableIndex|faultCount" rows for the tables the game has actually read since arming, or
     * "none". Used to limit substitutions to the live dialogue table.
     */
    external fun hitTableIndices(): String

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

    /**
     * Writes UTF-8 [text] into guest MEM2 at [mem2Offset], padding with NUL up to
     * [maxBytes]. The game then draws it with its own font, so no position math is needed.
     */
    external fun writeGuestText(mem2Offset: Int, text: String, maxBytes: Int): String

    /**
     * Registers [text] as the substitution for the guest bytes at [mem2Offset]. Nothing is
     * written yet: it goes in at the moment the read watch faults, so the copy the game is
     * performing picks up the translation instead of the original. [maxBytes] must not exceed
     * the room the original string occupies.
     */
    external fun stageReplacement(mem2Offset: Int, text: String, maxBytes: Int): String

    /** "staged=N faults=N" followed by per-entry rows showing how often each was written. */
    external fun replacementReport(): String

    external fun clearReplacements()
}