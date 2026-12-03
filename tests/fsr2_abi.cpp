#include "fsr2_abi.h"
#include <cassert>
#include <cstdio>
int main(){
  using namespace fgvk::fsr2abi;
  assert(sizeof(Resource)==56);
  assert(offsetof(Resource,state)==0x24);
  assert(offsetof(Resource,isDepth)==0x28);
  assert(offsetof(Resource,descriptorData)==0x30);
  assert(offsetof(DispatchDesc,color)==0x08);
  assert(offsetof(DispatchDesc,depth)==0x40);
  assert(offsetof(DispatchDesc,motionVectors)==0x78);
  assert(offsetof(DispatchDesc,output)==0x158);
  assert(offsetof(DispatchDesc,jitterOffset)==0x190);
  assert(offsetof(DispatchDesc,motionVectorScale)==0x198);
  assert(offsetof(DispatchDesc,renderSize)==0x1A0);
  assert(offsetof(DispatchDesc,reset)==0x1B8);
  assert(offsetof(DispatchDesc,cameraFovAngleVertical)==0x1C4);
  std::puts("FSR 2.1 Release ABI (56-byte FfxResource + 0x1A0 renderSize): PASS");
  return 0;
}
