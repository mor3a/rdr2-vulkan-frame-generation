#pragma once
#include <cstddef>
#include <cstdint>
namespace fgvk::fsr2abi {
struct Dims {uint32_t width,height;};
struct Float2 {float x,y;};
// Shipping RDR2 (ffx_fsr2_api_x64.dll) builds FSR 2.1 in Release (#ifndef _DEBUG),
// omitting FfxResource::name[64]: sizeof(Resource) == 56, descriptorData at +0x30.
struct Resource {
  void* resource;
  uint32_t type,format,width,height,depth,mipCount,flags;
  uint32_t state;
  bool isDepth;
  uint64_t descriptorData;
};
struct Interface {void* callbacks[12];void* scratchBuffer;size_t scratchBufferSize;};
struct ContextDesc {uint32_t flags;Dims maxRenderSize,displaySize;Interface callbacks;void* device;};
struct DispatchDesc {
  void* commandList;
  Resource color,depth,motionVectors,exposure,reactive,transparencyAndComposition,output;
  Float2 jitterOffset,motionVectorScale;
  Dims renderSize;
  bool enableSharpening;
  float sharpness,frameTimeDelta,preExposure;
  bool reset;
  float cameraNear,cameraFar,cameraFovAngleVertical;
};
static_assert(sizeof(Resource)==56,"RDR2 shipping ffx_fsr2_api_x64.dll uses Release FfxResource (56 bytes, no debug name)");
static_assert(offsetof(Resource,state)==0x24,"FfxResource::state offset mismatch");
static_assert(offsetof(Resource,isDepth)==0x28,"FfxResource::isDepth offset mismatch");
static_assert(offsetof(Resource,descriptorData)==0x30,"FfxResource::descriptorData offset mismatch");
static_assert(offsetof(ContextDesc,callbacks)==24 && offsetof(ContextDesc,device)==136,"FSR 2.1 context description layout");
static_assert(offsetof(DispatchDesc,color)==0x08,"DispatchDesc::color offset mismatch");
static_assert(offsetof(DispatchDesc,depth)==0x40,"DispatchDesc::depth offset mismatch");
static_assert(offsetof(DispatchDesc,motionVectors)==0x78,"DispatchDesc::motionVectors offset mismatch");
static_assert(offsetof(DispatchDesc,output)==0x158,"DispatchDesc::output offset mismatch");
static_assert(offsetof(DispatchDesc,jitterOffset)==0x190,"DispatchDesc::jitterOffset offset mismatch");
static_assert(offsetof(DispatchDesc,motionVectorScale)==0x198,"DispatchDesc::motionVectorScale offset mismatch");
static_assert(offsetof(DispatchDesc,renderSize)==0x1A0,"DispatchDesc::renderSize offset mismatch");
static_assert(offsetof(DispatchDesc,reset)==0x1B8,"DispatchDesc::reset offset mismatch");
static_assert(offsetof(DispatchDesc,cameraFovAngleVertical)==0x1C4,"DispatchDesc::cameraFovAngleVertical offset mismatch");
enum : uint32_t {kHDR=1u<<0,kDisplayResMV=1u<<1,kMVJitter=1u<<2,kDepthInverted=1u<<3,kAutoExposure=1u<<5};
enum : uint32_t {kStateUAV=1u<<0,kStateComputeRead=1u<<1,kStateCopySrc=1u<<2,kStateCopyDst=1u<<3};
using CreateFn=int32_t(__cdecl*)(void*,const ContextDesc*);
using DispatchFn=int32_t(__cdecl*)(void*,const DispatchDesc*);
using DestroyFn=int32_t(__cdecl*)(void*);
}
