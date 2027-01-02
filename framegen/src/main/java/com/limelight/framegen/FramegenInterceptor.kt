package com.limelight.framegen

import android.os.Build
import android.util.Log
import java.util.concurrent.atomic.AtomicLong

data class FramegenStats(
    val realFrames: Long,
    val interpolatedFrames: Long,
    val bypassFrames: Long,
    val realOnlyFrames: Long,
    val presenterDrops: Long,
    val fallbackFrames: Long,
    val queueDepth: Int,
    val outputFrameRate: Int,
    val inputFps: Float,
    val mode: Int,
    val lastLsfgWaitMs: Int,
    val lastBlitMs: Int
) {
    val presentedFrames: Long
        get() = realFrames + interpolatedFrames + bypassFrames + fallbackFrames

    val isGenerating: Boolean
        get() = interpolatedFrames > 0

    companion object {
        const val MODE_NORMAL = 0
        const val MODE_HIGH_INPUT_BYPASS = 1
        const val MODE_SLOW_COOLDOWN = 2
        const val MODE_CADENCE_RECOVER = 3
        const val MODE_CATCHUP = 4
    }
}

/**
 * Java entry point for the Android frame generation pipeline.
 *
 * The decoder can be redirected into an ImageReader, whose HardwareBuffer frames are
 * handed to native code for YUV conversion, LSFG frame generation, and presentation
 * back to the original SurfaceView. All public configuration methods are defensive:
 * unsupported devices or native failures fall back to the normal decoder path.
 */
data class FramegenLinkDiagSnapshot(
    val workerQueueMaxMs: Float,
    val workerQueueAvgMs: Float,
    val workerQueueSamples: Int,
    val gpuFenceMaxMs: Int,
    val gpuFenceLastMs: Int,
    val upscaleWaitMaxMs: Int,
    val upscaleWaitLastMs: Int,
)

class FramegenInterceptor {
    /** Verify that the framegen native library is present and callable. */
    fun selfTest(): String {
        if (!isAvailable()) {
            return "unavailable (sdk=${Build.VERSION.SDK_INT}, abi=${Build.SUPPORTED_ABIS.joinToString()})"
        }
        return try {
            nativeSelfTest()
        } catch (t: UnsatisfiedLinkError) {
            Log.e(TAG, "native lib not loaded", t)
            "missing-native"
        }
    }

    /** Validate that the user-provided Lossless.dll can be parsed and translated. */
    fun probeLosslessDll(dllPath: String): String {
        if (!isAvailable()) {
            return "unavailable (sdk=${Build.VERSION.SDK_INT}, abi=${Build.SUPPORTED_ABIS.joinToString()})"
        }
        return try {
            nativeProbeLosslessDll(dllPath)
        } catch (t: UnsatisfiedLinkError) {
            Log.e(TAG, "native probe missing", t)
            "missing-native"
        } catch (t: Throwable) {
            Log.e(TAG, "native probe failed", t)
            "probe-exception: ${t.message ?: t.javaClass.simpleName}"
        }
    }

    // Native entry points mirrored by framegen/src/main/cpp/jni_bridge.cpp.
    private external fun nativeSelfTest(): String
    private external fun nativeProbeLosslessDll(dllPath: String): String

