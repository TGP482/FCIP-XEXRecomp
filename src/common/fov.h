// the field of view between play and cutscenes
#pragma once

namespace fcip {

// once a frame with the game time it played: the view eases to a cutscene's own angle and back
void StepCutsceneFov(double seconds);

}  // namespace fcip
