// HLSL of the renderers' own passes
#pragma once

namespace gpu {

inline constexpr char kResolveHlsl[] = R"(
cbuffer R : register(b0) { float4 src_rect; float4 opts; float4 colour[3]; };
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2(id & 1, id >> 1);
    o.p = float4(t.x * 2 - 1, 1 - t.y * 2, 0, 1);
    o.uv = src_rect.xy + t * src_rect.zw;
    return o;
}
#if MS
Texture2DMS<float4> img : register(t0);
#else
Texture2D<float4> img : register(t0);
SamplerState ls : register(s0);
#endif
#if FILTER
// the title's gamma ramp, read between its 256 entries
Texture2D<float4> ramp : register(t1);
float3 Ramp(float3 c) {
    float3 u = (saturate(c) * 255 + 0.5) / 256;
    float r = ramp.SampleLevel(ls, float2(u.r, 0.5), 0).r;
    float g = ramp.SampleLevel(ls, float2(u.g, 0.5), 0).g;
    float b = ramp.SampleLevel(ls, float2(u.b, 0.5), 0).b;
    return float3(r, g, b);
}
#endif
float4 ps(O i) : SV_Target {
    int2 at = int2(i.uv);
#if MS
    float4 c = 0;
    for (uint s = 0; s < uint(opts.x); s++) c += img.Load(at, s);
    c /= opts.x;
#elif FILTER
    float2 size;
    img.GetDimensions(size.x, size.y);
    float4 c = img.SampleLevel(ls, i.uv / size, 0);
#else
    float4 c = img.Load(int3(at, 0));
#endif
    c = opts.y != 0 ? c.xxxx : c;
    c.rgb *= opts.z != 0 ? opts.z : 1;
#if FILTER
    if (colour[1].w > 0) c.rgb = Ramp(c.rgb);
#endif
    // opts.w: the rows hold a colour matrix, applied to linear colour
    if (opts.w > 0) {
        float3x3 m = float3x3(colour[0].xyz, colour[1].xyz, colour[2].xyz);
        c.rgb = pow(saturate(mul(m, pow(saturate(c.rgb), 2.2))), 1 / 2.2);
    }
    return c;
}
)";

// Context::Blit: taps per axis averaged, colour times mul, sRGB encoded when asked
// HDR10 output: the frame with the panel over it, its highlights stretched towards the display's peak
// AMD CAS around ffx_a.h and ffx_cas.h: the upscaled frame sharpened in place, a pixel each
inline constexpr char kCasDefines[] = "#define A_GPU 1\n#define A_HLSL 1\n";
inline constexpr char kCasLoad[] = R"(
cbuffer P : register(b1) { uint4 const1; float4 alpha_shift; };
Texture2D img : register(t0);
Texture2D scene : register(t1);
SamplerState ls : register(s0);
AF3 CasLoad(ASU2 p) { return img.Load(int3(p, 0)).rgb; }
void CasInput(inout AF1 r, inout AF1 g, inout AF1 b) {}
)";
inline constexpr char kCasPass[] = R"(
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 cas(O i) : SV_Target {
    AF3 c;
    // sharpening only reads no scaling constants
    CasFilter(c.r, c.g, c.b, AU2(i.p.xy), AU4(0, 0, 0, 0), const1, true);
    // FSR keeps no alpha, which holds the game's glow mask: the scene's own, unjittered
    float2 size;
    img.GetDimensions(size.x, size.y);
    return float4(c, scene.SampleLevel(ls, i.p.xy / size + alpha_shift.xy, 0).a);
}
)";

inline constexpr char kHdrHlsl[] = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D frame : register(t0);
Texture2D ui : register(t1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = t;
    return o;
}
static const float3 kLum = float3(0.2126, 0.7152, 0.0722);
static const float3x3 k709To2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
// gamma 2.2 as SDR monitors show it; sRGB's linear toe lifts the darks, Windows decodes SDR with it (p0.z)
float3 to_linear(float3 c) {
    if (p0.z <= 0) return pow(c, 2.2);
    return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c));
}
// inverse Reinhard on luminance so hues keep: the brighter, the more it gains, white reaches most
float3 expand(float3 c, float most) {
    return c / (1 - dot(c, kLum) * (1 - 1 / most));
}
float3 pq(float3 nits) {
    float3 y = pow(saturate(nits / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}
// p0: SDR white nits, peak nits, SDR output
float4 hdr10(O i) : SV_Target {
    int3 px = int3(i.p.xy, 0);
    float3 f = min(expand(to_linear(frame.Load(px).rgb), max(p0.y / p0.x, 1)) * p0.x, p0.y);
    float4 u = ui.Load(px);
    float3 panel = to_linear(u.a > 0 ? u.rgb / u.a : 0) * p0.x;
    return float4(pq(mul(k709To2020, lerp(f, panel, u.a))), 1);
}
)";

inline constexpr char kSmaaConfig[] = R"(
cbuffer P : register(b1) { float4 metrics; };
#define SMAA_RT_METRICS metrics
#define SMAA_CUSTOM_SL
#define SMAA_THRESHOLD 0.05
#define SMAA_MAX_SEARCH_STEPS 16
#define SMAA_MAX_SEARCH_STEPS_DIAG 8
#define SMAA_CORNER_ROUNDING 25
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)
#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
)";

// after kSmaaHlsl: edges from the frame's luma, blend weights from edges, area and search, then the frame blended
inline constexpr char kSmaaPasses[] = R"(
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
struct SmaaEdgeV { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o[3] : TEXCOORD1; };
struct SmaaWeightV { float4 p : SV_Position; float2 uv : TEXCOORD0; float2 pix : TEXCOORD1; float4 o[3] : TEXCOORD2; };
struct SmaaBlendV { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o : TEXCOORD1; };
float4 corner(uint id, out float2 uv) {
    uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
SmaaEdgeV vs_edges(uint id : SV_VertexID) {
    SmaaEdgeV o;
    o.p = corner(id, o.uv);
    SMAAEdgeDetectionVS(o.uv, o.o);
    return o;
}
SmaaWeightV vs_weights(uint id : SV_VertexID) {
    SmaaWeightV o;
    o.p = corner(id, o.uv);
    SMAABlendingWeightCalculationVS(o.uv, o.pix, o.o);
    return o;
}
SmaaBlendV vs_blend(uint id : SV_VertexID) {
    SmaaBlendV o;
    o.p = corner(id, o.uv);
    SMAANeighborhoodBlendingVS(o.uv, o.o);
    return o;
}
float4 smaa_edges(SmaaEdgeV i) : SV_Target { return float4(SMAALumaEdgeDetectionPS(i.uv, i.o, tex0), 0, 0); }
float4 smaa_weights(SmaaWeightV i) : SV_Target { return SMAABlendingWeightCalculationPS(i.uv, i.pix, i.o, tex0, tex1, tex2, 0); }
float4 smaa_blend(SmaaBlendV i) : SV_Target { return SMAANeighborhoodBlendingPS(i.uv, i.o, tex0, tex1); }
)";

