// runtime_arm.cpp — DS runner implementation of the recomp C ABI.
//
// The condition-code / shifter / flag-updater / PSR-banking / call-return
// helpers are reused verbatim from the (verified) single-CPU runtime in
// recompiler/armv4t/runtime_arm.cpp — they are CPU-architecture-agnostic.
// What is DS-specific and rewritten here: per-CPU dispatch registration,
// the exception-vector base (ARM9 high vectors vs ARM7 low), a simple
// always-on trace ring, the cooperative yield/halt, and lifecycle.

#include "runtime_arm.h"
#include "physical_write.h"
#include "region_runtime.h"
#if defined(NDS_ARM9_DYNARMIC)
#include "arm9_native.h"
#endif
#include "guest_job_profile.h"
#if defined(NDS_MKDS_PERFORMANCE) || defined(NDS_MPH_PERFORMANCE)
#include "execution_model.h"
#endif
#if defined(NDS_MPH_MATH_HLE)
#include "hle_mph_math.h"
#endif
#if defined(NDS_MPH_SUBMIT_HLE)
#include "hle_mph_submit.h"
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#if defined(NDS_PROFILE_HLE_HEAT)
#include <chrono>
#endif
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if !defined(NDEBUG)
#include <thread>
#endif

#include "state.h"
#include "savestate.h"
#include "io.h"
#include "gpu3d.h"
#include "tier3.h"
#include "diagnostics.h"
#include "dispatch_lookup.h"
#include "hle_profile.h"
#if defined(NDS_MKDS_HLE)
#include "hle_mkds.h"
#endif
#include "dispatch_stats.h"
#include "dispatch_timing.h"
#include "coverage_manifest.h"
#include "live_overlay.h"
#include "pc_profile.h"

// ── Dispatch-composition counters (always on; see dispatch_stats.h) ─────
NdsDispatchStats g_nds_dispatch_stats[2] = {};

// Deadline-bounded machinery selector state (beads-yjp.42). Defined here so
// the stats JSON below can report it; the mechanism itself is further down.
namespace { bool g_cycle_fast_limit_enabled = true; }
unsigned long long g_nds_fast_limit_publishes = 0;
namespace {
enum : unsigned {
    kFastLimitPublished, kFastLimitMode, kFastLimitCodePub, kFastLimitNoCap,
    kFastLimitDeferred, kFastLimitStaticCode, kFastLimitBreak,
    kFastLimitHalted, kFastLimitDma, kFastLimitIrq, kFastLimitReasons
};
unsigned long long g_fast_limit_reasons[2][kFastLimitReasons] = {};
}  // namespace
extern "C" void runtime_fast_limit_stats(unsigned long long out[2][10]) {
    static_assert(kFastLimitReasons == 10);
    for (int c = 0; c < 2; ++c)
        for (unsigned r = 0; r < kFastLimitReasons; ++r)
            out[c][r] = g_fast_limit_reasons[c][r];
}

std::string nds_dispatch_stats_json() {
    std::string out = "{";
    const char* cpus[2] = {"arm9", "arm7"};
    for (int cpu = 0; cpu < 2; ++cpu) {
        const NdsDispatchStats& s = g_nds_dispatch_stats[cpu];
        if (cpu) out += ",";
        out += std::string("\"") + cpus[cpu] + "\":{" +
            "\"resume_dispatch\":" + std::to_string(s.resume_dispatch) +
            ",\"dispatch_total\":" + std::to_string(s.dispatch_total) +
            ",\"dispatch_slice_yield\":" +
                std::to_string(s.dispatch_slice_yield) +
            ",\"dispatch_exchange\":" + std::to_string(s.dispatch_exchange) +
            ",\"literal_branch\":" + std::to_string(s.literal_branch) +
            ",\"literal_call\":" + std::to_string(s.literal_call) +
            ",\"literal_fallthrough\":" +
                std::to_string(s.literal_fallthrough) +
            ",\"exception_dispatch\":" +
                std::to_string(s.exception_dispatch) +
            ",\"cache_hit\":" + std::to_string(s.cache_hit) +
            ",\"cache_hit_absent\":" + std::to_string(s.cache_hit_absent) +
            ",\"cache_slow_lookup\":" +
                std::to_string(s.cache_slow_lookup) +
            ",\"cache_slow_empty\":" + std::to_string(s.cache_slow_empty) +
            ",\"cache_slow_collide\":" +
                std::to_string(s.cache_slow_collide) +
            ",\"cache_slow_epoch\":" + std::to_string(s.cache_slow_epoch) +
            ",\"cache_slow_gen\":" + std::to_string(s.cache_slow_gen) +
            ",\"cache_slow_gen_refresh\":" +
                std::to_string(s.cache_slow_gen_refresh) +
            ",\"crs_push\":" + std::to_string(s.crs_push) +
            ",\"crs_hit\":" + std::to_string(s.crs_hit) +
            ",\"crs_miss\":" + std::to_string(s.crs_miss) +
            ",\"crs_scan_iters\":" + std::to_string(s.crs_scan_iters) + "}";
    }
    // Selector state, so a harness can VERIFY the tier it believes it is
    // measuring instead of assuming it. forced_tier3_misses is the proof the
    // selector actually converted lookups, not merely that a flag was set.
    out += std::string(",\"forced_tier3\":") +
        (g_nds_force_tier3 ? "true" : "false") +
        ",\"forced_tier3_misses\":" +
        std::to_string(g_nds_force_tier3_misses);
    // Same idea for the deadline-bounded machinery selector: the flag AND a
    // counter proving deadlines were actually published (beads-yjp.42).
    out += std::string(",\"cycle_fast_limit\":") +
        (g_cycle_fast_limit_enabled ? "true" : "false") +
        ",\"fast_limit_publishes\":" +
        std::to_string(g_nds_fast_limit_publishes);
    out += "}";
    return out;
}

// ── Globals the ABI exposes ─────────────────────────────────────────────
extern "C" ArmCpuState g_cpu = {};
extern "C" unsigned long long g_runtime_cycles = 0;
// On by default: the recompiled banks gate their per-instruction hook on this,
// and the hook is what keeps the always-on insn9/insn7 retired-instruction
// counters live (DEBUG.md "all on in Release"). The hook only bumps a counter
// + break-check — no control-flow / cycle effect — so behaviour is unchanged.
extern "C" unsigned g_runtime_insn_trace = 1;
extern "C" uint32_t g_runtime_break_pc = 0;

NdsCpu      g_nds_active = NDS_ARM9;
bool        g_nds_terminal = false;
const char* g_nds_halt_reason = nullptr;
bool        g_discover_static_misses = false;
bool        g_nds_force_tier3 = false;
unsigned long long g_nds_force_tier3_misses = 0;

// Deadline-bounded per-instruction machinery (beads-yjp.42 phase 1).
// Contract and rationale: recompiler/armv4t/runtime_arm.h. Zero = "every
// per-instruction poll takes the faithful path", which is both the initial
// state and the state every re-arm site restores.
extern "C" unsigned long long g_nds_fast_limit = 0;
// The host-stack unwind flag, promoted from a file-local bool to exported
// data so runtime_unwinding() is a load in the caller instead of a call.
extern "C" unsigned char g_nds_unwinding = 0;

// Code-store diagnostics state, defined in bus.cpp. Declared at global scope:
// an extern "C" declaration inside the anonymous namespace below would get
// internal linkage and be emitted as (anonymous namespace)::g_code_diag_watch_*.
extern "C" uint32_t g_code_diag_watch_pc, g_code_diag_watch_addr,
    g_code_diag_watch_size;

// ── Per-CPU dispatch registration ───────────────────────────────────────
// DispatchEntry is declared in state.h (layout-matches the generated table).

