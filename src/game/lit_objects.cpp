// Every count of lamps reaching an object is a shader of its own (PIXEL_LIGHT_COUNT in PerPixelPhong.fx), so inside vis
// areas objects keep asking for new ones. While shaders build in the background an object draws with fewer lamps until
// its own version is ready: it never waits and never vanishes. The plainest versions are built first.
#include "game/lit_objects.h"

#include <chrono>  // diag
#include <unordered_set>

#include "common/render_pass.h"
#include "common/settings.h"
#include "core/log.h"  // diag
#include "d3d/first_view.h"
#include "d3d/shader_archive.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

PPC_EXTERN_FUNC(GUEST_ORIG(Phong_SetLights));
PPC_EXTERN_FUNC(GUEST_ORIG(Technique_Bind));
PPC_EXTERN_FUNC(GUEST_ORIG(Shader_CompileVertex));
PPC_EXTERN_FUNC(GUEST_ORIG(Shader_CompilePixel));

namespace {

constexpr uint32_t kEngineVisAreas = 0x37C;  // null in the front end's scenes
// renderer: its pipeline registry, entries of 0x18 bytes from +8 to +0xC with the pipeline at +8
constexpr uint32_t kRendererPipelines = 0x10;
constexpr uint32_t kRegistryFirst = 0x8;
constexpr uint32_t kRegistryEnd = 0xC;
constexpr uint32_t kEntrySize = 0x18;
constexpr uint32_t kEntryPipeline = 0x8;
// pipeline: vtable first, its light setup at +8
constexpr uint32_t kPipelineSetLights = 0x8;
constexpr uint32_t kPipelineShaders = 0x4;
constexpr uint32_t kPipelineTechnique = 0x8;

// a version of a lit shader, packed as 8250DDE8 does for the vertex and the pixel shader
struct Version {
    uint32_t skinned = 0;
    uint32_t shadow = 0;
    uint32_t sun = 0;
    uint32_t lamps = 0;
    uint32_t vertex_lamps = 0;
    uint32_t Vertex() const { return vertex_lamps << 6 | lamps << 3 | sun << 2 | shadow << 1 | skinned; }
    uint32_t Pixel() const { return uint32_t(vertex_lamps != 0) << 5 | lamps << 2 | sun << 1 | shadow; }
};

Version FromVertex(uint32_t v) { return {v & 1, v >> 1 & 1, v >> 2 & 1, v >> 3 & 7, v >> 6}; }

thread_local uint32_t t_technique = 0;  // the lit pipeline's whose lights were set last
thread_local bool t_trying = false;     // binding a version nobody asked for
thread_local bool t_missing = false;    // which shaders.dat lacks

void Bind(PPCContext& ctx, uint8_t* base, uint32_t shaders, uint32_t technique, const Version& v) {
    ctx.r[3] = shaders;
    ctx.r[4] = technique;
    ctx.r[5] = v.Vertex();
    ctx.r[6] = v.Pixel();
    GUEST_ORIG(Technique_Bind)(ctx, base);
}

// binds v if the game ships it, which asks for its pipelines, soon first; true when they are built
bool TryVersion(PPCContext& ctx, uint8_t* base, uint32_t shaders, uint32_t technique, const Version& v, bool soon) {
    static std::unordered_set<uint64_t> missing;
    uint64_t key = uint64_t(technique) << 32 | v.Vertex();
    if (missing.contains(key)) return false;
    t_trying = true;
    t_missing = false;
    Bind(ctx, base, shaders, technique, v);
    t_trying = false;
    if (t_missing) missing.insert(key);
    return !t_missing && uint8_t(ctx.r[3]) && d3d::BoundBuilt(R32(SYM_Device_pointer), soon) == d3d::Built::Yes;
}

// the plain versions of lit pipeline n: no lamp or one, with and without sun, shadow and skin
constexpr uint32_t kPlainVersions = 16;
Version Plain(uint32_t i) { return {i & 1, i >> 1 & 1, i >> 2 & 1, i >> 3 & 1, 0}; }

// one plain version a scene, so asking for them all takes no frame long
void AskForPlain(PPCContext& ctx, uint8_t* base) {
    static uint32_t pass = 0;
    static uint32_t next = 0;
    if (pass != d3d::ShaderArchivePass()) next = 0;
    pass = d3d::ShaderArchivePass();
    uint32_t renderer = R32(SYM_Renderer_pointer);
    uint32_t registry = renderer ? R32(renderer + kRendererPipelines) : 0;
    if (!registry) return;
    uint32_t first = R32(registry + kRegistryFirst);
    uint32_t count = (R32(registry + kRegistryEnd) - first) / kEntrySize;
    for (; next < count * kPlainVersions; next++) {
        uint32_t pipeline = R32(first + next / kPlainVersions * kEntrySize + kEntryPipeline);
        uint32_t vtable = pipeline ? R32(pipeline) : 0;
        if (!vtable || R32(vtable + kPipelineSetLights) != SYM_Phong_SetLights) continue;
        uint32_t technique = R32(pipeline + kPipelineTechnique);
        if (!technique) continue;
        TryVersion(ctx, base, R32(pipeline + kPipelineShaders), technique, Plain(next % kPlainVersions), false);
        next++;
        return;
    }
}

}  // namespace