// the scene's view space from its depth, shared by ambient occlusion and global illumination
inline constexpr char kViewHlsl[] = R"(
cbuffer A : register(b1) {
    float4 proj;
    float4 zp;
    float4 ndc;
    float4 vp;
    float4 opt;
    float4 fog;
    float4 fogcolor;
    float4 amb;
    float4 sun[4];
    float4 height;
    float4 suncolour;
    float4 terrain[2];
    float4 indoor_world[2];    // the fog's FogIndoors
    float4 indoors;
    float4 indoor_box[16];
    float4 indoor_points[32];
};
#ifdef MS
Texture2DMS<float> depth : register(t0);
float Raw(int2 p) { return depth.Load(p, 0); }
#else
Texture2D<float> depth : register(t0);
float Raw(int2 p) { return depth.Load(int3(p, 0)); }
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
// view space position of a pixel, z the view distance. proj: 1 / scale xy, centre xy; zp: z = x / (raw - y) of the
// host's depth; ndc: a pixel centre to the title's ndc; vp: the scissor in pixels
float3 View(float2 px) {
    int2 p = clamp(int2(px), int2(vp.xy), int2(vp.xy + vp.zw) - 1);
    float z = zp.x / (Raw(p) - zp.y);
    float2 n = (p + 0.5) * ndc.xy + ndc.zw;
    return float3((n - proj.zw) * proj.xy * z, z);
}
// pixels a world radius spans at view distance z
float2 Span(float z) { return opt.x / (proj.xy * z * abs(ndc.xy)); }
// normal from the nearer neighbour each way: no bend over depth edges
float3 Normal(float2 pos, float3 c) {
    float3 l = View(pos - float2(1, 0));
    float3 r = View(pos + float2(1, 0));
    float3 u = View(pos - float2(0, 1));
    float3 d = View(pos + float2(0, 1));
    float3 dx = abs(r.z - c.z) < abs(c.z - l.z) ? r - c : c - l;
    float3 dy = abs(d.z - c.z) < abs(c.z - u.z) ? d - c : c - u;
    return normalize(cross(dx, dy));
}
static const float kDither[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
// 1 where the sun reaches p, a view space point, through the far sun map; off the map counts as lit
float SunLit(Texture2D<float> map, float3 p) {
    float4 at = float4(p, 1);
    float4 c = float4(dot(at, sun[0]), dot(at, sun[1]), dot(at, sun[2]), dot(at, sun[3]));
    float3 n = c.xyz / c.w;
    float2 uv = float2(n.x * 0.5 + 0.5, 0.5 - n.y * 0.5);
    if (any(uv <= 0) || any(uv >= 1) || n.z <= 0 || n.z >= 1) return 1;
    uint w;
    uint h;
    map.GetDimensions(w, h);
    // reversed depth: a caster nearer the sun is deeper
    return n.z >= map.Load(int3(int2(uv * float2(w, h)), 0)) - 0.001 ? 1 : 0;
}
)";

// Ambient occlusion from the scene's depth: occlusion pass, then a blur across and one down that multiplies it into
// the colour. The sky is far: a pixel's samples there span less than one pixel and it stays lit
inline constexpr char kAoHlsl[] = R"(
Texture2D<float2> ao : register(t1);
// opt: world radius, most pixels it may span; out: occlusion, view distance
float2 occlusion(float4 pos : SV_Position) : SV_Target {
    float3 c = View(pos.xy);
    float2 rad = Span(c.z);
    float span = max(rad.x, rad.y);
    if (span < 1) return float2(1, c.z);
    float3 n = Normal(pos.xy, c);
    float k = min(1, opt.y / span);
    float R = opt.x * k;
    int2 cell = int2(pos.xy) & 3;
    float turn = kDither[cell.y * 4 + cell.x] * (6.2831853 / 16);
    float a = 0;
    for (int i = 0; i < 16; i++) {
        float f = (i + 0.5) / 16;
        float t = i * 2.3999632 + turn;
        float3 v = (View(pos.xy + float2(cos(t), sin(t)) * rad * (k * f)) - c) / R;
        float vv = dot(v, v);
        float w = max(1 - vv, 0);
        a += w * w * w * max((dot(v, n) - 0.05) / (vv + 0.01), 0);
    }
    return float2(max(1 - a * 0.25, 0), c.z);
}
static const float kHalfPi = 1.5707963;
// GTAO (Jimenez 2016) at XeGTAO's high preset: 3 slices, 3 steps a side, squared step spread, falloff over the outer
// 61.5% of the radius, power 2.2. Per slice the highest horizon each side, the visible arc between integrated against
// the normal projected into the slice
float2 gtao(float4 pos : SV_Position) : SV_Target {
    float3 c = View(pos.xy);
    float2 rad = Span(c.z);
    float span = max(rad.x, rad.y);
    if (span < 1) return float2(1, c.z);
    float3 n = Normal(pos.xy, c);
    float3 v = normalize(-c);
    float k = min(1, opt.y / span);
    float R = opt.x * k;
    int2 cell = int2(pos.xy) & 3;
    float slice_noise = kDither[cell.y * 4 + cell.x] / 16;
    float step_noise = kDither[cell.x * 4 + cell.y] / 16;
    float vis = 0;
    for (int s = 0; s < 3; s++) {
        float phi = (s + slice_noise) * (kHalfPi * 2 / 3);
        float3 dir = float3(cos(phi), sin(phi), 0);
        // in pixels; screen y runs down, view y up
        float2 omega = float2(dir.x, -dir.y) * rad * k;
        float3 ortho = dir - dot(dir, v) * v;
        float3 axis = normalize(cross(ortho, v));
        float3 pn = n - axis * dot(n, axis);
        float pn_len = max(length(pn), 1e-4);
        float cos_n = saturate(dot(pn, v) / pn_len);
        float an = sign(dot(ortho, pn)) * acos(cos_n);
        // x: the +omega side, y: the -omega side; lowest is flat along the slice's tangent
        float2 low = float2(cos(an + kHalfPi), cos(an - kHalfPi));
        float2 hc = low;
        for (int j = 0; j < 3; j++) {
            float f = (j + step_noise) / 3;
            // at least 1.3 pixels out, off the centre pixel
            float2 off = omega * (f * f + 1.3 / length(omega));
            float3 d0 = View(pos.xy + off) - c;
            float3 d1 = View(pos.xy - off) - c;
            float2 len = max(float2(length(d0), length(d1)), 1e-4);
            float2 w = saturate((R - len) / (R * 0.615));
            float2 sc = float2(dot(d0, v), dot(d1, v)) / len;
            hc = max(hc, lerp(low, sc, w));
        }
        float h0 = an + clamp(-acos(hc.y) - an, -kHalfPi, kHalfPi);
        float h1 = an + clamp(acos(hc.x) - an, -kHalfPi, kHalfPi);
        float sin_n = sin(an);
        float arc0 = (cos_n + 2 * h0 * sin_n - cos(2 * h0 - an)) / 4;
        float arc1 = (cos_n + 2 * h1 * sin_n - cos(2 * h1 - an)) / 4;
        vis += pn_len * (arc0 + arc1);
    }
    return float2(pow(saturate(vis / 3), 2.2), c.z);
}
#ifdef RT
// RTAO: 4 cosine weighted rays a pixel, turned and spread by the 4x4 dither, through the camera pass's world as its
// draws streamed it out, alpha tested ones through their test; falloff and power as gtao's. opt.x the ray length
RaytracingAccelerationStructure scene : register(t2);
float2 rtao(float4 pos : SV_Position) : SV_Target {
    float3 c = View(pos.xy);
    float2 rad = Span(c.z);
    float span = max(rad.x, rad.y);
    if (span < 1) return float2(1, c.z);
    float3 n = Normal(pos.xy, c);
    if (dot(n, c) > 0) n = -n;
    float3 t = normalize(cross(n, abs(n.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0)));
    float3 b = cross(n, t);
    int2 cell = int2(pos.xy) & 3;
    float turn = kDither[cell.y * 4 + cell.x] * (6.2831853 / 16);
    float spread = kDither[cell.x * 4 + cell.y] / 16;
    RayDesc ray;
    // a pixel's width off the surface, past the depth's own error
    ray.Origin = c + n * (opt.x / span + 0.01);
    ray.TMin = 0;
    ray.TMax = opt.x;
    float occluded = 0;
    for (int i = 0; i < 4; i++) {
        float u = (i + spread) / 4;
        float phi = i * 2.3999632 + turn;
        float r = sqrt(u);
        ray.Direction = t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(1 - u);
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, ray);
        while (q.Proceed()) {
            uint caster = q.CandidateInstanceID() + q.CandidateGeometryIndex();
            float2 bary = q.CandidateTriangleBarycentrics();
            if (CasterHit(caster, q.CandidatePrimitiveIndex(), bary)) q.CommitNonOpaqueTriangleHit();
        }
        float hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : opt.x;
        occluded += saturate((opt.x - hit) / (opt.x * 0.615));
    }
    return float2(pow(1 - occluded / 4, 2.2), c.z);
}
#endif
// opt.zw: step; 5 taps average the 4 pixel dither, depth edges left out
float Smooth(float2 pos, out float z) {
    int2 p = int2(pos);
    int2 lo = int2(vp.xy);
    int2 hi = int2(vp.xy + vp.zw) - 1;
    z = ao.Load(int3(p, 0)).y;
    float sum = 0;
    float n = 0;
    for (int i = -2; i <= 2; i++) {
        float2 s = ao.Load(int3(clamp(p + i * int2(opt.zw), lo, hi), 0));
        float w = (abs(i) == 2 ? 0.5 : 1) * saturate(2 - abs(s.y - z) / (z * 0.02));
        sum += s.x * w;
        n += w;
    }
    return sum / n;
}
float2 occlusion_blur(float4 pos : SV_Position) : SV_Target {
    float z;
    float a = Smooth(pos.xy, z);
    return float2(a, z);
}
// the fog is already drawn: only the scene share under it is occluded, blended as colour * a + rgb
float4 occlusion_apply(float4 pos : SV_Position) : SV_Target {
    float z;
    float a = Smooth(pos.xy, z);
    float fogged = saturate(fog.x * z + fog.y);
    return float4(fogcolor.rgb * fogged * (1 - a), a);
}
)";

