// what FCIP's renderers share that no graphics API holds
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <utility>

#include "common/render_pass.h"
#include "d3d/motion.h"
#include "d3d/occlusion.h"
#include "gpu/backend_common.h"
#include "gpu/state.h"
#include "gpu/xenos_format.h"

namespace gpu {

constexpr float kNoMotion = 32768;  // the drawn motion's clear, and an unmatched draw's: the depth is reprojected there

// render thread: until the build threads are done with a draw's shader, which take every spare core meanwhile
void WaitBuilt(std::atomic<bool>& building);

// what a query answers when a draw it counts was left out: more samples than any title target holds, so the game
// never hides what it could not test
constexpr uint32_t kAllSeen = 1u << 24;

// who hashes a texture ahead: a pool thread or, when it is wanted first, the render thread
enum HashState : uint32_t { kHashWaiting, kHashTaken, kHashDone };

// a texture's hash ahead, unless another thread took it
template <class Texture>
void TakeHash(Texture& tex) {
    uint32_t waiting = kHashWaiting;
    if (!tex.next_state.compare_exchange_strong(waiting, kHashTaken)) return;
    tex.next_hash = GuestHash(tex.guest, tex.guest_levels);
    tex.next_state.store(kHashDone, std::memory_order_release);
}

// where a fenced draw's upload is kept for later ones that read the same bytes
constexpr size_t kKeptUploads = 4096;  // a power of two
inline size_t KeptSlot(const void* data, uint64_t a, uint64_t b) {
    uint64_t h = (uint64_t(reinterpret_cast<uintptr_t>(data)) + a * 31 + b) * 0x9E3779B97F4A7C15ull;
    return size_t(h >> 52) & (kKeptUploads - 1);
}

// a draw's indices as the host draws them, made in src and out: byte order fixed, fans, quads and loops made lists;
// empty when there is nothing to draw
const std::vector<uint32_t>& ListIndices(const DrawArgs& a, D3D_PRIMITIVE_TOPOLOGY& topo, uint32_t& min, uint32_t& max,
                                         std::vector<uint32_t>& src, std::vector<uint32_t>& out);

// the fetch constant's swizzle as the translated shaders' Swizzled reads it: 3 bits a component, 4 zero, 5 one
inline uint32_t Swizzle(const xenos::TextureFetch& t) {
    return uint32_t(t.swizzle[0]) | uint32_t(t.swizzle[1]) << 3 | uint32_t(t.swizzle[2]) << 6 |
           uint32_t(t.swizzle[3]) << 9;
}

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

constexpr uint32_t kPitchAlign = 80;         // EDRAM tile width a guest pitch rounds up to
constexpr uint64_t kShadowIdleFrames = 120;  // shadow frames a shadow map may go unused before it is freed
constexpr uint64_t kSideGrace = 8;           // presents the previous shadow side is still drawn after a change
// a guest width of a shadow map of side, or of half of it inside a vis area
bool FitsSide(uint32_t width, uint32_t side);

// shadow map targets and their resolves by the shadow frame that last used them and their guest width: a new side,
// distance or vis area leaves some behind
class ShadowMaps {
public:
    // a shadow map pitch of the side now or, for frames recorded before the last change, the one before
    bool Width(uint32_t width, uint64_t presents) const;
    // a shadow map draw into the target at key
    void Drew(uint64_t key, uint32_t width) {
        targets_[key] = {frame_, width};
        drawn_ = true;
    }
    // a resolve from the target at key to base, kept when that target is a shadow map's; true then
    bool Resolve(uint64_t key, uint32_t base, uint32_t width);
    // the resolve at base is a shadow map drawn as one of four inside a vis area
    bool Half(uint32_t base) const;
    // the soft filter's flags on a fetch of the map at base, none when it is no shadow map
    uint8_t SoftFlags(uint32_t base, bool far_map) const;
    // at each present: the setting's side, then the maps of a side it left or that no shadow frame drew for a while,
    // through drop_target(key) and drop_resolved(base), freed before the next frame makes others so two sides never
    // share VRAM; false when none went
    template <class DropTarget, class DropResolved>
    bool Present(uint64_t presents, DropTarget drop_target, DropResolved drop_resolved) {
        TakeSide(presents);
        if (std::exchange(drawn_, false)) frame_++;
        auto unused = [&](const Use& u) { return frame_ - u.frame > kShadowIdleFrames || !FitsSide(u.width, side_); };
        size_t kept = targets_.size() + resolves_.size();
        std::erase_if(targets_, [&](const auto& entry) {
            if (!unused(entry.second)) return false;
            drop_target(entry.first);
            return true;
        });
        std::erase_if(resolves_, [&](const auto& entry) {
            if (!unused(entry.second)) return false;
            drop_resolved(entry.first);
            return true;
        });
        return targets_.size() + resolves_.size() != kept;
    }

private:
    struct Use {
        uint64_t frame = 0;
        uint32_t width = 0;
    };
    void TakeSide(uint64_t presents);
    std::unordered_map<uint64_t, Use> targets_;
    std::unordered_map<uint32_t, Use> resolves_;
    uint64_t frame_ = 0;  // frames that drew a shadow map
    bool drawn_ = false;
    uint32_t side_ = 0;       // SunShadowSide at the last present
    uint32_t last_side_ = 0;  // the one before, which frames recorded before the change still draw
    uint64_t changed_ = 0;    // the present it changed at
};

// a water draw into the caustics' target: the wide colour resolve it shows behind it takes the light, its index plus
// one on kCausticsOut; false when it shows none, as lakes and rivers, whose light goes under them first. find(i) is
// the colour resolve texture i reads, null for none
template <class Find>
bool PickCausticsScreen(const ShaderInfo& info, Find find, ShaderOptions& opt) {
    for (uint32_t i = 0; i < info.textures.size(); i++) {
        const auto* r = find(i);
        if (!r || r->width <= r->height) continue;
        opt.tex_flags[fcip::kCausticsOut] = uint8_t(i + 1);
        return true;
    }
    return false;
}

// the sun maps a draw's pixel shader reads
struct SunPick {
    fcip::SunMaps maps;     // count: the sharper maps it reads
    uint32_t samplers = 0;  // a bit per shadow sampler the far map is bound to
};
// the sharper sun maps and the soft filter, with flags on each pixel shader fetch of a shadow map; has(base) is whether
// a sharper map's resolve is held. False when the draw reads no far sun map
bool PickSunMaps(const State& s, const ShaderInfo& info, const ShadowMaps& shadows,
                 const std::function<bool(uint32_t)>& has, ShaderOptions& opt, SunPick& pick);
// g_ext of a draw reading the sun maps, as EmitSunMaps takes it
void SunConstants(const SunPick& pick, float ext[4]);

// mode 1 to 3: identity + shift * (identity - simulate)
std::array<float, 9> ColourBlindMatrix(uint32_t mode);

}  // namespace gpu
