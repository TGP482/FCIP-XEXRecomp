// Button prompts. The token expander turns {X} into a pad icon glyph. On keyboard and mouse the text element draws
// a copy with the bound key, "Press and Hold (R) to swap weapon for", around every measure and draw, so prompts follow
// the device live and wrap and align as the game lays them out. The verb before a key follows the bind: Click for
// mouse buttons, Press for keys. Localised text loses its Xbox wording at lookup.
#include <algorithm>
#include <atomic>
#include <string>
#include <string_view>

#include "common/input.h"
#include "common/keys.h"
#include "common/subtitles.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;
namespace K = fcip::keys;

namespace {

// the 31 pad glyphs, u16 each, in token order
constexpr int kGlyphCount = 31;
constexpr int kGlyphA = 0;
constexpr int kGlyphB = 1;
constexpr int kGlyphX = 2;
constexpr int kGlyphY = 3;
constexpr int kGlyphStart = 6;
constexpr int kGlyphFirstTrigger = 24;  // TRIG, the left trigger's four, then the right trigger's two
constexpr int kGlyphLastTrigger = 30;
constexpr uint8_t kEnter = 0x0D;  // VK_RETURN
// a text entry's keys: what each pad button does there on the keyboard
constexpr uint8_t kEscape = 0x1B;     // VK_ESCAPE
constexpr uint8_t kSpace = 0x20;      // VK_SPACE
constexpr uint8_t kBackspace = 0x08;  // VK_BACK
constexpr uint8_t kCapsLock = 0x14;   // VK_CAPITAL
constexpr uint8_t kTab = 0x09;        // VK_TAB

struct Bind {
    int first;
    int second;  // two direction tokens show both keys
};

constexpr Bind kNone = {-1, -1};

// A B X Y BL WH START BACK AS ASL ASG ASI ASS ASR ASD DP DPLR DPUD DPU DPD DPL DPR DPLRU DPLRD TRIG TRIGL TRIGG TRIGI
// TRIGS TRIGR TRIGD; none keeps the icon
constexpr Bind kBinds[kGlyphCount] = {
    {K::kJump, -1},       {K::kMelee, -1},  {K::kInteract, -1},      {K::kFeralRun, -1},  {K::kWeapons, -1},
    {K::kGrenades, -1},   {K::kPause, -1},  {K::kObjectives, -1},    kNone,               {K::kCrouch, -1},
    {K::kCrouch, -1},     {K::kCrouch, -1}, {K::kCrouch, -1},        {K::kAim, -1},       {K::kAim, -1},
    kNone,                {K::kRifle, K::kPistol},                   {K::kBinoculars, K::kHeavy},
    {K::kBinoculars, -1}, {K::kHeavy, -1},  {K::kRifle, -1},         {K::kPistol, -1},    kNone,
    kNone,                kNone,            {K::kThrow, -1},         {K::kThrow, -1},     {K::kThrow, -1},
    {K::kThrow, -1},      {K::kFire, -1},   {K::kFire, -1},
};

// std::wstring: buffer or pointer +0x04, length +0x14, capacity +0x18. The element's own text is at +0x0C, but a
// container drawing a HUD panel pushes its variable text onto a stack the draw reads first: global, depth u8 +0,
// slot pointers from +4. The key version goes on top as our own string; the game thread may free the element's.
constexpr uint32_t kElemText = 0x0C;
constexpr uint32_t kStringSize = 0x20;
constexpr uint32_t kStringData = 0x04;
constexpr uint32_t kStringLength = 0x14;
constexpr uint32_t kStringCapacity = 0x18;
constexpr uint32_t kMaxUnits = 2048;
constexpr uint32_t kSlots = 4;  // measure runs inside draw

uint32_t TextData(uint32_t str) { return R32(str + kStringCapacity) >= 8 ? R32(str + kStringData) : str + kStringData; }

// Escape reads ESC, as in the other recomps
std::string Label(uint8_t vk) {
    std::string key = K::KeyLabel(vk);
    return key == "ESCAPE" ? "ESC" : key;
}

bool IsMouse(uint8_t vk) { return vk == 0x01 || vk == 0x02 || vk == 0x04 || vk == 0x05 || vk == 0x06; }

std::string KeyText(const Bind& bind, bool& mouse) {
    if (bind.first < 0) return {};
    uint8_t vk = K::Key(bind.first, 0);
    std::string key = Label(vk);
    mouse = IsMouse(vk);
    if (bind.second >= 0) {
        std::string other = Label(K::Key(bind.second, 0));
        if (key.empty() || other.empty()) return {};
        key += "/" + other;
    }
    return key.empty() ? key : "(" + key + ")";
}

// the text holds the word, any case
bool Mentions(const std::u16string& text, std::string_view word) {
    for (size_t i = 0; i + word.size() <= text.size(); i++) {
        size_t n = 0;
        while (n < word.size() && (text[i + n] | 0x20) == word[n]) n++;
        if (n == word.size()) return true;
    }
    return false;
}

// a text entry takes Enter as A, Escape as B, Space as X and Backspace as Y; a trigger's prompt names Tab when it
// switches to the symbols ("mbol" in SYMBOLS, SYMBOLES, SIMBOLI, SIMBOLOS), else Caps Lock for the letters' case
uint8_t TextEntryKey(int index, const std::u16string& text) {
    if (index >= kGlyphFirstTrigger && index <= kGlyphLastTrigger) return Mentions(text, "mbol") ? kTab : kCapsLock;
    switch (index) {
        case kGlyphA: return kEnter;
        case kGlyphB: return kEscape;
        case kGlyphX: return kSpace;
        case kGlyphY: return kBackspace;
        default: return 0;
    }
}

// the menus take Enter as A and the pause key as B
std::string MenuKeyText(int index, const std::u16string& text = {}) {
    if (K::TextEntry()) {
        uint8_t key = TextEntryKey(index, text);
        return key ? "(" + Label(key) + ")" : std::string();
    }
    uint8_t vk = 0;
    if (index == kGlyphA || (index == kGlyphStart && fcip::OnTitle())) vk = kEnter;
    if (index == kGlyphB) vk = K::Key(K::kPause, 0);
    std::string key = vk && fcip::InMenu() ? Label(vk) : std::string();
    return key.empty() ? key : "(" + key + ")";
}

bool IsLetter(char16_t c) { return (c | 0x20) >= 'a' && (c | 0x20) <= 'z'; }

// the letters of the word ending before end, trailing spaces skipped
size_t WordStart(const std::u16string& s, size_t& end) {
    while (end && s[end - 1] == ' ') end--;
    size_t begin = end;
    while (begin && IsLetter(s[begin - 1])) begin--;
    return begin;
}

bool Is(const std::u16string& s, size_t begin, size_t end, std::string_view word) {
    if (end - begin != word.size()) return false;
    for (size_t i = 0; i < word.size(); i++)
        if ((s[begin + i] | 0x20) != word[i]) return false;
    return true;
}

// the title's PRESS START names the key that starts
bool SwapStartWord(std::u16string& s) {
    std::string key = fcip::OnTitle() ? MenuKeyText(kGlyphStart) : std::string();
    constexpr size_t kLength = 5;
    for (size_t i = 0; !key.empty() && i + kLength <= s.size(); i++) {
        bool alone = (i == 0 || !IsLetter(s[i - 1])) && (i + kLength == s.size() || !IsLetter(s[i + kLength]));
        if (!alone || !Is(s, i, i + kLength, "start")) continue;
        s.replace(i, kLength, std::u16string(key.begin(), key.end()));
        return true;
    }
    return false;
}

// "Pull and Hold" before a key becomes "Click and Hold" or "Press and Hold", case kept
void FixVerb(std::u16string& s, bool mouse) {
    size_t end = s.size();
    size_t begin = WordStart(s, end);
    if (Is(s, begin, end, "the")) {
        end = begin;
        begin = WordStart(s, end);
    }
    if (Is(s, begin, end, "hold") || Is(s, begin, end, "holding")) {
        end = begin;
        begin = WordStart(s, end);
        if (!Is(s, begin, end, "and")) return;
        end = begin;
        begin = WordStart(s, end);
    }
    bool ing = Is(s, begin, end, "pulling") || Is(s, begin, end, "pressing") || Is(s, begin, end, "clicking");
    if (!ing && !Is(s, begin, end, "pull") && !Is(s, begin, end, "press") && !Is(s, begin, end, "click")) return;
    std::string_view to = mouse ? (ing ? "clicking" : "click") : (ing ? "pressing" : "press");
    bool first_upper = s[begin] < 'a';
    bool all_upper = first_upper && s[begin + 1] < 'a';
    std::u16string word(to.begin(), to.end());
    for (size_t i = 0; i < word.size(); i++)
        if (all_upper || (i == 0 && first_upper)) word[i] -= 0x20;
    s.replace(begin, end - begin, word);
}

// every entry shrinks, so the lookup's own copy is edited in place
struct Swap {
    std::u16string_view from, to;
};
constexpr Swap kPcText[] = {
    {u"turn off your Xbox 360 console", u"close the game"},
    {u"turn off your console", u"close the game"},
    {u"TURN OFF YOUR CONSOLE", u"CLOSE THE GAME"},
    {u"Xbox 360 video game systems", u"PCs"},
    {u"Xbox 360 consoles", u"PCs"},
    {u"Xbox 360 console", u"PC"},
    {u"XBOX 360 CONSOLE", u"PC"},
    {u"XBOX COMMUNICATOR", u"HEADSET"},
    {u"XBOX LIVE", u"ONLINE"},
    {u"Xbox Live", u"Online"},
    {u"XBOXES", u"PCS"},
    {u"YOUR XBOX", u"YOUR PC"},
    {u"ANOTHER XBOX 360", u"ANOTHER PC"},
    {u"ANOTHER XBOX", u"ANOTHER PC"},
    {u"SINGLE XBOX 360", u"SINGLE PC"},
    {u"SINGLE XBOX", u"SINGLE PC"},
    {u"Xbox 360", u"PC"},
};

std::u16string ReadText(uint32_t data, uint32_t length) {
    std::u16string text(length, u'\0');
    for (uint32_t i = 0; i < length; i++) text[i] = char16_t(R16(data + i * 2));
    return text;
}

void WriteText(uint32_t data, const std::u16string& text) {
    for (size_t i = 0; i < text.size(); i++) W16(data + uint32_t(i) * 2, uint16_t(text[i]));
    W16(data + uint32_t(text.size()) * 2, 0);
}

// the wstring the lookup returned
void ToPc(uint32_t str) {
    uint32_t length = R32(str + kStringLength);
    uint32_t data = TextData(str);
    if (length < 6 || length > kMaxUnits || data < 0x10000u) return;
    std::u16string text = ReadText(data, length);
    bool changed = false;
    for (const Swap& swap : kPcText) {
        for (size_t at; (at = text.find(swap.from)) != std::u16string::npos;) {
            text.replace(at, swap.from.size(), swap.to);
            changed = true;
        }
    }
    if (!changed) return;
    WriteText(data, text);
    W32(str + kStringLength, uint32_t(text.size()));
}

// X is interact, unless the text is about reloading ("To reload Press {X}")
bool MentionsReload(const std::u16string& text) { return Mentions(text, "reload"); }

uint32_t Block() {
    static const uint32_t block = mem::AllocSystem(kSlots * (kStringSize + kMaxUnits * 2));
    return block;
}

int GlyphIndex(char16_t unit) {
    for (int g = 0; g < kGlyphCount; g++)
        if (R16(SYM_UIGlyph_table + uint32_t(g) * 2) == unit) return g;
    return -1;
}

// the text with each bound icon swapped for its key; empty when nothing was swapped
std::u16string WithKeyText(const std::u16string& text) {
    std::u16string out;
    bool swapped = false;
    for (size_t i = 0; i < text.size(); i++) {
        int index = GlyphIndex(text[i]);
        bool mouse = false;
        std::string key = index >= 0 ? MenuKeyText(index, text) : std::string();
        if (key.empty() && index == kGlyphX && MentionsReload(text)) key = KeyText({K::kReload, -1}, mouse);
        else if (key.empty() && index >= 0 && !K::TextEntry()) key = KeyText(kBinds[index], mouse);
        if (key.empty()) {
            out.push_back(text[i]);
            continue;
        }
        FixVerb(out, mouse);
        out.append(key.begin(), key.end());
        swapped = true;
        // "the {WH} button" names a key on the keyboard
        constexpr std::u16string_view kButton = u" button";
        if (!mouse && text.compare(i + 1, kButton.size(), kButton) == 0) {
            out += u" key";
            i += kButton.size();
        }
    }
    if (SwapStartWord(out)) swapped = true;
    return swapped ? out : std::u16string();
}

// calls the original with the text it will read swapped for the key version, if it has icons
void WithKeys(PPCContext& ctx, uint8_t* base, PPCFunc& original) {
    uint32_t elem = uint32_t(ctx.r[3]);
    uint32_t stack = R32(SYM_UISystem_pointer);
    if (!K::KbmActive() || elem < 0x10000u || stack < 0x10000u || !Block()) return original(ctx, base);
    uint32_t top_slot = stack + 4u * (R8(stack) + 1u);
    uint32_t top = R32(top_slot);
    uint32_t str = top >= 0x10000u ? top : elem + kElemText;
    uint32_t length = R32(str + kStringLength);
    uint32_t data = TextData(str);
    if (!length || length > kMaxUnits || data < 0x10000u) return original(ctx, base);
    std::u16string out = WithKeyText(ReadText(data, length));
    if (out.empty() || out.size() >= kMaxUnits) return original(ctx, base);

    static std::atomic<uint32_t> next{0};
    uint32_t own = Block() + (next++ % kSlots) * (kStringSize + kMaxUnits * 2);
    uint32_t slot = own + kStringSize;
    WriteText(slot, out);
    uint32_t units = uint32_t(out.size());
    std::memset(HostPtr(own), 0, kStringSize);
    W32(own + kStringData, slot);
    W32(own + kStringLength, units);
    W32(own + kStringCapacity, std::max<uint32_t>(units, 8) | 7);
    W32(top_slot, own);
    original(ctx, base);
    W32(top_slot, top);
}

// Reads an Xbox 360 std::wstring (UTF-16BE) into ASCII if all characters are in [0x00..0x7F].
std::string ReadWideAscii(uint32_t wstr) {
    if (wstr < 0x10000u) return {};
    uint32_t length = R32(wstr + kStringLength);
    uint32_t data = TextData(wstr);
    if (!length || length > 128u || data < 0x10000u) return {};
    std::string out(length, '\0');
    for (uint32_t i = 0; i < length; i++) {
        uint16_t ch = R16(data + i * 2u);
        if (ch >= 0x80u) return {};
        out[i] = char(ch);
    }
    return out;
}

bool ParseDecimalId(std::string_view s, uint32_t& out_id) {
    if (s.empty() || s.size() > 10) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10u + uint64_t(c - '0');
    }
    if (v == 0 || v > 0xFFFFFFFFull) return false;
    out_id = uint32_t(v);
    return true;
}