// Global illumination: one bounce of the light the scene's surfaces throw onto each other. 4 cosine weighted rays a
// pixel at half resolution through the camera pass's world, turned and spread by the 4x4 dither. A hit the screen
// shows takes the colour seen there; a hidden or off screen one is lit as the game lights it, its texture's colour
// under the ambient and the sun through the far sun map. The game lights everything with a flat ambient, its sky: the
// share of rays that hit something takes that share of it away, in the game's own colour space; in the sun's shadow,
// where all the colour is indirect, that share of the whole colour. Blurred across at half
// resolution and down at full within depth edges, then the pixel's albedo times the bounce is added under the fog.
// Light adds in linear space: the scene's colour and the textures are gamma encoded. opt.x the ray length, opt.y the
// scene's gamma, 1 where its target holds linear colour, amb the game's ambient, w 1 with the sun map bound. Then come
// fcip::kCasterHitHlsl and kGiHlsl
// RTAO's casters and their records, as fcip::kCasterHitHlsl reads them
inline constexpr char kRtaoViewsHlsl[] = R"(
ByteAddressBuffer t_ray_casters : register(t3);
ByteAddressBuffer t_ray_records : register(t4);
)";
inline constexpr char kGiViewsHlsl[] = R"(
Texture2D<float4> light : register(t1);
RaytracingAccelerationStructure scene : register(t2);
#ifdef MS
Texture2DMS<float4> albedo : register(t3);
float4 Albedo(int2 p) { return albedo.Load(p, 0); }
#else
Texture2D<float4> albedo : register(t3);
float4 Albedo(int2 p) { return albedo.Load(int3(p, 0)); }
#endif
Texture2D<float4> colour : register(t4);  // the scene before it, resolved
float3 Linear(float3 c) { return pow(max(c, 0), opt.y); }
ByteAddressBuffer t_ray_casters : register(t5);
ByteAddressBuffer t_ray_records : register(t6);
Texture2D<float> sunmap : register(t7);
Texture2D<float4> medium : register(t8);  // the volumetric fog's when it went in before, else none
// the share of the pixel the fog in front of it leaves
float FogLeft(float2 pos, float z) { return exp(-medium.Load(int3(pos, 0)).a * z); }
)";
inline constexpr char kGiHlsl[] = R"(
static const float kHitLod = 4;    // mips down a hit's texture is read: its average colour, cheap
static const float kOcclusion = 0.6;  // share of the blocked indirect light taken away
// the full resolution pixel a half resolution one traces for
int2 Full(int2 h) { return h * 2; }
// the screen's colour at p, a view space point, where the screen sees that point
bool Seen(float3 p, out float3 seen) {
    seen = 0;
    if (p.z <= 0) return false;
    float2 px = (p.xy / (proj.xy * p.z) + proj.zw - ndc.zw) / ndc.xy;
    if (any(px < vp.xy) || any(px >= vp.xy + vp.zw)) return false;
    if (abs(View(px).z - p.z) > 0.05 + p.z * 0.02) return false;
    seen = Linear(colour.Load(int3(px, 0)).rgb);
    return true;
}
float3 Unpack(uint rgb) { return float3(rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255) / 255; }
// the light leaving a hit at p along dir as the game lights it: its texture's colour, grey without one, under its
// material's colour, its draw's ambient, else the camera's, and, where its draw takes it, the sun
float3 Bounced(uint caster, uint prim, float2 bary, float3 p, float3 dir) {
    uint4 c = t_ray_casters.Load4(caster * 32);
    uint3 lit = t_ray_casters.Load3(caster * 32 + 16);
    uint at = (c.x + prim * 3) * 32;
    float3 a = asfloat(t_ray_records.Load3(at));
    float3 e = cross(asfloat(t_ray_records.Load3(at + 32)) - a, asfloat(t_ray_records.Load3(at + 64)) - a);
    float3 n = e * rsqrt(max(dot(e, e), 1e-20));
    if (dot(n, dir) > 0) n = -n;
    float3 albedo = 0.5;
    if (c.w & 8) {
        float4 ta = asfloat(t_ray_records.Load4(at + 16));
        float4 tb = asfloat(t_ray_records.Load4(at + 48));
        float4 td = asfloat(t_ray_records.Load4(at + 80));
        float4 tex = ta + (tb - ta) * bary.x + (td - ta) * bary.y;
        float2 uv = float2(tex[c.w >> 4 & 3], tex[c.w >> 6 & 3]);
        albedo = t_heap[NonUniformResourceIndex(c.y)].SampleLevel(s_heap, uv, kHitLod).rgb;
    }
    albedo *= Unpack(lit.x);
    float3 incoming = (lit.z >> 24) != 0 ? Unpack(lit.z) : amb.rgb;
    if (amb.w > 0 && lit.y != 0) {
        float facing = saturate(dot(n, normalize(sun[2].xyz)));
        incoming += suncolour.rgb * facing * SunLit(sunmap, p + n * 0.05);
    }
    // no brighter than the screen could show it: the sun's colour lights past 1 in the game's space
    return Linear(saturate(albedo * incoming));
}
// out: the light reaching the pixel, the share of its rays that reach the sky; -1 where no draw left an albedo
float4 gi_trace(float4 pos : SV_Position) : SV_Target {
    int2 full = Full(int2(pos.xy));
    if (Albedo(full).a == 0) return float4(0, 0, 0, -1);
    float3 c = View(full);
    float pixel = c.z * proj.x * abs(ndc.x);
    // a pixel this wide sees nothing within the rays' length, the sky
    if (pixel > opt.x * 0.25) return float4(0, 0, 0, 1);
    float3 n = Normal(full, c);
    if (dot(n, c) > 0) n = -n;
    // aimed off the world's axes: off the camera's, the light slid over the floor as it turned
    float3 side = abs(dot(n, terrain[0].xyz)) < 0.9 ? terrain[0].xyz : height.xyz;
    float3 t = normalize(cross(n, side));
    float3 b = cross(n, t);
    int2 cell = int2(pos.xy) & 3;
    float turn = kDither[cell.y * 4 + cell.x] * (6.2831853 / 16);
    float spread = kDither[cell.x * 4 + cell.y] / 16;
    RayDesc ray;
    // two pixels off the surface, past the depth's own error
    ray.Origin = c + n * (pixel * 2 + 0.01);
    ray.TMin = 0;
    ray.TMax = opt.x;
    float3 sum = 0;
    float sky = 0;
    for (int i = 0; i < 4; i++) {
        float u = (i + spread) / 4;
        float phi = i * 2.3999632 + turn;
        float r = sqrt(u);
        ray.Direction = t * (r * cos(phi)) + b * (r * sin(phi)) + n * sqrt(1 - u);
        RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
        q.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, ray);
        while (q.Proceed()) {
            uint caster = q.CandidateInstanceID() + q.CandidateGeometryIndex();
            float2 bary = q.CandidateTriangleBarycentrics();
            if (CasterHit(caster, q.CandidatePrimitiveIndex(), bary)) q.CommitNonOpaqueTriangleHit();
        }
        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
            sky += 1;
            continue;
        }
        float3 p = ray.Origin + ray.Direction * q.CommittedRayT();
        float3 seen;
        if (Seen(p, seen)) {
            sum += seen;
            continue;
        }
        uint caster = q.CommittedInstanceID() + q.CommittedGeometryIndex();
        sum += Bounced(caster, q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), p, ray.Direction);
    }
    return float4(sum / 4, sky / 4);
}
// h a half resolution pixel weighed against view distance z; opt.zw: step; 9 taps, twice the dither's period, depth
// edges and pixels without albedo left out
float4 Smooth(int2 h, float z) {
    int2 lo = int2(vp.xy) / 2;
    int2 hi = (int2(vp.xy + vp.zw) + 1) / 2 - 1;
    float4 sum = 0;
    float n = 0;
    for (int i = -4; i <= 4; i++) {
        int2 at = clamp(h + i * int2(opt.zw), lo, hi);
        float4 s = light.Load(int3(at, 0));
        if (s.w < 0) continue;
        float w = (abs(i) == 4 ? 0.5 : 1) * saturate(2 - abs(View(Full(at)).z - z) / (z * 0.02));
        sum += s * w;
        n += w;
    }
    return n > 0 ? sum / n : float4(0, 0, 0, 1);
}
float4 gi_blur(float4 pos : SV_Position) : SV_Target {
    int2 h = int2(pos.xy);
    if (light.Load(int3(h, 0)).w < 0) return float4(0, 0, 0, -1);
    return Smooth(h, View(Full(h)).z);
}
// how much the sun lights the pixel, read from the game's own shading: its colour over its albedo, the light it took,
// against the ambient and the sun; 1 without the sun map
float SunReach(float2 pos, float3 c, float3 albedo) {
    if (amb.w == 0) return 1;
    float3 p = View(pos);
    float3 n = Normal(pos, p);
    if (dot(n, p) > 0) n = -n;
    float facing = max(dot(n, normalize(sun[2].xyz)), 0.25);
    float3 luma = float3(0.299, 0.587, 0.114);
    float light = dot(c, luma) / max(dot(albedo, luma), 0.02);
    return saturate((light - dot(amb.rgb, luma)) / (dot(suncolour.rgb, luma) * facing));
}
// the scene's colour lit again, written over it with its alpha kept; the half resolution light is taken up within
// the pixel's depth
float4 gi_apply(float4 pos : SV_Position) : SV_Target {
    float z = View(pos.xy).z;
    float4 l = Smooth(int2(pos.xy) / 2, z);
    float4 a = Albedo(int2(pos.xy));
    float keep = a.a * (1 - saturate(fog.x * z + fog.y)) * FogLeft(pos.xy, z);
    float3 c = colour.Load(int3(pos.xy, 0)).rgb;
    // the pixel's indirect light: all of it in the sun's shadow, the game's ambient where the sun reaches
    float3 indirect = lerp(c, min(c, a.rgb * amb.rgb), SunReach(pos.xy, c, a.rgb));
    float3 lit = c - indirect * (1 - l.w) * kOcclusion * keep;
    float3 bounce = pow(a.rgb, 2.2) * l.rgb * keep;
    return float4(pow(Linear(lit) + bounce, 1 / opt.y), 0);
}
)";
// Volumetric fog in place of the game's: humid height fog marched through the sun map and the terrain shade, thickest
// at the sea, over the sky too; lit by the fog colour around and the sun ahead, scattered forward as wet air does. The
// sun stays out of the vis areas it doesn't light, as it does for the game's own lighting.
// colour * transmittance + in scatter. opt.x: 1 with the sun map bound, opt.y with the terrain shade
inline constexpr char kFogHlsl[] = R"(
Texture2D<float4> haze : register(t1);  // in scatter, transmittance in a
Texture2D<float> sunmap : register(t2);
Texture2D<float> shade : register(t3);  // height over the sea below which the terrain hides the sun
static const int kSteps = 16;
static const float kSky = 250;          // world units of fog in front of the sky
static const float kDensity = 3;        // over the game's fog slope: about 95% fog where the game's ends
static const float kThinning = 0.015;   // density falloff a unit up
static const float3 kHumid = float3(0.92, 1, 1.06);  // wet air's faint aqua over the fog colour
static const float kGround = 0.25;      // units a lit ground point may sit under its shade texel
// Henyey Greenstein, 1 averaged over the sphere
float Phase(float mu, float g) { return (1 - g * g) / pow(1 + g * g - 2 * g * mu, 1.5); }
// no map counts as shaded
float FogSunLit(float3 p) { return opt.x == 0 ? 0 : SunLit(sunmap, p); }
// 1 where no terrain stands between p, up over the sea, and the sun; off the shade counts as lit
float TerrainLit(float3 p, float up) {
    if (opt.y == 0) return 1;
    float4 at = float4(p, 1);
    int2 t = int2(round(float2(dot(at, terrain[0]), dot(at, terrain[1]))));
    uint w;
    uint h;
    shade.GetDimensions(w, h);
    if (any(t < 0) || any(t >= int2(w, h))) return 1;
    return up + kGround >= shade.Load(int3(t, 0)) ? 1 : 0;
}
float2 IndoorPoint(int i) {
    float4 pair = indoor_points[i / 2];
    return (i & 1) ? pair.zw : pair.xy;
}
// within an outline over x and y, by the edges crossed to its right as 825F8860 counts them
bool InOutline(float2 q, int first, int count) {
    bool inside = false;
    float2 a = IndoorPoint(first + count - 1);
    for (int i = 0; i < count; i++) {
        float2 b = IndoorPoint(first + i);
        if ((a.y > q.y) != (b.y > q.y) && q.x <= a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) inside = !inside;
        a = b;
    }
    return inside;
}
// 0 inside a vis area the sun doesn't light
float Outdoors(float3 p, float up) {
    float4 at = float4(p, 1);
    float3 w = float3(dot(at, indoor_world[0]), dot(at, indoor_world[1]), up);
    for (int i = 0; i < int(indoors.x); i++) {
        float4 lo = indoor_box[i * 2];
        float4 hi = indoor_box[i * 2 + 1];
        if (any(w < lo.xyz) || any(w > hi.xyz)) continue;
        if (InOutline(w.xy, int(lo.w), int(hi.w))) return 0;
    }
    return 1;
}
// a pixel's view space point; the sky, depth 0, kSky away
float3 Seen(float2 px) {
    int2 p = clamp(int2(px), int2(vp.xy), int2(vp.xy + vp.zw) - 1);
    if (Raw(p) > 0) return View(px);
    float2 n = (p + 0.5) * ndc.xy + ndc.zw;
    float3 dir = float3((n - proj.zw) * proj.xy, 1);
    return dir * (kSky / length(dir));
}
// the full size pixel a half size texel stands for
float2 Full(float2 texel) { return floor(texel) * 2 + 0.5; }
float4 fog_march(float4 pos : SV_Position) : SV_Target {
    float3 c = Seen(Full(pos.xy));
    float dist = length(c);
    // the sun map's depth grows toward the sun
    float3 axis = sun[2].xyz;
    float mu = dot(axis, axis) > 0 ? dot(c / dist, normalize(axis)) : 0;
    // a bright lobe toward the sun over a faint wide one
    float3 sunlight = suncolour.rgb * (0.12 * Phase(mu, 0.75) + 0.05 * Phase(mu, 0.2));
    float3 ambient = fogcolor.rgb * kHumid;
    float sigma = max(fog.x * kDensity, 2e-4);
    int2 cell = int2(pos.xy) & 3;
    float jitter = kDither[cell.y * 4 + cell.x] / 16;
    float3 light = 0;
    float trans = 1;
    for (int i = 0; i < kSteps; i++) {
        float s = (i + jitter) / kSteps;
        float3 p = c * (s * s);
        float up = dot(float4(p, 1), height);
        // steps spread by s squared: this one spans (2i + 1) / kSteps^2 of the distance
        float ext = sigma * exp(-kThinning * max(up, 0)) * dist * (2 * i + 1) / (kSteps * kSteps);
        light += trans * ext * (sunlight * FogSunLit(p) * TerrainLit(p, up) * Outdoors(p, up) + ambient);
        trans *= exp(-ext);
    }
    return float4(light, trans);
}
// the scissor in half size texels
int2 HalfLo() { return int2(vp.xy) / 2; }
int2 HalfHi() { return (int2(vp.xy + vp.zw) - 1) / 2; }
// at half size, opt.zw: step; 5 taps average the 4 texel dither, depth edges left out
float4 fog_blur(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float z = Seen(Full(pos.xy)).z;
    float4 sum = 0;
    float n = 0;
    for (int i = -2; i <= 2; i++) {
        int2 at = clamp(p + i * int2(opt.zw), HalfLo(), HalfHi());
        float w = (abs(i) == 2 ? 0.5 : 1) * saturate(2 - abs(Seen(Full(at)).z - z) / (z * 0.02));
        sum += haze.Load(int3(at, 0)) * w;
        n += w;
    }
    return sum / n;
}
// the blurred haze at a full size pixel from the 4 half size texels around it, those across a depth edge left out;
// with none alike the nearest in depth
float4 Upsampled(float2 pos, float z) {
    float2 at = (pos - 0.5) * 0.5;
    int2 base = int2(floor(at));
    float2 f = at - base;
    float4 sum = 0;
    float n = 0;
    float4 nearest = 0;
    float gap = 1e30;
    for (int k = 0; k < 4; k++) {
        int2 o = int2(k & 1, k >> 1);
        int2 t = clamp(base + o, HalfLo(), HalfHi());
        float4 h = haze.Load(int3(t, 0));
        float dz = abs(Seen(Full(t)).z - z);
        float2 bilinear = lerp(1 - f, f, float2(o));
        float w = bilinear.x * bilinear.y * saturate(2 - dz / (z * 0.02));
        sum += h * w;
        n += w;
        if (dz < gap) {
            gap = dz;
            nearest = h;
        }
    }
    return n > 1e-4 ? sum / n : nearest;
}
// the medium the draws past the fog look through, as if even along the pixel's ray: the fog's colour over what it
// hides, and its extinction a unit of view distance
float4 fog_medium(float4 pos : SV_Position) : SV_Target {
    float z = Seen(pos.xy).z;
    float4 h = Upsampled(pos.xy, z);
    float hidden = 1 - h.a;
    float3 colour = hidden > 1e-4 ? h.rgb / hidden : 0;
    return float4(colour, -log(max(h.a, 1e-6)) / z);
}
// the medium back to in scatter and transmittance along the pixel's ray
float4 fog_apply(float4 pos : SV_Position) : SV_Target {
    float4 m = haze.Load(int3(pos.xy, 0));
    float trans = exp(-m.a * Seen(pos.xy).z);
    return float4(m.rgb * (1 - trans), trans);
}
)";

