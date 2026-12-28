// Frame rate fixes: what the game tied to its 30 fps console frame now follows the frame time.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/fpsfixes.h"
#include "common/fov.h"
#include "common/input.h"
#include "d3d/first_view.h"
#include "xdk/hle.h"

using namespace kernel;

// the editor's build keeps some hooked values in other registers
constexpr bool kEditor = std::string_view(IMAGE_XEX) == "ige.xex";

// Frame clock

// The game's frame clock. Its time source rounds to whole milliseconds, so at high frame rates every frame time is
// off by up to a millisecond; it now reads the same clock unrounded. The menus and the UI step in whole milliseconds,
// truncating each frame's time. They now get what the console's frames gave them, 1 to 2% short of real time.

// the millisecond clock: base milliseconds, start ticks and ticks per second
constexpr uint32_t kClockBaseMs = 0x0;
constexpr uint32_t kClockStart = 0x10;
constexpr uint32_t kClockFrequency = 0x18;
constexpr uint32_t kTimerNow = 0x20;    // the timer's time, double seconds, paused or not
constexpr uint32_t kTimerGame = 0x28;   // the timer's game time, double seconds, held while paused
constexpr uint32_t kTimerFrame = 0x68;  // the timer's frame time, double seconds

static float g_frame_ms = 0.0f;  // this frame's whole milliseconds for the menus and the UI
static double g_game_seconds = 0.0;  // the frame times added up, without pauses
static double g_frame_seconds = 0.0;  // the frame's share of it, which the AI's ticks don't change
static uint64_t g_frames = 0;  // frames the timer has stepped, without paused ones
static double g_ai_carry = 0.0;  // time toward the next AI and physics tick
static double g_ai_tick = 0.0;  // this frame's AI and physics tick, the time since the last, 0 between ticks
static double g_tick_time = 0.0;  // the timer's game time at the last tick, by the console's clock
static uint64_t g_tick_frame = 0;  // the frame of the last AI tick and of the one before
static uint64_t g_tick_frame_before = 0;
static double g_ai_span = fcip::kConsoleFrame;  // the last AI tick's time, more than one console frame below 30 fps
static double g_drawn_seconds = 0.0;  // the frame time of the frame being drawn
static thread_local bool t_drawing = false;  // the game's render thread

static double GuestDouble(uint32_t va) {
    uint64_t raw = R64(va);
    double value;
    std::memcpy(&value, &raw, 8);
    return value;
}

static void WriteGuestDouble(uint32_t va, double value) {
    uint64_t raw;
    std::memcpy(&raw, &value, 8);
    W64(va, raw);
}

double fcip::FrameTime() { return t_drawing ? g_drawn_seconds : GuestDouble(SYM_Timer + kTimerFrame); }

// Runs the guest call with the timer reading the tick's own time and the time since the last. The frame's comes up to a
// frame after its tick, so waits of whole console frames, as 0.1 s, often took one tick more.
template <class Call>
static void OnAiTick(Call call) {
    double frame = fcip::FrameTime();
    double game = GuestDouble(SYM_Timer + kTimerGame);
    WriteGuestDouble(SYM_Timer + kTimerFrame, g_ai_tick);
    WriteGuestDouble(SYM_Timer + kTimerGame, g_tick_time);
    call();
    WriteGuestDouble(SYM_Timer + kTimerFrame, frame);
    WriteGuestDouble(SYM_Timer + kTimerGame, game);
}

// the console's clock, whole milliseconds in singles
static double ConsoleClock(double seconds) { return float(std::floor(seconds * 1000.0)) * 0.001f; }

// the tick's length by the console's clock, 0 between ticks
static double ConsoleTick() {
    double now = g_game_seconds - g_ai_carry;
    return ConsoleClock(now) - ConsoleClock(now - g_ai_tick);
}

// the whole milliseconds the menus and the UI had seen by now, spread evenly over each console frame
static double MenuMs(double now) {
    static double at = now;
    static double ms = 0.0;
    at = std::min(at, now);  // the timer can start again from 0
    while (at < now) {
        double frame = std::floor(at / fcip::kConsoleFrame + 1e-6);
        double start = frame * fcip::kConsoleFrame;
        double end = start + fcip::kConsoleFrame;
        float seen = float(ConsoleClock(end) - ConsoleClock(start)) * 1000.0f;
        double until = std::min(end, now);
        ms += std::trunc(seen) * (until - at) / fcip::kConsoleFrame;
        at = until;
    }
    return ms;
}

PPC_EXTERN_FUNC(GUEST_ORIG(Timer_Update));

// the timer's time source, seconds since start
PPC_FUNC(GUEST(Timer_Now)) {
    uint32_t clock = uint32_t(CallGuest(ctx, SYM_Clock_Get, {}));
    CallGuest(ctx, SYM_Clock_Ms, {clock});  // steps its drift correction on the base
    int64_t ticks = int64_t(ppc_timebase()) - int64_t(R64(clock + kClockStart));
    int64_t frequency = int64_t(R64(clock + kClockFrequency));
    double ms = double(R32(clock + kClockBaseMs));
    if (frequency > 0) ms += double(ticks) * 1000.0 / double(frequency);
    ctx.f[1] = ms * 0.001;
}

// once a frame, sets the frame time
PPC_FUNC(GUEST(Timer_Update)) {
    double game = GuestDouble(SYM_Timer + kTimerGame);
    GUEST_ORIG(Timer_Update)(ctx, base);
    double played = GuestDouble(SYM_Timer + kTimerGame) - game;
    g_game_seconds += played;
    g_frame_seconds = played;
    if (played > 0.0) g_frames++;
    fcip::StepCutsceneFov(played);
    static double menu_ms = 0.0;
    double ms = std::floor(MenuMs(GuestDouble(SYM_Timer + kTimerNow)));
    g_frame_ms = float(ms - menu_ms);
    menu_ms = ms;
    g_ai_carry += played;
    g_ai_tick = std::floor(g_ai_carry / fcip::kConsoleFrame) * fcip::kConsoleFrame;
    g_ai_carry -= g_ai_tick;
    if (g_ai_tick == 0.0) return;
    g_ai_span = g_ai_tick;
    g_tick_time = ConsoleClock(game + played - g_ai_carry);
    g_tick_frame_before = g_tick_frame;
    g_tick_frame = g_frames;
}

// the frame time in milliseconds just before the menus and the UI truncate it
void WholeFrameMsF10(PPCContext& ctx, uint8_t*) { ctx.f[10] = g_frame_ms; }
void WholeFrameMsF13(PPCContext& ctx, uint8_t*) { ctx.f[13] = g_frame_ms; }

// Render thread

// The render thread draws a frame while the game already works on the next. At high frame rates the two overlapped, so
// it could read the AI tick's longer frame time, and a movie's screen effects while they were being worked out again:
// the black went missing for a frame as Jack falls asleep in the intro. It now reads both as they were when its frame
// was handed over.

constexpr uint32_t kMovieScreen = 0x68;  // the movie system's blur, screen fade and depth of field
constexpr uint32_t kMovieScreenSize = 0x5C;

static uint32_t g_movie_screen = 0;  // the drawn frame's copy

PPC_EXTERN_FUNC(GUEST_ORIG(Render_Thread));
PPC_EXTERN_FUNC(GUEST_ORIG(Timer_FrameTime));

// the last frame is drawn and the render thread is about to start on this one
void FrameHandedOver(PPCContext&, uint8_t*) {
    if (!g_movie_screen) g_movie_screen = mem::AllocSystem(kMovieScreenSize);
    g_drawn_seconds = fcip::FrameTime();
    uint32_t screen = R32(SYM_MovieSystem_pointer) + kMovieScreen;
    for (uint32_t i = 0; i < kMovieScreenSize; i += 4) W32(g_movie_screen + i, R32(screen + i));
}

// r27 = the movie system's screen effects, about to be drawn
void MovieScreen(PPCContext& ctx, uint8_t*) { ctx.r[27] = g_movie_screen; }

PPC_FUNC(GUEST(Render_Thread)) {
    t_drawing = true;
    GUEST_ORIG(Render_Thread)(ctx, base);
}

// (timer): the frame time in f1, 0 while paused
PPC_FUNC(GUEST(Timer_FrameTime)) {
    GUEST_ORIG(Timer_FrameTime)(ctx, base);
    if (t_drawing && ctx.f[1] > 0.0) ctx.f[1] = g_drawn_seconds;
}

// Animation

// A model's animation advances in whole 1/120 s steps, the rest carried to its next update. A console frame is four of
// them, but at higher frame rates the count changed from frame to frame, one and two at 100 fps, one and none past 120,
// so poses and root motion moved in jerks. Frames shorter than the console's now advance by their own time.

// the model's animation: +0x18 its clock, whose +0x24 is the carried time; +0x20 set once this update stepped
constexpr uint32_t kAnimationClock = 0x18;
constexpr uint32_t kClockCarry = 0x24;
constexpr uint32_t kAnimationStepped = 0x20;

static void WF(uint32_t va, float value) {
    uint32_t raw;
    std::memcpy(&raw, &value, 4);
    W32(va, raw);
}

PPC_EXTERN_FUNC(GUEST_ORIG(Animation_Step));

// (animation, model, float* frame time): rounds the frame time down to whole steps
PPC_FUNC(GUEST(Animation_Step)) {
    uint32_t animation = uint32_t(ctx.r[3]);
    uint32_t time = uint32_t(ctx.r[5]);
    if (GF(time) >= fcip::kConsoleFrame) {
        GUEST_ORIG(Animation_Step)(ctx, base);
        return;
    }
    uint32_t carry = R32(animation + kAnimationClock) + kClockCarry;
    WF(time, GF(time) + GF(carry));
    WF(carry, 0.0f);
    W8(animation + kAnimationStepped, 1);
}

// Movies

// A movie sequence plays each frame at the time its last frame ended, a console frame behind the characters and the
// camera. At uneven high frame rates that lag was a different length every frame, so what a sequence moves, like the
// jetski Val rides in the intro, shook against the view. It now always plays a console frame behind.

// a playing sequence: the sequence, then its time
constexpr uint32_t kSequenceEnd = 0x3C;
constexpr float kPastStart = 0.0001f;  // a key right at the start would fire again at the same time

struct Movie {
    float start = 0.0f;
    float now = 0.0f;
};

static std::unordered_map<uint32_t, Movie> g_movies;  // by playing sequence

// r31 the playing sequence, f31 the frame time, f0 the time it plays at, about to be stored
void MovieTime(PPCContext& ctx, uint8_t*) {
    Movie& movie = g_movies[uint32_t(ctx.r[31])];
    float last = float(ctx.f[0]);
    bool started = last == 0.0f || last != movie.now;  // or was sent elsewhere
    if (started) movie.start = last;
    movie.now = float(ctx.f[0] + ctx.f[31]);
    // its last frame keeps the game's time for the keys at the end
    if (started || movie.now > GF(R32(uint32_t(ctx.r[31])) + kSequenceEnd)) return;
    ctx.f[0] = std::max(movie.now - float(fcip::kConsoleFrame), movie.start + kPastStart);
}

// Animation ends

// A scripted scene plays an AI's next animation on the first tick past the last one's end. An end within a millisecond
// before a tick was missed until the next, and the idle played instead, like Val rising off her jetski in the intro.
// The end now takes the last tick's time.

// f0 = the game time just loaded
void AnimationEndTime(PPCContext& ctx, uint8_t*) { ctx.f[0] = g_tick_time; }

// Step ups

// A living entity's position query eases the shown height up a step by at least 0.075 per call, a rate tuned to the
// console's 30 fps; at high frame rates the step snapped. The least rise now follows the frame time. Bodies on the
// AI's ticks ease once a tick instead (EasedPosition below).

// f12 = 0.075 just loaded
void StepUpRate(PPCContext& ctx, uint8_t*) { ctx.f[12] *= fcip::FrameTime() / fcip::kConsoleFrame; }

// Small moves

// A living entity's step skips its move when the move is under 1 mm, a cut off tuned to the console's 30 fps steps.
// At high frame rates slow moves fell under it every step and were lost, so air control never pushed the player off a
// ledge's edge it hung on. The cut off now follows the step's time.

// f0 = 1e-6 just loaded, the least squared move; r22 the step's time
void LeastMove(PPCContext& ctx, uint8_t*) {
    double frames = std::min(GF(uint32_t(ctx.r[22])) / fcip::kConsoleFrame, 1.0);
    ctx.f[0] *= frames * frames;
}

// Ladder exits

// Climbing past a ladder's top lets go of it, and the ladder's script runs every frame the player still overlaps it,
// grabbing it again when the stick pushes on from the ledge side. At 30 fps the first step after letting go took the
// player out of the overlap, so the script stayed quiet until the player had landed away from the ladder; at high frame
// rates the overlap lasted many frames and the script grabbed again, so the player got stuck at the top. Grabs of that
// ladder are now skipped from letting go at the top until its script has gone a console frame without asking. Another
// ladder above it still takes the player on, as stacked ladders do at 30 fps.

constexpr int kExitPlayer = kEditor ? 30 : 29;
constexpr uint32_t kPlayerLadder = 0xB04;  // CPlayer: the ladder id it is on

static uint32_t g_exit_player = 0;
static uint32_t g_exit_ladder = 0;
static double g_hold_until = 0.0;

// the top exit's let go, kExitPlayer the player
void LadderTopExit(PPCContext& ctx, uint8_t*) {
    g_exit_player = uint32_t(ctx.r[kExitPlayer]);
    g_exit_ladder = R32(g_exit_player + kPlayerLadder);
    g_hold_until = g_game_seconds + fcip::kConsoleFrame;
}

PPC_EXTERN_FUNC(GUEST_ORIG(Player_SetLadder));

// (player, on, ladder id, ...)
PPC_FUNC(GUEST(Player_SetLadder)) {
    bool grab = (ctx.r[4] & 0xFF) != 0;
    bool same = uint32_t(ctx.r[3]) == g_exit_player && uint32_t(ctx.r[5]) == g_exit_ladder;
    bool held = same && g_game_seconds < g_hold_until;
    if (grab && held) {
        g_hold_until = g_game_seconds + fcip::kConsoleFrame;
        return;
    }
    GUEST_ORIG(Player_SetLadder)(ctx, base);
}

// Continuous emitters

// The 3D engine's continuous emitters spawn their particle count once a frame, so at high frame rates they made many
// times the console's particles. Each frame's count now follows the frame time, the fraction carried per emitter.
// A spawn that doesn't follow one on the frame before (a burst such as a muzzle flash or a bullet hit, or a stream's
// first frame) keeps the full count, as the console spawned it at once.

