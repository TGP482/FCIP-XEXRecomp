// the HUD POSITION setting: PC puts the HUD's parts nearer the screen edges
#pragma once

#include <cstdint>

struct PPCContext;

namespace fcip {

// lives while a UI page draws: the HUD's parts only move inside the full screen HUD
class HudPage {
public:
    explicit HudPage(uint32_t page);
    ~HudPage();
    HudPage(const HudPage&) = delete;
    HudPage& operator=(const HudPage&) = delete;

private:
    bool outer_;
};

// lives while a UI widget draws: a HUD part draws at its PC place
class HudPlace {
public:
    HudPlace(PPCContext& ctx, uint32_t name);
    ~HudPlace();
    HudPlace(const HudPlace&) = delete;
    HudPlace& operator=(const HudPlace&) = delete;

private:
    PPCContext& ctx_;
    bool moved_ = false;
};

}  // namespace fcip
