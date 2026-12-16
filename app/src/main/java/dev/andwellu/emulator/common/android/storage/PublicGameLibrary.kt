package dev.andwellu.emulator.common.android.storage

import android.content.Context
import java.io.File

data class PublicGameImportResult(
    val gameFolders: Int,
    val titleIds: Int,
    val graphicPacks: Int,
    val generatedRules: Int,
)

/**
 * Scans the public game library: Download/AndWellU/<GameName>/
 * Each game folder may contain base/update title folders and a patch folder
 * (content/code/aoc + optional rules.txt). If a patch folder has no rules.txt,
 * a rules.txt targeting the sibling title IDs is generated automatically.
 */
object PublicGameLibrary {
    private val titleIdRegex = Regex("^[0-9A-Fa-f]{16}$")

    fun prepare(context: Context): PublicGameImportResult {
        val root = DefaultGamesDirectory.get(context)
        if (!root.isDirectory) {
            return PublicGameImportResult(0, 0, 0, 0)
        }

        var gameFolders = 0
        var titleIdsCount = 0
        var graphicPacks = 0
        var generatedRules = 0

        val gameDirs = root.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith(".") }
            ?: return PublicGameImportResult(0, 0, 0, 0)

        for (gameDir in gameDirs) {
            val titleIds = mutableListOf<String>()
            val patchDirs = mutableListOf<File>()
            val existingPacks = mutableListOf<File>()

            val children = gameDir.listFiles()
                ?.filter { it.isDirectory && !it.name.startsWith(".") }
                ?: emptyList()
            for (child in children) {
                scanChild(child, 0, titleIds, patchDirs, existingPacks)
            }

            if (titleIds.isEmpty() && patchDirs.isEmpty() && existingPacks.isEmpty()) {
                continue
            }

            gameFolders++
            titleIdsCount += titleIds.distinct().size
            graphicPacks += existingPacks.size

            val distinctTitleIds = titleIds.distinct().sorted()
            if (distinctTitleIds.isEmpty()) {
                continue
            }

            for (patchDir in patchDirs) {
                val rulesFile = File(patchDir, "rules.txt")
                if (rulesFile.exists()) {
                    continue
                }
                try {
                    val relativePatchPath = patchDir.relativeTo(gameDir).invariantSeparatorsPath
                    val virtualPath = "${gameDir.name}/$relativePatchPath"
                    val packName = "${gameDir.name} 汉化补丁"
                        .replace("\r", " ")
                        .replace("\n", " ")
                    rulesFile.writeText(
                        buildString {
                            appendLine("[Definition]")
                            appendLine("titleIds = ${distinctTitleIds.joinToString(", ")}")
                            appendLine("name = $packName")
                            appendLine("path = $virtualPath")
                            appendLine("version = 6")
                            appendLine("default = true")
                        },
                        Charsets.UTF_8,
                    )
                    generatedRules++
                    graphicPacks++
                } catch (_: Exception) {
                    // Ignore unwritable patch folders; native loading will simply skip them.
                }
            }
        }

        return PublicGameImportResult(
            gameFolders = gameFolders,
            titleIds = titleIdsCount,
            graphicPacks = graphicPacks,
            generatedRules = generatedRules,
        )
    }

    private fun scanChild(
        dir: File,
        depth: Int,
        titleIds: MutableList<String>,
        patchDirs: MutableList<File>,
        existingPacks: MutableList<File>,
    ) {
        if (depth > 4 || dir.name.startsWith(".")) {
            return
        }

        if (isGraphicPackDir(dir)) {
            existingPacks.add(dir)
            return
        }

        if (isTitleDirectory(dir)) {
            titleIds.add(dir.name.uppercase())
            return
        }

        if (isPatchRoot(dir)) {
            patchDirs.add(dir)
            return
        }

        val children = dir.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith(".") }
            ?: return
        for (child in children) {
            scanChild(child, depth + 1, titleIds, patchDirs, existingPacks)
        }
    }

    private fun isTitleDirectory(dir: File): Boolean {
        if (!titleIdRegex.matches(dir.name)) {
            return false
        }
        if (File(dir, "title.tmd").isFile) {
            return true
        }
        return File(dir, "code").isDirectory &&
            File(dir, "content").isDirectory &&
            File(dir, "meta").isDirectory
    }

    private fun isGraphicPackDir(dir: File): Boolean {
        return File(dir, "rules.txt").isFile
    }

    private fun isPatchRoot(dir: File): Boolean {
        val hasContent = File(dir, "content").isDirectory
        val hasCode = File(dir, "code").isDirectory
        val hasAoc = File(dir, "aoc").isDirectory
        if (!hasContent && !hasCode && !hasAoc) {
            return false
        }
        if (File(dir, "meta").isDirectory || File(dir, "title.tmd").isFile) {
            return false
        }
        val children = dir.listFiles()?.filter { it.isDirectory } ?: emptyList()
        if (children.any { isTitleDirectory(it) }) {
            return false
        }
        return true
    }
}