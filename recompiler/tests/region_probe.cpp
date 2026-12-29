// Runs test_regions.py's programs as region code and in the interpreter from
// the same state, and compares registers, flags, RAM and device accesses.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "arm_decode.h"
#include "interpreter.h"
#include "region_runtime.h"
#include "thumb_decode.h"
#include "region_programs.inc"

extern "C" {
ArmCpuState g_cpu;
unsigned long long g_nds_fast_limit, g_runtime_cycles;
uint32_t g_region_epoch = 1u, g_region_xfer[16];
const uint8_t* g_region_rd[2][NDS_REGION_TABLE_SIZE];
uint8_t* g_region_wr[2][NDS_REGION_TABLE_SIZE];
extern const NdsDispatchEntry g_dispatch_regions[];
extern const unsigned g_dispatch_regions_len;
}

namespace {
constexpr uint32_t kExit = 0x02300000u, kStack = 0x02200000u;
std::vector<uint8_t> ram(4u << 20), image;
// The RAM programs work in; it is compared, and restored between runs.
constexpr uint32_t kLo = 0xF0000u, kHi = 0x201000u;
bool wild;  // a stray store elsewhere, code included: the run is skipped
uint64_t log_, rng, jitter_state = 1;
unsigned mode;

uint32_t next(uint64_t& s) {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<uint32_t>(s >> 33);
}
void mix(uint64_t v) { log_ = (log_ ^ v) * 1099511628211ull; }
uint8_t* host(uint32_t a) {
    return a - 0x02000000u < 0x01000000u ? &ram[a & 0x3FFFFFu] : nullptr;
}
uint32_t read(uint32_t a, unsigned w) {
    if (uint8_t* p = host(a)) {
        uint32_t v = 0;
        std::memcpy(&v, p, w);
        return v;
    }
    mix(a); mix(w);
    const uint32_t v = static_cast<uint32_t>(log_ >> 13);
    return w == 4 ? v : v & ((1u << (8 * w)) - 1u);
}
void write(uint32_t a, uint32_t v, unsigned w) {
    if (uint8_t* p = host(a)) {
        wild = wild || (a & 0x3FFFFFu) - kLo >= kHi - kLo;
        std::memcpy(p, &v, w);
        return;
    }
    mix(a); mix(w | 16u); mix(w == 4 ? v : v & ((1u << (8 * w)) - 1u));
}
struct Bus : armv4t::Bus {
    uint8_t read8(uint32_t a) override { return read(a, 1); }
    uint16_t read16(uint32_t a) override { return read(a, 2); }
    uint32_t read32(uint32_t a) override { return read(a, 4); }
    void write8(uint32_t a, uint8_t v) override { write(a, v, 1); }
    void write16(uint32_t a, uint16_t v) override { write(a, v, 2); }
    void write32(uint32_t a, uint32_t v) override { write(a, v, 4); }
} bus;

const NdsDispatchEntry* row(uint32_t pc, unsigned t) {
    unsigned lo = 0, hi = g_dispatch_regions_len;
    while (lo < hi) {
        const unsigned m = (lo + hi) / 2;
        const auto& e = g_dispatch_regions[m];
        if (e.addr < pc || (e.addr == pc && e.thumb < t)) lo = m + 1; else hi = m;
    }
    const auto& e = g_dispatch_regions[lo];
    return lo < g_dispatch_regions_len && e.addr == pc && e.thumb == t ? &e : nullptr;
}
[[noreturn]] void die(const char* what, uint32_t at) {
    std::printf("%s %08X\n", what, at);
    std::exit(1);
}
void stop() {}  // R15 is the exit: the base loop sees it
void rearm() {
    g_nds_fast_limit = mode ? g_runtime_cycles + next(jitter_state) % 60u : ~0ull;
}
}  // namespace

