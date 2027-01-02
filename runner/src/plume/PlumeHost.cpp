// GPL-3.0-or-later; see THIRD_PARTY_ATTRIBUTION.md.
//
// The Plume renderer host: the ComputeHost.h API over Plume, an RHI over
// Vulkan (Linux, Apple through MoltenVK, and Windows on request) and D3D12
// (Windows). It replaces the GL host (src/melonds_compute/ComputeHost.cpp) in
// NDS_ACCELERATED_RENDERER=PLUME builds, and owns the top window's
// presentation: the window carries a Vulkan surface (on Apple one made from
// the CAMetalLayer of an SDL Metal view) or a D3D12 swap chain, never a GL
// context.
//
// Shaders are HLSL in src/plume/shaders, compiled by DXC at build time
// (cmake/NdsPlume.cmake) and linked in as byte arrays; nothing is compiled at
// startup.
//
// Two ways a frame reaches the window. The CPU composite (native 3D from the
// integer soft renderer) is blitted with the GL presenter's filters: window
// mode and scaling (nds_single_layout, shared with the GL path and
// mouse-to-touch), the integer-mode box resolve, the single-screen inset and
// the frontend overlay. Above 1x the HD path composes instead: the 2D
// compositor's HD surfaces plus the Plume 3D raster (Plume3D.cpp), whose size
// this host picks from the rect it presents into, so 3D is drawn at the
// window's own resolution rather than at a whole multiple of 256x192. The
// OBJ-only direct path is never used here (nds_compute_host_presents_direct).
//
// Frames in flight: two slots, each with its own command list, fence, upload
// buffer and textures. A slot is reused only after its fence has signalled,
// so nothing the GPU may still read is ever overwritten.
#include "ComputeHost.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#define SDL_MAIN_HANDLED
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#if defined(__SWITCH__)
#include <SDL3/SDL_vulkan.h>
#endif
#if defined(__APPLE__)
#include <SDL3/SDL_metal.h>
#include <dlfcn.h>
#endif

#include "plume_render_interface.h"

#include "gpu2d.h"
#include "gpu3d.h"
#include "GpuTimes.h"
#include "Plume3D.h"
#include "PlumeContext.h"

#include "shaders/ndsFullscreenVert.hlsl.spirv.h"
#include "shaders/ndsBlitFrag.hlsl.spirv.h"
#include "shaders/ndsComposeFrag.hlsl.spirv.h"
#include "shaders/ndsComposeUi.hlsl.spirv.h"
#include "shaders/ndsComposeRaster.hlsl.spirv.h"
#if defined(_WIN32)
#include "shaders/ndsFullscreenVert.hlsl.dxil.h"
#include "shaders/ndsBlitFrag.hlsl.dxil.h"
#include "shaders/ndsComposeFrag.hlsl.dxil.h"
#include "shaders/ndsComposeUi.hlsl.dxil.h"
#include "shaders/ndsComposeRaster.hlsl.dxil.h"
#endif

namespace plume {
extern std::unique_ptr<RenderInterface> CreateVulkanInterface();
#if defined(__APPLE__) || defined(__SWITCH__)
void SetVulkanGetInstanceProcAddr(void* getInstanceProcAddr);
#endif
#if defined(_WIN32)
extern std::unique_ptr<RenderInterface> CreateD3D12Interface();
#endif
}  // namespace plume

namespace {
using namespace plume;

// Adreno surfaces list no B8G8R8A8_UNORM; Plume then makes the swap chain
// with VK_FORMAT_UNDEFINED, which the pipelines below cannot draw into.
#if defined(__ANDROID__)
constexpr RenderFormat kSwapChainFormat = RenderFormat::R8G8B8A8_UNORM;
#else
constexpr RenderFormat kSwapChainFormat = RenderFormat::B8G8R8A8_UNORM;
#endif
// The frontend's frames are 0xAARRGGBB words: little endian bytes B, G, R, A.
constexpr RenderFormat kImageFormat = RenderFormat::B8G8R8A8_UNORM;
constexpr uint32_t kSwapChainBuffers = 3;
constexpr uint32_t kFramesInFlight = 2;
// Where a present waits for the frame that last used its slot: at the end of
// the one before it, so that input is read late, or only when it needs the
// slot. The Switch's emulation thread stops for the 3D draw until this thread
// is free, and a slow GPU held it for a fifth of every frame.
#if defined(__SWITCH__)
constexpr bool kWaitBeforePresent = true;
#else
constexpr bool kWaitBeforePresent = false;
#endif
// A present that would show what the window already shows is left out: a game
// drawing at 30 gives every picture twice, and the second one costs a whole
// composite (NDS_SKIP_PRESENTS=0 draws them all). One is drawn anyway after
// this many. On a desktop that is every other one: overlays (Steam, Discord)
// and recorders draw and capture at the rate of the presents, and would crawl
// on a still picture.
#if defined(__SWITCH__) || defined(__ANDROID__)
constexpr uint32_t kMaxSkippedPresents = 30;
#else
constexpr uint32_t kMaxSkippedPresents = 1;
#endif
constexpr uint32_t kNativeWidth = 256;
constexpr uint32_t kMaxWidth = 448;
constexpr uint32_t kHeight = 192;
// D3D12 needs placed-footprint rows on 256 bytes; Vulkan accepts that too.
constexpr uint32_t kRowAlignment = 256;
constexpr uint32_t kRowPitch =
    (kMaxWidth * 4u + kRowAlignment - 1u) / kRowAlignment * kRowAlignment;
constexpr uint64_t kImageBytes = uint64_t(kRowPitch) * kHeight;

// Mirrors blit.frag.hlsl.
constexpr uint32_t kBlitBoxResolve = 1u;
constexpr uint32_t kBlitKeepAlpha = 2u;
// Host only (the shader ignores it): with kBlitKeepAlpha, the image's colour
// is premultiplied by its alpha, drawn with (ONE, INV_SRC_ALPHA).
constexpr uint32_t kBlitPremultiplied = 4u;
// With kBlitKeepAlpha: an opaque image drawn g_inset_3d.opacity solid.
constexpr uint32_t kBlitOpacity = 8u;
struct BlitConstants {
    uint32_t flags;
    uint32_t opacity;
    int32_t rect_size[2];
};

// Mirrors compose.hlsl.
struct ComposeConstants {
    uint32_t output_width;
    uint32_t render_xpos;
    uint32_t bldcnt;
    uint32_t master_bright;
    uint32_t eva;
    uint32_t evb;
    uint32_t evy;
    uint32_t priority_3d;
    uint32_t order_3d;
    uint32_t output_height;
    uint32_t backdrop;
    uint32_t backdrop_meta;
    uint32_t output_view_width;
    uint32_t capture;  // 0 the frame, 1 the game only, 2 the UI only
    uint32_t surface_width, surface_height, raster_width, raster_height;
    // The title's UI in the view, 0..1 (PSUi); the output's size in w, h
    // (PSRaster).
    float ui_x, ui_y, ui_w, ui_h;
    // PSMain (compose_frame_constants).
    float band_scale[2], band_offset[2], raster_size[2];
    int32_t shift_3d;
    uint32_t place_3d, quick, brightens;
};
static_assert(sizeof(ComposeConstants) <= 128);  // what every Vulkan device takes

// The HD surfaces (NdsGpu2dHdFrame), both in one RGBA32UI texture: top
// pair in xy, below pair in zw. Plume maps no RG32UI format on Vulkan.
constexpr RenderFormat kHdFormat = RenderFormat::R32G32B32A32_UINT;
constexpr uint32_t kHdRowPitch = kMaxWidth * 16u;   // 7168, a multiple of 256
constexpr uint64_t kHdImageBytes = uint64_t(kHdRowPitch) * kHeight;
// An overlay finer than the screen (text drawn at window density) has its
// own staging, made on first use.
constexpr uint32_t kOverlayMaxScale = 4;
constexpr uint32_t kOverlayRowPitch = kMaxWidth * kOverlayMaxScale * 4u;  // 7168
constexpr uint64_t kOverlayBytes =
    uint64_t(kOverlayRowPitch) * kHeight * kOverlayMaxScale;

// The images one present uploads: the shown LCD, the other one as the
// single-screen inset, the frontend overlay (stylus, notices, FPS), and an
// optional layer image drawn into a sub-rect of the main one.
enum Image : uint32_t { kMain, kInset, kOverlay, kLayer, kImageCount };

struct ImageSlot {
    std::unique_ptr<RenderTexture> texture;
    std::unique_ptr<RenderDescriptorSet> set;
    int width = 0;
    int height = 0;
};

// An offscreen image of the HD path: the 3D raster resampled to the rect's
// size, or the composite of the second screen's inset.
struct ComposeTarget {
    std::unique_ptr<RenderTexture> texture;
    std::unique_ptr<RenderFramebuffer> framebuffer;
    std::unique_ptr<RenderDescriptorSet> set;   // for the blit that reads it
    uint32_t width = 0, height = 0;
};

struct FrameSlot {
    std::unique_ptr<RenderCommandList> commands;
    std::unique_ptr<RenderCommandFence> fence;
    std::unique_ptr<RenderCommandSemaphore> acquire;
    // kImageCount images of kImageBytes each, at fixed offsets.
    std::unique_ptr<RenderBuffer> staging;
    ImageSlot images[kImageCount];
    // HD: the two layer surfaces, their staging, and the compose inputs.
    std::unique_ptr<RenderBuffer> hd_staging;
    std::unique_ptr<RenderTexture> hd_layers;
    int hd_width = 0;
    // What hd_layers holds, and what hd_staging has for it (NdsGpu2dHdFrame
    // serial); staged = the copy is still to be recorded.
    uint64_t hd_serial = 0, hd_staged_serial = 0;
    bool hd_staged = false;
    std::unique_ptr<RenderDescriptorSet> compose_set;
    std::unique_ptr<RenderDescriptorSet> ui_set;  // the title's 3D UI, same layout
    std::unique_ptr<RenderDescriptorSet> raster_set;  // for `raster`, same layout
    ComposeTarget raster;   // the 3D at the rect's size (resample_raster)
    ComposeTarget compose;  // the inset's composite
    // A fine overlay (g_overlay_height != kHeight): kOverlayBytes.
    std::unique_ptr<RenderBuffer> overlay_staging;
    NdsGpuStamps stamps;
    bool submitted = false;
};

struct Backend {
    std::unique_ptr<RenderInterface> render_interface;
    std::unique_ptr<RenderDevice> device;
    std::unique_ptr<RenderCommandQueue> queue;
    std::unique_ptr<RenderSwapChain> swap_chain;
    std::vector<std::unique_ptr<RenderFramebuffer>> framebuffers;
    std::vector<std::unique_ptr<RenderCommandSemaphore>> release_semaphores;
    std::unique_ptr<RenderPipelineLayout> layout;
    std::unique_ptr<RenderShader> vertex_shader;
    std::unique_ptr<RenderShader> blit_shader;
    std::unique_ptr<RenderPipeline> opaque_pipeline;
    std::unique_ptr<RenderPipeline> blended_pipeline;
    std::unique_ptr<RenderPipeline> premultiplied_pipeline;
    std::unique_ptr<RenderPipelineLayout> compose_layout;
    std::unique_ptr<RenderShader> compose_shader, ui_shader, raster_shader;
    std::unique_ptr<RenderPipeline> compose_pipeline, ui_pipeline, raster_pipeline;
    std::unique_ptr<RenderSampler> nearest;
    std::unique_ptr<RenderSampler> linear;
    FrameSlot slots[kFramesInFlight];
    uint32_t slot = 0;
    const char* api = "";
};

Backend g_backend;
SDL_Window* g_window = nullptr;
#if defined(__APPLE__)
// Owns the CAMetalLayer the MoltenVK surface draws into; outlives the swap
// chain and goes with release_backend.
SDL_MetalView g_metal_view = nullptr;
#endif
bool g_active = false;
bool g_visible = false;
bool g_resize_pending = false;
// A resize failed for a reason other than a zero-sized window; logged once
// per failure, and again when it recovers.
bool g_resize_failing = false;
#if defined(__ANDROID__)
// Android takes the window's surface away whenever the app leaves the
// foreground, and the window gets a new ANativeWindow when it comes back.
// Between the two the old one is released and SDL's window property still
// points at it, so no swap chain may be made until the foreground event
// says the new one is in place.
bool g_backgrounded = false;
bool g_lifecycle_watch = false;
#endif
NdsWindowMode g_window_mode = NdsWindowMode::Letterbox;
NdsScalingFilter g_scaling = NdsScalingFilter::Integer;
const uint32_t* g_overlay_pixels = nullptr;
unsigned g_overlay_width = 0;
unsigned g_overlay_height = 0;
unsigned g_overlay_margin_up = 0;
unsigned g_overlay_margin_down = 0;
unsigned g_overlay_margin_left = 0;
unsigned g_overlay_margin_right = 0;
// nds_compute_host_set_layer: the layer (native 256 wide), the image
// without it (g_layer_width wide), and where the layer goes, as fractions
// of the main rect's native middle.
const uint32_t* g_layer_pixels = nullptr;
const uint32_t* g_layer_base = nullptr;
unsigned g_layer_width = 0;
float g_layer_rect[4] = {};
const uint32_t* g_inset_pixels = nullptr;
unsigned g_inset_width = 0;
int g_inset_percent = 0;
NdsComputeInset3d g_inset_3d{};
uint64_t g_presented = 0;
uint64_t g_dropped = 0;
// [display] resolution_scale (percent of the presented rect, 0 = fixed) and
// internal_resolution (the fixed multiplier): what the 3D raster is sized by.
unsigned g_raster_percent = 100;
unsigned g_raster_fixed = 1;
std::string g_cache_directory;
NdsPlumeContext g_context;
bool g_logged_hd = false;
// The HD frame goes to the second display's window, not the top one
// (nds_compute_host_set_bottom_hd; Android only, else always false).
bool g_bottom_hd = false;

// Same role as the GL host's identity strings: read by host_info for the
// diagnostics bundle, so fixed buffers that outlive any reader.
char g_renderer_name[192] = {};
char g_vendor_name[64] = {};
char g_api_version[64] = {};

const char* vendor_name(RenderDeviceVendor vendor) {
    switch (vendor) {
        case RenderDeviceVendor::AMD: return "AMD";
        case RenderDeviceVendor::NVIDIA: return "NVIDIA";
        case RenderDeviceVendor::INTEL: return "Intel";
        case RenderDeviceVendor::APPLE: return "Apple";
        default: return "unknown vendor";
    }
}

NdsGpuSums g_gpu_times;
uint64_t g_gpu_times_since = 0;
uint64_t g_unchanged = 0;
// Swap chains made so far: a new one shows nothing yet.
int64_t g_chain_serial = 0;

void wait_slot(FrameSlot& slot) {
    if (!slot.submitted) return;
    g_backend.queue->waitForCommandFence(slot.fence.get());
    slot.submitted = false;
    double ms[NdsGpuStamps::kMax];
    if (const uint32_t passes = slot.stamps.read(ms))
        g_gpu_times.add(ms, passes);
}

void wait_all_slots() {
    for (FrameSlot& slot : g_backend.slots) wait_slot(slot);
}

void create_framebuffers_for(
    RenderSwapChain& chain,
    std::vector<std::unique_ptr<RenderFramebuffer>>& framebuffers,
    std::vector<std::unique_ptr<RenderCommandSemaphore>>& release_semaphores) {
    framebuffers.clear();
    for (uint32_t i = 0; i < chain.getTextureCount(); ++i) {
        const RenderTexture* color = chain.getTexture(i);
        RenderFramebufferDesc desc;
        desc.colorAttachments = &color;
        desc.colorAttachmentsCount = 1;
        framebuffers.push_back(g_backend.device->createFramebuffer(desc));
    }
    // One release semaphore per swap chain image: present waits on the one
    // its image's submission signalled.
    while (release_semaphores.size() < chain.getTextureCount())
        release_semaphores.push_back(g_backend.device->createCommandSemaphore());
}

void create_framebuffers() {
    ++g_chain_serial;
    create_framebuffers_for(*g_backend.swap_chain, g_backend.framebuffers,
                            g_backend.release_semaphores);
}

// A minimised window has a 0x0 client area: nothing to draw into, and a
// swap chain cannot take that size. Checked before the swap chain is
// touched, so it keeps its images and a restore at the same size needs no
// resize at all. Hidden windows (NDS_FRONTEND_HIDDEN checks) keep their size
// and still present.
bool window_presentable() {
    if (!g_window) return false;
    if (SDL_GetWindowFlags(g_window) & SDL_WINDOW_MINIMIZED) return false;
    int width = 0, height = 0;
    if (!SDL_GetWindowSizeInPixels(g_window, &width, &height)) return true;
    return width > 0 && height > 0;
}

// Every frame is drawn at the window's current size: apply a pending or
// required resize before acquiring. A resize replaces the swap chain images,
// which a frame still in flight may be drawing into, so it drains the queue.
// False when there is nothing to present into this frame.
bool resize_if_needed() {
    if (!window_presentable()) return false;
    RenderSwapChain& chain = *g_backend.swap_chain;
    if (!g_resize_pending && !chain.needsResize()) return true;
    g_resize_pending = false;
    wait_all_slots();
    g_backend.framebuffers.clear();
    if (!chain.resize()) {
        // Retried next frame. resize() reads the window size first, and a
        // zero one (minimised between SDL's state and the OS's) is no error.
        g_resize_pending = true;
        const bool zero_sized = chain.getWidth() == 0 || chain.getHeight() == 0;
        if (!zero_sized && !g_resize_failing) {
            g_resize_failing = true;
            std::fprintf(stderr, "[plume] swap chain resize to %ux%u failed "
                                 "(0x%llx); retrying every frame\n",
                         chain.getWidth(), chain.getHeight(),
                         static_cast<unsigned long long>(chain.getLastError()));
        }
        return false;
    }
    if (g_resize_failing) {
        g_resize_failing = false;
        std::fprintf(stderr, "[plume] swap chain resize recovered (%ux%u)\n",
                     chain.getWidth(), chain.getHeight());
    }
    if (chain.isEmpty()) return false;
    create_framebuffers();
    return !g_backend.framebuffers.empty();
}

std::unique_ptr<RenderShader> create_shader(const void* spirv, size_t spirv_size,
                                            const void* dxil, size_t dxil_size,
                                            const char* entry) {
    return nds_plume_create_shader(spirv, spirv_size, dxil, dxil_size, entry);
}

RenderDescriptorSetDesc compose_set_desc() {
    static const RenderDescriptorRange ranges[] = {
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 1, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 2, 1),
    };
    return RenderDescriptorSetDesc(ranges, 3);
}

