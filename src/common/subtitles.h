// Subtitles: Russian subtitle lookup, PUA sentinel encoding, and Cyrillic ImGui overlay.
#pragma once

#include <cstddef>
#include <cstdint>

namespace fcip::subtitles {

// Embedded Oswald Regular (SIL OFL 1.1) TrueType font bytes
extern const uint8_t kEmbeddedFontData[];
extern const size_t kEmbeddedFontSize;

// 5-unit Private Use Area sentinel placed into the returned std::wstring so UIText_Draw can identify
// the active subtitle wave ID while preserving all native game timing, pause, and SUBTITLES ON/OFF logic.
inline constexpr char16_t kSentinelTag = 0xE100;
inline constexpr uint32_t kSentinelLength = 5;

bool RussianActive();

const char* FindById(uint32_t id);
uint32_t FindIdByKeyCrc(uint32_t key_crc);

void EncodeSentinel(uint32_t id, char16_t out[kSentinelLength]);
bool DecodeSentinel(const char16_t* data, uint32_t length, uint32_t& id);

// Call before ImGui_Impl*_Init so the Cyrillic font is baked into the atlas (idempotent across renderer switches).
void InitFonts();

// Called from GUEST(UIText_Draw) on every frame the game draws an intercepted subtitle element.
void NoteDrawn(uint32_t id, uint8_t alpha);

// Called from fcip::DrawUi every frame to render the active Russian subtitle via ImGui.
void DrawOverlay();

}  // namespace fcip::subtitles
