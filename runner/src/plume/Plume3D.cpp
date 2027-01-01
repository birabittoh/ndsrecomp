// GPL-3.0-or-later; see THIRD_PARTY_ATTRIBUTION.md.
//
// The DS 3D engine on Plume (see Plume3D.h). A port of melonDS's
// GPU3D_OpenGL.cpp (GPL-3.0-or-later, melonDS team): the same polygon setup,
// render keys, batching and the opaque / translucent / shadow passes with
// their exact stencil programs. What differs:
//
// - The raster is any size. Vertices are melonDS's 1/16 pixel HiresPosition
//   times a float raster/native ratio per axis, so a 1080 line window gets a
//   1080 line raster rather than 1152 (6x) or 960 (5x).
// - Fixed GL state becomes pipelines. Plume pipelines carry every state the
//   GL code toggles (depth func and mask, colour masks, blend, stencil func,
//   masks and ops); they are built on first use and kept, keyed by that
//   state, with the stencil reference left dynamic.
// - The final pass does edge marking, fog and the RGB6/alpha5 quantisation in
//   one shader that reads the raster (no blend constants). Edge marking
//   works here; melonDS GL's edge pass is disabled.
// - Lines become quads one DS pixel thick, so they need no line pipelines.
// - Nothing is read back: the faithful renderer serves every CPU consumer.
#include "Plume3D.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "GpuTimes.h"
#include "PlumeContext.h"
#include "GPU.h"

#include "shaders/ndsFullscreenVert.hlsl.spirv.h"
#include "shaders/ndsGxVertZ.hlsl.spirv.h"
#include "shaders/ndsGxVertW.hlsl.spirv.h"
#include "shaders/ndsGxOpaqueZ.hlsl.spirv.h"
#include "shaders/ndsGxOpaqueZPlain.hlsl.spirv.h"
#include "shaders/ndsGxOpaqueZPlainSolid.hlsl.spirv.h"
#include "shaders/ndsGxOpaqueZSolid.hlsl.spirv.h"
#include "shaders/ndsGxTransZPlain.hlsl.spirv.h"
#include "shaders/ndsGxOpaqueW.hlsl.spirv.h"
#include "shaders/ndsGxTransZ.hlsl.spirv.h"
#include "shaders/ndsGxTransW.hlsl.spirv.h"
#include "shaders/ndsGxShadowZ.hlsl.spirv.h"
#include "shaders/ndsGxShadowW.hlsl.spirv.h"
#include "shaders/ndsGxTransWDecoded.hlsl.spirv.h"
#include "shaders/ndsGxTransZDecoded.hlsl.spirv.h"
#include "shaders/ndsGxOpaqueWDecoded.hlsl.spirv.h"
#include "shaders/ndsGxOpaqueZDecoded.hlsl.spirv.h"
#include "shaders/ndsGxNull.hlsl.spirv.h"
#include "shaders/ndsGxFinal.hlsl.spirv.h"
#if defined(_WIN32)
#include "shaders/ndsFullscreenVert.hlsl.dxil.h"
#include "shaders/ndsGxVertZ.hlsl.dxil.h"
#include "shaders/ndsGxVertW.hlsl.dxil.h"
#include "shaders/ndsGxOpaqueZ.hlsl.dxil.h"
#include "shaders/ndsGxOpaqueZPlain.hlsl.dxil.h"
#include "shaders/ndsGxOpaqueZPlainSolid.hlsl.dxil.h"
#include "shaders/ndsGxOpaqueZSolid.hlsl.dxil.h"
#include "shaders/ndsGxTransZPlain.hlsl.dxil.h"
#include "shaders/ndsGxOpaqueW.hlsl.dxil.h"
#include "shaders/ndsGxTransZ.hlsl.dxil.h"
#include "shaders/ndsGxTransW.hlsl.dxil.h"
#include "shaders/ndsGxShadowZ.hlsl.dxil.h"
#include "shaders/ndsGxShadowW.hlsl.dxil.h"
#include "shaders/ndsGxTransWDecoded.hlsl.dxil.h"
#include "shaders/ndsGxTransZDecoded.hlsl.dxil.h"
#include "shaders/ndsGxOpaqueWDecoded.hlsl.dxil.h"
#include "shaders/ndsGxOpaqueZDecoded.hlsl.dxil.h"
#include "shaders/ndsGxNull.hlsl.dxil.h"
#include "shaders/ndsGxFinal.hlsl.dxil.h"
#define NDS_DXIL(name) name##BlobDXIL, sizeof(name##BlobDXIL)
#else
#define NDS_DXIL(name) nullptr, 0
#endif

#if defined(_WIN32)
// windows.h, through Plume's D3D12 backend, defines DrawState as a macro
// (DrawStateA) and ::Polygon as a GDI function.
#undef DrawState
#endif
#define NDS_SHADER(name, entry) \
    nds_plume_create_shader(name##BlobSPIRV, sizeof(name##BlobSPIRV), NDS_DXIL(name), entry)

namespace {
using namespace plume;
using melonDS::Polygon;
using melonDS::Vertex;

constexpr RenderFormat kColorFormat = RenderFormat::R8G8B8A8_UNORM;
constexpr RenderFormat kAttrFormat = RenderFormat::R8G8B8A8_UNORM;
constexpr RenderFormat kDepthCopyFormat = RenderFormat::R32_FLOAT;
constexpr RenderFormat kDepthFormat = RenderFormat::D32_FLOAT_S8_UINT;
constexpr RenderFormat kOutputFormat = RenderFormat::R8G8B8A8_UNORM;
constexpr uint32_t kSlots = 2;
// Whether an image that comes again with only its registers (fog, outlines,
// clear colour) or its textures changed stays as it is, once. A game drawing at
// 30 often sets those for its next image while the last one is still up, and
// drawing that again costs a slow GPU a whole image for a 60th of a second.
#if defined(__SWITCH__)
constexpr bool kHoldRepeats = true;
#else
constexpr bool kHoldRepeats = false;
#endif
// How the final pass gets the depth its edges and fog need: from a colour
// target written beside the others, or from the depth target itself, which
// saves writing 4 bytes per pixel drawn. The second is only used where it was
// tried: the Switch (its GPU is short of just that).
#if defined(__SWITCH__)
constexpr bool kReadDepthTarget = true;
#else
constexpr bool kReadDepthTarget = false;
#endif
// Ten vertices plus the centre per polygon, and a triangle per edge.
constexpr uint32_t kMaxVertices = melonDS::kMaxPolygons * 11u;
constexpr uint32_t kMaxIndices = melonDS::kMaxPolygons * 10u * 3u;
constexpr uint64_t kTexMemBytes = 1024u * 512u;
constexpr uint64_t kTexPalBytes = 1024u * 64u * 2u;
// Texture pages (melonDS::kTexPages) sit below the texture and palette
// memory in the same textures: page p's texture bytes from row
// 512 + p * kPageTexRows of tex_mem, its palette from row 64 + p *
// kPagePalRows of tex_pal. The staging buffer holds them after the two.
constexpr uint32_t kPageTexRows = melonDS::kTexPageTexBytes / 1024u;
constexpr uint32_t kPagePalRows = melonDS::kTexPagePalBytes / 2048u;
constexpr uint64_t kPageTexBytes = uint64_t(melonDS::kTexPages) * melonDS::kTexPageTexBytes;
constexpr uint64_t kPagePalBytes = uint64_t(melonDS::kTexPages) * melonDS::kTexPagePalBytes;
constexpr uint64_t kStagingBytes = kTexMemBytes + kTexPalBytes + kPageTexBytes + kPagePalBytes;
// 16x the widest adaptive surface; the GL renderers' own cap.
constexpr uint32_t kMaxRasterWidth = 448u * 16u;
constexpr uint32_t kMaxRasterHeight = 192u * 16u;
// A new raster size is taken once the request has held this many frames, so
// dragging a window edge does not drain the GPU and reallocate every frame.
constexpr uint32_t kResizeSettleFrames = 15;
// Debug textures (NDS_PLUME_DEBUG_TEXTURES=1): every texture a frame draws
// with, decoded by the CPU into a texture of its own that the draw samples,
// so a capture (RenderDoc) shows images instead of raw VRAM bytes. Float
// texels, the very values the shader's own decoding makes, so the picture
// does not change.
constexpr RenderFormat kDecodedFormat = RenderFormat::R32G32B32A32_FLOAT;
constexpr uint32_t kDecodedTexelBytes = 16;

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Mirrors VSInput in gx.hlsl.
struct GxVertex {
    float x, y;
    uint32_t z, w, attr, texparam;
    uint8_t r, g, b, a;
    int16_t s, t;
    uint32_t texpal;
    // Barycentric-like weights, 0 or 255: each component is zero along the
    // polygon's outer edges it stands for, so the opaque pass can tell the
    // pixels on the polygon's outline (the hardware's edge flags) from the
    // rest. 255 everywhere is no edge.
    uint8_t edge[4];
};
static_assert(sizeof(GxVertex) == 40);

// Mirrors GxConfig in gx.hlsl.
struct GxConfig {
    float screen_size[2];
    uint32_t disp_cnt;
    uint32_t alpha_ref;
    uint32_t toon[16];         // packed, two to a word
    uint32_t edge[8];
    uint32_t fog_density[16];  // an entry and the next, two pairs to a word
    uint32_t fog_color;
    uint32_t fog_offset;
    uint32_t fog_shift;
    uint32_t edge_distance;
    uint32_t clear_poly_id;
    uint32_t clear_depth;
    uint32_t fog_last;
    uint32_t pad;
    float fog_to[4];           // fog_color as RGB6 and alpha5
    // Per texture page: texture byte range (lo, size), palette entry range.
    uint32_t tex_pages[melonDS::kTexPages][4];
};
static_assert(sizeof(GxConfig) == 224 + 16 * melonDS::kTexPages);
// D3D12 constant buffer views come in 256 byte units.
constexpr uint64_t kConfigBytes = 1024;
static_assert(sizeof(GxConfig) <= kConfigBytes);

enum Program : uint8_t { kOpaque, kTrans, kShadow, kNull, kProgramCount };

// Shaders for what most of a scene is made of, same pixels for less work, in
// Z-buffered frames (see setup_polygon). Bits of DrawState::variant.
constexpr uint8_t kPlain = 1;   // gx.hlsl PlainColor
constexpr uint8_t kSolid = 2;   // opaque without holes: depth tested early
constexpr uint32_t kVariantKeyShift = 20;   // in RendererPolygon::render_key

// Every piece of GL state RenderSceneChunk toggles. Tracked like GL state
// (each setter changes only its own field) so the pass code below reads as
// the GL code does, and turned into a pipeline at each draw.
struct DrawState {
    uint8_t program = kOpaque;
    bool wbuffer = false;
    bool depth_test = true;
    bool depth_lequal = false;
    bool depth_write = true;
    bool color_write = true;
    uint8_t attr_mask = 0xF;
    bool blend = false;
    bool alpha_blend = false;
    RenderComparisonFunction stencil_func = RenderComparisonFunction::ALWAYS;
    uint8_t read_mask = 0xFF;
    uint8_t write_mask = 0xFF;
    RenderStencilOp fail_op = RenderStencilOp::KEEP;
    RenderStencilOp depth_fail_op = RenderStencilOp::KEEP;
    RenderStencilOp pass_op = RenderStencilOp::KEEP;
    bool depth_copy = true;   // the third colour target
    uint8_t variant = 0;

    uint64_t key() const {
        uint64_t k = program;
        k = (k << 1) | wbuffer;
        k = (k << 1) | depth_test;
        k = (k << 1) | depth_lequal;
        k = (k << 1) | depth_write;
        k = (k << 1) | color_write;
        k = (k << 4) | attr_mask;
        k = (k << 1) | blend;
        k = (k << 1) | alpha_blend;
        k = (k << 4) | uint64_t(stencil_func);
        k = (k << 8) | read_mask;
        k = (k << 8) | write_mask;
        k = (k << 4) | uint64_t(fail_op);
        k = (k << 4) | uint64_t(depth_fail_op);
        k = (k << 4) | uint64_t(pass_op);
        k = (k << 1) | depth_copy;
        k = (k << 2) | variant;
        return k;
    }
};

struct RendererPolygon {
    const Polygon* poly = nullptr;
    uint32_t num_indices = 0;
    uint32_t indices_offset = 0;
    uint32_t render_key = 0;
    // Debug textures: the set binding this polygon's decoded texture (null:
    // the slot's render_set, for untextured polygons).
    RenderDescriptorSet* set = nullptr;
};

// A decoded texture (debug textures), kept by its slot while frames keep
// drawing with it, and decoded again when the memory it came from changes.
struct DecodedTexture {
    std::unique_ptr<RenderTexture> texture;
    std::unique_ptr<RenderDescriptorSet> set;
    uint64_t texture_generation = 0;
    uint32_t page_generation = 0;
    uint64_t frame = 0;   // the last frame that drew with it
};

struct DecodedUpload {
    RenderTexture* texture;
    uint32_t width, height, row_width;
    uint64_t offset;
};

struct Slot {
    std::unique_ptr<RenderCommandList> commands;
    std::unique_ptr<RenderCommandFence> fence;
    std::unique_ptr<RenderBuffer> vertices;
    std::unique_ptr<RenderBuffer> indices;
    std::unique_ptr<RenderBuffer> config;
    std::unique_ptr<RenderBuffer> staging;   // texture then palette memory
    std::unique_ptr<RenderDescriptorSet> render_set;
    std::unique_ptr<RenderDescriptorSet> final_set;
    NdsGpuStamps stamps;
    bool submitted = false;
    // Debug textures, by texture_key.
    std::unordered_map<uint64_t, DecodedTexture> decoded;
    std::unique_ptr<RenderBuffer> decoded_staging;
    uint64_t decoded_staging_bytes = 0;
    std::vector<DecodedUpload> decoded_uploads;
};

struct Targets {
    std::unique_ptr<RenderTexture> color, attr, depth_copy, depth, output;
    // The depth plane alone, for sampling: the default view has the stencil too.
    std::unique_ptr<RenderTextureView> depth_view;
    std::unique_ptr<RenderFramebuffer> main, final;
    // A screenshot's two extra outputs (nds_plume3d_request_capture), made
    // on first use: the scene without the pixel-space polygons, and those
    // alone over a transparent clear.
    std::unique_ptr<RenderTexture> capture[2];
    std::unique_ptr<RenderFramebuffer> capture_final[2];
    uint32_t width = 0, height = 0;

    // The framebuffers hold views of the textures, so they go first
    // (assigning a fresh Targets would free the textures first).
    void release() {
        depth_view.reset();
        main.reset();
        final.reset();
        capture_final[0].reset();
        capture_final[1].reset();
        *this = Targets{};
    }
};

// Screenshots: 0 none, 1 asked for, 2 the capture outputs hold the last
// frame drawn.
std::atomic<int> g_capture_state{0};
// The last raster drawn: width << 32 | height.
std::atomic<uint64_t> g_raster_size{0};
std::atomic<bool> g_ui_wanted{false};

// Which polygons a pass draws.
enum PassFilter { kAllPolygons, kWorldPolygons, kScreenPolygons, kMarkedPolygons };

// The polygons a title marked as its UI, drawn apart at the density of the
// picture (nds_plume3d_request_ui). Only the part of it they take: the targets
// are made for that, and grow when it does.
constexpr uint32_t kMaxUiPolygons = 1024;
struct UiLayer {
    uint32_t want_width = 0, want_height = 0;
    Targets targets;
    Slot slots[kSlots];   // no staging: the main pass uploads the textures
    uint32_t slot = 0;
    bool slots_made = false;
    bool split = false;   // this frame's marked polygons are not in the raster
    int32_t cover_z = 0;  // but those farther than this are (prepare_ui)
    bool failed = false;  // its memory was refused: not asked for again
    NdsPlume3dUi area;
};

struct Renderer {
    bool ready = false;
    bool debug_textures = false;
    // The UI pass of a screenshot: world polygons are drawn as holes (bit 0
    // of the shaders' polygon attribute word), so pixel-space polygons
    // behind the world, such as a backdrop, stay hidden as in the frame.
    bool hole_world = false;
    // The kPlain / kSolid shaders; `variants`: they are in use.
    std::unique_ptr<RenderShader> opaque_variants[4], trans_plain;
    bool variants = false, variants_in_turns = false;
    // Bound where a draw has no decoded texture (debug textures).
    std::unique_ptr<RenderTexture> blank;
    bool blank_uploaded = false;
    // Pipelines are built on first use by the frame, and ahead of it by the
    // warm-up thread; the map is shared between the two.
    std::mutex pipelines_mutex;
    std::thread warm;
    std::atomic<bool> stop_warm{false};
    std::atomic<bool> warm_done{false};
    std::string cache_path;
    size_t saved_pipelines = 0;
    uint32_t built_this_frame = 0;
    uint32_t pending_width = 0, pending_height = 0, pending_frames = 0;
    bool resize_at_once = false;
    uint32_t edge_pixels = 0, want_edge_pixels = 0;
    std::unique_ptr<RenderShader> shaders_vs[2];             // Z, W
    std::unique_ptr<RenderShader> shaders_ps[kNull][2];      // program x Z/W
    std::unique_ptr<RenderShader> fullscreen_vs, null_ps, final_ps;
    std::unique_ptr<RenderPipelineLayout> render_layout, final_layout;
    std::unique_ptr<RenderPipeline> final_pipeline;
    std::unordered_map<uint64_t, std::unique_ptr<RenderPipeline>> pipelines;
    std::unique_ptr<RenderTexture> tex_mem, tex_pal;
    Targets targets;
    Slot slots[kSlots];
    uint32_t slot = 0;
    UiLayer ui;
    uint32_t want_width = 0, want_height = 0;
    uint64_t uploaded_generation = ~0ull;
    uint32_t uploaded_pages = ~0u;
    bool valid = false;
    // What the raster in targets.output was drawn from (same_frame).
    struct Drawn {
        melonDS::Polygon* const* list = nullptr;
        uint32_t count = 0;
        uint64_t textures = 0;
        const void* pages = nullptr;
        uint32_t page_generation = 0;
        uint32_t render_width = 0;
        GxConfig config{};
        uint32_t serial = 0;
        uint32_t ui_width = 0, ui_height = 0;
    } drawn;
    uint64_t reused = 0;
    bool hold_repeats = kHoldRepeats;
    bool held = false;  // `drawn` was kept over a change: the next one draws
    // Since the last log_gpu_times: repeats kept, of them with other textures,
    // and the same list drawn again all the same.
    uint32_t held_count = 0, held_textures = 0, redrawn = 0;
    bool depth_copy = true;
    NdsGpuSums times;
    std::chrono::steady_clock::time_point times_since = std::chrono::steady_clock::now();
    uint64_t timed_polygons = 0;
    double timed_cpu_ms = 0;
    uint64_t frames = 0;

    RendererPolygon polygons[melonDS::kMaxPolygons];
    GxVertex vertex_data[kMaxVertices];
    uint32_t index_data[kMaxIndices];
    uint32_t num_vertices = 0, num_indices = 0;
    int num_polys = 0, num_opaque_polys = -1;
};

Renderer* g_renderer = nullptr;

// With debug textures, t3 is the draw's decoded texture.
RenderDescriptorSetDesc render_set_desc(bool debug_textures) {
    static const RenderDescriptorRange ranges[] = {
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 1, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::CONSTANT_BUFFER, 2, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 3, 1),
    };
    return RenderDescriptorSetDesc(ranges, debug_textures ? 4 : 3);
}

RenderDescriptorSetDesc final_set_desc() {
    static const RenderDescriptorRange ranges[] = {
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 1, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::CONSTANT_BUFFER, 2, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 3, 1),
    };
    return RenderDescriptorSetDesc(ranges, 4);
}

