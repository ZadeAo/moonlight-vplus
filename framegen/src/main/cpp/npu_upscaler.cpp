#include <volk.h>
#include <android/log.h>

#include "npu_upscaler.hpp"
#include "npu/fsr412_lite.h"
#include "fsr4_npu_input.comp.spv.h"
#include "fsr4_npu_output.comp.spv.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

#define LOG_TAG "FramegenNpu"
#define LOGI(...) ((void)__android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__))
#define LOGW(...) ((void)__android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__))
#define LOGE(...) ((void)__android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__))

// Compatibility hooks referenced by fsr412_lite.c. The synchronous path does not use
// descriptor-pair retirement or deferred color-copy retirement.
static std::atomic<uint64_t> g_compatFence{1};
extern "C" uint64_t vka_rp_fence(void) {
    return g_compatFence.fetch_add(1, std::memory_order_relaxed) + 1;
}
extern "C" uint64_t vka_done(void) {
    const uint64_t value = g_compatFence.load(std::memory_order_relaxed);
    return value > 1 ? value - 1 : 0;
}
extern "C" void vka_after(uint64_t /*fence*/, void (*fn)(void*), void* arg) {
    if (fn != nullptr) {
        fn(arg);
    }
}

namespace FramegenPipeline::NpuUpscaler {
namespace {

constexpr uint32_t kNpuOutWidth = 1920;
constexpr uint32_t kNpuOutHeight = 1080;
constexpr uint32_t kMinRenderWidth = 426;
constexpr uint32_t kMinRenderHeight = 240;

struct OwnedImage {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    VkFormat format{VK_FORMAT_UNDEFINED};
    uint32_t width{0};
    uint32_t height{0};
};

struct State {
    std::mutex mutex;
    SubmitHook submitHook{nullptr};

    VulkanInfo vk{};
    WlVkDispatch dispatch{};
    WlFsr412Lite* lite{nullptr};
    std::string fsr4Dir;
    bool configured{false};

    VkSampler sampler{VK_NULL_HANDLE};
    VkDescriptorSetLayout inputDsl{VK_NULL_HANDLE};
    VkDescriptorSetLayout outputDsl{VK_NULL_HANDLE};
    VkPipelineLayout inputLayout{VK_NULL_HANDLE};
    VkPipelineLayout outputLayout{VK_NULL_HANDLE};
    VkPipeline inputPipeline{VK_NULL_HANDLE};
    VkPipeline outputPipeline{VK_NULL_HANDLE};
    VkDescriptorPool descriptorPool{VK_NULL_HANDLE};
    VkDescriptorSet inputSet{VK_NULL_HANDLE};
    VkDescriptorSet outputSet{VK_NULL_HANDLE};

    VkCommandPool prepassPool{VK_NULL_HANDLE};
    VkCommandBuffer prepassCmd{VK_NULL_HANDLE};
    VkFence prepassFence{VK_NULL_HANDLE};

    OwnedImage inputImage;
    OwnedImage depthImage;
    OwnedImage motionImage;
    OwnedImage outputImage;
    bool depthCleared{false};

    int lastNpuState{0};
    bool failureLogged{false};
    uint64_t npuFrames{0};
    double lastHtpMs{0.0};
};

State& state() {
    static State g;
    return g;
}

uint32_t findMemoryType(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(state().vk.physicalDevice, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    if (want == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) != 0) return i;
        }
    }
    return UINT32_MAX;
}

void destroyOwnedImage(OwnedImage& img) {
    State& g = state();
    if (g.vk.device == VK_NULL_HANDLE) {
        img = OwnedImage{};
        return;
    }
    if (img.view != VK_NULL_HANDLE) vkDestroyImageView(g.vk.device, img.view, nullptr);
    if (img.image != VK_NULL_HANDLE) vkDestroyImage(g.vk.device, img.image, nullptr);
    if (img.memory != VK_NULL_HANDLE) vkFreeMemory(g.vk.device, img.memory, nullptr);
    img = OwnedImage{};
}

