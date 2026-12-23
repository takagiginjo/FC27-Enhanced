#define NOMINMAX
#include <windows.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <string>
#include <d3dcompiler.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstring>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstdint>
using namespace reshade::api;
extern "C" __declspec(dllexport) const char *NAME="FC27 Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Experimental scene-difference HUD protection and native settings";
static std::mutex mx;
static FILE* legion_log=nullptr;
#include <atomic>
#include <cctype>
static std::atomic<bool> armed{false};
static std::mutex traceLock;
static std::unordered_map<uint64_t,uint64_t> hashes;

// Native settings: opt-in, version- and reflection-gated, incremental scan.
// No writes to the process image, no executable changes, no external process access.
namespace fb {
static constexpr uintptr_t modeEntry=0xec0f6c0, boolType=0xc137e20, floatType=0xc137e78;
static constexpr uintptr_t objectTypeA=0xaed3ca0, objectTypeB=0xaed3c70;
static constexpr uint32_t objectSize=0x2e8, modeOffset=0xcc;
static constexpr uint32_t knownTimestamp=0x6aebfed2;
struct Field { uintptr_t entry,type; uint32_t off; std::string name; };
struct Sharp { uint32_t off; unsigned bytes; };
struct Changed {uint32_t off, original, written; unsigned bytes;};
struct Object { uintptr_t at,type; std::vector<Changed> changed; };
static uintptr_t base=0, imageEnd=0, cursor=0, limit=0;
static uint64_t scanned=0;
static bool layoutOk=false, scanning=false;
static uint32_t finalPost=~0u,sky=~0u,distortion=~0u;
static std::vector<uint32_t> flags,floats;
static std::vector<Sharp> sharpFields;
static std::vector<Object> objects;
static std::vector<unsigned char> bytes(1024*1024);
static std::string status="Native settings not scanned";
static bool read(uintptr_t at,void* dst,size_t n) {
 SIZE_T got=0;
 return ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<const void*>(at),dst,n,&got)&&got==n;
}
template<class T> static bool readAt(uintptr_t at,T& x){return read(at,&x,sizeof(x));}
static bool imageSpan(uintptr_t p,size_t n){return p>=base&&p<imageEnd&&n<=imageEnd-p;}
static std::string nameAt(uintptr_t p) {
 if(!imageSpan(p,1))return {};
 char s[96]{};const size_t n=imageEnd-p<sizeof(s)-1?imageEnd-p:sizeof(s)-1;
 if(!read(p,s,n))return {};
 size_t i=0;for(;i<n&&s[i];++i)if((unsigned char)s[i]<32||(unsigned char)s[i]>126)return {};
 return i>=2&&i<n?std::string(s,i):std::string{};
}
static bool fieldAt(uintptr_t p,Field& f,uint32_t maxOff) {
 struct Raw{uintptr_t name,hash;uint32_t off,pad;uintptr_t type;};
 static_assert(sizeof(Raw)==32,"reflection record");
 Raw x{};if(!imageSpan(p,sizeof(x))||!readAt(p,x)||!imageSpan(x.type,1)||x.off>=maxOff)return false;
 auto n=nameAt(x.name);if(n.empty())return false;f={p,x.type,x.off,n};return true;
}
static bool pe() {
 base=reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
 IMAGE_DOS_HEADER dos{};IMAGE_NT_HEADERS64 nt{};
 if(!base||!readAt(base,dos)||dos.e_magic!=IMAGE_DOS_SIGNATURE||dos.e_lfanew<=0||
 !readAt(base+dos.e_lfanew,nt)||nt.Signature!=IMAGE_NT_SIGNATURE||nt.OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC)return false;
 imageEnd=base+nt.OptionalHeader.SizeOfImage;
 if(legion_log){fprintf(legion_log,"FB_IMAGE timestamp=%08x expected=%08x size=%x\n",nt.FileHeader.TimeDateStamp,knownTimestamp,nt.OptionalHeader.SizeOfImage);fflush(legion_log);}
 // The external switch's version and v0.11's reflection fingerprint must agree.
 return nt.FileHeader.TimeDateStamp==knownTimestamp&&imageSpan(base+modeEntry,32)&&imageSpan(base+objectTypeA,8)&&imageSpan(base+objectTypeB,8);
}
static std::vector<Field> group(uintptr_t entry,uint32_t maxOff) {
 uintptr_t head=entry;Field f{};
 if(!fieldAt(entry,f,maxOff))return {};
 for(unsigned i=0;i<511&&head>=base+32&&fieldAt(head-32,f,maxOff);++i)head-=32;
 std::vector<Field> out;
 for(unsigned i=0;i<512&&fieldAt(head+32*i,f,maxOff);++i)out.push_back(f);
 return out;
}
static void pushUnique(std::vector<uint32_t>& v,uint32_t x){for(auto a:v)if(a==x)return;v.push_back(x);}
static bool resolve() {
 layoutOk=false;flags.clear();floats.clear();sharpFields.clear();finalPost=sky=distortion=~0u;
 if(!pe()){status="Build fingerprint mismatch: native writes locked";return false;}
 Field anchor{};
 if(!fieldAt(base+modeEntry,anchor,objectSize)||anchor.name!="TemporalUpsampleMode"||anchor.off!=modeOffset||anchor.type!=base+0xc21bcd8){status="DLSS field fingerprint mismatch: locked";return false;}
 auto fs=group(anchor.entry,objectSize);
 unsigned finalCount=0,skyCount=0,distortionCount=0,modeCount=0;
 for(const auto& f:fs){
  if(f.type==base+boolType){
   pushUnique(flags,f.off);
   if(f.name=="FinalPostEnable"){finalPost=f.off;++finalCount;}
   if(f.name=="SkyRenderEnable"){sky=f.off;++skyCount;}
   if(f.name=="DistortionEnable"){distortion=f.off;++distortionCount;}
  }
  if(f.type==base+floatType&&f.off+4<=objectSize)pushUnique(floats,f.off);
  if(f.name=="TemporalUpsampleMode"&&f.off==modeOffset)++modeCount;
  // Only fields proven to belong to this exact live settings layout are eligible.
  if((f.name=="TemporalAAPostSharpeningAmount"||f.name=="TemporalAAMotionSharpeningFactor"||f.name=="PostSharpeningAmount")&&f.type==base+floatType&&f.off+4<=objectSize)
   sharpFields.push_back({f.off,4});
  if(f.name=="TemporalAAHistorySharpeningEnable"&&f.type==base+boolType)sharpFields.push_back({f.off,1});
 }
 layoutOk=modeCount==1&&finalCount==1&&skyCount==1&&distortionCount==1&&flags.size()>=100&&floats.size()>=25&&fs.size()>=200&&fs.size()<=320;
 if(legion_log){
  fprintf(legion_log,"FB_LAYOUT fields=%zu flags=%zu floats=%zu FinalPost=0x%x Sky=0x%x Distortion=0x%x validated=%u sharpFields=%zu\n",fs.size(),flags.size(),floats.size(),finalPost,sky,distortion,unsigned(layoutOk),sharpFields.size());
  for(const auto& f:fs)fprintf(legion_log,"FB_FIELD %s off=%x type=%llx entry=%llx\n",f.name.c_str(),f.off,(unsigned long long)(f.type-base),(unsigned long long)(f.entry-base));
  fflush(legion_log);
 }
 if(!layoutOk){status="Main-view reflection layout not validated: locked";return false;}
 return true;
}
static bool knownMode(uint32_t u){return u<=5||(u>=0x400&&u<=0x406)||(u>=0x800&&u<=0x806);}
static bool valid(uintptr_t p,uintptr_t expected,uint32_t& up) {
 if(!layoutOk||!p||p%8)return false;
 unsigned char b[objectSize]{};
 if(!read(p,b,sizeof(b)))return false;
 uintptr_t type=0;memcpy(&type,b,8);if(type!=expected||(type!=base+objectTypeA&&type!=base+objectTypeB))return false;
 if(b[finalPost]!=1||b[sky]!=1||b[distortion]!=1)return false;
 memcpy(&up,b+modeOffset,4);if(!knownMode(up))return false;
 for(auto off:flags)if(b[off]>1)return false;
 for(auto off:floats){float f;memcpy(&f,b+off,4);if(!std::isfinite(f)||std::fabs(f)>1e9f)return false;}
 return true;
}
static bool writable(uintptr_t p,size_t n){
 MEMORY_BASIC_INFORMATION m{};if(!VirtualQuery(reinterpret_cast<void*>(p),&m,sizeof(m)))return false;
 uintptr_t end=(uintptr_t)m.BaseAddress+m.RegionSize;DWORD access=m.Protect&0xff;
 return m.Type==MEM_PRIVATE&&m.State==MEM_COMMIT&&!(m.Protect&PAGE_GUARD)&&(access==PAGE_READWRITE||access==PAGE_WRITECOPY)&&p<end&&n<=end-p;
}
static bool noExternal(){return FindWindowW(nullptr,L"FC 27 DLSS Switch")==nullptr;}
static void start(){
 if(!resolve())return;
 // Keep originals for any previous live objects, but drop stale ones.
 for(auto i=objects.begin();i!=objects.end();){uint32_t u=0;if(!valid(i->at,i->type,u))i=objects.erase(i);else ++i;}
 SYSTEM_INFO si{};GetSystemInfo(&si);cursor=(uintptr_t)si.lpMinimumApplicationAddress;limit=(uintptr_t)si.lpMaximumApplicationAddress;
 scanned=0;scanning=true;status="Scanning live main-view settings incrementally";
}
static void tick() {
 if(!scanning)return;
 const ULONGLONG deadline=GetTickCount64()+2;
 unsigned chunks=0,regions=0;
 while(cursor<limit&&chunks<3&&regions<64&&GetTickCount64()<=deadline){
  MEMORY_BASIC_INFORMATION m{};
  if(!VirtualQuery(reinterpret_cast<void*>(cursor),&m,sizeof(m))){scanning=false;break;}
  ++regions;
  const uintptr_t end=(uintptr_t)m.BaseAddress+m.RegionSize;
  if(end<=cursor){scanning=false;break;}
  const DWORD protection=m.Protect&0xff;
  if(m.State!=MEM_COMMIT||m.Type!=MEM_PRIVATE||(m.Protect&PAGE_GUARD)||(protection!=PAGE_READWRITE&&protection!=PAGE_WRITECOPY)){cursor=end;continue;}
  size_t n=end-cursor;if(n>bytes.size())n=bytes.size();
  if(read(cursor,bytes.data(),n)){
   scanned+=n;
   for(size_t j=0;j+8<=n;j+=8){
    uintptr_t t;memcpy(&t,bytes.data()+j,8);
    if(t!=base+objectTypeA&&t!=base+objectTypeB)continue;
    uintptr_t p=cursor+j;uint32_t up=0;
    if(!valid(p,t,up))continue;
    bool duplicate=false;for(auto& o:objects)if(o.at==p){duplicate=true;break;}
    if(duplicate)continue;
    if(objects.size()>=64){scanning=false;break;}
    objects.push_back({p,t,{}});
    if(legion_log)fprintf(legion_log,"FB_LIVE object=%llx typeRVA=%llx mode=0x%x main-view validated\n",(unsigned long long)p,(unsigned long long)(t-base),up);
   }
  }
  cursor+=n;++chunks;
  if(!scanning)break;
 }
 if(cursor>=limit||!scanning){scanning=false;status=objects.empty()?"Scan finished: no validated objects":"Scan finished: choose native mode";if(legion_log){fprintf(legion_log,"FB_SCAN_DONE candidates=%zu bytes=%llu\n",objects.size(),(unsigned long long)scanned);fflush(legion_log);}}
}
static bool set(Object& o,uint32_t off,unsigned n,uint32_t desired) {
 if((n!=1&&n!=4)||off<8||off+n>objectSize)return false;
 uint32_t mode=0,old=0;
 if(!valid(o.at,o.type,mode)||!writable(o.at+off,n)||!read(o.at+off,&old,n))return false;
 if(old==desired)return false;
 // Never change flags or floats not validated by the discovered owner layout.
 auto changed=std::find_if(o.changed.begin(),o.changed.end(),[&](const Changed& c){return c.off==off;});
 if(changed!=o.changed.end()&&changed->written!=old)return false;
 if(changed==o.changed.end()&&o.changed.size()>=16)return false;
 uint32_t again=0;if(!read(o.at+off,&again,n)||again!=old)return false;
 SIZE_T done=0;
 if(!WriteProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(o.at+off),&desired,n,&done)||done!=n)return false;
 if(changed==o.changed.end())o.changed.push_back({off,old,desired,n});else changed->written=desired;
 if(legion_log)fprintf(legion_log,"FB_WRITE object=%llx field=0x%x bytes=%u old=%08x new=%08x\n",(unsigned long long)o.at,off,n,old,desired);
 return true;
}
static void forceBlur(unsigned value){
 Field f{};auto image=(uintptr_t)GetModuleHandleW(nullptr);
 if(!layoutOk||!noExternal()||!fieldAt(image+0xec0ebc0,f,objectSize)||f.name!="MotionBlurForceOn"||f.off!=0x2b8||f.type!=image+0xc137e20){status="Force blur locked";return;}
 unsigned n=0;for(auto&o:objects)n+=set(o,f.off,1,value);status="Force blur writes: "+std::to_string(n);
}
static void motion(int samples,float scale,int debug){
 if(!layoutOk||!noExternal()){status="Scan settings and close external switch first";return;}
 const auto image=(uintptr_t)GetModuleHandleW(nullptr);
 auto check=[&](uintptr_t r,const char* name,unsigned off,uintptr_t t){Field f{};return fieldAt(image+r,f,objectSize)&&f.name==name&&f.off==off&&f.type==image+t;};
 if(!check(0xec0eba0,"MotionBlurEnable",0x2a8,0xc137e20)||!check(0xec0ebe0,"MotionBlurScale",0x1f8,0xc137e78)||!check(0xec0ed20,"MotionBlurMaxSampleCount",0x110,0xc137e00)||!check(0xec0f3a0,"DrawDebugVelocityBuffer",0x234,0xc137e20)){status="Motion layout mismatch";return;}
 unsigned n=0,bits=0;memcpy(&bits,&scale,4);
 for(auto& o:objects){uint32_t u=0;if(!valid(o.at,o.type,u))continue;
 if(debug>=0)n+=set(o,0x234,1,unsigned(debug));
 else{n+=set(o,0x110,4,unsigned(samples));n+=set(o,0x1f8,4,bits);n+=set(o,0x2a8,1,scale>0.f?1u:0u);}}
 status="Motion lab: "+std::to_string(n)+" field writes; verify visually";
}
static void mode(uint32_t u) {
 if(!layoutOk||!noExternal()){status="Native mode locked: close external DLSS Switch first";return;}
 if(u!=0x400&&u!=0x401&&u!=0x402&&u!=0x403&&u!=0x406)return;
 unsigned changed=0,live=0;
 for(auto& o:objects){uint32_t up=0;if(valid(o.at,o.type,up)){++live;if(set(o,modeOffset,4,u))++changed;}}
 status="Mode requested: "+std::to_string(changed)+" changed / "+std::to_string(live)+" validated. Verify output; rescan after view changes.";
 if(legion_log){fprintf(legion_log,"FB_MODE request=0x%x changed=%u validated=%u\n",u,changed,live);fflush(legion_log);}
}
static void sharpen() {
 if(!layoutOk||sharpFields.empty()||!noExternal()){status="Sharpening owner not validated; no writes";return;}
 unsigned count=0;for(auto& o:objects)for(const auto& s:sharpFields)if(set(o,s.off,s.bytes,0))++count;
 status="Requested native sharpening zero: "+std::to_string(count)+" fields changed (verify visually)";
 if(legion_log)fflush(legion_log);
}
static void restore(){
 if(!noExternal()){status="Close external switch before restoring native values";return;}
 unsigned restored=0,skipped=0;
 for(auto& o:objects){
  for(auto i=o.changed.begin();i!=o.changed.end();){
   uint32_t up=0,current=0;SIZE_T n=0;
   if(valid(o.at,o.type,up)&&writable(o.at+i->off,i->bytes)&&read(o.at+i->off,&current,i->bytes)&&current==i->written&&WriteProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(o.at+i->off),&i->original,i->bytes,&n)&&n==i->bytes){
    ++restored;i=o.changed.erase(i);
   }else{++skipped;++i;}
  }
 }
 status="Restored "+std::to_string(restored)+" values, skipped "+std::to_string(skipped)+" stale/changed values";
 if(legion_log){fprintf(legion_log,"FB_RESTORE restored=%u skipped=%u\n",restored,skipped);fflush(legion_log);}
}
// The v0.11 sharpening offsets exceed WorldRenderSettings size. Dump the
// containing record group and static owner references, never treat them as heap addresses.
static uintptr_t sharpHead=0,sharpTail=0,ownerCursor=0;static bool ownerScanning=false;static unsigned ownerHits=0;
static void startOwners(){
 if(!pe()){status="Sharpening fingerprint mismatch";return;}
 Field f{};if(!fieldAt(base+0xec15980,f,0x10000)||f.name!="TemporalAAPostSharpeningAmount"||f.off!=0x51c){status="Sharpening field fingerprint mismatch";return;}
 auto g=group(f.entry,0x10000);
 if(g.empty()){status="No sharpening field group";return;}
 sharpHead=g.front().entry;sharpTail=g.back().entry+32;
 if(legion_log){fprintf(legion_log,"SHARP_OWNER_GROUP head=%llx tail=%llx records=%zu\n",(unsigned long long)(sharpHead-base),(unsigned long long)(sharpTail-base),g.size());for(const auto& x:g)fprintf(legion_log,"SHARP_GROUP_FIELD %s off=%x typeRVA=%llx rec=%llx\n",x.name.c_str(),x.off,(unsigned long long)(x.type-base),(unsigned long long)(x.entry-base));fflush(legion_log);}
 ownerCursor=base;ownerHits=0;ownerScanning=true;status="Resolving native sharpening owner (read-only)";
}
static void ownerTick(){
 if(!ownerScanning)return;
 unsigned chunks=0,regions=0;const auto deadline=GetTickCount64()+2;
 while(ownerCursor<imageEnd&&chunks<2&&regions<64&&GetTickCount64()<=deadline){
  MEMORY_BASIC_INFORMATION m{};if(!VirtualQuery((void*)ownerCursor,&m,sizeof(m))){ownerScanning=false;break;}
  ++regions;uintptr_t end=(uintptr_t)m.BaseAddress+m.RegionSize;if(end>imageEnd)end=imageEnd;if(end<=ownerCursor){ownerScanning=false;break;}
  DWORD p=m.Protect&0xff;
  if(m.State!=MEM_COMMIT||(m.Protect&PAGE_GUARD)||(p!=PAGE_READWRITE&&p!=PAGE_READONLY&&p!=PAGE_WRITECOPY)){ownerCursor=end;continue;}
  size_t n=end-ownerCursor;if(n>bytes.size())n=bytes.size();
  if(read(ownerCursor,bytes.data(),n))for(size_t j=0;j+8<=n;j+=8){
   uintptr_t ptr=0;memcpy(&ptr,bytes.data()+j,8);if(ptr!=sharpHead&&ptr!=sharpTail&&ptr!=base+0xec15980)continue;
   auto at=ownerCursor+j;if(at>=sharpHead&&at<sharpTail)continue;
   if(++ownerHits>64){ownerScanning=false;break;}
   if(legion_log){
    fprintf(legion_log,"SHARP_OWNER_REF rva=%llx points=%llx\n",(unsigned long long)(at-base),(unsigned long long)(ptr-base));
    for(int k=-6;k<=6;++k){uintptr_t v=0;auto q=at+intptr_t(k)*8;if(imageSpan(q,8)&&readAt(q,v)){auto s=nameAt(v);fprintf(legion_log," SHARP_OWNER_NEAR %+d raw=%llx imageRVA=%llx name=%s\n",k,(unsigned long long)v,(unsigned long long)(imageSpan(v,1)?v-base:0),s.c_str());}}
   }
  }
  ownerCursor+=n;++chunks;
  if(!ownerScanning)break;
 }
 if(ownerCursor>=imageEnd||!ownerScanning){ownerScanning=false;status="Sharpening owner trace ready; live object not assumed";if(legion_log){fprintf(legion_log,"SHARP_OWNER_DONE refs=%u\n",ownerHits);fflush(legion_log);}}
}
} // namespace fb

