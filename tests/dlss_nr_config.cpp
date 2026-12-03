#include "dlss_nr_config.h"
#include "dlss_nr_finished_tracker.h"
#include "dlss_nr_performance.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

int main() {
  using namespace fgvk;
  DlssNrSettings s{};
  assert(!s.enabled);
  assert(!s.directFinish);
  assert(!s.beforeAfterMode);
  assert(s.preset == 0 && s.style == 0 && s.placement == 1 && s.scaleMode == 0);
  assert(std::fabs(s.workingScale - 0.75f) < 1e-5f);
  assert(std::fabs(DlssNrEffectiveScale(s) - 0.75f) < 1e-5f);

  // Clamp bounds & NaN/Inf safety
  DlssNrSettings dirty{};
  dirty.enabled = true;
  dirty.directFinish = true;
  dirty.beforeAfterMode = true;
  dirty.preset = 99;
  dirty.style = -4;
  dirty.placement = 42;
  dirty.scaleMode = -3;
  dirty.workingScale = std::numeric_limits<float>::quiet_NaN();
  dirty.intensity = 9.0f;
  dirty.localStructure = -3.0f;
  dirty.localTone = std::numeric_limits<float>::infinity();
  dirty.skinStructure = -5.0f;
  dirty.transferStrength = 4.0f;
  dirty.colourStrength = -1.0f;
  dirty.exposureBias = 0.01f;

  DlssNrSettings clean = ClampDlssNrSettings(dirty);
  assert(clean.enabled);
  assert(clean.directFinish);
  assert(clean.beforeAfterMode);
  assert(clean.preset == 0);
  assert(clean.style == 0);
  assert(clean.placement == 1);
  assert(clean.scaleMode == 0);
  assert(std::fabs(clean.workingScale - 0.75f) < 1e-5f);
  assert(std::fabs(clean.intensity - 2.00f) < 1e-5f);
  assert(std::fabs(clean.localStructure - 0.00f) < 1e-5f);
  assert(std::fabs(clean.localTone - 0.50f) < 1e-5f);
  assert(std::fabs(clean.skinStructure - (-1.00f)) < 1e-5f);
  assert(std::fabs(clean.transferStrength - 1.00f) < 1e-5f);
  assert(std::fabs(clean.colourStrength - 0.00f) < 1e-5f);
  assert(std::fabs(clean.exposureBias - 0.25f) < 1e-5f);

  // Scale presets (Custom / Native / Ultra Quality / Quality / Balanced / Performance)
  DlssNrSettings sm{};
  sm.workingScale = 0.82f;
  sm.scaleMode = 0; assert(std::fabs(DlssNrEffectiveScale(sm) - 0.82f) < 1e-5f);
  sm.scaleMode = 1; assert(std::fabs(DlssNrEffectiveScale(sm) - 1.00f) < 1e-5f);
  sm.scaleMode = 2; assert(std::fabs(DlssNrEffectiveScale(sm) - 0.77f) < 1e-5f);
  sm.scaleMode = 3; assert(std::fabs(DlssNrEffectiveScale(sm) - 0.67f) < 1e-5f);
  sm.scaleMode = 4; assert(std::fabs(DlssNrEffectiveScale(sm) - 0.58f) < 1e-5f);
  sm.scaleMode = 5; assert(std::fabs(DlssNrEffectiveScale(sm) - 0.50f) < 1e-5f);

  // Feature rebuild signature sensitivity
  DlssNrSettings a{}, b{};
  assert(!DlssNrFeatureSignatureChanged(a, b));
  b.intensity = 1.8f; b.localStructure = 2.0f; b.transferStrength = 0.5f;
  assert(!DlssNrFeatureSignatureChanged(a, b)); // live-only sliders must not rebuild feature
  b.workingScale = 0.751f;
  assert(!DlssNrFeatureSignatureChanged(a, b));
  b.workingScale = 0.80f;
  assert(DlssNrFeatureSignatureChanged(a, b));
  b = a; b.preset = 1;
  assert(DlssNrFeatureSignatureChanged(a, b));
  b = a; b.style = 2;
  assert(!DlssNrFeatureSignatureChanged(a, b));
  assert(DlssNrEvalParamsChanged(a, b));
  b = a; b.placement = 0;
  assert(DlssNrFeatureSignatureChanged(a, b));
  b = a; b.scaleMode = 3;
  assert(DlssNrFeatureSignatureChanged(a, b));
  b = a; b.directFinish = true;
  assert(!DlssNrFeatureSignatureChanged(a, b));
  assert(!DlssNrEvalParamsChanged(a, b));
  b = a; b.beforeAfterMode = true;
  assert(!DlssNrFeatureSignatureChanged(a, b));
  assert(!DlssNrEvalParamsChanged(a, b));
  // Adjusting workingScale while scaleMode != Custom must not trigger signature change
  a.scaleMode = 3; b = a; b.workingScale = 0.90f;
  assert(!DlssNrFeatureSignatureChanged(a, b));

  // Even-aligned network resolution calculation
  uint32_t nw = 0, nh = 0;
  DlssNrNetworkDimensions(1920, 1080, 1.0f, nw, nh);
  assert(nw == 1920 && nh == 1080);
  DlssNrNetworkDimensions(1920, 1080, 0.75f, nw, nh);
  assert(nw == 1440 && nh == 810);
  DlssNrNetworkDimensions(2560, 1440, 0.50f, nw, nh);
  assert(nw == 1280 && nh == 720);
  DlssNrNetworkDimensions(1920, 1080, 0.67f, nw, nh);
  assert((nw % 2u) == 0u && (nh % 2u) == 0u && nw <= 1920 && nh <= 1080);

  // VRAM-aware Auto preset resolution (Preset B on <= 9000 MB GPUs)
  assert(DlssNrResolvePreset(0, 8192) == 2);
  assert(DlssNrResolvePreset(0, 9000) == 2);
  assert(DlssNrResolvePreset(0, 12288) == 0);
  assert(DlssNrResolvePreset(0, 0) == 0);
  assert(DlssNrResolvePreset(1, 8192) == 1);
  assert(DlssNrResolvePreset(2, 24576) == 2);

  // Multipass & maskBlendMode clamping + live-only behavior
  DlssNrSettings mp{};
  assert(mp.passes == 1 && mp.maskBlendMode == 0);
  mp.passes = 0; mp.maskBlendMode = -1;
  DlssNrSettings mpLow = ClampDlssNrSettings(mp);
  assert(mpLow.passes == 1 && mpLow.maskBlendMode == 0);
  mp.passes = 9; mp.maskBlendMode = 5;
  DlssNrSettings mpHigh = ClampDlssNrSettings(mp);
  assert(mpHigh.passes == 3 && mpHigh.maskBlendMode == 2);
  DlssNrSettings baseMp{};
  assert(!DlssNrFeatureSignatureChanged(baseMp, mpHigh));

  // Intensity > 1.0 bounded perceptual overdrive calculation
  assert(std::fabs(DlssNrPerceptualOverdrive(0.5f) - 1.0f) < 1e-5f);
  assert(std::fabs(DlssNrPerceptualOverdrive(1.0f) - 1.0f) < 1e-5f);
  assert(std::fabs(DlssNrPerceptualOverdrive(1.5f) - 1.375f) < 1e-5f);
  assert(std::fabs(DlssNrPerceptualOverdrive(2.0f) - 1.75f) < 1e-5f);

  // WhitePointMode, MaxRatio clamping & EvalParamsChanged
  DlssNrSettings wp{};
  assert(wp.whitePointMode == 0 && std::fabs(wp.maxRatio - 4.0f) < 1e-5f);
  wp.whitePointMode = 5;
  wp.maxRatio = 99.0f;
  DlssNrSettings wpClamped = ClampDlssNrSettings(wp);
  assert(wpClamped.whitePointMode == 0 && std::fabs(wpClamped.maxRatio - 8.0f) < 1e-5f);
  wp.whitePointMode = 1;
  wp.maxRatio = 0.2f;
  wpClamped = ClampDlssNrSettings(wp);
  assert(wpClamped.whitePointMode == 1 && std::fabs(wpClamped.maxRatio - 1.0f) < 1e-5f);

  DlssNrSettings e0{}, e1{};
  assert(!DlssNrEvalParamsChanged(e0, e1));
  e1.intensity = 1.2f;
  assert(DlssNrEvalParamsChanged(e0, e1));
  e1 = e0; e1.whitePointMode = 1;
  assert(DlssNrEvalParamsChanged(e0, e1));
  e1 = e0; e1.maxRatio = 2.5f;
  assert(!DlssNrEvalParamsChanged(e0, e1)); // compose-only clamp does not need NR history reset

  // Look / color grading clamping + live-only behavior
  DlssNrSettings lk{};
  assert(std::fabs(lk.lookBrightness - 1.0f) < 1e-5f);
  assert(std::fabs(lk.lookContrast - 1.0f) < 1e-5f);
  assert(std::fabs(lk.lookSaturation - 1.0f) < 1e-5f);
  lk.lookBrightness = 5.0f; lk.lookContrast = 0.1f; lk.lookSaturation = 9.0f;
  DlssNrSettings lkClamped = ClampDlssNrSettings(lk);
  assert(std::fabs(lkClamped.lookBrightness - 1.5f) < 1e-5f);
  assert(std::fabs(lkClamped.lookContrast - 0.5f) < 1e-5f);
  assert(std::fabs(lkClamped.lookSaturation - 2.0f) < 1e-5f);
  assert(!DlssNrFeatureSignatureChanged(e0, lkClamped));
  assert(!DlssNrEvalParamsChanged(e0, lkClamped));

  // Motion-vector scaling into DLSS-NR network space
  assert(std::fabs(DlssNrScaleMotionVector(1.0f, 1920, 1476) - (1920.0f / 1476.0f)) < 1e-5f);
  assert(std::fabs(DlssNrScaleMotionVector(-1.0f, 1476, 1476) - (-1.0f)) < 1e-5f);
  assert(std::fabs(DlssNrScaleMotionVector(1.0f, 1440, 1920) - 0.75f) < 1e-5f);
  assert(std::fabs(DlssNrScaleMotionVector(2.0f, 0, 1476) - 2.0f) < 1e-5f);
  assert(std::fabs(DlssNrScaleMotionVector(std::numeric_limits<float>::quiet_NaN(), 1920, 1476) - 1.0f) < 1e-5f);

  DlssNrSettings request{};
  request.enabled = true;
  request.scaleMode = int(DlssNrScaleMode::Native);
  request.preset = 2;
  DlssNrPerformance performance;
  performance.UpdateRequest(request, 1);
  uint64_t tick = 100;
  uint64_t intervalMs{};
  auto sample = [&](uint64_t elapsed, uint32_t cap = 0) {
    tick += elapsed;
    return performance.FrameCompleted(tick, cap, intervalMs);
  };
  using Action = DlssNrPerformanceAction;
  assert(sample(0) == Action::None);
  for (int i = 0; i < 30; ++i) assert(sample(33) == Action::None);
  for (int i = 0; i < 3; ++i) assert(sample(240) == Action::None);
  assert(sample(33) == Action::None);
  for (int i = 0; i < 3; ++i) assert(sample(240) == Action::None);
  assert(sample(2000) == Action::None);
  for (int i = 0; i < 8; ++i) assert(sample(240, 4) == Action::None);
  assert(!performance.Limited() && !performance.Paused());

  for (int i = 0; i < 3; ++i) assert(sample(240) == Action::None);
  assert(sample(240) == Action::Reduce && intervalMs == 240);
  assert(performance.Limited() && !performance.Paused());
  assert(DlssNrEffectiveScale(performance.EffectiveSettings()) == 0.67f);
  assert(performance.EffectiveSettings().preset == 2);
  for (int i = 0; i < 30; ++i) assert(sample(50) == Action::None);
  assert(DlssNrEffectiveScale(performance.EffectiveSettings()) == 0.67f);

  for (int i = 0; i < 3; ++i) assert(sample(240) == Action::None);
  assert(sample(240) == Action::Reduce);
  assert(DlssNrEffectiveScale(performance.EffectiveSettings()) == 0.50f);
  assert(sample(240) == Action::None); // New scale starts its own cadence window.
  for (int i = 0; i < 3; ++i) assert(sample(240) == Action::None);
  assert(sample(240) == Action::Pause && performance.Paused());
  assert(sample(240) == Action::None);
  performance.UpdateRequest(request, 1);
  assert(performance.Paused());
  performance.UpdateRequest(request, 2); // Off/on can both happen between render callbacks.
  assert(!performance.Paused() && !performance.Limited());
  assert(DlssNrEffectiveScale(performance.EffectiveSettings()) == 1.0f);

  request.scaleMode = int(DlssNrScaleMode::Performance);
  request.passes = 3;
  performance.UpdateRequest(request, 2);
  assert(sample(0) == Action::None);
  for (int i = 0; i < 3; ++i) assert(sample(240) == Action::None);
  assert(sample(240) == Action::Reduce);
  assert(performance.EffectiveSettings().passes == 1 && request.passes == 3);
  request.placement = int(DlssNrPlacement::PreDlss);
  performance.UpdateRequest(request, 2);
  assert(performance.EffectiveSettings().passes == 3 && !performance.Limited());

  // Finished Picture per-swapchain-image lifecycle tracker
  DlssNrFinishedTracker tracker{};
  const uint64_t imgA = 0xA001, imgB = 0xB002;
  const uint64_t cmd1 = 0xC001, cmd2 = 0xC002, cmd3 = 0xC003, primary = 0xD001;
  assert(!tracker.CanApply(0));
  assert(tracker.CanApply(imgA));
  tracker.MarkApplied(cmd1, imgA);
  // Subsequent LOAD_OP_LOAD passes on the same image must not double-apply.
  assert(!tracker.CanApply(imgA));
  // Parallel recording on a second swapchain image must apply independently.
  assert(tracker.CanApply(imgB));
  tracker.MarkApplied(cmd2, imgB);
  assert(!tracker.CanApply(imgB));
  // Re-acquiring imgA resets only imgA.
  tracker.OnImageAcquired(imgA);
  assert(tracker.CanApply(imgA));
  assert(!tracker.CanApply(imgB));
  // Resetting/forgetting an unsubmitted command buffer unmarks its image.
  tracker.MarkApplied(cmd3, imgA);
  assert(!tracker.CanApply(imgA));
  tracker.OnForgetCommand(cmd3);
  assert(tracker.CanApply(imgA));
  // Secondary -> ExecuteCommands -> Submit commits the image so later cmd resets do not unmark it.
  tracker.MarkApplied(cmd3, imgA);
  tracker.OnExecuteCommands(primary, 1, &cmd3);
  tracker.OnSubmit(1, &primary);
  tracker.OnForgetCommand(cmd3);
  tracker.OnForgetCommand(primary);
  assert(!tracker.CanApply(imgA));
  tracker.OnImageAcquired(imgA);
  assert(tracker.CanApply(imgA));
  tracker.Reset();
  assert(tracker.CanApply(imgB));

  std::puts("DLSS 5 (DLSS-NR) config, dimensions and sustained slowdown recovery: PASS");
  return 0;
}
