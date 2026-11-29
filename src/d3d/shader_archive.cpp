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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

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
size_t g_listed = 0;

// one compile of the archive with a renderer's compiler: the variants the settings draw with first and the recorded
// pipelines, which a boot's loading screens wait for; then, where the renderer draws motion vectors, the motion vector
// variants the settings leave out, so turning FSR or TAA on later finds them built
struct Pass {
    gpu::ShaderTarget target = gpu::ShaderTarget::Dxil;
    bool hold = false;  // the boot's: loading screens wait for its first part
    bool motion_first = false;
    uint32_t generation = 0;
    size_t jobs = 0;
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};  // of the first part
    std::atomic<size_t> motion_done{0};
    std::atomic<uint32_t> listed[4] = {};  // by gpu::Listed
    std::atomic<size_t> listed_done{0};
    std::chrono::steady_clock::time_point start;
};
std::mutex g_lock;
std::shared_ptr<Pass> g_pass;  // the newest
std::atomic<uint32_t> g_generation{0};  // a pass's threads leave at their next job once a newer one starts
gpu::ShaderTarget g_target = gpu::ShaderTarget::Dxil;  // the live renderer's compiler
bool g_read = false;
std::atomic<bool> g_loading{false};

const char* TargetName(gpu::ShaderTarget t) {
    switch (t) {
        case gpu::ShaderTarget::Dxbc: return "Direct3D 11";
        case gpu::ShaderTarget::Spirv: return "Vulkan";
        default: return "Direct3D 12";
    }
}

size_t FirstPartJobs() { return g_shaders.size() + g_listed; }

bool FirstPartDone(const Pass& p) { return p.done >= FirstPartJobs(); }

std::shared_ptr<Pass> Newest() {
    std::lock_guard lock(g_lock);
    return g_pass;
}

void LogReady(const Pass& p, const char* what) {
    float seconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - p.start).count();
    LOGR("d3d: %zu archive shaders and %zu recorded pipelines ready for %s%s in %.1f s", g_shaders.size(), g_listed,
         TargetName(p.target), what, seconds);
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

void BuildListed(Pass& p, size_t i) {
    p.listed[size_t(gpu::BuildListedPipeline(i, p.target))]++;
    if (++p.listed_done < g_listed) return;
    LOGR("pipeline list for %s: %u made, %u already cached, %u with shaders not in shaders.dat, %u left out",
         TargetName(p.target), p.listed[0].load(), p.listed[1].load(), p.listed[2].load(), p.listed[3].load());
}

// the game's threads come first, except on a loading screen holding for the boot's first part, where it only draws
// the screen
void CompileArchive(std::shared_ptr<Pass> p) {
    SetThreadDescription(GetCurrentThread(), L"shader archive");
    bool hold = false;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    size_t count = g_shaders.size();
    size_t first = FirstPartJobs();
    for (size_t j = p->next++; j < p->jobs && p->generation == g_generation; j = p->next++) {
        if (hold != (p->hold && g_loading && !FirstPartDone(*p))) {
            hold = !hold;
            SetThreadPriority(GetCurrentThread(), hold ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_LOWEST);
        }
        if (j >= first) {
            CompileArchiveShader(g_shaders[j - first], !p->motion_first, p->target);
            if (++p->motion_done == count) LogReady(*p, " with motion vectors");
            continue;
        }
        if (j >= count) {
            BuildListed(*p, j - count);
            if (++p->done == first) LogReady(*p, "");
            continue;
        }
        CompileArchiveShader(g_shaders[j], false, p->target);
        if (p->motion_first) CompileArchiveShader(g_shaders[j], true, p->target);
        if (++p->done == first) LogReady(*p, "");
    }
}

// a pass for target on every core, under g_lock
void StartPass(gpu::ShaderTarget target, bool hold) {
    auto p = std::make_shared<Pass>();
    p->target = target;
    p->hold = hold;
    // motion vectors as Draw adds them: the settings take them and the renderer draws them
    bool motion = fsr::Upscaling() || gpu::DrawsMotion();
    p->motion_first = fcip::Motion() && motion;
    p->jobs = FirstPartJobs() + (motion && !p->motion_first ? g_shaders.size() : 0);
    p->start = std::chrono::steady_clock::now();
    p->generation = ++g_generation;
    g_pass = p;
    uint32_t threads = std::max(1u, std::thread::hardware_concurrency());
    for (uint32_t t = 0; t < threads; t++) std::thread(CompileArchive, p).detach();
}

}  // namespace

void PrecompileShaderArchive() {
    std::vector<uint8_t> file;
    if (!kernel::ReadGameFile(kShaderArchive, file)) return;
    std::lock_guard lock(g_lock);
    g_shaders = ReadArchive(file);
    for (size_t i = 0; i < g_shaders.size(); i++) g_by_hash.emplace(g_shaders[i].hash, i);
    g_listed = gpu::ListedPipelineCount();
    g_read = true;
    StartPass(g_target, true);
}

void ShaderArchiveFor(gpu::ShaderTarget target) {
    std::lock_guard lock(g_lock);
    g_target = target;
    // the boot's pass starts once the archive is read
    if (!g_read || (g_pass && g_pass->target == target)) return;
    StartPass(target, false);
}

bool ShaderArchiveBusy() {
    g_loading = true;
    std::shared_ptr<Pass> p = Newest();
    return p && p->hold && !FirstPartDone(*p);
}

int ShaderArchivePercent() {
    std::shared_ptr<Pass> p = Newest();
    if (!g_loading || !p || !p->hold || FirstPartDone(*p)) return -1;
    return int(p->done * 100 / FirstPartJobs());
}

const std::vector<uint32_t>* ArchiveCode(uint64_t hash) {
    auto it = g_by_hash.find(hash);
    return it == g_by_hash.end() ? nullptr : &g_shaders[it->second].code;
}

}  // namespace d3d
