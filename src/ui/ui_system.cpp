/**
 * @file ui_system.cpp
 * @brief Headless RmlUi backend (custom RenderInterface, embedded 8x8 bitmap
 *        FontEngineInterface, deterministic SystemInterface, and canonical
 *        MetaInputEvent routing), completely isolated behind pImpl.
 */

#include "ui/ui_system.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <RmlUi/Core.h>
#include <RmlUi/Core/CallbackTexture.h>
#include <RmlUi/Core/Elements/ElementFormControl.h>
#include <RmlUi/Core/EventListener.h>
#include <RmlUi/Core/FileInterface.h>
#include <RmlUi/Core/FontEngineInterface.h>
#include <RmlUi/Core/MeshUtilities.h>
#include <RmlUi/Core/RenderInterface.h>
#include <RmlUi/Core/RenderManager.h>
#include <RmlUi/Core/SystemInterface.h>

#include "core/log.h"

namespace meta::ui {

namespace {

// ---------------------------------------------------------------------------
// Minimal embedded 8x8 monochrome bitmap font for printable ASCII 0x20..0x7E
// plus a 0x7F fallback glyph box. Packed into a 128x64 (16x8 cells) RGBA atlas
// so headless UI text produces real UV-mapped glyph quads with zero FreeType
// or OS font dependencies across desktop, Android, iOS, and WebGL.
// ---------------------------------------------------------------------------
constexpr int32_t kGlyphCellPx = 8;
constexpr int32_t kAtlasCols = 16;
constexpr int32_t kAtlasRows = 8;
constexpr int32_t kAtlasWidth = kAtlasCols * kGlyphCellPx;   // 128
constexpr int32_t kAtlasHeight = kAtlasRows * kGlyphCellPx;  // 64

// Compact 8-byte-per-glyph bitmap table for ASCII 0x20..0x7F (96 glyphs).
// Bit 7 (0x80) is leftmost pixel; bit 0 (0x01) is rightmost pixel.
constexpr std::array<std::array<uint8_t, 8>, 96> kAsciiFont8x8 = {{
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, // ' ' 0x20
    {0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x18, 0x00}, // '!'
    {0x6C, 0x6C, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00}, // '"'
    {0x36, 0x7F, 0x36, 0x36, 0x7F, 0x36, 0x00, 0x00}, // '#'
    {0x18, 0x3E, 0x60, 0x3C, 0x06, 0x7C, 0x18, 0x00}, // '$'
    {0x62, 0x64, 0x08, 0x10, 0x26, 0x46, 0x00, 0x00}, // '%'
    {0x38, 0x44, 0x38, 0x4A, 0x44, 0x3A, 0x00, 0x00}, // '&'
    {0x18, 0x18, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00}, // '\''
    {0x0C, 0x18, 0x30, 0x30, 0x30, 0x18, 0x0C, 0x00}, // '('
    {0x30, 0x18, 0x0C, 0x0C, 0x0C, 0x18, 0x30, 0x00}, // ')'
    {0x00, 0x24, 0x18, 0x7E, 0x18, 0x24, 0x00, 0x00}, // '*'
    {0x00, 0x18, 0x18, 0x7E, 0x18, 0x18, 0x00, 0x00}, // '+'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x30}, // ','
    {0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x00}, // '-'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00}, // '.'
    {0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x00, 0x00}, // '/'
    {0x3C, 0x66, 0x6E, 0x76, 0x66, 0x66, 0x3C, 0x00}, // '0'
    {0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00}, // '1'
    {0x3C, 0x66, 0x06, 0x1C, 0x30, 0x60, 0x7E, 0x00}, // '2'
    {0x3C, 0x66, 0x06, 0x1C, 0x06, 0x66, 0x3C, 0x00}, // '3'
    {0x0C, 0x1C, 0x3C, 0x6C, 0x7E, 0x0C, 0x0C, 0x00}, // '4'
    {0x7E, 0x60, 0x7C, 0x06, 0x06, 0x66, 0x3C, 0x00}, // '5'
    {0x3C, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x3C, 0x00}, // '6'
    {0x7E, 0x06, 0x0C, 0x18, 0x18, 0x18, 0x18, 0x00}, // '7'
    {0x3C, 0x66, 0x66, 0x3C, 0x66, 0x66, 0x3C, 0x00}, // '8'
    {0x3C, 0x66, 0x66, 0x3E, 0x06, 0x0C, 0x38, 0x00}, // '9'
    {0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00}, // ':'
    {0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x30, 0x00}, // ';'
    {0x06, 0x0C, 0x18, 0x30, 0x18, 0x0C, 0x06, 0x00}, // '<'
    {0x00, 0x00, 0x7E, 0x00, 0x7E, 0x00, 0x00, 0x00}, // '='
    {0x60, 0x30, 0x18, 0x0C, 0x18, 0x30, 0x60, 0x00}, // '>'
    {0x3C, 0x66, 0x06, 0x1C, 0x18, 0x00, 0x18, 0x00}, // '?'
    {0x3C, 0x66, 0x6E, 0x6A, 0x6E, 0x60, 0x3C, 0x00}, // '@'
    {0x18, 0x3C, 0x66, 0x66, 0x7E, 0x66, 0x66, 0x00}, // 'A'
    {0x7C, 0x66, 0x66, 0x7C, 0x66, 0x66, 0x7C, 0x00}, // 'B'
    {0x3C, 0x66, 0x60, 0x60, 0x60, 0x66, 0x3C, 0x00}, // 'C'
    {0x78, 0x6C, 0x66, 0x66, 0x66, 0x6C, 0x78, 0x00}, // 'D'
    {0x7E, 0x60, 0x60, 0x7C, 0x60, 0x60, 0x7E, 0x00}, // 'E'
    {0x7E, 0x60, 0x60, 0x7C, 0x60, 0x60, 0x60, 0x00}, // 'F'
    {0x3C, 0x66, 0x60, 0x6E, 0x66, 0x66, 0x3E, 0x00}, // 'G'
    {0x66, 0x66, 0x66, 0x7E, 0x66, 0x66, 0x66, 0x00}, // 'H'
    {0x3C, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3C, 0x00}, // 'I'
    {0x1E, 0x0C, 0x0C, 0x0C, 0x6C, 0x6C, 0x38, 0x00}, // 'J'
    {0x66, 0x6C, 0x78, 0x70, 0x78, 0x6C, 0x66, 0x00}, // 'K'
    {0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x7E, 0x00}, // 'L'
    {0x63, 0x77, 0x7F, 0x6B, 0x63, 0x63, 0x63, 0x00}, // 'M'
    {0x66, 0x76, 0x7E, 0x7E, 0x6E, 0x66, 0x66, 0x00}, // 'N'
    {0x3C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00}, // 'O'
    {0x7C, 0x66, 0x66, 0x7C, 0x60, 0x60, 0x60, 0x00}, // 'P'
    {0x3C, 0x66, 0x66, 0x66, 0x6A, 0x6C, 0x36, 0x00}, // 'Q'
    {0x7C, 0x66, 0x66, 0x7C, 0x6C, 0x66, 0x66, 0x00}, // 'R'
    {0x3C, 0x66, 0x60, 0x3C, 0x06, 0x66, 0x3C, 0x00}, // 'S'
    {0x7E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00}, // 'T'
    {0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00}, // 'U'
    {0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x18, 0x00}, // 'V'
    {0x63, 0x63, 0x63, 0x6B, 0x7F, 0x77, 0x63, 0x00}, // 'W'
    {0x66, 0x66, 0x3C, 0x18, 0x3C, 0x66, 0x66, 0x00}, // 'X'
    {0x66, 0x66, 0x66, 0x3C, 0x18, 0x18, 0x18, 0x00}, // 'Y'
    {0x7E, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x7E, 0x00}, // 'Z'
    {0x3C, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3C, 0x00}, // '['
    {0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x00, 0x00}, // '\\'
    {0x3C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x3C, 0x00}, // ']'
    {0x18, 0x3C, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00}, // '^'
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E, 0x00}, // '_'
    {0x30, 0x18, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00}, // '`'
    {0x00, 0x00, 0x3C, 0x06, 0x3E, 0x66, 0x3E, 0x00}, // 'a'
    {0x60, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x7C, 0x00}, // 'b'
    {0x00, 0x00, 0x3C, 0x60, 0x60, 0x60, 0x3C, 0x00}, // 'c'
    {0x06, 0x06, 0x3E, 0x66, 0x66, 0x66, 0x3E, 0x00}, // 'd'
    {0x00, 0x00, 0x3C, 0x66, 0x7E, 0x60, 0x3C, 0x00}, // 'e'
    {0x1C, 0x30, 0x7C, 0x30, 0x30, 0x30, 0x30, 0x00}, // 'f'
    {0x00, 0x00, 0x3E, 0x66, 0x66, 0x3E, 0x06, 0x3C}, // 'g'
    {0x60, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x00}, // 'h'
    {0x18, 0x00, 0x38, 0x18, 0x18, 0x18, 0x3C, 0x00}, // 'i'
    {0x0C, 0x00, 0x1C, 0x0C, 0x0C, 0x0C, 0x6C, 0x38}, // 'j'
    {0x60, 0x60, 0x66, 0x6C, 0x78, 0x6C, 0x66, 0x00}, // 'k'
    {0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3C, 0x00}, // 'l'
    {0x00, 0x00, 0x66, 0x7F, 0x6B, 0x63, 0x63, 0x00}, // 'm'
    {0x00, 0x00, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x00}, // 'n'
    {0x00, 0x00, 0x3C, 0x66, 0x66, 0x66, 0x3C, 0x00}, // 'o'
    {0x00, 0x00, 0x7C, 0x66, 0x66, 0x7C, 0x60, 0x60}, // 'p'
    {0x00, 0x00, 0x3E, 0x66, 0x66, 0x3E, 0x06, 0x06}, // 'q'
    {0x00, 0x00, 0x7C, 0x66, 0x60, 0x60, 0x60, 0x00}, // 'r'
    {0x00, 0x00, 0x3E, 0x60, 0x3C, 0x06, 0x7C, 0x00}, // 's'
    {0x30, 0x30, 0x7C, 0x30, 0x30, 0x34, 0x18, 0x00}, // 't'
    {0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x3E, 0x00}, // 'u'
    {0x00, 0x00, 0x66, 0x66, 0x66, 0x3C, 0x18, 0x00}, // 'v'
    {0x00, 0x00, 0x63, 0x63, 0x6B, 0x7F, 0x36, 0x00}, // 'w'
    {0x00, 0x00, 0x66, 0x3C, 0x18, 0x3C, 0x66, 0x00}, // 'x'
    {0x00, 0x00, 0x66, 0x66, 0x66, 0x3E, 0x06, 0x3C}, // 'y'
    {0x00, 0x00, 0x7E, 0x0C, 0x18, 0x30, 0x7E, 0x00}, // 'z'
    {0x0E, 0x18, 0x18, 0x70, 0x18, 0x18, 0x0E, 0x00}, // '{'
    {0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00}, // '|'
    {0x70, 0x18, 0x18, 0x0E, 0x18, 0x18, 0x70, 0x00}, // '}'
    {0x32, 0x4C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, // '~'
    {0x7E, 0x42, 0x42, 0x42, 0x42, 0x42, 0x7E, 0x00}, // 0x7F fallback box
}};

std::vector<uint8_t> build_bitmap_font_atlas() {
    std::vector<uint8_t> rgba(static_cast<size_t>(kAtlasWidth * kAtlasHeight * 4), 0u);
    for (size_t g = 0; g < kAsciiFont8x8.size(); ++g) {
        const int32_t col = static_cast<int32_t>(g % static_cast<size_t>(kAtlasCols));
        const int32_t row = static_cast<int32_t>(g / static_cast<size_t>(kAtlasCols));
        for (int32_t y = 0; y < kGlyphCellPx; ++y) {
            const uint8_t bits = kAsciiFont8x8[g][static_cast<size_t>(y)];
            for (int32_t x = 0; x < kGlyphCellPx; ++x) {
                if ((bits & (0x80u >> x)) != 0u) {
                    const int32_t px = col * kGlyphCellPx + x;
                    const int32_t py = row * kGlyphCellPx + y;
                    const size_t offset = static_cast<size_t>((py * kAtlasWidth + px) * 4);
                    rgba[offset + 0] = 255u;
                    rgba[offset + 1] = 255u;
                    rgba[offset + 2] = 255u;
                    rgba[offset + 3] = 255u;
                }
            }
        }
    }
    return rgba;
}

/** @brief Decodes one UTF-8 codepoint from `str` starting at `pos`, advancing `pos`. */
uint32_t next_utf8_codepoint(Rml::StringView str, size_t& pos) noexcept {
    const size_t len = str.size();
    const char* data = str.begin();
    if (pos >= len) {
        return 0u;
    }
    const auto b0 = static_cast<uint8_t>(data[pos++]);
    if ((b0 & 0x80u) == 0u) {
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && pos < len) {
        const auto b1 = static_cast<uint8_t>(data[pos++]);
        return ((static_cast<uint32_t>(b0 & 0x1Fu) << 6u) | static_cast<uint32_t>(b1 & 0x3Fu));
    }
    if ((b0 & 0xF0u) == 0xE0u && pos + 1 < len) {
        const auto b1 = static_cast<uint8_t>(data[pos++]);
        const auto b2 = static_cast<uint8_t>(data[pos++]);
        return ((static_cast<uint32_t>(b0 & 0x0Fu) << 12u) |
                (static_cast<uint32_t>(b1 & 0x3Fu) << 6u) |
                static_cast<uint32_t>(b2 & 0x3Fu));
    }
    if ((b0 & 0xF8u) == 0xF0u && pos + 2 < len) {
        const auto b1 = static_cast<uint8_t>(data[pos++]);
        const auto b2 = static_cast<uint8_t>(data[pos++]);
        const auto b3 = static_cast<uint8_t>(data[pos++]);
        return ((static_cast<uint32_t>(b0 & 0x07u) << 18u) |
                (static_cast<uint32_t>(b1 & 0x3Fu) << 12u) |
                (static_cast<uint32_t>(b2 & 0x3Fu) << 6u) |
                static_cast<uint32_t>(b3 & 0x3Fu));
    }
    return 0xFFFDu;
}

/** @brief Lightweight header peek (PNG / BMP) to obtain dimensions without decoding pixels. */
bool peek_image_dimensions(const std::string& path, int32_t& out_w, int32_t& out_h) {
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    std::ifstream file(std::filesystem::path{u8_path}, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    uint8_t hdr[26]{};
    file.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    const std::streamsize n = file.gcount();

    // PNG: 8-byte signature + 4-byte length + "IHDR" + 4-byte BE width + 4-byte BE height.
    if (n >= 24 && hdr[0] == 0x89u && hdr[1] == 0x50u && hdr[2] == 0x4Eu && hdr[3] == 0x47u &&
        hdr[4] == 0x0Du && hdr[5] == 0x0Au && hdr[6] == 0x1Au && hdr[7] == 0x0Au &&
        hdr[12] == 'I' && hdr[13] == 'H' && hdr[14] == 'D' && hdr[15] == 'R') {
        const uint32_t w = (static_cast<uint32_t>(hdr[16]) << 24u) |
                           (static_cast<uint32_t>(hdr[17]) << 16u) |
                           (static_cast<uint32_t>(hdr[18]) << 8u) |
                           static_cast<uint32_t>(hdr[19]);
        const uint32_t h = (static_cast<uint32_t>(hdr[20]) << 24u) |
                           (static_cast<uint32_t>(hdr[21]) << 16u) |
                           (static_cast<uint32_t>(hdr[22]) << 8u) |
                           static_cast<uint32_t>(hdr[23]);
        if (w > 0u && h > 0u && w <= 16384u && h <= 16384u) {
            out_w = static_cast<int32_t>(w);
            out_h = static_cast<int32_t>(h);
            return true;
        }
    }

    // BMP: "BM" + 16 bytes + 4-byte LE width + 4-byte LE signed height.
    if (n >= 26 && hdr[0] == 'B' && hdr[1] == 'M') {
        int32_t w = 0;
        int32_t h = 0;
        std::memcpy(&w, &hdr[18], sizeof(w));
        std::memcpy(&h, &hdr[22], sizeof(h));
        if (h < 0) {
            h = -h;
        }
        if (w > 0 && h > 0 && w <= 16384 && h <= 16384) {
            out_w = w;
            out_h = h;
            return true;
        }
    }
    return false;
}

/** @brief Translates MetaInputModifier bitmask into Rml::Input::KeyModifier. */
int translate_modifiers(uint32_t meta_mods) noexcept {
    int out = 0;
    if ((meta_mods & META_MOD_SHIFT) != 0u)   out |= Rml::Input::KM_SHIFT;
    if ((meta_mods & META_MOD_CTRL) != 0u)    out |= Rml::Input::KM_CTRL;
    if ((meta_mods & META_MOD_ALT) != 0u)     out |= Rml::Input::KM_ALT;
    if ((meta_mods & META_MOD_META) != 0u)    out |= Rml::Input::KM_META;
    if ((meta_mods & META_MOD_NUMLOCK) != 0u) out |= Rml::Input::KM_NUMLOCK;
    return out;
}

/** @brief Translates canonical USB-HID MetaKeyCode into Rml::Input::KeyIdentifier. */
Rml::Input::KeyIdentifier translate_key(uint32_t code) noexcept {
    using namespace Rml::Input;
    switch (static_cast<MetaKeyCode>(code)) {
        case META_KEY_A: return KI_A;
        case META_KEY_B: return KI_B;
        case META_KEY_C: return KI_C;
        case META_KEY_D: return KI_D;
        case META_KEY_E: return KI_E;
        case META_KEY_F: return KI_F;
        case META_KEY_G: return KI_G;
        case META_KEY_H: return KI_H;
        case META_KEY_I: return KI_I;
        case META_KEY_J: return KI_J;
        case META_KEY_K: return KI_K;
        case META_KEY_L: return KI_L;
        case META_KEY_M: return KI_M;
        case META_KEY_N: return KI_N;
        case META_KEY_O: return KI_O;
        case META_KEY_P: return KI_P;
        case META_KEY_Q: return KI_Q;
        case META_KEY_R: return KI_R;
        case META_KEY_S: return KI_S;
        case META_KEY_T: return KI_T;
        case META_KEY_U: return KI_U;
        case META_KEY_V: return KI_V;
        case META_KEY_W: return KI_W;
        case META_KEY_X: return KI_X;
        case META_KEY_Y: return KI_Y;
        case META_KEY_Z: return KI_Z;
        case META_KEY_0: return KI_0;
        case META_KEY_1: return KI_1;
        case META_KEY_2: return KI_2;
        case META_KEY_3: return KI_3;
        case META_KEY_4: return KI_4;
        case META_KEY_5: return KI_5;
        case META_KEY_6: return KI_6;
        case META_KEY_7: return KI_7;
        case META_KEY_8: return KI_8;
        case META_KEY_9: return KI_9;
        case META_KEY_ENTER:       return KI_RETURN;
        case META_KEY_ESCAPE:      return KI_ESCAPE;
        case META_KEY_BACKSPACE:   return KI_BACK;
        case META_KEY_TAB:         return KI_TAB;
        case META_KEY_SPACE:       return KI_SPACE;
        case META_KEY_F1:          return KI_F1;
        case META_KEY_F2:          return KI_F2;
        case META_KEY_F3:          return KI_F3;
        case META_KEY_F4:          return KI_F4;
        case META_KEY_F5:          return KI_F5;
        case META_KEY_F6:          return KI_F6;
        case META_KEY_F7:          return KI_F7;
        case META_KEY_F8:          return KI_F8;
        case META_KEY_F9:          return KI_F9;
        case META_KEY_F10:         return KI_F10;
        case META_KEY_F11:         return KI_F11;
        case META_KEY_F12:         return KI_F12;
        case META_KEY_RIGHT:       return KI_RIGHT;
        case META_KEY_LEFT:        return KI_LEFT;
        case META_KEY_DOWN:        return KI_DOWN;
        case META_KEY_UP:          return KI_UP;
        case META_KEY_LEFT_CTRL:   return KI_LCONTROL;
        case META_KEY_LEFT_SHIFT:  return KI_LSHIFT;
        case META_KEY_LEFT_ALT:    return KI_LMENU;
        case META_KEY_LEFT_META:   return KI_LMETA;
        case META_KEY_RIGHT_CTRL:  return KI_RCONTROL;
        case META_KEY_RIGHT_SHIFT: return KI_RSHIFT;
        case META_KEY_RIGHT_ALT:   return KI_RMENU;
        case META_KEY_RIGHT_META:  return KI_RMETA;
        case META_KEY_UNKNOWN:
        default:
            return KI_UNKNOWN;
    }
}

// ---------------------------------------------------------------------------
// Process-global RmlUi interfaces (guarded by g_rml_mutex).
// ---------------------------------------------------------------------------

class MetaSystemInterface final : public Rml::SystemInterface {
public:
    double elapsed_time = 0.0;

    double GetElapsedTime() override { return elapsed_time; }

    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
        switch (type) {
            case Rml::Log::LT_ERROR:
            case Rml::Log::LT_ASSERT:
                META_LOG_ERROR("rmlui: %s", message.c_str());
                break;
            case Rml::Log::LT_WARNING:
                META_LOG_WARN("rmlui: %s", message.c_str());
                break;
            case Rml::Log::LT_ALWAYS:
            case Rml::Log::LT_INFO:
            case Rml::Log::LT_DEBUG:
            default:
                META_LOG_INFO("rmlui: %s", message.c_str());
                break;
        }
        return true; // never break into debugger in headless library
    }
};

class MetaFileInterface final : public Rml::FileInterface {
public:
    Rml::FileHandle Open(const Rml::String& path) override {
        const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
        auto* stream = new (std::nothrow) std::ifstream(std::filesystem::path{u8_path},
                                                        std::ios::binary);
        if (stream == nullptr || !stream->is_open()) {
            delete stream;
            return 0;
        }
        return reinterpret_cast<Rml::FileHandle>(stream);
    }

