#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "cartridge_config.h"
#include "frontend_window_size.h"
#include "perf_governor.h"
#include "../../launcher/nds_input_bindings.h"

// Run the native, human-facing firmware preview. The emulation remains on the
// same scheduler/device path used by the deterministic debug verifier; SDL is
// only the host presentation and input/audio transport.
enum class NdsScreenLayout : uint8_t {
    Stacked,
    Separate,
    // One window showing only the DS main screen: whichever LCD engine A is
    // routed to (POWCNT1 bit 15), debounced. A hotkey shows the other LCD and
    // holding the virtual stylus peeks at the bottom one.
    Single,
};

enum class NdsFullscreenMode : uint8_t {
    Off,
    Borderless,
    Exclusive,
};

// How the authentic firmware handles an inserted Slot-1 cartridge. Preserve
// leaves the dumped user setting untouched; Manual and Automatic override the
// corresponding retail firmware flag in the runner's private in-memory copy.
enum class NdsStartupMode : uint8_t {
    Preserve,
    Manual,
    Automatic,
};

// Firmware user-settings language (user settings +0x64 bits 0-2). Preserve
// leaves the dump's (or generated image's) language alone. System is the OS
// language, looked up at every launch (nds_resolve_system_language in
// player_launch.h), or Preserve when it is not a DS one. Every other value is
// the firmware's own encoding and overrides the runner's private in-memory
// copy, which games read to pick their text language.
enum class NdsFirmwareLanguage : uint8_t {
    Japanese = 0,
    English = 1,
    French = 2,
    German = 3,
    Italian = 4,
    Spanish = 5,
    Chinese = 6,
    System = 0xFE,
    Preserve = 0xFF,
};

// Which boot path establishes the pre-game machine state. Lle executes the
// real BIOS + firmware boot (the default and the oracle-diffed source of
// truth). Direct is the opt-in melonDS SetupDirectBoot equivalent: the
// runner establishes the post-firmware state itself and starts the
// cartridge binaries immediately (runner/src/direct_boot.cpp,
// beads-yjp.15). Never a silent fallback — every input dump is still
// mandatory and verified in either mode.
enum class NdsBootMode : uint8_t {
    Lle,
    Direct,
};

// "Frame interpolation (experimental)". Presentation-only: Blend presents one
// extra, temporally blended host frame ahead of each completed DS frame on a
// high-refresh display. Neither mode ever runs the scheduler for a synthetic
// frame, so guest timing, input sampling, audio, and hardware timers stay
// locked to one DS frame per kSystemCyclesPerFrame either way. Default Off.
enum class NdsFrameInterpolation : uint8_t {
    Off,
    Blend,
};

enum NdsAdaptiveScreen : uint8_t {
    NDS_ADAPTIVE_NONE = 0,
    NDS_ADAPTIVE_TOP = 1u << 0,
    NDS_ADAPTIVE_BOTTOM = 1u << 1,
    NDS_ADAPTIVE_BOTH = NDS_ADAPTIVE_TOP | NDS_ADAPTIVE_BOTTOM,
};

// Named WFC DNS provider (Wiimmfi M4): configuration, not compiled-in
// constants. `name` selects a built-in provider's default DNS address
// (see runner/src/net/wfc_provider.h for the table); `dns_server` is an
// optional per-endpoint override (dotted-quad IPv4) that always wins over
// the named provider's built-in default when non-empty -- used for
// pointing at a local/test DWC server without inventing a second config
// shape. For Slirp-backed local tests, use provider "local" instead of a
// raw 127.x.x.x address: 127/8 is the guest's own loopback, while the
// provider's 10.64.0.1 address is libslirp's guest-visible host alias.
// Default provider is "kaeru" (178.62.43.212), the DNS-only,
// no-ROM-patch WFC service verified appropriate for DS; "wiimmfi" is also
// selectable and aliases that DS-compatible Wiimmfi ecosystem route.
// "wiimmfi-direct" selects Wiimmfi's raw official DNS endpoint for
// diagnostics/future patched-client work, not for stock DS bring-up.
struct NdsWfcProvider {
    std::string name = "kaeru";
    std::string dns_server;  // optional override; empty = use `name`'s default
};