void fcip::UpdateDraws(PPCContext& ctx, uint8_t* base) {
    uint32_t engine = R32(SYM_C3DEngine_pointer);
    bool level = engine && R32(engine + kEngineVisAreas);
    bool followed = !level || d3d::FollowSettings();
    bool built = d3d::ShaderArchiveDone() == 100;
    // with async off only what the archive could not know of is left to build once it is done
    bool whole = Get().loading_shaders && built && followed;
    if (!level) g_draws = Draws::Menus;
    else g_draws = whole ? Draws::Whole : Draws::Async;
    if (level) d3d::FirstViewScene();
    if (built) return;
    PPCContext kept = ctx;
    AskForPlain(ctx, base);
    ctx = kept;
}

// (pipeline, light setup, params)
PPC_FUNC(GUEST(Phong_SetLights)) {
    t_technique = R32(uint32_t(ctx.r[3]) + kPipelineTechnique);
    GUEST_ORIG(Phong_SetLights)(ctx, base);
}

// (shaders, technique, vertex version, pixel version): true when bound
PPC_FUNC(GUEST(Technique_Bind)) {
    uint32_t shaders = uint32_t(ctx.r[3]);
    uint32_t technique = uint32_t(ctx.r[4]);
    Version want = FromVertex(uint32_t(ctx.r[5]));
    GUEST_ORIG(Technique_Bind)(ctx, base);
    if (technique != t_technique || fcip::g_draws != fcip::Draws::Async || d3d::ShaderArchiveDone() == 100) return;
    if (d3d::BoundBuilt(R32(SYM_Device_pointer), true) != d3d::Built::No) return;
    Version less = want;
    while (less.lamps || less.vertex_lamps) {
        if (less.vertex_lamps) less.vertex_lamps = 0;
        else less.lamps--;
        if (TryVersion(ctx, base, shaders, technique, less, true)) return;
    }
    // none yet: its own, left out until it is built
    Bind(ctx, base, shaders, technique, want);
}

// diag
static void Timed(PPCFunc* compile, PPCContext& ctx, uint8_t* base) {
    auto start = std::chrono::steady_clock::now();
    compile(ctx, base);
    LOGR("game compiled a shader itself in %.0f ms",
         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

// the game's own compiler, for a version shaders.dat lacks: slow, so never for a version only tried
PPC_FUNC(GUEST(Shader_CompileVertex)) {
    if (t_trying) t_missing = true;
    else Timed(GUEST_ORIG(Shader_CompileVertex), ctx, base);
}

PPC_FUNC(GUEST(Shader_CompilePixel)) {
    if (t_trying) t_missing = true;
    else Timed(GUEST_ORIG(Shader_CompilePixel), ctx, base);
}
