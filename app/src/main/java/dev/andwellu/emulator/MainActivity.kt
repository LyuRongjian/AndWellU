package dev.andwellu.emulator

import android.Manifest
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ShortcutInfo
import android.content.pm.ShortcutManager
import android.graphics.drawable.Icon
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.KeyEvent
import android.view.MotionEvent
import androidx.activity.compose.setContent
import androidx.appcompat.app.AppCompatActivity
import androidx.compose.animation.EnterTransition
import androidx.compose.animation.ExitTransition
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.asAndroidBitmap
import androidx.compose.ui.platform.LocalContext
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import androidx.navigation.compose.NavHost
import androidx.navigation.compose.rememberNavController
import dev.andwellu.emulator.about.AboutAndWellURoute
import dev.andwellu.emulator.about.aboutAndWellUNavigation
import dev.andwellu.emulator.common.android.inputevent.isFromPhysicalController
import dev.andwellu.emulator.common.android.storage.DefaultGamesDirectory
import dev.andwellu.emulator.common.android.storage.PublicGameLibrary
import dev.andwellu.emulator.common.input.GamepadInputSource
import dev.andwellu.emulator.common.ui.components.ActivityContent
import dev.andwellu.emulator.common.ui.localization.TranslatableContent
import dev.andwellu.emulator.emulation.EmulationActivity
import dev.andwellu.emulator.games.GameListRoute
import dev.andwellu.emulator.games.gamesNavigation
import dev.andwellu.emulator.graphicpacks.GraphicPacksRoute
import dev.andwellu.emulator.graphicpacks.graphicPacksNavigation
import dev.andwellu.emulator.nativeinterface.NativeGameTitles
import dev.andwellu.emulator.nativeinterface.NativeGameTitles.Game
import dev.andwellu.emulator.nativeinterface.NativeGraphicPacks
import dev.andwellu.emulator.nativeinterface.NativeSettings
import dev.andwellu.emulator.settings.ControllerSettingsRoute
import dev.andwellu.emulator.settings.SettingsRoute
import dev.andwellu.emulator.settings.settingsNavigation
import dev.andwellu.emulator.titlemanager.TitleManagerRoute
import dev.andwellu.emulator.titlemanager.titleManagerNavigation

class MainActivity : AppCompatActivity() {
    private var storagePermissionRequested = false
    private var storagePrepared = false

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        GamepadInputSource.emitMotion(event)

        if (GamepadInputSource.hasMotionSubscribers && event.isFromPhysicalController()) {
            return true
        }

        return super.dispatchGenericMotionEvent(event)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        GamepadInputSource.emitKey(event)

        if (GamepadInputSource.hasKeySubscribers && event.isFromPhysicalController()) {
            return true
        }

        return super.dispatchKeyEvent(event)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        storagePrepared = DefaultGamesDirectory.canAccessSharedStorage(this)
        ensureDefaultGamesDirectory()
        setContent {
            TranslatableContent {
                ActivityContent {
                    MainNav()
                }
            }
        }
    }

    override fun onResume() {
        super.onResume()
        refreshAfterStorageGranted()
    }

    private fun refreshAfterStorageGranted() {
        if (!DefaultGamesDirectory.ensure(this)) {
            storagePrepared = false
            return
        }
        if (storagePrepared) {
            return
        }
        PublicGameLibrary.prepare(this)
        NativeGraphicPacks.refreshGraphicPacks()
        NativeGameTitles.reloadGameTitles()
        storagePrepared = true
    }

    override fun onDestroy() {
        super.onDestroy()
        NativeSettings.saveSettings()
    }

    override fun onPause() {
        super.onPause()
        NativeSettings.saveSettings()
    }

    private fun ensureDefaultGamesDirectory() {
        if (DefaultGamesDirectory.ensure(this)) {
            return
        }
        if (DefaultGamesDirectory.canAccessSharedStorage(this)) {
            return
        }
        if (storagePermissionRequested) {
            return
        }
        storagePermissionRequested = true

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val appSettingsIntent = Intent(
                Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                Uri.parse("package:$packageName"),
            )
            try {
                startActivity(appSettingsIntent)
            } catch (_: Exception) {
                startActivity(Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION))
            }
        } else {
            ActivityCompat.requestPermissions(
                this,
                arrayOf(Manifest.permission.WRITE_EXTERNAL_STORAGE),
                STORAGE_PERMISSION_REQUEST,
            )
        }
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray,
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == STORAGE_PERMISSION_REQUEST) {
            if (grantResults.firstOrNull() == PackageManager.PERMISSION_GRANTED) {
                storagePrepared = false
                refreshAfterStorageGranted()
            } else {
                storagePermissionRequested = false
            }
        }
    }

    companion object {
        private const val STORAGE_PERMISSION_REQUEST = 1001
    }
}

@Composable
private fun MainNav() {
    val navController = rememberNavController()
    val context = LocalContext.current

    NavHost(
        navController = navController,
        startDestination = GameListRoute,
        enterTransition = { EnterTransition.None },
        exitTransition = { ExitTransition.None }) {
        gamesNavigation(
            navController = navController,
            startGame = { startGame(context, it) },
            tryCreateShortcut = { tryCreateShortcutForGame(context, it) },
            goToSettings = { navController.navigate(SettingsRoute) },
            goToControllerSettings = { navController.navigate(ControllerSettingsRoute) },
            goToTitleManager = { navController.navigate(TitleManagerRoute) },
            goToGraphicPacks = { navController.navigate(GraphicPacksRoute) },
            goToAboutAndWellU = { navController.navigate(AboutAndWellURoute) },
        )
        settingsNavigation(navController)
        titleManagerNavigation(navController)
        graphicPacksNavigation(navController)
        aboutAndWellUNavigation(navController)
    }
}

private fun createIntentForGame(context: Context, game: Game): Intent {
    val intent = Intent(
        context, EmulationActivity::class.java
    )
    intent.action = Intent.ACTION_VIEW
    intent.putExtra(EmulationActivity.EXTRA_LAUNCH_PATH, game.path)
    intent.putExtra(
        EmulationActivity.EXTRA_GAME_TITLE_ID,
        "%016X".format(java.util.Locale.US, game.titleId),
    )

    return intent
}

private fun startGame(context: Context, game: Game) {
    NativeSettings.saveSettings()

    android.util.Log.d("AndWellULaunch", "title=${game.titleId} path=${game.path}")

    val intent = createIntentForGame(context, game)
    context.startActivity(intent)
}

private fun tryCreateShortcutForGame(
    context: Context,
    game: Game,
): Boolean {
    try {
        val shortcutManager = context.getSystemService(
            ShortcutManager::class.java
        )
        if (!shortcutManager.isRequestPinShortcutSupported) {
            return false
        }

        val icon = game.icon?.asAndroidBitmap().let {
            if (it != null) Icon.createWithBitmap(it)
            else Icon.createWithResource(context, R.mipmap.ic_launcher)
        }

        val intent = createIntentForGame(context, game)

        val pinShortcutInfo =
            ShortcutInfo.Builder(context, game.titleId.toString()).setShortLabel(game.name!!)
                .setIntent(intent).setIcon(icon).build()

        val pinnedShortcutCallbackIntent =
            shortcutManager.createShortcutResultIntent(pinShortcutInfo)

        val successCallback = PendingIntent.getBroadcast(
            context, 0, pinnedShortcutCallbackIntent, PendingIntent.FLAG_IMMUTABLE
        )

        shortcutManager.requestPinShortcut(pinShortcutInfo, successCallback.intentSender)
        return true
    } catch (_: Exception) {
        return false
    }
}