// [network] / [network.wfc] settings (game.toml) and their CLI overrides
// (--network, --network-backend, --wfc, --wfc-provider). `enabled=false`
// leaves the Wi-Fi *device* registers live (so the guest still sees the
// hardware) but never constructs a host networking backend -- every
// guest TX is silently absorbed and no host RX ever arrives, matching "no
// AP-independent host networking" for deterministic/offline runs.
//
// DEFAULTS TO OFF, and deliberately differs from upstream melonDS here
// (owner decision 2026-08-11). Offline single-player is this runner's
// primary product, and `enabled=true` made every offline session construct
// a libslirp NAT and start the host networking worker thread it would
// never use -- note nds_wifi_reset() attaches the bridge unconditionally,
// so that happened at reset regardless of whether the guest ever powered
// the Wi-Fi block up.
//
// What this default actually buys, measured on an offline MKDS boot
// (3 stable samples per configuration, pre-feature main 9d33234 as the
// reference): the worker thread goes away, 11 threads -> 10, matching main
// exactly. The default itself did NOT reduce memory: commit was 330.9 MB
// and working set 224.5 MB whether networking was on or off, against main's
// 238.5 / 211.2. That was the always-on ring's static BSS, which is
// allocated unconditionally and therefore untouched by this flag. The
// hostname side-table part of that cost is tracked separately in
// beads-yjp.1.17.
//
// Nothing about the *guest-visible* device model changes either way: the
// offline event-counter comparison against pre-feature main is
// instruction-exact in all three configurations (main, default-off, and
// --network on), so this is purely about not paying for a host backend
// nobody asked for. Anything that wants host networking now asks for it:
// `--network on` (plus `--wfc on` for WFC DNS redirection), or an explicit
// `[network] enabled = true` in game.toml.
struct NdsNetworkOptions {
    bool enabled = false;
    std::string backend = "slirp";  // "slirp" (default), "replay" (Wiimmfi
                                     // M8), or, if built with
                                     // NDS_ENABLE_PCAP_BACKEND, "pcap"
    std::string pcap_adapter;       // backend == "pcap": empty = auto-select
    bool wfc_enabled = false;
    NdsWfcProvider wfc_provider{};
    // [network.wfc] clear_crt_errno_addr: guest CRT errno word zeroed on
    // every AP association (0 = off). Title-specific stale-ERANGE 52200
    // reconnect workaround -- see NdsWifiNetworkConfig::
    // wfc_clear_crt_errno_addr (wifi_net.h) for the full story.
    uint32_t wfc_clear_crt_errno_addr = 0;

    // ---- Wiimmfi M8: capture/replay at the Ethernet backend boundary ----
    std::string capture_out;       // --net-capture-out; empty = no live
                                     // recording
    std::string capture_in;        // --net-capture-in; required when
                                     // backend == "replay"
    bool capture_raw = false;      // --net-capture-raw; opts OUT of
                                     // sanitize-by-default
    bool capture_no_pcap = false;  // --net-capture-no-pcap; opts out of the
                                     // Wireshark-openable sibling file
    std::string capture_scenario;  // --net-capture-scenario; free-form
                                     // human label stored in the capture
                                     // header, e.g. "dhcp"
};

// Netplay (net/online_lobby.h): local wireless with the members of an
// online lobby. [online] in game.toml, --netplay* flags. Builds without
// NDS_ONLINE ignore it.
struct NdsOnlineOptions {
    bool enabled = false;
    bool direct = true;      // Online: direct connections; false: Online (relay)
    std::string lobby_url;   // empty = no online netplay at all
    std::string stun_server; // host[:port] for Online (direct); empty = direct is not offered
    std::string game_name;   // lobby list filter; empty = the ROM game code
    std::string lobby_name;  // empty = "<host's name>'s lobby"
    bool sign_in = false;    // --netplay-sign-in on: sign in at startup
    std::string join;        // --netplay-join ID|first
};

struct NdsLocalWirelessOptions {
    bool enabled = false;
    uint16_t base_port = 26710;
    // Latency lab: every received datagram
    // is held for delay_ms (+ up to jitter_ms) before the guest sees it, and
    // loss_pct of them are dropped. Applied on receive, so running both
    // instances with the same delay gives a round trip of 2 x delay_ms.
    uint32_t delay_ms = 0;
    uint32_t jitter_ms = 0;
    uint32_t loss_pct = 0;
    // Runners on the local network do not wait for each other, like lobby
    // members: a host waits only reply_budget_us for MP replies and takes a
    // late one as the reply to a later MP cmd, a client never waits for the
    // host's frames, and the radio stays awake. Off: both wait up to 25 ms
    // for every frame, so everyone runs at the slowest machine's pace. Use
    // the same setting on every machine.
    bool late_replies = true;
    uint32_t reply_budget_us = 2000;
    // Keep the guest radio powered while the transport is open: a DS host
    // sleeps between beacons and a station after its post-beacon window,
    // and the auth/assoc handshake only fits inside one wake window when
    // replies take microseconds. With real latency, frames wait for the
    // next wake-up and the join times out.
    bool stay_awake = false;
    // Link: lan (default) finds runners on the local network by broadcast
    // and other instances on this machine; loopback only the latter.
    bool lan = true;
    // Runners to contact directly (host or host:port, port defaulting to
    // base_port), for networks that drop broadcast. Lan link only.
    std::vector<std::string> peers;
    NdsOnlineOptions online;
};

struct NdsMphPrimeControlBindings {
    std::string move_forward = "W";
    std::string move_back = "S";
    std::string move_left = "A";
    std::string move_right = "D";
    std::string jump = "Space";
    std::string morph_ball = "Left Ctrl";
    std::string boost_zoom = "Left Shift";
    std::string scan_visor = "C";
    std::string ui_left = "Q";
    std::string ui_right = "E";
    std::string ui_ok = "F";
    std::string shoot = "Mouse Left";
    std::string scan_shoot = "Mouse Right";
    std::string beam = "Mouse 5";
    std::string missile = "Mouse 4";
    std::string weapon1 = "1";
    std::string weapon2 = "2";
    std::string weapon3 = "3";
    std::string weapon4 = "4";
    std::string weapon5 = "5";
    std::string weapon6 = "6";
    std::string virtual_stylus = "None";
    std::string menu = "V";
};

