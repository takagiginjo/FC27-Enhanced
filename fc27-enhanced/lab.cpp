#define NOMINMAX
#include <windows.h>
#include <MinHook.h>
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>
#include <d3d12.h>
#include <dxcapi.h>
#include <wrl/client.h>
#include <array>
#include <vector>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <shared_mutex>
#include <mutex>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>
#include "shaders.hpp"

using namespace reshade::api;
using Microsoft::WRL::ComPtr;
extern "C" __declspec(dllexport) const char *NAME="FC27 Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="FC27 Enhanced v0.58a Sunshine probe";
namespace {
constexpr uint64_t color_hash=0xac319e858ba8b443ull;
// Live-camera equivalent of color_hash: same two-pass 238x134/119x67 dispatch
// shape, first seen dispatching the instant live play resumes after a replay.
// Candidate found 2026-12-29 from a daylight-match capture; treat as an alias
// of color_hash everywhere until/unless it proves to need separate handling.
constexpr uint64_t color_hash_live=0xccb947cd009171ebull;
static inline bool is_color(uint64_t h){return h==color_hash||h==color_hash_live;}
constexpr uint64_t packed_hash=0x38fd345b1a45dff6ull;
constexpr uint64_t rgb_hash=0x64d8470e58c0a529ull;
constexpr size_t limit_per_device=512;
using Bytes=std::vector<unsigned char>;
using Values=std::array<int,10>; // 100 units per slider value
constexpr Values neutral={0,100,100,0,0,0,0};
constexpr Values preset={0,100,100,22,25,25,0,0,0};
constexpr const wchar_t *keys[]={L"Exposure",L"Saturation",L"Contrast",L"Vignette",L"Defocus",L"CA",L"Tonemap",L"Bloom",L"Mountain",L"Dehalo"};
constexpr const wchar_t *defines[]={L"EXPOSURE_I",L"SATURATION_I",L"CONTRAST_I",L"VIGNETTE_I",L"DEFOCUS_I",L"CA_I",L"TONEMAP_I",L"BLOOM_I",L"MOUNTAIN_I",L"DEHALO_I"};
constexpr int mins[]={-200,0,0,0,0,0,0,0,0,0};
constexpr int maxs[]={200,200,200,100,250,250,100,100,100,100};

static std::wstring folder, ini_path;
static FILE *log_file=nullptr;
static std::mutex log_mutex;
static std::shared_mutex state_mutex;
static std::mutex compiler_mutex;
static thread_local bool internal=false;
struct Internal {
    bool previous=internal;
    Internal(){internal=true;}
    ~Internal(){internal=previous;}
};
static void log(const char *msg, uint64_t hash=0, uint64_t handle=0){
    std::lock_guard<std::mutex> lk(log_mutex);
    if(log_file){std::fprintf(log_file,"[%llu ms T%lu] ",(unsigned long long)GetTickCount64(),GetCurrentThreadId());std::fprintf(log_file,"%s hash=%016llx handle=%016llx\n",msg,
        static_cast<unsigned long long>(hash),static_cast<unsigned long long>(handle));std::fflush(log_file);}
}
static uint64_t fingerprint(const void *p,size_t n){
    uint64_t h=14695981039346656037ull;auto b=static_cast<const unsigned char*>(p);
    while(n--){h^=*b++;h*=1099511628211ull;}return h;
}
static HMODULE compiler_module=nullptr, validator_module=nullptr;
static ComPtr<IDxcCompiler3> compiler;
static std::string shader_error;
static bool load_compiler(){
    if(compiler)return true;
    // Load the packaged compiler by absolute path, never from current working directory.
    const auto dir=folder+L"FC27-DXC\\";
    if(!validator_module)validator_module=LoadLibraryExW((dir+L"dxil.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if(!compiler_module)compiler_module=LoadLibraryExW((dir+L"dxcompiler.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if(!compiler_module){shader_error="Missing FC27-DXC/dxcompiler.dll";return false;}
    auto create=reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(compiler_module,"DxcCreateInstance"));
    if(!create||FAILED(create(CLSID_DxcCompiler,IID_PPV_ARGS(compiler.ReleaseAndGetAddressOf())))){
        shader_error="DXC initialization failed";return false;
    }
    return true;
}
static const std::string compensated=[](){
std::string h=color_source;
auto pos=h.find("float3 visual=rgb;");
if(pos!=std::string::npos)h.insert(pos+18,R"FX(
#if DEHALO_I > 0
float2 dx=float2(b.x,0),dy=float2(0,b.y);
float3 avg4=(t0.SampleLevel(s0,uv+dx,mip).rgb+t0.SampleLevel(s0,uv-dx,mip).rgb+t0.SampleLevel(s0,uv+dy,mip).rgb+t0.SampleLevel(s0,uv-dy,mip).rgb)*0.25;
visual+=clamp(avg4-rgb,-0.08,0.08)*(DEHALO_I*0.006);
#endif
)FX");return h;}();
static Bytes compile(const char *source,const wchar_t* entry,const wchar_t* profile,const Values* values=nullptr){
    std::lock_guard<std::mutex> lock(compiler_mutex);
    shader_error.clear();
    if(!load_compiler()){log(shader_error.c_str());return {};}
    std::vector<std::wstring> args={L"-E",entry,L"-T",profile,L"-O3",L"-Ges"};
    if(values)for(size_t i=0;i<values->size();++i){args.emplace_back(L"-D");args.push_back(std::wstring(defines[i])+L"="+std::to_wstring((*values)[i]));}
    std::vector<LPCWSTR> argv;for(auto &a:args)argv.push_back(a.c_str());
    DxcBuffer buffer={source,std::strlen(source),DXC_CP_UTF8};
    ComPtr<IDxcResult> result; HRESULT hr=compiler->Compile(&buffer,argv.data(),static_cast<UINT32>(argv.size()),nullptr,IID_PPV_ARGS(result.GetAddressOf()));
    HRESULT status=E_FAIL;
    if(SUCCEEDED(hr)&&result)result->GetStatus(&status);
    if(FAILED(status)){
        ComPtr<IDxcBlobUtf8> err;
        if(result)result->GetOutput(DXC_OUT_ERRORS,IID_PPV_ARGS(err.GetAddressOf()),nullptr);
        shader_error=err&&err->GetStringLength()?err->GetStringPointer():"DXC compilation failed";
        log(shader_error.c_str());return {};
    }
    ComPtr<IDxcBlob> obj;
    if(FAILED(result->GetOutput(DXC_OUT_OBJECT,IID_PPV_ARGS(obj.GetAddressOf()),nullptr))||!obj||obj->GetBufferSize()<32){
        shader_error="DXC object missing";log(shader_error.c_str());return {};
    }
    const auto *p=static_cast<const unsigned char*>(obj->GetBufferPointer());
    if(std::memcmp(p,"DXBC",4)!=0){shader_error="Invalid shader container";log(shader_error.c_str());return {};}
    return Bytes(p,p+obj->GetBufferSize());
}
struct Match {
    device *dev=nullptr;
    uint64_t hash=0;
    pipeline_layout layout={};
    ComPtr<ID3D12RootSignature> root;
    pipeline alt={};
};
struct DeviceData {std::vector<pipeline> owned;};
static std::unordered_map<uint64_t,Match> matches;
static std::unordered_map<device*,DeviceData> devices;
static Bytes active_color, packed_shader, rgb_shader;
static Values applied=neutral;
static bool sharpen_compiled=false;
static std::atomic<bool> enabled{true},remove_sharp{false};
static std::atomic<uint64_t> color_hits{0},packed_hits{0},rgb_hits{0};
static std::atomic<uint64_t> color_seen{0},packed_seen{0},rgb_seen{0};
static std::atomic<unsigned> failures{0};
static Values ui_values=neutral;
static bool ui_enabled=true,ui_sharp=false;
static std::string ui_status="Neutral (stock scene shader)";
static bool pending=false;
static ULONGLONG last_change=0;

static void read_ini(){
    for(size_t i=0;i<ui_values.size();++i)
        ui_values[i]=std::clamp(static_cast<int>(GetPrivateProfileIntW(L"Graphics",keys[i],preset[i],ini_path.c_str())),mins[i],maxs[i]);
    ui_enabled=GetPrivateProfileIntW(L"Graphics",L"Enabled",1,ini_path.c_str())!=0;
    ui_sharp=GetPrivateProfileIntW(L"Graphics",L"RemoveSharpening",0,ini_path.c_str())!=0;
    enabled.store(ui_enabled);remove_sharp.store(ui_sharp);
    pending=ui_values!=neutral;last_change=GetTickCount64();
}
static void save_ini(){
    for(size_t i=0;i<ui_values.size();++i)
        WritePrivateProfileStringW(L"Graphics",keys[i],std::to_wstring((pending?ui_values:applied)[i]).c_str(),ini_path.c_str());
    WritePrivateProfileStringW(L"Graphics",L"Enabled",ui_enabled?L"1":L"0",ini_path.c_str());
    WritePrivateProfileStringW(L"Graphics",L"RemoveSharpening",ui_sharp?L"1":L"0",ini_path.c_str());
}
static bool retain(device *d,pipeline p){
    auto &list=devices[d].owned;
    if(list.size()>=limit_per_device)return false;
    list.push_back(p);return true;
}
// state_mutex is held; D3D12 PSO references are retained until device destruction,
// since previously recorded or submitted command lists can still refer to them.
static pipeline make_color(Match &m,const Bytes &code){
    if(code.empty()||!m.layout.handle||devices[m.dev].owned.size()>=limit_per_device)return {};
    shader_desc shader={};shader.code=code.data();shader.code_size=code.size();
    pipeline_subobject sub={pipeline_subobject_type::compute_shader,1,&shader};
    pipeline p={};Internal guard;
    if(!m.dev->create_pipeline(m.layout,1,&sub,&p)||!p.handle){
        ++failures;log("Color PSO creation failed; stock retained",m.hash);return {};
    }
    retain(m.dev,p);log("Color PSO created",m.hash,p.handle);return p;
}
static unsigned diag=0;
static void init_device(device *d){
    if(d->get_api()!=device_api::d3d12)return;
    std::unique_lock<std::shared_mutex> lk(state_mutex);
    devices.try_emplace(d);
    if(diag==3&&remove_sharp.load()&&!sharpen_compiled){
sharpen_compiled=true;
packed_shader=compile(sharpen_source,L"Packed",L"ps_6_0");
rgb_shader=compile(sharpen_source,L"Rgb",L"ps_6_0");}
}
static bool suppress(device*d,pipeline_layout layout,uint32_t n,const pipeline_subobject* subs){
if(!subs||!remove_sharp.load()||d->get_api()!=device_api::d3d12)return false;
for(uint32_t i=0;i<n;i++){
auto &sub=subs[i];if(sub.type!=pipeline_subobject_type::pixel_shader||sub.count!=1||!sub.data)continue;
auto sh=static_cast<shader_desc*>(sub.data);if(!sh->code)continue;
auto h=fingerprint(sh->code,sh->code_size);if(h!=packed_hash&&h!=rgb_hash)continue;
auto &code=h==packed_hash?packed_shader:rgb_shader;if(code.empty())continue;
sh->code=code.data();sh->code_size=code.size();log("Sharpen replacement requested",h,layout.handle);
if(h==packed_hash)++packed_hits;else ++rgb_hits;return true;}
return false;}
static std::atomic<uint64_t> temporal[2]{},counts52[2]{},dims52[2]{};
static std::mutex dispatch_shape_mutex;
static std::unordered_set<uint64_t> dispatch_shapes;
static std::atomic<bool> waiting_for_scene_logged{false};
static thread_local command_list* last52=nullptr;
static thread_local int selected52=-1;
// FC27 0x6AEBFED2 only. Resolve the view flags from the engine's field table.
namespace quality {
using Address=uintptr_t;
static Address base=0,end=0,cursor=0;
static unsigned flags[3]{};
static std::atomic<unsigned> samples{0};
static std::atomic<bool> armed{false};
static const char *status="Waiting for 67% at 1080p";
static bool read(Address a,void *dst,size_t n){
 SIZE_T got=0;
 return ReadProcessMemory(GetCurrentProcess(),reinterpret_cast<void*>(a),dst,n,&got)&&got==n;
}
template<class T> static T get(Address a){T v{};read(a,&v,sizeof(v));return v;}
static bool named(Address entry,const char *key){
 auto s=get<Address>(entry);
 char buf[64]{};
 return s>=base&&s+64<=end&&read(s,buf,strlen(key)+1)&&!strcmp(buf,key);
}
static bool resolve(Address entry){
 if(!named(entry,"TemporalUpsampleMode"))return false;
 const char *names[]={"FinalPostEnable","SkyRenderEnable","DistortionEnable","FrameSynthesisMode","NvidiaFrameGenerationMode"};
 unsigned offsets[5]{};
 for(int dir:{-1,1})for(int j=1;j<300;j++){
   Address f=entry+dir*j*32;
   auto name=get<Address>(f),type=get<Address>(f+24);
   unsigned off=get<unsigned>(f+16);
   if(name<base||name>=end||type<base||type>=end||off>=744)break;
   for(int k=0;k<5;k++)if(named(f,names[k]))offsets[k]=off;
 }
 if(offsets[3]!=448||offsets[4]!=368)return false;
 for(int k=0;k<3;k++){if(offsets[k]<8)return false;flags[k]=offsets[k];}
 return true;
}
static bool known(Address v){return v==base+0x96fbcf0||v==base+0xaed3ca0||v==base+0xaed3c70;}
static bool valid(Address a,Address v,unsigned up,unsigned fs){
 unsigned char data[744];
 if(!read(a,data,sizeof(data)))return false;
 auto word=[&](int n){unsigned x;memcpy(&x,data+n,4);return x;};
 return !memcmp(data,&v,8)&&known(v)&&word(204)==up&&word(448)==fs&&word(368)==0
   &&data[flags[0]]==1&&data[flags[1]]==1&&data[flags[2]]==1;
}
static bool change(Address a,Address v){
 __try{
   auto up=reinterpret_cast<volatile LONG*>(a+204);
   auto fs=reinterpret_cast<volatile LONG*>(a+448);
   if(!valid(a,v,0x804,0)||InterlockedCompareExchange(up,0x403,0x804)!=0x804)return false;
   if(valid(a,v,0x403,0)&&InterlockedCompareExchange(fs,2,0)==0)return true;
   if(get<Address>(a)==v&&*fs==0)InterlockedCompareExchange(up,0x804,0x403);
 } __except(EXCEPTION_EXECUTE_HANDLER){}
 return false;
}
static void tick(effect_runtime *rt){
 static bool done=false,layout=false;
 static unsigned stable=0,changed=0;
 static ULONGLONG started=0;
 static std::vector<std::pair<Address,Address>> pendingViews, watched;
 static ULONGLONG nextWatch=0;
 static unsigned watchCount=0;
 if(done||!armed.load()||rt->get_device()->get_api()!=device_api::d3d12)return;
 if(changed){
 auto now=GetTickCount64();if(now<nextWatch)return;nextWatch=now+1000;
 for(auto item:watched){
 unsigned up=0,fs=0;bool alive=get<Address>(item.first)==item.second;
 bool readable=alive&&read(item.first+204,&up,4)&&read(item.first+448,&fs,4);
 char msg[200];std::snprintf(msg,sizeof(msg),"Quality persistence sample=%u readable=%d up=%x fs=%u vtableRVA=%llx temporal=%llu/%llu",watchCount,int(readable),up,fs,(unsigned long long)(item.second-base),(unsigned long long)counts52[0].load(),(unsigned long long)counts52[1].load());
 log(msg,0,item.first);
 }
 if(++watchCount>=60){done=true;status="Persistence observation complete";}
 return;
 }
 if(!ui_enabled||!samples.exchange(0)){stable=0;return;}
 if(++stable<15)return;
 if(!base){
   base=Address(GetModuleHandleW(nullptr));
   auto nt=base+get<unsigned>(base+60);
   end=base+get<unsigned>(nt+80);
   if(get<unsigned>(nt+8)!=0x6aebfed2||end<=base+0xaed3ca0||!GetModuleHandleW(L"_nvngx.dll")){
     done=true;status="Build or NGX host mismatch";log(status);return;
   }
   cursor=base;started=GetTickCount64();status="Looking for main view";log("67% early activation - checking engine layout");
 }
 if(GetTickCount64()-started>45000){done=true;status="Quality search timed out";log(status,0,changed);return;}
 for(auto item:pendingViews)if(change(item.first,item.second)){
   watched.push_back(item);++changed;log("Quality requested - settings readback (1 = matched)",0x403,valid(item.first,item.second,0x403,2));
   status="Quality requested - evaluation unverified";
 }
 pendingViews.clear();if(changed)return;
 static std::vector<Address> block(32768);
 for(int step=0;step<48;step++){
   MEMORY_BASIC_INFORMATION m{};
   if((!layout&&cursor>=end)||!VirtualQuery((void*)cursor,&m,sizeof(m))){
     done=true;if(!changed)status=layout?"No eligible main view":"Field layout unavailable";
     log(status,0,changed);return;
   }
   Address limit=Address(m.BaseAddress)+m.RegionSize;
   if(limit<=cursor){done=true;return;}
   if(m.State!=MEM_COMMIT||(m.Protect&(PAGE_GUARD|PAGE_NOACCESS))||
      (layout?(m.Type!=MEM_PRIVATE||m.Protect!=PAGE_READWRITE):m.Type!=MEM_IMAGE)){cursor=limit;continue;}
   size_t bytes=std::min<size_t>(limit-cursor,block.size()*8);
   Address start=cursor;cursor+=bytes;
   if(!read(start,block.data(),bytes))continue;
   for(size_t i=0;i<bytes/8;i++){
     auto a=start+i*8,v=block[i];
     if(!layout){
       if(unsigned(v)==204&&resolve(a-16)){layout=true;cursor=65536;log("Main view layout matched");return;}
     }else if(!(a%16)&&known(v)&&valid(a,v,0x804,0)&&pendingViews.size()<32)
       pendingViews.emplace_back(a,v);
   }
   if(!pendingViews.empty()||step>=7)return;
 }
}
}

static std::mutex sun_mutex;
static std::atomic<bool> sun_enabled{false};
static std::unordered_map<uint64_t,uint64_t> sun_hashes;
struct SunBinding {uint64_t hash=0;bool replaced=false;};
static thread_local command_list* sun_cmd=nullptr;
static thread_local SunBinding sun_binding;
static std::atomic<uint64_t> sun_color{0},sun_replaced{0};
static void sun_dispatch(command_list*c,uint32_t x,uint32_t y,uint32_t z){
 if(!sun_enabled.load(std::memory_order_relaxed)||internal||sun_cmd!=c||!sun_binding.hash)return;
 if(is_color(sun_binding.hash)){++sun_color;if(sun_binding.replaced)++sun_replaced;}
 if(z!=1||x<100||y<60)return;
 static thread_local std::unordered_set<uint64_t> seen;
 uint64_t key=sun_binding.hash^(uint64_t(x)<<32)^uint64_t(y)^(sun_binding.replaced?1ULL<<63:0);
 if(seen.size()<2048&&seen.insert(key).second){
 char b[160];std::snprintf(b,sizeof(b),"Sunshine dispatch %u x %u x %u replaced=%d",x,y,z,int(sun_binding.replaced));log(b,sun_binding.hash);}
}
static bool dispatch52(command_list*c,uint32_t x,uint32_t y,uint32_t z){
 sun_dispatch(c,x,y,z);
 int i=selected52;if(i<0||last52!=c||internal)return false;
 static std::atomic<uint32_t> depths[2]{};
 static std::atomic<int> lastVariant{-1};
 if(x==161&&y==91&&z==1)++quality::samples;
 auto n=++counts52[i];
 const uint64_t xy=(uint64_t(x)<<32)|y;
 auto old=dims52[i].exchange(xy);
 auto oz=depths[i].exchange(z);
 auto prev=lastVariant.exchange(i);
 uint64_t shape=(uint64_t(i)<<62)^(uint64_t(x)<<32)^(uint64_t(y)<<1)^uint64_t(z);
 bool first_shape=false;{std::lock_guard<std::mutex> lk(dispatch_shape_mutex);first_shape=dispatch_shapes.insert(shape).second;}
 if(n<=4||first_shape||n%1200==0){
 char b[192];std::snprintf(b,sizeof(b),"Temporal %d dispatch %u x %u x %u call=%llu %s",i,x,y,z,(unsigned long long)n,old!=xy||oz!=z?"dimensions changed":prev!=i?"variant switch":"sample");
 log(b,i?0x68ac43c82edb9cbcULL:0x50d9c35dc75c882aULL,temporal[i].load());}
 return false;
}
static void reset52(command_list*c){if(last52==c)selected52=-1;if(sun_cmd==c)sun_binding={};}
static void init_pipeline(device*d,pipeline_layout layout,uint32_t count,const pipeline_subobject *subs,pipeline p){
    if(internal||d->get_api()!=device_api::d3d12||!p.handle||!layout.handle)return;
    if(!subs)return;
    uint64_t hash=0;uint32_t slot=0;
    for(uint32_t i=0;i<count;i++){
        const auto &sub=subs[i];
        if(sub.count!=1||!sub.data||(sub.type!=pipeline_subobject_type::compute_shader))continue;
        const auto &s=*static_cast<const shader_desc*>(sub.data);
        if(!s.code||!s.code_size)continue;
        uint64_t h=fingerprint(s.code,s.code_size);
        if(diag==3){std::lock_guard<std::mutex> lk(sun_mutex);sun_hashes[p.handle]=h;}
        if(diag==3&&(h==0x50d9c35dc75c882aULL||h==0x68ac43c82edb9cbcULL))temporal[h==0x50d9c35dc75c882aULL?0:1]=p.handle;
        if(is_color(h)||h==packed_hash||h==rgb_hash||h==0x50d9c35dc75c882aULL||h==0x68ac43c82edb9cbcULL||h==0xeb7760bc74752baaULL)log("Target layout",h,layout.handle);
        if((sub.type==pipeline_subobject_type::compute_shader&&is_color(h))||
            (sub.type==pipeline_subobject_type::pixel_shader&&(h==packed_hash||h==rgb_hash))){hash=h;slot=i;break;}
    }
    if(!is_color(hash))return;
    log("Compute match before tracking",hash,p.handle);
    if(diag==1)return;
    std::unique_lock<std::shared_mutex> lk(state_mutex);
    if(matches.find(p.handle)!=matches.end())return;
    Match m;m.dev=d;m.hash=hash;m.layout=layout;
    m.root=reinterpret_cast<ID3D12RootSignature*>(layout.handle);
    log("Native shader matched",hash,p.handle);
    ++color_seen;
    // Carry the active preset onto pipelines created after startup (match intro, replay, resolution changes).
    if(!active_color.empty())m.alt=make_color(m,active_color);
    matches.emplace(p.handle,std::move(m));
}
static void destroy_pipeline(device*,pipeline p){
    if(internal)return;
    {std::lock_guard<std::mutex> lk(sun_mutex);sun_hashes.erase(p.handle);}
    for(auto &t:temporal){auto expected=p.handle;t.compare_exchange_strong(expected,0);}
    // Drop the lookup, but retain our PSO until device teardown.
    std::unique_lock<std::shared_mutex> lk(state_mutex);if(matches.erase(p.handle))log("Color destroyed",color_hash,p.handle);
}
static void destroy_device(device *d){
    std::vector<pipeline> owned;
    {
        std::unique_lock<std::shared_mutex> lk(state_mutex);
        for(auto i=matches.begin();i!=matches.end();){if(i->second.dev==d)i=matches.erase(i);else ++i;}
        auto i=devices.find(d);if(i!=devices.end()){owned=std::move(i->second.owned);devices.erase(i);}
    }
    Internal guard;for(auto p:owned)d->destroy_pipeline(p);
}
static void bind(command_list *cmd,pipeline_stage stages,pipeline p){
    if(sun_enabled.load(std::memory_order_relaxed)&&!internal&&(stages==pipeline_stage::all||stages==pipeline_stage::all_compute)){sun_cmd=cmd;sun_binding={};std::lock_guard<std::mutex> lk(sun_mutex);auto i=sun_hashes.find(p.handle);if(i!=sun_hashes.end())sun_binding.hash=i->second;}
    if(!internal){last52=cmd;selected52=!p.handle?-1:p.handle==temporal[0].load()?0:p.handle==temporal[1].load()?1:-1;}
    if(internal||!enabled.load(std::memory_order_relaxed)||!p.handle||
        (stages!=pipeline_stage::all&&stages!=pipeline_stage::all_graphics&&stages!=pipeline_stage::all_compute))return;
    std::shared_lock<std::shared_mutex> lk(state_mutex);
    auto it=matches.find(p.handle);if(it==matches.end()||!it->second.alt.handle)return;
    const auto &m=it->second;
    if(!is_color(m.hash)&&!remove_sharp.load(std::memory_order_relaxed))return;
    // 'all' deliberately avoids changing blend factor or primitive topology in ReShade's D3D12 implementation.
    if(cmd->get_device()!=m.dev||stages==pipeline_stage::all_graphics)return;
    Internal guard;
    if(!color_hits.load())log("First color bind begin",m.hash,m.alt.handle);
    reinterpret_cast<ID3D12GraphicsCommandList*>(cmd->get_native())->SetPipelineState(reinterpret_cast<ID3D12PipelineState*>(m.alt.handle));
    if(!color_hits.load())log("First color bind returned",m.hash,m.alt.handle);
    if(is_color(m.hash)){++color_hits;sun_binding.replaced=true;}else if(m.hash==packed_hash)++packed_hits;else ++rgb_hits;
}
static void apply_values(){
    pending=false;
    if(ui_values==applied&&ui_values==neutral)return;
    Bytes code;
    if(ui_values!=neutral){
        code=compile(compensated.c_str(),L"csSingleMip",L"cs_6_0",&ui_values);
        if(code.empty()){ui_status="Shader compile failed; previous settings retained. See log.";return;}
    }
    std::unique_lock<std::shared_mutex> lk(state_mutex);
    if(matches.empty()){ui_status="No scene pipeline yet; retry Apply after kickoff";return;}
    // Commit all new variants together, or keep the previous settings.
    std::unordered_map<device*,size_t> needs;
    for(auto &it:matches)if(is_color(it.second.hash)&&!code.empty())++needs[it.second.dev];
    for(auto &it:needs)if(devices[it.first].owned.size()+it.second>limit_per_device){
        ui_status="Safe PSO cache limit reached; restart game for further changes.";return;
    }
    std::vector<std::pair<Match*,pipeline>> next;
    for(auto &it:matches)if(is_color(it.second.hash)){
        auto p=make_color(it.second,code);
        if(!code.empty()&&!p.handle){ui_status="Native PSO creation failed; previous settings retained.";return;}
        next.emplace_back(&it.second,p);
    }
    for(auto &it:next)it.first->alt=it.second;
    active_color=std::move(code);applied=ui_values;
    ui_status=applied==neutral?"Neutral (stock scene shader)":"Applied to the native scene pipeline";
    save_ini();
    log("Graphics values applied",color_hash);
}
struct NVSDK_NGX_Parameter;
static std::atomic<int> ngx53{0};

// Observe actual NGX calls, preserving arguments and return codes.
namespace ngx57 {
using Create=int (__cdecl *)(ID3D12GraphicsCommandList*,int,void*,void**);
using Eval=int (__cdecl *)(ID3D12GraphicsCommandList*,const void*,const void*,void*);
using Release=int (__cdecl *)(void*);
static Create create=nullptr;static Eval eval=nullptr;static Release release=nullptr;
static std::atomic<uint64_t> nc{0},ne{0},nr{0};
static std::mutex install_mutex;
static bool installed=false,attempted=false;
static int __cdecl on_create(ID3D12GraphicsCommandList* c,int feature,void* p,void** h){
 int rc=create(c,feature,p,h);++nc;
 char msg[128];std::snprintf(msg,sizeof(msg),"NGX CreateFeature feature=%d result=%08x",feature,unsigned(rc));
 log(msg,0,rc==1&&h?reinterpret_cast<uintptr_t>(*h):0);return rc;
}
static int __cdecl on_eval(ID3D12GraphicsCommandList* c,const void* h,const void* p,void* cb){
 int rc=eval(c,h,p,cb);auto n=++ne;
 if(n<=4||n%600==0||rc!=1){char msg[128];std::snprintf(msg,sizeof(msg),"NGX EvaluateFeature call=%llu result=%08x",(unsigned long long)n,unsigned(rc));log(msg,0,reinterpret_cast<uintptr_t>(h));}return rc;
}
static int __cdecl on_release(void* h){int rc=release(h);++nr;log("NGX ReleaseFeature",unsigned(rc),reinterpret_cast<uintptr_t>(h));return rc;}
static void tick(){
 std::lock_guard<std::mutex> lk(install_mutex);
 if(attempted)return;
 HMODULE m=nullptr;if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN,L"_nvngx.dll",&m))return;
 attempted=true;
 auto init=MH_Initialize();if(init!=MH_OK&&init!=MH_ERROR_ALREADY_INITIALIZED){log("NGX hook initialization failed",init);return;}
 auto hook=[&](const char* name,LPVOID detour,LPVOID* original){
 auto target=reinterpret_cast<LPVOID>(GetProcAddress(m,name));if(!target){log(name,0);return;}
 auto rc=MH_CreateHook(target,detour,original);if(rc==MH_OK)rc=MH_EnableHook(target);
 log(name,unsigned(rc),reinterpret_cast<uintptr_t>(target));
 };
 hook("NVSDK_NGX_D3D12_CreateFeature",reinterpret_cast<LPVOID>(&on_create),reinterpret_cast<LPVOID*>(&create));
 hook("NVSDK_NGX_D3D12_EvaluateFeature",reinterpret_cast<LPVOID>(&on_eval),reinterpret_cast<LPVOID*>(&eval));
 hook("NVSDK_NGX_D3D12_ReleaseFeature",reinterpret_cast<LPVOID>(&on_release),reinterpret_cast<LPVOID*>(&release));
 installed=true;
}
}

static void probe53(){
 static std::atomic<ULONGLONG> next{0};
 auto now=GetTickCount64(),due=next.load();
 if(ngx53.load()==3||now<due||!next.compare_exchange_strong(due,now+5000))return;
 static bool opt=GetPrivateProfileIntW(L"DLSS",L"ProbeHost",0,ini_path.c_str())!=0;
 using Query=int (__cdecl *)(NVSDK_NGX_Parameter**);
 using Release=int (__cdecl *)(NVSDK_NGX_Parameter*);
 for(auto name:{L"_nvngx.dll",L"nvngx.dll",L"nvngx_dlss.dll"}){
 HMODULE mod=nullptr;if(!GetModuleHandleExW(0,name,&mod))continue;
 auto q=reinterpret_cast<Query>(GetProcAddress(mod,"NVSDK_NGX_D3D12_GetCapabilityParameters"));
 auto freeParams=reinterpret_cast<Release>(GetProcAddress(mod,"NVSDK_NGX_D3D12_DestroyParameters"));
 auto ev=GetProcAddress(mod,"NVSDK_NGX_D3D12_EvaluateFeature");
 auto create=GetProcAddress(mod,"NVSDK_NGX_D3D12_CreateFeature");
 char msg[180];std::snprintf(msg,sizeof(msg),"DLSS host %ls query=%d destroy=%d create=%d eval=%d",name,int(q!=nullptr),int(freeParams!=nullptr),int(create!=nullptr),int(ev!=nullptr));log(msg);
 if(q&&freeParams){
 ngx53.store(2);
 if(opt){
 NVSDK_NGX_Parameter *params=nullptr;
 auto hr=q(&params);log("DLSS host capability query result",unsigned(hr));
 if(hr==1&&params){auto rc=freeParams(params);log("DLSS parameter release",unsigned(rc));ngx53.store(3);}
 }
 FreeLibrary(mod);return;
 }
 FreeLibrary(mod);
 }
 if(ngx53.exchange(1)==0)log("DLSS host query exports unavailable; native temporal retained");
}
static bool main_runtime(effect_runtime*rt){
 if(!rt||!rt->get_device()||rt->get_device()->get_api()!=device_api::d3d12)return false;
 auto buffer=rt->get_back_buffer(0);if(!buffer.handle)return false;
 auto d=rt->get_device()->get_resource_desc(buffer);
 return d.texture.width>=640&&d.texture.height>=360;
}
static void auto_apply(effect_runtime*rt){
 if(diag!=3||!main_runtime(rt))return;
 if(counts52[0].load()>120||counts52[1].load()>120)probe53();
 if(!ui_enabled||!pending||GetTickCount64()-last_change<160)return;
 {std::shared_lock<std::shared_mutex> lk(state_mutex);if(matches.empty()){
   if(!waiting_for_scene_logged.exchange(true))log("Startup graphics activation waiting for matched scene shader");
   return;
 }}
 apply_values();
}
static void present55(effect_runtime *rt){
 if(!main_runtime(rt))return;
 auto_apply(rt);
 if(rt&&rt->get_device()->get_api()==device_api::d3d12){static bool observe=GetPrivateProfileIntW(L"DLSS",L"ObserveNGX",0,ini_path.c_str())!=0;if(observe)ngx57::tick();}
 if(!quality::armed.load()||rt->get_device()->get_api()!=device_api::d3d12)return;
 auto desc=rt->get_device()->get_resource_desc(rt->get_back_buffer(0));
 if(desc.texture.width==1920&&desc.texture.height==1080)quality::tick(rt);
 else quality::samples.store(0);
}
static void overlay(effect_runtime*rt){
    if(!main_runtime(rt))return;
    ImGui::TextUnformatted("FC27 Enhanced v0.58a Sunshine probe");
    ImGui::Text("Diagnostic mode %u",diag);
    bool capture=sun_enabled.load();
    if(ImGui::Checkbox("Sunshine capture (enable after kickoff)",&capture)){sun_enabled.store(capture);log(capture?"Sunshine capture enabled":"Sunshine capture disabled");}
    ImGui::Text("Color dispatches: %llu / replaced %llu",(unsigned long long)sun_color.load(),(unsigned long long)sun_replaced.load());
    if(diag<3){ImGui::TextUnformatted("Isolation test: enhancements disabled.");return;}
    if(ImGui::CollapsingHeader("Temporal scope / dispatch activity")){
        static uint64_t prev[2]={};
        for(int i=0;i<2;i++){auto n=counts52[i].load(),d=dims52[i].load();
        ImGui::Text("Resolve %d: %llu calls | groups %u x %u",i,(unsigned long long)n,unsigned(d>>32),unsigned(d));
        ImGui::ProgressBar(n!=prev[i]?1.f:0.f,ImVec2(-1,12),n!=prev[i]?"Active":"Idle");prev[i]=n;}
        ImGui::TextWrapped("Dispatch activity only, not pixel velocity.");
    }
    if(ImGui::Checkbox("Enable enhancements",&ui_enabled)){enabled.store(ui_enabled);if(ui_enabled&&ui_values!=applied)pending=true;save_ini();}

    if(ImGui::Checkbox("Suppress native sharpening (restart required)",&ui_sharp))save_ini();
    ImGui::Text("Sharpen replacement requests: packed %llu / RGB %llu",(unsigned long long)packed_hits.load(),(unsigned long long)rgb_hits.load());
    const char* labels[]={"Exposure (EV)","Saturation","Contrast","Vignette","Defocus","Chromatic aberration","Filmic tonemap blend","Highlight bloom","Mountain Morning inspired","Sharpen compensation"};
    bool changed=false;
    for(size_t i=0;i<ui_values.size();++i){
        float v=ui_values[i]*0.01f;
        if(ImGui::SliderFloat(labels[i],&v,mins[i]*0.01f,maxs[i]*0.01f,"%.2f")){
            ui_values[i]=static_cast<int>(std::lround(v*100.0f));changed=true;
        }
    }
    if(ImGui::Button("Neutral / stock")){ui_values=neutral;changed=true;}
    ImGui::SameLine();if(ImGui::Button("Subtle enhanced preset")){ui_values=preset;changed=true;}
    if(changed){pending=true;last_change=GetTickCount64();}
    auto_apply(rt);
    ImGui::Text("DLSS host: %s",ngx53==3?"query succeeded":ngx53==2?"exports found":ngx53==1?"no query API":"waiting");
    if(ui_enabled&&ImGui::Button("Apply now"))apply_values();
    ImGui::TextWrapped("%s",pending?"Updating after a short pause...":ui_status.c_str());
    ImGui::Separator();
    ImGui::Text("Native color: %llu matched / %llu replaced",(unsigned long long)color_seen.load(),(unsigned long long)color_hits.load());


    ImGui::Text("PSO creation failures: %u",failures.load());
    ImGui::Text("NGX calls: create %llu / evaluate %llu / release %llu",(unsigned long long)ngx57::nc.load(),(unsigned long long)ngx57::ne.load(),(unsigned long long)ngx57::nr.load());
}
}
BOOL APIENTRY DllMain(HMODULE mod,DWORD reason,LPVOID){
    if(reason==DLL_PROCESS_ATTACH){
        if(!reshade::register_addon(mod))return FALSE;
        wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(mod,p,MAX_PATH);
        if(n&&n<MAX_PATH){folder.assign(p,n);folder.resize(folder.find_last_of(L"\\/")+1);}
        ini_path=folder+L"FC27-Enhanced.ini";
        log_file=_wfopen((folder+L"FC27-Enhanced.log").c_str(),L"w");
        log("FC27 Enhanced v0.58a Sunshine probe");
        read_ini();
        quality::armed.store(false); // observation only, ignore legacy setting
        // Pin addon because NGX detours remain active until process exit.
        HMODULE pinned=nullptr;GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,reinterpret_cast<LPCWSTR>(&ngx57::tick),&pinned);
        log("Experimental Quality armed",0,quality::armed.load());
        diag=GetPrivateProfileIntW(L"Diagnostics",L"Mode",3,ini_path.c_str());
        if(diag>3)diag=0;
        log("Diagnostic mode (handle = mode)",0,diag);
        using reshade::addon_event;
        if(diag==1)reshade::register_event<addon_event::init_pipeline>(init_pipeline);
        if(diag>=2){
        reshade::register_event<addon_event::init_device>(init_device);
        reshade::register_event<addon_event::destroy_device>(destroy_device);

        reshade::register_event<addon_event::init_pipeline>(init_pipeline);
        reshade::register_event<addon_event::destroy_pipeline>(destroy_pipeline);
        }
        if(diag==3&&remove_sharp.load())reshade::register_event<addon_event::create_pipeline>(suppress);
        if(diag==3)reshade::register_event<addon_event::bind_pipeline>(bind);
        if(diag==3){reshade::register_event<addon_event::dispatch>(dispatch52);reshade::register_event<addon_event::reset_command_list>(reset52);}
        if(diag==3){
            // Present runs even when the ReShade GUI is closed and no effect chain is active.
            reshade::register_event<addon_event::reshade_present>(present55);
            reshade::register_event<addon_event::reshade_begin_effects>([](effect_runtime*rt, command_list*, resource_view, resource_view){auto_apply(rt);});
        }
        reshade::register_overlay("FC27 Enhanced",overlay);
    }else if(reason==DLL_PROCESS_DETACH){
        reshade::unregister_overlay("FC27 Enhanced",overlay);
        reshade::unregister_event<reshade::addon_event::reshade_present>(present55);
        reshade::unregister_addon(mod);
        if(log_file){std::fclose(log_file);log_file=nullptr;}
    }
    return TRUE;
}