namespace {
struct DispatchBank {
    const DispatchEntry* table = nullptr;
    unsigned             len = 0;
};
struct CpuCtx {
    std::vector<DispatchBank> banks;
    // Flat candidate index across all immutable and live banks. Entries with
    // the same (address,state) remain registration-ordered so lookup can walk
    // an exact identity chain and choose the newest matching generation
    // without scanning every unrelated DLL.
    std::vector<const DispatchEntry*> dispatch_index;
    // Adding or removing a live candidate invalidates prior positive and
    // negative cache answers. Bump an epoch instead of zeroing the entire
    // 8 MiB per-CPU table for every DLL published at a scheduler boundary.
    uint32_t dispatch_epoch = 1u;
    uint32_t             exc_base = 0;  // exception-vector base for this CPU
};
CpuCtx g_ctx[2];

// A live page candidate normally owns one executable page. Keep a small exact
// union for dependency closures and reject anything larger rather than run
// without active-code invalidation.
struct StaticExecutionGuard {
    const NdsStaticValidation* validation = nullptr;
    // The first page_count entries are meaningful. Left unset otherwise: one
    // of these is built for every guest call.
    uint32_t page_addr[4];
    uint32_t generation[4];
    const uint32_t* generation_ptr[4];
    uint32_t page_count = 0u;
    bool invalidated = false;
};
StaticExecutionGuard* g_static_guard = nullptr;

#if defined(NDS_PROFILE_HLE_HEAT)
struct HleHeatStats {
    const NdsHleProfileDescriptor* descriptor = nullptr;
    int cpu = 0;
    uint64_t entries = 0;
    uint64_t start_entries = 0;
    uint64_t resume_entries = 0;
    uint64_t normal_segments = 0;
    uint64_t unwind_segments = 0;
    uint64_t sampled_segments = 0;
    uint64_t accepted_samples = 0;
    uint64_t accepted_normal_samples = 0;
    uint64_t accepted_unwind_samples = 0;
    uint64_t irq_rejects = 0;
    uint64_t instruction_rejects = 0;
    uint64_t guard_mismatches = 0;
    uint64_t pc_mismatches = 0;
    uint64_t nested_entries = 0;
    uint64_t depth_mismatches = 0;
    uint32_t max_depth = 0;
    uint64_t host_ns = 0;
    uint64_t instructions = 0;
    uint64_t cycles = 0;
};

std::vector<HleHeatStats> g_hle_heat;
uint32_t g_hle_irq_epoch[2]{};
uint32_t g_hle_active_depth[2]{};

unsigned hle_sample_log2() {
    static const unsigned value = [] {
        const char* text = std::getenv("NDS_HLE_SAMPLE_LOG2");
        if (!text || !*text) return 6u;  // deterministic 1/64 sampling
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(text, &end, 10);
        if (*end != '\0' || parsed > 16u) {
            std::fprintf(stderr,
                "invalid NDS_HLE_SAMPLE_LOG2 (expected 0..16); using 6\n");
            return 6u;
        }
        return static_cast<unsigned>(parsed);
    }();
    return value;
}

uint64_t hle_sample_phase() {
    static const uint64_t value = [] {
        const unsigned log2 = hle_sample_log2();
        const uint64_t limit = uint64_t{1} << log2;
        const char* text = std::getenv("NDS_HLE_SAMPLE_PHASE");
        if (!text || !*text) return uint64_t{0};
        char* end = nullptr;
        const unsigned long long parsed = std::strtoull(text, &end, 10);
        if (*end != '\0' || parsed >= limit) {
            std::fprintf(stderr,
                "invalid NDS_HLE_SAMPLE_PHASE for current log2; using 0\n");
            return uint64_t{0};
        }
        return static_cast<uint64_t>(parsed);
    }();
    return value;
}

uint64_t hle_host_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

HleHeatStats* hle_stats(const NdsHleProfileDescriptor* descriptor) {
    for (auto& stats : g_hle_heat)
        if (stats.descriptor == descriptor) return &stats;
    return nullptr;
}

void append_json_string(std::string& out, const char* text) {
    out.push_back('"');
    for (const unsigned char c : std::string(text ? text : "")) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char escaped[8];
                    std::snprintf(escaped, sizeof escaped, "\\u%04X", c);
                    out += escaped;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}
#endif

constexpr uint32_t kDispatchCacheSize = 65536u;
// Field order is a host-cache layout, not an ABI: everything the hit test
// reads (key, epoch, flags, fn, serial, generations and the first three
// generation pointers) sits in the first 64-byte line. The table is 16 MiB,
// larger than a laptop L3, and the former order split the hit test across
// both lines of the slot (pc at +0, occupied at +0x62): two misses per
// dispatch. The second line holds what only the slow path and rare 4-page
// candidates need.
struct alignas(64) CachedStaticLookup {
    uint32_t pc = 0u;
    uint32_t dispatch_epoch = 0u;
    uint8_t page_count = 0u;
    uint8_t thumb = 0u;
    uint8_t occupied = 0u;
    // Read only in a set's first way: which of its two ways hit or was
    // filled last (dispatch_cache_set).
    uint8_t mru_way = 0u;
    uint32_t live_bank_serial = 0u;
    void (*fn)(void) = nullptr;
    uint32_t generation[4]{};
    const uint32_t* generation_ptr[4]{};
    uint32_t page_addr[4]{};
    const NdsStaticValidation* validation = nullptr;
    // The dispatch row selected when this slot was filled, and where its
    // (pc, thumb) run starts in dispatch_index. Both are valid exactly while
    // dispatch_epoch matches. Lets a generation-only miss re-run the exact
    // selection without a fresh binary search (see lookup_static_cached_impl).
    const DispatchEntry* entry = nullptr;
    uint32_t index_pos = UINT32_MAX;
};
static_assert(sizeof(CachedStaticLookup) == 128u);
std::array<std::array<CachedStaticLookup, kDispatchCacheSize>, 2>
    g_dispatch_cache{};

inline uint32_t dispatch_cache_index(uint32_t pc, bool thumb) {
    return ((pc >> 1u) ^ (pc >> 13u) ^ uint32_t{thumb}) &
        (kDispatchCacheSize - 1u);
}

// The cache is two-way set associative: a set is two adjacent slots (one
// 256-byte block). Direct-mapped, two hot entry points sharing a slot evicted
// each other on every dispatch, and each refill is a full lookup (binary
// search plus the byte-identity proof, ~3.4 us on a Cortex-A720 against
// ~60 ns for a hit): in a DQ9 town ~130 such misses a frame cost as much as
// the ~6,300 hits. Returns the way holding (pc, thumb), else the way to
// refill: an empty one, else the one that was not used last.
inline CachedStaticLookup& dispatch_cache_set(
    std::array<CachedStaticLookup, kDispatchCacheSize>& cache, uint32_t pc,
    bool thumb, unsigned* way_out) {
    CachedStaticLookup* const set =
        &cache[dispatch_cache_index(pc, thumb) & ~1u];
    const auto holds = [&](const CachedStaticLookup& s) {
        return s.occupied && s.pc == pc && s.thumb == uint8_t{thumb};
    };
    unsigned way;
    if (holds(set[0])) way = 0u;
    else if (holds(set[1])) way = 1u;
    else if (!set[0].occupied) way = 0u;
    else if (!set[1].occupied) way = 1u;
    else way = set[0].mru_way ^ 1u;
    *way_out = way;
    return set[way];
}

inline void dispatch_cache_touch(
    std::array<CachedStaticLookup, kDispatchCacheSize>& cache, uint32_t pc,
    bool thumb, unsigned way) {
    CachedStaticLookup& first =
        cache[dispatch_cache_index(pc, thumb) & ~1u];
    if (first.mru_way != way) first.mru_way = static_cast<uint8_t>(way);
}

void clear_dispatch_cache_cpu(unsigned cpu) {
    CachedStaticLookup empty{};
    for (CachedStaticLookup& slot : g_dispatch_cache[cpu & 1u])
        slot = empty;
}

void clear_dispatch_cache_all() {
    clear_dispatch_cache_cpu(0u);
    clear_dispatch_cache_cpu(1u);
}

// Cycle budget for the run slice; runtime_should_yield trips when reached
// so a guest spin loop can't hang the host.
unsigned long long g_cycle_cap = 0;  // 0 = unlimited
std::vector<uint64_t> g_discovery_seen;
uint32_t g_yield_poll_hint = 1u;
bool g_cpu_fast_poll = true;

// Deadline-bounded per-instruction machinery (beads-yjp.42 phase 1). See the
// contract in recompiler/armv4t/runtime_arm.h. NDS_CYCLE_FAST_LIMIT=0 pins
// the limit at zero for the process, so the SAME BINARY runs the faithful
// path end to end (the one-binary selector rule in
// docs/host_optimization_strategy.md); =1 (default) is the normal policy.
bool configured_cycle_fast_limit() {
    static const bool enabled = [] {
        const char* value = std::getenv("NDS_CYCLE_FAST_LIMIT");
        if (!value || (value[0] == '1' && value[1] == '\0')) return true;
        if (value[0] == '0' && value[1] == '\0') return false;
        std::fprintf(stderr,
                     "invalid NDS_CYCLE_FAST_LIMIT value (expected 0 or 1); "
                     "using the faithful unbounded path\n");
        return false;
    }();
    return enabled;
}

// ARM9 content-validated banks have no direct C-to-C calls: every body is
// entered through runtime_dispatch. Let a generated body return its adjacent
// fallthrough target to that dispatch invocation instead of recursively
// nesting another runtime_dispatch frame. Nested BL/computed dispatches
// install their own state and restore their caller's state on return.
struct TailDispatchState {
    TailDispatchState* saved = nullptr;
    uint32_t target_pc = 0u;
    // Link slot carried across the tail hand-off so the enclosing dispatch
    // loop can take the linked fast path for the fall-through target
    // instead of re-probing the 8 MiB lookup cache.
    NdsLinkSlot* linked = nullptr;
    int cpu = 0;
    bool pending = false;
};
TailDispatchState* g_tail_dispatch = nullptr;

struct TailDispatchScope {
    TailDispatchState state;
    TailDispatchScope() {
        state.saved = g_tail_dispatch;
        state.cpu = static_cast<int>(g_nds_active);
        g_tail_dispatch = &state;
    }
    ~TailDispatchScope() { g_tail_dispatch = state.saved; }
};

// RE-ARM FUNNEL. Every site that can make a per-instruction service condition
// true earlier than a previously published deadline routes through here (or
// through runtime_clear_fast_limit below), and both drop the limit to zero so
// the very next poll runs the full faithful scan and republishes.
void request_yield_poll() {
    g_yield_poll_hint = 1u;
    g_nds_fast_limit = 0u;
}

bool configured_cpu_fast_poll() {
    static const bool enabled = [] {
        const char* value = std::getenv("NDS_CPU_FAST_POLL");
        if (!value || (value[0] == '1' && value[1] == '\0')) return true;
        if (value[0] == '0' && value[1] == '\0') return false;
        std::fprintf(stderr,
                     "invalid NDS_CPU_FAST_POLL value (expected 0 or 1); "
                     "using faithful full polling\n");
        return false;
    }();
    return enabled;
}

bool static_bios_pc(uint32_t pc) {
    return (g_nds_active == NDS_ARM9)
        ? (pc >= 0xFFFF0000u && pc < 0xFFFF1000u)
        : (pc < 0x00004000u);
}

template <typename Fn>
bool for_each_validation_range(const NdsStaticValidation* validation,
                               Fn&& fn) {
    if (!validation) return true;
    if (validation->dependency_count != 0u) {
        if (!validation->dependencies) return false;
        for (uint32_t i = 0u; i < validation->dependency_count; ++i) {
            if (!fn(validation->dependencies[i])) return false;
        }
        return true;
    }
    const NdsStaticValidationRange owner{
        validation->addr, validation->size, validation->expected};
    return fn(owner);
}

bool validation_identity_live(const NdsStaticValidation* validation) {
    return for_each_validation_range(
        validation, [](const NdsStaticValidationRange& range) {
            return range.expected && range.size != 0u &&
                uint64_t{range.addr} + range.size <= 0x1'0000'0000ull &&
                bus_range_has_write_provenance(range.addr, range.size) &&
                bus_live_bytes_equal(range.addr, range.expected, range.size);
        });
}

bool dispatch_validation_live(const NdsStaticValidation* validation,
                              uint32_t pc, bool thumb, void*) {
    // Captured firmware variants are executable only after the LLE guest or
    // one of its hardware bus masters has actually installed every backing
    // page. Byte equality alone is not provenance: pristine zero-filled RAM
    // can otherwise select a late all-zero variant before firmware boot has
    // materialized it.
    return nds_dispatch_validation_owns_entry(validation, pc, thumb) &&
        validation_identity_live(validation);
}

const DispatchEntry* lookup_static(
        const CpuCtx& c, uint32_t pc, bool thumb,
        uint32_t* candidate_count,
        const DispatchEntry** inactive_candidate) {
    if (candidate_count) *candidate_count = 0u;
    if (inactive_candidate) *inactive_candidate = nullptr;
    const NdsDispatchLookupResult result = nds_dispatch_lookup_index(
        c.dispatch_index, pc, thumb, dispatch_validation_live, nullptr);
    if (candidate_count) *candidate_count = result.candidate_count;
    if (inactive_candidate) *inactive_candidate = result.inactive;
    return result.selected;
}

bool cached_lookup_live(const CachedStaticLookup& cached) {
    // page_count is populated exactly when the cached candidate has a
    // writable-RAM validation. Keep the common immutable-bank hit entirely
    // inside the cache line instead of chasing entry->validation.
    if (cached.page_count == 0u) return true;
    for (uint32_t i = 0; i < cached.page_count; ++i) {
        const uint32_t live_generation = cached.generation_ptr[i]
            ? *cached.generation_ptr[i]
            : bus_exec_page_generation(cached.page_addr[i]);
        if (live_generation != cached.generation[i])
            return false;
    }
    return true;
}

// The 64-byte blocks of 4 KiB page `page` that [addr, last] covers, as a
// code_mask word (bit i = block i). The range must intersect the page.
uint64_t range_page_blocks(uint32_t addr, uint32_t last, uint32_t page) {
    const uint32_t lo = std::max(addr, page) - page;
    const uint32_t hi = std::min(last, page | 0xFFFu) - page;
    return (~0ull >> (63u - (hi >> 6u))) & (~0ull << (lo >> 6u));
}

// Main-RAM pages snapshot their CODE generation (bus_code_watch): it moves
// only when a store touches a 64-byte block some snapshot watches, so a
// data store elsewhere in the page no longer invalidates the snapshot. Exact
// because the watched blocks cover every byte the validation reads (bytes
// and provenance), and a store outside them can change neither: written[]
// only goes 0 -> 1 between bus resets / savestate loads, which bump every
// code generation (bus_init, runtime_note_code_write). Other pages keep the
// plain page generation, bumped by every store.
bool cache_page_generation(CachedStaticLookup& slot, uint32_t page,
                           uint64_t blocks) {
    for (uint32_t i = 0; i < slot.page_count; ++i) {
        if (slot.page_addr[i] == page) {
            if (slot.generation_ptr[i]) bus_code_watch(page, blocks);
            return true;
        }
    }
    if (slot.page_count >= 4u) return false;
    const uint32_t index = slot.page_count++;
    slot.page_addr[index] = page;
    if (uint32_t* cell = bus_code_watch(page, blocks)) {
        slot.generation_ptr[index] = cell;
        slot.generation[index] = *cell;
    } else {
        bus_code_watch_page(page);
        slot.generation[index] = bus_exec_page_generation(page);
    }
    return true;
}

bool cache_validation_pages(CachedStaticLookup& slot,
                            const NdsStaticValidation* validation) {
    g_code_diag_watch_pc = slot.pc;
    return for_each_validation_range(
        validation, [&](const NdsStaticValidationRange& range) {
            g_code_diag_watch_addr = range.addr;
            g_code_diag_watch_size = range.size;
            if (!range.expected || range.size == 0u) return false;
            const uint64_t end = uint64_t{range.addr} + range.size;
            if (end > 0x1'0000'0000ull) return false;
            const uint32_t last = static_cast<uint32_t>(end - 1u);
            const uint32_t first_page = range.addr & ~0xFFFu;
            const uint32_t last_page = last & ~0xFFFu;
            for (uint32_t page = first_page;; page += 4096u) {
                if (!cache_page_generation(
                        slot, page, range_page_blocks(range.addr, last, page)))
                    return false;
                if (page == last_page) break;
            }
            return true;
        });
}

// Watch again every block `validation` reads on the snapshot's pages. A bump
// drops a page's watched blocks (bus_code_store), so a snapshot refreshed in
// place must call this before it reads the new generations.
template <typename Snapshot>
void watch_validation_blocks(const NdsStaticValidation* validation,
                             const Snapshot& snapshot) {
    for_each_validation_range(
        validation, [&](const NdsStaticValidationRange& range) {
            if (range.size == 0u) return true;
            const uint64_t end = uint64_t{range.addr} + range.size;
            if (end > 0x1'0000'0000ull) return true;
            const uint32_t last = static_cast<uint32_t>(end - 1u);
            g_code_diag_watch_addr = range.addr;
            g_code_diag_watch_size = range.size;
            for (uint32_t i = 0; i < snapshot.page_count; ++i) {
                const uint32_t page = snapshot.page_addr[i];
                if (!snapshot.generation_ptr[i] || last < page ||
                    range.addr > (page | 0xFFFu))
                    continue;
                bus_code_watch(page, range_page_blocks(range.addr, last, page));
            }
            return true;
        });
}

// A cached hit's selection also depends on the other candidates of its
// (pc, thumb) run: a newer variant that becomes live wins. A store to one of
// their bytes on a page the slot snapshots must still invalidate the slot,
// as the page-wide generation did. Watch those blocks too. (Candidate bytes
// on other pages were never covered by the snapshot; that is unchanged.)
void watch_candidate_run(const CpuCtx& c, uint32_t pc, bool thumb,
                         const CachedStaticLookup& slot) {
    const uint64_t wanted = (uint64_t{pc} << 1u) | uint64_t{thumb};
    auto it = std::lower_bound(
        c.dispatch_index.begin(), c.dispatch_index.end(), wanted,
        [](const DispatchEntry* entry, uint64_t value) {
            return nds_dispatch_entry_key(entry) < value;
        });
    for (; it != c.dispatch_index.end() &&
           nds_dispatch_entry_key(*it) == wanted; ++it) {
        g_code_diag_watch_pc = pc | 0x80000000u;  // run candidate
        watch_validation_blocks((*it)->validation, slot);
    }
}

bool cache_rejected_candidate_chain(const CpuCtx& c, uint32_t pc, bool thumb,
                                    CachedStaticLookup& slot) {
    const uint64_t wanted = (uint64_t{pc} << 1u) | uint64_t{thumb};
    auto it = std::lower_bound(
        c.dispatch_index.begin(), c.dispatch_index.end(), wanted,
        [](const DispatchEntry* entry, uint64_t value) {
            return nds_dispatch_entry_key(entry) < value;
        });
    for (; it != c.dispatch_index.end() &&
           nds_dispatch_entry_key(*it) == wanted; ++it) {
        const NdsStaticValidation* validation = (*it)->validation;
        if (!validation || validation->size == 0u) continue;
        if (!cache_validation_pages(slot, validation)) return false;
    }
    return slot.page_count != 0u;
}

// ── Slow-lookup reason report (NDS_SLOW_LOOKUP_REPORT=1) ───────────────
// Host-only diagnostic: classifies why a dispatch missed g_dispatch_cache and
// whether the slow path could re-cache it, per guest PC, and prints the top
// offenders at exit. Off unless the env var is set; one predicted branch.
enum SlowReason : uint8_t { kSlowEmpty, kSlowCollide, kSlowEpoch, kSlowGen, kSlowReasonCount };
struct SlowLookupDiag {
    bool enabled = false;
    struct Row { uint64_t n[kSlowReasonCount]{}; uint64_t uncached = 0; };
    std::unordered_map<uint64_t, Row> rows;
    std::unordered_map<uint32_t, uint64_t> gen_pages;
    SlowLookupDiag() {
        const char* v = std::getenv("NDS_SLOW_LOOKUP_REPORT");
        enabled = v && *v && *v != '0';
        if (enabled) std::atexit([] { report(); });
    }
    static void report();
};
// Heap-allocated and never destroyed: the atexit report registered from the
// constructor would otherwise run after a static instance's destructor.
SlowLookupDiag& g_slow_diag = *new SlowLookupDiag();
void SlowLookupDiag::report() {
    auto& d = g_slow_diag;
    static const char* names[] = {"empty", "collide", "epoch", "gen"};
    uint64_t tot[kSlowReasonCount]{}, unc = 0;
    std::vector<std::pair<uint64_t, uint64_t>> order;
    for (auto& [k, r] : d.rows) {
        uint64_t sum = r.uncached;
        for (int i = 0; i < kSlowReasonCount; ++i) { tot[i] += r.n[i]; sum += r.n[i]; }
        unc += r.uncached;
        order.push_back({sum, k});
    }
    std::sort(order.rbegin(), order.rend());
    std::fprintf(stderr, "[slow-lookup] totals empty=%llu collide=%llu epoch=%llu gen=%llu uncached_results=%llu distinct_pcs=%zu\n",
        (unsigned long long)tot[0], (unsigned long long)tot[1], (unsigned long long)tot[2],
        (unsigned long long)tot[3], (unsigned long long)unc, d.rows.size());
    for (size_t i = 0; i < order.size() && i < 40; ++i) {
        const uint64_t k = order[i].second; const auto& r = d.rows[k];
        std::fprintf(stderr, "[slow-lookup] cpu%u pc=%08X%s", unsigned(k >> 40), unsigned(k >> 1) & 0xFFFFFFFFu, (k & 1u) ? "T" : "A");
        for (int j = 0; j < kSlowReasonCount; ++j) std::fprintf(stderr, " %s=%llu", names[j], (unsigned long long)r.n[j]);
        std::fprintf(stderr, " uncached=%llu\n", (unsigned long long)r.uncached);
    }
    std::vector<std::pair<uint64_t, uint32_t>> pages;
    for (auto& [pg, n] : d.gen_pages) pages.push_back({n, pg});
    std::sort(pages.rbegin(), pages.rend());
    for (size_t i = 0; i < pages.size() && i < 20; ++i)
        std::fprintf(stderr, "[slow-lookup] gen-invalidating page %08X x%llu\n", pages[i].second, (unsigned long long)pages[i].first);
}
struct SlowLookupScope {
    CachedStaticLookup* slot = nullptr; uint64_t key = 0;
    ~SlowLookupScope() {
        if (!slot) return;
        if (!(slot->occupied && slot->pc == uint32_t(key >> 1) && slot->fn))
            ++g_slow_diag.rows[key].uncached;
    }
};

const CachedStaticLookup* lookup_static_cached_impl(const CpuCtx& c,
                                                    uint32_t pc, bool thumb) {
    auto& cache = g_dispatch_cache[g_nds_active];
    unsigned way = 0u;
    CachedStaticLookup& slot = dispatch_cache_set(cache, pc, thumb, &way);
    if (slot.occupied && slot.dispatch_epoch == c.dispatch_epoch &&
        slot.pc == pc && slot.thumb == uint8_t{thumb} &&
        cached_lookup_live(slot)) {
        dispatch_cache_touch(cache, pc, thumb, way);
        auto& stats = g_nds_dispatch_stats[g_nds_active];
        if (slot.fn) {
            ++stats.cache_hit;
            live_overlay_note_cached_hit(slot.live_bank_serial);
            return &slot;
        }
        ++stats.cache_hit_absent;
        return nullptr;
    }
    {
        NdsDispatchStats& stats = g_nds_dispatch_stats[g_nds_active];
        ++stats.cache_slow_lookup;
        if (!slot.occupied) ++stats.cache_slow_empty;
        else if (slot.pc != pc || slot.thumb != uint8_t{thumb})
            ++stats.cache_slow_collide;
        else if (slot.dispatch_epoch != c.dispatch_epoch)
            ++stats.cache_slow_epoch;
        else ++stats.cache_slow_gen;
    }
#if !defined(NDS_MPH_SUBMIT_HLE) && !defined(NDS_MPH_MATH_HLE) && \
    !defined(NDS_MKDS_HLE)
    // Generation-only miss: same key, same epoch, a cached native hit, but a
    // store somewhere in one of its 4 KiB pages bumped that page's
    // generation. In DQ9 this is overlay code sharing a page with hot data
    // (ov033 .text + its .bss + ov032's buffer tail at 0x022A2xxx), which
    // made ~90 percent of all slow lookups.
    //
    // Re-run the SAME selection rule (nds_dispatch_lookup_run, the body of
    // nds_dispatch_lookup_index) over the cached run position, i.e. every
    // candidate is re-validated for provenance and live bytes exactly as
    // before. If it picks the same row, the full slow path below would
    // rebuild this slot field-for-field identically except for fresh
    // generations: hit-path pages come from cache_validation_pages(hit->
    // validation) in a fixed order, and the only other effect,
    // live_overlay_note_lookup, is a no-op while live overlay is disabled.
    // Title HLE builds layer extra resolution on top, so they keep the
    // reference path. Any other outcome falls through to it unchanged.
    if (slot.occupied && slot.dispatch_epoch == c.dispatch_epoch &&
        slot.pc == pc && slot.thumb == uint8_t{thumb} && slot.fn &&
        slot.entry && slot.index_pos != UINT32_MAX &&
        !g_slow_diag.enabled && !live_overlay_enabled()) {
        const NdsDispatchLookupResult again = nds_dispatch_lookup_run(
            c.dispatch_index, slot.index_pos, pc, thumb,
            dispatch_validation_live, nullptr);
        if (again.selected == slot.entry) {
            ++g_nds_dispatch_stats[g_nds_active].cache_slow_gen_refresh;
            // The run holds the selected entry too.
            watch_candidate_run(c, pc, thumb, slot);
            for (uint32_t i = 0; i < slot.page_count; ++i) {
                slot.generation[i] = slot.generation_ptr[i]
                    ? *slot.generation_ptr[i]
                    : bus_exec_page_generation(slot.page_addr[i]);
            }
            dispatch_cache_touch(cache, pc, thumb, way);
            return &slot;
        }
    }
#endif
    SlowLookupScope slow_scope;
    if (g_slow_diag.enabled) [[unlikely]] {
        SlowReason why = !slot.occupied ? kSlowEmpty
            : (slot.pc != pc || slot.thumb != uint8_t{thumb}) ? kSlowCollide
            : slot.dispatch_epoch != c.dispatch_epoch ? kSlowEpoch : kSlowGen;
        const uint64_t key = (uint64_t{unsigned(g_nds_active)} << 40) |
            (uint64_t{pc} << 1) | uint64_t{thumb};
        ++g_slow_diag.rows[key].n[why];
        if (why == kSlowGen) {
            for (uint32_t i = 0; i < slot.page_count; ++i) {
                const uint32_t live = slot.generation_ptr[i] ? *slot.generation_ptr[i]
                    : bus_exec_page_generation(slot.page_addr[i]);
                if (live != slot.generation[i]) ++g_slow_diag.gen_pages[slot.page_addr[i]];
            }
        }
        slow_scope.slot = &slot; slow_scope.key = key;
    }

    uint32_t candidate_count = 0u;
    const DispatchEntry* inactive_candidate = nullptr;
    const DispatchEntry* hit = lookup_static(
        c, pc, thumb, &candidate_count, &inactive_candidate);
    if ((hit && hit->validation) || inactive_candidate) {
        live_overlay_note_lookup(g_nds_active, pc, pc, g_cpu.R[14],
                                 g_cpu.cpsr, hit, inactive_candidate,
                                 candidate_count,
                                 hit ? "native_candidate"
                                     : "candidate_reject");
    }
    // Copied RAM code has no static entry and is handled by Tier 3. Remember
    // that definitive miss so every interpreted block does not binary-search
    // every static bank again. A single inactive validation candidate is also
    // safe to cache: its backing-page generations invalidate the entry after
    // a guest write. Multiple variants are left uncached because any one of
    // their distinct backing ranges could become live. Cache the complete
    // rejected chain against the union of its backing-page generations; this
    // prevents an FMV/current overlay generation from re-hashing every stale
    // cached candidate on every interpreted instruction.
    slot = {};
    slot.pc = pc;
    slot.thumb = static_cast<uint8_t>(thumb);
    slot.dispatch_epoch = c.dispatch_epoch;
    const DispatchEntry* const candidate = hit ? hit : inactive_candidate;
    slot.fn = hit ? hit->fn : nullptr;
    if (hit && hit->validation) {
        slot.entry = hit;
        const std::size_t run =
            nds_dispatch_index_run_start(c.dispatch_index, pc, thumb);
        slot.index_pos = run < UINT32_MAX ? static_cast<uint32_t>(run)
                                          : UINT32_MAX;
    }
    slot.validation = candidate ? candidate->validation : nullptr;
    slot.live_bank_serial = hit
        ? live_overlay_candidate_serial(g_nds_active, hit)
        : 0u;
    slot.occupied = 1u;
    if (!hit && candidate_count > 1u) {
        if (!cache_rejected_candidate_chain(c, pc, thumb, slot)) {
            slot = {};
            return nullptr;
        }
    } else if (slot.validation &&
               !cache_validation_pages(slot, slot.validation)) {
        slot = {};
        return nullptr;
    }
#if defined(NDS_MPH_SUBMIT_HLE)
    if (hit) {
        const auto replacement = mph_submit::resolve(g_nds_active, pc, thumb);
        if (replacement.guard_size) {
            // Include dependencies even for a rejected binding. Changing an
            // IRQ helper must invalidate a cached decline just like a hit.
            if (!cache_validation_pages(slot, replacement.validation)) {
                slot = {}; return nullptr;
            }
        }
        if (replacement.function) {
            CachedStaticLookup expanded = slot;
            expanded.validation = replacement.validation;
            expanded.page_count = 0;
            if (cache_validation_pages(expanded, replacement.validation)) {
                expanded.fn = replacement.function;
                slot = expanded;
            }
        }
    }
#endif
#if defined(NDS_MPH_MATH_HLE)
    // Build-selected whole-operation replacements share the existing cache
    // and content guards. Warm calls/direct links incur no HLE selector branch.
    if (hit) {
        if (auto replacement = mph_hle::resolve(g_nds_active, pc, thumb,
                                                hit->validation)) {
            slot.fn = replacement;
        }
        const auto matrix = mph_hle::resolve_matrix(g_nds_active, pc, thumb);
        if (matrix.validation) {
            if (!cache_validation_pages(slot, matrix.validation)) {
                slot = {}; return nullptr;
            }
            if (matrix.function) {
                slot.validation = matrix.validation;
                slot.fn = matrix.function;
            }
        }
    }
#endif
#if defined(NDS_MKDS_HLE)
    // A complete service proof also owns its resumable guest PCs. They need
    // not coincide with an older generated bank's split points.
    if (hit || mkds_hle::is_entry(g_nds_active, pc, thumb)) {
        const auto replacement = mkds_hle::resolve(g_nds_active, pc, thumb);
        // A rejected operation must also observe its full range. Otherwise a
        // later repair on a page outside the native prefix leaves a cached
        // native answer that never retries the HLE identity proof.
        if (replacement.guard_size) {
            const uint32_t last = (replacement.guard_start + replacement.guard_size - 1) & ~0xFFFu;
            for (uint32_t page = replacement.guard_start & ~0xFFFu;; page += 4096u) {
                if (!cache_page_generation(slot, page, ~0ull)) { slot = {}; return nullptr; }
                if (page == last) break;
            }
        }
        if (replacement.function) {
            // A generated entry can prove only a prefix or a loop block.
            // HLE needs the whole operation, including literal pools. Carry
            // that proof through cache, direct links and active write guards.
            CachedStaticLookup expanded = slot;
            expanded.validation = replacement.validation;
            expanded.page_count = 0;
            if (cache_validation_pages(expanded, replacement.validation)) {
                expanded.fn = replacement.function;
                slot = expanded;
            }
        }
    }
#endif
    dispatch_cache_touch(cache, pc, thumb, way);
    if (hit && slot.page_count) watch_candidate_run(c, pc, thumb, slot);
    return slot.fn ? &slot : nullptr;
}

// Single dispatch chokepoint. Both consumers -- runtime_dispatch (native
// entry) and nds_has_bank (Tier 3's per-instruction takeover poll) -- go
// through here, on both CPUs, so one branch covers the whole selector.
//
// The forced miss is applied AFTER the real lookup, not instead of it. Short-
// circuiting ahead of the cache would delete the very per-instruction poll
// cost the campaign exists to measure and would report a flattering number
// for a path no player ever runs. The lookup runs, the result is discarded.
const CachedStaticLookup* lookup_static_cached(const CpuCtx& c, uint32_t pc,
                                               bool thumb) {
    const CachedStaticLookup* hit = lookup_static_cached_impl(c, pc, thumb);
    if (!g_nds_force_tier3 || !hit || static_bios_pc(pc)) return hit;
    ++g_nds_force_tier3_misses;
    return nullptr;
}

bool arm_static_guard(const NdsStaticValidation* validation,
                      StaticExecutionGuard& guard) {
    guard = {};
    if (!validation) return true;
    guard.validation = validation;
    auto add_page = [&](uint32_t page, uint64_t blocks) {
        for (uint32_t i = 0u; i < guard.page_count; ++i) {
            if (guard.page_addr[i] == page) {
                if (guard.generation_ptr[i]) bus_code_watch(page, blocks);
                return true;
            }
        }
        if (guard.page_count >= 4u) return false;
        const uint32_t i = guard.page_count++;
        guard.page_addr[i] = page;
        // Same snapshot rule as cache_page_generation: main RAM pages keep
        // the exact code generation cell the dispatch cache uses.
        if (uint32_t* cell = bus_code_watch(page, blocks)) {
            guard.generation_ptr[i] = cell;
            guard.generation[i] = *cell;
        } else {
            bus_code_watch_page(page);
            guard.generation[i] = bus_exec_page_generation(page);
        }
        return true;
    };
    return for_each_validation_range(
        validation, [&](const NdsStaticValidationRange& range) {
            if (!range.expected || range.size == 0u) return false;
            const uint64_t end = uint64_t{range.addr} + range.size;
            if (end > 0x1'0000'0000ull) return false;
            const uint32_t last = static_cast<uint32_t>(end - 1u);
            const uint32_t first_page = range.addr & ~0xFFFu;
            const uint32_t last_page = last & ~0xFFFu;
            for (uint32_t page = first_page;; page += 4096u) {
                if (!add_page(page, range_page_blocks(range.addr, last, page)))
                    return false;
                if (page == last_page) break;
            }
            return true;
        });
}

bool cached_static_guard(const CachedStaticLookup& cached,
                         StaticExecutionGuard& guard) {
    guard = {};
    if (!cached.validation) return true;
    // lookup_static_cached() just proved this exact slot live using these
    // generation values. Copy that validated snapshot into the active guard
    // instead of resolving and rereading the same pages a second time.
    // Fall back to the reference builder if a future cache representation
    // does not carry the complete guard snapshot.
    if (cached.page_count == 0u || cached.page_count > 4u)
        return arm_static_guard(cached.validation, guard);

    guard.validation = cached.validation;
    guard.page_count = cached.page_count;
    for (uint32_t i = 0; i < cached.page_count; ++i) {
        guard.page_addr[i] = cached.page_addr[i];
        guard.generation[i] = cached.generation[i];
        guard.generation_ptr[i] = cached.generation_ptr[i];
    }
    return true;
}

bool guard_generation_changed(const StaticExecutionGuard& guard) {
    if (!guard.validation) return false;
    for (uint32_t i = 0; i < guard.page_count; ++i) {
        const uint32_t live_generation = guard.generation_ptr[i]
            ? *guard.generation_ptr[i]
            : bus_exec_page_generation(guard.page_addr[i]);
        if (live_generation != guard.generation[i])
            return true;
    }
    return false;
}

bool write_may_change_guard(const StaticExecutionGuard& guard,
                            const uint32_t* first,uint32_t count) {
    for(uint32_t page=0;page<guard.page_count;++page)
        if(nds_physical_write_may_touch(first,count,guard.generation_ptr[page]))return true;
    return false;
}

bool refresh_guard_after_generation_change(StaticExecutionGuard& guard) {
    if (!guard.validation) return true;
    if (!validation_identity_live(guard.validation)) return false;
    watch_validation_blocks(guard.validation, guard);
    for (uint32_t i = 0; i < guard.page_count; ++i) {
        guard.generation[i] = guard.generation_ptr[i]
            ? *guard.generation_ptr[i]
            : bus_exec_page_generation(guard.page_addr[i]);
    }
    return true;
}

bool active_static_code_changed() {
    return g_static_guard && g_static_guard->invalidated;
}

struct LinkGuard {
    const NdsStaticValidation* validation = nullptr;
    // Mirrors CachedStaticLookup::live_bank_serial so a link hit keeps
    // live_overlay's native_hits accounting identical to a cache hit.
    // A serial is only ever nonzero for a live shard, which is always
    // content validated, so it can live in the guard record and stay out
    // of the 24-byte slot.
    uint32_t serial = 0u;
    uint32_t page_count = 0u;
    uint32_t page_addr[4]{};
    uint32_t generation[4]{};
    const uint32_t* generation_ptr[4]{};
};

struct StaticGuardScope {
    StaticExecutionGuard active;
    StaticExecutionGuard* saved;
    StaticGuardScope() : saved(g_static_guard) { g_static_guard = nullptr; }
    ~StaticGuardScope() {
        // A nested static call may write through an alias of its caller's
        // backing page. Revalidate the saved guard once on unwind so that
        // write cannot be lost when the outer guard becomes active again.
        if (saved && !saved->invalidated && guard_generation_changed(*saved) &&
            !refresh_guard_after_generation_change(*saved)) {
            saved->invalidated = true;
        }
        g_static_guard = saved;
        if (saved && saved->invalidated) request_yield_poll();
    }
    // Split in two so the dispatch-cost sampler can close its region between
    // the machinery (guard construction) and the guest code (fn()). Timing
    // fn() would make literal_call inclusive of the entire callee and every
    // dispatch nested inside it, so the per-class buckets would nest and
    // their sum would exceed wall time. prepare() does exactly what call()'s
    // first half did, in the same order and with the same side effects.
    bool prepare(const CachedStaticLookup* hit) {
        if (!hit || !hit->fn ||
            !cached_static_guard(*hit, active))
            return false;
        g_static_guard = &active;
        ready = hit->fn;
        return true;
    }
    // B2 linked entry. Identical to prepare() with the same resolution, but
    // sourced from a link slot's own snapshot instead of a cache slot's, so
    // the hot path never has to materialize a 128-byte CachedStaticLookup.
    // guard == null is the immutable-target case, whose guard is empty --
    // exactly what cached_static_guard() produces for a null validation.
    bool prepare_linked(void (*fn)(void), const LinkGuard* guard) {
        if (!fn) return false;
        if (guard) {
            active.validation = guard->validation;
            active.page_count = guard->page_count;
            for (uint32_t i = 0u; i < guard->page_count; ++i) {
                active.page_addr[i] = guard->page_addr[i];
                active.generation[i] = guard->generation[i];
                active.generation_ptr[i] = guard->generation_ptr[i];
            }
        }
        g_static_guard = &active;
        ready = fn;
        return true;
    }
    void invoke() { ready(); }
    bool call(const CachedStaticLookup* hit) {
        if (!prepare(hit)) return false;
        invoke();
        return true;
    }
    void (*ready)(void) = nullptr;
};

// ── B2 validated direct linking ──────────────────────────────────────
// A link slot holds one literal transfer's already-resolved target in the
// CALLER's data. It replaces the g_dispatch_cache probe (a direct-mapped
// 8 MiB-per-CPU table, i.e. a near-certain cache + TLB miss pair on every
// hot dispatch) with a compare against storage the callsite has just
// touched. It replaces NOTHING else: the guest-visible sequence -- LR/R15
// publication by the emitted code, the content guard, the generation
// revalidation, ordered overlapping-bank selection, and the slice-yield
// preemption point for tail transfers -- is preserved exactly.
//
// SAFETY ARGUMENT, in the order the checks run:
//  1. `key` pins a resolution to one (link epoch, CPU). The link epoch
//     bumps on every nds_register_dispatch, every nds_unregister_dispatch,
//     and every runtime_init, so any change to the set of candidate banks
//     invalidates every slot in the program at once, with no walk over
//     emitted code and no registry of slots. This is the same invalidation
//     event the dispatch cache uses, taken globally instead of per CPU
//     (an ARM7 bank load also drops ARM9 slots; bank loads are rare).
//  2. CPSR.T must still agree with the mode the target was resolved in.
//     B/BL never interwork, so this normally holds, but the runtime, not
//     the emitter, gets to decide.
//  3. A content-validated target revalidates its backing-page generations
//     on EVERY use from the snapshot taken at resolve time -- byte for
//     byte what cached_lookup_live() does for a cache hit. A guest write
//     to the target's pages therefore downgrades the slot to the full
//     dispatcher on the very next transfer, which re-resolves through
//     lookup_static_cached() and so re-runs the full byte-identity proof.
//  4. Resolution itself always goes through lookup_static_cached(), never
//     a private search, so the ranked winner among co-validating candidates
//     (largest owned span, first-registered on a tie; dispatch_lookup.h) is
//     inherited rather than reimplemented.
//
// The slot is pure cache: clearing one at any point is always correct.
// Stable addresses: a slot stores a raw pointer to one of these. Cleared
// whenever the link epoch bumps, at which point no slot can reach one.
std::deque<LinkGuard> g_link_guards;
constexpr std::size_t kLinkGuardCap = 1u << 18u;
uint32_t g_link_epoch = 1u;
uint64_t g_link_hits[2]{};
uint64_t g_link_resolves[2]{};
uint64_t g_link_falls[2]{};
// beads-yjp.67 inline-leaf accounting. `admits` counts expansions actually
// run inline; `falls` counts sites that dropped to the faithful link call
// because the slot was unresolved, the resolution named a different body, or
// the content guard had moved.
uint64_t g_inline_leaf_admits[2]{};
uint64_t g_inline_leaf_falls[2]{};

bool configured_inline_leaves() {
    static const bool enabled = [] {
        const char* value = std::getenv("NDS_INLINE_LEAVES");
        if (!value || (value[0] == '1' && value[1] == '\0')) return true;
        if (value[0] == '0' && value[1] == '\0') return false;
        std::fprintf(stderr,
                     "invalid NDS_INLINE_LEAVES value (expected 0 or 1); "
                     "running every inlined leaf through the dispatcher\n");
        return false;
    }();
    return enabled;
}
bool g_inline_leaves = true;

bool configured_direct_link() {
    static const bool enabled = [] {
        const char* value = std::getenv("NDS_DIRECT_LINK");
        if (!value || (value[0] == '1' && value[1] == '\0')) return true;
        if (value[0] == '0' && value[1] == '\0') return false;
        std::fprintf(stderr,
                     "invalid NDS_DIRECT_LINK value (expected 0 or 1); "
                     "using the unlinked dispatcher\n");
        return false;
    }();
    return enabled;
}
bool g_direct_link = true;

// DEEP-TRACE POLICY, decided explicitly and deliberately NOT the bus fast
// path's policy. The bus fast path gates on g_runtime_deep_trace because it
// SKIPS the per-access ring recording, so a fast hit is invisible to a
// query surface that would otherwise have seen it. A link hit skips nothing
// observable: it enters the very same dispatch loop and emits the very same
// RUNTIME_TRACE_DISPATCH event, the same slice-yield decision, the same
// dispatch_total, and (below) the same live-overlay native-hit accounting.
// The only diagnostic that moves is the cache_hit / cache_slow_lookup
// split, which is the measurement of this feature, not a casualty of it.
//
// Gating on deep trace would also make the feature UNTESTABLE at the level
// that matters: --serve keeps deep trace on, so the byte-exact checkpoint
// probe would have compared two identical unlinked legs and reported a
// meaningless pass. Linking is therefore live in every mode, and
// NDS_DIRECT_LINK=0 remains the single, total off switch for oracle probes
// and debugging.
inline bool link_enabled() { return g_direct_link; }

inline uint32_t link_key() {
    return (g_link_epoch << 1u) | static_cast<uint32_t>(g_nds_active);
}

// Every region link is stale, and so is the code of any region on the host
// stack: each returns at its next poll (nds_region_poll).
void region_code_changed() {
#if defined(NDS_REGIONS)
    if (++g_region_epoch == 0u) g_region_epoch = 1u;
    g_nds_fast_limit = 0u;
#endif
}

void link_epoch_bump() {
    if (++g_link_epoch == 0u) g_link_epoch = 1u;
    g_link_guards.clear();
    region_code_changed();
}

// Fast admission test for an already-resolved slot. Deliberately does not
// touch the guard: the generation check is a separate, colder step.
inline bool link_slot_ready(const NdsLinkSlot* slot) {
    return slot->key == link_key() && slot->fn != nullptr &&
        (((g_cpu.cpsr & CPSR_T_BIT) != 0u) ==
         ((slot->target_pc & 1u) != 0u));
}

inline bool link_guard_live(const LinkGuard* guard) {
    for (uint32_t i = 0u; i < guard->page_count; ++i) {
        const uint32_t live = guard->generation_ptr[i]
            ? *guard->generation_ptr[i]
            : bus_exec_page_generation(guard->page_addr[i]);
        if (live != guard->generation[i]) return false;
    }
    return true;
}

// Publish a resolved lookup into a slot. Mirrors the exact snapshot the
// dispatch cache would have held, so the two paths cannot disagree.
void link_slot_fill(NdsLinkSlot* slot, const CachedStaticLookup* hit) {
    // A record belongs to its slot until the link epoch moves, and a refill
    // reuses it: a target whose pages keep being written re-resolves all
    // session long, and a fresh record each time would fill the pool. Nobody
    // else holds it (prepare_linked copies), and slot->fn == nullptr alone
    // keeps the slot from being admitted.
    LinkGuard* record = ((slot->key ^ link_key()) >> 1u) == 0u
        ? static_cast<LinkGuard*>(const_cast<void*>(slot->guard))
        : nullptr;
    slot->fn = nullptr;
    if (!record) {
        slot->guard = nullptr;
        slot->key = 0u;
    }
    if (!hit || !hit->fn) return;
    if (hit->validation) {
        // Only the complete snapshot is linkable. A cache entry that could
        // not record its pages falls back to the dispatcher forever, which
        // is correct and rare.
        if (hit->page_count == 0u || hit->page_count > 4u) return;
        // One record per callsite that has run since the last epoch bump.
        // Past the cap, new validated callsites stay on the dispatcher until
        // the next bank event clears the pool.
        if (!record) {
            if (g_link_guards.size() >= kLinkGuardCap) return;
            record = &g_link_guards.emplace_back();
        }
        LinkGuard& guard = *record;
        guard.validation = hit->validation;
        guard.serial = hit->live_bank_serial;
        guard.page_count = hit->page_count;
        for (uint32_t i = 0u; i < hit->page_count; ++i) {
            guard.page_addr[i] = hit->page_addr[i];
            guard.generation[i] = hit->generation[i];
            guard.generation_ptr[i] = hit->generation_ptr[i];
        }
        slot->guard = &guard;
    } else if (record) {
        *record = LinkGuard{};  // immutable target: an empty guard
    }
    slot->fn = hit->fn;
    slot->key = link_key();
}

// Admit an already-resolved slot for this transfer. Returns the slot's
// guard record through `guard` (null for an immutable target, which needs
// none) and false whenever the slot must fall back to the dispatcher.
bool link_slot_admit(const NdsLinkSlot* slot, const LinkGuard** guard) {
    if (!link_slot_ready(slot)) return false;
    const LinkGuard* g = static_cast<const LinkGuard*>(slot->guard);
    if (g && !link_guard_live(g)) return false;
    *guard = g;
    return true;
}

// Bracket the static function range containing `pc` in a dispatch table
// (sorted by addr): [*start, *end). Returns false if the table is empty or
// `pc` precedes the first entry. Used only by the dispatch-miss diagnostic
// to localize a non-function-start entry to its containing recompiled func.
bool bracket_static_range(const DispatchEntry* table, unsigned len,
                          uint32_t pc, uint32_t* start, uint32_t* end) {
    if (!table || len == 0) return false;
    unsigned lo = 0, hi = len;
    while (lo < hi) {                       // first index with addr > pc
        unsigned mid = (lo + hi) >> 1u;
        if (table[mid].addr <= pc) lo = mid + 1u; else hi = mid;
    }
    if (lo == 0) return false;              // pc precedes the first entry
    *start = table[lo - 1u].addr;
    unsigned j = lo;                        // first entry with a larger addr
    while (j < len && table[j].addr == *start) ++j;
    *end = (j < len) ? table[j].addr : *start;
    return true;
}
}  // namespace

