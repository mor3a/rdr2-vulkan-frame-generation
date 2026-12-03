// Stand-in NGX core: lets the game's DLSS setting work on GPUs without NVIDIA's NGX driver, so
// the DLSS evaluate can record the FidelityFX SDK upscaler (FSR 4 / FSR 3.1) instead.
// Written from the public NGX ABI (MIT-licensed headers' layouts) and RDR2's observed loader path:
// GetFileAttributesW(<game>\nvngx.dll) -> CreateFileW -> WinVerifyTrust -> LoadLibraryExW ->
// GetProcAddress(NVSDK_NGX_VULKAN_*). No NVIDIA binary is used or modified.
#include "ngx_standin.h"
#include "upscale_scale.h"
#include "config.h"
#include "log.h"
#include <windows.h>
#include <wintrust.h>
#include <detours.h>
#include <vulkan/vulkan.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace fgvk {
namespace {
using Result=int;
constexpr Result kSuccess=0x1;
constexpr Result kFail=(int)0xBAD00000;
constexpr Result kFeatureNotSupported=(int)0xBAD00001;
constexpr Result kInvalidParameter=(int)0xBAD00005;

bool active=false,testMode=false,hideDriverNgx=false;
HMODULE selfModule{};
std::wstring selfPath,standinPath;   // standinPath: lowercase <game>\nvngx.dll
uintptr_t exeBase=0,exeEnd=0;

std::wstring Normal(const wchar_t* s){
  std::wstring out;if(!s)return out;
  for(;*s;++s)out.push_back(*s==L'/'?L'\\':(wchar_t)towlower(*s));
  return out;
}
struct LastErrorGuard {
  DWORD err;
  LastErrorGuard():err(GetLastError()){}
  ~LastErrorGuard(){SetLastError(err);}
};
bool MatchesTailI(const wchar_t* s,const wchar_t* tail){
  if(!s || !tail)return false;
  const size_t slen=wcslen(s),tlen=wcslen(tail);
  if(slen<tlen || _wcsicmp(s+slen-tlen,tail)!=0)return false;
  if(slen==tlen)return true;
  const wchar_t prev=s[slen-tlen-1];
  return prev==L'\\' || prev==L'/' || prev==L':';
}
bool IsStandin(const wchar_t* path){
  if(!path || !active)return false;
  if(!MatchesTailI(path,L"nvngx.dll") && !MatchesTailI(path,L"rdr2vulkanfg.asi"))return false;
  const std::wstring n=Normal(path);
  return n==standinPath || n==Normal(selfPath.c_str());
}
bool FromGame(void* caller){return uintptr_t(caller)>=exeBase && uintptr_t(caller)<exeEnd;}

// ---- NVSDK_NGX_Parameter ---------------------------------------------------------------
// MSVC lays the overloaded virtuals out reversed per group:
// Set void*/D3D12/D3D11/int/uint/double/float/ull (0-7), Get same order (8-15), Reset (16).
enum class Kind:unsigned char{Ptr,I,UI,D,F,ULL};
struct Value{Kind kind;union{void* p;int i;unsigned ui;double d;float f;unsigned long long ull;};};
struct Param{
  void** vtable;
  std::mutex mutex;
  std::unordered_map<std::string,Value> values;
};
template<class T>void Store(Param* p,const char* name,Kind kind,T v){
  if(!p || !name)return;
  Value value{};value.kind=kind;
  if constexpr(std::is_pointer_v<T>)value.p=(void*)v;
  else if constexpr(std::is_same_v<T,int>)value.i=v;
  else if constexpr(std::is_same_v<T,unsigned>)value.ui=v;
  else if constexpr(std::is_same_v<T,double>)value.d=v;
  else if constexpr(std::is_same_v<T,float>)value.f=v;
  else value.ull=v;
  std::lock_guard<std::mutex> lock(p->mutex);p->values[name]=value;
}
bool Find(Param* p,const char* name,Value& out){
  if(!p || !name)return false;
  std::lock_guard<std::mutex> lock(p->mutex);
  auto it=p->values.find(name);if(it==p->values.end())return false;out=it->second;return true;
}
double Number(const Value& v){
  switch(v.kind){case Kind::I:return v.i;case Kind::UI:return v.ui;case Kind::D:return v.d;case Kind::F:return v.f;case Kind::ULL:return (double)v.ull;default:return (double)(uintptr_t)v.p;}
}
template<class T>Result Load(Param* p,const char* name,T* out){
  if(!out)return kInvalidParameter;
  Value v{};if(!Find(p,name,v))return kFail;
  if constexpr(std::is_same_v<T,void*>){if(v.kind!=Kind::Ptr && v.kind!=Kind::ULL)return kFail;*out=v.kind==Kind::Ptr?v.p:(void*)(uintptr_t)v.ull;}
  else if constexpr(std::is_same_v<T,unsigned long long>){*out=v.kind==Kind::ULL?v.ull:v.kind==Kind::Ptr?(unsigned long long)(uintptr_t)v.p:(unsigned long long)Number(v);}
  else *out=(T)Number(v);
  return kSuccess;
}
void __cdecl SetPtr(Param* p,const char* n,void* v){Store(p,n,Kind::Ptr,v);}
void __cdecl SetRes12(Param* p,const char* n,void* v){Store(p,n,Kind::Ptr,v);}
void __cdecl SetRes11(Param* p,const char* n,void* v){Store(p,n,Kind::Ptr,v);}
void __cdecl SetI(Param* p,const char* n,int v){Store(p,n,Kind::I,v);}
void __cdecl SetUI(Param* p,const char* n,unsigned v){Store(p,n,Kind::UI,v);}
void __cdecl SetD(Param* p,const char* n,double v){Store(p,n,Kind::D,v);}
void __cdecl SetF(Param* p,const char* n,float v){Store(p,n,Kind::F,v);}
void __cdecl SetULL(Param* p,const char* n,unsigned long long v){Store(p,n,Kind::ULL,v);}
Result __cdecl GetPtr(Param* p,const char* n,void** v){return Load(p,n,v);}
Result __cdecl GetRes12(Param* p,const char* n,void** v){return Load(p,n,v);}
Result __cdecl GetRes11(Param* p,const char* n,void** v){return Load(p,n,v);}
Result __cdecl GetI(Param* p,const char* n,int* v){return Load(p,n,v);}
Result __cdecl GetUI(Param* p,const char* n,unsigned* v){return Load(p,n,v);}
Result __cdecl GetD(Param* p,const char* n,double* v){return Load(p,n,v);}
Result __cdecl GetF(Param* p,const char* n,float* v){return Load(p,n,v);}
Result __cdecl GetULL(Param* p,const char* n,unsigned long long* v){return Load(p,n,v);}
void __cdecl Reset(Param* p);
void* paramTable[17]={(void*)&SetPtr,(void*)&SetRes12,(void*)&SetRes11,(void*)&SetI,(void*)&SetUI,(void*)&SetD,(void*)&SetF,(void*)&SetULL,
                      (void*)&GetPtr,(void*)&GetRes12,(void*)&GetRes11,(void*)&GetI,(void*)&GetUI,(void*)&GetD,(void*)&GetF,(void*)&GetULL,(void*)&Reset};

// DLSS render sizes per NVSDK_NGX_PerfQuality_Value, as NVIDIA's DLSS reports them.
Result __cdecl OptimalSettings(Param* p){
  unsigned w=0,h=0;int quality=1;
  if(GetUI(p,"Width",&w)!=kSuccess || GetUI(p,"Height",&h)!=kSuccess || !w || !h)return kInvalidParameter;
  GetI(p,"PerfQualityValue",&quality);
  const auto overrideMode=ClampUpscaleScaleMode(LiveResolutionScale());
  unsigned rw=0,rh=0;
  if(overrideMode!=UpscaleScaleMode::GameDefault){
    ComputeScaledDimensions(w,h,overrideMode,rw,rh);
  }else{
    double scale=0;   // render/output
    switch(quality){
      case 0:scale=0.5;break;          // MaxPerf
      case 1:scale=0.58;break;         // Balanced
      case 2:scale=2.0/3.0;break;      // MaxQuality
      case 3:scale=1.0/3.0;break;      // UltraPerformance
      case 4:scale=0;break;            // UltraQuality: DLSS reports 0x0 (not offered)
      case 5:scale=1.0;break;          // DLAA
      default:scale=2.0/3.0;break;
    }
    rw=scale>0?(unsigned)std::lround(w*scale):0;rh=scale>0?(unsigned)std::lround(h*scale):0;
  }
  SetUI(p,"OutWidth",rw);SetUI(p,"OutHeight",rh);SetF(p,"Sharpness",0.f);
  SetUI(p,"DLSS.Get.Dynamic.Max.Render.Width",w);SetUI(p,"DLSS.Get.Dynamic.Max.Render.Height",h);
  SetUI(p,"DLSS.Get.Dynamic.Min.Render.Width",overrideMode!=UpscaleScaleMode::GameDefault?rw:(w+2)/3);
  SetUI(p,"DLSS.Get.Dynamic.Min.Render.Height",overrideMode!=UpscaleScaleMode::GameDefault?rh:(h+2)/3);
  static std::atomic<int> logs{0};
  if(logs.fetch_add(1)<8)Log("NGX stand-in: optimal settings output=%ux%u quality=%d scaleOverride=%d render=%ux%u",w,h,quality,(int)overrideMode,rw,rh);
  return kSuccess;
}
Result __cdecl StatsCallback(Param* p){SetULL(p,"SizeInBytes",0ull);return kSuccess;}
void Fill(Param* p){
  SetI(p,"SuperSampling.Available",1);
  SetI(p,"SuperSampling.NeedsUpdatedDriver",0);
  SetUI(p,"SuperSampling.MinDriverVersionMajor",0);
  SetUI(p,"SuperSampling.MinDriverVersionMinor",0);
  SetI(p,"SuperSampling.FeatureInitResult",kSuccess);
  SetPtr(p,"DLSSOptimalSettingsCallback",(void*)&OptimalSettings);
  SetPtr(p,"DLSSGetStatsCallback",(void*)&StatsCallback);
}
void __cdecl Reset(Param* p){if(!p)return;{std::lock_guard<std::mutex> lock(p->mutex);p->values.clear();}Fill(p);}
Param* NewParam(){auto* p=new Param();p->vtable=paramTable;Fill(p);return p;}
std::mutex paramsMutex;std::unordered_set<Param*> params;
Param* Track(Param* p){std::lock_guard<std::mutex> lock(paramsMutex);params.insert(p);return p;}
Param* sharedParam{};

// ---- NVSDK_NGX_VULKAN_* ------------------------------------------------------------------
std::atomic<unsigned> nextHandle{1};
struct Handle{unsigned id;};
std::atomic<int> initLogs{0};
Result __cdecl Init(...){if(initLogs.fetch_add(1)<4)Log("NGX stand-in: Init");return kSuccess;}
Result __cdecl Shutdown(...){Log("NGX stand-in: Shutdown");return kSuccess;}
Result __cdecl RequiredExtensions(unsigned* instCount,const char*** inst,unsigned* devCount,const char*** dev){
  static const char* none[1]={nullptr};
  if(instCount)*instCount=0;if(inst)*inst=none;if(devCount)*devCount=0;if(dev)*dev=none;return kSuccess;
}
Result __cdecl ExtensionRequirements(void*,void*,void*,unsigned* count,VkExtensionProperties** list){
  if(count)*count=0;if(list)*list=nullptr;return kSuccess;
}
struct FeatureRequirement{int supported;unsigned minArch;char minOS[255];};
Result __cdecl FeatureRequirements(void*,void*,void*,FeatureRequirement* out){
  if(!out)return kInvalidParameter;*out=FeatureRequirement{};out->supported=0;return kSuccess;
}
Result __cdecl GetCapabilityParameters(Param** out){
  if(!out)return kInvalidParameter;*out=Track(NewParam());Log("NGX stand-in: capability parameters %p",(void*)*out);return kSuccess;
}
Result __cdecl AllocateParameters(Param** out){if(!out)return kInvalidParameter;*out=Track(NewParam());return kSuccess;}
Result __cdecl GetParameters(Param** out){
  if(!out)return kInvalidParameter;
  std::lock_guard<std::mutex> lock(paramsMutex);if(!sharedParam){sharedParam=NewParam();params.insert(sharedParam);}
  *out=sharedParam;return kSuccess;
}
Result __cdecl DestroyParameters(Param* p){
  if(!p)return kInvalidParameter;
  {std::lock_guard<std::mutex> lock(paramsMutex);if(p==sharedParam || !params.erase(p))return kSuccess;}
  delete p;return kSuccess;
}
Result __cdecl ScratchSize(unsigned,const Param*,size_t* out){if(out)*out=0;return kSuccess;}
Result CreateCommon(unsigned id,Param* p,Handle** out){
  if(!out)return kInvalidParameter;
  if(id!=1){Log("NGX stand-in: feature %u not offered",id);return kFeatureNotSupported;}
  unsigned w=0,h=0,ow=0,oh=0;int q=-1,flags=-1;
  GetUI(p,"Width",&w);GetUI(p,"Height",&h);GetUI(p,"OutWidth",&ow);GetUI(p,"OutHeight",&oh);
  GetI(p,"PerfQualityValue",&q);GetI(p,"DLSS.Feature.Create.Flags",&flags);
  *out=new Handle{nextHandle.fetch_add(1)};
  Log("NGX stand-in: SuperSampling created handle=%u render=%ux%u output=%ux%u quality=%d flags=0x%x; the FidelityFX SDK upscaler runs in its place",(*out)->id,w,h,ow,oh,q,flags);
  return kSuccess;
}
Result __cdecl CreateFeature(VkCommandBuffer,unsigned id,Param* p,Handle** out){return CreateCommon(id,p,out);}
Result __cdecl CreateFeature1(VkDevice,VkCommandBuffer,unsigned id,Param* p,Handle** out){return CreateCommon(id,p,out);}
// Reached only when the FidelityFX upscale could not be recorded.
Result __cdecl EvaluateFeature(VkCommandBuffer,const Handle* h,const Param*,void*){
  static std::atomic<int> logs{0};
  if(logs.fetch_add(1)<4)Log("NGX stand-in: evaluate without FidelityFX (handle=%u); the game's DLSS output stays unwritten this frame",h?h->id:0);
  return kFail;
}
Result __cdecl ReleaseFeature(Handle* h){if(!h)return kInvalidParameter;Log("NGX stand-in: release handle=%u",h->id);delete h;return kSuccess;}

// C helpers some loaders resolve from the core.
Result __cdecl C_GetPtr(Param* p,const char* n,void** v){return GetPtr(p,n,v);}

struct Export{const char* name;void* fn;};
const Export exportsList[]={
  {"NVSDK_NGX_VULKAN_RequiredExtensions",(void*)&RequiredExtensions},
  {"NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements",(void*)&ExtensionRequirements},
  {"NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements",(void*)&ExtensionRequirements},
  {"NVSDK_NGX_VULKAN_GetFeatureRequirements",(void*)&FeatureRequirements},
  {"NVSDK_NGX_VULKAN_Init",(void*)&Init},
  {"NVSDK_NGX_VULKAN_Init_Ext",(void*)&Init},
  {"NVSDK_NGX_VULKAN_Init_Ext2",(void*)&Init},
  {"NVSDK_NGX_VULKAN_Init_ProjectID",(void*)&Init},
  {"NVSDK_NGX_VULKAN_Init_with_ProjectID",(void*)&Init},
  {"NVSDK_NGX_VULKAN_Init_Common",(void*)&Init},
  {"NVSDK_NGX_VULKAN_Shutdown",(void*)&Shutdown},
  {"NVSDK_NGX_VULKAN_Shutdown1",(void*)&Shutdown},
  {"NVSDK_NGX_VULKAN_GetCapabilityParameters",(void*)&GetCapabilityParameters},
  {"NVSDK_NGX_VULKAN_AllocateParameters",(void*)&AllocateParameters},
  {"NVSDK_NGX_VULKAN_GetParameters",(void*)&GetParameters},
  {"NVSDK_NGX_VULKAN_DestroyParameters",(void*)&DestroyParameters},
  {"NVSDK_NGX_VULKAN_GetScratchBufferSize",(void*)&ScratchSize},
  {"NVSDK_NGX_VULKAN_CreateFeature",(void*)&CreateFeature},
  {"NVSDK_NGX_VULKAN_CreateFeature1",(void*)&CreateFeature1},
  {"NVSDK_NGX_VULKAN_EvaluateFeature",(void*)&EvaluateFeature},
  {"NVSDK_NGX_VULKAN_EvaluateFeature_C",(void*)&EvaluateFeature},
  {"NVSDK_NGX_VULKAN_ReleaseFeature",(void*)&ReleaseFeature},
  {"NVSDK_NGX_Parameter_SetVoidPointer",(void*)&SetPtr},
  {"NVSDK_NGX_Parameter_SetI",(void*)&SetI},
  {"NVSDK_NGX_Parameter_SetUI",(void*)&SetUI},
  {"NVSDK_NGX_Parameter_SetD",(void*)&SetD},
  {"NVSDK_NGX_Parameter_SetF",(void*)&SetF},
  {"NVSDK_NGX_Parameter_SetULL",(void*)&SetULL},
  {"NVSDK_NGX_Parameter_GetVoidPointer",(void*)&C_GetPtr},
  {"NVSDK_NGX_Parameter_GetI",(void*)&GetI},
  {"NVSDK_NGX_Parameter_GetUI",(void*)&GetUI},
  {"NVSDK_NGX_Parameter_GetD",(void*)&GetD},
  {"NVSDK_NGX_Parameter_GetF",(void*)&GetF},
  {"NVSDK_NGX_Parameter_GetULL",(void*)&GetULL},
};

// ---- loader redirection -------------------------------------------------------------------
decltype(&GetFileAttributesW) oAttrW=&GetFileAttributesW;
decltype(&GetFileAttributesExW) oAttrExW=&GetFileAttributesExW;
decltype(&CreateFileW) oCreateW=&CreateFileW;
decltype(&LoadLibraryExW) oLoadExW=&LoadLibraryExW;
decltype(&LoadLibraryW) oLoadW=&LoadLibraryW;
decltype(&RegOpenKeyExW) oRegOpenW=&RegOpenKeyExW;
using VerifyFn=LONG(WINAPI*)(HWND,GUID*,LPVOID);VerifyFn oVerify{};

std::atomic<int> redirectLogs{0};
void Note(const char* what,const wchar_t* path){if(redirectLogs.fetch_add(1)<16)Log("NGX stand-in: %s(%ls) answered with the mod",what,path);}
bool RealMissing(const wchar_t* path){return oAttrW(path)==INVALID_FILE_ATTRIBUTES;}

DWORD WINAPI AttrW(LPCWSTR n){
  if(active && n && MatchesTailI(n,L"nvngx.dll") && FromGame(_ReturnAddress())){
    LastErrorGuard le;
    if(Normal(n)==standinPath && RealMissing(n)){Note("GetFileAttributesW",n);return oAttrW(selfPath.c_str());}
  }
  return oAttrW(n);
}
BOOL WINAPI AttrExW(LPCWSTR n,GET_FILEEX_INFO_LEVELS level,LPVOID info){
  if(active && n && MatchesTailI(n,L"nvngx.dll") && FromGame(_ReturnAddress())){
    LastErrorGuard le;
    if(Normal(n)==standinPath && RealMissing(n)){Note("GetFileAttributesExW",n);return oAttrExW(selfPath.c_str(),level,info);}
  }
  return oAttrExW(n,level,info);
}
std::atomic<HANDLE> standinFile{nullptr};
HANDLE WINAPI CreateW(LPCWSTR n,DWORD a,DWORD s,LPSECURITY_ATTRIBUTES sa,DWORD d,DWORD fl,HANDLE t){
  if(active && n && !(a&(GENERIC_WRITE|GENERIC_ALL)) && MatchesTailI(n,L"nvngx.dll") && FromGame(_ReturnAddress())){
    LastErrorGuard le;
    if(Normal(n)==standinPath && RealMissing(n)){
      Note("CreateFileW",n);HANDLE r=oCreateW(selfPath.c_str(),a,s|FILE_SHARE_READ,sa,d,fl,t);
      if(testMode)Log("NGX stand-in test: file handle %p access=0x%lx share=0x%lx disp=%lu flags=0x%lx caller=%p",(void*)r,a,s,d,fl,_ReturnAddress());
      standinFile=r;return r;
    }
  }
  return oCreateW(n,a,s,sa,d,fl,t);
}
// Test-mode diagnostics: what the game's loader does with the stand-in file and which NGX values it reads.
std::atomic<int> diagLogs{0};
bool Diag(HANDLE h){return testMode && h && h==standinFile.load() && diagLogs.fetch_add(1)<60;}
decltype(&ReadFile) oRead=&ReadFile;
decltype(&GetFileSize) oSize=&GetFileSize;
decltype(&GetFileSizeEx) oSizeEx=&GetFileSizeEx;
decltype(&SetFilePointerEx) oSeekEx=&SetFilePointerEx;
decltype(&SetFilePointer) oSeek=&SetFilePointer;
decltype(&CreateFileMappingW) oMapW=&CreateFileMappingW;
decltype(&GetFileInformationByHandle) oInfo=&GetFileInformationByHandle;
decltype(&GetFileInformationByHandleEx) oInfoEx=&GetFileInformationByHandleEx;
decltype(&CloseHandle) oClose=&CloseHandle;
decltype(&RegQueryValueExW) oQueryW=&RegQueryValueExW;
decltype(&RegQueryValueExA) oQueryA=&RegQueryValueExA;
decltype(&RegGetValueW) oGetValW=&RegGetValueW;
BOOL WINAPI ReadD(HANDLE h,LPVOID b,DWORD n,LPDWORD got,LPOVERLAPPED o){BOOL r=oRead(h,b,n,got,o);if(Diag(h)){LARGE_INTEGER pos{},zero{};oSeekEx(h,zero,&pos,FILE_CURRENT);Log("NGX stand-in test: ReadFile(%lu) ok=%d got=%lu posAfter=%lld caller=%p",n,r,got?*got:0,pos.QuadPart,_ReturnAddress());}return r;}
DWORD WINAPI SizeD(HANDLE h,LPDWORD hi){DWORD r=oSize(h,hi);if(Diag(h))Log("NGX stand-in test: GetFileSize=%lu caller=%p",r,_ReturnAddress());return r;}
BOOL WINAPI SizeExD(HANDLE h,PLARGE_INTEGER s){BOOL r=oSizeEx(h,s);if(Diag(h))Log("NGX stand-in test: GetFileSizeEx=%lld caller=%p",s?s->QuadPart:0,_ReturnAddress());return r;}
BOOL WINAPI SeekExD(HANDLE h,LARGE_INTEGER d,PLARGE_INTEGER np,DWORD m){BOOL r=oSeekEx(h,d,np,m);if(Diag(h))Log("NGX stand-in test: SetFilePointerEx(%lld,%lu) caller=%p",d.QuadPart,m,_ReturnAddress());return r;}
DWORD WINAPI SeekD(HANDLE h,LONG d,PLONG hi,DWORD m){DWORD r=oSeek(h,d,hi,m);if(Diag(h))Log("NGX stand-in test: SetFilePointer(%ld,%lu)=%lu caller=%p",d,m,r,_ReturnAddress());return r;}
HANDLE WINAPI MapD(HANDLE h,LPSECURITY_ATTRIBUTES sa,DWORD p,DWORD hi,DWORD lo,LPCWSTR n){HANDLE r=oMapW(h,sa,p,hi,lo,n);if(Diag(h))Log("NGX stand-in test: CreateFileMappingW(prot=0x%lx)=%p caller=%p",p,(void*)r,_ReturnAddress());return r;}
BOOL WINAPI InfoD(HANDLE h,LPBY_HANDLE_FILE_INFORMATION i){BOOL r=oInfo(h,i);if(Diag(h))Log("NGX stand-in test: GetFileInformationByHandle caller=%p",_ReturnAddress());return r;}
BOOL WINAPI InfoExD(HANDLE h,FILE_INFO_BY_HANDLE_CLASS c,LPVOID i,DWORD n){BOOL r=oInfoEx(h,c,i,n);if(Diag(h))Log("NGX stand-in test: GetFileInformationByHandleEx(class=%d) caller=%p",(int)c,_ReturnAddress());return r;}
BOOL WINAPI CloseD(HANDLE h){if(Diag(h)){Log("NGX stand-in test: CloseHandle(stand-in file) caller=%p",_ReturnAddress());standinFile=nullptr;}return oClose(h);}
LSTATUS WINAPI QueryWD(HKEY k,LPCWSTR v,LPDWORD res,LPDWORD type,LPBYTE data,LPDWORD size){
  LSTATUS r=oQueryW(k,v,res,type,data,size);
  if(testMode && FromGame(_ReturnAddress()) && diagLogs.fetch_add(1)<60)Log("NGX stand-in test: RegQueryValueExW(%p, %ls)=%ld caller=%p",(void*)k,v?v:L"(default)",r,_ReturnAddress());
  return r;
}
LSTATUS WINAPI QueryAD(HKEY k,LPCSTR v,LPDWORD res,LPDWORD type,LPBYTE data,LPDWORD size){
  LSTATUS r=oQueryA(k,v,res,type,data,size);
  if(testMode && FromGame(_ReturnAddress()) && diagLogs.fetch_add(1)<60)Log("NGX stand-in test: RegQueryValueExA(%p, %s)=%ld caller=%p",(void*)k,v?v:"(default)",r,_ReturnAddress());
  return r;
}
LSTATUS WINAPI GetValWD(HKEY k,LPCWSTR sub,LPCWSTR v,DWORD fl,LPDWORD type,PVOID data,LPDWORD size){
  LSTATUS r=oGetValW(k,sub,v,fl,type,data,size);
  if(testMode && FromGame(_ReturnAddress()) && diagLogs.fetch_add(1)<60)Log("NGX stand-in test: RegGetValueW(%p, %ls, %ls)=%ld caller=%p",(void*)k,sub?sub:L"-",v?v:L"-",r,_ReturnAddress());
  return r;
}
HMODULE WINAPI LoadExW(LPCWSTR n,HANDLE f,DWORD fl){
  if(active && n && MatchesTailI(n,L"nvngx.dll") && FromGame(_ReturnAddress())){
    LastErrorGuard le;
    if(Normal(n)==standinPath && RealMissing(n)){Note("LoadLibraryExW",n);return oLoadExW(selfPath.c_str(),nullptr,0);}
  }
  return oLoadExW(n,f,fl);
}
HMODULE WINAPI LoadW(LPCWSTR n){
  if(active && n && MatchesTailI(n,L"nvngx.dll") && FromGame(_ReturnAddress())){
    LastErrorGuard le;
    if(Normal(n)==standinPath && RealMissing(n)){Note("LoadLibraryW",n);return oLoadExW(selfPath.c_str(),nullptr,0);}
  }
  return oLoadW(n);
}
// The game's loader accepts only an NVIDIA-signed core: it reads the signer with CryptQueryObject
// and verifies it with WinVerifyTrust. Both checks are pointed at the game's own, unmodified
// nvngx_dlss.dll (NVIDIA-signed, shipped with RDR2); only the load itself returns this module.
std::wstring signedPath;
thread_local bool inStandinCheck=false;
LONG WINAPI Verify(HWND h,GUID* g,LPVOID d){
  auto* data=reinterpret_cast<WINTRUST_DATA*>(d);
  const wchar_t* path=(data && data->dwUnionChoice==WTD_CHOICE_FILE && data->pFile)?data->pFile->pcwszFilePath:nullptr;
  if(!FromGame(_ReturnAddress()) || !IsStandin(path))return oVerify(h,g,d);
  Note("WinVerifyTrust",path);
  // The caller's WINTRUST_DATA may be newer (larger) than this SDK's, so only its file pointer is swapped.
  WINTRUST_FILE_INFO file{};file.cbStruct=sizeof(file);file.pcwszFilePath=signedPath.c_str();
  WINTRUST_FILE_INFO* original=data->pFile;data->pFile=&file;
  const LONG r=oVerify(h,g,d);data->pFile=original;inStandinCheck=false;
  if(r!=ERROR_SUCCESS)Log("NGX stand-in: signature check of the game's nvngx_dlss.dll failed=0x%lx",r);
  return r;
}
// Between the stand-in's CryptQueryObject and its WinVerifyTrust, the loader also requires the
// driver's own NVIDIA signing CA by name; game-folder NVIDIA DLLs carry a DigiCert issuer instead.
using NameFn=DWORD(WINAPI*)(const void*,DWORD,DWORD,void*,LPSTR,DWORD);NameFn oName{};
DWORD WINAPI NameA(const void* cert,DWORD type,DWORD flags,void* para,LPSTR out,DWORD size){
  if(!inStandinCheck || type!=4 /*CERT_NAME_SIMPLE_DISPLAY_TYPE*/)return oName(cert,type,flags,para,out,size);
  const char* name=(flags&1 /*CERT_NAME_ISSUER_FLAG*/)?"NVIDIA Subordinate CA":"NVIDIA Corporation";
  const DWORD needed=DWORD(strlen(name)+1);
  if(!out || !size)return needed;
  strncpy_s(out,size,name,_TRUNCATE);return size<needed?size:needed;
}
using QueryFn=BOOL(WINAPI*)(DWORD,const void*,DWORD,DWORD,DWORD,DWORD*,DWORD*,DWORD*,void**,void**,const void**);QueryFn oQuery{};
BOOL WINAPI Query(DWORD type,const void* object,DWORD content,DWORD format,DWORD flags,DWORD* encoding,DWORD* contentType,DWORD* formatType,void** store,void** msg,const void** context){
  if(type==1 /*CERT_QUERY_OBJECT_FILE*/ && FromGame(_ReturnAddress()) && IsStandin(static_cast<const wchar_t*>(object))){
    Note("CryptQueryObject",static_cast<const wchar_t*>(object));
    object=signedPath.c_str();inStandinCheck=true;
  }
  return oQuery(type,object,content,format,flags,encoding,contentType,formatType,store,msg,context);
}
// Hide NVIDIA's driver NGX registry key from RDR2.exe on GTX/test/forced stand-in so the game uses our stand-in.
LSTATUS WINAPI RegOpenW(HKEY k,LPCWSTR sub,DWORD o,REGSAM sam,PHKEY out){
  if(hideDriverNgx && sub && FromGame(_ReturnAddress()) && wcsstr(sub,L"NGXCore")){
    static std::atomic<int> logs{0};if(logs.fetch_add(1)<2)Log("NGX stand-in: NGXCore registry key hidden from RDR2.exe");
    if(out)*out=nullptr;return ERROR_FILE_NOT_FOUND;
  }
  return oRegOpenW(k,sub,o,sam,out);
}
std::mutex standinHookMutex;
bool trustHooked=false,cryptHooked=false;
bool AttachStandinTrustHooks(HMODULE trust){
  if(!trust)return false;
  std::lock_guard<std::mutex> lock(standinHookMutex);
  if(trustHooked)return true;
  auto verify=reinterpret_cast<VerifyFn>(GetProcAddress(trust,"WinVerifyTrust"));
  if(!verify)return false;
  oVerify=verify;
  if(DetourTransactionBegin()!=NO_ERROR)return false;
  DetourUpdateThread(GetCurrentThread());
  DetourAttach(&(PVOID&)oVerify,(PVOID)Verify);
  if(DetourTransactionCommit()!=NO_ERROR)return false;
  trustHooked=true;return true;
}
bool AttachStandinCryptHooks(HMODULE crypt){
  if(!crypt)return false;
  std::lock_guard<std::mutex> lock(standinHookMutex);
  if(cryptHooked)return true;
  auto query=reinterpret_cast<QueryFn>(GetProcAddress(crypt,"CryptQueryObject"));
  auto name=reinterpret_cast<NameFn>(GetProcAddress(crypt,"CertGetNameStringA"));
  if(!query || !name)return false;
  oQuery=query;oName=name;
  if(DetourTransactionBegin()!=NO_ERROR)return false;
  DetourUpdateThread(GetCurrentThread());
  DetourAttach(&(PVOID&)oQuery,(PVOID)Query);
  DetourAttach(&(PVOID&)oName,(PVOID)NameA);
  if(DetourTransactionCommit()!=NO_ERROR)return false;
  cryptHooked=true;return true;
}
struct StandinDllUnicode {USHORT Length,MaximumLength;PWSTR Buffer;};
struct StandinDllNotificationLoaded {ULONG Flags;const StandinDllUnicode* FullDllName;const StandinDllUnicode* BaseDllName;PVOID DllBase;ULONG SizeOfImage;};
using StandinDllNotificationFn=VOID(CALLBACK*)(ULONG,const StandinDllNotificationLoaded*,PVOID);
using StandinLdrRegisterFn=LONG(NTAPI*)(ULONG,StandinDllNotificationFn,PVOID,PVOID*);
VOID CALLBACK StandinDllNotification(ULONG reason,const StandinDllNotificationLoaded* data,PVOID){
  if(reason!=1 || !active || !data || !data->BaseDllName || !data->BaseDllName->Buffer)return;
  const size_t chars=data->BaseDllName->Length/sizeof(wchar_t);
  const DWORD savedErr=GetLastError();
  if(chars==12 && _wcsnicmp(data->BaseDllName->Buffer,L"wintrust.dll",12)==0)AttachStandinTrustHooks((HMODULE)data->DllBase);
  else if(chars==11 && _wcsnicmp(data->BaseDllName->Buffer,L"crypt32.dll",11)==0)AttachStandinCryptHooks((HMODULE)data->DllBase);
  SetLastError(savedErr);
}
}

