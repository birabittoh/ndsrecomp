#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

// ---- Threaded scanline rendering -----------------------------------------
// Per-scanline rendering can run on worker threads driven from a per-line
// latch taken on the scheduler thread. The latch owns every piece of
// renderer-mutable state (BG2/BG3 affine accumulators, the DISPCAPCNT enable
// latch) and the 3D line fetch; workers are pure producers of host pixels.
//
// The renderer still reads guest VRAM, palette and OAM live, so any guest
// write to those regions -- or a VRAMCNT remap -- must not be applied while
// jobs are outstanding. Call nds_gpu2d_memory_fence() before applying such a
// write; it is a single relaxed load in the common case.
//
// See docs/device_work_parallelization.md.
extern std::atomic<uint32_t> nds_gpu2d_jobs_outstanding;
// Non-zero only while a display-capture line has been rendered but its write
// into guest VRAM has not been applied yet. Guest READS of VRAM must fence on
// this; guest writes already fence on nds_gpu2d_jobs_outstanding.
extern std::atomic<uint32_t> nds_gpu2d_staged_captures;
enum NdsGpu2dFenceCause : uint32_t {
    NDS_GPU2D_FENCE_VRAM = 0,
    NDS_GPU2D_FENCE_VRAMCNT,
    NDS_GPU2D_FENCE_PALETTE,
    NDS_GPU2D_FENCE_OAM,
    NDS_GPU2D_FENCE_FRAME,
    NDS_GPU2D_FENCE_PRESENT,
    NDS_GPU2D_FENCE_SLOTS,
    NDS_GPU2D_FENCE_CAPTURE,
    NDS_GPU2D_FENCE_CAUSE_COUNT,
};
const char* nds_gpu2d_fence_cause_name(uint32_t index);
// Blocks until every outstanding line job has been rendered, executing
// unclaimed jobs on the calling (scheduler) thread rather than idling.
void nds_gpu2d_drain(uint32_t cause);
inline void nds_gpu2d_memory_fence(uint32_t cause) {
    if (nds_gpu2d_jobs_outstanding.load(std::memory_order_relaxed) != 0u)
        nds_gpu2d_drain(cause);
}
// Read-side fence: a guest read of VRAM must not observe memory that a staged
// capture write has not been applied to yet.
inline void nds_gpu2d_read_fence() {
    if (nds_gpu2d_staged_captures.load(std::memory_order_relaxed) != 0u)
        nds_gpu2d_drain(NDS_GPU2D_FENCE_CAPTURE);
}
// Startup configuration. Threading is off by default; the inline path is the
// same latch/execute sequence with the execute taken immediately.
void nds_gpu2d_set_threaded(bool enabled, unsigned workers);
bool nds_gpu2d_threaded();
// Helper threads for the adaptive (widened) presentation compositor, which is
// a separate, purely presentation-side per-line pass run at present time --
// not part of the scanline ring. 0 keeps it entirely on the calling thread.
// The calling thread always participates and always waits for completion, so
// this changes only where the work runs, never which frame is presented.
void nds_gpu2d_set_adaptive_workers(unsigned helpers);
unsigned nds_gpu2d_adaptive_workers();
void nds_gpu2d_shutdown_workers();

