#include "title_settings.h"
#include "gpu3d.h"
#include "scheduler.h"
#include "spu.h"

#include "io.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>

namespace {

struct Entry {
    const NdsTitleSetting* setting;
    std::atomic<int> value;
};

// A deque keeps the atomics in place as the registry grows. Built from
// static initializers, so it is a function-local static.
std::deque<Entry>& registry() {
    static std::deque<Entry> entries;
    return entries;
}

std::atomic<int> g_display_height{0};
// -1, or y << 16 | x.
std::atomic<int> g_pointer_hover{-1};

bool accepts(const NdsTitleSetting& s, int value) {
    if (s.choices && s.choice_count) {
        for (size_t i = 0; i < s.choice_count; ++i) {
            const int v = s.choice_values ? s.choice_values[i]
                                          : s.minimum + static_cast<int>(i);
            if (v == value) return true;
        }
        return false;
    }
    return value >= s.minimum && value <= s.maximum;
}

}  // namespace

int nds_title_setting_register(const NdsTitleSetting* setting) {
    std::deque<Entry>& entries = registry();
    entries.emplace_back();
    entries.back().setting = setting;
    entries.back().value.store(setting->default_value,
                               std::memory_order_relaxed);
    return static_cast<int>(entries.size() - 1);
}

int nds_title_setting_value(int id) {
    return registry()[static_cast<size_t>(id)].value.load(
        std::memory_order_relaxed);
}

size_t nds_title_setting_count() { return registry().size(); }

const NdsTitleSetting* nds_title_setting_at(int id) {
    if (id < 0 || static_cast<size_t>(id) >= registry().size()) return nullptr;
    return registry()[static_cast<size_t>(id)].setting;
}

int nds_title_setting_find(const char* key) {
    if (!key) return -1;
    const std::deque<Entry>& entries = registry();
    for (size_t i = 0; i < entries.size(); ++i) {
        if (std::strcmp(entries[i].setting->key, key) == 0)
            return static_cast<int>(i);
    }
    return -1;
}

bool nds_title_setting_set(int id, int value) {
    const NdsTitleSetting* setting = nds_title_setting_at(id);
    if (!setting || !accepts(*setting, value)) return false;
    registry()[static_cast<size_t>(id)].value.store(
        value, std::memory_order_relaxed);
    return true;
}

namespace {
std::atomic<bool> g_setting_save{false};
}  // namespace

bool nds_title_setting_keep(int id, int value) {
    if (!nds_title_setting_set(id, value)) return false;
    g_setting_save.store(true, std::memory_order_release);
    return true;
}

bool nds_title_setting_take_save() {
    return g_setting_save.exchange(false, std::memory_order_acquire);
}

namespace {
struct ZoomBinding {
    int value_id = -1;
    int mode_id = -1;
    int active_mode_value = 0;
};
ZoomBinding g_zoom_binding;
}  // namespace

void nds_title_set_zoom_binding(int value_id, int mode_id,
                                int active_mode_value) {
    g_zoom_binding = {value_id, mode_id, active_mode_value};
}

bool nds_title_zoom_add(int delta) {
    const ZoomBinding b = g_zoom_binding;
    const NdsTitleSetting* setting = nds_title_setting_at(b.value_id);
    if (!setting || delta == 0) return false;
    if (nds_title_setting_value(b.mode_id) != b.active_mode_value)
        return false;
    const int current = nds_title_setting_value(b.value_id);
    long next = static_cast<long>(current) + delta;
    if (next < setting->minimum) next = setting->minimum;
    if (next > setting->maximum) next = setting->maximum;
    if (next == current) return false;
    return nds_title_setting_set(b.value_id, static_cast<int>(next));
}

int nds_title_zoom_value() {
    const ZoomBinding b = g_zoom_binding;
    if (!nds_title_setting_at(b.value_id)) return -1;
    if (nds_title_setting_value(b.mode_id) != b.active_mode_value) return -1;
    return nds_title_setting_value(b.value_id);
}

namespace {
std::atomic<NdsTitleWheelHandler> g_wheel_handler{nullptr};
}  // namespace

