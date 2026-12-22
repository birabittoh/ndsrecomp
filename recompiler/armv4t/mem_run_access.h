// What the generated banks' memory runs call (runtime_arm.h, NDS_BANK_RUNS).
// Definitions, for exactly one C++ file: runner/src/bus.cpp, and the probe
// that tests the runs (recompiler/tests/mem_run_probe.cpp).
#pragma once

#include "runtime_arm.h"

#include <cstring>

// Memory-run accesses (runtime_arm.h). The banks only run them with the deep
// trace off and the ITCM window below main RAM, so what is left to decide is
// whether the address is ordinary RAM.
extern "C" const uint8_t* runtime_run_ptr_other(uint32_t addr,
                                                uint32_t width) {
    uint32_t off;
    const NdsBusFastWin* w = nds_busf_classify(addr, &off);
    return w && w->data && off + width <= w->mask + 1u ? w->data + off
                                                       : nullptr;
}

namespace {
// The window holding all of [addr, addr + bytes), or null: every byte must be
// the one a single access at its own address would reach.
inline const NdsBusFastWin* run_span_window(uint32_t addr, uint32_t bytes,
                                            uint32_t* off) {
    uint32_t last_off;
    const NdsBusFastWin* w = nds_busf_classify(addr, off);
    if (!w || !w->data || addr + (bytes - 1u) < addr) return nullptr;
    if (nds_busf_classify(addr + bytes - 1u, &last_off) != w ||
        last_off != *off + bytes - 1u)
        return nullptr;
    // The DTCM is larger than any span, so it cannot lie strictly inside.
    return w;
}

template <typename T>
inline uint32_t run_store(uint32_t addr, T val) {
    uint32_t off;
    const NdsBusFastWin* w = nds_busf_classify(addr, &off);
    if (!w || !w->data || off + sizeof(T) > w->mask + 1u) return 0u;
    if (addr + sizeof(T) > 0x027E0000u && addr < 0x027E0040u) {
        T old_value;
        std::memcpy(&old_value, w->data + off, sizeof(T));
        runtime_note_live_write(addr, sizeof(T), old_value, val);
    }
    std::memcpy(w->data + off, &val, sizeof(T));
    nds_busf_note_write(w, off, sizeof(T));
    return g_nds_fast_limit ? 1u : 2u;
}
}  // namespace

extern "C" const uint8_t* runtime_run_span(uint32_t addr, uint32_t bytes) {
    uint32_t off;
    const NdsBusFastWin* w = run_span_window(addr, bytes, &off);
    return w ? w->data + off : nullptr;
}
extern "C" uint32_t runtime_run_store_u32(uint32_t addr, uint32_t val) {
    return run_store<uint32_t>(addr, val);
}
extern "C" uint32_t runtime_run_store_u16(uint32_t addr, uint32_t val) {
    return run_store<uint16_t>(addr, static_cast<uint16_t>(val));
}
extern "C" uint32_t runtime_run_store_u8(uint32_t addr, uint32_t val) {
    return run_store<uint8_t>(addr, static_cast<uint8_t>(val));
}
extern "C" uint32_t runtime_run_store_block(uint32_t addr,
                                            const uint32_t* words,
                                            uint32_t count) {
    uint32_t off;
    const uint32_t bytes = count * 4u;
    const NdsBusFastWin* w = run_span_window(addr, bytes, &off);
    if (!w) return 0u;
    if (addr + bytes > 0x027E0000u && addr < 0x027E0040u) return 0u;
    std::memcpy(w->data + off, words, bytes);
    for (uint32_t i = 0; i < count; ++i)
        nds_busf_note_write(w, off + i * 4u, 4u);
    return g_nds_fast_limit ? 1u : 2u;
}

// The run stops before `pc`: apply what its retired instructions owe, as
// their own ticks would have.
extern "C" uint32_t nds_run_leave(uint32_t pc, uint32_t retired,
                                  uint32_t cycles) {
    g_cpu.R[15] = pc;
    g_insn_count[g_nds_active] += retired;
    if (runtime_tick_fast(cycles)) {
        ++g_insn_count[g_nds_active];
        return 0u;
    }
    return runtime_unwinding() ? 2u : 1u;
}