    void Close(Rml::FileHandle file) override {
        delete reinterpret_cast<std::ifstream*>(file);
    }

    size_t Read(void* buffer, size_t size, Rml::FileHandle file) override {
        auto* stream = reinterpret_cast<std::ifstream*>(file);
        if (stream == nullptr || buffer == nullptr || size == 0u) {
            return 0u;
        }
        stream->read(static_cast<char*>(buffer), static_cast<std::streamsize>(size));
        return static_cast<size_t>(stream->gcount());
    }

    bool Seek(Rml::FileHandle file, long offset, int origin) override {
        auto* stream = reinterpret_cast<std::ifstream*>(file);
        if (stream == nullptr) {
            return false;
        }
        stream->clear();
        std::ios::seekdir dir = std::ios::beg;
        if (origin == SEEK_CUR) dir = std::ios::cur;
        else if (origin == SEEK_END) dir = std::ios::end;
        stream->seekg(offset, dir);
        return !stream->fail();
    }

    size_t Tell(Rml::FileHandle file) override {
        auto* stream = reinterpret_cast<std::ifstream*>(file);
        if (stream == nullptr) {
            return 0u;
        }
        const std::streampos pos = stream->tellg();
        return pos >= 0 ? static_cast<size_t>(pos) : 0u;
    }
};

class HeadlessFontEngine final : public Rml::FontEngineInterface {
public:
    HeadlessFontEngine() : atlas_rgba_(build_bitmap_font_atlas()) {
        init_atlas_source_();
    }

