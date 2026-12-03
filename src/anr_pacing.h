#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace fgvk {

// Tracks recent real-frame wall-clock intervals using a 7-sample median + EMA
// so a single hitch or presenter-wait never collapses or blows up the cadence.
struct AnrFramePeriodTracker {
  std::array<uint64_t, 7> samples{};
  uint32_t count{0};
  uint32_t nextIdx{0};
  uint64_t smoothedUs{16667};

  void Reset() {
    samples.fill(0);
    count = 0;
    nextIdx = 0;
    smoothedUs = 16667;
  }

  uint64_t RecordDelta(uint64_t deltaUs) {
    if (deltaUs >= 2000 && deltaUs <= 100000) {
      samples[nextIdx] = deltaUs;
      nextIdx = (nextIdx + 1) % uint32_t(samples.size());
      if (count < uint32_t(samples.size())) ++count;

      std::array<uint64_t, 7> sorted = samples;
      std::sort(sorted.begin(), sorted.begin() + count);
      const uint64_t median = sorted[count / 2];
      smoothedUs = (count == 1) ? median : ((smoothedUs * 3ull + median) / 4ull);
    }
    return smoothedUs;
  }
};

// Maintains continuous subframe deadlines across consecutive generated jobs so
// generated frames are evenly spaced and never burst-presented at job boundaries.
struct AnrSubframePacer {
  uint64_t nextSubDeadlineUs{0};

  void Reset() {
    nextSubDeadlineUs = 0;
  }

  static uint64_t ComputeStepUs(uint64_t frameBudgetUs, uint32_t total,
                                bool gameWaiting, bool hasQueuedJob) {
    const uint64_t budget = (std::clamp)(frameBudgetUs, 2000ull, 100000ull);
    const uint64_t base = (std::max)(1000ull, budget / (std::max)(1u, total));
    const uint64_t pct = gameWaiting ? 85ull : (hasQueuedJob ? 94ull : 99ull);
    return (std::max)(1000ull, (base * pct) / 100ull);
  }

  uint64_t ComputeWaitTargetUs(uint64_t nowUs, uint64_t stepUs) {
    if (nextSubDeadlineUs == 0 || nowUs > nextSubDeadlineUs + stepUs * 2ull) {
      nextSubDeadlineUs = nowUs;
      return 0;
    }
    if (nextSubDeadlineUs > nowUs) {
      return (std::min)(nextSubDeadlineUs, nowUs + (stepUs * 5ull) / 4ull);
    }
    return 0;
  }

  void AdvanceAfterPace(uint64_t afterPaceUs, uint64_t stepUs) {
    if (afterPaceUs > nextSubDeadlineUs + stepUs / 2ull) {
      nextSubDeadlineUs = afterPaceUs + stepUs;
    } else {
      nextSubDeadlineUs += stepUs;
    }
  }
};

} // namespace fgvk