RenderDevice& device() { return *nds_plume_context()->device; }

void wait_slot(Slot& slot) {
    if (!slot.submitted) return;
    nds_plume_context()->queue->waitForCommandFence(slot.fence.get());
    slot.submitted = false;
    double ms[NdsGpuStamps::kMax];
    if (const uint32_t passes = slot.stamps.read(ms))
        g_renderer->times.add(ms, passes);
}

void wait_all(Renderer& r) {
    for (Slot& slot : r.slots) wait_slot(slot);
    for (Slot& slot : r.ui.slots) wait_slot(slot);
}

bool create_shaders(Renderer& r) {
    r.shaders_vs[0] = NDS_SHADER(ndsGxVertZ, "VSMainZ");
    r.shaders_vs[1] = NDS_SHADER(ndsGxVertW, "VSMainW");
    if (r.debug_textures) {
        r.shaders_ps[kOpaque][0] = NDS_SHADER(ndsGxOpaqueZDecoded, "PSOpaqueZDecoded");
        r.shaders_ps[kOpaque][1] = NDS_SHADER(ndsGxOpaqueWDecoded, "PSOpaqueWDecoded");
        r.shaders_ps[kTrans][0] = NDS_SHADER(ndsGxTransZDecoded, "PSTransZDecoded");
        r.shaders_ps[kTrans][1] = NDS_SHADER(ndsGxTransWDecoded, "PSTransWDecoded");
    } else {
        r.shaders_ps[kOpaque][0] = NDS_SHADER(ndsGxOpaqueZ, "PSOpaqueZ");
        r.shaders_ps[kOpaque][1] = NDS_SHADER(ndsGxOpaqueW, "PSOpaqueW");
        r.shaders_ps[kTrans][0] = NDS_SHADER(ndsGxTransZ, "PSTransZ");
        r.shaders_ps[kTrans][1] = NDS_SHADER(ndsGxTransW, "PSTransW");
        r.opaque_variants[kPlain] = NDS_SHADER(ndsGxOpaqueZPlain, "PSOpaqueZPlain");
        r.opaque_variants[kSolid] = NDS_SHADER(ndsGxOpaqueZSolid, "PSOpaqueZSolid");
        r.opaque_variants[kPlain | kSolid] =
            NDS_SHADER(ndsGxOpaqueZPlainSolid, "PSOpaqueZPlainSolid");
        r.trans_plain = NDS_SHADER(ndsGxTransZPlain, "PSTransZPlain");
        r.variants = r.opaque_variants[kPlain] && r.opaque_variants[kSolid] &&
                     r.opaque_variants[kPlain | kSolid] && r.trans_plain;
        // 0: off. ab: on and off in turns, a turn per line of NDS_GPU_TIMES.
        if (const char* v = std::getenv("NDS_PLUME_VARIANTS")) {
            r.variants_in_turns = r.variants && *v == 'a';
            r.variants &= *v != '0';
        }
    }
    r.shaders_ps[kShadow][0] = NDS_SHADER(ndsGxShadowZ, "PSShadowZ");
    r.shaders_ps[kShadow][1] = NDS_SHADER(ndsGxShadowW, "PSShadowW");
    r.fullscreen_vs = NDS_SHADER(ndsFullscreenVert, "VSMain");
    r.null_ps = NDS_SHADER(ndsGxNull, "PSNull");
    r.final_ps = NDS_SHADER(ndsGxFinal, "PSFinal");
    for (auto& vs : r.shaders_vs) if (!vs) return false;
    for (auto& program : r.shaders_ps)
        for (auto& ps : program) if (!ps) return false;
    return r.fullscreen_vs && r.null_ps && r.final_ps;
}

bool create_layouts(Renderer& r) {
    const RenderDescriptorSetDesc render_desc = render_set_desc(r.debug_textures);
    RenderPipelineLayoutDesc desc;
    desc.descriptorSetDescs = &render_desc;
    desc.descriptorSetDescsCount = 1;
    desc.allowInputLayout = true;
    r.render_layout = device().createPipelineLayout(desc);
    const RenderDescriptorSetDesc final_desc = final_set_desc();
    RenderPipelineLayoutDesc fdesc;
    fdesc.descriptorSetDescs = &final_desc;
    fdesc.descriptorSetDescsCount = 1;
    r.final_layout = device().createPipelineLayout(fdesc);
    if (!r.render_layout || !r.final_layout) return false;

    RenderGraphicsPipelineDesc pdesc;
    pdesc.pipelineLayout = r.final_layout.get();
    pdesc.vertexShader = r.fullscreen_vs.get();
    pdesc.pixelShader = r.final_ps.get();
    pdesc.renderTargetFormat[0] = kOutputFormat;
    pdesc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    pdesc.renderTargetCount = 1;
    pdesc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    pdesc.cullMode = RenderCullMode::NONE;
    r.final_pipeline = device().createGraphicsPipeline(pdesc);
    return r.final_pipeline != nullptr;
}

bool pipeline_ready(Renderer& r, const DrawState& s) {
    std::lock_guard<std::mutex> lock(r.pipelines_mutex);
    return r.pipelines.count(s.key()) != 0;
}

RenderPipeline* pipeline_for(Renderer& r, const DrawState& s, bool in_frame = true) {
    const uint64_t key = s.key();
    {
        std::lock_guard<std::mutex> lock(r.pipelines_mutex);
        auto found = r.pipelines.find(key);
        if (found != r.pipelines.end()) return found->second.get();
    }
    const auto build_start = Clock::now();

    static const RenderInputSlot input_slot(0, sizeof(GxVertex));
    static const RenderInputElement input_elements[] = {
        RenderInputElement("POSITION", 0, 0, RenderFormat::R32G32_FLOAT, 0, 0),
        RenderInputElement("TEXCOORD", 0, 1, RenderFormat::R32G32B32A32_UINT, 0, 8),
        RenderInputElement("COLOR", 0, 2, RenderFormat::R8G8B8A8_UINT, 0, 24),
        RenderInputElement("TEXCOORD", 1, 3, RenderFormat::R16G16_SINT, 0, 28),
        RenderInputElement("TEXCOORD", 2, 4, RenderFormat::R32_UINT, 0, 32),
        RenderInputElement("TEXCOORD", 3, 5, RenderFormat::R8G8B8A8_UNORM, 0, 36),
    };

    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = r.render_layout.get();
    if (s.program == kNull) {
        desc.vertexShader = r.fullscreen_vs.get();
        desc.pixelShader = r.null_ps.get();
    } else {
        desc.vertexShader = r.shaders_vs[s.wbuffer].get();
        desc.pixelShader = !s.variant             ? r.shaders_ps[s.program][s.wbuffer].get()
                           : s.program == kTrans ? r.trans_plain.get()
                                                 : r.opaque_variants[s.variant].get();
        desc.inputSlots = &input_slot;
        desc.inputSlotsCount = 1;
        desc.inputElements = input_elements;
        desc.inputElementsCount = uint32_t(std::size(input_elements));
    }
    desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = RenderCullMode::NONE;
    desc.renderTargetCount = s.depth_copy ? 3 : 2;
    desc.renderTargetFormat[0] = kColorFormat;
    desc.renderTargetFormat[1] = kAttrFormat;
    desc.renderTargetFormat[2] = kDepthCopyFormat;
    desc.depthTargetFormat = kDepthFormat;

    // GL blends every draw buffer; the attribute pixel always has alpha 1, so
    // its blend is a replace, and the depth copy is never blended.
    RenderBlendDesc color;
    color.blendEnabled = s.blend;
    color.srcBlend = s.alpha_blend ? RenderBlend::SRC_ALPHA : RenderBlend::ONE;
    color.dstBlend = s.alpha_blend ? RenderBlend::INV_SRC_ALPHA : RenderBlend::ZERO;
    color.blendOp = RenderBlendOperation::ADD;
    color.srcBlendAlpha = RenderBlend::ONE;
    color.dstBlendAlpha = RenderBlend::ONE;
    color.blendOpAlpha = RenderBlendOperation::MAX;
    color.renderTargetWriteMask = s.color_write ? uint8_t(RenderColorWriteEnable::ALL) : 0;
    desc.renderTargetBlend[0] = color;
    RenderBlendDesc attr = RenderBlendDesc::Copy();
    attr.renderTargetWriteMask = s.attr_mask;
    desc.renderTargetBlend[1] = attr;
    RenderBlendDesc depth_copy = RenderBlendDesc::Copy();
    depth_copy.renderTargetWriteMask =
        s.depth_write ? uint8_t(RenderColorWriteEnable::RED) : 0;
    desc.renderTargetBlend[2] = depth_copy;

    desc.depthEnabled = s.depth_test;
    desc.depthWriteEnabled = s.depth_test && s.depth_write;
    desc.depthFunction = s.depth_lequal ? RenderComparisonFunction::LESS_EQUAL
                                        : RenderComparisonFunction::LESS;
    desc.stencilEnabled = true;
    desc.stencilReadMask = s.read_mask;
    desc.stencilWriteMask = s.write_mask;
    desc.dynamicStencilReferenceEnabled = true;
    RenderStencilFaceDesc face;
    face.compareFunction = s.stencil_func;
    face.failOp = s.fail_op;
    face.depthFailOp = s.depth_fail_op;
    face.passOp = s.pass_op;
    desc.stencilFrontFace = face;
    desc.stencilBackFace = face;

    auto pipeline = device().createGraphicsPipeline(desc);
    if (!pipeline) {
        std::fprintf(stderr, "[plume3d] pipeline creation failed (key %016llx)\n",
                     static_cast<unsigned long long>(key));
        return nullptr;
    }
    const double built_ms = ms_since(build_start);
    if (in_frame) {
        ++r.built_this_frame;
        if (built_ms >= 2.0)
            std::fprintf(stderr, "[plume3d] pipeline %016llx built in the frame: %.1f ms\n",
                         static_cast<unsigned long long>(key), built_ms);
    }
    std::lock_guard<std::mutex> lock(r.pipelines_mutex);
    // The other thread may have built the same one meanwhile; keep the first.
    auto inserted = r.pipelines.emplace(key, std::move(pipeline));
    return inserted.first->second.get();
}

