#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include "dlss_nr_config.h"

namespace fgvk {

struct DlssNrFrame {
  VkImage colorImage{};
  VkImageView colorView{};
  VkFormat colorFormat{VK_FORMAT_UNDEFINED};
  VkImageLayout colorLayout{VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  uint32_t colorW{};
  uint32_t colorH{};
  uint32_t colorX{};
  uint32_t colorY{};

  VkImage outputImage{};
  VkImageView outputView{};
  VkFormat outputFormat{VK_FORMAT_UNDEFINED};
  uint32_t outW{};
  uint32_t outH{};

  VkImage depthImage{};
  VkImageView depthView{};
  VkFormat depthFormat{VK_FORMAT_UNDEFINED};
  uint32_t depthW{};
  uint32_t depthH{};
  uint32_t depthX{};
  uint32_t depthY{};
  uint32_t renderW{};
  uint32_t renderH{};

  VkImage mvecImage{};
  VkImageView mvecView{};
  VkFormat mvecFormat{VK_FORMAT_UNDEFINED};
  uint32_t mvecW{};
  uint32_t mvecH{};
  uint32_t mvecX{};
  uint32_t mvecY{};
  uint32_t activeMvW{};
  uint32_t activeMvH{};

  float mvScaleX{1.0f};
  float mvScaleY{1.0f};
  int featureFlags{};
  uint32_t reset{};
};

enum class DlssNrState : uint8_t {
  Disabled = 0,
  DllMissing = 1,
  BridgeMissing = 2,
  OptiScalerActive = 3,
  UnsupportedFormat = 4,
  Failed = 5,
  Ready = 6,
  Active = 7,
  PerformancePaused = 8,
};

struct DlssNrStatus {
  DlssNrState state{DlssNrState::Disabled};
  bool available{false};
  bool active{false};
  bool optiScalerActive{false};
  bool failed{false};
  uint32_t lastError{0};
  uint32_t outW{0};
  uint32_t outH{0};
  uint32_t netW{0};
  uint32_t netH{0};
  uint64_t vramMB{0};
  int activePasses{1};
  char dllVersion[40]{};
  char statusText[160]{};
};

bool DlssNrPlanDevice(VkInstance instance, VkPhysicalDevice pd, const VkDeviceCreateInfo* ci,
                      VkDeviceCreateInfo& planned, PFN_vkGetInstanceProcAddr gipa);
void DlssNrDeviceReady(VkInstance instance, VkPhysicalDevice pd, VkDevice device,
                       PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa);
bool DlssNrApplyPreDlss(VkCommandBuffer cmd, const DlssNrFrame& frame,
                        VkImage& outImage, VkImageView& outView, VkFormat& outFormat,
                        uint32_t& outW, uint32_t& outH);
bool DlssNrApply(VkCommandBuffer cmd, const DlssNrFrame& frame);
void DlssNrRecordFinishedInputs(VkCommandBuffer cmd, const DlssNrFrame& frame,
                                VkImageLayout depthLayout, VkImageUsageFlags depthUsage,
                                VkImageLayout mvecLayout, VkImageUsageFlags mvecUsage,
                                uint64_t evalSerial);
bool DlssNrApplyFinishedPicture(VkCommandBuffer cmd, VkImage targetImage, VkImageView targetView,
                                  VkFormat targetFormat, VkImageLayout currentLayout,
                                  uint32_t width, uint32_t height);
bool DlssNrFinishedNeedsPresentFallback(VkImage targetImage);
void DlssNrFinishedImageAcquired(VkImage image);
void DlssNrFinishedExecuteCommands(VkCommandBuffer primary, uint32_t count, const VkCommandBuffer* secondary);
void DlssNrFinishedOnSubmit(uint32_t count, const VkCommandBuffer* cmds);
void DlssNrFinishedForgetCommand(VkCommandBuffer cmd);
void DlssNrFinishedResetImages();
bool DlssNrFinishedPictureWanted();
bool DlssNrDllPresent();
void DlssNrShutdown();
DlssNrStatus GetDlssNrStatus();

} // namespace fgvk