// HUD capture: no game PSO replacement, root signature changes, or descriptor tracking.
// Only snapshot a known swapchain target after a fullscreen draw, outside render passes.
// At presentation, compare the snapshot with final pixels and preserve changed pixels.
struct GraphicsSettings{
 float bloom=0,threshold=.75f,radius=6,ca=0;
 float vignette=0,exposure=0,contrast=1,saturation=1;
 float temperature=0,lighting=1,width=1920,height=1080;
 float hdr=0,pad0=.65f,pad1=.75f,pad2=1.5f;
 float hud=0,topZone=.15f,bottomZone=.14f,fade=.04f;
 float side=.35f,radar=.12f,radarHeight=.20f,preview=0;
 float hudDiff=.008f,sharpSuppression=0,edgeBlurPx=0,spare3=0;
};
static_assert(sizeof(GraphicsSettings)==28*sizeof(float),"HLSL constant layout");
static GraphicsSettings settings;
namespace lens {
using Microsoft::WRL::ComPtr;
static GraphicsSettings snapshot;
static std::mutex sync;
struct Arg{unsigned slot,offset;uint64_t table;std::vector<unsigned> values;};
struct Track{bool clean=false;uint64_t pso=0;uint64_t root=0;std::vector<Arg> args;
 bool record(uint64_t h){if(!h||args.size()>=128){clean=false;return false;}if(root!=h){root=h;args.clear();}return clean;}};
static std::unordered_map<command_list*,Track> tracks;
static void dirty(command_list*c,shader_stage st){if(unsigned(st)&unsigned(shader_stage::compute)){std::lock_guard<std::mutex> g(sync);tracks[c].clean=false;}}
static void constants(command_list*c,shader_stage st,pipeline_layout l,uint32_t slot,uint32_t off,uint32_t n,const void*v){
 if(!(unsigned(st)&unsigned(shader_stage::compute)))return;
 std::lock_guard<std::mutex> g(sync);auto&t=tracks[c];if(!v||!n||n>64||off>64-n){t.clean=false;return;}if(t.record(l.handle)){auto p=static_cast<const unsigned*>(v);t.args.push_back({slot,off,0,std::vector<unsigned>(p,p+n)});}
}
struct Cache{ComPtr<ID3D12RootSignature> root;ComPtr<ID3D12PipelineState> pipe;ComPtr<ID3D12Resource> src,dst;UINT64 capacity=0;std::vector<ComPtr<ID3D12Resource>> retired;bool tried=false;};
static std::unordered_map<device*,Cache> cache;
static void release(device*d){std::lock_guard<std::mutex> g(sync);cache.erase(d);}
static const char code[]=R"CS(
ByteAddressBuffer src:register(t0);
RWByteAddressBuffer dst:register(u0);
cbuffer C:register(b0){float4 a,b,c,d,e,f,g;uint pitch,kind;}
uint addr(int2 p){p=clamp(p,int2(0,0),int2(c.zw)-1);return p.y*pitch+p.x*(kind==2?8:4);}
float4 readpx(int2 p){
 uint v=src.Load(addr(p));
 if(kind==2){uint w=src.Load(addr(p)+4);return f16tof32(uint4(v&65535,v>>16,w&65535,w>>16));}
 if(kind==3)return float4(f16tof32(uint3((v&2047)<<4,((v>>11)&2047)<<4,(v>>22)<<5)),1);
 if(kind==1)return float4(v&1023,(v>>10)&1023,(v>>20)&1023,v>>30)/float4(1023,1023,1023,3);
 return float4(v&255,(v>>8)&255,(v>>16)&255,v>>24)/255.;
}
float3 avg4(int2 p,int r){int2 q=int2(r,0);return (readpx(p+q).rgb+readpx(p-q).rgb+readpx(p+q.yx).rgb+readpx(p-q.yx).rgb)*.25;}
[numthreads(8,8,1)]void main(uint3 tid:SV_DispatchThreadID){
 int2 p=tid.xy;if(any(p>=int2(c.zw)))return;
 float2 uv=(p+.5)/c.zw,xy=uv*2-1;float rad=length(xy)*.707107;
 float4 orig=readpx(p);float3 col=orig.rgb;
 if(a.w>0){float2 delta=xy*min(d.w,a.w*3*smoothstep(d.y*.8,d.y*.8+max(.01,d.z*.7),rad));int2 off=int2(round(delta));col.r=readpx(p+off).r;col.b=readpx(p-off).b;}
 float blur=g.z*rad*rad;
 if(blur+g.y>0)col=lerp(col,avg4(p,max(1,(int)round(blur))),saturate(blur*.5+g.y*.6));
 if(a.x>0)col+=max(0,avg4(p,(int)a.z)-a.y)*a.x;
 col*=exp2(b.y)*c.y*float3(1+c.x*.12,1,1-c.x*.12);
 col=(col-.18)*b.z+.18;
 col=lerp(dot(col,float3(.2126,.7152,.0722)).xxx,col,b.w)*(1-b.x*rad*rad);
 if(e.x>.5){float edge=min(uv.x,1-uv.x);if((edge<f.x&&(uv.y<e.y||uv.y>1-e.z))||(abs(uv.x-.5)<f.y&&uv.y>1-f.z))col=orig.rgb;}
 float4 o=float4(max(col,0),orig.a);uint at=addr(p);
 if(kind==2){uint4 h=f32tof16(o);dst.Store2(at,uint2(h.x|(h.y<<16),h.z|(h.w<<16)));return;}
 if(kind==3){uint3 h=f32tof16(min(o.rgb,64512.));dst.Store(at,(h.x>>4)|((h.y>>4)<<11)|((h.z>>5)<<22));return;}
 uint4 q=uint4(round(saturate(o)*(kind==1?float4(1023,1023,1023,3):float4(255,255,255,255))));
 dst.Store(at,kind==1?q.x|(q.y<<10)|(q.z<<20)|(q.w<<30):q.x|(q.y<<8)|(q.z<<16)|(q.w<<24));
}
)CS";
static thread_local const char* reason="init";
static bool run(command_list*c,resource res,format fmt){
 reason="device";
 std::lock_guard<std::mutex> guard(sync);
 const auto&t=tracks[c];if(!t.clean){reason="compute_bound";return false;}if(!t.pso){reason="missing_pso";return false;}if(!t.clean||!t.pso||c->get_device()->get_api()!=device_api::d3d12)return false;
 auto cl=reinterpret_cast<ID3D12GraphicsCommandList*>(c->get_native());
 auto tex=reinterpret_cast<ID3D12Resource*>(res.handle);
 ComPtr<ID3D12Device> dev;if(FAILED(tex->GetDevice(IID_PPV_ARGS(&dev))))return false;
 auto td=tex->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT64 bytes=0;
 dev->GetCopyableFootprints(&td,0,1,0,&fp,nullptr,nullptr,&bytes);
 static unsigned logs=0;if(legion_log&&logs++<32)fprintf(legion_log,"FOOTPRINT %llux%u fmt=%u pitch=%u bytes=%llu root=%llx args=%zu\n",td.Width,td.Height,unsigned(td.Format),fp.Footprint.RowPitch,bytes,t.root,t.args.size());
 if(!bytes||bytes==~UINT64(0)||!fp.Footprint.RowPitch||fp.Footprint.Width!=td.Width||fp.Footprint.Height!=td.Height||fp.Footprint.Depth!=1||fp.Offset||fp.Footprint.RowPitch<td.Width*(fmt==format::r16g16b16a16_float?8u:4u)){reason="invalid_footprint";return false;}
 UINT64 cap=UINT64(fp.Footprint.RowPitch)*td.Height;if(bytes>cap||cap>128ull*1024*1024){reason="capacity";return false;}
 cap=(cap+65535)&~UINT64(65535);reason="resource_or_pipeline_init";
 auto&k=cache[c->get_device()];
 if(!k.tried){
 k.tried=true;D3D12_ROOT_PARAMETER rp[3]={};rp[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_SRV;rp[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_UAV;rp[2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;rp[2].Constants.Num32BitValues=30;
 D3D12_ROOT_SIGNATURE_DESC rd{};rd.NumParameters=3;rd.pParameters=rp;
 auto ser=reinterpret_cast<decltype(&D3D12SerializeRootSignature)>(GetProcAddress(GetModuleHandleW(L"d3d12.dll"),"D3D12SerializeRootSignature"));
 ComPtr<ID3DBlob> blob,cs,err;
 if(!ser||FAILED(ser(&rd,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr))||FAILED(dev->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&k.root))))return false;
 if(FAILED(D3DCompile(code,sizeof(code)-1,nullptr,nullptr,nullptr,"main","cs_5_1",0,0,&cs,&err))){if(err&&legion_log)fprintf(legion_log,"LENS %s\n",(char*)err->GetBufferPointer());return false;}
 D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};pd.pRootSignature=k.root.Get();pd.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
 if(FAILED(dev->CreateComputePipelineState(&pd,IID_PPV_ARGS(&k.pipe))))return false;
 }
 if(!k.pipe)return false;
 if(cap>k.capacity){
 if(k.retired.size()>=6){reason="growth_limit";return false;}
 ComPtr<ID3D12Resource> ns,nd;
 D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;hp.CreationNodeMask=hp.VisibleNodeMask=1;
 D3D12_RESOURCE_DESC bd{};bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;bd.Width=cap;bd.Height=bd.DepthOrArraySize=bd.MipLevels=1;bd.SampleDesc.Count=1;bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
 if(FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&ns))))return false;
 bd.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
 if(FAILED(dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&bd,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&nd))))return false;
 if(k.capacity){k.retired.push_back(k.src);k.retired.push_back(k.dst);}k.src=ns;k.dst=nd;k.capacity=cap;
 }
 if(!k.dst||!k.pipe)return false;
 auto transition=[&](ID3D12Resource*x,D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after){D3D12_RESOURCE_BARRIER bar{};bar.Transition={x,0,before,after};cl->ResourceBarrier(1,&bar);};
 D3D12_TEXTURE_COPY_LOCATION image{},buf{};image.pResource=tex;buf.pResource=k.src.Get();buf.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;buf.PlacedFootprint=fp;
 transition(tex,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE);
 cl->CopyTextureRegion(&buf,0,0,0,&image,nullptr);
 transition(k.src.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
 cl->SetPipelineState(k.pipe.Get());cl->SetComputeRootSignature(k.root.Get());cl->SetComputeRootShaderResourceView(0,k.src->GetGPUVirtualAddress());cl->SetComputeRootUnorderedAccessView(1,k.dst->GetGPUVirtualAddress());
 auto cfg=snapshot;cfg.width=float(td.Width);cfg.height=float(td.Height);
 UINT extra[]={fp.Footprint.RowPitch,fmt==format::r10g10b10a2_unorm?1u:fmt==format::r16g16b16a16_float?2u:fmt==format::r11g11b10_float?3u:0u};
 cl->SetComputeRoot32BitConstants(2,28,&cfg,0);cl->SetComputeRoot32BitConstants(2,2,extra,28);cl->Dispatch((UINT(td.Width)+7)/8,(td.Height+7)/8,1);
 if(t.root){cl->SetComputeRootSignature(reinterpret_cast<ID3D12RootSignature*>(t.root));for(const auto&a:t.args){if(a.table)cl->SetComputeRootDescriptorTable(a.slot,D3D12_GPU_DESCRIPTOR_HANDLE{a.table});else cl->SetComputeRoot32BitConstants(a.slot,UINT(a.values.size()),a.values.data(),a.offset);}}
 cl->SetPipelineState(reinterpret_cast<ID3D12PipelineState*>(t.pso));
 transition(k.src.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST);
 transition(k.dst.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
 transition(tex,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST);buf.pResource=k.dst.Get();cl->CopyTextureRegion(&image,0,0,0,&buf,nullptr);
 transition(tex,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET);
 transition(k.dst.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);return true;
}
}
namespace hud {
static std::atomic<unsigned> inputCount{0};
static std::atomic<unsigned> mark{0};
struct Slot {
 effect_runtime* owner=nullptr; device* dev=nullptr; command_queue* queue=nullptr;
 resource source={0}, snapshot={0}; resource_view srv={0};
 format fmt=format::unknown; uint32_t width=0,height=0;
 command_list* recordedOn=nullptr; unsigned recorded=~0u,submitted=~0u;
};
struct List {uint64_t ps=0;resource_view rt={0};bool inside=false;};
static std::atomic<bool> active{false};
static thread_local bool internal=false;
static std::mutex lock;
static std::unordered_map<uint64_t,Slot> slots;
static std::unordered_map<command_list*,List> lists;
static std::unordered_map<command_list*,command_queue*> knownQueues;
static std::vector<uint64_t> candidates;
static std::atomic<unsigned> budget{0};
static unsigned epoch=0,recordedCount=0,submittedCount=0,renderPassReject=0;
static bool beforeDraw=false;
// v0.19: tightly gated, opt-in native draw-site probe. Never touches the final backbuffer.
static constexpr uint64_t ids[]={0x05e9b91a3a3efb7aULL,0x38fd345b1a45dff6ULL,0x36cab3fc54166a63ULL,0x0ad33591adbb5252ULL,0x24169fdbb4f78c31ULL,0xcc29e1c5130cd9dcULL,0x7526b5bafb851dd3ULL,0x64d8470e58c0a529ULL};
struct Counts{std::atomic<unsigned> hits{0},ok{0},skip{0};unsigned last[9]={};};
static Counts stats[8];static std::atomic<bool> exclude{true};static uint64_t buffers[16]={};static unsigned countBB=0;
static void collect(effect_runtime*r){
 auto b=r->get_current_back_buffer();if(!b.handle)return;
 auto desc=r->get_device()->get_resource_desc(b);if(desc.texture.width<1280||desc.texture.height<720)return;
 unsigned n=r->get_back_buffer_count();if(n>16)n=0;uint64_t tmp[16]={};for(unsigned i=0;i<n;i++)tmp[i]=r->get_back_buffer(i).handle;
 std::lock_guard<std::mutex> guard(lock);countBB=n;for(unsigned i=0;i<n;i++)buffers[i]=tmp[i];
}
static std::atomic<bool> sceneProbe{false};
static std::atomic<unsigned> sceneProbeStage{2}; // 0: source scene composite, 1: late FP16 scene candidate
static std::atomic<unsigned> sceneProbeMatched{0},sceneProbeInjected{0},sceneProbePassSkipped{0},sceneProbeFormatSkipped{0},sceneProbeLastEpoch=~0u;
static uint64_t selection=0,lastHash=0;
static void release(Slot& s){if(!s.dev)return;if(s.srv.handle)s.dev->destroy_resource_view(s.srv);if(s.snapshot.handle)s.dev->destroy_resource(s.snapshot);s=Slot{};}
static bool supported(format f){return f==format::r10g10b10a2_unorm||f==format::r8g8b8a8_unorm||f==format::b8g8r8a8_unorm||f==format::r16g16b16a16_float||f==format::r11g11b10_float;}
static void prepare(effect_runtime* r,resource back,unsigned frame){
 if(!active.load()||!back.handle)return;
 auto*d=r->get_device();auto desc=d->get_resource_desc(back);
 if(desc.type!=resource_type::texture_2d||desc.texture.samples!=1||desc.texture.levels!=1||desc.texture.depth_or_layers!=1)return;
 auto fmt=format_to_default_typed(desc.texture.format);if(!supported(fmt))return;
 std::lock_guard<std::mutex> g(lock);epoch=frame;
 auto it=slots.find(back.handle);if(it!=slots.end()){
  // Do not reuse a resource handle after a resize or owner/format change.
  auto& s=it->second;if(s.dev==d&&s.owner==r&&s.width==desc.texture.width&&s.height==desc.texture.height&&s.fmt==fmt)return;
  // Wait outside active callbacks on destroy_runtime; fail closed until that happens.
  return;
 }
 if(slots.size()>=8)return;
 Slot s{};s.owner=r;s.dev=d;s.queue=r->get_command_queue();s.source=back;s.fmt=fmt;s.width=desc.texture.width;s.height=desc.texture.height;
 resource_desc copy(s.width,s.height,1,1,desc.texture.format,1,memory_heap::default_,resource_usage::copy_dest|resource_usage::shader_resource);
 if(!d->create_resource(copy,nullptr,resource_usage::shader_resource,&s.snapshot)||!d->create_resource_view(s.snapshot,resource_usage::shader_resource,resource_view_desc(fmt),&s.srv)){release(s);return;}
 slots.emplace(back.handle,s);
 if(legion_log){fprintf(legion_log,"HUD_SLOT back=%llx %ux%u fmt=%u\n",(unsigned long long)back.handle,s.width,s.height,unsigned(fmt));fflush(legion_log);}
}
static void bind(command_list*c,uint64_t hash){
 if(!active.load()||internal)return;
 std::lock_guard<std::mutex>g(lock);if(lists.size()>1024&&!lists.count(c))return;lists[c].ps=hash;
}
static void target(command_list*c,uint32_t n,const resource_view*v,resource_view depth){
 if(!active.load()||internal)return;
 std::lock_guard<std::mutex>g(lock);if(lists.size()>1024&&!lists.count(c))return;lists[c].rt=n==1&&v&&!depth.handle?v[0]:resource_view{0};
}
static bool begin(command_list*c,uint32_t,const render_pass_render_target_desc*,const render_pass_depth_stencil_desc*,render_pass_flags){
 if(!active.load()||internal)return false;
 std::lock_guard<std::mutex>g(lock);lists[c].inside=true;return false;
}
static bool end(command_list*c){
 if(internal||!active.load())return false;std::lock_guard<std::mutex>g(lock);lists[c].inside=false;return false;
}
static void reset(command_list*c){ {std::lock_guard<std::mutex> g(lens::sync);lens::tracks[c]={true,0};}
 if(!active.load())return;
 std::lock_guard<std::mutex>g(lock);lists.erase(c);
 for(auto&kv:slots)if(kv.second.recordedOn==c&&kv.second.submitted!=kv.second.recorded){kv.second.recorded=~0u;kv.second.recordedOn=nullptr;}
}
static void forget(command_list*c){ {std::lock_guard<std::mutex> g(lens::sync);lens::tracks.erase(c);}
 std::lock_guard<std::mutex>g(lock);lists.erase(c);knownQueues.erase(c);
 for(auto& kv:slots)if(kv.second.recordedOn==c&&kv.second.submitted!=kv.second.recorded){kv.second.recorded=~0u;kv.second.recordedOn=nullptr;}
}
static void execute(command_queue*q,command_list*c){
 if(!active.load()||internal)return;
 std::lock_guard<std::mutex>g(lock);
 auto old=knownQueues.find(c);if(old==knownQueues.end()){if(knownQueues.size()<1024)knownQueues.emplace(c,q);}else if(old->second!=q)old->second=nullptr;
 for(auto& kv:slots){auto& s=kv.second;
  if(s.recordedOn==c&&s.recorded==epoch&&s.queue==q&&s.submitted!=epoch){s.submitted=epoch;++submittedCount;}
 }
}
static void tables(command_list*c,shader_stage stages,pipeline_layout layout,uint32_t first,uint32_t count,const descriptor_table*t,uint32_t dyn,const uint32_t*){
 if(unsigned(stages)&unsigned(shader_stage::compute)){std::lock_guard<std::mutex> guard(lens::sync);auto&tr=lens::tracks[c];if(dyn||!t||count>64)tr.clean=false;else for(unsigned i=0;i<count;i++){if(!t[i].handle){tr.clean=false;break;}if(tr.record(layout.handle))tr.args.push_back({first+i,0,t[i].handle,{}});}}
 if(internal||!active.load()||!budget.load()||mark.load()!=1||!t||inputCount.load()>=48)return;
 std::lock_guard<std::mutex> guard(lock);auto it=lists.find(c);if(it==lists.end()||it->second.ps!=0x7526b5bafb851dd3ULL)return;
 for(unsigned i=0;i<count&&inputCount.fetch_add(1)<48;i++)if(legion_log)fprintf(legion_log,"A_TABLE param=%u table=%llx layout=%llx\n",first+i,(unsigned long long)t[i].handle,(unsigned long long)layout.handle);
}
static void scanViews(command_list*,const descriptor_table_update&);
static void inputs(command_list*c,shader_stage stages,pipeline_layout,uint32_t,const descriptor_table_update& u){lens::dirty(c,stages);if(!internal)scanViews(c,u);
 if(internal||!active.load()||!budget.load()||mark.load()!=1||u.type!=descriptor_type::shader_resource_view||!u.descriptors||inputCount.load()>=48)return;
 std::lock_guard<std::mutex> guard(lock);auto it=lists.find(c);if(it==lists.end()||it->second.ps!=0x7526b5bafb851dd3ULL)return;
 auto*d=c->get_device();auto v=static_cast<const resource_view*>(u.descriptors);
 for(unsigned i=0;i<u.count&&i<16;i++){if(!v[i].handle)continue;auto r=d->get_resource_from_view(v[i]);if(!r.handle)continue;auto desc=d->get_resource_desc(r);if(desc.type==resource_type::texture_2d&&desc.texture.width>=640&&inputCount.fetch_add(1)<48&&legion_log)fprintf(legion_log,"A_SRV binding=%u resource=%llx %ux%u format=%u\n",u.binding+i,(unsigned long long)r.handle,desc.texture.width,desc.texture.height,unsigned(desc.texture.format));}
}
static bool draw(command_list*c,uint32_t n,uint32_t instances,uint32_t first,uint32_t fi,bool indexed,int32_t baseVertex){
 if(internal||!active.load()||!instances||!n||(mark.load()==1&&(instances!=1||(indexed?n!=6:(n!=3&&n!=4&&n!=6)))))return false;
 std::lock_guard<std::mutex> g(lock);
 auto it=lists.find(c);if(it==lists.end())return false;auto& l=it->second;
 if(!l.ps||!l.rt.handle)return false;
 auto* d=c->get_device();if(d->get_api()!=device_api::d3d12)return false;
 auto back=d->get_resource_from_view(l.rt);unsigned m=mark.load();
 // Inject a diagnostic clear AFTER the exact native scene draw and BEFORE later game draws.
 // Do not replace a pipeline, bind another root signature, or call anything on Present.
 // One injection per frame; disable by default. Fail closed inside render passes.
 if(sceneProbe.load()&&back.handle){
  const unsigned stage=sceneProbeStage.load();
  const bool selected=stage<8&&l.ps==ids[stage];
  if(selected){
   auto &st=stats[stage];++st.hits;
   auto reject=[&](unsigned key,const char*why){++st.skip;auto &last=st.last[key];if(legion_log&&(!last||epoch-last>=300)){last=epoch;fprintf(legion_log,"SKIP site=%c reason=%s epoch=%u target=%llx fmt=%u\n",'A'+stage,why,epoch,(unsigned long long)back.handle,unsigned(d->get_resource_desc(back).texture.format));fflush(legion_log);}};
   bool swap=false;for(unsigned i=0;i<countBB;i++)swap|=buffers[i]==back.handle;
   if(exclude.load()&&(!countBB||swap)){reject(0,swap?"swapchain":"buffers_unknown");return false;}
   if(sceneProbeLastEpoch==epoch){reject(1,"already_processed");return false;}
   ++sceneProbeMatched;
   if(l.inside){reject(2,"render_pass");++sceneProbePassSkipped;}
   else if(sceneProbeLastEpoch!=epoch){
    auto desc=d->get_resource_desc(back);
    const format f=format_to_default_typed(desc.texture.format);
    const bool valid=desc.type==resource_type::texture_2d&&desc.texture.samples==1&&
     desc.texture.levels==1&&desc.texture.depth_or_layers==1&&
     desc.texture.width>=1280&&desc.texture.height>=720&&
     ((stage==0||stage==5||stage==6)?(f==format::r10g10b10a2_unorm||f==format::r8g8b8a8_unorm):
      (f==format::r16g16b16a16_float||f==format::r11g11b10_float));
    if(!valid){reject(3,"format_shape_or_size");++sceneProbeFormatSkipped;}
    else{
     internal=true;
     if(indexed)c->draw_indexed(n,instances,first,baseVertex,fi);else c->draw(n,instances,first,fi);
     bool processed=lens::run(c,back,f);
     internal=false;
     if(!processed){reject(4,lens::reason);++sceneProbePassSkipped;return true;}
     ++st.ok;++sceneProbeInjected;sceneProbeLastEpoch=epoch;
     if(legion_log&&(st.ok.load()<=3||st.ok.load()%300==0)){fprintf(legion_log,
      "SCENE_PROBE_INJECT stage=%u epoch=%u ps=%016llx target=%llx size=%ux%u fmt=%u\n",
      stage,epoch,(unsigned long long)l.ps,(unsigned long long)back.handle,
      desc.texture.width,desc.texture.height,unsigned(desc.texture.format));fflush(legion_log);}
     return true; // original draw already executed once
    }
   }
  }
 }
 if(m && back.handle && !l.inside && budget.load() && (m==1?l.ps==0x7526b5bafb851dd3ULL:(l.ps==0x64d8470e58c0a529ULL||l.ps==0x38fd345b1a45dff6ULL))){
 auto td=d->get_resource_desc(back);
 if(td.type==resource_type::texture_2d && td.texture.width==1920 && td.texture.height==1080 && unsigned(td.texture.format)==(m==1?27u:10u)){
 internal=true;
 if(m==2){if(indexed)c->draw_indexed(n,instances,first,baseVertex,fi);else c->draw(n,instances,first,fi);}
 const float tint[4]={0.8f,0.02f,0.6f,1.f};
 const reshade::api::rect strip{0,0,720,185};
 c->clear_render_target_view(l.rt,tint,1,&strip);
 internal=false;
 if(candidates.empty()){candidates.push_back(l.ps);if(legion_log){fprintf(legion_log,"HUD_MARK mode=%u ps=%016llx\n",m,(unsigned long long)l.ps);fflush(legion_log);}}
 return m==2;}}
 if(m)return false;
 if(back.handle && budget.load() && candidates.size()<64){
 auto desc=d->get_resource_desc(back);
 if(desc.type==resource_type::texture_2d && desc.texture.width>=640 && desc.texture.height>=360){
 uint64_t key=l.ps^back.handle;
 for(auto k:candidates)if(k==key)return false;
 candidates.push_back(key);
 if(legion_log&&(unsigned(desc.texture.format)==10||unsigned(desc.texture.format)==34))fprintf(legion_log,"FP_SCAN format=%u ps=%016llx resource=%llx size=%ux%u draw=%u instances=%u\n",unsigned(desc.texture.format),(unsigned long long)l.ps,(unsigned long long)back.handle,desc.texture.width,desc.texture.height,n,instances);
 if(legion_log)fprintf(legion_log,"RT_SCAN ps=%016llx target=%llx %ux%u fmt=%u inside=%u\n",(unsigned long long)l.ps,(unsigned long long)back.handle,unsigned(desc.texture.width),unsigned(desc.texture.height),unsigned(desc.texture.format),unsigned(l.inside));
 }}
 return false; auto i=slots.find(back.handle);if(i==slots.end())return false;
 auto& s=i->second;if(s.dev!=d||!s.srv.handle)return false;
 auto q=knownQueues.find(c);if(q==knownQueues.end()||q->second!=s.queue)return false;
 if(l.inside){++renderPassReject;return false;}
 bool seen=false;for(auto h:candidates)if(h==l.ps)seen=true;
 if(!seen&&candidates.size()<24){candidates.push_back(l.ps);if(legion_log){fprintf(legion_log,"HUD_FULLSCREEN_CANDIDATE hash=%016llx back=%llx n=%u indexed=%u\n",(unsigned long long)l.ps,(unsigned long long)back.handle,n,unsigned(indexed));fflush(legion_log);}}
 if(selection&&l.ps!=selection)return false;
 if(s.recorded==epoch)return false;
 // The original draw executes once. Only transfer states are touched and restored.
 // No bindings/root signatures or descriptor heaps are replaced on game command lists.
 internal=true;
 if(!beforeDraw) if(indexed)c->draw_indexed(n,instances,first,baseVertex,fi);else c->draw(n,instances,first,fi);
 resource rr[]={back,s.snapshot};
 resource_usage orig[]={resource_usage::render_target,resource_usage::shader_resource};
 resource_usage transfer[]={resource_usage::copy_source,resource_usage::copy_dest};
 c->barrier(2,rr,orig,transfer);c->copy_resource(back,s.snapshot);c->barrier(2,rr,transfer,orig);
 internal=false;
 s.recorded=epoch;s.recordedOn=c;s.submitted=~0u;lastHash=l.ps;++recordedCount;
 if(recordedCount<=5&&legion_log){fprintf(legion_log,"HUD_CAPTURE frame=%u back=%llx hash=%016llx\n",epoch,(unsigned long long)back.handle,(unsigned long long)l.ps);fflush(legion_log);}
 return !beforeDraw;
}
static resource_view get(resource back,format fmt,unsigned frame,command_queue*q){
 std::lock_guard<std::mutex>g(lock);auto i=slots.find(back.handle);
 if(i==slots.end())return {0};auto& s=i->second;
 if(s.recorded!=frame||s.submitted!=frame||s.queue!=q||s.fmt!=fmt)return {0};
 return s.srv;
}
static void next(unsigned frame){std::lock_guard<std::mutex>g(lock);epoch=frame;}
static void destroy(effect_runtime*r){
 std::lock_guard<std::mutex>g(lock);for(auto it=slots.begin();it!=slots.end();){if(it->second.owner==r){release(it->second);it=slots.erase(it);}else ++it;}lists.clear();knownQueues.clear();
}
static void ui(){
 std::lock_guard<std::mutex>g(lock);
 if(ImGui::Checkbox("Capture BEFORE selected draw (experimental)",&beforeDraw)&&legion_log)fprintf(legion_log,"HUD_BEFORE=%d\n",int(beforeDraw));
 ImGui::TextWrapped("Before may show stale or empty pixels. Use raw preview to validate; leave off for normal play.");
 ImGui::Text("Scene snapshots %u | submitted %u | in-render-pass skips %u",recordedCount,submittedCount,renderPassReject);
 ImGui::Text("Last captured pixel shader: %016llx",(unsigned long long)lastHash);
 const char* label=selection?"Selected exact fullscreen shader":"Auto: first fullscreen backbuffer draw";
 if(ImGui::BeginCombo("Scene capture shader",label)){
  if(ImGui::Selectable("Auto: first fullscreen backbuffer draw",selection==0))selection=0;
  if(ImGui::Selectable("Original scene candidate 05e9b91a3a3efb7a",selection==0x05e9b91a3a3efb7aULL))selection=0x05e9b91a3a3efb7aULL;
  for(auto h:candidates){if(h==0x05e9b91a3a3efb7aULL)continue;char label[32];snprintf(label,sizeof(label),"%016llx",(unsigned long long)h);if(ImGui::Selectable(label,selection==h))selection=h;}
  ImGui::EndCombo();
 }
}
} // namespace hud

