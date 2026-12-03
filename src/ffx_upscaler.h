#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
namespace fgvk {
// One image handed to the AMD FidelityFX SDK upscaler. image==VK_NULL_HANDLE means "not provided".
struct FfxUpscaleImage {
  VkImage image{};
  VkFormat format=VK_FORMAT_UNDEFINED;
  VkImageUsageFlags usage=0;
  uint32_t width=0,height=0;
  uint32_t state=0;   // FfxApiResourceStates
};
// Fixed per game FSR 2 context.
struct FfxUpscaleSetup {
  VkDevice device{};
  VkPhysicalDevice physical{};
  PFN_vkGetDeviceProcAddr getDeviceProc{};
  uint32_t flags=0;   // FfxApiCreateContextUpscaleFlags (same bits as the game's FSR 2 flags 0..6)
  uint32_t maxRenderW=0,maxRenderH=0,displayW=0,displayH=0;
};
struct FfxUpscaleCall {
  VkCommandBuffer cmd{};
  FfxUpscaleImage color,depth,motion,exposure,reactive,composition,output;
  float jitterX=0,jitterY=0,mvScaleX=0,mvScaleY=0;
  uint32_t renderW=0,renderH=0;
  bool sharpen=false;float sharpness=0;
  float frameTimeMs=16.7f,preExposure=1.f;
  bool reset=false;
  float cameraNear=0,cameraFar=0,fovY=0;
};
// Records the upscale into call.cmd. False = nothing recorded; the caller runs the game's FSR 2.
// key identifies the game's FSR 2 context.
bool FfxUpscaleDispatch(const void* key,const FfxUpscaleSetup& setup,const FfxUpscaleCall& call,bool fsr3Only);
// The game destroys its FSR 2 context only after the GPU is idle; release ours with it.
void FfxUpscaleRelease(const void* key);
// Active version name for the menu ("" when the game's FSR 2 runs).
const char* FfxUpscaleActiveName();
// FSR 3 and newer versions the SDK offered for this GPU, newest first ("3.1.6", ...).
// Empty until the first upscale created a context.
size_t FfxUpscaleVersionCount();
bool FfxUpscaleVersionName(size_t index,char* out,size_t size);
// "" = best available. Applies live: the next upscale builds a context for that version and
// the old one is destroyed only after the GPU has finished with it. Saved as FSRVersion.
void FfxUpscaleRequestVersion(const char* name);
void FfxUpscaleRequestedVersion(char* out,size_t size);
// True when the requested version could not be created and another one runs.
bool FfxUpscaleFellBack();
}