// Gamepad bindings for the same Prime Controls actions, using pad button
// names ("Pad A", "Pad RB", "Pad RT", "Pad R3", "Pad Up", ... or "None").
// melonPrimeDS ships no controller bindings at all, so this layout is our
// own dual-stick adaptation of its keyboard/mouse scheme.
NdsMphPrimeControlBindings nds_default_mph_pad_bindings();

struct NdsVirtualStylusOptions {
    // Default-on lower-screen pointer helper: hold key/pad_hold to show the
    // cursor, move it with relative mouse motion or the right stick, and tap
    // with mouse left / pad_tap. Title-specific control layers may suppress
    // this when they own the same inputs.
    bool enabled = true;
    std::string binding = "None";
    std::string tap_binding = "None";
    std::string pad_hold_binding = "Pad LT";
    std::string pad_tap_binding = "Pad A";
    uint16_t sensitivity = 20;      // 10%..400%
    uint16_t pad_sensitivity = 100; // 10%..400%
};

// [paths] from the player's settings.toml. Empty means "use the default".
// Relative paths are relative to the data directory.
struct NdsSettingsPaths {
    std::string rom;
    std::string bios;
    std::string save;
};

// [[game.releases]]: a known release of the title. Its id names the folder
// the player's ROM is unpacked to (<data>/assets/<id>).
struct NdsRelease {
    std::string id;
    std::string name;
    std::string sha1;
};

