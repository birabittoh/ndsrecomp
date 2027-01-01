/*
    Copyright 2016-2024 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#ifndef GPU3D_H
#define GPU3D_H

#include <array>
#include <memory>

#include "Savestate.h"
#include "FIFO.h"
#include "GPU3D_ProjectionCache.h"

namespace melonDS
{

// Polygon and vertex RAM, per bank. The DS holds 2048 polygons and 6144
// vertices a frame and drops what does not fit; this engine keeps
// kMaxPolygons / kMaxVertices, so a title that draws more models than the
// DS could (inn guests as live models) still gets all of them. The RAM_COUNT
// register still reports at most the DS's numbers.
constexpr u32 kHwPolygons = 2048;
constexpr u32 kHwVertices = 6144;
constexpr u32 kMaxPolygons = kHwPolygons * 4;
constexpr u32 kMaxVertices = kHwVertices * 4;

// Texture pages: a title's own copy of one model's texture and palette
// bytes, for models that share the same texture VRAM (several inn guests
// built into the same slots). Page n (1..kTexPages-1) holds a texture range
// and a palette range; a polygon whose POLYGON_ATTR carries n in bits 21-23
// and 30-31 (bits the DS ignores) reads those ranges from the page and the
// rest from VRAM. Page 0 is none.
constexpr u32 kTexPages = 32;
constexpr u32 kTexPageTexBytes = 128 * 1024;
constexpr u32 kTexPagePalBytes = 32 * 1024;
constexpr u32 kTexPageBytes = kTexPageTexBytes + kTexPagePalBytes;
constexpr u32 TexPageOfAttr(u32 attr) { return ((attr >> 21) & 7) | ((attr >> 27) & 0x18); }
constexpr u32 TexPageAttrBits(u32 page) { return ((page & 7) << 21) | ((page & 0x18) << 27); }
constexpr u32 kTexPageAttrMask = TexPageAttrBits(kTexPages - 1);

// A title's mark in POLYGON_ATTR (a bit the DS ignores): while translucent,
// only the nearest of the marked polygons is drawn at each pixel, as if they
// were solid, and not the first of each polygon ID.
constexpr u32 kNearestAttrBit = 1u << 8;
constexpr bool NearestOfAttr(u32 attr)
{
    const u32 alpha = (attr >> 16) & 0x1F;
    return (attr & kNearestAttrBit) && alpha > 0 && alpha < 31 && (attr & 0x30) != 0x30;
}

// A title's mark on the polygons of its UI (text boxes, buttons it draws with
// the 3D engine), for a presenter that draws them at the window's resolution
// instead of the 3D's. MTX_MODE with one of these values, which no game
// writes, changes no matrix mode: it starts or ends the marking. The swap ends
// it too. Marked polygons carry kUiAttrBit in Polygon::Attr (a bit the DS
// ignores).
constexpr u32 kUiMarkOff = 0x55494D00;
constexpr u32 kUiMarkOn = kUiMarkOff | 1u;
constexpr bool IsUiMark(u32 mtx_mode) { return (mtx_mode & ~1u) == kUiMarkOff; }
constexpr u32 kUiAttrBit = 1u << 10;
class GPU;

struct Vertex
{
    s32 Position[4];
    s32 Color[3];
    s16 TexCoords[2];

    bool Clipped;

    // final vertex attributes.
    // allows them to be reused in polygon strips.

    s32 FinalPosition[2];
    s32 FinalColor[3];

    // hi-res position (4-bit fractional part)
    // TODO maybe: hi-res color? (that survives clipping)
    s32 HiresPosition[2];

    void DoSavestate(Savestate* file) noexcept;
};

struct Polygon
{
    Vertex* Vertices[10];
    u32 NumVertices;

    s32 FinalZ[10];
    s32 FinalW[10];
    // Host-only, not hardware state and not serialized: FinalZ without the
    // 15-bit rounding, same 24-bit scale (see SubmitPolygon).
    s32 HiresZ[10];
    bool WBuffer;

    u32 Attr;
    u32 TexParam;
    u32 TexPalette;

    bool Degenerate;

    bool FacingView;
    bool Translucent;
    bool PerspectiveProjection = false;

    bool IsShadowMask;
    bool IsShadow;

    int Type; // 0=regular 1=line

    u32 VTop, VBottom; // vertex indices
    s32 YTop, YBottom; // Y coords
    s32 XTop, XBottom; // associated X coords

    u32 SortKey;

    void DoSavestate(Savestate* file) noexcept;
};

class Renderer3D;
class NDS;

class GPU3D
{
public:
    GPU3D(melonDS::NDS& nds, std::unique_ptr<Renderer3D>&& renderer = nullptr) noexcept;
    ~GPU3D() noexcept = default;
    void Reset() noexcept;

    void DoSavestate(Savestate* file) noexcept;

    void SetEnabled(bool geometry, bool rendering) noexcept;

    void ExecuteCommand() noexcept;
    // Host-only replay: runs one whole command on this instance's geometry
    // state, bypassing the FIFO, so no IRQ, DMA or stall reaches the NDS.
    // For a second, private GPU3D that redraws recorded command streams.
    void ExecuteReplayCommand(u32 command, const u32* params, u32 count) noexcept;
    // Host-only, not hardware state: sees each command with all its
    // parameters as it executes (count is the command's parameter count).
    using CommandObserver = void (*)(void* context, u32 command, const u32* params, u32 count);
    CommandObserver ExecObserver = nullptr;
    // Host-only counters, not hardware state and not serialized: packed
    // GXFIFO words received, entries entering the FIFO/PIPE (or stall
    // queue), and entries executed from the FIFO.
    u64 HostGXFIFOWords = 0;
    u64 HostFIFOWrites = 0;
    u64 HostFIFOExecuted = 0;
    void* ExecObserverContext = nullptr;

    s32 CyclesToRunFor() const noexcept;
    void Run() noexcept;
    void CheckFIFOIRQ() noexcept;
    void CheckFIFODMA() noexcept;

    void VCount144(GPU& gpu) noexcept;
    void VBlank() noexcept;
    void VCount215(GPU& gpu) noexcept;

    void RestartFrame(GPU& gpu) noexcept;
    void Stop(const GPU& gpu) noexcept;

    void SetRenderXPos(u16 xpos) noexcept;
    [[nodiscard]] u16 GetRenderXPos() const noexcept { return RenderXPos; }
    void SetRenderWidth(u32 width) noexcept;
    // The view's width in LCD columns, up to MaxViewWidth; the lines the
    // renderers draw are at most MaxLineWidth wide, a wider view squeezed
    // into them (as a taller one is into 192 lines).
    static constexpr u32 MaxLineWidth = 448;
    // The widest view the 1/16 pixel positions of 448 lines still resolve
    // column by column (448 * 16).
    static constexpr u32 MaxViewWidth = MaxLineWidth * 16;
    // The same down a taller view's 192 lines (192 * 16).
    static constexpr u32 MaxViewHeight = 192 * 16;
    [[nodiscard]] static constexpr u32 LineWidth(u32 view) noexcept
    { return view < MaxLineWidth ? view : MaxLineWidth; }
    [[nodiscard]] u32 GetRenderWidth() const noexcept { return LineWidth(RenderWidth); }
    [[nodiscard]] u32 GetRenderViewWidth() const noexcept { return RenderWidth; }
    // A new width for the frames to come, taken at the next buffer swap so a
    // render list is always projected and drawn at one width (0 = none).
    void RequestRenderWidth(u32 width) noexcept;
    // The width the renderer draws the current frame at: the one the shown
    // render list was projected at, latched at VCount215.
    [[nodiscard]] u32 GetShownWidth() const noexcept { return LineWidth(ShownWidth); }
    [[nodiscard]] u32 GetShownViewWidth() const noexcept { return ShownWidth; }
    void LatchShownWidth() noexcept;
    // The same for a taller view (Ver+): above 192, full-screen viewports
    // take a taller vertical field of view, squeezed into the 192 lines;
    // a presenter with a raster of its own stretches it back. 192 is native.
    void RequestRenderHeight(u32 height) noexcept;
    [[nodiscard]] u32 GetRenderHeight() const noexcept { return RenderHeight; }
    [[nodiscard]] u32 GetShownHeight() const noexcept { return ShownHeight; }
    // At once, as SetRenderWidth (a replayed image's height).
    void SetRenderHeight(u32 height) noexcept;
    void SetGuestWideProjection(bool enable) noexcept;
    [[nodiscard]] bool GetGuestWideProjection() const noexcept { return GuestWideProjection; }
    [[nodiscard]] bool RenderFrameHasPerspectiveProjection() const noexcept;
    u32* GetLine(int line) noexcept;
    const u32* GetAttrLine(int line) noexcept;

    void WriteToGXFIFO(u32 val) noexcept;
    // Native ingress supplies predecoded packed words; effects still enter
    // the ordinary FIFO and execute through the unchanged geometry engine.
    static const u8* CommandParamCounts() noexcept;
    // Host: runs packed GXFIFO words at once, without the FIFO between them.
    // Only for an idle engine: FIFO and pipe empty, no swap pending. Returns
    // the words taken, fewer than count when a SwapBuffers came up; what
    // followed it in its word is queued.
    u32 RunGXFIFOWords(const u8* data, u32 count) noexcept;
    // The same, and one write to a command's port, without telling the NDS
    // (FIFO IRQ and DMA): the caller does, so another thread may run them.
    u32 RunQueuedWords(const u8* data, u32 count) noexcept;
    void RunQueuedCommand(u32 command, u32 val) noexcept;
    // BOX_TEST's answer, from what it depends on alone.
    struct BoxView
    {
        u32 PolygonAttr;      // as of the last BEGIN_VTXS
        const u32* Viewport;  // GPU3D's six words
        u32 Width, Height;    // the 3D view's
        bool GuestWide;
    };
    [[nodiscard]] static bool BoxInView(const s32* clip, const u32* params, const BoxView& view) noexcept;
    void WriteDecodedGXFIFO(u32 value, const u8* commands, u32 count) noexcept;
    ProjectionCache NativeProjectionCache;
    void ProjectVertex(Vertex* vertex) noexcept;

    [[nodiscard]] bool IsRendererAccelerated() const noexcept;
    [[nodiscard]] Renderer3D& GetCurrentRenderer() noexcept { return *CurrentRenderer; }
    [[nodiscard]] const Renderer3D& GetCurrentRenderer() const noexcept { return *CurrentRenderer; }
    void SetCurrentRenderer(std::unique_ptr<Renderer3D>&& renderer) noexcept;

    u8 Read8(u32 addr) noexcept;
    u16 Read16(u32 addr) noexcept;
    u32 Read32(u32 addr) noexcept;
    void Write8(u32 addr, u8 val) noexcept;
    void Write16(u32 addr, u16 val) noexcept;
    void Write32(u32 addr, u32 val) noexcept;
    void Blit(const GPU& gpu) noexcept;
private:
    melonDS::NDS& NDS;
    typedef union
    {
        u64 _contents;
        struct
        {
            u32 Param;
            // FIFO snapshots copy the full eight-byte entry. A byte command
            // left three host-padding bytes undefined at every producer.
            u32 Command;
        };

    } CmdFIFOEntry;
    static_assert(sizeof(CmdFIFOEntry) == sizeof(u64));
    // One 8-byte value, so producers and the FIFO move an entry in a
    // register instead of two 4-byte stores read back as one 8-byte load
    // (a store-forwarding stall on every command word).
    static CmdFIFOEntry MakeCmdFIFOEntry(u32 command, u32 param) noexcept
    {
        CmdFIFOEntry entry;
        entry._contents = (u64(command) << 32) | param;
        return entry;
    }

    void UpdateClipMatrix() noexcept;
    void ResetRenderingState() noexcept;
    void AddCycles(s32 num) noexcept;
    void NextVertexSlot() noexcept;
    void StallPolygonPipeline(s32 delay, s32 nonstalldelay) noexcept;
    void SubmitPolygon() noexcept;
    void ComputeHiresZ(Polygon* poly) const noexcept;
    bool StretchBackdropPolygon(Vertex* verts, int nverts, int clipstart) const noexcept;
    void SubmitVertex() noexcept;
    void CalculateLighting() noexcept;
    void BoxTest(const u32* params) noexcept;
    void PosTest() noexcept;
    void VecTest(u32 param) noexcept;
    void CmdFIFOWrite(CmdFIFOEntry entry) noexcept;
    void CmdFIFOStall(CmdFIFOEntry entry) noexcept;
    CmdFIFOEntry CmdFIFORead() noexcept;
    void ExecuteEntry(CmdFIFOEntry entry) noexcept;
    void FinishWork(s32 cycles) noexcept;
    void VertexPipelineSubmitCmd() noexcept
    {
        // vertex commands 0x24, 0x25, 0x26, 0x27, 0x28
        if (!(VertexSlotsFree & 0x1)) NextVertexSlot();
        else                          AddCycles(1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed6() noexcept
    {
        // commands 0x20, 0x30, 0x31, 0x72 that can run 6 cycles after a vertex
        if (VertexPipeline > 2) AddCycles((VertexPipeline - 2) + 1);
        else                    AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed8() noexcept
    {
        // commands 0x29, 0x2A, 0x2B, 0x33, 0x34, 0x41, 0x60, 0x71 that can run 8 cycles after a vertex
        if (VertexPipeline > 0) AddCycles(VertexPipeline + 1);
        else                    AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed4() noexcept
    {
        // all other commands can run 4 cycles after a vertex
        // no need to do much here since that is the minimum
        AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    std::unique_ptr<Renderer3D> CurrentRenderer = nullptr;

    u16 RenderXPos = 0;
    // Host-only enhanced output width. The hardware-visible viewport and
    // registers remain untouched; 256 is the exact native path.
    u32 RenderWidth = 256;
    // RenderRequestedWidth waits for a swap; RenderBatchWidth is what the
    // latched render list was projected at; ShownWidth what the renderer
    // draws at (see RequestRenderWidth).
    u32 RenderRequestedWidth = 0;
    u32 RenderBatchWidth = 256;
    u32 ShownWidth = 256;
    u32 RenderHeight = 192;
    u32 RenderRequestedHeight = 0;
    u32 RenderBatchHeight = 192;
    u32 ShownHeight = 192;
    // Asserted per frame by the title-patch layer while the guest itself has
    // been patched to build band-wide frusta. Guest screen X 0..256 then
    // already spans RenderWidth, so the host must not rescale clip X on top of
    // it, and every viewport (full or partial) maps linearly across the band.
    bool GuestWideProjection = false;

public:
    FIFO<CmdFIFOEntry, 256> CmdFIFO {};
    FIFO<CmdFIFOEntry, 4> CmdPIPE {};

    FIFO<CmdFIFOEntry, 64> CmdStallQueue {};

    u32 ZeroDotWLimit = 0xFFFFFF;

    u32 GXStat = 0;

    u32 ExecParams[32] {};
    u32 ExecParamCount = 0;

    s32 CycleCount = 0;
    s32 VertexPipeline = 0;
    s32 NormalPipeline = 0;
    s32 PolygonPipeline = 0;
    s32 VertexSlotCounter = 0;
    u32 VertexSlotsFree = 0;

    u32 NumPushPopCommands = 0;
    u32 NumTestCommands = 0;


    u32 MatrixMode = 0;
    bool UiMark = false;  // between kUiMarkOn and kUiMarkOff; host-only

    s32 ProjMatrix[16] {};
    s32 PosMatrix[16] {};
    s32 VecMatrix[16] {};
    s32 TexMatrix[16] {};

    s32 ClipMatrix[16] {};
    bool ClipMatrixDirty = false;

    u32 Viewport[6] {};

    s32 ProjMatrixStack[16] {};
    s32 PosMatrixStack[32][16] {};
    s32 VecMatrixStack[32][16] {};
    s32 TexMatrixStack[16] {};
    s32 ProjMatrixStackPointer = 0;
    s32 PosMatrixStackPointer = 0;
    s32 TexMatrixStackPointer = 0;

    u32 NumCommands = 0;
    u32 CurCommand = 0;
    u32 ParamCount = 0;
    u32 TotalParams = 0;

    bool GeometryEnabled = false;
    bool RenderingEnabled = false;

    u32 DispCnt = 0;
    u8 AlphaRefVal = 0;
    u8 AlphaRef = 0;

    u16 ToonTable[32] {};
    u16 EdgeTable[8] {};

    u32 FogColor = 0;
    u32 FogOffset = 0;
    u8 FogDensityTable[32] {};

    u32 ClearAttr1 = 0;
    u32 ClearAttr2 = 0;

    u32 RenderDispCnt = 0;
    u8 RenderAlphaRef = 0;

    u16 RenderToonTable[32] {};
    u16 RenderEdgeTable[8] {};

    u32 RenderFogColor = 0;
    u32 RenderFogOffset = 0;
    u32 RenderFogShift = 0;
    u8 RenderFogDensityTable[34] {};

    u32 RenderClearAttr1 = 0;
    u32 RenderClearAttr2 = 0;

    bool RenderFrameIdentical = false; // not part of the hardware state, don't serialize
    u32 RenderListSerial = 0; // moves with the polygon list alone, whatever the registers do

    bool AbortFrame = false;

    u64 Timestamp = 0;


    u32 PolygonMode = 0;
    s16 CurVertex[3] {};
    u8 VertexColor[3] {};
    s16 TexCoords[2] {};
    s16 RawTexCoords[2] {};
    s16 Normal[3] {};

    s16 LightDirection[4][3] {};
    s32 SpecRecip[4] {};
    u8 LightColor[4][3] {};
    u8 MatDiffuse[3] {};
    u8 MatAmbient[3] {};
    u8 MatSpecular[3] {};
    u8 MatEmission[3] {};

    bool UseShininessTable = false;
    u8 ShininessTable[128] {};

    u32 PolygonAttr = 0;
    u32 CurPolygonAttr = 0;

    u32 TexParam = 0;
    u32 TexPalette = 0;

    s32 PosTestResult[4] {};
    s16 VecTestResult[3] {};

    Vertex TempVertexBuffer[4] {};
    u32 VertexNum = 0;
    u32 VertexNumInPoly = 0;
    u32 NumConsecutivePolygons = 0;
    Polygon* LastStripPolygon = nullptr;
    u32 NumOpaquePolygons = 0;

    Vertex VertexRAM[kMaxVertices * 2] {};
    Polygon PolygonRAM[kMaxPolygons * 2] {};

    Vertex* CurVertexRAM = nullptr;
    Polygon* CurPolygonRAM = nullptr;
    u32 NumVertices = 0;
    u32 NumPolygons = 0;
    u32 CurRAMBank = 0;

    std::array<Polygon*,kMaxPolygons> RenderPolygonRAM {};
    // Texture pages (see kTexPages). Ranges in bytes of the flat texture /
    // palette memory; TexSize = PalSize = 0 is an unused page. The renderer
    // thread reads them: SetTexPage fills the bytes before the sizes.
    struct TexPage { u32 TexLo = 0, TexSize = 0, PalLo = 0, PalSize = 0; };
    TexPage TexPages[kTexPages] {};
    std::unique_ptr<u8[]> TexPageData;
    u32 TexPageGeneration = 0;
    const u8* TexPageTexture(u32 page) const noexcept { return TexPageData.get() + page * kTexPageBytes; }
    const u8* TexPagePalette(u32 page) const noexcept { return TexPageTexture(page) + kTexPageTexBytes; }
    // Copies the ranges out of `texture` (512 KiB flat) and `palette`
    // (128 KiB flat) into page `page`. False when they do not fit.
    bool SetTexPage(u32 page, u32 texLo, u32 texSize, u32 palLo, u32 palSize,
                    const u8* texture, const u8* palette) noexcept;
    void ClearTexPages() noexcept;
    u32 PolygonFromFile(u32 index, bool sized) noexcept;
    u32 VertexFromFile(u32 index, bool sized) noexcept;
    void UsedRAM(u32 vertices[2], u32 polygons[2]) const noexcept;
    // Host-side diagnostics only (not in savestates).
    u32 RamFullRejects = 0, RamPeakPolygons = 0, RamPeakVertices = 0, RamReportFrames = 0;
    u32 RenderNumPolygons = 0;

    u32 FlushRequest = 0;
    u32 FlushAttributes = 0;
    u32 ScrolledLine[448]; // not part of the hardware state, don't serialize
    u32 ScrolledAttrLine[448]; // host presentation metadata
};

class Renderer3D
{
public:
    virtual ~Renderer3D() = default;

    Renderer3D(const Renderer3D&) = delete;
    Renderer3D& operator=(const Renderer3D&) = delete;

    virtual void Reset(GPU& gpu) = 0;

    // This "Accelerated" flag currently communicates if the framebuffer should
    // be allocated differently and other little misc handlers. Ideally there
    // are more detailed "traits" that we can ask of the Renderer3D type
    const bool Accelerated;

    virtual void VCount144(GPU& gpu) {};
    virtual void Stop(const GPU& gpu) {}
    virtual void RenderFrame(GPU& gpu) = 0;
    virtual void RestartFrame(GPU& gpu) {};
    virtual u32* GetLine(int line) = 0;
    virtual const u32* GetAttrLine(int line) { return nullptr; }
    virtual void SetRenderWidth(u32 width) {}
    virtual void Blit(const GPU& gpu) {};

    virtual void SetupAccelFrame() {}
    virtual void PrepareCaptureFrame() {}
    virtual void BindOutputTexture(int buffer) {}

    virtual bool NeedsShaderCompile() { return false; }
    virtual void ShaderCompileStep(int& current, int& count) {}

protected:
    Renderer3D(bool Accelerated);
};

}

#endif
