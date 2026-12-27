// The console keeps its HUD inside a TV's safe area. The PC position draws each part closer to the edge it sits by,
// at its own size. Split screen pages have their own HUD, which stays as it is.
#include "common/hud_position.h"

#include "common/settings.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

constexpr uint32_t kPageName = 0x14;
constexpr uint32_t kMainPage = 0x9ECFE600;  // p_main
constexpr uint32_t kUiVirtualW = 0x58;      // s16
// the UI's matrix stack, by vtable slot
constexpr uint32_t kMatrixPush = 0x08;
constexpr uint32_t kMatrixPop = 0x0C;
constexpr uint32_t kMatrixMove = 0x10;  // f1 to f3

// gaps to the screen edges: the console's, and the PC position's
constexpr float kConsoleGapX = 0.07f;  // of the page's width
constexpr float kConsoleGapY = 36.0f;
constexpr float kGap = 16.0f;

// the side a part sits by: -1 left or top, 0 middle, 1 right or bottom
struct Part {
    uint32_t name;  // crc32
    int x, y;
};

constexpr Part kParts[] = {
    {0x17C753E5u, -1, 1},      // ai_status-base
    {0x2909DFF7u, 1, 1},       // ai_ammo-count1
    {0xB0008E4Du, 1, 1},       // the count beside it
    {0x8974643Du, 0, 1},       // ai_selector
    {0x6C03829Eu, 0, -1},      // ai_compass
    {0x964186A5u, -1, -1},     // ai_contextual_1
    {0x0F48D71Fu, -1, -1},     // ai_contextual_2
    {0xDC33DFAAu, 1, -1},      // ai_objective-item
    {0x0A5255EEu, 1, 0},       // ai_live_event
    // campaign: ai_status-Valerie, -Doyle, -Kade
    {0xA4F0EADFu, -1, -1},
    {0x4DA638F6u, -1, -1},
    {0xCF7E37C7u, -1, -1},
    // campaign: the bars that slide in at the top
    {0xED3D0BC9u, 0, -1},
    {0x168E983Eu, 0, -1},
    {0x6189A8A8u, 0, -1},
    {0xF880F912u, 0, -1},
    {0x8F87C984u, 0, -1},
    {0x11E35C27u, 0, -1},
    {0x66E46CB1u, 0, -1},
    {0xFFED3D0Bu, 0, -1},
    {0x88EA0D9Du, 0, -1},
    // multiplayer: scores, team counts and timers
    {0x9B20A326u, -1, -1},
    {0x94B92C45u, -1, -1},
    {0x763722A3u, -1, -1},
    {0x435D7BC8u, -1, -1},
    {0x8B4AE2EFu, -1, -1},
    {0xAAB33B5Du, -1, -1},
    {0x33BA6AE7u, -1, -1},
    {0xD0C4795Cu, 0, -1},
    // multiplayer: rank, message lines, distance and the row of pips
    {0xB8FCC186u, 1, -1},
    {0xE2EDF129u, 1, -1},
    {0xCF55365Fu, -1, 0},
    {0x76426F03u, 1, 1},
};

thread_local bool g_hud = false;  // the full screen HUD's page is drawing

const Part* Find(uint32_t name) {
    for (const Part& part : kParts) {
        if (part.name == name) return &part;
    }
    return nullptr;
}

void CallMatrixStack(PPCContext& ctx, uint32_t slot) {
    uint32_t stack = R32(SYM_UIMatrixStack_pointer);
    CallGuest(ctx, R32(R32(stack) + slot), {stack});
}

}  // namespace

namespace fcip {

HudPage::HudPage(uint32_t page) : outer_(g_hud) {
    if (R32(page + kPageName) == kMainPage) g_hud = true;
}

HudPage::~HudPage() { g_hud = outer_; }

// moved by the draw's matrix: the game thread sets the part's own place again while this thread draws
HudPlace::HudPlace(PPCContext& ctx, uint32_t name) : ctx_(ctx) {
    if (!g_hud || !Get().pc_hud) return;
    const Part* part = Find(name);
    if (!part) return;
    moved_ = true;
    float page = int16_t(R16(R32(SYM_UISystem_pointer) + kUiVirtualW));
    CallMatrixStack(ctx, kMatrixPush);
    ctx.f[1] = part->x * (page * kConsoleGapX - kGap);
    ctx.f[2] = part->y * (kConsoleGapY - kGap);
    ctx.f[3] = 0.0;
    CallMatrixStack(ctx, kMatrixMove);
}

HudPlace::~HudPlace() {
    if (moved_) CallMatrixStack(ctx_, kMatrixPop);
}

}  // namespace fcip

// default.xex only, the editor has its own (editor/tools.cpp)
#if HAS_UIPage_Draw
PPC_EXTERN_FUNC(GUEST_ORIG(UIPage_Draw));

// r3 the page
PPC_FUNC(GUEST(UIPage_Draw)) {
    fcip::HudPage hud(uint32_t(ctx.r[3]));
    GUEST_ORIG(UIPage_Draw)(ctx, base);
}
#endif
