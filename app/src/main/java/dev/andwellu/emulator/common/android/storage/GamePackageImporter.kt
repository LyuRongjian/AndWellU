package dev.andwellu.emulator.common.android.storage

import android.content.Context
import android.net.Uri
import android.os.Environment
import android.provider.DocumentsContract
import androidx.documentfile.provider.DocumentFile
import dev.andwellu.emulator.nativeinterface.NativeGameTitles.Game
import java.io.BufferedInputStream
import java.io.File
import java.util.UUID
import java.util.zip.ZipInputStream

enum class PackageKind {
    UPDATE,
    RESOURCE,
}

enum class PackageImportStatus {
    SUCCESS,
    NO_STORAGE_PERMISSION,
    GAME_DIRECTORY_NOT_FOUND,
    INVALID_UPDATE_PACKAGE,
    NO_RESOURCE_PACK_FOUND,
    INVALID_SELECTION,
    FAILED,
}

data class PackageImportResult(
    val status: PackageImportStatus,
    val importedNames: List<String> = emptyList(),
)

/**
 * Manually imports an update package or a resource pack (language pack / graphic pack)
 * into Download/AndWellU/<GameFolder>/.
 */
object GamePackageImporter {
    private val titleIdRegex = Regex("^[0-9A-Fa-f]{16}$")

    fun importFromTree(
        context: Context,
        game: Game,
        kind: PackageKind,
        treeUri: Uri,
    ): PackageImportResult {
        if (!DefaultGamesDirectory.canAccessSharedStorage(context)) {
            return PackageImportResult(PackageImportStatus.NO_STORAGE_PERMISSION)
        }
        val gameDir = findGameDirectory(context, game)
            ?: return PackageImportResult(PackageImportStatus.GAME_DIRECTORY_NOT_FOUND)

        val sourceFile = treeUriToFile(treeUri)
        if (sourceFile != null && isSameOrAncestor(sourceFile, gameDir)) {
            return PackageImportResult(PackageImportStatus.INVALID_SELECTION)
        }

        val tree = DocumentFile.fromTreeUri(context, treeUri)
            ?: return PackageImportResult(PackageImportStatus.FAILED)

        if (kind == PackageKind.UPDATE && sourceFile != null) {
            val expectedUpdateId = updateTitleIdFor(game.titleId)
            val existingUpdateDir = File(gameDir, expectedUpdateId)
            if (sourceFile.canonicalPath == existingUpdateDir.canonicalPath) {
                return PackageImportResult(
                    PackageImportStatus.SUCCESS,
                    listOf(expectedUpdateId),
                )
            }
        }

        val stageRoot = createStageDirectory(gameDir)
            ?: return PackageImportResult(PackageImportStatus.FAILED)

        return try {
            val wrapperName = sanitizeFolderName(tree.name ?: "import")
            val wrapper = File(stageRoot, wrapperName)
            if (!wrapper.mkdirs() || !copyDocumentTree(context, tree, wrapper)) {
                PackageImportResult(PackageImportStatus.FAILED)
            } else {
                finishStaging(
                    gameDir = gameDir,
                    kind = kind,
                    stageRoot = stageRoot,
                    gameTitleId = game.titleId,
                    fallbackName = wrapperName,
                )
            }
        } catch (_: Exception) {
            PackageImportResult(PackageImportStatus.FAILED)
        } finally {
            stageRoot.deleteRecursively()
        }
    }

