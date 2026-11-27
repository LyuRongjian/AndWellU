package dev.wellyou.emulator.nativeinterface

object NativeLocalization {
    @JvmStatic
    external fun setTranslations(translations: Map<String, String>)
}
