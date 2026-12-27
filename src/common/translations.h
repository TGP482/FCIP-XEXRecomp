// Text the recomp adds to the game's menus and the F10 panel, in the language the game booted with
#pragma once
#include <string>
#include <string_view>

namespace fcip {

void AddPhrases();  // to those the panel has, app::panel::Translate then knows both
// UTF-8 as the game's UTF-16
std::u16string Utf16(std::string_view utf8);

}  // namespace fcip
