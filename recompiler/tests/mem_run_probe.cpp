// Runs the random programs test_mem_runs.py generated and prints everything
// the guest can tell apart afterwards. The test builds it twice, with memory
// runs and one instruction at a time (NDS_BANK_NO_RUNS), and compares.
#include "mem_run_access.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

extern "C" {
ArmCpuState g_cpu;
NdsBusFastWin g_busf_main, g_busf_wram_lo[2], g_busf_wram_hi[2], g_busf_itcm,
    g_busf_dtcm;
uint32_t g_busf_itcm_limit, g_busf_dtcm_base, g_busf_dtcm_limit;
uint32_t g_runtime_deep_trace, g_runtime_live_transfer_trace;
uint64_t g_insn_count[2];
uint32_t g_insn_hook_armed;
unsigned long long g_nds_fast_limit, g_runtime_cycles;
unsigned char g_nds_unwinding;
uint32_t g_last_code_pc[2], g_last_data_addr[2];
}
#undef g_nds_active
NdsCpu g_nds_active = NDS_ARM9;

namespace {
struct Ram {
    std::vector<uint8_t> data, written;
    std::vector<uint32_t> gen;
    std::vector<uint64_t> mask;
    NdsBusFastWin window(uint32_t size) {
        data.assign(size, 0); written.assign(size, 0);
        gen.assign(size / 4096u + 1u, 1u); mask.assign(size / 4096u + 1u, 0u);
        return {data.data(), written.data(), gen.data(), size - 1u,
                mask.data(), nullptr};
    }
};
Ram main_ram, wram, itcm, dtcm;
uint64_t seed, digest;
bool done, code_stored;
int mode;  // 0: never at the limit, 1: often, 2: often and yielding

uint32_t rnd() {
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<uint32_t>(seed >> 33);
}
void mix(uint64_t v) { digest = (digest ^ v) * 1099511628211ull; }
// Where the limit falls must not show in anything the guest can see, so it
// has its own generator.
uint32_t jitter() {
    static uint32_t s = 12345u;
    s = s * 1664525u + 1013904223u;
    return s >> 8;
}
void publish() {
    g_nds_fast_limit = mode ? g_runtime_cycles + 1u + jitter() % 90u : ~0ull;
}
uint32_t device(uint32_t addr, uint32_t width, uint32_t value, int write) {
    // Everything an access outside RAM can observe.
    mix(addr); mix(width); mix(value); mix(write);
    mix(g_cpu.R[15]); mix(g_runtime_cycles); mix(g_insn_count[0]);
    for (int i = 0; i < 15; ++i) mix(g_cpu.R[i]);
    mix(g_cpu.cpsr);
    return static_cast<uint32_t>(digest >> 17);
}
}  // namespace

extern "C" {
uint32_t bus_read_u32_slow(uint32_t a) { return device(a, 4, 0, 0); }
uint16_t bus_read_u16_slow(uint32_t a) { return uint16_t(device(a, 2, 0, 0)); }
uint8_t bus_read_u8_slow(uint32_t a) { return uint8_t(device(a, 1, 0, 0)); }
void bus_write_u32_slow(uint32_t a, uint32_t v) { device(a, 4, v, 1); }
void bus_write_u16_slow(uint32_t a, uint16_t v) { device(a, 2, v, 1); }
void bus_write_u8_slow(uint32_t a, uint8_t v) { device(a, 1, v, 1); }
void runtime_note_code_store(const NdsBusFastWin*, uint32_t, uint32_t) {
    g_nds_fast_limit = 0u;
    code_stored = true;
}
void runtime_note_live_write(uint32_t, uint32_t, uint32_t, uint32_t) {}
uint32_t runtime_code_cycles(uint32_t pc) {
    const uint32_t thumb = (g_cpu.cpsr & CPSR_T_BIT) ? 1u : 0u;
    return (NDS_ARM9_CODE_K(pc, thumb) >> 8) & 0xFFu;
}
void runtime_tick_slow(uint32_t cycles) {
    g_runtime_cycles += cycles;
    if (!code_stored) return;
    // The instruction that changed code is the last to run before this.
    code_stored = false;
    for (int i = 0; i < 16; ++i) mix(g_cpu.R[i]);
    mix(g_cpu.cpsr); mix(g_runtime_cycles);
}
bool runtime_should_yield_slow(void) { publish(); return false; }
bool runtime_insn_enter_slow(void) {
    if (mode == 2 && jitter() % 4u == 0u) return true;  // resumes at R15
    publish();
    ++g_insn_count[0];
    return false;
}
int runtime_call_should_return(uint32_t) { done = true; return 1; }
uint32_t runtime_mul_cycles(uint32_t, uint32_t, uint32_t) { return 1u; }
bool runtime_slice_yield(void) {  // the caller resumes at the target
    return mode == 2 && jitter() % 4u == 0u;
}
void runtime_trace_event_slow(uint32_t, uint32_t, uint32_t, uint32_t,
                              uint32_t) {}
void runtime_live_transfer_slow(uint32_t, uint32_t, uint32_t) {}
void runtime_dispatch_with_exchange(uint32_t pc) {
    std::printf("dispatched to %08X\n", pc); std::exit(1);
}
void runtime_dispatch_bad_entry(uint32_t pc) {
    std::printf("bad entry %08X\n", pc); std::exit(1);
}
void runtime_unimplemented_op(const char* n, uint32_t pc) {
    std::printf("unimplemented %s %08X\n", n, pc); std::exit(1);
}
void runtime_link_fallthrough(NdsLinkSlot* s) {
    std::printf("fell through to %08X\n", s->target_pc); std::exit(1);
}
#include "mem_run_shims.inc"
}