constexpr uint32_t kEmitterParams = 0x8;
constexpr uint32_t kParamsCount = 0xD4;   // particles per spawn
constexpr uint32_t kParamsPeriod = 0xE8;  // seconds between spawns, 0 for every update

struct EmitterSpawns {
    uint64_t frame = 0;  // the timer frame of the last spawn, 0 for none
    double at = 0.0;     // and its game time
    double carry = 0.0;
};

static std::unordered_map<uint32_t, EmitterSpawns> g_spawns;  // per emitter
static uint32_t g_params = 0;  // whose count is changed for the spawn call
static uint32_t g_count = 0;

// before the spawn call: r3 the emitter, f1 the frame time
void ScaleEmitterCount(PPCContext& ctx, uint8_t*) {
    double frame = ctx.f[1];
    uint32_t emitter = uint32_t(ctx.r[3]);
    uint32_t params = R32(emitter + kEmitterParams);
    EmitterSpawns& spawns = g_spawns[emitter];
    bool streaming = spawns.frame != 0 && g_frames - spawns.frame <= 1;
    // a period under a console frame spawned once a frame there
    float period = GF(params + kParamsPeriod);
    if (period > 0.0f && period < fcip::kConsoleFrame) {
        frame = g_game_seconds - spawns.at;
        streaming = spawns.frame != 0 && frame < fcip::kConsoleFrame;
    }
    spawns.frame = g_frames;
    spawns.at = g_game_seconds;
    if (!streaming) {
        spawns.carry = 0.0;
        return;
    }
    if (frame >= fcip::kConsoleFrame) return;  // the spawn thins itself below 30 fps
    g_params = params;
    g_count = R32(g_params + kParamsCount);
    double& carry = spawns.carry;
    double count = g_count * frame / fcip::kConsoleFrame + carry;
    double whole = std::floor(count);
    carry = count - whole;
    W32(g_params + kParamsCount, uint32_t(whole));
}

// after the spawn call, or past it for an emitter out of view
void RestoreEmitterCount(PPCContext&, uint8_t*) {
    if (!g_params) return;
    W32(g_params + kParamsCount, g_count);
    g_params = 0;
}

// Particles from particles

// A particle that spawns others without a period, as a bullet hit's dust does, spawns them every update, so at high
// frame rates the dust was several times too thick. It now spawns them once per console frame of its age.

constexpr uint32_t kParticleAge = 0x34;
constexpr uint32_t kParticleLife = 0x38;
constexpr int kChildDue = kEditor ? 12 : 5;
constexpr int kChildAge = kEditor ? 13 : 6;
constexpr int kChildOld = kEditor ? 27 : 23;

static double ConsoleFramesBegun(double seconds) { return std::ceil(seconds / fcip::kConsoleFrame - 0.01); }

// f0 = the period, kChildAge the particle's age, past kChildDue to spawn, kChildOld the particle an update ago
void SpawnFromParticle(PPCContext& ctx, uint8_t*) {
    if (ctx.f[0] >= fcip::kConsoleFrame) return;
    uint32_t last = uint32_t(ctx.r[kChildOld]);
    // its last update can come after its life, but not into another console frame
    double age = std::min(ctx.f[kChildAge], double(GF(last + kParticleLife)));
    if (ConsoleFramesBegun(age) == ConsoleFramesBegun(GF(last + kParticleAge))) ctx.f[kChildAge] = ctx.f[kChildDue];
}

// Particle paths

// A particle's speed and growth hold for a whole 30 fps frame and it looks for what it hits once in each. At high frame
// rates it fell up to 0.3 m/s faster, bullet cases bounced lower and explosion sparks stayed far smaller. All of it now
// goes by the console frames of its life.

using Vector = std::array<float, 3>;

constexpr uint32_t kParticlePosition = 0x4;
constexpr uint32_t kParticleVelocity = 0x10;
constexpr uint32_t kParticleScale = 0x3C;
constexpr uint32_t kParticleFirstSize = 0x44;
// a particle's settings, named as in the game's particle libraries
constexpr uint32_t kParamsSpeedFadeOut = 0x3C;
constexpr uint32_t kParamsSpeedAccel = 0x40;
constexpr uint32_t kParamsSizeSpeed = 0x6C;
constexpr uint32_t kParamsSizeFadeIn = 0x70;
constexpr uint32_t kParamsTurbulenceSize = 0xB4;
constexpr uint32_t kParamsTurbulenceSpeed = 0xB8;
constexpr uint32_t kParamsGravity = 0xEC;
constexpr uint32_t kParamsFlags = 0x94;
constexpr uint32_t kHitFlags = 0x600;  // what it hits: 0x200 the terrain, 0x400 anything, by a ray along its way
constexpr uint32_t kHitAnything = 0x400;
constexpr float kLeastPushedSpeed = 0.00316f;  // SpeedAccel leaves slower ones alone

constexpr int kPathParams = kEditor ? 24 : 20;
constexpr int kPathParticle = kEditor ? 26 : 22;
constexpr int kPathLast = kEditor ? 27 : 23;
constexpr int kPathFrame = kEditor ? 30 : 29;

struct ParticlePath {
    uint32_t params;
    uint32_t particle;
    uint32_t last;  // itself an update ago
    double age = GF(particle + kParticleAge);
    double last_age = GF(last + kParticleAge);
    double begun = std::floor(age / fcip::kConsoleFrame);  // console frames of its life
    double last_begun = std::floor(last_age / fcip::kConsoleFrame);
    float scale = GF(last + kParticleScale);
    bool new_frame = begun > last_begun;
    bool slow = age - last_age >= fcip::kConsoleFrame;  // 30 fps or below, left as it is

    double Into() const { return age - begun * fcip::kConsoleFrame; }
};

static ParticlePath ReadPath(PPCContext& ctx) {
    return {uint32_t(ctx.r[kPathParams]), uint32_t(ctx.r[kPathParticle]), uint32_t(ctx.r[kPathLast])};
}

static Vector ReadVector(uint32_t va) { return {GF(va), GF(va + 4), GF(va + 8)}; }

static void WriteVector(uint32_t va, const Vector& vector) {
    for (uint32_t i = 0; i < 3; i++) WF(va + i * 4, vector[i]);
}

static Vector Plus(const Vector& a, const Vector& b, double times) {
    Vector sum;
    for (int i = 0; i < 3; i++) sum[i] = float(a[i] + b[i] * times);
    return sum;
}

static Vector TurbulenceSpeed(const ParticlePath& path, double age) {
    float speed = GF(path.params + kParamsTurbulenceSize) * path.scale;
    if (speed == 0.0f) return {};
    double angle = GF(path.params + kParamsTurbulenceSpeed) * age;
    return {float(speed * std::cos(angle)), float(speed * std::sin(angle)), 0.0f};
}

// how fast it moves in the console frame that ends at that age
static Vector MovingSpeed(const ParticlePath& path, const Vector& speed, double age) {
    double fade = GF(path.params + kParamsSpeedFadeOut);
    double left = std::max(GF(path.last + kParticleLife) - age, 0.0);
    double kept = fade != 0.0 && left < fade ? left / fade * path.scale : 1.0;
    return Plus(TurbulenceSpeed(path, age), speed, kept);
}

// its speed for the next console frame
static Vector PushedSpeed(const ParticlePath& path, Vector speed) {
    double push = path.scale * fcip::kConsoleFrame;
    speed = Plus(speed, ReadVector(path.params + kParamsGravity), push);
    float length = std::sqrt(speed[0] * speed[0] + speed[1] * speed[1] + speed[2] * speed[2]);
    if (length <= kLeastPushedSpeed) return speed;
    return Plus(speed, speed, GF(path.params + kParamsSpeedAccel) * push / length);
}

// a particle just moved: only up to the end of its console frame yet
void ParticleMoved(PPCContext& ctx, uint8_t*) {
    ParticlePath path = ReadPath(ctx);
    if (path.slow) return;
    Vector position = ReadVector(path.last + kParticlePosition);
    Vector speed = ReadVector(path.last + kParticleVelocity);
    double frame_end = (path.last_begun + 1.0) * fcip::kConsoleFrame;
    double moved = std::min(path.age, frame_end) - path.last_age;
    position = Plus(position, MovingSpeed(path, speed, frame_end), moved);
    // the game adds this next
    position = Plus(position, TurbulenceSpeed(path, path.age), path.last_age - path.age);
    WriteVector(path.particle + kParticlePosition, position);
    WriteVector(path.particle + kParticleVelocity, path.new_frame ? PushedSpeed(path, speed) : speed);
}

static double g_particle_frame = 0.0;

// kPathFrame = how many seconds ahead it looks for what it hits, a console frame at the end of one. True for no look
bool ParticleLooks(PPCContext& ctx, uint8_t*) {
    ParticlePath path = ReadPath(ctx);
    if (path.slow) return false;
    if (!path.new_frame) return (R32(path.params + kParamsFlags) & kHitFlags) == kHitAnything;
    g_particle_frame = std::exchange(ctx.f[kPathFrame], fcip::kConsoleFrame);
    return false;
}

// after it looked: the rest of its move, or until its console frame ends still the speed it hit the terrain with
void ParticleLooked(PPCContext& ctx, uint8_t*) {
    ParticlePath path = ReadPath(ctx);
    if (path.slow) return;
    if (!path.new_frame) {
        WriteVector(path.particle + kParticleVelocity, ReadVector(path.last + kParticleVelocity));
        return;
    }
    ctx.f[kPathFrame] = g_particle_frame;
    Vector position = ReadVector(path.particle + kParticlePosition);
    Vector speed = ReadVector(path.particle + kParticleVelocity);
    Vector moving = MovingSpeed(path, speed, (path.begun + 1.0) * fcip::kConsoleFrame);
    WriteVector(path.particle + kParticlePosition, Plus(position, moving, path.Into()));
}

// the size at the start of a console frame but the first, from the size some seconds into it. One that grows by over 1
// a frame was past 1 by then.
static double SizeAtStart(double size, double rate, double into) {
    double growth = rate * into;
    if (rate * fcip::kConsoleFrame <= 1.0 && size - growth <= 1.0) return size - growth;
    return (size + std::sqrt(std::max(size * size - 4.0 * growth, 0.0))) / 2.0;
}

// f13 = a particle's growth this frame, f0 its size, which past 1 slows it
void ParticleGrown(PPCContext& ctx, uint8_t*) {
    ParticlePath path = ReadPath(ctx);
    if (path.slow) return;
    double rate = GF(path.params + kParamsSizeSpeed) * path.scale;
    double first = GF(path.last + kParticleFirstSize);
    double fade_in = GF(path.params + kParamsSizeFadeIn);
    // one that ends with a console frame is over by it, as those run a little over 1 / 30 s
    auto fading = [&](double age) { return age < fade_in - 0.0005; };
    auto faded = [&](double age) { return first * age / fade_in; };
    auto grown = [&](double size, double seconds) { return size + rate * seconds / std::max(size, 1.0); };

    double start = first;
    double last_begun = path.last_begun * fcip::kConsoleFrame;
    if (last_begun > 0.0) {
        start = fading(last_begun) ? faded(last_begun) : SizeAtStart(ctx.f[0], rate, path.last_age - last_begun);
    }
    double begun = path.begun * fcip::kConsoleFrame;
    if (path.new_frame) start = fading(begun) ? faded(begun) : grown(start, fcip::kConsoleFrame);
    ctx.f[13] = float(grown(start, path.Into()) - ctx.f[0]);
}

// AI path arrival

// An AI following a path also arrives once it starts moving away from its point within two frames of travel, a
// window sized by the frame time. At high frame rates the window shrank until a blocked AI never arrived and walked on
// the spot. The window keeps the console's frame as its least.

// f1 = the frame time just returned, before speed times 2
void ArrivalFrameTime(PPCContext& ctx, uint8_t*) { ctx.f[1] = std::max(ctx.f[1], fcip::kConsoleFrame); }

// Loading screen

// The loading screen's spinner turns 6 degrees each draw, and its fade out drops the alpha by 10 each draw, which the
// console drew at 30 fps at most. At high frame rates both ran as fast as the screen redrew. Each draw now moves by
// its share of a console frame of real time, as the loading screen draws outside the game's frame clock.

using Clock = std::chrono::steady_clock;

constexpr int32_t kFadeStart = 250;  // the fade's first alpha, set by 82156810
constexpr int32_t kFadeStep = 10;

// console frames of real time since the last draw; a draw slower than the console's frame still moves one whole
// step, as it did there
static double DrawFrames(Clock::time_point& last) {
    Clock::time_point now = Clock::now();
    double frames = std::chrono::duration<double>(now - last).count() / fcip::kConsoleFrame;
    last = now;
    return std::min(frames, 1.0);
}

// f13 = 6.0, before the spinner's angle adds it
void LoadingIconTurn(PPCContext& ctx, uint8_t*) {
    static Clock::time_point last;
    ctx.f[13] = float(ctx.f[13] * DrawFrames(last));
}

// r31 = the fade's alpha just stepped down by 10, after the draw at the alpha before
void LoadingFadeStep(PPCContext& ctx, uint8_t*) {
    static Clock::time_point last;
    static double carry = 0.0;
    int32_t before = int32_t(ctx.r[31]) + kFadeStep;
    if (before == kFadeStart) carry = 0.0;
    double step = kFadeStep * DrawFrames(last) + carry;
    double whole = std::floor(step);
    carry = step - whole;
    ctx.r[31] = uint64_t(int64_t(before - int32_t(whole)));
    d3d::FirstViewFade();
}

// Flickering lights

// Lights that flicker at random, 360 across the levels, rolled a new brightness every time they were drawn, so at high
// frame rates they shimmered. Each now keeps its roll for a console frame of real time.

struct FlickerRoll {
    int64_t frame = -1;  // the console frame it was rolled in
    uint64_t number = 0;
};

static std::unordered_map<uint32_t, FlickerRoll> g_flickers;

// r3 = the number just rolled, r31 = the light's flicker
void LightFlicker(PPCContext& ctx, uint8_t*) {
    double seconds = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    int64_t frame = int64_t(seconds / fcip::kConsoleFrame);
    FlickerRoll& roll = g_flickers[uint32_t(ctx.r[31])];
    if (roll.frame != frame) roll = {frame, ctx.r[3]};
    ctx.r[3] = roll.number;
}

// Underwater bob

