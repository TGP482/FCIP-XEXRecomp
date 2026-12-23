// Russian subtitles: embedded Oswald Regular (SIL OFL 1.1) font setup, sentinel encode/decode, and native-matched ImGui overlay.
#include "common/subtitles.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "common/settings.h"
#include "core/log.h"

namespace fcip::subtitles {
namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kActiveTimeout = std::chrono::milliseconds(45);

ImFont* g_font = nullptr;
ImVector<ImWchar> g_glyph_ranges;

std::mutex g_mutex;
uint32_t g_active_id = 0;
uint8_t g_active_alpha = 255;
Clock::time_point g_last_seen{};

std::string FindFallbackSystemFontPath() {
    char win_dir[MAX_PATH] = {};
    UINT len = GetWindowsDirectoryA(win_dir, MAX_PATH);
    std::filesystem::path fonts_dir =
        len > 0 ? std::filesystem::path(win_dir) / "Fonts" : std::filesystem::path("C:\\Windows\\Fonts");
    constexpr const char* kCandidates[] = {
        "bahnschrift.ttf",
        "arialnb.ttf",
        "segoeuib.ttf",
        "tahomabd.ttf",
        "arial.ttf",
    };
    for (const char* name : kCandidates) {
        std::filesystem::path candidate = fonts_dir / name;
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec) && !ec) {
            return candidate.string();
        }
    }
    return {};
}

// Wraps UTF-8 text into lines fitting max_width, respecting explicit '\n' line breaks.
std::vector<std::string> WrapLines(const char* text, ImFont* font, float font_size, float max_width) {
    std::vector<std::string> lines;
    std::string_view src(text);
    size_t para_start = 0;
    while (para_start <= src.size()) {
        size_t nl = src.find('\n', para_start);
        std::string_view para =
            nl == std::string_view::npos ? src.substr(para_start) : src.substr(para_start, nl - para_start);

        std::string current;
        size_t pos = 0;
        while (pos < para.size()) {
            while (pos < para.size() && para[pos] == ' ') pos++;
            if (pos >= para.size()) break;
            size_t word_end = para.find(' ', pos);
            if (word_end == std::string_view::npos) word_end = para.size();
            std::string_view word = para.substr(pos, word_end - pos);
            pos = word_end;

            std::string candidate = current.empty() ? std::string(word) : (current + " " + std::string(word));
            float w =
                font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, candidate.c_str(), candidate.c_str() + candidate.size())
                    .x;
            if (!current.empty() && w > max_width) {
                lines.push_back(std::move(current));
                current = std::string(word);
            } else {
                current = std::move(candidate);
            }
        }
        if (!current.empty()) {
            lines.push_back(std::move(current));
        }

        if (nl == std::string_view::npos) break;
        para_start = nl + 1;
    }
    return lines;
}

// Re-wraps a multi-line paragraph with a tighter target width so lines stay visually balanced (no lone orphan words).
std::vector<std::string> BalanceLines(const char* text, ImFont* font, float font_size, float max_width,
                                      std::vector<std::string> initial) {
    if (initial.size() < 2 || initial.size() > 3) return initial;
    if (std::string_view(text).find('\n') != std::string_view::npos) return initial;
    float full_w = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, text, text + std::strlen(text)).x;
    float target_w = std::clamp(full_w / float(initial.size()) * 1.12f, max_width * 0.55f, max_width);
    std::vector<std::string> balanced = WrapLines(text, font, font_size, target_w);
    return balanced.size() == initial.size() ? std::move(balanced) : std::move(initial);
}

}  // namespace

bool RussianActive() {
    uint32_t mode = fcip::Get().subtitle_language;
    if (mode == kSubtitlesRussian) return true;
    if (mode == kSubtitlesGame) return false;
    static const bool windows_russian = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN;
    return windows_russian;
}

void EncodeSentinel(uint32_t id, char16_t out[kSentinelLength]) {
    out[0] = kSentinelTag;
    out[1] = char16_t(0xE200u | ((id >> 24) & 0xFFu));
    out[2] = char16_t(0xE300u | ((id >> 16) & 0xFFu));
    out[3] = char16_t(0xE400u | ((id >> 8) & 0xFFu));
    out[4] = char16_t(0xE500u | (id & 0xFFu));
}

