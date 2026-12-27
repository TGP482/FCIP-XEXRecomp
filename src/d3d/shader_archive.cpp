#include "d3d/shader_archive.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "common/render_pass.h"
#include "common/settings.h"
#include "core/log.h"
#include "d3d/fsr.h"
#include "d3d/motion.h"
#include "d3d/occlusion.h"
#include "gpu/compiler.h"
#include "gpu/shaders.h"
#include "kernel/kernel.h"
#include "xdk/layout.h"

namespace d3d {

namespace {

constexpr const char* kShaderArchive = "game:\\shaders.dat";

struct ArchiveShader {
    bool vertex = false;
    int8_t vpos = -1;  // pixel: the register given VPOS
    std::vector<uint32_t> code;
    uint64_t hash = 0;  // as the renderer's Shader::hash
};

// the archive, read once at boot
std::vector<ArchiveShader> g_shaders;
std::unordered_map<uint64_t, size_t> g_by_hash;
size_t g_used = 0;  // the first ones, which the recorded pipelines draw with
size_t g_listed = 0;

// the settings that pick which variants and pipelines draws take
struct Look {
    uint32_t msaa = 0;
    uint32_t shadow_filter = 0;
    uint32_t ocean = 0;
    bool cascades = false;
    bool motion = false;
    bool illumination = false;
    bool fog = false;
    bool caustics = false;
    bool rtao = false;
    bool operator==(const Look&) const = default;
};

Look CurrentLook() {
    const fcip::Settings& s = fcip::Get();
    return {app::Get().msaa, s.shadow_filter, s.ocean_reflection, s.draw_distance > 1, fcip::Motion(),
            s.global_illumination, s.volumetric_fog, s.caustics, s.ambient_occlusion == gpu::kAoRtao};
}

// one compile of the archive with a renderer's compiler: the variants and recorded pipelines the settings draw with,
// which loading screens wait for
struct Pass {
    gpu::ShaderTarget target = gpu::ShaderTarget::Dxil;
    Look look;
    bool motion = false;
    uint32_t generation = 0;
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};
    std::vector<std::atomic<bool>> taken;  // recorded pipelines a thread has
    std::vector<std::atomic<bool>> built;  // and those it is done with
    std::mutex asked_lock;
    std::deque<size_t> asked;  // recorded pipelines draws are about to use, the first built next
    std::vector<bool> was_asked;
    std::atomic<uint32_t> listed[4] = {};  // by gpu::Listed
    std::atomic<size_t> listed_done{0};
    std::chrono::steady_clock::time_point start;
};
std::mutex g_lock;
std::shared_ptr<Pass> g_pass;  // the newest
std::atomic<uint32_t> g_generation{0};  // a pass's threads leave at their next job once a newer one starts
gpu::ShaderTarget g_target = gpu::ShaderTarget::Dxil;  // the live renderer's compiler
bool g_read = false;
std::atomic<bool> g_loading{false};  // a loading screen holds for the newest pass
constexpr size_t kNowhere = SIZE_MAX;
std::atomic<size_t> g_missed{kNowhere};  // the recorded pipeline a draw missed last

const char* TargetName(gpu::ShaderTarget t) {
    switch (t) {
        case gpu::ShaderTarget::Dxbc: return "Direct3D 11";
        case gpu::ShaderTarget::Spirv: return "Vulkan";
        default: return "Direct3D 12";
    }
}

size_t Jobs() { return g_shaders.size() + g_listed; }

std::shared_ptr<Pass> Newest() {
    std::lock_guard lock(g_lock);
    return g_pass;
}

void LogReady(const Pass& p) {
    float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - p.start).count();
    LOGR("d3d: %zu archive shaders and %zu recorded pipelines ready for %s in %.1f s", g_shaders.size(), g_listed,
         TargetName(p.target), seconds);
}

uint32_t Be32(const std::vector<uint8_t>& b, size_t at) {
    uint32_t v;
    std::memcpy(&v, &b[at], 4);
    return _byteswap_ulong(v);
}

