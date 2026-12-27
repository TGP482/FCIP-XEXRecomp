// how draws wait for their shaders, and what lit objects draw with until theirs are built
#pragma once
#include <cstdint>

struct PPCContext;

namespace fcip {

// before each scene is drawn, on the thread that draws it
void UpdateDraws(PPCContext& ctx, uint8_t* base);

}  // namespace fcip
