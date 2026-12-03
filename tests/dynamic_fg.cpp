#include "../vendor/xemfg-reference/xemfg_dynamic.h"
#include "../src/experiment_policy.h"
#include <cassert>

int main() {
  using namespace fgvk;
  using namespace xemfg_standalone;

  // MFG-Unlocker v1.7.1 DynamicTargetFps behavior: target -> min(target, limit) -> refresh rate fallback
  DynamicSettings cfg{};
  cfg.enabled = true;
  cfg.maxFrames = 6;
  cfg.targetFps = 144;
  assert(DynamicTargetFps(cfg, 60.0) == 144.0);
  cfg.limitFps = 120;
  assert(DynamicTargetFps(cfg, 60.0) == 120.0);
  cfg.targetFps = 0;
  cfg.limitFps = 0;
  assert(DynamicTargetFps(cfg, 165.0) == 157.0); // 165 - 165^2/3600 = 157.43 -> floor 157

  // Rendered FPS cap independence from output FG multiplier
  assert(FrameBudgetUs(0, 0, 4) == 0);
  assert(FrameBudgetUs(0, 120, 4) > FrameBudgetUs(0, 120, 1));

  // XeMFG DynamicFrames scales up when presented rate stays below target for >0.3s
  DynamicFrames ctrl{};
  DynamicSettings ds{};
  ds.enabled = true;
  ds.maxFrames = 6;
  ds.targetFps = 120;
  ds.rounding = 1;
  ds.allow1x = true;

  uint32_t out = 2; // 2X presented at 30 base FPS -> 60 presented << 120 target
  for (int i = 0; i < 60; ++i) {
    DynamicFrames::Frame f{};
    f.nowMs = 1000.0 + i * 33.333;
    f.frameMs = 33.333;
    f.refreshFps = 144.0;
    f.focus = 1;
    f.frames = out;
    out = ctrl.Update(f, ds);
  }
  assert(out >= 3 && out <= 6);

  // Alt-tab / background focus preserves current multiplier instead of falsely climbing
  DynamicFrames::Frame bg{};
  bg.nowMs = 4000.0;
  bg.frameMs = 100.0;
  bg.refreshFps = 144.0;
  bg.focus = 0;
  bg.frames = out;
  assert(ctrl.Update(bg, ds) == out);

  // Disabling Dynamic MFG resets controller cleanly
  ds.enabled = false;
  DynamicFrames::Frame offFrame{};
  offFrame.nowMs = 5000.0;
  offFrame.frameMs = 16.667;
  offFrame.frames = out;
  assert(ctrl.Update(offFrame, ds) == 6);
  assert(!ctrl.Active());
  return 0;
}
