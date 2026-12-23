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

#include <atomic>
extern "C" __declspec(dllexport) const char *NAME="FC27 Enhanced";
extern "C" __declspec(dllexport) const char *DESCRIPTION="Resource Hunter v0.40";
static FILE* legion_log=nullptr;
static std::vector<unsigned char> replacement;
static uint64_t fingerprint(const void*p,size_t n){uint64_t h=14695981039346656037ull;auto b=(const unsigned char*)p;while(n--){h^=*b++;h*=1099511628211ull;}return h;}
static bool replace_color(device*d,pipeline_layout,uint32_t n,const pipeline_subobject* sub){
 if(d->get_api()!=device_api::d3d12||replacement.empty())return false;
 bool changed=false;
 for(uint32_t i=0;i<n;i++)if(sub[i].type==pipeline_subobject_type::compute_shader&&sub[i].count==1&&sub[i].data){
 auto *a=const_cast<shader_desc*>(static_cast<const shader_desc*>(sub[i].data));
 if(a->code&&fingerprint(a->code,a->code_size)==0xac319e858ba8b443ull){a->code=replacement.data();a->code_size=replacement.size();changed=true;if(legion_log){fprintf(legion_log,"COLOR replacement ac319e858ba8b443 applied\n");fflush(legion_log);}}
 }return changed;
}