    void Initialize() override {
        if (atlas_rgba_.empty()) {
            atlas_rgba_ = build_bitmap_font_atlas();
        }
        init_atlas_source_();
    }

    void Shutdown() override {
        atlas_source_ = Rml::CallbackTextureSource{};
        metrics_by_size_.clear();
        loaded_faces_.clear();
    }

    bool LoadFontFace(const Rml::String& file_name, int /*face_index*/, bool /*fallback_face*/,
                      Rml::Style::FontWeight /*weight*/) override {
        if (file_name.empty()) {
            return false;
        }
        loaded_faces_.push_back(file_name);
        return true;
    }

    bool LoadFontFace(Rml::Span<const Rml::byte> /*data*/, int /*face_index*/,
                      const Rml::String& family, Rml::Style::FontStyle /*style*/,
                      Rml::Style::FontWeight /*weight*/, bool /*fallback_face*/) override {
        loaded_faces_.push_back(family);
        return true;
    }

    Rml::FontFaceHandle GetFontFaceHandle(const Rml::String& /*family*/,
                                          Rml::Style::FontStyle /*style*/,
                                          Rml::Style::FontWeight /*weight*/, int size) override {
        const int clamped = std::clamp(size > 0 ? size : 16, 4, 256);
        ensure_metrics_(clamped);
        // Handle encodes the pixel size directly (non-zero).
        return static_cast<Rml::FontFaceHandle>(static_cast<uintptr_t>(clamped));
    }

