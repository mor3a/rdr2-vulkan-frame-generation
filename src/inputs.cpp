// Experimental DLSS-G input pipeline: capture the game's DLSS-SR EvaluateFeature for depth/mvec/jitter, tag
// preserve Depth/MotionVectors and leave the early SR HUD-less color off by default, push
// sl::Constants (synthetic perspective, identity reprojection - also his recipe), and run the
// PCL/Reflex marker ladder across the eval thread and the present thread on ONE frame token per
// frame (see the frame-token section below for why, and how the two threads hand it over).
// Full Vulkan resource descriptions are mandatory (an undefined format aborts inside SL).
#include "inputs.h"
#include "dlss_activity.h"
#include "frame_association.h"
#include "frame_history.h"
#include "input_capture.h"
#include "render_reprojection.h"
#include "mvecscale.h"
#include "log.h"
#include "slboot.h"
#include "vkhooks.h"
#include "config.h"
#include "upscale_scale.h"
#include "gpu_guard.h"
#include "xess_provider.h"
#include "fsr_native.h"
#include "anr_provider.h"
#include "dlss_nr.h"
#include "hud_capture.h"
#include <windows.h>
#include <intrin.h>
#include <detours.h>
#include <sl.h>
#include <sl_consts.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <cstring>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include "input_contract.h"
#include "resource_state.h"
#include "fsr2_abi.h"
#include "rdr_camera.h"
#include "camera_frame.h"
#include "neutral_camera.h"
#include "low_fps_stability.h"
#include "runtime_errors.h"
#include "native_restart.h"
#include "sr_transition.h"
#include "native_hud.h"
#include "fg_preset.h"
#include "frame_probe.h"
#include "ffx_upscaler.h"
#include "ngx_standin.h"
#include "dlss_nr.h"
#include <vector>
#include <cstdio>
#include <cstddef>

// ---- minimal NGX surface (no vendored NGX SDK; layouts match the driver ABI) ----------
typedef int NVSDK_NGX_Result;
static const NVSDK_NGX_Result NGX_Success = 0x1;
struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;
typedef void (*PFN_NVSDK_NGX_ProgressCallback_C)(float, bool*);
typedef NVSDK_NGX_Result (__cdecl *PFN_NgxGetVoidPointer)(NVSDK_NGX_Parameter*, const char*, void**);
typedef NVSDK_NGX_Result (__cdecl *PFN_NgxGetF)(NVSDK_NGX_Parameter*, const char*, float*);
typedef NVSDK_NGX_Result (__cdecl *PFN_NgxGetUI)(NVSDK_NGX_Parameter*, const char*, unsigned int*);
typedef NVSDK_NGX_Result (__cdecl *PFN_NgxGetI)(NVSDK_NGX_Parameter*, const char*, int*);
// NVSDK_NGX_DLSS_Feature_Flags (nvsdk_ngx_defs.h) - read from the game's own DLSS-SR create call
enum : int { kNgxFlagIsHDR=1<<0, kNgxFlagMVLowRes=1<<1, kNgxFlagMVJittered=1<<2, kNgxFlagDepthInverted=1<<3,
             kNgxFlagDoSharpening=1<<4, kNgxFlagAutoExposure=1<<5, kNgxFlagAlphaUpscaling=1<<6 };
typedef NVSDK_NGX_Result (__cdecl *PFN_NgxEvaluateFeature)(VkCommandBuffer, const NVSDK_NGX_Handle*,
    const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback_C);

struct NVSDK_NGX_ImageViewInfo_VK {
  VkImageView ImageView; VkImage Image; VkImageSubresourceRange SubresourceRange;
  VkFormat Format; unsigned int Width; unsigned int Height;
};
struct NVSDK_NGX_BufferInfo_VK { VkBuffer Buffer; unsigned int SizeInBytes; };
struct NVSDK_NGX_Resource_VK {
  union { NVSDK_NGX_ImageViewInfo_VK ImageViewInfo; NVSDK_NGX_BufferInfo_VK BufferInfo; } Resource;
  int Type; bool ReadWrite;
};

namespace fgvk {
static std::atomic<bool> inputErrors[RuntimeErrors::Capacity]{};
static void InputError(RuntimeErrors::Code code,const char* detail,int native=0){RuntimeErrors::ReportError(code,detail,native);if(!inputErrors[(unsigned)code].exchange(true))Log("%s %s native=%d",RuntimeErrors::CodeId(code),detail,native);}
static void InputRecovered(RuntimeErrors::Code code){RuntimeErrors::ClearError(code);if(inputErrors[(unsigned)code].exchange(false))Log("%s recovered",RuntimeErrors::CodeId(code));}

// ---- state ----------------------------------------------------------------------------
static PFN_NgxEvaluateFeature o_NgxEvaluate{};
typedef NVSDK_NGX_Result (__cdecl *PFN_NgxCreateFeature)(VkCommandBuffer, unsigned int /*featureId*/,
    NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
static PFN_NgxCreateFeature o_NgxCreateFeature{};
static PFN_NgxGetVoidPointer p_GetVoidPointer{};
static PFN_NgxGetF p_GetF{};
static PFN_NgxGetUI p_GetUI{};
static PFN_NgxGetI p_GetI{};
// The driver exports Create/Evaluate but no C Parameter_Get entry points.
// MSVC ABI reverses this overloaded Get group: void/D3D12/D3D11/I/UI/D/F/ULL.
// Slots verified with a Windows-MSVC-targeted compiler against the SDK declaration.
template<class T>static NVSDK_NGX_Result VirtualGet(NVSDK_NGX_Parameter* p,const char* name,T* out,unsigned slot){
  if(!p||!out)return (int)0xbad00005;
  auto table=*reinterpret_cast<void***>(p);
  using Getter=NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter*,const char*,T*);
  return reinterpret_cast<Getter>(table[slot])(p,name,out);
}
static NVSDK_NGX_Result GetVirtualVoid(NVSDK_NGX_Parameter* p,const char* n,void** v){return VirtualGet(p,n,v,8);}
static NVSDK_NGX_Result GetVirtualF(NVSDK_NGX_Parameter* p,const char* n,float* v){return VirtualGet(p,n,v,14);}
static NVSDK_NGX_Result GetVirtualUI(NVSDK_NGX_Parameter* p,const char* n,unsigned int* v){return VirtualGet(p,n,v,12);}
static NVSDK_NGX_Result GetVirtualI(NVSDK_NGX_Parameter* p,const char* n,int* v){return VirtualGet(p,n,v,11);}
// MSVC overload slots from nvsdk_ngx_params.h, paired with the getters above.
static void SetVirtualPtr(NVSDK_NGX_Parameter* p,const char* n,void* v){
  using Setter=void(__cdecl*)(NVSDK_NGX_Parameter*,const char*,void*);
  reinterpret_cast<Setter>((*reinterpret_cast<void***>(p))[0])(p,n,v);
}
static void SetVirtualI(NVSDK_NGX_Parameter* p,const char* n,int v){
  using Setter=void(__cdecl*)(NVSDK_NGX_Parameter*,const char*,int);
  reinterpret_cast<Setter>((*reinterpret_cast<void***>(p))[3])(p,n,v);
}
static void SetVirtualF(NVSDK_NGX_Parameter* p,const char* n,float v){
  using Setter=void(__cdecl*)(NVSDK_NGX_Parameter*,const char*,float);
  reinterpret_cast<Setter>((*reinterpret_cast<void***>(p))[6])(p,n,v);
}
using CreateFeature1=NVSDK_NGX_Result(__cdecl*)(VkDevice,VkCommandBuffer,unsigned int,NVSDK_NGX_Parameter*,NVSDK_NGX_Handle**);
static CreateFeature1 originalCreateFeature1{};
using ReleaseFeature=NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Handle*);
static ReleaseFeature o_NgxRelease{};
static HMODULE g_ngxModule{};
using GetProcFn=FARPROC (WINAPI*)(HMODULE,LPCSTR);
static GetProcFn g_realGetProc=nullptr;
static void SetVirtualUI(NVSDK_NGX_Parameter* p,const char* n,unsigned v){
  using Setter=void(__cdecl*)(NVSDK_NGX_Parameter*,const char*,unsigned);
  reinterpret_cast<Setter>((*reinterpret_cast<void***>(p))[4])(p,n,v);
}
static std::mutex g_featureMutex;
// The game keeps its original handle. A preset change swaps the handle behind it.
struct SrCreateValues {unsigned width=0,height=0,outWidth=0,outHeight=0,creationMask=1,visibilityMask=1;int perfQuality=0,rtx=0,subrects=0;};
struct SrFeature {int flags;uint64_t generation;NVSDK_NGX_Handle* active;SrCreateValues create;VkDevice device;unsigned preset;};
static std::unordered_map<const NVSDK_NGX_Handle*,SrFeature> g_srFeatures;
static uint64_t g_srGeneration=0;
// In-flight frames can still reference a replaced feature, so it outlives the swap.
struct RetiredSrFeature {NVSDK_NGX_Handle* handle;uint32_t age;};
static std::vector<RetiredSrFeature> g_srRetired;
static constexpr uint32_t kSrRetireEvaluations=8;
static std::atomic<unsigned> g_srPresetRequested{0},g_srPresetApplied{0};
static std::atomic<bool> g_srPresetLoaded{false},g_srPresetFailed{false},g_srPresetActive{false};
static unsigned WantedSrPreset(){
  if(!g_srPresetLoaded.exchange(true))g_srPresetRequested=unsigned(ReadDLSSPreset());
  return g_srPresetRequested.load();
}
void RequestSrPreset(unsigned preset){g_srPresetLoaded=true;g_srPresetFailed=false;g_srPresetRequested=preset;}
SrPresetStatus GetSrPresetStatus(){return {WantedSrPreset(),g_srPresetApplied.load(),g_srPresetActive.load(),g_srPresetFailed.load()};}
static void SetSrPresetHints(NVSDK_NGX_Parameter* params,unsigned preset){
  for(const char* key:{"DLSS.Hint.Render.Preset.DLAA","DLSS.Hint.Render.Preset.Quality","DLSS.Hint.Render.Preset.Balanced","DLSS.Hint.Render.Preset.Performance","DLSS.Hint.Render.Preset.UltraPerformance","DLSS.Hint.Render.Preset.UltraQuality"})SetVirtualUI(params,key,preset);
}
static SrTransition g_srTransition; // protected by g_srMutex
static std::atomic<int> g_srCreateFlags{-1};   // the game's DLSS-SR feature flags (-1 = not seen yet)
static bool g_hooked=false; static int g_probeDelay=0;
static bool g_logHookLive=false, g_logFirstInputs=false, g_logTagFail=false, g_logConstFail=false,
            g_logHudTag=false, g_logTokenShift=false, g_logSubmitOk=false;

struct FrameInputs {
  int featureFlags=-1;
  bool valid=false;
  VkImage depthImage{}, mvecImage{};
  VkImageView depthView{}, mvecView{};
  VkFormat depthFormat{}, mvecFormat{};
  VkImageAspectFlags depthAspect{},mvecAspect{};
  uint32_t depthW=0, depthH=0, mvecW=0, mvecH=0;
  uint32_t renderW=0,renderH=0,activeMvW=0,activeMvH=0,depthX=0,depthY=0,mvecX=0,mvecY=0;
  float jitterX=0, jitterY=0, mvScaleX=0, mvScaleY=0;
  unsigned int reset=0;
};
static std::mutex g_srMutex;
static inline double NowMs(){ static const double factor=[](){LARGE_INTEGER f{};QueryPerformanceFrequency(&f);return 1000.0/double(f.QuadPart);}();LARGE_INTEGER c{};QueryPerformanceCounter(&c);return double(c.QuadPart)*factor; }
static double g_maxTagMs=0, g_maxConstMs=0, g_maxHudMs=0, g_lastEvalMs=0, g_maxGapMs=0, g_maxSleepMs=0; static uint32_t g_evalN=0;
struct PreparedFrame { uint32_t index=0; bool ready=false; };

// ---- frame token lifecycle ------------------------------------------------------------
// ONE token per frame, shared by the marker ladder, the tags and the constants. Verified in
// the SL 2.12 source: slGetNewFrameToken(nullptr) advances a global counter on EVERY call, and
// sl.reflex publishes the ePresentStart marker's index as latency.markerPresentFrame - the
// index DLSS-G uses at present time to look up that frame's tags+constants (sl.common's
// frame-based tag store has no fallback). The old "+1 shift" dates from calling the token
// function twice per frame; with one call it made every present consume the PREVIOUS frame's
// inputs (sl.log: "Unable to find 'common' constants for frame 1 ... using last set for frame 2").
//
// Evaluate and present can run on different workers. Select inputs through GPU
// submission dependencies, not CPU arrival order. NVIDIA owns token handles;
// explicit indices and use-time checks also cover handle reuse during loading.
static DlssActivity dlssActivity;
static std::atomic<float> g_evalFrameMsEma{16.67f};
static std::atomic<bool> g_lowFpsCameraActive{false};
static std::atomic<bool> g_evalSeen{false};     // DLSS-SR filed tags+constants since the last present
static std::atomic<uint32_t> g_evalTid{0};
// Reflex sleep is REQUIRED by the Reflex checklist regardless of mode; it was dropped earlier on
// the (wrong) belief that BG3 drives Reflex natively - bg3.exe has no Reflex integration at all.
// fgvk.ini ReflexSleep=0 is the kill switch if the driver's pacing misbehaves.
#define kReflexSleep (Cfg().reflexSleep)

struct FrameSlot { sl::FrameToken* tok=nullptr; uint32_t index=0; bool submitted=false; bool simStarted=false; bool midMarkers=false; bool presenting=false; bool recording=false; sl::Constants constants{}; bool haveConstants=false; uint32_t taggedIndex=0,constantsIndex=0; };
static FrameHistory g_history;
static FrameHistory::Decision g_presentDecision{};
static uint32_t g_nextFrameIndex=1;
static FrameSlot g_loadingPresent{};
static uint32_t g_presentIndex=0;
static bool g_presentHasInputs=false;
static bool g_presentQueued=false;
static bool g_presentReady=false;
static bool g_presentMarkersSent=false;
// Every actual present advances Reflex, including loading/cutscene frames.
// A producer still recording an older token must never rewind that timeline.
static uint32_t g_lastMarkerIndex=0;
static FrameAssociation g_association;
static std::mutex g_associationMutex;
static std::mutex g_qMutex;                       // guards the ring below (eval thread vs present thread)
static const uint32_t kQCap = 4;
static FrameSlot g_q[kQCap]; static uint32_t g_qHead=0, g_qCount=0;   // head = next to present
static FrameSlot* QFront(){ return g_qCount ? &g_q[g_qHead] : nullptr; }
static FrameSlot* QBack(){ return g_qCount ? &g_q[(g_qHead+g_qCount-1)%kQCap] : nullptr; }
static FrameSlot* QFind(uint32_t index){ for(uint32_t i=0;i<g_qCount;i++){ FrameSlot& s=g_q[(g_qHead+i)%kQCap]; if(s.index==index) return &s; } return nullptr; }
static void QRemove(uint32_t index){
  CommitFrameCamera(index,false);CancelRenderReprojection(index);
  for(uint32_t i=0;i<g_qCount;++i)if(g_q[(g_qHead+i)%kQCap].index==index){
    for(uint32_t j=i;j+1<g_qCount;++j)g_q[(g_qHead+j)%kQCap]=g_q[(g_qHead+j+1)%kQCap];
    --g_qCount;return;
  }
}
static void QPop(){ if(g_qCount){CommitFrameCamera(g_q[g_qHead].index,false);CancelRenderReprojection(g_q[g_qHead].index); g_qHead=(g_qHead+1)%kQCap; g_qCount--; } }
// All token allocation and SDK calls using queued tokens hold g_qMutex.
static bool TokenMatches(const FrameSlot& s){
  if(s.tok && s.index && (uint32_t)*s.tok==s.index)return true;
  char detail[192];snprintf(detail,sizeof(detail),"slot=%u SDK=%u tags=%u constants=%u; stale frame token rejected",s.index,s.tok?(uint32_t)*s.tok:0,s.taggedIndex,s.constantsIndex);
  InputError(RuntimeErrors::Code::FrameIndex,detail);
  g_history.Invalidate(FrameHistory::IndexMismatch);
  return false;
}
static bool NewFrameSlot(FrameSlot& slot){
  auto& fns=GetSlFns();sl::FrameToken* token=nullptr;
  if(!fns.getNewFrameToken || !g_nextFrameIndex)return false;
  const uint32_t index=g_nextFrameIndex++;
  const auto result=fns.getNewFrameToken(token,&index);
  if(result!=sl::Result::eOk || !token){
    InputError(RuntimeErrors::Code::FrameIndex,"NVIDIA frame token allocation failed.",(int)result);
    g_history.Invalidate(FrameHistory::IndexMismatch);return false;
  }
  slot=FrameSlot{};slot.tok=token;slot.index=index;
  return TokenMatches(slot);
}
// New SL frame token (advances SL's counter) pushed as the newest slot; drops the oldest if the
// evals are outrunning the presents (would mean two DLSS-SR evaluates per presented frame).
static FrameSlot* QPushNew(){
  if(g_qCount>=3 && (QFront()->presenting || QFront()->recording))return nullptr;
  FrameSlot fresh{};if(!NewFrameSlot(fresh))return nullptr;
  if(g_qCount>=3){ static bool l=false; if(!l){ l=true; Log("frame token queue full - evals outrunning presents, dropping oldest frame %u", g_q[g_qHead].index); } QPop();g_history.Invalidate(FrameHistory::QueueDrop); }
  FrameSlot& s = g_q[(g_qHead+g_qCount)%kQCap]; s=fresh; g_qCount++;
  return &s;
}
static void SimStart(FrameSlot& s){
  if(s.simStarted || !TokenMatches(s)) return; s.simStarted=true;
  auto& fns = GetSlFns(); if(fns.pclSetMarker && s.tok) fns.pclSetMarker(sl::PCLMarker::eSimulationStart,*s.tok);
}
// SimulationEnd + RenderSubmitStart: at the DLSS-SR evaluate when there is one (mid render
// submit), otherwise just before present so the ladder stays complete and ordered.
static void MidMarkers(FrameSlot& s){
  if(s.midMarkers || !TokenMatches(s)) return; s.midMarkers=true;
  auto& fns = GetSlFns(); if(!fns.pclSetMarker || !s.tok) return;
  fns.pclSetMarker(sl::PCLMarker::eSimulationEnd,*s.tok);
  fns.pclSetMarker(sl::PCLMarker::eRenderSubmitStart,*s.tok);
}