RenderDescriptorSetDesc image_set_desc() {
    static const RenderDescriptorRange ranges[] = {
        RenderDescriptorRange(RenderDescriptorRangeType::TEXTURE, 0, 1),
        RenderDescriptorRange(RenderDescriptorRangeType::SAMPLER, 1, 1),
    };
    return RenderDescriptorSetDesc(ranges, 2);
}

bool create_pipelines() {
    const RenderDescriptorSetDesc set_desc = image_set_desc();
    const RenderPushConstantRange push_constants(
        0, 0, 0, sizeof(BlitConstants), RenderShaderStageFlag::PIXEL);
    RenderPipelineLayoutDesc layout_desc;
    layout_desc.pushConstantRanges = &push_constants;
    layout_desc.pushConstantRangesCount = 1;
    layout_desc.descriptorSetDescs = &set_desc;
    layout_desc.descriptorSetDescsCount = 1;
    g_backend.layout = g_backend.device->createPipelineLayout(layout_desc);
    if (!g_backend.layout) return false;

#if defined(_WIN32)
    const void* vert_dxil = ndsFullscreenVertBlobDXIL;
    const size_t vert_dxil_size = sizeof(ndsFullscreenVertBlobDXIL);
    const void* blit_dxil = ndsBlitFragBlobDXIL;
    const size_t blit_dxil_size = sizeof(ndsBlitFragBlobDXIL);
    const void* compose_dxil = ndsComposeFragBlobDXIL;
    const size_t compose_dxil_size = sizeof(ndsComposeFragBlobDXIL);
    const void* ui_dxil = ndsComposeUiBlobDXIL;
    const size_t ui_dxil_size = sizeof(ndsComposeUiBlobDXIL);
    const void* raster_dxil = ndsComposeRasterBlobDXIL;
    const size_t raster_dxil_size = sizeof(ndsComposeRasterBlobDXIL);
#else
    const void* vert_dxil = nullptr;
    const size_t vert_dxil_size = 0;
    const void* blit_dxil = nullptr;
    const size_t blit_dxil_size = 0;
    const void* compose_dxil = nullptr;
    const size_t compose_dxil_size = 0;
    const void* ui_dxil = nullptr;
    const size_t ui_dxil_size = 0;
    const void* raster_dxil = nullptr;
    const size_t raster_dxil_size = 0;
#endif
    g_backend.vertex_shader = create_shader(
        ndsFullscreenVertBlobSPIRV, sizeof(ndsFullscreenVertBlobSPIRV),
        vert_dxil, vert_dxil_size, "VSMain");
    g_backend.blit_shader = create_shader(
        ndsBlitFragBlobSPIRV, sizeof(ndsBlitFragBlobSPIRV),
        blit_dxil, blit_dxil_size, "PSMain");
    g_backend.compose_shader = create_shader(
        ndsComposeFragBlobSPIRV, sizeof(ndsComposeFragBlobSPIRV),
        compose_dxil, compose_dxil_size, "PSMain");
    g_backend.ui_shader = create_shader(
        ndsComposeUiBlobSPIRV, sizeof(ndsComposeUiBlobSPIRV),
        ui_dxil, ui_dxil_size, "PSUi");
    g_backend.raster_shader = create_shader(
        ndsComposeRasterBlobSPIRV, sizeof(ndsComposeRasterBlobSPIRV),
        raster_dxil, raster_dxil_size, "PSRaster");
    if (!g_backend.vertex_shader || !g_backend.blit_shader ||
        !g_backend.compose_shader || !g_backend.ui_shader ||
        !g_backend.raster_shader) {
        std::fprintf(stderr,
            "[plume] no embedded shader blob for this API's shader format\n");
        return false;
    }

    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_backend.layout.get();
    desc.vertexShader = g_backend.vertex_shader.get();
    desc.pixelShader = g_backend.blit_shader.get();
    desc.renderTargetFormat[0] = kSwapChainFormat;
    desc.renderTargetCount = 1;
    desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    desc.cullMode = RenderCullMode::NONE;
    desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    g_backend.opaque_pipeline = g_backend.device->createGraphicsPipeline(desc);
    // The overlay is straight alpha over the image, as glBlendFunc(SRC_ALPHA,
    // ONE_MINUS_SRC_ALPHA) in the GL presenter.
    desc.renderTargetBlend[0] = RenderBlendDesc::AlphaBlend();
    g_backend.blended_pipeline = g_backend.device->createGraphicsPipeline(desc);
    // The fixed-size layer is premultiplied (nds_compute_host_set_layer).
    desc.renderTargetBlend[0].srcBlend = RenderBlend::ONE;
    g_backend.premultiplied_pipeline =
        g_backend.device->createGraphicsPipeline(desc);
    if (!g_backend.opaque_pipeline || !g_backend.blended_pipeline ||
        !g_backend.premultiplied_pipeline)
        return false;

    // The HD composite writes opaque swap-chain-format pixels, into the rect
    // or into an offscreen target of the same format.
    const RenderDescriptorSetDesc compose_desc = compose_set_desc();
    const RenderPushConstantRange compose_constants(
        0, 0, 0, sizeof(ComposeConstants), RenderShaderStageFlag::PIXEL);
    RenderPipelineLayoutDesc compose_layout_desc;
    compose_layout_desc.pushConstantRanges = &compose_constants;
    compose_layout_desc.pushConstantRangesCount = 1;
    compose_layout_desc.descriptorSetDescs = &compose_desc;
    compose_layout_desc.descriptorSetDescsCount = 1;
    g_backend.compose_layout = g_backend.device->createPipelineLayout(compose_layout_desc);
    if (!g_backend.compose_layout) return false;
    desc.pipelineLayout = g_backend.compose_layout.get();
    desc.pixelShader = g_backend.compose_shader.get();
    desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    g_backend.compose_pipeline = g_backend.device->createGraphicsPipeline(desc);
    desc.pixelShader = g_backend.raster_shader.get();
    g_backend.raster_pipeline = g_backend.device->createGraphicsPipeline(desc);
    desc.pixelShader = g_backend.ui_shader.get();
    desc.renderTargetBlend[0] = RenderBlendDesc::AlphaBlend();
    desc.renderTargetBlend[0].srcBlend = RenderBlend::ONE;
    g_backend.ui_pipeline = g_backend.device->createGraphicsPipeline(desc);
    if (!g_backend.compose_pipeline || !g_backend.ui_pipeline ||
        !g_backend.raster_pipeline)
        return false;

    RenderSamplerDesc sampler;
    sampler.mipmapMode = RenderMipmapMode::NEAREST;
    sampler.addressU = RenderTextureAddressMode::CLAMP;
    sampler.addressV = RenderTextureAddressMode::CLAMP;
    sampler.addressW = RenderTextureAddressMode::CLAMP;
    sampler.minFilter = sampler.magFilter = RenderFilter::NEAREST;
    g_backend.nearest = g_backend.device->createSampler(sampler);
    sampler.minFilter = sampler.magFilter = RenderFilter::LINEAR;
    g_backend.linear = g_backend.device->createSampler(sampler);
    return g_backend.nearest && g_backend.linear;
}

bool create_slots() {
    for (FrameSlot& slot : g_backend.slots) {
        slot.commands = g_backend.queue->createCommandList();
        slot.fence = g_backend.device->createCommandFence();
        slot.acquire = g_backend.device->createCommandSemaphore();
        slot.staging = g_backend.device->createBuffer(
            RenderBufferDesc::UploadBuffer(kImageBytes * kImageCount));
        if (!slot.commands || !slot.fence || !slot.acquire || !slot.staging)
            return false;
        for (ImageSlot& image : slot.images) {
            image.set = g_backend.device->createDescriptorSet(image_set_desc());
            if (!image.set) return false;
        }
        slot.hd_staging = g_backend.device->createBuffer(
            RenderBufferDesc::UploadBuffer(kHdImageBytes));
        slot.compose_set = g_backend.device->createDescriptorSet(compose_set_desc());
        slot.compose.set = g_backend.device->createDescriptorSet(image_set_desc());
        if (!slot.hd_staging || !slot.compose_set || !slot.compose.set) return false;
    }
    return true;
}

RenderWindow render_window_for(SDL_Window* window) {
#if defined(_WIN32)
    return static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER,
        nullptr));
#elif defined(__ANDROID__)
    // Plume's Vulkan backend makes a VK_KHR_android_surface from it.
    return static_cast<ANativeWindow*>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER,
        nullptr));
#elif defined(PLUME_SDL3_VULKAN_ENABLED)
    return window;
#elif defined(__APPLE__)
    // Plume's Vulkan backend makes a VK_EXT_metal_surface from the layer and
    // reads the drawable size from the NSWindow.
    if (!g_metal_view) g_metal_view = SDL_Metal_CreateView(window);
    void* const ns_window = SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER,
        nullptr);
    void* const layer = g_metal_view ? SDL_Metal_GetLayer(g_metal_view) : nullptr;
    return RenderWindow{ns_window, layer};
#else
    (void)window;
    return RenderWindow{};
#endif
}

bool render_window_valid(const RenderWindow& window) {
#if defined(_WIN32) || defined(__ANDROID__) || defined(PLUME_SDL3_VULKAN_ENABLED)
    return window != nullptr;
#elif defined(__APPLE__)
    return window.window != nullptr && window.view != nullptr;
#else
    (void)window;
    return false;
#endif
}

#if defined(__APPLE__)
// volk looks for the Vulkan loader or MoltenVK under bare names (found
// through DYLD_* paths, /usr/local/lib and /usr/lib) and as frameworks. That
// misses a MoltenVK shipped beside the runner or in its app bundle, and
// Homebrew on Apple Silicon (/opt/homebrew/lib). Point Plume at the first of
// those that loads, for a retry after volk's own search came up empty.
bool use_fallback_vulkan_library() {
    std::vector<std::string> candidates;
    if (const char* base = SDL_GetBasePath()) {
        candidates.push_back(std::string(base) + "libMoltenVK.dylib");
        candidates.push_back(std::string(base) + "../Frameworks/libMoltenVK.dylib");
    }
    candidates.push_back("/opt/homebrew/lib/libvulkan.1.dylib");
    candidates.push_back("/opt/homebrew/lib/libMoltenVK.dylib");
    candidates.push_back("/usr/local/lib/libMoltenVK.dylib");
    for (const std::string& path : candidates) {
        void* const library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!library) continue;
        void* const get_instance_proc_addr = dlsym(library, "vkGetInstanceProcAddr");
        if (!get_instance_proc_addr) {
            dlclose(library);
            continue;
        }
        // Stays loaded for the life of the process, as volk's own would.
        std::fprintf(stderr, "[plume] Vulkan from %s\n", path.c_str());
        SetVulkanGetInstanceProcAddr(get_instance_proc_addr);
        return true;
    }
    return false;
}
#endif

