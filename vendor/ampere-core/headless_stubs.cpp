#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "single_module.h"
#include "single_overlay.h"
#include "overlay_application_imports.h"
#include "caller_scoped_import.h"
#include "gpu_name_override.h"
#include "optiscaler_menu_tab.h"
#include "dlssg_preset.h"
#include "dlss5.h"
#include "dlss5_d3d11.h"
#include "dlss5_vulkan.h"
#include "xess/sdk_pacing.h"
#include "xess/cuda/cuda_route.h"
#include "xess/d3d12_host.h"
#include "xess/vulkan/vk_host.h"
#include "xess/vulkan/vk_provider.h"
#include "xess/ngx_provider.h"
#include "xess/xess_mod.h"

namespace {
HMODULE gSelfModule = nullptr;
}

namespace single_module {
HMODULE Self() noexcept { return gSelfModule; }
void Log(const wchar_t*) noexcept {}
void DrainLog(void (*)(const wchar_t*)) noexcept {}
}

namespace single_overlay {
void BeforeStreamlineInit(const void*) noexcept {}
FARPROC ResolveProc(HMODULE, LPCSTR, FARPROC original) noexcept { return original; }
bool OwnsInterface(void*) noexcept { return false; }
bool WrapUpgradedInterface(void**) noexcept { return false; }
void DescribeInterface(void*, wchar_t* text, size_t count) noexcept { if (text && count) text[0] = L'\0'; }
namespace application_imports {
void ArmModule(HMODULE) noexcept {}
}
}

namespace caller_scoped_import {
bool Eligible(HMODULE, void**, void*, const char*) noexcept { return false; }
bool Prepare(HMODULE, void**, void*, void*, const char*, void*&) noexcept { return false; }
bool Activate(void*, void*) noexcept { return false; }
}

namespace gpu_name_override {
void ArmFromSettings() noexcept {}
}

namespace standalone_ui {
void DrawOptiScalerTab(const OptiPluginApi&) {}
}

namespace dlss5 {
void Configure(Settings) noexcept {}
void SetLogCallback(LogCallback) noexcept {}
dlss_sr::CreateKeys ReadCreate(const NVSDK_NGX_Parameter*) noexcept { return {}; }
void GameCreated(size_t, const NVSDK_NGX_Handle*, const dlss_sr::CreateKeys&) noexcept {}
bool Owns(size_t, const NVSDK_NGX_Handle*) noexcept { return false; }
void ForeignCreated(const void*, HMODULE) noexcept {}
Substitution BeforeEvaluate(size_t, const Api&, ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, uint64_t) noexcept { return {}; }
void AfterEvaluate(size_t, const Api&, ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, NVSDK_NGX_Result, const Substitution&, uint64_t) noexcept {}
void BeforeRelease(size_t, const NVSDK_NGX_Handle*) noexcept {}
void AfterRelease(size_t, const NVSDK_NGX_Handle*, NVSDK_NGX_Result) noexcept {}
bool BlockHudless() noexcept { return false; }
Snapshot Read() noexcept { return {}; }
bool Offered() noexcept { return false; }
namespace d3d11 {
void GameCreated(const NVSDK_NGX_Handle*, const dlss_sr::CreateKeys&) noexcept {}
void UntrackedCreate() noexcept {}
NVSDK_NGX_Result Evaluate(const Api& api, ID3D11DeviceContext* ctx, const NVSDK_NGX_Handle* h, const NVSDK_NGX_Parameter* p, PFN_NVSDK_NGX_ProgressCallback cb) noexcept {
    return api.evaluate ? api.evaluate(ctx, h, p, cb) : NVSDK_NGX_Result_Fail;
}
bool BeforeRelease(const NVSDK_NGX_Handle*) noexcept { return false; }
void AfterRelease(const NVSDK_NGX_Handle*, NVSDK_NGX_Result, bool) noexcept {}
}
namespace vulkan {
void ObserveInit(void*, void*, void*) noexcept {}
void GameCreated(size_t, const NVSDK_NGX_Handle*, const dlss_sr::CreateKeys&, void*) noexcept {}
void AfterEvaluate(size_t, const Api&, void*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, NVSDK_NGX_Result) noexcept {}
void BeforeRelease(size_t, const NVSDK_NGX_Handle*) noexcept {}
void AfterRelease(size_t, const NVSDK_NGX_Handle*, NVSDK_NGX_Result) noexcept {}
}
}

