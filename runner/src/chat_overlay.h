// chat_overlay.h -- the netplay chat drawn over the game (net/netplay_chat.h).
//
// The frontend draws it in DS pixels of one screen (the top screen, or the
// shown one in the single-screen layout), through the same overlay path as
// the savestate notice, so it keeps its size relative to the image.
//
// Closed, the newest lines show at the bottom left for a few seconds after
// they arrive, then fade. Open (a line being typed), a panel shows the
// recent lines and the input line below them.
//
// The layout is a list of filled rectangles, so it is the same on every
// presenter: an SDL renderer, or the GPU presenter's ARGB overlay buffer.

#pragma once

#include "net/netplay_chat.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct NdsChatOverlayRect {
    int x = 0, y = 0, w = 0, h = 0;  // DS pixels
    uint32_t argb = 0;
};

// The line being typed. Safe to set from any thread.
struct NdsChatOverlayInput {
    bool open = false;
    std::string text;   // UTF-8
    size_t cursor = 0;  // byte offset into text
    // How much of the screen's height, from its top, the system's on-screen
    // keyboard leaves uncovered (0..1): the panel sits at the bottom of that.
    double visible = 1.0;
};
void nds_chat_overlay_set_input(const NdsChatOverlayInput& input);
NdsChatOverlayInput nds_chat_overlay_input();

// Editing the line being typed; the cursor stays on a character boundary.
// Inserting drops control characters and whatever would take the text past
// kNdsChatTextMax bytes, cutting only between characters.
void nds_chat_edit_insert(NdsChatOverlayInput* input, const char* utf8);
enum class NdsChatEditKey : uint8_t { Backspace, Delete, Left, Right, Home, End };
void nds_chat_edit_key(NdsChatOverlayInput* input, NdsChatEditKey key);

// Glyph cell: 5x8 pixels (7 above the baseline, 1 below) in a 6x9 cell.
constexpr int kNdsChatCellWidth = 6;
constexpr int kNdsChatCellHeight = 9;
// A line shows for its show_ms once it has arrived, fading over the last second.
constexpr int64_t kNdsChatFadeMs = 1000;

// Rows of the 8 glyph rows of `cp`, bit 4 = leftmost pixel.
void nds_chat_glyph(uint32_t cp, uint8_t rows[8]);

// Wide glyphs (kana, kanji) the built-in font lacks: 12 rows of 11 pixels,
// bit 0 = leftmost, in a cell twice as wide. A title that has such a font
// sets a source (any thread may call it; false: no glyph for `cp`); the chat
// and the close prompt then draw what it has from U+2000 up, with taller
// lines where one shows.
using NdsWideGlyphSource = bool (*)(uint32_t cp, uint16_t rows[12]);
constexpr int kNdsWideGlyphWidth = 11;
constexpr int kNdsWideGlyphHeight = 12;
constexpr int kNdsChatWideCellHeight = 13;
void nds_chat_set_wide_glyphs(NdsWideGlyphSource source);
bool nds_chat_wide_glyph(uint32_t cp, uint16_t rows[12]);

// Lays out `lines` (oldest first) and `input` over a `width` x `height`
// screen at time `now_ms` (steady_clock ms), clear of the rightmost
// `keep_clear` pixels. Appends to `out`.
void nds_chat_overlay_layout(int width, int height,
                             const std::vector<NdsChatLine>& lines,
                             const NdsChatOverlayInput& input, int64_t now_ms,
                             std::vector<NdsChatOverlayRect>* out,
                             int keep_clear = 0);

// Size of the chat against the screen: 1 = a font pixel is a DS pixel,
// 0.5 = half that, and so on. A title sets a source to tie it to its own UI
// size; without one it is 1. The frontend lays the chat out over a screen of
// (width / scale) x (192 / scale) chat pixels. Clamped to [1/4, 1].
using NdsChatScaleSource = double (*)();
void nds_chat_overlay_set_scale_source(NdsChatScaleSource source);
double nds_chat_overlay_scale();

// For the frontend, once per presented frame: the current chat over a
// `width` x `height` screen, its lines kept clear of the rightmost
// `keep_clear` pixels (the touch buttons, touch_buttons.h). False when
// there is nothing to draw.
bool nds_chat_overlay_frame(int width, int height,
                            std::vector<NdsChatOverlayRect>* out,
                            int keep_clear = 0);