// `ui`: the UI layer's, for fewer polygons and with no staging.
bool create_slots(Renderer& r, Slot (&slots)[kSlots], bool ui) {
    const uint64_t vertex_bytes = ui ? kMaxUiPolygons * 11u * sizeof(GxVertex)
                                     : sizeof(r.vertex_data);
    const uint64_t index_bytes = ui ? kMaxUiPolygons * 30u * sizeof(uint32_t)
                                    : sizeof(r.index_data);
    for (Slot& slot : slots) {
        slot.commands = nds_plume_context()->queue->createCommandList();
        slot.fence = device().createCommandFence();
        slot.vertices = device().createBuffer(RenderBufferDesc::VertexBuffer(
            vertex_bytes, RenderHeapType::UPLOAD));
        slot.indices = device().createBuffer(RenderBufferDesc::IndexBuffer(
            index_bytes, RenderHeapType::UPLOAD));
        slot.config = device().createBuffer(
            RenderBufferDesc::UploadBuffer(kConfigBytes, RenderBufferFlag::CONSTANT));
        if (!ui)
            slot.staging = device().createBuffer(
                RenderBufferDesc::UploadBuffer(kStagingBytes));
        slot.render_set = device().createDescriptorSet(render_set_desc(r.debug_textures));
        slot.final_set = device().createDescriptorSet(final_set_desc());
        if (!slot.commands || !slot.fence || !slot.vertices || !slot.indices ||
            !slot.config || (!ui && !slot.staging) || !slot.render_set || !slot.final_set)
            return false;
        slot.render_set->setTexture(0, r.tex_mem.get(), RenderTextureLayout::SHADER_READ);
        slot.render_set->setTexture(1, r.tex_pal.get(), RenderTextureLayout::SHADER_READ);
        slot.render_set->setBuffer(2, slot.config.get(), kConfigBytes);
        slot.final_set->setBuffer(2, slot.config.get(), kConfigBytes);
        if (r.debug_textures)
            slot.render_set->setTexture(3, r.blank.get(), RenderTextureLayout::SHADER_READ);
    }
    return true;
}

// Replaces the raster targets, or the UI layer's, which `slots` draw into.
// Everything that may still sample the old output (the presenter's frames,
// this renderer's own) is drained first.
bool resize_targets(Renderer& r, Targets& t, Slot (&slots)[kSlots], uint32_t width,
                    uint32_t height) {
    nds_plume_host_wait_idle();
    wait_all(r);
    t.release();
    t.color = device().createTexture(RenderTextureDesc::ColorTarget(width, height, kColorFormat));
    t.attr = device().createTexture(RenderTextureDesc::ColorTarget(width, height, kAttrFormat));
    if (r.depth_copy)
        t.depth_copy = device().createTexture(
            RenderTextureDesc::ColorTarget(width, height, kDepthCopyFormat));
    t.depth = device().createTexture(RenderTextureDesc::DepthTarget(width, height, kDepthFormat));
    if (t.depth && !r.depth_copy)
        t.depth_view = t.depth->createTextureView(RenderTextureViewDesc::Texture2D(kDepthFormat));
    t.output = device().createTexture(
        RenderTextureDesc::ColorTarget(width, height, kOutputFormat));
    if (!t.color || !t.attr || !t.depth || !t.output ||
        (r.depth_copy ? !t.depth_copy : !t.depth_view)) {
        t.release();
        return false;
    }
    const RenderTexture* main_colors[] = {t.color.get(), t.attr.get(), t.depth_copy.get()};
    t.main = device().createFramebuffer(
        RenderFramebufferDesc(main_colors, r.depth_copy ? 3 : 2, t.depth.get()));
    const RenderTexture* final_colors[] = {t.output.get()};
    t.final = device().createFramebuffer(RenderFramebufferDesc(final_colors, 1));
    if (!t.main || !t.final) {
        t.release();
        return false;
    }
    t.width = width;
    t.height = height;
    for (Slot& slot : slots) {
        RenderDescriptorSet& set = *slot.final_set;
        set.setTexture(0, t.color.get(), RenderTextureLayout::SHADER_READ);
        set.setTexture(1, t.attr.get(), RenderTextureLayout::SHADER_READ);
        if (r.depth_copy)
            set.setTexture(3, t.depth_copy.get(), RenderTextureLayout::SHADER_READ);
        else
            set.setTexture(3, t.depth.get(), RenderTextureLayout::SHADER_READ,
                           t.depth_view.get());
    }
    std::fprintf(stderr, "[plume3d] %s %ux%u\n", &t == &r.targets ? "3D raster" : "UI layer",
                 width, height);
    return true;
}

// ── Polygon setup (GLRenderer::SetupPolygon / SetupVertex / BuildPolygons) ──

// The shader variants that draw a polygon exactly as the general shaders do.
uint8_t variant_of(const Polygon& p, uint8_t allowed) {
    if (!allowed || p.IsShadowMask || p.IsShadow) return 0;
    const bool full_alpha = (p.Attr & 0x001F0000) == 0x001F0000;
    const uint32_t format = (p.TexParam >> 26) & 7u;
    const uint32_t mode = (p.Attr >> 4) & 3u;
    uint8_t variant = 0;
    // A translucent polygon of full alpha is drawn by both programs; its
    // texture has its own alpha, so it is never a 16 colour one.
    if (format == 3 && mode == 0 && !(p.Attr & melonDS::kTexPageAttrMask) &&
        !(p.Translucent && full_alpha))
        variant |= kPlain;
    // No texture, a decal (the polygon's alpha), or a palette texture whose
    // colour 0 is not transparent.
    if (!p.Translucent && full_alpha &&
        (format == 0 || (mode & 1u) ||
         (format >= 2 && format <= 4 && !(p.TexParam & (1u << 29)))))
        variant |= kSolid;
    return variant & allowed;
}

// What the frame's registers leave of them.
uint8_t variants_for(const Renderer& r, const melonDS::GPU3D& g) {
    if (!r.variants) return 0;
    uint8_t wanted = kPlain | kSolid;
    if (!(g.RenderDispCnt & 1u)) wanted &= ~kPlain;   // textures off
    if (g.RenderAlphaRef >= 31) wanted &= ~kSolid;    // drops even full alpha
    return wanted;
}

void setup_polygon(RendererPolygon* rp, const Polygon* polygon, uint8_t variants) {
    rp->poly = polygon;
    rp->set = nullptr;
    rp->render_key = (polygon->Attr >> 14) & 0x1;
    if (!polygon->IsShadowMask) {
        if (polygon->Translucent) {
            rp->render_key |= polygon->IsShadow ? 0x20000 : 0x10000;
            rp->render_key |= (polygon->Attr >> 10) & 0x2;
            rp->render_key |= (polygon->Attr >> 13) & 0x4;
            rp->render_key |= (polygon->Attr & 0x3F000000) >> 16;
            if ((polygon->Attr & 0x001F0000) == 0x001F0000) rp->render_key |= 0x4000;
            if (melonDS::NearestOfAttr(polygon->Attr)) rp->render_key |= 0x40000;
        } else {
            if ((polygon->Attr & 0x001F0000) == 0) rp->render_key |= 0x2;
            rp->render_key |= (polygon->Attr & 0x3F000000) >> 16;
        }
    } else {
        rp->render_key |= 0x30000;
    }
    rp->render_key |= uint32_t(variant_of(*polygon, variants)) << kVariantKeyShift;
}

// Whether a polygon is part of the game's UI, for a screenshot's split:
// pixel-space polygons (an orthographic projection: the clip matrix has no w
// column), which is how a game draws its text boxes and HUD with the 3D
// engine. Except a backdrop: an opaque one across the whole screen width,
// 48 lines or more, which can only be behind the world (a battle's sky
// gradient), or it would hide it.
bool is_ui_polygon(const Polygon* poly) {
    if (poly->PerspectiveProjection) return false;
    if (poly->Translucent || poly->IsShadowMask || poly->NumVertices == 0) return true;
    int32_t x0 = INT32_MAX, x1 = INT32_MIN, y0 = INT32_MAX, y1 = INT32_MIN;
    for (uint32_t i = 0; i < poly->NumVertices; ++i) {
        const int32_t x = poly->Vertices[i]->FinalPosition[0];
        const int32_t y = poly->Vertices[i]->FinalPosition[1];
        x0 = std::min(x0, x);
        x1 = std::max(x1, x);
        y0 = std::min(y0, y);
        y1 = std::max(y1, y);
    }
    return !(x0 <= 0 && x1 >= 255 && y1 - y0 >= 48);
}

// The polygon attribute word the shaders get (VSInput words.z): blending,
// depth-equal, fog, all six polygon ID bits and the texture page.
uint32_t vertex_attr(const Polygon* poly, bool hole_world) {
    uint32_t attr = poly->Attr & (0x3F00C8F0u | melonDS::kTexPageAttrMask);
    if (hole_world && !is_ui_polygon(poly)) attr |= 1u;
    if (poly->FacingView) attr |= 1u << 8;
    if (poly->WBuffer) attr |= 1u << 9;
    return attr;
}

struct Scale {
    float x, y;   // raster pixels per 1/16 DS pixel
    float left = 0.0f, top = 0.0f;  // the target's corner in the raster
};

GxVertex make_vertex(const Polygon* poly, int vid, const Vertex* vtx, uint32_t vtxattr,
                     Scale scale) {
    GxVertex v;
    v.x = float(vtx->HiresPosition[0]) * scale.x - scale.left;
    v.y = float(vtx->HiresPosition[1]) * scale.y - scale.top;
    v.z = uint32_t(poly->HiresZ[vid]);
    v.w = uint32_t(poly->FinalW[vid]);
    v.r = uint8_t(vtx->FinalColor[0] >> 1);
    v.g = uint8_t(vtx->FinalColor[1] >> 1);
    v.b = uint8_t(vtx->FinalColor[2] >> 1);
    v.a = uint8_t((poly->Attr >> 16) & 0x1F);
    v.s = vtx->TexCoords[0];
    v.t = vtx->TexCoords[1];
    v.attr = vtxattr;
    v.texparam = poly->TexParam;
    v.texpal = poly->TexPalette;
    v.edge[0] = v.edge[1] = v.edge[2] = v.edge[3] = 255;
    return v;
}

