#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
namespace fgvk {
enum class CameraSource {Neutral,Sampled,Derived};
inline CameraSource ParseCameraSource(const char* value){return !_stricmp(value,"Sampled")?CameraSource::Sampled:!_stricmp(value,"Derived")?CameraSource::Derived:CameraSource::Neutral;}
inline const char* CameraSourceName(CameraSource source){return source==CameraSource::Sampled?"Sampled":source==CameraSource::Derived?"Derived":"Neutral";}
// Application-frame budgets, not physical display frame guarantees.
inline uint32_t FrameBudgetUs(uint32_t baseCap,uint32_t outputCap,uint32_t outputs){
 const uint64_t base=baseCap?(1000000ull+baseCap-1)/baseCap:0;
 const uint64_t target=outputCap?(1000000ull*(std::max)(1u,outputs)+outputCap-1)/outputCap:0;
 return uint32_t((std::min)(uint64_t(UINT32_MAX),(std::max)(base,target)));
}
// Safe VRR ceiling below max refresh rate (Hz - Hz^2/3600, min 2 Hz headroom for >=48 Hz)
// so frame-time jitter stays inside the VRR window on FreeSync / HDMI VRR / Adaptive-Sync displays.
inline uint32_t VrrSafeOutputCapHz(uint32_t refreshHz){
 if(refreshHz<30u)return 0u;
 if(refreshHz<48u)return refreshHz>2u?refreshHz-2u:refreshHz;
 const uint32_t margin=(std::max)(2u,(refreshHz*refreshHz+1800u)/3600u);
 return refreshHz>margin+24u?(refreshHz-margin):(refreshHz-2u);
}
inline uint32_t EffectiveDynamicTargetFps(uint32_t requestedTarget,uint32_t refreshHz,bool vrrMode){
 if(!vrrMode)return requestedTarget;
 const uint32_t vrrCap=VrrSafeOutputCapHz(refreshHz);
 if(!vrrCap)return requestedTarget;
 return requestedTarget?(std::min)(requestedTarget,vrrCap):vrrCap;
}
inline bool CameraTimeEligible(uint64_t pose,uint64_t target,uint64_t previous,uint32_t maxAgeMs){
 return pose && pose<=target && pose>=previous && target-pose<=uint64_t(maxAgeMs)*1000;
}
}