void nds_title_set_wheel_handler(NdsTitleWheelHandler handler) {
    g_wheel_handler.store(handler, std::memory_order_relaxed);
}

bool nds_title_wheel(float up) {
    const NdsTitleWheelHandler handler =
        g_wheel_handler.load(std::memory_order_relaxed);
    return handler && handler(up);
}

namespace {
std::atomic<NdsTitleStackedLayoutQuery> g_stacked_layout_query{nullptr};
std::atomic<int> g_title_language{-1};
}  // namespace

void nds_title_set_language(int code) {
    g_title_language.store(code >= 0 && code < 8 ? code : -1,
                           std::memory_order_relaxed);
}

int nds_title_language() {
    return g_title_language.load(std::memory_order_relaxed);
}

void nds_title_set_stacked_layout_query(NdsTitleStackedLayoutQuery query) {
    g_stacked_layout_query.store(query, std::memory_order_relaxed);
}

bool nds_title_stacked_layout_wanted() {
    const NdsTitleStackedLayoutQuery query =
        g_stacked_layout_query.load(std::memory_order_relaxed);
    return query && query();
}

namespace {
std::atomic<NdsTitleMainScreenQuery> g_main_screen_query{nullptr};
}  // namespace

void nds_title_set_main_screen_query(NdsTitleMainScreenQuery query) {
    g_main_screen_query.store(query, std::memory_order_relaxed);
}

int nds_title_main_screen() {
    const NdsTitleMainScreenQuery query =
        g_main_screen_query.load(std::memory_order_relaxed);
    const int screen = query ? query() : -1;
    return screen == 0 || screen == 1 ? screen : -1;
}

namespace {
std::atomic<NdsTitleStackedGapQuery> g_stacked_gap_query{nullptr};
}  // namespace

void nds_title_set_stacked_gap_query(NdsTitleStackedGapQuery query) {
    g_stacked_gap_query.store(query, std::memory_order_relaxed);
}

int nds_title_stacked_gap() {
    const NdsTitleStackedGapQuery query =
        g_stacked_gap_query.load(std::memory_order_relaxed);
    const int gap = query ? query() : 0;
    return gap > 0 ? gap : 0;
}

namespace {
std::atomic<NdsTitleInsetBelowQuery> g_inset_below_query{nullptr};
}  // namespace

void nds_title_set_inset_below_query(NdsTitleInsetBelowQuery query) {
    g_inset_below_query.store(query, std::memory_order_relaxed);
}

bool nds_title_inset_below_wanted() {
    const NdsTitleInsetBelowQuery query =
        g_inset_below_query.load(std::memory_order_relaxed);
    return query && query();
}

namespace {
std::atomic<int> g_second_screen_size{30};
}  // namespace

void nds_title_set_second_screen_size(int percent) {
    g_second_screen_size.store(percent, std::memory_order_relaxed);
}

int nds_title_second_screen_size() {
    return g_second_screen_size.load(std::memory_order_relaxed);
}

namespace {
std::atomic<NdsTitleInsetOverlayQuery> g_inset_overlay_query{nullptr};
}  // namespace

void nds_title_set_inset_overlay_query(NdsTitleInsetOverlayQuery query) {
    g_inset_overlay_query.store(query, std::memory_order_relaxed);
}

int nds_title_inset_overlay(int screen, const uint32_t* pixels, int width,
                            uint32_t* out, NdsTitleInsetPiece* pieces,
                            int* piece_count) {
    *piece_count = 0;
    const NdsTitleInsetOverlayQuery query =
        g_inset_overlay_query.load(std::memory_order_relaxed);
    if (!query || !pixels || !out || width <= 0) return 0;
    const int percent = query(screen, pixels, width, out, pieces, piece_count);
    if (percent <= 0) {
        *piece_count = 0;
        return 0;
    }
    *piece_count = std::clamp(*piece_count, 0, int(kNdsTitleMaxInsetPieces));
    if (*piece_count > 0) return 100;
    return std::clamp(percent, 10, 100);
}

namespace {
std::atomic<NdsTitleInsetCornerQuery> g_inset_corner_query{nullptr};
}  // namespace

void nds_title_set_inset_corner_query(NdsTitleInsetCornerQuery query) {
    g_inset_corner_query.store(query, std::memory_order_relaxed);
}

