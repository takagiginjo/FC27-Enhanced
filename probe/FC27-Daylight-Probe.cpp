// FC27 Daylight Probe — diagnostic-only ReShade add-on.
// Captures shader bytecode created by the game and per-frame draw/dispatch
// activity. It does not modify resources, pipelines, settings, or game memory.
// Build with the ReShade add-on SDK and install only for offline testing.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <reshade.hpp>

#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <mutex>
#include <string>
#include <unordered_set>

using namespace reshade::api;

extern "C" __declspec(dllexport) const char *NAME = "FC27 Daylight Probe";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Diagnostic-only shader and frame-activity capture for FC27.";

static HMODULE g_module = nullptr;
static FILE *g_log = nullptr;
static std::mutex g_mutex;
static uint64_t g_frame = 0;
static uint64_t g_draws = 0, g_indexed = 0, g_dispatches = 0, g_indirect = 0;
static uint64_t g_total_draws = 0, g_total_dispatches = 0;
static uint32_t g_pipeline_count = 0, g_shader_count = 0, g_saved = 0;
static std::unordered_set<uint32_t> g_hashes;
static constexpr uint32_t MAX_SHADER_DUMPS = 180;
static constexpr uint64_t MAX_SHADER_BYTES = 96ull * 1024ull * 1024ull;
static uint64_t g_shader_bytes = 0;
static std::wstring g_dump_dir;

static void log_line(const char *fmt, ...)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_log) return;
    char line[2048];
    va_list ap; va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(g_log, "%s\n", line);
    fflush(g_log);
}

static uint32_t hash_shader(const void *data, size_t size)
{
    uint32_t h = 2166136261u;
    const auto *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void open_files(HMODULE module)
{
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    std::wstring base(path, n);
    const size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos) base.resize(dot);
    g_log = _wfopen((base + L".log").c_str(), L"w");
    g_dump_dir = base + L"-shaders";
    CreateDirectoryW(g_dump_dir.c_str(), nullptr);
}

static void save_shader(const shader_desc &desc, bool compute)
{
    if (!desc.code || !desc.code_size) return;
    const uint32_t hash = hash_shader(desc.code, desc.code_size);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_hashes.insert(hash).second) return;
        ++g_shader_count;
        if (g_saved >= MAX_SHADER_DUMPS || g_shader_bytes + desc.code_size > MAX_SHADER_BYTES)
            return;
        ++g_saved;
        g_shader_bytes += desc.code_size;
    }

    wchar_t path[MAX_PATH] = {};
    swprintf_s(path, L"%s\\%s_%08X.cso", g_dump_dir.c_str(), compute ? L"cs" : L"ps", hash);
    FILE *f = _wfopen(path, L"wb");
    if (f) {
        fwrite(desc.code, 1, desc.code_size, f);
        fclose(f);
        log_line("shader saved: stage=%s hash=%08X bytes=%zu",
                 compute ? "compute" : "pixel", hash, desc.code_size);
    }
}

static void on_init_device(device *dev)
{
    log_line("device initialized: api=%u native=%p",
             static_cast<unsigned>(dev->get_api()), dev->get_native());
}

static void on_init_pipeline(device *dev, pipeline_layout, uint32_t count,
                             const pipeline_subobject *subobjects, pipeline pipe)
{
    if (!dev || !subobjects || !pipe.handle) return;
    ++g_pipeline_count;
    for (uint32_t i = 0; i < count; ++i) {
        const bool ps = subobjects[i].type == pipeline_subobject_type::pixel_shader;
        const bool cs = subobjects[i].type == pipeline_subobject_type::compute_shader;
        if (!ps && !cs) continue;
        if (!subobjects[i].data || subobjects[i].count == 0) continue;
        const auto *desc = static_cast<const shader_desc *>(subobjects[i].data);
        if (!desc->code || !desc->code_size) continue;
        save_shader(*desc, cs);
    }
    if ((g_pipeline_count % 500) == 1)
        log_line("pipeline creations=%u unique shaders=%u saved=%u",
                 g_pipeline_count, g_shader_count, g_saved);
}

static bool on_draw(command_list *, uint32_t, uint32_t, uint32_t, uint32_t)
{
    ++g_draws; ++g_total_draws; return false;
}
static bool on_draw_indexed(command_list *, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
{
    ++g_indexed; ++g_total_draws; return false;
}
static bool on_draw_indirect(command_list *, indirect_command, resource, uint64_t, uint32_t, uint32_t)
{
    ++g_indirect; ++g_total_draws; return false;
}
static bool on_dispatch(command_list *, uint32_t, uint32_t, uint32_t)
{
    ++g_dispatches; ++g_total_dispatches; return false;
}

static void on_present(effect_runtime *)
{
    ++g_frame;
    // One summary per second at 60 fps; the log stays compact and comparable.
    if (g_frame <= 1800 && (g_frame % 60) == 0) {
        log_line("FRAME %llu: draw=%llu indexed=%llu indirect=%llu dispatch=%llu | totals draw=%llu dispatch=%llu | pipelines=%u shaders=%u saved=%u",
            static_cast<unsigned long long>(g_frame),
            static_cast<unsigned long long>(g_draws),
            static_cast<unsigned long long>(g_indexed),
            static_cast<unsigned long long>(g_indirect),
            static_cast<unsigned long long>(g_dispatches),
            static_cast<unsigned long long>(g_total_draws),
            static_cast<unsigned long long>(g_total_dispatches),
            g_pipeline_count, g_shader_count, g_saved);
        g_draws = g_indexed = g_indirect = g_dispatches = 0;
    }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        if (!reshade::register_addon(module)) return FALSE;
        open_files(module);
        log_line("FC27 Daylight Probe loaded. Diagnostic only; no game state is changed.");
        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::register_event<reshade::addon_event::draw>(on_draw);
        reshade::register_event<reshade::addon_event::draw_indexed>(on_draw_indexed);
        reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(on_draw_indirect);
        reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
        reshade::register_event<reshade::addon_event::reshade_present>(on_present);
    } else if (reason == DLL_PROCESS_DETACH) {
        reshade::unregister_addon(module);
        if (g_log) { log_line("FINAL: frames=%llu draws=%llu dispatches=%llu pipelines=%u shaders=%u saved=%u",
            static_cast<unsigned long long>(g_frame),
            static_cast<unsigned long long>(g_total_draws),
            static_cast<unsigned long long>(g_total_dispatches),
            g_pipeline_count, g_shader_count, g_saved); fclose(g_log); g_log = nullptr; }
    }
    return TRUE;
}