int main() {
    g_busf_main = main_ram.window(0x400000u);
    g_busf_wram_lo[0] = g_busf_wram_lo[1] = wram.window(0x8000u);
    g_busf_itcm = itcm.window(0x8000u);
    g_busf_dtcm = dtcm.window(0x4000u);
    g_busf_itcm_limit = 0x02000000u;
    g_busf_dtcm_base = 0x027E0000u;
    g_busf_dtcm_limit = 0x4000u;
    // Some stores hit code a snapshot depends on.
    for (std::size_t i = 0; i < main_ram.mask.size(); i += 3)
        main_ram.mask[i] = 0x8421084210842108ull;
    const uint32_t bases[] = {
        0x02100000u, 0x02100FF0u, 0x023FFFF0u, 0x02FFFFE0u, 0x027DFFF0u,
        0x027E0000u, 0x027E3FD8u, 0x03000010u, 0x03007FF0u, 0x00000040u,
        0x01FFFFF0u, 0x04000180u, 0x06800000u, 0x02345678u, 0x037FFFF0u};
    for (mode = 0; mode < 3; ++mode) {
        for (unsigned p = 0; p < sizeof programs / sizeof programs[0]; ++p) {
            for (unsigned round = 0; round < 24u; ++round) {
                seed = p * 1000003ull + round + 1u;
                g_cpu = {};
                for (int i = 0; i < 8; ++i)
                    g_cpu.R[i] = rnd() & (i & 1 ? 0x3Fu : 0xFFFFFFFFu);
                for (int i = 0; i < 15; ++i)
                    if (i >= 8 || (programs[p].thumb && (i & 2)))
                        g_cpu.R[i] = bases[rnd() % 15u] +
                                     (rnd() % 3u ? 0u : rnd() % 32u);
                g_cpu.cpsr = 0x1Fu | (rnd() << 28) |
                             (programs[p].thumb ? CPSR_T_BIT : 0u);
                g_cpu.R[15] = programs[p].pc;
                g_runtime_cycles = 1000u;
                g_insn_count[0] = 0u;
                digest = 1469598103934665603ull;
                publish();
                for (done = false; !done;) programs[p].fn();
                for (int i = 0; i < 16; ++i) mix(g_cpu.R[i]);
                mix(g_cpu.cpsr); mix(g_runtime_cycles); mix(g_insn_count[0]);
                std::printf("%d %u %u %016llx %llu %llu\n", mode, p, round,
                            static_cast<unsigned long long>(digest),
                            g_runtime_cycles,
                            static_cast<unsigned long long>(g_insn_count[0]));
            }
        }
        for (Ram* r : {&main_ram, &wram, &itcm, &dtcm}) {
            digest = 1469598103934665603ull;
            for (uint8_t b : r->data) mix(b);
            for (uint8_t b : r->written) mix(b);
            std::printf("ram %d %016llx\n", mode,
                        static_cast<unsigned long long>(digest));
        }
    }
}
