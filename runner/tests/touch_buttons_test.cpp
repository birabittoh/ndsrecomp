// touch_buttons_test.cpp -- layout and hit test of the on-screen buttons
// (touch_buttons.h). `touch_buttons_test --print` also prints them as text.

#include "touch_buttons.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

bool require(bool condition, const char* what) {
    if (!condition) std::fprintf(stderr, "FAIL: %s\n", what);
    return condition;
}

const NdsTouchButtonSpec kLeft = {
    {"...........", "....#......", "...##......", "..#######..",
     ".########..", "..#######..", "...##......", "....#......",
     "..........."},
    NdsTouchButtonPlace::LeftMiddle,
    1u << 9,
    nullptr,
};
const NdsTouchButtonSpec kRight = {
    {"...........", "......#....", "......##...", "..#######..",
     "..########.", "..#######..", "......##...", "......#....",
     "..........."},
    NdsTouchButtonPlace::RightMiddle,
    1u << 8,
    nullptr,
};
bool g_extra_shown = false;
const NdsTouchButtonSpec kExtra = {
    {"...........", "...........", "...........", "...#####...",
     "...#####...", "...#####...", "...........", "...........",
     "..........."},
    NdsTouchButtonPlace::BottomRight,
    1u << 0,
    [] { return g_extra_shown; },
};

bool Inside(const std::vector<NdsTouchButtonRect>& rects, size_t first,
            size_t last, int x, int y) {
    for (size_t i = first; i < last; ++i) {
        const auto& r = rects[i];
        if (r.x < x || r.y < y || r.x + r.w > x + 22 || r.y + r.h > y + 18)
            return false;
    }
    return true;
}