// Tropical cumulus over the sky box, marched at half size along each pixel's view ray through a layer curving with the
// earth, then blended into the pixels nothing but sky covers. They sit in the sky box's frame, turned by height.xy,
// and drift on the wind. sun[0..2] take a view direction into the world, sun[3] points at the sun, height.z is the
// camera's height over the sea and height.w the wind's seconds, terrain[0] coverage and rain, opt.xy the march's size
inline constexpr char kCloudHlsl[] = R"(
Texture2D<float4> march : register(t1);  // in scatter, transmittance in a
static const float kBase = 700;           // the layer over the sea, world units
static const float kTop = 2000;
static const float kEarth = 600000;       // the layer's curve, thinning it toward the horizon
static const float kFar = 30000;          // the farthest a ray enters the layer
static const float kSpan = 8000;          // the most of the layer one ray crosses
static const float kCell = 1100;          // a cloud's size
static const float kLow = 0.15;           // rise a unit along the ray where clouds reach full strength
static const float kBillow = 260;         // the billows eroding its edges
static const float kSigma = 0.02;         // extinction a unit at full density
static const float kFade = 14000;         // distance over which clouds sink into the sky's haze
static const float kSunGain = 0.6;
static const float2 kWind = float2(7, 3);  // units a second
static const float kGrowth = 16;           // units a second the shapes form and fade by
static const float kChurn = 36;            // the same for the billows on their edges
static const int kSteps = 40;
static const int kLightSteps = 4;
float Hash(float3 p) {
    p = frac(p * 0.3183099 + 0.1) * 17;
    return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
}
// value noise, smooth between lattice points
float Noise(float3 p) {
    float3 i = floor(p);
    float3 f = p - i;
    f = f * f * (3 - 2 * f);
    float x00 = lerp(Hash(i), Hash(i + float3(1, 0, 0)), f.x);
    float x10 = lerp(Hash(i + float3(0, 1, 0)), Hash(i + float3(1, 1, 0)), f.x);
    float x01 = lerp(Hash(i + float3(0, 0, 1)), Hash(i + float3(1, 0, 1)), f.x);
    float x11 = lerp(Hash(i + float3(0, 1, 1)), Hash(i + float3(1, 1, 1)), f.x);
    return lerp(lerp(x00, x10, f.y), lerp(x01, x11, f.y), f.z);
}
// Henyey Greenstein, 1 averaged over the sphere
float Phase(float mu, float g) { return (1 - g * g) / pow(1 + g * g - 2 * g * mu, 1.5); }
float3 ToWorld(float3 d) { return d.x * sun[0].xyz + d.y * sun[1].xyz + d.z * sun[2].xyz; }
// a world direction in the sky box's frame, which the box turned about z
float3 ToSky(float3 d) { return float3(d.x * height.x + d.y * height.y, d.y * height.x - d.x * height.y, d.z); }
// distance along a ray rising up a unit to the shell h over the sea, from below it
float Shell(float h, float up) {
    float centre = kEarth + height.z;
    float b = centre * up;
    float c = (height.z - h) * (2 * kEarth + height.z + h);
    return max(sqrt(max(b * b - c, 0)) - b, 0);
}
// height over the sea t along a ray rising up a unit
float Altitude(float t, float up) {
    float along = kEarth + height.z + t * up;
    return sqrt(along * along + t * t * (1 - up * up)) - kEarth;
}
// 0 at the layer's base, 1 at its top
float Rise(float h) { return (h - kBase) / (kTop - kBase); }
// density at p in the sky's frame, p.z over the sea: flat bases, towers narrowing as they rise, billows eating their
// edges; the sunlight's march reads the shape alone
float Density(float3 p, bool billows) {
    float r = Rise(p.z);
    if (r <= 0 || r >= 1) return 0;
    float3 q = float3(p.xy + kWind * height.w, p.z + kGrowth * height.w);
    // the finer octave grows against the coarse one, so shapes change rather than scroll
    float3 against = float3(q.xy, q.z - 2.5 * kGrowth * height.w);
    float need = 1 - terrain[0].x + 0.3 * r * r;
    float coarse = Noise(q / kCell) * 0.65;
    // the finer octave adds at most 0.35
    if (coarse + 0.35 <= need) return 0;
    float shape = coarse + Noise(against / (kCell * 0.37) + 7.1) * 0.35;
    float d = saturate((shape - need) * 6) * saturate(r * 10);
    if (!billows || d <= 0) return d;
    q.z += kChurn * height.w;
    float billow = Noise(q / kBillow) * 0.6 + Noise(q / (kBillow * 0.4)) * 0.4;
    return saturate(d - billow * 0.45 * (1 - d));
}
// sunlight left at p past the cloud toward the sun, some of it scattered on through
float SunThrough(float3 p, float3 toward) {
    float depth = 0;
    float stride = 120;
    for (int i = 0; i < kLightSteps; i++) {
        p += toward * stride;
        depth += Density(p, false) * stride;
        stride *= 2;
    }
    float tau = depth * kSigma;
    return max(exp(-tau), 0.3 * exp(-0.25 * tau));
}
// true when sky shows in the march's texel p or right beside it
bool SkyNear(int2 p) {
    for (int y = -1; y <= 2; y++) {
        for (int x = -1; x <= 2; x++) {
            int2 at = clamp(p * 2 + int2(x, y), int2(vp.xy), int2(vp.xy + vp.zw) - 1);
            if (Raw(at) <= 0) return true;
        }
    }
    return false;
}
float4 cloud_march(float4 pos : SV_Position) : SV_Target {
    if (!SkyNear(int2(pos.xy))) return float4(0, 0, 0, -1);  // cloud_apply skips it
    float2 n = pos.xy * 2 * ndc.xy + ndc.zw;
    float3 dir = ToSky(normalize(ToWorld(float3((n - proj.zw) * proj.xy, 1))));
    if (dir.z <= 0.005) return float4(0, 0, 0, 1);
    float t0 = Shell(kBase, dir.z);
    if (t0 >= kFar) return float4(0, 0, 0, 1);
    float t1 = min(Shell(kTop, dir.z), t0 + kSpan);
    float3 toward = ToSky(sun[3].xyz);
    float mu = dot(dir, toward);
    float rain = terrain[0].y;
    float3 sunlight = suncolour.rgb * kSunGain * (0.8 * Phase(mu, 0.55) + 0.2 * Phase(mu, -0.2)) * (1 - 0.65 * rain);
    // the sky's haze around them, greyer and dimmer in rain
    float grey = dot(fogcolor.rgb, float3(0.3, 0.59, 0.11));
    float3 around = lerp(fogcolor.rgb, grey.xxx, 0.35 + 0.4 * rain) * (1 - 0.35 * rain);
    float dt = (t1 - t0) / kSteps;
    int2 cell = int2(pos.xy) & 3;
    float jitter = (kDither[cell.y * 4 + cell.x] + 0.5) / 16;
    float3 light = 0;
    float trans = 1;
    for (int i = 0; i < kSteps && trans > 0.02; i++) {
        float t = t0 + (i + jitter) * dt;
        float3 p = float3(dir.xy * t, Altitude(t, dir.z));
        float d = Density(p, true);
        if (d <= 0) continue;
        float absorbed = 1 - exp(-d * kSigma * dt);
        float3 lit = sunlight * SunThrough(p, toward) + around * (0.6 + 0.6 * saturate(Rise(p.z)));
        light += trans * absorbed * lit;
        trans *= 1 - absorbed;
    }
    // the sky overhead carries them, the horizon only thinly
    float fade = exp(-t0 / kFade) * smoothstep(0, kLow, dir.z);
    return float4(light * fade, lerp(1, trans, fade));
}
// the march's texel at p, held to its size
float4 Marched(int2 p) { return march.Load(int3(clamp(p, 0, int2(opt.xy) - 1), 0)); }
// four texels each way hold every offset of kDither once, so their mean hides the steps
float4 cloud_apply(float4 pos : SV_Position) : SV_Target {
    if (Raw(int2(pos.xy)) > 0) return float4(0, 0, 0, 1);
    float2 at = pos.xy * 0.5 - 1;
    int2 i = int2(floor(at));
    float2 f = at - i;
    float4 sum = 0;
    float n = 0;
    for (int y = -1; y <= 3; y++) {
        for (int x = -1; x <= 3; x++) {
            float4 texel = Marched(i + int2(x, y));
            if (texel.a < 0) continue;
            float w = (x < 0 ? 1 - f.x : x > 2 ? f.x : 1) * (y < 0 ? 1 - f.y : y > 2 ? f.y : 1);
            sum += texel * w;
            n += w;
        }
    }
    return sum / n;
}
)";

