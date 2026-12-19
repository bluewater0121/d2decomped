// SPDX-License-Identifier: GPL-3.0-or-later
// Item hover text drawn (the lines: item_text.hpp).
#pragma once

#include "common.hpp"
#include "scene.hpp"

#include <font.hpp>

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace d2d::client {

// A handheld's panels are a page of its second screen (town/handheld_panels.cpp): hover text is not drawn
// where the frame would have it, which is off that page as often as on it. While this points at a list
// the two functions below add their lines to it and draw nothing; the page shows them itself, fitted.
inline std::vector<std::vector<TextLine>>* g_hover_capture = nullptr;

// `text` from (x, y) on `target` (`target_width` wide, the screen's height)
// as game.exe draws it (tbl::colour_lines): starting in `colour`, each piece
// in the palette its colour code gives (Scene::act_colours; with no act
// PL2, the act palette tinted). `baseline`: y is the baseline
// (Font::draw_tinted_baseline). `lead_tint`: the text before its first
// code tinted so instead (a monster's name). `font`: Scene::font when
// null. Returns the x it ends at.
int draw_colour_text(std::vector<std::uint8_t>& target, int target_width, const Scene& scene, int x, int y, std::string_view text, int colour,
                     bool baseline = false, const std::array<std::uint8_t, 3>* lead_tint = nullptr, const d2d::font::Font* font = nullptr);

// Hover text box: lines centred over [x0, x1], bottom on `bottom` (below
// `top` instead when it would leave the screen), on a darkened backdrop.
void draw_hover_text(std::vector<std::uint8_t>& framebuffer, const Scene& scene, const std::vector<TextLine>& lines,
                     int left, int right, int top, int bottom);
// The same lines in a box placed already (rules::hover_box: {left, top,
// right, bottom}), darkened, each line centred in it.
// The lines in a box inside (left, top, width, height) of the frame, clear of the cursor at (avoid_x, avoid_y):
// a handheld's, where the text must fit a 320x240 screen (town/handheld_panels.cpp).
void draw_handheld_hover(std::vector<std::uint8_t>& framebuffer, const Scene& scene, const std::vector<TextLine>& lines,
                         int left, int top, int width, int height, int avoid_x, int avoid_y);
void draw_hover_lines(std::vector<std::uint8_t>& framebuffer, const Scene& scene, const std::vector<TextLine>& lines, const std::array<int, 4>& box);

}  // namespace d2d::client