    Rml::FontEffectsHandle PrepareFontEffects(Rml::FontFaceHandle /*handle*/,
                                              const Rml::FontEffectList& /*font_effects*/) override {
        return 0;
    }

    const Rml::FontMetrics& GetFontMetrics(Rml::FontFaceHandle handle) override {
        const int px = std::clamp(static_cast<int>(handle), 4, 256);
        return ensure_metrics_(px);
    }

    int GetStringWidth(Rml::FontFaceHandle handle, Rml::StringView string,
                       const Rml::TextShapingContext& text_shaping_context,
                       Rml::Character /*prior_character*/) override {
        const int px = std::clamp(static_cast<int>(handle), 4, 256);
        const float advance = glyph_advance_(px, text_shaping_context.letter_spacing);
        float width = 0.0f;
        size_t pos = 0;
        while (pos < string.size()) {
            const uint32_t cp = next_utf8_codepoint(string, pos);
            if (cp == 0u || cp == '\r' || cp == '\n') {
                continue;
            }
            width += advance;
        }
        return static_cast<int>(std::lround(width));
    }

    int GenerateString(Rml::RenderManager& render_manager, Rml::FontFaceHandle face_handle,
                       Rml::FontEffectsHandle /*font_effects_handle*/, Rml::StringView string,
                       Rml::Vector2f position, Rml::ColourbPremultiplied colour, float /*opacity*/,
                       const Rml::TextShapingContext& text_shaping_context,
                       Rml::TexturedMeshList& mesh_list) override {
        const int px = std::clamp(static_cast<int>(face_handle), 4, 256);
        const Rml::FontMetrics& metrics = ensure_metrics_(px);
        const float advance = glyph_advance_(px, text_shaping_context.letter_spacing);
        const float glyph_w = std::max(1.0f, std::round(static_cast<float>(px) * 0.6f));
        const float glyph_h = metrics.ascent + metrics.descent;
        const float top_y = position.y - metrics.ascent;

        Rml::TexturedMesh out_mesh;
        out_mesh.texture = atlas_source_.GetTexture(render_manager);

        float cursor_x = position.x;
        size_t pos = 0;
        while (pos < string.size()) {
            const uint32_t cp = next_utf8_codepoint(string, pos);
            if (cp == 0u || cp == '\r' || cp == '\n') {
                continue;
            }
            if (cp != ' ' && cp != '\t') {
                const uint32_t idx = (cp >= 0x20u && cp <= 0x7Eu) ? (cp - 0x20u) : 95u;
                const int32_t col = static_cast<int32_t>(idx % static_cast<uint32_t>(kAtlasCols));
                const int32_t row = static_cast<int32_t>(idx / static_cast<uint32_t>(kAtlasCols));
                const Rml::Vector2f uv0{
                    static_cast<float>(col * kGlyphCellPx) / static_cast<float>(kAtlasWidth),
                    static_cast<float>(row * kGlyphCellPx) / static_cast<float>(kAtlasHeight),
                };
                const Rml::Vector2f uv1{
                    static_cast<float>((col + 1) * kGlyphCellPx) / static_cast<float>(kAtlasWidth),
                    static_cast<float>((row + 1) * kGlyphCellPx) / static_cast<float>(kAtlasHeight),
                };
                Rml::MeshUtilities::GenerateQuad(out_mesh.mesh, Rml::Vector2f{cursor_x, top_y},
                                                 Rml::Vector2f{glyph_w, glyph_h}, colour, uv0, uv1);
            }
            cursor_x += advance;
        }

        if (!out_mesh.mesh.indices.empty()) {
            mesh_list.push_back(std::move(out_mesh));
        }
        return static_cast<int>(std::lround(cursor_x - position.x));
    }

