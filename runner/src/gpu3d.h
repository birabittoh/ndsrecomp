#pragma once

#include <cstdint>

// Bridge to the vendored melonDS GPU3D geometry/rasterizer device model
// (runner/vendor/melonds/, GPL-3.0-or-later — see THIRD_PARTY_ATTRIBUTION.md).
// The guest produces every register/GXFIFO write; this is a device model,
// not HLE.

void nds_gpu3d_reset();

// Host scheduling policy for the vendored soft rasterizer. Threading changes
// only where the byte-identical renderer work runs; guest-visible device
// timing and state remain on the scheduler thread.
void nds_gpu3d_set_threaded(bool threaded);
void nds_gpu3d_use_soft_renderer(bool threaded);
// Restore the faithful renderer with the last host-threading preference set
// by nds_gpu3d_set_threaded/use_soft_renderer. Auto-selection uses this after
// an OpenGL startup failure.
void nds_gpu3d_restore_soft_renderer();

enum class NdsGpu3dRendererPolicy : uint8_t {
    Auto,
    Soft,
    Compute,
    Invalid,
};

// NDS_3D_RENDERER is intentionally an override: an absent/empty value means
// Auto, which prefers OpenGL ComputeRenderer when it was built and otherwise
// retains threaded software. Explicit Compute is fail-loud.
NdsGpu3dRendererPolicy nds_gpu3d_renderer_policy();
const char* nds_gpu3d_renderer_policy_name(NdsGpu3dRendererPolicy policy);
bool nds_gpu3d_renderer_prefers_compute();
bool nds_gpu3d_renderer_requires_compute();

// Performance-HLE renderer. The OpenGL context and function loader
// must be current before activation. Failure leaves the faithful soft
// renderer selected. use_soft_renderer() explicitly restores the fallback.
bool nds_gpu3d_use_compute_renderer();
bool nds_gpu3d_compute_renderer_built();
// The historical compute API owns the common accelerated transport. This
// reports the backend selected at build time, including native GL builds.
const char* nds_gpu3d_compiled_accelerated_backend();
bool nds_gpu3d_compute_runtime_failed();
// Host presentation handle for the accelerated renderer's integer
// RGB6/alpha5 surface. Valid only while its OpenGL context is current.
uint32_t nds_gpu3d_compute_output_texture();

// Opt-in internal-resolution (HD) scaling for the accelerated renderer.
//
// This multiplies 3D sample density only. The native RenderWidth x 192
// surface every faithful consumer reads -- the 2D compositor's scanline
// fetches, display capture, and the wide_line/wide_attr_line readback -- is
// still produced by the same render pass, point-sampled at the top-left
// texel of each scale x scale block, so it is bit-identical to what scale 1
// produces and no accuracy path observes the change. Only the direct GPU
// presenter consumes the extra density.
//
// nds_gpu3d_set_internal_scale() must be set before
// nds_gpu3d_use_compute_renderer(): the scale is a baked shader constant and
// sizes every framebuffer allocation. The runtime setter rebuilds the active
// accelerated renderer for the governor path. Both return false for an
// out-of-range scale (valid range 1..4).
bool nds_gpu3d_set_internal_scale(uint8_t scale);
bool nds_gpu3d_set_runtime_internal_scale(uint8_t scale);
uint8_t nds_gpu3d_internal_scale();
// How many raster pixels a DS pixel of the view takes, across and down: not
// whole numbers where the raster is the size of the window's picture (Plume).
void nds_gpu3d_raster_scale(double* x, double* y);
// A title's own UI among its 3D (text boxes, buttons): the polygons between
// two writes to MTX_MODE (0x04000440), kNdsGpu3dUiBegin and kNdsGpu3dUiEnd.
// While nds_gpu3d_ui_layer() the presenter draws them over the picture at the
// window's resolution, whatever the 3D's; otherwise they are 3D like the rest.
// Neither write changes the matrix mode.
constexpr uint32_t kNdsGpu3dUiBegin = 0x55494D01u;
constexpr uint32_t kNdsGpu3dUiEnd = 0x55494D00u;
bool nds_gpu3d_ui_layer();
void nds_gpu3d_set_display_readback_latency(bool enabled);
bool nds_gpu3d_display_readback_latency();
// Presentation handle for the high-resolution RGBA8 surface, whose channels
// carry the same RGB6/alpha5 values as the integer surface above, normalized
// by 63 and 31. Zero unless an accelerated renderer is active at scale > 1.
uint32_t nds_gpu3d_compute_output_texture_hires();

