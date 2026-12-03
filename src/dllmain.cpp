#include <windows.h>
#include <cstring>
#include "log.h"
#include "runtime_errors.h"
#include "vkhooks.h"
#include "config.h"
#include "ngx_capture.h"
#include "inputs.h"
#include "rdr_camera.h"
#include "update_check.h"
#include "gpu_guard.h"
#include "camera_scan.h"
#include "fg_preset.h"
#include "ngx_trace.h"
#include "ngx_standin.h"
#include <cstdio>
#include <cstdlib>
#include <string>
static HMODULE fgModule{};
namespace {
struct Win32ErrorGuard {
  DWORD err;
  Win32ErrorGuard():err(GetLastError()){}
  ~Win32ErrorGuard(){SetLastError(err);}
};
// Safe under OS loader lock (no shell32.dll / COM / RPC initialization inside DllMain).
bool GetDocumentsPath(char* out,size_t cap){
  if(!out || !cap)return false;
  out[0]=0;
  Win32ErrorGuard guard;
  auto tryKey=[&](const char* subKey){
    HKEY key{};
    if(RegOpenKeyExA(HKEY_CURRENT_USER,subKey,0,KEY_READ,&key)!=ERROR_SUCCESS)return false;
    char raw[MAX_PATH]{};DWORD type=0,bytes=sizeof(raw)-1;
    const LONG rc=RegQueryValueExA(key,"Personal",nullptr,&type,reinterpret_cast<LPBYTE>(raw),&bytes);
    RegCloseKey(key);
    if(rc!=ERROR_SUCCESS || (type!=REG_SZ && type!=REG_EXPAND_SZ) || !raw[0])return false;
    raw[MAX_PATH-1]=0;
    const DWORD expanded=ExpandEnvironmentStringsA(raw,out,(DWORD)cap);
    return expanded>0 && expanded<=cap && out[0]!=0;
  };
  if(tryKey("Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders"))return true;
  if(tryKey("Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders"))return true;
  char profile[MAX_PATH]{};
  const DWORD n=GetEnvironmentVariableA("USERPROFILE",profile,MAX_PATH);
  if(n>0 && n<MAX_PATH){
    return snprintf(out,cap,"%s\\Documents",profile)>0;
  }
  return false;
}
}
// The game reads its renderer from Documents\Rockstar Games\Red Dead Redemption 2\Settings\system.xml.
// In DX12 mode it still creates a Vulkan instance; loading Streamline/DLSS-G there makes the
// DX12 game fail its load with error FFFFFFFF, so the mod stays fully passive.
static bool GameUsesDX12(){
  char path[MAX_PATH]{};
  if(!GetDocumentsPath(path,sizeof(path)))return false;
  strncat_s(path,"\\Rockstar Games\\Red Dead Redemption 2\\Settings\\system.xml",_TRUNCATE);
  HANDLE f=CreateFileA(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
  if(f==INVALID_HANDLE_VALUE)return false;
  static char buf[65536]; DWORD n=0;
  BOOL ok=ReadFile(f,buf,sizeof(buf)-1,&n,nullptr); CloseHandle(f);
  if(!ok)return false; buf[n]=0;
  return strstr(buf,"kSettingAPI_DX12")!=nullptr;
}
// RDR2 hides its FSR 2 option on Vulkan, but the Vulkan renderer still loads FSR 2. The mod
// switches it on in system.xml before the game reads its settings: FSR 2 is the input path for
// AMD frame generation and for the FidelityFX SDK upscaler (FSR 4 / FSR 3.1).
static std::string ReadSettingValue(const std::string& xml,const char* key,size_t* begin=nullptr,size_t* end=nullptr){
  const std::string tag=std::string("<")+key+" value=\"";
  const size_t at=xml.find(tag);if(at==std::string::npos)return {};
  const size_t from=at+tag.size(),to=xml.find('"',from);if(to==std::string::npos)return {};
  if(begin)*begin=from;if(end)*end=to;return xml.substr(from,to-from);
}
static bool WriteSettingValue(std::string& xml,const char* key,const std::string& value){
  size_t from=0,to=0;const std::string current=ReadSettingValue(xml,key,&from,&to);
  if(!to || current==value)return false;
  xml.replace(from,to-from,value);return true;
}
static void ApplyGameUpscaler(){
  using namespace fgvk;
  const GameUpscaler choice=ReadGameUpscaler();
  const bool amdOnly=OnlyAmdGraphics();
  const bool gtxOnly=!amdOnly && IsGtxGraphics();
  const bool fsr=choice==GameUpscaler::FSR || (choice==GameUpscaler::Auto && (amdOnly || gtxOnly));
  char path[MAX_PATH]{};
  if(!GetDocumentsPath(path,sizeof(path)))return;
  strncat_s(path,"\\Rockstar Games\\Red Dead Redemption 2\\Settings\\system.xml",_TRUNCATE);
  std::string xml;
  {HANDLE f=CreateFileA(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
   if(f==INVALID_HANDLE_VALUE){Log("Game upscaler: system.xml not found; game defaults kept");return;}
   DWORD size=GetFileSize(f,nullptr),read=0;
   if(size!=INVALID_FILE_SIZE && size<4u*1024u*1024u){xml.resize(size);if(!ReadFile(f,xml.data(),size,&read,nullptr) || read!=size)xml.clear();}
   CloseHandle(f);}
  if(xml.empty()){Log("Game upscaler: system.xml unreadable; game defaults kept");return;}
  bool changed=false;
  // 0.99 test builds zeroed dlssIndex; it is not the DLSS switch (dlssQuality 5 is), so the user's value goes back.
  char savedIndex[16]{};ReadExperimentSetting("SavedDlssIndex",savedIndex,sizeof(savedIndex));
  if(savedIndex[0]){changed|=WriteSettingValue(xml,"dlssIndex",savedIndex);SaveExperimentSetting("SavedDlssIndex",nullptr);SaveExperimentSetting("ModSetFsr2","1");}
  char modSet[4]{};ReadExperimentSetting("ModSetFsr2",modSet,sizeof(modSet));
  // The game's own FSR 2 path crashes on Vulkan (its pass reads render targets that only the DX12
  // renderer allocates), so the mod never switches it on and takes back what 0.99 tests wrote.
  if(modSet[0]=='1'){changed|=WriteSettingValue(xml,"fsr2Index","0");SaveExperimentSetting("ModSetFsr2",nullptr);}
  if(fsr){
    // FSR: enable AMD FSR 2 (or DLSS on RTX/stand-in) to feed the FidelityFX upscaler and FG.
    Log("Game upscaler: FSR (%s); enable AMD FSR 2 (or DLSS if shown) in the game graphics menu",
        choice==GameUpscaler::FSR?"chosen":amdOnly?"Auto, AMD-only PC":"Auto, GTX GPU");
  }else if(modSet[0]=='1'){
    // Hand the game back to DLSS only if the mod switched it to FSR 2 earlier.
    changed|=WriteSettingValue(xml,"fsr2Index","0");SaveExperimentSetting("ModSetFsr2",nullptr);
    Log("Game upscaler: %s; the mod's fsr2Index removed from system.xml",choice==GameUpscaler::DLSS?"DLSS chosen":"Auto, NVIDIA RTX GPU present");
  }else Log("Game upscaler: game settings kept (%s)",choice==GameUpscaler::DLSS?"DLSS chosen":"Auto, NVIDIA RTX GPU present");
  if(!changed)return;
  std::string backup=std::string(path)+".fgvk-backup";
  CopyFileA(path,backup.c_str(),TRUE);   // first original only
  std::string temp=std::string(path)+".fgvk-tmp";
  HANDLE out=CreateFileA(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
  if(out==INVALID_HANDLE_VALUE){Log("Game upscaler: system.xml could not be written (error %lu)",GetLastError());return;}
  DWORD written=0;const BOOL ok=WriteFile(out,xml.data(),(DWORD)xml.size(),&written,nullptr) && written==xml.size();CloseHandle(out);
  if(!ok || !MoveFileExA(temp.c_str(),path,MOVEFILE_REPLACE_EXISTING)){DeleteFileA(temp.c_str());Log("Game upscaler: system.xml update failed (error %lu)",GetLastError());}
}
static bool installed=false;
extern "C" __declspec(dllexport) void __cdecl RDR2FGRegisterCamera(){
  static bool registered=false;
  if(installed && !registered)registered=fgvk::RegisterRdrCamera(fgModule);
}
BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID reserved) {
  if(reason==DLL_PROCESS_ATTACH){
    DisableThreadLibraryCalls(h);
    fgModule=h;
    char exe[MAX_PATH]{}; GetModuleFileNameA(nullptr,exe,MAX_PATH);
    const char* base=strrchr(exe,'\\'); base=base?base+1:exe;
    if(_stricmp(base,"RDR2.exe")!=0) return TRUE;
    fgvk::LogInit(); fgvk::LoadConfig();
    fgvk::SetDebugLogging(fgvk::Cfg().debugLogging);
    // Process-only: the Vulkan loader skips the layer for this game, other games keep it.
    if(fgvk::ReadDisableReShadeLayer()){SetEnvironmentVariableA("DISABLE_VK_LAYER_reshade_1","1");fgvk::Log("ReShade Vulkan layer disabled for this process");}
    if(fgvk::OptiScalerPresent()){const bool optiLoaded=GetModuleHandleA("OptiScaler.dll")||GetModuleHandleA("OptiScaler.asi");fgvk::Log(optiLoaded?"OptiScaler module active in-process alongside RDR2VulkanFG":"OptiScaler.ini beside the game is inactive (module not loaded); native DLSS 5 available");}
    if(!fgvk::Cfg().enabled){ fgvk::Log("FG disabled; native rendering, no diagnostic hooks"); return TRUE; }
    if(GameUsesDX12()){ fgvk::Log("Game is set to DirectX 12; the mod stays off (Vulkan only), no hooks installed"); return TRUE; }
    {char trace[8]{};fgvk::ReadExperimentSetting("NgxTrace",trace,sizeof(trace));if(trace[0]=='1')fgvk::InstallNgxTrace();}
    // Before the game's NGX loader runs: on PCs without NVIDIA's driver the game's DLSS setting outputs FSR.
    fgvk::InstallNgxStandin(h);
    ApplyGameUpscaler();
    if(!fgvk::Cfg().applicationId){ fgvk::Log("ApplicationId missing; refusing BG3 identity and leaving game untouched"); return TRUE; }
    fgvk::Log("mor3a RDR2 Vulkan FG %s; provider=%s; installing early hooks",fgvk::kModVersion,fgvk::Cfg().provider==fgvk::FGProvider::DLSSGBridge?"DLSSG DX12 bridge":fgvk::Cfg().provider==fgvk::FGProvider::XeSS?"XeSS experimental":fgvk::Cfg().provider==fgvk::FGProvider::FSR3?"FSR3":fgvk::Cfg().provider==fgvk::FGProvider::ANR?"ANR":"DLSSG");
    // Simulation reaches the same graphics-start gate as a real AMD GPU.
    // DllMain must never wait on or display the modal warning.
    const bool inputsReady=!fgvk::Cfg().simulateUnsupportedAMD && fgvk::InstallEarlyNgxHooks();
    if(!inputsReady && !fgvk::Cfg().simulateUnsupportedAMD){RuntimeErrors::ReportError(RuntimeErrors::Code::HookInstall,"Early NGX routing failed; FG disabled, native Vulkan menu path requested");fgvk::Log("Early NGX routing failed; keeping native rendering and attempting independent menu hooks");}
    // The game's FSR 2 path works on every GPU vendor: FG inputs plus the optional SDK upscaler.
    fgvk::InstallFsr2Hooks();
    installed=fgvk::InstallVkHooks(inputsReady);
    if(fgvk::ReadCameraScan())fgvk::StartCameraScan();
  }else if(reason==DLL_PROCESS_DETACH && installed && !reserved){
    // Explicit unloading is unsupported while presents or the upstream watchdog run.
    // Process termination needs no detour teardown under the Windows loader lock.
  }
  return TRUE;
}