void WriteSubtitleSentinel(uint32_t out_wstring, uint32_t wave_id) {
    if (out_wstring < 0x10000u) return;
    uint32_t length = R32(out_wstring + kStringLength);
    uint32_t cap = R32(out_wstring + kStringCapacity);
    uint32_t data = TextData(out_wstring);
    if (!length || cap < fcip::subtitles::kSentinelLength || data < 0x10000u) return;
    char16_t sentinel[fcip::subtitles::kSentinelLength];
    fcip::subtitles::EncodeSentinel(wave_id, sentinel);
    for (uint32_t i = 0; i < fcip::subtitles::kSentinelLength; i++) {
        W16(data + i * 2u, uint16_t(sentinel[i]));
    }
    W16(data + fcip::subtitles::kSentinelLength * 2u, 0);
    W32(out_wstring + kStringLength, fcip::subtitles::kSentinelLength);
}

bool InterceptSubtitle(PPCContext& ctx, bool draw) {
    uint32_t elem = uint32_t(ctx.r[3]);
    uint32_t stack = R32(SYM_UISystem_pointer);
    if (elem < 0x10000u || stack < 0x10000u) return false;
    uint32_t top_slot = stack + 4u * (R8(stack) + 1u);
    uint32_t top = R32(top_slot);
    uint32_t str = top >= 0x10000u ? top : elem + kElemText;
    uint32_t length = R32(str + kStringLength);
    if (length != fcip::subtitles::kSentinelLength) return false;
    uint32_t data = TextData(str);
    if (data < 0x10000u) return false;
    char16_t units[fcip::subtitles::kSentinelLength];
    for (uint32_t i = 0; i < fcip::subtitles::kSentinelLength; i++) {
        units[i] = char16_t(R16(data + i * 2u));
    }
    uint32_t wave_id = 0;
    if (!fcip::subtitles::DecodeSentinel(units, length, wave_id)) return false;
    if (draw) fcip::subtitles::NoteDrawn(wave_id, 255);
    return true;
}

}  // namespace