bool Test() {
    bool ok = true;
    const int chat = nds_touch_button_chat();
    const int left = nds_touch_button_register(&kLeft);
    const int right = nds_touch_button_register(&kRight);
    const int extra = nds_touch_button_register(&kExtra);
    ok = require(chat == 0 && left == 1 && right == 2 && extra == 3 &&
                     nds_touch_button_chat() == chat &&
                     nds_touch_button_spec(right) == &kRight,
                 "registered") && ok;

    std::vector<NdsTouchButtonRect> out;
    nds_touch_buttons_layout(256, &out);
    ok = require(out.empty() && nds_touch_buttons_extent() == 0 &&
                     nds_touch_buttons_hit(256, 245.0f, 180.0f) == -1,
                 "hidden at first") && ok;

    nds_touch_button_set_shown(chat, true);
    nds_touch_buttons_layout(256, &out);
    ok = require(!out.empty() && out[0].x == 232 && out[0].y == 172 &&
                     out[0].w == 22 && out[0].h == 18 &&
                     Inside(out, 0, out.size(), 232, 172) && out.size() > 1,
                 "chat button bottom right") && ok;
    ok = require(nds_touch_buttons_extent() == 26, "extent") && ok;
    out.clear();
    nds_touch_buttons_layout(342, &out);
    ok = require(!out.empty() && out[0].x == 318, "wide screen") && ok;

    ok = require(nds_touch_buttons_hit(256, 240.0f, 180.0f) == chat &&
                     nds_touch_buttons_hit(256, 255.5f, 191.5f) == chat &&
                     nds_touch_buttons_hit(256, 229.0f, 169.0f) == chat,
                 "hits, with slack") && ok;
    ok = require(nds_touch_buttons_hit(256, 200.0f, 180.0f) == -1 &&
                     nds_touch_buttons_hit(256, 240.0f, 150.0f) == -1 &&
                     nds_touch_buttons_hit(256, 240.0f, 192.0f) == -1 &&
                     nds_touch_buttons_hit(256, 256.0f, 180.0f) == -1,
                 "misses") && ok;

    // The sides (a third of the way down), and a second button in the row, left of the first.
    nds_touch_button_set_shown(chat, false);
    nds_touch_button_set_shown(left, true);
    ok = require(nds_touch_buttons_any() && nds_touch_buttons_extent() == 0,
                 "a side button alone counts as shown") && ok;
    nds_touch_button_set_shown(chat, true);
    nds_touch_button_set_shown(right, true);
    nds_touch_buttons_update();
    ok = require(!nds_touch_button_shown(extra) &&
                     nds_touch_button_shown(chat), "query: hidden") && ok;
    g_extra_shown = true;
    nds_touch_buttons_update();
    ok = require(nds_touch_button_shown(extra), "query: shown") && ok;
    ok = require(nds_touch_buttons_extent() == 50, "row of two") && ok;
    ok = require(nds_touch_buttons_hit(256, 10.0f, 64.0f) == left &&
                     nds_touch_buttons_hit(256, 245.0f, 64.0f) == right &&
                     nds_touch_buttons_hit(256, 215.0f, 180.0f) == extra &&
                     nds_touch_buttons_hit(256, 233.0f, 180.0f) == chat &&
                     nds_touch_buttons_hit(256, 128.0f, 64.0f) == -1,
                 "sides and row") && ok;
    out.clear();
    nds_touch_buttons_layout(256, &out);
    bool sides = false;
    for (const auto& r : out)
        sides |= r.x == 2 && r.y == 55 && r.w == 22 && r.h == 18;
    ok = require(sides, "left middle") && ok;

    for (int id : {chat, left, right})
        nds_touch_button_set_shown(id, false);
    g_extra_shown = false;
    nds_touch_buttons_update();
    out.clear();
    nds_touch_buttons_layout(256, &out);
    ok = require(out.empty() && nds_touch_buttons_hit(256, 240.0f, 180.0f) ==
                                    -1, "hidden again") && ok;

    // The top row: the shown ones centred together, below the edge.
    static const NdsTouchButtonSpec kFirst = {
        {"#"}, NdsTouchButtonPlace::TopCenter, 2, nullptr};
    const int first = nds_touch_button_register(&kFirst);
    const int fast = nds_touch_button_fast_forward();
    const int shot = nds_touch_button_screenshot();
    nds_touch_button_set_shown(first, true);
    ok = require(nds_touch_buttons_hit(256, 128.0f, 32.0f) == first &&
                     nds_touch_buttons_hit(256, 104.0f, 32.0f) == -1 &&
                     nds_touch_buttons_hit(256, 128.0f, 4.0f) == -1,
                 "top row: one alone") && ok;
    nds_touch_button_set_shown(fast, true);
    nds_touch_button_set_shown(shot, true);
    ok = require(nds_touch_buttons_hit(256, 104.0f, 32.0f) == first &&
                     nds_touch_buttons_hit(256, 128.0f, 32.0f) == shot &&
                     nds_touch_buttons_hit(256, 152.0f, 32.0f) == fast,
                 "top row") && ok;

    // A sprite button: drawn apart, dragged, kept in the frame and off the
    // title's obstacle, its place kept in one number.
    nds_touch_buttons_set_sprite_scale([] { return 0.5; });
    nds_touch_button_set_shown(first, false);
    nds_touch_button_set_shown(fast, false);
    nds_touch_button_set_shown(shot, false);
    ok = require(!nds_touch_button_is_sprite(left) &&
                     nds_touch_button_place_setting(left) == -1,
                 "no sprite at first") && ok;
    nds_touch_button_set_sprite(left, 7);
    nds_touch_button_set_shown(left, true);
    const NdsTouchButtonFrame frame;
    NdsTouchButtonSprites sprites;
    nds_touch_buttons_sprites(256, frame, &sprites);
    out.clear();
    nds_touch_buttons_layout(256, &out);
    bool inside = !sprites.rects.empty();
    for (const auto& r : sprites.rects)
        inside &= r.x >= 4 && r.x + r.w <= 36 && r.y >= 112 && r.y + r.h <= 144;
    ok = require(out.empty() && nds_touch_buttons_sprites_any() &&
                     nds_touch_button_place_setting(left) == 7 &&
                     sprites.width == 512 && sprites.height == 384 && inside,
                 "sprite at its own place") && ok;
    ok = require(nds_touch_button_contains(left, 256, frame, 10.0f, 64.0f) &&
                     !nds_touch_button_contains(left, 256, frame, 40.0f, 64.0f),
                 "on and off the sprite") && ok;
    nds_touch_button_drag(left, 256, frame, 110.0f, 64.0f, 1.0 / 30.0);
    ok = require(nds_touch_buttons_hit(256, 60.0f, 64.0f) == left &&
                     nds_touch_buttons_hit(256, 10.0f, 64.0f) == -1,
                 "halfway to the pointer") && ok;
    nds_touch_button_drag(left, 256, frame, 500.0f, -50.0f, 10.0);
    ok = require(nds_touch_buttons_hit(256, 248.0f, 8.0f) == left,
                 "kept in the frame") && ok;
    nds_touch_button_drag(left, 256, frame, 100.0f, 150.0f, 10.0);
    const int place = nds_touch_button_place(left);
    nds_touch_button_set_place(left, 0);
    ok = require(place > 0 && place <= kNdsTouchButtonPlaceMax &&
                     nds_touch_button_place(left) == 0 &&
                     nds_touch_buttons_hit(256, 10.0f, 64.0f) == left,
                 "back to its own place") && ok;
    nds_touch_button_set_place(left, place);
    ok = require(nds_touch_button_place(left) == place &&
                     nds_touch_buttons_hit(256, 100.0f, 150.0f) == left &&
                     nds_touch_buttons_hit(356, 150.0f, 150.0f) == left,
                 "place kept, about the native columns") && ok;
    nds_touch_buttons_set_obstacle(
        [](double* x0, double* y0, double* x1, double* y1) {
            *x0 = 0; *y0 = 100; *x1 = 110; *y1 = 192;
            return true;
        });
    ok = require(nds_touch_buttons_hit(256, 118.0f, 150.0f) == left &&
                     nds_touch_buttons_hit(256, 100.0f, 150.0f) == -1,
                 "off the obstacle") && ok;
    nds_touch_buttons_set_obstacle(nullptr);
    ok = require(nds_touch_buttons_hit(256, 100.0f, 150.0f) == left,
                 "and back") && ok;
    // Out beside the screen, above an inset there but never on it.
    NdsTouchButtonFrame beside;
    beside.left = -20;
    beside.right = 100;
    beside.inset_x = 256;
    beside.inset_y = 117;
    beside.inset_w = 100;
    beside.inset_h = 75;
    beside.inset_beside = true;
    int reach_left = -1, reach_right = -1;
    nds_touch_button_drag(left, 256, beside, 320.0f, 50.0f, 10.0);
    nds_touch_buttons_sprites_reach(256, beside, &reach_left, &reach_right);
    ok = require(nds_touch_buttons_hit(256, beside, 320.0f, 50.0f) == left &&
                     reach_left == 0 && reach_right == 72,
                 "beside the screen") && ok;
    nds_touch_button_drag(left, 256, beside, 320.0f, 125.0f, 10.0);
    ok = require(nds_touch_buttons_hit(256, beside, 320.0f, 109.0f) == left &&
                     nds_touch_buttons_hit(256, beside, 320.0f, 125.0f) == -1,
                 "off the inset beside it") && ok;
    nds_touch_button_drag(left, 256, beside, -50.0f, 50.0f, 10.0);
    nds_touch_buttons_sprites_reach(256, beside, &reach_left, &reach_right);
    ok = require(nds_touch_buttons_hit(256, beside, -12.0f, 50.0f) == left &&
                     reach_left == 20 && reach_right == 0,
                 "left of the screen") && ok;
    return ok;
}

