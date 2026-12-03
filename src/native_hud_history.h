#pragma once
#include <cstdint>
#include <unordered_map>
#include <vector>
#include <algorithm>
namespace fgvk {
// The acquired image epoch, recorded copy and GPU submission token must all
// agree. Each swapchain image keeps a small ring of recent epochs while only
// the current acquisition epoch can match a present.
class NativeHudHistory {
  static constexpr size_t kMaxEpochsPerImage=4;
  struct Slot {uint64_t epoch=0;uint32_t token=0;bool recorded=false,submitted=false;};
  struct Copy {uint64_t image,epoch;};
  std::unordered_map<uint64_t,std::vector<Slot>> images;
  std::unordered_map<uint64_t,std::vector<Copy>> commands;
  uint64_t serial=0;
public:
  void Add(uint64_t image){images.emplace(image,std::vector<Slot>{});}
  void Remove(uint64_t image){
    images.erase(image);
    for(auto c=commands.begin();c!=commands.end();){
      auto& copies=c->second;
      copies.erase(std::remove_if(copies.begin(),copies.end(),[&](const Copy& copy){return copy.image==image;}),copies.end());
      if(copies.empty())c=commands.erase(c);else ++c;
    }
  }
  void Acquire(uint64_t image){
    auto i=images.find(image);if(i==images.end())return;
    auto& ring=i->second;
    if(ring.size()>=kMaxEpochsPerImage)ring.erase(ring.begin());
    ring.push_back(Slot{++serial,0,false,false});
  }
  bool Record(uint64_t cmd,uint64_t image){
    auto i=images.find(image);if(!cmd || i==images.end() || i->second.empty())return false;
    auto& cur=i->second.back();if(!cur.epoch || cur.recorded)return false;
    cur.recorded=true;commands[cmd].push_back({image,cur.epoch});return true;
  }
  void Forget(uint64_t cmd){
    auto c=commands.find(cmd);if(c==commands.end())return;
    for(auto s:c->second){
      auto i=images.find(s.image);if(i==images.end())continue;
      for(auto& slot:i->second)if(slot.epoch==s.epoch && !slot.submitted)slot.recorded=false;
    }
    commands.erase(c);
  }
  void Execute(uint64_t primary,const std::vector<uint64_t>& secondary){
    std::vector<Copy> copies;
    for(auto c:secondary){auto i=commands.find(c);if(i!=commands.end())copies.insert(copies.end(),i->second.begin(),i->second.end());}
    if(!copies.empty()){auto& out=commands[primary];out.insert(out.end(),copies.begin(),copies.end());}
  }
  std::vector<uint64_t> Submit(uint64_t cmd,uint32_t token){
    std::vector<uint64_t> committed;
    if(!token)return committed;
    auto c=commands.find(cmd);if(c==commands.end())return committed;
    for(auto s:c->second){
      auto i=images.find(s.image);if(i==images.end())continue;
      for(auto& slot:i->second)if(slot.epoch==s.epoch && slot.recorded && !slot.submitted){slot.token=token;slot.submitted=true;committed.push_back(s.image);}
    }
    return committed;
  }
  bool Matches(uint64_t image,uint32_t token)const {
    auto i=images.find(image);
    return token && i!=images.end() && !i->second.empty() && i->second.back().submitted && i->second.back().token==token;
  }
  void Reset(){
    commands.clear();
    for(auto& kv:images)kv.second.clear();
  }
};
}
