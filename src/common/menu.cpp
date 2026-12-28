// the settings' rows, for the game's own menus and what the panel on F10 lacks
#include "common/menu.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <imgui.h>

#include "app/app.h"
#include "app/panel.h"
#include "audio/xaudio2.h"
#include "common/custom_levels.h"
#include "common/gyro.h"
#include "common/input.h"
#include "common/keys.h"
#include "common/panel_colors.h"
#include "common/settings.h"
#include "common/translations.h"
#include "core/diag.h"
#include "core/input.h"
#include "d3d/fsr.h"
#include "d3d/occlusion.h"
#include "gpu/backend.h"

namespace fcip {

namespace {

namespace panel = app::panel;
using rows::Kind;
using rows::Row;

std::atomic<bool> g_editor_mouse{false};  // the editor's desktop UI takes the mouse

constexpr uint32_t kAnisoValues[] = {0, 2, 4, 8, 16};
const char* const kAnisoNames[] = {"OFF", "2x", "4x", "8x", "16x"};
constexpr uint32_t kMsaaValues[] = {0, 2, 4, 8};
const char* const kMsaaNames[] = {"OFF", "2X MSAA", "4X MSAA", "8X MSAA"};
const char* const kDumpFormatNames[] = {"PNG", "DDS"};
const char* const kColourBlindNames[] = {"OFF", "PROTANOPIA", "DEUTERANOPIA", "TRITANOPIA"};
const char* const kAmbientOcclusionNames[] = {"OFF", "SSAO", "GTAO", "RTAO"};
const char* const kShadowFilterNames[] = {"SHARP (DEFAULT)", "SOFT", "PCSS", "RAY TRACED", "RAY TRACED ULTRA"};
const char* const kOceanReflectionNames[] = {"XBOX 360 (DEFAULT)", "ORIGINAL XBOX"};
constexpr app::Renderer kRenderers[] = {app::Renderer::D3D12, app::Renderer::D3D11, app::Renderer::Vulkan};
const char* const kRendererNames[] = {"DIRECTX 12", "DIRECTX 11", "VULKAN"};
constexpr uint32_t kAudioOutputs[] = {audio::kOutputAuto, audio::kOutputMono, audio::kOutputStereo,
                                      audio::kOutputSurround};
const char* const kAudioOutputNames[] = {"AUTOMATIC", "MONO", "2.0 STEREO", "5.1 SURROUND"};
constexpr uint32_t kFpsCaps[] = {30, 60, 75, 90, 120, 144, 165, 240, 360, app::kFpsCapRefresh, 0};
constexpr uint32_t kShadowSizes[] = {0, 1024, 1344, 2048, 3072, 4096, 6144, 8192};
constexpr uint32_t kDistances[] = {1, 2, 4, 6, 8, 12, 16, 32};

const char* LanguageName(uint32_t language) {
    switch (language) {
        case app::kEnglish: return "ENGLISH";
        case app::kFrench: return "FRENCH";
        case app::kGerman: return "GERMAN";
        case app::kItalian: return "ITALIAN";
        case app::kSpanish: return "SPANISH";
        default: return "AUTOMATIC";
    }
}

// rows::Choices reads a row's values by picking each index in turn; -1 steps as usual
int g_pick = -1;
int g_picks = 0;
int g_picked = 0;

int StepIndex(int index, int step, int count) {
    if (count <= 0) return 0;
    if (g_pick >= 0) {
        g_picks = count;
        g_picked = index;
        return std::min(g_pick, count - 1);
    }
    index = (index + step) % count;
    return index < 0 ? index + count : index;
}

int NearestIndex(const uint32_t* values, int count, uint32_t value) {
    int best = 0;
    uint32_t best_d = UINT32_MAX;
    for (int i = 0; i < count; i++) {
        uint32_t d = values[i] > value ? values[i] - value : value - values[i];
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

template <size_t N>
int StepTable(const uint32_t (&values)[N], uint32_t& value, int step) {
    int i = NearestIndex(values, int(N), value);
    if (step) {
        i = StepIndex(i, step, int(N));
        value = values[i];
    }
    return i;
}

// value clamped to lo to hi, stepped by inc
int StepRange(int value, int lo, int hi, int inc, int step) {
    int count = (hi - lo) / inc + 1;
    return lo + inc * StepIndex((std::clamp(value, lo, hi) - lo) / inc, step, count);
}

const char* OnOff(bool on) { return on ? "ON" : "OFF"; }

// the base game's value reads (DEFAULT)
const char* OnOff(bool on, bool stock) {
    if (on != stock) return OnOff(on);
    return on ? "ON (DEFAULT)" : "OFF (DEFAULT)";
}

void Flip(bool& on, int step) {
    if (step) on = StepIndex(on, step, 2) != 0;
}

enum RowId {
    kMonitor, kDisplayMode, kResolution, kRenderResolution, kVsync, kMaxFps, kAniso, kSensitivityX, kSensitivityY,
    kAimSensitivityX, kAimSensitivityY, kInvertX, kInvertY, kHoldAim, kHoldSprint, kSkipIntros, kFov, kViewmodelFov,
    kFpsCounter, kHdrOutput, kShadowResolution, kShadowFilter,
    kBlur, kDrawDistance,
    kInvincible, kInfiniteAmmo, kOneShotKills, kNoclip, kTextureReplacement, kTextureDumping, kDumpFormat,
    kGyroAiming, kGyroSensitivity, kGyroAxis,
    kGyroButton, kGyroButtonMode, kGyroCalibrate, kColourBlind, kAntiAliasing, kFrameGeneration, kSmaa, kAmbientOcclusion,
    kAudioOutput, kGlobalIllumination, kVolumetricFog, kOceanReflection, kVolumetricClouds,
    kCaustics, kPadInvertX,
    kPadHoldAim, kGyroRecenter, kPlayer1, kPlayer2, kPlayer3, kPlayer4,
    kPauseOnFocusLoss, kAchievementNotification, kLanguage, kVibration, kAimAcceleration, kRenderer, kShaderCompilation,
    kHudPosition
};

constexpr Row kSettingsRows[] = {
    {Kind::Heading, -1, "DISPLAY", "Monitor, resolution, field of view and frame rate"},
    {Kind::Value, kMonitor, "MONITOR", "Picks the monitor the game shows on, by Windows number and desktop resolution"},
    {Kind::Value, kDisplayMode, "DISPLAY MODE", "Switch between fullscreen, borderless and windowed"},
    {Kind::Value, kResolution, "RESOLUTION", "Every mode your monitor reports, defaulting to your desktop resolution"},
    {Kind::Value, kRenderResolution, "RENDER RESOLUTION",
     "Renders the game at 20% to 200% of the output resolution, independent of the window size, or 33% to 100% upscaled with FSR on"},
    {Kind::Value, kFov, "FIELD OF VIEW", "Sets the horizontal field of view during gameplay, cutscenes keep their own"},
    {Kind::Value, kViewmodelFov, "VIEWMODEL FIELD OF VIEW", "Sets the field of view of the weapon and arms"},
    {Kind::Value, kVsync, "VERTICAL SYNC", "Reduces screen tearing"},
    {Kind::Value, kHdrOutput, "HDR OUTPUT", "Outputs HDR10 on a display with HDR turned on in Windows"},
    {Kind::Value, kMaxFps, "MAX FRAME RATE",
     "Caps the frame rate to your monitor's refresh rate or a custom value, or removes the cap"},
    {Kind::Value, kFpsCounter, "FPS COUNTER", "Displays the frame rate on screen"},
    {Kind::Value, kColourBlind, "COLOUR BLIND MODE", "Adjusts the colours for protanopia, deuteranopia or tritanopia"},
    {Kind::Value, kHudPosition, "HUD POSITION",
     "Console keeps the game's own HUD placement, PC moves it closer to the screen edges"},
    {Kind::Heading, -1, "GRAPHICS", "Renderer, ambient occlusion, antialiasing, texture filtering, shadows, draw distance, global illumination, fog, clouds, caustics, ocean, frame generation and shader compilation"},
    {Kind::Value, kRenderer, "RENDERER",
     "The graphics API the game draws with, switched as it runs, the best one for your PC is picked by default"},
    {Kind::Value, kAmbientOcclusion, "AMBIENT OCCLUSION",
     "Shades the world's creases and corners, SSAO, the more accurate GTAO or ray traced RTAO, characters and fog left alone"},
    {Kind::Value, kAntiAliasing, "ANTI ALIASING",
     "Smooths jagged edges with 2X, 4X or 8X MSAA in place of the game's own 2X, or TAA or AMD FSR 3 from the render resolution, both sharpened by AMD CAS"},
    {Kind::Value, kSmaa, "SMAA", "Smooths jagged edges across the whole frame, foliage and fences included"},
    {Kind::Value, kAniso, "ANISOTROPIC FILTERING", "Forces the selected anisotropic filtering level on all textures"},
    {Kind::Value, kShadowResolution, "SHADOW RESOLUTION", "Sun shadow map resolution from 1024x1024 to 8192x8192, 1344x1344 is stock, automatic follows the render resolution"},
    {Kind::Value, kShadowFilter, "SHADOW FILTERING",
     "Sharp keeps the game's own shadow edges, soft blurs them by the same amount at every resolution, PCSS widens sun shadows the further they fall from what casts them, ray traced traces every pixel's shadow against what casts it, softer the further it falls, ultra also from and onto vehicles, dropped weapons and foliage the game leaves out"},
    {Kind::Value, kDrawDistance, "DRAW DISTANCE",
     "Scales how far objects, grass and vegetation are drawn up to 8x and the area casting sun shadows up to 32x"},
    {Kind::Value, kBlur, "AIM AND SPRINT BLUR", "The blur the game adds while aiming down a scope and during feral run"},
    {Kind::Value, kGlobalIllumination, "GLOBAL ILLUMINATION",
     "Ray traces the light surfaces bounce onto each other, so a wall takes on the colour of the sand beside it"},
    {Kind::Value, kVolumetricFog, "VOLUMETRIC FOG",
     "Adds height fog lit by the sun over the game's own, with god rays where trees and buildings shade it"},
    {Kind::Value, kVolumetricClouds, "VOLUMETRIC CLOUDS",
     "Adds tropical cumulus clouds to the sky that turn with it and gather and darken when it rains"},
    {Kind::Value, kCaustics, "CAUSTICS",
     "Adds the rippling sunlight tropical water casts on the sand, rocks and everything else under the ocean and rivers"},
    {Kind::Value, kOceanReflection, "OCEAN REFLECTION",
     "Xbox 360 keeps the game's own ocean, Original Xbox mirrors the sky and shore over it like the original Xbox game"},
    {Kind::Value, kFrameGeneration, "FRAME GENERATION",
     "Generates one, two or three frames between each two rendered ones (2X, 3X or 4X) with AMD FSR Frame Generation"},
    {Kind::Value, kShaderCompilation, "SHADER COMPILATION",
     "Compiles shaders on the loading screens, or asynchronously in the background as you play"},
    {Kind::Heading, -1, "GENERAL", "Intros, pausing in the background, achievement popups, language and audio output"},
    {Kind::Value, kSkipIntros, "SKIP INTROS", "Skips the Ubisoft logo, the branding plate and the intro movie"},
    {Kind::Value, kPauseOnFocusLoss, "PAUSE ON FOCUS LOSS",
     "Pauses the game and its sound while the window is in the background or minimized, never in a network game"},
    {Kind::Value, kAchievementNotification, "ACHIEVEMENT NOTIFICATION", "Shows a popup when you unlock an achievement"},
    {Kind::Value, kLanguage, "LANGUAGE", "The game's language, automatic follows the Windows display language"},
    {Kind::Value, kAudioOutput, "AUDIO OUTPUT",
     "Mono, stereo or 5.1 surround, automatic follows the speakers set up in Windows"},
    {Kind::Heading, -1, "INPUT DEVICES", "The keyboard and mouse or controller each player uses"},
    {Kind::Value, kPlayer1, "PLAYER 1", "The keyboard and mouse or controller player 1 uses"},
    {Kind::Value, kPlayer2, "PLAYER 2", "The keyboard and mouse or controller player 2 uses"},
    {Kind::Value, kPlayer3, "PLAYER 3", "The keyboard and mouse or controller player 3 uses"},
    {Kind::Value, kPlayer4, "PLAYER 4", "The keyboard and mouse or controller player 4 uses"},
    {Kind::Heading, -1, "TEXTURES", "Texture replacement and dumping"},
    {Kind::Value, kTextureReplacement, "TEXTURE REPLACEMENT",
     "Replaces the game's textures with the images in the textures\\replacement folder beside the exe"},
    {Kind::Value, kTextureDumping, "TEXTURE DUMPING",
     "Saves every texture the game uses into the textures\\dumps folder beside the exe as you play"},
    {Kind::Value, kDumpFormat, "DUMP FORMAT", "PNG, or DDS which keeps the original compression and mipmaps"},
    {Kind::Defaults, -1, "RESTORE DEFAULTS", "Puts every setting on this page back to its default"},
};

struct Level {
    const char* folder;
    const char* label;
};

// the story levels, the folders the game's LOAD A MAP list scans
constexpr Level kLevels[] = {
    {"00_training", "00 TRAINING"}, {"01_beach", "01 BEACH"}, {"02_native", "02 NATIVE"}, {"03_river", "03 RIVER"},
    {"04_rain_forest", "04 RAIN FOREST"}, {"05_mines", "05 MINES"}, {"06_cliffs", "06 CLIFFS"},
    {"07_sub-aquatic_facility", "07 SUB-AQUATIC FACILITY"}, {"10_dead_marshes", "10 DEAD MARSHES"},
    {"11_wasteland", "11 WASTELAND"}, {"13_black_forest", "13 BLACK FOREST"}, {"21_dunea", "21 DUNE A"},
    {"22_duneb", "22 DUNE B"}, {"23_dunec", "23 DUNE C"}, {"24_shantyday", "24 SHANTY DAY"},
    {"26_shantynight", "26 SHANTY NIGHT"}, {"28_jungle", "28 JUNGLE"}, {"29_forest", "29 FOREST"},
    {"30_mountain", "30 MOUNTAIN"},
};

// the story levels, then the custom levels found in levels\play at start
struct LevelEntry {
    std::string folder;
    std::string label;
};

const std::vector<LevelEntry>& LoadableLevels() {
    static const std::vector<LevelEntry> levels = [] {
        std::vector<LevelEntry> out;
        for (const Level& l : kLevels) out.push_back({l.folder, l.label});
        auto upper = [](unsigned char ch) { return char(std::toupper(ch)); };
        for (const CustomLevel& c : FindCustomLevels()) {
            std::string label = c.name;
            std::transform(label.begin(), label.end(), label.begin(), upper);
            out.push_back({c.name, label});
        }
        return out;
    }();
    return levels;
}

const std::vector<Row>& DebugRows() {
    static const std::vector<Row> list = [] {
        std::vector<Row> out = {
            {Kind::Heading, -1, "CHEATS", nullptr},
            {Kind::Value, kInvincible, "INVINCIBILITY", "Makes the player take no damage"},
            {Kind::Value, kInfiniteAmmo, "INFINITE AMMO",
             "Keeps guns full without reloading and grenades from running out"},
            {Kind::Value, kOneShotKills, "ONE SHOT KILLS", "Makes any hit from the player kill"},
            {Kind::Value, kNoclip, "NOCLIP",
             "Lets the noclip key fly the player through walls, jump and crouch rise and sink"},
            {Kind::Bind, keys::kNoclip, keys::Label(keys::kNoclip), "Accept rebinds the key, Delete unbinds it"},
            {Kind::Heading, -1, "LOAD LEVEL", nullptr},
        };
        const std::vector<LevelEntry>& levels = LoadableLevels();
        for (int i = 0; i < int(levels.size()); i++) {
            if (i == int(std::size(kLevels))) out.push_back({Kind::Heading, -1, "CUSTOM LEVELS", nullptr});
            out.push_back({Kind::Level, i, levels[size_t(i)].label.c_str(), nullptr});
        }
        out.push_back({Kind::Defaults, -1, "RESTORE DEFAULTS", "Turns every cheat off"});
        return out;
    }();
    return list;
}

const std::vector<Row>& KeyboardRows() {
    static const std::vector<Row> list = [] {
        std::vector<Row> out = {
            {Kind::Heading, -1, "MOUSE", "Mouse sensitivity, inversion and hold or toggle"},
            {Kind::Value, kSensitivityX, "HORIZONTAL SENSITIVITY", "Adjusts horizontal mouse look sensitivity"},
            {Kind::Value, kSensitivityY, "VERTICAL SENSITIVITY", "Adjusts vertical mouse look sensitivity"},
            {Kind::Value, kAimSensitivityX, "AIM HORIZONTAL SENSITIVITY",
             "Adjusts horizontal mouse look sensitivity while aiming"},
            {Kind::Value, kAimSensitivityY, "AIM VERTICAL SENSITIVITY",
             "Adjusts vertical mouse look sensitivity while aiming"},
            {Kind::Value, kInvertX, "INVERT X-AXIS", "Inverts the horizontal mouse look axis"},
            {Kind::Value, kInvertY, "INVERT Y-AXIS", "Inverts the vertical mouse look axis"},
            {Kind::Value, kHoldAim, "HOLD TO AIM", "Aim only while the aim key is held instead of toggling"},
            {Kind::Value, kHoldSprint, "HOLD TO SPRINT", "Feral run only while the feral run key is held instead of toggling"},
            {Kind::Heading, -1, "KEYBOARD", "Key bindings"},
        };
        for (int i = 0; i < keys::kActionCount; i++) {
            if (i == keys::kNoclip) continue;  // on the debug page
            out.push_back({Kind::Bind, i, keys::Label(i), "Accept rebinds the key, Delete unbinds it"});
        }
        out.push_back({Kind::Defaults, -1, "RESTORE DEFAULTS", "Puts the mouse settings and every key back to its default"});
        return out;
    }();
    return list;
}

constexpr Row kControllerRows[] = {
    {Kind::Heading, -1, "GENERAL", "Controller inversion, hold or toggle and vibration"},
    {Kind::Value, kPadInvertX, "INVERT X-AXIS", "Inverts the horizontal right stick and gyro look"},
    {Kind::Value, kPadHoldAim, "HOLD TO AIM", "Aim only while the right stick is held in instead of toggling"},
    {Kind::Value, kAimAcceleration, "AIM ACCELERATION", "Speeds up the turn while the right stick is held at full tilt"},
    {Kind::Value, kVibration, "VIBRATION STRENGTH", "Scales the controller's vibration from 10% to 200%"},
    {Kind::Heading, -1, "GYRO", "Gyro aiming for controllers with motion sensors"},
    {Kind::Value, kGyroAiming, "GYRO AIMING", "Turns the view with the controller's gyro, beside the right stick"},
    {Kind::Value, kGyroSensitivity, "GYRO SENSITIVITY", "Degrees the view turns for each degree the controller turns"},
    {Kind::Value, kGyroAxis, "GYRO AXIS", "Turns with the controller's yaw, its roll, or about the real world's up"},
    {Kind::Value, kGyroButton, "GYRO BUTTON", "A button the game leaves free that switches the gyro"},
    {Kind::Value, kGyroButtonMode, "GYRO BUTTON MODE", "Whether the gyro button turns the gyro off, on or flips it"},
    {Kind::Value, kGyroRecenter, "RECENTER BUTTON", "A button the game leaves free that levels the view"},
    {Kind::Value, kGyroCalibrate, "CALIBRATE GYRO", "Lay the controller still while its drift is measured"},
    {Kind::Defaults, -1, "RESTORE DEFAULTS", "Puts every controller setting back to its default"},
};

bool DisplayRow(int id) { return id == kMonitor || id == kDisplayMode || id == kResolution; }

// the setting's monitor in the list, the primary's index when it is not connected
int MonitorIndex(const std::vector<app::Monitor>& list, const std::string& monitor) {
    int primary = 0;
    for (size_t i = 0; i < list.size(); i++) {
        if (list[i].device == monitor) return int(i);
        if (list[i].primary) primary = int(i);
    }
    return primary;
}

// the monitor's modes smallest first, so Left steps down; the primary's for empty
std::vector<app::Mode> Modes(const std::string& monitor) {
    std::vector<app::Mode> out;
    std::wstring device(monitor.begin(), monitor.end());
    const wchar_t* name = device.empty() ? nullptr : device.c_str();
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(name, i, &dm); i++) {
        if (dm.dmBitsPerPel < 32 || dm.dmPelsWidth < 640) continue;
        app::Mode m{dm.dmPelsWidth, dm.dmPelsHeight};
        auto same = [&](const app::Mode& o) { return o.width == m.width && o.height == m.height; };
        if (std::none_of(out.begin(), out.end(), same)) out.push_back(m);
    }
    std::sort(out.begin(), out.end(), [](const app::Mode& a, const app::Mode& b) {
        return a.width != b.width ? a.width < b.width : a.height < b.height;
    });
    return out;
}

// the mode shown on the setting's monitor, stepped first; its desktop mode is kept as 0, which follows the desktop
app::Mode StepResolution(app::Settings& s, int step) {
    static std::map<std::string, std::vector<app::Mode>> cache;
    std::vector<app::Monitor> monitors = app::Monitors();
    // the primary when the setting's monitor is not connected
    const app::Monitor& monitor = monitors[size_t(MonitorIndex(monitors, s.monitor))];
    app::Mode desktop = monitor.desktop;
    auto [it, fresh] = cache.try_emplace(monitor.device);
    if (fresh) it->second = Modes(monitor.device);
    const std::vector<app::Mode>& modes = it->second;
    app::Mode m = s.width && s.height ? app::Mode{s.width, s.height} : desktop;
    int i = 0;
    for (size_t k = 0; k < modes.size(); k++) {
        if (modes[k].width == m.width && modes[k].height == m.height) i = int(k);
    }
    if (step && !modes.empty()) {
        m = modes[size_t(StepIndex(i, step, int(modes.size())))];
        bool native = m.width == desktop.width && m.height == desktop.height;
        s.width = native ? 0 : m.width;
        s.height = native ? 0 : m.height;
    }
    return m;
}

// the monitor shown, stepped first; another monitor starts on its own desktop mode
void StepMonitor(int step, app::Settings& s, char (&text)[64]) {
    std::vector<app::Monitor> list = app::Monitors();
    int current = MonitorIndex(list, s.monitor);
    int i = StepIndex(current, step, int(list.size()));
    const app::Monitor& d = list[size_t(i)];
    if (step && i != current) {
        s.monitor = d.primary ? "" : d.device;
        s.width = 0;
        s.height = 0;
    }
    const char* format = d.primary ? "%d: %ux%u (PRIMARY)" : "%d: %ux%u";
    std::snprintf(text, sizeof(text), format, d.number, d.desktop.width, d.desktop.height);
}

bool* ToggleFlag(int id) {
    Settings& g = Get();
    switch (id) {
        case kInvertX: return &g.invert_x;
        case kInvertY: return &g.invert_y;
        case kHoldAim: return &g.hold_aim;
        case kHoldSprint: return &g.hold_sprint;
        case kPadInvertX: return &g.pad_invert_x;
        case kPadHoldAim: return &g.pad_hold_aim;
        case kAimAcceleration: return &g.aim_acceleration;
        case kSkipIntros: return &g.skip_intros;
        case kSmaa: return &g.smaa;
        case kGyroAiming: return &g.gyro.enabled;
        case kBlur: return &g.blur;
        case kInvincible: return &g.invincible;
        case kInfiniteAmmo: return &g.infinite_ammo;
        case kOneShotKills: return &g.one_shot_kills;
        case kNoclip: return &g.noclip;
        default: return nullptr;
    }
}

float* SensitivityField(int id) {
    Settings& g = Get();
    switch (id) {
        case kSensitivityX: return &g.sensitivity_x;
        case kSensitivityY: return &g.sensitivity_y;
        case kAimSensitivityX: return &g.aim_sensitivity_x;
        case kAimSensitivityY: return &g.aim_sensitivity_y;
        default: return nullptr;
    }
}

// one of names, stepped first
template <size_t N>
void StepName(uint32_t& value, const char* const (&names)[N], int step, char (&text)[64]) {
    value = uint32_t(StepIndex(int(std::min<size_t>(value, N - 1)), step, int(N)));
    std::snprintf(text, sizeof(text), "%s", names[value]);
}

// with FSR, its range in fives and its modes' percentages, named
constexpr uint32_t kFsrPercents[] = {33, 35, 40, 45, 50, 55, 59, 60, 65, 67, 70, 75, 80, 85, 90, 95, 100};

void StepRenderResolution(app::Settings& s, int step, char (&text)[64]) {
    uint32_t percent = s.render_percent;
    if (Get().fsr) {
        percent = kFsrPercents[StepTable(kFsrPercents, s.render_percent, step)];
        for (const fsr::ModePoint& m : fsr::kModes) {
            if (m.percent != percent) continue;
            std::snprintf(text, sizeof(text), "%u%% %s", percent, m.name);
            return;
        }
    } else if (step) {
        s.render_percent = uint32_t(StepRange(int(s.render_percent), 20, 200, 5, step));
        percent = s.render_percent;
    }
    app::Mode out = StepResolution(s, 0);
    std::snprintf(text, sizeof(text), "%u%% (%ux%u)", percent, out.width * percent / 100, out.height * percent / 100);
}

// MSAA's sample counts, then TAA and FSR
void StepAntiAliasing(app::Settings& s, int step, char (&text)[64]) {
    constexpr int kTaa = int(std::size(kMsaaValues));
    constexpr int kFsr = kTaa + 1;
    int i = NearestIndex(kMsaaValues, kTaa, s.msaa);
    if (Get().taa) i = kTaa;
    if (Get().fsr) i = kFsr;
    if (step) {
        i = StepIndex(i, step, kFsr + 1);
        Get().taa = i == kTaa;
        Get().fsr = i == kFsr;
        s.msaa = i < kTaa ? kMsaaValues[i] : 0;
    }
    if (i < kTaa) std::snprintf(text, sizeof(text), "%s", kMsaaNames[i]);
    else if (i == kTaa) std::snprintf(text, sizeof(text), "TAA");
    else std::snprintf(text, sizeof(text), "FSR3%s", fsr::StatusNote(fsr::UpscalingStatus()));
}

void StepFrameGeneration(int step, char (&text)[64]) {
    constexpr const char* kNames[] = {"OFF", "2X", "3X", "4X"};
    uint32_t& frames = Get().frame_generation;
    if (step) frames = uint32_t(StepIndex(int(std::min(frames, fsr::kMaxGenerated)), step, int(std::size(kNames))));
    std::snprintf(text, sizeof(text), "%s%s", kNames[std::min(frames, fsr::kMaxGenerated)],
                  fsr::StatusNote(fsr::GenerationStatus()));
}

void StepGyroRow(int id, int step, char (&text)[64]) {
    gyro::Settings& g = Get().gyro;
    switch (id) {
        case kGyroSensitivity: {
            // 0.1 to 5.0 in steps of 0.1
            int tenths = StepRange(int(std::lround(g.sensitivity * 10.0f)), 1, 50, 1, step);
            if (step) g.sensitivity = float(tenths) / 10.0f;
            std::snprintf(text, sizeof(text), "%.1f", float(tenths) / 10.0f);
            break;
        }
        case kGyroAxis: StepName(g.axis, gyro::kAxisNames, step, text); break;
        case kGyroButton: StepName(g.button, gyro::kButtonNames, step, text); break;
        case kGyroButtonMode: StepName(g.button_mode, gyro::kButtonModeNames, step, text); break;
        case kGyroRecenter: StepName(g.recenter_button, gyro::kButtonNames, step, text); break;
        case kGyroCalibrate:
            if (step) gyro::StartCalibration();
            std::snprintf(text, sizeof(text), "%s", gyro::Calibrating() ? "KEEP STILL" : "START");
            break;
    }
}

void StepInputRow(int id, int step, char (&text)[64]) {
    Settings& g = Get();
    if (bool* on = ToggleFlag(id)) {
        Flip(*on, step);
        // only the blur and aim acceleration are the game's own, the other toggles have no base game value
        bool stock = id == kBlur || id == kAimAcceleration;
        std::snprintf(text, sizeof(text), "%s", stock ? OnOff(*on, true) : OnOff(*on));
    } else if (float* sensitivity = SensitivityField(id)) {
        // 0.1 to 20.0 in steps of 0.1, shown as five times the stored value so the game's own reads 5.0
        int shown = std::clamp(int(std::lround(*sensitivity * 50.0f)), 1, 200);
        if (step) {
            shown = StepRange(shown, 1, 200, 1, step);
            *sensitivity = float(shown) / 50.0f;
        }
        // mouse sensitivity has no base game value
        bool mouse = id == kSensitivityX || id == kSensitivityY || id == kAimSensitivityX || id == kAimSensitivityY;
        bool stock = shown == 50 && !mouse;
        std::snprintf(text, sizeof(text), stock ? "%.1f (DEFAULT)" : "%.1f", float(shown) / 10.0f);
    } else if (id == kDrawDistance) {
        uint32_t v = kDistances[StepTable(kDistances, g.draw_distance, step)];
        std::snprintf(text, sizeof(text), v == 1 ? "GAME DEFAULT" : "%ux", v);
    } else if (id == kShadowResolution) {
        uint32_t size = kShadowSizes[StepTable(kShadowSizes, g.shadow_resolution, step)];
        if (size) std::snprintf(text, sizeof(text), size == 1344 ? "%ux%u (DEFAULT)" : "%ux%u", size, size);
        else std::snprintf(text, sizeof(text), "AUTOMATIC");
    } else if (id == kFov || id == kViewmodelFov) {
        // 45 to 140 in steps of 1
        float& setting = id == kFov ? g.fov : g.viewmodel_fov;
        int fov = StepRange(int(std::lround(setting)), 45, 140, 1, step);
        if (step) setting = float(fov);
        std::snprintf(text, sizeof(text), fov == 90 ? "%d (DEFAULT)" : "%d", fov);
    } else if (id == kVibration) {
        if (step) g.vibration_strength = uint32_t(StepRange(int(g.vibration_strength), 10, 200, 10, step));
        uint32_t v = g.vibration_strength;
        std::snprintf(text, sizeof(text), v == 100 ? "%u%% (DEFAULT)" : "%u%%", v);
    }
}

// Players

constexpr app::Port kPlayerChoices[] = {{true, 0},  {true, 1},  {true, 2},  {true, 3}, {true, -1},
                                        {false, 0}, {false, 1}, {false, 2}, {false, 3}, {false, -1}};

// the player a row sets, -1 for other rows
int PlayerOf(int id) { return id >= kPlayer1 && id <= kPlayer4 ? id - kPlayer1 : -1; }

std::string PortText(const app::Port& p) {
    if (p.keyboard && p.pad >= 0) return "KEYBOARD + CONTROLLER " + std::to_string(p.pad + 1);
    if (p.keyboard) return "KEYBOARD";
    if (p.pad >= 0) return "CONTROLLER " + std::to_string(p.pad + 1);
    return "NOT CONNECTED";
}

bool SamePort(const app::Port& a, const app::Port& b) { return a.keyboard == b.keyboard && a.pad == b.pad; }

// a port's devices without those a choice takes
app::Port Without(app::Port p, const app::Port& choice) {
    if (choice.keyboard) p.keyboard = false;
    if (choice.pad >= 0 && choice.pad == p.pad) p.pad = -1;
    return p;
}

bool Empty(const app::Port& p) { return !p.keyboard && p.pad < 0; }

// A choice takes its devices from the other players. Player 1 drives single player, so a choice that leaves it with
// none hands it the chooser's old devices instead, and is refused when that leaves none too.
bool SetPlayer(app::Port (&players)[app::kPorts], int player, const app::Port& choice) {
    app::Port next[app::kPorts];
    for (int i = 0; i < app::kPorts; i++) next[i] = i == player ? choice : Without(players[i], choice);
    if (Empty(next[0])) next[0] = Without(players[player], choice);
    if (Empty(next[0])) return false;
    std::copy(std::begin(next), std::end(next), players);
    return true;
}

// an unplugged controller is left out unless the player has it now, and so is a choice SetPlayer refuses
std::vector<app::Port> PlayerList(const app::Settings& s, int player) {
    std::vector<app::Port> out;
    for (const app::Port& c : kPlayerChoices) {
        bool current = SamePort(c, s.players[player]);
        bool plugged = c.pad < 0 || current || input::PadConnected(c.pad);
        app::Port test[app::kPorts];
        std::copy(std::begin(s.players), std::end(s.players), test);
        bool allowed = !(player == 0 && Empty(c)) && SetPlayer(test, player, c);
        if (plugged && (current || allowed)) out.push_back(c);
    }
    return out;
}

// a choice holding another player's device names that player
std::string ChoiceText(const app::Settings& s, int player, const app::Port& c) {
    std::string text = PortText(c);
    bool current = SamePort(c, s.players[player]);
    for (int i = 0; i < app::kPorts && !current; i++) {
        const app::Port& other = s.players[i];
        bool shared = (c.keyboard && other.keyboard) || (c.pad >= 0 && c.pad == other.pad);
        if (i != player && shared) {
            text += "  (FROM PLAYER " + std::to_string(i + 1) + ")";
            break;
        }
    }
    if (current && c.pad >= 0 && !input::PadConnected(c.pad)) text += "  (UNPLUGGED)";
    return text;
}

void StepPlayer(app::Settings& s, int player, int step) {
    std::vector<app::Port> list = PlayerList(s, player);
    int i = 0;
    for (int k = 0; k < int(list.size()); k++) {
        if (SamePort(list[size_t(k)], s.players[player])) i = k;
    }
    SetPlayer(s.players, player, list[size_t(StepIndex(i, step, int(list.size())))]);
}

// automatic, then the game's languages; one other than the running one shows until a restart applies it
void StepLanguage(app::Settings& s, int step, char (&text)[64]) {
    std::vector<uint32_t> list = {0};
    list.insert(list.end(), app::kGame.languages.begin(), app::kGame.languages.end());
    int i = 0;
    for (int k = 0; k < int(list.size()); k++) {
        if (list[size_t(k)] == s.language) i = k;
    }
    if (step) s.language = list[size_t(StepIndex(i, step, int(list.size())))];
    const char* name = LanguageName(s.language);
    bool restart = app::ResolveLanguage(s.language) != app::BootLanguage();
    std::snprintf(text, sizeof(text), restart ? "%s (RESTART)" : "%s", name);
}

// one the PC can't start reads (NOT SUPPORTED); the next frame draws with the one picked
void StepRenderer(app::Settings& s, int step, char (&text)[64]) {
    int count = int(std::size(kRenderers));
    int i = int(std::find(std::begin(kRenderers), std::end(kRenderers), s.renderer) - std::begin(kRenderers));
    i = std::min(i, count - 1);
    if (step) {
        i = StepIndex(i, step, count);
        s.renderer = kRenderers[i];
    }
    const char* note = gpu::Supported(kRenderers[i]) ? "" : " (NOT SUPPORTED)";
    std::snprintf(text, sizeof(text), "%s%s", kRendererNames[i], note);
}

void StepRow(int id, int step, app::Settings& s, char (&text)[64]) {
    switch (id) {
        case kPlayer1:
        case kPlayer2:
        case kPlayer3:
        case kPlayer4:
            if (step) StepPlayer(s, PlayerOf(id), step);
            std::snprintf(text, sizeof(text), "%s", PortText(s.players[PlayerOf(id)]).c_str());
            break;
        case kMonitor:
            StepMonitor(step, s, text);
            break;
        case kDisplayMode: {
            static const char* const kModes[] = {"FULLSCREEN", "BORDERLESS", "WINDOWED"};
            int count = int(std::size(kModes));
            if (step) s.display_mode = app::DisplayMode(StepIndex(int(s.display_mode), step, count));
            std::snprintf(text, sizeof(text), "%s", kModes[std::min(int(s.display_mode), count - 1)]);
            break;
        }
        case kResolution: {
            app::Mode m = StepResolution(s, step);
            std::snprintf(text, sizeof(text), "%ux%u", m.width, m.height);
            break;
        }
        case kRenderResolution:
            StepRenderResolution(s, step, text);
            break;
        case kVsync:
            Flip(s.vsync, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(s.vsync));
            break;
        case kFpsCounter:
            Flip(s.fps_counter, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(s.fps_counter));
            break;
        case kHdrOutput:
            Flip(s.hdr_output, step);
            std::snprintf(text, sizeof(text), "%s%s", OnOff(s.hdr_output),
                          s.hdr_output && !gpu::HdrOn() ? " (NOT SUPPORTED)" : "");
            break;
        case kPauseOnFocusLoss:
            Flip(s.pause_on_focus_loss, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(s.pause_on_focus_loss));
            break;
        case kAchievementNotification:
            Flip(s.achievement_notification, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(s.achievement_notification));
            break;
        case kLanguage:
            StepLanguage(s, step, text);
            break;
        case kMaxFps: {
            uint32_t cap = kFpsCaps[StepTable(kFpsCaps, s.fps_cap, step)];
            if (cap == app::kFpsCapRefresh) std::snprintf(text, sizeof(text), "REFRESH RATE");
            else if (cap) std::snprintf(text, sizeof(text), "%u", cap);
            else std::snprintf(text, sizeof(text), "UNLIMITED");
            break;
        }
        case kRenderer:
            StepRenderer(s, step, text);
            break;
        case kAntiAliasing:
            StepAntiAliasing(s, step, text);
            break;
        case kFrameGeneration:
            StepFrameGeneration(step, text);
            break;
        case kAudioOutput:
            std::snprintf(text, sizeof(text), "%s", kAudioOutputNames[StepTable(kAudioOutputs, s.audio_output, step)]);
            break;
        case kAniso:
            std::snprintf(text, sizeof(text), "%s", kAnisoNames[StepTable(kAnisoValues, s.aniso, step)]);
            break;
        case kColourBlind:
            StepName(s.colour_blind, kColourBlindNames, step, text);
            break;
        case kHudPosition:
            Flip(Get().pc_hud, step);
            std::snprintf(text, sizeof(text), "%s", Get().pc_hud ? "PC" : "CONSOLE");
            break;
        case kShadowFilter:
            StepName(Get().shadow_filter, kShadowFilterNames, step, text);
            if (Get().shadow_filter >= kFilterRay && !gpu::RayTracing()) {
                std::snprintf(text, sizeof(text), "%s (NOT SUPPORTED)", kShadowFilterNames[Get().shadow_filter]);
            }
            break;
        case kGlobalIllumination:
            Flip(Get().global_illumination, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(Get().global_illumination, false));
            if (Get().global_illumination && !gpu::RayTracing()) {
                std::snprintf(text, sizeof(text), "ON (NOT SUPPORTED)");
            }
            break;
        case kVolumetricFog:
            Flip(Get().volumetric_fog, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(Get().volumetric_fog, false));
            break;
        case kVolumetricClouds:
            Flip(Get().volumetric_clouds, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(Get().volumetric_clouds, false));
            break;
        case kCaustics:
            Flip(Get().caustics, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(Get().caustics, false));
            break;
        case kShaderCompilation:
            Flip(Get().loading_shaders, step);
            std::snprintf(text, sizeof(text), "%s", Get().loading_shaders ? "LOADING SCREENS" : "ASYNC");
            break;
        case kOceanReflection:
            StepName(Get().ocean_reflection, kOceanReflectionNames, step, text);
            break;
        case kAmbientOcclusion:
            StepName(Get().ambient_occlusion, kAmbientOcclusionNames, step, text);
            if (Get().ambient_occlusion == gpu::kAoRtao && !gpu::RayTracing()) {
                std::snprintf(text, sizeof(text), "RTAO (NOT SUPPORTED)");
            }
            break;
        case kTextureReplacement:
            Flip(s.custom_textures, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(s.custom_textures));
            break;
        case kTextureDumping:
            Flip(s.dump_textures, step);
            std::snprintf(text, sizeof(text), "%s", OnOff(s.dump_textures));
            break;
        case kDumpFormat:
            if (step) s.texture_dump_format = uint32_t(StepIndex(int(s.texture_dump_format), step, 2));
            std::snprintf(text, sizeof(text), "%s", kDumpFormatNames[std::min(s.texture_dump_format, 1u)]);
            break;
        case kGyroSensitivity:
        case kGyroAxis:
        case kGyroButton:
        case kGyroButtonMode:
        case kGyroRecenter:
        case kGyroCalibrate:
            StepGyroRow(id, step, text);
            break;
        default:
            StepInputRow(id, step, text);
            break;
    }
}

void Changed(bool display) {
    if (display) app::ApplyDisplay();
    audio::SetOutputMode(app::Get().audio_output);
    app::Save();
}

// on a copy of the settings a step is only shown, not saved
std::string RowText(int id, int step, app::Settings& s = app::Get()) {
    char text[64] = "";
    StepRow(id, step, s, text);
    if (step && &s == &app::Get()) Changed(DisplayRow(id));
    return text;
}

// the MOUSE AND KEYBOARD page's settings
void CopyMouseSettings(Settings& to, const Settings& from) {
    to.sensitivity_x = from.sensitivity_x;
    to.sensitivity_y = from.sensitivity_y;
    to.aim_sensitivity_x = from.aim_sensitivity_x;
    to.aim_sensitivity_y = from.aim_sensitivity_y;
    to.invert_x = from.invert_x;
    to.invert_y = from.invert_y;
    to.hold_aim = from.hold_aim;
    to.hold_sprint = from.hold_sprint;
}

// the CONTROLLER page's settings
void CopyPadSettings(Settings& to, const Settings& from) {
    to.pad_invert_x = from.pad_invert_x;
    to.pad_hold_aim = from.pad_hold_aim;
    to.aim_acceleration = from.aim_acceleration;
    to.vibration_strength = from.vibration_strength;
    to.gyro = from.gyro;
}

void RestoreSettings() {
    const app::Settings def;
    app::Settings& s = app::Get();
    DefaultDisplay(s);
    s.monitor = def.monitor;
    s.hdr_output = def.hdr_output;
    s.fps_counter = def.fps_counter;
    s.colour_blind = def.colour_blind;
    s.renderer = def.renderer;
    s.render_percent = def.render_percent;
    s.vsync = def.vsync;
    s.fps_cap = def.fps_cap;
    s.aniso = def.aniso;
    s.msaa = def.msaa;
    s.audio_output = def.audio_output;
    s.push_to_talk = def.push_to_talk;
    s.pause_on_focus_loss = def.pause_on_focus_loss;
    s.achievement_notification = def.achievement_notification;
    s.language = def.language;
    s.custom_textures = def.custom_textures;
    s.dump_textures = def.dump_textures;
    s.texture_dump_format = def.texture_dump_format;
    // the mouse and controller settings belong to their own pages
    const Settings keep = Get();
    Get() = Settings{};
    CopyMouseSettings(Get(), keep);
    CopyPadSettings(Get(), keep);
    Get().invincible = keep.invincible;
    Get().infinite_ammo = keep.infinite_ammo;
    Get().one_shot_kills = keep.one_shot_kills;
    Get().noclip = keep.noclip;
    Get().profile = keep.profile;  // not a setting; empty opens the first start's profile popup
}

void RestoreDefaults(int page) {
    if (page == kDebugPage) {
        Get().invincible = false;
        Get().infinite_ammo = false;
        Get().one_shot_kills = false;
        Get().noclip = false;
        Changed(false);
        return;
    }
    if (page == kKeyboardPage) {
        CopyMouseSettings(Get(), Settings{});
        keys::ResetBinds();
        Changed(false);
        return;
    }
    if (page == kControllerPage) {
        CopyPadSettings(Get(), Settings{});
        Changed(false);
        return;
    }
    RestoreSettings();
    Changed(true);
}

std::string BindText(int action) {
    std::string text = keys::KeyLabel(keys::Key(action, 0));
    if (uint8_t alt = keys::Key(action, 1)) text += (text.empty() ? "" : "/") + keys::KeyLabel(alt);
    return text.empty() ? "UNBOUND" : text;
}

// Panel

void DrawValue(const Row& r) {
    if (int step = panel::OptionRow(r.label, RowText(r.id, 0).c_str())) RowText(r.id, step);
}

// the settings page's rows from one to another
void DrawSettings(RowId first, RowId last) {
    bool within = false;
    for (const Row& r : kSettingsRows) {
        within |= r.id == first;
        if (within) DrawValue(r);
        if (r.id == last) return;
    }
}

// typed where the arrows and value sit, saved as each key changes it; ONLINE JOIN IP on the menus sets it too
void DrawJoinIp() {
    static char join[64] = {};
    static std::string shown;
    if (shown != app::Get().join_ip) {
        shown = app::Get().join_ip;
        std::snprintf(join, sizeof(join), "%s", shown.c_str());
    }
    panel::RowBox box = panel::MeasureRow();
    panel::RowLabel(box, "ONLINE JOIN IP");
    ImGui::SetCursorPos(ImVec2(box.row_x + box.row_w - box.block_w, box.row_y));
    ImGui::SetNextItemWidth(box.block_w);
    if (ImGui::InputText("##join", join, sizeof(join))) {
        app::Get().join_ip = join;
        shown = join;
        Changed(false);
    }
    panel::ItemFocused();
    panel::EndRow(box);
}

// the bind row waiting for a key, -1 when idle, and its box: 0 the key, 1 the alternate
int g_capture = -1;
int g_capture_slot = 0;
int g_capture_done = 0;    // frame it ended, the button that bound must not start another
int g_binds_drawn = 0;     // frame
bool g_key_boxed = false;  // a box with a key in it is under the mouse or focused

constexpr float kKeyBoxEms = 10.0f;  // a key box's width, two to a row

// a key or mouse button binds, Escape or leaving the page cancels
void PollCapture() {
    int frame = ImGui::GetFrameCount();
    if (g_capture < 0) {
        bool still_held = g_capture_done == frame - 1 && ImGui::IsAnyMouseDown();
        if (still_held) g_capture_done = frame;
        return;
    }
    bool left = frame > g_binds_drawn + 1;
    if (left) keys::EndCapture();
    int vk = left ? -1 : keys::Captured();
    if (!vk) return;
    if (vk > 0) {
        keys::Bind(g_capture, uint8_t(vk), g_capture_slot);
        Changed(false);
    }
    g_capture = -1;
    g_capture_done = frame;
}

bool CaptureIdle() { return g_capture < 0 && ImGui::GetFrameCount() > g_capture_done + 1; }

// Enter or a click starts the box's capture, a right click or Delete clears it
void KeyBox(int action, int slot, const panel::RowBox& box, float x) {
    float w = ImGui::GetFontSize() * kKeyBoxEms;
    uint8_t key = keys::Key(action, slot);
    bool capturing = g_capture == action && g_capture_slot == slot;
    std::string text = capturing ? "PRESS A KEY" : keys::KeyLabel(key);
    if (text.empty() && slot == 0) text = "UNBOUND";
    text = panel::Translate(text);
    ImGui::PushID(slot);
    ImGui::SetCursorPos(ImVec2(x, box.row_y));
    bool picked = ImGui::InvisibleButton("##key", ImVec2(w, box.row_h));
    bool on = panel::ItemFocused() || ImGui::IsItemHovered();
    bool cleared = ImGui::IsItemClicked(ImGuiMouseButton_Right) || (on && ImGui::IsKeyPressed(ImGuiKey_Delete, false));
    bool lit = capturing || on;
    ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                              ImGui::GetColorU32(lit ? ImGuiCol_Header : ImGuiCol_FrameBg));
    float pad = (w - ImGui::CalcTextSize(text.c_str()).x) * 0.5f;
    ImGui::SetCursorPos(ImVec2(x + std::max(pad, 0.0f), box.row_y));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopID();
    g_key_boxed |= on && key;
    if (!CaptureIdle()) return;
    if (picked) {
        g_capture = action;
        g_capture_slot = slot;
        keys::BeginCapture();
    }
    if (cleared) {
        keys::Bind(action, 0, slot);
        Changed(false);
    }
}

// label left, a box per key right, ending where the other rows' values do
void BindRow(const Row& r) {
    float gap = ImGui::GetStyle().ItemSpacing.x;
    float w = ImGui::GetFontSize() * kKeyBoxEms;
    panel::RowBox box = panel::MeasureRow();
    float end = box.row_x + box.row_w - box.row_h - gap;
    ImGui::PushID(r.label);
    panel::RowLabel(box, r.label);
    KeyBox(r.id, 0, box, end - w * 2 - gap);
    KeyBox(r.id, 1, box, end - w);
    ImGui::PopID();
    panel::EndRow(box);
    g_binds_drawn = ImGui::GetFrameCount();
}

const char* Hint() {
    if (g_capture >= 0) return "Press a key or button, Escape cancels";
    return g_key_boxed ? "Right click or Delete clears the key" : "";
}

template <int kPage>
void DrawPage() {
    g_key_boxed = false;
    for (const Row& r : rows::Page(kPage)) {
        if (r.kind == Kind::Heading) panel::Section(r.label);
        if (r.kind == Kind::Value) DrawValue(r);
        if (r.kind == Kind::Bind) BindRow(r);
        // before START at the title screen nothing loads
        bool load = r.kind == Kind::Level && panel::ButtonRow(r.label);
        if (load && g_load_level(LoadableLevels()[size_t(r.id)].folder.c_str())) panel::Toggle();
    }
    panel::SetHint(Hint());
}

template <int kPage>
void RestorePage() {
    RestoreDefaults(kPage);
}

void ToggleTextureReplacement() {
    std::lock_guard lock(app::UiLock());
    app::Get().custom_textures = !app::Get().custom_textures;
    Changed(false);
}

bool BoundTo(int action, uint8_t key) { return key && (key == keys::Key(action, 0) || key == keys::Key(action, 1)); }

}  // namespace

bool MenuOpen() { return panel::IsOpen() || g_editor_typing.load(std::memory_order_relaxed); }

void InitMenu() {
    panel::SetColors({
        .background = kPanelBg,
        .border = kBorder,
        .line = kLine,
        .text = kText,
        .heading = kHeading,
        .selected = kHighlight,
        .tab = kTab,
        .tab_hovered = kTabHovered,
        .button = kButton,
        .button_hovered = kButtonHovered,
        .selected_text = kText,
    });
    AddPhrases();
    // FSR has its own range, and the game draws the counter itself
    auto resolution_and_fov = [] { DrawSettings(kRenderResolution, kViewmodelFov); };
    panel::AddRows({"RENDER RESOLUTION", resolution_and_fov, RestoreSettings, true});
    panel::AddRows({"FPS COUNTER", [] { DrawSettings(kFpsCounter, kFpsCounter); }, nullptr, true});
    panel::AddRows({"COLOUR BLIND MODE", [] { DrawSettings(kHudPosition, kHudPosition); }, nullptr});
    panel::AddRows({"RENDERER", [] { DrawSettings(kAmbientOcclusion, kAmbientOcclusion); }, nullptr});
    panel::AddRows({"MSAA", [] { DrawSettings(kAntiAliasing, kSmaa); }, nullptr, true});
    panel::AddRows({"ANISOTROPIC FILTERING", [] { DrawSettings(kShadowResolution, kShaderCompilation); }, nullptr});
    panel::AddRows({"GENERAL", [] { DrawSettings(kSkipIntros, kSkipIntros); }, nullptr});
    panel::AddRows({"AUDIO OUTPUT", DrawJoinIp, nullptr});
    // in the pages' order
    panel::AddTab({"MOUSE AND KEYBOARD", DrawPage<kKeyboardPage>, RestorePage<kKeyboardPage>});
    panel::AddTab({"CONTROLLER", DrawPage<kControllerPage>, RestorePage<kControllerPage>});
    // default.xex's only, in debug builds
    if (diag::kDebug && g_load_level) panel::AddTab({"DEBUG", DrawPage<kDebugPage>, RestorePage<kDebugPage>});
}

void DrawUi(double fps) {
    ImGuiIO& io = ImGui::GetIO();
    // the key being captured must not also move the selection
    if (g_capture >= 0) io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
    else io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    g_editor_mouse = g_editor_ui && g_editor_ui(fps);
    PollCapture();
    panel::Draw(fps);
    // the panel gives the cursor back to the game when closed
    if (g_editor_mouse) io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
}

// the panel knows only F10: the key bound to it goes there as F10, F10 bound to something else does not
uintptr_t PanelKey(uintptr_t wp) {
    if (keys::Capturing()) return 0;
    if (BoundTo(keys::kSettings, keys::PositionKey(wp))) return VK_F10;
    return wp == VK_F10 ? 0 : wp;
}

bool MenuMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    bool key_down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    bool capturing = keys::Capturing();
    uint8_t key = keys::PositionKey(wp);
    bool editor_turn = !capturing && !(key_down && panel::IsOpen());
    if (editor_turn && g_editor_message && g_editor_message(hwnd, msg, wp)) {
        *result = 0;
        return true;
    }
    bool on_key = key_down || msg == WM_KEYUP || msg == WM_SYSKEYUP;
    if (panel::Message(hwnd, msg, on_key ? PanelKey(wp) : wp, lp, result)) return true;
    bool repeat = lp & (1 << 30);  // a held key's repeat
    if (key_down && !capturing && !panel::IsOpen() && !repeat && BoundTo(keys::kToggleTextures, key)) {
        ToggleTextureReplacement();
        *result = 0;
        return true;
    }
    bool mouse = msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST;
    if (mouse && g_editor_mouse) return false;
    if (CursorMessage(hwnd, msg, wp, lp, result)) return true;
    MenuMouseMessage(hwnd, msg, wp, lp);
    // the SDK's captures, for debug builds only
    bool capture_key = !diag::kDebug && msg == WM_KEYDOWN && (wp == VK_F3 || wp == VK_F4);
    bool taken = keys::Message(hwnd, msg, wp, lp) || (capturing && key_down) || capture_key;
    if (taken) *result = 0;
    return taken;
}

