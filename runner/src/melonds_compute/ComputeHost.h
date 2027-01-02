// Host-context owner for the opt-in melonDS compute renderer.
// GPL-3.0-or-later; see THIRD_PARTY_ATTRIBUTION.md.
#pragma once
#include <cstdint>
#include <vector>
#include "../gpu2d.h"
#include "../frontend_window_size.h"

struct SDL_Window;
struct NdsGpu2dDirectFrame;

struct NdsComputePresentTicks {
    unsigned long long upload = 0;
    unsigned long long draw = 0;
    unsigned long long swap = 0;
    bool diagnostic = false;
    unsigned long long setup = 0;
    unsigned long long error = 0;
};

// Borrowed pointers refer to an OWNED frontend packet, not reusable device
// surfaces. Texture objects belong to the main GL owner and cannot be replaced
// by another producer request until this presentation has finished.
struct NdsComputePresentationFrame {
    NdsGpu2dDirectFrame direct{};
    NdsGpu2dHdFrame hd{};
    uint32_t hires_texture{};
    uint32_t native_texture{};
    uint8_t scale{1};
    bool has_direct{}, has_hd{};
};

// Two implementations sit behind this API, selected at build time:
// ComputeHost.cpp (OpenGL 4.3: COMPUTE and OPENGL) and src/plume/PlumeHost.cpp
// (Plume: Vulkan, or D3D12 on Windows). The frontend drives either unchanged.
bool nds_compute_host_start(SDL_Window* presentation_window = nullptr);
bool nds_compute_host_make_current();
bool nds_compute_host_has_visible_context();
// Whether this host's presenter composes the 3D layer itself, from the
// renderer's GPU surfaces (the OBJ-only direct path and the HD path). When it
// does not, the 2D compositor must keep the 3D layer in the CPU frame, and HD
// layer surfaces would only be emitted to be ignored.
bool nds_compute_host_composes_3d();
// Whether the OBJ-only direct path (no CPU composite at all) can be used: it
// needs the native 3D surface on the GPU. The GL host has one; the Plume host
// keeps native 3D on the CPU (soft renderer) and composes only HD frames.
bool nds_compute_host_presents_direct();
// What the 3D raster is sized by, from [display]: `percent` of the presented
// rect (resolution_scale; 0 = off) or else `fixed_scale` x native
// (internal_resolution). Only the Plume host uses it, and takes the rect's
// exact size rather than a whole multiple; the GL renderers' integer scale
// comes from nds_gpu3d_set_internal_scale as before.
void nds_compute_host_set_raster_request(unsigned percent, unsigned fixed_scale);
// Where the host may keep files between runs (a pipeline cache). Before
// nds_compute_host_start.
void nds_compute_host_set_cache_directory(const char* directory);
// Observer only: the actual last swapped top-window image, in top-down
// 0xFFRRGGBB order. Does not re-render or advance emulation. Never used by
// ordinary presentation, capture hardware or performance measurements.
bool nds_compute_host_read_presented(std::vector<uint32_t>& pixels,
                                      unsigned& width, unsigned& height);
// A screenshot of the main view as presented, at its size in the window:
// the next frame is also drawn apart into the game (without the 2D in front
// of the 3D) and the UI (that 2D, the inset, the fixed-size layer and the
// overlay, straight alpha), and read back; take_capture hands them over once (RGBA8, top-down) and is
// false until then. Hosts that cannot (or a frame without HD) never answer:
// the caller falls back after a few frames. Any thread.
void nds_compute_host_request_capture();
bool nds_compute_host_take_capture(std::vector<uint8_t>& game,
                                   std::vector<uint8_t>& ui,
                                   unsigned& width, unsigned& height);
// Presentation geometry for the visible GL window, from [display]
// window_mode / scaling. Takes effect on the next present.
void nds_compute_host_set_present_mode(NdsWindowMode mode,
                                       NdsScalingFilter scaling);
// Fast-forward: a present must not wait for a vblank, or the frame rate
// stays at the display's refresh. Only acted on where vsync blocks.
void nds_compute_host_set_fast_forward(bool enabled);
// Optional host overlay (virtual stylus cursor, notices, chat) for the next
// present: `width` x `height` straight-alpha ARGB, alpha 0 transparent,
// drawn over the image in the same rect. It may be finer than the screen:
// up to nds_compute_host_overlay_max_scale() times 256-or-wider x 192. The
// pointer is read during that present only; pass nullptr to clear.
// `margin_up` and `margin_down` are rows of `height` that lie above and below
// the screen's own (height - margin_up - margin_down of them, 192 at screen
// pixels): the overlay is drawn over the rect grown by them, out into the
// window's bars, for what must sit at the window's edges. `margin_left` and
// `margin_right` are the same for the columns of `width` beside the screen's.
void nds_compute_host_set_overlay(const uint32_t* argb, unsigned width,
                                  unsigned height = 192,
                                  unsigned margin_up = 0,
                                  unsigned margin_down = 0,
                                  unsigned margin_left = 0,
                                  unsigned margin_right = 0);
