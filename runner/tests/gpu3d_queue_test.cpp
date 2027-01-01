// The geometry thread (gpu3d_queue.h) must leave the 3D engine exactly as
// running each command at once does: the same random commands to two engines,
// compared by their whole saved state and by every GXSTAT and matrix read.
#include "gpu3d_queue.h"

#include "NDS.h"
#include "Platform.h"
#include "Savestate.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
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
uint64_t g_unsynced = 0;  // GXSTAT reads answered while commands wait
uint64_t g_matrices = 0;  // matrix registers, likewise
uint64_t g_boxes[2] = {};  // box test results seen without a sync
uint64_t g_polygons = 0;  // compared, to know the test drew something

std::vector<uint8_t> state_of(GPU3D& g3) {
    // Commands on their own port go through the empty pipe and leave their
    // bytes there; the queue goes past it.
    if (g3.CmdPIPE.IsEmpty()) g3.CmdPIPE = {};
    // ProjectVertex leaves the hi-res position of a vertex with W zero unset,
    // and it holds what was in memory: no two runs agree on it.
    for (uint32_t i = 0; i < g3.NumVertices; ++i) {
        melonDS::Vertex& v = g3.CurVertexRAM[i];
        if (v.Position[3] == 0) v.HiresPosition[0] = v.HiresPosition[1] = 0;
    }
    melonDS::Savestate state;
    g3.DoSavestate(&state);
    state.Finish();
    const auto* at = static_cast<const uint8_t*>(state.Buffer());
    std::vector<uint8_t> out(at, at + state.Length());
    // The image so far, which the state leaves out.
    const auto add = [&out](const auto& value) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof value);
    };
    for (uint32_t i = 0; i < g3.NumVertices; ++i) {
        const melonDS::Vertex& v = g3.CurVertexRAM[i];
        add(v.Position); add(v.Color); add(v.TexCoords); add(v.Clipped);
        add(v.FinalPosition); add(v.FinalColor); add(v.HiresPosition);
    }
    for (uint32_t i = 0; i < g3.NumPolygons; ++i) {
        const melonDS::Polygon& poly = g3.CurPolygonRAM[i];
        add(poly.NumVertices); add(poly.Attr); add(poly.TexParam);
        add(poly.TexPalette); add(poly.FacingView); add(poly.Translucent);
        add(poly.YTop); add(poly.YBottom); add(poly.SortKey);
        for (uint32_t v = 0; v < poly.NumVertices; ++v) {
            add(uint32_t(poly.Vertices[v] - g3.CurVertexRAM));
            add(poly.FinalZ[v]); add(poly.FinalW[v]);
        }
    }
    g_polygons += g3.NumPolygons;
    return out;
}

void settle(GPU3D& g3) {
    while (!g3.CmdPIPE.IsEmpty() && !g3.FlushRequest) g3.ExecuteCommand();
    nds_gx_settle_timing(g3);
}

struct Commands {
    std::mt19937& rng;
    std::vector<uint32_t> words;
    uint32_t parameter(uint32_t op) {
        switch (op) {
        // A mode, or the title's mark on its UI.
        case 0x10: return rng() % 4u ? rng() & 3u : melonDS::kUiMarkOff | (rng() & 1u);
        case 0x12: return rng() & 0x3Fu;
        // 31 is an error (and past the stack's end), once in a while.
        case 0x13: case 0x14: return rng() % 31u;
        case 0x29: return 0x001F00C0u | (rng() & 0x3F00000Fu);
        case 0x40: return rng() & 3u;
        case 0x60: return 0xBFFF0000u;
        case 0x23: case 0x24: case 0x25: case 0x26: case 0x27: case 0x28:
            return rng() & 0x0FFF0FFFu;
        case 0x70: return rng() & (rng() % 2u ? 0x0FFF0FFFu : 0x007F007Fu);
        default: return op < 0x20u ? (rng() & 0x1FFFu) : rng();
        }
    }
    // A packed word and its parameters.
    void group() {
        static constexpr uint8_t kOps[] = {
            0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A,
            0x1B, 0x1C, 0x20, 0x21, 0x22, 0x23, 0x23, 0x23, 0x24, 0x24, 0x25,
            0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x30, 0x31, 0x32, 0x33, 0x34,
            0x40, 0x40, 0x41, 0x60, 0x70, 0x71, 0x72, 0x15, 0x1C, 0x00};
        uint32_t packed = 0;
        std::vector<uint32_t> params;
        for (uint32_t i = 0, n = 1u + rng() % 4u; i < n; ++i) {
            const uint32_t op = kOps[rng() % std::size(kOps)];
            packed |= op << (8u * i);
            for (uint32_t p = GPU3D::CommandParamCounts()[op]; p--;)
                params.push_back(parameter(op));
        }
        words.push_back(packed);
        words.insert(words.end(), params.begin(), params.end());
    }
};

