// touch_buttons.cpp -- see touch_buttons.h.

#include "touch_buttons.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace {

constexpr int kScreenHeight = 192;
constexpr int kNativeWidth = 256;
constexpr int kCell = 2;
static_assert(kNdsTouchButtonWidth == 11 * kCell &&
                  kNdsTouchButtonHeight == kNdsTouchButtonArtRows * kCell,
              "icons are 11 x 9 cells");
constexpr uint32_t kBack = 0xA0000000u;
constexpr uint32_t kLit = 0xFFFFFFFFu;
// A button that is on (a toggle): the other way round.
constexpr uint32_t kActiveBack = 0xE0FFFFFFu;
constexpr uint32_t kActiveLit = 0xFF000000u;
// Extra DS pixels around a button that still count as a press on it.
constexpr float kSlack = 4.0f;
// The top row's distance from the window's top edge, DS pixels: clear of a
// phone's rounded corners and camera.
constexpr int kTopRowMargin = 24;

// Constant-initialized, so a title's static initializer may register first.
std::atomic<const NdsTouchButtonSpec*> g_specs[kNdsTouchButtonMax] = {};
std::atomic<int> g_count{0};
std::atomic<bool> g_shown[kNdsTouchButtonMax] = {};
std::atomic<bool> g_active[kNdsTouchButtonMax] = {};
std::atomic<bool (*)()> g_query[kNdsTouchButtonMax] = {};
std::atomic<int (*)()> g_opacity[kNdsTouchButtonMax] = {};

// Sprite buttons: the setting of each one's place plus 1 (0: no sprite), and
// that place, its centre in native DS pixels, where it has been moved.
std::atomic<int> g_sprite[kNdsTouchButtonMax] = {};
std::atomic<bool> g_placed[kNdsTouchButtonMax] = {};
std::atomic<float> g_place_x[kNdsTouchButtonMax] = {};
std::atomic<float> g_place_y[kNdsTouchButtonMax] = {};
std::atomic<double (*)()> g_sprite_scale{nullptr};
std::atomic<bool (*)(double*, double*, double*, double*)> g_obstacle{nullptr};
// A place in its setting: 1 + the centre's x and y, 12 bits each, from -2048.
constexpr int kPlaceBias = 2048, kPlaceSpan = 4096;
static_assert(kPlaceSpan * kPlaceSpan == kNdsTouchButtonPlaceMax, "places");

// `argb` with its alpha scaled to `percent`.
uint32_t Faded(uint32_t argb, int percent) {
    const uint32_t alpha = (argb >> 24) * static_cast<uint32_t>(percent) / 100;
    return (alpha << 24) | (argb & 0x00FFFFFFu);
}

const NdsTouchButtonSpec kChat = {
    {
        // A speech bubble with three dots.
        "...........",
        "..#######..",
        ".#########.",
        ".##.#.#.##.",
        ".#########.",
        "..#######..",
        "...##......",
        "...#.......",
        "...........",
    },
    NdsTouchButtonPlace::BottomRight,
    0,
    nullptr,
};

const NdsTouchButtonSpec kSend = {
    {
        // An arrow head pointing right.
        "...........",
        "..##.......",
        "..####.....",
        "..######...",
        "..########.",
        "..######...",
        "..####.....",
        "..##.......",
        "...........",
    },
    NdsTouchButtonPlace::BottomRight,
    0,
    nullptr,
};

// As sprites, in DS pixels.
constexpr const char* kFastForwardArt[] = {
    "#...........#",
    "##..........##",
    "###.........###",
    "####........####",
    "#####.......#####",
    "######......######",
    "#######.....#######",
    "########....########",
    "#########...#########",
    "###########.###########",
    "###########.###########",
    "#########...#########",
    "########....########",
    "#######.....#######",
    "######......######",
    "#####.......#####",
    "####........####",
    "###.........###",
    "##..........##",
    "#...........#",
    nullptr,
};