    int GetVersion(Rml::FontFaceHandle /*handle*/) override { return version_; }

    void ReleaseFontResources() override {
        // Release all per-RenderManager CallbackTexture references before any
        // RenderManager is destroyed, then re-arm the source for active engines.
        init_atlas_source_();
        ++version_;
    }

    void reset_callback_textures() {
        init_atlas_source_();
        ++version_;
    }

private:
    static float glyph_advance_(int px, float letter_spacing) noexcept {
        return std::max(1.0f, std::round(static_cast<float>(px) * 0.6f)) + letter_spacing;
    }

    void init_atlas_source_() {
        atlas_source_ = Rml::CallbackTextureSource(
            [this](const Rml::CallbackTextureInterface& iface) -> bool {
                return iface.GenerateTexture(
                    Rml::Span<const Rml::byte>(atlas_rgba_.data(), atlas_rgba_.size()),
                    Rml::Vector2i{kAtlasWidth, kAtlasHeight});
            });
    }

    const Rml::FontMetrics& ensure_metrics_(int px) {
        auto it = metrics_by_size_.find(px);
        if (it != metrics_by_size_.end()) {
            return it->second;
        }
        Rml::FontMetrics m{};
        m.size = px;
        m.ascent = std::max(1.0f, std::round(static_cast<float>(px) * 0.8f));
        m.descent = std::max(1.0f, std::round(static_cast<float>(px) * 0.2f));
        m.line_spacing = std::max(1.0f, std::round(static_cast<float>(px) * 1.2f));
        m.x_height = std::max(1.0f, std::round(static_cast<float>(px) * 0.55f));
        m.underline_position = std::max(1.0f, std::round(static_cast<float>(px) * 0.15f));
        m.underline_thickness = std::max(1.0f, std::round(static_cast<float>(px) * 0.08f));
        m.has_ellipsis = true;
        return metrics_by_size_.emplace(px, m).first->second;
    }

    std::vector<uint8_t>                  atlas_rgba_;
    Rml::CallbackTextureSource            atlas_source_;
    std::unordered_map<int, Rml::FontMetrics> metrics_by_size_;
    std::vector<Rml::String>              loaded_faces_;
    int                                   version_{1};
};

// Process-wide RmlUi lifecycle state.
std::mutex                           g_rml_mutex;
uint32_t                             g_rml_ref_count = 0u;
uint64_t                             g_next_context_id = 1u;
std::unique_ptr<MetaSystemInterface> g_system_interface;
std::unique_ptr<MetaFileInterface>   g_file_interface;
std::unique_ptr<HeadlessFontEngine>  g_font_engine;

// ---------------------------------------------------------------------------
// Per-engine custom Rml::RenderInterface writing directly into FrameBuffer.
// ---------------------------------------------------------------------------

class MetaRenderInterface final : public Rml::RenderInterface {
public:
    struct RegisteredTextureMeta {
        uint32_t asset_id = 0;
        int32_t  width = 0;
        int32_t  height = 0;
    };

    struct CompiledGeom {
        std::vector<Rml::Vertex> vertices;
        std::vector<uint32_t>    indices;
    };

    void set_asset_callbacks(UiAssetRegisterCallback on_reg, UiAssetUnregisterCallback on_unreg) {
        on_asset_register_ = std::move(on_reg);
        on_asset_unregister_ = std::move(on_unreg);
    }

    void register_texture_metadata(const std::string& uri, uint32_t asset_id,
                                   int32_t width, int32_t height) {
        if (uri.empty() || asset_id == 0u || width <= 0 || height <= 0) {
            return;
        }
        registered_meta_[uri] = RegisteredTextureMeta{asset_id, width, height};
    }

    void begin_frame(std::vector<MetaUIVertex>& vertices,
                     std::vector<uint32_t>& indices,
                     std::vector<MetaUIDrawCommand>& commands) noexcept {
        out_vertices_ = &vertices;
        out_indices_ = &indices;
        out_commands_ = &commands;
        scissor_enabled_ = false;
        scissor_x_ = 0;
        scissor_y_ = 0;
        scissor_w_ = -1;
        scissor_h_ = -1;
        has_transform_ = false;
    }

    void end_frame() noexcept {
        out_vertices_ = nullptr;
        out_indices_ = nullptr;
        out_commands_ = nullptr;
    }

    bool get_generated_texture(uint32_t texture_id, UiTextureData& out) const {
        const auto it = generated_textures_.find(texture_id);
        if (it == generated_textures_.end()) {
            return false;
        }
        out = it->second;
        return true;
    }

    uint32_t generated_texture_count() const noexcept {
        return static_cast<uint32_t>(generated_textures_.size());
    }

    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices,
                                                Rml::Span<const int> indices) override {
        if (vertices.empty() || indices.empty()) {
            return 0;
        }
        CompiledGeom geom;
        geom.vertices.assign(vertices.begin(), vertices.end());
        geom.indices.reserve(indices.size());
        for (int idx : indices) {
            if (idx < 0 || static_cast<size_t>(idx) >= geom.vertices.size()) {
                return 0;
            }
            geom.indices.push_back(static_cast<uint32_t>(idx));
        }
        const Rml::CompiledGeometryHandle handle = next_geom_handle_++;
        compiled_geom_.emplace(handle, std::move(geom));
        return handle;
    }