void build_polygons(Renderer& r, Scale scale) {
    uint32_t vidx = 0, iidx = 0;
    auto push_vertex = [&](const GxVertex& v) { r.vertex_data[vidx++] = v; };
    auto push_triangle = [&](uint32_t a, uint32_t b, uint32_t c, RendererPolygon& rp) {
        r.index_data[iidx++] = a;
        r.index_data[iidx++] = b;
        r.index_data[iidx++] = c;
        rp.num_indices += 3;
    };
    // One DS pixel, in raster pixels: the thickness of a line polygon.
    const float pixel = scale.y * 16.0f;

    for (int i = 0; i < r.num_polys; ++i) {
        RendererPolygon& rp = r.polygons[i];
        const Polygon* poly = rp.poly;
        rp.indices_offset = iidx;
        rp.num_indices = 0;
        const uint32_t first = vidx;
        const uint32_t vtxattr = vertex_attr(poly, r.hole_world);

        if (poly->Type == 1) {
            // A line: its first two distinct vertices, as a quad one DS pixel
            // thick around the segment.
            int ends[2] = {-1, -1};
            int found = 0;
            for (uint32_t j = 0; j < poly->NumVertices && found < 2; ++j) {
                const Vertex* vtx = poly->Vertices[j];
                if (found == 1 &&
                    vtx->FinalPosition[0] == poly->Vertices[ends[0]]->FinalPosition[0] &&
                    vtx->FinalPosition[1] == poly->Vertices[ends[0]]->FinalPosition[1])
                    continue;
                ends[found++] = int(j);
            }
            if (found < 2) continue;
            GxVertex a = make_vertex(poly, ends[0], poly->Vertices[ends[0]], vtxattr, scale);
            GxVertex b = make_vertex(poly, ends[1], poly->Vertices[ends[1]], vtxattr, scale);
            const float dx = b.x - a.x, dy = b.y - a.y;
            const float len = std::sqrt(dx * dx + dy * dy);
            if (len <= 0.0f) continue;
            const float nx = -dy / len * pixel * 0.5f, ny = dx / len * pixel * 0.5f;
            // One DS pixel thick, it is all edge.
            a.edge[0] = b.edge[0] = 0;
            GxVertex q[4] = {a, a, b, b};
            q[0].x += nx; q[0].y += ny;
            q[1].x -= nx; q[1].y -= ny;
            q[2].x -= nx; q[2].y -= ny;
            q[3].x += nx; q[3].y += ny;
            for (const GxVertex& v : q) push_vertex(v);
            push_triangle(first, first + 1, first + 2, rp);
            push_triangle(first, first + 2, first + 3, rp);
        } else if (poly->NumVertices == 3) {
            // Barycentrics: component j is zero on the edge opposite vertex j.
            for (int j = 0; j < 3; ++j) {
                GxVertex v = make_vertex(poly, j, poly->Vertices[j], vtxattr, scale);
                for (int k = 0; k < 3; ++k) v.edge[k] = j == k ? 255 : 0;
                push_vertex(v);
            }
            push_triangle(first, first + 1, first + 2, rp);
        } else {
            // GLRenderer's "better polygons": a fan around a perspective
            // correct centre vertex, which melonDS enables above 1x.
            const uint32_t n = poly->NumVertices;
            float cx = 0, cy = 0, cz = 0, cw = 0, cr = 0, cg = 0, cb = 0, cs = 0, ct = 0;
            for (uint32_t j = 0; j < n; ++j) {
                const Vertex* vtx = poly->Vertices[j];
                cx += float(vtx->HiresPosition[0]);
                cy += float(vtx->HiresPosition[1]);
                const float fw = float(poly->FinalW[j]) * float(n);
                cw += 1.0f / fw;
                if (poly->WBuffer) cz += float(poly->HiresZ[j]) / fw;
                else cz += float(poly->HiresZ[j]);
                cr += float(vtx->FinalColor[0] >> 1) / fw;
                cg += float(vtx->FinalColor[1] >> 1) / fw;
                cb += float(vtx->FinalColor[2] >> 1) / fw;
                cs += float(vtx->TexCoords[0]) / fw;
                ct += float(vtx->TexCoords[1]) / fw;
            }
            cw = 1.0f / cw;
            if (poly->WBuffer) cz *= cw;
            else cz /= float(n);
            GxVertex c = make_vertex(poly, 0, poly->Vertices[0], vtxattr, scale);
            c.x = cx / float(n) * scale.x - scale.left;
            c.y = cy / float(n) * scale.y - scale.top;
            c.z = uint32_t(cz);
            c.w = uint32_t(cw);
            c.r = uint8_t(cr * cw);
            c.g = uint8_t(cg * cw);
            c.b = uint8_t(cb * cw);
            c.s = int16_t(cs * cw);
            c.t = int16_t(ct * cw);
            push_vertex(c);
            // The outline is the rim of the fan, the spokes are not edges:
            // one weight, 1 at the centre and 0 on the rim.
            for (uint32_t j = 0; j < n; ++j) {
                GxVertex v = make_vertex(poly, int(j), poly->Vertices[j], vtxattr, scale);
                v.edge[0] = 0;
                push_vertex(v);
                if (j >= 1) push_triangle(first, vidx - 2, vidx - 1, rp);
            }
            push_triangle(first, vidx - 1, first + 1, rp);
        }
    }
    r.num_vertices = vidx;
    r.num_indices = iidx;
}

// ── The passes (GLRenderer::RenderSceneChunk) ───────────────────────────

class Scene {
public:
    // With no command list, nothing is drawn: every state the passes would
    // bind is collected into `states` instead (the warm-up's list).
    // `base_set` is the descriptor set bound when the scene starts.
    Scene(Renderer& r, RenderCommandList* commands, bool wbuffer,
          std::vector<DrawState>* states = nullptr, RenderDescriptorSet* base_set = nullptr)
        : r_(r), commands_(commands), states_(states), base_set_(base_set),
          bound_set_(base_set) {
        s_.wbuffer = wbuffer;
        s_.depth_copy = r.depth_copy;
    }

    DrawState& state() { return s_; }
    void program(Program p) { s_.program = p; }
    void depth_func(bool lequal) { s_.depth_lequal = lequal; }
    void depth_mask(bool write) { s_.depth_write = write; }
    void color_mask(bool write) { s_.color_write = write; }
    void attr_mask(bool r, bool g, bool b, bool a) {
        s_.attr_mask = uint8_t((r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0));
    }
    void blend(bool enabled) { s_.blend = enabled; }
    void stencil_func(RenderComparisonFunction func, uint32_t ref, uint32_t mask) {
        s_.stencil_func = func;
        ref_ = ref & 0xFF;
        s_.read_mask = uint8_t(mask);
    }
    void stencil_op(RenderStencilOp fail, RenderStencilOp depth_fail, RenderStencilOp pass) {
        s_.fail_op = fail;
        s_.depth_fail_op = depth_fail;
        s_.pass_op = pass;
    }
    void stencil_mask(uint32_t mask) { s_.write_mask = uint8_t(mask); }

    int single(int i) {
        pick_variant(r_.polygons[i].render_key);
        draw(r_.polygons[i].indices_offset, r_.polygons[i].num_indices, r_.polygons[i].set);
        return 1;
    }

    // With debug textures, a batch also ends where the texture changes.
    int batch(int i) {
        const uint32_t key = r_.polygons[i].render_key;
        pick_variant(key);
        const RenderDescriptorSet* set = r_.polygons[i].set;
        int count = 0;
        uint32_t indices = 0;
        for (int end = i; end < r_.num_polys && r_.polygons[end].render_key == key &&
                          r_.polygons[end].set == set;
             ++end) {
            ++count;
            indices += r_.polygons[end].num_indices;
        }
        draw(r_.polygons[i].indices_offset, indices, r_.polygons[i].set);
        return count;
    }

    // glClear(GL_STENCIL_BUFFER_BIT) under the current stencil write mask.
    void clear_stencil() {
        const DrawState saved = s_;
        const uint32_t saved_ref = ref_;
        s_.program = kNull;
        s_.variant = 0;
        s_.depth_test = false;
        s_.depth_write = false;
        s_.color_write = false;
        s_.attr_mask = 0;
        s_.blend = false;
        s_.stencil_func = RenderComparisonFunction::ALWAYS;
        s_.fail_op = s_.depth_fail_op = s_.pass_op = RenderStencilOp::REPLACE;
        ref_ = 0;
        bind();
        if (commands_ && !failed_) commands_->drawInstanced(3, 1, 0, 0);
        s_ = saved;
        ref_ = saved_ref;
    }

    bool failed() const { return failed_; }

private:
    void pick_variant(uint32_t render_key) {
        s_.variant = s_.wbuffer ? 0 : uint8_t(render_key >> kVariantKeyShift) & 3u;
        if (s_.program == kTrans) s_.variant &= kPlain;
        if (s_.program == kShadow) s_.variant = 0;
    }

    void bind() {
        if (!commands_) {
            if (states_) states_->push_back(s_);
            return;
        }
        // A variant still to be built is not worth a stall: the general shader
        // draws the same until the warm-up gets to it.
        DrawState s = s_;
        if (s.variant && !r_.warm_done.load() && !pipeline_ready(r_, s)) s.variant = 0;
        RenderPipeline* pipeline = pipeline_for(r_, s);
        if (!pipeline) { failed_ = true; return; }
        if (pipeline != bound_) {
            commands_->setPipeline(pipeline);
            bound_ = pipeline;
        }
        // Vulkan drops a dynamic reference when a pipeline is bound.
        commands_->setStencilReference(ref_);
    }

    void draw(uint32_t first, uint32_t count, RenderDescriptorSet* set) {
        if (count == 0 && commands_) return;
        bind();
        if (failed_ || !commands_) return;
        if (!set) set = base_set_;
        if (set && set != bound_set_) {
            commands_->setGraphicsDescriptorSet(set, 0);
            bound_set_ = set;
        }
        commands_->drawIndexedInstanced(count, 1, first, 0, 0);
    }

    Renderer& r_;
    RenderCommandList* commands_;
    std::vector<DrawState>* states_;
    RenderDescriptorSet* base_set_;
    const RenderDescriptorSet* bound_set_;
    DrawState s_;
    uint32_t ref_ = 0;
    const RenderPipeline* bound_ = nullptr;
    bool failed_ = false;
};

using Cmp = RenderComparisonFunction;
using Op = RenderStencilOp;

// The depth of the translucent polygons marked with melonDS::kNearestAttrBit,
// from the first one on: drawn after it with LESS_EQUAL, by the same program,
// only the nearest passes. Leaves blending off.
void nearest_depth(Renderer& r, Scene& gl, int first) {
    gl.program(kTrans);
    gl.blend(false);
    gl.color_mask(false);
    gl.attr_mask(false, false, false, false);
    gl.depth_mask(true);
    gl.depth_func(false);
    gl.stencil_func(Cmp::ALWAYS, 0, 0xFF);
    gl.stencil_op(Op::KEEP, Op::KEEP, Op::KEEP);
    gl.stencil_mask(0xFF);
    for (int i = first; i < r.num_polys;)
        i += (r.polygons[i].render_key & 0x40000) ? gl.batch(i) : 1;
}

void render_scene(Renderer& r, Scene& gl, uint32_t disp_cnt, uint32_t clear_attr1) {
    const bool fog = (disp_cnt & (1 << 7)) != 0;
    bool nearest_done = false;

    // Pass 1: opaque pixels.
    gl.program(kOpaque);
    gl.attr_mask(true, true, fog, false);
    gl.depth_func(false);
    gl.depth_mask(true);
    for (int i = 0; i < r.num_polys;) {
        const RendererPolygon& rp = r.polygons[i];
        if (rp.poly->IsShadowMask || rp.poly->Translucent) { ++i; continue; }
        gl.depth_func((rp.poly->Attr & (1 << 14)) != 0);
        gl.stencil_func(Cmp::ALWAYS, (rp.poly->Attr >> 24) & 0x3F, 0xFF);
        gl.stencil_op(Op::KEEP, Op::KEEP, Op::REPLACE);
        gl.stencil_mask(0xFF);
        i += gl.batch(i);
    }

    gl.blend(true);
    gl.state().alpha_blend = (disp_cnt & (1 << 3)) != 0;

    if (r.num_opaque_polys > -1) {
        // Pass 2: translucent pixels against a clear plane of alpha zero
        // must be drawn with blending disabled.
        if ((clear_attr1 & 0x001F0000) == 0) {
            gl.blend(false);
            for (int i = 0; i < r.num_polys;) {
                const RendererPolygon& rp = r.polygons[i];
                const uint32_t attr = rp.poly->Attr;
                if (rp.poly->IsShadowMask) {
                    gl.program(kShadow);
                    gl.blend(false);
                    gl.color_mask(false);
                    gl.attr_mask(false, false, false, false);
                    gl.depth_mask(false);
                    gl.depth_func(false);
                    gl.stencil_func(Cmp::EQUAL, 0xFF, 0xFF);
                    gl.stencil_op(Op::KEEP, Op::INVERT, Op::KEEP);
                    gl.stencil_mask(0x01);
                    i += gl.batch(i);
                } else if (rp.poly->Translucent) {
                    const bool need_opaque = (attr & 0x001F0000) == 0x001F0000;
                    const uint32_t polyid = (attr >> 24) & 0x3F;
                    const bool nearest = melonDS::NearestOfAttr(attr);
                    if (nearest && !nearest_done) {
                        nearest_depth(r, gl, i);
                        nearest_done = true;
                    }
                    gl.depth_func(nearest || (attr & (1 << 14)) != 0);
                    if (need_opaque) {
                        gl.program(kOpaque);
                        gl.blend(false);
                        gl.color_mask(true);
                        gl.attr_mask(true, true, fog, false);
                        gl.stencil_func(Cmp::ALWAYS, polyid, 0xFF);
                        gl.stencil_op(Op::KEEP, Op::KEEP, Op::REPLACE);
                        gl.stencil_mask(0xFF);
                        gl.depth_mask(true);
                        gl.single(i);
                    }
                    gl.program(kTrans);
                    const bool trans_fog = !(attr & (1 << 15)) && fog;
                    if (rp.poly->IsShadow) {
                        // A shadow against the clear plane only passes when its
                        // polygon ID matches the clear plane's.
                        const uint32_t clear_id = (clear_attr1 >> 24) & 0x3F;
                        if (polyid != clear_id) { ++i; continue; }
                        gl.blend(true);
                        gl.color_mask(true);
                        gl.attr_mask(false, false, trans_fog, false);
                        gl.stencil_func(Cmp::EQUAL, 0xFE, 0xFF);
                        gl.stencil_op(Op::KEEP, Op::KEEP, Op::INVERT);
                        gl.stencil_mask(~(0x40 | polyid));
                        gl.depth_mask((attr & (1 << 11)) != 0);
                        i += need_opaque ? gl.single(i) : gl.batch(i);
                    } else {
                        // melonDS GL writes 0x40|polyid here with INVERT under
                        // the write mask ~(0x40|polyid), which would need a
                        // pipeline per polygon ID. Before pass 3 only the clear
                        // plane (0xFF, or 0xFE under a shadow mask) has bit 7
                        // set, so testing bit 7 and replacing with the dynamic
                        // reference writes the same 0x40|polyid with one
                        // pipeline. (On 0xFE, GL's INVERT also flips bit 0 of
                        // the ID; nothing reads that.)
                        gl.color_mask(true);
                        gl.attr_mask(false, false, trans_fog, false);
                        gl.stencil_func(Cmp::NOT_EQUAL, 0x40 | polyid, 0x80);
                        gl.stencil_op(Op::KEEP, Op::KEEP, Op::REPLACE);
                        gl.stencil_mask(0xFF);
                        gl.depth_mask((attr & (1 << 11)) != 0);
                        i += need_opaque ? gl.single(i) : gl.batch(i);
                    }
                } else {
                    ++i;
                }
            }
            gl.blend(true);
            gl.stencil_mask(0xFF);
        }

        // Pass 3: translucent pixels.
        for (int i = 0; i < r.num_polys;) {
            const RendererPolygon& rp = r.polygons[i];
            const uint32_t attr = rp.poly->Attr;
            if (rp.poly->IsShadowMask) {
                gl.stencil_mask(0x80);
                gl.clear_stencil();
                gl.program(kShadow);
                gl.blend(false);
                gl.color_mask(false);
                gl.attr_mask(false, false, false, false);
                gl.depth_mask(false);
                gl.depth_func(false);
                gl.stencil_func(Cmp::ALWAYS, 0x80, 0x80);
                gl.stencil_op(Op::KEEP, Op::REPLACE, Op::KEEP);
                i += gl.batch(i);
            } else if (rp.poly->Translucent) {
                const bool need_opaque = (attr & 0x001F0000) == 0x001F0000;
                const uint32_t polyid = (attr >> 24) & 0x3F;
                const bool nearest = melonDS::NearestOfAttr(attr);
                if (nearest && !nearest_done) {
                    nearest_depth(r, gl, i);
                    nearest_done = true;
                }
                gl.depth_func(nearest || (attr & (1 << 14)) != 0);
                if (need_opaque) {
                    gl.program(kOpaque);
                    gl.blend(false);
                    gl.color_mask(true);
                    gl.attr_mask(true, true, fog, false);
                    gl.stencil_func(Cmp::ALWAYS, polyid, 0xFF);
                    gl.stencil_op(Op::KEEP, Op::KEEP, Op::REPLACE);
                    gl.stencil_mask(0xFF);
                    gl.depth_mask(true);
                    gl.single(i);
                }
                gl.program(kTrans);
                const bool trans_fog = !(attr & (1 << 15)) && fog;
                if (rp.poly->IsShadow) {
                    gl.blend(false);
                    gl.color_mask(false);
                    gl.attr_mask(false, false, false, false);
                    gl.depth_mask(false);
                    gl.stencil_func(Cmp::EQUAL, polyid, 0x3F);
                    gl.stencil_op(Op::KEEP, Op::KEEP, Op::ZERO);
                    gl.stencil_mask(0x80);
                    gl.single(i);

                    gl.blend(true);
                    gl.color_mask(true);
                    gl.attr_mask(false, false, trans_fog, false);
                    gl.stencil_func(Cmp::EQUAL, 0xC0 | polyid, 0x80);
                    gl.stencil_op(Op::KEEP, Op::KEEP, Op::REPLACE);
                    gl.stencil_mask(0x7F);
                    gl.depth_mask((attr & (1 << 11)) != 0);
                    i += gl.single(i);
                } else {
                    gl.blend(true);
                    gl.color_mask(true);
                    gl.attr_mask(false, false, trans_fog, false);
                    gl.stencil_func(Cmp::NOT_EQUAL, 0x40 | polyid, 0x7F);
                    gl.stencil_op(Op::KEEP, Op::KEEP, Op::REPLACE);
                    gl.stencil_mask(0x7F);
                    gl.depth_mask((attr & (1 << 11)) != 0);
                    i += need_opaque ? gl.single(i) : gl.batch(i);
                }
            } else {
                ++i;
            }
        }
    }
}