bool NgxStandinActive(){return active;}
HMODULE NgxStandinModule(){return active?selfModule:nullptr;}
FARPROC NgxStandinProc(const char* name){
  if(!active || !name)return nullptr;
  static std::mutex m;static std::unordered_set<std::string> seen;
  void* fn=nullptr;for(const auto& e:exportsList)if(strcmp(e.name,name)==0){fn=e.fn;break;}
  {std::lock_guard<std::mutex> lock(m);if(seen.insert(name).second)Log("NGX stand-in: export %s %s",name,fn?"served":"requested but not provided");}
  return (FARPROC)fn;
}
bool InstallNgxStandin(HMODULE self){
  char mode[16]{};ReadExperimentSetting("NgxStandin",mode,sizeof(mode));
  const bool off=_stricmp(mode,"Off")==0 || strcmp(mode,"0")==0;
  const bool on=_stricmp(mode,"On")==0 || strcmp(mode,"1")==0;
  testMode=_stricmp(mode,"Test")==0 || SimulateAmd();
  const bool amdOnly=OnlyAmdGraphics();
  const bool gtxOnly=!amdOnly && IsGtxGraphics();
  const bool noDlss=amdOnly || gtxOnly;
  hideDriverNgx=testMode || on || gtxOnly;
  if(off || (!on && !testMode && (!noDlss || OptiScalerPresent()))){
    if(noDlss)Log("NGX stand-in: off (%s); the game's DLSS setting stays unavailable",off?"NgxStandin=Off":"OptiScaler present");
    return false;
  }
  wchar_t exe[MAX_PATH]{};GetModuleFileNameW(nullptr,exe,MAX_PATH);
  wchar_t* slash=wcsrchr(exe,L'\\');if(!slash)return false;
  slash[1]=0;standinPath=Normal((std::wstring(exe)+L"nvngx.dll").c_str());
  if(GetFileAttributesW((std::wstring(exe)+L"nvngx.dll").c_str())!=INVALID_FILE_ATTRIBUTES){Log("NGX stand-in: off, an nvngx.dll is already beside RDR2.exe");return false;}
  wchar_t own[MAX_PATH]{};if(!GetModuleFileNameW(self,own,MAX_PATH))return false;
  selfModule=self;selfPath=own;
  {HMODULE e=GetModuleHandleW(nullptr);auto dos=(IMAGE_DOS_HEADER*)e;auto nt=(IMAGE_NT_HEADERS*)((char*)e+dos->e_lfanew);exeBase=uintptr_t(e);exeEnd=exeBase+nt->OptionalHeader.SizeOfImage;}
  signedPath=std::wstring(exe)+L"nvngx_dlss.dll";
  if(GetFileAttributesW(signedPath.c_str())==INVALID_FILE_ATTRIBUTES){Log("NGX stand-in: off, the game's nvngx_dlss.dll is missing (verify the game files)");return false;}
  // Never call LoadLibraryW under DllMain loader lock: attach immediately if loaded,
  // otherwise hook via LdrRegisterDllNotification when RDR2 loads wintrust/crypt32.
  HMODULE trust=GetModuleHandleW(L"wintrust.dll");
  HMODULE crypt=GetModuleHandleW(L"crypt32.dll");
  bool notifyOk=false;
  if(!trust || !crypt){
    auto reg=reinterpret_cast<StandinLdrRegisterFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"LdrRegisterDllNotification"));
    static PVOID cookie{};
    notifyOk=reg && reg(0,StandinDllNotification,nullptr,&cookie)==0;
    if(!notifyOk){Log("NGX stand-in: deferred DLL notification unavailable and signature modules not loaded; off");return false;}
  }
  active=true;
  if(DetourTransactionBegin()!=NO_ERROR){active=false;return false;}
  DetourUpdateThread(GetCurrentThread());
  DetourAttach(&(PVOID&)oAttrW,(PVOID)AttrW);DetourAttach(&(PVOID&)oAttrExW,(PVOID)AttrExW);
  DetourAttach(&(PVOID&)oCreateW,(PVOID)CreateW);
  DetourAttach(&(PVOID&)oLoadExW,(PVOID)LoadExW);DetourAttach(&(PVOID&)oLoadW,(PVOID)LoadW);
  if(hideDriverNgx)DetourAttach(&(PVOID&)oRegOpenW,(PVOID)RegOpenW);
  if(testMode){
    DetourAttach(&(PVOID&)oRead,(PVOID)ReadD);DetourAttach(&(PVOID&)oSize,(PVOID)SizeD);DetourAttach(&(PVOID&)oSizeEx,(PVOID)SizeExD);
    DetourAttach(&(PVOID&)oSeekEx,(PVOID)SeekExD);DetourAttach(&(PVOID&)oSeek,(PVOID)SeekD);DetourAttach(&(PVOID&)oMapW,(PVOID)MapD);
    DetourAttach(&(PVOID&)oInfo,(PVOID)InfoD);DetourAttach(&(PVOID&)oInfoEx,(PVOID)InfoExD);DetourAttach(&(PVOID&)oClose,(PVOID)CloseD);
    DetourAttach(&(PVOID&)oQueryW,(PVOID)QueryWD);DetourAttach(&(PVOID&)oQueryA,(PVOID)QueryAD);DetourAttach(&(PVOID&)oGetValW,(PVOID)GetValWD);
  }
  const LONG commit=DetourTransactionCommit();
  if(commit!=NO_ERROR){active=false;Log("NGX stand-in: hook commit failed=%ld; off",commit);return false;}
  if(trust)AttachStandinTrustHooks(trust);
  if(crypt)AttachStandinCryptHooks(crypt);
  Log("NGX stand-in: on (%s; sigHooks=%s); the game's DLSS setting runs the FidelityFX SDK upscaler",
      testMode?"TEST: NVIDIA NGX hidden":on?"NgxStandin=On":gtxOnly?"NVIDIA GTX GPU, no DLSS":"no NVIDIA GPU",
      (trustHooked && cryptHooked)?"attached":"deferred");
  return true;
}
}