// UIColorAndAlpha transparent image (session lifetime)
static VkImage g_uiImage{}; static VkDeviceMemory g_uiMem{}; static VkImageView g_uiView{};
static uint32_t g_uiW=0, g_uiH=0; static bool g_uiFailed=false;

// ---- module probe ---------------------------------------------------------------------
template <typename Fn> static bool forEachNgxModule(Fn&& fn){
  static const wchar_t* known[] = { L"_nvngx.dll", L"nvngx.dll", L"nvngx_dlss.dll" };
  for (auto n : known){ HMODULE m=GetModuleHandleW(n); if(m && fn(m,n)) return true; }
  using PEnum = BOOL(WINAPI*)(HANDLE,HMODULE*,DWORD,LPDWORD);
  static PEnum pEnum = (PEnum)GetProcAddress(GetModuleHandleA("kernel32.dll"),"K32EnumProcessModules");
  if(!pEnum) return false;
  DWORD needed=0; if(!pEnum(GetCurrentProcess(),nullptr,0,&needed)) return false;
  HMODULE mods[1024]; DWORD cap = needed < sizeof(mods) ? needed : (DWORD)sizeof(mods);
  if(!pEnum(GetCurrentProcess(),mods,cap,&needed)) return false;
  DWORD count = (needed<cap?needed:cap)/sizeof(HMODULE);
  for(DWORD i=0;i<count;i++){ wchar_t p[MAX_PATH]{}; if(!GetModuleFileNameW(mods[i],p,MAX_PATH)) continue;
    if(fn(mods[i],p)) return true; }
  return false;
}

// ---- resource helpers (ported) --------------------------------------------------------
static void DescribeResource(sl::Resource& r, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage){
  r.width=w; r.height=h; r.nativeFormat=(uint32_t)fmt; r.mipLevels=1; r.arrayLayers=1; r.flags=0;
  r.usage=(uint32_t)usage;
}

// Layout pair seen at evaluate time; logged only when it changes.
static void LogInputLayouts(VkImageLayout depth,VkImageLayout mvec){
  static VkImageLayout lastDepth=VK_IMAGE_LAYOUT_MAX_ENUM,lastMvec=VK_IMAGE_LAYOUT_MAX_ENUM;
  static unsigned changes=0;
  if(depth==lastDepth && mvec==lastMvec)return;
  lastDepth=depth;lastMvec=mvec;
  if(++changes<=16 || changes%300==0)Log("FG input layouts: depth=%d mv=%d changes=%u",(int)depth,(int)mvec,changes);
}
// Same-queue layout change of the game's depth image inside its own command.
static bool StageDepthLayout(VkCommandBuffer cmd,VkImage image,VkFormat format,VkImageLayout from,VkImageLayout to){
  const auto barrier=(PFN_vkCmdPipelineBarrier)DeviceFn("vkCmdPipelineBarrier");
  if(!barrier){InputError(RuntimeErrors::Code::InputState,"vkCmdPipelineBarrier is unavailable for depth layout staging");return false;}
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask=b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
  b.oldLayout=from;b.newLayout=to;b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;b.image=image;
  // Depth/stencil layouts are coupled on devices without separateDepthStencilLayouts.
  b.subresourceRange={format==VK_FORMAT_D32_SFLOAT_S8_UINT||format==VK_FORMAT_D24_UNORM_S8_UINT||format==VK_FORMAT_D16_UNORM_S8_UINT?
      VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT):VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT),0,1,0,1};
  barrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,0,nullptr,0,nullptr,1,&b);
  return true;
}

static bool EnsureUIColorImage(VkCommandBuffer cmd, uint32_t w, uint32_t h){
  if(g_uiFailed) return false;
  if(g_uiImage && g_uiW==w && g_uiH==h) return true;
  if(!gDevice || !gPhysicalDevice) return false;
  if(g_uiImage){ g_uiImage=VK_NULL_HANDLE; g_uiView=VK_NULL_HANDLE; } // leak on resize (rare, safe)

  auto vkCreateImage_ = (PFN_vkCreateImage)DeviceFn("vkCreateImage");
  auto vkGetImageMemoryRequirements_ = (PFN_vkGetImageMemoryRequirements)DeviceFn("vkGetImageMemoryRequirements");
  auto vkAllocateMemory_ = (PFN_vkAllocateMemory)DeviceFn("vkAllocateMemory");
  auto vkBindImageMemory_ = (PFN_vkBindImageMemory)DeviceFn("vkBindImageMemory");
  auto vkCreateImageView_ = (PFN_vkCreateImageView)DeviceFn("vkCreateImageView");
  auto vkDestroyImage_ = (PFN_vkDestroyImage)DeviceFn("vkDestroyImage");
  auto vkCmdPipelineBarrier_ = (PFN_vkCmdPipelineBarrier)DeviceFn("vkCmdPipelineBarrier");
  auto vkCmdClearColorImage_ = (PFN_vkCmdClearColorImage)DeviceFn("vkCmdClearColorImage");
  auto vkGetPDMemProps_ = (PFN_vkGetPhysicalDeviceMemoryProperties)LoaderFn("vkGetPhysicalDeviceMemoryProperties");
  if(!vkCreateImage_||!vkGetImageMemoryRequirements_||!vkAllocateMemory_||!vkBindImageMemory_
     ||!vkCreateImageView_||!vkCmdPipelineBarrier_||!vkCmdClearColorImage_||!vkGetPDMemProps_){
    g_uiFailed=true; Log("UI image: vulkan fns unresolved - UI tag disabled"); return false; }

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ici.imageType=VK_IMAGE_TYPE_2D; ici.format=VK_FORMAT_R8G8B8A8_UNORM; ici.extent={w,h,1};
  ici.mipLevels=1; ici.arrayLayers=1; ici.samples=VK_SAMPLE_COUNT_1_BIT; ici.tiling=VK_IMAGE_TILING_OPTIMAL;
  ici.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ici.sharingMode=VK_SHARING_MODE_EXCLUSIVE; ici.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
  VkImage img{};
  if(vkCreateImage_(gDevice,&ici,nullptr,&img)!=VK_SUCCESS){ g_uiFailed=true; Log("UI image create failed"); return false; }
  VkMemoryRequirements mr{}; vkGetImageMemoryRequirements_(gDevice,img,&mr);
  VkPhysicalDeviceMemoryProperties mp{}; vkGetPDMemProps_(gPhysicalDevice,&mp);
  uint32_t idx=UINT32_MAX;
  for(uint32_t i=0;i<mp.memoryTypeCount;i++)
    if((mr.memoryTypeBits&(1u<<i)) && (mp.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)){ idx=i; break; }
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; mai.allocationSize=mr.size; mai.memoryTypeIndex=idx;
  VkDeviceMemory mem{};
  if(idx==UINT32_MAX || vkAllocateMemory_(gDevice,&mai,nullptr,&mem)!=VK_SUCCESS
     || vkBindImageMemory_(gDevice,img,mem,0)!=VK_SUCCESS){
    vkDestroyImage_(gDevice,img,nullptr); g_uiFailed=true; Log("UI image mem alloc/bind failed"); return false; }
  VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vci.image=img; vci.viewType=VK_IMAGE_VIEW_TYPE_2D; vci.format=ici.format;
  vci.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
  VkImageView view{};
  if(vkCreateImageView_(gDevice,&vci,nullptr,&view)!=VK_SUCCESS){ g_uiFailed=true; Log("UI image view failed"); return false; }

  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
  VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  toDst.srcAccessMask=0; toDst.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
  toDst.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED; toDst.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  toDst.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED; toDst.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
  toDst.image=img; toDst.subresourceRange=range;
  vkCmdPipelineBarrier_(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&toDst);
  VkClearColorValue clear{};  // fully transparent
  vkCmdClearColorImage_(cmd,img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&clear,1,&range);
  VkImageMemoryBarrier toRead=toDst;
  toRead.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; toRead.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
  toRead.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; toRead.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  vkCmdPipelineBarrier_(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&toRead);
  g_uiImage=img; g_uiMem=mem; g_uiView=view; g_uiW=w; g_uiH=h;
  Log("UIColorAndAlpha transparent layer created %ux%u (4th required DLSS-G tag live)", w, h);
  return true;
}

// ---- constants (identity reprojection; synthetic perspective) -------------------------
static sl::float4x4 MakeIdentity(){
  sl::float4x4 m; m.setRow(0,{1,0,0,0}); m.setRow(1,{0,1,0,0}); m.setRow(2,{0,0,1,0}); m.setRow(3,{0,0,0,1});
  return m;
}
static sl::float4x4 MakePerspective(float fovRad, float aspect, float zn, float zf){
  // Row-major D3D-style perspective (viewToClip). Identity reprojection carries the temporal
  // load in phase A; this feeds SL's validation + OFA setup.
  float f = 1.0f / tanf(fovRad*0.5f);
  sl::float4x4 m{};
  m.setRow(0,{f/aspect,0,0,0});
  m.setRow(1,{0,f,0,0});
  m.setRow(2,{0,0,zf/(zf-zn),1});
  m.setRow(3,{0,0,-zn*zf/(zf-zn),0});
  return m;
}
static sl::float4x4 MakePerspectiveInv(float fovRad, float aspect, float zn, float zf){
  float f = 1.0f / tanf(fovRad*0.5f);
  float A = zf/(zf-zn), B = -zn*zf/(zf-zn);
  sl::float4x4 m{};
  m.setRow(0,{aspect/f,0,0,0});
  m.setRow(1,{0,1.0f/f,0,0});
  m.setRow(2,{0,0,0,1.0f/B});
  m.setRow(3,{0,0,1,-A/B});
  return m;
}

