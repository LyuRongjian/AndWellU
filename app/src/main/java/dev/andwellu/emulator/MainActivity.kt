package dev.andwellu.emulator

import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.ShortcutInfo
import android.content.pm.ShortcutManager
import android.graphics.drawable.Icon
import android.os.Bundle
import android.view.KeyEvent
import android.view.MotionEvent
import androidx.activity.compose.setContent
import androidx.appcompat.app.AppCompatActivity
import androidx.compose.animation.EnterTransition
import androidx.compose.animation.ExitTransition
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.asAndroidBitmap
import androidx.compose.ui.platform.LocalContext
import androidx.navigation.compose.NavHost
import androidx.navigation.compose.rememberNavController
import dev.andwellu.emulator.about.AboutAndWellURoute
import dev.andwellu.emulator.about.aboutAndWellUNavigation
import dev.andwellu.emulator.common.input.GamepadInputSource
import dev.andwellu.emulator.common.ui.components.ActivityContent
import dev.andwellu.emulator.common.ui.localization.TranslatableContent
import dev.andwellu.emulator.emulation.EmulationActivity
import dev.andwellu.emulator.games.GameListRoute
import dev.andwellu.emulator.games.gamesNavigation
import dev.andwellu.emulator.graphicpacks.GraphicPacksRoute
import dev.andwellu.emulator.graphicpacks.graphicPacksNavigation
import dev.andwellu.emulator.nativeinterface.NativeGameTitles.Game
import dev.andwellu.emulator.nativeinterface.NativeSettings
import dev.andwellu.emulator.settings.SettingsRoute
import dev.andwellu.emulator.settings.settingsNavigation
import dev.andwellu.emulator.titlemanager.TitleManagerRoute
import dev.andwellu.emulator.titlemanager.titleManagerNavigation

class MainActivity : AppCompatActivity() {
    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        GamepadInputSource.emitMotion(event)

        if (GamepadInputSource.hasMotionSubscribers) {
            return true
        }

        return super.dispatchGenericMotionEvent(event)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        GamepadInputSource.emitKey(event)

        if (GamepadInputSource.hasKeySubscribers) {
            return true
        }

        return super.dispatchKeyEvent(event)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContent {
            TranslatableContent {
                ActivityContent {
                    MainNav()
                }
            }
        }
    }

    override fun onDestroy() {
        super.onDestroy()
        NativeSettings.saveSettings()
    }

    override fun onPause() {
        super.onPause()
        NativeSettings.saveSettings()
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

    return intent
}

private fun startGame(context: Context, game: Game) {
    NativeSettings.saveSettings()

    android.util.Log.d("AndWellULaunch", "title=${game.titleId} path=${game.path}")
    // 翻译服务的语料按 (platform, titleId) 隔离，而这里是 Kotlin 侧唯一同时知道
    // titleId 和游戏名的地方——游戏的 titleId 要到 native 才发现，回调又被游戏列表占着。
    dev.andwellu.emulator.emulation.translate.EzLangBridge.rememberAndAttach(context, game.titleId, game.name, game.path)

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
