package dev.andwellu.emulator.nativeinterface

object NativeLocalization {
    @JvmStatic
    external fun setTranslations(translations: Map<String, String>)
}