// the archive's containers, found by their magic: low byte 0 pixel, 1 vertex
std::vector<ArchiveShader> ReadArchive(const std::vector<uint8_t>& file) {
    constexpr size_t kMaxBytes = 0x100000;
    constexpr size_t kHeaderBytes = 0x18;
    std::vector<ArchiveShader> shaders;
    for (size_t c = 0; c + kHeaderBytes <= file.size(); c += 4) {
        uint32_t magic = Be32(file, c);
        if (magic >> 8 != XDK_Shader_Magic || (magic & 0xFF) > 1) continue;
        size_t virtual_size = Be32(file, c + 4);
        size_t info = c + Be32(file, c + XDK_Shader_Info);
        if (virtual_size > kMaxBytes || info + 8 > file.size()) continue;
        size_t code_at = c + virtual_size;
        size_t code_bytes = 0;
        if constexpr (XDK_ShaderInfo_Code != xdk::kUnknown) {
            code_at += Be32(file, info + XDK_ShaderInfo_Code);
            code_bytes = Be32(file, info + XDK_ShaderInfo_CodeSize);
        } else {
            code_bytes = Be32(file, c + XDK_Shader_CodeSize);
        }
        if (!code_bytes || code_bytes > kMaxBytes || code_at + code_bytes > file.size()) continue;
        ArchiveShader a;
        a.vertex = magic & 1;
        // SQ_PROGRAM_CNTL param_gen, the register from SQ_CONTEXT_MISC
        if (!a.vertex && (Be32(file, info + XDK_ShaderInfo_ProgramControl) >> 18 & 1)) {
            a.vpos = int8_t(Be32(file, info + XDK_ShaderInfo_ContextMisc) >> 8 & 0xFF);
        }
        a.code.resize(code_bytes / 4);
        for (size_t i = 0; i < a.code.size(); i++) a.code[i] = Be32(file, code_at + i * 4);
        a.hash = gpu::Hash64(a.code.data(), a.code.size() * 4);
        shaders.push_back(std::move(a));
    }
    return shaders;
}

// the shaders the campaigns draw with come first, in the order they need them; returns how many
size_t SortByUse(std::vector<ArchiveShader>& shaders) {
    std::unordered_map<uint64_t, size_t> order;
    for (uint64_t hash : gpu::ListedShaders()) order.try_emplace(hash, order.size());
    auto place = [&](const ArchiveShader& a) {
        auto it = order.find(a.hash);
        return it == order.end() ? order.size() : it->second;
    };
    std::stable_sort(shaders.begin(), shaders.end(),
                     [&](const ArchiveShader& a, const ArchiveShader& b) { return place(a) < place(b); });
    auto used = [&](const ArchiveShader& a) { return order.contains(a.hash); };
    return size_t(std::count_if(shaders.begin(), shaders.end(), used));
}

// a variant as the renderer's draws compile it, so its code is in their cache
void Compile(const ArchiveShader& a, const gpu::ShaderOptions& opt, gpu::ShaderInfo& info, gpu::ShaderTarget target) {
    gpu::ShaderStage stage = a.vertex ? gpu::ShaderStage::Vertex : gpu::ShaderStage::Pixel;
    const wchar_t* profile = nullptr;
    std::string hlsl = gpu::VariantHlsl(stage, a.code.data(), a.code.size(), opt, info, profile, target);
    std::vector<uint8_t> code;
    if (!gpu::CompileHlsl(hlsl, profile, code, target)) return;
    // Direct3D 12's draws take the translation too
    if (target == gpu::ShaderTarget::Dxil) gpu::KeepTranslation(a.hash, opt, info, profile, hlsl);
}

// a light's shadow sampler, which draws give a kShadowOut mode whichever map they bind to it
bool ReadsShadows(const gpu::ShaderInfo& info) {
    if (info.textures.size() > fcip::kShadowOut) return false;
    auto shadow = [](const gpu::TextureBinding& b) {
        return b.dimension <= 1 && b.fetch >= fcip::kShadowFirstFetch && b.fetch <= fcip::kSunFetch;
    };
    return std::any_of(info.textures.begin(), info.textures.end(), shadow);
}

// the kShadowOut modes the settings draw shadows with: the sharper sun maps past 1x shadow distance, traced with ray
// traced shadows. Soft filters flag each map apart, so their variants are left to the draws
std::vector<uint8_t> ShadowModes() {
    const fcip::Settings& s = fcip::Get();
    bool soft = s.shadow_filter == fcip::kFilterSoft || s.shadow_filter == fcip::kFilterPcss;
    std::vector<uint8_t> modes;
    if (s.draw_distance > 1 && !soft) modes.push_back(fcip::kShadowCascades);
    if (s.shadow_filter >= fcip::kFilterRay && gpu::RayTracing()) modes.push_back(fcip::kShadowTraced);
    return modes;
}

