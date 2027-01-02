package com.limelight.binding.audio

import com.limelight.LimeLog
import com.limelight.nvstream.av.audio.AudioRenderer
import com.limelight.nvstream.jni.MoonBridge
import java.util.ArrayDeque
import kotlin.math.max
import kotlin.math.min

/**
 * 音频动态延迟抗抖缓冲。
 *
 * 算法与视频插帧侧共用 moonlight-core 中的 native DynamicJitterDelay（窗口内晚到抖动分位值 +
 * 额外延迟），参数由音频设置独立提供。仅当用户选择动态延迟模式时由 [SmartAudioRenderer] 启用，
 * 低延迟模式仍走原有直通路径。
 *
 * 行为要点：
 * - 生产端（native 音频解码线程）只做拷贝/入队并更新目标延迟，立即返回，避免阻塞解码回调；
 * - 消费线程按实时节奏把块写入下游 AudioRenderer，目标延迟 = 估算延迟；
 * - 欠载/追加缓冲时输出淡出静音再重新预缓冲，恢复时淡入，避免硬切造成的爆音；
 * - 缓冲超出目标时按限速丢弃最旧帧并淡入衔接，避免延迟无限增长；
 * - AC3/E-AC3 等编码直通帧无法合成有效静音，只做排队与限速丢弃，不注入静音块。
 */