struct NdsGpu3dProfile {
    uint64_t vcount215_ns;
    uint64_t vcount215_calls;
    uint64_t getline_ns;
    uint64_t getline_calls;
    uint64_t vcount144_ns;
    uint64_t vcount144_calls;
    // Accelerated frame-boundary barrier + capture submission + PBO readback.
    // This is where ComputeRenderer's GPU wait/readback is paid.
    uint64_t compute_sync_ns;
    uint64_t compute_sync_calls;
    uint64_t compute_submit_ns;
    uint64_t compute_submit_calls;
    uint64_t compute_map_ns;
    uint64_t compute_map_calls;
    // ALWAYS-ON (unlike every field above, which needs NDS_PROFILE_GPU): the
    // wall time compute_finish_readback() spends waiting for and consuming the
    // pixel-pack readback. This is the cost governor stage 1 defers off the
    // critical path, so the governor has to be able to read it in every build.
    uint64_t compute_readback_ns;
    uint64_t compute_readback_calls;
    // ALWAYS-ON: how often the game really finishes a 3D image, which the
    // frame rate does not show. A swap is a SWAP_BUFFERS that took effect at
    // VBlank; a new image is a swap whose vertices differ from the last one.
    // LCD flips count POWCNT1 bit 15 changes between VBlanks: a game drawing
    // 3D on both screens alternates them, halving each screen's rate.
    uint64_t gx_vblanks;
    uint64_t gx_swaps;
    uint64_t gx_new_images;
    uint64_t gx_swap_polygons;
    uint64_t gx_lcd_flips;
    // ALWAYS-ON: packed GXFIFO words, FIFO entries written and executed
    // (melonDS GPU3D host counters), the geometry engine's per-entry load.
    uint64_t gx_fifo_words;
    uint64_t gx_fifo_writes;
    uint64_t gx_fifo_executed;
    // Motion smoothing (gpu3d_interp.h): blended images, their polygons, and
    // how many of those had a partner in the previous image.
    uint64_t gx_interp_images;
    uint64_t gx_interp_units;
    uint64_t gx_interp_blended_units;
    uint64_t gx_interp_skipped;
    // ALWAYS-ON, Plume HD only (nds_gpu3d_cpu_frame_deferred): 3D frames the
    // soft renderer never drew, drew late because a line was read, and (of
    // those) drew for a display capture. Frames drawn at VCount215 as usual
    // are cpu3d_drawn.
    uint64_t cpu3d_drawn;
    uint64_t cpu3d_skipped;
    uint64_t cpu3d_on_demand;
    uint64_t cpu3d_capture;
};
void nds_gpu3d_profile(NdsGpu3dProfile* out);
// Motion smoothing for games drawing 3D below the DS frame rate.
void nds_gpu3d_set_interpolation(bool enabled);
// The mark key: with NDS_GX_CMD_TRACE, notes the moment in the command trace.
void nds_gpu3d_mark_interp();
// Host-only immutable capture-copy counters; unavailable paths return zeros.
bool nds_gpu3d_capture_copy_counts(uint64_t* texture, uint64_t* palette);
void nds_gpu3d_debug_history_reset();

