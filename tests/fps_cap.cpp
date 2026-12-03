#include "experiment_policy.h"
#include <cassert>
#include <cstdio>
int main(){
  using fgvk::EffectiveDynamicTargetFps;
  using fgvk::FrameBudgetUs;
  using fgvk::VrrSafeOutputCapHz;
  // Rendered FPSCap=70 at 2x outputs=2: rendered frame budget stays 1/70 s (~14286 us), NOT halved to 35 FPS.
  assert(FrameBudgetUs(70,0,2)==14286);
  assert(FrameBudgetUs(70,0,3)==14286);
  // Streamline D3D12 ReflexOptions::frameLimitUs caps output frames, so rendered 70 at 2x/3x scales by outputs.
  assert(FrameBudgetUs(70u*2u,0,1)==7143);
  assert(FrameBudgetUs(70u*3u,0,1)==4762);
  assert(FrameBudgetUs(0,0,2)==0);

  // VRR safe ceiling below refresh rate (FreeSync / Adaptive-Sync / HDMI VRR)
  assert(VrrSafeOutputCapHz(0)==0);
  assert(VrrSafeOutputCapHz(60)==58);
  assert(VrrSafeOutputCapHz(75)==73);
  assert(VrrSafeOutputCapHz(100)==97);
  assert(VrrSafeOutputCapHz(120)==116);
  assert(VrrSafeOutputCapHz(144)==138);
  assert(VrrSafeOutputCapHz(165)==157);
  assert(VrrSafeOutputCapHz(240)==224);

  // Dynamic FG target clamping under VRR
  assert(EffectiveDynamicTargetFps(0,144,false)==0);
  assert(EffectiveDynamicTargetFps(144,144,false)==144);
  assert(EffectiveDynamicTargetFps(0,144,true)==138);
  assert(EffectiveDynamicTargetFps(120,144,true)==120);
  assert(EffectiveDynamicTargetFps(160,144,true)==138);

  // VRR output cap combined with rendered FPS cap
  assert(FrameBudgetUs(0,138,2)==14493);
  assert(FrameBudgetUs(50,138,2)==20000);
  std::puts("FPS cap rendered-rate, VRR ceiling & bridge output-scaling checks: PASS");
  return 0;
}