// Caustics: the sunlight a tropical sea's waves gather into thin bright ribbons on whatever lies under them. Two sheets
// of drifting cells glow along the edges between them, bent into curves, the finer one turned, quicker and fainter, in
// slow patches of brighter and duller light, laid on the sea's plane along the sun; deeper water spreads them wider.
// opt.x: 1 with the sun map bound; fog.xyz toward the sun in the world, fog.w the seconds; terrain[0], terrain[1] and
// height take view space to the world's x, y and height over the sea
inline constexpr char kCausticsHlsl[] = R"(
Texture2D<float> sunmap : register(t2);
static const float kCell = 1.2;        // world units between the coarse sheet's ribbons
static const float kFine = 0.55;       // the finer sheet's cells, of the coarse one's
static const float kRibbon = 0.07;     // a ribbon's width, of a cell
static const float kDeepBlur = 0.05;   // world units a ribbon widens per unit of water over it
static const float kPatch = 0.09;      // the brighter and duller patches, per world unit
static const float kStrength = 0.5;    // light a ribbon adds, of the sun's
static const float3 kSea = float3(0.9, 1, 0.97);  // the sun's colour through clear shallow water
// a cell's point, wandering about its centre
float2 CellPoint(int2 cell, float seconds) {
    uint h = uint(cell.x) * 0x8DA6B343u ^ uint(cell.y) * 0xD8163841u;
    h = (h ^ (h >> 15)) * 0x2C1B3C6Du;
    h ^= h >> 13;
    float2 phase = float2(h & 0xFFFF, h >> 16) * (6.2831853 / 65536);
    return cell + 0.5 + 0.35 * sin(seconds * float2(0.9, 0.7) + phase);
}
// cell space bent by two rippling waves, so cell edges curve like light through a moving surface
float2 Warp(float2 q, float seconds) {
    float2 a = sin(q.yx * float2(1.37, 1.13) + seconds * float2(0.41, -0.53));
    float2 b = sin(q.yx * float2(2.71, 2.29) + a * 1.7 + seconds * float2(-0.67, 0.59));
    return q + 0.32 * a + 0.16 * b;
}
// 1 on the edges between the nearest cells' points falling off sharply, blur cells wide or more spread thinner
float Sheet(float2 q, float seconds, float blur) {
    int2 base = int2(floor(q));
    float nearest = 9;
    float second = 9;
    for (int y = -1; y <= 1; y++) {
        for (int x = -1; x <= 1; x++) {
            float d = length(CellPoint(base + int2(x, y), seconds) - q);
            second = min(second, max(nearest, d));
            nearest = min(nearest, d);
        }
    }
    float width = kRibbon + blur;
    float glow = saturate(1 - (second - nearest) / width);
    return glow * glow * glow * kRibbon / width;
}
// both sheets, brightest where their ribbons cross, dimmed in slow drifting patches
float Ribbons(float2 q, float seconds, float blur) {
    float coarse = Sheet(Warp(q / kCell, seconds), seconds, blur / kCell);
    float2 turned = float2(q.x * 0.8 - q.y * 0.6, q.x * 0.6 + q.y * 0.8) / (kCell * kFine) + 17.3;
    float fine = Sheet(Warp(turned, seconds * 1.3), seconds * 1.3, blur / (kCell * kFine));
    float patch = 0.6 + 0.4 * sin(dot(Warp(q * kPatch, seconds * 0.25), float2(1.9, 1.4)));
    return patch * saturate(0.75 * coarse + 0.25 * fine + 0.5 * coarse * fine);
}
// the light on the pixel at pos, c its view space point, a share of its own colour
float3 CausticsLight(float2 pos, float3 c) {
    float4 at = float4(c, 1);
    float3 world = float3(dot(at, terrain[0]), dot(at, terrain[1]), dot(at, height));
    // the sheets lie on the sea's plane and fall along the sun
    float2 q = world.xy - world.z * fog.xy / max(fog.z, 0.2);
    float blur = length(fwidth(q)) + kDeepBlur * max(-world.z, 0);
    float3 n = Normal(pos, c);
    // a pixel with sky on both sides each way has no normal: taken as facing the camera
    if (!all(isfinite(n))) n = -normalize(c);
    if (dot(n, c) > 0) n = -n;
    float3 up = float3(dot(n, terrain[0].xyz), dot(n, terrain[1].xyz), dot(n, height.xyz));
    float lit = saturate(dot(up, fog.xyz)) * (opt.x == 0 ? 1 : SunLit(sunmap, c));
    return Ribbons(q, fog.w, blur) * suncolour.rgb * kSea * kStrength * lit;
}
// a pixel's view space point; solid false where only sky lies behind it
float3 Floor(float2 pos, out bool solid) {
    solid = Raw(clamp(int2(pos), int2(vp.xy), int2(vp.xy + vp.zw) - 1)) > 0;
    return solid ? View(pos) : float3(0, 0, 1);
}
// the light and the view distance of what it falls on, for the water's draws to take through their screen
float4 caustics_light(float4 pos : SV_Position) : SV_Target {
    bool solid;
    float3 c = Floor(pos.xy, solid);
    float4 light = float4(CausticsLight(pos.xy, c), c.z);
    return solid ? light : (float4)0;
}
// the camera under the sea: straight onto what lies under it
float4 caustics_under(float4 pos : SV_Position) : SV_Target {
    bool solid;
    float3 c = Floor(pos.xy, solid);
    float depth = -dot(float4(c, 1), height);
    float3 light = CausticsLight(pos.xy, c) * CausticsFade(max(depth, 0));
    return solid ? float4(light, 0) : (float4)0;
}
)";

