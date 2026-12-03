#include <algorithm>
#include <cassert>
#include <cstdint>

namespace {
uint32_t EffectiveDlssGraceMs(uint32_t configuredGraceMs, uint32_t fpsCap) {
  const uint32_t capBudgetMs = fpsCap ? (1000u / (std::max)(1u, fpsCap)) : 16u;
  return (std::max)(configuredGraceMs, (std::max)(350u, capBudgetMs * 4u));
}

bool ShouldSkipAnrForDropOrSpike(uint64_t pureUs, uint64_t lastPureUs) {
  if (pureUs > 58000ull) return true;
  if (lastPureUs >= 4000ull && pureUs > (lastPureUs * 22ull) / 10ull && pureUs > 35000ull) return true;
  return false;
}

uint64_t ChooseLatestSubmittedEpoch(const uint64_t epochs[4], const bool valid[4], const bool submitted[4], const bool presented[4]) {
  uint64_t best = 0;
  for (int i = 0; i < 4; ++i) {
    if (valid[i] && submitted[i] && !presented[i] && epochs[i] > best) best = epochs[i];
  }
  return best;
}
}

int main() {
  // 1. FPSCap=40/50 grace period avoids false DLSS-G suspension on normal capped hitches.
  assert(EffectiveDlssGraceMs(100, 0) >= 350);
  assert(EffectiveDlssGraceMs(100, 40) >= 350);
  assert(EffectiveDlssGraceMs(100, 10) >= 400);

  // 2. ANR drop/spike guard skips broken interpolation on severe frame-time spikes or <18 FPS.
  assert(!ShouldSkipAnrForDropOrSpike(22000, 20000)); // steady 45-50 FPS
  assert(!ShouldSkipAnrForDropOrSpike(33333, 33333)); // steady 30 FPS
  assert(ShouldSkipAnrForDropOrSpike(60000, 22000));  // <18 FPS drop
  assert(ShouldSkipAnrForDropOrSpike(45000, 18000));  // >2.2x spike

  // 3. ANR snapshot selection never chooses unsubmitted or older stale snapshots.
  const uint64_t epochs[4] = {10, 11, 12, 13};
  const bool valid[4] = {true, true, true, true};
  const bool submitted[4] = {true, true, false, false};
  const bool presented[4] = {false, false, false, false};
  assert(ChooseLatestSubmittedEpoch(epochs, valid, submitted, presented) == 11);

  return 0;
}