PPC_EXTERN_FUNC(GUEST_ORIG(UIText_Draw));
PPC_EXTERN_FUNC(GUEST_ORIG(UIText_Measure));
PPC_EXTERN_FUNC(GUEST_ORIG(Localise_ByCrc));
PPC_EXTERN_FUNC(GUEST_ORIG(Localise_ByName));

// text element draw (vtable +8) and measure (vtable +0x54), r3 the element
PPC_FUNC(GUEST(UIText_Draw)) {
    if (InterceptSubtitle(ctx, true)) return;
    WithKeys(ctx, base, GUEST_ORIG(UIText_Draw));
}
PPC_FUNC(GUEST(UIText_Measure)) { WithKeys(ctx, base, GUEST_ORIG(UIText_Measure)); }

// string table lookups by crc and by name, both return a wstring copy in r3
PPC_FUNC(GUEST(Localise_ByCrc)) {
    uint32_t out = uint32_t(ctx.r[3]);
    uint32_t key_crc = uint32_t(ctx.r[6]);
    GUEST_ORIG(Localise_ByCrc)(ctx, base);
    if (fcip::subtitles::RussianActive()) {
        if (uint32_t wave_id = fcip::subtitles::FindIdByKeyCrc(key_crc)) {
            WriteSubtitleSentinel(out, wave_id);
            return;
        }
    }
    ToPc(out);
}

PPC_FUNC(GUEST(Localise_ByName)) {
    uint32_t out = uint32_t(ctx.r[3]);
    std::string key = ReadWideAscii(uint32_t(ctx.r[6]));
    GUEST_ORIG(Localise_ByName)(ctx, base);
    if (fcip::subtitles::RussianActive()) {
        uint32_t wave_id = 0;
        if (ParseDecimalId(key, wave_id) && fcip::subtitles::FindById(wave_id)) {
            WriteSubtitleSentinel(out, wave_id);
            return;
        }
    }
    ToPc(out);
}