void fill_config(GxConfig& c, const melonDS::GPU3D& g, const Targets& t, uint32_t edge_pixels) {
    std::memset(&c, 0, sizeof(c));
    c.screen_size[0] = float(t.width);
    c.screen_size[1] = float(t.height);
    c.disp_cnt = g.RenderDispCnt;
    c.alpha_ref = g.RenderAlphaRef;
    for (int i = 0; i < 32; ++i)
        c.toon[i / 2] |= uint32_t(g.RenderToonTable[i]) << (16 * (i & 1));
    for (int i = 0; i < 8; ++i) c.edge[i] = g.RenderEdgeTable[i];
    for (int i = 0; i < 32; ++i)
        c.fog_density[i / 2] |= ((g.RenderFogDensityTable[i] & 0xFFu) |
                                 (g.RenderFogDensityTable[i + 1] & 0xFFu) << 8) << (16 * (i & 1));
    c.fog_last = g.RenderFogDensityTable[32] & 0xFFu;
    c.fog_color = g.RenderFogColor;
    for (int i = 0; i < 3; ++i) {
        const uint32_t v = (g.RenderFogColor >> (5 * i)) & 0x1Fu;
        c.fog_to[i] = float(v ? v * 2u + 1u : 0u);
    }
    c.fog_to[3] = float((g.RenderFogColor >> 16) & 0x1Fu);
    c.fog_offset = g.RenderFogOffset;
    c.fog_shift = g.RenderFogShift;
    // The outline width, as the neighbour distance it tests: what the host
    // asked for (one presented pixel).
    c.edge_distance = std::max(edge_pixels, 1u);
    c.clear_poly_id = (g.RenderClearAttr1 >> 24) & 0x3F;
    c.clear_depth = ((g.RenderClearAttr2 & 0x7FFF) * 0x200) + 0x1FF;
    if (g.TexPageData) {
        for (uint32_t p = 1; p < melonDS::kTexPages; ++p) {
            const melonDS::GPU3D::TexPage& page = g.TexPages[p];
            c.tex_pages[p][0] = page.TexLo;
            c.tex_pages[p][1] = page.TexSize;
            c.tex_pages[p][2] = page.PalLo / 2u;
            c.tex_pages[p][3] = page.PalSize / 2u;
        }
    }
}

// Every pipeline the passes can bind, found by running them dry over
// polygons of each kind, under each frame-wide state they branch on. The one
// left out is pass 2's translucent shadow, whose stencil mask depends on the
// clear plane's polygon ID, beyond the two IDs tried here.
std::vector<DrawState> warm_states(Renderer& r) {
    std::vector<Polygon> polys;
    const auto add = [&](uint32_t attr, bool translucent, bool shadow_mask, bool shadow,
                         uint32_t texparam = 0) {
        Polygon p{};
        p.TexParam = texparam;
        p.Attr = attr;
        p.Translucent = translucent;
        p.IsShadowMask = shadow_mask;
        p.IsShadow = shadow;
        polys.push_back(p);
    };
    constexpr uint32_t kPlainTexture = 3u << 26, kHoles = 1u << 29;
    for (uint32_t equal = 0; equal < 2; ++equal)
        for (uint32_t texparam : {0u, kPlainTexture, kPlainTexture | kHoles, (4u << 26) | kHoles})
            add((31u << 16) | (equal << 14), false, false, false, texparam);
    add(10u << 16, true, true, false);
    for (uint32_t shadow = 0; shadow < 2; ++shadow)
        for (uint32_t alpha : {15u, 31u})
            for (uint32_t equal = 0; equal < 2; ++equal)
                for (uint32_t fog = 0; fog < 2; ++fog)
                    for (uint32_t depth = 0; depth < 2; ++depth)
                        for (uint32_t texparam : {0u, kPlainTexture})
                            add((alpha << 16) | (equal << 14) | (fog << 15) | (depth << 11),
                                true, false, shadow != 0, texparam);
    for (uint32_t fog = 0; fog < 2; ++fog)
        for (uint32_t depth = 0; depth < 2; ++depth)
            for (uint32_t texparam : {0u, kPlainTexture})
                add((15u << 16) | (fog << 15) | (depth << 11) | melonDS::kNearestAttrBit, true,
                    false, false, texparam);

    std::vector<DrawState> states;
    for (uint32_t clear_id : {0u, 63u}) {
        for (Polygon& p : polys)
            if (p.IsShadow) p.Attr = (p.Attr & 0x00FFFFFFu) | (clear_id << 24);
        r.num_polys = 0;
        r.num_opaque_polys = -1;
        for (const Polygon& p : polys) {
            setup_polygon(&r.polygons[r.num_polys], &p, r.variants ? kPlain | kSolid : 0);
            if (r.num_opaque_polys < 0 && p.Translucent) r.num_opaque_polys = r.num_polys;
            ++r.num_polys;
        }
        for (uint32_t frame = 0; frame < 16; ++frame) {
            const uint32_t disp_cnt = ((frame & 1) ? (1u << 7) : 0u) | ((frame & 2) ? (1u << 3) : 0u);
            const uint32_t clear_attr1 = ((frame & 4) ? (31u << 16) : 0u) | (clear_id << 24);
            Scene scene(r, nullptr, (frame & 8) != 0, &states);
            render_scene(r, scene, disp_cnt, clear_attr1);
            // The stencil-clearing fullscreen draw.
            scene.stencil_mask(0x80);
            scene.clear_stencil();
        }
    }
    r.num_polys = 0;
    r.num_opaque_polys = -1;
    std::vector<DrawState> unique;
    for (const DrawState& s : states) {
        const uint64_t key = s.key();
        if (std::none_of(unique.begin(), unique.end(),
                         [key](const DrawState& u) { return u.key() == key; }))
            unique.push_back(s);
    }
    // The general shaders first: they can stand in for the others.
    std::stable_sort(unique.begin(), unique.end(), [](const DrawState& a, const DrawState& b) {
        return (a.variant != 0) < (b.variant != 0);
    });
    return unique;
}

// ── Debug textures: gx.hlsl's TextureLookup on the CPU ──────────────────

// What texMem / texPal hold, read where the shader reads them: VRAM, then
// the texture pages below it, zero past the end (an out of range Load).
struct TexMemory {
    const melonDS::GPU& gpu;
    const melonDS::GPU3D& g3;
    uint32_t page;

    uint32_t byte(int32_t addr) const {
        uint32_t a = uint32_t(addr);
        if (page != 0 && g3.TexPageData) {
            const melonDS::GPU3D::TexPage& p = g3.TexPages[page];
            const uint32_t off = a - p.TexLo;
            if (off < p.TexSize) a = 0x80000u + page * 0x20000u + off;
        }
        if (a < kTexMemBytes) return gpu.VRAMFlat_Texture[a];
        a -= uint32_t(kTexMemBytes);
        const uint32_t p = a / melonDS::kTexPageTexBytes;
        if (!g3.TexPageData || p >= melonDS::kTexPages) return 0;
        return g3.TexPageTexture(p)[a % melonDS::kTexPageTexBytes];
    }

    uint32_t pal_entry(int32_t addr) const {
        uint32_t a = uint32_t(addr);
        if (page != 0 && g3.TexPageData) {
            const melonDS::GPU3D::TexPage& p = g3.TexPages[page];
            const uint32_t off = a - p.PalLo / 2u;
            if (off < p.PalSize / 2u) a = 0x10000u + page * 0x4000u + off;
        }
        uint16_t c = 0;
        if (a < kTexPalBytes / 2) {
            std::memcpy(&c, gpu.VRAMFlat_TexPal + a * 2, 2);
            return c;
        }
        a -= uint32_t(kTexPalBytes / 2);
        const uint32_t p = a / (melonDS::kTexPagePalBytes / 2);
        if (!g3.TexPageData || p >= melonDS::kTexPages) return 0;
        std::memcpy(&c, g3.TexPagePalette(p) + (a % (melonDS::kTexPagePalBytes / 2)) * 2, 2);
        return c;
    }
};

struct Texel {
    float r, g, b, a;
};

Texel bgr555(uint32_t c, float a) {
    return {float(c & 31u) / 31.0f, float((c >> 5) & 31u) / 31.0f,
            float((c >> 10) & 31u) / 31.0f, a};
}

Texel pal_color(const TexMemory& m, int32_t addr) {
    const uint32_t c = m.pal_entry(addr);
    return bgr555(c, float(c >> 15));
}

// The texel at (x, y), already wrapped: the Fetch* functions of gx.hlsl.
Texel decode_texel(const TexMemory& m, int32_t texparam, int32_t paladdr, int32_t x, int32_t y) {
    const int32_t tw = 8 << ((texparam >> 20) & 0x7);
    const int32_t base = (texparam & 0xFFFF) << 3;
    const float alpha0 = (texparam & (1 << 29)) != 0 ? 0.0f : 1.0f;
    switch ((texparam >> 26) & 0x7) {
        case 1: {   // A3I5
            const int32_t pixel = int32_t(m.byte(base + y * tw + x));
            int32_t alpha = pixel & 0xE0;
            alpha = (alpha >> 3) + (alpha >> 6);
            Texel t = pal_color(m, (paladdr << 3) + (pixel & 0x1F));
            t.a = float(alpha) / 31.0f;
            return t;
        }
        case 2: {   // 4 colours
            int32_t pixel = int32_t(m.byte(base + ((y * tw + x) >> 2)));
            pixel = (pixel >> (2 * (x & 3))) & 0x03;
            Texel t = pal_color(m, (paladdr << 2) + pixel);
            t.a = pixel > 0 ? 1.0f : alpha0;
            return t;
        }
        case 3: {   // 16 colours
            int32_t pixel = int32_t(m.byte(base + ((y * tw + x) >> 1)));
            pixel = (x & 1) != 0 ? (pixel >> 4) : (pixel & 0x0F);
            Texel t = pal_color(m, (paladdr << 3) + pixel);
            t.a = pixel > 0 ? 1.0f : alpha0;
            return t;
        }
        case 4: {   // 256 colours
            const int32_t pixel = int32_t(m.byte(base + y * tw + x));
            Texel t = pal_color(m, (paladdr << 3) + pixel);
            t.a = pixel > 0 ? 1.0f : alpha0;
            return t;
        }
        case 5: {   // 4x4 compressed
            const int32_t addr = base + ((y & 0x3FC) * (tw >> 2)) + (x & 0x3FC) + (y & 0x3);
            const int32_t val = (int32_t(m.byte(addr)) >> (2 * (x & 0x3))) & 0x3;
            int32_t slot1addr = 0x20000 + ((addr & 0x1FFFC) >> 1);
            if (addr >= 0x40000) slot1addr += 0x10000;
            int32_t palinfo = int32_t(m.byte(slot1addr)) | (int32_t(m.byte(slot1addr + 1)) << 8);
            const int32_t pal = (paladdr << 3) + ((palinfo & 0x3FFF) << 1);
            palinfo >>= 14;
            const auto mix = [&](float wa, float wb) {
                const Texel a = pal_color(m, pal), b = pal_color(m, pal + 1);
                return Texel{(a.r * wa + b.r * wb) / 8.0f, (a.g * wa + b.g * wb) / 8.0f,
                             (a.b * wa + b.b * wb) / 8.0f, 1.0f};
            };
            const auto opaque = [&](int32_t i) {
                Texel t = pal_color(m, pal + i);
                t.a = 1.0f;
                return t;
            };
            if (val == 0) return opaque(0);
            if (val == 1) return opaque(1);
            if (val == 2) {
                if (palinfo == 1) {
                    const Texel a = pal_color(m, pal), b = pal_color(m, pal + 1);
                    return {(a.r + b.r) / 2.0f, (a.g + b.g) / 2.0f, (a.b + b.b) / 2.0f, 1.0f};
                }
                if (palinfo == 3) return mix(5.0f, 3.0f);
                return opaque(2);
            }
            if (palinfo == 2) return opaque(3);
            if (palinfo == 3) return mix(3.0f, 5.0f);
            return {0.0f, 0.0f, 0.0f, 0.0f};
        }
        case 6: {   // A5I3
            const int32_t pixel = int32_t(m.byte(base + y * tw + x));
            Texel t = pal_color(m, (paladdr << 3) + (pixel & 0x07));
            t.a = float((pixel & 0xF8) >> 3) / 31.0f;
            return t;
        }
        default: {   // direct colour
            const int32_t at = base + ((y * tw + x) << 1);
            const uint32_t lo = m.byte(at), hi = m.byte(at + 1);
            return {float(lo & 0x1F) / 31.0f, float((lo >> 5) | ((hi & 0x03) << 3)) / 31.0f,
                    float((hi & 0x7C) >> 2) / 31.0f, float(hi >> 7)};
        }
    }
}