int nds_title_inset_corner() {
    const NdsTitleInsetCornerQuery query =
        g_inset_corner_query.load(std::memory_order_relaxed);
    return std::clamp(query ? query() : 0, 0, 3);
}

namespace {
std::atomic<NdsTitleWideQuery> g_wide_query{nullptr};
}  // namespace

void nds_title_set_wide_query(NdsTitleWideQuery query) {
    g_wide_query.store(query, std::memory_order_relaxed);
}

bool nds_title_wide_owned() {
    return g_wide_query.load(std::memory_order_relaxed) != nullptr;
}

bool nds_title_wide_wanted() {
    const NdsTitleWideQuery query =
        g_wide_query.load(std::memory_order_relaxed);
    return query && query();
}

int nds_title_wide_width() {
    return nds_gpu3d_output_view_width();
}

int nds_title_wide_height() {
    return nds_gpu3d_output_height();
}

namespace {
std::atomic<NdsTitleSmooth3dQuery> g_smooth_3d_query{nullptr};
}  // namespace

void nds_title_set_smooth_3d_query(NdsTitleSmooth3dQuery query) {
    g_smooth_3d_query.store(query, std::memory_order_relaxed);
}

bool nds_title_smooth_3d_owned() {
    return g_smooth_3d_query.load(std::memory_order_relaxed) != nullptr;
}

namespace {
std::atomic<NdsTitleTurboLimitQuery> g_turbo_limit_query{nullptr};
std::atomic<NdsTitleTurboToggleQuery> g_turbo_toggle_query{nullptr};
}  // namespace

void nds_title_set_turbo_limit_query(NdsTitleTurboLimitQuery query) {
    g_turbo_limit_query.store(query, std::memory_order_relaxed);
}

int nds_title_turbo_limit() {
    const NdsTitleTurboLimitQuery query =
        g_turbo_limit_query.load(std::memory_order_relaxed);
    return query ? query() : 0;
}

void nds_title_set_turbo_toggle_query(NdsTitleTurboToggleQuery query) {
    g_turbo_toggle_query.store(query, std::memory_order_relaxed);
}

bool nds_title_turbo_toggle() {
    const NdsTitleTurboToggleQuery query =
        g_turbo_toggle_query.load(std::memory_order_relaxed);
    return query && query();
}

bool nds_title_smooth_3d_wanted() {
    const NdsTitleSmooth3dQuery query =
        g_smooth_3d_query.load(std::memory_order_relaxed);
    return query && query();
}

int nds_title_display_height() {
    return g_display_height.load(std::memory_order_relaxed);
}

void nds_title_set_display_height(int points) {
    g_display_height.store(points > 0 ? points : 0,
                           std::memory_order_relaxed);
}

bool nds_title_pointer_hover(int* x, int* y) {
    const int packed = g_pointer_hover.load(std::memory_order_relaxed);
    if (packed < 0) return false;
    *x = packed & 0xFFFF;
    *y = packed >> 16;
    return true;
}

void nds_title_set_pointer_hover(int x, int y, bool hovering) {
    g_pointer_hover.store(hovering ? (y << 16 | x) : -1,
                          std::memory_order_relaxed);
}

namespace {
std::atomic<bool> g_right_mouse_held{false};
}  // namespace

bool nds_title_right_mouse_held() {
    return g_right_mouse_held.load(std::memory_order_relaxed);
}

void nds_title_set_right_mouse_held(bool held) {
    g_right_mouse_held.store(held, std::memory_order_relaxed);
}

namespace {
std::atomic<NdsTitleCameraStickQuery> g_camera_stick_query{nullptr};
std::atomic<uint32_t> g_camera_stick_keys{0};  // right << 16 | left
}  // namespace

void nds_title_set_camera_stick(NdsTitleCameraStickQuery query,
                                uint16_t left_keys, uint16_t right_keys) {
    g_camera_stick_keys.store(uint32_t{right_keys} << 16 | left_keys,
                              std::memory_order_relaxed);
    g_camera_stick_query.store(query, std::memory_order_relaxed);
}