struct NdsFrontendOptions {
    // Optional exact cartridge identity from [game]. When present, every
    // title-owned setting in this config is rejected for any other ROM.
    std::string expected_rom_sha1;
    std::vector<NdsRelease> releases;
    // Display name from [game].name (runtime settings menu title).
    std::string game_name;
    // Window icon, 256x256 RGBA8 (empty = the platform default). Taken from
    // the cartridge banner by main.cpp; see rom_icon.h.
    std::vector<uint8_t> window_icon_rgba;
    // [game].app_name: the per-title data directory's name (player_launch.h).
    std::string app_name;
    // [title]: values for the title's own settings (title_settings.h), in
    // file order; a later file's entry for the same key wins. Applied by the
    // frontend, which knows which keys the title registered.
    std::vector<std::pair<std::string, int>> title_settings;
    NdsSettingsPaths paths{};
    // [display] discrete_gpu: on hybrid-graphics laptops, run on the discrete
    // GPU. Consumed by the player launch only.
    bool discrete_gpu = true;
    NdsScreenLayout screen_layout = NdsScreenLayout::Stacked;
    NdsFullscreenMode fullscreen = NdsFullscreenMode::Off;
    // Host presentation geometry ([display] window_mode / scaling). The
    // defaults reproduce the historical SDL path: an aspect-correct,
    // pixel-perfect integer fit. Both are live-adjustable from the runtime
    // menu and never touch guest-visible bytes.
    NdsWindowMode window_mode = NdsWindowMode::Letterbox;
    NdsScalingFilter scaling = NdsScalingFilter::Integer;
    // Zero preserves the standalone runner's historical 2x sizing. Title
    // launchers can request 1..8x with display-DPI-aware desktop fitting.
    uint8_t window_scale = 0;
    // [display] window_width / window_height: the last windowed size, in
    // logical (SDL window) units, written back when a resize settles and
    // restored at launch. Zero means none saved. Only the one-window layouts
    // use it.
    int window_width = 0;
    int window_height = 0;
    // [controls] keyboard_bindings (12 scancodes, as --keyboard-bindings),
    // changed from the Options pages' keyboard rows; --keyboard-bindings
    // takes priority (custom_keyboard_bindings: not loaded, not changeable).
    NdsButtonBindings keyboard_bindings = kNdsDefaultKeys;
    bool custom_keyboard_bindings = false;
    // [controls] fast_forward_key: the SDL scancode held to fast-forward
    // (43, Tab, by default), changed from the Options pages too.
    int fast_forward_key = 43;
    NdsButtonBindings gamepad_bindings = kNdsDefaultPad;
    bool custom_gamepad_bindings = false;
    // Face buttons by position (kNdsPositionalPad) rather than by label.
    // Live-adjustable from the runtime menu; custom bindings take priority.
    bool gamepad_positional = false;
    NdsStartupMode startup_mode = NdsStartupMode::Preserve;
    NdsBootMode boot_mode = NdsBootMode::Lle;
    // Opt-in synthesized firmware image (no firmware dump). Forces direct
    // boot — the generated image carries no boot code — and the runner
    // refuses any other pairing rather than silently switching paths.
    bool generated_firmware = false;
    // Opt-in vendored FreeBIOS (no BIOS dumps): a real BSD-2-Clause BIOS
    // reimplementation executed through its own recompiled banks. It cannot
    // boot the firmware menu, so it also requires --boot direct.
    bool freebios = false;
    // Wiimmfi: which of several concurrently-run instances this process is
    // (--instance-index CLI flag / [system] instance_index game.toml key).
    // 0 (the default) is a deliberate no-op everywhere this is consumed:
    // the owner wants instance 0 to stay byte-for-byte LLE-faithful, so the
    // guest reads its console MAC straight off the real firmware dump over
    // SPI, unperturbed, exactly like a physical console. A nonzero index
    // perturbs the in-memory firmware image's MAC (see main.cpp's
    // apply_instance_mac(), mirroring melonDS's own multi-instance MAC
    // scheme) so two instances booted from the same firmware dump present
    // different console identities to Wiimmfi/WFC and can see each other.
    uint32_t instance_index = 0;
    // beads-yjp.16: the DS firmware console nickname, which games surface as
    // the player's default name and which WFC/Wiimmfi shows to peers.
    // Applied to the IN-MEMORY firmware image on every boot (main.cpp, via
    // nds_apply_player_name) so it works identically for a retail dump and a
    // generated image. Empty (the default) is a deliberate no-op: a dump
    // keeps its console's real nickname, a generated image keeps
    // "ndsrecomp". Sources, lowest to highest precedence: game.toml
    // [system] player_name, NDS_PLAYER_NAME, --player-name.
    std::string player_name;
    // Firmware language (user settings +0x64 bits 0-2), applied to the
    // in-memory image alongside player_name. Preserve (the default) is a
    // no-op. Sources, lowest to highest precedence: game.toml [system]
    // language, NDS_LANGUAGE, --language.
    NdsFirmwareLanguage firmware_language = NdsFirmwareLanguage::Preserve;
    uint8_t adaptive_screens = NDS_ADAPTIVE_NONE;
    // Title-owned capability mask. A requested screen must be present here;
    // unsupported adaptive output fails closed instead of stretching pixels.
    uint8_t adaptive_supported = NDS_ADAPTIVE_NONE;
    uint16_t adaptive_max_width[2] = {256, 256};
    // The width follows the window's aspect each frame, up to
    // adaptive_max_width, while the title wants it (title_settings.h,
    // nds_title_set_wide_query); 256 otherwise.
    bool adaptive_dynamic = false;
    // Optional title-owned compositor repair for cylindrical sky geometry.
    // This is deliberately separate from generic adaptive output: most games
    // should leave the heuristic off.
    bool adaptive_skybox_fill = false;
    // Re-anchor transparent text-tile HUD bands over a wide 3D scene. This
    // remains title-owned because arbitrary 2D backgrounds are not safe to
    // split or reposition.
    bool adaptive_hud_anchor = false;
    // Width of the authored center HUD band that stays centered. Pixels on
    // either side are anchored to the corresponding wide edge.
    uint16_t adaptive_hud_center_width = 64;
    // Keep adaptive-capable output at the requested host width while centering
    // the native composite. Intended for titles with unaudited widened 3D
    // projection/culling edge cases.
    bool adaptive_center_native = false;
    // Rebuild the guest's own frusta at the adaptive width instead of widening
    // only the host's full-screen viewport. Title-owned: the patch sites are
    // per-image guest addresses, so this is meaningless without a title that
    // implements it.
    bool adaptive_guest_culling = false;
    // Center only simple low-polygon 3D frames. This lets title configs
    // contain menu/cinematic projection edge cases without disabling adaptive
    // wide gameplay.
    uint32_t adaptive_center_max_polygons = 0;
    // Host presentation quality; neither changes guest-visible framebuffer
    // bytes. Accelerated HD anti-aliasing resolves real 3D subpixel samples
    // while holding the native 2D/HUD coordinate fixed. Other presentation
    // paths retain the reconstruction filter.
    uint8_t supersampling = 1;  // 1x..4x presentation reconstruction
    uint8_t antialiasing = 0;   // 0/2/4/8 samples per output pixel
    // Internal-resolution (HD) 3D scaling, 1x..16x. This is pre-composition:
    // it raises the 3D engine's sample
    // density. It still alters no guest-visible bytes, because every
    // faithful consumer reads the native surface the same render pass
    // point-samples out of the scaled raster. Requires the accelerated
    // renderer; ignored by the software floor.
    uint8_t internal_resolution = 1;
    // Automatic 3D scale, as a percentage of the presented rect's own pixel
    // density: 100 renders 3D at the screen's resolution, less is coarser,
    // more supersamples. 0 = off (internal_resolution is used as is). The
    // last source (TOML < env < CLI) that names either option wins: setting
    // internal_resolution clears this and pins the multiplier.
    uint16_t resolution_scale = 0;
    // Single-screen layout: the other LCD beside the main one, as a percent
    // of its size, kNdsMinSecondScreenSize..kNdsMaxSecondScreenSize.
    uint8_t second_screen_size = 30;
    // Android dual-screen handhelds: the bottom LCD on the device's second
    // built-in display (android_second_display.h); off keeps the game on one.
    bool second_display = true;
    // On-screen frame rate, in the top-left of the shown screen.
    bool show_fps = false;
    // Blends 3D images for games drawing below the DS frame rate, at the cost
    // of showing 3D one DS frame later. See gpu3d_interp.h.
    bool smooth_3d = false;
    // [discord]: Rich Presence (discord_rpc.h). application_id (game.toml)
    // names the Discord application, empty = off; activity is the player's
    // switch; large_image an asset key (or https URL) to show with it, empty
    // = the application's own icon.
    std::string discord_application_id;
    std::string discord_large_image;
    bool discord_activity = true;
    // [companion]: the companion app (companion.h), in builds with
    // NDS_COMPANION. server_url and game_id (game.toml) name the server and
    // the title there; either empty = off. enabled is the player's switch.
    std::string companion_server_url;
    std::string companion_game_id;
    bool companion_enabled = true;
    // [system] check_for_updates (--no-update-check): false keeps the
    // self-updater (title_update.h) from contacting the release host.
    bool check_for_updates = true;
    // Texture upscaling factor, 1 (off), 2, or 4. Filters each decoded DS
    // texture once on a cache miss; independent of internal_resolution, but
    // only worth enabling alongside it.
    uint8_t texture_upscale = 1;
    // Extra presented host frames between DS frames. Purely a presentation
    // knob: see NdsFrameInterpolation. Blend is ignored (with a one-time
    // notice) whenever the direct OpenGL top-screen presenter is active,
    // because that path owns the swap and has no offscreen texture to blend.
    NdsFrameInterpolation frame_interpolation = NdsFrameInterpolation::Off;
    // Optional host FPS-control transport. This stays default-off and is
    // selected by a title launcher; deterministic/headless routes never
    // synthesize mouse input.
    bool relative_mouse_touch = false;
    uint16_t relative_mouse_sensitivity = 100;  // 10%..400%
    uint8_t audio_volume = 100;  // 0..100, host output only
    // Percent of audio_volume while fast-forwarding; 0 discards turbo audio.
    uint8_t audio_fast_forward_volume = 100;
    bool audio_muted = false;
    bool relative_mouse_invert_y = false;
    // Active-high frontend pressed-bit mask (same layout as key_bit()).
    uint16_t relative_mouse_fire_mask = 0;
    bool mph_prime_controls = false;
    NdsVirtualStylusOptions virtual_stylus{};
    // Single-screen layout: key that toggles the shown LCD between the main
    // screen and the other one ([controls] screen_toggle).
    std::string screen_toggle_binding = "Grave";
    // Default-off compatibility switch for titles that want relative mouse
    // capture to persist across separate top/bottom presentation windows.
    bool mph_prime_unified_window_focus = false;
    uint16_t mph_virtual_stylus_sensitivity = 20;  // 10%..400%
    // Right-stick camera speed for Prime Controls on a gamepad (percent of
    // the built-in full-deflection turn rate). The left stick always maps
    // to the D-pad; the right stick and triggers only act on titles where
    // Prime Controls is active.
    uint16_t mph_pad_aim_sensitivity = 100;       // 10%..400%
    NdsMphPrimeControlBindings mph_bindings{};
    NdsMphPrimeControlBindings mph_pad_bindings =
        nds_default_mph_pad_bindings();
    // Internal exact-ROM capability selected after cartridge verification.
    // MPH consumes unbounded host deltas through its native aim fields.
    bool relative_mouse_direct_aim = false;
    NdsCartridgeSaveConfig cartridge_save{};
    NdsNetworkOptions network{};
    NdsLocalWirelessOptions local_wireless{};
    NdsPerfGovernorMode perf_governor_mode = NdsPerfGovernorMode::Auto;
    // Populated only after the cartridge identity is verified. This directory
    // is already per-ROM; input events never supply arbitrary filenames.
    std::string savestate_directory;
    std::string savestate_build_id;
    std::string savestate_rom_sha1;
    // Optional launcher-owned settings file. Runtime-only menu changes update
    // the existing key/value file when the launcher passes this path.
    std::string runtime_settings_path;
    // The player's settings.toml. When set, every runtime menu change is
    // written back to it (nds_update_settings_file).
    std::string settings_path;
};

