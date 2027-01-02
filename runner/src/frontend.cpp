#include "frontend.h"
#include "chat_overlay.h"
#include "close_prompt.h"
#include "status_icon.h"
#include "touch_buttons.h"
#include "host_profile.h"
#include "frontend_window_size.h"
#include "frontend_screen_route.h"
#include "arm9_native.h"
#include "cpu_render_handoff.h"
#include "audio_stretch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "battery_save.h"
#include "debug_server.h"
#include "diagnostics.h"
#include "gpu2d.h"
#include "gpu3d.h"
#include "melonds_compute/TextureUpscale.h"
#include "io.h"
#include "profile_report.h"
#include "relative_mouse_touch.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "savestate_slots.h"
#include "spu.h"
#include "title_patches.h"
#include "title_menu.h"
#include "title_save.h"
#include "title_settings.h"
#include "rom_title.h"
#include "title_update.h"
#include "discord_rpc.h"
#include "title_presence.h"
#include "update/self_update.h"
#if defined(__SWITCH__)
#include "switch/platform.h"
#endif
#include "wifi_net.h"
#if defined(NDS_HAVE_COMPUTE_RENDERER)
#include "melonds_compute/ComputeHost.h"
#if defined(__ANDROID__) && defined(NDS_USE_PLUME)
// The bottom LCD on a dual-screen handheld's second panel.
#define NDS_SECOND_DISPLAY 1
#include "android_second_display.h"
#endif
#endif
#if defined(__ANDROID__)
#include <jni.h>
#endif

namespace {
std::function<void()> g_frontend_reset;
}  // namespace

void nds_frontend_set_reset(std::function<void()> reset) {
    g_frontend_reset = std::move(reset);
}

namespace {
// Written per presented frame by the frontend loop, read from the same
// thread by the `frontend_stats` debug command at the debug_pump() safe
// point. Stays all-zero (active=0) when no frontend is running.
NdsFrontendLiveStats g_live_stats{};
NdsFrontendPacingStats g_pacing_stats{};
uint64_t g_pacing_previous_counter = 0;

void record_frontend_pacing(uint64_t counter, uint64_t emu_ticks,
                            uint64_t present_ticks, uint64_t frequency,
                            uint64_t overlapped_work_ticks = 0) {
    if (!g_pacing_stats.armed) return;
    g_pacing_stats.frequency = frequency;
    g_pacing_stats.max_emu_ticks =
        std::max(g_pacing_stats.max_emu_ticks, emu_ticks);
    g_pacing_stats.max_present_ticks =
        std::max(g_pacing_stats.max_present_ticks, present_ticks);
    const auto work_ticks=overlapped_work_ticks ? overlapped_work_ticks : emu_ticks+present_ticks;
    if (work_ticks > frequency / 60u)
        ++g_pacing_stats.work_over_budget;
    const uint64_t work_us = work_ticks * 1000000u / frequency;
    ++g_pacing_stats.work_histogram[std::min<uint64_t>(256u, work_us / 250u)];
    ++g_pacing_stats.work_samples;
    if (work_us <= 13300u) ++g_pacing_stats.work_at_most_13300us;
    if (g_pacing_previous_counter != 0 && counter >= g_pacing_previous_counter) {
        const uint64_t delta = counter - g_pacing_previous_counter;
        g_pacing_stats.max_interval_ticks =
            std::max(g_pacing_stats.max_interval_ticks, delta);
        const uint64_t microseconds = delta * 1000000u / frequency;
        ++g_pacing_stats.interval_histogram[std::min<uint64_t>(256u, microseconds / 250u)];
        constexpr uint64_t bounds[] = {17000, 20000, 25000, 33334, 50000};
        unsigned bucket = 0;
        while (bucket < 5 && microseconds > bounds[bucket]) ++bucket;
        ++g_pacing_stats.interval_buckets[bucket];
        ++g_pacing_stats.samples;
    }
    g_pacing_previous_counter = counter;
}
NdsFrontendBlackBandCapture g_black_band{};
NdsFrontendInputDebugState g_input_debug{};

// ---- Presented-frame digest ring (frontend.h) ----------------------------
constexpr uint32_t kFrameDigestRing = 8192;   // ~136 s at 60 fps
NdsFrontendFrameDigest g_frame_digests[kFrameDigestRing];
std::atomic<uint64_t> g_frame_digest_count{0};
// Incremented on every successful savestate LOAD. Two processes launched
// independently present a different number of frames before the load lands, so
// the epoch, not the frame index, is what aligns their digest streams.
uint32_t g_frame_digest_epoch = 0;
// Latched once, at the first present, from the environment: the ring covers
// the whole process life or none of it. Never armed by a probe.
int g_frame_digest_enabled = -1;

bool frame_digest_enabled() {
    if (g_frame_digest_enabled < 0) {
        const char* const value = std::getenv("NDS_FRAME_HASH");
        g_frame_digest_enabled =
            (value && value[0] == '1' && value[1] == '\0') ? 1 : 0;
    }
    return g_frame_digest_enabled != 0;
}

// FNV-1a over 32-bit words. Chosen for being trivially reproducible from a
// Python-side reimplementation, not for cryptographic strength.
uint64_t digest_words(const uint32_t* words, size_t count, uint64_t seed) {
    uint64_t h = seed;
    for (size_t i = 0; i < count; ++i) {
        h ^= words[i];
        h *= 1099511628211ull;
    }
    return h;
}

void record_frame_digest(uint64_t frame, const uint32_t* top, uint32_t top_w,
                         const uint32_t* bottom, uint32_t bottom_w,
                         bool direct_present,
                         const NdsGpu2dHdFrame* owned_hd = nullptr,
                         bool owned = false) {
    if (!frame_digest_enabled()) return;
    NdsGpu2dHdFrame hd{};
    const bool have_hd = owned ? (owned_hd ? (hd=*owned_hd,true) : false)
                               : nds_gpu2d_hd_frame_peek(&hd);
    NdsFrontendFrameDigest entry{};
    entry.frame = frame;
    entry.top_width = top_w;
    entry.bottom_width = bottom_w;
    entry.flags = (direct_present ? NDS_FRAME_DIGEST_DIRECT_PRESENT : 0u) |
                  (have_hd ? NDS_FRAME_DIGEST_HD : 0u);
    entry.epoch = g_frame_digest_epoch;
    // On a direct-present frame the top surface lives on the GPU and
    // `top_pixels` is still the 256-wide native framebuffer, while `top_width`
    // has already been widened for the presenter's geometry. Hashing top_width
    // words would read past the native buffer.
    const uint32_t top_hash_width = direct_present ? 256u : top_w;
    if (top)
        entry.top_hash = digest_words(
            top, static_cast<size_t>(top_hash_width) * 192u,
            1469598103934665603ull);
    if (bottom)
        entry.bottom_hash = digest_words(
            bottom, static_cast<size_t>(bottom_w) * 192u,
            1469598103934665603ull);
    if (have_hd && hd.top_pixels && hd.below_pixels) {
        const size_t words = static_cast<size_t>(hd.width) * 192u * 2u;
        uint64_t h = digest_words(hd.top_pixels, words,
                                  1469598103934665603ull);
        h = digest_words(hd.below_pixels, words, h);
        const uint32_t tail[7] = {
            hd.width, hd.priority_3d, hd.order_3d, hd.bldcnt,
            hd.master_bright,
            static_cast<uint32_t>(hd.eva) | (uint32_t{hd.evb} << 8) |
                (uint32_t{hd.evy} << 16),
            hd.render_xpos,
        };
        entry.hd_hash = digest_words(tail, 7, h);
    }
    const uint64_t index =
        g_frame_digest_count.load(std::memory_order_relaxed);
    g_frame_digests[index % kFrameDigestRing] = entry;
    g_frame_digest_count.store(index + 1, std::memory_order_release);
}

void observe_top_black_bands(const uint32_t* pixels, uint64_t frame,
                             uint64_t system_timestamp = UINT64_MAX) {
    if (!g_black_band.enabled || !pixels) return;
    ++g_black_band.scanned_frames;

    uint32_t current_start = 0;
    uint32_t current_rows = 0;
    uint32_t longest_start = 0;
    uint32_t longest_rows = 0;
    for (uint32_t y = 0; y < 192; ++y) {
        uint32_t black_pixels = 0;
        for (uint32_t x = 0; x < 256; ++x) {
            if ((pixels[y * 256 + x] & 0x00FFFFFFu) == 0)
                ++black_pixels;
        }
        if (black_pixels >= 252) {
            if (current_rows == 0) current_start = y;
            ++current_rows;
            if (current_rows > longest_rows) {
                longest_start = current_start;
                longest_rows = current_rows;
            }
        } else {
            current_rows = 0;
        }
    }

    // Ignore an intentional full-screen fade. The reported artifact is a
    // partial band surrounded by otherwise-published image rows.
    if (longest_rows < 8 || longest_rows >= 192) return;
    ++g_black_band.band_frames;
    if (longest_rows <= g_black_band.worst_row_count) return;
    g_black_band.has_capture = 1;
    g_black_band.worst_frame = frame;
    g_black_band.worst_system_timestamp = system_timestamp == UINT64_MAX
        ? scheduler_system_timestamp() : system_timestamp;
    g_black_band.worst_start_row = longest_start;
    g_black_band.worst_row_count = longest_rows;
    std::memcpy(g_black_band.top_pixels, pixels,
                sizeof(g_black_band.top_pixels));
}
}  // namespace

#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
#define SDL_MAIN_HANDLED
#if defined(NDS_HAVE_SDL3)
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#else
#include <SDL.h>
#endif
#include "runtime_menu_item.h"
#include "screenshot.h"
#if NDS_COMPANION
#include "companion.h"
#endif
#if NDS_ONLINE
#include "netplay_menu.h"
#endif

#include "frontend_latency.h"
#include "android_perf_hint.h"

namespace {

#if defined(NDS_HAVE_SDL3)
#undef SDL_GameController
#undef SDL_GameControllerButton
#undef SDL_GameControllerClose
#undef SDL_GameControllerGetAxis
#undef SDL_GameControllerName
#undef SDL_GameControllerOpen
#undef SDL_CONTROLLER_AXIS_LEFTX
#undef SDL_CONTROLLER_AXIS_LEFTY
#undef SDL_CONTROLLER_AXIS_RIGHTX
#undef SDL_CONTROLLER_AXIS_RIGHTY
#undef SDL_CONTROLLER_AXIS_TRIGGERLEFT
#undef SDL_CONTROLLER_AXIS_TRIGGERRIGHT
#undef SDL_CONTROLLER_BUTTON_A
#undef SDL_CONTROLLER_BUTTON_B
#undef SDL_CONTROLLER_BUTTON_BACK
#undef SDL_CONTROLLER_BUTTON_DPAD_DOWN
#undef SDL_CONTROLLER_BUTTON_DPAD_LEFT
#undef SDL_CONTROLLER_BUTTON_DPAD_RIGHT
#undef SDL_CONTROLLER_BUTTON_DPAD_UP
#undef SDL_CONTROLLER_BUTTON_INVALID
#undef SDL_CONTROLLER_BUTTON_LEFTSHOULDER
#undef SDL_CONTROLLER_BUTTON_LEFTSTICK
#undef SDL_CONTROLLER_BUTTON_RIGHTSHOULDER
#undef SDL_CONTROLLER_BUTTON_RIGHTSTICK
#undef SDL_CONTROLLER_BUTTON_START
#undef SDL_CONTROLLER_BUTTON_X
#undef SDL_CONTROLLER_BUTTON_Y
#undef SDL_CONTROLLERBUTTONDOWN
#undef SDL_CONTROLLERBUTTONUP
#undef SDL_CONTROLLERDEVICEADDED
#undef SDL_CONTROLLERDEVICEREMOVED
#undef SDL_KEYDOWN
#undef SDL_KEYUP
#undef SDL_MOUSEBUTTONDOWN
#undef SDL_MOUSEBUTTONUP
#undef SDL_MOUSEMOTION
#undef SDL_MOUSEWHEEL
#undef SDL_QUIT
#undef SDL_FALSE
#undef SDL_TRUE
#undef SDL_INIT_GAMECONTROLLER
#undef SDL_ScaleModeNearest
#undef SDL_WINDOW_ALLOW_HIGHDPI
#undef AUDIO_S16SYS
#define SDL_GameController SDL_Gamepad
#define SDL_GameControllerButton SDL_GamepadButton
#define SDL_GameControllerClose SDL_CloseGamepad
#define SDL_GameControllerGetAxis SDL_GetGamepadAxis
#undef SDL_GameControllerGetButton
#define SDL_GameControllerGetButton SDL_GetGamepadButton
#define SDL_GameControllerName SDL_GetGamepadName
#define SDL_GameControllerOpen SDL_OpenGamepad
#define SDL_CONTROLLER_AXIS_LEFTX SDL_GAMEPAD_AXIS_LEFTX
#define SDL_CONTROLLER_AXIS_LEFTY SDL_GAMEPAD_AXIS_LEFTY
#define SDL_CONTROLLER_AXIS_RIGHTX SDL_GAMEPAD_AXIS_RIGHTX
#define SDL_CONTROLLER_AXIS_RIGHTY SDL_GAMEPAD_AXIS_RIGHTY
#define SDL_CONTROLLER_AXIS_TRIGGERLEFT SDL_GAMEPAD_AXIS_LEFT_TRIGGER
#define SDL_CONTROLLER_AXIS_TRIGGERRIGHT SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
#define SDL_CONTROLLER_BUTTON_A SDL_GAMEPAD_BUTTON_SOUTH
#define SDL_CONTROLLER_BUTTON_B SDL_GAMEPAD_BUTTON_EAST
#define SDL_CONTROLLER_BUTTON_BACK SDL_GAMEPAD_BUTTON_BACK
#define SDL_CONTROLLER_BUTTON_DPAD_DOWN SDL_GAMEPAD_BUTTON_DPAD_DOWN
#define SDL_CONTROLLER_BUTTON_DPAD_LEFT SDL_GAMEPAD_BUTTON_DPAD_LEFT
#define SDL_CONTROLLER_BUTTON_DPAD_RIGHT SDL_GAMEPAD_BUTTON_DPAD_RIGHT
#define SDL_CONTROLLER_BUTTON_DPAD_UP SDL_GAMEPAD_BUTTON_DPAD_UP
#define SDL_CONTROLLER_BUTTON_INVALID SDL_GAMEPAD_BUTTON_INVALID
#define SDL_CONTROLLER_BUTTON_LEFTSHOULDER SDL_GAMEPAD_BUTTON_LEFT_SHOULDER
#define SDL_CONTROLLER_BUTTON_LEFTSTICK SDL_GAMEPAD_BUTTON_LEFT_STICK
#define SDL_CONTROLLER_BUTTON_RIGHTSHOULDER SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER
#define SDL_CONTROLLER_BUTTON_RIGHTSTICK SDL_GAMEPAD_BUTTON_RIGHT_STICK
#define SDL_CONTROLLER_BUTTON_START SDL_GAMEPAD_BUTTON_START
#define SDL_CONTROLLER_BUTTON_X SDL_GAMEPAD_BUTTON_WEST
#define SDL_CONTROLLER_BUTTON_Y SDL_GAMEPAD_BUTTON_NORTH
#define SDL_CONTROLLERBUTTONDOWN SDL_EVENT_GAMEPAD_BUTTON_DOWN
#define SDL_CONTROLLERBUTTONUP SDL_EVENT_GAMEPAD_BUTTON_UP
#define SDL_CONTROLLERDEVICEADDED SDL_EVENT_GAMEPAD_ADDED
#define SDL_CONTROLLERDEVICEREMOVED SDL_EVENT_GAMEPAD_REMOVED
#define SDL_KEYDOWN SDL_EVENT_KEY_DOWN
#define SDL_KEYUP SDL_EVENT_KEY_UP
#define SDL_MOUSEBUTTONDOWN SDL_EVENT_MOUSE_BUTTON_DOWN
#define SDL_MOUSEBUTTONUP SDL_EVENT_MOUSE_BUTTON_UP
#define SDL_MOUSEMOTION SDL_EVENT_MOUSE_MOTION
#define SDL_MOUSEWHEEL SDL_EVENT_MOUSE_WHEEL
#define SDL_QUIT SDL_EVENT_QUIT
#define SDL_FALSE false
#define SDL_TRUE true
#define SDL_INIT_GAMECONTROLLER SDL_INIT_GAMEPAD
#define SDL_ScaleModeNearest SDL_SCALEMODE_NEAREST
#define SDL_WINDOW_ALLOW_HIGHDPI SDL_WINDOW_HIGH_PIXEL_DENSITY
#define AUDIO_S16SYS SDL_AUDIO_S16
#else
#define SDL_EVENT_WINDOW_CLOSE_REQUESTED SDL_WINDOWEVENT_CLOSE
#define SDL_EVENT_WINDOW_FOCUS_GAINED SDL_WINDOWEVENT_FOCUS_GAINED
#define SDL_EVENT_WINDOW_FOCUS_LOST SDL_WINDOWEVENT_FOCUS_LOST
#define SDL_EVENT_WINDOW_MOUSE_LEAVE SDL_WINDOWEVENT_LEAVE
#define SDL_EVENT_WINDOW_RESIZED SDL_WINDOWEVENT_SIZE_CHANGED
#endif

constexpr int kScreenWidth = 256;
constexpr int kScreenHeight = 192;

enum class MphPrimeInputKind : uint8_t {
    None,
    Key,
    Mouse,
};

struct MphPrimeBinding {
    MphPrimeInputKind kind = MphPrimeInputKind::None;
    SDL_Scancode key = SDL_SCANCODE_UNKNOWN;
    uint8_t mouse = 0;
};

enum class MphPrimeAction : uint8_t {
    MoveForward,
    MoveBack,
    MoveLeft,
    MoveRight,
    Jump,
    MorphBall,
    BoostZoom,
    ScanVisor,
    UiLeft,
    UiRight,
    UiOk,
    Shoot,
    ScanShoot,
    Beam,
    Missile,
    Weapon1,
    Weapon2,
    Weapon3,
    Weapon4,
    Weapon5,
    Weapon6,
    VirtualStylus,
    Menu,
    Count,
};

struct MphPrimeBindingSet {
    std::array<MphPrimeBinding,
               static_cast<size_t>(MphPrimeAction::Count)> bindings{};
    bool valid = true;
};

struct MphTouchStep {
    uint16_t x = 0;
    uint16_t y = 0;
    bool down = false;
    uint8_t frames = 0;
};

struct MphTouchSequence {
    std::array<MphTouchStep, 6> steps{};
    uint8_t count = 0;
    uint8_t index = 0;
    uint8_t remaining = 0;

    bool active() const { return index < count; }

    void start(std::initializer_list<MphTouchStep> source) {
        count = static_cast<uint8_t>(
            std::min(source.size(), steps.size()));
        std::copy_n(source.begin(), count, steps.begin());
        index = 0;
        remaining = count ? steps[0].frames : 0;
    }

    void tick() {
        if (!active()) return;
        const MphTouchStep& step = steps[index];
        nds_set_touch(step.x, step.y, step.down);
        if (remaining > 0) --remaining;
        if (remaining == 0) {
            ++index;
            if (active()) remaining = steps[index].frames;
        }
    }
};

std::string binding_name_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) {
                       if (c == '_' || c == '-') return ' ';
                       return static_cast<char>(std::tolower(c));
                   });
    while (!value.empty() && value.front() == ' ') value.erase(value.begin());
    while (!value.empty() && value.back() == ' ') value.pop_back();
    return value;
}

SDL_Scancode scancode_from_binding_name(const std::string& value) {
    const std::string normalized = binding_name_lower(value);
    SDL_Scancode key = SDL_GetScancodeFromName(value.c_str());
    if (key != SDL_SCANCODE_UNKNOWN)
        return key;
    if (normalized.size() == 1) {
        const char c = normalized[0];
        if (c >= 'a' && c <= 'z') {
            return static_cast<SDL_Scancode>(
                SDL_SCANCODE_A + (c - 'a'));
        }
        if (c >= '1' && c <= '9') {
            return static_cast<SDL_Scancode>(
                SDL_SCANCODE_1 + (c - '1'));
        }
        if (c == '0')
            return SDL_SCANCODE_0;
    }
    if (normalized == "ctrl" || normalized == "control" ||
        normalized == "left ctrl" || normalized == "left control") {
        return SDL_SCANCODE_LCTRL;
    }
    if (normalized == "right ctrl" || normalized == "right control")
        return SDL_SCANCODE_RCTRL;
    if (normalized == "shift" || normalized == "left shift")
        return SDL_SCANCODE_LSHIFT;
    if (normalized == "right shift")
        return SDL_SCANCODE_RSHIFT;
    if (normalized == "space")
        return SDL_SCANCODE_SPACE;
    if (normalized == "grave" || normalized == "backtick" ||
        normalized == "backquote")
        return SDL_SCANCODE_GRAVE;
    if (normalized == "tab")
        return SDL_SCANCODE_TAB;
    if (normalized == "enter" || normalized == "return")
        return SDL_SCANCODE_RETURN;
    if (normalized == "backspace")
        return SDL_SCANCODE_BACKSPACE;
    return SDL_SCANCODE_UNKNOWN;
}

MphPrimeBinding parse_mph_prime_binding(const std::string& value) {
    const std::string normalized = binding_name_lower(value);
    if (normalized.empty() || normalized == "none" ||
        normalized == "unbound") {
        return {};
    }
    if (normalized == "mouse left" || normalized == "left mouse")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_LEFT};
    if (normalized == "mouse right" || normalized == "right mouse")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_RIGHT};
    if (normalized == "mouse middle" || normalized == "middle mouse")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_MIDDLE};
    if (normalized == "mouse 4")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_X1};
    if (normalized == "mouse 5")
        return {MphPrimeInputKind::Mouse, SDL_SCANCODE_UNKNOWN,
                SDL_BUTTON_X2};

    SDL_Scancode key = scancode_from_binding_name(value);
    return {key == SDL_SCANCODE_UNKNOWN ? MphPrimeInputKind::None
                                        : MphPrimeInputKind::Key,
            key, 0};
}

// ── Gamepad bindings for Prime Controls actions ─────────────────────────
enum class MphPadInputKind : uint8_t {
    None,
    Button,
    TriggerLeft,
    TriggerRight,
};

struct MphPadBinding {
    MphPadInputKind kind = MphPadInputKind::None;
    SDL_GameControllerButton button = SDL_CONTROLLER_BUTTON_INVALID;
};

struct MphPadBindingSet {
    std::array<MphPadBinding,
               static_cast<size_t>(MphPrimeAction::Count)> bindings{};
    bool valid = true;
};

MphPadBinding parse_mph_pad_binding(const std::string& value,
                                    bool* recognized) {
    if (recognized) *recognized = true;
    const std::string normalized = binding_name_lower(value);
    if (normalized.empty() || normalized == "none" ||
        normalized == "unbound") {
        return {};
    }
    auto button = [](SDL_GameControllerButton b) {
        return MphPadBinding{MphPadInputKind::Button, b};
    };
    if (normalized == "pad a") return button(SDL_CONTROLLER_BUTTON_A);
    if (normalized == "pad b") return button(SDL_CONTROLLER_BUTTON_B);
    if (normalized == "pad x") return button(SDL_CONTROLLER_BUTTON_X);
    if (normalized == "pad y") return button(SDL_CONTROLLER_BUTTON_Y);
    if (normalized == "pad lb")
        return button(SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    if (normalized == "pad rb")
        return button(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    if (normalized == "pad l3")
        return button(SDL_CONTROLLER_BUTTON_LEFTSTICK);
    if (normalized == "pad r3")
        return button(SDL_CONTROLLER_BUTTON_RIGHTSTICK);
    if (normalized == "pad up") return button(SDL_CONTROLLER_BUTTON_DPAD_UP);
    if (normalized == "pad down")
        return button(SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    if (normalized == "pad left")
        return button(SDL_CONTROLLER_BUTTON_DPAD_LEFT);
    if (normalized == "pad right")
        return button(SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    if (normalized == "pad start")
        return button(SDL_CONTROLLER_BUTTON_START);
    if (normalized == "pad back" || normalized == "pad select")
        return button(SDL_CONTROLLER_BUTTON_BACK);
    if (normalized == "pad lt")
        return {MphPadInputKind::TriggerLeft, SDL_CONTROLLER_BUTTON_INVALID};
    if (normalized == "pad rt")
        return {MphPadInputKind::TriggerRight, SDL_CONTROLLER_BUTTON_INVALID};
    if (recognized) *recognized = false;
    return {};
}

bool pad_binding_matches(const MphPadBinding& binding,
                         MphPadInputKind kind,
                         SDL_GameControllerButton button) {
    if (binding.kind != kind) return false;
    return kind != MphPadInputKind::Button || binding.button == button;
}

MphPadBindingSet make_mph_pad_bindings(
    const NdsMphPrimeControlBindings& source) {
    MphPadBindingSet set{};
    auto put = [&](MphPrimeAction action, const std::string& value) {
        bool recognized = true;
        set.bindings[static_cast<size_t>(action)] =
            parse_mph_pad_binding(value, &recognized);
        if (!recognized) {
            std::fprintf(stderr,
                         "[sdl] invalid MPH Prime Controls pad binding: %s\n",
                         value.c_str());
            set.valid = false;
        }
    };
    put(MphPrimeAction::MoveForward, source.move_forward);
    put(MphPrimeAction::MoveBack, source.move_back);
    put(MphPrimeAction::MoveLeft, source.move_left);
    put(MphPrimeAction::MoveRight, source.move_right);
    put(MphPrimeAction::Jump, source.jump);
    put(MphPrimeAction::MorphBall, source.morph_ball);
    put(MphPrimeAction::BoostZoom, source.boost_zoom);
    put(MphPrimeAction::ScanVisor, source.scan_visor);
    put(MphPrimeAction::UiLeft, source.ui_left);
    put(MphPrimeAction::UiRight, source.ui_right);
    put(MphPrimeAction::UiOk, source.ui_ok);
    put(MphPrimeAction::Shoot, source.shoot);
    put(MphPrimeAction::ScanShoot, source.scan_shoot);
    put(MphPrimeAction::Beam, source.beam);
    put(MphPrimeAction::Missile, source.missile);
    put(MphPrimeAction::Weapon1, source.weapon1);
    put(MphPrimeAction::Weapon2, source.weapon2);
    put(MphPrimeAction::Weapon3, source.weapon3);
    put(MphPrimeAction::Weapon4, source.weapon4);
    put(MphPrimeAction::Weapon5, source.weapon5);
    put(MphPrimeAction::Weapon6, source.weapon6);
    put(MphPrimeAction::VirtualStylus, source.virtual_stylus);
    put(MphPrimeAction::Menu, source.menu);
    return set;
}

bool binding_matches_key(const MphPrimeBinding& binding, SDL_Scancode key) {
    return binding.kind == MphPrimeInputKind::Key && binding.key == key;
}

bool binding_matches_mouse(const MphPrimeBinding& binding, uint8_t button) {
    return binding.kind == MphPrimeInputKind::Mouse &&
           binding.mouse == button;
}

uint16_t mph_prime_hold_mask(MphPrimeAction action) {
    switch (action) {
        case MphPrimeAction::MoveForward: return 1u << 6;  // Up
        case MphPrimeAction::MoveBack:    return 1u << 7;  // Down
        case MphPrimeAction::MoveLeft:    return 1u << 5;  // Left
        case MphPrimeAction::MoveRight:   return 1u << 4;  // Right
        case MphPrimeAction::Jump:        return 1u << 1;  // B
        case MphPrimeAction::BoostZoom:   return 1u << 8;  // R
        case MphPrimeAction::Shoot:
        case MphPrimeAction::ScanShoot:   return 1u << 9;  // L
        case MphPrimeAction::Menu:        return 1u << 3;  // Start
        default:                          return 0;
    }
}

void start_mph_touch_action(MphPrimeAction action,
                            MphTouchSequence& sequence) {
    const MphTouchStep up{0, 0, false, 2};
    auto tap = [&](uint16_t x, uint16_t y, uint8_t touch_frames = 2,
                   uint8_t release_frames = 2) {
        sequence.start({up, {x, y, true, touch_frames},
                        {0, 0, false, release_frames}});
    };
    switch (action) {
        case MphPrimeAction::MorphBall:
            // melonPrimeDS releases late here; boost ball is unreliable if
            // the stylus is restored to aim-center immediately after morph.
            tap(231, 167, 2, 8);
            break;
        case MphPrimeAction::ScanVisor:
            // Hold the visor touch long enough for the transition path that
            // melonPrimeDS handled with a 30-frame loop.
            tap(128, 173, 30, 2);
            break;
        case MphPrimeAction::UiOk:
            tap(128, 142);
            break;
        case MphPrimeAction::UiLeft:
            tap(71, 141);
            break;
        case MphPrimeAction::UiRight:
            tap(185, 141);
            break;
        case MphPrimeAction::Beam:
            if (nds_title_patches_request_mph_weapon(0))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Missile:
            if (nds_title_patches_request_mph_weapon(2))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon1:
            if (nds_title_patches_request_mph_weapon(7))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon2:
            if (nds_title_patches_request_mph_weapon(6))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon3:
            if (nds_title_patches_request_mph_weapon(5))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon4:
            if (nds_title_patches_request_mph_weapon(4))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon5:
            if (nds_title_patches_request_mph_weapon(3))
                sequence.start({up, {128, 96, true, 2}});
            break;
        case MphPrimeAction::Weapon6:
            if (nds_title_patches_request_mph_weapon(1))
                sequence.start({up, {128, 96, true, 2}});
            break;
        default:
            break;
    }
}

MphPrimeBindingSet make_mph_prime_bindings(
    const NdsMphPrimeControlBindings& source) {
    MphPrimeBindingSet set{};
    auto put = [&](MphPrimeAction action, const std::string& value) {
        MphPrimeBinding binding = parse_mph_prime_binding(value);
        if (binding.kind == MphPrimeInputKind::None &&
            binding_name_lower(value) != "none" &&
            binding_name_lower(value) != "unbound") {
            std::fprintf(stderr,
                         "[sdl] invalid MPH Prime Controls binding: %s\n",
                         value.c_str());
            set.valid = false;
        }
        set.bindings[static_cast<size_t>(action)] = binding;
    };
    put(MphPrimeAction::MoveForward, source.move_forward);
    put(MphPrimeAction::MoveBack, source.move_back);
    put(MphPrimeAction::MoveLeft, source.move_left);
    put(MphPrimeAction::MoveRight, source.move_right);
    put(MphPrimeAction::Jump, source.jump);
    put(MphPrimeAction::MorphBall, source.morph_ball);
    put(MphPrimeAction::BoostZoom, source.boost_zoom);
    put(MphPrimeAction::ScanVisor, source.scan_visor);
    put(MphPrimeAction::UiLeft, source.ui_left);
    put(MphPrimeAction::UiRight, source.ui_right);
    put(MphPrimeAction::UiOk, source.ui_ok);
    put(MphPrimeAction::Shoot, source.shoot);
    put(MphPrimeAction::ScanShoot, source.scan_shoot);
    put(MphPrimeAction::Beam, source.beam);
    put(MphPrimeAction::Missile, source.missile);
    put(MphPrimeAction::Weapon1, source.weapon1);
    put(MphPrimeAction::Weapon2, source.weapon2);
    put(MphPrimeAction::Weapon3, source.weapon3);
    put(MphPrimeAction::Weapon4, source.weapon4);
    put(MphPrimeAction::Weapon5, source.weapon5);
    put(MphPrimeAction::Weapon6, source.weapon6);
    put(MphPrimeAction::VirtualStylus, source.virtual_stylus);
    put(MphPrimeAction::Menu, source.menu);
    return set;
}
constexpr int kWindowScale = 2;
constexpr uint64_t kSystemCyclesPerFrame = 2130ull * 263ull;
constexpr int kAudioFrequency = 33513982 / 1024;
constexpr uint32_t kAudioQueueFrames = 2048;
// Playback starts only once kAudioStartFrames (~1.5 s) are queued. The cold
// boot's frames ~5-131 emulate below real time with a measured cumulative
// production deficit of up to ~1.15 s; prebuffering more than that rides the
// whole window out with zero gaps — the stream stays bit-exact, only the
// initial latency is higher. The bounded drain (see drain_audio) then glides
// the queue back down to the ~63 ms steady-state target over a couple of
// seconds without ever freezing video, well before the Health & Safety
// screen needs interactive input.
constexpr uint32_t kAudioStartFrames = 57344;
constexpr uint32_t kAudioFrameBytes = 2u * sizeof(int16_t);
// How long the pacing wait lets the device go without consuming anything
// before it counts as dead. Normal pacing waits at most about a frame.
constexpr uint64_t kAudioStallMs = 500;
struct AudioQueue {
    // Host output only. Consumption, guest mixing and pacing remain active.
    bool output_muted = false;
#if !defined(NDS_HAVE_SDL3)
    // Read by the audio callback; SDL3 applies it as the stream gain instead.
    std::atomic<float> gain{1.0f};
#endif
    // Guest samples, played by the device thread through a time stretcher so
    // a slow stretch of emulation never runs the device dry.
    NdsAudioStretchQueue ring;
    // Emulation thread: the last drain slept to pace (the game is ahead).
    bool paced = false;
    // Emulation thread: the last drain gave up because the device stopped
    // consuming (kAudioStallMs); the caller reopens the device.
    bool stalled = false;
    std::atomic<uint64_t> underruns{0};
    std::atomic<bool> started{false};
};

// Device thread: renders `frames` from the queue. An underrun is counted
// when the stretcher had to fade to silence, the only audible gap left.
void audio_render(AudioQueue& queue, int16_t* out, uint32_t frames) {
    bool gap_started = false;
    const uint32_t silent = queue.ring.render(out, frames, &gap_started);
    if (queue.started.load(std::memory_order_relaxed) &&
        (gap_started || silent)) {
        queue.underruns.fetch_add(1, std::memory_order_relaxed);
        nds_frontend_latency::shortage(
            static_cast<int>((silent ? silent : frames) * kAudioFrameBytes),
            static_cast<int>(frames * kAudioFrameBytes));
    }
}

#if defined(NDS_HAVE_SDL3)
struct NdsAudioDevice {
    SDL_AudioStream* stream = nullptr;
    explicit operator bool() const { return stream != nullptr; }
};

// The stream's "get" callback asks for additional_amount more bytes (in our
// input format) than it holds; the device thread renders exactly that from
// the queue, so the SDL stream itself never runs dry.
void SDLCALL audio_stream_get_callback(void* userdata,
                                       SDL_AudioStream* stream,
                                       int additional_amount,
                                       int /*total_amount*/) {
    if (additional_amount <= 0) return;
    static thread_local bool hostprof_registered = false;
    if (!hostprof_registered) {
        hostprof_registered = true;
        nds_hostprof_register_current_thread(NDS_HOSTPROF_ROLE_AUDIO);
    }
    auto* queue = static_cast<AudioQueue*>(userdata);
    if (!queue) return;
    static thread_local std::vector<int16_t> buffer;
    const uint32_t frames = (static_cast<uint32_t>(additional_amount) +
                             kAudioFrameBytes - 1) / kAudioFrameBytes;
    buffer.resize(size_t(frames) * 2u);
    audio_render(*queue, buffer.data(), frames);
    SDL_PutAudioStreamData(stream, buffer.data(),
                           static_cast<int>(frames * kAudioFrameBytes));
}
#else
using NdsAudioDevice = SDL_AudioDeviceID;

void SDLCALL audio_callback(void* userdata, Uint8* stream, int len) {
    // SDL owns this thread, so it cannot be registered at creation; it
    // registers itself the first time it runs instead. One thread_local test
    // per callback, and the whole point is that a mixing stall or an underrun
    // storm becomes attributable to host symbols (host_profile.h).
    static thread_local bool hostprof_registered = false;
    if (!hostprof_registered) {
        hostprof_registered = true;
        nds_hostprof_register_current_thread(NDS_HOSTPROF_ROLE_AUDIO);
    }
    auto* queue = static_cast<AudioQueue*>(userdata);
    std::memset(stream, 0, static_cast<size_t>(len));
    if (!queue || len <= 0) return;
    const uint32_t take = static_cast<uint32_t>(len) / kAudioFrameBytes;
    auto* output = reinterpret_cast<int16_t*>(stream);
    audio_render(*queue, output, take);
    if (queue->output_muted) {
        std::memset(stream, 0, static_cast<size_t>(len));
    } else if (const float gain = queue->gain.load(std::memory_order_relaxed);
               gain < 1.0f) {
        for (uint32_t i = 0; i < take * 2u; ++i)
            output[i] = static_cast<int16_t>(output[i] * gain);
    }
}
#endif

bool sdl_push_event(SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return SDL_PushEvent(&event);
#else
    return SDL_PushEvent(&event) == 1;
#endif
}

bool sdl_init_frontend() {
#if defined(NDS_HAVE_SDL3)
    return SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS |
                    SDL_INIT_GAMECONTROLLER);
#else
    return SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS |
                    SDL_INIT_TIMER | SDL_INIT_GAMECONTROLLER) == 0;
#endif
}

bool sdl_set_thread_priority_high() {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
#else
    return SDL_SetThreadPriority(SDL_THREAD_PRIORITY_HIGH) == 0;
#endif
}

bool sdl_set_relative_mouse_mode(SDL_Window* window, bool enabled) {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetWindowRelativeMouseMode(window, enabled);
#else
    (void)window;
    return SDL_SetRelativeMouseMode(enabled ? SDL_TRUE : SDL_FALSE) == 0;
#endif
}

SDL_Scancode sdl_event_scancode(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return event.key.scancode;
#else
    return event.key.keysym.scancode;
#endif
}

bool sdl_event_alt(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return (event.key.mod & SDL_KMOD_ALT) != 0;
#else
    return (event.key.keysym.mod & KMOD_ALT) != 0;
#endif
}

bool sdl_event_shift(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return (event.key.mod & SDL_KMOD_SHIFT) != 0;
#else
    return (event.key.keysym.mod & KMOD_SHIFT) != 0;
#endif
}

unsigned savestate_function_key(SDL_Scancode scancode) {
    if (scancode < SDL_SCANCODE_F1 || scancode > SDL_SCANCODE_F12)
        return 0u;
    return static_cast<unsigned>(scancode - SDL_SCANCODE_F1) + 1u;
}

void sdl_set_event_scancode(SDL_Event& event, SDL_Scancode key) {
#if defined(NDS_HAVE_SDL3)
    event.key.scancode = key;
    event.key.key = SDL_GetKeyFromScancode(key, SDL_KMOD_NONE, true);
    event.key.down = event.type == SDL_KEYDOWN;
#else
    event.key.keysym.scancode = key;
    event.key.keysym.sym = SDL_GetKeyFromScancode(key);
#endif
}

void sdl_set_mouse_button_state(SDL_Event& event, bool down) {
#if defined(NDS_HAVE_SDL3)
    event.button.down = down;
#else
    event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
#endif
}

bool sdl_window_event_is(const SDL_Event& event, Uint32 window_event) {
#if defined(NDS_HAVE_SDL3)
    return event.type == window_event;
#else
    return event.type == SDL_WINDOWEVENT && event.window.event == window_event;
#endif
}

void sdl_make_window_event(SDL_Event& event, Uint32 window_event,
                           uint32_t window_id) {
#if defined(NDS_HAVE_SDL3)
    event.type = window_event;
#else
    event.type = SDL_WINDOWEVENT;
    event.window.event = static_cast<Uint8>(window_event);
#endif
    event.window.windowID = window_id;
}

SDL_JoystickID sdl_controller_device_id(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return event.gdevice.which;
#else
    return event.cdevice.which;
#endif
}

uint8_t sdl_controller_button(const SDL_Event& event) {
#if defined(NDS_HAVE_SDL3)
    return event.gbutton.button;
#else
    return event.cbutton.button;
#endif
}

SDL_JoystickID sdl_controller_id(SDL_GameController* controller) {
#if defined(NDS_HAVE_SDL3)
    return SDL_GetGamepadID(controller);
#else
    return SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
#endif
}

uint16_t gamepad_button_mask(const NdsFrontendOptions& options,
                             SDL_GameControllerButton button) {
    if (options.custom_gamepad_bindings)
        return nds_binding_mask(options.gamepad_bindings, button + 1);
    return nds_binding_mask(
        options.swap_a_b ? kNdsSwappedAbPad : kNdsPositionalPad,
        button + 1);
}

SDL_GameController* open_first_controller() {
#if defined(NDS_HAVE_SDL3)
    int count = 0;
    SDL_JoystickID* gamepads = SDL_GetGamepads(&count);
    if (!gamepads) return nullptr;
    SDL_GameController* controller = nullptr;
    for (int index = 0; index < count && !controller; ++index) {
        if (!SDL_IsGamepad(gamepads[index])) continue;
        controller = SDL_GameControllerOpen(gamepads[index]);
    }
    SDL_free(gamepads);
    if (controller) {
        std::fprintf(stderr, "[sdl] Player 1 controller: %s\n",
                     SDL_GameControllerName(controller));
    }
    return controller;
#else
    for (int index = 0; index < SDL_NumJoysticks(); ++index) {
        if (!SDL_IsGameController(index)) continue;
        if (SDL_GameController* controller = SDL_GameControllerOpen(index)) {
            std::fprintf(stderr, "[sdl] Player 1 controller: %s\n",
                         SDL_GameControllerName(controller));
            return controller;
        }
    }
    return nullptr;
#endif
}

// The fixed-size layers (a title's UI shrunk by nds_gpu2d_set_fixed_size_layers)
// as the touchscreen last showed them: scale 1 when it showed none. The
// shrunken layer is where the player sees (and points at) the menus, so the
// mouse has to be mapped back through it to reach the DS coordinates the
// guest's UI uses. Written by the presenter, read by the event loop.
std::atomic<float> g_touch_ui_scale{1.0f};
std::atomic<float> g_touch_ui_anchor_x{0.0f};
std::atomic<float> g_touch_ui_anchor_y{0.0f};
// Where the fixed-size layer has a pixel (in its own unscaled DS pixels), so a
// point on the shrunken UI is the UI's even where the second screen is drawn
// under it. Written by the presenter, read by the event loop.
std::mutex g_touch_ui_alpha_mutex;
std::vector<uint8_t> g_touch_ui_alpha;

// Whether the shrunken UI is drawn at (x, y), the main screen's native DS
// pixels as displayed.
bool touch_ui_layer_hit(float x, float y) {
    const float s = g_touch_ui_scale.load(std::memory_order_relaxed);
    if (s >= 1.0f || s <= 0.0f) return false;
    const float ax = g_touch_ui_anchor_x.load(std::memory_order_relaxed);
    const float ay = g_touch_ui_anchor_y.load(std::memory_order_relaxed);
    const int lx = static_cast<int>(std::floor(ax + (x - ax) / s));
    const int ly = static_cast<int>(std::floor(ay + (y - ay) / s));
    if (lx < 0 || lx >= kScreenWidth || ly < 0 || ly >= kScreenHeight)
        return false;
    std::lock_guard<std::mutex> lock(g_touch_ui_alpha_mutex);
    return g_touch_ui_alpha.size() ==
               size_t(kScreenWidth) * kScreenHeight &&
           g_touch_ui_alpha[size_t(ly) * kScreenWidth + size_t(lx)] != 0;
}

// Maps a point on the touchscreen (DS pixels, as displayed) back to the DS
// pixel of the unscaled layer under it. False when the point is outside the
// DS screen after the mapping, which is where the shrunken UI has nothing.
// The touch held began on the shrunken UI, with nds_title_touch_ui_hit
// set: it is mapped through the scale even where touches are read 1:1.
bool g_touch_press_on_ui = false;

bool touch_ui_unscale(float* x, float* y) {
    const float s = g_touch_ui_scale.load(std::memory_order_relaxed);
    if (s >= 1.0f || s <= 0.0f) return true;
    if ((nds_title_touch_unscaled() || nds_title_touch_stick()) &&
        !g_touch_press_on_ui)
        return true;
    const float ax = g_touch_ui_anchor_x.load(std::memory_order_relaxed);
    const float ay = g_touch_ui_anchor_y.load(std::memory_order_relaxed);
    // Something the title draws at its native place (DQ9's Menu button) is
    // hit where it is shown, unless the shrunken UI is shown there too.
    // Not while a tap beside the UI counts as one outside it.
    int rx0, ry0, rx1, ry1;
    if (!nds_title_touch_outside() &&
        nds_title_unscaled_touch_rect(&rx0, &ry0, &rx1, &ry1) &&
        *x >= float(rx0) && *x < float(rx1) &&
        *y >= float(ry0) && *y < float(ry1)) {
        const float inside_x0 = ax * (1.0f - s);
        const float inside_y0 = ay * (1.0f - s);
        const bool in_scaled = *x >= inside_x0 &&
            *x < inside_x0 + kScreenWidth * s && *y >= inside_y0 &&
            *y < inside_y0 + kScreenHeight * s;
        if (!in_scaled) return true;
    }
    *x = ax + (*x - ax) / s;
    *y = ay + (*y - ay) / s;
    return *x >= 0.0f && *x < kScreenWidth && *y >= 0.0f &&
           *y < kScreenHeight;
}

// Where the guest's pen goes for a press outside the title's UI
// (nds_title_touch_outside). Not 0: DQ9 takes a pen at x or y 0 for none.
constexpr uint16_t kTouchOutsideX = 1, kTouchOutsideY = 1;

// Whether (x, y), the touchscreen's native DS pixels as displayed, is outside
// the title's UI: beyond the native screen, or beside the shrunken UI on it.
bool touch_outside_ui(float x, float y) {
    if (!nds_title_touch_outside()) return false;
    return x < 0.0f || x >= kScreenWidth || y < 0.0f || y >= kScreenHeight ||
           !touch_ui_unscale(&x, &y);
}

// The touchscreen point (DS pixels) under a pointer in the renderer's
// logical DS-space; false when it is off the touchscreen.
bool touch_point_from_mouse(float x, float y, NdsScreenLayout layout,
                            int logical_width, uint16_t* touch_x,
                            uint16_t* touch_y) {
    const float bottom_origin =
        layout == NdsScreenLayout::Separate ||
                layout == NdsScreenLayout::Single
            ? 0.0f : kScreenHeight;
    const float left =
        static_cast<float>((logical_width - kScreenWidth) / 2);
    if (x < left || x >= left + kScreenWidth || y < bottom_origin ||
        y >= bottom_origin + kScreenHeight)
        return false;
    float ds_x = x - left;
    float ds_y = y - bottom_origin;
    if (!touch_ui_unscale(&ds_x, &ds_y)) return false;
    *touch_x = static_cast<uint16_t>(std::clamp<int>(
        static_cast<int>(ds_x), 0, kScreenWidth - 1));
    *touch_y = static_cast<uint16_t>(std::clamp<int>(
        static_cast<int>(ds_y), 0, kScreenHeight - 1));
    return true;
}

void set_touch_from_mouse(float x, float y, bool down,
                          NdsScreenLayout layout, int logical_width) {
    uint16_t touch_x = 0, touch_y = 0;
    if (!down || !touch_point_from_mouse(x, y, layout, logical_width,
                                         &touch_x, &touch_y)) {
        nds_set_touch(0, 0, false);
        return;
    }
    nds_set_touch(touch_x, touch_y, true);
}

// The pointer position for nds_title_pointer_hover, from the same logical
// coordinates and touchscreen rectangle as set_touch_from_mouse.
void set_hover_from_mouse(float x, float y, bool hovering,
                          NdsScreenLayout layout, int logical_width) {
    const float bottom_origin =
        layout == NdsScreenLayout::Separate ||
                layout == NdsScreenLayout::Single
            ? 0.0f : kScreenHeight;
    const float left =
        static_cast<float>((logical_width - kScreenWidth) / 2);
    if (!hovering || x < left || x >= left + kScreenWidth ||
        y < bottom_origin || y >= bottom_origin + kScreenHeight) {
        nds_title_set_pointer_hover(0, 0, false);
        return;
    }
    float ds_x = x - left;
    float ds_y = y - bottom_origin;
    if (!touch_ui_unscale(&ds_x, &ds_y)) {
        nds_title_set_pointer_hover(0, 0, false);
        return;
    }
    nds_title_set_pointer_hover(static_cast<int>(ds_x),
                                static_cast<int>(ds_y), true);
}

// The mouse position on the top screen in DS pixels, for
// nds_title_top_pointer / nds_title_top_click. `left` is where the top
// screen's 256 pixels start in the window's logical x; the top screen always
// starts at the window's top. False when the point is outside the screen.
bool top_screen_point(float x, float y, int left, int* ds_x, int* ds_y) {
    const float fx = x - static_cast<float>(left);
    if (fx < 0.0f || fx >= kScreenWidth || y < 0.0f || y >= kScreenHeight)
        return false;
    *ds_x = static_cast<int>(fx);
    *ds_y = static_cast<int>(y);
    return true;
}

uint32_t audio_queue_count(const NdsAudioDevice& device, AudioQueue& queue) {
    if (!device) return 0;
    uint32_t count = queue.ring.queued();
#if defined(NDS_HAVE_SDL3)
    const int queued_bytes = SDL_GetAudioStreamQueued(device.stream);
    if (queued_bytes > 0)
        count += static_cast<uint32_t>(queued_bytes) / kAudioFrameBytes;
#endif
    return count;
}

uint32_t drain_audio(const NdsAudioDevice& device, AudioQueue& queue,
                     bool throttle, uint32_t pace_floor, bool& queue_error,
                     const std::vector<int16_t>* owned_pcm = nullptr,
                     uint32_t drop_above = 0, bool guest_stopped = true,
                     uint64_t* slept_ticks = nullptr,
                     NdsCpuRenderHandoff* producer = nullptr) {
    // A wait of about a millisecond; with a CPU producer running, it serves
    // the producer's requests meanwhile. slept_ticks gets the waits that
    // hold the loop up: with a producer, only those after its frame is done.
    const auto wait = [producer, slept_ticks] {
        const bool gating = !producer || producer->FrameDone();
        const uint64_t start = slept_ticks && gating ? SDL_GetPerformanceCounter() : 0;
        if (producer) producer->ServiceFor(1);
        else SDL_Delay(1);
        if (start) *slept_ticks += SDL_GetPerformanceCounter() - start;
    };
    if (!device) return 0;
    queue.stalled = false;
    std::array<int16_t, 2048> samples{};
    size_t pcm_offset=0;
    for (;;) {
        const uint32_t frames = owned_pcm
            ? static_cast<uint32_t>(std::min<size_t>(1024,(owned_pcm->size()-pcm_offset)/2u))
            : nds_spu_read_output(samples.data(), 1024);
        if (!frames) break;
        if (owned_pcm) {
            std::copy_n(owned_pcm->data()+pcm_offset,frames*2u,samples.data());
            pcm_offset+=frames*2u;
        }
        // Fast-forward: the guest makes audio faster than real time, so keep
        // the queue short by dropping whole blocks; what plays stays at the
        // normal pitch.
        if (drop_above &&
            audio_queue_count(device, queue) + frames > drop_above)
            continue;
        bool pushed = false;
        const uint64_t push_start = SDL_GetTicks();
        while (!pushed) {
            pushed = queue.ring.push(samples.data(), frames);
            if (!pushed) {
                if (!throttle) {
                    queue_error = true;
                    return audio_queue_count(device, queue);
                }
                if (SDL_GetTicks() - push_start >= kAudioStallMs) {
                    queue.stalled = true;
                    return audio_queue_count(device, queue);
                }
                wait();
            }
        }
    }
    // Audio is the host's real-time clock. Never drop a produced block: if the
    // emulator is faster than the DS cadence, let SDL consume the backlog
    // before emulating another frame. pace_floor is the current allowance:
    // kAudioQueueFrames in steady state, temporarily higher right after the
    // boot prebuffer (the caller decays it a fixed step per frame). The sleep
    // only stops the queue RISING above the floor — it never forces the queue
    // down while the emulator is running behind, so a slow stretch spends the
    // buffered runway instead of having it slept away.
    uint32_t queued = audio_queue_count(device, queue);
    queue.paced = throttle && queued > pace_floor;
    // A device that stops pulling (Android's AAudio stream left dead by a
    // long stay in the background, a lost headset) would hold the queue up
    // forever and freeze the game here: give up once it has not gone down
    // for kAudioStallMs.
    uint32_t lowest = queued;
    uint64_t progress_ticks = SDL_GetTicks();
    while (throttle && queued > pace_floor) {
        // Spend existing audio pacing slack preparing qualified native code,
        // while the guest CPUs are paused (not while a CPU producer runs);
        // under load/no slack demand execution wins.
        if (!guest_stopped || !nds_arm9_native_prepare_idle(1000)) wait();
        queued = audio_queue_count(device, queue);
        if (queued < lowest) {
            lowest = queued;
            progress_ticks = SDL_GetTicks();
        } else if (SDL_GetTicks() - progress_ticks >= kAudioStallMs) {
            queue.stalled = true;
            break;
        }
    }
    return queued;
}

void clear_audio_queue(const NdsAudioDevice& device, AudioQueue& queue) {
    if (!device) return;
    queue.ring.clear();
#if defined(NDS_HAVE_SDL3)
    SDL_ClearAudioStream(device.stream);
#endif
}

void pause_audio(const NdsAudioDevice& device, bool paused) {
    if (!device) return;
#if defined(NDS_HAVE_SDL3)
    if (paused) SDL_PauseAudioStreamDevice(device.stream);
    else SDL_ResumeAudioStreamDevice(device.stream);
#else
    SDL_PauseAudioDevice(device, paused ? 1 : 0);
#endif
}

void close_audio(NdsAudioDevice& device) {
    if (!device) return;
#if defined(NDS_HAVE_SDL3)
    SDL_DestroyAudioStream(device.stream);
    device.stream = nullptr;
#else
    SDL_CloseAudioDevice(device);
    device = 0;
#endif
}

NdsAudioDevice open_audio_device(AudioQueue& queue,
                                 const SDL_AudioSpec& want) {
#if defined(NDS_HAVE_SDL3)
    NdsAudioDevice device{};
    device.stream = SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want, nullptr, nullptr);
    if (device.stream && queue.output_muted &&
        !SDL_SetAudioStreamGain(device.stream, 0.0f)) {
        // An unattended real-device test must never fall back to audible
        // output if the requested per-stream mute cannot be applied.
        std::fprintf(stderr, "[sdl] cannot mute audio output: %s\n", SDL_GetError());
        close_audio(device);
    }
    if (device.stream &&
        !SDL_SetAudioStreamGetCallback(
            device.stream, audio_stream_get_callback, &queue)) {
        // The callback is what feeds the device: without it nothing plays.
        std::fprintf(stderr,
            "[sdl] audio get callback unavailable: %s\n", SDL_GetError());
        close_audio(device);
    }
    return device;
#else
    SDL_AudioSpec got{};
    NdsAudioDevice device = SDL_OpenAudioDevice(nullptr, 0, &want, &got, 0);
    if (device && (got.freq != want.freq || got.format != want.format ||
                   got.channels != want.channels)) {
        std::fprintf(stderr,
            "[sdl] refusing mismatched audio format: want=%d/%u/%u "
            "got=%d/%u/%u\n",
            want.freq, want.format, want.channels,
            got.freq, got.format, got.channels);
        close_audio(device);
    }
    return device;
#endif
}

// Sets the host output level. Guest mixing, queue consumption and audio pacing
// carry on untouched, so muting never changes timing. NDS_FRONTEND_AUDIO_MUTE
// (output_muted) always wins.
void apply_audio_output_level(const NdsAudioDevice& device, AudioQueue& queue,
                              uint8_t volume, bool muted) {
    if (!device) return;
    const float gain = muted || queue.output_muted
        ? 0.0f : static_cast<float>(volume) / 100.0f;
#if defined(NDS_HAVE_SDL3)
    if (!SDL_SetAudioStreamGain(device.stream, gain))
        std::fprintf(stderr, "[sdl] cannot set audio volume: %s\n",
                     SDL_GetError());
#else
    queue.gain.store(gain, std::memory_order_relaxed);
#endif
}

void discard_spu_output() {
    std::array<int16_t, 2048> samples{};
    while (nds_spu_read_output(samples.data(), 1024) != 0) {}
}

uint64_t environment_u64(const char* name) {
    const char* value = std::getenv(name);
    if (!value || !*value) return 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(value, &end, 10);
    return end == value ? 0 : static_cast<uint64_t>(parsed);
}

uint64_t framebuffer_rgb_fnv(int screen) {
    const uint32_t* framebuffer = nds_gpu2d_framebuffer(screen);
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < 256u * 192u; ++i) {
        const uint32_t pixel = framebuffer[i];
        const uint8_t rgb[3] = {
            static_cast<uint8_t>(pixel >> 16),
            static_cast<uint8_t>(pixel >> 8),
            static_cast<uint8_t>(pixel),
        };
        for (const uint8_t byte : rgb) {
            hash ^= byte;
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

constexpr const char* kRuntimeSwapABKey = "input.swap_a_b";
constexpr const char* kRuntimeScalingKey = "display.scaling";
constexpr const char* kRuntimeResolutionScaleKey = "display.resolution_scale";
// Menu steps for resolution_scale; 0 is "off" (the fixed multiplier). TOML
// and the CLI take any percentage, which the menu shows as the nearest step.
constexpr int kResolutionScaleChoiceValues[] = {0, 25, 50, 75, 100, 150, 200};
constexpr const char* kRuntimeSecondScreenKey = "display.second_screen_size";
constexpr const char* kRuntimeShowFpsKey = "display.show_fps";
constexpr const char* kRuntimeSecondDisplayKey = "display.second_display";
constexpr const char* kRuntimeFullscreenKey = "display.fullscreen";
constexpr const char* kRuntimeSmooth3dKey = "display.smooth_3d";
constexpr const char* kRuntimeVolumeKey = "audio.volume";
constexpr const char* kRuntimeMuteKey = "audio.mute";
constexpr const char* kRuntimeDiscordKey = "discord.activity";
// Rows for the title's own settings (title_settings.h): "title.<key>".
constexpr const char* kRuntimeTitlePrefix = "title.";
// The keyboard rows: "input.key_<button>", one per DS button, and
// "input.key_fast_forward", value = the key's scancode.
constexpr const char* kRuntimeKeyPrefix = "input.key_";
// The fast-forward key's row, after the DS buttons' (kNdsButtonNames).
constexpr int kFastForwardKeyRow = static_cast<int>(kNdsButtonNames.size());

struct RuntimeMenuState {
    NdsFrontendOptions* options = nullptr;
    // Resolution scale needs the GL presenter on the compute renderer.
    bool resolution_scale_available = false;
    const NdsAudioDevice* audio = nullptr;
    AudioQueue* audio_queue = nullptr;
    // options->fullscreen changed from the settings; the frontend applies it
    // to the window (and saves it) on its next frame.
    bool fullscreen_pending = false;
    NdsFullscreenMode fullscreen_on_mode = NdsFullscreenMode::Borderless;
    // The keyboard button (kNdsButtonNames index) waiting for its next key
    // press, -1 for none: the frontend binds that key (Esc cancels).
    int key_capture = -1;
};

// The DS button (kNdsButtonNames index) behind an "input.key_<button>" row,
// kFastForwardKeyRow for the fast-forward key's, or -1.
int runtime_menu_key_button(const NdsMenuItem* item) {
    const size_t prefix = std::strlen(kRuntimeKeyPrefix);
    if (!item || std::strncmp(item->key, kRuntimeKeyPrefix, prefix) != 0)
        return -1;
    const char* name = item->key + prefix;
    if (std::strcmp(name, "fast_forward") == 0) return kFastForwardKeyRow;
    for (size_t i = 0; i < kNdsButtonNames.size(); ++i) {
        const char* button = kNdsButtonNames[i];
        size_t n = 0;
        while (button[n] && name[n] &&
               std::tolower(static_cast<unsigned char>(button[n])) == name[n])
            ++n;
        if (!button[n] && !name[n]) return static_cast<int>(i);
    }
    return -1;
}

// Whether keyboard row `row` is offered: on Android only with a physical
// keyboard attached, and the DS buttons' not with --keyboard-bindings.
bool runtime_menu_keyboard_available(const NdsFrontendOptions& options,
                                     int row) {
    if (options.custom_keyboard_bindings && row != kFastForwardKeyRow)
        return false;
#if defined(__ANDROID__) && defined(NDS_HAVE_SDL3)
    return SDL_HasKeyboard();
#elif defined(__SWITCH__)
    return nds_switch_keyboard_present();
#else
    return true;
#endif
}

// Binds `scancode` to keyboard row `row` (a DS button, or fast-forward); a
// key another row had swaps with it, so every row keeps a key. False
// (nothing changed) for a key that cannot be bound: a function key (the
// savestates'), or, with --keyboard-bindings, a DS button's for
// fast-forward.
bool runtime_menu_bind_key(NdsFrontendOptions& options, int row,
                           int scancode) {
    if (row < 0 || row > kFastForwardKeyRow || scancode <= 0 ||
        scancode >= 512)
        return false;
    if (scancode >= SDL_SCANCODE_F1 && scancode <= SDL_SCANCODE_F12)
        return false;
    NdsButtonBindings& keys = options.keyboard_bindings;
    auto key = [&](int i) -> int& {
        return i == kFastForwardKeyRow ? options.fast_forward_key
                                       : keys[static_cast<size_t>(i)];
    };
    if (options.custom_keyboard_bindings) {
        for (const int bound : keys)
            if (bound == scancode) return false;
    }
    for (int i = 0; i <= kFastForwardKeyRow; ++i) {
        if (i != row && key(i) == scancode) key(i) = key(row);
    }
    key(row) = scancode;
    std::fprintf(stderr, "[sdl] keyboard %s -> %s\n",
                 row == kFastForwardKeyRow ? "Fast-forward" : kNdsButtonNames[row],
                 SDL_GetScancodeName(static_cast<SDL_Scancode>(scancode)));
    return true;
}

// The title setting behind a "title.<key>" row, or -1.
int runtime_menu_title_setting(const NdsMenuItem* item) {
    const size_t prefix = std::strlen(kRuntimeTitlePrefix);
    if (std::strncmp(item->key, kRuntimeTitlePrefix, prefix) != 0) return -1;
    return nds_title_setting_find(item->key + prefix);
}

// Rewrites (or appends) each key=value pair in the launcher-owned settings
// file, keeping every other line as it was.
bool save_runtime_settings(
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& values) {
    if (path.empty()) return false;
    std::filesystem::path settings(path);
    std::error_code error;
    if (!settings.parent_path().empty()) {
        std::filesystem::create_directories(settings.parent_path(), error);
        if (error) return false;
    }

    std::vector<std::string> lines;
    std::vector<bool> found(values.size(), false);
    bool saw_version = false;
    {
        std::ifstream in(settings);
        std::string line;
        while (std::getline(in, line)) {
            const size_t equals = line.find('=');
            if (equals != std::string::npos) {
                const std::string key = line.substr(0, equals);
                if (key == "settings_version") saw_version = true;
                for (size_t i = 0; i < values.size(); ++i) {
                    if (key != values[i].first) continue;
                    line = values[i].first + "=" + values[i].second;
                    found[i] = true;
                }
            }
            lines.push_back(line);
        }
    }
    if (!saw_version)
        lines.insert(lines.begin(), "settings_version=12");
    for (size_t i = 0; i < values.size(); ++i) {
        if (!found[i])
            lines.push_back(values[i].first + "=" + values[i].second);
    }

    std::ofstream out(settings, std::ios::trunc);
    if (!out) return false;
    for (const std::string& line : lines)
        out << line << '\n';
    return static_cast<bool>(out);
}

int runtime_menu_get_value(RuntimeMenuState* state, const NdsMenuItem* item,
                           int* value_out) {
    if (!state || !state->options || !item || !value_out) return 0;
#if NDS_ONLINE
    if (nds_netplay_menu_owns(item))
        return nds_netplay_menu_get_value(item, value_out);
#endif
    if (const int title = runtime_menu_title_setting(item); title >= 0) {
        *value_out = nds_title_setting_value(title);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSwapABKey) == 0) {
        *value_out = state->options->swap_a_b ? 1 : 0;
        return 1;
    }
    if (const int button = runtime_menu_key_button(item); button >= 0) {
        *value_out = state->key_capture == button ? -1
            : button == kFastForwardKeyRow ? state->options->fast_forward_key
            : state->options->keyboard_bindings[static_cast<size_t>(button)];
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeResolutionScaleKey) == 0) {
        // 0 is "Original" (the fixed multiplier); a percent reads as the
        // nearest percent choice.
        const int current = state->options->resolution_scale;
        int best = 0;
        if (current > 0) {
            best = kResolutionScaleChoiceValues[1];
            for (const int v : kResolutionScaleChoiceValues) {
                if (v > 0 && std::abs(v - current) < std::abs(best - current))
                    best = v;
            }
        }
        *value_out = best;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScalingKey) == 0) {
        *value_out = static_cast<int>(state->options->scaling);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSecondScreenKey) == 0) {
        *value_out = state->options->second_screen_size;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeShowFpsKey) == 0) {
        *value_out = state->options->show_fps ? 1 : 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSecondDisplayKey) == 0) {
        *value_out = state->options->second_display ? 1 : 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeFullscreenKey) == 0) {
        *value_out = state->options->fullscreen != NdsFullscreenMode::Off;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSmooth3dKey) == 0) {
        *value_out = state->options->smooth_3d ? 1 : 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeVolumeKey) == 0) {
        *value_out = state->options->audio_volume;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeMuteKey) == 0) {
        *value_out = state->options->audio_muted ? 1 : 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeDiscordKey) == 0) {
        *value_out = state->options->discord_activity ? 1 : 0;
        return 1;
    }
    return 0;
}

int runtime_menu_set_value(RuntimeMenuState* state, const NdsMenuItem* item,
                           int value) {
    if (!state || !state->options || !item) return 0;
#if NDS_ONLINE
    if (nds_netplay_menu_owns(item))
        return nds_netplay_menu_set_value(item, value);
#endif
    if (const int title = runtime_menu_title_setting(item); title >= 0) {
        if (!nds_title_setting_set(title, value)) return 0;
        std::fprintf(stderr, "[title] %s -> %d\n",
                     nds_title_setting_at(title)->key, value);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSwapABKey) == 0) {
        if (value < 0 || value > 1) return 0;
        state->options->swap_a_b = value != 0;
        std::fprintf(stderr, "[sdl] swap A and B -> %s\n",
                     value ? "on" : "off");
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeResolutionScaleKey) == 0) {
        if (value != 0 && (value < 10 || value > 1000)) return 0;
        state->options->resolution_scale = static_cast<uint16_t>(value);
        if (value == 0)
            std::fprintf(stderr,
                         "[display] resolution scale -> original (fixed %ux)\n",
                         static_cast<unsigned>(
                             state->options->internal_resolution));
        else
            std::fprintf(stderr, "[display] resolution scale -> %d%%\n",
                         value);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeScalingKey) == 0) {
        if (value < 0 || value > static_cast<int>(NdsScalingFilter::Nearest))
            return 0;
        state->options->scaling = static_cast<NdsScalingFilter>(value);
        std::fprintf(stderr, "[display] scaling -> %s\n",
                     nds_scaling_filter_name(state->options->scaling));
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSecondScreenKey) == 0) {
        if (value < kNdsMinSecondScreenSize ||
            value > kNdsMaxSecondScreenSize)
            return 0;
        state->options->second_screen_size = static_cast<uint8_t>(value);
        std::fprintf(stderr, "[display] second screen size -> %d%%\n", value);
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeShowFpsKey) == 0) {
        if (value < 0 || value > 1) return 0;
        state->options->show_fps = value != 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSecondDisplayKey) == 0) {
        // The frame loop hands it to the activity.
        if (value < 0 || value > 1) return 0;
        state->options->second_display = value != 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeFullscreenKey) == 0) {
        if (value < 0 || value > 1) return 0;
        const bool on = state->options->fullscreen != NdsFullscreenMode::Off;
        if ((value != 0) == on) return 1;
        // On is the mode Alt+Enter uses: the configured one, else borderless.
        state->options->fullscreen = value ? state->fullscreen_on_mode
                                           : NdsFullscreenMode::Off;
        state->fullscreen_pending = true;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeSmooth3dKey) == 0) {
        if (value < 0 || value > 1) return 0;
        state->options->smooth_3d = value != 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeDiscordKey) == 0) {
        if (value < 0 || value > 1) return 0;
        state->options->discord_activity = value != 0;
        return 1;
    }
    if (std::strcmp(item->key, kRuntimeVolumeKey) == 0 ||
        std::strcmp(item->key, kRuntimeMuteKey) == 0) {
        // The volume is a stored setting: it is kept (and saved) while muted
        // or with no device, and is what plays once there is output again.
        if (std::strcmp(item->key, kRuntimeVolumeKey) == 0) {
            if (value < 0 || value > 100) return 0;
            state->options->audio_volume = static_cast<uint8_t>(value);
        } else {
            if (!state->audio || !*state->audio) return 0;
            state->options->audio_muted = value != 0;
        }
        if (state->audio && state->audio_queue)
            apply_audio_output_level(*state->audio, *state->audio_queue,
                                     state->options->audio_volume,
                                     state->options->audio_muted);
        return 1;
    }
    return 0;
}

int runtime_menu_run_action(RuntimeMenuState* state, const NdsMenuItem* item) {
    if (!item) return 0;
    if (const int button = runtime_menu_key_button(item); button >= 0) {
        // Chosen again while waiting: stop waiting.
        state->key_capture = state->key_capture == button ? -1 : button;
        return 0;
    }
#if NDS_ONLINE
    if (nds_netplay_menu_owns(item)) return nds_netplay_menu_run_action(item);
#endif
#if NDS_COMPANION
    if (nds_companion_menu_owns(item))
        return nds_companion_menu_run_action(item);
#endif
    return 0;
}

int runtime_menu_is_enabled(const RuntimeMenuState* state,
                            const NdsMenuItem* item) {
    if (!state || !state->options || !item) return 0;
#if NDS_ONLINE
    if (nds_netplay_menu_owns(item)) return nds_netplay_menu_is_enabled(item);
#endif
#if NDS_COMPANION
    if (nds_companion_menu_owns(item))
        return nds_companion_menu_is_enabled(item);
#endif
    if (std::strcmp(item->key, kRuntimeSwapABKey) == 0)
        return state->options->custom_gamepad_bindings ? 0 : 1;
    if (const int row = runtime_menu_key_button(item); row >= 0)
        return runtime_menu_keyboard_available(*state->options, row) ? 1 : 0;
#if defined(__ANDROID__) || defined(__SWITCH__)
    // Always the whole screen there (nds_run_interactive_frontend).
    if (std::strcmp(item->key, kRuntimeFullscreenKey) == 0) return 0;
#endif
    if (std::strcmp(item->key, kRuntimeResolutionScaleKey) == 0)
        return state->resolution_scale_available ? 1 : 0;
    if (std::strcmp(item->key, kRuntimeSecondScreenKey) == 0)
        return state->options->screen_layout == NdsScreenLayout::Single
            ? 1 : 0;
    // Only on a device with a second built-in display to turn off.
    if (std::strcmp(item->key, kRuntimeSecondDisplayKey) == 0) {
#if defined(NDS_SECOND_DISPLAY)
        return nds_second_display_present() ? 1 : 0;
#else
        return 0;
#endif
    }
    // Volume stays enabled while muted or with no device (see set_value);
    // only Mute needs a device to act on.
    if (std::strcmp(item->key, kRuntimeMuteKey) == 0)
        return state->audio && *state->audio ? 1 : 0;
    return 1;
}

void runtime_menu_save(const RuntimeMenuState* state) {
    if (!state || !state->options) return;
    const NdsFrontendOptions& options = *state->options;
    if (save_runtime_settings(
            options.runtime_settings_path,
            {{"mouse_sensitivity",
              std::to_string(options.relative_mouse_sensitivity)},
             {"swap_a_b", options.swap_a_b ? "1" : "0"},
             {"scaling", nds_scaling_filter_name(options.scaling)},
             {"resolution_scale",
              std::to_string(options.resolution_scale)},
             {"second_screen_size",
              std::to_string(options.second_screen_size)},
             {"audio_volume", std::to_string(options.audio_volume)},
             {"audio_muted", options.audio_muted ? "1" : "0"}})) {
        std::fprintf(stderr, "[sdl] saved runtime settings\n");
    }
    if (options.settings_path.empty()) return;
    const auto quoted = [](const char* name) {
        return nds_toml_string(name);
    };
    std::vector<NdsSettingUpdate> updates = {
        {"display", "scaling", quoted(nds_scaling_filter_name(options.scaling))},
        {"display", "resolution_scale",
         std::to_string(options.resolution_scale)},
        {"display", "second_screen_size",
         std::to_string(options.second_screen_size)},
        {"display", "show_fps", options.show_fps ? "true" : "false"},
        {"display", "second_display",
         options.second_display ? "true" : "false"},
        {"display", "smooth_3d", options.smooth_3d ? "true" : "false"},
        {"audio", "volume", std::to_string(options.audio_volume)},
        {"audio", "mute", options.audio_muted ? "true" : "false"},
        {"discord", "activity", options.discord_activity ? "true" : "false"},
        {"controls", "swap_a_b", options.swap_a_b ? "true" : "false"},
    };
    if (!options.custom_keyboard_bindings)
        updates.push_back(
            {"controls", "keyboard_bindings",
             quoted(nds_format_bindings(options.keyboard_bindings).c_str())});
    updates.push_back({"controls", "fast_forward_key",
                       std::to_string(options.fast_forward_key)});
    // The two are exclusive in TOML unless the scale is off.
    if (options.resolution_scale != 0)
        updates.push_back({"display", "internal_resolution", "", true});
    for (size_t i = 0; i < nds_title_setting_count(); ++i) {
        const int id = static_cast<int>(i);
        updates.push_back({"title", nds_title_setting_at(id)->key,
                           std::to_string(nds_title_setting_value(id))});
    }
    if (options.relative_mouse_touch)
        updates.push_back({"controls", "mouse_sensitivity",
                           std::to_string(options.relative_mouse_sensitivity)});
#if NDS_ONLINE
    bool netplay = false;
    bool direct = false;
    std::string lobby_name;
    if (nds_netplay_menu_settings(&netplay, &direct, &lobby_name)) {
        updates.push_back({"online", "enabled", netplay ? "true" : "false"});
        updates.push_back(
            {"online", "direct", direct ? "true" : "false"});
        updates.push_back({"online", "lobby_name", quoted(lobby_name.c_str())});
    }
#endif
    nds_queue_settings_update(options.settings_path, updates);
}

// Writes the window's current logical size to [display] window_width/height.
// Fullscreen and minimized sizes are not worth coming back to, and the logical
// unit (not pixels) is what SDL_SetWindowSize reads, so a scaled display does
// not grow the window on every launch. `saved` caches what the file holds.
void persist_window_size(NdsFrontendOptions& options, SDL_Window* window) {
    if (options.settings_path.empty() || !window) return;
    const auto flags = SDL_GetWindowFlags(window);
#if defined(NDS_HAVE_SDL3)
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) return;
#else
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP |
                 SDL_WINDOW_MINIMIZED))
        return;
#endif
    int width = 0, height = 0;
    SDL_GetWindowSize(window, &width, &height);
    if (width < 160 || height < 160 || width > 8192 || height > 8192) return;
    if (width == options.window_width && height == options.window_height)
        return;
    options.window_width = width;
    options.window_height = height;
    nds_queue_settings_update(
        options.settings_path,
        {{"display", "window_width", std::to_string(width)},
         {"display", "window_height", std::to_string(height)}});
}

// Writes [display] fullscreen so the next launch starts in the mode the window
// was last left in.
void persist_fullscreen(const NdsFrontendOptions& options) {
    if (options.settings_path.empty()) return;
    nds_queue_settings_update(
        options.settings_path,
        {{"display", "fullscreen",
          nds_toml_string(nds_fullscreen_mode_name(options.fullscreen))}});
}

// Save import and export asked for by a title hook (title_save.h). The
// dialog runs asynchronously; its result is handled on a later frame.
struct TitleSaveDialog {
    std::mutex mutex;
    bool open = false;
    bool done = false;
    bool unavailable = false;
    std::string path;
    NdsTitleSaveRequest request;
};

TitleSaveDialog g_title_save_dialog;

#if defined(NDS_HAVE_SDL3)
void SDLCALL title_save_dialog_finished(void* userdata,
                                        const char* const* files, int) {
    auto* dialog = static_cast<TitleSaveDialog*>(userdata);
    std::lock_guard<std::mutex> lock(dialog->mutex);
    dialog->unavailable = files == nullptr;
    dialog->path = files && files[0] ? files[0] : "";
    dialog->done = true;
    std::fprintf(stderr, "[save] file dialog closed: %s\n",
                 files ? (files[0] ? files[0] : "cancelled")
                       : SDL_GetError());
}
#endif

#if defined(NDS_HAVE_SDL3)
// On Android the dialogs hand out content:// URIs, not paths: only SDL's I/O
// (through the ContentResolver) can open those.
bool title_save_is_uri(const std::string& path) {
    return path.rfind("content://", 0) == 0;
}
#endif

std::string title_save_import(const std::string& path,
                              NdsTitleSaveConvert convert, bool* reset) {
    std::vector<uint8_t> file;
#if defined(NDS_HAVE_SDL3)
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (!data) {
        std::fprintf(stderr, "[save] could not read %s: %s\n", path.c_str(),
                     SDL_GetError());
        return "Could not open the selected file";
    }
    file.assign(static_cast<const uint8_t*>(data),
                static_cast<const uint8_t*>(data) + size);
    SDL_free(data);
#else
    std::ifstream in(path, std::ios::binary);
    if (!in) return "Could not open " + path;
    file.assign(std::istreambuf_iterator<char>(in),
                std::istreambuf_iterator<char>());
#endif
    std::vector<uint8_t> image;
    std::string error;
    if (convert) {
        if (!convert(file, &image, &error))
            return "Not imported: " + error;
    } else {
        image = file;
    }
    if (!nds_io_replace_cartridge_save(
            image.data(), static_cast<uint32_t>(image.size()), &error))
        return "Not imported: " + error;
    *reset = true;
    return "Save file imported";
}

std::string title_save_export(const std::string& path) {
    nds_io_flush_cartridge_save();
    const std::vector<uint8_t> file = nds_io_cartridge_save_file();
    if (file.empty()) return "No save to export";
    const uint8_t* data = file.data();
    const size_t size = file.size();
#if defined(NDS_HAVE_SDL3)
    // A URI cannot be written beside and renamed over, so no atomic write.
    if (title_save_is_uri(path)) {
        SDL_IOStream* out = SDL_IOFromFile(path.c_str(), "wb");
        const bool ok = out && SDL_WriteIO(out, data, size) == size;
        if (out && !SDL_CloseIO(out)) {
            std::fprintf(stderr, "[save] could not close %s: %s\n",
                         path.c_str(), SDL_GetError());
            return "Not exported: the file could not be written";
        }
        if (!ok) {
            std::fprintf(stderr, "[save] could not write %s: %s\n",
                         path.c_str(), SDL_GetError());
            return "Not exported: the file could not be written";
        }
        return "Save file exported";
    }
#endif
    std::string error;
    if (!nds_battery_save_write_atomic(path, data, size, &error))
        return "Not exported: " + error;
    return "Save file exported to " + path;
}

// Once per frame. Returns the notice to show ("" for none); *reset is set
// when the console has to be reset to load an imported save.
std::string serve_title_save(SDL_Window* parent, bool* reset) {
    TitleSaveDialog& dialog = g_title_save_dialog;
    std::unique_lock<std::mutex> lock(dialog.mutex);
    if (!dialog.open) {
        NdsTitleSaveRequest request;
        if (!nds_title_save_take_request(&request)) return "";
#if defined(NDS_HAVE_SDL3)
        dialog.open = true;
        dialog.done = false;
        dialog.request = request;
        lock.unlock();
        static const SDL_DialogFileFilter kFilters[] = {
            {"Save files", "sav;dsv;duc;bin"},
            {"All files", "*"},
        };
        const bool importing = request.action == NdsTitleSaveAction::Import;
        const SDL_PropertiesID properties = SDL_CreateProperties();
        SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_TITLE_STRING,
                              importing ? "Import save file"
                                        : "Export save file");
        SDL_SetPointerProperty(properties, SDL_PROP_FILE_DIALOG_WINDOW_POINTER,
                               parent);
        SDL_SetPointerProperty(properties,
                               SDL_PROP_FILE_DIALOG_FILTERS_POINTER,
                               const_cast<SDL_DialogFileFilter*>(kFilters));
        SDL_SetNumberProperty(properties, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER,
                              2);
        std::string location;
        if (!importing) {
            // An absolute path: the xdg portal refuses a relative folder,
            // and SDL turns a bare file name into one (".").
            const std::filesystem::path save = nds_io_cartridge_save_path();
            const char* folder = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
            if (!folder) folder = SDL_GetUserFolder(SDL_FOLDER_HOME);
            // Suggested as <save name>_<yyyymmdd><ext>, so exports
            // made on different days don't overwrite each other.
            const std::time_t now = std::time(nullptr);
            std::tm local{};
#if defined(_WIN32)
            localtime_s(&local, &now);
#else
            localtime_r(&now, &local);
#endif
            char date[16];
            std::strftime(date, sizeof(date), "%Y%m%d", &local);
            const std::string stem =
                save.empty() ? "save" : save.stem().string();
            const std::string extension =
                save.empty() || !save.has_extension()
                    ? ".sav" : save.extension().string();
            const std::string name = stem + "_" + date + extension;
            location = folder ? (std::filesystem::path(folder) / name).string()
                              : name;
            SDL_SetStringProperty(properties,
                                  SDL_PROP_FILE_DIALOG_LOCATION_STRING,
                                  location.c_str());
        }
        std::fprintf(stderr, "[save] opening the %s file dialog\n",
                     importing ? "import" : "export");
        SDL_ClearError();
        SDL_ShowFileDialogWithProperties(
            importing ? SDL_FILEDIALOG_OPENFILE : SDL_FILEDIALOG_SAVEFILE,
            title_save_dialog_finished, &dialog, properties);
        if (const char* error = SDL_GetError(); error && *error)
            std::fprintf(stderr, "[save] file dialog: %s\n", error);
        SDL_DestroyProperties(properties);
        return "";
#else
        (void)parent;
        nds_title_save_finish();
        return "File dialogs need the SDL3 build";
#endif
    }
    if (!dialog.done) return "";
    dialog.open = false;
    const std::string path = dialog.path;
    const bool unavailable = dialog.unavailable;
    const NdsTitleSaveRequest request = dialog.request;
    lock.unlock();
    nds_title_save_finish();
    if (unavailable) return "Could not open a file dialog";
    if (path.empty()) return "";  // cancelled
    std::string notice =
        request.action == NdsTitleSaveAction::Import
            ? title_save_import(path, request.convert, reset)
            : title_save_export(path);
    std::fprintf(stderr, "[save] %s\n", notice.c_str());
    return notice;
}

// The menu's rows for title hooks (title_menu.h): publishes a copy with the
// current values, then applies what the hooks asked for since last frame.
void runtime_menu_serve_title(RuntimeMenuState* state,
                              const std::vector<NdsMenuItem>& items) {
#if NDS_ONLINE
    nds_netplay_menu_tick();
#endif
#if NDS_COMPANION
    nds_companion_menu_tick();
#endif
    bool changed = false;
    for (const NdsTitleMenuRequest& request : nds_title_menu_take_requests()) {
        for (const NdsMenuItem& item : items) {
            if (request.key != item.key) continue;
            if (!runtime_menu_is_enabled(state, &item)) break;
            if (request.run) {
                if (item.type == NdsMenuItemType::Action ||
                    item.type == NdsMenuItemType::Key)
                    changed |= runtime_menu_run_action(state, &item) != 0;
            } else {
                changed |=
                    runtime_menu_set_value(state, &item, request.value) != 0;
            }
            break;
        }
    }
    if (changed) runtime_menu_save(state);

    // Half a millisecond on a slow CPU, with the game waiting: every frame
    // only while a hook looks at the rows.
    static unsigned skipped = 7;  // the first frame fills them
    if (!changed && !nds_title_menu_rows_read() && ++skipped < 8u) return;
    skipped = 0;

    std::vector<NdsTitleMenuRow> rows;
    rows.reserve(items.size());
    for (const NdsMenuItem& item : items) {
        NdsTitleMenuRow row;
        row.key = item.key ? item.key : "";
        row.section = item.section ? item.section : "";
        row.label = item.label ? item.label : "";
        row.description = item.description ? item.description : "";
        switch (item.type) {
        case NdsMenuItemType::Bool:
            row.type = NdsTitleMenuRowType::Bool; break;
        case NdsMenuItemType::Int:
            row.type = NdsTitleMenuRowType::Int; break;
        case NdsMenuItemType::Choice:
            row.type = NdsTitleMenuRowType::Choice; break;
        case NdsMenuItemType::Action:
            row.type = NdsTitleMenuRowType::Action; break;
        case NdsMenuItemType::Key:
            row.type = NdsTitleMenuRowType::Key; break;
        }
        row.minimum = item.minimum;
        row.maximum = item.maximum;
        row.step = item.step > 0 ? item.step : 1;
        for (size_t i = 0; item.choices && i < item.choice_count; ++i) {
            row.choices.emplace_back(item.choices[i] ? item.choices[i] : "");
            row.choice_values.push_back(
                item.choice_values ? item.choice_values[i]
                                   : item.minimum + static_cast<int>(i));
        }
        runtime_menu_get_value(state, &item, &row.value);
        if (item.type == NdsMenuItemType::Key && row.value > 0)
            row.value_text =
                SDL_GetScancodeName(static_cast<SDL_Scancode>(row.value));
        row.enabled = runtime_menu_is_enabled(state, &item) != 0;
        rows.push_back(std::move(row));
    }
    nds_title_menu_publish(std::move(rows));
}

nds::update::SelfUpdater& title_updater() {
    static nds::update::SelfUpdater updater(nds::update::BuildConfig());
    return updater;
}

// The self-updater for title hooks (title_update.h): checks once at
// startup (unless `enabled` is false: then it stays Off and never contacts
// the release host), takes the hooks' install request, and applies a
// staged update at once. Returns the notice to show ("" for none); *quit is set when the
// update helper has been started and the frontend has to exit so it can
// swap the files.
std::string serve_title_update(bool enabled, bool* quit) {
    using nds::update::SelfUpdater;
    SelfUpdater& updater = title_updater();
    static const std::filesystem::path install_root = SelfUpdater::InstallRoot();
    static bool started = false;
    static bool installing = false;
    static bool applied = false;
    static std::string failure;
    const nds::update::Config config = nds::update::BuildConfig();

    if (!started) {
        started = true;
        if (!enabled) {
            std::fprintf(stderr, "[update] update check disabled\n");
        } else if (updater.Enabled() && !install_root.empty()) {
            // Also drops a stale staged APK on Android, or .nro on the Switch.
            SelfUpdater::HasPendingSelfUpdate(install_root, config.current_version);
            updater.CheckAsync();
        }
    }

    std::string notice;
    const std::optional<nds::update::UpdateInfo> info = updater.Available();
    // Hands a staged update over; on desktop that ends this process.
    // Android keeps running behind the package installer, and if the player
    // backs out of it the row stays, so asking again reopens the installer.
    auto apply = [&]() {
        if (!SelfUpdater::ApplyAndRestart(install_root,
                                          SelfUpdater::ExecutablePath()))
            return false;
        if (SelfUpdater::RestartsItself()) {
            applied = true;
            std::fprintf(stderr, "[update] restarting into %s\n",
                         info ? info->version.c_str() : "the update");
            *quit = true;
        }
        return true;
    };

    if (nds_title_update_take_install_request() && info && !installing &&
        !applied) {
        failure.clear();
        const std::filesystem::path apk = SelfUpdater::StagedApkPath(install_root);
        if (!SelfUpdater::RestartsItself() && !apk.empty() &&
            SelfUpdater::StagedApkVersion(apk) == info->version) {
            // Already downloaded: straight to the installer.
            if (!apply()) failure = "the staged update could not be applied";
        } else {
            std::fprintf(stderr, "[update] installing %s\n", info->version.c_str());
            installing = true;
            updater.InstallAsync(*info, install_root);
        }
    }

    const nds::update::InstallResult install = updater.InstallSnapshot();
    if (installing && install.done) {
        installing = false;
        if (!install.ok) {
            failure = install.message;
            notice = "Update failed: " + install.message;
        } else if (apply()) {
            if (SelfUpdater::RestartsItself())
                notice = "Restarting into the update";
        } else {
            failure = "the staged update could not be applied";
            notice = "Update failed: " + failure;
        }
    } else if (installing) {
        std::string percent;
        if (install.total_bytes > 0) {
            percent = std::to_string(static_cast<int>(
                          100.0 * static_cast<double>(install.downloaded_bytes) /
                          static_cast<double>(install.total_bytes))) + "%";
        }
        notice = nds_title_update_download_text();
        if (notice.empty()) notice = "Downloading {version} {percent}";
        auto fill = [&](const std::string& key, const std::string& value) {
            const size_t at = notice.find(key);
            if (at != std::string::npos) notice.replace(at, key.size(), value);
        };
        fill("{version}", info ? info->version : std::string());
        fill("{percent}", percent);
        while (!notice.empty() && notice.back() == ' ') notice.pop_back();
    }

    NdsTitleUpdateStatus status;
    status.current_version = config.current_version;
    status.restarts = SelfUpdater::RestartsItself();
    if (info) status.available_version = info->version;
    status.downloaded_bytes = install.downloaded_bytes;
    status.total_bytes = install.total_bytes;
    if (!enabled || !updater.Enabled() || install_root.empty()) {
        status.state = NdsTitleUpdateState::Off;
    } else if (applied) {
        status.state = NdsTitleUpdateState::Applying;
    } else if (installing) {
        status.state = NdsTitleUpdateState::Downloading;
    } else if (!failure.empty()) {
        status.state = NdsTitleUpdateState::Failed;
        status.message = failure;
    } else {
        switch (updater.state()) {
        case nds::update::CheckState::kIdle:
        case nds::update::CheckState::kChecking:
            status.state = NdsTitleUpdateState::Checking; break;
        case nds::update::CheckState::kUpToDate:
            status.state = NdsTitleUpdateState::UpToDate; break;
        case nds::update::CheckState::kUpdateAvailable:
            status.state = NdsTitleUpdateState::Available; break;
        case nds::update::CheckState::kFailed:
            status.state = NdsTitleUpdateState::Failed;
            status.message = "the update check failed"; break;
        }
    }
    nds_title_update_publish(std::move(status));
    return notice;
}

struct FrontendPresentation {
    bool separate = false;
    // Single-screen layout: one window (windows[1] aliases windows[0]) that
    // shows the physical LCD `shown_screen`. With gl_top it is the GL window.
    bool single = false;
    int shown_screen = 0;
    // The other LCD's size beside it, percent; 0 hides it.
    int inset_percent = 0;
    // A game mode forces both screens stacked at the same size (single
    // layout only): inset_percent is 100 and the top LCD is the main one.
    bool stacked = false;
    bool gl_top = false;
    // Single layout with the bottom LCD on a second display's surface (an
    // Android dual-screen handheld): the window shows the top LCD alone, and
    // window_ids[1] is kSecondDisplayWindowId, the id the surface's touches
    // arrive under, already in bottom-LCD content coordinates.
    bool dual = false;
    // The LCD that takes the HD surfaces: the one engine A (the 3D) is on,
    // the main screen or the inset (or, with dual, whichever panel shows
    // it); shown_screen on a host that cannot compose them in the inset.
    int hd_screen = 0;
    SDL_Window* windows[2]{};
    SDL_Renderer* renderers[2]{};
    SDL_Texture* textures[2]{};
    SDL_Texture* sample_targets[2]{};
    uint32_t window_ids[2]{};
    int screen_widths[2]{kScreenWidth, kScreenWidth};
    // The shown screen's view height in the single layout: 192, or more for
    // a taller widescreen view (Ver+), whose 2D is its middle 192 lines.
    int main_view_height = kScreenHeight;
    // Its view width: the screen's own, or more when the view is wider than
    // the 3D lines (gpu3d.h), the image being its middle columns.
    int main_view_width = kScreenWidth;
    int canvas_width = kScreenWidth;
    int configured_sample_scale = 1;
    int sample_scale = 1;
    uint8_t antialiasing = 0;
    // Live copies of the [display] geometry options; the runtime menu edits
    // the options and the frame loop syncs them here before each present.
    NdsWindowMode window_mode = NdsWindowMode::Letterbox;
    NdsScalingFilter scaling = NdsScalingFilter::Integer;
    // Live [display] resolution_scale / internal_resolution, for hosts that
    // size the 3D raster from the presented rect (Plume).
    uint16_t resolution_scale = 0;
    uint8_t internal_resolution = 1;
};

// No SDL window has this id (they count up from 1).
constexpr uint32_t kSecondDisplayWindowId = 0x7FFFFF01u;

// The top window's host presenter composes the 3D layer itself (direct OBJ and
// HD frames). Only then are those surfaces worth emitting; otherwise the CPU
// composite carries the 3D layer, as on the SDL path.
bool presenter_composes_3d(const FrontendPresentation& presentation) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    return presentation.gl_top && nds_compute_host_composes_3d();
#else
    (void)presentation;
    return false;
#endif
}

// The window flag the accelerated top-window presenter needs: a GL context,
// a Vulkan surface for Plume on Linux, or a Metal view for Plume on Apple
// (MoltenVK draws into its CAMetalLayer). Plume on Windows presents through
// D3D12 on the plain HWND, and a Vulkan-flagged window would make SDL require
// a Vulkan loader there for nothing.
uint64_t accelerated_window_flag() {
#if defined(NDS_USE_PLUME) && (defined(__linux__) || defined(__SWITCH__))
    return static_cast<uint64_t>(SDL_WINDOW_VULKAN);
#elif defined(NDS_USE_PLUME) && defined(__APPLE__)
    return static_cast<uint64_t>(SDL_WINDOW_METAL);
#elif defined(NDS_USE_PLUME)
    return 0u;
#else
    return static_cast<uint64_t>(SDL_WINDOW_OPENGL);
#endif
}

// docs/frame_interpolation.md, MVP blend mode. Holds the previous DS frame's
// post-compositor ARGB pixels per screen plus the scratch the blend is built
// into. These are copies taken after composition, so nothing the guest can
// observe is involved and no scheduler work is attached to them.
struct FrameBlendCache {
    std::vector<uint32_t> previous[2];
    std::vector<uint32_t> blended[2];
    int widths[2]{0, 0};
    bool valid = false;
};

// 50/50 per-channel average, the alpha 0.5 midpoint the 120 Hz target wants.
// The low bit of each channel is dropped rather than rounded (invisible at 8
// bits, one pass of cheap word arithmetic over ~100k pixels), and the alpha
// byte is carried straight from the current frame so a blended upload is
// byte-compatible with the real uploads either side of it.
void blend_half(const uint32_t* previous, const uint32_t* current,
                uint32_t* out, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        out[i] = (current[i] & 0xFF000000u) |
                 (((previous[i] >> 1) & 0x007F7F7Fu) +
                  ((current[i] >> 1) & 0x007F7F7Fu));
    }
}

void cache_presented_frame(FrameBlendCache& cache, int screen,
                           const uint32_t* pixels, int width) {
    const size_t count = static_cast<size_t>(width) * kScreenHeight;
    if (cache.widths[screen] != width) {
        cache.widths[screen] = width;
        cache.previous[screen].assign(count, 0u);
        cache.blended[screen].assign(count, 0u);
    }
    std::memcpy(cache.previous[screen].data(), pixels,
                count * sizeof(uint32_t));
}

#if !defined(NDS_HAVE_SDL3)
uint32_t fullscreen_flags(NdsFullscreenMode mode) {
    switch (mode) {
        case NdsFullscreenMode::Borderless:
            return SDL_WINDOW_FULLSCREEN_DESKTOP;
        case NdsFullscreenMode::Exclusive:
            return static_cast<uint32_t>(SDL_WINDOW_FULLSCREEN);
        default:
            return 0;
    }
}
#endif

void destroy_presentation(FrontendPresentation& presentation) {
    for (SDL_Texture*& texture : presentation.sample_targets) {
        if (texture) SDL_DestroyTexture(texture);
        texture = nullptr;
    }
    for (SDL_Texture*& texture : presentation.textures) {
        if (texture) SDL_DestroyTexture(texture);
        texture = nullptr;
    }
    if (presentation.separate && presentation.renderers[1])
        SDL_DestroyRenderer(presentation.renderers[1]);
    if (presentation.renderers[0])
        SDL_DestroyRenderer(presentation.renderers[0]);
    presentation.renderers[0] = nullptr;
    presentation.renderers[1] = nullptr;
    if (presentation.separate && presentation.windows[1])
        SDL_DestroyWindow(presentation.windows[1]);
    if (presentation.windows[0])
        SDL_DestroyWindow(presentation.windows[0]);
    presentation.windows[0] = nullptr;
    presentation.windows[1] = nullptr;
}

SDL_Renderer* create_renderer(SDL_Window* window) {
#if defined(NDS_HAVE_SDL3)
    // Driver order is NOT left to SDL3's default here. SDL3 orders its Windows
    // render drivers direct3d11 first; SDL2 ordered direct3d (D3D9) first, and
    // every release through v0.5.2 was tuned against that. Measured on this
    // workstation over 600 presented frames of the direct-boot soak:
    //
    //   SDL2 (D3D9)      swap 0.147 s   0.25 ms/frame
    //   SDL3 direct3d    swap 0.175 s   0.29 ms/frame
    //   SDL3 direct3d11  swap 2.219 s   3.70 ms/frame   <- SDL3's default
    //   SDL3 direct3d12  swap 2.639 s   4.40 ms/frame
    //
    // The cost is not vsync (SDL_RENDER_VSYNC=0 and =1 measure the same); it is
    // intrinsic to the D3D11 present path. This frontend's pacing clock is the
    // audio queue, so a multi-millisecond present is taken straight out of the
    // frame budget and surfaces as audio underruns -- SDL3-on-D3D11 underran a
    // 2,400-frame soak that SDL2 and SDL3-on-D3D9 both complete clean.
    //
    // So: ask for the driver SDL2 would have picked, and fall through to SDL3's
    // own choice wherever it does not exist (Linux, macOS), then to software.
    // NDS_SDL_RENDER_DRIVER forces a specific driver for diagnosis.
    SDL_Renderer* renderer = nullptr;
    if (const char* forced = std::getenv("NDS_SDL_RENDER_DRIVER")) {
        if (forced[0] != '\0') {
            renderer = SDL_CreateRenderer(window, forced);
            if (!renderer)
                std::fprintf(stderr,
                    "[sdl] render driver '%s' unavailable: %s\n",
                    forced, SDL_GetError());
        }
    }
    if (!renderer) renderer = SDL_CreateRenderer(window, "direct3d");
    if (!renderer) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer)
        renderer = SDL_CreateRenderer(window, "software");
    if (renderer) {
        const char* name = SDL_GetRendererName(renderer);
        std::fprintf(stderr, "[sdl] render driver: %s\n",
                     name ? name : "(unknown)");
    }
#else
    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE);
    if (!renderer)
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
#endif
    return renderer;
}

// The cartridge icon for every window we open. SDL applies it per backend:
// the Win32 class icon, X11 _NET_WM_ICON, and Wayland's xdg-toplevel-icon
// where the compositor offers it (others take the icon from the .desktop
// file matching the app id above).
const std::vector<uint8_t>* g_window_icon = nullptr;

void apply_window_icon(SDL_Window* window) {
    if (!window || !g_window_icon || g_window_icon->size() != 256 * 256 * 4)
        return;
    void* pixels = const_cast<uint8_t*>(g_window_icon->data());
#if defined(NDS_HAVE_SDL3)
    SDL_Surface* icon = SDL_CreateSurfaceFrom(
        256, 256, SDL_PIXELFORMAT_RGBA32, pixels, 256 * 4);
#else
    SDL_Surface* icon = SDL_CreateRGBSurfaceWithFormatFrom(
        pixels, 256, 256, 32, 256 * 4, SDL_PIXELFORMAT_RGBA32);
#endif
    if (!icon)
        return;
    SDL_SetWindowIcon(window, icon);
#if defined(NDS_HAVE_SDL3)
    SDL_DestroySurface(icon);
#else
    SDL_FreeSurface(icon);
#endif
}

SDL_Window* create_window(const char* title, int x, int y, int w, int h,
                          uint64_t flags) {
    // Unattended frontend/GPU checks must not show or activate desktop windows.
    if (const char* hidden = std::getenv("NDS_FRONTEND_HIDDEN");
        hidden && std::strcmp(hidden, "1") == 0)
        flags |= SDL_WINDOW_HIDDEN;
#if defined(__SWITCH__)
    nds_switch_screen_size(&w, &h);
#endif
#if defined(NDS_HAVE_SDL3)
    SDL_Window* window = SDL_CreateWindow(
        title, w, h, static_cast<SDL_WindowFlags>(flags));
    if (window)
        SDL_SetWindowPosition(window, x, y);
#else
    SDL_Window* window =
        SDL_CreateWindow(title, x, y, w, h, static_cast<uint32_t>(flags));
#endif
    apply_window_icon(window);
    return window;
}

bool set_window_fullscreen(SDL_Window* window, NdsFullscreenMode mode) {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetWindowFullscreen(window, mode != NdsFullscreenMode::Off);
#else
    return SDL_SetWindowFullscreen(window, fullscreen_flags(mode)) == 0;
#endif
}

// Presentation works in drawable (physical) pixels: no SDL logical
// presentation, because SDL has no mode for a centred, unscaled 1:1 image.
// Every rect comes from nds_present_rect(), which the GL presenter and the
// mouse-to-touch inversion share.
void window_drawable_size(const FrontendPresentation& presentation,
                          int screen, int* width, int* height) {
    *width = *height = 0;
    SDL_Window* window = presentation.windows[screen];
    if (!window) return;
#if defined(NDS_HAVE_SDL3)
    SDL_GetWindowSizeInPixels(window, width, height);
#else
    if (presentation.renderers[screen])
        SDL_GetRendererOutputSize(presentation.renderers[screen], width,
                                  height);
    else
        SDL_GL_GetDrawableSize(window, width, height);
#endif
}

// The DS-space content a window shows: one screen in the separate layout,
// both screens stacked on one canvas otherwise.
void window_content_size(const FrontendPresentation& presentation,
                         int screen, int* width, int* height) {
    if (presentation.separate) {
        *width = presentation.screen_widths[screen];
        *height = kScreenHeight;
    } else if (presentation.single) {
        *width = std::max(
            presentation.screen_widths[presentation.shown_screen & 1],
            presentation.main_view_width);
        *height = presentation.main_view_height;
    } else {
        *width = presentation.canvas_width;
        *height = kScreenHeight * 2;
    }
}

NdsPresentRect window_present_rect(const FrontendPresentation& presentation,
                                   int screen, int drawable_w,
                                   int drawable_h) {
    int content_w = 0, content_h = 0;
    window_content_size(presentation, screen, &content_w, &content_h);
    if (presentation.single)
        return nds_single_layout(presentation.window_mode,
                                 presentation.scaling, drawable_w, drawable_h,
                                 content_w, content_h,
                                 presentation.inset_percent,
                                 presentation.stacked).main;
    return nds_present_rect(presentation.window_mode, presentation.scaling,
                            drawable_w, drawable_h, content_w, content_h);
}

// How tall window 0 shows the main DS screen, in window points
// (nds_title_display_height). 0 when it cannot tell, e.g. minimized.
int presented_screen_points(const FrontendPresentation& presentation) {
    if (!presentation.windows[0]) return 0;
    int drawable_w = 0, drawable_h = 0;
    window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
    int content_w = 0, content_h = 0;
    window_content_size(presentation, 0, &content_w, &content_h);
    if (drawable_w <= 0 || drawable_h <= 0 || content_h <= 0) return 0;
    const NdsPresentRect rect =
        window_present_rect(presentation, 0, drawable_w, drawable_h);
    double density = 1.0;
#if defined(NDS_HAVE_SDL3)
#if defined(__ANDROID__)
    // Android windows are sized in pixels (pixel density 1): the screen's
    // density is only in the display scale.
    const float window_density =
        SDL_GetWindowDisplayScale(presentation.windows[0]);
#else
    const float window_density =
        SDL_GetWindowPixelDensity(presentation.windows[0]);
#endif
    if (window_density > 0) density = window_density;
#endif
    return static_cast<int>(std::lround(
        static_cast<double>(rect.h) * kScreenHeight / content_h / density));
}

// The main screen's view while the title owns widescreen
// (options.adaptive_dynamic): the window's shape, so the letterboxed rect
// fills it. Wider than 4:3 adds columns (Hor+, up to the configured maximum
// width), taller adds lines (Ver+, which only the HD raster can show); native
// when the title does not want it now, or for a layout or presenter it is
// not for.
struct WideSize {
    uint16_t width = kScreenWidth;
    uint16_t height = kScreenHeight;
};

// `assume_hd`: the view the window would get with the HD raster on, whatever
// the internal scale now (choosing that scale).
WideSize dynamic_wide_size(const FrontendPresentation& presentation,
                           const NdsFrontendOptions& options,
                           bool assume_hd = false) {
    const bool hd = assume_hd || nds_gpu3d_internal_scale() > 1u;
    WideSize size;
    if (!options.adaptive_dynamic || !presentation.single ||
        presentation.stacked || presentation.dual || !presentation.gl_top ||
        !presentation.windows[0] || !nds_title_wide_wanted())
        return size;
    // The 3D is in the inset, which has the DS's shape: a widened view would
    // be squashed into it.
    if (presentation.hd_screen != presentation.shown_screen) return size;
    int drawable_w = 0, drawable_h = 0;
    window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
    if (drawable_w <= 0 || drawable_h <= 0) return size;
    // Integer scaling: whole multiples along the short side, and as many
    // pixels along the other as fit.
    const bool integer = options.scaling == NdsScalingFilter::Integer &&
                         options.window_mode == NdsWindowMode::Letterbox;
    const long long w = drawable_w, h = drawable_h;
    if (w * kScreenHeight >= h * kScreenWidth) {
        long long width = integer
            ? w / std::max<long long>(1, h / kScreenHeight)
            : w * kScreenHeight / h;
        const int shown = presentation.shown_screen & 1;
        long long max_width = std::max<long long>(
            options.adaptive_max_width[shown], kScreenWidth);
#if defined(NDS_USE_PLUME)
        // Past the 3D lines' width only the HD raster can show the view.
        if (hd)
            max_width = std::max<long long>(max_width,
                                            kNdsGpu3dMaxViewWidth);
#endif
        width = std::clamp<long long>(width, kScreenWidth, max_width);
        size.width = static_cast<uint16_t>(width & ~1ll);
        return size;
    }
    if (!hd) return size;
    long long height = integer
        ? h / std::max<long long>(1, w / kScreenWidth)
        : h * kScreenWidth / w;
    height = std::clamp<long long>(height, kScreenHeight,
                                   kNdsGpu3dMaxViewHeight);
    size.height = static_cast<uint16_t>(height & ~1ll);
    return size;
}

// The 3D multiplier the options ask for: with resolution_scale, that percent
// of the GL window's presented rect (window_mode/scaling from the options, so
// a menu change counts at once); otherwise the fixed internal_resolution.
uint8_t requested_internal_scale_for(const FrontendPresentation& presentation,
                                     const NdsFrontendOptions& options,
                                     NdsPresentRect* rect_out = nullptr) {
    if (options.resolution_scale == 0u || !presentation.windows[0])
        return options.internal_resolution;
#if defined(NDS_SECOND_DISPLAY)
    // The 3D on the second display: its rect sizes it.
    int bottom_w = 0, bottom_h = 0;
    if (presentation.dual && presentation.hd_screen == 1 &&
        nds_compute_host_bottom_size(&bottom_w, &bottom_h)) {
        const NdsPresentRect rect = nds_present_rect(
            options.window_mode, options.scaling, bottom_w, bottom_h,
            presentation.screen_widths[1], kScreenHeight);
        if (rect_out) *rect_out = rect;
        return nds_auto_internal_scale(rect.h, kScreenHeight, options.scaling,
                                       options.resolution_scale,
                                       kNdsMaxInternalScale);
    }
#endif
    int drawable_w = 0, drawable_h = 0;
    window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
    int content_w = 0, content_h = 0;
    window_content_size(presentation, 0, &content_w, &content_h);
    // A widescreen view is sized by the window, not by the scale: the rect
    // it gets with the HD raster on. Its 3D lines (448 columns and 192 rows
    // at most) are stretched over that rect, so the scale is measured per
    // line along the axis they are stretched most.
    int lines_w = content_w, lines_h = content_h;
    if (presentation.single) {
        const WideSize view = dynamic_wide_size(presentation, options, true);
        if (view.width != kScreenWidth || view.height != kScreenHeight) {
            content_w = view.width;
            content_h = view.height;
            lines_w = std::min<int>(view.width, 448);
            lines_h = kScreenHeight;
        }
    }
    const NdsPresentRect rect = nds_single_layout(
        options.window_mode, options.scaling, drawable_w, drawable_h,
        content_w, content_h,
        presentation.single && !presentation.dual
            ? (presentation.stacked ? 100 : options.second_screen_size)
            : 0,
        presentation.stacked).main;
    if (rect_out) *rect_out = rect;
    const bool across = lines_w < content_w &&
                        static_cast<long long>(rect.w) * lines_h >
                        static_cast<long long>(rect.h) * lines_w;
    const uint8_t scale = nds_auto_internal_scale(
        across ? rect.w : rect.h, across ? lines_w : lines_h, options.scaling,
        options.resolution_scale, kNdsMaxInternalScale);
#if defined(NDS_USE_PLUME)
    // Plume's raster takes its size from the percentage. Here 1 would mean no
    // raster at all: the CPU draws the 3D, far slower than a small raster.
    return std::max<uint8_t>(scale, 2u);
#else
    return scale;
#endif
}

// A DS-space sub-rect of a window's content, mapped into drawable pixels.
SDL_Rect content_sub_rect(const NdsPresentRect& rect, int content_w,
                          int content_h, int x, int y, int w, int h) {
    auto map_x = [&](int v) {
        return rect.x + static_cast<int>(
            static_cast<long long>(v) * rect.w / content_w);
    };
    auto map_y = [&](int v) {
        return rect.y + static_cast<int>(
            static_cast<long long>(v) * rect.h / content_h);
    };
    const int x0 = map_x(x), y0 = map_y(y);
    return SDL_Rect{x0, y0, map_x(x + w) - x0, map_y(y + h) - y0};
}

// Current refresh rate of the display the window sits on, in whole Hz, or 0
// when SDL cannot answer (SDL_GetError() then carries the reason). The frame
// interpolation gate is the only consumer: it refuses to insert a synthetic
// present unless the panel is comfortably above 60 Hz.
int window_refresh_hz(SDL_Window* window) {
#if defined(NDS_HAVE_SDL3)
    const SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    if (display == 0) return 0;
    const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(display);
    if (!mode) return 0;
    // SDL3 reports refresh_rate as a float (e.g. 164.998); round to the
    // nearest whole Hz so the >= comparison against the integer gate behaves
    // the same as SDL2's integer report.
    return static_cast<int>(std::lround(mode->refresh_rate));
#else
    const int display_index = SDL_GetWindowDisplayIndex(window);
    if (display_index < 0) return 0;
    SDL_DisplayMode mode{};
    if (SDL_GetCurrentDisplayMode(display_index, &mode) != 0) return 0;
    return mode.refresh_rate;
#endif
}

// Mouse positions arrive in window coordinates. Everything downstream (touch,
// the stacked-layout routing, the self-tests) works in the window's logical
// DS-space content coordinates, so convert here through the same rect the
// presenter draws into: window -> drawable pixels -> content. Clicks on the
// bars land outside [0, content) and are therefore never touches. Relative
// motion (xrel/yrel) is left in window units.
// Where the last converted mouse event lies on the top screen's content (the
// window's logical x and y), when it does. With the top LCD shown and the
// touchscreen inset over it, the event itself is converted for the inset
// (bottom LCD coordinates), so the top position is kept here.
struct TopLogicalHit {
    bool valid = false;
    float x = 0.0f;
    float y = 0.0f;
};
TopLogicalHit g_top_logical_hit;
// Where the last converted mouse event lies on a touchscreen widened past
// its native 256 x 192 (shown as the main screen), in native DS pixels: the
// centred columns and middle rows are 0..255 and 0..191, the rest of the
// view outside them. Not valid off the view or on an inset over it.
TopLogicalHit g_wide_touch_hit;
// The same, but also over an inset drawn on the widened touchscreen: a stick
// already held follows the pointer there, though a press there is no touch.
TopLogicalHit g_wide_touch_drag_hit;
// Single layout with the touchscreen as the main screen: the point in its
// native DS pixels wherever it is in the window, over the inset and the bars
// too, for the on-screen buttons.
TopLogicalHit g_main_touch_hit;
// A left drag that started on the top screen is under way
// (nds_title_top_drag).
bool g_top_dragging = false;

void convert_mouse_event_to_logical_coordinates(
    SDL_Event& event, const FrontendPresentation& presentation) {
    g_wide_touch_hit = {};
    g_wide_touch_drag_hit = {};
    g_main_touch_hit = {};
    auto screen_for_window = [&](uint32_t window_id) -> int {
        // The second display's touches come converted already.
        if (presentation.dual && window_id == kSecondDisplayWindowId)
            return -1;
        for (int screen = 0; screen < 2; ++screen) {
            if (window_id == presentation.window_ids[screen] &&
                presentation.windows[screen])
                return screen;
        }
        return -1;
    };
    auto convert = [&](uint32_t window_id, auto& x, auto& y) {
        const int screen = screen_for_window(window_id);
        if (screen < 0) return;
        int window_w = 0, window_h = 0;
        SDL_GetWindowSize(presentation.windows[screen], &window_w, &window_h);
        int drawable_w = 0, drawable_h = 0;
        window_drawable_size(presentation, screen, &drawable_w, &drawable_h);
        if (window_w <= 0 || window_h <= 0 || drawable_w <= 0 ||
            drawable_h <= 0)
            return;
        const float px = static_cast<float>(x) * drawable_w / window_w;
        const float py = static_cast<float>(y) * drawable_h / window_h;
        int content_w = 0, content_h = 0;
        window_content_size(presentation, screen, &content_w, &content_h);
        // The other LCD's own width, for the inset (it can differ from the
        // shown one's in widescreen).
        const int inset_content_w = presentation.single
            ? presentation.screen_widths[(presentation.shown_screen & 1) ^ 1]
            : content_w;
        NdsPresentRect rect = window_present_rect(
            presentation, screen, drawable_w, drawable_h);
        int rect_content_w = content_w;
        bool inset_is_rect = false;
        // With the top LCD shown, the touchscreen is the inset. Either way
        // the result is bottom-LCD coordinates.
        if (presentation.single && presentation.shown_screen == 0 &&
            presentation.inset_percent > 0) {
            rect = nds_single_layout(presentation.window_mode,
                                     presentation.scaling, drawable_w,
                                     drawable_h, content_w, content_h,
                                     presentation.inset_percent,
                                     presentation.stacked).inset;
            rect_content_w = inset_content_w;
            inset_is_rect = true;
        }
        float cx = 0.0f, cy = 0.0f;
        const int rect_content_h = inset_is_rect ? kScreenHeight : content_h;
        nds_present_rect_to_content(rect, rect_content_w, rect_content_h, px,
                                    py, &cx, &cy);
        if (presentation.single && presentation.shown_screen == 1 &&
            (content_w > kScreenWidth || content_h > kScreenHeight) &&
            cx >= 0.0f && cx < content_w && cy >= 0.0f && cy < content_h)
            g_wide_touch_drag_hit = {
                true,
                cx - static_cast<float>(
                         std::max(content_w - kScreenWidth, 0) / 2),
                cy - static_cast<float>(
                         std::max(content_h - kScreenHeight, 0) / 2)};
        if (presentation.single && presentation.shown_screen == 1)
            g_main_touch_hit = {
                true,
                cx - static_cast<float>(
                         std::max(content_w - kScreenWidth, 0) / 2),
                cy - static_cast<float>(
                         std::max(content_h - kScreenHeight, 0) / 2)};
        g_top_logical_hit = {};
        if (presentation.single && presentation.shown_screen == 0 &&
            presentation.inset_percent > 0) {
            // The main rect is the top LCD; the inset covers part of it.
            const NdsPresentRect main_rect = window_present_rect(
                presentation, screen, drawable_w, drawable_h);
            float tx = 0.0f, ty = 0.0f;
            nds_present_rect_to_content(main_rect, content_w, content_h, px,
                                        py, &tx, &ty);
            bool in_inset = cx >= 0.0f && cx < rect_content_w &&
                            cy >= 0.0f && cy < rect_content_h;
            // A cut-up inset: only its pieces are the touchscreen's. Their
            // dst is in the main screen's pixels.
            const NdsInsetPieces& pieces = nds_inset_pieces();
            if (pieces.count > 0 &&
                nds_inset_overlay_flag().load(std::memory_order_relaxed) > 0)
                in_inset = tx >= 0.0f && tx < content_w && ty >= 0.0f &&
                           ty < content_h &&
                           nds_inset_piece_point(pieces, tx, ty, &cx, &cy);
            if (!in_inset) {
                cx = -1.0f;
                cy = -1.0f;
            }
            g_top_logical_hit = {!in_inset, tx,
                                 ty - float((content_h - kScreenHeight) / 2)};
        } else if (presentation.single && presentation.shown_screen == 1 &&
                   presentation.inset_percent > 0 &&
                   nds_inset_overlay_flag().load(
                       std::memory_order_relaxed) > 0) {
            // The top LCD drawn over the touchscreen, see-through: a point
            // on it (or on one of its pieces) is the top screen's, never a touch.
            float tx = -1.0f, ty = -1.0f;
            bool in_inset = false;
            const NdsInsetPieces& pieces = nds_inset_pieces();
            if (pieces.count > 0) {
                // A cut-up inset: its pieces' dst is in the main screen's
                // pixels, cx and cy here.
                in_inset = cx >= 0.0f && cx < content_w && cy >= 0.0f &&
                           cy < content_h &&
                           nds_inset_piece_point(pieces, cx, cy, &tx, &ty);
            } else {
                const NdsPresentRect inset_rect = nds_single_layout(
                    presentation.window_mode, presentation.scaling,
                    drawable_w, drawable_h, content_w, content_h,
                    presentation.inset_percent, presentation.stacked).inset;
                nds_present_rect_to_content(inset_rect, inset_content_w,
                                            kScreenHeight, px, py, &tx, &ty);
                in_inset = tx >= 0.0f && tx < inset_content_w &&
                           ty >= 0.0f && ty < kScreenHeight;
            }
            // The shrunken UI is drawn over the inset: a point on it is the
            // UI's.
            if (in_inset &&
                touch_ui_layer_hit(
                    cx - static_cast<float>(
                             std::max(content_w - kScreenWidth, 0) / 2),
                    cy - static_cast<float>(
                             std::max(content_h - kScreenHeight, 0) / 2)))
                in_inset = false;
            g_top_logical_hit = {in_inset, tx, ty};
            if (in_inset) {
                cx = -1.0f;
                cy = -1.0f;
            }
        } else if (presentation.single && presentation.shown_screen == 1 &&
                   presentation.inset_percent > 0) {
            // The touchscreen is the main rect; the top LCD is the inset,
            // over it. A point in the inset is the top screen's, never a
            // touch.
            const NdsPresentRect inset_rect = nds_single_layout(
                presentation.window_mode, presentation.scaling, drawable_w,
                drawable_h, content_w, content_h,
                presentation.inset_percent, presentation.stacked).inset;
            float tx = 0.0f, ty = 0.0f;
            nds_present_rect_to_content(inset_rect, inset_content_w,
                                        kScreenHeight, px, py, &tx, &ty);
            const bool in_inset = tx >= 0.0f && tx < inset_content_w &&
                                  ty >= 0.0f && ty < kScreenHeight;
            g_top_logical_hit = {in_inset, tx, ty};
            if (in_inset) {
                cx = -1.0f;
                cy = -1.0f;
            }
        } else {
            g_top_logical_hit = {true, cx, cy};
        }
        if (presentation.single && presentation.shown_screen == 1 &&
            (content_w > kScreenWidth || content_h > kScreenHeight) &&
            cx >= 0.0f && cx < content_w && cy >= 0.0f && cy < content_h)
            g_wide_touch_hit = {
                true,
                cx - static_cast<float>(
                         std::max(content_w - kScreenWidth, 0) / 2),
                cy - static_cast<float>(
                         std::max(content_h - kScreenHeight, 0) / 2)};
        // A widened touchscreen shown as the main screen: its native
        // columns are the centred ones.
        if (presentation.single && presentation.shown_screen == 1 &&
            content_w > kScreenWidth && cx >= 0.0f)
            cx -= static_cast<float>((content_w - kScreenWidth) / 2);
        // A taller one: its 2D band is the middle 192 lines.
        if (presentation.single && presentation.shown_screen == 1 &&
            content_h > kScreenHeight && cy >= 0.0f)
            cy -= static_cast<float>((content_h - kScreenHeight) / 2);
        using Coordinate = std::remove_reference_t<decltype(x)>;
        x = static_cast<Coordinate>(std::floor(cx));
        y = static_cast<Coordinate>(std::floor(cy));
    };
    if (event.type == SDL_MOUSEBUTTONDOWN ||
        event.type == SDL_MOUSEBUTTONUP) {
        convert(event.button.windowID, event.button.x, event.button.y);
    } else if (event.type == SDL_MOUSEMOTION) {
        convert(event.motion.windowID, event.motion.x, event.motion.y);
    }
}

// The plane the virtual stylus moves in, with both LCDs placed on it. Single
// layout: window 0's drawable pixels, holding the shown LCD's rect and the
// inset's (when there is one), so the cursor goes from one to the other as
// the mouse does. Otherwise the two LCDs stacked, top over bottom, in DS
// pixels. A rect with w == 0 is an LCD not shown, unless it is `cut`: an
// inset cut into pieces over the main LCD, where only those pieces are it.
struct VirtualStylusSpace {
    NdsPresentRect rects[2]{};
    // Each rect's content (a widescreen LCD is wider, a Ver+ one taller);
    // its native 256 x 192 are the centred pixels.
    int content_w[2]{kScreenWidth, kScreenWidth};
    int content_h[2]{kScreenHeight, kScreenHeight};
    int over = -1;       // the LCD drawn over the other where they overlap
    int cut = -1;        // the LCD shown only as the pieces over the main one
    int main = 0;        // with `cut`: the LCD under the pieces
    float scale = 1.0f;  // plane units per DS pixel of the main LCD
};

VirtualStylusSpace virtual_stylus_space(
    const FrontendPresentation& presentation) {
    VirtualStylusSpace space{};
    if (presentation.single && !presentation.dual &&
        presentation.windows[0]) {
        int drawable_w = 0, drawable_h = 0;
        window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
        int content_w = 0, content_h = 0;
        window_content_size(presentation, 0, &content_w, &content_h);
        if (drawable_w > 0 && drawable_h > 0 && content_w > 0 &&
            content_h > 0) {
            const NdsSingleLayout layout = nds_single_layout(
                presentation.window_mode, presentation.scaling, drawable_w,
                drawable_h, content_w, content_h, presentation.inset_percent,
                presentation.stacked);
            const int shown = presentation.shown_screen & 1;
            space.rects[shown] = layout.main;
            space.content_w[shown] = content_w;
            space.content_h[shown] = content_h;
            space.content_w[shown ^ 1] = std::max<int>(
                presentation.screen_widths[shown ^ 1], kScreenWidth);
            space.main = shown;
            const bool over =
                nds_inset_overlay_flag().load(std::memory_order_relaxed) > 0;
            if (over && nds_inset_pieces().count > 0) {
                space.cut = shown ^ 1;
            } else if (layout.inset.w > 0 && layout.inset.h > 0) {
                space.rects[shown ^ 1] = layout.inset;
                space.over = shown ^ 1;
            }
            space.scale = static_cast<float>(layout.main.w) / content_w;
            return space;
        }
    }
    space.rects[0] = {0, 0, kScreenWidth, kScreenHeight};
    space.rects[1] = {0, kScreenHeight, kScreenWidth, kScreenHeight};
    return space;
}

// A plane point as the main LCD's content pixels (cut layouts).
void virtual_stylus_main_content(const VirtualStylusSpace& space, float px,
                                 float py, float* cx, float* cy) {
    nds_present_rect_to_content(space.rects[space.main],
                                space.content_w[space.main],
                                space.content_h[space.main], px, py, cx, cy);
}

// A plane point as DS pixels of `screen` (as displayed, not clamped).
void virtual_stylus_to_ds(const VirtualStylusSpace& space, int screen,
                          float px, float py, float* ds_x, float* ds_y) {
    float cx = 0.0f, cy = 0.0f;
    if (screen == space.cut) {
        // Through the piece under the point; off them, nowhere on it.
        float mx = 0.0f, my = 0.0f;
        virtual_stylus_main_content(space, px, py, &mx, &my);
        if (!nds_inset_piece_point(nds_inset_pieces(), mx, my, &cx, &cy)) {
            cx = cy = -1.0f;
        }
    } else {
        nds_present_rect_to_content(space.rects[screen],
                                    space.content_w[screen],
                                    space.content_h[screen], px, py, &cx,
                                    &cy);
    }
    *ds_x = cx - static_cast<float>((space.content_w[screen] - kScreenWidth) / 2);
    *ds_y = cy - static_cast<float>((space.content_h[screen] - kScreenHeight) / 2);
}

// DS pixels of `screen` as a plane point. False for a point of a cut LCD
// that no piece shows.
bool virtual_stylus_from_ds(const VirtualStylusSpace& space, int screen,
                            float ds_x, float ds_y, float* px, float* py) {
    const float cx = ds_x +
        static_cast<float>((space.content_w[screen] - kScreenWidth) / 2);
    const float cy = ds_y +
        static_cast<float>((space.content_h[screen] - kScreenHeight) / 2);
    if (screen == space.cut) {
        const NdsInsetPieces& pieces = nds_inset_pieces();
        for (int i = pieces.count - 1; i >= 0; --i) {
            const NdsTitleInsetPiece& p = pieces.piece[i];
            if (p.src_w <= 0.0f || p.src_h <= 0.0f || cx < p.src_x ||
                cy < p.src_y || cx >= p.src_x + p.src_w ||
                cy >= p.src_y + p.src_h)
                continue;
            const float mx = p.dst_x + (cx - p.src_x) * p.dst_w / p.src_w;
            const float my = p.dst_y + (cy - p.src_y) * p.dst_h / p.src_h;
            const NdsPresentRect& r = space.rects[space.main];
            *px = r.x + mx * r.w / static_cast<float>(space.content_w[space.main]);
            *py = r.y + my * r.h / static_cast<float>(space.content_h[space.main]);
            return true;
        }
        return false;
    }
    const NdsPresentRect& r = space.rects[screen];
    *px = r.x + cx * r.w / static_cast<float>(space.content_w[screen]);
    *py = r.y + cy * r.h / static_cast<float>(space.content_h[screen]);
    return true;
}

// The LCD under a plane point: the one it is in (the one drawn over the
// other first), else the nearest shown one.
int virtual_stylus_screen_at(const VirtualStylusSpace& space, float px,
                             float py) {
    auto inside = [&](int s) {
        const NdsPresentRect& r = space.rects[s];
        return r.w > 0 && px >= r.x && px < r.x + r.w && py >= r.y &&
               py < r.y + r.h;
    };
    if (space.cut >= 0 && inside(space.main)) {
        float mx = 0.0f, my = 0.0f, ix = 0.0f, iy = 0.0f;
        virtual_stylus_main_content(space, px, py, &mx, &my);
        return nds_inset_piece_point(nds_inset_pieces(), mx, my, &ix, &iy)
            ? space.cut : space.main;
    }
    if (space.over >= 0 && inside(space.over)) return space.over;
    if (inside(0)) return 0;
    if (inside(1)) return 1;
    float best = 0.0f;
    int best_screen = space.rects[1].w > 0 ? 1 : 0;
    bool first = true;
    for (int s = 0; s < 2; ++s) {
        const NdsPresentRect& r = space.rects[s];
        if (r.w <= 0) continue;
        const float dx = std::max({float(r.x) - px, 0.0f,
                                   px - float(r.x + r.w)});
        const float dy = std::max({float(r.y) - py, 0.0f,
                                   py - float(r.y + r.h)});
        const float d = dx * dx + dy * dy;
        if (first || d < best) {
            best = d;
            best_screen = s;
            first = false;
        }
    }
    return best_screen;
}

// Where the stylus cursor is drawn: the LCD and DS pixels there. Read by
// the presenters (the cursor's position travels with the present call).
int g_virtual_stylus_screen = 1;

bool set_texture_scale_nearest(SDL_Texture* texture) {
#if defined(NDS_HAVE_SDL3)
    return SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_NEAREST);
#else
    return SDL_SetTextureScaleMode(texture, SDL_ScaleModeNearest) == 0;
#endif
}

bool set_texture_scale_linear(SDL_Texture* texture, bool linear) {
    if (!linear) return set_texture_scale_nearest(texture);
#if defined(NDS_HAVE_SDL3)
    return SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
#else
    return SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear) == 0;
#endif
}

void render_texture(SDL_Renderer* renderer, SDL_Texture* texture,
                    const SDL_Rect* destination) {
#if defined(NDS_HAVE_SDL3)
    SDL_FRect dst{};
    const SDL_FRect* dst_ptr = nullptr;
    if (destination) {
        dst.x = static_cast<float>(destination->x);
        dst.y = static_cast<float>(destination->y);
        dst.w = static_cast<float>(destination->w);
        dst.h = static_cast<float>(destination->h);
        dst_ptr = &dst;
    }
    SDL_RenderTexture(renderer, texture, nullptr, dst_ptr);
#else
    SDL_RenderCopy(renderer, texture, nullptr, destination);
#endif
}

void fill_rect(SDL_Renderer* renderer, const SDL_Rect& rect) {
#if defined(NDS_HAVE_SDL3)
    const SDL_FRect frect{static_cast<float>(rect.x),
                          static_cast<float>(rect.y),
                          static_cast<float>(rect.w),
                          static_cast<float>(rect.h)};
    SDL_RenderFillRect(renderer, &frect);
#else
    SDL_RenderFillRect(renderer, &rect);
#endif
}

const char* notice_glyph(char ch) {
    switch (static_cast<char>(std::toupper(static_cast<unsigned char>(ch)))) {
        case 'A': return "01110100011000111111100011000110001";
        case 'B': return "11110100011000111110100011000111110";
        case 'C': return "01111100001000010000100001000001111";
        case 'D': return "11110100011000110001100011000111110";
        case 'E': return "11111100001000011110100001000011111";
        case 'F': return "11111100001000011110100001000010000";
        case 'G': return "01111100001000010111100011000101111";
        case 'H': return "10001100011000111111100011000110001";
        case 'I': return "11111001000010000100001000010011111";
        case 'J': return "00111000100001000010100101001001100";
        case 'K': return "10001100101010011000101001001010001";
        case 'L': return "10000100001000010000100001000011111";
        case 'M': return "10001110111010110101100011000110001";
        case 'N': return "10001110011010110011100011000110001";
        case 'O': return "01110100011000110001100011000101110";
        case 'P': return "11110100011000111110100001000010000";
        case 'Q': return "01110100011000110001101011001001101";
        case 'R': return "11110100011000111110101001001010001";
        case 'S': return "01111100001000001110000010000111110";
        case 'T': return "11111001000010000100001000010000100";
        case 'U': return "10001100011000110001100011000101110";
        case 'V': return "10001100011000110001100010101000100";
        case 'W': return "10001100011000110101101011101110001";
        case 'X': return "10001100010101000100010101000110001";
        case 'Y': return "10001100010101000100001000010000100";
        case 'Z': return "11111000010001000100010001000011111";
        case '0': return "01110100011001110101110011000101110";
        case '1': return "00100011000010000100001000010001110";
        case '2': return "01110100010000100010001000100011111";
        case '3': return "11110000010000101110000010000111110";
        case '4': return "00010001100101010010111110001000010";
        case '5': return "11111100001000011110000010000111110";
        case '6': return "01110100001000011110100011000101110";
        case '7': return "11111000010001000100010000100001000";
        case '8': return "01110100011000101110100011000101110";
        case '9': return "01110100011000101111000010000101110";
        case ':': return "00000001000010000000001000010000000";
        case '.': return "00000000000000000000000000010000100";
        case '-': return "00000000000000011111000000000000000";
        case '/': return "00001000100001000100010001000010000";
        case '(': return "00010001000100001000010000010000010";
        case ')': return "01000001000001000010000100010001000";
        case '_': return "00000000000000000000000000000011111";
        case '%': return "11000110010001000100010001001100011";
        case ' ': return "00000000000000000000000000000000000";
        default:  return "01110000010001000100001000000000100";
    }
}

// Overlays are authored in DS-space pixels of one screen and drawn scaled
// into that screen's rect, so they keep their size relative to the image in
// every window mode. The target is either an SDL renderer (rect in drawable
// pixels) or a CPU ARGB overlay buffer for the GL presenter (rect in buffer
// pixels, alpha 0 = transparent).
struct DsCanvas {
    SDL_Rect dest;
    int width;   // DS-space width the dest rect represents
    int height;  // DS-space height the dest rect represents
};

struct DsTarget {
    SDL_Renderer* renderer = nullptr;
    uint32_t* pixels = nullptr;
    int pixels_width = 0;
    int pixels_height = 0;
    DsCanvas canvas{};
    uint32_t color = 0xFFFFFFFFu;

    void set_color(uint8_t r, uint8_t g, uint8_t b) {
        if (renderer) SDL_SetRenderDrawColor(renderer, r, g, b, 255);
        color = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
    }
    // With alpha: the renderer needs SDL_BLENDMODE_BLEND for it to show;
    // the pixel buffer composites it over what is there.
    void set_argb(uint32_t argb) {
        if (renderer)
            SDL_SetRenderDrawColor(renderer, uint8_t(argb >> 16),
                                   uint8_t(argb >> 8), uint8_t(argb),
                                   uint8_t(argb >> 24));
        color = argb;
    }
    void fill(int x, int y, int w, int h) const {
        if (canvas.width <= 0 || canvas.height <= 0) return;
        auto map_x = [&](int v) {
            return canvas.dest.x + static_cast<int>(std::floor(
                static_cast<double>(v) * canvas.dest.w / canvas.width));
        };
        auto map_y = [&](int v) {
            return canvas.dest.y + static_cast<int>(std::floor(
                static_cast<double>(v) * canvas.dest.h / canvas.height));
        };
        const int x0 = map_x(x), y0 = map_y(y);
        const SDL_Rect rect{x0, y0, std::max(1, map_x(x + w) - x0),
                            std::max(1, map_y(y + h) - y0)};
        if (renderer) {
            fill_rect(renderer, rect);
            return;
        }
        if (!pixels) return;
        const int left = std::max(rect.x, 0);
        const int top = std::max(rect.y, 0);
        const int right = std::min(rect.x + rect.w, pixels_width);
        const int bottom = std::min(rect.y + rect.h, pixels_height);
        // Wholly off the buffer: left > right would make std::fill below
        // write backwards through memory.
        if (left >= right || top >= bottom) return;
        if ((color >> 24) == 0xFFu) {
            for (int py = top; py < bottom; ++py)
                std::fill(pixels + size_t(py) * pixels_width + left,
                          pixels + size_t(py) * pixels_width + right, color);
            return;
        }
        for (int py = top; py < bottom; ++py)
            for (int px = left; px < right; ++px) {
                uint32_t& d = pixels[size_t(py) * pixels_width + px];
                d = blend_over(color, d);
            }
    }

    // Straight-alpha "over": the overlay buffer is blended by its own alpha.
    static uint32_t blend_over(uint32_t s, uint32_t d) {
        const uint32_t sa = s >> 24, da = d >> 24;
        const uint32_t oa = sa + da * (255u - sa) / 255u;
        if (oa == 0) return 0;
        auto channel = [&](int shift) {
            const uint32_t sc = (s >> shift) & 255u, dc = (d >> shift) & 255u;
            return (sc * sa + dc * da * (255u - sa) / 255u) / oa;
        };
        return (oa << 24) | (channel(16) << 16) | (channel(8) << 8) |
               channel(0);
    }
};

// The netplay chat (chat_overlay.h) over one screen, laid out in chat
// pixels: (DS width / scale) x (192 / scale) of them over the screen's rect,
// so it follows the title's UI size. `fine` is whether the target can show
// pixels finer than the screen's (an SDL renderer can; a presenter overlay
// buffer only up to nds_compute_host_overlay_max_scale()).
struct ChatFrame {
    std::vector<NdsChatOverlayRect> rects;
    int width = 0, height = 0;  // the canvas, in chat pixels
};

bool chat_overlay_rects(int ds_width, bool fine, ChatFrame* frame) {
    const double scale = fine ? nds_chat_overlay_scale() : 1.0;
    frame->width = static_cast<int>(std::lround(ds_width / scale));
    frame->height = static_cast<int>(std::lround(kScreenHeight / scale));
    const int keep_clear = static_cast<int>(
        std::ceil(nds_touch_buttons_extent() / scale));
    return nds_chat_overlay_frame(frame->width, frame->height, &frame->rects,
                                  keep_clear);
}

// Over the target's dest rect, whatever its canvas.
void draw_chat_overlay(const DsTarget& target, const ChatFrame& frame) {
    if ((!target.renderer && !target.pixels) || frame.rects.empty()) return;
    DsTarget t = target;
    t.canvas.width = frame.width;
    t.canvas.height = frame.height;
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_BLEND);
    for (const NdsChatOverlayRect& r : frame.rects) {
        t.set_argb(r.argb);
        t.fill(r.x, r.y, r.w, r.h);
    }
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_NONE);
}

void draw_chat_overlay(const DsTarget& target) {
    static ChatFrame frame;
    if (chat_overlay_rects(target.canvas.width, target.renderer != nullptr,
                           &frame))
        draw_chat_overlay(target, frame);
}

// Where the system's on-screen keyboard starts, as a fraction of the window's
// height; negative when the system does not say.
double screen_keyboard_top(SDL_Window* window) {
#if defined(__SWITCH__)
    // A property of the patched SDL3 the Switch build links.
    return SDL_GetFloatProperty(SDL_GetWindowProperties(window),
                                "SDL.window.switch.keyboard_top", -1.0f);
#elif defined(__ANDROID__)
    (void)window;
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (!env || env->PushLocalFrame(4) != 0) return -1.0;
    double top = -1.0;
    if (auto activity = static_cast<jobject>(SDL_GetAndroidActivity())) {
        jmethodID method = env->GetMethodID(env->GetObjectClass(activity),
                                            "screenKeyboardTop", "()F");
        if (method) top = env->CallFloatMethod(activity, method);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        top = -1.0;
    }
    env->PopLocalFrame(nullptr);
    return top;
#else
    (void)window;
    return -1.0;
#endif
}

// The on-screen buttons (touch_buttons.h), every frame, over the target's
// canvas in DS pixels. Whether any shows, for the presenter's overlay.
bool touch_buttons_wanted() { return nds_touch_buttons_any(); }

// The window's top and bottom edges and the inset against the screen the
// buttons are on (touch_buttons.h), in that screen's DS pixels: the buttons
// sit at the window's edges, not the screen's, where bars lie between (a
// portrait phone has the screen mid-window). `origin_y` and `line_height`: the
// window pixels where the screen's 192 lines start and that each one takes,
// left alone when there is no window to measure.
NdsTouchButtonFrame touch_button_frame(const FrontendPresentation& presentation,
                                       int ds_width,
                                       double* origin_y = nullptr,
                                       double* line_height = nullptr) {
    NdsTouchButtonFrame frame;
    if (!presentation.windows[0]) return frame;
    int drawable_w = 0, drawable_h = 0;
    window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
    int content_w = 0, content_h = 0;
    window_content_size(presentation, 0, &content_w, &content_h);
    if (drawable_w <= 0 || drawable_h <= 0 || content_w <= 0 ||
        content_h <= 0)
        return frame;
    NdsPresentRect main{}, inset{};
    int lines = content_h;  // the lines the main rect shows
    bool bottom_free = true;
    if (presentation.single) {
        const NdsSingleLayout layout = nds_single_layout(
            presentation.window_mode, presentation.scaling, drawable_w,
            drawable_h, content_w, content_h, presentation.inset_percent,
            presentation.stacked);
        main = layout.main;
        inset = layout.inset;
    } else {
        main = window_present_rect(presentation, 0, drawable_w, drawable_h);
        if (!presentation.separate && !presentation.gl_top) {
            // Both screens in the one window: the top one is the upper half.
            lines = kScreenHeight * 2;
            bottom_free = false;
        }
    }
    if (main.w <= 0 || main.h <= 0 || lines <= 0) return frame;
    const double scale = double(main.h) / lines;
    // A taller view: its 2D is the middle 192 lines.
    const int extra = bottom_free ? std::max(content_h - kScreenHeight, 0) / 2
                                  : 0;
    if (origin_y) *origin_y = main.y + extra * scale;
    if (line_height) *line_height = scale;
    frame.top = std::min(
        0, -static_cast<int>(std::floor(std::max(main.y, 0) / scale)) - extra);
    if (bottom_free)
        frame.bottom = std::max(
            kScreenHeight,
            kScreenHeight +
                static_cast<int>(std::floor(
                    std::max(drawable_h - main.y - main.h, 0) / scale)) +
                extra);
    const double kx = double(main.w) / content_w;
    frame.left = std::min(
        0, -static_cast<int>(std::floor(std::max(main.x, 0) / kx)) -
               std::max(content_w - ds_width, 0) / 2);
    frame.right = static_cast<int>(std::floor(
                      std::max(drawable_w - main.x - main.w, 0) / kx)) +
                  std::max(content_w - ds_width, 0) / 2;
    if (!bottom_free) return frame;
    // Where the inset lies on the screen (only what sits over it can be hit).
    const int xoff = std::max(content_w - ds_width, 0) / 2;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool have_inset = false;
    const NdsInsetPieces& pieces = nds_inset_pieces();
    if (pieces.count > 0 &&
        nds_inset_overlay_flag().load(std::memory_order_relaxed) > 0) {
        // Cut into pieces: their dst is in the main screen's view pixels.
        for (int i = 0; i < pieces.count; ++i) {
            const NdsTitleInsetPiece& p = pieces.piece[i];
            if (p.dst_w <= 0.0f || p.dst_h <= 0.0f) continue;
            const double px0 = p.dst_x - xoff, py0 = p.dst_y - extra;
            const double px1 = px0 + p.dst_w, py1 = py0 + p.dst_h;
            if (!have_inset) {
                x0 = px0; y0 = py0; x1 = px1; y1 = py1;
                have_inset = true;
            } else {
                x0 = std::min(x0, px0); y0 = std::min(y0, py0);
                x1 = std::max(x1, px1); y1 = std::max(y1, py1);
            }
        }
    } else if (inset.w > 0 && inset.h > 0) {
        x0 = (inset.x - main.x) / kx - xoff;
        y0 = (inset.y - main.y) / scale - extra;
        x1 = x0 + inset.w / kx;
        y1 = y0 + inset.h / scale;
        have_inset = true;
    }
    if (have_inset) {
        frame.inset_x = static_cast<int>(std::floor(x0));
        frame.inset_y = static_cast<int>(std::floor(y0));
        frame.inset_w = static_cast<int>(std::ceil(x1)) - frame.inset_x;
        frame.inset_h = static_cast<int>(std::ceil(y1)) - frame.inset_y;
        frame.inset_beside =
            presentation.stacked ||
            nds_inset_overlay_flag().load(std::memory_order_relaxed) <= 0;
    }
    return frame;
}

void draw_touch_buttons(const DsTarget& target,
                        const NdsTouchButtonFrame& frame) {
    if (!target.renderer && !target.pixels) return;
    static std::vector<NdsTouchButtonRect> rects;
    rects.clear();
    nds_touch_buttons_layout(target.canvas.width, frame, &rects);
    static NdsTouchButtonSprites sprites;
    nds_touch_buttons_sprites(target.canvas.width, frame, &sprites);
    if (rects.empty() && sprites.rects.empty()) return;
    DsTarget t = target;
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_BLEND);
    for (const NdsTouchButtonRect& r : rects) {
        t.set_argb(r.argb);
        t.fill(r.x, r.y, r.w, r.h);
    }
    // The sprites on their own, finer canvas.
    t.canvas.width = sprites.width;
    t.canvas.height = sprites.height;
    for (const NdsTouchButtonRect& r : sprites.rects) {
        t.set_argb(r.argb);
        t.fill(r.x, r.y, r.w, r.h);
    }
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_NONE);
}

// The FPS counter's place from the window's top-left corner, in DS pixels.
constexpr int kFpsMargin = 2, kFpsHeight = 11;

// The title's status icon (status_icon.h), in the window's top-left corner,
// below the FPS counter when that shows.
void draw_status_icon(const DsTarget& target, const NdsTouchButtonFrame& frame,
                      const char* fps_counter) {
    if (!target.renderer && !target.pixels) return;
    uint32_t pixels[kNdsStatusIconPixels];
    if (!nds_status_icon_pixels(pixels)) return;
    constexpr int kSize = kNdsStatusIconSize;
    constexpr int kMargin = 6;  // clear of a phone's rounded corners
    const int x = frame.left + kMargin;
    const int y = frame.top + (fps_counter && *fps_counter
                                   ? kFpsMargin + kFpsHeight + 2 : kMargin);
    DsTarget t = target;
    for (int row = 0; row < kSize; ++row) {
        for (int column = 0; column < kSize;) {
            const uint32_t argb = pixels[row * kSize + column];
            int run = 1;
            while (column + run < kSize &&
                   pixels[row * kSize + column + run] == argb)
                ++run;
            if (argb >> 24) {
                t.set_argb(argb);
                t.fill(x + column, y + row, run, 1);
            }
            column += run;
        }
    }
}

// The screenshot's flash (screenshot.h): a white border at the edges the
// buttons sit at (touch_button_frame), over everything else.
void draw_screenshot_flash(const DsTarget& target,
                           const NdsTouchButtonFrame& frame) {
    const uint32_t alpha = nds_screenshot_flash();
    if (!alpha || (!target.renderer && !target.pixels)) return;
    constexpr int kBorder = 4;
    const int w = target.canvas.width, h = frame.bottom - frame.top;
    DsTarget t = target;
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_BLEND);
    t.set_argb(alpha << 24 | 0x00FFFFFFu);
    t.fill(0, frame.top, w, kBorder);
    t.fill(0, frame.bottom - kBorder, w, kBorder);
    t.fill(0, frame.top + kBorder, kBorder, h - 2 * kBorder);
    t.fill(w - kBorder, frame.top + kBorder, kBorder, h - 2 * kBorder);
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_NONE);
}

// The confirmation before a close (close_prompt.h), over one screen in DS
// pixels: the same list of filled rectangles as the chat's and the buttons'.
// Its dimming reaches the window's top and bottom edges (touch_button_frame),
// a line past them for the part of one the frame rounds off.
void draw_close_prompt(const DsTarget& target,
                       const NdsTouchButtonFrame& frame) {
    if ((!target.renderer && !target.pixels)) return;
    static std::vector<NdsClosePromptRect> rects;
    rects.clear();
    nds_close_prompt_rects(
        target.canvas.width, frame.top < 0 ? frame.top - 1 : 0,
        frame.bottom > kScreenHeight ? frame.bottom + 1 : kScreenHeight,
        &rects);
    if (rects.empty()) return;
    DsTarget t = target;
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_BLEND);
    for (const NdsClosePromptRect& r : rects) {
        t.set_argb(r.argb);
        t.fill(r.x, r.y, r.w, r.h);
    }
    if (t.renderer) SDL_SetRenderDrawBlendMode(t.renderer, SDL_BLENDMODE_NONE);
}

// The companion app's pairing code (companion.h), drawn like the close
// prompt. Nothing in a build without it.
bool companion_qr_drawing() {
#if NDS_COMPANION
    return nds_companion_qr_drawing();
#else
    return false;
#endif
}

void draw_companion_qr(const DsTarget& target) {
#if NDS_COMPANION
    if (!target.renderer && !target.pixels) return;
    static std::vector<NdsCompanionRect> rects;
    rects.clear();
    nds_companion_qr_rects(target.canvas.width, target.canvas.height, &rects);
    if (rects.empty()) return;
    DsTarget t = target;
    for (const NdsCompanionRect& r : rects) {
        t.set_argb(r.argb);
        t.fill(r.x, r.y, r.w, r.h);
    }
#else
    (void)target;
#endif
}

#if defined(NDS_HAVE_COMPUTE_RENDERER)
// The presenter's overlay for one screen of `ds_width`: screen pixels, or
// the chat's finer pixels while the chat shows and the presenter takes them,
// or the sprite buttons' while one shows.
// Returns the target to draw into (canvas in DS pixels); empty pixels =
// nothing to show. `want` says whether something besides the chat shows.
// `frame` is the buttons' (touch_button_frame): its top and bottom grow the
// buffer by rows above and below the screen's, to what fits, and come back as
// what they got; those rows show only while a button or the close prompt does,
// and keep the chat at the screen's own pixels where its finer ones would not
// fit with them. The screenshot's flash has them too, but not
// while the chat shows, whose text would change for its moment. The FPS
// counter (`fps`: it shows) alone has the rows above only, and leaves the chat
// its finer pixels. Its left and right grow the buffer by columns the same way,
// for the status icon, the counter and the sprite buttons out there only.
constexpr int kOverlayMaxColumns = 448;  // at one overlay pixel per DS pixel
DsTarget overlay_target(int ds_width, bool want, ChatFrame* chat,
                        bool* want_chat, std::vector<uint32_t>* buffer,
                        NdsTouchButtonFrame* frame, bool fps = false) {
    const bool rows = frame->top < 0 || frame->bottom > kScreenHeight;
    const bool grown =
        rows && (nds_touch_buttons_any() || nds_status_icon_shown() ||
                 nds_close_prompt_active() ||
                 (nds_screenshot_flash() &&
                  !chat_overlay_rects(ds_width, true, chat)));
    const bool fps_rows = !grown && fps && frame->top < 0;
    if (!grown) {
        if (!fps_rows) frame->top = 0;
        frame->bottom = kScreenHeight;
    }
    const unsigned max_scale = nds_compute_host_overlay_max_scale();
    // How many overlay pixels a line may take, with the rows (and a spare one
    // at each end) in the buffer too.
    const double finest = double(max_scale) * kScreenHeight /
        (grown ? frame->bottom - frame->top + 2 : kScreenHeight);
    *want_chat = chat_overlay_rects(
        ds_width,
        max_scale > 1 &&
            (!grown || 1.0 / nds_chat_overlay_scale() <= finest),
        chat);
    DsTarget target{};
    if (!want && !*want_chat) return target;
    int w = *want_chat ? chat->width : ds_width;
    int h = *want_chat ? chat->height : kScreenHeight;
    if (nds_touch_buttons_sprites_any()) {
        const double finer = std::max(
            std::min(1.0 / nds_touch_buttons_sprite_scale(), finest), 1.0);
        const int lines = static_cast<int>(std::lround(kScreenHeight * finer));
        if (lines > h) {
            w = static_cast<int>(std::lround(ds_width * finer));
            h = lines;
        }
    }
    int up = (-frame->top * h + kScreenHeight - 1) / kScreenHeight;
    int down = ((frame->bottom - kScreenHeight) * h + kScreenHeight - 1) /
               kScreenHeight;
    // A spare line at each end, over the part of one the frame rounds off.
    const int spare = grown || fps_rows ? 1 : 0;
    up += spare;
    down += spare;
    const int room = std::max(
        int(nds_compute_host_overlay_max_scale()) * kScreenHeight - h, 0);
    if (up + down > room) {
        up = up * room / (up + down);
        down = room - up > down ? down : room - up;
    }
    // What the rows cover, in lines, so the buttons stay inside them.
    frame->top = -std::max(up * kScreenHeight / h - spare, 0);
    frame->bottom =
        kScreenHeight + std::max(down * kScreenHeight / h - spare, 0);
    // Columns beside the screen: as many as the sprite buttons dragged out
    // there reach, and all on the left for the status icon and the counter.
    int reach_left = 0, reach_right = 0;
    nds_touch_buttons_sprites_reach(ds_width, *frame, &reach_left,
                                    &reach_right);
    if (nds_status_icon_shown() || fps) reach_left = -frame->left;
    const int most = std::max(int(max_scale) * kOverlayMaxColumns - w, 0);
    const int left =
        std::clamp((reach_left * w + ds_width - 1) / ds_width, 0, most);
    const int right = std::clamp((reach_right * w + ds_width - 1) / ds_width, 0,
                                 most - left);
    frame->left = -(left * ds_width / w);
    frame->right = right * ds_width / w;
    buffer->assign(size_t(left + w + right) * (up + h + down), 0u);
    target.pixels = buffer->data();
    target.pixels_width = left + w + right;
    target.pixels_height = up + h + down;
    target.canvas = {SDL_Rect{left, up, w, h}, ds_width, kScreenHeight};
    return target;
}

// The rows of an overlay_target buffer above and below the screen's, and the
// columns left and right of it.
unsigned overlay_margin_up(const DsTarget& target) {
    return static_cast<unsigned>(target.canvas.dest.y);
}
unsigned overlay_margin_left(const DsTarget& target) {
    return static_cast<unsigned>(target.canvas.dest.x);
}
unsigned overlay_margin_right(const DsTarget& target) {
    return static_cast<unsigned>(target.pixels_width - target.canvas.dest.x -
                                 target.canvas.dest.w);
}
unsigned overlay_margin_down(const DsTarget& target) {
    return static_cast<unsigned>(target.pixels_height - target.canvas.dest.y -
                                 target.canvas.dest.h);
}
#endif

void draw_notice_glyph(const DsTarget& target, int x, int y, char ch) {
    const char* glyph = notice_glyph(ch);
    for (int gy = 0; gy < 7; ++gy) {
        for (int gx = 0; gx < 5; ++gx) {
            if (glyph[gy * 5 + gx] == '1')
                target.fill(x + gx, y + gy, 1, 1);
        }
    }
}

// The see-through black behind the notice and the FPS counter.
void draw_text_back(DsTarget& target, int x, int y, int w, int h) {
    if (target.renderer)
        SDL_SetRenderDrawBlendMode(target.renderer, SDL_BLENDMODE_BLEND);
    target.set_argb(0x60000000u);
    target.fill(x, y, w, h);
    if (target.renderer)
        SDL_SetRenderDrawBlendMode(target.renderer, SDL_BLENDMODE_NONE);
}

void draw_savestate_notice(DsTarget target, const char* text) {
    if ((!target.renderer && !target.pixels) || !text || !*text) return;
    constexpr int kColumns = 40;
    constexpr int kRows = 5;
    constexpr int kGlyphWidth = 6;
    constexpr int kGlyphHeight = 8;
    const SDL_Rect background{5,
                              target.canvas.height - kRows * kGlyphHeight - 5,
                              kColumns * kGlyphWidth + 6,
                              kRows * kGlyphHeight + 4};
    draw_text_back(target, background.x, background.y, background.w,
                   background.h);
    target.set_color(255, 255, 255);
    int row = 0;
    int column = 0;
    for (const char* p = text; *p && row < kRows; ++p) {
        if (*p == '\n' || column == kColumns) {
            ++row;
            column = 0;
            if (*p == '\n') continue;
            if (row >= kRows) break;
        }
        draw_notice_glyph(target, background.x + 3 + column * kGlyphWidth,
                          background.y + 2 + row * kGlyphHeight, *p);
        ++column;
    }
}

// In the window's top-left corner with the buttons' frame, in the screen's
// without one.
void draw_fps_counter(DsTarget target, const char* text,
                      const NdsTouchButtonFrame& frame = {}) {
    if ((!target.renderer && !target.pixels) || !text || !*text) return;
    constexpr int kGlyphWidth = 6;
    const int columns = static_cast<int>(std::strlen(text));
    const int x = frame.left + kFpsMargin, y = frame.top + kFpsMargin;
    draw_text_back(target, x, y, columns * kGlyphWidth + 3, kFpsHeight);
    target.set_color(255, 255, 255);
    for (int column = 0; column < columns; ++column)
        draw_notice_glyph(target, x + 2 + column * kGlyphWidth, y + 2,
                          text[column]);
}

// The stylus lives in the 256x192 touch space spread over the screen's rect.
void draw_virtual_stylus(DsTarget target, float stylus_x, float stylus_y) {
    // Native DS pixels: a widened canvas's centred 256 columns.
    if (target.canvas.width > 256) {
        const int full = target.canvas.dest.w;
        target.canvas.dest.x +=
            full * ((target.canvas.width - 256) / 2) / target.canvas.width;
        target.canvas.dest.w = full * 256 / target.canvas.width;
    }
    target.canvas.width = 256;
    target.canvas.height = 192;
    const int x = static_cast<int>(std::lround(stylus_x));
    const int y = static_cast<int>(std::lround(stylus_y));
    target.set_color(255, 255, 255);
    target.fill(x - 5, y, 4, 1);
    target.fill(x + 2, y, 4, 1);
    target.fill(x, y - 5, 1, 4);
    target.fill(x, y + 2, 1, 4);
}

DsTarget sdl_ds_target(SDL_Renderer* renderer, const SDL_Rect& dest,
                       int ds_width) {
    DsTarget target{};
    target.renderer = renderer;
    target.canvas = {dest, ds_width, kScreenHeight};
    return target;
}

bool create_presentation(const NdsFrontendOptions& options,
                         FrontendPresentation& presentation,
                         bool allow_gl_top = true) {
    presentation.separate =
        options.screen_layout == NdsScreenLayout::Separate;
    presentation.single = options.screen_layout == NdsScreenLayout::Single;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    const char* direct_selection =
        std::getenv("NDS_COMPUTE_DIRECT_PRESENT");
    const bool direct_enabled =
        !direct_selection || !*direct_selection ||
        std::strcmp(direct_selection, "1") == 0;
    // The GL presenter is asked for up front, whatever the startup
    // multiplier, even at the menu's "Original" (resolution_scale 0): the
    // menu can pick a percent at runtime (it is only offered with this
    // presenter), auto scale can move between 1x and HD, and the presenter
    // runs at 1x too, so a change never recreates windows. Gating it on
    // resolution_scale > 0 made "Original" stick: saved as 0, the next launch
    // had no presenter and the setting greyed out.
    presentation.gl_top = (presentation.separate || presentation.single) &&
        allow_gl_top &&
        nds_gpu3d_renderer_prefers_compute() &&
        direct_enabled;
#endif
    presentation.antialiasing = options.antialiasing;
    presentation.window_mode = options.window_mode;
    presentation.scaling = options.scaling;
    presentation.resolution_scale = options.resolution_scale;
    presentation.internal_resolution = options.internal_resolution;
    presentation.inset_percent =
        presentation.single ? options.second_screen_size : 0;
    nds_title_set_second_screen_size(options.second_screen_size);
    const int aa_scale = presentation.gl_top ? 1 : options.antialiasing >= 8 ? 4 :
                         options.antialiasing >= 4 ? 3 :
                         options.antialiasing >= 2 ? 2 : 1;
    presentation.configured_sample_scale =
        std::max<int>(options.supersampling, aa_scale);
    presentation.sample_scale = presentation.configured_sample_scale;
    for (int screen = 0; screen < 2; ++screen) {
        const uint8_t bit = static_cast<uint8_t>(1u << screen);
        // A width that follows the window starts native.
        if (!options.adaptive_dynamic && (options.adaptive_screens & bit) &&
            (options.adaptive_supported & bit)) {
            presentation.screen_widths[screen] =
                options.adaptive_max_width[screen];
        }
    }
    presentation.canvas_width = std::max(
        presentation.screen_widths[0],
        presentation.screen_widths[1]);
    const int first_height = presentation.separate || presentation.single
        ? kScreenHeight * kWindowScale
        : kScreenHeight * 2 * kWindowScale;
    const uint64_t top_window_flags =
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
        (presentation.gl_top ? accelerated_window_flag() : 0u);
    const std::string single_title = nds_game_display_name(options);
    presentation.windows[0] = create_window(
        presentation.separate ? "ndsrecomp - Top Screen"
        : presentation.single ? single_title.c_str()
                              : "ndsrecomp firmware preview",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        (presentation.separate ? presentation.screen_widths[0]
                               : presentation.canvas_width) * kWindowScale *
            (100 + presentation.inset_percent) / 100,
        first_height,
        top_window_flags);
    if (!presentation.windows[0]) {
        std::fprintf(stderr, "[sdl] window failed: %s\n", SDL_GetError());
        return false;
    }
    NdsInitialWindowSize initial_size{
        presentation.screen_widths[0] * kWindowScale,
        presentation.screen_widths[1] * kWindowScale, first_height};
    if (options.window_scale) {
        SDL_Rect usable{};
        float coordinate_scale = 1.0f;
#if defined(NDS_HAVE_SDL3)
        const auto display = SDL_GetDisplayForWindow(presentation.windows[0]);
        SDL_GetDisplayUsableBounds(display, &usable);
        const float density = SDL_GetWindowPixelDensity(presentation.windows[0]);
        if (density > 0)
            coordinate_scale = SDL_GetWindowDisplayScale(presentation.windows[0]) / density;
#else
        const int display = SDL_GetWindowDisplayIndex(presentation.windows[0]);
        SDL_GetDisplayUsableBounds(display, &usable);
#endif
        initial_size = nds_initial_window_size(
            presentation.screen_widths[0], presentation.screen_widths[1],
            presentation.separate, options.window_scale, coordinate_scale,
            usable.w, usable.h, presentation.single,
            presentation.inset_percent);
        SDL_SetWindowSize(presentation.windows[0],
            presentation.separate ? initial_size.top_width
                : std::max(initial_size.top_width, initial_size.bottom_width) *
                      (100 + presentation.inset_percent) / 100,
            initial_size.height);
        SDL_SetWindowPosition(presentation.windows[0],
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        if (presentation.separate && usable.w > 96) {
            const int pair_width = initial_size.top_width + initial_size.bottom_width + 32;
            SDL_SetWindowPosition(presentation.windows[0],
                usable.x + (usable.w - pair_width) / 2,
                usable.y + (usable.h - initial_size.height) / 2);
        }
        std::fprintf(stderr,
            "[sdl] initial window scale=%u dpi=%.3f top=%dx%d bottom=%dx%d\n",
            options.window_scale, coordinate_scale, initial_size.top_width,
            initial_size.height, initial_size.bottom_width, initial_size.height);
    }
    // The size the user last left the window at wins over the scale-derived
    // one. The two-window layout has no single size to restore.
    if (!presentation.separate && options.window_width >= 160 &&
        options.window_height >= 160) {
        SDL_SetWindowSize(presentation.windows[0], options.window_width,
                          options.window_height);
        SDL_SetWindowPosition(presentation.windows[0],
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        std::fprintf(stderr, "[sdl] restored window size %dx%d\n",
                     options.window_width, options.window_height);
    }
    if (!presentation.gl_top) {
        presentation.renderers[0] = create_renderer(presentation.windows[0]);
        if (!presentation.renderers[0]) {
            std::fprintf(stderr, "[sdl] renderer failed: %s\n", SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
    }

    if (presentation.separate) {
        int top_x = 0;
        int top_y = 0;
        SDL_GetWindowPosition(presentation.windows[0], &top_x, &top_y);
        presentation.windows[1] = create_window(
            "ndsrecomp - Bottom Screen",
            top_x + initial_size.top_width + 32,
            top_y,
            initial_size.bottom_width,
            initial_size.height,
            SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        if (!presentation.windows[1]) {
            std::fprintf(stderr, "[sdl] bottom window failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
        presentation.renderers[1] =
            create_renderer(presentation.windows[1]);
        if (!presentation.renderers[1]) {
            std::fprintf(stderr, "[sdl] bottom renderer failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
    } else {
        presentation.windows[1] = presentation.windows[0];
        presentation.renderers[1] = presentation.renderers[0];
    }

    // Fullscreen is applied only after both separate-layout windows have their
    // final placement. The primary combined/top window is deliberately the
    // sole target so the separate touch window remains usable.
    if (!set_window_fullscreen(presentation.windows[0], options.fullscreen)) {
        std::fprintf(stderr, "[sdl] fullscreen (%s) failed: %s\n",
                     nds_fullscreen_mode_name(options.fullscreen),
                     SDL_GetError());
        destroy_presentation(presentation);
        return false;
    }

    for (int screen = 0; screen < 2; ++screen) {
        // The single GL window presents both LCDs through the GL presenter.
        if ((screen == 0 || presentation.single) && presentation.gl_top) {
            presentation.window_ids[screen] =
                SDL_GetWindowID(presentation.windows[screen]);
            continue;
        }
        presentation.textures[screen] = SDL_CreateTexture(
            presentation.renderers[screen], SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING,
            presentation.screen_widths[screen], kScreenHeight);
        if (!presentation.textures[screen]) {
            std::fprintf(stderr, "[sdl] texture failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
        if (!set_texture_scale_nearest(presentation.textures[screen])) {
            std::fprintf(stderr, "[sdl] texture scale mode failed: %s\n",
                         SDL_GetError());
            destroy_presentation(presentation);
            return false;
        }
        if (presentation.sample_scale > 1) {
            presentation.sample_targets[screen] = SDL_CreateTexture(
                presentation.renderers[screen], SDL_PIXELFORMAT_ARGB8888,
                SDL_TEXTUREACCESS_TARGET,
                presentation.screen_widths[screen] *
                    presentation.sample_scale,
                kScreenHeight * presentation.sample_scale);
            if (!presentation.sample_targets[screen]) {
                std::fprintf(stderr,
                             "[sdl] supersample target failed: %s\n",
                             SDL_GetError());
                destroy_presentation(presentation);
                return false;
            }
            if (!set_texture_scale_nearest(
                    presentation.sample_targets[screen])) {
                std::fprintf(
                    stderr,
                    "[sdl] supersample target scale mode failed: %s\n",
                    SDL_GetError());
                destroy_presentation(presentation);
                return false;
            }
        }
        presentation.window_ids[screen] =
            SDL_GetWindowID(presentation.windows[screen]);
    }
    return true;
}

void render_screen(FrontendPresentation& presentation, int screen,
                   const SDL_Rect& destination) {
    SDL_Renderer* renderer = presentation.renderers[screen];
    SDL_Texture* source = presentation.textures[screen];
    // The supersample target is an exact multiple of the native texture, so
    // that hop stays nearest; only the final draw into `destination` follows
    // the scaling filter.
    const bool linear = presentation.scaling == NdsScalingFilter::Bilinear;
    if (presentation.sample_scale > 1 && presentation.sample_targets[screen]) {
        set_texture_scale_nearest(source);
        SDL_SetRenderTarget(renderer, presentation.sample_targets[screen]);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        render_texture(renderer, source, nullptr);
        SDL_SetRenderTarget(renderer, nullptr);
        source = presentation.sample_targets[screen];
    }
    set_texture_scale_linear(source, linear);
    render_texture(renderer, source, &destination);
}

struct PresentationTicks {
    uint64_t upload = 0;
    uint64_t draw = 0;
    uint64_t swap = 0;
    uint64_t pool_wait = 0, gl_setup = 0, gl_error = 0, overlay = 0;
    bool ok = true;
};

// All-or-nothing. The only fallible step is the renderer rebuild, so it runs
// FIRST and nothing else is touched until it has succeeded: a failed apply
// leaves the readback latency, the sample scale and the HD emit flag exactly
// as the currently installed stage left them, so the caller can report the
// stage that is actually running.
bool apply_performance_governor_stage(
        FrontendPresentation& presentation,
        uint8_t stage, uint8_t requested_scale) {
    // The governor caps the requested multiplier (fixed or auto); it never
    // raises it.
    const uint8_t target_scale = stage >= 2u ? 1u : requested_scale;
    if (!nds_gpu3d_set_runtime_internal_scale(target_scale)) {
        std::fprintf(stderr,
                     "[governor] could not apply internal scale %u\n",
                     static_cast<unsigned>(target_scale));
        return false;
    }
    nds_gpu3d_set_display_readback_latency(stage >= 1u);
    presentation.sample_scale =
        stage >= 2u ? 1 : presentation.configured_sample_scale;
    nds_gpu2d_set_hd_emit(target_scale > 1u &&
                          presenter_composes_3d(presentation));
    return true;
}

#if defined(NDS_HAVE_COMPUTE_RENDERER)
// Two native-sized slots. Only the producer writes the building slot; main
// presents the prior completed slot, then joins before consuming/reusing either
// slot or touching live simulation. No CPU images grow with internal scale.
struct OwnedPresentationFrame {
    std::vector<uint32_t> pixels[2], native_top, objects, raster;
    std::shared_ptr<NdsGpu2dHdSurfaces> hd_surfaces;
    // Of the copies in pixels and fixed_base/fixed_layer; 0 = not known.
    uint64_t pixel_serial[2]{}, fixed_serial{};
    std::vector<uint32_t> fixed_base, fixed_layer;
    std::vector<int16_t> pcm;
    NdsComputePresentationFrame gl{};
    NdsGpu2dFixedLayersFrame fixed{};
    uint16_t widths[2]{256,256};
    // gpu2d's presented view of each LCD, for the dynamic layout.
    int view_heights[2]{192,192}, view_widths[2]{256,256};
    int hd_screen{};  // the LCD the HD surfaces and fixed layers are for
    uint64_t system_timestamp{}, audio_epoch{}, digest_epoch{}, job{}, adaptive_ticks{};
    uint64_t catchup_frames{};  // nds_spu_catchup_frames() when pcm was taken
    uint64_t emu_begin{}, emu_end{}, cycles_begin{}, cycles_end{};
    bool direct{}, valid{}, powered_off{}, has_fixed{};

    // hd_screen: the one nds_gpu2d_set_hd_screen last set, which the
    // presenter set while the producer was joined.
    void Capture(const NdsFrontendOptions& options, bool gl_top, int screen) {
        nds_gpu3d_finish_geometry();
        valid=false; gl={}; pcm.clear(); has_fixed=false; hd_screen=screen;
        powered_off=nds_powered_off();
        if (powered_off || nds_gpu3d_compute_runtime_failed()) return;
        const auto* native=nds_gpu2d_framebuffer(0);
        // Only observe_top_black_bands reads it.
        if (g_black_band.enabled) native_top.assign(native,native+256u*192u);
        else native_top.clear();
        const uint32_t* top=native;
        const uint32_t* bottom=nds_gpu2d_framebuffer(1);
        widths[0]=widths[1]=256;
        nds_gpu2d_invalidate_hd_frame();
        direct=nds_gpu2d_direct_present_frame_active();
        uint64_t serial[2]{};
        const auto start=SDL_GetPerformanceCounter();
        const bool native_hd=gl_top && nds_gpu3d_internal_scale()>1u &&
                             nds_gpu3d_output_width()==256u;
        const bool fixed_layers=nds_gpu2d_fixed_layers_requested();
        if (((options.adaptive_screens & NDS_ADAPTIVE_TOP) ||
             ((native_hd || fixed_layers) && screen == 0)) && !direct)
            top=nds_gpu2d_adaptive_framebuffer(0,&widths[0]), serial[0]=nds_gpu2d_adaptive_serial(0);
        else if (direct) widths[0]=nds_gpu3d_output_width();
        if ((options.adaptive_screens & NDS_ADAPTIVE_BOTTOM) ||
            ((native_hd || fixed_layers) && screen == 1))
            bottom=nds_gpu2d_adaptive_framebuffer(1,&widths[1]), serial[1]=nds_gpu2d_adaptive_serial(1);
        adaptive_ticks=SDL_GetPerformanceCounter()-start;
        // An image this slot has already is not copied again.
        const auto keep=[&](int s,const uint32_t* image,size_t count) {
            if (!serial[s] || serial[s]!=pixel_serial[s] || pixels[s].size()!=count)
                pixels[s].assign(image,image+count);
            pixel_serial[s]=serial[s];
        };
        keep(0,top,(direct ? 256u : widths[0])*192u);
        keep(1,bottom,widths[1]*192u);
        for (int s=0; s<2; ++s) {
            view_heights[s]=nds_gpu2d_presented_view_height(s);
            view_widths[s]=nds_gpu2d_presented_view_width(s,widths[s]);
        }
        has_fixed=!direct && nds_gpu2d_fixed_layers_frame(&fixed);
        if (has_fixed) {
            const size_t base_count=size_t(widths[screen & 1])*192u;
            const bool same=fixed.serial && fixed.serial==fixed_serial;
            // Usually the very image copied into pixels above.
            if (fixed.base==(screen&1 ? bottom : top)) {
                fixed.base=pixels[screen&1].data();
                if (!same) fixed_base.clear();
            } else {
                if (!same || fixed_base.size()!=base_count)
                    fixed_base.assign(fixed.base,fixed.base+base_count);
                fixed.base=fixed_base.data();
            }
            if (!same) fixed_layer.assign(fixed.layer,fixed.layer+256u*192u);
            fixed.layer=fixed_layer.data();
            fixed_serial=fixed.serial;
        }
        gl.has_direct=nds_gpu2d_direct_frame(&gl.direct);
        if (gl.has_direct) {
            objects.assign(gl.direct.object_pixels,
                           gl.direct.object_pixels+gl.direct.width*192u);
            gl.direct.object_pixels=objects.data();
            if (gl.direct.raster_params) {
                raster.assign(gl.direct.raster_params,gl.direct.raster_params+192u*4u);
                gl.direct.raster_params=raster.data();
            }
        }
        gl.has_hd=nds_gpu2d_hd_frame_take(&gl.hd,&hd_surfaces);
        gl.native_texture=nds_gpu3d_compute_output_texture();
        gl.hires_texture=nds_gpu3d_compute_output_texture_hires();
        gl.scale=nds_gpu3d_internal_scale();
        std::array<int16_t,2048> samples{};
        for (uint32_t frames; (frames=nds_spu_read_output(samples.data(),1024));) {
            if (pcm.size()+frames*2u>65536u)
                throw std::runtime_error("CPU frame PCM exceeds bounded publication");
            pcm.insert(pcm.end(),samples.begin(),samples.begin()+frames*2u);
        }
        system_timestamp=scheduler_system_timestamp();
        audio_epoch=nds_spu_presentation_epoch();
        catchup_frames=nds_spu_catchup_frames();
        valid=true;
    }
};
#endif

#if defined(NDS_HAVE_COMPUTE_RENDERER)
// Hands the presenter this frame's fixed-size layers, if gpu2d split them:
// the layer at its scale about its native anchor, and the image without it.
// The layer is the native 256 columns; the image without it is `width`
// wide. Returns whether it did; the caller clears it after the present.
// `owned` is the frame's copy when the CPU producer runs ahead; else gpu2d's.
bool set_fixed_layers(int width,
                      const NdsGpu2dFixedLayersFrame* owned = nullptr) {
    NdsGpu2dFixedLayersFrame fixed{};
    if (owned) fixed = *owned;
    if (width < 256 || (!owned && !nds_gpu2d_fixed_layers_frame(&fixed)))
        return false;
    const float s = fixed.scale;
    nds_compute_host_set_layer(fixed.layer, fixed.base, unsigned(width),
                               float(fixed.anchor_x) / 256.0f * (1.0f - s),
                               float(fixed.anchor_y) / 192.0f * (1.0f - s),
                               s, s);
    return true;
}
#endif

// One separate-layout window: clear, draw its screen into the presentation
// rect, then the overlays that belong to it. Does not present.
void draw_separate_screen(FrontendPresentation& presentation, int screen,
                          bool virtual_stylus_visible, float virtual_stylus_x,
                          float virtual_stylus_y,
                          const char* savestate_notice,
                          const char* fps_counter) {
    SDL_Renderer* renderer = presentation.renderers[screen];
    SDL_SetRenderDrawColor(renderer, 20, 20, 20, 255);
    SDL_RenderClear(renderer);
    int drawable_w = 0, drawable_h = 0;
    window_drawable_size(presentation, screen, &drawable_w, &drawable_h);
    const NdsPresentRect rect =
        window_present_rect(presentation, screen, drawable_w, drawable_h);
    const SDL_Rect screen_rect{rect.x, rect.y, rect.w, rect.h};
    render_screen(presentation, screen, screen_rect);
    const DsTarget target = sdl_ds_target(
        renderer, screen_rect, presentation.screen_widths[screen]);
    if (virtual_stylus_visible)
        draw_virtual_stylus(target, virtual_stylus_x, virtual_stylus_y);
    if (screen == 0) {
        draw_chat_overlay(target);
        const NdsTouchButtonFrame frame = touch_button_frame(
            presentation, presentation.screen_widths[0]);
        draw_touch_buttons(target, frame);
        draw_status_icon(target, frame, fps_counter);
        // The confirmation before a close, on the screen with the game's keys.
        draw_close_prompt(target, frame);
        draw_companion_qr(target);
        draw_screenshot_flash(target, frame);
    }
    draw_savestate_notice(target, savestate_notice);
    draw_fps_counter(target, fps_counter);
}

// Single-screen layout: present presentation.shown_screen, with the other LCD
// as an optional inset next to it, the virtual stylus on the LCD it is over
// (g_virtual_stylus_screen) and the savestate notice on the shown screen.
// The GL window has no SDL renderer, so there the stylus and notice go
// through the presenter's overlay layer.
PresentationTicks present_single_screen(FrontendPresentation& presentation,
                                        const uint32_t* top_pixels,
                                        int top_width,
                                        const uint32_t* bottom_pixels,
                                        int bottom_width,
                                        bool virtual_stylus_visible,
                                        float virtual_stylus_x,
                                        float virtual_stylus_y,
                                        const char* savestate_notice,
                                        const char* fps_counter
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                                        ,const OwnedPresentationFrame* packet = nullptr
#endif
                                        ) {
    PresentationTicks ticks{};
    const int shown = presentation.shown_screen & 1;
    const uint32_t* pixels = shown ? bottom_pixels : top_pixels;
    const int width = shown ? bottom_width : top_width;
    const uint32_t* other_pixels = shown ? top_pixels : bottom_pixels;
    const int other_width = shown ? top_width : bottom_width;
    // The inset's LCD may be the one with the 3D, which the host composes
    // there: its pixels here then lack the 3D.
    bool inset_composed = false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    NdsComputeInset3d inset_3d{};
    bool inset_black = false;  // faded out
    if (presentation.gl_top && !presentation.dual && other_width > 0 &&
        nds_compute_host_supports_inset_3d() &&
        (packet ? packet->hd_screen : presentation.hd_screen) == (shown ^ 1)) {
        NdsGpu2dHdFrame hd{};
        inset_3d.here = true;
        inset_3d.composed = inset_composed = nds_compute_host_inset_3d_ready(
            packet ? &packet->gl : nullptr,
            static_cast<unsigned>(other_width), &hd);
        inset_black = inset_composed && (hd.master_bright >> 14) == 2u &&
                      (hd.master_bright & 0x1Fu) >= 16u;
    }
#endif
    // The title may draw the inset over the main screen, see-through, whole
    // or cut into pieces.
    int overlay = 0;
    NdsInsetPieces& pieces = nds_inset_pieces();
    pieces.count = 0;
    if (presentation.inset_percent > 0 && !presentation.stacked &&
        other_pixels && other_width > 0) {
        static std::vector<uint32_t> overlay_pixels;
        overlay_pixels.resize(size_t(other_width) * kScreenHeight);
        const uint32_t* asked = other_pixels;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        // The title sets each pixel's alpha from the image. The composed one
        // is only on the GPU: a plain grey one (black when faded out) gives
        // the opacity of the whole.
        static std::vector<uint32_t> plain;
        if (inset_composed) {
            plain.assign(overlay_pixels.size(),
                         inset_black ? 0xFF000000u : 0xFF808080u);
            asked = plain.data();
        }
#endif
        overlay = nds_title_inset_overlay(shown ^ 1, asked,
                                          other_width, overlay_pixels.data(),
                                          pieces.piece, &pieces.count);
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (overlay > 0 && inset_composed)
            inset_3d.opacity = overlay_pixels[
                size_t(kScreenHeight / 2) * other_width + other_width / 2] >> 24;
#endif
        if (overlay > 0) other_pixels = overlay_pixels.data();
    }
    {
        // Each change, for the layout flipping (the first ones only).
        static int last = -1;
        static int logged = 0;
        const int state = overlay > 0 ? (pieces.count > 0 ? 2 : 1) : 0;
        if (state != last && logged < 64) {
            ++logged;
            static const char* const kStates[] = {"beside", "over", "cut"};
            std::fprintf(stderr, "[display] second screen: %s (%d%%, %d pieces)\n",
                         kStates[state], overlay, pieces.count);
        }
        last = state;
    }
    nds_inset_overlay_flag().store(overlay, std::memory_order_relaxed);
    nds_inset_corner_flag().store(overlay > 0 ? nds_title_inset_corner() : 0,
                                  std::memory_order_relaxed);
    const bool stylus =
        virtual_stylus_visible && shown == g_virtual_stylus_screen;
    // On the inset, the cursor is drawn on a copy of its LCD, or alone when
    // the host composes that LCD.
    bool inset_cursor = false;
    if (virtual_stylus_visible && g_virtual_stylus_screen == (shown ^ 1) &&
        presentation.inset_percent > 0 && other_pixels && other_width > 0) {
        static std::vector<uint32_t> inset_stylus;
        if (inset_composed)
            inset_stylus.assign(size_t(other_width) * kScreenHeight, 0u);
        else
            inset_stylus.assign(
                other_pixels,
                other_pixels + size_t(other_width) * kScreenHeight);
        inset_cursor = true;
        DsTarget target{};
        target.pixels = inset_stylus.data();
        target.pixels_width = other_width;
        target.pixels_height = kScreenHeight;
        target.canvas = {SDL_Rect{0, 0, other_width, kScreenHeight},
                         other_width, kScreenHeight};
        draw_virtual_stylus(target, virtual_stylus_x, virtual_stylus_y);
        other_pixels = inset_stylus.data();
    }
    if (inset_composed && !inset_cursor) other_pixels = nullptr;
    if (presentation.gl_top) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        // The OBJ-only direct path draws engine A on the top LCD only.
        NdsGpu2dDirectFrame direct_frame{};
        const bool direct = shown == 0 &&
            (packet ? (direct_frame = packet->gl.direct, packet->gl.has_direct)
                    : nds_gpu2d_direct_frame(&direct_frame));
        // A packet made for the other LCD has no fixed layers for this one,
        // and its HD surfaces are the inset's.
        const bool packet_screen = packet && packet->hd_screen == shown;
        NdsComputePresentationFrame owned{};
        if (packet) {
            owned = packet->gl;
            owned.has_hd = (packet_screen || inset_composed) && owned.has_hd;
        }
        static std::vector<uint32_t> overlay;
        static ChatFrame chat;
        bool want_chat = false;
        NdsTouchButtonFrame buttons = touch_button_frame(presentation, width);
        const DsTarget target = overlay_target(
            width,
            stylus || (savestate_notice && *savestate_notice) ||
                (fps_counter && *fps_counter) || touch_buttons_wanted() ||
                nds_status_icon_shown() ||
                nds_close_prompt_drawing() || companion_qr_drawing() ||
                nds_screenshot_flash(),
            &chat, &want_chat, &overlay, &buttons,
            fps_counter && *fps_counter);
        const bool want_overlay = target.pixels != nullptr;
        if (want_overlay) {
            if (stylus)
                draw_virtual_stylus(target, virtual_stylus_x,
                                    virtual_stylus_y);
            if (want_chat) draw_chat_overlay(target, chat);
            draw_touch_buttons(target, buttons);
            draw_status_icon(target, buttons, fps_counter);
            draw_close_prompt(target, buttons);
            draw_companion_qr(target);
            draw_savestate_notice(target, savestate_notice);
            draw_fps_counter(target, fps_counter, buttons);
            draw_screenshot_flash(target, buttons);
        }
        nds_compute_host_set_overlay(
            want_overlay ? overlay.data() : nullptr,
            static_cast<unsigned>(target.pixels_width),
            static_cast<unsigned>(target.pixels_height),
            overlay_margin_up(target), overlay_margin_down(target),
            overlay_margin_left(target), overlay_margin_right(target));
        NdsComputePresentTicks gl_ticks{};
        gl_ticks.diagnostic =
            nds_frontend_latency::enabled.load(std::memory_order_relaxed);
        nds_compute_host_set_present_mode(presentation.window_mode,
                                          presentation.scaling);
        nds_compute_host_set_raster_request(presentation.resolution_scale,
                                            presentation.internal_resolution);
        nds_compute_host_set_inset(other_pixels,
                                   static_cast<unsigned>(other_width),
                                   presentation.inset_percent, inset_3d);
        const bool layer_set = !direct &&
            (packet ? packet_screen && packet->has_fixed &&
                          set_fixed_layers(width, &packet->fixed)
                    : set_fixed_layers(width));
        NdsGpu2dFixedLayersFrame fixed_shown{};
        if (layer_set && shown == 1 &&
            (packet ? (fixed_shown = packet->fixed, true)
                    : nds_gpu2d_fixed_layers_frame(&fixed_shown))) {
            {
                std::lock_guard<std::mutex> lock(g_touch_ui_alpha_mutex);
                g_touch_ui_alpha.resize(size_t(kScreenWidth) * kScreenHeight);
                for (size_t i = 0; i < g_touch_ui_alpha.size(); ++i)
                    g_touch_ui_alpha[i] = (fixed_shown.layer[i] >> 24) != 0;
            }
            g_touch_ui_anchor_x.store(float(fixed_shown.anchor_x));
            g_touch_ui_anchor_y.store(float(fixed_shown.anchor_y));
            g_touch_ui_scale.store(fixed_shown.scale);
        } else {
            g_touch_ui_scale.store(1.0f);
        }
        const bool ok = nds_compute_host_present_top(
            pixels, static_cast<uint16_t>(width),
            direct ? &direct_frame : nullptr, &gl_ticks,
            presentation.antialiasing, packet ? &owned : nullptr);
        nds_compute_host_set_overlay(nullptr, 0);
        nds_compute_host_set_inset(nullptr, 0, 0);
        nds_compute_host_set_layer(nullptr, nullptr, 0, 0, 0, 0, 0);
        if (!ok) {
            std::fprintf(stderr, "[gpu3d] single-screen presentation failed\n");
            ticks.ok = false;
            return ticks;
        }
        ticks.upload += gl_ticks.upload;
        ticks.draw += gl_ticks.draw;
        ticks.swap += gl_ticks.swap;
        ticks.gl_setup = gl_ticks.setup;
        ticks.gl_error = gl_ticks.error;
#endif
        return ticks;
    }
    uint64_t start = SDL_GetPerformanceCounter();
    SDL_UpdateTexture(presentation.textures[shown], nullptr, pixels,
                      width * sizeof(uint32_t));
    if (presentation.inset_percent > 0) {
        SDL_UpdateTexture(presentation.textures[shown ^ 1], nullptr,
                          other_pixels, other_width * sizeof(uint32_t));
        SDL_SetTextureBlendMode(presentation.textures[shown ^ 1],
                                overlay > 0 ? SDL_BLENDMODE_BLEND
                                            : SDL_BLENDMODE_NONE);
    }
    ticks.upload += SDL_GetPerformanceCounter() - start;
    SDL_Renderer* renderer = presentation.renderers[0];
    start = SDL_GetPerformanceCounter();
    SDL_SetRenderDrawColor(renderer, 20, 20, 20, 255);
    SDL_RenderClear(renderer);
    int drawable_w = 0, drawable_h = 0;
    window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
    const NdsSingleLayout layout = nds_single_layout(
        presentation.window_mode, presentation.scaling, drawable_w, drawable_h,
        width, kScreenHeight, presentation.inset_percent,
        presentation.stacked);
    const NdsPresentRect& rect = layout.main;
    const SDL_Rect screen_rect{rect.x, rect.y, rect.w, rect.h};
    render_screen(presentation, shown, screen_rect);
    if (layout.inset.w > 0 && layout.inset.h > 0 && pieces.count > 0) {
        // Each piece straight from the inset's texture, its alpha blended.
        SDL_Texture* inset = presentation.textures[shown ^ 1];
        for (int i = 0; i < pieces.count; ++i) {
            NdsPresentRect clip{}, view{};
            const NdsTitleInsetPiece& p = pieces.piece[i];
            if (!nds_inset_piece_rects(rect, width, kScreenHeight, other_width,
                                       kScreenHeight, p, &clip, &view))
                continue;
            // The scaling filter, but never point sampling a shrunk piece.
            set_texture_scale_linear(
                inset, presentation.scaling == NdsScalingFilter::Bilinear ||
                           view.w < other_width);
#if defined(NDS_HAVE_SDL3)
            const SDL_FRect src{p.src_x, p.src_y, p.src_w, p.src_h};
            const SDL_FRect dst{float(clip.x), float(clip.y), float(clip.w),
                                float(clip.h)};
            SDL_RenderTexture(renderer, inset, &src, &dst);
#else
            const SDL_Rect src{int(p.src_x), int(p.src_y), int(p.src_w),
                               int(p.src_h)};
            const SDL_Rect dst{clip.x, clip.y, clip.w, clip.h};
            SDL_RenderCopy(renderer, inset, &src, &dst);
#endif
        }
    } else if (layout.inset.w > 0 && layout.inset.h > 0) {
        const SDL_Rect inset_rect{layout.inset.x, layout.inset.y,
                                  layout.inset.w, layout.inset.h};
        render_screen(presentation, shown ^ 1, inset_rect);
    }
    const DsTarget target = sdl_ds_target(renderer, screen_rect, width);
    if (stylus)
        draw_virtual_stylus(target, virtual_stylus_x, virtual_stylus_y);
    draw_chat_overlay(target);
    const NdsTouchButtonFrame buttons = touch_button_frame(presentation, width);
    draw_touch_buttons(target, buttons);
    draw_status_icon(target, buttons, fps_counter);
    draw_close_prompt(target, buttons);
    draw_companion_qr(target);
    draw_savestate_notice(target, savestate_notice);
    draw_fps_counter(target, fps_counter, buttons);
    draw_screenshot_flash(target, buttons);
    ticks.draw += SDL_GetPerformanceCounter() - start;
    start = SDL_GetPerformanceCounter();
    SDL_RenderPresent(renderer);
    ticks.swap += SDL_GetPerformanceCounter() - start;
    return ticks;
}

#if defined(NDS_SECOND_DISPLAY)
// The interpolated in-between present re-shows the top LCD only: the second
// panel runs at its own refresh, and a second present into it per DS frame
// could block on its vsync.
bool g_present_synthetic = false;

// Dual: the top LCD alone in the window (the single layout's path, its inset
// off), then the bottom LCD into the second display with the stylus, the
// savestate notice and the FPS counter over it, as on a separate bottom
// window. The 3D is HD on whichever of the two shows engine A's LCD.
PresentationTicks present_dual(FrontendPresentation& presentation,
                               const uint32_t* top_pixels, int top_width,
                               const uint32_t* bottom_pixels, int bottom_width,
                               bool virtual_stylus_visible,
                               float virtual_stylus_x, float virtual_stylus_y,
                               const char* savestate_notice,
                               const char* fps_counter,
                               const OwnedPresentationFrame* packet) {
    presentation.shown_screen = 0;
    presentation.inset_percent = 0;
    PresentationTicks ticks = present_single_screen(
        presentation, top_pixels, top_width, bottom_pixels, bottom_width,
        virtual_stylus_visible && g_virtual_stylus_screen == 0,
        virtual_stylus_x, virtual_stylus_y, nullptr, nullptr, packet);
    if (!ticks.ok || g_present_synthetic) return ticks;
    virtual_stylus_visible =
        virtual_stylus_visible && g_virtual_stylus_screen == 1;
    static std::vector<uint32_t> overlay;
    const bool want_overlay = virtual_stylus_visible ||
                              (savestate_notice && *savestate_notice) ||
                              (fps_counter && *fps_counter);
    DsTarget target{};
    if (want_overlay) {
        overlay.assign(size_t(bottom_width) * kScreenHeight, 0u);
        target.pixels = overlay.data();
        target.pixels_width = bottom_width;
        target.pixels_height = kScreenHeight;
        target.canvas = {SDL_Rect{0, 0, bottom_width, kScreenHeight},
                         bottom_width, kScreenHeight};
        if (virtual_stylus_visible)
            draw_virtual_stylus(target, virtual_stylus_x, virtual_stylus_y);
        draw_savestate_notice(target, savestate_notice);
        draw_fps_counter(target, fps_counter);
    }
    // A packet's HD surfaces, when it made them for the bottom LCD.
    NdsComputePresentationFrame owned{};
    if (packet) {
        owned = packet->gl;
        owned.has_hd = packet->hd_screen == 1 && owned.has_hd;
    }
    NdsComputePresentTicks bottom_ticks{};
    if (!nds_compute_host_present_bottom(
            bottom_pixels, static_cast<unsigned>(bottom_width),
            want_overlay ? overlay.data() : nullptr,
            static_cast<unsigned>(bottom_width), kScreenHeight, &bottom_ticks,
            packet ? &owned : nullptr)) {
        // Not fatal: the game goes on on the main display.
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[second-display] bottom present failed\n");
        }
    }
    ticks.upload += bottom_ticks.upload;
    ticks.draw += bottom_ticks.draw;
    ticks.swap += bottom_ticks.swap;
    return ticks;
}

// A touch on the second display as the SDL mouse event the touchscreen
// handlers take, in bottom-LCD content coordinates through the rect the
// bottom present draws into. Only the first finger is sent.
void push_second_display_touch(const NdsSecondDisplayTouch& touch,
                               const FrontendPresentation& presentation,
                               bool* held) {
    if (touch.width <= 0 || touch.height <= 0) return;
    const int content_w = presentation.screen_widths[1];
    const NdsPresentRect rect = nds_present_rect(
        presentation.window_mode, presentation.scaling, touch.width,
        touch.height, content_w, kScreenHeight);
    float cx = 0.0f, cy = 0.0f;
    nds_present_rect_to_content(rect, content_w, kScreenHeight, touch.x,
                                touch.y, &cx, &cy);
    SDL_Event event{};
    switch (touch.action) {
        case NdsSecondDisplayTouch::Down:
            event.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
            *held = true;
            break;
        case NdsSecondDisplayTouch::Move:
            if (!*held) return;
            event.type = SDL_EVENT_MOUSE_MOTION;
            break;
        default:  // Up, Cancel
            if (!*held) return;
            event.type = SDL_EVENT_MOUSE_BUTTON_UP;
            *held = false;
            break;
    }
    if (event.type == SDL_EVENT_MOUSE_MOTION) {
        event.motion.windowID = kSecondDisplayWindowId;
        event.motion.which = SDL_TOUCH_MOUSEID;
        event.motion.state = SDL_BUTTON_LMASK;
        event.motion.x = std::floor(cx);
        event.motion.y = std::floor(cy);
    } else {
        event.button.windowID = kSecondDisplayWindowId;
        event.button.which = SDL_TOUCH_MOUSEID;
        event.button.button = SDL_BUTTON_LEFT;
        event.button.down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        event.button.clicks = 1;
        event.button.x = std::floor(cx);
        event.button.y = std::floor(cy);
    }
    sdl_push_event(event);
}
#endif

PresentationTicks present_screens(FrontendPresentation& presentation,
                                  const uint32_t* top_pixels,
                                  int top_width,
                                  const uint32_t* bottom_pixels,
                                  int bottom_width,
                                  bool virtual_stylus_visible,
                                  float virtual_stylus_x,
                                  float virtual_stylus_y,
                                  const char* savestate_notice,
                                  const char* fps_counter
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                                  ,const OwnedPresentationFrame* packet = nullptr
#endif
                                  ) {
    PresentationTicks ticks{};
#if defined(NDS_SECOND_DISPLAY)
    // The LCD this frame's HD surfaces were made for.
    nds_compute_host_set_bottom_hd(
        presentation.dual &&
        (packet ? packet->hd_screen : presentation.hd_screen) == 1);
    if (presentation.dual)
        return present_dual(presentation, top_pixels, top_width, bottom_pixels,
                            bottom_width, virtual_stylus_visible,
                            virtual_stylus_x, virtual_stylus_y,
                            savestate_notice, fps_counter, packet);
#endif
    if (presentation.single)
        return present_single_screen(
            presentation, top_pixels, top_width, bottom_pixels, bottom_width,
            virtual_stylus_visible, virtual_stylus_x,
            virtual_stylus_y, savestate_notice, fps_counter
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            ,packet
#endif
            );
    if (presentation.gl_top) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        const NdsComputePresentationFrame* owned = packet ? &packet->gl : nullptr;
        NdsGpu2dDirectFrame direct_frame{};
        const bool latency = nds_frontend_latency::enabled.load(std::memory_order_relaxed);
        const auto pool_begin = latency ? SDL_GetPerformanceCounter() : 0;
        const bool direct = owned ? (direct_frame=owned->direct,owned->has_direct)
                                  : nds_gpu2d_direct_frame(&direct_frame);
        if (latency) ticks.pool_wait = SDL_GetPerformanceCounter() - pool_begin;
        NdsComputePresentTicks gl_ticks{};
        gl_ticks.diagnostic = latency;
        nds_compute_host_set_present_mode(presentation.window_mode,
                                          presentation.scaling);
        nds_compute_host_set_raster_request(presentation.resolution_scale,
                                            presentation.internal_resolution);
        g_touch_ui_scale.store(1.0f);  // the touchscreen has its own window
        if (!direct) {
            if (!packet) set_fixed_layers(top_width);
            else if (packet->has_fixed && packet->hd_screen == 0)
                set_fixed_layers(top_width, &packet->fixed);
        }
        // The top window's overlays: the chat and the on-screen buttons.
        static std::vector<uint32_t> top_overlay;
        static ChatFrame chat;
        bool want_chat = false;
        const bool top_stylus =
            virtual_stylus_visible && g_virtual_stylus_screen == 0;
        NdsTouchButtonFrame buttons =
            touch_button_frame(presentation, top_width);
        const DsTarget top_target =
            overlay_target(top_width,
                           touch_buttons_wanted() || top_stylus ||
                               nds_status_icon_shown() ||
                               nds_close_prompt_drawing() ||
                               companion_qr_drawing() ||
                               nds_screenshot_flash(),
                           &chat, &want_chat, &top_overlay, &buttons);
        const bool want_top_overlay = top_target.pixels != nullptr;
        if (top_stylus && want_top_overlay)
            draw_virtual_stylus(top_target, virtual_stylus_x,
                                virtual_stylus_y);
        if (want_chat) draw_chat_overlay(top_target, chat);
        draw_touch_buttons(top_target, buttons);
        draw_status_icon(top_target, buttons, nullptr);
        draw_close_prompt(top_target, buttons);
        draw_companion_qr(top_target);
        draw_screenshot_flash(top_target, buttons);
        nds_compute_host_set_overlay(
            want_top_overlay ? top_overlay.data() : nullptr,
            static_cast<unsigned>(top_target.pixels_width),
            static_cast<unsigned>(top_target.pixels_height),
            overlay_margin_up(top_target), overlay_margin_down(top_target),
            overlay_margin_left(top_target),
            overlay_margin_right(top_target));
        const bool top_ok = nds_compute_host_present_top(
                top_pixels, static_cast<uint16_t>(top_width),
                direct ? &direct_frame : nullptr, &gl_ticks,
                presentation.antialiasing,owned);
        nds_compute_host_set_overlay(nullptr, 0);
        nds_compute_host_set_layer(nullptr, nullptr, 0, 0, 0, 0, 0);
        if (!top_ok) {
            std::fprintf(stderr, "[gpu3d] direct top presentation failed\n");
            ticks.ok = false;
            return ticks;
        }
        ticks.upload += gl_ticks.upload;
        ticks.draw += gl_ticks.draw;
        ticks.swap += gl_ticks.swap;
        ticks.gl_setup = gl_ticks.setup;
        ticks.gl_error = gl_ticks.error;
        uint64_t start = SDL_GetPerformanceCounter();
        SDL_UpdateTexture(presentation.textures[1], nullptr, bottom_pixels,
                          bottom_width * sizeof(uint32_t));
        ticks.upload += SDL_GetPerformanceCounter() - start;
        SDL_Renderer* renderer = presentation.renderers[1];
        start = SDL_GetPerformanceCounter();
        draw_separate_screen(presentation, 1,
                             virtual_stylus_visible &&
                                 g_virtual_stylus_screen == 1,
                             virtual_stylus_x, virtual_stylus_y,
                             savestate_notice, fps_counter);
        ticks.draw += SDL_GetPerformanceCounter() - start;
        start = SDL_GetPerformanceCounter();
        SDL_RenderPresent(renderer);
        ticks.swap += SDL_GetPerformanceCounter() - start;
#endif
        return ticks;
    }
    uint64_t start = SDL_GetPerformanceCounter();
    SDL_UpdateTexture(presentation.textures[0], nullptr, top_pixels,
                      top_width * sizeof(uint32_t));
    SDL_UpdateTexture(presentation.textures[1], nullptr, bottom_pixels,
                      bottom_width * sizeof(uint32_t));
    ticks.upload += SDL_GetPerformanceCounter() - start;
    if (!presentation.separate) {
        SDL_Renderer* renderer = presentation.renderers[0];
        start = SDL_GetPerformanceCounter();
        SDL_SetRenderDrawColor(renderer, 20, 20, 20, 255);
        SDL_RenderClear(renderer);
        int drawable_w = 0, drawable_h = 0;
        window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
        const NdsPresentRect rect =
            window_present_rect(presentation, 0, drawable_w, drawable_h);
        const int canvas_w = presentation.canvas_width;
        const int canvas_h = kScreenHeight * 2;
        const SDL_Rect top_rect = content_sub_rect(
            rect, canvas_w, canvas_h,
            (canvas_w - presentation.screen_widths[0]) / 2, 0,
            presentation.screen_widths[0], kScreenHeight);
        const SDL_Rect bottom_rect = content_sub_rect(
            rect, canvas_w, canvas_h,
            (canvas_w - presentation.screen_widths[1]) / 2, kScreenHeight,
            presentation.screen_widths[1], kScreenHeight);
        render_screen(presentation, 0, top_rect);
        render_screen(presentation, 1, bottom_rect);
        const DsTarget top_target = sdl_ds_target(
            renderer, top_rect, presentation.screen_widths[0]);
        if (virtual_stylus_visible && g_virtual_stylus_screen == 0)
            draw_virtual_stylus(top_target, virtual_stylus_x,
                                virtual_stylus_y);
        draw_chat_overlay(top_target);
        const NdsTouchButtonFrame buttons = touch_button_frame(
            presentation, presentation.screen_widths[0]);
        draw_touch_buttons(top_target, buttons);
        draw_status_icon(top_target, buttons, nullptr);
        draw_close_prompt(top_target, buttons);
        draw_companion_qr(top_target);
        draw_screenshot_flash(top_target, buttons);
        const DsTarget target = sdl_ds_target(
            renderer, bottom_rect, presentation.screen_widths[1]);
        if (virtual_stylus_visible && g_virtual_stylus_screen == 1)
            draw_virtual_stylus(target, virtual_stylus_x, virtual_stylus_y);
        draw_savestate_notice(target, savestate_notice);
        draw_fps_counter(target, fps_counter);
        ticks.draw += SDL_GetPerformanceCounter() - start;
        start = SDL_GetPerformanceCounter();
        SDL_RenderPresent(renderer);
        ticks.swap += SDL_GetPerformanceCounter() - start;
        return ticks;
    }

    for (int screen = 0; screen < 2; ++screen) {
        SDL_Renderer* renderer = presentation.renderers[screen];
        start = SDL_GetPerformanceCounter();
        draw_separate_screen(presentation, screen,
                             screen == g_virtual_stylus_screen &&
                                 virtual_stylus_visible,
                             virtual_stylus_x, virtual_stylus_y,
                             screen == 1 ? savestate_notice : nullptr,
                             screen == 1 ? fps_counter : nullptr);
        ticks.draw += SDL_GetPerformanceCounter() - start;
        start = SDL_GetPerformanceCounter();
        SDL_RenderPresent(renderer);
        ticks.swap += SDL_GetPerformanceCounter() - start;
    }
    return ticks;
}

} // namespace

#if defined(__SWITCH__)
void nds_stop_title_updater() { title_updater().Stop(); }
#endif

int nds_run_interactive_frontend(const NdsFrontendOptions& initial_options) {
    NdsFrontendOptions options = initial_options;
    g_window_icon = &options.window_icon_rgba;
    // Wayland identifies a window by app id, not by title or icon.
#if defined(NDS_HAVE_SDL3)
    SDL_SetHint(SDL_HINT_APP_ID, options.app_name.empty()
                                     ? "ndsrecomp" : options.app_name.c_str());
#endif
    // Gamepads keep driving the game while its window is not focused.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#if defined(__ANDROID__) && defined(SDL_HINT_ANDROID_TRAP_BACK_BUTTON)
    // Back (button or gesture) arrives as a key instead of finishing the
    // activity, so the close confirmation can answer it.
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#endif
#if defined(__ANDROID__)
    // Any orientation the sensor reports: the window follows the rotation,
    // and in portrait the single layout puts the second screen above the
    // main one. Without the hint SDL picks one from the first window size.
    SDL_SetHint(SDL_HINT_ORIENTATIONS,
                "LandscapeLeft LandscapeRight Portrait PortraitUpsideDown");
    // Always fullscreen (immersive, no status or navigation bar): a phone
    // has no window to size, so settings.toml's fullscreen is not read and
    // Alt+Enter does not toggle it.
    options.fullscreen = NdsFullscreenMode::Borderless;
#endif
#if defined(__SWITCH__)
    // One window, always the size of the screen: SDL resizes it when the
    // console is docked, but only while it is not "fullscreen".
    options.screen_layout = NdsScreenLayout::Single;
    options.fullscreen = NdsFullscreenMode::Off;
    options.window_scale = 0;
    options.window_width = 0;
    options.window_height = 0;
#endif
    SDL_SetMainReady();
    // SDL_INIT_TIMER matters on Windows: it raises the OS timer resolution
    // to 1 ms (SDL_HINT_TIMER_RESOLUTION default). Without it SDL_Delay(1)
    // sleeps a full ~15.6 ms scheduler quantum, so the audio-queue throttle
    // overshoots every frame, pinning the loop at ~57 FPS and cyclically
    // starving the audio queue (the audible boot crackle).
    if (!sdl_init_frontend()) {
        std::fprintf(stderr, "[sdl] init failed: %s\n", SDL_GetError());
        return 1;
    }
    if (!sdl_set_thread_priority_high())
        std::fprintf(stderr, "[sdl] thread priority unchanged: %s\n",
                     SDL_GetError());

#if !defined(NDS_HAVE_SDL3)
    if (!SDL_SetHintWithPriority(SDL_HINT_RENDER_SCALE_QUALITY, "0",
                                 SDL_HINT_OVERRIDE)) {
        std::fprintf(stderr,
                     "[sdl] render scale quality hint was not applied\n");
    }
#endif
    FrontendPresentation presentation{};
    if (!create_presentation(options, presentation)) {
        SDL_Quit();
        return 1;
    }
    const int bottom_logical_width =
        presentation.separate || presentation.single
        ? presentation.screen_widths[1]
        : presentation.canvas_width;
    const int bottom_content_left =
        (bottom_logical_width - kScreenWidth) / 2;
    const int top_content_left = presentation.separate
        ? 0 : (presentation.canvas_width - presentation.screen_widths[0]) / 2;
    const NdsLogicalRect stacked_top_screen{
        top_content_left, 0, presentation.screen_widths[0], kScreenHeight};
    const NdsLogicalRect stacked_bottom_touch{
        bottom_content_left, kScreenHeight, kScreenWidth, kScreenHeight};
    std::fprintf(stderr,
        "[sdl] layout=%s fullscreen=%s window_mode=%s scaling=%s "
        "adaptive=%s supersampling=%ux aa=%ux internal=%ux\n",
        nds_screen_layout_name(options.screen_layout),
        nds_fullscreen_mode_name(options.fullscreen),
        nds_window_mode_name(options.window_mode),
        nds_scaling_filter_name(options.scaling),
        nds_adaptive_screens_name(options.adaptive_screens),
        static_cast<unsigned>(options.supersampling),
        static_cast<unsigned>(options.antialiasing),
        static_cast<unsigned>(options.internal_resolution));
    const uint16_t output_width = static_cast<uint16_t>(std::max(
        presentation.screen_widths[0],
        presentation.screen_widths[1]));
    if (!nds_gpu3d_set_output_width(output_width)) {
        std::fprintf(stderr,
                     "[sdl] adaptive 3D width %u is unavailable\n",
                     output_width);
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    // Must precede nds_compute_host_start(): the scale is a baked shader
    // constant, so it has to be known before the renderer compiles anything.
    //
    // Deliberately NOT gated on the direct presenter. Rendering at scale and
    // presenting at scale are separate: the scaled raster still point-samples
    // the same native surface every faithful consumer reads, so a run without
    // the GPU presenter is a valid way to prove that invariance holds. Only
    // the visible benefit needs gl_top, so that is what the notice says.
    // The multiplier the user asked for (fixed, or resolution_scale of the
    // presented rect). The perf governor caps it; the auto-scale controller
    // in the frame loop moves it as the window changes.
    const bool resolution_scale_live =
        options.resolution_scale > 0u && presentation.gl_top;
    if (options.resolution_scale > 0u && !presentation.gl_top) {
        std::fprintf(stderr,
            "[display] resolution_scale ignored: needs the OpenGL compute "
            "renderer and the separate or single layout\n");
    }
    uint8_t requested_internal_scale = options.internal_resolution;
    if (resolution_scale_live) {
        NdsPresentRect rect{};
        requested_internal_scale =
            requested_internal_scale_for(presentation, options, &rect);
        std::fprintf(stderr,
                     "[display] resolution scale %u%%: internal %ux "
                     "(presented %dx%d)\n",
                     static_cast<unsigned>(options.resolution_scale),
                     static_cast<unsigned>(requested_internal_scale),
                     rect.w, rect.h);
    }
    const uint8_t initial_internal_resolution =
        options.perf_governor_mode == NdsPerfGovernorMode::ForceStage2
            ? 1u
            : requested_internal_scale;
    if (!nds_gpu3d_set_internal_scale(initial_internal_resolution)) {
        std::fprintf(stderr,
                     "[sdl] internal resolution %ux is unavailable\n",
                     static_cast<unsigned>(initial_internal_resolution));
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    if (options.internal_resolution > 1 && !presentation.gl_top) {
        std::fprintf(stderr,
            "[sdl] internal resolution %ux renders but is not presented: "
            "the extra sample density needs the direct OpenGL top-screen "
            "presenter\n",
            static_cast<unsigned>(options.internal_resolution));
    }
    nds_texture_upscale_set_factor(options.texture_upscale);

#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // Activate only after every fallible visible-frontend allocation. From
    // here onward teardown always destroys the compute renderer while this
    // context is current.
    if (!options.settings_path.empty()) {
        // Driver pipeline caches live beside settings.toml.
        const std::string path = options.settings_path;
        const size_t slash = path.find_last_of("/\\");
        nds_compute_host_set_cache_directory(
            slash == std::string::npos ? "." : path.substr(0, slash).c_str());
    }
    if (!nds_compute_host_start(
            presentation.gl_top ? presentation.windows[0] : nullptr)) {
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    // Auto is allowed to recover from missing/failed GL 4.3. A direct-top
    // presentation was created without an SDL renderer, so rebuild the same
    // windows on the faithful SDL/software path after that fallback.
    if (presentation.gl_top && !nds_compute_host_active()) {
        destroy_presentation(presentation);
        presentation = {};
        if (!create_presentation(options, presentation, false)) {
            SDL_Quit();
            return 1;
        }
    }
    nds_gpu2d_set_direct_present(
        nds_compute_host_has_visible_context() &&
        nds_compute_host_composes_3d() && nds_compute_host_presents_direct());
#if defined(NDS_SECOND_DISPLAY)
    // A second built-in panel takes the bottom LCD (single layout on the
    // Plume window only); the frame loop picks its surface up when it comes.
    uint64_t second_display_generation = 0;
    bool second_display_touch_held = false;
    bool second_display_enabled = options.second_display;
    if (presentation.single && presentation.gl_top &&
        nds_compute_host_active())
        nds_second_display_start(options.second_display);
    else
        std::fprintf(stderr, "[second-display] off: needs the single layout on "
                             "the Plume presenter\n");
#endif
    const char* window_direct = std::getenv("NDS_COMPUTE_WINDOW_DIRECT");
    nds_gpu2d_set_direct_windows(window_direct &&
        std::strcmp(window_direct, "1") == 0 && options.internal_resolution == 1u &&
        options.resolution_scale == 0u);
#else
    if (nds_gpu3d_renderer_policy() == NdsGpu3dRendererPolicy::Auto) {
        std::fprintf(stderr,
            "[gpu3d] OpenGL renderer not built; "
            "automatic fallback to threaded soft\n");
    }
#endif
    // The adaptive compositor only pays for the extra per-pixel stores when
    // something can consume them. Decided only now: whether the presenter
    // composes 3D depends on the renderer having started, and before that it
    // always reads false, which left the HD path off (a 1x, pixelated
    // picture) until a resize changed the multiplier and asked again.
    nds_gpu2d_set_hd_emit(initial_internal_resolution > 1 &&
                          presenter_composes_3d(presentation));

    NdsPerfGovernorState perf_governor{};
    // Auto-scale controller state (see the frame loop's join point).
    bool auto_scale_enabled = true;
    uint8_t auto_scale_candidate = 0u;
    uint64_t auto_scale_since = 0u;
    // Stage 2 drops 3D to 1x, which only relieves a GPU-bound frame; a
    // CPU-bound title (DQ9 runs ~13 ms of ARM per frame) would otherwise be
    // pinned at 1x by load the multiplier does not cause.
    NdsPerfGovernorConfig perf_governor_config{};
    // 4 ms is about the headroom such a frame has left. Boot reads 1-4 ms
    // with no real GPU load, and DQ9 plays at ~0.4 ms even with HD frames.
    perf_governor_config.min_stage2_gpu_wait_ms = 4.0;
    // Five minutes at 60 fps, then a flapping machine gets another try.
    perf_governor_config.flap_hold_frames = 18000;
    nds_perf_governor_init(&perf_governor,
                           options.perf_governor_mode,
                           perf_governor_config);
    // Governor off is byte-identical to the pre-governor frontend: the scale,
    // the HD emit flag and the readback latency were all already established
    // above from the options, so there is nothing to apply and no new way to
    // fail at startup.
    if (options.perf_governor_mode != NdsPerfGovernorMode::Off &&
        !apply_performance_governor_stage(
            presentation, perf_governor.stage, requested_internal_scale)) {
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }

    // "Frame interpolation (experimental)" — docs/frame_interpolation.md.
    // Resolved here, after the compute-renderer fallback above, because that
    // can rebuild the presentation on the SDL path and clear gl_top.
    //
    // Diagnostic-only override: NDS_FRAME_INTERPOLATION_MIN_REFRESH=<hz>
    // lowers the refresh gate so the blend path can be exercised on a 60 Hz
    // panel during validation. Leave it unset in normal use — a synthetic
    // present has nowhere to land on a display that is not comfortably above
    // 60 Hz, and forcing one only spends present time for no visible frame.
    constexpr int kInterpolationMinRefreshHz = 100;
    // The audio queue is this frontend's real-time clock, so it is also the
    // budget for the extra present: a blend happens only while the queue
    // still holds a comfortable runway (half the steady-state target, ~31 ms).
    // At or below that the loop is not keeping up and the synthetic present is
    // skipped for that frame. Nothing in this path ever sleeps or busy-loops.
    constexpr uint32_t kInterpolationAudioFloorFrames = kAudioQueueFrames / 2;
    int interpolation_min_refresh_hz = kInterpolationMinRefreshHz;
    if (const uint64_t forced_min_refresh =
            environment_u64("NDS_FRAME_INTERPOLATION_MIN_REFRESH")) {
        interpolation_min_refresh_hz =
            static_cast<int>(std::min<uint64_t>(forced_min_refresh, 1000));
        std::fprintf(stderr,
            "[sdl] frame interpolation: diagnostic min-refresh override "
            "%d Hz\n", interpolation_min_refresh_hz);
    }
    const bool interpolation_requested =
        options.frame_interpolation == NdsFrameInterpolation::Blend;
    bool interpolation_active = false;
    int interpolation_refresh_hz = 0;
    if (interpolation_requested) {
        if (presentation.gl_top) {
            std::fprintf(stderr,
                "[sdl] frame interpolation (experimental) is disabled: the "
                "direct OpenGL top-screen presenter owns its own swap and "
                "needs an offscreen output texture before a blended frame "
                "can be inserted\n");
        } else {
            interpolation_refresh_hz =
                window_refresh_hz(presentation.windows[0]);
            if (interpolation_refresh_hz <= 0) {
                interpolation_refresh_hz = 0;
                std::fprintf(stderr,
                    "[sdl] frame interpolation: display refresh unavailable "
                    "(%s)\n", SDL_GetError());
            }
            interpolation_active =
                interpolation_refresh_hz >= interpolation_min_refresh_hz;
            std::fprintf(stderr,
                "[sdl] frame interpolation (experimental): mode=blend "
                "active=%s refresh=%dHz min_refresh=%dHz\n",
                interpolation_active ? "yes" : "no",
                interpolation_refresh_hz, interpolation_min_refresh_hz);
        }
    }

    const bool latency_trace = nds_frontend_latency::begin();
    AudioQueue audio_queue{};
    if (const char* mute = std::getenv("NDS_FRONTEND_AUDIO_MUTE"))
        audio_queue.output_muted = std::strcmp(mute, "1") == 0;
    SDL_AudioSpec want{};
    // The mixer runs once per 1024 DS system cycles. Request its integer host
    // rate directly; the sub-sample remainder is absorbed by the bounded queue
    // instead of producing a roughly once-per-second underrun at 32768 Hz.
    want.freq = kAudioFrequency;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
#if !defined(NDS_HAVE_SDL3)
    want.samples = 1024;
    want.callback = audio_callback;
    want.userdata = &audio_queue;
#endif
    NdsAudioDevice audio = open_audio_device(audio_queue, want);
    if (!audio)
        std::fprintf(stderr, "[sdl] audio unavailable: %s\n", SDL_GetError());
    else
        std::fprintf(stderr, "[sdl] audio driver: %s, output muted: %s\n",
            SDL_GetCurrentAudioDriver(), audio_queue.output_muted ? "yes" : "no");
    apply_audio_output_level(audio, audio_queue, options.audio_volume,
                             options.audio_muted);

    std::fprintf(stderr,
        "[sdl] controls: gamepad=Player 1 | bottom mouse=touch | "
        "Esc=settings | hold %s or RT=fast-forward\n",
        SDL_GetScancodeName(static_cast<SDL_Scancode>(options.fast_forward_key)));
    std::fputs("[sdl] keyboard:", stderr);
    for (size_t row = 0; row < options.keyboard_bindings.size(); ++row)
        std::fprintf(stderr, " %s=%s", kNdsButtonNames[row],
            options.keyboard_bindings[row] ? SDL_GetScancodeName(
                static_cast<SDL_Scancode>(options.keyboard_bindings[row])) : "None");
    std::fputc('\n', stderr);
    if (options.relative_mouse_touch) {
        std::fprintf(stderr,
            "[sdl] relative mouse: click game screen to capture; "
            "Esc or focus loss releases; sensitivity=%u%% invert-y=%s "
            "aim=%s\n",
            static_cast<unsigned>(options.relative_mouse_sensitivity),
            options.relative_mouse_invert_y ? "on" : "off",
            options.relative_mouse_direct_aim ? "direct-unbounded"
                                              : "virtual-touch");
    }
    const bool mph_prime_controls_available =
        options.mph_prime_controls && options.relative_mouse_direct_aim;
    const bool mph_prime_unified_window_focus =
        mph_prime_controls_available &&
        options.mph_prime_unified_window_focus;
    const bool virtual_stylus_available =
        options.virtual_stylus.enabled && !mph_prime_controls_available;
    MphPrimeBindingSet mph_prime_bindings{};
    MphPadBindingSet mph_pad_bindings{};
    if (mph_prime_controls_available) {
        mph_prime_bindings = make_mph_prime_bindings(options.mph_bindings);
        mph_pad_bindings = make_mph_pad_bindings(options.mph_pad_bindings);
        if (!mph_prime_bindings.valid || !mph_pad_bindings.valid) {
            destroy_presentation(presentation);
            SDL_Quit();
            return 1;
        }
        std::fprintf(stderr,
            "[sdl] MPH Prime Controls: melonPrimeDS bindings enabled; "
            "virtual stylus sensitivity=%u%%\n",
            static_cast<unsigned>(
                options.mph_virtual_stylus_sensitivity));
    }
    MphPrimeBinding virtual_stylus_binding =
        parse_mph_prime_binding(options.virtual_stylus.binding);
    const MphPrimeBinding screen_toggle_binding =
        parse_mph_prime_binding(options.screen_toggle_binding);
    if (presentation.single &&
        screen_toggle_binding.kind != MphPrimeInputKind::Key &&
        binding_name_lower(options.screen_toggle_binding) != "none") {
        std::fprintf(stderr,
                     "[display] screen toggle binding \"%s\" is not a key; "
                     "toggle disabled\n",
                     options.screen_toggle_binding.c_str());
    }
    // Single-screen layout state: the debounced main LCD and the toggle.
    NdsMainScreenDebounce main_screen{};
    bool screen_toggled = false;
    MphPrimeBinding virtual_stylus_tap_binding =
        parse_mph_prime_binding(options.virtual_stylus.tap_binding);
    bool virtual_stylus_hold_recognized = true;
    bool virtual_stylus_tap_recognized = true;
    MphPadBinding virtual_stylus_pad_hold =
        parse_mph_pad_binding(options.virtual_stylus.pad_hold_binding,
                              &virtual_stylus_hold_recognized);
    MphPadBinding virtual_stylus_pad_tap =
        parse_mph_pad_binding(options.virtual_stylus.pad_tap_binding,
                              &virtual_stylus_tap_recognized);
    if (virtual_stylus_available &&
        ((virtual_stylus_binding.kind == MphPrimeInputKind::None &&
          binding_name_lower(options.virtual_stylus.binding) != "none" &&
          binding_name_lower(options.virtual_stylus.binding) != "unbound") ||
         (virtual_stylus_tap_binding.kind == MphPrimeInputKind::None &&
          binding_name_lower(options.virtual_stylus.tap_binding) != "none" &&
          binding_name_lower(options.virtual_stylus.tap_binding) != "unbound") ||
         !virtual_stylus_hold_recognized ||
         !virtual_stylus_tap_recognized)) {
        std::fprintf(stderr,
            "[sdl] invalid Virtual Stylus binding "
            "(key=%s tap=%s pad_hold=%s pad_tap=%s)\n",
            options.virtual_stylus.binding.c_str(),
            options.virtual_stylus.tap_binding.c_str(),
            options.virtual_stylus.pad_hold_binding.c_str(),
            options.virtual_stylus.pad_tap_binding.c_str());
        destroy_presentation(presentation);
        SDL_Quit();
        return 1;
    }
    const bool virtual_stylus_uses_rt = virtual_stylus_available &&
        (virtual_stylus_pad_hold.kind == MphPadInputKind::TriggerRight ||
         virtual_stylus_pad_tap.kind == MphPadInputKind::TriggerRight);
    if (virtual_stylus_available) {
        std::fprintf(stderr,
            "[sdl] Virtual Stylus: hold %s or %s; tap %s/%s or mouse left; "
            "sensitivity=%u%% pad=%u%%\n",
            options.virtual_stylus.binding.c_str(),
            options.virtual_stylus.pad_hold_binding.c_str(),
            options.virtual_stylus.tap_binding.c_str(),
            options.virtual_stylus.pad_tap_binding.c_str(),
            static_cast<unsigned>(options.virtual_stylus.sensitivity),
            static_cast<unsigned>(options.virtual_stylus.pad_sensitivity));
    }

    SDL_GameController* controller = open_first_controller();
    SDL_JoystickID controller_id = controller
        ? sdl_controller_id(controller)
        : -1;
    uint16_t keyboard_pressed = 0;
    uint16_t controller_pressed = 0;
    uint16_t mouse_pressed = 0;
    uint16_t mph_prime_pressed = 0;
    // Left analog stick mapped to the D-pad (movement in MPH, menus
    // everywhere), kept separate from button-event state so a wobbling
    // stick never fights explicit D-pad presses.
    uint16_t stick_pressed = 0;
    // The keys the right stick holds to turn a title's camera
    // (nds_title_camera_stick).
    uint16_t camera_stick_pressed = 0;
    int zoom_stick_frames = 0;
    float zoom_stick_rem = 0.0f;
    bool zoom_save_pending = false;
    // The right mouse button as the title sees it (title_settings.h) is held
    // by the mouse or by two fingers on a touchscreen.
    bool right_mouse_button_held = false;
    bool touch_right_held = false;
    // A two-finger tap stays held this long, so the title's per-frame hooks
    // see it even when both fingers lift within one frame.
    constexpr uint64_t kTouchRightMinHoldMs = 80;
    uint64_t touch_right_since = 0;
    bool touch_right_release_pending = false;
    auto publish_right_mouse = [&]() {
        nds_title_set_right_mouse_held(right_mouse_button_held ||
                                       touch_right_held);
    };
#if defined(NDS_HAVE_SDL3)
    // Fingers down on the touchscreen (window pixels), for the two-finger
    // pinch (the title's zoom, like the mouse wheel) and two-finger tap (the
    // right mouse button). Only the first two fingers count.
    struct TouchFinger {
        SDL_TouchID touch = 0;
        SDL_FingerID id = 0;
        float x = 0.0f;
        float y = 0.0f;
    };
    std::vector<TouchFinger> touch_fingers;
    float pinch_start_spread = 0.0f;
    int pinch_start_zoom = -1;
    bool pinch_changed_zoom = false;
#endif
    // The netplay chat's input line (chat_overlay.h). While it is open the
    // keyboard types into it and no host control reaches the guest.
    NdsChatOverlayInput chat_input;
    // The on-screen button being pressed (touch_buttons.h), -1 for none,
    // and the DS keys it holds.
    int touch_button_held = -1;
    uint16_t touch_button_pressed = 0;
    // Whether the press is a mouse right click (NdsTouchButtonSpec::right_keys).
    bool touch_button_right = false;
    // A sprite button (nds_touch_button_set_sprite) acts when let go, unless
    // the pointer left it meanwhile, which drags it from then on: whether it
    // does, where the pointer is (the canvas's DS pixels), when it last moved,
    // and whether a place is yet to be saved.
    bool touch_button_dragging = false;
    float touch_button_drag_x = 0.0f, touch_button_drag_y = 0.0f;
    uint64_t touch_button_drag_at = 0;
    bool touch_button_place_unsaved = false;
    // A latch button's (NdsTouchButtonSpec::latch) keys, held from its tap
    // until the next touchscreen press ends, -1 / 0 for none; the frames
    // left before they go, once that press has ended (the guest sees the
    // release with the keys still down), -1 while it has not.
    int touch_button_latched = -1;
    uint16_t touch_button_latched_pressed = 0;
    int touch_button_latch_frames = -1;
    // A second finger on another button while one is held (both turn
    // buttons at once, say, as L+R on a pad): its button, -1 for none, the
    // finger, and the DS keys it adds.
    int touch_button_second = -1;
    uint64_t touch_button_second_touch = 0;
    uint64_t touch_button_second_finger = 0;
    uint16_t touch_button_second_pressed = 0;
    auto guest_key_mask = [&]() {
        if (chat_input.open) return static_cast<uint16_t>(0x0FFFu);
        return static_cast<uint16_t>(
            0x0FFFu &
            ~(keyboard_pressed |
              controller_pressed | mouse_pressed |
              mph_prime_pressed | stick_pressed | camera_stick_pressed |
              touch_button_pressed |
              touch_button_latched_pressed | touch_button_second_pressed));
    };
    auto publish_keys = [&]() { nds_set_key_mask(guest_key_mask()); };
    auto release_touch_second = [&]() {
        if (touch_button_second < 0) return;
        touch_button_second = -1;
        touch_button_second_pressed = 0;
        publish_keys();
    };
    auto release_touch_latch = [&]() {
        if (touch_button_latched < 0) return;
        nds_touch_button_set_active(touch_button_latched, false);
        touch_button_latched = -1;
        touch_button_latched_pressed = 0;
        touch_button_latch_frames = -1;
        publish_keys();
    };
    // Keeps where a dragged button was let go.
    auto end_touch_button_drag = [&]() {
        if (!touch_button_dragging) return;
        touch_button_dragging = false;
        if (nds_title_setting_set(
                nds_touch_button_place_setting(touch_button_held),
                nds_touch_button_place(touch_button_held)))
            touch_button_place_unsaved = true;
    };
    auto release_touch_button = [&]() {
        end_touch_button_drag();
        touch_button_held = -1;
        touch_button_pressed = 0;
        touch_button_right = false;
        publish_keys();
    };
    publish_keys();
    nds_set_touch(0, 0, false);
    bool running = true;
    RuntimeMenuState runtime_menu_state{&options};
    runtime_menu_state.audio = &audio;
    runtime_menu_state.audio_queue = &audio_queue;
    if (options.fullscreen != NdsFullscreenMode::Off)
        runtime_menu_state.fullscreen_on_mode = options.fullscreen;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    runtime_menu_state.resolution_scale_available =
        presentation.gl_top && nds_compute_host_active();
#endif
    static const char* const scaling_choices[] = {
        "Integer (pixel-perfect)", "Bilinear", "Nearest neighbor"};
    static const char* const resolution_scale_choices[] = {
        "Original", "25%", "50%", "75%", "100%", "150%", "200%"};
    static const NdsMenuItem runtime_menu_items[] = {
        {kRuntimeFullscreenKey, "Display", "Fullscreen",
         "Fill the whole screen. Alt+Enter also toggles it.",
         NdsMenuItemType::Bool, 0, 1, 1, nullptr, 0, nullptr},
        {kRuntimeScalingKey, "Display", "Scaling",
         "Integer keeps whole-pixel multiples; bilinear smooths to any size; "
         "nearest stays pixelated at any size.",
         NdsMenuItemType::Choice, 0, 2, 1, scaling_choices, 3, nullptr},
        {kRuntimeResolutionScaleKey, "Display", "Resolution scale",
         "3D detail relative to the window: 100% matches the screen, "
         "less is coarser, more supersamples.",
         NdsMenuItemType::Choice, 0, 200, 1, resolution_scale_choices, 7,
         kResolutionScaleChoiceValues},
        {kRuntimeSecondScreenKey, "Display", "Second screen size",
         "The other screen beside the main one, as a percent of its size.",
         NdsMenuItemType::Int, kNdsMinSecondScreenSize,
         kNdsMaxSecondScreenSize, 10, nullptr, 0, nullptr},
        {kRuntimeSecondDisplayKey, "Display", "Second display",
         "The touchscreen on the device's second display. Off keeps the "
         "game on this one.",
         NdsMenuItemType::Bool, 0, 1, 1, nullptr, 0, nullptr},
        {kRuntimeShowFpsKey, "Display", "Show FPS",
         "New 3D images per second in the corner of the screen, updated "
         "once a second. Reads 0 when nothing 3D is moving.",
         NdsMenuItemType::Bool, 0, 1, 1, nullptr, 0, nullptr},
        {kRuntimeSmooth3dKey, "Display", "Smooth 3D",
         "Blends in-between 3D images for games that draw below 60. Shows 3D "
         "one frame later; may glitch.",
         NdsMenuItemType::Bool, 0, 1, 1, nullptr, 0, nullptr},
        {kRuntimeVolumeKey, "Audio", "Volume",
         "Host output level in percent; the game keeps running at full mix.",
         NdsMenuItemType::Int, 0, 100, 5, nullptr, 0, nullptr},
        {kRuntimeMuteKey, "Audio", "Mute",
         "Silence all audio output.",
         NdsMenuItemType::Bool, 0, 1, 1, nullptr, 0, nullptr},
        {kRuntimeSwapABKey, "Input", "Swap A and B",
         "Off, the pad's right button is A and the bottom one is B. On, the "
         "other way round.",
         NdsMenuItemType::Bool, 0, 1, 1, nullptr, 0, nullptr},
    };
    // The keyboard's DS buttons and fast-forward (kRuntimeKeyPrefix).
    static const char* const key_description =
        "Choose, then press the key for this button (Esc cancels). A key "
        "another button had swaps with it.";
    static const struct {
        const char* key;
        const char* label;
    } keyboard_rows[] = {
        {"input.key_a", "A"},         {"input.key_b", "B"},
        {"input.key_x", "X"},         {"input.key_y", "Y"},
        {"input.key_l", "L"},         {"input.key_r", "R"},
        {"input.key_up", "Up"},       {"input.key_down", "Down"},
        {"input.key_left", "Left"},   {"input.key_right", "Right"},
        {"input.key_start", "Start"}, {"input.key_select", "Select"},
        {"input.key_fast_forward", "Fast-forward"},
    };
    std::vector<NdsMenuItem> keyboard_items;
    for (const auto& row : keyboard_rows)
        keyboard_items.push_back({row.key, "Input", row.label, key_description,
                                  NdsMenuItemType::Key, 0, 511, 1, nullptr, 0,
                                  nullptr});
    // Then the title's own settings, then Netplay when the lobby thread runs.
    std::vector<NdsMenuItem> runtime_menu_list(
        std::begin(runtime_menu_items), std::end(runtime_menu_items));
    runtime_menu_list.insert(runtime_menu_list.end(), std::begin(keyboard_items),
                             std::end(keyboard_items));
    // Discord Rich Presence, where the build talks to Discord and the game
    // names a Discord application.
    if (kNdsDiscordRpcSupported && !options.discord_application_id.empty())
        runtime_menu_list.push_back(
            {kRuntimeDiscordKey, "Discord", "Discord activity",
             "Shows what you are doing in the game on your Discord profile.",
             NdsMenuItemType::Bool, 0, 1, 1, nullptr, 0, nullptr});
    // A title that decides smoothing itself (title_settings.h) shows its own
    // setting for it instead.
    if (nds_title_smooth_3d_owned())
        runtime_menu_list.erase(
            std::remove_if(runtime_menu_list.begin(), runtime_menu_list.end(),
                           [](const NdsMenuItem& item) {
                               return std::strcmp(item.key,
                                                  kRuntimeSmooth3dKey) == 0;
                           }),
            runtime_menu_list.end());
    for (const auto& [key, value] : options.title_settings) {
        const int id = nds_title_setting_find(key.c_str());
        if (id < 0)
            std::fprintf(stderr, "[title] ignoring unknown setting %s\n",
                         key.c_str());
        else if (!nds_title_setting_set(id, value))
            std::fprintf(stderr, "[title] ignoring %s = %d (out of range)\n",
                         key.c_str(), value);
    }
    for (int id = 0; id < kNdsTouchButtonMax; ++id)
        if (const int place = nds_touch_button_place_setting(id); place >= 0)
            nds_touch_button_set_place(id, nds_title_setting_value(place));
    static std::vector<std::string> title_menu_keys;
    title_menu_keys.clear();
    for (size_t i = 0; i < nds_title_setting_count(); ++i)
        title_menu_keys.push_back(
            std::string(kRuntimeTitlePrefix) +
            nds_title_setting_at(static_cast<int>(i))->key);
    for (size_t i = 0; i < nds_title_setting_count(); ++i) {
        const NdsTitleSetting& setting =
            *nds_title_setting_at(static_cast<int>(i));
        if (setting.hidden) continue;
        const bool choice = setting.choices && setting.choice_count;
        runtime_menu_list.push_back(
            {title_menu_keys[i].c_str(), "Game", setting.label,
             setting.description,
             choice ? NdsMenuItemType::Choice : NdsMenuItemType::Int,
             setting.minimum, setting.maximum, setting.step, setting.choices,
             setting.choice_count, setting.choice_values});
    }
#if NDS_ONLINE
    if (nds_netplay_menu_available())
        nds_netplay_menu_append_items(&runtime_menu_list);
#endif
#if NDS_COMPANION
    nds_companion_menu_append_items(&runtime_menu_list);
#endif
    bool compute_failed = false;
    bool mouse_down = false;
    // The held touch is a title's stick on a widened touchscreen
    // (nds_title_touch_stick), in native DS pixels: where the pointer was
    // pressed, where the guest's press is (carried inside the screen), and
    // the guest's pen, kept while the pointer is off the view.
    bool touch_stick = false;
    // Or a press outside the title's UI (nds_title_touch_outside), held at
    // kTouchOutsideX/Y.
    bool touch_outside = false;
    float touch_stick_press_x = 0.0f, touch_stick_press_y = 0.0f;
    float touch_stick_guest_x = 0.0f, touch_stick_guest_y = 0.0f;
    float touch_stick_x = 0.0f, touch_stick_y = 0.0f;
    bool touch_release_pending = false;
    uint32_t touch_frames_held = 0;
    int64_t relative_delta_x = 0;
    int64_t relative_delta_y = 0;
    uint64_t relative_direct_writes = 0;
    uint64_t mph_prime_key_downs = 0;
    uint64_t mph_prime_mouse_downs = 0;
    NdsRelativeMouseTouch relative_mouse;
    std::array<bool, static_cast<size_t>(MphPrimeAction::Count)>
        mph_prime_held{};
    MphTouchSequence mph_touch_sequence{};
    float mph_virtual_x = 128.0f;
    float mph_virtual_y = 96.0f;
    // ── Gamepad dual-stick state ──────────────────────────────────────────
    // Right stick + triggers drive Prime Controls camera aim and fire,
    // engaging while used and idling back out so the touchscreen and menus
    // keep working when the sticks rest.
    bool mph_prime_pad_engaged = false;
    bool virtual_stylus_pointer_held = false;
    bool virtual_stylus_pad_held = false;
    bool virtual_stylus_tap_held = false;
    // RT while the stylus is held: a second tap button, free of the right
    // stick's thumb so a drag can steer (RT fast-forwards otherwise).
    bool virtual_stylus_rt_tap = false;
    bool virtual_stylus_capture_owned = false;
    // The generic virtual stylus moves on virtual_stylus_space's plane: the
    // point there, the LCD and DS pixels under it (where the cursor is
    // drawn), the LCD a tap started on (-1: none; a tap stays on it, as a
    // mouse press does) and the motion still to apply, in DS pixels of the
    // main LCD.
    VirtualStylusSpace virtual_stylus_plane{};
    bool virtual_stylus_placed = false;
    float virtual_stylus_px = 0.0f, virtual_stylus_py = 0.0f;
    int virtual_stylus_screen = 1;
    float virtual_stylus_ds_x = 128.0f, virtual_stylus_ds_y = 96.0f;
    int virtual_stylus_press_screen = -1;
    bool virtual_stylus_touching = false;
    // The tap held started outside the title's UI (touch_outside_ui).
    bool virtual_stylus_outside = false;
    bool virtual_stylus_was_active = false;
    float virtual_stylus_move_x = 0.0f, virtual_stylus_move_y = 0.0f;
    bool virtual_stylus_pad_trigger_left_held = false;
    bool virtual_stylus_pad_trigger_right_held = false;
    int mph_pad_idle_frames = 0;
    float mph_pad_aim_rem_x = 0.0f;
    float mph_pad_aim_rem_y = 0.0f;
    int32_t mph_pad_frame_x = 0;
    int32_t mph_pad_frame_y = 0;
    bool mph_pad_trigger_left_held = false;
    bool mph_pad_trigger_right_held = false;
    uint64_t mph_pad_aim_writes = 0;
    auto mph_prime_active = [&]() {
        return mph_prime_controls_available &&
               (relative_mouse.captured() || mph_prime_pad_engaged);
    };
    auto virtual_stylus_active = [&]() {
        return virtual_stylus_available &&
               (virtual_stylus_pointer_held || virtual_stylus_pad_held);
    };
    auto update_mph_prime_pressed = [&]() {
        uint16_t mask = 0;
        const bool virtual_stylus =
            mph_prime_held[static_cast<size_t>(
                MphPrimeAction::VirtualStylus)];
        for (size_t i = 0; i < mph_prime_held.size(); ++i) {
            if (!mph_prime_held[i]) continue;
            const auto action = static_cast<MphPrimeAction>(i);
            if (virtual_stylus &&
                (action == MphPrimeAction::Shoot ||
                 action == MphPrimeAction::ScanShoot)) {
                continue;
            }
            mask |= mph_prime_hold_mask(action);
        }
        mph_prime_pressed = mask;
        publish_keys();
    };
    auto clear_mph_prime_controls = [&]() {
        mph_prime_held.fill(false);
        mph_prime_pressed = 0;
        mph_touch_sequence = {};
    };
    auto is_presentation_window = [&](uint32_t window_id) {
        return window_id == presentation.window_ids[0] ||
               window_id == presentation.window_ids[1];
    };
    auto presentation_window_focus_index = [&](uint32_t window_id) {
        if (window_id == presentation.window_ids[0]) return 0;
        if (presentation.separate &&
            window_id == presentation.window_ids[1]) {
            return 1;
        }
        return -1;
    };
    auto set_mph_prime_action = [&](MphPrimeAction action, bool down,
                                    bool repeat) {
        const size_t index = static_cast<size_t>(action);
        const uint16_t mask = mph_prime_hold_mask(action);
        if (mask != 0 ||
            action == MphPrimeAction::VirtualStylus) {
            mph_prime_held[index] = down;
            update_mph_prime_pressed();
            return true;
        }
        if (down && !repeat)
            start_mph_touch_action(action, mph_touch_sequence);
        return true;
    };
    auto process_mph_prime_key = [&](SDL_Scancode key, bool down,
                                     bool repeat) {
        if (!mph_prime_controls_available) return false;
        bool consumed = false;
        for (size_t i = 0; i < mph_prime_bindings.bindings.size(); ++i) {
            if (!binding_matches_key(mph_prime_bindings.bindings[i], key))
                continue;
            consumed = true;
            set_mph_prime_action(static_cast<MphPrimeAction>(i), down,
                                 repeat);
        }
        if (consumed && down && !repeat)
            ++mph_prime_key_downs;
        return consumed;
    };
    // Pad buttons bound to Prime actions are consumed here (never also sent
    // as raw DS buttons). Unlike the keyboard path this gates on
    // availability, not on active capture: pressing a bound button is
    // itself the pad's engage gesture.
    auto process_mph_prime_pad = [&](MphPadInputKind kind,
                                     SDL_GameControllerButton button,
                                     bool down) {
        if (!mph_prime_controls_available) return false;
        bool consumed = false;
        for (size_t i = 0; i < mph_pad_bindings.bindings.size(); ++i) {
            const MphPadBinding& binding = mph_pad_bindings.bindings[i];
            if (binding.kind != kind) continue;
            if (kind == MphPadInputKind::Button &&
                binding.button != button) {
                continue;
            }
            consumed = true;
            if (down) {
                mph_prime_pad_engaged = true;
                mph_pad_idle_frames = 0;
            }
            set_mph_prime_action(static_cast<MphPrimeAction>(i), down,
                                 false);
        }
        return consumed;
    };
    auto process_mph_prime_mouse = [&](uint8_t button, bool down,
                                       bool repeat) {
        if (!mph_prime_active()) return false;
        bool consumed = false;
        for (size_t i = 0; i < mph_prime_bindings.bindings.size(); ++i) {
            if (!binding_matches_mouse(mph_prime_bindings.bindings[i],
                                       button)) {
                continue;
            }
            consumed = true;
            set_mph_prime_action(static_cast<MphPrimeAction>(i), down,
                                 repeat);
        }
        if (consumed && down && !repeat)
            ++mph_prime_mouse_downs;
        return consumed;
    };
    auto release_virtual_stylus_capture = [&]() {
        if (!virtual_stylus_capture_owned) return;
        if (!relative_mouse.captured()) {
            sdl_set_relative_mouse_mode(presentation.windows[0], false);
            SDL_CaptureMouse(SDL_FALSE);
        }
        virtual_stylus_capture_owned = false;
    };
    auto clear_virtual_stylus = [&]() {
        virtual_stylus_pointer_held = false;
        virtual_stylus_pad_held = false;
        virtual_stylus_tap_held = false;
        virtual_stylus_rt_tap = false;
        virtual_stylus_move_x = virtual_stylus_move_y = 0.0f;
        nds_set_touch(0, 0, false);
        release_virtual_stylus_capture();
    };
    // The generic virtual stylus as a mouse: over the touchscreen it hovers
    // and A touches; over the top screen it is the top-screen pointer and A
    // clicks and drags there (title_settings.h).
    auto release_virtual_stylus_pointer = [&]() {
        if (virtual_stylus_touching) nds_set_touch(0, 0, false);
        if (virtual_stylus_press_screen == 0)
            nds_title_set_top_drag(0, 0, false);
        nds_title_set_pointer_hover(0, 0, false);
        nds_title_set_top_pointer(0, 0, false);
        virtual_stylus_touching = false;
        virtual_stylus_press_screen = -1;
    };
    auto update_virtual_stylus = [&](const FrontendPresentation& shown) {
        const VirtualStylusSpace space = virtual_stylus_space(shown);
        auto same_rect = [](const NdsPresentRect& a, const NdsPresentRect& b) {
            return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
        };
        // A new layout (a resize, the main LCD moving) keeps the cursor on
        // the same DS pixel.
        if (!virtual_stylus_placed ||
            !same_rect(space.rects[0], virtual_stylus_plane.rects[0]) ||
            !same_rect(space.rects[1], virtual_stylus_plane.rects[1]) ||
            space.cut != virtual_stylus_plane.cut) {
            int screen = virtual_stylus_screen;
            if (space.rects[screen].w <= 0 && screen != space.cut) {
                screen ^= 1;
                virtual_stylus_ds_x = kScreenWidth / 2.0f;
                virtual_stylus_ds_y = kScreenHeight / 2.0f;
            }
            // A point of a cut LCD no piece shows: the main one's centre.
            if (!virtual_stylus_from_ds(space, screen, virtual_stylus_ds_x,
                                        virtual_stylus_ds_y,
                                        &virtual_stylus_px,
                                        &virtual_stylus_py)) {
                screen = space.main;
                virtual_stylus_ds_x = kScreenWidth / 2.0f;
                virtual_stylus_ds_y = kScreenHeight / 2.0f;
                virtual_stylus_from_ds(space, screen, virtual_stylus_ds_x,
                                       virtual_stylus_ds_y,
                                       &virtual_stylus_px,
                                       &virtual_stylus_py);
            }
            virtual_stylus_placed = true;
        }
        virtual_stylus_plane = space;
        virtual_stylus_px += virtual_stylus_move_x * space.scale;
        virtual_stylus_py += virtual_stylus_move_y * space.scale;
        virtual_stylus_move_x = virtual_stylus_move_y = 0.0f;
        // Within the box around the shown LCDs, so a gap between them can
        // be crossed but the bars around them hold nothing to come back from.
        float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
        bool any = false;
        for (const NdsPresentRect& r : space.rects) {
            if (r.w <= 0) continue;
            if (!any) {
                x0 = r.x; y0 = r.y; x1 = r.x + r.w; y1 = r.y + r.h;
                any = true;
            } else {
                x0 = std::min(x0, float(r.x));
                y0 = std::min(y0, float(r.y));
                x1 = std::max(x1, float(r.x + r.w));
                y1 = std::max(y1, float(r.y + r.h));
            }
        }
        virtual_stylus_px = std::clamp(virtual_stylus_px, x0, x1 - 1.0f);
        virtual_stylus_py = std::clamp(virtual_stylus_py, y0, y1 - 1.0f);
        virtual_stylus_screen = virtual_stylus_screen_at(
            space, virtual_stylus_px, virtual_stylus_py);
        float ds_x = 0.0f, ds_y = 0.0f;
        virtual_stylus_to_ds(space, virtual_stylus_screen, virtual_stylus_px,
                             virtual_stylus_py, &ds_x, &ds_y);
        virtual_stylus_ds_x = std::clamp(ds_x, 0.0f, kScreenWidth - 1.0f);
        virtual_stylus_ds_y = std::clamp(ds_y, 0.0f, kScreenHeight - 1.0f);

        const bool tap_held = virtual_stylus_tap_held || virtual_stylus_rt_tap;
        if (!tap_held && virtual_stylus_press_screen >= 0) {
            if (virtual_stylus_press_screen == 0)
                nds_title_set_top_drag(0, 0, false);
            virtual_stylus_press_screen = -1;
        }
        const bool press = tap_held && virtual_stylus_press_screen < 0;
        if (press) virtual_stylus_press_screen = virtual_stylus_screen;
        const int screen = virtual_stylus_press_screen >= 0
            ? virtual_stylus_press_screen : virtual_stylus_screen;
        // Off the LCD a tap started on, the pointer still counts there.
        float ex = virtual_stylus_ds_x, ey = virtual_stylus_ds_y;
        if (screen != virtual_stylus_screen)
            virtual_stylus_to_ds(space, screen, virtual_stylus_px,
                                 virtual_stylus_py, &ex, &ey);
        const int cx = static_cast<int>(
            std::clamp(ex, 0.0f, kScreenWidth - 1.0f));
        const int cy = static_cast<int>(
            std::clamp(ey, 0.0f, kScreenHeight - 1.0f));
        if (screen == 0) {
            if (virtual_stylus_touching) {
                nds_set_touch(0, 0, false);
                virtual_stylus_touching = false;
            }
            nds_title_set_pointer_hover(0, 0, false);
            nds_title_set_top_pointer(cx, cy,
                                      screen == virtual_stylus_screen);
            if (press) nds_title_note_top_click(cx, cy);
            if (virtual_stylus_press_screen == 0)
                nds_title_set_top_drag(static_cast<int>(std::floor(ex)),
                                       static_cast<int>(std::floor(ey)),
                                       true);
            return;
        }
        nds_title_set_top_pointer(0, 0, false);
        float ux = static_cast<float>(cx), uy = static_cast<float>(cy);
        if (press) virtual_stylus_outside = touch_outside_ui(ux, uy);
        const bool mapped = touch_ui_unscale(&ux, &uy);
        const uint16_t tx = static_cast<uint16_t>(
            std::clamp<int>(static_cast<int>(ux), 0, kScreenWidth - 1));
        const uint16_t ty = static_cast<uint16_t>(
            std::clamp<int>(static_cast<int>(uy), 0, kScreenHeight - 1));
        const bool touching = virtual_stylus_press_screen == 1 &&
                              (mapped || virtual_stylus_outside);
        if (touching && !mapped)
            nds_set_touch(kTouchOutsideX, kTouchOutsideY, true);
        else if (touching)
            nds_set_touch(tx, ty, true);
        else if (virtual_stylus_touching)
            nds_set_touch(0, 0, false);
        virtual_stylus_touching = touching;
        nds_title_set_pointer_hover(tx, ty,
                                    virtual_stylus_press_screen < 0 && mapped);
    };
    auto capture_virtual_stylus_mouse = [&]() {
        if (!virtual_stylus_available || virtual_stylus_capture_owned ||
            relative_mouse.captured()) {
            return;
        }
        if (!sdl_set_relative_mouse_mode(presentation.windows[0], true)) {
            std::fprintf(stderr,
                         "[sdl] Virtual Stylus capture failed: %s\n",
                         SDL_GetError());
            return;
        }
        SDL_CaptureMouse(SDL_TRUE);
        SDL_GetRelativeMouseState(nullptr, nullptr);
        virtual_stylus_capture_owned = true;
    };
    auto set_virtual_stylus_pointer_hold = [&](bool down) {
        if (!virtual_stylus_available) return false;
        virtual_stylus_pointer_held = down;
        if (down)
            capture_virtual_stylus_mouse();
        else if (!virtual_stylus_pad_held) {
            virtual_stylus_tap_held = false;
            release_virtual_stylus_capture();
            nds_set_touch(0, 0, false);
        }
        return true;
    };
    auto set_virtual_stylus_pad_hold = [&](bool down) {
        if (!virtual_stylus_available) return false;
        virtual_stylus_pad_held = down;
        if (!down && !virtual_stylus_pointer_held) {
            virtual_stylus_tap_held = false;
            virtual_stylus_rt_tap = false;
            nds_set_touch(0, 0, false);
        }
        return true;
    };
    auto process_virtual_stylus_key = [&](SDL_Scancode key, bool down) {
        if (binding_matches_key(virtual_stylus_binding, key))
            return set_virtual_stylus_pointer_hold(down);
        if (binding_matches_key(virtual_stylus_tap_binding, key)) {
            if (down) {
                if (!virtual_stylus_active()) return true;
                virtual_stylus_tap_held = true;
            } else {
                virtual_stylus_tap_held = false;
            }
            return true;
        }
        return false;
    };
    auto process_virtual_stylus_mouse_hold = [&](uint8_t button, bool down) {
        return binding_matches_mouse(virtual_stylus_binding, button) &&
               set_virtual_stylus_pointer_hold(down);
    };
    auto process_virtual_stylus_mouse_tap = [&](uint8_t button, bool down) {
        if (!binding_matches_mouse(virtual_stylus_tap_binding, button))
            return false;
        if (down) {
            if (!virtual_stylus_active()) return true;
            virtual_stylus_tap_held = true;
        } else {
            virtual_stylus_tap_held = false;
        }
        return true;
    };
    auto process_virtual_stylus_pad = [&](MphPadInputKind kind,
                                          SDL_GameControllerButton button,
                                          bool down) {
        if (pad_binding_matches(virtual_stylus_pad_hold, kind, button))
            return set_virtual_stylus_pad_hold(down);
        if (virtual_stylus_active() &&
            pad_binding_matches(virtual_stylus_pad_tap, kind, button)) {
            virtual_stylus_tap_held = down;
            return true;
        }
        if (kind == MphPadInputKind::TriggerRight && !virtual_stylus_uses_rt) {
            virtual_stylus_rt_tap = down && virtual_stylus_active();
            return true;
        }
        return false;
    };
    auto release_relative_mouse = [&]() {
        if (relative_mouse.captured()) {
            sdl_set_relative_mouse_mode(presentation.windows[0], false);
            SDL_CaptureMouse(SDL_FALSE);
            relative_mouse.release();
            nds_set_touch(0, 0, false);
            std::fprintf(stderr, "[sdl] relative mouse released\n");
        }
        if (mouse_pressed != 0) {
            mouse_pressed = 0;
            publish_keys();
        }
        clear_mph_prime_controls();
        clear_virtual_stylus();
        publish_keys();
        relative_delta_x = 0;
        relative_delta_y = 0;
    };
    auto capture_relative_mouse = [&]() {
        if (!options.relative_mouse_touch || relative_mouse.captured())
            return;
        if (!sdl_set_relative_mouse_mode(presentation.windows[0], true)) {
            std::fprintf(stderr,
                         "[sdl] relative mouse capture failed: %s\n",
                         SDL_GetError());
            return;
        }
        SDL_CaptureMouse(SDL_TRUE);
        SDL_GetRelativeMouseState(nullptr, nullptr);
        relative_mouse.capture(options.relative_mouse_sensitivity,
                               options.relative_mouse_invert_y);
        if (mph_prime_controls_available && keyboard_pressed != 0) {
            keyboard_pressed = 0;
            publish_keys();
        }
        nds_set_touch(relative_mouse.x(), relative_mouse.y(), true);
        std::fprintf(stderr, "[sdl] relative mouse captured\n");
    };
    uint64_t shown_frames = 0;
    uint64_t synthetic_presents = 0;
    FrameBlendCache blend_cache{};
    uint64_t fps_frames = 0;
    uint64_t fps_start = SDL_GetPerformanceCounter();
    uint64_t fps_images = 0;
    std::string fps_counter;  // empty until the first second has passed
    const uint64_t frequency = SDL_GetPerformanceFrequency();
    const uint64_t soak_frames = environment_u64("NDS_FRONTEND_MAX_FRAMES");
    const bool print_stats = std::getenv("NDS_FRONTEND_STATS") != nullptr;
    const bool require_audio =
        std::getenv("NDS_FRONTEND_REQUIRE_AUDIO") != nullptr;
    const bool selftest_menu =
        std::getenv("NDS_FRONTEND_SELFTEST_MENU") != nullptr;
    const bool selftest_relative_mouse =
        std::getenv("NDS_FRONTEND_SELFTEST_RELATIVE_MOUSE") != nullptr;
    const uint64_t relative_mouse_selftest_start_vblank =
        environment_u64("NDS_FRONTEND_SELFTEST_RELATIVE_MOUSE_VBLANK");
    bool audio_started = false;
    uint32_t audio_start_threshold = kAudioStartFrames;
    bool audio_queue_error = false;
    uint64_t audio_presentation_epoch = nds_spu_presentation_epoch();
    bool turbo_pressed = false;
    // Fast-forward held on the pad's right trigger, when Prime's controls
    // and the virtual stylus leave it free.
    bool turbo_pad_pressed = false;
    // Fast-forward turned on with the on-screen button (touch_buttons.h).
    bool turbo_toggled = false;
    // Fast-forward switched on by Tab or the pad's right trigger, when the
    // title makes them toggle (nds_title_turbo_toggle), and the trigger's
    // last state for its press edge.
    bool turbo_key_toggled = false;
    bool turbo_pad_down = false;
    // When the next frame may start while fast-forward is capped.
    uint64_t turbo_pace_next = 0;
    bool turbo_active = false;
    bool turbo_audio = false;  // turbo_active with fast_forward_volume > 0
    bool focus_release_pending = false;
    bool presentation_window_focused[2] = {
        (SDL_GetWindowFlags(presentation.windows[0]) &
         SDL_WINDOW_INPUT_FOCUS) != 0,
        presentation.separate &&
            (SDL_GetWindowFlags(presentation.windows[1]) &
             SDL_WINDOW_INPUT_FOCUS) != 0,
    };
    auto any_presentation_window_focused = [&]() {
        return presentation_window_focused[0] ||
               (presentation.separate && presentation_window_focused[1]);
    };
    // Fast-forward (Tab) drops on focus loss so a key released in another
    // window cannot leave it latched.
    auto clear_tab_turbo = [&]() { turbo_pressed = false; };
    uint32_t audio_pace_floor = kAudioQueueFrames;
    // Whether the frames' own work (emulation + presentation, without the
    // swap's wait) averages more than a DS frame: the game is then behind
    // real time, and an audio pacing sleep would only slow it further.
    // Averaged (1/8 per frame) because a title drawing 3D every other
    // VBlank alternates a heavy frame with a light one, and pacing the light
    // one sleeps away the time the heavy one needs.
    bool frame_behind = false;
    double frame_work_average = 0.0;
    // The steady-state queue target. kAudioQueueFrames (~63 ms) leaves about
    // one late frame of runway once a frame's emulation and the device's own
    // pull are taken out, so a host that drops a frame now and then hears a
    // gap each time. Every frame that saw an underrun raises the target one
    // step (~16 ms, a 60 Hz frame), up to ~156 ms; it comes back down a step
    // for every two minutes without one. A host that never underruns keeps
    // the 63 ms latency.
    constexpr uint32_t kAudioSteadyStepFrames = 512;
    constexpr uint32_t kAudioSteadyMaxFrames = 5120;
    constexpr uint64_t kAudioSteadyDecayFrames = 2u * 60u * 60u;
    uint32_t audio_steady_floor = kAudioQueueFrames;
    uint64_t audio_steady_underruns = 0;
    uint64_t audio_steady_quiet_frames = 0;
    uint32_t audio_min_queue = std::numeric_limits<uint32_t>::max();
    uint32_t audio_max_queue = 0;
    uint64_t host_key_presses = 0;
    uint64_t host_touch_presses = 0;
    // touch_outside_ui for the last converted mouse event, at (x, y).
    const auto pointer_outside_ui = [&](float x, float y) {
        if (g_wide_touch_hit.valid)
            return touch_outside_ui(g_wide_touch_hit.x, g_wide_touch_hit.y);
        const bool own_origin =
            options.screen_layout == NdsScreenLayout::Separate ||
            options.screen_layout == NdsScreenLayout::Single;
        return touch_outside_ui(x - bottom_content_left,
                                own_origin ? y : y - kScreenHeight);
    };
    int last_touch_event_x = -1;
    int last_touch_event_y = -1;
    bool selftest_key_down = false;
    bool selftest_key_up = false;
    bool selftest_touch_down = false;
    bool selftest_touch_up = false;
    bool selftest_event_error = false;
    unsigned relative_mouse_selftest_stage = 0;
    bool relative_mouse_selftest_error = false;
    uint64_t phase_emu_ticks = 0;
    uint64_t phase_present_ticks = 0;
    uint64_t phase_adaptive_ticks = 0;
    uint64_t phase_upload_ticks = 0;
    uint64_t phase_draw_ticks = 0;
    uint64_t phase_swap_ticks = 0;
    uint64_t phase_drain_ticks = 0;
    uint64_t governor_last_underruns = 0;
    NdsGpu3dProfile governor_gpu3d_profile{};
    nds_gpu3d_profile(&governor_gpu3d_profile);
    uint64_t governor_last_compute_map_ns =
        governor_gpu3d_profile.compute_readback_ns;
    g_live_stats = {};
    g_live_stats.active = 1;
    g_live_stats.freq = frequency;
    g_black_band = {};
    g_input_debug = {};
    nds_diagnostics_start_performance_log(options);
    nds_perf_governor_history_reset();
    if (perf_governor.stage != 0u) {
        nds_perf_governor_record_transition(
            0, perf_governor.stage, NdsPerfGovernorReason::Initial, 0,
            false, false);
        nds_diagnostics_note_perf_governor_transition(
            0, perf_governor.stage, "initial");
    }
    auto publish_input_debug = [&]() {
        g_input_debug.active = 1;
        g_input_debug.mph_prime_controls_available =
            mph_prime_controls_available ? 1 : 0;
        g_input_debug.mph_prime_controls_active =
            mph_prime_active() ? 1 : 0;
        g_input_debug.virtual_stylus_available =
            virtual_stylus_available ? 1 : 0;
        g_input_debug.virtual_stylus_active =
            virtual_stylus_active() ? 1 : 0;
        g_input_debug.virtual_stylus_tap_held =
            virtual_stylus_tap_held ? 1 : 0;
        g_input_debug.relative_mouse_captured =
            relative_mouse.captured() ? 1 : 0;
        g_input_debug.keyboard_pressed = keyboard_pressed;
        g_input_debug.mouse_pressed = mouse_pressed;
        g_input_debug.mph_prime_pressed = mph_prime_pressed;
        g_input_debug.stick_pressed = stick_pressed;
        g_input_debug.pad_engaged = mph_prime_pad_engaged ? 1 : 0;
        g_input_debug.pad_aim_writes = mph_pad_aim_writes;
        g_input_debug.published_key_mask = guest_key_mask();
        g_input_debug.relative_direct_writes = relative_direct_writes;
        g_input_debug.mph_prime_key_downs = mph_prime_key_downs;
        g_input_debug.mph_prime_mouse_downs = mph_prime_mouse_downs;
        g_input_debug.virtual_stylus_x =
            static_cast<int>(std::lround(mph_virtual_x));
        g_input_debug.virtual_stylus_y =
            static_cast<int>(std::lround(mph_virtual_y));
        g_input_debug.top_window_id = presentation.window_ids[0];
        g_input_debug.bottom_window_id = presentation.window_ids[1];
        g_input_debug.bottom_content_left = bottom_content_left;
        g_input_debug.separate = presentation.separate ? 1 : 0;
    };
    publish_input_debug();
    uint64_t max_emu_ticks = 0;
    uint64_t max_emu_frame = 0;
    uint64_t slow_frames_32ms = 0;
    uint64_t last_underruns_seen = 0;
    uint64_t first_underrun_frame = 0;
    uint64_t last_underrun_frame = 0;
    const uint64_t soak_start = SDL_GetPerformanceCounter();
    std::string savestate_notice;
    uint64_t savestate_notice_until = 0;
    // A resize is saved once it has been still for half a second, so dragging
    // a corner writes the settings file once, not per event.
    uint64_t window_resize_save_at = 0;
    // What Alt+Enter enters: the configured fullscreen mode, or borderless
    // when the setting is off.
    const NdsFullscreenMode last_fullscreen_mode =
        options.fullscreen != NdsFullscreenMode::Off
            ? options.fullscreen : NdsFullscreenMode::Borderless;

    // Start opens the chat whenever a line would reach somebody (an online
    // room, or LAN peers in session), and then never reaches the guest: DQ9
    // uses it nowhere but the title screen, where the radio is off. Enter
    // sends, Escape (Back on Android, B on a pad) closes; Start on a pad
    // sends, or closes an empty line. The text comes from text input events,
    // so the system's on-screen keyboard types too (Android shows it).
    constexpr uint16_t kChatStartMask = 1u << 3;
    constexpr uint16_t kChatBMask = 1u << 1;
    bool chat_screen_keyboard_seen = false;
#if defined(__SWITCH__)
    // The Switch's keyboard has the pad to itself and hands its text over once,
    // as it closes: whether it did, and until when a pad press is the one that
    // closed it (performance counter), still down as the pad is read again.
    bool chat_text_submitted = false;
    uint64_t chat_pad_ignored_until = 0;
#endif
    SDL_Window* chat_window = nullptr;
    auto open_chat = [&]() {
        chat_input = {};
        chat_input.open = true;
        chat_screen_keyboard_seen = false;
#if defined(__SWITCH__)
        chat_text_submitted = false;
#endif
        // Drop everything held, so nothing stays pressed for the guest
        // underneath and nothing comes back by itself once the chat closes.
        keyboard_pressed = controller_pressed = mouse_pressed = 0;
        stick_pressed = 0;
        end_touch_button_drag();
        touch_button_held = -1;
        touch_button_pressed = 0;
        touch_button_second = -1;
        touch_button_second_pressed = 0;
        if (touch_button_latched >= 0)
            nds_touch_button_set_active(touch_button_latched, false);
        touch_button_latched = -1;
        touch_button_latched_pressed = 0;
        touch_button_latch_frames = -1;
        clear_mph_prime_controls();
        clear_virtual_stylus();
        clear_tab_turbo();
        mouse_down = false;
        touch_release_pending = false;
        nds_set_touch(0, 0, false);
        right_mouse_button_held = touch_right_held = false;
        touch_right_release_pending = false;
        publish_right_mouse();
#if defined(NDS_HAVE_SDL3)
        if (pinch_changed_zoom) runtime_menu_save(&runtime_menu_state);
        touch_fingers.clear();
        pinch_start_zoom = -1;
        pinch_changed_zoom = false;
#endif
        if (g_top_dragging) {
            g_top_dragging = false;
            nds_title_set_top_drag(0, 0, false);
        }
        publish_keys();
        nds_chat_overlay_set_input(chat_input);
        chat_window = SDL_GetKeyboardFocus();
        if (!chat_window) chat_window = presentation.windows[0];
#if defined(__ANDROID__)
        // SDL's hidden text field goes here. Android scrolls the whole picture
        // to bring it into view when it is under the display cutout (the
        // window's top, SDL's default) or the keyboard.
        int window_w = 0, window_h = 0;
        SDL_GetWindowSize(chat_window, &window_w, &window_h);
        const SDL_Rect text_area{0, window_h / 4, 1, 1};
        SDL_SetTextInputArea(chat_window, &text_area, 0);
#endif
#if defined(NDS_HAVE_SDL3)
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetBooleanProperty(props, SDL_PROP_TEXTINPUT_MULTILINE_BOOLEAN,
                               false);
        SDL_StartTextInputWithProperties(chat_window, props);
        SDL_DestroyProperties(props);
#else
        SDL_StartTextInput();
#endif
    };
    auto close_chat = [&]() {
#if defined(NDS_HAVE_SDL3)
        if (chat_window) SDL_StopTextInput(chat_window);
#else
        SDL_StopTextInput();
#endif
        chat_window = nullptr;
        chat_input = {};
        nds_chat_overlay_set_input(chat_input);
        keyboard_pressed = controller_pressed = 0;
        publish_keys();
    };
    auto send_chat = [&]() {
        const NdsChatSendResult result = nds_netplay_chat_send(chat_input.text);
        if (result == NdsChatSendResult::NoOne) {
            NdsChatLine line;
            line.source = NdsChatSource::System;
            line.text = "Nobody else is here to read that.";
            nds_netplay_chat_push(std::move(line));
        }
        close_chat();
    };
    auto chat_edited = [&]() { nds_chat_overlay_set_input(chat_input); };
    // The chat's Start (a key, a pad button) or the chat button, while it is
    // down: let go soon, it opens the chat input here (typed on a keyboard,
    // the system's or a real one); held, the title's own text entry, where
    // it has one and can show it now (else the chat input here too).
    struct ChatPress {
        enum Kind : uint8_t { None, Key, Pad, Touch } kind = None;
        int code = 0;     // the scancode or the pad button
        uint64_t at = 0;  // performance counter at the press
        bool held = false;  // the hold was taken already
    };
    ChatPress chat_press;
    const uint64_t chat_hold_ticks = frequency * 2u / 5u;  // 400 ms
    auto begin_chat_press = [&](ChatPress::Kind kind, int code) {
        chat_press = ChatPress{kind, code, SDL_GetPerformanceCounter(), false};
    };
    // Whether `event` is the pending press's own input: its release (`up`)
    // or a repeat of the press.
    auto chat_press_event = [&](const SDL_Event& event, bool* up) {
        *up = false;
        switch (chat_press.kind) {
            case ChatPress::Key:
                if ((event.type == SDL_KEYUP || event.type == SDL_KEYDOWN) &&
                    int(sdl_event_scancode(event)) == chat_press.code) {
                    *up = event.type == SDL_KEYUP;
                    return true;
                }
                return false;
            case ChatPress::Pad:
                if ((event.type == SDL_CONTROLLERBUTTONUP ||
                     event.type == SDL_CONTROLLERBUTTONDOWN) &&
                    int(sdl_controller_button(event)) == chat_press.code) {
                    *up = event.type == SDL_CONTROLLERBUTTONUP;
                    return true;
                }
                return false;
            case ChatPress::Touch:
                if (event.type == SDL_MOUSEBUTTONUP &&
                    event.button.button == SDL_BUTTON_LEFT) {
                    *up = true;
                    return true;
                }
                return false;
            case ChatPress::None:
                break;
        }
        return false;
    };
    // Once per frame: a press held long enough takes the title's entry.
    auto check_chat_hold = [&]() {
        if (chat_press.kind == ChatPress::None || chat_press.held ||
            SDL_GetPerformanceCounter() - chat_press.at < chat_hold_ticks)
            return;
        chat_press.held = true;
        if (!nds_netplay_chat_game_keyboard_start()) open_chat();
    };
    // An event while the chat is open: true when it was input, which then
    // goes to the chat and nowhere else.
    auto chat_event = [&](const SDL_Event& event) {
        switch (event.type) {
            case SDL_KEYDOWN: {
                const bool repeat = event.key.repeat != 0;
                switch (sdl_event_scancode(event)) {
                    case SDL_SCANCODE_RETURN:
                    case SDL_SCANCODE_KP_ENTER:
                        if (!repeat) send_chat();
                        break;
                    case SDL_SCANCODE_ESCAPE:
                    case SDL_SCANCODE_AC_BACK:
                        if (!repeat) close_chat();
                        break;
                    case SDL_SCANCODE_BACKSPACE:
                        nds_chat_edit_key(&chat_input,
                                          NdsChatEditKey::Backspace);
                        chat_edited();
                        break;
                    case SDL_SCANCODE_DELETE:
                        nds_chat_edit_key(&chat_input, NdsChatEditKey::Delete);
                        chat_edited();
                        break;
                    case SDL_SCANCODE_LEFT:
                        nds_chat_edit_key(&chat_input, NdsChatEditKey::Left);
                        chat_edited();
                        break;
                    case SDL_SCANCODE_RIGHT:
                        nds_chat_edit_key(&chat_input, NdsChatEditKey::Right);
                        chat_edited();
                        break;
                    case SDL_SCANCODE_HOME:
                        nds_chat_edit_key(&chat_input, NdsChatEditKey::Home);
                        chat_edited();
                        break;
                    case SDL_SCANCODE_END:
                        nds_chat_edit_key(&chat_input, NdsChatEditKey::End);
                        chat_edited();
                        break;
                    default:
                        break;
                }
                return true;
            }
#if defined(NDS_HAVE_SDL3)
            case SDL_EVENT_TEXT_INPUT:
#else
            case SDL_TEXTINPUT:
#endif
#if defined(__SWITCH__)
                // The whole line, in place of what showed while it was typed.
                chat_input.text.clear();
                chat_input.cursor = 0;
                chat_text_submitted = true;
#endif
                nds_chat_edit_insert(&chat_input, event.text.text);
                chat_edited();
                return true;
            case SDL_CONTROLLERBUTTONDOWN: {
                const uint16_t mask = gamepad_button_mask(
                    options, static_cast<SDL_GameControllerButton>(
                                 sdl_controller_button(event)));
                if (mask & kChatStartMask) {
                    if (chat_input.text.empty()) close_chat();
                    else send_chat();
                } else if (mask & kChatBMask) {
                    close_chat();
                }
                return true;
            }
#if defined(NDS_HAVE_SDL3)
            case SDL_EVENT_SCREEN_KEYBOARD_SHOWN:
                chat_screen_keyboard_seen = true;
                return true;
            case SDL_EVENT_SCREEN_KEYBOARD_HIDDEN:
                if (!chat_screen_keyboard_seen) return true;
#if defined(__SWITCH__)
                chat_pad_ignored_until =
                    SDL_GetPerformanceCounter() + frequency * 3u / 10u;
                if (chat_text_submitted && !chat_input.text.empty()) {
                    send_chat();
                    return true;
                }
#endif
                // Dismissed on a touchscreen: nothing would type any more.
                close_chat();
                return true;
            case SDL_EVENT_TEXT_EDITING:
#if defined(__SWITCH__)
            {
                // The line so far, whole; `start` is the cursor, in characters.
                chat_input.text.clear();
                chat_input.cursor = 0;
                nds_chat_edit_insert(&chat_input, event.edit.text);
                nds_chat_edit_key(&chat_input, NdsChatEditKey::Home);
                for (int i = 0; i < event.edit.start &&
                                chat_input.cursor < chat_input.text.size(); ++i)
                    nds_chat_edit_key(&chat_input, NdsChatEditKey::Right);
                chat_edited();
                return true;
            }
#endif
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_FINGER_CANCELED:
#endif
            case SDL_KEYUP:
            case SDL_CONTROLLERBUTTONUP:
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEMOTION:
            case SDL_MOUSEBUTTONUP:
            case SDL_MOUSEWHEEL:
                return true;
            default:
                return false;
        }
    };

    // ---- The confirmation before a close (close_prompt.h) -------------------
    // Nothing of it reaches the guest: keys, pad buttons and taps are its own
    // while it is up, so nothing stays held either.

    // A close request (the window's close button, SDL_QUIT): either the title's
    // confirmation goes up instead -- and the game carries on while it is
    // answered, whatever that answer is -- or there is no prompt and it closes
    // as it always did.
    // Whatever was held goes: the guest plays on without a key down.
    auto release_held_input = [&]() {
        keyboard_pressed = controller_pressed = mouse_pressed = 0;
        stick_pressed = 0;
        clear_tab_turbo();
        release_touch_button();
        release_touch_second();
        if (touch_button_latched >= 0)
            nds_touch_button_set_active(touch_button_latched, false);
        touch_button_latched = -1;
        touch_button_latched_pressed = 0;
        touch_button_latch_frames = -1;
        clear_mph_prime_controls();
        clear_virtual_stylus();
        release_relative_mouse();
        publish_keys();
    };

    auto begin_close_prompt = [&]() {
#if defined(__SWITCH__)
        // Closed from the HOME menu: the player confirmed it there, and a game
        // still running seconds later is killed as one that crashed.
        if (nds_switch_exit_requested()) {
            running = false;
            return;
        }
#endif
        if (!nds_close_prompt_begin()) {
            running = false;
            return;
        }
        release_held_input();
    };

    // Which of the prompt's inputs a DS button bit is (kNdsButtonMasks' order),
    // or none when the bit is some other key.
    auto prompt_input_from_mask = [](uint16_t bit) -> std::optional<NdsCloseInput> {
        if (bit & (1u << 0)) return NdsCloseInput::Confirm;   // A
        if (bit & (1u << 1)) return NdsCloseInput::Cancel;    // B
        if (bit & (1u << 6)) return NdsCloseInput::Up;
        if (bit & (1u << 7)) return NdsCloseInput::Down;
        return std::nullopt;
    };

    // The row the prompt draws at `event`'s point, or -1: same screen and
    // coordinates as the touch buttons'. Their rows are hit-tested where they
    // are drawn, so a tap takes it as its own press.
    auto prompt_row_at = [&](const SDL_Event& event) -> int {
        const bool motion = event.type == SDL_MOUSEMOTION;
        if (motion) {
            if (event.motion.windowID != presentation.window_ids[0]) return -1;
        } else if (event.type != SDL_MOUSEBUTTONDOWN ||
                   event.button.button != SDL_BUTTON_LEFT ||
                   event.button.windowID != presentation.window_ids[0]) {
            return -1;
        }
        if (relative_mouse.captured() || virtual_stylus_active()) return -1;
        if (presentation.single && presentation.shown_screen == 1) {
            // Already the touchscreen's coordinates (-1 on the top inset), with
            // the 256 native columns centred: back to the canvas's.
            const int width = presentation.screen_widths[1];
            return nds_close_prompt_row_at(
                width, static_cast<int>(motion ? event.motion.x : event.button.x) +
                    (width - kScreenWidth) / 2,
                static_cast<int>(motion ? event.motion.y : event.button.y));
        }
        if (!g_top_logical_hit.valid) return -1;
        const int left =
            presentation.separate || presentation.single ? 0 : top_content_left;
        const int width = presentation.screen_widths[0];
        // The view's columns, from its own left edge, to the canvas's.
        const int canvas_left = presentation.single
                                    ? std::max(presentation.main_view_width - width, 0) / 2
                                    : 0;
        return nds_close_prompt_row_at(
            width, static_cast<int>(g_top_logical_hit.x) - left - canvas_left,
            static_cast<int>(g_top_logical_hit.y));
    };

    // The prompt's own input, from `event`: true when it was taken and goes no
    // further. Keys follow their bindings, a pad button its binding, a tap the
    // row under it; Escape and Back cancel, as the chat takes them.
    auto close_prompt_event = [&](const SDL_Event& event) {
        if (!nds_close_prompt_active()) return false;
        switch (event.type) {
            case SDL_KEYDOWN: {
                const SDL_Scancode scancode = sdl_event_scancode(event);
                if (scancode == SDL_SCANCODE_ESCAPE ||
                    scancode == SDL_SCANCODE_AC_BACK) {
                    nds_close_prompt_input(NdsCloseInput::Cancel);
                    return true;
                }
                // The arrows, Tab and Enter work whatever the game's keys are bound to.
                std::optional<NdsCloseInput> direct;
                switch (scancode) {
                    case SDL_SCANCODE_UP: case SDL_SCANCODE_LEFT:
                        direct = NdsCloseInput::Up; break;
                    case SDL_SCANCODE_DOWN: case SDL_SCANCODE_RIGHT:
                    case SDL_SCANCODE_TAB:
                        direct = NdsCloseInput::Down; break;
                    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER:
                        direct = NdsCloseInput::Confirm; break;
                    default: break;
                }
                if (direct) {
                    nds_close_prompt_input(*direct);  // repeats move the highlight on
                    return true;
                }
                if (event.key.repeat != 0) return true;
                const std::optional<NdsCloseInput> input =
                    prompt_input_from_mask(
                        nds_binding_mask(options.keyboard_bindings, int(scancode)));
                if (!input) return true;  // a key the prompt does not take
                nds_close_prompt_input(*input);
                return true;
            }
            case SDL_KEYUP:
                return true;
            case SDL_CONTROLLERBUTTONDOWN: {
                const std::optional<NdsCloseInput> input =
                    prompt_input_from_mask(gamepad_button_mask(
                        options, static_cast<SDL_GameControllerButton>(
                                     sdl_controller_button(event))));
                if (!input) return true;  // a button the prompt does not take
                nds_close_prompt_input(*input);
                return true;
            }
            case SDL_CONTROLLERBUTTONUP:
                return true;
#if defined(NDS_HAVE_SDL3)
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_CANCELED:
                return true;  // touches come through the mouse path below
#endif
            case SDL_MOUSEBUTTONDOWN: {
                const int row = prompt_row_at(event);
                if (row >= 0)
                    nds_close_prompt_press(static_cast<NdsCloseRow>(row));
                else
                    nds_close_prompt_input(NdsCloseInput::Cancel);
                return true;
            }
            case SDL_MOUSEMOTION: {
                const int row = prompt_row_at(event);
                if (row >= 0) nds_close_prompt_hover(static_cast<NdsCloseRow>(row));
                return true;
            }
            case SDL_MOUSEBUTTONUP:
            case SDL_MOUSEWHEEL:
                return true;
            default:
                return false;
        }
    };

    // The width of the canvas the on-screen buttons are on: as wide as the
    // screen's 3D lines (up to 448), centred in a wider view.
    auto touch_button_width = [&]() {
        return presentation
            .screen_widths[presentation.single && presentation.shown_screen == 1
                               ? 1 : 0];
    };
    // The last converted mouse event's point on it, false when it has none. `drag`: also over
    // an inset, which a press on a button does not go through.
    auto touch_button_point = [&](bool drag, float* x, float* y) {
        const int width = touch_button_width();
        if (presentation.single && presentation.shown_screen == 1) {
            // The inset's own points are the top screen's.
            if (!g_main_touch_hit.valid ||
                (!drag && presentation.inset_percent > 0 &&
                 g_top_logical_hit.valid))
                return false;
            // The 256 native columns are centred on the canvas.
            *x = g_main_touch_hit.x + float((width - kScreenWidth) / 2);
            *y = g_main_touch_hit.y;
            return true;
        }
        if (!g_top_logical_hit.valid && !drag) return false;
        const int left =
            presentation.separate || presentation.single ? 0 : top_content_left;
        // The view's columns, from its own left edge, to the canvas's.
        const int canvas_left =
            presentation.single
                ? std::max(presentation.main_view_width - width, 0) / 2
                : 0;
        *x = g_top_logical_hit.x - left - canvas_left;
        *y = g_top_logical_hit.y;
        return true;
    };
    // The on-screen button (touch_buttons.h) a left press (a finger's, a
    // mouse's) lands on, or -1. They are on the top screen, or the shown
    // one in the single layout.
    auto touch_button_at = [&](const SDL_Event& event) {
        if (event.type != SDL_MOUSEBUTTONDOWN ||
            (event.button.button != SDL_BUTTON_LEFT &&
             event.button.button != SDL_BUTTON_RIGHT) ||
            event.button.windowID != presentation.window_ids[0] ||
            relative_mouse.captured() || virtual_stylus_active())
            return -1;
        const bool right_click = event.button.button == SDL_BUTTON_RIGHT;
        // A right click counts only on a button that has keys for it.
        auto right_ok = [&](int hit) {
            if (!right_click) return hit;
            const NdsTouchButtonSpec* spec = nds_touch_button_spec(hit);
            return spec && spec->right_keys ? hit : -1;
        };
        float x = 0.0f, y = 0.0f;
        if (!touch_button_point(false, &x, &y)) return -1;
        const int width = touch_button_width();
        return right_ok(nds_touch_buttons_hit(
            width, touch_button_frame(presentation, width), x, y));
    };
    // Print Screen, L3 and the on-screen button: a file of the player's own, and the companion app
    // when paired. The last one's failure notice leaves the screen first.
    std::string screenshot_notice;
    auto take_screenshot = [&]() {
        if (savestate_notice == screenshot_notice) savestate_notice.clear();
        nds_screenshot_save();
#if NDS_COMPANION
        nds_companion_screenshot(0, "manual", "");
#endif
    };
    // A press let go on a button, or begun on one that is no sprite.
    auto tap_touch_button = [&](int button, bool right) {
        const NdsTouchButtonSpec* spec = nds_touch_button_spec(button);
        if (!spec) return;
        if (button == nds_touch_button_fast_forward()) {
            turbo_toggled = !turbo_toggled;
            nds_touch_button_set_active(button, turbo_toggled);
        } else if (button == nds_touch_button_screenshot()) {
            take_screenshot();
        }
        const bool was_latched = button == touch_button_latched;
        release_touch_latch();
        if (!right && spec->latch && !was_latched) {
            touch_button_latched = button;
            touch_button_latched_pressed = spec->keys;
            nds_touch_button_set_active(button, true);
            publish_keys();
        }
    };
    auto show_savestate_result = [&](const NdsSavestateSlotResult& result) {
        savestate_notice = result.message;
        savestate_notice_until = SDL_GetPerformanceCounter() + frequency * 4u;
        std::fprintf(stderr, "[savestate] %s\n", result.message.c_str());
        // A queued capture is not reported as a successfully committed save.
        if (!result.pending) nds_diagnostics_note_savestate(
            result.command.action == NdsSavestateSlotAction::Save ? "save" : "load",
            result.command.slot, result.success);
    };
    auto finish_pending_save = [&](bool wait) {
        if (wait) nds_savestate_wait_for_pending_save();
        NdsSavestateSlotResult completed{};
        if (nds_savestate_slot_poll_save(&completed)) show_savestate_result(completed);
    };
    auto run_state_command = [&](const NdsSavestateSlotCommand& state_command) {
        if (state_command.action == NdsSavestateSlotAction::Load)
            finish_pending_save(true);
        const NdsSavestateSlotResult result =
            state_command.action == NdsSavestateSlotAction::Save ?
            nds_savestate_slot_request_save(
                options.savestate_directory,
                {options.savestate_build_id, options.savestate_rom_sha1},
                state_command) :
            nds_savestate_slot_execute(
                options.savestate_directory,
                {options.savestate_build_id, options.savestate_rom_sha1},
                state_command);
        show_savestate_result(result);
        if (result.success &&
            state_command.action ==
                NdsSavestateSlotAction::Load) {
            // gpu3d_savestate_import() clears the readback-latency
            // flag as part of installing a fresh renderer, so the
            // live stage has to be re-established. Skipped once the
            // governor is terminally disabled: the installed state
            // is then whatever survived the failure.
            if (!perf_governor.apply_failed &&
                options.perf_governor_mode !=
                    NdsPerfGovernorMode::Off &&
                !apply_performance_governor_stage(
                    presentation, perf_governor.stage,
                    requested_internal_scale)) {
                nds_perf_governor_mark_apply_failed(
                    &perf_governor);
                nds_perf_governor_record_transition(
                    perf_governor.stage, perf_governor.stage,
                    NdsPerfGovernorReason::ApplyFailed,
                    shown_frames, perf_governor.stage2_held,
                    true);
                nds_diagnostics_note_perf_governor_transition(
                    perf_governor.stage, perf_governor.stage,
                    "apply_failed");
            }
            blend_cache.valid = false;
            // A load re-primes the machine, so it also opens a new
            // digest epoch: it is the only alignment point two
            // independently launched processes share, since
            // shown_frames at load time is wall-clock dependent.
            ++g_frame_digest_epoch;
            // Guest input registers came from historical state;
            // the live host controls become authoritative again
            // before the restored machine executes a round.
            publish_keys();
            if (mouse_down) {
                set_touch_from_mouse(
                    static_cast<float>(last_touch_event_x),
                    static_cast<float>(last_touch_event_y),
                    true, options.screen_layout,
                    bottom_logical_width);
            } else {
                nds_set_touch(0, 0, false);
            }
        }
    };

    // The answer to a close request or a load's question, whatever it was: none
    // while the prompt is up, and a quick save may have run first. Cancelling
    // carries on; closing ends the game as its window's close button would
    // (pending saves written).
    bool close_prompt_shown = false;
    auto serve_close_prompt = [&]() {
        // One the title put up itself (nds_close_prompt_ask): the press that
        // led to it is let go, as its release will not reach the game.
        const bool shown = nds_close_prompt_active();
        if (shown && !close_prompt_shown) release_held_input();
        close_prompt_shown = shown;
        switch (nds_close_prompt_result()) {
            case NdsCloseResult::None:
                break;
            case NdsCloseResult::Cancel:
                // The game carries on as it was.
                break;
            case NdsCloseResult::Close:
                running = false;
                break;
            case NdsCloseResult::Load:
                finish_pending_save(true);
                run_state_command({NdsSavestateSlotAction::Load,
                                   nds_close_prompt_slot()});
                break;
        }
    };

#if defined(NDS_HAVE_COMPUTE_RENDERER)
    // Captured producer data must outlive the handoff's exception-path drain.
    std::array<OwnedPresentationFrame,2> owned_frames;
    bool producer_priority_initialized=false;
#endif
    std::unique_ptr<NdsCpuRenderHandoff> cpu_handoff;
    // The handoff loop's period and its pacing sleep, for frame_behind.
    uint64_t handoff_period=0, handoff_last_phase0=0, handoff_last_slept=0;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    int completed_slot=-1;
    // The LCD the next packet's HD surfaces are for: set while joined.
    int handoff_hd_screen=0;
    uint64_t produced_jobs=0;
    const char* handoff_setting=std::getenv("NDS_CPU_RENDER_HANDOFF");
    // On by default with Plume (=0 turns it off); the compute renderer's
    // MKDS profile only with =1.
    const bool handoff_forced=handoff_setting && std::strcmp(handoff_setting,"1")==0;
    const bool handoff_requested=!handoff_setting || std::strcmp(handoff_setting,"0")!=0;
    bool handoff_title_supported=false;
#if defined(NDS_MKDS_PERFORMANCE)
    handoff_title_supported=options.savestate_rom_sha1=="691e00d9a5dd80b04f80cc7559503e8b06848785";
#endif
    const std::string backend=nds_gpu3d_compiled_accelerated_backend();
    // Plume: its 3D draw (VCount215) and every present stay on main, in that
    // order, so the raster a present reads is the presented frame's. The
    // governor and the auto scale apply their stages while joined.
    const bool handoff_backend=backend=="plume" ||
        (backend=="compute" && handoff_forced && handoff_title_supported &&
         !presentation.single &&
         options.perf_governor_mode==NdsPerfGovernorMode::Off);
    if (handoff_requested && handoff_backend && presentation.gl_top &&
        !interpolation_active &&
        !selftest_menu && !selftest_relative_mouse &&
        !std::getenv("NDS_GUEST_JOB_PROFILE_OUTPUT")) {
        nds_hostprof_unregister_current_thread();
        nds_hostprof_register_current_thread(NDS_HOSTPROF_ROLE_RENDER);
        cpu_handoff=std::make_unique<NdsCpuRenderHandoff>(SDL_GetPerformanceCounter,[] {
            if (!nds_compute_host_make_current())
                throw std::runtime_error("main GL context unavailable during native borrow");
        });
        std::fprintf(stderr,"[sdl] CPU/render handoff (%s): worker simulation+PCM, main presentation; one completed-frame presentation/PCM latency\n",backend.c_str());
        // A core to spare for the sound (NDS_SPU_THREAD=0 turns it off).
        const char* spu_thread=std::getenv("NDS_SPU_THREAD");
        if (!spu_thread || std::strcmp(spu_thread,"0")!=0) nds_spu_set_threaded(true);
        // And for the 3D engine's commands (NDS_GEOMETRY_THREAD=0).
        const char* gx_thread=std::getenv("NDS_GEOMETRY_THREAD");
        if (!gx_thread || std::strcmp(gx_thread,"0")!=0) nds_gpu3d_set_geometry_thread(true);
        // And for 3D smoothing's images (NDS_INTERP_THREAD=0).
        const char* interp_thread=std::getenv("NDS_INTERP_THREAD");
        if (!interp_thread || std::strcmp(interp_thread,"0")!=0)
            nds_gpu3d_set_interpolation_thread(true);
    } else if (handoff_forced) {
        std::fprintf(stderr,"[sdl] CPU/render handoff unavailable for selected title/renderer/features; serial fallback\n");
    }
#endif
    while (running) {
        finish_pending_save(false);
        const uint64_t latency_loop = latency_trace ? SDL_GetPerformanceCounter() : 0;
        const uint64_t latency_cycles_loop = latency_trace ? nds_frontend_latency::cycles() : 0;
        const uint32_t latency_queue_begin = latency_trace ? audio_queue_count(audio, audio_queue) : 0;
        const uint64_t latency_adaptive_before = phase_adaptive_ticks;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (!nds_compute_host_make_current()) {
            std::fprintf(stderr, "[gpu3d] lost compute GL context: %s\n",
                         SDL_GetError());
            compute_failed = true;
            running = false;
            break;
        }
#endif
        // Play-mode debug surface: execute any pending TCP command at this
        // between-frames safe point (no-op when no pump was started or no
        // client is connected). See debug_server.h.
        publish_input_debug();
        debug_pump();
        const uint64_t current_audio_epoch = nds_spu_presentation_epoch();
        if (current_audio_epoch != audio_presentation_epoch) {
            // A state load abandoned the samples already buffered in SDL.
            // Pause the callback/stream before clearing it, then use the normal
            // short steady-state prebuffer to restart from restored guest time.
            pause_audio(audio, true);
            clear_audio_queue(audio, audio_queue);
            audio_queue.started.store(false, std::memory_order_relaxed);
            audio_started = false;
            audio_start_threshold = kAudioQueueFrames;
            audio_pace_floor = kAudioQueueFrames;
            audio_presentation_epoch = current_audio_epoch;
        }
        if (selftest_menu) {
            const NdsEventCounts& counts = nds_event_counts();
            SDL_Event injected{};
            if (!selftest_key_down && counts.vblank9 >= 10) {
                injected.type = SDL_KEYDOWN;
                sdl_set_event_scancode(injected, SDL_SCANCODE_Q);
                injected.key.repeat = 0;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_key_down = true;
            } else if (selftest_key_down && !selftest_key_up &&
                       counts.vblank9 >= 12) {
                injected.type = SDL_KEYUP;
                sdl_set_event_scancode(injected, SDL_SCANCODE_Q);
                injected.key.repeat = 0;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_key_up = true;
            }
            if (!selftest_touch_down && g_insn_count[0] >= 42300000) {
                injected = {};
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[1];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                // Synthetic events use window pixels; the SDL3 frontend path
                // converts absolute mouse positions into logical DS-space.
                injected.button.x =
                    (bottom_content_left + 127) * kWindowScale;
                injected.button.y = (presentation.separate
                    ? 180 : 192 + 180) * kWindowScale;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_touch_down = true;
            } else if (selftest_touch_down && !selftest_touch_up &&
                       counts.vblank9 >= 116) {
                injected = {};
                injected.type = SDL_MOUSEBUTTONUP;
                injected.button.windowID = presentation.window_ids[1];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, false);
                injected.button.x =
                    (bottom_content_left + 127) * kWindowScale;
                injected.button.y = (presentation.separate
                    ? 180 : 192 + 180) * kWindowScale;
                selftest_event_error |= !sdl_push_event(injected);
                selftest_touch_up = true;
            }
        }
        if (selftest_relative_mouse) {
            SDL_Event injected{};
            if (relative_mouse_selftest_stage == 0 && shown_frames >= 2 &&
                (relative_mouse_selftest_start_vblank == 0 ||
                 nds_event_counts().vblank9 >=
                     relative_mouse_selftest_start_vblank)) {
                std::fprintf(stderr,
                    "[sdl] relative mouse self-test starting at VBlank %llu\n",
                    static_cast<unsigned long long>(
                        nds_event_counts().vblank9));
                relative_mouse_selftest_error |=
                    !options.relative_mouse_touch ||
                    options.relative_mouse_fire_mask == 0;
                SDL_RaiseWindow(presentation.windows[0]);
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                // Stacked first verifies that the bottom logical screen
                // remains touch-only. Separate verifies the traditional
                // top-window capture path.
                injected.button.x = presentation.separate
                    ? 127 * kWindowScale
                    : (bottom_content_left + 127) * kWindowScale;
                injected.button.y = presentation.separate
                    ? 96 * kWindowScale
                    : (kScreenHeight + 96) * kWindowScale;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 1;
            } else if (relative_mouse_selftest_stage == 1 &&
                       shown_frames >= 3) {
                if (presentation.separate) {
                    relative_mouse_selftest_error |= !relative_mouse.captured();
                    injected.type = SDL_MOUSEMOTION;
                    injected.motion.windowID = presentation.window_ids[0];
                    injected.motion.xrel = 20;
                    injected.motion.yrel = -10;
                    relative_mouse_selftest_stage = 3;
                } else {
                    relative_mouse_selftest_error |= relative_mouse.captured() ||
                        !mouse_down;
                    injected.type = SDL_MOUSEBUTTONUP;
                    injected.button.windowID = presentation.window_ids[0];
                    injected.button.button = SDL_BUTTON_LEFT;
                    sdl_set_mouse_button_state(injected, false);
                    injected.button.x =
                        (bottom_content_left + 127) * kWindowScale;
                    injected.button.y =
                        (kScreenHeight + 96) * kWindowScale;
                    relative_mouse_selftest_stage = 2;
                }
                relative_mouse_selftest_error |= !sdl_push_event(injected);
            } else if (relative_mouse_selftest_stage == 2 &&
                       shown_frames >= 4) {
                relative_mouse_selftest_error |= mouse_down;
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                injected.button.x =
                    (top_content_left + 127) * kWindowScale;
                injected.button.y = 96 * kWindowScale;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 3;
            } else if (relative_mouse_selftest_stage == 3 &&
                       shown_frames >= 5) {
                relative_mouse_selftest_error |= !relative_mouse.captured();
                injected.type = SDL_MOUSEMOTION;
                injected.motion.windowID = presentation.window_ids[0];
                injected.motion.xrel = 20;
                injected.motion.yrel = -10;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 4;
            } else if (relative_mouse_selftest_stage == 4 &&
                       shown_frames >= 6) {
                relative_mouse_selftest_error |=
                    options.relative_mouse_direct_aim
                        ? relative_direct_writes == 0
                        : (relative_mouse.x() == 128 &&
                           relative_mouse.y() == 96);
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 5;
            } else if (relative_mouse_selftest_stage == 5 &&
                       shown_frames >= 7) {
                relative_mouse_selftest_error |=
                    mouse_pressed != options.relative_mouse_fire_mask;
                std::fprintf(stderr,
                    "[sdl] relative mouse fire asserted at VBlank %llu\n",
                    static_cast<unsigned long long>(
                        nds_event_counts().vblank9));
                injected.type = SDL_MOUSEBUTTONUP;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, false);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 6;
            } else if (relative_mouse_selftest_stage == 6 &&
                       shown_frames >= 8) {
                relative_mouse_selftest_error |= mouse_pressed != 0;
                injected.type = SDL_KEYDOWN;
                sdl_set_event_scancode(injected, SDL_SCANCODE_ESCAPE);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 7;
            } else if (relative_mouse_selftest_stage == 7 &&
                       shown_frames >= 9) {
                relative_mouse_selftest_error |=
                    relative_mouse.captured() || mouse_pressed != 0;
                injected.type = SDL_MOUSEBUTTONDOWN;
                injected.button.windowID = presentation.window_ids[0];
                injected.button.button = SDL_BUTTON_LEFT;
                sdl_set_mouse_button_state(injected, true);
                injected.button.x =
                    (top_content_left + 127) * kWindowScale;
                injected.button.y = 96 * kWindowScale;
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 8;
            } else if (relative_mouse_selftest_stage == 8 &&
                       shown_frames >= 10) {
                relative_mouse_selftest_error |= !relative_mouse.captured();
                sdl_make_window_event(
                    injected, SDL_EVENT_WINDOW_FOCUS_LOST,
                    presentation.window_ids[0]);
                relative_mouse_selftest_error |= !sdl_push_event(injected);
                relative_mouse_selftest_stage = 9;
            } else if (relative_mouse_selftest_stage == 9 &&
                       shown_frames >= 11) {
                relative_mouse_selftest_error |=
                    relative_mouse.captured() || mouse_pressed != 0;
                relative_mouse_selftest_stage = 10;
            }
        }
        runtime_menu_serve_title(&runtime_menu_state, runtime_menu_list);
        if (const std::string notice = nds_screenshot_tick(); !notice.empty()) {
            savestate_notice = notice;
            savestate_notice_until =
                SDL_GetPerformanceCounter() + frequency * 2u;
            screenshot_notice = notice;
        }
        if (runtime_menu_state.fullscreen_pending) {
            runtime_menu_state.fullscreen_pending = false;
            if (presentation.windows[0] &&
                set_window_fullscreen(presentation.windows[0],
                                      options.fullscreen)) {
                persist_fullscreen(options);
            } else {
                std::fprintf(stderr, "[sdl] cannot set fullscreen %s: %s\n",
                             nds_fullscreen_mode_name(options.fullscreen),
                             SDL_GetError());
                options.fullscreen = options.fullscreen == NdsFullscreenMode::Off
                                         ? runtime_menu_state.fullscreen_on_mode
                                         : NdsFullscreenMode::Off;
            }
        }
        {
            bool reset_console = false;
            const std::string notice =
                serve_title_save(presentation.windows[0], &reset_console);
            if (!notice.empty()) {
                savestate_notice = notice;
                savestate_notice_until =
                    SDL_GetPerformanceCounter() + frequency * 4u;
            }
            // A title hook's reset request (nds_title_request_reset) takes
            // the same path as an imported save.
            if (nds_title_take_reset_request()) reset_console = true;
            if (reset_console && g_frontend_reset) {
                finish_pending_save(true);
                g_frontend_reset();
                blend_cache.valid = false;
                publish_keys();
            }
        }
        {
            // The title's presence, about once a second: the player's name
            // for the chat, and the Discord Rich Presence activity (the
            // client sends only changes).
            static uint64_t discord_next = 0;
            const uint64_t discord_now = SDL_GetPerformanceCounter();
            NdsTitlePresence presence;
            bool have_presence = false;
            const bool poll = discord_now >= discord_next;
            if (poll) {
                discord_next = discord_now + frequency;
                have_presence = nds_title_presence(&presence);
                if (have_presence && !presence.player.empty())
                    nds_netplay_chat_set_name(presence.player);
            }
            if (kNdsDiscordRpcSupported &&
                !options.discord_application_id.empty() && poll) {
                nds::discord::Activity activity;
                activity.name = options.app_name.empty()
                                    ? nds_game_display_name(options)
                                    : options.app_name;
                if (have_presence) {
                    activity.details = presence.details;
                    activity.state = presence.state;
                }
                activity.large_image = options.discord_large_image;
                if (!activity.large_image.empty())
                    activity.large_text = nds_game_display_name(options);
                nds::discord::SetEnabled(options.discord_activity);
                nds::discord::Start(options.discord_application_id, activity);
                nds::discord::SetActivity(activity);
            }
        }
        {
            bool quit_for_update = false;
            const std::string notice = serve_title_update(options.check_for_updates, &quit_for_update);
            if (!notice.empty()) {
                savestate_notice = notice;
                savestate_notice_until =
                    SDL_GetPerformanceCounter() + frequency * 4u;
            }
            if (quit_for_update) {
                release_relative_mouse();
                running = false;
            }
        }
        if (window_resize_save_at &&
            SDL_GetPerformanceCounter() >= window_resize_save_at) {
            window_resize_save_at = 0;
            persist_window_size(options, presentation.windows[0]);
        }
        // The title's buttons ask their queries; the chat button shows
        // whenever Start would open the chat, the send button instead while
        // a line is typed (the chat panel's input row is up, from here or
        // from the title's own text entry). A held button that went away
        // lets its keys go.
        nds_touch_buttons_update();
        check_chat_hold();
        // The chat's panel stays above the system's keyboard, whose height can
        // change while it is up.
        if (chat_input.open && chat_screen_keyboard_seen) {
            double visible = 1.0, origin = 0.0, line = 0.0;
            const double top = screen_keyboard_top(presentation.windows[0]);
            int drawable_w = 0, drawable_h = 0;
            window_drawable_size(presentation, 0, &drawable_w, &drawable_h);
            touch_button_frame(presentation, presentation.screen_widths[0],
                               &origin, &line);
            if (top >= 0.0 && line > 0.0)
                visible = std::clamp((top * drawable_h - origin) /
                                         (line * kScreenHeight), 0.0, 1.0);
            if (visible != chat_input.visible) {
                chat_input.visible = visible;
                chat_edited();
            }
        }
        // A close request's answer: a quick save may have run first, and then
        // the game closes (close_prompt.h).
        serve_close_prompt();
        const bool chat_typing = chat_input.open || nds_chat_overlay_input().open;
        nds_touch_button_set_shown(nds_touch_button_chat(),
                                   !chat_typing && nds_netplay_chat_reachable());
        nds_touch_button_set_shown(nds_touch_button_send(), chat_typing);
        if (touch_button_held >= 0 &&
            !nds_touch_button_shown(touch_button_held))
            release_touch_button();
        if (touch_button_second >= 0 &&
            !nds_touch_button_shown(touch_button_second))
            release_touch_second();
        if (touch_button_dragging) {
            const uint64_t now = SDL_GetPerformanceCounter();
            const int width = touch_button_width();
            nds_touch_button_drag(
                touch_button_held, width, touch_button_frame(presentation, width),
                touch_button_drag_x, touch_button_drag_y,
                double(now - touch_button_drag_at) / double(frequency));
            touch_button_drag_at = now;
        } else if (touch_button_place_unsaved) {
            touch_button_place_unsaved = false;
            runtime_menu_save(&runtime_menu_state);
        }
        if (nds_title_setting_take_save())
            runtime_menu_save(&runtime_menu_state);
        // The fast-forward toggle goes off with its button.
        if (turbo_toggled &&
            !nds_touch_button_shown(nds_touch_button_fast_forward()))
            turbo_toggled = false;
        // Lit while it is on, from the toggle, a held Tab or RT.
        nds_touch_button_set_active(
            nds_touch_button_fast_forward(),
            turbo_toggled || turbo_key_toggled || turbo_pressed ||
                turbo_pad_pressed);
        if (touch_button_latch_frames > 0 && --touch_button_latch_frames == 0)
            release_touch_latch();
#if defined(NDS_SECOND_DISPLAY)
        {
            NdsSecondDisplayTouch touch;
            while (nds_second_display_pop_touch(&touch)) {
                if (presentation.dual)
                    push_second_display_touch(touch, presentation,
                                              &second_display_touch_held);
            }
        }
#endif
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            convert_mouse_event_to_logical_coordinates(event, presentation);
            // A close either asks the title first (close_prompt.h): it then shows
            // its confirmation and the game carries on until it is answered.
            if (event.type == SDL_QUIT) {
                release_relative_mouse();
                begin_close_prompt();
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_CLOSE_REQUESTED)) {
                release_relative_mouse();
                begin_close_prompt();
            }
            // Android's Back asks to close, unless the chat has it to leave
            // itself; with the prompt up it cancels (close_prompt_event).
            if (event.type == SDL_KEYDOWN &&
                sdl_event_scancode(event) == SDL_SCANCODE_AC_BACK &&
                event.key.repeat == 0 && !nds_close_prompt_active() &&
                !chat_input.open && !nds_chat_overlay_input().open) {
                release_relative_mouse();
                begin_close_prompt();
                continue;
            }
            // While the prompt is up it takes what would be input, and nothing
            // else here is its own; the rest passes on.
            if (close_prompt_event(event)) continue;
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_RESIZED) &&
                !presentation.separate && presentation.windows[0] &&
                event.window.windowID ==
                    SDL_GetWindowID(presentation.windows[0]))
                window_resize_save_at =
                    SDL_GetPerformanceCounter() + frequency / 2u;
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_FOCUS_LOST) &&
                is_presentation_window(event.window.windowID)) {
                // The release may never come.
                if (touch_button_held >= 0) release_touch_button();
                release_touch_second();
                release_touch_latch();
                chat_press = {};
                const int index =
                    presentation_window_focus_index(event.window.windowID);
                if (index >= 0)
                    presentation_window_focused[index] = false;
                if (mph_prime_unified_window_focus)
                    focus_release_pending = true;
                else {
                    release_relative_mouse();
                    clear_tab_turbo();
                }
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_FOCUS_GAINED) &&
                is_presentation_window(event.window.windowID)) {
                const int index =
                    presentation_window_focus_index(event.window.windowID);
                if (index >= 0)
                    presentation_window_focused[index] = true;
                focus_release_pending = false;
            }
            // NDS_DEBUG_KEYEV=1: trace every polled keyboard event to stderr.
            // Exists because an injected key that vanishes between
            // SDL_PushEvent (debug pump, counted) and this loop is otherwise
            // undiagnosable -- the 2026-08-31 A/B session lost an evening leg
            // to exactly that.
            static const bool debug_keyev = [] {
                const char* v = std::getenv("NDS_DEBUG_KEYEV");
                return v && v[0] == '1';
            }();
            if (debug_keyev &&
                (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP)) {
                std::fprintf(stderr, "[keyev] type=%u scancode=%d repeat=%d\n",
                             (unsigned)event.type,
                             (int)sdl_event_scancode(event),
                             (int)event.key.repeat);
            }
            // Alt+Enter toggles fullscreen on the primary window, whatever
            // the game is doing; the key never reaches it.
            if ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) &&
                sdl_event_alt(event)) {
                const SDL_Scancode alt_key = sdl_event_scancode(event);
                if (alt_key == SDL_SCANCODE_RETURN ||
                    alt_key == SDL_SCANCODE_KP_ENTER) {
#if defined(__ANDROID__)
                    // Always fullscreen there; the key is still swallowed.
                    continue;
#endif
                    if (event.type == SDL_KEYDOWN && !event.key.repeat &&
                        presentation.windows[0]) {
                        SDL_Window* window = presentation.windows[0];
                        const auto window_flags = SDL_GetWindowFlags(window);
#if defined(NDS_HAVE_SDL3)
                        const bool is_fullscreen =
                            (window_flags & SDL_WINDOW_FULLSCREEN) != 0;
#else
                        const bool is_fullscreen =
                            (window_flags & (SDL_WINDOW_FULLSCREEN |
                                             SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0;
#endif
                        const NdsFullscreenMode mode =
                            is_fullscreen ? NdsFullscreenMode::Off
                                          : last_fullscreen_mode;
                        if (set_window_fullscreen(window, mode)) {
                            // Remembered across launches, like the size.
                            options.fullscreen = mode;
                            persist_fullscreen(options);
                        }
                    }
                    continue;
                }
            }
            // A keyboard row of the Options pages waits for its key: the
            // next key press binds it (Esc cancels) and goes nowhere else;
            // a pad button cancels, and reaches the game as usual.
            if (runtime_menu_state.key_capture >= 0) {
                if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                    const SDL_Scancode scancode = sdl_event_scancode(event);
                    const int button = runtime_menu_state.key_capture;
                    if (scancode == SDL_SCANCODE_ESCAPE) {
                        runtime_menu_state.key_capture = -1;
                    } else if (runtime_menu_bind_key(options, button,
                                                     static_cast<int>(scancode))) {
                        runtime_menu_state.key_capture = -1;
                        // A held key may have changed buttons: let go of all.
                        keyboard_pressed = 0;
                        publish_keys();
                        runtime_menu_save(&runtime_menu_state);
                    }
                    continue;
                }
                if (event.type == SDL_KEYDOWN) continue;  // repeats
                if (event.type == SDL_CONTROLLERBUTTONDOWN)
                    runtime_menu_state.key_capture = -1;
            }
#if defined(__SWITCH__)
            // The button that closed the keyboard is not a press of its own.
            if (event.type == SDL_CONTROLLERBUTTONDOWN &&
                SDL_GetPerformanceCounter() < chat_pad_ignored_until)
                continue;
#endif
            // The chat's pending press: its repeats go nowhere, its release
            // before the hold opens the chat input here.
            if (bool up = false;
                chat_press.kind != ChatPress::None &&
                chat_press_event(event, &up)) {
                if (up) {
                    const bool tap = !chat_press.held;
                    chat_press = {};
                    if (tap && !chat_input.open) open_chat();
                }
                continue;
            }
            // The title's own text entry is up (its line shows in the chat
            // panel): Start sends from it.
            const bool game_entry =
                !chat_input.open && nds_chat_overlay_input().open;
            const bool start_key =
                event.type == SDL_KEYDOWN && !event.key.repeat &&
                (nds_binding_mask(options.keyboard_bindings,
                                  sdl_event_scancode(event)) &
                 kChatStartMask);
            const bool start_pad =
                event.type == SDL_CONTROLLERBUTTONDOWN &&
                (gamepad_button_mask(options,
                                     static_cast<SDL_GameControllerButton>(
                                         sdl_controller_button(event))) &
                 kChatStartMask);
            if (chat_input.open) {
                if (touch_button_at(event) == nds_touch_button_send()) {
                    send_chat();
                    continue;
                }
                if (chat_event(event)) continue;
            } else if ((start_key || start_pad) && game_entry) {
                nds_netplay_chat_game_keyboard_start();
                continue;
            } else if ((start_key || start_pad) &&
                       nds_netplay_chat_reachable()) {
                if (start_key)
                    begin_chat_press(ChatPress::Key,
                                     int(sdl_event_scancode(event)));
                else
                    begin_chat_press(ChatPress::Pad,
                                     int(sdl_controller_button(event)));
                continue;
            } else if (const int button = touch_button_at(event);
                       button >= 0) {
                if (button == nds_touch_button_chat()) {
                    begin_chat_press(ChatPress::Touch, 0);
                } else if (button == nds_touch_button_send()) {
                    // The title's text entry is up: it sends, as Start does.
                    nds_netplay_chat_game_keyboard_start();
                } else if (const NdsTouchButtonSpec* spec =
                               nds_touch_button_spec(button)) {
                    const bool right =
                        event.button.button == SDL_BUTTON_RIGHT;
                    // A sprite's tap waits for the release.
                    if (!nds_touch_button_is_sprite(button))
                        tap_touch_button(button, right);
                    else if (button != touch_button_latched)
                        release_touch_latch();
                    release_touch_button();
                    touch_button_held = button;
                    touch_button_right = right;
                    touch_button_pressed =
                        right ? spec->right_keys
                              : (spec->latch ? 0 : spec->keys);
                    publish_keys();
                }
                continue;
            } else if (touch_button_held >= 0 &&
                       event.type == SDL_MOUSEBUTTONUP &&
                       event.button.button ==
                           (touch_button_right ? SDL_BUTTON_RIGHT
                                               : SDL_BUTTON_LEFT)) {
                // The press on a button ends: so does its keys' hold, and
                // the release goes nowhere else, like the press.
                const int button = touch_button_held;
                const bool right = touch_button_right;
                const bool tapped = !touch_button_dragging &&
                                    nds_touch_button_is_sprite(button);
                release_touch_button();
                if (tapped) tap_touch_button(button, right);
                continue;
            } else if (touch_button_held >= 0 && !touch_button_right &&
                       event.type == SDL_MOUSEMOTION &&
                       event.motion.windowID == presentation.window_ids[0] &&
                       nds_touch_button_is_sprite(touch_button_held)) {
                // Off the button with the press still down: it is dragged,
                // and its keys go.
                float x = 0.0f, y = 0.0f;
                if (touch_button_point(true, &x, &y)) {
                    touch_button_drag_x = x;
                    touch_button_drag_y = y;
                    const int width = touch_button_width();
                    if (!touch_button_dragging &&
                        !nds_touch_button_contains(
                            touch_button_held, width,
                            touch_button_frame(presentation, width), x, y)) {
                        touch_button_dragging = true;
                        touch_button_drag_at = SDL_GetPerformanceCounter();
                        touch_button_pressed = 0;
                        publish_keys();
                    }
                }
                continue;
            }
            if (event.type == SDL_KEYDOWN && !event.key.repeat) {
                const SDL_Scancode scancode = sdl_event_scancode(event);
                if (scancode == SDL_SCANCODE_PRINTSCREEN) {
                    take_screenshot();
                    continue;
                }
                NdsSavestateSlotCommand state_command{};
                const unsigned function_key = savestate_function_key(scancode);
                const bool state_shortcut = nds_savestate_slot_shortcut(
                    function_key, sdl_event_shift(event), false,
                    &state_command);
                if (state_shortcut) {
                    // A load of a slot that has a state asks first.
                    bool ask = false;
                    if (state_command.action == NdsSavestateSlotAction::Load) {
                        finish_pending_save(true);
                        ask = nds_savestate_slot_metadata(
                                  options.savestate_directory,
                                  state_command.slot).exists &&
                              nds_close_prompt_begin_load(state_command.slot);
                    }
                    if (ask)
                        release_held_input();
                    else
                        run_state_command(state_command);
                } else if (scancode == SDL_SCANCODE_ESCAPE &&
                           (relative_mouse.captured() ||
                            virtual_stylus_active())) {
                    release_relative_mouse();
                } else if (process_virtual_stylus_key(scancode, true)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (presentation.single &&
                           binding_matches_key(screen_toggle_binding,
                                               scancode)) {
                    screen_toggled = !screen_toggled;
                    std::fprintf(stderr, "[display] showing the %s screen\n",
                                 screen_toggled ? "other" : "main");
                } else if (process_mph_prime_key(
                               scancode, true, false)) {
                    // Consumed by the MPH-specific keyboard/mouse layer.
                } else if (static_cast<int>(scancode) ==
                           options.fast_forward_key) {
                    if (nds_title_turbo_toggle())
                        turbo_key_toggled = !turbo_key_toggled;
                    else
                        turbo_pressed = true;
                } else if (mph_prime_active()) {
                    // Prime Controls replaces the normal keyboard keypad map;
                    // unbound keys must not leak through as DS buttons.
                } else if (const uint16_t bit = nds_binding_mask(options.keyboard_bindings, scancode)) {
                    ++host_key_presses;
                    keyboard_pressed |= bit;
                    publish_keys();
                } else if (scancode == SDL_SCANCODE_M) {
                    // Marks the moment in an NDS_GX_CMD_TRACE (smooth_3d
                    // debugging); nothing without one.
                    nds_gpu3d_mark_interp();
                }
            }
            if (event.type == SDL_KEYUP && !event.key.repeat) {
                const SDL_Scancode scancode = sdl_event_scancode(event);
                if (process_virtual_stylus_key(scancode, false)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (process_mph_prime_key(
                        scancode, false, false)) {
                    // Consumed by the MPH-specific keyboard/mouse layer.
                } else if (static_cast<int>(scancode) ==
                           options.fast_forward_key) {
                    turbo_pressed = false;
                } else if (mph_prime_active()) {
                    // See keydown path: ignore generic keyboard bindings
                    // while the Prime Controls capture owns the keyboard.
                } else if (const uint16_t bit = nds_binding_mask(options.keyboard_bindings, scancode)) {
                    keyboard_pressed &= static_cast<uint16_t>(~bit);
                    publish_keys();
                }
            }
            if (event.type == SDL_CONTROLLERDEVICEADDED && !controller) {
                controller =
                    SDL_GameControllerOpen(sdl_controller_device_id(event));
                if (controller) {
                    controller_id = sdl_controller_id(controller);
                    std::fprintf(stderr,
                                 "[sdl] Player 1 controller: %s\n",
                                 SDL_GameControllerName(controller));
                }
            }
            if (event.type == SDL_CONTROLLERDEVICEREMOVED &&
                controller && sdl_controller_device_id(event) == controller_id) {
                SDL_GameControllerClose(controller);
                controller = nullptr;
                controller_id = -1;
                controller_pressed = 0;
                camera_stick_pressed = 0;
                // Pad-held Prime actions must not survive the device; the
                // keyboard/mouse can re-press theirs on the next event.
                clear_mph_prime_controls();
                clear_virtual_stylus();
                publish_keys();
            }
            if (event.type == SDL_CONTROLLERBUTTONDOWN) {
                const auto button = static_cast<SDL_GameControllerButton>(
                    sdl_controller_button(event));
                if (process_virtual_stylus_pad(MphPadInputKind::Button,
                                               button, true)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (process_mph_prime_pad(MphPadInputKind::Button, button,
                                          true)) {
                    // Consumed by Prime Controls.
                } else if (presentation.single &&
                           button == SDL_CONTROLLER_BUTTON_RIGHTSTICK &&
                           !gamepad_button_mask(options, button)) {
                    // R3 swaps the screens, as the keyboard's toggle does,
                    // unless a custom binding gives it a DS button.
                    screen_toggled = !screen_toggled;
                    std::fprintf(stderr, "[display] showing the %s screen\n",
                                 screen_toggled ? "other" : "main");
                } else if (button == SDL_CONTROLLER_BUTTON_LEFTSTICK &&
                           !gamepad_button_mask(options, button)) {
                    // L3, as Print Screen, under the same condition.
                    take_screenshot();
                } else if (const uint16_t bit =
                        gamepad_button_mask(options, button)) {
                    controller_pressed |= bit;
                    publish_keys();
                }
            }
            if (event.type == SDL_CONTROLLERBUTTONUP) {
                const auto button = static_cast<SDL_GameControllerButton>(
                    sdl_controller_button(event));
                if (process_virtual_stylus_pad(MphPadInputKind::Button,
                                               button, false)) {
                    // Consumed by the generic lower-screen pointer helper.
                } else if (process_mph_prime_pad(MphPadInputKind::Button, button,
                                          false)) {
                    // Consumed by Prime Controls.
                } else if (const uint16_t bit =
                        gamepad_button_mask(options, button)) {
                    controller_pressed &= static_cast<uint16_t>(~bit);
                    publish_keys();
                }
            }
            // Wheel up/down is the title's if it takes it, else it raises/lowers
            // its zoom value (title_settings.h).
            if (event.type == SDL_MOUSEWHEEL) {
                // Scroll up lowers the value (zooms in), down raises it.
                const float wheel = static_cast<float>(event.wheel.y) *
                    (event.wheel.direction == 1 ? -1.0f : 1.0f);
                // 50 units (5%) per notch, smaller for a hi-res wheel's fractions.
                int delta = static_cast<int>(std::lround(-wheel * 50.0f));
                if (delta == 0 && wheel != 0.0f) delta = wheel > 0.0f ? -1 : 1;
                if (!nds_title_wheel(wheel) && nds_title_zoom_add(delta))
                    runtime_menu_save(&runtime_menu_state);
            }
            if ((event.type == SDL_MOUSEBUTTONDOWN ||
                 event.type == SDL_MOUSEBUTTONUP) &&
                event.button.button == SDL_BUTTON_RIGHT) {
                right_mouse_button_held = event.type == SDL_MOUSEBUTTONDOWN;
                publish_right_mouse();
            }
#if defined(NDS_HAVE_SDL3)
            // Two fingers: held, they are the right mouse button (instant
            // text, advance, cancel a choice, as in the title's hooks), and
            // pinching them changes the title's zoom (title_settings.h):
            // spreading them zooms in. Mouse- and pen-made touches are not
            // fingers.
            if ((event.type == SDL_EVENT_FINGER_DOWN ||
                 event.type == SDL_EVENT_FINGER_UP ||
                 event.type == SDL_EVENT_FINGER_CANCELED ||
                 event.type == SDL_EVENT_FINGER_MOTION) &&
                event.tfinger.touchID != SDL_MOUSE_TOUCHID &&
                event.tfinger.touchID != SDL_PEN_TOUCHID) {
                float finger_x = event.tfinger.x;
                float finger_y = event.tfinger.y;
                if (SDL_Window* window =
                        SDL_GetWindowFromID(event.tfinger.windowID)) {
                    int w = 0, h = 0;
                    SDL_GetWindowSize(window, &w, &h);
                    finger_x *= static_cast<float>(w);
                    finger_y *= static_cast<float>(h);
                }
                auto finger = std::find_if(
                    touch_fingers.begin(), touch_fingers.end(),
                    [&](const TouchFinger& f) {
                        return f.touch == event.tfinger.touchID &&
                               f.id == event.tfinger.fingerID;
                    });
                auto spread = [&]() {
                    return std::hypot(touch_fingers[0].x - touch_fingers[1].x,
                                      touch_fingers[0].y - touch_fingers[1].y);
                };
                // A second finger landing on another button with keys while
                // the first holds one adds that button's keys, until it
                // lifts; it is not a two-finger tap or pinch.
                int second_button = -1;
                if (event.type == SDL_EVENT_FINGER_DOWN &&
                    finger == touch_fingers.end() &&
                    touch_fingers.size() == 1 && touch_button_held >= 0 &&
                    touch_button_second < 0) {
                    SDL_Event probe{};
                    probe.type = SDL_MOUSEBUTTONDOWN;
                    probe.button.button = SDL_BUTTON_LEFT;
                    probe.button.windowID = event.tfinger.windowID;
                    probe.button.x = finger_x;
                    probe.button.y = finger_y;
                    convert_mouse_event_to_logical_coordinates(probe,
                                                               presentation);
                    const int hit = touch_button_at(probe);
                    const NdsTouchButtonSpec* spec =
                        nds_touch_button_spec(hit);
                    if (hit != touch_button_held && spec && spec->keys &&
                        !spec->latch)
                        second_button = hit;
                }
                const bool second_finger =
                    touch_button_second >= 0 &&
                    uint64_t(event.tfinger.touchID) ==
                        touch_button_second_touch &&
                    uint64_t(event.tfinger.fingerID) ==
                        touch_button_second_finger;
                if (second_button >= 0) {
                    touch_button_second = second_button;
                    touch_button_second_touch = uint64_t(event.tfinger.touchID);
                    touch_button_second_finger =
                        uint64_t(event.tfinger.fingerID);
                    touch_button_second_pressed =
                        nds_touch_button_spec(second_button)->keys;
                    publish_keys();
                } else if (second_finger) {
                    if (event.type == SDL_EVENT_FINGER_UP ||
                        event.type == SDL_EVENT_FINGER_CANCELED)
                        release_touch_second();
                } else if (event.type == SDL_EVENT_FINGER_DOWN &&
                    finger == touch_fingers.end() &&
                    touch_fingers.size() < 2) {
                    touch_fingers.push_back({event.tfinger.touchID,
                                             event.tfinger.fingerID,
                                             finger_x, finger_y});
                    if (touch_fingers.size() == 2) {
                        // The first finger's emulated mouse touch is not a
                        // stylus press any more.
                        if (mouse_down) {
                            mouse_down = false;
                            touch_release_pending = false;
                            nds_set_touch(0, 0, false);
                        }
                        touch_right_held = true;
                        touch_right_release_pending = false;
                        touch_right_since = SDL_GetTicks();
                        publish_right_mouse();
                        pinch_start_spread = spread();
                        pinch_start_zoom = nds_title_zoom_value();
                        pinch_changed_zoom = false;
                    }
                } else if (event.type == SDL_EVENT_FINGER_MOTION &&
                           finger != touch_fingers.end()) {
                    finger->x = finger_x;
                    finger->y = finger_y;
                    const int current = nds_title_zoom_value();
                    if (touch_fingers.size() == 2 && pinch_start_zoom > 0 &&
                        pinch_start_spread > 1.0f && current > 0) {
                        const float now_spread = std::max(spread(), 1.0f);
                        // The distance scales as the fingers' spread
                        // shrinks: halving it doubles the distance.
                        const long target = std::lround(
                            static_cast<double>(pinch_start_zoom) *
                            pinch_start_spread / now_spread);
                        if (nds_title_zoom_add(
                                static_cast<int>(target - current)))
                            pinch_changed_zoom = true;
                    }
                } else if ((event.type == SDL_EVENT_FINGER_UP ||
                            event.type == SDL_EVENT_FINGER_CANCELED) &&
                           finger != touch_fingers.end()) {
                    const bool was_pair = touch_fingers.size() == 2;
                    touch_fingers.erase(finger);
                    if (was_pair) {
                        if (pinch_changed_zoom)
                            runtime_menu_save(&runtime_menu_state);
                        pinch_changed_zoom = false;
                        pinch_start_zoom = -1;
                        touch_right_release_pending = true;
                    }
                }
            }
#endif
            const bool primary_left_down =
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == presentation.window_ids[0];
            const bool bottom_left_down =
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                presentation.separate &&
                event.button.windowID == presentation.window_ids[1];
            const bool relative_left_down =
                primary_left_down ||
                (bottom_left_down && mph_prime_unified_window_focus);
            const NdsStackedRelativeMouseRoute stacked_left_route =
                primary_left_down && !presentation.separate &&
                        !presentation.single
                    ? nds_route_stacked_relative_mouse_button(
                        options.relative_mouse_touch,
                        relative_mouse.captured(), stacked_top_screen,
                        stacked_bottom_touch, event.button.x, event.button.y)
                    : NdsStackedRelativeMouseRoute::None;
            bool virtual_stylus_mouse_consumed = false;
            if (event.type == SDL_MOUSEBUTTONDOWN &&
                is_presentation_window(event.button.windowID)) {
                if (process_virtual_stylus_mouse_hold(
                        event.button.button, true)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (process_virtual_stylus_mouse_tap(
                               event.button.button, true)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (event.button.button == SDL_BUTTON_LEFT &&
                           virtual_stylus_active()) {
                    virtual_stylus_tap_held = true;
                    virtual_stylus_mouse_consumed = true;
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                relative_left_down && options.relative_mouse_touch &&
                (presentation.separate ||
                 stacked_left_route ==
                     NdsStackedRelativeMouseRoute::AcquireRelative ||
                 stacked_left_route ==
                     NdsStackedRelativeMouseRoute::CapturedButton)) {
                if (!relative_mouse.captured()) {
                    // The acquisition click only captures; the next click is
                    // the first guest fire press, avoiding an accidental shot.
                    capture_relative_mouse();
                } else if (process_mph_prime_mouse(
                               event.button.button, true, false)) {
                    // Consumed by Prime Controls.
                } else if (options.relative_mouse_fire_mask != 0) {
                    mouse_pressed |= options.relative_mouse_fire_mask;
                    publish_keys();
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button != SDL_BUTTON_LEFT &&
                (event.button.windowID == presentation.window_ids[0] ||
                 (mph_prime_unified_window_focus &&
                  is_presentation_window(event.button.windowID))) &&
                process_mph_prime_mouse(event.button.button, true, false)) {
                // Consumed by Prime Controls.
            }
            if (event.type == SDL_MOUSEBUTTONUP &&
                is_presentation_window(event.button.windowID)) {
                if (process_virtual_stylus_mouse_hold(
                        event.button.button, false)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (process_virtual_stylus_mouse_tap(
                               event.button.button, false)) {
                    virtual_stylus_mouse_consumed = true;
                } else if (event.button.button == SDL_BUTTON_LEFT &&
                           virtual_stylus_tap_held) {
                    virtual_stylus_tap_held = false;
                    virtual_stylus_mouse_consumed = true;
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONUP &&
                (event.button.windowID == presentation.window_ids[0] ||
                 (mph_prime_unified_window_focus &&
                  is_presentation_window(event.button.windowID))) &&
                relative_mouse.captured()) {
                if (process_mph_prime_mouse(
                        event.button.button, false, false)) {
                    // Consumed by Prime Controls.
                } else if (event.button.button == SDL_BUTTON_LEFT &&
                           mouse_pressed != 0) {
                    mouse_pressed &= static_cast<uint16_t>(
                        ~options.relative_mouse_fire_mask);
                    publish_keys();
                }
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONDOWN &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == presentation.window_ids[1] &&
                !(mph_prime_unified_window_focus &&
                  relative_mouse.captured()) &&
                (presentation.separate || presentation.single
                    ? (!presentation.single || presentation.dual ||
                       presentation.shown_screen == 1 ||
                       presentation.inset_percent > 0) &&
                          ((event.button.x >= bottom_content_left &&
                            event.button.x <
                                bottom_content_left + kScreenWidth &&
                            event.button.y >= 0 &&
                            event.button.y < kScreenHeight) ||
                           (g_wide_touch_hit.valid &&
                            (nds_title_touch_stick() ||
                             nds_title_touch_outside())))
                    : stacked_left_route ==
                          NdsStackedRelativeMouseRoute::Touchscreen)) {
                // A latch button's pick: the touch becomes the keys its
                // spec gives for the point, held with the latch's for a
                // few frames, and the guest sees no touch.
                const NdsTouchButtonSpec* latch_spec =
                    touch_button_latched >= 0 && touch_button_latch_frames < 0
                        ? nds_touch_button_spec(touch_button_latched)
                        : nullptr;
                uint16_t pick_x = 0, pick_y = 0;
                const uint16_t pick_keys =
                    latch_spec && latch_spec->touch_keys &&
                            touch_point_from_mouse(
                                event.button.x, event.button.y,
                                options.screen_layout, bottom_logical_width,
                                &pick_x, &pick_y)
                        ? latch_spec->touch_keys(pick_x, pick_y)
                        : 0;
                if (pick_keys) {
                    touch_button_latched_pressed |= pick_keys;
                    touch_button_latch_frames = 6;
                    publish_keys();
                    continue;
                }
                mouse_down = true;
                ++host_touch_presses;
                // A press on the shrunken UI where the title asks for it
                // (a scaled button over a screen read 1:1): the UI's tap,
                // mapped through the scale, not the stick's.
                g_touch_press_on_ui =
                    nds_title_touch_ui_hit() &&
                    (g_wide_touch_hit.valid
                         ? touch_ui_layer_hit(g_wide_touch_hit.x,
                                              g_wide_touch_hit.y)
                         : touch_ui_layer_hit(
                               event.button.x - bottom_content_left,
                               event.button.y -
                                   (options.screen_layout ==
                                                NdsScreenLayout::Separate ||
                                            options.screen_layout ==
                                                NdsScreenLayout::Single
                                        ? 0.0f
                                        : float(kScreenHeight))));
                // A stick pressed on a widened view: a press beside the
                // native screen lands inside it, far enough from its edges
                // (and below the title's corner buttons) to be dragged any
                // way, and the drag follows by the same offset.
                touch_stick = g_wide_touch_hit.valid &&
                              nds_title_touch_stick() && !g_touch_press_on_ui;
                if (touch_stick) {
                    constexpr float kStickMargin = 48.0f;
                    const float nx = g_wide_touch_hit.x;
                    const float ny = g_wide_touch_hit.y;
                    touch_stick_press_x = nx;
                    touch_stick_press_y = ny;
                    touch_stick_guest_x = nx;
                    touch_stick_guest_y = ny;
                    if (nx < 0.0f || nx >= kScreenWidth || ny < 0.0f ||
                        ny >= kScreenHeight) {
                        touch_stick_guest_x = std::clamp(
                            nx, kStickMargin, kScreenWidth - kStickMargin);
                        touch_stick_guest_y = std::clamp(
                            ny, kStickMargin, kScreenHeight - kStickMargin);
                    }
                    touch_stick_x = touch_stick_guest_x;
                    touch_stick_y = touch_stick_guest_y;
                    event.button.x = bottom_content_left + touch_stick_x;
                    event.button.y = touch_stick_y;
                }
                nds_title_set_touch_stick_points(
                    touch_stick, static_cast<int>(std::floor(touch_stick_press_x)),
                    static_cast<int>(std::floor(touch_stick_press_y)),
                    static_cast<int>(std::floor(touch_stick_press_x)),
                    static_cast<int>(std::floor(touch_stick_press_y)));
                touch_outside = !touch_stick && !g_touch_press_on_ui &&
                                pointer_outside_ui(event.button.x,
                                                   event.button.y);
                last_touch_event_x = event.button.x;
                last_touch_event_y = event.button.y;
                touch_release_pending = false;
                touch_frames_held = 0;
                if (touch_outside)
                    nds_set_touch(kTouchOutsideX, kTouchOutsideY, true);
                else
                    set_touch_from_mouse(event.button.x, event.button.y, true,
                                         options.screen_layout,
                                         bottom_logical_width);
            }
            if (!virtual_stylus_mouse_consumed &&
                event.type == SDL_MOUSEBUTTONUP &&
                event.button.button == SDL_BUTTON_LEFT &&
                event.button.windowID == presentation.window_ids[1] &&
                mouse_down) {
                mouse_down = false;
                touch_stick = false;
                touch_outside = false;
                g_touch_press_on_ui = false;
                if (touch_button_latched >= 0 && touch_button_latch_frames < 0)
                    touch_button_latch_frames = 6;
                // A host click can begin and end while the emulation thread is
                // rendering one slow frame. Keep such a click asserted long
                // enough for the ARM7 touchscreen polling path to observe it.
                if (touch_frames_held < 2)
                    touch_release_pending = true;
                else
                    set_touch_from_mouse(event.button.x, event.button.y, false,
                                         options.screen_layout,
                                         bottom_logical_width);
            }
            if (event.type == SDL_MOUSEMOTION && mouse_down &&
                event.motion.windowID == presentation.window_ids[1]) {
                if (touch_stick) {
                    // The drag from the guest's press, the way the pointer
                    // went from its own, shortened only as far as it must
                    // to stay on the screen: never released by the drag,
                    // whichever side of the screen's edge it starts or ends.
                    // Over an inset it goes on; off the view it stays.
                    const TopLogicalHit& hit = g_wide_touch_drag_hit;
                    if (hit.valid) {
                        const float vx = hit.x - touch_stick_press_x;
                        const float vy = hit.y - touch_stick_press_y;
                        float s = 1.0f;
                        auto fit = [&s](float from, float v, float limit) {
                            if (v > 0.0f && from + v * s > limit)
                                s = (limit - from) / v;
                            else if (v < 0.0f && from + v * s < 0.0f)
                                s = -from / v;
                        };
                        fit(touch_stick_guest_x, vx, kScreenWidth - 1.0f);
                        fit(touch_stick_guest_y, vy, kScreenHeight - 1.0f);
                        s = std::max(s, 0.0f);
                        touch_stick_x = std::clamp(
                            touch_stick_guest_x + vx * s, 0.0f,
                            kScreenWidth - 1.0f);
                        touch_stick_y = std::clamp(
                            touch_stick_guest_y + vy * s, 0.0f,
                            kScreenHeight - 1.0f);
                        nds_title_set_touch_stick_points(
                            true,
                            static_cast<int>(std::floor(touch_stick_press_x)),
                            static_cast<int>(std::floor(touch_stick_press_y)),
                            static_cast<int>(std::floor(hit.x)),
                            static_cast<int>(std::floor(hit.y)));
                    }
                    last_touch_event_x = bottom_content_left + touch_stick_x;
                    last_touch_event_y = touch_stick_y;
                    set_touch_from_mouse(
                        bottom_content_left + touch_stick_x, touch_stick_y,
                        true, options.screen_layout, bottom_logical_width);
                } else if (touch_outside &&
                           pointer_outside_ui(event.motion.x,
                                              event.motion.y)) {
                    // Still outside the UI: the pen stays where it is.
                } else {
                    touch_outside = false;
                    set_touch_from_mouse(event.motion.x, event.motion.y, true,
                                         options.screen_layout,
                                         bottom_logical_width);
                }
            }
            // The pointer over the touchscreen with no button held, for
            // titles that highlight the menu entry under it.
            if (event.type == SDL_MOUSEMOTION ||
                event.type == SDL_MOUSEBUTTONDOWN ||
                event.type == SDL_MOUSEBUTTONUP) {
                const bool motion = event.type == SDL_MOUSEMOTION;
                const uint32_t window = motion ? event.motion.windowID
                                               : event.button.windowID;
                const bool touchscreen_shown =
                    !presentation.single || presentation.dual ||
                    presentation.shown_screen == 1 ||
                    presentation.inset_percent > 0;
                const bool hovering =
                    window == presentation.window_ids[1] &&
                    touchscreen_shown && !mouse_down &&
                    !touch_release_pending && !relative_mouse.captured() &&
                    !virtual_stylus_active() &&
                    (motion ? event.motion.state == 0
                            : event.type == SDL_MOUSEBUTTONUP &&
                                  SDL_GetMouseState(nullptr, nullptr) == 0);
                set_hover_from_mouse(
                    motion ? event.motion.x : event.button.x,
                    motion ? event.motion.y : event.button.y, hovering,
                    options.screen_layout, bottom_logical_width);
            }
            // The pointer over the top screen, which the guest never polls
            // as a touchscreen: titles read it to make the top screen
            // hoverable and clickable. Single layout shows it only when it
            // is the shown screen and not forced stacked with the other.
            if (event.type == SDL_MOUSEMOTION ||
                event.type == SDL_MOUSEBUTTONDOWN ||
                event.type == SDL_MOUSEBUTTONUP) {
                const bool motion = event.type == SDL_MOUSEMOTION;
                const uint32_t window = motion ? event.motion.windowID
                                               : event.button.windowID;
                const bool top_shown =
                    window == presentation.window_ids[0] &&
                    g_top_logical_hit.valid && !mouse_down &&
                    !relative_mouse.captured() && !virtual_stylus_active() &&
                    (!presentation.single ||
                     (!presentation.stacked &&
                      (presentation.shown_screen == 0 ||
                       presentation.inset_percent > 0)));
                int top_x = 0, top_y = 0;
                // The top LCD shown as the main screen: its content is the
                // view, which can be wider than the image.
                const int top_content_w =
                    presentation.single && presentation.shown_screen == 0
                        ? std::max(presentation.screen_widths[0],
                                   presentation.main_view_width)
                        : presentation.screen_widths[0];
                const int top_left =
                    (top_content_w - kScreenWidth) / 2 +
                    (presentation.separate || presentation.single
                         ? 0 : top_content_left);
                const bool over = top_shown &&
                    top_screen_point(g_top_logical_hit.x,
                                     g_top_logical_hit.y, top_left,
                                     &top_x, &top_y);
                nds_title_set_top_pointer(top_x, top_y, over);
                if (over && event.type == SDL_MOUSEBUTTONDOWN &&
                    event.button.button == SDL_BUTTON_LEFT)
                    nds_title_note_top_click(top_x, top_y);
                // A drag that starts on the top screen follows the pointer
                // until the release, also off the screen (the window keeps
                // the mouse while the button is held). It never touches the
                // touchscreen: the press was not on it.
                if (over && event.type == SDL_MOUSEBUTTONDOWN &&
                    event.button.button == SDL_BUTTON_LEFT) {
                    g_top_dragging = true;
                    nds_title_set_top_drag(top_x, top_y, true);
                } else if (g_top_dragging &&
                           ((event.type == SDL_MOUSEBUTTONUP &&
                             event.button.button == SDL_BUTTON_LEFT) ||
                            (motion &&
                             !(event.motion.state & SDL_BUTTON_LMASK)))) {
                    g_top_dragging = false;
                    nds_title_set_top_drag(0, 0, false);
                } else if (g_top_dragging && motion &&
                           window == presentation.window_ids[0]) {
                    nds_title_set_top_drag(
                        static_cast<int>(std::floor(g_top_logical_hit.x)) -
                            top_left,
                        static_cast<int>(std::floor(g_top_logical_hit.y)),
                        true);
                }
            }
            if (event.type == SDL_MOUSEMOTION &&
                virtual_stylus_active() &&
                (event.motion.windowID == presentation.window_ids[0] ||
                 is_presentation_window(event.motion.windowID) ||
                 event.motion.windowID == 0)) {
                virtual_stylus_move_x +=
                    static_cast<float>(event.motion.xrel) *
                    options.virtual_stylus.sensitivity * 0.01f;
                virtual_stylus_move_y +=
                    static_cast<float>(event.motion.yrel) *
                    options.virtual_stylus.sensitivity * 0.01f;
            } else if (event.type == SDL_MOUSEMOTION &&
                relative_mouse.captured() &&
                (event.motion.windowID == presentation.window_ids[0] ||
                 (mph_prime_unified_window_focus &&
                  is_presentation_window(event.motion.windowID)) ||
                 event.motion.windowID == 0)) {
                const bool prime_virtual_stylus = mph_prime_active() &&
                    mph_prime_held[static_cast<size_t>(
                        MphPrimeAction::VirtualStylus)];
                if (prime_virtual_stylus) {
                    mph_virtual_x +=
                        static_cast<float>(event.motion.xrel) *
                        options.mph_virtual_stylus_sensitivity * 0.01f;
                    mph_virtual_y +=
                        static_cast<float>(event.motion.yrel) *
                        (256.0f / 192.0f) *
                        options.mph_virtual_stylus_sensitivity * 0.01f;
                    mph_virtual_x = std::clamp(mph_virtual_x, 0.0f, 255.0f);
                    mph_virtual_y = std::clamp(mph_virtual_y, 0.0f, 191.0f);
                } else if (options.relative_mouse_direct_aim) {
                    relative_delta_x += event.motion.xrel;
                    relative_delta_y += event.motion.yrel;
                } else if (relative_mouse.move(event.motion.xrel,
                                               event.motion.yrel)) {
                    nds_set_touch(relative_mouse.x(), relative_mouse.y(), true);
                }
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_MOUSE_LEAVE) &&
                mouse_down &&
                event.window.windowID == presentation.window_ids[1]) {
                mouse_down = false;
                if (touch_frames_held < 2)
                    touch_release_pending = true;
                else
                    nds_set_touch(0, 0, false);
            }
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_MOUSE_LEAVE) &&
                event.window.windowID == presentation.window_ids[1])
                nds_title_set_pointer_hover(0, 0, false);
            if (sdl_window_event_is(event, SDL_EVENT_WINDOW_MOUSE_LEAVE) &&
                event.window.windowID == presentation.window_ids[0])
                nds_title_set_top_pointer(0, 0, false);
        }
        if (touch_right_release_pending &&
            SDL_GetTicks() - touch_right_since >= kTouchRightMinHoldMs) {
            touch_right_release_pending = false;
            touch_right_held = false;
            publish_right_mouse();
        }
        if (focus_release_pending) {
            if (!any_presentation_window_focused()) {
                release_relative_mouse();
                clear_tab_turbo();
            }
            focus_release_pending = false;
        }

        // ── Gamepad dual-stick poll (once per shown frame) ───────────────
        mph_pad_frame_x = 0;
        mph_pad_frame_y = 0;
        if (!controller) nds_title_set_left_stick(0, 0, false);
        if (controller) {
            // Left stick -> D-pad, with hysteresis so a stick resting near
            // a threshold never flickers a direction.
            const float lx = SDL_GameControllerGetAxis(
                controller, SDL_CONTROLLER_AXIS_LEFTX) / 32767.0f;
            const float ly = SDL_GameControllerGetAxis(
                controller, SDL_CONTROLLER_AXIS_LEFTY) / 32767.0f;
            auto stick_dir = [&](float value, uint16_t bit, bool positive) {
                const float v = positive ? value : -value;
                const bool held = (stick_pressed & bit) != 0;
                const bool next = v > (held ? 0.35f : 0.5f);
                if (next != held) {
                    if (next) stick_pressed |= bit;
                    else stick_pressed &= static_cast<uint16_t>(~bit);
                    publish_keys();
                }
            };
            stick_dir(lx, 1u << 4, true);    // Right
            stick_dir(lx, 1u << 5, false);   // Left
            stick_dir(ly, 1u << 6, false);   // Up (SDL Y axis points down)
            stick_dir(ly, 1u << 7, true);    // Down
            // The raw left stick for title hooks, only while it is what holds
            // the D-pad: a drifting stick must not steer a D-pad press.
            constexpr uint16_t kDpadBits = 0xFu << 4;
            uint16_t stick_rows = 0;  // bound to the left stick's own axes
            if (options.custom_gamepad_bindings) {
                for (size_t row = 0; row < options.gamepad_bindings.size(); ++row) {
                    const int binding = options.gamepad_bindings[row];
                    if (binding >= 100 && binding <= 103)
                        stick_rows |= kNdsButtonMasks[row];
                }
            }
            const uint16_t other_pressed =
                keyboard_pressed | (controller_pressed & ~stick_rows) |
                mouse_pressed |
                mph_prime_pressed | touch_button_pressed |
                touch_button_latched_pressed | touch_button_second_pressed;
            nds_title_set_left_stick(
                SDL_GameControllerGetAxis(controller,
                                          SDL_CONTROLLER_AXIS_LEFTX),
                SDL_GameControllerGetAxis(controller,
                                          SDL_CONTROLLER_AXIS_LEFTY),
                (stick_pressed & kDpadBits) && !(other_pressed & kDpadBits));

            // Right stick left/right -> a title's camera turn keys, its
            // press -> both (nds_title_camera_stick), while the title asks;
            // the stick is the virtual stylus's while that is held (LT) and
            // Prime's aim.
            {
                uint16_t left_keys = 0, right_keys = 0;
                const bool camera = !virtual_stylus_active() &&
                                    !mph_prime_controls_available &&
                                    nds_title_camera_stick(&left_keys,
                                                           &right_keys);
                uint16_t pressed = 0;
                if (camera) {
                    const float rx = SDL_GameControllerGetAxis(
                        controller, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.0f;
                    const bool was_left = (camera_stick_pressed & left_keys) != 0;
                    const bool was_right = (camera_stick_pressed & right_keys) != 0;
                    if (rx < -(was_left ? 0.35f : 0.5f)) pressed |= left_keys;
                    if (rx > (was_right ? 0.35f : 0.5f)) pressed |= right_keys;
                }
                if (pressed != camera_stick_pressed) {
                    camera_stick_pressed = pressed;
                    publish_keys();
                }
            }

            // Right trigger held -> fast-forward, as Tab, unless the virtual
            // stylus (held: RT taps) or Prime has it.
            if (!virtual_stylus_uses_rt && !mph_prime_controls_available &&
                !virtual_stylus_active()) {
                const int rt = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
                const bool down = rt > (turbo_pad_down ? 6554 : 9830);
                if (nds_title_turbo_toggle()) {
                    if (down && !turbo_pad_down)
                        turbo_key_toggled = !turbo_key_toggled;
                    turbo_pad_pressed = false;
                } else {
                    turbo_pad_pressed = down;
                }
                turbo_pad_down = down;
            } else {
                turbo_pad_pressed = false;
                turbo_pad_down = false;
            }

            // Right stick up/down -> a title's zoom (title_settings.h): up
            // lowers the value, down raises it, at a speed that follows the
            // deflection (up to 15 units, 1.5%, a frame). The stick belongs to the
            // virtual stylus while it is held (LT) and to Prime's aim. The
            // settings are saved when the stick is released, and every half
            // second meanwhile.
            {
                float ry = 0.0f;
                if (!virtual_stylus_active() &&
                    !mph_prime_controls_available) {
                    ry = SDL_GameControllerGetAxis(
                        controller, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.0f;
                }
                constexpr float kZoomDeadzone = 0.25f;
                const float mag = std::fabs(ry);
                if (mag > kZoomDeadzone) {
                    const float curved =
                        (mag - kZoomDeadzone) / (1.0f - kZoomDeadzone);
                    // Stick up (negative Y) lowers the value (zooms in).
                    zoom_stick_rem += (ry < 0.0f ? -1.0f : 1.0f) * curved *
                                      15.0f;
                    const int delta = static_cast<int>(zoom_stick_rem);
                    zoom_stick_rem -= static_cast<float>(delta);
                    if (nds_title_zoom_add(delta)) zoom_save_pending = true;
                    if (zoom_save_pending && ++zoom_stick_frames >= 30) {
                        zoom_stick_frames = 0;
                        zoom_save_pending = false;
                        runtime_menu_save(&runtime_menu_state);
                    }
                } else {
                    zoom_stick_rem = 0.0f;
                    zoom_stick_frames = 0;
                    if (zoom_save_pending) {
                        zoom_save_pending = false;
                        runtime_menu_save(&runtime_menu_state);
                    }
                }
            }

            if (virtual_stylus_available) {
                const float rx = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.0f;
                const float ry = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.0f;
                const bool trigger_right = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 9830;
                const bool trigger_left = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 9830;
                if (trigger_left != virtual_stylus_pad_trigger_left_held) {
                    virtual_stylus_pad_trigger_left_held = trigger_left;
                    process_virtual_stylus_pad(MphPadInputKind::TriggerLeft,
                                              SDL_CONTROLLER_BUTTON_INVALID,
                                              trigger_left);
                }
                if (trigger_right != virtual_stylus_pad_trigger_right_held) {
                    virtual_stylus_pad_trigger_right_held = trigger_right;
                    process_virtual_stylus_pad(MphPadInputKind::TriggerRight,
                                              SDL_CONTROLLER_BUTTON_INVALID,
                                              trigger_right);
                }
                const float mag = std::sqrt(rx * rx + ry * ry);
                constexpr float kVirtualStylusDeadzone = 0.25f;
                if (virtual_stylus_active() && mag > kVirtualStylusDeadzone) {
                    const float curved =
                        (mag - kVirtualStylusDeadzone) /
                        (1.0f - kVirtualStylusDeadzone);
                    const float rate = curved * curved * 5.0f *
                        (options.virtual_stylus.pad_sensitivity / 100.0f) /
                        mag;
                    virtual_stylus_move_x += rx * rate;
                    virtual_stylus_move_y += ry * rate;
                }
            }

            if (mph_prime_controls_available) {
                // Right stick -> camera aim; triggers act as bindable
                // pseudo-buttons (defaults: RT shoot, LT scan-fire).
                const float rx = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTX) / 32767.0f;
                const float ry = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_RIGHTY) / 32767.0f;
                const bool trigger_right = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 9830;
                const bool trigger_left = SDL_GameControllerGetAxis(
                    controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 9830;
                if (trigger_right != mph_pad_trigger_right_held) {
                    mph_pad_trigger_right_held = trigger_right;
                    process_mph_prime_pad(MphPadInputKind::TriggerRight,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          trigger_right);
                }
                if (trigger_left != mph_pad_trigger_left_held) {
                    mph_pad_trigger_left_held = trigger_left;
                    process_mph_prime_pad(MphPadInputKind::TriggerLeft,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          trigger_left);
                }
                const float mag = std::sqrt(rx * rx + ry * ry);
                constexpr float kDeadzone = 0.25f;
                const bool aiming = mag > kDeadzone;
                if (aiming || trigger_right || trigger_left) {
                    mph_pad_idle_frames = 0;
                    if (!mph_prime_pad_engaged) {
                        mph_prime_pad_engaged = true;
                        std::fprintf(stderr,
                            "[sdl] MPH pad aim engaged (right stick / "
                            "triggers); idles out when released\n");
                    }
                } else if (mph_prime_pad_engaged &&
                           !relative_mouse.captured() &&
                           ++mph_pad_idle_frames > 45) {
                    mph_prime_pad_engaged = false;
                    nds_set_touch(0, 0, false);
                }
                if (aiming && mph_prime_pad_engaged) {
                    // Square-law response: fine aim near center, a full
                    // deflection turns at the built-in rate scaled by the
                    // pad sensitivity. Y keeps the mouse path's 150% scale
                    // and follows the same invert option.
                    const float curved =
                        (mag - kDeadzone) / (1.0f - kDeadzone);
                    const float rate = curved * curved * 5.0f *
                        (options.mph_pad_aim_sensitivity / 100.0f) / mag;
                    mph_pad_aim_rem_x += rx * rate;
                    mph_pad_aim_rem_y += ry * rate * 1.5f *
                        (options.relative_mouse_invert_y ? -1.0f : 1.0f);
                    mph_pad_frame_x =
                        static_cast<int32_t>(mph_pad_aim_rem_x);
                    mph_pad_frame_y =
                        static_cast<int32_t>(mph_pad_aim_rem_y);
                    mph_pad_aim_rem_x -= static_cast<float>(mph_pad_frame_x);
                    mph_pad_aim_rem_y -= static_cast<float>(mph_pad_frame_y);
                }
            }
        } else {
            turbo_pad_pressed = false;
            if (stick_pressed != 0) {
                stick_pressed = 0;
                publish_keys();
            }
            if (mph_pad_trigger_right_held) {
                mph_pad_trigger_right_held = false;
                process_mph_prime_pad(MphPadInputKind::TriggerRight,
                                      SDL_CONTROLLER_BUTTON_INVALID, false);
            }
            if (mph_pad_trigger_left_held) {
                mph_pad_trigger_left_held = false;
                process_mph_prime_pad(MphPadInputKind::TriggerLeft,
                                      SDL_CONTROLLER_BUTTON_INVALID, false);
            }
            if (virtual_stylus_pad_trigger_right_held) {
                virtual_stylus_pad_trigger_right_held = false;
                process_virtual_stylus_pad(MphPadInputKind::TriggerRight,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          false);
            }
            if (virtual_stylus_pad_trigger_left_held) {
                virtual_stylus_pad_trigger_left_held = false;
                process_virtual_stylus_pad(MphPadInputKind::TriggerLeft,
                                          SDL_CONTROLLER_BUTTON_INVALID,
                                          false);
            }
            if (mph_prime_pad_engaged) {
                mph_prime_pad_engaged = false;
                if (!relative_mouse.captured()) nds_set_touch(0, 0, false);
            }
            if (virtual_stylus_pad_held) clear_virtual_stylus();
        }

        const bool mph_prime_is_active = mph_prime_active();
        const bool mph_prime_virtual_stylus = mph_prime_is_active &&
            mph_prime_held[static_cast<size_t>(
                MphPrimeAction::VirtualStylus)];
        const bool generic_virtual_stylus = virtual_stylus_active();

        // Back to Hold: a latched toggle does not stay on.
        if (turbo_key_toggled && !nds_title_turbo_toggle())
            turbo_key_toggled = false;
        const bool turbo_want =
            turbo_pressed || turbo_pad_pressed || turbo_toggled ||
            turbo_key_toggled || nds_debug_turbo();
        if (turbo_want != turbo_active) {
            turbo_active = turbo_want;
            turbo_audio = turbo_active && options.audio_fast_forward_volume > 0;
            if (audio) {
                pause_audio(audio, true);
                clear_audio_queue(audio, audio_queue);
                audio_queue.started.store(false, std::memory_order_relaxed);
                apply_audio_output_level(
                    audio, audio_queue,
                    turbo_audio ? static_cast<uint8_t>(
                                      options.audio_volume *
                                      options.audio_fast_forward_volume / 100u)
                                : options.audio_volume,
                    options.audio_muted);
            }
            audio_started = false;
            audio_start_threshold = kAudioQueueFrames;
            audio_pace_floor = audio_start_threshold;
            audio_min_queue = std::numeric_limits<uint32_t>::max();
            audio_max_queue = 0;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            nds_compute_host_set_fast_forward(turbo_active);
#endif
            std::fprintf(stderr, "[sdl] turbo %s\n",
                         turbo_active ? "on" : "off");
        }

        if ((relative_mouse.captured() || mph_prime_pad_engaged) &&
            options.relative_mouse_direct_aim &&
            !mph_prime_virtual_stylus &&
            (relative_delta_x != 0 || relative_delta_y != 0 ||
             mph_pad_frame_x != 0 || mph_pad_frame_y != 0)) {
            // AMHE0 consumes signed per-frame aim deltas. Keep the native
            // stylus held at center, but feed motion through those title-owned
            // fields so turning never stops at a virtual touchscreen edge.
            // The pad's right-stick contribution is pre-scaled and merges
            // with the mouse counts here because the title fields are
            // OVERWRITTEN per frame, not accumulated.
            const NdsRelativeMouseDelta delta =
                nds_scale_relative_mouse_delta(
                    relative_delta_x, relative_delta_y,
                    options.relative_mouse_sensitivity,
                    options.relative_mouse_invert_y, 150);
            const int32_t final_x = delta.x + mph_pad_frame_x;
            const int32_t final_y = delta.y + mph_pad_frame_y;
            if (nds_title_patches_apply_mph_mouse_delta(final_x, final_y)) {
                ++relative_direct_writes;
                if (mph_pad_frame_x != 0 || mph_pad_frame_y != 0)
                    ++mph_pad_aim_writes;
            }
            relative_delta_x = 0;
            relative_delta_y = 0;
        }
        if (generic_virtual_stylus) {
            update_virtual_stylus(presentation);
        } else if (virtual_stylus_was_active) {
            release_virtual_stylus_pointer();
        }
        virtual_stylus_was_active = generic_virtual_stylus;
        g_virtual_stylus_screen =
            generic_virtual_stylus ? virtual_stylus_screen : 1;
        if (!generic_virtual_stylus && mph_prime_is_active) {
            if (mph_touch_sequence.active()) {
                mph_touch_sequence.tick();
            } else if (mph_prime_virtual_stylus) {
                const bool touch_down =
                    mph_prime_held[static_cast<size_t>(
                        MphPrimeAction::Shoot)] ||
                    mph_prime_held[static_cast<size_t>(
                        MphPrimeAction::ScanShoot)];
                nds_set_touch(
                    static_cast<uint16_t>(std::lround(mph_virtual_x)),
                    static_cast<uint16_t>(std::lround(mph_virtual_y)),
                    touch_down);
            } else {
                if (nds_title_patches_mph_should_release_touch_for_morph_boost(
                        mph_prime_held[static_cast<size_t>(
                            MphPrimeAction::BoostZoom)]))
                    nds_set_touch(0, 0, false);
                else
                    nds_set_touch(128, 96, true);
            }
        }
        if (options.custom_gamepad_bindings) {
            // Button events handle digital bindings; poll signed axes here.
            // Each row has one source, so clearing an axis row cannot release
            // a different row's button. Keep host pointer/menu ownership.
            uint16_t axis_rows = 0, axis_pressed = 0;
            for (size_t row = 0; row < options.gamepad_bindings.size(); ++row) {
                const int binding = options.gamepad_bindings[row];
                if (binding < 100 || binding > 111) continue;
                axis_rows |= kNdsButtonMasks[row];
                if (!controller || virtual_stylus_active() ||
                    mph_prime_controls_available) continue;
                const int value = SDL_GameControllerGetAxis(controller,
                    static_cast<decltype(SDL_CONTROLLER_AXIS_LEFTX)>((binding - 100) / 2));
                if ((binding & 1) ? value > 16384 : value < -16384)
                    axis_pressed |= kNdsButtonMasks[row];
            }
            const uint16_t next = (controller_pressed & ~axis_rows) | axis_pressed;
            if (next != controller_pressed) {
                controller_pressed = next;
                publish_keys();
            }
        }
        publish_input_debug();

        // The single layout's screen: which LCD shows, stacked or not. Reads
        // the live emulation (with the CPU handoff, right after the join,
        // for the frame presented next). Returns the LCD that takes HD.
        const auto choose_single_layout = [&]() -> int {
            int hd_screen = 0;
            if (presentation.single) {
                if (nds_main_screen_update(
                        main_screen, nds_gpu2d_presented_main_screen(),
                        nds_gpu2d_presented_both_blank())) {
                    std::fprintf(stderr,
                                 "[display] main screen -> %s (frame %llu)\n",
                                 main_screen.main ? "bottom" : "top",
                                 static_cast<unsigned long long>(shown_frames));
                    screen_toggled = false;
                }
                // With the second display each LCD has a panel of its own.
                presentation.stacked =
                    !presentation.dual && nds_title_stacked_layout_wanted();
                nds_stack_vertically_flag().store(
                    presentation.stacked, std::memory_order_relaxed);
                nds_stack_gap_flag().store(
                    presentation.stacked ? nds_title_stacked_gap() : 0,
                    std::memory_order_relaxed);
                nds_inset_below_flag().store(nds_title_inset_below_wanted(),
                                             std::memory_order_relaxed);
                const int forced_main = nds_title_main_screen();
                const int shown = presentation.stacked || presentation.dual
                    ? 0
                    : nds_single_shown_screen(
                          forced_main >= 0 ? forced_main : main_screen.main,
                          screen_toggled,
                          mph_prime_virtual_stylus ||
                              (generic_virtual_stylus &&
                               options.second_screen_size == 0));
                if (shown != presentation.shown_screen) {
                    // A held mouse touch belongs to the LCD it started on.
                    if (mouse_down) {
                        mouse_down = false;
                        touch_release_pending = false;
                        nds_set_touch(0, 0, false);
                    }
                    presentation.shown_screen = shown;
                }
                // The 3D is HD on whichever shows engine A's LCD (DQ9's
                // field: the bottom one): the main screen or the inset, or
                // with the second display either panel.
                bool follow_3d = presentation.dual;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                follow_3d = follow_3d || (presentation.gl_top &&
                                          nds_compute_host_supports_inset_3d());
#endif
                hd_screen = follow_3d ? (main_screen.main ? 1 : 0) : shown;
            }
            presentation.hd_screen = hd_screen;
            return hd_screen;
        };
#if defined(NDS_SECOND_DISPLAY)
        const auto update_second_display = [&] {
            // The setting, to the activity: turned off, it takes the
            // Presentation down, and the surface goes below.
            if (options.second_display != second_display_enabled) {
                second_display_enabled = options.second_display;
                nds_second_display_set_enabled(second_display_enabled);
            }
            // The second display's surface, picked up or let go of between
            // frames: the layout switches with it, the windows stay as they are.
            {
                uint64_t generation = 0;
                ANativeWindow* const surface =
                    nds_second_display_surface(&generation);
                if (generation != second_display_generation) {
                    nds_compute_host_set_bottom_window(nullptr);
                    nds_second_display_release(generation);
                    second_display_generation = generation;
                    if (surface && presentation.single && presentation.gl_top)
                        nds_compute_host_set_bottom_window(surface);
                    const bool dual = nds_compute_host_has_bottom_window();
                    if (dual != presentation.dual) {
                        // A held touch belongs to the panel it started on.
                        if (mouse_down) {
                            mouse_down = false;
                            touch_release_pending = false;
                            nds_set_touch(0, 0, false);
                        }
                        second_display_touch_held = false;
                        presentation.dual = dual;
                        presentation.window_ids[1] =
                            dual ? kSecondDisplayWindowId
                                 : presentation.window_ids[0];
                        if (dual) {
                            presentation.shown_screen = 0;
                            presentation.stacked = false;
                        }
                        std::fprintf(stderr, "[second-display] bottom screen %s\n",
                                     dual ? "on the second display"
                                          : "back in the main window");
                    }
                }
            }
        };
#endif
        // 3D motion smoothing for the frame emulated next. Fast-forward
        // shows the game's own 3D images only: building and drawing the
        // halfway image costs host time that turbo would rather spend running
        // more DS frames, and at turbo speed it is not seen. A title that
        // owns smoothing replaces display.smooth_3d.
        const auto update_smooth_3d = [&] {
            const bool smooth_3d = nds_title_smooth_3d_owned()
                                       ? nds_title_smooth_3d_wanted()
                                       : options.smooth_3d;
            nds_gpu3d_set_interpolation(smooth_3d && !turbo_active);
        };
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        // With the CPU handoff, what the serial loop does before its present
        // from the live emulation is done here, joined, after each frame:
        // it takes effect from the next frame the producer captures.
        const auto handoff_joined = [&] {
#if defined(NDS_SECOND_DISPLAY)
            update_second_display();
#endif
            handoff_hd_screen = choose_single_layout();
            nds_gpu2d_set_hd_screen(handoff_hd_screen);
            nds_gpu2d_set_fixed_layers_consumer(
                presentation.gl_top && nds_compute_host_supports_layer() &&
                handoff_hd_screen == presentation.shown_screen);
            update_smooth_3d();
        };
#endif
        // Quit/control requests are resolved while the producer is joined.
        // Never start another guest transaction after SDL_QUIT/window close.
        if (!running) break;
        const uint64_t phase0 = SDL_GetPerformanceCounter();
        uint64_t latency_cycles_emu = latency_trace ? nds_frontend_latency::cycles() : 0;
        uint64_t worker_emu_begin=phase0, worker_emu_end=phase0;
        uint64_t frame_work_ticks=0;
        bool producer_pending=false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        OwnedPresentationFrame* presented=nullptr;
        int building_slot=-1;
        if (cpu_handoff) {
            if (completed_slot>=0 &&
                (owned_frames[completed_slot].audio_epoch!=nds_spu_presentation_epoch() ||
                 owned_frames[completed_slot].digest_epoch!=g_frame_digest_epoch ||
                 owned_frames[completed_slot].gl.scale!=nds_gpu3d_internal_scale()))
                completed_slot=-1;
            building_slot=completed_slot<0 ? 0 : 1-completed_slot;
            auto& packet=owned_frames[building_slot];
            packet.job=++produced_jobs; packet.digest_epoch=g_frame_digest_epoch;
            cpu_handoff->Start([&,building_slot,gl_top=presentation.gl_top,
                                hd_screen=handoff_hd_screen] {
                // SDL changes the CALLING thread's priority. Do not assume the
                // main thread's existing HIGH setting is inherited by pthreads.
                if (!producer_priority_initialized) {
                    if (!sdl_set_thread_priority_high())
                        std::fprintf(stderr,"[sdl] CPU producer priority unchanged: %s\n",SDL_GetError());
                    nds_android_perf_hint_add_current_thread();
                    producer_priority_initialized=true;
                }
                auto& output=owned_frames[building_slot];
                output.emu_begin=SDL_GetPerformanceCounter();
                output.cycles_begin=latency_trace ? nds_frontend_latency::cycles() : 0;
                const uint64_t now=scheduler_system_timestamp();
                const uint64_t end=(now/kSystemCyclesPerFrame+1u)*kSystemCyclesPerFrame;
                while (scheduler_system_timestamp()<end &&
                       !(scheduler_cpu_terminal_halted(0) && scheduler_cpu_terminal_halted(1)))
                    scheduler_run_round();
                output.cycles_end=latency_trace ? nds_frontend_latency::cycles() : 0;
                output.emu_end=SDL_GetPerformanceCounter();
                output.Capture(options,gl_top,hd_screen);
            });
            producer_pending=true;
            if (completed_slot<0) {
                try { cpu_handoff->Join(); }
                catch (const std::exception& e) {
                    std::fprintf(stderr,"[sdl] CPU producer failed: %s\n",e.what());
                    compute_failed=true; running=false; break;
                }
                producer_pending=false; completed_slot=building_slot;
                handoff_joined();
                // Prime one completed packet without displaying it twice. The
                // next loop samples controls for the next CPU frame, then
                // presents this completed job while that producer runs.
                if (!packet.valid) {
                    compute_failed=!packet.powered_off; running=false; break;
                }
                if (mouse_down || touch_release_pending) ++touch_frames_held;
                if (touch_release_pending && touch_frames_held>=2) {
                    nds_set_touch(0,0,false); touch_release_pending=false;
                }
                continue;
            }
            presented=&owned_frames[completed_slot];
            // The 3D of the frame about to be shown, with the next one already
            // being emulated: a halfway image may not be ready yet.
            cpu_handoff->RunPosted();
            if (!presented->valid) {
                compute_failed=!presented->powered_off; running=false; break;
            }
        } else
#endif
        {
            const uint64_t now = scheduler_system_timestamp();
            const uint64_t next_frame =
                (now / kSystemCyclesPerFrame + 1u) * kSystemCyclesPerFrame;
            while (running && scheduler_system_timestamp() < next_frame &&
                   !(scheduler_cpu_terminal_halted(0) && scheduler_cpu_terminal_halted(1)))
                scheduler_run_round();
        }
        // A real DS power-off is an application lifecycle request, not a
        // debuggable terminal halt. Leave before presenting the powered-down
        // black framebuffer; main() performs durable state flushes.
        if (!cpu_handoff && nds_powered_off()) {
            std::fprintf(stderr,
                         "[sdl] guest requested power-off; closing\n");
            running = false;
            break;
        }
        uint64_t frame_emu_ticks = 0;
        {
            frame_emu_ticks = cpu_handoff ? 0 : SDL_GetPerformanceCounter() - phase0;
            phase_emu_ticks += frame_emu_ticks;
            if (frame_emu_ticks > max_emu_ticks) {
                max_emu_ticks = frame_emu_ticks;
                max_emu_frame = shown_frames;
            }
            if (frame_emu_ticks * 1000u > frequency * 32u)
                ++slow_frames_32ms;
        }
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (!cpu_handoff && nds_gpu3d_compute_runtime_failed()) {
            compute_failed = true;
            running = false;
            break;
        }
#endif
        {
            const uint64_t seen =
                audio_queue.underruns.load(std::memory_order_relaxed);
            if (seen != last_underruns_seen) {
                if (!last_underruns_seen) first_underrun_frame = shown_frames;
                last_underrun_frame = shown_frames;
                last_underruns_seen = seen;
            }
        }

        if (mouse_down || touch_release_pending)
            ++touch_frames_held;
        if (!cpu_handoff && touch_release_pending && touch_frames_held >= 2) {
            nds_set_touch(0, 0, false);
            touch_release_pending = false;
        }

#if defined(NDS_SECOND_DISPLAY)
        if (!cpu_handoff) update_second_display();
#endif
        const uint64_t phase1 = SDL_GetPerformanceCounter();
        uint64_t latency_cycles_present = latency_trace ? nds_frontend_latency::cycles() : 0;
        const uint32_t* native_top=nullptr;
        const uint32_t* top_pixels=nullptr;
        const uint32_t* bottom_pixels=nullptr;
        uint16_t top_width=256,bottom_width=256;
        const uint64_t adaptive_start=SDL_GetPerformanceCounter();
        bool direct_present=false;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (cpu_handoff) {
            native_top=presented->native_top.empty() ? nullptr : presented->native_top.data();
            top_pixels=presented->pixels[0].data(); bottom_pixels=presented->pixels[1].data();
            top_width=presented->widths[0]; bottom_width=presented->widths[1];
            direct_present=presented->direct;
            phase_adaptive_ticks+=presented->adaptive_ticks;
            observe_top_black_bands(native_top,shown_frames,presented->system_timestamp);
        } else
#endif
        {
            native_top=nds_gpu2d_framebuffer(0);
            top_pixels=native_top; bottom_pixels=nds_gpu2d_framebuffer(1);
            nds_gpu2d_invalidate_hd_frame();
            // The window that consumes HD surfaces: the top one, or in the
            // single-screen layout whichever LCD it shows. gpu2d emits them
            // only while engine A drew that LCD.
            const int hd_screen = choose_single_layout();
            nds_gpu2d_set_hd_screen(hd_screen);
            const bool native_hd=presentation.gl_top && nds_gpu3d_internal_scale()>1u &&
                                 nds_gpu3d_output_width()==256u;
            direct_present=nds_gpu2d_direct_present_frame_active();
            // Fixed-size layers are split only for a presenter that draws
            // them: the GPU host's window, for engine A's LCD (hd_screen,
            // also at 1x, without HD).
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            // The second display's present and the inset draw no layer:
            // their LCD keeps those BGs in its image.
            nds_gpu2d_set_fixed_layers_consumer(
                presentation.gl_top && nds_compute_host_supports_layer() &&
                hd_screen == presentation.shown_screen);
#endif
            const bool fixed_layers=nds_gpu2d_fixed_layers_requested();
            if (((options.adaptive_screens & NDS_ADAPTIVE_TOP) ||
                 ((native_hd || fixed_layers) && hd_screen == 0)) && !direct_present)
                top_pixels=nds_gpu2d_adaptive_framebuffer(0,&top_width);
            else if (direct_present) top_width=nds_gpu3d_output_width();
            if ((options.adaptive_screens & NDS_ADAPTIVE_BOTTOM) ||
                ((native_hd || fixed_layers) && hd_screen == 1))
                bottom_pixels=nds_gpu2d_adaptive_framebuffer(1,&bottom_width);
            phase_adaptive_ticks+=SDL_GetPerformanceCounter()-adaptive_start;
            observe_top_black_bands(native_top,shown_frames);
        }
        if (options.adaptive_dynamic) {
            // The layout and the touch mapping follow the frame's own
            // widths; the next frames take the window's.
            presentation.screen_widths[0] = top_width;
            presentation.screen_widths[1] = bottom_width;
            presentation.canvas_width = std::max<int>(top_width, bottom_width);
            const auto view_height = [&](int screen) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                if (cpu_handoff) return presented->view_heights[screen & 1];
#endif
                return nds_gpu2d_presented_view_height(screen);
            };
            const auto view_width = [&](int screen, int width) {
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                if (cpu_handoff) return presented->view_widths[screen & 1];
#endif
                return nds_gpu2d_presented_view_width(screen, width);
            };
            presentation.main_view_height = presentation.single
                ? view_height(presentation.shown_screen)
                : kScreenHeight;
            nds_main_view_height_flag().store(presentation.main_view_height,
                                              std::memory_order_relaxed);
            const int shown = presentation.shown_screen & 1;
            presentation.main_view_width = presentation.single
                ? view_width(shown, presentation.screen_widths[shown])
                : kScreenWidth;
            nds_main_view_width_flag().store(
                presentation.single ? presentation.main_view_width : 0,
                std::memory_order_relaxed);
            const WideSize wanted = dynamic_wide_size(presentation, options);
            static uint32_t last_wanted = 0;
            static int logged_sizes = 0;
            const uint32_t key = uint32_t(wanted.width) << 16 | wanted.height;
            if (key != last_wanted && logged_sizes < 200) {
                ++logged_sizes;
                last_wanted = key;
                std::fprintf(stderr, "[display] main screen view -> %ux%u\n",
                             static_cast<unsigned>(wanted.width),
                             static_cast<unsigned>(wanted.height));
            }
            nds_gpu3d_request_output_width(wanted.width);
            nds_gpu3d_request_output_height(wanted.height);
        }
        // At most ONE synthetic frame, presented ahead of the real one, so
        // the visible order stays real(N-1), blend(N-1,N), real(N). No
        // scheduler round, no input sampling, no audio production happens
        // here: this only re-presents pixels that already exist. The direct
        // presenter is excluded above; direct-present frames are excluded
        // again per frame because their top surface lives on the GPU.
        if (interpolation_active && blend_cache.valid && !turbo_active &&
            !direct_present &&
            blend_cache.widths[0] == top_width &&
            blend_cache.widths[1] == bottom_width && audio_started &&
            audio_queue_count(audio, audio_queue) >
                kInterpolationAudioFloorFrames) {
            blend_half(blend_cache.previous[0].data(), top_pixels,
                       blend_cache.blended[0].data(),
                       blend_cache.previous[0].size());
            blend_half(blend_cache.previous[1].data(), bottom_pixels,
                       blend_cache.blended[1].data(),
                       blend_cache.previous[1].size());
            presentation.window_mode = options.window_mode;
            presentation.scaling = options.scaling;
            presentation.resolution_scale = options.resolution_scale;
            presentation.internal_resolution = options.internal_resolution;
            presentation.inset_percent =
                !presentation.single || presentation.dual ? 0
                : presentation.stacked ? 100 : options.second_screen_size;
#if defined(NDS_SECOND_DISPLAY)
            g_present_synthetic = true;
#endif
            const PresentationTicks synthetic_ticks = present_screens(
                presentation, blend_cache.blended[0].data(), top_width,
                blend_cache.blended[1].data(), bottom_width,
                mph_prime_virtual_stylus || generic_virtual_stylus,
                generic_virtual_stylus ? virtual_stylus_ds_x : mph_virtual_x,
                generic_virtual_stylus ? virtual_stylus_ds_y : mph_virtual_y,
                savestate_notice.empty() ? nullptr : savestate_notice.c_str(),
                options.show_fps ? fps_counter.c_str() : nullptr);
#if defined(NDS_SECOND_DISPLAY)
            g_present_synthetic = false;
#endif
            if (!synthetic_ticks.ok) {
                compute_failed = true;
                running = false;
                break;
            }
            phase_upload_ticks += synthetic_ticks.upload;
            phase_draw_ticks += synthetic_ticks.draw;
            phase_swap_ticks += synthetic_ticks.swap;
            // phase_present_ticks is measured from phase1, which already
            // encloses this block; only the sub-counters need folding in.
            ++synthetic_presents;
            // Events are still consumed at exactly one point, the top of the
            // loop, so input keeps its DS-frame sampling cadence. Pumping
            // here only keeps the OS message queue from backing up across the
            // extra present.
            SDL_PumpEvents();
        }
        if (!cpu_handoff) update_smooth_3d();
        presentation.window_mode = options.window_mode;
        presentation.scaling = options.scaling;
        presentation.resolution_scale = options.resolution_scale;
        presentation.internal_resolution = options.internal_resolution;
        presentation.inset_percent =
            !presentation.single || presentation.dual ? 0
            : presentation.stacked ? 100 : options.second_screen_size;
        nds_title_set_second_screen_size(options.second_screen_size);
        const PresentationTicks presentation_ticks = present_screens(
            presentation, top_pixels, top_width,
            bottom_pixels, bottom_width,
            mph_prime_virtual_stylus || generic_virtual_stylus,
            generic_virtual_stylus ? virtual_stylus_ds_x : mph_virtual_x,
            generic_virtual_stylus ? virtual_stylus_ds_y : mph_virtual_y,
            savestate_notice.empty() ? nullptr : savestate_notice.c_str(),
            options.show_fps ? fps_counter.c_str() : nullptr
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            ,cpu_handoff ? presented : nullptr
#endif
            );
        const uint64_t presentation_end=SDL_GetPerformanceCounter();
        bool early_audio_stalled=false;
        uint64_t frame_slept=0;  // the audio pacing's sleep this frame
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        // The presented frame's sound goes to the device while the producer
        // still runs, and the whole audio step below with it: the producer
        // is joined after it.
        if (cpu_handoff && !turbo_active && audio) {
            drain_audio(audio, audio_queue, audio_started,
                        std::numeric_limits<uint32_t>::max(),
                        audio_queue_error, &presented->pcm, 0, false,
                        nullptr, cpu_handoff.get());
            early_audio_stalled=audio_queue.stalled;
            presented->pcm.clear();
        }
#endif
        if (!presentation_ticks.ok) {
            compute_failed = true;
            running = false;
            break;
        }
        phase_upload_ticks += presentation_ticks.upload;
        phase_draw_ticks += presentation_ticks.draw;
        phase_swap_ticks += presentation_ticks.swap;
        // Digest the exact surfaces the presenter was handed, after the
        // present so the hash cost is never inside a measured present phase.
        record_frame_digest(shown_frames, top_pixels, top_width,
                            bottom_pixels, bottom_width,
                            direct_present
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                            ,cpu_handoff && presented->gl.has_hd ? &presented->gl.hd : nullptr,
                            bool(cpu_handoff)
#endif
                            );
        if (interpolation_active &&
            !direct_present) {
            cache_presented_frame(blend_cache, 0, top_pixels, top_width);
            cache_presented_frame(blend_cache, 1, bottom_pixels, bottom_width);
            blend_cache.valid = true;
        } else {
            blend_cache.valid = false;
        }
        phase_present_ticks += presentation_end - phase1;
        const auto report_frame_work = [&] {
            // The frame's own work, without the swap's wait for the display.
            // With the CPU handoff the producer's frame and the present
            // overlap: the work is from the producer's start until both are
            // done (the hint session has both threads).
            const uint64_t present = presentation_end - phase1;
            const uint64_t work = cpu_handoff ? frame_work_ticks
                : frame_emu_ticks + (present > presentation_ticks.swap
                                         ? present - presentation_ticks.swap : 0u);
            nds_android_perf_hint_frame(
                static_cast<uint64_t>(work * 1e9 / double(frequency)),
                // 5/6 of the frame: with the whole frame as the target the
                // system lowers the clocks until the work just fills it, and
                // any heavier frame is late.
                1'000'000'000ull / 72u);
            // Behind real time with the handoff: the loop's own period
            // without its pacing sleep (the threads' work overlaps, so no
            // per-thread sum says it), the last frame's.
            const uint64_t behind_work = cpu_handoff ? handoff_period : work;
            frame_work_average += (double(behind_work) - frame_work_average) / 8.0;
            frame_behind = frame_work_average * 60.0 > double(frequency);
        };
        if (!cpu_handoff) report_frame_work();
        if (audio && audio_started) {
            const uint32_t queued = audio_queue_count(audio, audio_queue);
            audio_min_queue = std::min(audio_min_queue, queued);
        }
        const uint64_t phase2 = SDL_GetPerformanceCounter();
        const uint64_t latency_cycles_drain = latency_trace ? nds_frontend_latency::cycles() : 0;
        // Glide: after the prebuffered start, the pacing allowance decays a
        // fixed step per frame from the prebuffer level down to the steady
        // 63 ms target, shedding the extra startup latency over a couple of
        // seconds without ever forcing the queue down during a slow stretch.
        constexpr uint32_t kGlideStepFrames = 300;
        // A grain the stretcher had to slow down counts as an underrun here:
        // the queue ran close to dry, so the target rises the same way.
        if (audio_started && !turbo_active) {
            const uint64_t underruns =
                audio_queue.underruns.load(std::memory_order_relaxed) +
                audio_queue.ring.slowed_hops();
            if (underruns != audio_steady_underruns) {
                audio_steady_quiet_frames = 0;
                if (audio_steady_floor < kAudioSteadyMaxFrames) {
                    audio_steady_floor += kAudioSteadyStepFrames;
                    std::fprintf(stderr,
                                 "[sdl] audio queue ran low: target raised "
                                 "to %u frames (%u ms)\n",
                                 audio_steady_floor,
                                 audio_steady_floor * 1000u / kAudioFrequency);
                }
            } else if (++audio_steady_quiet_frames >= kAudioSteadyDecayFrames) {
                audio_steady_quiet_frames = 0;
                if (audio_steady_floor > kAudioQueueFrames)
                    audio_steady_floor -= kAudioSteadyStepFrames;
            }
            audio_steady_underruns = underruns;
        } else {
            audio_steady_underruns =
                audio_queue.underruns.load(std::memory_order_relaxed) +
                audio_queue.ring.slowed_hops();
        }
        if (audio_pace_floor > audio_steady_floor + kGlideStepFrames)
            audio_pace_floor -= kGlideStepFrames;
        else
            audio_pace_floor = audio_steady_floor;
        uint32_t queued = audio_queue_count(audio, audio_queue);
        const uint32_t latency_queue_before_drain = queued;
        if (turbo_active && !turbo_audio) {
            if (!cpu_handoff) discard_spu_output();
        } else if (turbo_active) {
            queued = drain_audio(
                audio, audio_queue, false, 0, audio_queue_error
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                ,cpu_handoff ? &presented->pcm : nullptr
#else
                ,nullptr
#endif
                ,kAudioQueueFrames * 2u);
        } else {
            // Behind real time the real-time catch-up (below) keeps the queue
            // near the floor, so the queue no longer says the game is ahead:
            // pacing on it slept ~1 ms almost every frame (5-7% of the emu
            // thread on Android at 50 VBlanks/s). The catch-up stops owing
            // once the queue reaches the floor, so it stays bounded.
            queued = drain_audio(
                audio, audio_queue, audio_started,
                frame_behind ? std::numeric_limits<uint32_t>::max()
                             : audio_pace_floor,
                audio_queue_error
#if defined(NDS_HAVE_COMPUTE_RENDERER)
                ,cpu_handoff ? &presented->pcm : nullptr
#else
                ,nullptr
#endif
                ,0, !cpu_handoff, &frame_slept,
                producer_pending ? cpu_handoff.get() : nullptr);
        }
        if (audio && (audio_queue.stalled || early_audio_stalled)) {
            // The device stopped consuming: a fresh one, prebuffered like
            // after a state load. On Android this is what a long stay in
            // the background leaves behind.
            std::fprintf(stderr, "[sdl] audio device stopped playing; "
                                 "reopening it\n");
            close_audio(audio);
            audio_queue.ring.clear();
            audio_queue.started.store(false, std::memory_order_relaxed);
            audio_queue.stalled = false;
            audio = open_audio_device(audio_queue, want);
            if (!audio)
                std::fprintf(stderr, "[sdl] audio unavailable: %s\n",
                             SDL_GetError());
            else
                apply_audio_output_level(audio, audio_queue,
                                         options.audio_volume,
                                         options.audio_muted);
            audio_started = false;
            audio_start_threshold = kAudioQueueFrames;
            audio_pace_floor = kAudioQueueFrames;
            audio_min_queue = std::numeric_limits<uint32_t>::max();
            queued = 0;
        }
        // A capped fast-forward (nds_title_turbo_limit): hold each frame to
        // 1/limit of a DS frame's time, counted from the last one so a slow
        // frame is made up by the next. Falling more than 100 ms behind
        // (the host cannot keep up) restarts the count.
        if (turbo_active) {
            const int limit = nds_title_turbo_limit();
            if (limit > 0) {
                const uint64_t period =
                    frequency / (60u * static_cast<uint64_t>(limit));
                uint64_t now = SDL_GetPerformanceCounter();
                if (turbo_pace_next == 0 || now > turbo_pace_next + frequency / 10u)
                    turbo_pace_next = now;
                turbo_pace_next += period;
                while (now < turbo_pace_next) {
                    if (turbo_pace_next - now > frequency / 500u)
                        SDL_Delay(1);
                    now = SDL_GetPerformanceCounter();
                }
            } else {
                turbo_pace_next = 0;
            }
        } else {
            turbo_pace_next = 0;
        }
        // Real-time audio: while the game runs behind, the guest's sound
        // driver makes up what the device is short of the steady target
        // during the next frame (spu.h nds_spu_catchup), so music keeps its
        // tempo. Capped at three frames of sound per frame, enough down to a
        // quarter of full speed.
        // Only when the frames really take too long: the device pulls more
        // than a frame at a time, so at full speed the queue is often below
        // the target too, and sound added there is sound the pacing then
        // waits for (the game ran 3% slow).
        {
            // With the CPU handoff the worker is already emulating the
            // next frame, and catch-up it mixed since this frame's sound was
            // taken is on its way: count it as queued.
            constexpr uint32_t kCatchUpMaxFrames = 3u * 546u;
            uint64_t in_flight = 0;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
            if (cpu_handoff)
                in_flight = nds_spu_catchup_frames() - presented->catchup_frames;
#endif
            const uint64_t expected = queued + in_flight;
            uint32_t owed = 0;
            if (audio && audio_started && !turbo_active && frame_behind &&
                !audio_queue.paced && expected < audio_steady_floor)
                owed = static_cast<uint32_t>(std::min<uint64_t>(
                    audio_steady_floor - expected, kCatchUpMaxFrames));
            nds_spu_set_catchup_owed(owed);
        }
        const uint64_t frame_drain_ticks =
            SDL_GetPerformanceCounter() - phase2;
        phase_drain_ticks += frame_drain_ticks;
        audio_max_queue = std::max(audio_max_queue, queued);
        if (audio && !audio_started && (!turbo_active || turbo_audio) &&
            queued >= audio_start_threshold) {
            // Opening paused and prebuffering avoids the guaranteed startup
            // underrun produced by unpausing an empty SDL queue.
            audio_queue.started.store(true, std::memory_order_relaxed);
            pause_audio(audio, false);
            audio_started = true;
            audio_min_queue = queued;
            audio_pace_floor = audio_start_threshold;
        }

#if defined(NDS_HAVE_COMPUTE_RENDERER)
        if (cpu_handoff) {
            if (producer_pending) {
                try { cpu_handoff->Join(true); }
                catch (const std::exception& e) {
                    std::fprintf(stderr,"[sdl] CPU producer failed: %s\n",e.what());
                    compute_failed=true; running=false; break;
                }
                producer_pending=false; completed_slot=building_slot;
            }
            handoff_joined();
            const auto& produced=owned_frames[building_slot];
            const auto& handoff_timing=cpu_handoff->LastTiming();
            frame_work_ticks=std::max(presentation_end,handoff_timing.end)-phase0;
            const auto overlap_begin=std::max(phase1,handoff_timing.begin);
            const auto prefix_end=handoff_timing.first_request
                ? handoff_timing.first_request : handoff_timing.end;
            const auto overlap_end=std::min(presentation_end,prefix_end);
            const auto overlap=overlap_end>overlap_begin ? overlap_end-overlap_begin : 0;
            g_live_stats.cpu_render_handoff=1;
            g_live_stats.cpu_frames_produced=produced.job;
            g_live_stats.presented_job=presented->job;
            g_live_stats.presented_system_timestamp=presented->system_timestamp;
            g_live_stats.cpu_worker_cycles+=handoff_timing.cycles_end-handoff_timing.cycles_begin;
            g_live_stats.cpu_main_requests+=handoff_timing.main_requests;
            g_live_stats.cpu_overlap_ticks+=overlap;
            if (overlap) ++g_live_stats.cpu_overlap_frames;
            g_live_stats.cpu_prefix_cycles+=(handoff_timing.first_request
                ? handoff_timing.cycles_first_request : handoff_timing.cycles_end)
                -handoff_timing.cycles_begin;
            worker_emu_begin=produced.emu_begin; worker_emu_end=produced.emu_end;
            latency_cycles_emu=produced.cycles_begin; latency_cycles_present=produced.cycles_end;
            frame_emu_ticks=worker_emu_end-worker_emu_begin;
            phase_emu_ticks+=frame_emu_ticks;
            if (frame_emu_ticks>max_emu_ticks) { max_emu_ticks=frame_emu_ticks; max_emu_frame=shown_frames; }
            if (frame_emu_ticks*1000u>frequency*32u) ++slow_frames_32ms;
            if (!produced.valid || nds_gpu3d_compute_runtime_failed()) {
                compute_failed=!produced.powered_off; running=false; break;
            }
            if (touch_release_pending && touch_frames_held>=2) {
                nds_set_touch(0,0,false); touch_release_pending=false;
            }
        }
        if (cpu_handoff) {
            handoff_period = handoff_last_phase0 && phase0 > handoff_last_phase0
                ? phase0 - handoff_last_phase0 - std::min(phase0 - handoff_last_phase0,
                                                          handoff_last_slept)
                : 0;
            handoff_last_phase0 = phase0;
            handoff_last_slept = frame_slept;
            report_frame_work();
        }
#endif
        const uint64_t current_underruns =
            audio_queue.underruns.load(std::memory_order_relaxed);
        NdsGpu3dProfile current_gpu3d_profile{};
        nds_gpu3d_profile(&current_gpu3d_profile);
        // compute_readback_ns, not compute_map_ns: the latter only accumulates
        // under NDS_PROFILE_GPU, so it read zero in every normal run.
        const uint64_t frame_compute_map_ns =
            current_gpu3d_profile.compute_readback_ns >=
                    governor_last_compute_map_ns
                ? current_gpu3d_profile.compute_readback_ns -
                      governor_last_compute_map_ns
                : 0u;
        governor_last_compute_map_ns =
            current_gpu3d_profile.compute_readback_ns;
        NdsPerfGovernorSample governor_sample{};
        governor_sample.emu_ms =
            static_cast<double>(frame_emu_ticks) * 1000.0 /
            static_cast<double>(frequency);
        governor_sample.drain_ms =
            static_cast<double>(frame_drain_ticks) * 1000.0 /
            static_cast<double>(frequency);
        governor_sample.budget_ms = 1000.0 / 60.0;
        governor_sample.underruns_delta =
            current_underruns >= governor_last_underruns
                ? current_underruns - governor_last_underruns
                : 0u;
        governor_sample.compute_map_ms =
            static_cast<double>(frame_compute_map_ns) / 1000000.0;
        governor_sample.gpu_wait_ms =
            governor_sample.compute_map_ms +
            static_cast<double>(presentation_ticks.swap) * 1000.0 /
                static_cast<double>(frequency);
        // The drain is only a headroom signal when it is actually the pacing
        // sleep this frame: no device, pre-playback and turbo frames all read
        // ~0 for reasons that have nothing to do with load.
        governor_sample.headroom_valid =
            static_cast<bool>(audio) && audio_started && !turbo_active;
        governor_last_underruns = current_underruns;
        // For title settings that follow the window size; a minimized
        // window keeps the last size.
        if (const int points = presented_screen_points(presentation);
            points > 0)
            nds_title_set_display_height(points);
#if defined(NDS_HAVE_COMPUTE_RENDERER)
        // Auto scale. Runs here, with the producer joined, like the governor:
        // a renderer rebuild must not land between a frame's capture and its
        // present. The target must hold for 250 ms (a drag-resize sends many
        // sizes) before the costly rebuild, which happens only on an integer
        // multiplier change.
        if (runtime_menu_state.resolution_scale_available &&
            auto_scale_enabled && !perf_governor.apply_failed) {
            NdsPresentRect rect{};
            const uint8_t target =
                requested_internal_scale_for(presentation, options, &rect);
            const uint64_t now = SDL_GetPerformanceCounter();
            if (target == requested_internal_scale) {
                auto_scale_candidate = 0u;
            } else if (target != auto_scale_candidate) {
                auto_scale_candidate = target;
                auto_scale_since = now;
            } else if (now - auto_scale_since >= frequency / 4u) {
                auto_scale_candidate = 0u;
                const uint8_t effective =
                    perf_governor.stage >= 2u ? 1u : target;
                if (nds_gpu3d_set_runtime_internal_scale(effective)) {
                    nds_gpu2d_set_hd_emit(
                        effective > 1u && presenter_composes_3d(presentation));
                    std::fprintf(stderr,
                                 "[display] internal %ux -> %ux "
                                 "(presented %dx%d, resolution scale "
                                 "%u%%%s) frame %llu\n",
                                 static_cast<unsigned>(
                                     requested_internal_scale),
                                 static_cast<unsigned>(target), rect.w,
                                 rect.h,
                                 static_cast<unsigned>(
                                     options.resolution_scale),
                                 effective != target
                                     ? ", governor holds 1x" : "",
                                 static_cast<unsigned long long>(
                                     shown_frames));
                    requested_internal_scale = target;
                    blend_cache.valid = false;
                } else {
                    // Same terminal rule as the governor: a failing rebuild
                    // is not retried every frame.
                    auto_scale_enabled = false;
                    std::fprintf(stderr,
                                 "[display] internal %ux could not be "
                                 "applied; auto scale disabled at %ux\n",
                                 static_cast<unsigned>(target),
                                 static_cast<unsigned>(
                                     nds_gpu3d_internal_scale()));
                }
            }
        }
#endif
        const uint8_t governor_stage_before = perf_governor.stage;
        if (nds_perf_governor_update(&perf_governor, governor_sample)) {
            const uint8_t requested_stage = perf_governor.stage;
            NdsPerfGovernorReason reason = perf_governor.last_reason;
            bool applied = apply_performance_governor_stage(
                presentation, requested_stage, requested_internal_scale);
            if (!applied) {
                // Nothing was mutated by the failed apply, so the previously
                // installed stage is still the live one. Report that stage and
                // stop deciding: retrying a failing rebuild every
                // engage_frames forever is a hitch generator, not a recovery.
                perf_governor.stage = governor_stage_before;
                nds_perf_governor_mark_apply_failed(&perf_governor);
                reason = NdsPerfGovernorReason::ApplyFailed;
                std::fprintf(stderr,
                             "[governor] stage %u apply failed; "
                             "governor disabled at stage %u\n",
                             static_cast<unsigned>(requested_stage),
                             static_cast<unsigned>(perf_governor.stage));
            }
            // Never a no-op N->N transition. A failed apply is reported even
            // when the stage did not move, because the terminal state is the
            // information.
            if (perf_governor.stage != governor_stage_before || !applied) {
                nds_perf_governor_record_transition(
                    governor_stage_before, perf_governor.stage, reason,
                    shown_frames, perf_governor.stage2_held,
                    perf_governor.apply_failed);
                nds_diagnostics_note_perf_governor_transition(
                    governor_stage_before, perf_governor.stage,
                    nds_perf_governor_reason_name(reason));
            }
        }

        ++shown_frames;
        ++fps_frames;
        g_live_stats.frames = shown_frames;
        g_live_stats.emu_ticks = phase_emu_ticks;
        g_live_stats.present_ticks = phase_present_ticks;
        g_live_stats.adaptive_ticks = phase_adaptive_ticks;
        g_live_stats.upload_ticks = phase_upload_ticks;
        g_live_stats.draw_ticks = phase_draw_ticks;
        g_live_stats.swap_ticks = phase_swap_ticks;
        g_live_stats.drain_ticks = phase_drain_ticks;
        g_live_stats.underruns = current_underruns;
        g_live_stats.real_presents = shown_frames;
        g_live_stats.synthetic_presents = synthetic_presents;
        g_live_stats.perf_governor_stage = perf_governor.stage;
        g_live_stats.perf_governor_over_frames = perf_governor.over_frames;
        g_live_stats.perf_governor_under_frames =
            perf_governor.under_frames;
        g_live_stats.perf_governor_held = perf_governor.stage2_held ? 1u : 0u;
        g_live_stats.perf_governor_apply_failed =
            perf_governor.apply_failed ? 1u : 0u;
        g_live_stats.perf_governor_transitions =
            nds_perf_governor_history_total();
        const uint64_t counter = SDL_GetPerformanceCounter();
        if (latency_trace)
            nds_frontend_latency::frame({shown_frames, latency_loop,
                cpu_handoff ? worker_emu_begin : phase0,
                cpu_handoff ? worker_emu_end : phase0 + frame_emu_ticks, phase1, presentation_end,
                phase2 + frame_drain_ticks, counter, latency_cycles_loop,
                latency_cycles_emu, latency_cycles_present, latency_cycles_drain,
                nds_frontend_latency::cycles(), latency_queue_begin,
                latency_queue_before_drain, queued, current_underruns,
                phase_adaptive_ticks - latency_adaptive_before,
                presentation_ticks.upload, presentation_ticks.draw,
                presentation_ticks.swap, frame_compute_map_ns,
                audio_started ? 1u : 0u, presentation_ticks.pool_wait,
                presentation_ticks.gl_setup, presentation_ticks.gl_error,
                presentation_ticks.overlay, adaptive_start - phase1,
                keyboard_pressed, g_input_debug.published_key_mask,
                scheduler_system_timestamp(),g_live_stats.cpu_render_handoff,
                g_live_stats.cpu_frames_produced,g_live_stats.presented_job,
                g_live_stats.presented_system_timestamp,g_live_stats.cpu_overlap_ticks,
                g_live_stats.cpu_worker_cycles});
        record_frontend_pacing(counter, frame_emu_ticks, presentation_end - phase1,
                               frequency,frame_work_ticks);
        if (!savestate_notice.empty() && counter >= savestate_notice_until)
            savestate_notice.clear();
        g_live_stats.now_ticks = counter;
        g_live_stats.freq = frequency;
        nds_diagnostics_maybe_write_performance_sample(g_live_stats);
        nds_wifi_frame_tick();
        if (counter - fps_start >= frequency) {
            const double seconds = static_cast<double>(counter - fps_start) /
                                   static_cast<double>(frequency);
            NdsGpu3dProfile gpu3d_profile{};
            nds_gpu3d_profile(&gpu3d_profile);
            // Loading a savestate resets the profile.
            const uint64_t images = gpu3d_profile.gx_new_images +
                                    gpu3d_profile.gx_interp_images;
            const uint64_t new_images =
                images >= fps_images ? images - fps_images : 0;
            char fps_counter_text[24];
            std::snprintf(fps_counter_text, sizeof(fps_counter_text),
                          "3D %.1f FPS",
                          static_cast<double>(new_images) / seconds);
            fps_counter = fps_counter_text;
            // The title bar shows the same 3D rate as the in-game counter.
            const std::string fps_text = fps_counter_text;
            fps_images = images;
            const std::string governor_text =
                perf_governor.apply_failed
                    ? " - Gov disabled (apply failed, S" +
                          std::to_string(perf_governor.stage) + ")"
                    : perf_governor.stage
                    ? " - Gov S" + std::to_string(perf_governor.stage) +
                          (perf_governor.stage2_held ? " held" : "")
                    : "";
            const std::string top_title = !savestate_notice.empty()
                ? "ndsrecomp - " + savestate_notice
                : presentation.single
                ? nds_game_display_name(options) +
                      " - " + fps_text + governor_text
                : presentation.separate
                ? "ndsrecomp - Top Screen - " + fps_text + governor_text
                : "ndsrecomp firmware preview - " + fps_text +
                      governor_text;
            SDL_SetWindowTitle(presentation.windows[0],
                               top_title.c_str());
            if (presentation.separate) {
                const std::string bottom_title =
                    "ndsrecomp - Bottom Screen - " + fps_text +
                    governor_text;
                SDL_SetWindowTitle(presentation.windows[1],
                                   bottom_title.c_str());
            }
            fps_frames = 0;
            fps_start = counter;
        }

        if (soak_frames && shown_frames >= soak_frames)
            running = false;
        if (selftest_menu && selftest_touch_up &&
            nds_event_counts().vblank9 >= 600)
            running = false;
        if (selftest_relative_mouse && relative_mouse_selftest_stage == 10)
            running = false;

        if (scheduler_cpu_terminal_halted(0) &&
            scheduler_cpu_terminal_halted(1)) {
            SDL_Delay(8);
        }
    }

    if (cpu_handoff) {
        cpu_handoff.reset(); // drain/pump before SDL/GL teardown or durable flush
        nds_hostprof_unregister_current_thread();
        nds_hostprof_register_current_thread(NDS_HOSTPROF_ROLE_EMU);
    }
    nds_android_perf_hint_close();
    if (audio) pause_audio(audio, true);
    finish_pending_save(true);
    release_relative_mouse();
    nds_set_touch(0, 0, false);
    nds_set_key_mask(0x0FFFu);
    g_live_stats.active = 0;
    g_input_debug.active = 0;
    nds_diagnostics_stop_performance_log();
    const double soak_seconds = static_cast<double>(
        SDL_GetPerformanceCounter() - soak_start) /
        static_cast<double>(frequency);
    const uint64_t top_hash = framebuffer_rgb_fnv(0);
    const uint64_t bottom_hash = framebuffer_rgb_fnv(1);
    if (audio) pause_audio(audio, true);
    const uint64_t audio_underruns =
        audio_queue.underruns.load(std::memory_order_relaxed);
    // close_audio() clears the handle (SDL2 zeroes the device id, SDL3 nulls
    // the stream), so whether a device was ever opened has to be latched
    // BEFORE the close. The audio_failed verdict below reads this, not
    // `audio` -- reading the closed handle made NDS_FRONTEND_REQUIRE_AUDIO=1
    // report failure on every clean run.
    const bool audio_opened = static_cast<bool>(audio);
    close_audio(audio);
    nds_frontend_latency::finish();
    nds_screenshot_finish();
#if defined(NDS_SECOND_DISPLAY)
    nds_compute_host_set_bottom_window(nullptr);
    nds_second_display_stop();
#endif
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    nds_gpu2d_set_direct_present(false);
    nds_compute_host_stop();
#endif
    if (controller) SDL_GameControllerClose(controller);
    // A resize still inside its settle window when the user quit.
    if (window_resize_save_at && !presentation.separate)
        persist_window_size(options, presentation.windows[0]);
    nds_flush_settings_file();
    destroy_presentation(presentation);
    nds::discord::Stop();
    SDL_Quit();
    std::fprintf(stderr, "[sdl] closed after %llu presented frames\n",
                 static_cast<unsigned long long>(shown_frames));
    if (print_stats || soak_frames || selftest_menu ||
        selftest_relative_mouse) {
        std::fprintf(stderr,
            "[sdl] soak: frames=%llu seconds=%.3f fps=%.3f "
            "audio_started=%u queue_errors=%u underruns=%llu "
            "min_queue_frames=%u max_queue_frames=%u "
            "key_presses=%llu touch_presses=%llu last_touch=(%d,%d) "
            "frame_fnv=(%016llx,%016llx)\n",
            static_cast<unsigned long long>(shown_frames), soak_seconds,
            soak_seconds > 0.0 ? shown_frames / soak_seconds : 0.0,
            audio_started ? 1u : 0u, audio_queue_error ? 1u : 0u,
            static_cast<unsigned long long>(audio_underruns),
            audio_min_queue == std::numeric_limits<uint32_t>::max()
                ? 0u : audio_min_queue,
            audio_max_queue,
            static_cast<unsigned long long>(host_key_presses),
            static_cast<unsigned long long>(host_touch_presses),
            last_touch_event_x, last_touch_event_y,
            static_cast<unsigned long long>(top_hash),
            static_cast<unsigned long long>(bottom_hash));
        const double tick_seconds = 1.0 / static_cast<double>(frequency);
        std::fprintf(stderr,
            "[sdl] phases: emu=%.3fs present=%.3fs drain=%.3fs other=%.3fs "
            "max_emu_ms=%.1f@f%llu slow32ms=%llu underrun_frames=[%llu,%llu]\n",
            phase_emu_ticks * tick_seconds,
            phase_present_ticks * tick_seconds,
            phase_drain_ticks * tick_seconds,
            soak_seconds - (phase_emu_ticks + phase_present_ticks +
                            phase_drain_ticks) * tick_seconds,
            max_emu_ticks * tick_seconds * 1000.0,
            static_cast<unsigned long long>(max_emu_frame),
            static_cast<unsigned long long>(slow_frames_32ms),
            static_cast<unsigned long long>(first_underrun_frame),
            static_cast<unsigned long long>(last_underrun_frame));
        std::fprintf(stderr,
            "[sdl] present detail: adaptive=%.3fs upload=%.3fs "
            "draw=%.3fs swap=%.3fs\n",
            phase_adaptive_ticks * tick_seconds,
            phase_upload_ticks * tick_seconds,
            phase_draw_ticks * tick_seconds,
            phase_swap_ticks * tick_seconds);
        std::fprintf(stderr,
            "[sdl] frame interpolation: mode=%s active=%u refresh=%dHz "
            "min_refresh=%dHz real_presents=%llu synthetic_presents=%llu\n",
            nds_frame_interpolation_name(options.frame_interpolation),
            interpolation_active ? 1u : 0u,
            interpolation_refresh_hz, interpolation_min_refresh_hz,
            static_cast<unsigned long long>(shown_frames),
            static_cast<unsigned long long>(synthetic_presents));
        nds_profile_report(stderr);
    }
    const bool audio_failed = audio_queue_error ||
        (require_audio &&
         (audio_underruns != 0 || !audio_opened || !audio_started));
    const bool menu_selftest_failed = selftest_menu &&
        (selftest_event_error || !selftest_key_up || !selftest_touch_up ||
         host_key_presses != 1 || host_touch_presses != 1 ||
         last_touch_event_x != bottom_content_left + 127 ||
         last_touch_event_y != (presentation.separate ? 180 : 372) ||
         top_hash != 0xa0f41b93e4eefa55ull ||
         bottom_hash != 0x6c43b370e9cda730ull);
    const bool relative_mouse_selftest_failed = selftest_relative_mouse &&
        (relative_mouse_selftest_error || relative_mouse_selftest_stage != 10);
    if (selftest_menu)
        std::fprintf(stderr, "[sdl] menu self-test: %s\n",
                     menu_selftest_failed ? "FAIL" : "PASS");
    if (selftest_relative_mouse)
        std::fprintf(stderr, "[sdl] relative mouse self-test: %s\n",
                     relative_mouse_selftest_failed ? "FAIL" : "PASS");
    return (audio_failed || menu_selftest_failed ||
            relative_mouse_selftest_failed || compute_failed) ? 1 : 0;
}

#else

int nds_run_interactive_frontend(const NdsFrontendOptions&) {
    std::fprintf(stderr,
        "[sdl] this runner was built without SDL; configure NDS_SDL_BACKEND=SDL3 "
        "or SDL2 for interactive presentation\n");
    return 1;
}

#endif

bool nds_frontend_request_exit() {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_live_stats.active) return false;
    SDL_Event event{};
    event.type = SDL_QUIT;
    return sdl_push_event(event);
#else
    return false;
#endif
}

bool nds_frontend_debug_key(const char* key_name, bool down, bool shift) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active || !key_name || key_name[0] == '\0')
        return false;
    const SDL_Scancode key = scancode_from_binding_name(key_name);
    g_input_debug.debug_last_key_scancode = static_cast<uint32_t>(key);
    if (key == SDL_SCANCODE_UNKNOWN)
        return false;
    SDL_Event event{};
    event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.windowID = g_input_debug.top_window_id;
#if !defined(NDS_HAVE_SDL3)
    event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
#else
    event.key.down = down;
#endif
    event.key.repeat = 0;
    // Modifier state: savestate SAVE is Shift+F<slot> while LOAD is the bare
    // F-key, so an injected key that cannot carry Shift can only ever load.
#if defined(NDS_HAVE_SDL3)
    event.key.mod = shift ? SDL_KMOD_LSHIFT : SDL_KMOD_NONE;
#else
    event.key.keysym.mod = shift ? KMOD_LSHIFT : KMOD_NONE;
#endif
    sdl_set_event_scancode(event, key);
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_key_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)key_name;
    (void)down;
    (void)shift;
    return false;
#endif
}

bool nds_frontend_debug_mouse_button(uint8_t button, bool down) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active || button == 0)
        return false;
    SDL_Event event{};
    event.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    event.button.windowID = g_input_debug.top_window_id;
    event.button.button = button;
#if !defined(NDS_HAVE_SDL3)
    event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
#else
    event.button.down = down;
#endif
    event.button.clicks = 1;
    event.button.x = 128 * kWindowScale;
    event.button.y = 96 * kWindowScale;
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_mouse_button_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)button;
    (void)down;
    return false;
#endif
}

bool nds_frontend_debug_mouse_motion(int dx, int dy) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active)
        return false;
    SDL_Event event{};
    event.type = SDL_MOUSEMOTION;
    event.motion.windowID = g_input_debug.top_window_id;
    event.motion.x = 128 * kWindowScale;
    event.motion.y = 96 * kWindowScale;
    event.motion.xrel = dx;
    event.motion.yrel = dy;
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_mouse_motion_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)dx;
    (void)dy;
    return false;
#endif
}

bool nds_frontend_debug_touch(uint16_t x, uint16_t y, bool down) {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active || x >= kScreenWidth || y >= kScreenHeight)
        return false;
    SDL_Event event{};
    event.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    event.button.windowID = g_input_debug.bottom_window_id;
    event.button.button = SDL_BUTTON_LEFT;
#if !defined(NDS_HAVE_SDL3)
    event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
#else
    event.button.down = down;
#endif
    event.button.clicks = 1;
    const int logical_x = g_input_debug.bottom_content_left + static_cast<int>(x);
    const int logical_y = (g_input_debug.separate ? 0 : kScreenHeight) + static_cast<int>(y);
    SDL_Window* window = SDL_GetWindowFromID(event.button.windowID);
    SDL_Renderer* renderer = window ? SDL_GetRenderer(window) : nullptr;
    if (!renderer) return false;
#if defined(NDS_HAVE_SDL3)
    if (!SDL_RenderCoordinatesToWindow(renderer, static_cast<float>(logical_x),
            static_cast<float>(logical_y), &event.button.x, &event.button.y)) return false;
#elif SDL_VERSION_ATLEAST(2, 0, 18)
    SDL_RenderLogicalToWindow(renderer, static_cast<float>(logical_x),
        static_cast<float>(logical_y), &event.button.x, &event.button.y);
#else
    event.button.x = logical_x * kWindowScale;
    event.button.y = logical_y * kWindowScale;
#endif
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_touch_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    (void)x;
    (void)y;
    (void)down;
    return false;
#endif
}

bool nds_frontend_debug_capture_mouse() {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active)
        return false;
    if (g_input_debug.relative_mouse_captured)
        return true;
    const bool pushed = nds_frontend_debug_mouse_button(SDL_BUTTON_LEFT, true);
    if (pushed) ++g_input_debug.debug_capture_events;
    return pushed;
#else
    return false;
#endif
}

bool nds_frontend_debug_release_mouse() {
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (!g_input_debug.active)
        return false;
    if (!g_input_debug.relative_mouse_captured)
        return true;
    SDL_Event event{};
    sdl_make_window_event(event, SDL_EVENT_WINDOW_FOCUS_LOST,
                          g_input_debug.top_window_id);
    const bool pushed = sdl_push_event(event);
    if (pushed) ++g_input_debug.debug_release_events;
    else ++g_input_debug.debug_event_errors;
    return pushed;
#else
    return false;
#endif
}

void nds_frontend_live_stats(NdsFrontendLiveStats* out) {
    if (!out) return;
    *out = g_live_stats;
#if defined(NDS_HAVE_SDL3) || defined(NDS_HAVE_SDL2)
    if (g_live_stats.active)
        out->now_ticks = SDL_GetPerformanceCounter();
#endif
}

void nds_frontend_pacing_stats(NdsFrontendPacingStats* out, bool reset) {
    if (reset) {
        g_pacing_stats = {};
        g_pacing_stats.armed = true;
        g_pacing_stats.frequency = g_live_stats.freq;
        g_pacing_previous_counter = 0;
    }
    if (out) *out = g_pacing_stats;
}

void nds_frontend_input_debug_state(NdsFrontendInputDebugState* out) {
    if (out) *out = g_input_debug;
}

void nds_frontend_black_band_scan(bool enabled, bool reset) {
    if (reset) g_black_band = {};
    g_black_band.enabled = enabled ? 1 : 0;
#if defined(NDS_HAVE_COMPUTE_RENDERER)
    nds_gpu2d_set_direct_present(
        !enabled && nds_compute_host_has_visible_context() &&
        nds_compute_host_composes_3d() && nds_compute_host_presents_direct());
#endif
}

void nds_frontend_black_band_capture(NdsFrontendBlackBandCapture* out) {
    if (out) *out = g_black_band;
}

bool nds_frontend_frame_digest_enabled() { return frame_digest_enabled(); }

uint64_t nds_frontend_frame_digest_count() {
    return g_frame_digest_count.load(std::memory_order_acquire);
}

uint32_t nds_frontend_frame_digests(uint64_t from, uint32_t max,
                                    NdsFrontendFrameDigest* out) {
    if (!out || !max) return 0;
    const uint64_t count =
        g_frame_digest_count.load(std::memory_order_acquire);
    if (from >= count) return 0;
    // The oldest sequence index still resident. A reader that asks for an
    // evicted window gets nothing rather than a torn mixture of generations.
    const uint64_t oldest =
        count > kFrameDigestRing ? count - kFrameDigestRing : 0;
    if (from < oldest) from = oldest;
    uint32_t copied = 0;
    for (uint64_t i = from; i < count && copied < max; ++i, ++copied)
        out[copied] = g_frame_digests[i % kFrameDigestRing];
    // Re-check: a wrap during the copy would have overwritten the head of the
    // window. Only possible if the caller asked for ~2 minutes of history.
    const uint64_t after =
        g_frame_digest_count.load(std::memory_order_acquire);
    if (after - from > kFrameDigestRing) return 0;
    return copied;
}
