#pragma once
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fgvk {

struct DlssNrFinishedTracker {
  std::unordered_set<uint64_t> appliedImages;
  std::unordered_map<uint64_t, std::vector<uint64_t>> pendingCmdImages;

  bool CanApply(uint64_t imageId) const {
    return imageId != 0 && appliedImages.find(imageId) == appliedImages.end();
  }

  void MarkApplied(uint64_t cmdId, uint64_t imageId) {
    if (!imageId) return;
    appliedImages.insert(imageId);
    if (!cmdId) return;
    auto& list = pendingCmdImages[cmdId];
    if (std::find(list.begin(), list.end(), imageId) == list.end()) {
      list.push_back(imageId);
    }
  }

  void OnImageAcquired(uint64_t imageId) {
    if (!imageId) return;
    appliedImages.erase(imageId);
    for (auto it = pendingCmdImages.begin(); it != pendingCmdImages.end();) {
      auto& list = it->second;
      list.erase(std::remove(list.begin(), list.end(), imageId), list.end());
      if (list.empty()) it = pendingCmdImages.erase(it);
      else ++it;
    }
  }

  void OnExecuteCommands(uint64_t primaryCmdId, uint32_t count, const uint64_t* secondaryCmdIds) {
    if (!primaryCmdId || !count || !secondaryCmdIds) return;
    for (uint32_t i = 0; i < count; ++i) {
      auto it = pendingCmdImages.find(secondaryCmdIds[i]);
      if (it == pendingCmdImages.end()) continue;
      auto& primaryList = pendingCmdImages[primaryCmdId];
      for (uint64_t imgId : it->second) {
        if (std::find(primaryList.begin(), primaryList.end(), imgId) == primaryList.end()) {
          primaryList.push_back(imgId);
        }
      }
    }
  }

  void OnSubmit(uint32_t count, const uint64_t* cmdIds) {
    if (!count || !cmdIds) return;
    std::vector<uint64_t> committed;
    for (uint32_t i = 0; i < count; ++i) {
      auto it = pendingCmdImages.find(cmdIds[i]);
      if (it == pendingCmdImages.end()) continue;
      for (uint64_t imgId : it->second) {
        if (std::find(committed.begin(), committed.end(), imgId) == committed.end()) {
          committed.push_back(imgId);
        }
      }
    }
    if (committed.empty()) return;
    for (auto it = pendingCmdImages.begin(); it != pendingCmdImages.end();) {
      auto& list = it->second;
      list.erase(
          std::remove_if(list.begin(), list.end(), [&](uint64_t id) {
            return std::find(committed.begin(), committed.end(), id) != committed.end();
          }),
          list.end());
      if (list.empty()) it = pendingCmdImages.erase(it);
      else ++it;
    }
  }

  void OnForgetCommand(uint64_t cmdId) {
    if (!cmdId) return;
    auto it = pendingCmdImages.find(cmdId);
    if (it == pendingCmdImages.end()) return;
    for (uint64_t imgId : it->second) {
      appliedImages.erase(imgId);
    }
    pendingCmdImages.erase(it);
  }

  void Reset() {
    appliedImages.clear();
    pendingCmdImages.clear();
  }
};

} // namespace fgvk
