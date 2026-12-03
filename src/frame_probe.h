#pragma once
#include <cstdint>
#include <vulkan/vulkan.h>
namespace fgvk {
enum class FrameProbeKind {Output,Colour,Motion};
void FrameProbeRecord(VkCommandBuffer,FrameProbeKind,VkImage,VkImageLayout,uint32_t x,uint32_t y,uint32_t w,uint32_t h,uint32_t token);
void FrameProbeSubmitted(uint32_t count,const VkCommandBuffer*,uint32_t token);
void FrameProbeTick(uint32_t token);
}
