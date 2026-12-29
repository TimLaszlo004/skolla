/**
 * @file ui_system.cpp
 * @brief Headless RmlUi backend (custom RenderInterface, embedded 8x8 bitmap
 *        FontEngineInterface, deterministic SystemInterface, and canonical
 *        SkollaInputEvent routing), completely isolated behind pImpl.
 */

#include "ui/ui_system.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <locale>
#include <mutex>
#include <sstream>
#include <type_traits>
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

namespace skolla::ui {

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

/** @brief Translates SkollaInputModifier bitmask into Rml::Input::KeyModifier. */
int translate_modifiers(uint32_t skolla_mods) noexcept {
    int out = 0;
    if ((skolla_mods & SKOLLA_MOD_SHIFT) != 0u)   out |= Rml::Input::KM_SHIFT;
    if ((skolla_mods & SKOLLA_MOD_CTRL) != 0u)    out |= Rml::Input::KM_CTRL;
    if ((skolla_mods & SKOLLA_MOD_ALT) != 0u)     out |= Rml::Input::KM_ALT;
    if ((skolla_mods & SKOLLA_MOD_META) != 0u)    out |= Rml::Input::KM_META;
    if ((skolla_mods & SKOLLA_MOD_NUMLOCK) != 0u) out |= Rml::Input::KM_NUMLOCK;
    return out;
}

/** @brief Translates canonical USB-HID SkollaKeyCode into Rml::Input::KeyIdentifier. */
Rml::Input::KeyIdentifier translate_key(uint32_t code) noexcept {
    using namespace Rml::Input;
    switch (static_cast<SkollaKeyCode>(code)) {
        case SKOLLA_KEY_A: return KI_A;
        case SKOLLA_KEY_B: return KI_B;
        case SKOLLA_KEY_C: return KI_C;
        case SKOLLA_KEY_D: return KI_D;
        case SKOLLA_KEY_E: return KI_E;
        case SKOLLA_KEY_F: return KI_F;
        case SKOLLA_KEY_G: return KI_G;
        case SKOLLA_KEY_H: return KI_H;
        case SKOLLA_KEY_I: return KI_I;
        case SKOLLA_KEY_J: return KI_J;
        case SKOLLA_KEY_K: return KI_K;
        case SKOLLA_KEY_L: return KI_L;
        case SKOLLA_KEY_M: return KI_M;
        case SKOLLA_KEY_N: return KI_N;
        case SKOLLA_KEY_O: return KI_O;
        case SKOLLA_KEY_P: return KI_P;
        case SKOLLA_KEY_Q: return KI_Q;
        case SKOLLA_KEY_R: return KI_R;
        case SKOLLA_KEY_S: return KI_S;
        case SKOLLA_KEY_T: return KI_T;
        case SKOLLA_KEY_U: return KI_U;
        case SKOLLA_KEY_V: return KI_V;
        case SKOLLA_KEY_W: return KI_W;
        case SKOLLA_KEY_X: return KI_X;
        case SKOLLA_KEY_Y: return KI_Y;
        case SKOLLA_KEY_Z: return KI_Z;
        case SKOLLA_KEY_0: return KI_0;
        case SKOLLA_KEY_1: return KI_1;
        case SKOLLA_KEY_2: return KI_2;
        case SKOLLA_KEY_3: return KI_3;
        case SKOLLA_KEY_4: return KI_4;
        case SKOLLA_KEY_5: return KI_5;
        case SKOLLA_KEY_6: return KI_6;
        case SKOLLA_KEY_7: return KI_7;
        case SKOLLA_KEY_8: return KI_8;
        case SKOLLA_KEY_9: return KI_9;
        case SKOLLA_KEY_ENTER:       return KI_RETURN;
        case SKOLLA_KEY_ESCAPE:      return KI_ESCAPE;
        case SKOLLA_KEY_BACKSPACE:   return KI_BACK;
        case SKOLLA_KEY_TAB:         return KI_TAB;
        case SKOLLA_KEY_SPACE:       return KI_SPACE;
        case SKOLLA_KEY_F1:          return KI_F1;
        case SKOLLA_KEY_F2:          return KI_F2;
        case SKOLLA_KEY_F3:          return KI_F3;
        case SKOLLA_KEY_F4:          return KI_F4;
        case SKOLLA_KEY_F5:          return KI_F5;
        case SKOLLA_KEY_F6:          return KI_F6;
        case SKOLLA_KEY_F7:          return KI_F7;
        case SKOLLA_KEY_F8:          return KI_F8;
        case SKOLLA_KEY_F9:          return KI_F9;
        case SKOLLA_KEY_F10:         return KI_F10;
        case SKOLLA_KEY_F11:         return KI_F11;
        case SKOLLA_KEY_F12:         return KI_F12;
        case SKOLLA_KEY_INSERT:      return KI_INSERT;
        case SKOLLA_KEY_HOME:        return KI_HOME;
        case SKOLLA_KEY_PAGE_UP:     return KI_PRIOR;
        case SKOLLA_KEY_DELETE:      return KI_DELETE;
        case SKOLLA_KEY_END:         return KI_END;
        case SKOLLA_KEY_PAGE_DOWN:   return KI_NEXT;
        case SKOLLA_KEY_KP_ENTER:    return KI_NUMPADENTER;
        case SKOLLA_KEY_RIGHT:       return KI_RIGHT;
        case SKOLLA_KEY_LEFT:        return KI_LEFT;
        case SKOLLA_KEY_DOWN:        return KI_DOWN;
        case SKOLLA_KEY_UP:          return KI_UP;
        case SKOLLA_KEY_LEFT_CTRL:   return KI_LCONTROL;
        case SKOLLA_KEY_LEFT_SHIFT:  return KI_LSHIFT;
        case SKOLLA_KEY_LEFT_ALT:    return KI_LMENU;
        case SKOLLA_KEY_LEFT_META:   return KI_LMETA;
        case SKOLLA_KEY_RIGHT_CTRL:  return KI_RCONTROL;
        case SKOLLA_KEY_RIGHT_SHIFT: return KI_RSHIFT;
        case SKOLLA_KEY_RIGHT_ALT:   return KI_RMENU;
        case SKOLLA_KEY_RIGHT_META:  return KI_RMETA;
        case SKOLLA_KEY_UNKNOWN:
        default:
            return KI_UNKNOWN;
    }
}

/** @brief True if a key pressed while typing belongs to the focused text field. */
bool key_belongs_to_text_field(uint32_t code, uint32_t mods) noexcept {
    if (code >= SKOLLA_KEY_LEFT_CTRL && code <= SKOLLA_KEY_RIGHT_META) {
        return true;
    }
    const bool command = (mods & (SKOLLA_MOD_CTRL | SKOLLA_MOD_META)) != 0u;
    const bool alt = (mods & SKOLLA_MOD_ALT) != 0u;
    if (command && !alt) { // Ctrl+Alt is AltGr, i.e. typing
        switch (code) {
            case SKOLLA_KEY_A: case SKOLLA_KEY_C: case SKOLLA_KEY_V: case SKOLLA_KEY_X:
            case SKOLLA_KEY_Y: case SKOLLA_KEY_Z:
            case SKOLLA_KEY_BACKSPACE: case SKOLLA_KEY_DELETE:
            case SKOLLA_KEY_HOME: case SKOLLA_KEY_END:
            case SKOLLA_KEY_LEFT: case SKOLLA_KEY_RIGHT: case SKOLLA_KEY_UP: case SKOLLA_KEY_DOWN:
                return true;
            default:
                return false; // game/application shortcut
        }
    }
    if (alt && !command) {
        return false;
    }
    // USB HID: letters..CapsLock and Insert..keypad; function keys stay out.
    return (code >= SKOLLA_KEY_A && code <= 57u) || (code >= SKOLLA_KEY_INSERT && code <= 100u);
}

// ---------------------------------------------------------------------------
// RmlUi is one global library, so every call into it holds g_rml_mutex. Log
// messages raised meanwhile are queued and emitted after unlocking: no host
// log callback may run under an engine lock.
// ---------------------------------------------------------------------------
std::mutex g_rml_mutex;

struct PendingLog {
    SkollaLogLevel level;
    std::string  message;
};
thread_local std::vector<PendingLog>* t_pending_logs = nullptr;

void emit_log(SkollaLogLevel level, const std::string& message) noexcept {
    ::skolla::log::emit(level, __FILE__, __LINE__, "%s", message.c_str());
}

void ui_log(SkollaLogLevel level, const std::string& message) noexcept {
    if (t_pending_logs == nullptr) {
        emit_log(level, message);
        return;
    }
    try {
        t_pending_logs->push_back(PendingLog{level, message});
    } catch (...) { // out of memory: drop the diagnostic
    }
}

class RmlLock {
public:
    RmlLock() : lock_(g_rml_mutex) { t_pending_logs = &logs_; }
    ~RmlLock() {
        t_pending_logs = nullptr;
        lock_.unlock();
        for (const PendingLog& log : logs_) {
            emit_log(log.level, log.message);
        }
    }
    RmlLock(const RmlLock&) = delete;
    RmlLock& operator=(const RmlLock&) = delete;

private:
    std::vector<PendingLog>      logs_;
    std::unique_lock<std::mutex> lock_;
};

// ---------------------------------------------------------------------------
// Process-global RmlUi interfaces (guarded by g_rml_mutex).
// ---------------------------------------------------------------------------

class SkollaSystemInterface final : public Rml::SystemInterface {
public:
    double elapsed_time = 0.0;

