// bus.cpp â€” DS memory bus (first bring-up slice: ARM9-centric).
//
// Implements bus_read/write_{u8,u16,u32} (the C ABI the recompiled banks
// call) over the DS memory map. Per-CPU views branch on g_nds_active.
// ARM9 honors CP15-placed ITCM (at 0) and DTCM (at a configurable base),
// which is why g_cp15 is consulted here.
//
// Memory map per GBATEK ("DS Memory Map"). I/O registers are stubbed for
// now (return 0, logged) â€” they get real models as the boot demands them
// (IPC, SPI, IRQ, POWCNTâ€¦). An always-on access ring records every bus
// touch so a probe can query the window of interest retroactively
// (OBSERVABILITY rule â€” never arm-then-capture).

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(NDS_REGIONS)
#include "region_runtime.h"
void runtime_region_map_changed();  // runtime_arm.cpp
#endif
#include "spu.h"
#include "state.h"
#if defined(NDS_ARM9_DYNARMIC)
#include "arm9_native.h"
#endif
#include "savestate.h"
#include "runtime_arm.h"
#include "io.h"
#include "mem_timing_profile.h"
#include "pc_profile.h"
#include "wifi.h"
#include "vram.h"
#include "emu_profile.h"

namespace {

#if defined(NDS_PROFILE_MEM_TIMING)
enum class MemTimingRegion : uint8_t {
    Arm9Itcm,
    Arm9Dtcm,
    Arm9Dcache,
    Arm9GbaRom,
    Arm9GbaSram,
    Arm9MainRam,
    Arm9PalVram,
    Arm9Other,
    Arm7MainRam,
    Arm7Vram,
    Arm7Wifi,
    Arm7GbaRom,
    Arm7GbaSram,
    Arm7OtherFast,
    Count,
};

constexpr size_t kMemTimingCpuCount = 2u;
constexpr size_t kMemTimingWidthCount = 4u;
constexpr size_t kMemTimingSequentialCount = 3u;
constexpr size_t kMemTimingRegionCount =
    static_cast<size_t>(MemTimingRegion::Count);

struct MemTimingStats {
    uint64_t calls = 0u;
    uint64_t guest_cycles = 0u;
    uint32_t min_cycles = UINT32_MAX;
    uint32_t max_cycles = 0u;
};

using MemTimingCells = std::array<std::array<std::array<std::array<
    MemTimingStats, kMemTimingRegionCount>, kMemTimingSequentialCount>,
    kMemTimingWidthCount>, kMemTimingCpuCount>;
MemTimingCells g_mem_timing_cells{};

bool mem_timing_count_enabled() {
    static const bool enabled = [] {
        const char* mode = std::getenv("NDS_MEM_TIMING_PROFILE");
        if (!mode || !*mode || std::strcmp(mode, "off") == 0) return false;
        if (std::strcmp(mode, "count") == 0) return true;
        std::fprintf(stderr,
            "invalid NDS_MEM_TIMING_PROFILE (expected off/count); disabling\n");
        return false;
    }();
    return enabled;
}

size_t mem_timing_width_index(uint32_t width) {
    return width == 1u ? 0u : width == 2u ? 1u : width == 4u ? 2u : 3u;
}

size_t mem_timing_sequential_index(uint32_t sequential) {
    return sequential == 0u ? 0u : sequential == 1u ? 1u : 2u;
}

const char* mem_timing_width_name(size_t index) {
    static constexpr const char* names[] = {"1", "2", "4", "other"};
    return names[index];
}

const char* mem_timing_sequential_name(size_t index) {
    static constexpr const char* names[] = {"0", "1", "other"};
    return names[index];
}

const char* mem_timing_region_name(MemTimingRegion region) {
    static constexpr const char* names[] = {
        "arm9_itcm", "arm9_dtcm", "arm9_dcache", "arm9_gba_rom",
        "arm9_gba_sram", "arm9_main_ram", "arm9_pal_vram",
        "arm9_other", "arm7_main_ram", "arm7_vram", "arm7_wifi",
        "arm7_gba_rom", "arm7_gba_sram", "arm7_other_fast",
    };
    return names[static_cast<size_t>(region)];
}

void mem_timing_note(uint32_t cpu, uint32_t width, uint32_t sequential,
                     MemTimingRegion region, uint32_t guest_cycles) {
    if (!mem_timing_count_enabled()) return;
    MemTimingStats& stats =
        g_mem_timing_cells[cpu][mem_timing_width_index(width)]
                          [mem_timing_sequential_index(sequential)]
                          [static_cast<size_t>(region)];
    ++stats.calls;
    stats.guest_cycles += guest_cycles;
    stats.min_cycles = std::min(stats.min_cycles, guest_cycles);
    stats.max_cycles = std::max(stats.max_cycles, guest_cycles);
}

MemTimingRegion arm7_mem_timing_region(uint32_t addr) {
    if (addr >= 0x02000000u && addr < 0x03000000u)
        return MemTimingRegion::Arm7MainRam;
    if (addr >= 0x06000000u && addr < 0x07000000u)
        return MemTimingRegion::Arm7Vram;
    if (addr >= 0x04800000u && addr < 0x04810000u)
        return MemTimingRegion::Arm7Wifi;
    if (addr >= 0x08000000u && addr < 0x0A000000u)
        return MemTimingRegion::Arm7GbaRom;
    if (addr >= 0x0A000000u && addr < 0x0B000000u)
        return MemTimingRegion::Arm7GbaSram;
    return MemTimingRegion::Arm7OtherFast;
}
#endif

// Backing stores. Sized to the architectural maxima; mirroring is applied
// at access time.
std::vector<uint8_t> g_main_ram;     // 4 MB shared, mirrored every 4 MB
std::vector<uint8_t> g_itcm;         // 32 KB max (ARM9)
std::vector<uint8_t> g_dtcm;         // 16 KB max (ARM9)
std::vector<uint8_t> g_shared_wram;  // 32 KB shared WRAM
std::vector<uint8_t> g_arm7_wram;    // 64 KB ARM7-only WRAM
std::vector<uint8_t> g_arm9_bios;    // 4 KB
std::vector<uint8_t> g_arm7_bios;    // 16 KB

// Tier-3 is permitted only for guest-materialized code. Track writes by
// physical backing page so mirrored virtual addresses and the two CPU views
// share one provenance generation. Reset/host image initialization does not
// mark pages; CPU stores and hardware masters converge on bus_write_* below.
constexpr uint32_t kExecPageShift = 12u;
constexpr uint32_t kExecPageSize = 1u << kExecPageShift;
std::vector<uint32_t> g_main_ram_generation;
std::vector<uint32_t> g_itcm_generation;
std::vector<uint32_t> g_dtcm_generation;
std::vector<uint32_t> g_shared_wram_generation;
std::vector<uint32_t> g_arm7_wram_generation;
std::vector<uint8_t> g_main_ram_written;
std::vector<uint8_t> g_itcm_written;
std::vector<uint8_t> g_dtcm_written;
std::vector<uint8_t> g_shared_wram_written;
std::vector<uint8_t> g_arm7_wram_written;
}  // namespace
bool g_bus_dma_master = false;
namespace {

// Exact code-write tracking (see NdsBusFastWin::code_mask in runtime_arm.h)
// for the backings code executes from under a mapping that WRAMCNT cannot
// move: main RAM, ITCM and ARM7 WRAM. Bits are set by bus_code_watch. A
// store that bumps a page's code generation makes every snapshot of that page
// stale, so it also drops the page's bits: whoever snapshots the new
// generation watches its blocks again. Without that, overlay churn marks more
// and more blocks and data stores keep invalidating code. Bits set by
// bus_code_watch_page (`pinned`) stay: its users compare page generations.
// Any mapping refresh (WRAMCNT, CP15 TCM,
// savestate, reset) bumps every code generation, so a snapshot taken under
// the old mapping is re-resolved.
struct CodeTrack {
    const std::vector<uint8_t>* bytes;
    uint32_t report_base;  // for the diagnostic only
    std::vector<uint64_t> mask;
    std::vector<uint64_t> pinned;  // subset of mask that is never dropped
    std::vector<uint32_t> gen;
};
CodeTrack g_code_main{&g_main_ram, 0x02000000u, {}, {}, {}};
CodeTrack g_code_itcm{&g_itcm, 0x01FF8000u, {}, {}, {}};
CodeTrack g_code_arm7_wram{&g_arm7_wram, 0x03800000u, {}, {}, {}};
#if defined(NDS_REGIONS)
// Region code depends on the epoch every mapping refresh moves, so shared
// WRAM can be tracked like the rest.
CodeTrack g_code_shared{&g_shared_wram, 0x03000000u, {}, {}, {}};
CodeTrack* const g_code_tracks[] = {&g_code_main, &g_code_itcm,
                                    &g_code_arm7_wram, &g_code_shared};
void region_sync_page(const CodeTrack* track, uint32_t index);
#else
CodeTrack* const g_code_tracks[] = {&g_code_main, &g_code_itcm,
                                    &g_code_arm7_wram};
void region_sync_page(const CodeTrack*, uint32_t) {}
#endif
// DTCM never executes. A page some snapshot or the coverage cache depends on
// anyway is watched whole (bus_code_watch_page) and publishes page cells as
// before; the ARM9 stack's pages publish nothing. Their page generations
// still move on every store. Shared WRAM is remapped by WRAMCNT under a
// fixed virtual page, so it keeps publishing every store (g_code_mask_all).
std::vector<uint64_t> g_dtcm_code_mask;
constexpr uint32_t kCodeMaskPages = 1024u;  // >= pages of any fast window
alignas(64) const uint64_t g_code_mask_all[kCodeMaskPages] = {
#define NDS_ONES8 ~0ull, ~0ull, ~0ull, ~0ull, ~0ull, ~0ull, ~0ull, ~0ull
#define NDS_ONES64 NDS_ONES8, NDS_ONES8, NDS_ONES8, NDS_ONES8, \
                   NDS_ONES8, NDS_ONES8, NDS_ONES8, NDS_ONES8
    NDS_ONES64, NDS_ONES64, NDS_ONES64, NDS_ONES64,
    NDS_ONES64, NDS_ONES64, NDS_ONES64, NDS_ONES64,
    NDS_ONES64, NDS_ONES64, NDS_ONES64, NDS_ONES64,
    NDS_ONES64, NDS_ONES64, NDS_ONES64, NDS_ONES64,
#undef NDS_ONES64
#undef NDS_ONES8
};

inline void bump_code_gen(uint32_t& cell) {
    if (++cell == 0u) cell = 1u;
}

std::vector<uint32_t>* generation_for_ptr(const uint8_t* ptr,
                                          uint32_t* offset) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    auto match = [&](const std::vector<uint8_t>& bytes,
                     std::vector<uint32_t>& generations) -> bool {
        const uintptr_t base = reinterpret_cast<uintptr_t>(bytes.data());
        if (p < base || p >= base + bytes.size()) return false;
        *offset = static_cast<uint32_t>(p - base);
        return true;
    };
    if (match(g_main_ram, g_main_ram_generation)) return &g_main_ram_generation;
    if (match(g_itcm, g_itcm_generation)) return &g_itcm_generation;
    if (match(g_dtcm, g_dtcm_generation)) return &g_dtcm_generation;
    if (match(g_shared_wram, g_shared_wram_generation)) return &g_shared_wram_generation;
    if (match(g_arm7_wram, g_arm7_wram_generation)) return &g_arm7_wram_generation;
    return nullptr;
}

std::vector<uint8_t>* written_for_ptr(const uint8_t* ptr, uint32_t* offset);

void note_ram_write(uint8_t* ptr, uint32_t width) {
    uint32_t offset = 0;
    std::vector<uint32_t>* generations = generation_for_ptr(ptr, &offset);
    if (!generations || width == 0u) return;
    const uint32_t first = offset >> kExecPageShift;
    const uint32_t last = (offset + width - 1u) >> kExecPageShift;
    for (uint32_t page = first; page <= last && page < generations->size(); ++page) {
        uint32_t& generation = (*generations)[page];
        if (++generation == 0u) generation = 1u;
    }
    // Same rule as the inline fast path (nds_busf_note_write) for the
    // tracked backings: the handler publishes only a store that touches a
    // watched block. These windows index their backing from offset 0.
    if (generations == &g_main_ram_generation && g_busf_main.code_gen) {
        runtime_note_code_store(&g_busf_main, offset, width);
    } else if (generations == &g_itcm_generation && g_busf_itcm.code_gen) {
        runtime_note_code_store(&g_busf_itcm, offset, width);
    } else if (generations == &g_arm7_wram_generation &&
               g_busf_wram_hi[0].code_gen) {
        runtime_note_code_store(&g_busf_wram_hi[0], offset, width);
    } else {
        runtime_note_code_write_pages(generations->data() + first,
            std::min<uint32_t>(last + 1u, generations->size()) - first);
    }
    uint32_t written_offset = 0u;
    if (std::vector<uint8_t>* written =
            written_for_ptr(ptr, &written_offset)) {
        const uint32_t end = std::min<uint32_t>(
            static_cast<uint32_t>(written->size()), written_offset + width);
        std::fill(written->begin() + written_offset,
                  written->begin() + end, uint8_t{1});
    }
}

