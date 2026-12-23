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
extern "C" __declspec(dllexport) const char *DESCRIPTION="Minimal Hunter v0.34";
static FILE* legion_log=nullptr;
namespace recovery {
struct Row {char type;uintptr_t list;uint64_t id;unsigned x,y,z;};
static Row rows[32768];
static unsigned used=0;
static std::mutex lockRows;
static std::atomic<int> phase{0};
static bool installed=false;
static void note(const char* msg){
SYSTEMTIME t;GetLocalTime(&t);
if(legion_log){fprintf(legion_log,"%02u:%02u:%02u.%03u %s\n",t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,msg);fflush(legion_log);}}
static void logrow(char type,command_list*c,uint64_t id,unsigned x=0,unsigned y=0,unsigned z=0){
if(phase.load()!=2)return;
std::lock_guard<std::mutex> guard(lockRows);
if(phase.load()==2&&used<32768)rows[used++]={type,reinterpret_cast<uintptr_t>(c),id,x,y,z};}
static void bound(command_list*c,pipeline_stage stage,pipeline p){logrow('B',c,p.handle,unsigned(stage));}
static bool draw(command_list*c,uint32_t n,uint32_t k,uint32_t,uint32_t){logrow('D',c,0,n,k);return false;}
static bool idx(command_list*c,uint32_t n,uint32_t k,uint32_t,int32_t,uint32_t){logrow('I',c,0,n,k);return false;}
static bool cs(command_list*c,uint32_t x,uint32_t y,uint32_t z){logrow('C',c,0,x,y,z);return false;}
static void tick(effect_runtime*){
if(phase.load()==1){note("Recording one frame");phase.store(2);return;}
if(phase.load()!=2)return;
phase.store(3);
std::lock_guard<std::mutex> guard(lockRows);
note("Capture stopped");
if(legion_log){
fprintf(legion_log,"Rows %u capacity 32768\n",used);
for(unsigned i=0;i<used;i++){auto &r=rows[i];fprintf(legion_log,"%c %llx %llx %u %u %u\n",r.type,(unsigned long long)r.list,(unsigned long long)r.id,r.x,r.y,r.z);}}
note("Saved");phase.store(0);}
static void ui(effect_runtime*){
ImGui::TextUnformatted("v0.34 Minimal Hunter | Arm after kickoff");
if(phase.load()){ImGui::TextUnformatted("Capturing...");return;}
if(ImGui::Button("Capture next frame")){
using reshade::addon_event;
if(!installed){
note("Register pipeline");reshade::register_event<addon_event::bind_pipeline>(bound);
note("Register draw");reshade::register_event<addon_event::draw>(draw);
note("Register indexed");reshade::register_event<addon_event::draw_indexed>(idx);
note("Register dispatch");reshade::register_event<addon_event::dispatch>(cs);
note("Register frame boundary");reshade::register_event<addon_event::reshade_present>(tick);
installed=true;}
used=0;note("Armed");phase.store(1);}
if(installed)ImGui::Text("Last capture: %u events",used);}
}
BOOL APIENTRY DllMain(HMODULE m,DWORD reason,LPVOID){
 if(reason==DLL_PROCESS_ATTACH){if(!reshade::register_addon(m))return FALSE;
 wchar_t p[MAX_PATH];DWORD n=GetModuleFileNameW(m,p,MAX_PATH);if(n&&n<MAX_PATH){std::wstring path(p,n);path.resize(path.find_last_of(L'.'));legion_log=_wfopen((path+L".log").c_str(),L"w");}
 recovery::note("FC27 v0.34 GUI only");
 reshade::register_overlay("FC27 Enhanced",recovery::ui);
 }else if(reason==DLL_PROCESS_DETACH){reshade::unregister_overlay("FC27 Enhanced",recovery::ui);reshade::unregister_addon(m);if(legion_log)fclose(legion_log);}return TRUE;
}