// How many times finer than the screen an overlay may be (1 = screen
// pixels only).
unsigned nds_compute_host_overlay_max_scale();
// Optional second LCD for the next present, in the nds_single_layout() inset:
// `width` x 192 ARGB at `percent` of the main screen, which moves left to make
// room. The pointer is read during that present only; pass nullptr to clear.
//
// The 3D may be on that LCD instead of the main one (`here`): the raster is
// then sized by the inset. With `composed` too, the host composes the HD frame
// there, `opacity` (of 255) solid when the inset is over the main screen, and
// `argb` is only what goes over it (straight alpha), or nullptr. At percent 0
// the frame still counts as presented, so the CPU does not draw the 3D of an
// LCD nobody sees.
struct NdsComputeInset3d {
    bool here = false;
    bool composed = false;
    unsigned opacity = 255;
};
void nds_compute_host_set_inset(const uint32_t* argb, unsigned width,
                                int percent,
                                const NdsComputeInset3d& inset_3d = {});
// Whether this host can compose the HD frame in the inset at all, and
// whether it can for the next present: the frame (`owned`'s when given, else
// gpu2d's, not consumed) is `width` wide and there is a raster for it. *hd is
// that frame.
bool nds_compute_host_supports_inset_3d();
bool nds_compute_host_inset_3d_ready(const NdsComputePresentationFrame* owned,
                                     unsigned width, NdsGpu2dHdFrame* hd);
// Optional layer image for the next present: `layer` is 256 x 192
// premultiplied-alpha ARGB, drawn over the image into the sub-rectangle
// (x, y, w, h) of its native 256 x 192 middle, given as fractions of it.
// `base` (`width` x 192, the presented width) replaces
// the fallback image for that present (the image without the layer); the
// HD surfaces, if used, must lack it too. Pointers are read during that
// present only; pass nullptr to clear. Hosts that return false from
// nds_compute_host_supports_layer() ignore it.
bool nds_compute_host_supports_layer();
void nds_compute_host_set_layer(const uint32_t* layer, const uint32_t* base,
                                unsigned width, float x, float y, float w,
                                float h);
bool nds_compute_host_present_top(const unsigned int* fallback_pixels,
                                  unsigned short fallback_width,
                                  const NdsGpu2dDirectFrame* direct_frame,
                                  NdsComputePresentTicks* ticks,
                                  unsigned antialiasing = 0,
                                  const NdsComputePresentationFrame* owned = nullptr);
#if defined(__ANDROID__) && defined(NDS_USE_PLUME)
// Plume on Android only: the bottom LCD on a second display's surface
// (android_second_display.h), in a swap chain of its own on the host's
// device. Setting a new window, or nullptr, first waits for every frame in
// flight to the old one and drops its swap chain.
struct ANativeWindow;
void nds_compute_host_set_bottom_window(ANativeWindow* window);
bool nds_compute_host_has_bottom_window();
// Which window takes the HD surfaces and sizes the 3D raster: the bottom one
// while engine A (the 3D) is on the bottom LCD, else the top one. Only one
// of them composes the HD frame, so the other never shows a wrong LCD's.
void nds_compute_host_set_bottom_hd(bool bottom);
// The bottom window's drawable size; false when it has none yet.
bool nds_compute_host_bottom_size(int* width, int* height);
// `width` x 192 ARGB into the bottom window's present rect (the current
// present mode), with an optional overlay as for the top window. With
// nds_compute_host_set_bottom_hd on and the 3D above 1x, the HD frame (from
// `owned` when given) is composed there instead, as on the top window. True
// also when the frame is skipped (no size yet, surface out of date).
bool nds_compute_host_present_bottom(const uint32_t* pixels, unsigned width,
                                     const uint32_t* overlay,
                                     unsigned overlay_width,
                                     unsigned overlay_height,
                                     NdsComputePresentTicks* ticks,
                                     const NdsComputePresentationFrame* owned = nullptr);
#endif
void nds_compute_host_stop();
bool nds_compute_host_active();

// Resolve a GL entry point through the host context. The vendored glad
// loader is generated for GL 4.3 core with no extensions, so anything the
// runner wants that only exists as an ARB extension at that level (notably
// ARB_buffer_storage's glBufferStorage, used for the persistently mapped
// 3D readback buffer) has to come from here rather than from glad. Returns
// nullptr when no context has been created or the driver lacks the entry.
typedef void (*NdsGlProc)(void);
NdsGlProc nds_compute_host_gl_proc(const char* name);

// GL identification strings, captured once when the context comes up. These
// were previously only printed to stderr, which meant a field diagnostics
// bundle could not say which GPU/driver produced it -- the single most
// load-bearing fact when a performance report arrives from a machine nobody
// has access to. Empty strings until a context has been created.
const char* nds_compute_host_gl_renderer();
const char* nds_compute_host_gl_vendor();
const char* nds_compute_host_gl_version();
