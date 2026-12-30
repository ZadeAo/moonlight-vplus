#pragma once

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <string>

namespace FramegenPipeline::NpuUpscaler {

struct VulkanInfo {
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physicalDevice{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue queue{VK_NULL_HANDLE};
    uint32_t queueFamilyIndex{UINT32_MAX};
    PFN_vkGetInstanceProcAddr instanceProcAddr{nullptr};
    PFN_vkGetDeviceProcAddr deviceProcAddr{nullptr};
};

using SubmitHook = VkResult (*)(VkQueue queue, const VkSubmitInfo* submit, VkFence fence);

void setSubmitHook(SubmitHook hook);

// Creates the FSR 4.1 Lite pipeline for the current Vulkan context. Safe to call repeatedly;
// call shutdown() before the Vulkan device is destroyed.
bool configure(const VulkanInfo& vk, const std::string& fsr4Dir);
void shutdown();
void abandon();
bool isConfigured();

// True when the NPU graph is compiled and zero-copy bound. Progresses lazy NPU init.
bool isReady();

// Whether this frame can be handled by FSR4 Lite on HTP (SDR RGBA8 -> 1920x1080).
bool isEligible(uint32_t srcWidth,
                uint32_t srcHeight,
                VkFormat srcFormat,
                uint32_t dstWidth,
                uint32_t dstHeight,
                VkFormat dstFormat,
                bool hdrPassthrough);

// Records the complete FSR4 Lite NPU upscale into `cmd` (plus its own prepass submission).
// Returns false when the caller must fall back to the existing GPU upscaler; no commands are
// recorded into `cmd` in that case.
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
                   uint32_t dstHeight);

// Two-slot async pipeline: startAsync submits the GPU prepass for one slot and queues HTP on a
// dedicated worker thread without waiting. waitPostpass waits that slot's HTP result and records
// postpass + output conversion into the caller command buffer. releaseSlot frees the slot after
// the caller's command buffer has finished reading the destination image.
int  startAsync(VkImage srcImage,
                VkImageView srcView,
                VkFormat srcFormat,
                uint32_t srcWidth,
                uint32_t srcHeight,
                bool externalSource);
bool waitPostpass(int slot,
                  VkCommandBuffer cmd,
                  VkImage dstImage,
                  VkImageView dstView,
                  VkFormat dstFormat,
                  uint32_t dstWidth,
                  uint32_t dstHeight,
                  bool* outUsedNpu);
void releaseSlot(int slot);

} // namespace FramegenPipeline::NpuUpscaler
