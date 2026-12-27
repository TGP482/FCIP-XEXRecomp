#include "d3d/renderer_common.h"

#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <cwchar>
#include <vector>

#include "common/render_pass.h"
#include "common/settings.h"
#include "core/log.h"
#include "d3d/shader_archive.h"
#include "gpu/backend_common.h"
#include "gpu/compiler.h"

namespace gpu {

using Microsoft::WRL::ComPtr;

namespace {

constexpr float kSdrWhiteUnit = 0.08f;  // Windows' SDR white level: 1000 is 80 nits

// a channel of 0xRRGGBB, 0 to 1
float Channel(uint32_t rgb, uint32_t shift) { return float(rgb >> shift & 0xFF) / 255.0f; }

// triangles a strip of count indices draws, restarting at all ones indices when cut; byte order keeps all ones
uint32_t StripTriangles(const DrawArgs& a, uint32_t count, bool cut) {
    if (!cut || !a.indices) return count > 2 ? count - 2 : 0;
    uint32_t size = a.index32 ? 4 : 2;
    uint32_t triangles = 0;
    uint32_t run = 0;
    for (uint32_t i = 0; i < a.count; i++) {
        const uint8_t* p = a.indices + i * size;
        bool restart = p[0] == 0xFF && p[1] == 0xFF && (size == 2 || (p[2] == 0xFF && p[3] == 0xFF));
        run = restart ? 0 : run + 1;
        if (run >= 3) triangles++;
    }
    return triangles;
}

// Colour blind modes: Machado 2009 simulation at full severity, then Fidaner's daltonize, which moves the difference
// the eye loses into channels it still sees. Rows of protanopia, deuteranopia, tritanopia.
constexpr float kColourBlindSimulate[3][9] = {
    {0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f},
    {0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f},
    {1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f, 0.004733f, 0.691367f, 0.303900f},
};
constexpr float kColourBlindShift[3][9] = {
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1},
    {1, 0, 0.7f, 0, 1, 0.7f, 0, 0, 0},
};

}  // namespace

bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc) {
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
            ComPtr<IDXGIOutput6> output6;
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc))) continue;
            if (desc.Monitor == mon) return true;
        }
    }
    return false;
}

float SdrWhiteNits(HMONITOR mon) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (!GetMonitorInfoW(mon, &info)) return kDefaultPaperNits;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return kDefaultPaperNits;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    LONG queried = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(),
                                      nullptr);
    if (queried != ERROR_SUCCESS) return kDefaultPaperNits;
    for (UINT32 i = 0; i < path_count; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) break;
        return float(white.SDRWhiteLevel) * kSdrWhiteUnit;
    }
    return kDefaultPaperNits;
}

void WaitBuilt(std::atomic<bool>& building) {
    constexpr uint32_t kBoostMs = 250;
    BoostBuilds(kBoostMs);
    building.wait(true, std::memory_order_acquire);
}

// diag
namespace {
uint32_t g_left_out = 0;
uint32_t g_waits[2] = {};  // shaders, pipelines
double g_wait_ms[2] = {};
double g_longest_ms = 0;

void LogDraws() {
    static auto last = std::chrono::steady_clock::now();
    auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return;
    last = now;
    const char* const kNames[] = {"menus", "async", "whole"};
    LOGR("async: %u draws left out, %u shader waits %.0f ms, %u pipeline waits %.0f ms, longest %.0f ms, draws %s, "
         "archive %d%%", g_left_out, g_waits[0], g_wait_ms[0], g_waits[1], g_wait_ms[1], g_longest_ms,
         kNames[size_t(fcip::g_draws.load())], d3d::ShaderArchiveDone());
    g_left_out = 0;
    g_waits[0] = g_waits[1] = 0;
    g_wait_ms[0] = g_wait_ms[1] = g_longest_ms = 0;
}
}  // namespace

void NoteLeftOut() {
    fcip::g_left_out++;
    g_left_out++;
    LogDraws();
}

WaitDiag::~WaitDiag() {
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    g_waits[pipeline]++;
    g_wait_ms[pipeline] += ms;
    g_longest_ms = std::max(g_longest_ms, ms);
    LogDraws();
}