bool nds_title_camera_stick(uint16_t* left_keys, uint16_t* right_keys) {
    const NdsTitleCameraStickQuery query =
        g_camera_stick_query.load(std::memory_order_relaxed);
    if (!query || !query()) return false;
    const uint32_t keys = g_camera_stick_keys.load(std::memory_order_relaxed);
    *left_keys = static_cast<uint16_t>(keys & 0xFFFF);
    *right_keys = static_cast<uint16_t>(keys >> 16);
    return true;
}

namespace {
// bit 32 = active, then int16 y << 16 | uint16 x.
std::atomic<uint64_t> g_left_stick{0};
}  // namespace

bool nds_title_left_stick(int* x, int* y) {
    const uint64_t v = g_left_stick.load(std::memory_order_relaxed);
    if (!(v >> 32)) return false;
    *x = static_cast<int16_t>(v & 0xFFFF);
    *y = static_cast<int16_t>((v >> 16) & 0xFFFF);
    return true;
}

void nds_title_set_left_stick(int x, int y, bool active) {
    auto axis = [](int v) {
        v = v < -32767 ? -32767 : v > 32767 ? 32767 : v;
        return static_cast<uint64_t>(static_cast<uint16_t>(v));
    };
    g_left_stick.store(active ? (uint64_t{1} << 32 | axis(y) << 16 | axis(x))
                              : 0,
                       std::memory_order_relaxed);
}

namespace {
// -1, or y << 16 | x.
std::atomic<int> g_top_pointer{-1};
// count << 32 | y << 16 | x of the latest click.
std::atomic<uint64_t> g_top_click{0};
}  // namespace

bool nds_title_top_pointer(int* x, int* y) {
    const int packed = g_top_pointer.load(std::memory_order_relaxed);
    if (packed < 0) return false;
    *x = packed & 0xFFFF;
    *y = packed >> 16;
    return true;
}

unsigned nds_title_top_click(int* x, int* y) {
    const uint64_t v = g_top_click.load(std::memory_order_relaxed);
    *x = static_cast<int>(v & 0xFFFF);
    *y = static_cast<int>((v >> 16) & 0xFFFF);
    return static_cast<unsigned>(v >> 32);
}

void nds_title_set_top_pointer(int x, int y, bool over) {
    g_top_pointer.store(over ? (y << 16 | x) : -1, std::memory_order_relaxed);
}

void nds_title_note_top_click(int x, int y) {
    const uint64_t old = g_top_click.load(std::memory_order_relaxed);
    const uint64_t count = ((old >> 32) + 1) & 0xFFFFFFFFu;
    g_top_click.store(count << 32 | static_cast<uint64_t>(y & 0xFFFF) << 16 |
                          static_cast<uint64_t>(x & 0xFFFF),
                      std::memory_order_relaxed);
}

namespace {
// bit 32 = active, then int16 y << 16 | int16 x.
std::atomic<uint64_t> g_top_drag{0};
}  // namespace

bool nds_title_top_drag(int* x, int* y) {
    const uint64_t v = g_top_drag.load(std::memory_order_relaxed);
    if (!(v >> 32)) return false;
    *x = static_cast<int16_t>(v & 0xFFFF);
    *y = static_cast<int16_t>((v >> 16) & 0xFFFF);
    return true;
}

void nds_title_set_top_drag(int x, int y, bool active) {
    auto coord = [](int v) {
        v = v < -32767 ? -32767 : v > 32767 ? 32767 : v;
        return static_cast<uint64_t>(static_cast<uint16_t>(v));
    };
    g_top_drag.store(active ? (uint64_t{1} << 32 | coord(y) << 16 | coord(x))
                            : 0,
                     std::memory_order_relaxed);
}

namespace {
std::atomic<uint64_t> g_unscaled_touch_rect{0};
}  // namespace

void nds_title_set_unscaled_touch_rect(int x0, int y0, int x1, int y1) {
    auto clamp = [](int v) {
        return static_cast<uint64_t>(v < 0 ? 0 : v > 0xFFFF ? 0xFFFF : v);
    };
    g_unscaled_touch_rect.store(
        clamp(x0) | clamp(y0) << 16 | clamp(x1) << 32 | clamp(y1) << 48,
        std::memory_order_relaxed);
}

