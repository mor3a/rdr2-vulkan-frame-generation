#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace fgvk {

enum class DlssNrPlacement : int {
  PreDlss = 0,
  PostDlss = 1,
  FinishedPicture = 2,
};

enum class DlssNrScaleMode : int {
  Custom = 0,
  Native = 1,       // 100%
  UltraQuality = 2, // 77%
  Quality = 3,      // 67%
  Balanced = 4,     // 58%
  Performance = 5,  // 50%
};

struct DlssNrSettings {
  bool enabled = false;
  int preset = 0;            // 0 = Auto (small on 310.9), 1 = Preset A (Main), 2 = Preset B (Small/Fast)
  int style = 0;             // 0 = Standard, 1 = Natural, 2 = Cinematic
  int placement = 1;         // 0 = Pre-DLSS, 1 = Post-DLSS, 2 = Finished Picture
  int scaleMode = 0;         // 0 = Custom, 1 = Native (100%), 2 = Ultra Quality (77%), 3 = Quality (67%), 4 = Balanced (58%), 5 = Performance (50%)
  int passes = 1;            // 1 = 1x, 2 = 2x, 3 = 3x sequential passes
  int maskBlendMode = 0;     // 0 = Default, 1 = Tight, 2 = Strong
  int whitePointMode = 0;    // 0 = Auto (Metered), 1 = Fixed (1.0)
  float workingScale = 0.75f;// 0.50 .. 1.00 (used when scaleMode == Custom)
  float intensity = 1.0f;    // 0.00 .. 2.00
  float localStructure = 1.0f; // 0.00 .. 2.00
  float localTone = 0.50f;   // 0.00 .. 2.00
  float skinStructure = -1.0f; // -1.00 (follow structure) .. 2.00
  bool autoMask = true;
  bool directFinish = false;
  bool beforeAfterMode = false;
  float transferStrength = 1.0f; // 0.00 .. 1.00
  float colourStrength = 1.0f;   // 0.00 .. 1.00
  float exposureBias = 1.0f;     // 0.25 .. 4.00
  float maxRatio = 4.0f;         // 1.00 .. 8.00
  float lookBrightness = 1.0f;   // 0.50 .. 1.50
  float lookContrast = 1.0f;     // 0.50 .. 1.50
  float lookSaturation = 1.0f;   // 0.00 .. 2.00
};

inline float ClampFinite(float v, float lo, float hi, float fallback) {
  if (!std::isfinite(v)) return fallback;
  return (std::clamp)(v, lo, hi);
}

inline float DlssNrEffectiveScale(const DlssNrSettings& s) {
  switch (s.scaleMode) {
    case 1: return 1.00f;
    case 2: return 0.77f;
    case 3: return 0.67f;
    case 4: return 0.58f;
    case 5: return 0.50f;
    default: return ClampFinite(s.workingScale, 0.50f, 1.00f, 0.75f);
  }
}

inline int DlssNrResolvePreset(int requestedPreset, uint64_t deviceLocalVramMB) {
  if (requestedPreset == 1 || requestedPreset == 2) return requestedPreset;
  if (deviceLocalVramMB > 0 && deviceLocalVramMB <= 9000ull) return 2;
  return 0;
}

inline DlssNrSettings ClampDlssNrSettings(DlssNrSettings s) {
  s.preset = (s.preset >= 0 && s.preset <= 2) ? s.preset : 0;
  s.style = (s.style >= 0 && s.style <= 2) ? s.style : 0;
  s.placement = (s.placement >= 0 && s.placement <= 2) ? s.placement : 1;
  s.scaleMode = (s.scaleMode >= 0 && s.scaleMode <= 5) ? s.scaleMode : 0;
  s.passes = (s.passes >= 1 && s.passes <= 3) ? s.passes : 1;
  s.maskBlendMode = (s.maskBlendMode >= 0 && s.maskBlendMode <= 2) ? s.maskBlendMode : 0;
  s.whitePointMode = (s.whitePointMode >= 0 && s.whitePointMode <= 1) ? s.whitePointMode : 0;
  s.workingScale = ClampFinite(s.workingScale, 0.50f, 1.00f, 0.75f);
  s.intensity = ClampFinite(s.intensity, 0.00f, 2.00f, 1.00f);
  s.localStructure = ClampFinite(s.localStructure, 0.00f, 2.00f, 1.00f);
  s.localTone = ClampFinite(s.localTone, 0.00f, 2.00f, 0.50f);
  s.skinStructure = ClampFinite(s.skinStructure, -1.00f, 2.00f, -1.00f);
  s.transferStrength = ClampFinite(s.transferStrength, 0.00f, 1.00f, 1.00f);
  s.colourStrength = ClampFinite(s.colourStrength, 0.00f, 1.00f, 1.00f);
  s.exposureBias = ClampFinite(s.exposureBias, 0.25f, 4.00f, 1.00f);
  s.maxRatio = ClampFinite(s.maxRatio, 1.00f, 8.00f, 4.00f);
  s.lookBrightness = ClampFinite(s.lookBrightness, 0.50f, 1.50f, 1.00f);
  s.lookContrast = ClampFinite(s.lookContrast, 0.50f, 1.50f, 1.00f);
  s.lookSaturation = ClampFinite(s.lookSaturation, 0.00f, 2.00f, 1.00f);
  return s;
}

inline bool DlssNrFeatureSignatureChanged(const DlssNrSettings& a, const DlssNrSettings& b) {
  if (a.preset != b.preset || a.placement != b.placement) return true;
  return std::fabs(DlssNrEffectiveScale(a) - DlssNrEffectiveScale(b)) > 0.005f;
}

inline bool DlssNrEvalParamsChanged(const DlssNrSettings& a, const DlssNrSettings& b) {
  if (a.style != b.style || a.autoMask != b.autoMask || a.maskBlendMode != b.maskBlendMode ||
      a.whitePointMode != b.whitePointMode || a.passes != b.passes) {
    return true;
  }
  return std::fabs(a.intensity - b.intensity) > 0.005f ||
         std::fabs(a.localStructure - b.localStructure) > 0.005f ||
         std::fabs(a.localTone - b.localTone) > 0.005f ||
         std::fabs(a.skinStructure - b.skinStructure) > 0.005f ||
         std::fabs(a.exposureBias - b.exposureBias) > 0.005f;
}

inline float DlssNrPerceptualOverdrive(float intensity) {
  const float in = ClampFinite(intensity, 0.00f, 2.00f, 1.00f);
  if (in <= 1.0f) return 1.0f;
  return (std::clamp)(1.0f + 0.75f * (in - 1.0f), 1.0f, 1.75f);
}

inline float DlssNrScaleMotionVector(float rawScale, uint32_t netDim, uint32_t evalDim) {
  if (!std::isfinite(rawScale)) return 1.0f;
  if (netDim == 0u || evalDim == 0u) return rawScale;
  return rawScale * (float(netDim) / float(evalDim));
}

inline void DlssNrNetworkDimensions(uint32_t outW, uint32_t outH, float workingScale, uint32_t& netW, uint32_t& netH) {
  if (!outW || !outH) {
    netW = outW;
    netH = outH;
    return;
  }
  const float scale = ClampFinite(workingScale, 0.50f, 1.00f, 0.75f);
  auto alignDim = [](uint32_t d, float s) -> uint32_t {
    uint32_t v = static_cast<uint32_t>(std::lround(double(d) * double(s)));
    if (v > 2u) v &= ~1u;
    return (std::clamp)(v, (std::min)(32u, d), d);
  };
  netW = alignDim(outW, scale);
  netH = alignDim(outH, scale);
}

} // namespace fgvk
