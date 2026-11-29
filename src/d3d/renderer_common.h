// what FCIP's renderers share that no graphics API holds
#pragma once
#include <windows.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>

#include <array>
#include <cstdint>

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

// mode 1 to 3: identity + shift * (identity - simulate)
std::array<float, 9> ColourBlindMatrix(uint32_t mode);

}  // namespace gpu