void nds_gpu2d_reset();
// Console power-off clears both physical front/back buffers without resetting
// GPU register state, matching melonDS GPU::Stop().
void nds_gpu2d_stop();
uint32_t nds_gpu2d_read(uint32_t addr, uint32_t width);
void nds_gpu2d_write(uint32_t addr, uint32_t value, uint32_t width);
void nds_gpu2d_render_scanline(int line);
void nds_gpu2d_render_frame();
void nds_gpu2d_start_frame();
void nds_gpu2d_finish_frame();
// Line-192 hook: auto-clears a latched DISPCAPCNT enable (melonDS
// Unit::VBlank). Called before the 3D engine's VBlank, matching melonDS
// StartScanline order.
void nds_gpu2d_vblank();
const uint32_t* nds_gpu2d_framebuffer(int screen);
// Presentation only: for the next `frames` finished frames, LCD `screen`
// (0 top, 1 bottom) keeps showing the frame shown when the hold began;
// 0 lets it go. Calling it again restarts the count. Any thread. A title
// keeps its own screen up this way while a page of its own covers it.
void nds_gpu2d_hold_screen(int screen, uint32_t frames);
// Engine A's routing for the frame nds_gpu2d_framebuffer() exposes, as the
// scanlines latched it (POWCNT1 bit 15 of the last line), never the live
// register: 0 when engine A ("main") drew the top LCD, 1 for the bottom.
int nds_gpu2d_presented_main_screen();
// The 3D view height (gpu3d.h, nds_gpu3d_request_output_height) of that
// frame on `screen`: above 192 only on engine A's LCD of a Ver+ frame.
int nds_gpu2d_presented_view_height(int screen);
// The 3D view width of that frame on `screen`, given its image's `width`:
// wider than the image only on engine A's LCD when the view is wider than
// the 3D lines (nds_gpu3d_output_view_width).
int nds_gpu2d_presented_view_width(int screen, int width);
// True when neither LCD showed an image in that frame (each engine powered
// off, force-blanked, or in display mode 0) -- a fade or transition frame.
bool nds_gpu2d_presented_both_blank();
// Host-only adaptive presentation surface. Returns the native framebuffer
// with width=256 when no enhanced surface is active for this physical LCD.
const uint32_t* nds_gpu2d_adaptive_framebuffer(int screen, uint16_t* width);
// Of the image the last call for `screen` returned: two calls with the same
// serial returned the same pixels. 0 when not known.
uint64_t nds_gpu2d_adaptive_serial(int screen);
// Title capability for repairing uncovered pixels at a cylindrical skybox
// seam after the host widens the horizontal field of view.
void nds_gpu2d_set_adaptive_skybox_fill(bool enabled);
// Title-audited transparent text HUD composition for wide 3D scenes.
void nds_gpu2d_set_adaptive_hud_anchor(bool enabled,
                                       uint16_t center_width);
// Title-owned escape hatch for adaptive scenes whose widened 3D projection has
// not been audited yet. The presenter still uses the adaptive window width,
// but the source pixels remain a centered native-width composite.
void nds_gpu2d_set_adaptive_center_native(bool enabled);
// Keeps every 2D layer, OBJs included, inside the centred native columns of
// a widened frame (the margins show only 3D), and engine B's screen at its
// native width. For titles whose 2D is authored for 4:3 only.
void nds_gpu2d_set_adaptive_native_2d(bool enabled);
void nds_gpu2d_set_adaptive_center_max_polygons(uint32_t max_polygons);