// Swimming below p_waterbob_mindepth bobs the view: every update adds a sine of the bob phase to the pitch and roll
// the last update left, so the swing grew with the frame rate. Each update now adds its share of a console frame,
// and the roll's pull back to level near the surface follows the frame time too.

constexpr int kBobPitch = kEditor ? 27 : 29;  // p_waterbob_pitch
constexpr int kBobRoll = kEditor ? 26 : 28;   // p_waterbob_roll
constexpr int kBobDepth = kEditor ? 31 : 30;  // depth past p_waterbob_mindepth in 0..1

static double ConsoleFrames() { return fcip::FrameTime() / fcip::kConsoleFrame; }

// before the pitch adds sine times depth times p_waterbob_pitch
void WaterBobPitch(PPCContext& ctx, uint8_t*) { ctx.f[kBobPitch] = float(ctx.f[kBobPitch] * ConsoleFrames()); }

// before the roll adds p_waterbob_roll's swing and scales it by depth
void WaterBobRoll(PPCContext& ctx, uint8_t*) {
    double depth = ctx.f[kBobDepth];
    double frames = ConsoleFrames();
    double kept = std::pow(depth, frames);
    double swing = frames;
    // the swing that settles at the same roll as the console's pull back
    if (depth > 0.001 && depth < 1.0) swing = depth * (1.0 - kept) / ((1.0 - depth) * kept);
    ctx.f[kBobRoll] = float(ctx.f[kBobRoll] * swing);
    ctx.f[kBobDepth] = float(kept);
}

// Swimming up

// Holding jump under water asks for a rise of 25 times the frame time as its speed, which at the console's 30 fps is
// 0.83 m/s; at high frame rates the player barely rose. It now asks for the console's speed at any frame rate.

// f30 = 25 times the frame time
void SwimUpSpeed(PPCContext& ctx, uint8_t*) { ctx.f[30] = float(ctx.f[30] / ConsoleFrames()); }

// Weapon sway

// The weapon trails the view by the degrees it turned since the last frame, so at high frame rates it hardly swayed.
// The turn is now counted per console frame.

// f0 = the turn since the last frame, before its limit of 2 degrees
void SwayTurn(PPCContext& ctx, uint8_t*) { ctx.f[0] = float(ctx.f[0] / ConsoleFrames()); }

// Fire rate

// A weapon fires on the first frame past its fire_rate, so at 30 fps 0.07 and 0.08 s guns both fired every 0.1 s; at
// high frame rates they fired up to 40% faster. The gap is now the console's in whole frames. A shot can fall up to a
// frame late, so the next one counts from when it was due and the pace holds at every frame rate.

struct Hand {
    uint32_t flag;
    uint32_t last_shot;  // in its weapon, game time
};
constexpr Hand kHands[] = {{1, 28}, {2, 32}};

static double g_fire_gap = 0.0;  // the firing weapon's, 0 for the AI's ticks and slow frames, which already round it

// The frames a gap takes by the console's clock. Its rounding decides whether 0.1 s takes 3 or 4, 3.6 on average.
static int GapFrames(double since, float seconds) {
    double start = ConsoleClock(since);
    int frames = std::max(int(seconds / fcip::kConsoleFrame), 1);
    while (float(ConsoleClock(since + frames * fcip::kConsoleFrame) - start) < seconds) frames++;
    return frames;
}

// f13 = the least seconds since the last shot, r11 = the hands firing, r21 = their weapon
void FireGap(PPCContext& ctx, uint8_t*) {
    g_fire_gap = 0.0;
    if (fcip::FrameTime() >= fcip::kConsoleFrame) return;
    const Hand& hand = uint32_t(ctx.r[11]) & kHands[0].flag ? kHands[0] : kHands[1];
    float last_shot = GF(uint32_t(ctx.r[21]) + hand.last_shot);
    g_fire_gap = GapFrames(last_shot, float(ctx.f[13])) * fcip::kConsoleFrame;
    ctx.f[13] = g_fire_gap - 0.001;  // the shot times are rounded to singles
}

// r11 = the hands firing, r21 = their weapon, f31 = now, in place of the game's storing it
bool FireTimeKept(PPCContext& ctx, uint8_t*) {
    double now = ctx.f[31];
    for (const Hand& hand : kHands) {
        if (!(uint32_t(ctx.r[11]) & hand.flag)) continue;
        uint32_t last_shot = uint32_t(ctx.r[21]) + hand.last_shot;
        double due = GF(last_shot) + g_fire_gap;
        bool just_due = g_fire_gap > 0.0 && now > due && now - due < fcip::FrameTime();
        WF(last_shot, float(just_due ? due : now));
    }
    return true;
}

// View turns

// The view's own turns move by a share of what is left each update: following a vehicle's pitch and roll, to a fist
// attack's target and back, and to the ground's slope when crawling. At high frame rates they snapped. The share now
// follows the frame time.

// a console frame's share, for this frame's time
static double FrameShare(double share) { return 1.0 - std::pow(1.0 - share, ConsoleFrames()); }

// the share just loaded
void ViewShareF1(PPCContext& ctx, uint8_t*) { ctx.f[1] = FrameShare(ctx.f[1]); }
void ViewShareF3(PPCContext& ctx, uint8_t*) { ctx.f[3] = FrameShare(ctx.f[3]); }

// Eases

// The gun's sway, a character's aim, a riding view's return to the middle and the grass fading around a crawling player
// close in by a rate times the frame time, which in the console's long frames adds up to more, so at high frame rates
// they lagged behind.

// the rate whose steps add up to the console's
static double EaseRate(double rate) {
    double frame = fcip::FrameTime();
    return frame > 0.0 ? FrameShare(rate * fcip::kConsoleFrame) / frame : rate;
}

// the rate just loaded
void EaseRateF1(PPCContext& ctx, uint8_t*) { ctx.f[1] = EaseRate(ctx.f[1]); }
void EaseRateF10(PPCContext& ctx, uint8_t*) { ctx.f[10] = EaseRate(ctx.f[10]); }
void EaseRateF12(PPCContext& ctx, uint8_t*) { ctx.f[12] = EaseRate(ctx.f[12]); }
void EaseRateF13(PPCContext& ctx, uint8_t*) { ctx.f[13] = EaseRate(ctx.f[13]); }

// f12 = the frame's share, f31 the rate
void GrassFadeShare(PPCContext& ctx, uint8_t*) { ctx.f[12] = FrameShare(ctx.f[31] * fcip::kConsoleFrame); }

// Aim zoom

// Aiming zooms by a share of what is left each update, the share growing to all of it over 12 console frames. At high
// frame rates it was applied many more times on the way, so the zoom was done in half the time.

constexpr double kZoomFrames = 12.0;

// what those frames leave of the zoom, the nth keeping 1 - n / kZoomFrames of it
static double ZoomLeft(double frames) {
    double kept = std::lgamma(kZoomFrames) - std::lgamma(kZoomFrames - frames);
    return std::exp(kept - frames * std::log(kZoomFrames));
}

// f7 = what is left, f0 = the share, just grown by the frame time f1
void AimZoomStep(PPCContext& ctx, uint8_t*) {
    double now = ctx.f[0] * kZoomFrames;
    double last = now - ctx.f[1] / fcip::kConsoleFrame;
    if (now == last || now >= kZoomFrames) return;
    ctx.f[7] *= (1.0 - ZoomLeft(now) / ZoomLeft(last)) / ctx.f[0];
}

// Blinking HUD

// The HUD's low adrenaline and breath bars and the chosen marker on the radar and compass blink by adding the frame
// time's share to a whole number, which drops the fraction. At high frame rates they slowed, and past 500 fps the
// markers stopped. They now add it on the 30 fps ticks.

// f1 = the frame time they blink by
void BlinkTime(PPCContext& ctx, uint8_t*) { ctx.f[1] = float(ConsoleTick()); }

// Other players' movement

// In system link games a player or vehicle another console controls is drawn easing to its body by a share each update,
// as the body jumps at every packet. At high frame rates the easing was over at once and the jumps showed. The share
// now follows the frame time.

// f31 = the share of the old position kept
void NetPositionKept(PPCContext& ctx, uint8_t*) { ctx.f[31] = float(std::pow(ctx.f[31], ConsoleFrames())); }

// f12 = 0.3 just loaded, the share turned
void NetTurnShare(PPCContext& ctx, uint8_t*) { ctx.f[12] = FrameShare(ctx.f[12]); }

// Feral vision's brightness

// Feral vision pulls the eye adaptation's brightness back to normal each update, keeping a share as strong as itself.
// At high frame rates it snapped back as the vision faded. The share now follows the frame time.

// f0 = the share kept
void FeralBrightnessKept(PPCContext& ctx, uint8_t*) { ctx.f[0] = float(std::pow(ctx.f[0], ConsoleFrames())); }

// End of match view

// Once a multiplayer match ends the view circles the map a degree each update. It now follows the frame time.

// f0 = its angle, before the degree is added
void CirclingView(PPCContext& ctx, uint8_t*) { ctx.f[0] += ConsoleFrames() - 1.0; }

// Virtual keyboard

#if HAS_VirtualKeyboard_Update  // the editor never opens it

// The virtual keyboard's idle animation steps one of its 360 frames each update, a rate tuned to the console's 30 fps;
// at high frame rates it cycled many times a second and the page shook. It now steps by console frames of time.

constexpr uint32_t kKeyboardIdleFrame = 0x118;  // the frame it shows next, 0 to 359
constexpr double kKeyboardIdleFrames = 360.0;

PPC_EXTERN_FUNC(GUEST_ORIG(VirtualKeyboard_Update));

// (keyboard)
PPC_FUNC(GUEST(VirtualKeyboard_Update)) {
    static double frame = 0.0;
    frame = std::fmod(frame + ConsoleFrames(), kKeyboardIdleFrames);
    W32(uint32_t(ctx.r[3]) + kKeyboardIdleFrame, uint32_t(frame));
    GUEST_ORIG(VirtualKeyboard_Update)(ctx, base);
}
#endif

// Physics ticks

// The physics world steps its rigid bodies, vehicles and ragdolls once a frame, cut into steps no longer than each
// body's max_time_step. Their waking and sleeping was tuned to the console's 30 fps frames, so at high frame rates a
// body that a small impulse woke fell asleep again before it got going, and River's guard towers stayed up. Those
// bodies now step through the world's own time granularity on the same 30 fps ticks as the AI and the player, which the
// console stepped in one frame. A tick a body can't finish in whole steps leaves time over, which the next tick owes
// and which the engine shows by pushing the pose ahead along the velocity. Frames between ticks keep that time owed,
// and while they run each body is shown blended from its last three ticks at the times they reached, with the time over
// kept aside so the pose isn't pushed ahead as well. The last tick falls short of its time by up to a step, so bodies
// that leave time over are shown a step late: running on past the last tick missed the turn that came next and snapped
// back at every tick. The last tick's pose and time over are put back before the world steps again. A body the game
// moves itself shows as moved.
// The engine rebuilds a vehicle's wheel parts from each wheel's suspension length, spin and steering whenever the game
// sends a drive action, which a driver does every frame, so blended parts went back to the last tick's. The wheels'
// length and spin are blended instead and the parts rebuilt from them.

// CPhysicalWorld: time granularity and its carry, the active rigid list
constexpr uint32_t kWorldGranularity = 0x3C;
constexpr uint32_t kWorldCarry = 0x20C;
constexpr uint32_t kWorldRigid = 0x1CC;
// CPhysicalEntity: orientation (x, y, z, w), next in its list, parts, part count and position
constexpr uint32_t kEntityRotation = 0x68;
constexpr uint32_t kEntityNext = 0x78;
constexpr uint32_t kEntityParts = 0xAC;
constexpr uint32_t kEntityPartCount = 0x104;
constexpr uint32_t kEntityPosition = 0x118;
// CRigidEntity: time over from its last step, owed by its next and shown ahead by GetStatus until then
constexpr uint32_t kEntityTimeOver = 0x1B0;
constexpr uint32_t kEntityMaxStep = 0x1D0;  // seconds, its longest step
// CWheeledVehicleEntity: hull part count, its wheels' parts come after them, and the wheels
constexpr uint32_t kVehicleHullParts = 0xE24;
constexpr uint32_t kVehicleWheels = 0x6CC;
constexpr uint32_t kWheelSize = 0xEC;
constexpr uint32_t kWheelLength = 0x30;    // suspension length
constexpr uint32_t kWheelSpin = 0x38;      // radians
constexpr uint32_t kWheelSpinRate = 0x3C;  // radians per second
// a part: position and orientation relative to its entity
constexpr uint32_t kPartSize = 0x54;
constexpr uint32_t kPartPosition = 0xC;
constexpr uint32_t kPartRotation = 0x18;

constexpr float kTick = 1.0f / 30.0f;
constexpr float kTurn = 6.2831853f;
constexpr uint32_t kMaxParts = 128;  // a ragdoll has more than 32
constexpr uint32_t kMaxBodies = 4096;

struct Pose {
    float position[3];
    float rotation[4];
    bool operator==(const Pose& other) const { return std::memcmp(this, &other, sizeof(Pose)) == 0; }
};

using Body = std::vector<Pose>;  // the entity, then its parts

struct Wheel {
    float length;
    float spin;
    float spin_rate;
};

using Wheels = std::vector<Wheel>;  // empty for a body without wheels

struct Sample {
    Body body;
    Wheels wheels;
    float time_over;
    float tick_at;  // when its tick ended, on the clock ShowTicked's since is on
};

struct TickedBody {
    Sample older;  // before's tick over again when there is none to blend from
    Sample before;
    Sample after;  // the last tick
    Body shown;
    Wheels shown_wheels;
    std::vector<bool> blended;  // per pose, whether shown is ours; the game may set a part itself
    bool moved;                 // the game moved it since the last tick
    bool turned = false;        // its pilot turns it on the ticks
};

static std::unordered_map<uint32_t, TickedBody> g_ticked;

static Pose ReadPose(uint32_t position, uint32_t rotation) {
    Pose pose;
    for (int i = 0; i < 3; i++) pose.position[i] = GF(position + i * 4);
    for (int i = 0; i < 4; i++) pose.rotation[i] = GF(rotation + i * 4);
    return pose;
}

static void WritePose(uint32_t position, uint32_t rotation, const Pose& pose) {
    for (int i = 0; i < 3; i++) WF(position + i * 4, pose.position[i]);
    for (int i = 0; i < 4; i++) WF(rotation + i * 4, pose.rotation[i]);
}

