// An async level starts with nothing built, so its first seconds would be black: the loading screen's last picture
// stays up until every draw in the level's first view has its shaders
#pragma once
#include <cstdint>

namespace d3d {

// a level is loaded: the hold starts with its loading screen's fade out, or its first scene without one
void FirstViewNext();
void FirstViewFade();
void FirstViewScene();
// each swap: front becomes the picture held
void FirstViewSwap(uint32_t front[6]);
// the picture held is at base, so nothing may be resolved over it
bool FirstViewHeld(uint32_t base);

}  // namespace d3d