bool create_interface() {
#if defined(_WIN32)
    // D3D12 unless NDS_PLUME_API=vulkan, each falling back to the other.
    const char* requested = std::getenv("NDS_PLUME_API");
    const bool vulkan_first = requested && (std::strcmp(requested, "vulkan") == 0 ||
                                            std::strcmp(requested, "vk") == 0);
    if (vulkan_first) {
        g_backend.render_interface = CreateVulkanInterface();
        g_backend.api = "Vulkan";
    }
    if (!g_backend.render_interface) {
        g_backend.render_interface = CreateD3D12Interface();
        g_backend.api = "D3D12";
    }
    if (!g_backend.render_interface && !vulkan_first) {
        g_backend.render_interface = CreateVulkanInterface();
        g_backend.api = "Vulkan";
    }
    return g_backend.render_interface != nullptr;
#elif defined(__ANDROID__) || defined(PLUME_SDL3_VULKAN_ENABLED)
#if defined(__SWITCH__)
    // The driver is linked in: there is no library for volk to open.
    SetVulkanGetInstanceProcAddr(
        reinterpret_cast<void*>(SDL_Vulkan_GetVkGetInstanceProcAddr()));
#endif
    g_backend.render_interface = CreateVulkanInterface();
    g_backend.api = "Vulkan";
    return g_backend.render_interface != nullptr;
#elif defined(__APPLE__)
    g_backend.render_interface = CreateVulkanInterface();
    if (!g_backend.render_interface && use_fallback_vulkan_library())
        g_backend.render_interface = CreateVulkanInterface();
    if (!g_backend.render_interface)
        std::fprintf(stderr, "[plume] no Vulkan driver: install MoltenVK "
                             "(Vulkan SDK or `brew install molten-vk`) or put "
                             "libMoltenVK.dylib beside the runner\n");
    g_backend.api = "Vulkan";
    return g_backend.render_interface != nullptr;
#else
    return false;
#endif
}

bool create_swap_chain(const RenderWindow& render_window) {
    g_backend.swap_chain = g_backend.queue->createSwapChain(RenderSwapChainDesc(
        render_window, kSwapChainFormat, kSwapChainBuffers));
    if (!g_backend.swap_chain) return false;
    // Vsync is always on, with no setting to turn it off. The frontend paces
    // itself from the audio queue, so Vulkan prefers MAILBOX: the flip lands
    // on a vblank (no tearing) but a present never blocks for a whole
    // refresh. Without MAILBOX it falls back to FIFO.
#if defined(__SWITCH__)
    // The driver has no MAILBOX, only FIFO and IMMEDIATE (swap interval 0).
    // 60 fps in Fast mode was reached with IMMEDIATE; FIFO was not compared
    // at the same load. NDS_SWITCH_VSYNC=1 goes back to FIFO.
    const char* const vsync = std::getenv("NDS_SWITCH_VSYNC");
    const bool fifo = vsync && vsync[0] == '1';
    std::fprintf(stderr, "[plume] presenting with swap interval %d\n", fifo);
    g_backend.swap_chain->setVsyncEnabled(fifo);
#else
    g_backend.swap_chain->setVsyncEnabled(true);
#endif
    return true;
}

#if defined(__ANDROID__)
// The swap chain owns the VkSurfaceKHR, so dropping it lets go of the old
// ANativeWindow. A frame in flight may still draw into its images.
void release_swap_chain() {
    if (!g_backend.swap_chain) return;
    wait_all_slots();
    g_backend.framebuffers.clear();
    g_backend.swap_chain.reset();
    g_resize_pending = false;
    g_resize_failing = false;
}

// After a return to the foreground: a new swap chain on the window's new
// surface, sized by the next resize_if_needed. False while there is still
// nothing to make one on; the frame is skipped and the next one retries.
bool rebuild_swap_chain() {
    if (g_backgrounded || !g_window) return false;
    const RenderWindow render_window = render_window_for(g_window);
    if (!render_window_valid(render_window)) return false;
    if (!create_swap_chain(render_window)) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[plume] no swap chain on the new surface; "
                                 "retrying every frame\n");
        }
        return false;
    }
    g_resize_pending = true;
    std::fprintf(stderr, "[plume] swap chain rebuilt on the new surface\n");
    return true;
}

// SDL runs the lifecycle on the thread that pumps events, which is the one
// that presents, so this never races a frame. The background events arrive
// just before the pump starts blocking until the app is resumed, and SDL
// resumes only once the new surface exists.
bool SDLCALL lifecycle_watch(void*, SDL_Event* event) {
    switch (event->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
            if (!g_backgrounded) {
                g_backgrounded = true;
                release_swap_chain();
                std::fprintf(stderr, "[plume] surface lost (background)\n");
            }
            break;
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            g_backgrounded = false;
            break;
        default:
            break;
    }
    return true;
}

// The bottom LCD on a second display (nds_compute_host_set_bottom_window):
// its own swap chain and frame slots on the same device and queue, recorded
// and submitted on the same thread as the top window's frames.
struct BottomTarget {
    ANativeWindow* window = nullptr;
    std::unique_ptr<RenderSwapChain> swap_chain;
    std::vector<std::unique_ptr<RenderFramebuffer>> framebuffers;
    std::vector<std::unique_ptr<RenderCommandSemaphore>> release_semaphores;
    FrameSlot slots[kFramesInFlight];
    bool slots_ready = false;
    uint32_t slot = 0;
    bool resize_pending = false;
    bool resize_failing = false;
    uint64_t presented = 0;
    uint64_t dropped = 0;
    // Present timing over the current log window: answers whether this
    // panel's present ever blocks the frame loop.
    uint64_t window_ticks = 0;
    uint64_t window_max_ticks = 0;
};
BottomTarget g_bottom;

void wait_bottom_slots() {
    for (FrameSlot& slot : g_bottom.slots) wait_slot(slot);
}

// Lets go of the bottom swap chain (and with it the VkSurfaceKHR on the
// surface) once nothing in flight draws into it.
void release_bottom_chain() {
    if (g_backend.queue) wait_bottom_slots();
    g_bottom.framebuffers.clear();
    if (g_bottom.swap_chain)
        std::fprintf(stderr, "[plume] bottom swap chain released (%llu frames, "
                             "%llu dropped)\n",
                     static_cast<unsigned long long>(g_bottom.presented),
                     static_cast<unsigned long long>(g_bottom.dropped));
    g_bottom.swap_chain.reset();
    g_bottom.window = nullptr;
    g_bottom.slot = 0;
    g_bottom.resize_pending = false;
    g_bottom.resize_failing = false;
    g_bottom.presented = g_bottom.dropped = 0;
    g_bottom.window_ticks = g_bottom.window_max_ticks = 0;
}

void release_bottom() {
    release_bottom_chain();
    for (FrameSlot& slot : g_bottom.slots) slot = FrameSlot{};
    g_bottom.release_semaphores.clear();
    g_bottom.slots_ready = false;
}
#endif

bool start_presenter(SDL_Window* window) {
    if (!create_interface()) {
        std::fprintf(stderr, "[plume] no render interface could be created\n");
        return false;
    }
    g_backend.device = g_backend.render_interface->createDevice();
    if (!g_backend.device) {
        std::fprintf(stderr, "[plume] the %s interface created no device\n",
                     g_backend.api);
        return false;
    }
    g_backend.queue =
        g_backend.device->createCommandQueue(RenderCommandListType::DIRECT);
    if (!g_backend.queue || !create_slots()) {
        std::fprintf(stderr, "[plume] queue or frame slot creation failed\n");
        return false;
    }
    const RenderWindow render_window = render_window_for(window);
    if (!render_window_valid(render_window)) {
        std::fprintf(stderr, "[plume] the presentation window has no native "
                             "handle: %s\n", SDL_GetError());
        return false;
    }
    if (!create_swap_chain(render_window)) {
        std::fprintf(stderr, "[plume] no swap chain on the presentation window\n");
        return false;
    }
    // A swap chain has no images until its first resize. A window that
    // starts minimised has no size to give it yet: the first frame presented
    // after the restore resizes it.
    if (!g_backend.swap_chain->resize()) {
        const bool zero_sized = g_backend.swap_chain->getWidth() == 0 ||
                                g_backend.swap_chain->getHeight() == 0;
        if (!zero_sized) {
            std::fprintf(stderr, "[plume] initial swap chain resize failed\n");
            return false;
        }
        g_resize_pending = true;
    }
    if (!g_backend.swap_chain->isEmpty()) create_framebuffers();
#if defined(__ANDROID__)
    if (!g_lifecycle_watch) g_lifecycle_watch = SDL_AddEventWatch(lifecycle_watch, nullptr);
    g_backgrounded = false;
#endif
    if (!create_pipelines()) {
        std::fprintf(stderr, "[plume] presenter pipeline creation failed\n");
        return false;
    }

    const RenderDeviceDescription& description = g_backend.device->getDescription();
    std::snprintf(g_renderer_name, sizeof(g_renderer_name), "%s",
                  description.name.c_str());
    std::snprintf(g_vendor_name, sizeof(g_vendor_name), "%s",
                  vendor_name(description.vendor));
    std::snprintf(g_api_version, sizeof(g_api_version), "Plume %s",
                  g_backend.api);
    std::fprintf(stderr, "[plume] %s on %s, swap chain %ux%u, %u images\n",
                 g_backend.api, g_renderer_name, g_backend.swap_chain->getWidth(),
                 g_backend.swap_chain->getHeight(),
                 g_backend.swap_chain->getTextureCount());
    return true;
}

void release_backend() {
#if defined(__ANDROID__)
    release_bottom();
    if (g_lifecycle_watch) SDL_RemoveEventWatch(lifecycle_watch, nullptr);
    g_lifecycle_watch = false;
    g_backgrounded = false;
#endif
    if (g_backend.queue) wait_all_slots();
    nds_plume3d_stop();
    g_context = NdsPlumeContext{};
    for (FrameSlot& slot : g_backend.slots) slot = FrameSlot{};
    g_backend.framebuffers.clear();
    g_backend.release_semaphores.clear();
    g_backend.swap_chain.reset();
    g_backend.blended_pipeline.reset();
    g_backend.premultiplied_pipeline.reset();
    g_backend.opaque_pipeline.reset();
    g_backend.compose_pipeline.reset();
    g_backend.ui_pipeline.reset();
    g_backend.raster_pipeline.reset();
    g_backend.compose_shader.reset();
    g_backend.ui_shader.reset();
    g_backend.raster_shader.reset();
    g_backend.compose_layout.reset();
    g_backend.blit_shader.reset();
    g_backend.vertex_shader.reset();
    g_backend.layout.reset();
    g_backend.nearest.reset();
    g_backend.linear.reset();
    g_backend.queue.reset();
    g_backend.device.reset();
    g_backend.render_interface.reset();
#if defined(__APPLE__)
    if (g_metal_view) SDL_Metal_DestroyView(g_metal_view);
    g_metal_view = nullptr;
#endif
    g_backend.slot = 0;
    g_backend.api = "";
    g_window = nullptr;
    g_active = false;
    g_visible = false;
    g_resize_pending = false;
    g_resize_failing = false;
}

// Copies `width` x 192 ARGB rows into the slot's staging area for `image`,
// and (re)creates the slot's texture if the width changed. Safe without a
// wait: this slot's previous frame has retired, and the other slot has
// textures of its own.
bool stage_image(FrameSlot& slot, uint8_t* staging, Image image,
                 const uint32_t* pixels, int width) {
    ImageSlot& target = slot.images[image];
    if (target.width != width || target.height != int(kHeight) ||
        !target.texture) {
        target.texture = g_backend.device->createTexture(
            RenderTextureDesc::Texture2D(uint32_t(width), kHeight, 1, kImageFormat));
        if (!target.texture) return false;
        target.width = width;
        target.height = int(kHeight);
        target.set->setTexture(0, target.texture.get(),
                               RenderTextureLayout::SHADER_READ);
    }
    uint8_t* dst = staging + kImageBytes * image;
    const size_t row_bytes = size_t(width) * 4u;
    for (uint32_t y = 0; y < kHeight; ++y)
        std::memcpy(dst + size_t(y) * kRowPitch, pixels + size_t(y) * width,
                    row_bytes);
    return true;
}

// A fine overlay (any size up to kOverlayMaxScale times the screen), into
// its own staging.
bool stage_fine_overlay(FrameSlot& slot, const uint32_t* pixels,
                        unsigned overlay_width, unsigned overlay_height) {
    ImageSlot& target = slot.images[kOverlay];
    const int width = int(overlay_width), height = int(overlay_height);
    if (!slot.overlay_staging) {
        slot.overlay_staging = g_backend.device->createBuffer(
            RenderBufferDesc::UploadBuffer(kOverlayBytes));
        if (!slot.overlay_staging) return false;
    }
    if (target.width != width || target.height != height || !target.texture) {
        target.texture = g_backend.device->createTexture(
            RenderTextureDesc::Texture2D(uint32_t(width), uint32_t(height), 1,
                                         kImageFormat));
        if (!target.texture) return false;
        target.width = width;
        target.height = height;
        target.set->setTexture(0, target.texture.get(),
                               RenderTextureLayout::SHADER_READ);
    }
    auto* dst = static_cast<uint8_t*>(slot.overlay_staging->map());
    if (!dst) return false;
    for (int y = 0; y < height; ++y)
        std::memcpy(dst + size_t(y) * kOverlayRowPitch,
                    pixels + size_t(y) * width, size_t(width) * 4u);
    slot.overlay_staging->unmap();
    return true;
}

void record_fine_overlay_upload(FrameSlot& slot) {
    RenderCommandList& commands = *slot.commands;
    const ImageSlot& image = slot.images[kOverlay];
    RenderTexture* texture = image.texture.get();
    commands.barriers(RenderBarrierStage::COPY,
                      RenderTextureBarrier(texture, RenderTextureLayout::COPY_DEST));
    commands.copyTextureRegion(
        RenderTextureCopyLocation::Subresource(texture),
        RenderTextureCopyLocation::PlacedFootprint(
            slot.overlay_staging.get(), kImageFormat, uint32_t(image.width),
            uint32_t(image.height), 1, kOverlayRowPitch / 4u, 0));
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(texture, RenderTextureLayout::SHADER_READ));
}