// Parse [display] settings from a game TOML. Missing [display] is valid.
// Returns false for an unreadable file or an invalid recognized value.
bool nds_load_frontend_config(const std::string& path,
                              NdsFrontendOptions* options,
                              std::string* error);
// Same, from TOML text already in memory (the title config embedded in the
// executable).
bool nds_load_frontend_config_text(const std::string& text,
                                   NdsFrontendOptions* options,
                                   std::string* error);
// Layer the player's settings.toml over `options`. Title-owned sections
// ([game], [cartridge]) are ignored here; [paths] is only read here.
bool nds_load_settings_file(const std::string& path,
                            NdsFrontendOptions* options,
                            std::string* error);
// One key of a settings file. `value` is TOML source text (quote strings with
// nds_toml_string); `remove` deletes the key instead.
struct NdsSettingUpdate {
    NdsSettingUpdate(std::string section_name, std::string key_name,
                     std::string toml_value, bool remove_key = false)
        : section(std::move(section_name)), key(std::move(key_name)),
          value(std::move(toml_value)), remove(remove_key) {}
    std::string section;
    std::string key;
    std::string value;
    bool remove;
};
// Edit keys in place, keeping comments, ordering and every other line. Keys
// not in the file are added to their section, created if needed. The file is
// replaced atomically.
bool nds_update_settings_file(const std::string& path,
                              const std::vector<NdsSettingUpdate>& updates,
                              std::string* error);
