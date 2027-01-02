package com.limelight.preferences

import android.content.SharedPreferences
import java.io.File
import kotlin.math.roundToInt

object FramegenSettings {
    const val PREF_ENABLED = "checkbox_framegen_enabled"
    const val PREF_RATE_MODE = "list_framegen_rate_mode"
    const val PREF_ADAPTIVE_PTS_ENABLED = "checkbox_framegen_adaptive_pts_enabled"
    const val PREF_ADAPTIVE_TARGET_FPS = "seekbar_framegen_adaptive_target_fps"
    const val PREF_PACING_MODE = "list_framegen_pacing_mode"
    const val PREF_INPUT_JITTER_BUFFER = "list_framegen_input_jitter_buffer"
    const val PREF_DYNAMIC_WINDOW_S = "seekbar_framegen_dynamic_window_s"
    const val PREF_DYNAMIC_PERCENTILE = "seekbar_framegen_dynamic_percentile"
    const val PREF_DYNAMIC_MAX_DELAY_MS = "seekbar_framegen_dynamic_max_delay_ms"
    const val PREF_DYNAMIC_EXTRA_DELAY_MS = "seekbar_framegen_dynamic_extra_delay_ms"
    const val PREF_DYNAMIC_MIN_DELAY_MS = "seekbar_framegen_dynamic_min_delay_ms"
    const val PREF_ENGINE = "list_framegen_engine"
    const val PREF_FRAYXEL_MULTIPLIER = "list_framegen_frayxel_multiplier"
    const val PREF_FRAYXEL_MODE = "list_framegen_frayxel_mode"
    const val PREF_FRAYXEL_ASYNC = "checkbox_framegen_frayxel_async"
    const val PREF_QUALITY_PRESET = "list_framegen_quality_preset"
    const val PREF_UPSCALER = "list_framegen_upscaler"
    const val PREF_OUTPUT_SCALE = "list_framegen_output_scale"
    const val PREF_INTERNAL_WIDTH = "seekbar_framegen_internal_width"
    const val PREF_SLOW_THRESHOLD_MS = "seekbar_framegen_slow_threshold_ms"
    const val PREF_CADENCE_BREAK_MS = "seekbar_framegen_cadence_break_ms"
    const val PREF_PRESENT_REAL_FIRST = "checkbox_framegen_present_real_first"
    const val PREF_LOSSLESS_DLL_STAGED_PATH = "pref_framegen_lossless_dll_staged_path"

    const val ENGINE_FRAYXEL = "frayxel"
    const val ENGINE_LSFG = "lsfg"

    const val RATE_MODE_FIXED = "fixed"
    const val RATE_MODE_ADAPTIVE = "adaptive"

    const val PACING_MODE_FIXED = "fixed"
    const val PACING_MODE_DYNAMIC = "dynamic"

    const val FRAYXEL_MODE_STANDARD = "standard"
    const val FRAYXEL_MODE_BALANCED = "balanced"
    const val FRAYXEL_MODE_PERFORMANCE = "performance"

    const val UPSCALER_FSR1 = "fsr1"
    const val UPSCALER_SGSR = "sgsr"

    const val QUALITY_PERFORMANCE = "performance"
    const val QUALITY_BALANCED = "balanced"
    const val QUALITY_CLARITY = "clarity"
    const val QUALITY_ORIGINAL = "original"
    const val QUALITY_CUSTOM = "custom"

