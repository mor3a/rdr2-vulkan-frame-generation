#include "upscale_scale.h"
#include <cassert>
#include <cstdio>
int main(){
  using namespace fgvk;
  uint32_t w=0,h=0;
  // 1080p: Native AA = 1920x1080, Ultra Quality ~= 1476x830, Quality = 1280x720, Balanced ~= 1114x626, Perf = 960x540, UltraPerf = 640x360
  ComputeScaledDimensions(1920,1080,UpscaleScaleMode::NativeAA,w,h);assert(w==1920 && h==1080);
  ComputeScaledDimensions(1920,1080,UpscaleScaleMode::UltraQuality,w,h);assert(w==1476 && h==830);
  ComputeScaledDimensions(1920,1080,UpscaleScaleMode::Quality,w,h);assert(w==1280 && h==720);
  ComputeScaledDimensions(1920,1080,UpscaleScaleMode::Balanced,w,h);assert(w==1114 && h==626);
  ComputeScaledDimensions(1920,1080,UpscaleScaleMode::Performance,w,h);assert(w==960 && h==540);
  ComputeScaledDimensions(1920,1080,UpscaleScaleMode::UltraPerformance,w,h);assert(w==640 && h==360);
  // 1440p & 4K Native AA (DLAA / FSRAA)
  ComputeScaledDimensions(2560,1440,UpscaleScaleMode::NativeAA,w,h);assert(w==2560 && h==1440);
  ComputeScaledDimensions(3840,2160,UpscaleScaleMode::NativeAA,w,h);assert(w==3840 && h==2160);
  ComputeScaledDimensions(3840,2160,UpscaleScaleMode::Quality,w,h);assert(w==2560 && h==1440);
  assert(UpscaleFsrRatio(UpscaleScaleMode::NativeAA)==1.0f);
  assert(UpscaleFsrRatio(UpscaleScaleMode::UltraQuality)==1.3f);
  assert(UpscaleFsrRatio(UpscaleScaleMode::Quality)==1.5f);
  assert(UpscaleFsrRatio(UpscaleScaleMode::Performance)==2.0f);
  assert(UpscaleFsrRatio(UpscaleScaleMode::UltraPerformance)==3.0f);
  assert(UpscaleNgxPerfQuality(UpscaleScaleMode::NativeAA)==5);
  assert(UpscaleNgxPerfQuality(UpscaleScaleMode::Quality)==2);
  assert(UpscaleNgxPerfQuality(UpscaleScaleMode::Balanced)==1);
  assert(UpscaleNgxPerfQuality(UpscaleScaleMode::Performance)==0);
  assert(UpscaleNgxPerfQuality(UpscaleScaleMode::UltraPerformance)==3);
  assert(ClampUpscaleScaleMode(-5)==UpscaleScaleMode::GameDefault);
  assert(ClampUpscaleScaleMode(99)==UpscaleScaleMode::GameDefault);
  std::puts("Upscale resolution scale modes (DLAA / FSRAA / Quality..UltraPerformance): PASS");
  return 0;
}