bool DecodeSentinel(const char16_t* data, uint32_t length, uint32_t& id) {
    if (length != kSentinelLength || !data) return false;
    if (data[0] != kSentinelTag) return false;
    if ((data[1] & 0xFF00u) != 0xE200u) return false;
    if ((data[2] & 0xFF00u) != 0xE300u) return false;
    if ((data[3] & 0xFF00u) != 0xE400u) return false;
    if ((data[4] & 0xFF00u) != 0xE500u) return false;
    id = (uint32_t(data[1] & 0xFFu) << 24) |
         (uint32_t(data[2] & 0xFFu) << 16) |
         (uint32_t(data[3] & 0xFFu) << 8) |
         uint32_t(data[4] & 0xFFu);
    return true;
}

void InitFonts() {
    std::lock_guard lock(app::UiLock());
    if (g_font) return;

    ImGuiIO& io = ImGui::GetIO();

    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
    builder.AddRanges(io.Fonts->GetGlyphRangesCyrillic());
    constexpr ImWchar kExtra[] = {0x00AB, 0x00BB, 0x2013, 0x2014, 0x2026, 0x2116, 0x0401, 0x0451};
    for (ImWchar ch : kExtra) builder.AddChar(ch);
    g_glyph_ranges.clear();
    builder.BuildRanges(&g_glyph_ranges);

    // Keep ImGui's default bitmap font as slot 0 so the F10 panel appearance stays unchanged.
    if (io.Fonts->Fonts.empty()) {
        io.Fonts->AddFontDefault();
    }

    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;  // embedded static buffer in .rdata must not be freed by ImGui
    cfg.OversampleH = 2;
    cfg.OversampleV = 2;
    cfg.PixelSnapH = true;
    g_font = io.Fonts->AddFontFromMemoryTTF(const_cast<uint8_t*>(kEmbeddedFontData), int(kEmbeddedFontSize), 44.0f,
                                            &cfg, g_glyph_ranges.Data);
    if (g_font) {
        LOGR("subtitles: loaded embedded Oswald Regular (%zu bytes)", kEmbeddedFontSize);
        return;
    }

    std::string path = FindFallbackSystemFontPath();
    if (!path.empty()) {
        ImFontConfig sys_cfg;
        sys_cfg.OversampleH = 2;
        sys_cfg.OversampleV = 2;
        sys_cfg.PixelSnapH = true;
        g_font = io.Fonts->AddFontFromFileTTF(path.c_str(), 40.0f, &sys_cfg, g_glyph_ranges.Data);
        if (g_font) {
            LOGR("subtitles: loaded fallback font %s", path.c_str());
            return;
        }
    }
    LOGW("subtitles: failed to load Cyrillic font");
}

void NoteDrawn(uint32_t id, uint8_t alpha) {
    std::lock_guard lock(g_mutex);
    g_active_id = id;
    g_active_alpha = alpha;
    g_last_seen = Clock::now();
}