// ---- frame submission (ported SubmitFrameData) ----------------------------------------
static bool PrepareFrameData(VkCommandBuffer cmd,const FrameInputs& input,PreparedFrame& prepared){
  prepared=PreparedFrame{};
  if(Cfg().provider==FGProvider::DLSSG && (Rt().fgUserOff.load() || NativeRestartPending() || NativeRestartFailed())){InvalidateRdrCameraHistory();return false;}
  auto& fns = GetSlFns();
  if(Cfg().provider==FGProvider::DLSSG && (!fns.getNewFrameToken || !fns.setTagForFrame || !fns.setConstants)) return false;

  ImageState ds{}, msState{};
  ImageState dInfo{}, mInfo{};
  const bool depthKnown=FindImageInfo(input.depthImage,dInfo) && dInfo.format!=VK_FORMAT_UNDEFINED;
  const bool mvKnown=FindImageInfo(input.mvecImage,mInfo) && mInfo.format!=VK_FORMAT_UNDEFINED;
  bool depthTracked=FindImageState(cmd,input.depthImage,ds,input.depthAspect);
  bool mvTracked=FindImageState(cmd,input.mvecImage,msState,input.mvecAspect);
  auto crossThreadStaleLayout=[](bool tracked,VkImageLayout l){
    return !tracked || l==VK_IMAGE_LAYOUT_UNDEFINED || l==VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
        l==VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL || l==VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
        l==VK_IMAGE_LAYOUT_PRESENT_SRC_KHR || l==VK_IMAGE_LAYOUT_PREINITIALIZED;
  };
  static unsigned depthFallbacks=0,mvFallbacks=0;
  if(depthKnown && (!depthTracked || (!ReadableLayout(ds.layout) && ds.layout!=VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL && ds.layout!=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL))){
    if(crossThreadStaleLayout(depthTracked,ds.layout)){
      const VkImageLayout observed=ds.layout;
      ds=dInfo;
      ds.layout=FindReadableFallbackLayout(input.depthImage,true);
      depthTracked=true;
      if(++depthFallbacks<=3)LogDebug("FG input depth layout fallback: observed=%d -> %d",(int)observed,(int)ds.layout);
    }
  }
  if(mvKnown && (!mvTracked || !ReadableLayout(msState.layout))){
    if(crossThreadStaleLayout(mvTracked,msState.layout)){
      const VkImageLayout observed=msState.layout;
      msState=mInfo;
      msState.layout=FindReadableFallbackLayout(input.mvecImage,false);
      mvTracked=true;
      if(++mvFallbacks<=3)LogDebug("FG input mvec layout fallback: observed=%d -> %d",(int)observed,(int)msState.layout);
    }
  }
  if(!depthTracked || !mvTracked){
    char detail[256];{std::lock_guard<std::mutex> lock(resource_detail::mutex);auto c=resource_detail::commands.find(cmd);snprintf(detail,sizeof(detail),"cmd=%p depth=%p tracked=%d layout=%d mv=%p tracked=%d layout=%d images=%zu commands=%zu thisCmd=%zu",(void*)cmd,(void*)input.depthImage,depthTracked,(int)ds.layout,(void*)input.mvecImage,mvTracked,(int)msState.layout,resource_detail::images.size(),resource_detail::commands.size(),c==resource_detail::commands.end()?0:c->second.size());}InputError(RuntimeErrors::Code::InputState,detail);
    static unsigned blocked=0;
    if(++blocked==1 || blocked%300==0){std::lock_guard<std::mutex> lock(resource_detail::mutex);auto c=resource_detail::commands.find(cmd);Log("FG blocked: metadata images=%zu commands=%zu thisCmd=%zu depthCreated=%d mvCreated=%d",resource_detail::images.size(),resource_detail::commands.size(),c==resource_detail::commands.end()?0:c->second.size(),resource_detail::images.count(input.depthImage)!=0,resource_detail::images.count(input.mvecImage)!=0);}
    return false;
  }
  LogInputLayouts(ds.layout,msState.layout);
  // A depth image whose stencil is still bound as an attachment (DLSS5-NR and
  // similar NGX hooks) is readable, but Streamline cannot restore that layout.
  // RDR2 hands depth over in TRANSFER_SRC while its letterbox bars are drawn.
  // It is staged to DEPTH_STENCIL_READ_ONLY only around the native tag copy.
  const bool depthStaged=ds.layout==VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ||
      ds.layout==VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  if((!ReadableLayout(ds.layout)&&!depthStaged)||!ReadableLayout(msState.layout)){char detail[256];snprintf(detail,sizeof(detail),"cmd=%p depth=%p layout=%d mv=%p layout=%d; observed layout is not readable",(void*)cmd,(void*)input.depthImage,(int)ds.layout,(void*)input.mvecImage,(int)msState.layout);InputError(RuntimeErrors::Code::InputState,detail);return false;}
  InputRecovered(RuntimeErrors::Code::InputState);
  int srf=input.featureFlags;if(srf<0)return false;
  static double s_prevPrepMs=0.0;
  const double nowPrepMs=NowMs();
  if(s_prevPrepMs>0.0){
    const double dt=nowPrepMs-s_prevPrepMs;
    if(dt>=4.0 && dt<=200.0){
      const float clampedDt=(float)(std::min)(dt,120.0);
      const float prevEma=g_evalFrameMsEma.load(std::memory_order_relaxed);
      const float nextEma=prevEma*0.85f+clampedDt*0.15f;
      g_evalFrameMsEma.store(nextEma,std::memory_order_relaxed);
      const bool active=ShouldRunDerivedCamera(Cfg().cameraSource,Cfg().cameraAudit,nextEma,g_lowFpsCameraActive.load(std::memory_order_relaxed));
      if(active!=g_lowFpsCameraActive.exchange(active,std::memory_order_relaxed) && Cfg().cameraSource==CameraSource::Neutral){
        Log("Low-FPS FG stability: derived camera motion %s (rendered=%.1fms / %.1f FPS)",active?"ENABLED":"DISABLED",nextEma,nextEma>0.f?(1000.f/nextEma):0.f);
      }
    }
  }
  s_prevPrepMs=nowPrepMs;
  float aspect=(float)input.renderW/(float)input.renderH;
  sl::Constants c{};
  if(IsNativeFsr(Cfg().provider)){if(!BuildNeutralCamera(c,aspect,(srf&kNgxFlagDepthInverted)!=0,input.reset!=0))return false;bool ok=FsrPrepare(cmd,input.depthImage,input.mvecImage,input.renderW,input.renderH,input.activeMvW,input.activeMvH,input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY,ds,msState,c,srf);prepared.ready=ok;return ok;}
  if(IsNativeAnr(Cfg().provider)){
    if(!BuildNeutralCamera(c,aspect,(srf&kNgxFlagDepthInverted)!=0,input.reset!=0))return false;
    const MvecScale anrMs=MvecScaleForStreamline(input.mvScaleX,input.mvScaleY,input.activeMvW,input.activeMvH,Cfg().mvecScaleNormalized);
    c.mvecScale=sl::float2(anrMs.x,anrMs.y);
    const bool useDerivedAnr=g_lowFpsCameraActive.load(std::memory_order_relaxed) || Cfg().cameraSource==CameraSource::Derived;
    static std::atomic<uint32_t> anrCamToken{0};
    const uint32_t tok=anrCamToken.fetch_add(1,std::memory_order_relaxed)+1u;
    if(useDerivedAnr){
      if(!RecordRenderReprojection(cmd,tok,input.depthImage,input.depthFormat,input.mvecImage,input.mvecFormat,input.renderW,input.renderH,ds.layout,msState.layout,c,input.depthX,input.depthY,input.mvecX,input.mvecY))CancelRenderReprojection(tok);
      ApplyLatestCameraMotion(tok,c);
    }
    bool ok=AnrPrepare(cmd,input.depthImage,input.depthView,input.mvecImage,input.mvecView,input.depthFormat,input.mvecFormat,input.depthW,input.depthH,input.mvecW,input.mvecH,input.renderW,input.renderH,input.activeMvW,input.activeMvH,input.depthX,input.depthY,input.mvecX,input.mvecY,input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY,ds,msState,c,srf);
    prepared.ready=ok;return ok;
  }
  if(IsDX12Bridge(Cfg().provider)){if(!BuildNeutralCamera(c,aspect,(srf&kNgxFlagDepthInverted)!=0,input.reset!=0))return false;bool ok=XessPrepare(cmd,input.depthImage,input.mvecImage,input.renderW,input.renderH,input.activeMvW,input.activeMvH,input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY,ds,msState,c,srf,{int32_t(input.depthX),int32_t(input.depthY)},{int32_t(input.mvecX),int32_t(input.mvecY)});prepared.ready=ok;if(ok)g_evalSeen.store(true);return ok;}

  // Take the newest frame slot; if it already carries a submission we have run ahead of the
  // previous frame's present (pipelined engine) and this evaluate belongs to a NEW frame.
  uint32_t slotIndex=0;
  { std::lock_guard<std::mutex> lk(g_qMutex);
    FrameSlot* b = QBack();
    if(!b || b->submitted || b->recording || b->presenting){ b = QPushNew(); if(!b){CommitRdrCamera(false);return false;} SimStart(*b); }
    if(!TokenMatches(*b)){QRemove(b->index);return false;}
    MidMarkers(*b);   // SimulationEnd + RenderSubmitStart (we are inside the render submit)
    b->recording=true; slotIndex = b->index; prepared.index=slotIndex; }
  g_evalTid.store((uint32_t)GetCurrentThreadId());
  if(!g_logTokenShift){ g_logTokenShift=true;
    Log("FG frame token %u: tags+constants+present markers share one token per frame (no +1 shift) evalTid=%lu",
        slotIndex, (unsigned long)GetCurrentThreadId()); }
  // Camera source is independent of the presentation backend in 0.80.
  // Pose selection belongs to this input token; history resolves at Present.
  // Depth, dense motion vectors, jitter and their NGX flags remain unchanged.
  if(!PrepareFrameCamera(slotIndex,c,aspect,(srf&kNgxFlagDepthInverted)!=0,input.reset!=0))return false;

  sl::ViewportHandle vp{0};
  // Never guess another game's attachment layouts. Only command-local observed
  // barriers and tracked image creation metadata may supply the tag description.
  const VkImageLayout depthTagLayout=depthStaged?VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:ds.layout;
  sl::Resource depthRes(sl::ResourceType::eTex2d,(void*)input.depthImage,(void*)nullptr,
      (void*)input.depthView,(uint32_t)depthTagLayout);
  sl::Resource mvecRes(sl::ResourceType::eTex2d,(void*)input.mvecImage,(void*)nullptr,
      (void*)input.mvecView,(uint32_t)msState.layout);
  DescribeResource(depthRes,input.depthW,input.depthH,input.depthFormat,
      ds.usage);
  DescribeResource(mvecRes,input.mvecW,input.mvecH,input.mvecFormat,
      msState.usage);
  sl::Extent depthExtent{input.depthX,input.depthY,input.renderW,input.renderH};
  sl::Extent mvecExtent{input.mvecX,input.mvecY,input.activeMvW,input.activeMvH};
  sl::ResourceTag tags[] = {
    sl::ResourceTag(&depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &depthExtent),
    sl::ResourceTag(&mvecRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &mvecExtent),
  };
  double _t0=NowMs();
  auto tagRes=sl::Result::eErrorInvalidParameter;
  if(!depthStaged || StageDepthLayout(cmd,input.depthImage,input.depthFormat,ds.layout,depthTagLayout)){
    {std::lock_guard<std::mutex> lock(g_qMutex);
      if(FrameSlot* slot=QFind(slotIndex);slot && TokenMatches(*slot)){
        tagRes=fns.setTagForFrame(*slot->tok,vp,tags,2,reinterpret_cast<sl::CommandBuffer*>(cmd));
        if(tagRes==sl::Result::eOk)slot->taggedIndex=slotIndex;
      }
    }
    // eOnlyValidNow copies inside the call above; give the game its layout back.
    if(depthStaged)StageDepthLayout(cmd,input.depthImage,input.depthFormat,depthTagLayout,ds.layout);
  }
  double _tag=NowMs()-_t0; if(_tag>g_maxTagMs) g_maxTagMs=_tag;
  if(tagRes!=sl::Result::eOk && !g_logTagFail){ g_logTagFail=true; Log("slSetTagForFrame(depth/mvec) failed: %d",(int)tagRes); }
  if(tagRes!=sl::Result::eOk)InputError(RuntimeErrors::Code::TagsFailed,"slSetTagForFrame(depth/motion vectors) rejected the frame resources.",(int)tagRes);else InputRecovered(RuntimeErrors::Code::TagsFailed);

  c.cameraPinholeOffset = sl::float2(0.f,0.f);
  c.jitterOffset = sl::float2(input.jitterX, input.jitterY);
  // Streamline normalises: it multiplies this by the mvec extent before the driver sees it, so
  // raw NGX pixel-space values (-1,-1) must be divided by the extent (see mvecscale.h).
  MvecScale ms = MvecScaleForStreamline(input.mvScaleX, input.mvScaleY, input.activeMvW, input.activeMvH, Cfg().mvecScaleNormalized);
  const float mvecTest=MvecTestScale();
  c.mvecScale = sl::float2(ms.x*mvecTest, ms.y*mvecTest);
  // Flags straight from the game's DLSS-SR create call when we saw it (PureDark's capture agrees:
  // DepthInverted=1); until then the captured recipe's values.
  c.depthInverted = (srf & kNgxFlagDepthInverted) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
  c.cameraMotionIncluded = sl::Boolean::eTrue;
  c.motionVectors3D = sl::Boolean::eFalse;
  c.motionVectorsJittered = (srf > 0 && (srf & kNgxFlagMVJittered)) ? sl::Boolean::eTrue : sl::Boolean::eFalse;
  c.minRelativeLinearDepthObjectSeparation = EffectiveDepthSeparation(
      Rt().depthSeparation.load(std::memory_order_relaxed),
      g_evalFrameMsEma.load(std::memory_order_relaxed));
  if(input.depthFormat==VK_FORMAT_D32_SFLOAT_S8_UINT && input.mvecFormat==VK_FORMAT_R16G16_SFLOAT)InputCaptureRecord(cmd,slotIndex,input.depthImage,input.mvecImage,input.depthW,input.depthH,input.mvecW,input.mvecH,ds.layout,msState.layout,c);
  double _c0=NowMs();
  // Readback fence is non-blocking (ApplyLatestCameraMotion only consumes completed fences);
  // auto-enables when rendered FPS drops below ~41 FPS so fast pans keep working cleanly.
  if(FrameProbeEnabled())FrameProbeRecord(cmd,FrameProbeKind::Motion,input.mvecImage,msState.layout,input.mvecX,input.mvecY,input.activeMvW,input.activeMvH,slotIndex);
  if(g_lowFpsCameraActive.load(std::memory_order_relaxed) || Cfg().cameraSource==CameraSource::Derived || Cfg().cameraAudit){
    if(!RecordRenderReprojection(cmd,slotIndex,input.depthImage,input.depthFormat,input.mvecImage,input.mvecFormat,input.renderW,input.renderH,ds.layout,msState.layout,c,input.depthX,input.depthY,input.mvecX,input.mvecY))CancelRenderReprojection(slotIndex);
  }
  bool cameraQueued=false;
  // Publish constants once, on the present thread, after this exact input
  // command has completed. ScriptHook timing must not select the render pose.
  // Store constants only now: jitterOffset/mvecScale/flags are assigned
  // above. Storing right after ApplyRdrCamera shipped FLT_MAX sentinels for
  // those fields and DLSS-G rejected every frame (CommonConstantsInvalid).
  { std::lock_guard<std::mutex> lk(g_qMutex); if(FrameSlot* s=QFind(slotIndex);s && TokenMatches(*s)){s->constants=c;s->haveConstants=true;s->constantsIndex=slotIndex;cameraQueued=true;} }
  auto constRes=cameraQueued?sl::Result::eOk:sl::Result::eErrorInvalidParameter;
  double _cms=NowMs()-_c0; if(_cms>g_maxConstMs) g_maxConstMs=_cms;
  if(tagRes==sl::Result::eOk && constRes==sl::Result::eOk && !g_logSubmitOk){
    g_logSubmitOk=true; Log("FG input copies queued; constants pending matched present (depth %ux%u, mvec %ux%u, jitter %.4f/%.4f mvScale %.1f/%.1f)",
      input.depthW,input.depthH,input.mvecW,input.mvecH,input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY); }
  double _now=NowMs(); double _gap=_now-g_lastEvalMs; if(g_lastEvalMs>0 && _gap>g_maxGapMs) g_maxGapMs=_gap; g_lastEvalMs=_now;
  if(DebugLoggingEnabled() && (++g_evalN % 120)==0){ Log("TIMING: maxTag=%.1fms maxCameraSetup=%.1fms maxHud=%.1fms maxReflexSleep=%.1fms maxFrameGap=%.1fms (over 120 evals)",
      g_maxTagMs,g_maxConstMs,g_maxHudMs,g_maxSleepMs,g_maxGapMs); g_maxTagMs=g_maxConstMs=g_maxHudMs=g_maxSleepMs=g_maxGapMs=0; }
  prepared.ready=tagRes==sl::Result::eOk && constRes==sl::Result::eOk;
  return prepared.ready;
}
// Preparation only records GPU work. Publish a frame after the original SR
// call accepted it; a failed evaluation must never enter the present ledger.
static void CommitFrameData(VkCommandBuffer cmd,const PreparedFrame& prepared,bool srSucceeded){
  if(!prepared.index)return;
  bool accepted=false;
  {std::lock_guard<std::mutex> lock(g_qMutex);
    if(FrameSlot* slot=QFind(prepared.index)){
      accepted=prepared.ready && srSucceeded && TokenMatches(*slot) && slot->taggedIndex==slot->index && slot->constantsIndex==slot->index;
      if(accepted){std::lock_guard<std::mutex> associationLock(g_associationMutex);g_association.Record((uint64_t)(uintptr_t)cmd,prepared.index);}
      slot->recording=false;slot->submitted=accepted;
    }
    if(!accepted){QRemove(prepared.index);g_history.Invalidate(FrameHistory::Rejected);}
  }
  if(!accepted)CommitFrameCamera(prepared.index,false);
  if(accepted)g_evalSeen.store(true);
  else {CancelRenderReprojection(prepared.index);Log("FG input transaction rejected: token=%u prepared=%d SRsuccess=%d",prepared.index,prepared.ready,srSucceeded);}
}

