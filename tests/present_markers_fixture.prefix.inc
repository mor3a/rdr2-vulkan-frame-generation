// Mocks only external SDK, camera, diagnostics and OS-facing effects. The token
// queue and present functions are inserted verbatim by run_present_markers_fixture.py.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>
#include <unordered_map>
#include "slboot.h"
#include "config.h"
#include "frame_history.h"
#include "frame_association.h"
#include "dlss_activity.h"
#include "runtime_errors.h"
namespace fgvk {
struct FixtureToken:sl::FrameToken {
  uint32_t value;
  explicit FixtureToken(uint32_t i):value(i){}
  operator uint32_t()const override{return value;}
};
struct MarkerEvent {sl::PCLMarker kind;uint32_t token;};
struct ConstantEvent {uint32_t token;sl::Boolean reset;};
static std::vector<std::unique_ptr<FixtureToken>> fixtureTokens;
static std::vector<MarkerEvent> fixtureMarkers;
static std::vector<ConstantEvent> fixtureConstants;
static Config fixtureConfig;
static Runtime fixtureRuntime;
static bool fixtureRejectConstants=false;
static unsigned fixtureErrors=0;
static double g_maxSleepMs=0;
const Config& Cfg(){return fixtureConfig;}
Runtime& Rt(){return fixtureRuntime;}
void Log(const char*,...){}
bool DebugLoggingEnabled(){return false;}
void InputError(RuntimeErrors::Code,const char*,int=0){++fixtureErrors;}
void InputRecovered(RuntimeErrors::Code){}
void CommitFrameCamera(uint64_t,bool){}
void CancelRenderReprojection(uint32_t){}
bool ResolveFrameCamera(uint64_t,sl::Constants&){return true;}
bool ApplyLatestCameraMotion(uint32_t,sl::Constants&){return true;}
void SetDerivedFrameResult(uint64_t,bool){}
bool ResolveRenderReprojection(uint32_t,sl::Constants&,bool){return true;}
void CommitRenderReprojection(uint32_t,bool){}
bool FrameProbeEnabled(){return false;}
void FrameProbeTick(uint32_t){}
void NativeHudTag(const VkPresentInfoKHR*,sl::FrameToken&,uint32_t,bool){}
void ApplyFPSCap(){}
void ApplyNativeFrameBudget(){}
double NowMs(){return double(GetTickCount64());}
static sl::Result FixtureAllocate(sl::FrameToken*& out,const uint32_t* index){
  fixtureTokens.emplace_back(new FixtureToken(*index));out=fixtureTokens.back().get();return sl::Result::eOk;
}
static sl::Result FixtureMarker(sl::PCLMarker kind,const sl::FrameToken& token){
  fixtureMarkers.push_back({kind,uint32_t(token)});return sl::Result::eOk;
}
static sl::Result FixtureConstants(const sl::Constants& constants,const sl::FrameToken& token,const sl::ViewportHandle&){
  fixtureConstants.push_back({uint32_t(token),constants.reset});
  return fixtureRejectConstants?sl::Result::eErrorInvalidParameter:sl::Result::eOk;
}
SlFns& GetSlFns(){static SlFns f=[](){SlFns f;f.getNewFrameToken=FixtureAllocate;f.pclSetMarker=FixtureMarker;f.setConstants=FixtureConstants;return f;}();return f;}
