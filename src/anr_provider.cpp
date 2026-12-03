#include "anr_provider.h"
#include "anr_pacing.h"
#include "config.h"
#include "low_fps_stability.h"
#include "../vendor/xemfg-reference/xemfg_dynamic.h"
#include "../vendor/xemfg-reference/xemfg_window.h"
#include "hud_capture.h"
#include "dlss_nr.h"
#include "ffx_api/vk/ffx_api_vk.h"
#include "log.h"
#include "menu.h"
#include "runtime_errors.h"
#include "vkhooks.h"
#include "xess_queue_sync.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fgvk {
namespace {

// ---- NGX C ABI (matching nvsdk_ngx_defs_vk.h & ngx_standin.cpp MSVC x64 vtable) --------
constexpr uint32_t kNgxSuccess = 0x1;
constexpr uint32_t kNgxFailNotFound = 0xBAD00007u;
constexpr uint32_t kNgxVersionApi = 0x0000015u;
constexpr uint32_t kNgxFeatureFrameGeneration = 11u;

struct NgxHandle { unsigned id; };

struct AnrImageViewInfoVK {
  VkImageView ImageView;
  VkImage Image;
  VkImageSubresourceRange SubresourceRange;
  VkFormat Format;
  unsigned int Width;
  unsigned int Height;
};

struct AnrResourceVK {
  union {
    AnrImageViewInfoVK ImageViewInfo;
    struct {
      VkBuffer Buffer;
      unsigned int SizeInBytes;
    } BufferInfo;
  } Resource;
  int Type; // 0 = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW
  bool ReadWrite;
};

struct AnrParam {
  void* vtable;
  std::mutex mutex;
  enum class Kind { Ptr, I, UI, D, F, ULL };
  struct Entry {
    Kind kind{};
    union {
      void* ptr;
      int i;
      unsigned ui;
      double d;
      float f;
      unsigned long long ull;
    } u{};
  };
  std::unordered_map<std::string, Entry> values;
};

template <class T>
void StoreParam(AnrParam* p, const char* name, AnrParam::Kind kind, T v) {
  if (!p || !name) return;
  std::lock_guard<std::mutex> lock(p->mutex);
  auto& e = p->values[name];
  e.kind = kind;
  if constexpr (std::is_same_v<T, void*>) e.u.ptr = v;
  else if constexpr (std::is_same_v<T, int>) e.u.i = v;
  else if constexpr (std::is_same_v<T, unsigned>) e.u.ui = v;
  else if constexpr (std::is_same_v<T, double>) e.u.d = v;
  else if constexpr (std::is_same_v<T, float>) e.u.f = v;
  else if constexpr (std::is_same_v<T, unsigned long long>) e.u.ull = v;
}

template <class T>
uint32_t LoadParam(AnrParam* p, const char* name, T* out) {
  if (!p || !name || !out) return 0xBAD00001u;
  std::lock_guard<std::mutex> lock(p->mutex);
  auto it = p->values.find(name);
  if (it == p->values.end()) return kNgxFailNotFound;
  const auto& e = it->second;
  if constexpr (std::is_same_v<T, void*>) {
    if (e.kind == AnrParam::Kind::Ptr) { *out = e.u.ptr; return kNgxSuccess; }
  } else if constexpr (std::is_same_v<T, int>) {
    if (e.kind == AnrParam::Kind::I) { *out = e.u.i; return kNgxSuccess; }
    if (e.kind == AnrParam::Kind::UI) { *out = int(e.u.ui); return kNgxSuccess; }
  } else if constexpr (std::is_same_v<T, unsigned>) {
    if (e.kind == AnrParam::Kind::UI) { *out = e.u.ui; return kNgxSuccess; }
    if (e.kind == AnrParam::Kind::I) { *out = unsigned(e.u.i); return kNgxSuccess; }
  } else if constexpr (std::is_same_v<T, double>) {
    if (e.kind == AnrParam::Kind::D) { *out = e.u.d; return kNgxSuccess; }
    if (e.kind == AnrParam::Kind::F) { *out = double(e.u.f); return kNgxSuccess; }
  } else if constexpr (std::is_same_v<T, float>) {
    if (e.kind == AnrParam::Kind::F) { *out = e.u.f; return kNgxSuccess; }
    if (e.kind == AnrParam::Kind::D) { *out = float(e.u.d); return kNgxSuccess; }
  } else if constexpr (std::is_same_v<T, unsigned long long>) {
    if (e.kind == AnrParam::Kind::ULL) { *out = e.u.ull; return kNgxSuccess; }
    if (e.kind == AnrParam::Kind::UI) { *out = e.u.ui; return kNgxSuccess; }
  }
  return kNgxFailNotFound;
}

void __cdecl P_SetPtr(AnrParam* p, const char* n, void* v) { StoreParam(p, n, AnrParam::Kind::Ptr, v); }
void __cdecl P_SetI(AnrParam* p, const char* n, int v) { StoreParam(p, n, AnrParam::Kind::I, v); }
void __cdecl P_SetUI(AnrParam* p, const char* n, unsigned v) { StoreParam(p, n, AnrParam::Kind::UI, v); }
void __cdecl P_SetD(AnrParam* p, const char* n, double v) { StoreParam(p, n, AnrParam::Kind::D, v); }
void __cdecl P_SetF(AnrParam* p, const char* n, float v) { StoreParam(p, n, AnrParam::Kind::F, v); }
void __cdecl P_SetULL(AnrParam* p, const char* n, unsigned long long v) { StoreParam(p, n, AnrParam::Kind::ULL, v); }
uint32_t __cdecl P_GetPtr(AnrParam* p, const char* n, void** v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetI(AnrParam* p, const char* n, int* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetUI(AnrParam* p, const char* n, unsigned* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetD(AnrParam* p, const char* n, double* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetF(AnrParam* p, const char* n, float* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetULL(AnrParam* p, const char* n, unsigned long long* v) { return LoadParam(p, n, v); }
void __cdecl P_Reset(AnrParam* p) {
  if (!p) return;
  std::lock_guard<std::mutex> lock(p->mutex);
  p->values.clear();
}

void* g_anrParamTable[17] = {
  (void*)&P_SetPtr, (void*)&P_SetPtr, (void*)&P_SetPtr,
  (void*)&P_SetI, (void*)&P_SetUI, (void*)&P_SetD, (void*)&P_SetF, (void*)&P_SetULL,
  (void*)&P_GetPtr, (void*)&P_GetPtr, (void*)&P_GetPtr,
  (void*)&P_GetI, (void*)&P_GetUI, (void*)&P_GetD, (void*)&P_GetF, (void*)&P_GetULL,
  (void*)&P_Reset
};

AnrParam* NewAnrParam() {
  auto* p = new AnrParam();
  p->vtable = g_anrParamTable;
  return p;
}

using PFN_AnrInitExt2 = uint32_t(__cdecl*)(unsigned long long appId, const wchar_t* dataPath,
    VkInstance inst, VkPhysicalDevice pd, VkDevice dev,
    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa,
    uint32_t sdkVer, const void* params);
using PFN_AnrCreate1 = uint32_t(__cdecl*)(VkDevice dev, VkCommandBuffer cmd, uint32_t featureId,
    const void* params, NgxHandle** outHandle);
using PFN_AnrEvaluate = uint32_t(__cdecl*)(VkCommandBuffer cmd, const NgxHandle* handle,
    const void* params, void* cb);
using PFN_AnrRelease = uint32_t(__cdecl*)(NgxHandle* handle);
using PFN_AnrShutdown1 = uint32_t(__cdecl*)(VkDevice dev);
using PFN_AnrPopulate = uint32_t(__cdecl*)(void* params);

// ---- Vulkan helpers & state ------------------------------------------------------------
struct GpuImage {
  VkImage image{};
  VkDeviceMemory memory{};
  VkImageView view{};
  VkFormat format{VK_FORMAT_UNDEFINED};
  uint32_t w{}, h{};
  VkImageAspectFlags viewAspect{VK_IMAGE_ASPECT_COLOR_BIT};
  VkImageAspectFlags copyAspect{VK_IMAGE_ASPECT_COLOR_BIT};
  VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
};

struct VirtualImage {
  VkImage image{};
  VkDeviceMemory memory{};
  VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
  uint32_t evalSlotIdx{};
  uint64_t evalEpoch{};
  uint32_t presentSlotIdx{};
  uint64_t presentEpoch{};
};

struct PreparedSnap {
  GpuImage depth;
  GpuImage mvec;
  uint32_t renderW{}, renderH{};
  uint32_t depthW{}, depthH{};
  uint32_t mvW{}, mvH{}, activeMvW{}, activeMvH{};
  uint32_t depthX{}, depthY{}, mvX{}, mvY{};
  float jitterX{}, jitterY{}, mvScaleX{}, mvScaleY{};
  sl::Constants camera{};
  int flags{};
  uint64_t epoch{};
  VkCommandBuffer cmd{};
  bool submitted{};
  bool presented{};
  bool valid{};
};

struct EvalSlot {
  GpuImage backbuffer;
  GpuImage hudless;
  GpuImage depth;
  GpuImage mvec;
  GpuImage outputReal;
  GpuImage outputInterp[5];
  VkCommandBuffer cmd{};
  VkFence evalFence{};
  VkSemaphore evalDoneSem{};
  uint64_t epoch{};
  bool presenting{};
};

struct PresentCmdSlot {
  VkCommandBuffer cmd{};
  VkSemaphore acquireSem{};
  VkFence fence{};
  uint64_t epoch{};
};

struct PresentJob {
  uint32_t evalIdx{};
  uint32_t generatedCount{};
  bool generated{};
  uint64_t intervalUs{};
  bool formatCopyCompat{};
};

struct AnrSwapchain {
  VkSwapchainKHR realChain{};
  VkSwapchainKHR virtualHandle{};
  VkFormat format{VK_FORMAT_UNDEFINED};
  VkColorSpaceKHR colorSpace{VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
  VkExtent2D extent{};
  std::vector<VkImage> realImages;
  std::vector<VkImageLayout> realLayouts;
  std::vector<VkSemaphore> presentWaitSemaphores;
  std::vector<VirtualImage> virtualImages;
  uint32_t nextVirtualIdx{};
  std::atomic<bool> suboptimal{false};
  std::atomic<bool> needsRecreation{false};
};

struct AnrState {
  std::recursive_mutex lock;
  HMODULE module{};
  std::wstring anrDir;
  PFN_AnrInitExt2 fnInit{};
  PFN_AnrCreate1 fnCreate1{};
  PFN_AnrEvaluate fnEvaluate{};
  PFN_AnrRelease fnRelease{};
  PFN_AnrShutdown1 fnShutdown1{};
  PFN_AnrPopulate fnPopulate{};

  bool failed{};
  bool ngxInitialized{};
  VkInstance instance{};
  VkPhysicalDevice physical{};
  VkDevice device{};
  PFN_vkGetInstanceProcAddr gipa{};
  PFN_vkGetDeviceProcAddr gdpa{};
  uint32_t gameFamily{};
  uint32_t presentFamily{};
  uint32_t presentQueueIdx{};
  bool dedicatedPresentQueue{};
  VkQueue gameQueue{};
  VkQueue presentQueue{};
  VkPhysicalDeviceMemoryProperties memProps{};

  // Vulkan device function pointers (resolved via native gdpa)
  PFN_vkGetDeviceQueue fnGetQueue{};
  PFN_vkQueueSubmit fnQueueSubmit{};
  PFN_vkDeviceWaitIdle fnDeviceWaitIdle{};
  PFN_vkQueueWaitIdle fnQueueWaitIdle{};
  PFN_vkCreateImage fnCreateImage{};
  PFN_vkDestroyImage fnDestroyImage{};
  PFN_vkGetImageMemoryRequirements fnGetImageMemReq{};
  PFN_vkAllocateMemory fnAllocateMemory{};
  PFN_vkFreeMemory fnFreeMemory{};
  PFN_vkBindImageMemory fnBindImageMemory{};
  PFN_vkCreateImageView fnCreateImageView{};
  PFN_vkDestroyImageView fnDestroyImageView{};
  PFN_vkCreateCommandPool fnCreatePool{};
  PFN_vkDestroyCommandPool fnDestroyPool{};
  PFN_vkAllocateCommandBuffers fnAllocCmd{};
  PFN_vkFreeCommandBuffers fnFreeCmd{};
  PFN_vkBeginCommandBuffer fnBeginCmd{};
  PFN_vkEndCommandBuffer fnEndCmd{};
  PFN_vkResetCommandBuffer fnResetCmd{};
  PFN_vkCreateFence fnCreateFence{};
  PFN_vkDestroyFence fnDestroyFence{};
  PFN_vkWaitForFences fnWaitFences{};
  PFN_vkResetFences fnResetFences{};
  PFN_vkCreateSemaphore fnCreateSem{};
  PFN_vkDestroySemaphore fnDestroySem{};
  PFN_vkCmdPipelineBarrier fnBarrier{};
  PFN_vkCmdCopyImage fnCopyImage{};
  PFN_vkCmdBlitImage fnBlitImage{};
  PFN_vkCreateSwapchainKHR fnCreateSwapchain{};
  PFN_vkDestroySwapchainKHR fnDestroySwapchain{};
  PFN_vkGetSwapchainImagesKHR fnGetSwapchainImages{};
  PFN_vkAcquireNextImageKHR fnAcquire{};
  PFN_vkQueuePresentKHR fnPresent{};

  // Device planning storage (lifetime spans vkCreateDevice)
  std::vector<VkDeviceQueueCreateInfo> queueDescs;
  std::vector<float> queuePriorities;
  std::vector<const char*> devExtensions;
  VkPhysicalDeviceTimelineSemaphoreFeatures fTimeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
  VkPhysicalDeviceSynchronization2Features fSync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
  VkPhysicalDeviceShaderFloat16Int8Features fF16I8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
  VkPhysicalDevice16BitStorageFeatures f16Bit{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
  VkPhysicalDevice8BitStorageFeatures f8Bit{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES};
  VkPhysicalDeviceSubgroupSizeControlFeatures fSubgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
  VkPhysicalDeviceCooperativeMatrixFeaturesKHR fCoopMat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
  VkPhysicalDeviceBufferDeviceAddressFeatures fBda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};

  VkCommandPool evalPool{};
  VkCommandPool presentPool{};
  VkCommandBuffer utilCmd{};
  VkFence utilFence{};

  AnrParam* params{};
  NgxHandle* handle{};
  VkFormat featureFormat{VK_FORMAT_UNDEFINED};
  VkExtent2D featureExtent{};
  uint32_t maxGenerated{5};
  uint64_t frameCounter{};
  uint64_t prepareEpoch{};

  std::unique_ptr<AnrSwapchain> chain;
  std::unordered_set<VkSwapchainKHR> retiredChains;
  uint64_t nextVirtualHandle{0xA49F600000000000ull};

  std::array<PreparedSnap, 3> snaps{};
  uint32_t nextSnapIdx{};
  std::mutex snapMutex;
  std::unordered_map<VkCommandBuffer, uint64_t> snapCmdMap;

  std::array<EvalSlot, 3> evalSlots{};
  uint32_t nextEvalIdx{};
  std::array<PresentCmdSlot, 16> presentCmdSlots{};
  uint32_t nextPresentCmdIdx{};

  std::thread presenterThread;
  std::mutex presenterMutex;
  std::condition_variable presenterCv;
  std::deque<PresentJob> presentQueueJobs;
  bool presenterStop{false};
  bool presenterRunning{false};
  bool wasGenerating{false};
  bool hudEverSeen{false};
  uint32_t evalErrorStreak{0};
  std::atomic<bool> recreateFeaturePending{false};

  xemfg_standalone::DynamicFrames dynCtrl{};
  uint32_t dynActive{1};
  double lastFrameMs{16.667};
  double lastSleepMs{0.0};
  LARGE_INTEGER qpcFreq{};
  LARGE_INTEGER lastPresentQpc{};
  LARGE_INTEGER lastPrepareQpc{};
  uint64_t smoothedIntervalUs{16667};
  uint64_t smoothedRenderUs{16667};
  uint64_t lastPureUs{16667};
  uint64_t lastWaitUs{0};
  AnrFramePeriodTracker periodTracker{};
  std::atomic<bool> gameWaitingOnPresenter{false};
  std::atomic<uint32_t> queuedJobCount{0};
  std::atomic<uint32_t> actualPresentedCount{0};
  float smoothedMeasuredRatio{1.0f};
};

AnrState& S() {
  static AnrState* s = new AnrState();
  return *s;
}

uint64_t NowQpcUs() {
  auto& s = S();
  if (!s.qpcFreq.QuadPart) QueryPerformanceFrequency(&s.qpcFreq);
  LARGE_INTEGER qpc{};
  QueryPerformanceCounter(&qpc);
  return s.qpcFreq.QuadPart ? uint64_t((qpc.QuadPart * 1000000ll) / s.qpcFreq.QuadPart) : 0;
}

void PaceUntilUs(uint64_t targetUs) {
  uint64_t now = NowQpcUs();
  if (now >= targetUs) return;
  uint64_t rem = targetUs - now;
  if (rem > 1500) {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    thread_local HANDLE timer = []() {
      HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE);
      return t ? t : CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }();
    const uint64_t coarseUs = rem - 1100;
    if (timer) {
      LARGE_INTEGER due{};
      due.QuadPart = -LONGLONG(coarseUs) * 10ll;
      if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, DWORD(coarseUs / 1000 + 2));
      }
    } else {
      Sleep(DWORD(coarseUs / 1000));
    }
  }
  while (NowQpcUs() < targetUs) {
    YieldProcessor();
  }
}

uint32_t FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) {
  const auto& mp = S().memProps;
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
  }
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if (typeBits & (1u << i)) return i;
  }
  return 0;
}

bool HasStencilAspect(VkFormat f) {
  return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT;
}

bool IsDepthFormat(VkFormat f) {
  return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM ||
         f == VK_FORMAT_X8_D24_UNORM_PACK32 || HasStencilAspect(f);
}

void DestroyGpuImage(GpuImage& g) {
  auto& s = S();
  if (!s.device) return;
  if (g.view && s.fnDestroyImageView) s.fnDestroyImageView(s.device, g.view, nullptr);
  if (g.image && s.fnDestroyImage) s.fnDestroyImage(s.device, g.image, nullptr);
  if (g.memory && s.fnFreeMemory) s.fnFreeMemory(s.device, g.memory, nullptr);
  g = GpuImage{};
}

bool CreateGpuImage(GpuImage& g, VkFormat fmt, uint32_t w, uint32_t h, VkImageUsageFlags usage,
                    VkImageAspectFlags viewAspect, VkImageAspectFlags copyAspect, bool needView) {
  auto& s = S();
  if (g.image && g.format == fmt && g.w == w && g.h == h && (!needView || g.view)) return true;
  DestroyGpuImage(g);
  if (!w || !h || fmt == VK_FORMAT_UNDEFINED) return false;

  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = 1;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (s.fnCreateImage(s.device, &ci, nullptr, &g.image) != VK_SUCCESS) { g = {}; return false; }

  VkMemoryRequirements req{};
  s.fnGetImageMemReq(s.device, g.image, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (s.fnAllocateMemory(s.device, &ai, nullptr, &g.memory) != VK_SUCCESS ||
      s.fnBindImageMemory(s.device, g.image, g.memory, 0) != VK_SUCCESS) {
    DestroyGpuImage(g);
    return false;
  }

  if (needView) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {viewAspect, 0, 1, 0, 1};
    if (s.fnCreateImageView(s.device, &vi, nullptr, &g.view) != VK_SUCCESS) {
      DestroyGpuImage(g);
      return false;
    }
  }
  g.format = fmt;
  g.w = w;
  g.h = h;
  g.viewAspect = viewAspect;
  g.copyAspect = copyAspect;
  g.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  return true;
}

void ImageBarrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect,
                  VkImageLayout oldL, VkImageLayout newL,
                  VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                  VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  VkPipelineStageFlags dstStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) {
  if (!img || oldL == newL) return;
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = srcAccess;
  b.dstAccessMask = dstAccess;
  b.oldLayout = oldL;
  b.newLayout = newL;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {aspect, 0, 1, 0, 1};
  S().fnBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

AnrResourceVK MakeNgxResource(const GpuImage& g, bool readWrite) {
  AnrResourceVK r{};
  r.Resource.ImageViewInfo.ImageView = g.view;
  r.Resource.ImageViewInfo.Image = g.image;
  r.Resource.ImageViewInfo.SubresourceRange = {g.viewAspect, 0, 1, 0, 1};
  r.Resource.ImageViewInfo.Format = g.format;
  r.Resource.ImageViewInfo.Width = g.w;
  r.Resource.ImageViewInfo.Height = g.h;
  r.Type = 0; // NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW
  r.ReadWrite = readWrite;
  return r;
}

bool SameColorSpaceCompatible(VkFormat a, VkFormat b) {
  if (a == b) return true;
  auto stripSrgb = [](VkFormat f) -> VkFormat {
    switch (f) {
      case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
      case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
      default: return f;
    }
  };
  return stripSrgb(a) == stripSrgb(b);
}

bool ReleaseFeatureLocked() {
  auto& s = S();
  if (!s.handle || !s.fnRelease) return true;
  if (s.fnDeviceWaitIdle) s.fnDeviceWaitIdle(s.device);
  uint32_t r = s.fnRelease(s.handle);
  s.handle = nullptr;
  s.featureFormat = VK_FORMAT_UNDEFINED;
  s.featureExtent = {};
  Log("ANR: released feature handle -> 0x%x", r);
  return r == kNgxSuccess;
}

bool EnsureFeatureCreated(VkFormat fmt, VkExtent2D ext) {
  auto& s = S();
  if (!s.ngxInitialized || s.failed || !s.fnCreate1) return false;
  if (s.handle && s.featureFormat == fmt && s.featureExtent.width == ext.width && s.featureExtent.height == ext.height) {
    return true;
  }
  ReleaseFeatureLocked();
  if (!s.params) s.params = NewAnrParam();
  P_Reset(s.params);
  if (s.fnPopulate) s.fnPopulate(s.params);
  unsigned maxCount = 5;
  P_GetUI(s.params, "DLSSG.MultiFrameCountMax", &maxCount);
  s.maxGenerated = (std::max)(1u, (std::min)(5u, maxCount ? maxCount : 5u));

  P_SetUI(s.params, "CreationNodeMask", 1u);
  P_SetUI(s.params, "VisibilityNodeMask", 1u);
  P_SetUI(s.params, "Width", ext.width);
  P_SetUI(s.params, "Height", ext.height);
  P_SetUI(s.params, "DLSSG.Width", ext.width);
  P_SetUI(s.params, "DLSSG.Height", ext.height);
  P_SetUI(s.params, "DLSSG.InternalWidth", ext.width);
  P_SetUI(s.params, "DLSSG.InternalHeight", ext.height);
  P_SetUI(s.params, "DLSSG.BackbufferFormat", unsigned(fmt));
  P_SetUI(s.params, "DLSSG.DynamicResolution", 0u);

  s.fnWaitFences(s.device, 1, &s.utilFence, VK_TRUE, 5000000000ull);
  s.fnResetFences(s.device, 1, &s.utilFence);
  s.fnResetCmd(s.utilCmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (s.fnBeginCmd(s.utilCmd, &bi) != VK_SUCCESS) return false;

  NgxHandle* created = nullptr;
  uint32_t r = s.fnCreate1(s.device, s.utilCmd, kNgxFeatureFrameGeneration, s.params, &created);
  s.fnEndCmd(s.utilCmd);

  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &s.utilCmd;
  {
    xess_bridge::QueueGuard guard(s.gameQueue, true);
    if (s.fnQueueSubmit(s.gameQueue, 1, &si, s.utilFence) != VK_SUCCESS) return false;
  }
  s.fnWaitFences(s.device, 1, &s.utilFence, VK_TRUE, 5000000000ull);

  if (r != kNgxSuccess || !created) {
    char detail[128];
    snprintf(detail, sizeof(detail), "NVSDK_NGX_VULKAN_CreateFeature1 failed (0x%x) at %ux%u fmt=%d",
             r, ext.width, ext.height, int(fmt));
    RuntimeErrors::ReportError(RuntimeErrors::Code::ProviderInit, detail, int(r));
    Log("ANR: %s", detail);
    s.failed = true;
    return false;
  }
  s.handle = created;
  s.featureFormat = fmt;
  s.featureExtent = ext;
  Rt().maxFrames = s.maxGenerated;
  RuntimeErrors::ClearError(RuntimeErrors::Code::ProviderInit);
  Log("ANR: created Vulkan FG feature handle=%p %ux%u fmt=%d maxGenerated=%u (up to %ux)",
      (void*)created, ext.width, ext.height, int(fmt), s.maxGenerated, s.maxGenerated + 1);
  return true;
}

void StopPresenterThread() {
  auto& s = S();
  if (!s.presenterRunning) return;
  {
    std::lock_guard<std::mutex> lk(s.presenterMutex);
    s.presenterStop = true;
  }
  s.presenterCv.notify_all();
  if (s.presenterThread.joinable()) s.presenterThread.join();
  s.presenterRunning = false;
  s.presenterStop = false;
  s.presentQueueJobs.clear();
  s.queuedJobCount.store(0, std::memory_order_release);
  s.gameWaitingOnPresenter.store(false, std::memory_order_release);
  s.actualPresentedCount.store(0, std::memory_order_relaxed);
  for (auto& slot : s.evalSlots) slot.presenting = false;
}

void WaitAllPresentJobs() {
  auto& s = S();
  if (!s.presenterRunning) return;
  std::unique_lock<std::mutex> lk(s.presenterMutex);
  s.presenterCv.wait(lk, [&]() {
    if (!s.presentQueueJobs.empty()) return false;
    for (const auto& sl : s.evalSlots) {
      if (sl.presenting) return false;
    }
    return true;
  });
}

void PresenterLoop() {
  auto& s = S();
  AnrSubframePacer pacer{};
  uint64_t lastPresentUs = 0;
  uint64_t dbgMinUs = UINT64_MAX, dbgMaxUs = 0, dbgSumUs = 0;
  uint32_t dbgCount = 0;
  while (true) {
    PresentJob job{};
    {
      std::unique_lock<std::mutex> lk(s.presenterMutex);
      if (s.presentQueueJobs.empty()) {
        s.queuedJobCount.store(0, std::memory_order_release);
      }
      s.presenterCv.wait(lk, [&]() { return s.presenterStop || !s.presentQueueJobs.empty(); });
      if (s.presenterStop && s.presentQueueJobs.empty()) return;
      job = s.presentQueueJobs.front();
      s.presentQueueJobs.pop_front();
      s.queuedJobCount.store(uint32_t(s.presentQueueJobs.size()), std::memory_order_release);
    }
    s.presenterCv.notify_all();

    auto& slot = s.evalSlots[job.evalIdx];
    auto& c = s.chain;
    const uint32_t total = job.generated ? (job.generatedCount + 1) : 1;
    bool waitedEvalDone = false;
    if (total <= 1) {
      pacer.Reset();
    }

    if (total > 1) {
      // Wait for ANR evaluation shaders (all interpolated subframes) to finish on GPU before
      // pacing individual subframes, so 3x/4x subframes never pile up behind evalDoneSem.
      if (s.fnWaitFences(s.device, 1, &slot.evalFence, VK_TRUE, 5000000000ull) != VK_SUCCESS) {
        std::lock_guard<std::mutex> lk(s.presenterMutex);
        slot.presenting = false;
        s.presenterCv.notify_all();
        continue;
      }
    }

    for (uint32_t k = 0; k < total; ++k) {
      if (s.presenterStop || !c || !c->realChain || c->needsRecreation.load(std::memory_order_relaxed)) break;
      auto& pc = s.presentCmdSlots[s.nextPresentCmdIdx];
      s.nextPresentCmdIdx = (s.nextPresentCmdIdx + 1) % uint32_t(s.presentCmdSlots.size());

      if (s.fnWaitFences(s.device, 1, &pc.fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) break;

      uint32_t realImgIdx = 0;
      VkResult acqRes = VK_SUCCESS;
      {
        ScopedNativeVulkanDispatch nativeVk;
        acqRes = s.fnAcquire(s.device, c->realChain, 2000000000ull, pc.acquireSem, VK_NULL_HANDLE, &realImgIdx);
      }
      if (acqRes == VK_ERROR_OUT_OF_DATE_KHR) {
        c->needsRecreation.store(true, std::memory_order_release);
        break;
      }
      if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR) {
        if (s.fnQueueWaitIdle && acqRes < 0) c->needsRecreation.store(true, std::memory_order_release);
        break;
      }
      if (acqRes == VK_SUBOPTIMAL_KHR) c->suboptimal.store(true, std::memory_order_release);
      s.fnResetFences(s.device, 1, &pc.fence);

      const GpuImage& srcImg = (job.generated && k < job.generatedCount) ? slot.outputInterp[k] : slot.outputReal;
      VkImage dstImg = c->realImages[realImgIdx];
      VkImageLayout dstOld = c->realLayouts[realImgIdx];

      s.fnResetCmd(pc.cmd, 0);
      VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      s.fnBeginCmd(pc.cmd, &bi);

      ImageBarrier(pc.cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT, dstOld, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

      if (job.formatCopyCompat && srcImg.w == c->extent.width && srcImg.h == c->extent.height) {
        VkImageCopy copyRegion{};
        copyRegion.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copyRegion.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copyRegion.extent = {c->extent.width, c->extent.height, 1};
        s.fnCopyImage(pc.cmd, srcImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);
      } else {
        VkImageBlit blitRegion{};
        blitRegion.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blitRegion.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blitRegion.srcOffsets[1] = {int32_t(srcImg.w), int32_t(srcImg.h), 1};
        blitRegion.dstOffsets[1] = {int32_t(c->extent.width), int32_t(c->extent.height), 1};
        s.fnBlitImage(pc.cmd, srcImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blitRegion, VK_FILTER_NEAREST);
      }

      ImageBarrier(pc.cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
      c->realLayouts[realImgIdx] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      s.fnEndCmd(pc.cmd);

      VkSemaphore waitSems[2] = {pc.acquireSem, slot.evalDoneSem};
      VkPipelineStageFlags waitStages[2] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
      VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.waitSemaphoreCount = waitedEvalDone ? 1u : 2u;
      si.pWaitSemaphores = waitSems;
      si.pWaitDstStageMask = waitStages;
      si.commandBufferCount = 1;
      si.pCommandBuffers = &pc.cmd;
      si.signalSemaphoreCount = 1;
      si.pSignalSemaphores = &c->presentWaitSemaphores[realImgIdx];
      waitedEvalDone = true;

      {
        xess_bridge::QueueGuard guard(s.presentQueue, true);
        ScopedNativeVulkanDispatch nativeVk;
        if (s.fnQueueSubmit(s.presentQueue, 1, &si, pc.fence) != VK_SUCCESS) break;
      }

      if (total > 1) {
        const uint64_t stepUs = pacer.ComputeStepUs(
            job.intervalUs, total,
            s.gameWaitingOnPresenter.load(std::memory_order_acquire),
            s.queuedJobCount.load(std::memory_order_acquire) > 0);
        const uint64_t waitTarget = pacer.ComputeWaitTargetUs(NowQpcUs(), stepUs);
        if (waitTarget) PaceUntilUs(waitTarget);
        pacer.AdvanceAfterPace(NowQpcUs(), stepUs);
      }

      VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
      pi.waitSemaphoreCount = 1;
      pi.pWaitSemaphores = &c->presentWaitSemaphores[realImgIdx];
      pi.swapchainCount = 1;
      pi.pSwapchains = &c->realChain;
      pi.pImageIndices = &realImgIdx;
      VkResult presRes = VK_SUCCESS;
      {
        xess_bridge::QueueGuard guard(s.presentQueue, true);
        ScopedNativeVulkanDispatch nativeVk;
        presRes = s.fnPresent(s.presentQueue, &pi);
      }
      if (presRes == VK_SUCCESS || presRes == VK_SUBOPTIMAL_KHR) {
        s.actualPresentedCount.fetch_add(1, std::memory_order_relaxed);
        const uint64_t pNowUs = NowQpcUs();
        if (lastPresentUs && pNowUs > lastPresentUs) {
          const uint64_t dt = pNowUs - lastPresentUs;
          if (DebugLoggingEnabled()) {
            dbgMinUs = (std::min)(dbgMinUs, dt);
            dbgMaxUs = (std::max)(dbgMaxUs, dt);
            dbgSumUs += dt;
            if (++dbgCount >= 300) {
              LogDebug("ANR pacing: 300 presents avg=%.2fms min=%.2fms max=%.2fms interval=%.2fms total=%u",
                       double(dbgSumUs) / (1000.0 * dbgCount),
                       double(dbgMinUs) / 1000.0,
                       double(dbgMaxUs) / 1000.0,
                       double(job.intervalUs) / 1000.0,
                       total);
              dbgMinUs = UINT64_MAX;
              dbgMaxUs = 0;
              dbgSumUs = 0;
              dbgCount = 0;
            }
          }
        }
        lastPresentUs = pNowUs;
      }
      if (presRes == VK_ERROR_OUT_OF_DATE_KHR) {
        c->needsRecreation.store(true, std::memory_order_release);
        break;
      }
      if (presRes == VK_SUBOPTIMAL_KHR) {
        c->suboptimal.store(true, std::memory_order_release);
      } else if (presRes == VK_SUCCESS && acqRes == VK_SUCCESS) {
        c->suboptimal.store(false, std::memory_order_release);
      }
    }

    if (!waitedEvalDone && s.device && s.fnDestroySem && s.fnCreateSem) {
      if (s.fnDeviceWaitIdle) s.fnDeviceWaitIdle(s.device);
      s.fnDestroySem(s.device, slot.evalDoneSem, nullptr);
      slot.evalDoneSem = VK_NULL_HANDLE;
      VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      s.fnCreateSem(s.device, &sci, nullptr, &slot.evalDoneSem);
    }

    {
      std::lock_guard<std::mutex> lk(s.presenterMutex);
      slot.presenting = false;
    }
    s.presenterCv.notify_all();
  }
}

void StartPresenterThread() {
  auto& s = S();
  if (s.presenterRunning) return;
  s.presenterStop = false;
  s.presenterRunning = true;
  s.presenterThread = std::thread(PresenterLoop);
}

void DestroySwapchainResources() {
  auto& s = S();
  StopPresenterThread();
  if (s.device && s.fnDeviceWaitIdle) s.fnDeviceWaitIdle(s.device);
  if (s.chain) {
    for (auto& vi : s.chain->virtualImages) {
      if (vi.image && s.fnDestroyImage) s.fnDestroyImage(s.device, vi.image, nullptr);
      if (vi.memory && s.fnFreeMemory) s.fnFreeMemory(s.device, vi.memory, nullptr);
    }
    if (s.chain->realChain && s.fnDestroySwapchain) s.fnDestroySwapchain(s.device, s.chain->realChain, nullptr);
    for (VkSemaphore semaphore : s.chain->presentWaitSemaphores)
      s.fnDestroySem(s.device, semaphore, nullptr);
    s.chain.reset();
  }
  for (auto& slot : s.evalSlots) {
    DestroyGpuImage(slot.backbuffer);
    DestroyGpuImage(slot.hudless);
    DestroyGpuImage(slot.depth);
    DestroyGpuImage(slot.mvec);
    DestroyGpuImage(slot.outputReal);
    for (auto& o : slot.outputInterp) DestroyGpuImage(o);
    slot.epoch = 0;
    slot.presenting = false;
  }
  for (auto& pc : s.presentCmdSlots) pc.epoch = 0;
  HudCaptureDestroy();
  ReleaseFeatureLocked();
  {
    std::lock_guard<std::mutex> lk(s.snapMutex);
    for (auto& snap : s.snaps) {
      DestroyGpuImage(snap.depth);
      DestroyGpuImage(snap.mvec);
      snap = {};
    }
    s.snapCmdMap.clear();
  }
  s.frameCounter = 0;
  s.prepareEpoch = 0;
  s.nextEvalIdx = 0;
  s.nextPresentCmdIdx = 0;
  s.nextSnapIdx = 0;
  s.wasGenerating = false;
  s.hudEverSeen = false;
  s.evalErrorStreak = 0;
  s.recreateFeaturePending.store(false, std::memory_order_release);
  s.lastPresentQpc = {};
  s.lastPrepareQpc = {};
  s.smoothedIntervalUs = 16667;
  s.smoothedRenderUs = 16667;
  s.lastPureUs = 16667;
  s.lastWaitUs = 0;
  s.periodTracker.Reset();
  s.gameWaitingOnPresenter.store(false, std::memory_order_release);
  s.queuedJobCount.store(0, std::memory_order_release);
  s.actualPresentedCount.store(0, std::memory_order_relaxed);
  s.smoothedMeasuredRatio = 1.0f;
  s.dynCtrl.Reset();
  s.dynActive = 1;
}

struct AnrEvalScratch {
  AnrResourceVK resBB{}, resHud{}, resDepth{}, resMvec{}, resReal{}, resInterp{};
  sl::float4x4 matViewToClip{}, matClipToView{}, matClipToPrev{}, matPrevToClip{};
};

void SetAnrEvalParams(AnrParam* p, AnrEvalScratch& scratch, const PreparedSnap& snap, const GpuImage& bb, const GpuImage* hud,
                      const GpuImage& depth, const GpuImage& mvec,
                      const GpuImage& outReal, const GpuImage& outInterp,
                      uint32_t multiCount, uint32_t multiIdx, uint64_t frameId,
                      bool forceReset, bool isHdr) {
  P_Reset(p);
  P_SetUI(p, "Width", bb.w);
  P_SetUI(p, "Height", bb.h);
  P_SetUI(p, "DLSSG.Width", bb.w);
  P_SetUI(p, "DLSSG.Height", bb.h);
  P_SetUI(p, "DLSSG.InternalWidth", snap.renderW);
  P_SetUI(p, "DLSSG.InternalHeight", snap.renderH);
  P_SetUI(p, "DLSSG.BackbufferFormat", unsigned(bb.format));
  P_SetUI(p, "DLSSG.BackbufferFrameID", unsigned(frameId & 0xFFFFFFFFull));
  P_SetUI(p, "DLSSG.MultiFrameCount", multiCount);
  P_SetUI(p, "DLSSG.MultiFrameIndex", multiIdx);
  P_SetI(p, "DLSSG.Reset", (forceReset || snap.camera.reset != sl::Boolean::eFalse) ? 1 : 0);
  P_SetI(p, "DLSSG.AutomodeOverrideReset", 0);
  P_SetI(p, "DLSSG.NotRenderingGameFrames", 0);
  P_SetI(p, "DLSSG.OrthoProjection", 0);
  P_SetI(p, "DLSSG.InvertXAxis", 0);
  P_SetI(p, "DLSSG.InvertYAxis", 0);
  P_SetI(p, "DLSSG.DepthInverted", (snap.flags & 8) ? 1 : 0);
  P_SetI(p, "DLSSG.MvecJittered", (snap.flags & 4) ? 1 : 0);
  P_SetI(p, "DLSSG.MvecDilated", 0);
  P_SetI(p, "DLSSG.ColorBuffersHDR", isHdr ? 1 : 0);
  P_SetI(p, "DLSSG.CameraMotionIncluded", 1);
  P_SetI(p, "DLSSG.UserInterfaceRecompositionEnabled", 1);
  P_SetF(p, "DLSSG.JitterOffsetX", snap.jitterX);
  P_SetF(p, "DLSSG.JitterOffsetY", snap.jitterY);
  P_SetF(p, "DLSSG.MvecScaleX", snap.mvScaleX);
  P_SetF(p, "DLSSG.MvecScaleY", snap.mvScaleY);
  P_SetF(p, "DLSSG.CameraFOV", snap.camera.cameraFOV);
  P_SetF(p, "DLSSG.CameraAspectRatio", snap.camera.cameraAspectRatio);
  P_SetF(p, "DLSSG.CameraNear", snap.camera.cameraNear);
  P_SetF(p, "DLSSG.CameraFar", snap.camera.cameraFar);
  P_SetF(p, "DLSSG.CameraPosX", snap.camera.cameraPos.x);
  P_SetF(p, "DLSSG.CameraPosY", snap.camera.cameraPos.y);
  P_SetF(p, "DLSSG.CameraPosZ", snap.camera.cameraPos.z);
  P_SetF(p, "DLSSG.CameraUpX", snap.camera.cameraUp.x);
  P_SetF(p, "DLSSG.CameraUpY", snap.camera.cameraUp.y);
  P_SetF(p, "DLSSG.CameraUpZ", snap.camera.cameraUp.z);
  P_SetF(p, "DLSSG.CameraRightX", snap.camera.cameraRight.x);
  P_SetF(p, "DLSSG.CameraRightY", snap.camera.cameraRight.y);
  P_SetF(p, "DLSSG.CameraRightZ", snap.camera.cameraRight.z);
  P_SetF(p, "DLSSG.CameraFwdX", snap.camera.cameraFwd.x);
  P_SetF(p, "DLSSG.CameraFwdY", snap.camera.cameraFwd.y);
  P_SetF(p, "DLSSG.CameraFwdZ", snap.camera.cameraFwd.z);
  P_SetF(p, "DLSSG.CameraPinholeOffsetX", 0.f);
  P_SetF(p, "DLSSG.CameraPinholeOffsetY", 0.f);
  const float effDepthSep = EffectiveDepthSeparation(Rt().depthSeparation.load(std::memory_order_relaxed), float(S().smoothedRenderUs) / 1000.0f);
  P_SetF(p, "DLSSG.MinRelativeLinearDepthObjectSeparation", effDepthSep);

  // Subrects
  P_SetUI(p, "DLSSG.BackbufferSubrectBaseX", 0u);
  P_SetUI(p, "DLSSG.BackbufferSubrectBaseY", 0u);
  P_SetUI(p, "DLSSG.BackbufferSubrectWidth", bb.w);
  P_SetUI(p, "DLSSG.BackbufferSubrectHeight", bb.h);
  const uint32_t depthSubW = (snap.renderW && snap.depthX + snap.renderW <= depth.w) ? snap.renderW : depth.w;
  const uint32_t depthSubH = (snap.renderH && snap.depthY + snap.renderH <= depth.h) ? snap.renderH : depth.h;
  const uint32_t mvSubW = (snap.activeMvW && snap.mvX + snap.activeMvW <= mvec.w) ? snap.activeMvW : mvec.w;
  const uint32_t mvSubH = (snap.activeMvH && snap.mvY + snap.activeMvH <= mvec.h) ? snap.activeMvH : mvec.h;
  P_SetUI(p, "DLSSG.DepthSubrectBaseX", snap.depthX < depth.w ? snap.depthX : 0u);
  P_SetUI(p, "DLSSG.DepthSubrectBaseY", snap.depthY < depth.h ? snap.depthY : 0u);
  P_SetUI(p, "DLSSG.DepthSubrectWidth", depthSubW);
  P_SetUI(p, "DLSSG.DepthSubrectHeight", depthSubH);
  P_SetUI(p, "DLSSG.MVecsSubrectBaseX", snap.mvX < mvec.w ? snap.mvX : 0u);
  P_SetUI(p, "DLSSG.MVecsSubrectBaseY", snap.mvY < mvec.h ? snap.mvY : 0u);
  P_SetUI(p, "DLSSG.MVecsSubrectWidth", mvSubW);
  P_SetUI(p, "DLSSG.MVecsSubrectHeight", mvSubH);
  P_SetUI(p, "DLSSG.HUDLessSubrectBaseX", 0u);
  P_SetUI(p, "DLSSG.HUDLessSubrectBaseY", 0u);
  P_SetUI(p, "DLSSG.HUDLessSubrectWidth", bb.w);
  P_SetUI(p, "DLSSG.HUDLessSubrectHeight", bb.h);
  P_SetUI(p, "DLSSG.OutputInterpolatedSubrectBaseX", 0u);
  P_SetUI(p, "DLSSG.OutputInterpolatedSubrectBaseY", 0u);
  P_SetUI(p, "DLSSG.OutputRealSubrectBaseX", 0u);
  P_SetUI(p, "DLSSG.OutputRealSubrectBaseY", 0u);

  // Caller-owned resource & matrix wrappers per Evaluate call (valid across synch EvaluateFeature)
  scratch.resBB = MakeNgxResource(bb, false);
  scratch.resDepth = MakeNgxResource(depth, false);
  scratch.resMvec = MakeNgxResource(mvec, false);
  scratch.resReal = MakeNgxResource(outReal, true);
  scratch.resInterp = MakeNgxResource(outInterp, true);
  P_SetPtr(p, "DLSSG.Backbuffer", &scratch.resBB);
  if (hud && hud->image) {
    scratch.resHud = MakeNgxResource(*hud, false);
    P_SetPtr(p, "DLSSG.HUDLess", &scratch.resHud);
  }
  P_SetPtr(p, "DLSSG.Depth", &scratch.resDepth);
  P_SetPtr(p, "DLSSG.MVecs", &scratch.resMvec);
  P_SetPtr(p, "DLSSG.OutputReal", &scratch.resReal);
  P_SetPtr(p, "DLSSG.OutputInterpolated", &scratch.resInterp);
  P_SetPtr(p, "DLSSG.OutputDisableInterpolation", nullptr);

  scratch.matViewToClip = snap.camera.cameraViewToClip;
  scratch.matClipToView = snap.camera.clipToCameraView;
  scratch.matClipToPrev = snap.camera.clipToPrevClip;
  scratch.matPrevToClip = snap.camera.prevClipToClip;
  P_SetPtr(p, "DLSSG.CameraViewToClip", &scratch.matViewToClip);
  P_SetPtr(p, "DLSSG.ClipToCameraView", &scratch.matClipToView);
  P_SetPtr(p, "DLSSG.ClipToPrevClip", &scratch.matClipToPrev);
  P_SetPtr(p, "DLSSG.PrevClipToClip", &scratch.matPrevToClip);
}

bool OwnSwapchain(VkSwapchainKHR sc) {
  auto& s = S();
  return s.chain && sc && sc == s.chain->virtualHandle;
}

} // namespace

// ---- Public provider interface ---------------------------------------------------------
bool AnrLoad() {
  auto& s = S();
  std::lock_guard<std::recursive_mutex> guard(s.lock);
  if (s.module) return true;
  if (s.failed) return false;

  HMODULE self{};
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     (LPCWSTR)&AnrLoad, &self);
  wchar_t base[MAX_PATH]{};
  if (!GetModuleFileNameW(self, base, MAX_PATH)) return false;
  if (auto* slash = wcsrchr(base, L'\\')) *(slash + 1) = 0;

  std::wstring candidates[3] = {
    std::wstring(base) + L"RDR2VulkanFG\\ANR\\nvngx_dlssg.dll",
    std::wstring(base) + L"Apex Neural Rendering FG\\dlssg\\nvngx_dlssg.dll",
    std::wstring(base) + L"nvngx_dlssg.dll"
  };

  for (int i = 0; i < 3; ++i) {
    DWORD attr = GetFileAttributesW(candidates[i].c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) continue;
    HMODULE m = LoadLibraryExW(candidates[i].c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) {
      Log("ANR: failed to load %S (err=%lu)", candidates[i].c_str(), GetLastError());
      continue;
    }
    if (i == 2 && !GetProcAddress(m, "NRFG_PresentationControl")) {
      FreeLibrary(m);
      continue; // root nvngx_dlssg.dll is not ANR
    }
    auto fnInit = (PFN_AnrInitExt2)GetProcAddress(m, "NVSDK_NGX_VULKAN_Init_Ext2");
    auto fnCreate1 = (PFN_AnrCreate1)GetProcAddress(m, "NVSDK_NGX_VULKAN_CreateFeature1");
    auto fnEval = (PFN_AnrEvaluate)GetProcAddress(m, "NVSDK_NGX_VULKAN_EvaluateFeature");
    auto fnRel = (PFN_AnrRelease)GetProcAddress(m, "NVSDK_NGX_VULKAN_ReleaseFeature");
    auto fnShut = (PFN_AnrShutdown1)GetProcAddress(m, "NVSDK_NGX_VULKAN_Shutdown1");
    if (!fnInit || !fnCreate1 || !fnEval || !fnRel || !fnShut) {
      Log("ANR: %S missing required NGX Vulkan exports", candidates[i].c_str());
      FreeLibrary(m);
      continue;
    }
    s.module = m;
    s.fnInit = fnInit;
    s.fnCreate1 = fnCreate1;
    s.fnEvaluate = fnEval;
    s.fnRelease = fnRel;
    s.fnShutdown1 = fnShut;
    s.fnPopulate = (PFN_AnrPopulate)GetProcAddress(m, "NVSDK_NGX_VULKAN_PopulateParameters_Impl");
    size_t pos = candidates[i].find_last_of(L'\\');
    s.anrDir = pos != std::wstring::npos ? candidates[i].substr(0, pos) : std::wstring(base);
    RuntimeErrors::ClearError(RuntimeErrors::Code::ProviderInit);
    Log("ANR: loaded native Vulkan runtime from %S", candidates[i].c_str());
    return true;
  }

  RuntimeErrors::ReportError(RuntimeErrors::Code::ProviderInit,
      "ANR FG (nvngx_dlssg.dll) was not found; place ANR dlssg files inside RDR2VulkanFG\\ANR\\");
  Log("ANR: nvngx_dlssg.dll missing in RDR2VulkanFG\\ANR\\; native presentation retained");
  s.failed = true;
  return false;
}

void AnrDisable() {
  auto& s = S();
  std::lock_guard<std::recursive_mutex> guard(s.lock);
  s.failed = true;
  DestroySwapchainResources();
  ReleaseFeatureLocked();
  if (s.ngxInitialized && s.fnShutdown1 && s.device) {
    s.fnShutdown1(s.device);
    s.ngxInitialized = false;
  }
}

void AnrPlanInstance(const VkInstanceCreateInfo* ci, PFN_vkGetInstanceProcAddr gipa,
                     VkInstanceCreateInfo& outInfo, VkApplicationInfo& outApp,
                     const VkInstanceCreateInfo*& selected) {
  selected = ci;
  if (!ci) return;
  auto enumVer = (PFN_vkEnumerateInstanceVersion)(gipa ? gipa(nullptr, "vkEnumerateInstanceVersion") : nullptr);
  uint32_t loaderVer = VK_API_VERSION_1_0;
  if (!enumVer || enumVer(&loaderVer) != VK_SUCCESS || loaderVer < VK_API_VERSION_1_3) return;
  if (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion >= VK_API_VERSION_1_3) return;
  outApp = ci->pApplicationInfo ? *ci->pApplicationInfo : VkApplicationInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  outApp.apiVersion = VK_API_VERSION_1_3;
  outInfo = *ci;
  outInfo.pApplicationInfo = &outApp;
  selected = &outInfo;
  Log("ANR: upgraded VkApplicationInfo::apiVersion to Vulkan 1.3 for native compute kernels");
}

bool AnrPlanDevice(VkInstance instance, VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, VkDeviceCreateInfo& planned) {
  if (!ci || !AnrLoad() || S().failed) return false;
  auto& s = S();
  std::lock_guard<std::recursive_mutex> guard(s.lock);
  auto vk = (PFN_vkGetInstanceProcAddr)GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkGetInstanceProcAddr");
  if (!vk) return false;
  auto qProps = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vk(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
  auto extProps = (PFN_vkEnumerateDeviceExtensionProperties)vk(instance, "vkEnumerateDeviceExtensionProperties");
  auto getFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)vk(instance, "vkGetPhysicalDeviceFeatures2");
  if (!qProps || !extProps || !getFeatures2) return false;

  uint32_t qCount = 0;
  qProps(pd, &qCount, nullptr);
  std::vector<VkQueueFamilyProperties> families(qCount);
  qProps(pd, &qCount, families.data());

  s.queueDescs.assign(ci->pQueueCreateInfos, ci->pQueueCreateInfos + ci->queueCreateInfoCount);
  s.dedicatedPresentQueue = false;
  s.presentQueueIdx = 0;
  int gfxIdx = -1;
  for (size_t i = 0; i < s.queueDescs.size(); ++i) {
    uint32_t fam = s.queueDescs[i].queueFamilyIndex;
    if (fam < qCount && (families[fam].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
      gfxIdx = int(i);
      break;
    }
  }
  if (gfxIdx < 0) return false;
  s.gameFamily = s.queueDescs[gfxIdx].queueFamilyIndex;
  s.presentFamily = s.gameFamily;

  if (!SimulateAmd() && families[s.gameFamily].queueCount >= s.queueDescs[gfxIdx].queueCount + 1) {
    auto& q = s.queueDescs[gfxIdx];
    s.queuePriorities.assign(q.pQueuePriorities, q.pQueuePriorities + q.queueCount);
    s.queuePriorities.push_back(1.0f);
    s.presentQueueIdx = q.queueCount;
    q.queueCount += 1;
    q.pQueuePriorities = s.queuePriorities.data();
    s.dedicatedPresentQueue = true;
    Log("ANR: reserved extra graphics queue index=%u for async FG presentation", s.presentQueueIdx);
  } else {
    Log("ANR: single graphics queue mode (family=%u); synchronized present sharing active", s.gameFamily);
  }

  uint32_t availExtCount = 0;
  extProps(pd, nullptr, &availExtCount, nullptr);
  std::vector<VkExtensionProperties> availExts(availExtCount);
  extProps(pd, nullptr, &availExtCount, availExts.data());
  auto supportsExt = [&](const char* name) {
    for (const auto& e : availExts) if (strcmp(e.extensionName, name) == 0) return true;
    return false;
  };

  s.devExtensions.assign(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
  auto addExt = [&](const char* name) {
    if (!supportsExt(name)) return false;
    for (const char* cur : s.devExtensions) if (strcmp(cur, name) == 0) return true;
    s.devExtensions.push_back(name);
    return true;
  };
  bool hasCoopExt = addExt("VK_KHR_cooperative_matrix");
  addExt("VK_KHR_synchronization2");
  addExt("VK_KHR_timeline_semaphore");
  addExt("VK_KHR_16bit_storage");
  addExt("VK_KHR_8bit_storage");
  addExt("VK_KHR_shader_float16_int8");
  addExt("VK_EXT_subgroup_size_control");
  addExt("VK_KHR_buffer_device_address");

  // Query device capabilities without duplicating any sType in ci->pNext
  bool seenVk11 = false, seenVk12 = false, seenVk13 = false;
  std::unordered_set<VkStructureType> seenTypes;
  for (auto* next = (const VkBaseInStructure*)ci->pNext; next; next = next->pNext) {
    seenTypes.insert(next->sType);
    if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) seenVk11 = true;
    if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) seenVk12 = true;
    if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) seenVk13 = true;
  }

  VkPhysicalDeviceFeatures2 sup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  void* tail = nullptr;
  auto chainSup = [&](auto& feat) { feat.pNext = tail; tail = &feat; };
  s.fTimeline = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
  s.fSync2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
  s.fF16I8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
  s.f16Bit = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES};
  s.f8Bit = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES};
  s.fSubgroup = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES};
  s.fCoopMat = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
  s.fBda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};

  chainSup(s.fTimeline);
  chainSup(s.fSync2);
  chainSup(s.fF16I8);
  chainSup(s.f16Bit);
  chainSup(s.f8Bit);
  chainSup(s.fSubgroup);
  chainSup(s.fBda);
  if (hasCoopExt) chainSup(s.fCoopMat);
  sup.pNext = tail;
  getFeatures2(pd, &sup);

  planned = *ci;
  planned.queueCreateInfoCount = uint32_t(s.queueDescs.size());
  planned.pQueueCreateInfos = s.queueDescs.data();
  planned.enabledExtensionCount = uint32_t(s.devExtensions.size());
  planned.ppEnabledExtensionNames = s.devExtensions.data();
  planned.pNext = ci->pNext;

  auto attachFeat = [&](auto& feat, bool blocked) {
    if (!blocked && !seenTypes.count(feat.sType)) {
      feat.pNext = (void*)planned.pNext;
      planned.pNext = &feat;
    }
  };
  attachFeat(s.fTimeline, seenVk12);
  attachFeat(s.fSync2, seenVk13);
  attachFeat(s.fF16I8, seenVk12);
  attachFeat(s.f8Bit, seenVk12);
  attachFeat(s.fBda, seenVk12);
  attachFeat(s.f16Bit, seenVk11);
  attachFeat(s.fSubgroup, seenVk13);
  attachFeat(s.fCoopMat, !hasCoopExt);

  s.physical = pd;
  Log("ANR: planned Vulkan device (coopMatrix=%u sync2=%u timeline=%u float16=%u int8=%u)",
      unsigned(s.fCoopMat.cooperativeMatrix), unsigned(s.fSync2.synchronization2),
      unsigned(s.fTimeline.timelineSemaphore), unsigned(s.fF16I8.shaderFloat16),
      unsigned(s.fF16I8.shaderInt8));
  return true;
}

