package dev.andwellu.emulator.common.android.context

import android.content.Context
import android.os.Build
import android.os.Vibrator
import android.os.VibratorManager
import java.io.File

private fun isInternalStorageForced(): Boolean {
    return try {
        val c = Class.forName("android.os.SystemProperties")
        val m = c.getMethod("get", String::class.java)
        (m.invoke(null, "debug.andwellu.useinternalstorage") as String) == "1"
    } catch (t: Throwable) {
        false
    }
}

fun Context.internalFolder(): File {
    // OE349-odin: devices whose firmware blocks adb/run-as access to /sdcard can force the
    // base folder into app-internal storage, which `adb run-as` reads and writes freely
    // (data migration, trace pulls). Default stays the external files dir.
    if (isInternalStorageForced()) {
        return filesDir
    }
    val externalFilesDir = getExternalFilesDir(null)
    if (externalFilesDir != null) {
        return externalFilesDir
    }
    return filesDir
}

fun Context.getDeviceVibrator(): Vibrator {
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
        val vibratorManager = getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as VibratorManager
        return vibratorManager.defaultVibrator
    } else {
        @Suppress("deprecation")
        return getSystemService(Context.VIBRATOR_SERVICE) as Vibrator
    }
}