static std::atomic<unsigned> matched{0},velocitySeen{0};
static std::atomic<bool> hunterStarted{false},collectCode{false};
static std::mutex registryMx,codeMx;
static std::atomic<unsigned> psReg{0},csReg{0},missReg{0};
static int huntMode=0;
static std::unordered_map<uint64_t,unsigned> huntMasks;
static std::unordered_map<uint64_t,std::vector<unsigned char>> huntCode;
static size_t huntBytes=0;
static void huntHit(uint64_t h){
 if(h)huntMasks[h]|=1u<<huntMode;
}
static void remember(device*,pipeline_layout,uint32_t n,const pipeline_subobject* sub,pipeline pipe){
 if(!hunterStarted.load()||!sub)return;
 for(uint32_t i=0;i<n;i++)if((sub[i].type==pipeline_subobject_type::pixel_shader||sub[i].type==pipeline_subobject_type::compute_shader)&&sub[i].data&&sub[i].count){
 auto &d=*static_cast<const shader_desc*>(sub[i].data);if(!d.code||!d.code_size)return;
 uint64_t h=14695981039346656037ull;for(size_t j=0;j<d.code_size;j++)h=(h^static_cast<const unsigned char*>(d.code)[j])*1099511628211ull;
 {std::unique_lock<std::mutex> reg(registryMx,std::try_to_lock);if(!reg.owns_lock()){++missReg;return;} hashes[pipe.handle]=h;}
 if(sub[i].type==pipeline_subobject_type::pixel_shader)++psReg;else ++csReg;
 if(collectCode.load()){std::unique_lock<std::mutex> cache(codeMx,std::try_to_lock);if(cache.owns_lock()&&huntBytes+d.code_size<=64ull*1024*1024 && !huntCode.count(h)){auto b=static_cast<const unsigned char*>(d.code);huntCode[h].assign(b,b+d.code_size);huntBytes+=d.code_size;}}
if(h==0x599e8946c5916607ULL)++velocitySeen;if(h==0x05e9b91a3a3efb7aULL&&++matched==1&&legion_log){fprintf(legion_log,"SCENE original pipeline initialized; no replacement\n");fflush(legion_log);}return;}}
static void forgetPipe(device*,pipeline p){if(!hunterStarted.load())return;std::lock_guard<std::mutex> g(registryMx);hashes.erase(p.handle);}
static int pending=0;static unsigned dispatches=0;
struct Hit{uint64_t list,ps;uint32_t count,instances;};
static Hit hits[512];static unsigned totalHits;
static std::unordered_map<uint64_t,uint64_t> currentPS;
static std::unordered_map<uint64_t,uint64_t> boundHunter;
static std::unordered_map<uint64_t,unsigned> seenHunter;
struct Sample29{unsigned w,h,f;uint64_t res;};
static std::unordered_map<uint64_t,Sample29> rt29,depth29,in29,out29;
static std::unordered_map<uint64_t,unsigned> signatures29;
static Sample29 sample29(command_list*c,resource_view v){
 if(!v.handle)return {};auto d=c->get_device();auto t=d->get_resource_from_view(v);if(!t.handle)return {};auto a=d->get_resource_desc(t);if(a.type!=resource_type::texture_2d||a.texture.width<320)return {};return {unsigned(a.texture.width),unsigned(a.texture.height),unsigned(a.texture.format),t.handle};}