extern "C" {
int nds_region_poll(void) {
    if (!row(g_cpu.R[15], g_cpu.cpsr >> 5 & 1u)) die("poll at no entry", g_cpu.R[15]);
    if (next(jitter_state) % 8u == 0u) ++g_region_epoch;
    rearm();
    return mode == 2 && next(jitter_state) % 3u == 0u;
}
void (*nds_region_resolve(NdsRegionLink* k, uint32_t target))(void) {
    if ((target & ~1u) != g_cpu.R[15] || (target & 1u) != (g_cpu.cpsr >> 5 & 1u))
        die("transfer state", target);
    const NdsDispatchEntry* e = row(target & ~1u, target & 1u);
    if ((target & ~1u) == kExit) return stop;
    if (!e) die("no entry", target);
    k->target = target;
    k->epoch = g_region_epoch;
    return k->fn = e->fn;
}
uint32_t nds_rslow_rd(uint32_t a, uint32_t kind, uint64_t cy) {
    g_runtime_cycles = cy + 1u;
    switch (kind) {
        case NDS_RD32: { const uint32_t v = read(a & ~3u, 4); const unsigned s = (a & 3u) * 8u; return s ? v >> s | v << (32u - s) : v; }
        case NDS_RDU16: {
            const uint32_t v = read(a & ~1u, 2);
            return a & 1u ? v >> 8 | v << 24 : v;
        }
        case NDS_RDS16: return a & 1u ? static_cast<int8_t>(read(a, 1))
                                      : static_cast<int16_t>(read(a, 2));
        case NDS_RDU8: return read(a, 1);
        default: return static_cast<int8_t>(read(a, 1));
    }
}
void nds_rslow_wr(uint32_t a, uint32_t v, uint32_t w, uint64_t cy) {
    g_runtime_cycles = cy + 1u;
    write(a, v, w);
}
void nds_rslow_ldm(uint32_t a, uint32_t n, uint64_t cy) {
    g_runtime_cycles = cy + 1u;
    for (uint32_t i = 0; i < n; ++i) g_region_xfer[i] = read(a + 4 * i, 4);
}
void nds_rslow_stm(uint32_t a, uint32_t n, uint64_t cy) {
    g_runtime_cycles = cy + 1u;
    for (uint32_t i = 0; i < n; ++i) write(a + 4 * i, g_region_xfer[i], 4);
}
void runtime_msr_cpsr(uint32_t v, uint32_t mask) {
    uint32_t bw = 0;
    for (int i = 0; i < 4; ++i) if (mask >> i & 1u) bw |= 0xFFu << (8 * i);
    g_cpu.cpsr = (g_cpu.cpsr & ~bw) | (v & bw);
}
void runtime_unimplemented_op(const char* n, uint32_t pc) { die(n, pc); }
#define ABSENT(name, ...) void name(__VA_ARGS__) { die(#name, g_cpu.R[15]); }
ABSENT(runtime_exception_return, uint32_t)
ABSENT(runtime_restore_cpsr_from_spsr, void)
ABSENT(runtime_msr_spsr, uint32_t, uint32_t)
ABSENT(nds_region_ldm_user, uint32_t, uint32_t)
ABSENT(nds_region_stm_user, uint32_t, uint32_t, uint32_t)
ABSENT(runtime_coproc_write, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)
ABSENT(runtime_coproc_cdp, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t)
uint32_t runtime_coproc_read(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
uint32_t runtime_mrs_spsr(void) { return 0; }
int nds_region_swi(uint32_t) { return 1; }
}

int main(int, char** argv) {
    image.resize(kSize);
    std::FILE* f = std::fopen(argv[1], "rb");
    if (!f || std::fread(image.data(), 1, kSize, f) != kSize) return 2;
    const uint32_t bases[] = {0x02100000u, 0x02100FF0u, 0x02103FF4u, 0x02107FE8u,
                              0x02110000u, 0x02114000u, 0x04000180u, 0x06800000u,
                              0x02500020u, 0x02120ABCu, 0x02123FFCu};
    std::vector<uint8_t> start(ram.size()), want;
    uint64_t seed = 99;
    for (uint32_t i = 0x100000; i < 0x130000; ++i) start[i] = next(seed);
    std::memcpy(&start[kBase & 0x3FFFFFu], image.data(), kSize);
    unsigned long steps = 0, runs = 0, bad = 0, skipped = 0;
    const unsigned count = sizeof programs / sizeof programs[0];
    ram = start;
    want.resize(kHi - kLo);
    for (unsigned p = 0; p < count; ++p) for (unsigned round = 0; round < kRounds; ++round) {
        rng = p * 1000003ull + round + 1u;
        ArmCpuState init{};
        for (int i = 0; i < 7; ++i)
            init.R[i] = next(rng) % 3u ? next(rng) << 1 ^ next(rng) : next(rng) & 0x3Fu;
        // A Thumb program's base register is r6.
        for (int i : {6, 8, 9, 10, 11, 12})
            init.R[i] = bases[next(rng) % 11u] + (next(rng) % 3u ? 0u : next(rng) % 32u);
        init.R[13] = kStack;
        init.R[14] = kExit;
        init.R[15] = programs[p] & ~1u;
        init.cpsr = 0x1Fu | next(rng) << 28 | (programs[p] & 1u) << 5;

        armv4t::CPUState ic{};
        std::memcpy(ic.R, init.R, sizeof init.R);
        ic.cpsr.n = init.cpsr >> 31; ic.cpsr.z = init.cpsr >> 30 & 1u;
        ic.cpsr.c = init.cpsr >> 29 & 1u; ic.cpsr.v = init.cpsr >> 28 & 1u;
        ic.cpsr.t = init.cpsr >> 5 & 1u; ic.thumb = ic.cpsr.t;
        ic.cpsr.mode = static_cast<decltype(ic.cpsr.mode)>(0x1F);
        log_ = 1469598103934665603ull;
        bool ran = false;
        wild = false;
        for (unsigned n = 0; n < 20000u; ++n) {
            const uint32_t pc = ic.R[15];
            if ((pc & ~1u) == kExit) { ran = true; break; }
            if (wild || pc - kBase >= kSize) break;
            uint32_t raw;
            std::memcpy(&raw, &ram[pc & 0x3FFFFFu], 4);
            const armv4t::Instr i = ic.cpsr.t
                ? armv4t::ThumbDecoder::decode(static_cast<uint16_t>(raw), pc)
                : armv4t::ArmDecoder::decode(raw, pc);
            const auto r = armv4t::Interpreter::step(ic, bus, i);
            if (r != armv4t::Interpreter::Result::Normal &&
                r != armv4t::Interpreter::Result::Branched)
                die("interpreter stopped", pc);
            ++steps;
        }
        if (!ran) {
            ++skipped;
            ram = start;
            continue;
        }
        const uint64_t want_log = log_;
        const uint32_t want_cpsr = uint32_t(ic.cpsr.n) << 31 | uint32_t(ic.cpsr.z) << 30 |
            uint32_t(ic.cpsr.c) << 29 | uint32_t(ic.cpsr.v) << 28 | uint32_t(ic.cpsr.q) << 27 |
            uint32_t(ic.cpsr.i) << 7 | uint32_t(ic.cpsr.f) << 6 | uint32_t(ic.cpsr.t) << 5 | 0x1Fu;
        std::memcpy(want.data(), &ram[kLo], kHi - kLo);

        for (mode = 0; mode < 3; ++mode) {
            std::memcpy(&ram[kLo], &start[kLo], kHi - kLo);
            // Pages a store must be seen on, and ones not mapped at all.
            for (uint32_t a = 0x02000000u; a < 0x03000000u; a += 4096u) {
                if (a % 16384u == 0u)
                    g_region_rd[0][a >> 14] = (a >> 14) % 5u == mode ? nullptr : host(a) - a;
                g_region_wr[0][a >> 12] = (a >> 12) % 7u == mode ? nullptr : host(a) - a;
            }
            g_cpu = init;
            g_runtime_cycles = 1000u;
            log_ = 1469598103934665603ull;
            rearm();
            for (unsigned n = 0; g_cpu.R[15] != kExit; ++n) {
                const NdsDispatchEntry* e = row(g_cpu.R[15], g_cpu.cpsr >> 5 & 1u);
                if (!e) die("dispatched to no entry", g_cpu.R[15]);
                if (n > 200000u) die("region code does not end", init.R[15]);
                e->fn();
            }
            ++runs;
            bool same = log_ == want_log && (g_cpu.cpsr & ~0x07000000u) == want_cpsr &&
                        !std::memcmp(want.data(), &ram[kLo], kHi - kLo);
            for (int i = 0; i < 15; ++i) same = same && g_cpu.R[i] == ic.R[i];
            if (!same && ++bad <= 5) {
                std::printf("program %u at %08X round %u mode %u: cpsr %08X want %08X%s%s\n",
                            p, programs[p], round, mode, g_cpu.cpsr, want_cpsr,
                            log_ == want_log ? "" : ", device accesses",
                            std::memcmp(want.data(), &ram[kLo], kHi - kLo) ? ", RAM" : "");
                for (int i = 0; i < 15; ++i)
                    if (g_cpu.R[i] != ic.R[i])
                        std::printf("  r%d %08X want %08X\n", i, g_cpu.R[i], ic.R[i]);
            }
        }
        std::memcpy(&ram[kLo], &start[kLo], kHi - kLo);
    }
    std::printf("%lu runs, %lu interpreted instructions, %lu skipped, %lu differ\n", runs, steps,
                skipped, bad);
    return bad != 0 || skipped > runs / 20u;
}