const NdsTouchButtonSpec kFastForward = {
    {
        // Two arrow heads pointing right.
        "...........",
        ".#....#....",
        ".##...##...",
        ".###..###..",
        ".####.####.",
        ".###..###..",
        ".##...##...",
        ".#....#....",
        "...........",
    },
    NdsTouchButtonPlace::TopCenterLast,
    0,
    nullptr,
    false,
    nullptr,
    0,
    kFastForwardArt,
};

constexpr const char* kScreenshotArt[] = {
    ".........########",
    "........##########",
    "..###...##########",
    "..###...##########",
    ".########################",
    "##########################",
    "##########......#####..###",
    "#########..####..#########",
    "########..######..########",
    "#######..########..#######",
    "#######..########..#######",
    "#######.##########.#######",
    "#######..########..#######",
    "#######..########..#######",
    "########..######..########",
    "#########..####..#########",
    "##########......##########",
    "##########################",
    ".########################",
    nullptr,
};

const NdsTouchButtonSpec kScreenshot = {
    {
        // A camera.
        "...........",
        "....###....",
        "..#######..",
        "..##...##..",
        "..#.###.#..",
        "..#.###.#..",
        "..##...##..",
        "..#######..",
        "...........",
    },
    NdsTouchButtonPlace::TopCenterNext,
    0,
    nullptr,
    false,
    nullptr,
    0,
    kScreenshotArt,
};

// A button's opacity, in percent.
int Opacity(int id) {
    int (*opacity)() = g_opacity[id].load(std::memory_order_acquire);
    return std::clamp(opacity ? opacity() : 100, 0, 100);
}

struct Box {
    int id;
    float x, y, w, h;
    bool sprite;
};

// Whether a point is on a button, with the room around it.
bool Contains(const Box& b, float x, float y) {
    return x >= b.x - kSlack && x < b.x + b.w + kSlack && y >= b.y - kSlack &&
           y < b.y + b.h + kSlack;
}

// A sprite's colours: the edge the light falls on, the two halves of the
// middle, the far edge, the outline.
struct SpriteColours {
    uint32_t light, upper, lower, dark, outline;
};
constexpr SpriteColours kSpriteColours = {
    0xFFEEFFFFu, 0xFFCDEEFFu, 0xFFBDDEF6u, 0xFF8BC5EEu, 0xFF5A7383u};
// One that is on.
constexpr SpriteColours kSpriteActiveColours = {
    0xFFFFF6CDu, 0xFFFFD562u, 0xFFFFC541u, 0xFFF69C18u, 0xFF834A00u};

// A button's art as a sprite: smoothed to two pixels a cell (Scale2x), unless
// it has finer art, centred, shaded from the top left and outlined.
struct Sprite {
    uint32_t pixels[kNdsTouchButtonSprite][kNdsTouchButtonSprite];
};
Sprite MakeSprite(const NdsTouchButtonSpec& spec, const SpriteColours& colours) {
    constexpr int kSize = kNdsTouchButtonSprite, kColumns = 11;
    auto cell = [&](int c, int r) {
        if (r < 0 || r >= kNdsTouchButtonArtRows || c < 0 || c >= kColumns)
            return false;
        const char* row = spec.art[r];
        return row && c < static_cast<int>(std::strlen(row)) && row[c] == '#';
    };
    bool lit[kSize][kSize] = {};
    constexpr int kLeft = (kSize - kColumns * 2) / 2;
    constexpr int kTop = (kSize - kNdsTouchButtonArtRows * 2) / 2;
    int fine_rows = 0, fine_columns = 0;
    for (; spec.sprite_art && spec.sprite_art[fine_rows]; ++fine_rows)
        fine_columns = std::max(
            fine_columns,
            static_cast<int>(std::strlen(spec.sprite_art[fine_rows])));
    for (int r = 0; r < fine_rows; ++r) {
        const char* row = spec.sprite_art[r];
        const int y = (kSize - fine_rows) / 2 + r;
        for (int c = 0; row[c]; ++c) {
            const int x = (kSize - fine_columns) / 2 + c;
            if (x >= 0 && x < kSize && y >= 0 && y < kSize)
                lit[y][x] = row[c] == '#';
        }
    }
    for (int r = 0; !fine_rows && r < kNdsTouchButtonArtRows; ++r) {
        for (int c = 0; c < kColumns; ++c) {
            const bool own = cell(c, r);
            const bool up = cell(c, r - 1), down = cell(c, r + 1);
            const bool left = cell(c - 1, r), right = cell(c + 1, r);
            // With one value of two, both tests hold only at a corner.
            const bool corner = up != down && left != right;
            const int x = kLeft + c * 2, y = kTop + r * 2;
            lit[y][x] = corner && left == up ? up : own;
            lit[y][x + 1] = corner && right == up ? up : own;
            lit[y + 1][x] = corner && left == down ? down : own;
            lit[y + 1][x + 1] = corner && right == down ? down : own;
        }
    }
    auto at = [&](int x, int y) {
        return x >= 0 && x < kSize && y >= 0 && y < kSize && lit[y][x];
    };
    Sprite sprite{};
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const bool left = at(x - 1, y), right = at(x + 1, y);
            const bool up = at(x, y - 1), down = at(x, y + 1);
            uint32_t argb = 0;
            if (!lit[y][x])
                argb = left || right || up || down ? colours.outline : 0;
            else if (!up || !left)
                argb = colours.light;
            else if (!down || !right)
                argb = colours.dark;
            else
                argb = y < kSize / 2 ? colours.upper : colours.lower;
            sprite.pixels[y][x] = argb;
        }
    }
    return sprite;
}

