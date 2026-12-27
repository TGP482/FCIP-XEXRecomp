// The game makes most of its shaders from game:\shaders.dat only when a draw first needs one (825015F0), so every
// shader in it is compiled ahead on spare cores, and loading screens hold until they are done
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "gpu/shaders.h"

namespace gpu {

// a variant's HLSL and its profile, as the draws of target's renderer make it
std::string VariantHlsl(ShaderStage stage, const uint32_t* code, size_t dwords, const ShaderOptions& opt,
                        ShaderInfo& info, const wchar_t*& profile, ShaderTarget target = ShaderTarget::Dxil);

// a variant the boot compile translated and compiled, handed to the draws that use it
void KeepTranslation(uint64_t shader, const ShaderOptions& opt, const ShaderInfo& info, const wchar_t* profile,
                     const std::string& hlsl);

// the recorded pipelines, made ahead from the archive's shaders
size_t ListedPipelineCount();
// their shaders' Shader::hash, in the order the campaigns first drew them
std::vector<uint64_t> ListedShaders();
// those recorded with these shaders
const std::vector<size_t>& ListedWith(uint64_t vs_shader, uint64_t ps_shader);
// the settings as they are can draw with it
bool ListedDrawn(size_t i);
// Skipped: one the settings or target's renderer never draw, or that failed to compile
enum class Listed : uint8_t { Made, Cached, Missing, Skipped };
// an archive thread: entry i with target's compiler
Listed BuildListedPipeline(size_t i, ShaderTarget target);

}  // namespace gpu

namespace d3d {

// once the renderer is up
void PrecompileShaderArchive();
// a renderer up, its compiler named: past the boot's pass, the archive compiles for it again in the background
void ShaderArchiveFor(gpu::ShaderTarget target);
// each camera pass: the archive compiles again once settings its variants depend on changed and stood still, or now
bool FollowSettings(bool now = false);
// how much of the live renderer's shaders and recorded pipelines is made, 100 all
int ShaderArchiveDone();
// the pass running or run last, another number for each
uint32_t ShaderArchivePass();
// Unknown: never recorded, so nothing tells
enum class Built : uint8_t { No, Yes, Unknown };
// every pipeline recorded with a pair of shaders is made; those not yet are built next, soon ahead of the ones asked
// for before
Built PairBuilt(uint64_t vs_shader, uint64_t ps_shader, bool soon);
// the same for the shaders bound on the device, on the thread that draws
Built BoundBuilt(uint32_t dev, bool soon);
// a draw missed the pipeline of these shaders: those recorded around it are built next
void BuildNear(uint64_t vs_shader, uint64_t ps_shader);
// on a loading screen: true while it should hold for the archive, whose threads then take every core
bool ShaderArchiveBusy();
// how much of the archive is done while a loading screen holds for it, else -1
int ShaderArchivePercent();
// the archive's code whose hash is Shader::hash, else null
const std::vector<uint32_t>* ArchiveCode(uint64_t hash);

}  // namespace d3d
