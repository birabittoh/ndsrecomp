// status_icon.h -- one small icon a title shows in the top-left corner of the
// window (not of a DS screen), whatever the layout: a status the game itself
// draws on one of its screens, say.
//
// The title hands over the pixels each time it would have drawn it; the icon
// goes away on its own once that stops. The frontend draws it over everything
// the game shows, at the size of DS pixels, like the on-screen buttons.

#pragma once

#include <cstdint>

constexpr int kNdsStatusIconSize = 16;
constexpr int kNdsStatusIconPixels = kNdsStatusIconSize * kNdsStatusIconSize;

// Shows `argb` (kNdsStatusIconPixels, row by row, alpha 0 transparent) for the
// next `show_ms`, in place of what was showing. Any thread.
void nds_status_icon_show(const uint32_t* argb, int show_ms);

// For the frontend: whether it shows now, and its pixels.
bool nds_status_icon_shown();
bool nds_status_icon_pixels(uint32_t out[kNdsStatusIconPixels]);
