#pragma once
#include <dxgiformat.h>

#include <cstdint>
#include <functional>
#include <memory>

#include "gpu/xenos_format.h"

// The title's CPU reads of resolves: copies made at each resolve to an address the CPU reads, or written to guest
// memory by the render thread in command order (Backend::Copy)
namespace gpu {

constexpr int kReadBacks = 4;  // a frame's resolves to one address, and the one a frame back

// a resolve's copy at title size on its way to the CPU, from a renderer other than Direct3D 12
class ReadCopy {
public:
    virtual ~ReadCopy() = default;
    // title thread, under the reads' lock: waits for the GPU, then writes the copy into t's guest memory
    virtual void Write(const xenos::TextureFetch& t) = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // the resolve's, width x height title texels
    uint32_t width = 0;
    uint32_t height = 0;
};

// a resolve the title issued to base
void NoteResolve(uint32_t base);
// the title's frame ended
void NoteFrame();
// a fetch (host order, GPU address) of memory the title resolved to
bool IsResolve(const uint32_t fetch[6]);
// a lock of a texture (fetch as above): guest memory gets its last resolve, false when no copy of it was made
bool ApplyReadBack(const uint32_t fetch[6]);
// numbers the title's Copy calls, whose destination (fetch as above) holds no resolve from then on: call it with Copy
// under the lock that orders them
uint64_t QueueCopy(const uint32_t dst[6]);
// until the render thread ran Copy n
void WaitCopy(uint64_t n);
// render thread, on a renderer other than Direct3D 12: a resolve to base ran; copy makes the copy the next lock there
// reads when the CPU reads base, null for none
void ResolveRan(uint32_t base, const std::function<std::shared_ptr<ReadCopy>()>& copy);
// the same for a Copy: resolves to dst_base, unless 0, count again from here
void CopyRan(uint32_t dst_base);
// the renderer goes: its copies with it, the title's counts stay for the next one
void DropReadBacks();

}  // namespace gpu
