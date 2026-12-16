package dev.andwellu.emulator.common.android.storage

import android.content.Context
import android.net.Uri
import android.os.Environment
import android.provider.DocumentsContract
import androidx.documentfile.provider.DocumentFile
import dev.andwellu.emulator.nativeinterface.NativeGameTitles.Game
import java.io.File
import java.nio.charset.Charset
import java.util.UUID
import java.util.zip.ZipFile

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

        // Fast path: game.path normally points into Download/AndWellU/<Game>/<TitleDir>.
        // The title directory may have a descriptive name like "PIKMIN 3 JPN [000500001012BC00]".
        val gamePath = try {
            File(game.path).canonicalFile
        } catch (_: Exception) {
            File(game.path).absoluteFile
        }
        var cursor: File? = if (gamePath.isDirectory) gamePath else gamePath.parentFile
        while (cursor != null) {
            if (cursor.parentFile?.canonicalFile == root && cursor.isDirectory) {
                if (containsTitleId(cursor, targetId)) {
                    return cursor
                }
                break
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
            if (containsTitleId(gameDir, targetId)) {
                return gameDir
            }
        }
        return null
    }

    private fun containsTitleId(rootDir: File, targetId: String): Boolean {
        fun visit(dir: File, depth: Int): Boolean {
            if (depth > 4 || !dir.isDirectory || dir.name.startsWith(".")) {
                return false
            }
            if (isTitleDirectory(dir)) {
                return TitleDirectoryUtils.extractTitleId(dir)
                    ?.equals(targetId, ignoreCase = true) == true
            }
            val children = dir.listFiles()
                ?.filter { it.isDirectory && !it.name.startsWith(".") }
                ?: return false
            return children.any { visit(it, depth + 1) }
        }
        return visit(rootDir, 0)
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
            } else {
                val targetDir = findExistingTitleDirectory(gameDir, expectedUpdateId)
                    ?: File(gameDir, expectedUpdateId)
                if (!replaceDirectory(newDir, targetDir)) {
                    newDir.deleteRecursively()
                    PackageImportResult(PackageImportStatus.FAILED)
                } else {
                    PackageImportResult(
                        PackageImportStatus.SUCCESS,
                        listOf(expectedUpdateId),
                    )
                }
            }
        } catch (_: Exception) {
            newDir.deleteRecursively()
            PackageImportResult(PackageImportStatus.FAILED)
        }
    }

    private fun findExistingTitleDirectory(gameDir: File, titleId: String): File? {
        val children = gameDir.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith(".") }
            ?: return null
        return children.firstOrNull {
            isTitleDirectory(it) &&
                TitleDirectoryUtils.extractTitleId(it)?.equals(titleId, ignoreCase = true) == true
        }
    }

    private fun findUpdatePayload(
        stageRoot: File,
        expectedUpdateId: String,
    ): UpdatePayload? {
        val titleDirs = mutableListOf<File>()

        fun visit(dir: File, depth: Int) {
            if (depth > 4 || !dir.isDirectory || dir.name.startsWith(".")) {
                return
            }
            if (isTitleContent(dir) && !isPackDirectory(dir)) {
                titleDirs.add(dir)
                return
            }
            if (depth < 4) {
                dir.listFiles()
                    ?.filter { it.isDirectory && !it.name.startsWith(".") }
                    ?.forEach { child -> visit(child, depth + 1) }
            }
        }

        if (isTitleContent(stageRoot) && !isPackDirectory(stageRoot)) {
            titleDirs.add(stageRoot)
        } else {
            stageRoot.listFiles()
                ?.filter { it.isDirectory && !it.name.startsWith(".") }
                ?.forEach { visit(it, 1) }
        }

        val exact = titleDirs.firstOrNull {
            TitleDirectoryUtils.extractTitleId(it)?.equals(expectedUpdateId, ignoreCase = true) == true
        }
        if (exact != null) {
            return UpdatePayload(exact, expectedUpdateId)
        }

        // Legacy NUS updates may only carry title.tmd without metadata.
        val unknown = titleDirs.filter { TitleDirectoryUtils.extractTitleId(it) == null }
        if (titleDirs.size == 1 && unknown.size == 1) {
            return UpdatePayload(unknown.first(), expectedUpdateId)
        }
        return null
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
        return TitleDirectoryUtils.isTitleDirectory(dir)
    }

    private fun isTitleContent(dir: File): Boolean {
        return TitleDirectoryUtils.isTitleContent(dir)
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
        if (childDirs.any { isTitleDirectory(it) }) {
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
        val tempFile = try {
            File.createTempFile("andwellu_import_", ".zip", context.cacheDir)
        } catch (_: Exception) {
            return false
        }
        return try {
            val input = context.contentResolver.openInputStream(zipUri) ?: return false
            input.use { inp ->
                tempFile.outputStream().use { out ->
                    inp.copyTo(out)
                }
            }

            // Many Chinese repack zips use legacy GBK names without the UTF-8 flag.
            // ZipFile with GB18030 decodes those correctly and leaves ASCII/UTF-8-flagged
            // entries usable as well.
            val legacyCharset = try {
                Charset.forName("GB18030")
            } catch (_: Exception) {
                Charsets.UTF_8
            }
            val canonicalRoot = destRoot.canonicalFile
            val zip = try {
                ZipFile(tempFile, legacyCharset)
            } catch (_: Exception) {
                ZipFile(tempFile)
            }
            zip.use { zf ->
                val entries = zf.entries()
                var entryCount = 0
                while (entries.hasMoreElements()) {
                    val entry = entries.nextElement()
                    entryCount++
                    val normalized = entry.name.replace('\\', '/').trimStart('/')
                    if (normalized.isEmpty() ||
                        normalized.startsWith("__MACOSX/") ||
                        normalized.endsWith(".DS_Store")
                    ) {
                        continue
                    }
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
                        zf.getInputStream(entry).use { inp ->
                            outFile.outputStream().use { out ->
                                inp.copyTo(out)
                            }
                        }
                    }
                }
                if (entryCount == 0) {
                    return false
                }
            }
            true
        } catch (_: Exception) {
            false
        } finally {
            tempFile.delete()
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