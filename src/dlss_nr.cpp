#include "dlss_nr.h"
#include "dlss_nr_finished_tracker.h"
#include "dlss_nr_performance.h"
#include "dlss_nr_spv.h"
#include "config.h"
#include "log.h"
#include "menu.h"
#include "runtime_errors.h"
#include "version_query.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fgvk {
namespace {

constexpr uint32_t kNgxSuccess = 0x1u;
constexpr uint32_t kNgxFailNotFound = 0xBAD00007u;
constexpr uint32_t kNgxVersionApi = 0x0000015u;
constexpr uint32_t kNgxFeatureDlssNr = 18u;
constexpr uint32_t kRingSize = 8u;

constexpr int kNgxFlagDepthInverted = 1 << 3;

struct NgxHandle { unsigned id; };

struct NrImageViewInfoVK {
  VkImageView ImageView;
  VkImage Image;
  VkImageSubresourceRange SubresourceRange;
  VkFormat Format;
  unsigned int Width;
  unsigned int Height;
};

struct NrResourceVK {
  union {
    NrImageViewInfoVK ImageViewInfo;
    struct {
      VkBuffer Buffer;
      unsigned int SizeInBytes;
    } BufferInfo;
  } Resource;
  int Type; // 0 = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW
  bool ReadWrite;
};

struct NrParam {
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
  std::vector<std::pair<std::string, Entry>> values;
};

template <class T>
void StoreParam(NrParam* p, const char* name, NrParam::Kind kind, T v) {
  if (!p || !name) return;
  std::lock_guard<std::mutex> lock(p->mutex);
  NrParam::Entry* target = nullptr;
  for (auto& kv : p->values) {
    if (kv.first == name) { target = &kv.second; break; }
  }
  if (!target) {
    p->values.emplace_back(name, NrParam::Entry{});
    target = &p->values.back().second;
  }
  target->kind = kind;
  if constexpr (std::is_same_v<T, void*>) target->u.ptr = v;
  else if constexpr (std::is_same_v<T, int>) target->u.i = v;
  else if constexpr (std::is_same_v<T, unsigned>) target->u.ui = v;
  else if constexpr (std::is_same_v<T, double>) target->u.d = v;
  else if constexpr (std::is_same_v<T, float>) target->u.f = v;
  else if constexpr (std::is_same_v<T, unsigned long long>) target->u.ull = v;
}

template <class T>
uint32_t LoadParam(NrParam* p, const char* name, T* out) {
  if (!p || !name || !out) return 0xBAD00001u;
  std::lock_guard<std::mutex> lock(p->mutex);
  for (const auto& kv : p->values) {
    if (kv.first != name) continue;
    const auto& e = kv.second;
    if constexpr (std::is_same_v<T, void*>) {
      if (e.kind == NrParam::Kind::Ptr) { *out = e.u.ptr; return kNgxSuccess; }
    } else if constexpr (std::is_same_v<T, int>) {
      if (e.kind == NrParam::Kind::I) { *out = e.u.i; return kNgxSuccess; }
      if (e.kind == NrParam::Kind::UI) { *out = int(e.u.ui); return kNgxSuccess; }
    } else if constexpr (std::is_same_v<T, unsigned>) {
      if (e.kind == NrParam::Kind::UI) { *out = e.u.ui; return kNgxSuccess; }
      if (e.kind == NrParam::Kind::I) { *out = unsigned(e.u.i); return kNgxSuccess; }
    } else if constexpr (std::is_same_v<T, double>) {
      if (e.kind == NrParam::Kind::D) { *out = e.u.d; return kNgxSuccess; }
      if (e.kind == NrParam::Kind::F) { *out = double(e.u.f); return kNgxSuccess; }
    } else if constexpr (std::is_same_v<T, float>) {
      if (e.kind == NrParam::Kind::F) { *out = e.u.f; return kNgxSuccess; }
      if (e.kind == NrParam::Kind::D) { *out = float(e.u.d); return kNgxSuccess; }
    } else if constexpr (std::is_same_v<T, unsigned long long>) {
      if (e.kind == NrParam::Kind::ULL) { *out = e.u.ull; return kNgxSuccess; }
      if (e.kind == NrParam::Kind::UI) { *out = e.u.ui; return kNgxSuccess; }
    }
    return kNgxFailNotFound;
  }
  return kNgxFailNotFound;
}

void __cdecl P_SetPtr(NrParam* p, const char* n, void* v) { StoreParam(p, n, NrParam::Kind::Ptr, v); }
void __cdecl P_SetI(NrParam* p, const char* n, int v) { StoreParam(p, n, NrParam::Kind::I, v); }
void __cdecl P_SetUI(NrParam* p, const char* n, unsigned v) { StoreParam(p, n, NrParam::Kind::UI, v); }
void __cdecl P_SetD(NrParam* p, const char* n, double v) { StoreParam(p, n, NrParam::Kind::D, v); }
void __cdecl P_SetF(NrParam* p, const char* n, float v) { StoreParam(p, n, NrParam::Kind::F, v); }
void __cdecl P_SetULL(NrParam* p, const char* n, unsigned long long v) { StoreParam(p, n, NrParam::Kind::ULL, v); }
uint32_t __cdecl P_GetPtr(NrParam* p, const char* n, void** v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetI(NrParam* p, const char* n, int* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetUI(NrParam* p, const char* n, unsigned* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetD(NrParam* p, const char* n, double* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetF(NrParam* p, const char* n, float* v) { return LoadParam(p, n, v); }
uint32_t __cdecl P_GetULL(NrParam* p, const char* n, unsigned long long* v) { return LoadParam(p, n, v); }
void __cdecl P_Reset(NrParam* p) {
  if (!p) return;
  std::lock_guard<std::mutex> lock(p->mutex);
  p->values.clear();
}

void* g_nrParamTable[17] = {
  (void*)&P_SetPtr, (void*)&P_SetPtr, (void*)&P_SetPtr,
  (void*)&P_SetI, (void*)&P_SetUI, (void*)&P_SetD, (void*)&P_SetF, (void*)&P_SetULL,
  (void*)&P_GetPtr, (void*)&P_GetPtr, (void*)&P_GetPtr,
  (void*)&P_GetI, (void*)&P_GetUI, (void*)&P_GetD, (void*)&P_GetF, (void*)&P_GetULL,
  (void*)&P_Reset
};

NrParam* NewNrParam() {
  auto* p = new NrParam();
  p->vtable = g_nrParamTable;
  return p;
}

using PFN_BridgeLoad = int(__cdecl*)(const wchar_t*);
using PFN_BridgeInit = uint32_t(__cdecl*)(uint64_t, const wchar_t*, void*, void*, void*, void*, void*, uint32_t, const void*);
using PFN_BridgePopulate = uint32_t(__cdecl*)(void*);
using PFN_BridgeCreate = uint32_t(__cdecl*)(void*, void*, uint32_t, void*, void**);
using PFN_BridgeEvaluate = uint32_t(__cdecl*)(void*, const void*, const void*, void*);
using PFN_BridgeRelease = uint32_t(__cdecl*)(void*);
using PFN_BridgeShutdown = uint32_t(__cdecl*)(void*);
using PFN_BridgeUnload = void(__cdecl*)();

struct BackupPush {
  uint32_t width;
  uint32_t height;
  uint32_t modeFlags;
  uint32_t srcOffX;
  uint32_t srcOffY;
};

struct EncodeNetPush {
  uint32_t width;
  uint32_t height;
  float exposureBias;
  uint32_t modeFlags;
};

struct ComposePush {
  uint32_t width;
  uint32_t height;
  float exposureBias;
  float transferStrength;
  float colourStrength;
  float maxRatio;
  uint32_t modeFlags;
  float overdrive;
  float lookBrightness;
  float lookContrast;
  float lookSaturation;
};

struct GpuTex {
  VkImage image{};
  VkDeviceMemory memory{};
  VkImageView view{};
  VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
};

struct DlssNrContext {
  std::mutex lock;
  bool devicePlanned{};
  bool memoryBudgetSupported{};
  PFN_vkGetPhysicalDeviceMemoryProperties2 fnGetMemoryBudget{};
  DlssNrPerformance performance;
  unsigned disabledFrames{};
  bool deviceReady{};
  bool bridgeAttempted{};
  bool dllMissing{};
  bool bridgeMissing{};
  bool ngxInitialized{};
  bool failed{};
  bool loggedFirstActive{};
  bool loggedEvalError{};
  bool wasBypassed{};

  VkInstance instance{};
  VkPhysicalDevice physical{};
  VkDevice device{};
  PFN_vkGetInstanceProcAddr gipa{};
  PFN_vkGetDeviceProcAddr gdpa{};
  VkPhysicalDeviceMemoryProperties memProps{};
  uint64_t deviceLocalVramMB{0};

  // Device planning lifetime storage
  std::vector<const char*> plannedExts;
  VkPhysicalDeviceBufferDeviceAddressFeatures plannedBda{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
  VkPhysicalDeviceVulkan12Features plannedVk12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};

  // Resolved Vulkan device functions
  PFN_vkCreateImage fnCreateImage{};
  PFN_vkDestroyImage fnDestroyImage{};
  PFN_vkGetImageMemoryRequirements fnGetImageMemReq{};
  PFN_vkAllocateMemory fnAllocateMemory{};
  PFN_vkFreeMemory fnFreeMemory{};
  PFN_vkBindImageMemory fnBindImageMemory{};
  PFN_vkCreateImageView fnCreateImageView{};
  PFN_vkDestroyImageView fnDestroyImageView{};
  PFN_vkCreateBuffer fnCreateBuffer{};
  PFN_vkDestroyBuffer fnDestroyBuffer{};
  PFN_vkGetBufferMemoryRequirements fnGetBufferMemReq{};
  PFN_vkBindBufferMemory fnBindBufferMemory{};
  PFN_vkCreateSampler fnCreateSampler{};
  PFN_vkDestroySampler fnDestroySampler{};
  PFN_vkCreateDescriptorSetLayout fnCreateSetLayout{};
  PFN_vkDestroyDescriptorSetLayout fnDestroySetLayout{};
  PFN_vkCreatePipelineLayout fnCreatePipeLayout{};
  PFN_vkDestroyPipelineLayout fnDestroyPipeLayout{};
  PFN_vkCreateDescriptorPool fnCreatePool{};
  PFN_vkDestroyDescriptorPool fnDestroyPool{};
  PFN_vkAllocateDescriptorSets fnAllocSets{};
  PFN_vkUpdateDescriptorSets fnUpdateSets{};
  PFN_vkCreateShaderModule fnCreateShader{};
  PFN_vkDestroyShaderModule fnDestroyShader{};
  PFN_vkCreateComputePipelines fnCreatePipes{};
  PFN_vkDestroyPipeline fnDestroyPipe{};
  PFN_vkCmdBindPipeline fnBindPipe{};
  PFN_vkCmdBindDescriptorSets fnBindSets{};
  PFN_vkCmdPushConstants fnPushConstants{};
  PFN_vkCmdDispatch fnDispatch{};
  PFN_vkCmdPipelineBarrier fnBarrier{};
  PFN_vkCmdFillBuffer fnFillBuffer{};
  PFN_vkCmdCopyBuffer fnCopyBuffer{};
  PFN_vkCmdCopyImage fnCopyImage{};
  PFN_vkCmdBlitImage fnBlitImage{};
  PFN_vkDeviceWaitIdle fnDeviceWaitIdle{};

  // Bridge + DLSS-NR runtime
  HMODULE bridgeMod{};
  PFN_BridgeLoad fnLoad{};
  PFN_BridgeInit fnInit{};
  PFN_BridgePopulate fnPopulate{};
  PFN_BridgeCreate fnCreate{};
  PFN_BridgeEvaluate fnEvaluate{};
  PFN_BridgeRelease fnRelease{};
  PFN_BridgeShutdown fnShutdown{};
  PFN_BridgeUnload fnUnload{};
  std::wstring dllPath;
  std::wstring dllDir;
  char dllVersion[40]{};

  NrParam* params{};
  NrParam* evalParams{};
  void* activeHandle{};
  DlssNrSettings activeSettings{};
  DlssNrSettings pendingSettings{};
  DlssNrSettings lastEvalSettings{};
  uint32_t featW{}, featH{}, netW{}, netH{};
  bool nativeScalingActive{false};
  bool nativeScalingProbedFailed{false};
  uint32_t pendingNetW{}, pendingNetH{};
  uint64_t pendingChangeTick{};
  bool hasPendingRebuild{};
  bool hasLastEvalSettings{};
  bool needReset{true};

  // Compute pipelines & shared GPU objects
  bool pipelinesReady{};
  VkSampler nearestSampler{};
  VkSampler linearSampler{};
  VkDescriptorSetLayout backupSetLayout{};
  VkDescriptorSetLayout encodeNetSetLayout{};
  VkDescriptorSetLayout composeSetLayout{};
  VkPipelineLayout backupPipeLayout{};
  VkPipelineLayout encodeNetPipeLayout{};
  VkPipelineLayout composePipeLayout{};
  VkDescriptorPool descPool{};
  std::array<VkDescriptorSet, kRingSize> backupSets{};
  std::array<VkDescriptorSet, kRingSize> encodeNetSets{};
  std::array<VkDescriptorSet, kRingSize> composeSets{};
  uint32_t ringCursor{};

  VkPipeline backupPipe{};
  VkPipeline encodeNetPipe{};
  VkPipeline composePipe16f{};
  VkPipeline composePipe11f{};
  VkPipeline composePipe8u{};

  VkBuffer meterBuf{};
  VkDeviceMemory meterMem{};
  bool meterCleared{};

  uint32_t targetW{}, targetH{}, targetNetW{}, targetNetH{};
  GpuTex origBackup;
  GpuTex nrInput;
  GpuTex nrOutput;
  uint32_t midW{}, midH{};
  GpuTex nrMid;

  uint32_t preW{}, preH{};
  GpuTex preColorOut;
  uint32_t finW{}, finH{};
  GpuTex finishedStage;
  GpuTex finishedDepth{};
  VkFormat finDepthFmt{VK_FORMAT_UNDEFINED};
  uint32_t finDepthW{}, finDepthH{};
  GpuTex finishedMvec{};
  VkFormat finMvecFmt{VK_FORMAT_UNDEFINED};
  uint32_t finMvecW{}, finMvecH{};

  DlssNrFrame finishedFrame{};
  DlssNrFinishedTracker finishedTracker;
  uint64_t finishedEvalSerial{0};
  ULONGLONG finishedEvalTick{0};
  bool loggedFinishedSnap{false};

  DlssNrStatus status{};
};

DlssNrContext& Ctx() {
  static DlssNrContext ctx;
  return ctx;
}

double NrClockMs() {
  static const double scale = [] {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    return 1000.0 / double(frequency.QuadPart);
  }();
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return double(now.QuadPart) * scale;
}

void LogNrMemoryBudget(const DlssNrContext& c, const char* reason) {
  if (!c.fnGetMemoryBudget) return;
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
  props.pNext = &budget;
  c.fnGetMemoryBudget(c.physical, &props);
  for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
    if ((props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && budget.heapBudget[i]) {
      Log("DLSS-NR VRAM: reason=%s heap=%u usageMiB=%llu budgetMiB=%llu", reason, i,
          (unsigned long long)(budget.heapUsage[i] >> 20), (unsigned long long)(budget.heapBudget[i] >> 20));
    }
  }
}

bool IsOptiScalerLoadedInProcess() {
  return GetModuleHandleW(L"opti.dll") != nullptr || GetModuleHandleW(L"OptiScaler.dll") != nullptr;
}

void CopyStatusText(DlssNrStatus& st, const char* text) {
  snprintf(st.statusText, sizeof(st.statusText), "%s", text ? text : "");
}

std::wstring GetBaseFolder() {
  HMODULE self{};
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&GetBaseFolder), &self);
  wchar_t path[MAX_PATH]{};
  if (GetModuleFileNameW(self, path, MAX_PATH)) {
    if (wchar_t* slash = wcsrchr(path, L'\\')) {
      *(slash + 1) = 0;
      return std::wstring(path);
    }
  }
  if (GetModuleFileNameW(nullptr, path, MAX_PATH)) {
    if (wchar_t* slash = wcsrchr(path, L'\\')) {
      *(slash + 1) = 0;
      return std::wstring(path);
    }
  }
  return L"";
}

bool FileExists(const std::wstring& p) {
  DWORD attr = GetFileAttributesW(p.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

void ReadDllVersionString(const std::wstring& path, char* out, size_t n) {
  if (!out || !n) return;
  out[0] = 0;
  VS_FIXEDFILEINFO fi{};
  if (QueryFileVersionW(path.c_str(), fi)) {
    snprintf(out, n, "%u.%u.%u.%u",
             HIWORD(fi.dwFileVersionMS), LOWORD(fi.dwFileVersionMS),
             HIWORD(fi.dwFileVersionLS), LOWORD(fi.dwFileVersionLS));
  }
}

uint32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties& props, uint32_t typeBits, VkMemoryPropertyFlags wanted) {
  for (uint32_t i = 0; i < props.memoryTypeCount && i < 32u; ++i) {
    if ((typeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
  }
  for (uint32_t i = 0; i < props.memoryTypeCount && i < 32u; ++i) {
    if (typeBits & (1u << i)) return i;
  }
  return UINT32_MAX;
}

void DestroyGpuTex(DlssNrContext& c, GpuTex& t) {
  if (c.device) {
    if (t.view && c.fnDestroyImageView) c.fnDestroyImageView(c.device, t.view, nullptr);
    if (t.image && c.fnDestroyImage) c.fnDestroyImage(c.device, t.image, nullptr);
    if (t.memory && c.fnFreeMemory) c.fnFreeMemory(c.device, t.memory, nullptr);
  }
  t = {};
}

bool CreateGpuTex(DlssNrContext& c, uint32_t w, uint32_t h, GpuTex& out) {
  DestroyGpuTex(c, out);
  if (!c.fnCreateImage || !c.fnGetImageMemReq || !c.fnAllocateMemory || !c.fnBindImageMemory || !c.fnCreateImageView) {
    return false;
  }
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  ici.extent = {w, h, 1u};
  ici.mipLevels = 1u;
  ici.arrayLayers = 1u;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (c.fnCreateImage(c.device, &ici, nullptr, &out.image) != VK_SUCCESS) return false;

  VkMemoryRequirements req{};
  c.fnGetImageMemReq(c.device, out.image, &req);
  const uint32_t memIdx = FindMemoryType(c.memProps, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (memIdx == UINT32_MAX) { DestroyGpuTex(c, out); return false; }

  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = memIdx;
  if (c.fnAllocateMemory(c.device, &mai, nullptr, &out.memory) != VK_SUCCESS ||
      c.fnBindImageMemory(c.device, out.image, out.memory, 0) != VK_SUCCESS) {
    DestroyGpuTex(c, out);
    return false;
  }

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = out.image;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  if (c.fnCreateImageView(c.device, &vi, nullptr, &out.view) != VK_SUCCESS) {
    DestroyGpuTex(c, out);
    return false;
  }
  out.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  return true;
}

void ImageBarrierAspect(DlssNrContext& c, VkCommandBuffer cmd, VkImage img,
                        VkImageAspectFlags aspect,
                        VkImageLayout oldL, VkImageLayout newL,
                        VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                        VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
  if (!c.fnBarrier || !img) return;
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = srcAccess;
  b.dstAccessMask = dstAccess;
  b.oldLayout = oldL;
  b.newLayout = newL;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {aspect, 0u, 1u, 0u, 1u};
  c.fnBarrier(cmd, srcStage, dstStage, 0u, 0u, nullptr, 0u, nullptr, 1u, &b);
}

void ImageBarrier(DlssNrContext& c, VkCommandBuffer cmd, VkImage img,
                  VkImageLayout oldL, VkImageLayout newL,
                  VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                  VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
  ImageBarrierAspect(c, cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, oldL, newL, srcAccess, dstAccess, srcStage, dstStage);
}

bool HasStencilAspect(VkFormat fmt) {
  return fmt == VK_FORMAT_D16_UNORM_S8_UINT ||
         fmt == VK_FORMAT_D24_UNORM_S8_UINT ||
         fmt == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

bool EnsureSnapshotTex(DlssNrContext& c, GpuTex& tex, VkFormat& curFmt, uint32_t& curW, uint32_t& curH,
                       VkFormat fmt, uint32_t w, uint32_t h, VkImageAspectFlags viewAspect) {
  if (curFmt == fmt && curW == w && curH == h && tex.image && tex.view) return true;
  if (tex.image || tex.view || tex.memory) {
    if (c.device && c.fnDeviceWaitIdle) c.fnDeviceWaitIdle(c.device);
    DestroyGpuTex(c, tex);
    curFmt = VK_FORMAT_UNDEFINED;
    curW = curH = 0;
  }
  if (!c.fnCreateImage || !c.fnGetImageMemReq || !c.fnAllocateMemory || !c.fnBindImageMemory || !c.fnCreateImageView) {
    return false;
  }
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType = VK_IMAGE_TYPE_2D;
  ici.format = fmt;
  ici.extent = {w, h, 1u};
  ici.mipLevels = 1u;
  ici.arrayLayers = 1u;
  ici.samples = VK_SAMPLE_COUNT_1_BIT;
  ici.tiling = VK_IMAGE_TILING_OPTIMAL;
  ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (c.fnCreateImage(c.device, &ici, nullptr, &tex.image) != VK_SUCCESS) return false;

  VkMemoryRequirements req{};
  c.fnGetImageMemReq(c.device, tex.image, &req);
  const uint32_t memIdx = FindMemoryType(c.memProps, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (memIdx == UINT32_MAX) { DestroyGpuTex(c, tex); return false; }

  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = memIdx;
  if (c.fnAllocateMemory(c.device, &mai, nullptr, &tex.memory) != VK_SUCCESS ||
      c.fnBindImageMemory(c.device, tex.image, tex.memory, 0) != VK_SUCCESS) {
    DestroyGpuTex(c, tex);
    return false;
  }

  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = tex.image;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {viewAspect, 0u, 1u, 0u, 1u};
  if (c.fnCreateImageView(c.device, &vi, nullptr, &tex.view) != VK_SUCCESS) {
    DestroyGpuTex(c, tex);
    return false;
  }
  tex.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  curFmt = fmt;
  curW = w;
  curH = h;
  return true;
}

void ImageBarrier2(DlssNrContext& c, VkCommandBuffer cmd,
                   VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                   VkImage img0, VkImageLayout old0, VkImageLayout new0, VkAccessFlags srcAcc0, VkAccessFlags dstAcc0,
                   VkImage img1, VkImageLayout old1, VkImageLayout new1, VkAccessFlags srcAcc1, VkAccessFlags dstAcc1) {
  if (!c.fnBarrier || !img0 || !img1) return;
  VkImageMemoryBarrier b[2]{};
  b[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  b[0].srcAccessMask = srcAcc0;
  b[0].dstAccessMask = dstAcc0;
  b[0].oldLayout = old0;
  b[0].newLayout = new0;
  b[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b[0].image = img0;
  b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  b[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  b[1].srcAccessMask = srcAcc1;
  b[1].dstAccessMask = dstAcc1;
  b[1].oldLayout = old1;
  b[1].newLayout = new1;
  b[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b[1].image = img1;
  b[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
  c.fnBarrier(cmd, srcStage, dstStage, 0u, 0u, nullptr, 0u, nullptr, 2u, b);
}

void ClearDescriptorCache(DlssNrContext&) {}

void DestroyPipelinesAndBuffer(DlssNrContext& c) {
  if (c.device) {
    auto killPipe = [&](VkPipeline& p) {
      if (p && c.fnDestroyPipe) c.fnDestroyPipe(c.device, p, nullptr);
      p = {};
    };
    killPipe(c.backupPipe);
    killPipe(c.encodeNetPipe);
    killPipe(c.composePipe16f);
    killPipe(c.composePipe11f);
    killPipe(c.composePipe8u);
    if (c.descPool && c.fnDestroyPool) { c.fnDestroyPool(c.device, c.descPool, nullptr); c.descPool = {}; }
    c.backupSets.fill({});
    c.encodeNetSets.fill({});
    c.composeSets.fill({});
    ClearDescriptorCache(c);
    if (c.backupPipeLayout && c.fnDestroyPipeLayout) { c.fnDestroyPipeLayout(c.device, c.backupPipeLayout, nullptr); c.backupPipeLayout = {}; }
    if (c.encodeNetPipeLayout && c.fnDestroyPipeLayout) { c.fnDestroyPipeLayout(c.device, c.encodeNetPipeLayout, nullptr); c.encodeNetPipeLayout = {}; }
    if (c.composePipeLayout && c.fnDestroyPipeLayout) { c.fnDestroyPipeLayout(c.device, c.composePipeLayout, nullptr); c.composePipeLayout = {}; }
    if (c.backupSetLayout && c.fnDestroySetLayout) { c.fnDestroySetLayout(c.device, c.backupSetLayout, nullptr); c.backupSetLayout = {}; }
    if (c.encodeNetSetLayout && c.fnDestroySetLayout) { c.fnDestroySetLayout(c.device, c.encodeNetSetLayout, nullptr); c.encodeNetSetLayout = {}; }
    if (c.composeSetLayout && c.fnDestroySetLayout) { c.fnDestroySetLayout(c.device, c.composeSetLayout, nullptr); c.composeSetLayout = {}; }
    if (c.linearSampler && c.fnDestroySampler) { c.fnDestroySampler(c.device, c.linearSampler, nullptr); c.linearSampler = {}; }
    if (c.nearestSampler && c.fnDestroySampler) { c.fnDestroySampler(c.device, c.nearestSampler, nullptr); c.nearestSampler = {}; }
    if (c.meterBuf && c.fnDestroyBuffer) { c.fnDestroyBuffer(c.device, c.meterBuf, nullptr); c.meterBuf = {}; }
    if (c.meterMem && c.fnFreeMemory) { c.fnFreeMemory(c.device, c.meterMem, nullptr); c.meterMem = {}; }
  }
  c.meterCleared = false;
  c.pipelinesReady = false;
}

bool EnsurePipelines(DlssNrContext& c) {
  if (c.pipelinesReady) return true;
  if (!c.device || !c.fnCreateSampler || !c.fnCreateSetLayout || !c.fnCreatePipeLayout ||
      !c.fnCreatePool || !c.fnAllocSets || !c.fnCreateShader || !c.fnDestroyShader ||
      !c.fnCreatePipes || !c.fnCreateBuffer || !c.fnGetBufferMemReq ||
      !c.fnAllocateMemory || !c.fnBindBufferMemory) {
    return false;
  }

  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.magFilter = VK_FILTER_NEAREST;
  si.minFilter = VK_FILTER_NEAREST;
  si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (c.fnCreateSampler(c.device, &si, nullptr, &c.nearestSampler) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }
  si.magFilter = VK_FILTER_LINEAR;
  si.minFilter = VK_FILTER_LINEAR;
  if (c.fnCreateSampler(c.device, &si, nullptr, &c.linearSampler) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bci.size = 16u;
  bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (c.fnCreateBuffer(c.device, &bci, nullptr, &c.meterBuf) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }
  VkMemoryRequirements breq{};
  c.fnGetBufferMemReq(c.device, c.meterBuf, &breq);
  const uint32_t bmemIdx = FindMemoryType(c.memProps, breq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (bmemIdx == UINT32_MAX) { DestroyPipelinesAndBuffer(c); return false; }
  VkMemoryAllocateInfo bmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  bmai.allocationSize = breq.size;
  bmai.memoryTypeIndex = bmemIdx;
  if (c.fnAllocateMemory(c.device, &bmai, nullptr, &c.meterMem) != VK_SUCCESS ||
      c.fnBindBufferMemory(c.device, c.meterBuf, c.meterMem, 0) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }
  c.meterCleared = false;

  // Backup & EncodeNet set layouts: 0=sampled, 1=storage, 2=ssbo
  VkDescriptorSetLayoutBinding bkB[3]{};
  bkB[0] = {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bkB[1] = {1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  bkB[2] = {2u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo bkSli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  bkSli.bindingCount = 3u;
  bkSli.pBindings = bkB;
  if (c.fnCreateSetLayout(c.device, &bkSli, nullptr, &c.backupSetLayout) != VK_SUCCESS ||
      c.fnCreateSetLayout(c.device, &bkSli, nullptr, &c.encodeNetSetLayout) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  // Compose set layout: 0,1,2=sampled, 3=storage, 4=ssbo
  VkDescriptorSetLayoutBinding cmpB[5]{};
  cmpB[0] = {0u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  cmpB[1] = {1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  cmpB[2] = {2u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  cmpB[3] = {3u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  cmpB[4] = {4u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo cmpSli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  cmpSli.bindingCount = 5u;
  cmpSli.pBindings = cmpB;
  if (c.fnCreateSetLayout(c.device, &cmpSli, nullptr, &c.composeSetLayout) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  VkPushConstantRange bkRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u, uint32_t(sizeof(BackupPush))};
  VkPipelineLayoutCreateInfo bkPli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  bkPli.setLayoutCount = 1u;
  bkPli.pSetLayouts = &c.backupSetLayout;
  bkPli.pushConstantRangeCount = 1u;
  bkPli.pPushConstantRanges = &bkRange;
  if (c.fnCreatePipeLayout(c.device, &bkPli, nullptr, &c.backupPipeLayout) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  VkPushConstantRange encRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u, uint32_t(sizeof(EncodeNetPush))};
  VkPipelineLayoutCreateInfo encPli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  encPli.setLayoutCount = 1u;
  encPli.pSetLayouts = &c.encodeNetSetLayout;
  encPli.pushConstantRangeCount = 1u;
  encPli.pPushConstantRanges = &encRange;
  if (c.fnCreatePipeLayout(c.device, &encPli, nullptr, &c.encodeNetPipeLayout) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  VkPushConstantRange cmpRange{VK_SHADER_STAGE_COMPUTE_BIT, 0u, uint32_t(sizeof(ComposePush))};
  VkPipelineLayoutCreateInfo cmpPli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  cmpPli.setLayoutCount = 1u;
  cmpPli.pSetLayouts = &c.composeSetLayout;
  cmpPli.pushConstantRangeCount = 1u;
  cmpPli.pPushConstantRanges = &cmpRange;
  if (c.fnCreatePipeLayout(c.device, &cmpPli, nullptr, &c.composePipeLayout) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  VkDescriptorPoolSize poolSizes[3] = {
    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 5u * kRingSize},
    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3u * kRingSize},
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3u * kRingSize},
  };
  VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.maxSets = 3u * kRingSize;
  dpi.poolSizeCount = 3u;
  dpi.pPoolSizes = poolSizes;
  if (c.fnCreatePool(c.device, &dpi, nullptr, &c.descPool) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  std::array<VkDescriptorSetLayout, kRingSize> bkLayouts{};
  std::array<VkDescriptorSetLayout, kRingSize> encLayouts{};
  std::array<VkDescriptorSetLayout, kRingSize> cmpLayouts{};
  bkLayouts.fill(c.backupSetLayout);
  encLayouts.fill(c.encodeNetSetLayout);
  cmpLayouts.fill(c.composeSetLayout);

  VkDescriptorSetAllocateInfo bkDai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  bkDai.descriptorPool = c.descPool;
  bkDai.descriptorSetCount = kRingSize;
  bkDai.pSetLayouts = bkLayouts.data();
  if (c.fnAllocSets(c.device, &bkDai, c.backupSets.data()) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  VkDescriptorSetAllocateInfo encDai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  encDai.descriptorPool = c.descPool;
  encDai.descriptorSetCount = kRingSize;
  encDai.pSetLayouts = encLayouts.data();
  if (c.fnAllocSets(c.device, &encDai, c.encodeNetSets.data()) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  VkDescriptorSetAllocateInfo cmpDai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  cmpDai.descriptorPool = c.descPool;
  cmpDai.descriptorSetCount = kRingSize;
  cmpDai.pSetLayouts = cmpLayouts.data();
  if (c.fnAllocSets(c.device, &cmpDai, c.composeSets.data()) != VK_SUCCESS) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  auto buildPipe = [&](const uint32_t* code, size_t size, VkPipelineLayout layout, VkPipeline& out) -> bool {
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = size;
    smi.pCode = code;
    VkShaderModule sm{};
    if (c.fnCreateShader(c.device, &smi, nullptr, &sm) != VK_SUCCESS) return false;
    VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    st.module = sm;
    st.pName = "main";
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage = st;
    pci.layout = layout;
    VkResult r = c.fnCreatePipes(c.device, VK_NULL_HANDLE, 1u, &pci, nullptr, &out);
    c.fnDestroyShader(c.device, sm, nullptr);
    return r == VK_SUCCESS;
  };

  if (!buildPipe(DlssNrBackupSpirv, DlssNrBackupSpirvSize, c.backupPipeLayout, c.backupPipe) ||
      !buildPipe(DlssNrEncodeNetSpirv, DlssNrEncodeNetSpirvSize, c.encodeNetPipeLayout, c.encodeNetPipe) ||
      !buildPipe(DlssNrComposeRgba16fSpirv, DlssNrComposeRgba16fSpirvSize, c.composePipeLayout, c.composePipe16f) ||
      !buildPipe(DlssNrComposeR11fG11fB10fSpirv, DlssNrComposeR11fG11fB10fSpirvSize, c.composePipeLayout, c.composePipe11f) ||
      !buildPipe(DlssNrComposeRgba8Spirv, DlssNrComposeRgba8SpirvSize, c.composePipeLayout, c.composePipe8u)) {
    DestroyPipelinesAndBuffer(c);
    return false;
  }

  c.pipelinesReady = true;
  return true;
}

VkPipeline ComposePipeForFormat(const DlssNrContext& c, VkFormat fmt) {
  switch (fmt) {
    case VK_FORMAT_R16G16B16A16_SFLOAT: return c.composePipe16f;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return c.composePipe11f;
    case VK_FORMAT_R8G8B8A8_UNORM: return c.composePipe8u;
    default: return VK_NULL_HANDLE;
  }
}

void ReleaseNrFeature(DlssNrContext& c) {
  if (!c.activeHandle) return;
  const uint32_t result = c.fnRelease(c.activeHandle);
  if (result != kNgxSuccess) Log("DLSS-NR ReleaseFeature failed: 0x%x", result);
  c.activeHandle = nullptr;
  c.featW = c.featH = c.netW = c.netH = 0;
  c.nativeScalingActive = false;
}

void ReleaseBeforeRecreate(DlssNrContext& c, bool releaseFeature, bool releaseMainTargets, int activePlacement) {
  const bool needFeature = releaseFeature && (c.activeHandle != nullptr);
  const bool needTargets = releaseMainTargets && (c.origBackup.image || c.nrInput.image || c.nrOutput.image);
  const bool needPre = (activePlacement != int(DlssNrPlacement::PreDlss)) && c.preColorOut.image;
  const bool needFin = (activePlacement != int(DlssNrPlacement::FinishedPicture)) &&
                         (c.finishedStage.image || c.finishedDepth.image || c.finishedMvec.image);
  if (!needFeature && !needTargets && !needPre && !needFin) return;

  const double waitStart = NrClockMs();
  if (c.device && c.fnDeviceWaitIdle) c.fnDeviceWaitIdle(c.device);
  const double waitMs = NrClockMs() - waitStart;
  // Reuse the initialized NGX device context while changing the model or its resolution.
  if (needFeature) ReleaseNrFeature(c);
  if (needTargets) {
    DestroyGpuTex(c, c.origBackup);
    DestroyGpuTex(c, c.nrInput);
    DestroyGpuTex(c, c.nrOutput);
    DestroyGpuTex(c, c.nrMid);
    c.targetW = c.targetH = c.targetNetW = c.targetNetH = 0;
    c.midW = c.midH = 0;
    ClearDescriptorCache(c);
  }
  if (needPre) {
    DestroyGpuTex(c, c.preColorOut);
    c.preW = c.preH = 0;
    ClearDescriptorCache(c);
  }
  if (needFin) {
    DestroyGpuTex(c, c.finishedStage);
    DestroyGpuTex(c, c.finishedDepth);
    DestroyGpuTex(c, c.finishedMvec);
    c.finW = c.finH = 0;
    c.finDepthFmt = VK_FORMAT_UNDEFINED;
    c.finDepthW = c.finDepthH = 0;
    c.finMvecFmt = VK_FORMAT_UNDEFINED;
    c.finMvecW = c.finMvecH = 0;
    ClearDescriptorCache(c);
  }
  c.hasPendingRebuild = false;
  c.hasLastEvalSettings = false;
  c.meterCleared = false;
  c.needReset = true;
  Log("DLSS-NR released for rebuild: idleMs=%.2f feature=%d targets=%d", waitMs, needFeature, needTargets);
}

bool EnsureTargets(DlssNrContext& c, uint32_t w, uint32_t h, uint32_t nw, uint32_t nh) {
  if (c.targetW == w && c.targetH == h && c.targetNetW == nw && c.targetNetH == nh &&
      c.origBackup.image && c.nrInput.image && c.nrOutput.image) {
    return true;
  }
  if (c.origBackup.image || c.nrInput.image || c.nrOutput.image) {
    if (c.device && c.fnDeviceWaitIdle) c.fnDeviceWaitIdle(c.device);
    DestroyGpuTex(c, c.origBackup);
    DestroyGpuTex(c, c.nrInput);
    DestroyGpuTex(c, c.nrOutput);
    DestroyGpuTex(c, c.nrMid);
    c.targetW = c.targetH = c.targetNetW = c.targetNetH = 0;
    c.midW = c.midH = 0;
    ClearDescriptorCache(c);
  }
  if (!CreateGpuTex(c, w, h, c.origBackup) ||
      !CreateGpuTex(c, nw, nh, c.nrInput) ||
      !CreateGpuTex(c, nw, nh, c.nrOutput)) {
    DestroyGpuTex(c, c.origBackup);
    DestroyGpuTex(c, c.nrInput);
    DestroyGpuTex(c, c.nrOutput);
    c.targetW = c.targetH = c.targetNetW = c.targetNetH = 0;
    return false;
  }
  ClearDescriptorCache(c);
  c.targetW = w;
  c.targetH = h;
  c.targetNetW = nw;
  c.targetNetH = nh;
  c.needReset = true;
  return true;
}

bool EnsureAuxTex(DlssNrContext& c, GpuTex& tex, uint32_t& curW, uint32_t& curH, uint32_t w, uint32_t h) {
  if (curW == w && curH == h && tex.image && tex.view) return true;
  if (tex.image) {
    if (c.device && c.fnDeviceWaitIdle) c.fnDeviceWaitIdle(c.device);
    DestroyGpuTex(c, tex);
    curW = curH = 0;
    ClearDescriptorCache(c);
  }
  if (!CreateGpuTex(c, w, h, tex)) {
    DestroyGpuTex(c, tex);
    curW = curH = 0;
    return false;
  }
  ClearDescriptorCache(c);
  curW = w;
  curH = h;
  return true;
}

bool HasNrResources(const DlssNrContext& c) {
  return c.activeHandle || c.origBackup.image || c.nrInput.image || c.nrOutput.image ||
         c.nrMid.image || c.preColorOut.image || c.finishedStage.image ||
         c.finishedDepth.image || c.finishedMvec.image;
}

void RetireActiveResources(DlssNrContext& c, const char* reason) {
  const double waitStart = NrClockMs();
  if (c.device && c.fnDeviceWaitIdle) c.fnDeviceWaitIdle(c.device);
  const double waitMs = NrClockMs() - waitStart;
  ReleaseNrFeature(c);
  DestroyGpuTex(c, c.origBackup);
  DestroyGpuTex(c, c.nrInput);
  DestroyGpuTex(c, c.nrOutput);
  DestroyGpuTex(c, c.nrMid);
  DestroyGpuTex(c, c.preColorOut);
  DestroyGpuTex(c, c.finishedStage);
  DestroyGpuTex(c, c.finishedDepth);
  DestroyGpuTex(c, c.finishedMvec);
  c.targetW = c.targetH = c.targetNetW = c.targetNetH = 0;
  c.midW = c.midH = 0;
  c.preW = c.preH = 0;
  c.finW = c.finH = 0;
  c.finDepthFmt = VK_FORMAT_UNDEFINED;
  c.finDepthW = c.finDepthH = 0;
  c.finMvecFmt = VK_FORMAT_UNDEFINED;
  c.finMvecW = c.finMvecH = 0;
  ClearDescriptorCache(c);
  if (c.ngxInitialized && c.fnShutdown && c.device) {
    const uint32_t result = c.fnShutdown(c.device);
    if (result != kNgxSuccess) Log("DLSS-NR Shutdown failed: 0x%x", result);
    c.ngxInitialized = false;
  }
  c.hasPendingRebuild = false;
  c.hasLastEvalSettings = false;
  c.meterCleared = false;
  c.needReset = true;
  Log("DLSS-NR released: reason=%s idleMs=%.2f", reason, waitMs);
  LogNrMemoryBudget(c, reason);
}

bool EnsureMidTex(DlssNrContext& c, uint32_t nw, uint32_t nh, bool needed) {
  if (!needed) {
    if (c.nrMid.image) {
      if (c.device && c.fnDeviceWaitIdle) c.fnDeviceWaitIdle(c.device);
      DestroyGpuTex(c, c.nrMid);
      c.midW = c.midH = 0;
      ClearDescriptorCache(c);
    }
    return true;
  }
  if (c.nrMid.image && c.midW == nw && c.midH == nh && c.nrMid.view) return true;
  if (c.nrMid.image) {
    if (c.device && c.fnDeviceWaitIdle) c.fnDeviceWaitIdle(c.device);
    DestroyGpuTex(c, c.nrMid);
    c.midW = c.midH = 0;
    ClearDescriptorCache(c);
  }
  if (!CreateGpuTex(c, nw, nh, c.nrMid)) {
    DestroyGpuTex(c, c.nrMid);
    c.midW = c.midH = 0;
    return false;
  }
  ClearDescriptorCache(c);
  c.midW = nw;
  c.midH = nh;
  return true;
}

bool EnsureRuntimeLoaded(DlssNrContext& c) {
  if (c.ngxInitialized) return true;
  if (c.failed) return false;
  if (!c.deviceReady) return false;

  if (!c.bridgeAttempted) {
    c.bridgeAttempted = true;
    const std::wstring base = GetBaseFolder();
    const std::wstring bridgePath = base + L"RDR2VulkanFG\\DLSSNR\\nvngx.dll_fgvk.dll";
    if (!FileExists(bridgePath)) {
      c.bridgeMissing = true;
      c.failed = true;
      c.status.state = DlssNrState::BridgeMissing;
      CopyStatusText(c.status, "DLSS 5 bridge DLL missing in RDR2VulkanFG\\DLSSNR\\");
      Log("DLSS 5: bridge DLL missing at %S", bridgePath.c_str());
      return false;
    }

    const std::wstring cand1 = base + L"RDR2VulkanFG\\DLSSNR\\nvngx_dlssnr.dll";
    const std::wstring cand2 = base + L"nvngx_dlssnr.dll";
    if (FileExists(cand1)) {
      c.dllPath = cand1;
      c.dllDir = base + L"RDR2VulkanFG\\DLSSNR";
    } else if (FileExists(cand2)) {
      c.dllPath = cand2;
      c.dllDir = base;
      if (!c.dllDir.empty() && c.dllDir.back() == L'\\') c.dllDir.pop_back();
    } else {
      c.dllMissing = true;
      c.status.state = DlssNrState::DllMissing;
      CopyStatusText(c.status, "Place nvngx_dlssnr.dll in RDR2VulkanFG\\DLSSNR\\ or game folder");
      Log("DLSS 5: nvngx_dlssnr.dll not found in RDR2VulkanFG\\DLSSNR\\ or game root");
      return false;
    }

    ReadDllVersionString(c.dllPath, c.dllVersion, sizeof(c.dllVersion));
    snprintf(c.status.dllVersion, sizeof(c.status.dllVersion), "%s", c.dllVersion);

    c.bridgeMod = LoadLibraryExW(bridgePath.c_str(), nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!c.bridgeMod) c.bridgeMod = LoadLibraryW(bridgePath.c_str());
    if (!c.bridgeMod) {
      c.failed = true;
      c.status.lastError = GetLastError();
      c.status.state = DlssNrState::Failed;
      CopyStatusText(c.status, "Failed to load DLSS 5 bridge DLL");
      Log("DLSS 5: LoadLibrary bridge failed err=%lu", c.status.lastError);
      return false;
    }

    c.fnLoad = reinterpret_cast<PFN_BridgeLoad>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_load"));
    c.fnInit = reinterpret_cast<PFN_BridgeInit>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_init"));
    c.fnPopulate = reinterpret_cast<PFN_BridgePopulate>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_populate"));
    c.fnCreate = reinterpret_cast<PFN_BridgeCreate>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_create"));
    c.fnEvaluate = reinterpret_cast<PFN_BridgeEvaluate>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_evaluate"));
    c.fnRelease = reinterpret_cast<PFN_BridgeRelease>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_release"));
    c.fnShutdown = reinterpret_cast<PFN_BridgeShutdown>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_shutdown"));
    c.fnUnload = reinterpret_cast<PFN_BridgeUnload>(GetProcAddress(c.bridgeMod, "fgvk_dlssnr_unload"));
    if (!c.fnLoad || !c.fnInit || !c.fnPopulate || !c.fnCreate ||
        !c.fnEvaluate || !c.fnRelease || !c.fnShutdown || !c.fnUnload) {
      c.failed = true;
      c.status.state = DlssNrState::Failed;
      CopyStatusText(c.status, "DLSS 5 bridge exports missing");
      Log("DLSS 5: bridge exports incomplete");
      return false;
    }

    if (!c.fnLoad(c.dllPath.c_str())) {
      c.failed = true;
      c.status.lastError = GetLastError();
      c.status.state = DlssNrState::Failed;
      CopyStatusText(c.status, "Failed to load nvngx_dlssnr.dll");
      Log("DLSS 5: fgvk_dlssnr_load failed for %S err=%lu", c.dllPath.c_str(), c.status.lastError);
      return false;
    }
  }

  if (c.dllMissing || c.bridgeMissing || !c.fnInit) return false;

  LogNrMemoryBudget(c, "before-init");
  const uint64_t appId = Cfg().applicationId ? uint64_t(Cfg().applicationId) : 0x52445232ull;
  const uint32_t initRes = c.fnInit(appId, c.dllDir.c_str(), c.instance, c.physical, c.device,
                                    reinterpret_cast<void*>(c.gipa), reinterpret_cast<void*>(c.gdpa),
                                    kNgxVersionApi, nullptr);
  if (initRes != kNgxSuccess) {
    c.failed = true;
    c.status.lastError = initRes;
    c.status.state = DlssNrState::Failed;
    snprintf(c.status.statusText, sizeof(c.status.statusText), "NGX DLSS-NR Init failed (0x%x)", initRes);
    Log("DLSS 5: NGX Init failed -> 0x%x", initRes);
    return false;
  }

  if (!c.params) c.params = NewNrParam();
  if (!c.evalParams) c.evalParams = NewNrParam();
  P_Reset(c.params);
  c.fnPopulate(c.params);
  P_Reset(c.evalParams);
  c.fnPopulate(c.evalParams);
  c.ngxInitialized = true;
  c.status.available = true;
  Log("DLSS 5: initialized %S (version=%s)", c.dllPath.c_str(), c.dllVersion[0] ? c.dllVersion : "unknown");
  return true;
}

NrResourceVK MakeImageRes(VkImage img, VkImageView view, VkFormat fmt, uint32_t w, uint32_t h,
                          VkImageAspectFlags aspect, bool readWrite) {
  NrResourceVK r{};
  r.Resource.ImageViewInfo.ImageView = view;
  r.Resource.ImageViewInfo.Image = img;
  r.Resource.ImageViewInfo.SubresourceRange = {aspect, 0u, 1u, 0u, 1u};
  r.Resource.ImageViewInfo.Format = fmt;
  r.Resource.ImageViewInfo.Width = w;
  r.Resource.ImageViewInfo.Height = h;
  r.Type = 0;
  r.ReadWrite = readWrite;
  return r;
}

} // namespace

bool DlssNrPlanDevice(VkInstance instance, VkPhysicalDevice pd, const VkDeviceCreateInfo* ci,
                      VkDeviceCreateInfo& planned, PFN_vkGetInstanceProcAddr gipa) {
  if (!ci || !instance || !pd || !gipa) return false;
  if (IsOptiScalerLoadedInProcess()) {
    Log("DLSS 5: OptiScaler detected in process; skipping device planning");
    return false;
  }

  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);

  auto enumExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
      gipa(instance, "vkEnumerateDeviceExtensionProperties"));
  if (!enumExts) return false;

  uint32_t extCount = 0;
  if (enumExts(pd, nullptr, &extCount, nullptr) != VK_SUCCESS || !extCount) return false;
  std::vector<VkExtensionProperties> avail(extCount);
  if (enumExts(pd, nullptr, &extCount, avail.data()) != VK_SUCCESS) return false;

  auto supportsExt = [&](const char* name) {
    for (const auto& e : avail) {
      if (strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
  };

  static constexpr const char* kRequiredExts[4] = {
    "VK_NVX_binary_import",
    "VK_NVX_image_view_handle",
    "VK_KHR_push_descriptor",
    "VK_KHR_buffer_device_address",
  };
  for (const char* req : kRequiredExts) {
    if (!supportsExt(req)) {
      Log("DLSS 5: missing Vulkan extension %s on device", req);
      return false;
    }
  }

  c.plannedExts.assign(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
  for (const char* req : kRequiredExts) {
    bool found = false;
    for (const char* cur : c.plannedExts) {
      if (strcmp(cur, req) == 0) { found = true; break; }
    }
    if (!found) c.plannedExts.push_back(req);
  }

  planned = *ci;
  planned.enabledExtensionCount = static_cast<uint32_t>(c.plannedExts.size());
  planned.ppEnabledExtensionNames = c.plannedExts.data();

  // Check pNext chain for Vulkan 1.2 or BDA features; avoid duplicate sTypes.
  bool hasVk12 = false;
  bool hasBda = false;
  bool bdaAlreadyEnabled = false;
  for (auto* n = reinterpret_cast<const VkBaseInStructure*>(ci->pNext); n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
      hasVk12 = true;
      auto* vk12 = reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(n);
      if (vk12->bufferDeviceAddress) bdaAlreadyEnabled = true;
    } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
      hasBda = true;
      auto* bda = reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeatures*>(n);
      if (bda->bufferDeviceAddress) bdaAlreadyEnabled = true;
    }
  }

  if (bdaAlreadyEnabled) {
    planned.pNext = ci->pNext;
  } else if (!hasVk12 && !hasBda) {
    c.plannedBda = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES};
    c.plannedBda.pNext = const_cast<void*>(ci->pNext);
    c.plannedBda.bufferDeviceAddress = VK_TRUE;
    planned.pNext = &c.plannedBda;
  } else {
    const auto* orig = reinterpret_cast<const VkBaseInStructure*>(ci->pNext);
    if (orig && orig->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
      c.plannedVk12 = *reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(orig);
      c.plannedVk12.bufferDeviceAddress = VK_TRUE;
      c.plannedVk12.pNext = const_cast<void*>(reinterpret_cast<const void*>(orig->pNext));
      planned.pNext = &c.plannedVk12;
    } else if (orig && orig->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES) {
      c.plannedBda = *reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeatures*>(orig);
      c.plannedBda.bufferDeviceAddress = VK_TRUE;
      c.plannedBda.pNext = const_cast<void*>(reinterpret_cast<const void*>(orig->pNext));
      planned.pNext = &c.plannedBda;
    } else {
      Log("DLSS 5: unsupported BDA feature chain layout; skipping device planning");
      return false;
    }
  }

  c.memoryBudgetSupported = supportsExt(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
  c.devicePlanned = true;
  Log("DLSS 5: planned Vulkan device extensions + bufferDeviceAddress");
  return true;
}

void DlssNrDeviceReady(VkInstance instance, VkPhysicalDevice pd, VkDevice device,
                       PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa) {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  c.instance = instance;
  c.physical = pd;
  c.device = device;
  c.gipa = gipa;
  c.gdpa = gdpa;

  if (!c.devicePlanned || !instance || !pd || !device || !gipa || !gdpa) {
    c.deviceReady = false;
    return;
  }

  auto getMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
      gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
  c.deviceLocalVramMB = 0;
  if (getMemProps) {
    getMemProps(pd, &c.memProps);
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < c.memProps.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
      if (c.memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
        bytes += c.memProps.memoryHeaps[i].size;
      }
    }
    c.deviceLocalVramMB = bytes / (1024ull * 1024ull);
  }
  if (c.memoryBudgetSupported) {
    c.fnGetMemoryBudget = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
        gipa(instance, "vkGetPhysicalDeviceMemoryProperties2"));
    if (!c.fnGetMemoryBudget) {
      c.fnGetMemoryBudget = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(
          gipa(instance, "vkGetPhysicalDeviceMemoryProperties2KHR"));
    }
  }

#define RESOLVE(field, sym) c.field = reinterpret_cast<decltype(c.field)>(gdpa(device, sym))
  RESOLVE(fnCreateImage, "vkCreateImage");
  RESOLVE(fnDestroyImage, "vkDestroyImage");
  RESOLVE(fnGetImageMemReq, "vkGetImageMemoryRequirements");
  RESOLVE(fnAllocateMemory, "vkAllocateMemory");
  RESOLVE(fnFreeMemory, "vkFreeMemory");
  RESOLVE(fnBindImageMemory, "vkBindImageMemory");
  RESOLVE(fnCreateImageView, "vkCreateImageView");
  RESOLVE(fnDestroyImageView, "vkDestroyImageView");
  RESOLVE(fnCreateBuffer, "vkCreateBuffer");
  RESOLVE(fnDestroyBuffer, "vkDestroyBuffer");
  RESOLVE(fnGetBufferMemReq, "vkGetBufferMemoryRequirements");
  RESOLVE(fnBindBufferMemory, "vkBindBufferMemory");
  RESOLVE(fnCreateSampler, "vkCreateSampler");
  RESOLVE(fnDestroySampler, "vkDestroySampler");
  RESOLVE(fnCreateSetLayout, "vkCreateDescriptorSetLayout");
  RESOLVE(fnDestroySetLayout, "vkDestroyDescriptorSetLayout");
  RESOLVE(fnCreatePipeLayout, "vkCreatePipelineLayout");
  RESOLVE(fnDestroyPipeLayout, "vkDestroyPipelineLayout");
  RESOLVE(fnCreatePool, "vkCreateDescriptorPool");
  RESOLVE(fnDestroyPool, "vkDestroyDescriptorPool");
  RESOLVE(fnAllocSets, "vkAllocateDescriptorSets");
  RESOLVE(fnUpdateSets, "vkUpdateDescriptorSets");
  RESOLVE(fnCreateShader, "vkCreateShaderModule");
  RESOLVE(fnDestroyShader, "vkDestroyShaderModule");
  RESOLVE(fnCreatePipes, "vkCreateComputePipelines");
  RESOLVE(fnDestroyPipe, "vkDestroyPipeline");
  RESOLVE(fnBindPipe, "vkCmdBindPipeline");
  RESOLVE(fnBindSets, "vkCmdBindDescriptorSets");
  RESOLVE(fnPushConstants, "vkCmdPushConstants");
  RESOLVE(fnDispatch, "vkCmdDispatch");
  RESOLVE(fnBarrier, "vkCmdPipelineBarrier");
  RESOLVE(fnFillBuffer, "vkCmdFillBuffer");
  RESOLVE(fnCopyBuffer, "vkCmdCopyBuffer");
  RESOLVE(fnCopyImage, "vkCmdCopyImage");
  RESOLVE(fnBlitImage, "vkCmdBlitImage");
  RESOLVE(fnDeviceWaitIdle, "vkDeviceWaitIdle");
#undef RESOLVE

  c.deviceReady = (c.fnCreateImage && c.fnCreateBuffer && c.fnCreatePipes && c.fnBarrier && c.fnDispatch);
  c.status.vramMB = c.deviceLocalVramMB;
  c.status.state = DlssNrState::Disabled;
  CopyStatusText(c.status, "Disabled");
}

static bool BeginDlssNrFrame(DlssNrContext& c, DlssNrSettings& outSettings, int expectedPlacement, bool countDisabled) {
  uint64_t activation{};
  const DlssNrSettings request = LiveDlssNrSettings(&activation);
  c.performance.UpdateRequest(request, activation);
  const bool paused = c.performance.Paused();
  if (!request.enabled || paused) {
    c.wasBypassed = false;
    c.status.active = false;
    c.status.failed = c.failed;
    if (countDisabled && HasNrResources(c)) {
      // Allow a transient toggle within a frame without releasing its recorded work.
      if (++c.disabledFrames >= 3) {
        RetireActiveResources(c, paused ? "performance-pause" : "disabled");
      }
    }
    if (paused) {
      c.status.state = DlssNrState::PerformancePaused;
      CopyStatusText(c.status, "DLSS 5 paused after sustained slow frames. Toggle it or change its resolution to retry.");
      RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrRuntimeFailed,
                                 "DLSS 5 paused after sustained slow frames (>180ms); toggle it or lower Working Scale to retry");
    } else if (!c.dllMissing && !c.bridgeMissing && !c.status.optiScalerActive) {
      c.status.state = DlssNrState::Disabled;
      CopyStatusText(c.status, "Disabled");
      RuntimeErrors::ClearError(RuntimeErrors::Code::DlssNrInitFailed);
      RuntimeErrors::ClearError(RuntimeErrors::Code::DlssNrRuntimeFailed);
    }
    return false;
  }
  const bool tempBypass = request.beforeAfterMode && Rt().dlssNrTempBypass.load(std::memory_order_relaxed);
  if (tempBypass) {
    c.disabledFrames = 0;
    c.wasBypassed = true;
    c.performance.ResetCadence();
    c.status.active = false;
    c.status.failed = c.failed;
    c.status.state = DlssNrState::Ready;
    CopyStatusText(c.status, "Before / After: Original (press '-' for DLSS 5)");
    return false;
  }
  if (c.wasBypassed) {
    c.wasBypassed = false;
    c.needReset = true;
    c.performance.ResetCadence();
  }
  c.disabledFrames = 0;
  outSettings = c.performance.EffectiveSettings();
  if (c.failed && !c.dllMissing && !c.bridgeMissing && DlssNrFeatureSignatureChanged(c.activeSettings, outSettings)) {
    c.failed = false;
    c.loggedEvalError = false;
  }
  if (outSettings.placement != expectedPlacement) {
    return false;
  }
  if (IsOptiScalerLoadedInProcess()) {
    c.status.optiScalerActive = true;
    c.status.active = false;
    c.status.state = DlssNrState::OptiScalerActive;
    CopyStatusText(c.status, "Disabled: OptiScaler active in process");
    return false;
  }
  return true;
}

static bool IsSupportedFinishedFormat(VkFormat fmt, uint32_t& outModeFlags) {
  switch (fmt) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
      outModeFlags = 0u;
      return true;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      outModeFlags = 1u;
      return true;
    default:
      return false;
  }
}

static bool CanUseDirectPassthrough(const DlssNrSettings& s, uint32_t modeFlags,
                                    uint32_t evalW, uint32_t evalH, uint32_t nw, uint32_t nh) {
  return (modeFlags & 1u) != 0u && s.directFinish && nw == evalW && nh == evalH &&
         s.intensity <= 1.005f && s.transferStrength >= 0.995f && s.colourStrength >= 0.995f &&
         std::fabs(s.exposureBias - 1.0f) < 0.005f &&
         std::fabs(s.lookBrightness - 1.0f) < 0.005f &&
         std::fabs(s.lookContrast - 1.0f) < 0.005f &&
         std::fabs(s.lookSaturation - 1.0f) < 0.005f;
}

static bool RunDlssNrPass(DlssNrContext& c, VkCommandBuffer cmd, const DlssNrSettings& s,
                   const DlssNrFrame& frame, const char* stageName,
                   VkImage srcImg, VkImageView srcView, VkImageLayout srcOldLayout,
                   VkImageLayout srcRestoreLayout, bool restoreSrcAfterEncode,
                   uint32_t srcOffX, uint32_t srcOffY, uint32_t evalW, uint32_t evalH,
                   uint32_t modeFlags,
                   VkImage dstImg, VkImageView dstView, VkImageLayout dstOldLayout,
                   VkPipeline dstComposePipe, VkImageLayout dstFinalLayout,
                   VkAccessFlags dstFinalAccess, VkPipelineStageFlags dstFinalStage,
                   bool directPassthrough = false, VkImage* outDirectImage = nullptr) {
  if (!c.deviceReady || !cmd || !srcImg || !srcView || !dstImg || !dstView ||
      !dstComposePipe || !frame.depthImage || !frame.depthView || !frame.mvecImage || !frame.mvecView ||
      !evalW || !evalH) {
    c.status.active = false;
    c.performance.ResetCadence();
    return false;
  }

  const ULONGLONG frameTick = GetTickCount64();
  const double recordStart = NrClockMs();

  const float effScale = DlssNrEffectiveScale(s);
  uint32_t nw = evalW, nh = evalH;
  DlssNrNetworkDimensions(evalW, evalH, effScale, nw, nh);

  const bool evalSizeChanged = (c.featW != evalW || c.featH != evalH);
  const bool netSizeChanged = (c.netW != nw || c.netH != nh);
  bool sigChanged = DlssNrFeatureSignatureChanged(c.activeSettings, s);
  bool needFeatureRebuild = !c.activeHandle || evalSizeChanged || netSizeChanged || sigChanged;
  const bool wantNativeScaling = !c.nativeScalingProbedFailed;
  uint32_t texW = wantNativeScaling ? evalW : nw;
  uint32_t texH = wantNativeScaling ? evalH : nh;
  bool targetsChanged = (c.targetW != evalW || c.targetH != evalH || c.targetNetW != texW || c.targetNetH != texH ||
                         !c.origBackup.image || !c.nrInput.image || !c.nrOutput.image);
  if (!c.performance.Limited() && c.activeHandle && !evalSizeChanged && (sigChanged || netSizeChanged) && c.netW && c.netH) {
    if (!c.hasPendingRebuild || DlssNrFeatureSignatureChanged(c.pendingSettings, s) ||
        c.pendingNetW != nw || c.pendingNetH != nh) {
      c.pendingSettings = s;
      c.pendingNetW = nw;
      c.pendingNetH = nh;
      c.pendingChangeTick = frameTick;
      c.hasPendingRebuild = true;
    }
    if (frameTick - c.pendingChangeTick < 400ull) {
      nw = c.netW;
      nh = c.netH;
      texW = c.nativeScalingActive ? evalW : nw;
      texH = c.nativeScalingActive ? evalH : nh;
      needFeatureRebuild = false;
      targetsChanged = false;
    } else {
      c.hasPendingRebuild = false;
    }
  } else {
    c.hasPendingRebuild = false;
  }
  // Release old DLSS-NR handle and GPU targets BEFORE allocating replacements so peak VRAM never doubles.
  ReleaseBeforeRecreate(c, needFeatureRebuild, targetsChanged, s.placement);
  if (needFeatureRebuild) LogNrMemoryBudget(c, "before-feature");

  if (!EnsureTargets(c, evalW, evalH, texW, texH)) {
    c.failed = true;
    c.status.active = false;
    c.status.failed = true;
    c.status.state = DlssNrState::Failed;
    CopyStatusText(c.status, "Failed to allocate DLSS 5 GPU textures");
    RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrInitFailed, "Failed to allocate DLSS 5 GPU textures");
    return false;
  }

  if (needFeatureRebuild) {
    c.performance.ResetCadence();
    const int resolvedPreset = DlssNrResolvePreset(s.preset, c.deviceLocalVramMB);

    auto tryCreate = [&](uint32_t createW, uint32_t createH, float ratio, void*& outHandle) -> uint32_t {
      auto* cp = c.params;
      P_Reset(cp);
      c.fnPopulate(cp);
      P_SetUI(cp, "CreationNodeMask", 1u);
      P_SetUI(cp, "VisibilityNodeMask", 1u);
      P_SetUI(cp, "DLSSNR.Width", createW);
      P_SetUI(cp, "DLSSNR.Height", createH);
      P_SetF(cp, "DLSSNR.ScalingRatio", ratio);
      P_SetI(cp, "DLSSNR.Style", s.style);
      P_SetI(cp, "DLSSNR.Hint.Render.Preset", resolvedPreset);
      P_SetI(cp, "DLSSNR.DepthInverted", (frame.featureFlags & kNgxFlagDepthInverted) ? 1 : 0);
      P_SetI(cp, "DLSSNR.Enabled", 1);
      outHandle = nullptr;
      return c.fnCreate(c.device, cmd, kNgxFeatureDlssNr, cp, &outHandle);
    };

    void* nextHandle = nullptr;
    bool usedNativeScaling = wantNativeScaling;
    uint32_t cr = tryCreate(usedNativeScaling ? evalW : nw,
                            usedNativeScaling ? evalH : nh,
                            usedNativeScaling ? effScale : 1.0f,
                            nextHandle);
    if ((cr != kNgxSuccess || !nextHandle) && usedNativeScaling && effScale < 0.995f) {
      Log("DLSS 5: native ScalingRatio=%.2f rejected (0x%x); falling back to legacy scaled targets", effScale, cr);
      c.nativeScalingProbedFailed = true;
      usedNativeScaling = false;
      texW = nw;
      texH = nh;
      if (!EnsureTargets(c, evalW, evalH, texW, texH)) {
        c.failed = true;
        c.status.active = false;
        c.status.failed = true;
        c.status.state = DlssNrState::Failed;
        CopyStatusText(c.status, "Failed to allocate DLSS 5 GPU textures");
        RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrInitFailed, "Failed to allocate DLSS 5 GPU textures");
        return false;
      }
      cr = tryCreate(nw, nh, 1.0f, nextHandle);
    }
    if (cr != kNgxSuccess || !nextHandle) {
      c.failed = true;
      c.status.active = false;
      c.status.failed = true;
      c.status.lastError = cr;
      c.status.state = DlssNrState::Failed;
      snprintf(c.status.statusText, sizeof(c.status.statusText), "DLSS 5 feature create failed (0x%x)", cr);
      RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrInitFailed, c.status.statusText, int(cr));
      Log("DLSS 5: CreateFeature failed -> 0x%x (stage=%s out=%ux%u net=%ux%u scale=%.2f style=%d preset=%d resolved=%d vramMB=%llu)",
          cr, stageName, evalW, evalH, nw, nh, effScale, s.style, s.preset, resolvedPreset, (unsigned long long)c.deviceLocalVramMB);
      return false;
    }
    c.activeHandle = nextHandle;
    c.activeSettings = s;
    c.featW = evalW;
    c.featH = evalH;
    c.netW = nw;
    c.netH = nh;
    c.nativeScalingActive = usedNativeScaling;
    c.needReset = true;
    Log("DLSS 5: feature created stage=%s out=%ux%u net=%ux%u tex=%ux%u scale=%.2f nativeGuided=%d mode=%d style=%d preset=%d (resolved=%d vramMB=%llu)",
        stageName, evalW, evalH, nw, nh, texW, texH, effScale, usedNativeScaling ? 1 : 0,
        s.scaleMode, s.style, s.preset, resolvedPreset, (unsigned long long)c.deviceLocalVramMB);
  } else {
    texW = c.nativeScalingActive ? evalW : nw;
    texH = c.nativeScalingActive ? evalH : nh;
  }

  int effectivePasses = s.passes;
  if (!EnsureMidTex(c, texW, texH, effectivePasses > 1)) effectivePasses = 1;

  // Synchronize meter SSBO before Backup: full clear on reset/first/mode change, or zero sum+cnt per frame
  const bool evalParamsChanged = c.hasLastEvalSettings && DlssNrEvalParamsChanged(c.lastEvalSettings, s);
  if (evalParamsChanged) {
    c.needReset = true;
    if (c.lastEvalSettings.whitePointMode != s.whitePointMode ||
        std::fabs(c.lastEvalSettings.exposureBias - s.exposureBias) > 0.005f) {
      c.meterCleared = false;
    }
  }
  c.lastEvalSettings = s;
  c.hasLastEvalSettings = true;

  const uint32_t shaderModeFlags = modeFlags |
                                   ((s.whitePointMode == 1) ? 2u : 0u) |
                                   (((modeFlags & 1u) && s.directFinish) ? 4u : 0u);
  const bool resetHistory = (frame.reset != 0u || c.needReset);

  auto meterBarrier = [&](VkDeviceSize offset, VkDeviceSize size,
                          VkAccessFlags srcAcc, VkAccessFlags dstAcc,
                          VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
    VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bb.srcAccessMask = srcAcc;
    bb.dstAccessMask = dstAcc;
    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = c.meterBuf;
    bb.offset = offset;
    bb.size = size;
    c.fnBarrier(cmd, srcStage, dstStage, 0u, 0u, nullptr, 1u, &bb, 0u, nullptr);
  };

  const uint32_t ring = c.ringCursor;
  c.ringCursor = (c.ringCursor + 1u) % kRingSize;

  const bool useDirectPath = directPassthrough && !needFeatureRebuild && !targetsChanged;
  if (useDirectPath) {
    static bool loggedDirect = false;
    if (!loggedDirect) {
      loggedDirect = true;
      Log("DLSS 5: Direct Native passthrough active (zero extra compute shaders)");
    }
    const VkImageLayout effectiveSrcOld = (srcOldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
                                              ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                                              : srcOldLayout;
    ImageBarrier2(c, cmd,
                  VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  c.nrInput.image, effectiveSrcOld, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                  c.nrOutput.image, c.nrOutput.layout, VK_IMAGE_LAYOUT_GENERAL,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                  VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    c.nrInput.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    c.nrOutput.layout = VK_IMAGE_LAYOUT_GENERAL;
  } else {
    if (c.fnFillBuffer) {
      meterBarrier(0u, 16u,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT);
      if (!c.meterCleared || resetHistory) {
        c.fnFillBuffer(cmd, c.meterBuf, 0u, 16u, 0u);
        meterBarrier(0u, 16u, VK_ACCESS_TRANSFER_WRITE_BIT,
                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        c.meterCleared = true;
      } else {
        c.fnFillBuffer(cmd, c.meterBuf, 4u, 8u, 0u);
        meterBarrier(4u, 8u, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      }
    }

    // Unconditionally update Backup & EncodeNet descriptors for this ring slot so reused VkImageView handles never go stale.
    {
      VkDescriptorImageInfo bkImg0{c.nearestSampler, srcView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo bkImg1{VK_NULL_HANDLE, c.origBackup.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo buf2{c.meterBuf, 0, 16};
      VkWriteDescriptorSet bkWrites[3]{};
      bkWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.backupSets[ring], 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &bkImg0, nullptr, nullptr};
      bkWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.backupSets[ring], 1u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bkImg1, nullptr, nullptr};
      bkWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.backupSets[ring], 2u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf2, nullptr};
      c.fnUpdateSets(c.device, 3u, bkWrites, 0u, nullptr);
    }
    {
      VkDescriptorImageInfo encImg0{c.linearSampler, c.origBackup.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo encImg1{VK_NULL_HANDLE, c.nrInput.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo buf2{c.meterBuf, 0, 16};
      VkWriteDescriptorSet encWrites[3]{};
      encWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.encodeNetSets[ring], 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &encImg0, nullptr, nullptr};
      encWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.encodeNetSets[ring], 1u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &encImg1, nullptr, nullptr};
      encWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.encodeNetSets[ring], 2u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf2, nullptr};
      c.fnUpdateSets(c.device, 3u, encWrites, 0u, nullptr);
    }

    const VkImageLayout effectiveSrcOld = (srcOldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
                                              ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                              : srcOldLayout;
    ImageBarrier2(c, cmd,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  srcImg, effectiveSrcOld, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_SHADER_READ_BIT,
                  c.origBackup.image, c.origBackup.layout, VK_IMAGE_LAYOUT_GENERAL,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                  VK_ACCESS_SHADER_WRITE_BIT);
    c.origBackup.layout = VK_IMAGE_LAYOUT_GENERAL;

    const uint32_t gx = (evalW + 7u) / 8u;
    const uint32_t gy = (evalH + 7u) / 8u;
    BackupPush bp{evalW, evalH, shaderModeFlags, srcOffX, srcOffY};
    c.fnBindPipe(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.backupPipe);
    c.fnBindSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.backupPipeLayout, 0u, 1u, &c.backupSets[ring], 0u, nullptr);
    c.fnPushConstants(cmd, c.backupPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(bp), &bp);
    c.fnDispatch(cmd, gx, gy, 1u);

    if (restoreSrcAfterEncode && srcRestoreLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
        srcRestoreLayout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
      ImageBarrier(c, cmd, srcImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, srcRestoreLayout,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
    }

    // Downsample & encode full-res origBackup -> netW x netH nrInput
    ImageBarrier2(c, cmd,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  c.origBackup.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                  c.nrInput.image, c.nrInput.layout, VK_IMAGE_LAYOUT_GENERAL,
                  VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    c.origBackup.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    c.nrInput.layout = VK_IMAGE_LAYOUT_GENERAL;

    const uint32_t ngx = (texW + 7u) / 8u;
    const uint32_t ngy = (texH + 7u) / 8u;
    EncodeNetPush ep{texW, texH, s.exposureBias, shaderModeFlags};
    c.fnBindPipe(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.encodeNetPipe);
    c.fnBindSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.encodeNetPipeLayout, 0u, 1u, &c.encodeNetSets[ring], 0u, nullptr);
    c.fnPushConstants(cmd, c.encodeNetPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(ep), &ep);
    c.fnDispatch(cmd, ngx, ngy, 1u);

    // Transition for DLSS-NR Evaluate (CUDA cubin requires ALL_COMMANDS + MEMORY_READ/WRITE)
    ImageBarrier2(c, cmd,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  c.nrInput.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                  c.nrOutput.image, c.nrOutput.layout, VK_IMAGE_LAYOUT_GENERAL,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                  VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    c.nrInput.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    c.nrOutput.layout = VK_IMAGE_LAYOUT_GENERAL;
  }

  auto* p = c.evalParams ? c.evalParams : c.params;
  P_Reset(p);
  c.fnPopulate(p);
  NrResourceVK resColor = MakeImageRes(c.nrInput.image, c.nrInput.view, VK_FORMAT_R16G16B16A16_SFLOAT,
                                       texW, texH, VK_IMAGE_ASPECT_COLOR_BIT, false);
  NrResourceVK resOutput = MakeImageRes(c.nrOutput.image, c.nrOutput.view, VK_FORMAT_R16G16B16A16_SFLOAT,
                                        texW, texH, VK_IMAGE_ASPECT_COLOR_BIT, true);
  NrResourceVK resDepth = MakeImageRes(frame.depthImage, frame.depthView, frame.depthFormat,
                                       frame.depthW, frame.depthH, VK_IMAGE_ASPECT_DEPTH_BIT, false);
  NrResourceVK resMvec = MakeImageRes(frame.mvecImage, frame.mvecView, frame.mvecFormat,
                                      frame.mvecW, frame.mvecH, VK_IMAGE_ASPECT_COLOR_BIT, false);

  const uint32_t rW = frame.renderW ? (std::min)(frame.renderW, frame.depthW) : frame.depthW;
  const uint32_t rH = frame.renderH ? (std::min)(frame.renderH, frame.depthH) : frame.depthH;
  const uint32_t mvW = frame.activeMvW ? (std::min)(frame.activeMvW, frame.mvecW) : frame.mvecW;
  const uint32_t mvH = frame.activeMvH ? (std::min)(frame.activeMvH, frame.mvecH) : frame.mvecH;

  P_SetPtr(p, "DLSSNR.Color", &resColor);
  P_SetPtr(p, "DLSSNR.Output", &resOutput);
  P_SetPtr(p, "DLSSNR.Depth", &resDepth);
  P_SetPtr(p, "DLSSNR.MVec", &resMvec);

  P_SetUI(p, "DLSSNR.ColorSubrectBaseX", 0u);
  P_SetUI(p, "DLSSNR.ColorSubrectBaseY", 0u);
  P_SetUI(p, "DLSSNR.ColorSubrectWidth", texW);
  P_SetUI(p, "DLSSNR.ColorSubrectHeight", texH);

  P_SetUI(p, "DLSSNR.OutputSubrectBaseX", 0u);
  P_SetUI(p, "DLSSNR.OutputSubrectBaseY", 0u);
  P_SetUI(p, "DLSSNR.OutputSubrectWidth", texW);
  P_SetUI(p, "DLSSNR.OutputSubrectHeight", texH);

  P_SetUI(p, "DLSSNR.DepthSubrectBaseX", frame.depthX < frame.depthW ? frame.depthX : 0u);
  P_SetUI(p, "DLSSNR.DepthSubrectBaseY", frame.depthY < frame.depthH ? frame.depthY : 0u);
  P_SetUI(p, "DLSSNR.DepthSubrectWidth", rW);
  P_SetUI(p, "DLSSNR.DepthSubrectHeight", rH);

  P_SetUI(p, "DLSSNR.MVecSubrectBaseX", frame.mvecX < frame.mvecW ? frame.mvecX : 0u);
  P_SetUI(p, "DLSSNR.MVecSubrectBaseY", frame.mvecY < frame.mvecH ? frame.mvecY : 0u);
  P_SetUI(p, "DLSSNR.MVecSubrectWidth", mvW);
  P_SetUI(p, "DLSSNR.MVecSubrectHeight", mvH);

  const float nrMvScaleX = c.nativeScalingActive ? frame.mvScaleX : DlssNrScaleMotionVector(frame.mvScaleX, texW, evalW);
  const float nrMvScaleY = c.nativeScalingActive ? frame.mvScaleY : DlssNrScaleMotionVector(frame.mvScaleY, texH, evalH);
  P_SetF(p, "DLSSNR.MVecScaleX", nrMvScaleX);
  P_SetF(p, "DLSSNR.MVecScaleY", nrMvScaleY);
  P_SetI(p, "DLSSNR.DepthInverted", (frame.featureFlags & kNgxFlagDepthInverted) ? 1 : 0);

  P_SetF(p, "DLSSNR.ScalingRatio", c.nativeScalingActive ? effScale : 1.0f);
  P_SetI(p, "DLSSNR.Style", s.style);
  P_SetI(p, "DLSSNR.UICorrection", 0);
  P_SetF(p, "DLSSNR.Intensity", (std::min)(s.intensity, 1.0f));
  P_SetF(p, "DLSSNR.LocalStructureStrength", s.localStructure);
  P_SetF(p, "DLSSNR.LocalToneStrength", s.localTone);
  P_SetF(p, "DLSSNR.SkinStructureStrength", s.skinStructure < 0.0f ? s.localStructure : s.skinStructure);
  P_SetI(p, "DLSSNR.UseAutoMask", s.autoMask ? 1 : 0);
  P_SetI(p, "DLSSNR.MaskBlendMode", s.maskBlendMode);
  P_SetI(p, "DLSSNR.Reset", resetHistory ? 1 : 0);
  P_SetI(p, "DLSSNR.Enabled", 1);

  if (DebugLoggingEnabled() && (evalParamsChanged || resetHistory)) {
    static uint64_t lastDebugLogTick = 0;
    const uint64_t nowTick = GetTickCount64();
    if (evalParamsChanged || (nowTick - lastDebugLogTick) >= 2000ull) {
      lastDebugLogTick = nowTick;
      Log("DLSS 5 eval: stage=%s eval=%ux%u net=%ux%u mv=%ux%u mvScale=(%.3f,%.3f) modeFlags=%u style=%d wpMode=%d maxRatio=%.2f bias=%.2f "
          "int=%.2f struct=%.2f tone=%.2f skin=%.2f mask=%d blend=%d passes=%d reset=%d",
          stageName, evalW, evalH, nw, nh, mvW, mvH, nrMvScaleX, nrMvScaleY, shaderModeFlags, s.style, s.whitePointMode, s.maxRatio, s.exposureBias,
          s.intensity, s.localStructure, s.localTone, s.skinStructure,
          s.autoMask ? 1 : 0, s.maskBlendMode, effectivePasses, resetHistory ? 1 : 0);
    }
  }

  double evaluateCpuMs = 0.0;
  auto evaluate = [&] {
    const double begin = NrClockMs();
    const uint32_t result = c.fnEvaluate(cmd, c.activeHandle, p, nullptr);
    evaluateCpuMs += NrClockMs() - begin;
    return result;
  };
  uint32_t evalRes = evaluate();
  c.needReset = false;

  if (evalRes == kNgxSuccess && effectivePasses >= 2) {
    ImageBarrier2(c, cmd,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  c.nrOutput.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                  c.nrMid.image, c.nrMid.layout, VK_IMAGE_LAYOUT_GENERAL,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                  VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    c.nrOutput.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    c.nrMid.layout = VK_IMAGE_LAYOUT_GENERAL;

    NrResourceVK resOutRead = MakeImageRes(c.nrOutput.image, c.nrOutput.view, VK_FORMAT_R16G16B16A16_SFLOAT,
                                           texW, texH, VK_IMAGE_ASPECT_COLOR_BIT, false);
    NrResourceVK resMidWrite = MakeImageRes(c.nrMid.image, c.nrMid.view, VK_FORMAT_R16G16B16A16_SFLOAT,
                                            texW, texH, VK_IMAGE_ASPECT_COLOR_BIT, true);
    P_SetPtr(p, "DLSSNR.Color", &resOutRead);
    P_SetPtr(p, "DLSSNR.Output", &resMidWrite);
    P_SetF(p, "DLSSNR.Intensity", (std::min)(s.intensity, 1.0f) * 0.70f);
    P_SetF(p, "DLSSNR.LocalToneStrength", 0.0f);
    P_SetF(p, "DLSSNR.MVecScaleX", 0.0f);
    P_SetF(p, "DLSSNR.MVecScaleY", 0.0f);
    P_SetI(p, "DLSSNR.Reset", 1);
    evalRes = evaluate();

    if (evalRes == kNgxSuccess && effectivePasses >= 3) {
      ImageBarrier2(c, cmd,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    c.nrMid.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                    c.nrOutput.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                    VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      c.nrMid.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      c.nrOutput.layout = VK_IMAGE_LAYOUT_GENERAL;

      NrResourceVK resMidRead = MakeImageRes(c.nrMid.image, c.nrMid.view, VK_FORMAT_R16G16B16A16_SFLOAT,
                                             texW, texH, VK_IMAGE_ASPECT_COLOR_BIT, false);
      P_SetPtr(p, "DLSSNR.Color", &resMidRead);
      P_SetPtr(p, "DLSSNR.Output", &resOutput);
      P_SetF(p, "DLSSNR.Intensity", (std::min)(s.intensity, 1.0f) * 0.70f);
      P_SetF(p, "DLSSNR.LocalToneStrength", 0.0f);
      P_SetF(p, "DLSSNR.MVecScaleX", 0.0f);
      P_SetF(p, "DLSSNR.MVecScaleY", 0.0f);
      P_SetI(p, "DLSSNR.Reset", 1);
      evalRes = evaluate();
    }
  }

  if (evalRes != kNgxSuccess) {
    c.performance.ResetCadence();
    if (srcImg == dstImg && dstFinalLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
      ImageBarrier(c, cmd, dstImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, dstFinalLayout,
                   VK_ACCESS_SHADER_READ_BIT, dstFinalAccess,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstFinalStage);
    }
    c.status.active = false;
    c.status.failed = true;
    c.status.lastError = evalRes;
    c.status.state = DlssNrState::Failed;
    snprintf(c.status.statusText, sizeof(c.status.statusText), "DLSS 5 evaluate failed (0x%x)", evalRes);
    RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrRuntimeFailed, c.status.statusText, int(evalRes));
    if (!c.loggedEvalError) {
      c.loggedEvalError = true;
      Log("DLSS 5: EvaluateFeature failed -> 0x%x (stage=%s)", evalRes, stageName);
    }
    return false;
  }

  GpuTex& finalNr = (effectivePasses == 2) ? c.nrMid : c.nrOutput;

  if (useDirectPath) {
    ImageBarrier(c, cmd, finalNr.image, VK_IMAGE_LAYOUT_GENERAL, dstFinalLayout,
                 VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, dstFinalAccess,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dstFinalStage);
    finalNr.layout = dstFinalLayout;
    if (outDirectImage) *outDirectImage = finalNr.image;
  } else {
    // Unconditionally update Compose descriptors for this ring slot so reused VkImageView handles never go stale.
    {
      VkDescriptorImageInfo img0{c.nearestSampler, c.origBackup.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo img1{c.linearSampler, c.nrInput.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo img2{c.linearSampler, finalNr.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo img3{VK_NULL_HANDLE, dstView, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo buf4{c.meterBuf, 0, 16};
      VkWriteDescriptorSet writes[5]{};
      writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.composeSets[ring], 0u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &img0, nullptr, nullptr};
      writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.composeSets[ring], 1u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &img1, nullptr, nullptr};
      writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.composeSets[ring], 2u, 0u, 1u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &img2, nullptr, nullptr};
      writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.composeSets[ring], 3u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &img3, nullptr, nullptr};
      writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, c.composeSets[ring], 4u, 0u, 1u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buf4, nullptr};
      c.fnUpdateSets(c.device, 5u, writes, 0u, nullptr);
    }

    ImageBarrier2(c, cmd,
                  VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                  finalNr.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                  VK_ACCESS_SHADER_READ_BIT,
                  dstImg, dstOldLayout, VK_IMAGE_LAYOUT_GENERAL,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                  VK_ACCESS_SHADER_WRITE_BIT);
    finalNr.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    meterBarrier(4u, 8u, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    const uint32_t gx = (evalW + 7u) / 8u;
    const uint32_t gy = (evalH + 7u) / 8u;
    const float tr = (std::clamp)(s.transferStrength, 0.0f, 1.0f);
    const float ov = DlssNrPerceptualOverdrive(s.intensity);
    ComposePush cp{evalW, evalH, s.exposureBias, tr, s.colourStrength, s.maxRatio, shaderModeFlags, ov,
                   s.lookBrightness, s.lookContrast, s.lookSaturation};
    c.fnBindPipe(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dstComposePipe);
    c.fnBindSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.composePipeLayout, 0u, 1u, &c.composeSets[ring], 0u, nullptr);
    c.fnPushConstants(cmd, c.composePipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(cp), &cp);
    c.fnDispatch(cmd, gx, gy, 1u);

    if (!(shaderModeFlags & 1u) && !(shaderModeFlags & 2u) && c.fnCopyBuffer) {
      meterBarrier(12u, 4u, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkBufferCopy wpCopy{12u, 0u, 4u};
      c.fnCopyBuffer(cmd, c.meterBuf, c.meterBuf, 1u, &wpCopy);
      meterBarrier(0u, 4u, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    }

    ImageBarrier(c, cmd, dstImg, VK_IMAGE_LAYOUT_GENERAL, dstFinalLayout,
                 VK_ACCESS_SHADER_WRITE_BIT, dstFinalAccess,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstFinalStage);
  }

  c.failed = false;
  c.loggedEvalError = false;
  c.status.available = true;
  c.status.active = true;
  c.status.failed = false;
  c.status.lastError = 0u;
  c.status.outW = c.featW;
  c.status.outH = c.featH;
  c.status.netW = c.netW;
  c.status.netH = c.netH;
  c.status.activePasses = effectivePasses;
  c.status.state = DlssNrState::Active;
  RuntimeErrors::ClearError(RuntimeErrors::Code::DlssNrInitFailed);
  RuntimeErrors::ClearError(RuntimeErrors::Code::DlssNrRuntimeFailed);
  if (c.performance.Limited()) {
    snprintf(c.status.statusText, sizeof(c.status.statusText),
             "Active %s (%ux%u, reduced for performance)", stageName, c.netW, c.netH);
  } else if (effectivePasses > 1) {
    snprintf(c.status.statusText, sizeof(c.status.statusText),
             "Active %s %dx (%s, %ux%u)", stageName, effectivePasses,
             c.dllVersion[0] ? c.dllVersion : "loaded", c.netW, c.netH);
  } else {
    snprintf(c.status.statusText, sizeof(c.status.statusText),
             "Active %s (%s, %ux%u)", stageName,
             c.dllVersion[0] ? c.dllVersion : "loaded", c.netW, c.netH);
  }

  if (!c.loggedFirstActive) {
    c.loggedFirstActive = true;
    Log("DLSS 5: active stage=%s %ux%u (net %ux%u, modeFlags=%u, ver=%s)",
        stageName, evalW, evalH, c.netW, c.netH, modeFlags,
        c.dllVersion[0] ? c.dllVersion : "unknown");
  }

  const double recordCpuMs = NrClockMs() - recordStart;
  if (needFeatureRebuild) {
    LogNrMemoryBudget(c, "first-evaluate");
    Log("DLSS-NR first frame CPU timing: stage=%s recordMs=%.2f evaluateMs=%.2f",
        stageName, recordCpuMs, evaluateCpuMs);
  }
  if (MenuIsOpen()) {
    c.performance.ResetCadence();
  } else {
    uint64_t intervalMs{};
    const auto action = c.performance.FrameCompleted(frameTick, Rt().fpsCap.load(std::memory_order_relaxed), intervalMs);
    if (action != DlssNrPerformanceAction::None) {
      const DlssNrSettings next = c.performance.EffectiveSettings();
      Log("DLSS-NR slow frames: stage=%s intervalMs=%llu recordCpuMs=%.2f evaluateCpuMs=%.2f "
          "net=%ux%u passes=%d reset=%d action=%s nextScale=%.2f nextPasses=%d",
          stageName, (unsigned long long)intervalMs, recordCpuMs, evaluateCpuMs, nw, nh, effectivePasses,
          resetHistory, action == DlssNrPerformanceAction::Reduce ? "reduce" : "pause",
          DlssNrEffectiveScale(next), next.passes);
      LogNrMemoryBudget(c, "slow-frames");
    }
  }
  return true;
}

bool DlssNrApplyPreDlss(VkCommandBuffer cmd, const DlssNrFrame& frame,
                        VkImage& outImage, VkImageView& outView, VkFormat& outFormat,
                        uint32_t& outW, uint32_t& outH) {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  DlssNrSettings s{};
  if (!BeginDlssNrFrame(c, s, int(DlssNrPlacement::PreDlss), false)) return false;
  if (!frame.colorImage || !frame.colorView || !frame.colorW || !frame.colorH) return false;
  if (!EnsureRuntimeLoaded(c) || !EnsurePipelines(c)) {
    c.failed = c.failed || !c.dllMissing;
    c.status.active = false;
    c.status.failed = c.failed;
    RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrInitFailed, c.status.statusText, int(c.status.lastError));
    return false;
  }
  const uint32_t offX = (frame.colorX < frame.colorW) ? frame.colorX : 0u;
  const uint32_t offY = (frame.colorY < frame.colorH) ? frame.colorY : 0u;
  const uint32_t availW = frame.colorW - offX;
  const uint32_t availH = frame.colorH - offY;
  const uint32_t evalW = frame.renderW ? (std::min)(frame.renderW, availW) : availW;
  const uint32_t evalH = frame.renderH ? (std::min)(frame.renderH, availH) : availH;
  if (!evalW || !evalH) return false;

  if (!EnsureAuxTex(c, c.preColorOut, c.preW, c.preH, evalW, evalH)) {
    c.failed = true;
    c.status.active = false;
    c.status.failed = true;
    c.status.state = DlssNrState::Failed;
    CopyStatusText(c.status, "Failed to allocate DLSS 5 pre-DLSS color target");
    return false;
  }

  const bool ok = RunDlssNrPass(
      c, cmd, s, frame, "Pre-DLSS",
      frame.colorImage, frame.colorView, frame.colorLayout, frame.colorLayout, true,
      offX, offY, evalW, evalH, 0u,
      c.preColorOut.image, c.preColorOut.view, c.preColorOut.layout,
      c.composePipe16f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  if (!ok) return false;

  c.preColorOut.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  outImage = c.preColorOut.image;
  outView = c.preColorOut.view;
  outFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
  outW = evalW;
  outH = evalH;
  return true;
}

bool DlssNrApply(VkCommandBuffer cmd, const DlssNrFrame& frame) {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  DlssNrSettings s{};
  if (!BeginDlssNrFrame(c, s, int(DlssNrPlacement::PostDlss), true)) return false;
  if (!EnsureRuntimeLoaded(c)) {
    c.status.active = false;
    c.status.failed = c.failed;
    RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrInitFailed, c.status.statusText, int(c.status.lastError));
    return false;
  }
  if (!EnsurePipelines(c)) {
    c.failed = true;
    c.status.active = false;
    c.status.failed = true;
    c.status.state = DlssNrState::Failed;
    CopyStatusText(c.status, "Failed to create DLSS 5 compute pipelines");
    RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrInitFailed, c.status.statusText);
    return false;
  }
  const VkPipeline composePipe = ComposePipeForFormat(c, frame.outputFormat);
  if (!composePipe) {
    c.status.active = false;
    c.status.state = DlssNrState::UnsupportedFormat;
    snprintf(c.status.statusText, sizeof(c.status.statusText),
             "Unsupported output format (%d)", int(frame.outputFormat));
    return false;
  }
  return RunDlssNrPass(
      c, cmd, s, frame, "Post-DLSS",
      frame.outputImage, frame.outputView, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, false,
      0u, 0u, frame.outW, frame.outH, 0u,
      frame.outputImage, frame.outputView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      composePipe, VK_IMAGE_LAYOUT_GENERAL,
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
}

void DlssNrRecordFinishedInputs(VkCommandBuffer cmd, const DlssNrFrame& frame,
                                VkImageLayout depthLayout, VkImageUsageFlags depthUsage,
                                VkImageLayout mvecLayout, VkImageUsageFlags mvecUsage,
                                uint64_t evalSerial) {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  c.finishedFrame = frame;
  c.finishedEvalSerial = evalSerial;
  c.finishedEvalTick = GetTickCount64();

  if (!c.deviceReady || !cmd || !c.fnCopyImage) return;
  const DlssNrSettings req = LiveDlssNrSettings();
  if (!req.enabled || req.placement != int(DlssNrPlacement::FinishedPicture)) return;

  bool depthCopied = false;
  if (frame.depthImage && frame.depthFormat != VK_FORMAT_UNDEFINED && frame.depthW && frame.depthH &&
      (depthUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && depthLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
    const VkImageAspectFlags dCopyAspect =
        VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencilAspect(frame.depthFormat) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
    if (EnsureSnapshotTex(c, c.finishedDepth, c.finDepthFmt, c.finDepthW, c.finDepthH,
                          frame.depthFormat, frame.depthW, frame.depthH, VK_IMAGE_ASPECT_DEPTH_BIT)) {
      ImageBarrierAspect(c, cmd, frame.depthImage, dCopyAspect, depthLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      ImageBarrierAspect(c, cmd, c.finishedDepth.image, dCopyAspect, c.finishedDepth.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkImageCopy dCopy{};
      dCopy.srcSubresource = {dCopyAspect, 0u, 0u, 1u};
      dCopy.dstSubresource = {dCopyAspect, 0u, 0u, 1u};
      dCopy.extent = {frame.depthW, frame.depthH, 1u};
      c.fnCopyImage(cmd, frame.depthImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    c.finishedDepth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &dCopy);
      ImageBarrierAspect(c, cmd, frame.depthImage, dCopyAspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depthLayout,
                         VK_ACCESS_TRANSFER_READ_BIT,
                         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      ImageBarrierAspect(c, cmd, c.finishedDepth.image, dCopyAspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      c.finishedDepth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
      c.finishedFrame.depthImage = c.finishedDepth.image;
      c.finishedFrame.depthView = c.finishedDepth.view;
      depthCopied = true;
    }
  }

  bool mvecCopied = false;
  if (frame.mvecImage && frame.mvecFormat != VK_FORMAT_UNDEFINED && frame.mvecW && frame.mvecH &&
      (mvecUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && mvecLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
    if (EnsureSnapshotTex(c, c.finishedMvec, c.finMvecFmt, c.finMvecW, c.finMvecH,
                          frame.mvecFormat, frame.mvecW, frame.mvecH, VK_IMAGE_ASPECT_COLOR_BIT)) {
      ImageBarrier(c, cmd, frame.mvecImage, mvecLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      ImageBarrier(c, cmd, c.finishedMvec.image, c.finishedMvec.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkImageCopy mCopy{};
      mCopy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
      mCopy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
      mCopy.extent = {frame.mvecW, frame.mvecH, 1u};
      c.fnCopyImage(cmd, frame.mvecImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    c.finishedMvec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &mCopy);
      ImageBarrier(c, cmd, frame.mvecImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mvecLayout,
                   VK_ACCESS_TRANSFER_READ_BIT,
                   VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      ImageBarrier(c, cmd, c.finishedMvec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      c.finishedMvec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      c.finishedFrame.mvecImage = c.finishedMvec.image;
      c.finishedFrame.mvecView = c.finishedMvec.view;
      mvecCopied = true;
    }
  }

  if (!c.loggedFinishedSnap) {
    c.loggedFinishedSnap = true;
    Log("DLSS 5: Finished Picture inputs depth=%ux%u fmt=%d copied=%d, mv=%ux%u fmt=%d copied=%d",
        frame.depthW, frame.depthH, int(frame.depthFormat), int(depthCopied),
        frame.mvecW, frame.mvecH, int(frame.mvecFormat), int(mvecCopied));
  }
}

bool DlssNrApplyFinishedPicture(VkCommandBuffer cmd, VkImage targetImage, VkImageView targetView,
                                  VkFormat targetFormat, VkImageLayout currentLayout,
                                  uint32_t width, uint32_t height) {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  DlssNrSettings s{};
  const bool countDisabled = (c.activeSettings.placement == int(DlssNrPlacement::FinishedPicture));
  if (!BeginDlssNrFrame(c, s, int(DlssNrPlacement::FinishedPicture), countDisabled)) return false;
  if (!c.deviceReady || !cmd || !targetImage || !width || !height || !c.fnBlitImage) return false;
  if (!c.finishedEvalSerial) return false;
  if (!c.finishedTracker.CanApply(uint64_t(uintptr_t(targetImage)))) return false;
  const ULONGLONG nowTick = GetTickCount64();
  if (c.finishedEvalTick && (nowTick - c.finishedEvalTick) > 1500ull) {
    c.performance.ResetCadence();
    return false;
  }
  if (!c.finishedFrame.depthImage || !c.finishedFrame.depthView || !c.finishedFrame.mvecImage || !c.finishedFrame.mvecView) {
    return false;
  }
  uint32_t modeFlags = 0u;
  if (!IsSupportedFinishedFormat(targetFormat, modeFlags)) {
    c.status.active = false;
    c.status.state = DlssNrState::UnsupportedFormat;
    snprintf(c.status.statusText, sizeof(c.status.statusText),
             "Unsupported swapchain format (%d)", int(targetFormat));
    return false;
  }
  if (!EnsureRuntimeLoaded(c) || !EnsurePipelines(c)) {
    c.failed = c.failed || !c.dllMissing;
    c.status.active = false;
    c.status.failed = c.failed;
    RuntimeErrors::ReportError(RuntimeErrors::Code::DlssNrInitFailed, c.status.statusText, int(c.status.lastError));
    return false;
  }
  const VkImageLayout effectiveCurLayout = (currentLayout == VK_IMAGE_LAYOUT_UNDEFINED)
                                               ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                               : currentLayout;
  VkImageBlit region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
  region.srcOffsets[0] = {0, 0, 0};
  region.srcOffsets[1] = {int32_t(width), int32_t(height), 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
  region.dstOffsets[0] = {0, 0, 0};
  region.dstOffsets[1] = {int32_t(width), int32_t(height), 1};

  uint32_t nw = width, nh = height;
  DlssNrNetworkDimensions(width, height, DlssNrEffectiveScale(s), nw, nh);
  const uint32_t texW = !c.nativeScalingProbedFailed ? width : nw;
  const uint32_t texH = !c.nativeScalingProbedFailed ? height : nh;
  const bool useDirect = CanUseDirectPassthrough(s, modeFlags, width, height, texW, texH) &&
                         c.activeHandle && !DlssNrFeatureSignatureChanged(c.activeSettings, s) &&
                         c.featW == width && c.featH == height &&
                         c.targetW == width && c.targetH == height &&
                         c.targetNetW == texW && c.targetNetH == texH &&
                         c.nrInput.image && c.nrInput.view &&
                         c.nrOutput.image && c.nrOutput.view;

  if (useDirect) {
    ImageBarrier(c, cmd, targetImage, effectiveCurLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_ACCESS_TRANSFER_READ_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    ImageBarrier(c, cmd, c.nrInput.image, c.nrInput.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                 VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    c.fnBlitImage(cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  c.nrInput.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region, VK_FILTER_NEAREST);
    c.nrInput.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

    VkImage directOutImg{};
    const bool ok = RunDlssNrPass(
        c, cmd, s, c.finishedFrame, "Finished Picture",
        c.nrInput.image, c.nrInput.view, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false,
        0u, 0u, width, height, modeFlags,
        c.nrOutput.image, c.nrOutput.view, c.nrOutput.layout,
        c.composePipe16f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, true, &directOutImg);

    if (!ok || !directOutImg) {
      ImageBarrier(c, cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, effectiveCurLayout,
                   VK_ACCESS_TRANSFER_READ_BIT,
                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      return false;
    }

    ImageBarrier(c, cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    c.fnBlitImage(cmd, directOutImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  targetImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region, VK_FILTER_NEAREST);
    ImageBarrier(c, cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, effectiveCurLayout,
                 VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    c.finishedTracker.MarkApplied(uint64_t(uintptr_t(cmd)), uint64_t(uintptr_t(targetImage)));
    (void)targetView;
    return true;
  }

  if (!EnsureAuxTex(c, c.finishedStage, c.finW, c.finH, width, height)) {
    c.failed = true;
    c.status.active = false;
    c.status.failed = true;
    c.status.state = DlssNrState::Failed;
    CopyStatusText(c.status, "Failed to allocate DLSS 5 finished-picture stage");
    return false;
  }

  ImageBarrier(c, cmd, targetImage, effectiveCurLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_ACCESS_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  ImageBarrier(c, cmd, c.finishedStage.image, c.finishedStage.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  c.fnBlitImage(cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                c.finishedStage.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region, VK_FILTER_NEAREST);
  c.finishedStage.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

  const bool ok = RunDlssNrPass(
      c, cmd, s, c.finishedFrame, "Finished Picture",
      c.finishedStage.image, c.finishedStage.view, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, false,
      0u, 0u, width, height, modeFlags,
      c.finishedStage.image, c.finishedStage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      c.composePipe16f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT);

  if (!ok) {
    // The next blit overwrites the entire staging image. Discard its contents.
    c.finishedStage.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    ImageBarrier(c, cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, effectiveCurLayout,
                 VK_ACCESS_TRANSFER_READ_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    return false;
  }

  c.finishedStage.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  ImageBarrier(c, cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  c.fnBlitImage(cmd, c.finishedStage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                targetImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region, VK_FILTER_NEAREST);
  ImageBarrier(c, cmd, targetImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, effectiveCurLayout,
               VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

  c.finishedTracker.MarkApplied(uint64_t(uintptr_t(cmd)), uint64_t(uintptr_t(targetImage)));
  (void)targetView;
  return true;
}

void DlssNrFinishedImageAcquired(VkImage image) {
  if (!image) return;
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  c.finishedTracker.OnImageAcquired(uint64_t(uintptr_t(image)));
}

void DlssNrFinishedExecuteCommands(VkCommandBuffer primary, uint32_t count, const VkCommandBuffer* secondary) {
  if (!primary || !count || !secondary) return;
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  if (c.finishedTracker.pendingCmdImages.empty()) return;
  uint64_t ids[64]{};
  if (count <= 64u) {
    for (uint32_t i = 0; i < count; ++i) ids[i] = uint64_t(uintptr_t(secondary[i]));
    c.finishedTracker.OnExecuteCommands(uint64_t(uintptr_t(primary)), count, ids);
  } else {
    std::vector<uint64_t> dyn(count);
    for (uint32_t i = 0; i < count; ++i) dyn[i] = uint64_t(uintptr_t(secondary[i]));
    c.finishedTracker.OnExecuteCommands(uint64_t(uintptr_t(primary)), count, dyn.data());
  }
}

void DlssNrFinishedOnSubmit(uint32_t count, const VkCommandBuffer* cmds) {
  if (!count || !cmds) return;
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  if (c.finishedTracker.pendingCmdImages.empty()) return;
  uint64_t ids[64]{};
  if (count <= 64u) {
    for (uint32_t i = 0; i < count; ++i) ids[i] = uint64_t(uintptr_t(cmds[i]));
    c.finishedTracker.OnSubmit(count, ids);
  } else {
    std::vector<uint64_t> dyn(count);
    for (uint32_t i = 0; i < count; ++i) dyn[i] = uint64_t(uintptr_t(cmds[i]));
    c.finishedTracker.OnSubmit(count, dyn.data());
  }
}

void DlssNrFinishedForgetCommand(VkCommandBuffer cmd) {
  if (!cmd) return;
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  if (c.finishedTracker.pendingCmdImages.empty()) return;
  c.finishedTracker.OnForgetCommand(uint64_t(uintptr_t(cmd)));
}

void DlssNrFinishedResetImages() {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  c.finishedTracker.Reset();
}

bool DlssNrFinishedNeedsPresentFallback(VkImage targetImage) {
  if (!targetImage) return false;
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  if (!c.deviceReady || !c.fnBlitImage || !c.finishedEvalSerial) return false;
  if (!c.finishedFrame.depthImage || !c.finishedFrame.depthView ||
      !c.finishedFrame.mvecImage || !c.finishedFrame.mvecView) {
    return false;
  }
  const DlssNrSettings req = LiveDlssNrSettings();
  if (!req.enabled || req.placement != int(DlssNrPlacement::FinishedPicture) ||
      c.performance.Paused() || IsOptiScalerLoadedInProcess()) {
    return false;
  }
  if (req.beforeAfterMode && Rt().dlssNrTempBypass.load(std::memory_order_relaxed)) {
    return false;
  }
  if (!c.finishedTracker.CanApply(uint64_t(uintptr_t(targetImage)))) return false;
  const ULONGLONG nowTick = GetTickCount64();
  if (c.finishedEvalTick && (nowTick - c.finishedEvalTick) > 1500ull) return false;
  return true;
}

bool DlssNrFinishedPictureWanted() {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  if (!c.deviceReady) return false;
  if (!IsOptiScalerLoadedInProcess()) return true;
  const DlssNrSettings s = ClampDlssNrSettings(LiveDlssNrSettings());
  return s.enabled && s.placement == int(DlssNrPlacement::FinishedPicture);
}

void DlssNrShutdown() {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  if (c.device && c.fnDeviceWaitIdle) {
    c.fnDeviceWaitIdle(c.device);
  }
  ReleaseNrFeature(c);
  DestroyGpuTex(c, c.origBackup);
  DestroyGpuTex(c, c.nrInput);
  DestroyGpuTex(c, c.nrOutput);
  DestroyGpuTex(c, c.nrMid);
  DestroyGpuTex(c, c.preColorOut);
  DestroyGpuTex(c, c.finishedStage);
  DestroyGpuTex(c, c.finishedDepth);
  DestroyGpuTex(c, c.finishedMvec);
  c.midW = c.midH = c.preW = c.preH = c.finW = c.finH = 0;
  c.finDepthFmt = VK_FORMAT_UNDEFINED;
  c.finDepthW = c.finDepthH = 0;
  c.finMvecFmt = VK_FORMAT_UNDEFINED;
  c.finMvecW = c.finMvecH = 0;
  c.finishedFrame = {};
  c.finishedTracker.Reset();
  c.finishedEvalSerial = 0;
  c.finishedEvalTick = 0;
  c.loggedFinishedSnap = false;
  DestroyPipelinesAndBuffer(c);

  if (c.ngxInitialized && c.fnShutdown && c.device) {
    c.fnShutdown(c.device);
    c.ngxInitialized = false;
  }
  if (c.params) {
    delete c.params;
    c.params = nullptr;
  }
  if (c.evalParams) {
    delete c.evalParams;
    c.evalParams = nullptr;
  }
  if (c.fnUnload) {
    c.fnUnload();
    c.fnUnload = nullptr;
  }
  if (c.bridgeMod) {
    FreeLibrary(c.bridgeMod);
    c.bridgeMod = nullptr;
  }
  c.deviceReady = false;
  c.device = VK_NULL_HANDLE;
  c.nativeScalingActive = false;
  c.nativeScalingProbedFailed = false;
  c.status.active = false;
  c.status.state = DlssNrState::Disabled;
  CopyStatusText(c.status, "Shutdown");
}

DlssNrStatus GetDlssNrStatus() {
  auto& c = Ctx();
  std::lock_guard<std::mutex> guard(c.lock);
  return c.status;
}

bool DlssNrDllPresent() {
  static ULONGLONG lastCheckTick = 0;
  static bool cachedPresent = false;
  const ULONGLONG now = GetTickCount64();
  if (lastCheckTick == 0 || (now - lastCheckTick) >= 2000ull) {
    lastCheckTick = now;
    const std::wstring base = GetBaseFolder();
    cachedPresent = FileExists(base + L"RDR2VulkanFG\\DLSSNR\\nvngx_dlssnr.dll") ||
                    FileExists(base + L"nvngx_dlssnr.dll");
  }
  return cachedPresent;
}

} // namespace fgvk