void record_upload(FrameSlot& slot, Image image) {
    RenderCommandList& commands = *slot.commands;
    RenderTexture* texture = slot.images[image].texture.get();
    commands.barriers(RenderBarrierStage::COPY,
                      RenderTextureBarrier(texture, RenderTextureLayout::COPY_DEST));
    commands.copyTextureRegion(
        RenderTextureCopyLocation::Subresource(texture),
        RenderTextureCopyLocation::PlacedFootprint(
            slot.staging.get(), kImageFormat, uint32_t(slot.images[image].width),
            kHeight, 1, kRowPitch / 4u, kImageBytes * image));
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(texture, RenderTextureLayout::SHADER_READ));
}

// Draws `image` into `rect` (drawable pixels, top-left origin; may extend
// past the window in Original mode, which the scissor clips).
// The part of `rect` inside the framebuffer, as a scissor; false if none.
bool clip_rect(const NdsPresentRect& rect, uint32_t fb_width, uint32_t fb_height,
               RenderRect* out) {
    if (rect.w <= 0 || rect.h <= 0) return false;
    const int32_t left = std::max(rect.x, 0);
    const int32_t top = std::max(rect.y, 0);
    const int32_t right = std::min<int32_t>(rect.x + rect.w, int32_t(fb_width));
    const int32_t bottom = std::min<int32_t>(rect.y + rect.h, int32_t(fb_height));
    if (right <= left || bottom <= top) return false;
    *out = RenderRect(left, top, right, bottom);
    return true;
}

// `clip`, when given, cuts the image drawn into `rect` to that rect.
void record_blit(FrameSlot& slot, RenderDescriptorSet* set, const NdsPresentRect& rect,
                 bool linear, uint32_t flags, uint32_t fb_width,
                 uint32_t fb_height, const NdsPresentRect* clip = nullptr) {
    RenderRect scissor;
    if (!clip_rect(rect, fb_width, fb_height, &scissor)) return;
    if (clip) {
        RenderRect cut;
        if (!clip_rect(*clip, fb_width, fb_height, &cut)) return;
        scissor.left = std::max(scissor.left, cut.left);
        scissor.top = std::max(scissor.top, cut.top);
        scissor.right = std::min(scissor.right, cut.right);
        scissor.bottom = std::min(scissor.bottom, cut.bottom);
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top)
            return;
    }
    RenderCommandList& commands = *slot.commands;
    commands.setGraphicsPipelineLayout(g_backend.layout.get());
    set->setSampler(1, linear ? g_backend.linear.get()
                              : g_backend.nearest.get());
    commands.setPipeline(
        (flags & kBlitKeepAlpha) == 0u    ? g_backend.opaque_pipeline.get()
        : (flags & kBlitPremultiplied) != 0u
            ? g_backend.premultiplied_pipeline.get()
            : g_backend.blended_pipeline.get());
    commands.setGraphicsDescriptorSet(set, 0);
    const BlitConstants constants{flags, g_inset_3d.opacity, {rect.w, rect.h}};
    commands.setGraphicsPushConstants(0, &constants, 0, sizeof(constants));
    commands.setViewports(RenderViewport(float(rect.x), float(rect.y),
                                         float(rect.w), float(rect.h)));
    commands.setScissors(scissor);
    commands.drawInstanced(3, 1, 0, 0);
}

void record_blit(FrameSlot& slot, Image image, const NdsPresentRect& rect,
                 bool linear, uint32_t flags, uint32_t fb_width,
                 uint32_t fb_height, const NdsPresentRect* clip = nullptr) {
    record_blit(slot, slot.images[image].set.get(), rect, linear, flags,
                fb_width, fb_height, clip);
}

// Interleaves the two HD layer surfaces into this slot's staging texture,
// unless its texture has them already: the 2D changes far less often than the
// 3D, and the copy is 1 MB for the CPU and again for the GPU.
bool stage_hd(FrameSlot& slot, const NdsGpu2dHdFrame& hd) {
    const int width = hd.width;
    slot.hd_staged = false;
    if (slot.hd_layers && slot.hd_width == width && hd.serial != 0 &&
        slot.hd_serial == hd.serial)
        return true;
    if (slot.hd_width != width || !slot.hd_layers) {
        slot.hd_serial = 0;
        slot.hd_layers = g_backend.device->createTexture(
            RenderTextureDesc::Texture2D(uint32_t(width), kHeight, 1, kHdFormat));
        if (!slot.hd_layers) {
            std::fprintf(stderr, "[plume] HD surface creation failed (%dx%u)\n",
                         width, kHeight);
            slot.hd_width = 0;
            return false;
        }
        slot.hd_width = width;
    }
    auto* staging = static_cast<uint8_t*>(slot.hd_staging->map());
    if (!staging) return false;
    for (uint32_t y = 0; y < kHeight; ++y) {
        auto* dst = reinterpret_cast<uint32_t*>(staging + size_t(y) * kHdRowPitch);
        const uint32_t* top = hd.top_pixels + size_t(y) * width * 2u;
        const uint32_t* below = hd.below_pixels + size_t(y) * width * 2u;
        for (int x = 0; x < width; ++x) {
            dst[4 * x + 0] = top[2 * x];
            dst[4 * x + 1] = top[2 * x + 1];
            dst[4 * x + 2] = below[2 * x];
            dst[4 * x + 3] = below[2 * x + 1];
        }
    }
    slot.hd_staging->unmap();
    slot.hd_staged = true;
    slot.hd_staged_serial = hd.serial;
    return true;
}

void record_hd_upload(FrameSlot& slot) {
    if (!slot.hd_staged) return;
    slot.hd_staged = false;
    slot.hd_serial = slot.hd_staged_serial;
    RenderCommandList& commands = *slot.commands;
    RenderTexture* texture = slot.hd_layers.get();
    commands.barriers(RenderBarrierStage::COPY,
                      RenderTextureBarrier(texture, RenderTextureLayout::COPY_DEST));
    commands.copyTextureRegion(
        RenderTextureCopyLocation::Subresource(texture),
        RenderTextureCopyLocation::PlacedFootprint(
            slot.hd_staging.get(), kHdFormat, uint32_t(slot.hd_width), kHeight, 1,
            kHdRowPitch / 16u, 0));
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(texture, RenderTextureLayout::SHADER_READ));
}

bool ensure_compose_target(ComposeTarget& target, uint32_t width, uint32_t height) {
    if (target.texture && target.width == width && target.height == height) return true;
    target.framebuffer.reset();
    target.texture = g_backend.device->createTexture(
        RenderTextureDesc::ColorTarget(width, height, kSwapChainFormat));
    if (!target.texture) {
        std::fprintf(stderr, "[plume] compose target creation failed (%ux%u)\n",
                     width, height);
        target.width = target.height = 0;
        return false;
    }
    const RenderTexture* color = target.texture.get();
    RenderFramebufferDesc desc;
    desc.colorAttachments = &color;
    desc.colorAttachmentsCount = 1;
    target.framebuffer = g_backend.device->createFramebuffer(desc);
    if (!target.framebuffer) {
        target.texture.reset();
        target.width = target.height = 0;
        return false;
    }
    target.width = width;
    target.height = height;
    return true;
}

ComposeConstants compose_constants(const NdsGpu2dHdFrame& hd, int width) {
    ComposeConstants constants{};
    constants.output_width = uint32_t(width);
    constants.render_xpos = hd.render_xpos;
    constants.bldcnt = hd.bldcnt;
    constants.master_bright = hd.master_bright;
    constants.eva = hd.eva;
    constants.evb = hd.evb;
    constants.evy = hd.evy;
    constants.priority_3d = hd.priority_3d;
    constants.order_3d = hd.order_3d;
    constants.output_height = hd.height;
    constants.output_view_width = hd.view_width;
    constants.backdrop = hd.backdrop;
    constants.backdrop_meta = hd.backdrop_meta;
    return constants;
}

// What PSMain would otherwise work out for every pixel. The sizes are set.
void compose_frame_constants(ComposeConstants& c) {
    const float surface[2] = {float(c.surface_width), float(c.surface_height)};
    const float view[2] = {float(std::max(c.output_view_width, c.surface_width)),
                           float(std::max(c.output_height, c.surface_height))};
    for (int i = 0; i < 2; ++i) {
        c.band_scale[i] = view[i];
        c.band_offset[i] = (view[i] - surface[i]) * 0.5f;
    }
    c.raster_size[0] = float(c.raster_width);
    c.raster_size[1] = float(c.raster_height);
    // The 3D layer's scroll: 9 bits, signed.
    const float ratio = c.raster_size[0] / float(std::max(c.output_width, 1u));
    const int xpos = int(c.render_xpos);
    const int shift = (xpos & 0x100) ? std::min(int(c.output_width), 512 - xpos) : -xpos;
    c.shift_3d = int32_t(std::nearbyint(float(shift) * ratio));
    c.place_3d = (c.priority_3d << 8) | c.order_3d;
    const uint32_t bright = c.master_bright >> 14;
    c.quick = c.capture == 0u && bright != 1u && bright != 2u;
    c.brightens = (c.bldcnt & 0x81u) == 0x81u ? 128u : 0u;
}

// The 3D an HD composite takes: the raster, or its resampled copy.
struct Raster3d {
    RenderTexture* texture;
    uint32_t w, h;
};

// The HD compose draw under whatever framebuffer, viewport and scissor are
// set: the output pixel grid is the viewport, whatever its size.
void record_compose(FrameSlot& slot, const Raster3d& raster, const NdsGpu2dHdFrame& hd,
                    int width, uint32_t capture = 0,
                    RenderDescriptorSet* own_set = nullptr,
                    RenderTexture* world = nullptr) {
    RenderCommandList& commands = *slot.commands;
    // A draw with another raster in the same command list needs its own set.
    RenderDescriptorSet* set = own_set ? own_set : slot.compose_set.get();
    set->setTexture(0, raster.texture, RenderTextureLayout::SHADER_READ);
    set->setTexture(1, slot.hd_layers.get(), RenderTextureLayout::SHADER_READ);
    set->setTexture(2, world ? world : raster.texture, RenderTextureLayout::SHADER_READ);
    commands.setGraphicsPipelineLayout(g_backend.compose_layout.get());
    commands.setPipeline(g_backend.compose_pipeline.get());
    commands.setGraphicsDescriptorSet(set, 0);
    ComposeConstants constants = compose_constants(hd, width);
    constants.capture = capture;
    constants.surface_width = uint32_t(slot.hd_width);
    constants.surface_height = kHeight;
    constants.raster_width = raster.w;
    constants.raster_height = raster.h;
    compose_frame_constants(constants);
    commands.setGraphicsPushConstants(0, &constants, 0, sizeof(constants));
    commands.drawInstanced(3, 1, 0, 0);
}

// The polygons the title marked as its UI (nds_plume3d_ui) over the picture in
// `rect`, at its own resolution.
void record_title_ui(FrameSlot& slot, const NdsGpu2dHdFrame& hd, const NdsPresentRect& rect,
                     uint32_t fb_width, uint32_t fb_height) {
    NdsPlume3dUi ui;
    RenderRect scissor;
    if (!nds_plume3d_ui(&ui) || !clip_rect(rect, fb_width, fb_height, &scissor)) return;
    if (!slot.ui_set &&
        !(slot.ui_set = g_backend.device->createDescriptorSet(compose_set_desc())))
        return;
    // Drawn for this rect, or for the last one while a resize is under way.
    const float scale_x = float(rect.w) / float(ui.view_w);
    const float scale_y = float(rect.h) / float(ui.view_h);
    // The 3D layer's scroll moves it, as it does the raster.
    const int xpos = int(hd.render_xpos);
    const int shift = (xpos & 0x100) ? 512 - xpos : -xpos;
    const float shift_px = std::round(float(shift) * float(rect.w) / float(std::max<int>(hd.width, 1)));
    const float x = float(ui.x) * scale_x + shift_px, y = float(ui.y) * scale_y;
    const float w = float(ui.w) * scale_x, h = float(ui.h) * scale_y;
    RenderCommandList& commands = *slot.commands;
    slot.ui_set->setTexture(0, ui.texture, RenderTextureLayout::SHADER_READ);
    slot.ui_set->setTexture(1, slot.hd_layers.get(), RenderTextureLayout::SHADER_READ);
    slot.ui_set->setTexture(2, ui.texture, RenderTextureLayout::SHADER_READ);
    commands.setGraphicsPipelineLayout(g_backend.compose_layout.get());
    commands.setPipeline(g_backend.ui_pipeline.get());
    commands.setGraphicsDescriptorSet(slot.ui_set.get(), 0);
    ComposeConstants constants = compose_constants(hd, hd.width);
    constants.surface_width = uint32_t(slot.hd_width);
    constants.surface_height = kHeight;
    constants.raster_width = ui.w;
    constants.raster_height = ui.h;
    constants.ui_x = x / float(rect.w);
    constants.ui_y = y / float(rect.h);
    constants.ui_w = w / float(rect.w);
    constants.ui_h = h / float(rect.h);
    commands.setGraphicsPushConstants(0, &constants, 0, sizeof(constants));
    commands.setViewports(RenderViewport(float(rect.x) + x, float(rect.y) + y, w, h));
    commands.setScissors(scissor);
    commands.drawInstanced(3, 1, 0, 0);
}

// The composite is drawn at the presented rect's own resolution whatever the
// 3D raster's, so the 2D layers never get the 3D's. A raster of another size
// is resampled to the rect's first, alone: a denser one box resolved, a
// sparser one filtered, or left for the composite to point sample without
// `bilinear`. Recorded before the window's framebuffer is set; returns what to
// compose with.
Raster3d resample_raster(FrameSlot& slot, const Raster3d& raster, const NdsGpu2dHdFrame& hd,
                         const NdsPresentRect& rect, bool bilinear) {
    if (rect.w <= 0 || rect.h <= 0) return raster;
    const uint32_t w = uint32_t(rect.w), h = uint32_t(rect.h);
    const bool denser = raster.w > w || raster.h > h;
    if ((raster.w == w && raster.h == h) || (!denser && !bilinear)) return raster;
    if (!slot.raster_set)
        slot.raster_set = g_backend.device->createDescriptorSet(compose_set_desc());
    if (!slot.raster_set || !ensure_compose_target(slot.raster, w, h)) return raster;
    RenderCommandList& commands = *slot.commands;
    RenderTexture* target = slot.raster.texture.get();
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(target, RenderTextureLayout::COLOR_WRITE));
    commands.setFramebuffer(slot.raster.framebuffer.get());
    commands.setViewports(RenderViewport(0.0f, 0.0f, float(w), float(h)));
    commands.setScissors(RenderRect(0, 0, int32_t(w), int32_t(h)));
    slot.raster_set->setTexture(0, raster.texture, RenderTextureLayout::SHADER_READ);
    slot.raster_set->setTexture(1, slot.hd_layers.get(), RenderTextureLayout::SHADER_READ);
    slot.raster_set->setTexture(2, raster.texture, RenderTextureLayout::SHADER_READ);
    commands.setGraphicsPipelineLayout(g_backend.compose_layout.get());
    commands.setPipeline(g_backend.raster_pipeline.get());
    commands.setGraphicsDescriptorSet(slot.raster_set.get(), 0);
    ComposeConstants constants = compose_constants(hd, hd.width);
    constants.raster_width = raster.w;
    constants.raster_height = raster.h;
    constants.ui_w = float(w);
    constants.ui_h = float(h);
    commands.setGraphicsPushConstants(0, &constants, 0, sizeof(constants));
    commands.drawInstanced(3, 1, 0, 0);
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(target, RenderTextureLayout::SHADER_READ));
    return {target, w, h};
}

