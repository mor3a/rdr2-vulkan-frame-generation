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
  const float factor = ComputeLowFpsFactor(frameMs);
  if (factor <= 0.0f) return userDepthSep;
  constexpr float kLowFpsMinSep = 55.0f;
  const float extra = (std::max)(0.0f, kLowFpsMinSep - userDepthSep);
  return userDepthSep + factor * extra;
}

inline bool ShouldRunDerivedCamera(CameraSource source, bool audit, float frameMs, bool currentlyActive) {
  (void)frameMs;
  (void)currentlyActive;
  return source == CameraSource::Derived || audit;
}

} // namespace fgvk
