// 音频侧动态抖动延迟估算器的 JNI 包装。
// 与视频侧（framegen_pipeline.cpp）共用 dynamic_jitter_delay.hpp 中的同一套算法实现，
// 每个播放会话持有独立的 DynamicJitterDelay 实例与独立配置参数。

#include <jni.h>

#include "dynamic_jitter_delay.hpp"

namespace {
moonlight::jitter::DynamicJitterDelay* fromHandle(jlong handle) {
    return reinterpret_cast<moonlight::jitter::DynamicJitterDelay*>(
        static_cast<intptr_t>(handle));
}
} // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_nativeAudioJitterCreate(
        JNIEnv* /*env*/, jclass /*clazz*/) {
    auto* estimator = new moonlight::jitter::DynamicJitterDelay();
    return static_cast<jlong>(reinterpret_cast<intptr_t>(estimator));
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_nativeAudioJitterUpdate(
        JNIEnv* /*env*/, jclass /*clazz*/,
        jlong handle,
        jlong arrivalNs,
        jlong inputIntervalNs,
        jint windowSeconds,
        jint percentile,
        jint maxDelayMs,
        jint extraDelayMs,
        jint minDelayMs) {
    auto* estimator = fromHandle(handle);
    if (estimator == nullptr) {
        return 0;
    }
    moonlight::jitter::DynamicJitterConfig config;
    config.windowSeconds = static_cast<int32_t>(windowSeconds);
    config.percentile = static_cast<int32_t>(percentile);
    config.maxDelayMs = static_cast<int32_t>(maxDelayMs);
    config.extraDelayMs = static_cast<int32_t>(extraDelayMs);
    config.minDelayMs = static_cast<int32_t>(minDelayMs);
    const moonlight::jitter::DynamicJitterUpdate update = estimator->update(
        static_cast<int64_t>(arrivalNs),
        static_cast<int64_t>(inputIntervalNs),
        config);
    return static_cast<jlong>(update.delayNs);
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_nativeAudioJitterReset(
        JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
    auto* estimator = fromHandle(handle);
    if (estimator != nullptr) {
        estimator->reset();
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_limelight_nvstream_jni_MoonBridge_nativeAudioJitterDestroy(
        JNIEnv* /*env*/, jclass /*clazz*/, jlong handle) {
    auto* estimator = fromHandle(handle);
    if (estimator != nullptr) {
        delete estimator;
    }
}
