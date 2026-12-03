#include "config.h"
#include "upscale_scale.h"
#include "update_check.h"
#include "log.h"
#include "inimigrate.h"
#include "menu.h"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <mutex>
#include <vector>
namespace fgvk {
static Config g_cfg;
static Runtime g_rt;
static bool probeRequested{};
const Config& Cfg(){ return g_cfg; }
Runtime& Rt(){ return g_rt; }
static void IniPath(char* out,size_t n);
void SaveNextProvider(FGProvider provider){
  char path[MAX_PATH]{};IniPath(path,sizeof(path));
  WritePrivateProfileStringA("fgvk","FGProvider",provider==FGProvider::XeSS?"XeSS":provider==FGProvider::FSR3?"FSRFG":provider==FGProvider::ANR?"ANR":provider==FGProvider::Off?"OFF":"DLSSG",path);
  WritePrivateProfileStringA("fgvk","UserFGOff","0",path);
}
void SaveDLSSGBackend(bool native){
  char path[MAX_PATH]{};IniPath(path,sizeof(path));
  WritePrivateProfileStringA("fgvk","DLSSGBackend",native?"Native":"Bridge",path);
  Log("DLSS-G backend setting saved: %s (restart required)",native?"Native":"Bridge");
}
void SaveDLSSGFrames(uint32_t frames){
  frames=(std::clamp)(frames,1u,5u);
  char path[MAX_PATH]{},value[16]{};IniPath(path,sizeof(path));
  snprintf(value,sizeof(value),"%u",frames);
  WritePrivateProfileStringA("fgvk","DLSSGFrames",value,path);
}
bool LoadFPSCounter(){char path[MAX_PATH]{};IniPath(path,sizeof(path));return GetPrivateProfileIntA("fgvk","ShowFPS",0,path)!=0;}
uint32_t LoadFPSCap(){char path[MAX_PATH]{};IniPath(path,sizeof(path));int v=GetPrivateProfileIntA("fgvk","FPSCap",0,path);return v<0?0u:v>480?480u:(uint32_t)v;}
bool ReadStabilityOption(const char* key,bool fallback){char path[MAX_PATH]{};IniPath(path,sizeof(path));return GetPrivateProfileIntA("fgvk",key,fallback?1:0,path)!=0;}
void SaveStabilityOption(const char* key,bool enabled){char path[MAX_PATH]{};IniPath(path,sizeof(path));WritePrivateProfileStringA("fgvk",key,enabled?"1":"0",path);}
void SaveDepthSeparation(float value){
  if(!(value>=1.f && value<=200.f))return;
  char path[MAX_PATH]{},text[32]{};IniPath(path,sizeof(path));snprintf(text,sizeof(text),"%.2f",value);
  WritePrivateProfileStringA("fgvk","DepthSeparation",text,path);g_rt.depthSeparation=value;
  Log("Experimental depth separation changed to %.2f (NVIDIA linear-depth heuristic)",value);
}
int ReadDLSSGPreset(){char path[MAX_PATH]{};IniPath(path,sizeof(path));int v=GetPrivateProfileIntA("fgvk","DLSSGPreset",1,path);return v>=0 && v<=3?v:0;}
void SaveDLSSGPreset(int value){char path[MAX_PATH]{},text[16]{};IniPath(path,sizeof(path));snprintf(text,sizeof(text),"%d",value);WritePrivateProfileStringA("fgvk","DLSSGPreset",text,path);}
// Multiplies only the scale sent to DLSS-G, to compare motion magnitude in game.
static std::atomic<float> g_mvecTestScale{0.f};
float MvecTestScale(){float v=g_mvecTestScale.load(std::memory_order_relaxed);if(v>0.f)return v;char path[MAX_PATH]{},text[32]{};IniPath(path,sizeof(path));GetPrivateProfileStringA("fgvk","MvecTestScale","1.0",text,sizeof(text),path);v=(float)atof(text);if(v<.25f||v>3.f)v=1.f;g_mvecTestScale=v;return v;}
void SetMvecTestScale(float scale){g_mvecTestScale=scale;char text[32]{};snprintf(text,sizeof(text),"%.2f",scale);SaveExperimentSetting("MvecTestScale",text);}
// 0 = identity, 1 = measured clipToPrevClip, 2 = measured with both directions swapped.
static std::atomic<int> g_cameraMatrixMode{-1};
int CameraMatrixMode(){int v=g_cameraMatrixMode.load();if(v<0){char path[MAX_PATH]{};IniPath(path,sizeof(path));v=GetPrivateProfileIntA("fgvk","CameraMatrixMode",1,path);if(v<0||v>2)v=1;g_cameraMatrixMode=v;}return v;}
void SetCameraMatrixMode(int mode){g_cameraMatrixMode=mode;char text[16]{};snprintf(text,sizeof(text),"%d",mode);SaveExperimentSetting("CameraMatrixMode",text);}
bool FrameProbeEnabled(){static const bool enabled=[](){char path[MAX_PATH]{};IniPath(path,sizeof(path));return GetPrivateProfileIntA("fgvk","FrameProbe",0,path)!=0;}();return enabled;}
bool ReadDisableReShadeLayer(){char path[MAX_PATH]{};IniPath(path,sizeof(path));return GetPrivateProfileIntA("fgvk","DisableReShadeLayer",0,path)!=0;}
bool OptiScalerPresent(){static const bool present=[](){char path[MAX_PATH]{};GetModuleFileNameA(nullptr,path,MAX_PATH);char* slash=strrchr(path,'\\');if(!slash)return false;strcpy_s(slash+1,MAX_PATH-(slash+1-path),"OptiScaler.ini");return GetFileAttributesA(path)!=INVALID_FILE_ATTRIBUTES;}();return present;}
bool ReadCameraScan(){char path[MAX_PATH]{};IniPath(path,sizeof(path));return GetPrivateProfileIntA("fgvk","CameraScan",0,path)!=0;}
bool ReadFullscreenMenuDetection(){char path[MAX_PATH]{};IniPath(path,sizeof(path));return GetPrivateProfileIntA("fgvk","FullscreenMenuDetection",0,path)!=0;}
int ReadDLSSPreset(){char path[MAX_PATH]{};IniPath(path,sizeof(path));int v=GetPrivateProfileIntA("fgvk","DLSSPreset",0,path);return v>=10 && v<=13?v:0;}
void SaveDLSSPreset(int value){char path[MAX_PATH]{},text[16]{};IniPath(path,sizeof(path));snprintf(text,sizeof(text),"%d",value);WritePrivateProfileStringA("fgvk","DLSSPreset",text,path);}
static std::atomic<int> liveResolutionScale{-1};
int ReadResolutionScale(){
  char path[MAX_PATH]{};IniPath(path,sizeof(path));
  return (int)ClampUpscaleScaleMode(GetPrivateProfileIntA("fgvk","ResolutionScale",0,path));
}
int LiveResolutionScale(){
  int v=liveResolutionScale.load(std::memory_order_relaxed);
  if(v<0){v=ReadResolutionScale();int expected=-1;liveResolutionScale.compare_exchange_strong(expected,v);v=liveResolutionScale.load(std::memory_order_relaxed);}
  return v;
}
void SaveResolutionScale(int mode){
  const int clamped=(int)ClampUpscaleScaleMode(mode);
  char path[MAX_PATH]{};IniPath(path,sizeof(path));
  char text[16]{};snprintf(text,sizeof(text),"%d",clamped);
  WritePrivateProfileStringA("fgvk","ResolutionScale",text,path);
  liveResolutionScale.store(clamped,std::memory_order_relaxed);
  Log("Resolution scale changed to %d (0=Game default, 1=DLAA/FSRAA 100%%, 2=UltraQuality 77%%, 3=Quality 67%%, 4=Balanced 58%%, 5=Perf 50%%, 6=UltraPerf 33%%)",clamped);
}
static std::mutex g_dlssNrMutex;
static bool g_dlssNrLoaded=false;
static DlssNrSettings g_dlssNrLive{};
static uint64_t g_dlssNrActivation{};
DlssNrSettings ReadDlssNrSettings(){
  char path[MAX_PATH]{};IniPath(path,sizeof(path));
  auto readF=[&](const char* key,float defVal){
    char buf[32]{};GetPrivateProfileStringA("fgvk",key,"",buf,sizeof(buf),path);
    return buf[0]?(float)atof(buf):defVal;
  };
  DlssNrSettings s;
  s.enabled=GetPrivateProfileIntA("fgvk","DLSS5Enabled",0,path)!=0;
  s.preset=GetPrivateProfileIntA("fgvk","DLSS5Preset",0,path);
  s.style=GetPrivateProfileIntA("fgvk","DLSS5Style",0,path);
  s.placement=GetPrivateProfileIntA("fgvk","DLSS5Placement",1,path);
  s.scaleMode=GetPrivateProfileIntA("fgvk","DLSS5ScaleMode",0,path);
  s.passes=GetPrivateProfileIntA("fgvk","DLSS5Passes",1,path);
  s.maskBlendMode=GetPrivateProfileIntA("fgvk","DLSS5MaskBlendMode",0,path);
  s.workingScale=readF("DLSS5WorkingScale",0.75f);
  s.intensity=readF("DLSS5Intensity",1.00f);
  s.localStructure=readF("DLSS5LocalStructure",1.00f);
  s.localTone=readF("DLSS5LocalTone",0.50f);
  s.skinStructure=readF("DLSS5SkinStructure",-1.00f);
  s.autoMask=GetPrivateProfileIntA("fgvk","DLSS5AutoMask",1,path)!=0;
  s.directFinish=GetPrivateProfileIntA("fgvk","DLSS5DirectFinish",0,path)!=0;
  s.beforeAfterMode=GetPrivateProfileIntA("fgvk","DLSS5BeforeAfter",0,path)!=0;
  s.transferStrength=readF("DLSS5TransferStrength",1.00f);
  s.colourStrength=readF("DLSS5ColourStrength",1.00f);
  s.exposureBias=readF("DLSS5ExposureBias",1.00f);
  s.whitePointMode=GetPrivateProfileIntA("fgvk","DLSS5WhitePointMode",0,path);
  s.maxRatio=readF("DLSS5MaxRatio",4.00f);
  s.lookBrightness=readF("DLSS5Brightness",1.00f);
  s.lookContrast=readF("DLSS5Contrast",1.00f);
  s.lookSaturation=readF("DLSS5Saturation",1.00f);
  return ClampDlssNrSettings(s);
}
DlssNrSettings LiveDlssNrSettings(uint64_t* activation){
  std::lock_guard<std::mutex> lock(g_dlssNrMutex);
  if(!g_dlssNrLoaded){g_dlssNrLive=ReadDlssNrSettings();g_dlssNrLoaded=true;}
  if(activation)*activation=g_dlssNrActivation;
  return g_dlssNrLive;
}
void SetLiveDlssNrSettings(const DlssNrSettings& raw){
  const DlssNrSettings s=ClampDlssNrSettings(raw);
  std::lock_guard<std::mutex> lock(g_dlssNrMutex);
  if(!s.enabled || !s.beforeAfterMode)g_rt.dlssNrTempBypass.store(false,std::memory_order_relaxed);
  if(s.enabled && (!g_dlssNrLoaded || !g_dlssNrLive.enabled))++g_dlssNrActivation;
  g_dlssNrLive=s;g_dlssNrLoaded=true;
}
void SaveDlssNrSettings(const DlssNrSettings& raw){
  const DlssNrSettings s=ClampDlssNrSettings(raw);
  SetLiveDlssNrSettings(s);
  char path[MAX_PATH]{};IniPath(path,sizeof(path));
  auto writeI=[&](const char* k,int v){char b[16]{};snprintf(b,sizeof(b),"%d",v);WritePrivateProfileStringA("fgvk",k,b,path);};
  auto writeF=[&](const char* k,float v){char b[24]{};snprintf(b,sizeof(b),"%.2f",v);WritePrivateProfileStringA("fgvk",k,b,path);};
  writeI("DLSS5Enabled",s.enabled?1:0);
  writeI("DLSS5Preset",s.preset);
  writeI("DLSS5Style",s.style);
  writeI("DLSS5Placement",s.placement);
  writeI("DLSS5ScaleMode",s.scaleMode);
  writeI("DLSS5Passes",s.passes);
  writeI("DLSS5MaskBlendMode",s.maskBlendMode);
  writeF("DLSS5WorkingScale",s.workingScale);
  writeF("DLSS5Intensity",s.intensity);
  writeF("DLSS5LocalStructure",s.localStructure);
  writeF("DLSS5LocalTone",s.localTone);
  writeF("DLSS5SkinStructure",s.skinStructure);
  writeI("DLSS5AutoMask",s.autoMask?1:0);
  writeI("DLSS5DirectFinish",s.directFinish?1:0);
  writeI("DLSS5BeforeAfter",s.beforeAfterMode?1:0);
  writeF("DLSS5TransferStrength",s.transferStrength);
  writeF("DLSS5ColourStrength",s.colourStrength);
  writeF("DLSS5ExposureBias",s.exposureBias);
  writeI("DLSS5WhitePointMode",s.whitePointMode);
  writeF("DLSS5MaxRatio",s.maxRatio);
  writeF("DLSS5Brightness",s.lookBrightness);
  writeF("DLSS5Contrast",s.lookContrast);
  writeF("DLSS5Saturation",s.lookSaturation);
}
void SaveExperimentSetting(const char* key,const char* value){char path[MAX_PATH]{};IniPath(path,sizeof(path));WritePrivateProfileStringA("fgvk",key,value,path);}
void SaveOutputFPSCap(uint32_t cap){char value[16]{};cap=(std::min)(1000u,cap);snprintf(value,sizeof(value),"%u",cap);SaveExperimentSetting("OutputFPSCap",value);g_rt.outputFPSCap=cap;}
void SaveFPSCap(uint32_t cap){char path[MAX_PATH]{};IniPath(path,sizeof(path));char value[16]{};snprintf(value,sizeof(value),"%u",cap);WritePrivateProfileStringA("fgvk","FPSCap",value,path);g_rt.fpsCap=cap;}
void SaveDynamicFG(bool enabled){char path[MAX_PATH]{};IniPath(path,sizeof(path));WritePrivateProfileStringA("fgvk","DynamicFG",enabled?"1":"0",path);g_rt.dynamicFG=enabled;}
void SaveDynamicTargetFPS(uint32_t cap){
  cap=(cap>0 && cap<30)?30u:cap>480?480u:cap;
  char path[MAX_PATH]{};IniPath(path,sizeof(path));char value[16]{};snprintf(value,sizeof(value),"%u",cap);
  WritePrivateProfileStringA("fgvk","DynamicTargetFPS",value,path);g_rt.dynamicTargetFPS=cap;
}
uint32_t EffectiveRefreshRateHz(){
  static HWND cachedWindow=nullptr;
  static uint32_t cachedHz=0;
  static ULONGLONG cachedAt=0;
  const ULONGLONG now=GetTickCount64();
  if(cachedHz && now-cachedAt<2000ull)return cachedHz;
  const HWND fg=GetForegroundWindow();
  if(fg){
    DWORD pid=0;
    GetWindowThreadProcessId(fg,&pid);
    if(pid==GetCurrentProcessId())cachedWindow=fg;
  }
  uint32_t hz=0;
  if(cachedWindow && IsWindow(cachedWindow)){
    const HMONITOR mon=MonitorFromWindow(cachedWindow,MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW info{};info.cbSize=sizeof(info);
    if(mon && GetMonitorInfoW(mon,&info)){
      DEVMODEW mode{};mode.dmSize=sizeof(mode);
      if(EnumDisplaySettingsW(info.szDevice,ENUM_CURRENT_SETTINGS,&mode) && mode.dmDisplayFrequency>=30 && mode.dmDisplayFrequency<=480)
        hz=(uint32_t)mode.dmDisplayFrequency;
    }
  }
  if(!hz){
    DEVMODEW mode{};mode.dmSize=sizeof(mode);
    if(EnumDisplaySettingsW(nullptr,ENUM_CURRENT_SETTINGS,&mode) && mode.dmDisplayFrequency>=30 && mode.dmDisplayFrequency<=480)
      hz=(uint32_t)mode.dmDisplayFrequency;
  }
  cachedHz=hz?hz:120u;
  cachedAt=now;
  return cachedHz;
}
void SaveVRRMode(bool enabled){
  char path[MAX_PATH]{};IniPath(path,sizeof(path));
  WritePrivateProfileStringA("fgvk","VRRMode",enabled?"1":"0",path);
  g_rt.vrrMode.store(enabled,std::memory_order_relaxed);
  Log("VRR compatibility mode -> %s",(enabled?"ON":"OFF"));
}
uint32_t EffectiveVrrOutputCapHz(){
  const uint32_t manual=g_rt.outputFPSCap.load(std::memory_order_relaxed);
  if(!g_rt.vrrMode.load(std::memory_order_relaxed))return manual;
  const uint32_t vrrCap=VrrSafeOutputCapHz(EffectiveRefreshRateHz());
  if(!vrrCap)return manual;
  return manual?(std::min)(manual,vrrCap):vrrCap;
}
void SaveMenuKey(int vk){char path[MAX_PATH]{};IniPath(path,sizeof(path));char value[16]{};snprintf(value,sizeof(value),"0x%X",vk);WritePrivateProfileStringA("fgvk","MenuKey",value,path);g_rt.menuKey=vk;}
float LoadMenuScale(){char path[MAX_PATH]{};IniPath(path,sizeof(path));char value[16]{};GetPrivateProfileStringA("fgvk","MenuScale","1",value,sizeof(value),path);float v=(float)atof(value);return v<0.8f?0.8f:v>2.5f?2.5f:v;}
void SaveMenuScale(float scale){char path[MAX_PATH]{};IniPath(path,sizeof(path));char value[16]{};snprintf(value,sizeof(value),"%.2f",scale);WritePrivateProfileStringA("fgvk","MenuScale",value,path);}
float LoadFPSScale(){char path[MAX_PATH]{};IniPath(path,sizeof(path));char value[16]{};GetPrivateProfileStringA("fgvk","FPSScale","1",value,sizeof(value),path);float v=(float)atof(value);return v<0.8f?0.8f:v>2.5f?2.5f:v;}
void SaveFPSScale(float scale){char path[MAX_PATH]{};IniPath(path,sizeof(path));char value[16]{};snprintf(value,sizeof(value),"%.2f",scale);WritePrivateProfileStringA("fgvk","FPSScale",value,path);}
void SaveFPSCounter(bool enabled){char path[MAX_PATH]{};IniPath(path,sizeof(path));WritePrivateProfileStringA("fgvk","ShowFPS",enabled?"1":"0",path);}
bool PerformanceProbeRequested(){return probeRequested;}
void EndPerformanceProbe(){probeRequested=false;char path[MAX_PATH]{};IniPath(path,sizeof(path));WritePrivateProfileStringA("fgvk","BenchmarkFG","0",path);}

// Edge-triggered key polling on the present thread. GetAsyncKeyState is cheap (no message pump).
static bool Pressed(int vk, bool& was){
  if(vk<=0) return false;
  bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
  bool edge = down && !was; was = down; return edge;
}
static std::atomic<int> g_pauseOnFocus{-1};
bool PauseOnFocusLoss(){int v=g_pauseOnFocus.load();if(v<0){char path[MAX_PATH]{};IniPath(path,sizeof(path));v=GetPrivateProfileIntA("fgvk","PauseFGOnFocusLoss",1,path)!=0?1:0;g_pauseOnFocus=v;}return v!=0;}
void SetPauseOnFocusLoss(bool enabled){g_pauseOnFocus=enabled?1:0;SaveExperimentSetting("PauseFGOnFocusLoss",enabled?"1":"0");}
bool PollHotkeys(){
  static bool wT=false, wC=false, wD=false, wDM=false;
  // Set while generation is off only because the game is in the background; never saved.
  static bool focusPaused=false;
  bool changed=false;
  bool off=false;uint32_t frames=1;
  if(ConsumeMenuRequest(off,frames)){
    g_rt.fgUserOff=off;g_rt.frames=frames;focusPaused=false;
    Log("menu: FG=%d mode=x%u",!off,frames+1);changed=true;
  }
  bool gameFocused=false;auto foreground=GetForegroundWindow();DWORD foregroundPid{};if(foreground)GetWindowThreadProcessId(foreground,&foregroundPid);gameFocused=foregroundPid==GetCurrentProcessId();
  if(!gameFocused && !focusPaused && !g_rt.fgUserOff && PauseOnFocusLoss()){focusPaused=true;g_rt.fgUserOff=true;changed=true;Log("focus: FG paused, game in background");}
  else if(focusPaused && (gameFocused || !PauseOnFocusLoss())){focusPaused=false;g_rt.fgUserOff=false;changed=true;Log("focus: FG resumed");}
  bool toggle=Pressed(g_cfg.keyToggleFG,wT),cycle=Pressed(g_cfg.keyCycleFrames,wC);
  bool toggleDlss5=Pressed(g_cfg.keyToggleDLSS5,wD) || (g_cfg.keyToggleDLSS5==VK_SUBTRACT && Pressed(VK_OEM_MINUS,wDM));
  if(gameFocused && toggle){ g_rt.fgUserOff = !g_rt.fgUserOff; Log("hotkey: FG %s by user", g_rt.fgUserOff?"OFF":"ON"); changed=true; }
  if(gameFocused && cycle && IsDX12Bridge(g_cfg.provider)){auto max=g_rt.maxFrames.load();g_rt.frames=g_rt.frames>=max?1:g_rt.frames+1;Log("hotkey: generated frames -> %u (x%u)",g_rt.frames,g_rt.frames+1);changed=true;}
  if(gameFocused && toggleDlss5){
    DlssNrSettings nr = LiveDlssNrSettings();
    if(nr.beforeAfterMode && nr.enabled){
      const bool nextBypass = !g_rt.dlssNrTempBypass.load(std::memory_order_relaxed);
      g_rt.dlssNrTempBypass.store(nextBypass, std::memory_order_relaxed);
      Log("hotkey: DLSS 5 Before/After -> %s (instant bypass)", nextBypass ? "Original" : "DLSS 5");
    }else{
      g_rt.dlssNrTempBypass.store(false, std::memory_order_relaxed);
      nr.enabled = !nr.enabled;
      SaveDlssNrSettings(nr);
      Log("hotkey: DLSS 5 %s by user", nr.enabled ? "ON" : "OFF");
    }
  }
  if(changed){char path[MAX_PATH]{},value[16]{};IniPath(path,sizeof(path));snprintf(value,sizeof(value),"%u",g_rt.frames);WritePrivateProfileStringA("fgvk","DLSSGFrames",value,path);WritePrivateProfileStringA("fgvk","UserFGOff",g_rt.fgUserOff && !focusPaused?"1":"0",path);}
  UpdateMenuRuntime(g_rt.fgUserOff,g_rt.frames);return changed;
}

static bool g_iniUsingFallback=false;
static bool IsGameIniWritable(const char* gameDir, const char* gameIni){
  if(GetFileAttributesA(gameIni)!=INVALID_FILE_ATTRIBUTES){
    HANDLE h=CreateFileA(gameIni,FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(h!=INVALID_HANDLE_VALUE){CloseHandle(h);return true;}
    return false;
  }
  char probe[MAX_PATH]{};
  snprintf(probe,sizeof(probe),"%s.fgvk_write_test",gameDir);
  HANDLE h=CreateFileA(probe,GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_HIDDEN|FILE_FLAG_DELETE_ON_CLOSE,nullptr);
  if(h!=INVALID_HANDLE_VALUE){CloseHandle(h);return true;}
  return false;
}
static void IniPath(char* out, size_t n){
  static std::once_flag once;
  static char cachedPath[MAX_PATH]{};
  std::call_once(once,[](){
    HMODULE self{}; GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)&IniPath,&self);
    char dir[MAX_PATH]{}; GetModuleFileNameA(self,dir,MAX_PATH); char* s=strrchr(dir,'\\'); if(s) *(s+1)=0;
    char gameIni[MAX_PATH]{};
    snprintf(gameIni,sizeof(gameIni),"%sRDR2VulkanFG.ini",dir);
    if(IsGameIniWritable(dir,gameIni)){
      snprintf(cachedPath,sizeof(cachedPath),"%s",gameIni);
      return;
    }
    char localApp[MAX_PATH]{};
    DWORD len=GetEnvironmentVariableA("LOCALAPPDATA",localApp,sizeof(localApp));
    if(len>0 && len<sizeof(localApp)-40){
      char fallbackDir[MAX_PATH]{}, fallbackIni[MAX_PATH]{};
      snprintf(fallbackDir,sizeof(fallbackDir),"%s\\RDR2VulkanFG",localApp);
      CreateDirectoryA(fallbackDir,nullptr);
      snprintf(fallbackIni,sizeof(fallbackIni),"%s\\RDR2VulkanFG.ini",fallbackDir);
      if(GetFileAttributesA(fallbackIni)==INVALID_FILE_ATTRIBUTES &&
         GetFileAttributesA(gameIni)!=INVALID_FILE_ATTRIBUTES){
        CopyFileA(gameIni,fallbackIni,TRUE);
      }
      snprintf(cachedPath,sizeof(cachedPath),"%s",fallbackIni);
      g_iniUsingFallback=true;
      return;
    }
    snprintf(cachedPath,sizeof(cachedPath),"%s",gameIni);
  });
  snprintf(out,n,"%s",cachedPath);
}

static void WriteDefaults(const char* path){
  FILE* f=nullptr; if(fopen_s(&f,path,"w")!=0 || !f) return;
  fputs(
    "; RDR2 Vulkan Frame Generation 2.3NR. Edit advanced settings with the game closed.\n"
    "[fgvk]\n"
    "Enabled=1\n"
    "FGProvider=DLSSG\nDLSSGBackend=Native\nCameraSource=Neutral\nCameraMaxAgeMs=50\nCameraAudit=0\nDiagnostics=0\nIntervalLogging=0\nOutputFPSCap=0\n"
    "ApplicationId=0x60E8AB7\n"
    "; With FSR 2 selected in the game: Latest = FSR 4 where supported, else FSR 3.1; FSR3 = FSR 3.1; Game = game's FSR 2\n"
    "FSRUpscaler=Latest\n"
    "; Game upscaler on Vulkan, applied at game start: Auto = FSR on AMD-only PCs, DLSS otherwise; FSR; DLSS\n"
    "GameUpscaler=Auto\n"
    "ResolutionScale=0\n"
    "DLSS5Enabled=0\n"
    "DLSS5Preset=0\n"
    "DLSS5Style=0\n"
    "DLSS5Placement=1\n"
    "DLSS5ScaleMode=0\n"
    "DLSS5WorkingScale=0.75\n"
    "DLSS5Intensity=1.00\n"
    "DLSS5LocalStructure=1.00\n"
    "DLSS5LocalTone=0.50\n"
    "DLSS5SkinStructure=-1.00\n"
    "DLSS5AutoMask=1\n"
    "DLSS5TransferStrength=1.00\n"
    "DLSS5ColourStrength=1.00\n"
    "DLSS5ExposureBias=1.00\n"
    "DLSS5WhitePointMode=0\n"
    "DLSS5MaxRatio=4.00\n"
    "DLSS5Brightness=1.00\n"
    "DLSS5Contrast=1.00\n"
    "DLSS5Saturation=1.00\n"
    "; Settings format; fgvk updates older files automatically. Do not edit.\n"
    "ConfigVersion=2\nDebugLogging=0\nMenuKey=0x2D\nShowFPS=1\nFPSScale=1.00\n"
    "; Generated frames per real frame: 1 = x2 through 5 = x6 (clamped to what the GPU supports)\n"
    "DLSSGFrames=1\n"
    "; DLSS-G preset: 0=profile/default, 1=A (Quality), 2=B, 3=C (Fast / Lite)\n"
    "DLSSGPreset=1\n"
    "; Native Reflex: 1 = low latency, 2 = low latency + boost\n"
    "ReflexMode=1\n"
    "; Native Vulkan SDK wait: 0 = default, 1 = enable; restart the game after changes\n"
    "ReflexSleep=0\n"
    "; The DLSS-SR output precedes final color processing and is transient.\n"
    "; Leave it untagged; frame generation uses the final backbuffer for color.\n"
    "TagHUDLess=0\nNativeHUDProtection=1\n"
    "; Force swapchain VSync / FIFO to reduce tearing (0 = off, 1 = on; requires game restart)\n"
    "AntiTearing=0\n"
    "; VRR compatibility for FreeSync / Adaptive-Sync / HDMI VRR displays without G-Sync (0 = off, 1 = on)\n"
    "VRRMode=0\n"
    "FullscreenMenuDetection=0\n"
    "; Feed a fully transparent UI color+alpha layer (0 = none)\n"
    "TagUI=0\n"
    "; While frame generation is on, wait (max 100 ms) for the frame's GPU work before marking PresentStart.\n"
    "; Smooths bursty multi-frame-generation pacing at a small fps cost. 0 = off\n"
    "PresentPacing=1\n"
    "; Frame rate limit on the present thread in frames per second (0 = unlimited). Can also be set in the menu.\n"
    "FPSCap=0\n"
    "; Motion-vector scale handed to Streamline: 1 = the game's DLSS scale divided by the motion-vector buffer size\n"
    "; (Streamline multiplies it back by that size before DLSS-G sees it). 0 = raw values, 1500x too large; A/B only.\n"
    "MvecScaleNormalized=1\n"
    "; DLSS-G turns on after this many consecutive frames with a DLSS-SR evaluate (world rendering)\n"
    "OnAfterEvalFrames=60\n"
    "NoDLSSGraceMs=250\n"
    "; Hotkeys as Windows virtual-key codes (decimal or 0x hex; 0 disables). 106 = numpad *, 35 = End, 109 = numpad -\n"
    "KeyToggleFG=0x6A\n"
    "KeyCycleFrames=0x23\n"
    "KeyToggleDLSS5=0x6D\n", f);
  fclose(f);
}

// Display adapters from user32 (safe under the loader lock, unlike DXGI factory creation).
// A laptop with an NVIDIA GPU beside an AMD iGPU keeps DLSS-G.
GameUpscaler ReadGameUpscaler(){
  char path[MAX_PATH];IniPath(path,sizeof(path));char v[16]{};
  GetPrivateProfileStringA("fgvk","GameUpscaler","Auto",v,sizeof(v),path);
  return _stricmp(v,"FSR")==0?GameUpscaler::FSR:_stricmp(v,"DLSS")==0?GameUpscaler::DLSS:GameUpscaler::Auto;
}
void ReadExperimentSetting(const char* key,char* out,size_t n){
  char path[MAX_PATH];IniPath(path,sizeof(path));GetPrivateProfileStringA("fgvk",key,"",out,(DWORD)n,path);
}
// Live choice: the DLSS evaluate reads this every frame, so the menu switches DLSS <-> FSR at once.
static std::atomic<int> liveUpscaler{-1};
GameUpscaler LiveGameUpscaler(){int v=liveUpscaler.load();if(v<0){v=int(ReadGameUpscaler());int expected=-1;liveUpscaler.compare_exchange_strong(expected,v);v=liveUpscaler.load();}return GameUpscaler(v);}
void SaveGameUpscaler(GameUpscaler value){
  char path[MAX_PATH];IniPath(path,sizeof(path));
  WritePrivateProfileStringA("fgvk","GameUpscaler",value==GameUpscaler::FSR?"FSR":value==GameUpscaler::DLSS?"DLSS":"Auto",path);
  liveUpscaler.store(int(value));
}
// Hidden developer test (INI SimulateAMD=1, never in the public INI): this NVIDIA PC takes the
// AMD-only code paths. NGX is hidden from the game, NVIDIA Vulkan extensions are hidden, and FSR FG
// uses the single-graphics-queue layout. It cannot reproduce AMD's driver itself.
bool SimulateAmd(){
  static int value=-1;
  if(value<0){char v[8]{};ReadExperimentSetting("SimulateAMD",v,sizeof(v));value=v[0]=='1'?1:0;}
  return value==1;
}
static bool ContainsAsciiI(const char* haystack,const char* needle){
  if(!haystack || !needle || !*needle)return false;
  const size_t n=strlen(needle);
  for(const char* p=haystack;*p;++p)if(_strnicmp(p,needle,n)==0)return true;
  return false;
}
static bool ContainsWideI(const wchar_t* haystack,const wchar_t* needle){
  if(!haystack || !needle || !*needle)return false;
  const size_t n=wcslen(needle);
  for(const wchar_t* p=haystack;*p;++p)if(_wcsnicmp(p,needle,n)==0)return true;
  return false;
}
struct GpuInventory {
  bool amd=false;
  bool nvidia=false;
  bool rtx=false;
  bool rtx30=false;
  bool rtx40Plus=false;
  bool enumerated=false;
};
// Enumerate active display adapters from HKLM\HARDWARE\DEVICEMAP\VIDEO (pure registry
// reads, loader-lock safe with no cfgmgr32 PnP RPC) so render-only Optimus/MUX-less
// NVIDIA dGPUs are never missed behind an AMD iGPU.
static bool ReadRegWideText(HKEY key,const wchar_t* valueName,wchar_t* out,size_t cap){
  if(!key || !valueName || !out || !cap)return false;
  out[0]=0;
  DWORD type=0,bytes=DWORD((cap-1)*sizeof(wchar_t));
  if(RegQueryValueExW(key,valueName,nullptr,&type,reinterpret_cast<LPBYTE>(out),&bytes)!=ERROR_SUCCESS)return false;
  if(type!=REG_SZ && type!=REG_EXPAND_SZ && type!=REG_BINARY)return false;
  const size_t chars=bytes/sizeof(wchar_t);
  out[(std::min)(chars,cap-1)]=0;
  return out[0]!=0;
}
static GpuInventory ProbePciDisplayAdapters(){
  static const GpuInventory cached=[](){
    const DWORD savedErr=GetLastError();
    GpuInventory inv{};
    HKEY videoMap{};
    if(RegOpenKeyExW(HKEY_LOCAL_MACHINE,L"HARDWARE\\DEVICEMAP\\VIDEO",0,KEY_READ,&videoMap)==ERROR_SUCCESS){
      for(DWORD idx=0;;++idx){
        wchar_t valName[128]{},targetPath[512]{};
        DWORD nameLen=128,type=0,dataBytes=sizeof(targetPath)-sizeof(wchar_t);
        const LSTATUS rc=RegEnumValueW(videoMap,idx,valName,&nameLen,nullptr,&type,reinterpret_cast<LPBYTE>(targetPath),&dataBytes);
        if(rc==ERROR_NO_MORE_ITEMS)break;
        if(rc!=ERROR_SUCCESS)continue;
        if(_wcsnicmp(valName,L"\\Device\\Video",13)!=0 || (type!=REG_SZ && type!=REG_EXPAND_SZ))continue;
        targetPath[(std::min)(size_t(dataBytes/sizeof(wchar_t)),size_t(511))]=0;
        static constexpr const wchar_t* kMachinePrefix=L"\\Registry\\Machine\\";
        if(_wcsnicmp(targetPath,kMachinePrefix,18)!=0)continue;
        HKEY adapterKey{};
        if(RegOpenKeyExW(HKEY_LOCAL_MACHINE,targetPath+18,0,KEY_READ,&adapterKey)!=ERROR_SUCCESS)continue;
        wchar_t matchId[256]{};
        if(ReadRegWideText(adapterKey,L"MatchingDeviceId",matchId,256)){
          const bool isNvidia=ContainsWideI(matchId,L"VEN_10DE");
          const bool isAmd=ContainsWideI(matchId,L"VEN_1002");
          const bool isIntel=ContainsWideI(matchId,L"VEN_8086");
          if(isNvidia || isAmd || isIntel){
            inv.enumerated=true;
            if(isAmd)inv.amd=true;
            if(isNvidia){
              inv.nvidia=true;
              auto checkWide=[&](const wchar_t* s){
                if(ContainsWideI(s,L"RTX"))inv.rtx=true;
                if(ContainsWideI(s,L"RTX 30"))inv.rtx30=true;
                if(ContainsWideI(s,L"RTX 40") || ContainsWideI(s,L"RTX 50"))inv.rtx40Plus=true;
              };
              wchar_t desc[256]{};
              if(ReadRegWideText(adapterKey,L"DriverDesc",desc,256))checkWide(desc);
              if(ReadRegWideText(adapterKey,L"HardwareInformation.AdapterString",desc,256))checkWide(desc);
              if(ReadRegWideText(adapterKey,L"HardwareInformation.ChipType",desc,256))checkWide(desc);
            }
          }
        }
        RegCloseKey(adapterKey);
      }
      RegCloseKey(videoMap);
    }
    if(!inv.enumerated){
      DISPLAY_DEVICEA device{};device.cb=sizeof(device);
      for(DWORD i=0;EnumDisplayDevicesA(nullptr,i,&device,0);++i){
        if(strstr(device.DeviceID,"VEN_10DE")){
          inv.nvidia=true;
          if(ContainsAsciiI(device.DeviceString,"RTX"))inv.rtx=true;
          if(ContainsAsciiI(device.DeviceString,"RTX 30"))inv.rtx30=true;
          if(ContainsAsciiI(device.DeviceString,"RTX 40") || ContainsAsciiI(device.DeviceString,"RTX 50"))inv.rtx40Plus=true;
        }
        if(strstr(device.DeviceID,"VEN_1002"))inv.amd=true;
        device=DISPLAY_DEVICEA{};device.cb=sizeof(device);
      }
    }
    SetLastError(savedErr);
    return inv;
  }();
  return cached;
}
bool OnlyAmdGraphics(){
  if(SimulateAmd())return true;
  const auto g=ProbePciDisplayAdapters();
  return g.amd && !g.nvidia;
}
bool IsGtxGraphics(){
  if(SimulateAmd())return false;
  const auto g=ProbePciDisplayAdapters();
  return g.nvidia && !g.rtx;
}
bool IsRtx30Graphics(){
  if(SimulateAmd())return false;
  const auto g=ProbePciDisplayAdapters();
  return g.nvidia && g.rtx30 && !g.rtx40Plus;
}
void LoadConfig(){
  char path[MAX_PATH]; IniPath(path,sizeof(path));
  if(g_iniUsingFallback) Log("Config: game folder is read-only; using %s", path);
  probeRequested=GetPrivateProfileIntA("fgvk","BenchmarkFG",0,path)!=0;
  if(GetFileAttributesA(path)==INVALID_FILE_ATTRIBUTES) WriteDefaults(path);
  else if(int was = MigrateIni(path); was < kIniVersion)
    Log("config: updated fgvk.ini from format %d to %d: TagHUDLess=0 (orbit flickering fix), legacy INI migration applied", was, kIniVersion);
  Config c;
  char provider[32]{};GetPrivateProfileStringA("fgvk","FGProvider","DLSSG",provider,sizeof(provider),path);
  // Native Vulkan AMD FidelityFX frame generation (no Streamline, no DX12 bridge).
  if(_stricmp(provider,"FSRFG")==0 || _stricmp(provider,"FSR3")==0)c.provider=FGProvider::FSR3;
  else if(_stricmp(provider,"ANR")==0 || _stricmp(provider,"ANRFG")==0)c.provider=FGProvider::ANR;
  else if(_stricmp(provider,"XeSS")==0)c.provider=FGProvider::XeSS;
  else if(_stricmp(provider,"DLSSGBridge")==0)c.provider=FGProvider::DLSSGBridge;
  else if(_stricmp(provider,"DLSSG")==0)c.provider=FGProvider::DLSSGBridge;
  else if(_stricmp(provider,"OFF")==0)c.provider=FGProvider::Off;
  else if(_stricmp(provider,"DLSSG")!=0){c.provider=FGProvider::Off;Log("Unknown FGProvider=%s; FG disabled",provider);}
  char fsr[32]{};GetPrivateProfileStringA("fgvk","FSRUpscaler","Latest",fsr,sizeof(fsr),path);
  c.fsrUpscaler=_stricmp(fsr,"Game")==0?FSRUpscaler::Game:_stricmp(fsr,"FSR3")==0?FSRUpscaler::FSR3:FSRUpscaler::Latest;
  Log("FSR upscaler: %s",c.fsrUpscaler==FSRUpscaler::Game?"game FSR 2":c.fsrUpscaler==FSRUpscaler::FSR3?"FSR 3.1":"latest (FSR 4 where supported)");
  char backend[32]{},cameraSource[32]{};
  GetPrivateProfileStringA("fgvk","DLSSGBackend","Native",backend,sizeof(backend),path);
  GetPrivateProfileStringA("fgvk","CameraSource","Neutral",cameraSource,sizeof(cameraSource),path);
  c.nativeDLSSGBackend=_stricmp(backend,"Bridge")!=0;
  if(c.provider==FGProvider::DLSSGBridge && c.nativeDLSSGBackend)c.provider=FGProvider::DLSSG;
  c.experimentalRTX20=GetPrivateProfileIntA("fgvk","EnableExperimentalRTX20",0,path)!=0;
  if(c.experimentalRTX20){
    c.nativeDLSSGBackend=false;
    if(c.provider==FGProvider::DLSSG)c.provider=FGProvider::DLSSGBridge;
    Log("RTX 20 opt-in: DLSS-G uses the D3D12 FG bridge; game renderer remains Vulkan");
  }
  if(IsRtx30Graphics()){
    c.nativeDLSSGBackend=false;
    if(c.provider==FGProvider::DLSSG)c.provider=FGProvider::DLSSGBridge;
    Log("RTX 30 detected: DLSS-G uses the D3D12 FG bridge (dlssg_for_sm86 0.4.0); game renderer remains Vulkan");
  }
  if(!SimulateAmd() && !OnlyAmdGraphics() && !IsGtxGraphics() && GetPrivateProfileIntA("fgvk","AMDAutoSetup",0,path)!=0){
    WritePrivateProfileStringA("fgvk","AMDAutoSetup","0",path);
    Log("Hybrid NVIDIA RTX GPU detected; cleared stale AMDAutoSetup");
  }
  if((c.provider==FGProvider::DLSSG || c.provider==FGProvider::DLSSGBridge) && (OnlyAmdGraphics() || IsGtxGraphics())){
    c.provider=FGProvider::XeSS;c.nativeDLSSGBackend=false;
    const bool gtx=IsGtxGraphics() && !OnlyAmdGraphics();
    const char* setupKey=gtx?"GTXAutoSetup":"AMDAutoSetup";
    // First start on an AMD-only or GTX PC: write the best settings into the INI once, so the menu shows
    // them and the user's later changes are kept: XeSS FG, game upscaler FSR, newest FSR (FSR 3.1 / 4 where supported).
    if(!GetPrivateProfileIntA("fgvk",setupKey,0,path)){
      WritePrivateProfileStringA("fgvk","FGProvider","XeSS",path);
      WritePrivateProfileStringA("fgvk","GameUpscaler","FSR",path);
      SaveExperimentSetting("FSRVersion","Best");
      WritePrivateProfileStringA("fgvk",setupKey,"1",path);
      Log("%s: INI set once to XeSS FG + FSR upscaler (newest FSR where supported)",gtx?"NVIDIA GTX GPU (no RTX/DLSS)":"AMD graphics without an NVIDIA GPU");
    }else Log("%s: DLSS-G requires RTX; XeSS frame generation is used",gtx?"NVIDIA GTX GPU (no RTX/DLSS)":"AMD graphics without an NVIDIA GPU");
  }
  c.cameraSource=ParseCameraSource(cameraSource);
  if(c.cameraSource==CameraSource::Sampled)c.cameraSource=CameraSource::Neutral;
  c.cameraMaxAgeMs=(std::max)(1u,(std::min)(250u,(uint32_t)GetPrivateProfileIntA("fgvk","CameraMaxAgeMs",50,path)));
  c.cameraAudit=GetPrivateProfileIntA("fgvk","CameraAudit",0,path)!=0;
  c.diagnostics=GetPrivateProfileIntA("fgvk","Diagnostics",0,path)!=0;
  c.intervalLogging=GetPrivateProfileIntA("fgvk","IntervalLogging",0,path)!=0;
  c.outputFPSCap=0; // Output FPS limit removed from UI; only Rendered FPS limit (FPSCap) controls pacing.
  c.reflexSleep=false;c.reflexMode=1;
  c.enabled = GetPrivateProfileIntA("fgvk","Enabled",0,path)!=0;
  c.debugLogging = GetPrivateProfileIntA("fgvk","DebugLogging",0,path)!=0; // This public build defaults detailed diagnostics off.
  c.simulateUnsupportedAMD = GetPrivateProfileIntA("fgvk","SimulateUnsupportedAMD",0,path)!=0;
  if(c.provider==FGProvider::Off)c.enabled=false;
  char appid[32]{};
  GetPrivateProfileStringA("fgvk","ApplicationId","0",appid,sizeof(appid),path);
  c.applicationId = (uint32_t)strtoul(appid,nullptr,0);
  c.dlssgFrames = (uint32_t)GetPrivateProfileIntA("fgvk","DLSSGFrames",(int)c.dlssgFrames,path);
  if(c.dlssgFrames<1)c.dlssgFrames=1;const uint32_t configuredMax=c.provider==FGProvider::XeSS?32u:5u;if(c.dlssgFrames>configuredMax)c.dlssgFrames=configuredMax;
  if(c.provider==FGProvider::FSR3)c.dlssgFrames=1;
  c.reflexMode  = GetPrivateProfileIntA("fgvk","ReflexMode",c.reflexMode,path);
  if(c.reflexMode<0||c.reflexMode>2) c.reflexMode=1;
  c.reflexSleep = GetPrivateProfileIntA("fgvk","ReflexSleep",c.reflexSleep?1:0,path)!=0;
  c.tagHudless  = GetPrivateProfileIntA("fgvk","TagHUDLess",c.tagHudless?1:0,path)!=0;
  c.xessTensorCores=GetPrivateProfileIntA("fgvk","XeSSTensorCores",0,path)!=0;
  c.nativeHudProtection=GetPrivateProfileIntA("fgvk","NativeHUDProtection",1,path)!=0;
  c.tagUI       = GetPrivateProfileIntA("fgvk","TagUI",c.tagUI?1:0,path)!=0;
  c.antiTearing=ReadStabilityOption("AntiTearing",false);
  c.vrrMode=ReadStabilityOption("VRRMode",false);
  c.antiGhostHistory=ReadStabilityOption("AntiGhostHistory",true);
  { char v[32]{};GetPrivateProfileStringA("fgvk","DepthSeparation","",v,sizeof(v),path);if(v[0]){float f=(float)atof(v);if(f>=1.f&&f<=200.f)c.depthSeparation=f;} }
  Log("FG camera source: %s",CameraSourceName(c.cameraSource));
  Log("Image stability: AntiTearing=%d (FIFO), VRRMode=%d, AntiGhostHistory=%d (input-history recovery)",(int)c.antiTearing,(int)c.vrrMode,(int)c.antiGhostHistory);
  c.presentPacing = GetPrivateProfileIntA("fgvk","PresentPacing",c.presentPacing?1:0,path)!=0;
  c.fpsCap = (uint32_t)GetPrivateProfileIntA("fgvk","FPSCap",0,path); if(c.fpsCap>480) c.fpsCap=480;
  c.dynamicFG = GetPrivateProfileIntA("fgvk","DynamicFG",0,path)!=0;
  c.dynamicTargetFPS = (uint32_t)GetPrivateProfileIntA("fgvk","DynamicTargetFPS",0,path);
  if(c.dynamicTargetFPS>0 && c.dynamicTargetFPS<30)c.dynamicTargetFPS=30;if(c.dynamicTargetFPS>480)c.dynamicTargetFPS=480;
  if(c.provider==FGProvider::FSR3)c.dynamicFG=false;
  c.mvecScaleNormalized = GetPrivateProfileIntA("fgvk","MvecScaleNormalized",c.mvecScaleNormalized?1:0,path)!=0;
  c.developerMenuTest = GetPrivateProfileIntA("fgvk","DeveloperMenuTest",0,path)!=0;
  c.onAfterEvalFrames  = (uint32_t)GetPrivateProfileIntA("fgvk","OnAfterEvalFrames",(int)c.onAfterEvalFrames,path);
  c.noDLSSGraceMs=(uint32_t)GetPrivateProfileIntA("fgvk","NoDLSSGraceMs",250,path);if(c.noDLSSGraceMs>500)c.noDLSSGraceMs=500;
  if(c.onAfterEvalFrames<1) c.onAfterEvalFrames=1;
  char kb[32];
  auto key=[&](const char* k, int def){ GetPrivateProfileStringA("fgvk",k,"",kb,sizeof(kb),path); if(!kb[0]) return def; return (int)strtol(kb,nullptr,0); };
  c.keyToggleFG = key("KeyToggleFG", c.keyToggleFG);
  c.menuKey = key("MenuKey", c.menuKey); if(c.menuKey<=0 || c.menuKey>255) c.menuKey=0x2D;
  c.keyCycleFrames = key("KeyCycleFrames", c.keyCycleFrames);
  c.keyToggleDLSS5 = key("KeyToggleDLSS5", c.keyToggleDLSS5);
  g_cfg=c;g_rt.activeProvider=c.provider;g_rt.outputFPSCap=c.outputFPSCap;g_rt.vrrMode=c.vrrMode;
  if(c.provider==FGProvider::DLSSG)g_rt.appliedPreset=ReadDLSSGPreset();
  g_rt.presentPacing=c.presentPacing; g_rt.fpsCap=c.fpsCap; g_rt.dynamicFG=c.dynamicFG; g_rt.dynamicTargetFPS=c.dynamicTargetFPS; g_rt.menuKey=c.menuKey;g_rt.depthSeparation=c.depthSeparation;
  g_rt.frames = c.dlssgFrames; g_rt.fgUserOff = GetPrivateProfileIntA("fgvk","UserFGOff",0,path)!=0;
  UpdateMenuRuntime(g_rt.fgUserOff,g_rt.frames);
  Log("config %s: DLSSGFrames=%u (x%u) ReflexMode=%d ReflexSleep=%d TagHUDLess=%d TagUI=%d PresentPacing=%d FPSCap=%u MvecScaleNormalized=%d OnAfterEvalFrames=%u keys: toggleFG=0x%x cycle=0x%x toggleDLSS5=0x%x",
      path, c.dlssgFrames, c.dlssgFrames+1, c.reflexMode, (int)c.reflexSleep, (int)c.tagHudless, (int)c.tagUI, (int)c.presentPacing, c.fpsCap, (int)c.mvecScaleNormalized, c.onAfterEvalFrames,
      c.keyToggleFG, c.keyCycleFrames, c.keyToggleDLSS5);
}
}