// The HD composite into slot.compose, the size of the inset that shows it.
// Recorded before the window's framebuffer is set.
void record_compose_offscreen(FrameSlot& slot, const Raster3d& raster,
                              const NdsGpu2dHdFrame& hd, int width) {
    RenderCommandList& commands = *slot.commands;
    RenderTexture* target = slot.compose.texture.get();
    const uint32_t w = slot.compose.width, h = slot.compose.height;
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(target, RenderTextureLayout::COLOR_WRITE));
    commands.setFramebuffer(slot.compose.framebuffer.get());
    commands.setViewports(RenderViewport(0.0f, 0.0f, float(w), float(h)));
    commands.setScissors(RenderRect(0, 0, int32_t(w), int32_t(h)));
    record_compose(slot, raster, hd, width);
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(target, RenderTextureLayout::SHADER_READ));
    slot.compose.set->setTexture(0, target, RenderTextureLayout::SHADER_READ);
}

// What the game draws over its main screen besides the screen itself: the
// second screen as an inset over it, a title's fixed-size UI layer and the
// host's overlay. Drawn
// into the window, and into a screenshot's UI (dx, dy: where the target's
// origin is in the window).
struct UiImages {
    NdsSingleLayout layout;
    NdsPresentRect rect, band;
    int view_w, view_h, width;
    bool inset, layer, overlay, bilinear;
    // The second screen apart from the main one (beside, below): a screenshot
    // keeps it in its game image, not its UI.
    bool inset_apart;
    bool overlay_extent;  // g_shown knows which part of the overlay is used
    bool inset_hd;  // the inset is the HD composite (slot.compose)
    // The main screen's HD frame, null without one: the title's 3D UI goes
    // with it.
    const NdsGpu2dHdFrame* hd;
};

// The second screen into `rect`: its image, or the HD composite and then
// what goes over it. `over`: see-through, over the main screen.
void record_inset(FrameSlot& slot, const UiImages& u, const NdsPresentRect& rect,
                  bool over, uint32_t fb_width, uint32_t fb_height,
                  const NdsPresentRect* clip = nullptr) {
    // Point sampling a shrunk inset drops whole rows of text.
    const bool linear = u.bilinear || rect.w < int(g_inset_width);
    if (!u.inset_hd) {
        record_blit(slot, kInset, rect, linear, over ? kBlitKeepAlpha : 0u,
                    fb_width, fb_height, clip);
        return;
    }
    record_blit(slot, slot.compose.set.get(), rect, false,
                over ? kBlitKeepAlpha | kBlitOpacity : 0u,
                fb_width, fb_height, clip);
    if (g_inset_pixels)
        record_blit(slot, kInset, rect, linear, kBlitKeepAlpha, fb_width,
                    fb_height, clip);
}

bool rects_meet(const NdsPresentRect& a, const NdsPresentRect& b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

// What the window shows: everything a present is made of, to tell one that
// would change nothing.
struct Shown {
    bool valid = false;
    uint32_t skipped = 0;
    uint64_t raster = 0;   // nds_plume3d_frames_drawn
    ComposeConstants constants{};
    // Sizes, rects and modes.
    std::vector<int64_t> numbers;
    std::vector<uint32_t> main, top, below, inset, layer, overlay;
    // The part of the overlay that is not transparent, in its pixels: empty
    // for none.
    int overlay_x0 = 0, overlay_y0 = 0, overlay_x1 = 0, overlay_y1 = 0;
};
Shown g_shown;

bool skip_unchanged_presents() {
    static const bool on = [] {
        const char* v = std::getenv("NDS_SKIP_PRESENTS");
        return !v || !*v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

// Keeps a copy of `now`; true when it is what was there.
bool same_pixels(std::vector<uint32_t>& was, const uint32_t* now, size_t count) {
    if (!now) count = 0;
    if (was.size() == count &&
        (count == 0 || std::memcmp(was.data(), now, count * 4u) == 0))
        return true;
    was.assign(now, now + count);
    return false;
}

void find_overlay_extent(Shown& s) {
    const int width = int(g_overlay_width), height = int(g_overlay_height);
    s.overlay_x0 = width;
    s.overlay_y0 = height;
    s.overlay_x1 = s.overlay_y1 = 0;
    for (int y = 0; y < height; ++y) {
        const uint32_t* row = s.overlay.data() + size_t(y) * width;
        int x0 = 0, x1 = width;
        while (x0 < width && (row[x0] >> 24) == 0) ++x0;
        if (x0 == width) continue;
        while ((row[x1 - 1] >> 24) == 0) --x1;
        s.overlay_x0 = std::min(s.overlay_x0, x0);
        s.overlay_x1 = std::max(s.overlay_x1, x1);
        s.overlay_y0 = std::min(s.overlay_y0, y);
        s.overlay_y1 = y + 1;
    }
}

// Notes what this present is made of; true when the window shows it already.
// `main_pixels`: the main screen's image, nullptr when it is the HD composite
// (`hd` is the inset's otherwise).
bool already_shown(const NdsGpu2dHdFrame& hd, const uint32_t* main_pixels,
                   int width, const NdsSingleLayout& layout,
                   const NdsPresentRect& band, uint32_t fb_width, uint32_t fb_height,
                   int view_w, int view_h) {
    Shown& s = g_shown;
    bool same = s.valid;
    const uint64_t raster = nds_plume3d_frames_drawn();
    same &= s.raster == raster;
    s.raster = raster;
    const ComposeConstants constants = compose_constants(hd, hd.width);
    same &= std::memcmp(&s.constants, &constants, sizeof(constants)) == 0;
    s.constants = constants;
    static std::vector<int64_t> numbers;
    numbers.clear();
    for (const NdsPresentRect& r : {layout.main, layout.inset, band})
        for (int v : {r.x, r.y, r.w, r.h}) numbers.push_back(v);
    for (int64_t v : {int64_t(fb_width), int64_t(fb_height), int64_t(view_w), int64_t(view_h),
                      g_chain_serial, int64_t(g_scaling), int64_t(g_overlay_width), int64_t(g_overlay_height),
                      int64_t(g_overlay_margin_up), int64_t(g_overlay_margin_down),
                      int64_t(g_overlay_margin_left), int64_t(g_overlay_margin_right), int64_t(width), int64_t(g_inset_width),
                      int64_t(g_inset_3d.composed), int64_t(g_inset_3d.opacity),
                      int64_t(nds_inset_overlay_flag().load(std::memory_order_relaxed))})
        numbers.push_back(v);
    const auto bytes = [](const void* from, size_t size) {
        for (size_t at = 0; at < size; at += sizeof(int64_t)) {
            int64_t v = 0;
            std::memcpy(&v, static_cast<const uint8_t*>(from) + at,
                        std::min(size - at, sizeof(v)));
            numbers.push_back(v);
        }
    };
    if (g_layer_pixels) bytes(g_layer_rect, sizeof(g_layer_rect));
    if (g_inset_pixels || g_inset_3d.composed) {
        const NdsInsetPieces& pieces = nds_inset_pieces();
        for (int i = 0; i < pieces.count; ++i) bytes(&pieces.piece[i], sizeof(pieces.piece[i]));
    }
    same &= s.numbers == numbers;
    s.numbers = numbers;
    const size_t surface = size_t(hd.width) * kHeight * 2u;
    same &= same_pixels(s.main, main_pixels, size_t(width) * kHeight);
    same &= same_pixels(s.top, hd.top_pixels, surface);
    same &= same_pixels(s.below, hd.below_pixels, surface);
    same &= same_pixels(s.inset, g_inset_pixels, size_t(g_inset_width) * kHeight);
    same &= same_pixels(s.layer, g_layer_pixels, size_t(kNativeWidth) * kHeight);
    if (!same_pixels(s.overlay, g_overlay_pixels, size_t(g_overlay_width) * g_overlay_height)) {
        same = false;
        find_overlay_extent(s);
    }
    // Until it is on the way to the screen.
    s.valid = false;
    if (same && s.skipped < kMaxSkippedPresents) {
        ++s.skipped;
        s.valid = true;
        return true;
    }
    s.skipped = 0;
    return false;
}

void log_gpu_times() {
    if (!nds_gpu_times_on()) return;
    const uint64_t now = SDL_GetPerformanceCounter();
    if (!g_gpu_times_since) g_gpu_times_since = now;
    const double elapsed = double(now - g_gpu_times_since) / double(SDL_GetPerformanceFrequency());
    if (elapsed < 10.0) return;
    std::fprintf(stderr, "[gpu] presents %.1f/s, unchanged %.1f/s: upload %.2f ms, composite "
                         "%.2f ms, UI %.2f ms\n",
                 g_gpu_times.frames / elapsed, double(g_unchanged) / elapsed,
                 g_gpu_times.mean(0), g_gpu_times.mean(1), g_gpu_times.mean(2));
    g_gpu_times = {};
    g_unchanged = 0;
    g_gpu_times_since = now;
}

void record_ui_images(FrameSlot& slot, const UiImages& u, int dx, int dy,
                      uint32_t fb_width, uint32_t fb_height, bool with_inset = true) {
    const NdsSingleLayout& layout = u.layout;
    const NdsPresentRect& rect = u.rect;
    const NdsPresentRect& band = u.band;
    const int view_w = u.view_w, view_h = u.view_h, width = u.width;
    const bool inset = u.inset, layer = u.layer, bilinear = u.bilinear;
    const auto shift = [dx, dy](NdsPresentRect r) {
        r.x -= dx;
        r.y -= dy;
        return r;
    };
    if (with_inset && inset && layout.inset.w > 0 && layout.inset.h > 0) {
        // Over the main screen its alpha is how solid each pixel is.
        const bool over =
            nds_inset_overlay_flag().load(std::memory_order_relaxed) > 0;
        const NdsInsetPieces& pieces = nds_inset_pieces();
        if (over && pieces.count > 0) {
            // Each piece: the whole image placed so that the piece's part
            // lands on its rect, cut to that rect.
            for (int i = 0; i < pieces.count; ++i) {
                NdsPresentRect clip{}, view{};
                if (!nds_inset_piece_rects(rect, view_w, view_h,
                                           int(g_inset_width), int(kHeight),
                                           pieces.piece[i], &clip, &view))
                    continue;
                const NdsPresentRect clip_at = shift(clip);
                record_inset(slot, u, shift(view), true, fb_width, fb_height,
                             &clip_at);
            }
        } else {
            record_inset(slot, u, shift(layout.inset), over, fb_width, fb_height);
        }
    }
    // The title's UI goes over the inset too, so it is never hidden by it: what
    // it draws with the 3D engine, then the fixed-size 2D.
    if (u.hd) record_title_ui(slot, *u.hd, shift(rect), fb_width, fb_height);
    if (layer) {
        // Size and position each rounded to whole drawable pixels, so a
        // layer drawn at an integer magnification stays pixel exact
        // wherever it sits.
        const auto pixels = [](int size, float fraction) {
            return int(std::lround(double(size) * fraction));
        };
        // The layer's native 256 columns, centred in a wider image.
        const int native_x = int(int64_t(band.w) * ((width - int(kNativeWidth)) / 2) / width);
        const NdsPresentRect native{band.x + native_x, band.y,
                                    std::max(int(int64_t(band.w) * kNativeWidth / width), 1),
                                    band.h};
        const NdsPresentRect layer_rect{
            native.x + pixels(native.w, g_layer_rect[0]),
            native.y + pixels(native.h, g_layer_rect[1]),
            std::max(pixels(native.w, g_layer_rect[2]), 1),
            std::max(pixels(native.h, g_layer_rect[3]), 1)};
        // The main filter, on a premultiplied image. No box resolve.
        record_blit(slot, kLayer, shift(layer_rect), bilinear,
                    kBlitKeepAlpha | kBlitPremultiplied, fb_width, fb_height);
    }
    // The host's own overlay (stylus, notices, chat, buttons) over it all,
    // grown by its margin rows and columns out into the window's bars.
    if (u.overlay) {
        NdsPresentRect grown = band;
        const int rows = int(g_overlay_height - g_overlay_margin_up -
                             g_overlay_margin_down);
        if (rows > 0 && (g_overlay_margin_up || g_overlay_margin_down)) {
            const int up = int((int64_t(g_overlay_margin_up) * band.h +
                                rows / 2) / rows);
            const int down = int((int64_t(g_overlay_margin_down) * band.h +
                                  rows / 2) / rows);
            grown.y = band.y - up;
            grown.h = band.h + up + down;
        }
        const int columns = int(g_overlay_width - g_overlay_margin_left -
                                g_overlay_margin_right);
        if (columns > 0 && (g_overlay_margin_left || g_overlay_margin_right)) {
            const int left = int((int64_t(g_overlay_margin_left) * band.w +
                                  columns / 2) / columns);
            const int right = int((int64_t(g_overlay_margin_right) * band.w +
                                   columns / 2) / columns);
            grown.x = band.x - left;
            grown.w = band.w + left + right;
        }
        // Only the part with something in it, a texel more all around for the
        // filter: blending nothing over the whole window costs as much as text.
        const Shown& s = g_shown;
        NdsPresentRect used = grown;
        if (u.overlay_extent) {
            if (s.overlay_x1 <= s.overlay_x0) return;
            const auto at = [](int origin, int size, int texel, unsigned texels) {
                return origin + int(int64_t(size) * texel / int(texels));
            };
            used.x = at(grown.x, grown.w, s.overlay_x0 - 1, g_overlay_width) - 1;
            used.y = at(grown.y, grown.h, s.overlay_y0 - 1, g_overlay_height) - 1;
            used.w = at(grown.x, grown.w, s.overlay_x1 + 1, g_overlay_width) + 2 - used.x;
            used.h = at(grown.y, grown.h, s.overlay_y1 + 1, g_overlay_height) + 2 - used.y;
        }
        const NdsPresentRect used_at = shift(used);
        record_blit(slot, kOverlay, shift(grown), bilinear, kBlitKeepAlpha,
                    fb_width, fb_height, &used_at);
    }
}

// A screenshot (nds_compute_host_request_capture): the main view as the
// window shows it, at its size there, in two images. The game: the HD
// composite without the 2D in front of the 3D (compose.hlsl's capture 1), or
// the CPU composite whole. The UI, premultiplied while drawn: that 2D
// (capture 2), then the inset, the fixed-size layer and the host's overlay,
// as in the window. Copied to a
// readback buffer the presenting thread reads once the frame's fence has
// signalled.
struct Capture {
    std::mutex mutex;
    bool requested = false;
    bool ready = false;
    std::vector<uint8_t> game, ui;  // RGBA8, top-down
    unsigned width = 0, height = 0;
    // GPU side, presenting thread only.
    std::unique_ptr<RenderTexture> textures[2];
    std::unique_ptr<RenderFramebuffer> framebuffers[2];
    std::unique_ptr<RenderBuffer> readback;
    std::unique_ptr<RenderDescriptorSet> sets[2];  // compose with the 3D apart
    uint32_t target_w = 0, target_h = 0, row_pitch = 0;
};
Capture g_capture;

bool capture_requested() {
    std::lock_guard<std::mutex> lock(g_capture.mutex);
    return g_capture.requested;
}

void capture_taken() {
    std::lock_guard<std::mutex> lock(g_capture.mutex);
    g_capture.requested = false;
}

bool ensure_capture_targets(uint32_t width, uint32_t height) {
    Capture& c = g_capture;
    for (auto& set : c.sets)
        if (!set && !(set = g_backend.device->createDescriptorSet(compose_set_desc())))
            return false;
    if (c.readback && c.target_w == width && c.target_h == height) return true;
    c.readback.reset();
    for (int i = 0; i < 2; ++i) {
        c.framebuffers[i].reset();
        c.textures[i] = g_backend.device->createTexture(
            RenderTextureDesc::ColorTarget(width, height, kSwapChainFormat));
        if (!c.textures[i]) return false;
        const RenderTexture* color = c.textures[i].get();
        RenderFramebufferDesc desc;
        desc.colorAttachments = &color;
        desc.colorAttachmentsCount = 1;
        c.framebuffers[i] = g_backend.device->createFramebuffer(desc);
        if (!c.framebuffers[i]) return false;
    }
    c.row_pitch = (width * 4u + kRowAlignment - 1u) / kRowAlignment * kRowAlignment;
    c.readback = g_backend.device->createBuffer(
        RenderBufferDesc::ReadbackBuffer(uint64_t(c.row_pitch) * height * 2u));
    if (!c.readback) return false;
    c.target_w = width;
    c.target_h = height;
    return true;
}

// raster3d: the 3D drawn without, then with only, its pixel-space polygons
// (nds_plume3d_capture_outputs), for the game and the UI.
// area: what the shot covers, in the window: the main view, and the second
// screen too when it is apart from it.
void record_capture(FrameSlot& slot, RenderTexture* const raster3d[2],
                    const NdsGpu2dHdFrame& hd, bool hd_active, const UiImages& ui,
                    const NdsPresentRect& area) {
    Capture& c = g_capture;
    RenderCommandList& commands = *slot.commands;
    const auto shift = [&area](NdsPresentRect r) {
        r.x -= area.x;
        r.y -= area.y;
        return r;
    };
    const NdsPresentRect main = shift(ui.rect);
    for (uint32_t i = 0; i < 2; ++i) {
        RenderTexture* target = c.textures[i].get();
        commands.barriers(RenderBarrierStage::GRAPHICS,
                          RenderTextureBarrier(target, RenderTextureLayout::COLOR_WRITE));
        commands.setFramebuffer(c.framebuffers[i].get());
        commands.setViewports(RenderViewport(0.0f, 0.0f, float(c.target_w),
                                             float(c.target_h)));
        commands.setScissors(RenderRect(0, 0, int32_t(c.target_w), int32_t(c.target_h)));
        commands.clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, i == 0 ? 1.0f : 0.0f));
        if (hd_active) {
            commands.setViewports(RenderViewport(float(main.x), float(main.y),
                                                 float(main.w), float(main.h)));
            commands.setScissors(RenderRect(main.x, main.y, main.x + main.w, main.y + main.h));
            Raster3d raster{raster3d[i], 0, 0};
            nds_plume3d_output(&raster.w, &raster.h);
            record_compose(slot, raster, hd, ui.width, i + 1u, c.sets[i].get(),
                           raster3d[0]);
            commands.setViewports(RenderViewport(0.0f, 0.0f, float(c.target_w),
                                                 float(c.target_h)));
            commands.setScissors(RenderRect(0, 0, int32_t(c.target_w), int32_t(c.target_h)));
        } else if (i == 0) {
            // The CPU composite, filtered as in the window.
            const NdsPresentRect band = shift(ui.band);
            const bool supersampled = ui.width > band.w || int(kHeight) > band.h;
            const bool box_resolve =
                (g_scaling == NdsScalingFilter::Integer && supersampled) ||
                (g_scaling == NdsScalingFilter::Nearest && ui.width >= 2 * band.w &&
                 int(kHeight) >= 2 * band.h);
            record_blit(slot, kMain, band, ui.bilinear && !box_resolve,
                        box_resolve ? kBlitBoxResolve : 0u, c.target_w, c.target_h);
        }
        if (i == 0 && ui.inset_apart) {
            // The second screen, a screen of the game like the main one.
            record_inset(slot, ui, shift(ui.layout.inset), false, c.target_w,
                         c.target_h);
        }
        if (i == 1)
            record_ui_images(slot, ui, area.x, area.y, c.target_w, c.target_h,
                             !ui.inset_apart);
        commands.barriers(RenderBarrierStage::COPY,
                          RenderTextureBarrier(target, RenderTextureLayout::COPY_SOURCE));
        commands.copyTextureRegion(
            RenderTextureCopyLocation::PlacedFootprint(
                c.readback.get(), kSwapChainFormat, c.target_w, c.target_h, 1,
                c.row_pitch / 4u, uint64_t(c.row_pitch) * c.target_h * i),
            RenderTextureCopyLocation::Subresource(target));
    }
}

// After the capture frame's fence: the pixels, as RGBA8.
void finish_capture() {
    Capture& c = g_capture;
    const auto* bytes = static_cast<const uint8_t*>(c.readback->map());
    if (!bytes) return;
    std::vector<uint8_t> out[2];
    const bool bgra = kSwapChainFormat == RenderFormat::B8G8R8A8_UNORM;
    for (int i = 0; i < 2; ++i) {
        out[i].resize(size_t(c.target_w) * c.target_h * 4u);
        for (uint32_t y = 0; y < c.target_h; ++y) {
            const uint8_t* row = bytes + uint64_t(c.row_pitch) * (c.target_h * i + y);
            uint8_t* dst = out[i].data() + size_t(y) * c.target_w * 4u;
            for (uint32_t x = 0; x < c.target_w; ++x) {
                const uint8_t* p = row + 4u * x;
                uint32_t r = bgra ? p[2] : p[0], g = p[1], b = bgra ? p[0] : p[2];
                const uint32_t a = i == 0 ? 255u : p[3];
                // The UI is premultiplied: back to straight alpha.
                if (i == 1 && a != 0u && a != 255u) {
                    r = std::min(255u, (r * 255u + a / 2u) / a);
                    g = std::min(255u, (g * 255u + a / 2u) / a);
                    b = std::min(255u, (b * 255u + a / 2u) / a);
                }
                dst[4 * x + 0] = uint8_t(r);
                dst[4 * x + 1] = uint8_t(g);
                dst[4 * x + 2] = uint8_t(b);
                dst[4 * x + 3] = uint8_t(a);
            }
        }
    }
    c.readback->unmap();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.game = std::move(out[0]);
    c.ui = std::move(out[1]);
    c.width = c.target_w;
    c.height = c.target_h;
    c.ready = true;
}

// The HD composite into the window's rect, its framebuffer set.
void record_hd_into_rect(FrameSlot& slot, const Raster3d& raster,
                         const NdsGpu2dHdFrame& hd, int width,
                         const NdsPresentRect& rect,
                         uint32_t fb_width, uint32_t fb_height) {
    RenderRect scissor;
    if (!clip_rect(rect, fb_width, fb_height, &scissor)) return;
    RenderCommandList& commands = *slot.commands;
    commands.setViewports(RenderViewport(float(rect.x), float(rect.y),
                                         float(rect.w), float(rect.h)));
    commands.setScissors(scissor);
    record_compose(slot, raster, hd, width);
}

// The 3D raster for a presented rect: resolution_scale percent of the rect
// itself, any size, or the fixed internal_resolution multiple of native.
// `in_inset`: that rect is the second screen's. The 3D moving between it and
// the main screen changes the size a lot, so that one is taken at once.
void request_raster(const NdsPresentRect& rect, int width, int height,
                    bool in_inset = false) {
    static bool was_in_inset = false;
    const bool moved = in_inset != was_in_inset;
    was_in_inset = in_inset;
    uint32_t raster_w, raster_h;
    if (g_raster_percent > 0) {
        raster_w = uint32_t((uint64_t(std::max(rect.w, 1)) * g_raster_percent + 50) / 100);
        raster_h = uint32_t((uint64_t(std::max(rect.h, 1)) * g_raster_percent + 50) / 100);
    } else {
        raster_w = uint32_t(width) * g_raster_fixed;
        raster_h = uint32_t(height) * g_raster_fixed;
    }
    // Outlines are one presented pixel wide: as many raster pixels as the
    // raster has per pixel of the rect. A DS pixel scaled up with the 3D is
    // too wide for content the title draws below DS scale.
    const uint32_t rect_h = uint32_t(std::max(rect.h, 1));
    const uint32_t edge = std::max(1u, (raster_h + rect_h / 2) / rect_h);
    nds_plume3d_request_size(raster_w, raster_h, edge, moved);
    // The title's 3D UI at the rect's own resolution, over the main screen.
    const bool apart = !in_inset && !g_bottom_hd && rect.w > 0 && rect.h > 0;
    nds_plume3d_request_ui(apart ? uint32_t(rect.w) : 0u, apart ? uint32_t(rect.h) : 0u);
}
}  // namespace