extern "C" void runtime_request_yield_poll(void) { request_yield_poll(); }

// Narrow re-arm for sites that must invalidate the deadline but have no
// reason to force the hint's other consumers (io.cpp's irq_recompute is the
// motivating case: an IRQ that becomes pending must be delivered at the next
// instruction boundary, and the fast tick path does not look at it).
extern "C" void runtime_clear_fast_limit(void) { g_nds_fast_limit = 0u; }

// Dynarmic watches page-generation cells, not code-generation cells, and
// sees every store (its main window publishes all of them, bus.cpp).
static inline void publish_native_write(const uint32_t* page_cells,
                                        uint32_t count) {
#if defined(NDS_ARM9_DYNARMIC)
    nds_arm9_native_note_write_pages(page_cells,count);
#else
    (void)page_cells; (void)count;
#endif
}

static void publish_code_write(const uint32_t* first,uint32_t count) {
    // beads-yjp.28: every guest RAM write to a watched page of an untracked
    // backing, and every write to a tracked backing (main RAM, ITCM, ARM7
    // WRAM) that touches watched code, funnels through here -- the slow bus
    // path (bus.cpp note_ram_write) and the generated-bank inline fast path
    // (runtime_arm.h nds_busf_note_write) alike -- so this counter lets the
    // coverage page cache trust an untracked page between writes. Tracked
    // pages compare their page generation instead (coverage_manifest.h).
    ++g_coverage_write_epoch;
    if (g_static_guard && !g_static_guard->invalidated &&
        write_may_change_guard(*g_static_guard,first,count) &&
        guard_generation_changed(*g_static_guard)) {
        if (!refresh_guard_after_generation_change(*g_static_guard)) {
            g_static_guard->invalidated = true;
            request_yield_poll();
        }
    }
}