void hud::scanViews(command_list*c,const descriptor_table_update&u){
 if(!armed.load()||!u.descriptors||(u.type!=descriptor_type::shader_resource_view&&u.type!=descriptor_type::unordered_access_view))return;
 auto v=static_cast<const resource_view*>(u.descriptors);Sample29 best={};for(unsigned i=0;i<u.count&&i<16;i++){auto a=sample29(c,v[i]);if(a.w>best.w)best=a;}
 std::lock_guard<std::mutex> g(traceLock);if(armed.load())(u.type==descriptor_type::shader_resource_view?in29:out29)[uint64_t(c)]=best;}
static void noteHunter(uint64_t id,unsigned x,unsigned y,unsigned z){
 auto p=boundHunter[id];if(!p)return;auto &mask=seenHunter[p];unsigned bit=1u<<huntMode;
 auto a=x?out29[id]:rt29[id],b=in29[id],d=depth29[id];if(!x&&a.w&&a.h<240)return;
 uint64_t sig=14695981039346656037ull;for(uint64_t q:{uint64_t(currentPS[id]),uint64_t(x),uint64_t(y),uint64_t(z),uint64_t(a.w),uint64_t(a.h),uint64_t(a.f),uint64_t(b.w),uint64_t(b.h),uint64_t(b.f),uint64_t(d.f)})sig=(sig^q)*1099511628211ull;
 auto key=sig^(p*1099511628211ull);auto &sm=signatures29[key];if(!(sm&bit)&&legion_log)fprintf(legion_log,"RESOURCE key=%llx sig=%llx pso=%llx mode=%d xyz=%u,%u,%u lastIn=%llx:%ux%u:%u target=%llx:%ux%u:%u depth=%llx:%ux%u:%u\n",key,sig,p,huntMode,x,y,z,b.res,b.w,b.h,b.f,a.res,a.w,a.h,a.f,d.res,d.w,d.h,d.f);sm|=bit;
 if(!(mask&bit)){mask|=bit;if(legion_log)fprintf(legion_log,"PSO handle=%016llx hash=%016llx mask=%u firstXYZ=%u,%u,%u\n",p,currentPS[id],mask,x,y,z);}
}
static const wchar_t* huntDir(){
 static wchar_t dir[1024]={};if(!dir[0]){
 HMODULE mod=nullptr;wchar_t buf[1024]={};
 if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(&dir[0]),&mod))return nullptr;
 DWORD n=GetModuleFileNameW(mod,buf,1024);if(!n||n>=990){SetLastError(ERROR_BAD_PATHNAME);return nullptr;}
 auto slash=wcsrchr(buf,L'\\');if(!slash){SetLastError(ERROR_BAD_PATHNAME);return nullptr;}*slash=0;swprintf_s(dir,L"%ls\\FC27-Hunter",buf);}
 return dir;
}
static void writeHunter(){
 auto d=huntDir();DWORD err=0;unsigned written=0;
 if(!d)err=GetLastError();else if(!CreateDirectoryW(d,nullptr)){err=GetLastError();if(err==ERROR_ALREADY_EXISTS)err=0;}
 if(!err){wchar_t file[1100];swprintf_s(file,L"%ls\\comparison.csv",d);FILE* csv=nullptr;if(!_wfopen_s(&csv,file,L"wb")&&csv){fprintf(csv,"kind,id,mask,TAA,DLAA,DLSS\r\n");for(auto &a:seenHunter)fprintf(csv,"PSO,%016llx,%u,%u,%u,%u\r\n",a.first,a.second,a.second&1,(a.second>>1)&1,(a.second>>2)&1);for(auto &a:signatures29)fprintf(csv,"PSO_signature,%016llx,%u,%u,%u,%u\r\n",a.first,a.second,a.second&1,(a.second>>1)&1,(a.second>>2)&1);fclose(csv);}else if(legion_log)fprintf(legion_log,"CSV open failed\n");}
 if(!err)for(auto &a:huntMasks){auto it=huntCode.find(a.first);if(it==huntCode.end()||!a.second)continue;
 wchar_t file[1100];swprintf_s(file,L"%ls\\%016llx.bin",d,a.first);
 HANDLE f=CreateFileW(file,GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);DWORD e=0,w=0;
 if(f==INVALID_HANDLE_VALUE)e=GetLastError();else{if(!WriteFile(f,it->second.data(),DWORD(it->second.size()),&w,nullptr))e=GetLastError();else if(w!=it->second.size())e=ERROR_WRITE_FAULT;if(!CloseHandle(f)&&!e)e=GetLastError();}
 if(!e)++written;else err=e;if(legion_log)fprintf(legion_log,"EXPORT hash=%016llx bytes=%lu winerr=%lu\n",a.first,w,e);}
 if(legion_log){fprintf(legion_log,"EXPORT written=%u candidates=%zu winerr=%lu dir=%ls\n",written,huntMasks.size(),err,d?d:L"?");fflush(legion_log);}
}
static void bindPS(command_list*c,pipeline_stage stages,pipeline p){
 if(!hud::internal){std::lock_guard<std::mutex> g(lens::sync);auto &tr=lens::tracks[c];if(unsigned(stages)&unsigned(pipeline_stage::pixel_shader))tr.pso=p.handle;else if(unsigned(stages)&unsigned(pipeline_stage::compute_shader))tr.pso=0;}
 if(hud::internal||(!armed.load()&&!hud::active.load())||!(unsigned(stages)&(unsigned(pipeline_stage::pixel_shader)|unsigned(pipeline_stage::compute_shader))))return;
 uint64_t hash=0;{
 {std::lock_guard<std::mutex> reg(registryMx);auto it=hashes.find(p.handle);hash=it==hashes.end()?0:it->second;}
 std::lock_guard<std::mutex> g(traceLock);
 if(armed.load()){currentPS[uint64_t(c)]=hash;boundHunter[uint64_t(c)]=p.handle;}}
 if(unsigned(stages)&unsigned(pipeline_stage::pixel_shader))hud::bind(c,hash);
}
static std::unordered_map<uint64_t,uint64_t> targets;
static void traceRT(command_list*c,uint32_t n,const resource_view*v,resource_view ds){
 if(hud::internal)return;
 hud::target(c,n,v,ds);
 if(!armed.load())return;
 std::lock_guard<std::mutex> g(traceLock);
 if(armed.load()){targets[uint64_t(c)]=(n&&v)?v[0].handle:0;rt29[uint64_t(c)]=(n&&v)?sample29(c,v[0]):Sample29{};depth29[uint64_t(c)]=sample29(c,ds);}
}
static int phase30=0;
static unsigned seq30=0;
static void noteDraw(command_list*c,uint32_t n,uint32_t k,bool indexed){
 if(hud::internal)return;
 if(armed.load()){std::lock_guard<std::mutex> g(traceLock);if(armed.load()){
 auto id=uint64_t(c);auto h=currentPS[id];auto t30=rt29[id];if(legion_log&&t30.w>=1280&&t30.h>=720&&seq30<4096)fprintf(legion_log,"BOUNDARY phase=%d seq=%u list=%llx pso=%llx hash=%llx rt=%llx size=%ux%u fmt=%u depth=%llx indexed=%d n=%u inst=%u\n",phase30,seq30++,id,boundHunter[id],h,t30.res,t30.w,t30.h,t30.f,depth29[id].res,int(indexed),n,k);if(n<=6){huntHit(h);noteHunter(id,0,0,0);}
 if(legion_log&&(h==0x05e9b91a3a3efb7aULL||n<=6))fprintf(legion_log,"HUDTRACE draw=%u list=%llx hash=%016llx rtv=%llx n=%u\n",totalHits,id,h,targets[id],n);
 hits[totalHits++%512]={id,h,n,k};}}
}
static bool traceDraw(command_list*c,uint32_t n,uint32_t k,uint32_t first,uint32_t fi){
 noteDraw(c,n,k,false);return hud::draw(c,n,k,first,fi,false,0);
}
static bool traceIndex(command_list*c,uint32_t n,uint32_t k,uint32_t first,int32_t base,uint32_t fi){
 noteDraw(c,n,k,true);return hud::draw(c,n,k,first,fi,true,base);
}
static bool traceCompute(command_list*c,uint32_t x,uint32_t y,uint32_t z){
 if(!hud::internal&&hud::active.load()&&hud::budget.load()&&!hud::mark.load()&&x>=40&&y>=20){
 static std::atomic<unsigned> hits{0};if(hits.fetch_add(1)<128&&legion_log)fprintf(legion_log,"HUD_CS list=%p groups=%u,%u,%u\n",(void*)c,x,y,z);}
 if(hud::internal||!armed.load())return false;
 std::lock_guard<std::mutex> g(traceLock);
 if(armed.load()&&legion_log&&x>=40&&y>=20&&seq30<4096)fprintf(legion_log,"BOUNDARY phase=%d seq=%u list=%llx cs=%llx groups=%u,%u,%u\n",phase30,seq30++,uint64_t(c),boundHunter[uint64_t(c)],x,y,z);if(armed.load())noteHunter(uint64_t(c),x,y,z);if(armed.load()&&x>=16&&y>=9)huntHit(currentPS[uint64_t(c)]);if(armed.load()&&(dispatches++<256||currentPS[uint64_t(c)]==0x599e8946c5916607ULL)&&legion_log)fprintf(legion_log,"CS list=%llx hash=%016llx groups=%u,%u,%u\n",uint64_t(c),currentPS[uint64_t(c)],x,y,z);
 return false;}