static uint32_t PartCount(uint32_t entity) { return std::min(R32(entity + kEntityPartCount), kMaxParts); }

static Body ReadBody(uint32_t entity) {
    Body body{ReadPose(entity + kEntityPosition, entity + kEntityRotation)};
    uint32_t parts = R32(entity + kEntityParts);
    for (uint32_t i = 0, n = parts ? PartCount(entity) : 0; i < n; i++) {
        uint32_t part = parts + i * kPartSize;
        body.push_back(ReadPose(part + kPartPosition, part + kPartRotation));
    }
    return body;
}

// pose 0 is the entity's, then its parts'
static void WriteBodyPose(uint32_t entity, size_t i, const Pose& pose) {
    if (i == 0) return WritePose(entity + kEntityPosition, entity + kEntityRotation, pose);
    uint32_t part = R32(entity + kEntityParts) + uint32_t(i - 1) * kPartSize;
    WritePose(part + kPartPosition, part + kPartRotation, pose);
}

// normalised lerp along the shorter arc
static void BlendRotation(const float (&a)[4], const float (&b)[4], float t, float (&blended)[4]) {
    float dot = 0.0f;
    for (int i = 0; i < 4; i++) dot += a[i] * b[i];
    float side = dot < 0.0f ? -1.0f : 1.0f;
    float length = 0.0f;
    for (int i = 0; i < 4; i++) {
        blended[i] = a[i] + (b[i] * side - a[i]) * t;
        length += blended[i] * blended[i];
    }
    float scale = length > 0.0f ? 1.0f / std::sqrt(length) : 1.0f;
    for (float& value : blended) value *= scale;
}

static Pose Blend(const Pose& a, const Pose& b, float t) {
    Pose pose;
    for (int i = 0; i < 3; i++) pose.position[i] = a.position[i] + (b.position[i] - a.position[i]) * t;
    BlendRotation(a.rotation, b.rotation, t, pose.rotation);
    return pose;
}

static Wheels ReadWheels(uint32_t entity) {
    Wheels wheels;
    if (R32(entity) != SYM_WheeledVehicleEntity_vtable) return wheels;
    uint32_t hull = R32(entity + kVehicleHullParts);
    for (uint32_t i = hull; i < PartCount(entity); i++) {
        uint32_t wheel = entity + kVehicleWheels + (i - hull) * kWheelSize;
        wheels.push_back({GF(wheel + kWheelLength), GF(wheel + kWheelSpin), GF(wheel + kWheelSpinRate)});
    }
    return wheels;
}

// also rebuilds the wheel parts, with the steering the game set
static void WriteWheels(PPCContext& ctx, uint32_t entity, const Wheels& wheels) {
    for (size_t i = 0; i < wheels.size(); i++) {
        uint32_t wheel = entity + kVehicleWheels + uint32_t(i) * kWheelSize;
        WF(wheel + kWheelLength, wheels[i].length);
        WF(wheel + kWheelSpin, wheels[i].spin);
    }
    CallGuest(ctx, SYM_WheeledVehicle_PlaceWheels, {entity});
}

// span is the seconds between the two; the spin rate tells how many turns the wheel made in them
static Wheel BlendWheel(const Wheel& a, const Wheel& b, float t, float span) {
    float expected = (a.spin_rate + b.spin_rate) * 0.5f * span;
    float turned = b.spin - a.spin;
    turned += kTurn * std::round((expected - turned) / kTurn);
    return {a.length + (b.length - a.length) * t, a.spin + turned * t, b.spin_rate};
}

// one of the world's lists, which only ever hold live entities
template <class Visit>
static void ForEntities(uint32_t list, Visit visit) {
    uint32_t entity = R32(list);
    for (uint32_t n = 0; entity && n < kMaxBodies; n++) {
        visit(entity);
        entity = R32(entity + kEntityNext);
    }
}

// every body the world steps on its ticks
template <class Visit>
static void ForTickedEntities(uint32_t world, Visit visit) {
    ForEntities(world + kWorldRigid, visit);
}

// the blended bodies the world steps on this frame
template <class Visit>
static void ForBlended(uint32_t world, Visit visit) {
    ForTickedEntities(world, [&visit](uint32_t entity) {
        auto found = g_ticked.find(entity);
        if (found != g_ticked.end() && !found->second.moved) visit(entity, found->second);
    });
}

// the last tick's poses back where the blended ones are still shown, and the time over it left
static void RestoreTicked(PPCContext& ctx, uint32_t world) {
    ForBlended(world, [&ctx](uint32_t entity, TickedBody& body) {
        if (!body.shown_wheels.empty()) WriteWheels(ctx, entity, body.after.wheels);
        body.shown_wheels.clear();
        Body now = ReadBody(entity);
        for (size_t i = 0; i < body.blended.size() && i < now.size(); i++) {
            if (body.blended[i] && now[i] == body.shown[i]) WriteBodyPose(entity, i, body.after.body[i]);
        }
        if (GF(entity + kEntityTimeOver) == 0.0f) WF(entity + kEntityTimeOver, body.after.time_over);
    });
}

// A movie sequence places its boats and cars every frame and gives them the speed to its next frame, for the world's
// step to carry them there. Only a tick steps, so each one threw them a console frame ahead and the next frame back,
// like the boats jumping the ramp in Cliffs. They now stay where the movie puts them.

static std::unordered_map<uint32_t, uint64_t> g_movie_bodies;  // the frame a movie last placed each

// r29 = a rigid body or vehicle a movie just placed, about to get its speed
void MoviePlacedBody(PPCContext& ctx, uint8_t*) { g_movie_bodies[uint32_t(ctx.r[29])] = g_frames; }

// after a tick, before is where they were placed
static void KeepMovieBodies(uint32_t world, const std::unordered_map<uint32_t, Sample>& before) {
    std::erase_if(g_movie_bodies, [](const auto& entry) { return entry.second <= g_tick_frame_before; });
    ForTickedEntities(world, [&before](uint32_t entity) {
        auto movie = g_movie_bodies.find(entity);
        auto placed = before.find(entity);
        if (movie == g_movie_bodies.end() || movie->second != g_frames || placed == before.end()) return;
        WriteBodyPose(entity, 0, placed->second.body[0]);
        WF(entity + kEntityTimeOver, 0.0f);
    });
}

// a movie placed it since the last tick and is done with it, so it blends on from there
static bool MovieLetGo(uint32_t entity) {
    auto movie = g_movie_bodies.find(entity);
    return movie != g_movie_bodies.end() && movie->second != g_frames;
}

// tick is the time the world stepped, more than one console frame below 30 fps
static std::unordered_map<uint32_t, TickedBody> TickBodies(uint32_t world,
                                                           const std::unordered_map<uint32_t, Sample>& before,
                                                           float tick) {
    std::unordered_map<uint32_t, TickedBody> ticked;
    ForTickedEntities(world, [&](uint32_t entity) {
        auto found = before.find(entity);
        if (found == before.end()) return;
        Sample start = found->second;
        start.tick_at = kTick - tick;
        Sample after{ReadBody(entity), ReadWheels(entity), 0.0f, kTick};
        auto last = g_ticked.find(entity);
        bool known = last != g_ticked.end();
        bool moved = known && !MovieLetGo(entity) && start.body[0] != last->second.after.body[0];
        bool follows = known && !moved && !last->second.moved && last->second.before.body.size() == after.body.size();
        Sample older = start;
        if (follows) {
            older = last->second.before;
            older.tick_at -= tick;
        }
        ticked[entity] = TickedBody{older, start, after, {}, {}, {}, moved, known && last->second.turned};
    });
    return ticked;
}

static void HideTimeOver(uint32_t world) {
    ForBlended(world, [](uint32_t entity, TickedBody& body) {
        body.after.time_over = GF(entity + kEntityTimeOver);
        WF(entity + kEntityTimeOver, 0.0f);
    });
}

// the time a sample's pose reached, short of its tick by its time over
static float ReachedAt(const Sample& sample) { return sample.tick_at - sample.time_over; }

// the two samples a body shows between
struct Between {
    const Sample& from;
    const Sample& to;
    float span;  // seconds
    float part;
};

// since is how long ago the last tick was; the frame is shown a console frame late, so that tick ends at kTick
static Between ShownBetween(uint32_t entity, const TickedBody& body, float since) {
    float step = GF(entity + kEntityMaxStep);
    float shown_at = step < kTick ? since - step : since;  // a step as long as the tick leaves no time over
    bool late = shown_at >= ReachedAt(body.before);
    const Sample& from = late ? body.before : body.older;
    const Sample& to = late ? body.after : body.before;
    float span = ReachedAt(to) - ReachedAt(from);
    float part = span > 0.0f ? std::clamp((shown_at - ReachedAt(from)) / span, 0.0f, 1.0f) : 1.0f;
    return {from, to, span, part};
}

// the entity's own pose; a pilot's turn is set at the tick itself, so it blends over the whole tick
static Pose ShownPose(uint32_t entity, const TickedBody& body, float since) {
    auto [from, to, span, t] = ShownBetween(entity, body, since);
    Pose pose = Blend(from.body[0], to.body[0], t);
    if (!body.turned) return pose;
    float tick_part = (since - body.before.tick_at) / (body.after.tick_at - body.before.tick_at);
    Pose turn = Blend(body.before.body[0], body.after.body[0], std::clamp(tick_part, 0.0f, 1.0f));
    std::memcpy(pose.rotation, turn.rotation, sizeof(pose.rotation));
    return pose;
}

static void ShowTicked(PPCContext& ctx, uint32_t world, float since) {
    ForBlended(world, [&ctx, since](uint32_t entity, TickedBody& body) {
        Body now = ReadBody(entity);
        if (now.size() != body.after.body.size() || body.before.body.size() != body.after.body.size()) return;
        auto [from, to, span, t] = ShownBetween(entity, body, since);
        size_t wheels = body.after.wheels.size();
        body.shown.resize(now.size());
        body.blended.assign(now.size(), false);
        for (size_t i = 0; i < now.size() - wheels; i++) {
            if (now[i] != body.after.body[i]) continue;
            body.shown[i] = i == 0 ? ShownPose(entity, body, since) : Blend(from.body[i], to.body[i], t);
            body.blended[i] = true;
            WriteBodyPose(entity, i, body.shown[i]);
        }
        for (size_t i = 0; i < wheels; i++) {
            body.shown_wheels.push_back(BlendWheel(from.wheels[i], to.wheels[i], t, span));
        }
        if (wheels > 0) WriteWheels(ctx, entity, body.shown_wheels);
    });
}

// AI characters' living entities step on the AI's ticks (AI ticks below), shown blended from their last two ticks.
// So do the local players': the step pins one at the foot of a steep slope and pushes it off by a fixed amount each
// step, tuned to the console's 30 fps steps, so at high frame rates it bounced back off small ledges.
// The position query's easing up a step takes the blended height, still at the foot of the step, for the end of the
// climb and stops. The tick now eases the true position and the frames blend between the eased ones.

constexpr uint32_t kWorldLiving = 0x1D0;
// CLivingEntity: the position its query last showed, the rise's rate and what is left of it, set once it steps up
constexpr uint32_t kLivingEase = 0x77C;
constexpr uint32_t kLivingEaseLeft = 0x78C;
constexpr uint32_t kLivingSteppedUp = 0x790;
constexpr uint64_t kLivingBodyFrames = 2;  // frames a body stays listed after its CPlayer last updated
constexpr float kSamePosition = 0.0005f;    // metres, past what the entity's own copy of it is off by
constexpr uint32_t kEntityPhysics = 0x250;  // CEntity
constexpr uint32_t kPlayerEntity = 0x04;    // CPlayer

// pe_status_pos: its type, the part asked for, -1 for the whole entity, and the position
constexpr uint32_t kStatusSize = 0x60;
constexpr uint32_t kStatusPartId = 0x4;
constexpr uint32_t kStatusPart = 0x8;
constexpr uint32_t kStatusPosition = 0x18;

using Position = std::array<float, 3>;
using Ease = std::array<float, 5>;  // kLivingEase to kLivingEaseLeft

struct LivingBody {
    Position from;
    Position to;
    Position shown;
    Position truth;  // as the last tick left it, not eased
    Ease ease;       // the easing after the last tick
    Position walked{};           // its animation's movement since the last tick
    float walked_seconds = 0.0f;
    uint64_t seen = 0;
    bool placed = false;
};

static std::unordered_map<uint32_t, LivingBody> g_living_bodies;  // by living entity

static uint32_t PlayerPhysics(uint32_t player) {
    uint32_t entity = player ? R32(player + kPlayerEntity) : 0;
    return entity ? R32(entity + kEntityPhysics) : 0;
}

static void ListLivingBody(uint32_t physics) {
    if (physics) g_living_bodies[physics].seen = g_frames;
}

template <size_t N>
static std::array<float, N> ReadFloats(uint32_t va) {
    std::array<float, N> values;
    for (uint32_t i = 0; i < N; i++) values[i] = GF(va + i * 4);
    return values;
}

template <size_t N>
static void WriteFloats(uint32_t va, const std::array<float, N>& values) {
    for (uint32_t i = 0; i < N; i++) WF(va + i * 4, values[i]);
}

static Position ReadPosition(uint32_t entity) { return ReadFloats<3>(entity + kEntityPosition); }
static void WritePosition(uint32_t entity, const Position& position) {
    WriteFloats(entity + kEntityPosition, position);
}

static Ease ReadEase(uint32_t entity) { return ReadFloats<5>(entity + kLivingEase); }

// the entity's own position query, which steps its easing
static Position QueryPosition(PPCContext& ctx, uint32_t entity) {
    static const uint32_t status = mem::AllocSystem(kStatusSize);
    for (uint32_t i = 0; i < kStatusSize; i += 4) W32(status + i, 0);
    W32(status, 1);
    W32(status + kStatusPartId, ~0u);
    W32(status + kStatusPart, ~0u);
    CallGuest(ctx, SYM_LivingEntity_GetStatus, {entity, status});
    return ReadFloats<3>(status + kStatusPosition);
}

// one tick of easing; the queries until the next tick then show the entity's position as it is
static Position EasedPosition(PPCContext& ctx, uint32_t entity, Ease& ease) {
    WriteFloats(entity + kLivingEase, ease);
    Position eased;
    OnAiTick([&] { eased = QueryPosition(ctx, entity); });
    ease = ReadEase(entity);
    WF(entity + kLivingEaseLeft, 0.0f);
    W8(entity + kLivingSteppedUp, 0);
    return eased;
}