// Keeps a sprite's centre in the frame, off an inset beside the screen and off
// the title's obstacle. Worked out from the place it was given each time, so the button goes back when
// there is room again.
void KeepClear(int ds_width, const NdsTouchButtonFrame& frame, double reach,
               double* x, double* y) {
    const double x0 = frame.left + reach;
    const double x1 = std::max(ds_width + frame.right - reach, x0);
    const double y0 = frame.top + reach;
    const double y1 = std::max(frame.bottom - reach, y0);
    *x = std::clamp(*x, x0, x1);
    *y = std::clamp(*y, y0, y1);
    // Out of a rect by the nearest side with room for it.
    auto keep_off = [&](double rx0, double ry0, double rx1, double ry1) {
        rx0 -= reach;
        ry0 -= reach;
        rx1 += reach;
        ry1 += reach;
        const double cx = *x, cy = *y;
        if (cx <= rx0 || cx >= rx1 || cy <= ry0 || cy >= ry1) return;
        const double sides[][2] = {{rx0, cy}, {rx1, cy}, {cx, ry0}, {cx, ry1}};
        double nearest = 1e9;
        for (const auto& side : sides) {
            if (side[0] < x0 || side[0] > x1 || side[1] < y0 || side[1] > y1)
                continue;
            const double distance =
                std::abs(side[0] - cx) + std::abs(side[1] - cy);
            if (distance < nearest) {
                nearest = distance;
                *x = side[0];
                *y = side[1];
            }
        }
    };
    if (frame.inset_beside && frame.inset_w > 0)
        keep_off(frame.inset_x, frame.inset_y, frame.inset_x + frame.inset_w,
                 frame.inset_y + frame.inset_h);
    auto* obstacle = g_obstacle.load(std::memory_order_acquire);
    double ox0 = 0, oy0 = 0, ox1 = 0, oy1 = 0;
    if (!obstacle || !obstacle(&ox0, &oy0, &ox1, &oy1)) return;
    const double native = (ds_width - kNativeWidth) / 2;
    keep_off(ox0 + native, oy0, ox1 + native, oy1);
}

// A top row place's position in the row, -1 for any other place.
int TopSlot(NdsTouchButtonPlace place) {
    switch (place) {
        case NdsTouchButtonPlace::TopCenter: return 0;
        case NdsTouchButtonPlace::TopCenterNext: return 1;
        case NdsTouchButtonPlace::TopCenterLast: return 2;
        default: return -1;
    }
}