// The same on a thread of its own, once no more edits came for a second (five
// at most): a file on a slow card takes longer than a frame. Failures go to
// stderr. nds_flush_settings_file() returns with everything written; call it
// before the process can go away.
void nds_queue_settings_update(const std::string& path,
                               const std::vector<NdsSettingUpdate>& updates);
void nds_flush_settings_file();
void nds_stop_settings_writer();  // the same, and ends the thread
#if defined(__SWITCH__)
void nds_stop_title_updater();  // cuts off its requests, and ends its threads
#endif
std::string nds_toml_string(const std::string& value);
bool nds_parse_screen_layout(const std::string& value,
                             NdsScreenLayout* out);
bool nds_parse_fullscreen_mode(const std::string& value,
                               NdsFullscreenMode* out);
// letterbox | stretch | original (aliases: fit, 1:1, native).
bool nds_parse_window_mode(const std::string& value, NdsWindowMode* out);
// integer | bilinear (aliases: pixel-perfect, linear).
bool nds_parse_scaling_filter(const std::string& value,
                              NdsScalingFilter* out);
enum class NdsFullscreenOverrideError : uint8_t {
    None,
    Environment,
    CommandLine,
};
// Apply the two process-level fullscreen sources after TOML has populated
// `options`. Environment wins over TOML and CLI wins over environment.
bool nds_apply_fullscreen_overrides(
    NdsFrontendOptions* options, const std::string& cli_fullscreen,
    NdsFullscreenOverrideError* error);
bool nds_parse_startup_mode(const std::string& value,
                            NdsStartupMode* out);
bool nds_parse_boot_mode(const std::string& value, NdsBootMode* out);
// preserve, system, or a language name / ISO 639-1 code: japanese|ja,
// english|en, french|fr, german|de, italian|it, spanish|es, chinese|zh.
bool nds_parse_firmware_language(const std::string& value,
                                 NdsFirmwareLanguage* out);
// 0..255 (fits the byte-wise MAC perturbation in main.cpp's
// apply_instance_mac(), which wraps mod-256 exactly like melonDS's own u8
// arithmetic -- see that function's comment for why a wider range would
// still be harmless but is rejected anyway, to keep bad CLI input loud).
bool nds_parse_instance_index(const std::string& value, uint32_t* out);
bool nds_parse_adaptive_screens(const std::string& value, uint8_t* out);
bool nds_parse_widescreen_width(const std::string& value, uint16_t* out);
bool nds_parse_supersampling(const std::string& value, uint8_t* out);
bool nds_parse_antialiasing(const std::string& value, uint8_t* out);
bool nds_parse_internal_resolution(const std::string& value, uint8_t* out);
// 10..1000 (percent).
bool nds_parse_resolution_scale(const std::string& value, uint16_t* out);
// The second screen's size range, in percent: the inset is always shown in
// the single layout, from a tenth of the main screen up to its full size.
inline constexpr uint8_t kNdsMinSecondScreenSize = 10;
inline constexpr uint8_t kNdsMaxSecondScreenSize = 100;
// kNdsMinSecondScreenSize..kNdsMaxSecondScreenSize (percent).
bool nds_parse_second_screen_size(const std::string& value, uint8_t* out);
bool nds_parse_gamepad_layout(const std::string& value, bool* positional);
bool nds_parse_texture_upscale(const std::string& value, uint8_t* out);
bool nds_parse_frame_interpolation(const std::string& value,
                                   NdsFrameInterpolation* out);
bool nds_parse_on_off(const std::string& value, bool* out);
bool nds_parse_mouse_sensitivity(const std::string& value, uint16_t* out);
bool nds_parse_mouse_fire_key(const std::string& value, uint16_t* out);
bool nds_set_mph_prime_binding(NdsFrontendOptions* options,
                               const std::string& action,
                               const std::string& value);
bool nds_set_mph_prime_pad_binding(NdsFrontendOptions* options,
                                   const std::string& action,
                                   const std::string& value);
bool nds_parse_cartridge_save_type(const std::string& value,
                                   NdsCartridgeSaveType* out);
// Strict dotted-quad IPv4 ("a.b.c.d", each octet 0..255, no leading zeros
// beyond a single "0", no surrounding whitespace). *out is host byte
// order. Used for game.toml's [network.wfc] dns_server and the
// --wfc-provider CLI flag's raw-IP form.
bool nds_parse_ipv4(const std::string& value, uint32_t* out);
bool nds_parse_network_backend(const std::string& value, std::string* out);
bool nds_parse_local_wireless_base_port(const std::string& value,
                                        uint16_t* out);
