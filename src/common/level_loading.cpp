// A level's loading screen stays up while the shader archive still compiles for the live renderer and settings, so the
// level never starts with shaders missing. With async on it waits for the first view's alone
#include <cstdint>

#include "common/settings.h"
#include "d3d/first_view.h"
#include "d3d/shader_archive.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

PPC_EXTERN_FUNC(GUEST_ORIG(Game_LoadLevel));

// (game, ...): loads a level, drawing its loading screen as it goes
PPC_FUNC(GUEST(Game_LoadLevel)) {
    uint32_t screen = R32(uint32_t(ctx.r[3]) + SYM_Game_LoadingScreen);
    d3d::FollowSettings(true);
    GUEST_ORIG(Game_LoadLevel)(ctx, base);
    while (d3d::ShaderArchiveBusy()) CallGuest(ctx, SYM_LoadingScreen_Draw, {screen});
    if (!fcip::Get().loading_shaders && d3d::ShaderArchiveDone() < 100) d3d::FirstViewNext();
}
