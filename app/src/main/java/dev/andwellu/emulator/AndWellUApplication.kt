package dev.andwellu.emulator

import android.app.Application
import dev.andwellu.emulator.common.android.context.internalFolder
import dev.andwellu.emulator.common.android.inputdevice.listGameControllers
import dev.andwellu.emulator.common.android.storage.DefaultGamesDirectory
import dev.andwellu.emulator.common.android.storage.PublicGameLibrary
import dev.andwellu.emulator.common.settings.AppSettingsStore
import dev.andwellu.emulator.common.ui.localization.setLanguage
import dev.andwellu.emulator.common.ui.localization.setTranslations
import dev.andwellu.emulator.nativeinterface.NativeActiveSettings.initializeActiveSettings
import dev.andwellu.emulator.nativeinterface.NativeActiveSettings.setInternalDir
import dev.andwellu.emulator.nativeinterface.NativeActiveSettings.setNativeLibDir
import dev.andwellu.emulator.nativeinterface.NativeEmulation.initializeEmulation
import dev.andwellu.emulator.nativeinterface.NativeEmulation.setDPI
import dev.andwellu.emulator.nativeinterface.NativeFiles
import dev.andwellu.emulator.nativeinterface.NativeGraphicPacks.refreshGraphicPacks
import dev.andwellu.emulator.nativeinterface.NativeInput
import dev.andwellu.emulator.nativeinterface.NativeLogging.crashLog
import dev.andwellu.emulator.nativeinterface.NativeSwkbd.initializeSwkbd
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.runBlocking
import java.io.File
import java.io.IOException
import java.io.PrintWriter
import java.io.StringWriter
import java.util.regex.Pattern

class AndWellUApplication : Application() {
    override fun onCreate() {
        super.onCreate()

        configureExceptionHandler()

        AppSettingsStore.init(this)

        NativeFiles.initialize(contentResolver)

        initializeTranslations()

        initializeCemu()

        applyDefaultControllerPolicy()

        saveDataFiles()
    }

    // OE360: start-up controller policy. Profiles are loaded by initializeEmulation();
    // with no physical gamepad connected the on-screen controller is a Wii U GamePad
    // (see NativeInput.applyDefaultControllerPolicy) and the touch overlay is turned on
    // unless the user has already decided its visibility. With a gamepad connected the
    // saved configuration is left untouched.
    private fun applyDefaultControllerPolicy() {
        runBlocking {
            val settings = AppSettingsStore.dataStore.data.first()
            val hasPhysicalGamepad = listGameControllers().isNotEmpty()
            val emulationSettings = settings.emulationSettings
            val type = NativeInput.applyDefaultControllerPolicy(
                0,
                hasPhysicalGamepad,
                emulationSettings.isControllerTypeChosenManually,
            )
            android.util.Log.d(
                "AndWellUInput",
                "default controller policy: gamepad=$hasPhysicalGamepad typeChosenManually=${emulationSettings.isControllerTypeChosenManually} type=$type",
            )

            // The on-screen virtual controller is a single global input source. If its
            // saved target slot is disabled (or otherwise missing), rebind it to the
            // first enabled emulated controller instead of leaving an empty overlay.
            val enabledSlots = (0 until NativeInput.MAX_CONTROLLERS).filter { index ->
                !NativeInput.isControllerDisabled(index)
            }
            val currentOverlayIndex = settings.inputOverlaySettings.controllerIndex
            val overlayIndex = if (currentOverlayIndex in enabledSlots) {
                currentOverlayIndex
            } else {
                enabledSlots.firstOrNull() ?: 0
            }

            val shouldEnableOverlay = !hasPhysicalGamepad &&
                !emulationSettings.isOverlayVisibilityChosenManually &&
                !settings.inputOverlaySettings.isOverlayEnabled

            if (shouldEnableOverlay || overlayIndex != currentOverlayIndex) {
                AppSettingsStore.dataStore.updateData {
                    it.copy(
                        inputOverlaySettings = it.inputOverlaySettings.copy(
                            isOverlayEnabled = it.inputOverlaySettings.isOverlayEnabled || shouldEnableOverlay,
                            controllerIndex = overlayIndex,
                        )
                    )
                }
            }
        }
    }