// The latency-lab flags shared by the dev CLI and player mode:
// --local-wireless-delay-ms 0..2000, --local-wireless-jitter-ms 0..2000,
// --local-wireless-loss-pct 0..100, --local-wireless-late-replies on|off,
// --local-wireless-reply-budget-us 0..25000,
// --local-wireless-stay-awake on|off. True if `flag` is one of them.
bool nds_is_local_wireless_tuning_flag(const std::string& flag);
// Parses one of those flags into `out`. On failure *error names the range.
bool nds_parse_local_wireless_tuning(const std::string& flag,
                                     const std::string& value,
                                     NdsLocalWirelessOptions* out,
                                     std::string* error);
const char* nds_screen_layout_name(NdsScreenLayout value);
const char* nds_fullscreen_mode_name(NdsFullscreenMode value);
const char* nds_window_mode_name(NdsWindowMode value);
const char* nds_scaling_filter_name(NdsScalingFilter value);
const char* nds_startup_mode_name(NdsStartupMode value);
const char* nds_boot_mode_name(NdsBootMode value);
const char* nds_firmware_language_name(NdsFirmwareLanguage value);
const char* nds_adaptive_screens_name(uint8_t value);
const char* nds_frame_interpolation_name(NdsFrameInterpolation value);

int nds_run_interactive_frontend(const NdsFrontendOptions& options);

// The console's power-on reset (the runner's boot), which the frontend runs
// between frames, e.g. after a title menu imported a save (title_save.h).
void nds_frontend_set_reset(std::function<void()> reset);

// Request the interactive frontend's normal SDL quit path. Debug-driven
// scenario harnesses use this instead of TerminateProcess so runtime teardown
// (including compiler profile-data flushing) completes normally.
bool nds_frontend_request_exit();

// Live frontend counters for the play-mode debug surface (`frontend_stats`).
// Cumulative since frontend start; a client samples twice and derives fps /
// phase shares over its own window. Zeros (active=0) when no frontend runs.
// Written and read on the frontend thread only (debug_pump() safe point).
struct NdsFrontendLiveStats {
    int active;
    uint64_t frames;          // presented frames
    uint64_t emu_ticks;       // cumulative emulation phase (perf ticks)
    uint64_t present_ticks;   // cumulative present phase
    uint64_t adaptive_ticks;  // adaptive framebuffer composition
    uint64_t upload_ticks;    // host texture uploads
    uint64_t draw_ticks;      // renderer clear/copy work
    uint64_t swap_ticks;      // window presents
    uint64_t drain_ticks;     // cumulative audio-drain phase
    uint64_t now_ticks;       // performance counter at query time
    uint64_t freq;            // performance frequency (ticks/second)
    uint64_t underruns;       // audio underruns so far
    // Frame interpolation split of `frames`. real_presents counts host
    // presents carrying a completed DS frame (so it tracks `frames`);
    // synthetic_presents counts interpolated presents, which advance no guest
    // state at all. synthetic_presents stays 0 unless blend mode is both
    // requested and active, which makes it a direct harness assertion.
    uint64_t real_presents;
    uint64_t synthetic_presents;
    // Optional CPU/main handoff. Prefix overlap is the wall intersection with
    // presentation BEFORE the first blocking GL request, not measured CPU time.
    // Worker cycle totals are their own thread domain; process CPU is primary.
    uint8_t cpu_render_handoff;
    uint64_t cpu_frames_produced;
    uint64_t presented_job;
    uint64_t presented_system_timestamp;
    uint64_t cpu_worker_cycles;
    uint64_t cpu_main_requests;
    uint64_t cpu_overlap_ticks;
    uint64_t cpu_overlap_frames;
    uint64_t cpu_prefix_cycles;
    uint8_t perf_governor_stage;
    uint32_t perf_governor_over_frames;
    uint32_t perf_governor_under_frames;
    // Stage 2 is being held because this machine flapped out of it (see
    // NdsPerfGovernorConfig::flap_engage_limit).
    uint8_t perf_governor_held;
    // Terminal: a stage could not be applied, so the governor stopped.
    uint8_t perf_governor_apply_failed;
    uint64_t perf_governor_transitions;
};
void nds_frontend_live_stats(NdsFrontendLiveStats* out);

// Presentation-only timing, explicitly armed/reset by the diagnostic command.
// Reuses existing frontend clocks; never installs a guest instruction hook.
struct NdsFrontendPacingStats {
    bool armed;
    uint64_t frequency;
    uint64_t samples;
    uint64_t max_interval_ticks;
    uint64_t max_emu_ticks;
    uint64_t max_present_ticks;
    uint64_t work_over_budget;
    // <=17, <=20, <=25, <=33.334, <=50, >50 milliseconds.
    uint64_t interval_buckets[6];
    // 250-us bins [i*250,(i+1)*250), final bin >=64ms. These use
    // existing clocks and are only collected while the diagnostic is armed.
    uint64_t work_histogram[257];
    uint64_t interval_histogram[257];
    uint64_t work_samples;
    uint64_t work_at_most_13300us;
};
void nds_frontend_pacing_stats(NdsFrontendPacingStats* out, bool reset);