// ── Code-store report (NDS_CODE_STORE_REPORT=1) ────────────────────────
// Host-only diagnostic: which watched 64-byte blocks get stored to, by which
// guest PC, and which validation range watches them. Printed at exit.
struct CodeStoreDiag {
    bool enabled = false;
    struct Block {
        uint64_t bumps = 0;
        uint32_t watch_pc = 0, watch_addr = 0, watch_size = 0;
        std::unordered_map<uint64_t, uint64_t> writers;  // cpu<<32 | pc
    };
    std::unordered_map<uint32_t, Block> blocks;  // backing offset >> 6
    uint64_t store_calls = 0, store_bumps = 0, page_calls = 0, all_calls = 0;
    uint64_t untracked[5] = {};  // itcm, dtcm, wram_lo, wram_hi, other
    CodeStoreDiag() {
        const char* v = std::getenv("NDS_CODE_STORE_REPORT");
        enabled = v && *v && *v != '0';
        if (enabled) std::atexit([] { report(); });
    }
    static void report();
};
CodeStoreDiag& g_code_diag = *new CodeStoreDiag();
void CodeStoreDiag::report() {
    auto& d = g_code_diag;
    std::fprintf(stderr, "[code-store] store_calls=%llu bumps=%llu page_calls=%llu all_calls=%llu blocks=%zu\n",
        (unsigned long long)d.store_calls, (unsigned long long)d.store_bumps,
        (unsigned long long)d.page_calls, (unsigned long long)d.all_calls,
        d.blocks.size());
    std::fprintf(stderr, "[code-store] untracked publications itcm=%llu dtcm=%llu wram_lo=%llu wram_hi=%llu other=%llu\n",
        (unsigned long long)d.untracked[0], (unsigned long long)d.untracked[1],
        (unsigned long long)d.untracked[2], (unsigned long long)d.untracked[3],
        (unsigned long long)d.untracked[4]);
    std::vector<std::pair<uint64_t, uint32_t>> order;
    for (auto& [b, row] : d.blocks) if (row.bumps) order.push_back({row.bumps, b});
    std::sort(order.rbegin(), order.rend());
    for (size_t i = 0; i < order.size() && i < 30; ++i) {
        const auto& row = d.blocks[order[i].second];
        const uint32_t key = order[i].second;
        std::fprintf(stderr, "[code-store] block %08X bumps=%llu watched_by pc=%08X range=%08X+%X writers:",
            g_code_tracks[key >> 24]->report_base + ((key & 0xFFFFFFu) << 6),
            (unsigned long long)row.bumps,
            row.watch_pc, row.watch_addr, row.watch_size);
        std::vector<std::pair<uint64_t, uint64_t>> w;
        for (auto& [k, n] : row.writers) w.push_back({n, k});
        std::sort(w.rbegin(), w.rend());
        for (size_t j = 0; j < w.size() && j < 4; ++j)
            std::fprintf(stderr, " arm%c:%08X x%llu", (w[j].second >> 32) ? '7' : '9',
                unsigned(w[j].second), (unsigned long long)w[j].first);
        std::fputc('\n', stderr);
    }
}

}  // namespace

void bus_code_diag_untracked(const NdsBusFastWin* w) {
    if (!g_code_diag.enabled) return;
    const int k = w == &g_busf_itcm ? 0 : w == &g_busf_dtcm ? 1
        : (w == &g_busf_wram_lo[0] || w == &g_busf_wram_lo[1]) ? 2
        : (w == &g_busf_wram_hi[0] || w == &g_busf_wram_hi[1]) ? 3 : 4;
    ++g_code_diag.untracked[k];
}

extern "C" {
uint32_t g_code_diag_watch_pc = 0, g_code_diag_watch_addr = 0,
         g_code_diag_watch_size = 0;
}

// The tracked backing behind a window (its code_gen cells), or nullptr.
static CodeTrack* code_track_for(const NdsBusFastWin* w, uint32_t* base_page) {
    if (!w || !w->code_gen) return nullptr;
    for (CodeTrack* t : g_code_tracks) {
        if (t->gen.empty()) continue;
        if (w->code_gen >= t->gen.data() &&
            w->code_gen < t->gen.data() + t->gen.size()) {
            *base_page = static_cast<uint32_t>(w->code_gen - t->gen.data());
            return t;
        }
    }
    return nullptr;
}

uint32_t* bus_code_watch(uint32_t page, uint64_t blocks) {
    uint32_t off = 0u;
    const NdsBusFastWin* w = nds_busf_classify(page, &off);
    if (!w || !w->data) return nullptr;
    uint32_t base_page = 0u;
    CodeTrack* const t = code_track_for(w, &base_page);
    if (!t) return nullptr;
    const uint32_t index = base_page + (off >> kExecPageShift);
    if (index >= t->gen.size()) return nullptr;
    if (g_code_diag.enabled) [[unlikely]] {
        const uint32_t track = static_cast<uint32_t>(t - g_code_tracks[0]);
        for (uint32_t b = 0; b < 64u; ++b) {
            if (!((blocks >> b) & 1u) || ((t->mask[index] >> b) & 1u))
                continue;
            auto& row = g_code_diag.blocks[(track << 24u) | (index << 6u) | b];
            row.watch_pc = g_code_diag_watch_pc;
            row.watch_addr = g_code_diag_watch_addr;
            row.watch_size = g_code_diag_watch_size;
        }
    }
    const bool first = t->mask[index] == 0u;
    t->mask[index] |= blocks;
    if (first && blocks) region_sync_page(t, index);
    return t->gen.data() + index;
}

uint32_t* bus_code_store(const NdsBusFastWin* w, uint32_t offset,
                         uint32_t width, uint32_t* count) {
    *count = 0u;
    if (g_code_diag.enabled) [[unlikely]] ++g_code_diag.store_calls;
    uint32_t base_page = 0u;
    CodeTrack* const t = code_track_for(w, &base_page);
    if (width == 0u || !t) return nullptr;
    // Window offsets are page-aligned relative to the backing (base_page),
    // and the window's mask table is indexed like its code_gen cells.
    const uint32_t limit = static_cast<uint32_t>(
        (t->gen.size() - base_page) << kExecPageShift);
    if (offset >= limit) return nullptr;
    const uint32_t end = std::min<uint32_t>(offset + width - 1u, limit - 1u);
    const uint64_t* const mask = w->code_mask;
    uint32_t* const gen = w->code_gen;
    uint32_t* first_bumped = nullptr;
    for (uint32_t page = offset >> kExecPageShift;
         page <= (end >> kExecPageShift); ++page) {
        const uint32_t lo = std::max(offset, page << kExecPageShift);
        const uint32_t hi = std::min(end, (page << kExecPageShift) | 0xFFFu);
        const uint32_t lo_block = (lo >> 6u) & 63u;
        const uint32_t hi_block = (hi >> 6u) & 63u;
        const uint64_t blocks = (~0ull >> (63u - hi_block)) &
                                (~0ull << lo_block);
        if (!(mask[page] & blocks)) continue;
        bump_code_gen(gen[page]);
        if (g_code_diag.enabled) [[unlikely]] {
            ++g_code_diag.store_bumps;
            const uint32_t track = static_cast<uint32_t>(t - g_code_tracks[0]);
            const uint64_t writer =
                (uint64_t{g_nds_active == NDS_ARM7 ? 1u : 0u} << 32u) |
                g_cpu.R[15];
            for (uint32_t b = lo >> 6u; b <= hi >> 6u; ++b) {
                if (!((mask[page] >> (b & 63u)) & 1u)) continue;
                auto& row = g_code_diag.blocks[(track << 24u) |
                                               ((base_page << 6u) + b)];
                ++row.bumps;
                ++row.writers[writer];
            }
        }
        // The caller publishes this bump, which re-watches the active guard.
        t->mask[base_page + page] = t->pinned[base_page + page];
        region_sync_page(t, base_page + page);
        if (!first_bumped) first_bumped = gen + page;
        *count = static_cast<uint32_t>(gen + page - first_bumped) + 1u;
    }
    return first_bumped;
}

uint32_t* bus_code_store_pages(const uint32_t* page_gen, uint32_t count) {
    if (!page_gen || count == 0u) return nullptr;
    const std::vector<uint32_t>* const page_gens[] = {
        &g_main_ram_generation, &g_itcm_generation, &g_arm7_wram_generation,
        &g_shared_wram_generation};
    for (size_t k = 0; k < std::size(g_code_tracks); ++k) {
        const std::vector<uint32_t>& v = *page_gens[k];
        CodeTrack& t = *g_code_tracks[k];
        if (v.empty() || t.gen.size() != v.size()) continue;
        const uintptr_t base = reinterpret_cast<uintptr_t>(v.data());
        const uintptr_t p = reinterpret_cast<uintptr_t>(page_gen);
        if (p < base) continue;
        const uintptr_t index = (p - base) / sizeof(uint32_t);
        if ((p - base) % sizeof(uint32_t) != 0u || index + count > v.size())
            continue;
        if (g_code_diag.enabled) [[unlikely]] ++g_code_diag.page_calls;
        for (uint32_t i = 0u; i < count; ++i)
            bump_code_gen(t.gen[index + i]);
        return t.gen.data() + index;
    }
    return nullptr;
}

void bus_code_store_all() {
    if (g_code_diag.enabled) [[unlikely]] ++g_code_diag.all_calls;
    for (CodeTrack* t : g_code_tracks)
        for (uint32_t& cell : t->gen) bump_code_gen(cell);
}

namespace {

uint32_t page_generation_for_ptr(const uint8_t* ptr) {
    uint32_t offset = 0;
    std::vector<uint32_t>* generations = generation_for_ptr(ptr, &offset);
    if (!generations) return 0u;
    const uint32_t page = offset >> kExecPageShift;
    return page < generations->size() ? (*generations)[page] : 0u;
}

std::vector<uint8_t>* written_for_ptr(const uint8_t* ptr, uint32_t* offset) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    auto match = [&](const std::vector<uint8_t>& bytes,
                     std::vector<uint8_t>& written) -> bool {
        const uintptr_t base = reinterpret_cast<uintptr_t>(bytes.data());
        if (p < base || p >= base + bytes.size()) return false;
        *offset = static_cast<uint32_t>(p - base);
        return true;
    };
    if (match(g_main_ram, g_main_ram_written)) return &g_main_ram_written;
    if (match(g_itcm, g_itcm_written)) return &g_itcm_written;
    if (match(g_dtcm, g_dtcm_written)) return &g_dtcm_written;
    if (match(g_shared_wram, g_shared_wram_written)) return &g_shared_wram_written;
    if (match(g_arm7_wram, g_arm7_wram_written)) return &g_arm7_wram_written;
    return nullptr;
}

// Always-on bus-access ring.
struct BusEvent {
    uint64_t seq;
    uint8_t  cpu;     // 0 ARM9 / 1 ARM7
    uint8_t  write;   // 0 read / 1 write
    uint8_t  width;   // 1 / 2 / 4
    uint32_t addr;
    uint32_t value;
};
constexpr uint32_t kRingSize = 8192;
BusEvent g_ring[kRingSize];
uint32_t g_ring_w = 0;
uint64_t g_ring_seq = 0;

constexpr uint32_t kWatchSize = 512;
BusWatchEvent g_watch[kWatchSize];
uint32_t g_watch_w = 0;
uint32_t g_watch_count = 0;

bool watch_range(uint32_t addr, uint32_t width, uint32_t lo, uint32_t hi) {
    uint32_t end = addr + width;
    return addr < hi && end > lo;
}

bool watch_addr(uint32_t addr, uint32_t width) {
    return watch_range(addr, width, 0x021F0000u, 0x021F0040u) ||
           // Firmware menu/settings job-control block. IPC callbacks and
           // editor state machines exchange command state here.
           watch_range(addr, width, 0x02356000u, 0x02356200u) ||
           watch_range(addr, width, 0x027FF800u, 0x027FF880u) ||
           // ARM9 firmware IRQ/callback stack.  Keeping this always-on makes
           // an interrupt accepted at the wrong instruction observable even
           // when the handler later reconverges in every architectural reg.
           watch_range(addr, width, 0x03003F00u, 0x03004000u) ||
           watch_range(addr, width, 0x0380F800u, 0x0380F840u) ||
           watch_range(addr, width, 0x04000130u, 0x04000138u) ||
           // Firmware settings performs a Wi-Fi MAC/RF self-test. Preserve
           // its complete MMIO tail so a wrong read can be traced to the
           // guest write that established the register value.
           watch_range(addr, width, 0x04800000u, 0x04810000u);
}

bool gba_slot_selected() {
    const bool arm7_owns = (nds_exmemcnt(0) & 0x0080u) != 0u;
    return (g_nds_active == NDS_ARM7) == arm7_owns;
}

uint16_t gba_open_bus_rom16(uint32_t addr) {
    static constexpr uint16_t decay[4] = {0xFE08u, 0x0000u, 0x0000u, 0xFFFFu};
    const int owner = (nds_exmemcnt(0) & 0x0080u) ? 1 : 0;
    const uint16_t ex = nds_exmemcnt(owner);
    return static_cast<uint16_t>(((addr >> 1u) & 0xFFFFu) |
                                 decay[(ex >> 2u) & 3u]);
}

// nds_bus_map_title_rom: a title's read-only block in the ARM9's view of
// the slot-2 ROM range.
const uint8_t* g_title_rom = nullptr;
uint32_t g_title_rom_base = 0;
uint32_t g_title_rom_size = 0;

bool title_rom_read(uint32_t addr, uint32_t width, uint32_t* value) {
    if (!g_title_rom || g_nds_active != NDS_ARM9 || addr < g_title_rom_base ||
        addr - g_title_rom_base >= g_title_rom_size)
        return false;
    // Aligned as the bus aligns any access; bytes past the end read 0.
    const uint32_t a = addr & ~(width - 1u);
    uint32_t v = 0;
    for (uint32_t i = 0; i < width; ++i) {
        const uint32_t o = a + i - g_title_rom_base;
        if (o < g_title_rom_size) v |= uint32_t{g_title_rom[o]} << (8u * i);
    }
    *value = v;
    return true;
}

// nds_bus_map_title_ram: plain RAM a title adds for the ARM9 in the slot-2
// ROM range, served by resolve() whatever EXMEMCNT says.
std::vector<uint8_t> g_title_ram;
uint32_t g_title_ram_base = 0;