// the variants a first draw asks for: a vertex shader linked straight through, a pixel shader with and without its
// alpha test, and for a shadow receiver its shadow modes, a traced alpha test with its depth pass
void CompileArchiveShader(const ArchiveShader& a, bool motion, gpu::ShaderTarget target) {
    gpu::ShaderOptions opt;
    opt.motion = motion;
    gpu::ShaderInfo info;
    if (a.vertex) {
        Compile(a, opt, info, target);
        return;
    }
    opt.vpos_reg = a.vpos;
    bool ultra = fcip::Get().shadow_filter == fcip::kFilterRayUltra;
    for (bool alpha : {false, true}) {
        opt.alpha_test = alpha;
        Compile(a, opt, info, target);
        if (!ReadsShadows(info)) continue;
        for (uint8_t mode : ShadowModes()) {
            gpu::ShaderOptions shadow = opt;
            shadow.tex_flags[fcip::kShadowOut] = mode;
            bool traced = mode == fcip::kShadowTraced;
            if (traced && alpha && ultra) shadow.tex_flags[fcip::kRayCoarseOut] = 1;
            gpu::ShaderInfo shadow_info;
            Compile(a, shadow, shadow_info, target);
            if (!traced || !alpha) continue;
            gpu::ShaderOptions depth = shadow;
            depth.tex_flags[fcip::kShadowOut] = 0;
            depth.tex_flags[fcip::kDepthOut] = 1;
            Compile(a, depth, shadow_info, target);
        }
    }
}

void Finish(Pass& p) {
    if (++p.done == Jobs()) LogReady(p);
}

void BuildListed(Pass& p, size_t i) {
    p.listed[size_t(gpu::BuildListedPipeline(i, p.target))]++;
    p.built[i] = true;
    Finish(p);
    if (++p.listed_done < g_listed) return;
    LOGR("pipeline list for %s: %u made, %u already cached, %u with shaders not in shaders.dat, %u left out",
         TargetName(p.target), p.listed[0].load(), p.listed[1].load(), p.listed[2].load(), p.listed[3].load());
}

// the recorded pipeline asked for next that no thread has, g_listed for none
size_t TakeAsked(Pass& p) {
    std::lock_guard lock(p.asked_lock);
    while (!p.asked.empty()) {
        size_t i = p.asked.front();
        p.asked.pop_front();
        if (!p.taken[i].exchange(true)) return i;
    }
    return g_listed;
}

// a recorded pipeline for slot i, each handed out once, g_listed when draws took the rest: the list is in the order the
// levels were played, so those around the one a draw missed last are the ones the player is about to see
size_t TakeListed(Pass& p, size_t i) {
    constexpr size_t kBefore = 64;
    constexpr size_t kAround = 384;
    size_t missed = g_missed;
    if (missed != kNowhere) {
        size_t from = missed - std::min(missed, kBefore);
        for (size_t at = from; at < std::min(from + kAround, g_listed); at++) {
            if (!p.taken[at].exchange(true)) return at;
        }
    }
    for (size_t n = 0; n < g_listed; n++, i = (i + 1) % g_listed) {
        if (!p.taken[i].exchange(true)) return i;
    }
    return g_listed;
}

// the game's threads come first, except on a loading screen holding for the pass, where it only draws the screen;
// during play half the threads rest
void CompileArchive(std::shared_ptr<Pass> p, bool rests) {
    SetThreadDescription(GetCurrentThread(), L"shader archive");
    bool hold = false;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    while (p->next < Jobs() && p->generation == g_generation) {
        constexpr DWORD kRestMs = 50;
        if (size_t i = TakeAsked(*p); i < g_listed) {
            BuildListed(*p, i);
            continue;
        }
        if (rests && !g_loading && fcip::g_draws != fcip::Draws::Menus) {
            Sleep(kRestMs);
            continue;
        }
        size_t j = p->next++;
        if (j >= Jobs()) return;
        if (hold != g_loading) {
            hold = !hold;
            SetThreadPriority(GetCurrentThread(), hold ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_LOWEST);
        }
        // the campaigns' shaders, then their pipelines, then the rest
        if (j >= g_used && j < g_used + g_listed) {
            size_t i = TakeListed(*p, j - g_used);
            if (i < g_listed) BuildListed(*p, i);
        } else {
            const ArchiveShader& shader = g_shaders[j < g_used ? j : j - g_listed];
            CompileArchiveShader(shader, false, p->target);
            if (p->motion) CompileArchiveShader(shader, true, p->target);
            Finish(*p);
        }
    }
}

