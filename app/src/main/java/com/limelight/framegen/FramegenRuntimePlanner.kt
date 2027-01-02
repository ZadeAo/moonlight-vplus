package com.limelight.framegen

import android.content.SharedPreferences
import com.limelight.LimeLog
import com.limelight.nvstream.HdrModePolicy
import com.limelight.nvstream.jni.MoonBridge
import com.limelight.preferences.FramegenSettings
import kotlin.math.roundToInt

data class FramegenRuntimeConfig(
    val engine: String,
    val losslessDllPath: String?,
    val frayxelMultiplier: Int,
    val frayxelMode: Int,
    val frayxelAsync: Boolean,
    val upscaler: String,
    val inputFps: Int,
    val presentationFps: Int,
    val inputHdrEnabled: Boolean,
    val inputHdrMode: Int,
    val inputHdrFullRange: Boolean,
    val adaptivePtsEnabled: Boolean,
    val pacingMode: String,
    val inputJitterBufferFrames: Int,
    val dynamicWindowSeconds: Int,
    val dynamicPercentile: Int,
    val dynamicMaxDelayMs: Int,
    val dynamicExtraDelayMs: Int,
    val dynamicMinDelayMs: Int,
    val allowAdaptiveWithoutDoubling: Boolean,
    val internalWidth: Int,
    val outputScalePercent: Int,
    val presentMode: Int,
    val slowFrameThresholdMs: Int,
    val presentQueueMax: Int,
    val cadenceBreakMs: Int
)

object FramegenRuntimePlanner {
    private const val MAX_DOUBLING_INPUT_FPS = 60

    fun shouldUse(
        prefs: SharedPreferences,
        width: Int,
        height: Int,
        inputFps: Int
    ): Boolean {
        if (!ready(prefs)) {
            return false
        }

        val adaptivePtsEnabled = FramegenSettings.isUserEnabled(prefs) &&
            FramegenSettings.isFrayxelEngine(prefs) &&
            FramegenSettings.isAdaptivePtsEnabled(prefs)
        return (regularRequested(prefs, inputFps) || adaptivePtsEnabled) &&
            FramegenSettings.isCaptureResolutionSupported(width, height)
    }

    fun presentationFps(
        prefs: SharedPreferences,
        inputFps: Int,
        displayRefreshHz: Float = 0f
    ): Int {
        if (FramegenSettings.isUserEnabled(prefs) &&
            FramegenSettings.isFrayxelEngine(prefs) &&
            FramegenSettings.isAdaptivePtsEnabled(prefs)) {
            // 自适应非均匀插帧直接使用用户设置的目标帧率，仍以屏幕刷新率封顶。
            val target = FramegenSettings.adaptiveTargetFps(prefs)
            return if (displayRefreshHz > 1f) {
                minOf(target, displayRefreshHz.roundToInt().coerceAtLeast(1))
            } else {
                target
            }
        }
        return if (regularEnabled(prefs, inputFps)) {
            if (FramegenSettings.isFrayxelEngine(prefs)) {
                val raw = inputFps * FramegenSettings.frayxelMultiplier(prefs)
                // 参考 peanuts-native：Frayxel 允许非整数倍目标（由原生信用累积轮换生成帧数），
                // 只需把输出帧率限制在屏幕刷新率以内，避免生成屏幕显示不了的帧。
                if (displayRefreshHz > 1f) {
                    minOf(raw, displayRefreshHz.roundToInt().coerceAtLeast(1))
                } else {
                    raw
                }
            } else {
                inputFps * 2
            }
        } else {
            inputFps
        }
    }