void AnrDeviceReady(VkInstance instance, VkPhysicalDevice pd, VkDevice device, uint32_t graphicsFamily,
                    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa) {
  auto& s = S();
  std::lock_guard<std::recursive_mutex> guard(s.lock);
  if (s.failed || !s.module) return;
  s.instance = instance;
  s.physical = pd;
  s.device = device;
  s.gipa = gipa;
  s.gdpa = gdpa;
  if (!s.gameFamily) s.gameFamily = graphicsFamily;

  auto getMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)(gipa ? gipa(instance, "vkGetPhysicalDeviceMemoryProperties") : nullptr);
  if (getMemProps) getMemProps(pd, &s.memProps);

#define RESOLVE(field, sym) s.field = (decltype(s.field))gdpa(device, sym)
  RESOLVE(fnGetQueue, "vkGetDeviceQueue");
  RESOLVE(fnQueueSubmit, "vkQueueSubmit");
  RESOLVE(fnDeviceWaitIdle, "vkDeviceWaitIdle");
  RESOLVE(fnQueueWaitIdle, "vkQueueWaitIdle");
  RESOLVE(fnCreateImage, "vkCreateImage");
  RESOLVE(fnDestroyImage, "vkDestroyImage");
  RESOLVE(fnGetImageMemReq, "vkGetImageMemoryRequirements");
  RESOLVE(fnAllocateMemory, "vkAllocateMemory");
  RESOLVE(fnFreeMemory, "vkFreeMemory");
  RESOLVE(fnBindImageMemory, "vkBindImageMemory");
  RESOLVE(fnCreateImageView, "vkCreateImageView");
  RESOLVE(fnDestroyImageView, "vkDestroyImageView");
  RESOLVE(fnCreatePool, "vkCreateCommandPool");
  RESOLVE(fnDestroyPool, "vkDestroyCommandPool");
  RESOLVE(fnAllocCmd, "vkAllocateCommandBuffers");
  RESOLVE(fnFreeCmd, "vkFreeCommandBuffers");
  RESOLVE(fnBeginCmd, "vkBeginCommandBuffer");
  RESOLVE(fnEndCmd, "vkEndCommandBuffer");
  RESOLVE(fnResetCmd, "vkResetCommandBuffer");
  RESOLVE(fnCreateFence, "vkCreateFence");
  RESOLVE(fnDestroyFence, "vkDestroyFence");
  RESOLVE(fnWaitFences, "vkWaitForFences");
  RESOLVE(fnResetFences, "vkResetFences");
  RESOLVE(fnCreateSem, "vkCreateSemaphore");
  RESOLVE(fnDestroySem, "vkDestroySemaphore");
  RESOLVE(fnBarrier, "vkCmdPipelineBarrier");
  RESOLVE(fnCopyImage, "vkCmdCopyImage");
  RESOLVE(fnBlitImage, "vkCmdBlitImage");
  RESOLVE(fnCreateSwapchain, "vkCreateSwapchainKHR");
  RESOLVE(fnDestroySwapchain, "vkDestroySwapchainKHR");
  RESOLVE(fnGetSwapchainImages, "vkGetSwapchainImagesKHR");
  RESOLVE(fnAcquire, "vkAcquireNextImageKHR");
  RESOLVE(fnPresent, "vkQueuePresentKHR");
