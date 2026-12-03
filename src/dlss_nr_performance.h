#pragma once
#include "dlss_nr_config.h"

namespace fgvk {

enum class DlssNrPerformanceAction { None, Reduce, Pause };

class DlssNrPerformance {
 public:
  static constexpr uint64_t kSlowFrameMs = 180;

  void UpdateRequest(const DlssNrSettings& request, uint64_t activation) {
    if (activation != activation_ || request.enabled != request_.enabled ||
        DlssNrFeatureSignatureChanged(request_, request) || request.passes != request_.passes) {
      ResetCadence();
      limited_ = paused_ = false;
      scaleLimit_ = 1.0f;
      activation_ = activation;
    }
    request_ = request;
  }

  DlssNrSettings EffectiveSettings() const {
    DlssNrSettings settings = request_;
    if (limited_) {
      settings.workingScale = (std::min)(DlssNrEffectiveScale(settings), scaleLimit_);
      settings.scaleMode = int(DlssNrScaleMode::Custom);
      settings.passes = 1;
    }
    return settings;
  }

  bool Limited() const { return limited_; }
  bool Paused() const { return paused_; }

  void ResetCadence() {
    lastFrame_ = 0;
    slowFrames_ = 0;
  }

  DlssNrPerformanceAction FrameCompleted(uint64_t now, uint32_t fpsCap, uint64_t& intervalMs) {
    intervalMs = lastFrame_ ? now - lastFrame_ : 0;
    lastFrame_ = now;
    // Ignore single hitches, gaps in upscaler activity, and an intentional low FPS cap.
    if (!request_.enabled || paused_ || (fpsCap && fpsCap * kSlowFrameMs <= 1000) ||
        intervalMs < kSlowFrameMs || intervalMs > 1200) {
      slowFrames_ = 0;
      return DlssNrPerformanceAction::None;
    }
    if (++slowFrames_ < 4) return DlssNrPerformanceAction::None;

    ResetCadence();
    const DlssNrSettings active = EffectiveSettings();
    const float scale = DlssNrEffectiveScale(active);
    if (scale > 0.675f) {
      scaleLimit_ = 0.67f;
    } else if (scale > 0.505f || active.passes > 1) {
      scaleLimit_ = 0.50f;
    } else {
      paused_ = true;
      return DlssNrPerformanceAction::Pause;
    }
    limited_ = true;
    return DlssNrPerformanceAction::Reduce;
  }

 private:
  DlssNrSettings request_{};
  uint64_t activation_{};
  uint64_t lastFrame_{};
  unsigned slowFrames_{};
  float scaleLimit_{1.0f};
  bool limited_{};
  bool paused_{};
};

} // namespace fgvk