static void finishTrace(){
 std::lock_guard<std::mutex> g(traceLock);
 if(pending==13){seq30=0;if(legion_log)fprintf(legion_log,"HUNTER label=%d ngx=%p streamline=%p\n",huntMode,GetModuleHandleW(L"nvngx_dlss.dll"),GetModuleHandleW(L"sl.interposer.dll"));if(legion_log)fprintf(legion_log,"HUNTER sl.dlss=%p ngx_core=%p sl.common=%p\n",GetModuleHandleW(L"sl.dlss.dll"),GetModuleHandleW(L"_nvngx.dll"),GetModuleHandleW(L"sl.common.dll"));pending=12;totalHits=dispatches=0;targets.clear();currentPS.clear();boundHunter.clear();rt29.clear();depth29.clear();in29.clear();out29.clear();armed=true;return;}
 if(pending>0)--pending;
 if(!armed.exchange(false))return;
 if(!legion_log)return;
 fprintf(legion_log,"TRACE draws=%u recording order only\n",totalHits);
 for(unsigned i=totalHits>512?totalHits-512:0;i<totalHits;i++){auto &h=hits[i%512];fprintf(legion_log,"%u list=%llx ps=%016llx count=%u instances=%u\n",i,h.list,h.ps,h.count,h.instances);}
 fprintf(legion_log,"DISPATCHES %u remaining=%d\n",dispatches,pending);fflush(legion_log);
 if(!pending){std::lock_guard<std::mutex> cache(codeMx);writeHunter();for(auto &a:huntMasks)fprintf(legion_log,"HUNTER hash=%016llx mask=%u cached=%d\n",a.first,a.second,int(huntCode.count(a.first)));fflush(legion_log);}
 if(pending){targets.clear();currentPS.clear();boundHunter.clear();rt29.clear();depth29.clear();in29.clear();out29.clear();totalHits=dispatches=0;armed=true;}}