// Narrow host-only seam used by the accelerated separate-window presenter.
// The eligibility decision is latched at frame start. While active, engine A
// has no guest-visible display-capture consumer, so its CPU framebuffer can
// be replaced by this packed OBJ/HUD description over the GPU-resident 3D
// surface. Any unsupported state keeps the normal CPU compositor/readback.
struct NdsGpu2dDirectFrame {
    const uint32_t* object_pixels;  // RGBA8UI: RGB6/priority + OBJ alpha code
    // Optional 1x192 RGBA32UI scanline parameters: backdrop, BLDCNT/brightness,
    // EVA/EVB/EVY/3D priority, RenderXPos. Object R[6]/G[6] carry window masks.
    const uint32_t* raster_params;
    uint16_t width;
    uint32_t backdrop_color;        // RGB6 channels in bits 0/8/16
    uint16_t bldcnt;
    uint16_t master_bright;
    uint8_t eva;
    uint8_t evb;
    uint8_t evy;
    uint8_t priority_3d;
    uint16_t render_xpos;
};
// Host-only internal-resolution (HD) composite description, emitted by the
// layer compositor at native or adaptive width.
//
// The DS resolves its layer stack per pixel to a "top" and a "below", then
// blends them. Only one layer in that stack -- the 3D layer -- has any extra
// sample density available. So the compositor resolves the stack with the 3D
// layer REMOVED and hands the presenter the top two survivors per native
// pixel; the presenter re-inserts the 3D layer at its own resolution, using
// the same (priority, order) comparison, and finishes the blend.
//
// This is exact rather than an approximation: (priority, order) is a total
// order over the layers -- OBJ 0, BG0/3D 1, BG1..3 2..4, backdrop 5 -- so
// selecting the top two is independent of insertion order, and inserting the
// 3D layer last yields the same pair the CPU path computes.
//
// The 2D layers stay at native density, which is what the hardware draws;
// only the 3D layer gains resolution.
struct NdsGpu2dHdFrame {
    // RG32UI pairs, width x 192: [0] = RGB6 colour (channels at bits
    // 0/8/16), [1] = BLDCNT target in bits 0..5 | BG0 hidden bit 6 |
    // effects enable bit 7 |
    // alpha << 8 | priority << 16 | order << 24. Alpha follows the CPU Pixel
    // convention: 0 = no alpha blend, 1..16 = OBJ alpha, 0xFF = the BLDCNT
    // EVA/EVB pair.
    const uint32_t* top_pixels;
    const uint32_t* below_pixels;
    uint16_t width;
    uint8_t priority_3d;
    uint8_t order_3d;
    uint16_t bldcnt;
    uint16_t master_bright;
    uint8_t eva;
    uint8_t evb;
    uint8_t evy;
    // The hi-res 3D surface is unscrolled, unlike the CPU wide line which has
    // RenderXPos already applied, so the presenter applies it itself.
    uint16_t render_xpos;
    // The view's height in native lines: above 192 (Ver+) the surfaces are
    // its middle 192 rows, and the rows above and below show only the
    // backdrop (`backdrop`, an RGB6 colour as [0]; `backdrop_meta` as [1])
    // with the 3D in front.
    uint16_t height;
    // The same across: a view wider than `width` has the surfaces in its
    // middle `width` columns and the backdrop on either side.
    uint16_t view_width;
    uint32_t backdrop;
    uint32_t backdrop_meta;
    // The surfaces' content: the same number, the same pixels. 0 = unknown.
    uint64_t serial;
};
// Enabled only while internal resolution > 1. Emission costs an extra pair of
// stores per pixel in the adaptive loop, so it stays off at 1x.
void nds_gpu2d_set_hd_emit(bool enabled);
// The physical LCD whose window consumes the HD surfaces (default 0, the
// top). Surfaces are emitted only when engine A is routed to this LCD, so a
// presenter never applies them to the wrong window.
void nds_gpu2d_set_hd_screen(int screen);
// Valid only after nds_gpu2d_adaptive_framebuffer() has run for this frame,
// which is where the surfaces are filled.
bool nds_gpu2d_hd_frame(NdsGpu2dHdFrame* out);
// Same snapshot without the consumption counter bump, for observers (the
// presented-frame digest ring) that must not look like a presenter.
bool nds_gpu2d_hd_frame_peek(NdsGpu2dHdFrame* out);
// The same, and the caller shares the surfaces: nothing is composed into them
// until it lets go. An unchanged frame hands out the same ones again.
struct NdsGpu2dHdSurfaces {
    std::vector<uint32_t> top, below;
};
bool nds_gpu2d_hd_frame_take(NdsGpu2dHdFrame* out,
                             std::shared_ptr<NdsGpu2dHdSurfaces>* surfaces);
// Main presenter consumed an already owned snapshot. Does not inspect/drain
// live compositor state; callers serialize profile queries at a CPU join.
void nds_gpu2d_note_owned_hd_presented();
// Must be called by the frontend once per presented frame, before deciding
// whether to run the adaptive compositor at all. The adaptive path is skipped
// entirely on direct-present frames, so without this the surfaces from the
// last non-direct frame stay marked valid and the presenter composites live
// 3D against a stale 2D stack and stale blend registers.
void nds_gpu2d_invalidate_hd_frame();

// Fixed-size 2D layers (presentation only, never guest-visible).
//
// A title names engine A text BGs (bg_mask bit n = BGn, n = 1..3) that hold
// its windows, and with bit 4 (the BLDCNT OBJ bit) all of engine A's OBJs
// too (cursors, icons drawn over the windows); OBJs go into the layer only
// on frames that also split a BG (or, with bit 4 alone, by themselves). On
// a presenter that can draw a layer image, engine A's LCD (the HD screen,
// nds_gpu2d_set_hd_screen) is then presented split: those BGs alone into a
// premultiplied-alpha image, shown at `scale` of the game rect about the
// native point (anchor_x, anchor_y), and the rest of the stack without them
// (the CPU image and the HD surfaces alike). The guest framebuffer, display
// capture and nds_gpu2d_framebuffer() keep the full composite.
//
// The split is exact for any alpha blend of a masked BG over the rest:
// EVA*A + EVB*B is the colour EVA/16 * A at alpha 1 - EVB/16 over B. A
// masked BG is drawn over every unmasked layer, so an unmasked layer above
// it (an OBJ left out of the mask) would be hidden where they overlap.
// Native aspect only (output width 256), and not combined with the adaptive
// HUD anchor.
//
// bg_mask 0 or scale >= 1 turns it off. Title thread; latched by the
// adaptive compositor when it runs for the frame.
void nds_gpu2d_set_fixed_size_layers(uint8_t bg_mask, float scale,
                                     uint16_t anchor_x, uint16_t anchor_y);
