package com.limelight.framegen

import android.os.Build
import android.util.Log

/**
 * Lightweight bridge to libvkdriver.so for the Vulkan driver selection and
 * status queries. Separate from FramegenInterceptor so applying the driver at
 * app startup does not load the full libmoonlight-framegen.so.
 */
object VulkanDriverNative {
    private const val TAG = "VulkanDriver"

    @Volatile
    private var libLoaded: Boolean = false

    init {
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q &&
                Build.SUPPORTED_64_BIT_ABIS.any { it == "arm64-v8a" }
            ) {
                System.loadLibrary("vkdriver")
                libLoaded = true
            }
        } catch (t: UnsatisfiedLinkError) {
            Log.w(TAG, "libvkdriver.so is not loaded; custom Vulkan drivers unavailable: ${t.message}")
            libLoaded = false
        }
    }

    @JvmStatic
    fun isAvailable(): Boolean = libLoaded

    /**
     * Sets the custom Vulkan driver directory (null/blank means the system
     * driver). Returns false when a Vulkan loader was already opened in this
     * process with a different selection (the change needs an app restart).
     */
    @JvmStatic
    fun setDriverDir(driverDir: String?): Boolean {
        if (!libLoaded) return false
        return try {
            nativeSetDriverDir(driverDir)
        } catch (t: Throwable) {
            Log.w(TAG, "failed to configure Vulkan driver", t)
            false
        }
    }

    /** Returns "unopened", "custom", "system", "fallback" or null when unavailable. */
    @JvmStatic
    fun status(): String? {
        if (!libLoaded) return null
        return try {
            nativeGetStatus()
        } catch (t: Throwable) {
            Log.w(TAG, "failed to read Vulkan driver status", t)
            null
        }
    }

    /** Directory of the driver in effect for this process; "" means system. */
    @JvmStatic
    fun activeDriverDir(): String? {
        if (!libLoaded) return null
        return try {
            nativeGetActiveDir()
        } catch (t: Throwable) {
            Log.w(TAG, "failed to read active Vulkan driver", t)
            null
        }
    }

    /** Whether the requested driver differs from the one loaded in this process. */
    @JvmStatic
    fun isRestartRequired(driverDir: String?): Boolean {
        if (!libLoaded) return false
        return try {
            nativeIsRestartRequired(driverDir)
        } catch (t: Throwable) {
            Log.w(TAG, "failed to read Vulkan driver restart state", t)
            false
        }
    }

    @JvmStatic
    private external fun nativeSetDriverDir(driverDir: String?): Boolean

    @JvmStatic
    private external fun nativeGetStatus(): String

    @JvmStatic
    private external fun nativeGetActiveDir(): String

    @JvmStatic
    private external fun nativeIsRestartRequired(driverDir: String?): Boolean
}
