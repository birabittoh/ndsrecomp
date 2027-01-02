// touch_buttons.h -- on-screen buttons for what a keyboard or a pad does
// otherwise, so a touchscreen alone (or a mouse) can do it too.
//
// The frontend draws them on every frame, the same on every platform, over
// the top screen (the shown one in the single-screen layout), shown ones
// only. A press on one goes to it and nowhere else (not to the guest): the
// frontend runs the runner's own buttons (the chat), and a button with keys
// holds those DS keys for as long as the press lasts.
//
// The runner registers its buttons, a title its own (from a static
// initializer, like a setting), and either shows or hides them at any time.
//
// Sizes are in DS pixels whatever the title's UI size, so the buttons stay
// big enough for a finger. Like the other overlays, the layout is a list of
// filled rectangles, the same on every presenter.
//
// A title can make a button a sprite (nds_touch_button_set_sprite): shaded,
// outlined art with no box behind it, at a size of the title's, which the
// player can drag around. A tap acts when it is let go; keys are held from the
// press. Leaving the button with the press still down drags it instead.

#pragma once

#include <cstdint>
#include <vector>

// Where a button sits. BottomRight ones make a row from the bottom right
// corner leftwards, in the order they were registered; LeftMiddle and
// RightMiddle sit halfway down the left or right edge, BottomCenter halfway
// along the bottom edge. TopCenter (a title's), TopCenterNext (screenshot)
// and TopCenterLast (fast-forward), one button each, make a row a little below
// the top edge, in that order; the shown ones are centred together, so they
// move when one shows or hides.
enum class NdsTouchButtonPlace : uint8_t {
    BottomRight, LeftMiddle, RightMiddle, TopCenter, BottomCenter,
    TopCenterNext, TopCenterLast
};

// Each button, and the room between buttons and to the screen's edges.
constexpr int kNdsTouchButtonWidth = 22;
constexpr int kNdsTouchButtonHeight = 18;
constexpr int kNdsTouchButtonMargin = 2;
// Icons: rows of 11 cells ('#' lit), 2 x 2 DS pixels each, over the button.
constexpr int kNdsTouchButtonArtRows = 9;

struct NdsTouchButtonSpec {
    const char* art[kNdsTouchButtonArtRows];
    NdsTouchButtonPlace place;
    // DS keys held while it is pressed, KEYINPUT bits (0 A ... 8 R, 9 L);
    // 0 for none.
    uint16_t keys;
    // Whether it shows, asked by nds_touch_buttons_update; nullptr for a
    // button shown and hidden with nds_touch_button_set_shown.
    bool (*shown)();
    // A latch: a tap holds its keys past the press, until the next touch on
    // the touchscreen ends (a pick from a menu those keys bring up) and a
    // few frames more, a second tap on it, or focus loss; drawn as on
    // meanwhile.
    bool latch = false;
    // For a latch: the keys a touchscreen press at (x, y) (DS pixels) adds
    // to its own, instead of the touch, for a pick made with keys (a pad
    // direction); 0, or nullptr, lets the touch through as a touch.
    uint16_t (*touch_keys)(int x, int y) = nullptr;
    // DS keys held while a mouse right click is held on it, instead of its
    // own (never a latch); 0 for a button that ignores right clicks.
    uint16_t right_keys = 0;
    // For a sprite button (nds_touch_button_set_sprite): finer art than
    // `art`, used in its place, rows of DS pixels ('#' lit) up to a null one.
    // At most kNdsTouchButtonSprite - 2 each way, for the outline.
    const char* const* sprite_art = nullptr;
};

constexpr int kNdsTouchButtonMax = 8;
// Registers a button, hidden; `spec` must outlive the program. Returns its
// id, or -1 when full.
int nds_touch_button_register(const NdsTouchButtonSpec* spec);
const NdsTouchButtonSpec* nds_touch_button_spec(int id);

// The runner's chat button: opens the netplay chat (chat_overlay.h).
int nds_touch_button_chat();
// The runner's send button, in the chat button's place while a chat line is
// being typed (in the chat panel or the title's own text entry): sends it.
int nds_touch_button_send();

// The runner's fast-forward button, in the top row: a press turns fast-forward
// on or off (as holding Tab does while held). Hidden unless a title gives
// it a query (nds_touch_button_set_query).
int nds_touch_button_fast_forward();
// The runner's screenshot button, left of the fast-forward one: a press
// takes one, as Print Screen (screenshot.h). Hidden without a query, too.
int nds_touch_button_screenshot();

// Gives a button (one of the runner's, say) a query that
// nds_touch_buttons_update asks in place of its spec's.
void nds_touch_button_set_query(int id, bool (*shown)());

// Gives a button a query for its opacity, in percent (100 when it has
// none), asked by nds_touch_buttons_layout: a title's setting can fade it.
void nds_touch_button_set_opacity_query(int id, int (*opacity)());

// Whether a button draws as on (lit, dark icon), for a toggle.
void nds_touch_button_set_active(int id, bool active);