// SDL-event injection and counters for play-mode TCP validation. These
// commands intentionally enter through the frontend's normal event path, so
// game-specific input layers such as MPH Prime Controls are exercised the same
// way as real host input.
struct NdsFrontendInputDebugState {
    int active;
    int mph_prime_controls_available;
    int mph_prime_controls_active;
    int virtual_stylus_available;
    int virtual_stylus_active;
    int virtual_stylus_tap_held;
    int relative_mouse_captured;
    uint16_t keyboard_pressed;
    uint16_t mouse_pressed;
    uint16_t mph_prime_pressed;
    uint16_t stick_pressed;
    int pad_engaged;
    uint64_t pad_aim_writes;
    uint16_t published_key_mask;
    uint64_t relative_direct_writes;
    uint64_t mph_prime_key_downs;
    uint64_t mph_prime_mouse_downs;
    uint64_t debug_key_events;
    uint64_t debug_mouse_button_events;
    uint64_t debug_mouse_motion_events;
    uint64_t debug_touch_events;
    uint64_t debug_capture_events;
    uint64_t debug_release_events;
    uint64_t debug_event_errors;
    uint32_t debug_last_key_scancode;
    int virtual_stylus_x;
    int virtual_stylus_y;
    uint32_t top_window_id;
    uint32_t bottom_window_id;
    int bottom_content_left;
    int separate;
};

// `shift` sets the Shift modifier on the synthesized event. The savestate
// hotkeys distinguish load (bare F<slot>) from save (Shift+F<slot>) on it, so
// without it the debug surface can only ever load.
bool nds_frontend_debug_key(const char* key_name, bool down,
                            bool shift = false);
bool nds_frontend_debug_mouse_button(uint8_t button, bool down);
bool nds_frontend_debug_mouse_motion(int dx, int dy);
bool nds_frontend_debug_touch(uint16_t x, uint16_t y, bool down);
bool nds_frontend_debug_capture_mouse();
bool nds_frontend_debug_release_mouse();
void nds_frontend_input_debug_state(NdsFrontendInputDebugState* out);

// Opt-in visual-artifact observer for the interactive TCP surface. A partial
// black band is a run of 8..191 nearly-all-black top-screen rows; full-black
// frames are excluded because fades legitimately produce them. Observation is
// disabled until `black_band_scan` arms it, so normal perf runs pay nothing.
struct NdsFrontendBlackBandCapture {
    int enabled;
    int has_capture;
    uint64_t scanned_frames;
    uint64_t band_frames;
    uint64_t worst_frame;
    uint64_t worst_system_timestamp;
    uint32_t worst_start_row;
    uint32_t worst_row_count;
    uint32_t top_pixels[256 * 192];
};
void nds_frontend_black_band_scan(bool enabled, bool reset);
void nds_frontend_black_band_capture(NdsFrontendBlackBandCapture* out);

// ---- Presented-frame digest ring -----------------------------------------
// Always-on FROM PROCESS START whenever NDS_FRAME_HASH=1 is in the
// environment: every presented real frame appends a digest of the exact
// surfaces handed to the presenter (plus the HD layer surfaces the presenter
// consumes) to a ring. A probe QUERIES the window it cares about; it never
// arms recording, so no frame between launch and probe attach is unobserved.
//
// This is the bit-exactness rail for compositor work: two builds launched from
// the same savestate must produce the same digest for the same frame index.
// The hash itself costs ~0.3 ms/frame at 21:9 + HD, so the env gate keeps it
// out of measured runs.
struct NdsFrontendFrameDigest {
    uint64_t frame;             // shown_frames at present time
    uint64_t top_hash;
    uint64_t bottom_hash;
    uint64_t hd_hash;           // 0 when no HD surfaces were emitted
    uint32_t top_width;
    uint32_t bottom_width;
    uint32_t flags;             // bit0 direct-present, bit1 HD valid
    // Bumped by every successful savestate load. The alignment key between two
    // independently launched processes: `frame` is wall-clock dependent, the
    // (epoch, position-within-epoch) pair is not.
    uint32_t epoch;
};
enum NdsFrontendFrameDigestFlags : uint32_t {
    NDS_FRAME_DIGEST_DIRECT_PRESENT = 1u << 0,
    NDS_FRAME_DIGEST_HD = 1u << 1,
};
bool nds_frontend_frame_digest_enabled();
// Total digests appended since process start (monotonic; the ring keeps the
// most recent NDS_FRONTEND_FRAME_DIGEST_RING of them).
uint64_t nds_frontend_frame_digest_count();
// Copies up to `max` digests whose sequence index is in [from, from + max).
// Returns the number copied; 0 when the window has already been evicted.
uint32_t nds_frontend_frame_digests(uint64_t from, uint32_t max,
                                    NdsFrontendFrameDigest* out);
