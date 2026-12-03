#include <windows.h>
#include <cstdint>

namespace {
HMODULE g_nrModule{};

using FnInitExt2 = uint32_t(__cdecl*)(uint64_t, const wchar_t*, void*, void*, void*, void*, void*, uint32_t, const void*);
using FnInitExt = uint32_t(__cdecl*)(uint64_t, const wchar_t*, void*, void*, uint32_t, const void*);
using FnPopulate = uint32_t(__cdecl*)(void*);
using FnCreate1 = uint32_t(__cdecl*)(void*, void*, uint32_t, void*, void**);
using FnCreate = uint32_t(__cdecl*)(void*, uint32_t, void*, void**);
using FnEvaluate = uint32_t(__cdecl*)(void*, const void*, const void*, void*);
using FnRelease = uint32_t(__cdecl*)(void*);
using FnShutdown1 = uint32_t(__cdecl*)(void*);
using FnShutdown = uint32_t(__cdecl*)();

FnInitExt2 p_InitExt2{};
FnInitExt p_InitExt{};
FnPopulate p_Populate{};
FnCreate1 p_Create1{};
FnCreate p_Create{};
FnEvaluate p_Evaluate{};
FnRelease p_Release{};
FnShutdown1 p_Shutdown1{};
FnShutdown p_Shutdown{};

void ClearProcs() {
  p_InitExt2 = nullptr;
  p_InitExt = nullptr;
  p_Populate = nullptr;
  p_Create1 = nullptr;
  p_Create = nullptr;
  p_Evaluate = nullptr;
  p_Release = nullptr;
  p_Shutdown1 = nullptr;
  p_Shutdown = nullptr;
}
volatile uint32_t g_noTailCallSink = 0;
} // namespace

extern "C" {

__declspec(dllexport) int __cdecl fgvk_dlssnr_load(const wchar_t* dllPath) {
  if (g_nrModule) {
    if (p_Evaluate && p_Release && (p_Create1 || p_Create) && (p_InitExt2 || p_InitExt)) return 1;
    ClearProcs();
    FreeLibrary(g_nrModule);
    g_nrModule = nullptr;
  }
  if (!dllPath || !dllPath[0]) return 0;
  HMODULE m = LoadLibraryExW(dllPath, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!m) m = LoadLibraryW(dllPath);
  if (!m) return 0;

  p_InitExt2 = reinterpret_cast<FnInitExt2>(GetProcAddress(m, "NVSDK_NGX_VULKAN_Init_Ext2"));
  p_InitExt = reinterpret_cast<FnInitExt>(GetProcAddress(m, "NVSDK_NGX_VULKAN_Init_Ext"));
  p_Populate = reinterpret_cast<FnPopulate>(GetProcAddress(m, "NVSDK_NGX_VULKAN_PopulateParameters_Impl"));
  p_Create1 = reinterpret_cast<FnCreate1>(GetProcAddress(m, "NVSDK_NGX_VULKAN_CreateFeature1"));
  p_Create = reinterpret_cast<FnCreate>(GetProcAddress(m, "NVSDK_NGX_VULKAN_CreateFeature"));
  p_Evaluate = reinterpret_cast<FnEvaluate>(GetProcAddress(m, "NVSDK_NGX_VULKAN_EvaluateFeature"));
  p_Release = reinterpret_cast<FnRelease>(GetProcAddress(m, "NVSDK_NGX_VULKAN_ReleaseFeature"));
  p_Shutdown1 = reinterpret_cast<FnShutdown1>(GetProcAddress(m, "NVSDK_NGX_VULKAN_Shutdown1"));
  p_Shutdown = reinterpret_cast<FnShutdown>(GetProcAddress(m, "NVSDK_NGX_VULKAN_Shutdown"));

  const bool hasInit = p_InitExt2 || p_InitExt;
  const bool hasCreate = p_Create1 || p_Create;
  const bool hasShutdown = p_Shutdown1 || p_Shutdown;
  if (!hasInit || !hasCreate || !p_Evaluate || !p_Release || !hasShutdown) {
    ClearProcs();
    FreeLibrary(m);
    return 0;
  }
  g_nrModule = m;
  return 1;
}

__declspec(dllexport) uint32_t __cdecl fgvk_dlssnr_init(
    uint64_t appId, const wchar_t* dataPath, void* instance, void* physicalDevice,
    void* device, void* gipa, void* gdpa, uint32_t sdkVer, const void* commonInfo) {
  volatile uint32_t res = 0xBAD00001u;
  if (p_InitExt2) res = p_InitExt2(appId, dataPath, instance, physicalDevice, device, gipa, gdpa, sdkVer, commonInfo);
  else if (p_InitExt) res = p_InitExt(appId, dataPath, instance, physicalDevice, sdkVer, commonInfo);
  g_noTailCallSink = res;
  return res;
}

__declspec(dllexport) uint32_t __cdecl fgvk_dlssnr_populate(void* params) {
  volatile uint32_t res = 0x1u;
  if (p_Populate) res = p_Populate(params);
  g_noTailCallSink = res;
  return res;
}

__declspec(dllexport) uint32_t __cdecl fgvk_dlssnr_create(
    void* device, void* cmd, uint32_t featureId, void* params, void** outHandle) {
  volatile uint32_t res = 0xBAD00001u;
  if (p_Create1 && device) res = p_Create1(device, cmd, featureId, params, outHandle);
  else if (p_Create) res = p_Create(cmd, featureId, params, outHandle);
  g_noTailCallSink = res;
  return res;
}

__declspec(dllexport) uint32_t __cdecl fgvk_dlssnr_evaluate(
    void* cmd, const void* handle, const void* params, void* cb) {
  volatile uint32_t res = 0xBAD00001u;
  if (p_Evaluate) res = p_Evaluate(cmd, handle, params, cb);
  g_noTailCallSink = res;
  return res;
}

__declspec(dllexport) uint32_t __cdecl fgvk_dlssnr_release(void* handle) {
  volatile uint32_t res = 0xBAD00001u;
  if (p_Release) res = p_Release(handle);
  g_noTailCallSink = res;
  return res;
}

__declspec(dllexport) uint32_t __cdecl fgvk_dlssnr_shutdown(void* device) {
  volatile uint32_t res = 0xBAD00001u;
  if (p_Shutdown1 && device) res = p_Shutdown1(device);
  else if (p_Shutdown) res = p_Shutdown();
  g_noTailCallSink = res;
  return res;
}

__declspec(dllexport) void __cdecl fgvk_dlssnr_unload() {
  ClearProcs();
  if (g_nrModule) {
    FreeLibrary(g_nrModule);
    g_nrModule = nullptr;
  }
}

} // extern "C"

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h);
  return TRUE;
}