// What a decoded texture depends on: TEXIMAGE_PARAM without the wrap and
// texcoord transform bits, the palette base and the texture page. 0 for an
// untextured polygon.
uint64_t texture_key(const Polygon* poly, uint32_t disp_cnt) {
    if (((poly->TexParam >> 26) & 0x7) == 0 || (disp_cnt & 1u) == 0) return 0;
    return uint64_t(poly->TexParam & 0x3FF0FFFFu) | (uint64_t(poly->TexPalette & 0x1FFFu) << 32) |
           (uint64_t(melonDS::TexPageOfAttr(vertex_attr(poly, false))) << 48);
}

std::string texture_name(uint64_t key) {
    static const char* const kFormats[] = {"none", "A3I5", "I2", "I4", "I8", "4x4", "A5I3", "direct"};
    const uint32_t texparam = uint32_t(key);
    char name[96];
    std::snprintf(name, sizeof(name), "%s %ux%u tex 0x%05X pal 0x%04X%s page %u",
                  kFormats[(texparam >> 26) & 7], 8u << ((texparam >> 20) & 7),
                  8u << ((texparam >> 23) & 7), (texparam & 0xFFFFu) << 3,
                  uint32_t(key >> 32) & 0x1FFFu, (texparam & (1u << 29)) ? " color0" : "",
                  uint32_t(key >> 48));
    return name;
}

// Gives every textured polygon of the frame its decoded texture's set,
// decoding the textures that are new or whose memory changed into the
// slot's staging (copied by the frame's command list, slot.decoded_uploads).
void prepare_decoded(Renderer& r, Slot& slot, const melonDS::GPU& gpu,
                     uint64_t texture_generation) {
    const melonDS::GPU3D& g3 = gpu.GPU3D;
    slot.decoded_uploads.clear();
    std::vector<std::pair<uint64_t, DecodedTexture*>> stale;
    uint64_t bytes = 0;
    const auto add_upload = [&](RenderTexture* texture, uint32_t width, uint32_t height) {
        // D3D12: rows of 256 bytes, footprints at 512.
        const uint32_t row_width = (width + 15u) & ~15u;
        bytes = (bytes + 511u) & ~uint64_t(511u);
        slot.decoded_uploads.push_back({texture, width, height, row_width, bytes});
        bytes += uint64_t(row_width) * height * kDecodedTexelBytes;
    };
    if (!r.blank_uploaded) add_upload(r.blank.get(), 1, 1);

    for (int i = 0; i < r.num_polys; ++i) {
        RendererPolygon& rp = r.polygons[i];
        const uint64_t key = texture_key(rp.poly, g3.RenderDispCnt);
        if (key == 0) continue;
        DecodedTexture& d = slot.decoded[key];
        if (!d.texture) {
            const uint32_t texparam = uint32_t(key);
            d.texture = device().createTexture(RenderTextureDesc::Texture2D(
                8u << ((texparam >> 20) & 7), 8u << ((texparam >> 23) & 7), 1, kDecodedFormat));
            d.set = device().createDescriptorSet(render_set_desc(true));
            if (!d.texture || !d.set) {
                slot.decoded.erase(key);
                continue;
            }
            d.texture->setName(texture_name(key));
            d.set->setTexture(0, r.tex_mem.get(), RenderTextureLayout::SHADER_READ);
            d.set->setTexture(1, r.tex_pal.get(), RenderTextureLayout::SHADER_READ);
            d.set->setBuffer(2, slot.config.get(), kConfigBytes);
            d.set->setTexture(3, d.texture.get(), RenderTextureLayout::SHADER_READ);
            d.texture_generation = ~texture_generation;
        }
        if (d.frame != r.frames + 1 &&
            (d.texture_generation != texture_generation ||
             d.page_generation != g3.TexPageGeneration)) {
            d.texture_generation = texture_generation;
            d.page_generation = g3.TexPageGeneration;
            stale.emplace_back(key, &d);
        }
        d.frame = r.frames + 1;
        rp.set = d.set.get();
    }
    // Textures this frame does not draw with go (the slot's last frame that
    // could use them is done).
    for (auto it = slot.decoded.begin(); it != slot.decoded.end();) {
        if (it->second.frame != r.frames + 1) it = slot.decoded.erase(it);
        else ++it;
    }
    const size_t first_texture = slot.decoded_uploads.size();
    for (const auto& [key, d] : stale) {
        const uint32_t texparam = uint32_t(key);
        add_upload(d->texture.get(), 8u << ((texparam >> 20) & 7), 8u << ((texparam >> 23) & 7));
    }
    if (slot.decoded_uploads.empty()) return;

    if (bytes > slot.decoded_staging_bytes) {
        slot.decoded_staging = device().createBuffer(RenderBufferDesc::UploadBuffer(bytes));
        slot.decoded_staging_bytes = slot.decoded_staging ? bytes : 0;
    }
    auto* out = slot.decoded_staging ? static_cast<uint8_t*>(slot.decoded_staging->map()) : nullptr;
    if (!out) {
        slot.decoded_uploads.clear();
        for (const auto& [key, d] : stale) d->texture_generation = ~texture_generation;
        return;
    }
    if (first_texture > 0) {
        std::memset(out + slot.decoded_uploads[0].offset, 0, kDecodedTexelBytes);
        r.blank_uploaded = true;
    }
    for (size_t i = 0; i < stale.size(); ++i) {
        const uint64_t key = stale[i].first;
        const DecodedUpload& u = slot.decoded_uploads[first_texture + i];
        const int32_t texparam = int32_t(uint32_t(key));
        const int32_t paladdr = int32_t((key >> 32) & 0x1FFFu);
        const TexMemory memory{gpu, g3, uint32_t(key >> 48)};
        for (uint32_t y = 0; y < u.height; ++y) {
            auto* row = reinterpret_cast<Texel*>(
                out + u.offset + uint64_t(y) * u.row_width * kDecodedTexelBytes);
            for (uint32_t x = 0; x < u.width; ++x)
                row[x] = decode_texel(memory, texparam, paladdr, int32_t(x), int32_t(y));
        }
    }
    slot.decoded_staging->unmap();
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> data;
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return data;
    uint8_t buffer[65536];
    size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
        data.insert(data.end(), buffer, buffer + n);
    std::fclose(file);
    return data;
}

void save_pipeline_cache(Renderer& r) {
    if (r.cache_path.empty()) return;
    size_t count;
    {
        std::lock_guard<std::mutex> lock(r.pipelines_mutex);
        count = r.pipelines.size();
    }
    if (count == r.saved_pipelines) return;
    std::vector<uint8_t> data;
    if (!device().getPipelineCacheData(data) || data.empty()) return;
    const std::string temp = r.cache_path + ".tmp";
    FILE* file = std::fopen(temp.c_str(), "wb");
    if (!file) return;
    const bool ok = std::fwrite(data.data(), 1, data.size(), file) == data.size();
    if (std::fclose(file) != 0 || !ok || std::rename(temp.c_str(), r.cache_path.c_str()) != 0) {
        std::remove(temp.c_str());
        return;
    }
    r.saved_pipelines = count;
}

}  // namespace

bool nds_plume3d_start(const std::string& pipeline_cache_path) {
    if (g_renderer) return true;
    if (!nds_plume_context()) return false;
    auto* r = new Renderer();
    r->cache_path = pipeline_cache_path;
    if (!r->cache_path.empty()) {
        const std::vector<uint8_t> cache = read_file(r->cache_path);
        // Plume checks the driver and device; stale data is dropped.
        if (!cache.empty() && device().loadPipelineCache(cache.data(), cache.size()))
            std::fprintf(stderr, "[plume3d] pipeline cache: %zu bytes\n", cache.size());
    }
    auto fail = [&](const char* what) {
        std::fprintf(stderr, "[plume3d] %s failed\n", what);
        delete r;
        return false;
    };
    const char* debug_textures = std::getenv("NDS_PLUME_DEBUG_TEXTURES");
    r->debug_textures = debug_textures && *debug_textures && std::strcmp(debug_textures, "0") != 0;
    const char* hold = std::getenv("NDS_HOLD_REPEATS");
    if (hold && *hold) r->hold_repeats = std::strcmp(hold, "0") != 0;
    const char* read_depth = std::getenv("NDS_PLUME_READ_DEPTH");
    r->depth_copy = !(read_depth && *read_depth ? std::strcmp(read_depth, "0") != 0
                                                : kReadDepthTarget);
    if (!create_shaders(*r)) return fail("shader creation");
    if (!create_layouts(*r)) return fail("pipeline layout creation");
    r->tex_mem = device().createTexture(
        RenderTextureDesc::Texture2D(1024, 512 + melonDS::kTexPages * kPageTexRows, 1,
                                     RenderFormat::R8_UINT));
    r->tex_pal = device().createTexture(
        RenderTextureDesc::Texture2D(1024, 64 + melonDS::kTexPages * kPagePalRows, 1,
                                     RenderFormat::R16_UINT));
    if (!r->tex_mem || !r->tex_pal) return fail("texture memory creation");
    if (r->debug_textures) {
        r->blank = device().createTexture(RenderTextureDesc::Texture2D(1, 1, 1, kDecodedFormat));
        if (!r->blank) return fail("debug texture creation");
        std::fprintf(stderr, "[plume3d] debug textures: decoded on the CPU, one per draw\n");
    }
    if (!create_slots(*r, r->slots, false)) return fail("frame slot creation");
    r->ready = true;
    g_renderer = r;
    std::fprintf(stderr, "[plume3d] 3D renderer ready (any raster size)\n");

    // Driver compiles take tens of milliseconds each; done in the frame they
    // stall the game. Build them all now, off the emulation thread.
    std::vector<DrawState> states = warm_states(*r);
    r->warm = std::thread([r, states = std::move(states)] {
        const auto start = Clock::now();
        size_t built = 0;
        for (const DrawState& s : states) {
            if (r->stop_warm.load()) break;
            if (pipeline_for(*r, s, false)) ++built;
        }
        std::fprintf(stderr, "[plume3d] warm-up: %zu pipelines ready in %.0f ms\n", built,
                     ms_since(start));
        r->warm_done.store(true);
    });
    return true;
}

void nds_plume3d_stop() {
    if (!g_renderer) return;
    Renderer& r = *g_renderer;
    r.stop_warm.store(true);
    if (r.warm.joinable()) r.warm.join();
    wait_all(r);
    save_pipeline_cache(r);
    delete g_renderer;
    g_renderer = nullptr;
}

bool nds_plume3d_ready() {
    return g_renderer && g_renderer->ready;
}

void nds_plume3d_request_size(uint32_t width, uint32_t height, uint32_t edge_pixels,
                              bool at_once) {
    if (!g_renderer) return;
    g_renderer->want_width = std::clamp(width, 64u, kMaxRasterWidth);
    g_renderer->want_height = std::clamp(height, 48u, kMaxRasterHeight);
    g_renderer->want_edge_pixels = std::min(edge_pixels, 64u);
    g_renderer->resize_at_once |= at_once;
}

void nds_plume3d_request_ui(uint32_t width, uint32_t height) {
    if (!g_renderer) return;
    UiLayer& ui = g_renderer->ui;
    const bool wanted = width > 0 && height > 0 && !ui.failed;
    ui.want_width = wanted ? std::min(width, kMaxRasterWidth) : 0;
    ui.want_height = wanted ? std::min(height, kMaxRasterHeight) : 0;
    g_ui_wanted.store(wanted, std::memory_order_relaxed);
}

bool nds_plume3d_ui_wanted() {
    return g_ui_wanted.load(std::memory_order_relaxed);
}

bool nds_plume3d_ui(NdsPlume3dUi* out) {
    if (!g_renderer || !g_renderer->valid || !g_renderer->ui.split) return false;
    *out = g_renderer->ui.area;
    out->texture = g_renderer->ui.targets.output.get();
    return out->texture != nullptr;
}

void nds_plume3d_raster_size(uint32_t* width, uint32_t* height) {
    const uint64_t size = g_raster_size.load(std::memory_order_relaxed);
    *width = uint32_t(size >> 32);
    *height = uint32_t(size);
}