// the listed bodies in the world's living list
template <class Visit>
static void ForLivingBodies(uint32_t world, Visit visit) {
    ForEntities(world + kWorldLiving, [&visit](uint32_t entity) {
        auto found = g_living_bodies.find(entity);
        if (found != g_living_bodies.end()) visit(entity, found->second);
    });
}

// true positions back along the axes still as shown; an axis the game moved the body on shows there at once. Swimming
// at the surface the game sets the height back every frame, which must not drop the rest of the tick's way forward.
static void RestoreLivingBodies(uint32_t world) {
    std::erase_if(g_living_bodies, [](const auto& entry) { return g_frames - entry.second.seen > kLivingBodyFrames; });
    ForLivingBodies(world, [](uint32_t entity, LivingBody& body) {
        Position now = ReadPosition(entity);
        for (int i = 0; i < 3; i++) {
            if (body.placed && std::abs(now[i] - body.shown[i]) < kSamePosition) continue;
            body.from[i] = now[i];
            body.to[i] = now[i];
            body.truth[i] = now[i];
            body.ease = ReadEase(entity);
        }
        body.placed = true;
        WritePosition(entity, body.truth);
    });
}

// how far the frame, shown a console frame late, is through the last AI tick
static float AiTickPart() {
    double left = fcip::kConsoleFrame - g_ai_carry;
    return std::clamp(float(1.0 - left / g_ai_span), 0.0f, 1.0f);
}

static void ShowLivingBodies(PPCContext& ctx, uint32_t world, bool ticked) {
    float t = AiTickPart();
    ForLivingBodies(world, [&ctx, ticked, t](uint32_t entity, LivingBody& body) {
        if (ticked) {
            body.truth = ReadPosition(entity);
            body.from = body.to;
            body.to = EasedPosition(ctx, entity, body.ease);
            body.walked = {};
            body.walked_seconds = 0.0f;
        }
        for (int i = 0; i < 3; i++) body.shown[i] = body.from[i] + (body.to[i] - body.from[i]) * t;
        WritePosition(entity, body.shown);
    });
}

// Every frame a character's animation asks its body for that frame's speed, and a tick only used the last one. The body
// is now asked for the average speed since the last tick.

// the entity update's stack: the speed it asks for and the seconds it was measured over
constexpr uint32_t kStackWalkSpeed = 0x54;
constexpr uint32_t kStackWalkSeconds = 0x74;

// r1 the stack, r29 the body, before it is asked
void WalkSpeed(PPCContext& ctx, uint8_t*) {
    auto found = g_living_bodies.find(uint32_t(ctx.r[29]));
    if (found == g_living_bodies.end()) return;
    LivingBody& body = found->second;
    uint32_t stack = uint32_t(ctx.r[1]);
    float seconds = GF(stack + kStackWalkSeconds);
    if (seconds <= 0.0f) return;
    Position speed = ReadFloats<3>(stack + kStackWalkSpeed);
    body.walked_seconds += seconds;
    for (int i = 0; i < 3; i++) {
        body.walked[i] += speed[i] * seconds;
        speed[i] = body.walked[i] / body.walked_seconds;
    }
    WriteFloats(stack + kStackWalkSpeed, speed);
}

PPC_EXTERN_FUNC(GUEST_ORIG(RigidEntity_StartStep));

// (entity, f1 step) frames between ticks step by 0, which would drop the time over the last tick owes the next
PPC_FUNC(GUEST(RigidEntity_StartStep)) {
    if (ctx.f[1] != 0.0) GUEST_ORIG(RigidEntity_StartStep)(ctx, base);
}

// Ragdolls

// A dead character's ragdoll steps by a fixed 17 ms on a clock of its own, so past 59 fps it moved in 59 fps steps.
// It now shows blended between its last two.

constexpr uint32_t kWorldIndependent = 0x1D4;
constexpr uint32_t kRagdollClock = 0x170;  // seconds since its last step, a whole step or more once asleep
constexpr float kRagdollStep = 0.017f;

struct Ragdoll {
    Body before;
    Body after;  // the last step
    Body shown;
    uint64_t seen;
};

static std::unordered_map<uint32_t, Ragdoll> g_ragdolls;
static double g_world_frame = 0.0;  // the frame time the world was given

PPC_EXTERN_FUNC(GUEST_ORIG(Ragdoll_StartStep));

// (ragdoll, f1 step) its clock runs every frame, not on the world's ticks
PPC_FUNC(GUEST(Ragdoll_StartStep)) {
    ctx.f[1] = g_world_frame;
    GUEST_ORIG(Ragdoll_StartStep)(ctx, base);
}

PPC_EXTERN_FUNC(GUEST_ORIG(Ragdoll_Step));

// (ragdoll, f1 step)
PPC_FUNC(GUEST(Ragdoll_Step)) {
    uint32_t entity = uint32_t(ctx.r[3]);
    Body before = ReadBody(entity);
    GUEST_ORIG(Ragdoll_Step)(ctx, base);
    g_ragdolls[entity] = {before, ReadBody(entity), {}, g_frames};
}

template <class Visit>
static void ForRagdolls(uint32_t world, Visit visit) {
    ForEntities(world + kWorldIndependent, [&visit](uint32_t entity) {
        auto found = g_ragdolls.find(entity);
        if (found != g_ragdolls.end()) visit(entity, found->second);
    });
}

// the last step's poses back where the blended ones still show
static void RestoreRagdolls(uint32_t world) {
    ForRagdolls(world, [](uint32_t entity, Ragdoll& ragdoll) {
        Body now = ReadBody(entity);
        for (size_t i = 0; i < now.size() && i < ragdoll.shown.size(); i++) {
            if (now[i] == ragdoll.shown[i]) WriteBodyPose(entity, i, ragdoll.after[i]);
        }
    });
}

static void ShowRagdolls(uint32_t world) {
    ForRagdolls(world, [](uint32_t entity, Ragdoll& ragdoll) {
        ragdoll.seen = g_frames;
        ragdoll.shown.clear();
        Body now = ReadBody(entity);
        if (now.size() != ragdoll.after.size() || now.size() != ragdoll.before.size()) return;
        float t = std::min(GF(entity + kRagdollClock) / kRagdollStep, 1.0f);
        for (size_t i = 0; i < now.size(); i++) {
            bool moved = now[i] != ragdoll.after[i];  // by the game
            if (moved) ragdoll.before[i] = ragdoll.after[i] = now[i];
            ragdoll.shown.push_back(Blend(ragdoll.before[i], ragdoll.after[i], t));
            WriteBodyPose(entity, i, ragdoll.shown[i]);
        }
    });
    std::erase_if(g_ragdolls, [](const auto& entry) { return entry.second.seen != g_frames; });
}

// Grenades, ropes and cloth

// The drag, bounces and stretch of grenades, rockets, ropes and cloth depend on their step, and every step a grenade
// touches something shortens its fuse. They now step on the 30 fps ticks too, shown blended between the last two.
// Scripts see a particle's hit once the frame shows it there.

// CParticleEntity: the number of its newest hit and each one's age in seconds
constexpr uint32_t kParticleNewestHit = 0x330;
constexpr uint32_t kParticleHitAge = 0x228;
constexpr uint32_t kHitSize = 0x50;
constexpr uint32_t kHits = 4;
constexpr float kNoHit = 1e10f;
// CRopeEntity: its segment count and points
constexpr uint32_t kRopeSegments = 0x150;
constexpr uint32_t kRopePoints = 0x160;
constexpr uint32_t kRopePointSize = 0x88;
// CSoftEntity: its vertices, up to their end, and a vertex's position and normal
constexpr uint32_t kClothVertices = 0x124;
constexpr uint32_t kClothEnd = 0x128;
constexpr uint32_t kClothVertexSize = 0x78;
constexpr uint32_t kClothPosition = 0x1C;
constexpr uint32_t kClothNormal = 0x58;

struct Hits {
    uint32_t newest;
    std::array<float, kHits> ages;
    bool operator==(const Hits&) const = default;
};

struct LooseState {
    Body body;
    std::vector<Position> points;  // a rope's or cloth's
    Hits hits;                     // a particle's
};

struct LooseBody {
    LooseState before;
    LooseState after;  // the last tick
    LooseState shown;
};

static std::unordered_map<uint32_t, LooseBody> g_loose_bodies;

static bool IsParticle(uint32_t entity) { return R32(entity) == SYM_ParticleEntity_vtable; }
static bool IsRope(uint32_t entity) { return R32(entity) == SYM_RopeEntity_vtable; }
static bool IsCloth(uint32_t entity) { return R32(entity) == SYM_SoftEntity_vtable; }

// the address of every point of a rope or cloth
template <class Visit>
static void ForPoints(uint32_t entity, Visit visit) {
    if (IsRope(entity)) {
        uint32_t at = R32(entity + kRopePoints);
        int32_t segments = at ? int32_t(R32(entity + kRopeSegments)) : -1;
        for (int32_t i = 0; i <= segments; i++, at += kRopePointSize) visit(at);
    } else if (IsCloth(entity)) {
        uint32_t end = R32(entity + kClothEnd);
        for (uint32_t at = R32(entity + kClothVertices); at < end; at += kClothVertexSize) {
            visit(at + kClothPosition);
            visit(at + kClothNormal);
        }
    }
}

static LooseState ReadLoose(uint32_t entity) {
    LooseState state{ReadBody(entity), {}, {}};
    ForPoints(entity, [&state](uint32_t at) { state.points.push_back(ReadFloats<3>(at)); });
    if (!IsParticle(entity)) return state;
    state.hits.newest = R32(entity + kParticleNewestHit) % kHits;
    for (uint32_t i = 0; i < kHits; i++) state.hits.ages[i] = GF(entity + kParticleHitAge + i * kHitSize);
    return state;
}

static void WriteHits(uint32_t entity, const Hits& hits) {
    W32(entity + kParticleNewestHit, hits.newest);
    for (uint32_t i = 0; i < kHits; i++) WF(entity + kParticleHitAge + i * kHitSize, hits.ages[i]);
}

template <class Visit>
static void ForLooseEntities(uint32_t world, Visit visit) {
    ForEntities(world + kWorldIndependent, [&visit](uint32_t entity) {
        if (IsParticle(entity) || IsRope(entity) || IsCloth(entity)) visit(entity);
    });
}

template <class Visit>
static void ForLooseBodies(uint32_t world, Visit visit) {
    ForLooseEntities(world, [&visit](uint32_t entity) {
        auto found = g_loose_bodies.find(entity);
        if (found != g_loose_bodies.end()) visit(entity, found->second);
    });
}

// A thrown object's size is set from its model every frame, which also turns it back to the last tick's rotation. That
// counted as the game moving it, so it crawled or hung in the air. Only its position tells now.
static bool AsShown(uint32_t entity, const LooseState& now, const LooseState& shown) {
    if (!IsParticle(entity)) return now.body == shown.body && now.points == shown.points;
    if (now.body.size() != shown.body.size()) return false;
    for (int i = 0; i < 3; i++) {
        if (std::abs(now.body[0].position[i] - shown.body[0].position[i]) >= kSamePosition) return false;
    }
    return true;
}

// the last tick's state back where it is still as shown
static void RestoreLooseBodies(uint32_t world) {
    ForLooseBodies(world, [](uint32_t entity, LooseBody& loose) {
        LooseState now = ReadLoose(entity);
        if (IsParticle(entity) && now.hits == loose.shown.hits) WriteHits(entity, loose.after.hits);
        if (!AsShown(entity, now, loose.shown)) return;
        for (size_t i = 0; i < now.body.size(); i++) WriteBodyPose(entity, i, loose.after.body[i]);
        auto point = loose.after.points.begin();
        ForPoints(entity, [&point](uint32_t at) { WriteFloats(at, *point++); });
    });
}

static void TickLooseBodies(uint32_t world, std::unordered_map<uint32_t, LooseState>& before) {
    std::unordered_map<uint32_t, LooseBody> ticked;
    ForLooseEntities(world, [&](uint32_t entity) {
        auto found = before.find(entity);
        if (found == before.end()) return;
        LooseState after = ReadLoose(entity);
        // the tick's own hits took the place of the oldest
        Hits& hits = found->second.hits;
        for (uint32_t i = after.hits.newest; i != hits.newest; i = (i + kHits - 1) % kHits) hits.ages[i] = kNoHit;
        ticked[entity] = {found->second, after, after};
    });
    g_loose_bodies = std::move(ticked);
}

static void ShowLooseBodies(uint32_t world) {
    ForLooseBodies(world, [](uint32_t entity, LooseBody& loose) {
        LooseState now = ReadLoose(entity);
        bool moved = now.body != loose.after.body || now.points != loose.after.points;  // by the game
        bool changed = loose.before.body.size() != now.body.size() || loose.before.points.size() != now.points.size();
        if (moved || changed) {
            loose.before.body = loose.after.body = now.body;
            loose.before.points = loose.after.points = now.points;
        }
        float t = AiTickPart();
        if (IsParticle(entity)) {
            Hits& hits = loose.before.hits;
            if (g_ai_tick == 0.0) {
                for (float& age : hits.ages) age += float(g_world_frame);
            }
            if (hits.ages[hits.newest] == 0.0f) t = 0.0f;  // stays where it hit for the frame scripts see it
            WriteHits(entity, hits);
        }
        for (size_t i = 0; i < now.body.size(); i++) {
            WriteBodyPose(entity, i, Blend(loose.before.body[i], loose.after.body[i], t));
        }
        size_t i = 0;
        ForPoints(entity, [&](uint32_t at) {
            Position point;
            for (int axis = 0; axis < 3; axis++) {
                point[axis] = std::lerp(loose.before.points[i][axis], loose.after.points[i][axis], t);
            }
            WriteFloats(at, point);
            i++;
        });
        loose.shown = ReadLoose(entity);
    });
}

PPC_EXTERN_FUNC(GUEST_ORIG(PhysicalWorld_TimeStep));