// The shown buttons and where they sit; returns how many.
int Boxes(int ds_width, const NdsTouchButtonFrame& frame,
          Box out[kNdsTouchButtonMax]) {
    const int count = g_count.load(std::memory_order_acquire);
    int n = 0, row = 0;
    int top[3] = {};  // whether each place of the top row shows
    for (int id = 0; id < count && id < kNdsTouchButtonMax; ++id) {
        const NdsTouchButtonSpec* spec =
            g_specs[id].load(std::memory_order_acquire);
        const int slot = spec ? TopSlot(spec->place) : -1;
        if (slot >= 0 && g_shown[id].load(std::memory_order_acquire))
            top[slot] = 1;
    }
    for (int id = 0; id < count && id < kNdsTouchButtonMax; ++id) {
        const NdsTouchButtonSpec* spec =
            g_specs[id].load(std::memory_order_acquire);
        if (!spec || !g_shown[id].load(std::memory_order_acquire)) continue;
        const bool sprite = nds_touch_button_is_sprite(id);
        const double side =
            sprite ? kNdsTouchButtonSprite * nds_touch_buttons_sprite_scale()
                   : 0.0;
        const double w = sprite ? side : kNdsTouchButtonWidth;
        const double h = sprite ? side : kNdsTouchButtonHeight;
        double x = kNdsTouchButtonMargin;
        // Left and right ones sit a third of the way down, not halfway.
        double y = kScreenHeight / 3 - h / 2;
        switch (spec->place) {
            case NdsTouchButtonPlace::BottomRight:
                x = ds_width - (++row) * (w + kNdsTouchButtonMargin);
                y = frame.bottom - kNdsTouchButtonMargin - h;
                // Over the inset: above it.
                if (frame.inset_w > 0 && x < frame.inset_x + frame.inset_w &&
                    x + w > frame.inset_x &&
                    y < frame.inset_y + frame.inset_h && y + h > frame.inset_y)
                    y = frame.inset_y - kNdsTouchButtonMargin - h;
                break;
            case NdsTouchButtonPlace::LeftMiddle:
                break;
            case NdsTouchButtonPlace::RightMiddle:
                x = ds_width - kNdsTouchButtonMargin - w;
                break;
            case NdsTouchButtonPlace::TopCenter:
            case NdsTouchButtonPlace::TopCenterNext:
            case NdsTouchButtonPlace::TopCenterLast: {
                // One row of the shown ones, centred as a whole. One dragged
                // elsewhere keeps its room, so the others stay put.
                const int slot = TopSlot(spec->place);
                int before = 0, shown = 0;
                for (int i = 0; i < 3; ++i) {
                    shown += top[i];
                    if (i < slot) before += top[i];
                }
                x = std::floor((ds_width - shown * w -
                                (shown - 1) * kNdsTouchButtonMargin) / 2) +
                    before * (w + kNdsTouchButtonMargin);
                y = frame.top + kTopRowMargin;
                break;
            }
            case NdsTouchButtonPlace::BottomCenter:
                x = std::floor((ds_width - w) / 2);
                y = frame.bottom - kNdsTouchButtonMargin - h;
                break;
        }
        if (sprite) {
            double cx = x + w / 2, cy = y + h / 2;
            if (g_placed[id].load(std::memory_order_acquire)) {
                cx = g_place_x[id].load(std::memory_order_relaxed) +
                     (ds_width - kNativeWidth) / 2;
                cy = g_place_y[id].load(std::memory_order_relaxed);
            }
            KeepClear(ds_width, frame, side / 2, &cx, &cy);
            x = cx - w / 2;
            y = cy - h / 2;
        } else if (x < 0) {
            continue;
        }
        out[n++] = {id, float(x), float(y), float(w), float(h), sprite};
    }
    return n;
}

}  // namespace

int nds_touch_button_register(const NdsTouchButtonSpec* spec) {
    if (!spec) return -1;
    int id = g_count.load(std::memory_order_relaxed);
    do {
        if (id >= kNdsTouchButtonMax) return -1;
    } while (!g_count.compare_exchange_weak(id, id + 1,
                                            std::memory_order_acq_rel));
    g_specs[id].store(spec, std::memory_order_release);
    return id;
}

const NdsTouchButtonSpec* nds_touch_button_spec(int id) {
    if (id < 0 || id >= kNdsTouchButtonMax) return nullptr;
    return g_specs[id].load(std::memory_order_acquire);
}