// Optional tags (fgvk.ini TagHUDLess / TagUI). Default OFF = backbuffer only, PureDark parity:
// his captured recipe carries no UI buffer and only occasionally a HUD-less one. The DLSS-SR
// output is pre-post-processing (linear/HDR before tonemap); the guide requires HUD-less to be
// in the SAME color space as the backbuffer, so feeding it can produce halos/ghosting.
static void TagHUDLessColor(uint32_t index,VkCommandBuffer cmd, VkImage image, VkImageView view, VkFormat fmt,
                            uint32_t w, uint32_t h){
  if(NativeHudEnabled())return; // use the final-color snapshot, never early linear SR output
  auto& fns = GetSlFns();
  if(!fns.setTagForFrame || !index) return;
  if(!g_logHudTag){ g_logHudTag=true;
    Log("DLSS-SR output %ux%u fmt=%d; optional tags: HUDLess=%d UI=%d", w, h, (int)fmt, (int)Cfg().tagHudless, (int)Cfg().tagUI); }
  if(!Cfg().tagHudless && !Cfg().tagUI) return;
  sl::Resource colorRes(sl::ResourceType::eTex2d,(void*)image,(void*)nullptr,
      (void*)view,(uint32_t)VK_IMAGE_LAYOUT_GENERAL);   // NGX writes Output as compute storage
  DescribeResource(colorRes,w,h,fmt,
      VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
  sl::Extent extent{0,0,w,h};
  bool haveUI = Cfg().tagUI && EnsureUIColorImage(cmd,w,h);
  sl::Resource uiRes(sl::ResourceType::eTex2d,(void*)g_uiImage,(void*)g_uiMem,
      (void*)g_uiView,(uint32_t)VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  DescribeResource(uiRes,w,h,VK_FORMAT_R8G8B8A8_UNORM,
      VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT);
  sl::ResourceTag tags[2]; uint32_t n=0;
  if(Cfg().tagHudless) tags[n++] = sl::ResourceTag(&colorRes, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent);
  if(haveUI)           tags[n++] = sl::ResourceTag(&uiRes, sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eValidUntilPresent, &extent);
  if(!n) return;
  sl::ViewportHandle vp{0};
  double _h0=NowMs();
  auto res=sl::Result::eErrorInvalidParameter;
  {std::lock_guard<std::mutex> lock(g_qMutex);if(FrameSlot* slot=QFind(index);slot && TokenMatches(*slot))res=fns.setTagForFrame(*slot->tok,vp,tags,n,reinterpret_cast<sl::CommandBuffer*>(cmd));}
  double _hms=NowMs()-_h0; if(_hms>g_maxHudMs) g_maxHudMs=_hms;
  static bool l2=false; if(!l2){ l2=true;
    if(res==sl::Result::eOk) Log("optional tags submitted (%u) %ux%u", n, w, h);
    else Log("slSetTagForFrame(HUDLess/UI) failed: %d",(int)res); }
}

// ---- NGX inputs read (ported readNgxFrameInputs) --------------------------------------
static void ReadFrameInputs(const NVSDK_NGX_Parameter* params,FrameInputs& input,int flags){
  input=FrameInputs{};input.featureFlags=flags;
  if(!params||!p_GetVoidPointer){InputError(RuntimeErrors::Code::InputInvalid,"NGX parameter object or resource getter unavailable.");return;}
  auto* p = const_cast<NVSDK_NGX_Parameter*>(params);
  auto readRes=[&](const char* name, VkImage& img, VkImageView& view, VkFormat& fmt, uint32_t& w, uint32_t& h, VkImageAspectFlags& aspect)->bool{
    void* ptr=nullptr;
    if(p_GetVoidPointer(p,name,&ptr)!=NGX_Success || !ptr) return false;
    auto* r=reinterpret_cast<NVSDK_NGX_Resource_VK*>(ptr);
    if(r->Type!=0) return false;
    auto& iv=r->Resource.ImageViewInfo;
    static unsigned resourceLogs=0;
    if(resourceLogs<2){++resourceLogs;Log("NGX resource %s type=%d image=%p view=%p fmt=%d %ux%u range=%u/%u/%u/%u aspect=%u",name,r->Type,(void*)iv.Image,(void*)iv.ImageView,(int)iv.Format,iv.Width,iv.Height,iv.SubresourceRange.baseMipLevel,iv.SubresourceRange.levelCount,iv.SubresourceRange.baseArrayLayer,iv.SubresourceRange.layerCount,iv.SubresourceRange.aspectMask);}
    if(!iv.Image||!iv.ImageView||iv.Format==VK_FORMAT_UNDEFINED ||
       !ValidExtent(iv.Width,iv.Height) || iv.SubresourceRange.baseMipLevel!=0 ||
       iv.SubresourceRange.baseArrayLayer!=0 || iv.SubresourceRange.levelCount!=1 ||
       iv.SubresourceRange.layerCount!=1) return false;
    img=iv.Image; view=iv.ImageView; fmt=iv.Format; w=iv.Width; h=iv.Height; aspect=iv.SubresourceRange.aspectMask;
    // RDR2 uses D32_SFLOAT_S8_UINT with a depth+stencil view. NGX consumes
    // depth; stencil is valid view metadata, not a malformed resource.
    if(aspect==(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT))aspect=VK_IMAGE_ASPECT_DEPTH_BIT;
    return aspect==VK_IMAGE_ASPECT_COLOR_BIT || aspect==VK_IMAGE_ASPECT_DEPTH_BIT;
  };
  bool depthOk=readRes("Depth",input.depthImage,input.depthView,input.depthFormat,input.depthW,input.depthH,input.depthAspect);
  bool mvecOk=readRes("MotionVectors",input.mvecImage,input.mvecView,input.mvecFormat,input.mvecW,input.mvecH,input.mvecAspect);
  auto optionalUI=[&](const char* key,uint32_t fallback){unsigned value=0;return p_GetUI && p_GetUI(p,key,&value)==NGX_Success?value:fallback;};
  input.renderW=optionalUI("DLSS.Render.Subrect.Dimensions.Width",input.depthW);
  input.renderH=optionalUI("DLSS.Render.Subrect.Dimensions.Height",input.depthH);
  if(!input.renderW)input.renderW=input.depthW;if(!input.renderH)input.renderH=input.depthH;
  input.depthX=optionalUI("DLSS.Input.Depth.Subrect.Base.X",0);input.depthY=optionalUI("DLSS.Input.Depth.Subrect.Base.Y",0);
  input.mvecX=optionalUI("DLSS.Input.MV.Subrect.Base.X",0);input.mvecY=optionalUI("DLSS.Input.MV.Subrect.Base.Y",0);
  const bool lowRes=(input.featureFlags&kNgxFlagMVLowRes)!=0;
  input.activeMvW=lowRes?input.renderW:input.mvecW;input.activeMvH=lowRes?input.renderH:input.mvecH;
  auto fits=[](uint32_t x,uint32_t y,uint32_t w,uint32_t h,uint32_t bw,uint32_t bh){return w&&h&&x<=bw&&y<=bh&&w<=bw-x&&h<=bh-y;};
  const bool rectsOk=fits(input.depthX,input.depthY,input.renderW,input.renderH,input.depthW,input.depthH)&&fits(input.mvecX,input.mvecY,input.activeMvW,input.activeMvH,input.mvecW,input.mvecH);
  if(!rectsOk){InputError(RuntimeErrors::Code::InputInvalid,"NGX active render rectangle exceeds its depth/motion image");return;}
  static uint32_t priorW=0,priorH=0;
  if(priorW!=input.renderW||priorH!=input.renderH){priorW=input.renderW;priorH=input.renderH;Log("NGX active render rectangle: %ux%u depthOrigin=%u,%u motionOrigin=%u,%u motionExtent=%ux%u",priorW,priorH,input.depthX,input.depthY,input.mvecX,input.mvecY,input.activeMvW,input.activeMvH);}
  input.jitterX=input.jitterY=input.mvScaleX=input.mvScaleY=0; input.reset=0;
  bool scalarsOk = p_GetF &&
      p_GetF(p,"Jitter.Offset.X",&input.jitterX)==NGX_Success &&
      p_GetF(p,"Jitter.Offset.Y",&input.jitterY)==NGX_Success &&
      p_GetF(p,"MV.Scale.X",&input.mvScaleX)==NGX_Success &&
      p_GetF(p,"MV.Scale.Y",&input.mvScaleY)==NGX_Success;
  scalarsOk = scalarsOk && ValidScalars(input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY);
  if(p_GetUI){ p_GetUI(p,"Reset",&input.reset); }
  if(!depthOk||!mvecOk||!scalarsOk || input.featureFlags<0){char detail[256];snprintf(detail,sizeof(detail),"NGX rejected: depth=%d mvec=%d scalars=%d jitter=%f/%f scale=%f/%f flags=%d",depthOk,mvecOk,scalarsOk,input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY,input.featureFlags);InputError(RuntimeErrors::Code::InputInvalid,detail);return;}
  InputRecovered(RuntimeErrors::Code::InputInvalid);
  input.valid=true;
  if(!g_logFirstInputs){ g_logFirstInputs=true;
    Log("NGX inputs first valid: depth %ux%u fmt=%d, mvec %ux%u fmt=%d, jitter=(%.4f,%.4f) mvScale=(%.1f,%.1f)",
        input.depthW,input.depthH,(int)input.depthFormat,input.mvecW,input.mvecH,(int)input.mvecFormat,
        input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY); }
}

PFN_vkGetDeviceProcAddr NativeDeviceProcAddr();
// ---- live DLSS preset change ----------------------------------------------------------
// Called on the SR thread with g_srMutex held. Creation records into the game's own
// command buffer, right before the evaluate that first uses the new feature.
static void ApplySrPreset(VkCommandBuffer cmd,const NVSDK_NGX_Handle* gameHandle,NVSDK_NGX_Parameter* params){
  const unsigned wanted=WantedSrPreset();
  static unsigned s_pendingPreset=~0u;
  static uint64_t s_pendingTick=0;
  SrCreateValues values{};VkDevice device{};int flags=-1;
  NVSDK_NGX_Handle* oldActive=nullptr;
  unsigned oldPreset=0;
  {std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(gameHandle);
    if(feature==g_srFeatures.end() || feature->second.preset==wanted || !g_srRetired.empty())return;
    if(!cmd || !params || !feature->second.create.width || !feature->second.create.outWidth)return;
    const uint64_t nowTick=GetTickCount64();
    if(wanted!=s_pendingPreset){s_pendingPreset=wanted;s_pendingTick=nowTick;return;}
    if(nowTick-s_pendingTick<400ull)return;
    values=feature->second.create;device=feature->second.device;flags=feature->second.flags;
    oldActive=feature->second.active;oldPreset=feature->second.preset;}
  if(!o_NgxRelease && g_ngxModule && g_realGetProc)o_NgxRelease=(ReleaseFeature)g_realGetProc(g_ngxModule,"NVSDK_NGX_VULKAN_ReleaseFeature");
  if(!o_NgxRelease){g_srPresetFailed=true;Log("DLSS preset change refused: release entry unavailable");return;}
  PFN_vkDeviceWaitIdle waitIdle=nullptr;
  if(device){
    auto gdpa=NativeDeviceProcAddr();
    if(gdpa)waitIdle=(PFN_vkDeviceWaitIdle)gdpa(device,"vkDeviceWaitIdle");
  }
  auto populateParams=[&](unsigned presetVal){
    SetVirtualUI(params,"Width",values.width);SetVirtualUI(params,"Height",values.height);
    SetVirtualUI(params,"OutWidth",values.outWidth);SetVirtualUI(params,"OutHeight",values.outHeight);
    SetVirtualUI(params,"CreationNodeMask",values.creationMask);SetVirtualUI(params,"VisibilityNodeMask",values.visibilityMask);
    SetVirtualI(params,"PerfQualityValue",values.perfQuality);SetVirtualI(params,"RTXValue",values.rtx);
    SetVirtualI(params,"DLSS.Enable.Output.Subrects",values.subrects);
    if(flags>=0)SetVirtualI(params,"DLSS.Feature.Create.Flags",flags);
    SetSrPresetHints(params,presetVal);
  };
  if(device && waitIdle && oldActive){
    waitIdle(device);
    std::vector<NVSDK_NGX_Handle*> retiredNow;
    {std::lock_guard<std::mutex> lock(g_featureMutex);
      for(auto& r:g_srRetired)retiredNow.push_back(r.handle);
      g_srRetired.clear();}
    for(auto* rh:retiredNow)o_NgxRelease(rh);
    o_NgxRelease(oldActive);
    populateParams(wanted);
    NVSDK_NGX_Handle* next{};
    const auto result=originalCreateFeature1(device,cmd,1,params,&next);
    if(result!=NGX_Success || !next){
      g_srPresetFailed=true;
      Log("DLSS preset change failed: requested=%u result=0x%x; restoring previous preset=%u",wanted,(unsigned)result,oldPreset);
      populateParams(oldPreset);
      NVSDK_NGX_Handle* fallback{};
      if(originalCreateFeature1(device,cmd,1,params,&fallback)==NGX_Success && fallback){
        std::lock_guard<std::mutex> lock(g_featureMutex);
        auto feature=g_srFeatures.find(gameHandle);
        if(feature!=g_srFeatures.end()){feature->second.active=fallback;feature->second.generation=++g_srGeneration;}
      }
      return;
    }
    {std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(gameHandle);
      if(feature==g_srFeatures.end()){o_NgxRelease(next);return;}
      feature->second.active=next;feature->second.preset=wanted;feature->second.generation=++g_srGeneration;}
    g_srPresetApplied=wanted;g_srPresetFailed=false;
    Log("DLSS preset applied live: requested=%u render=%ux%u output=%ux%u",wanted,values.width,values.height,values.outWidth,values.outHeight);
    return;
  }
  {std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(gameHandle);
    if(feature!=g_srFeatures.end())feature->second.preset=wanted;}
  populateParams(wanted);
  NVSDK_NGX_Handle* next{};
  const auto result=originalCreateFeature1 && device?originalCreateFeature1(device,cmd,1,params,&next):o_NgxCreateFeature?o_NgxCreateFeature(cmd,1,params,&next):(NVSDK_NGX_Result)0;
  if(result!=NGX_Success || !next){g_srPresetFailed=true;Log("DLSS preset change failed: requested=%u result=0x%x; previous feature kept",wanted,(unsigned)result);return;}
  {std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(gameHandle);
    if(feature==g_srFeatures.end()){g_srRetired.push_back({next,0});return;}
    g_srRetired.push_back({feature->second.active,0});
    feature->second.active=next;feature->second.generation=++g_srGeneration;}
  g_srPresetApplied=wanted;g_srPresetFailed=false;
  Log("DLSS preset applied live: requested=%u render=%ux%u output=%ux%u",wanted,values.width,values.height,values.outWidth,values.outHeight);
}
static void RetireSrFeatures(){
  std::vector<NVSDK_NGX_Handle*> expired;
  {std::lock_guard<std::mutex> lock(g_featureMutex);
    for(size_t i=0;i<g_srRetired.size();){if(++g_srRetired[i].age<kSrRetireEvaluations){++i;continue;}expired.push_back(g_srRetired[i].handle);g_srRetired.erase(g_srRetired.begin()+i);}}
  for(auto* handle:expired){const auto result=o_NgxRelease(handle);if(result!=NGX_Success)Log("DLSS preset: retired feature release result=0x%x",(unsigned)result);}
}
static NVSDK_NGX_Result __cdecl h_NgxRelease(NVSDK_NGX_Handle* handle){
  NVSDK_NGX_Handle* target=handle;
  if(!IsGpuBlocked()){std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(handle);
    if(feature!=g_srFeatures.end()){target=feature->second.active;g_srFeatures.erase(feature);if(g_srFeatures.empty())g_srPresetActive=false;}}
  if(!IsGpuBlocked())FfxUpscaleRelease(handle);
  return o_NgxRelease(target);
}

// ---- Game upscaler = FSR: the game keeps DLSS, the DLSS evaluate records FSR instead -----
// The game's own FSR 2 path is not usable on Vulkan (its pass reads render targets the game
// only allocates on DX12 and crashes), so the DLSS inputs feed the FidelityFX SDK upscaler.
PFN_vkGetDeviceProcAddr NativeDeviceProcAddr();
static std::atomic<bool> g_fsrForDlssActive{false};
bool FsrForDlssActive(){return g_fsrForDlssActive.load();}
// The stand-in NGX core has no DLSS of its own, so its evaluate always records FSR.
static bool GameFsrChosen(){return LiveGameUpscaler()==GameUpscaler::FSR || NgxStandinActive();}
static bool g_forceUpscaleReset=false;   // set for the first frame after a DLSS <-> FSR switch
static uint32_t FfxStateFromLayout(VkImageLayout layout,bool output){
  switch(layout){
    case VK_IMAGE_LAYOUT_GENERAL:return 1u<<1;                                  // UNORDERED_ACCESS
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
    case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:return 1u<<2;                  // COMPUTE_READ
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:return 1u<<4;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:return 1u<<5;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:return 1u<<8;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:return 1u<<9;
    default:return output?(1u<<1):(1u<<2);   // NGX contract: inputs sampled, output written as storage
  }
}
static bool NgxImage(VkCommandBuffer cmd,NVSDK_NGX_Parameter* p,const char* name,FfxUpscaleImage& out,bool output,VkImageLayout& layout){
  out=FfxUpscaleImage{};layout=VK_IMAGE_LAYOUT_UNDEFINED;
  void* ptr=nullptr;
  if(!p_GetVoidPointer || p_GetVoidPointer(p,name,&ptr)!=NGX_Success || !ptr)return false;
  auto* r=reinterpret_cast<NVSDK_NGX_Resource_VK*>(ptr);
  if(r->Type!=0 || !r->Resource.ImageViewInfo.Image)return false;
  const auto& iv=r->Resource.ImageViewInfo;
  ImageState info{};const bool known=FindImageInfo(iv.Image,info);
  ImageState state{};if(FindImageState(cmd,iv.Image,state))layout=state.layout;
  out.image=iv.Image;
  out.format=known && info.format!=VK_FORMAT_UNDEFINED?info.format:iv.Format;
  out.usage=known && info.usage?info.usage:(output?(VK_IMAGE_USAGE_STORAGE_BIT|VK_IMAGE_USAGE_SAMPLED_BIT):VK_IMAGE_USAGE_SAMPLED_BIT);
  out.width=known && info.width?info.width:iv.Width;out.height=known && info.height?info.height:iv.Height;
  out.state=FfxStateFromLayout(layout,output);
  return out.width && out.height && out.format!=VK_FORMAT_UNDEFINED;
}
// True: the upscale was recorded into cmd and NGX must not run.
static bool FsrForDlss(VkCommandBuffer cmd,const NVSDK_NGX_Handle* handle,const NVSDK_NGX_Parameter* params,int ngxFlags,const FrameInputs& input){
  static unsigned failures=0;
  auto fail=[&](const char* why){if(failures++<4)Log("FSR for DLSS: %s; DLSS runs this frame",why);return false;};
  if(!cmd || !params)return fail("no command buffer or parameters");
  auto* p=const_cast<NVSDK_NGX_Parameter*>(params);
  SrCreateValues values{};VkDevice device{};
  {std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(handle);if(feature!=g_srFeatures.end()){values=feature->second.create;device=feature->second.device;}}
  if(!device)device=gDevice;
  FfxUpscaleSetup setup{};
  setup.device=device;setup.physical=gPhysicalDevice;setup.getDeviceProc=NativeDeviceProcAddr();
  if(!setup.device || !setup.physical || !setup.getDeviceProc)return fail("Vulkan device not known");
  // NGX feature flags -> FFX upscale flags (same meaning, FFX has display-res MV instead of low-res MV).
  uint32_t flags=0;
  if(ngxFlags&kNgxFlagIsHDR)flags|=1u<<0;
  if(!(ngxFlags&kNgxFlagMVLowRes))flags|=1u<<1;
  if(ngxFlags&kNgxFlagMVJittered)flags|=1u<<2;
  if(ngxFlags&kNgxFlagDepthInverted)flags|=1u<<3;
  if(ngxFlags&kNgxFlagAutoExposure)flags|=1u<<5;
  FfxUpscaleCall call{};call.cmd=cmd;
  VkImageLayout colorLayout{},depthLayout{},motionLayout{},outputLayout{},exposureLayout{};
  if(!NgxImage(cmd,p,"Color",call.color,false,colorLayout) || !NgxImage(cmd,p,"Depth",call.depth,false,depthLayout) ||
     !NgxImage(cmd,p,"MotionVectors",call.motion,false,motionLayout) || !NgxImage(cmd,p,"Output",call.output,true,outputLayout))
    return fail("DLSS images not readable");
  if(!(ngxFlags&kNgxFlagAutoExposure))NgxImage(cmd,p,"ExposureTexture",call.exposure,false,exposureLayout);
  setup.flags=flags|(1u<<6);   // dynamic resolution: the render subrect may change between frames
  setup.maxRenderW=values.width?values.width:call.color.width;setup.maxRenderH=values.height?values.height:call.color.height;
  setup.displayW=values.outWidth?values.outWidth:call.output.width;setup.displayH=values.outHeight?values.outHeight:call.output.height;
  call.renderW=input.valid && input.renderW?input.renderW:setup.maxRenderW;
  call.renderH=input.valid && input.renderH?input.renderH:setup.maxRenderH;
  if(call.renderW>call.color.width)call.renderW=call.color.width;if(call.renderH>call.color.height)call.renderH=call.color.height;
  float f=0;unsigned u=0;
  call.jitterX=p_GetF && p_GetF(p,"Jitter.Offset.X",&f)==NGX_Success?f:0.f;
  call.jitterY=p_GetF && p_GetF(p,"Jitter.Offset.Y",&f)==NGX_Success?f:0.f;
  call.mvScaleX=p_GetF && p_GetF(p,"MV.Scale.X",&f)==NGX_Success && f!=0.f?f:1.f;
  call.mvScaleY=p_GetF && p_GetF(p,"MV.Scale.Y",&f)==NGX_Success && f!=0.f?f:1.f;
  call.preExposure=p_GetF && p_GetF(p,"DLSS.Pre.Exposure",&f)==NGX_Success && f>0.f?f:1.f;
  call.reset=(p_GetUI && p_GetUI(p,"Reset",&u)==NGX_Success && u!=0) || g_forceUpscaleReset;
  const float sharpness=p_GetF && p_GetF(p,"Sharpness",&f)==NGX_Success?f:0.f;
  call.sharpen=sharpness>0.f;call.sharpness=sharpness>1.f?1.f:sharpness;
  static double last=0;const double now=NowMs();
  call.frameTimeMs=last>0 && now-last>0.5 && now-last<200?float(now-last):16.7f;last=now;
  // RDR2's own FSR 2 integration passes these camera values.
  call.cameraNear=0.15f;call.cameraFar=10000.f;call.fovY=0.7854f;
  static bool logged=false;
  if(!logged){logged=true;
    Log("FSR for DLSS: flags=0x%x(ngx 0x%x) render=%ux%u max=%ux%u output=%ux%u color fmt=%d layout=%d, depth fmt=%d layout=%d, motion fmt=%d layout=%d, output fmt=%d layout=%d, exposure=%p, jitter=(%.4f,%.4f) mvScale=(%.2f,%.2f) preExposure=%.3f sharpness=%.2f",
        setup.flags,ngxFlags,call.renderW,call.renderH,setup.maxRenderW,setup.maxRenderH,setup.displayW,setup.displayH,
        (int)call.color.format,(int)colorLayout,(int)call.depth.format,(int)depthLayout,(int)call.motion.format,(int)motionLayout,(int)call.output.format,(int)outputLayout,
        (void*)call.exposure.image,call.jitterX,call.jitterY,call.mvScaleX,call.mvScaleY,call.preExposure,sharpness);}
  if(!FfxUpscaleDispatch(handle,setup,call,Cfg().fsrUpscaler==FSRUpscaler::FSR3))return fail("FidelityFX dispatch refused");
  return true;
}

static std::atomic<uint64_t> g_nrEvalSerial{0};
struct ScopedPreDlssColor {
  NVSDK_NGX_Parameter* params{};
  PFN_NgxGetVoidPointer getPtr{};
  PFN_NgxGetUI getUi{};
  void(*setPtr)(NVSDK_NGX_Parameter*,const char*,void*){};
  void(*setUi)(NVSDK_NGX_Parameter*,const char*,unsigned){};
  void* origColor{};
  unsigned origBaseX{0}, origBaseY{0};
  bool hadColor{false}, hadBaseX{false}, hadBaseY{false}, active{false};
  void Override(NVSDK_NGX_Resource_VK* replacement) {
    if (!params || !getPtr || !setPtr || !replacement) return;
    if (getPtr(params, "Color", &origColor) != NGX_Success || !origColor) return;
    hadColor = true;
    if (getUi && getUi(params, "DLSS.Input.Color.Subrect.Base.X", &origBaseX) == NGX_Success) hadBaseX = true;
    if (getUi && getUi(params, "DLSS.Input.Color.Subrect.Base.Y", &origBaseY) == NGX_Success) hadBaseY = true;
    setPtr(params, "Color", replacement);
    if (setUi) {
      setUi(params, "DLSS.Input.Color.Subrect.Base.X", 0u);
      setUi(params, "DLSS.Input.Color.Subrect.Base.Y", 0u);
    }
    active = true;
  }
  void Restore() {
    if (!active || !params) return;
    if (hadColor && setPtr) setPtr(params, "Color", origColor);
    if (hadBaseX && setUi) setUi(params, "DLSS.Input.Color.Subrect.Base.X", origBaseX);
    if (hadBaseY && setUi) setUi(params, "DLSS.Input.Color.Subrect.Base.Y", origBaseY);
    active = false;
  }
  ~ScopedPreDlssColor() { Restore(); }
};

// ---- the evaluate detour --------------------------------------------------------------
static thread_local bool g_inEval=false;
static NVSDK_NGX_Result __cdecl h_NgxEvaluate(VkCommandBuffer cmd, const NVSDK_NGX_Handle* h,
    const NVSDK_NGX_Parameter* params, PFN_NVSDK_NGX_ProgressCallback_C cb){
  if(IsGpuBlocked() || g_inEval) return o_NgxEvaluate(cmd,h,params,cb);
  g_inEval=true;
  extern std::atomic<uint32_t> g_wdEvals; extern std::atomic<int> g_wdPos;
  g_wdEvals.fetch_add(1); g_wdPos.store(10);
  if(!g_logHookLive){ g_logHookLive=true; Log("NGX EvaluateFeature hook live"); }

  // Filter out sl.dlss_g's OWN evaluates (they carry DLSSG params; ours must only snoop
  // the game's DLSS-SR). Without this, generation re-enters the snoop with its own frames.
  bool isDlssg=false;
  if(params && p_GetVoidPointer){
    void* bb=nullptr;
    if(p_GetVoidPointer(const_cast<NVSDK_NGX_Parameter*>(params),"DLSSG.Backbuffer",&bb)==NGX_Success && bb)
      isDlssg=true;
  }
  if(isDlssg){ g_inEval=false; return o_NgxEvaluate(cmd,h,params,cb); }
  int featureFlags=-1;uint64_t featureGeneration=0;
  {std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(h);if(feature!=g_srFeatures.end()){featureFlags=feature->second.flags;featureGeneration=feature->second.generation;}}
  // The handle must come from a successful SR creation. Other NGX features
  // and failed creations cannot inherit whichever flags were read last.
  if(featureFlags<0){g_inEval=false;g_wdPos.store(0);return o_NgxEvaluate(cmd,h,params,cb);}
  std::lock_guard<std::mutex> srLock(g_srMutex);
  const bool fsrChosen=GameFsrChosen();
  static int lastChoice=-1;const bool upscalerSwitched=lastChoice>=0 && lastChoice!=int(fsrChosen);
  if(upscalerSwitched)Log("Game upscaler switched live to %s",fsrChosen?"FSR":"DLSS");
  lastChoice=int(fsrChosen);g_forceUpscaleReset=upscalerSwitched;
  if(!fsrChosen)ApplySrPreset(cmd,h,const_cast<NVSDK_NGX_Parameter*>(params));
  RetireSrFeatures();
  const NVSDK_NGX_Handle* activeHandle=h;
  {std::lock_guard<std::mutex> lock(g_featureMutex);auto feature=g_srFeatures.find(h);if(feature!=g_srFeatures.end()){featureGeneration=feature->second.generation;activeHandle=feature->second.active;}}
  FrameInputs input{};PreparedFrame prepared{};
  if(params)ReadFrameInputs(params,input,featureFlags);
  const bool qualityTransition=Cfg().provider==FGProvider::DLSSG && input.valid && g_srTransition.Changed(featureGeneration,input.renderW,input.renderH);
  // A live upscaler switch resets history the same way a quality change does (DLSS reads Reset).
  ScopedSrTransition<NVSDK_NGX_Parameter> transition(const_cast<NVSDK_NGX_Parameter*>(params),qualityTransition || (upscalerSwitched && !fsrChosen),p_GetI,p_GetF,SetVirtualI,SetVirtualF);
  if(transition.resetWritten)input.reset=1;
  if(qualityTransition)Log("DLSS SR quality transition: generation=%llu render=%ux%u gameReset=%d resetApplied=%d preExposure=%g repaired=%d exposureScale=%g repaired=%d",(unsigned long long)featureGeneration,input.renderW,input.renderH,transition.originalReset,transition.resetWritten,transition.originalPreExposure,transition.preExposureWritten,transition.originalExposureScale,transition.exposureScaleWritten);
  if(!isDlssg && params){
    if(cmd && input.valid){if(!PrepareFrameData(cmd,input,prepared))CommitRdrCamera(false);}
    else InvalidateRdrCameraHistory();
  }

  DlssNrFrame nrFrame{};
  NVSDK_NGX_Resource_VK preColorRes{};
  ScopedPreDlssColor preColorGuard{const_cast<NVSDK_NGX_Parameter*>(params),p_GetVoidPointer,p_GetUI,SetVirtualPtr,SetVirtualUI};
  if(!isDlssg && cmd && params && input.valid && p_GetVoidPointer){
    nrFrame.depthImage=input.depthImage;
    nrFrame.depthView=input.depthView;
    nrFrame.depthFormat=input.depthFormat;
    nrFrame.depthW=input.depthW;
    nrFrame.depthH=input.depthH;
    nrFrame.depthX=input.depthX;
    nrFrame.depthY=input.depthY;
    nrFrame.renderW=input.renderW;
    nrFrame.renderH=input.renderH;
    nrFrame.mvecImage=input.mvecImage;
    nrFrame.mvecView=input.mvecView;
    nrFrame.mvecFormat=input.mvecFormat;
    nrFrame.mvecW=input.mvecW;
    nrFrame.mvecH=input.mvecH;
    nrFrame.mvecX=input.mvecX;
    nrFrame.mvecY=input.mvecY;
    nrFrame.activeMvW=input.activeMvW;
    nrFrame.activeMvH=input.activeMvH;
    nrFrame.mvScaleX=input.mvScaleX;
    nrFrame.mvScaleY=input.mvScaleY;
    nrFrame.featureFlags=input.featureFlags;
    nrFrame.reset=input.reset;
    void* colPtr=nullptr;
    if(p_GetVoidPointer(const_cast<NVSDK_NGX_Parameter*>(params),"Color",&colPtr)==NGX_Success && colPtr){
      auto* colRes=reinterpret_cast<NVSDK_NGX_Resource_VK*>(colPtr);
      if(colRes->Type==0){
        auto& civ=colRes->Resource.ImageViewInfo;
        ImageState colInfo{};
        VkFormat colFmt=civ.Format;
        uint32_t colW=civ.Width,colH=civ.Height;
        if((colFmt==VK_FORMAT_UNDEFINED || !colW || !colH) && civ.Image && FindImageInfo(civ.Image,colInfo)){
          if(colFmt==VK_FORMAT_UNDEFINED)colFmt=colInfo.format;
          if(!colW)colW=colInfo.width;
          if(!colH)colH=colInfo.height;
        }
        ImageState colState{};
        VkImageLayout colLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if(civ.Image && FindImageState(cmd,civ.Image,colState) && colState.layout!=VK_IMAGE_LAYOUT_UNDEFINED)colLayout=colState.layout;
        unsigned colX=0,colY=0;
        if(p_GetUI){p_GetUI(const_cast<NVSDK_NGX_Parameter*>(params),"DLSS.Input.Color.Subrect.Base.X",&colX);p_GetUI(const_cast<NVSDK_NGX_Parameter*>(params),"DLSS.Input.Color.Subrect.Base.Y",&colY);}
        nrFrame.colorImage=civ.Image;
        nrFrame.colorView=civ.ImageView;
        nrFrame.colorFormat=colFmt;
        nrFrame.colorLayout=colLayout;
        nrFrame.colorW=colW;
        nrFrame.colorH=colH;
        nrFrame.colorX=colX;
        nrFrame.colorY=colY;
        VkImage preImg{};VkImageView preView{};VkFormat preFmt{};uint32_t preW=0,preH=0;
        if(DlssNrApplyPreDlss(cmd,nrFrame,preImg,preView,preFmt,preW,preH)){
          preColorRes.Resource.ImageViewInfo={preView,preImg,{VK_IMAGE_ASPECT_COLOR_BIT,0u,1u,0u,1u},preFmt,preW,preH};
          preColorRes.Type=0;
          preColorRes.ReadWrite=false;
          preColorGuard.Override(&preColorRes);
        }
      }
    }
  }

  g_wdPos.store(11);
  const bool fsrRecorded=fsrChosen && FsrForDlss(cmd,h,params,featureFlags,input);
  g_fsrForDlssActive.store(fsrRecorded);
  NVSDK_NGX_Result r = fsrRecorded?NGX_Success:o_NgxEvaluate(cmd,activeHandle,params,cb);
  preColorGuard.Restore();
  transition.Restore();
  dlssActivity.Completed(GetTickCount64(),r==NGX_Success && input.valid);
  if(Cfg().provider==FGProvider::DLSSG && input.valid)g_srTransition.Commit(featureGeneration,input.renderW,input.renderH,r==NGX_Success);
  g_wdPos.store(12);
  if(Cfg().provider==FGProvider::DLSSG)CommitFrameData(cmd,prepared,r==NGX_Success);
  if(IsNativeFsr(Cfg().provider) || IsNativeAnr(Cfg().provider)){const bool accepted=prepared.ready && r==NGX_Success;if(accepted)g_evalSeen.store(true);CommitRdrCamera(accepted);}
  if(IsDX12Bridge(Cfg().provider)){
    // A recorded snapshot is accepted only after the game's SR evaluation
    // succeeds. Without this commit, ApplyNeutralCamera resets EVERY frame.
    const bool accepted=prepared.ready && r==NGX_Success;
    XessEvalResult(cmd,accepted);CommitRdrCamera(accepted);
  }

  // AFTER orig: SR wrote Output before final color processing; its optional tag defaults off.
  if(!isDlssg && r==NGX_Success && cmd && params && input.valid && p_GetVoidPointer){
    void* outPtr=nullptr;
    if(p_GetVoidPointer(const_cast<NVSDK_NGX_Parameter*>(params),"Output",&outPtr)==NGX_Success && outPtr){
      auto* res=reinterpret_cast<NVSDK_NGX_Resource_VK*>(outPtr);
      auto& iv=res->Resource.ImageViewInfo;
      VkFormat outFmt=iv.Format;
      uint32_t outW=iv.Width,outH=iv.Height;
      if((outFmt==VK_FORMAT_UNDEFINED || !outW || !outH) && iv.Image){
        ImageState outInfo{};
        if(FindImageInfo(iv.Image,outInfo)){
          if(outFmt==VK_FORMAT_UNDEFINED)outFmt=outInfo.format;
          if(!outW)outW=outInfo.width;
          if(!outH)outH=outInfo.height;
        }
      }
      if(iv.Image && iv.ImageView && outFmt!=VK_FORMAT_UNDEFINED && outW && outH){
        nrFrame.outputImage=iv.Image;
        nrFrame.outputView=iv.ImageView;
        nrFrame.outputFormat=outFmt;
        nrFrame.outW=outW;
        nrFrame.outH=outH;
        ImageState dInfo{},dState{},mInfo{},mState{};
        if(input.depthImage){
          FindImageInfo(input.depthImage,dInfo);
          if(!FindImageState(cmd,input.depthImage,dState,input.depthAspect) || dState.layout==VK_IMAGE_LAYOUT_UNDEFINED)
            dState.layout=FindReadableFallbackLayout(input.depthImage,true);
        }
        if(input.mvecImage){
          FindImageInfo(input.mvecImage,mInfo);
          if(!FindImageState(cmd,input.mvecImage,mState,input.mvecAspect) || mState.layout==VK_IMAGE_LAYOUT_UNDEFINED)
            mState.layout=FindReadableFallbackLayout(input.mvecImage,false);
        }
        DlssNrRecordFinishedInputs(cmd,nrFrame,dState.layout,dInfo.usage,mState.layout,mInfo.usage,g_nrEvalSerial.fetch_add(1,std::memory_order_relaxed)+1u);
        DlssNrApply(cmd,nrFrame);
      }
      if(FrameProbeEnabled() && prepared.ready && iv.Image){ImageState outputState{};if(FindImageState(cmd,iv.Image,outputState))FrameProbeRecord(cmd,FrameProbeKind::Output,iv.Image,outputState.layout,0,0,iv.Width,iv.Height,prepared.index);else{static bool noted=false;if(!noted){noted=true;Log("Frame probe: DLSS output layout unknown in this command");}}}
      if(iv.Image && iv.ImageView && iv.Format!=VK_FORMAT_UNDEFINED)
        TagHUDLessColor(prepared.ready && r==NGX_Success?prepared.index:0,cmd,iv.Image,iv.ImageView,iv.Format,iv.Width,iv.Height);
    }
  }
  g_inEval=false;
  g_wdPos.store(0);
  return r;
}

// Feature creation is transactional too. Flags belong to the returned SR
// handle, not a global last-created feature or a failed creation attempt.
static void PrepareSrCreate(unsigned id,NVSDK_NGX_Parameter* params){
  if(id!=1 || !params)return;
  const unsigned wanted=WantedSrPreset();
  if(wanted)SetSrPresetHints(params,wanted);
  const auto scaleMode=ClampUpscaleScaleMode(LiveResolutionScale());
  if(scaleMode!=UpscaleScaleMode::GameDefault)SetVirtualI(params,"PerfQualityValue",UpscaleNgxPerfQuality(scaleMode));
}
using OptimalSettingsFn=NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter*);
static std::atomic<OptimalSettingsFn> g_origOptimalSettings{nullptr};
static std::mutex g_optCallbackMutex;
static NVSDK_NGX_Result __cdecl h_OptimalSettingsCallback(NVSDK_NGX_Parameter* p){
  OptimalSettingsFn orig=g_origOptimalSettings.load(std::memory_order_acquire);
  NVSDK_NGX_Result r=orig?orig(p):NGX_Success;
  const auto mode=ClampUpscaleScaleMode(LiveResolutionScale());
  if(mode!=UpscaleScaleMode::GameDefault && p){
    unsigned dispW=0,dispH=0;
    if(GetVirtualUI(p,"Width",&dispW)==NGX_Success && GetVirtualUI(p,"Height",&dispH)==NGX_Success && dispW && dispH){
      uint32_t rw=dispW,rh=dispH;
      ComputeScaledDimensions(dispW,dispH,mode,rw,rh);
      SetVirtualUI(p,"OutWidth",rw);SetVirtualUI(p,"OutHeight",rh);
      SetVirtualUI(p,"DLSS.Get.Dynamic.Max.Render.Width",dispW);SetVirtualUI(p,"DLSS.Get.Dynamic.Max.Render.Height",dispH);
      SetVirtualUI(p,"DLSS.Get.Dynamic.Min.Render.Width",rw);SetVirtualUI(p,"DLSS.Get.Dynamic.Min.Render.Height",rh);
      SetVirtualF(p,"Sharpness",0.f);
      static std::atomic<int> logs{0};
      if(logs.fetch_add(1)<6)Log("Resolution scale (DLSS/FSR slot): mode=%d display=%ux%u -> render=%ux%u",(int)mode,dispW,dispH,rw,rh);
      return NGX_Success;
    }
  }
  return r;
}
static void PatchOptimalSettings(NVSDK_NGX_Parameter* p){
  if(!p || !*reinterpret_cast<void***>(p))return;
  void* cb=nullptr;
  if(GetVirtualVoid(p,"DLSSOptimalSettingsCallback",&cb)==NGX_Success && cb && cb!=(void*)&h_OptimalSettingsCallback){
    std::lock_guard<std::mutex> lock(g_optCallbackMutex);
    g_origOptimalSettings.store(reinterpret_cast<OptimalSettingsFn>(cb),std::memory_order_release);
    SetVirtualPtr(p,"DLSSOptimalSettingsCallback",(void*)&h_OptimalSettingsCallback);
    static std::atomic<bool> noted{false};
    if(!noted.exchange(true))Log("Resolution scale: hooked DLSSOptimalSettingsCallback=%p (orig=%p)",(void*)&h_OptimalSettingsCallback,cb);
  }
}
using GetParamsFn=NVSDK_NGX_Result(__cdecl*)(NVSDK_NGX_Parameter**);
static GetParamsFn o_GetCapParams{},o_GetParams{};
static NVSDK_NGX_Result __cdecl h_GetCapParams(NVSDK_NGX_Parameter** out){
  const auto r=o_GetCapParams(out);
  if(r==NGX_Success && out && *out)PatchOptimalSettings(*out);
  return r;
}
static NVSDK_NGX_Result __cdecl h_GetParams(NVSDK_NGX_Parameter** out){
  const auto r=o_GetParams(out);
  if(r==NGX_Success && out && *out)PatchOptimalSettings(*out);
  return r;
}
static void RegisterSrFeature(VkDevice device,unsigned id,NVSDK_NGX_Parameter* params,NVSDK_NGX_Handle** handle,NVSDK_NGX_Result result){
  if(result!=NGX_Success || !handle || !*handle)return;
  int flags=-1;
  if(id==1 && params && p_GetI)p_GetI(params,"DLSS.Feature.Create.Flags",&flags);
  SrCreateValues values{};
  if(flags>=0 && p_GetUI && p_GetI){
    p_GetUI(params,"Width",&values.width);p_GetUI(params,"Height",&values.height);
    p_GetUI(params,"OutWidth",&values.outWidth);p_GetUI(params,"OutHeight",&values.outHeight);
    p_GetUI(params,"CreationNodeMask",&values.creationMask);p_GetUI(params,"VisibilityNodeMask",&values.visibilityMask);
    p_GetI(params,"PerfQualityValue",&values.perfQuality);p_GetI(params,"RTXValue",&values.rtx);
    p_GetI(params,"DLSS.Enable.Output.Subrects",&values.subrects);
  }
  const unsigned preset=WantedSrPreset();
  {std::lock_guard<std::mutex> lock(g_featureMutex);g_srFeatures.erase(*handle);if(flags>=0)g_srFeatures[*handle]={flags,++g_srGeneration,*handle,values,device,preset};}
  if(flags>=0){
    g_srPresetApplied=preset;g_srPresetActive=true;
    g_srCreateFlags.store(flags);unsigned w=0,h=0,ow=0,oh=0;
    if(p_GetUI){p_GetUI(params,"Width",&w);p_GetUI(params,"Height",&h);p_GetUI(params,"OutWidth",&ow);p_GetUI(params,"OutHeight",&oh);}
    Log("FG input pipeline v2: accepted SR handle=%p flags=0x%x render=%ux%u output=%ux%u",(void*)*handle,flags,w,h,ow,oh);
  }
}
static NVSDK_NGX_Result __cdecl h_NgxCreateFeature(VkCommandBuffer cmd,unsigned id,NVSDK_NGX_Parameter* params,NVSDK_NGX_Handle** handle){
  if(!IsGpuBlocked())PrepareSrCreate(id,params);
  const auto result=o_NgxCreateFeature(cmd,id,params,handle);
  if(!IsGpuBlocked())RegisterSrFeature(nullptr,id,params,handle,result);return result;
}
static NVSDK_NGX_Result __cdecl h_CreateFeature1(VkDevice device,VkCommandBuffer cmd,unsigned id,NVSDK_NGX_Parameter* params,NVSDK_NGX_Handle** handle){
  if(!IsGpuBlocked())PrepareSrCreate(id,params);
  const auto result=originalCreateFeature1(device,cmd,id,params,handle);
  if(!IsGpuBlocked())RegisterSrFeature(device,id,params,handle,result);return result;
}
static FARPROC WINAPI h_EarlyNgxGetProc(HMODULE module,LPCSTR name){
  // Zero-Win32 fast-path: skip loader-lock / GetLastError churn on all non-NGX lookups (e.g. Social Club / CRT).
  if(!name || reinterpret_cast<uintptr_t>(name)<65536 || strncmp(name,"NVSDK_NGX_",10)!=0)
    return g_realGetProc(module,name);
  // The stand-in NGX core (no NVIDIA driver): the game's DLSS calls reach the same detours.
  if(module && module==NgxStandinModule()){
    FARPROC own=NgxStandinProc(name);if(!own)return g_realGetProc(module,name);
    if(!strcmp(name,"NVSDK_NGX_VULKAN_EvaluateFeature") || !strcmp(name,"NVSDK_NGX_VULKAN_EvaluateFeature_C")){o_NgxEvaluate=(PFN_NgxEvaluateFeature)own;return (FARPROC)&h_NgxEvaluate;}
    if(!strcmp(name,"NVSDK_NGX_VULKAN_CreateFeature")){o_NgxCreateFeature=(PFN_NgxCreateFeature)own;return (FARPROC)&h_NgxCreateFeature;}
    if(!strcmp(name,"NVSDK_NGX_VULKAN_CreateFeature1")){originalCreateFeature1=(CreateFeature1)own;return (FARPROC)&h_CreateFeature1;}
    if(!strcmp(name,"NVSDK_NGX_VULKAN_ReleaseFeature")){o_NgxRelease=(ReleaseFeature)own;g_ngxModule=module;return (FARPROC)&h_NgxRelease;}
    return own;
  }
  FARPROC original=g_realGetProc(module,name);
  if(IsGpuBlocked() || !original)return original;
  struct EarlyLastErrorGuard {
    DWORD err;
    EarlyLastErrorGuard():err(GetLastError()){}
    ~EarlyLastErrorGuard(){SetLastError(err);}
  } lastErrorGuard;
  {
    static const HMODULE selfMod=[](){
      HMODULE m{};
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(&h_EarlyNgxGetProc),&m);
      return m;
    }();
    HMODULE callerMod{};
    if(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(_ReturnAddress()),&callerMod) && callerMod){
      if(callerMod==selfMod || callerMod==GetModuleHandleW(L"RTX40MFGCore.dll") ||
         callerMod==GetModuleHandleW(L"sm86_backend.dll") ||
         g_realGetProc(callerMod,"DlssgProxy_Role")!=nullptr ||
         callerMod==GetModuleHandleW(L"sl.common.dll") || callerMod==GetModuleHandleW(L"sl.dlss_g.dll"))
        return original;
    }
  }
  bool eval=strcmp(name,"NVSDK_NGX_VULKAN_EvaluateFeature")==0;
  bool create=strcmp(name,"NVSDK_NGX_VULKAN_CreateFeature")==0;
  bool create1=strcmp(name,"NVSDK_NGX_VULKAN_CreateFeature1")==0;
  bool release=strcmp(name,"NVSDK_NGX_VULKAN_ReleaseFeature")==0;
  bool getCap=strcmp(name,"NVSDK_NGX_VULKAN_GetCapabilityParameters")==0;
  bool getPar=strcmp(name,"NVSDK_NGX_VULKAN_GetParameters")==0;
  if(!eval && !create && !create1 && !release && !getCap && !getPar)return original;
  wchar_t provider[MAX_PATH]{};GetModuleFileNameW(module,provider,MAX_PATH);
  const wchar_t* providerBase=wcsrchr(provider,L'\\');providerBase=providerBase?providerBase+1:provider;
  if(_wcsicmp(providerBase,L"_nvngx.dll")!=0 && _wcsicmp(providerBase,L"nvngx.dll")!=0)return original;
  if(_wcsnicmp(providerBase,L"sl.",3)==0 || _wcsnicmp(providerBase,L"nvngx_dlssg",11)==0)return original;
  if(getCap){if(!o_GetCapParams)o_GetCapParams=(GetParamsFn)original;return o_GetCapParams==(GetParamsFn)original?(FARPROC)&h_GetCapParams:original;}
  if(getPar){if(!o_GetParams)o_GetParams=(GetParamsFn)original;return o_GetParams==(GetParamsFn)original?(FARPROC)&h_GetParams:original;}
  if(!p_GetVoidPointer){
    forEachNgxModule([&](HMODULE m,const wchar_t*){
      auto getter=(PFN_NgxGetVoidPointer)g_realGetProc(m,"NVSDK_NGX_Parameter_GetVoidPointer");
      if(!getter)return false;p_GetVoidPointer=getter;
      p_GetF=(PFN_NgxGetF)g_realGetProc(m,"NVSDK_NGX_Parameter_GetF");
      p_GetUI=(PFN_NgxGetUI)g_realGetProc(m,"NVSDK_NGX_Parameter_GetUI");
      p_GetI=(PFN_NgxGetI)g_realGetProc(m,"NVSDK_NGX_Parameter_GetI");return true;
    });
  }
  if(!p_GetVoidPointer || !p_GetI)return original;
  g_ngxModule=module;
  if(release){
    if(o_NgxRelease && o_NgxRelease!=(ReleaseFeature)original)return original;
    o_NgxRelease=(ReleaseFeature)original;return (FARPROC)h_NgxRelease;
  }
  if(create1){
    if(originalCreateFeature1 && originalCreateFeature1!=(CreateFeature1)original)return original;
    originalCreateFeature1=(CreateFeature1)original;return (FARPROC)h_CreateFeature1;
  }
  if(eval){
    if(o_NgxEvaluate && o_NgxEvaluate!=(PFN_NgxEvaluateFeature)original)return original;
    o_NgxEvaluate=(PFN_NgxEvaluateFeature)original;return (FARPROC)&h_NgxEvaluate;
  }
  if(o_NgxCreateFeature && o_NgxCreateFeature!=(PFN_NgxCreateFeature)original)return original;
  o_NgxCreateFeature=(PFN_NgxCreateFeature)original;return (FARPROC)&h_NgxCreateFeature;
}
bool InstallEarlyNgxHooks(){
  p_GetVoidPointer=GetVirtualVoid;p_GetF=GetVirtualF;p_GetUI=GetVirtualUI;p_GetI=GetVirtualI;
  g_realGetProc=&GetProcAddress;
  if(DetourTransactionBegin()!=NO_ERROR)return false;
  DetourUpdateThread(GetCurrentThread());
  LONG attach=DetourAttach(&(PVOID&)g_realGetProc,(PVOID)&h_EarlyNgxGetProc);
  if(attach!=NO_ERROR){DetourTransactionAbort();return false;}
  LONG commit=DetourTransactionCommit();Log("Early NGX export routing commit=%ld",commit);return commit==NO_ERROR;
}