const NdsPlumeContext* nds_plume_context()
{
    return g_context.device ? &g_context : nullptr;
}

void nds_plume_host_wait_idle()
{
    if (!g_backend.queue) return;
    wait_all_slots();
#if defined(__ANDROID__)
    wait_bottom_slots();
#endif
}

std::unique_ptr<RenderShader> nds_plume_create_shader(
    const void* spirv, size_t spirv_size, const void* dxil, size_t dxil_size,
    const char* entry)
{
    if (!g_backend.render_interface || !g_backend.device) return nullptr;
    const RenderShaderFormat format =
        g_backend.render_interface->getCapabilities().shaderFormat;
    if (format == RenderShaderFormat::SPIRV)
        return g_backend.device->createShader(spirv, spirv_size, entry, format);
    if (format == RenderShaderFormat::DXIL && dxil)
        return g_backend.device->createShader(dxil, dxil_size, entry, format);
    return nullptr;
}

bool nds_compute_host_start(SDL_Window* presentation_window)
{
    const NdsGpu3dRendererPolicy policy = nds_gpu3d_renderer_policy();
    if (policy == NdsGpu3dRendererPolicy::Soft) return true;
    if (g_active) return true;
    const bool required = policy == NdsGpu3dRendererPolicy::Compute;
    auto fail_or_fallback = [&](const char* reason) {
        nds_gpu3d_restore_soft_renderer();
        release_backend();
        if (required) return false;
        std::fprintf(stderr,
            "[gpu3d] Plume auto-selection failed (%s); using threaded software\n",
            reason);
        return true;
    };

    // Headless and serve runs have no window to present to, and until the 3D
    // passes exist there is nothing for a device to do without one.
    if (presentation_window) {
        SDL_SetMainReady();
        g_window = presentation_window;
        if (!start_presenter(presentation_window))
            return fail_or_fallback("Plume presenter initialization");
        g_visible = true;
        g_context.render_interface = g_backend.render_interface.get();
        g_context.device = g_backend.device.get();
        g_context.queue = g_backend.queue.get();
        // Without it the host still presents; above 1x it just has no HD
        // raster and keeps blitting the CPU composite.
        if (!nds_plume3d_start(g_cache_directory.empty()
                                   ? std::string()
                                   : g_cache_directory + "/plume-pipelines.bin"))
            std::fprintf(stderr, "[plume] 3D renderer unavailable; presenting "
                                 "the CPU composite only\n");
    }
    if (!nds_gpu3d_use_compute_renderer())
        return fail_or_fallback("renderer initialization");
    g_active = true;
    std::fprintf(stderr, "[gpu3d] renderer: %s\n",
                 nds_gpu3d_compiled_accelerated_backend());
    return true;
}

bool nds_compute_host_make_current()
{
    // No context to bind: Plume objects are not tied to a thread.
    return true;
}

bool nds_compute_host_has_visible_context()
{
    return g_active && g_visible;
}

bool nds_compute_host_composes_3d()
{
    // The HD path composes from the Plume raster. At 1x the CPU composite
    // still carries the 3D layer, from the soft renderer.
    return g_active && g_visible && nds_plume3d_ready();
}

bool nds_compute_host_presents_direct()
{
    // The OBJ-only direct path needs a native 3D surface on the GPU, which
    // this host never has: native 3D is the soft renderer's, on the CPU.
    return false;
}

void nds_compute_host_set_cache_directory(const char* directory)
{
    g_cache_directory = directory ? directory : "";
}

void nds_compute_host_set_raster_request(unsigned percent, unsigned fixed_scale)
{
    g_raster_percent = percent;
    g_raster_fixed = std::max(fixed_scale, 1u);
}

void nds_compute_host_request_capture()
{
    {
        std::lock_guard<std::mutex> lock(g_capture.mutex);
        g_capture.requested = true;
        g_capture.ready = false;
    }
    nds_plume3d_request_capture();
}

bool nds_compute_host_take_capture(std::vector<uint8_t>& game,
                                   std::vector<uint8_t>& ui,
                                   unsigned& width, unsigned& height)
{
    std::lock_guard<std::mutex> lock(g_capture.mutex);
    if (!g_capture.ready) return false;
    g_capture.ready = false;
    game = std::move(g_capture.game);
    ui = std::move(g_capture.ui);
    width = g_capture.width;
    height = g_capture.height;
    return true;
}

bool nds_compute_host_read_presented(std::vector<uint32_t>& pixels,
                                      unsigned& width, unsigned& height)
{
    // Observer-only (debug server). Swap chain images are not copy sources
    // here; this needs an offscreen copy of the presented rect first.
    pixels.clear();
    width = height = 0;
    return false;
}

