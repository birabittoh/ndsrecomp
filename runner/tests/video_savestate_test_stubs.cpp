#include <cstdint>

#include <functional>

#include "cpu_render_handoff.h"
#include "net/net_ring.h"

extern "C" unsigned long long g_runtime_cycles = 0;

unsigned g_nds_arm9_clock_shift = 1;

// No render worker here: everything runs on the caller.
bool nds_cpu_render_on_worker() { return false; }
void nds_cpu_render_main(std::function<void()> request) { request(); }
void nds_cpu_render_wait_posted() {}

uint16_t nds_powercontrol9() { return 0xFFFFu; }
void nds_raise_irq(int, uint32_t) {}
void nds_clear_irq(int, uint32_t) {}
void nds_dma_trigger(int, unsigned) {}
void nds_gxfifo_set_stall(bool) {}
bool nds_gxfifo_stalled() { return false; }
extern "C" uint32_t g_runtime_deep_trace = 1u;
void scheduler_terminal_halt_all(const char*) {}
bool nds_title_patches_mph_adaptive_centered_native() { return false; }
void nds_title_patches_projection_begin() {}

uint64_t net_ring_push(NdsNetEventKind, uint8_t, uint16_t, uint32_t,
                       const uint8_t*, const uint8_t*, uint32_t, uint32_t,
                       uint16_t, uint16_t, uint16_t, uint32_t) {
    return 0;
}
