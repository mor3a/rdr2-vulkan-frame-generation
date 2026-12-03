#pragma once
#include <cstdint>
namespace fgvk {
enum class PresentRoute { FrameGeneration, Native };
// A present naming only swapchains never created for the owned device belongs
// to another presenter (overlay, capture tool, auxiliary device) — even when
// the main swapchain registry is empty (before creation or after destruction).
// Streamline has no state for it, so it must reach the driver untouched instead
// of running frame-generation bookkeeping against a foreign queue.
inline PresentRoute RoutePresent(bool registryEmpty, bool anyKnown, uint32_t swapchainCount){
  if(swapchainCount>0 && (registryEmpty || !anyKnown)) return PresentRoute::Native;
  return PresentRoute::FrameGeneration;
}
}
