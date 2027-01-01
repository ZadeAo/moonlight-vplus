package com.limelight.framegen

import android.graphics.ImageFormat
import android.hardware.HardwareBuffer
import android.media.Image
import android.media.ImageReader
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Process
import android.os.SystemClock
import android.util.Log
import android.view.Surface
import java.util.ArrayDeque
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * MediaCodec output capture for frame generation.
 *
 * ImageReader callbacks only acquire decoded AHardwareBuffers. The native LSFG
 * pipeline runs on a dedicated worker thread. If a new decoded frame arrives
 * while native is busy, keep a single latest pending frame instead of dropping
 * it immediately. This absorbs decoder output bursts without adding an
 * unbounded latency queue.
 */
class FramegenCapture private constructor(
    private val reader: ImageReader,
    private val callbackThread: HandlerThread,
    private val workerThread: HandlerThread,
    private val released: AtomicBoolean,
    private val releasePendingFrames: () -> Unit,
    val sessionId: Long,
) {

    val surface: Surface = reader.surface

    fun release() {
        if (!released.compareAndSet(false, true)) return
        try {
            reader.setOnImageAvailableListener(null, null)
            releasePendingFrames()
            reader.close()
        } catch (t: Throwable) {
            Log.w(TAG, "ImageReader.close failed: ${t.message}")
        }
        callbackThread.quitSafely()
        workerThread.quitSafely()
        Log.i(TAG, "FramegenCapture released")
    }

    companion object {
        private const val TAG = "Framegen"
        // 解码器可能因网络突发一次交付多帧，预留足够的 Image buffer 并配上有界输入队列，
        // 避免 acquireLatestImage() 静默丢弃中间帧导致 cadence break/重锚。
        // 必须满足 MAX_IMAGES > MAX_PENDING_FRAMES + 1（worker 正在处理 1 帧 + 本地待入队帧），
        // 否则循环内 acquireNextImage() 会抛 "maxImages has already been acquired"，
        // 导致队列中已就绪的帧失去后续回调、画面冻结。
        private const val MAX_IMAGES = 6
        private const val MAX_PENDING_FRAMES = 4
        private val nextSessionId = AtomicLong(0)

        @JvmStatic
        @JvmOverloads
        fun create(
            width: Int,
            height: Int,
            resetNativePipeline: Boolean = true
        ): FramegenCapture? {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
                Log.w(TAG, "FramegenCapture requires API 29+, current=${Build.VERSION.SDK_INT}")
                return null
            }

            val usage = HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE
            val reader = try {
                ImageReader.newInstance(
                    width,
                    height,
                    ImageFormat.PRIVATE,
                    MAX_IMAGES,
                    usage
                )
            } catch (t: Throwable) {
                Log.e(TAG, "ImageReader.newInstance ${width}x${height} failed: ${t.message}", t)
                return null
            }

            val sessionId = nextSessionId.incrementAndGet()
            val callbackThread = HandlerThread(
                "FramegenCapture",
                Process.THREAD_PRIORITY_DISPLAY
            ).apply { start() }
            val callbackHandler = Handler(callbackThread.looper)
            val workerThread = HandlerThread(
                "FramegenRender",
                Process.THREAD_PRIORITY_DISPLAY
            ).apply { start() }
            val workerHandler = Handler(workerThread.looper)
            val released = AtomicBoolean(false)
            val processing = AtomicBoolean(false)
            val pendingLock = Object()
            val pendingFrames = ArrayDeque<CapturedFrame>()
            var queuedWhileBusy = 0L
            var droppedWhileBusy = 0L
            var lastImageTimestampNs = 0L
            var observedInputFps = 0f
            var processedByWorker = 0L

            if (resetNativePipeline) {
                FramegenInterceptor.nativeResetFrameCounter(sessionId)
            }
            Log.i(
                TAG,
                "FramegenCapture created ${width}x${height} session=$sessionId maxImages=$MAX_IMAGES " +
                    "usage=0x${usage.toString(16)}"
            )

            fun closePendingFrames() {
                val frames = synchronized(pendingLock) {
                    val copy = ArrayList<CapturedFrame>(pendingFrames.size)
                    while (pendingFrames.isNotEmpty()) {
                        copy.add(pendingFrames.removeFirst())
                    }
                    copy
                }
                for (pending in frames) {
                    try {
                        pending.image.close()
                    } catch (_: Throwable) {
                    }
                }
            }

            fun drainFramesOnWorker(firstFrame: CapturedFrame) {
                var frame: CapturedFrame? = firstFrame
                while (frame != null) {
                    val current = frame
                    val image = current.image
                    val workerStartNs = SystemClock.elapsedRealtimeNanos()
                    val queueDelayNs = (workerStartNs - current.enqueueNs).coerceAtLeast(0L)
                    val queueDelayMs = queueDelayNs / 1_000_000L
                    FramegenInterceptor.recordWorkerQueueDelayNs(queueDelayNs)

                    try {
                        if (!released.get()) {
                            val hb = try {
                                image.hardwareBuffer
                            } catch (t: IllegalStateException) {
                                Log.w(TAG, "Framegen image already closed before worker read buffer: ${t.message}")
                                null
                            }
                            if (hb == null) {
                                Log.w(TAG, "Image.hardwareBuffer == null")
                            } else {
                                try {
                                    val nativeStartNs = SystemClock.elapsedRealtimeNanos()
                                    val cnt = FramegenInterceptor.nativeOnFrameAvailable(
                                        hb,
                                        current.width,
                                        current.height,
                                        current.format,
                                        current.timestampNs,
                                        current.observedInputFps,
                                        sessionId
                                    )
                                    val nativeElapsedMs =
                                        (SystemClock.elapsedRealtimeNanos() - nativeStartNs) / 1_000_000L

                                    processedByWorker += 1L
                                    if (processedByWorker == 1L ||
                                        processedByWorker % 120L == 0L ||
                                        nativeElapsedMs >= 16L ||
                                        queueDelayMs >= 8L
                                    ) {
                                        Log.i(
                                            TAG,
                                            "Framegen worker timing processed=$processedByWorker " +
                                                "native=${nativeElapsedMs}ms queue=${queueDelayMs}ms " +
                                                "observedFps=${"%.1f".format(current.observedInputFps)}"
                                        )
                                    }
                                    if (cnt == 1L) {
                                        Log.i(TAG, "First frame AHB received (${current.width}x${current.height})")
                                    }
                                } finally {
                                    hb.close()
                                }
                            }
                        }
                    } finally {
                        try {
                            image.close()
                        } catch (_: Throwable) {
                        }
                    }

                    frame = synchronized(pendingLock) {
                        if (released.get()) {
                            processing.set(false)
                            null
                        } else if (pendingFrames.isEmpty()) {
                            processing.set(false)
                            null
                        } else {
                            pendingFrames.removeFirst()
                        }
                    }
                    if (frame == null && released.get()) {
                        closePendingFrames()
                    }
                }
            }

            reader.setOnImageAvailableListener({ r ->
                if (released.get()) return@setOnImageAvailableListener

                // 按顺序排空所有已就绪帧：acquireLatestImage() 在网络突发时会静默丢弃旧帧，
                // 造成原生侧 PTS 出现 60~135ms 缺口并触发 cadence break/重置。
                while (!released.get()) {
                    val image = try {
                        r.acquireNextImage()
                    } catch (t: Throwable) {
                        Log.w(TAG, "acquireNextImage failed: ${t.message}")
                        null
                    } ?: break

                    if (released.get()) {
                        image.close()
                        break
                    }

                    val frameWidth: Int
                    val frameHeight: Int
                    val frameFormat: Int
                    val timestampNs: Long
                    try {
                        frameWidth = image.width
                        frameHeight = image.height
                        frameFormat = image.format
                        timestampNs = image.timestamp
                    } catch (t: IllegalStateException) {
                        Log.w(TAG, "Framegen image closed before metadata capture: ${t.message}")
                        try {
                            image.close()
                        } catch (_: Throwable) {
                        }
                        continue
                    }
                    if (timestampNs > 0L && lastImageTimestampNs > 0L && timestampNs > lastImageTimestampNs) {
                        val deltaNs = timestampNs - lastImageTimestampNs
                        if (deltaNs in 1_000_000L..250_000_000L) {
                            val instantFps = (1_000_000_000.0 / deltaNs).toFloat()
                            observedInputFps = if (observedInputFps <= 0f) {
                                instantFps
                            } else {
                                (observedInputFps * 0.88f) + (instantFps * 0.12f)
                            }
                        }
                    }
                    if (timestampNs > 0L) {
                        lastImageTimestampNs = timestampNs
                    }

                    val frame = CapturedFrame(
                        image = image,
                        width = frameWidth,
                        height = frameHeight,
                        format = frameFormat,
                        timestampNs = timestampNs,
                        observedInputFps = observedInputFps,
                        enqueueNs = SystemClock.elapsedRealtimeNanos()
                    )

                    var dropped: CapturedFrame? = null
                    var queueDepth = 0
                    synchronized(pendingLock) {
                        if (pendingFrames.size >= MAX_PENDING_FRAMES) {
                            dropped = pendingFrames.removeFirst()
                            droppedWhileBusy += 1L
                        }
                        pendingFrames.addLast(frame)
                        queuedWhileBusy += 1L
                        queueDepth = pendingFrames.size
                    }
                    dropped?.let { old ->
                        try {
                            old.image.close()
                        } catch (_: Throwable) {
                        }
                        if (droppedWhileBusy == 1L || droppedWhileBusy % 120L == 0L) {
                            Log.w(
                                TAG,
                                "Framegen input queue full; dropped oldest ts=${old.timestampNs} " +
                                    "queue=$queueDepth totalDropped=$droppedWhileBusy"
                            )
                        }
                    }
                    if (queuedWhileBusy == 1L || queuedWhileBusy % 120L == 0L) {
                        Log.i(
                            TAG,
                            "Framegen input queued count=$queuedWhileBusy depth=$queueDepth " +
                                "dropped=$droppedWhileBusy"
                        )
                    }
                }

                if (released.get()) return@setOnImageAvailableListener
                if (!processing.compareAndSet(false, true)) return@setOnImageAvailableListener
                val first = synchronized(pendingLock) {
                    if (pendingFrames.isEmpty()) {
                        processing.set(false)
                        null
                    } else {
                        pendingFrames.removeFirst()
                    }
                } ?: return@setOnImageAvailableListener

                val posted = workerHandler.post {
                    drainFramesOnWorker(first)
                }
                if (!posted) {
                    try {
                        first.image.close()
                    } catch (_: Throwable) {
                    }
                    processing.set(false)
                    closePendingFrames()
                }
            }, callbackHandler)

            return FramegenCapture(
                reader,
                callbackThread,
                workerThread,
                released,
                ::closePendingFrames,
                sessionId
            )
        }

        private data class CapturedFrame(
            val image: Image,
            val width: Int,
            val height: Int,
            val format: Int,
            val timestampNs: Long,
            val observedInputFps: Float,
            val enqueueNs: Long,
        )
    }
}
