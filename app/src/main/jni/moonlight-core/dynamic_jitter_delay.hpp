#ifndef MOONLIGHT_DYNAMIC_JITTER_DELAY_HPP
#define MOONLIGHT_DYNAMIC_JITTER_DELAY_HPP

// 音视频共用的动态抖动延迟估算器（header-only）。
//
// 视频侧（framegen_pipeline.cpp）与音频侧（dynamic_jitter_delay_jni.cpp）包含同一份实现，
// 保证两边使用完全一致的算法与参数语义，仅配置参数各自独立：
//   - 到达间隔 gap 落在 (1ms, 500ms) 内才采样；
//   - 只统计“晚到”抖动 late = max(0, gap - max(4ms, 期望间隔))；
//   - 样本保留最近 windowSeconds 秒；
//   - 最多每 50ms 重算一次，按 percentile 取分位值；
//   - 抖动分位部分封顶到 maxDelayMs；
//   - 基础延迟 = 抖动分位部分 + extraDelayMs（额外延迟固定叠加，默认 5ms，范围 0~1000ms）；
//   - 最终延迟 = max(minDelayMs, 基础延迟)（最小延迟保底，默认视频 0ms、音频 40ms，范围 0~1000ms）。
// windowSeconds <= 0 时关闭抖动统计，最终延迟 = max(minDelayMs, extraDelayMs)。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace moonlight {
namespace jitter {

struct DynamicJitterConfig {
    int32_t windowSeconds{30};
    int32_t percentile{95};
    int32_t maxDelayMs{100};
    int32_t extraDelayMs{5};
    int32_t minDelayMs{0};
};

struct DynamicJitterUpdate {
    // 最终延迟 = max(minDelayMs, 抖动分位 + 额外延迟)。
    int64_t delayNs{0};
    // 仅抖动分位部分（已按 maxDelayMs 封顶）。
    int64_t jitterDelayNs{0};
    // 本次 update 是否执行了分位重算（受 50ms 节流与窗口开关约束）。
    bool recomputed{false};
    size_t sampleCount{0};
};

class DynamicJitterDelay {
public:
    static constexpr int64_t kRecomputeIntervalNs = 50'000'000LL;
    static constexpr int64_t kMinArrivalGapNs = 1'000'000LL;
    static constexpr int64_t kMaxArrivalGapNs = 500'000'000LL;
    static constexpr int64_t kMinExpectedIntervalNs = 4'000'000LL;
    static constexpr int32_t kMaxWindowSeconds = 300;
    static constexpr int32_t kMaxPercentile = 100;
    static constexpr int32_t kMaxDelayMs = 1000;
    static constexpr int32_t kMaxExtraDelayMs = 1000;
    static constexpr int32_t kMaxMinDelayMs = 1000;

    DynamicJitterDelay() = default;

    void reset() {
        samples_.clear();
        lastArrivalNs_ = 0;
        lastComputeNs_ = 0;
        jitterDelayNs_ = 0;
        currentDelayNs_ = 0;
        lastConfig_ = DynamicJitterConfig{};
        configInitialized_ = false;
    }

