// Costs that must not grow with session length: a linked callsite whose
// target page keeps being rewritten reuses one guard record, a code-page bump
// drops the page's watched blocks, and unmatched calls cannot deepen the
// call-return stack without bound. Real bus, runtime and dispatch cache.
#include "runtime_arm.h"
#include "state.h"
#include "scheduler.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" const char* nds_direct_link_json(void);

namespace {
constexpr uint32_t kCode = 0x02004000u;
constexpr uint32_t kOther = 0x02004100u;  // same page, other blocks
constexpr uint32_t kCaller = 0x02008000u;
uint8_t g_bytes[64];
uint8_t g_other_bytes[64];
int g_runs, g_variant_runs;

void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
}
void body() { ++g_runs; g_cpu.R[15] = kCaller; }
void variant_body() { ++g_variant_runs; g_cpu.R[15] = kCaller; }

void install(const uint8_t* bytes) {
    for (uint32_t i = 0; i < 64u; i += 4u) {
        uint32_t word;
        std::memcpy(&word, bytes + i, 4u);
        bus_write_u32(kCode + i, word);
    }
}
bool watched(uint32_t addr) {
    const uint32_t off = addr & g_busf_main.mask;
    return (g_busf_main.code_mask[off >> 12u] >> ((off >> 6u) & 63u)) & 1u;
}
bool one_guard() {
    return std::string(nds_direct_link_json()).find("\"guards\":1,") !=
        std::string::npos;
}
}  // namespace

int main() {
    bus_init();
    runtime_init(nullptr);
    runtime_set_deep_trace(0);
    g_nds_active = NDS_ARM9;
    g_cpu = {};
    g_cpu.cpsr = 0x1Fu;
    nds_slice_begin(1000000000u);
    for (uint32_t i = 0; i < 64u; ++i) {
        g_bytes[i] = uint8_t(i + 1u);
        g_other_bytes[i] = uint8_t(0x80u + i);
    }

    // Two overlay variants of the same function.
    static const NdsStaticValidation original{kCode, 64u, g_bytes, nullptr, 0u};
    static const NdsStaticValidation variant{kCode, 64u, g_other_bytes,
                                             nullptr, 0u};
    DispatchEntry rows[2]{};
    rows[0].addr = rows[1].addr = kCode;
    rows[0].fn = body;
    rows[0].validation = &original;
    rows[1].fn = variant_body;
    rows[1].validation = &variant;
    nds_register_dispatch(NDS_ARM9, rows, 2u, 0xFFFF0000u);

    static NdsLinkSlot slot{nullptr, 0u, kCode, nullptr};
    constexpr int kRounds = 70000;  // more than the old pool of 65536
    for (int i = 0; i < kRounds; ++i) {
        install(g_bytes);
        runtime_link_call(&slot);
        runtime_link_call(&slot);
        install(g_other_bytes);
        runtime_link_call(&slot);
    }
    require(g_runs == 2 * kRounds, "original bytes run the original body");
    require(g_variant_runs == kRounds, "variant bytes run the variant body");
    require(one_guard(), "one callsite uses one guard record");

    // Same-byte rewrites take the in-place refresh, which must watch again.
    install(g_bytes);
    runtime_link_call(&slot);
    for (int i = 0; i < 4; ++i) {
        require(watched(kCode), "the running body is watched");
        install(g_bytes);
        require(!watched(kCode), "a bump drops the page's watched blocks");
        runtime_link_call(&slot);
    }
    require(runtime_inline_leaf_admit(&slot, body) == 1, "leaf admitted");
    bus_write_u32(kOther, 0x12345678u);
    require(runtime_inline_leaf_admit(&slot, body) == 1,
            "a store to an unwatched block keeps the link");
    bus_write_u32(kCode + 4u, 0u);
    require(runtime_inline_leaf_admit(&slot, body) == 0,
            "a store to the body drops the link");

    // Whole-page watches are not snapshots and survive a bump.
    bus_code_watch_page(kCode);
    install(g_bytes);
    require(watched(kOther), "a page watch is permanent");

    // Stranded entries: bounded depth, and the newest chain still matches.
    runtime_call_stack_restore(nullptr, 0u);
    for (uint32_t i = 0; i < 100000u; ++i)
        runtime_call_push_return(0x02100000u + 4u * i);
    require(runtime_call_stack_depth() <= 256u, "call-return stack is bounded");
    for (uint32_t i = 0; i < 32u; ++i)
        require(runtime_call_should_return(0x02100000u + 4u * (99999u - i)),
                "live returns still match");
    std::puts("code_watch_test: OK");
    return 0;
}