    fun importFromZip(
        context: Context,
        game: Game,
        kind: PackageKind,
        zipUri: Uri,
    ): PackageImportResult {
        if (!DefaultGamesDirectory.canAccessSharedStorage(context)) {
            return PackageImportResult(PackageImportStatus.NO_STORAGE_PERMISSION)
        }
        val gameDir = findGameDirectory(context, game)
            ?: return PackageImportResult(PackageImportStatus.GAME_DIRECTORY_NOT_FOUND)

        val displayName = queryDisplayName(context, zipUri)
            ?.removeSuffix(".zip")
            ?.removeSuffix(".ZIP")
            ?.let(::sanitizeFolderName)
            ?.ifBlank { null }
            ?: "package"

        val stageRoot = createStageDirectory(gameDir)
            ?: return PackageImportResult(PackageImportStatus.FAILED)

        return try {
            if (!unzipToDirectory(context, zipUri, stageRoot)) {
                PackageImportResult(PackageImportStatus.FAILED)
            } else {
                finishStaging(
                    gameDir = gameDir,
                    kind = kind,
                    stageRoot = stageRoot,
                    gameTitleId = game.titleId,
                    fallbackName = displayName,
                )
            }
        } catch (_: Exception) {
            PackageImportResult(PackageImportStatus.FAILED)
        } finally {
            stageRoot.deleteRecursively()
        }
    }