// ---- the game's FSR 2.1 (ffx_fsr2_api_x64.dll) ------------------------------------------
// RDR2 loads FSR 2.1 from DLLs, so its context/dispatch calls are interceptable at the export.
// With FSR 2 selected in the game, the dispatch supplies the same inputs the DLSS path reads
// (depth, motion vectors, jitter, scale) and the upscale can run on the FidelityFX SDK 2.4
// upscaler instead (FSR 4 on supported Radeon GPUs, FSR 3.1 elsewhere). Layouts mirror
// shipping RDR2's Release FSR 2.1.2 ABI (see src/fsr2_abi.h).
static fsr2abi::CreateFn o_Fsr2Create{};
static fsr2abi::DispatchFn o_Fsr2Dispatch{};
static fsr2abi::DestroyFn o_Fsr2Destroy{};
struct Fsr2Context {uint32_t flags=0,maxW=0,maxH=0,displayW=0,displayH=0;VkDevice device{};};
static std::mutex g_fsr2Mutex;
static std::unordered_map<const void*,Fsr2Context> g_fsr2Contexts;
PFN_vkGetDeviceProcAddr NativeDeviceProcAddr();
static int Fsr2NgxFlags(uint32_t f){
  int flags=0;
  if(f&fsr2abi::kHDR)flags|=kNgxFlagIsHDR;
  if(!(f&fsr2abi::kDisplayResMV))flags|=kNgxFlagMVLowRes;
  if(f&fsr2abi::kMVJitter)flags|=kNgxFlagMVJittered;
  if(f&fsr2abi::kDepthInverted)flags|=kNgxFlagDepthInverted;
  if(f&fsr2abi::kAutoExposure)flags|=kNgxFlagAutoExposure;
  return flags;
}
static uint32_t FfxState(uint32_t fsr2State){
  uint32_t s=0;
  if(fsr2State&fsr2abi::kStateUAV)s|=1u<<1;          // FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
  if(fsr2State&fsr2abi::kStateComputeRead)s|=1u<<2;  // FFX_API_RESOURCE_STATE_COMPUTE_READ
  if(fsr2State&fsr2abi::kStateCopySrc)s|=1u<<4;      // FFX_API_RESOURCE_STATE_COPY_SRC
  if(fsr2State&fsr2abi::kStateCopyDst)s|=1u<<5;      // FFX_API_RESOURCE_STATE_COPY_DEST
  return s?s:(1u<<2);
}
// False only for a provided image whose creation info is unknown (it cannot be described).
static bool Fsr2Image(const fsr2abi::Resource& r,FfxUpscaleImage& out){
  out=FfxUpscaleImage{};
  if(!r.resource)return true;
  ImageState info{};
  if(!FindImageInfo((VkImage)r.resource,info))return false;
  out.image=(VkImage)r.resource;out.format=info.format;out.usage=info.usage;
  out.width=info.width;out.height=info.height;out.state=FfxState(r.state);
  return true;
}
static void LogFsr2Resource(const char* label,const fsr2abi::Resource& r){
  ImageState info{};const bool known=r.resource && FindImageInfo((VkImage)r.resource,info);
  Log("FSR2 %s: image=%p view=%p state=0x%x desc=%ux%u fmt=%u tracked=%d vkfmt=%d %ux%u usage=0x%x",label,r.resource,(void*)(uintptr_t)r.descriptorData,r.state,r.width,r.height,r.format,known,(int)info.format,info.width,info.height,info.usage);
}
static void ReadFsr2Inputs(VkCommandBuffer,const fsr2abi::DispatchDesc& d,const Fsr2Context& ctx,FrameInputs& input){
  input=FrameInputs{};input.featureFlags=Fsr2NgxFlags(ctx.flags);
  const bool requireView=Cfg().provider==FGProvider::DLSSG;
  auto image=[&](const fsr2abi::Resource& r,VkImage& img,VkImageView& view,VkFormat& fmt,uint32_t& w,uint32_t& h,VkImageAspectFlags& aspect,bool depth)->bool{
    ImageState info{};
    if(!r.resource || (requireView && !r.descriptorData) || !FindImageInfo((VkImage)r.resource,info) || info.format==VK_FORMAT_UNDEFINED)return false;
    img=(VkImage)r.resource;view=(VkImageView)(uintptr_t)r.descriptorData;fmt=info.format;
    w=info.width;h=info.height;aspect=depth?VK_IMAGE_ASPECT_DEPTH_BIT:VK_IMAGE_ASPECT_COLOR_BIT;
    return ValidExtent(w,h);
  };
  const bool depthOk=image(d.depth,input.depthImage,input.depthView,input.depthFormat,input.depthW,input.depthH,input.depthAspect,true);
  const bool mvecOk=image(d.motionVectors,input.mvecImage,input.mvecView,input.mvecFormat,input.mvecW,input.mvecH,input.mvecAspect,false);
  input.renderW=d.renderSize.width?d.renderSize.width:input.depthW;
  input.renderH=d.renderSize.height?d.renderSize.height:input.depthH;
  const bool lowRes=(input.featureFlags&kNgxFlagMVLowRes)!=0;
  input.activeMvW=lowRes?input.renderW:input.mvecW;input.activeMvH=lowRes?input.renderH:input.mvecH;
  const bool rectsOk=depthOk && mvecOk && input.renderW<=input.depthW && input.renderH<=input.depthH &&
      input.activeMvW<=input.mvecW && input.activeMvH<=input.mvecH;
  input.jitterX=d.jitterOffset.x;input.jitterY=d.jitterOffset.y;
  input.mvScaleX=d.motionVectorScale.x;input.mvScaleY=d.motionVectorScale.y;
  input.reset=d.reset?1u:0u;
  const bool scalarsOk=ValidScalars(input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY);
  if(!rectsOk || !scalarsOk){
    char detail[256];snprintf(detail,sizeof(detail),"FSR2 rejected: depth=%d mvec=%d rects=%d scalars=%d jitter=%f/%f scale=%f/%f",depthOk,mvecOk,rectsOk,scalarsOk,input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY);
    InputError(RuntimeErrors::Code::InputInvalid,detail);return;
  }
  InputRecovered(RuntimeErrors::Code::InputInvalid);
  input.valid=true;
  if(!g_logFirstInputs){g_logFirstInputs=true;
    Log("FSR2 inputs first valid: depth %ux%u fmt=%d, mvec %ux%u fmt=%d, render %ux%u jitter=(%.4f,%.4f) mvScale=(%.1f,%.1f) flags=0x%x camera near=%.3f far=%.1f fovY=%.4f",
        input.depthW,input.depthH,(int)input.depthFormat,input.mvecW,input.mvecH,(int)input.mvecFormat,input.renderW,input.renderH,
        input.jitterX,input.jitterY,input.mvScaleX,input.mvScaleY,ctx.flags,d.cameraNear,d.cameraFar,d.cameraFovAngleVertical);}
}
static int32_t __cdecl h_Fsr2Create(void* context,const fsr2abi::ContextDesc* desc){
  const int32_t result=o_Fsr2Create(context,desc);
  if(result==0 && desc){
    Fsr2Context c{desc->flags,desc->maxRenderSize.width,desc->maxRenderSize.height,desc->displaySize.width,desc->displaySize.height,(VkDevice)desc->device};
    {std::lock_guard<std::mutex> lock(g_fsr2Mutex);g_fsr2Contexts[context]=c;}
    g_srCreateFlags.store(Fsr2NgxFlags(c.flags));
    Log("Game FSR 2 context %p: flags=0x%x render<=%ux%u output=%ux%u device=%p",context,c.flags,c.maxW,c.maxH,c.displayW,c.displayH,(void*)c.device);
  }else Log("Game FSR 2 context creation result=%d",result);
  return result;
}
static int32_t __cdecl h_Fsr2Destroy(void* context){
  FfxUpscaleRelease(context);
  {std::lock_guard<std::mutex> lock(g_fsr2Mutex);g_fsr2Contexts.erase(context);}
  Log("Game FSR 2 context %p destroyed",context);
  return o_Fsr2Destroy(context);
}
static thread_local bool g_inFsr2=false;
static int32_t __cdecl h_Fsr2Dispatch(void* context,const fsr2abi::DispatchDesc* d){
  if(!d || g_inFsr2)return o_Fsr2Dispatch(context,d);
  Fsr2Context ctx{};bool known=false;
  {std::lock_guard<std::mutex> lock(g_fsr2Mutex);auto i=g_fsr2Contexts.find(context);if(i!=g_fsr2Contexts.end()){ctx=i->second;known=true;}}
  if(!known)return o_Fsr2Dispatch(context,d);
  g_inFsr2=true;
  VkCommandBuffer cmd=(VkCommandBuffer)d->commandList;
  static unsigned logged=0;
  if(logged<2){++logged;
    Log("FSR2 dispatch %u: cmd=%p render=%ux%u jitter=(%.4f,%.4f) mvScale=(%.2f,%.2f) sharpen=%d/%.2f dt=%.2f preExposure=%.3f reset=%d near=%.3f far=%.1f fovY=%.4f",logged,(void*)cmd,d->renderSize.width,d->renderSize.height,d->jitterOffset.x,d->jitterOffset.y,d->motionVectorScale.x,d->motionVectorScale.y,(int)d->enableSharpening,d->sharpness,d->frameTimeDelta,d->preExposure,(int)d->reset,d->cameraNear,d->cameraFar,d->cameraFovAngleVertical);
    LogFsr2Resource("color",d->color);LogFsr2Resource("depth",d->depth);LogFsr2Resource("motion",d->motionVectors);
    LogFsr2Resource("exposure",d->exposure);LogFsr2Resource("reactive",d->reactive);LogFsr2Resource("composition",d->transparencyAndComposition);LogFsr2Resource("output",d->output);
  }
  static unsigned jitterLogs=0;
  if(jitterLogs<16){++jitterLogs;Log("FSR2 jitter[%u]=(%.4f,%.4f)",jitterLogs,d->jitterOffset.x,d->jitterOffset.y);}
  // Frame generation capture, the same contract as the DLSS-SR evaluate.
  const bool capture=!IsGpuBlocked() && cmd;
  std::unique_lock<std::mutex> srLock(g_srMutex,std::defer_lock);
  FrameInputs input{};PreparedFrame prepared{};
  if(capture){
    extern std::atomic<uint32_t> g_wdEvals;g_wdEvals.fetch_add(1);
    srLock.lock();
    ReadFsr2Inputs(cmd,*d,ctx,input);
    if(input.valid){if(!PrepareFrameData(cmd,input,prepared))CommitRdrCamera(false);}
    else InvalidateRdrCameraHistory();
  }
  // Upscale: the FidelityFX SDK upscaler, or the game's FSR 2 when it is off or unavailable.
  bool replaced=false;
  if(Cfg().fsrUpscaler!=FSRUpscaler::Game && cmd && ctx.device){
    FfxUpscaleSetup setup{};
    setup.device=ctx.device;setup.physical=gPhysicalDevice;setup.getDeviceProc=NativeDeviceProcAddr();
    setup.flags=ctx.flags&0x7Fu;setup.maxRenderW=ctx.maxW;setup.maxRenderH=ctx.maxH;setup.displayW=ctx.displayW;setup.displayH=ctx.displayH;
    FfxUpscaleCall call{};call.cmd=cmd;
    const bool described=Fsr2Image(d->color,call.color) && Fsr2Image(d->depth,call.depth) && Fsr2Image(d->motionVectors,call.motion) &&
        Fsr2Image(d->exposure,call.exposure) && Fsr2Image(d->reactive,call.reactive) &&
        Fsr2Image(d->transparencyAndComposition,call.composition) && Fsr2Image(d->output,call.output);
    if(described && setup.physical && setup.getDeviceProc && call.color.image && call.depth.image && call.motion.image && call.output.image){
      call.jitterX=d->jitterOffset.x;call.jitterY=d->jitterOffset.y;
      call.mvScaleX=d->motionVectorScale.x;call.mvScaleY=d->motionVectorScale.y;
      call.renderW=d->renderSize.width;call.renderH=d->renderSize.height;
      call.sharpen=d->enableSharpening;call.sharpness=d->sharpness;
      call.frameTimeMs=d->frameTimeDelta;call.preExposure=d->preExposure;call.reset=d->reset;
      call.cameraNear=d->cameraNear;call.cameraFar=d->cameraFar;call.fovY=d->cameraFovAngleVertical;
      replaced=FfxUpscaleDispatch(context,setup,call,Cfg().fsrUpscaler==FSRUpscaler::FSR3);
    }else{static bool noted=false;if(!noted){noted=true;Log("FFX upscaler: game FSR 2 inputs not fully described (described=%d physical=%p gdpa=%p); game FSR 2 kept",described,(void*)setup.physical,(void*)setup.getDeviceProc);}}
  }
  const int32_t result=replaced?0:o_Fsr2Dispatch(context,d);
  if(capture){
    dlssActivity.Completed(GetTickCount64(),result==0 && input.valid);
    if(Cfg().provider==FGProvider::DLSSG)CommitFrameData(cmd,prepared,result==0);
    if(IsDX12Bridge(Cfg().provider)){const bool accepted=prepared.ready && result==0;XessEvalResult(cmd,accepted);CommitRdrCamera(accepted);}
    if(IsNativeFsr(Cfg().provider) || IsNativeAnr(Cfg().provider)){const bool accepted=prepared.ready && result==0;if(accepted)g_evalSeen.store(true);CommitRdrCamera(accepted);}
    if(result==0 && input.valid && d->output.resource && d->output.descriptorData){
      ImageState out{};
      if(FindImageInfo((VkImage)d->output.resource,out))
        TagHUDLessColor(prepared.ready?prepared.index:0,cmd,(VkImage)d->output.resource,(VkImageView)(uintptr_t)d->output.descriptorData,out.format,out.width,out.height);
    }
  }
  g_inFsr2=false;
  return result;
}
using Fsr2RatioFn=float(__cdecl*)(int);
using Fsr2ResFn=int32_t(__cdecl*)(uint32_t*,uint32_t*,uint32_t,uint32_t,int);
static Fsr2RatioFn o_Fsr2Ratio{};
static Fsr2ResFn o_Fsr2Res{};
static float __cdecl h_Fsr2Ratio(int qualityMode){
  const auto mode=ClampUpscaleScaleMode(LiveResolutionScale());
  if(mode!=UpscaleScaleMode::GameDefault)return UpscaleFsrRatio(mode);
  return o_Fsr2Ratio(qualityMode);
}
static int32_t __cdecl h_Fsr2Res(uint32_t* rw,uint32_t* rh,uint32_t dw,uint32_t dh,int qualityMode){
  const auto mode=ClampUpscaleScaleMode(LiveResolutionScale());
  if(mode!=UpscaleScaleMode::GameDefault && rw && rh && dw && dh){
    ComputeScaledDimensions(dw,dh,mode,*rw,*rh);
    static std::atomic<int> logs{0};
    if(logs.fetch_add(1)<6)Log("Resolution scale (Game FSR 2): mode=%d display=%ux%u -> render=%ux%u",(int)mode,dw,dh,*rw,*rh);
    return 0;
  }
  return o_Fsr2Res(rw,rh,dw,dh,qualityMode);
}
static std::atomic<bool> g_fsr2Hooked{false};
static void AttachFsr2(HMODULE module){
  if(!module || g_fsr2Hooked.exchange(true))return;
  auto resolve=g_realGetProc?g_realGetProc:&GetProcAddress;
  o_Fsr2Create=(fsr2abi::CreateFn)resolve(module,"ffxFsr2ContextCreate");
  o_Fsr2Dispatch=(fsr2abi::DispatchFn)resolve(module,"ffxFsr2ContextDispatch");
  o_Fsr2Destroy=(fsr2abi::DestroyFn)resolve(module,"ffxFsr2ContextDestroy");
  o_Fsr2Ratio=(Fsr2RatioFn)resolve(module,"ffxFsr2GetUpscaleRatioFromQualityMode");
  o_Fsr2Res=(Fsr2ResFn)resolve(module,"ffxFsr2GetRenderResolutionFromQualityMode");
  if(!o_Fsr2Create || !o_Fsr2Dispatch || !o_Fsr2Destroy){Log("Game FSR 2 exports missing; FSR 2 left untouched");return;}
  if(DetourTransactionBegin()!=NO_ERROR)return;
  DetourUpdateThread(GetCurrentThread());
  DetourAttach(&(PVOID&)o_Fsr2Create,(PVOID)h_Fsr2Create);
  DetourAttach(&(PVOID&)o_Fsr2Dispatch,(PVOID)h_Fsr2Dispatch);
  DetourAttach(&(PVOID&)o_Fsr2Destroy,(PVOID)h_Fsr2Destroy);
  if(o_Fsr2Ratio)DetourAttach(&(PVOID&)o_Fsr2Ratio,(PVOID)h_Fsr2Ratio);
  if(o_Fsr2Res)DetourAttach(&(PVOID&)o_Fsr2Res,(PVOID)h_Fsr2Res);
  const LONG commit=DetourTransactionCommit();
  Log("Game FSR 2 hooks: commit=%ld",commit);
}
// ntdll loader notification (documented in MSDN: LdrRegisterDllNotification).
struct DllUnicode {USHORT Length,MaximumLength;PWSTR Buffer;};
struct DllNotificationLoaded {ULONG Flags;const DllUnicode* FullDllName;const DllUnicode* BaseDllName;PVOID DllBase;ULONG SizeOfImage;};
using DllNotificationFn=VOID(CALLBACK*)(ULONG,const DllNotificationLoaded*,PVOID);
using LdrRegisterFn=LONG(NTAPI*)(ULONG,DllNotificationFn,PVOID,PVOID*);
static VOID CALLBACK Fsr2DllNotification(ULONG reason,const DllNotificationLoaded* data,PVOID){
  if(reason!=1 || !data || !data->BaseDllName || !data->BaseDllName->Buffer)return;   // 1 = loaded
  const auto* name=data->BaseDllName;
  if(name->Length/sizeof(wchar_t)==20 && _wcsnicmp(name->Buffer,L"ffx_fsr2_api_x64.dll",20)==0){
    const DWORD savedErr=GetLastError();
    AttachFsr2((HMODULE)data->DllBase);
    SetLastError(savedErr);
  }
}
bool InstallFsr2Hooks(){
  if(HMODULE loaded=GetModuleHandleW(L"ffx_fsr2_api_x64.dll")){AttachFsr2(loaded);return true;}
  auto reg=(LdrRegisterFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"LdrRegisterDllNotification");
  static PVOID cookie{};
  const bool ok=reg && reg(0,Fsr2DllNotification,nullptr,&cookie)==0;
  Log("Game FSR 2: waiting for ffx_fsr2_api_x64.dll (notification %s)",ok?"registered":"failed");
  return ok;
}
NativeInputReset ResetNativeFGInputs(unsigned preset){
  // Lock order matches the SR producer: SR -> frame queue -> association.
  // Never block presentation waiting for a worker to finish recording.
  std::unique_lock<std::mutex> sr(g_srMutex,std::try_to_lock);
  if(!sr.owns_lock())return NativeInputReset::Busy;
  std::lock_guard<std::mutex> queue(g_qMutex);
  for(uint32_t i=0;i<g_qCount;++i)if(g_q[(g_qHead+i)%kQCap].recording)return NativeInputReset::Busy;
  const bool reset=RestartNativeFGResources(preset);
  for(auto& slot:g_q)if(slot.index)CancelRenderReprojection(slot.index);
  {std::lock_guard<std::mutex> association(g_associationMutex);g_association=FrameAssociation{};}
  NativeHudReset();
  for(auto& slot:g_q)slot=FrameSlot{};
  g_qHead=g_qCount=0;g_loadingPresent=FrameSlot{};
  g_presentIndex=0;g_presentHasInputs=g_presentQueued=g_presentReady=false;
  g_presentDecision={};g_history=FrameHistory{};g_evalSeen.store(false);
  ResetFrameCameraHistory();
  return reset?NativeInputReset::Complete:NativeInputReset::Failed;
}
void NgxProbeTick(){
  if(g_hooked) return;
  if(g_probeDelay-->0) return;
  g_probeDelay=120;
  HMODULE found{}; const wchar_t* foundName=nullptr;
  auto resolve=g_realGetProc?g_realGetProc:&GetProcAddress;
  forEachNgxModule([&](HMODULE m, const wchar_t* name){
    wchar_t path[MAX_PATH]{};GetModuleFileNameW(m,path,MAX_PATH);const wchar_t* base=wcsrchr(path,L'\\');base=base?base+1:path;
    if(_wcsicmp(base,L"_nvngx.dll")!=0 && _wcsicmp(base,L"nvngx.dll")!=0)return false;
    if(!resolve(m,"NVSDK_NGX_VULKAN_EvaluateFeature")) return false;
    found=m; foundName=name; return true; });
  if(!found) return;
  if(g_hooked)return;
  o_NgxEvaluate=(PFN_NgxEvaluateFeature)resolve(found,"NVSDK_NGX_VULKAN_EvaluateFeature");
  o_NgxCreateFeature=(PFN_NgxCreateFeature)resolve(found,"NVSDK_NGX_VULKAN_CreateFeature");
  originalCreateFeature1=(CreateFeature1)resolve(found,"NVSDK_NGX_VULKAN_CreateFeature1");
  o_NgxRelease=(ReleaseFeature)resolve(found,"NVSDK_NGX_VULKAN_ReleaseFeature");
  if(o_NgxEvaluate==h_NgxEvaluate || o_NgxCreateFeature==h_NgxCreateFeature)return;
  // param getters can live in a different module - probe independently
  forEachNgxModule([&](HMODULE m, const wchar_t*){
    auto gp=(PFN_NgxGetVoidPointer)resolve(m,"NVSDK_NGX_Parameter_GetVoidPointer");
    if(!gp) return false;
    p_GetVoidPointer=gp;
    p_GetF=(PFN_NgxGetF)resolve(m,"NVSDK_NGX_Parameter_GetF");
    p_GetUI=(PFN_NgxGetUI)resolve(m,"NVSDK_NGX_Parameter_GetUI");
    p_GetI=(PFN_NgxGetI)resolve(m,"NVSDK_NGX_Parameter_GetI");
    return true; });
  if(!p_GetVoidPointer || !p_GetF || !p_GetI || !p_GetUI)return;
  if((GetModuleHandleW(L"RTX40MFGCore.dll") || GetModuleHandleW(L"sm86_backend.dll")) && g_realGetProc){
    g_hooked=true;
    Log("NGX hooks: preserved unlock entry detours on %S via early GetProcAddress routing (eval=%p create=%p getters=%p/%p/%p)",
        foundName?foundName:L"?",(void*)o_NgxEvaluate,(void*)o_NgxCreateFeature,
        (void*)p_GetVoidPointer,(void*)p_GetF,(void*)p_GetUI);
    return;
  }
  DetourTransactionBegin(); DetourUpdateThread(GetCurrentThread());
  DetourAttach(&(PVOID&)o_NgxEvaluate,(PVOID)h_NgxEvaluate);
  if(o_NgxCreateFeature) DetourAttach(&(PVOID&)o_NgxCreateFeature,(PVOID)h_NgxCreateFeature);
  if(originalCreateFeature1)DetourAttach(&(PVOID&)originalCreateFeature1,(PVOID)h_CreateFeature1);
  if(o_NgxRelease)DetourAttach(&(PVOID&)o_NgxRelease,(PVOID)h_NgxRelease);
  LONG rc=DetourTransactionCommit();
  g_hooked=(rc==NO_ERROR);
  Log("NGX hooks: module=%S commit=%ld eval=%p create=%p getters=%p/%p/%p",
      foundName?foundName:L"?",rc,(void*)o_NgxEvaluate,(void*)o_NgxCreateFeature,
      (void*)p_GetVoidPointer,(void*)p_GetF,(void*)p_GetUI);
}

