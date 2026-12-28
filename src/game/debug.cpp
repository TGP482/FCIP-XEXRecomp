// default.xex's debug page. Invincibility keeps script writes from lowering the player's health. Infinite ammo keeps
// the gun's clip full and doesn't count the grenades thrown. One shot kills empties a character's health once a hit by
// the player lowers it. A level starts at once from the menus; in a level it goes through the game's own level change,
// which relaunches the title with "-map <level>" and the story's state. A level starting without a story gets one as
// PLAY A GAME WITHOUT SAVING makes, else it crashes on its first save.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include "common/custom_levels.h"
#include "common/input.h"
#include "common/menu.h"
#include "common/settings.h"
#include "game/custom_campaign.h"
#include "gpu/latency.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

constexpr uint32_t kPlayerEntity = 0x04;  // CPlayer
constexpr uint32_t kPlayerHealth = 0xE8;  // the script's cnt.health
constexpr uint32_t kPlayerWeapon = 0x2CC;
constexpr uint32_t kPlayerAkimbo = 0x8E0;  // u8
constexpr uint32_t kClipLeft = 0x0C;  // weapon: rounds in each hand's gun
constexpr uint32_t kClipRight = 0x14;
constexpr uint32_t kWeaponClass = 0x40;
constexpr uint32_t kClassFireParams = 0x240;  // an array of them, the first the gun's main fire
constexpr uint32_t kBulletsPerClip = 0x24;
constexpr uint32_t kPlayerUpdate = 0x20;  // vtable
constexpr uint32_t kEntityId = 0xB8;
constexpr uint32_t kEntityContainer = 0x254;  // a character's CPlayer
// a script object's vtable
constexpr uint32_t kScriptGetObject = 0x44;  // (this, name, object to fill)
constexpr uint32_t kScriptGetInt = 0x54;     // (this, name, int to fill)
constexpr uint32_t kScriptRelease = 0x124;
constexpr uint32_t kStorySlot = 0x30;   // save manager: the running story, null outside one
constexpr uint32_t kProfile = 8;        // user manager: the player's profile
constexpr uint32_t kProfileActive = 0x254;  // set once START picks a pad
constexpr uint32_t kCommandBytes = 96;
// NewStory's campaign, Evolution for 2x and 3x levels, else Instincts, and its no saving flag
constexpr uint32_t kInstincts = 0;
constexpr uint32_t kEvolution = 1;
constexpr uint32_t kNoSaving = 1;

std::atomic<const char*> g_level{nullptr};
uint32_t g_victim = 0;  // the character taking a hit from the player, for one shot kills

// a player has pressed START at the title screen
bool SignedIn() {
    uint32_t users = R32(SYM_UserManager_pointer);
    uint32_t profile = users ? R32(users + kProfile) : 0;
    return profile && R8(profile + kProfileActive);
}

bool QueueLevel(const char* folder) {
    if (!R32(SYM_SaveManager_pointer)) return false;
    g_level = folder;
    return true;
}

const bool g_registered = (fcip::g_load_level = QueueLevel, true);

constexpr std::string_view kStartLevel = "StartLevel level=";

// a level has started in this process; leaving one relaunches the title
bool g_in_level = false;
bool g_instant = false;  // the level change skips the loading screen's two second minimum

// a custom level's campaign level, empty for a campaign level
std::string CampaignOf(const std::string& level) {
    for (const fcip::CustomLevel& c : fcip::FindCustomLevels()) {
        if (c.name == level) return c.base;
    }
    return {};
}

// in a level the game's level change, which relaunches the title; from the menus the level starts at once
std::string LevelCommand(const char* folder) {
    g_instant = g_in_level;
    if (g_in_level) return std::string("FadeOutRestartStartLevel level=") + folder;
    return std::string(kStartLevel) + folder + " mission=" + folder + " checkpoint=";
}

bool g_issuing = false;  // the command queued is the debug page's own

void IssueLevel(PPCContext& ctx, uint32_t game) {
    if (!g_level) return;
    static const uint32_t command = mem::AllocSystem(kCommandBytes);
    // at the title screen START signs the player in first, pressed again each second until it takes
    if (!SignedIn()) {
        auto now = std::chrono::steady_clock::now();
        static auto next = now;
        if (now < next) return;
        next = now + std::chrono::seconds(1);
        fcip::PressStart();
        return;
    }
    std::string text = LevelCommand(g_level.exchange(nullptr));
    std::memcpy(HostPtr(command), text.c_str(), text.size() + 1);
    g_issuing = true;
    CallGuest(ctx, SYM_Game_Command, {game, command});
    g_issuing = false;
}

// a story as PLAY A GAME WITHOUT SAVING makes one, before a level starts without one
void NoteLevelStart(PPCContext& ctx, const std::string& command) {
    if (!command.starts_with(kStartLevel)) return;
    g_in_level = true;
    uint32_t manager = R32(SYM_SaveManager_pointer);
    if (!manager || R32(manager + kStorySlot)) return;
    std::string level = command.substr(kStartLevel.size(), command.find(' ', kStartLevel.size()) - kStartLevel.size());
    std::string campaign_level = CampaignOf(level);
    if (campaign_level.empty()) campaign_level = level;
    uint32_t campaign = fcip::EvolutionLevel(campaign_level) ? kEvolution : kInstincts;
    CallGuest(ctx, SYM_SaveManager_NewStory, {manager, campaign, kNoSaving});
}

bool InfiniteAmmo(uint32_t player) {
    return fcip::Get().infinite_ammo && player && player == fcip::LocalPlayer();
}

