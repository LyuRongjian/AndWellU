package dev.andwellu.emulator.common.android.storage

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.Environment
import androidx.core.content.ContextCompat
import dev.andwellu.emulator.nativeinterface.NativeSettings
import java.io.File

/**
 * Public game library folder shared with other apps and PC file transfers.
 * Default location: [shared storage]/Download/AndWellU
 */
object DefaultGamesDirectory {
    private const val FOLDER_NAME = "AndWellU"

    fun get(context: Context): File {
        @Suppress("DEPRECATION")
        val downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
        return File(downloads, FOLDER_NAME)
    }

    fun canAccessSharedStorage(context: Context): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            Environment.isExternalStorageManager()
        } else {
            ContextCompat.checkSelfPermission(
                context,
                Manifest.permission.WRITE_EXTERNAL_STORAGE,
            ) == PackageManager.PERMISSION_GRANTED
        }
    }

    /**
     * Ensures Download/AndWellU exists and is registered as a game path.
     * Returns false when shared storage access has not been granted yet.
     */
    fun ensure(context: Context): Boolean {
        if (!canAccessSharedStorage(context)) {
            return false
        }

        val dir = get(context)
        if (!dir.exists() && !dir.mkdirs()) {
            return false
        }
        if (!dir.isDirectory) {
            return false
        }

        val path = dir.absolutePath
        var configChanged = false
        val currentPaths = NativeSettings.getGamesPaths().toList()
        if (currentPaths.none { it == path }) {
            NativeSettings.addGamesPath(path)
            configChanged = true
        }

        // Drop the old app-private default path once it is missing or empty.
        val legacyPaths = buildSet {
            context.getExternalFilesDir(null)?.resolve("Games")?.absolutePath?.let(::add)
            add("/sdcard/Android/data/${context.packageName}/files/Games")
            add("/storage/emulated/0/Android/data/${context.packageName}/files/Games")
        }
        val legacyDir = context.getExternalFilesDir(null)?.resolve("Games")
        val legacyIsEmptyOrMissing = legacyDir == null || !legacyDir.exists() ||
            legacyDir.listFiles()?.isEmpty() != false
        if (legacyIsEmptyOrMissing) {
            for (legacyPath in legacyPaths) {
                if (currentPaths.contains(legacyPath)) {
                    NativeSettings.removeGamesPath(legacyPath)
                    configChanged = true
                }
            }
        }

        if (configChanged) {
            NativeSettings.saveSettings()
        }
        return true
    }
}