    double GetElapsedTime() override { return elapsed_time; }

    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
        SkollaLogLevel level = SKOLLA_LOG_LEVEL_INFO;
        if (type == Rml::Log::LT_ERROR || type == Rml::Log::LT_ASSERT) {
            level = SKOLLA_LOG_LEVEL_ERROR;
        } else if (type == Rml::Log::LT_WARNING) {
            level = SKOLLA_LOG_LEVEL_WARN;
        }
        ui_log(level, "rmlui: " + message);
        return true; // never break into debugger in headless library
    }
};

class SkollaFileInterface final : public Rml::FileInterface {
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
    HeadlessFontEngine() : atlas_rgba_(build_bitmap_font_atlas()) {}

    void Initialize() override {
        if (atlas_rgba_.empty()) {
            atlas_rgba_ = build_bitmap_font_atlas();
        }
    }

    void Shutdown() override {
        atlas_sources_.clear();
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
        out_mesh.texture = atlas_for_(render_manager);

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

    int GetVersion(Rml::FontFaceHandle /*handle*/) override { return 1; }

    // Deliberately keeps the atlases: Rml::ReleaseRenderManagers() calls this
    // for every context, which would re-upload other engines' textures.
    void ReleaseFontResources() override {}

    /** @brief Drops one context's atlas texture, leaving other engines' alone. */
    void release_atlas(Rml::RenderManager* render_manager) {
        atlas_sources_.erase(render_manager);
    }

private:
    static float glyph_advance_(int px, float letter_spacing) noexcept {
        return std::max(1.0f, std::round(static_cast<float>(px) * 0.6f)) + letter_spacing;
    }

    // A source per RenderManager: a CallbackTextureSource can only release
    // all of its textures at once.
    Rml::Texture atlas_for_(Rml::RenderManager& render_manager) {
        auto [it, inserted] = atlas_sources_.try_emplace(&render_manager);
        if (inserted) {
            it->second = Rml::CallbackTextureSource(
                [this](const Rml::CallbackTextureInterface& iface) -> bool {
                    return iface.GenerateTexture(
                        Rml::Span<const Rml::byte>(atlas_rgba_.data(), atlas_rgba_.size()),
                        Rml::Vector2i{kAtlasWidth, kAtlasHeight});
                });
        }
        return it->second.GetTexture(render_manager);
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
    std::unordered_map<Rml::RenderManager*, Rml::CallbackTextureSource> atlas_sources_;
    std::unordered_map<int, Rml::FontMetrics> metrics_by_size_;
    std::vector<Rml::String>              loaded_faces_;
};

// Process-wide RmlUi lifecycle state.
uint32_t                             g_rml_ref_count = 0u;
uint64_t                             g_next_context_id = 1u;
std::unique_ptr<SkollaSystemInterface> g_system_interface;
std::unique_ptr<SkollaFileInterface>   g_file_interface;
std::unique_ptr<HeadlessFontEngine>  g_font_engine;

// ---------------------------------------------------------------------------
// Per-engine custom Rml::RenderInterface writing directly into FrameBuffer.
// ---------------------------------------------------------------------------

// Rml::Vertex and SkollaUIVertex are both {float2, RGBA8, float2}, and on
// little-endian targets the RGBA bytes already read as 0xAABBGGRR.
static_assert(std::endian::native == std::endian::little);
static_assert(std::is_trivially_copyable_v<Rml::Vertex>);
static_assert(sizeof(Rml::Vertex) == sizeof(SkollaUIVertex));
static_assert(offsetof(Rml::Vertex, colour) == offsetof(SkollaUIVertex, rgba));
static_assert(offsetof(Rml::Vertex, tex_coord) == offsetof(SkollaUIVertex, u));

/** @brief Signed area of (a, b, p); >= 0 means p is inside edge a->b of a hull. */
float edge_side(Rml::Vector2f a, Rml::Vector2f b, float px, float py) noexcept {
    return (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x);
}

/** @brief Monotone-chain convex hull, wound so that edge_side() >= 0 is inside. */
void convex_hull(std::vector<Rml::Vector2f>& points, std::vector<Rml::Vector2f>& out) {
    out.clear();
    std::sort(points.begin(), points.end(), [](Rml::Vector2f a, Rml::Vector2f b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    if (points.size() < 3u) {
        return;
    }
    const auto add = [&out](Rml::Vector2f p, size_t keep) {
        while (out.size() >= keep && edge_side(out[out.size() - 2u], out.back(), p.x, p.y) <= 0.0f) {
            out.pop_back();
        }
        out.push_back(p);
    };
    for (const Rml::Vector2f p : points) {
        add(p, 2u);
    }
    const size_t lower = out.size() + 1u;
    for (size_t i = points.size() - 1u; i-- > 0u;) {
        add(points[i], lower);
    }
    out.pop_back(); // the last point repeats the first
}

SkollaUIVertex lerp_vertex(const SkollaUIVertex& a, const SkollaUIVertex& b, float t) noexcept {
    uint32_t rgba = 0u;
    for (uint32_t shift = 0u; shift < 32u; shift += 8u) {
        const float ca = static_cast<float>((a.rgba >> shift) & 0xFFu);
        const float cb = static_cast<float>((b.rgba >> shift) & 0xFFu);
        rgba |= static_cast<uint32_t>(std::lround(ca + (cb - ca) * t)) << shift;
    }
    return SkollaUIVertex{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, rgba,
                        a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t};
}

class SkollaRenderInterface final : public Rml::RenderInterface {
public:
    struct RegisteredTextureMeta {
        uint32_t asset_id = 0;
        int32_t  width = 0;
        int32_t  height = 0;
    };

    struct CompiledGeom {
        std::vector<SkollaUIVertex> vertices;
        std::vector<uint32_t>     indices;
    };

    void set_host_callbacks(UiHostCallbacks callbacks) { host_ = std::move(callbacks); }

    void set_base_directory(const std::string& directory) {
        base_prefix_ = directory;
        std::replace(base_prefix_.begin(), base_prefix_.end(), '\\', '/');
        while (!base_prefix_.empty() && base_prefix_.back() == '/') {
            base_prefix_.pop_back();
        }
        if (!base_prefix_.empty()) {
            base_prefix_.push_back('/');
        }
    }

    void register_texture_metadata(const std::string& uri, uint32_t asset_id,
                                   int32_t width, int32_t height) {
        if (uri.empty() || asset_id == 0u || width <= 0 || height <= 0) {
            return;
        }
        registered_meta_[uri] = RegisteredTextureMeta{asset_id, width, height};
    }

    void begin_frame(std::vector<SkollaUIVertex>& vertices,
                     std::vector<uint32_t>& indices,
                     std::vector<SkollaUIDrawCommand>& commands) noexcept {
        out_vertices_ = &vertices;
        out_indices_ = &indices;
        out_commands_ = &commands;
        scissor_enabled_ = false;
        scissor_x_ = 0;
        scissor_y_ = 0;
        scissor_w_ = -1;
        scissor_h_ = -1;
        has_transform_ = false;
        clip_enabled_ = false;
        clip_count_ = 0u;
    }

    void end_frame() noexcept {
        out_vertices_ = nullptr;
        out_indices_ = nullptr;
        out_commands_ = nullptr;
    }

    bool get_generated_texture(uint32_t texture_id, UiTextureData& out) const {
        const auto it = textures_.find(texture_id);
        if (it == textures_.end() || !it->second.generated) {
            return false;
        }
        out.width = it->second.width;
        out.height = it->second.height;
        out.rgba_premultiplied = it->second.rgba;
        return true;
    }

    uint32_t generated_texture_count() const noexcept {
        uint32_t count = 0u;
        for (const auto& entry : textures_) {
            count += entry.second.generated ? 1u : 0u;
        }
        return count;
    }

    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices,
                                                Rml::Span<const int> indices) override {
        if (vertices.empty() || indices.empty()) {
            return 0;
        }
        CompiledGeom geom;
        geom.vertices.resize(vertices.size());
        std::memcpy(geom.vertices.data(), vertices.data(), vertices.size() * sizeof(SkollaUIVertex));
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
        const uint32_t index_offset = static_cast<uint32_t>(out_indices_->size());
        if (clip_enabled_ && clip_count_ > 0u) {
            append_clipped_(it->second, translation);
        } else {
            append_(it->second, translation);
        }
        const uint32_t index_count = static_cast<uint32_t>(out_indices_->size()) - index_offset;
        if (index_count == 0u) {
            return;
        }

        const uint32_t tex_id = static_cast<uint32_t>(texture);
        announce_(tex_id);
        const int32_t sx = scissor_enabled_ ? scissor_x_ : 0;
        const int32_t sy = scissor_enabled_ ? scissor_y_ : 0;
        const int32_t sw = scissor_enabled_ ? scissor_w_ : -1;
        const int32_t sh = scissor_enabled_ ? scissor_h_ : -1;

        // Coalesce adjacent draw calls sharing identical texture & scissor state.
        if (!out_commands_->empty()) {
            SkollaUIDrawCommand& prev = out_commands_->back();
            if (prev.texture_id == tex_id &&
                prev.scissor_x == sx && prev.scissor_y == sy &&
                prev.scissor_w == sw && prev.scissor_h == sh &&
                prev.index_offset + prev.index_count == index_offset) {
                prev.index_count += index_count;
                return;
            }
        }
        out_commands_->push_back(SkollaUIDrawCommand{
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
        const std::string uri =
            !base_prefix_.empty() && source.starts_with(base_prefix_)
                ? std::string(source.substr(base_prefix_.size()))
                : std::string(source);

        uint32_t id = 0u;
        // 1) Check explicitly pre-registered texture metadata first (zero disk I/O).
        auto skolla_it = registered_meta_.find(source);
        if (skolla_it == registered_meta_.end()) {
            skolla_it = registered_meta_.find(uri);
        }
        if (skolla_it != registered_meta_.end()) {
            texture_dimensions = Rml::Vector2i{skolla_it->second.width, skolla_it->second.height};
            id = skolla_it->second.asset_id;
        } else {
            // 2) Lightweight header peek on disk (PNG / BMP) to stay non-blocking.
            int32_t w = 0;
            int32_t h = 0;
            if (!peek_image_dimensions(source, w, h)) {
                return 0;
            }
            texture_dimensions = Rml::Vector2i{w, h};
            id = next_external_texture_id_++;
        }
        Texture entry;
        entry.width = static_cast<uint32_t>(texture_dimensions.x);
        entry.height = static_cast<uint32_t>(texture_dimensions.y);
        entry.uri = uri;
        textures_.try_emplace(id, std::move(entry));
        return static_cast<Rml::TextureHandle>(id);
    }

    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source,
                                       Rml::Vector2i source_dimensions) override {
        if (source_dimensions.x <= 0 || source_dimensions.y <= 0 ||
            source_dimensions.x > 0xFFFF || source_dimensions.y > 0xFFFF ||
            source.size() != static_cast<size_t>(source_dimensions.x) *
                                 static_cast<size_t>(source_dimensions.y) * 4u) {
            return 0;
        }
        Texture entry;
        entry.generated = true;
        entry.width = static_cast<uint32_t>(source_dimensions.x);
        entry.height = static_cast<uint32_t>(source_dimensions.y);
        entry.rgba.assign(source.begin(), source.end());
        const uint32_t id = next_generated_texture_id_++;
        textures_.emplace(id, std::move(entry));
        return static_cast<Rml::TextureHandle>(id);
    }

    void ReleaseTexture(Rml::TextureHandle texture) override {
        const uint32_t id = static_cast<uint32_t>(texture);
        const auto it = textures_.find(id);
        if (it == textures_.end()) {
            return;
        }
        if (it->second.announced) {
            const auto& release = it->second.generated ? host_.release_texture
                                                       : host_.unregister_asset;
            if (release) {
                try {
                    release(id);
                } catch (...) {
                    ui_log(SKOLLA_LOG_LEVEL_ERROR, "ui: failed to queue a texture release");
                }
            }
        }
        textures_.erase(it);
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

    // RmlUi clips transformed and rounded containers with a mask. Masks are
    // applied here, by clipping triangles, so hosts need no stencil support.
    void EnableClipMask(bool enable) override { clip_enabled_ = enable; }

    void RenderToClipMask(Rml::ClipMaskOperation operation,
                          Rml::CompiledGeometryHandle geometry,
                          Rml::Vector2f translation) override {
        if (operation != Rml::ClipMaskOperation::Intersect) {
            clip_count_ = 0u;
        }
        if (operation == Rml::ClipMaskOperation::SetInverse) {
            return; // only used by box shadows, which need render layers
        }
        const auto it = compiled_geom_.find(geometry);
        if (it == compiled_geom_.end()) {
            return;
        }
        clip_source_ = it->second.vertices;
        transform_vertices_(clip_source_.data(), clip_source_.size(), translation);
        hull_points_.clear();
        for (const SkollaUIVertex& v : clip_source_) {
            hull_points_.push_back(Rml::Vector2f{v.x, v.y});
        }
        if (clip_polygons_.size() == clip_count_) {
            clip_polygons_.emplace_back();
        }
        convex_hull(hull_points_, clip_polygons_[clip_count_]);
        ++clip_count_;
    }

private:
    struct Texture {
        bool                 generated = false;
        bool                 announced = false; // the host has been told about it
        uint32_t             width = 0;
        uint32_t             height = 0;
        std::string          uri;  // external images
        std::vector<uint8_t> rgba; // generated textures
    };

    void announce_(uint32_t id) noexcept {
        const auto it = id != 0u ? textures_.find(id) : textures_.end();
        if (it == textures_.end() || it->second.announced) {
            return;
        }
        Texture& texture = it->second;
        try {
            if (texture.generated) {
                if (!host_.create_texture) return;
                host_.create_texture(id, texture.width, texture.height, texture.rgba.data());
            } else {
                if (!host_.register_asset) return;
                host_.register_asset(id, texture.uri);
            }
            texture.announced = true;
        } catch (...) { // retried by the next frame that draws it
            ui_log(SKOLLA_LOG_LEVEL_ERROR, "ui: failed to queue a texture for the host");
        }
    }

    void transform_vertices_(SkollaUIVertex* vertices, size_t count,
                             Rml::Vector2f translation) const noexcept {
        for (size_t i = 0; i < count; ++i) {
            SkollaUIVertex& v = vertices[i];
            v.x += translation.x;
            v.y += translation.y;
            if (has_transform_) {
                const Rml::Vector4f p = transform_ * Rml::Vector4f{v.x, v.y, 0.0f, 1.0f};
                const float w = std::max(p.w, 1e-6f); // perspective divide
                v.x = p.x / w;
                v.y = p.y / w;
            }
        }
    }

    // No exact-size reserve() here: it would defeat geometric growth and copy
    // the whole frame once per draw call.
    void append_(const CompiledGeom& geom, Rml::Vector2f translation) {
        const size_t vertex_base = out_vertices_->size();
        out_vertices_->insert(out_vertices_->end(), geom.vertices.begin(), geom.vertices.end());
        transform_vertices_(out_vertices_->data() + vertex_base, geom.vertices.size(),
                            translation);

        const size_t index_base = out_indices_->size();
        out_indices_->resize(index_base + geom.indices.size());
        uint32_t* indices = out_indices_->data() + index_base;
        for (size_t i = 0; i < geom.indices.size(); ++i) {
            indices[i] = static_cast<uint32_t>(vertex_base) + geom.indices[i];
        }
    }

    /** @brief Sutherland-Hodgman clip of each triangle against every mask polygon. */
    void append_clipped_(const CompiledGeom& geom, Rml::Vector2f translation) {
        clip_source_ = geom.vertices;
        transform_vertices_(clip_source_.data(), clip_source_.size(), translation);

        for (size_t t = 0; t + 2u < geom.indices.size(); t += 3u) {
            poly_.assign({clip_source_[geom.indices[t]], clip_source_[geom.indices[t + 1u]],
                          clip_source_[geom.indices[t + 2u]]});
            for (size_t c = 0; c < clip_count_ && !poly_.empty(); ++c) {
                const std::vector<Rml::Vector2f>& hull = clip_polygons_[c];
                if (hull.size() < 3u) {
                    poly_.clear(); // a mask without area hides everything
                }
                for (size_t e = 0; e < hull.size() && !poly_.empty(); ++e) {
                    const Rml::Vector2f a = hull[e];
                    const Rml::Vector2f b = hull[(e + 1u) % hull.size()];
                    clipped_.clear();
                    for (size_t i = 0; i < poly_.size(); ++i) {
                        const SkollaUIVertex& cur = poly_[i];
                        const SkollaUIVertex& next = poly_[(i + 1u) % poly_.size()];
                        const float d_cur = edge_side(a, b, cur.x, cur.y);
                        const float d_next = edge_side(a, b, next.x, next.y);
                        if (d_cur >= 0.0f) {
                            clipped_.push_back(cur);
                        }
                        if ((d_cur >= 0.0f) != (d_next >= 0.0f)) {
                            clipped_.push_back(lerp_vertex(cur, next, d_cur / (d_cur - d_next)));
                        }
                    }
                    poly_.swap(clipped_);
                }
            }
            if (poly_.size() < 3u) {
                continue;
            }
            const uint32_t base = static_cast<uint32_t>(out_vertices_->size());
            out_vertices_->insert(out_vertices_->end(), poly_.begin(), poly_.end());
            for (uint32_t i = 2u; i < static_cast<uint32_t>(poly_.size()); ++i) {
                out_indices_->push_back(base);
                out_indices_->push_back(base + i - 1u);
                out_indices_->push_back(base + i);
            }
        }
    }

    std::vector<SkollaUIVertex>*      out_vertices_{nullptr};
    std::vector<uint32_t>*          out_indices_{nullptr};
    std::vector<SkollaUIDrawCommand>* out_commands_{nullptr};

    bool          scissor_enabled_{false};
    int32_t       scissor_x_{0};
    int32_t       scissor_y_{0};
    int32_t       scissor_w_{-1};
    int32_t       scissor_h_{-1};
    bool          has_transform_{false};
    Rml::Matrix4f transform_{Rml::Matrix4f::Identity()};

    bool                                    clip_enabled_{false};
    size_t                                  clip_count_{0};
    std::vector<std::vector<Rml::Vector2f>> clip_polygons_; // first clip_count_ are active
    std::vector<Rml::Vector2f>              hull_points_;
    std::vector<SkollaUIVertex>               clip_source_;
    std::vector<SkollaUIVertex>               poly_;
    std::vector<SkollaUIVertex>               clipped_;

    Rml::CompiledGeometryHandle                                next_geom_handle_{1};
    std::unordered_map<Rml::CompiledGeometryHandle, CompiledGeom> compiled_geom_;

    // Generated textures (e.g. font atlas) start at 0x80000001u; auto external
    // image textures start at 0x40000001u so neither collides with user asset IDs.
    uint32_t next_generated_texture_id_{0x80000001u};
    uint32_t next_external_texture_id_{0x40000001u};

    std::unordered_map<uint32_t, Texture>                  textures_;
    std::unordered_map<std::string, RegisteredTextureMeta> registered_meta_;
    std::string                                            base_prefix_;

    UiHostCallbacks host_;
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

    // RmlUi destroys elements whenever the DOM changes: track ours.
    void OnAttach(Rml::Element* element) override { element_ = element; }
    void OnDetach(Rml::Element* /*element*/) override { element_ = nullptr; }

    [[nodiscard]] Rml::Element* element() const noexcept { return element_; }

private:
    Queue&        queue_;
    std::string   element_id_;
    Rml::Element* element_{nullptr};
};

[[nodiscard]] uint32_t fnv1a_u32(std::string_view s) noexcept {
    uint32_t hash = 2166136261u;
    for (const char c : s) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 16777619u;
    }
    return hash;
}

[[nodiscard]] bool parse_ui_float(const std::string& str, float& out) noexcept {
    if (str.empty()) {
        return false;
    }
    std::istringstream iss(str);
    iss.imbue(std::locale::classic());
    float value = 0.0f;
    iss >> value;
    if (iss.fail() || !std::isfinite(value)) {
        return false;
    }
    out = value;
    return true;
}

/** @brief Elements that act on their own behalf, whatever they contain. */
[[nodiscard]] bool is_ui_control(Rml::Element* element) {
    const Rml::String& tag = element->GetTagName();
    return tag == "button" || tag == "input" || tag == "select" || tag == "textarea" ||
           tag == "a" || element->GetComputedValues().tab_index() == Rml::Style::TabIndex::Auto;
}

/**
 * @brief The element a DOM event is reported for: the nearest control with an
 *        `id` (a click on a button's inner label is a click on the button),
 *        else the nearest element with one.
 */
[[nodiscard]] Rml::Element* ui_event_owner(Rml::Element* element) {
    Rml::Element* first_with_id = nullptr;
    for (; element != nullptr; element = element->GetParentNode()) {
        const Rml::String& tag = element->GetTagName();
        if (tag == "body" || tag == "#root") {
            break;
        }
        if (element->GetId().empty()) {
            continue;
        }
        if (is_ui_control(element)) {
            return element;
        }
        if (first_with_id == nullptr) {
            first_with_id = element;
        }
    }
    return first_with_id;
}

// Captures bubbling click/change/submit events on the context root so any
// element with an `id` automatically delivers SkollaWasmUiEvent records to WASM.
class WasmUiEventCapture final : public Rml::EventListener {
public:
    explicit WasmUiEventCapture(std::vector<SkollaWasmUiEvent>& queue) : queue_(queue) {}

    /** @brief Ignore events while the engine itself is writing a control. */
    void set_muted(bool muted) noexcept { muted_ = muted; }

    void ProcessEvent(Rml::Event& event) override {
        if (muted_) {
            return;
        }
        const Rml::String& type = event.GetType();
        uint32_t ev_type = SKOLLA_WASM_UI_EVENT_NONE;
        if (type == "click") {
            ev_type = SKOLLA_WASM_UI_EVENT_CLICK;
        } else if (type == "change") {
            ev_type = SKOLLA_WASM_UI_EVENT_CHANGE;
        } else if (type == "submit") {
            ev_type = SKOLLA_WASM_UI_EVENT_SUBMIT;
        } else {
            return;
        }

        Rml::Element* el = ui_event_owner(event.GetTargetElement());
        if (el == nullptr) {
            return;
        }

        const Rml::String& id = el->GetId();
        SkollaWasmUiEvent out{};
        out.event_type = ev_type;
        out.element_id_hash = fnv1a_u32(std::string_view(id.data(), id.size()));
        const size_t copy_len = std::min(id.size(), sizeof(out.element_id) - 1u);
        std::memcpy(out.element_id, id.data(), copy_len);
        out.element_id[copy_len] = '\0';

        std::string val;
        if (const auto* fc = dynamic_cast<const Rml::ElementFormControl*>(el)) {
            val = fc->GetValue();
        } else if (el->HasAttribute("value")) {
            val = el->GetAttribute<Rml::String>("value", "");
        }
        if (el->HasAttribute("checked")) {
            out.flags |= SKOLLA_WASM_UI_FLAG_CHECKED;
        }
        float parsed = 0.0f;
        if (parse_ui_float(val, parsed)) {
            out.float_value = parsed;
            out.flags |= SKOLLA_WASM_UI_FLAG_HAS_FLOAT;
        } else if ((out.flags & SKOLLA_WASM_UI_FLAG_CHECKED) != 0u) {
            out.float_value = 1.0f;
            out.flags |= SKOLLA_WASM_UI_FLAG_HAS_FLOAT;
        }

        constexpr size_t kMaxWasmUiEvents = 256u;
        if (queue_.size() < kMaxWasmUiEvents) {
            queue_.push_back(out);
        }
    }

private:
    std::vector<SkollaWasmUiEvent>& queue_;
    bool                          muted_{false};
};

} // namespace

struct UiSystem::Impl {
    struct BoundListener {
        std::string                            event_type;
        std::unique_ptr<DeferredEventListener> listener;
    };

    /** @brief A held key, mouse button or finger and the flags its press got. */
    struct Held {
        uint32_t id;
        uint32_t flags;
    };

    std::unique_ptr<SkollaRenderInterface> render_interface;
    Rml::Context*                        context{nullptr};
    std::string                          context_name;

    int32_t viewport_w{1280};
    int32_t viewport_h{720};
    float   dp_ratio{1.0f};
    double  elapsed_time{0.0};

    std::vector<BoundListener>                      listeners;
    DeferredEventListener::Queue                    pending_events;
    std::vector<SkollaWasmUiEvent>                    pending_wasm_events;
    std::unique_ptr<WasmUiEventCapture>             wasm_capture;
    UiEventCallback                                 event_callback;
    UiStats                                         stats{};

    enum class Direction : uint8_t { Up, Down, Left, Right, None };

    /** @brief A left stick away from centre, and who it belongs to until it returns. */
    struct Stick {
        uint32_t  device;
        bool      ui_owned;
        Direction direction;
    };

    /** @brief A held direction, moving the focus again periodically. */
    struct Repeat {
        uint32_t  source;
        Direction direction;
        float     timer;
    };

    static constexpr float kStickEngage = 0.5f;
    static constexpr float kStickRelease = 0.3f;
    static constexpr float kRepeatDelay = 0.4f;
    static constexpr float kRepeatInterval = 0.12f;
    static constexpr uint32_t kStickSource = 0x80000000u;

    std::vector<Held>   held_keys;
    std::vector<Held>   held_buttons;
    std::vector<Held>   touches; // flags != 0: the finger is forwarded to RmlUi
    std::vector<Held>   pad_buttons; // id = device << 8 | button
    std::vector<Stick>  sticks;
    std::vector<Repeat> repeats;
    Rml::ObserverPtr<Rml::Element> released_focus; // see release_focus()
    bool              pad_driving{false}; // the last input came from a gamepad
    int               mouse_x{0};
    int               mouse_y{0};
    bool              mouse_known{false};
    uint32_t          input_state{0};

    Impl(int32_t width, int32_t height, float dp)
        : viewport_w(std::max(1, width)),
          viewport_h(std::max(1, height)),
          dp_ratio((std::isfinite(dp) && dp > 0.0f) ? dp : 1.0f) {
        RmlLock lock;
        if (g_rml_ref_count == 0u) {
            g_system_interface = std::make_unique<SkollaSystemInterface>();
            g_file_interface = std::make_unique<SkollaFileInterface>();
            g_font_engine = std::make_unique<HeadlessFontEngine>();
            Rml::SetSystemInterface(g_system_interface.get());
            Rml::SetFileInterface(g_file_interface.get());
            Rml::SetFontEngineInterface(g_font_engine.get());
            if (!Rml::Initialise()) {
                ui_log(SKOLLA_LOG_LEVEL_ERROR, "rmlui: Rml::Initialise() failed");
                g_font_engine.reset();
                g_file_interface.reset();
                g_system_interface.reset();
                return;
            }
        }
        ++g_rml_ref_count;

        render_interface = std::make_unique<SkollaRenderInterface>();
        context_name = "skolla_ui_" + std::to_string(g_next_context_id++);
        context = Rml::CreateContext(context_name, Rml::Vector2i{viewport_w, viewport_h},
                                     render_interface.get());
        if (context == nullptr) {
            ui_log(SKOLLA_LOG_LEVEL_ERROR, "rmlui: Rml::CreateContext('" + context_name + "') failed");
        } else {
            context->SetDensityIndependentPixelRatio(dp_ratio);
            context->SetDefaultScrollBehavior(Rml::ScrollBehavior::Instant, 1.0f);
            // RmlUi only resolves a font once some font property is set; until
            // then text is invisible and arrow keys on an input read out of
            // bounds. This is its own initial value, so no layout changes.
            context->GetRootElement()->SetProperty("font-size", "12px");
            wasm_capture = std::make_unique<WasmUiEventCapture>(pending_wasm_events);
            context->GetRootElement()->AddEventListener("click", wasm_capture.get());
            context->GetRootElement()->AddEventListener("change", wasm_capture.get());
            context->GetRootElement()->AddEventListener("submit", wasm_capture.get());
            context->Update(); // computed before any document inherits it
        }
    }

    ~Impl() {
        RmlLock lock;
        detach_all_listeners_locked();
        if (context != nullptr && wasm_capture) {
            if (Rml::Element* root = context->GetRootElement()) {
                root->RemoveEventListener("click", wasm_capture.get());
                root->RemoveEventListener("change", wasm_capture.get());
                root->RemoveEventListener("submit", wasm_capture.get());
            }
        }
        wasm_capture.reset();
        Rml::RenderManager* render_manager = nullptr;
        if (context != nullptr) {
            render_manager = &context->GetRenderManager();
            context->UnloadAllDocuments();
            Rml::RemoveContext(context_name);
            context = nullptr;
        }
        // Release callback textures and unused render managers BEFORE destroying
        // this context's RenderInterface (required by Rml::CreateContext contract).
        if (g_font_engine && render_manager != nullptr) {
            g_font_engine->release_atlas(render_manager);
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
            if (Rml::Element* element = b.listener->element()) {
                element->RemoveEventListener(b.event_type, b.listener.get());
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

    void set_viewport_locked(int32_t width, int32_t height, float dp) {
        viewport_w = width;
        viewport_h = height;
        dp_ratio = dp;
        if (context != nullptr) {
            context->SetDimensions(Rml::Vector2i{width, height});
            context->SetDensityIndependentPixelRatio(dp);
        }
    }

    // ---- Pointer and focus queries ----

    /** @brief True if the element can be seen or interacted with. */
    bool paints_or_reacts(Rml::Element* element) const {
        const Rml::String& tag = element->GetTagName();
        if (tag == "button" || tag == "input" || tag == "select" || tag == "textarea" ||
            tag == "a" || tag == "img" || tag == "handle") {
            return true;
        }
        const auto& style = element->GetComputedValues();
        if (style.tab_index() == Rml::Style::TabIndex::Auto ||
            (style.drag() != Rml::Style::Drag::None && style.drag() != Rml::Style::Drag::Block)) {
            return true;
        }
        for (const BoundListener& b : listeners) {
            if (b.listener->element() == element) {
                return true;
            }
        }
        for (const auto& attribute : element->GetAttributes()) {
            if (attribute.first.starts_with("data-event-") || attribute.first.starts_with("on")) {
                return true;
            }
        }
        const auto scrolls = [](Rml::Style::Overflow o) {
            return o == Rml::Style::Overflow::Auto || o == Rml::Style::Overflow::Scroll;
        };
        if ((scrolls(style.overflow_y()) &&
             element->GetScrollHeight() > element->GetClientHeight() + 0.5f) ||
            (scrolls(style.overflow_x()) &&
             element->GetScrollWidth() > element->GetClientWidth() + 0.5f)) {
            return true;
        }
        if (style.opacity() <= 0.0f) {
            return false;
        }
        return style.background_color().alpha > 0 || style.has_decorator() ||
               (style.border_top_width() > 0.0f && style.border_top_color().alpha > 0) ||
               (style.border_right_width() > 0.0f && style.border_right_color().alpha > 0) ||
               (style.border_bottom_width() > 0.0f && style.border_bottom_color().alpha > 0) ||
               (style.border_left_width() > 0.0f && style.border_left_color().alpha > 0);
    }

    /**
     * @brief Does the UI occupy this point? Full-screen transparent bodies and
     *        layout wrappers do not; skolla-pointer="block|pass" overrides.
     */
    bool is_solid(Rml::Element* element) const {
        const Rml::Element* root = context->GetRootElement();
        for (; element != nullptr && element != root; element = element->GetParentNode()) {
            const Rml::String mode = element->GetAttribute<Rml::String>("skolla-pointer", "");
            if (mode == "block") return true;
            if (mode == "pass") return false;
            if (paints_or_reacts(element)) return true;
        }
        return false;
    }

    bool solid_at(float x, float y) const {
        return is_solid(context->GetElementAtPoint(Rml::Vector2f{x, y}));
    }

    // The hover element is RmlUi's own hit test of the cursor.
    bool mouse_over_ui() const { return mouse_known && is_solid(context->GetHoverElement()); }

    bool text_field_focused() const {
        Rml::Element* focus = context->GetFocusElement();
        if (focus == nullptr) {
            return false;
        }
        const Rml::String& tag = focus->GetTagName();
        if (tag != "textarea") {
            if (tag != "input") {
                return false;
            }
            const Rml::String type = focus->GetAttribute<Rml::String>("type", "text");
            if (type == "checkbox" || type == "radio" || type == "range" || type == "button" ||
                type == "submit") {
                return false;
            }
        }
        return focus->IsVisible(true);
    }

    void blur_text_field() {
        if (text_field_focused()) {
            context->GetFocusElement()->Blur();
        }
    }

    /**
     * @brief Hands keyboard and gamepad back to the game (a click on the world).
     *
     * RmlUi cannot unfocus a document, so focus falls back to its body and the
     * gamepad ignores it until the focus changes or the UI is clicked again.
     */
    void release_focus() {
        if (!text_field_focused() && navigation_target() == nullptr) {
            return;
        }
        while (Rml::Element* focus = context->GetFocusElement()) {
            if (focus == focus->GetOwnerDocument()) {
                break;
            }
            focus->Blur();
            if (context->GetFocusElement() == focus) {
                break;
            }
        }
        if (Rml::Element* focus = context->GetFocusElement()) {
            released_focus = focus->GetObserverPtr();
        }
    }

    // ---- Gamepad navigation ----

    /** @brief `tab-index: auto` is RmlUi's opt-in for keyboard-style focus. */
    static bool is_navigable(Rml::Element* element) {
        return element->GetComputedValues().tab_index() == Rml::Style::TabIndex::Auto &&
               !element->HasAttribute("disabled") && element->IsVisible(true);
    }

    static void collect_navigable(Rml::Element* parent, std::vector<Rml::Element*>& out) {
        for (int i = 0; i < parent->GetNumChildren(); ++i) {
            Rml::Element* child = parent->GetChild(i);
            if (is_navigable(child)) {
                out.push_back(child);
            }
            collect_navigable(child, out);
        }
    }

    static Rml::Element* find_autofocus(Rml::Element* parent) {
        for (int i = 0; i < parent->GetNumChildren(); ++i) {
            Rml::Element* child = parent->GetChild(i);
            if (child->HasAttribute("autofocus") && is_navigable(child)) {
                return child;
            }
            if (Rml::Element* found = find_autofocus(child)) {
                return found;
            }
        }
        return nullptr;
    }

    /**
     * @brief Where the gamepad acts, or null if it belongs to the game: the
     *        focused navigable element, else the `autofocus` element of the
     *        focused document (a menu whose background was clicked).
     */
    Rml::Element* navigation_target() const {
        Rml::Element* focus = context->GetFocusElement();
        if (focus == nullptr || focus == released_focus.get()) {
            return nullptr;
        }
        if (is_navigable(focus)) {
            return focus;
        }
        Rml::ElementDocument* document = focus->GetOwnerDocument();
        if (document == nullptr || !document->IsVisible()) {
            return nullptr;
        }
        return find_autofocus(document);
    }

    /** @brief Focuses `element`; `highlight` sets its `:focus-visible`. */
    static void focus_element(Rml::Element* element, bool highlight) {
        if (element->Focus(highlight)) {
            if (highlight) {
                element->SetPseudoClass("focus-visible", true); // no event if it had focus
            }
            element->ScrollIntoView(Rml::ScrollIntoViewOptions{Rml::ScrollAlignment::Nearest,
                                                               Rml::ScrollAlignment::Nearest});
        }
    }

    /**
     * @brief Highlights a focus that is not shown (set from code while the mouse
     *        or keyboard was in use, or dismissed by the mouse). True if the
     *        press was spent on that, so nothing is moved or activated unseen.
     */
    bool reveal_focus(Rml::Element* target) {
        if (context->GetFocusElement() == target && target->IsPseudoClassSet("focus-visible")) {
            return false;
        }
        focus_element(target, true);
        return true;
    }

    /** @brief The pointer takes over: hover shows the selection, not the focus. */
    void hide_focus_highlight() {
        pad_driving = false;
        Rml::Element* focus = context->GetFocusElement();
        if (focus != nullptr && !text_field_focused()) {
            focus->SetPseudoClass("focus-visible", false);
        }
    }

    static Rml::Vector2f center_of(Rml::Element* element) {
        return element->GetAbsoluteOffset(Rml::BoxArea::Border) +
               element->GetBox().GetSize(Rml::BoxArea::Border) * 0.5f;
    }

    /** @brief Moves the focus; false if the gamepad is not driving the UI. */
    bool navigate(Direction direction) {
        Rml::Element* target = navigation_target();
        if (target == nullptr) {
            return false;
        }
        if (reveal_focus(target)) {
            return true; // back into the menu, or showing where it is
        }
        // Widgets (sliders, drop-downs) and nav-* properties come first.
        static constexpr Rml::Input::KeyIdentifier kArrows[] = {
            Rml::Input::KI_UP, Rml::Input::KI_DOWN, Rml::Input::KI_LEFT, Rml::Input::KI_RIGHT};
        const Rml::Input::KeyIdentifier key = kArrows[static_cast<size_t>(direction)];
        const bool consumed = !context->ProcessKeyDown(key, 0);
        context->ProcessKeyUp(key, 0);
        if (consumed || context->GetFocusElement() != target) {
            return true;
        }

        const Rml::Vector2f axis{
            direction == Direction::Left ? -1.0f : direction == Direction::Right ? 1.0f : 0.0f,
            direction == Direction::Up ? -1.0f : direction == Direction::Down ? 1.0f : 0.0f};
        std::vector<Rml::Element*> candidates;
        collect_navigable(target->GetOwnerDocument(), candidates);
        const Rml::Vector2f from = center_of(target);
        Rml::Element* best = nullptr;
        float best_score = 0.0f;
        for (Rml::Element* candidate : candidates) {
            const Rml::Vector2f delta = center_of(candidate) - from;
            const float ahead = delta.x * axis.x + delta.y * axis.y;
            if (candidate == target || ahead < 1.0f) {
                continue;
            }
            const float aside = std::fabs(delta.x * axis.y - delta.y * axis.x);
            const float score = ahead + 2.0f * aside;
            if (best == nullptr || score < best_score) {
                best = candidate;
                best_score = score;
            }
        }
        if (best != nullptr) {
            focus_element(best, true);
        }
        return true; // the menu keeps the direction even at its edge
    }

    void start_repeat(uint32_t source, Direction direction) {
        stop_repeat(source);
        repeats.push_back(Repeat{source, direction, kRepeatDelay});
    }

    void stop_repeat(uint32_t source) noexcept {
        std::erase_if(repeats, [source](const Repeat& r) { return r.source == source; });
    }

    void advance_repeats(float delta_time) {
        for (Repeat& repeat : repeats) {
            repeat.timer -= delta_time;
            while (repeat.timer <= 0.0f) {
                navigate(repeat.direction);
                repeat.timer += kRepeatInterval;
            }
        }
    }

    uint32_t route_stick(const SkollaInputEvent& ev) {
        if (!std::isfinite(ev.analog_x) || !std::isfinite(ev.analog_y)) {
            return 0u;
        }
        const uint32_t device = ev.device_instance_id;
        const float x = ev.analog_x;
        const float y = -ev.analog_y; // canonical stick y points up
        const float magnitude = std::sqrt(x * x + y * y);
        if (magnitude >= kStickEngage) {
            pad_driving = true;
        }
        auto stick = std::find_if(sticks.begin(), sticks.end(),
                                  [device](const Stick& s) { return s.device == device; });
        if (magnitude < kStickRelease) {
            if (stick != sticks.end()) {
                sticks.erase(stick);
                stop_repeat(kStickSource | device);
            }
            return 0u; // never flagged: the game must see the stick return
        }
        if (stick == sticks.end()) {
            sticks.push_back(Stick{device, navigation_target() != nullptr, Direction::None});
            stick = sticks.end() - 1;
        }
        if (!stick->ui_owned) {
            return 0u;
        }
        const Direction direction = std::fabs(x) > std::fabs(y)
                                        ? (x < 0.0f ? Direction::Left : Direction::Right)
                                        : (y < 0.0f ? Direction::Up : Direction::Down);
        if (magnitude < kStickEngage) {
            stick->direction = Direction::None;
            stop_repeat(kStickSource | device);
        } else if (direction != stick->direction) {
            stick->direction = direction;
            navigate(direction);
            start_repeat(kStickSource | device, direction);
        }
        return SKOLLA_INPUT_UI_HANDLED;
    }

    uint32_t route_gamepad(const SkollaInputEvent& ev) {
        if (ev.action == SKOLLA_INPUT_ACTION_MOVE) {
            ++stats.events_processed;
            return ev.code == SKOLLA_GP_AXIS_LEFT_STICK ? route_stick(ev) : 0u;
        }
        const uint32_t id = (ev.device_instance_id << 8u) | (ev.code & 0xFFu);
        if (ev.action == SKOLLA_INPUT_ACTION_RELEASE) {
            stop_repeat(id);
            const uint32_t flags = take(pad_buttons, id);
            if (ev.code == SKOLLA_GP_SOUTH && flags != 0u) {
                context->ProcessKeyUp(Rml::Input::KI_RETURN, 0);
            }
            ++stats.events_processed;
            return flags;
        }
        if (ev.action != SKOLLA_INPUT_ACTION_PRESS) {
            return 0u;
        }
        ++stats.events_processed;
        pad_driving = true;
        if (const Held* held = find_held(pad_buttons, id)) {
            return held->flags;
        }
        uint32_t flags = 0u;
        Direction direction = Direction::None;
        switch (ev.code) {
            case SKOLLA_GP_DPAD_UP:    direction = Direction::Up; break;
            case SKOLLA_GP_DPAD_DOWN:  direction = Direction::Down; break;
            case SKOLLA_GP_DPAD_LEFT:  direction = Direction::Left; break;
            case SKOLLA_GP_DPAD_RIGHT: direction = Direction::Right; break;
            case SKOLLA_GP_SOUTH:
                if (Rml::Element* target = navigation_target()) {
                    if (!reveal_focus(target)) {
                        context->ProcessKeyDown(Rml::Input::KI_RETURN, 0); // clicks it
                    }
                    flags = SKOLLA_INPUT_UI_HANDLED;
                }
                break;
            case SKOLLA_GP_EAST:
                if (text_field_focused()) {
                    blur_text_field();
                    flags = SKOLLA_INPUT_UI_HANDLED;
                } else if (navigation_target() != nullptr) {
                    // "Back" stays the game's decision unless the UI uses it.
                    if (!context->ProcessKeyDown(Rml::Input::KI_ESCAPE, 0)) {
                        flags = SKOLLA_INPUT_UI_HANDLED;
                    }
                    context->ProcessKeyUp(Rml::Input::KI_ESCAPE, 0);
                }
                break;
            default:
                break;
        }
        if (direction != Direction::None && navigate(direction)) {
            flags = SKOLLA_INPUT_UI_HANDLED;
            start_repeat(id, direction);
        }
        return hold(pad_buttons, id, flags);
    }

    // ---- Press/release ownership ----

    static Held* find_held(std::vector<Held>& list, uint32_t id) noexcept {
        for (Held& h : list) {
            if (h.id == id) return &h;
        }
        return nullptr;
    }

    /** @brief Records a press; repeats also carry the original press's flags. */
    static uint32_t hold(std::vector<Held>& list, uint32_t id, uint32_t flags) {
        if (const Held* h = find_held(list, id)) {
            return flags | h->flags;
        }
        list.push_back(Held{id, flags});
        return flags;
    }

    /** @brief Forgets a press and returns its flags, which its release carries. */
    static uint32_t take(std::vector<Held>& list, uint32_t id) noexcept {
        Held* h = find_held(list, id);
        if (h == nullptr) {
            return 0u;
        }
        const uint32_t flags = h->flags;
        *h = list.back();
        list.pop_back();
        return flags;
    }

    static uint32_t union_flags(const std::vector<Held>& list) noexcept {
        uint32_t flags = 0u;
        for (const Held& h : list) {
            flags |= h.flags;
        }
        return flags;
    }

    // ---- Input routing: each returns the event's SkollaInputUIFlags ----

    uint32_t route_key(const SkollaInputEvent& ev) {
        const Rml::Input::KeyIdentifier key = translate_key(ev.code);
        const int mods = translate_modifiers(ev.modifiers);
        if (ev.action == SKOLLA_INPUT_ACTION_RELEASE) {
            context->ProcessKeyUp(key, mods);
            ++stats.events_processed;
            return take(held_keys, ev.code);
        }
        if (ev.action != SKOLLA_INPUT_ACTION_PRESS && ev.action != SKOLLA_INPUT_ACTION_REPEAT) {
            return 0u;
        }
        pad_driving = false;
        const bool typing = text_field_focused();
        const bool escape = ev.code == SKOLLA_KEY_ESCAPE;
        // As with the gamepad's A: Enter, Space or Tab on a focus that is not
        // shown only shows it.
        if (ev.action == SKOLLA_INPUT_ACTION_PRESS && !typing &&
            (ev.code == SKOLLA_KEY_ENTER || ev.code == SKOLLA_KEY_KP_ENTER ||
             ev.code == SKOLLA_KEY_SPACE || ev.code == SKOLLA_KEY_TAB)) {
            Rml::Element* target = navigation_target();
            if (target != nullptr && target == context->GetFocusElement() && reveal_focus(target)) {
                ++stats.events_processed;
                return hold(held_keys, ev.code, SKOLLA_INPUT_UI_HANDLED);
            }
        }
        uint32_t flags = 0u;
        if (typing && (escape || key_belongs_to_text_field(ev.code, ev.modifiers))) {
            flags |= SKOLLA_INPUT_UI_TEXT;
        }
        if (!context->ProcessKeyDown(key, mods)) {
            flags |= SKOLLA_INPUT_UI_HANDLED;
        }
        if (typing && escape) {
            blur_text_field(); // Escape leaves the text box
        }
        ++stats.events_processed;
        return hold(held_keys, ev.code, flags);
    }

    uint32_t route_text(const SkollaInputEvent& ev) {
        const uint32_t cp = ev.code;
        if (cp == 0u || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            return 0u;
        }
        uint32_t flags = text_field_focused() ? uint32_t{SKOLLA_INPUT_UI_TEXT} : 0u;
        if (!context->ProcessTextInput(static_cast<Rml::Character>(cp))) {
            flags |= SKOLLA_INPUT_UI_HANDLED;
        }
        ++stats.events_processed;
        return flags;
    }

    uint32_t route_mouse(const SkollaInputEvent& ev) {
        const int mods = translate_modifiers(ev.modifiers);
        const bool finite = std::isfinite(ev.analog_x) && std::isfinite(ev.analog_y);
        switch (ev.action) {
            case SKOLLA_INPUT_ACTION_MOVE: {
                if (!finite || ev.code == SKOLLA_MOUSE_MOTION_RELATIVE) {
                    return 0u;
                }
                const int x = static_cast<int>(std::lround(ev.analog_x));
                const int y = static_cast<int>(std::lround(ev.analog_y));
                if (!mouse_known || x != mouse_x || y != mouse_y) {
                    hide_focus_highlight();
                }
                mouse_x = x;
                mouse_y = y;
                mouse_known = true;
                context->ProcessMouseMove(mouse_x, mouse_y, mods);
                ++stats.events_processed;
                if (!held_buttons.empty()) {
                    return union_flags(held_buttons); // a drag stays with its owner
                }
                return mouse_over_ui() ? uint32_t{SKOLLA_INPUT_UI_POINTER} : 0u;
            }
            case SKOLLA_INPUT_ACTION_PRESS: {
                hide_focus_highlight();
                const bool over = mouse_over_ui();
                context->ProcessMouseButtonDown(static_cast<int>(ev.code), mods);
                if (over) {
                    released_focus.reset();
                } else {
                    release_focus(); // clicking the game world leaves menus and text boxes
                }
                ++stats.events_processed;
                return hold(held_buttons, ev.code, over ? uint32_t{SKOLLA_INPUT_UI_POINTER} : 0u);
            }
            case SKOLLA_INPUT_ACTION_RELEASE: {
                context->ProcessMouseButtonUp(static_cast<int>(ev.code), mods);
                ++stats.events_processed;
                return take(held_buttons, ev.code);
            }
            case SKOLLA_INPUT_ACTION_SCROLL: {
                if (!finite) {
                    return 0u;
                }
                uint32_t flags = mouse_over_ui() ? uint32_t{SKOLLA_INPUT_UI_POINTER} : 0u;
                if (!context->ProcessMouseWheel(Rml::Vector2f{ev.analog_x, ev.analog_y}, mods)) {
                    flags |= SKOLLA_INPUT_UI_HANDLED;
                }
                ++stats.events_processed;
                return flags;
            }
            default:
                return 0u;
        }
    }

    // RmlUi emulates one mouse from touches, so only fingers that start on the
    // UI are forwarded: a second finger on the game cannot disturb a UI gesture.
    uint32_t route_touch(const SkollaInputEvent& ev) {
        if (!std::isfinite(ev.analog_x) || !std::isfinite(ev.analog_y)) {
            return 0u;
        }
        const int mods = translate_modifiers(ev.modifiers);
        const uint32_t finger = ev.device_instance_id;
        const Rml::TouchList list{Rml::Touch{static_cast<Rml::TouchId>(finger),
                                             Rml::Vector2f{ev.analog_x, ev.analog_y}}};
        const Held* held = find_held(touches, finger);
        if (ev.action == SKOLLA_INPUT_ACTION_PRESS && held == nullptr) {
            hide_focus_highlight();
            const bool over = solid_at(ev.analog_x, ev.analog_y);
            if (over) {
                context->ProcessTouchStart(list, mods);
                released_focus.reset();
            } else if (union_flags(touches) == 0u) {
                release_focus();
            }
            ++stats.events_processed;
            return hold(touches, finger, over ? uint32_t{SKOLLA_INPUT_UI_POINTER} : 0u);
        }
        if (held == nullptr) {
            return 0u;
        }
        if (ev.action == SKOLLA_INPUT_ACTION_RELEASE) {
            const uint32_t flags = take(touches, finger);
            if (flags != 0u) {
                context->ProcessTouchEnd(list, mods);
                if (union_flags(touches) == 0u && held_buttons.empty()) {
                    context->ProcessMouseLeave(); // touch screens have no hover
                }
            }
            ++stats.events_processed;
            return flags;
        }
        const uint32_t flags = held->flags;
        if (flags != 0u) {
            context->ProcessTouchMove(list, mods);
        }
        ++stats.events_processed;
        return flags;
    }

    void refresh_input_state_locked() {
        uint32_t state = 0u;
        if (union_flags(held_buttons) != 0u || union_flags(touches) != 0u ||
            (held_buttons.empty() && mouse_over_ui())) {
            state |= SKOLLA_UI_POINTER_OVER;
        }
        if (text_field_focused()) {
            state |= SKOLLA_UI_TEXT_FOCUS;
        }
        if (navigation_target() != nullptr) {
            state |= SKOLLA_UI_NAV_FOCUS;
        }
        input_state = state;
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
    if (width <= 0 || height <= 0 || width > 0xFFFF || height > 0xFFFF ||
        !std::isfinite(dp_ratio) || !(dp_ratio > 0.0f)) {
        SKOLLA_LOG_WARN("ui: rejected invalid viewport (%d x %d, dp=%f)", width, height,
                      static_cast<double>(dp_ratio));
        return;
    }
    RmlLock lock;
    impl_->set_viewport_locked(width, height, dp_ratio);
}

void UiSystem::get_viewport(int32_t& width, int32_t& height, float& dp_ratio) const noexcept {
    width = impl_->viewport_w;
    height = impl_->viewport_h;
    dp_ratio = impl_->dp_ratio;
}

void UiSystem::set_host_callbacks(UiHostCallbacks callbacks) {
    RmlLock lock;
    if (impl_->render_interface) {
        impl_->render_interface->set_host_callbacks(std::move(callbacks));
    }
}

void UiSystem::set_base_directory(const std::string& directory) {
    RmlLock lock;
    if (impl_->render_interface) {
        impl_->render_interface->set_base_directory(directory);
    }
}

void UiSystem::register_texture_metadata(const std::string& uri, uint32_t asset_id,
                                         int32_t width, int32_t height) {
    RmlLock lock;
    if (impl_->render_interface) {
        impl_->render_interface->register_texture_metadata(uri, asset_id, width, height);
    }
}

bool UiSystem::load_font_face(const std::string& path, bool fallback) {
    RmlLock lock;
    if (impl_->context == nullptr) {
        return false;
    }
    return Rml::LoadFontFace(path, fallback);
}

UiDocumentHandle UiSystem::open_document_file(const std::string& path) {
    RmlLock lock;
    if (impl_->context == nullptr || path.empty()) {
        return nullptr;
    }
    g_system_interface->elapsed_time = impl_->elapsed_time;
    Rml::ElementDocument* doc = impl_->context->LoadDocument(path);
    if (doc == nullptr) {
        ui_log(SKOLLA_LOG_LEVEL_ERROR, "ui: failed to load RML document '" + path + "'");
        return nullptr;
    }
    impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
    return doc;
}

void UiSystem::show_document(UiDocumentHandle document) {
    RmlLock lock;
    if (document != nullptr) {
        static_cast<Rml::ElementDocument*>(document)->Show();
    }
}

void UiSystem::close_document(UiDocumentHandle document) {
    RmlLock lock;
    if (document != nullptr && impl_->context != nullptr) {
        static_cast<Rml::ElementDocument*>(document)->Close();
        impl_->context->Update(); // destroys it
        impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
    }
}

bool UiSystem::load_document_file(const std::string& path, bool show) {
    const UiDocumentHandle document = open_document_file(path);
    if (document == nullptr) {
        return false;
    }
    if (show) {
        show_document(document);
    }
    return true;
}

bool UiSystem::load_document_rml(const std::string& rml, const std::string& source_url,
                                 bool show) {
    RmlLock lock;
    if (impl_->context == nullptr || rml.empty()) {
        return false;
    }
    g_system_interface->elapsed_time = impl_->elapsed_time;
    Rml::ElementDocument* doc = impl_->context->LoadDocumentFromMemory(rml, source_url);
    if (doc == nullptr) {
        ui_log(SKOLLA_LOG_LEVEL_ERROR, "ui: failed to parse RML document '" + source_url + "'");
        return false;
    }
    if (show) {
        doc->Show();
    }
    impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
    return true;
}

void UiSystem::unload_all_documents() {
    RmlLock lock;
    impl_->detach_all_listeners_locked();
    if (impl_->context != nullptr) {
        impl_->context->UnloadAllDocuments();
        impl_->context->Update();
        impl_->stats.document_count = static_cast<uint32_t>(impl_->context->GetNumDocuments());
    }
}

bool UiSystem::set_element_text(const std::string& element_id, const std::string& rml_or_text) {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    el->SetInnerRML(rml_or_text);
    return true;
}

std::string UiSystem::get_element_text(const std::string& element_id) const {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return {};
    }
    return el->GetInnerRML();
}

std::string UiSystem::get_input_value(const std::string& element_id) const {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return {};
    }
    if (const auto* fc = dynamic_cast<const Rml::ElementFormControl*>(el)) {
        return fc->GetValue();
    }
    return el->GetAttribute<Rml::String>("value", "");
}

bool UiSystem::set_input_value(const std::string& element_id, const std::string& value) {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    if (auto* fc = dynamic_cast<Rml::ElementFormControl*>(el)) {
        // As in the DOM, a programmatic write is not a user `change`: echoing
        // it back would make a system react to its own command.
        if (impl_->wasm_capture) {
            impl_->wasm_capture->set_muted(true);
        }
        fc->SetValue(value);
        if (impl_->wasm_capture) {
            impl_->wasm_capture->set_muted(false);
        }
        return true;
    }
    el->SetAttribute("value", value);
    return true;
}

bool UiSystem::set_element_property(const std::string& element_id, const std::string& property,
                                    const std::string& value) {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    return el->SetProperty(property, value);
}

bool UiSystem::set_element_class(const std::string& element_id, const std::string& class_name,
                                 bool active) {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr || class_name.empty()) {
        return false;
    }
    el->SetClass(class_name, active);
    return true;
}

bool UiSystem::focus_element(const std::string& element_id) {
    RmlLock lock;
    if (impl_->context == nullptr) {
        return false;
    }
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    impl_->released_focus.reset();
    impl_->focus_element(el, impl_->pad_driving);
    impl_->refresh_input_state_locked();
    return true;
}

void UiSystem::blur_focus() {
    RmlLock lock;
    if (impl_->context == nullptr) {
        return;
    }
    impl_->release_focus();
    impl_->refresh_input_state_locked();
}

void UiSystem::drain_wasm_events(std::vector<SkollaWasmUiEvent>& out) {
    RmlLock lock;
    if (!impl_->pending_wasm_events.empty()) {
        out.insert(out.end(), impl_->pending_wasm_events.begin(), impl_->pending_wasm_events.end());
        impl_->pending_wasm_events.clear();
    }
}

bool UiSystem::get_element_scroll(const std::string& element_id,
                                  float& out_scroll_left, float& out_scroll_top) const {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr) {
        return false;
    }
    out_scroll_left = el->GetScrollLeft();
    out_scroll_top = el->GetScrollTop();
    return true;
}

void UiSystem::set_event_callback(UiEventCallback cb) {
    RmlLock lock;
    impl_->event_callback = std::move(cb);
}

bool UiSystem::bind_event(const std::string& element_id, const std::string& event_type) {
    RmlLock lock;
    Rml::Element* el = impl_->find_element_locked(element_id);
    if (el == nullptr || event_type.empty()) {
        return false;
    }
    // Drop bindings whose elements have since been destroyed.
    std::erase_if(impl_->listeners, [](const Impl::BoundListener& b) {
        return b.listener->element() == nullptr;
    });
    auto listener = std::make_unique<DeferredEventListener>(impl_->pending_events, element_id);
    el->AddEventListener(event_type, listener.get());
    impl_->listeners.push_back(Impl::BoundListener{event_type, std::move(listener)});
    return true;
}

void UiSystem::process_inputs(std::vector<SkollaInputEvent>& events) {
    if (events.empty()) {
        return;
    }

    DeferredEventListener::Queue local_events;
    UiEventCallback cb_copy;
    {
        RmlLock lock;
        if (impl_->context == nullptr) {
            return;
        }
        g_system_interface->elapsed_time = impl_->elapsed_time;

        for (SkollaInputEvent& ev : events) {
            ev.ui_flags = 0u;
            switch (static_cast<SkollaInputDeviceType>(ev.device_type)) {
                case SKOLLA_INPUT_KEYBOARD:
                    ev.ui_flags = impl_->route_key(ev);
                    break;
                case SKOLLA_INPUT_TEXT:
                    ev.ui_flags = impl_->route_text(ev);
                    break;
                case SKOLLA_INPUT_MOUSE:
                    ev.ui_flags = impl_->route_mouse(ev);
                    break;
                case SKOLLA_INPUT_TOUCH:
                    ev.ui_flags = impl_->route_touch(ev);
                    break;
                case SKOLLA_INPUT_VIEWPORT:
                    if (ev.analog_x >= 1.0f && ev.analog_x <= 65535.0f &&
                        ev.analog_y >= 1.0f && ev.analog_y <= 65535.0f) {
                        impl_->set_viewport_locked(
                            static_cast<int32_t>(std::lround(ev.analog_x)),
                            static_cast<int32_t>(std::lround(ev.analog_y)),
                            ev.code != 0u ? static_cast<float>(ev.code) / 1000.0f
                                          : impl_->dp_ratio);
                        impl_->context->Update(); // later events hit-test the new layout
                    }
                    break;
                case SKOLLA_INPUT_GAMEPAD:
                    ev.ui_flags = impl_->route_gamepad(ev);
                    break;
                case SKOLLA_INPUT_VR:
                default:
                    break;
            }
        }

        impl_->refresh_input_state_locked();
        impl_->stats.mouse_interacting = impl_->context->IsMouseInteracting();
        local_events.swap(impl_->pending_events);
        cb_copy = impl_->event_callback;
    }

    impl_->flush_pending_events(local_events, cb_copy);
}

void UiSystem::release_all_inputs() {
    RmlLock lock;
    if (impl_->context == nullptr) {
        return;
    }
    if (!impl_->held_buttons.empty()) {
        // Leaving first means the button releases cannot click anything.
        impl_->context->ProcessMouseLeave();
        for (const Impl::Held& button : impl_->held_buttons) {
            impl_->context->ProcessMouseButtonUp(static_cast<int>(button.id), 0);
        }
        if (impl_->mouse_known) {
            impl_->context->ProcessMouseMove(impl_->mouse_x, impl_->mouse_y, 0);
        }
    }
    for (const Impl::Held& key : impl_->held_keys) {
        impl_->context->ProcessKeyUp(translate_key(key.id), 0);
    }
    for (const Impl::Held& touch : impl_->touches) {
        if (touch.flags != 0u) {
            impl_->context->ProcessTouchCancel(Rml::TouchList{
                Rml::Touch{static_cast<Rml::TouchId>(touch.id), Rml::Vector2f{0.0f, 0.0f}}});
        }
    }
    for (const Impl::Held& button : impl_->pad_buttons) {
        if ((button.id & 0xFFu) == SKOLLA_GP_SOUTH && button.flags != 0u) {
            impl_->context->ProcessKeyUp(Rml::Input::KI_RETURN, 0);
        }
    }
    impl_->held_buttons.clear();
    impl_->held_keys.clear();
    impl_->touches.clear();
    impl_->pad_buttons.clear();
    impl_->sticks.clear();
    impl_->repeats.clear();
    impl_->refresh_input_state_locked();
}

std::string UiSystem::focused_element_id() const {
    RmlLock lock;
    if (impl_->context == nullptr) {
        return {};
    }
    const Rml::Element* focus = impl_->context->GetFocusElement();
    return focus != nullptr ? std::string(focus->GetId()) : std::string{};
}

uint32_t UiSystem::input_state() const noexcept {
    return impl_->input_state;
}

void UiSystem::update_and_render(float delta_time,
                                 std::vector<SkollaUIVertex>& out_vertices,
                                 std::vector<uint32_t>& out_indices,
                                 std::vector<SkollaUIDrawCommand>& out_commands) {
    DeferredEventListener::Queue local_events;
    UiEventCallback cb_copy;
    {
        RmlLock lock;
        if (impl_->context == nullptr || !impl_->render_interface) {
            return;
        }
        if (std::isfinite(delta_time) && delta_time > 0.0f) {
            impl_->elapsed_time += static_cast<double>(delta_time);
        }
        g_system_interface->elapsed_time = impl_->elapsed_time;

        if (std::isfinite(delta_time) && delta_time > 0.0f) {
            impl_->advance_repeats(delta_time); // held D-pad or stick
        }
        impl_->context->Update();
        impl_->refresh_input_state_locked(); // the layout may have moved under the cursor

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
    RmlLock lock;
    if (!impl_->render_interface) {
        return false;
    }
    return impl_->render_interface->get_generated_texture(texture_id, out);
}

UiStats UiSystem::stats() const noexcept {
    RmlLock lock;
    return impl_->stats;
}

} // namespace skolla::ui
