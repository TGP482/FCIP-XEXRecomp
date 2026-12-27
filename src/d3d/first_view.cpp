#include "d3d/first_view.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <utility>

#include "common/render_pass.h"
#include "core/log.h"
#include "gpu/compiler.h"

namespace d3d {

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kLongest = std::chrono::seconds(6);
constexpr auto kNoScene = std::chrono::milliseconds(500);  // a movie or a menu came instead of the level
constexpr uint32_t kSettled = 4;  // swaps in a row with no draw left out, more than the frames in flight
constexpr uint32_t kBoostMs = 250;
constexpr uint32_t kBaseMask = 0xFFFFF000;

enum class Hold { Off, Next, On };

std::mutex g_lock;
Hold g_hold = Hold::Off;
uint32_t g_shown[6] = {};  // the front buffer shown last, the one held
Clock::time_point g_start;
Clock::time_point g_drawn;  // the last fade step or scene
bool g_scene = false;       // one drawn since the last swap
uint32_t g_settled = 0;
uint32_t g_left_out = 0;  // fcip::g_left_out at the last swap

// under g_lock
void Drawn() {
    g_drawn = Clock::now();
    if (g_hold != Hold::Next || !g_shown[1]) return;
    g_hold = Hold::On;
    g_start = g_drawn;
    g_scene = false;
    g_settled = 0;
}

}  // namespace

void FirstViewNext() {
    std::lock_guard lock(g_lock);
    g_hold = Hold::Next;
}

void FirstViewFade() {
    std::lock_guard lock(g_lock);
    Drawn();
}

void FirstViewScene() {
    std::lock_guard lock(g_lock);
    Drawn();
    g_scene = true;
}

void FirstViewSwap(uint32_t front[6]) {
    std::lock_guard lock(g_lock);
    if (g_hold != Hold::On) {
        std::copy_n(front, 6, g_shown);
        return;
    }
    std::copy_n(g_shown, 6, front);
    gpu::BoostBuilds(kBoostMs);
    if (std::exchange(g_scene, false)) {
        uint32_t left_out = fcip::g_left_out;
        g_settled = left_out == g_left_out ? g_settled + 1 : 0;
        g_left_out = left_out;
    }
    Clock::time_point now = Clock::now();
    if (g_settled < kSettled && now - g_start < kLongest && now - g_drawn < kNoScene) return;
    g_hold = Hold::Off;
    LOGR("first view: loading screen held %.1f s", std::chrono::duration<double>(now - g_start).count());
}

bool FirstViewHeld(uint32_t base) {
    std::lock_guard lock(g_lock);
    return g_hold == Hold::On && base == (g_shown[1] & kBaseMask);
}

}  // namespace d3d
