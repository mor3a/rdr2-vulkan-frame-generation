// Diagnostic only (INI FrameProbe=1): compares what DLSS-G actually receives. Small copies of the
// DLSS output, the tagged final colour and the motion vectors are read back per frame, then the
// log reports which frame the colour matches and how far the picture really moved.
#include "frame_probe.h"
#include "vkhooks.h"
#include "log.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace fgvk { namespace {
constexpr uint32_t W=96,H=54,Cells=W*H,SlotCount=48,MaxReports=80,TileX=12,TileY=6,TileCells=8;
constexpr uint32_t ReadDelay=8;
#define PROBE_FUNCTIONS(X) X(CreateBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(BindBufferMemory) X(MapMemory) X(CreateImage) X(GetImageMemoryRequirements) X(BindImageMemory) X(CmdPipelineBarrier) X(CmdBlitImage) X(CmdCopyImageToBuffer)
struct Functions {
#define FIELD(n) PFN_vk##n n{};
PROBE_FUNCTIONS(FIELD)
#undef FIELD
} vk;
struct Slot {VkImage image{};VkBuffer buffer{};void* mapped{};VkFormat format{};FrameProbeKind kind{};VkCommandBuffer cmd{};uint32_t token=0;ULONGLONG used=0;bool busy=false;};
struct Frame {std::vector<float> output,colour,mx,my;double mvx=0,mvy=0;bool haveMv=false;};
double tileError[TileY][TileX]{},tileMotion[TileY][TileX]{};unsigned tileCount[TileY][TileX]{},tileSkipped[TileY][TileX]{};
std::mutex mutex;Slot slots[SlotCount];std::map<uint32_t,Frame> frames;
bool initialized=false,failed=false;uint32_t reports=0,analyzed=0,mvW=1,mvH=1,colourW=1,colourH=1;
unsigned lagVotes[3]{},zeroMotion=0;double ratioSum=0;unsigned ratioCount=0,forward=0,backward=0;