// ABI 7 store publisher (nds_busf_note_write, bus.cpp note_ram_write). A
// window without code tracking publishes its page cells as before. On
// tracked backings (main RAM, ITCM, ARM7 WRAM), only code generations whose
// watched blocks the store overlaps move; a store that overlaps none changes
// no byte any cached snapshot depends on and publishes nothing. Coverage
// (coverage_note_exec) compares tracked page generations directly, so it
// needs no epoch bump for those stores.
extern "C" void runtime_note_code_store(const NdsBusFastWin* w, uint32_t off,
                                        uint32_t width) {
    if (!width) return;
    const uint32_t first = off >> 12u;
    const uint32_t pages = ((off + width - 1u) >> 12u) - first + 1u;
    publish_native_write(w->gen + first, pages);
    if (!w->code_gen) {
        bus_code_diag_untracked(w);
        publish_code_write(w->gen + first, pages);
        return;
    }
    uint32_t count = 0u;
    if (const uint32_t* cells = bus_code_store(w, off, width, &count)) {
        region_code_changed();
        publish_code_write(cells, count);
    }
}
// Page-cell publisher kept for the non-main slow path and for shards built
// against ABI <= 6, which call it on every store with page-generation
// cells. Main-RAM cells bump their whole pages' code generations.
extern "C" void runtime_note_code_write_pages(const uint32_t* first,uint32_t count) {
    publish_native_write(first, count);
    if (const uint32_t* cells = bus_code_store_pages(first, count)) {
        region_code_changed();
        publish_code_write(cells, count);
        return;
    }
    publish_code_write(first,count);
}
extern "C" void runtime_note_code_write(void) {
    publish_native_write(nullptr, 0);
    bus_code_store_all();
    region_code_changed();
    publish_code_write(nullptr,0);
}

extern "C" uint64_t* runtime_native_store_epoch(void) {
    return &g_coverage_write_epoch;
}
extern "C" uint32_t runtime_native_store_window(void) {
    // Nested callers are revalidated by StaticGuardScope on unwind. An active
    // current guard and all traced execution keep immediate callback handling.
    return !g_runtime_deep_trace && !g_static_guard;
}

extern "C" void runtime_note_live_write(uint32_t addr, uint32_t width,
                                        uint32_t old_value,
                                        uint32_t new_value) {
    live_overlay_note_write(g_nds_active, g_cpu.R[15], addr, width,
                            old_value, new_value);
}

// ── Dispatch registration threading convention ─────────────────────────
// nds_register_dispatch / nds_unregister_dispatch mutate ctx.banks and
// ctx.dispatch_index as raw std::vectors, and the lookup path reads those
// vectors with no lock or atomics. That is sound only because every caller
// runs on the single emulation thread: static banks are registered from
// main() before the scheduler starts, and live-overlay banks from
// live_overlay_poll() at the scheduler rendezvous (scheduler.cpp:462).
// The live-overlay prepare worker deliberately stops at LoadLibrary +
// preflight and hands the prepared bank back through a queue precisely so
// that it never touches these vectors.
//
// Debug builds pin the first caller's thread and assert every later call
// matches; the check compiles out entirely under NDEBUG (Release), where
// the registration path is on the boot/publication path and not hot enough
// to matter either way.
#if !defined(NDEBUG)
namespace {
std::thread::id g_dispatch_thread{};
bool g_dispatch_thread_bound = false;

void assert_dispatch_thread(const char* who) {
    const std::thread::id self = std::this_thread::get_id();
    if (!g_dispatch_thread_bound) {
        g_dispatch_thread = self;
        g_dispatch_thread_bound = true;
        return;
    }
    if (g_dispatch_thread == self) return;
    std::fprintf(stderr,
                 "[dispatch] %s called off the emulation thread; the dispatch "
                 "index is not thread-safe\n", who);
    std::abort();
}
}  // namespace
#define NDS_ASSERT_DISPATCH_THREAD(who) assert_dispatch_thread(who)
#else
#define NDS_ASSERT_DISPATCH_THREAD(who) ((void)0)
#endif

// Re-pin the dispatch-registration thread. Only for a runner that moves
// emulation onto a different thread after boot; the debug assert otherwise
// binds itself to the first caller.
extern "C" void nds_dispatch_bind_thread(void) {
#if !defined(NDEBUG)
    g_dispatch_thread = std::this_thread::get_id();
    g_dispatch_thread_bound = true;
#endif
}

extern "C" void nds_register_dispatch(int cpu, const DispatchEntry* t,
                                      unsigned len, uint32_t exc_base) {
    NDS_ASSERT_DISPATCH_THREAD("nds_register_dispatch");
    CpuCtx& ctx = g_ctx[cpu & 1];
    ctx.banks.push_back({t, len});
    nds_dispatch_index_add(ctx.dispatch_index, t, len);
    ctx.exc_base = exc_base;
    // A PC cached as absent before a newly registered bank may now resolve.
    // Direct-link slots are invalidated wholesale by the same event: the
    // upgrade from dispatcher to native for a target this bank now owns is
    // the slot's next resolve.
    link_epoch_bump();
    if (++ctx.dispatch_epoch == 0u) {
        clear_dispatch_cache_cpu(cpu);
        ctx.dispatch_epoch = 1u;
    }
}

extern "C" void nds_unregister_dispatch(int cpu, const DispatchEntry* t,
                                         unsigned len) {
    NDS_ASSERT_DISPATCH_THREAD("nds_unregister_dispatch");
    CpuCtx& ctx = g_ctx[cpu & 1];
    ctx.banks.erase(
        std::remove_if(ctx.banks.begin(), ctx.banks.end(),
                       [&](const DispatchBank& bank) {
                           return bank.table == t && bank.len == len;
                       }),
        ctx.banks.end());
    std::unordered_set<const DispatchEntry*> removed;
    removed.reserve(len);
    for (unsigned i = 0u; i < len; ++i) removed.insert(&t[i]);
    ctx.dispatch_index.erase(
        std::remove_if(ctx.dispatch_index.begin(), ctx.dispatch_index.end(),
                       [&](const DispatchEntry* entry) {
                           return removed.count(entry) != 0u;
                       }),
        ctx.dispatch_index.end());
    // Downgrade every slot back to the dispatcher; any that pointed into
    // this bank's bodies can no longer be reached without re-resolving.
    link_epoch_bump();
    if (++ctx.dispatch_epoch == 0u) {
        clear_dispatch_cache_cpu(cpu);
        ctx.dispatch_epoch = 1u;
    }
}

extern "C" void nds_register_hle_profile_descriptors(
        int cpu, const NdsHleProfileDescriptor* const* descriptors,
        unsigned count) {
#if defined(NDS_PROFILE_HLE_HEAT)
    for (unsigned index = 0; index < count; ++index) {
        const NdsHleProfileDescriptor* descriptor = descriptors[index];
        if (!descriptor || hle_stats(descriptor)) continue;
        g_hle_heat.push_back(HleHeatStats{descriptor, cpu & 1});
    }
#else
    (void)cpu;
    (void)descriptors;
    (void)count;
#endif
}

extern "C" NdsHleProfileToken runtime_hle_profile_begin(
        const NdsHleProfileDescriptor* descriptor) {
    NdsHleProfileToken token{};
#if defined(NDS_PROFILE_HLE_HEAT)
    HleHeatStats* stats = hle_stats(descriptor);
    if (!stats) return token;
    ++stats->entries;
    if (stats->cpu != static_cast<int>(g_nds_active) ||
        !g_static_guard ||
        descriptor->validation != g_static_guard->validation) {
        ++stats->guard_mismatches;
        return token;
    }
    const uint32_t pc = g_cpu.R[15] & ~1u;
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
    if (thumb != (descriptor->thumb != 0u) ||
        pc < descriptor->address || pc >= descriptor->end_address) {
        ++stats->pc_mismatches;
        return token;
    }
    if (pc == descriptor->address) ++stats->start_entries;
    else ++stats->resume_entries;
    token.active = 1u;
    token.depth = ++g_hle_active_depth[g_nds_active];
    if (token.depth > 1u) ++stats->nested_entries;
    stats->max_depth = std::max(stats->max_depth, token.depth);
    const unsigned log2 = hle_sample_log2();
    const uint64_t mask = (uint64_t{1} << log2) - 1u;
    const uint64_t eligible = stats->start_entries + stats->resume_entries;
    if (((eligible - 1u + hle_sample_phase()) & mask) != 0u) return token;
    ++stats->sampled_segments;
    token.sampled = 1u;
    token.irq_epoch = g_hle_irq_epoch[g_nds_active];
    token.instructions = g_insn_count[g_nds_active];
    token.cycles = g_runtime_cycles;
    token.host_ns = hle_host_ns();
#else
    (void)descriptor;
#endif
    return token;
}

extern "C" void runtime_hle_profile_end(
        const NdsHleProfileDescriptor* descriptor,
        NdsHleProfileToken token) {
#if defined(NDS_PROFILE_HLE_HEAT)
    HleHeatStats* stats = hle_stats(descriptor);
    if (!stats || !token.active) return;
    if (g_hle_active_depth[g_nds_active] != token.depth) {
        ++stats->depth_mismatches;
        g_hle_active_depth[g_nds_active] =
            token.depth == 0u ? 0u : token.depth - 1u;
    } else {
        --g_hle_active_depth[g_nds_active];
    }
    const bool unwinding = runtime_unwinding();
    if (unwinding) {
        ++stats->unwind_segments;
    } else {
        ++stats->normal_segments;
    }
    if (!token.sampled) return;
    const uint64_t end_ns = hle_host_ns();
    const uint64_t end_instructions = g_insn_count[g_nds_active];
    const uint64_t end_cycles = g_runtime_cycles;
    if (token.irq_epoch != g_hle_irq_epoch[g_nds_active]) {
        ++stats->irq_rejects;
        return;
    }
    const uint64_t instructions = end_instructions - token.instructions;
    if (instructions == 0u ||
        instructions > descriptor->instruction_count) {
        ++stats->instruction_rejects;
        return;
    }
    ++stats->accepted_samples;
    if (unwinding) ++stats->accepted_unwind_samples;
    else ++stats->accepted_normal_samples;
    stats->host_ns += end_ns - token.host_ns;
    stats->instructions += instructions;
    stats->cycles += end_cycles - token.cycles;
#else
    (void)descriptor;
    (void)token;
#endif
}

extern "C" void nds_set_cycle_cap(unsigned long long cap) {
    g_cycle_cap = cap;
    g_nds_fast_limit = 0u;      // the deadline is derived from the cap
}
extern "C" void nds_reschedule_slice(unsigned long long system_deadline) {
    const unsigned long long cpu_deadline =
        (g_nds_active == NDS_ARM9)
            ? (system_deadline << g_nds_arm9_clock_shift) : system_deadline;
    if (g_cycle_cap == 0 || cpu_deadline < g_cycle_cap) {
        g_cycle_cap = cpu_deadline;
        // A device scheduled an EARLIER deadline than the published limit.
        g_nds_fast_limit = 0u;
    }
}

// Tier-3 helpers: does the active CPU have a Tier-1 bank fn at (pc, thumb)?
// And is this slice's cycle cap reached? (The interpreter uses these to
// decide when to hand control back to the dispatcher / scheduler.)
extern "C" int nds_has_bank(uint32_t pc, int thumb) {
    const CpuCtx& c = g_ctx[g_nds_active];
    return lookup_static_cached(c, pc & ~1u, thumb != 0) ? 1 : 0;
}
extern "C" int nds_slice_over(void) {
    return (g_cycle_cap != 0 && g_runtime_cycles >= g_cycle_cap) ? 1 : 0;
}
extern "C" uint32_t nds_exception_base(void) {
    return g_ctx[g_nds_active].exc_base;
}

// Terminal halt for the active CPU: unwind now and don't resume it.
extern "C" void nds_halt(const char* reason) {
    g_nds_terminal = true;
    g_nds_halt_reason = reason;
    request_yield_poll();
}

// Slice control used by the scheduler: arm the cycle cap, clear terminal.
extern "C" void nds_slice_begin(unsigned long long cap) {
    g_nds_terminal = false;
    g_cycle_cap = cap;
    request_yield_poll();
}

// ── Trace ring (dispatch / branch / swi / irq events) ───────────────────
namespace {
constexpr uint32_t kTraceSize = 4096;
RuntimeTraceEntry g_trace[kTraceSize] = {};
uint32_t g_trace_w = 0, g_trace_count = 0, g_trace_seq = 0;
const char* trace_kind_name(uint32_t k) {
    switch (k) {
        case RUNTIME_TRACE_DISPATCH: return "dispatch";
        case RUNTIME_TRACE_EXCHANGE: return "exchange";
        case RUNTIME_TRACE_SWI:      return "swi";
        case RUNTIME_TRACE_MEM_WRITE:return "mem_w";
        case RUNTIME_TRACE_BRANCH:   return "branch";
        case RUNTIME_TRACE_IRQ:      return "irq";
        case RUNTIME_TRACE_CALL:     return "call";
        case RUNTIME_TRACE_MEM_READ: return "mem_r";
        default:                     return "?";
    }
}
}  // namespace

extern "C" uint32_t g_runtime_deep_trace = 1u;

extern "C" void runtime_set_deep_trace(uint32_t on) {
    g_runtime_deep_trace = on ? 1u : 0u;
    nds_insn_hook_recompute();
}

// Out-of-line recording body. The disarmed test moved into the inline
// runtime_trace_event() in runtime_arm.h (beads-yjp.70 phase 2 B) so the
// generated per-store / per-branch site is a load and a not-taken branch
// rather than a five-argument call. The test is repeated here because the
// pre-inline shard ABI symbol and every non-inlined caller land directly on
// this body, and the ring must never record while disarmed.
extern "C" void runtime_trace_event_slow(uint32_t kind, uint32_t pc,
                                        uint32_t addr, uint32_t value,
                                        uint32_t aux) {
    // The trace ring is diagnostic state, not guest-visible state. Avoid all
    // recording overhead during normal play; the debug server can enable it
    // live with the deep_trace command when a trace is needed.
    if (!g_runtime_deep_trace) return;
    RuntimeTraceEntry& e = g_trace[g_trace_w];
    e.seq = ++g_trace_seq; e.cycles = g_runtime_cycles; e.kind = kind;
    e.pc = pc; e.cpsr = g_cpu.cpsr; e.addr = addr; e.value = value; e.aux = aux;
    e.r0 = g_cpu.R[0]; e.r1 = g_cpu.R[1]; e.r2 = g_cpu.R[2]; e.r3 = g_cpu.R[3];
    e.r4 = g_cpu.R[4]; e.r5 = g_cpu.R[5]; e.r12 = g_cpu.R[12];
    e.r13 = g_cpu.R[13]; e.r14 = g_cpu.R[14];
    g_trace_w = (g_trace_w + 1u) % kTraceSize;
    if (g_trace_count < kTraceSize) ++g_trace_count;
}

extern "C" void runtime_trace_reset(void) {
    g_trace_w = g_trace_count = g_trace_seq = 0;
    g_runtime_cycles = 0;
    // Always on: the per-insn hook owns the insn9/insn7 retired counters
    // (event ordinals for run_to_event / traversal / selftest), which must
    // count in every mode. The deep-trace policy only gates the hook's
    // ring-entry payload (see nds_note_insn_retired).
    g_runtime_insn_trace = 1u;
}

extern "C" void runtime_trace_dump_recent(uint32_t max_entries) {
    if (max_entries > g_trace_count) max_entries = g_trace_count;
    std::fprintf(stderr, "[trace] last %u event(s):\n", max_entries);
    uint32_t start = (g_trace_w + kTraceSize - max_entries) % kTraceSize;
    for (uint32_t i = 0; i < max_entries; ++i) {
        const RuntimeTraceEntry& e = g_trace[(start + i) % kTraceSize];
        std::fprintf(stderr,
            "  #%u %-8s pc=0x%08X cpsr=0x%08X addr=0x%08X val=0x%08X aux=0x%X "
            "sp=0x%08X lr=0x%08X\n",
            e.seq, trace_kind_name(e.kind), e.pc, e.cpsr, e.addr, e.value,
            e.aux, e.r13, e.r14);
    }
}