void nds_compute_host_set_overlay(const uint32_t* argb, unsigned width,
                                  unsigned height, unsigned margin_up,
                                  unsigned margin_down,
                                  unsigned margin_left,
                                  unsigned margin_right)
{
    const bool ok = width > 0 && height > 0 &&
                    width <= kMaxWidth * kOverlayMaxScale &&
                    height <= kHeight * kOverlayMaxScale &&
                    margin_up + margin_down < height && margin_left + margin_right < width;
    g_overlay_pixels = ok ? argb : nullptr;
    g_overlay_width = ok ? width : 0;
    g_overlay_height = ok ? height : 0;
    g_overlay_margin_up = ok ? margin_up : 0;
    g_overlay_margin_down = ok ? margin_down : 0;
    g_overlay_margin_left = ok ? margin_left : 0;
    g_overlay_margin_right = ok ? margin_right : 0;
}

unsigned nds_compute_host_overlay_max_scale()
{
    return kOverlayMaxScale;
}

bool nds_compute_host_supports_layer()
{
    return true;
}

void nds_compute_host_set_layer(const uint32_t* layer, const uint32_t* base,
                                unsigned width, float x, float y, float w,
                                float h)
{
    const bool shown = layer && base && width > 0 && width <= kMaxWidth &&
                       w > 0.0f && h > 0.0f;
    g_layer_pixels = shown ? layer : nullptr;
    g_layer_base = shown ? base : nullptr;
    g_layer_width = shown ? width : 0;
    g_layer_rect[0] = x;
    g_layer_rect[1] = y;
    g_layer_rect[2] = w;
    g_layer_rect[3] = h;
}

bool nds_compute_host_supports_inset_3d()
{
    return true;
}

bool nds_compute_host_inset_3d_ready(const NdsComputePresentationFrame* owned,
                                     unsigned width, NdsGpu2dHdFrame* hd)
{
    if (!g_active || g_bottom_hd || nds_gpu3d_internal_scale() <= 1u ||
        !nds_plume3d_output(nullptr, nullptr))
        return false;
    if (owned ? !owned->has_hd : !nds_gpu2d_hd_frame_peek(hd)) return false;
    if (owned) *hd = owned->hd;
    return hd->width == width && hd->top_pixels && hd->below_pixels;
}

void nds_compute_host_set_inset(const uint32_t* argb, unsigned width,
                                int percent, const NdsComputeInset3d& inset_3d)
{
    const bool valid = (argb || inset_3d.composed) && width > 0 && width <= kMaxWidth;
    const bool shown = valid && percent > 0;
    g_inset_pixels = shown ? argb : nullptr;
    g_inset_width = shown || (valid && inset_3d.composed) ? width : 0;
    g_inset_percent = shown ? percent : 0;
    g_inset_3d = inset_3d;
}

void nds_compute_host_set_present_mode(NdsWindowMode mode,
                                       NdsScalingFilter scaling)
{
    g_window_mode = mode;
    g_scaling = scaling;
}

void nds_compute_host_set_fast_forward(bool enabled)
{
    // D3D12 presents with a sync interval of 1, which blocks for a whole
    // refresh, so fast-forward could not pass the display rate. Vulkan's
    // MAILBOX never blocks, and changing its mode would rebuild the swap
    // chain, so it is left alone.
    if (!g_backend.swap_chain || std::strcmp(g_backend.api, "D3D12") != 0)
        return;
    g_backend.swap_chain->setVsyncEnabled(!enabled);
}

bool nds_compute_host_present_top(const unsigned int* fallback_pixels,
                                  unsigned short fallback_width,
                                  const NdsGpu2dDirectFrame* direct_frame,
                                  NdsComputePresentTicks* ticks,
                                  unsigned antialiasing,
                                  const NdsComputePresentationFrame* owned)
{
    // No direct frames are produced for this host (presents_direct is false).
    // Antialiasing is the GL presenter's extra taps into an integer raster;
    // here resolution_scale above 100% renders the denser raster itself and
    // the box resolve integrates it.
    (void)direct_frame;
    (void)antialiasing;
    if (!g_active || !g_visible || !ticks || !fallback_pixels) return false;
    const int width = fallback_width;
    if (width <= 0 || width > int(kMaxWidth)) return false;
    const auto diagnostic_begin = ticks->diagnostic ? SDL_GetPerformanceCounter() : 0;

    // Minimised (zero-sized surface) or a resize still failing: nothing to
    // present to, and not an error. The frame is skipped, not dropped. So is
    // one on Android with no surface yet after a return to the foreground.
#if defined(__ANDROID__)
    if (!g_backend.swap_chain && !rebuild_swap_chain()) return true;
#endif
    if (!resize_if_needed()) return true;
    RenderSwapChain& chain = *g_backend.swap_chain;
    if (chain.isEmpty() || g_backend.framebuffers.empty()) return true;
    const uint32_t fb_width = chain.getWidth();
    const uint32_t fb_height = chain.getHeight();
    // A taller view (Ver+) is that many lines; its 2D the middle 192.
    const int view_h = std::max(int(kHeight),
        nds_main_view_height_flag().load(std::memory_order_relaxed));
    // A view wider than the image (its 3D lines full) is that many columns,
    // the image its middle ones.
    const int view_w = std::max(width,
        nds_main_view_width_flag().load(std::memory_order_relaxed));
    const NdsSingleLayout layout = nds_single_layout(
        g_window_mode, g_scaling, int(fb_width), int(fb_height), view_w,
        view_h, g_inset_percent, nds_stack_vertically_flag().load());
    const NdsPresentRect& rect = layout.main;
    const NdsPresentRect band = nds_view_band(rect, view_w, width, view_h);
    // Size the next 3D frame by this rect: from here on 3D follows the
    // window pixel for pixel, whatever its size. Unless the second display
    // shows the 3D: then that window sizes it and composes the HD frame.
    // With the 3D on the second screen, the inset sizes it (hidden, it keeps
    // the size it has).
    const bool inset_drawn = layout.inset.w > 0 && layout.inset.h > 0;
    if (!g_bottom_hd && !g_inset_3d.here)
        request_raster(rect, view_w, view_h);
    else if (!g_bottom_hd && inset_drawn)
        request_raster(layout.inset, int(g_inset_width), int(kHeight), true);

    // HD: the compositor's layer surfaces for this frame plus a Plume raster.
    NdsGpu2dHdFrame hd{};
    uint32_t raster_w = 0, raster_h = 0;
    RenderTexture* raster = nds_gpu3d_internal_scale() > 1u && !g_bottom_hd
        ? nds_plume3d_output(&raster_w, &raster_h) : nullptr;
    const bool have_hd = owned ? (hd = owned->hd, owned->has_hd)
                               : (raster && nds_gpu2d_hd_frame(&hd));
    const bool hd_usable = raster && have_hd && hd.top_pixels && hd.below_pixels;
    const bool hd_active = hd_usable && !g_inset_3d.here && hd.width == width;
    // In the inset instead; nothing to draw while that is hidden.
    const bool hd_on_inset = hd_usable && g_inset_3d.here && g_inset_3d.composed &&
                             hd.width == int(g_inset_width);
    const bool hd_inset = hd_on_inset && inset_drawn;
    if (owned && (hd_active || hd_on_inset)) nds_gpu2d_note_owned_hd_presented();
    if (hd_active && !g_logged_hd) {
        g_logged_hd = true;
        std::fprintf(stderr, "[plume] HD compose: 3D raster %ux%u into a %dx%d rect\n",
                     raster_w, raster_h, rect.w, rect.h);
    }
    static bool logged_inset_hd = false;
    if (hd_inset && !logged_inset_hd) {
        logged_inset_hd = true;
        std::fprintf(stderr, "[plume] HD compose in the second screen: 3D raster "
                             "%ux%u into a %dx%d rect\n",
                     raster_w, raster_h, layout.inset.w, layout.inset.h);
    }

    log_gpu_times();
    // The layer goes with an image of the same width that lacks it.
    const bool layer = g_layer_pixels != nullptr && int(g_layer_width) == width;
    const uint32_t* main_pixels = layer ? g_layer_base : fallback_pixels;
    const bool tracked = (hd_active || hd_inset) && skip_unchanged_presents();
    if (tracked && already_shown(hd, hd_active ? nullptr : main_pixels, width, layout, band,
                                 fb_width, fb_height, view_w, view_h) &&
        !capture_requested()) {
        ++g_unchanged;
        return true;
    }
    if (!tracked) g_shown.valid = false;

    FrameSlot& slot = g_backend.slots[g_backend.slot];
    unsigned long long start = SDL_GetPerformanceCounter();
    if (kWaitBeforePresent) {
        wait_slot(slot);
        ticks->swap += SDL_GetPerformanceCounter() - start;
        start = SDL_GetPerformanceCounter();
    }
    if (ticks->diagnostic) ticks->setup = start - diagnostic_begin;
    auto* staging = static_cast<uint8_t*>(slot.staging->map());
    if (!staging) return false;
    const bool inset_image = g_inset_pixels != nullptr;
    const bool inset = hd_inset || (inset_image && !g_inset_3d.composed);
    const bool overlay = g_overlay_pixels != nullptr;
    const bool fine_overlay = overlay && (g_overlay_height != kHeight ||
                                          g_overlay_width > kMaxWidth);
    bool staged = hd_active || stage_image(slot, staging, kMain, main_pixels, width);
    if (staged && layer)
        staged = stage_image(slot, staging, kLayer, g_layer_pixels, int(kNativeWidth));
    if (staged && inset_image)
        staged = stage_image(slot, staging, kInset, g_inset_pixels, int(g_inset_width));
    if (staged && overlay && !fine_overlay)
        staged = stage_image(slot, staging, kOverlay, g_overlay_pixels,
                             int(g_overlay_width));
    slot.staging->unmap();
    if (staged && fine_overlay)
        staged = stage_fine_overlay(slot, g_overlay_pixels, g_overlay_width,
                                    g_overlay_height);
    if (staged && (hd_active || hd_inset)) staged = stage_hd(slot, hd);
    if (!staged) return false;
    ticks->upload += SDL_GetPerformanceCounter() - start;

    // Offscreen for the inset: it may be see-through, cut into pieces, or
    // drawn twice (a screenshot).
    if (hd_inset && !ensure_compose_target(slot.compose, uint32_t(layout.inset.w),
                                           uint32_t(layout.inset.h)))
        return false;

    // Acquired last: every failure above returns before an image is taken,
    // because an acquired image that is never presented stays out of the
    // swap chain, and once all of them are, acquire blocks for good.
    uint32_t image_index = 0;
    if (!chain.acquireTexture(slot.acquire.get(), &image_index) ||
        image_index >= g_backend.framebuffers.size()) {
        // Usually an out-of-date surface between the check above and here; the
        // next frame's resize picks it up. A dropped frame, not a failure.
        g_resize_pending = true;
        if (++g_dropped == 1)
            std::fprintf(stderr, "[plume] swap chain acquire failed; frames are "
                                 "dropped until it recovers\n");
        return true;
    }

    start = SDL_GetPerformanceCounter();
    RenderTexture* backbuffer = chain.getTexture(image_index);
    RenderCommandList& commands = *slot.commands;
    commands.begin();
    slot.stamps.begin(*g_backend.device, commands);
    if (!hd_active) record_upload(slot, kMain);
    if (inset_image) record_upload(slot, kInset);
    if (overlay && !fine_overlay) record_upload(slot, kOverlay);
    if (fine_overlay) record_fine_overlay_upload(slot);
    if (layer) record_upload(slot, kLayer);
    if (hd_active || hd_inset) record_hd_upload(slot);
    slot.stamps.mark(commands);
    const bool bilinear = g_scaling == NdsScalingFilter::Bilinear;
    Raster3d shown_3d{raster, raster_w, raster_h};
    if (hd_active || hd_inset)
        shown_3d = resample_raster(slot, shown_3d, hd, hd_inset ? layout.inset : rect, bilinear);
    if (hd_inset) record_compose_offscreen(slot, shown_3d, hd, hd.width);
    const bool inset_apart = inset && layout.inset.w > 0 && layout.inset.h > 0 &&
                             !rects_meet(layout.inset, rect);
    const UiImages ui{layout, rect, band, view_w, view_h, width, inset, layer,
                      overlay, bilinear, inset_apart, tracked, hd_inset,
                      hd_active ? &hd : nullptr};
    // The shot covers the main view, and the second screen when it is apart.
    NdsPresentRect area = rect;
    if (inset_apart) {
        const int x0 = std::min(rect.x, layout.inset.x), y0 = std::min(rect.y, layout.inset.y);
        const int x1 = std::max(rect.x + rect.w, layout.inset.x + layout.inset.w);
        const int y1 = std::max(rect.y + rect.h, layout.inset.y + layout.inset.h);
        area = {x0, y0, x1 - x0, y1 - y0};
    }
    // A screenshot first, into its own targets.
    // With HD, once the 3D renderer has drawn the world and the UI apart.
    RenderTexture* raster3d[2] = {};
    const bool capturing =
        rect.w > 0 && rect.h > 0 && capture_requested() &&
        (!hd_active || nds_plume3d_capture_outputs(&raster3d[0], &raster3d[1])) &&
        ensure_capture_targets(uint32_t(area.w), uint32_t(area.h));
    if (capturing) {
        capture_taken();
        // A shot without HD leaves the 3D renderer's split unused: drop it.
        if (!hd_active) nds_plume3d_cancel_capture();
        record_capture(slot, raster3d, hd, hd_active, ui, area);
    }
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(backbuffer, RenderTextureLayout::COLOR_WRITE));
    commands.setFramebuffer(g_backend.framebuffers[image_index].get());
    commands.setViewports(RenderViewport(0.0f, 0.0f, float(fb_width), float(fb_height)));
    commands.setScissors(RenderRect(0, 0, int32_t(fb_width), int32_t(fb_height)));
    commands.clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 1.0f));

    if (hd_active) {
        record_hd_into_rect(slot, shown_3d, hd, width, rect, fb_width, fb_height);
    } else {
        // The GL presenter's filter choice, at the CPU composite's own
        // density: nearest at the exact rect, bilinear resampled, and a box
        // resolve where integer (or nearest at 2x and up) would otherwise
        // skip source texels.
        // A taller view's CPU frame is its 2D band only (its 3D is the
        // squeezed one): drawn there, the rows around it left black.
        const bool supersampled = width > band.w || int(kHeight) > band.h;
        const bool box_resolve =
            (g_scaling == NdsScalingFilter::Integer && supersampled) ||
            (g_scaling == NdsScalingFilter::Nearest && width >= 2 * band.w &&
             int(kHeight) >= 2 * band.h);
        record_blit(slot, kMain, band, bilinear && !box_resolve,
                    box_resolve ? kBlitBoxResolve : 0u, fb_width, fb_height);
    }
    slot.stamps.mark(commands);
    record_ui_images(slot, ui, 0, 0, fb_width, fb_height);
    slot.stamps.mark(commands);
    slot.stamps.end(commands);
    commands.barriers(RenderBarrierStage::NONE,
                      RenderTextureBarrier(backbuffer, RenderTextureLayout::PRESENT));
    commands.end();

    const RenderCommandList* submit = slot.commands.get();
    RenderCommandSemaphore* wait = slot.acquire.get();
    RenderCommandSemaphore* signal = g_backend.release_semaphores[image_index].get();
    g_backend.queue->executeCommandLists(&submit, 1, &wait, 1, &signal, 1,
                                         slot.fence.get());
    slot.submitted = true;
    ticks->draw += SDL_GetPerformanceCounter() - start;

    start = SDL_GetPerformanceCounter();
    if (!chain.present(image_index, &signal, 1)) {
        g_resize_pending = true;
        if (++g_dropped == 1)
            std::fprintf(stderr, "[plume] present failed (0x%llx); the swap chain "
                                 "may be out of date\n",
                         static_cast<unsigned long long>(chain.getLastError()));
    } else {
        g_shown.valid = tracked;
    }
    // A screenshot waits for its own frame, once.
    if (capturing) {
        wait_slot(slot);
        finish_capture();
    }
    // Frames in flight: the next slot's last frame has had a whole frame of
    // CPU time to finish, and only it is waited on.
    g_backend.slot = (g_backend.slot + 1u) % kFramesInFlight;
    if (!kWaitBeforePresent) wait_slot(g_backend.slots[g_backend.slot]);
    ticks->swap += SDL_GetPerformanceCounter() - start;
    if (++g_presented % 3600 == 0 && g_dropped != 0)
        std::fprintf(stderr, "[plume] presented %llu frames, %llu dropped\n",
                     static_cast<unsigned long long>(g_presented),
                     static_cast<unsigned long long>(g_dropped));
    return true;
}