    void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation,
                        Rml::TextureHandle texture) override {
        if (out_vertices_ == nullptr || out_indices_ == nullptr || out_commands_ == nullptr) {
            return;
        }
        const auto it = compiled_geom_.find(geometry);
        if (it == compiled_geom_.end() || it->second.indices.empty()) {
            return;
        }
        const CompiledGeom& geom = it->second;
        const uint32_t base_vertex = static_cast<uint32_t>(out_vertices_->size());
        const uint32_t index_offset = static_cast<uint32_t>(out_indices_->size());
        const uint32_t index_count = static_cast<uint32_t>(geom.indices.size());

        out_vertices_->reserve(out_vertices_->size() + geom.vertices.size());
        for (const Rml::Vertex& v : geom.vertices) {
            float x = v.position.x + translation.x;
            float y = v.position.y + translation.y;
            if (has_transform_) {
                const Rml::Vector4f p = transform_ * Rml::Vector4f{x, y, 0.0f, 1.0f};
                x = p.x;
                y = p.y;
            }
            const uint32_t rgba =
                (static_cast<uint32_t>(v.colour.red)   << 0u)  |
                (static_cast<uint32_t>(v.colour.green) << 8u)  |
                (static_cast<uint32_t>(v.colour.blue)  << 16u) |
                (static_cast<uint32_t>(v.colour.alpha) << 24u);

            out_vertices_->push_back(MetaUIVertex{x, y, rgba, v.tex_coord.x, v.tex_coord.y});
        }

        out_indices_->reserve(out_indices_->size() + geom.indices.size());
        for (const uint32_t idx : geom.indices) {
            out_indices_->push_back(base_vertex + idx);
        }

        const uint32_t tex_id = static_cast<uint32_t>(texture);
        const int32_t sx = scissor_enabled_ ? scissor_x_ : 0;
        const int32_t sy = scissor_enabled_ ? scissor_y_ : 0;
        const int32_t sw = scissor_enabled_ ? scissor_w_ : -1;
        const int32_t sh = scissor_enabled_ ? scissor_h_ : -1;

        // Coalesce adjacent draw calls sharing identical texture & scissor state.
        if (!out_commands_->empty()) {
            MetaUIDrawCommand& prev = out_commands_->back();
            if (prev.texture_id == tex_id &&
                prev.scissor_x == sx && prev.scissor_y == sy &&
                prev.scissor_w == sw && prev.scissor_h == sh &&
                prev.index_offset + prev.index_count == index_offset) {
                prev.index_count += index_count;
                return;
            }
        }
        out_commands_->push_back(MetaUIDrawCommand{
            index_offset,
            index_count,
            tex_id,
            sx,
            sy,
            sw,
            sh,
        });
    }

    void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override {
        compiled_geom_.erase(geometry);
    }

    Rml::TextureHandle LoadTexture(Rml::Vector2i& texture_dimensions,
                                   const Rml::String& source) override {
        // 1) Check explicitly pre-registered texture metadata first (zero disk I/O).
        const auto meta_it = registered_meta_.find(source);
        if (meta_it != registered_meta_.end()) {
            texture_dimensions = Rml::Vector2i{meta_it->second.width, meta_it->second.height};
            const uint32_t id = meta_it->second.asset_id;
            external_textures_.emplace(id, source);
            if (on_asset_register_) {
                on_asset_register_(id, source);
            }
            return static_cast<Rml::TextureHandle>(id);
        }

        // 2) Lightweight header peek on disk (PNG / BMP) to stay non-blocking.
        int32_t w = 0;
        int32_t h = 0;
        if (!peek_image_dimensions(source, w, h)) {
            return 0;
        }
        texture_dimensions = Rml::Vector2i{w, h};
        const uint32_t id = next_external_texture_id_++;
        external_textures_.emplace(id, source);
        if (on_asset_register_) {
            on_asset_register_(id, source);
        }
        return static_cast<Rml::TextureHandle>(id);
    }

    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source,
                                       Rml::Vector2i source_dimensions) override {
        if (source.empty() || source_dimensions.x <= 0 || source_dimensions.y <= 0) {
            return 0;
        }
        const uint32_t id = next_generated_texture_id_++;
        UiTextureData data;
        data.width = static_cast<uint32_t>(source_dimensions.x);
        data.height = static_cast<uint32_t>(source_dimensions.y);
        data.rgba_premultiplied.assign(source.begin(), source.end());
        generated_textures_.emplace(id, std::move(data));
        return static_cast<Rml::TextureHandle>(id);
    }

    void ReleaseTexture(Rml::TextureHandle texture) override {
        const uint32_t id = static_cast<uint32_t>(texture);
        if (generated_textures_.erase(id) > 0u) {
            return;
        }
        if (external_textures_.erase(id) > 0u && on_asset_unregister_) {
            on_asset_unregister_(id);
        }
    }

    void EnableScissorRegion(bool enable) override {
        scissor_enabled_ = enable;
    }

    void SetScissorRegion(Rml::Rectanglei region) override {
        scissor_x_ = region.Left();
        scissor_y_ = region.Top();
        scissor_w_ = std::max(0, region.Width());
        scissor_h_ = std::max(0, region.Height());
    }

    void SetTransform(const Rml::Matrix4f* transform) override {
        if (transform != nullptr) {
            has_transform_ = true;
            transform_ = *transform;
        } else {
            has_transform_ = false;
        }
    }

private:
    std::vector<MetaUIVertex>*      out_vertices_{nullptr};
    std::vector<uint32_t>*          out_indices_{nullptr};
    std::vector<MetaUIDrawCommand>* out_commands_{nullptr};

    bool          scissor_enabled_{false};
    int32_t       scissor_x_{0};
    int32_t       scissor_y_{0};
    int32_t       scissor_w_{-1};
    int32_t       scissor_h_{-1};
    bool          has_transform_{false};
    Rml::Matrix4f transform_{Rml::Matrix4f::Identity()};

    Rml::CompiledGeometryHandle                                next_geom_handle_{1};
    std::unordered_map<Rml::CompiledGeometryHandle, CompiledGeom> compiled_geom_;

    // Generated textures (e.g. font atlas) start at 0x80000001u; auto external
    // image textures start at 0x40000001u so neither collides with user asset IDs.
    uint32_t next_generated_texture_id_{0x80000001u};
    uint32_t next_external_texture_id_{0x40000001u};

    std::unordered_map<uint32_t, UiTextureData>         generated_textures_;
    std::unordered_map<uint32_t, std::string>           external_textures_;
    std::unordered_map<std::string, RegisteredTextureMeta> registered_meta_;

    UiAssetRegisterCallback   on_asset_register_;
    UiAssetUnregisterCallback on_asset_unregister_;
};

// Event listener bridging RmlUi DOM events into a deferred callback queue
// (flushed after g_rml_mutex is released so callbacks can safely call UiSystem).
class DeferredEventListener final : public Rml::EventListener {
public:
    using Queue = std::vector<std::pair<std::string, std::string>>;

    DeferredEventListener(Queue& queue, std::string element_id)
        : queue_(queue), element_id_(std::move(element_id)) {}

    void ProcessEvent(Rml::Event& event) override {
        queue_.emplace_back(event.GetType(), element_id_);
    }

private:
    Queue&      queue_;
    std::string element_id_;
};

} // namespace

struct UiSystem::Impl {
    struct BoundListener {
        Rml::Element*                        element = nullptr;
        std::string                          event_type;
        std::unique_ptr<DeferredEventListener> listener;
    };

    std::unique_ptr<MetaRenderInterface> render_interface;
    Rml::Context*                        context{nullptr};
    std::string                          context_name;

    int32_t viewport_w{1280};
    int32_t viewport_h{720};
    float   dp_ratio{1.0f};
    double  elapsed_time{0.0};