uint8_t FogMode(uint32_t blend_control) {
    constexpr uint32_t kOne = 1;
    constexpr uint32_t kSrcColour = 4;
    constexpr uint32_t kInvSrcAlpha = 7;
    constexpr uint32_t kDestColour = 8;
    uint32_t src = Bits(blend_control, 0, 5);
    uint32_t dst = Bits(blend_control, 8, 5);
    if (dst == kOne) return fcip::kFogFade;
    if (src == kDestColour || dst == kSrcColour) return fcip::kFogWhite;
    if (src == kOne && dst == kInvSrcAlpha) return fcip::kFogScatterAlpha;
    return fcip::kFogScatter;
}

void OcclusionConstants(const OcclusionArgs& a, const DrawConstants& d, const RECT& rect, uint32_t w,
                        uint32_t h, float c[kAoConstants]) {
    // a pixel centre's host ndc back through the viewport to the title's
    float nx = 2.0f / float(w) / d.ndc_scale[0];
    float ny = -2.0f / float(h) / d.ndc_scale[1];
    float ox = (-1 - d.ndc_offset[0]) / d.ndc_scale[0];
    float oy = (1 - d.ndc_offset[1]) / d.ndc_scale[1];
    // the host holds ndc depth * zs + zo
    float zs = d.ndc_scale[2];
    float zo = d.ndc_offset[2];
    float vw = float(rect.right - rect.left);
    float vh = float(rect.bottom - rect.top);
    const float out[kAoConstants] = {a.proj[0], a.proj[1], a.proj[2], a.proj[3],
                                     a.m32 * zs, zo - a.m22 * zs, 0, 0,
                                     nx, ny, ox, oy,
                                     float(rect.left), float(rect.top), vw, vh,
                                     kAoRadius, kAoMaxSpan * vh, 0, 0,
                                     a.fog_scale, a.fog_bias, 0, 0,
                                     Channel(a.fog_colour, 16), Channel(a.fog_colour, 8), Channel(a.fog_colour, 0), 0};
    std::memcpy(c, out, sizeof(out));
}

bool DepthFormat(xenos::TexFormat f) {
    return f == xenos::TexFormat::k_24_8 || f == xenos::TexFormat::k_24_8_FLOAT || f == xenos::TexFormat::k_32_FLOAT;
}

bool AlbedoFormat(xenos::TexFormat f) {
    switch (f) {
        case xenos::TexFormat::k_1_5_5_5:
        case xenos::TexFormat::k_5_6_5:
        case xenos::TexFormat::k_8_8_8_8:
        case xenos::TexFormat::k_4_4_4_4:
        case xenos::TexFormat::k_DXT1:
        case xenos::TexFormat::k_DXT2_3:
        case xenos::TexFormat::k_DXT4_5:
        case xenos::TexFormat::k_8_8_8_8_AS_16_16_16_16:
        case xenos::TexFormat::k_DXT1_AS_16_16_16_16:
        case xenos::TexFormat::k_DXT2_3_AS_16_16_16_16:
        case xenos::TexFormat::k_DXT4_5_AS_16_16_16_16:
            return true;
        default:
            return false;
    }
}

int32_t CulledWinding(uint32_t su_mode) {
    int32_t front = Bits(su_mode, 2, 1) ? 1 : -1;
    if (Bits(su_mode, 0, 1)) return front;
    if (Bits(su_mode, 1, 1)) return -front;
    return 0;
}

uint32_t TriangleVertices(const DrawArgs& a, D3D_PRIMITIVE_TOPOLOGY topo, uint32_t count, bool cut) {
    uint32_t triangles = 0;
    if (topo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) triangles = count / 3;
    if (topo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) triangles = StripTriangles(a, count, cut);
    return triangles * 3;
}

float Halton(uint32_t i, uint32_t b) {
    float f = 1;
    float r = 0;
    for (; i; i /= b) {
        f /= float(b);
        r += f * float(i % b);
    }
    return r;
}

