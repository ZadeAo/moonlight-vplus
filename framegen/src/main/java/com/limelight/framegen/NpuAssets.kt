package com.limelight.framegen

import android.content.Context
import android.util.Log
import java.io.File

/** Extracts the FSR 4.1 Lite shaders, weights, graph pack and DSP skeleton into writable storage. */
object NpuAssets {
    private const val TAG = "FramegenNpuAssets"
    private const val PREFS = "framegen_npu_assets"
    private const val KEY_VERSION = "version"
    private const val VERSION = 1

    private val FILES: List<String> = mutableListOf<String>().apply {
        for (i in 0..10) add("fsr4/fsr412_lite/${i.toString().padStart(4, '0')}.spv")
        add("fsr4/fsr412_lite/0013.spv")
        add("fsr4/fsr412_lite/weights.bin")
        add("fsr4/fsr412_lite/fsr412_lite_zc_s8.wpack")
        add("fsr4/fsr412_lite/fsr412_lite_zc_i8.wpack")
        add("fsr4/adsp/libQnnHtpV79Skel.so")
    }

    @JvmStatic
    fun ensureExtracted(context: Context): String? {
        val app = context.applicationContext
        val root = File(app.noBackupFilesDir, "fsr4")
        val prefs = app.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        if (prefs.getInt(KEY_VERSION, 0) == VERSION && FILES.all { File(root, it.removePrefix("fsr4/")).length() > 0L }) {
            return root.absolutePath
        }
        return try {
            for (asset in FILES) {
                val target = File(root, asset.removePrefix("fsr4/"))
                target.parentFile?.mkdirs()
                app.assets.open(asset).use { input ->
                    val tmp = File(target.parentFile, target.name + ".tmp")
                    tmp.outputStream().use { output -> input.copyTo(output) }
                    if (target.exists()) target.delete()
                    if (!tmp.renameTo(target)) {
                        tmp.copyTo(target, overwrite = true)
                        tmp.delete()
                    }
                }
            }
            prefs.edit().putInt(KEY_VERSION, VERSION).apply()
            root.absolutePath
        } catch (t: Throwable) {
            Log.e(TAG, "failed to extract FSR4 Lite assets", t)
            null
        }
    }
}