// ARM9 3D register window: DISP3DCNT (0x04000060..63) plus the melonDS
// dispatch range 0x04000320..0x040006A3 (tables, clear/fog, GXFIFO at
// 0x400..0x43F, direct command ports at 0x440..0x5CB, GXSTAT/results at
// 0x600..0x6A3).
bool nds_gpu3d_reg_addr(uint32_t addr);
uint32_t nds_gpu3d_read(uint32_t addr, uint32_t width);
void nds_gpu3d_write(uint32_t addr, uint32_t value, uint32_t width);
// Texture page `page` (1..31, see melonDS::kTexPages) := the texture bytes
// [tex_lo, tex_lo + tex_size) and palette bytes [pal_lo, pal_lo + pal_size)
// of live texture VRAM. Sizes 0 clear the page. False when they do not fit.
bool nds_gpu3d_texture_page_capture(uint32_t page, uint32_t tex_lo, uint32_t tex_size,
                                    uint32_t pal_lo, uint32_t pal_size);
// Texture page `page` := `tex_size` bytes at `tex` for the texture range
// starting at tex_lo and `pal_size` bytes at `pal` for the palette range
// starting at pal_lo, instead of what live VRAM holds there.
bool nds_gpu3d_texture_page_set(uint32_t page, uint32_t tex_lo, const uint8_t* tex,
                                uint32_t tex_size, uint32_t pal_lo, const uint8_t* pal,
                                uint32_t pal_size);
// Build-selected MPH geometry stream: one page-bounded scheduler slice of
// contiguous Main RAM. Returns consumed words, stopping on real FIFO stall.
uint32_t nds_gpu3d_command_batch(uint32_t source, uint32_t words,
                               uint32_t offset, uint32_t count, bool stop_on_stall);
const char* nds_gpu3d_command_batch_json();

// POWCNT1 (ARM9 0x04000304): bit3 enables the geometry engine, bit2 the
// rendering engine, matching melonDS GPU::SetPowerCnt.
void nds_gpu3d_set_power(uint16_t powcnt1);

// Geometry engine clock. Called once per scheduler round after the ARM9
// phase and its timer catch-up, mirroring melonDS NDS::RunSystem
// (ARM9.Execute / DMA / GXFIFO-stall advance, then RunTimers(0), then
// GPU.GPU3D.Run()). arm9_cycles is the ARM9 timestamp, in ARM9 cycles.
void nds_gpu3d_run(unsigned long long arm9_cycles);
// The ARM9 timestamp's shift over system cycles (io.h
// g_nds_arm9_clock_shift), for the geometry engine's own clock.
void nds_gpu3d_set_arm9_clock_shift(unsigned shift);

// While the GXFIFO stall owns the ARM9, the CPU timestamp advances by the
// engine's pending cycle debt instead of executing (melonDS CPUStop_GXStall
// branch). Returns GPU3D::CyclesToRunFor() in system cycles.
int32_t nds_gpu3d_cycles_to_run();
// GXSTAT bit 0 (a box, position or vector test is in flight) as of the
// engine's last Run(); unlike a GXSTAT read it does not run the engine.
bool nds_gpu3d_test_busy();
// Geometry commands run as they are written instead of on the hardware's
// schedule: the engine is never busy, the FIFO never fills and its DMA is
// not throttled. Commands after a SwapBuffers still wait for VBlank. Off, the
// default, is the hardware. Emulation thread only.
void nds_gpu3d_set_instant_geometry(bool enabled);
bool nds_gpu3d_instant_geometry();
// With instant geometry, runs the engine's commands on a thread of their own
// (gpu3d_queue.h). Emulation stopped.
void nds_gpu3d_set_geometry_thread(bool enabled);
// Makes 3D smoothing's halfway images on a thread of their own
// (gpu3d_interp.h).
void nds_gpu3d_set_interpolation_thread(bool enabled);
// Emulation thread, before another one looks at the engine: runs what is left.
void nds_gpu3d_finish_geometry();
// GXFIFO words straight from host memory, for instant geometry only. Returns
// how many were taken: fewer than count once the FIFO stalls.
uint32_t nds_gpu3d_send_words(const uint8_t* data, uint32_t count);