int nds_touch_button_chat() {
    static const int id = nds_touch_button_register(&kChat);
    return id;
}

int nds_touch_button_send() {
    static const int id = nds_touch_button_register(&kSend);
    return id;
}

int nds_touch_button_fast_forward() {
    static const int id = nds_touch_button_register(&kFastForward);
    return id;
}

int nds_touch_button_screenshot() {
    static const int id = nds_touch_button_register(&kScreenshot);
    return id;
}

void nds_touch_button_set_query(int id, bool (*shown)()) {
    if (id >= 0 && id < kNdsTouchButtonMax)
        g_query[id].store(shown, std::memory_order_release);
}

void nds_touch_button_set_opacity_query(int id, int (*opacity)()) {
    if (id >= 0 && id < kNdsTouchButtonMax)
        g_opacity[id].store(opacity, std::memory_order_release);
}

void nds_touch_button_set_active(int id, bool active) {
    if (id >= 0 && id < kNdsTouchButtonMax)
        g_active[id].store(active, std::memory_order_release);
}

void nds_touch_button_set_shown(int id, bool shown) {
    if (id >= 0 && id < kNdsTouchButtonMax)
        g_shown[id].store(shown, std::memory_order_release);
}

bool nds_touch_button_shown(int id) {
    return id >= 0 && id < kNdsTouchButtonMax &&
           g_shown[id].load(std::memory_order_acquire);
}

void nds_touch_buttons_update() {
    const int count = g_count.load(std::memory_order_acquire);
    for (int id = 0; id < count && id < kNdsTouchButtonMax; ++id) {
        const NdsTouchButtonSpec* spec =
            g_specs[id].load(std::memory_order_acquire);
        bool (*shown)() = g_query[id].load(std::memory_order_acquire);
        if (!shown && spec) shown = spec->shown;
        if (spec && shown)
            g_shown[id].store(shown(), std::memory_order_release);
    }
}

void nds_touch_buttons_layout(int ds_width,
                              std::vector<NdsTouchButtonRect>* out) {
    nds_touch_buttons_layout(ds_width, NdsTouchButtonFrame{}, out);
}

void nds_touch_buttons_layout(int ds_width, const NdsTouchButtonFrame& frame,
                              std::vector<NdsTouchButtonRect>* out) {
    Box boxes[kNdsTouchButtonMax];
    const int n = Boxes(ds_width, frame, boxes);
    for (int i = 0; i < n; ++i) {
        const Box& b = boxes[i];
        if (b.sprite) continue;
        const int left = static_cast<int>(b.x), top = static_cast<int>(b.y);
        const bool active = g_active[b.id].load(std::memory_order_acquire);
        const int percent = Opacity(b.id);
        const uint32_t back = Faded(active ? kActiveBack : kBack, percent);
        const uint32_t lit = Faded(active ? kActiveLit : kLit, percent);
        out->push_back({left, top, kNdsTouchButtonWidth, kNdsTouchButtonHeight,
                        back});
        const NdsTouchButtonSpec* spec = nds_touch_button_spec(b.id);
        for (int r = 0; r < kNdsTouchButtonArtRows; ++r) {
            const char* row = spec->art[r];
            if (!row) continue;
            const int len = static_cast<int>(std::strlen(row));
            for (int c = 0; c < len && c < 11;) {
                if (row[c] != '#') { ++c; continue; }
                int run = 1;
                while (c + run < len && c + run < 11 && row[c + run] == '#')
                    ++run;
                out->push_back({left + c * kCell, top + r * kCell,
                                run * kCell, kCell, lit});
                c += run;
            }
        }
    }
}

bool nds_touch_buttons_any() {
    const int count = g_count.load(std::memory_order_acquire);
    for (int id = 0; id < count && id < kNdsTouchButtonMax; ++id)
        if (g_specs[id].load(std::memory_order_acquire) &&
            g_shown[id].load(std::memory_order_acquire))
            return true;
    return false;
}