static void namesProbe(){
 if(!legion_log)return;
 auto base=(unsigned char*)GetModuleHandleW(nullptr);
 auto nt=(IMAGE_NT_HEADERS*)(base+((IMAGE_DOS_HEADER*)base)->e_lfanew);
 uintptr_t targets[512]{};unsigned tc=0;auto sec=IMAGE_FIRST_SECTION(nt);unsigned found=0;
 for(unsigned i=0;i<nt->FileHeader.NumberOfSections;i++)if(!memcmp(sec[i].Name,".rdata",6)){
 auto b=base+sec[i].VirtualAddress;size_t end=sec[i].Misc.VirtualSize;
 for(size_t j=0;j<end&&found<1024;){size_t start=j;while(j<end&&b[j]>=32&&b[j]<127)++j;
 if(j<end&&!b[j]&&j-start>=5&&j-start<128){std::string name((char*)b+start,j-start),low=name;for(auto &ch:low)ch=char(std::tolower((unsigned char)ch));
 if(low.find("motionblur")!=std::string::npos||low.find("depthoffield")!=std::string::npos||low.find("vignette")!=std::string::npos||low.find("filmgrain")!=std::string::npos||low.find("sharpen")!=std::string::npos||low.find("temporalupsample")!=std::string::npos||low.find("worldrendersettings")!=std::string::npos||low.find("postprocessaa")!=std::string::npos){if(tc<512)targets[tc++]=uintptr_t(b+start);fprintf(legion_log,"NAME rva=%llx %s\n",(unsigned long long)(b+start-base),name.c_str());++found;}}++j;}}
 for(unsigned i=0;i<nt->FileHeader.NumberOfSections;i++)if(!memcmp(sec[i].Name,".rdata",6)){
 auto b=base+sec[i].VirtualAddress;size_t end=sec[i].Misc.VirtualSize;
 for(size_t k=0;k+32<=end;k+=8){uintptr_t v;memcpy(&v,b+k,8);if(v<uintptr_t(base)||v>=uintptr_t(base)+nt->OptionalHeader.SizeOfImage)continue;
 for(unsigned t=0;t<tc;t++)if(v==targets[t]){unsigned w[6];memcpy(w,b+k+8,24);
 fprintf(legion_log,"SHARP_REF %s rva=%llx raw=%08x %08x %08x %08x %08x %08x\n",(const char*)v,(unsigned long long)(b+k-base),w[0],w[1],w[2],w[3],w[4],w[5]);}}}
 unsigned candidates=0;
 for(unsigned i=0;i<nt->FileHeader.NumberOfSections&&tc;i++){
 auto &section=sec[i];if(!(section.Characteristics&IMAGE_SCN_MEM_READ)||(section.Characteristics&IMAGE_SCN_MEM_EXECUTE))continue;
 uintptr_t lo=uintptr_t(base),hi=lo+nt->OptionalHeader.SizeOfImage;
 unsigned char buf[65536+32];
 for(size_t k=0;k<section.Misc.VirtualSize;k+=65536){
 size_t len=section.Misc.VirtualSize-k;if(len>sizeof(buf))len=sizeof(buf);
 SIZE_T got=0;auto src=base+section.VirtualAddress+k;
 if(!ReadProcessMemory(GetCurrentProcess(),src,buf,len,&got))continue;
 for(size_t j=0;j<65536&&j+32<=got;j+=8){
 uintptr_t p,t;unsigned off;memcpy(&p,buf+j,8);if(p<lo||p>=hi)continue;
 memcpy(&t,buf+j+24,8);memcpy(&off,buf+j+16,4);if(t<lo||t>=hi||off>=65536)continue;
 for(unsigned q=0;q<tc;q++)if(p==targets[q]){
 fprintf(legion_log,"FIELD_CANDIDATE %s off=0x%x typeRVA=%llx entryRVA=%llx\n",(const char*)p,off,(unsigned long long)(t-lo),(unsigned long long)(src+j-base));++candidates;break;}
 }}}
 fprintf(legion_log,"FIELD_TOTAL %u\n",candidates);
 fprintf(legion_log,"NAME_COUNT %u\n",found);fflush(legion_log);}

static bool enabled=false,lateTest=true;
static unsigned frame=0,callbacks=0,applied=0,blocked=0,present_fallbacks=0;
static std::unordered_map<effect_runtime*,unsigned> begin_frame;
static std::unordered_map<effect_runtime*,std::unordered_map<uint64_t,resource_view>> present_rtvs;
static const char* shader_source=R"HLSL(
cbuffer Settings:register(b0){
 float bloom,threshold,radius,ca;
 float vignette,exposure,contrast,saturation;
 float temperature,lighting,width,height;
 float hdr,pad0,pad1,pad2;
 float hud,topZone,bottomZone,fade;
 float side,radar,radarHeight,preview;
 float hudDiff,sharpSuppression,edgeBlurPx,spare3;
};
Texture2D<float4> Scene:register(t0);
Texture2D<float4> PreHUD:register(t1);
float4 VS(uint id:SV_VertexID):SV_Position{
 return float4(id==2?3:-1,id==1?-3:1,0,1);
}
float3 color(float2 uv){int2 p=int2(saturate(uv)*float2(width,height));p=clamp(p,int2(0,0),int2(width-1,height-1));return hud>1.5?PreHUD.Load(int3(p,0)).rgb:Scene.Load(int3(p,0)).rgb;}
float3 filtered(float2 uv){
 float2 p=uv*float2(width,height)-.5,f=frac(p),d=1/float2(width,height),q=(floor(p)+.5)*d;
 return lerp(lerp(color(q),color(q+float2(d.x,0)),f.x),lerp(color(q+float2(0,d.y)),color(q+d),f.x),f.y);}
float difference(int2 p){
 p=clamp(p,int2(0,0),int2(width-1,height-1));
 float3 a=Scene.Load(int3(p,0)).rgb,b=PreHUD.Load(int3(p,0)).rgb;
 float3 d=abs(a-b);return max(d.r,max(d.g,d.b));
}
float4 PS(float4 pos:SV_Position):SV_Target{
 float2 uv=pos.xy/float2(width,height),px=1/float2(width,height);
 float2 radial=uv-.5;float3 col=color(uv);
 float3 originalRGB=Scene.Load(int3(int2(pos.xy),0)).rgb;float protect=0;
 if(hud>1.5){
 int2 p=int2(pos.xy);float d=difference(p);
 // One-pixel expansion protects anti-aliased UI edges too.
 d=max(d,difference(p+int2(1,0)));d=max(d,difference(p+int2(-1,0)));
 d=max(d,difference(p+int2(0,1)));d=max(d,difference(p+int2(0,-1)));
 protect=smoothstep(max(.0001,hudDiff),max(.0002,hudDiff*2.0),d);
 if(preview>.5)return float4(lerp(originalRGB,float3(0,1,.45),protect*.65),1);
 if(protect>=1)return Scene.Load(int3(p,0));
 }else if(hud>.5){
 float ex=min(uv.x,1-uv.x),ey=1-uv.y;
 float corners=max(ex-side,min(uv.y-topZone,ey-bottomZone));
 float mapDist=max(abs(radial.x)-radar,ey-radarHeight);
 float dist=min(side>0?corners:2.0,radar>0?mapDist:2.0);
 protect=1-smoothstep(0.0,max(.0001,fade),dist);
 if(preview>.5)return float4(lerp(col,float3(0,1,.45),protect*.65),1);
 if(protect>=1)return Scene.Load(int3(int2(pos.xy),0));
 }
 if(ca>0){float r=length(radial)*1.41421356;
 if(r>pad0){float t=saturate((r-pad0)/max(.0001,1-pad0));
 float w=lerp(t,t*t*(3-2*t),pad1);
 float2 off=normalize(radial)*px*min(pad2,ca*1.5*w);
 col.r=filtered(uv+off).r;col.b=filtered(uv-off).b;}}
 if(edgeBlurPx>0){
 float lensK=smoothstep(.30,.70,length(radial));float2 lensD=.70710678*px*edgeBlurPx*lensK;
 if(lensK>0)col=lerp(col,.25*(filtered(uv+(lensD)).rgb+filtered(uv+(-lensD)).rgb+filtered(uv+(float2(lensD.x,-lensD.y))).rgb+filtered(uv+(float2(-lensD.x,lensD.y))).rgb),.7*lensK);
 }
 if(sharpSuppression>0){
 float3 Yw=float3(.2126,.7152,.0722);
 float2 dx=float2(px.x,0),dy=float2(0,px.y);
 float4 adj=float4(dot(color(uv+dx),Yw),dot(color(uv-dx),Yw),dot(color(uv+dy),Yw),dot(color(uv-dy),Yw));
 float y0=dot(color(uv),Yw);
 float span=max(max(adj.x,adj.y),max(adj.z,adj.w))-min(min(adj.x,adj.y),min(adj.z,adj.w));
 float gain=1.0-smoothstep(.06,.32,span);
 float delta=clamp(dot(adj,float4(.25,.25,.25,.25))-y0,-.055,.055);
 col+=delta*sharpSuppression*gain;
 }
 if(bloom>0){
 float3 glow=0;float cutoff=threshold*.65;float knee=max(.08,cutoff*.5);
 [unroll]for(int j=0;j<8;j++){
 float a=6.2831853*j/8;float2 o=float2(cos(a),sin(a))*px*radius;
 float3 c=max(color(uv+o),0);float peak=max(c.r,max(c.g,c.b));
 float soft=saturate((peak-cutoff+knee)/(2*knee));
 float contribution=max(peak-cutoff,soft*soft*knee)/max(peak,.001);
 glow+=c*saturate(contribution);}
 col+=glow*(bloom*.25);}
 col*=exp2(exposure)*lighting;col=(col-.5)*contrast+.5;
 float lum=dot(col,float3(.2126,.7152,.0722));col=lerp(lum.xxx,col,saturation);
 col*=float3(1+temperature*.12,1,1-temperature*.12);
 col*=1-vignette*smoothstep(.25,.7,length(radial));
 return float4(lerp(hdr>.5?max(col,0):saturate(col),originalRGB,protect),Scene.Load(int3(int2(pos.xy),0)).a);
}
)HLSL";
struct Native{device*d=nullptr;pipeline_layout layout={0};pipeline pipe={0};resource copy={0};resource_view srv={0};format fmt=format::unknown,resource_fmt=format::unknown;uint32_t width=0,height=0;bool failed=false;};
static std::unordered_map<effect_runtime*,Native> native_targets;
static const char* native_status="Disabled: enable display-color test";
static bool create_native(Native&x,device*d,format fmt,const resource_desc&desc){
 x.d=d;x.fmt=fmt;x.resource_fmt=desc.texture.format;x.width=desc.texture.width;x.height=desc.texture.height;
 constant_range cr{};cr.count=28;cr.visibility=shader_stage::pixel;
 descriptor_range dr{};dr.count=2;dr.type=descriptor_type::shader_resource_view;dr.visibility=shader_stage::pixel;
 pipeline_layout_param params[]={pipeline_layout_param(cr),pipeline_layout_param(dr)};
 if(!d->create_pipeline_layout(2,params,&x.layout))return false;
 ID3DBlob *vs=nullptr,*ps=nullptr,*err=nullptr;
 auto compile=[&](const char*entry,const char*profile,ID3DBlob**out){HRESULT hr=D3DCompile(shader_source,strlen(shader_source),nullptr,nullptr,nullptr,entry,profile,D3DCOMPILE_OPTIMIZATION_LEVEL3,0,out,&err);if(err){if(legion_log)fprintf(legion_log,"SHADER %s: %s\n",entry,(const char*)err->GetBufferPointer());err->Release();err=nullptr;}return SUCCEEDED(hr);};
 if(!compile("VS","vs_5_0",&vs)||!compile("PS","ps_5_0",&ps)){if(vs)vs->Release();if(ps)ps->Release();return false;}
 shader_desc v{},p{};v.code=vs->GetBufferPointer();v.code_size=vs->GetBufferSize();p.code=ps->GetBufferPointer();p.code_size=ps->GetBufferSize();
 blend_desc blend{};rasterizer_desc raster{};raster.cull_mode=cull_mode::none;depth_stencil_desc depth{};depth.depth_enable=false;depth.depth_write_mask=false;
 primitive_topology topology=primitive_topology::triangle_list;uint32_t one=1;
 pipeline_subobject sub[]={{pipeline_subobject_type::vertex_shader,1,&v},{pipeline_subobject_type::pixel_shader,1,&p},{pipeline_subobject_type::blend_state,1,&blend},{pipeline_subobject_type::rasterizer_state,1,&raster},{pipeline_subobject_type::depth_stencil_state,1,&depth},{pipeline_subobject_type::primitive_topology,1,&topology},{pipeline_subobject_type::render_target_formats,1,&fmt},{pipeline_subobject_type::sample_count,1,&one},{pipeline_subobject_type::viewport_count,1,&one}};
 bool ok=d->create_pipeline(x.layout,(uint32_t)(sizeof(sub)/sizeof(sub[0])),sub,&x.pipe);vs->Release();ps->Release();if(!ok)return false;
 resource_desc copy(desc.texture.width,desc.texture.height,1,1,desc.texture.format,1,memory_heap::default_,resource_usage::copy_dest|resource_usage::shader_resource);
 if(!d->create_resource(copy,nullptr,resource_usage::shader_resource,&x.copy))return false;
 return d->create_resource_view(x.copy,resource_usage::shader_resource,resource_view_desc(fmt),&x.srv);
}
static void release_native(Native&x){if(!x.d)return;if(x.srv.handle)x.d->destroy_resource_view(x.srv);if(x.copy.handle)x.d->destroy_resource(x.copy);if(x.pipe.handle)x.d->destroy_pipeline(x.pipe);if(x.layout.handle)x.d->destroy_pipeline_layout(x.layout);}