    std::vector<BoundListener>                      listeners;
    DeferredEventListener::Queue                    pending_events;
    UiEventCallback                                 event_callback;
    UiStats                                         stats{};

    Impl(int32_t width, int32_t height, float dp)
        : viewport_w(std::max(1, width)),
          viewport_h(std::max(1, height)),
          dp_ratio((std::isfinite(dp) && dp > 0.0f) ? dp : 1.0f) {
        std::lock_guard<std::mutex> lock(g_rml_mutex);
        if (g_rml_ref_count == 0u) {
            g_system_interface = std::make_unique<MetaSystemInterface>();
            g_file_interface = std::make_unique<MetaFileInterface>();
            g_font_engine = std::make_unique<HeadlessFontEngine>();
            Rml::SetSystemInterface(g_system_interface.get());
            Rml::SetFileInterface(g_file_interface.get());
            Rml::SetFontEngineInterface(g_font_engine.get());
            if (!Rml::Initialise()) {
                META_LOG_ERROR("rmlui: Rml::Initialise() failed");
                g_font_engine.reset();
                g_file_interface.reset();
                g_system_interface.reset();
                return;
            }
        }
        ++g_rml_ref_count;

        render_interface = std::make_unique<MetaRenderInterface>();
        context_name = "meta_ui_" + std::to_string(g_next_context_id++);
        context = Rml::CreateContext(context_name, Rml::Vector2i{viewport_w, viewport_h},
                                     render_interface.get());
        if (context == nullptr) {
            META_LOG_ERROR("rmlui: Rml::CreateContext('%s') failed", context_name.c_str());
        } else {
            context->SetDensityIndependentPixelRatio(dp_ratio);
            context->SetDefaultScrollBehavior(Rml::ScrollBehavior::Instant, 1.0f);
        }
    }

    ~Impl() {
        std::lock_guard<std::mutex> lock(g_rml_mutex);
        detach_all_listeners_locked();
        if (context != nullptr) {
            context->UnloadAllDocuments();
            Rml::RemoveContext(context_name);
            context = nullptr;
        }
        // Release callback textures and unused render managers BEFORE destroying
        // this context's RenderInterface (required by Rml::CreateContext contract).
        if (g_font_engine) {
            g_font_engine->reset_callback_textures();
        }
        Rml::ReleaseRenderManagers();
        render_interface.reset();

        if (g_rml_ref_count > 0u) {
            --g_rml_ref_count;
            if (g_rml_ref_count == 0u) {
                Rml::Shutdown();
                g_font_engine.reset();
                g_file_interface.reset();
                g_system_interface.reset();
            }
        }
    }

    void detach_all_listeners_locked() {
        for (BoundListener& b : listeners) {
            if (b.element != nullptr && b.listener) {
                b.element->RemoveEventListener(b.event_type, b.listener.get());
            }
        }
        listeners.clear();
    }

    Rml::Element* find_element_locked(const std::string& element_id) const {
        if (context == nullptr || element_id.empty()) {
            return nullptr;
        }
        const int num_docs = context->GetNumDocuments();
        for (int i = 0; i < num_docs; ++i) {
            if (Rml::ElementDocument* doc = context->GetDocument(i)) {
                if (Rml::Element* el = doc->GetElementById(element_id)) {
                    return el;
                }
            }
        }
        return nullptr;
    }

    void flush_pending_events(DeferredEventListener::Queue& local_events, UiEventCallback& cb_copy) {
        for (const auto& [ev_type, el_id] : local_events) {
            if (cb_copy) {
                cb_copy(ev_type, el_id);
            }
        }
    }
};

UiSystem::UiSystem(int32_t width, int32_t height, float dp_ratio)
    : impl_(std::make_unique<Impl>(width, height, dp_ratio)) {}

UiSystem::~UiSystem() = default;

void UiSystem::set_viewport(int32_t width, int32_t height, float dp_ratio) {
    if (width <= 0 || height <= 0 || !std::isfinite(dp_ratio) || !(dp_ratio > 0.0f)) {
        META_LOG_WARN("ui: rejected invalid viewport (%d x %d, dp=%f)", width, height,
                      static_cast<double>(dp_ratio));
        return;
    }
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    impl_->viewport_w = width;
    impl_->viewport_h = height;
    impl_->dp_ratio = dp_ratio;
    if (impl_->context != nullptr) {
        impl_->context->SetDimensions(Rml::Vector2i{width, height});
        impl_->context->SetDensityIndependentPixelRatio(dp_ratio);
    }
}

void UiSystem::get_viewport(int32_t& width, int32_t& height, float& dp_ratio) const noexcept {
    width = impl_->viewport_w;
    height = impl_->viewport_h;
    dp_ratio = impl_->dp_ratio;
}

void UiSystem::set_asset_callbacks(UiAssetRegisterCallback on_register,
                                   UiAssetUnregisterCallback on_unregister) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    if (impl_->render_interface) {
        impl_->render_interface->set_asset_callbacks(std::move(on_register),
                                                     std::move(on_unregister));
    }
}

void UiSystem::register_texture_metadata(const std::string& uri, uint32_t asset_id,
                                         int32_t width, int32_t height) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    if (impl_->render_interface) {
        impl_->render_interface->register_texture_metadata(uri, asset_id, width, height);
    }
}

bool UiSystem::load_font_face(const std::string& path, bool fallback) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    if (impl_->context == nullptr) {
        return false;
    }
    return Rml::LoadFontFace(path, fallback);
}

bool UiSystem::load_document_file(const std::string& path, bool show) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    if (impl_->context == nullptr || path.empty()) {
        return false;
    }
    g_system_interface->elapsed_time = impl_->elapsed_time;
    Rml::ElementDocument* doc = impl_->context->LoadDocument(path);
    if (doc == nullptr) {
        META_LOG_ERROR("ui: failed to load RML document '%s'", path.c_str());
        return false;
    }
    if (show) {
        doc->Show();
    }
    impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
    return true;
}

bool UiSystem::load_document_rml(const std::string& rml, const std::string& source_url,
                                 bool show) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    if (impl_->context == nullptr || rml.empty()) {
        return false;
    }
    g_system_interface->elapsed_time = impl_->elapsed_time;
    Rml::ElementDocument* doc = impl_->context->LoadDocumentFromMemory(rml, source_url);
    if (doc == nullptr) {
        META_LOG_ERROR("ui: failed to parse RML document '%s'", source_url.c_str());
        return false;
    }
    if (show) {
        doc->Show();
    }
    impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
    return true;
}

void UiSystem::unload_all_documents() {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    impl_->detach_all_listeners_locked();
    if (impl_->context != nullptr) {
        impl_->context->UnloadAllDocuments();
        impl_->context->Update();
        impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
    }
}

bool UiSystem::set_element_text(const std::string& element_id, const std::string& rml_or_text) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    el->SetInnerRML(rml_or_text);
    return true;
}

std::string UiSystem::get_element_text(const std::string& element_id) const {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return {};
    }
    return el->GetInnerRML();
}

