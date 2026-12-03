#pragma once
#include "experiment_policy.h"
#include <algorithm>

namespace fgvk {

inline float ComputeLowFpsFactor(float frameMs) {
  if (!(frameMs > 21.0f)) return 0.0f;
  if (frameMs >= 40.0f) return 1.0f;
  return (frameMs - 21.0f) / 19.0f;
}

inline float EffectiveDepthSeparation(float userDepthSep, float frameMs) {
  (void)frameMs;
  return userDepthSep;
}

inline bool ShouldRunDerivedCamera(CameraSource source, bool audit, float frameMs, bool currentlyActive) {
  if (source == CameraSource::Derived || audit) return true;
  if (source == CameraSource::Sampled) return false;
  // CameraSource::Neutral: auto-enable non-blocking derived camera motion below ~45 FPS
  // with hysteresis keeping it active below ~55 FPS, turning off cleanly at high FPS.
  if (currentlyActive) return frameMs > 18.0f;
  return frameMs >= 22.0f;
}

} // namespace fgvk