int nds_touch_buttons_extent() {
    const int count = g_count.load(std::memory_order_acquire);
    int row = 0;
    for (int id = 0; id < count && id < kNdsTouchButtonMax; ++id) {
        const NdsTouchButtonSpec* spec =
            g_specs[id].load(std::memory_order_acquire);
        if (spec && spec->place == NdsTouchButtonPlace::BottomRight &&
            g_shown[id].load(std::memory_order_acquire))
            ++row;
    }
    return row ? kNdsTouchButtonMargin +
                     row * (kNdsTouchButtonWidth + kNdsTouchButtonMargin)
               : 0;
}

int nds_touch_buttons_hit(int ds_width, float x, float y) {
    return nds_touch_buttons_hit(ds_width, NdsTouchButtonFrame{}, x, y);
}

int nds_touch_buttons_hit(int ds_width, const NdsTouchButtonFrame& frame,
                          float x, float y) {
    if (x < static_cast<float>(frame.left) ||
        x >= static_cast<float>(ds_width + frame.right) ||
        y < static_cast<float>(frame.top) ||
        y >= static_cast<float>(frame.bottom))
        return -1;
    Box boxes[kNdsTouchButtonMax];
    const int n = Boxes(ds_width, frame, boxes);
    int best = -1;
    float best_distance = 0.0f;
    for (int i = 0; i < n; ++i) {
        const Box& b = boxes[i];
        if (!Contains(b, x, y)) continue;
        const float dx = x - (b.x + b.w / 2);
        const float dy = y - (b.y + b.h / 2);
        const float distance = dx * dx + dy * dy;
        if (best < 0 || distance < best_distance) {
            best = b.id;
            best_distance = distance;
        }
    }
    return best;
}

void nds_touch_button_set_sprite(int id, int setting) {
    if (id >= 0 && id < kNdsTouchButtonMax && setting >= 0)
        g_sprite[id].store(setting + 1, std::memory_order_release);
}

int nds_touch_button_place_setting(int id) {
    return id >= 0 && id < kNdsTouchButtonMax
               ? g_sprite[id].load(std::memory_order_acquire) - 1
               : -1;
}

bool nds_touch_button_is_sprite(int id) {
    return nds_touch_button_place_setting(id) >= 0;
}

void nds_touch_button_set_place(int id, int value) {
    if (id < 0 || id >= kNdsTouchButtonMax) return;
    double x = 0, y = 0;
    const bool placed = nds_touch_button_unpack_place(value, &x, &y);
    if (placed) {
        g_place_x[id].store(float(x), std::memory_order_relaxed);
        g_place_y[id].store(float(y), std::memory_order_relaxed);
    }
    g_placed[id].store(placed, std::memory_order_release);
}

int nds_touch_button_place(int id) {
    if (id < 0 || id >= kNdsTouchButtonMax ||
        !g_placed[id].load(std::memory_order_acquire))
        return 0;
    return nds_touch_button_pack_place(
        g_place_x[id].load(std::memory_order_relaxed),
        g_place_y[id].load(std::memory_order_relaxed));
}

int nds_touch_button_pack_place(double x, double y) {
    auto part = [](double v) {
        return std::clamp(static_cast<int>(std::lround(v)) + kPlaceBias, 0,
                          kPlaceSpan - 1);
    };
    return 1 + part(x) * kPlaceSpan + part(y);
}

bool nds_touch_button_unpack_place(int value, double* x, double* y) {
    if (value <= 0) return false;
    *x = (value - 1) / kPlaceSpan - kPlaceBias;
    *y = (value - 1) % kPlaceSpan - kPlaceBias;
    return true;
}

void nds_touch_buttons_set_sprite_scale(double (*scale)()) {
    g_sprite_scale.store(scale, std::memory_order_release);
}

double nds_touch_buttons_sprite_scale() {
    double (*source)() = g_sprite_scale.load(std::memory_order_acquire);
    const double scale = source ? source() : 1.0;
    if (!(scale > 0.25)) return 0.25;  // also NaN
    return scale < 1.0 ? scale : 1.0;
}

void nds_touch_buttons_set_obstacle(bool (*rect)(double*, double*, double*,
                                                 double*)) {
    g_obstacle.store(rect, std::memory_order_release);
}

bool nds_touch_buttons_sprites_any() {
    for (int id = 0; id < kNdsTouchButtonMax; ++id)
        if (nds_touch_button_shown(id) && nds_touch_button_is_sprite(id))
            return true;
    return false;
}