#undef RESOLVE

  s.fnGetQueue(device, s.gameFamily, 0, &s.gameQueue);
  xess_bridge::QueueMutex(s.gameQueue);
  if (s.dedicatedPresentQueue) {
    s.fnGetQueue(device, s.presentFamily, s.presentQueueIdx, &s.presentQueue);
    xess_bridge::QueueMutex(s.presentQueue);
  } else {
    s.presentQueue = s.gameQueue;
  }

  VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pi.queueFamilyIndex = s.gameFamily;
  s.fnCreatePool(device, &pi, nullptr, &s.evalPool);
  pi.queueFamilyIndex = s.presentFamily;
  s.fnCreatePool(device, &pi, nullptr, &s.presentPool);

  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = s.evalPool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  s.fnAllocCmd(device, &cai, &s.utilCmd);
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  s.fnCreateFence(device, &fi, nullptr, &s.utilFence);

  for (auto& slot : s.evalSlots) {
    s.fnAllocCmd(device, &cai, &slot.cmd);
    s.fnCreateFence(device, &fi, nullptr, &slot.evalFence);
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    s.fnCreateSem(device, &sci, nullptr, &slot.evalDoneSem);
  }
  cai.commandPool = s.presentPool;
  for (auto& pc : s.presentCmdSlots) {
    s.fnAllocCmd(device, &cai, &pc.cmd);
    s.fnCreateFence(device, &fi, nullptr, &pc.fence);
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    s.fnCreateSem(device, &sci, nullptr, &pc.acquireSem);
  }

  uint32_t r = s.fnInit(0x52445232ull, s.anrDir.c_str(), instance, pd, device, gipa, gdpa, kNgxVersionApi, nullptr);
  if (r != kNgxSuccess) {
    char detail[128];
    snprintf(detail, sizeof(detail), "NVSDK_NGX_VULKAN_Init_Ext2 failed (0x%x)", r);
    RuntimeErrors::ReportError(RuntimeErrors::Code::ProviderInit, detail, int(r));
    Log("ANR: %s", detail);
    s.failed = true;
    return;
  }
  s.ngxInitialized = true;
  Log("ANR: NGX Vulkan initialized cleanly");
}