// OBJs whose pixels lie in this native rect (x1, y1 exclusive) stay in the
// base image at full size instead of joining the layer (a HUD icon). An empty
// rect (the default) keeps nothing out. Title thread.
void nds_gpu2d_set_fixed_layers_obj_keep(uint16_t x0, uint16_t y0,
                                         uint16_t x1, uint16_t y1);
// Frontend: whether this frame's presenter will draw the layer image
// (nds_compute_host_supports_layer() on the path that presents engine A's
// LCD). Without a consumer nothing is split.
void nds_gpu2d_set_fixed_layers_consumer(bool enabled);
// True when the next adaptive composite of the HD screen would split, so the
// frontend has to run nds_gpu2d_adaptive_framebuffer() even at 1x.
bool nds_gpu2d_fixed_layers_requested();
struct NdsGpu2dFixedLayersFrame {
    const uint32_t* base;   // 256 x 192, 0xFFRRGGBB: the stack without them
    const uint32_t* layer;  // 256 x 192, premultiplied ARGB: them alone
    float scale;
    uint16_t anchor_x;      // native pixels
    uint16_t anchor_y;
    uint64_t serial;        // the same while both images are
};
// Valid only after nds_gpu2d_adaptive_framebuffer() has run for this
// frame; cleared by nds_gpu2d_invalidate_hd_frame(). When valid, the HD
// surfaces of the same frame lack the masked BGs too, so a presenter that
// uses either must draw the layer.
bool nds_gpu2d_fixed_layers_frame(NdsGpu2dFixedLayersFrame* out);

void nds_gpu2d_set_direct_present(bool enabled);
void nds_gpu2d_set_direct_windows(bool enabled);
bool nds_gpu2d_direct_frame_active();
// Presentation trails rasterization by one frame boundary. This reports the
// eligibility latched for the framebuffer currently exposed by
// nds_gpu2d_framebuffer(), rather than the frame now being rasterized.
bool nds_gpu2d_direct_present_frame_active();
bool nds_gpu2d_direct_frame(NdsGpu2dDirectFrame* out);
bool nds_gpu2d_requires_3d_readback();
// Whether the frame whose lines were latched last read the CPU 3D raster
// (capture, or 3D the presenter does not show from the HD raster). Asked at
// VCount215: the next frame most likely does too, and is then drawn there,
// with VBlank as a head start, instead of on demand at its first line.
bool nds_gpu2d_expects_cpu_3d();
void nds_gpu2d_force_cpu_frames(uint32_t frames);

enum NdsGpu2dDirectClass : uint8_t {
    NDS_GPU2D_DIRECT_SUPPORTED = 0,
    NDS_GPU2D_DIRECT_DISABLED,
    NDS_GPU2D_DIRECT_FORCE_CPU,
    NDS_GPU2D_DIRECT_SCREEN_ROUTE,
    NDS_GPU2D_DIRECT_ENGINE_OFF,
    NDS_GPU2D_DIRECT_CAPTURE,
    NDS_GPU2D_DIRECT_RENDERER_VIEW,
    NDS_GPU2D_DIRECT_FORCE_BLANK,
    NDS_GPU2D_DIRECT_DISPLAY_MODE,
    NDS_GPU2D_DIRECT_NO_BG0_3D,
    NDS_GPU2D_DIRECT_WINDOWS,
    NDS_GPU2D_DIRECT_EXTRA_BG,
    NDS_GPU2D_DIRECT_WIDTH,
    NDS_GPU2D_DIRECT_RENDER_XPOS,
    NDS_GPU2D_DIRECT_CENTER_NATIVE,
    NDS_GPU2D_DIRECT_CLASS_COUNT,
};
const char* nds_gpu2d_direct_class_name(uint32_t index);

