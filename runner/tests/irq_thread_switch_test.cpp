// An IRQ whose handler finishes inside the slice and returns to another guest
// thread must unwind the interrupted thread's host frames; one that returns to
// where it came from must not. Real runtime and dispatch, stubbed devices.
#include "io.h"
#include "runtime_arm.h"
#include "scheduler.h"
#include "state.h"

#include <cstdio>
#include <cstdlib>

namespace {
constexpr uint32_t kPc = 0x02004000u, kSp = 0x02104840u;
uint32_t g_to_pc, g_to_sp, g_to_mode;
int g_handled;

void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
}

// The IRQ vector: returns to g_to_*.
void handler() {
    ++g_handled;
    g_nds_irq_pending_cache[0] = 0u;
    g_cpu.banked_sp[ARM_BANK_USER] = g_to_sp;
    g_cpu.banked_spsr[ARM_BANK_IRQ] = g_to_mode;
    runtime_exception_return(g_to_pc);
}

// Whether the frames unwind after an IRQ at kPc / kSp that returns to these.
bool unwinds(uint32_t pc, uint32_t sp, uint32_t mode) {
    g_cpu = {};
    g_cpu.cpsr = 0x1Fu;
    g_cpu.R[13] = kSp;
    g_cpu.R[15] = kPc;
    g_to_pc = pc;
    g_to_sp = sp;
    g_to_mode = mode;
    nds_clear_unwinding();
    nds_slice_begin(g_runtime_cycles + 1000000u);
    g_nds_irq_pending_cache[0] = 1u;
    const int before = g_handled;
    runtime_tick(1u);
    require(g_handled == before + 1, "the IRQ is taken once");
    require(g_cpu.R[15] == pc && g_cpu.R[13] == sp && g_cpu.cpsr == mode,
            "the handler's return state is kept");
    return runtime_unwinding();
}
}  // namespace

int main() {
    bus_init();
    runtime_init(nullptr);
    runtime_set_deep_trace(0);
    g_nds_active = NDS_ARM9;
    DispatchEntry row{};
    row.addr = 0xFFFF0018u;
    row.fn = handler;
    nds_register_dispatch(NDS_ARM9, &row, 1u, 0xFFFF0000u);

    require(!unwinds(kPc, kSp, 0x1Fu), "a plain return goes on");
    require(unwinds(0x020C7D88u, 0x027E36E8u, 0x1Fu), "another thread unwinds");
    require(unwinds(kPc, 0x027E36E8u, 0x1Fu),
            "another thread at the same PC unwinds");
    require(unwinds(kPc, kSp, 0x1Fu | CPSR_T_BIT), "another state unwinds");
    std::puts("irq_thread_switch_test: ok");
    return 0;
}