bool nds_title_unscaled_touch_rect(int* x0, int* y0, int* x1, int* y1) {
    const uint64_t p = g_unscaled_touch_rect.load(std::memory_order_relaxed);
    *x0 = static_cast<int>(p & 0xFFFF);
    *y0 = static_cast<int>(p >> 16 & 0xFFFF);
    *x1 = static_cast<int>(p >> 32 & 0xFFFF);
    *y1 = static_cast<int>(p >> 48 & 0xFFFF);
    return *x1 > *x0 && *y1 > *y0;
}

namespace {
std::atomic<bool> g_touch_unscaled{false};
}  // namespace

void nds_title_set_arm9_overclock(int multiple) {
    if (multiple > 0) nds_request_arm9_overclock(static_cast<unsigned>(multiple));
}

void nds_title_set_card_speedup(int factor) {
    if (factor > 0) nds_request_card_speedup(static_cast<unsigned>(factor));
}

void nds_title_set_event_windows(bool enabled) {
    nds_request_event_windows(enabled);
}

bool nds_title_audio_catchup(uint32_t tick_system_cycles) {
    return nds_spu_catchup(tick_system_cycles);
}

void nds_title_set_instant_geometry(bool enabled) {
    nds_gpu3d_set_instant_geometry(enabled);
}

void nds_title_wait_gx_test() {
    scheduler_request_gx_test_wait();
}

void nds_title_set_touch_unscaled(bool unscaled) {
    g_touch_unscaled.store(unscaled, std::memory_order_relaxed);
}

bool nds_title_touch_unscaled() {
    return g_touch_unscaled.load(std::memory_order_relaxed);
}

namespace {
std::atomic<bool> g_touch_ui_hit{false};
}  // namespace

void nds_title_set_touch_ui_hit(bool hit) {
    g_touch_ui_hit.store(hit, std::memory_order_relaxed);
}

bool nds_title_touch_ui_hit() {
    return g_touch_ui_hit.load(std::memory_order_relaxed);
}

namespace {
std::atomic<bool> g_touch_stick{false};
std::atomic<bool> g_touch_outside{false};
}  // namespace

void nds_title_set_touch_outside(bool outside) {
    g_touch_outside.store(outside, std::memory_order_relaxed);
}

bool nds_title_touch_outside() {
    return g_touch_outside.load(std::memory_order_relaxed);
}

void nds_title_set_touch_stick(bool stick) {
    g_touch_stick.store(stick, std::memory_order_relaxed);
}

bool nds_title_touch_stick() {
    return g_touch_stick.load(std::memory_order_relaxed);
}

namespace {
// Four int16 (press x, y, pen x, y); every one -32768 when not active (the
// setter clamps the points to +-32767).
constexpr uint64_t kNoStickPoints = 0x8000800080008000ull;
std::atomic<uint64_t> g_touch_stick_points{kNoStickPoints};
}  // namespace

void nds_title_set_touch_stick_points(bool active, int press_x, int press_y,
                                      int pen_x, int pen_y) {
    auto axis = [](int v) {
        return static_cast<uint64_t>(static_cast<uint16_t>(
            static_cast<int16_t>(std::clamp(v, -32767, 32767))));
    };
    g_touch_stick_points.store(
        active ? axis(pen_y) << 48 | axis(pen_x) << 32 | axis(press_y) << 16 |
                     axis(press_x)
               : kNoStickPoints,
        std::memory_order_relaxed);
}

bool nds_title_touch_stick_points(int* press_x, int* press_y, int* pen_x,
                                  int* pen_y) {
    const uint64_t v = g_touch_stick_points.load(std::memory_order_relaxed);
    if (v == kNoStickPoints) return false;
    if (press_x) *press_x = static_cast<int16_t>(v & 0xFFFF);
    if (press_y) *press_y = static_cast<int16_t>(v >> 16 & 0xFFFF);
    if (pen_x) *pen_x = static_cast<int16_t>(v >> 32 & 0xFFFF);
    if (pen_y) *pen_y = static_cast<int16_t>(v >> 48 & 0xFFFF);
    return true;
}
