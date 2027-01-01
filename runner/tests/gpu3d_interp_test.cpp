// The halfway images made on a thread of their own, from the swap on, against
// the same images made in the VBlank: same lists, whatever the game's pace and
// whoever asks first. Build with -fsanitize=thread as well.
#include "gpu3d_interp.h"

#include "GPU.h"
#include "NDS.h"
#include "Platform.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <new>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

namespace melonDS {
void NDS::SetIRQ(u32, u32) {}
void NDS::ClearIRQ(u32, u32) {}
void NDS::CheckDMAs(u32, u32) {}
void NDS::GXFIFOStall() {}
void NDS::GXFIFOUnstall() {}
bool GPU::MakeVRAMFlat_TextureCoherent(NonStupidBitField<1024>&) noexcept { return false; }
bool GPU::MakeVRAMFlat_TexPalCoherent(NonStupidBitField<256>&) noexcept { return false; }
namespace Platform {
void Log(LogLevel, const char*, ...) {}
struct Thread {};
struct Semaphore {};
Thread* Thread_Create(std::function<void()>) { throw std::runtime_error("unexpected renderer thread"); }
void Thread_Free(Thread*) {}
void Thread_Wait(Thread*) {}
Semaphore* Semaphore_Create() { return new Semaphore; }
void Semaphore_Free(Semaphore* s) { delete s; }
void Semaphore_Reset(Semaphore*) {}
void Semaphore_Wait(Semaphore*) {}
void Semaphore_Post(Semaphore*, int) {}
}  // namespace Platform
}  // namespace melonDS

namespace {
using melonDS::GPU3D;
using melonDS::Polygon;

constexpr int32_t kOne = 0x1000;

void cmd(GPU3D& g, uint8_t op, std::vector<uint32_t> params) {
    if (params.empty()) params.push_back(0);
    g.ExecuteReplayCommand(op, params.data(), uint32_t(params.size()));
}

// `models` triangles of different shapes, each moved and turned a little.
void draw(GPU3D& g, int models, int32_t at) {
    cmd(g, 0x60, {0xBFFF0000u});
    cmd(g, 0x10, {0});
    cmd(g, 0x15, {});
    cmd(g, 0x29, {0x001F00C0u});
    for (int i = 0; i < models; ++i) {
        cmd(g, 0x10, {2});
        cmd(g, 0x15, {});
        cmd(g, 0x1C, {uint32_t(at + i * 64), uint32_t(at / 2 - i * 32), 0});
        cmd(g, 0x40, {0});
        const uint32_t size = 0x200u + uint32_t(i % 7) * 0x40u;
        cmd(g, 0x23, {0, 0});
        cmd(g, 0x23, {size, 0});
        cmd(g, 0x23, {size << 16, 0});
        cmd(g, 0x41, {});
    }
}

uint64_t hash_list(Polygon* const* list, uint32_t count) {
    uint64_t h = 1469598103934665603ull ^ count;
    for (uint32_t i = 0; i < count; ++i)
        for (uint32_t v = 0; v < list[i]->NumVertices; ++v)
            for (const int32_t x : list[i]->Vertices[v]->HiresPosition)
                h = (h ^ uint32_t(x)) * 1099511628211ull;
    return h;
}

// What was on show after each VBlank of a random play session.
std::vector<uint64_t> play(bool threaded, uint32_t seed, NdsGxInterpTarget target,
                           NdsGxInterpStats* total) {
    std::mt19937 random(seed);
    const auto pick = [&](int n) { return int(random() % uint32_t(n)); };
    // Zeroed first: the engine reads registers that only a game sets. Always
    // the same place: the interpolation keeps a reference to its one NDS.
    static void* const memory = ::operator new(sizeof(melonDS::NDS), std::align_val_t{64});
    std::memset(memory, 0, sizeof(melonDS::NDS));
    melonDS::NDS& nds = *new (memory) melonDS::NDS;
    GPU3D& g = nds.GPU.GPU3D;
    g.Reset();
    g.SetEnabled(true, true);
    nds_gx_interp_reset();
    nds_gx_interp_set_threaded(threaded);
    std::vector<uint64_t> shown;
    int32_t at = -kOne / 2;
    int gap = 2, wait = 0, models = 40;
    bool active = true;
    std::thread drawing;
    const auto vblank = [&] {
        if (drawing.joinable()) drawing.join();
        const bool flushed = g.FlushRequest != 0, same = flushed && pick(20) == 0;
        const bool rendering = !flushed || pick(30) != 0;
        g.SetEnabled(true, rendering);
        g.VBlank();
        g.SetEnabled(true, true);
        NdsGxInterpStats stats;
        nds_gx_interp_after_vblank(g, nds, active, target, flushed, flushed && rendering,
                                   flushed && !same, &stats);
        total->images += stats.images;
        total->skipped += stats.skipped;
    };
    for (int frame = 0; frame < 400; ++frame) {
        if (pick(60) == 0) gap = 1 + pick(5);
        if (pick(90) == 0) active = !active;
        if (pick(120) == 0) models = 1 + pick(60);
        // Some swaps are sent before the last image was drawn, some after.
        const bool late = pick(2) != 0;
        const auto game = [&] {
            if (wait-- > 0) return;
            wait = gap - 1;
            at += pick(40) == 0 ? kOne * 20 : pick(30);
            if (at > kOne / 2) at = -kOne / 2;
            draw(g, models, at);
            cmd(g, 0x50, {0});
        };
        vblank();
        shown.push_back(0);
        drawing = std::thread([&g, out = &shown.back()] {
            Polygon* const* list = g.RenderPolygonRAM.data();
            uint32_t count = g.RenderNumPolygons;
            nds_gx_interp_presented(&list, &count);
            *out = hash_list(list, count);
        });
        if (late) drawing.join();
        if (pick(100) == 0) {
            if (drawing.joinable()) drawing.join();
            // Callers of a reset replace the engine's list as well.
            nds_gx_interp_show_real(g);
            if (pick(2)) nds_gx_interp_reset();
        }
        game();
        if (drawing.joinable()) drawing.join();  // `shown` may move
    }
    nds_gx_interp_reset();
    // Turned off: that lets go of this engine.
    nds_gx_interp_after_vblank(g, nds, false, target, false, false, false, nullptr);
    nds_gx_interp_set_threaded(false);
    nds.~NDS();
    return shown;
}
}  // namespace

int main() {
    int failed = 0;
    uint64_t images = 0;
    for (const auto target : {NdsGxInterpTarget::Presentation, NdsGxInterpTarget::RenderList}) {
        for (uint32_t seed = 1; seed <= 8; ++seed) {
            NdsGxInterpStats direct_stats, stats;
            const auto direct = play(false, seed, target, &direct_stats);
            const auto threaded = play(true, seed, target, &stats);
            size_t first = 0;
            while (first < direct.size() && direct[first] == threaded[first]) ++first;
            images += stats.images;
            // An image is counted once collected: one VBlank later at most.
            const auto more = std::max(stats.images, direct_stats.images);
            const auto less = std::min(stats.images, direct_stats.images);
            if (first != direct.size() || more - less > 1) {
                std::fprintf(stderr, "seed %u target %d: differs at frame %zu (%llu, %llu halfway)\n",
                             seed, int(target), first, (unsigned long long)direct_stats.images,
                             (unsigned long long)stats.images);
                ++failed;
            }
        }
    }
    if (images < 400) {
        std::fprintf(stderr, "only %llu halfway images made\n", (unsigned long long)images);
        ++failed;
    }
    if (!failed) std::puts("gpu3d_interp_test: all passed");
    return failed != 0;
}
