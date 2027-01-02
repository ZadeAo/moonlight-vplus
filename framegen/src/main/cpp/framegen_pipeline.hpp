#pragma once

#include <android/hardware_buffer.h>
#include <android/native_window.h>

#include <cstdint>

namespace FramegenPipeline {

struct StatsSnapshot {
    uint64_t realFrames{0};
    uint64_t interpolatedFrames{0};
    uint64_t bypassFrames{0};
    uint64_t realOnlyFrames{0};
    uint64_t presenterDrops{0};
    uint64_t fallbackFrames{0};
    int32_t queueDepth{0};
    int32_t outputFrameRate{0};
    int32_t inputFpsTenths{0};
    int32_t mode{0};
    int32_t lastLsfgWaitMs{0};
    int32_t lastBlitMs{0};
};

struct LinkDiagSnapshot {
    uint32_t gpuFenceMaxMs{0};
    uint32_t gpuFenceLastMs{0};
    uint32_t upscaleWaitMaxMs{0};
    uint32_t upscaleWaitLastMs{0};
};

bool ensureVulkanAhbReady(AHardwareBuffer* ahb, int width, int height, int format);
bool ensureContextBootstrapped(AHardwareBuffer* decoderAhb,
                               int width,
                               int height,
                               int format,
                               int64_t sessionId = -1);
bool probeImportDecoderAhb(AHardwareBuffer* decoderAhb,
                           int64_t timestampNs,
                           float observedInputFps,
                           int64_t sessionId = -1);
bool prewarmContext(int width, int height);
StatsSnapshot getStatsSnapshot();
// 读取并清零自上次调用以来的 GPU 等待窗口峰值（ms）。
LinkDiagSnapshot takeLinkDiagSnapshot();

void reset(int64_t sessionId = 0);
void setEngineConfig(int32_t engine,
                     int32_t frayxelMultiplier,
                     int32_t frayxelMode,
                     bool frayxelAsync = false);
void setUpscaler(int32_t upscaler);
void setOutputScalePercent(int32_t percent);
void setHdrMode(int32_t mode, bool fullRange);
void setOutputFrameRate(int32_t fps);
void setAdaptivePtsEnabled(bool enabled);
void setInputJitterBuffer(int32_t frames);
void setFramegenPacing(int32_t mode,
                       int32_t windowSeconds,
                       int32_t percentile,
                       int32_t maxDelayMs,
                       int32_t extraDelayMs = 5,
                       int32_t minDelayMs = 0);
void setTuningConfig(int32_t internalWidth,
                     int32_t presentMode,
                     int32_t slowLsfgThresholdMs,
                     int32_t presentQueueMax,
                     bool allowHighInputBypass,
                     int32_t cadenceBreakMs = 60);
void setOutputWindow(ANativeWindow* nativeWindow,
                     int32_t viewWidth = 0,
                     int32_t viewHeight = 0);

} // namespace FramegenPipeline