bool run(uint32_t seed, uint64_t* total, uint64_t* on_worker) {
    std::mt19937 rng(seed);
    auto direct = std::make_unique<melonDS::NDS>();
    auto queued = std::make_unique<melonDS::NDS>();
    GPU3D& a = direct->GPU.GPU3D;
    GPU3D& b = queued->GPU.GPU3D;
    for (GPU3D* g : {&a, &b}) { g->Reset(); g->SetEnabled(true, true); }
    NdsGxQueue queue(b);
    queue.set_threaded(true);
    const auto send = [&](const uint32_t* words, uint32_t count) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(words);
        for (uint32_t done = 0; done < count && !a.FlushRequest;) {
            done += a.RunGXFIFOWords(bytes + done * 4u, count - done);
            nds_gx_settle_timing(a);
        }
        uint32_t done = queue.words(bytes, count);
        if (done == count) return;
        queue.sync();
        while (done < count && !b.FlushRequest) {
            done += b.RunGXFIFOWords(bytes + done * 4u, count - done);
            nds_gx_settle_timing(b);
        }
    };
    for (int frame = 0; frame < 60; ++frame) {
        // The view: native, wide and tall, or widened by the guest.
        queue.sync();
        for (GPU3D* g : {&a, &b}) {
            g->SetRenderWidth(frame % 3 ? 342u : 256u);
            g->SetRenderHeight(frame % 4 == 1 ? 256u : 192u);
            g->SetGuestWideProjection(frame % 5 == 1);
        }
        for (int batch = 0; batch < 120; ++batch) {
            Commands c{rng, {}};
            for (uint32_t n = 1u + rng() % 12u; n--;) c.group();
            // In pieces that need not end with a command.
            for (uint32_t at = 0; at < c.words.size();) {
                const uint32_t n = std::min<uint32_t>(
                    1u + rng() % 40u, uint32_t(c.words.size()) - at);
                send(c.words.data() + at, n);
                at += n;
                if (rng() % 64u == 0u) queue.sync();
            }
            if (rng() % 4u == 0u) {  // a whole command on its own port
                static constexpr uint8_t kPorts[] = {
                    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19,
                    0x1A, 0x1B, 0x1C, 0x23, 0x29, 0x40, 0x60, 0x70};
                const uint32_t op = kPorts[rng() % std::size(kPorts)];
                const uint32_t wanted = GPU3D::CommandParamCounts()[op];
                for (uint32_t i = 0; i < std::max(1u, wanted); ++i) {
                    const uint32_t value = c.parameter(op);
                    a.Write32(0x04000400u + op * 4u, value);
                    settle(a);
                    if (!queue.port(op, value)) {
                        b.Write32(0x04000400u + op * 4u, value);
                        settle(b);
                    }
                    if (rng() % 32u == 0u) queue.sync();
                }
            }
            if (rng() % 4u == 0u) {  // a command's own port
                const uint32_t value = rng() & 0x0FFF0FFFu;
                const uint32_t op = 0x24u + rng() % 5u;
                a.Write32(0x04000400u + op * 4u, value);
                settle(a);
                if (!queue.port(op, value)) {
                    b.Write32(0x04000400u + op * 4u, value);
                    settle(b);
                }
            }
            if (rng() % 6u == 0u) {  // GXSTAT: acknowledge, interrupt mode
                const uint32_t value = rng() & 0xC0008000u;
                a.Write32(0x04000600u, value);
                if (!queue.write_status(value)) b.Write32(0x04000600u, value);
            }
            if (rng() % 2u == 0u) {
                uint32_t got;
                if (queue.status(&got)) {
                    ++g_unsynced;
                    ++g_boxes[(got >> 1) & 1u];
                } else {
                    queue.sync();
                    got = b.Read32(0x04000600u);
                }
                if (got != a.Read32(0x04000600u)) {
                    std::printf("seed %u: GXSTAT differs\n", seed);
                    return false;
                }
            }
            if (rng() % 2u == 0u) {  // the clip and vector matrix
                for (uint32_t addr = 0x04000640u; addr < 0x040006A4u; addr += 4u) {
                    uint32_t got;
                    if (queue.matrix(addr, &got)) {
                        ++g_matrices;
                    } else {
                        queue.sync();
                        got = b.Read32(addr);
                    }
                    if (got != a.Read32(addr)) {
                        std::printf("seed %u: matrix register %08X differs\n", seed, addr);
                        return false;
                    }
                }
            }
            if (rng() % 30u == 0u) {
                queue.sync();
                if (state_of(a) != state_of(b)) {
                    std::printf("seed %u frame %d: the engine differs\n", seed, frame);
                    return false;
                }
            }
        }
        const uint32_t swap[] = {0x50u, uint32_t(rng() & 3u)};
        send(swap, 2);
        queue.sync();
        if (!a.FlushRequest || !b.FlushRequest || state_of(a) != state_of(b)) {
            std::printf("seed %u frame %d: the engine differs at the swap\n", seed, frame);
            return false;
        }
        a.VBlank();
        b.VBlank();
        if (a.RenderNumPolygons != b.RenderNumPolygons) return false;
    }
    const NdsGxQueue::Stats stats = queue.stats();
    *total += stats.queued;
    *on_worker += stats.queued - stats.inline_run;
    return true;
}
}  // namespace

int main() {
    uint64_t total = 0, on_worker = 0;
    for (uint32_t seed = 1; seed <= 12; ++seed)
        if (!run(seed, &total, &on_worker)) return 1;
    std::printf("%llu words the same, %llu%% of them on the thread, "
                "%llu polygons compared, %llu status reads (box in view %llu, "
                "not %llu) and %llu matrix words without a sync\n",
                (unsigned long long)total,
                (unsigned long long)(100u * on_worker / total),
                (unsigned long long)g_polygons, (unsigned long long)g_unsynced,
                (unsigned long long)g_boxes[1], (unsigned long long)g_boxes[0],
                (unsigned long long)g_matrices);
    return on_worker * 20u > total && g_unsynced > 1000u && g_matrices > 10000u &&
                   g_boxes[0] > 100u && g_boxes[1] > 100u && g_polygons > 10000u ? 0 : 1;
}