extern "C" uint32_t runtime_trace_copy_recent(RuntimeTraceEntry* out,
                                              uint32_t max_entries) {
    if (!out || !max_entries) return 0;
    if (max_entries > g_trace_count) max_entries = g_trace_count;
    uint32_t start = (g_trace_w + kTraceSize - max_entries) % kTraceSize;
    for (uint32_t i = 0; i < max_entries; ++i)
        out[i] = g_trace[(start + i) % kTraceSize];
    return max_entries;
}

namespace {
// Pending melonDS ARM::Cycles debt carried across a HALT. This is distinct
// from g_runtime_cycles (the committed CPU timestamp) and is saved/restored by
// the dual-CPU scheduler just like the call-return stack.
uint32_t g_deferred_cycles = 0;
}

// Per-instruction hook, fired once at the top of every recompiled-bank guest
// instruction (g_runtime_insn_trace on). Bumps the active CPU's retired-insn
// counter so insn9/insn7 can anchor the fp-stream bisector. Tier-3 bumps the
// same counters from its own step loop (tier3.cpp).
extern "C" void runtime_insn_fp(void) {
    nds_note_insn_retired(g_nds_active);
    // Timing belongs to each generated instruction's runtime_tick expression,
    // not this observer. ARM7 AddCycles_CD/CDI reconstructs the complete
    // nonsequential code cost; adding the sequential correction here too
    // double-charges loads when ARM7 executes on the 16-bit main-RAM bus.
}
extern "C" void runtime_fp_reset(void) {}
extern "C" uint32_t runtime_fp_count(void) { return 0; }
extern "C" uint32_t runtime_fp_save_file(const char*) { return 0; }

// ── Tick / yield ────────────────────────────────────────────────────────
namespace {
// Publish the deadline. Called only from a faithful scan that has just
// established there is nothing to service right now — the bank path's
// runtime_should_yield_slow, and the Tier-3 loop's own exit scan through
// runtime_publish_fast_limit().
//
// It deliberately does NOT consult g_yield_poll_hint. On the bank path the
// hint is provably zero here (both call sites reach this either inside the
// hint-clear branch or immediately after clearing it), so the check was
// always dead; and Tier 3 does not maintain that flag at all, so requiring
// it would have silently pinned the deadline at zero for every fully
// interpreted stretch — which is exactly what the first Tier-3 measurement
// showed. Instead the four conditions the hint stood for that this function
// could not otherwise see are checked directly below. That makes the
// predicate self-sufficient and identical for both tiers.
//
// The limit is the scheduler's LIVE slice cap and nothing else. That is the
// dual-CPU safety argument in one line: runtime_should_yield already bounds
// every inline run by g_cycle_cap, so a fast run bounded by the same value
// cannot carry this CPU one cycle further than the faithful path would have,
// and therefore cannot cross a rendezvous the peer could observe.
//
// Every disqualifying condition below yields zero — "always take the
// faithful path". A too-small limit is only slow, never wrong.
void publish_fast_limit() {
    // Diagnostics: one counter per CPU and outcome (runtime_fast_limit_stats,
    // perf log "fast_limit"). This is the slow path's own publisher, never
    // the per-instruction path.
    unsigned long long* const why =
        g_fast_limit_reasons[g_nds_active == NDS_ARM7 ? 1 : 0];
    unsigned reason = kFastLimitPublished;
    if (!g_cycle_fast_limit_enabled ||      // selector: NDS_CYCLE_FAST_LIMIT=0
        !g_cpu_fast_poll ||                 // faithful full-poll reference mode
        g_runtime_break_pc ||               // per-PC predicate, not cycle-based
        g_insn_hook_armed ||                // per-insn payload (runtime_insn_enter)
        g_nds_terminal) {
        reason = kFastLimitMode;
#if !defined(NDS_REGIONS)  // region code charges cached fetches throughout
    } else if (g_nds_active == NDS_ARM9 &&  // stale code-fetch publication
               g_arm9_code_pub_gen != g_cp15_timing_generation) {  // (numc_entered)
        reason = kFastLimitCodePub;
#endif
    } else if (g_cycle_cap == 0u) {         // no slice bound to inherit
        reason = kFastLimitNoCap;
    } else if (g_deferred_cycles != 0u) {   // tick must commit HALT debt
        reason = kFastLimitDeferred;
    } else if (active_static_code_changed()) {  // guest rewrote executing code
        reason = kFastLimitStaticCode;
    } else if (g_nds_insn_stop ||           // exact-index observer armed
               nds_event_break_hit()) {     // debug event break already fired
        reason = kFastLimitBreak;
    } else if (nds_cpu_halted(g_nds_active)) {  // resumable hardware sleep
        reason = kFastLimitHalted;
    } else if (nds_dma_cpu_stalled(g_nds_active)) {  // DMA owns this CPU's bus slot
        reason = kFastLimitDma;
    } else if (g_nds_irq_pending_cache[g_nds_active] != 0u &&  // IRQ due at
               !(g_cpu.cpsr & CPSR_I_BIT)) {                     // next tick
        // With CPSR.I set a pending IRQ cannot be taken at any boundary until
        // the guest clears I, and every path that can clear it drops the
        // limit (note_cpsr_unmask: MSR, exception return, SPSR restore;
        // Tier 3's own check; whole-CPSR restores), so the tick at the end
        // of the unmasking instruction runs the faithful path and delivers
        // at exactly the boundary it always did. Refusing here instead sent
        // every instruction of an IRQ handler or critical section with an
        // IRQ queued through the slow entry (~23k per DQ9 town frame).
        reason = kFastLimitIrq;
    }
    ++why[reason];
    if (reason != kFastLimitPublished) {
        g_nds_fast_limit = 0u;
        return;
    }
    g_nds_fast_limit = g_cycle_cap;
    // Witness for the harness: a selector flag that is set but publishes no
    // deadline proves nothing (the forced-tier3 lesson, one level down).
    // Counted here and not on the per-instruction path, which stays clean.
    ++g_nds_fast_limit_publishes;
}
}  // namespace

// Tier 3's entry point to the same publisher. The interpreter loop runs its
// own equivalent of the faithful scan (event break, instruction stop, halt,
// DMA stall, IRQ, slice boundary) at the bottom of every iteration; when that
// scan finds nothing, this arms the deadline so the next iterations can skip
// the whole set. Without it the deadline is only ever published by the bank
// path, and a fully interpreted stretch never gets one.
extern "C" void runtime_publish_fast_limit(void) { publish_fast_limit(); }

extern "C" void runtime_tick_slow(uint32_t cycles) {
    // Generated-code ticks are guest instruction boundaries. Commit any
    // ARM::Cycles debt carried across HALT together with this instruction.
    g_runtime_cycles += cycles + g_deferred_cycles;
    g_deferred_cycles = 0;
    // Deliver a pending IRQ to the active CPU at this instruction boundary
    // (R15 already points at the next instruction = the return address).
    // runtime_irq masks CPSR.I before vectoring, so it cannot re-enter here
    // while the handler runs.
    const uint32_t pending = g_cpu_fast_poll
        ? g_nds_irq_pending_cache[g_nds_active]
        : nds_irq_pending(g_nds_active);
    if (!(g_cpu.cpsr & CPSR_I_BIT) && pending) {
        const uint32_t pc = g_cpu.R[15], sp = g_cpu.R[13];
        const uint32_t mode = g_cpu.cpsr & (0x1Fu | CPSR_T_BIT);
        runtime_irq(pc);
        // The handler may return to another guest thread. The host frames
        // below belong to the interrupted one: unwind them, and the scheduler
        // dispatches the new thread's PC. (A slice that ends inside the
        // handler unwinds anyway; a long one need not.) SP tells apart two
        // threads stopped at the same PC.
        if (g_cpu.R[15] != pc || g_cpu.R[13] != sp ||
            (g_cpu.cpsr & (0x1Fu | CPSR_T_BIT)) != mode)
            g_nds_unwinding = 1u;
    }
}
// Per-instruction unwind: terminal halts only (a guest spin waiting on the
// other core is NOT a fault — it is preempted at a backward branch instead).
namespace {
bool g_preserved_unwind_state_valid = false;
ArmCpuState g_preserved_unwind_state{};
}

extern "C" bool runtime_should_yield_slow(void) {
    // In fast mode rare state transitions eagerly set the hint. While it is
    // clear, only the two per-instruction dynamic predicates remain. The full
    // scan below is unchanged and is also the NDS_CPU_FAST_POLL=0 reference.
    if (g_cpu_fast_poll && !g_yield_poll_hint) {
        const bool break_pc_hit =
            g_runtime_break_pc &&
            (g_cpu.R[15] & ~1u) == (g_runtime_break_pc & ~1u);
        const bool cycle_cap_hit =
            g_cycle_cap != 0 && g_runtime_cycles >= g_cycle_cap;
        // Nothing to service: this is one of the two "all clear" exits, so
        // republish the deadline (see publish_fast_limit). Reaching here with
        // a zero limit is exactly how a re-armed limit gets recomputed.
        if (!break_pc_hit && !cycle_cap_hit) { publish_fast_limit(); return false; }
    }

    // insn7/insn9 anchor reached → stop at this exact instruction (see io.cpp
    // g_nds_insn_stop). The bisector resets per K, so the mid-function unwind
    // (which does not preserve the call-return stack) is never resumed from.
    if (g_nds_insn_stop || nds_event_break_hit()) {
        g_nds_unwinding = 1u;
        return true;
    }
    // HALTCNT/CP15 sleep is a resumable hardware state. Unwind the current
    // static function before its next instruction; the scheduler owns wakeup
    // and timestamp advancement while no guest instructions retire.
    if (nds_cpu_halted(g_nds_active) || nds_dma_cpu_stalled(g_nds_active)) {
        g_nds_unwinding = 1u;
        return true;
    }
    // A guest store touched a page containing the currently executing
    // content-validated function. Stop before the next guest instruction;
    // redispatch will either select a matching generation or enter Tier 3 for
    // the guest's newly written bytes. Never continue stale native semantics.
    if (active_static_code_changed()) {
        g_nds_unwinding = 1u;
        return true;
    }
    if (g_runtime_break_pc &&
        (g_cpu.R[15] & ~1u) == (g_runtime_break_pc & ~1u))
        nds_halt("break pc");
    if (g_cycle_cap != 0 && g_runtime_cycles >= g_cycle_cap) {
        g_nds_unwinding = 1u;
        return true;
    }
    if (g_nds_terminal) { g_nds_unwinding = 1u; return true; }
    g_yield_poll_hint = 0u;
    // The second "all clear" exit: the full faithful scan found nothing to
    // service, so it is safe to publish a fresh deadline.
    publish_fast_limit();
    return false;
}
// Cooperative slice preemption: trips once this slice's cycle cap is
// reached. Checked only at backward branches (loop tops = dispatch
// entries). When it fires it arms g_unwinding so the BL/BLX return-checks
// PRESERVE their pending returns as the host stack unwinds — the call-
// return stack is saved/restored per-CPU by the scheduler, so a spin at
// any call depth can be preempted and cleanly resumed.
extern "C" bool runtime_slice_yield(void) {
    if (g_cycle_cap != 0 && g_runtime_cycles >= g_cycle_cap) {
        g_nds_unwinding = 1u;
        return true;
    }
    return false;
}
// runtime_unwinding() is now a static-inline load over g_nds_unwinding
// (runtime_arm.h); the exported out-of-line symbol that pre-existing live
// shards import lives in runner/src/runtime_abi_shims.cpp.
extern "C" void nds_clear_unwinding(void) {
    g_nds_unwinding = 0u;
    g_preserved_unwind_state_valid = false;
}
void nds_preserve_unwind_state() {
    g_preserved_unwind_state = g_cpu;
    g_preserved_unwind_state_valid = true;
    g_nds_unwinding = 1u;
}
void nds_restore_unwind_state() {
    if (!g_preserved_unwind_state_valid) return;
    g_cpu = g_preserved_unwind_state;
    g_preserved_unwind_state_valid = false;
}

// ── Condition codes (verbatim) ──────────────────────────────────────────
extern "C" int arm_cond_passes(unsigned cond) {
    // Single contract, two spellings: the inline form in
    // recompiler/armv4t/runtime_arm.h is the definition; this exported
    // symbol stays for shards emitted before beads-yjp.70 phase 2A and
    // for the C++ runtime's own callers.
    return arm_cond_passes_i(cond);
}

// ── Shifters (verbatim) ─────────────────────────────────────────────────
extern "C" uint32_t arm_shift_lsl(uint32_t v, uint32_t n, int sc) {
    if (n == 0) return v;
    if (n >= 32) { if (sc) { uint32_t c = (n == 32) ? (v & 1u) : 0u;
        g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | (c ? CPSR_C_BIT : 0u); } return 0; }
    if (sc) { uint32_t c = (v >> (32u - n)) & 1u;
        g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | (c ? CPSR_C_BIT : 0u); }
    return v << n;
}
extern "C" uint32_t arm_shift_lsr(uint32_t v, uint32_t n, int sc) {
    if (n == 0) return v;
    if (n >= 32) { if (sc) { uint32_t c = (n == 32) ? ((v >> 31) & 1u) : 0u;
        g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | (c ? CPSR_C_BIT : 0u); } return 0; }
    if (sc) { uint32_t c = (v >> (n - 1u)) & 1u;
        g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | (c ? CPSR_C_BIT : 0u); }
    return v >> n;
}
extern "C" uint32_t arm_shift_asr(uint32_t v, uint32_t n, int sc) {
    if (n == 0) return v;
    if (n >= 32) { uint32_t c = (v >> 31) & 1u;
        if (sc) g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | (c ? CPSR_C_BIT : 0u);
        return c ? 0xFFFFFFFFu : 0u; }
    if (sc) { uint32_t c = (v >> (n - 1u)) & 1u;
        g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | (c ? CPSR_C_BIT : 0u); }
    return static_cast<uint32_t>(static_cast<int32_t>(v) >> n);
}
extern "C" uint32_t arm_shift_ror(uint32_t v, uint32_t n, int sc) {
    if (n == 0) return v;
    n &= 31u;
    if (n == 0) { if (sc) g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) |
        ((v & 0x80000000u) ? CPSR_C_BIT : 0u); return v; }
    uint32_t r = (v >> n) | (v << (32u - n));
    if (sc) g_cpu.cpsr = (g_cpu.cpsr & ~CPSR_C_BIT) | ((r & 0x80000000u) ? CPSR_C_BIT : 0u);
    return r;
}

// CLZ helper (ARMv5).
extern "C" uint32_t runtime_clz(uint32_t v) {
    return v ? static_cast<uint32_t>(__builtin_clz(v)) : 32u;
}
// ARM7TDMI early-termination multiply timing. ARM9 uses its separate static
// numI combine, so this runtime value is ignored on that path.
extern "C" uint32_t runtime_mul_cycles(uint32_t v, uint32_t signed_variant,
                                        uint32_t extra) {
    if (g_nds_active == NDS_ARM9) return 1u;
    if (g_cpu.cpsr & CPSR_T_BIT) {
        // melonDS T_MUL_REG tests the original destination operand by unsigned
        // significant bytes and documents C as destroyed (modeled as clear).
        g_cpu.cpsr &= ~CPSR_C_BIT;
        if (v & 0xFF000000u) return 4u;
        if (v & 0x00FF0000u) return 3u;
        if (v & 0x0000FF00u) return 2u;
        return 1u;
    }

    uint32_t m;
    if (signed_variant) {
        if ((v & 0xFFFFFF00u) == 0u || (v & 0xFFFFFF00u) == 0xFFFFFF00u) m = 1u;
        else if ((v & 0xFFFF0000u) == 0u || (v & 0xFFFF0000u) == 0xFFFF0000u) m = 2u;
        else if ((v & 0xFF000000u) == 0u || (v & 0xFF000000u) == 0xFF000000u) m = 3u;
        else m = 4u;
    } else {
        if ((v & 0xFFFFFF00u) == 0u) m = 1u;
        else if ((v & 0xFFFF0000u) == 0u) m = 2u;
        else if ((v & 0xFF000000u) == 0u) m = 3u;
        else m = 4u;
    }
    return m + extra;
}

// ── Flag updaters (verbatim) ────────────────────────────────────────────
extern "C" void arm_set_nz(uint32_t r) {
    uint32_t c = g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT);
    if (r & 0x80000000u) c |= CPSR_N_BIT; if (r == 0) c |= CPSR_Z_BIT;
    g_cpu.cpsr = c;
}
extern "C" void arm_set_nzc_logic(uint32_t r, uint32_t sh) {
    uint32_t c = g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT | CPSR_C_BIT);
    if (r & 0x80000000u) c |= CPSR_N_BIT; if (r == 0) c |= CPSR_Z_BIT;
    if (sh) c |= CPSR_C_BIT; g_cpu.cpsr = c;
}
extern "C" void arm_set_nzcv_add(uint32_t a, uint32_t b, uint32_t r) {
    uint32_t c = g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT | CPSR_C_BIT | CPSR_V_BIT);
    if (r & 0x80000000u) c |= CPSR_N_BIT; if (r == 0) c |= CPSR_Z_BIT;
    if (r < a) c |= CPSR_C_BIT;
    if ((~(a ^ b) & (a ^ r)) & 0x80000000u) c |= CPSR_V_BIT; g_cpu.cpsr = c;
}
extern "C" void arm_set_nzcv_adc(uint32_t a, uint32_t b, uint32_t ci, uint32_t r) {
    uint32_t c = g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT | CPSR_C_BIT | CPSR_V_BIT);
    if (r & 0x80000000u) c |= CPSR_N_BIT; if (r == 0) c |= CPSR_Z_BIT;
    uint64_t w = static_cast<uint64_t>(a) + b + ci; if (w >> 32) c |= CPSR_C_BIT;
    if ((~(a ^ b) & (a ^ r)) & 0x80000000u) c |= CPSR_V_BIT; g_cpu.cpsr = c;
}
extern "C" void arm_set_nzcv_sub(uint32_t a, uint32_t b, uint32_t r) {
    uint32_t c = g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT | CPSR_C_BIT | CPSR_V_BIT);
    if (r & 0x80000000u) c |= CPSR_N_BIT; if (r == 0) c |= CPSR_Z_BIT;
    if (a >= b) c |= CPSR_C_BIT;
    if (((a ^ b) & (a ^ r)) & 0x80000000u) c |= CPSR_V_BIT; g_cpu.cpsr = c;
}
extern "C" void arm_set_nzcv_sbc(uint32_t a, uint32_t b, uint32_t ci, uint32_t r) {
    uint32_t c = g_cpu.cpsr & ~(CPSR_N_BIT | CPSR_Z_BIT | CPSR_C_BIT | CPSR_V_BIT);
    if (r & 0x80000000u) c |= CPSR_N_BIT; if (r == 0) c |= CPSR_Z_BIT;
    uint64_t w = static_cast<uint64_t>(a) + (~b & 0xFFFFFFFFu) + ci;
    if (w >> 32) c |= CPSR_C_BIT;
    if (((a ^ b) & (a ^ r)) & 0x80000000u) c |= CPSR_V_BIT; g_cpu.cpsr = c;
}

