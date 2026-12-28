// default.xex: feral vision glows where the scene's alpha holds heat, which AlphaWrite.fx fills in by drawing every
// object again with its own.
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

constexpr uint32_t kDrawHeat = 0x4C;  // a queued draw: its heat, 1 for a body and 0.5 for a gun
constexpr float kAlphaRef = 128.0f / 255.0f;  // what the game tests alpha against
// the renderer's state flags
constexpr uint32_t kAlphaTest = 0x04;
constexpr uint32_t kDepthEqual = 0x20;

}  // namespace

// r3 the state flags of an object about to write its heat, r26 its draw. The alpha test threw away a mounted gun's
// 0.5, on the console too, so enemies glowed through it. It now writes wherever the gun was drawn.
void ColdObjectState(PPCContext& ctx, uint8_t*) {
    uint32_t flags = uint32_t(ctx.r[3]);
    if (!(flags & kAlphaTest) || GF(uint32_t(ctx.r[26]) + kDrawHeat) >= kAlphaRef) return;
    ctx.r[3] = (flags & ~kAlphaTest) | kDepthEqual;
}