namespace rows {

std::span<const Row> Page(int page) {
    if (page == kSettingsPage) return kSettingsRows;
    if (page == kKeyboardPage) return KeyboardRows();
    if (page == kControllerPage) return kControllerRows;
    if (page == kDebugPage) return DebugRows();
    return {};
}

std::string Text(const Row& row, int step) {
    std::lock_guard lock(app::UiLock());
    if (row.kind == Kind::Bind) return BindText(row.id);
    if (row.kind != Kind::Value) return {};
    return RowText(row.id, step);
}

void SetBind(int action, uint8_t vk) {
    std::lock_guard lock(app::UiLock());
    keys::Bind(action, vk, 0);
    Changed(false);
}

void ClearBind(int action) {
    std::lock_guard lock(app::UiLock());
    keys::Bind(action, 0, 0);
    keys::Bind(action, 0, 1);
    Changed(false);
}

std::vector<std::string> Choices(const Row& row, int* current) {
    std::lock_guard lock(app::UiLock());
    std::vector<std::string> out;
    *current = 0;
    // calibrating has no values, a step starts it
    if (row.kind != Kind::Value || row.id == kGyroCalibrate) return out;
    if (int player = PlayerOf(row.id); player >= 0) {
        const app::Settings& s = app::Get();
        for (const app::Port& c : PlayerList(s, player)) {
            if (SamePort(c, s.players[player])) *current = int(out.size());
            out.push_back(ChoiceText(s, player, c));
        }
        return out;
    }
    const Settings keep = Get();
    g_picks = 0;
    for (g_pick = 0; g_pick < std::max(g_picks, 1); g_pick++) {
        app::Settings copy = app::Get();
        char text[64] = "";
        StepRow(row.id, 1, copy, text);
        Get() = keep;
        out.push_back(text);
    }
    g_pick = -1;
    *current = g_picked;
    if (g_picks < 2) out.clear();
    return out;
}

void Choose(const Row& row, int index) {
    std::lock_guard lock(app::UiLock());
    if (int player = PlayerOf(row.id); player >= 0) {
        app::Settings& s = app::Get();
        std::vector<app::Port> list = PlayerList(s, player);
        bool other = index >= 0 && index < int(list.size()) && !SamePort(list[size_t(index)], s.players[player]);
        if (other && SetPlayer(s.players, player, list[size_t(index)])) Changed(false);
        return;
    }
    g_pick = index;
    RowText(row.id, 1);
    g_pick = -1;
}

void Defaults(int page) {
    std::lock_guard lock(app::UiLock());
    RestoreDefaults(page);
}

}  // namespace rows

}  // namespace fcip