// ── Dispatch ────────────────────────────────────────────────────────────
// `linked`, when non-null, is a resolved literal-transfer slot offered for
// the FIRST loop iteration only. It short-circuits the lookup-cache probe
// and nothing else; a slot that is stale, mode-mismatched, or whose backing
// pages moved simply is not used, and the ordinary lookup then refills it.
namespace {
#if defined(__GNUC__)
__attribute__((noinline))  // link_enter_fast stays small beside it
#endif
void runtime_dispatch_impl(uint32_t target_pc, NdsLinkSlot* linked) {
    TailDispatchScope tail;
    for (;;) {
        // One exclusive dispatch-machinery region per loop iteration: opened
        // here, closed the instant before guest code runs (see
        // dispatch_timing.h). The destructor is the backstop for the early
        // returns that never reach the close.
        NdsDispatchRegion cost_region(g_nds_active);
        tail.state.pending = false;
        tail.state.linked = nullptr;
        const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0;
        // CPSR.T, not stale low bits left by the producer, owns the current
        // instruction set. ARM-state BX/BLX targets are word aligned;
        // preserving bit 1 manufactures impossible entries such as BIOS 0x2.
        uint32_t pc = target_pc & (thumb ? ~1u : ~3u);
        ++g_nds_dispatch_stats[g_nds_active].dispatch_total;
        // WHICH guest code is being entered (pc_profile.h, NDS_PC_HOT_EXEC).
        // This one line is the whole exec population, and it sits here rather
        // than at any of the callers because THIS is the funnel: every way
        // guest code can be reached -- a static bank body, a live-overlay bank,
        // a Tier-3 stretch, a BIOS body, a B2 link-slot transfer, an
        // exchange/literal transfer, a scheduler slice resume -- arrives as an
        // iteration of this loop and increments the counter above. A hook at
        // any caller would cover one path; a hook here cannot miss one.
        //
        // Deliberately NOT also at scheduler.cpp's resume_dispatch increment:
        // a resume calls straight into this loop, so noting there as well would
        // count resumed entries twice and inflate exactly the PCs a slice
        // happens to restart on -- the park population's bias, reintroduced
        // into the population that exists to avoid it.
        //
        // No clock, no region. The gate lives inside the note (a decrement and
        // a predicted branch on the 99.2 percent of entries it skips) so the
        // cost that remains is charged to the enclosing NDS_EMU_EXEC_* bucket,
        // where the work it samples already is.
        nds_pc_profile_note_exec(g_nds_active, pc);
        // Slice-preemption point. `pc` is a dispatch entry, so this is a safe
        // place to yield to the scheduler — including for loops whose back-edge
        // is an INDIRECT transfer (BX / pop pc / computed jump) and therefore
        // has no backward-branch yield site. runtime_slice_yield() arms the
        // unwind so pending BL/BLX returns are preserved.
        if (runtime_slice_yield()) {
            ++g_nds_dispatch_stats[g_nds_active].dispatch_slice_yield;
            g_cpu.R[15] = pc;
            return;
        }
        // CPSR.T owns the instruction-set state. Some interpreted BX/POP paths
        // preserve the interworking bit in their target value; generated bank
        // prologues and the architectural register view require aligned R15.
        g_cpu.R[15] = pc;
        runtime_trace_event(RUNTIME_TRACE_DISPATCH, pc, target_pc, 0, 0);
        const CpuCtx& c = g_ctx[g_nds_active];
        StaticGuardScope guard_scope;
        // Same construction order and same operations as the former
        // `guard_scope.call(lookup_static_cached(c, pc, thumb))`: the guard
        // scope is built first, then the lookup runs, then the guard is
        // prepared. Only the hand-off to guest code is split out, so the
        // cost region can close before it.
        // Cache-path breakdown of this dispatch's lookup, nested inside
        // cost_region. The outcome is only knowable after the fact, so it is
        // read off the exact NdsDispatchStats counters the lookup itself
        // bumps -- and only when this lookup is actually being sampled, so an
        // unsampled dispatch pays one countdown and nothing more. Timing the
        // lookup inside lookup_static_cached_impl instead would also time
        // Tier 3's per-instruction poll, which outnumbers dispatch lookups
        // ~8:1 and cost 1.7 percent of emulation time for a number that is
        // not a dispatch cost.
        const CachedStaticLookup* found = nullptr;
        const LinkGuard* link_guard = nullptr;
        bool entering_static = false;
        NdsLinkSlot* const offered = linked;
        linked = nullptr;   // the offer is for this iteration only
        if (offered && link_enabled() &&
            link_slot_admit(offered, &link_guard)) {
            ++g_link_hits[g_nds_active];
            live_overlay_note_cached_hit(link_guard ? link_guard->serial : 0u);
            entering_static =
                guard_scope.prepare_linked(offered->fn, link_guard);
        } else {
            NdsDispatchCacheRegion cache_region(g_nds_active);
            const NdsDispatchStats& counters =
                g_nds_dispatch_stats[g_nds_active];
            const uint64_t hit_before = counters.cache_hit;
            const uint64_t absent_before = counters.cache_hit_absent;
            found = lookup_static_cached(c, pc, thumb);
            const NdsDispatchCachePath cache_path =
                counters.cache_hit != hit_before
                    ? NDS_DISPATCH_CACHE_HIT
                    : (counters.cache_hit_absent != absent_before
                           ? NDS_DISPATCH_CACHE_HIT_ABSENT
                           : NDS_DISPATCH_CACHE_SLOW);
            ++g_nds_dispatch_timing[g_nds_active].cache_events[cache_path];
            if (cache_path == NDS_DISPATCH_CACHE_SLOW)
                ++g_nds_dispatch_timing[g_nds_active]
                      .class_slow[cost_region.cls()];
            cache_region.close_as(cache_path);
            // Refill the offered slot from the authoritative resolution.
            // Only when the slot's own target is the PC actually resolved
            // here: the tail hand-off can carry a slot whose fall-through
            // target the loop has since replaced.
            if (offered && link_enabled() &&
                (offered->target_pc & ~1u) == pc &&
                ((offered->target_pc & 1u) != 0u) == thumb) {
                ++g_link_resolves[g_nds_active];
                link_slot_fill(offered, found);
            } else if (offered) {
                ++g_link_falls[g_nds_active];
            }
            entering_static = guard_scope.prepare(found);
        }
        cost_region.close();
        if (entering_static) {
            guard_scope.invoke();
            if (!tail.state.pending) {
#if defined(NDS_MKDS_PERFORMANCE) || defined(NDS_MPH_PERFORMANCE)
                // Flat regions carry returns in guest LR/stack, not the old
                // host call stack. A reference/HLE callee can complete while
                // an older native caller is still on that host stack. Unwind
                // those implementation continuations and resume the completed
                // guest PC through the scheduler instead of running them twice.
                if (g_nds_active == NDS_ARM9 && nds_performance_execution())
                    g_nds_unwinding = 1u;
#endif
                return;
            }
            target_pc = tail.state.target_pc;
            linked = tail.state.linked;
            continue;
        }
        if (g_discover_static_misses && static_bios_pc(pc)) {
            runtime_discovery_note_static(pc, thumb ? 1u : 0u);
            tier3_run(pc);
            return;
        }
        // Tier 3: code copied into RAM at runtime (firmware boot, menu, and the
        // ITCM-resident IRQ handler) has no static bank — run the guest's OWN
        // bytes through the interpreter (PRINCIPLES.md "the one exception"),
        // never an HLE model. The bus owns the memory map (covers ITCM mirror).
        const bool mapped_writable = bus_addr_is_writable_ram(pc);
        const bool has_provenance = mapped_writable &&
            bus_range_has_write_provenance(pc, thumb ? 2u : 4u);
        if (nds_dispatch_miss_decision(mapped_writable, has_provenance) ==
            NdsDispatchMissDecision::Tier3) {
            live_overlay_note_lookup(g_nds_active, pc, target_pc, g_cpu.R[14],
                                     g_cpu.cpsr, nullptr, nullptr, 0u,
                                     "tier3");
            tier3_run(pc);
            return;
        }
        if (mapped_writable) tier3_note_clean_ram_reject();
        live_overlay_note_lookup(g_nds_active, pc, target_pc, g_cpu.R[14],
                                 g_cpu.cpsr, nullptr, nullptr, 0u,
                                 "fatal");
        runtime_dispatch_miss(target_pc);
        return;
    }
}
}  // namespace

extern "C" void runtime_dispatch(uint32_t target_pc) {
    runtime_dispatch_impl(target_pc, nullptr);
}

// Flat regions exit through the existing iterative trampoline. No host call or
// hidden guest return is introduced for an architectural BL/BX transfer.
extern "C" void runtime_region_tail(uint32_t target_pc) {
    if (g_tail_dispatch && g_tail_dispatch->cpu == int(g_nds_active)) {
        g_tail_dispatch->target_pc = target_pc;
        g_tail_dispatch->linked = nullptr;
        g_tail_dispatch->pending = true;
        return;
    }
    runtime_dispatch_impl(target_pc, nullptr);
}

extern "C" void runtime_discovery_note_static(uint32_t pc, uint32_t thumb) {
    pc &= ~1u;
    if (!static_bios_pc(pc)) return;
    const uint64_t key = (uint64_t(g_nds_active) << 33u) |
                         (uint64_t(thumb != 0u) << 32u) | pc;
    for (uint64_t seen : g_discovery_seen)
        if (seen == key) return;
    g_discovery_seen.push_back(key);

    const char* cpu = (g_nds_active == NDS_ARM9) ? "arm9" : "arm7";
    const char* mode = thumb ? "thumb" : "arm";
    std::fprintf(stderr,
        "[static-discovery] cpu=%s pc=0x%08X %s lr=0x%08X\n",
        cpu, pc, mode, g_cpu.R[14]);
    if (std::FILE* f = std::fopen("dispatch_candidates.log", "ab")) {
        std::fprintf(f,
            "# cpu=%s lr=0x%08X (discovery interpreter; validate before promotion)\n"
            "[[entry_point]]\naddr = 0x%08X\nmode = \"%s\"\n"
            "kind = \"runtime_candidate\"\n\n",
            cpu, g_cpu.R[14], pc, mode);
        std::fclose(f);
    }
}
extern "C" void runtime_dispatch_with_exchange(uint32_t target_pc) {
    ++g_nds_dispatch_stats[g_nds_active].dispatch_exchange;
    nds_dispatch_tag(NDS_DISPATCH_CLASS_EXCHANGE);
    if (target_pc & 1u) g_cpu.cpsr |= CPSR_T_BIT; else g_cpu.cpsr &= ~CPSR_T_BIT;
    const uint32_t pc = target_pc & ((target_pc & 1u) ? ~1u : ~3u);
    runtime_trace_event(RUNTIME_TRACE_EXCHANGE, pc, target_pc, 0, 0);
    runtime_dispatch(target_pc);
}
extern "C" void runtime_dispatch_literal_branch(uint32_t target_pc) {
    ++g_nds_dispatch_stats[g_nds_active].literal_branch;
    nds_dispatch_tag(NDS_DISPATCH_CLASS_LITERAL_BRANCH);
    runtime_dispatch(target_pc);
}
extern "C" void runtime_dispatch_literal_call(uint32_t target_pc) {
    ++g_nds_dispatch_stats[g_nds_active].literal_call;
    nds_dispatch_tag(NDS_DISPATCH_CLASS_LITERAL_CALL);
    runtime_dispatch(target_pc);
}
extern "C" void runtime_dispatch_literal_fallthrough(uint32_t target_pc) {
    ++g_nds_dispatch_stats[g_nds_active].literal_fallthrough;
    if (g_nds_active == NDS_ARM9 && g_tail_dispatch &&
        g_tail_dispatch->cpu == static_cast<int>(g_nds_active)) {
        g_tail_dispatch->target_pc = target_pc;
        g_tail_dispatch->pending = true;
        return;
    }
    nds_dispatch_tag(NDS_DISPATCH_CLASS_LITERAL_FALLTHROUGH);
    runtime_dispatch(target_pc);
}

// ── B2 linked literal transfers ─────────────────────────────────────────
// These are the linked twins of the three runtime_dispatch_literal_*
// entries above and are deliberately NOT shortcuts around them. Each keeps
// the identical guest-visible sequence -- the class counter, the class tag,
// dispatch_total, the slice-yield preemption point, the R15 publication,
// the trace event, the tail-dispatch hand-off, and the nested static guard
// -- and offers the dispatcher a pre-resolved target so the only work that
// disappears is the g_dispatch_cache probe.
//
// The tempting further step, calling slot->fn() straight from here the way
// an intra-shard direct call does, was REJECTED: it deletes the slice-yield
// point that every cross-shard literal transfer performs today, which moves
// scheduler preemption to different guest instructions and is guest
// visible. For a literal BRANCH it would additionally turn a guest tail
// transfer into a host call, growing the stack without bound around a
// cross-function guest loop -- the hazard docs/host_optimization_strategy.md
// B2 names explicitly.
namespace {
// The common linked transfer, without runtime_dispatch_impl's frame and
// per-class sampling: the slot resolves, nothing is being traced, and the
// slice goes on. Same guest-visible steps in the same order. False, with
// nothing done, for every other case; one transfer in kLinkFullEvery also
// goes the full way so that the dispatch timing keeps its samples.
constexpr uint32_t kLinkFullEvery = 64u;
uint32_t g_link_full_in = kLinkFullEvery;

inline bool link_enter_fast(NdsLinkSlot* slot, uint64_t& class_events) {
    if (g_runtime_deep_trace || !link_enabled() || --g_link_full_in == 0u) {
        if (g_link_full_in == 0u) g_link_full_in = kLinkFullEvery;
        return false;
    }
    const LinkGuard* guard = nullptr;
    if (!link_slot_admit(slot, &guard) || (guard && guard->serial))
        return false;
    if (g_cycle_cap != 0 && g_runtime_cycles >= g_cycle_cap) return false;
    ++class_events;
    ++g_nds_dispatch_stats[g_nds_active].dispatch_total;
    nds_pc_profile_note_exec(g_nds_active, slot->target_pc & ~1u);
    ++g_link_hits[g_nds_active];
    uint32_t target_pc;
    NdsLinkSlot* linked;
    {
        TailDispatchScope tail;
        g_cpu.R[15] = slot->target_pc & ~1u;
        StaticGuardScope guard_scope;
        guard_scope.prepare_linked(slot->fn, guard);
        guard_scope.invoke();
        if (!tail.state.pending) {
#if defined(NDS_MKDS_PERFORMANCE) || defined(NDS_MPH_PERFORMANCE)
            if (g_nds_active == NDS_ARM9 && nds_performance_execution())
                g_nds_unwinding = 1u;
#endif
            return true;
        }
        target_pc = tail.state.target_pc;
        linked = tail.state.linked;
    }
    runtime_dispatch_impl(target_pc, linked);
    return true;
}
}  // namespace

extern "C" void runtime_link_branch(NdsLinkSlot* slot) {
    if (link_enter_fast(slot,
                        g_nds_dispatch_stats[g_nds_active].literal_branch))
        return;
    ++g_nds_dispatch_stats[g_nds_active].literal_branch;
    nds_dispatch_tag(NDS_DISPATCH_CLASS_LITERAL_BRANCH);
    runtime_dispatch_impl(slot->target_pc & ~1u, slot);
}

extern "C" void runtime_link_call(NdsLinkSlot* slot) {
    if (link_enter_fast(slot, g_nds_dispatch_stats[g_nds_active].literal_call))
        return;
    ++g_nds_dispatch_stats[g_nds_active].literal_call;
    nds_dispatch_tag(NDS_DISPATCH_CLASS_LITERAL_CALL);
    runtime_dispatch_impl(slot->target_pc & ~1u, slot);
}

extern "C" void runtime_link_fallthrough(NdsLinkSlot* slot) {
    const uint32_t target_pc = slot->target_pc & ~1u;
    ++g_nds_dispatch_stats[g_nds_active].literal_fallthrough;
    if (g_nds_active == NDS_ARM9 && g_tail_dispatch &&
        g_tail_dispatch->cpu == static_cast<int>(g_nds_active)) {
        g_tail_dispatch->target_pc = target_pc;
        g_tail_dispatch->linked = slot;
        g_tail_dispatch->pending = true;
        return;
    }
    nds_dispatch_tag(NDS_DISPATCH_CLASS_LITERAL_FALLTHROUGH);
    runtime_dispatch_impl(target_pc, slot);
}

// ── Inline-leaf admission (beads-yjp.67) ────────────────────────────────
// A BL site that expanded a tiny `bx lr` leaf inline asks here whether the
// copy may run for this transfer. Every check below is one the linked
// dispatch path already performs before entering the same body, plus one
// that path gets for free and this one must state: that the resolution is
// the body we inlined.
//
//  1. NDS_INLINE_LEAVES / NDS_DIRECT_LINK off -> never admit. Either switch
//     alone restores the faithful dispatch path for the whole process.
//  2. link_slot_ready: the slot was resolved under the CURRENT link epoch
//     (so no bank has registered or unregistered since) and CPSR.T still
//     agrees with the mode the target was resolved in.
//  3. slot->fn == expected: the ranked winner for this address is the very
//     generated body whose bytes were inlined. An overlapping bank that
//     out-ranks it — a live shard, an alias bank — fails here and takes the
//     dispatcher, which enters ITS body rather than our copy.
//  4. link_guard_live: the winner's content guard still matches the live
//     backing-page generations, i.e. the guest has not written the leaf's
//     bytes since they were proven identical. A write downgrades the site to
//     the dispatcher on the very next call, which re-resolves and re-proves.
//
// The expansion therefore cannot outlive its proof, and a refusal is always
// correct: the caller runs runtime_link_call instead.
extern "C" int runtime_inline_leaf_admit(const NdsLinkSlot* slot,
                                         void (*expected)(void)) {
    if (g_inline_leaves && link_enabled() && slot->fn == expected &&
        link_slot_ready(slot)) {
        const LinkGuard* guard = static_cast<const LinkGuard*>(slot->guard);
        if (!guard || link_guard_live(guard)) {
            // Keep live_overlay's native-hit accounting identical to the
            // linked dispatch this replaces. Without it a live bank whose
            // bodies are reached only through inlined leaves would report
            // zero native hits while running natively — an instrument going
            // dark exactly where the new path took over. Free for static
            // banks: their serial is 0 and the note returns immediately.
            live_overlay_note_cached_hit(guard ? guard->serial : 0u);
            ++g_inline_leaf_admits[g_nds_active];
            return 1;
        }
    }
    ++g_inline_leaf_falls[g_nds_active];
    return 0;
}