uint64_t nds_plume3d_frames_drawn() {
    return g_renderer ? g_renderer->frames : 0;
}

void nds_plume3d_invalidate() {
    if (g_renderer) g_renderer->valid = false;
}

bool nds_plume3d_drawn() {
    return g_renderer && g_renderer->valid && g_renderer->targets.output;
}

bool nds_plume3d_draw_expected(const melonDS::GPU3D& g3) {
    return g_renderer && g_renderer->valid && g_renderer->want_width != 0 &&
           g_renderer->want_height != 0 && !(g3.RenderDispCnt & (1u << 14));
}

void nds_plume3d_request_capture() {
    // A new request wants the next frame, whatever an older one left.
    g_capture_state.store(1);
}

void nds_plume3d_cancel_capture() {
    g_capture_state.store(0);
}

bool nds_plume3d_capture_outputs(RenderTexture** world, RenderTexture** screen) {
    if (g_capture_state.load() != 2 || !g_renderer || !g_renderer->valid) return false;
    *world = g_renderer->targets.capture[0].get();
    *screen = g_renderer->targets.capture[1].get();
    if (!*world || !*screen) {
        // The raster was resized since (its targets made anew): draw again.
        g_capture_state.store(1);
        return false;
    }
    g_capture_state.store(0);
    return true;
}

RenderTexture* nds_plume3d_output(uint32_t* width, uint32_t* height) {
    if (!g_renderer || !g_renderer->valid || !g_renderer->targets.output) return nullptr;
    if (width) *width = g_renderer->targets.width;
    if (height) *height = g_renderer->targets.height;
    return g_renderer->targets.output.get();
}

int32_t farthest_z(const melonDS::Polygon* poly) {
    int32_t z = INT32_MIN;
    for (uint32_t j = 0; j < poly->NumVertices; ++j)
        z = std::max<int32_t>(z, poly->HiresZ[j]);
    return z;
}

// Whether the polygon goes to the UI layer, in a frame that has one.
bool in_ui_layer(const UiLayer& ui, const melonDS::Polygon* poly) {
    return (poly->Attr & melonDS::kUiAttrBit) != 0 && farthest_z(poly) <= ui.cover_z;
}

// Whether this frame has marked polygons to draw apart, and where they are:
// fills ui.area and makes the targets.
bool prepare_ui(Renderer& r, const melonDS::GPU3D& g3, melonDS::Polygon* const* polygons, uint32_t count) {
    UiLayer& ui = r.ui;
    if (ui.want_width == 0 || ui.want_height == 0) return false;
    count = std::min<uint32_t>(count, melonDS::kMaxPolygons);
    // A fade or a flash over the whole view has to cover the marked polygons
    // behind it too: those stay in the raster under it.
    const int32_t width = int32_t(g3.GetShownWidth());
    ui.cover_z = INT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        const melonDS::Polygon* poly = polygons[i];
        if (poly->Degenerate || (poly->Attr & melonDS::kUiAttrBit) != 0 ||
            poly->PerspectiveProjection || poly->IsShadowMask || poly->NumVertices < 3 ||
            poly->HiresZ[0] >= ui.cover_z)
            continue;
        int32_t left = INT32_MAX, right = INT32_MIN, top = INT32_MAX, bottom = INT32_MIN;
        for (uint32_t j = 0; j < poly->NumVertices; ++j) {
            const melonDS::Vertex* v = poly->Vertices[j];
            left = std::min<int32_t>(left, v->FinalPosition[0]);
            right = std::max<int32_t>(right, v->FinalPosition[0]);
            top = std::min<int32_t>(top, v->FinalPosition[1]);
            bottom = std::max<int32_t>(bottom, v->FinalPosition[1]);
        }
        if (left <= 0 && right >= width - 1 && top <= 0 && bottom >= 191)
            ui.cover_z = poly->HiresZ[0];
    }
    int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
    uint32_t marked = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const melonDS::Polygon* poly = polygons[i];
        if (poly->Degenerate || !in_ui_layer(ui, poly)) continue;
        ++marked;
        for (uint32_t j = 0; j < poly->NumVertices; ++j) {
            const melonDS::Vertex* v = poly->Vertices[j];
            x0 = std::min<int32_t>(x0, v->HiresPosition[0]);
            x1 = std::max<int32_t>(x1, v->HiresPosition[0]);
            y0 = std::min<int32_t>(y0, v->HiresPosition[1]);
            y1 = std::max<int32_t>(y1, v->HiresPosition[1]);
        }
    }
    if (marked == 0 || marked > kMaxUiPolygons) return false;

    // In the picture's pixels, one more all around.
    const auto pixel = [](int32_t at, uint32_t size, int32_t lines, int32_t more) {
        const int64_t scaled = int64_t(at) * size / (int64_t(lines) * 16) + more;
        return uint32_t(std::clamp<int64_t>(scaled, 0, size));
    };
    NdsPlume3dUi& area = ui.area;
    area.x = pixel(x0, ui.want_width, width, -1);
    area.y = pixel(y0, ui.want_height, 192, -1);
    const uint32_t right = pixel(x1, ui.want_width, width, 2);
    const uint32_t bottom = pixel(y1, ui.want_height, 192, 2);
    if (right <= area.x || bottom <= area.y) return false;
    area.w = right - area.x;
    area.h = bottom - area.y;
    area.view_w = ui.want_width;
    area.view_h = ui.want_height;
    if (area.w <= ui.targets.width && area.h <= ui.targets.height) return true;

    // In steps of a quarter of the picture: a message grows by the letter.
    const auto step = [](uint32_t need, uint32_t size, uint32_t have) {
        const uint32_t quarter = std::max(size / 4u, 64u);
        return std::max((need + quarter - 1u) / quarter * quarter, have);
    };
    if (!ui.slots_made) ui.slots_made = create_slots(r, ui.slots, true);
    if (ui.slots_made &&
        resize_targets(r, ui.targets, ui.slots,
                       step(area.w, ui.want_width, ui.targets.width),
                       step(area.h, ui.want_height, ui.targets.height)))
        return true;
    std::fprintf(stderr, "[plume3d] UI layer allocation failed; the UI stays in the 3D raster\n");
    ui.failed = true;
    nds_plume3d_request_ui(0, 0);
    return false;
}

// One pass over the render list into `output` (through `final_fb`), in the
// next slot. True when a pipeline failed.
bool draw_pass(Renderer& r, const melonDS::GPU& gpu, melonDS::Polygon* const* polygons,
               uint32_t count, uint64_t texture_generation, PassFilter filter,
               RenderFramebuffer* final_fb, RenderTexture* output) {
    const melonDS::GPU3D& g3 = gpu.GPU3D;
    const bool marked = filter == kMarkedPolygons;
    Slot& slot = marked ? r.ui.slots[r.ui.slot] : r.slots[r.slot];
    wait_slot(slot);
    const Targets& t = marked ? r.ui.targets : r.targets;
    const bool depth_copy = r.depth_copy;
    const uint32_t render_width = g3.GetShownWidth();

    // Render list.
    // (The pass with the world as holes needs the general shaders.)
    const bool wbuffer = count > 0 && polygons[0]->WBuffer;
    const uint8_t variants =
        filter == kScreenPolygons || wbuffer ? 0 : variants_for(r, g3);
    r.num_polys = 0;
    r.num_opaque_polys = -1;
    for (uint32_t i = 0; i < count && i < melonDS::kMaxPolygons; ++i) {
        const melonDS::Polygon* poly = polygons[i];
        if (poly->Degenerate) continue;
        if (r.ui.split && in_ui_layer(r.ui, poly) != marked) continue;
        const bool ui = is_ui_polygon(poly);
        if (filter == kWorldPolygons && ui) continue;
        // The UI pass keeps the world's opaque polygons, as holes; its
        // translucent ones would only tint what is behind them.
        if (filter == kScreenPolygons && !ui && poly->Translucent) continue;
        setup_polygon(&r.polygons[r.num_polys], poly, variants);
        if (r.num_opaque_polys < 0 && poly->Translucent) r.num_opaque_polys = r.num_polys;
        ++r.num_polys;
    }
    Scale scale{float(t.width) / float(render_width) / 16.0f,
                float(t.height) / 192.0f / 16.0f};
    if (marked) {
        const NdsPlume3dUi& area = r.ui.area;
        scale = {float(area.view_w) / float(render_width) / 16.0f,
                 float(area.view_h) / 192.0f / 16.0f, float(area.x), float(area.y)};
    } else {
        g_raster_size.store(uint64_t(t.width) << 32 | t.height, std::memory_order_relaxed);
    }
    // Over nothing, as a layer.
    const bool over_nothing = marked || filter == kScreenPolygons;
    r.hole_world = filter == kScreenPolygons;
    build_polygons(r, scale);
    r.hole_world = false;
    if (r.debug_textures) prepare_decoded(r, slot, gpu, texture_generation);

    if (void* p = slot.vertices->map()) {
        std::memcpy(p, r.vertex_data, size_t(r.num_vertices) * sizeof(GxVertex));
        slot.vertices->unmap();
    }
    if (void* p = slot.indices->map()) {
        std::memcpy(p, r.index_data, size_t(r.num_indices) * sizeof(uint32_t));
        slot.indices->unmap();
    }
    GxConfig config;
    fill_config(config, g3, t, marked ? 1u : r.edge_pixels);
    if (void* p = slot.config->map()) {
        std::memcpy(p, &config, sizeof(config));
        slot.config->unmap();
    }
    const bool upload = texture_generation != r.uploaded_generation;
    if (upload) {
        if (auto* p = static_cast<uint8_t*>(slot.staging->map())) {
            std::memcpy(p, gpu.VRAMFlat_Texture, kTexMemBytes);
            std::memcpy(p + kTexMemBytes, gpu.VRAMFlat_TexPal, kTexPalBytes);
            slot.staging->unmap();
        }
        r.uploaded_generation = texture_generation;
    }
    const bool upload_pages = g3.TexPageData && g3.TexPageGeneration != r.uploaded_pages;
    if (upload_pages) {
        if (auto* p = static_cast<uint8_t*>(slot.staging->map())) {
            uint8_t* tex = p + kTexMemBytes + kTexPalBytes;
            uint8_t* pal = tex + kPageTexBytes;
            for (uint32_t i = 0; i < melonDS::kTexPages; ++i) {
                std::memcpy(tex + i * uint64_t(melonDS::kTexPageTexBytes),
                            g3.TexPageTexture(i), melonDS::kTexPageTexBytes);
                std::memcpy(pal + i * uint64_t(melonDS::kTexPagePalBytes),
                            g3.TexPagePalette(i), melonDS::kTexPagePalBytes);
            }
            slot.staging->unmap();
        }
        r.uploaded_pages = g3.TexPageGeneration;
    }

    RenderCommandList& commands = *slot.commands;
    commands.begin();
    if (!marked) slot.stamps.begin(device(), commands);
    if (upload || upload_pages) {
        const RenderTextureBarrier to_copy[] = {
            RenderTextureBarrier(r.tex_mem.get(), RenderTextureLayout::COPY_DEST),
            RenderTextureBarrier(r.tex_pal.get(), RenderTextureLayout::COPY_DEST),
        };
        commands.barriers(RenderBarrierStage::COPY, to_copy, 2);
    }
    // Only what this frame wrote to the slot's staging: the rest of it is from
    // an older frame, and copying it would bring that frame's textures back.
    if (upload) {
        commands.copyTextureRegion(
            RenderTextureCopyLocation::Subresource(r.tex_mem.get()),
            RenderTextureCopyLocation::PlacedFootprint(
                slot.staging.get(), RenderFormat::R8_UINT, 1024, 512, 1, 1024, 0));
        commands.copyTextureRegion(
            RenderTextureCopyLocation::Subresource(r.tex_pal.get()),
            RenderTextureCopyLocation::PlacedFootprint(
                slot.staging.get(), RenderFormat::R16_UINT, 1024, 64, 1, 1024, kTexMemBytes));
    }
    if (upload_pages) {
        commands.copyTextureRegion(
            RenderTextureCopyLocation::Subresource(r.tex_mem.get()),
            RenderTextureCopyLocation::PlacedFootprint(
                slot.staging.get(), RenderFormat::R8_UINT, 1024,
                melonDS::kTexPages * kPageTexRows, 1, 1024, kTexMemBytes + kTexPalBytes),
            0, 512);
        commands.copyTextureRegion(
            RenderTextureCopyLocation::Subresource(r.tex_pal.get()),
            RenderTextureCopyLocation::PlacedFootprint(
                slot.staging.get(), RenderFormat::R16_UINT, 1024,
                melonDS::kTexPages * kPagePalRows, 1, 1024,
                kTexMemBytes + kTexPalBytes + kPageTexBytes),
            0, 64);
    }
    if (!slot.decoded_uploads.empty()) {
        std::vector<RenderTextureBarrier> decoded;
        for (const DecodedUpload& u : slot.decoded_uploads)
            decoded.emplace_back(u.texture, RenderTextureLayout::COPY_DEST);
        commands.barriers(RenderBarrierStage::COPY, decoded.data(), uint32_t(decoded.size()));
        for (const DecodedUpload& u : slot.decoded_uploads)
            commands.copyTextureRegion(
                RenderTextureCopyLocation::Subresource(u.texture),
                RenderTextureCopyLocation::PlacedFootprint(slot.decoded_staging.get(),
                                                           kDecodedFormat, u.width, u.height, 1,
                                                           u.row_width, u.offset));
        for (RenderTextureBarrier& b : decoded) b.layout = RenderTextureLayout::SHADER_READ;
        commands.barriers(RenderBarrierStage::GRAPHICS, decoded.data(), uint32_t(decoded.size()));
    }
    const RenderTextureBarrier to_draw[] = {
        RenderTextureBarrier(r.tex_mem.get(), RenderTextureLayout::SHADER_READ),
        RenderTextureBarrier(r.tex_pal.get(), RenderTextureLayout::SHADER_READ),
        RenderTextureBarrier(t.color.get(), RenderTextureLayout::COLOR_WRITE),
        RenderTextureBarrier(t.attr.get(), RenderTextureLayout::COLOR_WRITE),
        RenderTextureBarrier(t.depth.get(), RenderTextureLayout::DEPTH_WRITE),
        RenderTextureBarrier(t.depth_copy.get(), RenderTextureLayout::COLOR_WRITE),
    };
    // The depth copy is last, for leaving it out.
    commands.barriers(RenderBarrierStage::GRAPHICS, to_draw,
                      uint32_t(std::size(to_draw)) - (depth_copy ? 0u : 1u));
    commands.setFramebuffer(t.main.get());
    commands.setViewports(RenderViewport(0.0f, 0.0f, float(t.width), float(t.height)));
    commands.setScissors(RenderRect(0, 0, int32_t(t.width), int32_t(t.height)));

    // Clear plane (GLRenderer's clear shader, as attachment clears).
    {
        const uint32_t a1 = g3.RenderClearAttr1;
        const float cr = float(a1 & 0x1F) / 31.0f;
        const float cg = float((a1 >> 5) & 0x1F) / 31.0f;
        const float cb = float((a1 >> 10) & 0x1F) / 31.0f;
        // The UI pass clears to nothing, so only its polygons show.
        const float ca = over_nothing ? 0.0f : float((a1 >> 16) & 0x1F) / 31.0f;
        const float fog = float((a1 >> 15) & 1);
        const float polyid = float((a1 >> 24) & 0x3F) / 63.0f;
        const float depth = float(config.clear_depth) / 16777216.0f;
        commands.clearColor(0, over_nothing ? RenderColor(0.0f, 0.0f, 0.0f, 0.0f)
                                            : RenderColor(cr, cg, cb, ca));
        // Nor any fog over that nothing.
        commands.clearColor(1, RenderColor(polyid, 0.0f, over_nothing ? 0.0f : fog, 1.0f));
        if (depth_copy) commands.clearColor(2, RenderColor(depth, 0.0f, 0.0f, 0.0f));
        commands.clearDepthStencil(true, true, depth, 0xFF);
    }

    bool failed = false;
    if (r.num_polys > 0) {
        commands.setGraphicsPipelineLayout(r.render_layout.get());
        commands.setGraphicsDescriptorSet(slot.render_set.get(), 0);
        static const RenderInputSlot input_slot(0, sizeof(GxVertex));
        const RenderVertexBufferView vertex_view(
            RenderBufferReference(slot.vertices.get()),
            uint32_t(r.num_vertices * sizeof(GxVertex)));
        commands.setVertexBuffers(0, &vertex_view, 1, &input_slot);
        const RenderIndexBufferView index_view(
            RenderBufferReference(slot.indices.get()),
            uint32_t(r.num_indices * sizeof(uint32_t)), RenderFormat::R32_UINT);
        commands.setIndexBuffer(&index_view);
        Scene scene(r, &commands, r.polygons[0].poly->WBuffer, nullptr, slot.render_set.get());
        // The layer's clear plane is transparent, whatever the game's.
        render_scene(r, scene, g3.RenderDispCnt,
                     marked ? g3.RenderClearAttr1 & ~0x001F0000u : g3.RenderClearAttr1);
        failed = scene.failed();
    }

    // Final pass into the output the presenter samples.
    const RenderTextureBarrier to_final[] = {
        RenderTextureBarrier(t.color.get(), RenderTextureLayout::SHADER_READ),
        RenderTextureBarrier(t.attr.get(), RenderTextureLayout::SHADER_READ),
        RenderTextureBarrier(depth_copy ? t.depth_copy.get() : t.depth.get(),
                             RenderTextureLayout::SHADER_READ),
        RenderTextureBarrier(output, RenderTextureLayout::COLOR_WRITE),
    };
    commands.barriers(RenderBarrierStage::GRAPHICS, to_final, uint32_t(std::size(to_final)));
    if (!marked) slot.stamps.mark(commands);
    commands.setFramebuffer(final_fb);
    commands.setViewports(RenderViewport(0.0f, 0.0f, float(t.width), float(t.height)));
    commands.setScissors(RenderRect(0, 0, int32_t(t.width), int32_t(t.height)));
    commands.setGraphicsPipelineLayout(r.final_layout.get());
    commands.setGraphicsDescriptorSet(slot.final_set.get(), 0);
    commands.setPipeline(r.final_pipeline.get());
    commands.drawInstanced(3, 1, 0, 0);
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(output, RenderTextureLayout::SHADER_READ));
    if (!marked) {
        slot.stamps.mark(commands);
        slot.stamps.end(commands);
    }
    commands.end();

    const RenderCommandList* submit = slot.commands.get();
    nds_plume_context()->queue->executeCommandLists(&submit, 1, nullptr, 0, nullptr, 0,
                                                    slot.fence.get());
    slot.submitted = true;
    uint32_t& next = marked ? r.ui.slot : r.slot;
    next = (next + 1u) % kSlots;
    return failed;
}