inline uint8_t* title_ram_resolve(uint32_t addr, uint32_t len) {
    if (g_title_ram.empty() || g_nds_active != NDS_ARM9) return nullptr;
    const uint32_t o = addr - g_title_ram_base;
    if (o >= g_title_ram.size() || o + len > g_title_ram.size()) return nullptr;
    return g_title_ram.data() + o;
}

// nds_bus_map_host_ram: a chunk is allocated, zeroed, by the first access to it,
// and never freed: other threads read the game's memory too.
constexpr uint32_t kHostChunkShift = 20u;
constexpr uint32_t kHostChunkSize = 1u << kHostChunkShift;
std::atomic<uint8_t*> g_host_ram[kNdsHostRamMax >> kHostChunkShift];
std::atomic<uint32_t> g_host_ram_size{0};

// The region code's page table entries of a chunk; null data takes them out.
void host_ram_publish(uint32_t chunk, uint8_t* data);

uint8_t* host_ram_chunk(uint32_t chunk) {
    uint8_t* bytes = g_host_ram[chunk].load(std::memory_order_acquire);
    if (bytes) return bytes;
    uint8_t* const made = new (std::nothrow) uint8_t[kHostChunkSize]();
    if (!made) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
            std::fprintf(stderr, "[bus] the host has no memory left\n");
        return nullptr;
    }
    if (!g_host_ram[chunk].compare_exchange_strong(bytes, made)) {
        delete[] made;
        return bytes;
    }
    host_ram_publish(chunk, made);
    return made;
}

inline uint8_t* host_ram_resolve(uint32_t addr, uint32_t len) {
    const uint32_t o = addr - kNdsHostRamBase;
    const uint32_t at = o & (kHostChunkSize - 1u);
    if (o >= g_host_ram_size || len > kHostChunkSize - at) return nullptr;
    uint8_t* const chunk = host_ram_chunk(o >> kHostChunkShift);
    return chunk ? chunk + at : nullptr;
}

// All zero again; the chunks past the new size stay for a later one.
void host_ram_resize(uint32_t size) {
    for (uint32_t i = 0; i < std::size(g_host_ram); ++i) {
        uint8_t* const bytes = g_host_ram[i];
        if (!bytes) continue;
        std::memset(bytes, 0, kHostChunkSize);
        host_ram_publish(i, i < size >> kHostChunkShift ? bytes : nullptr);
    }
    g_host_ram_size = size;
}

bool gba_slot_read(uint32_t addr, uint32_t width, uint32_t* value) {
    if (addr < 0x08000000u || addr >= 0x0B000000u) return false;
    if (title_rom_read(addr, width, value)) return true;
    if (!gba_slot_selected()) {
        *value = 0u;
        return true;
    }
    if (addr < 0x0A000000u) {
        const uint32_t a = addr & ~1u;
        const uint16_t lo = gba_open_bus_rom16(a);
        if (width == 1u) *value = (lo >> ((addr & 1u) * 8u)) & 0xFFu;
        else if (width == 2u) *value = lo;
        else *value = uint32_t{lo} |
                      (uint32_t{gba_open_bus_rom16((addr & ~3u) + 2u)} << 16u);
    } else {
        // No GBA cartridge is inserted during firmware-menu boot.  melonDS's
        // empty-slot SRAM reads are pulled high.
        *value = width == 1u ? 0xFFu : width == 2u ? 0xFFFFu : 0xFFFFFFFFu;
    }
    return true;
}

bool gba_slot_write(uint32_t addr) {
    // Empty slot: selected writes have no effect; deselected writes are also
    // ignored.  Treat the range as mapped so it does not become a false
    // dispatch/unmapped diagnostic.
    return addr >= 0x08000000u && addr < 0x0B000000u;
}

void watch_push(uint8_t write, uint8_t width, uint32_t addr, uint32_t value) {
    if (!watch_addr(addr, width)) return;
    BusWatchEvent& e = g_watch[g_watch_w];
    e.seq = g_ring_seq;
    e.cpu = static_cast<uint8_t>(g_nds_active);
    e.cycles = g_runtime_cycles;
    e.insn = g_insn_count[g_nds_active == NDS_ARM9 ? 0 : 1];
    e.write = write;
    e.width = width;
    e.pc = g_cpu.R[15];
    e.addr = addr;
    e.value = value;
    g_watch_w = (g_watch_w + 1u) % kWatchSize;
    if (g_watch_count < kWatchSize) ++g_watch_count;
}

inline void ring_push(uint8_t write, uint8_t width, uint32_t addr, uint32_t value) {
    // Interactive play has nothing that reads the ring or the watch, and the
    // inline fast path skips both there too.
    if (!g_runtime_deep_trace) return;
    BusEvent& e = g_ring[g_ring_w];
    e.seq = ++g_ring_seq;
    e.cpu = static_cast<uint8_t>(g_nds_active);
    e.write = write;
    e.width = width;
    e.addr = addr;
    e.value = value;
    g_ring_w = (g_ring_w + 1u) % kRingSize;
    watch_push(write, width, addr, value);
}

// Resolve an address to a backing pointer for the active CPU. Returns
// nullptr for unmapped / I-O addresses (handled separately). `len` is the
// access width for bounds checks.
uint8_t* resolve(uint32_t addr, uint32_t len) {
    const bool arm9 = (g_nds_active == NDS_ARM9);

    // The TCMs sit inside the ARM9 core; DMA (BusDmaScope) never sees them.
    if (arm9 && !g_bus_dma_master) {
        // ITCM: responds across its virtual region [0, itcm_size) (the DS
        // firmware programs a 32 MB span), with the 32 KB physical backing
        // MIRRORED every 32 KB within that span. itcm_size is the virtual
        // span; the mirror modulus is the physical size (g_itcm.size()).
        if (g_cp15.itcm_enable && g_cp15.itcm_size &&
            addr < 0x02000000u && addr < g_cp15.itcm_size) {
            uint32_t o = addr & static_cast<uint32_t>(g_itcm.size() - 1u);
            if (o + len <= g_itcm.size()) return g_itcm.data() + o;
        }
        // DTCM: at its configured base.
        if (g_cp15.dtcm_enable && g_cp15.dtcm_size &&
            addr >= g_cp15.dtcm_base &&
            addr - g_cp15.dtcm_base < g_cp15.dtcm_size) {
            uint32_t o = addr - g_cp15.dtcm_base;
            if (o + len <= g_dtcm.size()) return g_dtcm.data() + o;
        }
    }

    // Main RAM: 0x02000000-0x02FFFFFF, mirrored every 4 MB.
    if (addr >= 0x02000000u && addr < 0x03000000u) {
        uint32_t o = addr & 0x003FFFFFu;
        if (o + len <= g_main_ram.size()) return g_main_ram.data() + o;
    }
    // Shared WRAM (0x03000000 region) â€” simplified: serve the 32 KB block
    // mirrored. (WRAMCNT split modeling comes with the ARM7 slice.)
    if (addr >= 0x03000000u && addr < 0x03800000u) {
        const uint32_t mode = nds_wramcnt() & 3u;
        if (arm9) {
            if (mode == 0) {
                const uint32_t o = addr & 0x7FFFu;
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            } else if (mode == 1 || mode == 2) {
                const uint32_t base = mode == 1 ? 0x4000u : 0u;
                const uint32_t o = base + (addr & 0x3FFFu);
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            }
        } else {
            if (mode == 0) {
                const uint32_t o = addr & 0xFFFFu;
                if (o + len <= g_arm7_wram.size()) return g_arm7_wram.data() + o;
            } else if (mode == 1 || mode == 2) {
                const uint32_t base = mode == 1 ? 0u : 0x4000u;
                const uint32_t o = base + (addr & 0x3FFFu);
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            } else {
                const uint32_t o = addr & 0x7FFFu;
                if (o + len <= g_shared_wram.size()) return g_shared_wram.data() + o;
            }
        }
    }
    // ARM7-only WRAM: 64 KB at 0x03800000, mirrored up to 0x03FFFFFF
    // (the ARM7 IRQ-vector / stack area at 0x03FFFFxx maps here).
    if (addr >= 0x03800000u && addr < 0x04000000u) {
        uint32_t o = addr & 0x0000FFFFu;
        if (o + len <= g_arm7_wram.size()) return g_arm7_wram.data() + o;
    }
    // ARM9 BIOS (high) / ARM7 BIOS (low).
    if (arm9 && addr >= 0xFFFF0000u) {
        uint32_t o = addr & 0x00000FFFu;
        if (o + len <= g_arm9_bios.size()) return g_arm9_bios.data() + o;
    }
    if (!arm9 && addr < 0x00004000u) {
        uint32_t o = addr & 0x00003FFFu;
        if (o + len <= g_arm7_bios.size()) return g_arm7_bios.data() + o;
    }
    if (addr >= 0x08000000u && addr < 0x0A000000u)
        return title_ram_resolve(addr, len);
    if (addr - kNdsHostRamBase < g_host_ram_size) return host_ram_resolve(addr, len);
    return nullptr;
}

// I/O space (0x04000000-0x04FFFFFF) routes to the register model (io.cpp).
bool is_io(uint32_t addr) { return (addr >= 0x04000000u && addr < 0x05000000u); }

// The two calls below are the whole CPU slow-path I/O funnel, which makes
// them the right place for the MMIO population of pc_profile.h: emu_attrib's
// NDS_EMU_BUS_MMIO bucket prices exactly the accesses that pass through here,
// and the histogram names the registers behind that price. Gated inside the
// note (1-in-kNdsPcMmioGate), no clock, no region.
uint32_t io_read(uint32_t addr, uint32_t width) {
    nds_pc_profile_note_mmio(g_nds_active, addr, false);
    return nds_io_read(addr, width);
}
void io_write(uint32_t addr, uint32_t value, uint32_t width) {
    nds_pc_profile_note_mmio(g_nds_active, addr, true);
    nds_io_write(addr, value, width);
}

void unmapped(uint32_t addr, bool write, uint32_t width, uint32_t value) {
    static int warned = 0;
    if (warned < 64) {
        std::fprintf(stderr, "[bus] ARM%c unmapped %s 0x%08X w=%u%s\n",
                     g_nds_active == NDS_ARM9 ? '9' : '7',
                     write ? "write" : "read", addr, width,
                     write ? "" : " (â†’0)");
        ++warned;
    }
    (void)value;
}

}  // namespace

bool nds_bus_map_title_rom(uint32_t base, const uint8_t* data, uint32_t size) {
    if (!data) {
        g_title_rom = nullptr;
        g_title_rom_base = g_title_rom_size = 0;
        return true;
    }
    if (base < 0x08000000u || size == 0u || size > 0x0A000000u - base)
        return false;
    g_title_rom = data;
    g_title_rom_base = base;
    g_title_rom_size = size;
    return true;
}

bool nds_bus_map_title_ram(uint32_t base, uint32_t size) {
    if (size == 0u) {
        g_title_ram.clear();
        g_title_ram.shrink_to_fit();
        g_title_ram_base = 0;
#if defined(NDS_REGIONS)
        bus_fast_refresh();
#endif
        return true;
    }
    if (base < 0x08000000u || base > 0x0A000000u - size) return false;
    if (g_title_ram_base == base && g_title_ram.size() == size) return true;
    g_title_ram.assign(size, 0u);
    g_title_ram_base = base;
#if defined(NDS_REGIONS)
    bus_fast_refresh();
#endif
    return true;
}

const uint8_t* nds_bus_title_ram_span(uint32_t addr, uint64_t bytes) {
    if (const uint32_t o = addr - kNdsHostRamBase; o < g_host_ram_size) {
        const uint8_t* const chunk = g_host_ram[o >> kHostChunkShift];
        const uint32_t at = o & (kHostChunkSize - 1u);
        return chunk && bytes <= kHostChunkSize - at ? chunk + at : nullptr;
    }
    const uint32_t offset = addr - g_title_ram_base;
    if (offset >= g_title_ram.size() || bytes > g_title_ram.size() - offset)
        return nullptr;
    return g_title_ram.data() + offset;
}

bool nds_bus_title_ram_contains(uint32_t addr) {
    return !g_title_ram.empty() && addr - g_title_ram_base < g_title_ram.size();
}

uint32_t nds_bus_map_host_ram(uint64_t size) {
    size = std::min<uint64_t>(size, kNdsHostRamMax) & ~uint64_t{kHostChunkSize - 1u};
    host_ram_resize(static_cast<uint32_t>(size));
    return g_host_ram_size;
}

bool nds_bus_host_ram_contains(uint32_t addr, uint32_t bytes) {
    const uint32_t o = addr - kNdsHostRamBase;
    return o < g_host_ram_size && bytes <= g_host_ram_size - o;
}