void DrawOverlay() {
    if (!RussianActive() || !g_font) return;

    uint32_t id = 0;
    uint8_t alpha = 255;
    Clock::time_point seen{};
    {
        std::lock_guard lock(g_mutex);
        id = g_active_id;
        alpha = g_active_alpha;
        seen = g_last_seen;
    }
    if (!id || !alpha) return;
    if (Clock::now() - seen > kActiveTimeout) return;

    const char* text = FindById(id);
    if (!text || !text[0]) return;

    ImGuiIO& io = ImGui::GetIO();
    float disp_w = io.DisplaySize.x;
    float disp_h = io.DisplaySize.y;
    if (disp_w <= 0.0f || disp_h <= 0.0f) return;

    // Native a_subtitles rectangle scales with display height across all aspect ratios:
    // width ~ 0.555 * H (400px at 720p, 500px at 900p), y ~ [0.792 .. 0.902] * H (79px tall at 720p).
    float native_box_w = std::min(disp_h * 0.555f, disp_w * 0.80f);
    float inner_w = native_box_w * 0.91f;
    float native_top = disp_h * 0.792f;
    float native_bottom = disp_h * 0.902f;
    float native_h = native_bottom - native_top;

    // Condensed Oswald Regular matches native Geometr706 BdCn BT height (~24px at 720p, ~36px at 1080p).
    float font_size = std::clamp(std::round(disp_h * 0.032f), 17.0f, 64.0f);
    float max_width = inner_w;
    std::vector<std::string> lines = WrapLines(text, g_font, font_size, max_width);
    if (lines.empty()) return;

    if (lines.size() == 3) {
        font_size = std::clamp(std::round(disp_h * 0.027f), 15.0f, 54.0f);
        lines = WrapLines(text, g_font, font_size, max_width);
    }

    if (lines.size() >= 4) {
        font_size = std::clamp(std::round(disp_h * 0.0255f), 15.0f, 50.0f);
        max_width = std::min(disp_h * 0.72f, disp_w * 0.84f);
        lines = WrapLines(text, g_font, font_size, max_width);
    }

    lines = BalanceLines(text, g_font, font_size, max_width, std::move(lines));

    float line_height = font_size * 1.14f;
    float total_height = line_height * float(lines.size());
    float max_line_w = 0.0f;
    std::vector<float> line_widths;
    line_widths.reserve(lines.size());
    for (const std::string& line : lines) {
        float w = g_font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, line.c_str(), line.c_str() + line.size()).x;
        line_widths.push_back(w);
        max_line_w = std::max(max_line_w, w);
    }

    // Center vertically inside the native a_subtitles rectangle.
    float center_y = (native_top + native_bottom) * 0.5f;
    float start_y = center_y - total_height * 0.5f;
    float bottom_limit = disp_h * 0.945f;
    if (start_y + total_height > bottom_limit) {
        start_y = bottom_limit - total_height;
    }

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (!dl) return;

    float alpha_f = float(alpha) / 255.0f;
    bool overflows_native = (max_line_w > native_box_w * 0.96f) || (total_height > native_h * 0.94f);
    if (overflows_native) {
        float pad_x = font_size * 0.65f;
        float pad_y = font_size * 0.35f;
        float left = std::min((disp_w - max_line_w) * 0.5f - pad_x, (disp_w - native_box_w) * 0.5f);
        float right = std::max((disp_w + max_line_w) * 0.5f + pad_x, (disp_w + native_box_w) * 0.5f);
        float top = std::min(start_y - pad_y, native_top);
        float bottom = std::max(start_y + total_height + pad_y, native_bottom);
        dl->AddRectFilled(ImVec2(std::floor(left), std::floor(top)), ImVec2(std::ceil(right), std::ceil(bottom)),
                          IM_COL32(28, 30, 28, int(std::round(155.0f * alpha_f))), 2.0f);
    }

    // Match the native Xbox 360 subtitle style: warm light gray-white fill with a crisp 1px dark outline.
    ImU32 outline_col = IM_COL32(14, 14, 14, int(std::round(235.0f * alpha_f)));
    ImU32 text_col = IM_COL32(236, 236, 232, alpha);
    float off = std::max(1.0f, std::round(disp_h / 720.0f));

    for (size_t i = 0; i < lines.size(); i++) {
        const std::string& line = lines[i];
        float x = std::floor((disp_w - line_widths[i]) * 0.5f);
        float y = std::floor(start_y + float(i) * line_height);
        const char* begin = line.c_str();
        const char* end = begin + line.size();
        dl->AddText(g_font, font_size, ImVec2(x - off, y), outline_col, begin, end);
        dl->AddText(g_font, font_size, ImVec2(x + off, y), outline_col, begin, end);
        dl->AddText(g_font, font_size, ImVec2(x, y - off), outline_col, begin, end);
        dl->AddText(g_font, font_size, ImVec2(x, y + off), outline_col, begin, end);
        dl->AddText(g_font, font_size, ImVec2(x + off, y + off), outline_col, begin, end);
        dl->AddText(g_font, font_size, ImVec2(x, y), text_col, begin, end);
    }
}

}  // namespace fcip::subtitles