    fun configForStream(
        prefs: SharedPreferences,
        width: Int,
        height: Int,
        inputFps: Int,
        inputHdrEnabled: Boolean,
        inputHdrMode: Int,
        inputHdrFullRange: Boolean,
        displayRefreshHz: Float = 0f
    ): FramegenRuntimeConfig? {
        if (!ready(prefs)) {
            return null
        }

        val userEnabled = FramegenSettings.isUserEnabled(prefs)
        val regularEnabled = regularRequested(prefs, inputFps)
        val isFrayxelEngine = FramegenSettings.isFrayxelEngine(prefs)
        val adaptivePtsEnabled = userEnabled && isFrayxelEngine &&
            FramegenSettings.isAdaptivePtsEnabled(prefs)
        if (!regularEnabled && !adaptivePtsEnabled) {
            return null
        }

        if (!FramegenSettings.isCaptureResolutionSupported(width, height)) {
            LimeLog.warning(
                "Framegen disabled for ${width}x${height}: " +
                    "exceeds ${FramegenSettings.MAX_CAPTURE_PIXELS} pixels"
            )
            return null
        }

        val engine = FramegenSettings.engine(prefs)
        val isFrayxel = isFrayxelEngine
        val protocolHdrMode = if (inputHdrEnabled) {
            HdrModePolicy.toProtocolMode(inputHdrMode)
        } else {
            MoonBridge.HDR_MODE_SDR
        }
        if (isFrayxel && inputHdrEnabled && protocolHdrMode != MoonBridge.HDR_MODE_HDR10) {
            // Frayxel 实时接口只支持 SDR / scRGB / HDR10 PQ，HLG 无法正确编码。
            LimeLog.warning("Frayxel disabled for HLG HDR mode; select LSFG or SDR to use frame generation")
            return null
        }

        val dllPath = if (isFrayxel) {
            null
        } else {
            FramegenSettings.resolveLosslessDllPath(prefs) ?: return null
        }

        val targetFps = presentationFps(prefs, inputFps, displayRefreshHz)
        // Frayxel 按目标帧率/输入帧率分配每次输入的输出帧数；刷新率封顶后实际并发帧数远小于配置倍率，
        // 队列上限按有效输出比（向上取整）计算，避免为多余帧缓冲预占内存。
        val effectiveOutputsPerInput = if (isFrayxel && inputFps > 0) {
            ((targetFps + inputFps - 1) / inputFps)
                .coerceIn(1, FramegenSettings.MAX_FRAYXEL_MULTIPLIER)
        } else {
            FramegenSettings.DEFAULT_PRESENT_QUEUE_MAX
        }
        val configuredMultiplier = FramegenSettings.frayxelMultiplier(prefs)
        // 自适应非均匀插帧需要覆盖输入间隔抖动/偶发长间隔，直接使用 Frayxel 最大 6× 能力，
        // 避免 25/50ms 混合采集节奏下长间隔因单帧生成上限被截断。
        val effectiveMultiplier = if (adaptivePtsEnabled) {
            FramegenSettings.MAX_FRAYXEL_MULTIPLIER
        } else {
            configuredMultiplier
        }
        val presentQueueMaxBase = if (adaptivePtsEnabled) {
            FramegenSettings.MAX_FRAYXEL_MULTIPLIER
        } else {
            effectiveOutputsPerInput
        }

        return FramegenRuntimeConfig(
            engine = engine,
            losslessDllPath = dllPath,
            frayxelMultiplier = effectiveMultiplier,
            frayxelMode = FramegenSettings.frayxelMode(prefs),
            frayxelAsync = isFrayxel && FramegenSettings.frayxelAsync(prefs),
            upscaler = FramegenSettings.upscaler(prefs),
            inputFps = inputFps,
            presentationFps = targetFps,
            inputHdrEnabled = inputHdrEnabled,
            // Framegen carries static transfer characteristics only. HDR10+ therefore uses
            // the same PQ mode as HDR10 while dynamic metadata remains on the direct path.
            inputHdrMode = protocolHdrMode,
            inputHdrFullRange = inputHdrEnabled && inputHdrFullRange,
            adaptivePtsEnabled = adaptivePtsEnabled,
            pacingMode = if (isFrayxel) {
                FramegenSettings.pacingMode(prefs)
            } else {
                FramegenSettings.PACING_MODE_FIXED
            },
            inputJitterBufferFrames = if (isFrayxel) {
                FramegenSettings.inputJitterBufferFrames(prefs)
            } else {
                0
            },
            dynamicWindowSeconds = if (isFrayxel) {
                FramegenSettings.dynamicWindowSeconds(prefs)
            } else {
                FramegenSettings.DEFAULT_DYNAMIC_WINDOW_S
            },
            dynamicPercentile = if (isFrayxel) {
                FramegenSettings.dynamicPercentile(prefs)
            } else {
                FramegenSettings.DEFAULT_DYNAMIC_PERCENTILE
            },
            dynamicMaxDelayMs = if (isFrayxel) {
                FramegenSettings.dynamicMaxDelayMs(prefs)
            } else {
                FramegenSettings.DEFAULT_DYNAMIC_MAX_DELAY_MS
            },
            dynamicExtraDelayMs = if (isFrayxel) {
                FramegenSettings.dynamicExtraDelayMs(prefs)
            } else {
                FramegenSettings.DEFAULT_DYNAMIC_EXTRA_DELAY_MS
            },
            dynamicMinDelayMs = if (isFrayxel) {
                FramegenSettings.dynamicMinDelayMs(prefs)
            } else {
                FramegenSettings.DEFAULT_DYNAMIC_MIN_DELAY_MS
            },
            allowAdaptiveWithoutDoubling = adaptivePtsEnabled && !regularEnabled,
            internalWidth = FramegenSettings.resolveInternalWidth(prefs, width),
            outputScalePercent = FramegenSettings.outputScalePercent(prefs),
            presentMode = if (prefs.getBoolean(FramegenSettings.PREF_PRESENT_REAL_FIRST, false)) 1 else 0,
            slowFrameThresholdMs = prefs.getInt(
                FramegenSettings.PREF_SLOW_THRESHOLD_MS,
                FramegenSettings.DEFAULT_SLOW_THRESHOLD_MS
            ),
            presentQueueMax = maxOf(
                FramegenSettings.DEFAULT_PRESENT_QUEUE_MAX,
                presentQueueMaxBase
            ),
            cadenceBreakMs = FramegenSettings.cadenceBreakMs(prefs)
        )
    }

    private fun ready(prefs: SharedPreferences): Boolean =
        FramegenInterceptor.isAvailable() && FramegenSettings.isReadyForUser(prefs)

    private fun regularEnabled(prefs: SharedPreferences, inputFps: Int): Boolean =
        ready(prefs) && regularRequested(prefs, inputFps)

    private fun regularRequested(prefs: SharedPreferences, inputFps: Int): Boolean =
        FramegenSettings.isUserEnabled(prefs) && inputFps in 1..MAX_DOUBLING_INPUT_FPS
}