// The capture outputs at the raster's size.
bool ensure_capture_outputs(Renderer& r) {
    Targets& t = r.targets;
    for (int i = 0; i < 2; ++i) {
        if (t.capture[i]) continue;
        t.capture[i] = device().createTexture(
            RenderTextureDesc::ColorTarget(t.width, t.height, kOutputFormat));
        if (!t.capture[i]) return false;
        const RenderTexture* colors[] = {t.capture[i].get()};
        t.capture_final[i] = device().createFramebuffer(RenderFramebufferDesc(colors, 1));
        if (!t.capture_final[i]) {
            t.capture[i].reset();
            return false;
        }
    }
    return true;
}

// Whether the raster already shows this frame: a game that draws 3D at half
// the screen's rate presents every image twice.
bool same_frame(const Renderer& r, const Renderer::Drawn& now, const melonDS::GPU3D& g3) {
    const Renderer::Drawn& was = r.drawn;
    // Only the real list: smooth_3d puts its own images in between.
    return r.valid && r.targets.output && !r.held && g3.RenderFrameIdentical && !r.debug_textures &&
           g_capture_state.load() != 1 && now.list == g3.RenderPolygonRAM.data() &&
           was.list == now.list && was.count == now.count && was.textures == now.textures &&
           was.pages == now.pages && was.page_generation == now.page_generation &&
           was.render_width == now.render_width && was.ui_width == now.ui_width &&
           was.ui_height == now.ui_height &&
           std::memcmp(&was.config, &now.config, sizeof(now.config)) == 0;
}

// The polygons on the raster are this frame's, whatever else changed.
bool same_list(const Renderer& r, const Renderer::Drawn& now, const melonDS::GPU3D& g3) {
    const Renderer::Drawn& was = r.drawn;
    return r.valid && r.targets.output && !r.debug_textures && g_capture_state.load() != 1 &&
           now.list == g3.RenderPolygonRAM.data() && was.list == now.list &&
           was.serial == now.serial && was.count == now.count &&
           was.render_width == now.render_width;
}

void log_gpu_times(Renderer& r, const melonDS::GPU3D& g3) {
    if (!nds_gpu_times_on()) return;
    r.timed_polygons += uint64_t(r.num_polys);
    const double elapsed = ms_since(r.times_since);
    if (elapsed < (r.variants_in_turns ? 3000.0 : 10000.0)) return;
    const uint32_t frames = r.times.frames;
    std::fprintf(stderr, "[gpu] 3D %ux%u, %.1f/s, %.0f polygons, edges %s, fog %s, %s: "
                         "polygons %.2f ms, final %.2f ms, CPU %.2f ms, variants %s; repeats kept %u (%u with other "
                         "textures), drawn again %u\n",
                 r.targets.width, r.targets.height, frames * 1000.0 / elapsed,
                 frames ? double(r.timed_polygons) / frames : 0.0,
                 (g3.RenderDispCnt & (1u << 5)) ? "on" : "off",
                 (g3.RenderDispCnt & (1u << 7)) ? "on" : "off",
                 r.num_polys > 0 && r.polygons[0].poly->WBuffer ? "W" : "Z",
                 r.times.mean(0), r.times.mean(1),
                 frames ? r.timed_cpu_ms / frames : 0.0, r.variants ? "on" : "off", r.held_count, r.held_textures, r.redrawn);
    r.held_count = r.held_textures = r.redrawn = 0;
    r.times = {};
    r.timed_polygons = 0;
    r.timed_cpu_ms = 0;
    if (r.variants_in_turns) r.variants = !r.variants;
    r.times_since = Clock::now();
}

void nds_plume3d_render(const melonDS::GPU& gpu, melonDS::Polygon* const* polygons, uint32_t count,
                        uint64_t texture_generation) {
    if (!g_renderer) return;
    Renderer& r = *g_renderer;
    const melonDS::GPU3D& g3 = gpu.GPU3D;
    // Clear-bitmap mode is not implemented by the polygon passes (melonDS GL
    // falls back to software for it too); the CPU composite carries it.
    if (g3.RenderDispCnt & (1u << 14)) { r.valid = false; return; }
    if (r.want_width == 0 || r.want_height == 0) return;
    const auto frame_start = Clock::now();
    r.built_this_frame = 0;
    r.edge_pixels = r.want_edge_pixels;
    bool resized = false;
    if (r.targets.width != r.want_width || r.targets.height != r.want_height) {
        // The first raster is made at once; later sizes wait until the
        // request settles, the presenter resampling the old one meanwhile.
        if (r.pending_width != r.want_width || r.pending_height != r.want_height) {
            r.pending_width = r.want_width;
            r.pending_height = r.want_height;
            r.pending_frames = 0;
        }
        resized = r.targets.width == 0 || r.resize_at_once ||
                  ++r.pending_frames >= kResizeSettleFrames;
    }
    r.resize_at_once = false;
    if (resized) {
        r.valid = false;
        if (!resize_targets(r, r.targets, r.slots, r.want_width, r.want_height)) {
            std::fprintf(stderr, "[plume3d] %ux%u raster allocation failed\n",
                         r.want_width, r.want_height);
            r.want_width = r.want_height = 0;
            return;
        }
    }

    Renderer::Drawn now{polygons, count, texture_generation, g3.TexPageData.get(),
                        g3.TexPageGeneration, g3.GetShownWidth(), {},
                        g3.RenderListSerial, r.ui.want_width, r.ui.want_height};
    fill_config(now.config, g3, r.targets, r.edge_pixels);
    if (!resized && same_frame(r, now, g3)) {
        ++r.reused;
        return;
    }
    if (!resized && same_list(r, now, g3)) {
        if (r.hold_repeats && !r.held) {
            r.held = true;
            ++r.held_count;
            if (r.drawn.textures != now.textures) ++r.held_textures;
            return;
        }
        ++r.redrawn;
    }
    r.held = false;
    r.drawn = now;

    r.ui.split = prepare_ui(r, g3, polygons, count);
    bool failed = draw_pass(r, gpu, polygons, count, texture_generation, kAllPolygons,
                            r.targets.final.get(), r.targets.output.get());
    const int num_polys = r.num_polys;
    if (r.ui.split)
        failed |= draw_pass(r, gpu, polygons, count, texture_generation, kMarkedPolygons,
                            r.ui.targets.final.get(), r.ui.targets.output.get());
    r.num_polys = num_polys;
    // A screenshot: the same frame twice more, the world and the UI apart.
    if (g_capture_state.load() == 1 && ensure_capture_outputs(r)) {
        // What went where, for checking the split against the shot.
        int ui = 0, backdrops = 0;
        for (uint32_t i = 0; i < count && i < melonDS::kMaxPolygons; ++i) {
            const melonDS::Polygon* poly = polygons[i];
            if (poly->Degenerate || poly->PerspectiveProjection) continue;
            if (is_ui_polygon(poly)) { ++ui; continue; }
            ++backdrops;
            int32_t y0 = INT32_MAX, y1 = INT32_MIN;
            for (uint32_t j = 0; j < poly->NumVertices; ++j) {
                y0 = std::min(y0, poly->Vertices[j]->FinalPosition[1]);
                y1 = std::max(y1, poly->Vertices[j]->FinalPosition[1]);
            }
            std::fprintf(stderr, "[plume3d] capture: backdrop lines %d-%d, z %d\n", int(y0),
                         int(y1), int(poly->FinalZ[0]));
        }
        std::fprintf(stderr, "[plume3d] capture: %d pixel-space polygons as UI, %d as backdrop\n",
                     ui, backdrops);
        for (int i = 0; i < 2; ++i)
            failed |= draw_pass(r, gpu, polygons, count, texture_generation,
                                i == 0 ? kWorldPolygons : kScreenPolygons,
                                r.targets.capture_final[i].get(),
                                r.targets.capture[i].get());
        g_capture_state.store(2);
    }
    r.valid = !failed;
    size_t pipelines;
    {
        std::lock_guard<std::mutex> lock(r.pipelines_mutex);
        pipelines = r.pipelines.size();
    }
    ++r.frames;
    r.timed_cpu_ms += ms_since(frame_start);
    log_gpu_times(r, g3);
    const double frame_ms = ms_since(frame_start);
    // What a freeze looks like from here: the frame's own CPU time, and why.
    if (frame_ms >= 8.0)
        std::fprintf(stderr,
                     "[plume3d] slow frame %llu: %.1f ms (%u pipelines built%s, "
                     "%d polygons)\n",
                     static_cast<unsigned long long>(r.frames), frame_ms, r.built_this_frame,
                     resized ? ", raster resized" : "", r.num_polys);
    if (r.frames == 1 || r.frames % 3600 == 0)
        std::fprintf(stderr, "[plume3d] frame %llu: %d polygons, %u vertices, %zu pipelines, "
                             "%llu more shown again%s\n",
                     static_cast<unsigned long long>(r.frames), r.num_polys, r.num_vertices,
                     pipelines, static_cast<unsigned long long>(r.reused), failed ? ", a pipeline failed" : "");
    // New pipelines reach the disk cache once the warm-up is through, then
    // whenever more have been built (checked every ten seconds or so).
    if (r.warm_done.load() && r.frames % 600 == 0) save_pipeline_cache(r);
}