static bool neutral(const GraphicsSettings&s){return !(s.preview>.5f&&s.hud>.5f)&&s.bloom==0&&s.ca==0&&s.vignette==0&&s.exposure==0&&s.contrast==1&&s.saturation==1&&s.temperature==0&&s.edgeBlurPx==0&&s.sharpSuppression==0&&s.lighting==1;}
static void apply_color(effect_runtime*r,command_list*c,resource_view rtv,resource_usage target_state){
 if(!r||!c)return;auto*d=r->get_device();if(d->get_api()!=device_api::d3d12)return;
 if(!enabled){native_status="Disabled";return;}
 if(neutral(settings)){native_status="Enabled; all color controls neutral";return;}
 if(!rtv.handle){++blocked;native_status="No effect render target";return;}
 auto target=d->get_resource_from_view(rtv);if(!target.handle){++blocked;native_status="Cannot resolve effect render target";return;}
 auto desc=d->get_resource_desc(target);
 if(desc.type!=resource_type::texture_2d||desc.texture.samples!=1||desc.texture.levels!=1||desc.texture.depth_or_layers!=1){++blocked;native_status="Unsupported target shape";return;}
 auto fmt=d->get_resource_view_desc(rtv).format;
 if(fmt==format::unknown)fmt=format_to_default_typed(desc.texture.format);
 if(fmt!=format::r10g10b10a2_unorm&&fmt!=format::r8g8b8a8_unorm&&fmt!=format::b8g8r8a8_unorm&&fmt!=format::r16g16b16a16_float&&fmt!=format::r11g11b10_float){++blocked;native_status="Unsupported display format";return;}
 if(format_to_typeless(fmt)!=format_to_typeless(desc.texture.format)){++blocked;native_status="Incompatible display format";return;}
 resource_view pre={0};
 if(settings.hud>1.5f){
  pre=hud::get(target,fmt,frame,r->get_command_queue());
  if(!pre.handle){++blocked;native_status="HUD strict: no same-frame scene snapshot; color pass skipped";return;}
 }
 auto&x=native_targets[r];
 if(x.d&&(x.d!=d||x.fmt!=fmt||x.resource_fmt!=desc.texture.format||x.width!=desc.texture.width||x.height!=desc.texture.height)){
  // Only synchronize when a runtime target changes, never per frame.
  r->get_command_queue()->wait_idle();release_native(x);x=Native{};
 }
 if(!x.pipe.handle&&!x.failed){if(!create_native(x,d,fmt,desc)){release_native(x);x=Native{};x.d=d;x.fmt=fmt;x.resource_fmt=desc.texture.format;x.width=desc.texture.width;x.height=desc.texture.height;x.failed=true;}}
 if(x.failed||!x.srv.handle){++blocked;native_status="Native pipeline creation failed; see log";return;}
 hud::internal=true;
 resource rr[]={target,x.copy};
 resource_usage before[]={target_state,resource_usage::shader_resource},after[]={resource_usage::copy_source,resource_usage::copy_dest},render[]={resource_usage::render_target,resource_usage::shader_resource};
 c->barrier(2,rr,before,after);c->copy_resource(target,x.copy);c->barrier(2,rr,after,render);
 c->bind_pipeline(pipeline_stage::all_graphics,x.pipe);
 c->bind_render_targets_and_depth_stencil(1,&rtv,{0});
 viewport v{};v.width=float(x.width);v.height=float(x.height);v.max_depth=1;
 rect sc{0,0,int32_t(x.width),int32_t(x.height)};c->bind_viewports(0,1,&v);c->bind_scissor_rects(0,1,&sc);
 c->bind_pipeline_state(dynamic_state::primitive_topology,uint32_t(primitive_topology::triangle_list));
 auto cfg=settings;cfg.width=float(x.width);cfg.height=float(x.height);cfg.hdr=(fmt==format::r16g16b16a16_float||fmt==format::r11g11b10_float)?1.f:0.f;
 resource_view views[]={x.srv,pre.handle?pre:x.srv};
 descriptor_table_update u{};u.count=2;u.type=descriptor_type::shader_resource_view;u.descriptors=views;
 c->push_descriptors(shader_stage::pixel,x.layout,1,u);c->push_constants(shader_stage::pixel,x.layout,0,0,28,&cfg);c->draw(3,1,0,0);
 if(target_state!=resource_usage::render_target)c->barrier(target,resource_usage::render_target,target_state);
 hud::internal=false;
 ++applied;native_status=pre.handle?"Scene-difference HUD pass applied (validate preview)":target_state==resource_usage::present?"Display-color applied (pre-GUI)":"Display-color pass applied";
 if(applied==1&&legion_log){fprintf(legion_log,"FIRST_APPLIED %ux%u fmt=%u\n",x.width,x.height,unsigned(fmt));fflush(legion_log);}
}
static void begin_effects(effect_runtime*r,command_list*c,resource_view rtv,resource_view){
 if(!r||!c||r->get_device()->get_api()!=device_api::d3d12)return;std::lock_guard<std::mutex>l(mx);++callbacks;
 if(begin_frame.count(r)&&begin_frame[r]==frame)return;const auto prev=applied;if(rtv.handle)apply_color(r,c,rtv,resource_usage::render_target);if(applied!=prev)begin_frame[r]=frame;
}
static void destroy_runtime(effect_runtime*r){
 std::lock_guard<std::mutex>l(mx);auto i=native_targets.find(r);auto j=present_rtvs.find(r);
 if(i!=native_targets.end()||j!=present_rtvs.end()){r->get_command_queue()->wait_idle();if(i!=native_targets.end()){release_native(i->second);native_targets.erase(i);}if(j!=present_rtvs.end()){for(auto&v:j->second)if(v.second.handle)r->get_device()->destroy_resource_view(v.second);present_rtvs.erase(j);}}
 r->get_command_queue()->wait_idle();hud::destroy(r);
 begin_frame.erase(r);
}
static void pre_gui(effect_runtime*r){
 if(!r||r->get_device()->get_api()!=device_api::d3d12)return;
 std::lock_guard<std::mutex>l(mx);
 if(false&&lateTest&&enabled&&!neutral(settings)&&(!begin_frame.count(r)||begin_frame[r]!=frame)){
 auto*d=r->get_device();auto target=r->get_current_back_buffer();if(target.handle){
 auto desc=d->get_resource_desc(target);if(desc.type==resource_type::texture_2d&&desc.texture.samples==1){
 auto&v=present_rtvs[r][target.handle];if(!v.handle){auto f=format_to_default_typed(desc.texture.format);if(!d->create_resource_view(target,resource_usage::render_target,resource_view_desc(f),&v)){++blocked;native_status="Present fallback RTV creation failed";}}
 if(v.handle){++present_fallbacks;begin_frame[r]=frame;apply_color(r,r->get_command_queue()->get_immediate_command_list(),v,resource_usage::present);}
 }}
 }

}
static void present(effect_runtime*r){hud::collect(r);
 if(!r||r->get_device()->get_api()!=device_api::d3d12)return;
 std::lock_guard<std::mutex>l(mx);
 hud::active=hud::budget.load()!=0||hud::sceneProbe.load();
 auto remainingScan=hud::budget.load();
 while(remainingScan && !hud::budget.compare_exchange_weak(remainingScan,remainingScan-1)){}
 if(remainingScan==1){hud::active=hud::sceneProbe.load();if(legion_log){fprintf(legion_log,"RT_SCAN_DONE\n");fflush(legion_log);}}
 fb::tick();fb::ownerTick();
 finishTrace();++frame;hud::next(frame);if(legion_log&&frame%300==0){fprintf(legion_log,"FRAME %u enabled=%u site=%c applied=%u fallback=%u\n",frame,unsigned(enabled),'A'+hud::sceneProbeStage.load(),hud::sceneProbeInjected.load(),present_fallbacks);for(int i=0;i<8;i++){auto &s=hud::stats[i];if(s.hits.load())fprintf(legion_log,"SITE %c hits=%u applied=%u skipped=%u\n",'A'+i,s.hits.load(),s.ok.load(),s.skip.load());}fflush(legion_log);}
}
static void overlay(effect_runtime*){std::lock_guard<std::mutex>l(mx);ImGui::TextUnformatted("FC27 Enhanced v0.30 | Temporal Hunter");
 ImGui::TextDisabled("A-H compute. For A compatibility uncheck Exclude swapchain buffers. No Present or GUI fallback.");
 ImGui::Checkbox("Enable graphics controls (no fallback)",&enabled);{std::lock_guard<std::mutex> guard(lens::sync);lens::snapshot=settings;}
 ImGui::Separator();ImGui::TextUnformatted("EXPERIMENTAL PRE-HUD INJECTION (offline test only)");
 static bool probe=false;
 ImGui::Checkbox("Enable native scene processing",&probe);hud::sceneProbe=probe&&enabled;
 int probeStage=int(hud::sceneProbeStage.load());
 const char* probeLabels[]={"A: Display composite","B: 38fd345b FP16","C: 36cab3fc FP16","D: 0ad33591 FP16","E: 24169fdb FP16","F: cc29e1c5 RGBA8","G: 7526b5ba RGBA8","H: 64d8470e FP16"};
 bool excludeSwapchain=hud::exclude.load();if(ImGui::Checkbox("Exclude swapchain buffers",&excludeSwapchain))hud::exclude=excludeSwapchain;
 for(int i=0;i<8;i++){auto &s=hud::stats[i];ImGui::Text("%c matched %u | applied %u | skipped %u",'A'+i,s.hits.load(),s.ok.load(),s.skip.load());}
 if(ImGui::Combo("Injection candidate",&probeStage,probeLabels,8))hud::sceneProbeStage=unsigned(probeStage);
 ImGui::Text("Matched draws %u | injected %u | render-pass skips %u | format skips %u",
  hud::sceneProbeMatched.load(),hud::sceneProbeInjected.load(),hud::sceneProbePassSkipped.load(),hud::sceneProbeFormatSkipped.load());
 ImGui::TextWrapped("Compute pass after selected draw. Skips lists with prior compute bindings. HUD order unverified.");
 ImGui::TextDisabled("No fullscreen effect pipeline is injected yet; this build validates the safe native scene hook.");
 ImGui::Text("Native passes applied: %u",hud::sceneProbeInjected.load());
 ImGui::TextDisabled("VMB deferred. Native settings are opt-in; test in offline modes.");
 ImGui::Separator();ImGui::TextUnformatted("Native DLSS / DLAA (experimental)");
 ImGui::TextWrapped("%s",fb::status.c_str());
 ImGui::Text("Live candidates %zu | scanned %.0f MiB",fb::objects.size(),double(fb::scanned)/1048576.0);
 if(!fb::scanning){if(ImGui::Button("Scan live native settings")){fb::ownerScanning=false;fb::start();}}
 else {if(ImGui::Button("Stop live scan")){fb::scanning=false;fb::status="Scan stopped; validated candidates retained";}}
 if(fb::layoutOk&&!fb::objects.empty()){
  ImGui::TextDisabled("Close the external switch before applying a native mode.");
  if(ImGui::Button("DLSS Ultra Performance##native"))fb::mode(0x400);
  ImGui::SameLine();if(ImGui::Button("DLSS Performance##native"))fb::mode(0x401);
  if(ImGui::Button("DLSS Balanced##native"))fb::mode(0x402);
  ImGui::SameLine();if(ImGui::Button("DLSS Quality##native"))fb::mode(0x403);
  if(ImGui::Button("DLAA##native"))fb::mode(0x406);
  if(ImGui::Button("Force blur OFF"))fb::forceBlur(0);
  static int pct=55;
  ImGui::SliderInt("Blur strength",&pct,0,200,"%d%%",ImGuiSliderFlags_AlwaysClamp);
  const float motionScale=pct*.001f;
  ImGui::Text("Native %.3f | Apply with 8 or 16 below",motionScale);
  if(ImGui::Button("Performance 8"))fb::motion(8,motionScale,-1);
  ImGui::SameLine();if(ImGui::Button("Quality 16"))fb::motion(16,motionScale,-1);
  if(ImGui::Button("Velocity debug ON"))fb::motion(0,0,1);
  ImGui::SameLine();if(ImGui::Button("Velocity debug OFF"))fb::motion(0,0,0);
  if(ImGui::Button("Restore native settings"))fb::restore();
 }
 if(!fb::sharpFields.empty()&&fb::layoutOk&&!fb::objects.empty()){if(ImGui::Button("Remove validated native sharpening"))fb::sharpen();}
 else ImGui::TextDisabled("Native sharpening writes locked: separate owner not proven.");
 if(!fb::ownerScanning){if(ImGui::Button("Resolve native sharpening owner (read-only)")){fb::scanning=false;fb::startOwners();}}
 else if(ImGui::Button("Stop sharpening owner scan")){fb::ownerScanning=false;fb::status="Sharpening scan stopped";}
 ImGui::Separator();
 ImGui::TextUnformatted("DLSS Switch v1.3 bridge | select DLSS family in tray first");
 static const char* msg="No request sent";
 const char* labels[]={"Toggle upscaling","Ultra Performance","Performance","Balanced","Quality","Native AA (DLAA if DLSS selected)","Toggle DLSS / FSR"};
 for(int k=0;k<7;k++){if(k%2)ImGui::SameLine();if(ImGui::Button(labels[k])){
 HWND h=FindWindowW(nullptr,L"FC 27 DLSS Switch");
 msg=!h?"Start FC 27 DLSS Switch first":PostMessageW(h,WM_HOTKEY,100+k,0)?"Request queued; verify switch OSD":"Request blocked";}}
 ImGui::TextUnformatted(msg);
 if(ImGui::Button("Test color pass")){enabled=true;settings=GraphicsSettings{};settings.saturation=0;settings.vignette=.85f;}
 ImGui::Text("Read-only scene pipelines: %u",matched.load());
 ImGui::Text("Velocity candidate pipelines: %u",velocitySeen.load());
 ImGui::TextDisabled("Pre-GUI fallback permanently disabled in v0.19 probe.");
 ImGui::Separator();ImGui::TextUnformatted("HUD protection");
 int protect=int(settings.hud);
 const char* protectionModes[]={"Off (final display)","Legacy zones (v0.11)","Scene-difference (strict experimental)"};
 if(ImGui::Combo("Protection mode",&protect,protectionModes,2))settings.hud=float(protect);
 auto flag=[](const char* label,float& v){bool b=v>.5f;if(ImGui::Checkbox(label,&b))v=b?1.f:0.f;};
 settings.preview=0;
 if(ImGui::Button("Scan render targets (8 frames)")){std::lock_guard<std::mutex> guard(hud::lock);hud::candidates.clear();hud::mark=0;hud::budget=8;}
 if(!hud::budget.load()){
 if(ImGui::Button("Before A - RGBA8 (90 frames)")){std::lock_guard<std::mutex> guard(hud::lock);hud::candidates.clear();hud::inputCount=0;hud::mark=1;hud::budget=90;}
 if(ImGui::Button("After B - FP16 (90 frames)")){std::lock_guard<std::mutex> guard(hud::lock);hud::candidates.clear();hud::mark=2;hud::budget=90;}}
 ImGui::TextUnformatted("Passive scan only - no snapshot or draw replay.");
 if(settings.hud>1.5f){
  ImGui::TextWrapped("The first frames teach the capture which queue owns each command list. Compare the captured scene with final output. Changed pixels are protected. If no matching submitted backbuffer snapshot exists, graphics effects are skipped. Verify the preview: green should cover UI, not the pitch.");
  ImGui::SliderFloat("Pixel difference threshold",&settings.hudDiff,.001f,.08f,"%.3f");
  hud::ui();
 }else if(settings.hud>.5f){
  ImGui::TextDisabled("Legacy fallback also protects the pitch inside the zones.");
  ImGui::SliderFloat("Corner width",&settings.side,0,.5f);
  ImGui::SliderFloat("Scoreboard height",&settings.topZone,0,.35f);
  ImGui::SliderFloat("Player bar height",&settings.bottomZone,0,.35f);
  ImGui::SliderFloat("Radar half width",&settings.radar,0,.3f);
  ImGui::SliderFloat("Radar height",&settings.radarHeight,0,.4f);
  ImGui::SliderFloat("Zone feather",&settings.fade,0,.15f);
 }
 hud::active=hud::budget.load()!=0||hud::sceneProbe.load();
 {std::lock_guard<std::mutex> lock(traceLock);ImGui::Text("PS %u | CS %u | skipped %u | candidates %u | remaining %d",psReg.load(),csReg.load(),missReg.load(),unsigned(huntMasks.size()),pending);}
 ImGui::TextUnformatted("Passive only | capture after kickoff");}}
 else {
 bool collectNow=collectCode.load();if(ImGui::Checkbox("Cache new shader bytecode",&collectNow)){collectCode.store(collectNow);if(legion_log){fprintf(legion_log,"HUNTER cache=%d\n",int(collectNow));fflush(legion_log);}}
 ImGui::TextUnformatted("Temporal Hunter - select the actual running mode (labels only)");
 for(int j=1;j<=3;j++){if(ImGui::Button(j==1?"TAA / HUD visible":j==2?"TAA / HUD hidden":"AA off / HUD visible")){std::lock_guard<std::mutex> g(traceLock);if(!pending){phase30=j;huntMode=0;pending=13;}}}
 for(int i=0;i<3;i++){if(i)ImGui::SameLine();if(ImGui::Button(i==0?"Capture TAA":i==1?"Capture DLAA":"Capture DLSS")){std::lock_guard<std::mutex> g(traceLock);if(!pending){huntMode=i;pending=13;if(legion_log){fprintf(legion_log,"HUNTER requested=%d\n",i);fflush(legion_log);}}}}
 {std::lock_guard<std::mutex> g(traceLock);char pathText[4096]={};auto d=huntDir();if(d)WideCharToMultiByte(CP_UTF8,0,d,-1,pathText,4096,nullptr,nullptr);ImGui::TextWrapped("Auto-export: %s",d?pathText:"path unavailable");if(ImGui::Button("Export captured shaders")){std::lock_guard<std::mutex> cache(codeMx);writeHunter();}}
 }
 if(ImGui::Button("Scan DLSS and sharpening fields"))namesProbe();
 if(ImGui::Button("Check DLSS modules")){const bool sl=GetModuleHandleW(L"sl.interposer.dll")!=nullptr,dl=GetModuleHandleW(L"sl.dlss.dll")!=nullptr,ng=GetModuleHandleW(L"nvngx_dlss.dll")!=nullptr;if(legion_log){fprintf(legion_log,"MODULES interposer=%d sl_dlss=%d nvngx_dlss=%d\n",int(sl),int(dl),int(ng));fflush(legion_log);}}
 if(ImGui::Button("Reset color"))settings=GraphicsSettings{};
 ImGui::SliderFloat("Soft bloom",&settings.bloom,0,2);ImGui::SliderFloat("Bloom threshold",&settings.threshold,0,1);ImGui::SliderFloat("Bloom radius",&settings.radius,1,20);
 ImGui::SliderFloat("CA intensity (1 = 100%)",&settings.ca,0,2);
 ImGui::SliderFloat("CA protected center",&settings.pad0,0,1);
 ImGui::SliderFloat("CA smooth falloff",&settings.pad1,0,1);
 ImGui::SliderFloat("CA cap (pixels)",&settings.pad2,0,5);ImGui::SliderFloat("Vignette",&settings.vignette,0,1);
 ImGui::SliderFloat("Peripheral defocus (corner px)",&settings.edgeBlurPx,0.f,4.f);
 ImGui::SliderFloat("Sharpening suppression (EXP)",&settings.sharpSuppression,0.f,1.f,"%.2f");
 ImGui::TextWrapped("Post-process only. Zero disables. Turn HUD preview off to compare.");
 ImGui::SliderFloat("Exposure",&settings.exposure,-1,1);ImGui::SliderFloat("Display lighting",&settings.lighting,0,2);ImGui::SliderFloat("Contrast",&settings.contrast,.5,1.5);
 ImGui::SliderFloat("Saturation",&settings.saturation,0,2);ImGui::SliderFloat("Temperature",&settings.temperature,-1,1);
}

