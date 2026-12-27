// LZMA, which the game's archives pack their files with
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace fcip {

// a packed file as the archive holds it, unpacked to size bytes. Empty when it is damaged
std::vector<uint8_t> Unlzma(std::span<const uint8_t> packed, size_t size);

}  // namespace fcip