// (world, f1 frame time)
PPC_FUNC(GUEST(PhysicalWorld_TimeStep)) {
    uint32_t world = uint32_t(ctx.r[3]);
    double frame_time = ctx.f[1];
    RestoreTicked(ctx, world);
    ctx.f[1] = frame_time;  // the wheel rebuild's guest calls change it
    for (uint32_t player : fcip::SlotPlayers()) ListLivingBody(PlayerPhysics(player));
    RestoreLivingBodies(world);
    RestoreRagdolls(world);
    RestoreLooseBodies(world);
    g_world_frame = frame_time;
    WF(world + kWorldGranularity, kTick);
    WF(world + kWorldCarry, float(g_ai_tick - frame_time));  // the world adds the frame time and rounds to ticks
    std::unordered_map<uint32_t, Sample> before;
    ForTickedEntities(world, [&before](uint32_t entity) {
        before[entity] = Sample{ReadBody(entity), ReadWheels(entity), GF(entity + kEntityTimeOver), 0.0f};
    });
    std::unordered_map<uint32_t, LooseState> loose_before;
    if (g_ai_tick > 0.0) {
        ForLooseEntities(world, [&loose_before](uint32_t entity) { loose_before[entity] = ReadLoose(entity); });
    }
    GUEST_ORIG(PhysicalWorld_TimeStep)(ctx, base);
    ShowLivingBodies(ctx, world, g_ai_tick > 0.0);
    if (g_ai_tick > 0.0) {
        KeepMovieBodies(world, before);
        g_ticked = TickBodies(world, before, float(g_ai_tick));
    }
    HideTimeOver(world);
    ShowTicked(ctx, world, float(g_ai_carry));
    ShowRagdolls(world);
    if (g_ai_tick > 0.0) TickLooseBodies(world, loose_before);
    ShowLooseBodies(world);
}

// Boats

// Steering tips a boat once a tick, but its 20 ms steps ran one, two and two to a tick, so a turning boat rocked ten
// times a second, on the console too. In water they now take two equal steps a tick, with the drag scaled to match.
// On land they keep the 20 ms: a jetski placed on a beach never slid free with equal steps.

constexpr uint32_t kVehicleEntity = 0x04;
constexpr uint32_t kBoatInWater = 0x14;
constexpr uint32_t kBoatDrag = 0xC0;
constexpr uint32_t kBoatSideDrag = 0xC4;
constexpr float kBoatStep = kTick / 2.0f;
constexpr double kBoatConsoleStep = 0.02;

PPC_EXTERN_FUNC(GUEST_ORIG(Boat_WaterStep));

// (vehicle, f1 step) before each of its physics steps
PPC_FUNC(GUEST(Boat_WaterStep)) {
    uint32_t vehicle = uint32_t(ctx.r[3]);
    float drag = GF(vehicle + kBoatDrag);
    float side_drag = GF(vehicle + kBoatSideDrag);
    double steps = ctx.f[1] / kBoatConsoleStep;
    uint32_t physics = R32(R32(vehicle + kVehicleEntity) + kEntityPhysics);
    bool in_water = R8(vehicle + kBoatInWater) != 0;
    if (physics) WF(physics + kEntityMaxStep, in_water ? kBoatStep : float(kBoatConsoleStep));
    WF(vehicle + kBoatDrag, float(1.0 - std::pow(1.0 - drag, steps)));
    WF(vehicle + kBoatSideDrag, float(1.0 - std::pow(1.0 - side_drag, steps)));
    GUEST_ORIG(Boat_WaterStep)(ctx, base);
    WF(vehicle + kBoatDrag, drag);
    WF(vehicle + kBoatSideDrag, side_drag);
}

// Birds and fish

// Birds and fish turn, stray, slow down and roll for new places once a frame, so all of it changed with the frame rate.
// They now fly and swim on the 30 fps ticks, shown blended between the last two.

// CFlock: its birds or fish, up to the next field
constexpr uint32_t kFlockBoids = 0x10;
constexpr uint32_t kFlockBoidsEnd = 0x14;
constexpr uint32_t kBoidMotion = 0xC;  // position, heading, push, speed and bank
constexpr float kBoidLeap = 5.0f;      // metres, more than one moves in a tick: it was put elsewhere

using Motion = std::array<float, 11>;

struct Boid {
    Motion before;
    Motion after;  // the last tick
    Motion shown;
};

static std::unordered_map<uint32_t, Boid> g_boids;

template <class Visit>
static void ForBoids(uint32_t flock, Visit visit) {
    for (uint32_t at = R32(flock + kFlockBoids); at != R32(flock + kFlockBoidsEnd); at += 4) visit(R32(at));
}

static Motion BlendMotion(const Boid& boid) {
    bool leapt = false;
    for (int i = 0; i < 3; i++) leapt |= std::fabs(boid.after[i] - boid.before[i]) > kBoidLeap;
    if (leapt) return boid.after;
    Motion shown;
    for (size_t i = 0; i < shown.size(); i++) shown[i] = std::lerp(boid.before[i], boid.after[i], AiTickPart());
    return shown;
}

// before a bird or fish moves, true between ticks
bool BoidWaits(PPCContext&, uint8_t*) { return g_ai_tick == 0.0; }

// f1 = the time a flock moves by
void FlockTime(PPCContext& ctx, uint8_t*) { ctx.f[1] = g_ai_tick; }

PPC_EXTERN_FUNC(GUEST_ORIG(Flock_Update));

// (flock)
PPC_FUNC(GUEST(Flock_Update)) {
    uint32_t flock = uint32_t(ctx.r[3]);
    ForBoids(flock, [](uint32_t address) {
        Boid& boid = g_boids[address];
        Motion now = ReadFloats<11>(address + kBoidMotion);
        bool moved = now != boid.shown;  // by the game
        if (!moved) {
            now = boid.after;
            WriteFloats(address + kBoidMotion, now);
        }
        if (moved || g_ai_tick > 0.0) boid.before = now;
    });
    GUEST_ORIG(Flock_Update)(ctx, base);
    ForBoids(flock, [](uint32_t address) {
        Boid& boid = g_boids[address];
        boid.after = ReadFloats<11>(address + kBoidMotion);
        boid.shown = BlendMotion(boid);
        WriteFloats(address + kBoidMotion, boid.shown);
    });
}

// Engine revs

// A vehicle's revs step in whole numbers each update and compare its speed with the last update's, which only changes
// on the ticks. At high frame rates the steps rounded to nothing and the gears hung. They now run on the 30 fps ticks.

PPC_EXTERN_FUNC(GUEST_ORIG(Vehicle_EngineRevs));

// (vehicle)
PPC_FUNC(GUEST(Vehicle_EngineRevs)) {
    if (g_ai_tick > 0.0) OnAiTick([&] { GUEST_ORIG(Vehicle_EngineRevs)(ctx, base); });
}

// Muzzle flash light

// A shot's light is drawn for a single frame, 33 ms on the console, so at high frame rates gunfire hardly lit its
// surroundings. It now stays for exactly a console frame, its last frame dimmed to the part that is left.

constexpr uint32_t kPlayerMuzzleLit = 0x484;    // CPlayer: set by a shot, cleared by its next update
constexpr uint32_t kPlayerMuzzleLight = 0x488;  // CPlayer: the light
constexpr uint32_t kEngineLights = 0x370;       // C3DEngine: the lights of the frame to draw next
constexpr uint32_t kLightStrength = 0x58;
constexpr uint32_t kLightPosition = 0x88;
constexpr uint32_t kLightAngles = 0xA0;

struct MuzzleLight {
    double until;  // game seconds
    float strength;
};

static std::unordered_map<uint32_t, MuzzleLight> g_muzzle_lights;  // by CPlayer

// once a frame, without a new shot
static void KeepMuzzleLight(PPCContext& ctx, uint32_t player) {
    auto lit = g_muzzle_lights.find(player);
    if (lit == g_muzzle_lights.end()) return;
    uint32_t light = R32(player + kPlayerMuzzleLight);
    double left = lit->second.until - g_game_seconds;
    if (!light || left <= 0.0) {
        g_muzzle_lights.erase(lit);
        return;
    }
    WF(light + kLightStrength, lit->second.strength * float(std::min(left / g_frame_seconds, 1.0)));
    uint32_t lights = R32(R32(SYM_C3DEngine_pointer) + kEngineLights);
    CallGuest(ctx, SYM_Lights_Add, {lights, light, light + kLightPosition, light + kLightAngles});
}

PPC_EXTERN_FUNC(GUEST_ORIG(AnyPlayer_Update));

// (player) fires its shots too
PPC_FUNC(GUEST(AnyPlayer_Update)) {
    uint32_t player = uint32_t(ctx.r[3]);
    GUEST_ORIG(AnyPlayer_Update)(ctx, base);
    uint32_t light = R32(player + kPlayerMuzzleLight);
    if (!light || !R8(player + kPlayerMuzzleLit)) return KeepMuzzleLight(ctx, player);
    g_muzzle_lights[player] = {g_game_seconds + fcip::kConsoleFrame, GF(light + kLightStrength)};
}

// Rumble

// The console ends a rumble on the first frame past its time, so the 10 or 20 ms of most shots lasted a whole frame
// there and less at high frame rates. A rumble now lasts the console's frames exactly, its last frame weakened to the
// part that is left.

constexpr uint32_t kPadMotors = 0x644;  // the pad's two motors
constexpr uint32_t kMotorSize = 0x1C;
constexpr uint32_t kMotorLeft = 0x10;  // seconds
constexpr uint32_t kMotorStrength = 0x18;

struct RumbleAsk {
    uint64_t frame = 0;
    double seconds = 0.0;
};

static std::unordered_map<uint32_t, RumbleAsk> g_rumble_asks;  // the last by motor

// Counts down as the console did, on whole milliseconds in singles, whose rounding decides whether 0.1 s takes 3 frames
// or 4. A time of 0 takes 2.
static int RumbleFrames(double seconds) {
    if (seconds <= 0.0) return 2;
    auto clock = [](int frame) { return ConsoleClock(g_game_seconds + frame * fcip::kConsoleFrame); };
    int frames = 0;
    for (float left = float(seconds); left > 0.0f; frames++) left = float(left - (clock(frames + 1) - clock(frames)));
    return frames;
}

PPC_EXTERN_FUNC(GUEST_ORIG(Pad_Rumble));
PPC_EXTERN_FUNC(GUEST_ORIG(Pad_Update));

// (pad, motor, f1 strength, f2 seconds)
PPC_FUNC(GUEST(Pad_Rumble)) {
    RumbleAsk& last = g_rumble_asks[uint32_t(ctx.r[3]) + uint32_t(ctx.r[4]) * kMotorSize];
    bool every_frame = last.frame + 1 == g_frames && last.seconds == ctx.f[2];
    last = {g_frames, ctx.f[2]};
    ctx.f[2] = RumbleFrames(ctx.f[2]) * fcip::kConsoleFrame;
    // asked every frame, the last ask comes later here than in a 30 fps frame
    if (every_frame) ctx.f[2] -= fcip::kConsoleFrame - g_frame_seconds;
    GUEST_ORIG(Pad_Rumble)(ctx, base);
}

// (pad, f1 frame time)
PPC_FUNC(GUEST(Pad_Update)) {
    double frame = ctx.f[1];
    for (uint32_t motor = 0; motor < 2; motor++) {
        uint32_t at = uint32_t(ctx.r[3]) + kPadMotors + motor * kMotorSize;
        double left = GF(at + kMotorLeft) - frame;
        if (left > 0.0 && left < frame) WF(at + kMotorStrength, float(GF(at + kMotorStrength) * left / frame));
    }
    GUEST_ORIG(Pad_Update)(ctx, base);
}

// Camera shake

// A shake is a sine with new random noise each update, so at high frame rates the view buzzed, and each shot's new
// shake put it back in the middle first. Shakes now run at 30 fps and are blended between those frames.

constexpr uint32_t kShakeTurn = 0x18;  // the three angles shown
constexpr uint32_t kShakeMove = 0x3C;  // the offset shown
constexpr uint32_t kShakeStrength = 0x48;
constexpr uint32_t kShakeLength = 0x54;  // seconds
constexpr uint32_t kShakeTime = 0x58;    // 0 when new
constexpr uint32_t kShakeFades = 0x5C;

struct Shake {
    int frames = 0;  // at 30 fps
    float strength = 0.0f;
    bool fades = false;
    std::array<float, 6> from{};  // the angles, then the offset
    std::array<float, 6> to{};
    std::array<float, 6> shown{};
};

static std::unordered_map<uint32_t, Shake> g_shakes;

static uint32_t ShakeValue(uint32_t shake, uint32_t i) {
    return shake + (i < 3 ? kShakeTurn + i * 4 : kShakeMove + (i - 3) * 4);
}

PPC_EXTERN_FUNC(GUEST_ORIG(Shake_Update));

// (shake, f1 frame time)
PPC_FUNC(GUEST(Shake_Update)) {
    uint32_t at = uint32_t(ctx.r[3]);
    Shake& shake = g_shakes[at];
    float length = GF(at + kShakeLength);
    float time = GF(at + kShakeTime) + float(ctx.f[1]);
    if (time >= length) {
        shake = {};
        return GUEST_ORIG(Shake_Update)(ctx, base);
    }

    if (GF(at + kShakeTime) == 0.0f) {
        shake.frames = 0;
        shake.to = shake.shown;
        // applied here instead of by the game
        shake.strength = GF(at + kShakeStrength);
        shake.fades = R8(at + kShakeFades) != 0;
        WF(at + kShakeStrength, 1.0f);
        W8(at + kShakeFades, 0);
    }

    while (shake.frames * fcip::kConsoleFrame <= time) {
        WF(at + kShakeTime, float(shake.frames * fcip::kConsoleFrame));
        ctx.r[3] = at;
        ctx.f[1] = fcip::kConsoleFrame;
        GUEST_ORIG(Shake_Update)(ctx, base);

        shake.frames++;
        float fade = shake.fades ? float(1.0 - shake.frames * fcip::kConsoleFrame / length) : 1.0f;
        shake.from = shake.to;
        for (uint32_t i = 0; i < 6; i++) shake.to[i] = GF(ShakeValue(at, i)) * shake.strength * fade;
    }
    WF(at + kShakeLength, length);  // cleared by the last frame
    WF(at + kShakeTime, time);

    float part = float(time / fcip::kConsoleFrame - (shake.frames - 1));
    for (uint32_t i = 0; i < 6; i++) {
        shake.shown[i] = std::lerp(shake.from[i], shake.to[i], part);
        WF(ShakeValue(at, i), shake.shown[i]);
    }
}

// AI ticks

// The AI system fully updates a quarter of its AI objects each call, and the AI characters' updates and scripts count
// their calls, all tuned to the console's 30 fps frames. At high frame rates the AI saw too little change between its
// updates, got stuck walking in place and restarted animations. The AI system, and every AI character's CPlayer
// update, script update and living entity step, now run on 30 fps ticks, each seeing the time since the last. AI
// characters are the players whose update (vtable +0x20) is the AI one; the local player still updates every frame.

