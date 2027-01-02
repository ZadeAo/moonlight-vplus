package com.limelight.binding.audio

import android.content.Context

import com.limelight.LimeLog
import com.limelight.nvstream.av.audio.AudioRenderer
import com.limelight.nvstream.jni.MoonBridge
import com.limelight.preferences.AudioPacingSettings

/**
 * Composite renderer that picks between [AndroidAudioRenderer] (Opus / PCM)
 * and [Ac3PassthroughRenderer] (AC3 / E-AC3 bit-perfect) based on the
 * negotiated codec reported by the native layer in [setup].
 *
 * The non-chosen child is never initialized, so this is essentially a free
 * dispatcher with no behavioral overhead vs. the legacy direct usage.
 */
class SmartAudioRenderer(
    private val context: Context,
    private val enableAudioFx: Boolean,
    private val enableSpatializer: Boolean,
    private val passthroughBufferBytes: Int = 16 * 1024,
    private val enableSystemAudioHaptics: Boolean = false,
    private val onSystemAudioHapticsActiveChanged: (Boolean) -> Unit = {},
    private val onAudioPresentationClock: (framePosition: Long, systemNanoTime: Long, sampleRate: Int) -> Unit = { _, _, _ -> },
    private val useAc3Iec61937: Boolean = false,
    private val audioPacingMode: String = AudioPacingSettings.MODE_LOW_LATENCY,
    private val audioDynamicWindowSeconds: Int = AudioPacingSettings.DEFAULT_DYNAMIC_WINDOW_S,
    private val audioDynamicPercentile: Int = AudioPacingSettings.DEFAULT_DYNAMIC_PERCENTILE,
    private val audioDynamicMaxDelayMs: Int = AudioPacingSettings.DEFAULT_DYNAMIC_MAX_DELAY_MS,
    private val audioDynamicExtraDelayMs: Int = AudioPacingSettings.DEFAULT_DYNAMIC_EXTRA_DELAY_MS,
    private val audioDynamicMinDelayMs: Int = AudioPacingSettings.DEFAULT_DYNAMIC_MIN_DELAY_MS
) : AudioRenderer {

    private var delegate: AudioRenderer? = null
    private var jitterBuffer: AudioDynamicJitterBuffer? = null

    private fun configureJitterBuffer(
        audioConfiguration: MoonBridge.AudioConfiguration,
        sampleRate: Int,
        samplesPerFrame: Int,
        codec: Int
    ) {
        jitterBuffer?.release()
        jitterBuffer = null
        if (audioPacingMode != AudioPacingSettings.MODE_DYNAMIC) {
            return
        }
        val target = delegate ?: return
        val buffer = AudioDynamicJitterBuffer(
            target,
            audioDynamicWindowSeconds,
            audioDynamicPercentile,
            audioDynamicMaxDelayMs,
            audioDynamicExtraDelayMs,
            audioDynamicMinDelayMs
        )
        buffer.configure(audioConfiguration, sampleRate, samplesPerFrame, codec)
        jitterBuffer = buffer
        LimeLog.info(
            "SmartAudioRenderer: audio dynamic jitter buffer enabled " +
                "window=${audioDynamicWindowSeconds}s percentile=$audioDynamicPercentile " +
                "max=${audioDynamicMaxDelayMs}ms extra=${audioDynamicExtraDelayMs}ms " +
                "min=${audioDynamicMinDelayMs}ms codec=$codec"
        )
    }

    override fun setup(
        audioConfiguration: MoonBridge.AudioConfiguration,
        sampleRate: Int,
        samplesPerFrame: Int,
        codec: Int,
        bitrate: Int
    ): Int {
        onAudioPresentationClock(-1L, -1L, 0)
        // Route by negotiated codec:
        //   PCM_S16  -> PcmPassthroughRenderer (raw LPCM, lowest latency)
        //   AC3/EAC3 -> Ac3PassthroughRenderer (encoded bitstream to AVR)
        //   OPUS     -> AndroidAudioRenderer (decode + render)
        //
        // The user-facing 'audio passthrough' toggle is enforced upstream
        // in Game.setupAudio by forcing audioCodec=OPUS when disabled, so
        // we don't need to reinspect that preference here.
        if (codec == MoonBridge.AUDIO_CODEC_PCM_S16) {
            val pcmThru = PcmPassthroughRenderer(
                context,
                passthroughBufferBytes,
                enableSystemAudioHaptics,
                onSystemAudioHapticsActiveChanged
            )
            val res = pcmThru.setup(audioConfiguration, sampleRate, samplesPerFrame, codec, bitrate)
            if (res == 0) {
                LimeLog.info("SmartAudioRenderer: using PcmPassthroughRenderer")
                delegate = pcmThru
                configureJitterBuffer(audioConfiguration, sampleRate, samplesPerFrame, codec)
                return 0
            }
            LimeLog.warning("SmartAudioRenderer: PcmPassthroughRenderer setup failed ($res)")
            pcmThru.cleanup()
            return res
        }

        if (codec != MoonBridge.AUDIO_CODEC_OPUS) {
            if (useAc3Iec61937 && codec == MoonBridge.AUDIO_CODEC_AC3) {
                val iec = Ac3Iec61937Renderer(passthroughBufferBytes)
                val res = iec.setup(audioConfiguration, sampleRate, samplesPerFrame, codec, bitrate)
                if (res == 0) {
                    delegate = iec
                    configureJitterBuffer(audioConfiguration, sampleRate, samplesPerFrame, codec)
                } else {
                    iec.cleanup()
                }
                return res
            }
            val passthrough = Ac3PassthroughRenderer(context, passthroughBufferBytes)
            val res = passthrough.setup(audioConfiguration, sampleRate, samplesPerFrame, codec, bitrate)
            if (res == 0) {
                LimeLog.info("SmartAudioRenderer: using Ac3PassthroughRenderer (codec=$codec)")
                delegate = passthrough
                configureJitterBuffer(audioConfiguration, sampleRate, samplesPerFrame, codec)
                return 0
            }
            LimeLog.warning("SmartAudioRenderer: Ac3PassthroughRenderer setup failed ($res); native side already negotiated $codec, no PCM fallback available")
            passthrough.cleanup()
            return res
        }

        val pcm = AndroidAudioRenderer(
            context,
            enableAudioFx,
            enableSpatializer,
            enableSystemAudioHaptics,
            onSystemAudioHapticsActiveChanged,
            onAudioPresentationClock
        )
        val res = pcm.setup(audioConfiguration, sampleRate, samplesPerFrame, codec, bitrate)
        if (res == 0) {
            delegate = pcm
            configureJitterBuffer(audioConfiguration, sampleRate, samplesPerFrame, codec)
        }
        return res
    }

    override fun start() {
        delegate?.start()
        jitterBuffer?.start()
    }

    override fun stop() {
        onAudioPresentationClock(-1L, -1L, 0)
        jitterBuffer?.stop()
        delegate?.stop()
    }

    override fun playDecodedAudio(audioData: ShortArray) {
        val buffer = jitterBuffer
        if (buffer != null) {
            buffer.playDecodedAudio(audioData)
        } else {
            delegate?.playDecodedAudio(audioData)
        }
    }

    override fun playEncodedAudio(audioData: ByteArray, length: Int) {
        val buffer = jitterBuffer
        if (buffer != null) {
            buffer.playEncodedAudio(audioData, length)
        } else {
            delegate?.playEncodedAudio(audioData, length)
        }
    }

    override fun cleanup() {
        onAudioPresentationClock(-1L, -1L, 0)
        jitterBuffer?.release()
        jitterBuffer = null
        delegate?.cleanup()
        delegate = null
    }

    /** Forwarded for [AndroidAudioRenderer.pauseProcessing] when active. */
    fun pauseProcessing() {
        val current = delegate
        if (current is AndroidAudioRenderer) {
            jitterBuffer?.pause()
            current.pauseProcessing()
        }
    }

    /** Forwarded for [AndroidAudioRenderer.resumeProcessing] when active. */
    fun resumeProcessing() {
        val current = delegate
        if (current is AndroidAudioRenderer) {
            current.resumeProcessing()
            jitterBuffer?.resume()
        }
    }

    fun detachSystemAudioHaptics(): Boolean = when (val current = delegate) {
        is AndroidAudioRenderer -> current.detachSystemAudioHaptics()
        is PcmPassthroughRenderer -> current.detachSystemAudioHaptics()
        else -> false
    }

    fun attachSystemAudioHaptics(): Boolean = when (val current = delegate) {
        is AndroidAudioRenderer -> current.attachSystemAudioHaptics()
        is PcmPassthroughRenderer -> current.attachSystemAudioHaptics()
        else -> false
    }
}