void nds_touch_buttons_sprites_reach(int ds_width,
                                     const NdsTouchButtonFrame& frame,
                                     int* left, int* right) {
    *left = *right = 0;
    Box boxes[kNdsTouchButtonMax];
    const int n = Boxes(ds_width, frame, boxes);
    for (int i = 0; i < n; ++i) {
        const Box& b = boxes[i];
        if (!b.sprite) continue;
        *left = std::max(*left, static_cast<int>(std::ceil(-b.x)));
        *right = std::max(
            *right, static_cast<int>(std::ceil(b.x + b.w - float(ds_width))));
    }
}

void nds_touch_buttons_sprites(int ds_width, const NdsTouchButtonFrame& frame,
                               NdsTouchButtonSprites* out) {
    // Made once each; only the frontend thread draws.
    static const NdsTouchButtonSpec* made[kNdsTouchButtonMax] = {};
    static Sprite sprites[kNdsTouchButtonMax][2];
    const double scale = nds_touch_buttons_sprite_scale();
    out->width = static_cast<int>(std::lround(ds_width / scale));
    out->height = static_cast<int>(std::lround(kScreenHeight / scale));
    out->rects.clear();
    Box boxes[kNdsTouchButtonMax];
    const int n = Boxes(ds_width, frame, boxes);
    for (int i = 0; i < n; ++i) {
        const Box& b = boxes[i];
        if (!b.sprite) continue;
        const NdsTouchButtonSpec* spec = nds_touch_button_spec(b.id);
        if (made[b.id] != spec) {
            made[b.id] = spec;
            sprites[b.id][0] = MakeSprite(*spec, kSpriteColours);
            sprites[b.id][1] = MakeSprite(*spec, kSpriteActiveColours);
        }
        const bool active = g_active[b.id].load(std::memory_order_acquire);
        const Sprite& sprite = sprites[b.id][active ? 1 : 0];
        const int percent = Opacity(b.id);
        const int left = static_cast<int>(std::lround(b.x / scale));
        const int top = static_cast<int>(std::lround(b.y / scale));
        for (int y = 0; y < kNdsTouchButtonSprite; ++y) {
            const uint32_t* row = sprite.pixels[y];
            for (int x = 0; x < kNdsTouchButtonSprite;) {
                int run = 1;
                while (x + run < kNdsTouchButtonSprite && row[x + run] == row[x])
                    ++run;
                if (row[x])
                    out->rects.push_back(
                        {left + x, top + y, run, 1, Faded(row[x], percent)});
                x += run;
            }
        }
    }
}

bool nds_touch_button_contains(int id, int ds_width,
                               const NdsTouchButtonFrame& frame, float x,
                               float y) {
    Box boxes[kNdsTouchButtonMax];
    const int n = Boxes(ds_width, frame, boxes);
    for (int i = 0; i < n; ++i)
        if (boxes[i].id == id) return Contains(boxes[i], x, y);
    return false;
}

void nds_touch_button_drag(int id, int ds_width,
                           const NdsTouchButtonFrame& frame, float x, float y,
                           double seconds) {
    if (!nds_touch_button_is_sprite(id)) return;
    Box boxes[kNdsTouchButtonMax];
    const int n = Boxes(ds_width, frame, boxes);
    for (int i = 0; i < n; ++i) {
        const Box& b = boxes[i];
        if (b.id != id) continue;
        // Halfway to the pointer every 30th of a second.
        const double step = 1.0 - std::pow(0.5, std::max(seconds, 0.0) * 30.0);
        double cx = b.x + b.w / 2, cy = b.y + b.h / 2;
        cx += (x - cx) * step;
        cy += (y - cy) * step;
        KeepClear(ds_width, frame, b.w / 2, &cx, &cy);
        g_place_x[id].store(float(cx - (ds_width - kNativeWidth) / 2),
                            std::memory_order_relaxed);
        g_place_y[id].store(float(cy), std::memory_order_relaxed);
        g_placed[id].store(true, std::memory_order_release);
        return;
    }
}