constexpr uint32_t kEntityContainer = 0x254;
constexpr uint32_t kEntityAiObject = 0x2F8;
constexpr uint32_t kPlayerUpdate = 0x20;  // CPlayer: its vtable's update

static bool AiCharacterEntity(uint32_t entity) {
    uint32_t container = R32(entity + kEntityContainer);
    return container && R32(R32(container) + kPlayerUpdate) == SYM_AIPlayer_Update;
}

// A damaging cable's OnUpdate spawns its sparks every call and a branch trap's looks for whom its swing hits, so they
// run on the ticks too.
constexpr uint32_t kEntityClass = 0xB0;
// ids in the game's ClassRegistry.lua
constexpr uint16_t kSwinging = 6;
constexpr uint16_t kDamagingAnimation = 215;

static bool TickedScript(uint32_t entity) {
    uint16_t id = R16(entity + kEntityClass);
    return id == kSwinging || id == kDamagingAnimation || AiCharacterEntity(entity);
}

// r7 = whether entity scripts update, r31 the entity: a ticked OnUpdate waits for a tick
void AiScriptUpdate(PPCContext& ctx, uint8_t*) {
    if (g_ai_tick == 0.0 && TickedScript(uint32_t(ctx.r[31]))) ctx.r[7] = 0;
}

// Scripts also read the frame time as _frametime and System:GetFrameTime. An AI character's now see the time since the
// last tick in both, or its body heat faded too slowly once dead and it waited too long to flank. _time is the tick's.

static void SetScriptGlobal(PPCContext& ctx, uint32_t name, double seconds) {
    uint32_t lua = R32(R32(SYM_ScriptSystem_pointer));
    ctx.f[1] = float(seconds);
    CallGuest(ctx, SYM_Lua_PushNumber, {lua});
    CallGuest(ctx, SYM_Lua_SetGlobal, {lua, name});
}

static void SetScriptFrameTime(PPCContext& ctx, double seconds) {
    SetScriptGlobal(ctx, SYM_ScriptFrameTime_name, seconds);
}

static void OnScriptTick(PPCContext& ctx, uint8_t* base, PPCFunc* script_call) {
    SetScriptFrameTime(ctx, g_ai_tick);
    SetScriptGlobal(ctx, SYM_ScriptTime_name, g_tick_time);
    ctx.f[1] = g_ai_tick;
    OnAiTick([&] { script_call(ctx, base); });
    SetScriptFrameTime(ctx, fcip::FrameTime());
    SetScriptGlobal(ctx, SYM_ScriptTime_name, GuestDouble(SYM_Timer + kTimerGame));
}

PPC_EXTERN_FUNC(GUEST_ORIG(Entity_ScriptUpdate));
PPC_EXTERN_FUNC(GUEST_ORIG(Entity_ScriptUpdateWith));
PPC_EXTERN_FUNC(GUEST_ORIG(Entity_CallScript));

// Scripts puff smoke, flames, dust and spray once their client OnUpdate's frame times add up to a period, and start
// again from 0, so the rates followed the frame rate, up to twice the console's. They now see the ticks' time. A boat's
// divides the speed it lost over 30 ms by _frametime for its front spray, which came out several times too big, so it
// now sees a console frame there.

// ids in the game's Projectiles table and ClassRegistry.lua
constexpr uint16_t kDamageArea = 168;  // ProximityDamage, fire or gas
constexpr uint16_t kEmitters[] = {
    53, 54, 55, 56, 57,              // MolotovProj, HandGrenade, Rocket, MortarShell, M203Grenade
    87, 88, 90, 91, 92, 93, 94, 96,  // JetSki, Unimog, Boat, Humvee, Buggy, Zodiac, Sampan, PickupTruck
    147, kDamageArea, 174, 218,      // RetrievalStation, PickupEvolutions, Gunship
};
constexpr uint16_t kBoats[] = {87, 90, 93, 94};

static bool OfClass(uint32_t entity, std::span<const uint16_t> classes) {
    return std::ranges::find(classes, R16(entity + kEntityClass)) != classes.end();
}

// A truck counts the updates each wheel has been off the ground, and one side's reaching 12, 0.4 s on the console,
// plays its two wheels sound, so at high frame rates small bumps did. The count, which skips a still truck, now runs
// on the ticks.

constexpr uint16_t kWheelCounters[] = {88, 91, 92, 96};  // Unimog, Humvee, Buggy, PickupTruck

static bool g_wheel_count_waits = false;

// f31 = the frame time of the entity's client OnUpdate, which puffs, sprays and counts, once its server one ran
void ClientScriptUpdate(PPCContext& ctx, uint8_t*) {
    uint32_t entity = uint32_t(ctx.r[kEditor ? 31 : 29]);
    if (OfClass(entity, kEmitters)) ctx.f[31] = ConsoleTick();
    if (OfClass(entity, kBoats)) SetScriptFrameTime(ctx, std::max(fcip::FrameTime(), fcip::kConsoleFrame));
    g_wheel_count_waits = g_ai_tick == 0.0 && OfClass(entity, kWheelCounters);
}

// f1 = a vehicle's speed for its script, whose client OnUpdate asks for the count first
void ScriptVehicleSpeed(PPCContext& ctx, uint8_t*) {
    if (g_wheel_count_waits) ctx.f[1] = 0.0;
    g_wheel_count_waits = false;
}

static void UpdateScript(PPCContext& ctx, uint8_t* base, PPCFunc* script_call) {
    uint32_t entity = uint32_t(ctx.r[3]);
    if (TickedScript(entity)) return OnScriptTick(ctx, base, script_call);
    bool boat = OfClass(entity, kBoats);
    script_call(ctx, base);
    g_wheel_count_waits = false;
    if (boat) SetScriptFrameTime(ctx, fcip::FrameTime());
}

// (entity, OnUpdate, f1 frame time)
PPC_FUNC(GUEST(Entity_ScriptUpdate)) { UpdateScript(ctx, base, GUEST_ORIG(Entity_ScriptUpdate)); }

// (entity, OnUpdate, f1 frame time, script object)
PPC_FUNC(GUEST(Entity_ScriptUpdateWith)) { UpdateScript(ctx, base, GUEST_ORIG(Entity_ScriptUpdateWith)); }

// Script timers

// An entity's script timer runs on the first frame past its time, and most set it again when it runs. Drowning takes
// _frametime's share of the health every 50 ms, which the console's frames made every second one, so at high frame
// rates the player took far longer to drown. Timers now run on the 30 fps ticks.

constexpr uint32_t kScriptOnTimer = 4;
constexpr uint32_t kEntityTimerLength = 0x3FC;  // CEntity: its timer's length and start, whole milliseconds
constexpr uint32_t kEntityTimerStart = 0x400;

// r31 = an entity whose timer just ran out by the frame's time; true leaves it for a later frame
bool ScriptTimerWaits(PPCContext& ctx, uint8_t*) {
    uint32_t entity = uint32_t(ctx.r[31]);
    float start = float(int32_t(R32(entity + kEntityTimerStart)));
    float length = float(int32_t(R32(entity + kEntityTimerLength)));
    return g_ai_tick == 0.0 || float(double(float(g_tick_time)) * 1000.0 - start) < length;
}

// (entity, event, script object)
PPC_FUNC(GUEST(Entity_CallScript)) {
    if (ctx.r[4] != kScriptOnTimer) return GUEST_ORIG(Entity_CallScript)(ctx, base);
    OnScriptTick(ctx, base, GUEST_ORIG(Entity_CallScript));
}

// Fire and gas

// Fire or gas restarts the camera's shake and checks for its next burn every contact, so at high frame rates the shake
// barely moved and the burns came early. Its contacts now run on the 30 fps ticks. They see the tick's _time in the
// console clock's whole milliseconds, which decide whether a burn takes 32 frames or 33.

constexpr uint32_t kScriptOnContact = 3;

PPC_EXTERN_FUNC(GUEST_ORIG(Entity_CallScriptWith));

// (entity, event, script object)
PPC_FUNC(GUEST(Entity_CallScriptWith)) {
    if (ctx.r[4] != kScriptOnContact || R16(uint32_t(ctx.r[3]) + kEntityClass) != kDamageArea) {
        return GUEST_ORIG(Entity_CallScriptWith)(ctx, base);
    }
    if (g_ai_tick == 0.0) return;
    SetScriptGlobal(ctx, SYM_ScriptTime_name, g_tick_time);
    GUEST_ORIG(Entity_CallScriptWith)(ctx, base);
    SetScriptGlobal(ctx, SYM_ScriptTime_name, GuestDouble(SYM_Timer + kTimerGame));
}

// Rain on the gun

// Every update in the rain splashes one drop on the player's gun or arms, so at high frame rates they were covered in
// splashes. The drops now fall on the 30 fps ticks.

PPC_EXTERN_FUNC(GUEST_ORIG(Player_RainSplash));

PPC_FUNC(GUEST(Player_RainSplash)) {
    if (g_ai_tick > 0.0) GUEST_ORIG(Player_RainSplash)(ctx, base);
}

// Aim twist

// Another player's body turns to its aim by a quarter of what is left each update, so in system link games it snapped
// at high frame rates. The share now follows the frame time.

// 4 for a console frame
static double TwistDivisor() { return 1.0 / FrameShare(0.25); }

// the divisor 4 just loaded, for the yaw and the pitch
void AimTwistF10(PPCContext& ctx, uint8_t*) { ctx.f[10] = TwistDivisor(); }
void AimTwistF2(PPCContext& ctx, uint8_t*) { ctx.f[2] = TwistDivisor(); }

// Mounted guns

// An AI turns its mounted gun on the AI's ticks and the gun's script places the gunner behind it, so both turned in
// 30 fps steps. They now show blended between the last two aims, and the AI gets the true aim back on its ticks.
// A character's drawn angles are also set on the ticks; gunners and riders now set them every frame. The engine drops
// a gunner's hand targets once drawn, so his hands let go of the gun between ticks; they are now placed every frame.

// CEntity: whether it is bound to another, and its angles in degrees, in the world and as bound
constexpr uint32_t kEntityBound = 0x2D;
constexpr uint8_t kBoundFlag = 0x80;
constexpr uint32_t kEntityAttached = 0x2E;
constexpr uint8_t kAttachedFlag = 0x04;
constexpr uint32_t kEntityId = 0xB8;
constexpr uint32_t kEntityAngles = 0x374;
constexpr uint32_t kEntityBoundAngles = 0x3A4;
constexpr uint32_t kPlayerGun = 0x2B8;     // CPlayer: the entity id its aim turns, 0 for its own
constexpr uint32_t kPlayerHeldGun = 0x2BC;  // CPlayer: the entity id its hands hold, 0 for none
constexpr float kSameAngle = 0.1f;      // degrees, past what the physics' quaternions round

struct Angles {
    float value[3];
};

struct Gun {
    uint32_t gunner;  // entity id
    Angles from;
    Angles to;  // what the AI last set
    Angles shown;
    uint64_t seen;  // the frame its gunner last updated
};

static std::unordered_map<uint32_t, Gun> g_guns;  // by entity id

static bool Bound(uint32_t entity) {
    return (R8(entity + kEntityBound) & kBoundFlag) || (R8(entity + kEntityAttached) & kAttachedFlag);
}

static float Turn(float from, float to) { return std::remainder(to - from, 360.0f); }

static Angles ReadAngles(uint32_t entity) {
    uint32_t at = entity + (Bound(entity) ? kEntityBoundAngles : kEntityAngles);
    return {GF(at), GF(at + 4), GF(at + 8)};
}

static void SetAngles(PPCContext& ctx, uint32_t entity, const Angles& angles) {
    static const uint32_t vector = mem::AllocSystem(sizeof(Angles));
    for (int i = 0; i < 3; i++) WF(vector + i * 4, angles.value[i]);
    CallGuest(ctx, SYM_Entity_SetAngles, {entity, vector, 1, 1, 0});
}

static uint32_t FindEntity(PPCContext& ctx, uint32_t id) {
    return uint32_t(CallGuest(ctx, SYM_EntitySystem_GetEntity, {R32(SYM_EntitySystem_pointer), id}));
}

static Angles BlendAngles(const Angles& from, const Angles& to, float t) {
    Angles angles;
    for (int i = 0; i < 3; i++) angles.value[i] = from.value[i] + Turn(from.value[i], to.value[i]) * t;
    return angles;
}

// the gunner turns with it, as its script places it only after the characters' updates
static void ShowGun(PPCContext& ctx, uint32_t entity, Gun& gun, float t) {
    float yaw = gun.shown.value[2];
    SetAngles(ctx, entity, BlendAngles(gun.from, gun.to, t));
    gun.shown = ReadAngles(entity);
    uint32_t gunner = FindEntity(ctx, gun.gunner);
    if (!gunner) return;
    Angles angles = ReadAngles(gunner);
    angles.value[2] += Turn(yaw, gun.shown.value[2]);
    SetAngles(ctx, gunner, angles);
}

// whether the gun is still as shown; the game may turn it itself, as when its gunner leaves
static bool AsShown(uint32_t entity, const Gun& gun) {
    Angles now = ReadAngles(entity);
    for (int i = 0; i < 3; i++) {
        if (std::abs(Turn(now.value[i], gun.shown.value[i])) > kSameAngle) return false;
    }
    return true;
}

template <class Visit>
static void ForGuns(PPCContext& ctx, Visit visit) {
    for (auto at = g_guns.begin(); at != g_guns.end();) {
        Gun& gun = at->second;
        uint32_t entity = FindEntity(ctx, at->first);
        bool manned = entity && g_frames - gun.seen <= 1 && AsShown(entity, gun);
        if (manned) visit(entity, gun);
        at = manned ? std::next(at) : g_guns.erase(at);
    }
}

// Gunships

// A gunship's pilot turns it on the AI's ticks, after the physics. That counted as the game moving it, so it flew in
// 30 fps steps. Its turn is now part of the tick and shows blended, and the pilot steers from where it truly is.

// the pilot: its entity and the angles it last set, in degrees
constexpr uint32_t kPilotEntity = 0x90;
constexpr uint32_t kPilotAngles = 0xEC;
constexpr uint32_t kEntityWorldPosition = 0x368;  // CEntity

PPC_EXTERN_FUNC(GUEST_ORIG(Gunship_Fly));