// Per-CPU last code-fetch PC, for the sequential/non-sequential distinction in
// runtime_code_cycles (a sequential fetch is far cheaper than a branch/refill).
uint32_t g_last_code_pc[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
// C linkage + declared in runtime_arm.h: the inline data-timing fast path
// records the last data address itself (arm7_cycle_combine reads it).
extern "C" uint32_t g_last_data_addr[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
static void reset_arm9_code_timing();

void bus_init() {
#if defined(NDS_ARM9_DYNARMIC)
    nds_arm9_native_clear();
#endif
    g_last_code_pc[0] = g_last_code_pc[1] = 0xFFFFFFFFu;
    g_last_data_addr[0] = g_last_data_addr[1] = 0xFFFFFFFFu;
    reset_arm9_code_timing();
    g_main_ram.assign(4u * 1024 * 1024, 0);
    g_itcm.assign(32u * 1024, 0);
    g_dtcm.assign(16u * 1024, 0);
    g_shared_wram.assign(32u * 1024, 0);
    g_arm7_wram.assign(64u * 1024, 0);
    g_arm9_bios.assign(4u * 1024, 0);
    g_arm7_bios.assign(16u * 1024, 0);
    std::fill(g_title_ram.begin(), g_title_ram.end(), uint8_t{0});
    host_ram_resize(0u);
    g_main_ram_generation.assign(g_main_ram.size() / kExecPageSize, 0u);
    g_itcm_generation.assign(g_itcm.size() / kExecPageSize, 0u);
    g_dtcm_generation.assign(g_dtcm.size() / kExecPageSize, 0u);
    g_shared_wram_generation.assign(g_shared_wram.size() / kExecPageSize, 0u);
    g_arm7_wram_generation.assign(g_arm7_wram.size() / kExecPageSize, 0u);
    g_main_ram_written.assign(g_main_ram.size(), 0u);
    g_itcm_written.assign(g_itcm.size(), 0u);
    g_dtcm_written.assign(g_dtcm.size(), 0u);
    g_shared_wram_written.assign(g_shared_wram.size(), 0u);
    g_arm7_wram_written.assign(g_arm7_wram.size(), 0u);
    // Page generations restart at 0, so every cached snapshot must already
    // be gone here (as for page generations). Code generations do not
    // restart: bumping them keeps any snapshot that survived stale.
    // Watched non-main pages stay watched (stale bits only publish more).
    g_dtcm_code_mask.resize(g_dtcm_generation.size(), 0u);
    {
        const size_t pages[] = {g_main_ram_generation.size(),
                                g_itcm_generation.size(),
                                g_arm7_wram_generation.size(),
                                g_shared_wram_generation.size()};
        for (size_t k = 0; k < std::size(g_code_tracks); ++k) {
            CodeTrack& t = *g_code_tracks[k];
            if (t.gen.size() != pages[k]) {
                t.gen.assign(pages[k], 1u);
                t.mask.assign(pages[k], 0u);
                t.pinned.assign(pages[k], 0u);
            }
        }
    }
    // bus_fast_refresh below bumps every code generation.
    g_ring_w = 0;
    g_ring_seq = 0;
    g_watch_w = 0;
    g_watch_count = 0;
    bus_fast_refresh();
}

void bus_debug_history_reset() {
    g_ring_w = 0;
    g_ring_seq = 0;
    g_watch_w = 0;
    g_watch_count = 0;
}

// ── Inline bus fast path (B3): exported fast-map windows ───────────────
// The static-inline bus_read_*/bus_write_* layer in runtime_arm.h serves
// main RAM / WRAM / ARM9 TCM directly from these windows while the
// deep-trace policy is off (interactive frontend). Each window mirrors
// resolve()'s mapping for its address range EXACTLY — same backing, same
// mirror mask, same bounds — plus the parallel Tier-3 provenance arrays
// so fast writes preserve written[]/generation semantics byte-for-byte.
// Recomputed whenever a mapping input changes: bus_init (backings are
// (re)allocated), WRAMCNT writes (io.cpp), CP15 control/TCM writes
// (cp15.cpp).

extern "C" {
NdsBusFastWin g_busf_main = {};
NdsBusFastWin g_busf_wram_lo[2] = {};
NdsBusFastWin g_busf_wram_hi[2] = {};
NdsBusFastWin g_busf_itcm = {};
NdsBusFastWin g_busf_dtcm = {};
uint64_t g_busf_mapping_generation = 0;
uint32_t g_busf_itcm_limit = 0;
uint32_t g_busf_dtcm_base = 0;
uint32_t g_busf_dtcm_limit = 0;
// TCM placement as the DATA-TIMING model sees it (beads-yjp.70 phase 2 B).
// Deliberately NOT the g_busf_* window bounds above: those are clamped to
// the physically allocated backing (DTCM 16 KiB) because they serve bytes,
// while runtime_mem_cycles charges the ARM9's TCM cost over the full
// PROGRAMMED virtual span. Published from bus_fast_refresh(), which every
// path that can move TCM already calls (bus_init, CP15 c1/c9 writes,
// cp15_reset, CP15 savestate import).
uint32_t g_memt_itcm_limit = 0;   // itcm_enable ? itcm_size : 0
uint32_t g_memt_dtcm_base = 0;
uint32_t g_memt_dtcm_size = 0;    // dtcm_enable ? dtcm_size : 0
}

#if defined(NDS_FLAT_ARM9_TIMING)
#include "mem_run_access.h"
#endif

// ── Region code's page tables (region_runtime.h) ───────────────────────
#if defined(NDS_REGIONS)
extern "C" {
const uint8_t* g_region_rd[2][NDS_REGION_TABLE_SIZE] = {};
uint8_t* g_region_wr[2][NDS_REGION_TABLE_SIZE] = {};
}
namespace {
constexpr uint32_t kReadShift = 14u;
// One mirrored window of a CPU's map, as resolve() has it. Later windows
// cover earlier ones.
struct RegionWindow {
    uint32_t cpu, base, size;
    uint8_t* data;
    uint32_t mask;            // size of the backing - 1
    CodeTrack* track;         // null: never holds code
    uint32_t track_page;      // the backing's first page in it
};
std::vector<RegionWindow> g_region_windows;

void region_map_write(const RegionWindow& w, uint32_t offset) {
    const uint32_t addr = w.base + offset, at = offset & w.mask;
    const bool code = w.track &&
        w.track->mask[w.track_page + (at >> kExecPageShift)] != 0u;
    g_region_wr[w.cpu][addr >> kExecPageShift] = code ? nullptr
        : reinterpret_cast<uint8_t*>(
              reinterpret_cast<uintptr_t>(w.data + at) - addr);
}

// A page gained its first watched block or lost its last: stores to it, by
// either CPU and through any mirror, change between slow and direct.
void region_sync_page(const CodeTrack* track, uint32_t index) {
    for (std::size_t k = 0; k < g_region_windows.size(); ++k) {
        const RegionWindow& w = g_region_windows[k];
        const uint32_t page = index - w.track_page;
        if (w.track != track || page > (w.mask >> kExecPageShift)) continue;
        for (uint32_t o = page << kExecPageShift; o < w.size; o += w.mask + 1u) {
            const uint32_t addr = w.base + o;
            bool covered = false;
            for (std::size_t j = k + 1u; j < g_region_windows.size(); ++j) {
                const RegionWindow& top = g_region_windows[j];
                covered = covered || (top.cpu == w.cpu &&
                                      addr - top.base < top.size);
            }
            if (!covered) region_map_write(w, o);
        }
    }
}

void region_map_refresh() {
    // The mixer's thread reads the table (bus_arm7_ram_peek32).
    const NdsSpuPause mixer_paused;
    for (const RegionWindow& w : g_region_windows) {
        std::fill_n(&g_region_rd[w.cpu][w.base >> kReadShift],
                    w.size >> kReadShift, nullptr);
        std::fill_n(&g_region_wr[w.cpu][w.base >> kExecPageShift],
                    w.size >> kExecPageShift, nullptr);
    }
    g_region_windows.clear();
    const auto add = [](uint32_t cpu, uint32_t base, uint32_t size,
                        const NdsBusFastWin& win, CodeTrack* track) {
        // Whole read pages only; what is left out takes the slow path.
        size &= ~((1u << kReadShift) - 1u);
        if (!win.data || !size || (base & ((1u << kReadShift) - 1u))) return;
        g_region_windows.push_back(
            {cpu, base, size, win.data, win.mask, track,
             track ? static_cast<uint32_t>(win.code_gen - track->gen.data())
                   : 0u});
    };
    for (uint32_t cpu = 0; cpu < 2u; ++cpu) {
        add(cpu, 0x02000000u, 0x01000000u, g_busf_main, &g_code_main);
        const NdsBusFastWin& lo = g_busf_wram_lo[cpu];
        add(cpu, 0x03000000u, 0x00800000u, lo,
            lo.data == g_arm7_wram.data() ? &g_code_arm7_wram : &g_code_shared);
        add(cpu, 0x03800000u, 0x00800000u, g_busf_wram_hi[cpu],
            &g_code_arm7_wram);
    }
    if (!g_title_ram.empty()) {
        const NdsBusFastWin win{g_title_ram.data(), nullptr, nullptr,
                                0xFFFFFFFFu, nullptr, nullptr};
        add(0u, g_title_ram_base, static_cast<uint32_t>(g_title_ram.size()),
            win, nullptr);
    }
    add(0u, g_busf_dtcm_base, g_busf_dtcm_limit, g_busf_dtcm, nullptr);
    add(0u, 0u, g_busf_itcm_limit, g_busf_itcm, &g_code_itcm);
    for (const RegionWindow& w : g_region_windows) {
        for (uint32_t o = 0; o < w.size; o += 1u << kReadShift)
            g_region_rd[w.cpu][(w.base + o) >> kReadShift] =
                reinterpret_cast<const uint8_t*>(
                    reinterpret_cast<uintptr_t>(w.data + (o & w.mask)) -
                    (w.base + o));
        for (uint32_t o = 0; o < w.size; o += kExecPageSize)
            region_map_write(w, o);
    }
    runtime_region_map_changed();
}

// Outside g_region_windows: a refresh leaves these entries alone.
void host_ram_publish(uint32_t chunk, uint8_t* data) {
    const uint32_t base = kNdsHostRamBase + (chunk << kHostChunkShift);
    uint8_t* const biased = data
        ? reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(data) - base)
        : nullptr;
    for (uint32_t cpu = 0; cpu < 2u; ++cpu) {
        std::fill_n(&g_region_rd[cpu][base >> kReadShift],
                    kHostChunkSize >> kReadShift, biased);
        std::fill_n(&g_region_wr[cpu][base >> kExecPageShift],
                    kHostChunkSize >> kExecPageShift, biased);
    }
}
}  // namespace
#else
static void region_map_refresh() {}
namespace {
void host_ram_publish(uint32_t, uint8_t*) {}
}  // namespace
#endif

void bus_fast_refresh() {
    ++g_busf_mapping_generation;
    g_memt_itcm_limit = g_cp15.itcm_enable ? g_cp15.itcm_size : 0u;
    g_memt_dtcm_base = g_cp15.dtcm_base;
    g_memt_dtcm_size = g_cp15.dtcm_enable ? g_cp15.dtcm_size : 0u;
    if (g_main_ram.empty()) {
        // Boot ordering: cp15_reset can run before bus_init has allocated
        // the backings. Leave every window disabled; bus_init's own
        // refresh (after allocation) publishes the real map.
        g_busf_main = {};
        g_busf_wram_lo[0] = g_busf_wram_lo[1] = {};
        g_busf_wram_hi[0] = g_busf_wram_hi[1] = {};
        g_busf_itcm = {};
        g_busf_dtcm = {};
        g_busf_itcm_limit = g_busf_dtcm_base = g_busf_dtcm_limit = 0u;
        return;
    }
    static_assert(4u * 1024u * 1024u / kExecPageSize <= kCodeMaskPages);
    // The Dynarmic ARM9 build observes every store through
    // publish_code_write (nds_arm9_native_note_write_pages), so its main
    // window keeps publishing all of them.
#if defined(NDS_ARM9_DYNARMIC)
    const uint64_t* const main_code_mask = g_code_mask_all;
    const uint64_t* const itcm_code_mask = g_code_mask_all;
    const uint64_t* const dtcm_code_mask = g_code_mask_all;
    const uint64_t* const arm7_wram_code_mask = g_code_mask_all;
#else
    const uint64_t* const main_code_mask = g_code_main.mask.data();
    const uint64_t* const itcm_code_mask = g_code_itcm.mask.data();
    const uint64_t* const dtcm_code_mask = g_dtcm_code_mask.data();
    const uint64_t* const arm7_wram_code_mask = g_code_arm7_wram.mask.data();
#endif
    // A snapshot holds a code-generation cell resolved under the mapping
    // being replaced here; make every one of them stale.
    bus_code_store_all();
    g_busf_main = {g_main_ram.data(), g_main_ram_written.data(),
                   g_main_ram_generation.data(), 0x003FFFFFu,
                   main_code_mask, g_code_main.gen.data()};
    // 0x03800000..0x03FFFFFF: resolve() serves the ARM7 WRAM backing for
    // BOTH CPUs (no arm9 branch there) — mirror that, not hardware lore.
    g_busf_wram_hi[0] = g_busf_wram_hi[1] =
        {g_arm7_wram.data(), g_arm7_wram_written.data(),
         g_arm7_wram_generation.data(), 0x0000FFFFu, arm7_wram_code_mask,
         g_code_arm7_wram.gen.data()};
    // 0x03000000..0x037FFFFF per WRAMCNT, exactly resolve()'s split. The
    // 0x4000 window base is 4-KiB-page aligned, so the provenance arrays
    // can be offset the same way (page index stays region-consistent).
    const uint32_t mode = nds_wramcnt() & 3u;
    const auto shared_win = [&](uint32_t base, uint32_t mask) {
        const uint32_t page = base >> kExecPageShift;
#if defined(NDS_REGIONS)
        const uint64_t* const code_mask = g_code_shared.mask.data() + page;
        uint32_t* const code_gen = g_code_shared.gen.data() + page;
#else
        const uint64_t* const code_mask = g_code_mask_all;
        uint32_t* const code_gen = nullptr;
#endif
        return NdsBusFastWin{g_shared_wram.data() + base,
                             g_shared_wram_written.data() + base,
                             g_shared_wram_generation.data() + page,
                             mask, code_mask, code_gen};
    };
    switch (mode) {
        case 0:
            g_busf_wram_lo[NDS_ARM9] = shared_win(0u, 0x7FFFu);
            g_busf_wram_lo[NDS_ARM7] =
                {g_arm7_wram.data(), g_arm7_wram_written.data(),
                 g_arm7_wram_generation.data(), 0x0000FFFFu, arm7_wram_code_mask,
         g_code_arm7_wram.gen.data()};
            break;
        case 1:
            g_busf_wram_lo[NDS_ARM9] = shared_win(0x4000u, 0x3FFFu);
            g_busf_wram_lo[NDS_ARM7] = shared_win(0u, 0x3FFFu);
            break;
        case 2:
            g_busf_wram_lo[NDS_ARM9] = shared_win(0u, 0x3FFFu);
            g_busf_wram_lo[NDS_ARM7] = shared_win(0x4000u, 0x3FFFu);
            break;
        default:  // mode 3: whole shared block to the ARM7; ARM9 unmapped
            g_busf_wram_lo[NDS_ARM9] = {};
            g_busf_wram_lo[NDS_ARM7] = shared_win(0u, 0x7FFFu);
            break;
    }
    // ARM9 TCM, exactly resolve()'s conditions: ITCM responds across its
    // virtual span below main RAM (32 KiB backing mirrored); DTCM is a
    // NON-mirrored window — only the first 16 KiB of its virtual span is
    // backed, the rest falls through (to the slow path here).
    g_busf_itcm = {g_itcm.data(), g_itcm_written.data(),
                   g_itcm_generation.data(), 0x00007FFFu, itcm_code_mask,
                   g_code_itcm.gen.data()};
    g_busf_dtcm = {g_dtcm.data(), g_dtcm_written.data(),
                   g_dtcm_generation.data(), 0x00003FFFu, dtcm_code_mask,
                   nullptr};
    g_busf_itcm_limit =
        (g_cp15.itcm_enable && g_cp15.itcm_size)
            ? std::min<uint32_t>(g_cp15.itcm_size, 0x02000000u)
            : 0u;
    g_busf_dtcm_base = g_cp15.dtcm_base;
    g_busf_dtcm_limit =
        (g_cp15.dtcm_enable && g_cp15.dtcm_size)
            ? std::min<uint32_t>(g_cp15.dtcm_size,
                                 static_cast<uint32_t>(g_dtcm.size()))
            : 0u;
    region_map_refresh();
}

void bus_load_arm9_bios(const uint8_t* p, uint32_t n) {
    if (n > g_arm9_bios.size()) n = static_cast<uint32_t>(g_arm9_bios.size());
    std::memcpy(g_arm9_bios.data(), p, n);
}

void bus_load_arm7_bios(const uint8_t* p, uint32_t n) {
    if (n > g_arm7_bios.size()) n = static_cast<uint32_t>(g_arm7_bios.size());
    std::memcpy(g_arm7_bios.data(), p, n);
}

void bus_dump_access_ring(uint32_t max_entries) {
    uint32_t count = (g_ring_seq < kRingSize) ? static_cast<uint32_t>(g_ring_seq)
                                              : kRingSize;
    if (max_entries < count) count = max_entries;
    std::fprintf(stderr, "[bus] last %u access(es):\n", count);
    uint32_t start = (g_ring_w + kRingSize - count) % kRingSize;
    for (uint32_t i = 0; i < count; ++i) {
        const BusEvent& e = g_ring[(start + i) % kRingSize];
        std::fprintf(stderr, "  #%llu ARM%c %s%u 0x%08X = 0x%08X\n",
                     static_cast<unsigned long long>(e.seq),
                     e.cpu == 0 ? '9' : '7', e.write ? "W" : "R",
                     e.width, e.addr, e.value);
    }
}

bool bus_get_region(const char* name, BusRegion* out) {
    if (!name || !out) return false;
    if (std::strcmp(name, "mainram") == 0) {
        *out = {g_main_ram.data(), static_cast<uint32_t>(g_main_ram.size())};
        return true;
    }
    if (std::strcmp(name, "wram7") == 0) {
        *out = {g_arm7_wram.data(), static_cast<uint32_t>(g_arm7_wram.size())};
        return true;
    }
    if (std::strcmp(name, "wramshared") == 0) {
        *out = {g_shared_wram.data(), static_cast<uint32_t>(g_shared_wram.size())};
        return true;
    }
    if (std::strcmp(name, "itcm") == 0) {
        *out = {g_itcm.data(), static_cast<uint32_t>(g_itcm.size())};
        return true;
    }
    if (std::strcmp(name, "dtcm") == 0) {
        *out = {g_dtcm.data(), static_cast<uint32_t>(g_dtcm.size())};
        return true;
    }
    const uint8_t* ptr = nullptr;
    uint32_t len = 0;
    if (nds_video_get_region(name, &ptr, &len)) {
        *out = {ptr, len};
        return true;
    }
    return false;
}

bool bus_savestate_export(NdsBusMemorySnapshot* out) {
    if (!out) return false;
    out->main_ram = g_main_ram;
    out->itcm = g_itcm;
    out->dtcm = g_dtcm;
    out->shared_wram = g_shared_wram;
    out->arm7_wram = g_arm7_wram;
    out->arm9_bios = g_arm9_bios;
    out->arm7_bios = g_arm7_bios;
    out->main_ram_written = g_main_ram_written;
    out->itcm_written = g_itcm_written;
    out->dtcm_written = g_dtcm_written;
    out->shared_wram_written = g_shared_wram_written;
    out->arm7_wram_written = g_arm7_wram_written;
    out->main_ram_generation = g_main_ram_generation;
    out->itcm_generation = g_itcm_generation;
    out->dtcm_generation = g_dtcm_generation;
    out->shared_wram_generation = g_shared_wram_generation;
    out->arm7_wram_generation = g_arm7_wram_generation;
    out->title_ram_base = g_title_ram_base;
    out->title_ram = g_title_ram;
    out->host_ram_size = g_host_ram_size;
    out->host_ram_pages.clear();
    out->host_ram.clear();
    for (uint32_t i = 0; i < g_host_ram_size >> kHostChunkShift; ++i) {
        const uint8_t* const chunk = g_host_ram[i];
        for (uint32_t o = 0; chunk && o < kHostChunkSize; o += kExecPageSize) {
            const uint8_t* const page = chunk + o;
            if (page[0] == 0u && std::memcmp(page, page + 1, kExecPageSize - 1u) == 0)
                continue;
            out->host_ram_pages.push_back(((i << kHostChunkShift) + o) >> kExecPageShift);
            out->host_ram.insert(out->host_ram.end(), page, page + kExecPageSize);
        }
    }
    return true;
}

bool bus_savestate_import(const NdsBusMemorySnapshot& in, std::string* error) {
#if defined(NDS_ARM9_DYNARMIC)
    // Cached generation pointers must die before backing vectors are replaced.
    nds_arm9_native_clear();
#endif
    auto fail = [&](const char* message) {
        if (error) *error = message;
        return false;
    };
    if (!in.title_ram.empty() &&
        (in.title_ram_base < 0x08000000u ||
         in.title_ram_base > 0x0A000000u - in.title_ram.size()))
        return fail("savestate title RAM out of range");
    if (in.host_ram_size > kNdsHostRamMax ||
        (in.host_ram_size & (kHostChunkSize - 1u)) != 0u ||
        in.host_ram.size() != in.host_ram_pages.size() * size_t{kExecPageSize})
        return fail("savestate host RAM size mismatch");
    for (const uint32_t page : in.host_ram_pages)
        if (page >= in.host_ram_size >> kExecPageShift)
            return fail("savestate host RAM out of range");
    if (in.main_ram.size() != 4u * 1024u * 1024u ||
        in.itcm.size() != 32u * 1024u ||
        in.dtcm.size() != 16u * 1024u ||
        in.shared_wram.size() != 32u * 1024u ||
        in.arm7_wram.size() != 64u * 1024u ||
        in.arm9_bios.size() != 4u * 1024u ||
        in.arm7_bios.size() != 16u * 1024u)
        return fail("savestate memory backing size mismatch");
    if (in.main_ram_written.size() != in.main_ram.size() ||
        in.itcm_written.size() != in.itcm.size() ||
        in.dtcm_written.size() != in.dtcm.size() ||
        in.shared_wram_written.size() != in.shared_wram.size() ||
        in.arm7_wram_written.size() != in.arm7_wram.size())
        return fail("savestate memory provenance size mismatch");
    if (in.main_ram_generation.size() != in.main_ram.size() / kExecPageSize ||
        in.itcm_generation.size() != in.itcm.size() / kExecPageSize ||
        in.dtcm_generation.size() != in.dtcm.size() / kExecPageSize ||
        in.shared_wram_generation.size() !=
            in.shared_wram.size() / kExecPageSize ||
        in.arm7_wram_generation.size() !=
            in.arm7_wram.size() / kExecPageSize)
        return fail("savestate memory generation size mismatch");

    g_main_ram = in.main_ram;
    g_itcm = in.itcm;
    g_dtcm = in.dtcm;
    g_shared_wram = in.shared_wram;
    g_arm7_wram = in.arm7_wram;
    g_arm9_bios = in.arm9_bios;
    g_arm7_bios = in.arm7_bios;
    g_main_ram_written = in.main_ram_written;
    g_itcm_written = in.itcm_written;
    g_dtcm_written = in.dtcm_written;
    g_shared_wram_written = in.shared_wram_written;
    g_arm7_wram_written = in.arm7_wram_written;
    g_main_ram_generation = in.main_ram_generation;
    g_itcm_generation = in.itcm_generation;
    g_dtcm_generation = in.dtcm_generation;
    g_shared_wram_generation = in.shared_wram_generation;
    g_arm7_wram_generation = in.arm7_wram_generation;
    // A state without title RAM is one taken before the title mapped it:
    // nothing in it points there, so the block keeps its mapping, emptied.
    if (!in.title_ram.empty()) {
        g_title_ram = in.title_ram;
        g_title_ram_base = in.title_ram_base;
    } else {
        std::fill(g_title_ram.begin(), g_title_ram.end(), uint8_t{0});
    }
    // The same for host RAM. The game counts on the size it was told, so the
    // state's stands, whatever this host has.
    host_ram_resize(in.host_ram_size ? in.host_ram_size : g_host_ram_size.load());
    for (size_t i = 0; i < in.host_ram_pages.size(); ++i) {
        const uint32_t o = in.host_ram_pages[i] << kExecPageShift;
        uint8_t* const chunk = host_ram_chunk(o >> kHostChunkShift);
        if (!chunk) return fail("no memory for the savestate's host RAM");
        std::memcpy(chunk + (o & (kHostChunkSize - 1u)),
                    in.host_ram.data() + i * kExecPageSize, kExecPageSize);
    }
    reset_arm9_code_timing();
    bus_fast_refresh();
    runtime_note_code_write();
    return true;
}

// True for writable regions that can hold guest-copied executable code â€”
// the Tier-3 dirty-RAM interpreter runs from these. Branches on the active
// CPU for ARM9 ITCM (mirrored across its virtual span). Keeps the
// memory-map authority in the bus so Tier-3 can't drift from resolve().
bool bus_addr_is_writable_ram(uint32_t addr) {
    uint8_t* ptr = resolve(addr, 1u);
    uint32_t offset = 0;
    if (ptr && generation_for_ptr(ptr, &offset) != nullptr) return true;
    return nds_vram_exec_writable(g_nds_active == NDS_ARM7 ? 7 : 9, addr);
}

bool bus_addr_has_write_provenance(uint32_t addr) {
    return bus_range_has_write_provenance(addr, 1u);
}

bool bus_range_has_write_provenance(uint32_t addr, uint32_t size) {
    if (size == 0u) return false;
#if defined(NDS_REGIONS)
    // Region code stores to RAM without marking it. Whether bytes may run is
    // the live-byte validation's to say.
    if (resolve(addr, 1u) && resolve(addr + size - 1u, 1u) &&
        bus_addr_is_writable_ram(addr))
        return true;
#endif
    uint32_t offset = 0u;
    while (offset < size) {
        const uint32_t at = addr + offset;
        const uint32_t page_left =
            kExecPageSize - (at & (kExecPageSize - 1u));
        const uint32_t chunk = std::min(size - offset, page_left);
        uint8_t* live = resolve(at, chunk);
        if (!live && nds_vram_range_has_write_provenance(
                         g_nds_active == NDS_ARM7 ? 7 : 9, at, chunk)) {
            offset += chunk;
            continue;
        }
        uint32_t written_offset = 0u;
        std::vector<uint8_t>* written =
            live ? written_for_ptr(live, &written_offset) : nullptr;
        // "Every flag byte nonzero" == "no zero byte in the span". memchr is
        // SIMD in libc; the per-byte std::all_of this replaces was the top
        // host hotspot (up to 40% of the ARM9 thread) while DQ9 streams
        // overlay data and re-validates large static candidate ranges.
        if (!written || written_offset + chunk > written->size() ||
            std::memchr(written->data() + written_offset, 0, chunk) != nullptr)
            return false;
        offset += chunk;
    }
    return true;
}

void bus_code_watch_page(uint32_t addr) {
    uint8_t* const ptr = resolve(addr, 1u);
    if (!ptr) return;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    auto watch = [&](const std::vector<uint8_t>& bytes,
                     std::vector<uint64_t>& mask) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(bytes.data());
        if (p < base || p >= base + bytes.size()) return false;
        const size_t page = (p - base) >> kExecPageShift;
        if (page < mask.size()) mask[page] = ~0ull;
        return true;
    };
    if (watch(g_dtcm, g_dtcm_code_mask)) return;
    for (CodeTrack* t : g_code_tracks) {
        if (watch(*t->bytes, t->mask)) {
            watch(*t->bytes, t->pinned);
            region_sync_page(t, static_cast<uint32_t>(
                (ptr - t->bytes->data()) >> kExecPageShift));
            return;
        }
    }
}