namespace recovery {
struct Row {char type;uintptr_t list;uint64_t id;unsigned x,y,z;};
static Row rows[65536];
static unsigned used=0;
static std::mutex lockRows;
static std::atomic<int> phase{0};
static bool installed=false;
static int target=0; static bool experimental=false; static unsigned matches=0;
static void note(const char* msg){
SYSTEMTIME t;GetLocalTime(&t);
if(legion_log){fprintf(legion_log,"%02u:%02u:%02u.%03u %s\n",t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,msg);fflush(legion_log);}}
static void logrow(char type,command_list*c,uint64_t id,unsigned x=0,unsigned y=0,unsigned z=0){
if(phase.load()!=2)return;
std::lock_guard<std::mutex> guard(lockRows);
if(phase.load()==2&&used<65536)rows[used++]={type,reinterpret_cast<uintptr_t>(c),id,x,y,z};}
static void bound(command_list*c,pipeline_stage stage,pipeline p){logrow('B',c,p.handle,unsigned(stage));}
static bool draw(command_list*c,uint32_t n,uint32_t k,uint32_t,uint32_t){logrow('D',c,0,n,k);return false;}
static bool idx(command_list*c,uint32_t n,uint32_t k,uint32_t,int32_t,uint32_t){logrow('I',c,0,n,k);return false;}
static bool cs(command_list*c,uint32_t x,uint32_t y,uint32_t z){logrow('C',c,0,x,y,z);return false;}
static void tables(command_list*c,shader_stage stages,pipeline_layout layout,uint32_t first,uint32_t count,const descriptor_table*t,uint32_t,const uint32_t*){
if(phase.load()!=2||!t)return;
for(unsigned i=0;i<count&&i<16;i++)logrow('T',c,t[i].handle,first+i,unsigned(stages),count);}
static void targets(command_list*c,uint32_t n,const resource_view*v,resource_view depth){
if(phase.load()!=2)return;
logrow('R',c,n&&v?v[0].handle:0,n);}
static void resetcmd(command_list*c){logrow('X',c,0);}
static effect_runtime* owner=nullptr;
static void submit(command_queue*q,command_list*c){logrow('Q',c,uintptr_t(q));}
struct Meta{uint64_t a,b;unsigned x,y,n,k,w,h,fmt;};
static Meta meta[131072], copyMeta[131072];static unsigned nm=0,nc=0;static bool clipped=false,copyClipped=false;
struct Info{uint64_t res;unsigned w,h,fmt;}; static std::unordered_map<uint64_t,Info> info;
static bool updates(device*d,unsigned n,const descriptor_table_update*u){
if(phase!=2||!u)return false;
std::lock_guard<std::mutex> g(lockRows);if(phase!=2)return false;
if(n>512)clipped=true;
for(unsigned i=0;i<n&&i<512;i++){
auto &v=u[i];if(!v.descriptors||(v.type!=descriptor_type::shader_resource_view&&v.type!=descriptor_type::unordered_access_view))continue;
if(v.count>32)clipped=true;
for(unsigned j=0;j<v.count&&j<32;j++){
if(nm>=131072){clipped=true;return false;}
auto view=static_cast<const resource_view*>(v.descriptors)[j];
auto&m=meta[nm++];m={v.table.handle,view.handle,v.binding+j,v.array_offset,used,unsigned(v.type),0,0,0};
if(view.handle){auto it=info.find(view.handle);if(it==info.end()&&info.size()<16384){Info a{};auto res=d->get_resource_from_view(view);a.res=res.handle;if(res.handle){auto desc=d->get_resource_desc(res);if(desc.type==resource_type::texture_2d){a.w=desc.texture.width;a.h=desc.texture.height;a.fmt=unsigned(desc.texture.format);}}it=info.emplace(view.handle,a).first;}if(it!=info.end()){m.w=it->second.w;m.h=it->second.h;m.fmt=it->second.fmt;}}
}}return false;}
static bool copies(device*d,unsigned n,const descriptor_table_copy*v){
if(phase!=2||!v)return false;
std::lock_guard<std::mutex> g(lockRows);if(phase!=2)return false;
if(n>512)copyClipped=true;
for(unsigned i=0;i<n&&i<512;i++){if(nc>=131072){copyClipped=true;break;}auto&t=v[i];descriptor_heap sh{},dh{};uint32_t so=0,doff=0;d->get_descriptor_heap_offset(t.source_table,t.source_binding,t.source_array_offset,&sh,&so);d->get_descriptor_heap_offset(t.dest_table,t.dest_binding,t.dest_array_offset,&dh,&doff);if(nc<131072){copyMeta[nc++]={sh.handle,dh.handle,so,doff,used,0,t.count,0,0};}if(nc>=131072){copyClipped=true;break;}copyMeta[nc++]={t.source_table.handle,t.dest_table.handle,t.source_binding,t.dest_binding,used,0,t.count,t.source_array_offset,t.dest_array_offset};}return false;}
static void report(){
struct State{uint64_t cp=0,p=0,rt=0,cs[16]={},ps[16]={};};
std::unordered_map<uintptr_t,State> states;
for(unsigned i=0;i<used;i++){
auto&r=rows[i];auto&s=states[r.list];
if(r.type=='X')s=State{};
if(r.type=='B'){if(r.x&0x800)s.cp=r.id;if(r.x&0x80)s.p=r.id;}
if(r.type=='R')s.rt=r.id;
if(r.type=='T'&&r.x<16){
if(r.y&unsigned(shader_stage::compute))s.cs[r.x]=r.id;
if(r.y&unsigned(shader_stage::pixel))s.ps[r.x]=r.id;}
bool comp=r.type=='C';
if(!(comp?(r.x==240&&r.y==135&&r.z==1):((r.type=='D'||r.type=='I')&&(r.x==3||r.x==6)&&r.y==1)))continue;
if(comp){unsigned ordinal=matches++;if(experimental&&ordinal==unsigned(target))fprintf(legion_log,"EXP_SELECTED ordinal=%u row=%u pipeline=%llx (observation only)\n",ordinal,i+1,(unsigned long long)s.cp);}
fprintf(legion_log,"CAND row=%u %c list=%llx pipeline=%llx lastRT=%llx",i+1,r.type,(unsigned long long)r.list,(unsigned long long)(comp?s.cp:s.p),(unsigned long long)s.rt);
for(unsigned j=0;j<16;j++){auto h=comp?s.cs[j]:s.ps[j];if(h)fprintf(legion_log," table%u=%llx",j,(unsigned long long)h);}
fprintf(legion_log,"\n");}}
static void tick(effect_runtime*rt){if(rt!=owner)return;
if(phase.load()==1){note("Recording one frame");phase.store(2);return;}
if(phase.load()!=2)return;
phase.store(3);
std::lock_guard<std::mutex> guard(lockRows);
note("Capture stopped");
if(legion_log){
fprintf(legion_log,"Rows %u capacity 65536\n",used);
report();fprintf(legion_log,"Metadata %u clipped=%u (U table view binding array row type width height format; P src dst srcBind dstBind row 0 count srcOffset dstOffset)\n",nm,unsigned(clipped));
for(unsigned i=0;i<nm;i++){auto&m=meta[i];fprintf(legion_log,"%c %llx %llx %u %u %u %u %u %u %u\n",m.k?'U':'P',m.a,m.b,m.x,m.y,m.n,m.k,m.w,m.h,m.fmt);}for(unsigned i=0;i<used;i++){auto &r=rows[i];fprintf(legion_log,"%c %llx %llx %u %u %u\n",r.type,(unsigned long long)r.list,(unsigned long long)r.id,r.x,r.y,r.z);}}
if(legion_log){fprintf(legion_log,"COPY_METADATA %u clipped=%u\n",nc,unsigned(copyClipped));for(unsigned i=0;i<nc;i++){auto&m=copyMeta[i];fprintf(legion_log,"P %llx %llx %u %u %u %u %u %u %u\n",m.a,m.b,m.x,m.y,m.n,m.k,m.w,m.h,m.fmt);}for(auto &v:info){auto&a=v.second;fprintf(legion_log,"VIEW_RESOURCE %llx %llx %u %u %u\n",v.first,a.res,a.w,a.h,a.fmt);}}
note("Saved");phase.store(0);}
static void ui(effect_runtime*rt){uint32_t w=0,h=0;rt->get_screenshot_width_and_height(&w,&h);if(w<320||h<240)return;
ImGui::TextUnformatted("v0.40 Experimental color | restart to change shader"); ImGui::TextUnformatted(replacement.empty()?"Stock shader":"Replacement armed");
if(phase.load()){ImGui::TextUnformatted("Capturing...");return;}
ImGui::Checkbox("Experimental candidate observation",&experimental);
ImGui::RadioButton("Candidate A",&target,0);ImGui::SameLine();ImGui::RadioButton("Candidate B",&target,1);
if(ImGui::Button("Capture next frame")){
using reshade::addon_event;
if(!installed){
note("Register pipeline");reshade::register_event<addon_event::bind_pipeline>(bound);
note("Register draw");reshade::register_event<addon_event::draw>(draw);
note("Register indexed");reshade::register_event<addon_event::draw_indexed>(idx);
note("Register dispatch");reshade::register_event<addon_event::dispatch>(cs);
note("Register reset");reshade::register_event<addon_event::reset_command_list>(resetcmd);
note("Register tables");reshade::register_event<addon_event::bind_descriptor_tables>(tables);
note("Register targets");reshade::register_event<addon_event::bind_render_targets_and_depth_stencil>(targets);
note("Register resource events");
reshade::register_event<addon_event::execute_command_list>(submit);
reshade::register_event<addon_event::update_descriptor_tables>(updates);
reshade::register_event<addon_event::copy_descriptor_tables>(copies);
note("Register frame boundary");reshade::register_event<addon_event::reshade_present>(tick);
installed=true;}
owner=rt;matches=0;nm=0;nc=0;clipped=false;copyClipped=false;info.clear();used=0;note("Armed");phase.store(1);}
if(installed)ImGui::Text("Last capture: %u events",used);}
}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;
 wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(m,p,MAX_PATH);if(n&&n<MAX_PATH){std::wstring path(p,n);path.resize(path.find_last_of(L'.'));legion_log=_wfopen((path+L".log").c_str(),L"w");FILE*f=_wfopen((path+L"-color.cso").c_str(),L"rb");if(f){fseek(f,0,SEEK_END);long len=ftell(f);rewind(f);if(len>32&&len<4194304){replacement.resize(len);if(fread(replacement.data(),1,len,f)!=size_t(len)||memcmp(replacement.data(),"DXBC",4)!=0)replacement.clear();}fclose(f);}}
 recovery::note(replacement.empty()?"FC27 v0.40 stock shader (no replacement file)":"FC27 v0.40 experimental color replacement armed");
 if(!replacement.empty())reshade::register_event<reshade::addon_event::create_pipeline>(replace_color);
 reshade::register_overlay("FC27 Enhanced",recovery::ui);
 }else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("FC27 Enhanced",recovery::ui);reshade::unregister_addon(m);if(legion_log)fclose(legion_log);}return TRUE;
}
