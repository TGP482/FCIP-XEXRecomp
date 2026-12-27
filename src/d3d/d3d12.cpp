#include "gpu/backend.h"
#include "gpu/compiler.h"
#include "gpu/ext.h"
#include "gpu/latency.h"
#include "gpu/shaders.h"
#include "gpu/texturedumper.h"
#include "gpu/xenos_format.h"

#include <dxgi1_6.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <functional>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "app/app.h"
#include "common/aspect.h"
#include "common/menu.h"
#include "common/render_pass.h"
#include "common/settings.h"
#include "d3d/fsr.h"
#include "d3d/motion.h"
#include "d3d/occlusion.h"
#include "d3d/pass_hlsl.h"
#include "d3d/readback.h"
#include "d3d/renderer_common.h"
#include "d3d/shader_archive.h"
#include "d3d/cas_shader.h"
#include "d3d/smaa_shader.h"
#include "d3d/smaa_textures.h"
#include "backends/imgui_impl_dx12.h"
#include "backends/imgui_impl_win32.h"
#include "core/diag.h"
#include "core/log.h"
#include "imgui.h"
#include "kernel/memory.h"

namespace gpu {

std::atomic<bool> g_ray_tracing{false};
std::atomic<bool> g_helper_lanes{false};  // shader model 6.6: traced shadows skip the pixels kept for derivatives

bool RayTracing() { return g_ray_tracing; }

std::string VariantHlsl(ShaderStage stage, const uint32_t* code, size_t dwords, const ShaderOptions& opt,
                        ShaderInfo& info, const wchar_t*& profile, ShaderTarget target) {
    // the title's depth is stored as it writes it, far at 0
    ShaderOptions title = opt;
    title.title_depth = true;
    // Direct3D 11's: shader model 5 through FXC
    if (target == ShaderTarget::Dxbc) {
        profile = stage == ShaderStage::Vertex ? L"vs_5_0" : L"ps_5_0";
        return TranslateShader(stage, code, dwords, title, info, ShaderTarget::Dxbc);
    }
    // Vulkan's: SPIR-V through DXC
    if (target == ShaderTarget::Spirv) {
        profile = stage == ShaderStage::Vertex ? L"vs_6_0" : L"ps_6_0";
        return TranslateShader(stage, code, dwords, title, info, ShaderTarget::Spirv);
    }
    std::string hlsl = TranslateShader(stage, code, dwords, title, info);
    bool rays = stage == ShaderStage::Pixel && opt.tex_flags[fcip::kShadowOut] == fcip::kShadowTraced;
    profile = L"vs_6_0";
    if (stage == ShaderStage::Pixel) profile = rays ? L"ps_6_5" : L"ps_6_0";
    if (rays && g_helper_lanes) {
        profile = L"ps_6_6";
        hlsl = "#define HELPER_LANES\n" + hlsl;
    }
    return hlsl;
}

namespace {

// a translation of the title's microcode for one set of options
struct Variant {
    ShaderInfo info;
    std::string hlsl;  // until a draw first uses the variant
    const wchar_t* profile = nullptr;
    std::vector<uint8_t> dxil;
    uint64_t key = 0;  // of the DXIL, so a cached pipeline of other DXIL never matches
    uint64_t shader = 0;  // Shader::hash
    ShaderOptions opt;
    std::atomic<bool> building{false};  // compiling on a build thread; dxil and key are read once it is done
    Wanted wanted{0};
};

// the variants this renderer built for a shader, and what its draws need to know of it
struct DxilShader final : ShaderHost {
    std::unordered_map<uint64_t, std::unique_ptr<Variant>> variants;
    ShaderOptions last_opt;  // the last variant asked for, found again without a hash
    Variant* last = nullptr;
    fcip::FirstFetch first_fetch;  // pixel: what an alpha tested shadow caster's test reads
    bool material = false;         // pixel: tints its texture by fcip::kMaterialColour
    bool ambient = false;          // reads the ambient its draw is lit by, fcip::kPsAmbient or fcip::kVsAmbient
};

DxilShader& Host(const Shader* s) { return static_cast<DxilShader&>(*s->host[size_t(ShaderTarget::Dxil)]); }

using Microsoft::WRL::ComPtr;

// what anti latency waits on: the frame fence
class FenceWaiter final : public latency::FrameFence {
public:
    explicit FenceWaiter(ComPtr<ID3D12Fence> fence)
        : fence_(std::move(fence)), event_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
    ~FenceWaiter() override { CloseHandle(event_); }
    void Wait(uint64_t value) override {
        if (fence_->GetCompletedValue() < value && SUCCEEDED(fence_->SetEventOnCompletion(value, event_))) {
            WaitForSingleObject(event_, INFINITE);
        }
    }

private:
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_;
};

uint64_t VariantKey(uint64_t shader, const ShaderOptions& opt) { return Hash64(&opt, sizeof(opt), shader); }

// variants the boot compile translated, so a draw's first use of one skips the translation
struct Translated {
    ShaderInfo info;
    const wchar_t* profile = nullptr;
    HlslKey hlsl;
};
std::mutex g_translated_lock;
std::unordered_map<uint64_t, Translated> g_translated;

// the boot compile's translation and DXIL; false when it has none
bool TakeTranslation(uint64_t key, Variant& v) {
    std::lock_guard lock(g_translated_lock);
    auto it = g_translated.find(key);
    if (it == g_translated.end() || !FindDxil(it->second.hlsl, v.dxil)) return false;
    v.info = it->second.info;
    v.profile = it->second.profile;
    v.key = Hash64(v.dxil.data(), v.dxil.size());
    return true;
}

constexpr int kFrames = 3;  // frames in flight, one more queued than the GPU runs
constexpr uint64_t kUploadSize = 96ull << 20;  // per frame, more chunks while a frame needs them
constexpr uint64_t kDrawUploads = 16ull << 20;  // a draw's indices, vertices and constants, at most
constexpr uint64_t kTexelChunk = 32ull << 20;  // texture data per frame, more chunks while a burst lasts
constexpr uint32_t kViewsPerFrame = 1u << 18;
constexpr uint32_t kSamplerCount = 2048;
constexpr uint32_t kRtvCount = 1024;
constexpr uint32_t kDsvCount = 256;
constexpr uint32_t kQueryCount = kQuerySlots;
constexpr DXGI_FORMAT kGammaLutFormat = DXGI_FORMAT_R16G16B16A16_UNORM;
constexpr uint32_t kVsTextures = 16;
constexpr uint32_t kPsTextures = 32;
constexpr uint32_t kTextureViews = 16384;  // made views kept for copying, started over when full
constexpr uint32_t kConstBytes = 256 * 16;
constexpr uint32_t kCbAlign = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr uint32_t kEdramTiles = 2048;
constexpr uint32_t kTileRows = 16;  // samples per EDRAM tile column
constexpr DXGI_FORMAT kSwapFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
// HDR10 output: back buffers in PQ over BT.2020, the frame and the panel drawn into their own targets first; SDR white
// and peak in nits when Windows can't tell
constexpr DXGI_FORMAT kHdr10Format = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kOutFrameFormat = DXGI_FORMAT_R16G16B16A16_UNORM;  // the frame before PQ
constexpr int kOutFrame = 0;
constexpr int kOutPanel = 1;
constexpr int kOutTargets = 2;
constexpr uint32_t kNullRtv = kRtvCount + kFrames;  // a target slot between bound ones, written nowhere
constexpr DXGI_FORMAT kNullRtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr uint32_t kOutRtv = kNullRtv + 1;  // the HDR10 output's frame and panel targets
constexpr int kSmaaTargets = 3;
constexpr uint32_t kSmaaRtv = kOutRtv + kOutTargets;  // SMAA's edges, blend weights and blended frame
constexpr int kAoTargets = 2;
constexpr uint32_t kAoRtv = kSmaaRtv + kSmaaTargets;  // ambient occlusion's raw pass and first blur
constexpr uint32_t kMotionRtv = kAoRtv + kAoTargets;  // motion vectors as the draws wrote them, then completed
constexpr DXGI_FORMAT kMotionFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr uint32_t kHudlessRtv = kMotionRtv + 2;  // frame generation's two back buffers without the HUD
constexpr uint32_t kAlbedoRtv = kHudlessRtv + 2;   // global illumination's albedo, then its traced light and first blur
constexpr uint32_t kGiRtv = kAlbedoRtv + 1;
constexpr int kGiTargets = 2;
constexpr uint32_t kFogRtv = kGiRtv + kGiTargets;  // volumetric fog's medium, then its march and blur at half size
constexpr int kFogTargets = 3;
constexpr uint32_t kCloudRtv = kFogRtv + kFogTargets;  // volumetric clouds' march
constexpr uint32_t kCausticsRtv = kCloudRtv + 1;       // the caustics' light
constexpr uint32_t kTaaRtv = kCausticsRtv + 1;        // TAA's two histories, this frame's and the last
constexpr uint32_t kMotionDepthRtv = kTaaRtv + 2;  // frame generation's depth: a multisampled scene's sample 0
constexpr uint32_t kRtvSlots = kMotionDepthRtv + 1;
constexpr DXGI_FORMAT kAlbedoFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kGiFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
// a full float: the water's draws fade the light by the floor's distance less theirs, which half floats step through
constexpr DXGI_FORMAT kCausticsFormat = DXGI_FORMAT_R32G32B32A32_FLOAT;
constexpr uint64_t kSceneTarget = 1ull << 62;  // targets_ key bit of a target at the scene's scale, before FSR
constexpr DXGI_FORMAT kUpscaledFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

enum : uint32_t {
    kRootVsConsts,
    kRootPsConsts,
    kRootFlow,
    kRootDraw,
    kRootFetch,
    kRootVsViews,
    kRootPsViews,
    kRootVsSamplers,
    kRootPsSamplers,
    kRootPrevConsts,  // a motion draw's vertex constants last frame
    kRootMotion,
    kRootHeap,  // the whole view heap, for ray traced shadows' alpha tests; only with ray tracing
    kRootCount,
};

uint32_t Bits(uint32_t v, uint32_t at, uint32_t n) { return v >> at & ((1u << n) - 1); }
int32_t SignedBits(uint32_t v, uint32_t at, uint32_t n) { return int32_t(Bits(v, at, n) << (32 - n)) >> (32 - n); }

uint32_t Be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

// GPU addresses are physical, read through the 4 KB page window
const uint8_t* Guest(uint32_t address) { return mem::Base() + mem::VirtualFromPhysical(address); }

D3D12_RESOURCE_DESC BufferDesc(uint64_t bytes) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

D3D12_RESOURCE_DESC TextureDesc(DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t depth = 1, uint32_t mips = 1,
                                bool volume = false) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = std::max(w, 1u);
    d.Height = std::max(h, 1u);
    d.DepthOrArraySize = UINT16(std::max(depth, 1u));
    d.MipLevels = UINT16(std::max(mips, 1u));
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    return d;
}

// render target formats (RB_COLOR_INFO), held in the closest host format with at least their range
DXGI_FORMAT ColorFormat(uint32_t f) {
    switch (f) {
        case 0: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 1: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case 2:
        case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 4:
        case 6: return DXGI_FORMAT_R16G16_FLOAT;
        case 14: return DXGI_FORMAT_R32_FLOAT;
        case 15: return DXGI_FORMAT_R32G32_FLOAT;
        default: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
}
DXGI_FORMAT ColorResourceFormat(uint32_t f) { return f <= 1 ? DXGI_FORMAT_R8G8B8A8_TYPELESS : ColorFormat(f); }
DXGI_FORMAT ColorReadFormat(uint32_t f) { return f <= 1 ? DXGI_FORMAT_R8G8B8A8_UNORM : ColorFormat(f); }
bool WideColor(uint32_t f) { return f == 5 || f == 7 || f == 12 || f == 15; }

// D3D12 compare functions are the console's plus one
D3D12_COMPARISON_FUNC Compare(uint32_t f) { return D3D12_COMPARISON_FUNC(f + 1); }

D3D12_BLEND BlendFactor(uint32_t f, bool alpha) {
    switch (f) {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 4: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case 5: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case 6: return D3D12_BLEND_SRC_ALPHA;
        case 7: return D3D12_BLEND_INV_SRC_ALPHA;
        case 8: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case 9: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case 10: return D3D12_BLEND_DEST_ALPHA;
        case 11: return D3D12_BLEND_INV_DEST_ALPHA;
        case 12:
        case 14: return D3D12_BLEND_BLEND_FACTOR;
        case 13:
        case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
        case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
        default: return D3D12_BLEND_ONE;
    }
}

D3D12_BLEND_OP BlendOp(uint32_t f) {
    switch (f) {
        case 1: return D3D12_BLEND_OP_SUBTRACT;
        case 2: return D3D12_BLEND_OP_MIN;
        case 3: return D3D12_BLEND_OP_MAX;
        case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
        default: return D3D12_BLEND_OP_ADD;
    }
}

D3D12_TEXTURE_ADDRESS_MODE AddressMode(uint32_t clamp) {
    switch (clamp) {
        case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 3:
        case 5:
        case 7: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
        case 6: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
}

// what a texture fetch constant points at, uploaded once per change of its guest bytes
struct Texture {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t levels = 1;
    uint64_t hash = 0;
    uint64_t checked = ~0ull;  // present it was last hashed in
    uint8_t flags = 0;         // Extension::Decoded's
    // the guest bytes it covers, hashed ahead for the present in hashed_for
    xenos::TextureFetch guest;
    std::vector<xenos::Level> guest_levels;
    uint64_t next_hash = 0;
    uint64_t hashed_for = ~0ull;
    std::atomic<uint32_t> next_state = 0;  // HashState of next_hash
    // checks the bytes held; once watched, the write counts of its pages then and the write count it last saw
    uint32_t stable = 0;
    bool watched = false;
    uint64_t write_sum = 0;
    uint64_t writes_seen = 0;
    // the key the texture pack and the dumps know the bytes by, the texturedumper::Generation it was taken at, and
    // the pack image drawn in place of the guest's
    uint64_t pack_key = 0;
    uint32_t pack_gen = 0;
    Texture* swap = nullptr;
};

// who hashes a texture ahead: a pool thread or, when it is wanted first, the render thread
enum HashState : uint32_t { kHashWaiting, kHashTaken, kHashDone };
void TakeHash(Texture& tex);

// a resolve's copy, read in place of the guest texture at its address
struct Resolved {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;  // title texels
    uint32_t height = 0;
    uint32_t view = 0;  // RTV slot
    float scale = 1;    // host texels per title texel
};

// a resolve the CPU reads: a copy at title size each time the title resolves there
struct ReadBack {
    ComPtr<ID3D12Resource> buffer[kReadBacks];
    uint64_t seq[kReadBacks] = {};    // which resolve to the address each holds
    uint64_t fence[kReadBacks] = {};  // the submission it lands in
    std::shared_ptr<ReadCopy> copy[kReadBacks];  // another renderer's, in place of buffer and fence
    uint32_t next = 0;
    uint64_t frame_start = 0;   // resolves issued to the address when the title's frame began
    uint64_t last_frame = 0;    // those the frame before issued
    uint64_t frame_before = 0;  // and the one before that
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;  // the resolve's title texels
    uint32_t height = 0;
    uint32_t copy_width = 0;  // with the blocks it wrote past them
    uint32_t copy_height = 0;
    uint32_t row_pitch = 0;
};

// the title's CPU reads of resolves, which the render thread answers in command order
struct CpuReads {
    std::mutex lock;
    std::condition_variable ran;
    std::unordered_map<uint32_t, uint64_t> issued;  // resolves the title issued, by address
    std::unordered_map<uint32_t, uint64_t> done;    // those the render thread ran
    std::unordered_map<uint32_t, ReadBack> read;    // addresses the CPU reads
    ID3D12Fence* fence = nullptr;
    uint64_t queued = 0;  // Copy calls
    uint64_t run = 0;     // those the render thread ran
};
CpuReads g_cpu;

// everything a pipeline depends on beyond the root signature
struct PipelineKey {
    uint64_t vs = 0;
    uint64_t ps = 0;
    uint32_t rt_formats[4] = {};
    uint32_t ds_format = 0;
    uint32_t samples = 1;
    uint32_t blend[4] = {};
    uint32_t color_mask = 0;
    uint32_t color_control = 0;
    uint32_t depth_control = 0;
    uint32_t stencil = 0;  // read and write masks
    uint32_t su_mode = 0;
    float poly_scale = 0;
    uint32_t topology = 0;
    uint32_t strip_cut = 0;
    uint32_t stream_out = 0;  // a kStreamCaster, 0 none
    uint32_t motion = 0;      // kMotionTarget's format, 0 none
    uint32_t albedo = 0;      // fcip::kAlbedoTarget's use, kAlbedo*
    uint32_t pass = 0;  // a pass before the draw, 0 none; the key is hashed and compared as bytes, so no padding
};
// a pass's pipeline: the depth alone, no colour written; or the caustics' light multiplied into colour 0 under water
enum : uint32_t { kDepthPass = 1, kCausticsPass = 2 };
enum : uint32_t { kAlbedoWrite = 1, kAlbedoClear = 2 };

// cache/pipelines.bin: the header, then per pipeline its record, the shaders' DXIL and the driver's blob
constexpr uint32_t kPipelineCacheMagic = 0x33505358;
struct PipelineRecord {
    PipelineKey key;
    uint32_t vs_size = 0;
    uint32_t ps_size = 0;
    uint32_t blob_size = 0;
    uint32_t unused = 0;  // no padding: written as bytes
};

// a pipeline read from the cache, pointing into the file's bytes
struct CachedPipeline {
    PipelineKey key;
    D3D12_SHADER_BYTECODE vs{};
    D3D12_SHADER_BYTECODE ps{};
    D3D12_CACHED_PIPELINE_STATE blob{};
};


struct Alloc {
    ID3D12Resource* res;
    uint64_t offset;
    uint8_t* cpu;
    D3D12_GPU_VIRTUAL_ADDRESS gpu;
};

struct UploadChunk {
    ComPtr<ID3D12Resource> res;
    uint8_t* map = nullptr;
    uint64_t size = 0;
    uint64_t used = 0;
};

struct UploadChunks {
    std::vector<UploadChunk> list;
    size_t at = 0;  // the chunk in use
};

struct Frame {
    ComPtr<ID3D12CommandAllocator> alloc;
    UploadChunks ring;
    UploadChunks texels;  // apart from the ring, as a draw's vertex view covers one ring chunk
    uint32_t views = 0;
    uint64_t fence = 0;
    std::vector<ComPtr<ID3D12Resource>> garbage;
};

UploadChunk MakeChunk(ID3D12Device* dev, uint64_t size) {
    UploadChunk c;
    c.size = size;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd = BufferDesc(size);
    dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                 IID_PPV_ARGS(&c.res));
    c.res->Map(0, nullptr, reinterpret_cast<void**>(&c.map));
    return c;
}

// where size bytes fit in the chunk in use, moving on to the next chunk or a new one
uint64_t Room(ID3D12Device* dev, UploadChunks& chunks, uint64_t size, uint64_t align, uint64_t chunk_size) {
    for (; chunks.at < chunks.list.size(); chunks.at++) {
        const UploadChunk& c = chunks.list[chunks.at];
        uint64_t o = (c.used + align - 1) & ~(align - 1);
        if (o + size <= c.size) return o;
    }
    chunks.list.push_back(MakeChunk(dev, std::max(size, chunk_size)));
    return 0;
}

Alloc Take(UploadChunks& chunks, uint64_t offset, uint64_t size) {
    UploadChunk& c = chunks.list[chunks.at];
    c.used = offset + size;
    return {c.res.Get(), offset, c.map + offset, c.res->GetGPUVirtualAddress() + offset};
}

// once the frame's GPU work is done; chunks it did not reach last time go
void Recycle(UploadChunks& chunks) {
    if (chunks.list.empty()) return;
    chunks.list.resize(chunks.at + 1);
    for (UploadChunk& c : chunks.list) c.used = 0;
    chunks.at = 0;
}

// the vertex bytes: a whole ring chunk, raw
D3D12_SHADER_RESOURCE_VIEW_DESC RawView(const UploadChunk& c) {
    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer.NumElements = UINT(c.size / 4);
    raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return raw;
}

// a draw's render targets as OMSetRenderTargets takes them, 0 for none
struct TargetViews {
    SIZE_T rtv[fcip::kAlbedoTarget + 1] = {};
    SIZE_T dsv = 0;
};

// Fenced draws read guest memory the title leaves alone until a fence past them passes, so what a fenced draw
// uploaded is used again by later ones until a fence passes or the upload ring starts over (an epoch)
constexpr size_t kKeptUploads = 4096;  // a power of two

struct KeptVertices {
    const uint8_t* data = nullptr;
    uint64_t first = 0;
    uint64_t end = 0;
    uint64_t epoch = 0;
    uint64_t offset = 0;  // in the upload ring
};

struct KeptIndices {
    const uint8_t* data = nullptr;
    uint32_t count = 0;
    uint32_t format = 0;  // index32, then the endian from bit 1
    uint64_t epoch = 0;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    uint32_t min = 0;
    uint32_t max = 0;
};

size_t KeptSlot(const void* data, uint64_t a, uint64_t b) {
    uint64_t h = (uint64_t(reinterpret_cast<uintptr_t>(data)) + a * 31 + b) * 0x9E3779B97F4A7C15ull;
    return size_t(h >> 52) & (kKeptUploads - 1);
}

struct Query {
    uint64_t fence = 0;  // submission the result is resolved in, 0 while recording
    bool open = false;
    bool missed = false;  // a draw it counts was left out
};

constexpr DXGI_FORMAT kAoFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr uint32_t kRayCounter = 8;    // bytes of a draw's stream output counter
constexpr uint32_t kStreamCaster = 2;  // PipelineKey::stream_out, then kStreamCaster + 1 + n with interpolator n

// dst = dst * src.a + src; the alpha the game's blends read stays
void OcclusionBlend(D3D12_RENDER_TARGET_BLEND_DESC& b) {
    b.BlendEnable = TRUE;
    b.SrcBlend = D3D12_BLEND_ONE;
    b.SrcBlendAlpha = D3D12_BLEND_ZERO;
    b.DestBlend = D3D12_BLEND_SRC_ALPHA;
    b.DestBlendAlpha = D3D12_BLEND_ONE;
    b.BlendOp = D3D12_BLEND_OP_ADD;
    b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
}

// dst = dst * (1 + src): light the scene's own colour takes, as what it falls on reflects it
void CausticsBlend(D3D12_RENDER_TARGET_BLEND_DESC& b) {
    b.BlendEnable = TRUE;
    b.SrcBlend = D3D12_BLEND_DEST_COLOR;
    b.SrcBlendAlpha = D3D12_BLEND_ZERO;
    b.DestBlend = D3D12_BLEND_ONE;
    b.DestBlendAlpha = D3D12_BLEND_ONE;
    b.BlendOp = D3D12_BLEND_OP_ADD;
    b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
}


// a shadow map draw streamed out, kept until its target resolves or clears
struct CasterDraw {
    const Target* target = nullptr;
    uint32_t w = 0;  // the target's title pixels, which its ndc spans
    uint32_t h = 0;
    uint32_t count = 0;  // records
    uint32_t stream = 0;  // PipelineKey::stream_out
    bool alpha = false;
    uint32_t info[8] = {};  // kCasterBytes: first record, alpha view, alpha reference, compare and uv components,
                            // then its material colour 0xRRGGBB, 1 when the sun lights it and its ambient
    bool view = false;      // a camera pass draw for global illumination, divided into view space
    float ndc[4] = {};      // its ndc scale and offset over x and y
    int32_t cull = 0;       // the winding its raster culls, as kDivideHlsl's cull
};

// a caster's clip position, then the interpolator its alpha test reads or nothing; a lone position leaves the
// stride's padding unnamed, as vkd3d-proton reads every entry's semantic and a null gap entry crashes it
D3D12_STREAM_OUTPUT_DESC CasterOutput(uint32_t stream) {
    static const auto kDecls = [] {
        std::array<std::array<D3D12_SO_DECLARATION_ENTRY, 2>, 17> d{};
        for (uint32_t i = 0; i < d.size(); i++) {
            d[i][0] = {0, "SV_Position", 0, 0, 4, 0};
            if (i) d[i][1] = {0, "TEXCOORD", i - 1, 0, 4, 0};
        }
        return d;
    }();
    static const UINT kStrides[] = {kCasterStride};
    uint32_t i = stream - kStreamCaster;
    UINT entries = i ? 2 : 1;
    return {kDecls[i].data(), entries, kStrides, 1, 0};
}

uint64_t ResolvedKey(uint32_t base, uint64_t key) { return uint64_t(base) | key << 32; }


// XEX_PERF: what one second of frames cost, logged once a second
struct Perf {
    uint32_t frames = 0;
    uint32_t draws = 0;
    uint32_t clears = 0;
    uint32_t resolves = 0;
    uint32_t tex_uploads = 0;
    uint64_t tex_bytes = 0;
    uint64_t upload_bytes = 0;
    uint32_t shaders = 0;
    uint32_t pipelines = 0;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};
Perf g_perf;

void LogPerf() {
    Perf& p = g_perf;
    p.frames++;
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - p.start).count();
    if (secs < 1) return;
    double n = p.frames;
    constexpr double kMb = 1048576.0;
    LOGR("perf: %.1f fps, %.2f ms/frame | per frame %.0f draws, %.1f resolves, %.1f clears, %.1f texture uploads "
         "%.2f MB, %.2f MB upload ring | %u shaders, %u pipelines made",
         n / secs, secs * 1000 / n, p.draws / n, p.resolves / n, p.clears / n, p.tex_uploads / n,
         p.tex_bytes / n / kMb, p.upload_bytes / n / kMb, p.shaders, p.pipelines);
    p = Perf{};
}

// BMP: BITMAPFILEHEADER then BITMAPINFOHEADER, 32 bit top down
constexpr uint32_t kBmpHeaderBytes = 54;
constexpr uint32_t kBmpInfoBytes = 40;

void WriteBmp(const std::filesystem::path& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra) {
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};
    auto put = [&](int at, uint32_t v) { std::memcpy(hd + at, &v, 4); };
    put(2, kBmpHeaderBytes + uint32_t(bgra.size()));
    put(10, kBmpHeaderBytes);
    put(14, kBmpInfoBytes);
    put(18, w);
    put(22, uint32_t(-int32_t(h)));
    hd[26] = 1;   // planes
    hd[28] = 32;  // bits per pixel
    put(34, uint32_t(bgra.size()));
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(hd), kBmpHeaderBytes);
    f.write(reinterpret_cast<const char*>(bgra.data()), std::streamsize(bgra.size()));
}

// runs a job over an index range on the workers, with the caller (Run) or in the background (Start, then Wait)
class WorkPool {
public:
    WorkPool() {
        uint32_t workers = std::max(1u, std::thread::hardware_concurrency() / 2) - 1;
        for (uint32_t i = 0; i < workers; i++) threads_.emplace_back([this] { Work(); });
    }
    ~WorkPool() {
        {
            std::lock_guard lock(lock_);
            stop_ = true;
        }
        wake_.notify_all();
        for (std::thread& t : threads_) t.join();
    }

    void Run(size_t count, const std::function<void(size_t)>& job) {
        Start(count, job);
        Take();
        Wait();
    }
    // job lives until Wait returns
    void Start(size_t count, const std::function<void(size_t)>& job) {
        Wait();
        if (!count) return;
        {
            std::lock_guard lock(lock_);
            job_ = &job;
            count_ = count;
            next_ = 0;
            busy_ = threads_.size();
            generation_++;
        }
        wake_.notify_all();
    }
    void Wait() {
        std::unique_lock lock(lock_);
        done_.wait(lock, [&] { return busy_ == 0; });
    }

private:
    void Take() {
        for (size_t i = next_++; i < count_; i = next_++) (*job_)(i);
    }

    void Work() {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock lock(lock_);
                wake_.wait(lock, [&] { return stop_ || generation_ != seen; });
                if (stop_) return;
                seen = generation_;
            }
            Take();
            std::lock_guard lock(lock_);
            if (--busy_ == 0) done_.notify_one();
        }
    }

    std::vector<std::thread> threads_;
    std::mutex lock_;
    std::condition_variable wake_;
    std::condition_variable done_;
    const std::function<void(size_t)>* job_ = nullptr;
    size_t count_ = 0;
    std::atomic<size_t> next_ = 0;
    size_t busy_ = 0;
    uint64_t generation_ = 0;
    bool stop_ = false;
};

// a texture view as the draw needs it; Texture pointers live as long as the backend
struct ViewKey {
    const Texture* tex = nullptr;
    uint32_t dimension = 0;
    uint32_t mapping = 0;
    uint32_t fits = 0;
    uint32_t unused = 0;  // keeps the hashed bytes defined
    bool operator==(const ViewKey&) const = default;
};

struct ViewKeyHash {
    size_t operator()(const ViewKey& k) const { return size_t(Hash64(&k, sizeof(k))); }
};

struct FetchHash {
    size_t operator()(const std::array<uint32_t, 6>& f) const { return size_t(Hash64(f.data(), sizeof(f))); }
};

class D3D12Backend final : public Backend, public Context {
public:
    ~D3D12Backend() override;
    bool Init(uint32_t width, uint32_t height) override;
    void Adopt(Shader& s, const std::string& hlsl) override;
    bool MakeListed(const PipelineKey& recorded, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps);
    void Draw(const State& s, const DrawArgs& a) override;
    void Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
               const Rect* rect) override;
    void Resolve(const State& s, const ResolveArgs& r) override;
    void Copy(const CopyArgs& c) override;
    void Present(const uint32_t front[6]) override;
    void SetGamma(const uint16_t* ramp) override;
    void BeginQuery(uint32_t query) override;
    void EndQuery(uint32_t query) override;
    bool QueryResult(uint32_t query, uint32_t& samples) override;
    bool Lost() override { return lost_.load(std::memory_order_relaxed); }

    // Context
    ID3D12Device* Device() override { return dev_.Get(); }
    ID3D12GraphicsCommandList* List() override { return cl_.Get(); }
    void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) override;
    void Release(ComPtr<ID3D12Resource> r) override { CurrentFrame().garbage.push_back(std::move(r)); }
    D3D12_CPU_DESCRIPTOR_HANDLE View(const Target& t) override { return Rtv(t.view); }
    void Unbind() override;
    ID3D12Resource* Feedback(Target& t) override;
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha, uint32_t taps,
              float mul, DXGI_FORMAT rtv) override;
    void Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w,
              uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float p[8],
              float blend) override {
        Pass(hlsl, "vs", entry, rtv, rh, w, h, src, fmt, p, blend);
    }
    void Capture(Target& t, const char* tag, float mul) override;
    float Scale() const override { return scale_; }
    void GuestSize(uint32_t& w, uint32_t& h) const override {
        w = guest_w_;
        h = guest_h_;
    }
    uint64_t Presents() const override { return presents_; }

private:
    bool CreateDevice();
    bool CreateSwapChain();
    void CreateHeaps();
    bool CreateRootSignature();
    void CreateFrames();
    void LoadPipelineCache();
    void StorePipeline(const PipelineKey& k, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                       ID3D12PipelineState* pso);

    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    void Begin();
    void Submit(bool wait);
    void Kick();
    void WaitFence(uint64_t value);
    uint64_t RingRoom(uint64_t size, uint64_t align);
    Alloc Upload(uint64_t size, uint64_t align);
    Alloc UploadTexels(uint64_t size);
    D3D12_GPU_VIRTUAL_ADDRESS UploadConstants(const void* data, uint32_t size);
    uint32_t AllocViews(uint32_t n);
    D3D12_CPU_DESCRIPTOR_HANDLE ViewCpu(uint32_t i) const;
    D3D12_GPU_DESCRIPTOR_HANDLE ViewGuest(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE CopyView(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE TextureView(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE Dsv(uint32_t i) const;

    // targets
    uint32_t TargetHeight(const State& s) const;
    bool TargetKeyOf(const Surface& sf, bool depth, uint32_t width, uint64_t& map_key) const;
    Target* EnsureTarget(const Surface& sf, bool depth, uint32_t width, uint32_t height);
    void DropTargets();
    Target* ColorTarget(const State& s, uint32_t i, uint32_t height);
    Target* DepthTarget(const State& s, uint32_t height);
    uint32_t SpanTiles(const Target& t) const;
    void ClearTarget(Target& t, uint32_t flags, const float color[4], float z, uint8_t stencil, const D3D12_RECT* rects,
                     uint32_t count);
    void ClearSpan(const Target& cleared, uint32_t flags, const float color[4], float z, uint8_t stencil);

    // shaders and pipelines
    Variant* EnsureVariant(Shader* s, const ShaderOptions& opt);
    Variant* VariantFor(Shader* s, const ShaderOptions& opt);
    Variant* FindVariant(Shader* s, const ShaderOptions& opt);
    Variant* Compiled(Variant* v, bool wait);
    ID3D12PipelineState* EnsurePipeline(const PipelineKey& k, const Variant& vs, const Variant* ps);
    ID3D12PipelineState* EnsureDepthPass(const State& s, const ShaderOptions& ps_opt, const Variant& vs,
                                         PipelineKey& k);
    ID3D12PipelineState* EnsureCausticsPass(const State& s, const ShaderOptions& ps_opt, const Variant& vs,
                                            const PipelineKey& k);
    ID3D12PipelineState* FindPipeline(const PipelineKey& k, const Variant& vs, const Variant* ps);
    ComPtr<ID3D12PipelineState> MakePipeline(const PipelineKey& k, D3D12_SHADER_BYTECODE vs,
                                             D3D12_SHADER_BYTECODE ps) const;
    bool PipelineReady(const PipelineKey& k, const Variant& vs, const Variant* ps);
    void TakeBuilt();
    bool Async() const { return app::Get().async_shaders && !cap_; }
    // a draw may also be left out while its pipeline builds
    bool PipelinesLater() const { return Skips() && fcip::g_draws == fcip::Draws::Async; }
    // a draw may be left out while its shaders build
    bool Skips() const { return Async() && fcip::g_draws != fcip::Draws::Whole; }
    void LeftOut();
    void FillPipelineDesc(const PipelineKey& k, D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const;
    ID3D12PipelineState* EnsureResolvePipeline(DXGI_FORMAT rtv, bool ms, bool filter = false);
    uint32_t Samples(uint32_t want);
    uint32_t HostSamples(uint32_t title) const { return title > 1 ? msaa_.load() : title; }

    // textures
    Resolved* FindResolved(const xenos::TextureFetch& t, const TextureBinding& b, ShaderStage stage, uint32_t slot);
    void TexFlags(const State& s, const ShaderInfo& info, ShaderStage stage, uint8_t flags[32]);
    bool SunCascade(const State& s, const ShaderInfo& info, ShaderOptions& opt);
    bool OceanFlags(const State& s, const ShaderInfo& info, ShaderOptions& opt);
    bool FogFlags(const State& s, ShaderOptions& opt);
    bool CausticsFlags(const State& s, const ShaderInfo& info, ShaderOptions& opt);
    bool BlurFlags(const State& s, const ShaderInfo& info, ShaderOptions& opt);
    Resolved* SunMap(uint32_t base);
    void SunMapView(Resolved& r, D3D12_CPU_DESCRIPTOR_HANDLE at);
    void FillTextureView(const TextureBinding& b, const uint32_t fetch[6], D3D12_CPU_DESCRIPTOR_HANDLE at,
                         ShaderStage stage, uint32_t slot);
    Texture* EnsureTexture(const xenos::TextureFetch& t);
    Texture* FrameTexture(const uint32_t fetch[6], const xenos::TextureFetch& t);
    void HashAhead();
    uint64_t NextHash(Texture& tex);
    void CheckBytes(Texture& tex, const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels);
    void UploadTexture(Texture& tex, const xenos::TextureFetch& t);
    void UploadRows(ID3D12Resource* res, uint32_t sub, const std::vector<uint8_t>& rows, uint32_t pitch);
    void LatchPackKey(Texture& tex, const xenos::TextureFetch& t);
    void LatchPackImage(Texture& tex);
    void CreatePackTexture(Texture& r, const texturedumper::Image& img);
    void ReleasePackTextures();
    D3D12_SAMPLER_DESC SamplerDesc(const TextureBinding& b, const uint32_t fetch[6]) const;
    D3D12_GPU_DESCRIPTOR_HANDLE EnsureSamplers(const std::vector<D3D12_SAMPLER_DESC>& descs);
    D3D12_GPU_DESCRIPTOR_HANDLE LinearSamplers();
    uint32_t BindTextures(const State& s, const ShaderInfo& info, ShaderStage stage, uint32_t first, uint32_t slots,
                          D3D12_GPU_DESCRIPTOR_HANDLE& samplers);
    void NullViews(uint32_t first, uint32_t count);
    void BindViews(const State& s, const ShaderInfo& vs, const ShaderInfo& ps);

    // draws
    struct Bound {
        uint32_t w = 0;  // title pixels
        uint32_t h = 0;
        float scale = 1;
        Target* rt = nullptr;  // the first colour target
        Target* ds = nullptr;
        bool motion = false;  // the motion target bound at kMotionTarget
        bool albedo = false;  // the albedo target bound at fcip::kAlbedoTarget
    };
    bool BindTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b, bool motion = false,
                     bool albedo = false);
    bool BindDrawTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b, bool motion, bool albedo);
    void FinishKey(const State& s, D3D12_PRIMITIVE_TOPOLOGY topo, PipelineKey& k) const;
    void FillDrawConstants(const State& s, const Bound& b, DrawConstants& c) const;
    Rect GuestScissor(const State& s, uint32_t w, uint32_t h) const;
    D3D12_RECT HostRect(const Rect& r, float scale) const;
    bool UploadIndices(const DrawArgs& a, D3D12_PRIMITIVE_TOPOLOGY& topo, uint32_t& count, uint32_t& min,
                       uint32_t& max);
    bool UploadDirectIndices(const DrawArgs& a, uint32_t& min, uint32_t& max);
    D3D12_GPU_VIRTUAL_ADDRESS UploadStreams(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max);
    void BindConstants(const State& s, D3D12_GPU_VIRTUAL_ADDRESS fetch, DrawConstants& c, const Target* rt,
                       uint32_t src_blend);
    void BindFloats(uint32_t root, const uint8_t* be, const uint64_t (&read)[2]);
    void FillKeyStates(const State& s, PipelineKey& k) const;

    // present
    void ResizeSwap();
    void UpdateHdrDisplay();
    bool ResizeBackBuffers(uint32_t w, uint32_t h, DXGI_FORMAT fmt, DXGI_COLOR_SPACE_TYPE space);
    bool EnsureOutTargets();
    bool CreateOutTarget(int i, DXGI_FORMAT fmt);
    void DrawFront(const xenos::TextureFetch& t, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE target);
    void BlitToSwap(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, DXGI_FORMAT fmt, DXGI_FORMAT rtv,
                    D3D12_CPU_DESCRIPTOR_HANDLE target, UINT mapping, uint32_t w, uint32_t h);
    void RenderUi();
    void ShowFrame(const xenos::TextureFetch& t);
    void PresentHdr(const xenos::TextureFetch& t, D3D12_CPU_DESCRIPTOR_HANDLE bb);
    ID3D12Resource* Smaa(ID3D12Resource* src, DXGI_FORMAT fmt, uint32_t w, uint32_t h);
    struct SmaaLookup {
        DXGI_FORMAT fmt;
        uint32_t w;
        uint32_t h;
        uint32_t bpp;  // bytes per texel
        const uint8_t* data;
    };
    bool EnsureSmaaLookups();
    bool CreateLookupTexture(ComPtr<ID3D12Resource>& r, const SmaaLookup& l);
    ID3D12Resource* GammaLut();
    bool EnsureSmaaTargets(DXGI_FORMAT fmt, uint32_t w, uint32_t h);
    bool CreateSmaaTarget(int i, DXGI_FORMAT fmt, uint32_t w, uint32_t h);
    bool DrawSmaaPasses(ID3D12Resource* src, DXGI_FORMAT fmt, uint32_t w, uint32_t h, const char* hlsl);
    D3D12_CPU_DESCRIPTOR_HANDLE SmaaView(int i) { return Rtv(kSmaaRtv + i); }
    // one full screen pass of kAoHlsl, t0 the depth, t1 src, t2 RTAO's scene
    struct AoPass {
        const char* entry;
        DXGI_FORMAT out = kAoFormat;
        uint32_t samples = 1;  // of the target drawn to
        bool blend = false;    // OcclusionBlend
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        ID3D12Resource* src = nullptr;
        float step_x = 0;
        float step_y = 0;
        D3D12_GPU_VIRTUAL_ADDRESS scene = 0;
        DXGI_FORMAT src_format = kAoFormat;
        bool rgb = false;  // colour written alone, the alpha kept
        bool gi = false;   // kGiHlsl's, with its views from t3
        ID3D12Resource* colour = nullptr;  // the scene kGiHlsl reads, a copy
        DXGI_FORMAT colour_format = DXGI_FORMAT_UNKNOWN;
        bool fog = false;        // kFogHlsl's, the sun map at t2
        Resolved* sun = nullptr;  // the far sun map, or the fog's own
        ID3D12Resource* shade = nullptr;  // the fog's terrain shade
        bool clouds = false;      // kCloudHlsl's
        bool half = false;        // drawn to a target of half the depth's size
        bool caustics = false;    // kCausticsHlsl's, the sun map at t2
        bool lighten = false;     // CausticsBlend
    };
    void Occlusion(const State& s, const OcclusionArgs& a);
    void BeginRayScene(const State& s);
    void VolumetricFog(const State& s, const OcclusionArgs& a);
    bool EnsureFogTargets(uint32_t w, uint32_t h);
    ID3D12Resource* ShadeTexture();
    void VolumetricClouds(const State& s, const OcclusionArgs& a);
    bool EnsureCloudTarget(uint32_t w, uint32_t h);
    void Caustics(const State& s, const OcclusionArgs& a);
    bool EnsureCausticsTarget(uint32_t w, uint32_t h);

    // global illumination of the camera pass: its draws' albedo beside the colour, its world's triangles traced
    void BeginIllumination(const State& s);
    void Illumination(const State& s, const OcclusionArgs& a);
    bool EnsureIlluminationTargets(const Target& rt);
    uint32_t LightW() const { return (gi_.w + 1) / 2; }
    uint32_t LightH() const { return (gi_.h + 1) / 2; }
    bool AlbedoWanted(const State& s, const ShaderInfo& ps) const;
    void AlbedoFlags(const State& s, const ShaderInfo& ps, ShaderOptions& opt) const;
    bool SceneCaster(const PipelineKey& k, const Bound& b) const;
    bool FirstTextureAlbedo(const State& s) const;
    uint32_t MaterialColour(const State& s) const;
    uint32_t AmbientColour(const State& s) const;
    bool SunReceiver(const State& s) const;
    void DivideView(const OcclusionArgs& a);
    void TargetView(ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t samples, uint32_t slot);
    void CapIllumination(const State& s, const PipelineKey& k, const Bound& b, const CasterDraw& caster);

    // motion vectors of the camera pass's world, for FSR, TAA and frame generation
    void BeginMotion(const State& s);
    void EndMotion(const State& s);
    bool EnsureMotionTargets(uint32_t w, uint32_t h, uint32_t samples);
    bool MotionWanted(const State& s, const ShaderInfo& ps) const;
    void BindMotion(const State& s, const DrawArgs& a, const ShaderInfo& vs);
    void CompleteMotion(Target& depth, const DrawConstants& d);
    void CapMotionMatch(const uint64_t (&read)[2], const uint8_t* now_be, const uint8_t* last, bool placed);

    // FSR: the camera's pass at the scene scale, upscaled at its end into its target at the render scale
    bool Fsr() const { return fcip::Get().fsr && fsr::Upscaling(); }
    // frame generation's swap chain only while it is on: it costs a copy and two threads every present
    bool GenerationWanted() const { return fcip::Get().frame_generation && fsr::FrameGeneration(); }
    // TAA: the camera's pass jittered as for FSR, resolved at its end at the same scale
    bool Taa() const { return fcip::Get().taa; }
    bool EnsureHistory(uint32_t w, uint32_t h);
    void ResolveTemporal(Target& scene, Target& out);
    void RecreateSwapChain();
    void ConfigureGeneration(bool enabled, uint32_t render_w = 0, uint32_t render_h = 0);
    bool EnsureSceneInputs(Target& color, fsr::Frame& f);
    void PrepareGeneration(const fsr::Frame& f);
    void KeepHudless(const State& s);
    bool EnsureHudless();
    void DrawHudless(const xenos::TextureFetch& t);
    bool SceneScaled(uint32_t width) const { return upscale_.scene && width == guest_w_; }
    uint64_t MapKey(const Target& t) const;
    float SceneScale() const;
    float BaseScale() const;
    void BeginScene();
    void EndScene();
    bool EnsureUpscaled(uint32_t w, uint32_t h);
    void DrawUpscaled(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, DXGI_FORMAT fmt, uint32_t taps, Target& out);
    bool DrawSharpened(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, Target& scene, Target& out);
    D3D12_GPU_VIRTUAL_ADDRESS BuildRayScene(const OcclusionArgs& a);
    bool BuildStructure(ID3D12GraphicsCommandList4* cl4, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in,
                        ComPtr<ID3D12Resource>& dst);
    bool Grow(ComPtr<ID3D12Resource>& r, uint64_t bytes, D3D12_RESOURCE_STATES state);
    bool MakeBuffer(ComPtr<ID3D12Resource>& r, uint64_t bytes, D3D12_RESOURCE_STATES state);
    bool CreateDividePipeline();
    bool EnsureCasterBuffers();
    uint32_t CasterVertices(const State& s, const DrawArgs& a, const PipelineKey& k, D3D12_PRIMITIVE_TOPOLOGY topo,
                            uint32_t count, const Bound& b, bool alpha_test, CasterDraw& caster);
    void StreamOutCasters(CasterDraw caster, const DrawConstants& c);
    void DropCasters(const Target* t);
    void BuildRayShadow(const Target& src, const ResolveArgs& r);
    bool BuildCasterScene(const std::vector<CasterDraw>& draws, bool opaque, ComPtr<ID3D12Resource>& bottom_out,
                          ComPtr<ID3D12Resource>& top_out);
    void DivideCasters(const std::vector<CasterDraw>& draws, const ResolveArgs& r);
    void BeginDivide();
    void DivideRecords(uint32_t first, uint32_t count, const float scale_offset[4], uint32_t view, int32_t cull);
    void EndDivide();
    bool RayShadows(const State& s, const ShaderInfo& info, ShaderOptions& opt);
    void RayViews(uint32_t table, const D3D12_GPU_VIRTUAL_ADDRESS* rays);
    void CasterViews(uint32_t at);
    float RaySpread(uint32_t base, const fcip::SunMaps& sun) const;
    // buffers are back in COMMON once a list ran
    void BuffersDecayed() {
        caster_records_state_ = D3D12_RESOURCE_STATE_COMMON;
        caster_counters_state_ = D3D12_RESOURCE_STATE_COMMON;
        casters_state_ = D3D12_RESOURCE_STATE_COMMON;
    }
    bool EnsureOcclusionTargets(uint32_t w, uint32_t h);
    ID3D12PipelineState* EnsureOcclusionPipeline(const AoPass& p, bool ms_depth);
    bool OcclusionPass(const AoPass& p, Target& depth, float c[kAoConstants], const D3D12_RECT& rect);
    void CopyResolve(Target& src, Resolved& dst, const ResolveArgs& r);
    Resolved& EnsureResolved(uint64_t key, DXGI_FORMAT format, uint32_t w, uint32_t h, float scale);
    void MakeResolved(Resolved& dst, DXGI_FORMAT format, uint32_t w, uint32_t h, float scale);
    void ReleaseResolved(Resolved& r);
    void DropResolved(uint32_t base);
    void DropTarget(uint64_t map_key);
    bool ShadowWidth(uint32_t width) const;
    void KeepShadowTarget(const Target& t);
    void DropIdleShadowMaps();
    void KeepBlocks(Target& src, Resolved& dst, const ResolveArgs& r);
    Resolved* CpuSource(uint32_t base);
    bool MakeCpuTexels(Resolved& from);
    bool CopyCpuTexels(ComPtr<ID3D12Resource>& buffer, D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp);
    void RecordReadBack(ReadBack& rb, uint32_t base, uint64_t seq);
    void WriteResolved(const uint32_t fetch[6]);
    void CopyResolvedOnHost(const xenos::TextureFetch& src, const xenos::TextureFetch& dst);

    // passes
    // Pass with its own vertex shader entry; false when its pipeline cannot be made
    bool Pass(const char* hlsl, const char* vs_entry, const char* entry, DXGI_FORMAT rtv,
              D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w, uint32_t h, ID3D12Resource* const src[3],
              const DXGI_FORMAT fmt[3], const float p[8], float blend);
    ID3D12PipelineState* EnsurePassPipeline(const std::string& hlsl, const char* vs_entry, const char* entry,
                                            DXGI_FORMAT rtv, float blend);
    void ShaderView(ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t slot);
    void FullScreen(ID3D12PipelineState* pso, uint32_t views, const float p[8]);

    // F3 capture under XEX_CAPTURE_DIR, else captures beside the exe: the next frame's draws listed, each target
    // saved as the frame leaves it
    void StartCapture();
    void FinishCapture(const xenos::TextureFetch& front);
    void CapStep(Target* rt);
    void CapTextures(const State& s, const ShaderInfo& ps);
    void CapSave(ID3D12Resource* res, D3D12_RESOURCE_STATES& state, DXGI_FORMAT view, uint32_t samples, bool depth,
                 uint32_t w, uint32_t h, float mul, const std::string& name,
                 UINT mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
    void CapSave(Target& t, const std::string& name, float mul);
    void CapFinite(ID3D12Resource* res, D3D12_RESOURCE_STATES& state, const char* what);
    FILE* cap_ = nullptr;
    std::filesystem::path cap_dir_;
    uint32_t cap_i_ = 0;
    Target* cap_rt_ = nullptr;

    ComPtr<IDXGIFactory4> factory_;
    // HDR10 output: the window's display, the output asked and in use, the frame and panel targets it draws first
    HMONITOR hdr_mon_ = nullptr;
    bool hdr_display_ = false;
    bool hdr_want_ = false;
    bool hdr_out_ = false;
    float peak_nits_ = kDefaultPeakNits;
    float paper_nits_ = kDefaultPaperNits;
    ComPtr<ID3D12Resource> out_[kOutTargets];
    // SMAA: edges, blend weights and the blended frame, at the frame's size; its area and search lookups
    ComPtr<ID3D12Resource> smaa_[kSmaaTargets];
    ComPtr<ID3D12Resource> smaa_lut_[2];
    // the title's gamma ramp (red, green, blue) and its lookup, made at the next frame shown
    std::array<uint16_t, 3 * 256> ramp_{};
    bool ramp_dirty_ = false;
    ComPtr<ID3D12Resource> gamma_lut_;
    D3D12_RESOURCE_STATES smaa_state_[kSmaaTargets] = {};
    uint32_t smaa_w_ = 0;
    uint32_t smaa_h_ = 0;
    DXGI_FORMAT smaa_fmt_ = DXGI_FORMAT_UNKNOWN;
    // ambient occlusion: the raw pass and its first blur, each with view distance beside it
    ComPtr<ID3D12Resource> ao_[kAoTargets];
    D3D12_RESOURCE_STATES ao_state_[kAoTargets] = {};
    uint32_t ao_w_ = 0;
    uint32_t ao_h_ = 0;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> ao_pipelines_;
    // volumetric fog: its medium, then its march and blur at half size
    ComPtr<ID3D12Resource> fog_[kFogTargets];
    D3D12_RESOURCE_STATES fog_state_[kFogTargets] = {};
    uint32_t fog_w_ = 0;
    uint32_t fog_h_ = 0;
    // past the fog's pass until kClearFogEnd, its medium in fog_[0], read by draws into its target
    bool fog_near_ = false;
    uint64_t fog_rt_key_ = 0;
    ID3D12Resource* fog_view_ = nullptr;  // the medium the draw's pixel shader reads at fcip::kFogSlot
    // volumetric clouds' march at half size, grown to the largest pass so far
    ComPtr<ID3D12Resource> clouds_;
    D3D12_RESOURCE_STATES clouds_state_ = D3D12_RESOURCE_STATE_COMMON;
    uint32_t clouds_w_ = 0;
    uint32_t clouds_h_ = 0;
    // the caustics' light, past its pass read by the water's draws into its target at fcip::kCausticsSlot
    ComPtr<ID3D12Resource> caustics_;
    D3D12_RESOURCE_STATES caustics_state_ = D3D12_RESOURCE_STATE_COMMON;
    uint32_t caustics_w_ = 0;
    uint32_t caustics_h_ = 0;
    bool caustics_lit_ = false;    // drawn since the last kClearCaustics
    bool caustics_water_ = false;  // between kClearCausticsWater and kClearCausticsDry
    uint64_t caustics_rt_key_ = 0;
    ID3D12Resource* caustics_view_ = nullptr;  // the light the draw's pixel shader reads, null for none
    bool caustics_under_ = false;  // the draw is water showing no screen, lit under by kCausticsPass
    // the terrain shade as last published
    ComPtr<ID3D12Resource> shade_;
    D3D12_RESOURCE_STATES shade_state_ = D3D12_RESOURCE_STATE_COMMON;
    uint32_t shade_generation_ = 0;
    // motion vectors: as the scene's draws wrote them, then completed by reprojecting the depth where none did
    struct Motion {
        bool open = false;    // between kClearMotionBegin and the scene's end
        bool active = false;  // open
        bool still = false;   // over the ocean's layers, whose grid follows the camera: their water holds still
        uint64_t rt_key = 0;  // the scene's colour target
        ComPtr<ID3D12Resource> drawn;  // at the scene's samples
        ComPtr<ID3D12Resource> done;
        ComPtr<ID3D12Resource> depth;  // a multisampled scene's sample 0, for frame generation
        D3D12_RESOURCE_STATES drawn_state = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES done_state = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES depth_state = D3D12_RESOURCE_STATE_COMMON;
        uint32_t w = 0;
        uint32_t h = 0;
        uint32_t samples = 1;
        MotionCamera camera;
        float last_clip[16] = {};
        bool has_last = false;
        float reproject[16] = {};
        D3D12_GPU_VIRTUAL_ADDRESS consts[4] = {};  // b5 by MotionConstants::prev
        uint32_t draws = 0;
        uint32_t matched = 0;
    } motion_;
    MotionHistory motion_history_;
    // global illumination: the world's draws streamed into casters, the albedo its draws wrote, the traced light
    struct Gi {
        bool capture = false;  // the camera pass's world streams out, from kClearIlluminationScene to its world's end
        uint32_t mode = 0;     // the albedo draws take, kAlbedo*, 0 outside the camera's pass
        uint64_t rt_key = 0;   // the scene's colour target
        uint64_t ds_key = 0;   // and depth target, which depth only draws write alone
        float ambient[3] = {};  // the game's, as the world's end brought it
        std::vector<CasterDraw> draws;
        size_t divided = 0;  // draws in view space
        ComPtr<ID3D12Resource> bottom;
        ComPtr<ID3D12Resource> top;
        ComPtr<ID3D12Resource> albedo;
        D3D12_RESOURCE_STATES albedo_state = D3D12_RESOURCE_STATE_COMMON;
        ComPtr<ID3D12Resource> light[kGiTargets];  // traced, then blurred across
        D3D12_RESOURCE_STATES light_state[kGiTargets] = {};
        uint32_t w = 0;
        uint32_t h = 0;
        uint32_t samples = 0;
    } gi_;
    // FSR: the scene's targets and camera as EndMotion left them, the upscaled frame
    struct Upscale {
        bool scene = false;   // between kClearSceneBegin and kClearSceneEnd
        bool motion = false;  // EndMotion completed this scene's motion
        bool reset = true;    // nothing to carry over from the last upscale
        uint64_t color = 0;   // targets_ keys
        uint64_t depth = 0;
        MotionCamera camera;
        uint32_t jitters = 0;
        uint64_t configured = ~0ull;  // the frame frame generation was last set up for
        ComPtr<ID3D12Resource> out;
        D3D12_RESOURCE_STATES out_state = D3D12_RESOURCE_STATE_COMMON;
        uint32_t w = 0;
        uint32_t h = 0;
    } upscale_;
    struct Temporal {
        ComPtr<ID3D12Resource> history[2];
        D3D12_RESOURCE_STATES state[2] = {};
        uint32_t now = 0;   // the history last written
        uint64_t last = 0;  // the present the history was last written for
        uint32_t w = 0;
        uint32_t h = 0;
    } taa_;
    // frame generation tells the HUD apart by the frame without it, in the back buffer's form
    struct Hudless {
        ComPtr<ID3D12Resource> frame;  // the target as the post effects left it, before the HUD
        D3D12_RESOURCE_STATES frame_state = D3D12_RESOURCE_STATE_COMMON;
        DXGI_FORMAT frame_format = DXGI_FORMAT_UNKNOWN;
        uint64_t kept = ~0ull;  // the frame it was kept for
        // two: the swap chain may still generate from the last one while this frame draws the next
        ComPtr<ID3D12Resource> out[2];
        D3D12_RESOURCE_STATES out_state[2] = {};
        uint32_t w = 0;
        uint32_t h = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint64_t used = ~0ull;  // the frame frame generation was handed it for
    } hudless_;
    float scene_scale_ = 1;
    float jitter_[2] = {};  // host pixels the scene's draws are offset by
    uint32_t frame_rect_[4] = {};  // x, y, width and height of the frame in the back buffer
    // RTAO: inline ray tracing, null without; the camera pass's casters and their scene
    ComPtr<ID3D12Device5> dev5_;
    bool ray_capture_ = false;  // between OcclusionScene and Occlusion
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> ray_geometry_;
    ComPtr<ID3D12Resource> ray_bottom_;
    ComPtr<ID3D12Resource> ray_top_;
    ComPtr<ID3D12Resource> ray_scratch_;
    // ray traced shadows: this frame's shadow map draws not yet resolved, and the scene each map's resolve built
    struct RayShadow {
        ComPtr<ID3D12Resource> bottom;
        ComPtr<ID3D12Resource> top;
        uint64_t frame = 0;
    };
    std::unordered_map<uint32_t, RayShadow> ray_shadows_;  // by map address
    bool fog_map_ = false;  // between kClearFogMap and kClearFogMapEnd
    bool blur_ = false;     // between kClearBlur and kClearBlurEnd
    float blur_scale_ = 1;  // the blurred resolve's host texels per title texel
    std::vector<CasterDraw> caster_draws_;
    std::vector<CasterDraw> caster_build_;
    uint64_t casters_used_ = 0;   // records this frame
    uint32_t caster_slots_ = 0;   // draws this frame, a stream output counter each
    uint32_t casters_built_ = 0;  // casters this frame's scenes hold
    ComPtr<ID3D12Resource> caster_records_;
    ComPtr<ID3D12Resource> caster_counters_;
    ComPtr<ID3D12Resource> casters_;
    D3D12_RESOURCE_STATES caster_records_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES caster_counters_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES casters_state_ = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12RootSignature> divide_root_;
    ComPtr<ID3D12PipelineState> divide_pso_;
    D3D12_GPU_VIRTUAL_ADDRESS ray_scenes_[fcip::kRayScenes] = {};  // the scenes the draw's pixel shader traces
    float ray_spread_[fcip::kRayScenes] = {};  // their lights' spread, as kRayShadowPrelude's RayShare takes it
    D3D12_RESOURCE_STATES out_state_[kOutTargets] = {};
    uint32_t out_w_ = 0, out_h_ = 0;
    ComPtr<ID3D12Device> dev_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain4> swap_;
    bool generation_wanted_ = false;  // GenerationWanted when swap_ was made
    bool generation_swap_ = false;    // swap_ is frame generation's
    ComPtr<ID3D12Resource> bb_[kFrames];
    ComPtr<ID3D12DescriptorHeap> view_heap_, sampler_heap_, rtv_heap_, dsv_heap_, ui_heap_;
    uint32_t view_inc_ = 0, sampler_inc_ = 0, rtv_inc_ = 0, dsv_inc_ = 0;
    ComPtr<ID3D12DescriptorHeap> copy_heap_;  // copied into tables: kPsTextures null views, then each frame's raw ring
    ComPtr<ID3D12DescriptorHeap> texture_view_heap_;
    std::unordered_map<ViewKey, uint32_t, ViewKeyHash> texture_views_;  // to their slot in texture_view_heap_
    std::vector<uint32_t> free_rtv_, free_dsv_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12GraphicsCommandList> cl_;
    ComPtr<ID3D12Fence> fence_;
    std::shared_ptr<latency::FrameFence> latency_fence_;
    HANDLE event_ = nullptr;
    bool started_ = false;  // Init went through
    bool present_failed_ = false;  // logged once
    std::atomic<bool> lost_{false};
    uint64_t fence_value_ = 0;
    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    uint64_t presents_ = 0;
    bool tearing_ = false;
    uint32_t swap_w_ = 0, swap_h_ = 0;
    uint32_t guest_w_ = 0, guest_h_ = 0;
    float scale_ = 1;
    std::atomic<uint32_t> msaa_{1};  // host samples of the title's multisampled targets, MakeListed's too
    uint32_t msaa_set_ = 0;  // app::Settings::msaa they came from
    Extension* ext_ = nullptr;

    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint64_t, Texture> textures_;
    std::unordered_map<uint64_t, Texture> pack_textures_;  // by pack key, shared by the textures drawing them
    std::unordered_map<std::array<uint32_t, 6>, Texture*, FetchHash> frame_textures_;  // by fetch constant, this frame
    std::vector<Texture*> hash_ahead_;
    std::function<void(size_t)> hash_job_ = [this](size_t i) { TakeHash(*hash_ahead_[i]); };
    WorkPool pool_;  // after what its jobs use, so it stops first
    std::unordered_map<uint64_t, Resolved> resolved_;  // by ResolvedKey
    std::unordered_map<uint32_t, uint64_t> latest_;     // the ResolvedKey of the last resolve to each address
    std::unordered_map<uint32_t, Resolved> blocks_;     // by address: a resolve with the whole blocks it writes past
    Resolved* sun_[fcip::kSunMaps] = {};                // the sharper sun maps the draw's pixel shader reads
    SunPick sun_pick_;
    fcip::OceanLook ocean_;  // the original Xbox ocean's look while OceanFlags flags a draw
    ShadowMaps shadow_maps_;
    std::unordered_map<uint64_t, std::array<float, 4>> pending_clears_;  // colour clears of targets not made yet
    Resolved cpu_texels_;                               // a resolve at title size, for the CPU
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> pass_pipelines_;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> pipelines_;
    PipelineKey last_key_;  // the last draw's, found again without a hash
    ID3D12PipelineState* last_pso_ = nullptr;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> resolve_pipelines_;
    std::unordered_map<uint64_t, uint32_t> sampler_sets_;
    uint32_t samplers_used_ = 0;
    std::ofstream pipeline_cache_;  // each pipeline appended as it is made
    std::unordered_set<uint64_t> cached_keys_;  // made from the cache at Init, read by the archive threads
    std::mutex listed_lock_;
    std::unordered_set<uint64_t> listed_;  // recorded pipelines made this run, at the current MSAA
    std::mutex pipeline_cache_lock_;
    // heavy pipelines made on the build threads while their draws go without what they add
    struct BuiltPipeline {
        PipelineKey key;
        D3D12_SHADER_BYTECODE vs{};
        D3D12_SHADER_BYTECODE ps{};
        ComPtr<ID3D12PipelineState> pso;
    };
    std::unordered_set<uint64_t> building_;
    std::vector<BuiltPipeline> built_;
    std::mutex built_lock_;
    std::atomic<bool> built_ready_{false};

    // the last constant blocks bound, skipped when unchanged; no address means upload again
    uint8_t const_last_[kRootCount][kConstBytes] = {};
    D3D12_GPU_VIRTUAL_ADDRESS const_gpu_[kRootCount] = {};
    uint64_t const_held_[kRootCount][2] = {};  // the float constant blocks const_gpu_ holds, as ShaderInfo::constants

    // what the last draw set on the command list, set again only where a draw differs; Unbind forgets it
    struct Binds {
        bool valid = false;
        TargetViews targets;
        D3D12_VIEWPORT viewport{};
        D3D12_RECT scissor{};
        float blend[4] = {};
        uint32_t stencil_ref = 0;
        ID3D12PipelineState* pso = nullptr;
        D3D12_PRIMITIVE_TOPOLOGY topology{};
        UINT64 roots[kRootCount] = {};  // constant buffers, view and sampler tables
        // the textures a stage's last draw bound, vertex then pixel
        struct Stage {
            const ShaderInfo* info = nullptr;  // null: none kept
            uint32_t aniso = 0;
            uint32_t fetch[kPsTextures][6] = {};
            uint32_t table = 0;
            D3D12_GPU_DESCRIPTOR_HANDLE samplers{};
            const Resolved* sun[fcip::kSunMaps] = {};
            D3D12_GPU_VIRTUAL_ADDRESS rays[fcip::kRayScenes] = {};
            ID3D12Resource* fog = nullptr;
            ID3D12Resource* caustics = nullptr;
        } stages[2];
    } binds_;
    // true where now differs from what the last draw set, which keeps it
    template <class T>
    bool Latch(T& last, const T& now) {
        bool same = binds_.valid && std::memcmp(&last, &now, sizeof(T)) == 0;
        std::memcpy(&last, &now, sizeof(T));
        return !same;
    }

    // per draw scratch, kept to save allocations
    std::vector<uint32_t> index_src_;
    std::vector<uint32_t> index_out_;
    std::vector<VertexFetchConstant> stream_consts_;
    std::vector<std::pair<std::pair<const uint8_t*, uint32_t>, uint32_t>> stream_copies_;
    std::vector<D3D12_SAMPLER_DESC> sampler_descs_;
    std::vector<KeptVertices> kept_vertices_ = std::vector<KeptVertices>(kKeptUploads);
    std::vector<KeptIndices> kept_indices_ = std::vector<KeptIndices>(kKeptUploads);
    uint64_t upload_epoch_ = 1;
    ID3D12Resource* vertex_chunk_ = nullptr;  // the ring chunk the bound vertex view covers
    uint64_t draw_fences_ = 0;  // DrawArgs::fences of the last draw

    ComPtr<ID3D12QueryHeap> query_heap_;
    ComPtr<ID3D12Resource> query_read_;
    Query queries_[kQueryCount];
    uint32_t open_queries_ = 0;

    std::chrono::steady_clock::time_point fps_start_ = std::chrono::steady_clock::now();
    uint32_t fps_frames_ = 0;
    double fps_ = 0;

};

// the renderer archive threads make listed pipelines with, held shared while one does
std::shared_mutex g_d3d12_lock;
D3D12Backend* g_d3d12 = nullptr;

// ray tracing and the listed pipelines go with the renderer
D3D12Backend::~D3D12Backend() {
    g_ray_tracing = false;
    g_helper_lanes = false;
    {
        // a pipeline being made or stored is finished first
        std::unique_lock lock(g_d3d12_lock);
        if (g_d3d12 == this) g_d3d12 = nullptr;
    }
    if (!dev_) return;
    if (started_) {
        Submit(true);
        ImGui_ImplDX12_Shutdown();
    }
    DropReadBacks();
    for (auto& b : bb_) b.Reset();
    if (generation_swap_) fsr::DestroySwapChain(swap_.Get());
    swap_.Reset();
    fsr::Shutdown();
    if (event_) CloseHandle(event_);
}

bool D3D12Backend::Init(uint32_t width, uint32_t height) {
    guest_w_ = width;
    guest_h_ = height;
    if (!CreateDevice() || !CreateSwapChain()) return false;
    CreateHeaps();
    if (!CreateRootSignature()) return false;
    if (dev5_) CreateDividePipeline();
    CreateFrames();
    LoadPipelineCache();
    ImGui_ImplDX12_Init(dev_.Get(), kFrames, kSwapFormat, ui_heap_.Get(),
                        ui_heap_->GetCPUDescriptorHandleForHeapStart(), ui_heap_->GetGPUDescriptorHandleForHeapStart());
    scale_ = BaseScale();
    scene_scale_ = SceneScale();
    msaa_set_ = app::Get().msaa;
    msaa_ = Samples(msaa_set_);
    ext_ = g_extension.get();
    if (ext_) {
        ext_->Settings();
        ext_->Reset(*this);
    }
    Begin();
    LOGR("D3D12: %ux%u title, %ux%u window, render scale %.3f", width, height, swap_w_, swap_h_, scale_);
    started_ = true;
    {
        // listed pipelines from here, with the cache's keys and the MSAA set above
        std::unique_lock lock(g_d3d12_lock);
        g_d3d12 = this;
    }
    d3d::ShaderArchiveFor(ShaderTarget::Dxil);
    return true;
}

bool D3D12Backend::CreateDevice() {
    if (diag::kDebug && GetEnvironmentVariableW(L"XEX_D3D12_DEBUG", nullptr, 0)) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
    }
    fsr::Load();
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_)))) return false;
    // the dedicated GPU first on hybrid laptops
    ComPtr<IDXGIFactory6> f6;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(factory_.As(&f6))) {
        f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    }
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_))) &&
        FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_)))) {
        LOGE("D3D12: no device");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad{};
    if (adapter) adapter->GetDesc1(&ad);
    LOGR("D3D12 adapter: %ls", adapter ? ad.Description : L"default");
    fsr::SetDevice(dev_.Get());
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_));
    ComPtr<IDXGIFactory5> f5;
    BOOL tear = FALSE;
    if (SUCCEEDED(factory_.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear));
    tearing_ = tear;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
    dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
    if (o5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1) dev_.As(&dev5_);
    g_ray_tracing = dev5_ != nullptr;
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
    g_helper_lanes = SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
                     sm.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
    LOGR("D3D12: RTAO %s", dev5_ ? "available" : "unavailable, GTAO in its place");
    return true;
}

bool D3D12Backend::CreateSwapChain() {
    HWND hwnd = static_cast<HWND>(app::Window());
    RECT rc;
    GetClientRect(hwnd, &rc);
    swap_w_ = std::max<LONG>(rc.right - rc.left, 1);
    swap_h_ = std::max<LONG>(rc.bottom - rc.top, 1);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = swap_w_;
    sd.Height = swap_h_;
    sd.Format = kSwapFormat;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    IDXGISwapChain4* generated = nullptr;
    generation_wanted_ = GenerationWanted();
    generation_swap_ = generation_wanted_ && fsr::CreateSwapChain(factory_.Get(), queue_.Get(), hwnd, sd, &generated);
    ComPtr<IDXGISwapChain1> sc1;
    if (generation_swap_) {
        swap_.Attach(generated);
    } else if (SUCCEEDED(factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1))) {
        sc1.As(&swap_);
    } else {
        LOGE("D3D12: no swap chain");
        return false;
    }
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    for (int i = 0; i < kFrames; i++) swap_->GetBuffer(i, IID_PPV_ARGS(&bb_[i]));
    return true;
}

void D3D12Backend::CreateHeaps() {
    auto make = [&](D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible, ComPtr<ID3D12DescriptorHeap>& out) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = t;
        hd.NumDescriptors = n;
        hd.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out));
        return dev_->GetDescriptorHandleIncrementSize(t);
    };
    view_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewsPerFrame * kFrames, true, view_heap_);
    sampler_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerCount, true, sampler_heap_);
    rtv_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvSlots, false, rtv_heap_);
    dsv_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvCount, false, dsv_heap_);
    make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true, ui_heap_);
    make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kPsTextures + kFrames, false, copy_heap_);
    make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTextureViews, false, texture_view_heap_);
    D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
    nv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nv.Texture2D.MipLevels = 1;
    for (uint32_t i = 0; i < kPsTextures; i++) dev_->CreateShaderResourceView(nullptr, &nv, CopyView(i));
    for (uint32_t i = kRtvCount; i-- > 0;) free_rtv_.push_back(i);
    for (uint32_t i = kDsvCount; i-- > 0;) free_dsv_.push_back(i);
    for (int i = 0; i < kFrames; i++) dev_->CreateRenderTargetView(bb_[i].Get(), nullptr, Rtv(kRtvCount + i));
    D3D12_RENDER_TARGET_VIEW_DESC null{};
    null.Format = kNullRtvFormat;
    null.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev_->CreateRenderTargetView(nullptr, &null, Rtv(kNullRtv));
}

// b0 to b3 as root constant buffers, then a texture table and a sampler table per stage
bool D3D12Backend::CreateRootSignature() {
    D3D12_DESCRIPTOR_RANGE vs_views[2] = {};
    vs_views[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    vs_views[0].NumDescriptors = 1;
    vs_views[0].RegisterSpace = 1;
    vs_views[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    vs_views[1].NumDescriptors = kVsTextures;
    vs_views[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_DESCRIPTOR_RANGE ps_views{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kPsTextures, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE vs_samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kVsTextures, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE ps_samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kPsTextures, 0, 0, 0};

    D3D12_ROOT_PARAMETER p[kRootCount] = {};
    auto cbv = [&](uint32_t i, uint32_t reg, D3D12_SHADER_VISIBILITY vis) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[i].Descriptor.ShaderRegister = reg;
        p[i].ShaderVisibility = vis;
    };
    auto table = [&](uint32_t i, const D3D12_DESCRIPTOR_RANGE* r, uint32_t n, D3D12_SHADER_VISIBILITY vis) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[i].DescriptorTable.NumDescriptorRanges = n;
        p[i].DescriptorTable.pDescriptorRanges = r;
        p[i].ShaderVisibility = vis;
    };
    cbv(kRootVsConsts, 0, D3D12_SHADER_VISIBILITY_VERTEX);
    cbv(kRootPsConsts, 0, D3D12_SHADER_VISIBILITY_PIXEL);
    cbv(kRootFlow, 1, D3D12_SHADER_VISIBILITY_ALL);
    cbv(kRootDraw, 2, D3D12_SHADER_VISIBILITY_ALL);
    cbv(kRootFetch, 3, D3D12_SHADER_VISIBILITY_VERTEX);
    cbv(kRootPrevConsts, 4, D3D12_SHADER_VISIBILITY_VERTEX);
    cbv(kRootMotion, 5, D3D12_SHADER_VISIBILITY_VERTEX);
    table(kRootVsViews, vs_views, 2, D3D12_SHADER_VISIBILITY_VERTEX);
    table(kRootPsViews, &ps_views, 1, D3D12_SHADER_VISIBILITY_PIXEL);
    table(kRootVsSamplers, &vs_samplers, 1, D3D12_SHADER_VISIBILITY_VERTEX);
    table(kRootPsSamplers, &ps_samplers, 1, D3D12_SHADER_VISIBILITY_PIXEL);
    D3D12_DESCRIPTOR_RANGE heap{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 3, 0};
    table(kRootHeap, &heap, 1, D3D12_SHADER_VISIBILITY_PIXEL);
    D3D12_STATIC_SAMPLER_DESC alpha{};
    alpha.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    alpha.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    alpha.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    alpha.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    alpha.MaxLOD = D3D12_FLOAT32_MAX;
    alpha.RegisterSpace = 3;
    alpha.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = dev5_ ? kRootCount : kRootHeap;
    rsd.pParameters = p;
    rsd.NumStaticSamplers = dev5_ ? 1 : 0;
    rsd.pStaticSamplers = &alpha;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;  // RTAO's world draws
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        LOGE("D3D12: root signature: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    return SUCCEEDED(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               IID_PPV_ARGS(&root_)));
}

void D3D12Backend::CreateFrames() {
    for (int i = 0; i < kFrames; i++) {
        Frame& f = frames_[i];
        dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc));
        f.ring.list.push_back(MakeChunk(dev_.Get(), kUploadSize));
        D3D12_SHADER_RESOURCE_VIEW_DESC raw = RawView(f.ring.list[0]);
        dev_->CreateShaderResourceView(f.ring.list[0].res.Get(), &raw, CopyView(kPsTextures + i));
    }
    dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    latency_fence_ = std::make_shared<FenceWaiter>(fence_);
    g_cpu.fence = fence_.Get();
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cl_));

    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kQueryCount, 0};
    dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&query_heap_));
    D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = BufferDesc(kQueryCount * sizeof(uint64_t));
    dev_->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&query_read_));
}

std::filesystem::path PipelineCachePath() { return app::ExeDir() / "cache" / "pipelines.bin"; }

std::vector<char> ReadWhole(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    std::vector<char> bytes(size_t(f.tellg()));
    f.seekg(0);
    f.read(bytes.data(), std::streamsize(bytes.size()));
    return bytes;
}

// the whole records; at is left past the last
std::vector<CachedPipeline> ParsePipelines(const std::vector<char>& file, size_t& at) {
    std::vector<CachedPipeline> cached;
    while (file.size() - at >= sizeof(PipelineRecord)) {
        PipelineRecord r;
        std::memcpy(&r, &file[at], sizeof(r));
        size_t size = sizeof(r) + size_t(r.vs_size) + r.ps_size + r.blob_size;
        if (file.size() - at < size) break;
        const char* p = &file[at + sizeof(r)];
        CachedPipeline c{r.key};
        c.vs = {p, r.vs_size};
        if (r.ps_size) c.ps = {p + r.vs_size, r.ps_size};
        c.blob = {p + r.vs_size + r.ps_size, r.blob_size};
        cached.push_back(c);
        at += size;
    }
    return cached;
}

// every pipeline earlier runs made is made again before the first frame, so none is made mid game; a driver change
// makes them from the DXIL and writes the file again
void D3D12Backend::LoadPipelineCache() {
    auto start = std::chrono::steady_clock::now();
    std::filesystem::path path = PipelineCachePath();
    std::vector<char> file = ReadWhole(path);
    const uint32_t header[2] = {kPipelineCacheMagic, sizeof(PipelineRecord)};
    size_t at = sizeof(header);
    bool known = file.size() >= at && std::memcmp(file.data(), header, at) == 0;
    std::vector<CachedPipeline> cached;
    if (known) cached = ParsePipelines(file, at);

    std::vector<ComPtr<ID3D12PipelineState>> made(cached.size());
    std::atomic<bool> stale = false;
    std::function<void(size_t)> make = [&](size_t i) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        FillPipelineDesc(cached[i].key, d);
        d.VS = cached[i].vs;
        d.PS = cached[i].ps;
        d.CachedPSO = cached[i].blob;
        if (SUCCEEDED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&made[i])))) return;
        stale = true;
        d.CachedPSO = {};
        dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&made[i]));
    };
    pool_.Run(cached.size(), make);

    // a cut off record or a stale blob: written again from what was made
    bool rewrite = !known || at != file.size() || stale;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    pipeline_cache_.open(path, std::ios::binary | (rewrite ? std::ios::trunc : std::ios::app));
    if (rewrite) pipeline_cache_.write(reinterpret_cast<const char*>(header), sizeof(header));
    size_t count = 0;
    for (size_t i = 0; i < cached.size(); i++) {
        if (!made[i]) continue;
        uint64_t key = Hash64(&cached[i].key, sizeof(PipelineKey));
        pipelines_[key] = made[i];
        cached_keys_.insert(key);
        if (rewrite) StorePipeline(cached[i].key, cached[i].vs, cached[i].ps, made[i].Get());
        count++;
    }
    auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    LOGR("D3D12: %zu pipelines made from the cache in %lld ms%s", count, static_cast<long long>(took.count()),
         stale ? ", driver changed" : "");
}

// flushed per pipeline, so an exit or a crash keeps every one before it
void D3D12Backend::StorePipeline(const PipelineKey& k, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                                 ID3D12PipelineState* pso) {
    ComPtr<ID3DBlob> blob;
    if (!pipeline_cache_.is_open() || FAILED(pso->GetCachedBlob(&blob))) return;
    std::lock_guard lock(pipeline_cache_lock_);
    PipelineRecord r{k, uint32_t(vs.BytecodeLength), uint32_t(ps.BytecodeLength), uint32_t(blob->GetBufferSize())};
    pipeline_cache_.write(reinterpret_cast<const char*>(&r), sizeof(r));
    pipeline_cache_.write(static_cast<const char*>(vs.pShaderBytecode), std::streamsize(vs.BytecodeLength));
    pipeline_cache_.write(static_cast<const char*>(ps.pShaderBytecode), std::streamsize(ps.BytecodeLength));
    pipeline_cache_.write(static_cast<const char*>(blob->GetBufferPointer()), std::streamsize(blob->GetBufferSize()));
    pipeline_cache_.flush();
}

void D3D12Backend::Begin() {
    ID3D12DescriptorHeap* heaps[] = {view_heap_.Get(), sampler_heap_.Get()};
    cl_->SetDescriptorHeaps(2, heaps);
    cl_->SetGraphicsRootSignature(root_.Get());
    Unbind();
}

void D3D12Backend::Submit(bool wait) {
    cl_->Close();
    ID3D12CommandList* lists[] = {cl_.Get()};
    latency::Executed();
    queue_->ExecuteCommandLists(1, lists);
    BuffersDecayed();
    queue_->Signal(fence_.Get(), ++fence_value_);
    Frame& f = CurrentFrame();
    f.fence = fence_value_;
    if (!wait) return;
    WaitFence(fence_value_);
    f.alloc->Reset();
    f.garbage.clear();
    Recycle(f.ring);
    Recycle(f.texels);
    upload_epoch_++;
    f.views = 0;
    cl_->Reset(f.alloc.Get(), nullptr);
    Begin();
}

// what is recorded so far goes to the GPU, recording goes on in the same frame
void D3D12Backend::Kick() {
    cl_->Close();
    ID3D12CommandList* lists[] = {cl_.Get()};
    latency::Executed();
    queue_->ExecuteCommandLists(1, lists);
    BuffersDecayed();
    queue_->Signal(fence_.Get(), ++fence_value_);
    CurrentFrame().fence = fence_value_;
    cl_->Reset(CurrentFrame().alloc.Get(), nullptr);
    Begin();
}

void D3D12Backend::WaitFence(uint64_t value) {
    if (fence_->GetCompletedValue() >= value) return;
    fence_->SetEventOnCompletion(value, event_);
    WaitForSingleObject(event_, INFINITE);
}

// where size bytes fit in the ring; a new chunk gets new vertex views and kept uploads
uint64_t D3D12Backend::RingRoom(uint64_t size, uint64_t align) {
    UploadChunks& ring = CurrentFrame().ring;
    size_t at = ring.at;
    uint64_t o = Room(dev_.Get(), ring, size, align, kUploadSize);
    if (ring.at == at) return o;
    upload_epoch_++;
    Unbind();
    return o;
}

Alloc D3D12Backend::Upload(uint64_t size, uint64_t align) {
    uint64_t o = RingRoom(size, align);
    return Take(CurrentFrame().ring, o, size);
}

Alloc D3D12Backend::UploadTexels(uint64_t size) {
    constexpr uint64_t kAlign = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    UploadChunks& texels = CurrentFrame().texels;
    uint64_t o = Room(dev_.Get(), texels, size, kAlign, kTexelChunk);
    return Take(texels, o, size);
}

D3D12_GPU_VIRTUAL_ADDRESS D3D12Backend::UploadConstants(const void* data, uint32_t size) {
    Alloc a = Upload(size, kCbAlign);
    std::memcpy(a.cpu, data, size);
    return a.gpu;
}

uint32_t D3D12Backend::AllocViews(uint32_t n) {
    Frame& f = CurrentFrame();
    if (f.views + n > kViewsPerFrame) {
        static bool logged = false;
        if (!std::exchange(logged, true)) LOGR("D3D12: descriptor ring full within a frame, waiting for the GPU");
        Submit(true);
    }
    uint32_t i = uint32_t(frame_ % kFrames) * kViewsPerFrame + CurrentFrame().views;
    CurrentFrame().views += n;
    return i;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::ViewCpu(uint32_t i) const {
    return {view_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * view_inc_};
}
D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::ViewGuest(uint32_t i) const {
    return {view_heap_->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * view_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::Rtv(uint32_t i) const {
    return {rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * rtv_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::CopyView(uint32_t i) const {
    return {copy_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * view_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::TextureView(uint32_t i) const {
    return {texture_view_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * view_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::Dsv(uint32_t i) const {
    return {dsv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * dsv_inc_};
}

void D3D12Backend::Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) {
    if (cur == want) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter = want;
    cl_->ResourceBarrier(1, &b);
    cur = want;
}

// Targets

// the title never says how tall a target is: the scissor it draws with is its height
uint32_t D3D12Backend::TargetHeight(const State& s) const {
    uint32_t br = s.Reg(kPaScWindowScissorBr);
    return std::max<uint32_t>({Bits(br, 16, 15), s.tiled_height, 1});
}

uint64_t TargetMapKey(const Surface& sf, bool depth, uint32_t width, uint64_t key) {
    uint64_t k = uint64_t(sf.base) | uint64_t(sf.format) << 12 | uint64_t(depth) << 16 | uint64_t(sf.samples) << 17 |
                 uint64_t(width) << 24;
    return k ^ key * 0x9E3779B97F4A7C15ull;
}

// a colour target's view format when the extension left the console's
DXGI_FORMAT ReadFormat(const Target& t) {
    return t.fmt == ColorFormat(t.surface.format) ? ColorReadFormat(t.surface.format) : t.fmt;
}

// the targets_ key of a surface, false when the extension keeps it off the host
bool D3D12Backend::TargetKeyOf(const Surface& sf, bool depth, uint32_t width, uint64_t& map_key) const {
    uint64_t key = 0;
    if (ext_ && !ext_->TargetKey(sf, depth, key)) return false;
    map_key = TargetMapKey(sf, depth, width, key) | (SceneScaled(width) ? kSceneTarget : 0);
    return true;
}

Target* D3D12Backend::EnsureTarget(const Surface& sf, bool depth, uint32_t width, uint32_t height) {
    if (width == 0) return nullptr;
    uint64_t key = 0;
    if (ext_ && !ext_->TargetKey(sf, depth, key)) return nullptr;
    bool scene = SceneScaled(width);
    uint64_t map_key = TargetMapKey(sf, depth, width, key) | (scene ? kSceneTarget : 0);
    Target& t = targets_[map_key];
    if (t.res && t.height >= height) return &t;
    Target old = std::move(t);
    t = {};
    t.depth = depth;
    t.surface = sf;
    t.samples = HostSamples(sf.samples);
    t.key = key;
    t.width = width;
    t.height = std::max(height, old.height);
    // the render scale, less where the target would pass the host's largest texture edge
    float edge = float(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION);
    t.scale = std::min(scene ? scene_scale_ : scale_, edge / float(std::max(t.width, t.height)));
    t.fmt = depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : ColorFormat(sf.format);
    if (ext_) ext_->MakeTarget(sf, depth, t.width, t.height, t.scale, t.fmt);
    t.w = uint32_t(std::ceil(t.width * t.scale));
    t.h = uint32_t(std::ceil(t.height * t.scale));
    DXGI_FORMAT resource = t.fmt == ColorFormat(sf.format) ? ColorResourceFormat(sf.format) : t.fmt;
    D3D12_RESOURCE_DESC d = TextureDesc(depth ? DXGI_FORMAT_R32G8X24_TYPELESS : resource, t.w, t.h);
    d.SampleDesc.Count = t.samples;
    d.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = t.fmt;
    t.state = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.state, &cv, IID_PPV_ARGS(&t.res)))) {
        LOGE("D3D12: target %ux%u format %u failed", t.w, t.h, sf.format);
        if (old.res) (depth ? free_dsv_ : free_rtv_).push_back(old.view);
        targets_.erase(map_key);
        return nullptr;
    }
    std::vector<uint32_t>& pool = depth ? free_dsv_ : free_rtv_;
    if (old.res) {
        t.view = old.view;
        t.tag = old.tag;
        Release(old.res);
        Release(old.fb);
    } else if (!pool.empty()) {
        t.view = pool.back();
        pool.pop_back();
    }
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dv.ViewDimension = t.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
        dev_->CreateDepthStencilView(t.res.Get(), &dv, Dsv(t.view));
        cl_->ClearDepthStencilView(Dsv(t.view), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0, 0, 0, nullptr);
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = t.fmt;
        rv.ViewDimension = t.samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
        dev_->CreateRenderTargetView(t.res.Get(), &rv, Rtv(t.view));
        std::array<float, 4> colour = {};
        if (auto pending = pending_clears_.find(map_key); pending != pending_clears_.end()) {
            colour = pending->second;
            pending_clears_.erase(pending);
        }
        cl_->ClearRenderTargetView(Rtv(t.view), colour.data(), 0, nullptr);
    }
    // a grown target keeps what was drawn
    if (old.res && t.samples == 1 && old.fmt == t.fmt && old.scale == t.scale) {
        Transition(old.res.Get(), old.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{old.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    return &t;
}

// want samples, fewer until the GPU has them for every target format; 0 is 1
uint32_t D3D12Backend::Samples(uint32_t want) {
    static constexpr DXGI_FORMAT kFormats[] = {
        DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R16G16_FLOAT,   DXGI_FORMAT_R16G16B16A16_FLOAT,  DXGI_FORMAT_R32_FLOAT,
        DXGI_FORMAT_R32G32_FLOAT,   DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
    };
    uint32_t n = std::clamp(want, 1u, 8u);
    auto has = [&](DXGI_FORMAT f) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{f, n};
        HRESULT hr = dev_->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q));
        return SUCCEEDED(hr) && q.NumQualityLevels;
    };
    while (n > 1 && !std::all_of(std::begin(kFormats), std::end(kFormats), has)) n /= 2;
    LOGR("D3D12: MSAA %ux (asked %u)", n, want);
    return n;
}

// every target dropped, their views back in the pools
void D3D12Backend::DropTargets() {
    for (auto& [key, t] : targets_) (t.depth ? free_dsv_ : free_rtv_).push_back(t.view);
    targets_.clear();
    cap_rt_ = nullptr;
    Unbind();
}

// RB_SURFACE_INFO: pitch in pixels, samples 1, 2 or 4
uint32_t SurfacePitch(const State& s) { return Bits(s.Reg(kRbSurfaceInfo), 0, 14); }
uint32_t SurfaceSamples(const State& s) { return 1u << std::min<uint32_t>(Bits(s.Reg(kRbSurfaceInfo), 16, 2), 2); }
uint32_t TargetWidth(const State& s) { return std::max(SurfacePitch(s), s.tiled_width); }

uint32_t ColorInfo(const State& s, uint32_t i) { return s.Reg(i == 0 ? kRbColorInfo : kRbColor1Info + i - 1); }

Surface ColorSurface(const State& s, uint32_t i) {
    uint32_t info = ColorInfo(s, i);
    return {Bits(info, 0, 12), Bits(info, 16, 4), SurfaceSamples(s), SurfacePitch(s)};
}

Target* D3D12Backend::ColorTarget(const State& s, uint32_t i, uint32_t height) {
    return EnsureTarget(ColorSurface(s, i), false, TargetWidth(s), height);
}

Target* D3D12Backend::DepthTarget(const State& s, uint32_t height) {
    uint32_t info = s.Reg(kRbDepthInfo);
    Surface sf{Bits(info, 0, 12), Bits(info, 16, 1), SurfaceSamples(s), SurfacePitch(s)};
    return EnsureTarget(sf, true, TargetWidth(s), height);
}

// EDRAM tiles hold 80 x 16 samples of 32 bits, 40 x 16 of 64
uint32_t D3D12Backend::SpanTiles(const Target& t) const {
    const Surface& sf = t.surface;
    uint32_t tile_w = !t.depth && WideColor(sf.format) ? 40 : 80;
    uint32_t sx = sf.samples == 4 ? 2 : 1;
    uint32_t sy = sf.samples >= 2 ? 2 : 1;
    uint32_t cols = (sf.pitch * sx + tile_w - 1) / tile_w;
    uint32_t rows = (t.height * sy + kTileRows - 1) / kTileRows;
    return cols * rows;
}

void D3D12Backend::ClearTarget(Target& t, uint32_t flags, const float color[4], float z, uint8_t stencil,
                               const D3D12_RECT* rects, uint32_t count) {
    if (t.depth) {
        D3D12_CLEAR_FLAGS f = D3D12_CLEAR_FLAGS(((flags & kClearZ) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                                                ((flags & kClearStencil) ? D3D12_CLEAR_FLAG_STENCIL : 0));
        if (!f) return;
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cl_->ClearDepthStencilView(Dsv(t.view), f, z, stencil, count, rects);
    } else if (flags & kClearColors) {
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl_->ClearRenderTargetView(Rtv(t.view), color, count, rects);
    }
}

// the console clears EDRAM: every target the cleared range holds is cleared with it
void D3D12Backend::ClearSpan(const Target& cleared, uint32_t flags, const float color[4], float z, uint8_t stencil) {
    uint32_t first = cleared.surface.base;
    uint32_t last = std::min(first + SpanTiles(cleared), kEdramTiles);
    for (auto& [key, t] : targets_) {
        uint32_t base = t.surface.base;
        if (&t == &cleared || t.depth != cleared.depth || base < first || base >= last) continue;
        ClearTarget(t, flags, color, z, stencil, nullptr, 0);
    }
}

// Shaders and pipelines

// a shader drawn again after a renderer swap keeps the variants built before it
void D3D12Backend::Adopt(Shader& s, const std::string& hlsl) {
    auto& host = s.host[size_t(ShaderTarget::Dxil)];
    if (host) return;
    auto h = std::make_unique<DxilShader>();
    if (s.stage == ShaderStage::Pixel) {
        h->first_fetch = fcip::FindFirstFetch(s.code.data(), s.code.size());
        h->material = fcip::ReadsConstant(hlsl, fcip::kMaterialColour);
    }
    h->ambient = fcip::ReadsConstant(hlsl, s.stage == ShaderStage::Pixel ? fcip::kPsAmbient : fcip::kVsAmbient);
    host = std::move(h);
}

// an extra pass's variant, null while it builds
Variant* D3D12Backend::EnsureVariant(Shader* s, const ShaderOptions& opt) {
    return Compiled(VariantFor(s, opt), !Async());
}

// translated only: its info is known, its DXIL is made once a draw uses it
Variant* D3D12Backend::VariantFor(Shader* s, const ShaderOptions& opt) {
    DxilShader& h = Host(s);
    if (!h.last || std::memcmp(&h.last_opt, &opt, sizeof(opt)) != 0) {
        h.last = FindVariant(s, opt);
        h.last_opt = opt;
    }
    return h.last;
}

// on a build thread when async
void BuildVariant(Variant& v, const std::string& hlsl, const wchar_t* profile) {
    if (!CompileHlsl(hlsl, profile, v.dxil)) v.dxil.clear();
    v.key = Hash64(v.dxil.data(), v.dxil.size());
    v.building.store(false, std::memory_order_release);
    v.building.notify_all();
}

Variant* D3D12Backend::FindVariant(Shader* s, const ShaderOptions& opt) {
    uint64_t key = VariantKey(s->hash, opt);
    auto& v = Host(s).variants[key];
    if (v) return v.get();
    v = std::make_unique<Variant>();
    v->shader = s->hash;
    v->opt = opt;
    if (TakeTranslation(key, *v)) return v.get();
    v->hlsl = VariantHlsl(s->stage, s->code.data(), s->code.size(), opt, v->info, v->profile);
    return v.get();
}

// the variant's DXIL, its compile started the first time; null when it failed, or while it builds unless wait is set
Variant* D3D12Backend::Compiled(Variant* v, bool wait) {
    if (!v->hlsl.empty()) {
        std::string hlsl = std::exchange(v->hlsl, {});
        g_perf.shaders++;
        if (FindHlsl(hlsl, v->profile, v->dxil)) {
            v->key = Hash64(v->dxil.data(), v->dxil.size());
            return v;
        }
        if (wait) {
            WaitDiag diag;  // diag
            BuildVariant(*v, hlsl, v->profile);
        } else {
            v->building = true;
            Want(v->wanted);
            auto build = [v, hlsl = std::move(hlsl), profile = v->profile] { BuildVariant(*v, hlsl, profile); };
            PostShader(std::move(build), v->wanted, v->opt.motion);
        }
    }
    if (v->building.load(std::memory_order_acquire)) {
        Want(v->wanted);
        if (!wait) return nullptr;
        WaitDiag diag;  // diag
        WaitBuilt(v->building);
    }
    return v->dxil.empty() ? nullptr : v;
}

void FillBlend(const PipelineKey& k, D3D12_BLEND_DESC& d) {
    d.AlphaToCoverageEnable = Bits(k.color_control, 4, 1);
    d.IndependentBlendEnable = TRUE;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t b = k.blend[i];
        D3D12_RENDER_TARGET_BLEND_DESC& rt = d.RenderTarget[i];
        rt.SrcBlend = BlendFactor(Bits(b, 0, 5), false);
        rt.BlendOp = BlendOp(Bits(b, 5, 3));
        rt.DestBlend = BlendFactor(Bits(b, 8, 5), false);
        rt.SrcBlendAlpha = BlendFactor(Bits(b, 16, 5), true);
        rt.BlendOpAlpha = BlendOp(Bits(b, 21, 3));
        rt.DestBlendAlpha = BlendFactor(Bits(b, 24, 5), true);
        // one, zero, add on both is no blending
        rt.BlendEnable = (b & 0x1FFF1FFF) != 0x00010001;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = UINT8(Bits(k.color_mask, 4 * i, 4));
    }
    if (k.motion) d.RenderTarget[kMotionTarget].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    // a blended draw's motion replaces what is behind only where its alpha covers (0 or 1 from the shader)
    if (k.motion && d.RenderTarget[0].BlendEnable) {
        D3D12_RENDER_TARGET_BLEND_DESC& m = d.RenderTarget[kMotionTarget];
        m.BlendEnable = TRUE;
        m.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        m.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        m.BlendOp = D3D12_BLEND_OP_ADD;
        m.SrcBlendAlpha = D3D12_BLEND_ONE;
        m.DestBlendAlpha = D3D12_BLEND_ZERO;
        m.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    if (k.pass) {
        for (D3D12_RENDER_TARGET_BLEND_DESC& rt : d.RenderTarget) rt.RenderTargetWriteMask = 0;
        if (k.pass != kCausticsPass) return;
        CausticsBlend(d.RenderTarget[0]);
        d.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        return;
    }
    if (!k.albedo) return;
    D3D12_RENDER_TARGET_BLEND_DESC& albedo = d.RenderTarget[fcip::kAlbedoTarget];
    albedo.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (k.albedo != kAlbedoClear) return;
    // a character or ocean draw zeroes the albedo the world left under it
    albedo.BlendEnable = TRUE;
    albedo.SrcBlend = D3D12_BLEND_ZERO;
    albedo.DestBlend = D3D12_BLEND_ZERO;
    albedo.BlendOp = D3D12_BLEND_OP_ADD;
    albedo.SrcBlendAlpha = D3D12_BLEND_ZERO;
    albedo.DestBlendAlpha = D3D12_BLEND_ZERO;
    albedo.BlendOpAlpha = D3D12_BLEND_OP_ADD;
}

// RB_DEPTHCONTROL: stencil 0, z 1, z write 2, z func 4, back stencil 7, stencil func, fail, pass, z fail from 8,
// the back face's from 20
void FillDepthStencil(const PipelineKey& k, D3D12_DEPTH_STENCIL_DESC& d) {
    uint32_t c = k.depth_control;
    d.DepthEnable = Bits(c, 1, 1);
    d.DepthWriteMask = Bits(c, 2, 1) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = Compare(Bits(c, 4, 3));
    d.StencilEnable = Bits(c, 0, 1);
    d.StencilReadMask = UINT8(Bits(k.stencil, 0, 8));
    d.StencilWriteMask = UINT8(Bits(k.stencil, 8, 8));
    auto face = [&](uint32_t at, D3D12_DEPTH_STENCILOP_DESC& f) {
        f.StencilFunc = Compare(Bits(c, at, 3));
        f.StencilFailOp = D3D12_STENCIL_OP(Bits(c, at + 3, 3) + 1);
        f.StencilPassOp = D3D12_STENCIL_OP(Bits(c, at + 6, 3) + 1);
        f.StencilDepthFailOp = D3D12_STENCIL_OP(Bits(c, at + 9, 3) + 1);
    };
    face(8, d.FrontFace);
    face(Bits(c, 7, 1) ? 20 : 8, d.BackFace);
}

// PA_SU_SC_MODE_CNTL: cull front 0, back 1, clockwise front 2, polygon mode 3, front type 5, offsets 11 and 12,
// multisample 15
void FillRasterizer(const PipelineKey& k, D3D12_RASTERIZER_DESC& d) {
    uint32_t m = k.su_mode;
    d.FillMode = Bits(m, 3, 2) && Bits(m, 5, 3) == 1 ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    d.CullMode = Bits(m, 0, 1) ? D3D12_CULL_MODE_FRONT : (Bits(m, 1, 1) ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE);
    d.FrontCounterClockwise = !Bits(m, 2, 1);
    // the constant offset rides in the draw's depth offset
    if (Bits(m, 11, 2)) d.SlopeScaledDepthBias = k.poly_scale;
    d.DepthClipEnable = TRUE;
    d.MultisampleEnable = Bits(m, 15, 1);
}

void D3D12Backend::FillPipelineDesc(const PipelineKey& k, D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const {
    d.pRootSignature = root_.Get();
    FillBlend(k, d.BlendState);
    d.SampleMask = UINT_MAX;
    FillRasterizer(k, d.RasterizerState);
    FillDepthStencil(k, d.DepthStencilState);
    d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE(k.strip_cut);
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE(k.topology);
    for (uint32_t i = 0; i < 4; i++) {
        d.RTVFormats[i] = DXGI_FORMAT(k.rt_formats[i]);
        if (k.rt_formats[i]) d.NumRenderTargets = i + 1;
    }
    if (k.motion) {
        for (uint32_t i = d.NumRenderTargets; i < kMotionTarget; i++) d.RTVFormats[i] = kNullRtvFormat;
        d.RTVFormats[kMotionTarget] = DXGI_FORMAT(k.motion);
        d.NumRenderTargets = kMotionTarget + 1;
    }
    if (k.albedo) {
        for (uint32_t i = d.NumRenderTargets; i < fcip::kAlbedoTarget; i++) d.RTVFormats[i] = kNullRtvFormat;
        d.RTVFormats[fcip::kAlbedoTarget] = kAlbedoFormat;
        d.NumRenderTargets = fcip::kAlbedoTarget + 1;
    }
    d.DSVFormat = DXGI_FORMAT(k.ds_format);
    d.SampleDesc.Count = k.samples;
    if (k.stream_out >= kStreamCaster) d.StreamOutput = CasterOutput(k.stream_out);
}

// a pipeline as a draw asked for it, made again from shaders.dat: its shaders by code hash, and their options
struct ListedPipeline {
    uint64_t vs_shader = 0;
    uint64_t ps_shader = 0;  // 0 none
    ShaderOptions vs_opt;
    ShaderOptions ps_opt;
    PipelineKey key;  // vs and ps 0, the DXIL's hashes once built
};
static_assert(sizeof(ListedPipeline) == 16 + 2 * sizeof(ShaderOptions) + sizeof(PipelineKey), "written as bytes");

constexpr uint32_t kPipelineListMagic = 0x314C5058;
constexpr uint32_t kPipelineListHeader[2] = {kPipelineListMagic, sizeof(ListedPipeline)};

// options as the shipped list recorded them, before deep, title_depth and barycentrics
struct RecordedOptions {
    uint8_t to_flat[82];  // export_map up to flat, laid out as ShaderOptions lays them
    bool motion;
    bool sampler_heap;
};
static_assert(offsetof(ShaderOptions, deep) == sizeof(RecordedOptions::to_flat), "recorded prefix");

struct RecordedPipeline {
    uint64_t vs_shader;
    uint64_t ps_shader;
    RecordedOptions vs_opt;
    RecordedOptions ps_opt;
    PipelineKey key;
};

ShaderOptions FromRecorded(const RecordedOptions& r) {
    ShaderOptions o;
    std::memcpy(&o, r.to_flat, sizeof(r.to_flat));
    o.motion = r.motion;
    o.sampler_heap = r.sampler_heap;
    return o;
}

// header then whole entries, a cut off one dropped; entries recorded with the older options are brought over
std::vector<ListedPipeline> ParsePipelineList(const char* bytes, size_t size) {
    std::vector<ListedPipeline> entries;
    constexpr size_t kHeader = sizeof(kPipelineListHeader);
    uint32_t header[2] = {};
    if (!bytes || size < kHeader) return entries;
    std::memcpy(header, bytes, kHeader);
    if (header[0] != kPipelineListMagic) return entries;
    if (header[1] == sizeof(ListedPipeline)) {
        entries.resize((size - kHeader) / sizeof(ListedPipeline));
        std::memcpy(entries.data(), bytes + kHeader, entries.size() * sizeof(ListedPipeline));
        return entries;
    }
    if (header[1] != sizeof(RecordedPipeline)) return entries;
    entries.resize((size - kHeader) / sizeof(RecordedPipeline));
    for (size_t i = 0; i < entries.size(); i++) {
        RecordedPipeline r;
        std::memcpy(&r, bytes + kHeader + i * sizeof(RecordedPipeline), sizeof(r));
        entries[i] = {r.vs_shader, r.ps_shader, FromRecorded(r.vs_opt), FromRecorded(r.ps_opt), r.key};
    }
    return entries;
}

// the recorded list every build makes at boot, version.rc's PIPELINE_LIST
const std::vector<ListedPipeline>& PipelineList() {
    static const std::vector<ListedPipeline> list = [] {
        HRSRC res = FindResourceW(nullptr, L"PIPELINE_LIST", MAKEINTRESOURCEW(10));
        HGLOBAL data = res ? LoadResource(nullptr, res) : nullptr;
        const char* bytes = data ? static_cast<const char*>(LockResource(data)) : nullptr;
        return ParsePipelineList(bytes, res ? SizeofResource(nullptr, res) : 0);
    }();
    return list;
}

// draws at the settings as they are can ask for this pipeline
bool DrawnNow(const ListedPipeline& e) {
    const fcip::Settings& s = fcip::Get();
    const uint8_t* f = e.ps_opt.tex_flags;
    bool traced = s.shadow_filter >= fcip::kFilterRay;
    bool streams = traced || s.global_illumination || s.ambient_occlusion == kAoRtao;
    if (e.key.motion && !fcip::Motion()) return false;
    if (e.key.albedo && !s.global_illumination) return false;
    if (e.key.stream_out && !streams) return false;
    if (f[fcip::kShadowOut] == fcip::kShadowCascades && s.draw_distance <= 1) return false;
    if ((f[fcip::kShadowOut] == fcip::kShadowTraced || f[fcip::kDepthOut]) && !traced) return false;
    if (f[fcip::kFogOut] && !s.volumetric_fog) return false;
    if (f[fcip::kCausticsOut] && !s.caustics) return false;
    return !f[fcip::kOceanOut] || s.ocean_reflection == fcip::kOceanXbox;
}

// a recorded variant compiled as a draw compiles it, so its DXIL and hash match the draw's
std::vector<uint8_t> ListedDxil(ShaderStage stage, uint64_t shader, const std::vector<uint32_t>& code,
                                const ShaderOptions& opt) {
    ShaderInfo info;
    const wchar_t* profile = nullptr;
    std::string hlsl = VariantHlsl(stage, code.data(), code.size(), opt, info, profile);
    std::vector<uint8_t> dxil;
    if (!CompileHlsl(hlsl, profile, dxil)) return {};
    KeepTranslation(shader, opt, info, profile, hlsl);
    return dxil;
}

// Direct3D 12's: the pipeline made with the live renderer, while it is this one
Listed BuildListed(const ListedPipeline& e, const std::vector<uint32_t>& vs_code,
                   const std::vector<uint32_t>* ps_code) {
    {
        std::shared_lock lock(g_d3d12_lock);
        if (!g_d3d12) return Listed::Skipped;
    }
    std::vector<uint8_t> vs = ListedDxil(ShaderStage::Vertex, e.vs_shader, vs_code, e.vs_opt);
    std::vector<uint8_t> ps;
    if (ps_code) ps = ListedDxil(ShaderStage::Pixel, e.ps_shader, *ps_code, e.ps_opt);
    if (vs.empty() || (ps_code && ps.empty())) return Listed::Skipped;
    PipelineKey k = e.key;
    k.vs = Hash64(vs.data(), vs.size());
    k.ps = ps_code ? Hash64(ps.data(), ps.size()) : 0;
    D3D12_SHADER_BYTECODE ps_bytes{};
    if (ps_code) ps_bytes = {ps.data(), ps.size()};
    std::shared_lock lock(g_d3d12_lock);
    if (!g_d3d12) return Listed::Skipped;
    return g_d3d12->MakeListed(k, {vs.data(), vs.size()}, ps_bytes) ? Listed::Made : Listed::Cached;
}

// Direct3D 11's and Vulkan's: the entry's variants into target's shader cache, their pipelines left to a first draw,
// which the driver's own cache then makes fast. Entries only Direct3D 12 draws (ray tracing, the sampler heap, global
// illumination) are left out
Listed ListedCompiled(const ListedPipeline& e, const std::vector<uint32_t>& vs_code,
                      const std::vector<uint32_t>* ps_code, ShaderTarget target) {
    const uint8_t* f = e.ps_opt.tex_flags;
    bool d3d12 = e.vs_opt.sampler_heap || e.ps_opt.sampler_heap || e.key.stream_out || f[fcip::kDepthOut] ||
                 f[fcip::kShadowOut] == fcip::kShadowTraced || f[fcip::kRayCoarseOut] || f[fcip::kAlbedoOut];
    if (d3d12) return Listed::Skipped;
    bool made = false;
    auto compile = [&](ShaderStage stage, const std::vector<uint32_t>& code, const ShaderOptions& opt) {
        ShaderInfo info;
        const wchar_t* profile = nullptr;
        std::string hlsl = VariantHlsl(stage, code.data(), code.size(), opt, info, profile, target);
        std::vector<uint8_t> bytes;
        if (FindHlsl(hlsl, profile, bytes, target)) return true;
        made = true;
        return CompileHlsl(hlsl, profile, bytes, target);
    };
    bool ok = compile(ShaderStage::Vertex, vs_code, e.vs_opt);
    if (ps_code) ok = compile(ShaderStage::Pixel, *ps_code, e.ps_opt) && ok;
    if (!ok) return Listed::Skipped;
    return made ? Listed::Made : Listed::Cached;
}

ID3D12PipelineState* D3D12Backend::EnsurePipeline(const PipelineKey& k, const Variant& vs, const Variant* ps) {
    if (last_pso_ && std::memcmp(&k, &last_key_, sizeof(k)) == 0) return last_pso_;
    last_key_ = k;
    last_pso_ = FindPipeline(k, vs, ps);
    return last_pso_;
}

// made at once: a draw that may be left out asks PipelineReady first
ID3D12PipelineState* D3D12Backend::FindPipeline(const PipelineKey& k, const Variant& vs, const Variant* ps) {
    TakeBuilt();
    uint64_t key = Hash64(&k, sizeof(k));
    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) return it->second.Get();
    D3D12_SHADER_BYTECODE vs_code{vs.dxil.data(), vs.dxil.size()};
    D3D12_SHADER_BYTECODE ps_code{};
    if (ps) ps_code = {ps->dxil.data(), ps->dxil.size()};
    g_perf.pipelines++;
    d3d::BuildNear(vs.shader, ps ? ps->shader : 0);
    WaitDiag diag{true};  // diag
    ComPtr<ID3D12PipelineState> pso = MakePipeline(k, vs_code, ps_code);
    if (pso) {
        Post([this, k, vs_code, ps_code, pso] {
            // the cache file goes with the renderer
            std::shared_lock lock(g_d3d12_lock);
            if (g_d3d12 == this) StorePipeline(k, vs_code, ps_code, pso.Get());
        });
    }
    pipelines_[key] = pso;
    return pso.Get();
}

ComPtr<ID3D12PipelineState> D3D12Backend::MakePipeline(const PipelineKey& k, D3D12_SHADER_BYTECODE vs,
                                                       D3D12_SHADER_BYTECODE ps) const {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    FillPipelineDesc(k, d);
    d.VS = vs;
    d.PS = ps;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) {
        LOGE("D3D12: pipeline %016llx failed", static_cast<unsigned long long>(Hash64(&k, sizeof(k))));
    }
    return pso;
}

// true when made; else it is made on a build thread, as a first pipeline of new shaders can take the driver a
// quarter of a second
bool D3D12Backend::PipelineReady(const PipelineKey& k, const Variant& vs, const Variant* ps) {
    if (last_pso_ && std::memcmp(&k, &last_key_, sizeof(k)) == 0) return true;
    TakeBuilt();
    uint64_t key = Hash64(&k, sizeof(k));
    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) {
        // EnsurePipeline then finds it without a second lookup
        last_key_ = k;
        last_pso_ = it->second.Get();
        return true;
    }
    if (!building_.insert(key).second) return false;
    d3d::BuildNear(vs.shader, ps ? ps->shader : 0);
    BuiltPipeline b{k, {vs.dxil.data(), vs.dxil.size()}};
    if (ps) b.ps = {ps->dxil.data(), ps->dxil.size()};
    Post([this, b]() mutable {
        // a renderer switched away from is gone
        std::shared_lock live(g_d3d12_lock);
        if (g_d3d12 != this) return;
        b.pso = MakePipeline(b.key, b.vs, b.ps);
        if (b.pso) StorePipeline(b.key, b.vs, b.ps, b.pso.Get());
        std::lock_guard lock(built_lock_);
        built_.push_back(std::move(b));
        built_ready_.store(true, std::memory_order_release);
    }, true);
    return false;
}

// a recorded pipeline made on an archive thread; false when the cache made it at Init or another entry did
bool D3D12Backend::MakeListed(const PipelineKey& recorded, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps) {
    PipelineKey k = recorded;
    // only the title's multisampled targets were ever recorded past 1 sample
    k.samples = HostSamples(recorded.samples);
    uint64_t key = Hash64(&k, sizeof(k));
    if (cached_keys_.count(key)) return false;
    {
        std::lock_guard lock(listed_lock_);
        if (!listed_.insert(key).second) return false;
    }
    BuiltPipeline b{k};
    b.pso = MakePipeline(k, vs, ps);
    if (b.pso) StorePipeline(k, vs, ps, b.pso.Get());
    std::lock_guard lock(built_lock_);
    built_.push_back(std::move(b));
    built_ready_.store(true, std::memory_order_release);
    return true;
}

// what the build threads made and wrote to the cache, kept on the render thread
void D3D12Backend::TakeBuilt() {
    if (!built_ready_.load(std::memory_order_acquire)) return;
    std::lock_guard lock(built_lock_);
    built_ready_ = false;
    for (BuiltPipeline& b : built_) {
        uint64_t key = Hash64(&b.key, sizeof(b.key));
        building_.erase(key);
        // a recorded pipeline and a draw's may both be made; the first stays, a list may still draw with it
        pipelines_.try_emplace(key, std::move(b.pso));
    }
    built_.clear();
}

ID3D12PipelineState* D3D12Backend::EnsureResolvePipeline(DXGI_FORMAT rtv, bool ms, bool filter) {
    uint64_t key = uint64_t(rtv) << 2 | uint64_t(filter) << 1 | ms;
    auto& pso = resolve_pipelines_[key];
    if (pso) return pso.Get();
    std::string src = std::string("#define MS ") + (ms ? "1" : "0") + "\n#define FILTER " + (filter ? "1" : "0") + "\n" +
                      kResolveHlsl;
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    if (!CompileHlsl("#define vs main\n" + src, L"vs_6_0", vs)) return nullptr;
    if (!CompileHlsl("#define ps main\n" + src, L"ps_6_0", ps)) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs.data(), vs.size()};
    d.PS = {ps.data(), ps.size()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtv;
    d.SampleDesc.Count = 1;
    dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    return pso.Get();
}

// Textures

// change detection over large spans: four lanes run side by side instead of one multiply chain
uint64_t SpanHash(const void* data, size_t n, uint64_t seed) {
    constexpr uint64_t kMul = 0x9E3779B97F4A7C15ull;
    constexpr size_t kLanes = 4;
    auto* p = static_cast<const uint8_t*>(data);
    uint64_t h[kLanes] = {seed, seed + 1, seed + 2, seed + 3};
    size_t i = 0;
    for (; i + kLanes * 8 <= n; i += kLanes * 8) {
        for (size_t k = 0; k < kLanes; k++) {
            uint64_t v;
            std::memcpy(&v, p + i + k * 8, 8);
            h[k] = (h[k] ^ v) * kMul;
            h[k] ^= h[k] >> 29;
        }
    }
    return Hash64(h, sizeof(h), Hash64(p + i, n - i, n));
}

// the guest bytes a texture covers, levels and faces included, as address and size
template <class F>
void EachSpan(const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels, F f) {
    const xenos::FormatInfo& fi = xenos::Info(t.format);
    for (const xenos::Level& l : levels) {
        uint64_t bytes = uint64_t(l.pitch_blocks) * l.rows_blocks * fi.bytes;
        uint64_t total = l.face_stride ? uint64_t(l.face_stride) * (t.depth - 1) + bytes : bytes;
        f(l.address, uint32_t(std::min<uint64_t>(total, UINT32_MAX - l.address)));
    }
}

uint64_t GuestHash(const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels) {
    uint64_t h = 0;
    EachSpan(t, levels, [&](uint32_t address, uint32_t size) { h = SpanHash(Guest(address), size, h); });
    return h;
}

// checks a texture's bytes hold before its pages are watched for writes: well past a 15 fps video even at 2000 fps
constexpr uint32_t kWatchAfter = 240;

uint32_t PhysicalOf(uint32_t address) { return address & (mem::kPhysicalSize - 1); }

uint64_t PageWrites(const Texture& tex) {
    uint64_t sum = 0;
    EachSpan(tex.guest, tex.guest_levels, [&](uint32_t address, uint32_t size) {
        sum += mem::WriteSum(PhysicalOf(address), size);
    });
    return sum;
}

// nothing wrote a watched texture's pages since it was watched; a write ends the watch
bool Unwritten(Texture& tex) {
    if (!tex.watched) return false;
    uint64_t writes = mem::Writes();
    if (writes == tex.writes_seen) return true;
    if (PageWrites(tex) != tex.write_sum) {
        tex.watched = false;
        tex.stable = 0;
        return false;
    }
    tex.writes_seen = writes;
    return true;
}

// counts before protection: a write that lands after the hash that follows still moves them
bool WatchPages(Texture& tex) {
    tex.writes_seen = mem::Writes();
    tex.write_sum = PageWrites(tex);
    bool ok = true;
    EachSpan(tex.guest, tex.guest_levels, [&](uint32_t address, uint32_t size) {
        ok = ok && mem::Watch(PhysicalOf(address), size);
    });
    tex.watched = ok;
    return ok;
}

DXGI_FORMAT HostTextureFormat(const xenos::TextureFetch& t) {
    const xenos::FormatInfo& fi = xenos::Info(t.format);
    bool is_signed = std::any_of(std::begin(t.sign), std::end(t.sign), [](xenos::Sign s) {
        return s == xenos::Sign::Signed;
    });
    return is_signed && fi.host_signed != DXGI_FORMAT_UNKNOWN ? fi.host_signed : fi.host;
}

Texture* D3D12Backend::EnsureTexture(const xenos::TextureFetch& t) {
    if (!t.base || xenos::Info(t.format).convert == xenos::Convert::Unsupported) return nullptr;
    // rows shorter than the width: a rescaled shadow map read before its first resolve, backed only at the stock side
    if (t.pitch && t.pitch < t.width) return nullptr;
    std::vector<xenos::Level> levels = xenos::Levels(t);
    if (levels.empty()) return nullptr;
    uint64_t key = Hash64(&levels[0], levels.size() * sizeof(xenos::Level),
                          uint64_t(t.format) | uint64_t(t.dimension) << 8 | uint64_t(t.depth) << 16 |
                              uint64_t(HostTextureFormat(t)) << 32);
    Texture& tex = textures_[key];
    if (!tex.res) {
        bool volume = t.dimension == xenos::Dimension::D3;
        tex.format = HostTextureFormat(t);
        tex.levels = uint32_t(levels.size());
        // block compressed textures are whole blocks on the host
        uint32_t block = xenos::Info(t.format).host_block;
        uint32_t w = (t.width + block - 1) / block * block;
        uint32_t h = (t.height + block - 1) / block * block;
        D3D12_RESOURCE_DESC d = TextureDesc(tex.format, w, h, t.depth, tex.levels, volume);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        tex.state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, tex.state, nullptr,
                                                 IID_PPV_ARGS(&tex.res)))) {
            textures_.erase(key);
            return nullptr;
        }
        tex.checked = ~0ull;
        tex.guest = t;
        tex.guest_levels = levels;
    }
    if (tex.checked != presents_) {
        tex.checked = presents_;
        if (!Unwritten(tex)) CheckBytes(tex, t, levels);
    }
    if (tex.pack_gen != texturedumper::Generation()) LatchPackKey(tex, t);
    if (tex.pack_key) LatchPackImage(tex);
    return &tex;
}

// after new bytes or a texture setting change: the name the pack and the dumps know the bytes by
void D3D12Backend::LatchPackKey(Texture& tex, const xenos::TextureFetch& t) {
    tex.pack_gen = texturedumper::Generation();
    tex.swap = nullptr;
    tex.pack_key = 0;
    if (!texturedumper::Covers(t, tex.format)) return;
    std::vector<xenos::Level> levels = xenos::Levels(t);
    texturedumper::Image img{tex.format, t.width, t.height, std::vector<texturedumper::Level>(1)};
    xenos::LoadLevel(Guest(0), t, levels[0], 0, img.levels[0].px, img.levels[0].pitch);
    uint64_t key = texturedumper::Key(t, img.levels[0]);
    if (texturedumper::WantsDump(key)) {
        img.levels.resize(levels.size());
        for (size_t l = 1; l < levels.size(); l++) {
            xenos::LoadLevel(Guest(0), t, levels[l], 0, img.levels[l].px, img.levels[l].pitch);
        }
        texturedumper::Dump(key, std::move(img));
    }
    // dumping alone keys the bytes too: the pack image is not drawn then
    if (texturedumper::Replacing()) tex.pack_key = key;
}

// the pack image for the texture's bytes once it has loaded; textures with the same bytes share its GPU copy
void D3D12Backend::LatchPackImage(Texture& tex) {
    auto it = pack_textures_.find(tex.pack_key);
    if (it == pack_textures_.end()) {
        texturedumper::Image img;
        texturedumper::Lookup got = texturedumper::Take(tex.pack_key, img);
        if (got == texturedumper::Lookup::Loading) return;
        if (got == texturedumper::Lookup::None) {
            tex.pack_key = 0;
            return;
        }
        it = pack_textures_.try_emplace(tex.pack_key).first;
        CreatePackTexture(it->second, img);
    }
    if (it->second.res) tex.swap = &it->second;
    tex.pack_key = 0;
}

void D3D12Backend::CreatePackTexture(Texture& r, const texturedumper::Image& img) {
    r.format = img.format;
    r.levels = uint32_t(img.levels.size());
    D3D12_RESOURCE_DESC d = TextureDesc(r.format, img.width, img.height, 1, r.levels);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    r.state = D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, r.state, nullptr, IID_PPV_ARGS(&r.res)))) {
        LOGE("texture pack: a %ux%u image could not be made", img.width, img.height);
        return;
    }
    for (uint32_t l = 0; l < r.levels; l++) UploadRows(r.res.Get(), l, img.levels[l].px, img.levels[l].pitch);
}

// the pack's files changed: each image is made again when next drawn; Generation moved on, so every texture lets go
// of its old copy before it draws
void D3D12Backend::ReleasePackTextures() {
    for (auto& [key, pack] : pack_textures_) CurrentFrame().garbage.push_back(pack.res);
    pack_textures_.clear();
    texture_views_.clear();
}

// the bytes hashed again and uploaded when they changed; bytes that held long enough get their pages watched first, so
// the hash after it sees every write before it
void D3D12Backend::CheckBytes(Texture& tex, const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels) {
    bool watching = false;
    if (tex.stable >= kWatchAfter) {
        watching = WatchPages(tex);
        if (!watching) tex.stable = 0;
    }
    uint64_t h = !watching && tex.hashed_for == presents_ ? NextHash(tex) : GuestHash(t, levels);
    if (h == tex.hash) {
        tex.stable++;
        return;
    }
    tex.hash = h;
    tex.stable = 0;
    UploadTexture(tex, t);
    tex.pack_gen = 0;
}

// a texture's hash ahead, unless another thread took it
void TakeHash(Texture& tex) {
    uint32_t waiting = kHashWaiting;
    if (!tex.next_state.compare_exchange_strong(waiting, kHashTaken)) return;
    tex.next_hash = GuestHash(tex.guest, tex.guest_levels);
    tex.next_state.store(kHashDone, std::memory_order_release);
}

// the hash ahead of a texture the render thread wants now: hashed here, or waited for if a pool thread is on it
uint64_t D3D12Backend::NextHash(Texture& tex) {
    TakeHash(tex);
    while (tex.next_state.load(std::memory_order_acquire) != kHashDone) std::this_thread::yield();
    return tex.next_hash;
}

// the textures this frame bound are hashed for the next on the pool threads while the render thread goes on, as
// most are bound again
void D3D12Backend::HashAhead() {
    pool_.Wait();
    hash_ahead_.clear();
    for (auto& [fetch, tex] : frame_textures_) {
        if (!tex || tex->hashed_for == presents_ || Unwritten(*tex)) continue;
        tex->hashed_for = presents_;
        tex->next_state.store(kHashWaiting, std::memory_order_relaxed);
        hash_ahead_.push_back(tex);
    }
    pool_.Start(hash_ahead_.size(), hash_job_);
}

// EnsureTexture once per fetch constant and frame
Texture* D3D12Backend::FrameTexture(const uint32_t fetch[6], const xenos::TextureFetch& t) {
    std::array<uint32_t, 6> key;
    std::copy(fetch, fetch + 6, key.begin());
    auto [it, added] = frame_textures_.try_emplace(key, nullptr);
    if (added) it->second = EnsureTexture(t);
    return it->second;
}

// a level's slice into plane z of an upload footprint
void CopyRows(const std::vector<uint8_t>& rows, uint32_t pitch, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
              UINT row_count, UINT64 row_size, uint32_t z, uint8_t* out) {
    for (UINT r = 0; r < row_count; r++) {
        size_t src = size_t(r) * pitch;
        if (src + row_size > rows.size()) break;
        std::memcpy(out + (size_t(z) * row_count + r) * fp.Footprint.RowPitch, rows.data() + src, size_t(row_size));
    }
}

// each level of each face or array slice is a subresource; a volume's slices are planes of one
void D3D12Backend::UploadTexture(Texture& tex, const xenos::TextureFetch& t) {
    std::vector<xenos::Level> levels = xenos::Levels(t);
    bool volume = t.dimension == xenos::Dimension::D3;
    uint32_t faces = volume ? 1 : t.depth;
    Transition(tex.res.Get(), tex.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_DESC desc = tex.res->GetDesc();
    std::vector<uint8_t> rows;
    tex.flags = 0;
    g_perf.tex_uploads++;
    for (uint32_t face = 0; face < faces; face++) {
        for (uint32_t l = 0; l < levels.size(); l++) {
            uint32_t sub = l + face * tex.levels;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
            UINT row_count;
            UINT64 row_size;
            UINT64 total;
            dev_->GetCopyableFootprints(&desc, sub, 1, 0, &fp, &row_count, &row_size, &total);
            Alloc a = UploadTexels(total);
            g_perf.tex_bytes += total;
            uint32_t planes = volume ? fp.Footprint.Depth : 1;
            const uint8_t* memory = Guest(0);
            for (uint32_t z = 0; z < planes; z++) {
                uint32_t pitch = 0;
                xenos::LoadLevel(memory, t, levels[l], volume ? z : face, rows, pitch);
                if (ext_) ext_->Decoded(t, volume ? z : face, l, rows, pitch, tex.flags);
                CopyRows(rows, pitch, fp, row_count, row_size, z, a.cpu);
            }
            fp.Offset = a.offset;
            D3D12_TEXTURE_COPY_LOCATION dst{tex.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            dst.SubresourceIndex = sub;
            D3D12_TEXTURE_COPY_LOCATION src{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = fp;
            cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
    }
}

// one 2D subresource from host rows
void D3D12Backend::UploadRows(ID3D12Resource* res, uint32_t sub, const std::vector<uint8_t>& rows, uint32_t pitch) {
    D3D12_RESOURCE_DESC desc = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT row_count;
    UINT64 row_size;
    UINT64 total;
    dev_->GetCopyableFootprints(&desc, sub, 1, 0, &fp, &row_count, &row_size, &total);
    Alloc a = UploadTexels(total);
    CopyRows(rows, pitch, fp, row_count, row_size, 0, a.cpu);
    fp.Offset = a.offset;
    D3D12_TEXTURE_COPY_LOCATION dst{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION src{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

// the fetch constant's swizzle numbers components as D3D12's component mapping does: 0 to 3, 4 zero, 5 one
UINT ComponentMapping(const xenos::TextureFetch& t) {
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(t.swizzle[0], t.swizzle[1], t.swizzle[2], t.swizzle[3]);
}

// the resolve a fetch reads in place of guest memory, null for none
Resolved* D3D12Backend::FindResolved(const xenos::TextureFetch& t, const TextureBinding& b, ShaderStage stage,
                                     uint32_t slot) {
    uint64_t key = 0;
    if (ext_) ext_->Sample(t.base, stage, slot, key);
    auto resolved = resolved_.find(ResolvedKey(t.base, key));
    if (resolved == resolved_.end()) return nullptr;
    // a block compressed fetch never reads a resolve: the address was reused since
    bool blocks = xenos::Info(t.format).block > 1;
    return b.dimension <= 1 && !blocks ? &resolved->second : nullptr;
}

void ReadFetch(const State& s, uint32_t index, uint32_t out[6]) {
    for (uint32_t k = 0; k < 6; k++) out[k] = Be32(s.fetch + (index * 6 + k) * 4);
}

// what the extension's Sampled makes of each texture the stage binds
void D3D12Backend::TexFlags(const State& s, const ShaderInfo& info, ShaderStage stage, uint8_t flags[32]) {
    for (uint32_t i = 0; i < info.textures.size() && i < 32; i++) {
        uint32_t fetch[6];
        ReadFetch(s, info.textures[i].fetch, fetch);
        xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
        bool resolve = FindResolved(t, info.textures[i], stage, i) != nullptr;
        Texture* tex = resolve ? nullptr : EnsureTexture(t);
        ext_->Sampled(t, resolve, tex ? tex->flags : 0, flags[i]);
    }
}

Resolved* D3D12Backend::SunMap(uint32_t base) {
    auto map = resolved_.find(ResolvedKey(base, 0));
    return map != resolved_.end() && map->second.res ? &map->second : nullptr;
}

// the sharper sun maps and the soft filter, with flags on each pixel shader fetch of a shadow map; false when the draw
// reads no far sun map
bool D3D12Backend::SunCascade(const State& s, const ShaderInfo& info, ShaderOptions& opt) {
    auto has = [&](uint32_t base) { return SunMap(base) != nullptr; };
    if (!PickSunMaps(s, info, shadow_maps_, has, opt, sun_pick_)) return false;
    for (uint32_t i = 0; i < sun_pick_.maps.count; i++) sun_[i] = SunMap(sun_pick_.maps.bases[i]);
    return true;
}

// the original Xbox ocean's draws, PickOceanReflection's
bool D3D12Backend::OceanFlags(const State& s, const ShaderInfo& info, ShaderOptions& opt) {
    if (info.textures.size() > fcip::kOceanOut || !fcip::OceanLookDrawn(ocean_)) return false;
    auto resolve = [&](uint32_t i) {
        uint32_t fetch[6];
        ReadFetch(s, info.textures[i].fetch, fetch);
        return FindResolved(xenos::DecodeTextureFetch(fetch), info.textures[i], ShaderStage::Pixel, i);
    };
    return PickOceanReflection(info, resolve, opt);
}

// the water's draws into the caustics' target: the wide colour resolve they show behind them takes the light, or with
// none, as lakes and rivers, kCausticsPass lights what lies under them first
bool D3D12Backend::CausticsFlags(const State& s, const ShaderInfo& info, ShaderOptions& opt) {
    if (!caustics_lit_ || !caustics_water_ || info.textures.size() > fcip::kCausticsSlot) return false;
    Target* rt = ColorTarget(s, 0, TargetHeight(s));
    if (!rt || MapKey(*rt) != caustics_rt_key_) return false;
    auto colour = [&](uint32_t i) -> Resolved* {
        uint32_t fetch[6];
        ReadFetch(s, info.textures[i].fetch, fetch);
        xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
        Resolved* r = FindResolved(t, info.textures[i], ShaderStage::Pixel, i);
        return r && !DepthFormat(t.format) ? r : nullptr;
    };
    if (!PickCausticsScreen(info, colour, opt)) caustics_under_ = true;
    return true;
}

// a blur pass's draws over an upscaled resolve, PickBlur's
bool D3D12Backend::BlurFlags(const State& s, const ShaderInfo& info, ShaderOptions& opt) {
    if (!blur_ || info.textures.size() > fcip::kBlurOut) return false;
    auto resolve = [&](uint32_t i) {
        uint32_t fetch[6];
        ReadFetch(s, info.textures[i].fetch, fetch);
        return FindResolved(xenos::DecodeTextureFetch(fetch), info.textures[i], ShaderStage::Pixel, i);
    };
    float scale = PickBlur(info, resolve, opt);
    if (scale <= 0) return false;
    blur_scale_ = scale;
    return true;
}

void D3D12Backend::SunMapView(Resolved& r, D3D12_CPU_DESCRIPTOR_HANDLE at) {
    Transition(r.res.Get(), r.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = r.format;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(r.res.Get(), &v, at);
}

void D3D12Backend::FillTextureView(const TextureBinding& b, const uint32_t fetch[6], D3D12_CPU_DESCRIPTOR_HANDLE at,
                                   ShaderStage stage, uint32_t slot) {
    xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Shader4ComponentMapping = ComponentMapping(t);
    if (Resolved* found = FindResolved(t, b, stage, slot)) {
        Resolved& r = *found;
        Transition(r.res.Get(), r.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        v.Format = r.format;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(r.res.Get(), &v, at);
        return;
    }
    Texture* tex = FrameTexture(fetch, t);
    if (tex && tex->swap) tex = tex->swap;
    v.Format = tex ? tex->format : DXGI_FORMAT_R8G8B8A8_UNORM;
    switch (b.dimension) {
        case 2:
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            v.Texture3D.MipLevels = tex ? tex->levels : 1;
            break;
        case 3:
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            v.TextureCube.MipLevels = tex ? tex->levels : 1;
            break;
        default:
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = tex ? tex->levels : 1;
            break;
    }
    // a fetch whose texture the host cannot hold reads zero, as does a dimension the texture lacks
    bool fits = tex && (b.dimension != 3 || t.dimension == xenos::Dimension::Cube) &&
                (b.dimension != 2 || t.dimension == xenos::Dimension::D3);
    if (fits) Transition(tex->res.Get(), tex->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    // made once, copied after
    if (texture_views_.size() >= kTextureViews) {
        static bool logged = false;
        if (!std::exchange(logged, true)) LOGR("D3D12: %u texture views made, starting over", kTextureViews);
        texture_views_.clear();
    }
    ViewKey key{tex, uint32_t(b.dimension), v.Shader4ComponentMapping, fits};
    auto [view, added] = texture_views_.try_emplace(key, uint32_t(texture_views_.size()));
    if (added) dev_->CreateShaderResourceView(fits ? tex->res.Get() : nullptr, &v, TextureView(view->second));
    dev_->CopyDescriptorsSimple(1, at, TextureView(view->second), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

// the fetch constant's filters, overridden by the instruction's where it sets them
D3D12_SAMPLER_DESC D3D12Backend::SamplerDesc(const TextureBinding& b, const uint32_t fetch[6]) const {
    xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
    uint32_t mag = b.mag != kFilterFromFetch ? b.mag : t.mag_filter;
    uint32_t min = b.min != kFilterFromFetch ? b.min : t.min_filter;
    uint32_t mip = b.mip != kFilterFromFetch ? b.mip : t.mip_filter;
    // the setting, on linear mipped textures only: depth maps and resolves keep their own filter
    bool mipped = t.mip_base && t.mip_max && mip != 2;
    // 0 off, else 2 to 16 as a level of 2 to 5
    uint32_t level = std::min<uint32_t>(std::bit_width(std::max(app::Get().aniso, 1u)), 5);
    uint32_t aniso = (min & 1) && mipped ? level : 0;
    D3D12_SAMPLER_DESC d{};
    if (aniso > 1) {
        d.Filter = D3D12_FILTER_ANISOTROPIC;
        d.MaxAnisotropy = 1u << (aniso - 1);
    } else {
        d.Filter = D3D12_ENCODE_BASIC_FILTER(min & 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                             mag & 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                             mip == 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                             D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    }
    d.AddressU = AddressMode(t.clamp[0]);
    d.AddressV = AddressMode(t.clamp[1]);
    d.AddressW = AddressMode(t.clamp[2]);
    d.MipLODBias = t.lod_bias / 32.0f;
    d.MinLOD = float(t.mip_min);
    // the base map filter samples level mip_min alone
    d.MaxLOD = mip == 2 ? float(t.mip_min) + 0.25f : float(t.mip_max);
    return d;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::EnsureSamplers(const std::vector<D3D12_SAMPLER_DESC>& descs) {
    uint64_t key = Hash64(descs.data(), descs.size() * sizeof(D3D12_SAMPLER_DESC), descs.size());
    auto it = sampler_sets_.find(key);
    if (it == sampler_sets_.end()) {
        uint32_t n = uint32_t(std::max<size_t>(descs.size(), 1));
        if (samplers_used_ + n > kSamplerCount) {
            static bool logged = false;
            if (!std::exchange(logged, true)) LOGR("D3D12: sampler heap full, starting over");
            Submit(true);
            sampler_sets_.clear();
            samplers_used_ = 0;
        }
        it = sampler_sets_.emplace(key, samplers_used_).first;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = sampler_heap_->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < descs.size(); i++) {
            dev_->CreateSampler(&descs[i], {cpu.ptr + SIZE_T(samplers_used_ + i) * sampler_inc_});
        }
        samplers_used_ += n;
    }
    return {sampler_heap_->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(it->second) * sampler_inc_};
}

// copied from the ready made ones, count at most kPsTextures
void D3D12Backend::NullViews(uint32_t first, uint32_t count) {
    if (count) dev_->CopyDescriptorsSimple(count, ViewCpu(first), CopyView(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

// a table with texture views from slot first on and their samplers; slots past the shader's hold null views
uint32_t D3D12Backend::BindTextures(const State& s, const ShaderInfo& info, ShaderStage stage, uint32_t first,
                                    uint32_t slots, D3D12_GPU_DESCRIPTOR_HANDLE& samplers) {
    uint32_t used = std::min<uint32_t>(uint32_t(info.textures.size()), slots);
    uint32_t fetch[kPsTextures][6];
    for (uint32_t i = 0; i < used; i++) ReadFetch(s, info.textures[i].fetch, fetch[i]);
    size_t fetch_bytes = used * sizeof(fetch[0]);
    // the shader and fetch constants of the stage's last draw: its tables again. An extension may pick by pass.
    Binds::Stage& kept = binds_.stages[stage == ShaderStage::Vertex ? 0 : 1];
    static Resolved* const kNoSun[fcip::kSunMaps] = {};
    Resolved* const* sun = stage == ShaderStage::Pixel ? sun_ : kNoSun;
    bool same = !ext_ && kept.info == &info && kept.aniso == app::Get().aniso;
    same = same && std::equal(sun, sun + fcip::kSunMaps, kept.sun);
    static const D3D12_GPU_VIRTUAL_ADDRESS kNoRays[fcip::kRayScenes] = {};
    const D3D12_GPU_VIRTUAL_ADDRESS* rays = stage == ShaderStage::Pixel ? ray_scenes_ : kNoRays;
    same = same && std::equal(rays, rays + fcip::kRayScenes, kept.rays);
    ID3D12Resource* fog = stage == ShaderStage::Pixel ? fog_view_ : nullptr;
    same = same && kept.fog == fog;
    ID3D12Resource* caustics = stage == ShaderStage::Pixel ? caustics_view_ : nullptr;
    same = same && kept.caustics == caustics;
    if (same && std::memcmp(kept.fetch, fetch, fetch_bytes) == 0) {
        samplers = kept.samplers;
        return kept.table;
    }
    uint32_t table = AllocViews(first + slots);
    std::vector<D3D12_SAMPLER_DESC>& descs = sampler_descs_;
    descs.clear();
    for (uint32_t i = 0; i < used; i++) {
        const TextureBinding& b = info.textures[i];
        FillTextureView(b, fetch[i], ViewCpu(table + first + i), stage, i);
        descs.push_back(SamplerDesc(b, fetch[i]));
    }
    NullViews(table + first + used, slots - used);
    for (uint32_t i = 0; i < fcip::kSunMaps; i++) {
        if (sun[i]) SunMapView(*sun[i], ViewCpu(table + first + fcip::kSunFirstSlot + i));
    }
    if (std::any_of(rays, rays + fcip::kRayScenes, [](D3D12_GPU_VIRTUAL_ADDRESS a) { return a != 0; })) {
        RayViews(table + first, rays);
    }
    if (fog) ShaderView(fog, kGiFormat, table + first + fcip::kFogSlot);
    if (caustics) ShaderView(caustics, kCausticsFormat, table + first + fcip::kCausticsSlot);
    samplers = EnsureSamplers(descs);
    kept.info = &info;
    std::copy(sun, sun + fcip::kSunMaps, kept.sun);
    std::copy(rays, rays + fcip::kRayScenes, kept.rays);
    kept.fog = fog;
    kept.caustics = caustics;
    kept.aniso = app::Get().aniso;
    std::memcpy(kept.fetch, fetch, fetch_bytes);
    kept.table = table;
    kept.samplers = samplers;
    return table;
}

// Draws

void D3D12Backend::FillKeyStates(const State& s, PipelineKey& k) const {
    for (uint32_t i = 0; i < 4; i++) k.blend[i] = s.Reg(i == 0 ? kRbBlendControl0 : kRbBlendControl1 + i - 1);
    k.color_mask = s.Reg(kRbColorMask);
    k.color_control = s.Reg(kRbColorControl) & 0x10;
    k.depth_control = s.Reg(kRbDepthControl);
    uint32_t sr = s.Reg(kRbStencilRefMask);
    k.stencil = Bits(sr, 8, 8) | Bits(sr, 16, 8) << 8;
    k.su_mode = s.Reg(kPaSuScModeCntl) & 0x9FFF;
    // the fog's map: a caster blocks the sun whichever way it faces
    if (fog_map_) k.su_mode &= ~3u;
    if (Bits(k.su_mode, 11, 2)) k.poly_scale = s.RegF(kPaSuPolyOffsetFrontScale);
}

// the colour targets the pixel shader writes and the mask lets through, and the depth target when tested
bool D3D12Backend::BindTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b, bool motion,
                               bool albedo) {
    uint32_t height = TargetHeight(s);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[fcip::kAlbedoTarget + 1];
    uint32_t count = 0;
    b = {TargetWidth(s), height, scale_};
    k.samples = HostSamples(SurfaceSamples(s));
    for (uint32_t i = 0; i < 4; i++) {
        if (!(ps.exports >> i & 1) || !Bits(s.Reg(kRbColorMask), 4 * i, 4)) continue;
        Target* t = ColorTarget(s, i, height);
        if (!t) continue;
        Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!b.rt) b.rt = t;
        k.rt_formats[i] = t->fmt;
        while (count < i) {
            k.rt_formats[count] = kNullRtvFormat;
            rtv[count++] = Rtv(kNullRtv);
        }
        rtv[count++] = Rtv(t->view);
    }
    Target* ds = nullptr;
    if (Bits(s.Reg(kRbDepthControl), 0, 3)) {
        ds = DepthTarget(s, height);
        if (ds) {
            Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            k.ds_format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        }
    }
    if (!count && !ds) return false;
    b.ds = ds;
    b.scale = b.rt ? b.rt->scale : ds->scale;
    if (motion && ds && b.rt && MapKey(*b.rt) == motion_.rt_key && b.rt->samples == motion_.samples) {
        while (count < kMotionTarget) {
            k.rt_formats[count] = kNullRtvFormat;
            rtv[count++] = Rtv(kNullRtv);
        }
        Transition(motion_.drawn.Get(), motion_.drawn_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtv[count++] = Rtv(kMotionRtv);
        k.motion = kMotionFormat;
        b.motion = true;
    }
    if (albedo && ds && b.rt && MapKey(*b.rt) == gi_.rt_key && b.rt->samples == gi_.samples) {
        // the motion slot's null format is FillPipelineDesc's
        while (count < fcip::kAlbedoTarget) {
            if (count < std::size(k.rt_formats)) k.rt_formats[count] = kNullRtvFormat;
            rtv[count++] = Rtv(kNullRtv);
        }
        Transition(gi_.albedo.Get(), gi_.albedo_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rtv[count++] = Rtv(kAlbedoRtv);
        k.albedo = gi_.mode;
        b.albedo = true;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = ds ? Dsv(ds->view) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    TargetViews views;
    for (uint32_t i = 0; i < count; i++) views.rtv[i] = rtv[i].ptr;
    views.dsv = dsv.ptr;
    if (Latch(binds_.targets, views)) cl_->OMSetRenderTargets(count, count ? rtv : nullptr, FALSE, ds ? &dsv : nullptr);
    return true;
}

// the title's viewport over a w x h target: window = ndc * scale + offset, mapped to the host's ndc
void D3D12Backend::FillDrawConstants(const State& s, const Bound& b, DrawConstants& c) const {
    float w = float(b.w);
    float h = float(b.h);
    uint32_t vte = s.Reg(kPaClVteCntl);
    auto vp = [&](uint32_t i, float fallback) { return Bits(vte, i, 1) ? s.RegF(kPaClVportXScale + i) : fallback; };
    float xs = vp(0, 1);
    float xo = vp(1, 0);
    float ys = vp(2, 1);
    float yo = vp(3, 0);
    float zs = vp(4, 1);
    float zo = vp(5, 0);
    if (Bits(s.Reg(kPaSuScModeCntl), 16, 1)) {
        uint32_t wo = s.Reg(kPaScWindowOffset);
        xo += float(SignedBits(wo, 0, 15));
        yo += float(SignedBits(wo, 16, 15));
    }
    // Direct3D 9 pixel centres sit on whole coordinates, the host's half a pixel in
    if (!Bits(s.Reg(kPaSuVtxCntl), 0, 1)) {
        xo += 0.5f;
        yo += 0.5f;
    }
    c = {};
    c.ndc_scale[0] = xs * 2 / w;
    c.ndc_scale[1] = -ys * 2 / h;
    c.ndc_scale[2] = zs;
    c.ndc_offset[0] = xo * 2 / w - 1;
    c.ndc_offset[1] = 1 - yo * 2 / h;
    c.ndc_offset[2] = zo;
    uint32_t cc = s.Reg(kRbColorControl);
    c.alpha_func = Bits(cc, 3, 1) ? Bits(cc, 0, 3) : 7;
    c.alpha_ref = s.RegF(kRbAlphaRef);
    c.vpos_scale = 1 / b.scale;
    c.vtx_fmt = Bits(vte, 8, 3);
    if (SceneScaled(b.w)) {
        c.ndc_offset[0] += 2 * jitter_[0] / (b.w * b.scale);
        c.ndc_offset[1] -= 2 * jitter_[1] / (b.h * b.scale);
    }
    // bits 0 to 5 enable the user planes, 16 turns clipping off
    uint32_t clip = s.Reg(kPaClClipCntl);
    for (uint32_t i = 0; i < 6; i++) {
        bool on = Bits(clip, i, 1) && !Bits(clip, 16, 1);
        if (on) std::memcpy(c.clip[i], s.clip_planes[i], sizeof(c.clip[i]));
    }
}

// the window scissor in the target's pixels, within w x h
Rect D3D12Backend::GuestScissor(const State& s, uint32_t w, uint32_t h) const {
    uint32_t tl = s.Reg(kPaScWindowScissorTl);
    uint32_t br = s.Reg(kPaScWindowScissorBr);
    int32_t x1 = Bits(tl, 0, 15);
    int32_t y1 = Bits(tl, 16, 15);
    int32_t x2 = Bits(br, 0, 15);
    int32_t y2 = Bits(br, 16, 15);
    if (!Bits(tl, 31, 1)) {
        uint32_t wo = s.Reg(kPaScWindowOffset);
        x1 += SignedBits(wo, 0, 15);
        x2 += SignedBits(wo, 0, 15);
        y1 += SignedBits(wo, 16, 15);
        y2 += SignedBits(wo, 16, 15);
    }
    // a draw predicated to some tiles covers only them
    const Rect& p = s.predicated;
    if (p.x2 > p.x1) {
        x1 = std::max(x1, p.x1);
        y1 = std::max(y1, p.y1);
        x2 = std::max(std::min(x2, p.x2), x1);
        y2 = std::max(std::min(y2, p.y2), y1);
    }
    auto clamp = [](int32_t v, uint32_t limit) { return std::clamp(v, 0, int32_t(limit)); };
    return {clamp(x1, w), clamp(y1, h), clamp(x2, w), clamp(y2, h)};
}

D3D12_RECT D3D12Backend::HostRect(const Rect& r, float scale) const {
    return {LONG(r.x1 * scale), LONG(r.y1 * scale), LONG(r.x2 * scale), LONG(r.y2 * scale)};
}

// the topology of a primitive type the host draws as the title gives it; false for the ones made lists
bool DirectTopology(uint32_t prim, D3D12_PRIMITIVE_TOPOLOGY& topo) {
    switch (prim) {
        case kPrimPointList: topo = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; return true;
        case kPrimLineList: topo = D3D_PRIMITIVE_TOPOLOGY_LINELIST; return true;
        case kPrimLineStrip: topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; return true;
        case kPrimTriangleList: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; return true;
        case kPrimTriangleStrip: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; return true;
        default: return false;
    }
}

struct IndexRange {
    uint32_t min;
    uint32_t max;
};

// 16 bit indices widened, a strip cut as the host's 32 bit one; their range without cuts, in one branch free pass
IndexRange CopyIndices16(const uint8_t* in, uint32_t count, bool swap, uint32_t* out) {
    uint16_t lo = 0xFFFF;
    uint16_t hi = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint16_t v;
        std::memcpy(&v, in + i * 2, 2);
        v = swap ? __builtin_bswap16(v) : v;
        bool cut = v == 0xFFFF;
        lo = std::min(lo, v);
        hi = std::max(hi, uint16_t(cut ? 0 : v));
        out[i] = cut ? 0xFFFFFFFFu : v;
    }
    return {lo, hi};
}

template <class Swap>
IndexRange CopyIndices32(const uint8_t* in, uint32_t count, Swap swap, uint32_t* out) {
    uint32_t lo = UINT32_MAX;
    uint32_t hi = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v;
        std::memcpy(&v, in + i * 4, 4);
        v = swap(v);
        bool cut = v == 0xFFFF || v == 0xFFFFFFFF;
        lo = std::min(lo, cut ? UINT32_MAX : v);
        hi = std::max(hi, cut ? 0u : v);
        out[i] = v;
    }
    return {lo, hi};
}

IndexRange CopyIndices32(const uint8_t* in, uint32_t count, xenos::Endian e, uint32_t* out) {
    auto swap8in16 = [](uint32_t v) { return (v & 0xFF00FF00u) >> 8 | (v & 0x00FF00FFu) << 8; };
    auto swap8in32 = [](uint32_t v) { return __builtin_bswap32(v); };
    auto swap16in32 = [](uint32_t v) { return v >> 16 | v << 16; };
    auto none = [](uint32_t v) { return v; };
    switch (e) {
        case xenos::Endian::Swap8In16: return CopyIndices32(in, count, swap8in16, out);
        case xenos::Endian::Swap8In32: return CopyIndices32(in, count, swap8in32, out);
        case xenos::Endian::Swap16In32: return CopyIndices32(in, count, swap16in32, out);
        default: return CopyIndices32(in, count, none, out);
    }
}

// the title's indices straight into the upload ring, byte order fixed
bool D3D12Backend::UploadDirectIndices(const DrawArgs& a, uint32_t& min, uint32_t& max) {
    uint32_t format = uint32_t(a.index32) | a.index_endian << 1;
    KeptIndices& kept = kept_indices_[KeptSlot(a.indices, a.count, format)];
    bool same = kept.epoch == upload_epoch_ && kept.data == a.indices && kept.count == a.count && kept.format == format;
    if (a.fenced && same) {
        min = kept.min;
        max = kept.max;
        D3D12_INDEX_BUFFER_VIEW v{kept.gpu, UINT(a.count) * 4, DXGI_FORMAT_R32_UINT};
        cl_->IASetIndexBuffer(&v);
        return true;
    }
    Alloc ib = Upload(size_t(a.count) * 4, 4);
    auto* out = reinterpret_cast<uint32_t*>(ib.cpu);
    xenos::Endian e = xenos::Endian(a.index_endian);
    bool swap16 = e == xenos::Endian::Swap8In16;  // of the swaps only 8 in 16 stays within a 16 bit index
    IndexRange r = a.index32 ? CopyIndices32(a.indices, a.count, e, out)
                             : CopyIndices16(a.indices, a.count, swap16, out);
    if (r.min > r.max) return false;
    min = r.min;
    max = r.max;
    if (a.fenced) kept = {a.indices, a.count, format, upload_epoch_, ib.gpu, min, max};
    D3D12_INDEX_BUFFER_VIEW v{ib.gpu, UINT(a.count) * 4, DXGI_FORMAT_R32_UINT};
    cl_->IASetIndexBuffer(&v);
    return true;
}

// indices into the upload ring as the host draws them: byte order fixed, fans, quads and loops made lists
bool D3D12Backend::UploadIndices(const DrawArgs& a, D3D12_PRIMITIVE_TOPOLOGY& topo, uint32_t& count, uint32_t& min,
                                 uint32_t& max) {
    count = a.count;
    if (a.indices && DirectTopology(a.prim, topo)) return count && UploadDirectIndices(a, min, max);
    std::vector<uint32_t>& src = index_src_;
    src.resize(a.count);
    if (a.indices && a.index32) {
        std::memcpy(src.data(), a.indices, size_t(a.count) * 4);
        xenos::SwapEndian(reinterpret_cast<uint8_t*>(src.data()), size_t(a.count) * 4, xenos::Endian(a.index_endian));
    } else if (a.indices) {
        // of the swaps only 8 in 16 stays within a 16 bit index
        bool swap = xenos::Endian(a.index_endian) == xenos::Endian::Swap8In16;
        for (uint32_t i = 0; i < a.count; i++) {
            uint16_t v;
            std::memcpy(&v, a.indices + i * 2, 2);
            if (swap) v = __builtin_bswap16(v);
            src[i] = v == 0xFFFF ? 0xFFFFFFFF : v;  // strip cut as the host's 32 bit cut value
        }
    } else {
        for (uint32_t i = 0; i < a.count; i++) src[i] = a.start + i;
    }
    std::vector<uint32_t>& out = index_out_;
    out.clear();
    switch (a.prim) {
        case kPrimPointList: topo = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; break;
        case kPrimLineList: topo = D3D_PRIMITIVE_TOPOLOGY_LINELIST; break;
        case kPrimLineStrip: topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
        case kPrimTriangleStrip: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
        case kPrimLineLoop:
            topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
            if (!src.empty()) src.push_back(src[0]);
            break;
        case kPrimTriangleFan:
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t i = 1; i + 1 < src.size(); i++) out.insert(out.end(), {src[0], src[i], src[i + 1]});
            break;
        case kPrimQuadList:
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t i = 0; i + 3 < src.size(); i += 4) {
                out.insert(out.end(), {src[i], src[i + 1], src[i + 2], src[i], src[i + 2], src[i + 3]});
            }
            break;
        case kPrimTriangleList: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
        default:
            static bool logged = false;
            if (!std::exchange(logged, true)) LOGR("D3D12: primitive type %u left out", a.prim);
            return false;
    }
    const std::vector<uint32_t>& list = out.empty() ? src : out;
    count = uint32_t(list.size());
    if (!count) return false;
    min = UINT32_MAX;
    max = 0;
    for (uint32_t v : list) {
        if (v == 0xFFFF || v == 0xFFFFFFFF) continue;  // strip cuts
        min = std::min(min, v);
        max = std::max(max, v);
    }
    if (min > max) return false;
    Alloc ib = Upload(list.size() * 4, 4);
    std::memcpy(ib.cpu, list.data(), list.size() * 4);
    D3D12_INDEX_BUFFER_VIEW v{ib.gpu, UINT(list.size() * 4), DXGI_FORMAT_R32_UINT};
    cl_->IASetIndexBuffer(&v);
    return true;
}

// the vertices the draw reads, copied raw into the upload ring; the vertex shader decodes them
D3D12_GPU_VIRTUAL_ADDRESS D3D12Backend::UploadStreams(const DrawArgs& a, const ShaderInfo& vs, uint32_t min,
                                                      uint32_t max) {
    std::vector<VertexFetchConstant>& fetch = stream_consts_;
    fetch.assign(std::max<size_t>(vs.fetches.size(), 1), {});
    auto& copied = stream_copies_;  // stream and stride to ring offset of vertex 0
    copied.clear();
    for (size_t k = 0; k < vs.fetches.size(); k++) {
        const StreamFetch& sf = a.streams[k];
        VertexFetchConstant c = sf.fetch;
        c.format |= sf.endian << 8;
        uint32_t stride = std::max(c.stride, 4u);
        auto key = std::make_pair(sf.data, stride);
        auto it = std::find_if(copied.begin(), copied.end(), [&](const auto& c) { return c.first == key; });
        if (it == copied.end()) {
            int64_t low = std::max<int64_t>(int64_t(min) + a.base_vertex, 0);
            int64_t high = std::max<int64_t>(int64_t(max) + a.base_vertex + 1, 0);
            uint64_t first = std::max<uint64_t>(uint64_t(low) * stride, sf.first);
            uint64_t end = std::min<uint64_t>(uint64_t(high) * stride, sf.size);
            uint64_t bytes = end > first ? end - first : 0;
            KeptVertices& kept = kept_vertices_[KeptSlot(sf.data, first, end)];
            bool same = kept.epoch == upload_epoch_ && kept.data == sf.data && kept.first == first && kept.end == end;
            if (!a.fenced || !same) {
                Alloc v = Upload(std::max<uint64_t>(bytes, 16), 16);
                if (v.res != vertex_chunk_) {
                    static bool logged = false;
                    if (!std::exchange(logged, true)) LOGR("D3D12: vertex data past its upload chunk reads as zero");
                } else if (a.fenced) {
                    kept = {sf.data, first, end, upload_epoch_, v.offset};
                }
                if (bytes) std::memcpy(v.cpu, sf.data + (first - sf.first), size_t(bytes));
                copied.emplace_back(key, uint32_t(v.offset - first));
            } else {
                copied.emplace_back(key, uint32_t(kept.offset - first));
            }
            it = copied.end() - 1;
        }
        c.address += it->second;
        fetch[k] = c;
    }
    return UploadConstants(fetch.data(), uint32_t(fetch.size() * sizeof(VertexFetchConstant)));
}

// float constants come big endian from the title's banks: swapped as they go up, skipped when unchanged
void D3D12Backend::BindConstants(const State& s, D3D12_GPU_VIRTUAL_ADDRESS fetch, DrawConstants& c, const Target* rt,
                                 uint32_t src_blend) {
    auto bind = [&](uint32_t root, const uint8_t* be, uint32_t bytes) {
        if (!const_gpu_[root] || std::memcmp(const_last_[root], be, bytes) != 0) {
            Alloc a = Upload(bytes, kCbAlign);
            for (uint32_t i = 0; i < bytes; i += 4) {
                uint32_t v = Be32(be + i);
                std::memcpy(a.cpu + i, &v, 4);
            }
            std::memcpy(const_last_[root], be, bytes);
            const_gpu_[root] = a.gpu;
            const_held_[root][0] = const_held_[root][1] = ~0ull;
        }
        if (Latch(binds_.roots[root], const_gpu_[root])) cl_->SetGraphicsRootConstantBufferView(root, const_gpu_[root]);
    };
    if (ext_) {
        float vsc[256][4];
        for (uint32_t i = 0; i < kConstBytes; i += 4) {
            uint32_t v = Be32(s.consts + i);
            std::memcpy(reinterpret_cast<uint8_t*>(vsc) + i, &v, 4);
        }
        ext_->Constants(vsc, c.ext, rt, src_blend);
        // back to the title's byte order, so one upload path serves both
        uint8_t be[kConstBytes];
        for (uint32_t i = 0; i < kConstBytes; i += 4) {
            uint32_t v;
            std::memcpy(&v, reinterpret_cast<uint8_t*>(vsc) + i, 4);
            v = __builtin_bswap32(v);
            std::memcpy(be + i, &v, 4);
        }
        bind(kRootVsConsts, be, kConstBytes);
        bind(kRootPsConsts, s.consts + kConstBytes, kConstBytes);
    } else {
        static const uint64_t kNone[2] = {};
        BindFloats(kRootVsConsts, s.consts, s.vs->info.constants);
        BindFloats(kRootPsConsts, s.consts + kConstBytes, s.ps ? s.ps->info.constants : kNone);
    }
    uint8_t flow[sizeof(FlowConstants)];
    std::memcpy(flow, s.bools, 32);
    std::memcpy(flow + 32, s.loops, 128);
    bind(kRootFlow, flow, sizeof(flow));
    cl_->SetGraphicsRootConstantBufferView(kRootDraw, UploadConstants(&c, sizeof(c)));
    cl_->SetGraphicsRootConstantBufferView(kRootFetch, fetch);
}

// a stage's float constants: only the blocks its shader reads are compared and swapped into the ring; an upload is
// kept while it holds every block a draw reads
void D3D12Backend::BindFloats(uint32_t root, const uint8_t* be, const uint64_t (&read)[2]) {
    constexpr uint32_t kBlock = 32;  // two constants, a bit of read
    uint64_t(&held)[2] = const_held_[root];
    bool same = const_gpu_[root] && !(read[0] & ~held[0]) && !(read[1] & ~held[1]);
    for (uint32_t w = 0; w < 2 && same; w++) {
        for (uint64_t m = read[w]; m && same; m &= m - 1) {
            uint32_t at = (w * 64 + uint32_t(std::countr_zero(m))) * kBlock;
            same = std::memcmp(const_last_[root] + at, be + at, kBlock) == 0;
        }
    }
    if (!same) {
        Alloc a = Upload(kConstBytes, kCbAlign);
        for (uint32_t w = 0; w < 2; w++) {
            for (uint64_t m = read[w]; m; m &= m - 1) {
                uint32_t at = (w * 64 + uint32_t(std::countr_zero(m))) * kBlock;
                for (uint32_t i = 0; i < kBlock; i += 4) {
                    uint32_t v = Be32(be + at + i);
                    std::memcpy(a.cpu + at + i, &v, 4);
                }
                std::memcpy(const_last_[root] + at, be + at, kBlock);
            }
        }
        held[0] = read[0];
        held[1] = read[1];
        const_gpu_[root] = a.gpu;
    }
    if (Latch(binds_.roots[root], const_gpu_[root])) cl_->SetGraphicsRootConstantBufferView(root, const_gpu_[root]);
}

// the texture tables of both stages and the vertex bytes; first, as running out of descriptors submits the list
void D3D12Backend::BindViews(const State& s, const ShaderInfo& vs, const ShaderInfo& ps) {
    D3D12_GPU_DESCRIPTOR_HANDLE vs_samplers;
    D3D12_GPU_DESCRIPTOR_HANDLE ps_samplers;
    uint32_t vs_views = BindTextures(s, vs, ShaderStage::Vertex, 1, kVsTextures, vs_samplers);
    uint32_t ps_views = BindTextures(s, ps, ShaderStage::Pixel, 0, kPsTextures, ps_samplers);
    const UploadChunks& ring = CurrentFrame().ring;
    const UploadChunk& chunk = ring.list[ring.at];
    vertex_chunk_ = chunk.res.Get();
    if (ring.at == 0) {
        uint32_t raw = kPsTextures + uint32_t(frame_ % kFrames);
        dev_->CopyDescriptorsSimple(1, ViewCpu(vs_views), CopyView(raw), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    } else {
        D3D12_SHADER_RESOURCE_VIEW_DESC raw = RawView(chunk);
        dev_->CreateShaderResourceView(vertex_chunk_, &raw, ViewCpu(vs_views));
    }
    if (Latch(binds_.roots[kRootVsViews], ViewGuest(vs_views).ptr)) {
        cl_->SetGraphicsRootDescriptorTable(kRootVsViews, ViewGuest(vs_views));
    }
    if (Latch(binds_.roots[kRootPsViews], ViewGuest(ps_views).ptr)) {
        cl_->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(ps_views));
    }
    if (Latch(binds_.roots[kRootVsSamplers], vs_samplers.ptr)) {
        cl_->SetGraphicsRootDescriptorTable(kRootVsSamplers, vs_samplers);
    }
    if (Latch(binds_.roots[kRootPsSamplers], ps_samplers.ptr)) {
        cl_->SetGraphicsRootDescriptorTable(kRootPsSamplers, ps_samplers);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE heap = view_heap_->GetGPUDescriptorHandleForHeapStart();
    if (dev5_ && Latch(binds_.roots[kRootHeap], heap.ptr)) cl_->SetGraphicsRootDescriptorTable(kRootHeap, heap);
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyType(D3D12_PRIMITIVE_TOPOLOGY topo) {
    if (topo == D3D_PRIMITIVE_TOPOLOGY_POINTLIST) return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    if (topo == D3D_PRIMITIVE_TOPOLOGY_LINELIST || topo == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP) {
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    }
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
}

// the targets a draw renders to, the extension's choice if it takes over the binding
bool D3D12Backend::BindDrawTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b, bool motion,
                                   bool albedo) {
    PipelineKey unbound = k;
    if (!BindTargets(s, ps, k, b, motion, albedo)) return false;
    if (!ext_ || !ext_->Bound(*this, s, b.rt, b.ds)) return true;
    k = unbound;
    return BindTargets(s, ps, k, b, motion, albedo);
}

// the key's states, its primitive type and strip cut
void D3D12Backend::FinishKey(const State& s, D3D12_PRIMITIVE_TOPOLOGY topo, PipelineKey& k) const {
    FillKeyStates(s, k);
    if (!k.ds_format) k.depth_control = 0;
    k.topology = TopologyType(topo);
    bool strip = topo == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP || topo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    // PA_SU_SC_MODE_CNTL multi_prim_ib_ena: strips restart at an all ones index
    if (strip && Bits(s.Reg(kPaSuScModeCntl), 21, 1)) k.strip_cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
}

void D3D12Backend::Draw(const State& s, const DrawArgs& a) {
    if (!s.vs || !s.consts || !s.fetch || !a.count) return;
    // a cull of both faces draws nothing
    if (Bits(s.Reg(kPaSuScModeCntl), 0, 2) == 3) return;
    if (cap_) CapStep(ColorTarget(s, 0, TargetHeight(s)));
    // EndDraw on every way out
    struct DrawScope {
        Extension* ext;
        ~DrawScope() {
            if (ext) ext->EndDraw();
        }
    } scope{ext_};
    if (ext_) ext_->BeginDraw(s);
    ShaderOptions vs_opt;
    std::copy(std::begin(s.link.export_map), std::end(s.link.export_map), vs_opt.export_map);
    ShaderOptions ps_opt;
    ps_opt.vpos_reg = s.link.vpos_reg;
    ps_opt.alpha_test = Bits(s.Reg(kRbColorControl), 3, 1) && Bits(s.Reg(kRbColorControl), 0, 3) != 7;
    if (ext_) {
        TexFlags(s, s.vs->info, ShaderStage::Vertex, vs_opt.tex_flags);
        if (s.ps) TexFlags(s, s.ps->info, ShaderStage::Pixel, ps_opt.tex_flags);
    }
    std::fill(std::begin(sun_), std::end(sun_), nullptr);
    bool sun = s.ps && SunCascade(s, s.ps->info, ps_opt);
    std::fill(std::begin(ray_scenes_), std::end(ray_scenes_), 0);
    bool traced = s.ps && RayShadows(s, s.ps->info, ps_opt);
    bool ocean = s.ps && !sun && !traced && OceanFlags(s, s.ps->info, ps_opt);
    fog_view_ = FogFlags(s, ps_opt) ? fog_[0].Get() : nullptr;
    // the caustics take their own view and texture flag, so shadowed water takes them too
    caustics_under_ = false;
    bool caustics = s.ps && CausticsFlags(s, s.ps->info, ps_opt);
    caustics_view_ = caustics ? caustics_.Get() : nullptr;
    bool blur = s.ps && BlurFlags(s, s.ps->info, ps_opt);
    Variant* vs = VariantFor(s.vs, vs_opt);
    // no pixel shader: a depth only draw
    Variant* ps = s.ps ? VariantFor(s.ps, ps_opt) : nullptr;
    if (!vs->info.fetches.empty() && !a.streams) return;
    static const ShaderInfo kNoPixelShader;
    const ShaderInfo& ps_info = ps ? ps->info : kNoPixelShader;
    // the draw's vertices land in the chunk its vertex view covers
    RingRoom(kDrawUploads, 16);
    BindViews(s, vs->info, ps_info);

    PipelineKey k;
    Bound bound;
    PipelineKey unbound = k;
    bool motion = MotionWanted(s, ps_info);
    if (cap_ && motion_.active && !motion) std::fprintf(cap_, "     motion: none, blended or no depth write\n");
    bool albedo = AlbedoWanted(s, ps_info);
    if (!BindDrawTargets(s, ps_info, k, bound, motion, albedo)) return;
    if (bound.motion) {
        vs_opt.motion = true;
        ps_opt.motion = true;
    }
    if (bound.albedo) AlbedoFlags(s, ps_info, ps_opt);
    if (bound.motion || bound.albedo) {
        vs = VariantFor(s.vs, vs_opt);
        ps = VariantFor(s.ps, ps_opt);
    }
    // what the renderer adds to the console's draw, which the draw goes without until its shaders and pipeline are made
    auto flagged = [](const ShaderOptions& o) {
        return std::any_of(std::begin(o.tex_flags), std::end(o.tex_flags), [](uint8_t f) { return f != 0; });
    };
    bool extras = bound.motion || bound.albedo || flagged(vs_opt) || flagged(ps_opt);
    bool extras_later = extras && Async();
    // only the variants drawn with are compiled
    bool wait = !Skips();
    vs = Compiled(vs, wait && !extras_later);
    ps = ps ? Compiled(ps, wait && !extras_later) : nullptr;
    bool ready = vs && (!s.ps || ps);
    if (!ready && !extras_later) {
        LeftOut();
        return;
    }
    if (ready) {
        k.vs = vs->key;
        k.ps = ps ? ps->key : 0;
    }
    D3D12_PRIMITIVE_TOPOLOGY topo;
    uint32_t count = 0;
    uint32_t min = 0;
    uint32_t max = 0;
    if (a.fences != draw_fences_) {
        draw_fences_ = a.fences;
        upload_epoch_++;
    }
    if (!UploadIndices(a, topo, count, min, max)) return;
    FinishKey(s, topo, k);
    CasterDraw caster;
    uint32_t caster_vertices = CasterVertices(s, a, k, topo, count, bound, ps_opt.alpha_test, caster);
    k.stream_out = caster.stream;
    extras_later = extras_later || (caster_vertices && Async());
    // the console's own draw meanwhile, whose variants the shader archive built and whose pipeline it drew with before
    if (extras_later && (!ready || !PipelineReady(k, *vs, ps))) {
        k = unbound;
        if (!BindDrawTargets(s, ps_info, k, bound, false, false)) return;
        vs_opt.motion = false;
        ps_opt.motion = false;
        std::fill(std::begin(vs_opt.tex_flags), std::end(vs_opt.tex_flags), uint8_t(0));
        std::fill(std::begin(ps_opt.tex_flags), std::end(ps_opt.tex_flags), uint8_t(0));
        vs = Compiled(VariantFor(s.vs, vs_opt), wait);
        ps = s.ps ? Compiled(VariantFor(s.ps, ps_opt), wait) : nullptr;
        if (!vs || (s.ps && !ps)) {
            LeftOut();
            return;
        }
        k.vs = vs->key;
        k.ps = ps ? ps->key : 0;
        FinishKey(s, topo, k);
        caster = {};
        caster_vertices = 0;
    }
    ID3D12PipelineState* depth_pass = s.ps ? EnsureDepthPass(s, ps_opt, *vs, k) : nullptr;
    ID3D12PipelineState* caustics_pass = caustics_under_ ? EnsureCausticsPass(s, ps_opt, *vs, k) : nullptr;
    if (PipelinesLater() && !PipelineReady(k, *vs, ps)) {
        LeftOut();
        return;
    }
    ID3D12PipelineState* pso = EnsurePipeline(k, *vs, ps);
    if (!pso) return;
    g_perf.draws++;

    DrawConstants c;
    FillDrawConstants(s, bound, c);
    // the console's offset is in depth units, D3D12's constant bias on float depth scales with the depth
    if (Bits(k.su_mode, 11, 2)) c.ndc_offset[2] += s.RegF(kPaSuPolyOffsetFrontScale + 1);
    if (sun) SunConstants(sun_pick_, c.ext);
    if (traced) std::copy(std::begin(ray_spread_), std::end(ray_spread_), c.ext);
    if (ocean) {
        c.ext[0] = ocean_.amount;
        c.ext[1] = ocean_.pivot;
    }
    if (blur) c.ext[0] = blur_scale_;
    // the source factor of colour 0, 1 without blending
    uint32_t b0 = k.blend[0];
    uint32_t src_blend = (b0 & 0x1FFF1FFF) != 0x00010001 ? Bits(b0, 0, 5) : 1;
    BindConstants(s, UploadStreams(a, vs->info, min, max), c, bound.rt, src_blend);
    if (bound.motion) BindMotion(s, a, vs->info);
    D3D12_VIEWPORT vp{0, 0, std::ceil(bound.w * bound.scale), std::ceil(bound.h * bound.scale), 0, 1};
    D3D12_RECT sc = HostRect(GuestScissor(s, bound.w, bound.h), bound.scale);
    if (Latch(binds_.viewport, vp)) cl_->RSSetViewports(1, &vp);
    if (Latch(binds_.scissor, sc)) cl_->RSSetScissorRects(1, &sc);
    float blend[4];
    for (uint32_t i = 0; i < 4; i++) blend[i] = s.RegF(kRbBlendRed + i);
    if (Latch(binds_.blend, blend)) cl_->OMSetBlendFactor(blend);
    uint32_t stencil_ref = Bits(s.Reg(kRbStencilRefMask), 0, 8);
    if (Latch(binds_.stencil_ref, stencil_ref)) cl_->OMSetStencilRef(stencil_ref);
    if (Latch(binds_.pso, pso)) cl_->SetPipelineState(pso);
    if (Latch(binds_.topology, topo)) cl_->IASetPrimitiveTopology(topo);
    if (bound.ds && ShadowWidth(bound.ds->width)) {
        KeepShadowTarget(*bound.ds);
        if (bound.rt) KeepShadowTarget(*bound.rt);
    }
    if (depth_pass) {
        cl_->SetPipelineState(depth_pass);
        cl_->DrawIndexedInstanced(count, 1, 0, a.base_vertex, 0);
        cl_->SetPipelineState(pso);
    }
    if (caustics_pass) {
        cl_->SetPipelineState(caustics_pass);
        cl_->DrawIndexedInstanced(count, 1, 0, a.base_vertex, 0);
        cl_->SetPipelineState(pso);
    }
    if (caster_vertices) StreamOutCasters(caster, c);
    cl_->DrawIndexedInstanced(count, 1, 0, a.base_vertex, 0);
    if (caster_vertices) cl_->SOSetTargets(0, 1, nullptr);
    binds_.valid = true;
    if (cap_) {
        uint32_t rt = bound.rt ? bound.rt->surface.base : 0;
        uint32_t ds = bound.ds ? bound.ds->surface.base : 0;
        std::fprintf(cap_, "%04u draw prim %u count %u into %ux%u rt %u ds %u vs %016llx ps %016llx\n", cap_i_++,
                     a.prim, count, bound.w, bound.h, rt, ds, static_cast<unsigned long long>(k.vs),
                     static_cast<unsigned long long>(k.ps));
        const Rect& p = s.predicated;
        std::fprintf(cap_, "     scissor %ld,%ld,%ld,%ld tiles %d,%d,%d,%d\n", sc.left, sc.top, sc.right, sc.bottom, p.x1,
                     p.y1, p.x2, p.y2);
        std::fprintf(cap_, "     su mode %04x blend %08x\n", s.Reg(kPaSuScModeCntl) & 0xFFFF, s.Reg(kRbBlendControl0));
        if (gi_.mode) CapIllumination(s, k, bound, caster);
        CapTextures(s, ps_info);
    }
}

// F3: what a camera pass draw gave global illumination
void D3D12Backend::CapIllumination(const State& s, const PipelineKey& k, const Bound& b, const CasterDraw& caster) {
    const char* albedo = b.albedo ? (k.albedo == kAlbedoClear ? "cleared" : "written") : "none";
    if (caster.view) {
        const char* kind = caster.alpha ? "alpha tested" : "opaque";
        std::fprintf(cap_, "     illumination: albedo %s, scene %s, %u records from %u\n", albedo, kind, caster.count,
                     caster.info[0]);
        return;
    }
    int first = s.ps ? Host(s.ps).first_fetch.reg : -1;
    std::fprintf(cap_, "     illumination: albedo %s, scene none (capture %u, z write %u, blend %08x, coverage %u, "
                 "first fetch %d)\n", albedo, gi_.capture ? 1u : 0u, Bits(k.depth_control, 2, 1), k.blend[0],
                 Bits(k.color_control, 4, 1), first);
}

// D3D Clear, within the scissor: a whole target clear also clears the targets its EDRAM range holds
void D3D12Backend::Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
                         const Rect* rect) {
    if (flags & kClearOcclusion) {
        if (rect) Occlusion(s, UnpackOcclusion(color, z, stencil, *rect));
        return;
    }
    if (flags & kClearOcclusionScene) {
        BeginRayScene(s);
        return;
    }
    if (flags & kClearIlluminationScene) {
        BeginIllumination(s);
        return;
    }
    if (flags & kClearIlluminationWorld) {
        std::copy(color, color + 3, gi_.ambient);
        gi_.capture = false;
        return;
    }
    if (flags & (kClearIlluminationUnlit | kClearIlluminationLit)) {
        if (gi_.mode) gi_.mode = (flags & kClearIlluminationUnlit) ? kAlbedoClear : kAlbedoWrite;
        return;
    }
    if (flags & kClearIllumination) {
        if (rect) Illumination(s, UnpackOcclusion(color, z, stencil, *rect));
        return;
    }
    if (flags & kClearFog) {
        if (rect) VolumetricFog(s, UnpackOcclusion(color, z, stencil, *rect));
        return;
    }
    if (flags & kClearFogEnd) {
        fog_near_ = false;
        return;
    }
    if (flags & kClearClouds) {
        if (rect) VolumetricClouds(s, UnpackOcclusion(color, z, stencil, *rect));
        return;
    }
    if (flags & kClearCaustics) {
        if (rect) Caustics(s, UnpackOcclusion(color, z, stencil, *rect));
        return;
    }
    if (flags & (kClearCausticsWater | kClearCausticsDry)) {
        caustics_water_ = (flags & kClearCausticsWater) != 0;
        return;
    }
    if (flags & (kClearFogMap | kClearFogMapEnd)) {
        fog_map_ = (flags & kClearFogMap) != 0;
        return;
    }
    if (flags & (kClearBlur | kClearBlurEnd)) {
        blur_ = (flags & kClearBlur) != 0;
        return;
    }
    if (flags & kClearMotionBegin) {
        BeginMotion(s);
        return;
    }
    if (flags & (kClearMotionPause | kClearMotionResume)) {
        motion_.still = motion_.open && (flags & kClearMotionPause);
        if (cap_) std::fprintf(cap_, "motion %s\n", motion_.still ? "held still" : "resumed");
        return;
    }
    if (flags & kClearSceneBegin) {
        BeginScene();
        return;
    }
    if (flags & kClearSceneEnd) {
        EndMotion(s);
        EndScene();
        return;
    }
    if (flags & kClearHudBegin) {
        KeepHudless(s);
        return;
    }
    g_perf.clears++;
    uint32_t height = TargetHeight(s);
    uint32_t width = TargetWidth(s);
    Rect r = GuestScissor(s, width, height);
    if (rect) {
        r = {std::max(r.x1, rect->x1), std::max(r.y1, rect->y1), std::min(r.x2, rect->x2), std::min(r.y2, rect->y2)};
    }
    if (r.x1 >= r.x2 || r.y1 >= r.y2) return;
    bool whole = r.x1 == 0 && r.y1 == 0 && r.x2 == int32_t(width) && r.y2 == int32_t(height);
    auto clear = [&](Target* t, uint32_t which) {
        if (!t) return;
        D3D12_RECT host = HostRect(r, t->scale);
        ClearTarget(*t, which, color, z, uint8_t(stencil), whole ? nullptr : &host, whole ? 0 : 1);
        if (whole) ClearSpan(*t, which, color, z, uint8_t(stencil));
    };
    for (uint32_t i = 0; i < 4; i++) {
        if (!(flags >> i & 1)) continue;
        Surface sf = ColorSurface(s, i);
        uint64_t key = 0;
        if (!TargetKeyOf(sf, false, width, key)) continue;
        if (targets_.count(key)) {
            clear(ColorTarget(s, i, height), 1u << i);
            continue;
        }
        // nothing drew it yet: made in the clear colour at its first use
        std::copy(color, color + 4, pending_clears_[key].begin());
        Target span;
        span.surface = sf;
        span.width = width;
        span.height = height;
        if (whole) ClearSpan(span, 1u << i, color, z, uint8_t(stencil));
    }
    if (flags & (kClearZ | kClearStencil)) {
        Target* ds = DepthTarget(s, height);
        clear(ds, flags & (kClearZ | kClearStencil));
        if (flags & kClearZ) DropCasters(ds);
    }
}

// Ambient occlusion

// multiplies occlusion from the bound depth into the bound colour target
void D3D12Backend::Occlusion(const State& s, const OcclusionArgs& a) {
    bool traced = std::exchange(ray_capture_, false);
    // global illumination keeps capturing to its world's end
    if (!gi_.mode) gi_.capture = false;
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!rt || !ds || rt->w != ds->w || rt->h != ds->h || rt->samples != ds->samples) return;
    if (!EnsureOcclusionTargets(rt->w, rt->h)) return;
    Bound b{TargetWidth(s), height, rt->scale};
    DrawConstants d;
    FillDrawConstants(s, b, d);
    D3D12_RECT rect = HostRect(GuestScissor(s, b.w, b.h), b.scale);
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    float c[kAoConstants];
    OcclusionConstants(a, d, rect, rt->w, rt->h, c);
    // RTAO without inline ray tracing is GTAO
    D3D12_GPU_VIRTUAL_ADDRESS scene = traced ? BuildRayScene(a) : 0;
    const char* entry = a.method == kAoSsao ? "occlusion" : "gtao";
    if (scene) entry = "rtao";
    AoPass raw{.entry = entry, .rtv = Rtv(kAoRtv), .scene = scene};
    AoPass across{.entry = "occlusion_blur", .rtv = Rtv(kAoRtv + 1), .src = ao_[0].Get(), .step_x = 1};
    AoPass down{.entry = "occlusion_apply", .out = rt->fmt, .samples = rt->samples, .blend = true, .rtv = Rtv(rt->view),
                .src = ao_[1].Get(), .step_y = 1};
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(ao_[0].Get(), ao_state_[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
    bool ok = OcclusionPass(raw, *ds, c, rect);
    Transition(ao_[0].Get(), ao_state_[0], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(ao_[1].Get(), ao_state_[1], D3D12_RESOURCE_STATE_RENDER_TARGET);
    ok = ok && OcclusionPass(across, *ds, c, rect);
    Transition(ao_[1].Get(), ao_state_[1], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (ok) OcclusionPass(down, *ds, c, rect);
    Unbind();
}

bool D3D12Backend::EnsureOcclusionTargets(uint32_t w, uint32_t h) {
    if (ao_[kAoTargets - 1] && ao_w_ == w && ao_h_ == h) return true;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kAoFormat, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ao_w_ = ao_h_ = 0;
    for (int i = 0; i < kAoTargets; i++) {
        if (ao_[i]) Release(std::move(ao_[i]));
        ao_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, ao_state_[i], nullptr,
                                                   IID_PPV_ARGS(&ao_[i]));
        if (FAILED(hr)) {
            LOGE("D3D12: no %ux%u ambient occlusion target", w, h);
            return false;
        }
        dev_->CreateRenderTargetView(ao_[i].Get(), nullptr, Rtv(kAoRtv + i));
    }
    ao_w_ = w;
    ao_h_ = h;
    return true;
}

ID3D12PipelineState* D3D12Backend::EnsureOcclusionPipeline(const AoPass& p, bool ms_depth) {
    bool rt = p.scene != 0;
    uint64_t seed = uint64_t(p.out) | uint64_t(p.samples) << 8 | uint64_t(p.blend) << 16 | uint64_t(ms_depth) << 17;
    seed |= uint64_t(p.rgb) << 18 | uint64_t(p.lighten) << 19;
    auto& pso = ao_pipelines_[Hash64(p.entry, std::strlen(p.entry), seed)];
    if (pso) return pso.Get();
    std::string src = std::string(ms_depth ? "#define MS 1\n" : "") + (rt ? "#define RT 1\n" : "") + kViewHlsl;
    if (p.gi) src += std::string(kGiViewsHlsl) + fcip::kCasterHitHlsl + kGiHlsl;
    else if (p.fog) src += kFogHlsl;
    else if (p.clouds) src += kCloudHlsl;
    else if (p.caustics) src += std::string(fcip::kCausticsFadeHlsl) + kCausticsHlsl;
    else if (rt) src += std::string(kRtaoViewsHlsl) + fcip::kCasterHitHlsl + kAoHlsl;
    else src += kAoHlsl;
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    std::string entry = std::string("#define ") + p.entry + " main\n";
    if (!CompileHlsl("#define vs main\n" + src, L"vs_6_0", vs)) return nullptr;
    if (!CompileHlsl(entry + src, rt || p.gi ? L"ps_6_5" : L"ps_6_0", ps)) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs.data(), vs.size()};
    d.PS = {ps.data(), ps.size()};
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (p.blend) OcclusionBlend(b);
    if (p.lighten) CausticsBlend(b);
    // a UNORM target clamps a blend's source to 0, so light taken away is written whole
    if (p.rgb) b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN |
                                         D3D12_COLOR_WRITE_ENABLE_BLUE;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = p.out;
    d.SampleDesc.Count = p.samples;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

// one triangle over the whole target, drawn within rect
bool D3D12Backend::OcclusionPass(const AoPass& p, Target& depth, float c[kAoConstants], const D3D12_RECT& rect) {
    ID3D12PipelineState* pso = EnsureOcclusionPipeline(p, depth.samples > 1);
    if (!pso) return false;
    c[18] = p.step_x;
    c[19] = p.step_y;
    uint32_t views = AllocViews(kPsTextures);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    v.ViewDimension = depth.samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(depth.res.Get(), &v, ViewCpu(views));
    ShaderView(p.src, p.src_format, views + 1);
    uint32_t used = 2;
    if (p.scene) {
        D3D12_SHADER_RESOURCE_VIEW_DESC r{};
        r.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        r.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        r.RaytracingAccelerationStructure.Location = p.scene;
        dev_->CreateShaderResourceView(nullptr, &r, ViewCpu(views + used++));
    }
    if (p.scene && !p.gi) {
        // kRtaoViewsHlsl's, the alpha tests reading the heap
        CasterViews(views + used);
        used += 2;
        cl_->SetGraphicsRootDescriptorTable(kRootHeap, view_heap_->GetGPUDescriptorHandleForHeapStart());
    }
    if (p.gi) {
        // kGiViewsHlsl's: the albedo, the scene's colour, the casters and their records
        if (!p.scene) NullViews(views + used++, 1);
        TargetView(gi_.albedo.Get(), kAlbedoFormat, gi_.samples, views + used++);
        TargetView(p.colour, p.colour_format, 1, views + used++);
        CasterViews(views + used);
        used += 2;
        if (p.sun) SunMapView(*p.sun, ViewCpu(views + used));
        else NullViews(views + used, 1);
        used++;
        if (fog_near_) ShaderView(fog_[0].Get(), kGiFormat, views + used);
        else NullViews(views + used, 1);
        used++;
        D3D12_GPU_DESCRIPTOR_HANDLE heap = view_heap_->GetGPUDescriptorHandleForHeapStart();
        cl_->SetGraphicsRootDescriptorTable(kRootHeap, heap);
    }
    if (p.fog || p.caustics) {
        if (p.sun) SunMapView(*p.sun, ViewCpu(views + used));
        else NullViews(views + used, 1);
        used++;
        if (p.shade) ShaderView(p.shade, DXGI_FORMAT_R32_FLOAT, views + used);
        else NullViews(views + used, 1);
        used++;
    }
    NullViews(views + used, kPsTextures - used);
    cl_->OMSetRenderTargets(1, &p.rtv, FALSE, nullptr);
    uint32_t shift = p.half ? 1 : 0;
    D3D12_VIEWPORT vp{0, 0, float((depth.w + shift) >> shift), float((depth.h + shift) >> shift), 0, 1};
    D3D12_RECT scissor{rect.left >> shift, rect.top >> shift, (rect.right + LONG(shift)) >> shift,
                       (rect.bottom + LONG(shift)) >> shift};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &scissor);
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(kRootFlow, UploadConstants(c, kAoConstants * sizeof(float)));
    cl_->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(3, 1, 0, 0);
    return true;
}

// Volumetric fog

// fog marched through its own sun map, blended over the bound colour target
void D3D12Backend::VolumetricFog(const State& s, const OcclusionArgs& a) {
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!rt || !ds || rt->w != ds->w || rt->h != ds->h || rt->samples != ds->samples) return;
    if (!EnsureFogTargets(rt->w, rt->h)) return;
    Bound b{TargetWidth(s), height, rt->scale};
    DrawConstants d;
    FillDrawConstants(s, b, d);
    D3D12_RECT rect = HostRect(GuestScissor(s, b.w, b.h), b.scale);
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    FogView view = FogViewAt(a.method);
    fcip::SunMaps maps = fcip::SunMapsDrawn();
    Resolved* sun = view.shadowed && maps.fog_base ? SunMap(maps.fog_base) : nullptr;
    ID3D12Resource* shade = view.shaded ? ShadeTexture() : nullptr;
    float c[kAoConstants];
    OcclusionConstants(a, d, rect, rt->w, rt->h, c);
    c[16] = sun ? 1.0f : 0.0f;
    c[17] = shade ? 1.0f : 0.0f;
    std::copy(std::begin(view.sun), std::end(view.sun), c + 32);
    std::copy(std::begin(view.height), std::end(view.height), c + 48);
    std::copy(std::begin(view.sun_colour), std::end(view.sun_colour), c + 52);
    std::copy(std::begin(view.terrain), std::end(view.terrain), c + 56);
    std::memcpy(c + kFogIndoorConstants, &view.indoors, sizeof(view.indoors));
    AoPass march{.entry = "fog_march", .out = kGiFormat, .rtv = Rtv(kFogRtv + 1), .fog = true, .sun = sun,
                 .shade = shade, .half = true};
    AoPass across{.entry = "fog_blur", .out = kGiFormat, .rtv = Rtv(kFogRtv + 2), .src = fog_[1].Get(), .step_x = 1,
                  .src_format = kGiFormat, .fog = true, .half = true};
    AoPass down{.entry = "fog_blur", .out = kGiFormat, .rtv = Rtv(kFogRtv + 1), .src = fog_[2].Get(), .step_y = 1,
                .src_format = kGiFormat, .fog = true, .half = true};
    AoPass medium{.entry = "fog_medium", .out = kGiFormat, .rtv = Rtv(kFogRtv), .src = fog_[1].Get(),
                  .src_format = kGiFormat, .fog = true};
    AoPass apply{.entry = "fog_apply", .out = rt->fmt, .samples = rt->samples, .blend = true, .rtv = Rtv(rt->view),
                 .src = fog_[0].Get(), .src_format = kGiFormat, .fog = true};
    // each pass draws into fog_[i], then leaves it for the next to read
    auto into = [&](const AoPass& p, int i) {
        Transition(fog_[i].Get(), fog_state_[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
        bool drawn = OcclusionPass(p, *ds, c, rect);
        Transition(fog_[i].Get(), fog_state_[i], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        return drawn;
    };
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    bool ok = into(march, 1) && into(across, 2) && into(down, 1) && into(medium, 0);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ok = ok && OcclusionPass(apply, *ds, c, rect);
    fog_near_ = ok;
    fog_rt_key_ = MapKey(*rt);
    Unbind();
}

// a draw into the fog's target past its pass takes the fog in its pixel shader, its views short of fcip::kFogSlot
bool D3D12Backend::FogFlags(const State& s, ShaderOptions& opt) {
    if (!fog_near_ || !s.ps || !(s.ps->info.exports & 1) || s.ps->info.textures.size() > fcip::kFogSlot) return false;
    Target* rt = ColorTarget(s, 0, TargetHeight(s));
    if (!rt || MapKey(*rt) != fog_rt_key_) return false;
    opt.tex_flags[fcip::kFogOut] = FogMode(s.Reg(kRbBlendControl0));
    return true;
}

// the terrain shade, uploaded when a new one was published; null before the first
ID3D12Resource* D3D12Backend::ShadeTexture() {
    gpu::TerrainShade shade;
    uint32_t generation = gpu::TerrainShadeSince(shade_generation_, shade);
    if (generation == shade_generation_) return shade_.Get();
    shade_generation_ = generation;
    if (shade.heights.size() != size_t(shade.side) * shade.side || !shade.side) return shade_.Get();
    if (!shade_ || shade_->GetDesc().Width != shade.side) {
        if (shade_) Release(std::move(shade_));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = TextureDesc(DXGI_FORMAT_R32_FLOAT, shade.side, shade.side);
        shade_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
        HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, shade_state_, nullptr,
                                                   IID_PPV_ARGS(&shade_));
        if (FAILED(hr)) {
            LOGE("D3D12: no %ux%u terrain shade", shade.side, shade.side);
            return nullptr;
        }
    }
    std::vector<uint8_t> rows(shade.heights.size() * sizeof(float));
    std::memcpy(rows.data(), shade.heights.data(), rows.size());
    Transition(shade_.Get(), shade_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    UploadRows(shade_.Get(), 0, rows, shade.side * sizeof(float));
    Transition(shade_.Get(), shade_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return shade_.Get();
}

bool D3D12Backend::EnsureFogTargets(uint32_t w, uint32_t h) {
    if (fog_[kFogTargets - 1] && fog_w_ == w && fog_h_ == h) return true;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    fog_w_ = fog_h_ = 0;
    for (int i = 0; i < kFogTargets; i++) {
        // the medium at full size, the march and its blur at half
        uint32_t shift = i == 0 ? 0 : 1;
        D3D12_RESOURCE_DESC d = TextureDesc(kGiFormat, (w + shift) >> shift, (h + shift) >> shift);
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (fog_[i]) Release(std::move(fog_[i]));
        fog_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, fog_state_[i], nullptr,
                                                   IID_PPV_ARGS(&fog_[i]));
        if (FAILED(hr)) {
            LOGE("D3D12: no %ux%u volumetric fog target", w, h);
            return false;
        }
        dev_->CreateRenderTargetView(fog_[i].Get(), nullptr, Rtv(kFogRtv + i));
    }
    fog_w_ = w;
    fog_h_ = h;
    return true;
}

// Volumetric clouds

// clouds marched at half size, then blended into the bound colour target where its depth holds only sky
void D3D12Backend::VolumetricClouds(const State& s, const OcclusionArgs& a) {
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!rt || !ds || rt->w != ds->w || rt->h != ds->h || rt->samples != ds->samples) return;
    uint32_t w = (rt->w + 1) / 2;
    uint32_t h = (rt->h + 1) / 2;
    if (!EnsureCloudTarget(w, h)) return;
    Bound b{TargetWidth(s), height, rt->scale};
    DrawConstants d;
    FillDrawConstants(s, b, d);
    D3D12_RECT rect = HostRect(GuestScissor(s, b.w, b.h), b.scale);
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    CloudView view = CloudViewAt(a.method);
    float c[kAoConstants];
    OcclusionConstants(a, d, rect, rt->w, rt->h, c);
    c[16] = float(w);
    c[17] = float(h);
    std::copy(std::begin(view.to_world), std::end(view.to_world), c + 32);
    std::copy(std::begin(view.sun), std::end(view.sun), c + 44);
    std::copy(std::begin(view.sky), std::end(view.sky), c + 48);
    std::copy(std::begin(view.sun_colour), std::end(view.sun_colour), c + 52);
    std::copy(std::begin(view.weather), std::end(view.weather), c + 56);
    AoPass march{.entry = "cloud_march", .out = kGiFormat, .rtv = Rtv(kCloudRtv), .clouds = true, .half = true};
    AoPass apply{.entry = "cloud_apply", .out = rt->fmt, .samples = rt->samples, .blend = true, .rtv = Rtv(rt->view),
                 .src = clouds_.Get(), .src_format = kGiFormat, .clouds = true};
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(clouds_.Get(), clouds_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
    bool ok = OcclusionPass(march, *ds, c, rect);
    Transition(clouds_.Get(), clouds_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (ok) OcclusionPass(apply, *ds, c, rect);
    Unbind();
}

// never shrinks: the water's reflections and the camera's pass take turns each frame
bool D3D12Backend::EnsureCloudTarget(uint32_t w, uint32_t h) {
    if (clouds_ && clouds_w_ >= w && clouds_h_ >= h) return true;
    w = std::max(w, clouds_w_);
    h = std::max(h, clouds_h_);
    if (clouds_) Release(std::move(clouds_));
    clouds_w_ = clouds_h_ = 0;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kGiFormat, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    clouds_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, clouds_state_, nullptr,
                                               IID_PPV_ARGS(&clouds_));
    if (FAILED(hr)) {
        LOGE("D3D12: no %ux%u volumetric clouds target", w, h);
        return false;
    }
    dev_->CreateRenderTargetView(clouds_.Get(), nullptr, Rtv(kCloudRtv));
    clouds_w_ = w;
    clouds_h_ = h;
    return true;
}

// Caustics

// the caustics' light over what the camera's pass drew so far, which the water's draws take; under the sea it goes
// straight into the bound colour target
void D3D12Backend::Caustics(const State& s, const OcclusionArgs& a) {
    caustics_lit_ = false;
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!rt || !ds || rt->w != ds->w || rt->h != ds->h || rt->samples != ds->samples) return;
    CausticsView view = CausticsViewAt(a.method);
    if (!view.under && !EnsureCausticsTarget(rt->w, rt->h)) return;
    Bound b{TargetWidth(s), height, rt->scale};
    DrawConstants d;
    FillDrawConstants(s, b, d);
    D3D12_RECT rect = HostRect(GuestScissor(s, b.w, b.h), b.scale);
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    Resolved* sun = view.light.shadowed ? SunMap(fcip::SunMapsDrawn().far_base) : nullptr;
    float c[kAoConstants];
    OcclusionConstants(a, d, rect, rt->w, rt->h, c);
    c[16] = sun ? 1.0f : 0.0f;
    std::copy(std::begin(view.toward_sun), std::end(view.toward_sun), c + 20);
    std::copy(std::begin(view.light.sun), std::end(view.light.sun), c + 32);
    std::copy(std::begin(view.light.height), std::end(view.light.height), c + 48);
    std::copy(std::begin(view.light.sun_colour), std::end(view.light.sun_colour), c + 52);
    std::copy(std::begin(view.world_x), std::end(view.world_x), c + 56);
    std::copy(std::begin(view.world_y), std::end(view.world_y), c + 60);
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    if (view.under) {
        AoPass under{.entry = "caustics_under", .out = rt->fmt, .samples = rt->samples, .rtv = Rtv(rt->view),
                     .rgb = true, .sun = sun, .caustics = true, .lighten = true};
        Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        OcclusionPass(under, *ds, c, rect);
    } else {
        AoPass light{.entry = "caustics_light", .out = kCausticsFormat, .rtv = Rtv(kCausticsRtv), .sun = sun,
                     .caustics = true};
        Transition(caustics_.Get(), caustics_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        caustics_lit_ = OcclusionPass(light, *ds, c, rect);
        Transition(caustics_.Get(), caustics_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        caustics_rt_key_ = MapKey(*rt);
    }
    Unbind();
}

bool D3D12Backend::EnsureCausticsTarget(uint32_t w, uint32_t h) {
    if (caustics_ && caustics_w_ == w && caustics_h_ == h) return true;
    if (caustics_) Release(std::move(caustics_));
    caustics_w_ = caustics_h_ = 0;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kCausticsFormat, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    caustics_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, caustics_state_, nullptr,
                                               IID_PPV_ARGS(&caustics_));
    if (FAILED(hr)) {
        LOGE("D3D12: no %ux%u caustics target", w, h);
        return false;
    }
    dev_->CreateRenderTargetView(caustics_.Get(), nullptr, Rtv(kCausticsRtv));
    caustics_w_ = w;
    caustics_h_ = h;
    return true;
}

// Global illumination

// the camera pass's colour target: the world's draws stream into the scene and every draw writes its albedo beside it
void D3D12Backend::BeginIllumination(const State& s) {
    gi_.capture = ray_capture_;
    gi_.mode = 0;
    gi_.draws.clear();
    gi_.divided = 0;
    if (!divide_pso_) return;
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!rt || !ds || !EnsureIlluminationTargets(*rt)) return;
    Transition(gi_.albedo.Get(), gi_.albedo_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float none[4] = {};
    cl_->ClearRenderTargetView(Rtv(kAlbedoRtv), none, 0, nullptr);
    gi_.rt_key = MapKey(*rt);
    gi_.ds_key = MapKey(*ds);
    gi_.capture = true;
    gi_.mode = kAlbedoWrite;
}

// the scene's light traced from the bound depth, blurred across and down, and added into the bound colour target
void D3D12Backend::Illumination(const State& s, const OcclusionArgs& a) {
    bool open = gi_.mode != 0;
    gi_.capture = false;
    gi_.mode = 0;
    if (!open) return;
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!rt || !ds || MapKey(*rt) != gi_.rt_key || rt->w != ds->w || rt->h != ds->h) return;
    if (rt->samples != ds->samples || rt->samples != gi_.samples || rt->w != gi_.w || rt->h != gi_.h) return;
    Bound b{TargetWidth(s), height, rt->scale};
    DrawConstants d;
    FillDrawConstants(s, b, d);
    D3D12_RECT rect = HostRect(GuestScissor(s, b.w, b.h), b.scale);
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    DivideView(a);
    if (gi_.draws.empty() || !BuildCasterScene(gi_.draws, false, gi_.bottom, gi_.top)) return;
    ID3D12Resource* colour = Feedback(*rt);
    if (!colour) return;
    float c[kAoConstants];
    OcclusionConstants(a, d, rect, rt->w, rt->h, c);
    c[16] = kGiRadius;
    // an sRGB view or a float target reads linear colour
    bool encoded = rt->fmt == DXGI_FORMAT_R8G8B8A8_UNORM || rt->fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
    c[17] = encoded ? kGiGamma : 1.0f;
    std::copy(std::begin(gi_.ambient), std::end(gi_.ambient), c + 28);
    FogView view = FogViewAt(a.method);
    Resolved* sun = view.shadowed ? SunMap(fcip::SunMapsDrawn().far_base) : nullptr;
    c[31] = sun ? 1.0f : 0.0f;
    std::copy(std::begin(view.sun), std::end(view.sun), c + 32);
    std::copy(std::begin(view.sun_colour), std::end(view.sun_colour), c + 52);
    D3D12_GPU_VIRTUAL_ADDRESS scene = gi_.top->GetGPUVirtualAddress();
    AoPass trace{.entry = "gi_trace", .out = kGiFormat, .rtv = Rtv(kGiRtv), .scene = scene, .gi = true,
                 .colour = colour, .colour_format = rt->fmt, .sun = sun, .half = true};
    AoPass across{.entry = "gi_blur", .out = kGiFormat, .rtv = Rtv(kGiRtv + 1), .src = gi_.light[0].Get(),
                  .step_x = 1, .src_format = kGiFormat, .gi = true, .colour = colour, .colour_format = rt->fmt,
                  .half = true};
    AoPass down{.entry = "gi_apply", .out = rt->fmt, .samples = rt->samples, .rtv = Rtv(rt->view),
                .src = gi_.light[1].Get(), .step_y = 1, .src_format = kGiFormat, .rgb = true, .gi = true,
                .colour = colour, .colour_format = rt->fmt};
    Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(gi_.albedo.Get(), gi_.albedo_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(gi_.light[0].Get(), gi_.light_state[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
    bool ok = OcclusionPass(trace, *ds, c, rect);
    Transition(gi_.light[0].Get(), gi_.light_state[0], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(gi_.light[1].Get(), gi_.light_state[1], D3D12_RESOURCE_STATE_RENDER_TARGET);
    ok = ok && OcclusionPass(across, *ds, c, rect);
    Transition(gi_.light[1].Get(), gi_.light_state[1], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (ok) OcclusionPass(down, *ds, c, rect);
    Unbind();
    if (cap_) {
        char name[32];
        std::snprintf(name, sizeof(name), "%04u_albedo", cap_i_++);
        CapSave(gi_.albedo.Get(), gi_.albedo_state, kAlbedoFormat, gi_.samples, false, gi_.w, gi_.h, 1, name);
        std::snprintf(name, sizeof(name), "%04u_bounce", cap_i_++);
        CapSave(gi_.light[1].Get(), gi_.light_state[1], kGiFormat, 1, false, LightW(), LightH(), 1, name);
        // the share of rays reaching the sky, as grey
        std::snprintf(name, sizeof(name), "%04u_sky", cap_i_++);
        UINT alpha = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(3, 3, 3, 3);
        CapSave(gi_.light[1].Get(), gi_.light_state[1], kGiFormat, 1, false, LightW(), LightH(), 1, name, alpha);
        const float* amb = gi_.ambient;
        std::fprintf(cap_, "illumination: %zu draws in the scene, ambient %g %g %g\n", gi_.draws.size(), amb[0],
                     amb[1], amb[2]);
    }
}

// the albedo at the colour target's size and samples, the light at half its size
bool D3D12Backend::EnsureIlluminationTargets(const Target& rt) {
    if (gi_.albedo && gi_.w == rt.w && gi_.h == rt.h && gi_.samples == rt.samples) return true;
    gi_.w = 0;
    gi_.h = 0;
    gi_.samples = 0;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource>* res[3] = {&gi_.albedo, &gi_.light[0], &gi_.light[1]};
    D3D12_RESOURCE_STATES* state[3] = {&gi_.albedo_state, &gi_.light_state[0], &gi_.light_state[1]};
    for (uint32_t i = 0; i < 3; i++) {
        D3D12_RESOURCE_DESC d = TextureDesc(kAlbedoFormat, rt.w, rt.h);
        if (i) d = TextureDesc(kGiFormat, (rt.w + 1) / 2, (rt.h + 1) / 2);
        d.SampleDesc.Count = i ? 1 : rt.samples;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (*res[i]) Release(std::move(*res[i]));
        *state[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, *state[i], nullptr,
                                                 IID_PPV_ARGS(&*res[i])))) {
            LOGE("D3D12: no %ux%u global illumination target", rt.w, rt.h);
            return false;
        }
        dev_->CreateRenderTargetView(res[i]->Get(), nullptr, Rtv(kAlbedoRtv + i));
    }
    gi_.w = rt.w;
    gi_.h = rt.h;
    gi_.samples = rt.samples;
    return true;
}

// a draw writing its colour unblended over a tested depth while the camera pass keeps an albedo
bool D3D12Backend::AlbedoWanted(const State& s, const ShaderInfo& ps) const {
    if (!gi_.mode || !(ps.exports & 1) || !Bits(s.Reg(kRbColorMask), 0, 4)) return false;
    bool blended = (s.Reg(kRbBlendControl0) & 0x1FFF1FFF) != 0x00010001;
    return Bits(s.Reg(kRbDepthControl), 1, 1) && !blended;
}

// the pixel shader writes the albedo, from the first of its 2D colour textures it fetches
void D3D12Backend::AlbedoFlags(const State& s, const ShaderInfo& ps, ShaderOptions& opt) const {
    opt.tex_flags[fcip::kAlbedoOut] |= fcip::kAlbedoFetch;
    size_t count = std::min<size_t>(ps.textures.size(), fcip::kAlbedoOut);
    for (size_t i = 0; i < count; i++) {
        // shadow maps carry flags of their own
        if (ps.textures[i].dimension != uint8_t(xenos::Dimension::D2) || opt.tex_flags[i]) continue;
        uint32_t fetch[6];
        ReadFetch(s, ps.textures[i].fetch, fetch);
        if (AlbedoFormat(xenos::DecodeTextureFetch(fetch).format)) opt.tex_flags[i] |= fcip::kAlbedoFetch;
    }
}

// a colour target's view, a multisampled one read by sample
void D3D12Backend::TargetView(ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t samples, uint32_t slot) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = fmt;
    v.ViewDimension = samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(res, &v, ViewCpu(slot));
}

// Motion vectors

// the scene's colour target: its draws write motion beside it until EndMotion, paused over the ocean
void D3D12Backend::BeginMotion(const State& s) {
    motion_.open = false;
    motion_.active = false;
    motion_.still = false;
    MotionCamera camera;
    if (!TakeMotionCamera(camera)) return;
    Target* rt = ColorTarget(s, 0, TargetHeight(s));
    if (!rt || !EnsureMotionTargets(rt->w, rt->h, rt->samples)) {
        motion_.has_last = false;
        return;
    }
    motion_.camera = camera;
    float clip[16];
    ClipMatrix(camera, clip);
    float* reproject = motion_.reproject;
    if (!motion_.has_last || !Reprojection(clip, motion_.last_clip, reproject)) {
        std::fill(reproject, reproject + 16, 0.0f);
        for (int i = 0; i < 4; i++) reproject[i * 5] = 1;
    }
    if (!motion_.has_last) upscale_.reset = true;
    if (cap_) {
        const float* p = camera.proj;
        const float* v = camera.view;
        const float* r = reproject;
        const char* last = motion_.has_last ? "with" : "no";
        std::fprintf(cap_, "motion begin: proj %g %g %g %g, view at %g %g %g, reproject %g %g %g %g, %s last\n",
                     p[0], p[5], p[10], p[14], v[12], v[13], v[14], r[0], r[5], r[10], r[15], last);
    }
    std::memcpy(motion_.last_clip, clip, sizeof(clip));
    motion_.has_last = true;
    MotionConstants c{};
    std::memcpy(c.reproject, reproject, sizeof(c.reproject));
    for (uint32_t prev = 0; prev < 4; prev++) {
        c.prev = prev;
        motion_.consts[prev] = UploadConstants(&c, sizeof(c));
    }
    motion_history_.Begin();
    Transition(motion_.drawn.Get(), motion_.drawn_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const float none[4] = {kNoMotion, kNoMotion, 0, 0};
    cl_->ClearRenderTargetView(Rtv(kMotionRtv), none, 0, nullptr);
    motion_.rt_key = MapKey(*rt);
    upscale_.color = motion_.rt_key;
    motion_.draws = 0;
    motion_.matched = 0;
    motion_.open = true;
    motion_.active = true;
}

void D3D12Backend::EndMotion(const State& s) {
    if (!std::exchange(motion_.open, false)) return;
    motion_.active = false;
    motion_.still = false;
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!rt || !ds || MapKey(*rt) != motion_.rt_key || ds->samples != motion_.samples) return;
    if (ds->w != motion_.w || ds->h != motion_.h) return;
    upscale_.depth = MapKey(*ds);
    upscale_.camera = motion_.camera;
    Bound b{TargetWidth(s), height, rt->scale};
    DrawConstants d;
    FillDrawConstants(s, b, d);
    CompleteMotion(*ds, d);
    upscale_.motion = true;
    if (cap_) {
        std::fprintf(cap_, "motion: %u draws, %u matched to last frame\n", motion_.draws, motion_.matched);
        char name[32];
        std::snprintf(name, sizeof(name), "%04u_motion", cap_i_++);
        CapSave(motion_.done.Get(), motion_.done_state, kMotionFormat, 1, false, motion_.w, motion_.h, 50, name);
    }
}

bool D3D12Backend::EnsureMotionTargets(uint32_t w, uint32_t h, uint32_t samples) {
    if (motion_.done && motion_.w == w && motion_.h == h && motion_.samples == samples) return true;
    motion_.w = 0;
    motion_.h = 0;
    if (motion_.depth) Release(std::move(motion_.depth));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kMotionFormat, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource>* res[2] = {&motion_.drawn, &motion_.done};
    D3D12_RESOURCE_STATES* state[2] = {&motion_.drawn_state, &motion_.done_state};
    for (int i = 0; i < 2; i++) {
        if (*res[i]) Release(std::move(*res[i]));
        *state[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        d.SampleDesc.Count = i ? 1 : samples;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, *state[i], nullptr,
                                                 IID_PPV_ARGS(&*res[i])))) {
            LOGE("D3D12: no %ux%u motion vector target", w, h);
            return false;
        }
        dev_->CreateRenderTargetView(res[i]->Get(), nullptr, Rtv(kMotionRtv + i));
    }
    if (samples > 1) {
        D3D12_RESOURCE_DESC dd = TextureDesc(DXGI_FORMAT_R32_FLOAT, w, h);
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        motion_.depth_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, motion_.depth_state, nullptr,
                                                 IID_PPV_ARGS(&motion_.depth)))) {
            LOGE("D3D12: no %ux%u depth for frame generation", w, h);
            return false;
        }
        dev_->CreateRenderTargetView(motion_.depth.Get(), nullptr, Rtv(kMotionDepthRtv));
    }
    motion_.w = w;
    motion_.h = h;
    motion_.samples = samples;
    return true;
}

// WritesMotion's, while the camera's pass takes motion
bool D3D12Backend::MotionWanted(const State& s, const ShaderInfo& ps) const {
    return motion_.active && WritesMotion(s, ps);
}

// the draw's vertex constants last frame when a draw of the same signature and object matches, else none
void D3D12Backend::BindMotion(const State& s, const DrawArgs& a, const ShaderInfo& vs) {
    if (motion_.still) {
        D3D12_GPU_VIRTUAL_ADDRESS cur = const_gpu_[kRootVsConsts];
        if (Latch(binds_.roots[kRootPrevConsts], cur)) cl_->SetGraphicsRootConstantBufferView(kRootPrevConsts, cur);
        D3D12_GPU_VIRTUAL_ADDRESS mc = motion_.consts[2];
        if (Latch(binds_.roots[kRootMotion], mc)) cl_->SetGraphicsRootConstantBufferView(kRootMotion, mc);
        return;
    }
    MotionMatch m = MatchMotion(motion_history_, s, a, vs);
    D3D12_GPU_VIRTUAL_ADDRESS consts = const_gpu_[kRootVsConsts];
    if (m.last) {
        Alloc up = Upload(kConstBytes, kCbAlign);
        motion_history_.Copy(*m.last, up.cpu);
        consts = up.gpu;
        motion_.matched++;
        if (cap_) CapMotionMatch(vs.constants, s.consts, up.cpu, m.placed);
    } else if (cap_) {
        const char* how = m.placed ? "placed" : "in order";
        std::fprintf(cap_, "     motion %s: no match, left to the depth's reprojection\n", how);
    }
    motion_.draws++;
    uint32_t mode = m.mode;
    if (Latch(binds_.roots[kRootPrevConsts], consts)) cl_->SetGraphicsRootConstantBufferView(kRootPrevConsts, consts);
    D3D12_GPU_VIRTUAL_ADDRESS mc = motion_.consts[mode];
    if (Latch(binds_.roots[kRootMotion], mc)) cl_->SetGraphicsRootConstantBufferView(kRootMotion, mc);
}

// F3: how far the last frame's constants a draw was matched to are from its own
void D3D12Backend::CapMotionMatch(const uint64_t (&read)[2], const uint8_t* now_be, const uint8_t* last, bool placed) {
    uint32_t blocks = 0;
    uint32_t differ = 0;
    float most = 0;
    uint32_t most_at = 0;
    for (uint32_t w = 0; w < 2; w++) {
        for (uint64_t m = read[w]; m; m &= m - 1) {
            uint32_t block = w * 64 + uint32_t(std::countr_zero(m));
            bool same = true;
            for (uint32_t i = 0; i < 8; i++) {
                uint32_t at = block * 32 + i * 4;
                float now = std::bit_cast<float>(Be32(now_be + at));
                float was = 0;
                std::memcpy(&was, last + at, 4);
                float d = std::fabs(now - was);
                if (d == 0) continue;
                same = false;
                if (d > most) {
                    most = d;
                    most_at = at / 16;
                }
            }
            blocks++;
            differ += same ? 0 : 1;
        }
    }
    std::fprintf(cap_, "     motion match %s: %u of %u blocks differ, most %g at c%u\n", placed ? "placed" : "in order",
                 differ, blocks, most, most_at);
}

// kMotionHlsl into the completed target; d maps the title's ndc over the depth target as its draws did
void D3D12Backend::CompleteMotion(Target& depth, const DrawConstants& d) {
    bool ms = motion_.samples > 1;
    ID3D12PipelineState* pso = EnsurePassPipeline(kMotionHlsl, "vs", ms ? "motion_ms" : "motion", kMotionFormat, -1);
    ID3D12PipelineState* resolve = nullptr;
    if (ms) resolve = EnsurePassPipeline(kMotionHlsl, "vs", "depth_resolve", DXGI_FORMAT_R32_FLOAT, -1);
    if (!pso || (ms && !resolve)) return;
    Transition(depth.res.Get(), depth.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(motion_.drawn.Get(), motion_.drawn_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(motion_.done.Get(), motion_.done_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    uint32_t views = AllocViews(kPsTextures);
    if (ms) {
        NullViews(views, 2);
        TargetView(depth.res.Get(), DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, motion_.samples, views + 2);
        TargetView(motion_.drawn.Get(), kMotionFormat, motion_.samples, views + 3);
        NullViews(views + 4, kPsTextures - 4);
    } else {
        ShaderView(depth.res.Get(), DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, views);
        ShaderView(motion_.drawn.Get(), kMotionFormat, views + 1);
        NullViews(views + 2, kPsTextures - 2);
    }
    float c[24];
    std::memcpy(c, motion_.reproject, sizeof(motion_.reproject));
    // as OcclusionConstants: a pixel centre's host ndc back through the viewport to the title's
    const float rest[8] = {2.0f / float(motion_.w) / d.ndc_scale[0], -2.0f / float(motion_.h) / d.ndc_scale[1],
                           (-1 - d.ndc_offset[0]) / d.ndc_scale[0], (1 - d.ndc_offset[1]) / d.ndc_scale[1],
                           d.ndc_scale[2], d.ndc_offset[2], d.ndc_scale[0] * 0.5f, d.ndc_scale[1] * -0.5f};
    std::memcpy(c + 16, rest, sizeof(rest));
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Rtv(kMotionRtv + 1);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(motion_.w), float(motion_.h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(motion_.w), LONG(motion_.h)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &sc);
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(kRootFlow, UploadConstants(c, sizeof(c)));
    cl_->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(3, 1, 0, 0);
    if (ms) {
        Transition(motion_.depth.Get(), motion_.depth_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE dh = Rtv(kMotionDepthRtv);
        cl_->OMSetRenderTargets(1, &dh, FALSE, nullptr);
        cl_->SetPipelineState(resolve);
        cl_->DrawInstanced(3, 1, 0, 0);
    }
    Unbind();
}

// FSR

uint64_t D3D12Backend::MapKey(const Target& t) const {
    return TargetMapKey(t.surface, t.depth, t.width, t.key) | (SceneScaled(t.width) ? kSceneTarget : 0);
}

// the render scale without FSR; with it the output's, as the scene alone is drawn at the render resolution
float D3D12Backend::BaseScale() const {
    float scale = app::RenderScale(guest_h_);
    if (!Fsr()) return scale;
    // the output's height in whole pixels, so the upscaled targets match the back buffer
    float out_h = std::round(scale * float(guest_h_) * 100.0f / float(app::Get().render_percent));
    return out_h / float(guest_h_);
}

float D3D12Backend::SceneScale() const {
    if (!Fsr()) return BaseScale();
    uint32_t percent = std::clamp(app::Get().render_percent, fsr::kMinPercent, fsr::kMaxPercent);
    // whole scene pixels in height, so a mode's own size lands exactly (a third of 2160 is 720)
    float out_h = BaseScale() * float(guest_h_);
    return std::round(out_h * fsr::SceneFraction(percent)) / float(guest_h_);
}

// the camera's pass begins: its full screen targets at the scene's scale, its draws offset by the next jitter
void D3D12Backend::BeginScene() {
    upscale_.scene = Fsr() || Taa();
    upscale_.motion = false;
    if (!upscale_.scene) {
        // frame generation alone: the title's own targets, unjittered
        jitter_[0] = 0;
        jitter_[1] = 0;
        return;
    }
    // Halton 2 and 3, eight phases for each output pixel a scene pixel covers
    float ratio = scale_ / scene_scale_;
    uint32_t phases = uint32_t(std::ceil(8 * ratio * ratio));
    uint32_t i = upscale_.jitters++ % phases + 1;
    jitter_[0] = Halton(i, 2) - 0.5f;
    jitter_[1] = Halton(i, 3) - 0.5f;
}

// what the last camera passes did, logged when it changes
void LogUpscale(const std::string& what) {
    static std::string last;
    if (what == last) return;
    last = what;
    LOGR("FSR: %s", what.c_str());
}

// the camera's pass ends: its colour upscaled into the same surface at the render scale, which the title draws on,
// and its depth and motion handed to frame generation
void D3D12Backend::EndScene() {
    fsr::Frame f;
    if (!std::exchange(upscale_.scene, false)) {
        auto drawn = targets_.find(upscale_.color);
        if (generation_swap_ && drawn != targets_.end() && EnsureSceneInputs(drawn->second, f)) PrepareGeneration(f);
        return;
    }
    auto color = targets_.find(upscale_.color);
    if (color == targets_.end()) {
        LogUpscale("the camera pass drew no scene target");
        return;
    }
    Target& in = color->second;
    Target* out = EnsureTarget(in.surface, false, in.width, in.height);
    if (!out) return;
    if (Taa()) {
        // read before the resolve, which sets the next reset
        bool inputs = generation_swap_ && EnsureSceneInputs(in, f);
        ResolveTemporal(in, *out);
        if (inputs) PrepareGeneration(f);
        return;
    }
    if (!EnsureUpscaled(out->w, out->h)) return;
    bool ok = false;
    if (EnsureSceneInputs(in, f)) {
        f.output = {upscale_.out.Get(), 0, upscale_.w, upscale_.h};
        Transition(upscale_.out.Get(), upscale_.out_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ok = fsr::Upscale(cl_.Get(), f);
        Begin();  // FSR's passes left their heaps and root signature bound
        if (ok) PrepareGeneration(f);
        if (cap_) {
            CapFinite(upscale_.out.Get(), upscale_.out_state, "FSR output");
            char name[32];
            std::snprintf(name, sizeof(name), "%04u_fsr", cap_i_++);
            CapSave(upscale_.out.Get(), upscale_.out_state, kUpscaledFormat, 1, false, upscale_.w, upscale_.h, 1, name);
        }
    }
    char what[96];
    if (ok) std::snprintf(what, sizeof(what), "upscaling %ux%u to %ux%u", in.w, in.h, out->w, out->h);
    else std::snprintf(what, sizeof(what), "not upscaling, %s", upscale_.motion ? "FSR failed" : "no motion vectors");
    LogUpscale(what);
    upscale_.reset = !ok;
    if (!ok) DrawUpscaled(in.res.Get(), in.state, ReadFormat(in), 1, *out);
    else if (!DrawSharpened(upscale_.out.Get(), upscale_.out_state, in, *out)) {
        DrawUpscaled(upscale_.out.Get(), upscale_.out_state, kUpscaledFormat, 1, *out);
    }
}

// the camera pass's colour, depth and motion as FSR reads them, readable by shaders; false without this scene's motion
bool D3D12Backend::EnsureSceneInputs(Target& color, fsr::Frame& f) {
    auto depth = targets_.find(upscale_.depth);
    if (!upscale_.motion || depth == targets_.end()) return false;
    Target& ds = depth->second;
    // a multisampled scene's depth as one sample, which CompleteMotion wrote
    bool ms = motion_.samples > 1;
    ID3D12Resource* depth_res = ms ? motion_.depth.Get() : ds.res.Get();
    D3D12_RESOURCE_STATES& depth_state = ms ? motion_.depth_state : ds.state;
    DXGI_FORMAT depth_format = ms ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    f.color = {color.res.Get(), uint32_t(ReadFormat(color)), color.w, color.h};
    f.depth = {depth_res, uint32_t(depth_format), ds.w, ds.h};
    f.motion = {motion_.done.Get(), 0, motion_.w, motion_.h};
    f.camera = upscale_.camera;
    f.jitter[0] = jitter_[0];
    f.jitter[1] = jitter_[1];
    f.reset = upscale_.reset;
    f.index = presents_;
    if (cap_) {
        if (color.samples == 1) CapFinite(color.res.Get(), color.state, "scene colour");
        CapFinite(depth_res, depth_state, "scene depth");
        CapFinite(motion_.done.Get(), motion_.done_state, "scene motion");
    }
    Transition(color.res.Get(), color.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(depth_res, depth_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(motion_.done.Get(), motion_.done_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return true;
}

// frames are generated from gameplay, never over the F10 panel
void D3D12Backend::PrepareGeneration(const fsr::Frame& f) {
    if (!generation_swap_) return;
    ConfigureGeneration(!fcip::MenuOpen(), f.color.w, f.color.h);
    fsr::Prepare(cl_.Get(), f);
    Begin();  // FSR's passes left their heaps and root signature bound
}

// once a frame before its present through frame generation's swap chain
void D3D12Backend::ConfigureGeneration(bool enabled, uint32_t render_w, uint32_t render_h) {
    upscale_.configured = presents_;
    fsr::Generation g;
    g.swap = swap_.Get();
    g.index = presents_;
    g.enabled = enabled;
    g.frames = fcip::Get().frame_generation;
    g.render_w = render_w;
    g.render_h = render_h;
    std::copy(std::begin(frame_rect_), std::end(frame_rect_), g.rect);
    g.w = swap_w_;
    g.h = swap_h_;
    g.format = hdr_out_ ? kHdr10Format : kSwapFormat;
    g.hdr = hdr_out_;
    if (enabled && EnsureHudless()) {
        g.hudless = hudless_.out[presents_ % 2].Get();
        hudless_.used = presents_;
    }
    fsr::Configure(g);
}

// the target as the post effects leave it, before the HUD draws over it
void D3D12Backend::KeepHudless(const State& s) {
    if (!generation_swap_) return;
    Target* rt = ColorTarget(s, 0, TargetHeight(s));
    if (!rt) return;
    D3D12_RESOURCE_DESC d = rt->res->GetDesc();
    // a multisampled frame is resolved into one sample
    bool resolve = d.SampleDesc.Count > 1;
    d.SampleDesc = {1, 0};
    d.Alignment = 0;
    D3D12_RESOURCE_DESC have{};
    if (hudless_.frame) have = hudless_.frame->GetDesc();
    if (have.Width != d.Width || have.Height != d.Height || have.Format != d.Format) {
        if (hudless_.frame) Release(std::move(hudless_.frame));
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        hudless_.frame_state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, hudless_.frame_state, nullptr,
                                                 IID_PPV_ARGS(&hudless_.frame)))) {
            LOGE("D3D12: no frame without the HUD");
            return;
        }
    }
    if (resolve) {
        Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        Transition(hudless_.frame.Get(), hudless_.frame_state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        cl_->ResolveSubresource(hudless_.frame.Get(), 0, rt->res.Get(), 0, ReadFormat(*rt));
    } else {
        Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(hudless_.frame.Get(), hudless_.frame_state, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyResource(hudless_.frame.Get(), rt->res.Get());
    }
    hudless_.frame_format = ReadFormat(*rt);
    hudless_.kept = presents_;
}

// the back buffer's size and format, made again when they change
bool D3D12Backend::EnsureHudless() {
    DXGI_FORMAT format = hdr_out_ ? kHdr10Format : kSwapFormat;
    if (hudless_.out[0] && hudless_.w == swap_w_ && hudless_.h == swap_h_ && hudless_.format == format) return true;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(format, swap_w_, swap_h_);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < 2; i++) {
        if (hudless_.out[i]) Release(std::move(hudless_.out[i]));
        hudless_.out_state[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, hudless_.out_state[i], nullptr,
                                                 IID_PPV_ARGS(&hudless_.out[i])))) {
            LOGE("D3D12: no %ux%u back buffer without the HUD", swap_w_, swap_h_);
            hudless_.w = 0;
            return false;
        }
        dev_->CreateRenderTargetView(hudless_.out[i].Get(), nullptr, Rtv(kHudlessRtv + i));
    }
    hudless_.w = swap_w_;
    hudless_.h = swap_h_;
    hudless_.format = format;
    return true;
}

// the frame kept before the HUD as the back buffer shows the front buffer, else the front buffer itself
void D3D12Backend::DrawHudless(const xenos::TextureFetch& t) {
    Begin();  // RenderUi left ImGui's heap and root signature bound
    auto front = resolved_.find(ResolvedKey(t.base, 0));
    bool kept = hudless_.kept == presents_ && front != resolved_.end();
    uint32_t i = presents_ % 2;
    D3D12_CPU_DESCRIPTOR_HANDLE out = Rtv(kHudlessRtv + i);
    D3D12_CPU_DESCRIPTOR_HANDLE frame = out;
    DXGI_FORMAT frame_format = kSwapFormat;
    float black[4] = {0, 0, 0, 1};
    Transition(hudless_.out[i].Get(), hudless_.out_state[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(out, black, 0, nullptr);
    if (hdr_out_) {
        frame = Rtv(kOutRtv + kOutFrame);
        frame_format = kOutFrameFormat;
        Transition(out_[kOutFrame].Get(), out_state_[kOutFrame], D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl_->ClearRenderTargetView(frame, black, 0, nullptr);
    }
    cl_->OMSetRenderTargets(1, &frame, FALSE, nullptr);
    if (kept) {
        // the title's shaders wrote the target in rgba order, which the front buffer's resolve and fetch undo
        const Resolved& r = front->second;
        uint32_t w = uint32_t(std::ceil(r.width * r.scale));
        uint32_t h = uint32_t(std::ceil(r.height * r.scale));
        BlitToSwap(hudless_.frame.Get(), hudless_.frame_state, hudless_.frame_format, frame_format, frame,
                   D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, w, h);
    } else {
        DrawFront(t, frame_format, frame);
    }
    if (hdr_out_) {
        Transition(out_[kOutFrame].Get(), out_state_[kOutFrame], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        ID3D12Resource* const src[3] = {out_[kOutFrame].Get(), nullptr, nullptr};
        const DXGI_FORMAT fmt[3] = {kOutFrameFormat, kSwapFormat, kSwapFormat};
        float p[8] = {paper_nits_, peak_nits_, 0, 0, 0, 0, 0, 0};
        Pass(kHdrHlsl, "hdr10", kHdr10Format, out, swap_w_, swap_h_, src, fmt, p, -1);
    }
    Transition(hudless_.out[i].Get(), hudless_.out_state[i], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
}

// frame generation's swap chain made or dropped as the setting changes
void D3D12Backend::RecreateSwapChain() {
    Submit(true);
    for (auto& b : bb_) b.Reset();
    if (generation_swap_) fsr::DestroySwapChain(swap_.Get());
    swap_.Reset();
    if (!CreateSwapChain()) return;
    // ResizeSwap makes the back buffers' views and colour space again
    swap_w_ = 0;
    hdr_want_ = false;
    LOGR("FSR: frame generation's swap chain %s", generation_swap_ ? "in use" : "dropped");
}

bool D3D12Backend::EnsureUpscaled(uint32_t w, uint32_t h) {
    if (upscale_.out && upscale_.w == w && upscale_.h == h) return true;
    if (upscale_.out) Release(std::move(upscale_.out));
    upscale_.w = 0;
    upscale_.h = 0;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kUpscaledFormat, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    upscale_.out_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, upscale_.out_state, nullptr,
                                             IID_PPV_ARGS(&upscale_.out)))) {
        LOGE("D3D12: no %ux%u FSR output", w, h);
        return false;
    }
    upscale_.w = w;
    upscale_.h = h;
    return true;
}

// src over the whole of out, taps per side where src is larger
void D3D12Backend::DrawUpscaled(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, DXGI_FORMAT fmt, uint32_t taps,
                                Target& out) {
    Transition(src, state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(out.res.Get(), out.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Rtv(out.view);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(out.w), float(out.h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(out.w), LONG(out.h)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &sc);
    const float whole[4] = {0, 0, 1, 1};
    Blit(src, fmt, whole, false, true, taps, 1, out.fmt);
}

// FSR's or TAA's output into the scene's target through AMD CAS, alpha from the scene; false when its pipeline cannot
// be made
bool D3D12Backend::DrawSharpened(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, Target& scene, Target& out) {
    static const std::string hlsl = std::string(kCasDefines) + kFfxA + kCasLoad + kFfxCas + kCasPass;
    // CasSetup (ffx_cas.h) without scaling, at sharpness 0, AMD's default with the least ringing
    constexpr float kSharpness = 0.0f;
    float sharp = -1.0f / std::lerp(8.0f, 5.0f, kSharpness);
    // the scene was drawn jitter_ pixels over
    const float p[8] = {sharp, 0, 8, 0, jitter_[0] / scene.w, jitter_[1] / scene.h, 0, 0};
    Transition(src, state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(scene.res.Get(), scene.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(out.res.Get(), out.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* const views[3] = {src, scene.res.Get(), nullptr};
    const DXGI_FORMAT fmt[3] = {kUpscaledFormat, ReadFormat(scene), kSwapFormat};
    return Pass(hlsl.c_str(), "vs", "cas", out.fmt, Rtv(out.view), out.w, out.h, views, fmt, p, -1);
}

// TAA

bool D3D12Backend::EnsureHistory(uint32_t w, uint32_t h) {
    if (taa_.history[0] && taa_.w == w && taa_.h == h) return true;
    taa_.w = 0;
    taa_.h = 0;
    taa_.last = 0;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kUpscaledFormat, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < 2; i++) {
        if (taa_.history[i]) Release(std::move(taa_.history[i]));
        taa_.state[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, taa_.state[i], nullptr,
                                                 IID_PPV_ARGS(&taa_.history[i])))) {
            LOGE("D3D12: no %ux%u TAA history", w, h);
            return false;
        }
        dev_->CreateRenderTargetView(taa_.history[i].Get(), nullptr, Rtv(kTaaRtv + i));
    }
    taa_.w = w;
    taa_.h = h;
    return true;
}

// the scene into this frame's history over last frame's, then sharpened into the target the title draws on
void D3D12Backend::ResolveTemporal(Target& scene, Target& out) {
    bool ok = upscale_.motion && EnsureHistory(scene.w, scene.h);
    // a history older than the last present shows another view
    bool reset = upscale_.reset || presents_ - taa_.last > 1;
    uint32_t prev = taa_.now;
    uint32_t now = prev ^ 1;
    if (ok) {
        Transition(scene.res.Get(), scene.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        Transition(taa_.history[prev].Get(), taa_.state[prev], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        Transition(motion_.done.Get(), motion_.done_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        Transition(taa_.history[now].Get(), taa_.state[now], D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* const src[3] = {scene.res.Get(), taa_.history[prev].Get(), motion_.done.Get()};
        const DXGI_FORMAT fmt[3] = {ReadFormat(scene), kUpscaledFormat, kMotionFormat};
        const float p[8] = {jitter_[0] / scene.w, jitter_[1] / scene.h, reset ? 1.0f : 0.0f, 0, 0, 0, 0, 0};
        ok = Pass(kTaaHlsl, "vs", "taa", kUpscaledFormat, Rtv(kTaaRtv + now), scene.w, scene.h, src, fmt, p, -1);
    }
    upscale_.reset = !ok;
    if (!ok) {
        DrawUpscaled(scene.res.Get(), scene.state, ReadFormat(scene), 1, out);
        return;
    }
    taa_.now = now;
    taa_.last = presents_;
    if (!DrawSharpened(taa_.history[now].Get(), taa_.state[now], scene, out)) {
        DrawUpscaled(taa_.history[now].Get(), taa_.state[now], kUpscaledFormat, 1, out);
    }
}

// RTAO

// the world's opaque draws from here to Occlusion stream out their triangles, each draw from a zeroed counter
void D3D12Backend::BeginRayScene(const State& s) {
    ray_capture_ = false;
    gi_.capture = false;
    gi_.draws.clear();
    gi_.divided = 0;
    uint32_t height = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, height);
    Target* ds = DepthTarget(s, height);
    if (!dev5_ || !divide_pso_ || !rt || !ds) return;
    gi_.rt_key = MapKey(*rt);
    gi_.ds_key = MapKey(*ds);
    gi_.capture = true;
    ray_capture_ = true;
}

// the camera pass's world as its draws streamed it out, alpha tested ones kept for their test, in the view space
// kAoHlsl's View() makes
D3D12_GPU_VIRTUAL_ADDRESS D3D12Backend::BuildRayScene(const OcclusionArgs& a) {
    DivideView(a);
    return BuildCasterScene(gi_.draws, false, ray_bottom_, ray_top_) ? ray_top_->GetGPUVirtualAddress() : 0;
}

// in built into dst; the barriers keep it after the last reads of dst and the scratch, and before the next
bool D3D12Backend::BuildStructure(ID3D12GraphicsCommandList4* cl4,
                                  const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in,
                                  ComPtr<ID3D12Resource>& dst) {
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    dev5_->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
    if (!Grow(dst, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE)) return false;
    if (!Grow(ray_scratch_, info.ScratchDataSizeInBytes, D3D12_RESOURCE_STATE_COMMON)) return false;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC d{};
    d.Inputs = in;
    d.DestAccelerationStructureData = dst->GetGPUVirtualAddress();
    d.ScratchAccelerationStructureData = ray_scratch_->GetGPUVirtualAddress();
    D3D12_RESOURCE_BARRIER uav{};
    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    cl4->ResourceBarrier(1, &uav);
    cl4->BuildRaytracingAccelerationStructure(&d, 0, nullptr);
    cl4->ResourceBarrier(1, &uav);
    return true;
}

// r holds at least bytes, made a quarter bigger so a growing scene seldom makes it again
bool D3D12Backend::Grow(ComPtr<ID3D12Resource>& r, uint64_t bytes, D3D12_RESOURCE_STATES state) {
    if (r && r->GetDesc().Width >= bytes) return true;
    if (r) Release(std::move(r));
    return MakeBuffer(r, bytes + bytes / 4, state);
}

bool D3D12Backend::MakeBuffer(ComPtr<ID3D12Resource>& r, uint64_t bytes, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = BufferDesc(bytes);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    if (SUCCEEDED(hr)) return true;
    LOGE("D3D12: no %llu byte RTAO buffer", static_cast<unsigned long long>(bytes));
    return false;
}

// Ray traced shadows

bool D3D12Backend::CreateDividePipeline() {
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[1].Constants.Num32BitValues = kDivideConstants;
    p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 2;
    rsd.pParameters = p;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
    if (FAILED(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                         IID_PPV_ARGS(&divide_root_)))) {
        return false;
    }
    std::vector<uint8_t> cs;
    if (!CompileHlsl(kDivideHlsl, L"cs_6_0", cs)) return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
    d.pRootSignature = divide_root_.Get();
    d.CS = {cs.data(), cs.size()};
    return SUCCEEDED(dev_->CreateComputePipelineState(&d, IID_PPV_ARGS(&divide_pso_)));
}

bool D3D12Backend::EnsureCasterBuffers() {
    D3D12_RESOURCE_STATES common = D3D12_RESOURCE_STATE_COMMON;
    if (!caster_records_ && !MakeBuffer(caster_records_, kCasterRecords * kCasterStride, common)) return false;
    if (!caster_counters_ && !MakeBuffer(caster_counters_, kCasterDraws * kRayCounter, common)) return false;
    return casters_ || MakeBuffer(casters_, kCasterDraws * kCasterBytes, common);
}

// records a shadow map draw or a camera pass world draw streams out, filling its caster; none without ray traced
// shadows or global illumination, for the volumetric fog's sun map, or past the frame's room. An alpha tested one, or
// one whose alpha covers samples, is traced through its first fetch only, the texture its shader opens with
uint32_t D3D12Backend::CasterVertices(const State& s, const DrawArgs& a, const PipelineKey& k,
                                      D3D12_PRIMITIVE_TOPOLOGY topo, uint32_t count, const Bound& b, bool alpha_test,
                                      CasterDraw& caster) {
    if (!divide_pso_ || !b.ds || !Bits(k.depth_control, 2, 1)) return 0;
    bool view = SceneCaster(k, b);
    bool shadow = !fog_map_ && fcip::Get().shadow_filter >= fcip::kFilterRay && ShadowWidth(b.ds->width);
    if (!view && !shadow) return 0;
    fcip::FirstFetch f = s.ps ? Host(s.ps).first_fetch : fcip::FirstFetch{};
    bool coverage = view && !alpha_test && Bits(k.color_control, 4, 1);
    if (coverage && f.reg < 0) return 0;
    uint32_t vertices = TriangleVertices(a, topo, count, k.strip_cut != 0);
    if (!vertices || !EnsureCasterBuffers()) return 0;
    if (caster_slots_ >= kCasterDraws || casters_used_ + vertices > kCasterRecords) {
        static bool logged = false;
        if (view && !std::exchange(logged, true)) LOGR("D3D12: global illumination scene full, draws past it left out");
        return 0;
    }
    caster.target = b.ds;
    caster.w = b.w;
    caster.h = b.h;
    caster.count = vertices;
    caster.stream = kStreamCaster;
    caster.view = view;
    caster.cull = view ? 0 : CulledWinding(k.su_mode);
    caster.info[3] = 7;  // D3DCMP_ALWAYS
    if ((alpha_test || coverage) && f.reg >= 0) {
        // alpha to coverage keeps the samples whose alpha reaches their share: at least half for the pixel
        float ref = coverage ? 0.5f : s.RegF(kRbAlphaRef);
        uint32_t compare = coverage ? 6 : Bits(s.Reg(kRbColorControl), 0, 3);
        caster.alpha = true;
        caster.stream = kStreamCaster + 1 + uint32_t(f.reg);
        caster.info[1] = binds_.stages[1].table;  // the first fetch's view leads the pixel shader's table
        caster.info[2] = std::bit_cast<uint32_t>(ref);
        caster.info[3] = compare | uint32_t(f.x) << 4 | uint32_t(f.y) << 6;
    }
    // global illumination reads a hidden hit's colour from the same fetch
    if (view && f.reg >= 0 && FirstTextureAlbedo(s)) {
        caster.stream = kStreamCaster + 1 + uint32_t(f.reg);
        caster.info[1] = binds_.stages[1].table;
        caster.info[3] |= kCasterTextured | uint32_t(f.x) << 4 | uint32_t(f.y) << 6;
    }
    if (view) {
        caster.info[4] = MaterialColour(s);
        caster.info[5] = SunReceiver(s) ? 1 : 0;
        caster.info[6] = AmbientColour(s);
    }
    return vertices;
}

// the pixel shader's first texture, which its first fetch reads, is a colour map
bool D3D12Backend::FirstTextureAlbedo(const State& s) const {
    if (!s.ps || s.ps->info.textures.empty() || !Host(s.ps).first_fetch.colour) return false;
    const auto& t = s.ps->info.textures[0];
    if (t.dimension != uint8_t(xenos::Dimension::D2)) return false;
    uint32_t fetch[6];
    ReadFetch(s, t.fetch, fetch);
    return AlbedoFormat(xenos::DecodeTextureFetch(fetch).format);
}

// a constant register's rgb from 0 to 1 as 0xRRGGBB
uint32_t PackColour(const uint8_t* reg) {
    uint32_t rgb = 0;
    for (uint32_t i = 0; i < 3; i++) {
        float c = std::clamp(std::bit_cast<float>(Be32(reg + i * 4)), 0.0f, 1.0f);
        rgb = rgb << 8 | uint32_t(std::lround(c * 255));
    }
    return rgb;
}

// the draw's material colour as 0xRRGGBB, white when its shader takes none
uint32_t D3D12Backend::MaterialColour(const State& s) const {
    if (!s.ps || !Host(s.ps).material) return 0xFFFFFF;
    return PackColour(s.consts + kConstBytes + fcip::kMaterialColour * 16);
}

// the ambient the game lights the draw by as 0xRRGGBB with bit 24 set, 0 when its shaders take none
uint32_t D3D12Backend::AmbientColour(const State& s) const {
    if (s.vs && Host(s.vs).ambient) return PackColour(s.consts + fcip::kVsAmbient * 16) | 1u << 24;
    if (s.ps && Host(s.ps).ambient) return PackColour(s.consts + kConstBytes + fcip::kPsAmbient * 16) | 1u << 24;
    return 0;
}

// the draw's pixel shader reads the far sun map: the game's materials without it take no sun, indoors among them
bool D3D12Backend::SunReceiver(const State& s) const {
    uint32_t far_base = fcip::SunMapsDrawn().far_base;
    if (!s.ps || !far_base) return false;
    for (const TextureBinding& b : s.ps->info.textures) {
        if (b.fetch != fcip::kSunFetch || b.dimension > 1) continue;
        uint32_t fetch[6];
        ReadFetch(s, b.fetch, fetch);
        if (xenos::DecodeTextureFetch(fetch).base == far_base) return true;
    }
    return false;
}

// a camera pass draw of the world, opaque, alpha tested or depth only, while global illumination's scene is captured
bool D3D12Backend::SceneCaster(const PipelineKey& k, const Bound& b) const {
    if (!gi_.capture || MapKey(*b.ds) != gi_.ds_key) return false;
    if (!b.rt) return true;
    return MapKey(*b.rt) == gi_.rt_key && (k.blend[0] & 0x1FFF1FFF) == 0x00010001;
}

// the draw's records after the last one's, from a zeroed counter; c maps its ndc
void D3D12Backend::StreamOutCasters(CasterDraw caster, const DrawConstants& c) {
    if (!caster_slots_) {
        uint64_t bytes = kCasterDraws * kRayCounter;
        Alloc zeros = Upload(bytes, kRayCounter);
        std::memset(zeros.cpu, 0, bytes);
        Transition(caster_counters_.Get(), caster_counters_state_, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyBufferRegion(caster_counters_.Get(), 0, zeros.res, zeros.offset, bytes);
    }
    Transition(caster_records_.Get(), caster_records_state_, D3D12_RESOURCE_STATE_STREAM_OUT);
    Transition(caster_counters_.Get(), caster_counters_state_, D3D12_RESOURCE_STATE_STREAM_OUT);
    caster.info[0] = uint32_t(casters_used_);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW v{};
    v.BufferLocation = caster_records_->GetGPUVirtualAddress() + casters_used_ * kCasterStride;
    v.SizeInBytes = uint64_t(caster.count) * kCasterStride;
    v.BufferFilledSizeLocation = caster_counters_->GetGPUVirtualAddress() + caster_slots_ * kRayCounter;
    cl_->SOSetTargets(0, 1, &v);
    casters_used_ += caster.count;
    caster_slots_++;
    if (!caster.view) {
        caster_draws_.push_back(caster);
        return;
    }
    const float ndc[4] = {c.ndc_scale[0], c.ndc_scale[1], c.ndc_offset[0], c.ndc_offset[1]};
    std::copy(std::begin(ndc), std::end(ndc), caster.ndc);
    gi_.draws.push_back(caster);
}

void D3D12Backend::DropCasters(const Target* t) {
    std::erase_if(caster_draws_, [t](const CasterDraw& d) { return d.target == t; });
}

// the casters drawn into src since it last resolved or cleared, divided into the uv and depth of the map r makes and
// built into that map's scene
void D3D12Backend::BuildRayShadow(const Target& src, const ResolveArgs& r) {
    std::vector<CasterDraw>& draws = caster_build_;
    draws.clear();
    std::erase_if(caster_draws_, [&](const CasterDraw& d) {
        if (d.target != &src) return false;
        draws.push_back(d);
        return true;
    });
    if (draws.empty() || casters_built_ + draws.size() > kCasterDraws) return;
    DivideCasters(draws, r);
    RayShadow& scene = ray_shadows_[r.dst_base];
    if (BuildCasterScene(draws, false, scene.bottom, scene.top)) scene.frame = frame_;
}

// the draws' divided casters built into one scene: the instance id is its first caster, a geometry per draw after it.
// Opaque keeps only the draws without an alpha test, which take no caster
bool D3D12Backend::BuildCasterScene(const std::vector<CasterDraw>& draws, bool opaque,
                                    ComPtr<ID3D12Resource>& bottom_out, ComPtr<ID3D12Resource>& top_out) {
    ComPtr<ID3D12GraphicsCommandList4> cl4;
    if (draws.empty() || FAILED(cl_.As(&cl4))) return false;
    if (!opaque && casters_built_ + draws.size() > kCasterDraws) return false;
    uint32_t first = casters_built_;
    D3D12_GPU_VIRTUAL_ADDRESS records = caster_records_->GetGPUVirtualAddress();
    ray_geometry_.clear();
    for (const CasterDraw& d : draws) {
        if (opaque && d.alpha) continue;
        D3D12_RAYTRACING_GEOMETRY_DESC& g = ray_geometry_.emplace_back();
        g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        g.Flags = d.alpha ? D3D12_RAYTRACING_GEOMETRY_FLAG_NONE : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        g.Triangles.VertexCount = d.count;
        g.Triangles.VertexBuffer = {records + uint64_t(d.info[0]) * kCasterStride, kCasterStride};
    }
    if (ray_geometry_.empty()) return false;
    if (!opaque) {
        casters_built_ += uint32_t(draws.size());
        uint64_t bytes = draws.size() * kCasterBytes;
        Alloc infos = Upload(bytes, kCasterBytes);
        for (size_t i = 0; i < draws.size(); i++) {
            std::memcpy(infos.cpu + i * kCasterBytes, draws[i].info, kCasterBytes);
        }
        Transition(casters_.Get(), casters_state_, D3D12_RESOURCE_STATE_COPY_DEST);
        cl_->CopyBufferRegion(casters_.Get(), uint64_t(first) * kCasterBytes, infos.res, infos.offset, bytes);
    }
    Transition(casters_.Get(), casters_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(caster_records_.Get(), caster_records_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottom{};
    bottom.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    bottom.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    bottom.NumDescs = UINT(ray_geometry_.size());
    bottom.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    bottom.pGeometryDescs = ray_geometry_.data();
    if (!BuildStructure(cl4.Get(), bottom, bottom_out)) return false;
    D3D12_RAYTRACING_INSTANCE_DESC instance{};
    instance.Transform[0][0] = 1;
    instance.Transform[1][1] = 1;
    instance.Transform[2][2] = 1;
    instance.InstanceID = first;
    instance.InstanceMask = 0xFF;
    instance.AccelerationStructure = bottom_out->GetGPUVirtualAddress();
    Alloc held = Upload(sizeof(instance), D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT);
    std::memcpy(held.cpu, &instance, sizeof(instance));
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{};
    top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    top.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    top.NumDescs = 1;
    top.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    top.InstanceDescs = held.gpu;
    return BuildStructure(cl4.Get(), top, top_out);
}

// each run of records over one target size divided into the map's uv and depth: the host's ndc spans the target's
// title pixels, and the resolve moves its rect to the texture's dst point
void D3D12Backend::DivideCasters(const std::vector<CasterDraw>& draws, const ResolveArgs& r) {
    BeginDivide();
    float tw = float(std::max(r.dst_pitch, 1u));
    float th = float(std::max(r.dst_height, 1u));
    for (size_t i = 0; i < draws.size();) {
        const CasterDraw& d = draws[i];
        uint32_t count = d.count;
        size_t end = i + 1;
        // a draw into another target between them breaks the run
        while (end < draws.size() && draws[end].w == d.w && draws[end].h == d.h && draws[end].cull == d.cull &&
               draws[end].info[0] == d.info[0] + count) {
            count += draws[end].count;
            end++;
        }
        const float scale_offset[4] = {0.5f * float(d.w) / tw, -0.5f * float(d.h) / th,
                                       (0.5f * float(d.w) - float(r.rect.x1) + float(r.dst_x)) / tw,
                                       (0.5f * float(d.h) - float(r.rect.y1) + float(r.dst_y)) / th};
        DivideRecords(d.info[0], count, scale_offset, 0, d.cull);
        i = end;
    }
    EndDivide();
}

// the camera pass's draws not yet divided, into the view space kAoHlsl's View() makes: a host clip position goes back
// through its draw's ndc mapping and the projection, linear in x, y and w, the distance
void D3D12Backend::DivideView(const OcclusionArgs& a) {
    if (gi_.divided == gi_.draws.size()) return;
    BeginDivide();
    for (size_t i = gi_.divided; i < gi_.draws.size();) {
        const CasterDraw& d = gi_.draws[i];
        uint32_t count = d.count;
        size_t end = i + 1;
        while (end < gi_.draws.size() && std::equal(d.ndc, d.ndc + 4, gi_.draws[end].ndc) &&
               gi_.draws[end].info[0] == d.info[0] + count) {
            count += gi_.draws[end].count;
            end++;
        }
        const float scale_offset[4] = {a.proj[0] / d.ndc[0], a.proj[1] / d.ndc[1],
                                       -a.proj[0] * (d.ndc[2] / d.ndc[0] + a.proj[2]),
                                       -a.proj[1] * (d.ndc[3] / d.ndc[1] + a.proj[3])};
        DivideRecords(d.info[0], count, scale_offset, 1, 0);
        i = end;
    }
    EndDivide();
    gi_.divided = gi_.draws.size();
}

void D3D12Backend::BeginDivide() {
    Transition(caster_records_.Get(), caster_records_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl_->SetComputeRootSignature(divide_root_.Get());
    cl_->SetPipelineState(divide_pso_.Get());
    cl_->SetComputeRootUnorderedAccessView(0, caster_records_->GetGPUVirtualAddress());
}

// count records from first, in dispatches of at most kDivideChunk
void D3D12Backend::DivideRecords(uint32_t first, uint32_t count, const float scale_offset[4], uint32_t view,
                                 int32_t cull) {
    for (uint32_t done = 0; done < count; done += kDivideChunk) {
        uint32_t n = std::min(count - done, kDivideChunk);
        uint32_t c[kDivideConstants] = {first + done, n};
        std::memcpy(c + 2, scale_offset, 4 * sizeof(float));
        c[6] = view;
        c[7] = uint32_t(cull);
        cl_->SetComputeRoot32BitConstants(1, kDivideConstants, c, 0);
        cl_->Dispatch((n / 3 + 63) / 64, 1, 1);
    }
}

void D3D12Backend::EndDivide() {
    D3D12_RESOURCE_BARRIER uav{};
    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav.UAV.pResource = caster_records_.Get();
    cl_->ResourceBarrier(1, &uav);
    // the graphics pipeline is set again by the next draw
    Unbind();
}

// a shadow sampler holding a map whose scene this frame built is traced in its sampler's slot, the others fetch; false
// when none is
bool D3D12Backend::RayShadows(const State& s, const ShaderInfo& info, ShaderOptions& opt) {
    if (ray_shadows_.empty() || fcip::Get().shadow_filter < fcip::kFilterRay) return false;
    if (info.textures.size() > fcip::kShadowOut) return false;
    fcip::SunMaps sun = fcip::SunMapsDrawn();
    std::fill(std::begin(ray_spread_), std::end(ray_spread_), 0.0f);
    bool any = false;
    for (uint32_t i = 0; i < info.textures.size(); i++) {
        const TextureBinding& b = info.textures[i];
        if (b.dimension > 1) continue;
        uint32_t fetch[6];
        ReadFetch(s, b.fetch, fetch);
        uint32_t base = xenos::DecodeTextureFetch(fetch).base;
        auto scene = ray_shadows_.find(base);
        if (scene == ray_shadows_.end() || scene->second.frame != frame_) continue;
        bool shadow_sampler = b.fetch >= fcip::kShadowFirstFetch && b.fetch <= fcip::kSunFetch;
        if (!shadow_sampler) continue;
        uint32_t slot = b.fetch - fcip::kShadowFirstFetch;
        ray_scenes_[slot] = scene->second.top->GetGPUVirtualAddress();
        ray_spread_[slot] = RaySpread(base, sun);
        any = true;
    }
    if (!any) return false;
    // which samplers are traced goes in the spreads, so it makes no variant of its own
    opt.tex_flags[fcip::kShadowOut] = fcip::kShadowTraced;
    // ultra's alpha tested receivers, the bushes among them, take no penumbra refinement
    bool coarse = opt.alpha_test && fcip::Get().shadow_filter == fcip::kFilterRayUltra;
    opt.tex_flags[fcip::kRayCoarseOut] = coarse ? 1 : 0;
    Transition(casters_.Get(), casters_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(caster_records_.Get(), caster_records_state_, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return true;
}

// an alpha tested draw that traces shadows, depth tested and written without stencil, blending or alpha to coverage:
// its depth goes first through its alpha test alone, then k tests equal without writing, so the traced pass
// shades only the pixels the draw shows. None while a query counts samples
ID3D12PipelineState* D3D12Backend::EnsureDepthPass(const State& s, const ShaderOptions& ps_opt, const Variant& vs,
                                                   PipelineKey& k) {
    constexpr uint32_t kZTestAndWrite = 6;  // RB_DEPTHCONTROL bits 0 to 2: stencil off, z on, z write on
    constexpr uint32_t kZWriteAndFunc = 0x74;  // z write bit 2, z func bits 4 to 6
    constexpr uint32_t kZEqual = 2 << 4;
    uint32_t c = k.depth_control;
    if (ps_opt.tex_flags[fcip::kShadowOut] != fcip::kShadowTraced || !ps_opt.alpha_test || open_queries_) return nullptr;
    if (Bits(c, 0, 3) != kZTestAndWrite) return nullptr;
    if (Bits(k.color_control, 4, 1)) return nullptr;
    for (uint32_t i = 0; i < 4; i++) {
        if (k.rt_formats[i] && (k.blend[i] & 0x1FFF1FFF) != 0x00010001) return nullptr;
    }
    ShaderOptions opt = ps_opt;
    opt.tex_flags[fcip::kShadowOut] = 0;
    opt.tex_flags[fcip::kDepthOut] = 1;
    Variant* ps = EnsureVariant(s.ps, opt);
    if (!ps || ps->info.writes_depth) return nullptr;
    PipelineKey depth = k;
    depth.ps = ps->key;
    depth.stream_out = 0;
    depth.pass = kDepthPass;
    // an optimisation only: skipped until a build thread made it
    if (Async() && !PipelineReady(depth, vs, ps)) return nullptr;
    ID3D12PipelineState* pso = EnsurePipeline(depth, vs, ps);
    if (pso) k.depth_control = (c & ~kZWriteAndFunc) | kZEqual;
    return pso;
}

// a water draw showing no screen behind it: its triangles first multiply the caustics' light into what lies under
// them, depth tested as the water without writing depth, colour 0 alone written
ID3D12PipelineState* D3D12Backend::EnsureCausticsPass(const State& s, const ShaderOptions& ps_opt, const Variant& vs,
                                                      const PipelineKey& k) {
    constexpr uint32_t kZWrite = 4;  // RB_DEPTHCONTROL bit 2
    if (!k.rt_formats[0]) return nullptr;
    ShaderOptions opt = ps_opt;
    opt.tex_flags[fcip::kCausticsOut] = fcip::kCausticsUnder;
    Variant* ps = EnsureVariant(s.ps, opt);
    if (!ps || !(ps->info.exports & 1)) return nullptr;
    PipelineKey under = k;
    under.ps = ps->key;
    under.stream_out = 0;
    under.depth_control &= ~kZWrite;
    under.color_control &= ~(1u << 4);  // no alpha to coverage
    under.pass = kCausticsPass;
    // skipped until a build thread made it, as the draws' extras
    if (Async() && !PipelineReady(under, vs, ps)) return nullptr;
    return EnsurePipeline(under, vs, ps);
}

// the far sun map's rays spread over the sun's disc, its uv per unit of depth; another light's over a disc of the same
// world size at every shadow resolution, negative
float D3D12Backend::RaySpread(uint32_t base, const fcip::SunMaps& sun) const {
    if (base == sun.far_base) return kRaySunSpread * sun.depth_ratio;
    bool half = shadow_maps_.Half(base);
    return -kRayDisc / (half ? kStockSide / 2 : kStockSide);
}

// the casters, their records and the scenes a draw traces, in its pixel shader's views from kRayFirstSlot
void D3D12Backend::RayViews(uint32_t table, const D3D12_GPU_VIRTUAL_ADDRESS* rays) {
    CasterViews(table + fcip::kRayFirstSlot);
    D3D12_SHADER_RESOURCE_VIEW_DESC scene{};
    scene.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    scene.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    // a slot left untraced gets a null scene, which its shader branches past
    for (uint32_t i = 0; i < fcip::kRayScenes; i++) {
        scene.RaytracingAccelerationStructure.Location = rays[i];
        dev_->CreateShaderResourceView(nullptr, &scene, ViewCpu(table + fcip::kRayFirstSlot + 2 + i));
    }
}

// the casters and their records, as CasterHit reads them, in views at and after at
void D3D12Backend::CasterViews(uint32_t at) {
    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    raw.Buffer.NumElements = UINT(kCasterDraws * kCasterBytes / 4);
    dev_->CreateShaderResourceView(casters_.Get(), &raw, ViewCpu(at));
    raw.Buffer.NumElements = UINT(kCasterRecords * kCasterStride / 4);
    dev_->CreateShaderResourceView(caster_records_.Get(), &raw, ViewCpu(at + 1));
}

// D3D Resolve: the target's rect to the texture at dst_base, held on the host and read in place of guest memory
void D3D12Backend::Resolve(const State& s, const ResolveArgs& r) {
    g_perf.resolves++;
    uint32_t height = std::max<uint32_t>(TargetHeight(s), uint32_t(r.rect.y2));
    Target* src = r.source < 4 ? ColorTarget(s, r.source, height) : DepthTarget(s, height);
    const xenos::FormatInfo& fi = xenos::Info(xenos::TexFormat(r.dst_format));
    if (src && src->range != 1 && ext_) ext_->Resolve(*this, *src);
    if (src && cap_) {
        std::fprintf(cap_, "%04u resolve %s %u to %08X format %u\n", cap_i_, src->depth ? "depth" : "colour",
                     src->surface.base, r.dst_base, r.dst_format);
        const Rect& p = s.predicated;
        std::fprintf(cap_, "     rect %d,%d,%d,%d at %d,%d size %ux%u tiles %d,%d,%d,%d\n", r.rect.x1, r.rect.y1,
                     r.rect.x2, r.rect.y2, r.dst_x, r.dst_y, r.dst_pitch, r.dst_height, p.x1, p.y1, p.x2, p.y2);
        char name[48];
        std::snprintf(name, sizeof(name), "%04u_resolve_%08X", cap_i_++, r.dst_base);
        CapSave(*src, name, 1);
    }
    if (src && fi.block == 1 && fi.convert != xenos::Convert::Unsupported) {
        uint32_t w = std::max(r.dst_pitch, 1u);
        uint32_t h = std::max(r.dst_height, 1u);
        uint64_t key = ResolvedKey(r.dst_base, src->key);
        Resolved& dst = EnsureResolved(key, fi.host, w, h, src->scale);
        if (dst.res) {
            CopyResolve(*src, dst, r);
            KeepBlocks(*src, dst, r);
        }
        latest_[r.dst_base] = key;
    } else if (src) {
        static bool logged = false;
        if (!std::exchange(logged, true)) LOGR("D3D12: resolve to format %u left out", r.dst_format);
    }
    {
        std::lock_guard lock(g_cpu.lock);
        uint64_t seq = ++g_cpu.done[r.dst_base];
        auto read = g_cpu.read.find(r.dst_base);
        if (read != g_cpu.read.end()) RecordReadBack(read->second, r.dst_base, seq);
    }
    g_cpu.ran.notify_all();
    fcip::SunResolved(r.dst_base);
    bool shadow = src && shadow_maps_.Resolve(TargetMapKey(src->surface, src->depth, src->width, src->key),
                                              r.dst_base, src->width);
    if (shadow && src->depth) BuildRayShadow(*src, r);
    if (src && r.clear) {
        ClearTarget(*src, r.clear, r.clear_color, r.clear_z, uint8_t(r.clear_stencil), nullptr, 0);
        ClearSpan(*src, r.clear, r.clear_color, r.clear_z, uint8_t(r.clear_stencil));
    }
}

// the host texture read in place of guest memory, made again when the format or size changes
Resolved& D3D12Backend::EnsureResolved(uint64_t key, DXGI_FORMAT format, uint32_t w, uint32_t h, float scale) {
    Resolved& dst = resolved_[key];
    MakeResolved(dst, format, w, h, scale);
    return dst;
}

// w x h title texels at scale host texels each
void D3D12Backend::MakeResolved(Resolved& dst, DXGI_FORMAT format, uint32_t w, uint32_t h, float scale) {
    if (dst.res && dst.format == format && dst.width == w && dst.height == h && dst.scale == scale) return;
    if (dst.res) {
        Release(dst.res);
    } else if (!free_rtv_.empty()) {
        dst.view = free_rtv_.back();
        free_rtv_.pop_back();
    }
    dst.format = format;
    dst.width = w;
    dst.height = h;
    dst.scale = scale;
    uint32_t hw = uint32_t(std::ceil(w * scale));
    uint32_t hh = uint32_t(std::ceil(h * scale));
    D3D12_RESOURCE_DESC d = TextureDesc(format, hw, hh);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    dst.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, dst.state, nullptr, IID_PPV_ARGS(&dst.res));
    dev_->CreateRenderTargetView(dst.res.Get(), nullptr, Rtv(dst.view));
}

void D3D12Backend::ReleaseResolved(Resolved& r) {
    if (!r.res) return;
    Release(r.res);
    free_rtv_.push_back(r.view);
}

void D3D12Backend::DropTarget(uint64_t map_key) {
    auto it = targets_.find(map_key);
    if (it == targets_.end()) return;
    Target& t = it->second;
    if (&t == cap_rt_) cap_rt_ = nullptr;
    Release(t.res);
    Release(t.fb);
    (t.depth ? free_dsv_ : free_rtv_).push_back(t.view);
    targets_.erase(it);
    Unbind();
}

// a guest pitch a sun map side or half of it rounds to
bool D3D12Backend::ShadowWidth(uint32_t width) const { return shadow_maps_.Width(width, presents_); }

void D3D12Backend::KeepShadowTarget(const Target& t) {
    shadow_maps_.Drew(TargetMapKey(t.surface, t.depth, t.width, t.key), t.width);
}

// shadow maps of a side the setting left, or that no shadow frame drew for a while
void D3D12Backend::DropIdleShadowMaps() {
    auto target = [&](uint64_t key) { DropTarget(key); };
    auto resolve = [&](uint32_t base) { DropResolved(base); };
    if (!shadow_maps_.Present(presents_, target, resolve)) return;
    Submit(true);
    for (Frame& f : frames_) f.garbage.clear();
}

// guest memory at base is read again
void D3D12Backend::DropResolved(uint32_t base) {
    std::erase_if(resolved_, [&](auto& entry) {
        if (uint32_t(entry.first) != base) return false;
        ReleaseResolved(entry.second);
        return true;
    });
    if (auto it = blocks_.find(base); it != blocks_.end()) {
        ReleaseResolved(it->second);
        blocks_.erase(it);
    }
    latest_.erase(base);
    // a kept table may show the resolve
    Unbind();
}

// a rect not a multiple of 8 also writes the EDRAM past it into memory the CPU may read, which the texture lacks: kept
// beside it from then on, as RAM keeps it
void D3D12Backend::KeepBlocks(Target& src, Resolved& dst, const ResolveArgs& r) {
    ResolveArgs whole = r;
    whole.rect.x2 = (r.rect.x2 + kResolveBlock - 1) / kResolveBlock * kResolveBlock;
    whole.rect.y2 = (r.rect.y2 + kResolveBlock - 1) / kResolveBlock * kResolveBlock;
    uint32_t width = std::max(dst.width, uint32_t(r.dst_x + whole.rect.x2 - whole.rect.x1));
    uint32_t height = std::max(dst.height, uint32_t(r.dst_y + whole.rect.y2 - whole.rect.y1));
    auto kept = blocks_.find(r.dst_base);
    bool past = width > dst.width || height > dst.height;
    if (!past && kept == blocks_.end()) return;
    Resolved& block = blocks_[r.dst_base];
    width = std::max(width, block.width);
    height = std::max(height, block.height);
    MakeResolved(block, dst.format, width, height, dst.scale);
    if (!block.res) return;
    // the texture over what earlier resolves left past it, then this resolve's blocks
    Transition(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(block.res.Get(), block.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION texture{dst.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION into{block.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    cl_->CopyTextureRegion(&into, 0, 0, 0, &texture, nullptr);
    if (past) CopyResolve(src, block, whole);
}

// the title's CPU reads src next, and a D3DX copy writes dst's top level: a resolve at src goes to guest memory first,
// and dst is read from guest memory again
void D3D12Backend::Copy(const CopyArgs& c) {
    WriteResolved(c.src);
    xenos::TextureFetch dst = xenos::DecodeTextureFetch(c.dst);
    std::unique_lock lock(g_cpu.lock);
    if (dst.base && !dst.mip_min) {
        DropResolved(dst.base);
        CopyResolvedOnHost(xenos::DecodeTextureFetch(c.src), dst);
        // resolves there count again from here, as QueueCopy counts them
        g_cpu.done.erase(dst.base);
        if (auto read = g_cpu.read.find(dst.base); read != g_cpu.read.end()) {
            for (ComPtr<ID3D12Resource>& buffer : read->second.buffer) {
                if (buffer) Release(std::move(buffer));
            }
            g_cpu.read.erase(read);
        }
    }
    g_cpu.run++;
    lock.unlock();
    g_cpu.ran.notify_all();
}

// A copy of a resolve to a texture of its size and format is exact, so dst keeps the resolve at its host scale as well
// as the title texels the copy writes. Read at title size instead, the copy showed softer than the frame it came from.
void D3D12Backend::CopyResolvedOnHost(const xenos::TextureFetch& src, const xenos::TextureFetch& dst) {
    auto latest = latest_.find(src.base);
    if (src.mip_min || latest == latest_.end()) return;
    auto from = resolved_.find(latest->second);
    if (from == resolved_.end() || !from->second.res) return;
    Resolved& in = from->second;
    if (in.format != HostTextureFormat(dst) || in.width != dst.width || in.height != dst.height) return;
    uint64_t key = ResolvedKey(dst.base, 0);
    Resolved& out = EnsureResolved(key, in.format, in.width, in.height, in.scale);
    if (!out.res) return;
    Transition(in.res.Get(), in.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(out.res.Get(), out.state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(out.res.Get(), in.res.Get());
    latest_[dst.base] = key;
}

// what RAM holds at base after its last resolve: the texture, or the texture with the blocks resolves wrote past it
Resolved* D3D12Backend::CpuSource(uint32_t base) {
    if (auto block = blocks_.find(base); block != blocks_.end()) return &block->second;
    auto latest = latest_.find(base);
    if (latest == latest_.end()) return nullptr;
    auto kept = resolved_.find(latest->second);
    return kept != resolved_.end() && kept->second.res ? &kept->second : nullptr;
}

// from at title size in cpu_texels_, each title texel the box of host texels it covers
bool D3D12Backend::MakeCpuTexels(Resolved& from) {
    MakeResolved(cpu_texels_, from.format, from.width, from.height, 1);
    if (!cpu_texels_.res || !from.res) return false;
    D3D12_RESOURCE_DESC host = from.res->GetDesc();
    Transition(from.res.Get(), from.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(cpu_texels_.res.Get(), cpu_texels_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = Rtv(cpu_texels_.view);
    cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(from.width), float(from.height), 0, 1};
    D3D12_RECT sc{0, 0, LONG(from.width), LONG(from.height)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &sc);
    float uv[4] = {0, 0, from.width * from.scale / host.Width, from.height * from.scale / host.Height};
    Blit(from.res.Get(), from.format, uv, false, true, uint32_t(std::ceil(from.scale)), 1, from.format);
    return true;
}

// cpu_texels_ into a readback buffer, made or grown as needed
bool D3D12Backend::CopyCpuTexels(ComPtr<ID3D12Resource>& buffer, D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
    D3D12_RESOURCE_DESC rd = cpu_texels_.res->GetDesc();
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    if (buffer && buffer->GetDesc().Width < bytes) Release(std::move(buffer));
    if (!buffer) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
        HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&buffer));
        if (FAILED(hr)) return false;
    }
    Transition(cpu_texels_.res.Get(), cpu_texels_.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION to{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    to.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION texels{cpu_texels_.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    cl_->CopyTextureRegion(&to, 0, 0, 0, &texels, nullptr);
    return true;
}

// a resolve to an address the CPU reads: copied for the next lock there, unless the GPU is a whole ring behind
void D3D12Backend::RecordReadBack(ReadBack& rb, uint32_t base, uint64_t seq) {
    Resolved* from = CpuSource(base);
    auto latest = latest_.find(base);
    if (!from || latest == latest_.end() || !MakeCpuTexels(*from)) return;
    uint32_t slot = rb.next;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    if (rb.fence[slot] > fence_->GetCompletedValue() || !CopyCpuTexels(rb.buffer[slot], fp)) return;
    // the lock waits on this submission, not on the frame's
    Kick();
    const Resolved& resolve = resolved_[latest->second];
    rb.seq[slot] = seq;
    rb.fence[slot] = fence_value_;
    rb.next = (slot + 1) % kReadBacks;
    rb.format = resolve.format;
    rb.width = resolve.width;
    rb.height = resolve.height;
    rb.copy_width = from->width;
    rb.copy_height = from->height;
    rb.row_pitch = fp.Footprint.RowPitch;
}

// the host keeps these formats as the guest's bytes
bool CpuReadable(const xenos::TextureFetch& t) {
    const xenos::FormatInfo& fi = xenos::Info(t.format);
    if (fi.block == 1 && fi.convert == xenos::Convert::None) return true;
    static bool logged = false;
    if (!std::exchange(logged, true)) LOGR("D3D12: CPU read of a format %u resolve left out", uint32_t(t.format));
    return false;
}

// the last resolve to a texture the CPU reads: written to guest memory now, after the GPU finished it
void D3D12Backend::WriteResolved(const uint32_t fetch[6]) {
    xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
    auto latest = latest_.find(t.base);
    if (t.mip_min || latest == latest_.end() || !CpuReadable(t)) return;
    // a texture of another size or format at the address replaced the resolve
    const Resolved& resolve = resolved_[latest->second];
    bool same = resolve.format == HostTextureFormat(t) && resolve.width == t.width && resolve.height == t.height;
    Resolved* from = CpuSource(t.base);
    ComPtr<ID3D12Resource> buffer;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    if (!same || !from || !MakeCpuTexels(*from) || !CopyCpuTexels(buffer, fp)) return;
    Submit(true);
    uint8_t* p = nullptr;
    if (SUCCEEDED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&p)))) {
        WriteTitleTexels(p, fp.Footprint.RowPitch, from->width, from->height, t);
        D3D12_RANGE none{0, 0};
        buffer->Unmap(0, &none);
    }
    Release(std::move(buffer));
}

void D3D12Backend::CopyResolve(Target& src, Resolved& dst, const ResolveArgs& r) {
    bool ms = src.samples > 1;
    ID3D12PipelineState* pso = EnsureResolvePipeline(dst.format, ms);
    if (!pso) return;
    uint32_t views = AllocViews(kPsTextures);
    NullViews(views + 1, kPsTextures - 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = src.depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : ReadFormat(src);
    v.ViewDimension = ms ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (r.swap && !src.depth) v.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3);
    v.Texture2D.MipLevels = 1;
    Transition(src.res.Get(), src.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    dev_->CreateShaderResourceView(src.res.Get(), &v, ViewCpu(views));
    Transition(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    // source and destination each in their own host pixels
    float ss = src.scale;
    float cb[8] = {r.rect.x1 * ss, r.rect.y1 * ss, (r.rect.x2 - r.rect.x1) * ss, (r.rect.y2 - r.rect.y1) * ss,
                   float(src.samples), src.depth ? 1.0f : 0.0f, 0, 0};
    D3D12_GPU_VIRTUAL_ADDRESS addr = UploadConstants(cb, sizeof(cb));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = Rtv(dst.view);
    cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    float ds = dst.scale;
    float dw = (r.rect.x2 - r.rect.x1) * ds;
    float dh = (r.rect.y2 - r.rect.y1) * ds;
    D3D12_VIEWPORT vp{r.dst_x * ds, r.dst_y * ds, dw, dh, 0, 1};
    D3D12_RECT sc{0, 0, LONG(std::ceil(dst.width * ds)), LONG(std::ceil(dst.height * ds))};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &sc);
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(kRootVsConsts, addr);
    cl_->SetGraphicsRootConstantBufferView(kRootPsConsts, addr);
    cl_->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    cl_->DrawInstanced(4, 1, 0, 0);
    Unbind();
}

// Present

void D3D12Backend::ResizeSwap() {
    HWND hwnd = static_cast<HWND>(app::Window());
    RECT rc;
    GetClientRect(hwnd, &rc);
    uint32_t w = std::max<LONG>(rc.right - rc.left, 1);
    uint32_t h = std::max<LONG>(rc.bottom - rc.top, 1);
    bool hdr = hdr_display_ && fcip::Get().hdr_output;
    if (w == swap_w_ && h == swap_h_ && hdr == hdr_want_) return;
    Submit(true);
    for (auto& b : bb_) b.Reset();
    hdr_want_ = hdr;
    hdr_out_ = hdr && ResizeBackBuffers(w, h, kHdr10Format, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    if (!hdr_out_) ResizeBackBuffers(w, h, kSwapFormat, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    if (hdr && !hdr_out_) LOGR("Display HDR: the swap chain can't show HDR10, SDR it is");
    for (int i = 0; i < kFrames; i++) {
        swap_->GetBuffer(i, IID_PPV_ARGS(&bb_[i]));
        dev_->CreateRenderTargetView(bb_[i].Get(), nullptr, Rtv(kRtvCount + i));
    }
    swap_w_ = w;
    swap_h_ = h;
}

// false when the swap chain can't present in that colour space
bool D3D12Backend::ResizeBackBuffers(uint32_t w, uint32_t h, DXGI_FORMAT fmt, DXGI_COLOR_SPACE_TYPE space) {
    UINT flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (FAILED(swap_->ResizeBuffers(kFrames, w, h, fmt, flags))) return false;
    UINT support = 0;
    swap_->CheckColorSpaceSupport(space, &support);
    if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return false;
    return SUCCEEDED(swap_->SetColorSpace1(space));
}

// the output the window's display has: a factory made before Windows HDR was switched no longer tells
void D3D12Backend::UpdateHdrDisplay() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(app::Window()), MONITOR_DEFAULTTONEAREST);
    if (mon == hdr_mon_ && factory_->IsCurrent()) return;
    hdr_mon_ = mon;
    ComPtr<IDXGIFactory4> fresh;
    if (!factory_->IsCurrent() && SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fresh)))) factory_ = fresh;
    DXGI_OUTPUT_DESC1 desc{};
    bool found = FindOutput(factory_.Get(), mon, desc);
    hdr_display_ = found && desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    bool known_peak = found && desc.MaxLuminance > 0 && desc.MaxLuminance <= kMaxPeakNits;
    peak_nits_ = known_peak ? desc.MaxLuminance : kDefaultPeakNits;
    paper_nits_ = SdrWhiteNits(mon);
    LOGR("Display HDR: %s, peak %.0f nits, SDR white %.0f nits", hdr_display_ ? "on" : "off", peak_nits_,
         paper_nits_);
}

bool D3D12Backend::CreateOutTarget(int i, DXGI_FORMAT fmt) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(fmt, swap_w_, swap_h_);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    out_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, out_state_[i], nullptr,
                                             IID_PPV_ARGS(&out_[i])))) {
        LOGE("d3d12: no %ux%u HDR10 output target", swap_w_, swap_h_);
        return false;
    }
    dev_->CreateRenderTargetView(out_[i].Get(), nullptr, Rtv(kOutRtv + i));
    return true;
}

// the HDR10 output's targets at the back buffers' size
bool D3D12Backend::EnsureOutTargets() {
    if (out_[kOutFrame] && out_[kOutPanel] && out_w_ == swap_w_ && out_h_ == swap_h_) return true;
    for (auto& o : out_) {
        if (o) Release(std::move(o));
    }
    out_w_ = swap_w_;
    out_h_ = swap_h_;
    return CreateOutTarget(kOutFrame, kOutFrameFormat) && CreateOutTarget(kOutPanel, kSwapFormat);
}

// the front buffer, a resolve or a texture, into the bound target
void D3D12Backend::DrawFront(const xenos::TextureFetch& t, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE target) {
    auto resolved = resolved_.find(ResolvedKey(t.base, 0));
    if (resolved != resolved_.end()) {
        Resolved& r = resolved->second;
        uint32_t w = uint32_t(std::ceil(r.width * r.scale));
        uint32_t h = uint32_t(std::ceil(r.height * r.scale));
        BlitToSwap(r.res.Get(), r.state, r.format, rtv, target, ComponentMapping(t), w, h);
    } else if (Texture* tex = EnsureTexture(t)) {
        BlitToSwap(tex->res.Get(), tex->state, tex->format, rtv, target, ComponentMapping(t), t.width, t.height);
    }
}

// the frame over its box in the window (FrameBox), bars around it
void D3D12Backend::BlitToSwap(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, DXGI_FORMAT fmt, DXGI_FORMAT rtv,
                              D3D12_CPU_DESCRIPTOR_HANDLE target, UINT mapping, uint32_t w, uint32_t h) {
    ID3D12PipelineState* pso = EnsureResolvePipeline(rtv, false, true);
    if (!pso) return;
    D3D12_RESOURCE_STATES* src_state = &state;
    if (fcip::Get().smaa) {
        Transition(src, state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        if (ID3D12Resource* aa = Smaa(src, fmt, w, h)) {
            src = aa;
            src_state = &smaa_state_[2];
        }
        cl_->OMSetRenderTargets(1, &target, FALSE, nullptr);
    }
    ID3D12Resource* lut = GammaLut();
    fcip::Box box = fcip::FrameBox(float(swap_w_), float(swap_h_));
    uint32_t views = AllocViews(kPsTextures);
    ShaderView(lut, kGammaLutFormat, views + 1);
    NullViews(views + 2, kPsTextures - 2);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = fmt;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = mapping;
    v.Texture2D.MipLevels = 1;
    Transition(src, *src_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    dev_->CreateShaderResourceView(src, &v, ViewCpu(views));
    uint32_t mode = std::min(fcip::Get().colour_blind, 3u);
    float cb[20] = {0, 0, float(w), float(h), 1, 0, 0, mode ? 1.0f : 0.0f};
    if (mode) {
        std::array<float, 9> colour = ColourBlindMatrix(mode);
        for (int row = 0; row < 3; row++) std::memcpy(cb + 8 + row * 4, colour.data() + row * 3, 3 * sizeof(float));
    }
    cb[15] = lut ? 1.0f : 0.0f;
    D3D12_GPU_VIRTUAL_ADDRESS addr = UploadConstants(cb, sizeof(cb));
    D3D12_VIEWPORT vp{box.x, box.y, box.w, box.h, 0, 1};
    D3D12_RECT sc{0, 0, LONG(swap_w_), LONG(swap_h_)};
    frame_rect_[0] = uint32_t(box.x);
    frame_rect_[1] = uint32_t(box.y);
    frame_rect_[2] = uint32_t(box.w);
    frame_rect_[3] = uint32_t(box.h);
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &sc);
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(kRootVsConsts, addr);
    cl_->SetGraphicsRootConstantBufferView(kRootPsConsts, addr);
    cl_->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    cl_->SetGraphicsRootDescriptorTable(kRootPsSamplers, LinearSamplers());
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    cl_->DrawInstanced(4, 1, 0, 0);
    Unbind();
}

// src readable: SMAA's blend of it, null when it can't run
ID3D12Resource* D3D12Backend::Smaa(ID3D12Resource* src, DXGI_FORMAT fmt, uint32_t w, uint32_t h) {
    static const std::string hlsl = std::string(kSmaaConfig) + kSmaaHlsl + kSmaaPasses;
    if (!EnsureSmaaLookups()) return nullptr;
    if (!EnsureSmaaTargets(fmt, w, h)) return nullptr;
    if (!DrawSmaaPasses(src, fmt, w, h, hlsl.c_str())) return nullptr;
    return smaa_[2].Get();
}

bool D3D12Backend::EnsureSmaaLookups() {
    // smaa_textures.h: area 160 x 560 in two channels, search 64 x 16 in one
    constexpr SmaaLookup area{DXGI_FORMAT_R8G8_UNORM, 160, 560, 2, kSmaaArea};
    constexpr SmaaLookup search{DXGI_FORMAT_R8_UNORM, 64, 16, 1, kSmaaSearch};
    static_assert(sizeof(kSmaaArea) == area.w * area.h * area.bpp);
    static_assert(sizeof(kSmaaSearch) == search.w * search.h * search.bpp);
    if (smaa_lut_[1]) return true;
    if (!CreateLookupTexture(smaa_lut_[0], area) || !CreateLookupTexture(smaa_lut_[1], search)) {
        smaa_lut_[0].Reset();
        smaa_lut_[1].Reset();
        return false;
    }
    return true;
}

// a lookup texture filled from l's data, left readable
bool D3D12Backend::CreateLookupTexture(ComPtr<ID3D12Resource>& r, const SmaaLookup& l) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(l.fmt, l.w, l.h);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r)))) {
        return false;
    }
    uint32_t row = l.w * l.bpp;
    UploadRows(r.Get(), 0, std::vector<uint8_t>(l.data, l.data + size_t(row) * l.h), row);
    Transition(r.Get(), st, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return true;
}

void D3D12Backend::SetGamma(const uint16_t* ramp) {
    std::copy_n(ramp, ramp_.size(), ramp_.begin());
    ramp_dirty_ = true;
}

// the ramp as 256 texels, null until the title sets one
ID3D12Resource* D3D12Backend::GammaLut() {
    if (!std::exchange(ramp_dirty_, false)) return gamma_lut_.Get();
    std::array<uint16_t, 256 * 4> texels;
    for (uint32_t i = 0; i < 256; i++) {
        texels[i * 4] = ramp_[i];
        texels[i * 4 + 1] = ramp_[256 + i];
        texels[i * 4 + 2] = ramp_[512 + i];
        texels[i * 4 + 3] = 0xFFFF;
    }
    if (gamma_lut_) Release(std::move(gamma_lut_));
    const SmaaLookup l{kGammaLutFormat, 256, 1, 8, reinterpret_cast<const uint8_t*>(texels.data())};
    if (!CreateLookupTexture(gamma_lut_, l)) gamma_lut_.Reset();
    return gamma_lut_.Get();
}

// SMAA's own targets: edges, then blend weights, then the blended frame in the frame's format
constexpr DXGI_FORMAT kSmaaEdgeFormat = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT kSmaaWeightFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

bool D3D12Backend::EnsureSmaaTargets(DXGI_FORMAT fmt, uint32_t w, uint32_t h) {
    if (smaa_[2] && smaa_w_ == w && smaa_h_ == h && smaa_fmt_ == fmt) return true;
    smaa_w_ = smaa_h_ = 0;
    const DXGI_FORMAT f[kSmaaTargets] = {kSmaaEdgeFormat, kSmaaWeightFormat, fmt};
    for (int i = 0; i < kSmaaTargets; i++) {
        if (!CreateSmaaTarget(i, f[i], w, h)) {
            for (auto& r : smaa_) {
                if (r) Release(std::move(r));
            }
            return false;
        }
    }
    smaa_w_ = w;
    smaa_h_ = h;
    smaa_fmt_ = fmt;
    LOGR("D3D12: SMAA %ux%u", w, h);
    return true;
}

bool D3D12Backend::CreateSmaaTarget(int i, DXGI_FORMAT fmt, uint32_t w, uint32_t h) {
    if (smaa_[i]) Release(std::move(smaa_[i]));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(fmt, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    smaa_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
    HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, smaa_state_[i], nullptr,
                                               IID_PPV_ARGS(&smaa_[i]));
    if (FAILED(hr)) return false;
    dev_->CreateRenderTargetView(smaa_[i].Get(), nullptr, SmaaView(i));
    return true;
}

// edges, blend weights, then the blend of src into smaa_[2], left readable
bool D3D12Backend::DrawSmaaPasses(ID3D12Resource* src, DXGI_FORMAT fmt, uint32_t w, uint32_t h, const char* hlsl) {
    // edge detection discards where there is no edge, so the edges start clear each frame
    const float clear[4] = {};
    float p[8] = {1.0f / w, 1.0f / h, float(w), float(h)};
    Transition(smaa_[0].Get(), smaa_state_[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(SmaaView(0), clear, 0, nullptr);
    ID3D12Resource* const edges[3] = {src, nullptr, nullptr};
    const DXGI_FORMAT edges_fmt[3] = {fmt, fmt, fmt};
    if (!Pass(hlsl, "vs_edges", "smaa_edges", kSmaaEdgeFormat, SmaaView(0), w, h, edges, edges_fmt, p, -1)) {
        return false;
    }
    Transition(smaa_[0].Get(), smaa_state_[0], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(smaa_[1].Get(), smaa_state_[1], D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(SmaaView(1), clear, 0, nullptr);
    ID3D12Resource* const weights[3] = {smaa_[0].Get(), smaa_lut_[0].Get(), smaa_lut_[1].Get()};
    const DXGI_FORMAT weights_fmt[3] = {kSmaaEdgeFormat, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8_UNORM};
    if (!Pass(hlsl, "vs_weights", "smaa_weights", kSmaaWeightFormat, SmaaView(1), w, h, weights, weights_fmt, p, -1)) {
        return false;
    }
    Transition(smaa_[1].Get(), smaa_state_[1], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(smaa_[2].Get(), smaa_state_[2], D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* const blend[3] = {src, smaa_[1].Get(), nullptr};
    const DXGI_FORMAT blend_fmt[3] = {fmt, kSmaaWeightFormat, fmt};
    if (!Pass(hlsl, "vs_blend", "smaa_blend", fmt, SmaaView(2), w, h, blend, blend_fmt, p, -1)) return false;
    Transition(smaa_[2].Get(), smaa_state_[2], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return true;
}

void D3D12Backend::RenderUi() {
    std::lock_guard lock(app::UiLock());
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    if (app::kGame.ui) app::kGame.ui(fps_);
    ImGui::Render();
    ID3D12DescriptorHeap* uh[] = {ui_heap_.Get()};
    cl_->SetDescriptorHeaps(1, uh);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cl_.Get());
}

// HDR10: the frame and the panel into their own targets, then both into the back buffer, the panel at SDR white
void D3D12Backend::PresentHdr(const xenos::TextureFetch& t, D3D12_CPU_DESCRIPTOR_HANDLE bb) {
    D3D12_CPU_DESCRIPTOR_HANDLE frame = Rtv(kOutRtv + kOutFrame);
    D3D12_CPU_DESCRIPTOR_HANDLE panel = Rtv(kOutRtv + kOutPanel);
    float black[4] = {0, 0, 0, 1};
    float clear[4] = {0, 0, 0, 0};
    for (int i = 0; i < kOutTargets; i++) Transition(out_[i].Get(), out_state_[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(frame, black, 0, nullptr);
    cl_->ClearRenderTargetView(panel, clear, 0, nullptr);
    cl_->OMSetRenderTargets(1, &frame, FALSE, nullptr);
    DrawFront(t, kOutFrameFormat, frame);
    if (ext_) ext_->Presenting(*this);
    cl_->OMSetRenderTargets(1, &panel, FALSE, nullptr);
    RenderUi();
    Begin();  // RenderUi left ImGui's heap and root signature bound
    for (int i = 0; i < kOutTargets; i++) {
        Transition(out_[i].Get(), out_state_[i], D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    }
    ID3D12Resource* const src[3] = {out_[kOutFrame].Get(), out_[kOutPanel].Get(), nullptr};
    const DXGI_FORMAT fmt[3] = {kOutFrameFormat, kSwapFormat, kSwapFormat};
    float p[8] = {paper_nits_, peak_nits_, 0, 0, 0, 0, 0, 0};
    Pass(kHdrHlsl, "hdr10", kHdr10Format, bb, swap_w_, swap_h_, src, fmt, p, -1);
}

// the frame and the UI into the back buffer, then shown
void D3D12Backend::ShowFrame(const xenos::TextureFetch& t) {
    uint32_t bi = swap_->GetCurrentBackBufferIndex();
    D3D12_RESOURCE_STATES bs = D3D12_RESOURCE_STATE_PRESENT;
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Rtv(kRtvCount + bi);
    float black[4] = {0, 0, 0, 1};
    cl_->ClearRenderTargetView(rh, black, 0, nullptr);
    if (!hdr_out_) {
        cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
        DrawFront(t, kSwapFormat, rh);
        if (ext_) ext_->Presenting(*this);
        RenderUi();
    } else if (EnsureOutTargets()) {
        PresentHdr(t, rh);
    }
    if (generation_swap_ && hudless_.used == presents_) DrawHudless(t);
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_PRESENT);
    Submit(false);
    bool vsync = app::Get().vsync;
    if (generation_swap_ && upscale_.configured != presents_) ConfigureGeneration(false);
    HRESULT hr = swap_->Present(vsync ? 1 : 0, !vsync && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (FAILED(hr) && !std::exchange(present_failed_, true)) {
        uint32_t why = uint32_t(dev_->GetDeviceRemovedReason());
        LOGE("D3D12: present failed %08X, device removed for %08X", uint32_t(hr), why);
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) lost_ = true;
}

void D3D12Backend::Present(const uint32_t front[6]) {
    xenos::TextureFetch t = xenos::DecodeTextureFetch(front);
    if (cap_) {
        FinishCapture(t);
    } else if (g_capture.exchange(false)) {
        StartCapture();
    }
    UpdateHdrDisplay();
    if (GenerationWanted() != generation_wanted_) RecreateSwapChain();
    latency::Enable(generation_swap_);
    ResizeSwap();
    ShowFrame(t);
    latency::Submitted(latency_fence_, CurrentFrame().fence);

    for (const UploadChunk& c : CurrentFrame().ring.list) g_perf.upload_bytes += c.used;
    presents_++;
    frame_++;
    HashAhead();
    frame_textures_.clear();
    Frame& next = CurrentFrame();
    WaitFence(next.fence);
    next.alloc->Reset();
    next.garbage.clear();
    Recycle(next.ring);
    Recycle(next.texels);
    if (texturedumper::Update()) ReleasePackTextures();
    upload_epoch_++;
    next.views = 0;
    cl_->Reset(next.alloc.Get(), nullptr);
    Begin();
    DropIdleShadowMaps();
    caster_draws_.clear();
    gi_.draws.clear();
    gi_.capture = false;
    gi_.mode = 0;
    casters_used_ = 0;
    caster_slots_ = 0;
    casters_built_ = 0;
    std::erase_if(ray_shadows_, [&](auto& entry) {
        if (frame_ - entry.second.frame <= kRayIdleFrames) return false;
        Release(std::move(entry.second.bottom));
        Release(std::move(entry.second.top));
        return true;
    });

    fps_frames_++;
    auto now = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(now - fps_start_).count();
    if (secs >= 0.5) {
        fps_ = fps_frames_ / secs;
        fps_frames_ = 0;
        fps_start_ = now;
    }
    if (diag::Perf()) LogPerf();
    if (BaseScale() != scale_ || SceneScale() != scene_scale_) {
        Submit(true);
        DropTargets();
        scale_ = BaseScale();
        scene_scale_ = SceneScale();
        upscale_.reset = true;
        if (ext_) ext_->Reset(*this);
        LOGR("D3D12: render scale %.3f", scale_);
    }
    if (app::Get().msaa != msaa_set_) {
        Submit(true);
        DropTargets();
        msaa_set_ = app::Get().msaa;
        msaa_ = Samples(msaa_set_);
        if (ext_) ext_->Reset(*this);
    }
    if (ext_ && ext_->Settings()) {
        Submit(true);
        DropTargets();
        ext_->Reset(*this);
    }
}

// Extension passes

// the draw state set since is set again by the next draw
void D3D12Backend::Unbind() {
    std::fill(std::begin(const_gpu_), std::end(const_gpu_), 0);
    binds_ = {};
}

// a copy of the target to read while drawing to it; a multisampled one is resolved into it
ID3D12Resource* D3D12Backend::Feedback(Target& t) {
    if (t.depth) return nullptr;
    bool ms = t.samples > 1;
    if (!t.fb) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = t.res->GetDesc();
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        d.SampleDesc.Count = 1;
        if (ms) d.Format = t.fmt;
        t.fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.fb_state, nullptr,
                                                 IID_PPV_ARGS(&t.fb)))) {
            return nullptr;
        }
    }
    auto read = ms ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
    auto write = ms ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(t.res.Get(), t.state, read);
    Transition(t.fb.Get(), t.fb_state, write);
    if (ms)
        cl_->ResolveSubresource(t.fb.Get(), 0, t.res.Get(), 0, t.fmt);
    else
        cl_->CopyResource(t.fb.Get(), t.res.Get());
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return t.fb.Get();
}

// a full screen pipeline of hlsl's vs and entry, kept by its source; null when it cannot be made
ID3D12PipelineState* D3D12Backend::EnsurePassPipeline(const std::string& hlsl, const char* vs_entry, const char* entry,
                                                      DXGI_FORMAT rtv, float blend) {
    uint64_t seed = uint64_t(rtv) << 1 | (blend >= 0 ? 1 : 0);
    uint64_t key = Hash64(entry, std::strlen(entry), Hash64(hlsl.data(), hlsl.size(), seed));
    key = Hash64(vs_entry, std::strlen(vs_entry), key);
    auto& pso = pass_pipelines_[key];
    if (pso) return pso.Get();
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    if (!CompileHlsl(std::string("#define ") + vs_entry + " main\n" + hlsl, L"vs_6_0", vs)) return nullptr;
    if (!CompileHlsl(std::string("#define ") + entry + " main\n" + hlsl, L"ps_6_0", ps)) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs.data(), vs.size()};
    d.PS = {ps.data(), ps.size()};
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (blend >= 0) {
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtv;
    d.SampleDesc.Count = 1;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

void D3D12Backend::ShaderView(ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t slot) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = res ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(res, &v, ViewCpu(slot));
}

// one triangle over the viewport: p in b1, the views table from t0, s0 linear and s1 point, both clamped
// s0 linear, s1 point, both clamped
D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::LinearSamplers() {
    D3D12_SAMPLER_DESC linear{};
    linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linear.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_SAMPLER_DESC point = linear;
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    return EnsureSamplers({linear, point});
}

void D3D12Backend::FullScreen(ID3D12PipelineState* pso, uint32_t views, const float p[8]) {
    D3D12_GPU_DESCRIPTOR_HANDLE samplers = LinearSamplers();
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(kRootFlow, UploadConstants(p, 8 * sizeof(float)));
    cl_->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    cl_->SetGraphicsRootDescriptorTable(kRootPsSamplers, samplers);
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(3, 1, 0, 0);
    Unbind();
}

void D3D12Backend::Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha,
                        uint32_t taps, float mul, DXGI_FORMAT rtv) {
    ID3D12PipelineState* pso = EnsurePassPipeline(kBlitHlsl, "vs", "blit", rtv, -1);
    if (!pso) return;
    uint32_t views = AllocViews(kPsTextures);
    ShaderView(src, fmt, views);
    NullViews(views + 1, kPsTextures - 1);
    float p[8] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3], gamma ? 1.0f : 0.0f, alpha ? 1.0f : 0.0f, float(taps),
                  mul};
    FullScreen(pso, views, p);
}

bool D3D12Backend::Pass(const char* hlsl, const char* vs_entry, const char* entry, DXGI_FORMAT rtv,
                        D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w, uint32_t h, ID3D12Resource* const src[3],
                        const DXGI_FORMAT fmt[3], const float p[8], float blend) {
    ID3D12PipelineState* pso = EnsurePassPipeline(hlsl, vs_entry, entry, rtv, blend);
    if (!pso) return false;
    uint32_t views = AllocViews(kPsTextures);
    for (uint32_t i = 0; i < 3; i++) ShaderView(src[i], fmt[i], views + i);
    NullViews(views + 3, kPsTextures - 3);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &sc);
    if (blend >= 0) {
        float f[4] = {blend, blend, blend, blend};
        cl_->OMSetBlendFactor(f);
    }
    FullScreen(pso, views, p);
    return true;
}

// Capture

// F3: each pixel texture the draw reads, from a resolve or guest memory
void D3D12Backend::CapTextures(const State& s, const ShaderInfo& ps) {
    for (uint32_t i = 0; i < ps.textures.size(); i++) {
        uint32_t fetch[6];
        ReadFetch(s, ps.textures[i].fetch, fetch);
        xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
        bool resolve = FindResolved(t, ps.textures[i], ShaderStage::Pixel, i) != nullptr;
        std::fprintf(cap_, "     t%u %08X %ux%u format %u %s\n", i, t.base, t.width, t.height, uint32_t(t.format),
                     resolve ? "resolve" : "memory");
    }
}

void D3D12Backend::StartCapture() {
    // without XEX_CAPTURE_DIR, beside the exe
    std::filesystem::path root = diag::CaptureDir();
    if (root.empty()) root = app::ExeDir() / "captures";
    cap_dir_ = root / ("frame_" + std::to_string(presents_));
    std::error_code ec;
    std::filesystem::create_directories(cap_dir_, ec);
    cap_ = _wfopen((cap_dir_ / "draws.txt").c_str(), L"w");
    cap_i_ = 0;
    cap_rt_ = nullptr;
    if (cap_) LOGR("capture: frame %llu into %ls", static_cast<unsigned long long>(presents_), cap_dir_.c_str());
}

// the frame ends: its last target and the picture presented saved
void D3D12Backend::FinishCapture(const xenos::TextureFetch& front) {
    CapStep(nullptr);
    auto resolved = resolved_.find(ResolvedKey(front.base, 0));
    if (resolved != resolved_.end()) {
        Resolved& r = resolved->second;
        uint32_t w = uint32_t(std::ceil(r.width * r.scale));
        uint32_t h = uint32_t(std::ceil(r.height * r.scale));
        CapSave(r.res.Get(), r.state, r.format, 1, false, w, h, 1, "present");
    }
    std::fclose(cap_);
    cap_ = nullptr;
    LOGR("capture: %u steps saved", cap_i_);
}

// the frame moves to another colour target: save the one it leaves
void D3D12Backend::CapStep(Target* rt) {
    if (rt == cap_rt_) return;
    if (cap_rt_) {
        char name[48];
        std::snprintf(name, sizeof(name), "%04u_%u_%ux%u", cap_i_, cap_rt_->surface.base, cap_rt_->width,
                      cap_rt_->height);
        CapSave(*cap_rt_, name, cap_rt_->range);
    }
    cap_rt_ = rt;
}

void D3D12Backend::CapSave(Target& t, const std::string& name, float mul) {
    DXGI_FORMAT view = t.depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : ReadFormat(t);
    CapSave(t.res.Get(), t.state, view, t.samples, t.depth, t.w, t.h, t.depth ? 1 : mul, name);
}

void D3D12Backend::Capture(Target& t, const char* tag, float mul) {
    if (!cap_) return;
    char name[48];
    std::snprintf(name, sizeof(name), "%04u_%s_%u", cap_i_++, tag, t.surface.base);
    CapSave(t, name, mul);
}

// drawn into an 8 bit copy, read back and written as a BMP; waits for the GPU
void D3D12Backend::CapSave(ID3D12Resource* res, D3D12_RESOURCE_STATES& state, DXGI_FORMAT view, uint32_t samples,
                           bool depth, uint32_t w, uint32_t h, float mul, const std::string& name, UINT mapping) {
    constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;
    ID3D12PipelineState* pso = EnsureResolvePipeline(kBgra, samples > 1);
    if (!pso || !w || !h || free_rtv_.empty()) return;
    ComPtr<ID3D12Resource> copy;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kBgra, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_STATES copy_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, copy_state, nullptr, IID_PPV_ARGS(&copy))))
        return;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT64 total = 0;
    dev_->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ComPtr<ID3D12Resource> readback;
    D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(total);
    if (FAILED(dev_->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&readback))))
        return;
    uint32_t rtv = free_rtv_.back();
    dev_->CreateRenderTargetView(copy.Get(), nullptr, Rtv(rtv));
    uint32_t views = AllocViews(kPsTextures);
    NullViews(views + 1, kPsTextures - 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = view;
    v.ViewDimension = samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = mapping;
    v.Texture2D.MipLevels = 1;
    Transition(res, state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    dev_->CreateShaderResourceView(res, &v, ViewCpu(views));
    float cb[8] = {0, 0, float(w), float(h), float(samples), depth ? 1.0f : 0.0f, mul, 0};
    D3D12_GPU_VIRTUAL_ADDRESS addr = UploadConstants(cb, sizeof(cb));
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Rtv(rtv);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &sc);
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(kRootVsConsts, addr);
    cl_->SetGraphicsRootConstantBufferView(kRootPsConsts, addr);
    cl_->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    cl_->DrawInstanced(4, 1, 0, 0);
    Transition(copy.Get(), copy_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{copy.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Submit(true);
    uint8_t* p = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return;
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; y++) std::memcpy(&px[size_t(y) * w * 4], p + size_t(y) * fp.Footprint.RowPitch, w * 4);
    readback->Unmap(0, nullptr);
    WriteBmp(cap_dir_ / (name + ".bmp"), w, h, px);
}

// F3: a float texture's values that are not finite, counted into draws.txt; waits for the GPU
void D3D12Backend::CapFinite(ID3D12Resource* res, D3D12_RESOURCE_STATES& state, const char* what) {
    D3D12_RESOURCE_DESC d = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows = 0;
    UINT64 row_bytes = 0;
    UINT64 total = 0;
    dev_->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    DXGI_FORMAT f = fp.Footprint.Format;
    bool half = f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R16_FLOAT;
    bool single = f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_R32G32_FLOAT;
    if (!half && !single) {
        std::fprintf(cap_, "%s: format %d, not float\n", what, int(f));
        return;
    }
    ComPtr<ID3D12Resource> readback;
    D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(total);
    if (FAILED(dev_->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&readback))))
        return;
    D3D12_RESOURCE_STATES was = state;
    Transition(res, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(res, state, was);
    Submit(true);
    uint8_t* p = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return;
    uint32_t size = half ? 2 : 4;
    uint32_t pixel = uint32_t(row_bytes / fp.Footprint.Width);
    uint64_t bad = 0;
    uint32_t first_x = 0;
    uint32_t first_y = 0;
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t* row = p + size_t(y) * fp.Footprint.RowPitch;
        for (uint32_t i = 0; i < row_bytes; i += size) {
            uint32_t v = 0;
            std::memcpy(&v, row + i, size);
            bool finite = half ? (v & 0x7C00) != 0x7C00 : (v & 0x7F800000) != 0x7F800000;
            if (finite) continue;
            if (!bad) {
                first_x = i / pixel;
                first_y = y;
            }
            bad++;
        }
    }
    readback->Unmap(0, nullptr);
    std::fprintf(cap_, "%s: format %d, %llu values not finite, first at %u,%u\n", what, int(f),
                 static_cast<unsigned long long>(bad), first_x, first_y);
}

// Queries

void D3D12Backend::LeftOut() {
    NoteLeftOut();  // diag
    if (!open_queries_) return;
    for (Query& q : queries_) q.missed = q.missed || q.open;
}

void D3D12Backend::BeginQuery(uint32_t q) {
    q %= kQueryCount;
    if (!queries_[q].open) open_queries_++;
    queries_[q] = {0, true, false};
    cl_->BeginQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
}

void D3D12Backend::EndQuery(uint32_t q) {
    q %= kQueryCount;
    if (!queries_[q].open) return;
    queries_[q].open = false;
    open_queries_--;
    cl_->EndQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
    cl_->ResolveQueryData(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, q, 1, query_read_.Get(), q * 8ull);
    // resolved in the next submission
    queries_[q].fence = fence_value_ + 1;
}

bool D3D12Backend::QueryResult(uint32_t q, uint32_t& samples) {
    q %= kQueryCount;
    const Query& query = queries_[q];
    if (query.open || !query.fence) return false;
    if (query.missed) {
        samples = kAllSeen;
        return true;
    }
    // a result of the frame still being recorded: the GPU gets that much, the title polls again as on the console
    if (query.fence > fence_value_) Kick();
    if (fence_->GetCompletedValue() < query.fence) return false;
    D3D12_RANGE range{q * 8ull, q * 8ull + 8};
    uint64_t* p = nullptr;
    if (FAILED(query_read_->Map(0, &range, reinterpret_cast<void**>(&p)))) return false;
    samples = uint32_t(std::min<uint64_t>(p[q], UINT32_MAX));
    D3D12_RANGE none{0, 0};
    query_read_->Unmap(0, &none);
    return true;
}

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<D3D12Backend>(); }

void KeepTranslation(uint64_t shader, const ShaderOptions& opt, const ShaderInfo& info, const wchar_t* profile,
                     const std::string& hlsl) {
    Translated t{info, profile, KeyHlsl(hlsl, profile)};
    std::lock_guard lock(g_translated_lock);
    g_translated.try_emplace(VariantKey(shader, opt), std::move(t));
}

size_t ListedPipelineCount() { return PipelineList().size(); }

std::vector<uint64_t> ListedShaders() {
    std::vector<uint64_t> hashes;
    for (const ListedPipeline& e : PipelineList()) {
        hashes.push_back(e.vs_shader);
        if (e.ps_shader) hashes.push_back(e.ps_shader);
    }
    return hashes;
}

const std::vector<size_t>& ListedWith(uint64_t vs_shader, uint64_t ps_shader) {
    auto pair = [](uint64_t vs, uint64_t ps) { return Hash64(&ps, sizeof(ps), vs); };
    static const std::unordered_map<uint64_t, std::vector<size_t>> by_pair = [&] {
        std::unordered_map<uint64_t, std::vector<size_t>> m;
        const std::vector<ListedPipeline>& list = PipelineList();
        for (size_t i = 0; i < list.size(); i++) m[pair(list[i].vs_shader, list[i].ps_shader)].push_back(i);
        return m;
    }();
    static const std::vector<size_t> none;
    auto it = by_pair.find(pair(vs_shader, ps_shader));
    return it == by_pair.end() ? none : it->second;
}

bool ListedDrawn(size_t i) { return DrawnNow(PipelineList()[i]); }

Listed BuildListedPipeline(size_t i, ShaderTarget target) {
    const ListedPipeline& e = PipelineList()[i];
    if (!DrawnNow(e)) return Listed::Skipped;
    const std::vector<uint32_t>* vs_code = d3d::ArchiveCode(e.vs_shader);
    const std::vector<uint32_t>* ps_code = e.ps_shader ? d3d::ArchiveCode(e.ps_shader) : nullptr;
    // a shader not in shaders.dat, compiled by the game at runtime
    if (!vs_code || (e.ps_shader && !ps_code)) return Listed::Missing;
    if (target == ShaderTarget::Dxil) return BuildListed(e, *vs_code, ps_code);
    return ListedCompiled(e, *vs_code, ps_code, target);
}

void NoteResolve(uint32_t base) {
    std::lock_guard lock(g_cpu.lock);
    g_cpu.issued[base]++;
}

void NoteFrame() {
    std::lock_guard lock(g_cpu.lock);
    for (auto& [base, rb] : g_cpu.read) {
        auto issued = g_cpu.issued.find(base);
        uint64_t count = issued == g_cpu.issued.end() ? 0 : issued->second;
        rb.frame_before = rb.last_frame;
        rb.last_frame = count - rb.frame_start;
        rb.frame_start = count;
    }
}

bool IsResolve(const uint32_t fetch[6]) {
    uint32_t base = xenos::DecodeTextureFetch(fetch).base;
    std::lock_guard lock(g_cpu.lock);
    return g_cpu.issued.contains(base);
}

// as the console's lock: waits for the GPU to finish the last resolve there, then the CPU sees it in guest memory.
// An address resolved the same number of times every frame is read a frame late, the same resolve of the frame before,
// so the title records ahead of the GPU instead of in step.
bool ApplyReadBack(const uint32_t fetch[6]) {
    xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
    std::unique_lock lock(g_cpu.lock);
    auto issued = g_cpu.issued.find(t.base);
    if (issued == g_cpu.issued.end() || t.mip_min || !CpuReadable(t)) return true;
    uint64_t want = issued->second;
    // copied at every resolve from now on
    ReadBack& seen = g_cpu.read.try_emplace(t.base).first->second;
    uint64_t per_frame = seen.last_frame;
    bool steady = per_frame >= 1 && per_frame < kReadBacks && per_frame == seen.frame_before;
    bool in_frame = want > per_frame && want - seen.frame_start <= per_frame;
    if (steady && in_frame) want -= per_frame;
    g_cpu.ran.wait(lock, [&] { return g_cpu.done[t.base] >= want; });
    auto read = g_cpu.read.find(t.base);
    if (read == g_cpu.read.end()) return true;
    ReadBack& rb = read->second;
    auto slot = std::find(std::begin(rb.seq), std::end(rb.seq), want) - std::begin(rb.seq);
    if (slot == kReadBacks) return false;
    // a texture of another size or format at the address replaced the resolve
    bool same = rb.format == HostTextureFormat(t) && rb.width == t.width && rb.height == t.height;
    if (!same) return true;
    if (rb.copy[slot]) {
        rb.copy[slot]->Write(t);
        return true;
    }
    g_cpu.fence->SetEventOnCompletion(rb.fence[slot], nullptr);
    uint8_t* p = nullptr;
    if (FAILED(rb.buffer[slot]->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return true;
    WriteTitleTexels(p, rb.row_pitch, rb.copy_width, rb.copy_height, t);
    D3D12_RANGE none{0, 0};
    rb.buffer[slot]->Unmap(0, &none);
    return true;
}

uint64_t QueueCopy(const uint32_t dst[6]) {
    xenos::TextureFetch t = xenos::DecodeTextureFetch(dst);
    std::lock_guard lock(g_cpu.lock);
    if (t.base && !t.mip_min) g_cpu.issued.erase(t.base);
    return ++g_cpu.queued;
}

void WaitCopy(uint64_t n) {
    std::unique_lock lock(g_cpu.lock);
    g_cpu.ran.wait(lock, [&] { return g_cpu.run >= n; });
}

void ResolveRan(uint32_t base, const std::function<std::shared_ptr<ReadCopy>()>& copy) {
    {
        std::lock_guard lock(g_cpu.lock);
        uint64_t seq = ++g_cpu.done[base];
        auto read = g_cpu.read.find(base);
        std::shared_ptr<ReadCopy> made = read != g_cpu.read.end() ? copy() : nullptr;
        if (made) {
            ReadBack& rb = read->second;
            uint32_t slot = rb.next;
            rb.format = made->format;
            rb.width = made->width;
            rb.height = made->height;
            rb.copy[slot] = std::move(made);
            rb.seq[slot] = seq;
            rb.next = (slot + 1) % kReadBacks;
        }
    }
    g_cpu.ran.notify_all();
}

void CopyRan(uint32_t dst_base) {
    {
        std::lock_guard lock(g_cpu.lock);
        if (dst_base) {
            g_cpu.done.erase(dst_base);
            g_cpu.read.erase(dst_base);
        }
        g_cpu.run++;
    }
    g_cpu.ran.notify_all();
}

void DropReadBacks() {
    std::lock_guard lock(g_cpu.lock);
    for (auto& [base, rb] : g_cpu.read) {
        for (uint32_t i = 0; i < kReadBacks; i++) {
            rb.buffer[i].Reset();
            rb.copy[i].reset();
            rb.seq[i] = 0;
            rb.fence[i] = 0;
        }
    }
    g_cpu.fence = nullptr;
}

}  // namespace gpu