bool createOwnedImage(OwnedImage& out,
                      uint32_t width,
                      uint32_t height,
                      VkFormat format,
                      VkImageUsageFlags usage) {
    State& g = state();
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {width, height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g.vk.device, &ci, nullptr, &out.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(g.vk.device, out.image, &req);
    const uint32_t type = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) {
        destroyOwnedImage(out);
        return false;
    }
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(g.vk.device, &ai, nullptr, &out.memory) != VK_SUCCESS ||
        vkBindImageMemory(g.vk.device, out.image, out.memory, 0) != VK_SUCCESS) {
        destroyOwnedImage(out);
        return false;
    }
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(g.vk.device, &vi, nullptr, &out.view) != VK_SUCCESS) {
        destroyOwnedImage(out);
        return false;
    }
    out.format = format;
    out.width = width;
    out.height = height;
    return true;
}

void imageBarrier(VkCommandBuffer cb,
                  VkImage image,
                  VkImageLayout oldLayout,
                  VkImageLayout newLayout,
                  VkPipelineStageFlags srcStage,
                  VkPipelineStageFlags dstStage,
                  VkAccessFlags srcAccess,
                  VkAccessFlags dstAccess,
                  uint32_t srcQueueFamily = VK_QUEUE_FAMILY_IGNORED,
                  uint32_t dstQueueFamily = VK_QUEUE_FAMILY_IGNORED) {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = oldLayout;
    b.newLayout = newLayout;
    b.srcQueueFamilyIndex = srcQueueFamily;
    b.dstQueueFamilyIndex = dstQueueFamily;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void fillDispatch(WlVkDispatch& d, const VulkanInfo& info) {
    std::memset(&d, 0, sizeof(d));
    d.instance = info.instance;
    d.phys_dev = info.physicalDevice;
    d.device = info.device;
    d.graphics_qf = info.queueFamilyIndex;
    d.GetDeviceProcAddr = info.deviceProcAddr;

    d.GetPhysicalDeviceProperties = vkGetPhysicalDeviceProperties;
    d.GetPhysicalDeviceProperties2 = vkGetPhysicalDeviceProperties2;
    d.GetPhysicalDeviceMemoryProperties = vkGetPhysicalDeviceMemoryProperties;
    d.GetPhysicalDeviceFormatProperties = vkGetPhysicalDeviceFormatProperties;
    d.GetPhysicalDeviceQueueFamilyProperties = vkGetPhysicalDeviceQueueFamilyProperties;

    d.CreateBuffer = vkCreateBuffer;
    d.DestroyBuffer = vkDestroyBuffer;
    d.GetBufferMemoryRequirements = vkGetBufferMemoryRequirements;
    d.BindBufferMemory = vkBindBufferMemory;
    d.GetBufferDeviceAddress = vkGetBufferDeviceAddress;
    d.AllocateMemory = vkAllocateMemory;
    d.FreeMemory = vkFreeMemory;
    d.MapMemory = vkMapMemory;
    d.UnmapMemory = vkUnmapMemory;
    d.CreateImage = vkCreateImage;
    d.DestroyImage = vkDestroyImage;
    d.GetImageMemoryRequirements = vkGetImageMemoryRequirements;
    d.BindImageMemory = vkBindImageMemory;
    d.CreateImageView = vkCreateImageView;
    d.DestroyImageView = vkDestroyImageView;
    d.CreateSampler = vkCreateSampler;
    d.DestroySampler = vkDestroySampler;
    d.CreateShaderModule = vkCreateShaderModule;
    d.DestroyShaderModule = vkDestroyShaderModule;
    d.CreateDescriptorSetLayout = vkCreateDescriptorSetLayout;
    d.DestroyDescriptorSetLayout = vkDestroyDescriptorSetLayout;
    d.CreateDescriptorPool = vkCreateDescriptorPool;
    d.DestroyDescriptorPool = vkDestroyDescriptorPool;
    d.AllocateDescriptorSets = vkAllocateDescriptorSets;
    d.UpdateDescriptorSets = vkUpdateDescriptorSets;
    d.CmdBindDescriptorSets = vkCmdBindDescriptorSets;
    d.CreatePipelineLayout = vkCreatePipelineLayout;
    d.DestroyPipelineLayout = vkDestroyPipelineLayout;
    d.CreateComputePipelines = vkCreateComputePipelines;
    d.DestroyPipeline = vkDestroyPipeline;
    d.CmdBindPipeline = vkCmdBindPipeline;
    d.CmdPushConstants = vkCmdPushConstants;
    d.CmdDispatch = vkCmdDispatch;
    d.CmdPipelineBarrier = vkCmdPipelineBarrier;
    d.CmdPipelineBarrier2 = vkCmdPipelineBarrier2;
    d.CmdClearColorImage = vkCmdClearColorImage;
    d.CmdFillBuffer = vkCmdFillBuffer;
    d.CmdCopyBuffer = vkCmdCopyBuffer;
    d.CmdCopyImageToBuffer = vkCmdCopyImageToBuffer;
    d.CmdCopyBufferToImage = vkCmdCopyBufferToImage;
    d.CmdBlitImage = vkCmdBlitImage;
    d.CmdCopyImage = vkCmdCopyImage;
    d.DeviceWaitIdle = vkDeviceWaitIdle;

    d.CreateEvent = vkCreateEvent;
    d.DestroyEvent = vkDestroyEvent;
    d.SetEvent = vkSetEvent;
    d.ResetEvent = vkResetEvent;
    d.GetEventStatus = vkGetEventStatus;
    d.CmdSetEvent = vkCmdSetEvent;
    d.CmdResetEvent = vkCmdResetEvent;
    d.CmdWaitEvents = vkCmdWaitEvents;

    d.CreateQueryPool = vkCreateQueryPool;
    d.DestroyQueryPool = vkDestroyQueryPool;
    d.CmdResetQueryPool = vkCmdResetQueryPool;
    d.CmdWriteTimestamp = vkCmdWriteTimestamp;
    d.GetQueryPoolResults = vkGetQueryPoolResults;

    d.has_ext_ahb = 1;
    d.has_qf_foreign = 1;
    d.GetAndroidHardwareBufferPropertiesANDROID =
        reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
            info.deviceProcAddr != nullptr
                ? info.deviceProcAddr(info.device, "vkGetAndroidHardwareBufferPropertiesANDROID")
                : vkGetDeviceProcAddr(info.device, "vkGetAndroidHardwareBufferPropertiesANDROID"));

    VkPhysicalDeviceVulkan13Features f13{};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceVulkan12Features f12{};
    f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f12.pNext = &f13;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &f12;
    vkGetPhysicalDeviceFeatures2(info.physicalDevice, &f2);
    d.has_f16 = f12.shaderFloat16 == VK_TRUE ? 1 : 0;
    d.has_int_dot = f13.shaderIntegerDotProduct == VK_TRUE ? 1 : 0;
    d.has_sync2 = f13.synchronization2 == VK_TRUE ? 1 : 0;

    VkPhysicalDeviceVulkan13Properties p13{};
    p13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES;
    VkPhysicalDeviceVulkan11Properties p11{};
    p11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES;
    p11.pNext = &p13;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &p11;
    vkGetPhysicalDeviceProperties2(info.physicalDevice, &p2);
    const bool quadInCompute =
        (p11.subgroupSupportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT) != 0 &&
        (p11.subgroupSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0;
    d.has_compute_derivs = quadInCompute ? 1 : 0;
    d.subgroup_req_stages = p13.requiredSubgroupSizeStages;
    d.subgroup_min = p13.minSubgroupSize ? p13.minSubgroupSize : p11.subgroupSize;
    d.subgroup_max = p13.maxSubgroupSize ? p13.maxSubgroupSize : p11.subgroupSize;
    d.has_timestamps = 0;
    d.timestamp_period = 0.0f;
}

VkShaderModule createShaderModule(const uint32_t* code, size_t bytes) {
    State& g = state();
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g.vk.device, &ci, nullptr, &module) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return module;
}