    fun findGameDirectory(context: Context, game: Game): File? {
        val root = try {
            DefaultGamesDirectory.get(context).canonicalFile
        } catch (_: Exception) {
            DefaultGamesDirectory.get(context).absoluteFile
        }
        if (!root.isDirectory) {
            return null
        }

        val targetId = "%016X".format(game.titleId)

        // Fast path: game.path normally points to Download/AndWellU/<Game>/<TitleId>.
        val gamePath = try {
            File(game.path).canonicalFile
        } catch (_: Exception) {
            File(game.path).absoluteFile
        }
        var cursor: File? = if (gamePath.isDirectory) gamePath else gamePath.parentFile
        while (cursor != null) {
            if (cursor.name.equals(targetId, ignoreCase = true) && isTitleDirectory(cursor)) {
                val parent = cursor.parentFile
                if (parent != null && parent.parentFile?.canonicalFile == root) {
                    return parent
                }
            }
            if (cursor.canonicalFile == root) {
                break
            }
            cursor = cursor.parentFile
        }

        // Fallback: scan the public game folders for the title id.
        val gameDirs = root.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith(".") }
            ?: return null
        for (gameDir in gameDirs) {
            val stack = ArrayDeque<Pair<File, Int>>()
            stack.add(gameDir to 0)
            while (stack.isNotEmpty()) {
                val (dir, depth) = stack.removeLast()
                if (depth > 4) {
                    continue
                }
                if (dir.name.equals(targetId, ignoreCase = true) && isTitleDirectory(dir)) {
                    return gameDir
                }
                dir.listFiles()
                    ?.filter { it.isDirectory && !it.name.startsWith(".") }
                    ?.forEach { child ->
                        if (!child.name.equals("content", true) &&
                            !child.name.equals("code", true) &&
                            !child.name.equals("meta", true) &&
                            !child.name.equals("aoc", true)
                        ) {
                            stack.add(child to depth + 1)
                        }
                    }
            }
        }
        return null
    }

    private fun finishStaging(
        gameDir: File,
        kind: PackageKind,
        stageRoot: File,
        gameTitleId: Long,
        fallbackName: String,
    ): PackageImportResult {
        return when (kind) {
            PackageKind.UPDATE -> importUpdate(gameDir, gameTitleId, stageRoot)
            PackageKind.RESOURCE -> importResource(gameDir, stageRoot, fallbackName)
        }
    }

    private data class UpdatePayload(
        val dir: File,
        val titleId: String,
    )

    private fun importUpdate(
        gameDir: File,
        gameTitleId: Long,
        stageRoot: File,
    ): PackageImportResult {
        val expectedUpdateId = updateTitleIdFor(gameTitleId)
        val payload = findUpdatePayload(stageRoot, expectedUpdateId)
            ?: return PackageImportResult(PackageImportStatus.INVALID_UPDATE_PACKAGE)

        if (!payload.titleId.equals(expectedUpdateId, ignoreCase = true)) {
            return PackageImportResult(PackageImportStatus.INVALID_UPDATE_PACKAGE)
        }

        val newDir = File(gameDir, ".import_new_${UUID.randomUUID()}")
        return try {
            if (!moveDirectory(payload.dir, newDir)) {
                PackageImportResult(PackageImportStatus.FAILED)
            } else if (!replaceDirectory(newDir, File(gameDir, expectedUpdateId))) {
                newDir.deleteRecursively()
                PackageImportResult(PackageImportStatus.FAILED)
            } else {
                PackageImportResult(
                    PackageImportStatus.SUCCESS,
                    listOf(expectedUpdateId),
                )
            }
        } catch (_: Exception) {
            newDir.deleteRecursively()
            PackageImportResult(PackageImportStatus.FAILED)
        }
    }

    private fun findUpdatePayload(
        stageRoot: File,
        expectedUpdateId: String,
    ): UpdatePayload? {
        val namedTitleDirs = mutableListOf<File>()
        val unnamedTitleDirs = mutableListOf<File>()

        fun visit(dir: File, depth: Int) {
            if (depth > 4 || !dir.isDirectory || dir.name.startsWith(".")) {
                return
            }
            if (titleIdRegex.matches(dir.name) && isTitleContent(dir)) {
                namedTitleDirs.add(dir)
                return
            }
            if (isTitleContent(dir) && !isPackDirectory(dir)) {
                unnamedTitleDirs.add(dir)
                return
            }
            dir.listFiles()
                ?.filter { it.isDirectory && !it.name.startsWith(".") }
                ?.forEach { child ->
                    if (depth < 4) {
                        visit(child, depth + 1)
                    }
                }
        }

        if (isTitleContent(stageRoot) && !isPackDirectory(stageRoot)) {
            if (titleIdRegex.matches(stageRoot.name)) {
                val id = stageRoot.name.uppercase()
                return if (id.equals(expectedUpdateId, ignoreCase = true)) {
                    UpdatePayload(stageRoot, id)
                } else {
                    null
                }
            }
            unnamedTitleDirs.add(stageRoot)
        } else {
            stageRoot.listFiles()
                ?.filter { it.isDirectory && !it.name.startsWith(".") }
                ?.forEach { visit(it, 1) }
        }

        if (namedTitleDirs.isNotEmpty()) {
            val candidate = namedTitleDirs.firstOrNull {
                it.name.equals(expectedUpdateId, ignoreCase = true)
            } ?: namedTitleDirs.firstOrNull {
                it.name.startsWith("0005000E", ignoreCase = true)
            }
            val id = candidate?.name?.uppercase()
            if (candidate != null && id != null &&
                id.startsWith("0005000E", ignoreCase = true) &&
                id.equals(expectedUpdateId, ignoreCase = true)
            ) {
                return UpdatePayload(candidate, id)
            }
            return null
        }

        val unnamed = unnamedTitleDirs.firstOrNull() ?: return null
        return UpdatePayload(unnamed, expectedUpdateId)
    }

    private fun importResource(
        gameDir: File,
        stageRoot: File,
        fallbackName: String,
    ): PackageImportResult {
        val payloads = findResourcePayloads(stageRoot, fallbackName)
        if (payloads.isEmpty()) {
            return PackageImportResult(PackageImportStatus.NO_RESOURCE_PACK_FOUND)
        }

        val importedNames = mutableListOf<String>()
        val usedNames = mutableSetOf<String>()
        for ((payloadDir, preferredName) in payloads) {
            var targetName = sanitizeFolderName(preferredName).ifBlank { "资源包" }
            if (titleIdRegex.matches(targetName)) {
                targetName = "资源包_$targetName"
            }
            var uniqueName = targetName
            var suffix = 2
            while (!usedNames.add(uniqueName)) {
                uniqueName = "${targetName}_${suffix++}"
            }
            targetName = uniqueName

            val newDir = File(gameDir, ".import_new_${UUID.randomUUID()}")
            try {
                if (!moveDirectory(payloadDir, newDir)) {
                    return PackageImportResult(PackageImportStatus.FAILED)
                }
                if (!replaceDirectory(newDir, File(gameDir, targetName))) {
                    newDir.deleteRecursively()
                    return PackageImportResult(PackageImportStatus.FAILED)
                }
                importedNames.add(targetName)
            } catch (_: Exception) {
                newDir.deleteRecursively()
                return PackageImportResult(PackageImportStatus.FAILED)
            }
        }

        return PackageImportResult(PackageImportStatus.SUCCESS, importedNames)
    }

    private fun findResourcePayloads(
        stageRoot: File,
        fallbackName: String,
    ): List<Pair<File, String>> {
        if (isPackDirectory(stageRoot)) {
            return listOf(stageRoot to fallbackName)
        }

        val results = mutableListOf<Pair<File, String>>()
        fun visit(dir: File, depth: Int) {
            if (depth > 4 || !dir.isDirectory || dir.name.startsWith(".")) {
                return
            }
            if (isPackDirectory(dir)) {
                val name = if (titleIdRegex.matches(dir.name)) fallbackName else dir.name
                results.add(dir to name)
                return
            }
            if (depth < 4) {
                dir.listFiles()
                    ?.filter { it.isDirectory && !it.name.startsWith(".") }
                    ?.forEach { visit(it, depth + 1) }
            }
        }

        stageRoot.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith(".") }
            ?.forEach { visit(it, 1) }
        return results
    }

    private fun isTitleDirectory(dir: File): Boolean {
        if (!titleIdRegex.matches(dir.name)) {
            return false
        }
        return isTitleContent(dir)
    }

    private fun isTitleContent(dir: File): Boolean {
        if (File(dir, "title.tmd").isFile) {
            return true
        }
        return File(dir, "code").isDirectory &&
            File(dir, "content").isDirectory &&
            File(dir, "meta").isDirectory
    }

    private fun isPackDirectory(dir: File): Boolean {
        if (!dir.isDirectory) {
            return false
        }
        if (File(dir, "rules.txt").isFile) {
            return true
        }
        val hasContent = File(dir, "content").isDirectory
        val hasCode = File(dir, "code").isDirectory
        val hasAoc = File(dir, "aoc").isDirectory
        if (!hasContent && !hasCode && !hasAoc) {
            return false
        }
        if (File(dir, "meta").isDirectory || File(dir, "title.tmd").isFile) {
            return false
        }
        val childDirs = dir.listFiles()?.filter { it.isDirectory } ?: emptyList()
        if (childDirs.any { titleIdRegex.matches(it.name) && isTitleContent(it) }) {
            return false
        }
        return true
    }

    private fun updateTitleIdFor(gameTitleId: Long): String {
        return "0005000E%08X".format(gameTitleId and 0xFFFFFFFFL)
    }

    private fun createStageDirectory(gameDir: File): File? {
        val stage = File(gameDir, ".import_tmp_${UUID.randomUUID()}")
        return if (stage.mkdirs()) stage else null
    }

    private fun copyDocumentTree(
        context: Context,
        source: DocumentFile,
        dest: File,
    ): Boolean {
        if (!dest.exists() && !dest.mkdirs()) {
            return false
        }
        val children = try {
            source.listFiles()
        } catch (_: Exception) {
            return false
        }
        for (child in children) {
            val rawName = child.name ?: continue
            val safeName = safeChildName(rawName) ?: continue
            val out = File(dest, safeName)
            try {
                if (child.isDirectory) {
                    if (!copyDocumentTree(context, child, out)) {
                        return false
                    }
                } else if (child.isFile) {
                    out.parentFile?.mkdirs()
                    val input = context.contentResolver.openInputStream(child.uri) ?: return false
                    input.use { inp ->
                        out.outputStream().use { output ->
                            inp.copyTo(output)
                        }
                    }
                }
            } catch (_: Exception) {
                return false
            }
        }
        return true
    }

    private fun unzipToDirectory(
        context: Context,
        zipUri: Uri,
        destRoot: File,
    ): Boolean {
        val rawInput = try {
            context.contentResolver.openInputStream(zipUri)
        } catch (_: Exception) {
            null
        } ?: return false

        return try {
            val canonicalRoot = destRoot.canonicalFile
            rawInput.use { stream ->
                ZipInputStream(BufferedInputStream(stream)).use { zip ->
                    var entry = zip.nextEntry
                    var entryCount = 0
                    while (entry != null) {
                        entryCount++
                        val normalized = entry.name.replace('\\', '/').trimStart('/')
                        if (normalized.isNotEmpty() &&
                            !normalized.startsWith("__MACOSX/") &&
                            !normalized.endsWith(".DS_Store")
                        ) {
                            val outFile = File(destRoot, normalized)
                            val canonicalOut = outFile.canonicalFile
                            if (canonicalOut != canonicalRoot &&
                                !canonicalOut.path.startsWith(canonicalRoot.path + File.separator)
                            ) {
                                return false
                            }
                            if (entry.isDirectory) {
                                outFile.mkdirs()
                            } else {
                                outFile.parentFile?.mkdirs()
                                outFile.outputStream().use { output ->
                                    zip.copyTo(output)
                                }
                            }
                        }
                        zip.closeEntry()
                        entry = zip.nextEntry
                    }
                    if (entryCount == 0) {
                        return false
                    }
                }
            }
            true
        } catch (_: Exception) {
            false
        }
    }

    private fun moveDirectory(source: File, dest: File): Boolean {
        if (!source.isDirectory) {
            return false
        }
        if (dest.exists()) {
            dest.deleteRecursively()
        }
        dest.parentFile?.mkdirs()
        if (source.renameTo(dest)) {
            return true
        }
        return try {
            if (!source.copyRecursively(dest, overwrite = true)) {
                dest.deleteRecursively()
                return false
            }
            source.deleteRecursively()
            dest.isDirectory
        } catch (_: Exception) {
            dest.deleteRecursively()
            false
        }
    }

    private fun replaceDirectory(newDir: File, target: File): Boolean {
        val backup = File(target.parentFile, ".import_old_${UUID.randomUUID()}")
        val hadTarget = target.exists()
        if (hadTarget && !target.renameTo(backup)) {
            return false
        }
        if (newDir.renameTo(target)) {
            if (hadTarget) {
                backup.deleteRecursively()
            }
            return true
        }
        if (hadTarget && backup.exists()) {
            backup.renameTo(target)
        }
        return false
    }

    private fun treeUriToFile(uri: Uri): File? {
        return try {
            val docId = DocumentsContract.getTreeDocumentId(uri)
            val separator = docId.indexOf(':')
            if (separator <= 0) {
                return null
            }
            val volume = docId.substring(0, separator)
            val relative = docId.substring(separator + 1)
            val base = when {
                volume.equals("primary", ignoreCase = true) -> Environment.getExternalStorageDirectory()
                volume.equals("home", ignoreCase = true) -> Environment.getExternalStorageDirectory()
                else -> File("/storage/$volume")
            }
            if (relative.isBlank()) base else File(base, relative)
        } catch (_: Exception) {
            null
        }
    }

    private fun isSameOrAncestor(source: File, target: File): Boolean {
        return try {
            val sourcePath = source.canonicalPath
            val targetPath = target.canonicalPath
            targetPath == sourcePath || targetPath.startsWith(sourcePath + File.separator)
        } catch (_: Exception) {
            false
        }
    }

    private fun queryDisplayName(context: Context, uri: Uri): String? {
        return try {
            val cursor = context.contentResolver.query(
                uri,
                arrayOf(DocumentsContract.Document.COLUMN_DISPLAY_NAME),
                null,
                null,
                null,
            )
            cursor?.use {
                if (it.moveToFirst()) it.getString(0) else null
            }
        } catch (_: Exception) {
            null
        } ?: try {
            DocumentFile.fromSingleUri(context, uri)?.name
        } catch (_: Exception) {
            null
        }
    }

    private fun sanitizeFolderName(raw: String): String {
        return raw.trim()
            .replace(Regex("[\\\\/:*?\"<>|\\u0000-\\u001F]"), "_")
            .trim('.', ' ')
            .take(80)
    }

    private fun safeChildName(raw: String): String? {
        if (raw.isEmpty() || raw == "." || raw == "..") {
            return null
        }
        if (raw.contains('/') || raw.contains('\u0000')) {
            return raw.replace('/', '_').replace("\u0000", "")
                .takeIf { it.isNotEmpty() && it != "." && it != ".." }
        }
        return raw
    }
}