std::string UiSystem::get_input_value(const std::string& element_id) const {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return {};
    }
    if (const auto* fc = dynamic_cast<const Rml::ElementFormControl*>(el)) {
        return fc->GetValue();
    }
    return el->GetAttribute<Rml::String>("value", "");
}

bool UiSystem::set_element_property(const std::string& element_id, const std::string& property,
                                    const std::string& value) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    return el->SetProperty(property, value);
}

bool UiSystem::get_element_scroll(const std::string& element_id,
                                  float& out_scroll_left, float& out_scroll_top) const {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    out_scroll_left = el->GetScrollLeft();
    out_scroll_top = el->GetScrollTop();
    return true;
}

void UiSystem::set_event_callback(UiEventCallback cb) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    impl_->event_callback = std::move(cb);
}

bool UiSystem::bind_event(const std::string& element_id, const std::string& event_type) {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr || event_type.empty()) {
        return false;
    }
    auto listener = std::make_unique<DeferredEventListener>(impl_->pending_events, element_id);
    el->AddEventListener(event_type, listener.get());
    impl_->listeners.push_back(Impl::BoundListener{el, event_type, std::move(listener)});
    return true;
}

void UiSystem::process_inputs(const std::vector<MetaInputEvent>& events) {
    if (events.empty()) {
        return;
    }

    DeferredEventListener::Queue local_events;
    UiEventCallback cb_copy;
    {
        std::lock_guard<std::mutex> lock(g_rml_mutex);
        if (impl_->context == nullptr) {
            return;
        }
        g_system_interface->elapsed_time = impl_->elapsed_time;

        for (const MetaInputEvent& ev : events) {
            const int mods = translate_modifiers(ev.modifiers);
            switch (static_cast<MetaInputDeviceType>(ev.device_type)) {
                case META_INPUT_KEYBOARD: {
                    const Rml::Input::KeyIdentifier ki = translate_key(ev.code);
                    if (ev.action == META_INPUT_ACTION_PRESS ||
                        ev.action == META_INPUT_ACTION_REPEAT) {
                        impl_->context->ProcessKeyDown(ki, mods);
                        ++impl_->stats.events_processed;
                    } else if (ev.action == META_INPUT_ACTION_RELEASE) {
                        impl_->context->ProcessKeyUp(ki, mods);
                        ++impl_->stats.events_processed;
                    }
                    break;
                }
                case META_INPUT_MOUSE: {
                    if (ev.action == META_INPUT_ACTION_MOVE) {
                        if (std::isfinite(ev.analog_x) && std::isfinite(ev.analog_y)) {
                            impl_->context->ProcessMouseMove(
                                static_cast<int>(std::lround(ev.analog_x)),
                                static_cast<int>(std::lround(ev.analog_y)), mods);
                            ++impl_->stats.events_processed;
                        }
                    } else if (ev.action == META_INPUT_ACTION_PRESS) {
                        impl_->context->ProcessMouseButtonDown(static_cast<int>(ev.code), mods);
                        ++impl_->stats.events_processed;
                    } else if (ev.action == META_INPUT_ACTION_RELEASE) {
                        impl_->context->ProcessMouseButtonUp(static_cast<int>(ev.code), mods);
                        ++impl_->stats.events_processed;
                    } else if (ev.action == META_INPUT_ACTION_SCROLL) {
                        if (std::isfinite(ev.analog_x) && std::isfinite(ev.analog_y)) {
                            impl_->context->ProcessMouseWheel(
                                Rml::Vector2f{ev.analog_x, ev.analog_y}, mods);
                            ++impl_->stats.events_processed;
                        }
                    }
                    break;
                }
                case META_INPUT_TOUCH: {
                    if (std::isfinite(ev.analog_x) && std::isfinite(ev.analog_y)) {
                        Rml::TouchList touches;
                        touches.push_back(Rml::Touch{
                            static_cast<Rml::TouchId>(ev.device_instance_id),
                            Rml::Vector2f{ev.analog_x, ev.analog_y},
                        });
                        if (ev.action == META_INPUT_ACTION_PRESS) {
                            impl_->context->ProcessTouchStart(touches, mods);
                            ++impl_->stats.events_processed;
                        } else if (ev.action == META_INPUT_ACTION_MOVE) {
                            impl_->context->ProcessTouchMove(touches, mods);
                            ++impl_->stats.events_processed;
                        } else if (ev.action == META_INPUT_ACTION_RELEASE) {
                            impl_->context->ProcessTouchEnd(touches, mods);
                            ++impl_->stats.events_processed;
                        }
                    }
                    break;
                }
                case META_INPUT_TEXT: {
                    const uint32_t cp = ev.code;
                    if (cp > 0u && cp <= 0x10FFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                        impl_->context->ProcessTextInput(static_cast<Rml::Character>(cp));
                        ++impl_->stats.events_processed;
                    }
                    break;
                }
                case META_INPUT_GAMEPAD:
                case META_INPUT_VR:
                default:
                    break;
            }
        }

        impl_->stats.mouse_interacting = impl_->context->IsMouseInteracting();
        local_events.swap(impl_->pending_events);
        cb_copy = impl_->event_callback;
    }

    impl_->flush_pending_events(local_events, cb_copy);
}

void UiSystem::update_and_render(float delta_time,
                                 std::vector<MetaUIVertex>& out_vertices,
                                 std::vector<uint32_t>& out_indices,
                                 std::vector<MetaUIDrawCommand>& out_commands) {
    DeferredEventListener::Queue local_events;
    UiEventCallback cb_copy;
    {
        std::lock_guard<std::mutex> lock(g_rml_mutex);
        if (impl_->context == nullptr || !impl_->render_interface) {
            return;
        }
        if (std::isfinite(delta_time) && delta_time > 0.0f) {
            impl_->elapsed_time += static_cast<double>(delta_time);
        }
        g_system_interface->elapsed_time = impl_->elapsed_time;

        impl_->context->Update();

        impl_->render_interface->begin_frame(out_vertices, out_indices, out_commands);
        impl_->context->Render();
        impl_->render_interface->end_frame();

        impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
        impl_->stats.last_vertex_count = static_cast<uint32_t>(out_vertices.size());
        impl_->stats.last_index_count = static_cast<uint32_t>(out_indices.size());
        impl_->stats.last_command_count = static_cast<uint32_t>(out_commands.size());
        impl_->stats.generated_texture_count = impl_->render_interface->generated_texture_count();
        impl_->stats.mouse_interacting = impl_->context->IsMouseInteracting();

        local_events.swap(impl_->pending_events);
        cb_copy = impl_->event_callback;
    }

    impl_->flush_pending_events(local_events, cb_copy);
}

bool UiSystem::get_generated_texture(uint32_t texture_id, UiTextureData& out) const {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    if (!impl_->render_interface) {
        return false;
    }
    return impl_->render_interface->get_generated_texture(texture_id, out);
}

UiStats UiSystem::stats() const noexcept {
    std::lock_guard<std::mutex> lock(g_rml_mutex);
    return impl_->stats;
}

} // namespace meta::ui
