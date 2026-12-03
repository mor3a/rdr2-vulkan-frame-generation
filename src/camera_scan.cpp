// Diagnostic only: finds the engine's per-frame projection matrices during gameplay.
// Reads memory through ReadProcessMemory on a low-priority thread and writes nothing but the log.
#include "camera_scan.h"
#include "inputs.h"
#include "log.h"
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fgvk {
namespace {
struct Hit {uintptr_t address;float m[4][4];bool rowMajor;};
constexpr size_t kChunk=1u<<20,kMaxHits=48;
constexpr float kAspect=16.f/9.f;

bool Near(float v,float expected,float tolerance){return std::fabs(v-expected)<=tolerance;}
bool IsProjection(const float* p,bool& rowMajor){
 const float a=std::fabs(p[0]),b=std::fabs(p[5]);
 if(!(a>.15f && a<6.f) || !(b>.25f && b<8.f) || !Near(b/a,kAspect,.03f))return false;
 if(p[1]!=0.f || p[2]!=0.f || p[3]!=0.f || p[4]!=0.f || p[6]!=0.f || p[7]!=0.f || p[15]!=0.f)return false;
 if(p[8]!=0.f && std::fabs(p[8])>.02f)return false;
 if(p[9]!=0.f && std::fabs(p[9])>.02f)return false;
 if(Near(std::fabs(p[11]),1.f,1e-4f) && p[12]==0.f && p[13]==0.f && std::isfinite(p[14])){rowMajor=true;return true;}
 if(Near(std::fabs(p[14]),1.f,1e-4f) && p[12]==0.f && p[13]==0.f && std::isfinite(p[11])){rowMajor=false;return true;}
 return false;
}
const char* Owner(uintptr_t address,char* text,size_t capacity){
 HMODULE module{};
 if(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCSTR>(address),&module) && module){
  char path[MAX_PATH]{};GetModuleFileNameA(module,path,MAX_PATH);const char* base=strrchr(path,'\\');
  snprintf(text,capacity,"%s+0x%llx",base?base+1:path,(unsigned long long)(address-uintptr_t(module)));
 }else snprintf(text,capacity,"heap");
 return text;
}
void Scan(std::vector<Hit>& hits){
 hits.clear();
 std::vector<uint8_t> chunk(kChunk+64);
 SYSTEM_INFO info{};GetSystemInfo(&info);
 uintptr_t cursor=uintptr_t(info.lpMinimumApplicationAddress),end=uintptr_t(info.lpMaximumApplicationAddress);
 const HANDLE self=GetCurrentProcess();
 uint64_t scanned=0;const ULONGLONG started=GetTickCount64();
 while(cursor<end && hits.size()<kMaxHits){
  MEMORY_BASIC_INFORMATION region{};
  if(!VirtualQuery(reinterpret_cast<void*>(cursor),&region,sizeof(region)))break;
  const uintptr_t base=uintptr_t(region.BaseAddress),size=region.RegionSize;
  cursor=base+size;
  if(region.State!=MEM_COMMIT || region.Protect!=PAGE_READWRITE || size>(512u<<20))continue;
  for(uintptr_t at=base;at<base+size && hits.size()<kMaxHits;at+=kChunk){
   const size_t want=size_t((std::min<uintptr_t>)(kChunk+64,base+size-at));SIZE_T got=0;
   if(want<64 || !ReadProcessMemory(self,reinterpret_cast<void*>(at),chunk.data(),want,&got) || got<64)continue;
   scanned+=got;
   for(size_t i=0;i+64<=got && hits.size()<kMaxHits;i+=16){
    bool rowMajor=false;
    const auto* p=reinterpret_cast<const float*>(chunk.data()+i);
    if(!IsProjection(p,rowMajor))continue;
    Hit hit{at+i,{},rowMajor};memcpy(hit.m,p,64);hits.push_back(hit);
   }
   Sleep(0);
  }
 }
 Log("Camera scan: %zu projection candidates in %llu MB, %llu ms",hits.size(),(unsigned long long)(scanned>>20),(unsigned long long)(GetTickCount64()-started));
}
void Report(const std::vector<Hit>& hits){
 char owner[300]{};
 for(const auto& h:hits){
  const auto& m=h.m;const float c=h.rowMajor?m[2][2]:m[2][2],d=h.rowMajor?m[3][2]:m[2][3],e=h.rowMajor?m[2][3]:m[3][2];
  Log("Camera scan hit %p %s %s a=%.5f b=%.5f fovY=%.2f m22=%.8g z=%.8g w=%.1f",reinterpret_cast<void*>(h.address),Owner(h.address,owner,sizeof(owner)),h.rowMajor?"row":"column",m[0][0],m[1][1],2.f*std::atan(1.f/std::fabs(m[1][1]))*57.29578f,c,d,e);
 }
}
// The surrounding floats show which neighbours are view and view-projection matrices.
void DumpContext(const std::vector<Hit>& hits){
 const HANDLE self=GetCurrentProcess();size_t dumped=0;uintptr_t last=0;
 for(const auto& h:hits){
  if(dumped==8)break;
  if(last && h.address-last<0x400)continue;
  last=h.address;++dumped;
  float block[96]{};SIZE_T got=0;const uintptr_t start=h.address-0x180;
  if(!ReadProcessMemory(self,reinterpret_cast<void*>(start),block,sizeof(block),&got))continue;
  Log("Camera scan context around %p",reinterpret_cast<void*>(h.address));
  for(unsigned row=0;row<24;++row)Log(" +%03x %11.5f %11.5f %11.5f %11.5f",row*16,block[row*4],block[row*4+1],block[row*4+2],block[row*4+3]);
 }
}
// A fixed camera object has an orthonormal basis plus a world position. Addresses that stay
// valid in every pass and change with the camera are candidates for per-frame reads.
bool IsCameraMatrix(const float* p){
 for(unsigned row=0;row<3;++row){
  const float* r=p+row*4;if(std::fabs(r[3])>1e-4f)return false;
  const float length=r[0]*r[0]+r[1]*r[1]+r[2]*r[2];if(!(std::fabs(length-1.f)<2e-3f))return false;
 }
 if(std::fabs(p[0]*p[4]+p[1]*p[5]+p[2]*p[6])>2e-3f || std::fabs(p[0]*p[8]+p[1]*p[9]+p[2]*p[10])>2e-3f || std::fabs(p[4]*p[8]+p[5]*p[9]+p[6]*p[10])>2e-3f)return false;
 if(!Near(p[15],1.f,1e-4f))return false;
 const float position=std::sqrt(p[12]*p[12]+p[13]*p[13]+p[14]*p[14]);
 return std::isfinite(position) && position>50.f && position<30000.f;
}
void ScanCameraObjects(unsigned pass){
 const auto image=uintptr_t(GetModuleHandleW(nullptr));const uintptr_t start=image+0x3917000,end=image+0x73E0000;
 std::vector<uint8_t> chunk(kChunk+64);const HANDLE self=GetCurrentProcess();unsigned found=0;
 for(uintptr_t at=start;at<end && found<120;at+=kChunk){
  MEMORY_BASIC_INFORMATION region{};SIZE_T got=0;
  if(!VirtualQuery(reinterpret_cast<void*>(at),&region,sizeof(region)) || region.State!=MEM_COMMIT || !(region.Protect&(PAGE_READWRITE|PAGE_WRITECOPY)))continue;
  if(!ReadProcessMemory(self,reinterpret_cast<void*>(at),chunk.data(),kChunk+64,&got) || got<64)continue;
  for(size_t i=0;i+64<=got && found<120;i+=4){
   const auto* p=reinterpret_cast<const float*>(chunk.data()+i);if(!IsCameraMatrix(p))continue;
   Log("Camera object pass=%u rva=0x%llx right=%.4f,%.4f,%.4f fwd=%.4f,%.4f,%.4f up=%.4f,%.4f,%.4f pos=%.2f,%.2f,%.2f",pass,(unsigned long long)(at+i-image),p[0],p[1],p[2],p[4],p[5],p[6],p[8],p[9],p[10],p[12],p[13],p[14]);
   ++found;
  }
  Sleep(0);
 }
 Log("Camera object scan pass=%u found=%u",pass,found);
}
DWORD WINAPI Worker(void*){
 SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
 // Scan only after a stretch of real world rendering, not on the main menu.
 for(unsigned stable=0;stable<15;){Sleep(1000);stable=HasRecentDLSSInput()?stable+1:0;}
 std::vector<Hit> hits;
 for(unsigned pass=0;pass<3;++pass){
  Log("Camera scan pass %u started",pass+1);
  Scan(hits);Report(hits);
  if(pass==0)DumpContext(hits);
  ScanCameraObjects(pass+1);
  Sleep(5000);
 }
 Log("Camera scan finished");
 return 0;
}
}
void StartCameraScan(){
 HANDLE thread=CreateThread(nullptr,0,Worker,nullptr,0,nullptr);
 if(thread)CloseHandle(thread);
}
}
