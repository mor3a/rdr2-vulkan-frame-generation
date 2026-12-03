#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
namespace fgvk {
enum class UpscaleScaleMode : int {
  GameDefault = 0,
  NativeAA = 1,          // DLAA / FSRAA (100%)
  UltraQuality = 2,      // ~77% (1 / 1.3)
  Quality = 3,           // ~67% (1 / 1.5)
  Balanced = 4,          // 58%
  Performance = 5,       // 50% (1 / 2.0)
  UltraPerformance = 6   // ~33% (1 / 3.0)
};

inline UpscaleScaleMode ClampUpscaleScaleMode(int v){
  return (v>=0 && v<=6)?static_cast<UpscaleScaleMode>(v):UpscaleScaleMode::GameDefault;
}

inline double UpscaleRenderFraction(UpscaleScaleMode m){
  switch(m){
    case UpscaleScaleMode::NativeAA:return 1.0;
    case UpscaleScaleMode::UltraQuality:return 1.0/1.3;
    case UpscaleScaleMode::Quality:return 2.0/3.0;
    case UpscaleScaleMode::Balanced:return 0.58;
    case UpscaleScaleMode::Performance:return 0.5;
    case UpscaleScaleMode::UltraPerformance:return 1.0/3.0;
    default:return 0.0;
  }
}

inline float UpscaleFsrRatio(UpscaleScaleMode m){
  switch(m){
    case UpscaleScaleMode::NativeAA:return 1.0f;
    case UpscaleScaleMode::UltraQuality:return 1.3f;
    case UpscaleScaleMode::Quality:return 1.5f;
    case UpscaleScaleMode::Balanced:return 1.7f;
    case UpscaleScaleMode::Performance:return 2.0f;
    case UpscaleScaleMode::UltraPerformance:return 3.0f;
    default:return 1.5f;
  }
}

inline int UpscaleNgxPerfQuality(UpscaleScaleMode m){
  switch(m){
    case UpscaleScaleMode::NativeAA:return 5;          // NVSDK_NGX_PerfQuality_Value_DLAA
    case UpscaleScaleMode::UltraQuality:return 2;      // NVSDK_NGX_PerfQuality_Value_MaxQuality (UltraQuality returns 0x0 on NV drivers)
    case UpscaleScaleMode::Quality:return 2;
    case UpscaleScaleMode::Balanced:return 1;
    case UpscaleScaleMode::Performance:return 0;
    case UpscaleScaleMode::UltraPerformance:return 3;
    default:return 2;
  }
}

inline void ComputeScaledDimensions(uint32_t displayW,uint32_t displayH,UpscaleScaleMode m,uint32_t& outW,uint32_t& outH){
  if(!displayW || !displayH){outW=displayW;outH=displayH;return;}
  if(m==UpscaleScaleMode::NativeAA || m==UpscaleScaleMode::GameDefault){outW=displayW;outH=displayH;return;}
  const double frac=UpscaleRenderFraction(m);
  auto alignDim=[&](uint32_t disp)->uint32_t {
    uint32_t v=static_cast<uint32_t>(std::lround(double(disp)*frac));
    if(v>2u)v&=~1u;
    return (std::clamp)(v,(std::min)(32u,disp),disp);
  };
  outW=alignDim(displayW);
  outH=alignDim(displayH);
}
}
