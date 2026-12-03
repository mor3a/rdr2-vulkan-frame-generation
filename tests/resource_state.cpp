#include "resource_state.h"
#include <cassert>
#include <cstdio>
namespace fgvk {
static Config g_cfg;
const Config& Cfg(){return g_cfg;}
void HudCaptureForgetCommand(VkCommandBuffer){}
void ForgetFGCommand(VkCommandBuffer){}
void ExecuteFGCommands(VkCommandBuffer,uint32_t,const VkCommandBuffer*){}
}
namespace {
uintptr_t nextHandle=100;
VKAPI_ATTR VkResult VKAPI_CALL MockCreateImage(VkDevice,const VkImageCreateInfo*,const VkAllocationCallbacks*,VkImage* out){
  *out=(VkImage)(++nextHandle);return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL MockDestroyImage(VkDevice,VkImage,const VkAllocationCallbacks*){}
}
int main(){
  using namespace fgvk;
  resource_detail::createImage=MockCreateImage;
  resource_detail::destroyImage=MockDestroyImage;
  VkDevice dev=(VkDevice)1;
  VkImage depth{},mv{};
  VkImageCreateInfo dci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};dci.format=VK_FORMAT_D32_SFLOAT_S8_UINT;dci.extent={1920,1080,1};dci.usage=VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
  VkImageCreateInfo mci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};mci.format=VK_FORMAT_R16G16_SFLOAT;mci.extent={1920,1080,1};mci.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
  assert(TrackCreateImage(dev,&dci,nullptr,&depth)==VK_SUCCESS);
  assert(TrackCreateImage(dev,&mci,nullptr,&mv)==VK_SUCCESS);
  // Untracked initial fallback resolves by resource aspect class.
  assert(FindReadableFallbackLayout(depth,true)==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
  assert(FindReadableFallbackLayout(mv,false)==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  // Observe readable layouts in cmd1, then overwrite submitted with attachment layouts from cmd2.
  VkCommandBuffer cmd1=(VkCommandBuffer)11,cmd2=(VkCommandBuffer)12;
  VkImageSubresourceRange dr{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1},mr{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
  ObserveBarrier(cmd1,depth,VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,dr);
  ObserveBarrier(cmd1,mv,VK_IMAGE_LAYOUT_GENERAL,mr);
  CommitCommands(1,&cmd1);
  ObserveBarrier(cmd2,depth,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,dr);
  ObserveBarrier(cmd2,mv,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,mr);
  CommitCommands(1,&cmd2);
  assert(FindReadableFallbackLayout(depth,true)==VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
  assert(FindReadableFallbackLayout(mv,false)==VK_IMAGE_LAYOUT_GENERAL);
  TrackDestroyImage(dev,mv,nullptr);
  assert(resource_detail::lastReadable.find(mv)==resource_detail::lastReadable.end());
  assert(FindReadableFallbackLayout(mv,false)==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  std::puts("Resource state lastReadable fallback & cleanup: PASS");
  return 0;
}
