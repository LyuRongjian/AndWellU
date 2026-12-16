package dev.andwellu.emulator.common.android.storage

import java.io.File

/**
 * Shared helpers for identifying Wii U title directories inside Download/AndWellU.
 * Directory names are not guaranteed to be the bare 16-char title id (repacks often
 * use names like "PIKMIN 3 JPN [000500001012BC00]"), so the authoritative id comes
 * from code/app.xml or meta/meta.xml when present.
 */
internal object TitleDirectoryUtils {
    private val titleIdRegex = Regex("^[0-9A-Fa-f]{16}$")
    private val bracketTitleIdRegex = Regex("\\[([0-9A-Fa-f]{16})]")
    private val xmlTitleIdRegex = Regex(
        "<title_id[^>]*>\\s*([0-9A-Fa-f]{16})\\s*</title_id>",
        RegexOption.IGNORE_CASE,
    )

    fun extractTitleId(dir: File): String? {
        if (!dir.isDirectory) {
            return null
        }
        for (xmlFile in listOf(File(dir, "code/app.xml"), File(dir, "meta/meta.xml"))) {
            val text = readSmallText(xmlFile) ?: continue
            xmlTitleIdRegex.find(text)?.groupValues?.getOrNull(1)?.let {
                return it.uppercase()
            }
        }
        if (titleIdRegex.matches(dir.name)) {
            return dir.name.uppercase()
        }
        bracketTitleIdRegex.find(dir.name)?.groupValues?.getOrNull(1)?.let {
            return it.uppercase()
        }
        return null
    }

    fun isTitleContent(dir: File): Boolean {
        if (!dir.isDirectory) {
            return false
        }
        if (File(dir, "title.tmd").isFile) {
            return true
        }
        return File(dir, "code").isDirectory &&
            File(dir, "content").isDirectory &&
            File(dir, "meta").isDirectory
    }

    fun isTitleDirectory(dir: File): Boolean {
        return isTitleContent(dir) && extractTitleId(dir) != null
    }

    private fun readSmallText(file: File): String? {
        if (!file.isFile) {
            return null
        }
        return try {
            file.inputStream().bufferedReader(Charsets.UTF_8).use { reader ->
                val buffer = CharArray(8192)
                val count = reader.read(buffer)
                if (count <= 0) "" else String(buffer, 0, count)
            }
        } catch (_: Exception) {
            null
        }
    }
}