// records' clip positions divided into a map's uv and depth, a triangle a thread: first record, count, then the uv
// scale and offset over ndc x and y. In view mode the camera's view space instead, x and y scaled and offset by w, which
// is the distance. A triangle whose area in the map's uv has cull's sign is left out, as the map's raster culls it
inline constexpr char kDivideHlsl[] = R"(
RWByteAddressBuffer records : register(u0);
cbuffer C : register(b0) {
    uint first;
    uint count;
    float2 scale;
    float2 offset;
    uint view;
    int cull;
};
float3 Divide(float4 p) {
    if (view) return float3(p.xy * scale + offset * p.w, p.w);
    // a vertex at or behind the light leaves its triangle out
    return p.w > 0 ? float3(p.xy / p.w * scale + offset, p.z / p.w) : asfloat(0x7FC00000u).xxx;
}
[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID) {
    if (id * 3 >= count) return;
    uint at = (first + id * 3) * 32;
    float3 a = Divide(asfloat(records.Load4(at)));
    float3 b = Divide(asfloat(records.Load4(at + 32)));
    float3 c = Divide(asfloat(records.Load4(at + 64)));
    float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (cull != 0 && area * cull >= 0) a = asfloat(0x7FC00000u).xxx;
    records.Store3(at, asuint(a));
    records.Store3(at + 32, asuint(b));
    records.Store3(at + 64, asuint(c));
}
)";