bool createConversionPipeline(VkDescriptorSetLayout& dsl,
                              VkPipelineLayout& layout,
                              VkPipeline& pipeline,
                              VkDescriptorSet& set,
                              const uint32_t* code,
                              size_t codeBytes) {
    State& g = state();
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dsi{};
    dsi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsi.bindingCount = 2;
    dsi.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(g.vk.device, &dsi, nullptr, &dsl) != VK_SUCCESS) return false;

    VkPushConstantRange range{};
    range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    range.offset = 0;
    range.size = 16;
    VkPipelineLayoutCreateInfo pli{};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(g.vk.device, &pli, nullptr, &layout) != VK_SUCCESS) return false;

    VkShaderModule module = createShaderModule(code, codeBytes);
    if (module == VK_NULL_HANDLE) return false;
    VkComputePipelineCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = layout;
    const VkResult r = vkCreateComputePipelines(g.vk.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
    vkDestroyShaderModule(g.vk.device, module, nullptr);
    if (r != VK_SUCCESS) return false;

    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = g.descriptorPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &dsl;
    return vkAllocateDescriptorSets(g.vk.device, &dsai, &set) == VK_SUCCESS;
}

void destroyConversionState() {
    State& g = state();
    if (g.vk.device == VK_NULL_HANDLE) return;
    destroyOwnedImage(g.inputImage);
    destroyOwnedImage(g.depthImage);
    destroyOwnedImage(g.motionImage);
    destroyOwnedImage(g.outputImage);
    if (g.prepassFence != VK_NULL_HANDLE) vkDestroyFence(g.vk.device, g.prepassFence, nullptr);
    if (g.prepassPool != VK_NULL_HANDLE) vkDestroyCommandPool(g.vk.device, g.prepassPool, nullptr);
    if (g.descriptorPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(g.vk.device, g.descriptorPool, nullptr);
    if (g.inputPipeline != VK_NULL_HANDLE) vkDestroyPipeline(g.vk.device, g.inputPipeline, nullptr);
    if (g.outputPipeline != VK_NULL_HANDLE) vkDestroyPipeline(g.vk.device, g.outputPipeline, nullptr);
    if (g.inputLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(g.vk.device, g.inputLayout, nullptr);
    if (g.outputLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(g.vk.device, g.outputLayout, nullptr);
    if (g.inputDsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(g.vk.device, g.inputDsl, nullptr);
    if (g.outputDsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(g.vk.device, g.outputDsl, nullptr);
    if (g.sampler != VK_NULL_HANDLE) vkDestroySampler(g.vk.device, g.sampler, nullptr);

    g.inputImage = OwnedImage{};
    g.depthImage = OwnedImage{};
    g.motionImage = OwnedImage{};
    g.outputImage = OwnedImage{};
    g.depthCleared = false;
    g.prepassFence = VK_NULL_HANDLE;
    g.prepassPool = VK_NULL_HANDLE;
    g.prepassCmd = VK_NULL_HANDLE;
    g.descriptorPool = VK_NULL_HANDLE;
    g.inputPipeline = VK_NULL_HANDLE;
    g.outputPipeline = VK_NULL_HANDLE;
    g.inputLayout = VK_NULL_HANDLE;
    g.outputLayout = VK_NULL_HANDLE;
    g.inputDsl = VK_NULL_HANDLE;
    g.outputDsl = VK_NULL_HANDLE;
    g.inputSet = VK_NULL_HANDLE;
    g.outputSet = VK_NULL_HANDLE;
    g.sampler = VK_NULL_HANDLE;
}

bool createConversionState() {
    State& g = state();
    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(g.vk.device, &sci, nullptr, &g.sampler) != VK_SUCCESS) return false;

    VkDescriptorPoolSize sizes[2]{};
    sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sizes[0].descriptorCount = 2;
    sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    sizes[1].descriptorCount = 2;
    VkDescriptorPoolCreateInfo dpi{};
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.maxSets = 2;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(g.vk.device, &dpi, nullptr, &g.descriptorPool) != VK_SUCCESS) return false;

    if (!createConversionPipeline(g.inputDsl, g.inputLayout, g.inputPipeline, g.inputSet,
                                  k_fsr4_npu_input_spv, sizeof(k_fsr4_npu_input_spv))) {
        return false;
    }
    if (!createConversionPipeline(g.outputDsl, g.outputLayout, g.outputPipeline, g.outputSet,
                                  k_fsr4_npu_output_spv, sizeof(k_fsr4_npu_output_spv))) {
        return false;
    }

    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = g.vk.queueFamilyIndex;
    if (vkCreateCommandPool(g.vk.device, &cpi, nullptr, &g.prepassPool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cbi{};
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbi.commandPool = g.prepassPool;
    cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbi.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(g.vk.device, &cbi, &g.prepassCmd) != VK_SUCCESS) return false;

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(g.vk.device, &fci, nullptr, &g.prepassFence) != VK_SUCCESS) return false;

    if (!createOwnedImage(g.outputImage, kNpuOutWidth, kNpuOutHeight, VK_FORMAT_R16G16B16A16_SFLOAT,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return false;
    }
    return true;
}

bool ensureFrameImages(uint32_t width, uint32_t height) {
    State& g = state();
    if (g.inputImage.image != VK_NULL_HANDLE && g.inputImage.width == width &&
        g.inputImage.height == height) {
        return true;
    }
    destroyOwnedImage(g.inputImage);
    destroyOwnedImage(g.depthImage);
    destroyOwnedImage(g.motionImage);
    g.depthCleared = false;
    if (!createOwnedImage(g.inputImage, width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return false;
    }
    if (!createOwnedImage(g.depthImage, width, height, VK_FORMAT_R32_SFLOAT,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        destroyOwnedImage(g.inputImage);
        return false;
    }
    if (!createOwnedImage(g.motionImage, width, height, VK_FORMAT_R16G16_SFLOAT,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        destroyOwnedImage(g.inputImage);
        destroyOwnedImage(g.depthImage);
        return false;
    }
    return true;
}

VkResult submitPrepass(VkFence fence) {
    State& g = state();
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.prepassCmd;
    if (g.submitHook != nullptr) {
        return g.submitHook(g.vk.queue, &si, fence);
    }
    return vkQueueSubmit(g.vk.queue, 1, &si, fence);
}

bool waitPrepassFence() {
    State& g = state();
    const VkResult r = vkWaitForFences(g.vk.device, 1, &g.prepassFence, VK_TRUE, 1'000'000'000ULL);
    if (r != VK_SUCCESS) {
        LOGW("prepass fence wait failed res=%d", r);
        return false;
    }
    return true;
}

bool restoreSourceAfterFailure(VkImage srcImage, bool externalSource) {
    State& g = state();
    if (vkResetCommandBuffer(g.prepassCmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(g.prepassCmd, &bi) != VK_SUCCESS) return false;
    if (externalSource) {
        imageBarrier(g.prepassCmd, srcImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_SHADER_READ_BIT, 0,
                     g.vk.queueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    } else {
        imageBarrier(g.prepassCmd, srcImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
    }
    if (vkEndCommandBuffer(g.prepassCmd) != VK_SUCCESS) return false;
    vkResetFences(g.vk.device, 1, &g.prepassFence);
    if (submitPrepass(g.prepassFence) != VK_SUCCESS) return false;
    return waitPrepassFence();
}

void logNpuStateOnce(int stateValue) {
    State& g = state();
    if (stateValue == g.lastNpuState) return;
    g.lastNpuState = stateValue;
    if (stateValue == 1) {
        LOGI("FSR4 Lite HTP graph compiling in background (GPU upscaler remains active)");
    } else if (stateValue == 2) {
        LOGI("FSR4 Lite HTP graph ready; NPU upscaling active");
    } else if (stateValue == -1) {
        LOGW("FSR4 Lite HTP unavailable (%s); falling back to GPU upscaler",
             g.lite != nullptr ? wl_fsr412_lite_npu_state(g.lite) : "no context");
    }
}

} // namespace

void setSubmitHook(SubmitHook hook) {
    state().submitHook = hook;
}

bool configure(const VulkanInfo& vk, const std::string& fsr4Dir) {
    State& g = state();
    std::lock_guard<std::mutex> lock(g.mutex);
    if (g.configured && g.vk.device == vk.device && g.fsr4Dir == fsr4Dir) {
        return g.lite != nullptr;
    }
    if (g.lite != nullptr) {
        // Previous context must have been shut down before configure.
        return false;
    }
    if (vk.device == VK_NULL_HANDLE || fsr4Dir.empty()) return false;

    g.vk = vk;
    g.fsr4Dir = fsr4Dir;
    fillDispatch(g.dispatch, vk);
    if (!g.dispatch.has_f16 || !g.dispatch.has_int_dot || !g.dispatch.has_compute_derivs) {
        LOGW("FSR4 Lite prerequisites missing (f16=%d intDot=%d quadCompute=%d)",
             g.dispatch.has_f16, g.dispatch.has_int_dot, g.dispatch.has_compute_derivs);
        return false;
    }
    if (!createConversionState()) {
        LOGW("failed to create NPU conversion resources");
        destroyConversionState();
        return false;
    }
    g.lite = wl_fsr412_lite_create(&g.dispatch, g.fsr4Dir.c_str(), "balanced", 0, 0);
    if (g.lite == nullptr || !wl_fsr412_lite_is_gpu_ready(g.lite)) {
        LOGW("FSR4 Lite pipeline unavailable: %s",
             g.lite != nullptr ? wl_fsr412_lite_fail_reason(g.lite) : "create failed");
        if (g.lite != nullptr) {
            wl_fsr412_lite_destroy(g.lite);
            g.lite = nullptr;
        }
        destroyConversionState();
        return false;
    }
    g.configured = true;
    g.lastNpuState = 0;
    g.failureLogged = false;
    g.npuFrames = 0;
    // Start HTP graph compilation early so the first eligible frame can use it.
    (void)wl_fsr412_lite_prepare_npu(g.lite);
    LOGI("FSR4 Lite configured dir=%s (HTP graph preparing)", fsr4Dir.c_str());
    return true;
}

void shutdown() {
    State& g = state();
    std::lock_guard<std::mutex> lock(g.mutex);
    destroyConversionState();
    if (g.lite != nullptr) {
        const char* npuState = wl_fsr412_lite_npu_state(g.lite);
        if (npuState != nullptr && std::strcmp(npuState, "compiling") == 0) {
            // 首次运行会在后台编译 QNN 图；此时销毁会阻塞或触发竞争，直接泄漏该上下文。
            LOGW("NPU graph still compiling; leaking FSR4 Lite context instead of blocking reset");
        } else {
            wl_fsr412_lite_destroy(g.lite);
        }
        g.lite = nullptr;
    }
    g.configured = false;
    g.fsr4Dir.clear();
    g.vk = VulkanInfo{};
    g.lastNpuState = 0;
    g.failureLogged = false;
    g.npuFrames = 0;
}

void abandon() {
    State& g = state();
    std::lock_guard<std::mutex> lock(g.mutex);
    g.lite = nullptr;
    g.configured = false;
    g.fsr4Dir.clear();
    g.vk = VulkanInfo{};
    g.inputImage = OwnedImage{};
    g.depthImage = OwnedImage{};
    g.motionImage = OwnedImage{};
    g.outputImage = OwnedImage{};
    g.prepassFence = VK_NULL_HANDLE;
    g.prepassPool = VK_NULL_HANDLE;
    g.prepassCmd = VK_NULL_HANDLE;
    g.descriptorPool = VK_NULL_HANDLE;
    g.inputPipeline = VK_NULL_HANDLE;
    g.outputPipeline = VK_NULL_HANDLE;
    g.inputLayout = VK_NULL_HANDLE;
    g.outputLayout = VK_NULL_HANDLE;
    g.inputDsl = VK_NULL_HANDLE;
    g.outputDsl = VK_NULL_HANDLE;
    g.inputSet = VK_NULL_HANDLE;
    g.outputSet = VK_NULL_HANDLE;
    g.sampler = VK_NULL_HANDLE;
}

bool isConfigured() {
    State& g = state();
    return g.configured && g.lite != nullptr;
}

bool isReady() {
    State& g = state();
    if (!g.configured || g.lite == nullptr) return false;
    const int st = wl_fsr412_lite_is_npu_ready(g.lite);
    const char* npuState = wl_fsr412_lite_npu_state(g.lite);
    int logState = st ? 2 : 1;
    if (npuState != nullptr && std::strcmp(npuState, "compiling") != 0 &&
        std::strcmp(npuState, "ready") != 0) {
        logState = -1;
    }
    logNpuStateOnce(logState);
    if (!st) return false;
    return wl_fsr412_lite_sync_ready(g.lite) != 0;
}

bool isEligible(uint32_t srcWidth,
                uint32_t srcHeight,
                VkFormat srcFormat,
                uint32_t dstWidth,
                uint32_t dstHeight,
                VkFormat dstFormat,
                bool hdrPassthrough) {
    if (hdrPassthrough) return false;
    if (srcFormat != VK_FORMAT_R8G8B8A8_UNORM || dstFormat != VK_FORMAT_R8G8B8A8_UNORM) return false;
    if (dstWidth != kNpuOutWidth || dstHeight != kNpuOutHeight) return false;
    if (srcWidth < kMinRenderWidth || srcHeight < kMinRenderHeight) return false;
    if (srcWidth > kNpuOutWidth || srcHeight > kNpuOutHeight) return false;
    return true;
}

bool recordUpscale(VkCommandBuffer cmd,
                   VkImage srcImage,
                   VkImageView srcView,
                   VkFormat srcFormat,
                   uint32_t srcWidth,
                   uint32_t srcHeight,
                   bool externalSource,
                   VkImage dstImage,
                   VkImageView dstView,
                   VkFormat dstFormat,
                   uint32_t dstWidth,
                   uint32_t dstHeight) {
    State& g = state();
    if (!g.configured || g.lite == nullptr || cmd == VK_NULL_HANDLE ||
        srcImage == VK_NULL_HANDLE || srcView == VK_NULL_HANDLE || dstImage == VK_NULL_HANDLE) {
        return false;
    }
    if (!isReady()) return false;
    if (!ensureFrameImages(srcWidth, srcHeight)) return false;

    // Input conversion descriptor set: sampled source -> linear RGBA16F input image.
    VkDescriptorImageInfo srcInfo{};
    srcInfo.sampler = g.sampler;
    srcInfo.imageView = srcView;
    srcInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo inDstInfo{};
    inDstInfo.imageView = g.inputImage.view;
    inDstInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet inWrites[2]{};
    inWrites[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    inWrites[0].dstSet = g.inputSet;
    inWrites[0].dstBinding = 0;
    inWrites[0].descriptorCount = 1;
    inWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    inWrites[0].pImageInfo = &srcInfo;
    inWrites[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    inWrites[1].dstSet = g.inputSet;
    inWrites[1].dstBinding = 1;
    inWrites[1].descriptorCount = 1;
    inWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    inWrites[1].pImageInfo = &inDstInfo;
    vkUpdateDescriptorSets(g.vk.device, 2, inWrites, 0, nullptr);

    // Output conversion descriptor set: RGBA16F output image -> sRGB RGBA8 destination.
    VkDescriptorImageInfo outSrcInfo{};
    outSrcInfo.sampler = g.sampler;
    outSrcInfo.imageView = g.outputImage.view;
    outSrcInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo outDstInfo{};
    outDstInfo.imageView = dstView;
    outDstInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet outWrites[2]{};
    outWrites[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    outWrites[0].dstSet = g.outputSet;
    outWrites[0].dstBinding = 0;
    outWrites[0].descriptorCount = 1;
    outWrites[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    outWrites[0].pImageInfo = &outSrcInfo;
    outWrites[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    outWrites[1].dstSet = g.outputSet;
    outWrites[1].dstBinding = 1;
    outWrites[1].descriptorCount = 1;
    outWrites[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    outWrites[1].pImageInfo = &outDstInfo;
    vkUpdateDescriptorSets(g.vk.device, 2, outWrites, 0, nullptr);

    // ---- Prepass command buffer: source -> RGBA16F, then FSR4 Lite prepass -> NPU scratch ----
    if (vkResetCommandBuffer(g.prepassCmd, 0) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(g.prepassCmd, &bi) != VK_SUCCESS) return false;

    if (externalSource) {
        imageBarrier(g.prepassCmd, srcImage, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT,
                     VK_QUEUE_FAMILY_EXTERNAL, g.vk.queueFamilyIndex);
    } else {
        imageBarrier(g.prepassCmd, srcImage, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    imageBarrier(g.prepassCmd, g.inputImage.image, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);

    if (!g.depthCleared) {
        VkClearColorValue depthClear{};
        depthClear.float32[0] = 0.5f;
        VkClearColorValue motionClear{};
        std::memset(&motionClear, 0, sizeof(motionClear));
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        imageBarrier(g.prepassCmd, g.depthImage.image, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        imageBarrier(g.prepassCmd, g.motionImage.image, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdClearColorImage(g.prepassCmd, g.depthImage.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &depthClear, 1, &range);
        vkCmdClearColorImage(g.prepassCmd, g.motionImage.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &motionClear, 1, &range);
        imageBarrier(g.prepassCmd, g.depthImage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_SHADER_READ_BIT);
        imageBarrier(g.prepassCmd, g.motionImage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_SHADER_READ_BIT);
        g.depthCleared = true;
    }

    const uint32_t inPc[3] = {srcWidth, srcHeight, 2u}; // SDR sRGB UNORM source
    vkCmdBindPipeline(g.prepassCmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.inputPipeline);
    vkCmdBindDescriptorSets(g.prepassCmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.inputLayout, 0, 1,
                            &g.inputSet, 0, nullptr);
    vkCmdPushConstants(g.prepassCmd, g.inputLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(inPc), inPc);
    vkCmdDispatch(g.prepassCmd, (srcWidth + 7u) / 8u, (srcHeight + 7u) / 8u, 1);

    imageBarrier(g.prepassCmd, g.inputImage.image, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (!wl_fsr412_lite_sync_prepass(g.lite, g.prepassCmd, g.inputImage.view, g.depthImage.view,
                                     g.motionImage.view, srcWidth, srcHeight,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
        restoreSourceAfterFailure(srcImage, externalSource);
        return false;
    }
    if (vkEndCommandBuffer(g.prepassCmd) != VK_SUCCESS) return false;
    vkResetFences(g.vk.device, 1, &g.prepassFence);
    if (submitPrepass(g.prepassFence) != VK_SUCCESS) {
        restoreSourceAfterFailure(srcImage, externalSource);
        return false;
    }
    if (!waitPrepassFence()) {
        restoreSourceAfterFailure(srcImage, externalSource);
        return false;
    }

    double htpMs = 0.0;
    if (!wl_fsr412_lite_sync_exec(g.lite, &htpMs)) {
        if (!restoreSourceAfterFailure(srcImage, externalSource)) {
            LOGW("failed to restore source layout after HTP error");
        }
        return false;
    }
    g.lastHtpMs = htpMs;

    // ---- Main command buffer: K1/K2 postpass + output conversion ----
    imageBarrier(cmd, g.outputImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                 VK_ACCESS_SHADER_WRITE_BIT);
    if (!wl_fsr412_lite_sync_postpass(g.lite, cmd, g.inputImage.view, g.depthImage.view,
                                      g.motionImage.view, g.outputImage.view, srcWidth, srcHeight,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
        return false;
    }
    imageBarrier(cmd, g.outputImage.image, VK_IMAGE_LAYOUT_GENERAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
    imageBarrier(cmd, dstImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                 VK_ACCESS_SHADER_WRITE_BIT);

    const uint32_t outPc[2] = {dstWidth, dstHeight};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.outputPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.outputLayout, 0, 1,
                            &g.outputSet, 0, nullptr);
    vkCmdPushConstants(cmd, g.outputLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(outPc), outPc);
    vkCmdDispatch(cmd, (dstWidth + 15u) / 16u, (dstHeight + 15u) / 16u, 1);

    if (externalSource) {
        imageBarrier(cmd, srcImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_SHADER_READ_BIT, 0,
                     g.vk.queueFamilyIndex, VK_QUEUE_FAMILY_EXTERNAL);
    } else {
        imageBarrier(cmd, srcImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_SHADER_READ_BIT, 0);
    }

    g.npuFrames += 1;
    if (g.npuFrames == 1 || (g.npuFrames % 600) == 0) {
        LOGI("FSR4 Lite NPU upscale frames=%llu src=%ux%u dst=%ux%u htp=%.2fms",
             static_cast<unsigned long long>(g.npuFrames), srcWidth, srcHeight, dstWidth, dstHeight,
             htpMs);
    }
    (void)srcFormat;
    (void)dstFormat;
    return true;
}

} // namespace FramegenPipeline::NpuUpscaler
