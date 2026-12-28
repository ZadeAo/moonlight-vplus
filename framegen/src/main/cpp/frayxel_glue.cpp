// Binds Frayxel's thread-local Vulkan dispatch table (frayxel/vk_host.h) to the
// host device created by volk in framegen_pipeline.cpp. Frayxel's
// vk.cpp is compiled with VK_NO_PROTOTYPES and only calls through fx_vk_host.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES 1
#endif
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif

#include <string.h>

#define FX_VK_HOST_NO_MACROS
#include "frayxel/vk_host.h"

thread_local FxVkHost fx_vk_host;

namespace {
void* lookupEntry(VkDevice dev, VkInstance instance, PFN_vkGetInstanceProcAddr gipa,
                  PFN_vkGetDeviceProcAddr gdpa, const char* name) {
    if (gdpa != nullptr && dev != VK_NULL_HANDLE) {
        void* p = reinterpret_cast<void*>(gdpa(dev, name));
        if (p != nullptr) return p;
    }
    if (gipa != nullptr && instance != VK_NULL_HANDLE) {
        return reinterpret_cast<void*>(gipa(instance, name));
    }
    return nullptr;
}
} // namespace

int frayxel_vk_host_bind(VkDevice dev, VkInstance instance,
                         PFN_vkGetInstanceProcAddr gipa,
                         PFN_vkGetDeviceProcAddr gdpa) {
    if (dev == VK_NULL_HANDLE || instance == VK_NULL_HANDLE || gipa == nullptr) {
        return 0;
    }
    FxVkHost h;
    memset(&h, 0, sizeof(h));

    auto iproc = [&](const char* name) -> void* {
        return reinterpret_cast<void*>(gipa(instance, name));
    };
    auto dproc = [&](const char* name) -> void* {
        return lookupEntry(dev, instance, gipa, gdpa, name);
    };

    h.vkGetPhysicalDeviceFeatures =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(iproc("vkGetPhysicalDeviceFeatures"));
    h.vkGetPhysicalDeviceFormatProperties =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(iproc("vkGetPhysicalDeviceFormatProperties"));
    h.vkGetPhysicalDeviceMemoryProperties =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(iproc("vkGetPhysicalDeviceMemoryProperties"));
    h.vkGetPhysicalDeviceProperties =
        reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(iproc("vkGetPhysicalDeviceProperties"));
    h.vkGetPhysicalDeviceQueueFamilyProperties =
        reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            iproc("vkGetPhysicalDeviceQueueFamilyProperties"));
    if (h.vkGetPhysicalDeviceFeatures == nullptr ||
        h.vkGetPhysicalDeviceFormatProperties == nullptr ||
        h.vkGetPhysicalDeviceMemoryProperties == nullptr ||
        h.vkGetPhysicalDeviceProperties == nullptr ||
        h.vkGetPhysicalDeviceQueueFamilyProperties == nullptr) {
        return 0;
    }

#define DEV(x)                                              \
    h.x = reinterpret_cast<PFN_##x>(dproc(#x));             \
    if (h.x == nullptr) return 0

    DEV(vkAllocateDescriptorSets);
    DEV(vkAllocateMemory);
    DEV(vkBindBufferMemory);
    DEV(vkBindImageMemory);
    DEV(vkCmdBindDescriptorSets);
    DEV(vkCmdBindPipeline);
    DEV(vkCmdCopyImage);
    DEV(vkCmdDispatch);
    DEV(vkCmdPipelineBarrier);
    DEV(vkCmdResetQueryPool);
    DEV(vkCmdWriteTimestamp);
    DEV(vkCreateBuffer);
    DEV(vkCreateComputePipelines);
    DEV(vkCreateDescriptorPool);
    DEV(vkCreateDescriptorSetLayout);
    DEV(vkCreateImage);
    DEV(vkCreateImageView);
    DEV(vkCreatePipelineLayout);
    DEV(vkCreateQueryPool);
    DEV(vkCreateSampler);
    DEV(vkCreateShaderModule);
    DEV(vkDestroyBuffer);
    DEV(vkDestroyDescriptorPool);
    DEV(vkDestroyDescriptorSetLayout);
    DEV(vkDestroyImage);
    DEV(vkDestroyImageView);
    DEV(vkDestroyPipeline);
    DEV(vkDestroyPipelineLayout);
    DEV(vkDestroyQueryPool);
    DEV(vkDestroySampler);
    DEV(vkDestroyShaderModule);
    DEV(vkFreeMemory);
    DEV(vkGetBufferMemoryRequirements);
    DEV(vkGetFenceStatus);
    DEV(vkGetImageMemoryRequirements);
    DEV(vkGetImageMemoryRequirements2);
    DEV(vkGetQueryPoolResults);
    DEV(vkMapMemory);
    DEV(vkUnmapMemory);
    DEV(vkUpdateDescriptorSets);
#undef DEV

    fx_vk_host = h;
    return 1;
}