// the motion vectors the scene's draws left, with the depth reprojected from last frame's camera where none did.
// reproject: a title clip position to last frame's; ndc: a pixel centre to the title's ndc; zuv: z = (raw - y) / x,
// then the title's ndc to the target's uv
inline constexpr char kMotionHlsl[] = R"(
cbuffer M : register(b1) {
    row_major float4x4 reproject;
    float4 ndc;
    float4 zuv;
};
Texture2D<float> depth : register(t0);
Texture2D<float2> drawn : register(t1);
// a multisampled scene's, read at sample 0
Texture2DMS<float> depth_ms : register(t2);
Texture2DMS<float2> drawn_ms : register(t3);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float2 complete(float4 pos, float2 m, float z) {
    if (m.x < 16384) return m;
    float2 n = pos.xy * ndc.xy + ndc.zw;
    float4 last = mul(float4(n, (z - zuv.y) / zuv.x, 1), reproject);
    float2 mv = (last.xy / last.w - n) * zuv.zw;
    return last.w > 0 ? clamp(mv, -2, 2) : 2;
}
float2 motion(float4 pos : SV_Position) : SV_Target {
    int3 p = int3(pos.xy, 0);
    return complete(pos, drawn.Load(p), depth.Load(p));
}
float2 motion_ms(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    return complete(pos, drawn_ms.Load(p, 0), depth_ms.Load(p, 0));
}
float depth_resolve(float4 pos : SV_Position) : SV_Target {
    return depth_ms.Load(int2(pos.xy), 0);
}
)";