// GXFIFO DMA (ARM9 start mode 7): enabling the channel or exhausting a
// 112-unit iteration re-arms through the engine's FIFO-level check rather
// than starting unconditionally (melonDS DMA::WriteCnt / DMA::Run9).
void nds_gpu3d_check_fifo_dma();

// Level-triggered GXFIFO IRQ re-evaluation, called from the ARM9 IF
// acknowledge path (melonDS ARM9IOWrite16/32 case 0x04000214/216).
void nds_gpu3d_check_fifo_irq();

// Display hooks, in melonDS GPU scanline order: VCount144 (renderer sync
// point), VBlank at line 192 after the 2D engines (polygon sort + render
// state latch + bank flip), VCount215 (rasterize the latched frame),
// frame start (AbortFrame -> RestartFrame).
void nds_gpu3d_vcount144();
void nds_gpu3d_vblank();
void nds_gpu3d_vcount215();
void nds_gpu3d_start_frame();

// Rasterized 3D scanline for the 2D compositor (GPU3D::GetLine: applies the
// RenderXPos horizontal scroll; zero-filled while AbortFrame is set). The
// returned 256-entry buffer is valid until the next call.
const uint32_t* nds_gpu3d_line(int line);
// Guest VRAM capture uses the portable raster in native-GL builds.
const uint32_t* nds_gpu3d_capture_line(int line);

// With the Plume raster drawn for HD presentation, the soft renderer latches
// its frame at VCount215 without drawing it. The frame is drawn when one of
// the line calls here is made before the next VBlank (exactly the frame an
// undeferred draw gives), and dropped at that VBlank otherwise. The 2D
// compositor asks for no line on frames whose 3D only the presenter shows;
// `for_capture` only labels the draw in the counters. Always false in the
// other builds.
bool nds_gpu3d_cpu_frame_deferred();
void nds_gpu3d_draw_deferred_frame(bool for_capture);

// Opt-in host-only widened raster surface. The native line API above always
// returns the centered 256-pixel hardware viewport for the faithful 2D
// compositor; wide_line exposes the complete enhanced surface.
bool nds_gpu3d_set_output_width(uint16_t width);
// The width of the frame being drawn (and of its lines), at most 448.
uint16_t nds_gpu3d_output_width();
// The width of that frame's view: its line width, or more when the view is
// wider than 448 lines can hold. Those lines then hold the whole view
// squeezed, as a taller view's 192 lines do (see the height below): only a
// presenter that draws its own 3D raster can stretch it back.
uint16_t nds_gpu3d_output_view_width();
// The widest view (melonDS GPU3D::MaxViewWidth).
constexpr uint16_t kNdsGpu3dMaxViewWidth = 448 * 16;
// The tallest (melonDS GPU3D::MaxViewHeight).
constexpr uint16_t kNdsGpu3dMaxViewHeight = 192 * 16;
// A view width for the frames to come (256 to GPU3D::MaxViewWidth), from any
// thread: taken at a VBlank, with the next render list, so every frame is
// projected and drawn at one width.
// False (and ignored) where the width is fixed: an accelerated renderer
// sized at startup.
bool nds_gpu3d_request_output_width(uint16_t width);
// Ver+: a taller view, 192 (native) to kNdsGpu3dMaxViewHeight lines, requested and taken the
// same way. The 192 native lines then hold the whole taller view squeezed:
// only a presenter that draws its own 3D raster (the HD path) can show it,
// stretched back over a rect that tall. Same thread rules; false where the
// width is fixed too.
bool nds_gpu3d_request_output_height(uint16_t height);
// The view height of the frame being drawn.
uint16_t nds_gpu3d_output_height();
// Asserted every frame by the title-patch layer (title_patches.cpp) once it
// has verified its guest-side wide-frustum words are resident. While set, the
// engine stops rescaling clip X and maps every guest viewport linearly across
// the enhanced width instead of only the full-screen one.
void nds_gpu3d_set_guest_wide_projection(bool enabled);
bool nds_gpu3d_guest_wide_projection();
bool nds_gpu3d_projection_has_perspective();
const uint32_t* nds_gpu3d_wide_line(int line);
const uint32_t* nds_gpu3d_wide_attr_line(int line);

