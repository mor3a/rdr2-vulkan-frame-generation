#pragma once
#include <cstdint>
#include <atomic>
#include "experiment_policy.h"
#include "dlss_nr_config.h"
namespace fgvk {
bool ReadStabilityOption(const char* key,bool fallback);
void SaveStabilityOption(const char* key,bool enabled);
void SaveDepthSeparation(float value);
int ReadDLSSGPreset();
void SaveDLSSGPreset(int value);
bool ReadFullscreenMenuDetection();
bool PauseOnFocusLoss();
void SetPauseOnFocusLoss(bool enabled);
bool FrameProbeEnabled();
bool ReadCameraScan();
bool ReadDisableReShadeLayer();
bool OptiScalerPresent();
float MvecTestScale();
void SetMvecTestScale(float scale);
int CameraMatrixMode();
void SetCameraMatrixMode(int mode);
int ReadDLSSPreset();
void SaveDLSSPreset(int value);
int ReadResolutionScale();
void SaveResolutionScale(int mode);
int LiveResolutionScale();
DlssNrSettings ReadDlssNrSettings();
void SaveDlssNrSettings(const DlssNrSettings& s);
void SetLiveDlssNrSettings(const DlssNrSettings& s);
DlssNrSettings LiveDlssNrSettings(uint64_t* activation = nullptr);
void SaveExperimentSetting(const char* key,const char* value); // nullptr value removes the key
void ReadExperimentSetting(const char* key,char* out,size_t n);
void SaveOutputFPSCap(uint32_t cap);
enum class FGProvider { Off, DLSSG, FSR3, XeSS, DLSSGBridge, ANR };
inline bool IsDX12Bridge(FGProvider provider){return provider==FGProvider::XeSS || provider==FGProvider::DLSSGBridge;}
// Native Vulkan AMD FidelityFX frame generation: the game's own device and swapchain, no Streamline.
inline bool IsNativeFsr(FGProvider provider){return provider==FGProvider::FSR3;}
inline bool IsNativeAnr(FGProvider provider){return provider==FGProvider::ANR;}
// Providers that keep the game on the real Vulkan loader (no Streamline interposer).
inline bool UsesNativeLoader(FGProvider provider){return IsDX12Bridge(provider) || IsNativeFsr(provider) || IsNativeAnr(provider);}
// What runs when the game's FSR 2 upscaler is selected in its graphics menu.
// Game = the game's own FSR 2.1; Latest = newest AMD FidelityFX SDK upscaler the GPU accepts
// (FSR 4 on supported Radeon GPUs, FSR 3.1 elsewhere); FSR3 = newest FSR 3.1 only.
enum class FSRUpscaler { Game, Latest, FSR3 };
// The game's own upscaler choice. RDR2 hides FSR 2 on Vulkan; the mod can switch it on in
// system.xml before the game reads it. Auto = FSR 2 when the PC has only AMD graphics.
enum class GameUpscaler { Auto, DLSS, FSR };
bool OnlyAmdGraphics();
bool IsGtxGraphics();
bool IsRtx30Graphics();
bool SimulateAmd();   // hidden INI SimulateAMD=1: AMD-only paths on an NVIDIA PC (developer test)
GameUpscaler ReadGameUpscaler();
void SaveGameUpscaler(GameUpscaler value);   // also applies live
GameUpscaler LiveGameUpscaler();             // current choice, cheap per frame
// fgvk.ini next to fgvk.dll (written with defaults on first run). Read once at DLL attach.
struct Config {
  CameraSource cameraSource=CameraSource::Neutral;
  uint32_t cameraMaxAgeMs=50;
  bool cameraAudit=false;
  bool diagnostics=false;
  bool intervalLogging=false;
  uint32_t outputFPSCap=0;
  bool enabled = false; // explicit opt-in: experimental RDR2 port
  bool debugLogging = false;
  bool simulateUnsupportedAMD = false; // Hidden opt-in test; never written to public INI.
  FGProvider provider=FGProvider::DLSSG;
  FSRUpscaler fsrUpscaler=FSRUpscaler::Latest;
  bool nativeDLSSGBackend=true;
  bool experimentalRTX20=false;
  uint32_t applicationId = 0; // do not inherit another game's NGX identity