// ---- present-thread half of the marker ladder ------------------------------------------
// Present markers MUST be on the present thread with the frame's token: sl.reflex turns our
// ePresentStart into latency.markerPresentFrame, which is how DLSS-G finds this frame's
// tags+constants (guide 8.0: "markers ePresentStart/ePresentEnd must provide correct frame
// index so that it can be matched" to the constants).
void ForgetFGCommand(VkCommandBuffer cmd){if(IsDX12Bridge(Cfg().provider))XessForget(cmd);if(IsNativeAnr(Cfg().provider))AnrForgetCommand(cmd);if(UsesNativeLoader(Cfg().provider))HudCaptureForgetCommand(cmd);NativeHudForget(cmd);InputCaptureForget(cmd);RenderReprojectionForget(cmd);std::lock_guard<std::mutex> lock(g_associationMutex);g_association.Forget((uint64_t)(uintptr_t)cmd);}
void ExecuteFGCommands(VkCommandBuffer cmd,uint32_t n,const VkCommandBuffer* secondary){if(IsDX12Bridge(Cfg().provider))XessExecute(cmd,n,secondary);if(IsNativeAnr(Cfg().provider))AnrExecuteCommands(cmd,n,secondary);if(UsesNativeLoader(Cfg().provider))HudCaptureExecuted(cmd,n,secondary);NativeHudExecute(cmd,n,secondary);InputCaptureExecuted(cmd,n,secondary);RenderReprojectionExecuted(cmd,n,secondary);std::vector<uint64_t> children;for(uint32_t i=0;i<n;++i)children.push_back((uint64_t)(uintptr_t)secondary[i]);std::lock_guard<std::mutex> lock(g_associationMutex);g_association.Execute((uint64_t)(uintptr_t)cmd,children);}
void RecordFGSubmission(VkQueue queue,uint32_t count,const VkSubmitInfo* submits){
 if(!submits || Cfg().provider!=FGProvider::DLSSG)return;
 std::lock_guard<std::mutex> lock(g_associationMutex);
 for(uint32_t i=0;i<count;++i){const auto& s=submits[i];std::vector<uint64_t> commands,signals,waits;
  for(uint32_t j=0;j<s.commandBufferCount;++j)commands.push_back((uint64_t)(uintptr_t)s.pCommandBuffers[j]);
  const VkTimelineSemaphoreSubmitInfo* timeline=nullptr;
  for(auto next=(const VkBaseInStructure*)s.pNext;next;next=next->pNext)if(next->sType==VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO)timeline=(const VkTimelineSemaphoreSubmitInfo*)next;
  for(uint32_t j=0;j<s.waitSemaphoreCount;++j){if(timeline && j<timeline->waitSemaphoreValueCount && timeline->pWaitSemaphoreValues[j]!=0)continue;waits.push_back((uint64_t)(uintptr_t)s.pWaitSemaphores[j]);}
  for(uint32_t j=0;j<s.signalSemaphoreCount;++j){if(timeline && j<timeline->signalSemaphoreValueCount && timeline->pSignalSemaphoreValues[j]!=0)continue;signals.push_back((uint64_t)(uintptr_t)s.pSignalSemaphores[j]);}
  const auto token=g_association.Submit((uint64_t)(uintptr_t)queue,commands,waits,signals);
  if(FrameProbeEnabled())FrameProbeSubmitted(s.commandBufferCount,s.pCommandBuffers,token);
  NativeHudSubmit(s.commandBufferCount,s.pCommandBuffers,token);
 }
}
void RecordFGSubmission2(VkQueue queue,uint32_t count,const VkSubmitInfo2* submits){
 if(!submits || Cfg().provider!=FGProvider::DLSSG)return;
 std::lock_guard<std::mutex> lock(g_associationMutex);
 for(uint32_t i=0;i<count;++i){const auto& s=submits[i];std::vector<uint64_t> commands,signals,waits;
  for(uint32_t j=0;j<s.commandBufferInfoCount;++j)commands.push_back((uint64_t)(uintptr_t)s.pCommandBufferInfos[j].commandBuffer);
  for(uint32_t j=0;j<s.waitSemaphoreInfoCount;++j)if(s.pWaitSemaphoreInfos[j].value==0)waits.push_back((uint64_t)(uintptr_t)s.pWaitSemaphoreInfos[j].semaphore);
  for(uint32_t j=0;j<s.signalSemaphoreInfoCount;++j)if(s.pSignalSemaphoreInfos[j].value==0)signals.push_back((uint64_t)(uintptr_t)s.pSignalSemaphoreInfos[j].semaphore);
  const auto token=g_association.Submit((uint64_t)(uintptr_t)queue,commands,waits,signals);
  for(uint32_t j=0;j<s.commandBufferInfoCount;++j)NativeHudSubmit(1,&s.pCommandBufferInfos[j].commandBuffer,token);
 }
}
bool PresentMarkersBegin(const VkPresentInfoKHR* present,bool generationActive){
  g_presentReady=false;
  g_presentMarkersSent=false;
  g_presentDecision=FrameHistory::Decision{};
  g_presentIndex=0;g_presentHasInputs=false;g_presentQueued=false;g_loadingPresent=FrameSlot{};
  uint32_t submittedFrame=0;
  if(present && present->pWaitSemaphores){std::vector<uint64_t> waits;for(uint32_t i=0;i<present->waitSemaphoreCount;++i)waits.push_back((uint64_t)(uintptr_t)present->pWaitSemaphores[i]);std::lock_guard<std::mutex> lock(g_associationMutex);submittedFrame=g_association.Present(waits);}

  auto& fns = GetSlFns();
  if(!fns.pclSetMarker) return false;
  std::lock_guard<std::mutex> lk(g_qMutex);
  static unsigned associated=0,corrected=0,unavailable=0;
  for(uint32_t i=0;i<g_qCount;){
    const auto& old=g_q[(g_qHead+i)%kQCap];
    if(old.index<=g_lastMarkerIndex && !old.recording && !old.presenting)QRemove(old.index);
    else ++i;
  }
  FrameSlot* exact=submittedFrame?QFind(submittedFrame):nullptr;
  if(exact && exact->index>g_lastMarkerIndex && exact->submitted && !exact->presenting){
    ++associated;
    if(QFront()!=exact){
      ++corrected;
      if(corrected<=5 || corrected%300==0)Log("FG frame association corrected: queued=%u submitted=%u",QFront()?QFront()->index:0,submittedFrame);
      // A newer submission may reach present first. Never evict a slot still
      // recording its resource copies on another worker.
      for(uint32_t i=0;i<g_qCount;){
        const FrameSlot& old=g_q[(g_qHead+i)%kQCap];
        if(old.index==submittedFrame)break;
        if(!old.recording && !old.presenting)QRemove(old.index);else ++i;
      }
      exact=QFind(submittedFrame);
      g_history.Invalidate(FrameHistory::Association);
    }
  }else{
    ++unavailable;
    if(DebugLoggingEnabled() && g_evalSeen.load()){
      static unsigned noChain=0,noSlot=0,notSubmitted=0,presenting=0;
      const char* why=!submittedFrame?"no-chain":!exact?"no-slot":!exact->submitted?"not-submitted":"presenting";
      unsigned& n=!submittedFrame?noChain:!exact?noSlot:!exact->submitted?notSubmitted:presenting;
      if(++n<=10 || n%100==0)Log("FG present without inputs: reason=%s count=%u submitted=%u queued=%u front=%u lastPresented=%u recording=%d",why,n,submittedFrame,g_qCount,QFront()?QFront()->index:0,g_history.Last(),exact?(int)exact->recording:-1);
    }
  }
  if(DebugLoggingEnabled() && (associated+unavailable)%300==0)Log("FG frame association: directMatches=%u corrected=%u unavailable=%u",associated,corrected,unavailable);
  FrameSlot* f=exact && exact->index>g_lastMarkerIndex && exact->submitted && !exact->recording && !exact->presenting?exact:nullptr;
  g_presentHasInputs=f!=nullptr;
  if(!g_presentHasInputs)g_history.Invalidate(FrameHistory::Missing);
  g_presentQueued=g_presentHasInputs;
  // Consume an unused placeholder during loading, otherwise its Streamline
  // token would remain in the queue until the provider recycled the handle.
  if(!f && QFront() && QFront()->index>g_lastMarkerIndex && !QFront()->recording && !QFront()->submitted && !QFront()->presenting){f=QFront();g_presentQueued=true;}
  if(!f){
    if(!NewFrameSlot(g_loadingPresent))return false;
    f=&g_loadingPresent;
  }
  g_presentIndex=f->index;f->presenting=true;
  if(!TokenMatches(*f)){
    f->presenting=false;
    g_presentHasInputs=false;g_presentQueued=false;
    if(!NewFrameSlot(g_loadingPresent))return false;
    f=&g_loadingPresent;f->presenting=true;g_presentIndex=f->index;
  }
  bool ready=g_presentHasInputs;
  if(f->submitted && !ready){
    static unsigned mismatches=0;
    if(++mismatches<=5 || mismatches%120==0)Log("FG present rejected mismatched inputs: presentToken=%u queuedToken=%u occurrences=%u",submittedFrame,f->index,mismatches);
  }
  if(ready){
    sl::Constants renderConstants{};
    g_presentDecision=g_history.Select(submittedFrame,f->index,(uint32_t)*f->tok,f->taggedIndex,f->constantsIndex);
    ready=f->haveConstants && fns.setConstants && g_presentDecision.valid;
    if(ready){
      renderConstants=f->constants;
      ResolveFrameCamera(f->index,renderConstants);
      if(Cfg().cameraSource==CameraSource::Derived || g_lowFpsCameraActive.load(std::memory_order_relaxed)){ApplyLatestCameraMotion(f->index,renderConstants);SetDerivedFrameResult(f->index,true);}
      else if(Cfg().cameraAudit){
        const auto unchanged=renderConstants;
        const bool fit=ResolveRenderReprojection(f->index,renderConstants,Cfg().cameraSource!=CameraSource::Derived);
        if(Cfg().cameraSource==CameraSource::Derived){if(!fit)renderConstants=unchanged;SetDerivedFrameResult(f->index,fit);}else renderConstants=unchanged;
      }
      // Seed the first frame of an enable/resume even if Off-mode presents
      // already consumed FrameHistory's pending reset. Do not reset every slow
      // frame: duration alone does not invalidate a continuous input history.
      // Real game/quality resets, missing inputs and token gaps are preserved.
      if(g_presentDecision.Reset() || !generationActive)renderConstants.reset=sl::Boolean::eTrue;
      InputRecovered(RuntimeErrors::Code::FrameIndex);
    }else{
      char detail[240];snprintf(detail,sizeof(detail),"submitted=%u slot=%u SDK=%u tags=%u constants=%u lastPresented=%u; frame rejected",submittedFrame,f->index,(uint32_t)*f->tok,f->taggedIndex,f->constantsIndex,g_history.Last());
      InputError(RuntimeErrors::Code::FrameIndex,detail);g_history.Invalidate(FrameHistory::IndexMismatch);
    }
    if(ready){
      { static unsigned dumped=0; if(dumped<3){ ++dumped; const auto& k=renderConstants; auto badf=[](float v){ return !(v==v) || v>3.0e38f; };
        Log("FG constants dump: near=%g far=%g fov=%g aspect=%g mvInvalid=%g jitter=%.4f/%.4f mvScale=%.6f/%.6f reset=%d depthInv=%d camMotion=%d mv3d=%d ortho=%d dilated=%d jittered=%d bad[near=%d far=%d fov=%d aspect=%d mvInv=%d]",
          k.cameraNear,k.cameraFar,k.cameraFOV,k.cameraAspectRatio,k.motionVectorsInvalidValue,k.jitterOffset.x,k.jitterOffset.y,k.mvecScale.x,k.mvecScale.y,(int)k.reset,(int)k.depthInverted,(int)k.cameraMotionIncluded,(int)k.motionVectors3D,(int)k.orthographicProjection,(int)k.motionVectorsDilated,(int)k.motionVectorsJittered,badf(k.cameraNear),badf(k.cameraFar),badf(k.cameraFOV),badf(k.cameraAspectRatio),badf(k.motionVectorsInvalidValue)); } }
      const auto result=fns.setConstants(renderConstants,*f->tok,sl::ViewportHandle{0});
      ready=result==sl::Result::eOk;
      if(ready)InputRecovered(RuntimeErrors::Code::ConstantsFailed);
      else InputError(RuntimeErrors::Code::ConstantsFailed,"slSetConstants rejected input-derived render reprojection",(int)result);
      static unsigned contractLogs=0,resetLogs=0;
      const bool reset=renderConstants.reset==sl::Boolean::eTrue;
      const bool logFrame=++contractLogs<=5 || contractLogs%300==0;
      const bool logReset=reset && (++resetLogs<=10 || resetLogs%300==0);
      if(DebugLoggingEnabled() && (logFrame || logReset))Log("FG frame contract: submitted=%u SDK=%u tags=%u constants=%u markers=%u swapchain=%p image=%u reset=%d reasons=0x%x previous=%u setConstants=%d",submittedFrame,(uint32_t)*f->tok,f->taggedIndex,f->constantsIndex,f->index,present && present->swapchainCount && present->pSwapchains?(void*)present->pSwapchains[0]:nullptr,present && present->swapchainCount && present->pImageIndices?present->pImageIndices[0]:UINT32_MAX,reset,g_presentDecision.reasons,g_history.Last(),(int)result);
    }
    // Readiness controls interpolation only. Reflex presentation accounting
    // below stays complete even if these exact inputs are unavailable.
  }
  if(FrameProbeEnabled())FrameProbeTick(f->index);
  NativeHudTag(present,*f->tok,ready?f->index:0,generationActive);
  // Reflex describes presentation, not interpolation. Even without SR inputs
  // this valid placeholder token must be published before the real present.
  // Otherwise SL advances its present counter while markerPresentFrame stays
  // on the previous frame (e.g. 7107 != 7108 at the observed cutscene boundary).
  SimStart(*f); MidMarkers(*f);
  fns.pclSetMarker(sl::PCLMarker::eRenderSubmitEnd,*f->tok);
  fns.pclSetMarker(sl::PCLMarker::ePresentStart,*f->tok);
  g_presentMarkersSent=true;g_lastMarkerIndex=f->index;

  static bool tidChecked=false;
  if(!tidChecked && g_evalTid.load()){ tidChecked=true;
    uint32_t p=(uint32_t)GetCurrentThreadId(), e=g_evalTid.load();
    Log("threads: present tid=%lu, DLSS-SR eval tid=%lu%s", (unsigned long)p, (unsigned long)e,
        p==e ? " (same thread)" : " (DIFFERENT threads - token hand-off is cross-thread)"); }
#if defined(FGVK_FPS_TRACE)
  static ULONGLONG traceAt=0;static unsigned traceReady=0,traceMissing=0,traceResets=0;
  if(ready)++traceReady;else ++traceMissing;
  if(ready && g_presentDecision.Reset())++traceResets;
  const auto traceTick=GetTickCount64();
  if(traceTick>=traceAt){
    traceAt=traceTick+1000;
    Log("INPUT-TRACE marker=%u submitted=%u selected=%u ready=%u missing=%u historyResets=%u reasons=0x%x queued=%u ageMs=%llu",
        g_lastMarkerIndex,submittedFrame,g_presentIndex,traceReady,traceMissing,traceResets,g_presentDecision.reasons,g_qCount,
        (unsigned long long)DLSSInputAgeMs());
    traceReady=traceMissing=traceResets=0;
  }
#endif
  g_presentReady=ready;
  return ready;
}
void PresentMarkersEnd(VkResult result){
  auto& fns = GetSlFns();
  uint32_t nextIndex=0;
  { std::lock_guard<std::mutex> lk(g_qMutex);
    FrameSlot* presented=g_presentQueued?QFind(g_presentIndex):&g_loadingPresent;
    if(FrameSlot* f = presented){
      if(g_presentMarkersSent && fns.pclSetMarker && f->tok && TokenMatches(*f)) fns.pclSetMarker(sl::PCLMarker::ePresentEnd,*f->tok);   // AFTER the real present
      if(g_presentHasInputs){
        g_history.Complete(g_presentDecision,g_presentReady,result==VK_SUCCESS || result==VK_SUBOPTIMAL_KHR);
        CommitRenderReprojection(f->index,g_presentReady && (result==VK_SUCCESS || result==VK_SUBOPTIMAL_KHR));
        CommitFrameCamera(f->index,g_presentReady && (result==VK_SUCCESS || result==VK_SUBOPTIMAL_KHR));
      }
      // Retire marker-only presents too. Late GPU submissions carrying a
      // pre-cutscene token cannot be reused as a newer frame after resume.
      if(g_presentMarkersSent){std::lock_guard<std::mutex> lock(g_associationMutex);g_association.Retire(g_lastMarkerIndex);}
      if(g_presentQueued)QRemove(f->index);
    }
    g_presentIndex=0;g_presentHasInputs=false;g_presentQueued=false;g_presentMarkersSent=false; }
  const bool useReflexSleep = kReflexSleep && fns.reflexSleep;
  if(!useReflexSleep) ApplyFPSCap();
  { std::lock_guard<std::mutex> lk(g_qMutex);
    // Next frame: reuse the slot a pipelined eval already opened, else open it here.
    FrameSlot* n = QFront(); if(!n) n = QPushNew();
    if(n)nextIndex=n->index; }
  if(!nextIndex)return;
  // Optional sleep must use a checked token too. Keep allocation serialized
  // until the SDK has consumed it; otherwise loading can recycle its handle.
  {std::lock_guard<std::mutex> lk(g_qMutex);
    if(FrameSlot* s=QFind(nextIndex);s && TokenMatches(*s)){
      if(useReflexSleep){ApplyNativeFrameBudget();double t0=NowMs();fns.reflexSleep(*s->tok);double d=NowMs()-t0;if(d>g_maxSleepMs)g_maxSleepMs=d;}
      SimStart(*s);
    }
  }
}
bool ConsumeEvalSeen(){ return g_evalSeen.exchange(false); }
bool HasRecentDLSSInput(){return dlssActivity.Recent(GetTickCount64(),(std::max)(Cfg().noDLSSGraceMs,250u));}
uint64_t DLSSInputAgeMs(){return dlssActivity.Age(GetTickCount64());}

}

