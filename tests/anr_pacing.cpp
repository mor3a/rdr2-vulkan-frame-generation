#include "anr_pacing.h"
#include <cstdint>
#include <cstdio>
#include <vector>

int main() {
  int failed = 0;
  auto check = [&](bool ok, const char* msg) {
    if (!ok) {
      std::printf("FAIL: %s\n", msg);
      ++failed;
    }
  };

  // 1. Steady-state 30 base FPS (33,333 us) across 4 consecutive 4x and 5x jobs:
  //    every present-to-present interval (including job boundaries) must stay evenly spaced.
  {
    fgvk::AnrFramePeriodTracker tracker;
    for (int i = 0; i < 6; ++i) tracker.RecordDelta(33333);
    const uint64_t intervalUs = tracker.RecordDelta(33333);
    check(intervalUs == 33333, "steady 30fps tracker converges to 33333us");

    for (uint32_t total : {4u, 5u}) {
      fgvk::AnrSubframePacer pacer;
      uint64_t simNowUs = 1000000;
      std::vector<uint64_t> presentTimes;
      for (int job = 0; job < 4; ++job) {
        for (uint32_t k = 0; k < total; ++k) {
          const uint64_t stepUs = fgvk::AnrSubframePacer::ComputeStepUs(intervalUs, total, false, false);
          const uint64_t waitTarget = pacer.ComputeWaitTargetUs(simNowUs, stepUs);
          if (waitTarget > simNowUs) simNowUs = waitTarget;
          pacer.AdvanceAfterPace(simNowUs, stepUs);
          presentTimes.push_back(simNowUs);
          simNowUs += 100; // 0.1ms present/submit CPU overhead
        }
      }
      const uint64_t expectedMin = (total == 4) ? 7500 : 5900;
      const uint64_t expectedMax = (total == 4) ? 8800 : 7200;
      for (size_t i = 1; i < presentTimes.size(); ++i) {
        const uint64_t dt = presentTimes[i] - presentTimes[i - 1];
        if (dt < expectedMin || dt > expectedMax) {
          std::printf("FAIL: total=%u present[%zu] dt=%llu (expected %llu..%llu)\n",
                      total, i, (unsigned long long)dt,
                      (unsigned long long)expectedMin, (unsigned long long)expectedMax);
          ++failed;
        }
      }
    }
  }

  // 2. Single-frame hitch resilience: one 80ms spike among 33.3ms frames must not blow up period.
  {
    fgvk::AnrFramePeriodTracker tracker;
    for (int i = 0; i < 6; ++i) tracker.RecordDelta(33333);
    const uint64_t afterSpike = tracker.RecordDelta(80000);
    check(afterSpike == 33333, "single 80ms spike ignored by 7-sample median");
  }

  // 3. Speedup convergence: gameWaiting=true trims stepUs by 15% and period converges smoothly.
  {
    fgvk::AnrFramePeriodTracker tracker;
    for (int i = 0; i < 7; ++i) tracker.RecordDelta(33333);
    const uint64_t stepNormal = fgvk::AnrSubframePacer::ComputeStepUs(33333, 4, false, false);
    const uint64_t stepWaiting = fgvk::AnrSubframePacer::ComputeStepUs(33333, 4, true, false);
    check(stepWaiting < stepNormal, "gameWaiting trims stepUs");
    uint64_t p = 33333;
    for (int i = 0; i < 16; ++i) p = tracker.RecordDelta(16667);
    check(p >= 16667 && p <= 17500, "tracker converges smoothly from 33.3ms to 16.7ms");
  }

  // 4. Reset after non-generated frames clears nextSubDeadlineUs.
  {
    fgvk::AnrSubframePacer pacer;
    pacer.ComputeWaitTargetUs(500000, 8000);
    pacer.AdvanceAfterPace(500000, 8000);
    check(pacer.nextSubDeadlineUs == 508000, "deadline advances");
    pacer.Reset();
    check(pacer.nextSubDeadlineUs == 0, "Reset clears deadline");
  }

  std::printf("anr_pacing checks: %d failures\n", failed);
  return failed ? 1 : 0;
}
