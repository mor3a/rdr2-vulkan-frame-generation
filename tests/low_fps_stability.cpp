#include "low_fps_stability.h"
#include "motion_reprojection.h"
#include <array>
#include "../vendor/ampere-core/ampere_policy.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace fgvk;

int main() {
  // High FPS (60-120 FPS, <= 16.67ms): unchanged neutral behavior.
  assert(ComputeLowFpsFactor(8.33f) == 0.0f);
  assert(ComputeLowFpsFactor(16.67f) == 0.0f);
  assert(ComputeLowFpsFactor(21.0f) == 0.0f);
  assert(EffectiveDepthSeparation(10.0f, 16.67f) == 10.0f);
  assert(!ShouldRunDerivedCamera(CameraSource::Neutral, false, 16.67f, false));
  assert(!ShouldRunDerivedCamera(CameraSource::Neutral, false, 16.67f, true));

  // Low FPS (20-30 FPS, 33.3-50ms): relaxes depth separation while Neutral never auto-enables GPU readback stalls.
  const float f30 = ComputeLowFpsFactor(33.33f);
  assert(f30 > 0.6f && f30 < 0.7f);
  const float sep30 = EffectiveDepthSeparation(10.0f, 33.33f);
  assert(sep30 > 35.0f && sep30 < 45.0f);
  assert(ComputeLowFpsFactor(45.0f) == 1.0f);
  assert(EffectiveDepthSeparation(10.0f, 45.0f) == 55.0f);
  assert(EffectiveDepthSeparation(70.0f, 45.0f) == 70.0f); // preserves larger custom values
  assert(!ShouldRunDerivedCamera(CameraSource::Neutral, false, 33.33f, false));
  assert(!ShouldRunDerivedCamera(CameraSource::Neutral, false, 20.0f, true));
  assert(!ShouldRunDerivedCamera(CameraSource::Neutral, false, 18.0f, true));
  assert(!ShouldRunDerivedCamera(CameraSource::Sampled, false, 33.33f, false));
  assert(ShouldRunDerivedCamera(CameraSource::Derived, false, 16.67f, false));
  assert(ShouldRunDerivedCamera(CameraSource::Neutral, true, 16.67f, false));

  // Native Vulkan Ampere MFG batch admission with sequential pacer output reuse (flipMetered=true):
  // Admits frames 1..5 for 6x while still enforcing frame, count, order, and null-output invariants.
  {
    ampere_policy::Batch batch{};
    const uintptr_t sharedOutput = 0x12345678u;
    for (int idx = 1; idx <= 5; ++idx) {
      assert(batch.Accepts(100ull, 5, idx, sharedOutput, true));
      batch.Complete(100ull, 5, idx, sharedOutput, true, true);
    }
    assert(batch.submitted == 5 && !batch.failed);
    // Must still reject out-of-order index, stale frame, count mismatch, and null output.
    ampere_policy::Batch badBatch{};
    assert(badBatch.Accepts(200ull, 3, 1, sharedOutput, true));
    badBatch.Complete(200ull, 3, 1, sharedOutput, true, true);
    assert(!badBatch.Accepts(200ull, 3, 3, sharedOutput, true)); // skipped index 2
    assert(!badBatch.Accepts(199ull, 3, 2, sharedOutput, true)); // stale frame
    assert(!badBatch.Accepts(200ull, 4, 2, sharedOutput, true)); // count mismatch mid-batch
    assert(!badBatch.Accepts(200ull, 3, 2, 0, true));            // null output
    // Without flipMetered, repeated output on index 2 is rejected.
    assert(!badBatch.Accepts(200ull, 3, 2, sharedOutput, false));
  }

  // Synthetic 25 FPS fast yaw pan (~60 px horizontal MV with +/-2.5 px quantization noise)
  // must reconstruct cleanly with motion::Reconstruct.
  const double W = 1920.0, H = 1080.0;
  const double fovY = 0.8941408;
  const double f = 1.0 / std::tan(fovY * 0.5);
  const double aspect = W / H;
  const double projX = f / aspect;
  const double projY = f;
  const double nearP = 0.15, farP = 10000.0;
  const double projA = nearP / (farP - nearP); // reversed-Z

  const double yaw = 0.045; // ~55 px pan per frame at 1080p
  const double cy = std::cos(yaw), sy = std::sin(yaw);
  const double rot[3][3] = {
    { cy, 0.0, -sy },
    { 0.0, 1.0, 0.0 },
    { sy, 0.0, cy }
  };

  std::vector<motion::Sample> samples;
  uint32_t rng = 0x1234567u;
  for (int y = 0; y < 14; ++y) {
    for (int x = 0; x < 24; ++x) {
      const double px = (x + 0.5) * W / 24.0;
      const double py = (y + 0.5) * H / 14.0;
      if (px / W > 0.32 && px / W < 0.68 && py / H > 0.38) continue;
      const double ndcX = (px / W) * 2.0 - 1.0;
      const double ndcY = 1.0 - (py / H) * 2.0;
      const double depth = 0.02 + 0.05 * ((x + y) % 5);
      const double cx = ndcX * aspect / projY;
      const double cyv = ndcY / projY;
      const double qx = rot[0][0] * cx + rot[0][1] * cyv + rot[0][2];
      const double qy = rot[1][0] * cx + rot[1][1] * cyv + rot[1][2];
      const double qz = rot[2][0] * cx + rot[2][1] * cyv + rot[2][2];
      const double prevX = (projY / aspect) * (qx / qz);
      const double prevY = projY * (qy / qz);
      rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
      const double jitterPx = ((rng % 500) / 500.0 - 0.5) * 2.5;
      const double mx = (prevX - ndcX) + jitterPx * (2.0 / W);
      const double my = (prevY - ndcY);
      samples.push_back({ndcX, ndcY, depth, mx, my});
    }
  }
  const auto fit = motion::Reconstruct(samples, W, H, projX, projY, projA, 0.0);
  if (!fit.valid) {
    std::printf("Reconstruct failed on 60px low-FPS pan: reason=%s med=%.3f inliers=%.3f\n",
                fit.failure, fit.medianPixels, fit.inliers);
    return 1;
  }
  std::printf("low_fps_stability PASS (60px low-FPS pan medianErr=%.3fpx inliers=%.1f%%)\n",
              fit.medianPixels, fit.inliers * 100.0);
  return 0;
}