    const val DEFAULT_FRAYXEL_MULTIPLIER = 2
    const val MIN_FRAYXEL_MULTIPLIER = 2
    const val MAX_FRAYXEL_MULTIPLIER = 6
    const val DEFAULT_INTERNAL_WIDTH = 864
    const val OUTPUT_SCALE_100 = 100
    const val OUTPUT_SCALE_125 = 125
    const val OUTPUT_SCALE_150 = 150
    const val OUTPUT_SCALE_175 = 175
    const val OUTPUT_SCALE_200 = 200
    const val DEFAULT_OUTPUT_SCALE_PERCENT = OUTPUT_SCALE_100
    const val DEFAULT_SLOW_THRESHOLD_MS = 18
    const val DEFAULT_ADAPTIVE_TARGET_FPS = 120
    const val MIN_ADAPTIVE_TARGET_FPS = 30
    const val MAX_ADAPTIVE_TARGET_FPS = 240
    const val DEFAULT_CADENCE_BREAK_MS = 60
    const val MAX_CADENCE_BREAK_MS = 240
    const val DEFAULT_DYNAMIC_WINDOW_S = 30
    const val MAX_DYNAMIC_WINDOW_S = 300
    const val DEFAULT_DYNAMIC_PERCENTILE = 95
    const val DEFAULT_DYNAMIC_MAX_DELAY_MS = 100
    const val MAX_DYNAMIC_MAX_DELAY_MS = 1000
    const val DEFAULT_DYNAMIC_EXTRA_DELAY_MS = 5
    const val MAX_DYNAMIC_EXTRA_DELAY_MS = 1000
    const val DEFAULT_DYNAMIC_MIN_DELAY_MS = 0
    const val MAX_DYNAMIC_MIN_DELAY_MS = 1000
    const val DEFAULT_PRESENT_QUEUE_MAX = 2
    const val MAX_CAPTURE_PIXELS = 2560 * 2560

    private const val MIN_INTERNAL_WIDTH = 320
    private const val MAX_INTERNAL_WIDTH = 3840
    private const val PERFORMANCE_SCALE = 0.25f
    private const val BALANCED_SCALE = 0.50f
    private const val CLARITY_SCALE = 0.75f
    private const val ORIGINAL_SCALE = 1.00f
    private const val DEFAULT_CUSTOM_SCALE_PERCENT = 50
    private const val MIN_CUSTOM_SCALE_PERCENT = 20
    private const val MAX_CUSTOM_SCALE_PERCENT = 100

    fun isUserEnabled(prefs: SharedPreferences): Boolean =
        prefs.getBoolean(PREF_ENABLED, false)

    /** 帧生成模式：固定倍率或自适应目标帧率（二选一）。兼容旧版自适应开关。 */
    fun rateMode(prefs: SharedPreferences): String {
        val stored = prefs.getString(PREF_RATE_MODE, null)
        if (stored == RATE_MODE_FIXED || stored == RATE_MODE_ADAPTIVE) {
            return stored
        }
        return if (prefs.getBoolean(PREF_ADAPTIVE_PTS_ENABLED, false)) {
            RATE_MODE_ADAPTIVE
        } else {
            RATE_MODE_FIXED
        }
    }

    fun migrateLegacyRateMode(prefs: SharedPreferences) {
        if (prefs.getString(PREF_RATE_MODE, null) == null &&
            prefs.getBoolean(PREF_ADAPTIVE_PTS_ENABLED, false)
        ) {
            prefs.edit().putString(PREF_RATE_MODE, RATE_MODE_ADAPTIVE).apply()
        }
    }

    /** 自适应非均匀插帧：按真实输入 PTS 动态计算生成数量和插值相位。 */
    fun isAdaptivePtsEnabled(prefs: SharedPreferences): Boolean =
        rateMode(prefs) == RATE_MODE_ADAPTIVE

    fun adaptiveTargetFps(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_ADAPTIVE_TARGET_FPS, DEFAULT_ADAPTIVE_TARGET_FPS)
            .coerceIn(MIN_ADAPTIVE_TARGET_FPS, MAX_ADAPTIVE_TARGET_FPS)

    /** 帧生成输入抖动缓冲：0=最低延迟+重同步，1/2=额外缓冲 1/2 个输入帧。 */
    fun inputJitterBufferFrames(prefs: SharedPreferences): Int =
        prefs.getString(PREF_INPUT_JITTER_BUFFER, null)
            ?.toIntOrNull()
            ?.coerceIn(0, 2)
            ?: 0

    /** 插帧节奏控制模式：固定延迟（沿用输入抖动缓冲）或动态延迟（窗口抖动分位）。 */
    fun pacingMode(prefs: SharedPreferences): String {
        val stored = prefs.getString(PREF_PACING_MODE, null)
        return if (stored == PACING_MODE_DYNAMIC) PACING_MODE_DYNAMIC else PACING_MODE_FIXED
    }