std::array<float, 9> ColourBlindMatrix(uint32_t mode) {
    const float* sim = kColourBlindSimulate[mode - 1];
    const float* shift = kColourBlindShift[mode - 1];
    std::array<float, 9> m{};
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float lost = 0;
            for (int k = 0; k < 3; k++) lost += shift[r * 3 + k] * (float(k == c) - sim[k * 3 + c]);
            m[r * 3 + c] = float(r == c) + lost;
        }
    }
    return m;
}

bool WritesMotion(const State& s, const ShaderInfo& ps) {
    constexpr uint32_t kOpaque = 0x00010001;
    constexpr uint32_t kAlphaBlend = 0x07060706;  // src alpha, one minus src alpha
    if (!(ps.exports & 1) || !Bits(s.Reg(kRbColorMask), 0, 4)) return false;
    uint32_t depth = s.Reg(kRbDepthControl);
    bool tested = Bits(depth, 1, 1);
    bool writes_depth = tested && Bits(depth, 2, 1);
    uint32_t blend = s.Reg(kRbBlendControl0) & 0x1FFF1FFF;
    if (blend == kAlphaBlend) return tested;
    return writes_depth && blend == kOpaque;
}

MotionMatch MatchMotion(MotionHistory& history, const State& s, const DrawArgs& a, const ShaderInfo& vs) {
    constexpr uint32_t kObjectPosition = 128;  // a character's position, 825019E0
    constexpr uint32_t kWorld = 88;  // the world matrix transposed, its translation in c88.w to c90.w (823815C0)
    uint64_t stream = 0;
    uint64_t first = 0;
    if (!vs.fetches.empty() && a.streams) {
        stream = uint64_t(uintptr_t(a.streams[0].data));
        first = a.streams[0].first;
    }
    const uint64_t parts[6] = {uint64_t(uintptr_t(s.vs)), uint64_t(uintptr_t(a.indices)),
                               uint64_t(a.count) << 32 | a.start, uint64_t(uint32_t(a.base_vertex)), stream, first};
    uint64_t signature = Hash64(parts, sizeof(parts));
    auto reads = [&](uint32_t constant) { return vs.constants[constant / 128] >> (constant / 2 % 64) & 1; };
    // only characters set c128, other meshes leave the last one's there
    bool world = reads(kWorld) && reads(kWorld + 2);
    MotionMatch m;
    m.placed = world || reads(kObjectPosition);
    float pos[3];
    for (uint32_t i = 0; i < 3 && m.placed; i++) {
        const uint8_t* at = world ? s.consts + (kWorld + i) * 16 + 12 : s.consts + kObjectPosition * 16 + i * 4;
        pos[i] = std::bit_cast<float>(Be32(at));
    }
    MotionHistory::Draw& now = history.Record(signature, m.placed ? pos : nullptr, vs.constants, s.consts);
    m.last = history.Match(now);
    // the first person view's depth range (82502F48: 0.9 to 1) moves with the camera, which the depth can't reproject
    uint32_t vte = s.Reg(kPaClVteCntl);
    bool attached = Bits(vte, 5, 1) && s.RegF(kPaClVportXScale + 5) >= 0.5f;
    m.mode = m.last ? 1 : 0;
    if (!m.last && attached) m.mode = 3;
    return m;
}

bool FitsSide(uint32_t width, uint32_t side) {
    for (uint32_t s : {side, side / 2}) {
        if (s && width >= s && width < s + kPitchAlign) return true;
    }
    return false;
}

bool ShadowMaps::Width(uint32_t width, uint64_t presents) const {
    bool grace = presents - changed_ < kSideGrace;
    return FitsSide(width, side_) || (grace && FitsSide(width, last_side_));
}

bool ShadowMaps::Resolve(uint64_t key, uint32_t base, uint32_t width) {
    if (!targets_.count(key)) return false;
    resolves_[base] = {frame_, width};
    return true;
}

bool ShadowMaps::Half(uint32_t base) const {
    auto map = resolves_.find(base);
    return map != resolves_.end() && map->second.width < side_;
}