// Whether a button shows. Safe from any thread.
void nds_touch_button_set_shown(int id, bool shown);
bool nds_touch_button_shown(int id);
// For the frontend, once per frame: asks the buttons with a query.
void nds_touch_buttons_update();

// A sprite button's side, in its own pixels
// (nds_touch_buttons_set_sprite_scale).
constexpr int kNdsTouchButtonSprite = 32;
// Makes a button a sprite. `setting` is the title setting (title_settings.h,
// a hidden one from 0 to kNdsTouchButtonPlaceMax) that keeps where the player
// dragged it, which the frontend loads and saves.
void nds_touch_button_set_sprite(int id, int setting);
bool nds_touch_button_is_sprite(int id);
// That setting, -1 for a button that is no sprite.
int nds_touch_button_place_setting(int id);
// Where the player put a sprite button, as that setting holds it: 0 for its
// own NdsTouchButtonPlace.
constexpr int kNdsTouchButtonPlaceMax = 1 << 24;
void nds_touch_button_set_place(int id, int value);
int nds_touch_button_place(int id);
// The same value for a button a title draws itself: from its centre (native DS
// pixels, x 0 the first of the 256 native columns), and back; false for 0.
int nds_touch_button_pack_place(double x, double y);
bool nds_touch_button_unpack_place(int value, double* x, double* y);
// How many DS pixels a sprite's pixel takes (1 without one), kept within
// 0.25 to 1. Called on the frontend thread.
void nds_touch_buttons_set_sprite_scale(double (*scale)());
// A rect of the screen the sprite buttons keep off (DS pixels, x 0 the first
// of the 256 native columns); false for none. Called on the frontend thread.
void nds_touch_buttons_set_obstacle(bool (*rect)(double* x0, double* y0,
                                                 double* x1, double* y1));

struct NdsTouchButtonRect {
    int x = 0, y = 0, w = 0, h = 0;  // DS pixels
    uint32_t argb = 0;
};

// What the buttons are laid out against, in the screen's DS pixels (y 0 is
// its top line, 192 the one below its last): the window's top and bottom
// edges, which lie beyond the screen's own where the window has bars above or
// below it (a portrait phone), so the top-center buttons sit at the top of the
// window and the bottom-right ones at its bottom; and the rect the title's
// inset (the map, the other screen) covers, which a bottom button moves up
// above rather than hide behind (inset_w 0: none). `left` is the window's left
// edge (0 or less), for the status icon (status_icon.h) too, and `right` how
// far its right edge lies beyond the screen's: a sprite button can be dragged
// out there, the others stay on the screen. `inset_beside`: the inset lies
// beside the screen, not over it, and the sprite buttons keep off it.
struct NdsTouchButtonFrame {
    int left = 0;
    int right = 0;
    int top = 0;
    int bottom = 192;
    int inset_x = 0, inset_y = 0, inset_w = 0, inset_h = 0;
    bool inset_beside = false;
};

// The shown buttons over a `ds_width` x 192 screen, in DS pixels. Appends
// to `out`.
void nds_touch_buttons_layout(int ds_width,
                              std::vector<NdsTouchButtonRect>* out);
// The same against a frame: y goes below 0 or past 192 for a button in the
// bars.
void nds_touch_buttons_layout(int ds_width, const NdsTouchButtonFrame& frame,
                              std::vector<NdsTouchButtonRect>* out);

// Whether any button shows, wherever it sits.
bool nds_touch_buttons_any();

// DS pixels from the screen's right edge that the shown BottomRight row
// takes, margins included; 0 with none shown. Other overlays keep clear.
int nds_touch_buttons_extent();

// The shown button at a point of a `ds_width` x 192 screen (DS pixels),
// with some room around each for a finger (the nearest one wins); -1 when
// none.
int nds_touch_buttons_hit(int ds_width, float x, float y);
int nds_touch_buttons_hit(int ds_width, const NdsTouchButtonFrame& frame,
                          float x, float y);

// The shown sprite buttons, which nds_touch_buttons_layout leaves out: their
// rects are in pixels of a canvas of `width` x `height` over the same screen.
struct NdsTouchButtonSprites {
    int width = 0, height = 0;
    std::vector<NdsTouchButtonRect> rects;
};
void nds_touch_buttons_sprites(int ds_width, const NdsTouchButtonFrame& frame,
                               NdsTouchButtonSprites* out);
bool nds_touch_buttons_sprites_any();
// How many DS pixels the shown sprite buttons reach beyond the screen's left
// and right edges, 0 for none.
void nds_touch_buttons_sprites_reach(int ds_width,
                                     const NdsTouchButtonFrame& frame,
                                     int* left, int* right);
// The sprites' scale, as used.
double nds_touch_buttons_sprite_scale();

// Whether a point is on a given shown button, with the same room around it.
bool nds_touch_button_contains(int id, int ds_width,
                               const NdsTouchButtonFrame& frame, float x,
                               float y);
// Moves a sprite button towards the pointer that drags it, `seconds` after the
// last move.
void nds_touch_button_drag(int id, int ds_width,
                           const NdsTouchButtonFrame& frame, float x, float y,
                           double seconds);
