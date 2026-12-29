#pragma once

#include <vulkan/vulkan_core.h>

#include <cstddef>
#include <cstdint>

namespace FramegenPipeline::FsrUpscaler {

constexpr float kDefaultRcasSharpnessStops = 0.25F;
constexpr uint32_t kWorkRegionDim = 16;
constexpr uint32_t kSgsrWorkRegionDim = 8;

struct ShaderBlob {
    const uint32_t* code{nullptr};
    size_t size{0};
    const char* name{nullptr};
};

struct EasuPushConstants {
    uint32_t const0[4]{};
    uint32_t const1[4]{};
    uint32_t const2[4]{};
    uint32_t const3[4]{};
};

struct RcasPushConstants {
    uint32_t const0[4]{};
};

// SGSR1 与 FSR1 共用 64 字节 push constant range（24 <= 64），按同一 pipeline layout 绑定。
struct SgsrPushConstants {
    uint32_t viewportInfo[4]{}; // 1/srcW, 1/srcH, srcW, srcH
    uint32_t dstWidth{0};
    uint32_t dstHeight{0};
};

static_assert(sizeof(EasuPushConstants) == 64);
static_assert(sizeof(RcasPushConstants) == 16);
static_assert(sizeof(SgsrPushConstants) == 24);

ShaderBlob easuShaderForIntermediateFormat(VkFormat format);
ShaderBlob rcasShaderForOutputFormat(VkFormat format);
ShaderBlob sgsrShaderForOutputFormat(VkFormat format);
ShaderBlob copyShaderForOutputFormat(VkFormat format);

EasuPushConstants buildEasuConstants(uint32_t srcWidth,
                                     uint32_t srcHeight,
                                     uint32_t dstWidth,
                                     uint32_t dstHeight);
RcasPushConstants buildRcasConstants(float sharpnessStops = kDefaultRcasSharpnessStops);
SgsrPushConstants buildSgsrConstants(uint32_t srcWidth,
                                     uint32_t srcHeight,
                                     uint32_t dstWidth,
                                     uint32_t dstHeight);

VkPushConstantRange pushConstantRange();
uint32_t dispatchGroupCount(uint32_t pixels);
uint32_t sgsrDispatchGroupCount(uint32_t pixels);

} // namespace FramegenPipeline::FsrUpscaler
