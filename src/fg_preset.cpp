#include "fg_preset.h"
#include "config.h"
#include "log.h"
#include "version_query.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstddef>
#include <cstring>
#include <tlhelp32.h>
namespace fgvk {
namespace {
// NVAPI public NGX GetOverrideState V1 ABI, release 570+. Read-only query.
// https://github.com/NVIDIA/nvapi (nvapi.h / nvapi_interface.h).
// The original V1 has reserved[3]; newer headers name the first slot FG mode.
struct OverrideStateV1 {
 uint32_t version,pid;uint64_t sr,rr,fg;float scaling;
 uint32_t performance,presetSR,frameCount,presetFG,reserved[3];
};
static_assert(sizeof(OverrideStateV1)==64 && offsetof(OverrideStateV1,presetFG)==48,"NVAPI ABI mismatch");
using QueryInterface=void* (__cdecl*)(uint32_t);
using Initialize=int (__cdecl*)();
using GetState=int (__cdecl*)(OverrideStateV1*);
QueryInterface queryApi{};
#pragma pack(push,4)
union DrsValue { uint32_t value; unsigned char bytes[4100]; uint64_t alignment; };
struct DrsSetting { uint32_t version; unsigned short name[2048]; uint32_t id,type,location,predefined,valid; DrsValue defaults,current; };
struct DrsApplication { uint32_t version,predefined; unsigned short name[2048],friendly[2048],launcher[2048]; };
#pragma pack(pop)
// The driver profile (NVAPI DRS session + LoadSettings) and the module scan are heavy: ~300 ms of
// CPU, the driver's settings lock and the loader lock. Done every 2 s they made a hitch every ~2.3 s
// in game. They are read once, then again only when the requested preset changes.
static bool g_profileCached=false; static int g_cachedProfileResult=-1; static uint32_t g_cachedProfilePreset=0;
static bool g_cachedSrOverride=false; static uint32_t g_cachedSrOverridePreset=0;
static bool g_moduleCached=false; static char g_cachedDllVersion[40]{}; static unsigned g_moduleMisses=0;
static uint32_t g_lastRequested=0xffffffffu;
void ReadProfileAndVersion(FGPresetSnapshot& value){
 auto core=GetModuleHandleW(L"RTX40MFGCore.dll");
 if(core){using Read=BOOL(WINAPI*)(uint32_t*,uint32_t*,uint32_t*,uint64_t*);auto read=(Read)GetProcAddress(core,"MfgUnlockPresetSnapshot");if(read)value.providerRead=read(&value.providerPreset,&value.presetRequested,&value.presetError,&value.presetReads)!=FALSE;}
 if(value.presetRequested!=g_lastRequested){g_lastRequested=value.presetRequested;g_profileCached=false;g_moduleCached=false;}
 if(g_profileCached){value.profileResult=g_cachedProfileResult;value.profilePreset=g_cachedProfilePreset;value.srOverride=g_cachedSrOverride;value.srOverridePreset=g_cachedSrOverridePreset;}
 else if(queryApi){
  auto create=(int(__cdecl*)(void**))queryApi(0x0694d52e);
  auto load=(int(__cdecl*)(void*))queryApi(0x375dbd6b);
  auto find=(int(__cdecl*)(void*,const wchar_t*,void**,DrsApplication*))queryApi(0xeee566b2);
  auto get=(int(__cdecl*)(void*,void*,uint32_t,DrsSetting*))queryApi(0x73bf8338);
  auto destroy=(int(__cdecl*)(void*))queryApi(0xdad9cff8);
  if(create && load && find && get && destroy){
   void* session{};value.profileResult=create(&session);
   if(value.profileResult==0){
    value.profileResult=load(session);void* profile{};DrsApplication app{};app.version=sizeof(app)|(1u<<16);
    if(value.profileResult==0)value.profileResult=find(session,L"RDR2.exe",&profile,&app);
    if(value.profileResult==0){DrsSetting setting{};setting.version=sizeof(setting)|(1u<<16);value.profileResult=get(session,profile,0x10e41df1,&setting);if(value.profileResult==0 && setting.type==0)value.profilePreset=setting.current.value;}
    if(profile){
     // 0x10E41E01 "Enable DLSS-SR override", 0x10E41DF3 "Override DLSS-SR presets" (1 = A ... 11 = K, 0xFFFFFF latest)
     static DrsSetting setting;setting=DrsSetting{};setting.version=sizeof(setting)|(1u<<16);
     const bool enabled=get(session,profile,0x10e41e01,&setting)==0 && setting.type==0 && setting.current.value!=0;
     setting=DrsSetting{};setting.version=sizeof(setting)|(1u<<16);
     const uint32_t preset=get(session,profile,0x10e41df3,&setting)==0 && setting.type==0?setting.current.value:0;
     value.srOverride=enabled && preset!=0;value.srOverridePreset=preset;
     g_cachedSrOverride=value.srOverride;g_cachedSrOverridePreset=preset;
     Log("DLSS-SR driver override: enabled=%d preset=0x%x",(int)enabled,preset);
    }
    destroy(session);
   }
  }
  g_profileCached=true;g_cachedProfileResult=value.profileResult;g_cachedProfilePreset=value.profilePreset;
 }
 if(g_moduleCached){snprintf(value.dllVersion,sizeof(value.dllVersion),"%s",g_cachedDllVersion);return;}
 if(g_moduleMisses++%15!=0)return;   // provider not loaded yet: look again every ~30 s, not every 2 s
 // NGX OTA providers can be loaded under a .bin name. Identify by exports.
 HMODULE module{};
 HANDLE modules=CreateToolhelp32Snapshot(TH32CS_SNAPMODULE,GetCurrentProcessId());
 if(modules!=INVALID_HANDLE_VALUE){
  MODULEENTRY32W entry{};entry.dwSize=sizeof(entry);
  if(Module32FirstW(modules,&entry))do{
   if(GetProcAddress(entry.hModule,"NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl") &&
      GetProcAddress(entry.hModule,"NVSDK_NGX_VULKAN_CreateFeature") &&
      !GetProcAddress(entry.hModule,"NVSDK_NGX_DirectSR_Create")){module=entry.hModule;break;}
  }while(Module32NextW(modules,&entry));
  CloseHandle(modules);
 }

 if(module){wchar_t path[MAX_PATH]{};GetModuleFileNameW(module,path,MAX_PATH);VS_FIXEDFILEINFO info{};
  if(QueryFileVersionW(path,info))snprintf(value.dllVersion,sizeof(value.dllVersion),"%u.%u.%u.%u",HIWORD(info.dwFileVersionMS),LOWORD(info.dwFileVersionMS),HIWORD(info.dwFileVersionLS),LOWORD(info.dwFileVersionLS));
  g_moduleCached=true;snprintf(g_cachedDllVersion,sizeof(g_cachedDllVersion),"%s",value.dllVersion);
 }
}
std::mutex snapshotMutex;FGPresetSnapshot snapshot;
std::atomic<bool> g_displayVrrActive{false};
GetState reader{};int setupResult=-1;std::once_flag initializeOnce;
bool ProbeDisplayVrrActive(){
 static HWND ownWnd=nullptr;
 const HWND fg=GetForegroundWindow();
 if(fg){
  DWORD pid=0;
  GetWindowThreadProcessId(fg,&pid);
  if(pid==GetCurrentProcessId())ownWnd=fg;
 }
 char devName[64]{};
 if(ownWnd && IsWindow(ownWnd)){
  const HMONITOR mon=MonitorFromWindow(ownWnd,MONITOR_DEFAULTTONEAREST);
  MONITORINFOEXW info{};info.cbSize=sizeof(info);
  if(mon && GetMonitorInfoW(mon,&info)){
   for(size_t i=0;i+1<sizeof(devName) && info.szDevice[i];++i)
    devName[i]=(char)(info.szDevice[i]<128?info.szDevice[i]:'?');
  }
 }
 if(queryApi){
  using ByName=int(__cdecl*)(const char*,uint32_t*);
  using Primary=int(__cdecl*)(uint32_t*);
  using GetAs=int(__cdecl*)(uint32_t,void*);
  auto byName=(ByName)queryApi(0xAE457190);
  auto primary=(Primary)queryApi(0x1E9D8A31);
  auto getAs=(GetAs)queryApi(0xB73D1EE9);
  uint32_t displayId=0;
  if(devName[0] && byName && byName(devName,&displayId)!=0)displayId=0;
  if(!displayId && primary && primary(&displayId)!=0)displayId=0;
  if(displayId && getAs){
   uint32_t buf[10]{};
   buf[0]=40u|(1u<<16); // NV_GET_ADAPTIVE_SYNC_DATA_V1
   if(getAs(displayId,buf)==0)return buf[1]>0 && (buf[2]&1u)==0;
  }
 }
 HKEY hk=nullptr;
 if(RegOpenKeyExW(HKEY_CURRENT_USER,L"Software\\Microsoft\\DirectX\\UserGpuPreferences",0,KEY_READ,&hk)==ERROR_SUCCESS){
  auto queryFlag=[&](const wchar_t* valueName)->int{
   wchar_t data[1024]{};DWORD bytes=sizeof(data)-sizeof(wchar_t),type=0;
   if(RegQueryValueExW(hk,valueName,nullptr,&type,reinterpret_cast<LPBYTE>(data),&bytes)!=ERROR_SUCCESS || (type!=REG_SZ && type!=REG_EXPAND_SZ))return -1;
   if(wcsstr(data,L"VRROptimizeEnable=0"))return 0;
   if(wcsstr(data,L"VRROptimizeEnable=1"))return 1;
   return -1;
  };
  wchar_t exePath[MAX_PATH]{};
  int res=-1;
  if(GetModuleFileNameW(nullptr,exePath,MAX_PATH))res=queryFlag(exePath);
  if(res<0)res=queryFlag(L"DirectXUserGlobalSettings");
  RegCloseKey(hk);
  if(res>=0)return res==1;
 }
 return false;
}
void InitializeReader(){
 auto module=LoadLibraryExW(L"nvapi64.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
 if(!module)return;
 auto query=(QueryInterface)GetProcAddress(module,"nvapi_QueryInterface");if(!query)return;
 auto init=(Initialize)query(0x0150e828);if(!init)return;
 setupResult=init();if(setupResult)return;
 queryApi=query;
 reader=(GetState)query(0x3fd96fba);if(!reader)setupResult=-3;
}
DWORD WINAPI PresetWorker(void*){
 SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
 FGPresetSnapshot previous;bool first=true;bool vrrKnown=false,prevVrr=false;
 for(;;){
  auto next=QueryFGPreset(GetCurrentProcessId());
  {std::lock_guard<std::mutex> lock(snapshotMutex);snapshot=next;}
  const bool vrrNow=ProbeDisplayVrrActive();
  g_displayVrrActive.store(vrrNow,std::memory_order_relaxed);
  if(!vrrKnown || vrrNow!=prevVrr){
   Log("Display VRR detection: %s",vrrNow?"active":"inactive");
   vrrKnown=true;prevVrr=vrrNow;
  }
  if(first || next.providerPreset!=previous.providerPreset || next.providerRead!=previous.providerRead || next.presetError!=previous.presetError || next.result!=previous.result || next.preset!=previous.preset || next.feedback!=previous.feedback || next.profilePreset!=previous.profilePreset || next.profileResult!=previous.profileResult || strcmp(next.dllVersion,previous.dllVersion)!=0){
   Log("DLSS-G preset feedback: NVAPI=%d preset=%u mask=0x%llx reported=%u",next.result,next.preset,(unsigned long long)next.feedback,(unsigned)next.reported);
   Log("DLSS-G profile: result=%d requested=%u loadedDLL=%s",next.profileResult,next.profilePreset,next.dllVersion);
   Log("DLSS-G provider preset: valid=%d value=%u requested=%u reads=%llu hookError=%u",next.providerRead,next.providerPreset,next.presetRequested,(unsigned long long)next.presetReads,next.presetError);
   first=false;previous=next;
  }
  Sleep(2000);
 }
}
}
bool IsDisplayVrrActive(){return g_displayVrrActive.load(std::memory_order_relaxed);}
FGPresetSnapshot QueryFGPreset(uint32_t processId){
 std::call_once(initializeOnce,InitializeReader);FGPresetSnapshot value;ReadProfileAndVersion(value);
 if(!reader){value.result=setupResult;return value;}
 OverrideStateV1 state{};state.version=sizeof(state)|(1u<<16);state.pid=processId;
 value.result=reader(&state);
 if(value.result==0){
  value.preset=state.presetFG;value.feedback=state.fg;
  // Only expose a letter when the driver reports preset feedback, without an NGX override error.
  value.reported=(state.fg&(1ull<<5)) && !(state.fg&0x1f0000ull) && state.presetFG!=0;
  value.srPreset=state.presetSR;
  value.srReported=(state.sr&(1ull<<5)) && !(state.sr&0x1f0000ull) && state.presetSR!=0;
 }
 return value;
}
FGPresetSnapshot GetFGPresetSnapshot(){std::lock_guard<std::mutex> lock(snapshotMutex);return snapshot;}
void StartFGPresetMonitor(){
 static std::atomic<bool> started{false};if(started.exchange(true))return;
 HMODULE self{};
 if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,(LPCWSTR)&PresetWorker,&self)){started=false;return;}
 HANDLE worker=CreateThread(nullptr,0,PresetWorker,nullptr,0,nullptr);
 if(worker)CloseHandle(worker);else{started=false;Log("DLSS-G preset monitor: thread creation failed=%lu",GetLastError());}
}
const char* FGPresetName(uint32_t value,char* buffer,unsigned capacity){
 if(value>=1 && value<=26)snprintf(buffer,capacity,"%c",'A'+value-1);
 else if(value==0xfffffe)snprintf(buffer,capacity,"Default");
 else if(value==0xffffff)snprintf(buffer,capacity,"Latest");
 else snprintf(buffer,capacity,"Unknown (%u)",value);
 return buffer;
}
}