    fun isDynamicPacing(prefs: SharedPreferences): Boolean =
        pacingMode(prefs) == PACING_MODE_DYNAMIC

    fun dynamicWindowSeconds(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_DYNAMIC_WINDOW_S, DEFAULT_DYNAMIC_WINDOW_S)
            .coerceIn(0, MAX_DYNAMIC_WINDOW_S)

    fun dynamicPercentile(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_DYNAMIC_PERCENTILE, DEFAULT_DYNAMIC_PERCENTILE)
            .coerceIn(0, 100)

    fun dynamicMaxDelayMs(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_DYNAMIC_MAX_DELAY_MS, DEFAULT_DYNAMIC_MAX_DELAY_MS)
            .coerceIn(0, MAX_DYNAMIC_MAX_DELAY_MS)

    /** 动态延迟额外叠加的固定延迟（默认 5ms，范围 0~1000ms）。 */
    fun dynamicExtraDelayMs(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_DYNAMIC_EXTRA_DELAY_MS, DEFAULT_DYNAMIC_EXTRA_DELAY_MS)
            .coerceIn(0, MAX_DYNAMIC_EXTRA_DELAY_MS)

    /** 动态延迟最小延迟保底：最终延迟 = max(minDelay, 抖动分位 + 额外延迟)，视频默认 0ms。 */
    fun dynamicMinDelayMs(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_DYNAMIC_MIN_DELAY_MS, DEFAULT_DYNAMIC_MIN_DELAY_MS)
            .coerceIn(0, MAX_DYNAMIC_MIN_DELAY_MS)

    fun cadenceBreakMs(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_CADENCE_BREAK_MS, DEFAULT_CADENCE_BREAK_MS)
            .coerceIn(0, MAX_CADENCE_BREAK_MS)

    fun engine(prefs: SharedPreferences): String =
        prefs.getString(PREF_ENGINE, ENGINE_FRAYXEL)
            ?.takeIf { it == ENGINE_FRAYXEL || it == ENGINE_LSFG }
            ?: ENGINE_FRAYXEL

    fun isFrayxelEngine(prefs: SharedPreferences): Boolean =
        engine(prefs) == ENGINE_FRAYXEL

    fun frayxelMultiplier(prefs: SharedPreferences): Int =
        prefs.getString(PREF_FRAYXEL_MULTIPLIER, null)
            ?.toIntOrNull()
            ?.coerceIn(MIN_FRAYXEL_MULTIPLIER, MAX_FRAYXEL_MULTIPLIER)
            ?: DEFAULT_FRAYXEL_MULTIPLIER

    /** Native Frayxel synthesis mode: 0 standard, 1 balanced, 2 performance. */
    fun frayxelMode(prefs: SharedPreferences): Int =
        when (prefs.getString(PREF_FRAYXEL_MODE, null)) {
            FRAYXEL_MODE_BALANCED -> 1
            FRAYXEL_MODE_PERFORMANCE -> 2
            else -> 0
        }

    /** Frayxel 异步双槽输出副本：隐藏上采样等待以改善帧节奏，默认关闭。 */
    fun frayxelAsync(prefs: SharedPreferences): Boolean =
        prefs.getBoolean(PREF_FRAYXEL_ASYNC, false)

    /** Upscaler for generated frames: FSR 1.0 (EASU + RCAS) or SGSR 1. */
    fun upscaler(prefs: SharedPreferences): String =
        prefs.getString(PREF_UPSCALER, null)
            ?.takeIf { it == UPSCALER_FSR1 || it == UPSCALER_SGSR }
            ?: UPSCALER_FSR1