    // 每次输入到达调用一次。arrivalNowNs 使用单调时钟纳秒，inputIntervalNs 为期望输入间隔。
    DynamicJitterUpdate update(int64_t arrivalNowNs,
                               int64_t inputIntervalNs,
                               const DynamicJitterConfig& config) {
        DynamicJitterUpdate result;
        const DynamicJitterConfig clamped = clampConfig(config);
        if (!configInitialized_ || !sameConfig(lastConfig_, clamped)) {
            // 配置变化等价于视频侧 bump pacing generation：清空历史样本重新统计。
            samples_.clear();
            lastArrivalNs_ = 0;
            lastComputeNs_ = 0;
            jitterDelayNs_ = 0;
            lastConfig_ = clamped;
            configInitialized_ = true;
        }

        if (lastArrivalNs_ > 0 && arrivalNowNs > lastArrivalNs_) {
            const int64_t arrivalGapNs = arrivalNowNs - lastArrivalNs_;
            if (arrivalGapNs > kMinArrivalGapNs && arrivalGapNs < kMaxArrivalGapNs) {
                const int64_t expectedNs =
                    std::max<int64_t>(kMinExpectedIntervalNs, inputIntervalNs);
                // 只统计“晚到”抖动：消化积压时的补帧短间隔不代表需要增加缓冲。
                const int64_t lateNs =
                    arrivalGapNs > expectedNs ? arrivalGapNs - expectedNs : 0;
                samples_.push_back(Sample{arrivalNowNs, lateNs});
            }
        }
        lastArrivalNs_ = arrivalNowNs;

        const int64_t maxDelayNs =
            static_cast<int64_t>(clamped.maxDelayMs) * 1'000'000LL;
        const int64_t extraDelayNs =
            static_cast<int64_t>(clamped.extraDelayMs) * 1'000'000LL;
        const int64_t minDelayNs =
            static_cast<int64_t>(clamped.minDelayMs) * 1'000'000LL;
        if (clamped.windowSeconds <= 0) {
            samples_.clear();
            jitterDelayNs_ = 0;
            lastComputeNs_ = arrivalNowNs;
            result.recomputed = true;
        } else {
            const int64_t windowNs =
                static_cast<int64_t>(clamped.windowSeconds) * 1'000'000'000LL;
            const int64_t windowStartNs = arrivalNowNs - windowNs;
            while (!samples_.empty() && samples_.front().atNs < windowStartNs) {
                samples_.pop_front();
            }
            if (lastComputeNs_ <= 0 ||
                arrivalNowNs - lastComputeNs_ >= kRecomputeIntervalNs ||
                lastComputeNs_ > arrivalNowNs) {
                lastComputeNs_ = arrivalNowNs;
                result.recomputed = true;
                int64_t delayNs = 0;
                if (!samples_.empty()) {
                    std::vector<int64_t> values;
                    values.reserve(samples_.size());
                    for (const Sample& sample : samples_) {
                        values.push_back(sample.jitterNs);
                    }
                    const size_t count = values.size();
                    size_t index = 0;
                    if (clamped.percentile >= kMaxPercentile) {
                        index = count - 1;
                    } else if (clamped.percentile > 0) {
                        const size_t rank =
                            (static_cast<size_t>(clamped.percentile) * count + 99U) / 100U;
                        index = rank > 0 ? rank - 1 : 0;
                    }
                    if (index >= count) {
                        index = count - 1;
                    }
                    std::nth_element(
                        values.begin(),
                        values.begin() + static_cast<std::ptrdiff_t>(index),
                        values.end());
                    delayNs = values[index];
                }
                if (delayNs < 0) {
                    delayNs = 0;
                } else if (delayNs > maxDelayNs) {
                    delayNs = maxDelayNs;
                }
                jitterDelayNs_ = delayNs;
            }
        }

        const int64_t baseDelayNs = jitterDelayNs_ + extraDelayNs;
        currentDelayNs_ = baseDelayNs > minDelayNs ? baseDelayNs : minDelayNs;
        result.jitterDelayNs = jitterDelayNs_;
        result.delayNs = currentDelayNs_;
        result.sampleCount = samples_.size();
        return result;
    }

    int64_t currentDelayNs() const { return currentDelayNs_; }
    int64_t jitterDelayNs() const { return jitterDelayNs_; }
    size_t sampleCount() const { return samples_.size(); }

    static DynamicJitterConfig clampConfig(const DynamicJitterConfig& config) {
        DynamicJitterConfig clamped;
        clamped.windowSeconds = clampInt(config.windowSeconds, 0, kMaxWindowSeconds);
        clamped.percentile = clampInt(config.percentile, 0, kMaxPercentile);
        clamped.maxDelayMs = clampInt(config.maxDelayMs, 0, kMaxDelayMs);
        clamped.extraDelayMs = clampInt(config.extraDelayMs, 0, kMaxExtraDelayMs);
        clamped.minDelayMs = clampInt(config.minDelayMs, 0, kMaxMinDelayMs);
        return clamped;
    }

private:
    struct Sample {
        int64_t atNs;
        int64_t jitterNs;
    };

    static int32_t clampInt(int32_t value, int32_t lo, int32_t hi) {
        return value < lo ? lo : (value > hi ? hi : value);
    }

    static bool sameConfig(const DynamicJitterConfig& a, const DynamicJitterConfig& b) {
        return a.windowSeconds == b.windowSeconds &&
               a.percentile == b.percentile &&
               a.maxDelayMs == b.maxDelayMs &&
               a.extraDelayMs == b.extraDelayMs &&
               a.minDelayMs == b.minDelayMs;
    }

    std::deque<Sample> samples_;
    int64_t lastArrivalNs_{0};
    int64_t lastComputeNs_{0};
    int64_t jitterDelayNs_{0};
    int64_t currentDelayNs_{0};
    DynamicJitterConfig lastConfig_{};
    bool configInitialized_{false};
};

} // namespace jitter
} // namespace moonlight

#endif // MOONLIGHT_DYNAMIC_JITTER_DELAY_HPP
