#include "framegen_pipeline.hpp"

#include <android/data_space.h>
#include <android/looper.h>
#include <android/log.h>
#include <android/surface_control.h>
#include <volk.h>
#include <vulkan/vulkan_core.h>

#include <lsfg_3_1.hpp>

#include "extract/extract.hpp"
#include "extract/trans.hpp"
#include "fsr_upscaler.hpp"
#include "frayxel_rt_vk.h"

extern "C" int frayxel_vk_host_bind(VkDevice dev, VkInstance instance,
                                    PFN_vkGetInstanceProcAddr gipa,
                                    PFN_vkGetDeviceProcAddr gdpa);

#include "yuv_to_rgba.comp.spv.h"
#include "yuv_to_rgba16f.comp.spv.h"
#include "yuv_to_rgb10a2.comp.spv.h"
#include "pyrowave_yuv_to_rgba.comp.spv.h"
#include "pyrowave_yuv_to_rgba16f.comp.spv.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <dlfcn.h>
#include <cstdio>
#include <cstring>
#include <sched.h>
#include <unistd.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define LOG_TAG "Framegen"
#define LOGI(...) ((void)__android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__))
#define LOGW(...) ((void)__android_log_print(ANDROID_LOG_WARN,  LOG_TAG, __VA_ARGS__))
#define LOGE(...) ((void)__android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__))

#ifndef WINDOW_FORMAT_RGBA_FP16
#define WINDOW_FORMAT_RGBA_FP16 0x16
#endif

namespace FramegenPipeline {
namespace {

constexpr int32_t kHdrModeSdr = 0;
constexpr int32_t kHdrModeHdr10 = 1;
constexpr int32_t kHdrModeHlg = 2;

constexpr int32_t kEngineLsfg = 0;
constexpr int32_t kEngineFrayxel = 1;
constexpr int32_t kFrayxelModeStandard = 0;
constexpr int32_t kFrayxelModeBalanced = 1;
constexpr int32_t kFrayxelModePerformance = 2;
constexpr int32_t kUpscalerFsr1 = 0;
constexpr int32_t kUpscalerSgsr = 1;

// Frayxel 异步双槽：采集线程只提交 GPU 录制任务，独立消费线程等待 fence、retire 并上采样/上屏。
// 开关关闭时使用原有同步单槽路径；开启时输出帧副本固定为 2 套，不随运行时间增长。
constexpr int kFrayxelAsyncSlots = 3;
// 异步真实帧输出池：租约必须持有到 SurfaceFlinger OnComplete（buffer 真正释放）之后，
// 1 帧抖动缓冲下真实帧的展示提前量约 73ms，加释放回调延迟后需要 6 槽（≈150ms 回收周期）
// 才能给 AHB 复用留出安全余量，避免下一帧写入正在显示的缓冲区造成鬼影。
constexpr uint32_t kRealOutputSlots = 6;

struct FrayxelAsyncJob {
    uint32_t slot{0};
    uint32_t realOutputIndex{0};
    uint32_t validMask{0};
    uint32_t multiplier{2};
    uint64_t sourceFrame{0};
    // 当前解码帧时间戳与和上一帧的间隔（CLOCK_MONOTONIC ns，0 表示未知）。
    int64_t frameTimestampNs{0};
    int64_t frameIntervalNs{0};
    // 真实帧吸附到输出网格后的内容时间戳（0 表示沿用 frameTimestampNs）。
    int64_t realContentTimestampNs{0};
    bool staged{false};
    bool submittedOk{false};
    bool bypassFramegen{false};
    bool logThisFrame{false};
    // 自适应非均匀插帧：按真实输入 PTS 计算的每个生成帧相位（0,1），与 validMask 位一一对应。
    bool adaptivePacing{false};
    bool ptsSlotScheduling{false};
    bool catchupBypass{false};
    std::array<float, FX_MAX_OUTPUTS> interpPhases{};
    std::array<int64_t, FX_MAX_OUTPUTS> interpContentNs{};
};

// NPU 异步上采样流水线的展示任务：消费线程只做 GPU 真实帧处理并投递，
// 由独立工作线程依次完成 NPU 插帧超分与上屏入队，避免阻塞消费线程。
struct FrayxelPresentJob {
    uint32_t slot{0};
    uint32_t validMask{0};
    uint32_t multiplier{2};
    uint64_t sourceFrame{0};
    int64_t frameTimestampNs{0};
    int64_t frameIntervalNs{0};
    int64_t realContentTimestampNs{0};
    bool bypassFramegen{false};
    bool realReady{true};
    bool logThisFrame{false};
    uint32_t realOutputIndex{0};
    bool adaptivePacing{false};
    bool ptsSlotScheduling{false};
    bool catchupBypass{false};
    std::array<float, FX_MAX_OUTPUTS> interpPhases{};
    std::array<int64_t, FX_MAX_OUTPUTS> interpContentNs{};
};

constexpr int32_t kDataspaceSrgbFull = static_cast<int32_t>(ADATASPACE_SRGB);
constexpr int32_t kDataspaceBt2020HlgFull = static_cast<int32_t>(ADATASPACE_BT2020_HLG);
constexpr int32_t kDataspaceBt2020HlgLimited = static_cast<int32_t>(ADATASPACE_BT2020_ITU_HLG);
constexpr int32_t kDataspaceBt2020PqFull = static_cast<int32_t>(ADATASPACE_BT2020_PQ);
constexpr int32_t kDataspaceBt2020PqLimited = static_cast<int32_t>(ADATASPACE_BT2020_ITU_PQ);

enum class ProbeState : uint8_t {
    kUninitialized = 0,
    kReady,
    kUnsupported,
};

enum class ContextBootState : uint8_t {
    kUninitialized = 0,
    kReady,
    kFailed,
};

int32_t hdrDataspaceForMode(int32_t hdrMode, bool fullRange) {
    if (hdrMode == kHdrModeHlg) {
        return fullRange ? kDataspaceBt2020HlgFull : kDataspaceBt2020HlgLimited;
    }
    if (hdrMode == kHdrModeHdr10) {
        return fullRange ? kDataspaceBt2020PqFull : kDataspaceBt2020PqLimited;
    }
    return kDataspaceSrgbFull;
}

struct AhbDeleter {
    void operator()(AHardwareBuffer* buffer) const {
        if (buffer != nullptr) {
            AHardwareBuffer_release(buffer);
        }
    }
};

using AhbPtr = std::unique_ptr<AHardwareBuffer, AhbDeleter>;

struct DecoderAhbImport {
    AhbPtr ahb;
    AHardwareBuffer* key{nullptr};
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t stride{0};
    uint64_t externalFormat{0};
    uint64_t allocationSize{0};
    uint32_t memoryTypeBits{0};
    uint64_t lastUse{0};
    bool layoutInitialized{false};
};

struct VulkanContext {
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physicalDevice{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue queue{VK_NULL_HANDLE};
    uint32_t queueFamilyIndex{UINT32_MAX};
    VkCommandPool cmdPool{VK_NULL_HANDLE};
    VkPhysicalDeviceMemoryProperties memProps{};
    uint32_t apiVersion{VK_API_VERSION_1_1};
    PFN_vkGetInstanceProcAddr instanceProcAddr{nullptr};
    PFN_vkGetDeviceProcAddr deviceProcAddr{nullptr};
    bool frayxelFeaturesSupported{false};

    ~VulkanContext() {
        if (device != VK_NULL_HANDLE) {
            if (cmdPool != VK_NULL_HANDLE) {
                vkDestroyCommandPool(device, cmdPool, nullptr);
            }
            vkDestroyDevice(device, nullptr);
        }
        if (instance != VK_NULL_HANDLE) {
            vkDestroyInstance(instance, nullptr);
        }
    }
};

// 异步双槽模式下采集线程与 Frayxel 消费线程都会向同一个 VkQueue 提交命令并访问 presenter，
// 分属两个线程的提交与入队必须各自串行化。
std::mutex g_queueSubmitMutex;
std::mutex g_enqueueMutex;
std::atomic<bool> g_gpuTimedOut{false};

// 用“空提交 + fence”探测队列是否空闲，避免 vkDeviceWaitIdle/vkQueueWaitIdle
// 在 GPU/驱动挂死时无限阻塞调用线程（共享 executor 或持 g_contextMutex 的线程）。
bool waitQueueIdleWithTimeout(VkDevice device,
                              VkQueue queue,
                              uint64_t timeoutNs,
                              const char* reason) {
    if (device == VK_NULL_HANDLE || queue == VK_NULL_HANDLE) {
        return true;
    }
    if (g_gpuTimedOut.load(std::memory_order_acquire)) {
        return false;
    }
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fenceCi{};
    fenceCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device, &fenceCi, nullptr, &fence) != VK_SUCCESS) {
        LOGW("%s: vkCreateFence failed; skipped GPU idle wait", reason);
        g_gpuTimedOut.store(true, std::memory_order_release);
        return false;
    }
    VkSubmitInfo emptySi{};
    emptySi.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    VkResult submitRc = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
        submitRc = vkQueueSubmit(queue, 1, &emptySi, fence);
    }
    bool idle = false;
    bool destroyFence = true;
    if (submitRc == VK_SUCCESS) {
        const VkResult waitRc = vkWaitForFences(device, 1, &fence, VK_TRUE, timeoutNs);
        idle = (waitRc == VK_SUCCESS);
        if (!idle) {
            LOGW("%s: GPU idle wait timed out after %llums res=%d; treating GPU as stalled",
                 reason, static_cast<unsigned long long>(timeoutNs / 1'000'000ULL), waitRc);
            g_gpuTimedOut.store(true, std::memory_order_release);
            // fence 仍被未完成的队列提交引用，销毁会违反 Vulkan 生命周期规则；故意泄漏它。
            destroyFence = false;
        }
    } else {
        LOGE("%s: queue idle probe submit failed res=%d; treating GPU as stalled",
             reason, submitRc);
        // 提交失败（如 OOM/DEVICE_LOST）不代表此前提交已执行完，保守按停滞处理，
        // 让后续清理统一走泄漏降级路径，避免销毁在途资源。
        g_gpuTimedOut.store(true, std::memory_order_release);
    }
    if (destroyFence) {
        vkDestroyFence(device, fence, nullptr);
    } else {
        LOGW("%s: leaking pending fence to avoid destroying in-flight submission", reason);
    }
    return idle;
}

constexpr uint32_t kMaxInterpOutputBuffers = 16;
constexpr uint32_t kInterpOutputAcquireTimeoutMs = 6;

struct InterpOutputBuffer {
    AhbPtr ahb;
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
};

struct ContextResources {
    AhbPtr input0;
    AhbPtr input1;
    AhbPtr input2;
    AhbPtr realOutput;
    AhbPtr realOutput1;
    AhbPtr realOutput2;
    AhbPtr realOutput3;
    AhbPtr realOutput4;
    AhbPtr realOutput5;
    uint32_t realOutputSlotCount{2};
    uint32_t fxRealOutputNext{0};
    std::array<InterpOutputBuffer, kMaxInterpOutputBuffers> interpOutputs{};
    std::atomic<uint32_t> interpOutputCount{2};
    // 动态池控制：bootstrap 只分配基础槽位（4 个），运行期按节奏延迟需求与租约压力
    // 在 [基础, 内置上限] 内逐步扩容；上限按输出分辨率控制，避免 4K 下池膨胀。
    uint32_t interpPoolMax{4};
    uint32_t realOutputSlotMax{4};
    std::mutex interpPoolMutex;
    std::atomic<uint32_t> requestedInterpSlots{0};
    std::vector<AhbPtr> outputs;
    int32_t contextId{-1};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t presentWidth{0};
    uint32_t presentHeight{0};
    float srcUvScaleX{1.0F};
    float srcUvScaleY{1.0F};
    bool hdrPassthrough{false};
    bool hdrFullRange{false};
    uint32_t ahbFormat{AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM};
    VkFormat vkFormat{VK_FORMAT_R8G8B8A8_UNORM};
    uint32_t presentAhbFormat{AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM};
    VkFormat presentVkFormat{VK_FORMAT_R8G8B8A8_UNORM};
    int32_t windowFormat{WINDOW_FORMAT_RGBA_8888};
    int32_t windowDataspace{kDataspaceSrgbFull};
    uint32_t bytesPerPixel{4};
    int32_t hdrMode{kHdrModeSdr};

    // 阶段 3.3a-iii.a：owned input AHB import 后的 VkImage / memory / view。
    // 这些资源跟 AHB 绑定，整个 framegen 生命周期内不变。
    VkDevice ownerDevice{VK_NULL_HANDLE};
    VkQueue ownerQueue{VK_NULL_HANDLE};
    VkCommandPool ownerCmdPool{VK_NULL_HANDLE};
    VkImage input0Image{VK_NULL_HANDLE};
    VkDeviceMemory input0Memory{VK_NULL_HANDLE};
    VkImageView input0View{VK_NULL_HANDLE};
    VkImage input1Image{VK_NULL_HANDLE};
    VkDeviceMemory input1Memory{VK_NULL_HANDLE};
    VkImageView input1View{VK_NULL_HANDLE};
    VkImage input2Image{VK_NULL_HANDLE};
    VkDeviceMemory input2Memory{VK_NULL_HANDLE};
    VkImageView input2View{VK_NULL_HANDLE};
    VkImage realOutputImage{VK_NULL_HANDLE};
    VkDeviceMemory realOutputMemory{VK_NULL_HANDLE};
    VkImageView realOutputView{VK_NULL_HANDLE};
    VkImage realOutput1Image{VK_NULL_HANDLE};
    VkDeviceMemory realOutput1Memory{VK_NULL_HANDLE};
    VkImageView realOutput1View{VK_NULL_HANDLE};
    VkImage realOutput2Image{VK_NULL_HANDLE};
    VkDeviceMemory realOutput2Memory{VK_NULL_HANDLE};
    VkImageView realOutput2View{VK_NULL_HANDLE};
    VkImage realOutput3Image{VK_NULL_HANDLE};
    VkDeviceMemory realOutput3Memory{VK_NULL_HANDLE};
    VkImageView realOutput3View{VK_NULL_HANDLE};
    VkImage realOutput4Image{VK_NULL_HANDLE};
    VkDeviceMemory realOutput4Memory{VK_NULL_HANDLE};
    VkImageView realOutput4View{VK_NULL_HANDLE};
    VkImage realOutput5Image{VK_NULL_HANDLE};
    VkDeviceMemory realOutput5Memory{VK_NULL_HANDLE};
    VkImageView realOutput5View{VK_NULL_HANDLE};
    std::atomic<uint32_t> interpOutputNext{0};
    std::atomic<uint32_t> lastInterpOutputIndex{0};
    VkImage lsfgOutputImage{VK_NULL_HANDLE};
    VkDeviceMemory lsfgOutputMemory{VK_NULL_HANDLE};
    VkImageView lsfgOutputView{VK_NULL_HANDLE};
    VkImage fsrIntermediateImage{VK_NULL_HANDLE};
    VkDeviceMemory fsrIntermediateMemory{VK_NULL_HANDLE};
    VkImageView fsrIntermediateView{VK_NULL_HANDLE};

    // 画质增强：原始帧先按串流分辨率转成 RGBA，再经所选超分算法放大到 present 尺寸。
    uint32_t streamWidth{0};
    uint32_t streamHeight{0};
    uint32_t decoderWidth{0};
    uint32_t decoderHeight{0};
    bool realUpscaleEnabled{false};
    VkImage realSourceImages[kFrayxelAsyncSlots]{};
    VkDeviceMemory realSourceMemories[kFrayxelAsyncSlots]{};
    VkImageView realSourceViews[kFrayxelAsyncSlots]{};
    VkDescriptorSet realEasuDsSets[kFrayxelAsyncSlots]{};
    VkDescriptorSet realRcasDsSets[kFrayxelAsyncSlots]{};
    VkDescriptorSet realSgsrDsSets[kFrayxelAsyncSlots]{};
    // 异步真实帧上采样按目标 realOutput 槽位（0..3）使用，binding0 每帧按源输入槽更新。
    VkDescriptorSet realOutEasuDsSets[kRealOutputSlots]{};
    VkDescriptorSet realOutRcasDsSets[kRealOutputSlots]{};
    VkDescriptorSet realOutSgsrDsSets[kRealOutputSlots]{};

    // 阶段 3.3a-iii.a：YUV→RGBA compute pipeline（不含 ycbcr conversion；
    // conversion 与 decoder external format 绑定，要等首帧到达后才在 3.3a-iii.b 创建）。
    VkShaderModule shaderModule{VK_NULL_HANDLE};
    VkShaderModule presentShaderModule{VK_NULL_HANDLE};
    VkShaderModule upscaleShaderModule{VK_NULL_HANDLE};
    VkShaderModule upscaleRcasShaderModule{VK_NULL_HANDLE};
    VkShaderModule sgsrShaderModule{VK_NULL_HANDLE};
    VkShaderModule copyShaderModule{VK_NULL_HANDLE};

    // 阶段 3.3a-iii.b.1：首帧到达后才创建的 ycbcr conversion + descriptor 套件 + compute pipeline。
    // conversion 绑 decoder externalFormat，所以必须延后到第一帧才能建。
    uint64_t boundExternalFormat{0};
    VkSamplerYcbcrConversion ycbcrConversion{VK_NULL_HANDLE};
    VkSampler ycbcrSampler{VK_NULL_HANDLE};
    VkDescriptorSetLayout dsLayout{VK_NULL_HANDLE};
    VkPipelineLayout pipelineLayout{VK_NULL_HANDLE};
    VkPipeline pipeline{VK_NULL_HANDLE};
    VkPipeline presentPipeline{VK_NULL_HANDLE};

    // 阶段 3.3a-iii.b.2：descriptor pool + 2 个 ping-pong descriptor sets。
    // binding 1 (storage image dst) 在 pipeline 创建时一次性 pre-write 到 input0/input1View；
    // binding 0 (combined sampler src) 每次 dispatch 用本帧 decoder image view 覆盖。
    // 异步 Frayxel 需要 3 个 input set + 6 个 realOutput set 共 9 个。
    VkDescriptorPool dsPool{VK_NULL_HANDLE};
    VkDescriptorSet dsSets[9]{VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                              VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                              VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkSampler rgbaSampler{VK_NULL_HANDLE};
    VkDescriptorSetLayout upscaleDsLayout{VK_NULL_HANDLE};
    VkPipelineLayout upscalePipelineLayout{VK_NULL_HANDLE};
    VkPipeline upscalePipeline{VK_NULL_HANDLE};
    VkPipeline upscaleRcasPipeline{VK_NULL_HANDLE};
    VkPipeline sgsrPipeline{VK_NULL_HANDLE};
    VkPipeline copyPipeline{VK_NULL_HANDLE};
    VkDescriptorPool upscaleDsPool{VK_NULL_HANDLE};
    VkDescriptorSet upscaleDsSet{VK_NULL_HANDLE};
    VkDescriptorSet upscaleRcasDsSet{VK_NULL_HANDLE};
    VkDescriptorSet sgsrDsSet{VK_NULL_HANDLE};
    VkDescriptorSet copyDsSet{VK_NULL_HANDLE};
    VkCommandBuffer upscaleCmd{VK_NULL_HANDLE};
    VkFence upscaleFence{VK_NULL_HANDLE};
    uint32_t pingPongIndex{0};
    uint64_t dispatchCount{0};
    uint64_t lsfgPresentCount{0};
    bool inputInitialized[2]{false, false};
    VkCommandBuffer dispatchCmd{VK_NULL_HANDLE};
    VkFence dispatchFence{VK_NULL_HANDLE};
    std::vector<DecoderAhbImport> decoderImports;

    // Frayxel 帧生成引擎（内置，2×～6×）。与 LSFG 互斥，按流启动时的引擎配置二选一。
    int32_t engine{kEngineLsfg};
    VkInstance ownerInstance{VK_NULL_HANDLE};
    PFN_vkGetInstanceProcAddr ownerGipa{nullptr};
    PFN_vkGetDeviceProcAddr ownerGdpa{nullptr};
    bool fxApiReady{false};
    FxRtApiVk fxApi{};
    uint32_t fxCapFlags{0};
    FxRtStreamVk* fxStream{nullptr};
    int32_t fxMode{0};
    int32_t fxMultiplier{2};
    // 实际分配/允许的中间帧输出数量（>= fxMultiplier-1）。
    // 固定倍率也会用统一网格补帧吸收输入 PTS 抖动，因此至少预留 3 个插帧槽位。
    int32_t fxInterpCapacity{1};
    int32_t fxWidth{0};
    int32_t fxHeight{0};
    VkFormat fxFormat{VK_FORMAT_UNDEFINED};
    uint32_t fxHdrOption{0};
    VkImage fxOutImages[FX_MAX_OUTPUTS]{};
    VkDeviceMemory fxOutMemories[FX_MAX_OUTPUTS]{};
    VkImageView fxOutViews[FX_MAX_OUTPUTS]{};
    VkFence fxFences[FXRT_SLOT_COUNT]{};
    uint32_t fxSlot{0};
    uint64_t fxFrameId{0};
    bool fxNeedReset{true};
    bool fxInputInitialized{false};
    std::atomic<bool> fxDisabled{false};
    // peanuts-native 风格的自适应生成计数：支持非整数倍目标帧率（如 60→144）。
    double fxOutputCredit{0.0};
    double fxSmoothedIntervalMs{0.0};

    // 自适应非均匀插帧：把真实输入 PTS 映射到目标输出帧率的统一网格。
    // anchor 为起始输入 PTS，lastTick 为上一帧占用的真实帧网格序号。
    int64_t adaptivePtsLastNs{0};
    int64_t adaptivePtsAnchorNs{0};
    int64_t adaptivePtsLastTick{0};
    int32_t adaptivePtsTargetFps{0};
    // 自适应重同步监测：映射内容时间间隔（不是到达间隔；到达迟到先走输出时间轴平移）。
    double adaptiveContentGapEmaNs{0.0};
    int64_t adaptiveResyncCooldownUntilNs{0};
    // 断流后瞬时突发大量堆积帧的追赶模式：映射内容时间落后到达时间过多时，
    // 暂停插帧并按最早可呈现 vsync 快速消费真实帧，追平延迟后恢复插帧。
    bool inputCatchupActive{false};
    uint64_t inputCatchupFrames{0};

    // 动态延迟：最近窗口内的输入抖动样本，用于计算分位延迟并驱动 PTS 输出槽位。
    struct ArrivalJitterSample {
        int64_t atNs{0};
        int64_t jitterNs{0};
    };
    std::deque<ArrivalJitterSample> pacingJitterSamples;
    int64_t pacingJitterLastArrivalNs{0};
    int64_t pacingJitterLastComputeNs{0};
    int64_t pacingJitterDelayNs{0};
    uint64_t pacingConfigGeneration{0};
    // 稳定输入间隔估计：取最近若干连续解码 PTS 间隔的中位数。
    // 不能直接用 fxSmoothedIntervalMs/到达间隔做 burstLead、抖动缓冲和期望间隔，
    // 否则 worker 丢帧、重同步造成的间隔拉大会反过来把输出排期推到很远的未来，
    // 占满 AHB 池并阻塞采集线程，形成“越卡越晚、越晚越卡”的正反馈。
    // 用 16 个样本去两端各 2 个异常值后的截尾均值：
    // 输出来自 40fps 时 PTS 间隔可能是 22/28ms 交替抖动，奇数窗口的中位数会
    // 在 22/28 间逐帧翻转，截尾均值稳定在 25ms，同时忽略被跳过帧的 50ms 间隔。
    static constexpr uint32_t kPacingGapSamples = 16;
    static constexpr uint32_t kPacingWarmupSamples = 12;
    int64_t pacingGapRing[kPacingGapSamples]{};
    uint32_t pacingGapCount{0};
    uint32_t pacingGapNext{0};
    int64_t pacingIntervalNs{0};
    int64_t pacingReportedDelayNs{0};

    // Frayxel 可选异步双槽（关闭时全部保持空/不分配，不占额外显存）。
    bool fxAsyncEnabled{false};
    VkImage fxAsyncOutImages[FX_MAX_OUTPUTS]{};
    VkDeviceMemory fxAsyncOutMemories[FX_MAX_OUTPUTS]{};
    VkImageView fxAsyncOutViews[FX_MAX_OUTPUTS]{};
    VkImage fxAsyncOutImage2[FX_MAX_OUTPUTS]{};
    VkDeviceMemory fxAsyncOutMemory2[FX_MAX_OUTPUTS]{};
    VkImageView fxAsyncOutView2[FX_MAX_OUTPUTS]{};
    VkCommandBuffer fxAsyncCmds[kFrayxelAsyncSlots]{};
    bool fxAsyncInputInitialized[kFrayxelAsyncSlots]{};
    uint32_t fxAsyncNextSlot{0};
    std::mutex fxApiMutex;
    std::thread fxAsyncThread;
    std::mutex fxJobMutex;
    std::condition_variable fxJobCv;
    std::deque<FrayxelAsyncJob> fxJobs;
    std::atomic<bool> fxAsyncStop{false};
    std::mutex fxSlotMutex;
    std::condition_variable fxSlotCv;
    bool fxSlotInUse[kFrayxelAsyncSlots]{};
    // 真实帧输出槽位占用标记（受 g_presentLeaseMutex 保护）：与输入 job slot 解耦，
    // dispatch 可选择任意未被 lease 的真实输出槽，避免延迟较大时被迫丢输入帧。
    bool fxRealSlotInUse[kRealOutputSlots]{};
    std::thread fxPresentThread;
    std::mutex fxPresentMutex;
    std::condition_variable fxPresentCv;
    std::deque<FrayxelPresentJob> fxPresentJobs;
    std::atomic<bool> fxPresentStop{false};
    std::atomic<bool> fxPresentReady{false};
    VkCommandPool fxPresentPool{VK_NULL_HANDLE};
    VkCommandBuffer fxPresentCmd{VK_NULL_HANDLE};
    VkFence fxPresentFence{VK_NULL_HANDLE};

    ~ContextResources() {
        if (fxAsyncThread.joinable()) {
            fxAsyncStop.store(true, std::memory_order_release);
            fxJobCv.notify_all();
            fxAsyncThread.join();
        }
        if (fxPresentThread.joinable()) {
            fxPresentStop.store(true, std::memory_order_release);
            fxPresentCv.notify_all();
            fxPresentThread.join();
        }
        if (ownerDevice != VK_NULL_HANDLE) {
            // 若消费线程曾因 fence 超时提前退出，销毁流/图像前需保证 GPU 已空闲。
            const bool idle = waitQueueIdleWithTimeout(ownerDevice, ownerQueue,
                                                       1'000'000'000ULL,
                                                       "context destructor");
            if (!idle) {
                LOGW("context destructor: GPU stalled; leaking context resources instead of "
                     "destroying in-flight Vulkan/AHB handles");
                // 释放 unique_ptr 的所有权（故意泄漏 AHB），避免成员析构回收仍在使用的资源。
                input0.release();
                input1.release();
                input2.release();
                realOutput.release();
                realOutput1.release();
                realOutput2.release();
                realOutput3.release();
                realOutput4.release();
                realOutput5.release();
                for (auto& buffer : interpOutputs) {
                    buffer.ahb.release();
                }
                for (auto& output : outputs) {
                    output.release();
                }
                for (auto& import : decoderImports) {
                    import.ahb.release();
                }
                return;
            }
        }
        if (fxStream != nullptr && fxApi.destroy != nullptr) {
            if (ownerDevice != VK_NULL_HANDLE && ownerInstance != VK_NULL_HANDLE &&
                ownerGipa != nullptr) {
                frayxel_vk_host_bind(ownerDevice, ownerInstance, ownerGipa, ownerGdpa);
            }
            fxApi.destroy(fxStream);
            fxStream = nullptr;
        }
        if (ownerDevice == VK_NULL_HANDLE) {
            return;
        }
        for (auto& fence : fxFences) {
            if (fence != VK_NULL_HANDLE) {
                vkDestroyFence(ownerDevice, fence, nullptr);
                fence = VK_NULL_HANDLE;
            }
        }
        for (int i = 0; i < FX_MAX_OUTPUTS; ++i) {
            if (fxOutViews[i] != VK_NULL_HANDLE) {
                vkDestroyImageView(ownerDevice, fxOutViews[i], nullptr);
                fxOutViews[i] = VK_NULL_HANDLE;
            }
            if (fxOutImages[i] != VK_NULL_HANDLE) {
                vkDestroyImage(ownerDevice, fxOutImages[i], nullptr);
                fxOutImages[i] = VK_NULL_HANDLE;
            }
            if (fxOutMemories[i] != VK_NULL_HANDLE) {
                vkFreeMemory(ownerDevice, fxOutMemories[i], nullptr);
                fxOutMemories[i] = VK_NULL_HANDLE;
            }
            if (fxAsyncOutViews[i] != VK_NULL_HANDLE) {
                vkDestroyImageView(ownerDevice, fxAsyncOutViews[i], nullptr);
                fxAsyncOutViews[i] = VK_NULL_HANDLE;
            }
            if (fxAsyncOutImages[i] != VK_NULL_HANDLE) {
                vkDestroyImage(ownerDevice, fxAsyncOutImages[i], nullptr);
                fxAsyncOutImages[i] = VK_NULL_HANDLE;
            }
            if (fxAsyncOutMemories[i] != VK_NULL_HANDLE) {
                vkFreeMemory(ownerDevice, fxAsyncOutMemories[i], nullptr);
                fxAsyncOutMemories[i] = VK_NULL_HANDLE;
            }
            if (fxAsyncOutView2[i] != VK_NULL_HANDLE) {
                vkDestroyImageView(ownerDevice, fxAsyncOutView2[i], nullptr);
                fxAsyncOutView2[i] = VK_NULL_HANDLE;
            }
            if (fxAsyncOutImage2[i] != VK_NULL_HANDLE) {
                vkDestroyImage(ownerDevice, fxAsyncOutImage2[i], nullptr);
                fxAsyncOutImage2[i] = VK_NULL_HANDLE;
            }
            if (fxAsyncOutMemory2[i] != VK_NULL_HANDLE) {
                vkFreeMemory(ownerDevice, fxAsyncOutMemory2[i], nullptr);
                fxAsyncOutMemory2[i] = VK_NULL_HANDLE;
            }
        }
        for (auto& import : decoderImports) {
            if (import.view != VK_NULL_HANDLE) {
                vkDestroyImageView(ownerDevice, import.view, nullptr);
            }
            if (import.image != VK_NULL_HANDLE) {
                vkDestroyImage(ownerDevice, import.image, nullptr);
            }
            if (import.memory != VK_NULL_HANDLE) {
                vkFreeMemory(ownerDevice, import.memory, nullptr);
            }
        }
        decoderImports.clear();
        if (dispatchFence != VK_NULL_HANDLE) {
            vkDestroyFence(ownerDevice, dispatchFence, nullptr);
        }
        if (upscaleFence != VK_NULL_HANDLE) {
            vkDestroyFence(ownerDevice, upscaleFence, nullptr);
        }
        if (fxPresentFence != VK_NULL_HANDLE) {
            vkDestroyFence(ownerDevice, fxPresentFence, nullptr);
        }
        if (dispatchCmd != VK_NULL_HANDLE && ownerCmdPool != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(ownerDevice, ownerCmdPool, 1, &dispatchCmd);
        }
        if (upscaleCmd != VK_NULL_HANDLE && ownerCmdPool != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(ownerDevice, ownerCmdPool, 1, &upscaleCmd);
        }
        if (fxPresentPool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(ownerDevice, fxPresentPool, nullptr);
            fxPresentPool = VK_NULL_HANDLE;
            fxPresentCmd = VK_NULL_HANDLE;
        }
        for (auto& cmd : fxAsyncCmds) {
            if (cmd != VK_NULL_HANDLE && ownerCmdPool != VK_NULL_HANDLE) {
                vkFreeCommandBuffers(ownerDevice, ownerCmdPool, 1, &cmd);
                cmd = VK_NULL_HANDLE;
            }
        }
        if (dsPool != VK_NULL_HANDLE) {
            // descriptor sets 自动随 pool 销毁。
            vkDestroyDescriptorPool(ownerDevice, dsPool, nullptr);
        }
        if (upscaleDsPool != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(ownerDevice, upscaleDsPool, nullptr);
        }
        if (pipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(ownerDevice, pipeline, nullptr);
        }
        if (presentPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(ownerDevice, presentPipeline, nullptr);
        }
        if (upscalePipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(ownerDevice, upscalePipeline, nullptr);
        }
        if (upscaleRcasPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(ownerDevice, upscaleRcasPipeline, nullptr);
        }
        if (sgsrPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(ownerDevice, sgsrPipeline, nullptr);
        }
        if (copyPipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(ownerDevice, copyPipeline, nullptr);
        }
        if (pipelineLayout != VK_NULL_HANDLE) {
            vkDestroyPipelineLayout(ownerDevice, pipelineLayout, nullptr);
        }
        if (upscalePipelineLayout != VK_NULL_HANDLE) {
            vkDestroyPipelineLayout(ownerDevice, upscalePipelineLayout, nullptr);
        }
        if (dsLayout != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(ownerDevice, dsLayout, nullptr);
        }
        if (upscaleDsLayout != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(ownerDevice, upscaleDsLayout, nullptr);
        }
        if (ycbcrSampler != VK_NULL_HANDLE) {
            vkDestroySampler(ownerDevice, ycbcrSampler, nullptr);
        }
        if (rgbaSampler != VK_NULL_HANDLE) {
            vkDestroySampler(ownerDevice, rgbaSampler, nullptr);
        }
        if (ycbcrConversion != VK_NULL_HANDLE) {
            vkDestroySamplerYcbcrConversion(ownerDevice, ycbcrConversion, nullptr);
        }
        if (shaderModule != VK_NULL_HANDLE) {
            vkDestroyShaderModule(ownerDevice, shaderModule, nullptr);
        }
        if (presentShaderModule != VK_NULL_HANDLE) {
            vkDestroyShaderModule(ownerDevice, presentShaderModule, nullptr);
        }
        if (upscaleShaderModule != VK_NULL_HANDLE) {
            vkDestroyShaderModule(ownerDevice, upscaleShaderModule, nullptr);
        }
        if (upscaleRcasShaderModule != VK_NULL_HANDLE) {
            vkDestroyShaderModule(ownerDevice, upscaleRcasShaderModule, nullptr);
        }
        if (sgsrShaderModule != VK_NULL_HANDLE) {
            vkDestroyShaderModule(ownerDevice, sgsrShaderModule, nullptr);
        }
        if (copyShaderModule != VK_NULL_HANDLE) {
            vkDestroyShaderModule(ownerDevice, copyShaderModule, nullptr);
        }
        if (input0View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, input0View, nullptr);
        }
        if (input1View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, input1View, nullptr);
        }
        if (input2View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, input2View, nullptr);
        }
        if (realOutputView != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, realOutputView, nullptr);
        }
        if (realOutput1View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, realOutput1View, nullptr);
        }
        if (realOutput2View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, realOutput2View, nullptr);
        }
        if (realOutput3View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, realOutput3View, nullptr);
        }
        if (realOutput4View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, realOutput4View, nullptr);
        }
        if (realOutput5View != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, realOutput5View, nullptr);
        }
        for (auto& buffer : interpOutputs) {
            if (buffer.view != VK_NULL_HANDLE) {
                vkDestroyImageView(ownerDevice, buffer.view, nullptr);
            }
        }
        if (lsfgOutputView != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, lsfgOutputView, nullptr);
        }
        if (fsrIntermediateView != VK_NULL_HANDLE) {
            vkDestroyImageView(ownerDevice, fsrIntermediateView, nullptr);
        }
        for (int i = 0; i < kFrayxelAsyncSlots; ++i) {
            if (realSourceViews[i] != VK_NULL_HANDLE) {
                vkDestroyImageView(ownerDevice, realSourceViews[i], nullptr);
            }
        }
        if (input0Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, input0Image, nullptr);
        }
        if (input1Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, input1Image, nullptr);
        }
        if (input2Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, input2Image, nullptr);
        }
        if (realOutputImage != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, realOutputImage, nullptr);
        }
        if (realOutput1Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, realOutput1Image, nullptr);
        }
        if (realOutput2Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, realOutput2Image, nullptr);
        }
        if (realOutput3Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, realOutput3Image, nullptr);
        }
        if (realOutput4Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, realOutput4Image, nullptr);
        }
        if (realOutput5Image != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, realOutput5Image, nullptr);
        }
        for (auto& buffer : interpOutputs) {
            if (buffer.image != VK_NULL_HANDLE) {
                vkDestroyImage(ownerDevice, buffer.image, nullptr);
            }
        }
        if (lsfgOutputImage != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, lsfgOutputImage, nullptr);
        }
        if (fsrIntermediateImage != VK_NULL_HANDLE) {
            vkDestroyImage(ownerDevice, fsrIntermediateImage, nullptr);
        }
        for (int i = 0; i < kFrayxelAsyncSlots; ++i) {
            if (realSourceImages[i] != VK_NULL_HANDLE) {
                vkDestroyImage(ownerDevice, realSourceImages[i], nullptr);
            }
        }
        if (input0Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, input0Memory, nullptr);
        }
        if (input1Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, input1Memory, nullptr);
        }
        if (input2Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, input2Memory, nullptr);
        }
        if (realOutputMemory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, realOutputMemory, nullptr);
        }
        if (realOutput1Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, realOutput1Memory, nullptr);
        }
        if (realOutput2Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, realOutput2Memory, nullptr);
        }
        if (realOutput3Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, realOutput3Memory, nullptr);
        }
        if (realOutput4Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, realOutput4Memory, nullptr);
        }
        if (realOutput5Memory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, realOutput5Memory, nullptr);
        }
        for (auto& buffer : interpOutputs) {
            if (buffer.memory != VK_NULL_HANDLE) {
                vkFreeMemory(ownerDevice, buffer.memory, nullptr);
            }
        }
        if (lsfgOutputMemory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, lsfgOutputMemory, nullptr);
        }
        if (fsrIntermediateMemory != VK_NULL_HANDLE) {
            vkFreeMemory(ownerDevice, fsrIntermediateMemory, nullptr);
        }
        for (int i = 0; i < kFrayxelAsyncSlots; ++i) {
            if (realSourceMemories[i] != VK_NULL_HANDLE) {
                vkFreeMemory(ownerDevice, realSourceMemories[i], nullptr);
            }
        }
    }
};

std::atomic<int32_t> g_framegenEngine{kEngineLsfg};
std::atomic<int32_t> g_frayxelMultiplier{2};
std::atomic<int32_t> g_frayxelMode{0};
std::atomic<bool> g_frayxelAsync{false};
std::atomic<bool> g_adaptivePtsEnabled{false};
std::atomic<int32_t> g_inputJitterBufferFrames{0};
std::atomic<int64_t> g_inputJitterBufferExtraNs{0};
std::atomic<int64_t> g_inputJitterBufferDelayNs{0};
std::atomic<int32_t> g_framegenPacingMode{0}; // 0=固定延迟，1=动态延迟
std::atomic<int32_t> g_dynamicJitterWindowSec{30};
std::atomic<int32_t> g_dynamicJitterPercentile{95};
std::atomic<int32_t> g_dynamicJitterMaxDelayMs{100};
std::atomic<int64_t> g_dynamicPacingDelayNs{0};
std::atomic<int64_t> g_outputPacingDelayNs{0};
std::atomic<uint64_t> g_pacingConfigGeneration{0};
std::atomic<uint64_t> g_adaptiveResyncDropBeforeFrame{0};
std::atomic<int64_t> g_activeSessionId{0};
std::atomic<int32_t> g_upscaler{kUpscalerFsr1};
std::atomic<ProbeState> g_probeState{ProbeState::kUninitialized};
std::atomic<ContextBootState> g_contextBootState{ContextBootState::kUninitialized};
// 当前已 bootstrap 上下文绑定的流/decoder AHB 尺寸，用于每帧快速校验实际解码尺寸。
std::atomic<uint32_t> g_bootStreamWidth{0};
std::atomic<uint32_t> g_bootStreamHeight{0};
std::atomic<uint32_t> g_bootDecoderWidth{0};
std::atomic<uint32_t> g_bootDecoderHeight{0};
std::atomic<bool> g_hdrEnabled{false};
std::atomic<int32_t> g_hdrMode{kHdrModeSdr};
std::atomic<bool> g_hdrFullRange{false};
// 链路诊断：GPU 等待窗口峰值（ms），由 takeLinkDiagSnapshot 读取并清零峰值。
std::atomic<uint32_t> g_diagGpuFenceMaxMs{0};
std::atomic<uint32_t> g_diagGpuFenceLastMs{0};
std::atomic<uint32_t> g_diagUpscaleWaitMaxMs{0};
std::atomic<uint32_t> g_diagUpscaleWaitLastMs{0};
static void recordDiagMs(std::atomic<uint32_t>& maxSlot,
                         std::atomic<uint32_t>& lastSlot,
                         int64_t ms) {
    if (ms < 0) {
        return;
    }
    const uint32_t v = static_cast<uint32_t>(std::min<int64_t>(ms, UINT32_MAX));
    lastSlot.store(v, std::memory_order_relaxed);
    uint32_t cur = maxSlot.load(std::memory_order_relaxed);
    while (v > cur &&
           !maxSlot.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}
std::mutex g_contextMutex;
std::unique_ptr<VulkanContext> g_vk;
std::unique_ptr<ContextResources> g_context;

// 阶段 3.3c：output AHB → SurfaceView 回贴目标窗口。
// 受 g_contextMutex 保护（与 dispatch 路径互斥）。本侧通过 ANativeWindow_release 归还。
ANativeWindow* g_outputWindow = nullptr;
// SurfaceView 在父窗口中的实际像素尺寸（用于 ASurfaceControl destination 几何与窗口缓冲，
// 不能直接假设等于串流分辨率，否则在屏幕/视图尺寸大于流尺寸时右侧/底部会留黑边）。
int32_t g_outputViewWidth = 0;
int32_t g_outputViewHeight = 0;
int32_t g_outputWindowConfiguredW = 0;
int32_t g_outputWindowConfiguredH = 0;
int32_t g_outputWindowConfiguredFormat = 0;
int32_t g_outputWindowConfiguredDataspace = 0;
int32_t g_outputWindowHintedFps = 0;
int32_t g_outputWindowHintAttemptedFps = 0;
bool g_outputWindowBuffersRequested = false;
std::atomic<uint64_t> g_presentCount{0};

// AHB 直通队列时，生产者必须等 Presenter 线程完成对同一 AHB 的读取后才能复用该 AHB。
struct PresentReadLease {
    std::mutex mutex;
    std::condition_variable cv;
    bool done{false};
};

std::mutex g_presentLeaseMutex;
std::unordered_map<AHardwareBuffer*, std::shared_ptr<PresentReadLease>> g_presentLeases;
// 生产者在写完 GPU 转换到入队 presenter 之间持有写预留，避免多个生产者同时选中同一槽。
std::unordered_set<AHardwareBuffer*> g_interpWriting;
std::condition_variable g_interpPoolCv;

void releasePresentLease(const std::shared_ptr<PresentReadLease>& lease, AHardwareBuffer* ahb) {
    if (lease == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(lease->mutex);
        lease->done = true;
    }
    lease->cv.notify_all();
    bool erased = false;
    if (ahb != nullptr) {
        std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
        const auto it = g_presentLeases.find(ahb);
        if (it != g_presentLeases.end() && it->second == lease) {
            g_presentLeases.erase(it);
            erased = true;
        }
    }
    if (erased) {
        g_interpPoolCv.notify_all();
    }
}

// 停止 presenter 时兜底释放所有残留租约，避免旧线程阻塞在窗口锁时把生产者
// 永久卡在 waitAhbReuse 上。
void releaseAllPresentLeases() {
    std::vector<std::shared_ptr<PresentReadLease>> leases;
    {
        std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
        if (g_presentLeases.empty()) {
            return;
        }
        leases.reserve(g_presentLeases.size());
        for (auto& entry : g_presentLeases) {
            leases.push_back(entry.second);
        }
        g_presentLeases.clear();
    }
    for (auto& lease : leases) {
        {
            std::lock_guard<std::mutex> lock(lease->mutex);
            lease->done = true;
        }
        lease->cv.notify_all();
    }
    g_interpPoolCv.notify_all();
}

bool waitAhbReuseInternal(AHardwareBuffer* ahb, const char* tag, int timeoutMs) {
    if (ahb == nullptr) {
        return true;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        std::shared_ptr<PresentReadLease> lease;
        {
            std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
            const auto it = g_presentLeases.find(ahb);
            if (it == g_presentLeases.end()) {
                return true;
            }
            lease = it->second;
        }
        const int64_t waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        bool done = false;
        {
            std::unique_lock<std::mutex> lock(lease->mutex);
            if (timeoutMs < 0) {
                lease->cv.wait(lock, [&] { return lease->done; });
                done = lease->done;
            } else {
                const int64_t remainingMs = static_cast<int64_t>(timeoutMs) - waitedMs;
                if (remainingMs > 0) {
                    lease->cv.wait_for(lock, std::chrono::milliseconds(remainingMs),
                                       [&] { return lease->done; });
                }
                done = lease->done;
            }
        }
        if (done) {
            {
                std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
                const auto it = g_presentLeases.find(ahb);
                if (it != g_presentLeases.end() && it->second == lease) {
                    g_presentLeases.erase(it);
                }
            }
            const int64_t waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (waitMs >= 4) {
                LOGW("stage3.3c: AHB reuse wait tag=%s wait=%lldms",
                     tag != nullptr ? tag : "", static_cast<long long>(waitMs));
            }
            return true;
        }
        const int64_t waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        if (timeoutMs >= 0 && waitMs >= timeoutMs) {
            static std::atomic<uint32_t> s_timeoutLogs{0};
            const uint32_t n = s_timeoutLogs.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4 || (n % 120) == 0) {
                LOGW("stage3.3c: AHB reuse wait timeout tag=%s wait=%lldms timeout=%dms",
                     tag != nullptr ? tag : "", static_cast<long long>(waitMs), timeoutMs);
            }
            return false;
        }
    }
}

void waitAhbReuse(AHardwareBuffer* ahb, const char* tag) {
    (void)waitAhbReuseInternal(ahb, tag, -1);
}

AHardwareBuffer* interpOutputAhbFor(ContextResources& ctx, uint32_t index) {
    if (index >= kMaxInterpOutputBuffers ||
        index >= ctx.interpOutputCount.load(std::memory_order_acquire)) {
        return nullptr;
    }
    return ctx.interpOutputs[index].ahb.get();
}

VkImage interpOutputImageFor(ContextResources& ctx, uint32_t index) {
    if (index >= kMaxInterpOutputBuffers ||
        index >= ctx.interpOutputCount.load(std::memory_order_acquire)) {
        return VK_NULL_HANDLE;
    }
    return ctx.interpOutputs[index].image;
}

VkImageView interpOutputViewFor(ContextResources& ctx, uint32_t index) {
    if (index >= kMaxInterpOutputBuffers ||
        index >= ctx.interpOutputCount.load(std::memory_order_acquire)) {
        return VK_NULL_HANDLE;
    }
    return ctx.interpOutputs[index].view;
}

AHardwareBuffer* realOutputAhbFor(ContextResources& ctx, uint32_t index) {
    switch (index) {
        case 0: return ctx.realOutput.get();
        case 1: return ctx.realOutput1.get();
        case 2: return ctx.realOutput2.get();
        case 3: return ctx.realOutput3.get();
        case 4: return ctx.realOutput4.get();
        case 5: return ctx.realOutput5.get();
        default: return nullptr;
    }
}

VkImage realOutputImageFor(ContextResources& ctx, uint32_t index) {
    switch (index) {
        case 0: return ctx.realOutputImage;
        case 1: return ctx.realOutput1Image;
        case 2: return ctx.realOutput2Image;
        case 3: return ctx.realOutput3Image;
        case 4: return ctx.realOutput4Image;
        case 5: return ctx.realOutput5Image;
        default: return VK_NULL_HANDLE;
    }
}

VkImageView realOutputViewFor(ContextResources& ctx, uint32_t index) {
    switch (index) {
        case 0: return ctx.realOutputView;
        case 1: return ctx.realOutput1View;
        case 2: return ctx.realOutput2View;
        case 3: return ctx.realOutput3View;
        case 4: return ctx.realOutput4View;
        case 5: return ctx.realOutput5View;
        default: return VK_NULL_HANDLE;
    }
}

// 选择并占用一个未被 Presenter 租约持有的真实帧输出槽（0..realOutputSlotCount-1），
// 优先从 preferred 开始轮转。返回 UINT32_MAX 表示全部被占用。
uint32_t acquireFrayxelRealSlot(ContextResources& ctx, uint32_t preferred) {
    const uint32_t count = std::clamp(ctx.realOutputSlotCount, 1U, kRealOutputSlots);
    std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
    for (uint32_t n = 0; n < count; ++n) {
        const uint32_t idx = (preferred + n) % count;
        if (ctx.fxRealSlotInUse[idx]) {
            continue;
        }
        AHardwareBuffer* ahb = realOutputAhbFor(ctx, idx);
        if (ahb == nullptr) {
            continue;
        }
        if (g_presentLeases.find(ahb) != g_presentLeases.end()) {
            continue;
        }
        ctx.fxRealSlotInUse[idx] = true;
        return idx;
    }
    return UINT32_MAX;
}

void releaseFrayxelRealSlot(ContextResources& ctx, uint32_t index) {
    if (index >= kRealOutputSlots) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
    ctx.fxRealSlotInUse[index] = false;
}

VkImage fxSlotInputImage(const ContextResources& ctx, uint32_t slot) {
    if (slot == 0) return ctx.input0Image;
    if (slot == 1) return ctx.input1Image;
    return ctx.input2Image;
}

VkImage fxSlotRealImage(const ContextResources& ctx, uint32_t slot) {
    if (slot == 0) return ctx.realOutputImage;
    if (slot == 1) return ctx.realOutput1Image;
    if (slot == 2) return ctx.realOutput2Image;
    if (slot == 3) return ctx.realOutput3Image;
    if (slot == 4) return ctx.realOutput4Image;
    return ctx.realOutput5Image;
}

VkDescriptorSet fxSlotInputDs(const ContextResources& ctx, uint32_t slot) {
    if (slot == 0) return ctx.dsSets[0];
    if (slot == 1) return ctx.dsSets[1];
    return ctx.dsSets[4];
}

VkDescriptorSet fxSlotRealDs(const ContextResources& ctx, uint32_t slot) {
    if (slot == 0) return ctx.dsSets[2];
    if (slot == 1) return ctx.dsSets[3];
    if (slot == 2) return ctx.dsSets[5];
    if (slot == 3) return ctx.dsSets[6];
    if (slot == 4) return ctx.dsSets[7];
    return ctx.dsSets[8];
}

VkImage fxSlotOutImage(const ContextResources& ctx, uint32_t slot, int32_t index) {
    if (index < 0 || index >= FX_MAX_OUTPUTS) return VK_NULL_HANDLE;
    if (slot == 0) return ctx.fxOutImages[index];
    if (slot == 1) return ctx.fxAsyncOutImages[index];
    return ctx.fxAsyncOutImage2[index];
}

VkImageView fxSlotOutView(const ContextResources& ctx, uint32_t slot, int32_t index) {
    if (index < 0 || index >= FX_MAX_OUTPUTS) return VK_NULL_HANDLE;
    if (slot == 0) return ctx.fxOutViews[index];
    if (slot == 1) return ctx.fxAsyncOutViews[index];
    return ctx.fxAsyncOutView2[index];
}

void releaseInterpOutputReservation(AHardwareBuffer* ahb) {
    if (ahb == nullptr) {
        return;
    }
    bool erased = false;
    {
        std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
        erased = g_interpWriting.erase(ahb) > 0;
    }
    if (erased) {
        g_interpPoolCv.notify_all();
    }
}

struct InterpOutputReservationGuard {
    AHardwareBuffer* ahb{nullptr};

    explicit InterpOutputReservationGuard(AHardwareBuffer* buffer) : ahb(buffer) {}
    ~InterpOutputReservationGuard() {
        releaseInterpOutputReservation(ahb);
    }
    InterpOutputReservationGuard(const InterpOutputReservationGuard&) = delete;
    InterpOutputReservationGuard& operator=(const InterpOutputReservationGuard&) = delete;
};

// 前向声明：动态扩容实现在 importOwnedColorAhb 之后。
bool ensureInterpOutputBufferCount(ContextResources& ctx, uint32_t targetCount);
bool growFrayxelRealOutputSlotsLocked(ContextResources& ctx, uint32_t targetCount);

uint32_t acquireInterpOutputBuffer(ContextResources& ctx) {
    const uint32_t poolCap = std::clamp(ctx.interpPoolMax, 1u, kMaxInterpOutputBuffers);
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds(kInterpOutputAcquireTimeoutMs);
    auto hasFreeSlot = [&]() {
        const uint32_t count = std::clamp(
            ctx.interpOutputCount.load(std::memory_order_acquire), 1u, poolCap);
        for (uint32_t i = 0; i < count; ++i) {
            AHardwareBuffer* ahb = interpOutputAhbFor(ctx, i);
            if (ahb == nullptr) {
                continue;
            }
            if (g_presentLeases.find(ahb) != g_presentLeases.end() ||
                g_interpWriting.find(ahb) != g_interpWriting.end()) {
                continue;
            }
            return true;
        }
        return false;
    };

    std::unique_lock<std::mutex> lock(g_presentLeaseMutex);
    for (;;) {
        const uint32_t count = std::clamp(
            ctx.interpOutputCount.load(std::memory_order_acquire), 1u, poolCap);
        const uint32_t next = ctx.interpOutputNext.load(std::memory_order_relaxed);
        uint32_t chosen = UINT32_MAX;
        for (uint32_t n = 0; n < count; ++n) {
            const uint32_t idx = (next + n) % count;
            AHardwareBuffer* ahb = interpOutputAhbFor(ctx, idx);
            if (ahb == nullptr) {
                continue;
            }
            if (g_presentLeases.find(ahb) != g_presentLeases.end() ||
                g_interpWriting.find(ahb) != g_interpWriting.end()) {
                continue;
            }
            g_interpWriting.insert(ahb);
            ctx.interpOutputNext.store((idx + 1u) % count, std::memory_order_relaxed);
            chosen = idx;
            break;
        }
        if (chosen != UINT32_MAX) {
            const int64_t waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
            lock.unlock();
            if (waitMs >= 4) {
                LOGW("stage3.3c: interpOutput acquire slot=%u slots=%u wait=%lldms",
                     chosen, count, static_cast<long long>(waitMs));
            }
            return chosen;
        }
        // 按实际性能压力动态扩容：没有空闲槽时先尝试向上扩容一槽（上限内置），
        // 成功则立即重试，失败才进入等待/超时降级。
        if (count < poolCap) {
            lock.unlock();
            const bool grew = ensureInterpOutputBufferCount(ctx, count + 1u);
            lock.lock();
            if (grew) {
                continue;
            }
        }
        if (!g_interpPoolCv.wait_until(lock, deadline, hasFreeSlot)) {
            lock.unlock();
            static std::atomic<uint64_t> s_timeouts{0};
            const uint64_t timeouts = s_timeouts.fetch_add(1, std::memory_order_relaxed) + 1;
            if (timeouts == 1 || (timeouts % 60) == 0) {
                LOGW("stage3.3c: interpOutput acquire timeout slots=%u timeout=%dms drops=%llu",
                     count, kInterpOutputAcquireTimeoutMs,
                     static_cast<unsigned long long>(timeouts));
            }
            return UINT32_MAX;
        }
    }
}

struct SurfaceControlHolder;

struct PresentFrame {
    ANativeWindow* window{nullptr};
    std::vector<uint8_t> rgba;
    AhbPtr ahb;
    int32_t stride{0};
    std::shared_ptr<PresentReadLease> lease;
    // 异步 Frayxel 输出必须持有租约到 SF OnComplete；旧同步/回退路径沿用 OnCommit 释放。
    bool holdLeaseUntilComplete{false};
    int32_t width{0};
    int32_t height{0};
    int32_t displayWidth{0};
    int32_t displayHeight{0};
    uint32_t bytesPerPixel{4};
    uint64_t sourceFrame{0};
    uint32_t sourceOrder{0};
    std::string tag;
    // 相位时钟给出的展示目标时间；为空时沿用按输出帧率均匀节拍的旧逻辑。
    std::chrono::steady_clock::time_point dueAt{};
    // 该输出帧对应的内容时间戳（解码帧时间戳线性插值得到，CLOCK_MONOTONIC ns）。
    int64_t contentTimestampNs{0};
    // ASurfaceControl 直通路径：目标 vsync 边界时间（CLOCK_MONOTONIC ns）与窗口控制句柄。
    int64_t desiredPresentNs{0};
    int32_t dataspace{static_cast<int32_t>(ADATASPACE_SRGB)};
    std::shared_ptr<SurfaceControlHolder> surfaceControl;
};

// Presenter 节拍诊断窗口：对比实际 post 间隔与内容时间戳间隔，验证渲染是否均匀。
struct PresentPacingStats {
    int64_t lastPostNs{0};
    int64_t lastContentNs{0};
    uint64_t postSamples{0};
    int64_t postSumNs{0};
    int64_t postMinNs{0};
    int64_t postMaxNs{0};
    uint64_t contentSamples{0};
    int64_t contentSumNs{0};
    int64_t contentMinNs{0};
    int64_t contentMaxNs{0};
    uint64_t lateSamples{0};
    int64_t lateMaxNs{0};
    // SF OnComplete 回调相对该帧目标上屏时刻（desiredPresentNs）的延迟最大值：
    // AHB 租约必须持有到 OnComplete 之后才可复用，该值用于核对池容量余量。
    uint64_t releaseSamples{0};
    int64_t releaseLagMaxNs{0};

    void resetWindow() {
        postSamples = 0;
        postSumNs = 0;
        postMinNs = 0;
        postMaxNs = 0;
        contentSamples = 0;
        contentSumNs = 0;
        contentMinNs = 0;
        contentMaxNs = 0;
        lateSamples = 0;
        lateMaxNs = 0;
        releaseSamples = 0;
        releaseLagMaxNs = 0;
    }
};

// ASurfaceControl 直通输出：直接提交现成 AHB 并设置 desiredPresentTime，由 SurfaceFlinger
// 按真实 vsync 网格上屏，不再走 ANativeWindow_lock CPU 拷贝，也不再在等待期间持有 AHB 租约。
extern std::atomic<int64_t> g_vsyncLastNs;
extern std::atomic<int64_t> g_vsyncPeriodNs;

struct SurfaceControlApi {
    using CreateFromWindowFn = decltype(&ASurfaceControl_createFromWindow);
    using ReleaseFn = decltype(&ASurfaceControl_release);
    using TxCreateFn = decltype(&ASurfaceTransaction_create);
    using TxDeleteFn = decltype(&ASurfaceTransaction_delete);
    using TxApplyFn = decltype(&ASurfaceTransaction_apply);
    using TxSetBufferFn = decltype(&ASurfaceTransaction_setBuffer);
    using TxSetDesiredPresentTimeFn = decltype(&ASurfaceTransaction_setDesiredPresentTime);
    using TxSetBufferDataSpaceFn = decltype(&ASurfaceTransaction_setBufferDataSpace);
    using TxSetGeometryFn = decltype(&ASurfaceTransaction_setGeometry);
    using TxSetVisibilityFn = decltype(&ASurfaceTransaction_setVisibility);
    using TxSetOnCompleteFn = decltype(&ASurfaceTransaction_setOnComplete);
    using TxSetOnCommitFn =
        void (*)(ASurfaceTransaction*, void*, ASurfaceTransaction_OnCommit);
    using TxGetLatchTimeFn = decltype(&ASurfaceTransactionStats_getLatchTime);

    CreateFromWindowFn createFromWindow{nullptr};
    ReleaseFn release{nullptr};
    TxCreateFn txCreate{nullptr};
    TxDeleteFn txDelete{nullptr};
    TxApplyFn txApply{nullptr};
    TxSetBufferFn setBuffer{nullptr};
    TxSetDesiredPresentTimeFn setDesiredPresentTime{nullptr};
    TxSetBufferDataSpaceFn setBufferDataSpace{nullptr};
    TxSetGeometryFn setGeometry{nullptr};
    TxSetVisibilityFn setVisibility{nullptr};
    TxSetOnCompleteFn setOnComplete{nullptr};
    TxSetOnCommitFn setOnCommit{nullptr};
    TxGetLatchTimeFn getLatchTime{nullptr};
    bool loaded{false};
    bool ready{false};
};

SurfaceControlApi g_surfaceControlApi;

bool ensureSurfaceControlApiLoaded() {
    if (g_surfaceControlApi.loaded) {
        return g_surfaceControlApi.ready;
    }
    g_surfaceControlApi.loaded = true;
    void* lib = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
    auto resolve = [lib](const char* name) -> void* {
        void* sym = dlsym(RTLD_DEFAULT, name);
        if (sym == nullptr && lib != nullptr) {
            sym = dlsym(lib, name);
        }
        return sym;
    };
    auto& api = g_surfaceControlApi;
    api.createFromWindow = reinterpret_cast<SurfaceControlApi::CreateFromWindowFn>(
        resolve("ASurfaceControl_createFromWindow"));
    api.release = reinterpret_cast<SurfaceControlApi::ReleaseFn>(
        resolve("ASurfaceControl_release"));
    api.txCreate = reinterpret_cast<SurfaceControlApi::TxCreateFn>(
        resolve("ASurfaceTransaction_create"));
    api.txDelete = reinterpret_cast<SurfaceControlApi::TxDeleteFn>(
        resolve("ASurfaceTransaction_delete"));
    api.txApply = reinterpret_cast<SurfaceControlApi::TxApplyFn>(
        resolve("ASurfaceTransaction_apply"));
    api.setBuffer = reinterpret_cast<SurfaceControlApi::TxSetBufferFn>(
        resolve("ASurfaceTransaction_setBuffer"));
    api.setDesiredPresentTime =
        reinterpret_cast<SurfaceControlApi::TxSetDesiredPresentTimeFn>(
            resolve("ASurfaceTransaction_setDesiredPresentTime"));
    api.setBufferDataSpace =
        reinterpret_cast<SurfaceControlApi::TxSetBufferDataSpaceFn>(
            resolve("ASurfaceTransaction_setBufferDataSpace"));
    api.setGeometry = reinterpret_cast<SurfaceControlApi::TxSetGeometryFn>(
        resolve("ASurfaceTransaction_setGeometry"));
    api.setVisibility = reinterpret_cast<SurfaceControlApi::TxSetVisibilityFn>(
        resolve("ASurfaceTransaction_setVisibility"));
    api.setOnComplete = reinterpret_cast<SurfaceControlApi::TxSetOnCompleteFn>(
        resolve("ASurfaceTransaction_setOnComplete"));
    api.setOnCommit = reinterpret_cast<SurfaceControlApi::TxSetOnCommitFn>(
        resolve("ASurfaceTransaction_setOnCommit"));
    api.getLatchTime = reinterpret_cast<SurfaceControlApi::TxGetLatchTimeFn>(
        resolve("ASurfaceTransactionStats_getLatchTime"));
    api.ready = api.createFromWindow != nullptr && api.release != nullptr &&
                api.txCreate != nullptr && api.txDelete != nullptr &&
                api.txApply != nullptr && api.setBuffer != nullptr &&
                api.setDesiredPresentTime != nullptr &&
                api.setBufferDataSpace != nullptr && api.setGeometry != nullptr &&
                api.setVisibility != nullptr && api.setOnComplete != nullptr;
    if (!api.ready) {
        LOGW("stage3.3c: ASurfaceControl API unavailable; fallback ANativeWindow copy");
    }
    return api.ready;
}

struct SurfaceControlHolder {
    ASurfaceControl* control{nullptr};
    ~SurfaceControlHolder() {
        if (control != nullptr && g_surfaceControlApi.release != nullptr) {
            g_surfaceControlApi.release(control);
        }
    }
};

std::shared_ptr<SurfaceControlHolder> g_surfaceControlHolder;
std::atomic<bool> g_surfaceControlDirectEnabled{false};

struct SurfacePendingFrame {
    PresentFrame frame;
    uint64_t epoch{0};
    int64_t desiredPresentNs{0};
    int64_t commitNs{0};
};

std::mutex g_surfacePendingMutex;
std::unordered_map<uint64_t, SurfacePendingFrame> g_surfacePendingFrames;
uint64_t g_surfacePendingSeq{0};

std::mutex g_surfacePacingMutex;
PresentPacingStats g_surfaceLatchPacing;
uint64_t g_surfaceLatchFrames{0};

// 与 peanuts vka_present.c 一致：desiredPresentTime 传目标 vsync 前半个刷新周期，
// 确保 SurfaceFlinger 选中的是目标那一次刷新而不是下一次。
int64_t surfacePresentDesiredTxNs(int64_t desiredPresentNs) {
    const int64_t period = g_vsyncPeriodNs.load(std::memory_order_acquire);
    if (period >= 3'000'000LL && period <= 25'000'000LL) {
        return desiredPresentNs - period / 2;
    }
    return desiredPresentNs;
}

int64_t surfaceControlApplyLeadNs() {
    const int64_t period = g_vsyncPeriodNs.load(std::memory_order_acquire);
    if (period >= 3'000'000LL && period <= 25'000'000LL) {
        return period;
    }
    return 4'000'000LL;
}

struct LastPresentedFrame {
    ANativeWindow* window{nullptr};
    std::vector<uint8_t> rgba;
    int32_t width{0};
    int32_t height{0};
    int32_t displayWidth{0};
    int32_t displayHeight{0};
    uint32_t bytesPerPixel{4};
    uint64_t sourceFrame{0};
    uint32_t fallbackCount{0};
    std::chrono::steady_clock::time_point presentedAt{};
};

std::mutex g_presentMutex;
std::condition_variable g_presentCv;
std::deque<PresentFrame> g_presentQueue;
std::thread g_presentThread;
// 每次启动/停止 presenter 线程都会推进 epoch；旧线程即使仍阻塞在
// ANativeWindow_lock 中，返回后也会因 epoch 失效而退出且不再触碰新会话状态。
std::atomic<uint64_t> g_presenterEpoch{0};
// presenter 线程退出时记录自己的 epoch，停止路径可在有限时间内 join 回收，
// 仅在旧线程仍阻塞在 ANativeWindow_lock 时才回退 detach。
std::atomic<uint64_t> g_presenterExitedEpoch{0};
// cadence/重建清空 presenter 队列时推进，Frayxel 相位时钟据此重新锚定。
std::atomic<uint64_t> g_presentPhaseGeneration{0};
uint64_t g_presentEnqueued = 0;
uint64_t g_presentDropped = 0;
std::atomic<int32_t> g_presentQueueMax{2};
LastPresentedFrame g_lastPresentedFrame;

struct AdaptiveFramegenState {
    int64_t lastTimestampNs{0};
    double inputFpsEma{0.0};
    bool highInputBypass{false};
    uint32_t highInputFrames{0};
    uint32_t lowInputFrames{0};
    uint32_t slowLsfgFrames{0};
    uint32_t slowCooldownFrames{0};
    uint32_t cadenceBreakFrames{0};
    uint32_t interpSuppressFrames{0};
};

struct YuvToRgbaPushConstants {
    float srcUvScaleX{1.0F};
    float srcUvScaleY{1.0F};
};

std::atomic<int32_t> g_outputFrameRate{0};
std::atomic<int32_t> g_internalFramegenWidth{864};
std::atomic<int32_t> g_outputScalePercent{100};
std::atomic<int32_t> g_presentMode{0};
std::atomic<int32_t> g_slowLsfgThresholdMs{18};
std::atomic<bool> g_allowHighInputBypass{false};
std::atomic<int32_t> g_cadenceBreakMs{60};
std::atomic<uint64_t> g_adaptiveResetRequest{0};
AdaptiveFramegenState g_adaptive;
uint64_t g_adaptiveAppliedReset{0};

enum FramegenRuntimeMode : int32_t {
    kModeNormal = 0,
    kModeHighInputBypass = 1,
    kModeSlowCooldown = 2,
    kModeCadenceRecover = 3,
    kModeCatchup = 4,
};

std::atomic<uint64_t> g_statsRealFrames{0};
std::atomic<uint64_t> g_statsInterpolatedFrames{0};
std::atomic<uint64_t> g_statsBypassFrames{0};
std::atomic<uint64_t> g_statsRealOnlyFrames{0};
std::atomic<uint64_t> g_statsPresenterDrops{0};
std::atomic<uint64_t> g_statsFallbackFrames{0};
std::atomic<int32_t> g_statsQueueDepth{0};
std::atomic<int32_t> g_statsInputFpsTenths{0};
std::atomic<int32_t> g_statsMode{kModeNormal};
std::atomic<int32_t> g_statsLastLsfgWaitMs{0};
std::atomic<int32_t> g_statsLastBlitMs{0};
std::atomic<uint32_t> g_fxSlotBusyDrops{0};

std::mutex g_presentBufferPoolMutex;
std::vector<std::vector<uint8_t>> g_presentBufferPool;

constexpr uint64_t kFirstAvailableDeviceUuid = 0x1463ABACULL;
constexpr uint32_t kGenerationCount = 1; // 2x 插帧：每两帧之间生成 1 帧。
constexpr int64_t kSlowFrameMs = 16;
constexpr int64_t kSlowPresentMs = 8;
constexpr uint32_t kCadenceRecoverySuppressFrames = 1;
constexpr size_t kPresentBufferPoolMax = 3;
constexpr size_t kPresentBufferPoolMaxBytes = 96ULL * 1024ULL * 1024ULL;
constexpr bool kPreferHdrRgb10Present = true;

int64_t elapsedMs(std::chrono::steady_clock::time_point start,
                  std::chrono::steady_clock::time_point end) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
}

// 慢帧日志限频：重负载下避免每帧刷多条日志反过来占用 CPU/logd。
bool shouldLogSlowEvent() {
    static std::atomic<uint64_t> s_slowEventCount{0};
    const uint64_t count = s_slowEventCount.fetch_add(1, std::memory_order_relaxed) + 1;
    return count == 1 || (count % 60) == 0;
}

std::chrono::nanoseconds presenterIntervalForTarget(int32_t targetFps) {
    if (targetFps < 90) {
        return std::chrono::nanoseconds::zero();
    }
    const int32_t clampedFps = std::clamp(targetFps, 1, 240);
    return std::chrono::nanoseconds(1'000'000'000LL / clampedFps);
}

bool isUnsetTimePoint(std::chrono::steady_clock::time_point value) {
    return value.time_since_epoch().count() == 0;
}

// 真实 vsync 网格：通过 NDK AChoreographer 回调拿到 CLOCK_MONOTONIC 域的 vsync 时间，
// 参考 peanuts-native 的 RefreshMeter/vkgrid：用去极值均值估计真实刷新周期，再用
// 稳定的网格锚点过滤个别抖动/离格时间戳，对外只发布对齐后的网格边界。
std::atomic<int64_t> g_vsyncLastNs{0};
std::atomic<int64_t> g_vsyncPeriodNs{0};
std::atomic<uint64_t> g_vsyncSamples{0};
std::atomic<bool> g_vsyncMonitorStarted{false};

struct AdaptivePtsPlan {
    bool active{false};
    uint32_t interpCount{0};
    std::array<float, FX_MAX_OUTPUTS> phases{};
    // 真实帧吸附到输出网格后的内容时间戳（ns）：与插帧一起落在统一网格上，
    // 避免真实帧自身 PTS 抖动导致它和相邻插帧抢同一个 vsync 槽位。
    int64_t realContentNs{0};
    // 每个插帧对应的输出网格内容时间戳（ns），与 phases 一一对应。
    std::array<int64_t, FX_MAX_OUTPUTS> interpContentNs{};
};

AdaptivePtsPlan buildAdaptivePtsPlan(int64_t& lastNs,
                                     int64_t& anchorNs,
                                     int64_t& lastTick,
                                     int32_t& stateTargetFps,
                                     int64_t curNs,
                                     int32_t targetFps,
                                     uint32_t maxInterps) {
    AdaptivePtsPlan plan;
    plan.active = true;
    const int32_t clampedFps = std::clamp(targetFps, 30, 240);
    if (curNs <= 0 || targetFps < 30) {
        lastNs = 0;
        anchorNs = 0;
        lastTick = 0;
        stateTargetFps = 0;
        return plan;
    }
    // 首帧、时钟回退、目标帧率变化或长时间停顿：重新锚定输出网格，不生成插帧。
    if (lastNs <= 0 || curNs <= lastNs || stateTargetFps != clampedFps ||
        (curNs - lastNs) > 250'000'000LL) {
        lastNs = curNs;
        anchorNs = curNs;
        lastTick = 0;
        stateTargetFps = clampedFps;
        plan.realContentNs = curNs;
        return plan;
    }
    const int64_t fps = clampedFps;
    // 用有理数网格 q_k = anchor + round(k * 1e9 / fps) 计算刻度位置，避免
    // floor(1e9/fps) 截断误差随时间累积导致真实帧刻度多算一格、相位错位。
    auto tickTimeNs = [&](int64_t tick) -> int64_t {
        const __int128 num = static_cast<__int128>(tick) * 1'000'000'000LL;
        return anchorNs + static_cast<int64_t>((num + fps / 2) / fps);
    };
    const int64_t rel = curNs - anchorNs;
    // 吸附到最近的输出网格刻度：输入 PTS 抖动（实测 40fps 为 22/28ms 交替，
    // 约 ±3ms）小于半格时真实帧仍落在同一刻度，输出槽位不会来回跳。
    int64_t realTick = 0;
    {
        const __int128 num = static_cast<__int128>(rel) * fps;
        realTick = static_cast<int64_t>(
            (num + 500'000'000LL) / 1'000'000'000LL);
    }
    if (realTick < 0) {
        realTick = 0;
    }
    if (realTick <= lastTick) {
        realTick = lastTick + 1;
    }
    plan.realContentNs = tickTimeNs(realTick);
    const int64_t available = std::max<int64_t>(0, realTick - lastTick - 1);
    const uint32_t maxCount = std::min<uint32_t>(maxInterps, FX_MAX_OUTPUTS);
    uint32_t count = static_cast<uint32_t>(std::min<int64_t>(available, maxCount));
    if (available > static_cast<int64_t>(maxCount)) {
        count = maxCount;
    }
    // 插帧的运动插值比例按“吸附后真实帧占用的网格刻度”均匀分配：
    // 例如总跨度 3 格 → 1/3、2/3；4 格 → 1/4、2/4、3/4。
    // 不能直接用原始 PTS 比例再配吸附后的真实帧时间，否则真实帧前后会出现
    // 速度突变（如 8.3/8.3/11.6/5.0ms 交替），视觉上表现为拖影/重影感。
    const double tickSpan = static_cast<double>(std::max<int64_t>(1, realTick - lastTick));
    for (uint32_t i = 0; i < count; ++i) {
        int64_t tick = lastTick + 1 + static_cast<int64_t>(i);
        if (available > static_cast<int64_t>(maxCount)) {
            // 输入间隔过大、超出单帧最大生成能力时，在可用刻度内均匀取点，
            // 真实帧仍锚定在原绝对网格上，下一帧恢复网格计数。
            tick = lastTick +
                ((realTick - lastTick) * static_cast<int64_t>(i + 1U)) /
                    static_cast<int64_t>(count + 1U);
        }
        plan.interpContentNs[i] = tickTimeNs(tick);
        double alpha = static_cast<double>(tick - lastTick) / tickSpan;
        alpha = std::clamp(alpha, 1e-5, 0.99999);
        if (i > 0) {
            const double prevPhase = static_cast<double>(plan.phases[i - 1]);
            if (alpha <= prevPhase) {
                alpha = std::min(0.99999, prevPhase + 1e-5);
            }
        }
        plan.phases[i] = static_cast<float>(alpha);
    }
    plan.interpCount = count;
    lastTick = realTick;
    lastNs = curNs;
    stateTargetFps = clampedFps;
    return plan;
}

int64_t computeInterpContentTimestampNs(uint32_t interpIndex,
                                        uint32_t multiplier,
                                        int64_t frameTimestampNs,
                                        int64_t frameIntervalNs,
                                        bool adaptivePacing,
                                        const std::array<float, FX_MAX_OUTPUTS>& phases) {
    if (frameTimestampNs <= 0) {
        return 0;
    }
    int64_t span = frameIntervalNs;
    if (span <= 0) {
        const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
        std::chrono::nanoseconds nominal = presenterIntervalForTarget(targetFps);
        if (adaptivePacing && targetFps >= 30) {
            nominal = std::chrono::nanoseconds(
                1'000'000'000LL / std::clamp(targetFps, 30, 240));
        }
        span = nominal.count() * static_cast<int64_t>(std::max(2U, multiplier));
    }
    if (span <= 0) {
        return frameTimestampNs;
    }
    const int64_t prevTs = frameTimestampNs - span;
    if (adaptivePacing && interpIndex < FX_MAX_OUTPUTS) {
        const double alpha = std::clamp(
            static_cast<double>(phases[interpIndex]), 1e-5, 0.99999);
        return prevTs + static_cast<int64_t>(
            std::llround(static_cast<double>(span) * alpha));
    }
    const uint32_t m = std::max(2U, multiplier);
    return prevTs + (span * static_cast<int64_t>(interpIndex + 1U)) /
                        static_cast<int64_t>(m);
}

int64_t resolveInterpContentTimestampNs(
        uint32_t interpIndex,
        uint32_t multiplier,
        int64_t frameTimestampNs,
        int64_t frameIntervalNs,
        bool adaptivePacing,
        const std::array<float, FX_MAX_OUTPUTS>& phases,
        const std::array<int64_t, FX_MAX_OUTPUTS>& explicitNs) {
    if (adaptivePacing && interpIndex < FX_MAX_OUTPUTS &&
        explicitNs[interpIndex] > 0) {
        return explicitNs[interpIndex];
    }
    return computeInterpContentTimestampNs(
        interpIndex, multiplier, frameTimestampNs, frameIntervalNs,
        adaptivePacing, phases);
}

std::mutex g_outputPhaseMutex;
std::chrono::steady_clock::time_point g_outputPhaseNextAt{};
int64_t g_outputPhaseNominalPostNs{0};
int64_t g_outputPhaseLastBoundaryNs{0};
uint64_t g_outputPhaseAppliedGeneration{0};
// PTS → 刷新率槽位调度状态（由内容时间戳 + 节奏延迟映射到真实 vsync 网格）。
bool g_outputPtsAnchored{false};
int64_t g_outputPtsBaseOffsetNs{0};
// 迟到重排累计平移量（仅用于输出积压判定时扣除，避免把主动平移当成积压触发重同步）。
int64_t g_outputPtsLateShiftNs{0};
// 迟到平移的池安全预算：由 dispatch 每帧按最大池容量计算后发布给输出排期使用。
std::atomic<int64_t> g_outputPoolBaseInterpLeadNs{0};
std::atomic<int64_t> g_outputPoolOutPeriodNs{8'333'333};
std::atomic<int64_t> g_outputMaxExtraDelayNs{0};
int64_t g_outputPtsLastBoundaryNs{0};

int64_t currentOutputPtsLateShiftNs() {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    return g_outputPtsLateShiftNs;
}

// 锚点本身的基础偏移（不含迟到平移累计量），用于按真实内容前瞻限制节奏延迟/平移预算。
int64_t currentOutputPtsAnchorOffsetNs() {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    return g_outputPtsBaseOffsetNs - g_outputPtsLateShiftNs;
}

// 源帧率切换后旧锚点的 burstLead/迟到平移可能让 baseOffset 超过当前输入帧率下池可承受的
// 内容前瞻（例如 40fps 阶段锚点 ~65ms，切到 120fps 后 realOutput 6 槽×8.33ms 只有 50ms）。
// 调度时已有 g_outputPtsLastBoundaryNs 单调约束，降低 baseOffset 只会在旧槽位上保留最新帧，
// 不会让 SF 收到时间倒退的 desiredPresentTime；这里把总 baseOffset 钳到安全上限并同步收缩
// lateShift 记账，后续按当前帧率/池容量继续正常排期。
void capOutputPtsBaseOffsetNs(int64_t maxBaseOffsetNs) {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    if (!g_outputPtsAnchored || maxBaseOffsetNs <= 0 ||
        g_outputPtsBaseOffsetNs <= maxBaseOffsetNs) {
        return;
    }
    const int64_t anchorOffsetNs = g_outputPtsBaseOffsetNs - g_outputPtsLateShiftNs;
    const int64_t oldBase = g_outputPtsBaseOffsetNs;
    const int64_t oldLate = g_outputPtsLateShiftNs;
    g_outputPtsBaseOffsetNs = maxBaseOffsetNs;
    g_outputPtsLateShiftNs = std::max<int64_t>(0, maxBaseOffsetNs - anchorOffsetNs);
    static std::atomic<uint64_t> sBaseCaps{0};
    const uint64_t caps = sBaseCaps.fetch_add(1, std::memory_order_relaxed) + 1;
    if (caps <= 4 || (caps % 120) == 0) {
        LOGW("stage3.3d: pts anchor base offset capped %.2f->%.2fms "
             "(lateShift %.2f->%.2fms caps=%llu)",
             static_cast<double>(oldBase) / 1e6,
             static_cast<double>(g_outputPtsBaseOffsetNs) / 1e6,
             static_cast<double>(oldLate) / 1e6,
             static_cast<double>(g_outputPtsLateShiftNs) / 1e6,
             static_cast<unsigned long long>(caps));
    }
}
int64_t g_outputPtsLastContentNs{0};

void resetOutputPhaseClockInternal(bool preservePtsAnchor) {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    g_outputPhaseNextAt = {};
    g_outputPhaseNominalPostNs = 0;
    g_outputPhaseLastBoundaryNs = 0;
    if (!preservePtsAnchor) {
        g_outputPtsAnchored = false;
        g_outputPtsBaseOffsetNs = 0;
        g_outputPtsLateShiftNs = 0;
    }
    g_outputPtsLastBoundaryNs = 0;
    g_outputPtsLastContentNs = 0;
    g_outputPhaseAppliedGeneration =
        g_presentPhaseGeneration.load(std::memory_order_acquire);
}

void resetOutputPhaseClock() {
    resetOutputPhaseClockInternal(false);
}

// 仅清除 PTS 槽位锚点（不推进 phaseGeneration，避免影响旧相位时钟）。
// 用于输入帧间隔估计被修正后重建锚点，把输出排期拉回缓冲池可承受的前瞻范围。
void invalidateOutputPtsAnchor() {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    g_outputPtsAnchored = false;
    g_outputPtsBaseOffsetNs = 0;
    g_outputPtsLateShiftNs = 0;
    g_outputPtsLastBoundaryNs = 0;
    g_outputPtsLastContentNs = 0;
}

// 自适应重同步只重置输出排期与积压，不丢弃 PTS 锚点：
// 临时突发晚到后下一帧仍回到原刷新槽位，避免把一次性抖动固化成永久延迟。
void resetOutputPhaseClockForResync() {
    resetOutputPhaseClockInternal(true);
}

// 相位时钟：按目标输出帧率给出每张插帧/配对真实帧的目标展示时间，
// 让同一输入帧产生的多张输出在时间轴上均匀铺开，而不是集中突发上屏。
// 可选的输入抖动缓冲会先在起始/重建时预置 extraLead，使输出时间轴整体后移，
// 用来吸收一定范围内的输入晚到而不必立即触发重同步。
std::chrono::steady_clock::time_point assignOutputPhaseDue(int64_t* outDesiredPresentNs) {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    if (outDesiredPresentNs != nullptr) {
        *outDesiredPresentNs = 0;
    }
    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    std::chrono::nanoseconds interval = presenterIntervalForTarget(targetFps);
    if (g_adaptivePtsEnabled.load(std::memory_order_acquire) && targetFps >= 30) {
        interval = std::chrono::nanoseconds(
            1'000'000'000LL / std::clamp(targetFps, 30, 240));
    }
    if (interval <= std::chrono::nanoseconds::zero()) {
        return {};
    }
    const int64_t extraLeadNs =
        std::max<int64_t>(0, g_inputJitterBufferExtraNs.load(std::memory_order_acquire));
    const auto now = std::chrono::steady_clock::now();
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    const int64_t intervalNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
    const uint64_t phaseGeneration =
        g_presentPhaseGeneration.load(std::memory_order_acquire);
    if (phaseGeneration != g_outputPhaseAppliedGeneration) {
        g_outputPhaseAppliedGeneration = phaseGeneration;
        g_outputPhaseNominalPostNs = 0;
        g_outputPhaseLastBoundaryNs = 0;
        g_outputPhaseNextAt = {};
    }
    const bool surfaceDirect = outDesiredPresentNs != nullptr &&
        g_surfaceControlDirectEnabled.load(std::memory_order_acquire);
    const int64_t lastVsync = g_vsyncLastNs.load(std::memory_order_acquire);
    const int64_t vsyncPeriod = g_vsyncPeriodNs.load(std::memory_order_acquire);
    const bool vsyncGridReady =
        lastVsync > 0 && vsyncPeriod >= 3'000'000LL &&
        nowNs - lastVsync <= 200'000'000LL &&
        lastVsync <= nowNs + 50'000'000LL;
    if (!vsyncGridReady) {
        // 没有真实 vsync 信息时退回旧的名义相位时钟。
        g_outputPhaseNominalPostNs = 0;
        g_outputPhaseLastBoundaryNs = 0;
        const auto presentLead = interval * 5 / 4;
        const auto earliestDue = now + presentLead;
        if (isUnsetTimePoint(g_outputPhaseNextAt) ||
            now - g_outputPhaseNextAt > interval * 3 ||
            g_outputPhaseNextAt > now + interval * 3) {
            g_outputPhaseNextAt = earliestDue;
        }
        if (g_outputPhaseNextAt < earliestDue) {
            g_outputPhaseNextAt = earliestDue;
        }
        const auto due = g_outputPhaseNextAt;
        g_outputPhaseNextAt += interval;
        return due;
    }

    // 用累计名义时间轴（不是每帧吸附后的边界）做最近 vsync 对齐：这样即使名义
    // 120Hz 与测得面板周期(如 8.286ms)有微小差异，也按 nearest 网格推进，不会因
    // 几十微秒误差被 ceil 跳过整整一个 vsync。
    // ASurfaceControl 直通路径的 desiredPresentTime 直接就是 vsync 边界；旧拷贝路径
    // 仍需在边界后 3ms 完成 post。两种模式都把目标约束在足够预留的网格点上。
    constexpr int64_t kPostAfterVsyncNs = 3'000'000LL;
    const int64_t leadNs =
        surfaceDirect ? surfaceControlApplyLeadNs() : (intervalNs / 4);
    const int64_t minPostNs = nowNs + leadNs;
    if (g_outputPhaseNominalPostNs <= 0) {
        g_outputPhaseNominalPostNs = minPostNs + extraLeadNs;
    } else {
        g_outputPhaseNominalPostNs += intervalNs;
    }
    if (g_outputPhaseNominalPostNs < minPostNs - intervalNs) {
        g_outputPhaseNominalPostNs = minPostNs + extraLeadNs;
    }
    const int64_t maxAheadNs = nowNs + intervalNs * 3 + extraLeadNs;
    if (g_outputPhaseNominalPostNs > maxAheadNs) {
        g_outputPhaseNominalPostNs = minPostNs + extraLeadNs;
    }
    auto nearestGridNs = [&](int64_t targetNs) -> int64_t {
        const int64_t rel = targetNs - lastVsync;
        const int64_t k = rel >= 0
            ? (rel + vsyncPeriod / 2) / vsyncPeriod
            : -((-rel + vsyncPeriod / 2) / vsyncPeriod);
        return lastVsync + k * vsyncPeriod;
    };
    auto ceilGridNs = [&](int64_t targetNs) -> int64_t {
        if (targetNs <= lastVsync) {
            return lastVsync + vsyncPeriod;
        }
        const int64_t rel = targetNs - lastVsync;
        return lastVsync + ((rel + vsyncPeriod - 1) / vsyncPeriod) * vsyncPeriod;
    };
    const int64_t postOffsetNs = surfaceDirect ? 0 : kPostAfterVsyncNs;
    int64_t desiredBoundaryNs = g_outputPhaseNominalPostNs - postOffsetNs;
    int64_t boundaryNs = nearestGridNs(desiredBoundaryNs);
    const int64_t minBoundaryNs = minPostNs - postOffsetNs;
    if (boundaryNs < minBoundaryNs) {
        boundaryNs = ceilGridNs(minBoundaryNs);
    }
    if (g_outputPhaseLastBoundaryNs > 0 &&
        boundaryNs <= g_outputPhaseLastBoundaryNs) {
        boundaryNs = g_outputPhaseLastBoundaryNs + vsyncPeriod;
    }
    if (boundaryNs > nowNs + intervalNs * 3 + vsyncPeriod + extraLeadNs) {
        g_outputPhaseNominalPostNs = minPostNs + extraLeadNs;
        boundaryNs = ceilGridNs(minBoundaryNs);
        if (g_outputPhaseLastBoundaryNs > 0 &&
            boundaryNs <= g_outputPhaseLastBoundaryNs) {
            boundaryNs = g_outputPhaseLastBoundaryNs + vsyncPeriod;
        }
    }
    g_outputPhaseLastBoundaryNs = boundaryNs;
    const int64_t chosenPostNs = boundaryNs + postOffsetNs;
    if (chosenPostNs > g_outputPhaseNominalPostNs) {
        g_outputPhaseNominalPostNs = chosenPostNs;
    }
    if (outDesiredPresentNs != nullptr && surfaceDirect) {
        *outDesiredPresentNs = boundaryNs;
    }
    return std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(chosenPostNs)));
}

// PTS 槽位调度：把输出帧的内容 PTS 映射到真实刷新率 vsync 网格。
// 锚点只在首帧/重置后建立一次，之后保持固定偏移，输入抖动不会被反复重锚，
// 而是由节奏延迟（固定/动态）吸收；同一槽位出现多帧时由入队路径丢弃旧帧。
void anchorOutputPtsClock(int64_t inputPtsNs,
                          int64_t arrivalNowNs,
                          int64_t burstLeadNs) {
    if (inputPtsNs <= 0 || arrivalNowNs <= 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    // PTS 锚点只在 resetOutputPhaseClock()/invalidateOutputPtsAnchor() 时显式清除，
    // 不随 cadence break 清队列而重建：断档后的首帧往往晚到，若重建锚点会把一次性
    // 到达滞后永久写进 baseOffset，抬高整段会话的显示前瞻并挤占 realOutput 槽位。
    if (g_outputPtsAnchored) {
        return;
    }
    const int64_t lastVsync = g_vsyncLastNs.load(std::memory_order_acquire);
    const int64_t vsyncPeriod = g_vsyncPeriodNs.load(std::memory_order_acquire);
    const bool vsyncGridReady =
        lastVsync > 0 && vsyncPeriod >= 3'000'000LL &&
        arrivalNowNs - lastVsync <= 200'000'000LL &&
        lastVsync <= arrivalNowNs + 50'000'000LL;
    if (!vsyncGridReady) {
        return;
    }
    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    if (targetFps < 30) {
        return;
    }
    const std::chrono::nanoseconds interval(
        1'000'000'000LL / std::clamp(targetFps, 30, 240));
    const int64_t intervalNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
    constexpr int64_t kPostAfterVsyncNs = 3'000'000LL;
    const bool surfaceDirect =
        g_surfaceControlDirectEnabled.load(std::memory_order_acquire);
    const int64_t leadNs =
        surfaceDirect ? surfaceControlApplyLeadNs() : (intervalNs / 4);
    const int64_t postOffsetNs = surfaceDirect ? 0 : kPostAfterVsyncNs;
    const int64_t minBoundaryNs =
        arrivalNowNs + leadNs + std::max<int64_t>(0, burstLeadNs) - postOffsetNs;
    int64_t boundaryNs = lastVsync + vsyncPeriod;
    if (minBoundaryNs > lastVsync) {
        const int64_t rel = minBoundaryNs - lastVsync;
        boundaryNs = lastVsync +
            ((rel + vsyncPeriod - 1) / vsyncPeriod) * vsyncPeriod;
    }
    g_outputPtsBaseOffsetNs = boundaryNs - inputPtsNs;
    g_outputPtsLateShiftNs = 0;
    g_outputPtsAnchored = true;
    g_outputPtsLastBoundaryNs = 0;
    g_outputPtsLastContentNs = inputPtsNs;
    LOGI("stage3.3d: pts slot anchor pts=%lld arrival=%lld boundary=%lld offset=%lld "
         "burstLead=%.2fms delay=%.2fms surface=%d",
         static_cast<long long>(inputPtsNs),
         static_cast<long long>(arrivalNowNs),
         static_cast<long long>(boundaryNs),
         static_cast<long long>(g_outputPtsBaseOffsetNs),
         static_cast<double>(burstLeadNs) / 1e6,
         static_cast<double>(g_outputPacingDelayNs.load(std::memory_order_acquire)) / 1e6,
         static_cast<int>(surfaceDirect));
}

bool assignOutputPtsSlotDue(int64_t contentTimestampNs,
                            std::chrono::steady_clock::time_point* outDueAt,
                            int64_t* outDesiredPresentNs,
                            bool catchupImmediate = false) {
    if (outDueAt != nullptr) {
        *outDueAt = {};
    }
    if (outDesiredPresentNs != nullptr) {
        *outDesiredPresentNs = 0;
    }
    if (contentTimestampNs <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    const int64_t lastVsync = g_vsyncLastNs.load(std::memory_order_acquire);
    const int64_t vsyncPeriod = g_vsyncPeriodNs.load(std::memory_order_acquire);
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const bool vsyncGridReady =
        lastVsync > 0 && vsyncPeriod >= 3'000'000LL &&
        nowNs - lastVsync <= 200'000'000LL &&
        lastVsync <= nowNs + 50'000'000LL;
    if (!vsyncGridReady) {
        return false;
    }
    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    if (targetFps < 30) {
        return false;
    }
    const std::chrono::nanoseconds interval(
        1'000'000'000LL / std::clamp(targetFps, 30, 240));
    const int64_t intervalNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
    constexpr int64_t kPostAfterVsyncNs = 3'000'000LL;
    const bool surfaceDirect =
        g_surfaceControlDirectEnabled.load(std::memory_order_acquire);
    const int64_t leadNs =
        surfaceDirect ? surfaceControlApplyLeadNs() : (intervalNs / 4);
    const int64_t postOffsetNs = surfaceDirect ? 0 : kPostAfterVsyncNs;
    if (catchupImmediate) {
        // 追赶模式：断流后瞬间堆积的大量帧不插帧、不加节奏延迟、不做迟到平移，
        // 真实帧直接排到最近可呈现 vsync；同槽由入队去重保留最新帧，快速丢弃过期积压，
        // 追平到正常延迟后由 dispatch 退出追赶并恢复正常插帧/锚点排期。
        int64_t boundaryNs = lastVsync + vsyncPeriod;
        const int64_t catchupMinBoundaryNs = nowNs + leadNs - postOffsetNs;
        if (catchupMinBoundaryNs > lastVsync) {
            const int64_t minRel = catchupMinBoundaryNs - lastVsync;
            boundaryNs = lastVsync +
                ((minRel + vsyncPeriod - 1) / vsyncPeriod) * vsyncPeriod;
        }
        if (g_outputPtsLastBoundaryNs > 0 && boundaryNs < g_outputPtsLastBoundaryNs) {
            boundaryNs = g_outputPtsLastBoundaryNs;
        }
        g_outputPtsLastBoundaryNs = std::max(g_outputPtsLastBoundaryNs, boundaryNs);
        g_outputPtsLastContentNs = contentTimestampNs;
        const int64_t chosenPostNs = boundaryNs + postOffsetNs;
        if (outDueAt != nullptr) {
            *outDueAt = std::chrono::steady_clock::time_point(
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::nanoseconds(chosenPostNs)));
        }
        if (outDesiredPresentNs != nullptr && surfaceDirect) {
            *outDesiredPresentNs = boundaryNs;
        }
        return true;
    }
    if (!g_outputPtsAnchored) {
        return false;
    }
    const int64_t delayNs =
        std::max<int64_t>(0, g_outputPacingDelayNs.load(std::memory_order_acquire));
    const int64_t targetNs =
        contentTimestampNs + g_outputPtsBaseOffsetNs + delayNs;
    const int64_t rel = targetNs - lastVsync;
    const int64_t k = rel >= 0
        ? (rel + vsyncPeriod / 2) / vsyncPeriod
        : -((-rel + vsyncPeriod / 2) / vsyncPeriod);
    int64_t boundaryNs = lastVsync + k * vsyncPeriod;
    const int64_t minBoundaryNs = nowNs + leadNs - postOffsetNs;
    if (boundaryNs < minBoundaryNs) {
        // 迟到重排：映射时间相对到达时间的滞后已超过当前排期预算（排期目标落到最小呈现
        // 提前量之后）。旧逻辑把每个输出单独钳到同一 vsync，会让同一帧的插帧/真实帧或
        // 网络突发多帧的输出互相同槽覆盖，画面一次跳过 40~100ms。这里改为把整条 PTS
        // 输出时间轴按 vsync 整数倍向前平移，使当前输出落到下一个可呈现槽位，后续输出
        // 保持原有 8.33ms 相对间距，不再同槽覆盖。
        int64_t targetBoundaryNs = lastVsync + vsyncPeriod;
        if (minBoundaryNs > lastVsync) {
            const int64_t minRel = minBoundaryNs - lastVsync;
            targetBoundaryNs = lastVsync +
                ((minRel + vsyncPeriod - 1) / vsyncPeriod) * vsyncPeriod;
        }
        if (g_outputPtsLastBoundaryNs > 0 &&
            targetBoundaryNs <= g_outputPtsLastBoundaryNs) {
            // 与上一帧已排出的槽位冲突时顺延一个 vsync，保留上一帧内容而不是同槽替换。
            targetBoundaryNs = g_outputPtsLastBoundaryNs + vsyncPeriod;
        }
        const int64_t shiftNs = targetBoundaryNs - boundaryNs;
        if (shiftNs > 0) {
            // 迟到平移必须受最大 AHB 池安全延迟预算限制：总有效延迟（节奏延迟 + 累计平移）
            // 超过池安全余量后，buffer 会在显示扫描期间被复用产生重影。
            const int64_t maxExtraDelayNs =
                g_outputMaxExtraDelayNs.load(std::memory_order_acquire);
            const int64_t remainingShiftNs =
                maxExtraDelayNs - delayNs - g_outputPtsLateShiftNs;
            int64_t appliedShiftNs = 0;
            if (remainingShiftNs >= vsyncPeriod) {
                const int64_t maxAlignedShiftNs =
                    (remainingShiftNs / vsyncPeriod) * vsyncPeriod;
                appliedShiftNs = std::min(shiftNs, maxAlignedShiftNs);
            }
            if (appliedShiftNs > 0) {
                g_outputPtsBaseOffsetNs += appliedShiftNs;
                g_outputPtsLateShiftNs += appliedShiftNs;
                if (g_context != nullptr && g_vk != nullptr &&
                    g_vk->device != VK_NULL_HANDLE) {
                    ContextResources& shiftCtx = *g_context;
                    const int64_t baseLeadMargin =
                        g_outputPoolBaseInterpLeadNs.load(std::memory_order_acquire);
                    const int64_t outPeriod =
                        g_outputPoolOutPeriodNs.load(std::memory_order_acquire);
                    if (outPeriod > 0) {
                        const int64_t needInterpNs =
                            delayNs + g_outputPtsLateShiftNs + baseLeadMargin;
                        const uint32_t wantInterp = std::clamp<uint32_t>(
                            static_cast<uint32_t>(
                                (needInterpNs + outPeriod - 1) / outPeriod),
                            4U,
                            std::clamp(shiftCtx.interpPoolMax, 1U, kMaxInterpOutputBuffers));
                        if (shiftCtx.interpOutputCount.load(std::memory_order_acquire) <
                            wantInterp) {
                            ensureInterpOutputBufferCount(shiftCtx, wantInterp);
                        }
                    }
                }
                if (appliedShiftNs == shiftNs) {
                    boundaryNs = targetBoundaryNs;
                } else {
                    boundaryNs += appliedShiftNs;
                }
                static std::atomic<uint64_t> sLateShifts{0};
                const uint64_t shifts =
                    sLateShifts.fetch_add(1, std::memory_order_relaxed) + 1;
                if (shifts <= 8 || (shifts % 60) == 0) {
                    if (appliedShiftNs == shiftNs) {
                        LOGW("stage3.3d: late timeline shift +%.2fms lag=%.2fms "
                             "totalShift=%.2fms lastBoundary=%lld",
                             static_cast<double>(appliedShiftNs) / 1e6,
                             static_cast<double>(minBoundaryNs - targetNs) / 1e6,
                             static_cast<double>(g_outputPtsLateShiftNs) / 1e6,
                             static_cast<long long>(g_outputPtsLastBoundaryNs));
                    } else {
                        LOGW("stage3.3d: late timeline shift capped %.2f->%.2fms "
                             "lag=%.2fms totalShift=%.2fms maxExtra=%.2fms",
                             static_cast<double>(shiftNs) / 1e6,
                             static_cast<double>(appliedShiftNs) / 1e6,
                             static_cast<double>(minBoundaryNs - targetNs) / 1e6,
                             static_cast<double>(g_outputPtsLateShiftNs) / 1e6,
                             static_cast<double>(maxExtraDelayNs) / 1e6);
                    }
                }
            }
        }
    }
    if (boundaryNs < minBoundaryNs) {
        // 迟到平移被池安全预算截断（或预算已用尽）时，沿用最小呈现边界兜底。
        if (minBoundaryNs <= lastVsync) {
            boundaryNs = lastVsync + vsyncPeriod;
        } else {
            const int64_t minRel = minBoundaryNs - lastVsync;
            boundaryNs = lastVsync +
                ((minRel + vsyncPeriod - 1) / vsyncPeriod) * vsyncPeriod;
        }
    }
    if (g_outputPtsLastBoundaryNs > 0 && boundaryNs < g_outputPtsLastBoundaryNs) {
        // PTS 抖动导致目标槽位回退时复用最后槽位，由入队去重决定保留新帧。
        boundaryNs = g_outputPtsLastBoundaryNs;
    }
    g_outputPtsLastBoundaryNs =
        std::max(g_outputPtsLastBoundaryNs, boundaryNs);
    g_outputPtsLastContentNs = contentTimestampNs;
    const int64_t chosenPostNs = boundaryNs + postOffsetNs;
    if (outDueAt != nullptr) {
        *outDueAt = std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(chosenPostNs)));
    }
    if (outDesiredPresentNs != nullptr && surfaceDirect) {
        *outDesiredPresentNs = boundaryNs;
    }
    return true;
}

std::chrono::steady_clock::time_point assignOutputPhaseDueForContent(
    int64_t contentTimestampNs,
    bool preferPtsSlots,
    int64_t* outDesiredPresentNs,
    bool catchupImmediate = false) {
    if (outDesiredPresentNs != nullptr) {
        *outDesiredPresentNs = 0;
    }
    if ((preferPtsSlots || catchupImmediate) && contentTimestampNs > 0) {
        std::chrono::steady_clock::time_point dueAt{};
        if (assignOutputPtsSlotDue(contentTimestampNs, &dueAt, outDesiredPresentNs,
                                   catchupImmediate)) {
            return dueAt;
        }
    }
    return assignOutputPhaseDue(outDesiredPresentNs);
}

// 估算当前输出相位时钟相对稳态的积压量（纳秒）。用于重同步判定：
// 只在输出排期已经明显超出正常提前量时触发，避免小抖动频繁丢插帧。
int64_t outputPhaseBacklogExcessNs(int64_t nowNs,
                                   int64_t extraLeadNs,
                                   int32_t targetFps,
                                   int64_t intervalNs) {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    if (g_outputPhaseLastBoundaryNs <= 0) {
        return 0;
    }
    const int64_t vsyncPeriod = g_vsyncPeriodNs.load(std::memory_order_acquire);
    const int64_t leadNs = (vsyncPeriod >= 3'000'000LL && vsyncPeriod <= 25'000'000LL)
        ? vsyncPeriod
        : (intervalNs / 4);
    const int64_t steadySlackNs = extraLeadNs + leadNs + intervalNs;
    return std::max<int64_t>(
        0, g_outputPhaseLastBoundaryNs - nowNs - steadySlackNs);
}

// PTS 槽位模式下的输出积压：最后排期边界超出“正常前瞻（延迟 + 突发前瞻）+ 迟到平移量”的部分。
// 迟到平移是主动吸收到达迟到，必须从积压里扣除，避免平移后被误判成输出积压而清队列重同步。
int64_t outputPtsBacklogExcessNs(int64_t nowNs, int64_t baseLeadNs) {
    std::lock_guard<std::mutex> lock(g_outputPhaseMutex);
    if (g_outputPtsLastBoundaryNs <= 0) {
        return 0;
    }
    const int64_t slackNs = baseLeadNs + g_outputPtsLateShiftNs;
    return std::max<int64_t>(0, g_outputPtsLastBoundaryNs - nowNs - slackNs);
}

using VsPost64Fn = void (*)(void*, void (*)(int64_t, void*), void*);
using VsPost32Fn = void (*)(void*, void (*)(long, void*), void*);
void* g_vsyncChoreographer = nullptr;
VsPost64Fn g_vsyncPost64 = nullptr;
VsPost32Fn g_vsyncPost32 = nullptr;

constexpr int kVsyncGapWindow = 32;
int64_t g_vsyncRawLastNs = 0;
int64_t g_vsyncRawGaps[kVsyncGapWindow]{};
uint32_t g_vsyncRawGapCount = 0;
uint32_t g_vsyncRawGapNext = 0;
int64_t g_vsyncGridAnchorNs = 0;
int64_t g_vsyncGridPeriodNs = 0;
int64_t g_vsyncGridLastNs = 0;
uint32_t g_vsyncOffGridCount = 0;

void scheduleNextVsyncCallback();

int64_t estimateVsyncPeriodNs() {
    if (g_vsyncRawGapCount < 8u) {
        return 0;
    }
    int64_t sorted[kVsyncGapWindow]{};
    std::copy(g_vsyncRawGaps, g_vsyncRawGaps + g_vsyncRawGapCount, sorted);
    std::sort(sorted, sorted + g_vsyncRawGapCount);
    // 去掉两端各 1/8 的异常值（回调偶发抖动会制造短间隔/长间隔），对中间取均值。
    const uint32_t trim = g_vsyncRawGapCount / 8u;
    int64_t sum = 0;
    uint32_t n = 0;
    for (uint32_t i = trim; i + trim < g_vsyncRawGapCount; ++i) {
        sum += sorted[i];
        ++n;
    }
    return n > 0 ? sum / static_cast<int64_t>(n) : 0;
}

void recordVsyncTimestamp(int64_t frameTimeNs) {
    if (frameTimeNs > 0) {
        if (g_vsyncRawLastNs > 0 && frameTimeNs > g_vsyncRawLastNs) {
            const int64_t delta = frameTimeNs - g_vsyncRawLastNs;
            if (delta >= 3'000'000LL && delta <= 25'000'000LL) {
                g_vsyncRawGaps[g_vsyncRawGapNext] = delta;
                g_vsyncRawGapNext = (g_vsyncRawGapNext + 1u) % kVsyncGapWindow;
                if (g_vsyncRawGapCount < static_cast<uint32_t>(kVsyncGapWindow)) {
                    ++g_vsyncRawGapCount;
                }
            }
        }
        g_vsyncRawLastNs = frameTimeNs;

        int64_t period = estimateVsyncPeriodNs();
        if (period < 3'000'000LL || period > 25'000'000LL) {
            period = 0;
        }
        if (period > 0) {
            // 刷新模式变化超过 1% 时重建网格锚点；小抖动不重锚，避免网格相位来回跳。
            if (g_vsyncGridPeriodNs == 0 ||
                std::llabs(period - g_vsyncGridPeriodNs) * 100 > g_vsyncGridPeriodNs) {
                g_vsyncGridPeriodNs = period;
                g_vsyncGridAnchorNs = frameTimeNs;
                g_vsyncGridLastNs = frameTimeNs;
                g_vsyncOffGridCount = 0;
                g_vsyncPeriodNs.store(period, std::memory_order_release);
                g_vsyncLastNs.store(frameTimeNs, std::memory_order_release);
                static int64_t s_lastLogPeriod = 0;
                if (s_lastLogPeriod == 0 ||
                    std::llabs(period - s_lastLogPeriod) > 20'000LL) {
                    s_lastLogPeriod = period;
                    LOGI("stage3.3c: vsync grid period=%lldns (%.3f Hz)",
                         static_cast<long long>(period),
                         1e9 / static_cast<double>(period));
                }
            } else if (g_vsyncGridAnchorNs > 0) {
                const int64_t rel = frameTimeNs - g_vsyncGridAnchorNs;
                const int64_t k = rel >= 0
                    ? (rel + g_vsyncGridPeriodNs / 2) / g_vsyncGridPeriodNs
                    : -((-rel + g_vsyncGridPeriodNs / 2) / g_vsyncGridPeriodNs);
                const int64_t aligned =
                    g_vsyncGridAnchorNs + k * g_vsyncGridPeriodNs;
                if (std::llabs(frameTimeNs - aligned) <= g_vsyncGridPeriodNs / 4) {
                    g_vsyncOffGridCount = 0;
                    if (aligned > g_vsyncGridLastNs) {
                        g_vsyncGridLastNs = aligned;
                    }
                    g_vsyncLastNs.store(g_vsyncGridLastNs, std::memory_order_release);
                } else if (++g_vsyncOffGridCount >= 8u) {
                    // 连续离格：视为网格/刷新模式变化，重新锚定（类似 peanuts vkpanel_sample）。
                    g_vsyncGridAnchorNs = frameTimeNs;
                    g_vsyncGridLastNs = frameTimeNs;
                    g_vsyncOffGridCount = 0;
                    g_vsyncLastNs.store(frameTimeNs, std::memory_order_release);
                }
            }
        }
        g_vsyncSamples.fetch_add(1, std::memory_order_relaxed);
    }
    scheduleNextVsyncCallback();
}

void onVsyncCallback64(int64_t frameTimeNs, void*) {
    recordVsyncTimestamp(frameTimeNs);
}

void onVsyncCallback32(long frameTimeNs, void*) {
    recordVsyncTimestamp(static_cast<int64_t>(frameTimeNs));
}

void scheduleNextVsyncCallback() {
    if (g_vsyncChoreographer == nullptr) {
        return;
    }
    if (g_vsyncPost64 != nullptr) {
        g_vsyncPost64(g_vsyncChoreographer, onVsyncCallback64, nullptr);
    } else if (g_vsyncPost32 != nullptr) {
        g_vsyncPost32(g_vsyncChoreographer, onVsyncCallback32, nullptr);
    }
}

void vsyncMonitorThreadMain() {
    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    if (looper == nullptr) {
        LOGW("stage3.3c: vsync monitor ALooper_prepare failed");
        return;
    }
    void* libAndroid = dlopen("libandroid.so", RTLD_LAZY | RTLD_LOCAL);
    auto resolve = [libAndroid](const char* name) -> void* {
        void* sym = dlsym(RTLD_DEFAULT, name);
        if (sym == nullptr && libAndroid != nullptr) {
            sym = dlsym(libAndroid, name);
        }
        return sym;
    };
    using GetInstanceFn = void* (*)();
    auto getInstance =
        reinterpret_cast<GetInstanceFn>(resolve("AChoreographer_getInstance"));
    g_vsyncPost64 = reinterpret_cast<VsPost64Fn>(
        resolve("AChoreographer_postFrameCallback64"));
    g_vsyncPost32 = reinterpret_cast<VsPost32Fn>(
        resolve("AChoreographer_postFrameCallback"));
    if (getInstance == nullptr ||
        (g_vsyncPost64 == nullptr && g_vsyncPost32 == nullptr)) {
        LOGW("stage3.3c: vsync monitor unavailable (AChoreographer symbols missing)");
        return;
    }
    g_vsyncChoreographer = getInstance();
    if (g_vsyncChoreographer == nullptr) {
        LOGW("stage3.3c: vsync monitor AChoreographer_getInstance failed");
        return;
    }
    scheduleNextVsyncCallback();
    for (;;) {
        int events = 0;
        void* data = nullptr;
        ALooper_pollOnce(-1, nullptr, &events, &data);
    }
}

void ensureVsyncMonitorStarted() {
    bool expected = false;
    if (!g_vsyncMonitorStarted.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        return;
    }
    std::thread(vsyncMonitorThreadMain).detach();
}

bool snapToVsyncBoundaryAtOrAfter(std::chrono::steady_clock::time_point earliest,
                                  std::chrono::steady_clock::time_point& boundary) {
    const int64_t last = g_vsyncLastNs.load(std::memory_order_acquire);
    const int64_t period = g_vsyncPeriodNs.load(std::memory_order_acquire);
    if (last <= 0 || period < 3'000'000LL) {
        return false;
    }
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (nowNs - last > 200'000'000LL || last > nowNs + 50'000'000LL) {
        return false;
    }
    const int64_t earliestNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        earliest.time_since_epoch()).count();
    int64_t k = 1;
    if (earliestNs > last) {
        k = (earliestNs - last + period - 1) / period;
        if (k < 1) {
            k = 1;
        }
    }
    const int64_t vsyncNs = last + k * period;
    boundary = std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(vsyncNs)));
    return true;
}

void pacePresenterFrame(std::chrono::steady_clock::time_point& nextPresentAt,
                        std::chrono::nanoseconds interval) {
    if (interval <= std::chrono::nanoseconds::zero()) {
        nextPresentAt = {};
        return;
    }

    const auto maxLag = interval * 3;
    const auto now = std::chrono::steady_clock::now();
    if (isUnsetTimePoint(nextPresentAt) || now - nextPresentAt > maxLag ||
        nextPresentAt > now + maxLag) {
        nextPresentAt = now;
    }
    if (now < nextPresentAt) {
        std::this_thread::sleep_until(nextPresentAt);
    }

    const auto afterSleep = std::chrono::steady_clock::now();
    if (afterSleep - nextPresentAt > maxLag) {
        nextPresentAt = afterSleep + interval;
    } else {
        nextPresentAt += interval;
    }
}

void recordPresentedFrame(const PresentFrame& frame, int64_t totalMs) {
    g_statsLastBlitMs.store(static_cast<int32_t>(std::clamp<int64_t>(totalMs, 0, 60'000)),
                            std::memory_order_release);
    if (frame.tag.rfind("interp", 0) == 0) {
        g_statsInterpolatedFrames.fetch_add(1, std::memory_order_relaxed);
    } else if (frame.tag == "real-bypass") {
        g_statsBypassFrames.fetch_add(1, std::memory_order_relaxed);
    } else if (frame.tag == "real-fallback") {
        g_statsFallbackFrames.fetch_add(1, std::memory_order_relaxed);
    } else if (frame.tag == "real") {
        g_statsRealOnlyFrames.fetch_add(1, std::memory_order_relaxed);
        g_statsRealFrames.fetch_add(1, std::memory_order_relaxed);
    } else if (frame.tag == "real-pair") {
        g_statsRealFrames.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_statsRealFrames.fetch_add(1, std::memory_order_relaxed);
    }
}

void resetStats() {
    g_statsRealFrames.store(0, std::memory_order_release);
    g_statsInterpolatedFrames.store(0, std::memory_order_release);
    g_statsBypassFrames.store(0, std::memory_order_release);
    g_statsRealOnlyFrames.store(0, std::memory_order_release);
    g_statsPresenterDrops.store(0, std::memory_order_release);
    g_statsFallbackFrames.store(0, std::memory_order_release);
    g_statsQueueDepth.store(0, std::memory_order_release);
    g_statsInputFpsTenths.store(0, std::memory_order_release);
    g_statsMode.store(kModeNormal, std::memory_order_release);
    g_statsLastLsfgWaitMs.store(0, std::memory_order_release);
    g_statsLastBlitMs.store(0, std::memory_order_release);
    g_fxSlotBusyDrops.store(0, std::memory_order_release);
}

void applyOutputWindowHintsLocked(bool requestBuffers) {
    if (g_outputWindow == nullptr) {
        return;
    }

    using SetFrameRateWithChangeStrategyFn =
        int32_t (*)(ANativeWindow*, float, int8_t, int8_t);
    static auto setFrameRateWithChangeStrategy =
        reinterpret_cast<SetFrameRateWithChangeStrategyFn>(
            dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRateWithChangeStrategy"));

    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    if (targetFps > 0 && targetFps != g_outputWindowHintedFps &&
        targetFps != g_outputWindowHintAttemptedFps &&
        setFrameRateWithChangeStrategy != nullptr) {
        g_outputWindowHintAttemptedFps = targetFps;
        constexpr int8_t kFrameRateCompatibilityDefault = 0;
        constexpr int8_t kChangeFrameRateAlways = 1;
        const int32_t rc = setFrameRateWithChangeStrategy(
            g_outputWindow,
            static_cast<float>(targetFps),
            kFrameRateCompatibilityDefault,
            kChangeFrameRateAlways);
        LOGI("stage3.3c: native window frame-rate hint fps=%d rc=%d",
             targetFps, rc);
        if (rc == 0) {
            g_outputWindowHintedFps = targetFps;
        }
    }

    if (!requestBuffers || g_outputWindowBuffersRequested) {
        return;
    }
    using TryAllocateBuffersFn = void (*)(ANativeWindow*);
    static auto tryAllocateBuffers =
        reinterpret_cast<TryAllocateBuffersFn>(
            dlsym(RTLD_DEFAULT, "ANativeWindow_tryAllocateBuffers"));
    if (tryAllocateBuffers != nullptr) {
        tryAllocateBuffers(g_outputWindow);
        LOGI("stage3.3c: native window tryAllocateBuffers requested");
    }
    g_outputWindowBuffersRequested = true;
}

std::vector<uint8_t> acquirePresentBuffer(size_t bytes) {
    std::vector<uint8_t> buffer;
    {
        std::lock_guard<std::mutex> lock(g_presentBufferPoolMutex);
        auto found = std::find_if(
            g_presentBufferPool.begin(),
            g_presentBufferPool.end(),
            [bytes](const std::vector<uint8_t>& candidate) {
                return candidate.capacity() >= bytes;
            });
        if (found != g_presentBufferPool.end()) {
            buffer = std::move(*found);
            g_presentBufferPool.erase(found);
        }
    }
    buffer.resize(bytes);
    return buffer;
}

void releasePresentBuffer(std::vector<uint8_t>& buffer) {
    if (buffer.empty() && buffer.capacity() == 0) {
        return;
    }

    buffer.clear();
    if (buffer.capacity() > kPresentBufferPoolMaxBytes) {
        std::vector<uint8_t>().swap(buffer);
        return;
    }

    std::lock_guard<std::mutex> lock(g_presentBufferPoolMutex);
    if (g_presentBufferPool.size() < kPresentBufferPoolMax) {
        g_presentBufferPool.emplace_back(std::move(buffer));
    } else {
        std::vector<uint8_t>().swap(buffer);
    }
}

void clearPresentBufferPool() {
    std::lock_guard<std::mutex> lock(g_presentBufferPoolMutex);
    g_presentBufferPool.clear();
}

void releasePresentFrame(PresentFrame& frame) {
    releasePresentLease(frame.lease, frame.ahb.get());
    frame.lease.reset();
    frame.ahb.reset();
    frame.stride = 0;
    releasePresentBuffer(frame.rgba);
    if (frame.window != nullptr) {
        ANativeWindow_release(frame.window);
        frame.window = nullptr;
    }
}

// 延迟释放 AHB 租约：ASurfaceTransaction 的 OnComplete 在 buffer 被 SF 接管/latch 时
// 即可能回调，早于显示扫描窗口 [latch, latch+vsync] 结束。若此时立刻允许生产者复用该 AHB，
// 在突发/迟到平移把池占满时会把正在扫描的 buffer 覆盖写，产生重影（1.19 的池安全预算只是
// 间接规避）。所有已提交 SurfaceControl 事务的 PresentFrame 改为在回调后再多保留一个 vsync
// 才释放租约，保证复用一定发生在扫描结束之后。
struct DeferredPresentReleaseState {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::pair<int64_t, PresentFrame>> queue;
    bool started{false};
    std::thread thread;

    void run() {
        for (;;) {
            PresentFrame frame;
            {
                std::unique_lock<std::mutex> lock(mutex);
                for (;;) {
                    if (queue.empty()) {
                        cv.wait(lock);
                        continue;
                    }
                    size_t best = 0;
                    for (size_t i = 1; i < queue.size(); ++i) {
                        if (queue[i].first < queue[best].first) {
                            best = i;
                        }
                    }
                    const int64_t nowNs =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
                    if (queue[best].first <= nowNs) {
                        frame = std::move(queue[best].second);
                        queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(best));
                        break;
                    }
                    cv.wait_until(lock,
                                  std::chrono::steady_clock::time_point(
                                      std::chrono::steady_clock::duration(
                                          std::chrono::nanoseconds(queue[best].first))));
                }
            }
            releasePresentFrame(frame);
        }
    }
};

DeferredPresentReleaseState& deferredPresentReleaseState() {
    // 故意在堆上长期存活：进程退出时仍有 SF OnComplete/延迟释放回调在途，避免静态析构顺序问题。
    static DeferredPresentReleaseState* state = new DeferredPresentReleaseState();
    return *state;
}

void releasePresentFrameAfterScanWindow(PresentFrame&& frame) {
    int64_t vsyncPeriodNs = g_vsyncPeriodNs.load(std::memory_order_acquire);
    if (vsyncPeriodNs < 3'000'000LL || vsyncPeriodNs > 25'000'000LL) {
        vsyncPeriodNs = 8'333'333LL;
    }
    const int64_t releaseAtNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() + vsyncPeriodNs;
    auto& state = deferredPresentReleaseState();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (!state.started) {
            state.started = true;
            state.thread = std::thread([&state]() { state.run(); });
            state.thread.detach();
        }
        state.queue.emplace_back(releaseAtNs, std::move(frame));
    }
    state.cv.notify_one();
}

void releaseLastPresentedFrameLocked() {
    if (g_lastPresentedFrame.window != nullptr) {
        ANativeWindow_release(g_lastPresentedFrame.window);
    }
    releasePresentBuffer(g_lastPresentedFrame.rgba);
    g_lastPresentedFrame = LastPresentedFrame{};
}

void rememberFrameForFallbackLocked(PresentFrame& frame,
                                    std::chrono::steady_clock::time_point presentedAt) {
    if (frame.window == nullptr || frame.ahb != nullptr || frame.rgba.empty() ||
        frame.tag == "real-fallback") {
        return;
    }

    if (g_lastPresentedFrame.window != nullptr) {
        ANativeWindow_release(g_lastPresentedFrame.window);
    }
    releasePresentBuffer(g_lastPresentedFrame.rgba);
    ANativeWindow_acquire(frame.window);
    g_lastPresentedFrame.window = frame.window;
    g_lastPresentedFrame.rgba = std::move(frame.rgba);
    g_lastPresentedFrame.width = frame.width;
    g_lastPresentedFrame.height = frame.height;
    g_lastPresentedFrame.displayWidth = frame.displayWidth;
    g_lastPresentedFrame.displayHeight = frame.displayHeight;
    g_lastPresentedFrame.bytesPerPixel = frame.bytesPerPixel;
    g_lastPresentedFrame.sourceFrame = frame.sourceFrame;
    g_lastPresentedFrame.fallbackCount = 0;
    g_lastPresentedFrame.presentedAt = presentedAt;
}

bool makeFallbackFrameLocked(PresentFrame& out) {
    constexpr uint32_t kMaxFallbackRepeats = 2;
    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    if (targetFps < 90 ||
        g_lastPresentedFrame.window == nullptr ||
        g_lastPresentedFrame.rgba.empty() ||
        g_lastPresentedFrame.fallbackCount >= kMaxFallbackRepeats) {
        return false;
    }

    // The caller only asks for fallback when a display slot is due. Leave room for
    // the ANativeWindow copy/post cost, otherwise 120 Hz misses the next slot.
    const double slotMs = 1000.0 / static_cast<double>(targetFps);
    const double minMissingMs = slotMs * 0.65;
    const auto now = std::chrono::steady_clock::now();
    const double sinceLastMs =
        static_cast<double>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                now - g_lastPresentedFrame.presentedAt).count()) / 1000.0;
    if (sinceLastMs < minMissingMs) {
        return false;
    }

    ANativeWindow_acquire(g_lastPresentedFrame.window);
    out.window = g_lastPresentedFrame.window;
    try {
        out.rgba = acquirePresentBuffer(g_lastPresentedFrame.rgba.size());
        std::memcpy(out.rgba.data(), g_lastPresentedFrame.rgba.data(), out.rgba.size());
    } catch (const std::exception& e) {
        ANativeWindow_release(out.window);
        out.window = nullptr;
        LOGW("stage3.3c: fallback buffer unavailable: %s", e.what());
        return false;
    }
    out.width = g_lastPresentedFrame.width;
    out.height = g_lastPresentedFrame.height;
    out.displayWidth = g_lastPresentedFrame.displayWidth;
    out.displayHeight = g_lastPresentedFrame.displayHeight;
    out.bytesPerPixel = g_lastPresentedFrame.bytesPerPixel;
    out.sourceFrame = g_lastPresentedFrame.sourceFrame;
    out.sourceOrder = 99;
    out.tag = "real-fallback";
    g_lastPresentedFrame.fallbackCount += 1;
    g_lastPresentedFrame.presentedAt = now;
    return true;
}

uint64_t clearPresenterQueue(const char* reason) {
    g_presentPhaseGeneration.fetch_add(1, std::memory_order_acq_rel);
    uint64_t cleared = 0;
    {
        std::lock_guard<std::mutex> lock(g_presentMutex);
        cleared = static_cast<uint64_t>(g_presentQueue.size());
        for (auto& frame : g_presentQueue) {
            releasePresentFrame(frame);
        }
        g_presentQueue.clear();
        releaseLastPresentedFrameLocked();
        g_presentDropped += cleared;
        g_statsPresenterDrops.fetch_add(cleared, std::memory_order_relaxed);
        g_statsQueueDepth.store(0, std::memory_order_release);
    }
    if (cleared > 0) {
        LOGW("stage3.3c: presenter queue clear reason=%s cleared=%llu",
             reason != nullptr ? reason : "",
             static_cast<unsigned long long>(cleared));
    }
    return cleared;
}

void copyPixelsToWindowBuffer(const uint8_t* src,
                              int32_t srcW,
                              int32_t srcH,
                              int32_t srcStridePx,
                              uint32_t srcBytesPerPixel,
                              const PresentFrame& frame,
                              ANativeWindow_Buffer& dst) {
    const int32_t dstW = std::min(dst.width, frame.displayWidth > 0 ? frame.displayWidth : srcW);
    const int32_t dstH = std::min(dst.height, frame.displayHeight > 0 ? frame.displayHeight : srcH);
    if (src == nullptr || dstW <= 0 || dstH <= 0 || srcW <= 0 || srcH <= 0) {
        return;
    }
    const int32_t rowStridePx = srcStridePx > 0 ? srcStridePx : srcW;
    uint8_t* dstBase = static_cast<uint8_t*>(dst.bits);
    const size_t pixelBytes = std::max<uint32_t>(srcBytesPerPixel, 4U);
    const size_t srcRowBytes = static_cast<size_t>(rowStridePx) * pixelBytes;
    const size_t dstRowBytes = static_cast<size_t>(dst.stride) * pixelBytes;

    if (srcW == dstW && srcH == dstH) {
        const size_t copyRowBytes = static_cast<size_t>(dstW) * pixelBytes;
        if (srcRowBytes == copyRowBytes && dstRowBytes == copyRowBytes) {
            // 源/目标行宽一致且无 padding 时合并成一次连续拷贝，减少 1080 次 memcpy 调用。
            std::memcpy(dstBase, src, copyRowBytes * static_cast<size_t>(dstH));
            return;
        }
        const uint8_t* srcRow = src;
        uint8_t* dstRow = dstBase;
        for (int32_t y = 0; y < dstH; ++y) {
            std::memcpy(dstRow, srcRow, copyRowBytes);
            srcRow += srcRowBytes;
            dstRow += dstRowBytes;
        }
        return;
    }

    if (pixelBytes != 4u) {
        const int64_t xStep = (static_cast<int64_t>(srcW) << 32) / dstW;
        const int64_t yStep = (static_cast<int64_t>(srcH) << 32) / dstH;
        for (int32_t y = 0; y < dstH; ++y) {
            const int32_t sy = std::min(static_cast<int32_t>((yStep * y) >> 32), srcH - 1);
            const uint8_t* srcRow = src + static_cast<size_t>(sy) * srcRowBytes;
            uint8_t* dstRow = dstBase + static_cast<size_t>(y) * dstRowBytes;
            int64_t sxAcc = 0;
            for (int32_t x = 0; x < dstW; ++x) {
                const int32_t sx = std::min(static_cast<int32_t>(sxAcc >> 32), srcW - 1);
                std::memcpy(dstRow + static_cast<size_t>(x) * pixelBytes,
                            srcRow + static_cast<size_t>(sx) * pixelBytes,
                            pixelBytes);
                sxAcc += xStep;
            }
        }
        return;
    }

    const auto* srcPixels = reinterpret_cast<const uint32_t*>(src);
    const int64_t xStep = (static_cast<int64_t>(srcW) << 32) / dstW;
    const int64_t yStep = (static_cast<int64_t>(srcH) << 32) / dstH;

    for (int32_t y = 0; y < dstH; ++y) {
        const int32_t sy = std::min(static_cast<int32_t>((yStep * y) >> 32), srcH - 1);
        const uint32_t* srcRow = srcPixels + static_cast<size_t>(sy) * rowStridePx;
        auto* dstRow = reinterpret_cast<uint32_t*>(dstBase + static_cast<size_t>(y) * dstRowBytes);

        int64_t sxAcc = 0;
        for (int32_t x = 0; x < dstW; ++x) {
            const int32_t sx = std::min(static_cast<int32_t>(sxAcc >> 32), srcW - 1);
            dstRow[x] = srcRow[sx];
            sxAcc += xStep;
        }
    }
}

void copyRgbaToWindowBuffer(const PresentFrame& frame, ANativeWindow_Buffer& dst) {
    copyPixelsToWindowBuffer(frame.rgba.data(), frame.width, frame.height, frame.width,
                             frame.bytesPerPixel, frame, dst);
}

bool copyAhbToWindowBuffer(const PresentFrame& frame, ANativeWindow_Buffer& dst) {
    if (frame.ahb == nullptr) {
        return false;
    }
    void* srcPtr = nullptr;
    const int lockResult = AHardwareBuffer_lock(
        frame.ahb.get(), AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &srcPtr);
    if (lockResult != 0 || srcPtr == nullptr) {
        static std::atomic<uint32_t> s_lockErrors{0};
        if (s_lockErrors.fetch_add(1, std::memory_order_relaxed) < 4) {
            LOGE("stage3.3c: presenter AHB lock failed tag=%s rc=%d",
                 frame.tag.c_str(), lockResult);
        }
        return false;
    }
    copyPixelsToWindowBuffer(static_cast<const uint8_t*>(srcPtr), frame.width, frame.height,
                             frame.stride, frame.bytesPerPixel, frame, dst);
    AHardwareBuffer_unlock(frame.ahb.get(), nullptr);
    return true;
}

// OnCommit 仅表示事务已经 apply、准备上屏，并不代表 SurfaceFlinger/显示已经读完 buffer
//（NDK 文档：This callback does not mean buffers have been released）。
// 异步 Frayxel 帧（holdLeaseUntilComplete=true）必须持有 PresentReadLease 到
// onSurfaceTransactionComplete（buffer 真正可复用）才允许生产者重写，否则 1 帧抖动缓冲下
// 真实帧 AHB 会在 latch 后 <1 vsync 被下一帧覆盖，产生严重鬼影。
// 旧同步/回退路径维持 OnCommit 释放，避免改动未验证路径的等待行为。
void onSurfaceTransactionCommit(void* context, ASurfaceTransactionStats*) {
    if (context == nullptr) {
        return;
    }
    const uint64_t seq =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::shared_ptr<PresentReadLease> lease;
    AHardwareBuffer* ahb = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_surfacePendingMutex);
        auto it = g_surfacePendingFrames.find(seq);
        if (it == g_surfacePendingFrames.end()) {
            return;
        }
        it->second.commitNs = nowNs;
        if (it->second.frame.holdLeaseUntilComplete) {
            return;
        }
        lease = it->second.frame.lease;
        ahb = it->second.frame.ahb.get();
        it->second.frame.lease.reset();
    }
    if (lease != nullptr) {
        releasePresentLease(lease, ahb);
    }
}

void onSurfaceTransactionComplete(void* context, ASurfaceTransactionStats* stats) {
    const uint64_t seq =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
    SurfacePendingFrame entry;
    {
        std::lock_guard<std::mutex> lock(g_surfacePendingMutex);
        auto it = g_surfacePendingFrames.find(seq);
        if (it == g_surfacePendingFrames.end()) {
            return;
        }
        entry = std::move(it->second);
        g_surfacePendingFrames.erase(it);
    }

    int64_t latchNs = 0;
    if (g_surfaceControlApi.getLatchTime != nullptr && stats != nullptr) {
        latchNs = g_surfaceControlApi.getLatchTime(stats);
    }
    if (latchNs <= 0) {
        latchNs = entry.desiredPresentNs;
    }

    {
        std::lock_guard<std::mutex> lock(g_surfacePacingMutex);
        ++g_surfaceLatchFrames;
        PresentPacingStats& s = g_surfaceLatchPacing;
        if (s.lastPostNs > 0 && latchNs > s.lastPostNs) {
            const int64_t dt = latchNs - s.lastPostNs;
            s.postSamples += 1;
            s.postSumNs += dt;
            if (s.postMinNs == 0 || dt < s.postMinNs) {
                s.postMinNs = dt;
            }
            if (dt > s.postMaxNs) {
                s.postMaxNs = dt;
            }
        }
        s.lastPostNs = latchNs;
        const int64_t contentTsNs = entry.frame.contentTimestampNs;
        if (contentTsNs > 0) {
            if (s.lastContentNs > 0 && contentTsNs > s.lastContentNs) {
                const int64_t dt = contentTsNs - s.lastContentNs;
                s.contentSamples += 1;
                s.contentSumNs += dt;
                if (s.contentMinNs == 0 || dt < s.contentMinNs) {
                    s.contentMinNs = dt;
                }
                if (dt > s.contentMaxNs) {
                    s.contentMaxNs = dt;
                }
            }
            s.lastContentNs = contentTsNs;
        }
        if (entry.desiredPresentNs > 0) {
            const int64_t lateNs = latchNs - entry.desiredPresentNs;
            if (lateNs > 1'000'000LL) {
                s.lateSamples += 1;
                if (lateNs > s.lateMaxNs) {
                    s.lateMaxNs = lateNs;
                }
            }
            const int64_t completeNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            const int64_t releaseLagNs = completeNs - entry.desiredPresentNs;
            s.releaseSamples += 1;
            if (releaseLagNs > s.releaseLagMaxNs) {
                s.releaseLagMaxNs = releaseLagNs;
            }
        }
        if (g_surfaceLatchFrames % 120u == 0u && s.postSamples > 0u) {
            const double postAvgMs =
                static_cast<double>(s.postSumNs) /
                static_cast<double>(s.postSamples) / 1e6;
            const double contentAvgMs = s.contentSamples > 0u
                ? static_cast<double>(s.contentSumNs) /
                      static_cast<double>(s.contentSamples) / 1e6
                : 0.0;
            const int64_t vsyncPeriodNs =
                g_vsyncPeriodNs.load(std::memory_order_acquire);
            LOGI("stage3.3c: pacing summary(surface) frames=%llu postInt "
                 "avg=%.2fmin=%.2fmax=%.2fms contentInt avg=%.2fmin=%.2fmax=%.2fms "
                 "late>1ms=%llu lateMax=%.2fms releaseLag=%.2fms vsync=%d period=%.3fms",
                 static_cast<unsigned long long>(g_surfaceLatchFrames),
                 postAvgMs,
                 static_cast<double>(s.postMinNs) / 1e6,
                 static_cast<double>(s.postMaxNs) / 1e6,
                 contentAvgMs,
                 static_cast<double>(s.contentMinNs) / 1e6,
                 static_cast<double>(s.contentMaxNs) / 1e6,
                 static_cast<unsigned long long>(s.lateSamples),
                 static_cast<double>(s.lateMaxNs) / 1e6,
                 static_cast<double>(s.releaseLagMaxNs) / 1e6,
                 vsyncPeriodNs > 0 ? 1 : 0,
                 static_cast<double>(vsyncPeriodNs) / 1e6);
            s.resetWindow();
        }
    }

    if (g_presenterEpoch.load(std::memory_order_acquire) == entry.epoch) {
        recordPresentedFrame(entry.frame, 0);
    }
    releasePresentFrameAfterScanWindow(std::move(entry.frame));
}

// 同槽位丢弃旧帧：ASurfaceControl 直通路径新帧提交前，释放已提交到同一
// desiredPresentTime 槽位的旧事务记录（SurfaceFlinger 以同槽位最新 buffer 为准）。
void dropPendingSurfaceSlot(int64_t slotNs, uint64_t newSourceFrame) {
    if (slotNs <= 0) {
        return;
    }
    std::vector<PresentFrame> dropped;
    uint64_t droppedOldFrame = 0;
    {
        std::lock_guard<std::mutex> lock(g_surfacePendingMutex);
        for (auto it = g_surfacePendingFrames.begin();
             it != g_surfacePendingFrames.end();) {
            if (it->second.desiredPresentNs == slotNs) {
                droppedOldFrame = it->second.frame.sourceFrame;
                dropped.push_back(std::move(it->second.frame));
                it = g_surfacePendingFrames.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (dropped.empty()) {
        return;
    }
    for (auto& frame : dropped) {
        // 该事务已提交给 SF（可能刚 latch），同样延迟一个 vsync 再释放租约。
        releasePresentFrameAfterScanWindow(std::move(frame));
    }
    g_statsPresenterDrops.fetch_add(dropped.size(), std::memory_order_relaxed);
    static std::atomic<uint64_t> s_slotDrops{0};
    const uint64_t drops = s_slotDrops.fetch_add(dropped.size(), std::memory_order_relaxed) + 1;
    if (drops == 1 || (drops % 120) == 0) {
        LOGW("stage3.3d: same-slot surface drop old slot=%lld oldSrc=%llu newSrc=%llu dropped=%zu",
             static_cast<long long>(slotNs),
             static_cast<unsigned long long>(droppedOldFrame),
             static_cast<unsigned long long>(newSourceFrame),
             dropped.size());
    }
}

bool applySurfaceControlTransaction(PresentFrame&& frame, uint64_t epoch) {
    auto& api = g_surfaceControlApi;
    if (!api.ready || frame.surfaceControl == nullptr ||
        frame.surfaceControl->control == nullptr || frame.ahb == nullptr ||
        frame.desiredPresentNs <= 0) {
        releasePresentFrame(frame);
        return true;
    }
    const int64_t desiredPresentNs = frame.desiredPresentNs;
    if (g_presenterEpoch.load(std::memory_order_acquire) != epoch) {
        releasePresentFrame(frame);
        return true;
    }
    dropPendingSurfaceSlot(desiredPresentNs, frame.sourceFrame);
    // ASurfaceControl 事务自带 desiredPresentTime，Presenter 不应在 apply 前睡眠：
    // 否则 40fps×3 这类一次任务连续产 3 帧的突发生产会把 Presenter 队列顶满并丢帧。
    // 这里立即提交事务，由 SurfaceFlinger 按 desiredPresentTime 顺序排队上屏。

    ASurfaceTransaction* tx = api.txCreate();
    if (tx == nullptr) {
        LOGE("stage3.3c: ASurfaceTransaction_create failed; dropping frame tag=%s",
             frame.tag.c_str());
        releasePresentFrame(frame);
        return true;
    }

    ASurfaceControl* control = frame.surfaceControl->control;
    AHardwareBuffer* ahb = frame.ahb.get();
    ARect src{0, 0, frame.width, frame.height};
    ARect dst{0, 0, frame.displayWidth, frame.displayHeight};
    const ADataSpace dataspace = static_cast<ADataSpace>(frame.dataspace);
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_surfacePendingMutex);
        seq = ++g_surfacePendingSeq;
        g_surfacePendingFrames.emplace(
            seq, SurfacePendingFrame{std::move(frame), epoch, desiredPresentNs});
    }
    api.setBuffer(tx, control, ahb, -1);
    api.setBufferDataSpace(tx, control, dataspace);
    api.setGeometry(tx, control, src, dst, 0);
    api.setVisibility(tx, control, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
    api.setDesiredPresentTime(tx, surfacePresentDesiredTxNs(desiredPresentNs));
    api.setOnComplete(tx, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)),
                      onSurfaceTransactionComplete);
    if (api.setOnCommit != nullptr) {
        api.setOnCommit(tx, reinterpret_cast<void*>(static_cast<uintptr_t>(seq)),
                        onSurfaceTransactionCommit);
    }
    api.txApply(tx);
    api.txDelete(tx);
    return true;
}

void presentFrameToWindow(PresentFrame frame,
                          uint64_t epoch,
                          std::chrono::steady_clock::time_point& nextPresentAt,
                          std::chrono::nanoseconds paceInterval,
                          std::chrono::steady_clock::duration& presentWorkEstimate,
                          PresentPacingStats& pacingStats) {
    if (frame.window == nullptr || (frame.rgba.empty() && frame.ahb == nullptr) ||
        frame.width <= 0 || frame.height <= 0) {
        releasePresentFrame(frame);
        return;
    }
    // 线程停止后不再触碰旧窗口/旧 AHB 租约；在阻塞窗口锁之前先释放资源。
    if (g_presenterEpoch.load(std::memory_order_acquire) != epoch) {
        releasePresentFrame(frame);
        return;
    }

    // ASurfaceControl 直通：不锁窗口 buffer、不做 CPU 拷贝，直接提交 AHB 并交给
    // SurfaceFlinger 按 desiredPresentTime 对齐真实 vsync 网格；AHB 租约在事务
    // OnComplete 回调中释放，彻底避免等待期间占住生产者 buffer。
    if (frame.ahb != nullptr && frame.surfaceControl != nullptr &&
        frame.surfaceControl->control != nullptr && g_surfaceControlApi.ready &&
        g_surfaceControlDirectEnabled.load(std::memory_order_acquire)) {
        if (frame.desiredPresentNs <= 0) {
            const auto now = std::chrono::steady_clock::now();
            const int64_t nowNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count();
            const int64_t last = g_vsyncLastNs.load(std::memory_order_acquire);
            const int64_t period = g_vsyncPeriodNs.load(std::memory_order_acquire);
            if (last > 0 && period >= 3'000'000LL && nowNs - last <= 200'000'000LL &&
                last <= nowNs + 50'000'000LL) {
                const int64_t minBoundary = nowNs + surfaceControlApplyLeadNs();
                int64_t boundary = 0;
                if (minBoundary <= last) {
                    boundary = last + period;
                } else {
                    boundary = last +
                        ((minBoundary - last + period - 1) / period) * period;
                }
                frame.desiredPresentNs = boundary;
            }
        }
        if (frame.desiredPresentNs > 0) {
            if (applySurfaceControlTransaction(std::move(frame), epoch)) {
                return;
            }
        }
    }

    const bool hasDue = !isUnsetTimePoint(frame.dueAt);
    const bool hasPace = paceInterval > std::chrono::nanoseconds::zero();
    const auto zeroDuration = std::chrono::steady_clock::duration::zero();
    const auto sliceCap =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::milliseconds(2));
    std::chrono::steady_clock::time_point postTarget{};
    std::chrono::steady_clock::time_point waitTarget{};
    if (hasDue) {
        const auto now = std::chrono::steady_clock::now();
        const auto maxWait = hasPace
            ? paceInterval * 2
            : std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::milliseconds(50));
        // 防御异常远未来的 dueAt：最多等待 2 个输出间隔。
        auto target = frame.dueAt;
        if (target > now + maxWait) {
            target = now + maxWait;
        }
        postTarget = target;
        // 参考 peanuts-native InlineReadiness：按实测的窗口锁 + 拷贝 + post 耗时
        // 预留提前量，等到 dueAt 之前足够近再拿窗口 buffer 锁，不持锁等待节拍。
        auto budget = presentWorkEstimate > zeroDuration
            ? presentWorkEstimate
            : std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::milliseconds(3));
        if (hasPace) {
            const auto maxBudget = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                paceInterval / 2);
            if (maxBudget > zeroDuration && budget > maxBudget) {
                budget = maxBudget;
            }
        }
        waitTarget = postTarget - budget;
    } else if (hasPace) {
        const auto now = std::chrono::steady_clock::now();
        const auto maxLag = paceInterval * 3;
        if (isUnsetTimePoint(nextPresentAt) || now - nextPresentAt > maxLag ||
            nextPresentAt > now + maxLag) {
            nextPresentAt = now;
        }
        postTarget = now > nextPresentAt ? now : nextPresentAt;
        auto budget = presentWorkEstimate > zeroDuration
            ? presentWorkEstimate
            : std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::milliseconds(3));
        const auto maxBudget = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            paceInterval / 2);
        if (maxBudget > zeroDuration && budget > maxBudget) {
            budget = maxBudget;
        }
        waitTarget = postTarget - budget;
    }

    if (!isUnsetTimePoint(waitTarget)) {
        while (std::chrono::steady_clock::now() < waitTarget) {
            if (g_presenterEpoch.load(std::memory_order_acquire) != epoch) {
                releasePresentFrame(frame);
                return;
            }
            const auto remaining = waitTarget - std::chrono::steady_clock::now();
            if (remaining <= zeroDuration) {
                break;
            }
            std::this_thread::sleep_for(remaining < sliceCap ? remaining : sliceCap);
        }
    }
    if (g_presenterEpoch.load(std::memory_order_acquire) != epoch) {
        releasePresentFrame(frame);
        return;
    }

    const auto totalStart = std::chrono::steady_clock::now();
    ANativeWindow_Buffer dst{};
    const auto windowLockStart = std::chrono::steady_clock::now();
    const int32_t rc = ANativeWindow_lock(frame.window, &dst, nullptr);
    const auto windowLockEnd = std::chrono::steady_clock::now();
    if (rc != 0) {
        LOGE("stage3.3c: presenter ANativeWindow_lock(%s) rc=%d",
             frame.tag.c_str(), rc);
        if (hasPace && !isUnsetTimePoint(postTarget)) {
            nextPresentAt = postTarget + paceInterval;
        } else {
            pacePresenterFrame(nextPresentAt, paceInterval);
        }
        releasePresentFrame(frame);
        return;
    }

    const bool fromAhb = frame.ahb != nullptr;
    const auto copyStart = std::chrono::steady_clock::now();
    if (fromAhb) {
        copyAhbToWindowBuffer(frame, dst);
        // 复制完成后立即释放租约，让生产者可以复用源 AHB。
        releasePresentLease(frame.lease, frame.ahb.get());
    } else {
        copyRgbaToWindowBuffer(frame, dst);
    }
    const auto copyEnd = std::chrono::steady_clock::now();

    const auto postStart = std::chrono::steady_clock::now();
    const int32_t postRc = ANativeWindow_unlockAndPost(frame.window);
    const auto postEnd = std::chrono::steady_clock::now();
    if (postRc != 0) {
        LOGE("stage3.3c: presenter ANativeWindow_unlockAndPost(%s) rc=%d",
             frame.tag.c_str(), postRc);
    }
    const auto totalWork = postEnd - totalStart;
    // 用实际 present 工作耗时更新提前量（1~12ms 限制，避免异常值长期影响节拍）。
    const auto minWork = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::milliseconds(1));
    const auto maxWork = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::milliseconds(12));
    auto clampedWork = totalWork < minWork ? minWork : (totalWork > maxWork ? maxWork : totalWork);
    presentWorkEstimate = (presentWorkEstimate * 3 + clampedWork) / 4;

    if (hasDue) {
        if (hasPace) {
            nextPresentAt = postTarget + paceInterval;
        } else {
            nextPresentAt = {};
        }
    } else if (hasPace) {
        const auto afterPost = std::chrono::steady_clock::now();
        if (afterPost - nextPresentAt > paceInterval * 3) {
            nextPresentAt = afterPost + paceInterval;
        } else {
            nextPresentAt += paceInterval;
        }
    } else {
        nextPresentAt = {};
    }

    const int64_t postNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        postEnd.time_since_epoch()).count();
    if (pacingStats.lastPostNs > 0 && postNs > pacingStats.lastPostNs) {
        const int64_t dt = postNs - pacingStats.lastPostNs;
        pacingStats.postSamples += 1;
        pacingStats.postSumNs += dt;
        if (pacingStats.postMinNs == 0 || dt < pacingStats.postMinNs) {
            pacingStats.postMinNs = dt;
        }
        if (dt > pacingStats.postMaxNs) {
            pacingStats.postMaxNs = dt;
        }
    }
    pacingStats.lastPostNs = postNs;
    if (frame.contentTimestampNs > 0) {
        if (pacingStats.lastContentNs > 0 &&
            frame.contentTimestampNs > pacingStats.lastContentNs) {
            const int64_t dt = frame.contentTimestampNs - pacingStats.lastContentNs;
            pacingStats.contentSamples += 1;
            pacingStats.contentSumNs += dt;
            if (pacingStats.contentMinNs == 0 || dt < pacingStats.contentMinNs) {
                pacingStats.contentMinNs = dt;
            }
            if (dt > pacingStats.contentMaxNs) {
                pacingStats.contentMaxNs = dt;
            }
        }
        pacingStats.lastContentNs = frame.contentTimestampNs;
    }
    if (hasDue) {
        const int64_t lateNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            postEnd - frame.dueAt).count();
        if (lateNs > 1'000'000LL) {
            pacingStats.lateSamples += 1;
            if (lateNs > pacingStats.lateMaxNs) {
                pacingStats.lateMaxNs = lateNs;
            }
        }
    }

    const int64_t totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        totalWork).count();
    const int64_t paceLateMs = hasDue
        ? std::chrono::duration_cast<std::chrono::milliseconds>(
              postEnd - frame.dueAt).count()
        : 0;
    if (postRc == 0) {
        std::lock_guard<std::mutex> lock(g_presentMutex);
        if (g_presenterEpoch.load(std::memory_order_acquire) == epoch) {
            recordPresentedFrame(frame, totalMs);
            if (fromAhb) {
                // AHB 源会被流水线快速复用，不再保留其像素用于重复帧兜底。
                releaseLastPresentedFrameLocked();
            } else {
                rememberFrameForFallbackLocked(frame, postEnd);
            }
        }
    }
    releasePresentFrame(frame);

    const uint64_t presentCount = g_presentCount.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool logSample = (presentCount == 1 || (presentCount % 120) == 0);
    if (logSample || (totalMs >= kSlowPresentMs && shouldLogSlowEvent())) {
        LOGI("stage3.3c: presenter timing tag=%s count=%llu src=%llu/%u total=%lldms "
             "winLock=%lldms copy=%lldms post=%lldms paceLate=%lldms ahb=%d src=%dx%d display=%dx%d "
             "dst=%dx%d/stride=%d",
             frame.tag.c_str(),
             static_cast<unsigned long long>(presentCount),
             static_cast<unsigned long long>(frame.sourceFrame),
             frame.sourceOrder,
             static_cast<long long>(totalMs),
             static_cast<long long>(elapsedMs(windowLockStart, windowLockEnd)),
             static_cast<long long>(elapsedMs(copyStart, copyEnd)),
             static_cast<long long>(elapsedMs(postStart, postEnd)),
             static_cast<long long>(paceLateMs),
             static_cast<int>(fromAhb),
             frame.width, frame.height,
             frame.displayWidth, frame.displayHeight,
             dst.width, dst.height, dst.stride);
    }
    if (logSample && pacingStats.postSamples > 0) {
        const double postAvgMs =
            static_cast<double>(pacingStats.postSumNs) /
            static_cast<double>(pacingStats.postSamples) / 1e6;
        const double contentAvgMs = pacingStats.contentSamples > 0
            ? static_cast<double>(pacingStats.contentSumNs) /
                  static_cast<double>(pacingStats.contentSamples) / 1e6
            : 0.0;
        const int64_t vsyncPeriodNs = g_vsyncPeriodNs.load(std::memory_order_acquire);
        LOGI("stage3.3c: pacing summary frames=%llu postInt avg=%.2fmin=%.2fmax=%.2fms "
             "contentInt avg=%.2fmin=%.2fmax=%.2fms late>1ms=%llu lateMax=%.2fms "
             "vsync=%d period=%.3fms",
             static_cast<unsigned long long>(presentCount),
             postAvgMs,
             static_cast<double>(pacingStats.postMinNs) / 1e6,
             static_cast<double>(pacingStats.postMaxNs) / 1e6,
             contentAvgMs,
             static_cast<double>(pacingStats.contentMinNs) / 1e6,
             static_cast<double>(pacingStats.contentMaxNs) / 1e6,
             static_cast<unsigned long long>(pacingStats.lateSamples),
             static_cast<double>(pacingStats.lateMaxNs) / 1e6,
             vsyncPeriodNs > 0 ? 1 : 0,
             static_cast<double>(vsyncPeriodNs) / 1e6);
        pacingStats.resetWindow();
    }
}

void pinCurrentThreadToNonPrime(const char* workerName) {
    const long ncpusValue = sysconf(_SC_NPROCESSORS_CONF);
    const int cpuCount =
        (ncpusValue > 0 && ncpusValue <= 32) ? static_cast<int>(ncpusValue) : 8;
    if (cpuCount < 4) {
        return;
    }
    long freqs[32]{};
    long maxFreq = 0;
    int freqCount = 0;
    for (int i = 0; i < cpuCount; ++i) {
        char path[96]{};
        std::snprintf(path, sizeof(path),
                      "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE* file = std::fopen(path, "r");
        if (file == nullptr) {
            continue;
        }
        long khz = 0;
        if (std::fscanf(file, "%ld", &khz) == 1 && khz > 0) {
            freqs[i] = khz;
            maxFreq = std::max(maxFreq, khz);
            ++freqCount;
        }
        std::fclose(file);
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    int pinned = 0;
    uint32_t mask = 0;
    if (freqCount >= 4 && maxFreq > 0) {
        for (int i = 0; i < cpuCount; ++i) {
            if (freqs[i] > 0 && freqs[i] < maxFreq) {
                CPU_SET(i, &cpuset);
                mask |= (1U << i);
                ++pinned;
            }
        }
    }
    // 与 NPU worker 相同的回退：8 核 SoC 上排除最高的 2 个 Prime CPU。
    if (pinned < 2 && cpuCount >= 8) {
        CPU_ZERO(&cpuset);
        pinned = 0;
        mask = 0;
        const int limit = std::min(cpuCount - 2, 6);
        for (int i = 0; i < limit; ++i) {
            CPU_SET(i, &cpuset);
            mask |= (1U << i);
            ++pinned;
        }
    }
    if (pinned >= 2 && sched_setaffinity(0, sizeof(cpuset), &cpuset) == 0) {
        LOGI("Pinned %s thread to %d non-Prime CPUs (mask=0x%x, max_prime=%ldkHz)",
             workerName != nullptr ? workerName : "worker", pinned, mask, maxFreq);
    }
}

void presenterLoop(uint64_t epoch) {
    pinCurrentThreadToNonPrime("presenter");
    ensureVsyncMonitorStarted();
    const auto isCurrentEpoch = [epoch]() {
        return g_presenterEpoch.load(std::memory_order_acquire) == epoch;
    };
    std::chrono::steady_clock::time_point nextPresentAt{};
    std::chrono::steady_clock::duration presentWorkEstimate =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::milliseconds(3));
    PresentPacingStats pacingStats;
    for (;;) {
        PresentFrame frame;
        {
            std::unique_lock<std::mutex> lock(g_presentMutex);
            if (!isCurrentEpoch()) {
                break;
            }
            while (g_presentQueue.empty() && isCurrentEpoch() && frame.window == nullptr) {
                const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
                const auto interval = presenterIntervalForTarget(targetFps);
                if (interval <= std::chrono::nanoseconds::zero()) {
                    nextPresentAt = {};
                    g_presentCv.wait(lock, [&] {
                        return !isCurrentEpoch() || !g_presentQueue.empty();
                    });
                    continue;
                }

                const auto now = std::chrono::steady_clock::now();
                if (isUnsetTimePoint(nextPresentAt) || now - nextPresentAt > interval * 3 ||
                    nextPresentAt > now + interval * 3) {
                    nextPresentAt = now + interval;
                }
                if (now >= nextPresentAt) {
                    if (makeFallbackFrameLocked(frame)) {
                        break;
                    }
                    g_presentCv.wait_for(lock, std::chrono::milliseconds(1), [&] {
                        return !isCurrentEpoch() || !g_presentQueue.empty();
                    });
                    continue;
                }
                g_presentCv.wait_until(lock, nextPresentAt, [&] {
                    return !isCurrentEpoch() || !g_presentQueue.empty();
                });
                if (!g_presentQueue.empty()) {
                    break;
                }
                if (!isCurrentEpoch()) {
                    break;
                }
                if (std::chrono::steady_clock::now() >= nextPresentAt &&
                    makeFallbackFrameLocked(frame)) {
                    break;
                }
                if (std::chrono::steady_clock::now() - nextPresentAt > interval * 3) {
                    nextPresentAt = std::chrono::steady_clock::now();
                }
            }
            if (!isCurrentEpoch()) {
                break;
            }
            if (frame.window == nullptr) {
                frame = std::move(g_presentQueue.front());
                g_presentQueue.pop_front();
                g_statsQueueDepth.store(static_cast<int32_t>(g_presentQueue.size()),
                                        std::memory_order_release);
            }
        }
        const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
        presentFrameToWindow(std::move(frame), epoch, nextPresentAt,
                             presenterIntervalForTarget(targetFps),
                             presentWorkEstimate, pacingStats);
    }
    g_presenterExitedEpoch.store(epoch, std::memory_order_release);
    LOGI("stage3.3c: presenter thread exit epoch=%llu",
         static_cast<unsigned long long>(epoch));
}

void ensurePresenterThreadLocked() {
    std::lock_guard<std::mutex> lock(g_presentMutex);
    if (!g_presentThread.joinable()) {
        const uint64_t epoch = g_presenterEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
        g_presentThread = std::thread(presenterLoop, epoch);
        LOGI("stage3.3c: presenter thread started epoch=%llu",
             static_cast<unsigned long long>(epoch));
    }
}

void stopPresenterThread() {
    std::thread presenter;
    const uint64_t oldEpoch = g_presenterEpoch.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(g_presentMutex);
        g_presenterEpoch.fetch_add(1, std::memory_order_acq_rel);
        for (auto& frame : g_presentQueue) {
            releasePresentFrame(frame);
        }
        g_presentQueue.clear();
        releaseLastPresentedFrameLocked();
        g_statsQueueDepth.store(0, std::memory_order_release);
        g_presentEnqueued = 0;
        g_presentDropped = 0;
        presenter = std::move(g_presentThread);
    }
    resetOutputPhaseClock();
    g_presentCv.notify_all();
    if (presenter.joinable()) {
        // 等待体有界且会检查 epoch，正常情况下旧线程会很快退出；优先 join 回收，
        // 仅当它仍阻塞在 ANativeWindow_lock（BufferQueue 满或 Surface 正在销毁）时
        // 回退 detach，避免卡住调用方。
        bool exited = false;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        while (std::chrono::steady_clock::now() < deadline) {
            if (g_presenterExitedEpoch.load(std::memory_order_acquire) == oldEpoch) {
                exited = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (exited) {
            presenter.join();
            LOGI("stage3.3c: presenter thread joined epoch=%llu",
                 static_cast<unsigned long long>(oldEpoch));
        } else {
            presenter.detach();
            LOGW("stage3.3c: presenter thread detached while still exiting epoch=%llu",
                 static_cast<unsigned long long>(oldEpoch));
        }
    }
    {
        std::unordered_map<uint64_t, SurfacePendingFrame> pending;
        {
            std::lock_guard<std::mutex> lock(g_surfacePendingMutex);
            pending.swap(g_surfacePendingFrames);
        }
        for (auto& kv : pending) {
            releasePresentFrame(kv.second.frame);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_surfacePacingMutex);
        g_surfaceLatchPacing = PresentPacingStats{};
        g_surfaceLatchFrames = 0;
    }
    releaseAllPresentLeases();
    clearPresentBufferPool();
}

uint32_t alignDown(uint32_t value, uint32_t alignment) {
    if (alignment == 0) {
        return value;
    }
    return value - (value % alignment);
}

VkExtent2D chooseFramegenExtent(uint32_t streamWidth,
                                uint32_t streamHeight,
                                uint32_t decoderWidth,
                                uint32_t decoderHeight) {
    VkExtent2D extent{
        decoderWidth != 0 ? decoderWidth : streamWidth,
        decoderHeight != 0 ? decoderHeight : streamHeight,
    };

    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    if (targetFps < 100 || streamWidth == 0 || streamHeight == 0) {
        return extent;
    }

    // 60->120 is currently bound by LSFG shader cost, not by our YUV dispatch.
    // Keep decode/presentation full-size, but feed LSFG a configurable internal
    // surface. The final real/interpolated frames are written back at stream size.
    constexpr uint32_t kExtentAlignment = 2;
    const int32_t configured = g_internalFramegenWidth.load(std::memory_order_acquire);
    const uint32_t configuredWidth = static_cast<uint32_t>(
        std::clamp(configured > 0 ? configured : 864, 320, 3840));
    const uint32_t internalWidth = alignDown(configuredWidth, kExtentAlignment);
    if (internalWidth >= kExtentAlignment &&
        streamWidth > internalWidth) {
        const uint32_t scaledHeight = static_cast<uint32_t>(
            (static_cast<uint64_t>(streamHeight) * internalWidth +
             (static_cast<uint64_t>(streamWidth) / 2U)) /
            streamWidth);
        extent.width = internalWidth;
        extent.height = std::max(kExtentAlignment,
                                 alignDown(scaledHeight, kExtentAlignment));
    }

    return extent;
}

// 画质增强：把最终提交给 SurfaceView 的呈现分辨率按串流分辨率比例放大。
uint32_t scaleOutputDimension(uint32_t value, int32_t scalePercent) {
    if (value == 0 || scalePercent <= 100) {
        return value;
    }
    const uint64_t scaled =
        (static_cast<uint64_t>(value) * static_cast<uint64_t>(scalePercent) + 50ULL) / 100ULL;
    return std::max<uint32_t>(2U, alignDown(static_cast<uint32_t>(scaled), 2U));
}

AhbPtr allocateOwnedColorAhb(uint32_t width, uint32_t height, uint32_t ahbFormat) {
    AHardwareBuffer_Desc desc{
        .width = width,
        .height = height,
        .layers = 1,
        .format = ahbFormat,
        .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                 AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
        .stride = 0,
        .rfu0 = 0,
        .rfu1 = 0,
    };

    AHardwareBuffer* raw = nullptr;
    if (AHardwareBuffer_allocate(&desc, &raw) != 0 || raw == nullptr) {
        throw std::runtime_error("AHardwareBuffer_allocate failed");
    }
    return AhbPtr(raw);
}

// 把已经分配的 owned RGBA AHB 导入成 VkImage + VkDeviceMemory + VkImageView。
// 这跟 probeImportDecoderAhb 不同：因为 AHB 格式是已知的 R8G8B8A8_UNORM，所以
// VkImage.format = VK_FORMAT_R8G8B8A8_UNORM 且不需要 VkExternalFormatANDROID，
// 也不需要 ycbcr conversion，可以直接作为 storage image 被 compute shader 写。
struct ImportedImage {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
};

ImportedImage importOwnedColorAhb(VkDevice device,
                                  const VkPhysicalDeviceMemoryProperties& memProps,
                                  AHardwareBuffer* ahb,
                                  uint32_t width, uint32_t height,
                                  VkFormat vkFormat) {
    VkAndroidHardwareBufferFormatPropertiesANDROID fmtProps{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
        .pNext = nullptr,
    };
    VkAndroidHardwareBufferPropertiesANDROID ahbProps{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        .pNext = &fmtProps,
    };
    if (vkGetAndroidHardwareBufferPropertiesANDROID(device, ahb, &ahbProps) != VK_SUCCESS) {
        throw std::runtime_error("vkGetAHBPropsAndroid (owned RGBA) failed");
    }

    VkExternalMemoryImageCreateInfo extImg{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };
    VkImageCreateInfo imgCi{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &extImg,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vkFormat,
        .extent = { width, height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    ImportedImage out{};
    if (vkCreateImage(device, &imgCi, nullptr, &out.image) != VK_SUCCESS) {
        throw std::runtime_error("vkCreateImage (owned RGBA AHB) failed");
    }

    uint32_t typeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if (ahbProps.memoryTypeBits & (1u << i)) {
            typeIndex = i;
            break;
        }
    }
    if (typeIndex == UINT32_MAX) {
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("no compatible memory type for owned RGBA AHB");
    }

    VkMemoryDedicatedAllocateInfo dedicated{
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = nullptr,
        .image = out.image,
        .buffer = VK_NULL_HANDLE,
    };
    VkImportAndroidHardwareBufferInfoANDROID importInfo{
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .pNext = &dedicated,
        .buffer = ahb,
    };
    VkMemoryAllocateInfo alloc{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importInfo,
        .allocationSize = ahbProps.allocationSize,
        .memoryTypeIndex = typeIndex,
    };
    if (vkAllocateMemory(device, &alloc, nullptr, &out.memory) != VK_SUCCESS) {
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("vkAllocateMemory (owned RGBA AHB) failed");
    }
    if (vkBindImageMemory(device, out.image, out.memory, 0) != VK_SUCCESS) {
        vkFreeMemory(device, out.memory, nullptr);
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("vkBindImageMemory (owned RGBA AHB) failed");
    }

    VkImageViewCreateInfo viewCi{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = out.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = vkFormat,
        .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                       VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(device, &viewCi, nullptr, &out.view) != VK_SUCCESS) {
        vkFreeMemory(device, out.memory, nullptr);
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("vkCreateImageView (owned RGBA AHB) failed");
    }
    return out;
}

uint32_t findMemoryTypeIndex(const VkPhysicalDeviceMemoryProperties& memProps,
                             uint32_t typeBits,
                             VkMemoryPropertyFlags preferredFlags) {
    uint32_t fallback = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) == 0) {
            continue;
        }
        if ((memProps.memoryTypes[i].propertyFlags & preferredFlags) == preferredFlags) {
            return i;
        }
        if (fallback == UINT32_MAX) {
            fallback = i;
        }
    }
    return fallback;
}

ImportedImage createDeviceColorImage(VkDevice device,
                                     const VkPhysicalDeviceMemoryProperties& memProps,
                                     uint32_t width, uint32_t height,
                                     VkFormat vkFormat) {
    VkImageCreateInfo imgCi{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vkFormat,
        .extent = { width, height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    ImportedImage out{};
    if (vkCreateImage(device, &imgCi, nullptr, &out.image) != VK_SUCCESS) {
        throw std::runtime_error("vkCreateImage (FSR intermediate) failed");
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device, out.image, &req);
    const uint32_t typeIndex = findMemoryTypeIndex(
        memProps,
        req.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (typeIndex == UINT32_MAX) {
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("no compatible memory type for FSR intermediate");
    }

    VkMemoryAllocateInfo alloc{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = nullptr,
        .allocationSize = req.size,
        .memoryTypeIndex = typeIndex,
    };
    if (vkAllocateMemory(device, &alloc, nullptr, &out.memory) != VK_SUCCESS) {
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("vkAllocateMemory (FSR intermediate) failed");
    }
    if (vkBindImageMemory(device, out.image, out.memory, 0) != VK_SUCCESS) {
        vkFreeMemory(device, out.memory, nullptr);
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("vkBindImageMemory (FSR intermediate) failed");
    }

    VkImageViewCreateInfo viewCi{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = out.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = vkFormat,
        .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                       VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    if (vkCreateImageView(device, &viewCi, nullptr, &out.view) != VK_SUCCESS) {
        vkFreeMemory(device, out.memory, nullptr);
        vkDestroyImage(device, out.image, nullptr);
        throw std::runtime_error("vkCreateImageView (FSR intermediate) failed");
    }
    return out;
}

// 动态扩容插帧输出 AHB 池：按需追加槽位到目标数量，受内置上限 ctx.interpPoolMax 限制。
// 只在 consumer（异步）或 sync dispatch 线程调用；内部用 interpPoolMutex 串行化。
bool ensureInterpOutputBufferCount(ContextResources& ctx, uint32_t targetCount) {
    if (g_vk == nullptr || g_vk->device == VK_NULL_HANDLE ||
        g_context == nullptr || g_context.get() != &ctx) {
        return false;
    }
    const uint32_t cap = std::clamp(ctx.interpPoolMax, 1U, kMaxInterpOutputBuffers);
    targetCount = std::min(targetCount, cap);
    std::lock_guard<std::mutex> lock(ctx.interpPoolMutex);
    const uint32_t before = ctx.interpOutputCount.load(std::memory_order_acquire);
    if (targetCount <= before) {
        return false;
    }
    uint32_t count = before;
    while (count < targetCount && count < kMaxInterpOutputBuffers) {
        try {
            AhbPtr ahb = allocateOwnedColorAhb(
                ctx.presentWidth, ctx.presentHeight, ctx.presentAhbFormat);
            ImportedImage import = importOwnedColorAhb(
                g_vk->device, g_vk->memProps, ahb.get(),
                ctx.presentWidth, ctx.presentHeight, ctx.presentVkFormat);
            InterpOutputBuffer& slot = ctx.interpOutputs[count];
            slot.ahb = std::move(ahb);
            slot.image = import.image;
            slot.memory = import.memory;
            slot.view = import.view;
            count += 1U;
            ctx.interpOutputCount.store(count, std::memory_order_release);
            LOGI("interpOutput AHB pool grown -> %u/%u slots present=%ux%u",
                 count, cap, ctx.presentWidth, ctx.presentHeight);
        } catch (const std::exception& e) {
            LOGW("interpOutput AHB pool grow failed at %u/%u slots: %s",
                 count, cap, e.what());
            break;
        }
    }
    return ctx.interpOutputCount.load(std::memory_order_acquire) > before;
}

// 动态扩容异步 Frayxel 真实帧输出槽（仅 !realUpscaleEnabled 路径；realUpscaleEnabled 保持
// bootstrap 静态分配）。调用方需持有 g_contextMutex（dispatch 线程），上限内置为 ctx.realOutputSlotMax。
bool growFrayxelRealOutputSlotsLocked(ContextResources& ctx, uint32_t targetCount) {
    if (g_vk == nullptr || g_vk->device == VK_NULL_HANDLE || ctx.realUpscaleEnabled ||
        g_context == nullptr || g_context.get() != &ctx) {
        return false;
    }
    const uint32_t cap = std::clamp(ctx.realOutputSlotMax, 1U, kRealOutputSlots);
    targetCount = std::min(targetCount, cap);
    const uint32_t before = ctx.realOutputSlotCount;
    if (targetCount <= before || before < 3U) {
        return false;
    }
    VkDevice device = g_vk->device;
    for (uint32_t idx = before; idx < targetCount && idx < kRealOutputSlots; ++idx) {
        VkDescriptorSet ds = fxSlotRealDs(ctx, idx);
        if (ds == VK_NULL_HANDLE) {
            LOGW("Frayxel realOutput grow stopped at slot=%u: descriptor set unavailable", idx);
            break;
        }
        try {
            AhbPtr ahb = allocateOwnedColorAhb(
                ctx.presentWidth, ctx.presentHeight, ctx.presentAhbFormat);
            ImportedImage import = importOwnedColorAhb(
                device, g_vk->memProps, ahb.get(),
                ctx.presentWidth, ctx.presentHeight, ctx.presentVkFormat);
            // binding0（decoder 源）每次 dispatch 会覆盖；这里补上 binding1 的真实帧输出目标。
            VkDescriptorImageInfo dstInfo{
                VK_NULL_HANDLE, import.view, VK_IMAGE_LAYOUT_GENERAL,
            };
            VkWriteDescriptorSet write{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = ds,
                .dstBinding = 1,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &dstInfo,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            };
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            switch (idx) {
                case 3:
                    ctx.realOutput3 = std::move(ahb);
                    ctx.realOutput3Image = import.image;
                    ctx.realOutput3Memory = import.memory;
                    ctx.realOutput3View = import.view;
                    break;
                case 4:
                    ctx.realOutput4 = std::move(ahb);
                    ctx.realOutput4Image = import.image;
                    ctx.realOutput4Memory = import.memory;
                    ctx.realOutput4View = import.view;
                    break;
                case 5:
                    ctx.realOutput5 = std::move(ahb);
                    ctx.realOutput5Image = import.image;
                    ctx.realOutput5Memory = import.memory;
                    ctx.realOutput5View = import.view;
                    break;
                default:
                    break;
            }
            ctx.realOutputSlotCount = idx + 1U;
            LOGI("Frayxel realOutput pool grown -> %u/%u slots present=%ux%u",
                 ctx.realOutputSlotCount, cap, ctx.presentWidth, ctx.presentHeight);
        } catch (const std::exception& e) {
            LOGW("Frayxel realOutput pool grow failed at slot=%u/%u: %s",
                 idx, cap, e.what());
            break;
        }
    }
    return ctx.realOutputSlotCount > before;
}

std::vector<uint8_t> loadTranslatedShader(const std::string& name) {
    return Extract::translateShader(Extract::getShader(name));
}

bool hasDeviceExtension(VkPhysicalDevice physicalDevice, const char* extName) {
    uint32_t extCount = 0;
    if (vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount, nullptr) != VK_SUCCESS) {
        return false;
    }

    std::vector<VkExtensionProperties> exts(extCount);
    if (extCount > 0 &&
        vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extCount, exts.data()) != VK_SUCCESS) {
        return false;
    }

    for (const auto& ext : exts) {
        if (std::strcmp(ext.extensionName, extName) == 0) {
            return true;
        }
    }
    return false;
}

bool probeVulkanAhbSupport() {
    if (volkInitialize() != VK_SUCCESS) {
        LOGE("stage3.2 probe: volkInitialize failed");
        return false;
    }

    const VkApplicationInfo appInfo{
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pNext = nullptr,
        .pApplicationName = "moonlight-framegen-probe",
        .applicationVersion = 1,
        .pEngineName = "moonlight",
        .engineVersion = 1,
        .apiVersion = VK_API_VERSION_1_1,
    };

    const VkInstanceCreateInfo instanceCi{
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .pApplicationInfo = &appInfo,
        .enabledLayerCount = 0,
        .ppEnabledLayerNames = nullptr,
        .enabledExtensionCount = 0,
        .ppEnabledExtensionNames = nullptr,
    };

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&instanceCi, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        LOGE("stage3.2 probe: vkCreateInstance failed");
        return false;
    }

    volkLoadInstance(instance);

    uint32_t gpuCount = 0;
    if (vkEnumeratePhysicalDevices(instance, &gpuCount, nullptr) != VK_SUCCESS || gpuCount == 0) {
        LOGE("stage3.2 probe: no physical devices");
        vkDestroyInstance(instance, nullptr);
        return false;
    }

    std::vector<VkPhysicalDevice> gpus(gpuCount);
    if (vkEnumeratePhysicalDevices(instance, &gpuCount, gpus.data()) != VK_SUCCESS) {
        LOGE("stage3.2 probe: enumerate physical devices failed");
        vkDestroyInstance(instance, nullptr);
        return false;
    }

    bool ok = false;
    for (auto gpu : gpus) {
        const bool hasExternalMemory = hasDeviceExtension(gpu, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
        const bool hasDedicatedAlloc = hasDeviceExtension(gpu, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
        const bool hasGetMemReq2 = hasDeviceExtension(gpu, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
        const bool hasExternalMemoryAhb = hasDeviceExtension(gpu, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);

        if (hasExternalMemory && hasDedicatedAlloc && hasGetMemReq2 && hasExternalMemoryAhb) {
            ok = true;
            break;
        }
    }

    LOGI("stage3.2 probe: Vulkan AHB import %s", ok ? "READY" : "UNSUPPORTED");
    vkDestroyInstance(instance, nullptr);
    return ok;
}

// Build the long-lived VkInstance + VkDevice + queue + command pool that
// will own per-frame AHB-import work for stage 3.3. This is created lazily
// inside bootstrapContext() so we never pay for it if framegen is off.
std::unique_ptr<VulkanContext> buildVulkanContext() {
    auto ctx = std::make_unique<VulkanContext>();

    uint32_t instanceApiVersion = VK_API_VERSION_1_1;
    if (vkEnumerateInstanceVersion != nullptr) {
        uint32_t loaderVersion = VK_API_VERSION_1_1;
        if (vkEnumerateInstanceVersion(&loaderVersion) == VK_SUCCESS &&
            loaderVersion >= VK_API_VERSION_1_3) {
            instanceApiVersion = VK_API_VERSION_1_3;
        } else if (vkEnumerateInstanceVersion(&loaderVersion) == VK_SUCCESS &&
                   loaderVersion >= VK_API_VERSION_1_2) {
            instanceApiVersion = VK_API_VERSION_1_2;
        }
    }

    VkApplicationInfo appInfo{
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pNext = nullptr,
        .pApplicationName = "moonlight-framegen",
        .applicationVersion = 1,
        .pEngineName = "moonlight",
        .engineVersion = 1,
        .apiVersion = instanceApiVersion,
    };
    VkInstanceCreateInfo instanceCi{
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .pApplicationInfo = &appInfo,
        .enabledLayerCount = 0,
        .ppEnabledLayerNames = nullptr,
        .enabledExtensionCount = 0,
        .ppEnabledExtensionNames = nullptr,
    };
    if (vkCreateInstance(&instanceCi, nullptr, &ctx->instance) != VK_SUCCESS &&
        instanceApiVersion > VK_API_VERSION_1_1) {
        // 某些 Vulkan 1.1 设备驱动不接受 1.2 实例；降级后再试一次，LSFG 路径仍可工作。
        appInfo.apiVersion = VK_API_VERSION_1_1;
        ctx->instance = VK_NULL_HANDLE;
        if (vkCreateInstance(&instanceCi, nullptr, &ctx->instance) != VK_SUCCESS) {
            throw std::runtime_error("vkCreateInstance (long-lived) failed");
        }
        instanceApiVersion = VK_API_VERSION_1_1;
    } else if (ctx->instance == VK_NULL_HANDLE) {
        throw std::runtime_error("vkCreateInstance (long-lived) failed");
    }
    ctx->apiVersion = instanceApiVersion;
    volkLoadInstance(ctx->instance);

    void* vkLib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (vkLib == nullptr) {
        vkLib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    }
    if (vkLib != nullptr) {
        ctx->instanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
            dlsym(vkLib, "vkGetInstanceProcAddr"));
        if (ctx->instanceProcAddr != nullptr) {
            ctx->deviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
                ctx->instanceProcAddr(ctx->instance, "vkGetDeviceProcAddr"));
        }
    }

    uint32_t gpuCount = 0;
    if (vkEnumeratePhysicalDevices(ctx->instance, &gpuCount, nullptr) != VK_SUCCESS || gpuCount == 0) {
        throw std::runtime_error("no Vulkan physical devices");
    }
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vkEnumeratePhysicalDevices(ctx->instance, &gpuCount, gpus.data());

    static const char* const kRequiredExts[] = {
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
        VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
        VK_KHR_MAINTENANCE1_EXTENSION_NAME,
        VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    };

    for (auto gpu : gpus) {
        bool allOk = true;
        for (auto* name : kRequiredExts) {
            if (!hasDeviceExtension(gpu, name)) {
                allOk = false;
                break;
            }
        }
        if (!allOk) {
            continue;
        }
        ctx->physicalDevice = gpu;
        break;
    }
    if (ctx->physicalDevice == VK_NULL_HANDLE) {
        throw std::runtime_error("no GPU exposes required AHB+YCbCr extensions");
    }

    uint32_t qfCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx->physicalDevice, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfProps(qfCount);
    vkGetPhysicalDeviceQueueFamilyProperties(ctx->physicalDevice, &qfCount, qfProps.data());

    for (uint32_t i = 0; i < qfCount; ++i) {
        if (qfProps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            ctx->queueFamilyIndex = i;
            break;
        }
    }
    if (ctx->queueFamilyIndex == UINT32_MAX) {
        throw std::runtime_error("no graphics queue family on chosen GPU");
    }

    const float queuePriority = 1.0F;
    const VkDeviceQueueCreateInfo queueCi{
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .queueFamilyIndex = ctx->queueFamilyIndex,
        .queueCount = 1,
        .pQueuePriorities = &queuePriority,
    };

    // Frayxel 需要 shaderStorageImageWriteWithoutFormat / ExtendedFormats 与 shaderFloat16；
    // FSR4 Lite NPU 中间 pass 额外使用 integer dot product（DP4a）。
    VkPhysicalDeviceProperties gpuProps{};
    vkGetPhysicalDeviceProperties(ctx->physicalDevice, &gpuProps);
    const bool deviceVk13 = gpuProps.apiVersion >= VK_API_VERSION_1_3;
    VkPhysicalDeviceVulkan13Features available13{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
    };
    VkPhysicalDeviceVulkan12Features available12{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = (ctx->apiVersion >= VK_API_VERSION_1_2 && deviceVk13)
            ? static_cast<void*>(&available13)
            : nullptr,
    };
    VkPhysicalDeviceShaderFloat16Int8Features availableF16Ext{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
    };
    const bool useF16Extension = ctx->apiVersion < VK_API_VERSION_1_2 &&
        hasDeviceExtension(ctx->physicalDevice, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
    VkPhysicalDeviceFeatures2 availableFeatures{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = ctx->apiVersion >= VK_API_VERSION_1_2
            ? static_cast<void*>(&available12)
            : (useF16Extension ? static_cast<void*>(&availableF16Ext) : nullptr),
    };
    if (vkGetPhysicalDeviceFeatures2 != nullptr) {
        vkGetPhysicalDeviceFeatures2(ctx->physicalDevice, &availableFeatures);
    } else {
        vkGetPhysicalDeviceFeatures(ctx->physicalDevice, &availableFeatures.features);
    }
    const bool supportsWriteWithoutFormat =
        availableFeatures.features.shaderStorageImageWriteWithoutFormat == VK_TRUE;
    const bool supportsExtendedFormats =
        availableFeatures.features.shaderStorageImageExtendedFormats == VK_TRUE;
    const bool supportsShaderFloat16 = ctx->apiVersion >= VK_API_VERSION_1_2
        ? available12.shaderFloat16 == VK_TRUE
        : (useF16Extension && availableF16Ext.shaderFloat16 == VK_TRUE);
    ctx->frayxelFeaturesSupported =
        gpuProps.apiVersion >= VK_API_VERSION_1_1 &&
        supportsWriteWithoutFormat && supportsExtendedFormats && supportsShaderFloat16;

    VkPhysicalDeviceFeatures enabledFeatures{};
    enabledFeatures.shaderStorageImageWriteWithoutFormat =
        supportsWriteWithoutFormat ? VK_TRUE : VK_FALSE;
    enabledFeatures.shaderStorageImageExtendedFormats =
        supportsExtendedFormats ? VK_TRUE : VK_FALSE;

    VkPhysicalDeviceVulkan13Features enabled13{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .shaderIntegerDotProduct =
            (deviceVk13 && available13.shaderIntegerDotProduct == VK_TRUE) ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceVulkan12Features enabled12{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = deviceVk13 ? static_cast<void*>(&enabled13) : nullptr,
        .storageBuffer8BitAccess =
            (ctx->apiVersion >= VK_API_VERSION_1_2 && available12.storageBuffer8BitAccess == VK_TRUE)
                ? VK_TRUE : VK_FALSE,
        .shaderFloat16 = supportsShaderFloat16 ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceShaderFloat16Int8Features enabledF16Ext{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
        .shaderFloat16 = (useF16Extension && supportsShaderFloat16) ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcrFeatures{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
        .pNext = nullptr,
        .samplerYcbcrConversion = VK_TRUE,
    };
    if (ctx->apiVersion >= VK_API_VERSION_1_2) {
        ycbcrFeatures.pNext = &enabled12;
    } else if (supportsShaderFloat16 && useF16Extension) {
        ycbcrFeatures.pNext = &enabledF16Ext;
    }

    std::vector<const char*> enabledExts(std::begin(kRequiredExts), std::end(kRequiredExts));
    if (useF16Extension) {
        enabledExts.push_back(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
    }
    const VkDeviceCreateInfo deviceCi{
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &ycbcrFeatures,
        .flags = 0,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueCi,
        .enabledLayerCount = 0,
        .ppEnabledLayerNames = nullptr,
        .enabledExtensionCount = static_cast<uint32_t>(enabledExts.size()),
        .ppEnabledExtensionNames = enabledExts.data(),
        .pEnabledFeatures = &enabledFeatures,
    };
    if (vkCreateDevice(ctx->physicalDevice, &deviceCi, nullptr, &ctx->device) != VK_SUCCESS) {
        throw std::runtime_error("vkCreateDevice (long-lived) failed");
    }
    volkLoadDevice(ctx->device);

    vkGetDeviceQueue(ctx->device, ctx->queueFamilyIndex, 0, &ctx->queue);

    const VkCommandPoolCreateInfo poolCi{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = ctx->queueFamilyIndex,
    };
    if (vkCreateCommandPool(ctx->device, &poolCi, nullptr, &ctx->cmdPool) != VK_SUCCESS) {
        throw std::runtime_error("vkCreateCommandPool failed");
    }

    vkGetPhysicalDeviceMemoryProperties(ctx->physicalDevice, &ctx->memProps);

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx->physicalDevice, &props);
    LOGI("stage3.3a: long-lived VkDevice ready gpu=\"%s\" qf=%u driver=0x%x apiVer=%u.%u.%u "
         "frayxelFeat=%d (write=%d extFmt=%d f16=%d extF16=%d)",
         props.deviceName, ctx->queueFamilyIndex, props.driverVersion,
         VK_VERSION_MAJOR(props.apiVersion),
         VK_VERSION_MINOR(props.apiVersion),
         VK_VERSION_PATCH(props.apiVersion),
         static_cast<int>(ctx->frayxelFeaturesSupported),
         static_cast<int>(supportsWriteWithoutFormat),
         static_cast<int>(supportsExtendedFormats),
         static_cast<int>(supportsShaderFloat16),
         static_cast<int>(useF16Extension));

    return ctx;
}

} // namespace

bool bindFrayxelHostLocked() {
    if (g_vk == nullptr || g_vk->device == VK_NULL_HANDLE || g_vk->instance == VK_NULL_HANDLE ||
        g_vk->instanceProcAddr == nullptr) {
        return false;
    }
    return frayxel_vk_host_bind(
        g_vk->device, g_vk->instance, g_vk->instanceProcAddr, g_vk->deviceProcAddr) != 0;
}

void startFrayxelAsyncConsumerLocked(ContextResources& resources);
void stopFrayxelAsyncConsumerLocked(ContextResources& resources);

void destroyFrayxelStreamLocked(ContextResources& resources) {
    if (resources.fxStream != nullptr && resources.fxApi.destroy != nullptr) {
        if (resources.ownerDevice != VK_NULL_HANDLE) {
            // 消费线程可能因 fence 超时/retire 失败提前退出，销毁流内部资源前先等 GPU 空闲。
            const bool idle = waitQueueIdleWithTimeout(resources.ownerDevice,
                                                       resources.ownerQueue,
                                                       1'000'000'000ULL,
                                                       "destroy frayxel stream");
            if (!idle) {
                LOGW("destroy frayxel stream: GPU stalled; leaking stream");
                resources.fxStream = nullptr;
                resources.fxApiReady = false;
                return;
            }
        }
        if (resources.ownerDevice != VK_NULL_HANDLE && resources.ownerInstance != VK_NULL_HANDLE &&
            resources.ownerGipa != nullptr) {
            frayxel_vk_host_bind(resources.ownerDevice, resources.ownerInstance,
                                 resources.ownerGipa, resources.ownerGdpa);
        } else {
            bindFrayxelHostLocked();
        }
        resources.fxApi.destroy(resources.fxStream);
    }
    resources.fxStream = nullptr;
    resources.fxApiReady = false;
}

// 释放异步双槽额外准备的 input1/realOutput1（含 import 句柄）、第二套中间帧输出与录制
// command buffer，并关闭异步标志。必须在异步消费线程未运行（未启动或已停止）时调用。
void releaseFrayxelAsyncExtrasLocked(ContextResources& resources) {
    {
        std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
        for (uint32_t i = 0; i < kRealOutputSlots; ++i) {
            resources.fxRealSlotInUse[i] = false;
        }
    }
    VkDevice device = resources.ownerDevice != VK_NULL_HANDLE
        ? resources.ownerDevice
        : (g_vk != nullptr ? g_vk->device : VK_NULL_HANDLE);
    VkCommandPool cmdPool = resources.ownerCmdPool != VK_NULL_HANDLE
        ? resources.ownerCmdPool
        : (g_vk != nullptr ? g_vk->cmdPool : VK_NULL_HANDLE);
    if (resources.fxStream != nullptr && resources.dispatchCount > 0) {
        // 运行期 Frayxel slot 仍持有由 input1/realOutput1/fxAsyncOutImages 创建的
        // VkImageView；异步禁用后该流不再复用，先等待 GPU 空闲并销毁流（内部释放 slot
        // view），再销毁这些宿主图像，避免 Frayxel 侧留下悬空 view/descriptor。
        destroyFrayxelStreamLocked(resources);
    } else if (device != VK_NULL_HANDLE) {
        // 消费线程可能因 fence 等待超时/retire 失败提前退出，GPU 上仍可能有引用这些
        // 资源的在途命令；销毁前先等待设备空闲，避免 use-after-free。
        VkQueue queue = resources.ownerQueue != VK_NULL_HANDLE
            ? resources.ownerQueue
            : (g_vk != nullptr ? g_vk->queue : VK_NULL_HANDLE);
        waitQueueIdleWithTimeout(device, queue, 1'000'000'000ULL,
                                 "release frayxel async extras");
    }
    if (g_gpuTimedOut.load(std::memory_order_acquire)) {
        LOGW("release frayxel async extras: GPU stalled; leaking async extras");
        resources.realOutput1View = VK_NULL_HANDLE;
        resources.realOutput1Image = VK_NULL_HANDLE;
        resources.realOutput1Memory = VK_NULL_HANDLE;
        resources.realOutput2View = VK_NULL_HANDLE;
        resources.realOutput2Image = VK_NULL_HANDLE;
        resources.realOutput2Memory = VK_NULL_HANDLE;
        resources.realOutput3View = VK_NULL_HANDLE;
        resources.realOutput3Image = VK_NULL_HANDLE;
        resources.realOutput3Memory = VK_NULL_HANDLE;
        resources.realOutput4View = VK_NULL_HANDLE;
        resources.realOutput4Image = VK_NULL_HANDLE;
        resources.realOutput4Memory = VK_NULL_HANDLE;
        resources.realOutput5View = VK_NULL_HANDLE;
        resources.realOutput5Image = VK_NULL_HANDLE;
        resources.realOutput5Memory = VK_NULL_HANDLE;
        resources.input1View = VK_NULL_HANDLE;
        resources.input1Image = VK_NULL_HANDLE;
        resources.input1Memory = VK_NULL_HANDLE;
        resources.input2View = VK_NULL_HANDLE;
        resources.input2Image = VK_NULL_HANDLE;
        resources.input2Memory = VK_NULL_HANDLE;
        for (int i = 0; i < FX_MAX_OUTPUTS; ++i) {
            resources.fxAsyncOutViews[i] = VK_NULL_HANDLE;
            resources.fxAsyncOutImages[i] = VK_NULL_HANDLE;
            resources.fxAsyncOutMemories[i] = VK_NULL_HANDLE;
            resources.fxAsyncOutView2[i] = VK_NULL_HANDLE;
            resources.fxAsyncOutImage2[i] = VK_NULL_HANDLE;
            resources.fxAsyncOutMemory2[i] = VK_NULL_HANDLE;
        }
        for (auto& cmd : resources.fxAsyncCmds) {
            cmd = VK_NULL_HANDLE;
        }
        resources.dsSets[1] = VK_NULL_HANDLE;
        resources.dsSets[3] = VK_NULL_HANDLE;
        resources.dsSets[4] = VK_NULL_HANDLE;
        resources.dsSets[5] = VK_NULL_HANDLE;
        resources.dsSets[6] = VK_NULL_HANDLE;
        resources.dsSets[7] = VK_NULL_HANDLE;
        resources.dsSets[8] = VK_NULL_HANDLE;
        resources.input1.release();
        resources.input2.release();
        resources.realOutput1.release();
        resources.realOutput2.release();
        resources.realOutput3.release();
        resources.realOutput4.release();
        resources.realOutput5.release();
        resources.realOutputSlotCount = 2;
        resources.fxAsyncEnabled = false;
        return;
    }
    if (device != VK_NULL_HANDLE) {
        if (resources.realOutput1View != VK_NULL_HANDLE) {
            vkDestroyImageView(device, resources.realOutput1View, nullptr);
            resources.realOutput1View = VK_NULL_HANDLE;
        }
        if (resources.realOutput1Image != VK_NULL_HANDLE) {
            vkDestroyImage(device, resources.realOutput1Image, nullptr);
            resources.realOutput1Image = VK_NULL_HANDLE;
        }
        if (resources.realOutput1Memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, resources.realOutput1Memory, nullptr);
            resources.realOutput1Memory = VK_NULL_HANDLE;
        }
        if (resources.realOutput2View != VK_NULL_HANDLE) {
            vkDestroyImageView(device, resources.realOutput2View, nullptr);
            resources.realOutput2View = VK_NULL_HANDLE;
        }
        if (resources.realOutput2Image != VK_NULL_HANDLE) {
            vkDestroyImage(device, resources.realOutput2Image, nullptr);
            resources.realOutput2Image = VK_NULL_HANDLE;
        }
        if (resources.realOutput2Memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, resources.realOutput2Memory, nullptr);
            resources.realOutput2Memory = VK_NULL_HANDLE;
        }
        if (resources.realOutput3View != VK_NULL_HANDLE) {
            vkDestroyImageView(device, resources.realOutput3View, nullptr);
            resources.realOutput3View = VK_NULL_HANDLE;
        }
        if (resources.realOutput3Image != VK_NULL_HANDLE) {
            vkDestroyImage(device, resources.realOutput3Image, nullptr);
            resources.realOutput3Image = VK_NULL_HANDLE;
        }
        if (resources.realOutput3Memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, resources.realOutput3Memory, nullptr);
            resources.realOutput3Memory = VK_NULL_HANDLE;
        }
        if (resources.realOutput4View != VK_NULL_HANDLE) {
            vkDestroyImageView(device, resources.realOutput4View, nullptr);
            resources.realOutput4View = VK_NULL_HANDLE;
        }
        if (resources.realOutput4Image != VK_NULL_HANDLE) {
            vkDestroyImage(device, resources.realOutput4Image, nullptr);
            resources.realOutput4Image = VK_NULL_HANDLE;
        }
        if (resources.realOutput4Memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, resources.realOutput4Memory, nullptr);
            resources.realOutput4Memory = VK_NULL_HANDLE;
        }
        if (resources.realOutput5View != VK_NULL_HANDLE) {
            vkDestroyImageView(device, resources.realOutput5View, nullptr);
            resources.realOutput5View = VK_NULL_HANDLE;
        }
        if (resources.realOutput5Image != VK_NULL_HANDLE) {
            vkDestroyImage(device, resources.realOutput5Image, nullptr);
            resources.realOutput5Image = VK_NULL_HANDLE;
        }
        if (resources.realOutput5Memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, resources.realOutput5Memory, nullptr);
            resources.realOutput5Memory = VK_NULL_HANDLE;
        }
        if (resources.input1View != VK_NULL_HANDLE) {
            vkDestroyImageView(device, resources.input1View, nullptr);
            resources.input1View = VK_NULL_HANDLE;
        }
        if (resources.input1Image != VK_NULL_HANDLE) {
            vkDestroyImage(device, resources.input1Image, nullptr);
            resources.input1Image = VK_NULL_HANDLE;
        }
        if (resources.input1Memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, resources.input1Memory, nullptr);
            resources.input1Memory = VK_NULL_HANDLE;
        }
        if (resources.input2View != VK_NULL_HANDLE) {
            vkDestroyImageView(device, resources.input2View, nullptr);
            resources.input2View = VK_NULL_HANDLE;
        }
        if (resources.input2Image != VK_NULL_HANDLE) {
            vkDestroyImage(device, resources.input2Image, nullptr);
            resources.input2Image = VK_NULL_HANDLE;
        }
        if (resources.input2Memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, resources.input2Memory, nullptr);
            resources.input2Memory = VK_NULL_HANDLE;
        }
        for (int i = 0; i < FX_MAX_OUTPUTS; ++i) {
            if (resources.fxAsyncOutViews[i] != VK_NULL_HANDLE) {
                vkDestroyImageView(device, resources.fxAsyncOutViews[i], nullptr);
                resources.fxAsyncOutViews[i] = VK_NULL_HANDLE;
            }
            if (resources.fxAsyncOutImages[i] != VK_NULL_HANDLE) {
                vkDestroyImage(device, resources.fxAsyncOutImages[i], nullptr);
                resources.fxAsyncOutImages[i] = VK_NULL_HANDLE;
            }
            if (resources.fxAsyncOutMemories[i] != VK_NULL_HANDLE) {
                vkFreeMemory(device, resources.fxAsyncOutMemories[i], nullptr);
                resources.fxAsyncOutMemories[i] = VK_NULL_HANDLE;
            }
            if (resources.fxAsyncOutView2[i] != VK_NULL_HANDLE) {
                vkDestroyImageView(device, resources.fxAsyncOutView2[i], nullptr);
                resources.fxAsyncOutView2[i] = VK_NULL_HANDLE;
            }
            if (resources.fxAsyncOutImage2[i] != VK_NULL_HANDLE) {
                vkDestroyImage(device, resources.fxAsyncOutImage2[i], nullptr);
                resources.fxAsyncOutImage2[i] = VK_NULL_HANDLE;
            }
            if (resources.fxAsyncOutMemory2[i] != VK_NULL_HANDLE) {
                vkFreeMemory(device, resources.fxAsyncOutMemory2[i], nullptr);
                resources.fxAsyncOutMemory2[i] = VK_NULL_HANDLE;
            }
        }
        if (cmdPool != VK_NULL_HANDLE) {
            for (auto& cmd : resources.fxAsyncCmds) {
                if (cmd != VK_NULL_HANDLE) {
                    vkFreeCommandBuffers(device, cmdPool, 1, &cmd);
                    cmd = VK_NULL_HANDLE;
                }
            }
        }
    }
    // input1/realOutput1 的 import 已销毁；对应 descriptor set 不再使用，置空避免留下悬空句柄。
    resources.dsSets[1] = VK_NULL_HANDLE;
    resources.dsSets[3] = VK_NULL_HANDLE;
    resources.dsSets[4] = VK_NULL_HANDLE;
    resources.dsSets[5] = VK_NULL_HANDLE;
    resources.dsSets[6] = VK_NULL_HANDLE;
    resources.dsSets[7] = VK_NULL_HANDLE;
    resources.dsSets[8] = VK_NULL_HANDLE;
    resources.input1.reset();
    resources.input2.reset();
    resources.realOutput1.reset();
    resources.realOutput2.reset();
    resources.realOutput3.reset();
    resources.realOutput4.reset();
    resources.realOutput5.reset();
    resources.realOutputSlotCount = 2;
    resources.fxAsyncEnabled = false;
}

void ensureFrayxelStreamLocked(ContextResources& resources) {
    if (!g_vk->frayxelFeaturesSupported) {
        throw std::runtime_error("Frayxel requires Vulkan 1.1 shaderFloat16/storage write features");
    }
    if (!bindFrayxelHostLocked()) {
        throw std::runtime_error("Frayxel Vulkan host bind failed");
    }

    FxRtApiVk api{};
    api.structSize = sizeof(api);
    int32_t rc = fxGetRealtimeApiVulkan(FXRT_ABI_V2, &api);
    if (rc != FXRT_OK || api.getCaps == nullptr || api.create == nullptr ||
        api.queryFormat == nullptr || api.record == nullptr || api.submitted == nullptr ||
        api.cancel == nullptr || api.retire == nullptr || api.destroy == nullptr ||
        api.lastError == nullptr) {
        throw std::runtime_error("Frayxel realtime Vulkan API unavailable rc=" + std::to_string(rc));
    }

    FxRtCaps caps{};
    caps.structSize = sizeof(caps);
    rc = api.getCaps(g_vk->physicalDevice, g_vk->device, g_vk->queueFamilyIndex, &caps);
    if (rc != FXRT_OK || (caps.flags & FXRT_CAP_FLOW) == 0 || caps.maxFlowMultiplier < 2) {
        throw std::runtime_error(
            "Frayxel caps unsupported rc=" + std::to_string(rc) +
            " flags=" + std::to_string(caps.flags));
    }
    resources.fxCapFlags = caps.flags;

    int32_t mode = std::clamp(g_frayxelMode.load(std::memory_order_acquire),
                              kFrayxelModeStandard, kFrayxelModePerformance);
    if (mode == kFrayxelModeBalanced && (caps.flags & FXRT_CAP_BALANCED) == 0) {
        LOGW("Frayxel balanced mode unavailable on this device; using standard");
        mode = kFrayxelModeStandard;
    }

    FxRtStreamVk* stream = nullptr;
    for (;;) {
        FxRtConfig config{};
        config.structSize = sizeof(config);
        config.algorithm = FXRT_FLOW;
        config.shaderVariant = mode == kFrayxelModePerformance ? FXRT_PERFORMANCE
            : mode == kFrayxelModeBalanced ? FXRT_BALANCED
                                           : FXRT_STANDARD;
        config.options = (mode == kFrayxelModePerformance ? FXRT_HALF_FLOW : 0u) |
                         resources.fxHdrOption;
        config.lumaMode = FX_LUMA_FLOAT16;
        config.weights = nullptr;
        config.weightCount = 0;
        rc = api.create(g_vk->physicalDevice, g_vk->device, g_vk->queueFamilyIndex,
                        &config, 0, &stream);
        if (mode == kFrayxelModeBalanced &&
            (rc == FXRT_INVALID || rc == FXRT_UNSUPPORTED)) {
            LOGW("Frayxel balanced stream refused rc=%d; falling back to standard", rc);
            stream = nullptr;
            mode = kFrayxelModeStandard;
            continue;
        }
        break;
    }
    if (rc != FXRT_OK || stream == nullptr) {
        const char* err = api.lastError != nullptr ? api.lastError() : "";
        throw std::runtime_error(
            "Frayxel create stream failed rc=" + std::to_string(rc) + " err=" + (err ? err : ""));
    }

    uint32_t formatFlags = 0;
    rc = api.queryFormat(stream, resources.vkFormat, &formatFlags);
    if (rc != FXRT_OK ||
        (formatFlags & (FX_FORMAT_INPUT | FX_FORMAT_OUTPUT)) !=
            (FX_FORMAT_INPUT | FX_FORMAT_OUTPUT)) {
        api.destroy(stream);
        throw std::runtime_error(
            "Frayxel does not accept format " + std::to_string(static_cast<int>(resources.vkFormat)) +
            " rc=" + std::to_string(rc) + " flags=" + std::to_string(formatFlags));
    }

    resources.fxApi = api;
    resources.fxStream = stream;
    resources.fxApiReady = true;
    resources.fxMode = mode;
    const int32_t requestedMultiplier =
        std::clamp(g_frayxelMultiplier.load(std::memory_order_acquire), 2, 6);
    const int32_t supportedMultiplier = std::min(
        FX_MAX_OUTPUTS + 1,
        std::max<int32_t>(2, static_cast<int32_t>(caps.maxFlowMultiplier)));
    resources.fxMultiplier = std::min(requestedMultiplier, supportedMultiplier);
    if (resources.fxMultiplier != requestedMultiplier) {
        LOGW("Frayxel maxFlowMultiplier=%u: requested x%d, using x%d",
             caps.maxFlowMultiplier, requestedMultiplier, resources.fxMultiplier);
    }
    {
        const int32_t configuredInterps = std::max<int32_t>(1, resources.fxMultiplier - 1);
        const int32_t gridInterps = (caps.flags & FXRT_CAP_PHASES) != 0 ? 3 : 0;
        resources.fxInterpCapacity = std::clamp<int32_t>(
            std::max<int32_t>(configuredInterps, gridInterps),
            1, static_cast<int32_t>(FX_MAX_OUTPUTS));
    }
    resources.fxWidth = static_cast<int32_t>(resources.width);
    resources.fxHeight = static_cast<int32_t>(resources.height);
    resources.fxFormat = resources.vkFormat;
    resources.fxSlot = 0;
    resources.fxFrameId = 0;
    resources.fxNeedReset = true;
    resources.fxInputInitialized = false;
    resources.fxDisabled.store(false, std::memory_order_release);
    resources.fxOutputCredit = 0.0;
    resources.fxSmoothedIntervalMs = 0.0;

    // 只分配当前倍率会用到的中间帧槽位（最高倍率 - 1；固定倍率至少 3 个以承载网格补帧）。
    for (int i = 0; i < resources.fxInterpCapacity; ++i) {
        const auto out = createDeviceColorImage(
            g_vk->device, g_vk->memProps, resources.width, resources.height, resources.vkFormat);
        resources.fxOutImages[i] = out.image;
        resources.fxOutMemories[i] = out.memory;
        resources.fxOutViews[i] = out.view;
    }
    for (int i = 0; i < FXRT_SLOT_COUNT; ++i) {
        VkFenceCreateInfo fenceCi{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        };
        if (vkCreateFence(g_vk->device, &fenceCi, nullptr, &resources.fxFences[i]) != VK_SUCCESS) {
            throw std::runtime_error("Frayxel fence creation failed");
        }
    }

    // 可选异步双槽：第二套中间帧输出与两条录制 command buffer 在 bootstrap 内一次性固定分配，
    // 运行期不再增长。若显存不足则释放半成品并回退同步单槽，避免开启异步导致整条管线启动失败。
    if (resources.fxAsyncEnabled) {
        bool asyncOk = true;
        std::string asyncErr;
        try {
            for (int i = 0; i < resources.fxInterpCapacity; ++i) {
                const auto out = createDeviceColorImage(
                    g_vk->device, g_vk->memProps, resources.width, resources.height, resources.vkFormat);
                resources.fxAsyncOutImages[i] = out.image;
                resources.fxAsyncOutMemories[i] = out.memory;
                resources.fxAsyncOutViews[i] = out.view;
            }
            for (int i = 0; i < resources.fxInterpCapacity; ++i) {
                const auto out = createDeviceColorImage(
                    g_vk->device, g_vk->memProps, resources.width, resources.height, resources.vkFormat);
                resources.fxAsyncOutImage2[i] = out.image;
                resources.fxAsyncOutMemory2[i] = out.memory;
                resources.fxAsyncOutView2[i] = out.view;
            }
        } catch (const std::exception& e) {
            asyncOk = false;
            asyncErr = e.what();
        }
        if (asyncOk) {
            for (int s = 0; s < kFrayxelAsyncSlots; ++s) {
                VkCommandBufferAllocateInfo cmdAi{
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                    .pNext = nullptr,
                    .commandPool = g_vk->cmdPool,
                    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                    .commandBufferCount = 1,
                };
                if (vkAllocateCommandBuffers(g_vk->device, &cmdAi, &resources.fxAsyncCmds[s]) != VK_SUCCESS) {
                    asyncOk = false;
                    asyncErr = "vkAllocateCommandBuffers failed";
                    break;
                }
            }
        }
        if (!asyncOk) {
            releaseFrayxelAsyncExtrasLocked(resources);
            LOGW("Frayxel async disabled: %s; falling back to synchronous single-slot",
                 asyncErr.c_str());
        } else {
            for (int s = 0; s < kFrayxelAsyncSlots; ++s) {
                resources.fxAsyncInputInitialized[s] = false;
                resources.fxSlotInUse[s] = false;
            }
            for (uint32_t i = 0; i < kRealOutputSlots; ++i) {
                resources.fxRealSlotInUse[i] = false;
            }
            resources.fxAsyncNextSlot = 0;
        }
    }

    LOGI("Frayxel stream ready mode=%d requestedMode=%d mult=%d requestedMult=%d interpCap=%d "
         "interpPool=%u/%u realPool=%u/%u async=%d format=%d size=%ux%u caps=%#x",
         resources.fxMode,
         g_frayxelMode.load(std::memory_order_acquire),
         resources.fxMultiplier,
         std::clamp(g_frayxelMultiplier.load(std::memory_order_acquire), 2, 6),
         resources.fxInterpCapacity,
         resources.interpOutputCount.load(std::memory_order_acquire), resources.interpPoolMax,
         resources.realOutputSlotCount, resources.realOutputSlotMax,
         static_cast<int>(resources.fxAsyncEnabled),
         static_cast<int>(resources.fxFormat),
         resources.width, resources.height,
         resources.fxCapFlags);
}

void resetBootGeometry() {
    g_bootStreamWidth.store(0, std::memory_order_release);
    g_bootStreamHeight.store(0, std::memory_order_release);
    g_bootDecoderWidth.store(0, std::memory_order_release);
    g_bootDecoderHeight.store(0, std::memory_order_release);
}

struct DecoderGeometry {
    uint32_t streamWidth{0};
    uint32_t streamHeight{0};
    float srcUvScaleX{1.0F};
    float srcUvScaleY{1.0F};
    bool actualLargerThanRequested{false};
};

DecoderGeometry resolveDecoderGeometry(const AHardwareBuffer_Desc& desc,
                                       int requestedWidth,
                                       int requestedHeight) {
    DecoderGeometry geo{};
    const uint32_t descW = desc.width;
    const uint32_t descH = desc.height;
    uint32_t reqW = requestedWidth > 0 ? static_cast<uint32_t>(requestedWidth) : 0;
    uint32_t reqH = requestedHeight > 0 ? static_cast<uint32_t>(requestedHeight) : 0;
    if (reqW == 0 || reqH == 0) {
        reqW = descW;
        reqH = descH;
    }
    // Decoder 实际输出明显大于上层请求尺寸（例如请求 720p 但实际解码出 1080p）时，
    // 以 AHB 实际尺寸作为流尺寸，避免只采样左上角请求区域再放大；小幅差异视为对齐
    // padding，仍按请求尺寸配合 srcUvScale 裁掉。
    const bool descLargerWidth =
        descW > reqW &&
        static_cast<uint64_t>(descW) * 10ULL > static_cast<uint64_t>(reqW) * 11ULL;
    const bool descLargerHeight =
        descH > reqH &&
        static_cast<uint64_t>(descH) * 10ULL > static_cast<uint64_t>(reqH) * 11ULL;
    geo.actualLargerThanRequested = descLargerWidth || descLargerHeight;
    if (geo.actualLargerThanRequested) {
        geo.streamWidth = descW;
        geo.streamHeight = descH;
        geo.srcUvScaleX = 1.0F;
        geo.srcUvScaleY = 1.0F;
    } else {
        geo.streamWidth = reqW;
        geo.streamHeight = reqH;
        if (descW > 0 && geo.streamWidth > 0) {
            geo.srcUvScaleX = std::min(
                1.0F, static_cast<float>(geo.streamWidth) / static_cast<float>(descW));
        }
        if (descH > 0 && geo.streamHeight > 0) {
            geo.srcUvScaleY = std::min(
                1.0F, static_cast<float>(geo.streamHeight) / static_cast<float>(descH));
        }
    }
    return geo;
}

bool geometryMatchesBootLocked(const DecoderGeometry& geometry,
                               const AHardwareBuffer_Desc& desc) {
    return g_bootStreamWidth.load(std::memory_order_acquire) == geometry.streamWidth &&
           g_bootStreamHeight.load(std::memory_order_acquire) == geometry.streamHeight &&
           g_bootDecoderWidth.load(std::memory_order_acquire) == desc.width &&
           g_bootDecoderHeight.load(std::memory_order_acquire) == desc.height;
}

bool teardownContextForRebootstrapLocked() {
    g_contextBootState.store(ContextBootState::kUninitialized, std::memory_order_release);
    resetBootGeometry();
    if (g_context != nullptr) {
        LOGI("stage3.2 rebuild: tearing down context stream=%ux%u decoder=%ux%u present=%ux%u",
             g_context->streamWidth, g_context->streamHeight,
             g_context->decoderWidth, g_context->decoderHeight,
             g_context->presentWidth, g_context->presentHeight);
        if (g_context->fxAsyncEnabled) {
            stopFrayxelAsyncConsumerLocked(*g_context);
        }
        stopPresenterThread();
        const bool shouldFinalizeLsfg = g_context->engine == kEngineLsfg;
        if (g_context->fxStream != nullptr) {
            destroyFrayxelStreamLocked(*g_context);
        }
        if (shouldFinalizeLsfg) {
            LSFG_3_1::finalize();
        }
    } else {
        stopPresenterThread();
    }
    g_context.reset();
    bool vkIdle = true;
    if (g_vk != nullptr && g_vk->device != VK_NULL_HANDLE) {
        vkIdle = waitQueueIdleWithTimeout(g_vk->device, g_vk->queue,
                                          1'000'000'000ULL, "context rebuild");
    }
    if (vkIdle) {
        g_vk.reset();
    } else {
        LOGW("context rebuild: GPU stalled; leaking Vulkan device");
        g_vk.release();
        g_contextBootState.store(ContextBootState::kFailed, std::memory_order_release);
        return false;
    }
    return true;
}

bool ensureVulkanAhbReady(AHardwareBuffer* ahb, int width, int height, int format) {
    if (ahb == nullptr) {
        return false;
    }

    const ProbeState state = g_probeState.load(std::memory_order_acquire);
    if (state == ProbeState::kReady) {
        return true;
    }
    if (state == ProbeState::kUnsupported) {
        return false;
    }

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(ahb, &desc);
    LOGI("stage3.2 probe start: reader=%dx%d/fmt=%d ahb=%ux%u/fmt=0x%x/usage=0x%llx",
         width, height, format,
         desc.width, desc.height, desc.format,
         static_cast<unsigned long long>(desc.usage));

    const bool ready = probeVulkanAhbSupport();
    g_probeState.store(ready ? ProbeState::kReady : ProbeState::kUnsupported, std::memory_order_release);
    return ready;
}

bool ensureContextBootstrappedImpl(AHardwareBuffer* decoderAhb,
                                   int width,
                                   int height,
                                   int format,
                                   int64_t sessionId,
                                   bool prewarmProbe) {
    if (sessionId >= 0 &&
        sessionId != g_activeSessionId.load(std::memory_order_acquire)) {
        return false;
    }
    if (!ensureVulkanAhbReady(decoderAhb, width, height, format)) {
        return false;
    }

    AHardwareBuffer_Desc decoderDesc{};
    AHardwareBuffer_describe(decoderAhb, &decoderDesc);
    const DecoderGeometry geometry = resolveDecoderGeometry(decoderDesc, width, height);

    const ContextBootState state = g_contextBootState.load(std::memory_order_acquire);
    if (state == ContextBootState::kReady) {
        if (prewarmProbe || geometryMatchesBootLocked(geometry, decoderDesc)) {
            return true;
        }
    } else if (state == ContextBootState::kFailed) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_contextMutex);
    if (sessionId >= 0 &&
        sessionId != g_activeSessionId.load(std::memory_order_acquire)) {
        return false;
    }
    const ContextBootState stateAfterLock = g_contextBootState.load(std::memory_order_acquire);
    if (stateAfterLock == ContextBootState::kReady) {
        if (prewarmProbe || geometryMatchesBootLocked(geometry, decoderDesc)) {
            return true;
        }
        const uint32_t prevStreamW = g_bootStreamWidth.load(std::memory_order_acquire);
        const uint32_t prevStreamH = g_bootStreamHeight.load(std::memory_order_acquire);
        const uint32_t prevDecoderW = g_bootDecoderWidth.load(std::memory_order_acquire);
        const uint32_t prevDecoderH = g_bootDecoderHeight.load(std::memory_order_acquire);
        LOGW("stage3.2 re-bootstrap: decoder geometry changed "
             "context stream=%ux%u decoder=%ux%u -> reader=%dx%d decoder=%ux%u stream=%ux%u "
             "uvScale=%.4fx%.4f",
             prevStreamW, prevStreamH, prevDecoderW, prevDecoderH,
             width, height,
             decoderDesc.width, decoderDesc.height,
             geometry.streamWidth, geometry.streamHeight,
             geometry.srcUvScaleX, geometry.srcUvScaleY);
        if (!teardownContextForRebootstrapLocked()) {
            return false;
        }
    } else if (stateAfterLock == ContextBootState::kFailed) {
        return false;
    }

    try {
        const uint32_t streamWidth = geometry.streamWidth;
        const uint32_t streamHeight = geometry.streamHeight;
        const VkExtent2D fgExtent = chooseFramegenExtent(
            streamWidth,
            streamHeight,
            decoderDesc.width,
            decoderDesc.height);
        const uint32_t ctxWidth = fgExtent.width;
        const uint32_t ctxHeight = fgExtent.height;
        const auto bootStart = std::chrono::steady_clock::now();

        if (geometry.actualLargerThanRequested) {
            static std::atomic<uint32_t> s_actualSizeWarnings{0};
            if (s_actualSizeWarnings.fetch_add(1, std::memory_order_relaxed) < 4) {
                LOGW("stage3.2 decoder size override: reader=%dx%d ahb=%ux%u -> stream=%ux%u",
                     width, height, decoderDesc.width, decoderDesc.height,
                     streamWidth, streamHeight);
            }
        }

        LOGI("stage3.2 bootstrap start: owned RGBA AHB context %ux%u stream=%ux%u decoder=%ux%u "
             "requested=%dx%d actualOverride=%d fmt=0x%x usage=0x%llx target=%d internalWidth=%d outputScale=%d",
             ctxWidth, ctxHeight,
             streamWidth, streamHeight,
             decoderDesc.width, decoderDesc.height,
             width, height,
             static_cast<int>(geometry.actualLargerThanRequested),
             decoderDesc.format,
             static_cast<unsigned long long>(decoderDesc.usage),
             g_outputFrameRate.load(std::memory_order_acquire),
             g_internalFramegenWidth.load(std::memory_order_acquire),
             g_outputScalePercent.load(std::memory_order_acquire));

        if (g_vk == nullptr) {
            const auto t0 = std::chrono::steady_clock::now();
            g_vk = buildVulkanContext();
            g_gpuTimedOut.store(false, std::memory_order_release);
            const auto t1 = std::chrono::steady_clock::now();
            LOGI("stage3.2 bootstrap timing: buildVulkan=%lldms total=%lldms",
                 static_cast<long long>(elapsedMs(t0, t1)),
                 static_cast<long long>(elapsedMs(bootStart, t1)));
        } else {
            LOGI("stage3.2 bootstrap timing: buildVulkan=reuse total=%lldms",
                 static_cast<long long>(elapsedMs(bootStart, std::chrono::steady_clock::now())));
        }

        const int32_t engine = g_framegenEngine.load(std::memory_order_acquire) == kEngineFrayxel
            ? kEngineFrayxel
            : kEngineLsfg;
        const bool asyncRequested =
            engine == kEngineFrayxel && g_frayxelAsync.load(std::memory_order_acquire);
        // 超分算法在流启动前已确定：只创建所选算法需要的中间图、shader module 与管线。
        const bool useSgsrUpscale =
            g_upscaler.load(std::memory_order_acquire) == kUpscalerSgsr;

        if (engine == kEngineLsfg) {
            const auto extractStart = std::chrono::steady_clock::now();
            Extract::extractShaders();
            const auto extractEnd = std::chrono::steady_clock::now();
            LOGI("stage3.2 bootstrap timing: extractShaders=%lldms total=%lldms",
                 static_cast<long long>(elapsedMs(extractStart, extractEnd)),
                 static_cast<long long>(elapsedMs(bootStart, extractEnd)));
        }

        // 先创建 LSFG 自己的 AHB 共享上下文。注意：这里还没有把 decoder AHB copy 到 owned input，
        // 所以后续 submit 仍保持关闭；这一步只验证 device/shader/context 三件事能否真正建立。
        auto resources = std::make_unique<ContextResources>();
        resources->engine = engine;
        resources->fxAsyncEnabled = asyncRequested;
        resources->width = ctxWidth;
        resources->height = ctxHeight;
        resources->streamWidth = streamWidth;
        resources->streamHeight = streamHeight;
        resources->decoderWidth = decoderDesc.width;
        resources->decoderHeight = decoderDesc.height;
        resources->srcUvScaleX = geometry.srcUvScaleX;
        resources->srcUvScaleY = geometry.srcUvScaleY;
        const int32_t outputScalePercent = g_outputScalePercent.load(std::memory_order_acquire);
        const int32_t hdrMode = g_hdrMode.load(std::memory_order_acquire);
        const bool hdrFullRange = g_hdrFullRange.load(std::memory_order_acquire);
        resources->hdrMode = hdrMode;
        resources->hdrFullRange = hdrFullRange;
        resources->hdrPassthrough =
            g_hdrEnabled.load(std::memory_order_acquire) && hdrMode != kHdrModeSdr;
        resources->presentAhbFormat = resources->ahbFormat;
        resources->presentVkFormat = resources->vkFormat;
        if (resources->hdrPassthrough) {
            if (engine == kEngineFrayxel) {
                // Frayxel 实时流只支持 SDR、scRGB 与 HDR10 PQ。月光串流的 HDR 采样已是
                // BT.2020 PQ 编码，使用与呈现一致的 10-bit PQ 格式直接交给 Frayxel。
                if (hdrMode != kHdrModeHdr10) {
                    throw std::runtime_error("Frayxel HDR supports HDR10 PQ only");
                }
                resources->ahbFormat = AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
                resources->vkFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
                resources->presentAhbFormat = resources->ahbFormat;
                resources->presentVkFormat = resources->vkFormat;
                resources->windowFormat =
                    static_cast<int32_t>(AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM);
                resources->windowDataspace = hdrDataspaceForMode(hdrMode, hdrFullRange);
                resources->bytesPerPixel = 4;
                resources->fxHdrOption = FXRT_HDR10_PQ;
            } else {
                resources->ahbFormat = AHARDWAREBUFFER_FORMAT_R16G16B16A16_FLOAT;
                resources->vkFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
                resources->windowDataspace = hdrDataspaceForMode(hdrMode, hdrFullRange);
                if (kPreferHdrRgb10Present) {
                    resources->presentAhbFormat = AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
                    resources->presentVkFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
                    resources->windowFormat =
                        static_cast<int32_t>(AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM);
                    resources->bytesPerPixel = 4;
                } else {
                    resources->presentAhbFormat = resources->ahbFormat;
                    resources->presentVkFormat = resources->vkFormat;
                    resources->windowFormat = WINDOW_FORMAT_RGBA_FP16;
                    resources->bytesPerPixel = 8;
                }
            }
        }
        resources->presentWidth = scaleOutputDimension(streamWidth, outputScalePercent);
        resources->presentHeight = scaleOutputDimension(streamHeight, outputScalePercent);
        resources->realUpscaleEnabled =
            resources->presentWidth != resources->streamWidth ||
            resources->presentHeight != resources->streamHeight;
        // 动态池内置上限：1080p 及以下 interp 最多 12 槽、real 最多 6 槽；
        // 更高分辨率仍封顶 4 槽，避免 4K 下按最大槽位膨胀显存。
        // realUpscaleEnabled 路径暂时保持 bootstrap 静态分配，上限沿用 6 槽。
        const bool largeOutputPool =
            static_cast<uint64_t>(resources->presentWidth) * resources->presentHeight <=
            1920ULL * 1080ULL;
        resources->interpPoolMax = largeOutputPool ? kMaxInterpOutputBuffers : 4U;
        resources->realOutputSlotMax = resources->realUpscaleEnabled
            ? kRealOutputSlots
            : (largeOutputPool ? kRealOutputSlots : 4U);
        const auto allocateStart = std::chrono::steady_clock::now();
        resources->input0 = allocateOwnedColorAhb(ctxWidth, ctxHeight, resources->ahbFormat);
        // Frayxel 同步路径只读 input0；LSFG 与 Frayxel 异步双槽才需要 input1（整帧乒乓）。
        if (engine != kEngineFrayxel) {
            resources->input1 = allocateOwnedColorAhb(ctxWidth, ctxHeight, resources->ahbFormat);
        } else if (resources->fxAsyncEnabled) {
            // 异步双槽额外需要 input1 与第二张 present 尺寸输出 AHB；
            // 任意一张分配失败都回退同步单槽，保证不会因为开启异步而启动失败。
            try {
                resources->input1 = allocateOwnedColorAhb(ctxWidth, ctxHeight, resources->ahbFormat);
                resources->input2 = allocateOwnedColorAhb(ctxWidth, ctxHeight, resources->ahbFormat);
                resources->realOutput1 = allocateOwnedColorAhb(
                    resources->presentWidth, resources->presentHeight, resources->presentAhbFormat);
                resources->realOutput2 = allocateOwnedColorAhb(
                    resources->presentWidth, resources->presentHeight, resources->presentAhbFormat);
            } catch (const std::exception& e) {
                LOGW("Frayxel async disabled: extra AHB allocation failed (%s); fallback to sync",
                     e.what());
                resources->input1.reset();
                resources->input2.reset();
                resources->realOutput1.reset();
                resources->realOutput2.reset();
                resources->fxAsyncEnabled = false;
            }
            if (resources->fxAsyncEnabled) {
                try {
                    resources->realOutput3 = allocateOwnedColorAhb(
                        resources->presentWidth, resources->presentHeight,
                        resources->presentAhbFormat);
                } catch (const std::exception& e) {
                    LOGW("Frayxel async: realOutput pool limited to 3 slots (%s)", e.what());
                    resources->realOutput3.reset();
                }
                if (resources->realUpscaleEnabled && resources->realOutput3 != nullptr) {
                    try {
                        resources->realOutput4 = allocateOwnedColorAhb(
                            resources->presentWidth, resources->presentHeight,
                            resources->presentAhbFormat);
                    } catch (const std::exception& e) {
                        LOGW("Frayxel async: realOutput pool limited to 4 slots (%s)", e.what());
                        resources->realOutput4.reset();
                    }
                }
                if (resources->realUpscaleEnabled && resources->realOutput4 != nullptr) {
                    try {
                        resources->realOutput5 = allocateOwnedColorAhb(
                            resources->presentWidth, resources->presentHeight,
                            resources->presentAhbFormat);
                    } catch (const std::exception& e) {
                        LOGW("Frayxel async: realOutput pool limited to 5 slots (%s)", e.what());
                        resources->realOutput5.reset();
                    }
                }
            }
        }
        resources->realOutput = allocateOwnedColorAhb(
            resources->presentWidth, resources->presentHeight, resources->presentAhbFormat);
        // 插帧输出 AHB 动态池：bootstrap 只分配基础 4 槽，避免一开始就预占最大池。
        // 动态池基础槽位：运行期按节奏延迟需求/租约压力在 [4, interpPoolMax] 内按需扩容
        //（1080p 上限 12，高分辨率上限 4），避免 0 帧/良好性能场景一开始就占满 12 槽。
        const uint32_t desiredInterpBuffers = 4u;
        resources->interpOutputCount = 0;
        for (uint32_t i = 0; i < desiredInterpBuffers; ++i) {
            try {
                resources->interpOutputs[i].ahb = allocateOwnedColorAhb(
                    resources->presentWidth, resources->presentHeight,
                    resources->presentAhbFormat);
                resources->interpOutputCount = i + 1u;
            } catch (const std::exception& e) {
                if (i < 2u) {
                    throw;
                }
                LOGW("interpOutput pool limited to %u buffers: extra AHB allocation failed (%s)",
                     resources->interpOutputCount.load(std::memory_order_acquire), e.what());
                break;
            }
        }
        LOGI("interpOutput AHB pool slots=%u max=%u present=%ux%u",
             resources->interpOutputCount.load(std::memory_order_acquire),
             resources->interpPoolMax, resources->presentWidth, resources->presentHeight);
        if (engine == kEngineLsfg) {
            resources->outputs.emplace_back(
                allocateOwnedColorAhb(ctxWidth, ctxHeight, resources->ahbFormat));
        }
        const auto allocateEnd = std::chrono::steady_clock::now();
        LOGI("stage3.2 bootstrap timing: allocateOwnedAhb=%lldms total=%lldms fg=%ux%u present=%ux%u hdrPass=%d hdrMode=%d fullRange=%d dataspace=0x%x vkFmt=%d ahbFmt=0x%x presentVkFmt=%d presentAhbFmt=0x%x bpp=%u",
             static_cast<long long>(elapsedMs(allocateStart, allocateEnd)),
             static_cast<long long>(elapsedMs(bootStart, allocateEnd)),
             ctxWidth, ctxHeight,
             resources->presentWidth, resources->presentHeight,
             static_cast<int>(resources->hdrPassthrough),
             hdrMode,
             static_cast<int>(hdrFullRange),
             resources->windowDataspace,
             static_cast<int>(resources->vkFormat),
             resources->ahbFormat,
             static_cast<int>(resources->presentVkFormat),
             resources->presentAhbFormat,
             resources->bytesPerPixel);

        std::vector<AHardwareBuffer*> outputAhbs;
        if (engine == kEngineLsfg) {
            outputAhbs.reserve(resources->outputs.size());
            for (const auto& output : resources->outputs) {
                outputAhbs.push_back(output.get());
            }

            setenv("DISABLE_LSFG", "1", 1); // NOLINT(concurrency-mt-unsafe)
            const bool hdrEnabled = g_hdrEnabled.load(std::memory_order_acquire);
            constexpr float kFlowScale = 1.0F; // 实测：Adreno 上 <1.0 反而显著变慢（0.5 → waitIdle 65ms→245ms）
            const auto lsfgInitStart = std::chrono::steady_clock::now();
            LSFG_3_1::initialize(
                kFirstAvailableDeviceUuid,
                hdrEnabled,
                kFlowScale,
                kGenerationCount,
                loadTranslatedShader);
            const auto lsfgInitEnd = std::chrono::steady_clock::now();
            LOGI("stage3.2 bootstrap: LSFG_3_1::initialize isHdr=%d flowScale=%.2f generationCount=%u",
                 static_cast<int>(hdrEnabled), kFlowScale, kGenerationCount);
            LOGI("stage3.2 bootstrap timing: lsfgInitialize=%lldms total=%lldms",
                 static_cast<long long>(elapsedMs(lsfgInitStart, lsfgInitEnd)),
                 static_cast<long long>(elapsedMs(bootStart, lsfgInitEnd)));

            const auto createContextStart = std::chrono::steady_clock::now();
            resources->contextId = LSFG_3_1::createContextFromAHB(
                resources->input0.get(),
                resources->input1.get(),
                outputAhbs,
                VkExtent2D{ctxWidth, ctxHeight},
                resources->vkFormat);
            const auto createContextEnd = std::chrono::steady_clock::now();
            LOGI("stage3.2 bootstrap timing: createContextFromAHB=%lldms total=%lldms context=%d",
                 static_cast<long long>(elapsedMs(createContextStart, createContextEnd)),
                 static_cast<long long>(elapsedMs(bootStart, createContextEnd)),
                 resources->contextId);
            unsetenv("DISABLE_LSFG"); // NOLINT(concurrency-mt-unsafe)
        } else {
            LOGI("stage3.2 bootstrap: engine=frayxel (skip LSFG initialize and Lossless.dll extraction)");
        }

        // 阶段 3.3a-iii.a：把 owned input0/input1 RGBA AHB 同步 import 到我们自己的 VkDevice，
        // 这样后面 compute shader 可以把 YUV decoder 帧解码写到这些 VkImage 上，LSFG 通过 AHB
        // 共享自动看到内容。output AHB 暂不在我们这边 import，由 LSFG 内部 device 持有。
        resources->ownerDevice = g_vk->device;
        resources->ownerQueue = g_vk->queue;
        resources->ownerInstance = g_vk->instance;
        resources->ownerGipa = g_vk->instanceProcAddr;
        resources->ownerGdpa = g_vk->deviceProcAddr;
        resources->ownerCmdPool = g_vk->cmdPool;
        const auto ownedImportStart = std::chrono::steady_clock::now();
        {
            auto in0 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                           resources->input0.get(), ctxWidth, ctxHeight,
                                           resources->vkFormat);
            resources->input0Image = in0.image;
            resources->input0Memory = in0.memory;
            resources->input0View = in0.view;
            if (engine != kEngineFrayxel) {
                auto in1 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                               resources->input1.get(), ctxWidth, ctxHeight,
                                               resources->vkFormat);
                resources->input1Image = in1.image;
                resources->input1Memory = in1.memory;
                resources->input1View = in1.view;
            }
            auto real = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                            resources->realOutput.get(),
                                            resources->presentWidth,
                                            resources->presentHeight,
                                            resources->presentVkFormat);
            resources->realOutputImage = real.image;
            resources->realOutputMemory = real.memory;
            resources->realOutputView = real.view;
            if (engine == kEngineFrayxel && resources->fxAsyncEnabled) {
                // 异步三槽所需的额外 AHB import；失败时清理半成品并回退同步路径。
                try {
                    auto in1 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                   resources->input1.get(), ctxWidth, ctxHeight,
                                                   resources->vkFormat);
                    resources->input1Image = in1.image;
                    resources->input1Memory = in1.memory;
                    resources->input1View = in1.view;
                    auto in2 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                   resources->input2.get(), ctxWidth, ctxHeight,
                                                   resources->vkFormat);
                    resources->input2Image = in2.image;
                    resources->input2Memory = in2.memory;
                    resources->input2View = in2.view;
                    auto real1 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                     resources->realOutput1.get(),
                                                     resources->presentWidth,
                                                     resources->presentHeight,
                                                     resources->presentVkFormat);
                    resources->realOutput1Image = real1.image;
                    resources->realOutput1Memory = real1.memory;
                    resources->realOutput1View = real1.view;
                    auto real2 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                     resources->realOutput2.get(),
                                                     resources->presentWidth,
                                                     resources->presentHeight,
                                                     resources->presentVkFormat);
                    resources->realOutput2Image = real2.image;
                    resources->realOutput2Memory = real2.memory;
                    resources->realOutput2View = real2.view;
                    resources->realOutputSlotCount = 3;
                } catch (const std::exception& e) {
                    LOGW("Frayxel async disabled: extra AHB import failed (%s); fallback to sync",
                         e.what());
                    releaseFrayxelAsyncExtrasLocked(*resources);
                }
            }
            if (resources->fxAsyncEnabled && resources->realOutput3 != nullptr) {
                try {
                    auto real3 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                     resources->realOutput3.get(),
                                                     resources->presentWidth,
                                                     resources->presentHeight,
                                                     resources->presentVkFormat);
                    resources->realOutput3Image = real3.image;
                    resources->realOutput3Memory = real3.memory;
                    resources->realOutput3View = real3.view;
                    resources->realOutputSlotCount = 4;
                } catch (const std::exception& e) {
                    LOGW("Frayxel async: realOutput import limited to 3 slots (%s)", e.what());
                    if (resources->realOutput3View != VK_NULL_HANDLE) {
                        vkDestroyImageView(g_vk->device, resources->realOutput3View, nullptr);
                    }
                    if (resources->realOutput3Image != VK_NULL_HANDLE) {
                        vkDestroyImage(g_vk->device, resources->realOutput3Image, nullptr);
                    }
                    if (resources->realOutput3Memory != VK_NULL_HANDLE) {
                        vkFreeMemory(g_vk->device, resources->realOutput3Memory, nullptr);
                    }
                    resources->realOutput3View = VK_NULL_HANDLE;
                    resources->realOutput3Image = VK_NULL_HANDLE;
                    resources->realOutput3Memory = VK_NULL_HANDLE;
                    resources->realOutput3.reset();
                    resources->realOutputSlotCount =
                        resources->realOutput2View != VK_NULL_HANDLE ? 3 : 2;
                }
            }
            if (resources->fxAsyncEnabled && resources->realOutputSlotCount >= 4 &&
                resources->realOutput4 != nullptr) {
                try {
                    auto real4 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                     resources->realOutput4.get(),
                                                     resources->presentWidth,
                                                     resources->presentHeight,
                                                     resources->presentVkFormat);
                    resources->realOutput4Image = real4.image;
                    resources->realOutput4Memory = real4.memory;
                    resources->realOutput4View = real4.view;
                    resources->realOutputSlotCount = 5;
                } catch (const std::exception& e) {
                    LOGW("Frayxel async: realOutput import limited to 4 slots (%s)", e.what());
                    if (resources->realOutput4View != VK_NULL_HANDLE) {
                        vkDestroyImageView(g_vk->device, resources->realOutput4View, nullptr);
                    }
                    if (resources->realOutput4Image != VK_NULL_HANDLE) {
                        vkDestroyImage(g_vk->device, resources->realOutput4Image, nullptr);
                    }
                    if (resources->realOutput4Memory != VK_NULL_HANDLE) {
                        vkFreeMemory(g_vk->device, resources->realOutput4Memory, nullptr);
                    }
                    resources->realOutput4View = VK_NULL_HANDLE;
                    resources->realOutput4Image = VK_NULL_HANDLE;
                    resources->realOutput4Memory = VK_NULL_HANDLE;
                    resources->realOutput4.reset();
                }
            }
            if (resources->fxAsyncEnabled && resources->realOutputSlotCount >= 5 &&
                resources->realOutput5 != nullptr) {
                try {
                    auto real5 = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                     resources->realOutput5.get(),
                                                     resources->presentWidth,
                                                     resources->presentHeight,
                                                     resources->presentVkFormat);
                    resources->realOutput5Image = real5.image;
                    resources->realOutput5Memory = real5.memory;
                    resources->realOutput5View = real5.view;
                    resources->realOutputSlotCount = kRealOutputSlots;
                } catch (const std::exception& e) {
                    LOGW("Frayxel async: realOutput import limited to 5 slots (%s)", e.what());
                    if (resources->realOutput5View != VK_NULL_HANDLE) {
                        vkDestroyImageView(g_vk->device, resources->realOutput5View, nullptr);
                    }
                    if (resources->realOutput5Image != VK_NULL_HANDLE) {
                        vkDestroyImage(g_vk->device, resources->realOutput5Image, nullptr);
                    }
                    if (resources->realOutput5Memory != VK_NULL_HANDLE) {
                        vkFreeMemory(g_vk->device, resources->realOutput5Memory, nullptr);
                    }
                    resources->realOutput5View = VK_NULL_HANDLE;
                    resources->realOutput5Image = VK_NULL_HANDLE;
                    resources->realOutput5Memory = VK_NULL_HANDLE;
                    resources->realOutput5.reset();
                }
            }
            for (uint32_t i = 0; i < resources->interpOutputCount.load(std::memory_order_acquire); ++i) {
                try {
                    auto interp = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                      resources->interpOutputs[i].ahb.get(),
                                                      resources->presentWidth,
                                                      resources->presentHeight,
                                                      resources->presentVkFormat);
                    resources->interpOutputs[i].image = interp.image;
                    resources->interpOutputs[i].memory = interp.memory;
                    resources->interpOutputs[i].view = interp.view;
                } catch (const std::exception& e) {
                    if (i < 2u) {
                        throw;
                    }
                    LOGW("interpOutput pool limited to %u buffers: extra AHB import failed (%s)",
                         i, e.what());
                    resources->interpOutputCount.store(i, std::memory_order_release);
                    for (uint32_t j = i; j < kMaxInterpOutputBuffers; ++j) {
                        resources->interpOutputs[j].ahb.reset();
                    }
                    break;
                }
            }
            if (engine == kEngineLsfg) {
                auto lsfgOut = importOwnedColorAhb(g_vk->device, g_vk->memProps,
                                                   resources->outputs[0].get(), ctxWidth, ctxHeight,
                                                   resources->vkFormat);
                resources->lsfgOutputImage = lsfgOut.image;
                resources->lsfgOutputMemory = lsfgOut.memory;
                resources->lsfgOutputView = lsfgOut.view;
            }
            if (!useSgsrUpscale) {
                auto fsrIntermediate = createDeviceColorImage(
                    g_vk->device,
                    g_vk->memProps,
                    resources->presentWidth,
                    resources->presentHeight,
                    resources->vkFormat);
                resources->fsrIntermediateImage = fsrIntermediate.image;
                resources->fsrIntermediateMemory = fsrIntermediate.memory;
                resources->fsrIntermediateView = fsrIntermediate.view;
            }
            if (resources->realUpscaleEnabled) {
                const int realSourceSlotCount =
                    (engine == kEngineFrayxel && resources->fxAsyncEnabled)
                        ? kFrayxelAsyncSlots
                        : 1;
                for (int s = 0; s < realSourceSlotCount; ++s) {
                    const auto realSrc = createDeviceColorImage(
                        g_vk->device,
                        g_vk->memProps,
                        resources->streamWidth,
                        resources->streamHeight,
                        resources->vkFormat);
                    resources->realSourceImages[s] = realSrc.image;
                    resources->realSourceMemories[s] = realSrc.memory;
                    resources->realSourceViews[s] = realSrc.view;
                }
            }
        }
        const auto ownedImportEnd = std::chrono::steady_clock::now();
        LOGI("stage3.2 bootstrap timing: importOwnedRgbaAhb=%lldms total=%lldms",
             static_cast<long long>(elapsedMs(ownedImportStart, ownedImportEnd)),
             static_cast<long long>(elapsedMs(bootStart, ownedImportEnd)));

        // 编译内嵌的 YUV→RGBA compute shader（descriptor 套件需要 ycbcr conversion，
        // 留到 iii.b 接到首帧时再建）。
        const auto shaderModuleStart = std::chrono::steady_clock::now();
        {
            size_t shaderSize = k_yuv_to_rgba_spv_size;
            const uint32_t* shaderCode = k_yuv_to_rgba_spv;
            if (engine == kEngineFrayxel && resources->hdrPassthrough) {
                shaderSize = k_yuv_to_rgb10a2_spv_size;
                shaderCode = k_yuv_to_rgb10a2_spv;
            } else if (resources->hdrPassthrough) {
                shaderSize = k_yuv_to_rgba16f_spv_size;
                shaderCode = k_yuv_to_rgba16f_spv;
            }
            VkShaderModuleCreateInfo smCi{
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .codeSize = shaderSize,
                .pCode = shaderCode,
            };
            if (vkCreateShaderModule(g_vk->device, &smCi, nullptr, &resources->shaderModule) != VK_SUCCESS) {
                throw std::runtime_error("vkCreateShaderModule (yuv_to_rgba) failed");
            }
        }
        {
            if (resources->presentVkFormat != resources->vkFormat) {
                VkShaderModuleCreateInfo smCi{
                    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .codeSize = k_yuv_to_rgb10a2_spv_size,
                    .pCode = k_yuv_to_rgb10a2_spv,
                };
                if (vkCreateShaderModule(g_vk->device, &smCi, nullptr,
                                         &resources->presentShaderModule) != VK_SUCCESS) {
                    throw std::runtime_error("vkCreateShaderModule (yuv_to_rgb10a2) failed");
                }
            }
        }
        if (!useSgsrUpscale) {
            {
                const auto shader = FsrUpscaler::easuShaderForIntermediateFormat(resources->vkFormat);
                VkShaderModuleCreateInfo smCi{
                    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .codeSize = shader.size,
                    .pCode = shader.code,
                };
                if (vkCreateShaderModule(g_vk->device, &smCi, nullptr, &resources->upscaleShaderModule) != VK_SUCCESS) {
                    throw std::runtime_error(std::string("vkCreateShaderModule (") + shader.name + ") failed");
                }
            }
            {
                const auto shader = FsrUpscaler::rcasShaderForOutputFormat(resources->presentVkFormat);
                VkShaderModuleCreateInfo smCi{
                    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .codeSize = shader.size,
                    .pCode = shader.code,
                };
                if (vkCreateShaderModule(g_vk->device, &smCi, nullptr,
                                         &resources->upscaleRcasShaderModule) != VK_SUCCESS) {
                    throw std::runtime_error(std::string("vkCreateShaderModule (") + shader.name + ") failed");
                }
            }
        } else {
            const auto shader = FsrUpscaler::sgsrShaderForOutputFormat(resources->presentVkFormat);
            VkShaderModuleCreateInfo smCi{
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .codeSize = shader.size,
                .pCode = shader.code,
            };
            if (vkCreateShaderModule(g_vk->device, &smCi, nullptr,
                                     &resources->sgsrShaderModule) != VK_SUCCESS) {
                throw std::runtime_error(std::string("vkCreateShaderModule (") + shader.name + ") failed");
            }
        }
        const bool oneToOneCopy =
            resources->width == resources->presentWidth &&
            resources->height == resources->presentHeight &&
            resources->vkFormat == resources->presentVkFormat;
        if (oneToOneCopy) {
            const auto shader = FsrUpscaler::copyShaderForOutputFormat(resources->presentVkFormat);
            VkShaderModuleCreateInfo smCi{
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .codeSize = shader.size,
                .pCode = shader.code,
            };
            if (vkCreateShaderModule(g_vk->device, &smCi, nullptr,
                                     &resources->copyShaderModule) != VK_SUCCESS) {
                throw std::runtime_error(std::string("vkCreateShaderModule (") + shader.name + ") failed");
            }
        }
        const auto shaderModuleEnd = std::chrono::steady_clock::now();
        LOGI("stage3.2 bootstrap timing: shaderModules=%lldms total=%lldms",
             static_cast<long long>(elapsedMs(shaderModuleStart, shaderModuleEnd)),
             static_cast<long long>(elapsedMs(bootStart, shaderModuleEnd)));
        LOGI("stage3.3a-iii.a: owned RGBA AHB imported ok fg=%ux%u present=%ux%u srcUvScale=%.4fx%.4f",
             resources->width, resources->height,
             resources->presentWidth, resources->presentHeight,
             resources->srcUvScaleX, resources->srcUvScaleY);

        if (engine == kEngineFrayxel) {
            ensureFrayxelStreamLocked(*resources);
        }

        g_context = std::move(resources);
        if (g_context->fxAsyncEnabled && g_context->fxStream != nullptr) {
            try {
                startFrayxelAsyncConsumerLocked(*g_context);
            } catch (const std::exception& e) {
                LOGW("Frayxel async consumer start failed (%s); fallback to sync", e.what());
                releaseFrayxelAsyncExtrasLocked(*g_context);
            }
        }

        // 之前这里调一次 LSFG presentContext 做 smoke，但会让 LSFG 内部 frameIdx 起点变成 1，
        // 与本侧 pingPongIndex 起点 0 错位（slot mismatch，3.3b 的插帧会读到错误 slot）。
        // 删掉 smoke：3.3b 的真实 dispatch+presentContext 已经覆盖了 LSFG 调用路径。

        LOGI("stage3.2 bootstrap ok: engine=%d lsfgContext=%d lsfgOutputs=%zu fxStream=%p fxMult=%d fxAsync=%d",
             g_context->engine, g_context->contextId, g_context->outputs.size(),
             static_cast<void*>(g_context->fxStream), g_context->fxMultiplier,
             static_cast<int>(g_context->fxAsyncEnabled));

        g_bootStreamWidth.store(g_context->streamWidth, std::memory_order_release);
        g_bootStreamHeight.store(g_context->streamHeight, std::memory_order_release);
        g_bootDecoderWidth.store(decoderDesc.width, std::memory_order_release);
        g_bootDecoderHeight.store(decoderDesc.height, std::memory_order_release);
        g_contextBootState.store(ContextBootState::kReady, std::memory_order_release);
        return true;
    } catch (const std::exception& e) {
        unsetenv("DISABLE_LSFG"); // NOLINT(concurrency-mt-unsafe)
        LOGE("stage3.2 bootstrap failed: %s", e.what());
        if (g_framegenEngine.load(std::memory_order_acquire) != kEngineFrayxel) {
            LSFG_3_1::finalize();
        }
        g_context.reset();
        bool vkIdle = true;
        if (g_vk != nullptr && g_vk->device != VK_NULL_HANDLE) {
            vkIdle = waitQueueIdleWithTimeout(g_vk->device, g_vk->queue,
                                              1'000'000'000ULL, "bootstrap cleanup");
        }
        if (vkIdle) {
            g_vk.reset();
        } else {
            LOGW("bootstrap cleanup: GPU stalled; leaking Vulkan device");
            g_vk.release();
        }
        resetBootGeometry();
        g_contextBootState.store(ContextBootState::kFailed, std::memory_order_release);
        return false;
    }
}

bool ensureContextBootstrapped(AHardwareBuffer* decoderAhb,
                               int width,
                               int height,
                               int format,
                               int64_t sessionId) {
    return ensureContextBootstrappedImpl(decoderAhb, width, height, format, sessionId, false);
}

bool prewarmContext(int width, int height) {
    if (width <= 0 || height <= 0) {
        LOGW("stage3.2 prewarm skipped: invalid stream size %dx%d", width, height);
        return false;
    }

    const ContextBootState state = g_contextBootState.load(std::memory_order_acquire);
    if (state == ContextBootState::kReady) {
        LOGI("stage3.2 prewarm skipped: context already ready stream=%dx%d", width, height);
        return true;
    }
    if (state == ContextBootState::kFailed) {
        LOGW("stage3.2 prewarm skipped: context already failed stream=%dx%d", width, height);
        return false;
    }

    AHardwareBuffer_Desc desc{
        .width = static_cast<uint32_t>(width),
        .height = static_cast<uint32_t>(height),
        .layers = 1,
        .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
        .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                 AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT,
        .stride = 0,
        .rfu0 = 0,
        .rfu1 = 0,
    };

    AHardwareBuffer* raw = nullptr;
    if (AHardwareBuffer_allocate(&desc, &raw) != 0 || raw == nullptr) {
        LOGW("stage3.2 prewarm failed: probe AHB allocate %dx%d", width, height);
        return false;
    }

    AhbPtr probeAhb(raw);
    LOGI("stage3.2 prewarm start: stream=%dx%d target=%d internalWidth=%d",
         width, height,
         g_outputFrameRate.load(std::memory_order_acquire),
         g_internalFramegenWidth.load(std::memory_order_acquire));
    return ensureContextBootstrappedImpl(
        probeAhb.get(),
        width,
        height,
        AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
        -1,
        true);
}

LinkDiagSnapshot takeLinkDiagSnapshot() {
    LinkDiagSnapshot snapshot;
    snapshot.gpuFenceMaxMs =
        g_diagGpuFenceMaxMs.exchange(0, std::memory_order_relaxed);
    snapshot.gpuFenceLastMs =
        g_diagGpuFenceLastMs.load(std::memory_order_relaxed);
    snapshot.upscaleWaitMaxMs =
        g_diagUpscaleWaitMaxMs.exchange(0, std::memory_order_relaxed);
    snapshot.upscaleWaitLastMs =
        g_diagUpscaleWaitLastMs.load(std::memory_order_relaxed);
    return snapshot;
}

StatsSnapshot getStatsSnapshot() {
    StatsSnapshot snapshot{};
    snapshot.realFrames = g_statsRealFrames.load(std::memory_order_acquire);
    snapshot.interpolatedFrames = g_statsInterpolatedFrames.load(std::memory_order_acquire);
    snapshot.bypassFrames = g_statsBypassFrames.load(std::memory_order_acquire);
    snapshot.realOnlyFrames = g_statsRealOnlyFrames.load(std::memory_order_acquire);
    snapshot.presenterDrops = g_statsPresenterDrops.load(std::memory_order_acquire);
    snapshot.fallbackFrames = g_statsFallbackFrames.load(std::memory_order_acquire);
    snapshot.queueDepth = g_statsQueueDepth.load(std::memory_order_acquire);
    snapshot.outputFrameRate = g_outputFrameRate.load(std::memory_order_acquire);
    snapshot.inputFpsTenths = g_statsInputFpsTenths.load(std::memory_order_acquire);
    snapshot.mode = g_statsMode.load(std::memory_order_acquire);
    snapshot.lastLsfgWaitMs = g_statsLastLsfgWaitMs.load(std::memory_order_acquire);
    snapshot.lastBlitMs = g_statsLastBlitMs.load(std::memory_order_acquire);
    return snapshot;
}

void reset(int64_t sessionId) {
    std::lock_guard<std::mutex> lock(g_contextMutex);
    g_activeSessionId.store(sessionId, std::memory_order_release);
    if (g_context != nullptr && g_context->fxAsyncEnabled) {
        stopFrayxelAsyncConsumerLocked(*g_context);
    }
    stopPresenterThread();
    resetStats();
    bool shouldFinalizeLsfg = true;
    if (g_context != nullptr) {
        LOGI("stage3.2 reset: deleting context engine=%d lsfgId=%d fxStream=%p",
             g_context->engine, g_context->contextId,
             static_cast<void*>(g_context->fxStream));
        shouldFinalizeLsfg = g_context->engine == kEngineLsfg;
        if (g_context->fxStream != nullptr) {
            destroyFrayxelStreamLocked(*g_context);
        }
    }
    if (shouldFinalizeLsfg) {
        LSFG_3_1::finalize();
    }
    g_context.reset();
    bool vkIdle = true;
    if (g_vk != nullptr && g_vk->device != VK_NULL_HANDLE) {
        vkIdle = waitQueueIdleWithTimeout(g_vk->device, g_vk->queue,
                                          1'000'000'000ULL, "reset");
    }
    if (vkIdle) {
        g_vk.reset();
    } else {
        LOGW("reset: GPU stalled; leaking Vulkan device");
        g_vk.release();
    }
    g_probeState.store(ProbeState::kUninitialized, std::memory_order_release);
    resetBootGeometry();
    g_contextBootState.store(ContextBootState::kUninitialized, std::memory_order_release);
    g_adaptive = AdaptiveFramegenState{};
    g_adaptiveAppliedReset = g_adaptiveResetRequest.load(std::memory_order_acquire);
    g_adaptiveResyncDropBeforeFrame.store(0, std::memory_order_release);
    resetOutputPhaseClock();
    {
        std::lock_guard<std::mutex> enqueueLock(g_enqueueMutex);
        if (g_outputWindow != nullptr) {
            ANativeWindow_release(g_outputWindow);
            g_outputWindow = nullptr;
            g_outputViewWidth = 0;
            g_outputViewHeight = 0;
            g_outputWindowConfiguredW = 0;
            g_outputWindowConfiguredH = 0;
            g_outputWindowConfiguredFormat = 0;
            g_outputWindowConfiguredDataspace = 0;
            g_outputWindowHintedFps = 0;
            g_outputWindowHintAttemptedFps = 0;
            g_outputWindowBuffersRequested = false;
            g_presentCount.store(0, std::memory_order_relaxed);
        }
        g_surfaceControlHolder.reset();
        g_surfaceControlDirectEnabled.store(false, std::memory_order_release);
    }
}

void setEngineConfig(int32_t engine,
                     int32_t frayxelMultiplier,
                     int32_t frayxelMode,
                     bool frayxelAsync) {
    const int32_t clampedEngine = engine == kEngineFrayxel ? kEngineFrayxel : kEngineLsfg;
    const int32_t clampedMultiplier = std::clamp(frayxelMultiplier, 2, 6);
    const int32_t clampedMode = std::clamp(
        frayxelMode, kFrayxelModeStandard, kFrayxelModePerformance);
    const int32_t prevEngine =
        g_framegenEngine.exchange(clampedEngine, std::memory_order_acq_rel);
    const int32_t prevMultiplier =
        g_frayxelMultiplier.exchange(clampedMultiplier, std::memory_order_acq_rel);
    const int32_t prevMode = g_frayxelMode.exchange(clampedMode, std::memory_order_acq_rel);
    const bool prevAsync = g_frayxelAsync.exchange(frayxelAsync, std::memory_order_acq_rel);
    if (prevEngine != clampedEngine || prevMultiplier != clampedMultiplier ||
        prevMode != clampedMode || prevAsync != frayxelAsync) {
        LOGI("setEngineConfig: engine=%d mult=%d mode=%d async=%d "
             "(prev engine=%d mult=%d mode=%d async=%d)",
             clampedEngine, clampedMultiplier, clampedMode, static_cast<int>(frayxelAsync),
             prevEngine, prevMultiplier, prevMode, static_cast<int>(prevAsync));
    }
}

void setUpscaler(int32_t upscaler) {
    const int32_t clamped = upscaler == kUpscalerSgsr ? kUpscalerSgsr : kUpscalerFsr1;
    const int32_t prev = g_upscaler.exchange(clamped, std::memory_order_acq_rel);
    if (prev != clamped) {
        LOGI("setUpscaler: %d -> %d (effective on next bootstrap)", prev, clamped);
    }
}

void setOutputScalePercent(int32_t percent) {
    const int32_t clamped = std::clamp(percent, 100, 200);
    const int32_t prev = g_outputScalePercent.exchange(clamped, std::memory_order_acq_rel);
    if (prev != clamped) {
        LOGI("setOutputScalePercent: %d%% -> %d%% (effective on next bootstrap)",
             prev, clamped);
    }
}

void setHdrMode(int32_t mode, bool fullRange) {
    const int32_t clampedMode =
        mode == kHdrModeHlg ? kHdrModeHlg :
        mode == kHdrModeHdr10 ? kHdrModeHdr10 :
        kHdrModeSdr;
    const int32_t prevMode = g_hdrMode.exchange(clampedMode, std::memory_order_acq_rel);
    const bool enabled = clampedMode != kHdrModeSdr;
    const bool prevEnabled = g_hdrEnabled.exchange(enabled, std::memory_order_acq_rel);
    const bool clampedFullRange = enabled && fullRange;
    const bool prevFullRange = g_hdrFullRange.exchange(clampedFullRange, std::memory_order_acq_rel);
    if (prevMode != clampedMode ||
        prevEnabled != enabled ||
        prevFullRange != clampedFullRange) {
        LOGI("setHdrMode: %d -> %d enabled=%d fullRange=%d (effective on next bootstrap)",
             prevMode,
             clampedMode,
             static_cast<int>(enabled),
             static_cast<int>(clampedFullRange));
    }
}

void setOutputFrameRate(int32_t fps) {
    const int32_t clampedFps = std::max(0, fps);
    // 不抢 g_contextMutex：自适应状态由下一帧 dispatch 在实际持锁时重置，
    // window frame-rate hint 由 enqueue 路径按新目标帧率应用。
    g_adaptiveResetRequest.fetch_add(1, std::memory_order_acq_rel);
    const int32_t prev = g_outputFrameRate.exchange(clampedFps, std::memory_order_acq_rel);
    if (prev != clampedFps) {
        resetOutputPhaseClock();
        LOGI("stage3.3d: output target fps %d -> %d; adaptive state reset",
             prev, clampedFps);
    }
}

void setAdaptivePtsEnabled(bool enabled) {
    const bool prev = g_adaptivePtsEnabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled) {
        resetOutputPhaseClock();
        LOGI("stage3.3d: adaptive PTS frame generation %d -> %d (effective on next bootstrap)",
             static_cast<int>(prev), static_cast<int>(enabled));
    }
}

void setInputJitterBuffer(int32_t frames) {
    const int32_t clamped = std::clamp(frames, 0, 2);
    const int32_t prev =
        g_inputJitterBufferFrames.exchange(clamped, std::memory_order_acq_rel);
    if (prev != clamped) {
        g_inputJitterBufferExtraNs.store(0, std::memory_order_release);
        g_inputJitterBufferDelayNs.store(0, std::memory_order_release);
        resetOutputPhaseClock();
        LOGI("stage3.3d: frame generation input jitter buffer %d -> %d frames",
             prev, clamped);
    }
}

void setFramegenPacing(int32_t mode,
                       int32_t windowSeconds,
                       int32_t percentile,
                       int32_t maxDelayMs) {
    const int32_t clampedMode = mode == 1 ? 1 : 0;
    const int32_t clampedWindow = std::clamp(windowSeconds, 0, 300);
    const int32_t clampedPercentile = std::clamp(percentile, 0, 100);
    const int32_t clampedMaxDelay = std::clamp(maxDelayMs, 0, 1000);
    const int32_t prevMode =
        g_framegenPacingMode.exchange(clampedMode, std::memory_order_acq_rel);
    const int32_t prevWindow =
        g_dynamicJitterWindowSec.exchange(clampedWindow, std::memory_order_acq_rel);
    const int32_t prevPercentile =
        g_dynamicJitterPercentile.exchange(clampedPercentile, std::memory_order_acq_rel);
    const int32_t prevMaxDelay =
        g_dynamicJitterMaxDelayMs.exchange(clampedMaxDelay, std::memory_order_acq_rel);
    if (prevMode != clampedMode || prevWindow != clampedWindow ||
        prevPercentile != clampedPercentile || prevMaxDelay != clampedMaxDelay) {
        g_dynamicPacingDelayNs.store(0, std::memory_order_release);
        g_outputPacingDelayNs.store(0, std::memory_order_release);
        g_pacingConfigGeneration.fetch_add(1, std::memory_order_acq_rel);
        resetOutputPhaseClock();
        LOGI("stage3.3d: framegen pacing mode=%d window=%ds percentile=%d maxDelay=%dms "
             "(prev mode=%d window=%ds percentile=%d maxDelay=%dms)",
             clampedMode, clampedWindow, clampedPercentile, clampedMaxDelay,
             prevMode, prevWindow, prevPercentile, prevMaxDelay);
    }
}

void setTuningConfig(int32_t internalWidth,
                     int32_t presentMode,
                     int32_t slowLsfgThresholdMs,
                     int32_t presentQueueMax,
                     bool allowHighInputBypass,
                     int32_t cadenceBreakMs) {
    const int32_t clampedWidth = std::clamp(internalWidth, 0, 3840);
    const int32_t clampedPresentMode = presentMode == 1 ? 1 : 0;
    const int32_t clampedSlowThreshold = std::clamp(slowLsfgThresholdMs, 0, 100);
    const int32_t clampedQueueMax = std::clamp(presentQueueMax, 1, 12);
    const int32_t clampedCadenceBreakMs = std::clamp(cadenceBreakMs, 0, 240);

    const int32_t prevWidth = g_internalFramegenWidth.exchange(clampedWidth, std::memory_order_acq_rel);
    const int32_t prevMode = g_presentMode.exchange(clampedPresentMode, std::memory_order_acq_rel);
    const int32_t prevSlow = g_slowLsfgThresholdMs.exchange(clampedSlowThreshold, std::memory_order_acq_rel);
    const int32_t prevQueue = g_presentQueueMax.exchange(clampedQueueMax, std::memory_order_acq_rel);
    const bool prevAllowHighInputBypass =
        g_allowHighInputBypass.exchange(allowHighInputBypass, std::memory_order_acq_rel);
    const int32_t prevCadenceBreakMs =
        g_cadenceBreakMs.exchange(clampedCadenceBreakMs, std::memory_order_acq_rel);
    if (prevWidth != clampedWidth ||
        prevMode != clampedPresentMode ||
        prevSlow != clampedSlowThreshold ||
        prevQueue != clampedQueueMax ||
        prevAllowHighInputBypass != allowHighInputBypass ||
        prevCadenceBreakMs != clampedCadenceBreakMs) {
        LOGI("stage3.3d: tuning width=%d mode=%d slowMs=%d queueMax=%d highBypass=%d cadenceMs=%d "
             "(prev width=%d mode=%d slowMs=%d queueMax=%d highBypass=%d cadenceMs=%d)",
             clampedWidth, clampedPresentMode, clampedSlowThreshold, clampedQueueMax,
             static_cast<int>(allowHighInputBypass), clampedCadenceBreakMs,
             prevWidth, prevMode, prevSlow, prevQueue,
             static_cast<int>(prevAllowHighInputBypass), prevCadenceBreakMs);
    }
}

void setOutputWindow(ANativeWindow* nativeWindow, int32_t viewWidth, int32_t viewHeight) {
    // 只依赖 enqueue 侧的 g_enqueueMutex，不再等 g_contextMutex，
    // 避免 dispatch 在 GPU fence 等待期间把 Surface 切换任务卡住。
    std::lock_guard<std::mutex> enqueueLock(g_enqueueMutex);
    const int32_t clampedViewW = viewWidth > 0 ? viewWidth : 0;
    const int32_t clampedViewH = viewHeight > 0 ? viewHeight : 0;
    if (g_outputWindow == nativeWindow) {
        // 同一窗口但 SurfaceView 尺寸可能变化（旋转/折叠/分辨率切换），需要更新显示几何。
        if (g_outputViewWidth != clampedViewW || g_outputViewHeight != clampedViewH) {
            g_outputViewWidth = clampedViewW;
            g_outputViewHeight = clampedViewH;
            g_outputWindowConfiguredW = 0;
            g_outputWindowConfiguredH = 0;
            LOGI("stage3.3c: output view size updated %dx%d window=%p",
                 g_outputViewWidth, g_outputViewHeight, nativeWindow);
        }
        // 调用方通过 ANativeWindow_fromSurface 传入了新引用；同一窗口重复设置时
        // 必须归还这个引用，否则每次 configureOutputSurface 都会永久泄漏一份 Surface。
        if (nativeWindow != nullptr) {
            ANativeWindow_release(nativeWindow);
        }
        return;
    }
    // 异步 consumer 继续运行，只与 enqueue 串行化窗口指针切换，避免每次切换 Surface
    // 都停启 consumer 造成长时间 join。
    stopPresenterThread();
    if (g_outputWindow != nullptr) {
        ANativeWindow_release(g_outputWindow);
    }
    g_outputWindow = nativeWindow;
    g_outputViewWidth = clampedViewW;
    g_outputViewHeight = clampedViewH;
    g_outputWindowConfiguredW = 0;
    g_outputWindowConfiguredH = 0;
    g_outputWindowConfiguredFormat = 0;
    g_outputWindowConfiguredDataspace = 0;
    g_outputWindowHintedFps = 0;
    g_outputWindowHintAttemptedFps = 0;
    g_outputWindowBuffersRequested = false;
    g_presentCount.store(0, std::memory_order_relaxed);

    std::shared_ptr<SurfaceControlHolder> newHolder;
    if (nativeWindow != nullptr && ensureSurfaceControlApiLoaded()) {
        ASurfaceControl* control =
            g_surfaceControlApi.createFromWindow(nativeWindow, "framegen-output");
        if (control != nullptr) {
            newHolder = std::make_shared<SurfaceControlHolder>();
            newHolder->control = control;
            LOGI("stage3.3c: ASurfaceControl direct present enabled (desiredPresentTime)");
        } else {
            LOGW("stage3.3c: ASurfaceControl_createFromWindow failed; fallback window copy");
        }
    }
    g_surfaceControlHolder = std::move(newHolder);
    g_surfaceControlDirectEnabled.store(
        g_surfaceControlHolder != nullptr, std::memory_order_release);
    LOGI("stage3.3c: setOutputWindow window=%p view=%dx%d",
         nativeWindow, g_outputViewWidth, g_outputViewHeight);
    applyOutputWindowHintsLocked(false);
}

// 阶段 3.3a-iii.b.1：用首帧的 externalFormat 创建延后到运行时的 YCbCr conversion +
// sampler + descriptor set layout + compute pipeline。一次性创建后整个 framegen
// 生命周期内复用。必须在 g_contextMutex 持锁下调用。
bool ensureYcbcrPipelineLocked(const VkAndroidHardwareBufferFormatPropertiesANDROID& fp) {
    if (g_context == nullptr || g_vk == nullptr) {
        return false;
    }
    if (g_context->pipeline != VK_NULL_HANDLE) {
        // 已经建过 — 假定后续 decoder AHB 的 externalFormat 不会变。如果变了我们再处理。
        if (g_context->boundExternalFormat != fp.externalFormat) {
            LOGE("stage3.3a-iii.b.1: externalFormat changed 0x%llx -> 0x%llx (not supported yet)",
                 static_cast<unsigned long long>(g_context->boundExternalFormat),
                 static_cast<unsigned long long>(fp.externalFormat));
        }
        return true;
    }
    if (fp.externalFormat == 0) {
        LOGE("stage3.3a-iii.b.1: externalFormat=0 cannot build conversion");
        return false;
    }

    VkDevice device = g_vk->device;

    // 任一创建步骤失败时回滚本函数已创建的 Vulkan 对象，避免下一帧重试时覆盖句柄造成泄漏。
    auto rollbackPipelineCreationLocked = [&]() -> bool {
        auto destroyPipeline = [&](VkPipeline& pipeline) {
            if (pipeline != VK_NULL_HANDLE) {
                vkDestroyPipeline(device, pipeline, nullptr);
                pipeline = VK_NULL_HANDLE;
            }
        };
        auto destroyPipelineLayout = [&](VkPipelineLayout& layout) {
            if (layout != VK_NULL_HANDLE) {
                vkDestroyPipelineLayout(device, layout, nullptr);
                layout = VK_NULL_HANDLE;
            }
        };
        auto destroyDescriptorSetLayout = [&](VkDescriptorSetLayout& layout) {
            if (layout != VK_NULL_HANDLE) {
                vkDestroyDescriptorSetLayout(device, layout, nullptr);
                layout = VK_NULL_HANDLE;
            }
        };
        auto destroySampler = [&](VkSampler& sampler) {
            if (sampler != VK_NULL_HANDLE) {
                vkDestroySampler(device, sampler, nullptr);
                sampler = VK_NULL_HANDLE;
            }
        };
        if (g_context->upscaleDsPool != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device, g_context->upscaleDsPool, nullptr);
            g_context->upscaleDsPool = VK_NULL_HANDLE;
        }
        g_context->upscaleDsSet = VK_NULL_HANDLE;
        g_context->upscaleRcasDsSet = VK_NULL_HANDLE;
        g_context->sgsrDsSet = VK_NULL_HANDLE;
        g_context->copyDsSet = VK_NULL_HANDLE;
        for (int i = 0; i < kFrayxelAsyncSlots; ++i) {
            g_context->realEasuDsSets[i] = VK_NULL_HANDLE;
            g_context->realRcasDsSets[i] = VK_NULL_HANDLE;
            g_context->realSgsrDsSets[i] = VK_NULL_HANDLE;
        }
        for (uint32_t i = 0; i < kRealOutputSlots; ++i) {
            g_context->realOutEasuDsSets[i] = VK_NULL_HANDLE;
            g_context->realOutRcasDsSets[i] = VK_NULL_HANDLE;
            g_context->realOutSgsrDsSets[i] = VK_NULL_HANDLE;
        }
        destroyPipeline(g_context->upscalePipeline);
        destroyPipeline(g_context->upscaleRcasPipeline);
        destroyPipeline(g_context->sgsrPipeline);
        destroyPipeline(g_context->copyPipeline);
        destroyPipelineLayout(g_context->upscalePipelineLayout);
        destroyDescriptorSetLayout(g_context->upscaleDsLayout);
        destroySampler(g_context->rgbaSampler);
        if (g_context->dsPool != VK_NULL_HANDLE) {
            vkDestroyDescriptorPool(device, g_context->dsPool, nullptr);
            g_context->dsPool = VK_NULL_HANDLE;
        }
        for (auto& set : g_context->dsSets) {
            set = VK_NULL_HANDLE;
        }
        destroyPipeline(g_context->pipeline);
        destroyPipeline(g_context->presentPipeline);
        destroyPipelineLayout(g_context->pipelineLayout);
        destroyDescriptorSetLayout(g_context->dsLayout);
        destroySampler(g_context->ycbcrSampler);
        if (g_context->ycbcrConversion != VK_NULL_HANDLE) {
            vkDestroySamplerYcbcrConversion(device, g_context->ycbcrConversion, nullptr);
            g_context->ycbcrConversion = VK_NULL_HANDLE;
        }
        g_context->boundExternalFormat = 0;
        return false;
    };

    // 1. YCbCr conversion（external format 绑定）。
    VkExternalFormatANDROID extFmt{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
        .pNext = nullptr,
        .externalFormat = fp.externalFormat,
    };
    const bool hdrYcbcr = g_context->hdrPassthrough;
    const VkSamplerYcbcrModelConversion ycbcrModel = hdrYcbcr
        ? VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020
        : fp.suggestedYcbcrModel;
    const VkSamplerYcbcrRange ycbcrRange = hdrYcbcr
        ? (g_context->hdrFullRange
            ? VK_SAMPLER_YCBCR_RANGE_ITU_FULL
            : VK_SAMPLER_YCBCR_RANGE_ITU_NARROW)
        : fp.suggestedYcbcrRange;

    VkSamplerYcbcrConversionCreateInfo cvtCi{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
        .pNext = &extFmt,
        .format = VK_FORMAT_UNDEFINED,
        .ycbcrModel = ycbcrModel,
        .ycbcrRange = ycbcrRange,
        .components = fp.samplerYcbcrConversionComponents,
        .xChromaOffset = fp.suggestedXChromaOffset,
        .yChromaOffset = fp.suggestedYChromaOffset,
        .chromaFilter = (fp.formatFeatures &
                         VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT)
                            ? VK_FILTER_LINEAR
                            : VK_FILTER_NEAREST,
        .forceExplicitReconstruction = VK_FALSE,
    };
    if (vkCreateSamplerYcbcrConversion(device, &cvtCi, nullptr, &g_context->ycbcrConversion) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.1: vkCreateSamplerYcbcrConversion failed");
        return rollbackPipelineCreationLocked();
    }

    // 2. sampler 绑 conversion。
    VkSamplerYcbcrConversionInfo cvtInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
        .pNext = nullptr,
        .conversion = g_context->ycbcrConversion,
    };
    VkSamplerCreateInfo samplerCi{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = &cvtInfo,
        .flags = 0,
        .magFilter = cvtCi.chromaFilter,
        .minFilter = cvtCi.chromaFilter,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .mipLodBias = 0.0F,
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1.0F,
        .compareEnable = VK_FALSE,
        .compareOp = VK_COMPARE_OP_NEVER,
        .minLod = 0.0F,
        .maxLod = 0.0F,
        .borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    };
    if (vkCreateSampler(device, &samplerCi, nullptr, &g_context->ycbcrSampler) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.1: vkCreateSampler failed");
        return rollbackPipelineCreationLocked();
    }

    // 3. descriptor set layout：binding 0 = combined image sampler with immutable ycbcr sampler，
    // binding 1 = storage image (R8G8B8A8_UNORM)。
    VkSampler immutable = g_context->ycbcrSampler;
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[0].pImmutableSamplers = &immutable;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].pImmutableSamplers = nullptr;
    VkDescriptorSetLayoutCreateInfo dslCi{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(device, &dslCi, nullptr, &g_context->dsLayout) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.1: vkCreateDescriptorSetLayout failed");
        return rollbackPipelineCreationLocked();
    }

    // 4. pipeline layout（无 push constants，待 iii.b.2 再加）。
    VkPushConstantRange pcRange{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(YuvToRgbaPushConstants),
    };

    VkPipelineLayoutCreateInfo plCi{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = &g_context->dsLayout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcRange,
    };
    if (vkCreatePipelineLayout(device, &plCi, nullptr, &g_context->pipelineLayout) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.1: vkCreatePipelineLayout failed");
        return rollbackPipelineCreationLocked();
    }

    // 5. compute pipeline。spec const 0 = IS_HDR：HDR 串流时开启 PQ→sRGB tonemap。
    const int32_t isHdrSpec = g_hdrEnabled.load(std::memory_order_acquire) ? 1 : 0;
    VkSpecializationMapEntry specEntry{
        .constantID = 0,
        .offset = 0,
        .size = sizeof(int32_t),
    };
    VkSpecializationInfo specInfo{
        .mapEntryCount = 1,
        .pMapEntries = &specEntry,
        .dataSize = sizeof(int32_t),
        .pData = &isHdrSpec,
    };
    VkComputePipelineCreateInfo pipeCi{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = g_context->shaderModule,
            .pName = "main",
            .pSpecializationInfo = &specInfo,
        },
        .layout = g_context->pipelineLayout,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = -1,
    };
    if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeCi, nullptr, &g_context->pipeline) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.1: vkCreateComputePipelines failed");
        return rollbackPipelineCreationLocked();
    }
    if (g_context->presentShaderModule != VK_NULL_HANDLE) {
        pipeCi.stage.module = g_context->presentShaderModule;
        if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeCi, nullptr,
                                     &g_context->presentPipeline) != VK_SUCCESS) {
            LOGE("stage3.3a-iii.b.1: vkCreateComputePipelines present failed");
            return rollbackPipelineCreationLocked();
        }
    }
    LOGI("stage3.3a-iii.b.1: pipeline ready IS_HDR=%d presentPipeline=%d presentVkFmt=%d",
         isHdrSpec,
         static_cast<int>(g_context->presentPipeline != VK_NULL_HANDLE),
         static_cast<int>(g_context->presentVkFormat));

    // 6. descriptor pool + ping-pong 集合，并预绑 binding 1 = input{0..2}View / realOutput{0..2}View（GENERAL）。
    // LSFG：3 个 set（input0/input1/realOutput）；Frayxel 同步：2 个 set（input0/realOutput）；
    // Frayxel 异步三槽：6 个 set（input0/1/2 + realOutput0/1/2）。
    // binding 0 (combined sampler with immutable ycbcr sampler) 每帧 dispatch 时再覆盖。
    const bool needInput1 = g_context->input1View != VK_NULL_HANDLE;
    const bool asyncFx = g_context->fxAsyncEnabled &&
        g_context->realOutput1View != VK_NULL_HANDLE &&
        g_context->realOutput2View != VK_NULL_HANDLE &&
        g_context->input2View != VK_NULL_HANDLE;
    // 异步 Frayxel 固定一次分配 9 个 set（3 个 input + 6 个 realOutput）。
    // 运行期真实帧池动态扩容到 slot 3/4/5 时直接复用对应 set 并更新 binding1，无需重建管线。
    const uint32_t dsCount = asyncFx ? 9U : (needInput1 ? 3U : 2U);
    VkDescriptorPoolSize poolSizes[2]{
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, dsCount },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, dsCount },
    };
    VkDescriptorPoolCreateInfo dpCi{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .maxSets = dsCount,
        .poolSizeCount = 2,
        .pPoolSizes = poolSizes,
    };
    if (vkCreateDescriptorPool(device, &dpCi, nullptr, &g_context->dsPool) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.1: vkCreateDescriptorPool failed");
        return rollbackPipelineCreationLocked();
    }

    VkDescriptorSetLayout setLayouts[9]{
        g_context->dsLayout, g_context->dsLayout, g_context->dsLayout,
        g_context->dsLayout, g_context->dsLayout, g_context->dsLayout,
        g_context->dsLayout, g_context->dsLayout, g_context->dsLayout,
    };
    VkDescriptorSet allocatedSets[9]{};
    VkDescriptorSetAllocateInfo dsAi{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = nullptr,
        .descriptorPool = g_context->dsPool,
        .descriptorSetCount = dsCount,
        .pSetLayouts = setLayouts,
    };
    if (vkAllocateDescriptorSets(device, &dsAi, allocatedSets) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.1: vkAllocateDescriptorSets failed");
        return rollbackPipelineCreationLocked();
    }
    for (auto& set : g_context->dsSets) {
        set = VK_NULL_HANDLE;
    }
    if (asyncFx) {
        for (int i = 0; i < 9; ++i) {
            g_context->dsSets[i] = allocatedSets[i];
        }
    } else if (needInput1) {
        g_context->dsSets[0] = allocatedSets[0];
        g_context->dsSets[1] = allocatedSets[1];
        g_context->dsSets[2] = allocatedSets[2];
    } else {
        g_context->dsSets[0] = allocatedSets[0];
        g_context->dsSets[2] = allocatedSets[1];
    }

    const VkImageView realYuvDstView0 = g_context->realUpscaleEnabled
        ? g_context->realSourceViews[0]
        : g_context->realOutputView;
    const VkImageView realYuvDstView1 = g_context->realUpscaleEnabled
        ? g_context->realSourceViews[1]
        : g_context->realOutput1View;
    const VkImageView realYuvDstView2 = g_context->realUpscaleEnabled
        ? g_context->realSourceViews[2]
        : g_context->realOutput2View;
    VkDescriptorImageInfo dstInfos[9]{
        { VK_NULL_HANDLE, g_context->input0View, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, g_context->input1View, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, realYuvDstView0, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, realYuvDstView1, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, g_context->input2View, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, realYuvDstView2, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, g_context->realOutput3View, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, g_context->realOutput4View, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, g_context->realOutput5View, VK_IMAGE_LAYOUT_GENERAL },
    };
    VkWriteDescriptorSet preWrites[9]{};
    uint32_t preWriteCount = 0;
    for (int i = 0; i < 9; ++i) {
        if (g_context->dsSets[i] == VK_NULL_HANDLE || dstInfos[i].imageView == VK_NULL_HANDLE) continue;
        preWrites[preWriteCount].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        preWrites[preWriteCount].dstSet = g_context->dsSets[i];
        preWrites[preWriteCount].dstBinding = 1;
        preWrites[preWriteCount].descriptorCount = 1;
        preWrites[preWriteCount].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        preWrites[preWriteCount].pImageInfo = &dstInfos[i];
        ++preWriteCount;
    }
    vkUpdateDescriptorSets(device, preWriteCount, preWrites, 0, nullptr);

    VkSamplerCreateInfo rgbaSamplerCi{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .mipLodBias = 0.0F,
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1.0F,
        .compareEnable = VK_FALSE,
        .compareOp = VK_COMPARE_OP_NEVER,
        .minLod = 0.0F,
        .maxLod = 0.0F,
        .borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    };
    if (vkCreateSampler(device, &rgbaSamplerCi, nullptr, &g_context->rgbaSampler) != VK_SUCCESS) {
        LOGE("stage3.3u: vkCreateSampler failed");
        return rollbackPipelineCreationLocked();
    }

    VkDescriptorSetLayoutBinding upscaleBindings[2]{};
    upscaleBindings[0].binding = 0;
    upscaleBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    upscaleBindings[0].descriptorCount = 1;
    upscaleBindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    upscaleBindings[1].binding = 1;
    upscaleBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    upscaleBindings[1].descriptorCount = 1;
    upscaleBindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo upscaleDslCi{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .bindingCount = 2,
        .pBindings = upscaleBindings,
    };
    if (vkCreateDescriptorSetLayout(device, &upscaleDslCi, nullptr, &g_context->upscaleDsLayout) != VK_SUCCESS) {
        LOGE("stage3.3u: vkCreateDescriptorSetLayout failed");
        return rollbackPipelineCreationLocked();
    }

    VkPipelineLayoutCreateInfo upscalePlCi{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = &g_context->upscaleDsLayout,
        .pushConstantRangeCount = 0,
        .pPushConstantRanges = nullptr,
    };
    VkPushConstantRange fsrPushRange = FsrUpscaler::pushConstantRange();
    upscalePlCi.pushConstantRangeCount = 1;
    upscalePlCi.pPushConstantRanges = &fsrPushRange;
    if (vkCreatePipelineLayout(device, &upscalePlCi, nullptr, &g_context->upscalePipelineLayout) != VK_SUCCESS) {
        LOGE("stage3.3u: vkCreatePipelineLayout failed");
        return rollbackPipelineCreationLocked();
    }

    auto createUpscalePipeline = [&](VkShaderModule module, VkPipeline* pipeline, const char* tag) -> bool {
        VkComputePipelineCreateInfo pipeCi{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = module,
                .pName = "main",
                .pSpecializationInfo = nullptr,
            },
            .layout = g_context->upscalePipelineLayout,
            .basePipelineHandle = VK_NULL_HANDLE,
            .basePipelineIndex = -1,
        };
        if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeCi, nullptr, pipeline) != VK_SUCCESS) {
            LOGE("stage3.3u: vkCreateComputePipelines(%s) failed", tag);
            return false;
        }
        return true;
    };
    const bool useSgsrUpscale =
        g_upscaler.load(std::memory_order_acquire) == kUpscalerSgsr;
    if (useSgsrUpscale) {
        if (!createUpscalePipeline(g_context->sgsrShaderModule,
                                   &g_context->sgsrPipeline,
                                   "sgsr-upscale")) {
            return rollbackPipelineCreationLocked();
        }
    } else if (!createUpscalePipeline(g_context->upscaleShaderModule,
                                      &g_context->upscalePipeline,
                                      "fsr-easu") ||
               !createUpscalePipeline(g_context->upscaleRcasShaderModule,
                                      &g_context->upscaleRcasPipeline,
                                      "fsr-rcas")) {
        return rollbackPipelineCreationLocked();
    }
    if (g_context->copyShaderModule != VK_NULL_HANDLE) {
        if (!createUpscalePipeline(g_context->copyShaderModule,
                                   &g_context->copyPipeline,
                                   "copy-1to1")) {
            return rollbackPipelineCreationLocked();
        }
    }

    const uint32_t upscaleSetCount = useSgsrUpscale ? 1U : 2U;
    const bool useCopyPipeline = g_context->copyPipeline != VK_NULL_HANDLE;
    const uint32_t realUpscaleSlotCount =
        g_context->realUpscaleEnabled ? (asyncFx ? static_cast<uint32_t>(kFrayxelAsyncSlots) : 1U) : 0U;
    const uint32_t realOutUpscaleSlotCount =
        (g_context->realUpscaleEnabled && asyncFx)
            ? std::min<uint32_t>(g_context->realOutputSlotCount, kRealOutputSlots)
            : 0U;
    const uint32_t perRealOutSetCount = useSgsrUpscale ? 1U : 2U;
    const uint32_t realUpscaleSetCount =
        realUpscaleSlotCount * perRealOutSetCount +
        realOutUpscaleSlotCount * perRealOutSetCount;
    const uint32_t totalUpscaleSetCount =
        upscaleSetCount + (useCopyPipeline ? 1U : 0U) + realUpscaleSetCount;
    VkDescriptorPoolSize upscalePoolSizes[2]{
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, totalUpscaleSetCount },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, totalUpscaleSetCount },
    };
    VkDescriptorPoolCreateInfo upscaleDpCi{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .maxSets = totalUpscaleSetCount,
        .poolSizeCount = 2,
        .pPoolSizes = upscalePoolSizes,
    };
    if (vkCreateDescriptorPool(device, &upscaleDpCi, nullptr, &g_context->upscaleDsPool) != VK_SUCCESS) {
        LOGE("stage3.3u: vkCreateDescriptorPool failed");
        return rollbackPipelineCreationLocked();
    }
    VkDescriptorSetLayout upscaleSetLayouts[24]{};
    for (uint32_t i = 0; i < totalUpscaleSetCount; ++i) {
        upscaleSetLayouts[i] = g_context->upscaleDsLayout;
    }
    VkDescriptorSet upscaleSets[24]{};
    VkDescriptorSetAllocateInfo upscaleDsAi{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = nullptr,
        .descriptorPool = g_context->upscaleDsPool,
        .descriptorSetCount = totalUpscaleSetCount,
        .pSetLayouts = upscaleSetLayouts,
    };
    if (vkAllocateDescriptorSets(device, &upscaleDsAi, upscaleSets) != VK_SUCCESS) {
        LOGE("stage3.3u: vkAllocateDescriptorSets failed");
        return rollbackPipelineCreationLocked();
    }
    if (useSgsrUpscale) {
        g_context->sgsrDsSet = upscaleSets[0];
    } else {
        g_context->upscaleDsSet = upscaleSets[0];
        g_context->upscaleRcasDsSet = upscaleSets[1];
    }
    const uint32_t realSetBase = upscaleSetCount + (useCopyPipeline ? 1U : 0U);
    if (useCopyPipeline) {
        g_context->copyDsSet = upscaleSets[upscaleSetCount];
    }
    for (uint32_t s = 0; s < realUpscaleSlotCount; ++s) {
        if (useSgsrUpscale) {
            g_context->realSgsrDsSets[s] = upscaleSets[realSetBase + s];
        } else {
            g_context->realEasuDsSets[s] = upscaleSets[realSetBase + (s * 2U)];
            g_context->realRcasDsSets[s] = upscaleSets[realSetBase + (s * 2U) + 1U];
        }
    }
    const uint32_t realOutBaseOffset =
        realSetBase + realUpscaleSlotCount * perRealOutSetCount;
    for (uint32_t s = 0; s < realOutUpscaleSlotCount; ++s) {
        if (useSgsrUpscale) {
            g_context->realOutSgsrDsSets[s] = upscaleSets[realOutBaseOffset + s];
        } else {
            g_context->realOutEasuDsSets[s] = upscaleSets[realOutBaseOffset + (s * 2U)];
            g_context->realOutRcasDsSets[s] = upscaleSets[realOutBaseOffset + (s * 2U) + 1U];
        }
    }

    VkDescriptorImageInfo upscaleInfos[4]{
        { g_context->rgbaSampler, g_context->lsfgOutputView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { VK_NULL_HANDLE, g_context->fsrIntermediateView, VK_IMAGE_LAYOUT_GENERAL },
        { g_context->rgbaSampler, g_context->fsrIntermediateView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        { VK_NULL_HANDLE, interpOutputViewFor(*g_context, 0), VK_IMAGE_LAYOUT_GENERAL },
    };
    VkWriteDescriptorSet upscaleWrites[5]{};
    uint32_t upscaleWriteCount = 0;
    if (useSgsrUpscale) {
        // SGSR 单趟直出：binding 0 = 源图（运行时按中间帧重写），binding 1 = interpOutput。
        if (g_context->lsfgOutputView != VK_NULL_HANDLE) {
            VkWriteDescriptorSet& srcWrite = upscaleWrites[upscaleWriteCount++];
            srcWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            srcWrite.dstSet = upscaleSets[0];
            srcWrite.dstBinding = 0;
            srcWrite.descriptorCount = 1;
            srcWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            srcWrite.pImageInfo = &upscaleInfos[0];
        }
        VkWriteDescriptorSet& dstWrite = upscaleWrites[upscaleWriteCount++];
        dstWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        dstWrite.dstSet = upscaleSets[0];
        dstWrite.dstBinding = 1;
        dstWrite.descriptorCount = 1;
        dstWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        dstWrite.pImageInfo = &upscaleInfos[3];
    } else {
        for (uint32_t i = 0; i < 2; ++i) {
            // Frayxel 引擎不 import lsfgOutputView；EASU 源图由 upscaleImageFromLocked 首次派发前写入。
            if (i != 0 || g_context->lsfgOutputView != VK_NULL_HANDLE) {
                VkWriteDescriptorSet& srcWrite = upscaleWrites[upscaleWriteCount++];
                srcWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                srcWrite.dstSet = upscaleSets[i];
                srcWrite.dstBinding = 0;
                srcWrite.descriptorCount = 1;
                srcWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                srcWrite.pImageInfo = &upscaleInfos[i * 2];
            }
            VkWriteDescriptorSet& dstWrite = upscaleWrites[upscaleWriteCount++];
            dstWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            dstWrite.dstSet = upscaleSets[i];
            dstWrite.dstBinding = 1;
            dstWrite.descriptorCount = 1;
            dstWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            dstWrite.pImageInfo = &upscaleInfos[(i * 2) + 1];
        }
    }
    if (g_context->copyDsSet != VK_NULL_HANDLE) {
        VkWriteDescriptorSet& dstWrite = upscaleWrites[upscaleWriteCount++];
        dstWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        dstWrite.dstSet = g_context->copyDsSet;
        dstWrite.dstBinding = 1;
        dstWrite.descriptorCount = 1;
        dstWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        dstWrite.pImageInfo = &upscaleInfos[3];
    }
    vkUpdateDescriptorSets(device, upscaleWriteCount, upscaleWrites, 0, nullptr);

    if (realUpscaleSetCount > 0U) {
        VkDescriptorImageInfo realSrcInfos[4]{};
        VkDescriptorImageInfo realDstInfos[4]{};
        for (uint32_t s = 0; s < realUpscaleSlotCount; ++s) {
            realSrcInfos[s] = {
                g_context->rgbaSampler,
                g_context->realSourceViews[s],
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            };
            realDstInfos[s] = {
                VK_NULL_HANDLE,
                realOutputViewFor(*g_context, s),
                VK_IMAGE_LAYOUT_GENERAL,
            };
        }
        VkDescriptorImageInfo fsrMidDst{
            VK_NULL_HANDLE, g_context->fsrIntermediateView, VK_IMAGE_LAYOUT_GENERAL,
        };
        VkDescriptorImageInfo fsrMidSrc{
            g_context->rgbaSampler,
            g_context->fsrIntermediateView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        VkWriteDescriptorSet realWrites[16]{};
        uint32_t realWriteCount = 0;
        auto pushRealWrite = [&](VkDescriptorSet set,
                                 uint32_t binding,
                                 VkDescriptorType type,
                                 const VkDescriptorImageInfo* info) {
            VkWriteDescriptorSet& w = realWrites[realWriteCount++];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = type;
            w.pImageInfo = info;
        };
        for (uint32_t s = 0; s < realUpscaleSlotCount; ++s) {
            if (useSgsrUpscale) {
                pushRealWrite(g_context->realSgsrDsSets[s], 0,
                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &realSrcInfos[s]);
                pushRealWrite(g_context->realSgsrDsSets[s], 1,
                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &realDstInfos[s]);
            } else {
                pushRealWrite(g_context->realEasuDsSets[s], 0,
                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &realSrcInfos[s]);
                pushRealWrite(g_context->realEasuDsSets[s], 1,
                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &fsrMidDst);
                pushRealWrite(g_context->realRcasDsSets[s], 0,
                              VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &fsrMidSrc);
                pushRealWrite(g_context->realRcasDsSets[s], 1,
                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &realDstInfos[s]);
            }
        }
        vkUpdateDescriptorSets(device, realWriteCount, realWrites, 0, nullptr);

        if (realOutUpscaleSlotCount > 0U) {
            VkDescriptorImageInfo outSrcInfos[kRealOutputSlots]{};
            VkDescriptorImageInfo outDstInfos[kRealOutputSlots]{};
            VkWriteDescriptorSet outWrites[kRealOutputSlots * 4]{};
            uint32_t outWriteCount = 0;
            auto pushOutWrite = [&](VkDescriptorSet set,
                                    uint32_t binding,
                                    VkDescriptorType type,
                                    const VkDescriptorImageInfo* info) {
                VkWriteDescriptorSet& w = outWrites[outWriteCount++];
                w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w.dstSet = set;
                w.dstBinding = binding;
                w.descriptorCount = 1;
                w.descriptorType = type;
                w.pImageInfo = info;
            };
            for (uint32_t s = 0; s < realOutUpscaleSlotCount; ++s) {
                // binding0 源图在每次真实帧上采样前按实际输入 slot 动态改写（消费者串行）。
                outSrcInfos[s] = {
                    g_context->rgbaSampler,
                    g_context->realSourceViews[0],
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                };
                outDstInfos[s] = {
                    VK_NULL_HANDLE,
                    realOutputViewFor(*g_context, s),
                    VK_IMAGE_LAYOUT_GENERAL,
                };
                if (useSgsrUpscale) {
                    pushOutWrite(g_context->realOutSgsrDsSets[s], 0,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &outSrcInfos[s]);
                    pushOutWrite(g_context->realOutSgsrDsSets[s], 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outDstInfos[s]);
                } else {
                    pushOutWrite(g_context->realOutEasuDsSets[s], 0,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &outSrcInfos[s]);
                    pushOutWrite(g_context->realOutEasuDsSets[s], 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &fsrMidDst);
                    pushOutWrite(g_context->realOutRcasDsSets[s], 0,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &fsrMidSrc);
                    pushOutWrite(g_context->realOutRcasDsSets[s], 1,
                                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &outDstInfos[s]);
                }
            }
            vkUpdateDescriptorSets(device, outWriteCount, outWrites, 0, nullptr);
        }
    }

    g_context->boundExternalFormat = fp.externalFormat;
    LOGI("stage3.3a-iii.b.1: ycbcr conversion + sampler + pipeline ready "
         "externalFormat=0x%llx model=%u range=%u suggestedModel=%u suggestedRange=%u "
         "hdrMode=%d fullRange=%d chromaFilter=%d",
         static_cast<unsigned long long>(fp.externalFormat),
         static_cast<unsigned>(ycbcrModel),
         static_cast<unsigned>(ycbcrRange),
         static_cast<unsigned>(fp.suggestedYcbcrModel),
         static_cast<unsigned>(fp.suggestedYcbcrRange),
         g_context->hdrMode,
         static_cast<int>(g_context->hdrFullRange),
         static_cast<int>(cvtCi.chromaFilter));
    LOGI("stage3.3u: rgba upscale pipeline ready src=%ux%u mid=%ux%u dst=%ux%u filter=fsr1-easu+rcas sharp=%.2f sgsr=%d copy=%d selected=%s",
         g_context->width, g_context->height,
         g_context->presentWidth, g_context->presentHeight,
         g_context->presentWidth, g_context->presentHeight,
         static_cast<double>(FsrUpscaler::kDefaultRcasSharpnessStops),
         static_cast<int>(g_context->sgsrPipeline != VK_NULL_HANDLE),
         static_cast<int>(g_context->copyPipeline != VK_NULL_HANDLE),
         g_context->copyPipeline != VK_NULL_HANDLE
             ? "copy"
             : (g_upscaler.load(std::memory_order_acquire) == kUpscalerSgsr ? "sgsr" : "fsr1"));
    return true;
}

bool enqueueAhbToPresenterLocked(AHardwareBuffer* srcAhb,
                                 const char* tag,
                                 uint64_t sourceFrame,
                                 uint32_t sourceOrder,
                                 std::chrono::steady_clock::time_point dueAt = {},
                                 int64_t contentTimestampNs = 0,
                                 int64_t desiredPresentNs = 0,
                                 bool holdLeaseUntilComplete = false) {
    std::lock_guard<std::mutex> enqueueLock(g_enqueueMutex);
    if (g_outputWindow == nullptr || srcAhb == nullptr) {
        return false;
    }
    applyOutputWindowHintsLocked(false);

    const auto totalStart = std::chrono::steady_clock::now();
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(srcAhb, &desc);
    const int32_t srcW = static_cast<int32_t>(desc.width);
    const int32_t srcH = static_cast<int32_t>(desc.height);
    const int32_t srcStridePx = static_cast<int32_t>(desc.stride);
    if (srcW <= 0 || srcH <= 0) {
        return false;
    }

    // ASurfaceControl setGeometry 的 destination 使用父窗口（StreamView）坐标空间：
    // 必须铺满 SurfaceView 的实际视图尺寸，而不是流分辨率；否则屏幕比流宽时右侧留黑边。
    // 未传入视图尺寸时退回源尺寸保持兼容。
    const int32_t displayW = g_outputViewWidth > 0 ? g_outputViewWidth : srcW;
    const int32_t displayH = g_outputViewHeight > 0 ? g_outputViewHeight : srcH;
    const uint32_t bytesPerPixel = g_context != nullptr ? g_context->bytesPerPixel : 4U;
    const int32_t windowFormat = g_context != nullptr ? g_context->windowFormat : WINDOW_FORMAT_RGBA_8888;
    const int32_t windowDataspace =
        g_context != nullptr ? g_context->windowDataspace : kDataspaceSrgbFull;

    if (g_outputWindowConfiguredW != displayW ||
        g_outputWindowConfiguredH != displayH ||
        g_outputWindowConfiguredFormat != windowFormat ||
        g_outputWindowConfiguredDataspace != windowDataspace) {
        const int32_t rc = ANativeWindow_setBuffersGeometry(
            g_outputWindow, displayW, displayH, windowFormat);
        if (rc != 0) {
            LOGE("stage3.3c: ANativeWindow_setBuffersGeometry rc=%d w=%d h=%d fmt=%d",
                 rc, displayW, displayH, windowFormat);
            return false;
        }
        ANativeWindow_setBuffersDataSpace(g_outputWindow, windowDataspace);
        g_outputWindowConfiguredW = displayW;
        g_outputWindowConfiguredH = displayH;
        g_outputWindowConfiguredFormat = windowFormat;
        g_outputWindowConfiguredDataspace = windowDataspace;
        g_outputWindowBuffersRequested = false;
        // 窗口几何刚变化时允许同一 fps 的 frame-rate hint 重试一次。
        g_outputWindowHintAttemptedFps = 0;
        applyOutputWindowHintsLocked(true);
        LOGI("stage3.3c: configured async output window %dx%d fmt=%d dataspace=%d bpp=%u (src=%dx%d stride=%d px view=%dx%d)",
             displayW, displayH, windowFormat, windowDataspace, bytesPerPixel,
             srcW, srcH, srcStridePx, g_outputViewWidth, g_outputViewHeight);
    }

    // AHB 直通：不在入队线程做 CPU 拷贝，仅传递 AHB 引用和读取租约，
    // 由 Presenter 线程直接读取 AHB 写入窗口缓冲（整个显示链路只保留一次 CPU 拷贝）。
    PresentFrame frame{};
    frame.width = srcW;
    frame.height = srcH;
    frame.stride = srcStridePx;
    frame.displayWidth = displayW;
    frame.displayHeight = displayH;
    frame.bytesPerPixel = bytesPerPixel;
    frame.dataspace = windowDataspace;
    frame.desiredPresentNs = desiredPresentNs;
    frame.surfaceControl = g_surfaceControlHolder;
    frame.holdLeaseUntilComplete = holdLeaseUntilComplete;
    try {
        frame.tag = tag != nullptr ? tag : "";
        AHardwareBuffer_acquire(srcAhb);
        frame.ahb.reset(srcAhb);
        auto lease = std::make_shared<PresentReadLease>();
        bool hadReservation = false;
        {
            std::lock_guard<std::mutex> leaseLock(g_presentLeaseMutex);
            g_presentLeases[srcAhb] = lease;
            hadReservation = g_interpWriting.erase(srcAhb) > 0;
        }
        if (hadReservation) {
            g_interpPoolCv.notify_all();
        }
        frame.lease = std::move(lease);
    } catch (const std::exception& e) {
        releasePresentFrame(frame);
        LOGE("stage3.3c: presenter frame setup failed tag=%s err=%s", tag, e.what());
        return false;
    }

    uint64_t enqueued = 0;
    size_t queueDepth = 0;
    try {
        ANativeWindow_acquire(g_outputWindow);
        frame.window = g_outputWindow;
        frame.sourceFrame = sourceFrame;
        frame.sourceOrder = sourceOrder;
        frame.dueAt = dueAt;
        frame.contentTimestampNs = contentTimestampNs;
        ensurePresenterThreadLocked();
        std::lock_guard<std::mutex> lock(g_presentMutex);
        if (frame.desiredPresentNs > 0) {
            // 同一刷新槽位只保留最新图像：丢弃队列里同槽位的旧帧。
            for (auto it = g_presentQueue.begin(); it != g_presentQueue.end();) {
                if (it->desiredPresentNs == frame.desiredPresentNs) {
                    const uint64_t oldFrame = it->sourceFrame;
                    const std::string oldTag = it->tag;
                    releasePresentFrame(*it);
                    it = g_presentQueue.erase(it);
                    g_presentDropped += 1;
                    g_statsPresenterDrops.fetch_add(1, std::memory_order_relaxed);
                    if (g_presentDropped == 1 || (g_presentDropped % 120) == 0) {
                        LOGW("stage3.3d: same-slot queue drop old slot=%lld oldSrc=%llu "
                             "newSrc=%llu oldTag=%s newTag=%s",
                             static_cast<long long>(frame.desiredPresentNs),
                             static_cast<unsigned long long>(oldFrame),
                             static_cast<unsigned long long>(sourceFrame),
                             oldTag.c_str(),
                             tag != nullptr ? tag : "");
                    }
                } else {
                    ++it;
                }
            }
        }
        const size_t maxPresentQueue = static_cast<size_t>(
            std::clamp(g_presentQueueMax.load(std::memory_order_acquire), 1, 12));
        if (g_presentQueue.size() >= maxPresentQueue) {
            PresentFrame dropped = std::move(g_presentQueue.front());
            g_presentQueue.pop_front();
            releasePresentFrame(dropped);
            g_presentDropped += 1;
            g_statsPresenterDrops.fetch_add(1, std::memory_order_relaxed);
            if (g_presentDropped == 1 || (g_presentDropped % 120) == 0) {
                LOGW("stage3.3c: presenter queue drop count=%llu depth=%zu",
                     static_cast<unsigned long long>(g_presentDropped),
                     g_presentQueue.size());
            }
        }
        g_presentQueue.emplace_back(std::move(frame));
        g_presentEnqueued += 1;
        enqueued = g_presentEnqueued;
        queueDepth = g_presentQueue.size();
        g_statsQueueDepth.store(static_cast<int32_t>(queueDepth), std::memory_order_release);
    } catch (const std::exception& e) {
        releasePresentFrame(frame);
        LOGE("stage3.3c: presenter enqueue failed tag=%s err=%s", tag, e.what());
        return false;
    }
    g_presentCv.notify_one();

    const int64_t totalMs = elapsedMs(totalStart, std::chrono::steady_clock::now());
    const bool logSample = (enqueued == 1 || (enqueued % 120) == 0);
    if (logSample || (totalMs >= 4 && shouldLogSlowEvent())) {
        LOGI("stage3.3c: enqueue timing tag=%s count=%llu src=%llu/%u total=%lldms "
             "depth=%zu src=%dx%d/stride=%d display=%dx%d",
             tag,
             static_cast<unsigned long long>(enqueued),
             static_cast<unsigned long long>(sourceFrame),
             sourceOrder,
             static_cast<long long>(totalMs),
             queueDepth,
             srcW, srcH, srcStridePx,
             displayW, displayH);
    }
    return true;
}

bool ensureDispatchObjectsLocked() {
    if (g_context == nullptr || g_vk == nullptr || g_vk->device == VK_NULL_HANDLE) {
        return false;
    }
    VkDevice device = g_vk->device;
    if (g_context->ownerCmdPool == VK_NULL_HANDLE) {
        g_context->ownerCmdPool = g_vk->cmdPool;
    }

    if (g_context->dispatchCmd == VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo cmdAi{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .pNext = nullptr,
            .commandPool = g_vk->cmdPool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (vkAllocateCommandBuffers(device, &cmdAi, &g_context->dispatchCmd) != VK_SUCCESS) {
            LOGE("stage3.3a-iii.b.2: vkAllocateCommandBuffers failed");
            return false;
        }
    }

    if (g_context->dispatchFence == VK_NULL_HANDLE) {
        VkFenceCreateInfo fci{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        };
        if (vkCreateFence(device, &fci, nullptr, &g_context->dispatchFence) != VK_SUCCESS) {
            LOGE("stage3.3a-iii.b.2: vkCreateFence failed");
            return false;
        }
    }
    return true;
}

// 阶段 3.3a-iii.b.2：对当前 decoder VkImage + view 提交一次 YUV→RGBA compute dispatch，
// 写到 ping-pong input{0,1}Image。调用方必须持 g_contextMutex，且 g_vk / g_context / pipeline 必备。
// decoder image 假设 AHB queue family 为 FOREIGN_EXT；本函数做 acquire barrier 接管。
// 返回 false 表示本帧 dispatch 失败（不影响后续）。
bool ensureUpscaleObjectsLocked() {
    if (g_context == nullptr || g_vk == nullptr || g_vk->device == VK_NULL_HANDLE) {
        return false;
    }
    VkDevice device = g_vk->device;
    if (g_context->ownerCmdPool == VK_NULL_HANDLE) {
        g_context->ownerCmdPool = g_vk->cmdPool;
    }

    if (g_context->upscaleCmd == VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo cmdAi{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .pNext = nullptr,
            .commandPool = g_vk->cmdPool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (vkAllocateCommandBuffers(device, &cmdAi, &g_context->upscaleCmd) != VK_SUCCESS) {
            LOGE("stage3.3u: vkAllocateCommandBuffers failed");
            return false;
        }
    }

    if (g_context->upscaleFence == VK_NULL_HANDLE) {
        VkFenceCreateInfo fci{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        };
        if (vkCreateFence(device, &fci, nullptr, &g_context->upscaleFence) != VK_SUCCESS) {
            LOGE("stage3.3u: vkCreateFence failed");
            return false;
        }
    }
    return true;
}

struct UpscaleDescriptorSets {
    VkDescriptorSet easu{VK_NULL_HANDLE};
    VkDescriptorSet rcas{VK_NULL_HANDLE};
    VkDescriptorSet sgsr{VK_NULL_HANDLE};
    VkDescriptorSet copy{VK_NULL_HANDLE};
};

bool recordUpscaleImageLocked(VkCommandBuffer cmd,
                              VkImage srcImage,
                              VkImageView srcView,
                              VkImage dstImage,
                              uint32_t srcWidth,
                              uint32_t srcHeight,
                              uint32_t dstWidth,
                              uint32_t dstHeight,
                              bool externalSource,
                              const UpscaleDescriptorSets& sets,
                              bool updateSourceBinding,
                              VkImageView dstView = VK_NULL_HANDLE) {
    if (g_context == nullptr || g_vk == nullptr || cmd == VK_NULL_HANDLE ||
        srcImage == VK_NULL_HANDLE || srcView == VK_NULL_HANDLE ||
        dstImage == VK_NULL_HANDLE) {
        return false;
    }
    const bool useSgsr = g_upscaler.load(std::memory_order_acquire) == kUpscalerSgsr;
    const bool useCopy =
        sets.copy != VK_NULL_HANDLE &&
        g_context->copyPipeline != VK_NULL_HANDLE &&
        g_context->vkFormat == g_context->presentVkFormat &&
        srcWidth == dstWidth &&
        srcHeight == dstHeight;
    const bool upscaleObjectsReady = useSgsr
        ? (g_context->sgsrPipeline != VK_NULL_HANDLE && sets.sgsr != VK_NULL_HANDLE)
        : (g_context->upscalePipeline != VK_NULL_HANDLE &&
           g_context->upscaleRcasPipeline != VK_NULL_HANDLE &&
           sets.easu != VK_NULL_HANDLE &&
           sets.rcas != VK_NULL_HANDLE);
    if (!upscaleObjectsReady) {
        return false;
    }

    VkDevice device = g_vk->device;
    if (updateSourceBinding) {
        VkDescriptorImageInfo srcInfo{
            .sampler = g_context->rgbaSampler,
            .imageView = srcView,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        VkWriteDescriptorSet srcWrite{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = useCopy
                ? sets.copy
                : (useSgsr ? sets.sgsr : sets.easu),
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &srcInfo,
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        };
        vkUpdateDescriptorSets(device, 1, &srcWrite, 0, nullptr);
    }
    if (dstView != VK_NULL_HANDLE) {
        VkDescriptorImageInfo dstInfo{
            VK_NULL_HANDLE,
            dstView,
            VK_IMAGE_LAYOUT_GENERAL,
        };
        VkWriteDescriptorSet dstWrite{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = useCopy ? sets.copy : (useSgsr ? sets.sgsr : sets.rcas),
            .dstBinding = 1,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = &dstInfo,
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        };
        vkUpdateDescriptorSets(device, 1, &dstWrite, 0, nullptr);
    }

    VkImageMemoryBarrier barriers[3]{};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = externalSource ? 0 : VK_ACCESS_SHADER_WRITE_BIT;
    barriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barriers[0].srcQueueFamilyIndex =
        externalSource ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED;
    barriers[0].dstQueueFamilyIndex =
        externalSource ? g_vk->queueFamilyIndex : VK_QUEUE_FAMILY_IGNORED;
    barriers[0].image = srcImage;
    barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    uint32_t barrierCount = 1;
    auto appendWriteBarrier = [&](VkImage image) {
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    if (!useCopy && !useSgsr) {
        // FSR1 两趟：EASU 写 fsrIntermediate，RCAS 写目标图。
        appendWriteBarrier(g_context->fsrIntermediateImage);
    }
    appendWriteBarrier(dstImage);

    vkCmdPipelineBarrier(cmd,
                         externalSource ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                        : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         barrierCount, barriers);

    const uint32_t gx = FsrUpscaler::dispatchGroupCount(dstWidth);
    const uint32_t gy = FsrUpscaler::dispatchGroupCount(dstHeight);
    if (useCopy) {
        // 原画 1:1 且格式一致：只做一次直拷，跳过 EASU + RCAS 两趟全屏 pass。
        const uint32_t copyGx = (dstWidth + 15U) / 16U;
        const uint32_t copyGy = (dstHeight + 15U) / 16U;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_context->copyPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_context->upscalePipelineLayout, 0, 1,
                                &sets.copy, 0, nullptr);
        vkCmdDispatch(cmd, copyGx, copyGy, 1);
    } else if (useSgsr) {
        const FsrUpscaler::SgsrPushConstants sgsrConstants = FsrUpscaler::buildSgsrConstants(
            srcWidth, srcHeight, dstWidth, dstHeight);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_context->sgsrPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_context->upscalePipelineLayout, 0, 1, &sets.sgsr,
                                0, nullptr);
        vkCmdPushConstants(cmd, g_context->upscalePipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(sgsrConstants), &sgsrConstants);
        vkCmdDispatch(cmd,
                      FsrUpscaler::sgsrDispatchGroupCount(dstWidth),
                      FsrUpscaler::sgsrDispatchGroupCount(dstHeight), 1);
    } else {
        const FsrUpscaler::EasuPushConstants easuConstants = FsrUpscaler::buildEasuConstants(
            srcWidth, srcHeight, dstWidth, dstHeight);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_context->upscalePipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_context->upscalePipelineLayout, 0, 1, &sets.easu,
                                0, nullptr);
        vkCmdPushConstants(cmd, g_context->upscalePipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(easuConstants), &easuConstants);
        vkCmdDispatch(cmd, gx, gy, 1);

        VkImageMemoryBarrier rcasBarrier{};
        rcasBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        rcasBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rcasBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        rcasBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        rcasBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        rcasBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rcasBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rcasBarrier.image = g_context->fsrIntermediateImage;
        rcasBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0,
                             0, nullptr,
                             0, nullptr,
                             1, &rcasBarrier);

        const FsrUpscaler::RcasPushConstants rcasConstants = FsrUpscaler::buildRcasConstants();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_context->upscaleRcasPipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                g_context->upscalePipelineLayout, 0, 1,
                                &sets.rcas, 0, nullptr);
        vkCmdPushConstants(cmd, g_context->upscalePipelineLayout,
                           VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(rcasConstants), &rcasConstants);
        vkCmdDispatch(cmd, gx, gy, 1);
    }

    VkImageMemoryBarrier releaseBarrier{};
    releaseBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    releaseBarrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    releaseBarrier.dstAccessMask = 0;
    releaseBarrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    releaseBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    releaseBarrier.srcQueueFamilyIndex =
        externalSource ? g_vk->queueFamilyIndex : VK_QUEUE_FAMILY_IGNORED;
    releaseBarrier.dstQueueFamilyIndex =
        externalSource ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED;
    releaseBarrier.image = srcImage;
    releaseBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         1, &releaseBarrier);
    return true;
}

// 画质增强：把原始帧（串流分辨率 RGBA 源图）经所选超分算法放大到 present 目标尺寸。
bool recordRealFrameUpscaleLocked(VkCommandBuffer cmd, uint32_t slot) {
    if (g_context == nullptr || !g_context->realUpscaleEnabled) {
        return true;
    }
    if (slot >= static_cast<uint32_t>(kFrayxelAsyncSlots) ||
        g_context->realSourceImages[slot] == VK_NULL_HANDLE ||
        g_context->realSourceViews[slot] == VK_NULL_HANDLE) {
        return false;
    }
    const VkImage dstImage = realOutputImageFor(*g_context, slot);
    const UpscaleDescriptorSets sets{
        g_context->realEasuDsSets[slot],
        g_context->realRcasDsSets[slot],
        g_context->realSgsrDsSets[slot],
        VK_NULL_HANDLE,
    };
    return recordUpscaleImageLocked(cmd,
                                    g_context->realSourceImages[slot],
                                    g_context->realSourceViews[slot],
                                    dstImage,
                                    g_context->streamWidth,
                                    g_context->streamHeight,
                                    g_context->presentWidth,
                                    g_context->presentHeight,
                                    false,
                                    sets,
                                    false);
}

bool upscaleImageFromLocked(VkImage srcImage,
                            VkImageView srcView,
                            bool externalSource,
                            bool logThisFrame,
                            int64_t* outWaitMs,
                            VkCommandBuffer sharedCmd = VK_NULL_HANDLE,
                            const std::atomic<bool>* cancelFlag = nullptr) {
    if (outWaitMs != nullptr) {
        *outWaitMs = -1;
    }
    if (g_context == nullptr || g_vk == nullptr ||
        srcImage == VK_NULL_HANDLE || srcView == VK_NULL_HANDLE) {
        return false;
    }
    const uint32_t interpBuf = acquireInterpOutputBuffer(*g_context);
    if (interpBuf == UINT32_MAX) {
        return false;
    }
    InterpOutputReservationGuard interpReservation(interpOutputAhbFor(*g_context, interpBuf));
    g_context->lastInterpOutputIndex.store(interpBuf, std::memory_order_release);
    const VkImage interpDstImage = interpOutputImageFor(*g_context, interpBuf);
    const VkImageView interpDstView = interpOutputViewFor(*g_context, interpBuf);
    const bool fused = sharedCmd != VK_NULL_HANDLE;
    const bool useSgsr = g_upscaler.load(std::memory_order_acquire) == kUpscalerSgsr;
    const UpscaleDescriptorSets sets{
        g_context->upscaleDsSet,
        g_context->upscaleRcasDsSet,
        g_context->sgsrDsSet,
        g_context->copyDsSet,
    };
    const bool useCopy =
        sets.copy != VK_NULL_HANDLE &&
        g_context->copyPipeline != VK_NULL_HANDLE &&
        g_context->vkFormat == g_context->presentVkFormat &&
        g_context->width == g_context->presentWidth &&
        g_context->height == g_context->presentHeight;
    const bool upscaleObjectsReady = useSgsr
        ? (g_context->sgsrPipeline != VK_NULL_HANDLE && sets.sgsr != VK_NULL_HANDLE)
        : (g_context->upscalePipeline != VK_NULL_HANDLE &&
           g_context->upscaleRcasPipeline != VK_NULL_HANDLE &&
           sets.easu != VK_NULL_HANDLE &&
           sets.rcas != VK_NULL_HANDLE);
    if (!upscaleObjectsReady) {
        return false;
    }
    if (!fused && !ensureUpscaleObjectsLocked()) {
        return false;
    }

    VkDevice device = g_vk->device;
    VkCommandBuffer cmd = fused ? sharedCmd : g_context->upscaleCmd;
    VkFence fence = g_context->upscaleFence;
    if (!fused) {
        vkResetCommandBuffer(cmd, 0);
        vkResetFences(device, 1, &fence);
        VkCommandBufferBeginInfo cmdBi{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            .pInheritanceInfo = nullptr,
        };
        vkBeginCommandBuffer(cmd, &cmdBi);
    }

    if (!recordUpscaleImageLocked(cmd,
                                  srcImage,
                                  srcView,
                                  interpDstImage,
                                  g_context->width,
                                  g_context->height,
                                  g_context->presentWidth,
                                  g_context->presentHeight,
                                  externalSource,
                                  sets,
                                  true,
                                  interpDstView)) {
        LOGE("stage3.3u: record upscale failed");
        if (!fused) {
            vkEndCommandBuffer(cmd);
        }
        return false;
    }

    if (fused) {
        // 已并入调用方的命令缓冲区（Frayxel + 首张中间帧上采样共用一次 submit/wait）。
        return true;
    }

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        LOGE("stage3.3u: vkEndCommandBuffer failed");
        return false;
    }

    VkSubmitInfo si{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    VkResult sres = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
        sres = vkQueueSubmit(g_vk->queue, 1, &si, fence);
    }
    if (sres != VK_SUCCESS) {
        LOGE("stage3.3u: vkQueueSubmit failed res=%d", sres);
        return false;
    }

    const auto t0 = std::chrono::steady_clock::now();
    VkResult wres = VK_TIMEOUT;
    if (cancelFlag == nullptr) {
        wres = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ULL);
    } else {
        const auto deadline = t0 + std::chrono::seconds(1);
        while (!cancelFlag->load(std::memory_order_acquire)) {
            wres = vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000ULL);
            if (wres == VK_SUCCESS || wres != VK_TIMEOUT) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
        }
        if (cancelFlag->load(std::memory_order_acquire)) {
            // 停止请求：放弃等待，交由上下文销毁时的有界 GPU idle 等待兜底。
            if (outWaitMs != nullptr) {
                *outWaitMs = elapsedMs(t0, std::chrono::steady_clock::now());
            }
            return false;
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const int64_t waitMs = elapsedMs(t0, t1);
    recordDiagMs(g_diagUpscaleWaitMaxMs, g_diagUpscaleWaitLastMs, waitMs);
    if (outWaitMs != nullptr) {
        *outWaitMs = waitMs;
    }
    if (wres != VK_SUCCESS) {
        LOGE("stage3.3u: vkWaitForFences res=%d", wres);
        waitQueueIdleWithTimeout(device, g_vk->queue, 500'000'000ULL,
                                 "upscale wait-fence failure");
        return false;
    }
    if (logThisFrame || (waitMs >= 4 && shouldLogSlowEvent())) {
        LOGI("stage3.3u: upscale ok wait=%lldms src=%ux%u dst=%ux%u upscaler=%s",
             static_cast<long long>(waitMs),
             g_context->width, g_context->height,
             g_context->presentWidth, g_context->presentHeight,
             useCopy ? "copy" : (useSgsr ? "sgsr" : "fsr1"));
    }
    return true;
}

// 异步双槽模式下真实帧由消费线程在等待 slot fence 后顺序上采样，
// 避免与另一端仍独立的中间帧上采样并发共用 fsrIntermediate/upscaleCmd。
bool upscaleRealFrameAsyncLocked(ContextResources& ctx,
                                 uint32_t slot,
                                 uint32_t realOutputIndex,
                                 int64_t* outWaitMs,
                                 const std::atomic<bool>* cancelFlag) {
    if (outWaitMs != nullptr) {
        *outWaitMs = -1;
    }
    if (!ctx.realUpscaleEnabled) {
        return true;
    }
    if (g_context == nullptr || g_vk == nullptr || g_context.get() != &ctx ||
        slot >= static_cast<uint32_t>(kFrayxelAsyncSlots) ||
        realOutputIndex >= kRealOutputSlots ||
        realOutputIndex >= ctx.realOutputSlotCount ||
        ctx.realSourceImages[slot] == VK_NULL_HANDLE ||
        ctx.realSourceViews[slot] == VK_NULL_HANDLE) {
        return false;
    }
    const VkImage dstImage = realOutputImageFor(ctx, realOutputIndex);
    if (dstImage == VK_NULL_HANDLE || !ensureUpscaleObjectsLocked()) {
        return false;
    }
    const bool useRealOutSets =
        ctx.realOutEasuDsSets[realOutputIndex] != VK_NULL_HANDLE ||
        ctx.realOutSgsrDsSets[realOutputIndex] != VK_NULL_HANDLE;
    const UpscaleDescriptorSets sets = useRealOutSets
        ? UpscaleDescriptorSets{
              ctx.realOutEasuDsSets[realOutputIndex],
              ctx.realOutRcasDsSets[realOutputIndex],
              ctx.realOutSgsrDsSets[realOutputIndex],
              VK_NULL_HANDLE,
          }
        : UpscaleDescriptorSets{
              ctx.realEasuDsSets[slot],
              ctx.realRcasDsSets[slot],
              ctx.realSgsrDsSets[slot],
              VK_NULL_HANDLE,
          };
    VkDevice device = g_vk->device;
    if (useRealOutSets) {
        VkDescriptorSet srcSet = ctx.realOutSgsrDsSets[realOutputIndex] != VK_NULL_HANDLE
            ? ctx.realOutSgsrDsSets[realOutputIndex]
            : ctx.realOutEasuDsSets[realOutputIndex];
        if (srcSet != VK_NULL_HANDLE) {
            VkDescriptorImageInfo srcInfo{
                g_context->rgbaSampler,
                ctx.realSourceViews[slot],
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            };
            VkWriteDescriptorSet w{};
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = srcSet;
            w.dstBinding = 0;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &srcInfo;
            vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        }
    }
    VkCommandBuffer cmd = ctx.upscaleCmd;
    VkFence fence = ctx.upscaleFence;
    waitAhbReuse(realOutputAhbFor(ctx, realOutputIndex), "realOutput");
    vkResetCommandBuffer(cmd, 0);
    vkResetFences(device, 1, &fence);
    VkCommandBufferBeginInfo cmdBi{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    };
    vkBeginCommandBuffer(cmd, &cmdBi);
    if (!recordUpscaleImageLocked(cmd,
                                  ctx.realSourceImages[slot],
                                  ctx.realSourceViews[slot],
                                  dstImage,
                                  ctx.streamWidth,
                                  ctx.streamHeight,
                                  ctx.presentWidth,
                                  ctx.presentHeight,
                                  false,
                                  sets,
                                  false)) {
        LOGE("Frayxel async: real frame upscale record failed slot=%u", slot);
        vkEndCommandBuffer(cmd);
        return false;
    }
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        LOGE("Frayxel async: real frame upscale end failed slot=%u", slot);
        return false;
    }
    VkSubmitInfo si{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    VkResult sres = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
        sres = vkQueueSubmit(g_vk->queue, 1, &si, fence);
    }
    if (sres != VK_SUCCESS) {
        LOGE("Frayxel async: real frame upscale submit failed res=%d", sres);
        return false;
    }
    const auto t0 = std::chrono::steady_clock::now();
    VkResult wres = VK_TIMEOUT;
    if (cancelFlag == nullptr) {
        wres = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ULL);
    } else {
        const auto deadline = t0 + std::chrono::seconds(1);
        while (!cancelFlag->load(std::memory_order_acquire)) {
            wres = vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000ULL);
            if (wres == VK_SUCCESS || wres != VK_TIMEOUT) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
        }
        if (cancelFlag->load(std::memory_order_acquire)) {
            if (outWaitMs != nullptr) {
                *outWaitMs = elapsedMs(t0, std::chrono::steady_clock::now());
            }
            return false;
        }
    }
    const int64_t waitMs = elapsedMs(t0, std::chrono::steady_clock::now());
    if (outWaitMs != nullptr) {
        *outWaitMs = waitMs;
    }
    if (wres != VK_SUCCESS) {
        LOGE("Frayxel async: real frame upscale wait failed res=%d", wres);
        waitQueueIdleWithTimeout(device, g_vk->queue, 500'000'000ULL,
                                 "real-frame async upscale wait-fence failure");
        return false;
    }
    if (waitMs >= 4 && shouldLogSlowEvent()) {
        LOGI("stage3.3u: real-frame async upscale ok slot=%u wait=%lldms src=%ux%u dst=%ux%u",
             slot, static_cast<long long>(waitMs),
             ctx.streamWidth, ctx.streamHeight,
             ctx.presentWidth, ctx.presentHeight);
    }
    return true;
}

bool upscaleInterpLocked(bool logThisFrame, int64_t* outWaitMs) {
    if (g_context == nullptr) {
        return false;
    }
    return upscaleImageFromLocked(
        g_context->lsfgOutputImage,
        g_context->lsfgOutputView,
        true,
        logThisFrame,
        outWaitMs);
}

// Frayxel 异步双槽消费线程：等待已提交 job 的 fence、retire 对应 slot，
// 然后按 validMask 上采样中间帧并连同真实帧一起入队 presenter。
// NPU 超分功能已移除：保留该空实现占位以维持结构体/清理路径兼容，不再启动 NPU 上屏线程。
#if 0
void frayxelAsyncPresentLoop(ContextResources* ctx) {
    if (ctx == nullptr) {
        return;
    }
    uint64_t jobsProcessed = 0;
    for (;;) {
        FrayxelPresentJob job;
        {
            std::unique_lock<std::mutex> lock(ctx->fxPresentMutex);
            ctx->fxPresentCv.wait(lock, [&] {
                return ctx->fxPresentStop.load(std::memory_order_acquire) || !ctx->fxPresentJobs.empty();
            });
            if (ctx->fxPresentStop.load(std::memory_order_acquire)) {
                break;
            }
            if (ctx->fxPresentJobs.empty()) {
                continue;
            }
            job = ctx->fxPresentJobs.front();
            ctx->fxPresentJobs.pop_front();
        }
        const uint32_t slot = job.slot % static_cast<uint32_t>(kFrayxelAsyncSlots);
        const auto jobStart = std::chrono::steady_clock::now();
        int enqueuedInterp = 0;
        const bool disabledNow = ctx->fxDisabled.load(std::memory_order_acquire);
        const bool staleJob =
            job.sourceFrame < g_adaptiveResyncDropBeforeFrame.load(std::memory_order_acquire);
        if (!staleJob && !job.bypassFramegen && job.validMask != 0U && !disabledNow) {
            const uint32_t multiplier = std::max(2U, job.multiplier);
            const uint32_t generationCapacity = static_cast<uint32_t>(
                std::clamp(ctx->fxInterpCapacity, 1, static_cast<int32_t>(FX_MAX_OUTPUTS)));

            auto enqueueInterpResult = [&](uint32_t interpIndex, uint32_t interpBuf) {
                const auto t0 = std::chrono::steady_clock::now();
                int64_t desiredPresentNs = 0;
                const int64_t contentTs = resolveInterpContentTimestampNs(
                    interpIndex, multiplier, job.frameTimestampNs, job.frameIntervalNs,
                    job.adaptivePacing, job.interpPhases, job.interpContentNs);
                const auto dueAt = assignOutputPhaseDueForContent(
                    contentTs, job.ptsSlotScheduling, &desiredPresentNs,
                    job.catchupBypass);
                if (enqueueAhbToPresenterLocked(
                        interpOutputAhbFor(*ctx, interpBuf), "interp-up",
                        job.sourceFrame, interpIndex + 1U, dueAt, contentTs,
                        desiredPresentNs)) {
                    enqueuedInterp += 1;
                }
                const int64_t enqueueMs = elapsedMs(t0, std::chrono::steady_clock::now());
                if (job.logThisFrame || (enqueueMs >= 4 && shouldLogSlowEvent())) {
                    LOGI("Frayxel NPU present: interp idx=%u src=%llu enqueue=%lldms contentTs=%lld",
                         interpIndex, static_cast<unsigned long long>(job.sourceFrame),
                         static_cast<long long>(enqueueMs),
                         static_cast<long long>(contentTs));
                }
            };

            auto gpuFallbackInterp = [&](uint32_t interpIndex, uint32_t interpBuf) {
                const VkImage srcImage = fxSlotOutImage(*ctx, slot, interpIndex);
                const VkImageView srcView = fxSlotOutView(*ctx, slot, interpIndex);
                VkCommandBuffer cmd = ctx->fxPresentCmd;
                VkFence fence = ctx->fxPresentFence;
                if (cmd == VK_NULL_HANDLE || fence == VK_NULL_HANDLE ||
                    ctx->ownerDevice == VK_NULL_HANDLE) {
                    return;
                }
                vkResetCommandBuffer(cmd, 0);
                vkResetFences(ctx->ownerDevice, 1, &fence);
                VkCommandBufferBeginInfo bi{
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .pNext = nullptr,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                    .pInheritanceInfo = nullptr,
                };
                if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
                    return;
                }
                const UpscaleDescriptorSets sets{
                    ctx->upscaleDsSet,
                    ctx->upscaleRcasDsSet,
                    ctx->sgsrDsSet,
                    ctx->copyDsSet,
                };
                const bool ok = recordUpscaleImageLocked(
                    cmd, srcImage, srcView,
                    interpOutputImageFor(*ctx, interpBuf),
                    ctx->width, ctx->height,
                    ctx->presentWidth, ctx->presentHeight,
                    false, sets, true, interpOutputViewFor(*ctx, interpBuf));
                if (!ok) {
                    vkEndCommandBuffer(cmd);
                    return;
                }
                if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
                    return;
                }
                VkSubmitInfo si{
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                    .pNext = nullptr,
                    .waitSemaphoreCount = 0,
                    .pWaitSemaphores = nullptr,
                    .pWaitDstStageMask = nullptr,
                    .commandBufferCount = 1,
                    .pCommandBuffers = &cmd,
                    .signalSemaphoreCount = 0,
                    .pSignalSemaphores = nullptr,
                };
                VkResult sr = VK_SUCCESS;
                {
                    std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
                    sr = vkQueueSubmit(g_vk->queue, 1, &si, fence);
                }
                if (sr != VK_SUCCESS) {
                    LOGE("Frayxel NPU present: vkQueueSubmit failed res=%d", sr);
                    return;
                }
                const VkResult wr = vkWaitForFences(
                    ctx->ownerDevice, 1, &fence, VK_TRUE, 1'000'000'000ULL);
                if (wr != VK_SUCCESS) {
                    LOGE("Frayxel NPU present: vkWaitForFences failed res=%d", wr);
                    return;
                }
                enqueueInterpResult(interpIndex, interpBuf);
            };

            // 双槽 NPU 异步超分：先连续启动两帧各自的 GPU prepass + HTP，再按顺序回收
            // postpass 上屏，使 HTP 推理与另一帧的 GPU 提交/入队重叠，避免单槽串行超时丢帧。
            struct PendingInterp {
                uint32_t index;
                int npuSlot;
            };
            std::deque<PendingInterp> pending;
            auto flushPendingInterp = [&](const PendingInterp& item) {
                const uint32_t interpBuf = acquireInterpOutputBuffer(*ctx);
                if (interpBuf == UINT32_MAX) {
                    if (item.npuSlot >= 0) {
                        NpuUpscaler::releaseSlot(item.npuSlot);
                    }
                    if (job.logThisFrame) {
                        LOGW("Frayxel NPU present: skip interp idx=%u: interpOutput pool timeout",
                             item.index);
                    }
                    return;
                }
                InterpOutputReservationGuard interpReservation(
                    interpOutputAhbFor(*ctx, interpBuf));
                if (item.npuSlot >= 0 && NpuUpscaler::isConfigured()) {
                    VkCommandBuffer cmd = ctx->fxPresentCmd;
                    VkFence fence = ctx->fxPresentFence;
                    bool posted = false;
                    if (cmd != VK_NULL_HANDLE && fence != VK_NULL_HANDLE &&
                        ctx->ownerDevice != VK_NULL_HANDLE) {
                        vkResetCommandBuffer(cmd, 0);
                        vkResetFences(ctx->ownerDevice, 1, &fence);
                        VkCommandBufferBeginInfo bi{
                            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                            .pNext = nullptr,
                            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                            .pInheritanceInfo = nullptr,
                        };
                        const bool began = vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS;
                        bool usedNpu = false;
                        bool ok = false;
                        if (began) {
                            ok = NpuUpscaler::waitPostpass(
                                item.npuSlot, cmd,
                                interpOutputImageFor(*ctx, interpBuf),
                                interpOutputViewFor(*ctx, interpBuf),
                                ctx->presentVkFormat,
                                ctx->presentWidth, ctx->presentHeight, &usedNpu);
                        }
                        if (began && ok && usedNpu && vkEndCommandBuffer(cmd) == VK_SUCCESS) {
                            VkSubmitInfo si{
                                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                .pNext = nullptr,
                                .waitSemaphoreCount = 0,
                                .pWaitSemaphores = nullptr,
                                .pWaitDstStageMask = nullptr,
                                .commandBufferCount = 1,
                                .pCommandBuffers = &cmd,
                                .signalSemaphoreCount = 0,
                                .pSignalSemaphores = nullptr,
                            };
                            VkResult sr = VK_SUCCESS;
                            {
                                std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
                                sr = vkQueueSubmit(g_vk->queue, 1, &si, fence);
                            }
                            if (sr != VK_SUCCESS) {
                                LOGE("Frayxel NPU present: vkQueueSubmit failed res=%d", sr);
                            } else {
                                const VkResult wr = vkWaitForFences(
                                    ctx->ownerDevice, 1, &fence, VK_TRUE, 1'000'000'000ULL);
                                if (wr != VK_SUCCESS) {
                                    LOGE("Frayxel NPU present: vkWaitForFences failed res=%d", wr);
                                } else {
                                    posted = true;
                                }
                            }
                        } else if (began) {
                            vkEndCommandBuffer(cmd);
                        }
                    }
                    NpuUpscaler::releaseSlot(item.npuSlot);
                    if (posted) {
                        enqueueInterpResult(item.index, interpBuf);
                    } else {
                        gpuFallbackInterp(item.index, interpBuf);
                    }
                    return;
                }
                gpuFallbackInterp(item.index, interpBuf);
            };

            for (uint32_t i = 0; i < multiplier - 1U && i < generationCapacity; ++i) {
                if (ctx->fxPresentStop.load(std::memory_order_acquire)) {
                    break;
                }
                if ((job.validMask & (1U << i)) == 0U) {
                    continue;
                }
                if (pending.size() >= 2U) {
                    flushPendingInterp(pending.front());
                    pending.pop_front();
                }
                const VkImage srcImage = fxSlotOutImage(*ctx, slot, i);
                const VkImageView srcView = fxSlotOutView(*ctx, slot, i);
                int npuSlot = -1;
                if (NpuUpscaler::isConfigured() &&
                    NpuUpscaler::isEligible(ctx->width, ctx->height, ctx->vkFormat,
                                            ctx->presentWidth, ctx->presentHeight,
                                            ctx->presentVkFormat, ctx->hdrPassthrough)) {
                    npuSlot = NpuUpscaler::startAsync(
                        srcImage, srcView, ctx->vkFormat,
                        ctx->width, ctx->height, false);
                }
                if (npuSlot < 0) {
                    // 启动失败（如 NPU 尚未就绪）：先按顺序回收已启动的帧，再回退 GPU 超分。
                    while (!pending.empty()) {
                        flushPendingInterp(pending.front());
                        pending.pop_front();
                    }
                    const uint32_t interpBuf = acquireInterpOutputBuffer(*ctx);
                    if (interpBuf == UINT32_MAX) {
                        if (job.logThisFrame) {
                            LOGW("Frayxel NPU present: skip interp idx=%u: interpOutput pool timeout",
                                 i);
                        }
                    } else {
                        InterpOutputReservationGuard interpReservation(
                            interpOutputAhbFor(*ctx, interpBuf));
                        gpuFallbackInterp(i, interpBuf);
                    }
                } else {
                    pending.push_back(PendingInterp{i, npuSlot});
                }
            }
            while (!pending.empty()) {
                flushPendingInterp(pending.front());
                pending.pop_front();
            }
        }
        if (job.realReady && !staleJob) {
            AHardwareBuffer* realAhb =
                realOutputAhbFor(*ctx, job.realOutputIndex);
            if (realAhb != nullptr) {
                const bool disabledReal = ctx->fxDisabled.load(std::memory_order_acquire);
                const char* tag = job.bypassFramegen
                    ? "real-bypass"
                    : (disabledReal ? "real-fallback" : (enqueuedInterp > 0 ? "real-pair" : "real"));
                int64_t desiredPresentNs = 0;
                const int64_t contentTs = job.realContentTimestampNs > 0
                    ? job.realContentTimestampNs
                    : (job.frameTimestampNs > 0 ? job.frameTimestampNs : 0);
                const bool schedulePhase = enqueuedInterp > 0 ||
                    job.adaptivePacing || job.ptsSlotScheduling || job.catchupBypass;
                const auto dueAt = schedulePhase
                    ? assignOutputPhaseDueForContent(
                          contentTs, job.ptsSlotScheduling, &desiredPresentNs,
                          job.catchupBypass)
                    : std::chrono::steady_clock::time_point{};
                enqueueAhbToPresenterLocked(
                    realAhb, tag, job.sourceFrame,
                    enqueuedInterp > 0 ? job.multiplier : 0U, dueAt,
                    contentTs, desiredPresentNs, true);
            }
        }
        if (!ctx->realUpscaleEnabled) {
            releaseFrayxelRealSlot(*ctx, job.realOutputIndex);
        }
        {
            std::lock_guard<std::mutex> lock(ctx->fxSlotMutex);
            ctx->fxSlotInUse[slot] = false;
        }
        ctx->fxSlotCv.notify_one();
        jobsProcessed += 1;
        const int64_t totalMs = elapsedMs(jobStart, std::chrono::steady_clock::now());
        if (job.logThisFrame || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
            LOGI("Frayxel NPU present job#%llu slot=%u total=%lldms mask=%#x mult=%u interp=%d bypass=%d disabled=%d",
                 static_cast<unsigned long long>(jobsProcessed), slot,
                 static_cast<long long>(totalMs), job.validMask, job.multiplier,
                 enqueuedInterp, static_cast<int>(job.bypassFramegen),
                 static_cast<int>(ctx->fxDisabled.load(std::memory_order_acquire)));
        }
    }
    LOGI("Frayxel NPU present exited jobs=%llu",
         static_cast<unsigned long long>(jobsProcessed));
}
#endif

void frayxelAsyncConsumerLoop(ContextResources* ctx) {
    if (ctx == nullptr) {
        return;
    }
    if (ctx->ownerDevice != VK_NULL_HANDLE && ctx->ownerInstance != VK_NULL_HANDLE &&
        ctx->ownerGipa != nullptr) {
        frayxel_vk_host_bind(ctx->ownerDevice, ctx->ownerInstance, ctx->ownerGipa, ctx->ownerGdpa);
    }
    uint64_t jobsProcessed = 0;
    for (;;) {
        FrayxelAsyncJob job;
        {
            std::unique_lock<std::mutex> lock(ctx->fxJobMutex);
            ctx->fxJobCv.wait(lock, [&] {
                return ctx->fxAsyncStop.load(std::memory_order_acquire) || !ctx->fxJobs.empty();
            });
            if (ctx->fxAsyncStop.load(std::memory_order_acquire)) {
                break;
            }
            if (ctx->fxJobs.empty()) {
                continue;
            }
            job = ctx->fxJobs.front();
            ctx->fxJobs.pop_front();
        }
        const uint32_t slot = job.slot % static_cast<uint32_t>(kFrayxelAsyncSlots);
        // 消费线程按 dispatch 的最新延迟需求把插帧池扩到目标槽数（内置上限）。
        {
            const uint32_t requested =
                ctx->requestedInterpSlots.load(std::memory_order_acquire);
            if (requested > ctx->interpOutputCount.load(std::memory_order_acquire)) {
                ensureInterpOutputBufferCount(*ctx, requested);
            }
        }
        auto releaseSlotOnFailure = [ctx, slot, &job]() {
            if (!ctx->realUpscaleEnabled) {
                releaseFrayxelRealSlot(*ctx, job.realOutputIndex);
            }
            {
                std::lock_guard<std::mutex> lock(ctx->fxSlotMutex);
                ctx->fxSlotInUse[slot] = false;
            }
            ctx->fxSlotCv.notify_one();
        };
        try {
        const auto jobStart = std::chrono::steady_clock::now();
        const VkFence fence = ctx->fxFences[slot];
        bool fenceOk = fence != VK_NULL_HANDLE;
        bool stopping = ctx->fxAsyncStop.load(std::memory_order_acquire);
        if (fenceOk && !stopping) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            VkResult waitRc = VK_TIMEOUT;
            while (!stopping) {
                waitRc = vkWaitForFences(ctx->ownerDevice, 1, &fence, VK_TRUE, 10'000'000ULL);
                if (waitRc == VK_SUCCESS || waitRc != VK_TIMEOUT) {
                    break;
                }
                if (std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                stopping = ctx->fxAsyncStop.load(std::memory_order_acquire);
            }
            if (stopping) {
                // 停止中放弃在途 fence；调用方随后会等待 GPU idle 并销毁流。
                fenceOk = false;
            } else if (waitRc != VK_SUCCESS) {
                LOGE("Frayxel async consumer: vkWaitForFences slot=%u failed res=%d", slot, waitRc);
                ctx->fxDisabled.store(true, std::memory_order_release);
                fenceOk = false;
            }
        } else if (stopping) {
            fenceOk = false;
        }
        const auto fenceDone = std::chrono::steady_clock::now();
        const int64_t fenceWaitMs = elapsedMs(jobStart, fenceDone);
        recordDiagMs(g_diagGpuFenceMaxMs, g_diagGpuFenceLastMs, fenceWaitMs);
        if (fenceOk && job.staged && job.submittedOk && ctx->fxStream != nullptr) {
            int32_t retireRc = FXRT_OK;
            {
                std::lock_guard<std::mutex> apiLock(ctx->fxApiMutex);
                retireRc = ctx->fxApi.retire(ctx->fxStream, slot);
            }
            if (retireRc != FXRT_OK) {
                static int s_retireErrors = 0;
                if (s_retireErrors++ < 8) {
                    LOGE("Frayxel async consumer: retire slot=%u failed rc=%d err=%s",
                         slot, retireRc,
                         ctx->fxApi.lastError != nullptr ? ctx->fxApi.lastError() : "");
                }
                // slot 未成功回收时不再复用，直接切换到真实帧兜底避免状态错乱。
                ctx->fxDisabled.store(true, std::memory_order_release);
            }
        }
        stopping = stopping || ctx->fxAsyncStop.load(std::memory_order_acquire);
        const auto retireDone = std::chrono::steady_clock::now();
        const int64_t retireMs = elapsedMs(fenceDone, retireDone);
        const bool disabledNow = ctx->fxDisabled.load(std::memory_order_acquire);
        const bool staleJob =
            job.sourceFrame < g_adaptiveResyncDropBeforeFrame.load(std::memory_order_acquire);
        int enqueuedInterp = 0;
        const auto interpStart = std::chrono::steady_clock::now();
        if (!staleJob && fenceOk && !stopping && !disabledNow && job.validMask != 0U) {
            const uint32_t multiplier = std::max(2U, job.multiplier);
            const uint32_t generationCapacity = static_cast<uint32_t>(
                std::clamp(ctx->fxInterpCapacity, 1, static_cast<int32_t>(FX_MAX_OUTPUTS)));
            for (uint32_t i = 0; i < multiplier - 1U && i < generationCapacity; ++i) {
                if (ctx->fxAsyncStop.load(std::memory_order_acquire)) {
                    stopping = true;
                    break;
                }
                if ((job.validMask & (1U << i)) == 0U) {
                    continue;
                }
                const VkImage outImage = fxSlotOutImage(*ctx, slot, i);
                const VkImageView outView = fxSlotOutView(*ctx, slot, i);
                int64_t upscaleWaitMs = -1;
                if (!upscaleImageFromLocked(
                        outImage, outView, false, job.logThisFrame, &upscaleWaitMs,
                        VK_NULL_HANDLE, &ctx->fxAsyncStop)) {
                    if (ctx->fxAsyncStop.load(std::memory_order_acquire)) {
                        stopping = true;
                        break;
                    }
                    continue;
                }
                int64_t desiredPresentNs = 0;
                const int64_t contentTs = resolveInterpContentTimestampNs(
                    i, multiplier, job.frameTimestampNs, job.frameIntervalNs,
                    job.adaptivePacing, job.interpPhases, job.interpContentNs);
                const bool schedulePhase = job.adaptivePacing || job.ptsSlotScheduling ||
                    job.catchupBypass;
                const auto dueAt = schedulePhase
                    ? assignOutputPhaseDueForContent(
                          contentTs, job.ptsSlotScheduling, &desiredPresentNs,
                          job.catchupBypass)
                    : std::chrono::steady_clock::time_point{};
                if (enqueueAhbToPresenterLocked(
                        interpOutputAhbFor(
                            *ctx, ctx->lastInterpOutputIndex.load(std::memory_order_acquire)),
                        "interp-up", job.sourceFrame, i + 1U, dueAt, contentTs,
                        desiredPresentNs, true)) {
                    enqueuedInterp += 1;
                }
            }
        }
        const auto interpDone = std::chrono::steady_clock::now();
        const int64_t interpMs = elapsedMs(interpStart, interpDone);
        bool realFrameReady = true;
        if (ctx->realUpscaleEnabled && fenceOk && !stopping) {
            int64_t realUpscaleWaitMs = -1;
            realFrameReady = upscaleRealFrameAsyncLocked(
                *ctx, slot, job.realOutputIndex, &realUpscaleWaitMs, &ctx->fxAsyncStop);
            recordDiagMs(g_diagUpscaleWaitMaxMs, g_diagUpscaleWaitLastMs, realUpscaleWaitMs);
            if (!realFrameReady) {
                if (ctx->fxAsyncStop.load(std::memory_order_acquire)) {
                    stopping = true;
                } else {
                    LOGE("Frayxel async consumer: real frame upscale failed slot=%u", slot);
                }
            }
        }
        const auto realDone = std::chrono::steady_clock::now();
        const int64_t realMs = elapsedMs(interpDone, realDone);
        if (fenceOk && !stopping && realFrameReady && !staleJob) {
            AHardwareBuffer* realAhb = realOutputAhbFor(*ctx, job.realOutputIndex);
            if (realAhb != nullptr) {
                const bool disabledReal = ctx->fxDisabled.load(std::memory_order_acquire);
                const char* tag = (job.bypassFramegen && enqueuedInterp == 0)
                    ? "real-bypass"
                    : (disabledReal ? "real-fallback" : (enqueuedInterp > 0 ? "real-pair" : "real"));
                int64_t desiredPresentNs = 0;
                const int64_t contentTs = job.realContentTimestampNs > 0
                    ? job.realContentTimestampNs
                    : (job.frameTimestampNs > 0 ? job.frameTimestampNs : 0);
                const bool schedulePhase = job.adaptivePacing || job.ptsSlotScheduling ||
                    job.catchupBypass;
                const auto dueAt = schedulePhase
                    ? assignOutputPhaseDueForContent(
                          contentTs, job.ptsSlotScheduling, &desiredPresentNs,
                          job.catchupBypass)
                    : std::chrono::steady_clock::time_point{};
                enqueueAhbToPresenterLocked(
                    realAhb, tag, job.sourceFrame,
                    enqueuedInterp > 0 ? job.multiplier : 0U, dueAt,
                    contentTs, desiredPresentNs, true);
            }
        }
        if (!ctx->realUpscaleEnabled) {
            releaseFrayxelRealSlot(*ctx, job.realOutputIndex);
        }
        {
            std::lock_guard<std::mutex> lock(ctx->fxSlotMutex);
            ctx->fxSlotInUse[slot] = false;
        }
        ctx->fxSlotCv.notify_one();
        jobsProcessed += 1;
        const int64_t totalMs = elapsedMs(jobStart, std::chrono::steady_clock::now());
        if (job.logThisFrame || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
            LOGI("Frayxel async consumer job#%llu slot=%u total=%lldms fence=%lldms retire=%lldms "
                 "interp=%lldms real=%lldms mask=%#x mult=%u interp#=%d bypass=%d disabled=%d stopping=%d",
                 static_cast<unsigned long long>(jobsProcessed), slot,
                 static_cast<long long>(totalMs),
                 static_cast<long long>(fenceWaitMs),
                 static_cast<long long>(retireMs),
                 static_cast<long long>(interpMs),
                 static_cast<long long>(realMs),
                 job.validMask, job.multiplier,
                 enqueuedInterp, static_cast<int>(job.bypassFramegen),
                 static_cast<int>(ctx->fxDisabled.load(std::memory_order_acquire)),
                 static_cast<int>(stopping));
        }
        } catch (const std::exception& e) {
            LOGE("Frayxel async consumer job failed slot=%u: %s", slot, e.what());
            ctx->fxDisabled.store(true, std::memory_order_release);
            releaseSlotOnFailure();
        }
    }
    LOGI("Frayxel async consumer exited jobs=%llu",
         static_cast<unsigned long long>(jobsProcessed));
}

void startFrayxelAsyncConsumerLocked(ContextResources& resources) {
    if (!resources.fxAsyncThread.joinable()) {
        {
            std::lock_guard<std::mutex> lock(resources.fxJobMutex);
            resources.fxJobs.clear();
            resources.fxAsyncStop.store(false, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(resources.fxSlotMutex);
            for (int slot = 0; slot < kFrayxelAsyncSlots; ++slot) {
                resources.fxSlotInUse[slot] = false;
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
            for (uint32_t i = 0; i < kRealOutputSlots; ++i) {
                resources.fxRealSlotInUse[i] = false;
            }
        }
        resources.fxAsyncThread = std::thread(frayxelAsyncConsumerLoop, &resources);
        LOGI("Frayxel async consumer started slots=%d", kFrayxelAsyncSlots);
    }
}

void stopFrayxelAsyncConsumerLocked(ContextResources& resources) {
    if (resources.fxAsyncThread.joinable()) {
        resources.fxAsyncStop.store(true, std::memory_order_release);
        resources.fxJobCv.notify_all();
        resources.fxAsyncThread.join();
    }
    if (resources.fxPresentThread.joinable()) {
        resources.fxPresentReady.store(false, std::memory_order_release);
        resources.fxPresentStop.store(true, std::memory_order_release);
        resources.fxPresentCv.notify_all();
        resources.fxPresentThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(resources.fxPresentMutex);
        resources.fxPresentJobs.clear();
        resources.fxPresentStop.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(resources.fxJobMutex);
        resources.fxJobs.clear();
        resources.fxAsyncStop.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(resources.fxSlotMutex);
        for (int slot = 0; slot < kFrayxelAsyncSlots; ++slot) {
            resources.fxSlotInUse[slot] = false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_presentLeaseMutex);
        for (uint32_t i = 0; i < kRealOutputSlots; ++i) {
            resources.fxRealSlotInUse[i] = false;
        }
    }
    resources.fxSlotCv.notify_all();
    LOGI("Frayxel async consumer stopped");
}

// Adaptive pacing policy. Keep this native-side because decoder timestamps and LSFG cost
// are both observed here, not in the Java setup path.
bool shouldBypassFramegenLocked(int64_t timestampNs, float observedInputFps, bool logThisFrame) {
    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    const bool allowHighInputBypass = g_allowHighInputBypass.load(std::memory_order_acquire);
    if (targetFps < 30) {
        if (timestampNs > 0) {
            g_adaptive.lastTimestampNs = timestampNs;
        }
        return false;
    }

    double timestampFps = 0.0;
    if (timestampNs > 0 && g_adaptive.lastTimestampNs > 0 && timestampNs > g_adaptive.lastTimestampNs) {
        const double deltaMs = static_cast<double>(timestampNs - g_adaptive.lastTimestampNs) / 1'000'000.0;
        if (deltaMs >= 1.0 && deltaMs <= 250.0) {
            timestampFps = 1000.0 / deltaMs;
        }
    }
    const double sampleFps = observedInputFps > 1.0F
        ? static_cast<double>(observedInputFps)
        : timestampFps;
    const double maxSampleFps = allowHighInputBypass
        ? static_cast<double>(targetFps) * 1.35
        : 500.0;
    if (sampleFps > 1.0 && sampleFps <= maxSampleFps) {
        if (g_adaptive.inputFpsEma <= 0.0) {
            g_adaptive.inputFpsEma = sampleFps;
        } else {
            // 优先采用采集侧按内容时间戳统计的 observedInputFps，避免异步丢帧回滚
            // 恢复 lastTimestampNs 后产生的 2× gap 被当成 60fps 样本把 EMA 拖低，
            // 导致 120fps 源流始终无法进入 high-input bypass；上升沿适当加快跟踪。
            const double alpha = sampleFps > g_adaptive.inputFpsEma ? 0.25 : 0.12;
            g_adaptive.inputFpsEma = (g_adaptive.inputFpsEma * (1.0 - alpha)) +
                                     (sampleFps * alpha);
        }
        g_statsInputFpsTenths.store(
            static_cast<int32_t>(std::clamp(g_adaptive.inputFpsEma * 10.0, 0.0, 10'000.0)),
            std::memory_order_release);
    }
    if (g_adaptive.inputFpsEma > 0.0) {
        // 高刷新目标（>=100）下允许 0.96 严格阈值进入高输入旁路（1:1 源流几乎不插帧）：
        // 120fps 串流/自适应 120fps 不应因高输入旁路被 tuning 开关关闭而走网格插帧；
        // 对低目标帧率仍由 tuning 的 allowHighInputBypass 控制，避免 30→45 类场景误旁路。
        const bool strictHighInputBypass = allowHighInputBypass || targetFps >= 100;
        const double enterRatio = strictHighInputBypass ? 0.96 : 0.85;
        const double exitRatio = strictHighInputBypass ? 0.82 : 0.70;
        const uint32_t enterFrames = strictHighInputBypass ? 6U : 4U;
        const uint32_t exitFrames = strictHighInputBypass ? 3U : 24U;
        const double enterFps = static_cast<double>(targetFps) * enterRatio;
        const double exitFps = static_cast<double>(targetFps) * exitRatio;
        if (!g_adaptive.highInputBypass) {
            if (g_adaptive.inputFpsEma >= enterFps) {
                g_adaptive.highInputFrames += 1;
                if (g_adaptive.highInputFrames >= enterFrames) {
                    g_adaptive.highInputBypass = true;
                    g_adaptive.highInputFrames = 0;
                    g_adaptive.lowInputFrames = 0;
                    LOGI("stage3.3d: adaptive enter high-input bypass target=%d inputEma=%.1f",
                         targetFps, g_adaptive.inputFpsEma);
                }
            } else {
                g_adaptive.highInputFrames = 0;
            }
        } else {
            if (g_adaptive.inputFpsEma <= exitFps) {
                g_adaptive.lowInputFrames += 1;
                if (g_adaptive.lowInputFrames >= exitFrames) {
                    g_adaptive.highInputBypass = false;
                    g_adaptive.highInputFrames = 0;
                    g_adaptive.lowInputFrames = 0;
                    LOGI("stage3.3d: adaptive exit high-input bypass target=%d inputEma=%.1f",
                         targetFps, g_adaptive.inputFpsEma);
                }
            } else {
                g_adaptive.lowInputFrames = 0;
            }
        }
    }
    if (timestampNs > 0) {
        g_adaptive.lastTimestampNs = timestampNs;
    }

    if (g_adaptive.slowCooldownFrames > 0) {
        g_adaptive.slowCooldownFrames -= 1;
    }

    const bool bypass = g_adaptive.highInputBypass || g_adaptive.slowCooldownFrames > 0;
    const int32_t mode =
        g_adaptive.slowCooldownFrames > 0 ? kModeSlowCooldown :
        g_adaptive.highInputBypass ? kModeHighInputBypass :
        kModeNormal;
    g_statsMode.store(mode, std::memory_order_release);
    if (logThisFrame) {
        LOGI("stage3.3d: adaptive target=%d inputEma=%.1f sample=%.1f bypass=%d high=%d cooldown=%u",
             targetFps,
             g_adaptive.inputFpsEma,
             sampleFps,
             static_cast<int>(bypass),
             static_cast<int>(g_adaptive.highInputBypass),
             g_adaptive.slowCooldownFrames);
    }
    return bypass;
}

void recordLsfgCostLocked(int64_t waitIdleMs, bool logThisFrame) {
    const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
    if (targetFps < 30 || waitIdleMs < 0) {
        return;
    }

    const double targetBudgetMs = 1000.0 / std::max(1.0, static_cast<double>(targetFps));
    const int32_t configuredSlowMs = g_slowLsfgThresholdMs.load(std::memory_order_acquire);
    const double slowThresholdMs = configuredSlowMs > 0
        ? static_cast<double>(configuredSlowMs)
        : std::max(18.0, targetBudgetMs * 1.25);

    if (static_cast<double>(waitIdleMs) > slowThresholdMs) {
        g_adaptive.slowLsfgFrames += 1;
        if (g_adaptive.slowLsfgFrames >= 2) {
            g_adaptive.slowCooldownFrames = static_cast<uint32_t>(std::max(60, targetFps * 2));
            g_adaptive.slowLsfgFrames = 0;
            LOGW("stage3.3d: adaptive enter slow-LSFG cooldown waitIdle=%lldms threshold=%.1f frames=%u",
                 static_cast<long long>(waitIdleMs),
                 slowThresholdMs,
                 g_adaptive.slowCooldownFrames);
        }
    } else {
        g_adaptive.slowLsfgFrames = 0;
    }
    g_statsLastLsfgWaitMs.store(
        static_cast<int32_t>(std::clamp<int64_t>(waitIdleMs, 0, 60'000)),
        std::memory_order_release);

    if (logThisFrame) {
        LOGI("stage3.3d: lsfg cost waitIdle=%lldms threshold=%.1f slowFrames=%u cooldown=%u",
             static_cast<long long>(waitIdleMs),
             slowThresholdMs,
             g_adaptive.slowLsfgFrames,
             g_adaptive.slowCooldownFrames);
    }
}

void destroyDecoderImportLocked(DecoderAhbImport& import) {
    if (g_vk == nullptr || g_vk->device == VK_NULL_HANDLE) {
        return;
    }
    if (import.view != VK_NULL_HANDLE) {
        vkDestroyImageView(g_vk->device, import.view, nullptr);
        import.view = VK_NULL_HANDLE;
    }
    if (import.image != VK_NULL_HANDLE) {
        vkDestroyImage(g_vk->device, import.image, nullptr);
        import.image = VK_NULL_HANDLE;
    }
    if (import.memory != VK_NULL_HANDLE) {
        vkFreeMemory(g_vk->device, import.memory, nullptr);
        import.memory = VK_NULL_HANDLE;
    }
    import.ahb.reset();
    import.key = nullptr;
}

DecoderAhbImport* findDecoderImportLocked(AHardwareBuffer* decoderAhb, uint64_t useCount) {
    if (g_context == nullptr || decoderAhb == nullptr) {
        return nullptr;
    }
    for (auto& import : g_context->decoderImports) {
        if (import.key == decoderAhb && import.image != VK_NULL_HANDLE && import.view != VK_NULL_HANDLE) {
            import.lastUse = useCount;
            return &import;
        }
    }
    return nullptr;
}

DecoderAhbImport* createDecoderImportLocked(
        AHardwareBuffer* decoderAhb,
        const VkAndroidHardwareBufferFormatPropertiesANDROID& formatProps,
        const VkAndroidHardwareBufferPropertiesANDROID& ahbProps,
        const AHardwareBuffer_Desc& desc,
        uint64_t useCount,
        bool logImport) {
    if (g_context == nullptr || g_vk == nullptr || g_vk->device == VK_NULL_HANDLE) {
        return nullptr;
    }

    constexpr size_t kMaxCachedDecoderImports = 24;
    if (g_context->decoderImports.size() >= kMaxCachedDecoderImports) {
        auto oldest = std::min_element(
            g_context->decoderImports.begin(),
            g_context->decoderImports.end(),
            [](const DecoderAhbImport& a, const DecoderAhbImport& b) {
                return a.lastUse < b.lastUse;
            });
        if (oldest != g_context->decoderImports.end()) {
            LOGI("stage3.3a-ii: evict decoder AHB cache key=%p size=%zu",
                 oldest->key, g_context->decoderImports.size());
            destroyDecoderImportLocked(*oldest);
            g_context->decoderImports.erase(oldest);
        }
    }

    VkExternalFormatANDROID extFmt{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
        .pNext = nullptr,
        .externalFormat = formatProps.externalFormat,
    };
    VkExternalMemoryImageCreateInfo extImg{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &extFmt,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };
    VkImageCreateInfo imgCi{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &extImg,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_UNDEFINED,
        .extent = { desc.width, desc.height, 1 },
        .mipLevels = 1,
        .arrayLayers = desc.layers > 0 ? desc.layers : 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    DecoderAhbImport import{};
    import.key = decoderAhb;
    import.width = desc.width;
    import.height = desc.height;
    import.stride = desc.stride;
    import.externalFormat = formatProps.externalFormat;
    import.allocationSize = ahbProps.allocationSize;
    import.memoryTypeBits = ahbProps.memoryTypeBits;
    import.lastUse = useCount;

    AHardwareBuffer_acquire(decoderAhb);
    import.ahb = AhbPtr(decoderAhb);

    VkResult res = vkCreateImage(g_vk->device, &imgCi, nullptr, &import.image);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkCreateImage (external) failed res=%d externalFormat=0x%llx",
             res, static_cast<unsigned long long>(formatProps.externalFormat));
        return nullptr;
    }

    uint32_t typeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < g_vk->memProps.memoryTypeCount; ++i) {
        if (ahbProps.memoryTypeBits & (1u << i)) {
            typeIndex = i;
            break;
        }
    }
    if (typeIndex == UINT32_MAX) {
        LOGE("stage3.3a-ii: no compatible memory type (memBits=0x%x)", ahbProps.memoryTypeBits);
        destroyDecoderImportLocked(import);
        return nullptr;
    }

    VkMemoryDedicatedAllocateInfo dedicated{
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = nullptr,
        .image = import.image,
        .buffer = VK_NULL_HANDLE,
    };
    VkImportAndroidHardwareBufferInfoANDROID importInfo{
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .pNext = &dedicated,
        .buffer = import.ahb.get(),
    };
    VkMemoryAllocateInfo alloc{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importInfo,
        .allocationSize = ahbProps.allocationSize,
        .memoryTypeIndex = typeIndex,
    };
    res = vkAllocateMemory(g_vk->device, &alloc, nullptr, &import.memory);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkAllocateMemory (AHB import) failed res=%d size=%llu",
             res, static_cast<unsigned long long>(ahbProps.allocationSize));
        destroyDecoderImportLocked(import);
        return nullptr;
    }

    res = vkBindImageMemory(g_vk->device, import.image, import.memory, 0);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkBindImageMemory failed res=%d", res);
        destroyDecoderImportLocked(import);
        return nullptr;
    }

    VkSamplerYcbcrConversionInfo cvtInfoView{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
        .pNext = nullptr,
        .conversion = g_context->ycbcrConversion,
    };
    VkImageViewCreateInfo viewCi{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &cvtInfoView,
        .flags = 0,
        .image = import.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_UNDEFINED,
        .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                       VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    res = vkCreateImageView(g_vk->device, &viewCi, nullptr, &import.view);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.2: vkCreateImageView (decoder ycbcr) failed res=%d", res);
        destroyDecoderImportLocked(import);
        return nullptr;
    }

    g_context->decoderImports.emplace_back(std::move(import));
    DecoderAhbImport& cached = g_context->decoderImports.back();
    if (logImport) {
        LOGI("stage3.3a-ii: decoder AHB import cached key=%p externalFormat=0x%llx "
             "size=%llu memBits=0x%x samplerYcbcrFeatures=0x%x cache=%zu",
             cached.key,
             static_cast<unsigned long long>(cached.externalFormat),
             static_cast<unsigned long long>(cached.allocationSize),
             cached.memoryTypeBits,
             formatProps.formatFeatures,
             g_context->decoderImports.size());
    }
    return &cached;
}

// Frayxel 运行中失败后的兜底：只把真实帧 YUV→呈现格式后直接上屏，避免采集切走后黑屏。
bool dispatchRealOnlyLocked(DecoderAhbImport& decoderImport, const char* tag) {
    if (g_context == nullptr || g_vk == nullptr) {
        return false;
    }
    ContextResources& ctx = *g_context;
    if (ctx.fxAsyncEnabled) {
        // 异步模式下消费线程可能仍在等待/读取 slot0 的 realOutput AHB，或在途命令仍引用
        // slot0 的 dsSets[2]；回退同步真实帧路径前先停止并排空消费线程并释放异步额外资源。
        stopFrayxelAsyncConsumerLocked(ctx);
        releaseFrayxelAsyncExtrasLocked(ctx);
        LOGW("Frayxel async disabled: drained consumer before real-only fallback");
    }
    if (ctx.pipeline == VK_NULL_HANDLE || ctx.dsSets[2] == VK_NULL_HANDLE ||
        ctx.realOutputImage == VK_NULL_HANDLE ||
        (ctx.realUpscaleEnabled &&
         (ctx.realSourceImages[0] == VK_NULL_HANDLE || ctx.realOutputView == VK_NULL_HANDLE))) {
        return false;
    }
    if (!ensureDispatchObjectsLocked()) {
        return false;
    }
    VkDevice device = g_vk->device;
    VkDescriptorImageInfo srcInfo{
        .sampler = VK_NULL_HANDLE,
        .imageView = decoderImport.view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = ctx.dsSets[2],
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &srcInfo,
        .pBufferInfo = nullptr,
        .pTexelBufferView = nullptr,
    };
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

    VkCommandBuffer cmd = ctx.dispatchCmd;
    VkFence fence = ctx.dispatchFence;
    waitAhbReuse(ctx.realOutput.get(), "realOutput");
    vkResetCommandBuffer(cmd, 0);
    vkResetFences(device, 1, &fence);
    VkCommandBufferBeginInfo cmdBi{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    };
    vkBeginCommandBuffer(cmd, &cmdBi);

    VkImageMemoryBarrier barriers[2]{};
    barriers[0] = {};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = 0;
    barriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[0].oldLayout = decoderImport.layoutInitialized
        ? VK_IMAGE_LAYOUT_GENERAL
        : VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    barriers[0].dstQueueFamilyIndex = g_vk->queueFamilyIndex;
    barriers[0].image = decoderImport.image;
    barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    barriers[1] = {};
    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].srcAccessMask = 0;
    barriers[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[1].image = ctx.realUpscaleEnabled ? ctx.realSourceImages[0] : ctx.realOutputImage;
    barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 2, barriers);
    if (!ctx.realUpscaleEnabled && ctx.presentPipeline != VK_NULL_HANDLE) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.presentPipeline);
    } else {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            ctx.pipelineLayout, 0, 1, &ctx.dsSets[2], 0, nullptr);
    const YuvToRgbaPushConstants pc{
        .srcUvScaleX = ctx.srcUvScaleX,
        .srcUvScaleY = ctx.srcUvScaleY,
    };
    vkCmdPushConstants(cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    const uint32_t realYuvWidth = ctx.realUpscaleEnabled ? ctx.streamWidth : ctx.presentWidth;
    const uint32_t realYuvHeight = ctx.realUpscaleEnabled ? ctx.streamHeight : ctx.presentHeight;
    vkCmdDispatch(cmd, (realYuvWidth + 7U) / 8U, (realYuvHeight + 7U) / 8U, 1);
    if (ctx.realUpscaleEnabled && !recordRealFrameUpscaleLocked(cmd, 0)) {
        LOGE("Frayxel fallback: real frame upscale record failed");
        vkEndCommandBuffer(cmd);
        return false;
    }

    VkImageMemoryBarrier release{};
    release.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    release.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    release.dstAccessMask = 0;
    release.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    release.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    release.srcQueueFamilyIndex = g_vk->queueFamilyIndex;
    release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    release.image = decoderImport.image;
    release.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &release);

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        return false;
    }
    VkSubmitInfo si{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    VkResult fallbackSubmitRc = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
        fallbackSubmitRc = vkQueueSubmit(g_vk->queue, 1, &si, fence);
    }
    if (fallbackSubmitRc != VK_SUCCESS) {
        LOGE("Frayxel fallback: vkQueueSubmit failed");
        return false;
    }
    if (vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ULL) != VK_SUCCESS) {
        LOGE("Frayxel fallback: vkWaitForFences failed");
        waitQueueIdleWithTimeout(device, g_vk->queue, 500'000'000ULL,
                                 "real-only fallback wait-fence failure");
        return false;
    }
    decoderImport.layoutInitialized = true;
    ctx.dispatchCount += 1;
    enqueueAhbToPresenterLocked(
        ctx.realOutput.get(), tag != nullptr ? tag : "real-fallback", ctx.dispatchCount, 0);
    return true;
}

// Frayxel 异步双槽提交路径：每帧录制/提交到自己的 slot（input0/1、realOutput0/1 与两套
// 中间帧输出副本），不等待 fence；等待/retire/上采样/入队交给消费线程。
bool dispatchFrayxelAsyncLocked(ContextResources& ctx,
                                DecoderAhbImport& decoderImport,
                                bool logThisFrame,
                                bool bypassFramegen,
                                uint32_t multiplier,
                                uint32_t outputMask,
                                int64_t frameTimestampNs,
                                int64_t frameIntervalNs,
                                int64_t realContentTimestampNs,
                                bool adaptivePacing,
                                bool ptsSlotScheduling,
                                bool catchupBypass,
                                uint32_t interpCount,
                                const std::array<float, FX_MAX_OUTPUTS>& interpPhases,
                                const std::array<int64_t, FX_MAX_OUTPUTS>& interpContentNs) {
    if (g_vk == nullptr || g_vk->device == VK_NULL_HANDLE ||
        ctx.fxAsyncCmds[0] == VK_NULL_HANDLE || ctx.fxAsyncCmds[1] == VK_NULL_HANDLE ||
        ctx.fxAsyncCmds[2] == VK_NULL_HANDLE ||
        ctx.dsSets[0] == VK_NULL_HANDLE || ctx.dsSets[1] == VK_NULL_HANDLE ||
        ctx.dsSets[2] == VK_NULL_HANDLE || ctx.dsSets[3] == VK_NULL_HANDLE ||
        ctx.dsSets[4] == VK_NULL_HANDLE || ctx.dsSets[5] == VK_NULL_HANDLE ||
        ctx.fxFences[0] == VK_NULL_HANDLE || ctx.fxFences[1] == VK_NULL_HANDLE ||
        ctx.fxFences[2] == VK_NULL_HANDLE ||
        ctx.input0Image == VK_NULL_HANDLE || ctx.input1Image == VK_NULL_HANDLE ||
        ctx.input2Image == VK_NULL_HANDLE ||
        ctx.realOutputImage == VK_NULL_HANDLE || ctx.realOutput1Image == VK_NULL_HANDLE ||
        ctx.realOutput2Image == VK_NULL_HANDLE) {
        return false;
    }
    if (!ctx.realUpscaleEnabled) {
        if (ctx.realOutputSlotCount >= 4 &&
            (ctx.realOutput3Image == VK_NULL_HANDLE || ctx.dsSets[6] == VK_NULL_HANDLE)) {
            return false;
        }
        if (ctx.realOutputSlotCount >= 5 &&
            (ctx.realOutput4Image == VK_NULL_HANDLE || ctx.dsSets[7] == VK_NULL_HANDLE)) {
            return false;
        }
        if (ctx.realOutputSlotCount >= 6 &&
            (ctx.realOutput5Image == VK_NULL_HANDLE || ctx.dsSets[8] == VK_NULL_HANDLE)) {
            return false;
        }
    }
    VkDevice device = g_vk->device;
    const auto frameStart = std::chrono::steady_clock::now();

    const uint32_t jobSlot = ctx.fxAsyncNextSlot % static_cast<uint32_t>(kFrayxelAsyncSlots);
    if (ctx.realUpscaleEnabled && ctx.realSourceImages[jobSlot] == VK_NULL_HANDLE) {
        return false;
    }
    {
        std::lock_guard<std::mutex> slotLock(ctx.fxSlotMutex);
        if (ctx.fxSlotInUse[jobSlot]) {
            // 不持 g_contextMutex 等待空槽：consumer 跟不上时直接丢帧，避免阻塞
            // 解码线程和 UI/配置路径对 native 锁的访问。
            const uint32_t drops =
                g_fxSlotBusyDrops.fetch_add(1, std::memory_order_relaxed) + 1;
            if (drops == 1 || drops <= 8 || (drops % 120) == 0) {
                LOGW("Frayxel async: slot %u busy; dropped=%u frames", jobSlot, drops);
            }
            return false;
        }
        ctx.fxSlotInUse[jobSlot] = true;
    }
    // 真实帧输出槽与输入 job slot 解耦：优先选未被 lease 持有的槽位，
    // 避免 jitter buffer 延迟较大时因某个 realOutput AHB 尚未回收而丢掉输入帧。
    uint32_t realOutputIndex = jobSlot;
    bool realSlotReserved = false;
    if (!ctx.realUpscaleEnabled) {
        // 真实帧输出槽按 cursor 轮转；槽位不够时按需动态扩容（上限 ctx.realOutputSlotMax），
        // 仍不足（或扩容失败）才等待回收并最终丢弃本帧。
        const uint32_t realSlotCap = std::clamp(ctx.realOutputSlotMax, 1U, kRealOutputSlots);
        auto tryAcquireReal = [&]() -> uint32_t {
            const uint32_t cnt = std::clamp(ctx.realOutputSlotCount, 1U, kRealOutputSlots);
            return acquireFrayxelRealSlot(ctx, ctx.fxRealOutputNext % cnt);
        };
        uint32_t chosen = tryAcquireReal();
        if (chosen == UINT32_MAX && ctx.realOutputSlotCount < realSlotCap) {
            if (growFrayxelRealOutputSlotsLocked(ctx, ctx.realOutputSlotCount + 1U)) {
                chosen = tryAcquireReal();
            }
        }
        if (chosen == UINT32_MAX) {
            const uint32_t cnt = std::clamp(ctx.realOutputSlotCount, 1U, kRealOutputSlots);
            const uint32_t preferredSlot = ctx.fxRealOutputNext % cnt;
            waitAhbReuseInternal(realOutputAhbFor(ctx, preferredSlot), "realOutput", 2);
            chosen = tryAcquireReal();
        }
        if (chosen == UINT32_MAX && ctx.realOutputSlotCount < realSlotCap) {
            if (growFrayxelRealOutputSlotsLocked(ctx, ctx.realOutputSlotCount + 1U)) {
                chosen = tryAcquireReal();
            }
        }
        if (chosen == UINT32_MAX) {
            static std::atomic<uint64_t> s_reuseDrops{0};
            const uint64_t drops =
                s_reuseDrops.fetch_add(1, std::memory_order_relaxed) + 1;
            if (drops == 1 || drops <= 8 || (drops % 120) == 0) {
                LOGW("Frayxel async: all realOutput slots busy; dropped=%llu frames",
                     static_cast<unsigned long long>(drops));
            }
            ctx.fxAsyncNextSlot =
                (jobSlot + 1U) % static_cast<uint32_t>(kFrayxelAsyncSlots);
            {
                std::lock_guard<std::mutex> slotLock(ctx.fxSlotMutex);
                ctx.fxSlotInUse[jobSlot] = false;
            }
            ctx.fxSlotCv.notify_one();
            return false;
        }
        realOutputIndex = chosen;
        ctx.fxRealOutputNext =
            (chosen + 1U) % std::clamp(ctx.realOutputSlotCount, 1U, kRealOutputSlots);
        realSlotReserved = true;
    }
    auto releaseJobSlot = [&ctx, jobSlot, &realOutputIndex, &realSlotReserved]() {
        if (realSlotReserved) {
            releaseFrayxelRealSlot(ctx, realOutputIndex);
            realSlotReserved = false;
        }
        {
            std::lock_guard<std::mutex> slotLock(ctx.fxSlotMutex);
            ctx.fxSlotInUse[jobSlot] = false;
        }
        ctx.fxSlotCv.notify_one();
    };

    const VkImage inputImage = fxSlotInputImage(ctx, jobSlot);
    const VkImage decoderImage = decoderImport.image;
    const VkImageView decoderView = decoderImport.view;
    const VkImage realOutputImage = fxSlotRealImage(ctx, realOutputIndex);
    const VkDescriptorSet inputDs = fxSlotInputDs(ctx, jobSlot);
    const VkDescriptorSet realDs = fxSlotRealDs(ctx, realOutputIndex);

    VkDescriptorImageInfo srcInfo{
        .sampler = VK_NULL_HANDLE,
        .imageView = decoderView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet writes[2]{};
    writes[0] = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = inputDs,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &srcInfo,
        .pBufferInfo = nullptr,
        .pTexelBufferView = nullptr,
    };
    writes[1] = writes[0];
    writes[1].dstSet = realDs;
    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);

    VkCommandBuffer cmd = ctx.fxAsyncCmds[jobSlot];
    VkFence fence = ctx.fxFences[jobSlot];
    vkResetCommandBuffer(cmd, 0);
    vkResetFences(device, 1, &fence);

    VkCommandBufferBeginInfo cmdBi{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    };
    vkBeginCommandBuffer(cmd, &cmdBi);

    VkImageMemoryBarrier barriers[3 + FX_MAX_OUTPUTS]{};
    uint32_t barrierCount = 0;
    {
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = decoderImport.layoutInitialized
            ? VK_IMAGE_LAYOUT_GENERAL
            : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        b.dstQueueFamilyIndex = g_vk->queueFamilyIndex;
        b.image = decoderImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    {
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask =
            ctx.fxAsyncInputInitialized[jobSlot] ? VK_ACCESS_SHADER_READ_BIT : 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = ctx.fxAsyncInputInitialized[jobSlot]
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = inputImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    {
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ctx.realUpscaleEnabled ? ctx.realSourceImages[jobSlot] : realOutputImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    for (int i = 0; i < FX_MAX_OUTPUTS; ++i) {
        if ((outputMask & (1U << static_cast<uint32_t>(i))) == 0) {
            continue;
        }
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = fxSlotOutImage(ctx, jobSlot, i);
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(cmd,
                         ctx.fxAsyncInputInitialized[jobSlot]
                             ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                             : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         barrierCount, barriers);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            ctx.pipelineLayout, 0, 1, &inputDs,
                            0, nullptr);
    const YuvToRgbaPushConstants pc{
        .srcUvScaleX = ctx.srcUvScaleX,
        .srcUvScaleY = ctx.srcUvScaleY,
    };
    vkCmdPushConstants(cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                       0, sizeof(pc), &pc);
    const uint32_t fgGx = (ctx.width + 7U) / 8U;
    const uint32_t fgGy = (ctx.height + 7U) / 8U;
    vkCmdDispatch(cmd, fgGx, fgGy, 1);

    if (!ctx.realUpscaleEnabled && ctx.presentPipeline != VK_NULL_HANDLE) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.presentPipeline);
    } else if (ctx.realUpscaleEnabled) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            ctx.pipelineLayout, 0, 1, &realDs,
                            0, nullptr);
    const uint32_t realYuvWidth = ctx.realUpscaleEnabled ? ctx.streamWidth : ctx.presentWidth;
    const uint32_t realYuvHeight = ctx.realUpscaleEnabled ? ctx.streamHeight : ctx.presentHeight;
    vkCmdDispatch(cmd, (realYuvWidth + 7U) / 8U, (realYuvHeight + 7U) / 8U, 1);

    VkImageMemoryBarrier readBarrier{};
    readBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    readBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    readBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    readBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    readBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    readBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    readBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    readBarrier.image = inputImage;
    readBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         1, &readBarrier);

    FxRtInputVk fxIn{};
    fxIn.structSize = sizeof(fxIn);
    fxIn.flags = ctx.fxNeedReset ? FXRT_RESET_BEFORE : 0u;
    fxIn.multiplier = outputMask != 0 ? multiplier : 2u;
    fxIn.outputMask = outputMask;
    fxIn.frameId = ++ctx.fxFrameId;
    fxIn.timestampNs = 0;
    fxIn.slot = jobSlot;
    fxIn.width = static_cast<uint32_t>(ctx.fxWidth);
    fxIn.height = static_cast<uint32_t>(ctx.fxHeight);
    fxIn.format = ctx.fxFormat;
    fxIn.commands = cmd;
    fxIn.current = inputImage;
    for (uint32_t i = 0; i < FX_MAX_OUTPUTS; ++i) {
        if (outputMask & (1U << i)) {
            fxIn.outputs[i] = fxSlotOutImage(ctx, jobSlot, i);
        }
    }
    FxRtResult fxResult{};
    fxResult.structSize = sizeof(fxResult);
    int32_t recordRc = FXRT_OK;
    if (adaptivePacing) {
        FxRtPhases phases{};
        phases.count = std::min<uint32_t>(interpCount, FX_MAX_OUTPUTS);
        for (uint32_t i = 0; i < phases.count; ++i) {
            phases.times[i] = interpPhases[i];
        }
        fxIn.multiplier = 0;
        fxIn.outputMask = 0;
        std::lock_guard<std::mutex> apiLock(ctx.fxApiMutex);
        recordRc = fxRecordPhasesVulkan(ctx.fxStream, &fxIn, &phases, &fxResult);
    } else {
        std::lock_guard<std::mutex> apiLock(ctx.fxApiMutex);
        recordRc = ctx.fxApi.record(ctx.fxStream, &fxIn, &fxResult);
    }
    bool staged = false;
    uint32_t validMask = 0;
    if (recordRc == FXRT_OK || recordRc == FXRT_WARMUP || recordRc == FXRT_HISTORY_ONLY) {
        staged = true;
        if (recordRc == FXRT_OK) {
            validMask = fxResult.validMask & outputMask;
        }
    } else {
        static int s_frayxelRecordErrors = 0;
        if (s_frayxelRecordErrors++ < 8) {
            LOGE("Frayxel async record failed rc=%d err=%s", recordRc,
                 ctx.fxApi.lastError != nullptr ? ctx.fxApi.lastError() : "");
        }
        if (recordRc == FXRT_INVALID || recordRc == FXRT_UNSUPPORTED ||
            recordRc == FXRT_DEVICE_LOST) {
            ctx.fxDisabled.store(true, std::memory_order_release);
            // 当前 command buffer 处于 recording 状态且未提交，回退路径会释放异步
            // command buffer，先重置回 initial 状态再交给 releaseFrayxelAsyncExtrasLocked。
            vkResetCommandBuffer(cmd, 0);
            releaseJobSlot();
            return dispatchRealOnlyLocked(decoderImport, "real-fallback");
        }
    }

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        if (staged) {
            std::lock_guard<std::mutex> apiLock(ctx.fxApiMutex);
            ctx.fxApi.cancel(ctx.fxStream, jobSlot);
        }
        LOGE("Frayxel async: vkEndCommandBuffer failed");
        releaseJobSlot();
        return false;
    }

    VkSubmitInfo si{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    VkResult submitRc = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
        submitRc = vkQueueSubmit(g_vk->queue, 1, &si, fence);
    }
    if (submitRc != VK_SUCCESS) {
        if (staged) {
            std::lock_guard<std::mutex> apiLock(ctx.fxApiMutex);
            ctx.fxApi.cancel(ctx.fxStream, jobSlot);
        }
        LOGE("Frayxel async: vkQueueSubmit failed res=%d", submitRc);
        if (submitRc == VK_ERROR_DEVICE_LOST) {
            ctx.fxDisabled.store(true, std::memory_order_release);
        }
        releaseJobSlot();
        return false;
    }
    bool submittedOk = false;
    if (staged) {
        std::lock_guard<std::mutex> apiLock(ctx.fxApiMutex);
        const int32_t submittedRc = ctx.fxApi.submitted(ctx.fxStream, jobSlot, fence);
        if (submittedRc == FXRT_OK) {
            submittedOk = true;
        } else {
            static int s_frayxelSubmittedErrors = 0;
            if (s_frayxelSubmittedErrors++ < 8) {
                LOGE("Frayxel async submitted failed rc=%d err=%s", submittedRc,
                     ctx.fxApi.lastError != nullptr ? ctx.fxApi.lastError() : "");
            }
            // 录制已随 vkQueueSubmit 提交过，不能再调用 cancel()（仅限未提交录制）。
            // 后续消费线程仍会等待 fence 并呈现真实帧，下一帧起走真实帧兜底。
            ctx.fxDisabled.store(true, std::memory_order_release);
        }
    }

    ctx.dispatchCount += 1;
    const uint64_t sourceFrame = ctx.dispatchCount;
    ctx.fxAsyncInputInitialized[jobSlot] = true;
    if (staged) {
        ctx.fxNeedReset = false;
    }
    ctx.fxAsyncNextSlot = (jobSlot + 1U) % static_cast<uint32_t>(kFrayxelAsyncSlots);
    if (ctx.realUpscaleEnabled && ctx.realOutputSlotCount > 1U) {
        realOutputIndex = ctx.fxRealOutputNext % ctx.realOutputSlotCount;
        ctx.fxRealOutputNext = (realOutputIndex + 1U) % ctx.realOutputSlotCount;
    }
    decoderImport.layoutInitialized = true;
    if (g_adaptive.interpSuppressFrames > 0) {
        g_adaptive.interpSuppressFrames -= 1;
    }
    try {
        std::lock_guard<std::mutex> lock(ctx.fxJobMutex);
        ctx.fxJobs.push_back(FrayxelAsyncJob{
            .slot = jobSlot,
            .realOutputIndex = realOutputIndex,
            .validMask = validMask,
            .multiplier = multiplier,
            .sourceFrame = sourceFrame,
            .frameTimestampNs = frameTimestampNs,
            .frameIntervalNs = frameIntervalNs,
            .realContentTimestampNs = realContentTimestampNs,
            .staged = staged && submittedOk,
            .submittedOk = submittedOk,
            .bypassFramegen = bypassFramegen,
            .logThisFrame = logThisFrame,
            .adaptivePacing = adaptivePacing,
            .ptsSlotScheduling = ptsSlotScheduling,
            .catchupBypass = catchupBypass,
            .interpPhases = interpPhases,
            .interpContentNs = interpContentNs,
        });
    } catch (const std::exception& e) {
        // 命令已提交但无法入队交给消费线程：等待 fence、retire 并释放 slot 后回退同步。
        LOGE("Frayxel async: job queue push failed: %s", e.what());
        if (fence != VK_NULL_HANDLE) {
            const VkResult waitRc =
                vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ULL);
            if (waitRc == VK_SUCCESS && staged && submittedOk && ctx.fxStream != nullptr) {
                std::lock_guard<std::mutex> apiLock(ctx.fxApiMutex);
                ctx.fxApi.retire(ctx.fxStream, jobSlot);
            }
        }
        ctx.fxDisabled.store(true, std::memory_order_release);
        releaseJobSlot();
        return false;
    }
    ctx.fxJobCv.notify_one();

    const int64_t totalMs = elapsedMs(frameStart, std::chrono::steady_clock::now());
    if (logThisFrame || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
        size_t queueDepth = 0;
        {
            std::lock_guard<std::mutex> lock(ctx.fxJobMutex);
            queueDepth = ctx.fxJobs.size();
        }
        LOGI("Frayxel async dispatch count=%llu slot=%u total=%lldms mult=%u mask=%#x valid=%#x "
             "bypass=%d disabled=%d mode=%d queued=%zu busyDrops=%u",
             static_cast<unsigned long long>(sourceFrame), jobSlot,
             static_cast<long long>(totalMs),
             multiplier, outputMask, validMask,
             static_cast<int>(bypassFramegen),
             static_cast<int>(ctx.fxDisabled.load(std::memory_order_acquire)),
             ctx.fxMode, queueDepth,
             g_fxSlotBusyDrops.load(std::memory_order_relaxed));
    }
    return true;
}

// Frayxel engine path: YUV→RGBA into input0, real frame into realOutput, then record
// Frayxel in the same command buffer (current in SHADER_READ_ONLY, outputs in GENERAL).
// One record can produce up to five intermediates (2×～6×).
bool dispatchFrayxelLocked(DecoderAhbImport& decoderImport,
                           int64_t timestampNs, float observedInputFps) {
    if (g_context == nullptr || g_vk == nullptr) {
        return false;
    }
    ContextResources& ctx = *g_context;
    if (ctx.fxStream == nullptr || !ctx.fxApiReady ||
        ctx.fxDisabled.load(std::memory_order_acquire)) {
        return dispatchRealOnlyLocked(decoderImport, "real-fallback");
    }
    if (ctx.pipeline == VK_NULL_HANDLE ||
        ctx.dsSets[0] == VK_NULL_HANDLE ||
        ctx.dsSets[2] == VK_NULL_HANDLE ||
        ctx.input0Image == VK_NULL_HANDLE ||
        ctx.realOutputImage == VK_NULL_HANDLE ||
        (ctx.realUpscaleEnabled &&
         (ctx.realSourceImages[0] == VK_NULL_HANDLE || ctx.realOutputView == VK_NULL_HANDLE))) {
        return false;
    }
    {
        // 与异步消费线程的 retire 调用串行化，避免并发重绑 Frayxel host 分发表。
        std::lock_guard<std::mutex> apiLock(ctx.fxApiMutex);
        if (!bindFrayxelHostLocked()) {
            LOGE("Frayxel: Vulkan host dispatch table bind failed on render thread");
            ctx.fxDisabled.store(true, std::memory_order_release);
            return false;
        }
    }
    if (!ensureDispatchObjectsLocked()) {
        return false;
    }

    VkDevice device = g_vk->device;
    const auto frameStart = std::chrono::steady_clock::now();
    // 部分串流/解码路径的 Image timestamp 为 0，此时用单调到达时钟兜底，
    // 避免 inputEma/平滑间隔一直为 0 导致信用始终不产出插帧。
    const int64_t effectiveTimestampNs =
        timestampNs > 0
            ? timestampNs
            : static_cast<int64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      frameStart.time_since_epoch()).count());
    const uint64_t nextDispatchCount = ctx.dispatchCount + 1;
    const bool logThisFrame = (nextDispatchCount == 1 || (nextDispatchCount % 60) == 0);
    const int64_t prevTimestampNs = g_adaptive.lastTimestampNs;
    // 用连续输入 PTS 间隔的中位数维护稳定输入周期：被 worker 替换/跳过的帧
    // 会产生 2×/3× 间隔或 <4ms 的补帧间隔，中位数可以忽略这些异常样本。
    if (effectiveTimestampNs > 0 && prevTimestampNs > 0 &&
        effectiveTimestampNs > prevTimestampNs) {
        const int64_t gapNs = effectiveTimestampNs - prevTimestampNs;
        if (gapNs >= 4'000'000LL && gapNs <= 100'000'000LL) {
            constexpr uint32_t kSamples = ContextResources::kPacingGapSamples;
            ctx.pacingGapRing[ctx.pacingGapNext] = gapNs;
            ctx.pacingGapNext = (ctx.pacingGapNext + 1u) % kSamples;
            if (ctx.pacingGapCount < kSamples) {
                ctx.pacingGapCount += 1u;
            }
            int64_t sorted[kSamples]{};
            std::copy(ctx.pacingGapRing, ctx.pacingGapRing + ctx.pacingGapCount, sorted);
            std::sort(sorted, sorted + ctx.pacingGapCount);
            uint32_t from = 0;
            uint32_t to = ctx.pacingGapCount;
            if (ctx.pacingGapCount >= 8u) {
                from = 2u;
                to = ctx.pacingGapCount - 2u;
            }
            int64_t sum = 0;
            for (uint32_t i = from; i < to; ++i) {
                sum += sorted[i];
            }
            if (to > from) {
                ctx.pacingIntervalNs = sum / static_cast<int64_t>(to - from);
            }
        }
    }
    const bool bypassFramegen =
        shouldBypassFramegenLocked(effectiveTimestampNs, observedInputFps, logThisFrame);

    const bool adaptivePtsCapable =
        g_adaptivePtsEnabled.load(std::memory_order_acquire) &&
        (ctx.fxCapFlags & FXRT_CAP_PHASES) != 0;
    // 自适应 PTS 模式下高输入旁路不再无条件抑制全部插帧：正常 120fps 输入时网格
    // 本来就不会产出插帧；仅当源端/网络偶发缺 1~2 帧导致网格跨 2/3 格
    // （plan.interpCount<=2）时补帧，保持目标 120Hz 输出均匀；更大断档不跨多格插帧，
    // 避免高输入旁路生成 3~5 帧拖影/GPU 尖峰。设备受限 cooldown 仍保持真实帧旁路。
    const bool highInputAdaptivePlan =
        adaptivePtsCapable && g_adaptive.highInputBypass &&
        g_adaptive.slowCooldownFrames == 0;
    double inputGapMs = 0.0;
    bool cadenceBreak = false;
    if (!adaptivePtsCapable && effectiveTimestampNs > 0 && prevTimestampNs > 0 &&
        effectiveTimestampNs > prevTimestampNs) {
        inputGapMs = static_cast<double>(effectiveTimestampNs - prevTimestampNs) / 1'000'000.0;
        const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
        if (targetFps >= 100) {
            const bool allowHighInputBypass = g_allowHighInputBypass.load(std::memory_order_acquire);
            const double expectedSourceFps = allowHighInputBypass
                ? static_cast<double>(targetFps)
                : std::max(30.0, static_cast<double>(targetFps) * 0.5);
            const double expectedGapMs = 1000.0 / expectedSourceFps;
            const double autoBreakGapMs = allowHighInputBypass
                ? std::max(90.0, expectedGapMs * 10.0)
                : std::max(60.0, expectedGapMs * 3.5);
            const int32_t configuredBreakMs = std::max(0, g_cadenceBreakMs.load(std::memory_order_acquire));
            const double breakGapMs = std::max(autoBreakGapMs, static_cast<double>(configuredBreakMs));
            cadenceBreak = inputGapMs > breakGapMs;
        }
    }
    if (cadenceBreak) {
        if (g_allowHighInputBypass.load(std::memory_order_acquire) &&
            g_adaptive.highInputBypass) {
            g_adaptive.highInputBypass = false;
            g_adaptive.highInputFrames = 0;
            g_adaptive.lowInputFrames = 0;
            LOGI("Frayxel adaptive exit high-input bypass on cadence gap=%.2fms inputEma=%.1f",
                 inputGapMs, g_adaptive.inputFpsEma);
        }
        g_adaptive.cadenceBreakFrames += 1;
        const bool allowHighInputBypass = g_allowHighInputBypass.load(std::memory_order_acquire);
        g_adaptive.interpSuppressFrames = std::max(
            g_adaptive.interpSuppressFrames,
            allowHighInputBypass ? 1U : kCadenceRecoverySuppressFrames);
        g_statsMode.store(kModeCadenceRecover, std::memory_order_release);
        if (!allowHighInputBypass || inputGapMs >= 140.0) {
            clearPresenterQueue("cadence");
        }
        ctx.fxNeedReset = true;
        ctx.fxOutputCredit = 0.0;
        ctx.fxSmoothedIntervalMs = 0.0;
        // 输入节奏断裂时保留统一输出网格的锚点与刻度状态，仅本帧抑制插帧；
        // 被抑制帧仍按网格时间戳上屏，下一帧沿用同一网格继续，避免重锚造成相位跳变。
        if (g_adaptive.cadenceBreakFrames == 1 ||
            (g_adaptive.cadenceBreakFrames % 60) == 0 ||
            logThisFrame) {
            LOGW("Frayxel cadence break suppress interp gap=%.2fms count=%u recover=%u inputEma=%.1f",
                 inputGapMs, g_adaptive.cadenceBreakFrames,
                 g_adaptive.interpSuppressFrames, g_adaptive.inputFpsEma);
        }
    } else {
        g_adaptive.cadenceBreakFrames = 0;
    }

    bool suppressInterp =
        (bypassFramegen && !highInputAdaptivePlan) ||
        g_adaptive.interpSuppressFrames > 0;
    const uint32_t configuredMultiplier =
        static_cast<uint32_t>(std::clamp(ctx.fxMultiplier, 2, 6));
    if (inputGapMs > 1.0 && inputGapMs < 250.0) {
        ctx.fxSmoothedIntervalMs = ctx.fxSmoothedIntervalMs > 0.0
            ? (ctx.fxSmoothedIntervalMs * 0.75) + (inputGapMs * 0.25)
            : inputGapMs;
    } else if (g_adaptive.inputFpsEma > 1.0) {
        const double emaMs = 1000.0 / g_adaptive.inputFpsEma;
        ctx.fxSmoothedIntervalMs = ctx.fxSmoothedIntervalMs > 0.0
            ? (ctx.fxSmoothedIntervalMs * 0.75) + (emaMs * 0.25)
            : emaMs;
    }
    // 参考 peanuts-native 的 lsfg_pacer：用信用累积按目标输出帧率分配每对输入的生成帧数，
    // 支持 60→144Hz 这类非整数倍目标帧率，同时在设备受限降频时自然退回少生成或不生成。
    const int32_t targetFpsNow = g_outputFrameRate.load(std::memory_order_acquire);
    const int64_t arrivalNowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        frameStart.time_since_epoch()).count();
    const int32_t bufferFrames = std::clamp(
        g_inputJitterBufferFrames.load(std::memory_order_acquire), 0, 2);
    const int64_t targetPeriodNs = targetFpsNow >= 30
        ? std::max<int64_t>(1, 1'000'000'000LL / std::clamp(targetFpsNow, 30, 240))
        : 0;
    // 排期、burstLead、固定延迟和抖动期望统一使用稳定中位间隔；
    // 旧的 fxSmoothedIntervalMs 会被跳帧/重同步污染（例如 25ms 漂到 32~100ms），
    // 导致输出目标被排到 100ms 之后，占满 AHB 池并阻塞采集线程。
    int64_t inputIntervalNs = ctx.pacingIntervalNs > 0
        ? ctx.pacingIntervalNs
        : (ctx.fxSmoothedIntervalMs > 1.0
               ? static_cast<int64_t>(std::llround(ctx.fxSmoothedIntervalMs * 1'000'000.0))
               : 33'333'333LL);
    inputIntervalNs = std::clamp<int64_t>(inputIntervalNs, 4'000'000LL, 100'000'000LL);
    const int32_t pacingModeNow =
        g_framegenPacingMode.load(std::memory_order_acquire) == 1 ? 1 : 0;
    const uint64_t pacingConfigGenNow =
        g_pacingConfigGeneration.load(std::memory_order_acquire);
    if (ctx.pacingConfigGeneration != pacingConfigGenNow) {
        ctx.pacingConfigGeneration = pacingConfigGenNow;
        ctx.pacingJitterSamples.clear();
        ctx.pacingJitterLastArrivalNs = 0;
        ctx.pacingJitterLastComputeNs = 0;
        ctx.pacingJitterDelayNs = 0;
    }
    int64_t pacingDelayNs = 0;
    if (pacingModeNow == 1) {
        // 动态延迟：最近窗口内的输入到达抖动样本，按分位值计算并受最大延迟封顶。
        if (ctx.pacingJitterLastArrivalNs > 0 &&
            arrivalNowNs > ctx.pacingJitterLastArrivalNs) {
            const int64_t arrivalGapNs =
                arrivalNowNs - ctx.pacingJitterLastArrivalNs;
            if (arrivalGapNs > 1'000'000LL && arrivalGapNs < 500'000'000LL) {
                const int64_t expectedNs =
                    std::max<int64_t>(4'000'000LL, inputIntervalNs);
                // 只统计“晚到”抖动：worker 消化积压时的补帧短间隔不代表需要增加缓冲，
                // 否则动态延迟会吸收自造的调度抖动并不断放大。
                const int64_t lateNs =
                    arrivalGapNs > expectedNs ? arrivalGapNs - expectedNs : 0;
                ctx.pacingJitterSamples.push_back(
                    ContextResources::ArrivalJitterSample{
                        arrivalNowNs, lateNs});
            }
        }
        ctx.pacingJitterLastArrivalNs = arrivalNowNs;
        const int32_t windowSec = std::clamp(
            g_dynamicJitterWindowSec.load(std::memory_order_acquire), 0, 300);
        const int32_t percentile = std::clamp(
            g_dynamicJitterPercentile.load(std::memory_order_acquire), 0, 100);
        const int64_t maxDelayNs =
            static_cast<int64_t>(std::clamp(
                g_dynamicJitterMaxDelayMs.load(std::memory_order_acquire), 0, 1000)) *
            1'000'000LL;
        if (windowSec <= 0) {
            ctx.pacingJitterSamples.clear();
            ctx.pacingJitterDelayNs = 0;
            ctx.pacingJitterLastComputeNs = arrivalNowNs;
        } else {
            const int64_t windowNs =
                static_cast<int64_t>(windowSec) * 1'000'000'000LL;
            const int64_t windowStartNs = arrivalNowNs - windowNs;
            while (!ctx.pacingJitterSamples.empty() &&
                   ctx.pacingJitterSamples.front().atNs < windowStartNs) {
                ctx.pacingJitterSamples.pop_front();
            }
            if (ctx.pacingJitterLastComputeNs <= 0 ||
                arrivalNowNs - ctx.pacingJitterLastComputeNs >= 50'000'000LL ||
                ctx.pacingJitterLastComputeNs > arrivalNowNs) {
                ctx.pacingJitterLastComputeNs = arrivalNowNs;
                int64_t delayNs = 0;
                if (!ctx.pacingJitterSamples.empty()) {
                    std::vector<int64_t> values;
                    values.reserve(ctx.pacingJitterSamples.size());
                    for (const auto& sample : ctx.pacingJitterSamples) {
                        values.push_back(sample.jitterNs);
                    }
                    const size_t count = values.size();
                    size_t index = 0;
                    if (percentile >= 100) {
                        index = count - 1;
                    } else if (percentile > 0) {
                        const size_t rank =
                            (static_cast<size_t>(percentile) * count + 99U) / 100U;
                        index = rank > 0 ? rank - 1 : 0;
                    }
                    if (index >= count) {
                        index = count - 1;
                    }
                    std::nth_element(
                        values.begin(), values.begin() + static_cast<std::ptrdiff_t>(index),
                        values.end());
                    delayNs = values[index];
                }
                delayNs = std::clamp<int64_t>(delayNs, 0, maxDelayNs);
                if (delayNs != ctx.pacingJitterDelayNs) {
                    LOGI("stage3.3d: dynamic pacing delay %.2f -> %.2fms "
                         "(window=%ds percentile=%d max=%.2fms samples=%zu)",
                         static_cast<double>(ctx.pacingJitterDelayNs) / 1e6,
                         static_cast<double>(delayNs) / 1e6,
                         windowSec, percentile,
                         static_cast<double>(maxDelayNs) / 1e6,
                         ctx.pacingJitterSamples.size());
                }
                ctx.pacingJitterDelayNs = delayNs;
            }
        }
        pacingDelayNs = std::clamp<int64_t>(
            ctx.pacingJitterDelayNs, 0, maxDelayNs);
    } else {
        ctx.pacingJitterSamples.clear();
        ctx.pacingJitterLastArrivalNs = 0;
        ctx.pacingJitterLastComputeNs = 0;
        ctx.pacingJitterDelayNs = 0;
        pacingDelayNs =
            bufferFrames > 0 ? static_cast<int64_t>(bufferFrames) * inputIntervalNs : 0;
    }
    // 注意：pacingDelayNs 会在算出本帧 generations 后按 AHB 池回收周期再限幅，
    // 最终生效值稍后统一写入 g_outputPacingDelayNs / g_inputJitterBuffer*。

    // 断流后瞬间到达大量堆积帧（例如 1s 收不到数据、随后瞬间收到 1s 的数据帧）：
    // 映射内容时间落后当前到达时间超过阈值后进入追赶模式，暂停插帧并按最早可呈现
    // vsync 直接消费真实帧（同槽保留最新），直到积压回落到正常延迟再恢复插帧。
    const int64_t catchupLagNs = arrivalNowNs - effectiveTimestampNs;
    const int64_t catchupEnterLagNs =
        std::max<int64_t>(120'000'000LL, inputIntervalNs * 3);
    const int64_t catchupExitLagNs = std::max<int64_t>(
        12'000'000LL, std::min<int64_t>(25'000'000LL, inputIntervalNs / 2));
    if (!ctx.inputCatchupActive) {
        if (effectiveTimestampNs > 0 && catchupLagNs > catchupEnterLagNs) {
            ctx.inputCatchupActive = true;
            ctx.inputCatchupFrames = 0;
            LOGW("Frayxel catchup enter lag=%.2fms threshold=%.2fms "
                 "contentTs=%lld arrival=%lld buffer=%d",
                 static_cast<double>(catchupLagNs) / 1e6,
                 static_cast<double>(catchupEnterLagNs) / 1e6,
                 static_cast<long long>(effectiveTimestampNs),
                 static_cast<long long>(arrivalNowNs),
                 bufferFrames);
        }
    } else if (catchupLagNs <= catchupExitLagNs) {
        LOGW("Frayxel catchup exit lag=%.2fms frames=%llu threshold=%.2fms "
             "contentTs=%lld arrival=%lld",
             static_cast<double>(catchupLagNs) / 1e6,
             static_cast<unsigned long long>(ctx.inputCatchupFrames),
             static_cast<double>(catchupExitLagNs) / 1e6,
             static_cast<long long>(effectiveTimestampNs),
             static_cast<long long>(arrivalNowNs));
        ctx.inputCatchupActive = false;
    }
    const bool catchupBypass = ctx.inputCatchupActive;
    if (catchupBypass) {
        ctx.inputCatchupFrames += 1;
        suppressInterp = true;
        g_statsMode.store(kModeCatchup, std::memory_order_release);
    }
    // 只有断流追赶模式走“立即上屏”旁路；高输入旁路（例如串流 120fps + 自适应目标 120fps）
    // 虽然抑制插帧，但真实帧仍走插帧的 PTS 网格/锚点/节奏延迟与迟到平移逻辑，
    // 由内容时间轴而非网络到达时刻决定上屏 vsync，对抗网络抖动。旧锚点前瞻已由
    // 动态内容预算与 capOutputPtsBaseOffsetNs 钳制到 realOutput 池可承受范围。
    const bool catchupImmediate = catchupBypass;

    // 异步提交失败（slot busy / realOutput 全忙丢帧）时回滚网格与上一帧时间戳，
    // 否则被丢弃的帧仍推进了网格 tick 和 lastTimestampNs：下一帧的 Frayxel 相位会按
    // “只隔 1 帧”计算，但 Frayxel 实际拿到的是跨越 2 帧的输入，插帧位置错位表现为拖影。
    const int64_t savedGridLastNs = ctx.adaptivePtsLastNs;
    const int64_t savedGridAnchorNs = ctx.adaptivePtsAnchorNs;
    const int64_t savedGridLastTick = ctx.adaptivePtsLastTick;
    const int32_t savedGridTargetFps = ctx.adaptivePtsTargetFps;
    const double savedOutputCredit = ctx.fxOutputCredit;

    bool adaptiveResync = false;
    const char* resyncReason = "";
    if (adaptivePtsCapable && !suppressInterp && !highInputAdaptivePlan &&
        targetFpsNow >= 30) {
        // 自适应重同步只看映射内容时间间隔或输出积压；网络/调度导致的到达迟到
        // 由 assignOutputPtsSlotDue 的迟到时间轴平移吸收，不再按到达间隔清队列重锚。
        const int64_t contentGapNs =
            (prevTimestampNs > 0 && effectiveTimestampNs > prevTimestampNs)
                ? (effectiveTimestampNs - prevTimestampNs)
                : 0;
        if (ctx.adaptiveContentGapEmaNs <= 0.0) {
            ctx.adaptiveContentGapEmaNs = static_cast<double>(inputIntervalNs);
        }
        const int64_t emaGapNs = std::max<int64_t>(
            4'000'000LL,
            static_cast<int64_t>(std::llround(ctx.adaptiveContentGapEmaNs)));
        const int64_t excessGapNs = std::max<int64_t>(0, contentGapNs - emaGapNs);
        // 内容间隔容差与节奏延迟无关（旧公式把 pacingDelay 加进 gapBudget，导致 d0 预算只有
        // 18.75ms：40fps 丢一帧 gap=50ms、excess=25ms 就频繁 content-gap resync；d1/d2 反而
        // 因为延迟数值大而碰巧容忍）。单帧丢失由统一网格的插帧填充即可，不应清队列重锚；
        // 这里允许约 2.5×正常输入间隔的 gap（40fps 下 62.5ms，可容忍 1 帧丢失及时间戳抖动），
        // 连续丢 2 帧（75ms）或更长断档才走 resync 抑制跨大间隔的插帧。
        const int64_t gapBudgetNs = std::max<int64_t>(
            2 * targetPeriodNs, emaGapNs * 5 / 2);
        const int64_t hardGapNs = std::max<int64_t>(250'000'000LL, emaGapNs * 4);
        const int64_t outPeriodForBudgetNs =
            targetPeriodNs > 0 ? targetPeriodNs : 8'333'333LL;
        const uint32_t maxGenerationCapacityForBudget = std::clamp<uint32_t>(
            configuredMultiplier - 1U, 1U, static_cast<uint32_t>(FX_MAX_OUTPUTS));
        const uint32_t expectedGenerationsForBudget = static_cast<uint32_t>(
            std::clamp<int64_t>(
                std::llround(static_cast<double>(inputIntervalNs) /
                             static_cast<double>(outPeriodForBudgetNs)) - 1,
                0, static_cast<int64_t>(maxGenerationCapacityForBudget)));
        const int64_t productionLeadForBudgetNs = expectedGenerationsForBudget > 0U
            ? 12'000'000LL + 3'000'000LL * static_cast<int64_t>(expectedGenerationsForBudget)
            : 2'000'000LL;
        const int64_t burstLeadForBudgetNs =
            static_cast<int64_t>(expectedGenerationsForBudget) * outPeriodForBudgetNs +
            productionLeadForBudgetNs;
        const int64_t phaseBacklogExcessNs = outputPhaseBacklogExcessNs(
            arrivalNowNs, pacingDelayNs, targetFpsNow, targetPeriodNs);
        const int64_t ptsBacklogExcessNs = outputPtsBacklogExcessNs(
            arrivalNowNs, pacingDelayNs + burstLeadForBudgetNs);
        const int64_t backlogExcessNs = std::max(phaseBacklogExcessNs, ptsBacklogExcessNs);
        const int64_t backlogBudgetNs = 2 * targetPeriodNs;
        const bool cooldownOk = arrivalNowNs >= ctx.adaptiveResyncCooldownUntilNs;
        if (excessGapNs > gapBudgetNs && cooldownOk) {
            adaptiveResync = true;
            resyncReason = "content-gap";
        } else if (backlogExcessNs > backlogBudgetNs && cooldownOk) {
            adaptiveResync = true;
            resyncReason = "output-backlog";
        } else if (contentGapNs > hardGapNs) {
            adaptiveResync = true;
            resyncReason = "hard-content-gap";
        }
        // EMA 用鲁棒更新：接近正常 cadence 的变化（含 fps 缓慢切换）按 0.2 跟踪；
        // 丢帧造成的 2×/3× 离群 gap 只用 0.05 慢速吸收，避免偶发丢帧把 ema 拉大后
        // 让后续真正的大断档更难触发 resync；即使本帧 resync 也继续学习真实内容节奏。
        if (contentGapNs > 1'000'000LL && contentGapNs < 250'000'000LL) {
            const double ratio =
                static_cast<double>(contentGapNs) / static_cast<double>(emaGapNs);
            const double alpha = (ratio > 1.5 || ratio < 0.67) ? 0.05 : 0.2;
            ctx.adaptiveContentGapEmaNs =
                ctx.adaptiveContentGapEmaNs * (1.0 - alpha) +
                static_cast<double>(contentGapNs) * alpha;
        }
        if (adaptiveResync) {
            ctx.adaptiveResyncCooldownUntilNs = arrivalNowNs + 400'000'000LL;
            clearPresenterQueue("adaptive-resync");
            g_adaptiveResyncDropBeforeFrame.store(
                ctx.dispatchCount + 1, std::memory_order_release);
            ctx.adaptivePtsLastNs = 0;
            ctx.adaptivePtsAnchorNs = 0;
            ctx.adaptivePtsLastTick = 0;
            ctx.adaptivePtsTargetFps = 0;
            resetOutputPhaseClockForResync();
            LOGW("Frayxel adaptive resync reason=%s contentGap=%.2fms ema=%.2fms "
                 "excess=%.2fms budget=%.2fms backlog=%.2fms buffer=%d pacingDelay=%.2fms",
                 resyncReason,
                 static_cast<double>(contentGapNs) / 1'000'000.0,
                 static_cast<double>(emaGapNs) / 1'000'000.0,
                 static_cast<double>(excessGapNs) / 1'000'000.0,
                 static_cast<double>(gapBudgetNs) / 1'000'000.0,
                 static_cast<double>(backlogExcessNs) / 1'000'000.0,
                 bufferFrames,
                 static_cast<double>(pacingDelayNs) / 1'000'000.0);
        }
    } else {
        ctx.adaptiveContentGapEmaNs = 0.0;
    }

    const bool haveIntervalEstimate =
        ctx.pacingIntervalNs > 0 || ctx.fxSmoothedIntervalMs > 0.0;
    const bool presentRealFirstMode =
        g_presentMode.load(std::memory_order_acquire) == 1;
    // 固定倍率与自适应都走统一输出网格（仅在非 real-first 旧呈现模式下保留原比例插帧）：
    // 输入 PTS 抖动（实测 40fps 为 22/28ms 交替）会被真实帧吸附到最近的 120Hz 刻度，
    // 插帧也落在同一网格刻度上，输出槽位严格递增，不会产生同槽丢弃或跳槽。
    const bool fixedGridMode = !adaptivePtsCapable &&
        targetFpsNow >= 30 && !presentRealFirstMode && haveIntervalEstimate;
    const bool gridPacingMode = adaptivePtsCapable || fixedGridMode;
    bool adaptivePacing = false;
    bool gridPlanActive = false;
    AdaptivePtsPlan adaptivePlan{};
    if (gridPacingMode && targetFpsNow >= 30 && effectiveTimestampNs > 0) {
        const uint32_t maxInterps = static_cast<uint32_t>(
            std::clamp(ctx.fxInterpCapacity, 1, static_cast<int32_t>(FX_MAX_OUTPUTS)));
        adaptivePlan = buildAdaptivePtsPlan(
            ctx.adaptivePtsLastNs, ctx.adaptivePtsAnchorNs,
            ctx.adaptivePtsLastTick, ctx.adaptivePtsTargetFps,
            effectiveTimestampNs, targetFpsNow, maxInterps);
        gridPlanActive = true;
        // 被抑制帧（cadence 恢复/高输入旁路）仍推进网格刻度并取网格时间戳，
        // 只是不生成插帧；这样重置前后输出内容时间轴不会跳到原始 PTS 上。
        adaptivePacing = !suppressInterp;
        ctx.fxOutputCredit = 0.0;
    } else if (gridPacingMode) {
        ctx.adaptivePtsLastNs = 0;
        ctx.adaptivePtsAnchorNs = 0;
        ctx.adaptivePtsLastTick = 0;
        ctx.adaptivePtsTargetFps = 0;
    }
    uint32_t generations = 0U;
    if (gridPlanActive) {
        generations = suppressInterp ? 0U : adaptivePlan.interpCount;
    } else if (!suppressInterp && configuredMultiplier >= 2U &&
        targetFpsNow > 0 &&
        (ctx.pacingIntervalNs > 0 || ctx.fxSmoothedIntervalMs > 0.0)) {
        const double stableIntervalMs =
            static_cast<double>(inputIntervalNs) / 1'000'000.0;
        double desiredOutputs =
            stableIntervalMs * static_cast<double>(targetFpsNow) / 1000.0;
        desiredOutputs = std::clamp(
            desiredOutputs, 1.0, static_cast<double>(configuredMultiplier));
        // 平均输出接近整数倍率时（如 30fps→120Hz 4x，时间戳抖动使 desired≈3.96）
        // 固定按整数倍率输出，避免信用累积周期性少产一帧、在 120Hz 上形成 16.7ms 空洞。
        const double nearestOutputs = std::round(desiredOutputs);
        if (nearestOutputs >= 1.0 &&
            std::abs(desiredOutputs - nearestOutputs) <= 0.15) {
            desiredOutputs = nearestOutputs;
            ctx.fxOutputCredit = 0.0;
        }
        ctx.fxOutputCredit += desiredOutputs;
        int outputs = static_cast<int>(std::floor(ctx.fxOutputCredit + 1e-4));
        outputs = std::clamp(outputs, 1, static_cast<int>(configuredMultiplier));
        generations = static_cast<uint32_t>(outputs - 1);
        ctx.fxOutputCredit -= static_cast<double>(generations + 1U);
        if (ctx.fxOutputCredit < 0.0) {
            ctx.fxOutputCredit = 0.0;
        } else if (outputs == static_cast<int>(configuredMultiplier) &&
                   ctx.fxOutputCredit >= 1.0) {
            ctx.fxOutputCredit = std::fmod(ctx.fxOutputCredit, 1.0);
        }
    } else {
        ctx.fxOutputCredit = 0.0;
    }
    if (highInputAdaptivePlan && generations > 2U) {
        static std::atomic<uint64_t> sHighInputGapSkips{0};
        const uint64_t skips =
            sHighInputGapSkips.fetch_add(1, std::memory_order_relaxed) + 1;
        if (skips <= 8 || (skips % 60) == 0) {
            LOGI("stage3.3d: high-input gap fill skipped interp=%u (large gap) "
                 "inputEma=%.1f contentTs=%lld",
                 generations, g_adaptive.inputFpsEma,
                 static_cast<long long>(effectiveTimestampNs));
        }
        generations = 0U;
    }
    const uint32_t multiplier = generations + 1U;
    const uint32_t outputMask =
        generations == 0U ? 0U : ((1U << generations) - 1U);
    if (highInputAdaptivePlan && generations > 0U) {
        static std::atomic<uint64_t> sHighInputGapFills{0};
        const uint64_t fills =
            sHighInputGapFills.fetch_add(1, std::memory_order_relaxed) + 1;
        if (fills <= 8 || (fills % 60) == 0) {
            LOGI("stage3.3d: high-input gap fill interp=%u inputEma=%.1f "
                 "contentTs=%lld",
                 generations, g_adaptive.inputFpsEma,
                 static_cast<long long>(effectiveTimestampNs));
        }
    }
    const int64_t frameIntervalNs =
        (prevTimestampNs > 0 && effectiveTimestampNs > prevTimestampNs)
            ? (effectiveTimestampNs - prevTimestampNs)
            : 0;
    // 输出排期前瞻量必须小于 AHB 池的租约回收周期（Pool 满后采集线程会被复用等待阻塞）：
    // 1) 锚点/结束时延使用稳定输入间隔估算的突发长度 + 生产耗时；
    // 2) 固定/动态节奏延迟按 interp/real 两组池的剩余余量限幅，避免把整条流水线推入阻塞；
    //    余量必须额外扣掉 2 个输出周期：租约要保留到 SF 上屏后的 OnComplete 回调，
    //    只按一个周期预留会在 1 帧缓冲下让 AHB 在显示读完前被下一帧覆盖。
    const int64_t outPeriodNs = targetPeriodNs > 0 ? targetPeriodNs : 8'333'333LL;
    const uint32_t maxGenerationCapacity = std::clamp<uint32_t>(
        configuredMultiplier - 1U, 1U, static_cast<uint32_t>(FX_MAX_OUTPUTS));
    const uint32_t expectedGenerations = static_cast<uint32_t>(std::clamp<int64_t>(
        std::llround(static_cast<double>(inputIntervalNs) /
                     static_cast<double>(outPeriodNs)) - 1,
        0, static_cast<int64_t>(maxGenerationCapacity)));
    const int64_t productionLeadNs = expectedGenerations > 0U
        ? 12'000'000LL + 3'000'000LL * static_cast<int64_t>(expectedGenerations)
        : 2'000'000LL;
    const int64_t burstLeadForAnchorNs =
        static_cast<int64_t>(expectedGenerations) * outPeriodNs + productionLeadNs;
    const bool surfaceDirectNow =
        g_surfaceControlDirectEnabled.load(std::memory_order_acquire);
    const int64_t scheduleLeadNs =
        surfaceDirectNow ? surfaceControlApplyLeadNs() : (outPeriodNs / 4);
    const int64_t baseRealLeadNs = scheduleLeadNs + burstLeadForAnchorNs;
    const int64_t baseInterpLeadNs = scheduleLeadNs + productionLeadNs +
        (expectedGenerations > 0U
             ? static_cast<int64_t>(expectedGenerations - 1U) * outPeriodNs
             : 0);
    const int64_t leadMarginNs = 2 * outPeriodNs;
    const int64_t lateShiftNs = currentOutputPtsLateShiftNs();
    const uint32_t interpCap = std::clamp(ctx.interpPoolMax, 1U, kMaxInterpOutputBuffers);
    const uint32_t realCap = std::clamp(ctx.realOutputSlotMax, 1U, kRealOutputSlots);
    // 动态池按“目标节奏延迟 + 迟到平移所需槽数”预申请扩容（受内置上限限制）：
    // 迟到平移会增加输出领先量，必须按同一公式扩容并计入安全延迟预算，否则 AHB 池
    // 安全余量不足会导致 buffer 在显示扫描期间被复用产生重影。
    const int64_t effectiveDelayNs = pacingDelayNs + lateShiftNs;
    if (effectiveDelayNs > 0 && ctx.pacingIntervalNs > 0) {
        const int64_t needInterpNs = effectiveDelayNs + baseInterpLeadNs + leadMarginNs;
        const uint32_t wantInterp = std::clamp<uint32_t>(
            static_cast<uint32_t>((needInterpNs + outPeriodNs - 1) / outPeriodNs),
            4U, interpCap);
        const int64_t needRealNs = effectiveDelayNs + baseRealLeadNs + leadMarginNs;
        uint32_t realEst = static_cast<uint32_t>(
            (needRealNs + inputIntervalNs - 1) / inputIntervalNs);
        // 真实帧按 +2 槽预留：除 3 帧突发外，还要覆盖 OnComplete 释放延迟尖峰
        //（实测启动/波动时 releaseLag 可达 20~27ms）与突发叠加；否则 1 帧缓冲下
        // 5 槽在抖动突发时会 wait/扩容并引发异步 job slot 连锁丢帧。
        const uint32_t wantReal = std::clamp<uint32_t>(realEst + 2U, 4U, realCap);
        if (ctx.interpOutputCount.load(std::memory_order_acquire) < wantInterp) {
            if (ctx.fxAsyncEnabled) {
                uint32_t prev = ctx.requestedInterpSlots.load(std::memory_order_acquire);
                while (prev < wantInterp &&
                       !ctx.requestedInterpSlots.compare_exchange_weak(
                           prev, wantInterp, std::memory_order_acq_rel)) {
                }
            } else {
                ensureInterpOutputBufferCount(ctx, wantInterp);
            }
        }
        if (!ctx.realUpscaleEnabled && ctx.fxAsyncEnabled &&
            ctx.realOutputSlotCount < wantReal) {
            growFrayxelRealOutputSlotsLocked(ctx, wantReal);
        }
    }
    const uint32_t interpPoolCount = std::clamp(
        ctx.interpOutputCount.load(std::memory_order_acquire), 1U, kMaxInterpOutputBuffers);
    const uint32_t realPoolCount =
        std::clamp(ctx.realOutputSlotCount, 1U, kRealOutputSlots);
    // 池安全延迟预算按最大池容量计算（槽位会按 effectiveDelay 需求扩容），并发布给
    // 输出排期线程用于限制迟到时间轴平移总量。
    const int64_t interpCycleNs =
        static_cast<int64_t>(interpCap) * outPeriodNs;
    const int64_t realCycleNs =
        static_cast<int64_t>(realCap) * inputIntervalNs;
    // 输出前瞻预算必须按“锚点实际内容前瞻 + 节奏延迟 + 迟到平移”整体计算：
    // 旧逻辑只扣了固定 baseLead，锚点带有 burstLead/取整/允许的小到达差时会低估真实前瞻，
    // 弱网多次迟到平移把池占满后，所有槽位都被显示租约占住，下一次写入只能复用刚 latch 的
    // buffer（扫描期覆盖风险）。这里按最大池容量预留安全余量：
    // - interp 池预留 1 个输出周期（当前在生产/等待租约的下一帧）
    // - real 池预留 2 个输入周期（异步在途 job + 延迟一个 vsync 释放的扫描保护租约）
    const int64_t interpMaxContentLeadNs =
        std::max<int64_t>(0, interpCycleNs - outPeriodNs);
    // real 池除 2 个输入周期（异步在途 job + 延迟一个 vsync 释放的租约）外再预留 1 个输出周期：
    // 120fps 时约 25ms 内容前瞻、80fps 约 41.7ms、40fps 约 91.7ms，避免源帧率提高后
    // 继续沿用旧锚点前瞻把 6 个 real 槽位全部占满导致持续丢帧。
    const int64_t realMaxContentLeadNs =
        std::max<int64_t>(0, realCycleNs - 2 * inputIntervalNs - outPeriodNs);
    const int64_t maxContentLeadNs =
        std::min(interpMaxContentLeadNs, realMaxContentLeadNs);
    const int64_t anchorOffsetNs = currentOutputPtsAnchorOffsetNs();
    const int64_t legacyHeadroomNs = std::min(
        std::max<int64_t>(0, realCycleNs - baseRealLeadNs - leadMarginNs),
        std::max<int64_t>(0, interpCycleNs - baseInterpLeadNs - leadMarginNs));
    const int64_t maxSafeDelayNs = std::clamp<int64_t>(
        std::min(legacyHeadroomNs,
                 std::max<int64_t>(0, maxContentLeadNs - anchorOffsetNs)),
        0, legacyHeadroomNs);
    g_outputPoolBaseInterpLeadNs.store(
        baseInterpLeadNs + leadMarginNs, std::memory_order_release);
    g_outputPoolOutPeriodNs.store(outPeriodNs, std::memory_order_release);
    g_outputMaxExtraDelayNs.store(maxSafeDelayNs, std::memory_order_release);
    const int64_t rawPacingDelayNs = pacingDelayNs;
    if (pacingDelayNs + lateShiftNs > maxSafeDelayNs) {
        pacingDelayNs = std::max<int64_t>(0, maxSafeDelayNs - lateShiftNs);
    }
    // 按当前输入帧率/池容量钳制已有的锚点总偏移（含累计迟到平移），源帧率升高时
    // 自动把过高前瞻压回安全范围，避免旧锚点在 120fps 下持续挤爆 realOutput 槽位。
    capOutputPtsBaseOffsetNs(std::max<int64_t>(0, maxContentLeadNs - pacingDelayNs));
    g_dynamicPacingDelayNs.store(
        pacingModeNow == 1 ? pacingDelayNs : 0, std::memory_order_release);
    g_outputPacingDelayNs.store(pacingDelayNs, std::memory_order_release);
    g_inputJitterBufferDelayNs.store(pacingDelayNs, std::memory_order_release);
    g_inputJitterBufferExtraNs.store(pacingDelayNs, std::memory_order_release);
    if (pacingDelayNs != ctx.pacingReportedDelayNs) {
        const int64_t deltaNs = std::llabs(pacingDelayNs - ctx.pacingReportedDelayNs);
        if (pacingDelayNs != rawPacingDelayNs &&
            (ctx.pacingReportedDelayNs == 0 || deltaNs >= 1'000'000LL)) {
            LOGI("stage3.3d: pacing delay capped %.2f -> %.2fms "
                 "(mode=%d interpPool=%u realPool=%u baseLead=%.2fms)",
                 static_cast<double>(rawPacingDelayNs) / 1e6,
                 static_cast<double>(pacingDelayNs) / 1e6,
                 pacingModeNow, interpPoolCount, realPoolCount,
                 static_cast<double>(baseRealLeadNs) / 1e6);
        }
        if (ctx.pacingReportedDelayNs == 0 || deltaNs >= 500'000LL) {
            ctx.pacingReportedDelayNs = pacingDelayNs;
        }
    }
    const bool preferPtsSlots =
        haveIntervalEstimate &&
        (adaptivePtsCapable || !(!adaptivePacing && presentRealFirstMode));
    // 网格调度启用时真实帧也使用吸附后的内容时间戳，与插帧落在同一 120Hz 网格；
    // 被抑制插帧的帧同样使用网格时间戳，避免内容时间轴出现 7~14ms 的非网格间隔。
    const int64_t realContentTimestampNs =
        (gridPlanActive && adaptivePlan.realContentNs > 0)
            ? adaptivePlan.realContentNs
            : effectiveTimestampNs;
    // 输入间隔估计稳定后只建立一次 PTS 槽位锚点，不再随间隔的小幅抖动重建；
    // 每次重建都会清空待上屏队列并移动整条内容时间轴，反而制造卡顿。
    const uint32_t minAnchorGenerations =
        expectedGenerations > 0U ? expectedGenerations - 1U : 0U;
    if (preferPtsSlots && !catchupImmediate &&
        ctx.pacingGapCount >= ContextResources::kPacingWarmupSamples &&
        generations >= minAnchorGenerations &&
        generations <= expectedGenerations + 1U) {
        // 断档/启动后的首帧往往带有较大的瞬态到达滞后（worker 排队、解码/重建停顿）。
        // 锚点只吸收正常的小幅到达差（最多 min(12ms, 输入间隔/2)），超出部分交给迟到
        // 平移和追赶模式处理，避免把一次性晚到永久写进 baseOffset、抬高整段会话的
        // 显示前瞻并挤占 realOutput 槽位导致持续丢帧。
        const int64_t anchorLagNs = std::clamp<int64_t>(
            arrivalNowNs - effectiveTimestampNs, 0,
            std::max<int64_t>(0, std::min<int64_t>(12'000'000LL, inputIntervalNs / 2)));
        anchorOutputPtsClock(effectiveTimestampNs, effectiveTimestampNs + anchorLagNs,
                             burstLeadForAnchorNs);
    }
    if (ctx.fxAsyncEnabled) {
        const bool dispatched = dispatchFrayxelAsyncLocked(
            ctx, decoderImport, logThisFrame, bypassFramegen, multiplier, outputMask,
            effectiveTimestampNs, frameIntervalNs, realContentTimestampNs,
            adaptivePacing, preferPtsSlots, catchupBypass, generations, adaptivePlan.phases,
            adaptivePlan.interpContentNs);
        if (!dispatched) {
            ctx.adaptivePtsLastNs = savedGridLastNs;
            ctx.adaptivePtsAnchorNs = savedGridAnchorNs;
            ctx.adaptivePtsLastTick = savedGridLastTick;
            ctx.adaptivePtsTargetFps = savedGridTargetFps;
            ctx.fxOutputCredit = savedOutputCredit;
            g_adaptive.lastTimestampNs = prevTimestampNs;
            static std::atomic<uint32_t> s_dispatchFailRollbacks{0};
            const uint32_t rollbacks =
                s_dispatchFailRollbacks.fetch_add(1, std::memory_order_relaxed) + 1;
            if (rollbacks <= 4 || (rollbacks % 120) == 0) {
                LOGW("Frayxel async dispatch dropped; rolled back grid/lastTs "
                     "(rollbacks=%u droppedTs=%lld prevTs=%lld)",
                     rollbacks, static_cast<long long>(effectiveTimestampNs),
                     static_cast<long long>(prevTimestampNs));
            }
        }
        return dispatched;
    }
    const VkImage inputImage = ctx.input0Image;
    const VkImage decoderImage = decoderImport.image;
    const VkImageView decoderView = decoderImport.view;
    const VkImage realOutputImage = ctx.realOutputImage;
    VkDescriptorImageInfo srcInfo{
        .sampler = VK_NULL_HANDLE,
        .imageView = decoderView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet writes[2]{};
    writes[0] = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = ctx.dsSets[0],
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &srcInfo,
        .pBufferInfo = nullptr,
        .pTexelBufferView = nullptr,
    };
    writes[1] = writes[0];
    writes[1].dstSet = ctx.dsSets[2];
    vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);

    VkCommandBuffer cmd = ctx.dispatchCmd;
    VkFence fence = ctx.fxFences[ctx.fxSlot];
    waitAhbReuse(ctx.realOutput.get(), "realOutput");
    vkResetCommandBuffer(cmd, 0);
    vkResetFences(device, 1, &fence);

    VkCommandBufferBeginInfo cmdBi{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    };
    vkBeginCommandBuffer(cmd, &cmdBi);

    VkImageMemoryBarrier barriers[3 + FX_MAX_OUTPUTS]{};
    uint32_t barrierCount = 0;
    {
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = decoderImport.layoutInitialized
            ? VK_IMAGE_LAYOUT_GENERAL
            : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        b.dstQueueFamilyIndex = g_vk->queueFamilyIndex;
        b.image = decoderImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    {
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = ctx.fxInputInitialized ? VK_ACCESS_SHADER_READ_BIT : 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = ctx.fxInputInitialized
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
            : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = inputImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    {
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ctx.realUpscaleEnabled ? ctx.realSourceImages[0] : realOutputImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    for (int i = 0; i < FX_MAX_OUTPUTS; ++i) {
        if ((outputMask & (1U << static_cast<uint32_t>(i))) == 0) {
            continue;
        }
        VkImageMemoryBarrier& b = barriers[barrierCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ctx.fxOutImages[i];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vkCmdPipelineBarrier(cmd,
                         ctx.fxInputInitialized ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                                : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         barrierCount, barriers);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            ctx.pipelineLayout, 0, 1, &ctx.dsSets[0],
                            0, nullptr);
    const YuvToRgbaPushConstants pc{
        .srcUvScaleX = ctx.srcUvScaleX,
        .srcUvScaleY = ctx.srcUvScaleY,
    };
    vkCmdPushConstants(cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                       0, sizeof(pc), &pc);
    const uint32_t fgGx = (ctx.width + 7U) / 8U;
    const uint32_t fgGy = (ctx.height + 7U) / 8U;
    vkCmdDispatch(cmd, fgGx, fgGy, 1);

    if (!ctx.realUpscaleEnabled && ctx.presentPipeline != VK_NULL_HANDLE) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.presentPipeline);
    } else if (ctx.realUpscaleEnabled) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            ctx.pipelineLayout, 0, 1, &ctx.dsSets[2],
                            0, nullptr);
    const uint32_t realYuvWidth = ctx.realUpscaleEnabled ? ctx.streamWidth : ctx.presentWidth;
    const uint32_t realYuvHeight = ctx.realUpscaleEnabled ? ctx.streamHeight : ctx.presentHeight;
    vkCmdDispatch(cmd, (realYuvWidth + 7U) / 8U, (realYuvHeight + 7U) / 8U, 1);
    if (ctx.realUpscaleEnabled && !recordRealFrameUpscaleLocked(cmd, 0)) {
        LOGE("Frayxel: real frame upscale record failed");
        vkEndCommandBuffer(cmd);
        return false;
    }

    VkImageMemoryBarrier readBarrier{};
    readBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    readBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    readBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    readBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    readBarrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    readBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    readBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    readBarrier.image = inputImage;
    readBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         1, &readBarrier);

    FxRtInputVk fxIn{};
    fxIn.structSize = sizeof(fxIn);
    fxIn.flags = ctx.fxNeedReset ? FXRT_RESET_BEFORE : 0u;
    fxIn.multiplier = outputMask != 0 ? multiplier : 2u;
    fxIn.outputMask = outputMask;
    fxIn.frameId = ++ctx.fxFrameId;
    fxIn.timestampNs = 0;
    fxIn.slot = ctx.fxSlot;
    fxIn.width = static_cast<uint32_t>(ctx.fxWidth);
    fxIn.height = static_cast<uint32_t>(ctx.fxHeight);
    fxIn.format = ctx.fxFormat;
    fxIn.commands = cmd;
    fxIn.current = inputImage;
    for (uint32_t i = 0; i < FX_MAX_OUTPUTS; ++i) {
        if (outputMask & (1U << i)) {
            fxIn.outputs[i] = ctx.fxOutImages[i];
        }
    }
    FxRtResult fxResult{};
    fxResult.structSize = sizeof(fxResult);
    int32_t recordRc = FXRT_OK;
    if (adaptivePacing) {
        FxRtPhases phases{};
        phases.count = std::min<uint32_t>(generations, FX_MAX_OUTPUTS);
        for (uint32_t i = 0; i < phases.count; ++i) {
            phases.times[i] = adaptivePlan.phases[i];
        }
        fxIn.multiplier = 0;
        fxIn.outputMask = 0;
        recordRc = fxRecordPhasesVulkan(ctx.fxStream, &fxIn, &phases, &fxResult);
    } else {
        recordRc = ctx.fxApi.record(ctx.fxStream, &fxIn, &fxResult);
    }
    bool staged = false;
    uint32_t validMask = 0;
    // 将首张有效中间帧的上采样并入同一个 command buffer，省掉一次独立的
    // vkQueueSubmit + vkWaitForFences；其余中间帧仍按顺序单独上采样/呈现。
    int32_t fusedUpscaleIndex = -1;
    if (recordRc == FXRT_OK || recordRc == FXRT_WARMUP || recordRc == FXRT_HISTORY_ONLY) {
        staged = true;
        if (recordRc == FXRT_OK) {
            validMask = fxResult.validMask & outputMask;
            const bool realFirst = !adaptivePacing &&
                g_presentMode.load(std::memory_order_acquire) == 1;
            if (validMask != 0U && !realFirst && !ctx.realUpscaleEnabled &&
                !ctx.fxDisabled.load(std::memory_order_acquire)) {
                uint32_t firstBit = 0;
                for (uint32_t bit = 0; bit < FX_MAX_OUTPUTS; ++bit) {
                    if ((validMask & (1U << bit)) != 0U) {
                        firstBit = bit;
                        break;
                    }
                }
                if ((validMask & (1U << firstBit)) != 0U &&
                    upscaleImageFromLocked(ctx.fxOutImages[firstBit],
                                           ctx.fxOutViews[firstBit],
                                           false, logThisFrame, nullptr, cmd)) {
                    fusedUpscaleIndex = static_cast<int32_t>(firstBit);
                }
            }
        }
    } else {
        static int s_frayxelRecordErrors = 0;
        if (s_frayxelRecordErrors++ < 8) {
            LOGE("Frayxel record failed rc=%d err=%s", recordRc,
                 ctx.fxApi.lastError != nullptr ? ctx.fxApi.lastError() : "");
        }
        if (recordRc == FXRT_INVALID || recordRc == FXRT_UNSUPPORTED ||
            recordRc == FXRT_DEVICE_LOST) {
            ctx.fxDisabled.store(true, std::memory_order_release);
        }
    }

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        if (staged) {
            ctx.fxApi.cancel(ctx.fxStream, ctx.fxSlot);
        }
        LOGE("Frayxel: vkEndCommandBuffer failed");
        return false;
    }

    VkSubmitInfo si{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    VkResult submitRc = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
        submitRc = vkQueueSubmit(g_vk->queue, 1, &si, fence);
    }
    if (submitRc != VK_SUCCESS) {
        if (staged) {
            ctx.fxApi.cancel(ctx.fxStream, ctx.fxSlot);
        }
        LOGE("Frayxel: vkQueueSubmit failed res=%d", submitRc);
        if (submitRc == VK_ERROR_DEVICE_LOST) {
            ctx.fxDisabled.store(true, std::memory_order_release);
        }
        return false;
    }
    bool submittedOk = false;
    if (staged) {
        const int32_t submittedRc = ctx.fxApi.submitted(ctx.fxStream, ctx.fxSlot, fence);
        if (submittedRc == FXRT_OK) {
            submittedOk = true;
        } else {
            static int s_frayxelSubmittedErrors = 0;
            if (s_frayxelSubmittedErrors++ < 8) {
                LOGE("Frayxel submitted failed rc=%d err=%s", submittedRc,
                     ctx.fxApi.lastError != nullptr ? ctx.fxApi.lastError() : "");
            }
            ctx.fxDisabled.store(true, std::memory_order_release);
        }
    }

    const auto waitStart = std::chrono::steady_clock::now();
    const VkResult waitRc = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ULL);
    const auto waitEnd = std::chrono::steady_clock::now();
    const int64_t waitFenceMs = elapsedMs(waitStart, waitEnd);
    if (waitRc != VK_SUCCESS) {
        LOGE("Frayxel: vkWaitForFences failed res=%d", waitRc);
        waitQueueIdleWithTimeout(device, g_vk->queue, 500'000'000ULL,
                                 "frayxel sync wait-fence failure");
        ctx.fxDisabled.store(true, std::memory_order_release);
        return false;
    }
    if (staged && submittedOk) {
        const int32_t retireRc = ctx.fxApi.retire(ctx.fxStream, ctx.fxSlot);
        if (retireRc == FXRT_OK) {
            // 当前路径每帧同步等待 fence 并 retire，只复用 slot 0，避免 Frayxel 为
            // 3 个 slot 分别保留一套内部 scratch 纹理（参考 peanuts 异步才需要多 slot）。
        } else {
            static int s_frayxelRetireErrors = 0;
            if (s_frayxelRetireErrors++ < 8) {
                LOGE("Frayxel retire failed rc=%d err=%s", retireRc,
                     ctx.fxApi.lastError != nullptr ? ctx.fxApi.lastError() : "");
            }
            // slot 未成功回收时不再复用该 slot，直接退到真实帧兜底。
            ctx.fxDisabled.store(true, std::memory_order_release);
        }
    }
    // submitted() 失败时录制已随 vkQueueSubmit 提交过，不能再调用 cancel()；
    // 前面已置 fxDisabled，流会在 reset 时整体销毁。

    ctx.dispatchCount += 1;
    ctx.fxInputInitialized = true;
    if (staged) {
        ctx.fxNeedReset = false;
    }
    decoderImport.layoutInitialized = true;
    recordLsfgCostLocked(waitFenceMs, logThisFrame);
    if (g_adaptive.interpSuppressFrames > 0) {
        g_adaptive.interpSuppressFrames -= 1;
    }

    const bool fxDisabledNow = ctx.fxDisabled.load(std::memory_order_acquire);
    const bool fxUsable = !fxDisabledNow && validMask != 0;
    const bool presentRealFirst = !adaptivePacing &&
        g_presentMode.load(std::memory_order_acquire) == 1;
    auto enqueueRealSync = [&](const char* tag, uint32_t order) {
        int64_t desiredPresentNs = 0;
        const int64_t contentTs = realContentTimestampNs > 0
            ? realContentTimestampNs
            : (effectiveTimestampNs > 0 ? effectiveTimestampNs : 0);
        const bool schedulePhase = adaptivePacing || preferPtsSlots || catchupImmediate;
        const auto dueAt = schedulePhase
            ? assignOutputPhaseDueForContent(contentTs, preferPtsSlots, &desiredPresentNs,
                                             catchupImmediate)
            : std::chrono::steady_clock::time_point{};
        enqueueAhbToPresenterLocked(
            ctx.realOutput.get(), tag, ctx.dispatchCount, order,
            dueAt, contentTs, desiredPresentNs);
    };
    bool realEnqueued = false;
    if (fxUsable && presentRealFirst) {
        enqueueRealSync("real-pair", 0);
        realEnqueued = true;
    }
    int enqueuedInterp = 0;
    if (fxUsable) {
        for (uint32_t i = 0; i < multiplier - 1U && i < FX_MAX_OUTPUTS; ++i) {
            if ((validMask & (1U << i)) == 0) {
                continue;
            }
            int64_t upscaleWaitMs = -1;
            const bool upscaled = static_cast<int32_t>(i) == fusedUpscaleIndex ||
                upscaleImageFromLocked(
                    ctx.fxOutImages[i], ctx.fxOutViews[i], false, logThisFrame, &upscaleWaitMs);
            if (!upscaled) {
                continue;
            }
            int64_t desiredPresentNs = 0;
            const int64_t contentTs = resolveInterpContentTimestampNs(
                i, multiplier, effectiveTimestampNs, frameIntervalNs,
                adaptivePacing, adaptivePlan.phases, adaptivePlan.interpContentNs);
            const bool schedulePhase = adaptivePacing || preferPtsSlots || catchupImmediate;
            const auto dueAt = schedulePhase
                ? assignOutputPhaseDueForContent(
                      contentTs, preferPtsSlots, &desiredPresentNs, catchupImmediate)
                : std::chrono::steady_clock::time_point{};
            const bool enqueued = enqueueAhbToPresenterLocked(
                interpOutputAhbFor(
                    ctx, ctx.lastInterpOutputIndex.load(std::memory_order_acquire)),
                "interp-up", ctx.dispatchCount, i + 1U, dueAt, contentTs,
                desiredPresentNs);
            if (enqueued) {
                enqueuedInterp += 1;
            }
        }
    }
    if (enqueuedInterp == 0) {
        if (!realEnqueued) {
            enqueueRealSync(bypassFramegen || fxDisabledNow ? "real-bypass" : "real", 0);
        }
    } else if (!realEnqueued) {
        enqueueRealSync("real-pair", multiplier);
    }

    const int64_t totalMs = elapsedMs(frameStart, std::chrono::steady_clock::now());
    if (logThisFrame || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
        LOGI("Frayxel dispatch count=%llu total=%lldms fence=%lldms mult=%u mask=%#x valid=%#x "
             "interp=%d bypass=%d disabled=%d mode=%d",
             static_cast<unsigned long long>(ctx.dispatchCount),
             static_cast<long long>(totalMs),
             static_cast<long long>(waitFenceMs),
             multiplier, outputMask, validMask, enqueuedInterp,
             static_cast<int>(bypassFramegen),
             static_cast<int>(ctx.fxDisabled.load(std::memory_order_acquire)),
             ctx.fxMode);
    }
    return true;
}

// Per-frame decoder AHB import target: convert YUV to the LSFG shared RGBA input,
// then either bypass to the real frame or invoke LSFG for one interpolated output.
bool dispatchYuvToRgbaLocked(DecoderAhbImport& decoderImport,
                             int64_t timestampNs, float observedInputFps) {
    if (g_context == nullptr || g_vk == nullptr) {
        return false;
    }
    {
        const uint64_t requestedReset = g_adaptiveResetRequest.load(std::memory_order_acquire);
        if (requestedReset != g_adaptiveAppliedReset) {
            g_adaptiveAppliedReset = requestedReset;
            g_adaptive = AdaptiveFramegenState{};
        }
    }
    if (g_context->engine == kEngineFrayxel) {
        return dispatchFrayxelLocked(decoderImport, timestampNs, observedInputFps);
    }
    if (g_context->pipeline == VK_NULL_HANDLE ||
        g_context->dsSets[0] == VK_NULL_HANDLE ||
        g_context->dsSets[2] == VK_NULL_HANDLE ||
        (g_context->realUpscaleEnabled &&
         (g_context->realSourceImages[0] == VK_NULL_HANDLE ||
          g_context->realOutputView == VK_NULL_HANDLE))) {
        return false;
    }
    VkDevice device = g_vk->device;
    const auto frameStart = std::chrono::steady_clock::now();
    const int64_t effectiveTimestampNs =
        timestampNs > 0
            ? timestampNs
            : static_cast<int64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      frameStart.time_since_epoch()).count());
    int64_t waitFenceMs = 0;
    int64_t lsfgPresentMs = 0;
    int64_t lsfgWaitIdleMs = -1;

    const uint64_t nextDispatchCount = g_context->dispatchCount + 1;
    const bool logThisFrame = (nextDispatchCount == 1 || (nextDispatchCount % 60) == 0);
    const int64_t prevTimestampNs = g_adaptive.lastTimestampNs;
    const bool bypassFramegen =
        shouldBypassFramegenLocked(effectiveTimestampNs, observedInputFps, logThisFrame);
    double inputGapMs = 0.0;
    bool cadenceBreak = false;
    if (effectiveTimestampNs > 0 && prevTimestampNs > 0 &&
        effectiveTimestampNs > prevTimestampNs) {
        inputGapMs = static_cast<double>(effectiveTimestampNs - prevTimestampNs) / 1'000'000.0;
        const int32_t targetFps = g_outputFrameRate.load(std::memory_order_acquire);
        if (targetFps >= 100) {
            const bool allowHighInputBypass = g_allowHighInputBypass.load(std::memory_order_acquire);
            const double expectedSourceFps = allowHighInputBypass
                ? static_cast<double>(targetFps)
                : std::max(30.0, static_cast<double>(targetFps) * 0.5);
            const double expectedGapMs = 1000.0 / expectedSourceFps;
            const double autoBreakGapMs = allowHighInputBypass
                ? std::max(90.0, expectedGapMs * 10.0)
                : std::max(60.0, expectedGapMs * 3.5);
            const int32_t configuredBreakMs = std::max(0, g_cadenceBreakMs.load(std::memory_order_acquire));
            const double breakGapMs = std::max(autoBreakGapMs, static_cast<double>(configuredBreakMs));
            cadenceBreak = inputGapMs > breakGapMs;
        }
    }
    if (cadenceBreak) {
        if (g_allowHighInputBypass.load(std::memory_order_acquire) &&
            g_adaptive.highInputBypass) {
            g_adaptive.highInputBypass = false;
            g_adaptive.highInputFrames = 0;
            g_adaptive.lowInputFrames = 0;
            LOGI("stage3.3d: adaptive exit high-input bypass on cadence gap=%.2fms inputEma=%.1f",
                 inputGapMs,
                 g_adaptive.inputFpsEma);
        }
        g_adaptive.cadenceBreakFrames += 1;
        const bool allowHighInputBypass = g_allowHighInputBypass.load(std::memory_order_acquire);
        g_adaptive.interpSuppressFrames = std::max(
            g_adaptive.interpSuppressFrames,
            allowHighInputBypass ? 1U : kCadenceRecoverySuppressFrames);
        g_statsMode.store(kModeCadenceRecover, std::memory_order_release);
        if (!allowHighInputBypass || inputGapMs >= 140.0) {
            clearPresenterQueue("cadence");
        }
        if (g_adaptive.cadenceBreakFrames == 1 ||
            (g_adaptive.cadenceBreakFrames % 60) == 0 ||
            logThisFrame) {
            LOGW("stage3.3d: cadence break suppress interp gap=%.2fms count=%u recover=%u inputEma=%.1f",
                 inputGapMs,
                 g_adaptive.cadenceBreakFrames,
                 g_adaptive.interpSuppressFrames,
                 g_adaptive.inputFpsEma);
        }
    } else {
        g_adaptive.cadenceBreakFrames = 0;
    }
    const bool suppressInterp = g_adaptive.interpSuppressFrames > 0;
    const uint32_t slot = g_context->pingPongIndex & 1U;
    const VkImage decoderImage = decoderImport.image;
    const VkImageView decoderView = decoderImport.view;
    const VkImage inputImage = (slot == 0) ? g_context->input0Image : g_context->input1Image;
    const VkImage realOutputImage = g_context->realOutputImage;

    // 1. 用本帧 decoder view 覆写 binding 0（immutable sampler 由 layout 提供，sampler 字段忽略）。
    VkDescriptorImageInfo srcInfo{
        .sampler = VK_NULL_HANDLE,
        .imageView = decoderView,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
    };
    VkWriteDescriptorSet writeSrc[2]{};
    writeSrc[0] = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = g_context->dsSets[slot],
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &srcInfo,
        .pBufferInfo = nullptr,
        .pTexelBufferView = nullptr,
    };
    writeSrc[1] = writeSrc[0];
    writeSrc[1].dstSet = g_context->dsSets[2];
    vkUpdateDescriptorSets(device, 2, writeSrc, 0, nullptr);

    if (!ensureDispatchObjectsLocked()) {
        return false;
    }
    VkCommandBuffer cmd = g_context->dispatchCmd;
    VkFence fence = g_context->dispatchFence;
    waitAhbReuse(g_context->realOutput.get(), "realOutput");
    vkResetCommandBuffer(cmd, 0);
    vkResetFences(device, 1, &fence);

    VkCommandBufferBeginInfo cmdBi{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    };
    vkBeginCommandBuffer(cmd, &cmdBi);

    // 3. acquire barriers:
    //  - decoder image: MediaCodec/ImageReader 外部队列 → 我方 queue family；
    //  - current LSFG input image: LSFG 外部队列 → 我方 queue family。
    // input 首次写入时旧内容不保留；之后它会由 LSFG release 回 GENERAL/EXTERNAL。
    VkImageMemoryBarrier barriers[3]{};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = 0;
    barriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barriers[0].oldLayout = decoderImport.layoutInitialized
        ? VK_IMAGE_LAYOUT_GENERAL
        : VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    barriers[0].dstQueueFamilyIndex = g_vk->queueFamilyIndex;
    barriers[0].image = decoderImage;
    barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].srcAccessMask = 0;
    barriers[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barriers[1].oldLayout = g_context->inputInitialized[slot]
        ? VK_IMAGE_LAYOUT_GENERAL
        : VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    barriers[1].dstQueueFamilyIndex = g_vk->queueFamilyIndex;
    barriers[1].image = inputImage;
    barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    barriers[2].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[2].srcAccessMask = 0;
    barriers[2].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barriers[2].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[2].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barriers[2].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[2].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barriers[2].image = g_context->realUpscaleEnabled
        ? g_context->realSourceImages[0]
        : realOutputImage;
    barriers[2].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         3, barriers);

    // 4. dispatch。
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_context->pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_context->pipelineLayout, 0, 1, &g_context->dsSets[slot],
                            0, nullptr);
    const YuvToRgbaPushConstants pc{
        .srcUvScaleX = g_context->srcUvScaleX,
        .srcUvScaleY = g_context->srcUvScaleY,
    };
    vkCmdPushConstants(cmd,
                       g_context->pipelineLayout,
                       VK_SHADER_STAGE_COMPUTE_BIT,
                       0,
                       sizeof(pc),
                       &pc);
    const uint32_t gx = (g_context->width + 7U) / 8U;
    const uint32_t gy = (g_context->height + 7U) / 8U;
    vkCmdDispatch(cmd, gx, gy, 1);

    if (!g_context->realUpscaleEnabled && g_context->presentPipeline != VK_NULL_HANDLE) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          g_context->presentPipeline);
    } else if (g_context->realUpscaleEnabled) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_context->pipeline);
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            g_context->pipelineLayout, 0, 1, &g_context->dsSets[2],
                            0, nullptr);
    const uint32_t realYuvWidth = g_context->realUpscaleEnabled
        ? g_context->streamWidth
        : g_context->presentWidth;
    const uint32_t realYuvHeight = g_context->realUpscaleEnabled
        ? g_context->streamHeight
        : g_context->presentHeight;
    vkCmdDispatch(cmd, (realYuvWidth + 7U) / 8U, (realYuvHeight + 7U) / 8U, 1);
    if (g_context->realUpscaleEnabled && !recordRealFrameUpscaleLocked(cmd, 0)) {
        LOGE("stage3.3a-iii.b.2: real frame upscale record failed");
        vkEndCommandBuffer(cmd);
        return false;
    }

    VkImageMemoryBarrier releaseBarriers[2]{};
    releaseBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    releaseBarriers[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    releaseBarriers[0].dstAccessMask = 0;
    releaseBarriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    releaseBarriers[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    releaseBarriers[0].srcQueueFamilyIndex = g_vk->queueFamilyIndex;
    releaseBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    releaseBarriers[0].image = inputImage;
    releaseBarriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    releaseBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    releaseBarriers[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    releaseBarriers[1].dstAccessMask = 0;
    releaseBarriers[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    releaseBarriers[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    releaseBarriers[1].srcQueueFamilyIndex = g_vk->queueFamilyIndex;
    releaseBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    releaseBarriers[1].image = decoderImage;
    releaseBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0,
                         0, nullptr,
                         0, nullptr,
                         2, releaseBarriers);

    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.2: vkEndCommandBuffer failed");
        return false;
    }

    VkSubmitInfo si{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    VkResult sres = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(g_queueSubmitMutex);
        sres = vkQueueSubmit(g_vk->queue, 1, &si, fence);
    }
    if (sres != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.2: vkQueueSubmit failed res=%d", sres);
        return false;
    }

    // 1s 上限，足够覆盖 4K dispatch；超时算失败。
    const auto t0 = std::chrono::steady_clock::now();
    VkResult wres = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ULL);
    const auto t1 = std::chrono::steady_clock::now();
    waitFenceMs = elapsedMs(t0, t1);
    if (wres != VK_SUCCESS) {
        LOGE("stage3.3a-iii.b.2: vkWaitForFences res=%d", wres);
        waitQueueIdleWithTimeout(device, g_vk->queue, 500'000'000ULL,
                                 "lsfg dispatch wait-fence failure");
        return false;
    }

    g_context->dispatchCount += 1;
    g_context->inputInitialized[slot] = true;
    decoderImport.layoutInitialized = true;
    if (logThisFrame) {
        LOGI("stage3.3a-iii.b.2: dispatch ok slot=%u count=%llu fgGroups=%ux%u fg=%ux%u "
             "realGroups=%ux%u present=%ux%u waitFence=%lldms",
             slot,
             static_cast<unsigned long long>(g_context->dispatchCount),
             gx, gy, g_context->width, g_context->height,
             (realYuvWidth + 7U) / 8U, (realYuvHeight + 7U) / 8U,
             g_context->presentWidth, g_context->presentHeight,
             static_cast<long long>(waitFenceMs));
    }

    // 阶段 3.3b：input AHB 内容已就绪，请求 LSFG 用 input0/input1 生成中间帧到 output AHB。
    // LSFG 内部按调用次数 frameIdx % 2 选 input slot，与本侧 pingPongIndex 对齐。
    // 第一次调用时另一 slot 还没有数据，生成结果是 garbage —— output 还没回贴 SurfaceView，
    // 视觉无副作用；只要不报 vulkan error / 不 crash 就算通过。
    AHardwareBuffer* realAhb = g_context->realOutput.get();
    if (bypassFramegen) {
        // LSFG state is not advanced during bypass. Suppress the first generated
        // output after recovery so it can re-prime on consecutive fresh inputs.
        g_adaptive.interpSuppressFrames = std::max(g_adaptive.interpSuppressFrames, 1U);
        const auto b0 = std::chrono::steady_clock::now();
        enqueueAhbToPresenterLocked(realAhb, "real-bypass", g_context->dispatchCount, 0);
        const auto b1 = std::chrono::steady_clock::now();
        const int64_t enqueueMs = elapsedMs(b0, b1);
        const int64_t totalMs = elapsedMs(frameStart, b1);
        if (logThisFrame) {
            LOGI("stage3.3c: enqueue tag=real-bypass elapsed=%lldms",
                 static_cast<long long>(enqueueMs));
        }
        if (logThisFrame || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
            LOGI("stage3.3e: dispatch total count=%llu bypass=1 total=%lldms "
                 "fence=%lldms enqueue=%lldms inputEma=%.1f",
                 static_cast<unsigned long long>(g_context->dispatchCount),
                 static_cast<long long>(totalMs),
                 static_cast<long long>(waitFenceMs),
                 static_cast<long long>(enqueueMs),
                 static_cast<double>(g_adaptive.inputFpsEma));
        }
        return true;
    }

    try {
        std::vector<int> noOutSems;
        waitAhbReuse(g_context->outputs.empty() ? nullptr : g_context->outputs[0].get(),
                     "lsfgOutput");
        const auto p0 = std::chrono::steady_clock::now();
        LSFG_3_1::presentContext(g_context->contextId, -1, noOutSems);
        const auto p1 = std::chrono::steady_clock::now();
        LSFG_3_1::waitIdle();
        const auto p2 = std::chrono::steady_clock::now();
        lsfgPresentMs = elapsedMs(p0, p1);
        lsfgWaitIdleMs = elapsedMs(p1, p2);
        if (logThisFrame) {
            LOGI("stage3.3b: LSFG present=%lldms waitIdle=%lldms ctx=%d slot=%u",
                 static_cast<long long>(lsfgPresentMs),
                 static_cast<long long>(lsfgWaitIdleMs),
                 g_context->contextId, slot);
        }
        g_context->pingPongIndex = (g_context->pingPongIndex + 1U) & 1U;
        g_context->lsfgPresentCount += 1;
        recordLsfgCostLocked(lsfgWaitIdleMs, logThisFrame);
    } catch (const std::exception& e) {
        LOGE("stage3.3b: LSFG presentContext threw: %s", e.what());
        return false;
    }

    const bool hasValidInterp = g_context->lsfgPresentCount > 1 && !g_context->outputs.empty();
    const bool showInterp = hasValidInterp && !suppressInterp;
    const uint32_t interpSuppressBefore = g_adaptive.interpSuppressFrames;
    if (hasValidInterp && suppressInterp &&
        (cadenceBreak || interpSuppressBefore == 1 || logThisFrame)) {
        LOGI("stage3.3d: interp recovery real-only break=%d suppress=%u",
             static_cast<int>(cadenceBreak),
             interpSuppressBefore);
    }
    if (g_adaptive.interpSuppressFrames > 0) {
        g_adaptive.interpSuppressFrames -= 1;
    }
    int64_t upscaleWaitMs = -1;
    AHardwareBuffer* interpAhb = !g_context->outputs.empty() ? g_context->outputs[0].get() : nullptr;
    bool interpUpscaled = false;
    if (showInterp && upscaleInterpLocked(logThisFrame, &upscaleWaitMs)) {
        interpAhb = interpOutputAhbFor(
            *g_context, g_context->lastInterpOutputIndex.load(std::memory_order_acquire));
        interpUpscaled = true;
    }
    const auto b0 = std::chrono::steady_clock::now();
    if (showInterp) {
        const int32_t presentMode = g_presentMode.load(std::memory_order_acquire);
        if (presentMode == 1) {
            enqueueAhbToPresenterLocked(realAhb, "real-pair", g_context->dispatchCount, 0);
            enqueueAhbToPresenterLocked(interpAhb, interpUpscaled ? "interp-up" : "interp", g_context->dispatchCount, 1);
        } else {
            enqueueAhbToPresenterLocked(interpAhb, interpUpscaled ? "interp-up" : "interp", g_context->dispatchCount, 0);
            enqueueAhbToPresenterLocked(realAhb, "real-pair", g_context->dispatchCount, 1);
        }
    } else {
        enqueueAhbToPresenterLocked(realAhb, "real", g_context->dispatchCount, 0);
    }
    const auto b1 = std::chrono::steady_clock::now();
    const int64_t enqueueMs = elapsedMs(b0, b1);
    const int64_t totalMs = elapsedMs(frameStart, b1);
    if (logThisFrame) {
        const char* enqueueTag = "real";
        if (showInterp) {
            const int32_t presentMode = g_presentMode.load(std::memory_order_acquire);
            enqueueTag = presentMode == 1
                ? "real+interp"
                : "interp+real";
        } else if (hasValidInterp && suppressInterp) {
            enqueueTag = cadenceBreak ? "real-cadence" : "real-recover";
        }
        LOGI("stage3.3c: enqueue tag=%s elapsed=%lldms",
             enqueueTag,
             static_cast<long long>(enqueueMs));
    }
    if (logThisFrame || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
        LOGI("stage3.3e: dispatch total count=%llu bypass=0 validInterp=%d showInterp=%d cadenceBreak=%d "
             "interpSuppress=%u total=%lldms "
             "fence=%lldms lsfgPresent=%lldms lsfgWaitIdle=%lldms upscale=%lldms enqueue=%lldms inputEma=%.1f",
             static_cast<unsigned long long>(g_context->dispatchCount),
             static_cast<int>(hasValidInterp),
             static_cast<int>(showInterp),
             static_cast<int>(cadenceBreak),
             interpSuppressBefore,
             static_cast<long long>(totalMs),
             static_cast<long long>(waitFenceMs),
             static_cast<long long>(lsfgPresentMs),
             static_cast<long long>(lsfgWaitIdleMs),
             static_cast<long long>(upscaleWaitMs),
             static_cast<long long>(enqueueMs),
             static_cast<double>(g_adaptive.inputFpsEma));
    }
    return true;
}

bool probeImportDecoderAhb(AHardwareBuffer* decoderAhb,
                           int64_t timestampNs,
                           float observedInputFps,
                           int64_t sessionId) {
    if (decoderAhb == nullptr) {
        return false;
    }
    if (sessionId >= 0 &&
        sessionId != g_activeSessionId.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_contextBootState.load(std::memory_order_acquire) != ContextBootState::kReady) {
        return false;
    }
    const auto probeStart = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_contextMutex);
    if (sessionId >= 0 &&
        sessionId != g_activeSessionId.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_vk == nullptr || g_vk->device == VK_NULL_HANDLE) {
        return false;
    }

    static uint64_t s_importCount = 0;
    ++s_importCount;
    const bool logImport = (s_importCount == 1) || (s_importCount % 60 == 0);

    DecoderAhbImport* cachedImport = findDecoderImportLocked(decoderAhb, s_importCount);
    if (cachedImport != nullptr && g_context != nullptr && g_context->pipeline != VK_NULL_HANDLE) {
        if (logImport) {
            LOGI("stage3.3a-ii: decoder AHB cache hit key=%p externalFormat=0x%llx cache=%zu",
                 cachedImport->key,
                 static_cast<unsigned long long>(cachedImport->externalFormat),
                 g_context->decoderImports.size());
        }
        const bool dispatchOk = dispatchYuvToRgbaLocked(
            *cachedImport,
            timestampNs,
            observedInputFps);
        const int64_t totalMs = elapsedMs(probeStart, std::chrono::steady_clock::now());
        if (logImport || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
            LOGI("stage3.3e: pipeline total source=cache-hit count=%llu total=%lldms dispatchOk=%d cache=%zu",
                 static_cast<unsigned long long>(s_importCount),
                 static_cast<long long>(totalMs),
                 static_cast<int>(dispatchOk),
                 g_context != nullptr ? g_context->decoderImports.size() : 0);
        }
        return dispatchOk;
    }

    VkAndroidHardwareBufferFormatPropertiesANDROID formatProps{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
        .pNext = nullptr,
    };
    VkAndroidHardwareBufferPropertiesANDROID ahbProps{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        .pNext = &formatProps,
    };
    VkResult res = vkGetAndroidHardwareBufferPropertiesANDROID(g_vk->device, decoderAhb, &ahbProps);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkGetAndroidHardwareBufferPropertiesANDROID failed res=%d", res);
        return false;
    }

    const bool pipelineReady = ensureYcbcrPipelineLocked(formatProps);
    if (!pipelineReady || g_context == nullptr || g_context->pipeline == VK_NULL_HANDLE) {
        return true;
    }

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(decoderAhb, &desc);

    const auto importStart = std::chrono::steady_clock::now();
    cachedImport = createDecoderImportLocked(
        decoderAhb,
        formatProps,
        ahbProps,
        desc,
        s_importCount,
        logImport);
    const auto importEnd = std::chrono::steady_clock::now();
    if (cachedImport == nullptr) {
        return false;
    }
    if (logImport) {
        LOGI("stage3.3a-ii: decoder AHB cache miss importElapsed=%lldms key=%p",
             static_cast<long long>(
                 std::chrono::duration_cast<std::chrono::milliseconds>(importEnd - importStart).count()),
             cachedImport->key);
    }
    const bool dispatchOk = dispatchYuvToRgbaLocked(
        *cachedImport,
        timestampNs,
        observedInputFps);
    const int64_t totalMs = elapsedMs(probeStart, std::chrono::steady_clock::now());
    if (logImport || (totalMs >= kSlowFrameMs && shouldLogSlowEvent())) {
        LOGI("stage3.3e: pipeline total source=cache-miss count=%llu total=%lldms import=%lldms dispatchOk=%d cache=%zu",
             static_cast<unsigned long long>(s_importCount),
             static_cast<long long>(totalMs),
             static_cast<long long>(elapsedMs(importStart, importEnd)),
             static_cast<int>(dispatchOk),
             g_context != nullptr ? g_context->decoderImports.size() : 0);
    }
    return dispatchOk;
}

bool probeImportDecoderAhbLegacy(AHardwareBuffer* decoderAhb, int64_t timestampNs, float observedInputFps) {
    if (decoderAhb == nullptr) {
        return false;
    }
    if (g_contextBootState.load(std::memory_order_acquire) != ContextBootState::kReady) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_contextMutex);
    if (g_vk == nullptr || g_vk->device == VK_NULL_HANDLE) {
        return false;
    }
    // 节流：每帧都进来，但日志只在第 1 次和每 60 次打印一次。
    static uint64_t s_importCount = 0;
    ++s_importCount;
    const bool logImport = (s_importCount == 1) || (s_importCount % 60 == 0);

    VkAndroidHardwareBufferFormatPropertiesANDROID formatProps{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
        .pNext = nullptr,
    };
    VkAndroidHardwareBufferPropertiesANDROID ahbProps{
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
        .pNext = &formatProps,
    };
    VkResult res = vkGetAndroidHardwareBufferPropertiesANDROID(g_vk->device, decoderAhb, &ahbProps);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkGetAndroidHardwareBufferPropertiesANDROID failed res=%d", res);
        return false;
    }

    // iii.b.1: 首次接收到 decoder AHB 时建立 ycbcr conversion + compute pipeline。
    // 失败不阻断 probe，让 iii.a 的 import-only 路径仍可观察。
    const bool pipelineReady = ensureYcbcrPipelineLocked(formatProps);

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(decoderAhb, &desc);

    VkExternalFormatANDROID extFmt{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
        .pNext = nullptr,
        .externalFormat = formatProps.externalFormat,
    };
    VkExternalMemoryImageCreateInfo extImg{
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &extFmt,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
    };
    VkImageCreateInfo imgCi{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &extImg,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_UNDEFINED,
        .extent = { desc.width, desc.height, 1 },
        .mipLevels = 1,
        .arrayLayers = desc.layers > 0 ? desc.layers : 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    VkImage image = VK_NULL_HANDLE;
    res = vkCreateImage(g_vk->device, &imgCi, nullptr, &image);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkCreateImage (external) failed res=%d externalFormat=0x%llx",
             res, static_cast<unsigned long long>(formatProps.externalFormat));
        return false;
    }

    uint32_t typeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < g_vk->memProps.memoryTypeCount; ++i) {
        if (ahbProps.memoryTypeBits & (1u << i)) {
            typeIndex = i;
            break;
        }
    }
    if (typeIndex == UINT32_MAX) {
        LOGE("stage3.3a-ii: no compatible memory type (memBits=0x%x)", ahbProps.memoryTypeBits);
        vkDestroyImage(g_vk->device, image, nullptr);
        return false;
    }

    VkMemoryDedicatedAllocateInfo dedicated{
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .pNext = nullptr,
        .image = image,
        .buffer = VK_NULL_HANDLE,
    };
    VkImportAndroidHardwareBufferInfoANDROID importInfo{
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
        .pNext = &dedicated,
        .buffer = decoderAhb,
    };
    VkMemoryAllocateInfo alloc{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &importInfo,
        .allocationSize = ahbProps.allocationSize,
        .memoryTypeIndex = typeIndex,
    };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    res = vkAllocateMemory(g_vk->device, &alloc, nullptr, &memory);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkAllocateMemory (AHB import) failed res=%d size=%llu",
             res, static_cast<unsigned long long>(ahbProps.allocationSize));
        vkDestroyImage(g_vk->device, image, nullptr);
        return false;
    }

    res = vkBindImageMemory(g_vk->device, image, memory, 0);
    if (res != VK_SUCCESS) {
        LOGE("stage3.3a-ii: vkBindImageMemory failed res=%d", res);
        vkFreeMemory(g_vk->device, memory, nullptr);
        vkDestroyImage(g_vk->device, image, nullptr);
        return false;
    }

    if (logImport) {
        LOGI("stage3.3a-ii: decoder AHB import ok externalFormat=0x%llx size=%llu memBits=0x%x "
             "samplerYcbcrFeatures=0x%x",
             static_cast<unsigned long long>(formatProps.externalFormat),
             static_cast<unsigned long long>(ahbProps.allocationSize),
             ahbProps.memoryTypeBits,
             formatProps.formatFeatures);
    }

    // 阶段 3.3a-iii.b.2：建立 decoder image view（绑 ycbcr conversion）+ 提交一次 YUV→RGBA dispatch。
    bool dispatchOk = false;
    if (pipelineReady && g_context != nullptr && g_context->pipeline != VK_NULL_HANDLE) {
        VkSamplerYcbcrConversionInfo cvtInfoView{
            .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
            .pNext = nullptr,
            .conversion = g_context->ycbcrConversion,
        };
        VkImageViewCreateInfo viewCi{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = &cvtInfoView,
            .flags = 0,
            .image = image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_UNDEFINED,
            .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                           VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        VkImageView decoderView = VK_NULL_HANDLE;
        VkResult vres = vkCreateImageView(g_vk->device, &viewCi, nullptr, &decoderView);
        if (vres != VK_SUCCESS) {
            LOGE("stage3.3a-iii.b.2: vkCreateImageView (decoder ycbcr) failed res=%d", vres);
        } else {
            DecoderAhbImport transientImport{};
            transientImport.image = image;
            transientImport.view = decoderView;
            dispatchOk = dispatchYuvToRgbaLocked(transientImport, timestampNs, observedInputFps);
            vkDestroyImageView(g_vk->device, decoderView, nullptr);
        }
    }

    vkFreeMemory(g_vk->device, memory, nullptr);
    vkDestroyImage(g_vk->device, image, nullptr);
    return dispatchOk || !pipelineReady;
}

} // namespace FramegenPipeline