namespace sdk_pacing {
void SetLatencyPacing(uint32_t) noexcept {}
HostSleepScope::HostSleepScope(HostSleepSource s) noexcept : source_(s) {}
HostSleepScope::~HostSleepScope() = default;
void HostSleepPoint() noexcept {}
LatencyPacingSnapshot ReadLatencyPacing() noexcept { return {}; }
}

namespace xefg_cuda {
Status Snapshot() noexcept { return {}; }
}

namespace xess_d3d12 {
void Configure(bool, uint32_t) noexcept {}
bool Ready() noexcept { return false; }
void SetFpsLimit(uint32_t) noexcept {}
void SetDynamic(bool, uint32_t, int, bool, bool) noexcept {}
void DlssgApplied(bool) noexcept {}
bool DlssgReleaseWanted() noexcept { return false; }
bool ReplacesFrameGeneration() noexcept { return false; }
void GameFrameGeneration(bool) noexcept {}
void StreamlineTags(uint32_t, bool, uint32_t, const sl::ResourceTag*, uint32_t, void*) noexcept {}
void StreamlineConstants(const sl::Constants&, uint32_t, uint32_t) noexcept {}
void LatencyMarker(uint32_t, uint32_t) noexcept {}
void LatencySleep(uint32_t, bool) noexcept {}
bool ReplacesReflexSleep() noexcept { return false; }
void CaptureDlssEvaluate(ID3D12GraphicsCommandList*, const NVSDK_NGX_Parameter*) noexcept {}
void DiscoverUpscalers() noexcept {}
Snapshot ReadSnapshot() noexcept { return {}; }
}

namespace xess_vulkan {
void Configure(bool, bool, uint32_t) noexcept {}
void SetStandaloneFpsLimit(uint32_t) noexcept {}
void SetStandaloneDynamic(bool, uint32_t, int, bool, bool) noexcept {}
void SetGameFrameGeneration(bool) noexcept {}
bool ReplacesFrameGeneration() noexcept { return false; }
bool CaptureDlssEvaluate(void*, const NVSDK_NGX_Parameter*) noexcept { return false; }
Snapshot ReadSnapshot() noexcept { return {}; }
}

namespace xess_vulkan_provider {
bool ShimInstalled() noexcept { return false; }
}

namespace ngx_provider {
bool Offered() noexcept { return false; }
}

namespace xess_mod {
void InitializeOutsideLoaderLock() noexcept {}
bool InstallImports(HMODULE) noexcept { return false; }
void DiscoverSdkModules() noexcept {}
std::shared_ptr<const Snapshot> ReadSnapshot() noexcept { return {}; }
void ConfigureModel(uint32_t, uint32_t) noexcept {}
void SetStandaloneFlipQueue(uint32_t) noexcept {}
bool Active() noexcept { return false; }
}

extern "C" __declspec(dllexport) BOOL WINAPI MfgUnlockPresetSnapshot(
    uint32_t* requested, uint32_t* latched, uint32_t* observed, uint64_t* reads)
{
    const auto s = dlssg_preset::ReadSnapshot(nullptr);
    if (requested) *requested = s.requested;
    if (latched) *latched = s.latched;
    if (observed) *observed = s.observedPresetValid ? s.observedPreset : 0u;
    if (reads) *reads = s.providerReads + s.cachedReaderReads;
    return TRUE;
}

extern "C" __declspec(dllexport) BOOL WINAPI MfgUnlockSetPreset(uint32_t preset)
{
    return dlssg_preset::SetRequested(preset) ? TRUE : FALSE;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
        gSelfModule = instance;
    return MfgUnlockCoreEntry(instance, reason, reserved);
}