uint32_t MemoryType(uint32_t bits,VkMemoryPropertyFlags flags){
 auto get=(PFN_vkGetPhysicalDeviceMemoryProperties)LoaderFn("vkGetPhysicalDeviceMemoryProperties");if(!get)return UINT32_MAX;
 VkPhysicalDeviceMemoryProperties memory{};get(gPhysicalDevice,&memory);
 for(uint32_t i=0;i<memory.memoryTypeCount;++i)if((bits&(1u<<i)) && (memory.memoryTypes[i].propertyFlags&flags)==flags)return i;
 return UINT32_MAX;
}
bool Create(Slot& s,VkFormat format){
 VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};ci.imageType=VK_IMAGE_TYPE_2D;ci.format=format;ci.extent={W,H,1};ci.mipLevels=ci.arrayLayers=1;ci.samples=VK_SAMPLE_COUNT_1_BIT;ci.tiling=VK_IMAGE_TILING_OPTIMAL;ci.usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
 if(vk.CreateImage(gDevice,&ci,nullptr,&s.image)!=VK_SUCCESS)return false;
 VkMemoryRequirements req{};vk.GetImageMemoryRequirements(gDevice,s.image,&req);
 VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=req.size;ai.memoryTypeIndex=MemoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
 VkDeviceMemory image{};if(ai.memoryTypeIndex==UINT32_MAX || vk.AllocateMemory(gDevice,&ai,nullptr,&image)!=VK_SUCCESS || vk.BindImageMemory(gDevice,s.image,image,0)!=VK_SUCCESS)return false;
 VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=Cells*4;bi.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT;bi.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
 if(vk.CreateBuffer(gDevice,&bi,nullptr,&s.buffer)!=VK_SUCCESS)return false;
 vk.GetBufferMemoryRequirements(gDevice,s.buffer,&req);ai.allocationSize=req.size;ai.memoryTypeIndex=MemoryType(req.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
 VkDeviceMemory buffer{};if(ai.memoryTypeIndex==UINT32_MAX || vk.AllocateMemory(gDevice,&ai,nullptr,&buffer)!=VK_SUCCESS || vk.BindBufferMemory(gDevice,s.buffer,buffer,0)!=VK_SUCCESS)return false;
 s.format=format;return vk.MapMemory(gDevice,buffer,0,VK_WHOLE_SIZE,0,&s.mapped)==VK_SUCCESS;
}
bool Init(){
 if(initialized)return true;if(failed)return false;failed=true;
#define LOAD(n) vk.n=(PFN_vk##n)DeviceFn("vk" #n);if(!vk.n)return false;
PROBE_FUNCTIONS(LOAD)
#undef LOAD
 for(uint32_t i=0;i<SlotCount;++i)if(!Create(slots[i],i%3==2?VK_FORMAT_R16G16_SFLOAT:VK_FORMAT_R8G8B8A8_UNORM))return false;
 failed=false;initialized=true;Log("Frame probe armed: %ux%u, %u slots",W,H,SlotCount);return true;
}
float Half(uint16_t h){uint32_t sign=uint32_t(h&0x8000)<<16,exponent=(h>>10)&31,mantissa=h&1023,bits;
 if(exponent==0){if(!mantissa)return 0.f;int e=-14;while(!(mantissa&1024)){mantissa<<=1;--e;}bits=sign|uint32_t(e+127)<<23|(mantissa&1023)<<13;}
 else if(exponent==31)return 0.f;else bits=sign|(exponent+112)<<23|mantissa<<13;
 float f;memcpy(&f,&bits,4);return f;
}
void Collect(Slot& s){
 Frame& f=frames[s.token];const auto* p=static_cast<const uint8_t*>(s.mapped);
 if(s.kind==FrameProbeKind::Motion){
  double x=0,y=0;unsigned n=0;f.mx.assign(Cells,0.f);f.my.assign(Cells,0.f);
  for(uint32_t i=0;i<Cells;++i){const auto* v=reinterpret_cast<const uint16_t*>(p+i*4);const float a=Half(v[0]),b=Half(v[1]);if(std::fabs(a)<4000.f && std::fabs(b)<4000.f){x+=a;y+=b;++n;f.mx[i]=a;f.my[i]=b;}}
  if(n){f.mvx=x/n;f.mvy=y/n;f.haveMv=true;}
  return;
 }
 auto& out=s.kind==FrameProbeKind::Output?f.output:f.colour;out.resize(Cells);
 for(uint32_t i=0;i<Cells;++i)out[i]=.2126f*p[i*4]+.7152f*p[i*4+1]+.0722f*p[i*4+2];
}
double Correlate(const std::vector<float>& a,const std::vector<float>& b,int dx,int dy){
 double sa=0,sb=0,saa=0,sbb=0,sab=0;unsigned n=0;
 for(int y=6;y<int(H)-6;++y)for(int x=10;x<int(W)-10;++x){
  const double u=a[y*W+x],v=b[(y+dy)*W+(x+dx)];sa+=u;sb+=v;saa+=u*u;sbb+=v*v;sab+=u*v;++n;
 }
 const double ca=saa-sa*sa/n,cb=sbb-sb*sb/n;if(ca<=1e-6 || cb<=1e-6)return 0;
 return (sab-sa*sb/n)/std::sqrt(ca*cb);
}
void BestShift(const std::vector<float>& a,const std::vector<float>& b,int& bx,int& by,double& best){
 best=-2;for(int dy=-5;dy<=5;++dy)for(int dx=-9;dx<=9;++dx){const double c=Correlate(a,b,dx,dy);if(c>best){best=c;bx=dx;by=dy;}}
}
// Mean motion can agree while a region is wrong. Each tile is matched on its own and
// compared with the vectors inside it; flat tiles such as open sky give no usable match.
void AnalyzeTiles(const Frame& f,const Frame& prev,double cellX,double cellY){
 for(uint32_t ty=0;ty<TileY;++ty)for(uint32_t tx=0;tx<TileX;++tx){
  const int ox=int(tx*TileCells),oy=int(ty*TileCells)+3;double sum=0,squares=0,mx=0,my=0;
  for(int y=0;y<int(TileCells);++y)for(int x=0;x<int(TileCells);++x){const uint32_t i=(oy+y)*W+ox+x;const double v=f.colour[i];sum+=v;squares+=v*v;mx+=f.mx[i];my+=f.my[i];}
  const double n=TileCells*TileCells,variance=squares/n-(sum/n)*(sum/n);
  if(variance<16.){++tileSkipped[ty][tx];continue;}
  double best=-2;int bx=0,by=0;
  for(int dy=-5;dy<=5;++dy)for(int dx=-9;dx<=9;++dx){
   if(ox+dx<0 || oy+dy<0 || ox+dx+int(TileCells)>int(W) || oy+dy+int(TileCells)>int(H))continue;
   double sa=0,sb=0,saa=0,sbb=0,sab=0;
   for(int y=0;y<int(TileCells);++y)for(int x=0;x<int(TileCells);++x){const double u=f.colour[(oy+y)*W+ox+x],v=prev.colour[(oy+y+dy)*W+ox+x+dx];sa+=u;sb+=v;saa+=u*u;sbb+=v*v;sab+=u*v;}
   const double ca=saa-sa*sa/n,cb=sbb-sb*sb/n;if(ca<=1e-6||cb<=1e-6)continue;
   const double c=(sab-sa*sb/n)/std::sqrt(ca*cb);if(c>best){best=c;bx=dx;by=dy;}
  }
  if(best<.55){++tileSkipped[ty][tx];continue;}
  const double vx=mx/n*colourW/mvW,vy=my/n*colourH/mvH;
  tileError[ty][tx]+=std::hypot(vx-bx*cellX,vy-by*cellY);tileMotion[ty][tx]+=std::hypot(vx,vy);++tileCount[ty][tx];
 }
}
void ReportTiles(){
 Log("Frame probe tiles: mean vector error in px, then mean vector length, then matched/unusable");
 char text[260];
 for(uint32_t ty=0;ty<TileY;++ty){int n=0;for(uint32_t tx=0;tx<TileX;++tx)n+=snprintf(text+n,sizeof(text)-n,"%5.0f",tileCount[ty][tx]?tileError[ty][tx]/tileCount[ty][tx]:-1.);Log(" err %s",text);}
 for(uint32_t ty=0;ty<TileY;++ty){int n=0;for(uint32_t tx=0;tx<TileX;++tx)n+=snprintf(text+n,sizeof(text)-n,"%5.0f",tileCount[ty][tx]?tileMotion[ty][tx]/tileCount[ty][tx]:-1.);Log(" len %s",text);}
 for(uint32_t ty=0;ty<TileY;++ty){int n=0;for(uint32_t tx=0;tx<TileX;++tx)n+=snprintf(text+n,sizeof(text)-n,"%3u/%-3u",tileCount[ty][tx],tileSkipped[ty][tx]);Log(" use %s",text);}
}
void Analyze(uint32_t t){ auto c=frames.find(t),p=frames.find(t-1),n=frames.find(t+1);
 if(c==frames.end()||p==frames.end()||n==frames.end())return;
 const auto& f=c->second;if(f.colour.size()!=Cells||f.output.size()!=Cells||p->second.colour.size()!=Cells||p->second.output.size()!=Cells||n->second.output.size()!=Cells||n->second.colour.size()!=Cells||!f.haveMv)return;
 const double cellX=double(colourW)/W,cellY=double(colourH)/H;
 const double mvX=f.mvx*colourW/mvW,mvY=f.mvy*colourH/mvH;
 if(std::hypot(mvX,mvY)<cellX*.75){++zeroMotion;return;}
 const double lag[3]={Correlate(f.colour,p->second.output,0,0),Correlate(f.colour,f.output,0,0),Correlate(f.colour,n->second.output,0,0)};
 unsigned vote=0;for(unsigned i=1;i<3;++i)if(lag[i]>lag[vote])vote=i;++lagVotes[vote];
 int px=0,py=0,nx=0,ny=0;double pb=0,nb=0;BestShift(f.colour,p->second.colour,px,py,pb);BestShift(f.colour,n->second.colour,nx,ny,nb);
 const double seenX=px*cellX,seenY=py*cellY,seen=std::hypot(seenX,seenY),mv=std::hypot(mvX,mvY);
 if(f.mx.size()==Cells && mv>=60.)AnalyzeTiles(f,p->second,cellX,cellY);
 if(seen>=cellX){const double dot=(mvX*seenX+mvY*seenY)/(mv*seen);if(dot>0)++forward;else ++backward;ratioSum+=mv/seen;++ratioCount;}
 if(reports<MaxReports){++reports;Log("Frame probe t=%u colourVsOutput prev=%.3f same=%.3f next=%.3f mv=%.1f,%.1f seenToPrev=%.1f,%.1f(%.2f) seenToNext=%.1f,%.1f(%.2f)",t,lag[0],lag[1],lag[2],mvX,mvY,seenX,seenY,pb,nx*cellX,ny*cellY,nb);}
 if(reports%20==0 || reports==MaxReports)ReportTiles();
 if(reports==MaxReports){++reports;Log("Frame probe summary: colour matches output prev=%u same=%u next=%u; motion agrees=%u opposes=%u meanMvOverSeen=%.3f stillFrames=%u",lagVotes[0],lagVotes[1],lagVotes[2],forward,backward,ratioCount?ratioSum/ratioCount:0.,zeroMotion);}
}
}
void FrameProbeRecord(VkCommandBuffer cmd,FrameProbeKind kind,VkImage source,VkImageLayout layout,uint32_t x,uint32_t y,uint32_t w,uint32_t h,uint32_t token){
 if(!cmd||!source||!w||!h||reports>MaxReports)return;
 std::lock_guard<std::mutex> lock(mutex);if(!Init())return;
 const bool motion=kind==FrameProbeKind::Motion;
 Slot* s=nullptr;for(uint32_t i=0;i<SlotCount;++i){auto& c=slots[i];if(!c.busy && (c.format==VK_FORMAT_R16G16_SFLOAT)==motion){s=&c;break;}}
 if(!s)return;
 if(kind==FrameProbeKind::Motion){mvW=w;mvH=h;}else if(kind==FrameProbeKind::Colour){colourW=w;colourH=h;}
 VkImageMemoryBarrier b[2]{};for(auto& t:b){t.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;t.srcQueueFamilyIndex=t.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;t.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};}
 b[0].image=source;b[0].oldLayout=layout;b[0].newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;b[0].srcAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;b[0].dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
 b[1].image=s->image;b[1].oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b[1].newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;b[1].dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
 vk.CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,2,b);
 VkImageBlit blit{};blit.srcSubresource=blit.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
 blit.srcOffsets[0]={int32_t(x),int32_t(y),0};blit.srcOffsets[1]={int32_t(x+w),int32_t(y+h),1};blit.dstOffsets[1]={int32_t(W),int32_t(H),1};
 vk.CmdBlitImage(cmd,source,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,s->image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&blit,VK_FILTER_LINEAR);
 b[0].oldLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;b[0].newLayout=layout;b[0].srcAccessMask=VK_ACCESS_TRANSFER_READ_BIT;b[0].dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
 b[1].oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;b[1].newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;b[1].srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b[1].dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
 vk.CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,2,b);
 VkBufferImageCopy region{};region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};region.imageExtent={W,H,1};
 vk.CmdCopyImageToBuffer(cmd,s->image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,s->buffer,1,&region);
 s->kind=kind;s->cmd=cmd;s->token=token;s->used=GetTickCount64();s->busy=true;
}
void FrameProbeSubmitted(uint32_t count,const VkCommandBuffer* commands,uint32_t token){
 if(!token || !count || !commands || !initialized)return;std::lock_guard<std::mutex> lock(mutex);
 for(auto& s:slots)if(s.busy && !s.token)for(uint32_t i=0;i<count;++i)if(commands[i]==s.cmd){s.token=token;break;}
}
void FrameProbeTick(uint32_t token){
 if(!initialized || reports>MaxReports)return;std::lock_guard<std::mutex> lock(mutex);
 const ULONGLONG now=GetTickCount64();
 for(auto& s:slots){if(!s.busy)continue;
  if(s.token && s.token+ReadDelay<=token){Collect(s);s.busy=false;}
  else if(!s.token && now-s.used>3000)s.busy=false;
 }
 // Spaced out so the correlation search stays off most presents.
 if(token>ReadDelay+2){const uint32_t t=token-ReadDelay-2;if(t>=analyzed+12){analyzed=t;Analyze(t);}}
 while(frames.size()>24)frames.erase(frames.begin());
}
}