namespace recovery {
struct Row {char type;uintptr_t list;uint64_t id,hash;unsigned x,y,z;};
static Row rows[65536];
static unsigned used=0,lost=0;
static std::mutex guard;
static std::atomic<int> phase{0};
static void logrow(char type,command_list*c,uint64_t id=0,unsigned x=0,unsigned y=0,unsigned z=0){
 if(phase.load()!=2)return;
 std::lock_guard<std::mutex> l(guard);
 if(phase.load()!=2)return;
 if(used>=65536){++lost;return;}
 uint64_t h=0;
 if(type=='B'){std::lock_guard<std::mutex> r(registryMx);auto it=hashes.find(id);if(it!=hashes.end())h=it->second;}
 rows[used++]={type,reinterpret_cast<uintptr_t>(c),id,h,x,y,z};
}
static void bound(command_list*c,pipeline_stage st,pipeline p){logrow('B',c,p.handle,unsigned(st));}
static void rt(command_list*c,uint32_t n,const resource_view*v,resource_view){if(phase.load()==2)logrow('R',c,n&&v?v[0].handle:0,n);}
static void submit(command_queue*q,command_list*c){logrow('Q',c,reinterpret_cast<uintptr_t>(q));}
static void clearlist(command_list*c){logrow('X',c);}
static bool draw(command_list*c,uint32_t n,uint32_t k,uint32_t,uint32_t){logrow('D',c,0,n,k);return false;}
static bool idx(command_list*c,uint32_t n,uint32_t k,uint32_t,int32_t,uint32_t){logrow('I',c,0,n,k);return false;}
static bool cs(command_list*c,uint32_t x,uint32_t y,uint32_t z){logrow('C',c,0,x,y,z);return false;}
static void transitions(command_list*c,uint32_t n,const resource*res,const resource_usage*before,const resource_usage*after){
 if(phase.load()!=2||!res||!before||!after)return;
 for(unsigned i=0;i<n;i++)logrow('T',c,res[i].handle,unsigned(before[i]),unsigned(after[i]));
}
static void ui(effect_runtime*){
 ImGui::TextUnformatted("FC27 v0.33 | TAA / pre-HUD");
 if(!hunterStarted.load()&&ImGui::Button("Track new shader hashes"))hunterStarted.store(true);
 if(!phase.load()&&ImGui::Button("Capture next frame"))phase.store(1);
 ImGui::Text("Hashes %s | phase %d",hunterStarted.load()?"on":"off",phase.load());
}
static void tick(effect_runtime*){
 if(!phase.load())return;
 std::lock_guard<std::mutex> l(guard);
 if(phase.load()==1){used=lost=0;phase.store(2);return;}
 phase.store(0);
 if(!legion_log)return;
 struct State{uint64_t p=0,rt=0,last=0;unsigned reads=0;};
 struct Hit{unsigned score,i;State st;};
 std::unordered_map<uintptr_t,State> states;
 std::vector<Hit> hits;
 for(unsigned i=0;i<used;i++){
 auto &r=rows[i];auto &st=states[r.list];
 if(r.type=='X'){st=State{};continue;}
 if(r.type=='B')st.p=r.id;
 if(r.type=='R')st.rt=r.id;
 if(r.type=='T'){st.last=r.id;if(r.y&unsigned(resource_usage::shader_resource))++st.reads;}
 if(r.type=='C'||r.type=='D'||r.type=='I'){
 unsigned score=0;
 if(r.type=='C'&&r.z==1&&r.x>=40&&r.y>=20)score=40+unsigned(r.x>r.y)*10+std::min(20u,st.reads*4u);
 if(r.type!='C'&&st.rt&&r.y==1&&(r.x==3||r.x==6))score=r.x==3?35:25;
 if(score)hits.push_back({score,i,st});
 st.reads=0;
 }}
 std::stable_sort(hits.begin(),hits.end(),[](const Hit&a,const Hit&b){return a.score>b.score;});
 fprintf(legion_log,"Ranked heuristics: T=resource before/after; last transition is not a confirmed binding\n");
 unsigned nc=0,nd=0;
 for(auto &h:hits){auto &r=rows[h.i];if((r.type=='C'?nc++:nd++)>=48)continue;
 fprintf(legion_log,"CAND %c row=%u score=%u pso=%llx rtv=%llx last=%llx reads=%u xyz=%u,%u,%u\n",r.type,h.i,h.score,(unsigned long long)h.st.p,(unsigned long long)h.st.rt,(unsigned long long)h.st.last,h.st.reads,r.x,r.y,r.z);}
 fprintf(legion_log,"Capture rows=%u dropped=%u | type list id hash x y z\n",used,lost);
 for(unsigned i=0;i<used;i++){auto &r=rows[i];fprintf(legion_log,"%c %llx %llx %016llx %u %u %u\n",r.type,(unsigned long long)r.list,(unsigned long long)r.id,(unsigned long long)r.hash,r.x,r.y,r.z);}
 fflush(legion_log);
}
}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;
 wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(m,p,MAX_PATH);if(n&&n<MAX_PATH){std::wstring path(p,n);path.resize(path.find_last_of(L'.'));legion_log=_wfopen((path+L".log").c_str(),L"w");}
 if(legion_log){fprintf(legion_log,"FC27 Enhanced v0.33 TAA / pre-HUD | no Present fallback\nMetadata trace idle; shader callbacks disabled\n");fflush(legion_log);}
 using reshade::addon_event;
 reshade::register_event<addon_event::barrier>(recovery::transitions);
 reshade::register_event<addon_event::bind_pipeline>(recovery::bound);
 reshade::register_event<addon_event::bind_render_targets_and_depth_stencil>(recovery::rt);
 reshade::register_event<addon_event::execute_command_list>(recovery::submit);
 reshade::register_event<addon_event::reset_command_list>(recovery::clearlist);
 reshade::register_event<addon_event::draw>(recovery::draw);
 reshade::register_event<addon_event::draw_indexed>(recovery::idx);
 reshade::register_event<addon_event::dispatch>(recovery::cs);
 reshade::register_event<addon_event::reshade_present>(recovery::tick);
 reshade::register_overlay("FC27 Enhanced",recovery::ui);
 }else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("FC27 Enhanced",recovery::ui);reshade::unregister_addon(m);if(legion_log)fclose(legion_log);}return TRUE;
}
