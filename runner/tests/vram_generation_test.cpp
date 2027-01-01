// nds_vram_renderer_generation: nothing a 2D engine can see of palette, OAM and
// VRAM changes without its generation moving, and rewriting the same bytes
// does not move it.
#include "../src/vram.h"
#include "../src/gpu2d.h"

#include <array>
#include <cstdint>
#include <cstdio>

std::atomic<uint32_t> nds_gpu2d_jobs_outstanding{0};
std::atomic<uint32_t> nds_gpu2d_staged_captures{0};
void nds_gpu2d_drain(uint32_t) {}
uint16_t nds_powercontrol9() { return 0x8203u; }

namespace {
uint32_t g_state = 12345;
uint32_t random_below(uint32_t n) {
    g_state ^= g_state << 13; g_state ^= g_state >> 17; g_state ^= g_state << 5;
    return g_state % n;
}
// Everything engine e's decoders can read.
uint64_t visible(int e) {
    uint64_t h = 1469598103934665603ull;
    const auto add = [&](uint32_t v) { h = (h ^ v) * 1099511628211ull; };
    for (int i = 0; i < 0x400; ++i) {
        add(nds_vram_renderer_palette(e)[i]);
        add(nds_vram_renderer_oam(e)[i]);
    }
    const uint32_t bg = e ? 0x20000u : 0x80000u, obj = e ? 0x20000u : 0x40000u;
    for (uint32_t a = 0; a < bg; a += 4) add(nds_vram_read_bg(e, a, 4));
    for (uint32_t a = 0; a < obj; a += 4) add(nds_vram_read_obj(e, a, 4));
    for (uint32_t a = 0; a < 0x8000u; a += 4) add(nds_vram_read_bg_extpal(e, a, 4));
    for (uint32_t a = 0; a < 0x2000u; a += 4) add(nds_vram_read_obj_extpal(e, a, 4));
    return h;
}
uint32_t random_address() {
    static constexpr uint32_t kBase[] = {
        0x05000000u, 0x07000000u, 0x06000000u, 0x06200000u, 0x06400000u,
        0x06600000u, 0x06800000u};
    const uint32_t region = random_below(7);
    const uint32_t size = region < 2 ? 0x800u : region == 6 ? 0xA4000u : 0x20000u;
    return kBase[region] + random_below(size);
}
}  // namespace

int main() {
    nds_vram_reset();
    uint64_t seen[2] = {visible(0), visible(1)};
    uint64_t generation[2] = {nds_vram_renderer_generation(0),
                              nds_vram_renderer_generation(1)};
    unsigned changed = 0, still = 0;
    for (int step = 0; step < 1500; ++step) {
        if (random_below(3) == 0) {
            nds_vram_map(random_below(9), static_cast<uint8_t>(
                0x80u | random_below(32) | (random_below(8) ? 0 : 0x00u)));
        } else {
            const uint32_t width = 1u << random_below(3);
            nds_video_write(random_below(8) ? 9 : 7, random_address(),
                            random_below(4) ? random_below(~0u) : 0u, width);
        }
        for (int e = 0; e < 2; ++e) {
            const uint64_t now = visible(e);
            const uint64_t g = nds_vram_renderer_generation(e);
            if (now != seen[e] && g == generation[e]) {
                std::printf("step %d: engine %d changed unnoticed\n", step, e);
                return 1;
            }
            (g == generation[e] ? still : changed)++;
            seen[e] = now;
            generation[e] = g;
        }
    }
    // The same bytes again.
    nds_vram_map(0, 0x81u);
    nds_video_write(9, 0x06000100u, 0x1234u, 2);
    nds_video_write(9, 0x07000010u, 0x55AAu, 2);
    nds_video_write(9, 0x05000010u, 0x1111u, 2);
    const uint64_t before = nds_vram_renderer_generation(0);
    nds_video_write(9, 0x06000100u, 0x1234u, 2);
    nds_video_write(9, 0x07000010u, 0x55AAu, 2);
    nds_video_write(9, 0x05000010u, 0x1111u, 2);
    if (nds_vram_renderer_generation(0) != before) return 2;
    std::printf("moved %u, still %u\n", changed, still);
    return changed && still ? 0 : 3;
}