uint8_t ShadowMaps::SoftFlags(uint32_t base, bool far_map) const {
    if (!resolves_.count(base)) return 0;
    bool pcss = fcip::Get().shadow_filter == fcip::kFilterPcss;
    if (far_map) return pcss ? fcip::kSunSoft | fcip::kSunPcss : fcip::kSunSoft;
    uint8_t flags = fcip::kShadowSoft;
    if (pcss) flags |= fcip::kSunPcss;
    if (Half(base)) flags |= fcip::kShadowHalf;
    return flags;
}

void ShadowMaps::TakeSide(uint64_t presents) {
    uint32_t side = fcip::SunShadowSide();
    if (side == side_) return;
    last_side_ = side_;
    side_ = side;
    changed_ = presents;
}

bool PickSunMaps(const State& s, const ShaderInfo& info, const ShadowMaps& shadows,
                 const std::function<bool(uint32_t)>& has, ShaderOptions& opt, SunPick& pick) {
    fcip::SunMaps m = fcip::SunMapsDrawn();
    uint32_t filter = fcip::Get().shadow_filter;
    bool soft = filter == fcip::kFilterSoft || filter == fcip::kFilterPcss;
    if ((!m.count && !soft) || info.textures.size() > fcip::kShadowOut) return false;
    // a missing map would read zero depth: it and the coarser ones are left to the far map
    uint32_t count = 0;
    while (count < m.count && has(m.bases[count])) count++;
    if (!count && !soft) return false;
    bool any = false;
    uint32_t far_samplers = 0;
    for (uint32_t i = 0; i < info.textures.size(); i++) {
        const TextureBinding& b = info.textures[i];
        // light i binds its map at sampler 5 + i (82501C70), the sun at 8: vis areas read theirs through any of them
        if (b.dimension > 1) continue;
        uint32_t fetch[6];
        ReadFetch(s, b.fetch, fetch);
        uint32_t base = xenos::DecodeTextureFetch(fetch).base;
        bool far_map = m.far_base && base == m.far_base;
        bool shadow_sampler = b.fetch >= fcip::kShadowFirstFetch && b.fetch <= fcip::kSunFetch;
        if (far_map && shadow_sampler) far_samplers |= 1u << (b.fetch - fcip::kShadowFirstFetch);
        if (soft) opt.tex_flags[i] |= shadows.SoftFlags(base, far_map);
        any = any || (far_map && (count || soft));
    }
    if (!any) return false;
    // which samplers hold the far map goes in a constant, so it makes no variant of its own
    if (count) opt.tex_flags[fcip::kShadowOut] = fcip::kShadowCascades;
    pick.maps = m;
    pick.maps.count = count;
    pick.samplers = far_samplers;
    return true;
}

void SunConstants(const SunPick& pick, float ext[4]) {
    const fcip::SunMaps& m = pick.maps;
    ext[0] = float(m.distance);
    ext[1] = std::bit_cast<float>(m.count | pick.samplers << fcip::kSunCountBits);
    // both guest sides are multiples of 8 up to 8192: the far one's eighths whole, the near one's over 2048 below
    ext[2] = float(m.side / 8) + float(m.near_side / 8) / 2048;
    ext[3] = m.depth_ratio;
}

void WriteTitleTexels(const uint8_t* p, uint32_t row_pitch, uint32_t w, uint32_t h, const xenos::TextureFetch& t) {
    uint32_t bytes = xenos::Info(t.format).bytes;
    uint32_t log2 = uint32_t(std::countr_zero(bytes));
    xenos::Level l = xenos::Levels(t)[0];
    uint8_t* memory = const_cast<uint8_t*>(Guest(l.address));
    w = std::min(w, l.pitch_blocks);
    h = std::min(h, l.rows_blocks);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t texel[16];
            std::memcpy(texel, p + size_t(y) * row_pitch + size_t(x) * bytes, bytes);
            xenos::SwapEndian(texel, bytes, t.endian);
            uint32_t index = t.tiled ? xenos::TiledOffset2D(x, y, l.pitch_blocks, log2) : y * l.pitch_blocks + x;
            std::memcpy(memory + (size_t(index) << log2), texel, bytes);
        }
    }
}

}  // namespace gpu