// Why nds_gpu2d_adaptive_framebuffer() handed the presenter a native-width
// composite centred in the adaptive window (a pillarboxed frame) instead of
// compositing the scene at the adaptive width. WIDE counts the frames that
// were composited wide.
enum NdsGpu2dAdaptiveFallback : uint8_t {
    NDS_GPU2D_ADAPTIVE_WIDE = 0,
    NDS_GPU2D_ADAPTIVE_ENGINE_B,
    NDS_GPU2D_ADAPTIVE_CENTER_NATIVE,
    NDS_GPU2D_ADAPTIVE_LOW_POLYGON,
    NDS_GPU2D_ADAPTIVE_RENDERER_VIEW,
    NDS_GPU2D_ADAPTIVE_FORCE_BLANK,
    NDS_GPU2D_ADAPTIVE_DISPLAY_MODE,
    NDS_GPU2D_ADAPTIVE_NO_BG0_3D,
    NDS_GPU2D_ADAPTIVE_HUD_BG,
    NDS_GPU2D_ADAPTIVE_RENDER_XPOS,
    NDS_GPU2D_ADAPTIVE_CAPTURE,
    NDS_GPU2D_ADAPTIVE_TITLE_CENTERED,
    NDS_GPU2D_ADAPTIVE_FALLBACK_COUNT,
};
const char* nds_gpu2d_adaptive_fallback_name(uint32_t index);
constexpr uint32_t NDS_GPU2D_DIRECT_BG_MASK_COUNT = 8;
constexpr uint32_t NDS_GPU2D_DIRECT_BG_MODE_COUNT = 8;
constexpr uint32_t NDS_GPU2D_DIRECT_EFFECT_MODE_COUNT = 4;

struct NdsGpu2dProfile {
    uint64_t render_ns;
    uint64_t obj_ns;
    uint64_t engine_ns[2];
    uint64_t text_lines[2][5];
    uint64_t no_effect_lines[2];
    uint64_t scanlines;
    uint64_t direct_frames;
    uint64_t window_direct_unsupported_lines;
    // Frames the adaptive compositor emitted HD layer surfaces for.
    uint64_t hd_frames;
    // Frames the presenter actually consumed those surfaces for.
    uint64_t hd_presented;
    uint64_t direct_overlay_ns;
    uint64_t direct_class_frames[NDS_GPU2D_DIRECT_CLASS_COUNT];
    uint64_t direct_class_engine_a_ns[NDS_GPU2D_DIRECT_CLASS_COUNT];
    uint64_t direct_class_transitions;
    uint64_t direct_extra_bg_mask_frames[NDS_GPU2D_DIRECT_BG_MASK_COUNT];
    uint64_t direct_extra_bg_mask_engine_a_ns[
        NDS_GPU2D_DIRECT_BG_MASK_COUNT];
    uint64_t direct_extra_bg_mode_frames[NDS_GPU2D_DIRECT_BG_MODE_COUNT];
    uint64_t direct_extra_effect_frames[
        NDS_GPU2D_DIRECT_EFFECT_MODE_COUNT];
    uint64_t direct_extra_master_bright_frames[
        NDS_GPU2D_DIRECT_EFFECT_MODE_COUNT];
    // Threaded-render accounting. Always maintained (not gated on
    // NDS_PROFILE_GPU) because fence frequency is the whole performance
    // question and must be observable on any run.
    uint64_t threaded_lines;
    uint64_t inline_lines;
    uint64_t fence_drains[NDS_GPU2D_FENCE_CAUSE_COUNT];
    uint64_t fenced_lines[NDS_GPU2D_FENCE_CAUSE_COUNT];
    uint64_t fence_wait_ns;
    uint64_t fence_helped_lines;
    uint64_t staged_captures;
    // Adaptive (widened presentation) compositor band pool: frames composited
    // with worker help, frames that had to stay serial because no wide-3D
    // snapshot matched, and lines the helpers took off the calling thread.
    uint64_t adaptive_band_frames;
    uint64_t adaptive_serial_frames;
    uint64_t adaptive_helper_lines;
    // Per-frame outcome of the adaptive compositor, indexed by
    // NdsGpu2dAdaptiveFallback. Only counted while the adaptive width is
    // above native.
    uint64_t adaptive_fallback_frames[NDS_GPU2D_ADAPTIVE_FALLBACK_COUNT];
};
void nds_gpu2d_profile(NdsGpu2dProfile* out);
void nds_gpu2d_profile_reset();