    companion object {
        private const val TAG = "Framegen"

        @Volatile
        private var libLoaded: Boolean = false

        private val diagWorkerQueueMaxNs = AtomicLong(0)
        private val diagWorkerQueueSumNs = AtomicLong(0)
        private val diagWorkerQueueSamples = AtomicLong(0)

        /** 记录回调入队到 worker 开始处理的队列延迟（ns），供每秒链路诊断读取窗口峰值/均值。 */
        @JvmStatic
        fun recordWorkerQueueDelayNs(delayNs: Long) {
            val v = delayNs.coerceAtLeast(0L)
            diagWorkerQueueSumNs.addAndGet(v)
            diagWorkerQueueSamples.incrementAndGet()
            var cur = diagWorkerQueueMaxNs.get()
            while (v > cur && !diagWorkerQueueMaxNs.compareAndSet(cur, v)) {
                cur = diagWorkerQueueMaxNs.get()
            }
        }

        init {
            try {
                System.loadLibrary("moonlight-framegen")
                libLoaded = true
            } catch (t: UnsatisfiedLinkError) {
                Log.w(TAG, "libmoonlight-framegen.so is not loaded; framegen unavailable: ${t.message}")
                libLoaded = false
            }
        }

        @JvmStatic
        fun isAvailable(): Boolean {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return false
            if (Build.SUPPORTED_64_BIT_ABIS.none { it == "arm64-v8a" }) return false
            return libLoaded
        }

        @JvmStatic
        fun configureLosslessDllPath(dllPath: String?) {
            if (!isAvailable() || dllPath.isNullOrBlank()) return
            try {
                nativeSetLosslessDllPath(dllPath)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure Lossless.dll path", t)
            }
        }

        @JvmStatic
        fun configureEngine(
            engine: String?,
            frayxelMultiplier: Int,
            frayxelMode: Int,
            frayxelAsync: Boolean = false
        ) {
            if (!isAvailable()) return
            try {
                nativeSetEngineConfig(
                    if (engine == "frayxel") 1 else 0,
                    frayxelMultiplier.coerceIn(2, 6),
                    frayxelMode.coerceIn(0, 2),
                    frayxelAsync
                )
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen engine", t)
            }
        }

        @JvmStatic
        fun configureUpscaler(upscaler: String?) {
            if (!isAvailable()) return
            try {
                nativeSetUpscaler(if (upscaler == "sgsr") 1 else 0)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen upscaler", t)
            }
        }

        @JvmStatic
        fun configureOutputScale(percent: Int) {
            if (!isAvailable()) return
            try {
                nativeSetOutputScalePercent(percent.coerceIn(100, 200))

            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen output scale", t)
            }
        }

        @JvmStatic
        fun configureHdrMode(mode: Int, fullRange: Boolean) {
            if (!isAvailable()) return
            try {
                nativeSetHdrMode(mode.coerceIn(0, 2), fullRange)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen HDR mode", t)
            }
        }

        @JvmStatic
        fun configureOutputFrameRate(fps: Int) {
            if (!isAvailable()) return
            try {
                nativeSetOutputFrameRate(fps.coerceAtLeast(0))
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen output FPS", t)
            }
        }

        @JvmStatic
        fun configureAdaptivePts(enabled: Boolean) {
            if (!isAvailable()) return
            try {
                nativeSetAdaptivePtsEnabled(enabled)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure adaptive PTS frame generation", t)
            }
        }

        @JvmStatic
        fun configureInputJitterBuffer(frames: Int) {
            if (!isAvailable()) return
            try {
                nativeSetInputJitterBuffer(frames.coerceIn(0, 2))
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure input jitter buffer", t)
            }
        }

        /** 插帧节奏控制：mode 0=固定延迟，1=动态延迟（max(minDelay, 抖动分位 + 额外延迟)）。 */
        @JvmStatic
        fun configureFramegenPacing(
            pacingMode: String?,
            windowSeconds: Int,
            percentile: Int,
            maxDelayMs: Int,
            extraDelayMs: Int = 5,
            minDelayMs: Int = 0
        ) {
            if (!isAvailable()) return
            try {
                nativeSetFramegenPacing(
                    if (pacingMode == "dynamic") 1 else 0,
                    windowSeconds.coerceIn(0, 300),
                    percentile.coerceIn(0, 100),
                    maxDelayMs.coerceIn(0, 1000),
                    extraDelayMs.coerceIn(0, 1000),
                    minDelayMs.coerceIn(0, 1000)
                )
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen pacing", t)
            }
        }

        @JvmStatic
        fun configureTuning(
            internalWidth: Int,
            presentMode: Int,
            slowLsfgThresholdMs: Int,
            presentQueueMax: Int,
            allowHighInputBypass: Boolean = false,
            cadenceBreakMs: Int = 60
        ) {
            if (!isAvailable()) return
            try {
                nativeSetTuningConfig(
                    internalWidth.coerceIn(0, 3840),
                    if (presentMode == 1) 1 else 0,
                    slowLsfgThresholdMs.coerceIn(0, 100),
                    presentQueueMax.coerceIn(1, 12),
                    allowHighInputBypass,
                    cadenceBreakMs.coerceIn(0, 240)
                )
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen tuning", t)
            }
        }

        @JvmStatic
        @JvmOverloads
        fun configureOutputSurface(
            surface: android.view.Surface?,
            viewWidth: Int = 0,
            viewHeight: Int = 0
        ) {
            if (!isAvailable()) return
            try {
                nativeSetOutputSurface(surface, viewWidth, viewHeight)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to configure framegen output surface", t)
            }
        }

        @JvmStatic
        fun prewarmContext(width: Int, height: Int): Boolean {
            if (!isAvailable()) return false
            return try {
                nativePrewarmContext(width, height)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to prewarm framegen context", t)
                false
            }
        }

        /** Vulkan/Surface PyroWave decoder entry points. HDR mode 1 is static HDR10/PQ. */
        @JvmStatic
        fun isPyrowaveAvailableFor(width: Int, height: Int, hdrMode: Int): Boolean {
            if (!isAvailable()) return false
            return try {
                nativePyrowaveIsAvailableFor(width, height, hdrMode)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to probe PyroWave Vulkan decoder", t)
                false
            }
        }

        @JvmStatic
        fun createPyrowaveDecoder(width: Int, height: Int, hdrMode: Int, fullRange: Boolean,
                                  dynamicHdrFormat: Int = 0): Long {
            if (!isAvailable()) return 0L
            return try {
                nativePyrowaveCreate(width, height, hdrMode, fullRange, dynamicHdrFormat)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to create PyroWave Vulkan decoder", t)
                0L
            }
        }

        @JvmStatic
        fun setPyrowaveDecoderSurface(handle: Long, surface: android.view.Surface?): Boolean {
            if (!isAvailable() || handle == 0L) return false
            try {
                return nativePyrowaveSetSurface(handle, surface)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to bind PyroWave Vulkan decoder Surface", t)
                return false
            }
        }

        /** Apply Sunshine SS_HDR_METADATA to the Vulkan presentation swapchain. */
        @JvmStatic
        fun setPyrowaveDecoderHdrMetadata(handle: Long, enabled: Boolean, metadata: ByteArray?): Boolean {
            if (!isAvailable() || handle == 0L) return false
            return try {
                nativePyrowaveSetHdrMetadata(handle, enabled, metadata)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to update PyroWave HDR metadata", t)
                false
            }
        }

        @JvmStatic
        fun setPyrowaveDecoderDynamicHdr(handle: Long, format: Int, targetPeakNits: Float): Boolean {
            if (!isAvailable() || handle == 0L) return false
            return try {
                nativePyrowaveSetDynamicHdr(handle, format, targetPeakNits)
            } catch (error: LinkageError) {
                Log.e(TAG, "PyroWave dynamic HDR configuration failed", error)
                false
            }
        }

        @JvmStatic
        fun submitPyrowaveDecoder(handle: Long, data: ByteArray, length: Int, metadata: ByteArray? = null): Int {
            if (!isAvailable() || handle == 0L) return -1
            return try {
                nativePyrowaveSubmit(handle, data, length, metadata)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to submit PyroWave Vulkan frame", t)
                -1
            }
        }

        @JvmStatic
        fun getPyrowaveDecoderTimings(handle: Long): Long {
            if (!isAvailable() || handle == 0L) return 0L
            return try {
                nativePyrowaveGetLastTimings(handle)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to read PyroWave Vulkan timings", t)
                0L
            }
        }

        @JvmStatic
        fun destroyPyrowaveDecoder(handle: Long) {
            if (!isAvailable() || handle == 0L) return
            try {
                nativePyrowaveDestroy(handle)
            } catch (t: Throwable) {
                Log.w(TAG, "failed to destroy PyroWave Vulkan decoder", t)
            }
        }

        /**
         * Hand a decoded HardwareBuffer frame to native code. The native side does not
         * retain this Java-owned buffer beyond the call; FramegenCapture closes the Image.
         */
        @JvmStatic
        external fun nativeOnFrameAvailable(
            hwBuffer: android.hardware.HardwareBuffer,
            width: Int,
            height: Int,
            format: Int,
            timestampNs: Long,
            observedInputFps: Float,
            sessionId: Long
        ): Long

        @JvmStatic
        external fun nativeResetFrameCounter(sessionId: Long)

        @JvmStatic
        fun getStats(): FramegenStats? {
            if (!isAvailable()) return null
            return try {
                nativeGetStats().toFramegenStats()
            } catch (t: Throwable) {
                Log.w(TAG, "failed to read framegen stats", t)
                null
            }
        }

        /** 读取并清零自上次调用以来的 worker 队列延迟与 GPU 等待窗口统计。 */
        @JvmStatic
        fun getLinkDiagSnapshot(): FramegenLinkDiagSnapshot? {
            if (!isAvailable()) return null
            return try {
                val native = nativeGetDiagStats()
                val samples = diagWorkerQueueSamples.getAndSet(0L)
                val sumNs = diagWorkerQueueSumNs.getAndSet(0L)
                val maxNs = diagWorkerQueueMaxNs.getAndSet(0L)
                FramegenLinkDiagSnapshot(
                    workerQueueMaxMs = maxNs / 1_000_000f,
                    workerQueueAvgMs = if (samples > 0L) sumNs.toFloat() / samples / 1_000_000f else 0f,
                    workerQueueSamples = samples.toInt(),
                    gpuFenceMaxMs = if (native.size > 0) native[0].toInt() else 0,
                    gpuFenceLastMs = if (native.size > 1) native[1].toInt() else 0,
                    upscaleWaitMaxMs = if (native.size > 2) native[2].toInt() else 0,
                    upscaleWaitLastMs = if (native.size > 3) native[3].toInt() else 0,
                )
            } catch (t: Throwable) {
                Log.w(TAG, "failed to read framegen link diag", t)
                null
            }
        }

        @JvmStatic
        private external fun nativePrewarmContext(width: Int, height: Int): Boolean

        @JvmStatic
        private external fun nativeGetStats(): LongArray

        @JvmStatic
        private external fun nativeGetDiagStats(): LongArray

        @JvmStatic
        private external fun nativeSetLosslessDllPath(dllPath: String)

        @JvmStatic
        private external fun nativeSetEngineConfig(
            engine: Int,
            frayxelMultiplier: Int,
            frayxelMode: Int,
            frayxelAsync: Boolean
        )

        @JvmStatic
        private external fun nativeSetUpscaler(upscaler: Int)

        @JvmStatic
        private external fun nativeSetOutputScalePercent(percent: Int)

        @JvmStatic
        private external fun nativeSetHdrMode(mode: Int, fullRange: Boolean)

        @JvmStatic
        private external fun nativeSetOutputFrameRate(fps: Int)

        @JvmStatic
        private external fun nativeSetAdaptivePtsEnabled(enabled: Boolean)

        @JvmStatic
        private external fun nativeSetInputJitterBuffer(frames: Int)

        @JvmStatic
        private external fun nativeSetFramegenPacing(
            mode: Int,
            windowSeconds: Int,
            percentile: Int,
            maxDelayMs: Int,
            extraDelayMs: Int,
            minDelayMs: Int
        )

        @JvmStatic
        private external fun nativeSetTuningConfig(
            internalWidth: Int,
            presentMode: Int,
            slowLsfgThresholdMs: Int,
            presentQueueMax: Int,
            allowHighInputBypass: Boolean,
            cadenceBreakMs: Int
        )

        @JvmStatic
        private external fun nativeSetOutputSurface(
            surface: android.view.Surface?,
            viewWidth: Int,
            viewHeight: Int
        )

        @JvmStatic
        private external fun nativePyrowaveIsAvailableFor(width: Int, height: Int, hdrMode: Int): Boolean

        @JvmStatic
        private external fun nativePyrowaveCreate(width: Int, height: Int, hdrMode: Int,
                                                  fullRange: Boolean, dynamicHdrFormat: Int): Long

        @JvmStatic
        private external fun nativePyrowaveSetSurface(handle: Long, surface: android.view.Surface?): Boolean

        @JvmStatic
        private external fun nativePyrowaveSetHdrMetadata(handle: Long, enabled: Boolean, metadata: ByteArray?): Boolean

        @JvmStatic
        private external fun nativePyrowaveSetDynamicHdr(handle: Long, format: Int, targetPeakNits: Float): Boolean

        @JvmStatic
        private external fun nativePyrowaveSubmit(handle: Long, data: ByteArray, length: Int, metadata: ByteArray?): Int

        @JvmStatic
        private external fun nativePyrowaveGetLastTimings(handle: Long): Long

        @JvmStatic
        private external fun nativePyrowaveDestroy(handle: Long)

        private fun LongArray.toFramegenStats(): FramegenStats? {
            if (size < 12) return null
            return FramegenStats(
                realFrames = this[0],
                interpolatedFrames = this[1],
                bypassFrames = this[2],
                realOnlyFrames = this[3],
                presenterDrops = this[4],
                fallbackFrames = this[5],
                queueDepth = this[6].toInt(),
                outputFrameRate = this[7].toInt(),
                inputFps = this[8].toFloat() / 10f,
                mode = this[9].toInt(),
                lastLsfgWaitMs = this[10].toInt(),
                lastBlitMs = this[11].toInt()
            )
        }
    }
}
