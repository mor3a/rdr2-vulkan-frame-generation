#pragma once
#include <vulkan/vulkan.h>
#include <sl.h>
#include "resource_state.h"
#include <cstdint>

namespace fgvk {
bool AnrLoad();
void AnrDisable();
void RequestAnrRestart();
bool AnrRestartPending();
void AnrPlanInstance(const VkInstanceCreateInfo* ci, PFN_vkGetInstanceProcAddr gipa,
                     VkInstanceCreateInfo& outInfo, VkApplicationInfo& outApp,
                     const VkInstanceCreateInfo*& selected);
bool AnrPlanDevice(VkInstance instance, VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, VkDeviceCreateInfo& planned);
void AnrDeviceReady(VkInstance instance, VkPhysicalDevice pd, VkDevice device, uint32_t graphicsFamily,
                    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa);
VkResult AnrCreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                            const VkAllocationCallbacks* allocator, VkSwapchainKHR* out);
PFN_vkVoidFunction AnrOverride(const char* name);
bool AnrPrepare(VkCommandBuffer cmd, VkImage depth, VkImageView depthView,
                VkImage mv, VkImageView mvView, VkFormat depthFmt, VkFormat mvFmt,
                uint32_t dw, uint32_t dh, uint32_t mw, uint32_t mh,
                uint32_t renderW, uint32_t renderH, uint32_t activeMvW, uint32_t activeMvH,
                uint32_t depthX, uint32_t depthY, uint32_t mvX, uint32_t mvY,
                float jx, float jy, float sx, float sy,
                const ImageState& ds, const ImageState& ms,
                const sl::Constants& camera, int flags);
void AnrExecuteCommands(VkCommandBuffer primary, uint32_t count, const VkCommandBuffer* secondary);
void AnrOnSubmit(uint32_t count, const VkCommandBuffer* cmds);
void AnrForgetCommand(VkCommandBuffer cmd);
VkResult AnrPresent(VkQueue queue, const VkPresentInfoKHR* pi, bool evalSeen);
}