#if defined(__ANDROID__)
namespace {
// The bottom swap chain at the surface's current size; false when there is
// nothing to present to this frame.
bool bottom_resize_if_needed() {
    RenderSwapChain& chain = *g_bottom.swap_chain;
    if (!g_bottom.resize_pending && !chain.needsResize())
        return !g_bottom.framebuffers.empty();
    g_bottom.resize_pending = false;
    wait_bottom_slots();
    g_bottom.framebuffers.clear();
    if (!chain.resize()) {
        g_bottom.resize_pending = true;
        const bool zero_sized = chain.getWidth() == 0 || chain.getHeight() == 0;
        if (!zero_sized && !g_bottom.resize_failing) {
            g_bottom.resize_failing = true;
            std::fprintf(stderr, "[plume] bottom swap chain resize to %ux%u "
                                 "failed (0x%llx); retrying every frame\n",
                         chain.getWidth(), chain.getHeight(),
                         static_cast<unsigned long long>(chain.getLastError()));
        }
        return false;
    }
    g_bottom.resize_failing = false;
    if (chain.isEmpty()) return false;
    create_framebuffers_for(chain, g_bottom.framebuffers,
                            g_bottom.release_semaphores);
    std::fprintf(stderr, "[plume] bottom swap chain %ux%u, %u images, vsync %s\n",
                 chain.getWidth(), chain.getHeight(), chain.getTextureCount(),
                 chain.isVsyncEnabled() ? "on (MAILBOX if offered, else FIFO)"
                                        : "off");
    return !g_bottom.framebuffers.empty();
}

bool create_bottom_slots() {
    for (FrameSlot& slot : g_bottom.slots) {
        slot.commands = g_backend.queue->createCommandList();
        slot.fence = g_backend.device->createCommandFence();
        slot.acquire = g_backend.device->createCommandSemaphore();
        slot.staging = g_backend.device->createBuffer(
            RenderBufferDesc::UploadBuffer(kImageBytes * kImageCount));
        if (!slot.commands || !slot.fence || !slot.acquire || !slot.staging)
            return false;
        for (ImageSlot& image : slot.images) {
            image.set = g_backend.device->createDescriptorSet(image_set_desc());
            if (!image.set) return false;
        }
        // The HD frame, while the 3D is on the bottom LCD.
        slot.hd_staging = g_backend.device->createBuffer(
            RenderBufferDesc::UploadBuffer(kHdImageBytes));
        slot.compose_set = g_backend.device->createDescriptorSet(compose_set_desc());
        slot.compose.set = g_backend.device->createDescriptorSet(image_set_desc());
        if (!slot.hd_staging || !slot.compose_set || !slot.compose.set) return false;
    }
    return true;
}
bool g_logged_bottom_hd = false;
}  // namespace

void nds_compute_host_set_bottom_hd(bool bottom)
{
    g_bottom_hd = bottom;
}

bool nds_compute_host_bottom_size(int* width, int* height)
{
    if (!g_active || !g_bottom.swap_chain || g_bottom.swap_chain->isEmpty())
        return false;
    *width = int(g_bottom.swap_chain->getWidth());
    *height = int(g_bottom.swap_chain->getHeight());
    return *width > 0 && *height > 0;
}

void nds_compute_host_set_bottom_window(ANativeWindow* window)
{
    if (window == g_bottom.window) return;
    release_bottom_chain();
    if (!window) return;
    if (!g_active || !g_backend.device || !g_backend.queue) {
        std::fprintf(stderr, "[plume] no device for the second display\n");
        return;
    }
    if (!g_bottom.slots_ready) {
        g_bottom.slots_ready = create_bottom_slots();
        if (!g_bottom.slots_ready) {
            std::fprintf(stderr, "[plume] bottom frame slot creation failed\n");
            for (FrameSlot& slot : g_bottom.slots) slot = FrameSlot{};
            return;
        }
    }
    g_bottom.swap_chain = g_backend.queue->createSwapChain(RenderSwapChainDesc(
        window, kSwapChainFormat, kSwapChainBuffers));
    if (!g_bottom.swap_chain) {
        std::fprintf(stderr, "[plume] no swap chain on the second display's "
                             "surface\n");
        return;
    }
    g_bottom.swap_chain->setVsyncEnabled(true);
    g_bottom.window = window;
    g_bottom.resize_pending = true;
    std::fprintf(stderr, "[plume] bottom swap chain made on the second display "
                         "(%dx%d surface)\n",
                 ANativeWindow_getWidth(window), ANativeWindow_getHeight(window));
}

bool nds_compute_host_has_bottom_window()
{
    return g_active && g_bottom.swap_chain != nullptr;
}

bool nds_compute_host_present_bottom(const uint32_t* pixels, unsigned width,
                                     const uint32_t* overlay,
                                     unsigned overlay_width,
                                     unsigned overlay_height,
                                     NdsComputePresentTicks* ticks,
                                     const NdsComputePresentationFrame* owned)
{
    if (!g_active || !g_bottom.swap_chain || !pixels) return false;
    if (width == 0 || width > kMaxWidth) return false;
    const uint64_t begin = SDL_GetPerformanceCounter();
    if (!bottom_resize_if_needed()) return true;
    RenderSwapChain& chain = *g_bottom.swap_chain;
    if (chain.isEmpty()) return true;
    const uint32_t fb_width = chain.getWidth();
    const uint32_t fb_height = chain.getHeight();
    const NdsPresentRect rect = nds_present_rect(
        g_window_mode, g_scaling, int(fb_width), int(fb_height), int(width),
        int(kHeight));

    // HD, as on the top window, while the 3D is on this LCD.
    NdsGpu2dHdFrame hd{};
    uint32_t raster_w = 0, raster_h = 0;
    RenderTexture* raster = nullptr;
    bool hd_active = false;
    if (g_bottom_hd) {
        request_raster(rect, int(width), int(kHeight));
        raster = nds_gpu3d_internal_scale() > 1u
            ? nds_plume3d_output(&raster_w, &raster_h) : nullptr;
        const bool have_hd = owned ? (hd = owned->hd, owned->has_hd)
                                   : (raster && nds_gpu2d_hd_frame(&hd));
        hd_active = raster && have_hd && hd.width == int(width) &&
                    hd.top_pixels && hd.below_pixels;
        if (owned && hd_active) nds_gpu2d_note_owned_hd_presented();
        if (hd_active && !g_logged_bottom_hd) {
            g_logged_bottom_hd = true;
            std::fprintf(stderr, "[plume] HD compose on the second display: 3D "
                                 "raster %ux%u into a %dx%d rect\n",
                         raster_w, raster_h, rect.w, rect.h);
        }
    }

    FrameSlot& slot = g_bottom.slots[g_bottom.slot];
    const bool have_overlay = overlay && overlay_width > 0 && overlay_height > 0 &&
                              overlay_width <= kMaxWidth * kOverlayMaxScale &&
                              overlay_height <= kHeight * kOverlayMaxScale;
    const bool fine_overlay = have_overlay && (overlay_height != kHeight ||
                                               overlay_width > kMaxWidth);
    auto* staging = static_cast<uint8_t*>(slot.staging->map());
    if (!staging) return false;
    bool staged = hd_active || stage_image(slot, staging, kMain, pixels, int(width));
    if (staged && have_overlay && !fine_overlay)
        staged = stage_image(slot, staging, kOverlay, overlay, int(overlay_width));
    slot.staging->unmap();
    if (staged && fine_overlay)
        staged = stage_fine_overlay(slot, overlay, overlay_width, overlay_height);
    if (staged && hd_active) staged = stage_hd(slot, hd);
    if (!staged) return false;
    if (ticks) ticks->upload += SDL_GetPerformanceCounter() - begin;

    // As on the top window: acquired only once nothing else can fail.
    uint32_t image_index = 0;
    if (!chain.acquireTexture(slot.acquire.get(), &image_index) ||
        image_index >= g_bottom.framebuffers.size()) {
        g_bottom.resize_pending = true;
        if (++g_bottom.dropped == 1)
            std::fprintf(stderr, "[plume] bottom swap chain acquire failed; "
                                 "frames are dropped until it recovers\n");
        return true;
    }

    uint64_t start = SDL_GetPerformanceCounter();
    RenderTexture* backbuffer = chain.getTexture(image_index);
    RenderCommandList& commands = *slot.commands;
    commands.begin();
    if (!hd_active) record_upload(slot, kMain);
    if (have_overlay && !fine_overlay) record_upload(slot, kOverlay);
    if (fine_overlay) record_fine_overlay_upload(slot);
    if (hd_active) record_hd_upload(slot);
    const bool bilinear = g_scaling == NdsScalingFilter::Bilinear;
    Raster3d shown_3d{raster, raster_w, raster_h};
    if (hd_active) shown_3d = resample_raster(slot, shown_3d, hd, rect, bilinear);
    commands.barriers(RenderBarrierStage::GRAPHICS,
                      RenderTextureBarrier(backbuffer, RenderTextureLayout::COLOR_WRITE));
    commands.setFramebuffer(g_bottom.framebuffers[image_index].get());
    commands.setViewports(RenderViewport(0.0f, 0.0f, float(fb_width), float(fb_height)));
    commands.setScissors(RenderRect(0, 0, int32_t(fb_width), int32_t(fb_height)));
    commands.clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
    if (hd_active) {
        record_hd_into_rect(slot, shown_3d, hd, int(width), rect, fb_width, fb_height);
    } else {
        // The top window's CPU-composite filters.
        const bool supersampled = int(width) > rect.w || int(kHeight) > rect.h;
        const bool box_resolve =
            (g_scaling == NdsScalingFilter::Integer && supersampled) ||
            (g_scaling == NdsScalingFilter::Nearest &&
             int(width) >= 2 * rect.w && int(kHeight) >= 2 * rect.h);
        record_blit(slot, kMain, rect, bilinear && !box_resolve,
                    box_resolve ? kBlitBoxResolve : 0u, fb_width, fb_height);
    }
    if (have_overlay)
        record_blit(slot, kOverlay, rect, bilinear, kBlitKeepAlpha, fb_width,
                    fb_height);
    commands.barriers(RenderBarrierStage::NONE,
                      RenderTextureBarrier(backbuffer, RenderTextureLayout::PRESENT));
    commands.end();

    const RenderCommandList* submit = slot.commands.get();
    RenderCommandSemaphore* wait = slot.acquire.get();
    RenderCommandSemaphore* signal = g_bottom.release_semaphores[image_index].get();
    g_backend.queue->executeCommandLists(&submit, 1, &wait, 1, &signal, 1,
                                         slot.fence.get());
    slot.submitted = true;
    if (ticks) ticks->draw += SDL_GetPerformanceCounter() - start;

    start = SDL_GetPerformanceCounter();
    if (!chain.present(image_index, &signal, 1)) {
        g_bottom.resize_pending = true;
        if (++g_bottom.dropped == 1)
            std::fprintf(stderr, "[plume] bottom present failed (0x%llx)\n",
                         static_cast<unsigned long long>(chain.getLastError()));
    }
    g_bottom.slot = (g_bottom.slot + 1u) % kFramesInFlight;
    wait_slot(g_bottom.slots[g_bottom.slot]);
    const uint64_t present_ticks = SDL_GetPerformanceCounter() - start;
    if (ticks) ticks->swap += present_ticks;

    const uint64_t total = SDL_GetPerformanceCounter() - begin;
    g_bottom.window_ticks += total;
    g_bottom.window_max_ticks = std::max(g_bottom.window_max_ticks, total);
    if (++g_bottom.presented % 600 == 0) {
        const double ms = 1000.0 / double(SDL_GetPerformanceFrequency());
        std::fprintf(stderr, "[plume] bottom: %llu frames, %llu dropped, last 600 "
                             "took %.2f ms avg, %.2f ms max\n",
                     static_cast<unsigned long long>(g_bottom.presented),
                     static_cast<unsigned long long>(g_bottom.dropped),
                     double(g_bottom.window_ticks) * ms / 600.0,
                     double(g_bottom.window_max_ticks) * ms);
        g_bottom.window_ticks = g_bottom.window_max_ticks = 0;
    }
    return true;
}
#endif

void nds_compute_host_stop()
{
    if (g_active) nds_gpu3d_restore_soft_renderer();
    release_backend();
}

bool nds_compute_host_active()
{
    return g_active;
}

NdsGlProc nds_compute_host_gl_proc(const char*)
{
    return nullptr;
}

const char* nds_compute_host_gl_renderer()
{
    return g_renderer_name;
}

const char* nds_compute_host_gl_vendor()
{
    return g_vendor_name;
}

const char* nds_compute_host_gl_version()
{
    return g_api_version;
}