    private fun initializeTranslations() {
        setTranslations(this)

        val language = runBlocking {
            AppSettingsStore.dataStore.data.map { it.guiSettings.language }.first()
        }

        setLanguage(language, this)
    }

    private fun saveDataFiles() {
        val dataFolder = File(internalCemuDataFolder)

        if (!dataFolder.exists() && !dataFolder.mkdirs()) {
            return
        }

        val hashFileName = "hash.txt"
        val hashFile = dataFolder.resolve(hashFileName)
        val oldHash = if (hashFile.isFile) hashFile.readText() else "invalid"

        val newHash = try {
            assets.open(hashFileName).use { it.reader().readText() }
        } catch (_: IOException) {
            return
        }

        if (oldHash == newHash) {
            return
        }

        dataFolder.deleteRecursively()
        dataFolder.mkdirs()
        dataFolder.resolve(hashFileName).writeText(newHash)

        fun traverseAssets(path: String = ""): Iterator<String> = iterator {
            val assetFiles = assets.list(path) ?: return@iterator

            if (assetFiles.isEmpty()) {
                yield(path)
            }

            for (assetFile in assetFiles) {
                val assetPath = path + (if (path == "") "" else "/") + assetFile
                for (file in traverseAssets(assetPath)) {
                    yield(file)
                }
            }
        }

        val filePatterns = arrayOf(
            Pattern.compile("gameProfiles/.*"),
            Pattern.compile("resources/.*"),
        )

        fun isFileValid(file: String): Boolean {
            return filePatterns.any { pattern -> pattern.matcher(file).matches() }
        }

        for (assetFile in traverseAssets()) {
            if (!isFileValid(assetFile)) {
                continue
            }

            val outFile = dataFolder.resolve(assetFile)
            outFile.parentFile?.mkdirs()
            assets.open(assetFile)
                .use { asset -> outFile.outputStream().use { out -> asset.copyTo(out) } }
        }
    }

    private fun configureExceptionHandler() {
        if (DefaultUncaughtExceptionHandler == null) {
            DefaultUncaughtExceptionHandler = Thread.getDefaultUncaughtExceptionHandler()
        }
        Thread.setDefaultUncaughtExceptionHandler { thread: Thread, exception: Throwable ->
            val stringWriter = StringWriter()
            val printWriter = PrintWriter(stringWriter)
            exception.printStackTrace(printWriter)
            val stacktrace = stringWriter.toString()
            crashLog(stacktrace)
            DefaultUncaughtExceptionHandler!!.uncaughtException(
                thread,
                exception,
            )
        }
    }

    private fun initializeCemu() {
        val displayMetrics = resources.displayMetrics
        setDPI(displayMetrics.density)
        initializeActiveSettings(
            userDataPath = internalCemuUserFolder,
            configPath = internalCemuUserFolder,
            dataPath = internalCemuDataFolder,
            cachePath = internalCemuUserFolder,
        )
        setNativeLibDir(applicationInfo.nativeLibraryDir)
        setInternalDir(dataDir.absolutePath)
        DefaultGamesDirectory.ensure(this)
        PublicGameLibrary.prepare(this)
        initializeEmulation()
        initializeSwkbd()
        refreshGraphicPacks()
    }

    private val internalCemuDataFolder: String
        get() = internalFolder().resolve("data").toString()

    private val internalCemuUserFolder: String
        get() = internalFolder().toString()

    companion object {
        init {
            System.loadLibrary("AndWellUAndroid")
        }

        private var DefaultUncaughtExceptionHandler: Thread.UncaughtExceptionHandler? = null
    }
}