// a gun can come into hand part empty; nothing lowers its clip from there
void FillClip() {
    uint32_t player = fcip::LocalPlayer();
    uint32_t weapon = InfiniteAmmo(player) ? R32(player + kPlayerWeapon) : 0;
    if (!weapon) return;
    uint32_t params = R32(R32(weapon + kWeaponClass) + kClassFireParams);
    if (!params) return;
    int32_t full = int32_t(R32(R32(params) + kBulletsPerClip));
    auto fill = [&](uint32_t clip) {
        if (int32_t(R32(weapon + clip)) < full) W32(weapon + clip, uint32_t(full));
    };
    fill(kClipRight);
    if (R8(player + kPlayerAkimbo)) fill(kClipLeft);
}

uint32_t Method(uint32_t object, uint32_t slot) { return R32(R32(object) + slot); }

bool ShotByPlayer(PPCContext& ctx, uint32_t hit) {
    uint32_t player = fcip::LocalPlayer();
    if (!player) return false;
    static const uint32_t out = mem::AllocSystem(8);  // the shooter's script object, then its id
    CallGuest(ctx, SYM_ScriptObject_Create, {out, 1});
    uint32_t shooter = R32(out);
    W32(out + 4, 0);
    if (CallGuest(ctx, Method(hit, kScriptGetObject), {hit, SYM_ScriptShooter_name, shooter}) & 0xFF)
        CallGuest(ctx, Method(shooter, kScriptGetInt), {shooter, SYM_ScriptId_name, out + 4});
    CallGuest(ctx, Method(shooter, kScriptRelease), {shooter});
    return R32(out + 4) == R32(R32(player + kPlayerEntity) + kEntityId);
}

// an AI character's CPlayer, 0 for the player and for things
uint32_t AiCharacter(uint32_t entity) {
    uint32_t container = R32(entity + kEntityContainer);
    return container && Method(container, kPlayerUpdate) == SYM_AIPlayer_Update ? container : 0;
}

}  // namespace

PPC_EXTERN_FUNC(GUEST_ORIG(Game_Command));
PPC_EXTERN_FUNC(GUEST_ORIG(LoadingScreen_Wait));
PPC_EXTERN_FUNC(GUEST_ORIG(Game_Update));
PPC_EXTERN_FUNC(GUEST_ORIG(Entity_OnDamage));
PPC_EXTERN_FUNC(GUEST_ORIG(Player_SetClip));
PPC_EXTERN_FUNC(GUEST_ORIG(Player_SetProperty));

// (game, command text): queues a command for the next update
PPC_FUNC(GUEST(Game_Command)) {
    std::string routed = fcip::RouteLevelCommand(ReadCString(uint32_t(ctx.r[4])), g_issuing);
    if (!routed.empty()) {
        static const uint32_t text = mem::AllocSystem(kCommandBytes);
        size_t n = std::min<size_t>(routed.size(), kCommandBytes - 1);
        std::memcpy(HostPtr(text), routed.c_str(), n);
        W8(text + uint32_t(n), 0);
        ctx.r[4] = text;
    }
    NoteLevelStart(ctx, ReadCString(uint32_t(ctx.r[4])));
    GUEST_ORIG(Game_Command)(ctx, base);
}

// draws the loading screen until two seconds after it was raised
PPC_FUNC(GUEST(LoadingScreen_Wait)) {
    if (!g_instant) GUEST_ORIG(LoadingScreen_Wait)(ctx, base);
}

// once a frame on the main thread, before the game runs its queued commands; r3 the game
PPC_FUNC(GUEST(Game_Update)) {
    gpu::latency::SimulationStart();
    IssueLevel(ctx, uint32_t(ctx.r[3]));
    FillClip();
    GUEST_ORIG(Game_Update)(ctx, base);
}

// (entity, the hit's script object): its script takes the damage off before this returns
PPC_FUNC(GUEST(Entity_OnDamage)) {
    uint32_t victim = fcip::Get().one_shot_kills ? AiCharacter(uint32_t(ctx.r[3])) : 0;
    if (victim && !ShotByPlayer(ctx, uint32_t(ctx.r[4]))) victim = 0;
    uint32_t outer = std::exchange(g_victim, victim);
    GUEST_ORIG(Entity_OnDamage)(ctx, base);
    g_victim = outer;
}

// a script write to a player's cnt property; every health loss goes through here
PPC_FUNC(GUEST(Player_SetProperty)) {
    uint32_t player = fcip::LocalPlayer();
    uint32_t before = player ? R32(player + kPlayerHealth) : 0;
    uint32_t victim = g_victim;
    float victim_before = victim ? GF(victim + kPlayerHealth) : 0.0f;
    GUEST_ORIG(Player_SetProperty)(ctx, base);
    if (victim && GF(victim + kPlayerHealth) < victim_before) W32(victim + kPlayerHealth, 0);
    if (!player || !fcip::Get().invincible) return;
    bool lowered = GF(player + kPlayerHealth) < std::bit_cast<float>(before);
    if (lowered) W32(player + kPlayerHealth, before);
}

// the shot's script and a reload set the clip
PPC_FUNC(GUEST(Player_SetClip)) {
    if (!InfiniteAmmo(uint32_t(ctx.r[3]))) GUEST_ORIG(Player_SetClip)(ctx, base);
}

// r31 the thrower, true skips taking the grenade off his count
bool GrenadeKept(PPCContext& ctx, uint8_t*) { return InfiniteAmmo(uint32_t(ctx.r[31])); }
