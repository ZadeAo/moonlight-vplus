package com.limelight.preferences

import android.content.SharedPreferences

/**
 * 音频抗抖模式设置。
 *
 * 低延迟模式保持原有的直通写入；动态延迟模式使用与插帧侧共享的动态抖动延迟算法，
 * 但窗口/分位/最大延迟/额外延迟参数完全独立配置。
 */
object AudioPacingSettings {
    const val PREF_PACING_MODE = "list_audio_pacing_mode"
    const val PREF_DYNAMIC_WINDOW_S = "seekbar_audio_dynamic_window_s"
    const val PREF_DYNAMIC_PERCENTILE = "seekbar_audio_dynamic_percentile"
    const val PREF_DYNAMIC_MAX_DELAY_MS = "seekbar_audio_dynamic_max_delay_ms"
    const val PREF_DYNAMIC_EXTRA_DELAY_MS = "seekbar_audio_dynamic_extra_delay_ms"
    const val PREF_DYNAMIC_MIN_DELAY_MS = "seekbar_audio_dynamic_min_delay_ms"

    const val MODE_LOW_LATENCY = "low_latency"
    const val MODE_DYNAMIC = "dynamic"

    const val DEFAULT_DYNAMIC_WINDOW_S = 30
    const val MAX_DYNAMIC_WINDOW_S = 300
    const val DEFAULT_DYNAMIC_PERCENTILE = 95
    const val DEFAULT_DYNAMIC_MAX_DELAY_MS = 100
    const val MAX_DYNAMIC_MAX_DELAY_MS = 1000
    const val DEFAULT_DYNAMIC_EXTRA_DELAY_MS = 5
    const val MAX_DYNAMIC_EXTRA_DELAY_MS = 1000
    const val DEFAULT_DYNAMIC_MIN_DELAY_MS = 40
    const val MAX_DYNAMIC_MIN_DELAY_MS = 1000

    /** 音频节奏模式：低延迟（原有直通）或动态延迟（窗口抖动分位 + 额外延迟）。 */
    fun pacingMode(prefs: SharedPreferences): String {
        val stored = prefs.getString(PREF_PACING_MODE, null)
        return if (stored == MODE_DYNAMIC) MODE_DYNAMIC else MODE_LOW_LATENCY
    }

    fun isDynamicPacing(prefs: SharedPreferences): Boolean =
        pacingMode(prefs) == MODE_DYNAMIC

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

    /** 动态延迟最小延迟保底：最终延迟 = max(minDelay, 抖动分位 + 额外延迟)，音频默认 40ms。 */
    fun dynamicMinDelayMs(prefs: SharedPreferences): Int =
        prefs.getInt(PREF_DYNAMIC_MIN_DELAY_MS, DEFAULT_DYNAMIC_MIN_DELAY_MS)
            .coerceIn(0, MAX_DYNAMIC_MIN_DELAY_MS)
}