// Engine A BG0HOFS writes dual-purpose into the 3D scroll register
// (melonDS GPU2D Write8/16 case 0x010, forwarded before the power gate;
// SetRenderXPos itself ignores writes while rendering is powered off).
void nds_gpu3d_set_render_xpos(uint16_t value);
uint16_t nds_gpu3d_render_xpos();

// Always-on ring of geometry-engine Run() invocations. The engine's
// guest-visible busy/drain state depends on WHEN Run() is called (melonDS
// FinishWork is call-time dependent), so scheduler round boundaries must
// match melonDS's iteration boundaries exactly during 3D activity; this ring
// is the native half of that comparison. `count` is the absolute invocation
// ordinal from reset.
struct NdsGxRunTraceEntry {
    uint64_t count;
    uint64_t arm9_cycles;    // ARM9Timestamp handed to Run() (2x domain)
    uint32_t gxstat_before;
    uint32_t gxstat_after;
    int32_t cycle_count_before;  // engine CycleCount before Run()
    int32_t cycle_count_after;
};
uint64_t nds_gpu3d_run_trace_count();
bool nds_gpu3d_run_trace_get(uint64_t count, NdsGxRunTraceEntry* out);

// Always-on ring of ARM9 writes into the 3D register window, with the
// engine's gate/queue state at that instant. Mirrored by ndsref.
struct NdsGxWriteTraceEntry {
    uint64_t count;
    uint64_t arm9_cycles;
    uint32_t addr;
    uint32_t val;
    uint32_t width;
    uint32_t geometry_enabled;
    uint32_t gxstat;
    uint32_t pipe_level;
    uint32_t gxstat_after;
    uint32_t pipe_after;
};
uint64_t nds_gpu3d_write_trace_count();
bool nds_gpu3d_write_trace_get(uint64_t count, NdsGxWriteTraceEntry* out);

// Engine-internal snapshot for the debug server (fields that guest register
// reads cannot observe directly), mirrored by ndsref's gx_state command.
struct NdsGxStateSnapshot {
    uint32_t geometry_enabled;
    uint32_t rendering_enabled;
    uint32_t gxstat;
    int32_t cycle_count;
    uint32_t fifo_level;
    uint32_t pipe_level;
    uint32_t num_polygons;
    uint32_t num_vertices;
    uint32_t flush_request;
    // Packed GXFIFO command-word protocol state (persists across writes).
    uint32_t num_commands;
    uint32_t cur_command;
    uint32_t param_count;
    uint32_t total_params;
    // Latched GX VIEWPORT, decoded as the engine stores it (x0,y0,x1,y1 are
    // the register corners with Y already flipped; width/height derived).
    uint32_t viewport[6];
    uint32_t render_width;
    uint32_t guest_wide_projection;
};
void nds_gpu3d_state(NdsGxStateSnapshot* out);

// Read-only inspection of the most recently submitted render list. `index`
// follows the renderer's draw order; submission_index recovers the guest FIFO
// order before opaque/translucent partitioning and Y sorting.
struct NdsGpu3dPolygonSnapshot {
    uint32_t submission_index;
    uint32_t vertex_count;
    uint32_t attr;
    uint32_t tex_param;
    uint32_t tex_palette;
    int32_t min_x;
    int32_t max_x;
    int32_t min_y;
    int32_t max_y;
    uint32_t min_z;
    uint32_t max_z;
};
uint32_t nds_gpu3d_render_polygon_count();
bool nds_gpu3d_render_polygon(uint32_t index,
                              NdsGpu3dPolygonSnapshot* out);
