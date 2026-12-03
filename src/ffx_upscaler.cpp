// Replaces the game's FSR 2.1 upscale with the AMD FidelityFX SDK 2.4 Vulkan upscaler.
// The SDK picks the provider the GPU accepts: FSR 4 on supported Radeon GPUs, FSR 3.1 elsewhere.
// AMD's signed SDK DLLs ship unmodified in RDR2VulkanFG\FSR4 (binary redistribution licence).
#include "ffx_upscaler.h"
#include "log.h"
#include "config.h"
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "../vendor/amd-ffx-2.4/include/ffx_api.h"
#include "../vendor/amd-ffx-2.4/include/ffx_api_types.h"
#include "../vendor/amd-ffx-2.4/include/ffx_upscale.h"
#include "../vendor/amd-ffx-2.4/include/vk/ffx_api_vk.h"

namespace fgvk {
namespace {
PfnFfxCreateContext createContext{};PfnFfxDestroyContext destroyContext{};
PfnFfxQuery query{};PfnFfxDispatch dispatch{};
std::once_flag loadOnce;bool loaded=false;
std::mutex mutex;

struct Version {uint64_t id=0;std::string name;int major=0,minor=0,patch=0;};
struct Active {
  const void* key=nullptr;
  ffxContext context{};
  FfxUpscaleSetup setup{};
  bool fsr3Only=false;
  std::string wanted;     // requested version when this context was built ("" = best)
  bool failed=false;     // creation failed for this key/setup: the game's FSR 2 runs
  std::string name;
  // Descriptor chain kept alive for the context lifetime (the SDK asks for live pointers).
  ffxCreateContextDescUpscale upscale{};
  ffxCreateBackendVKDesc backend{};
  ffxCreateContextDescUpscaleVersion version{};
  ffxOverrideVersion override{};
};
Active active;
char activeName[64]{};
unsigned dispatchErrors=0;
// A context replaced by a live version change may still be referenced by command buffers in
// flight. It is destroyed only after this many later upscales (far more than the frames the
// game keeps in flight), or when the game releases its DLSS feature after a GPU idle.
constexpr unsigned kRetireAfterDispatches=12;
struct Retired {ffxContext context{};std::string name;unsigned age=0;};
std::vector<Retired> retired;
// Menu-facing state, separate from the dispatch mutex so the menu never waits on a context build.
std::mutex optionsMutex;
std::vector<std::string> offeredNames; // major >= 3, newest first
std::string requested;                  // "" = best available
bool requestedLoaded=false;
std::atomic<bool> fellBack{false};
std::string Requested(){
  std::lock_guard<std::mutex> lock(optionsMutex);
  if(!requestedLoaded){char v[32]{};ReadExperimentSetting("FSRVersion",v,sizeof(v));requested=_stricmp(v,"Best")==0?"":v;requestedLoaded=true;}
  return requested;
}

void Message(uint32_t type,const wchar_t* text){
  static unsigned count=0;if(!text || count>=40)return;++count;
  Log("FFX upscaler %s: %ls",type==FFX_API_MESSAGE_TYPE_ERROR?"error":"warning",text);
}
std::wstring ModuleDirectory(){
  HMODULE self{};wchar_t path[MAX_PATH]{};
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCWSTR)&Message,&self);
  GetModuleFileNameW(self,path,MAX_PATH);
  wchar_t* slash=wcsrchr(path,L'\\');if(slash)*slash=0;
  return path;
}
bool Load(){
  std::call_once(loadOnce,[]{
    const std::wstring dir=ModuleDirectory()+L"\\RDR2VulkanFG\\FSR4\\";
    const DWORD flags=LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32;
    // Load the provider first by absolute path so the loader's by-name lookup finds this copy,
    // never a same-named DLL elsewhere on the search path.
    if(!LoadLibraryExW((dir+L"amd_fidelityfx_upscaler_vk.dll").c_str(),nullptr,flags))
      Log("FFX upscaler: amd_fidelityfx_upscaler_vk.dll missing or not loadable (error %lu)",GetLastError());
    HMODULE loader=LoadLibraryExW((dir+L"amd_fidelityfx_loader_vk.dll").c_str(),nullptr,flags);
    if(!loader){Log("FFX upscaler: amd_fidelityfx_loader_vk.dll missing or not loadable (error %lu); the game's own upscaler kept",GetLastError());return;}
    createContext=(PfnFfxCreateContext)GetProcAddress(loader,"ffxCreateContext");
    destroyContext=(PfnFfxDestroyContext)GetProcAddress(loader,"ffxDestroyContext");
    query=(PfnFfxQuery)GetProcAddress(loader,"ffxQuery");
    dispatch=(PfnFfxDispatch)GetProcAddress(loader,"ffxDispatch");
    loaded=createContext && destroyContext && query && dispatch;
    Log("FFX upscaler: SDK loader %s",loaded?"ready":"incomplete; the game's own upscaler kept");
  });
  return loaded;
}
void ParseVersion(Version& v){
  const char* s=v.name.c_str();while(*s && (*s<'0' || *s>'9'))++s;
  sscanf_s(s,"%d.%d.%d",&v.major,&v.minor,&v.patch);
}
std::vector<Version> Versions(VkDeviceContext& device){
  std::vector<Version> out;
  ffxQueryDescGetVersions q{};q.header.type=FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
  q.createDescType=FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;q.device=&device;
  uint64_t count=0;q.outputCount=&count;
  if(query(nullptr,&q.header)!=FFX_API_RETURN_OK || !count){Log("FFX upscaler: no upscaler versions offered for this GPU");return out;}
  std::vector<uint64_t> ids(count);std::vector<const char*> names(count);
  q.versionIds=ids.data();q.versionNames=names.data();
  if(query(nullptr,&q.header)!=FFX_API_RETURN_OK)return out;
  for(uint64_t i=0;i<count;++i){Version v;v.id=ids[i];v.name=names[i]?names[i]:"?";ParseVersion(v);out.push_back(v);}
  std::stable_sort(out.begin(),out.end(),[](const Version& a,const Version& b){
    if(a.major!=b.major)return a.major>b.major;if(a.minor!=b.minor)return a.minor>b.minor;return a.patch>b.patch;});
  std::string list;for(auto& v:out){if(!list.empty())list+=", ";list+=v.name;}
  Log("FFX upscaler: versions offered: %s",list.c_str());
  {std::lock_guard<std::mutex> lock(optionsMutex);offeredNames.clear();
   for(auto& v:out)if(v.major>=3)offeredNames.push_back(v.name);}
  return out;
}
void DestroyRetired(bool all){
  for(size_t i=0;i<retired.size();){
    if(all || ++retired[i].age>=kRetireAfterDispatches){
      ffxContext context=retired[i].context;destroyContext(&context,nullptr);
      Log("FFX upscaler: replaced %s context released",retired[i].name.c_str());
      retired.erase(retired.begin()+i);
    }else ++i;
  }
}
// Live version change: keep the old context alive until the GPU is done with it.
void RetireActive(){
  if(active.context){retired.push_back({active.context,active.name,0});Log("FFX upscaler: %s replaced; old context kept until the GPU finishes with it",active.name.c_str());}
  active=Active{};activeName[0]=0;
}
void DestroyActive(){
  if(active.context){ffxContext context=active.context;destroyContext(&context,nullptr);Log("FFX upscaler: %s context released",active.name.c_str());}
  active=Active{};activeName[0]=0;
}
bool SameSetup(const FfxUpscaleSetup& a,const FfxUpscaleSetup& b){
  return a.device==b.device && a.flags==b.flags && a.maxRenderW==b.maxRenderW && a.maxRenderH==b.maxRenderH && a.displayW==b.displayW && a.displayH==b.displayH;
}
bool Create(const void* key,const FfxUpscaleSetup& s,bool fsr3Only,const std::string& wanted){
  active=Active{};active.key=key;active.setup=s;active.fsr3Only=fsr3Only;active.wanted=wanted;
  VkDeviceContext device{s.device,s.physical,s.getDeviceProc};
  auto versions=Versions(device);
  // A chosen version goes first; the others stay as fallback in newest-first order.
  if(!wanted.empty())std::stable_partition(versions.begin(),versions.end(),[&](const Version& v){return v.name==wanted;});
  const bool wantedOffered=!wanted.empty() && !versions.empty() && versions.front().name==wanted;
  if(!wanted.empty() && !wantedOffered)Log("FFX upscaler: FSR %s is not offered for this GPU; best available used",wanted.c_str());
  for(const auto& v:versions){
    const bool chosen=!wanted.empty() && v.name==wanted; // an explicit choice wins over FSRUpscaler=FSR3
    if(!chosen && fsr3Only && v.major!=3)continue;
    if(v.major<3)continue;
    active.upscale=ffxCreateContextDescUpscale{};active.backend=ffxCreateBackendVKDesc{};
    active.version=ffxCreateContextDescUpscaleVersion{};active.override=ffxOverrideVersion{};
    active.upscale.header.type=FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    active.upscale.flags=s.flags;
    active.upscale.maxRenderSize={s.maxRenderW,s.maxRenderH};
    active.upscale.maxUpscaleSize={s.displayW,s.displayH};
    active.upscale.fpMessage=&Message;
    active.backend.header.type=FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    active.backend.deviceContext=device;
    active.version.header.type=FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    active.version.version=FFX_UPSCALER_VERSION;
    active.override.header.type=FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    active.override.versionId=v.id;
    active.upscale.header.pNext=&active.backend.header;
    active.backend.header.pNext=&active.version.header;
    active.version.header.pNext=&active.override.header;
    ffxContext context{};
    const auto result=createContext(&context,&active.upscale.header,nullptr);
    if(result!=FFX_API_RETURN_OK || !context){Log("FFX upscaler: %s refused (result %u); trying the next version",v.name.c_str(),(unsigned)result);continue;}
    active.context=context;active.name="FSR "+v.name;
    snprintf(activeName,sizeof(activeName),"%s",active.name.c_str());
    fellBack.store(!wanted.empty() && !chosen);
    Log("FFX upscaler: %s active (flags=0x%x render<=%ux%u output=%ux%u)",active.name.c_str(),s.flags,s.maxRenderW,s.maxRenderH,s.displayW,s.displayH);
    return true;
  }
  active.failed=true;
  Log("FFX upscaler: no usable version%s; the game's own upscaler runs",fsr3Only?" (FSR 3.1 requested)":"");
  return false;
}
FfxApiResource Resource(const FfxUpscaleImage& image){
  if(!image.image)return FfxApiResource{};
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType=VK_IMAGE_TYPE_2D;info.format=image.format;info.extent={image.width,image.height,1};
  info.mipLevels=1;info.arrayLayers=1;info.usage=image.usage;
  return ffxApiGetResourceVK((void*)image.image,ffxApiGetImageResourceDescriptionVK(image.image,info,0),image.state);
}
}