BusDmaScope::BusDmaScope(int) {
    // Any channel: the bus view follows g_nds_active, and no DMA master may
    // see the ARM9's core-local TCMs whichever CPU's turn it runs on.
    active = true;
    itcm_limit = g_busf_itcm_limit;
    dtcm_limit = g_busf_dtcm_limit;
    g_busf_itcm_limit = 0u;
    g_busf_dtcm_limit = 0u;
    g_bus_dma_master = true;
}

BusDmaScope::~BusDmaScope() {
    if (!active) return;
    g_bus_dma_master = false;
    g_busf_itcm_limit = itcm_limit;
    g_busf_dtcm_limit = dtcm_limit;
}

const uint32_t* bus_main_page_generation_cell(uint32_t addr) {
    uint32_t off = 0u;
    const NdsBusFastWin* w = nds_busf_classify(addr, &off);
    if (!w || !w->data || !w->gen || !w->code_gen) return nullptr;
    return w->gen + (off >> kExecPageShift);
}

uint32_t bus_exec_page_generation(uint32_t addr) {
    // Fast path over the published fast-map windows (beads-yjp.70 phase 2 B).
    // The dispatch guard calls this once per validated page on every bank
    // entry, and the slow route is a full resolve() region decode followed by
    // generation_for_ptr()'s linear scan over five backings comparing raw
    // pointers. A window carries the SAME parallel generation vector at the
    // SAME page index (bus_fast_refresh publishes it from the same
    // g_*_generation vector, offset the same way), and window acceptance is a
    // subset of resolve()'s, so this returns the identical value or defers.
    {
        uint32_t off = 0u;
        const NdsBusFastWin* w = nds_busf_classify(addr, &off);
        if (w && w->data && w->gen) return w->gen[off >> kExecPageShift];
    }
    uint8_t* ptr = resolve(addr, 1u);
    if (ptr) return page_generation_for_ptr(ptr);
    return nds_vram_exec_page_generation(
        g_nds_active == NDS_ARM7 ? 7 : 9, addr);
}

