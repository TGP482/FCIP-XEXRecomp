// what FCIP's renderers share that no graphics API holds
#pragma once
#include <windows.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>

#include <array>
#include <cstdint>

#include "common/render_pass.h"
#include "d3d/motion.h"
#include "d3d/occlusion.h"
#include "gpu/state.h"
#include "gpu/xenos_format.h"

namespace gpu {

constexpr float kDefaultPaperNits = 200.0f;
constexpr float kDefaultPeakNits = 1000.0f;
constexpr float kMaxPeakNits = 4000.0f;  // brighter is a display without calibration reporting PQ's 10000

// the DXGI output on monitor mon
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc);
// Windows' SDR content brightness on monitor mon, in nits
float SdrWhiteNits(HMONITOR mon);

constexpr float kNoMotion = 32768;  // the drawn motion's clear, and an unmatched draw's: the depth is reprojected there

// how a draw past the volumetric fog's pass takes it, by its colour's blend factors
uint8_t FogMode(uint32_t blend_control);

constexpr float kGiRadius = 32.0f;  // world units the bounce reaches
constexpr float kGiGamma = 2.2f;

constexpr int kFogIndoorConstants = 64;  // where kViewHlsl's b1 holds the fog's FogIndoors
constexpr int kAoConstants = kFogIndoorConstants + int(sizeof(FogIndoors) / sizeof(float));
static_assert(kFogIndoorAreas * 2 == 16 && kFogIndoorPoints / 2 == 32, "kViewHlsl's indoor arrays");
constexpr float kAoRadius = 0.8f;    // world units, the engine's are metres
constexpr float kAoMaxSpan = 0.15f;  // of the view's height, the most one pixel's samples may cover

// ray traced shadows: each shadow map's draws stream out their clip position and the interpolator an alpha test reads,
// divided into the map's uv and depth at its resolve and built into the scene its receivers trace
constexpr uint32_t kCasterStride = 32;
constexpr uint64_t kCasterRecords = 8ull << 20;  // 2.8M triangles a frame, 256 MB
constexpr uint32_t kCasterDraws = 16384;
constexpr uint32_t kCasterBytes = 32;     // a caster as kRayShadowPrelude reads it, then its lighting
constexpr uint32_t kCasterTextured = 8;   // compare bit: its fetch is a colour map global illumination reads
constexpr uint32_t kDivideChunk = 65535 * 64 * 3;  // records one dispatch divides at most, a triangle a thread
constexpr uint64_t kRayIdleFrames = 60;   // a map's scene is freed once unresolved this long
constexpr float kRaySunSpread = 0.02f;    // tan of the sun's angular radius, as PCSS's
constexpr float kRayDisc = 2.0f;          // another light's disc radius, in stock texels of its map
constexpr float kStockSide = 1344.0f;     // a stock sun map; inside a vis area the maps are half

// b1 of kAoHlsl: the draws map the title's ndc over the whole w x h target as d says, rect is the scissor
void OcclusionConstants(const OcclusionArgs& a, const DrawConstants& d, const RECT& rect, uint32_t w,
                        uint32_t h, float c[kAoConstants]);

// a depth resolve's formats
bool DepthFormat(xenos::TexFormat f);
// a colour map's formats, not a normal map's two channels or a mask's one
bool AlbedoFormat(xenos::TexFormat f);

constexpr int32_t kResolveBlock = 8;  // the library rounds a resolve's right and bottom edges up to this
// title texels in host order into guest memory as the texture lays them out, as far as its level's memory reaches
void WriteTitleTexels(const uint8_t* p, uint32_t row_pitch, uint32_t w, uint32_t h, const xenos::TextureFetch& t);

// original Xbox ocean: one square resolve (the reflection map) beside a wide one (the screen behind the water). find(i)
// is the resolve pixel texture i reads, null for none
template <class Find>
bool PickOceanReflection(const ShaderInfo& info, Find find, ShaderOptions& opt) {
    int reflection = -1;
    bool screen = false;
    for (uint32_t i = 0; i < info.textures.size(); i++) {
        const auto* r = find(i);
        if (!r) continue;
        if (r->width == r->height && reflection >= 0) return false;
        if (r->width == r->height) reflection = int(i);
        if (r->width > r->height) screen = true;
    }
    if (reflection < 0 || !screen) return false;
    opt.tex_flags[reflection] |= fcip::kOceanReflection;
    opt.tex_flags[fcip::kOceanOut] |= fcip::kOceanReflection;
    return true;
}

// a blur pass's draws over an upscaled resolve: its taps, whole title texels apart, would skip host texels. The
// resolve's host texels per title texel, 0 for none
template <class Find>
float PickBlur(const ShaderInfo& info, Find find, ShaderOptions& opt) {
    for (uint32_t i = 0; i < info.textures.size(); i++) {
        const auto* r = find(i);
        if (!r || r->scale <= 1) continue;
        opt.tex_flags[fcip::kBlurOut] = 1;
        return r->scale;
    }
    return 0;
}

// the sign of a triangle's area in the map's uv that the draw's raster culls, 0 none: a front face is clockwise in the
// window, counterclockwise with PA_SU_SC_MODE_CNTL bit 2 clear, and clockwise is a positive area with y down
int32_t CulledWinding(uint32_t su_mode);
constexpr uint32_t kDivideConstants = 8;  // kDivideHlsl's b0, in dwords

// vertices a triangle draw streams out, none for other primitives
uint32_t TriangleVertices(const DrawArgs& a, D3D_PRIMITIVE_TOPOLOGY topo, uint32_t count, bool cut);

// the radical inverse of i in base b, 0 to 1
float Halton(uint32_t i, uint32_t b);

// b5 of a motion draw
struct MotionConstants {
    float reproject[16];
    // 0 left to the depth's reprojection, 1 run over the previous constants, 2 its position held still in the world,
    // 3 held still on screen
    uint32_t prev;
    uint32_t unused[3];
};

// a draw that writes depth and its colour unblended, or a depth tested one blended by its alpha (foliage, grass)
bool WritesMotion(const State& s, const ShaderInfo& ps);

// a motion draw matched to last frame's: that draw, null for none, its MotionConstants::prev, and whether an object
// position told it apart
struct MotionMatch {
    const MotionHistory::Draw* last = nullptr;
    uint32_t mode = 0;
    bool placed = false;
};
MotionMatch MatchMotion(MotionHistory& history, const State& s, const DrawArgs& a, const ShaderInfo& vs);

// mode 1 to 3: identity + shift * (identity - simulate)
std::array<float, 9> ColourBlindMatrix(uint32_t mode);

}  // namespace gpu