VkResult AnrCreateSwapchain(VkDevice d, const VkSwapchainCreateInfoKHR* ci,
                            const VkAllocationCallbacks* allocator, VkSwapchainKHR* out) {
  auto& s = S();
  std::lock_guard<std::recursive_mutex> guard(s.lock);
  if (!ci || !out) return VK_ERROR_INITIALIZATION_FAILED;
  auto native = s.fnCreateSwapchain;
  if (s.failed || !s.ngxInitialized) return native(d, ci, allocator, out);

  if (s.chain) {
    Log("ANR: retiring previous virtual swapchain for recreation");
    s.retiredChains.insert(s.chain->virtualHandle);
    DestroySwapchainResources();
  }

  // Prepare real swapchain descriptor (respects anti-tearing, unwraps single-device LOCAL extension)
  VkSwapchainCreateInfoKHR realCi = *ci;
  realCi.oldSwapchain = VK_NULL_HANDLE;
  if (realCi.pNext && ((const VkBaseInStructure*)realCi.pNext)->sType == VK_STRUCTURE_TYPE_DEVICE_GROUP_SWAPCHAIN_CREATE_INFO_KHR) {
    const auto* grp = (const VkDeviceGroupSwapchainCreateInfoKHR*)realCi.pNext;
    if (grp->modes == VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR) realCi.pNext = grp->pNext;
  }
  realCi.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;

  if (s.gipa && s.instance && s.physical) {
    auto surfCaps = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)s.gipa(s.instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    VkSurfaceCapabilitiesKHR caps{};
    if (surfCaps && surfCaps(s.physical, ci->surface, &caps) == VK_SUCCESS) {
      uint32_t wantCount = (std::max)(ci->minImageCount, 4u);
      if (caps.maxImageCount > 0) wantCount = (std::min)(wantCount, caps.maxImageCount);
      realCi.minImageCount = (std::max)(caps.minImageCount, wantCount);
      realCi.imageUsage &= caps.supportedUsageFlags;
      if (!(realCi.imageUsage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) realCi.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    if (!Cfg().antiTearing) {
      auto getModes = (PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)s.gipa(s.instance, "vkGetPhysicalDeviceSurfacePresentModesKHR");
      uint32_t modeCount = 0;
      if (getModes && getModes(s.physical, ci->surface, &modeCount, nullptr) == VK_SUCCESS && modeCount) {
        std::vector<VkPresentModeKHR> modes(modeCount);
        if (getModes(s.physical, ci->surface, &modeCount, modes.data()) == VK_SUCCESS) {
          bool hasImmediate = false, hasMailbox = false;
          for (auto m : modes) {
            if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) hasImmediate = true;
            if (m == VK_PRESENT_MODE_MAILBOX_KHR) hasMailbox = true;
          }
          if (hasImmediate) realCi.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
          else if (hasMailbox) realCi.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        }
      }
    } else {
      realCi.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
  }

  VkSwapchainKHR realChain = VK_NULL_HANDLE;
  VkResult r = native(d, &realCi, allocator, &realChain);
  if (r != VK_SUCCESS) {
    Log("ANR: real vkCreateSwapchainKHR failed (%d); falling back to game swapchain", int(r));
    return native(d, ci, allocator, out);
  }

  uint32_t realImgCount = 0;
  s.fnGetSwapchainImages(d, realChain, &realImgCount, nullptr);
  std::vector<VkImage> realImgs(realImgCount);
  if (s.fnGetSwapchainImages(d, realChain, &realImgCount, realImgs.data()) != VK_SUCCESS || !realImgCount) {
    s.fnDestroySwapchain(d, realChain, allocator);
    return native(d, ci, allocator, out);
  }

  auto ch = std::make_unique<AnrSwapchain>();
  ch->realChain = realChain;
  ch->virtualHandle = reinterpret_cast<VkSwapchainKHR>(++s.nextVirtualHandle);
  ch->format = ci->imageFormat;
  ch->colorSpace = ci->imageColorSpace;
  ch->extent = ci->imageExtent;
  ch->realImages = std::move(realImgs);
  ch->realLayouts.assign(realImgCount, VK_IMAGE_LAYOUT_UNDEFINED);

  uint32_t vCount = (std::clamp)(ci->minImageCount, 3u, 4u);
  ch->virtualImages.resize(vCount);
  VkImageUsageFlags vUsage = ci->imageUsage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  for (auto& vi : ch->virtualImages) {
    GpuImage tmp{};
    if (!CreateGpuImage(tmp, ch->format, ch->extent.width, ch->extent.height, vUsage,
                        VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, false)) {
      for (auto& cleanup : ch->virtualImages) {
        if (cleanup.image) s.fnDestroyImage(d, cleanup.image, nullptr);
        if (cleanup.memory) s.fnFreeMemory(d, cleanup.memory, nullptr);
      }
      s.fnDestroySwapchain(d, realChain, allocator);
      s.failed = true;
      return native(d, ci, allocator, out);
    }
    vi.image = tmp.image;
    vi.memory = tmp.memory;
    vi.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  }

  // Reacquiring a real image (and waiting on the acquire semaphore)
  // guarantees the presentation engine consumed that image's previous wait.
  ch->presentWaitSemaphores.reserve(realImgCount);
  for (uint32_t i = 0; i < realImgCount; ++i) {
    VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore semaphore{};
    if (s.fnCreateSem(d, &semaphoreInfo, nullptr, &semaphore) != VK_SUCCESS) {
      for (VkSemaphore allocated : ch->presentWaitSemaphores) s.fnDestroySem(d, allocated, nullptr);
      for (const auto& image : ch->virtualImages) {
        s.fnDestroyImage(d, image.image, nullptr);
        s.fnFreeMemory(d, image.memory, nullptr);
      }
      s.fnDestroySwapchain(d, realChain, allocator);
      Log("ANR: could not allocate swapchain presentation semaphores");
      return native(d, ci, allocator, out);
    }
    ch->presentWaitSemaphores.push_back(semaphore);
  }

  std::vector<VkImage> hudImgs;
  hudImgs.reserve(ch->virtualImages.size());
  for (const auto& vi : ch->virtualImages) hudImgs.push_back(vi.image);
  HudCaptureInit(d, s.physical, s.gdpa, ch->format, ch->extent, hudImgs);

  const VkImageUsageFlags outUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  for (auto& slot : s.evalSlots) {
    CreateGpuImage(slot.backbuffer, ch->format, ch->extent.width, ch->extent.height,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, true);
    CreateGpuImage(slot.outputReal, ch->format, ch->extent.width, ch->extent.height,
                   outUsage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, true);
  }

  EnsureFeatureCreated(ch->format, ch->extent);
  s.chain = std::move(ch);
  *out = s.chain->virtualHandle;
  StartPresenterThread();
  Log("ANR: swapchain ready %ux%u fmt=%d realMode=%u virtualCount=%u realCount=%u",
      ci->imageExtent.width, ci->imageExtent.height, int(ci->imageFormat),
      unsigned(realCi.presentMode), vCount, realImgCount);
  return VK_SUCCESS;
}

PFN_vkVoidFunction AnrOverride(const char* name) {
  if (strcmp(name, "vkGetSwapchainImagesKHR") == 0) {
    return (PFN_vkVoidFunction)+[](VkDevice d, VkSwapchainKHR sc, uint32_t* n, VkImage* images) -> VkResult {
      auto& s = S();
      if (!OwnSwapchain(sc)) return s.fnGetSwapchainImages(d, sc, n, images);
      const uint32_t cnt = uint32_t(s.chain->virtualImages.size());
      if (!images) { *n = cnt; return VK_SUCCESS; }
      const uint32_t copyCnt = (std::min)(*n, cnt);
      for (uint32_t i = 0; i < copyCnt; ++i) images[i] = s.chain->virtualImages[i].image;
      *n = copyCnt;
      return copyCnt < cnt ? VK_INCOMPLETE : VK_SUCCESS;
    };
  }
  if (strcmp(name, "vkAcquireNextImageKHR") == 0) {
    return (PFN_vkVoidFunction)+[](VkDevice d, VkSwapchainKHR sc, uint64_t timeout,
                                    VkSemaphore sem, VkFence fence, uint32_t* index) -> VkResult {
      auto& s = S();
      if (!OwnSwapchain(sc)) return s.fnAcquire(d, sc, timeout, sem, fence, index);
      if (s.chain->needsRecreation.load(std::memory_order_acquire)) return VK_ERROR_OUT_OF_DATE_KHR;
      const uint32_t cnt = uint32_t(s.chain->virtualImages.size());
      const uint32_t idx = s.chain->nextVirtualIdx % cnt;
      auto& vi = s.chain->virtualImages[idx];
      if (vi.evalEpoch) {
        auto& prevSlot = s.evalSlots[vi.evalSlotIdx % uint32_t(s.evalSlots.size())];
        if (prevSlot.epoch == vi.evalEpoch) {
          const VkResult wait = s.fnWaitFences(d, 1, &prevSlot.evalFence, VK_TRUE, 5000000000ull);
          if (wait != VK_SUCCESS) return wait;
        }
      }
      if (vi.presentEpoch) {
        auto& prevPc = s.presentCmdSlots[vi.presentSlotIdx % uint32_t(s.presentCmdSlots.size())];
        if (prevPc.epoch == vi.presentEpoch) {
          const VkResult wait = s.fnWaitFences(d, 1, &prevPc.fence, VK_TRUE, 5000000000ull);
          if (wait != VK_SUCCESS) return wait;
        }
      }
      if (sem || fence) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.signalSemaphoreCount = sem ? 1u : 0u;
        si.pSignalSemaphores = sem ? &sem : nullptr;
        xess_bridge::QueueGuard guard(s.gameQueue, true);
        const VkResult submitted = s.fnQueueSubmit(s.gameQueue, 1, &si, fence);
        if (submitted != VK_SUCCESS) return submitted;
      }
      DlssNrFinishedImageAcquired(vi.image);
      HudCaptureAcquireImage(vi.image);
      s.chain->nextVirtualIdx = (idx + 1) % cnt;
      *index = idx;
      return s.chain->suboptimal.load(std::memory_order_acquire) ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
    };
  }
  if (strcmp(name, "vkAcquireNextImage2KHR") == 0) {
    return (PFN_vkVoidFunction)+[](VkDevice d, const VkAcquireNextImageInfoKHR* info, uint32_t* index) -> VkResult {
      if (!info) return VK_ERROR_INITIALIZATION_FAILED;
      if (OwnSwapchain(info->swapchain)) {
        auto acq = (PFN_vkAcquireNextImageKHR)AnrOverride("vkAcquireNextImageKHR");
        return acq(d, info->swapchain, info->timeout, info->semaphore, info->fence, index);
      }
      auto native2 = (PFN_vkAcquireNextImage2KHR)S().gdpa(d, "vkAcquireNextImage2KHR");
      return native2 ? native2(d, info, index) : VK_ERROR_INITIALIZATION_FAILED;
    };
  }
  if (strcmp(name, "vkDestroySwapchainKHR") == 0) {
    return (PFN_vkVoidFunction)+[](VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks* allocator) {
      auto& s = S();
      if (s.retiredChains.erase(sc)) return;
      if (OwnSwapchain(sc)) {
        std::lock_guard<std::recursive_mutex> guard(s.lock);
        DestroySwapchainResources();
        return;
      }
      s.fnDestroySwapchain(d, sc, allocator);
    };
  }
  return nullptr;
}

bool AnrPrepare(VkCommandBuffer cmd, VkImage depth, VkImageView depthView,
                VkImage mv, VkImageView mvView, VkFormat depthFmt, VkFormat mvFmt,
                uint32_t dw, uint32_t dh, uint32_t mw, uint32_t mh,
                uint32_t renderW, uint32_t renderH, uint32_t activeMvW, uint32_t activeMvH,
                uint32_t depthX, uint32_t depthY, uint32_t mvX, uint32_t mvY,
                float jx, float jy, float sx, float sy,
                const ImageState& ds, const ImageState& ms,
                const sl::Constants& camera, int flags) {
  (void)depthView;
  (void)mvView;
  auto& s = S();
  if (s.failed || !s.chain || !s.ngxInitialized || !cmd || !depth || !mv) return false;
  if (Rt().fgUserOff.load(std::memory_order_relaxed)) {
    HudCaptureBeginFrame(0);
    return false;
  }

  std::lock_guard<std::mutex> lk(s.snapMutex);
  auto& snap = s.snaps[s.nextSnapIdx % uint32_t(s.snaps.size())];
  s.nextSnapIdx = (s.nextSnapIdx + 1) % uint32_t(s.snaps.size());

  const VkImageAspectFlags dCopyAspect = VK_IMAGE_ASPECT_DEPTH_BIT |
      (HasStencilAspect(depthFmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : VkImageAspectFlags(0));
  if (!CreateGpuImage(snap.depth, depthFmt, dw, dh,
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_DEPTH_BIT, dCopyAspect, false) ||
      !CreateGpuImage(snap.mvec, mvFmt, mw, mh,
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, false)) {
    snap.valid = false;
    return false;
  }

  ImageBarrier(cmd, depth, dCopyAspect, ds.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  ImageBarrier(cmd, snap.depth.image, dCopyAspect, snap.depth.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               0, VK_ACCESS_TRANSFER_WRITE_BIT);
  VkImageCopy dCopy{};
  dCopy.srcSubresource = {dCopyAspect, 0, 0, 1};
  dCopy.dstSubresource = {dCopyAspect, 0, 0, 1};
  dCopy.extent = {dw, dh, 1};
  s.fnCopyImage(cmd, depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                snap.depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dCopy);
  snap.depth.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  ImageBarrier(cmd, depth, dCopyAspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ds.layout,
               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);

  ImageBarrier(cmd, mv, VK_IMAGE_ASPECT_COLOR_BIT, ms.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  ImageBarrier(cmd, snap.mvec.image, VK_IMAGE_ASPECT_COLOR_BIT, snap.mvec.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               0, VK_ACCESS_TRANSFER_WRITE_BIT);
  VkImageCopy mCopy{};
  mCopy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  mCopy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  mCopy.extent = {mw, mh, 1};
  s.fnCopyImage(cmd, mv, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                snap.mvec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &mCopy);
  snap.mvec.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  ImageBarrier(cmd, mv, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ms.layout,
               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);

  snap.renderW = renderW;
  snap.renderH = renderH;
  snap.depthW = dw;
  snap.depthH = dh;
  snap.mvW = mw;
  snap.mvH = mh;
  snap.activeMvW = activeMvW;
  snap.activeMvH = activeMvH;
  snap.depthX = depthX;
  snap.depthY = depthY;
  snap.mvX = mvX;
  snap.mvY = mvY;
  snap.jitterX = jx;
  snap.jitterY = jy;
  snap.mvScaleX = Cfg().mvecScaleNormalized ? sx : (activeMvW ? sx * float(activeMvW) : sx);
  snap.mvScaleY = Cfg().mvecScaleNormalized ? sy : (activeMvH ? sy * float(activeMvH) : sy);
  snap.camera = camera;
  snap.flags = flags;
  snap.epoch = ++s.prepareEpoch;
  snap.cmd = cmd;
  snap.submitted = false;
  snap.presented = false;
  snap.valid = true;
  s.snapCmdMap[cmd] = snap.epoch;

  if (!s.qpcFreq.QuadPart) QueryPerformanceFrequency(&s.qpcFreq);
  LARGE_INTEGER prepQpc{};
  QueryPerformanceCounter(&prepQpc);
  if (s.lastPrepareQpc.QuadPart && s.qpcFreq.QuadPart && prepQpc.QuadPart > s.lastPrepareQpc.QuadPart) {
    uint64_t prepDeltaUs = uint64_t(((prepQpc.QuadPart - s.lastPrepareQpc.QuadPart) * 1000000ll) / s.qpcFreq.QuadPart);
    if (prepDeltaUs >= 1500 && prepDeltaUs <= 250000) {
      s.smoothedRenderUs = (s.smoothedRenderUs * 3 + prepDeltaUs) / 4;
    }
  }
  s.lastPrepareQpc = prepQpc;

  HudCaptureBeginFrame(snap.epoch);
  return true;
}

void AnrExecuteCommands(VkCommandBuffer primary, uint32_t count, const VkCommandBuffer* secondary) {
  auto& s = S();
  if (!primary || !secondary || !count) return;
  std::lock_guard<std::mutex> lk(s.snapMutex);
  for (uint32_t i = 0; i < count; ++i) {
    auto it = s.snapCmdMap.find(secondary[i]);
    if (it != s.snapCmdMap.end()) {
      s.snapCmdMap[primary] = it->second;
      break;
    }
  }
}

void AnrOnSubmit(uint32_t count, const VkCommandBuffer* cmds) {
  auto& s = S();
  if (!cmds || !count) return;
  std::lock_guard<std::mutex> lk(s.snapMutex);
  for (uint32_t i = 0; i < count; ++i) {
    auto it = s.snapCmdMap.find(cmds[i]);
    if (it != s.snapCmdMap.end()) {
      const uint64_t ep = it->second;
      for (auto& snap : s.snaps) {
        if (snap.valid && snap.epoch == ep) snap.submitted = true;
      }
    }
  }
}

void AnrForgetCommand(VkCommandBuffer cmd) {
  auto& s = S();
  if (!cmd) return;
  std::lock_guard<std::mutex> lk(s.snapMutex);
  s.snapCmdMap.erase(cmd);
}

VkResult AnrPresent(VkQueue q, const VkPresentInfoKHR* pi, bool evalSeen) {
  auto& s = S();
  if (!pi || !pi->pSwapchains || !pi->swapchainCount || !pi->pImageIndices) return VK_ERROR_INITIALIZATION_FAILED;
  if (!OwnSwapchain(pi->pSwapchains[0])) return s.fnPresent(q, pi);
  if (s.chain->needsRecreation.load(std::memory_order_acquire)) return VK_ERROR_OUT_OF_DATE_KHR;

  if (s.recreateFeaturePending.load(std::memory_order_acquire) && s.chain && !s.failed) {
    WaitAllPresentJobs();
    if (s.device && s.fnDeviceWaitIdle) s.fnDeviceWaitIdle(s.device);
    ReleaseFeatureLocked();
    s.recreateFeaturePending.store(false, std::memory_order_release);
    s.evalErrorStreak = 0;
    s.wasGenerating = false;
    s.frameCounter = 0;
    s.dynCtrl.Reset();
    s.periodTracker.Reset();
    EnsureFeatureCreated(s.chain->format, s.chain->extent);
  }

  // Measure render and present cadence without self-reinforcing wait feedback.
  if (!s.qpcFreq.QuadPart) QueryPerformanceFrequency(&s.qpcFreq);
  LARGE_INTEGER nowQpc{};
  QueryPerformanceCounter(&nowQpc);
  float instantBaseFps = 0.f;
  double instantFrameMs = 16.667;
  bool fpsDropOrSpike = false;
  if (s.lastPresentQpc.QuadPart && s.qpcFreq.QuadPart && nowQpc.QuadPart > s.lastPresentQpc.QuadPart) {
    uint64_t deltaUs = uint64_t(((nowQpc.QuadPart - s.lastPresentQpc.QuadPart) * 1000000ll) / s.qpcFreq.QuadPart);
    instantFrameMs = double(deltaUs) / 1000.0;
    s.lastFrameMs = instantFrameMs;
    uint64_t pureUs = (s.lastWaitUs < deltaUs) ? (deltaUs - s.lastWaitUs) : deltaUs;
    // Only reset ANR on genuine stalls (>125ms / <8 FPS or huge 3x hitches above 75ms),
    // never during normal 20-30 FPS gameplay (33-50ms).
    if (pureUs > 125000 || (s.lastPureUs >= 4000 && pureUs > (s.lastPureUs * 30ull) / 10ull && pureUs > 75000)) {
      fpsDropOrSpike = true;
    }
    s.lastPureUs = pureUs;
    if (deltaUs > 250000) {
      s.periodTracker.Reset();
      s.smoothedIntervalUs = 16667;
    } else {
      s.smoothedIntervalUs = s.periodTracker.RecordDelta(deltaUs);
    }
    if (pureUs >= 1500 && pureUs <= 250000) {
      instantBaseFps = 1000000.f / float(pureUs);
    }
  } else {
    instantFrameMs = s.lastFrameMs;
  }
  s.lastSleepMs = double(s.lastWaitUs) / 1000.0;
  s.lastPresentQpc = nowQpc;
  const float pureBaseFps = (evalSeen && s.smoothedRenderUs >= 1500)
      ? (1000000.f / float(s.smoothedRenderUs))
      : instantBaseFps;
  (void)pureBaseFps;

  bool off = Rt().fgUserOff.load(std::memory_order_relaxed);
  uint32_t multiplier = Rt().frames;
  bool requestOff = false;
  if (ConsumeMenuRequest(requestOff, multiplier)) {
    off = requestOff;
    Rt().fgUserOff = off;
    Rt().frames = multiplier;
  }

  PreparedSnap snap{};
  {
    std::lock_guard<std::mutex> lk(s.snapMutex);
    if (evalSeen) {
      size_t chosenIdx = SIZE_MAX;
      uint64_t bestEpoch = 0;
      for (size_t i = 0; i < s.snaps.size(); ++i) {
        const auto& cand = s.snaps[i];
        if (cand.valid && cand.submitted && !cand.presented && cand.epoch > bestEpoch) {
          bestEpoch = cand.epoch;
          chosenIdx = i;
        }
      }
      if (chosenIdx != SIZE_MAX) {
        snap = s.snaps[chosenIdx];
        for (auto& cand : s.snaps) {
          if (cand.valid && !cand.presented && cand.epoch <= bestEpoch) cand.presented = true;
        }
      }
    }
  }

  const uint32_t vIdx = pi->pImageIndices[0] % uint32_t(s.chain->virtualImages.size());
  auto& vImg = s.chain->virtualImages[vIdx];

  const FfxApiResource hudRes = (evalSeen && snap.valid && !off)
      ? HudCaptureResourceForFrame(snap.epoch, vImg.image)
      : FfxApiResource{};
  const bool haveHud = hudRes.resource != nullptr;
  if (haveHud) s.hudEverSeen = true;

  const uint32_t maxFrames = (std::max)(1u, s.maxGenerated);
  bool generate = !s.failed && s.ngxInitialized && s.handle && evalSeen && snap.valid && !off && !fpsDropOrSpike &&
                  (haveHud || (!s.hudEverSeen && !MenuHasDrawing()));

  const bool dynFg = Rt().dynamicFG.load(std::memory_order_relaxed);
  if (dynFg) {
    const uint32_t refreshHz = EffectiveRefreshRateHz();
    xemfg_standalone::DynamicSettings ds{};
    ds.enabled = generate;
    ds.maxFrames = (std::clamp)(maxFrames + 1u, 2u, 6u);
    ds.targetFps = EffectiveDynamicTargetFps(Rt().dynamicTargetFPS.load(std::memory_order_relaxed), refreshHz, Rt().vrrMode.load(std::memory_order_relaxed));
    ds.rounding = 1;
    ds.allow1x = true;
    ds.targetAsCap = false;
    ds.limitFps = 0u; // FPSCap is a rendered-rate limit, not an output-rate ceiling for Dynamic FG.
    xemfg_standalone::DynamicFrames::Frame df{};
    df.nowMs = s.qpcFreq.QuadPart ? double(nowQpc.QuadPart) * 1000.0 / double(s.qpcFreq.QuadPart) : double(GetTickCount64());
    df.frameMs = instantFrameMs;
    df.sleepMs = s.lastSleepMs;
    df.presentMs = 0.0;
    df.refreshFps = double(refreshHz);
    df.focus = []() noexcept -> int {
      const HWND fg = GetForegroundWindow();
      if (!fg) return -1;
      DWORD pid = 0;
      GetWindowThreadProcessId(fg, &pid);
      return pid == GetCurrentProcessId() ? 1 : 0;
    }();
    df.frames = s.dynActive ? (s.dynActive + 1u) : 1u;
    const uint32_t nextPresented = s.dynCtrl.Update(df, ds);
    const uint32_t dynGen = nextPresented > 1u ? (std::clamp)(nextPresented - 1u, 1u, maxFrames) : 0u;
    s.dynActive = dynGen;
    Rt().dynamicActiveFrames.store(dynGen, std::memory_order_relaxed);
    if (dynGen == 0) {
      generate = false;
      multiplier = 0;
    } else {
      multiplier = dynGen;
    }
  } else {
    multiplier = (std::clamp)(multiplier, 1u, maxFrames);
    s.dynCtrl.Reset();
    s.dynActive = multiplier;
    Rt().frames = multiplier;
    Rt().dynamicActiveFrames.store(multiplier, std::memory_order_relaxed);
  }
  Rt().maxFrames = maxFrames;
  UpdateMenuRuntime(off, Rt().frames);

  // When FG is off (or eval unavailable), bypass async buffering and present synchronously to avoid panning judder.
  if (!generate) {
    s.wasGenerating = false;
    WaitAllPresentJobs();
    if (!s.chain || !s.chain->realChain || s.chain->needsRecreation.load(std::memory_order_acquire)) {
      if (pi->pResults) pi->pResults[0] = VK_ERROR_OUT_OF_DATE_KHR;
      return VK_ERROR_OUT_OF_DATE_KHR;
    }

    const uint32_t pcIdx = s.nextPresentCmdIdx % uint32_t(s.presentCmdSlots.size());
    auto& pc = s.presentCmdSlots[pcIdx];

    const uint64_t waitStartUs = NowQpcUs();
    if (s.fnWaitFences(s.device, 1, &pc.fence, VK_TRUE, 5000000000ull) != VK_SUCCESS) {
      if (pi->pResults) pi->pResults[0] = VK_ERROR_DEVICE_LOST;
      return VK_ERROR_DEVICE_LOST;
    }

    uint32_t realImgIdx = 0;
    const VkResult acqRes = s.fnAcquire(s.device, s.chain->realChain, 2000000000ull, pc.acquireSem, VK_NULL_HANDLE, &realImgIdx);
    s.lastWaitUs = NowQpcUs() - waitStartUs;
    if (acqRes == VK_ERROR_OUT_OF_DATE_KHR) {
      s.chain->needsRecreation.store(true, std::memory_order_release);
      if (pi->pResults) pi->pResults[0] = VK_ERROR_OUT_OF_DATE_KHR;
      return VK_ERROR_OUT_OF_DATE_KHR;
    }
    if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR) {
      if (s.fnQueueWaitIdle && acqRes < 0) s.chain->needsRecreation.store(true, std::memory_order_release);
      if (pi->pResults) pi->pResults[0] = acqRes;
      return acqRes;
    }
    if (acqRes == VK_SUBOPTIMAL_KHR) s.chain->suboptimal.store(true, std::memory_order_release);

    s.nextPresentCmdIdx = (pcIdx + 1) % uint32_t(s.presentCmdSlots.size());
    s.fnResetFences(s.device, 1, &pc.fence);

    VkImage dstImg = s.chain->realImages[realImgIdx];
    const VkImageLayout dstOld = s.chain->realLayouts[realImgIdx];
    const VkImageLayout vOld = vImg.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : vImg.layout;

    s.fnResetCmd(pc.cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    s.fnBeginCmd(pc.cmd, &bi);

    ImageBarrier(pc.cmd, vImg.image, VK_IMAGE_ASPECT_COLOR_BIT, vOld, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    ImageBarrier(pc.cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT, dstOld, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);

    VkImageCopy copyRegion{};
    copyRegion.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copyRegion.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copyRegion.extent = {s.chain->extent.width, s.chain->extent.height, 1};
    s.fnCopyImage(pc.cmd, vImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyRegion);

    ImageBarrier(pc.cmd, vImg.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT);
    vImg.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    ImageBarrier(pc.cmd, dstImg, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
    s.chain->realLayouts[realImgIdx] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    s.fnEndCmd(pc.cmd);

    std::vector<VkSemaphore> waitSems;
    waitSems.reserve(pi->waitSemaphoreCount + 1);
    std::vector<VkPipelineStageFlags> waitStages;
    waitStages.reserve(pi->waitSemaphoreCount + 1);
    for (uint32_t i = 0; i < pi->waitSemaphoreCount; ++i) {
      waitSems.push_back(pi->pWaitSemaphores[i]);
      waitStages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
    waitSems.push_back(pc.acquireSem);
    waitStages.push_back(VK_PIPELINE_STAGE_TRANSFER_BIT);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = uint32_t(waitSems.size());
    si.pWaitSemaphores = waitSems.data();
    si.pWaitDstStageMask = waitStages.data();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &pc.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &s.chain->presentWaitSemaphores[realImgIdx];
    // Synchronous passthrough follows the queue supplied by the game for presentation.
    VkQueue presentQ = q;
    {
      xess_bridge::QueueGuard guard(presentQ, true);
      if (s.fnQueueSubmit(presentQ, 1, &si, pc.fence) != VK_SUCCESS) {
        if (pi->pResults) pi->pResults[0] = VK_ERROR_DEVICE_LOST;
        return VK_ERROR_DEVICE_LOST;
      }
    }
    pc.epoch = ++s.frameCounter;
    vImg.presentSlotIdx = pcIdx;
    vImg.presentEpoch = pc.epoch;

    VkPresentInfoKHR realPi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    realPi.waitSemaphoreCount = 1;
    realPi.pWaitSemaphores = &s.chain->presentWaitSemaphores[realImgIdx];
    realPi.swapchainCount = 1;
    realPi.pSwapchains = &s.chain->realChain;
    realPi.pImageIndices = &realImgIdx;
    VkResult presRes = VK_SUCCESS;
    {
      xess_bridge::QueueGuard guard(presentQ, true);
      presRes = s.fnPresent(presentQ, &realPi);
    }
    if (presRes == VK_ERROR_OUT_OF_DATE_KHR) {
      s.chain->needsRecreation.store(true, std::memory_order_release);
    } else if (presRes == VK_SUBOPTIMAL_KHR) {
      s.chain->suboptimal.store(true, std::memory_order_release);
    } else if (presRes == VK_SUCCESS && acqRes == VK_SUCCESS) {
      s.chain->suboptimal.store(false, std::memory_order_release);
    }

    (void)s.actualPresentedCount.exchange(0, std::memory_order_relaxed);
    s.smoothedMeasuredRatio = 1.0f;
    SetFPSGenerationActive(false);
    RecordDisplayedFrames((presRes == VK_SUCCESS || presRes == VK_SUBOPTIMAL_KHR) ? 1u : 0u);
    UpdateMenuStats(maxFrames, 0, 1.0f);
    const VkResult outRes = (presRes == VK_SUCCESS && s.chain->suboptimal.load(std::memory_order_acquire)) ? VK_SUBOPTIMAL_KHR : presRes;
    if (pi->pResults) pi->pResults[0] = outRes;
    return outRes;
  }

  const uint64_t waitStartUs = NowQpcUs();
  const uint32_t evalIdx = s.nextEvalIdx % uint32_t(s.evalSlots.size());
  s.nextEvalIdx = (s.nextEvalIdx + 1) % uint32_t(s.evalSlots.size());
  {
    s.gameWaitingOnPresenter.store(true, std::memory_order_release);
    std::unique_lock<std::mutex> lk(s.presenterMutex);
    s.presenterCv.wait(lk, [&]() {
      return (!s.evalSlots[evalIdx].presenting && s.presentQueueJobs.empty()) || s.presenterStop;
    });
    s.gameWaitingOnPresenter.store(false, std::memory_order_release);
  }
  auto& slot = s.evalSlots[evalIdx];
  const VkResult waited = s.fnWaitFences(s.device, 1, &slot.evalFence, VK_TRUE, 5000000000ull);
  if (waited != VK_SUCCESS) {
    if (pi->pResults) pi->pResults[0] = waited;
    return waited;
  }
  s.lastWaitUs = NowQpcUs() - waitStartUs;
  s.fnResetFences(s.device, 1, &slot.evalFence);

  const uint64_t fid = ++s.frameCounter;

  if (generate) {
    const VkImageUsageFlags outUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageAspectFlags dCopyAspect = VK_IMAGE_ASPECT_DEPTH_BIT |
        (HasStencilAspect(snap.depth.format) ? VK_IMAGE_ASPECT_STENCIL_BIT : VkImageAspectFlags(0));
    if (!CreateGpuImage(slot.depth, snap.depth.format, snap.depthW, snap.depthH,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_ASPECT_DEPTH_BIT, dCopyAspect, true) ||
        !CreateGpuImage(slot.mvec, snap.mvec.format, snap.mvW, snap.mvH,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, true)) {
      generate = false;
    }
    if (generate && haveHud) {
      if (!CreateGpuImage(slot.hudless, s.chain->format, s.chain->extent.width, s.chain->extent.height,
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, true)) {
        generate = false;
      }
    }
    if (generate) {
      for (uint32_t i = 0; i < multiplier && i < 5u; ++i) {
        if (!CreateGpuImage(slot.outputInterp[i], s.chain->format, s.chain->extent.width, s.chain->extent.height,
                            outUsage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_ASPECT_COLOR_BIT, true)) {
          generate = false;
          break;
        }
      }
      for (uint32_t i = multiplier; i < 5u; ++i) {
        if (slot.outputInterp[i].image) DestroyGpuImage(slot.outputInterp[i]);
      }
    }
  }

  s.fnResetCmd(slot.cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  s.fnBeginCmd(slot.cmd, &bi);

  // Copy game + ImGui backbuffer to slot.backbuffer
  const VkImageLayout vOld = vImg.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : vImg.layout;
  ImageBarrier(slot.cmd, vImg.image, VK_IMAGE_ASPECT_COLOR_BIT, vOld, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  ImageBarrier(slot.cmd, slot.backbuffer.image, VK_IMAGE_ASPECT_COLOR_BIT,
               slot.backbuffer.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
  VkImageCopy bbCopy{};
  bbCopy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  bbCopy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  bbCopy.extent = {s.chain->extent.width, s.chain->extent.height, 1};
  s.fnCopyImage(slot.cmd, vImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                slot.backbuffer.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bbCopy);
  slot.backbuffer.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  ImageBarrier(slot.cmd, vImg.image, VK_IMAGE_ASPECT_COLOR_BIT,
               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT);
  vImg.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

  bool didGenerate = false;
  if (generate) {
    ImageBarrier(slot.cmd, slot.backbuffer.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    slot.backbuffer.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // Copy snapshot depth + mvecs (already in TRANSFER_DST_OPTIMAL) -> evalSlot in TRANSFER_DST_OPTIMAL
    const VkImageAspectFlags dCopyAspect = slot.depth.copyAspect;
    ImageBarrier(slot.cmd, snap.depth.image, dCopyAspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    ImageBarrier(slot.cmd, slot.depth.image, dCopyAspect, slot.depth.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy dCopy{};
    dCopy.srcSubresource = {dCopyAspect, 0, 0, 1};
    dCopy.dstSubresource = {dCopyAspect, 0, 0, 1};
    dCopy.extent = {snap.depthW, snap.depthH, 1};
    s.fnCopyImage(slot.cmd, snap.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  slot.depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dCopy);
    ImageBarrier(slot.cmd, snap.depth.image, dCopyAspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    ImageBarrier(slot.cmd, slot.depth.image, dCopyAspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    slot.depth.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    ImageBarrier(slot.cmd, snap.mvec.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    ImageBarrier(slot.cmd, slot.mvec.image, VK_IMAGE_ASPECT_COLOR_BIT, slot.mvec.layout,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy mCopy{};
    mCopy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    mCopy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    mCopy.extent = {snap.mvW, snap.mvH, 1};
    s.fnCopyImage(slot.cmd, snap.mvec.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  slot.mvec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &mCopy);
    ImageBarrier(slot.cmd, snap.mvec.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    ImageBarrier(slot.cmd, slot.mvec.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    slot.mvec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    if (haveHud) {
      VkImage hudImg = (VkImage)hudRes.resource;
      ImageBarrier(slot.cmd, hudImg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      ImageBarrier(slot.cmd, slot.hudless.image, VK_IMAGE_ASPECT_COLOR_BIT, slot.hudless.layout,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
      s.fnCopyImage(slot.cmd, hudImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    slot.hudless.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bbCopy);
      ImageBarrier(slot.cmd, slot.hudless.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      slot.hudless.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      ImageBarrier(slot.cmd, hudImg, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
    }

    ImageBarrier(slot.cmd, slot.outputReal.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 slot.outputReal.layout, VK_IMAGE_LAYOUT_GENERAL, 0,
                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    slot.outputReal.layout = VK_IMAGE_LAYOUT_GENERAL;
    for (uint32_t i = 0; i < multiplier; ++i) {
      ImageBarrier(slot.cmd, slot.outputInterp[i].image, VK_IMAGE_ASPECT_COLOR_BIT,
                   slot.outputInterp[i].layout, VK_IMAGE_LAYOUT_GENERAL, 0,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      slot.outputInterp[i].layout = VK_IMAGE_LAYOUT_GENERAL;
    }

    const bool isHdr = (s.chain->format == VK_FORMAT_R16G16B16A16_SFLOAT) ||
                       (s.chain->format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
                        s.chain->colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT);
    bool needReset = !s.wasGenerating || fid == 1;
    didGenerate = true;
    AnrEvalScratch evalScratch{};
    for (uint32_t i = 1; i <= multiplier; ++i) {
      SetAnrEvalParams(s.params, evalScratch, snap, slot.backbuffer, haveHud ? &slot.hudless : nullptr,
                       slot.depth, slot.mvec, slot.outputReal, slot.outputInterp[i - 1],
                       multiplier, i, fid, needReset && i == 1, isHdr);
      uint32_t r = s.fnEvaluate(slot.cmd, s.handle, s.params, nullptr);
      if (r != kNgxSuccess) {
        didGenerate = false;
        Log("ANR: EvaluateFeature[%u/%u] failed -> 0x%x", i, multiplier, r);
        RuntimeErrors::ReportError(RuntimeErrors::Code::ProviderOptions, "ANR EvaluateFeature returned error", int(r));
        if (++s.evalErrorStreak >= 3) s.recreateFeaturePending.store(true, std::memory_order_release);
        break;
      }
      if (i < multiplier) {
        VkMemoryBarrier evalBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        evalBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        evalBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                    VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        s.fnBarrier(slot.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    0, 1, &evalBarrier, 0, nullptr, 0, nullptr);
      }
    }
    if (didGenerate) s.evalErrorStreak = 0;
    s.wasGenerating = didGenerate;

    if (didGenerate) {
      RuntimeErrors::ClearError(RuntimeErrors::Code::ProviderOptions);
      ImageBarrier(slot.cmd, slot.outputReal.image, VK_IMAGE_ASPECT_COLOR_BIT,
                   VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT);
      slot.outputReal.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      for (uint32_t i = 0; i < multiplier; ++i) {
        ImageBarrier(slot.cmd, slot.outputInterp[i].image, VK_IMAGE_ASPECT_COLOR_BIT,
                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                     VK_ACCESS_TRANSFER_READ_BIT);
        slot.outputInterp[i].layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      }
    }
  } else {
    s.wasGenerating = false;
  }

  if (!didGenerate) {
    ImageBarrier(slot.cmd, slot.backbuffer.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 slot.backbuffer.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    slot.backbuffer.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ImageBarrier(slot.cmd, slot.outputReal.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 slot.outputReal.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    s.fnCopyImage(slot.cmd, slot.backbuffer.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  slot.outputReal.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bbCopy);
    ImageBarrier(slot.cmd, slot.outputReal.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    slot.outputReal.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  }

  s.fnEndCmd(slot.cmd);

  std::vector<VkPipelineStageFlags> waitStages(pi->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = pi->waitSemaphoreCount;
  si.pWaitSemaphores = pi->pWaitSemaphores;
  si.pWaitDstStageMask = waitStages.empty() ? nullptr : waitStages.data();
  si.commandBufferCount = 1;
  si.pCommandBuffers = &slot.cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &slot.evalDoneSem;
  {
    xess_bridge::QueueGuard guard(q, true);
    if (s.fnQueueSubmit(q, 1, &si, slot.evalFence) != VK_SUCCESS) {
      if (pi->pResults) pi->pResults[0] = VK_ERROR_DEVICE_LOST;
      return VK_ERROR_DEVICE_LOST;
    }
  }
  slot.epoch = fid;
  vImg.evalSlotIdx = evalIdx;
  vImg.evalEpoch = slot.epoch;

  {
    std::lock_guard<std::mutex> lk(s.presenterMutex);
    slot.presenting = true;
    s.presentQueueJobs.push_back({evalIdx, multiplier, didGenerate, s.smoothedIntervalUs, true});
    s.queuedJobCount.store(uint32_t(s.presentQueueJobs.size()), std::memory_order_release);
  }
  s.presenterCv.notify_one();

  const uint32_t actualShown = s.actualPresentedCount.exchange(0, std::memory_order_relaxed);
  if (didGenerate) {
    s.smoothedMeasuredRatio = s.smoothedMeasuredRatio * 0.85f + float(actualShown) * 0.15f;
  } else {
    s.smoothedMeasuredRatio = 1.0f;
  }
  SetFPSGenerationActive(didGenerate);
  RecordDisplayedFrames(actualShown);
  UpdateMenuStats(maxFrames, 0, didGenerate ? s.smoothedMeasuredRatio : 1.0f);

  const VkResult subRes = s.chain->suboptimal.load(std::memory_order_acquire) ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
  if (pi->pResults) pi->pResults[0] = subRes;
  return subRes;
}

void RequestAnrRestart() {
  auto& s = S();
  if (!s.chain || s.failed) return;
  s.recreateFeaturePending.store(true, std::memory_order_release);
  Log("ANR FG restart requested; rebuilding feature on next present");
}

bool AnrRestartPending() {
  return S().recreateFeaturePending.load(std::memory_order_acquire);
}

} // namespace fgvk