// Bulk read of live guest bytes for diagnostics, resolving once per aligned
// page instead of per byte. The coverage capture used to pull its 4 KiB pages
// through bus_debug_read8 one byte at a time -- 4096 calls, each swapping the
// active CPU and re-resolving the address -- which the owner saw in play as a
// visible hitch the first time new content ran (registering a save file runs
// fresh flash code, so a burst of never-seen pages all paid it at once).
bool bus_debug_copy(int cpu, uint32_t addr, uint8_t* dst, uint32_t size) {
    if (!dst || size == 0u) return false;
    const NdsCpu old = g_nds_active;
    g_nds_active = (cpu == 7) ? NDS_ARM7 : NDS_ARM9;
    bool complete = true;
    uint32_t offset = 0u;
    while (offset < size) {
        const uint32_t at = addr + offset;
        const uint32_t page_left = kExecPageSize - (at & (kExecPageSize - 1u));
        const uint32_t chunk = std::min(size - offset, page_left);
        if (const uint8_t* live = resolve(at, chunk)) {
            std::memcpy(dst + offset, live, chunk);
        } else {
            // Not plain RAM (VRAM window, I/O, unmapped). Fall back per byte so
            // the caller still gets the guest's view rather than stale bytes.
            for (uint32_t i = 0; i < chunk; ++i)
                dst[offset + i] = bus_debug_read8(cpu, at + i);
            complete = false;
        }
        offset += chunk;
    }
    g_nds_active = old;
    return complete;
}

bool bus_live_bytes_equal(uint32_t addr, const uint8_t* expected,
                          uint32_t size) {
    if (!expected || size == 0u) return false;
    uint32_t offset = 0u;
    while (offset < size) {
        // Every writable executable backing is page-aligned and page-sized.
        // Staying within a 4 KiB virtual page also avoids crossing an ITCM or
        // RAM mirror boundary in a single resolve() call.
        const uint32_t at = addr + offset;
        const uint32_t page_left = kExecPageSize - (at & (kExecPageSize - 1u));
        const uint32_t chunk = std::min(size - offset, page_left);
        uint8_t* live = resolve(at, chunk);
        if (live) {
            if (std::memcmp(live, expected + offset, chunk) != 0)
                return false;
        } else if (!nds_vram_live_bytes_equal(
                       g_nds_active == NDS_ARM7 ? 7 : 9, at,
                       expected + offset, chunk)) {
            return false;
        }
        offset += chunk;
    }
    return true;
}

BusExecProvenance bus_debug_exec_provenance(int cpu, uint32_t addr) {
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    BusExecProvenance result{};
    result.writable = bus_addr_is_writable_ram(addr);
    result.generation = bus_exec_page_generation(addr);
    result.written = result.generation != 0u;
    g_nds_active = old;
    return result;
}

uint8_t bus_debug_read8(int cpu, uint32_t addr) {
    NdsCpu old = g_nds_active;
    g_nds_active = (cpu == 7) ? NDS_ARM7 : NDS_ARM9;
    uint8_t v = 0;
    if (uint8_t* p = resolve(addr, 1)) v = *p;
    else if (nds_video_address(addr))
        v = static_cast<uint8_t>(nds_video_read(cpu == 7 ? 7 : 9, addr, 1));
    else if (nds_wifi_address(cpu, addr))
        v = static_cast<uint8_t>(nds_wifi_read(addr, 1, (nds_powercontrol7() & 2u) != 0u));
    else if (is_io(addr)) v = static_cast<uint8_t>(io_read(addr, 1));
    g_nds_active = old;
    return v;
}

uint32_t bus_debug_watch_copy(BusWatchEvent* out, uint32_t max_entries) {
    if (!out || max_entries == 0) return 0;
    uint32_t count = g_watch_count;
    if (count > max_entries) count = max_entries;
    uint32_t start = (g_watch_w + kWatchSize - count) % kWatchSize;
    for (uint32_t i = 0; i < count; ++i)
        out[i] = g_watch[(start + i) % kWatchSize];
    return count;
}

// â”€â”€ C ABI: the generated banks call these â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