void Print() {
    std::vector<NdsTouchButtonRect> out;
    nds_touch_buttons_layout(256, &out);
    std::vector<std::string> screen(192, std::string(256, ' '));
    for (const auto& r : out)
        for (int y = r.y; y < r.y + r.h; ++y)
            for (int x = r.x; x < r.x + r.w; ++x)
                screen[size_t(y)][size_t(x)] = (r.argb & 0xFFu) ? '#' : '+';
    for (const std::string& row : screen)
        if (row.find_first_not_of(' ') != std::string::npos)
            std::printf("%s\n", row.c_str());
}

// Finer art is drawn a pixel for a pixel, centred, with its outline.
bool TestSpriteArt() {
    static constexpr const char* kArt[] = {"####", "####", nullptr};
    static const NdsTouchButtonSpec kFine = {
        {}, NdsTouchButtonPlace::LeftMiddle, 0, nullptr,
        false, nullptr, 0, kArt,
    };
    const int id = nds_touch_button_register(&kFine);
    for (int other = 0; other < id; ++other)
        nds_touch_button_set_shown(other, false);
    nds_touch_buttons_set_sprite_scale([] { return 1.0; });
    nds_touch_button_set_sprite(id, 8);
    nds_touch_button_set_shown(id, true);
    NdsTouchButtonSprites sprites;
    nds_touch_buttons_sprites(256, NdsTouchButtonFrame{}, &sprites);
    int x0 = 1 << 20, y0 = 1 << 20, x1 = 0, y1 = 0;
    for (const auto& r : sprites.rects) {
        x0 = r.x < x0 ? r.x : x0;
        y0 = r.y < y0 ? r.y : y0;
        x1 = r.x + r.w > x1 ? r.x + r.w : x1;
        y1 = r.y + r.h > y1 ? r.y + r.h : y1;
    }
    nds_touch_button_set_shown(id, false);
    return require(x1 - x0 == 6 && y1 - y0 == 4, "finer sprite art");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--print") == 0) {
        nds_touch_button_set_shown(nds_touch_button_chat(), true);
        nds_touch_button_set_shown(nds_touch_button_register(&kLeft), true);
        nds_touch_button_set_shown(nds_touch_button_register(&kRight), true);
        Print();
        return 0;
    }
    if (!Test() || !TestSpriteArt()) return 1;
    std::printf("touch_buttons_test: ok\n");
    return 0;
}