extern "C" const char* nds_direct_link_json(void) {
    static std::string out;
    char buf[520];
    std::snprintf(buf, sizeof buf,
        "{\"enabled\":%s,\"deep_trace\":%s,\"epoch\":%u,"
        "\"guards\":%zu,\"inline_leaves\":%s,"
        "\"arm9\":{\"hits\":%llu,\"resolves\":%llu,\"skipped\":%llu,"
        "\"inline_leaf_admits\":%llu,\"inline_leaf_falls\":%llu},"
        "\"arm7\":{\"hits\":%llu,\"resolves\":%llu,\"skipped\":%llu,"
        "\"inline_leaf_admits\":%llu,\"inline_leaf_falls\":%llu}}",
        g_direct_link ? "true" : "false",
        g_runtime_deep_trace ? "true" : "false",
        g_link_epoch, g_link_guards.size(),
        g_inline_leaves ? "true" : "false",
        static_cast<unsigned long long>(g_link_hits[0]),
        static_cast<unsigned long long>(g_link_resolves[0]),
        static_cast<unsigned long long>(g_link_falls[0]),
        static_cast<unsigned long long>(g_inline_leaf_admits[0]),
        static_cast<unsigned long long>(g_inline_leaf_falls[0]),
        static_cast<unsigned long long>(g_link_hits[1]),
        static_cast<unsigned long long>(g_link_resolves[1]),
        static_cast<unsigned long long>(g_link_falls[1]),
        static_cast<unsigned long long>(g_inline_leaf_admits[1]),
        static_cast<unsigned long long>(g_inline_leaf_falls[1]));
    out = buf;
    return out.c_str();
}

// Out-of-line tail. The disarmed test moved into the inline
// runtime_live_transfer() in runtime_arm.h (beads-yjp.70 phase 2 B): generated
// banks call here for EVERY control transfer, and the diagnostic ring behind
// it is disarmed in every normal play session, so the disarmed case must not
// pay two calls. live_overlay_note_transfer re-tests the flag, so the armed
// behaviour is unchanged and this body stays correct on its own.
extern "C" void runtime_live_transfer_slow(uint32_t source_pc,
                                           uint32_t target_pc,
                                           uint32_t transfer_type) {
    live_overlay_note_transfer(g_nds_active, source_pc, target_pc, g_cpu.R[14],
                               g_cpu.cpsr, transfer_type);
}

extern "C" void runtime_dispatch_bad_entry(uint32_t target_pc) {
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0;
    const uint32_t pc = target_pc & (thumb ? ~1u : ~3u);
    g_cpu.R[15] = pc;
    const bool mapped_writable = bus_addr_is_writable_ram(pc);
    const bool has_provenance = mapped_writable &&
        bus_range_has_write_provenance(pc, thumb ? 2u : 4u);
    if (nds_dispatch_miss_decision(mapped_writable, has_provenance) ==
        NdsDispatchMissDecision::Tier3) {
        live_overlay_note_lookup(g_nds_active, pc, target_pc, g_cpu.R[14],
                                 g_cpu.cpsr, nullptr, nullptr, 0u,
                                 "bad-entry-tier3");
        tier3_run(pc);
        return;
    }
    live_overlay_note_lookup(g_nds_active, pc, target_pc, g_cpu.R[14],
                             g_cpu.cpsr, nullptr, nullptr, 0u,
                             "bad-entry-fatal");
    runtime_dispatch_miss(target_pc);
}

extern "C" void runtime_dispatch_miss(uint32_t target_pc) {
    const char* cpu = (g_nds_active == NDS_ARM9) ? "arm9" : "arm7";
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0;
    const char* mode = thumb ? "thumb" : "arm";
    const uint32_t t = target_pc & (thumb ? ~1u : ~3u);
    std::fprintf(stderr,
        "[dispatch-miss] cpu=%s pc=0x%08X %s (lr=0x%08X)\n",
        cpu, t, mode, g_cpu.R[14]);

    // A miss INSIDE recompiled static ROM is a real non-function-start entry
    // PC (a BIOS-ABI landing pad reached by a runtime-computed branch), NOT a
    // Tier-3/HLE case. The finder's landing-pad discovery should normally seed
    // it; if one slips through, it is a genuine entry fact — declare it. Never
    // route static ROM to Tier-3.
    const bool arm9 = (g_nds_active == NDS_ARM9);
    const bool in_static_rom =
        (arm9 && t >= 0xFFFF0000u) || (!arm9 && t < 0x00004000u);

    // Localize the pad to its containing recompiled function.
    uint32_t rs = 0, re = 0;
    const CpuCtx& cc = g_ctx[g_nds_active];
    bool have_range = false;
    for (const DispatchBank& bank : cc.banks) {
        if (bracket_static_range(bank.table, bank.len, t, &rs, &re)) {
            have_range = true;
            break;
        }
    }

    if (in_static_rom) {
        std::fprintf(stderr,
            "  [!] dispatch miss INSIDE executable static %s BIOS ROM at 0x%08X\n"
            "      real non-function-start entry reached by a computed branch.\n"
            "      The finder's landing-pad discovery should seed it; if not,\n"
            "      add this entry_point to the bank config (do NOT interpret ROM):\n",
            arm9 ? "ARM9" : "ARM7", t);
        if (have_range)
            std::fprintf(stderr,
                "      # containing static range: 0x%08X..0x%08X\n", rs, re);
        std::fprintf(stderr,
            "        [[entry_point]]\n"
            "        addr = 0x%08X\n"
            "        mode = \"%s\"\n"
            "        kind = \"runtime_confirmed\"\n",
            t, mode);
    }

    // Discovery-loop log (CLAUDE.md BUILD LOOP step 5): a copy-pasteable
    // [[entry_point]] block per miss, directly appendable to the config.
    if (nds_diagnostics_enabled()) {
        const std::string dispatch_log =
            nds_diagnostics_dispatch_miss_log_path();
        if (std::FILE* f = std::fopen(dispatch_log.c_str(), "ab")) {
            std::fprintf(f, "# cpu=%s pc=0x%08X lr=0x%08X%s\n",
                         cpu, t, g_cpu.R[14],
                         in_static_rom
                             ? " (static ROM non-function-start entry)"
                             : "");
            if (in_static_rom && have_range)
                std::fprintf(f,
                             "#   containing static range 0x%08X..0x%08X\n",
                             rs, re);
            std::fprintf(f,
                "[[entry_point]]\naddr = 0x%08X\nmode = \"%s\"\n"
                "kind = \"runtime_confirmed\"\n\n",
                t, mode);
            std::fclose(f);
        }
    }

    // RAM-resident target (copied firmware code): this is the Tier-3 dirty-RAM
    // case — dump the bytes there to show what would run.
    if (bus_addr_is_writable_ram(t)) {
        std::fprintf(stderr, "  [ram-provenance] generation=%u (%s)\n",
                     bus_exec_page_generation(t),
                     bus_addr_has_write_provenance(t) ? "written" : "clean");
        std::fprintf(stderr, "  [ram@0x%08X]", t);
        for (int i = 0; i < 16; i += 4)
            std::fprintf(stderr, " %08X", bus_read_u32(t + i));
        std::fprintf(stderr, "\n");
    }

    runtime_trace_dump_recent(16);
    nds_halt("dispatch miss");
}

// ── Call-return stack (verbatim) ────────────────────────────────────────
namespace {
constexpr uint32_t kCRS = NDS_RUNTIME_CALL_STACK_CAPACITY;
// Entries actually kept. Guest thread switches strand entries that no return
// ever matches, so over a session the stack always fills to its limit; every
// unmatched return then scans all of it and every CPU switch copies it
// (scheduler.cpp). Live chains are far shorter than this, and dropping an
// entry is always safe: its return goes through the dispatcher instead.
constexpr uint32_t kCRSLive = 256u;
static_assert(kCRSLive <= kCRS);
uint32_t g_crs[kCRS] = {};
uint32_t g_crs_depth = 0;
}  // namespace
extern "C" void runtime_call_push_return(uint32_t return_pc) {
    uint32_t pc = return_pc & ~1u;
    uint32_t key = pc | ((g_cpu.cpsr & CPSR_T_BIT) ? 1u : 0u);
    if (g_crs_depth >= kCRSLive) {
        const uint32_t keep = kCRSLive / 2u;
        runtime_trace_event(RUNTIME_TRACE_CALL, pc,
                            g_crs[g_crs_depth - 1u] & ~1u,
                            g_crs_depth, 6u);
        std::memmove(g_crs, g_crs + (g_crs_depth - keep),
                     keep * sizeof(g_crs[0]));
        g_crs_depth = keep;
    }
    ++g_nds_dispatch_stats[g_nds_active].crs_push;
    g_crs[g_crs_depth++] = key;
    runtime_trace_event(RUNTIME_TRACE_CALL, pc, pc, g_crs_depth, 1u);
}
extern "C" int runtime_call_should_return(uint32_t target_pc) {
    uint32_t pc = target_pc & ~1u;
    uint32_t key = pc | ((g_cpu.cpsr & CPSR_T_BIT) ? 1u : 0u);
    auto& stats = g_nds_dispatch_stats[g_nds_active];
    for (uint32_t i = g_crs_depth; i != 0; --i) {
        ++stats.crs_scan_iters;
        if (g_crs[i - 1u] == key) {
            ++stats.crs_hit;
            runtime_trace_event(RUNTIME_TRACE_CALL, pc, pc, g_crs_depth,
                                (i == g_crs_depth) ? 2u : 5u);
            g_crs_depth = i - 1u; return 1;
        }
    }
    ++stats.crs_miss;
    runtime_trace_event(RUNTIME_TRACE_CALL, pc,
        g_crs_depth ? (g_crs[g_crs_depth - 1u] & ~1u) : 0xFFFFFFFFu,
        g_crs_depth, 3u);
    return 0;
}
extern "C" void runtime_call_cancel_return(uint32_t return_pc) {
    uint32_t pc = return_pc & ~1u;
    if (g_crs_depth && (g_crs[g_crs_depth - 1u] & ~1u) == pc) {
        runtime_trace_event(RUNTIME_TRACE_CALL, pc, pc, g_crs_depth, 4u);
        --g_crs_depth;
    }
}
extern "C" uint32_t runtime_call_stack_depth(void) { return g_crs_depth; }

NdsGuestJobSources runtime_guest_job_profile_sources() {
    static_assert(sizeof(g_nds_active) == sizeof(uint32_t));
    return {&g_cpu.R[15], &g_cpu.cpsr,
        &g_nds_active, g_crs, &g_crs_depth, kCRS};
}
extern "C" const uint32_t* runtime_call_stack_data(void) { return g_crs; }
extern "C" void runtime_call_stack_restore(const uint32_t* e, uint32_t d) {
    // An older savestate can hold a deeper stack: keep the newest entries.
    if (d > kCRSLive) { e += d - kCRSLive; d = kCRSLive; }
    g_crs_depth = d;
    if (d) std::memcpy(g_crs, e, d * sizeof(g_crs[0]));
}
extern "C" uint32_t runtime_deferred_cycles(void) {
    return g_deferred_cycles;
}
extern "C" void runtime_deferred_cycles_set(uint32_t cycles) {
    g_deferred_cycles = cycles;
    // HALT/DMA debt must be committed by the next tick, which only the
    // faithful path does. (The scheduler re-arms the slice right after this,
    // which would zero the limit anyway; this makes it unconditional.)
    if (cycles) g_nds_fast_limit = 0u;
}
extern "C" uint32_t runtime_deferred_cycles_take(void) {
    const uint32_t cycles = g_deferred_cycles;
    g_deferred_cycles = 0;
    return cycles;
}

// ── PSR transfer + banking (verbatim) ───────────────────────────────────
namespace {
unsigned mode_to_bank(uint32_t mode) {
    switch (mode & 0x1Fu) {
        case 0x11u: return ARM_BANK_FIQ;        case 0x12u: return ARM_BANK_IRQ;
        case 0x13u: return ARM_BANK_SUPERVISOR; case 0x17u: return ARM_BANK_ABORT;
        case 0x1Bu: return ARM_BANK_UNDEFINED;  default:    return ARM_BANK_USER;
    }
}
void bank_out(unsigned ob, uint32_t om) {
    g_cpu.banked_sp[ob] = g_cpu.R[13]; g_cpu.banked_lr[ob] = g_cpu.R[14];
    if ((om & 0x1Fu) == 0x11u) for (unsigned i = 0; i < 5; ++i) g_cpu.r8_12_fiq[i] = g_cpu.R[8 + i];
    else                       for (unsigned i = 0; i < 5; ++i) g_cpu.r8_12_user[i] = g_cpu.R[8 + i];
}
void bank_in(unsigned nb, uint32_t nm) {
    g_cpu.R[13] = g_cpu.banked_sp[nb]; g_cpu.R[14] = g_cpu.banked_lr[nb];
    if ((nm & 0x1Fu) == 0x11u) for (unsigned i = 0; i < 5; ++i) g_cpu.R[8 + i] = g_cpu.r8_12_fiq[i];
    else                       for (unsigned i = 0; i < 5; ++i) g_cpu.R[8 + i] = g_cpu.r8_12_user[i];
}
}  // namespace

extern "C" uint32_t runtime_read_user_reg(uint32_t reg) {
    reg &= 15u; uint32_t mode = g_cpu.cpsr & 0x1Fu;
    if (reg < 8u || reg == 15u) return g_cpu.R[reg];
    if (reg < 13u) return (mode == 0x11u) ? g_cpu.r8_12_user[reg - 8u] : g_cpu.R[reg];
    if (mode == 0x10u || mode == 0x1Fu) return g_cpu.R[reg];
    return (reg == 13u) ? g_cpu.banked_sp[ARM_BANK_USER] : g_cpu.banked_lr[ARM_BANK_USER];
}
extern "C" void runtime_write_user_reg(uint32_t reg, uint32_t value) {
    reg &= 15u; uint32_t mode = g_cpu.cpsr & 0x1Fu;
    if (reg < 8u || reg == 15u) { g_cpu.R[reg] = value; return; }
    if (reg < 13u) { if (mode == 0x11u) g_cpu.r8_12_user[reg - 8u] = value; else g_cpu.R[reg] = value; return; }
    if (mode == 0x10u || mode == 0x1Fu) g_cpu.R[reg] = value;
    else if (reg == 13u) g_cpu.banked_sp[ARM_BANK_USER] = value;
    else                 g_cpu.banked_lr[ARM_BANK_USER] = value;
}
// A CPSR write that clears I can make a queued IRQ deliverable at this
// instruction's tick; publish_fast_limit may have published a limit while I
// was set, so drop it (see the IRQ case there).
static inline void note_cpsr_unmask(uint32_t oc, uint32_t nc) {
    if (oc & ~nc & CPSR_I_BIT) g_nds_fast_limit = 0u;
}
extern "C" void runtime_note_cpsr_unmask(uint32_t old_cpsr, uint32_t new_cpsr) {
    note_cpsr_unmask(old_cpsr, new_cpsr);
}
extern "C" uint32_t runtime_mrs_cpsr(void) { return g_cpu.cpsr; }
extern "C" uint32_t runtime_mrs_spsr(void) { return g_cpu.banked_spsr[mode_to_bank(g_cpu.cpsr)]; }
extern "C" void runtime_msr_cpsr(uint32_t value, uint32_t mask) {
    uint32_t bw = 0;
    if (mask & 1u) bw |= 0x000000FFu; if (mask & 2u) bw |= 0x0000FF00u;
    if (mask & 4u) bw |= 0x00FF0000u; if (mask & 8u) bw |= 0xFF000000u;
    if ((g_cpu.cpsr & 0x1Fu) == 0x10u) bw &= 0xFF000000u;  // User: flags only
    uint32_t oc = g_cpu.cpsr, nc = (oc & ~bw) | (value & bw);
    unsigned ob = mode_to_bank(oc), nb = mode_to_bank(nc);
    g_cpu.cpsr = nc;
    if (ob != nb) { bank_out(ob, oc); bank_in(nb, nc); }
    note_cpsr_unmask(oc, nc);
}
extern "C" void runtime_msr_spsr(uint32_t value, uint32_t mask) {
    unsigned bank = mode_to_bank(g_cpu.cpsr);
    if (bank == ARM_BANK_USER) return;
    uint32_t bw = 0;
    if (mask & 1u) bw |= 0x000000FFu; if (mask & 2u) bw |= 0x0000FF00u;
    if (mask & 4u) bw |= 0x00FF0000u; if (mask & 8u) bw |= 0xFF000000u;
    uint32_t old = g_cpu.banked_spsr[bank];
    g_cpu.banked_spsr[bank] = (old & ~bw) | (value & bw);
}
extern "C" void runtime_exception_return(uint32_t new_pc) {
    uint32_t oc = g_cpu.cpsr, om = oc & 0x1Fu;
    if (om == 0x10u || om == 0x1Fu) { g_cpu.R[15] = new_pc; return; }
    unsigned ob = mode_to_bank(oc); uint32_t spsr = g_cpu.banked_spsr[ob];
    bank_out(ob, oc); g_cpu.cpsr = spsr; bank_in(mode_to_bank(spsr), spsr);
    note_cpsr_unmask(oc, spsr);
    g_cpu.R[15] = new_pc;
}
extern "C" void runtime_restore_cpsr_from_spsr(void) {
    uint32_t oc = g_cpu.cpsr, om = oc & 0x1Fu;
    if (om == 0x10u || om == 0x1Fu) return;
    unsigned ob = mode_to_bank(oc); uint32_t spsr = g_cpu.banked_spsr[ob];
    bank_out(ob, oc); g_cpu.cpsr = spsr; bank_in(mode_to_bank(spsr), spsr);
    note_cpsr_unmask(oc, spsr);
}