extern "C" uint32_t bus_read_u32_slow(uint32_t addr) {
    // Guest memory SLOW path: the inline B3 window in runtime_arm.h missed
    // (or deep trace forced it here). Independently gated, NOT on the
    // scheduler round sampler -- these fire thousands of times inside one
    // round, so riding that gate would time every one of them on a sampled
    // round and inflate the round total. A non-additive breakdown of
    // NDS_EMU_EXEC_*, exactly as cache_ns is of class_ns.
    NdsEmuBusRegion emu_bus(addr);
    uint32_t v;
    if (uint8_t* p = resolve(addr, 4)) { std::memcpy(&v, p, 4); }
    else if (nds_video_address(addr)) v = nds_video_read(g_nds_active == NDS_ARM7 ? 7 : 9, addr, 4);
    else if (gba_slot_read(addr, 4, &v)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        v = nds_wifi_read(addr, 4, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) v = io_read(addr, 4);
    else { unmapped(addr, false, 4, 0); v = 0; }
    ring_push(0, 4, addr, v);
    return v;
}

extern "C" uint16_t bus_read_u16_slow(uint32_t addr) {
    NdsEmuBusRegion emu_bus(addr);
    uint16_t v;
    if (uint8_t* p = resolve(addr, 2)) { std::memcpy(&v, p, 2); }
    else { uint32_t x; if (nds_video_address(addr)) v = static_cast<uint16_t>(nds_video_read(g_nds_active == NDS_ARM7 ? 7 : 9, addr, 2));
    else if (gba_slot_read(addr, 2, &x)) v = static_cast<uint16_t>(x);
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        v = static_cast<uint16_t>(nds_wifi_read(addr, 2, (nds_powercontrol7() & 2u) != 0u));
    else if (is_io(addr)) v = static_cast<uint16_t>(io_read(addr, 2));
    else { unmapped(addr, false, 2, 0); v = 0; } }
    ring_push(0, 2, addr, v);
    return v;
}

extern "C" uint8_t bus_read_u8_slow(uint32_t addr) {
    NdsEmuBusRegion emu_bus(addr);
    uint8_t v;
    if (uint8_t* p = resolve(addr, 1)) { v = *p; }
    else { uint32_t x; if (nds_video_address(addr)) v = static_cast<uint8_t>(nds_video_read(g_nds_active == NDS_ARM7 ? 7 : 9, addr, 1));
    else if (gba_slot_read(addr, 1, &x)) v = static_cast<uint8_t>(x);
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        v = static_cast<uint8_t>(nds_wifi_read(addr, 1, (nds_powercontrol7() & 2u) != 0u));
    else if (is_io(addr)) v = static_cast<uint8_t>(io_read(addr, 1));
    else { unmapped(addr, false, 1, 0); v = 0; } }
    ring_push(0, 1, addr, v);
    return v;
}

extern "C" void bus_write_u32_slow(uint32_t addr, uint32_t val) {
    NdsEmuBusRegion emu_bus(addr);
    ring_push(1, 4, addr, val);
    if (uint8_t* p = resolve(addr, 4)) {
        if (addr + 4u > 0x027E0000u && addr < 0x027E0040u) {
            uint32_t old_value;
            std::memcpy(&old_value, p, 4);
            runtime_note_live_write(addr, 4u, old_value, val);
        }
        std::memcpy(p, &val, 4);
        note_ram_write(p, 4u);
    }
    else if (nds_video_address(addr)) nds_video_write(g_nds_active == NDS_ARM7 ? 7 : 9, addr, val, 4);
    else if (gba_slot_write(addr)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        nds_wifi_write(addr, val, 4, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) io_write(addr, val, 4);
    else unmapped(addr, true, 4, val);
}

extern "C" void bus_write_u16_slow(uint32_t addr, uint16_t val) {
    NdsEmuBusRegion emu_bus(addr);
    ring_push(1, 2, addr, val);
    if (uint8_t* p = resolve(addr, 2)) {
        if (addr + 2u > 0x027E0000u && addr < 0x027E0040u) {
            uint16_t old_value;
            std::memcpy(&old_value, p, 2);
            runtime_note_live_write(addr, 2u, old_value, val);
        }
        std::memcpy(p, &val, 2);
        note_ram_write(p, 2u);
    }
    else if (nds_video_address(addr)) nds_video_write(g_nds_active == NDS_ARM7 ? 7 : 9, addr, val, 2);
    else if (gba_slot_write(addr)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        nds_wifi_write(addr, val, 2, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) io_write(addr, val, 2);
    else unmapped(addr, true, 2, val);
}

extern "C" void bus_write_u8_slow(uint32_t addr, uint8_t val) {
    NdsEmuBusRegion emu_bus(addr);
    ring_push(1, 1, addr, val);
    if (uint8_t* p = resolve(addr, 1)) {
        if (addr >= 0x027E0000u && addr < 0x027E0040u)
            runtime_note_live_write(addr, 1u, *p, val);
        *p = val;
        note_ram_write(p, 1u);
    }
    else if (nds_video_address(addr)) nds_video_write(g_nds_active == NDS_ARM7 ? 7 : 9, addr, val, 1);
    else if (gba_slot_write(addr)) {}
    else if (nds_wifi_address(g_nds_active == NDS_ARM7 ? 7 : 9, addr))
        nds_wifi_write(addr, val, 1, (nds_powercontrol7() & 2u) != 0u);
    else if (is_io(addr)) io_write(addr, val, 1);
    else unmapped(addr, true, 1, val);
}

bool bus_arm7_ram_peek32(uint32_t addr, uint32_t* value) {
#if defined(NDS_REGIONS)
    addr &= ~3u;
    if (addr - 0x02000000u >= 0x02000000u) return false;
    const uint8_t* const page = g_region_rd[NDS_ARM7][addr >> 14u];
    if (!page) return false;
    std::memcpy(value, reinterpret_cast<const uint8_t*>(
                           reinterpret_cast<uintptr_t>(page) + addr), 4);
    return true;
#else
    (void)addr;
    (void)value;
    return false;
#endif
}

uint32_t bus_device_read32(int cpu, uint32_t addr) {
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    const uint32_t value = bus_read_u32(addr);
    g_nds_active = old;
    return value;
}

void bus_device_write32(int cpu, uint32_t addr, uint32_t value) {
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    bus_write_u32(addr, value);
    g_nds_active = old;
}

void bus_device_write16(int cpu, uint32_t addr, uint16_t value) {
    const NdsCpu old = g_nds_active;
    g_nds_active = cpu == 7 ? NDS_ARM7 : NDS_ARM9;
    bus_write_u16(addr, value);
    g_nds_active = old;
}

void bus_patch_arm9_bios(uint32_t offset, const uint8_t* p, uint32_t n) {
    if (uint64_t{offset} + n > g_arm9_bios.size()) return;
    std::memcpy(g_arm9_bios.data() + offset, p, n);
}

// ARM7 (ARMv4T) region N/S bus timings, ported from melonDS's effective model
// (NDS::InitTimings / NDS::SetARM7RegionTimings â€” third_party/melonDS/src/NDS.cpp).
// Unlike the uncached ARM9, the ARM7 has NO +3 nonseq CPU penalty and (mostly)
// no 32-bit-bus splitting: BIOS, shared+ARM7 WRAM and I/O are true 32-bit-bus
// regions with N=S=1 ("fast", matches the recompiler's static ARMv4T cost table,
// which was tuned against a uniform-speed GBA-style bus). Only main RAM (16-bit
// bus, N16=8/S16=1) and VRAM (16-bit bus, N16=S16=1 but N32/S32 split) diverge
// from "fast". `n16`/`s16` are the raw bus timings; `bus16` selects the 16-bit
// N32/S32-splitting rule (melonDS: N32=N16+S16, S32=S16+S16) vs the 32-bit
// rule (N32=N16, S32=S16).
struct Arm7Region { uint32_t n16, s16; uint8_t bus_width; };
inline Arm7Region arm7_region(uint32_t addr) {
    if (addr >= 0x02000000u && addr < 0x03000000u)
        return {8u, 1u, 16u};                              // main RAM, 16-bit bus
    if (addr >= 0x06000000u && addr < 0x07000000u)
        return {1u, 1u, 16u};                              // VRAM (ARM7 slot), 16-bit bus
    if (addr >= 0x04800000u && addr < 0x04810000u) {
        // Powered-off Wi-Fi is a fast 32-bit void region. Powered on, its two
        // 32 KiB halves are independent 16-bit buses configured by
        // WIFIWAITCNT (melonDS NDS::UpdateWifiTimings).
        if (!(nds_powercontrol7() & 0x0002u)) return {1u, 1u, 32u};
        static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
        const uint16_t wait = nds_wifiwaitcnt();
        if (addr < 0x04808000u)
            return {n[wait & 3u], (wait & 0x0004u) ? 4u : 6u, 16u};
        return {n[(wait >> 3u) & 3u], (wait & 0x0020u) ? 4u : 10u, 16u};
    }
    if (addr >= 0x08000000u && addr < 0x0A000000u) {
        // GBA ROM timings apply only while ARM7 owns the slot (EXMEMCNT.7).
        const uint16_t ex = nds_exmemcnt(1);
        if (!(ex & 0x0080u)) return {1u, 1u, 32u};
        static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
        return {n[(ex >> 2u) & 3u], (ex & 0x10u) ? 4u : 6u, 16u};
    }
    if (addr >= 0x0A000000u && addr < 0x0B000000u) {
        const uint16_t ex = nds_exmemcnt(1);
        if (!(ex & 0x0080u)) return {1u, 1u, 32u};
        static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
        return {n[ex & 3u], n[ex & 3u], 8u};
    }
    return {1u, 1u, 32u};                                  // BIOS / WRAM / IO / void
}

inline uint32_t arm7_n32(const Arm7Region& r) {
    return r.bus_width == 32u ? r.n16
         : r.bus_width == 16u ? r.n16 + r.s16
                              : r.n16 + 3u * r.s16;
}
inline uint32_t arm7_s32(const Arm7Region& r) {
    return r.bus_width == 32u ? r.s16
         : r.bus_width == 16u ? 2u * r.s16
                              : 4u * r.s16;
}

enum class Arm9CodeTiming : uint8_t { Itcm, Cached, MainRam, Other };
struct Arm9CodeTimingCache {
    uint32_t page = 0xFFFFFFFFu;
    uint32_t cp15_generation = 0u;
    Arm9CodeTiming timing = Arm9CodeTiming::Other;
};
Arm9CodeTimingCache g_arm9_code_timing{};
Arm9CodeTiming g_arm9_region_code_timing = Arm9CodeTiming::Other;
bool g_arm9_region_code_timing_valid = false;

// ── Published ARM9 code-fetch class (beads-yjp.70 phase 2A) ────────────
// Generated code selects its per-instruction numC from a codegen-time
// packed constant using these three words instead of calling
// runtime_code_cycles() — see NDS_ARM9_CODE_K / nds_code_numc in
// recompiler/armv4t/runtime_arm.h for the contract. They are published
// wherever the latched class is (re)established, and invalidated by
// setting g_arm9_code_pub_gen to a value that cannot match
// g_cp15_timing_generation (which is never 0).
extern "C" {
uint32_t g_arm9_code_pub_gen = 0u;
uint32_t g_arm9_code_class_shift = 0u;
uint32_t g_arm9_itcm_code_limit = 0u;
}

static void arm9_code_fast_publish() {
    g_arm9_itcm_code_limit = g_cp15.itcm_enable ? g_cp15.itcm_size : 0u;
    if (!g_arm9_region_code_timing_valid) {
        g_arm9_code_pub_gen = 0u;
        runtime_clear_fast_limit();   // see nds_code_numc_entered
        return;
    }
    // The latched region class is only ever Cached/MainRam/Other (ITCM is
    // decided per-address against g_arm9_itcm_code_limit), but byte 0 of
    // the packed table carries the ITCM cost anyway, so even a class-0
    // shift would select the right value.
    g_arm9_code_class_shift =
        8u * static_cast<uint32_t>(g_arm9_region_code_timing);
    g_arm9_code_pub_gen = g_cp15_timing_generation;
}

// Dropping the publication also drops the fast limit: code entered below
// the limit uses nds_code_numc_entered, which relies on the publication
// being current (runtime_arm.h).
extern "C" void arm9_code_fast_invalidate(void) {
    g_arm9_code_pub_gen = 0u;
    runtime_clear_fast_limit();
}

static void reset_arm9_code_timing() {
    g_arm9_code_timing = {};
    g_arm9_region_code_timing = Arm9CodeTiming::Other;
    g_arm9_region_code_timing_valid = false;
    g_arm9_code_pub_gen = 0u;
    runtime_clear_fast_limit();   // see nds_code_numc_entered
}

Arm9CodeTiming arm9_code_timing(uint32_t addr) {
    const uint32_t page = addr & ~0xFFFu;
    if (g_arm9_code_timing.page == page &&
        g_arm9_code_timing.cp15_generation == g_cp15_timing_generation)
        return g_arm9_code_timing.timing;
    Arm9CodeTiming timing;
    if (cp15_code_cacheable(page))
        timing = Arm9CodeTiming::Cached;
    else if (page >= 0x02000000u && page < 0x03000000u)
        timing = Arm9CodeTiming::MainRam;
    else
        timing = Arm9CodeTiming::Other;
    g_arm9_code_timing = {page, g_cp15_timing_generation, timing};
    return timing;
}

// melonDS snapshots MemTimings[addr>>12][0] into ARMv5::RegionCodeCycles in
// JumpTo(). CP15 writes update MemTimings, but a straight-line prefetch stream
// keeps using that snapshot until the next control transfer refills the
// pipeline. Preserve the same distinction between the live CP15 map above and
// the timing latched for the currently executing code region.
Arm9CodeTiming arm9_current_code_timing(uint32_t addr) {
    // CodeRead32 checks the live ITCM mapping before RegionCodeCycles, so TCM
    // placement/enabling takes effect without waiting for a branch.
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size)
        return Arm9CodeTiming::Itcm;
    if (!g_arm9_region_code_timing_valid) {
        g_arm9_region_code_timing = arm9_code_timing(addr);
        g_arm9_region_code_timing_valid = true;
    }
    return g_arm9_region_code_timing;
}

Arm9CodeTiming arm9_latch_code_timing(uint32_t addr) {
    g_arm9_region_code_timing = arm9_code_timing(addr);
    g_arm9_region_code_timing_valid = true;
    // Every taken branch lands here (arm9_refill_cycles), so republishing the
    // inline code-fetch class costs three stores per control transfer and
    // keeps the emitted fast path live across CP15 writes.
    arm9_code_fast_publish();
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size)
        return Arm9CodeTiming::Itcm;
    return g_arm9_region_code_timing;
}

// ARM9 GBA-slot timings are selected dynamically by EXMEMCNT.  melonDS feeds
// these through SetARM9RegionTimings(), including the ARM946E-S three-cycle
// non-sequential CPU penalty, and then shifts bus timings into the ARM9's 2x
// clock domain in ARMv5::UpdateRegionTimings().  Keep this separate from the
// generic uncached fallback: the slot's waitstate fields can change at runtime
// and the unselected CPU sees a fast 32-bit void region instead.
inline uint32_t arm9_gba_slot_cycles(uint32_t addr, uint32_t width,
                                     bool sequential) {
    // Title RAM is not a slot device: it costs what main RAM does.
    if (addr - g_title_ram_base < g_title_ram.size()) {
        if (sequential) return 4u;
        return width >= 4u ? 18u : 16u;
    }
    const bool arm9_owns = (nds_exmemcnt(0) & 0x0080u) == 0u;
    if (!arm9_owns) {
        // SetARM9RegionTimings(..., region=void, buswidth=32, N=1, S=1).
        return sequential && width >= 4u ? 2u : 8u;
    }

    static constexpr uint8_t n[4] = {10u, 8u, 6u, 18u};
    const uint16_t ex = nds_exmemcnt(0);
    if (addr < 0x0A000000u) {
        const uint32_t n16 = n[(ex >> 2u) & 3u];
        const uint32_t s16 = (ex & 0x0010u) ? 4u : 6u;
        if (sequential && width >= 4u)
            return (2u * s16) << 1u;              // S32, then ARM9 x2
        const uint32_t nonseq = width >= 4u ? n16 + s16 : n16;
        return (nonseq + 3u) << 1u;               // N32/N16 + CPU N, x2
    }

    // melonDS currently passes buswidth=8 to SetARM9RegionTimings(), whose
    // non-16-bit path models the SRAM window as a 32-bit bus: N32=N16 and
    // S32=S16.  Reproduce that effective model exactly.
    const uint32_t ram_n = n[ex & 3u];
    if (sequential && width >= 4u) return ram_n << 1u;
    return (ram_n + 3u) << 1u;
}

// Data-access memory timing (Commit C for the ARM9; Commit D for the ARM7).
// ARM9: returns the RAW region data cost (numD). The code/data overlap
// (melonDS: max(numC+numD-6, max(numC,numD))) is applied ONCE per
// instruction by arm9_cycle_combine, over the SUM of every call this
// instruction makes (e.g. one per register for LDM/STM) â€” never here, so
// this always returns the true per-access cost regardless of how many
// calls a single instruction makes or whether a given call is the
// sequential continuation of an LDM/STM. Cost is in the active CPU's
// cycle units (ARM9 = 2x system). Region costs are a first cut,
// calibrated against the oracle's cyc9-at-equal-retired-index.
//
// ARM7: region-aware per melonDS's ARM7MemTimings (single 8/16-bit accesses are
// always charged at the region's N â€” melonDS's DataRead8/16 always index the
// nonseq slot; only 32-bit LDM/STM continuations use `sequential` for S). For
// "fast" regions (BIOS/WRAM/IO) this reproduces melonDS's LDR/STR/LDM/STM cost
// EXACTLY against the recompiler's static ARMv4T base table (verified by hand:
// e.g. a fast-region LDR is base=2 + data=1 = 3, matching melonDS's
// AddCycles_CDI numC(1)+numD(1)+1 = 3). The one place the static base table
// ordinary instruction costs are additive. Taken branches instead use the
// target-region-dependent arm7_refill_cycles() at the actual transfer site,
// so no data-side calibration discount is needed.
//
// FAST PATH (beads-yjp.70 phase 2 B): this body is now the FALLBACK. The
// common cases — ARM9 ITCM / DTCM / D-cacheable / main RAM / palette+VRAM /
// generic uncached, ARM7 main RAM / VRAM / fast (BIOS,WRAM,IO,void) — are
// reproduced as a handful of inline instructions by runtime_mem_cycles() in
// recompiler/armv4t/runtime_arm.h, over the same TCM mirrors and the same
// page-granular CP15 cacheability bitmap. Anything that depends on live I/O
// register state (the GBA slot's EXMEMCNT waitstates, the Wi-Fi region's
// WIFIWAITCNT), and anything at all while the mem-timing profile build is
// selected, still lands here. Both spellings are ONE model: any change to
// this function must be made in the inline path too, and
// runner/tests/mem_timing_test.cpp sweeps every region boundary to prove
// they agree bit-for-bit.
extern "C" uint32_t runtime_mem_cycles_slow(uint32_t addr, uint32_t width,
                                            uint32_t sequential) {
    g_last_data_addr[g_nds_active == NDS_ARM9 ? 0 : 1] = addr;
    if (g_nds_active != NDS_ARM9) {
        Arm7Region r = arm7_region(addr);
        uint32_t n32 = arm7_n32(r);
        uint32_t s32 = arm7_s32(r);
        // melonDS: single 8/16-bit transfers always cost N (DataRead8/16);
        // only 32-bit transfers (LDR/STR/LDM/STM) see the sequential S rate.
        const uint32_t data =
            (width >= 4u) ? (sequential ? s32 : n32) : r.n16;
#if defined(NDS_PROFILE_MEM_TIMING)
        mem_timing_note(1u, width, sequential,
                        arm7_mem_timing_region(addr), data);
#endif
        return data;
    }
    uint32_t data;
#if defined(NDS_PROFILE_MEM_TIMING)
    MemTimingRegion region = MemTimingRegion::Arm9Other;
#endif
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size) {
        data = 1u;                                          // ITCM
#if defined(NDS_PROFILE_MEM_TIMING)
        region = MemTimingRegion::Arm9Itcm;
#endif
    } else if (g_cp15.dtcm_enable && addr >= g_cp15.dtcm_base &&
               addr - g_cp15.dtcm_base < g_cp15.dtcm_size) {
        data = 1u;                                          // DTCM
#if defined(NDS_PROFILE_MEM_TIMING)
        region = MemTimingRegion::Arm9Dtcm;
#endif
    } else if (cp15_data_cacheable(addr)) {
        data = sequential ? 1u : 3u;                        // averaged D-cache
#if defined(NDS_PROFILE_MEM_TIMING)
        region = MemTimingRegion::Arm9Dcache;
#endif
    } else if (addr >= 0x08000000u && addr < 0x0B000000u) {
        data = arm9_gba_slot_cycles(addr, width, sequential != 0u);
#if defined(NDS_PROFILE_MEM_TIMING)
        region = addr < 0x0A000000u
            ? MemTimingRegion::Arm9GbaRom
            : MemTimingRegion::Arm9GbaSram;
#endif
    } else {
        const bool main_ram = addr >= 0x02000000u && addr < 0x03000000u;
        const bool pal_vram = addr >= 0x05000000u && addr < 0x07000000u;
#if defined(NDS_PROFILE_MEM_TIMING)
        region = main_ram
            ? MemTimingRegion::Arm9MainRam
            : pal_vram ? MemTimingRegion::Arm9PalVram
                       : MemTimingRegion::Arm9Other;
#endif
        if (sequential)
            data = (main_ram || pal_vram) ? 4u : 2u;
        else if (width >= 4u)
            data = main_ram ? 18u : (pal_vram ? 10u : 8u);
        else
            data = main_ram ? 16u : 8u;
    }
#if defined(NDS_PROFILE_MEM_TIMING)
    mem_timing_note(0u, width, sequential, region, data);
#endif
    return data;                // raw numD in ARM9 clock units
}

