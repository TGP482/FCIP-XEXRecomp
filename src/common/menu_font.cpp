#include "common/menu_font.h"

#include <algorithm>
#include <bit>
#include <string>

#include "common/custom_levels.h"
#include "common/lzma.h"
#include "kernel/kernel.h"

namespace fcip {

namespace {

using Bytes = std::vector<uint8_t>;

constexpr const char* kIndex = "game:\\common.fat";
constexpr const char* kFiles = "game:\\common.dat";
// the 4:3 copies, not the ones in Wide; the second picture has the letters, the first the HUD's icons
constexpr const char* kFont = "\\magma\\fonts\\geometr706 bdcn bt bold 20.mft";
constexpr const char* kPicture = "\\magma\\fonts\\geometr706 bdcn bt bold 20 1.xbt";
constexpr int kLetterPage = 1;

// the index: a header, then where each file is, its packed size, its size and the CRC of its name
constexpr size_t kFirstEntry = 8;
constexpr size_t kEntryBytes = 16;

// .mft (82482EB8), little endian: "Magma Font", two u16, the name, the .ttf's name behind its length, 10 bytes, then
// the letters behind their u16 count. After them each 256 codes have a byte, and when it isn't 0 a u16 letter a code
constexpr size_t kTtfLength = 15 + 64;
constexpr size_t kUnusedBytes = 10;
// a letter: code, width and height, x and top over the baseline, advance, then left, top, right and bottom in the
// pictures as floats, the picture's number added
constexpr size_t kLetterBytes = 23;
constexpr size_t kLetterLeft = 7;
constexpr size_t kLetterTop = 11;

// .xbt: a DDS header, then DXT3
constexpr size_t kPictureHeader = 128;
constexpr int kSize = 256;

constexpr int kScale = 4;   // the letters are made larger, with sharp edges, or a 4K screen shows their texels
constexpr int kAbove = 27;  // the highest accent over the baseline
constexpr int kLine = 34;
constexpr int kCell = 32;  // wider than any letter

uint32_t U16(const Bytes& b, size_t at) { return at + 2 <= b.size() ? b[at] | uint32_t(b[at + 1]) << 8 : 0; }
uint32_t U32(const Bytes& b, size_t at) { return U16(b, at) | U16(b, at + 2) << 16; }

Bytes ReadPacked(const Bytes& index, const char* name) {
    uint32_t crc = Crc32(name);
    for (size_t at = kFirstEntry; at + kEntryBytes <= index.size(); at += kEntryBytes) {
        if (U32(index, at + 12) != crc) continue;
        uint32_t packed_size = U32(index, at + 4);
        uint32_t size = U32(index, at + 8);
        Bytes file;
        if (!kernel::ReadGameFile(kFiles, U32(index, at), packed_size, file)) return {};
        return packed_size == size ? file : Unlzma(file, size);
    }
    return {};
}

// 4 bits a texel in the first half of each block of 4x4
int Texel(const Bytes& picture, int x, int y) {
    size_t block = size_t(y / 4 * (kSize / 4) + x / 4);
    int nibble = y % 4 * 4 + x % 4;
    return (picture[kPictureHeader + block * 16 + size_t(nibble / 2)] >> (nibble % 2 * 4) & 15) * 17;
}

struct Box {
    int left;
    int top;
    int width;
    int height;
};

// how much of the letter is at x, y in its larger copy, from the four texels around it
uint8_t Ink(const Bytes& picture, const Box& box, int x, int y) {
    constexpr int kWhole = kScale * 2;
    auto texel = [&](int tx, int ty) {
        return Texel(picture, box.left + std::clamp(tx, 0, box.width - 1), box.top + std::clamp(ty, 0, box.height - 1));
    };
    int fx = x * 2 + 1 + kScale;  // from the middle of the texel before the first
    int fy = y * 2 + 1 + kScale;
    int tx = fx / kWhole - 1;
    int ty = fy / kWhole - 1;
    fx %= kWhole;
    fy %= kWhole;
    int above = texel(tx, ty) * (kWhole - fx) + texel(tx + 1, ty) * fx;
    int below = texel(tx, ty + 1) * (kWhole - fx) + texel(tx + 1, ty + 1) * fx;
    int ink = (above * (kWhole - fy) + below * fy) / (kWhole * kWhole);
    return uint8_t(std::clamp(ink * 2 - 128, 0, 255));
}

// each letter in a cell of its own, one under the other
void AddLetter(app::PictureFont& font, const Bytes& picture, const Bytes& file, size_t at) {
    // the box starts half a texel before the letter
    auto start = [&](size_t field) {
        return int((std::bit_cast<float>(U32(file, at + field)) - kLetterPage) * kSize + 0.5f);
    };
    Box box{start(kLetterLeft), start(kLetterTop), file[at + 2], file[at + 3]};
    int row = kAbove - int8_t(file[at + 5]);
    bool inside = box.left >= 0 && box.top >= 0 && box.left + box.width <= kSize && box.top + box.height <= kSize;
    if (!inside || box.width > kCell || row < 0) return;

    size_t cell = font.alpha.size() / font.width;
    font.alpha.resize(font.alpha.size() + size_t(font.width) * kLine * kScale);
    int height = std::min(box.height, kLine - row) * kScale;
    for (int y = 0; y < height; y++) {
        uint8_t* to = &font.alpha[(cell + size_t(row * kScale + y)) * font.width];
        for (int x = 0; x < box.width * kScale; x++) to[x] = Ink(picture, box, x, y);
    }
    app::PictureFont::Letter letter{};
    letter.code = uint16_t(U16(file, at));
    letter.top = uint16_t(cell);
    letter.right = uint16_t(box.width * kScale);
    letter.bottom = uint16_t(cell + kLine * kScale);
    letter.before = int16_t(int8_t(file[at + 4]) * kScale);
    letter.advance = int16_t(file[at + 6] * kScale);
    font.letters.push_back(letter);
}

}  // namespace

app::PictureFont MenuFont() {
    Bytes index;
    if (!kernel::ReadGameFile(kIndex, index)) return {};
    Bytes file = ReadPacked(index, kFont);
    Bytes picture = ReadPacked(index, kPicture);
    size_t count_at = kTtfLength + 4 + U32(file, kTtfLength) + kUnusedBytes;
    size_t letters = count_at + 2;
    size_t count = U16(file, count_at);
    if (letters + count * kLetterBytes > file.size() || picture.size() != kPictureHeader + kSize * kSize) return {};

    app::PictureFont font;
    font.width = kCell * kScale;
    font.line = kLine * kScale;
    for (size_t i = 0; i < count; i++) {
        size_t at = letters + i * kLetterBytes;
        uint32_t code = U16(file, at);
        // the panel's languages need no more
        bool latin = (code >= ' ' && code <= 0xFF) || (code >= 0x2013 && code <= 0x2026);
        if (latin) AddLetter(font, picture, file, at);
    }
    return font;
}

}  // namespace fcip