// ── SWI / IRQ (per-CPU exception base) ──────────────────────────────────
extern "C" void runtime_swi(uint32_t swi_imm) {
    uint32_t ret = g_cpu.R[15], saved = g_cpu.cpsr;
    runtime_trace_event(RUNTIME_TRACE_SWI, ret, swi_imm, saved, 0);
    uint32_t nc = (saved & ~(0x1Fu | CPSR_T_BIT)) | 0x13u | CPSR_I_BIT;
    unsigned ob = mode_to_bank(saved), nb = mode_to_bank(nc);
    if (ob != nb) { bank_out(ob, saved); bank_in(nb, nc); }
    g_cpu.cpsr = nc; g_cpu.banked_spsr[nb] = saved; g_cpu.R[14] = ret;
    uint32_t base = g_ctx[g_nds_active].exc_base;
    g_cpu.R[15] = base + 0x08u;
    // ARM7: flat 3 (2S+1N), matching the static base table exactly (unchanged).
    // ARM9: melonDS charges SWI entry as a taken branch to the exception vector
    // — 2*numC(exception base+8) (no class cost of its own; the SWI instruction
    // itself already ticked nothing here, see arm_codegen.cpp emit_swi). CPSR.T
    // was just cleared above (ARM mode, exception entry), so runtime_code_cycles
    // sees the correct target-mode state.
    runtime_tick(g_nds_active == NDS_ARM9
                     ? arm9_refill_cycles(base + 0x08u)
                     : arm7_refill_cycles(base + 0x08u));
    ++g_nds_dispatch_stats[g_nds_active].exception_dispatch;
    nds_dispatch_tag(NDS_DISPATCH_CLASS_EXCEPTION);
#if !defined(NDS_REGIONS)  // the caller enters the vector
    runtime_dispatch(base + 0x08u);
#endif
}
extern "C" void runtime_irq(uint32_t return_address) {
#if defined(NDS_PROFILE_HLE_HEAT)
    ++g_hle_irq_epoch[g_nds_active];
#endif
    nds_note_irq_accept(g_nds_active, return_address);
    uint32_t saved = g_cpu.cpsr;
    runtime_trace_event(RUNTIME_TRACE_IRQ, return_address, 0, saved, 0);
    // melonDS ARM::TriggerIRQ clears CPSR[7:0] then installs 0xD2: IRQ mode,
    // ARM state, with both IRQ and FIQ masked.  Preserving the old F bit makes
    // the BIOS IRQ prologue observably diverge on its first exception.
    uint32_t nc = (saved & ~0xFFu) | 0xD2u;
    unsigned ob = mode_to_bank(saved), nb = mode_to_bank(nc);
    if (ob != nb) { bank_out(ob, saved); bank_in(nb, nc); }
    g_cpu.cpsr = nc; g_cpu.banked_spsr[nb] = saved; g_cpu.R[14] = return_address + 4u;
    uint32_t base = g_ctx[g_nds_active].exc_base;
    g_cpu.R[15] = base + 0x18u;
    const uint32_t refill = g_nds_active == NDS_ARM9
        ? arm9_refill_cycles(base + 0x18u)
        : arm7_refill_cycles(base + 0x18u);
    if (g_deferred_cycles) {
        // IRQ accepted directly out of HALT: melonDS JumpTo appends the refill
        // to the still-pending ARM::Cycles debt. The first vector instruction
        // commits both; it must not become visible before that instruction.
        g_deferred_cycles += refill;
    } else {
        runtime_tick(refill);
    }
    ++g_nds_dispatch_stats[g_nds_active].exception_dispatch;
    nds_dispatch_tag(NDS_DISPATCH_CLASS_EXCEPTION);
#if !defined(NDS_REGIONS)
    runtime_dispatch(base + 0x18u);
#endif
}

// ── Region code (region_runtime.h) ──────────────────────────────────────
#if defined(NDS_REGIONS)
extern "C" uint32_t g_region_epoch = 1u;
extern "C" uint32_t g_region_xfer[16] = {};
namespace {
uint32_t g_region_seen_epoch = 0u;  // as of the base loop's last dispatch

// No bank covers R15: Tier 3, or a fatal miss. Tier 3 parks its state and
// asks every host frame to unwind; region frames hold none, so the state is
// loaded back and R15 alone decides which of them go on.
void region_fallback() {
    runtime_dispatch_impl(
        g_cpu.R[15] | ((g_cpu.cpsr & CPSR_T_BIT) ? 1u : 0u), nullptr);
    nds_restore_unwind_state();
    nds_clear_unwinding();
}
void (*region_lookup())(void) {
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
    const uint32_t pc = g_cpu.R[15] & (thumb ? ~1u : ~3u);
    g_cpu.R[15] = pc;
    ++g_nds_dispatch_stats[g_nds_active].dispatch_total;
    nds_pc_profile_note_exec(g_nds_active, pc);
    const CachedStaticLookup* const hit =
        lookup_static_cached(g_ctx[g_nds_active], pc, thumb);
    return hit ? hit->fn : nullptr;
}
// Enters the vector R15 points at; nonzero when guest execution did not come
// back to `pc` with the caller's stack and mode.
int region_exception(uint32_t pc, uint32_t sp, uint32_t mode) {
    void (*const fn)(void) = region_lookup();
    (fn ? fn : region_fallback)();
    return g_cpu.R[15] != pc || g_cpu.R[13] != sp ||
           (g_cpu.cpsr & (0x1Fu | CPSR_T_BIT)) != mode;
}
}  // namespace

extern "C" void (*nds_region_resolve(NdsRegionLink* link,
                                     uint32_t target))(void) {
    void (*const fn)(void) = region_lookup();
    if (!fn) {
        link->epoch = 0u;
        return region_fallback;
    }
    link->target = target;
    link->fn = fn;
    link->epoch = g_region_epoch;
    return fn;
}

void runtime_region_map_changed() { region_code_changed(); }

extern "C" int nds_region_poll(void) {
    for (;;) {
        g_runtime_cycles += g_deferred_cycles;
        g_deferred_cycles = 0u;
        if (g_region_seen_epoch != g_region_epoch) return 1;
        if ((g_cpu.cpsr & CPSR_I_BIT) ||
            !(g_cpu_fast_poll ? g_nds_irq_pending_cache[g_nds_active]
                              : nds_irq_pending(g_nds_active)))
            return runtime_should_yield_slow();
        const uint32_t pc = g_cpu.R[15], sp = g_cpu.R[13];
        const uint32_t mode = g_cpu.cpsr & (0x1Fu | CPSR_T_BIT);
        runtime_irq(pc);
        if (region_exception(pc, sp, mode)) return 1;
    }
}

extern "C" int nds_region_swi(uint32_t imm) {
    const uint32_t pc = g_cpu.R[15], sp = g_cpu.R[13];
    const uint32_t mode = g_cpu.cpsr & (0x1Fu | CPSR_T_BIT);
    runtime_swi(imm);
    return region_exception(pc, sp, mode);
}

// The scheduler's entry: runs the active CPU from R15 until its slice ends or
// something needs the scheduler. Host frames that unwound are not rebuilt;
// their returns arrive here one by one.
void nds_region_run() {
    do {
        g_region_seen_epoch = g_region_epoch;
        void (*const fn)(void) = region_lookup();
        (fn ? fn : region_fallback)();
    } while (g_runtime_cycles < g_nds_fast_limit);
}

extern "C" void nds_region_ldm_user(uint32_t addr, uint32_t list) {
    for (uint32_t r = 0; r < 15u; ++r) {
        if (!((list >> r) & 1u)) continue;
        runtime_write_user_reg(r, nds_region_read(addr & ~3u, NDS_RD32));
        addr += 4u;
    }
}
extern "C" void nds_region_stm_user(uint32_t addr, uint32_t list,
                                    uint32_t pc_value) {
    for (uint32_t r = 0; r < 16u; ++r) {
        if (!((list >> r) & 1u)) continue;
        nds_region_write(addr & ~3u,
                         r == 15u ? pc_value : runtime_read_user_reg(r), 4u);
        addr += 4u;
    }
}

namespace {
// I/O, palette, VRAM and OAM are neither cached nor zero-wait.
inline void region_wait(uint32_t addr) {
    if (g_nds_active == NDS_ARM9 && addr - 0x04000000u < 0x06000000u)
        g_runtime_cycles += 5u;
}
// What the store that just retired left for the CPU to wait for. The code
// after it polls only at its next loop or call, so the wait is served here:
// an immediate DMA runs, and a full GXFIFO drains, before the next guest
// instruction. What neither resolves (a FIFO waiting for VBlank) is left to
// the scheduler, at that poll.
void region_store_stall() {
    if (nds_dma_cpu_stalled(g_nds_active)) {
        const uint64_t cap = g_runtime_cycles + (1u << 18);
        while (nds_dma_cpu_stalled(g_nds_active) && g_runtime_cycles < cap) {
            const uint64_t before = g_runtime_cycles;
            nds_dma_run(g_nds_active, cap);
            if (g_runtime_cycles == before) break;
        }
        g_nds_fast_limit = 0u;
    }
    if (g_nds_active == NDS_ARM9 && nds_gxfifo_stalled()) {
        while (nds_gxfifo_stalled()) {
            const int32_t debt = nds_gpu3d_cycles_to_run();
            if (debt <= 0) break;
            g_runtime_cycles += uint64_t(debt) << g_nds_arm9_clock_shift;
            nds_gpu3d_run(g_runtime_cycles);
        }
        g_nds_fast_limit = 0u;
    }
}
}  // namespace

extern "C" uint32_t nds_region_read(uint32_t addr, uint32_t kind) {
    region_wait(addr);
    switch (kind) {
        case NDS_RD32: {
            const uint32_t v = bus_read_u32(addr & ~3u), s = (addr & 3u) * 8u;
            return s ? (v >> s) | (v << (32u - s)) : v;
        }
        case NDS_RDU16: {
            const uint32_t v = bus_read_u16(addr & ~1u);
            return (addr & 1u) ? (v >> 8) | (v << 24) : v;
        }
        case NDS_RDS16:
            return (addr & 1u)
                ? uint32_t(int32_t(int8_t(bus_read_u8(addr))))
                : uint32_t(int32_t(int16_t(bus_read_u16(addr))));
        case NDS_RDU8: return bus_read_u8(addr);
        default: return uint32_t(int32_t(int8_t(bus_read_u8(addr))));
    }
}

extern "C" void nds_region_write(uint32_t addr, uint32_t value, uint32_t width) {
    // RAM on a page with watched code. Storing what is already there changes
    // nothing, the code least of all.
    if (const uint8_t* const page = g_region_rd[g_nds_active][addr >> 14]) {
        if (std::memcmp(page + addr, &value, width) == 0) return;
    } else {
        region_wait(addr);
    }
    if (width == 4u) bus_write_u32(addr, value);
    else if (width == 2u) bus_write_u16(addr, static_cast<uint16_t>(value));
    else bus_write_u8(addr, static_cast<uint8_t>(value));
    if (g_nds_fast_limit == 0u) region_store_stall();
}

extern "C" void nds_region_read_block(uint32_t addr, uint32_t words) {
    for (uint32_t i = 0; i < words; ++i) {
        const uint8_t* const page = g_region_rd[g_nds_active][addr >> 14];
        if (page) std::memcpy(&g_region_xfer[i], page + addr, 4);
        else g_region_xfer[i] = nds_region_read(addr, NDS_RD32);
        addr += 4u;
    }
}
extern "C" void nds_region_write_block(uint32_t addr, uint32_t words) {
    for (uint32_t i = 0; i < words; ++i) {
        uint8_t* const page = g_region_wr[g_nds_active][addr >> 12];
        if (page) std::memcpy(page + addr, &g_region_xfer[i], 4);
        else nds_region_write(addr, g_region_xfer[i], 4u);
        addr += 4u;
    }
}
#endif

// ── Fallback / lifecycle ────────────────────────────────────────────────
extern "C" void runtime_unimplemented_op(const char* op_name, uint32_t pc) {
    std::fprintf(stderr, "[UNIMPLEMENTED] op=%s pc=0x%08X cpu=%s cpsr=0x%08X\n",
                 op_name, pc, g_nds_active == NDS_ARM9 ? "arm9" : "arm7", g_cpu.cpsr);
    runtime_trace_dump_recent(12);
    nds_halt("unimplemented op");
}
extern "C" void runtime_init(void*) {
#if defined(NDS_ARM9_DYNARMIC)
    nds_arm9_native_clear();
#endif
    g_cpu_fast_poll = configured_cpu_fast_poll();
    g_cycle_fast_limit_enabled = configured_cycle_fast_limit();
    request_yield_poll();       // re-arm site: machine reset
    g_crs_depth = 0;
    g_deferred_cycles = 0;
    g_discovery_seen.clear();
    for (CpuCtx& ctx : g_ctx) {
        ctx.banks.clear();
        ctx.dispatch_index.clear();
        ctx.dispatch_epoch = 1u;
        ctx.exc_base = 0u;
    }
    g_static_guard = nullptr;
    clear_dispatch_cache_all();
    // dispatch_epoch restarts at 1 on reset, so the per-CPU epoch alone
    // cannot distinguish a pre-reset slot from a post-reset one. The link
    // epoch is monotonic across resets and closes that hole.
    g_direct_link = configured_direct_link();
    link_epoch_bump();
    g_link_hits[0] = g_link_hits[1] = 0u;
    g_link_resolves[0] = g_link_resolves[1] = 0u;
    g_link_falls[0] = g_link_falls[1] = 0u;
    g_inline_leaves = configured_inline_leaves();
    g_inline_leaf_admits[0] = g_inline_leaf_admits[1] = 0u;
    g_inline_leaf_falls[0] = g_inline_leaf_falls[1] = 0u;
#if defined(NDS_PROFILE_HLE_HEAT)
    g_hle_heat.clear();
    g_hle_irq_epoch[0] = 0u;
    g_hle_irq_epoch[1] = 0u;
    g_hle_active_depth[0] = 0u;
    g_hle_active_depth[1] = 0u;
#endif
    tier3_reset();
}
extern "C" void runtime_shutdown(void) {
    g_crs_depth = 0;
    g_deferred_cycles = 0;
}

void runtime_savestate_export(NdsRuntimeSaveState* out) {
    if (!out) return;
    out->insn_count[0] = g_insn_count[0];
    out->insn_count[1] = g_insn_count[1];
    out->force_tier3_misses = g_nds_force_tier3_misses;
    out->active_cpu = static_cast<uint32_t>(g_nds_active);
    out->force_tier3 = g_nds_force_tier3 ? 1u : 0u;
}

bool runtime_savestate_import(const NdsRuntimeSaveState& in,
                              std::string* error) {
    if (in.active_cpu > 1u) {
        if (error) *error = "savestate active CPU is invalid";
        return false;
    }
    g_insn_count[0] = in.insn_count[0];
    g_insn_count[1] = in.insn_count[1];
    g_nds_force_tier3_misses = in.force_tier3_misses;
    g_nds_active = in.active_cpu ? NDS_ARM7 : NDS_ARM9;
    g_nds_force_tier3 = in.force_tier3 != 0u;
    g_runtime_cycles = 0;
    g_nds_terminal = false;
    g_nds_halt_reason = nullptr;
    g_nds_unwinding = 0;
    // A loaded state resumes no yield of this session's hooks.
    g_hook_resume_pc[0] = g_hook_resume_pc[1] = 0xFFFFFFFFu;
    runtime_savestate_invalidate_host_caches();
    return true;
}

void runtime_savestate_invalidate_host_caches() {
#if defined(NDS_ARM9_DYNARMIC)
    nds_arm9_native_clear();
#endif
    request_yield_poll();
    g_static_guard = nullptr;
    clear_dispatch_cache_all();
    link_epoch_bump();
}

void runtime_savestate_reset_host_history() {
    g_insn_count[0] = g_insn_count[1] = 0u;
    g_nds_force_tier3_misses = 0u;
    g_nds_dispatch_stats[0] = {};
    g_nds_dispatch_stats[1] = {};
    g_link_hits[0] = g_link_hits[1] = 0u;
    g_link_resolves[0] = g_link_resolves[1] = 0u;
    g_link_falls[0] = g_link_falls[1] = 0u;
    runtime_trace_reset();
}

std::string nds_hle_profile_json() {
#if !defined(NDS_PROFILE_HLE_HEAT)
    return "{\"enabled\":false,\"routines\":[]}";
#else
    std::string out = "{\"enabled\":true,\"sample_log2\":" +
        std::to_string(hle_sample_log2()) + ",\"sample_phase\":" +
        std::to_string(hle_sample_phase()) + ",\"routines\":[";
    bool first = true;
    for (const auto& stats : g_hle_heat) {
        if (!first) out.push_back(',');
        first = false;
        const NdsHleProfileDescriptor& descriptor = *stats.descriptor;
        out += "{\"id\":";
        append_json_string(out, descriptor.id);
        out += ",\"bank\":";
        append_json_string(out, descriptor.bank);
        out += ",\"cpu\":" + std::to_string(stats.cpu) +
               ",\"address\":" + std::to_string(descriptor.address) +
               ",\"end_address\":" +
                   std::to_string(descriptor.end_address) +
               ",\"thumb\":" + std::to_string(descriptor.thumb) +
               ",\"instruction_count\":" +
                   std::to_string(descriptor.instruction_count) +
               ",\"content_sha1\":";
        append_json_string(out, descriptor.content_sha1);
        out += ",\"entries\":" + std::to_string(stats.entries) +
               ",\"start_entries\":" +
                   std::to_string(stats.start_entries) +
               ",\"resume_entries\":" +
                   std::to_string(stats.resume_entries) +
               ",\"normal_segments\":" +
                   std::to_string(stats.normal_segments) +
               ",\"unwind_segments\":" +
                   std::to_string(stats.unwind_segments) +
               ",\"sampled_segments\":" +
                   std::to_string(stats.sampled_segments) +
               ",\"accepted_samples\":" +
                   std::to_string(stats.accepted_samples) +
               ",\"accepted_normal_samples\":" +
                   std::to_string(stats.accepted_normal_samples) +
               ",\"accepted_unwind_samples\":" +
                   std::to_string(stats.accepted_unwind_samples) +
               ",\"irq_rejects\":" +
                   std::to_string(stats.irq_rejects) +
               ",\"instruction_rejects\":" +
                   std::to_string(stats.instruction_rejects) +
               ",\"guard_mismatches\":" +
                   std::to_string(stats.guard_mismatches) +
               ",\"pc_mismatches\":" +
                   std::to_string(stats.pc_mismatches) +
               ",\"nested_entries\":" +
                   std::to_string(stats.nested_entries) +
               ",\"depth_mismatches\":" +
                   std::to_string(stats.depth_mismatches) +
               ",\"max_depth\":" +
                   std::to_string(stats.max_depth) +
               ",\"sample_host_ns\":" +
                   std::to_string(stats.host_ns) +
               ",\"sample_instructions\":" +
                   std::to_string(stats.instructions) +
               ",\"sample_cycles\":" +
                   std::to_string(stats.cycles) + "}";
    }
    out += "]}";
    return out;
#endif
}
