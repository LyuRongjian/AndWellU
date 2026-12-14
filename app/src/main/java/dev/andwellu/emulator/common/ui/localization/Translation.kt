@file:Suppress("TYPEALIAS_EXPANSION_DEPRECATION")

package dev.andwellu.emulator.common.ui.localization

import android.content.Context
import android.util.Log
import android.view.View.LAYOUT_DIRECTION_RTL
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.unit.LayoutDirection
import androidx.core.text.layoutDirection
import dev.andwellu.emulator.nativeinterface.NativeLocalization
import name.kropp.kotlinx.gettext.Gettext
import name.kropp.kotlinx.gettext.Locale
import name.kropp.kotlinx.gettext.load
import java.io.IOException
import java.text.MessageFormat

private var I18n = Gettext.Fallback

private abstract class Translation(val locale: Locale) {
    abstract fun load(context: Context)
}

private class AssetTranslation(locale: Locale, private val assetFile: String) :
    Translation(locale) {
    override fun load(context: Context) {
        try {
            val poFileContent = context.assets.open(assetFile).use { source -> source.readBytes() }
            I18n = Gettext.load(locale, poFileContent.inputStream())
            NativeLocalization.setTranslations(parsePoFile(poFileContent.inputStream()))
        } catch (_: IOException) {
            Log.e("CemuTranslations", "failed to load translations from asset: $assetFile")
            return
        }
    }
}

private const val TRANSLATIONS_FOLDER = "translations"
private const val TRANSLATIONS_FILE_NAME = "cemu.po"
const val DEFAULT_LANGUAGE = "en"

/** Pseudo language code meaning "whatever the device is set to". */
const val AUTO_LANGUAGE = "system"

private val DefaultTranslation = object : Translation(Locale(DEFAULT_LANGUAGE)) {
    override fun load(context: Context) {
        I18n = Gettext.Fallback
        NativeLocalization.setTranslations(emptyMap())
    }
}

private var Translations = listOf<Translation>(DefaultTranslation)

data class Language(val code: String, val displayName: String)

fun getAvailableLanguages() =
    listOf(Language(AUTO_LANGUAGE, AUTO_LANGUAGE)) +
        Translations.map { Language(it.locale.language, it.locale.getDisplayName(it.locale)) }

/** Localized label for a language code, resolved at call time so it follows the active locale. */
fun languageDisplayName(code: String, fallback: String): String =
    if (code == AUTO_LANGUAGE) tr("System default") else fallback

/**
 * Turns a stored language choice into one we can actually load. [AUTO_LANGUAGE] follows the
 * device locale list in order, trying the full tag first (zh-Hant) and then the bare language
 * (zh), and falls back to English when nothing matches.
 */
fun resolveLanguage(languageCode: String, context: Context): String {
    if (languageCode != AUTO_LANGUAGE) {
        return languageCode
    }

    val available = Translations.map { it.locale.language }
    val deviceLocales = context.resources.configuration.locales

    for (i in 0 until deviceLocales.size()) {
        val deviceLocale = deviceLocales[i]
        available.firstOrNull { it.equals(deviceLocale.toLanguageTag(), ignoreCase = true) }
            ?.let { return it }
        available.firstOrNull { it.equals(deviceLocale.language, ignoreCase = true) }
            ?.let { return it }
    }

    return DEFAULT_LANGUAGE
}

fun setLanguage(languageCode: String, context: Context) {
    val resolved = resolveLanguage(languageCode, context)
    val translation = Translations.firstOrNull { it.locale.language == resolved } ?: return
    translation.load(context)
    CurrentLocale = translation.locale
}

fun setTranslations(context: Context) {
    val assetTranslations = context.assets.list(TRANSLATIONS_FOLDER)?.filter { language ->
        if (language == DEFAULT_LANGUAGE) return@filter false

        context.assets.list("$TRANSLATIONS_FOLDER/$language")
            ?.contains(TRANSLATIONS_FILE_NAME)
            ?: false
    }?.map { language ->
        val locale = Locale(language)
        val assetFile = "$TRANSLATIONS_FOLDER/$language/$TRANSLATIONS_FILE_NAME"
        AssetTranslation(locale, assetFile)
    } ?: listOf()

    Translations = listOf(DefaultTranslation).plus(assetTranslations)
}

fun trNoop(text: String) = text

fun tr(text: String) = I18n.tr(text)

fun tr(text: String, vararg args: Any): String = MessageFormat.format(I18n.tr(text), *args)

private var CurrentLocale by mutableStateOf(DefaultTranslation.locale)
val LocalLocale = staticCompositionLocalOf { Locale("en") }

@Composable
fun TranslatableContent(content: @Composable () -> Unit) {
    val currentLocale = CurrentLocale
    val layoutDirection = when (currentLocale.layoutDirection) {
        LAYOUT_DIRECTION_RTL -> LayoutDirection.Rtl
        else -> LayoutDirection.Ltr
    }

    CompositionLocalProvider(
        LocalLocale provides currentLocale,
        LocalLayoutDirection provides layoutDirection
    ) {
        content()
    }
}