// The ORIGINAL runtime_mem_cycles body, retained verbatim (minus the
// profile-counter hooks) as the equivalence oracle for
// runner/tests/mem_timing_test.cpp: it resolves cacheability through the
// per-access MPU region WALK rather than the page bitmap, and it never
// consults the inline fast path's published mirrors, so a bug in either
// derived structure shows up as a mismatch.
extern "C" uint32_t runtime_mem_cycles_reference(uint32_t addr, uint32_t width,
                                                uint32_t sequential) {
    if (g_nds_active != NDS_ARM9) {
        Arm7Region r = arm7_region(addr);
        uint32_t n32 = arm7_n32(r);
        uint32_t s32 = arm7_s32(r);
        return (width >= 4u) ? (sequential ? s32 : n32) : r.n16;
    }
    if (g_cp15.itcm_enable && addr < g_cp15.itcm_size) return 1u;
    if (g_cp15.dtcm_enable && addr >= g_cp15.dtcm_base &&
        addr - g_cp15.dtcm_base < g_cp15.dtcm_size)
        return 1u;
    if (cp15_data_cacheable_reference(addr)) return sequential ? 1u : 3u;
    if (addr >= 0x08000000u && addr < 0x0B000000u)
        return arm9_gba_slot_cycles(addr, width, sequential != 0u);
    const bool main_ram = addr >= 0x02000000u && addr < 0x03000000u;
    const bool pal_vram = addr >= 0x05000000u && addr < 0x07000000u;
    if (sequential) return (main_ram || pal_vram) ? 4u : 2u;
    if (width >= 4u) return main_ram ? 18u : (pal_vram ? 10u : 8u);
    return main_ram ? 16u : 8u;
}

#if defined(NDS_PROFILE_MEM_TIMING)
std::string nds_mem_timing_profile_json() {
    const bool enabled = mem_timing_count_enabled();
    std::string out = std::string("{\"enabled\":") +
        (enabled ? "true" : "false") +
        ",\"mode\":\"" + (enabled ? "count" : "off") +
        "\",\"cells\":[";
    bool first = true;
    uint64_t total_calls = 0u;
    uint64_t total_guest_cycles = 0u;
    for (size_t cpu = 0; cpu < kMemTimingCpuCount; ++cpu) {
        for (size_t width = 0; width < kMemTimingWidthCount; ++width) {
            for (size_t sequential = 0;
                 sequential < kMemTimingSequentialCount; ++sequential) {
                for (size_t region = 0; region < kMemTimingRegionCount;
                     ++region) {
                    const MemTimingStats& stats =
                        g_mem_timing_cells[cpu][width][sequential][region];
                    if (stats.calls == 0u) continue;
                    total_calls += stats.calls;
                    total_guest_cycles += stats.guest_cycles;
                    if (!first) out.push_back(',');
                    first = false;
                    out += "{\"cpu\":" + std::to_string(cpu ? 7 : 9) +
                           ",\"width\":\"" + mem_timing_width_name(width) +
                           "\",\"sequential\":\"" +
                           mem_timing_sequential_name(sequential) +
                           "\",\"region\":\"" +
                           mem_timing_region_name(
                               static_cast<MemTimingRegion>(region)) +
                           "\",\"calls\":" + std::to_string(stats.calls) +
                           ",\"guest_cycles\":" +
                           std::to_string(stats.guest_cycles) +
                           ",\"min_cycles\":" +
                           std::to_string(stats.min_cycles) +
                           ",\"max_cycles\":" +
                           std::to_string(stats.max_cycles) + "}";
                }
            }
        }
    }
    out += "],\"total_calls\":" + std::to_string(total_calls) +
           ",\"total_guest_cycles\":" +
           std::to_string(total_guest_cycles) + "}";
    return out;
}
#endif

// Code-FETCH memory timing (Commit B for the ARM9 â€” see docs/scheduler_design.md
// â€” Commit D for the ARM7). Charged per retired instruction on the active CPU,
// on TOP of the static per-instruction base baked into the recompiler's ARMv4T
// cost table (external/arm-recomp-core/common/arm_ir.cpp instr_cycle_base), which already
// assumes a 1-cycle sequential code fetch ("1S") for every op.
//
// ARM9: returns the RAW numC (this instruction's own code-fetch cost, or a
// branch/PC-write TARGET's, when called from arm_codegen.cpp's pipeline-
// refill term) â€” melonDS: all code accesses are forced nonseq 32-bit
// (ARM.h:254), so numC is the region's N32 cost (post +3 ARM9 nonseq
// penalty on every region except main RAM, post x2 ARM9 clock shift), e.g.
// uncached BIOS fetch = 8 ARM9 cyc. arm9_cycle_combine (bottom of this
// file) is the ONLY place that folds numC together with numD/numI per
// melonDS's exact AddCycles_C/CI/CD/CDI â€” this function must never predict
// or absorb any part of that combine itself. Constants are a first cut,
// calibrated against the oracle's cyc9-at-equal-retired-index.
//
// ARM7: the static base's baked-in "1S" already matches melonDS's steady-state
// AddCycles_C exactly for every region that is genuinely 1-cycle-sequential â€”
// which is every ARM7 region EXCEPT main RAM / VRAM in ARM (32-bit) mode, where
// the 16-bit bus splits S32=S16+S16=2. So the ONLY correction needed here is
// that one region/width case (+1); everywhere else this returns 0 â€” adding a
// naive flat code-fetch cost on top of the ARM7's already-fast base would only
// overcharge further (measured starting point: native ~1.85 cyc/insn vs oracle
// ~1.63, i.e. ALREADY over, not under). Taken branches bypass this current-PC
// correction and charge the target region through arm7_refill_cycles().
extern "C" uint32_t runtime_code_cycles(uint32_t pc) {
    if (g_nds_active != NDS_ARM9) {
        g_last_code_pc[1] = pc;
        Arm7Region r = arm7_region(pc);
        if (r.bus_width == 32u) return 0u;                  // 32-bit-bus region: S32=S16=1
        const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
        if (thumb) return 0u;                               // S16=1, matches the baked "1S"
        uint32_t s32 = r.s16 + r.s16;
        return (s32 > 1u) ? (s32 - 1u) : 0u;                 // ARM-mode S32 beyond the baked 1
    }
    // ARM9 code fetch is FORCED non-sequential 32-bit â€” melonDS: "all code
    // accesses are forced nonseq 32bit" (ARM.h:254); there is NO sequential-fetch
    // speedup on the ARM9 (RegionCodeCycles is pinned to the region's N32 cost).
    // Charge that N32 cost (post +3 non-seq penalty on every region except main
    // RAM, post x2 ARM9 clock shift) on EVERY fetch â€” the full RAW numC; the
    // combine (arm9_cycle_combine) is what folds this together with numD/numI,
    // not this function.
    // (Per-PU-region cacheability -> flat averaged 3/1 is a later refinement; the
    // firmware MPU/cache isn't set up yet during the early-boot IPC handshake.)
    g_last_code_pc[0] = pc;
    // Thumb "free second half" (melonDS numC=(R15&2)?0:CodeCycles): the ARM9
    // fetches 32 bits even in Thumb, so the odd-halfword instruction shares its
    // predecessor's fetch and costs ZERO. Halves the cost of Thumb loops (e.g.
    // the firmware's Thumb BIOS IRQ-wait spin during the IPC handshake). This is
    // a true raw-zero (not a baseline absorption) â€” kept as-is.
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
    // NOTE: this early return must stay AHEAD of arm9_current_code_timing —
    // that call latches the region class as a side effect when nothing has
    // been latched yet, and the odd-halfword fetch must not do that.
    if (thumb && (pc & 2u)) return 0u;
    const Arm9CodeTiming timing = arm9_current_code_timing(pc);
    // Republish for the emitted inline path (nds_code_numc): reaching this
    // function from a bank means the publication was stale (a CP15 write bumped
    // g_cp15_timing_generation, or nothing had been latched yet), and
    // arm9_current_code_timing above has just re-established the latch. An
    // odd-halfword Thumb fetch returns above without publishing; the next
    // even-halfword instruction publishes for it.
    arm9_code_fast_publish();
    if (timing == Arm9CodeTiming::Itcm) return 1u;   // ITCM
    // I-cache-served region: melonDS degrades the fetch to a flat averaged cost
    // (kCodeCacheTiming=3 at a 32-byte line boundary, else 1; un-shifted). This
    // is what makes the firmware's BIOS spin loop cheap during the IPC handshake.
    if (timing == Arm9CodeTiming::Cached) {
        // Execute prefetches ahead of the instruction being retired.  The
        // CodeCycles consumed by this instruction were set by CodeRead32 at
        // current+4 in Thumb or current+8 in ARM state; cache-line timing is
        // keyed to that fetch address, not the architectural instruction PC.
        const uint32_t fetch_addr = pc + (thumb ? 4u : 8u);
        return (fetch_addr & 0x1Fu) ? 1u : 3u;
    }
    if (timing == Arm9CodeTiming::MainRam)           return 18u;  // main RAM N32=(8+1), x2
    return 8u;                                                    // WRAM/IO/OAM 32-bit: (1+3)x2
}

// ARM7 pipeline refill for a control transfer. `target` carries the
// destination instruction-set state in bit 0. JumpTo fetches N+S from the
// target region; ARM-mode fetches split on the 16-bit main-RAM/VRAM bus.
extern "C" uint32_t arm7_refill_cycles(uint32_t target) {
    const bool thumb = (target & 1u) != 0u;
    const Arm7Region r = arm7_region(target & ~1u);
    if (thumb) return r.n16 + r.s16;
    const uint32_t n32 = arm7_n32(r);
    const uint32_t s32 = arm7_s32(r);
    return n32 + s32;
}

// ARM9 pipeline refill cost for a control transfer. `target` carries the
// destination instruction-set state in bit 0 (set = Thumb), so this helper is
// independent of the caller's still-current CPSR.T. melonDS ARMv5::JumpTo
// fetches one 32-bit word for an even-half Thumb target and two words for ARM
// or an odd-half Thumb target.
extern "C" uint32_t arm9_refill_cycles(uint32_t target) {
    const bool thumb = (target & 1u) != 0u;
    const uint32_t addr = target & ~1u;
    const uint32_t words = (thumb && !(addr & 2u)) ? 1u : 2u;
    // JumpTo snapshots the target region's current timing before fetching the
    // replacement pipeline. Subsequent straight-line fetches retain it even if
    // CP15 changes the underlying memory-timing map.
    const Arm9CodeTiming timing = arm9_latch_code_timing(addr);
    if (timing == Arm9CodeTiming::Itcm)
        return words;
    if (timing == Arm9CodeTiming::Cached) {
        uint32_t cycles = 3u;                              // branch fetch
        if (words == 2u) {
            const uint32_t second = addr + (thumb ? 2u : 4u);
            cycles += (second & 0x1Fu) ? 1u : 3u;
        }
        return cycles;
    }
    const uint32_t cc = timing == Arm9CodeTiming::MainRam ? 18u : 8u;
    return words * cc;
}

// ARM7 memory instructions use melonDS ARMv4::AddCycles_CD/CDI.  The old
// flat `base + numD` expression is exact on fast same-bus regions, but it
// overcounts accesses between BIOS/WRAM code and the 16-bit main-RAM bus
// because those buses overlap.  Reconstruct the raw non-sequential code cost
// and apply the source model once over the instruction's accumulated numD.
extern "C" uint32_t arm7_cycle_combine(uint32_t flat_cycles, uint32_t numD,
                                        uint32_t is_load,
                                        uint32_t has_internal) {
    // Zero-cost resync tick: codegen zeroes every accumulator before a
    // BL/fall-through dispatch and re-ticks after the callee returns purely
    // as an IRQ-delivery boundary. A real instruction always carries the
    // baked 1S in flat_cycles, so flat==0 with no data identifies that
    // resync â€” it must not inherit the seqC-1 fetch correction below (which
    // charged a spurious +1 for ARM-mode code on the 16-bit main-RAM bus,
    // e.g. the SM64DS ARM7 runtime-RAM bank; arm9_cycle_combine's all-zero
    // case already returns 0).
    if (flat_cycles == 0u && numD == 0u) return 0u;
    if (numD == 0u) {
        // The portable flat cost contains one baked sequential code cycle.
        // Replace that single cycle with melonDS's real S fetch for C-class
        // instructions, or its N fetch for CI-class instructions. CD/CDI
        // below already return the complete code+data cost and must not
        // receive a second correction from the retire observer.
        const uint32_t pc = g_last_code_pc[1];
        const Arm7Region code = arm7_region(pc);
        const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
        const uint32_t seqC = thumb ? code.s16 : arm7_s32(code);
        if (!has_internal) return flat_cycles + seqC - 1u;
        const uint32_t nonseqC = thumb ? code.n16 : arm7_n32(code);
        return flat_cycles + nonseqC - 1u;
    }

    const uint32_t pc = g_last_code_pc[1];
    const uint32_t data_addr = g_last_data_addr[1];
    const Arm7Region code = arm7_region(pc);
    const bool thumb = (g_cpu.cpsr & CPSR_T_BIT) != 0u;
    uint32_t numC = thumb ? code.n16 : arm7_n32(code);
    const bool code_main = pc >= 0x02000000u && pc < 0x03000000u;
    const bool data_main = data_addr >= 0x02000000u && data_addr < 0x03000000u;

    if (data_main) {
        if (code_main) return numC + numD;
        if (is_load) ++numC;
        const uint32_t overlap = (numC + numD > 3u) ? numC + numD - 3u : 0u;
        return std::max(overlap, std::max(numC, numD));
    }
    if (code_main) {
        if (is_load) ++numD;
        const uint32_t overlap = (numC + numD > 3u) ? numC + numD - 3u : 0u;
        return std::max(overlap, std::max(numC, numD));
    }
    return numC + numD + (is_load ? 1u : 0u);
}