    /** 画质增强：最终提交给 SurfaceView 前的输出分辨率相对串流分辨率的百分比。 */
    fun outputScalePercent(prefs: SharedPreferences): Int =
        prefs.getString(PREF_OUTPUT_SCALE, null)
            ?.toIntOrNull()
            ?.takeIf {
                it == OUTPUT_SCALE_100 ||
                    it == OUTPUT_SCALE_125 ||
                    it == OUTPUT_SCALE_150 ||
                    it == OUTPUT_SCALE_175 ||
                    it == OUTPUT_SCALE_200
            }
            ?: DEFAULT_OUTPUT_SCALE_PERCENT

    fun resolveLosslessDllPath(prefs: SharedPreferences): String? {
        val path = prefs.getString(PREF_LOSSLESS_DLL_STAGED_PATH, null)
            ?.takeUnless { it.isBlank() }
            ?: return null
        val file = File(path)

        return path.takeIf { file.isFile && file.length() > 0L }
    }

    fun isLosslessDllReady(prefs: SharedPreferences): Boolean =
        resolveLosslessDllPath(prefs) != null

    /** 帧生成不再需要 GitHub Star；内置 Frayxel 引擎无需额外引擎文件，LSFG 仍需 Lossless.dll。 */
    fun isReadyForUser(prefs: SharedPreferences): Boolean =
        when (engine(prefs)) {
            ENGINE_LSFG -> isLosslessDllReady(prefs)
            else -> true
        }

    fun isCaptureResolutionSupported(width: Int, height: Int): Boolean =
        width > 0 && height > 0 && width.toLong() * height.toLong() <= MAX_CAPTURE_PIXELS.toLong()

    fun resolveInternalWidth(prefs: SharedPreferences, streamWidth: Int): Int {
        val width = when (prefs.getString(PREF_QUALITY_PRESET, null)) {
            QUALITY_PERFORMANCE -> scaledInternalWidth(streamWidth, PERFORMANCE_SCALE)
            QUALITY_BALANCED -> scaledInternalWidth(streamWidth, BALANCED_SCALE)
            QUALITY_CLARITY -> scaledInternalWidth(streamWidth, CLARITY_SCALE)
            QUALITY_ORIGINAL -> scaledInternalWidth(streamWidth, ORIGINAL_SCALE)
            QUALITY_CUSTOM -> scaledInternalWidth(
                streamWidth,
                resolveCustomScale(prefs, streamWidth)
            )
            else -> scaledInternalWidth(streamWidth, PERFORMANCE_SCALE)
        }
        return width.coerceIn(MIN_INTERNAL_WIDTH, MAX_INTERNAL_WIDTH)
    }

    fun migrateLegacyCustomScale(prefs: SharedPreferences, streamWidth: Int) {
        val stored = prefs.getInt(PREF_INTERNAL_WIDTH, DEFAULT_CUSTOM_SCALE_PERCENT)
        if (stored <= MAX_CUSTOM_SCALE_PERCENT || streamWidth <= 0) {
            return
        }

        val percent = (stored.toFloat() / streamWidth.toFloat() * 100f)
            .roundToInt()
            .coerceIn(MIN_CUSTOM_SCALE_PERCENT, MAX_CUSTOM_SCALE_PERCENT)
        prefs.edit().putInt(PREF_INTERNAL_WIDTH, percent).apply()
    }

    private fun scaledInternalWidth(streamWidth: Int, scale: Float): Int {
        if (streamWidth <= 0) {
            return DEFAULT_INTERNAL_WIDTH
        }
        return ((streamWidth * scale).toInt() / 16) * 16
    }

    private fun resolveCustomScale(prefs: SharedPreferences, streamWidth: Int): Float {
        val stored = prefs.getInt(PREF_INTERNAL_WIDTH, DEFAULT_CUSTOM_SCALE_PERCENT)
        if (stored > MAX_CUSTOM_SCALE_PERCENT && streamWidth > 0) {
            return (stored.toFloat() / streamWidth.toFloat())
                .coerceIn(
                    MIN_CUSTOM_SCALE_PERCENT / 100f,
                    MAX_CUSTOM_SCALE_PERCENT / 100f
                )
        }
        return stored.coerceIn(MIN_CUSTOM_SCALE_PERCENT, MAX_CUSTOM_SCALE_PERCENT) / 100f
    }
}