// a pass for target on every core, under g_lock
void StartPass(gpu::ShaderTarget target) {
    auto p = std::make_shared<Pass>();
    p->target = target;
    p->look = CurrentLook();
    // motion vectors as Draw adds them: the settings take them and the renderer draws them
    p->motion = fcip::Motion() && (fsr::Upscaling() || gpu::DrawsMotion());
    p->taken = std::vector<std::atomic<bool>>(g_listed);
    p->built = std::vector<std::atomic<bool>>(g_listed);
    p->was_asked.resize(g_listed);
    p->start = std::chrono::steady_clock::now();
    p->generation = ++g_generation;
    g_pass = p;
    uint32_t threads = std::max(1u, std::thread::hardware_concurrency());
    for (uint32_t t = 0; t < threads; t++) std::thread(CompileArchive, p, t > threads / 2).detach();
}

}  // namespace

void PrecompileShaderArchive() {
    std::vector<uint8_t> file;
    if (!kernel::ReadGameFile(kShaderArchive, file)) return;
    std::lock_guard lock(g_lock);
    g_shaders = ReadArchive(file);
    g_used = SortByUse(g_shaders);
    for (size_t i = 0; i < g_shaders.size(); i++) g_by_hash.emplace(g_shaders[i].hash, i);
    g_listed = gpu::ListedPipelineCount();
    g_read = true;
    StartPass(g_target);
}

void ShaderArchiveFor(gpu::ShaderTarget target) {
    constexpr uint32_t kSwitchBoostMs = 5000;  // the view is black until its shaders are built
    std::lock_guard lock(g_lock);
    g_target = target;
    // the boot's pass starts once the archive is read
    if (!g_read || (g_pass && g_pass->target == target)) return;
    StartPass(target);
    gpu::BoostBuilds(kSwitchBoostMs);
    // waiting for every shader on screen, one after the other, would freeze the game
    if (fcip::g_draws == fcip::Draws::Whole) fcip::g_draws = fcip::Draws::Async;
}

bool FollowSettings(bool now) {
    constexpr uint32_t kStillPasses = 8;  // past the frames queued, so the renderer has the new settings too
    static Look seen;
    static uint32_t still = 0;
    Look look = CurrentLook();
    still = look == seen ? still + 1 : 0;
    seen = look;
    std::lock_guard lock(g_lock);
    if (g_pass && !(g_pass->look == look) && (now || still >= kStillPasses)) StartPass(g_target);
    return !g_pass || g_pass->look == look;
}

int ShaderArchiveDone() {
    std::shared_ptr<Pass> p = Newest();
    return p ? int(p->done * 100 / Jobs()) : 100;
}

uint32_t ShaderArchivePass() { return g_generation; }

Built PairBuilt(uint64_t vs_shader, uint64_t ps_shader, bool soon) {
    std::shared_ptr<Pass> p = Newest();
    const std::vector<size_t>& entries = gpu::ListedWith(vs_shader, ps_shader);
    if (!p || entries.empty()) return Built::Unknown;
    bool built = true;
    for (size_t i : entries) {
        if (p->built[i] || !gpu::ListedDrawn(i)) continue;
        built = false;
        if (p->taken[i]) continue;
        std::lock_guard lock(p->asked_lock);
        if (p->was_asked[i]) continue;
        p->was_asked[i] = true;
        if (soon) p->asked.push_front(i);
        else p->asked.push_back(i);
    }
    return built ? Built::Yes : Built::No;
}

void BuildNear(uint64_t vs_shader, uint64_t ps_shader) {
    const std::vector<size_t>& entries = gpu::ListedWith(vs_shader, ps_shader);
    if (!entries.empty()) g_missed = entries[0];
}

bool ShaderArchiveBusy() {
    g_loading = fcip::Get().loading_shaders && ShaderArchiveDone() < 100;
    return g_loading;
}

int ShaderArchivePercent() {
    return g_loading ? ShaderArchiveDone() : -1;
}

const std::vector<uint32_t>* ArchiveCode(uint64_t hash) {
    auto it = g_by_hash.find(hash);
    return it == g_by_hash.end() ? nullptr : &g_shaders[it->second].code;
}

}  // namespace d3d