// (pilot, its goal)
PPC_FUNC(GUEST(Gunship_Fly)) {
    uint32_t pilot = uint32_t(ctx.r[3]);
    uint32_t entity = R32(pilot + kPilotEntity);
    uint32_t physics = R32(entity + kEntityPhysics);
    auto found = g_ticked.find(physics);
    if (found == g_ticked.end()) return GUEST_ORIG(Gunship_Fly)(ctx, base);
    TickedBody& body = found->second;
    Pose& truth = body.after.body[0];
    bool blended = !body.blended.empty() && body.blended[0];
    if (blended && body.turned) {
        for (int i = 0; i < 3; i++) WF(entity + kEntityWorldPosition + i * 4, truth.position[i]);
        WriteFloats(entity + kEntityAngles, ReadFloats<3>(pilot + kPilotAngles));
    }
    GUEST_ORIG(Gunship_Fly)(ctx, base);
    Pose set = ReadPose(physics + kEntityPosition, physics + kEntityRotation);
    const Pose& shown = blended ? body.shown[0] : truth;
    if (std::memcmp(set.rotation, shown.rotation, sizeof(set.rotation)) != 0) {
        std::memcpy(truth.rotation, set.rotation, sizeof(set.rotation));
    }
    body.turned = true;
    if (!blended) return;
    body.shown[0] = ShownPose(physics, body, float(g_ai_carry));
    WriteBodyPose(physics, 0, body.shown[0]);
}

// Paraglider

// The paraglider steers by impulses toward the turn it wants, sized by the turn it has. At high frame rates more,
// smaller ones took it there slower. They now come on the 30 fps ticks its body steps on, from where it truly is.

// a rotation as the angles in degrees its entity gets
static std::array<float, 3> RotationAngles(const float (&rotation)[4]) {
    constexpr float kDegrees = 57.29578f;
    auto [x, y, z, w] = rotation;
    return {std::atan2(2.0f * (y * z + w * x), 1.0f - 2.0f * (x * x + y * y)) * kDegrees,
            std::asin(std::clamp(2.0f * (w * y - x * z), -1.0f, 1.0f)) * kDegrees,
            std::atan2(2.0f * (x * y + w * z), 1.0f - 2.0f * (y * y + z * z)) * kDegrees};
}

PPC_EXTERN_FUNC(GUEST_ORIG(Paraglider_Drive));

// (vehicle, controls)
PPC_FUNC(GUEST(Paraglider_Drive)) {
    if (g_ai_tick == 0.0) return;
    uint32_t entity = R32(uint32_t(ctx.r[3]) + kVehicleEntity);
    std::array<float, 3> shown = ReadFloats<3>(entity + kEntityAngles);
    auto found = g_ticked.find(R32(entity + kEntityPhysics));
    if (found != g_ticked.end() && !found->second.blended.empty() && found->second.blended[0]) {
        WriteFloats(entity + kEntityAngles, RotationAngles(found->second.after.body[0].rotation));
    }
    OnAiTick([&] { GUEST_ORIG(Paraglider_Drive)(ctx, base); });
    WriteFloats(entity + kEntityAngles, shown);
}

// Turning characters

// The angles a character is drawn at are only set on the ticks, so it turned in 30 fps steps. They now show blended
// between the last two.

constexpr uint32_t kPlayerDrawAngles = 0x450;  // CPlayer: in degrees

struct DrawnTurn {
    Angles from;
    Angles to;
    uint64_t seen = 0;  // the frame it last showed
};

static std::unordered_map<uint32_t, DrawnTurn> g_turns;  // by CPlayer

static void SetDrawnAngles(uint32_t player, const Angles& angles) {
    for (int i = 0; i < 3; i++) WF(player + kPlayerDrawAngles + i * 4, angles.value[i]);
}

// the true angles back before a tick, which doesn't always set them
static void RestoreTurn(uint32_t player) {
    auto turn = g_turns.find(player);
    if (turn != g_turns.end()) SetDrawnAngles(player, turn->second.to);
}

static void ShowTurn(uint32_t player, bool ticked) {
    uint32_t at = player + kPlayerDrawAngles;
    Angles now{GF(at), GF(at + 4), GF(at + 8)};
    DrawnTurn& turn = g_turns[player];
    if (g_frames - turn.seen > 1) {
        turn.from = now;
        turn.to = now;
    } else if (ticked) {
        turn.from = turn.to;
        turn.to = now;
    }
    turn.seen = g_frames;
    SetDrawnAngles(player, BlendAngles(turn.from, turn.to, AiTickPart()));
}

// Aim and head turns

// An AI's body twists to its aim and its head looks around on the ticks, so both moved in 30 fps steps. They now show
// blended between the last two.

constexpr uint32_t kTwistAxes = 3;

struct Twist {
    float from;
    float to;             // in degrees
    uint64_t set_at = 0;  // the tick's frame it was last set on
};

struct Look {
    float rotation[4];
    float weight;
};

struct HeadLook {
    Look from;
    Look to;
    uint64_t set_at = 0;
};

struct BodyTurns {
    Twist twists[kTwistAxes];
    HeadLook head;
};

static std::unordered_map<uint32_t, BodyTurns> g_body_turns;  // by entity

PPC_EXTERN_FUNC(GUEST_ORIG(Character_SetTwist));
PPC_EXTERN_FUNC(GUEST_ORIG(Character_SetLook));

static float ShownTwist(const Twist& twist) { return twist.from + Turn(twist.from, twist.to) * AiTickPart(); }

// the blended look in guest memory
static uint32_t ShownLook(const HeadLook& head, float& weight) {
    static const uint32_t rotation = mem::AllocSystem(sizeof(Look::rotation));
    float t = AiTickPart();
    float blended[4];
    BlendRotation(head.from.rotation, head.to.rotation, t, blended);
    for (int i = 0; i < 4; i++) WF(rotation + i * 4, blended[i]);
    weight = head.from.weight + (head.to.weight - head.from.weight) * t;
    return rotation;
}

// (entity, slot, axis, f1 degrees)
PPC_FUNC(GUEST(Character_SetTwist)) {
    uint32_t entity = uint32_t(ctx.r[3]);
    uint32_t axis = uint32_t(ctx.r[5]);
    if (g_ai_tick > 0.0 && axis < kTwistAxes && AiCharacterEntity(entity)) {
        Twist& twist = g_body_turns[entity].twists[axis];
        float degrees = float(ctx.f[1]);
        bool follows = twist.set_at != 0 && twist.set_at == g_tick_frame_before;
        twist = {follows ? twist.to : degrees, degrees, g_tick_frame};
        ctx.f[1] = ShownTwist(twist);
    }
    GUEST_ORIG(Character_SetTwist)(ctx, base);
}

// (entity, slot, rotation or 0 for none, f1 weight)
PPC_FUNC(GUEST(Character_SetLook)) {
    uint32_t entity = uint32_t(ctx.r[3]);
    uint32_t rotation = uint32_t(ctx.r[5]);
    if (g_ai_tick > 0.0 && rotation && AiCharacterEntity(entity)) {
        HeadLook& head = g_body_turns[entity].head;
        Look look{{GF(rotation), GF(rotation + 4), GF(rotation + 8), GF(rotation + 12)}, float(ctx.f[1])};
        bool follows = head.set_at != 0 && head.set_at == g_tick_frame_before;
        head = {follows ? head.to : look, look, g_tick_frame};
        float weight;
        ctx.r[5] = ShownLook(head, weight);
        ctx.f[1] = weight;
    }
    GUEST_ORIG(Character_SetLook)(ctx, base);
}

// between ticks
static void ShowBodyTurns(PPCContext& ctx, uint32_t entity) {
    auto turns = g_body_turns.find(entity);
    if (turns == g_body_turns.end()) return;
    for (uint32_t axis = 0; axis < kTwistAxes; axis++) {
        const Twist& twist = turns->second.twists[axis];
        if (twist.set_at != g_tick_frame) continue;
        ctx.f[1] = ShownTwist(twist);
        CallGuest(ctx, SYM_Character_SetTwist, {entity, 0, axis});
    }
    if (turns->second.head.set_at != g_tick_frame) return;
    float weight;
    uint32_t rotation = ShownLook(turns->second.head, weight);
    ctx.f[1] = weight;
    CallGuest(ctx, SYM_Character_SetLook, {entity, 0, rotation});
}

// Pose fades

// A scripted scene's animation fades in and out over an AI's other ones. The fade moved on the ticks, so the pose
// blended in 30 fps steps, and so did the view through its eyes, as behind the intro's white fade in. It now moves
// every frame.

constexpr uint32_t kPlayerPoseFade = 0x608;   // CPlayer, AI ones: the fade
constexpr uint32_t kPlayerPoseFades = 0x615;  // set when it has one
constexpr uint32_t kPlayerAlive = 0x70;       // its vtable's living check

static double g_pose_fade_speed = 1.0;  // the game's time scale

PPC_EXTERN_FUNC(GUEST_ORIG(AIPlayer_FadePose));

// (fade, entity, f1 time): a tick only moves it by its frame's share
PPC_FUNC(GUEST(AIPlayer_FadePose)) {
    if (g_ai_tick > 0.0) {
        g_pose_fade_speed = ctx.f[1] / g_ai_tick;
        ctx.f[1] = float(g_frame_seconds * g_pose_fade_speed);
    }
    GUEST_ORIG(AIPlayer_FadePose)(ctx, base);
}

// between ticks
static void FadePose(PPCContext& ctx, uint32_t player) {
    if (!R8(player + kPlayerPoseFades)) return;
    if (!(CallGuest(ctx, R32(R32(player) + kPlayerAlive), {player}) & 0xFF)) return;
    ctx.f[1] = float(g_frame_seconds * g_pose_fade_speed);
    CallGuest(ctx, SYM_AIPlayer_FadePose, {R32(player + kPlayerPoseFade), R32(player + kPlayerEntity)});
}

PPC_EXTERN_FUNC(GUEST_ORIG(AISystem_Update));

PPC_FUNC(GUEST(AISystem_Update)) {
    if (g_ai_tick == 0.0) {
        ForGuns(ctx, [&](uint32_t entity, Gun& gun) { ShowGun(ctx, entity, gun, AiTickPart()); });
        return;
    }
    std::erase_if(g_turns, [](const auto& entry) { return g_frames - entry.second.seen > 1; });
    std::erase_if(g_body_turns, [](const auto& entry) {
        uint64_t set_at = entry.second.head.set_at;
        for (const Twist& twist : entry.second.twists) set_at = std::max(set_at, twist.set_at);
        return set_at < g_tick_frame_before;
    });
    ForGuns(ctx, [&](uint32_t entity, Gun& gun) { ShowGun(ctx, entity, gun, 1.0f); });
    OnAiTick([&] { GUEST_ORIG(AISystem_Update)(ctx, base); });
    for (auto& [id, gun] : g_guns) {
        uint32_t entity = FindEntity(ctx, id);
        if (!entity) continue;
        gun.from = gun.to;
        gun.to = ReadAngles(entity);
        ShowGun(ctx, entity, gun, AiTickPart());
    }
}

PPC_EXTERN_FUNC(GUEST_ORIG(AIPlayer_Update));

// gunners and riders, whose drawn angles are set every frame
static bool Posed(uint32_t player) {
    uint32_t entity = R32(player + kPlayerEntity);
    return entity && (R32(player + kPlayerGun) || R32(player + kPlayerHeldGun) || Bound(entity));
}

static void PoseGunner(PPCContext& ctx, uint32_t player) {
    CallGuest(ctx, SYM_Player_SetDrawAngles, {player});
    if (R32(player + kPlayerHeldGun)) CallGuest(ctx, SYM_Player_PlaceHands, {player});
}

// an AI tick's update, with its gun at the true aim for its shots
static void TickAiPlayer(PPCContext& ctx, uint8_t* base, uint32_t player, uint32_t gun_id) {
    auto known = g_guns.find(gun_id);
    uint32_t gun = gun_id ? FindEntity(ctx, gun_id) : 0;
    if (gun && known != g_guns.end()) ShowGun(ctx, gun, known->second, 1.0f);
    OnAiTick([&] { GUEST_ORIG(AIPlayer_Update)(ctx, base); });
    if (!gun || R32(player + kPlayerGun) != gun_id) {
        if (known != g_guns.end()) g_guns.erase(known);
        return;
    }
    if (known != g_guns.end()) {
        if (AsShown(gun, known->second)) ShowGun(ctx, gun, known->second, AiTickPart());
        known->second.seen = g_frames;
        PoseGunner(ctx, player);
        return;
    }
    Angles aim = ReadAngles(gun);
    g_guns[gun_id] = Gun{R32(R32(player + kPlayerEntity) + kEntityId), aim, aim, aim, g_frames};
}

// (player) once a frame; also lists the character's living entity to step on the ticks
PPC_FUNC(GUEST(AIPlayer_Update)) {
    uint32_t player = uint32_t(ctx.r[3]);
    ListLivingBody(PlayerPhysics(player));
    uint32_t gun_id = R32(player + kPlayerGun);
    if (g_ai_tick > 0.0) {
        RestoreTurn(player);
        TickAiPlayer(ctx, base, player, gun_id);
        if (!Posed(player)) ShowTurn(player, true);
        return;
    }
    auto gun = g_guns.find(gun_id);
    if (gun != g_guns.end()) gun->second.seen = g_frames;
    FadePose(ctx, player);
    ShowBodyTurns(ctx, R32(player + kPlayerEntity));
    KeepMuzzleLight(ctx, player);
    if (Posed(player)) {
        PoseGunner(ctx, player);
    } else {
        ShowTurn(player, false);
    }
}

PPC_EXTERN_FUNC(GUEST_ORIG(LivingEntity_StartStep));
PPC_EXTERN_FUNC(GUEST_ORIG(LivingEntity_Step));

// (entity, f1 step)
PPC_FUNC(GUEST(LivingEntity_StartStep)) {
    if (!g_living_bodies.contains(uint32_t(ctx.r[3]))) return GUEST_ORIG(LivingEntity_StartStep)(ctx, base);
    if (g_ai_tick == 0.0) return;
    ctx.f[1] = g_ai_tick;
    GUEST_ORIG(LivingEntity_StartStep)(ctx, base);
}

// (entity, f1 step)
PPC_FUNC(GUEST(LivingEntity_Step)) {
    if (!g_living_bodies.contains(uint32_t(ctx.r[3]))) return GUEST_ORIG(LivingEntity_Step)(ctx, base);
    if (g_ai_tick == 0.0) return;
    ctx.f[1] = g_ai_tick;
    GUEST_ORIG(LivingEntity_Step)(ctx, base);
}
