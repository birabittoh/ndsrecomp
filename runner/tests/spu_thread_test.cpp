// The mixer's thread (spu.h nds_spu_set_threaded) must not change a sample or
// anything the guest reads back: the same random register traffic, with and
// without it. Sound data does not change while it plays here; on the thread
// it is read up to a millisecond late.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "../src/spu.h"
#include "../src/state.h"

namespace {
std::vector<uint8_t> g_ram(1u << 20);
uint32_t ram_at(uint32_t addr) { return addr & ((1u << 20) - 1u) & ~3u; }
}  // namespace

bool bus_arm7_ram_peek32(uint32_t addr, uint32_t* value) {
    if ((addr >> 24) != 2u) return false;
    std::memcpy(value, &g_ram[ram_at(addr)], 4);
    return true;
}
uint32_t bus_device_read32(int, uint32_t) { return 0u; }
void bus_device_write32(int, uint32_t addr, uint32_t value) {
    if ((addr >> 24) == 2u) std::memcpy(&g_ram[ram_at(addr)], &value, 4);
}

namespace {
struct Result {
    std::vector<int16_t> pcm;
    std::vector<uint32_t> reads;
    std::vector<uint8_t> ram;
};

Result play(uint32_t seed, bool threaded) {
    std::mt19937 rng(seed);
    for (uint8_t& b : g_ram) b = static_cast<uint8_t>(rng());
    nds_spu_reset();
    nds_spu_set_threaded(threaded);
    nds_spu_write(0x04000504u, 0x200u, 2);
    nds_spu_write(0x04000500u, 0x807Fu, 2);
    Result out;
    uint64_t cycles = 0;
    std::vector<int16_t> pcm(2048);
    for (int tick = 0; tick < 1500; ++tick) {
        for (uint32_t n = rng() % 6u; n--;) {
            const uint32_t ch = 0x04000400u + (rng() % 16u) * 16u;
            nds_spu_write(ch, 0u, 4);  // stopped first, as a driver does
            nds_spu_write(ch + 4u, 0x02000000u + (rng() & 0x7FFFCu), 4);
            nds_spu_write(ch + 8u, 0xF000u + (rng() & 0xFFFu), 2);
            nds_spu_write(ch + 10u, rng() & 0x3Fu, 2);
            nds_spu_write(ch + 12u, 16u + (rng() & 0x1FFu), 4);
            nds_spu_write(ch, 0x80000000u | (rng() & 0x7F7F837Fu), 4);
        }
        if (rng() % 50u == 0u) {  // sound capture, on and off
            nds_spu_write(0x04000510u, 0x020C0000u, 4);
            nds_spu_write(0x04000514u, 0x100u, 2);
            nds_spu_write(0x04000508u, rng() & 0x8Cu, 1);
        }
        for (uint32_t steps = 1u + rng() % 40u; steps--;) {
            cycles += rng() % 6000u;
            nds_tick_spu(cycles);
        }
        out.reads.push_back(nds_spu_read(0x04000400u + (rng() % 16u) * 16u, 4));
        if (rng() % 4u == 0u)
            for (uint32_t got; (got = nds_spu_read_output(pcm.data(), 1024));)
                out.pcm.insert(out.pcm.end(), pcm.begin(), pcm.begin() + got * 2u);
    }
    for (uint32_t got; (got = nds_spu_read_output(pcm.data(), 1024));)
        out.pcm.insert(out.pcm.end(), pcm.begin(), pcm.begin() + got * 2u);
    nds_spu_set_threaded(false);
    out.ram = g_ram;
    return out;
}
}  // namespace

int main() {
    std::size_t samples = 0, loud = 0;
    for (uint32_t seed = 1; seed <= 6; ++seed) {
        const Result a = play(seed, false), b = play(seed, true);
        if (a.pcm != b.pcm || a.reads != b.reads || a.ram != b.ram) {
            std::printf("seed %u: the thread changed %s\n", seed,
                        a.pcm != b.pcm ? "the sound"
                        : a.reads != b.reads ? "a register" : "captured sound");
            return 1;
        }
        samples += a.pcm.size();
        for (const int16_t v : a.pcm) loud += v > 256 || v < -256;
    }
    std::printf("%zu samples the same (%zu not near silence)\n", samples, loud);
    return loud * 4u > samples ? 0 : 1;
}