// TAA: the scene blended into its history where its motion carries it back, the history clipped to the scene around
inline constexpr char kTaaHlsl[] = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D scene : register(t0);
Texture2D history : register(t1);
Texture2D<float2> motion : register(t2);
SamplerState ls : register(s0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float3 ycocg(float3 c) {
    return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25)));
}
float3 rgb(float3 c) {
    return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}
// Catmull Rom from nine bilinear taps, so the history stays sharp as it moves
float3 history_at(float2 uv, float2 size) {
    float2 p = uv * size - 0.5;
    float2 f = frac(p);
    float2 c = (floor(p) + 0.5) / size;
    float2 w0 = f * (-0.5 + f * (1 - 0.5 * f));
    float2 w1 = 1 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 at[3] = {c - 1 / size, c + w2 / (w1 + w2) / size, c + 2 / size};
    float2 w[3] = {w0, w1 + w2, w3};
    float3 r = 0;
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < 3; x++) r += history.SampleLevel(ls, float2(at[x].x, at[y].y), 0).rgb * w[x].x * w[y].y;
    }
    return max(r, 0);
}
// p0.xy the jitter in uv, p0.z 1 when the history holds nothing
float4 taa(float4 pos : SV_Position) : SV_Target {
    int2 px = int2(pos.xy);
    float2 size;
    scene.GetDimensions(size.x, size.y);
    float2 uv = pos.xy / size;
    // alpha holds the game's glow mask: the scene's own, unjittered
    float alpha = scene.SampleLevel(ls, uv + p0.xy, 0).a;
    float3 c = ycocg(scene.Load(int3(px, 0)).rgb);
    float3 sum = 0;
    float3 sq = 0;
    for (int y = -1; y <= 1; y++) {
        for (int x = -1; x <= 1; x++) {
            float3 n = ycocg(scene.Load(int3(clamp(px + int2(x, y), 0, int2(size) - 1), 0)).rgb);
            sum += n;
            sq += n * n;
        }
    }
    float2 mv = motion.Load(int3(px, 0));
    float2 last = uv + mv;
    if (p0.z > 0 || any(abs(mv) >= 2) || any(last != saturate(last))) return float4(rgb(c), alpha);
    float3 mean = sum / 9;
    float3 spread = sqrt(max(sq / 9 - mean * mean, 0)) * 1.25 + 1e-5;
    float3 h = ycocg(history_at(last, size));
    float3 v = abs(h - mean) / spread;
    float out_by = max(v.x, max(v.y, v.z));
    if (out_by > 1) h = mean + (h - mean) / out_by;
    // weighted by inverse luma so bright specks don't flicker
    float wc = 0.1 / (1 + c.x);
    float wh = 0.9 / (1 + h.x);
    return float4(rgb((c * wc + h * wh) / (wc + wh)), alpha);
}
)";

inline constexpr char kBlitHlsl[] = R"(
cbuffer P : register(b1) { float4 uvrect; float4 opts; };
Texture2D<float4> img : register(t0);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 blit(O i) : SV_Target {
    int n = max(int(opts.z), 1);
    float2 px = fwidth(i.uv);
    float4 c = 0;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    float3 l = saturate(c.rgb);
    if (opts.x > 0) c.rgb = lerp(1.055 * pow(l, 1 / 2.4) - 0.055, l * 12.92, step(l, 0.0031308));
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

// the Direct3D 11 and Vulkan passes: a strip of four over the viewport, p in b0, t0 and s0. resolve copies a target's
// rect, by sample when multisampled, then a colour matrix in blind with swz.y; blit samples with taps per axis, gamma
// encoding when asked; clear_depth writes p.colour.x as depth
inline constexpr char kPassHlsl[] = R"(
cbuffer P : register(b0) { float4 rect; float4 opts; uint4 swz; float4 colour; float4 blind[3]; };
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2(id & 1, id >> 1);
    o.p = float4(t.x * 2 - 1, 1 - t.y * 2, 0, 1);
    o.uv = rect.xy + t * rect.zw;
    return o;
}
float4 Swizzle(float4 v) {
    float c[6] = {v.x, v.y, v.z, v.w, 0, 1};
    uint m = swz.x;
    return float4(c[m & 7], c[(m >> 3) & 7], c[(m >> 6) & 7], c[(m >> 9) & 7]);
}
#if MS
Texture2DMS<float4> img : register(t0);
#else
Texture2D<float4> img : register(t0);
SamplerState ls : register(s0);
#endif
#if FILTER
// the title's gamma ramp, read between its 256 entries
Texture2D<float4> ramp : register(t1);
float3 Ramp(float3 c) {
    float3 u = (saturate(c) * 255 + 0.5) / 256;
    float r = ramp.SampleLevel(ls, float2(u.r, 0.5), 0).r;
    float g = ramp.SampleLevel(ls, float2(u.g, 0.5), 0).g;
    float b = ramp.SampleLevel(ls, float2(u.b, 0.5), 0).b;
    return float3(r, g, b);
}
#endif
float4 resolve(O i) : SV_Target {
    int2 at = int2(i.uv);
#if MS
    float4 c = 0;
    for (uint s = 0; s < uint(opts.x); s++) c += img.Load(at, s);
    c /= opts.x;
#elif FILTER
    float2 size;
    img.GetDimensions(size.x, size.y);
    float4 c = img.SampleLevel(ls, i.uv / size, 0);
#else
    float4 c = img.Load(int3(at, 0));
#endif
    c = opts.y != 0 ? c.xxxx : c;
    c.rgb *= opts.z != 0 ? opts.z : 1;
    c *= opts.w != 0 ? opts.w : 1;
    c = Swizzle(c);
#if FILTER
    if (swz.z != 0) c.rgb = Ramp(c.rgb);
#endif
    // the matrix applies to linear colour
    if (swz.y != 0) {
        float3x3 m = float3x3(blind[0].xyz, blind[1].xyz, blind[2].xyz);
        c.rgb = pow(saturate(mul(m, pow(saturate(c.rgb), 2.2))), 1 / 2.2);
    }
    return c;
}
#if !MS
float4 blit(O i) : SV_Target {
    int n = max(int(opts.z), 1);
    float2 px = fwidth(i.uv);
    float4 c = 0;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    float3 l = saturate(c.rgb);
    if (opts.x > 0) c.rgb = lerp(1.055 * pow(l, 1 / 2.4) - 0.055, l * 12.92, step(l, 0.0031308));
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
#endif
float clear_depth(O i) : SV_Depth { return colour.x; }
)";


}  // namespace gpu