class AudioDynamicJitterBuffer(
    private val delegate: AudioRenderer,
    private val windowSeconds: Int,
    private val percentile: Int,
    private val maxDelayMs: Int,
    private val extraDelayMs: Int,
    private val minDelayMs: Int
) {
    private class Chunk(
        val pcm: ShortArray?,
        val encoded: ByteArray?,
        val durationNs: Long
    )

    private val lock = java.lang.Object()
    private val queue = ArrayDeque<Chunk>()
    private var queuedDurationNs = 0L

    private var sampleRate = 0
    private var channelCount = 0
    private var samplesPerFrame = 0
    private var pcmPath = false
    private var nominalDurationNs = 5_000_000L
    private var fadeFrames = 1
    private var configured = false

    private var estimatorHandle = 0L
    private var targetDelayNs = 0L
    private var maxQueueDurationNs = 2_000_000_000L

    @Volatile
    private var lastSamples: ShortArray? = null
    private var pendingDiscontinuity = true
    private var started = false
    private var nextDeadlineNs = 0L
    private var nextDropAllowedNs = 0L

    @Volatile
    private var running = false
    @Volatile
    private var paused = false
    private var thread: Thread? = null

    fun configure(
        audioConfiguration: MoonBridge.AudioConfiguration,
        sampleRate: Int,
        samplesPerFrame: Int,
        codec: Int
    ) {
        synchronized(lock) {
            this.sampleRate = max(1, sampleRate)
            this.channelCount = max(1, audioConfiguration.channelCount)
            this.samplesPerFrame = max(1, samplesPerFrame)
            this.nominalDurationNs = max(
                1_000_000L,
                this.samplesPerFrame * 1_000_000_000L / this.sampleRate
            )
            // Opus 解码 PCM 与 PCM_S16 直通均可做采样级淡入淡出；AC3/E-AC3 仅排队。
            this.pcmPath = codec == MoonBridge.AUDIO_CODEC_OPUS ||
                codec == MoonBridge.AUDIO_CODEC_PCM_S16
            this.fadeFrames = max(1, this.sampleRate / 1000)
            this.maxQueueDurationNs = max(
                2_000_000_000L,
                (max(
                    maxDelayMs.coerceIn(0, 1000),
                    minDelayMs.coerceIn(0, 1000)
                ) + extraDelayMs.coerceIn(0, 1000)) * 2_000_000L
            )
            if (estimatorHandle == 0L) {
                estimatorHandle = MoonBridge.nativeAudioJitterCreate()
            }
            configured = true
            resetPlaybackLocked()
        }
    }

    fun start() {
        synchronized(lock) {
            if (!configured) return
            paused = false
            ensureThreadLocked()
            lock.notifyAll()
        }
    }

    fun pause() {
        synchronized(lock) {
            paused = true
            resetPlaybackLocked()
            lock.notifyAll()
        }
    }

    fun resume() {
        synchronized(lock) {
            if (!configured) return
            resetPlaybackLocked()
            paused = false
            ensureThreadLocked()
            lock.notifyAll()
        }
    }

    fun stop() {
        synchronized(lock) {
            resetPlaybackLocked()
            lock.notifyAll()
        }
    }

    fun release() {
        val oldThread: Thread?
        val oldHandle: Long
        synchronized(lock) {
            running = false
            paused = false
            queue.clear()
            queuedDurationNs = 0L
            oldThread = thread
            thread = null
            oldHandle = estimatorHandle
            estimatorHandle = 0L
            configured = false
            lock.notifyAll()
        }
        try {
            oldThread?.join(1000)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        if (oldHandle != 0L) {
            try {
                MoonBridge.nativeAudioJitterDestroy(oldHandle)
            } catch (t: Throwable) {
                LimeLog.warning("AudioJitterBuffer destroy failed: ${t.message}")
            }
        }
    }

    fun playDecodedAudio(audioData: ShortArray) {
        synchronized(lock) {
            if (!configured || paused) return
            val channels = max(1, channelCount)
            val frames = audioData.size / channels
            if (frames <= 0) return
            val copy = audioData.copyOf()
            val durationNs = max(
                1_000_000L,
                frames * 1_000_000_000L / max(1, sampleRate)
            )
            val nowNs = System.nanoTime()
            updateEstimatorLocked(nowNs)
            enqueueLocked(Chunk(copy, null, durationNs))
            ensureThreadLocked()
            lock.notifyAll()
        }
    }

    fun playEncodedAudio(audioData: ByteArray, length: Int) {
        if (length <= 0) return
        synchronized(lock) {
            if (!configured || paused) return
            val nowNs = System.nanoTime()
            updateEstimatorLocked(nowNs)
            if (pcmPath) {
                // PCM_S16 直通：原始小端 16bit 字节流转为 short 数组，复用 PCM 淡入淡出与静音补偿。
                val channels = max(1, channelCount)
                val sampleCount = min(length, audioData.size) / 2
                val samples = ShortArray(sampleCount)
                var i = 0
                while (i < sampleCount) {
                    val lo = audioData[i * 2].toInt() and 0xFF
                    val hi = audioData[i * 2 + 1].toInt()
                    samples[i] = ((hi shl 8) or lo).toShort()
                    i++
                }
                val frames = sampleCount / channels
                if (frames <= 0) return
                val durationNs = max(
                    1_000_000L,
                    frames * 1_000_000_000L / max(1, sampleRate)
                )
                enqueueLocked(Chunk(samples, null, durationNs))
            } else {
                val copy = audioData.copyOf(min(length, audioData.size))
                enqueueLocked(Chunk(null, copy, nominalDurationNs))
            }
            ensureThreadLocked()
            lock.notifyAll()
        }
    }

    private fun ensureThreadLocked() {
        if (running) return
        running = true
        val worker = Thread({ runLoop() }, "AudioJitterBuffer")
        worker.isDaemon = true
        thread = worker
        worker.start()
    }

    private fun resetPlaybackLocked() {
        queue.clear()
        queuedDurationNs = 0L
        started = false
        nextDeadlineNs = 0L
        nextDropAllowedNs = 0L
        pendingDiscontinuity = true
        lastSamples = null
        targetDelayNs = maxOf(minDelayNs(), extraDelayNs())
        if (estimatorHandle != 0L) {
            try {
                MoonBridge.nativeAudioJitterReset(estimatorHandle)
            } catch (_: Throwable) {
            }
        }
    }

    private fun extraDelayNs(): Long =
        extraDelayMs.coerceIn(0, 1000).toLong() * 1_000_000L

    private fun minDelayNs(): Long =
        minDelayMs.coerceIn(0, 1000).toLong() * 1_000_000L

    private fun updateEstimatorLocked(nowNs: Long) {
        if (estimatorHandle == 0L) {
            targetDelayNs = maxOf(minDelayNs(), extraDelayNs())
            return
        }
        try {
            val delay = MoonBridge.nativeAudioJitterUpdate(
                estimatorHandle,
                nowNs,
                nominalDurationNs,
                windowSeconds.coerceIn(0, 300),
                percentile.coerceIn(0, 100),
                maxDelayMs.coerceIn(0, 1000),
                extraDelayMs.coerceIn(0, 1000),
                minDelayMs.coerceIn(0, 1000)
            )
            targetDelayNs = delay.coerceIn(0L, 2_000_000_000L)
        } catch (t: Throwable) {
            LimeLog.warning("AudioJitterBuffer estimator failed: ${t.message}")
            targetDelayNs = maxOf(minDelayNs(), extraDelayNs())
        }
    }

    private fun enqueueLocked(chunk: Chunk) {
        queue.addLast(chunk)
        queuedDurationNs += chunk.durationNs
        while (queuedDurationNs > maxQueueDurationNs && queue.size > 1) {
            val dropped = queue.removeFirst()
            queuedDurationNs -= dropped.durationNs
            pendingDiscontinuity = true
        }
    }

    private fun runLoop() {
        while (running) {
            var action = 0
            var chunk: Chunk? = null
            var fadeIn = false
            var waitMs = 20L
            var waitNsPart = 0
            var exitLoop = false
            synchronized(lock) {
                if (!running) {
                    exitLoop = true
                } else if (paused || !configured) {
                    waitMs = 0
                    waitNsPart = 0
                } else {
                    val now = System.nanoTime()
                    if (!started) {
                        val head = queue.peekFirst()
                        if (head != null) {
                            val required = max(targetDelayNs, head.durationNs)
                            if (queuedDurationNs >= required || targetDelayNs <= 0L) {
                                started = true
                                nextDeadlineNs = now
                            }
                        }
                        if (!started) {
                            waitMs = 10
                            waitNsPart = 0
                        }
                    }
                    if (started) {
                        val target = targetDelayNs
                        val depth = queuedDurationNs
                        val slot = nominalDurationNs
                        val excess = depth - target
                        if (excess > 100_000_000L) {
                            // 突发积压严重超过目标：一次丢弃过旧帧到目标附近（仅淡入一次），
                            // 避免延迟长期偏高，也避免逐块硬切。
                            while (queuedDurationNs > target + 20_000_000L && queue.size > 1) {
                                val dropped = queue.removeFirst()
                                queuedDurationNs -= dropped.durationNs
                                pendingDiscontinuity = true
                            }
                            waitMs = 0
                            waitNsPart = 200_000
                        } else if (excess > max(2 * slot, 15_000_000L) && now >= nextDropAllowedNs) {
                            // 轻度超量：按 300ms 间隔最多丢一块，防止目标波动导致频繁跳帧。
                            val dropped = queue.removeFirst()
                            queuedDurationNs -= dropped.durationNs
                            pendingDiscontinuity = true
                            nextDropAllowedNs = now + 300_000_000L
                            waitMs = 0
                            waitNsPart = 200_000
                        } else if (now < nextDeadlineNs) {
                            val remaining = nextDeadlineNs - now
                            waitMs = remaining / 1_000_000L
                            waitNsPart = (remaining % 1_000_000L).toInt()
                            if (waitMs == 0L && waitNsPart == 0) {
                                waitMs = 1
                            }
                        } else if (queue.isEmpty()) {
                            // 真正欠载：淡出静音并重新预缓冲到当前目标延迟。
                            action = 1
                            started = false
                            pendingDiscontinuity = true
                            nextDeadlineNs = now
                        } else {
                            val next = queue.removeFirst()
                            queuedDurationNs -= next.durationNs
                            val advanced = nextDeadlineNs + next.durationNs
                            nextDeadlineNs = if (advanced > now) advanced else now
                            chunk = next
                            fadeIn = pendingDiscontinuity
                            pendingDiscontinuity = false
                            action = 2
                        }
                    }
                }
                if (action == 0 && running && !exitLoop) {
                    try {
                        lock.wait(waitMs, waitNsPart)
                    } catch (_: InterruptedException) {
                        Thread.currentThread().interrupt()
                    }
                }
            }
            if (exitLoop) break
            when (action) {
                1 -> writeConceal()
                2 -> {
                    val current = chunk
                    if (current != null) {
                        writeChunk(current, fadeIn)
                    }
                }
            }
        }
    }

    private fun writeChunk(chunk: Chunk, fadeIn: Boolean) {
        try {
            val pcm = chunk.pcm
            if (pcm != null) {
                val channels = max(1, channelCount)
                if (fadeIn) {
                    applyFadeIn(pcm, channels, lastSamples)
                }
                rememberLastFrame(pcm, channels)
                delegate.playDecodedAudio(pcm)
            } else {
                val encoded = chunk.encoded ?: return
                delegate.playEncodedAudio(encoded, encoded.size)
            }
        } catch (t: Throwable) {
            LimeLog.warning("AudioJitterBuffer write failed: ${t.message}")
        }
    }

    private fun writeConceal() {
        if (!pcmPath) {
            // 编码直通无法合成静音帧，欠载时保持停顿，恢复后从块边界继续写。
            lastSamples = null
            return
        }
        val channels = max(1, channelCount)
        if (sampleRate <= 0) return
        val frames = max(1, samplesPerFrame)
        val silence = ShortArray(frames * channels)
        val previous = lastSamples
        if (previous != null) {
            val fade = min(fadeFrames, frames)
            var f = 0
            while (f < fade) {
                val gain = 1.0f - (f + 1).toFloat() / fade.toFloat()
                val base = f * channels
                var c = 0
                while (c < channels) {
                    if (c < previous.size) {
                        silence[base + c] = (previous[c] * gain).toInt().toShort()
                    }
                    c++
                }
                f++
            }
        }
        lastSamples = ShortArray(channels)
        try {
            delegate.playDecodedAudio(silence)
        } catch (t: Throwable) {
            LimeLog.warning("AudioJitterBuffer conceal write failed: ${t.message}")
        }
    }

    private fun applyFadeIn(data: ShortArray, channels: Int, previous: ShortArray?) {
        val totalFrames = data.size / channels
        val fade = min(fadeFrames, totalFrames)
        if (fade <= 0) return
        var f = 0
        while (f < fade) {
            val fraction = (f + 1).toFloat() / fade.toFloat()
            val base = f * channels
            var c = 0
            while (c < channels) {
                val target = data[base + c].toInt()
                val from = if (previous != null && c < previous.size) {
                    previous[c].toInt()
                } else {
                    0
                }
                data[base + c] = (from + ((target - from) * fraction).toInt()).toShort()
                c++
            }
            f++
        }
    }

    private fun rememberLastFrame(data: ShortArray, channels: Int) {
        val base = data.size - channels
        if (base < 0) return
        val last = ShortArray(channels)
        var c = 0
        while (c < channels) {
            last[c] = data[base + c]
            c++
        }
        lastSamples = last
    }
}
