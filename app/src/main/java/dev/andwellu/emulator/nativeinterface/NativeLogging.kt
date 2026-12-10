package dev.andwellu.emulator.nativeinterface

object NativeLogging {
    @JvmStatic
    external fun log(message: String?)

    @JvmStatic
    external fun crashLog(stacktrace: String?)
}