  uint32_t dlssgFrames = 1;      // generated frames per real frame: 1 = x2, 2 = x3, 3 = x4
  int      reflexMode  = 1;      // Native DLSS-G keeps Reflex active; 2 enables boost
  bool     reflexSleep = false;  // Native default; bridges own their SDK sleep independently
  bool     tagHudless  = false;  // SR output precedes the final backbuffer's color processing
  bool     tagUI       = false;  // tag a transparent UI color+alpha layer
  bool xessTensorCores=false;
  bool nativeHudProtection=true; // final-color snapshot before HUD; Native DLSS-G only
  bool antiTearing = false;
  bool vrrMode = false;
  bool antiGhostHistory = true;
  float depthSeparation = 10.f;  // sl::Constants minRelativeLinearDepthObjectSeparation; lower = stricter object separation at depth edges (anti-halo). 40 = Streamline default. INI: DepthSeparation
  bool     presentPacing = true; // wait for GPU frame work before PresentStart on Native DLSS-G
  uint32_t fpsCap = 0;           // rendered base-frame rate limit, 0 = unlimited
  bool dynamicFG = false;        // auto-adjust generated frame multiplier toward target FPS
  uint32_t dynamicTargetFPS = 0; // 0 = auto display refresh rate
  bool     mvecScaleNormalized = true;  // send Streamline mvScale / mvec extent (it multiplies back by the extent); 0 = raw NGX values
  bool     developerMenuTest = false;   // hidden: only read when written manually as DeveloperMenuTest=1 in the INI; shows menu UI test controls
  uint32_t onAfterEvalFrames  = 60;   // DLSS-SR frames before DLSS-G turns on
  uint32_t noDLSSGraceMs = 250; // tolerate slow 20-30 FPS frames & cross-thread gaps before suspending
  // Hotkeys (Windows virtual-key codes, 0 = disabled). Defaults follow PureDark's INI: numpad * toggles
  // FG, End cycles x2/x3/x4.
  int keyToggleFG   = 0x6A;   // VK_MULTIPLY
  int menuKey = 0x2D;         // VK_INSERT, menu open/close key
  int keyCycleFrames= 0x23;   // VK_END
  int keyToggleDLSS5= 0x6D;   // VK_SUBTRACT (Numpad -)
};
const Config& Cfg();
void LoadConfig();
// Runtime overrides (hotkeys). Read on the present thread; changes take effect next present.
struct Runtime {
  std::atomic<uint32_t> outputFPSCap{0};
  std::atomic<FGProvider> activeProvider{FGProvider::DLSSG};
  std::atomic<int> appliedPreset{-1};
  std::atomic<bool> fgUserOff{false};   // shared with the DLSS input recording thread
  std::atomic<bool> dlssNrTempBypass{false};
  uint32_t frames = 1;          // current generated-frames setting
  std::atomic<uint32_t> maxFrames{1}; // actual selected provider capability
  std::atomic<uint32_t> fpsCap{0};
  std::atomic<bool> dynamicFG{false};
  std::atomic<uint32_t> dynamicTargetFPS{0};
  std::atomic<bool> vrrMode{false};
  std::atomic<bool> dynamicMfgSupported{false};
  std::atomic<uint32_t> dynamicActiveFrames{1};
  std::atomic<int> menuKey{0x2D};
  std::atomic<float> depthSeparation{10.f};
  bool presentPacing = false;
};
Runtime& Rt();
inline FGProvider ActiveProvider(){return Rt().activeProvider.load(std::memory_order_acquire);}
// Poll hotkeys (call once per present on the present thread). Returns true if anything changed.
bool PollHotkeys();
void SaveNextProvider(FGProvider provider);
void SaveDLSSGBackend(bool native);
void SaveDLSSGFrames(uint32_t frames);
bool LoadFPSCounter();
uint32_t LoadFPSCap();
void SaveMenuKey(int vk);
float LoadMenuScale();
void SaveMenuScale(float scale);
float LoadFPSScale();
void SaveFPSScale(float scale);
void SaveFPSCap(uint32_t cap);
void SaveDynamicFG(bool enabled);
void SaveDynamicTargetFPS(uint32_t cap);
uint32_t EffectiveRefreshRateHz();
void SaveVRRMode(bool enabled);
uint32_t EffectiveVrrOutputCapHz();
void SaveFPSCounter(bool enabled);
bool PerformanceProbeRequested();
void EndPerformanceProbe();
}