bool FfxUpscaleDispatch(const void* key,const FfxUpscaleSetup& s,const FfxUpscaleCall& c,bool fsr3Only){
  std::lock_guard<std::mutex> lock(mutex);
  if(!Load())return false;
  DestroyRetired(false);
  const std::string wanted=Requested();
  if(active.key!=key || !SameSetup(active.setup,s) || active.fsr3Only!=fsr3Only || active.wanted!=wanted){
    // Another game context, new sizes or a new version choice. The old context may still be
    // used by frames in flight, so it is retired, never destroyed here.
    RetireActive();
  }
  if(!active.context){
    if(active.failed)return false;
    if(!Create(key,s,fsr3Only,wanted))return false;
  }
  ffxDispatchDescUpscale d{};
  d.header.type=FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
  d.commandList=c.cmd;
  d.color=Resource(c.color);d.depth=Resource(c.depth);d.motionVectors=Resource(c.motion);
  d.exposure=Resource(c.exposure);d.reactive=Resource(c.reactive);
  d.transparencyAndComposition=Resource(c.composition);d.output=Resource(c.output);
  d.jitterOffset={c.jitterX,c.jitterY};
  d.motionVectorScale={c.mvScaleX,c.mvScaleY};
  d.renderSize={c.renderW,c.renderH};
  d.upscaleSize={s.displayW,s.displayH};
  d.enableSharpening=c.sharpen;d.sharpness=c.sharpness;
  d.frameTimeDelta=c.frameTimeMs>0?c.frameTimeMs:16.7f;
  d.preExposure=c.preExposure>0?c.preExposure:1.f;
  d.reset=c.reset;
  d.cameraNear=c.cameraNear;d.cameraFar=c.cameraFar;d.cameraFovAngleVertical=c.fovY;
  d.viewSpaceToMetersFactor=1.f;
  const auto result=dispatch(&active.context,&d.header);
  if(result!=FFX_API_RETURN_OK){
    if(dispatchErrors++<5)Log("FFX upscaler: dispatch failed (result %u); the game's own upscaler runs this frame",(unsigned)result);
    return false;
  }
  return true;
}
void FfxUpscaleRelease(const void* key){
  std::lock_guard<std::mutex> lock(mutex);
  // The game releases its DLSS feature only after the GPU is idle: retired contexts go too.
  if(active.key==key){if(active.context)DestroyActive();else active=Active{};DestroyRetired(true);}
}
const char* FfxUpscaleActiveName(){return activeName;}
size_t FfxUpscaleVersionCount(){std::lock_guard<std::mutex> lock(optionsMutex);return offeredNames.size();}
bool FfxUpscaleVersionName(size_t index,char* out,size_t size){
  std::lock_guard<std::mutex> lock(optionsMutex);
  if(index>=offeredNames.size() || !out || !size)return false;
  snprintf(out,size,"%s",offeredNames[index].c_str());return true;
}
void FfxUpscaleRequestVersion(const char* name){
  const std::string value=name?name:"";
  {std::lock_guard<std::mutex> lock(optionsMutex);requestedLoaded=true;if(requested==value)return;requested=value;}
  SaveExperimentSetting("FSRVersion",value.empty()?"Best":value.c_str());
  Log("FFX upscaler: FSR version %s requested; applies on the next frame",value.empty()?"best available":value.c_str());
}
void FfxUpscaleRequestedVersion(char* out,size_t size){
  if(!out || !size)return;
  const std::string value=Requested();snprintf(out,size,"%s",value.c_str());
}
bool FfxUpscaleFellBack(){return fellBack.load();}
}
