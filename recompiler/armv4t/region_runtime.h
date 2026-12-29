// region_runtime.h — ABI of region code (nds_recompile --regions,
// recompiler/src/region_codegen.cpp).
//
// A region is one flow-connected piece of guest code, about one guest
// function, emitted as one `void fn(void)`:
//   * guest registers and flags live in C locals. They are in g_cpu only at a
//     region's entries and exits, around calls and around hooks, so a host
//     frame holds no guest state: any region may be left at any of those
//     points and guest execution goes on from g_cpu.R[15];
//   * time advances once per basic block, by constants (cached code and data,
//     as NDS_FLAT_ARM9_TIMING), and is compared with g_nds_fast_limit only at
//     region entries and backward branches;
//   * a return is a C return. The caller continues when R15 is its return
//     address and otherwise returns too, down to the scheduler's loop, which
//     dispatches R15;
//   * RAM is reached through page tables of biased host pointers. A null entry
//     (I/O, video memory, pages holding watched code on the write side) takes
//     the slow path.
#pragma once

#include "runtime_arm.h"

#ifdef __cplusplus
extern "C" {
#endif

// One transfer site's resolved target. Valid while `epoch` is the current
// g_region_epoch, which moves whenever a dispatch table is registered, the
// memory map changes or a store changes code some lookup depended on.
typedef struct NdsRegionLink {
    uint32_t target;  // guest address | Thumb bit
    uint32_t epoch;
    void (*fn)(void);
} NdsRegionLink;

extern uint32_t g_region_epoch;

// [cpu][page] -> host pointer minus guest page address; null = slow path.
// Read pages are 16 KiB. An access rotates its alignment bits to the top of
// the index, so a misaligned one lands in the never-filled upper entries.
#define NDS_REGION_TABLE_SIZE (1u << 20)
extern const uint8_t* g_region_rd[2][NDS_REGION_TABLE_SIZE];
extern uint8_t* g_region_wr[2][NDS_REGION_TABLE_SIZE];  // 4 KiB pages
extern uint32_t g_region_xfer[16];                      // slow LDM/STM words

// g_cpu holds the whole state and R15 the entry being polled. Delivers IRQs
// and does the scheduler's checks; nonzero: return to the caller.
int nds_region_poll(void);
// Runs the SWI. R15 is the return address. Nonzero: return to the caller.
int nds_region_swi(uint32_t imm);
void (*nds_region_resolve(NdsRegionLink* link, uint32_t target))(void);
void nds_region_ldm_user(uint32_t addr, uint32_t list);
void nds_region_stm_user(uint32_t addr, uint32_t list, uint32_t pc_value);

uint32_t nds_region_read(uint32_t addr, uint32_t kind);
void nds_region_write(uint32_t addr, uint32_t value, uint32_t width);
void nds_region_read_block(uint32_t addr, uint32_t words);
void nds_region_write_block(uint32_t addr, uint32_t words);
enum { NDS_RD32 = 0, NDS_RDU16, NDS_RDS16, NDS_RDU8, NDS_RDS8 };

// The slow paths save every register themselves, so that a call to one costs
// the hot path around it nothing (region_thunks.c, always built by the
// compiler that builds the banks).
#if defined(__clang__) && (defined(__x86_64__) || defined(__aarch64__))
#define NDS_REGION_COLD __attribute__((preserve_most, cold, noinline))
#else
#define NDS_REGION_COLD __attribute__((cold, noinline))
#endif
NDS_REGION_COLD uint32_t nds_rslow_rd(uint32_t addr, uint32_t kind, uint64_t cy);
NDS_REGION_COLD void nds_rslow_wr(uint32_t addr, uint32_t value, uint32_t width,
                                  uint64_t cy);
NDS_REGION_COLD void nds_rslow_ldm(uint32_t addr, uint32_t words, uint64_t cy);
NDS_REGION_COLD void nds_rslow_stm(uint32_t addr, uint32_t words, uint64_t cy);

#ifdef __cplusplus
}
#endif

#if defined(NDS_STATIC_CPU) && !defined(__cplusplus)

#define NDS_LIKELY(x) __builtin_expect(!!(x), 1)
#define NDS_UNLIKELY(x) __builtin_expect(!!(x), 0)
#if defined(__has_attribute)
#if __has_attribute(musttail)
#define NDS_MUSTTAIL __attribute__((musttail))
#endif
#endif
#ifndef NDS_MUSTTAIL
#define NDS_MUSTTAIL
#endif

#define NDS_RDT g_region_rd[NDS_STATIC_CPU]
#define NDS_WRT g_region_wr[NDS_STATIC_CPU]

// ── State between locals and g_cpu ──
#define G(i) r##i = g_cpu.R[i];
#define P(i) g_cpu.R[i] = r##i;
#define GF \
    n = g_cpu.cpsr; z = ~n & CPSR_Z_BIT; c = (n >> 29) & 1u; v = (n >> 28) & 1u;
// N is bit 31 of n; Z is z == 0; c and v are 0 or 1.
#define FLAGS                                                              \
    ((g_cpu.cpsr & 0x0FFFFFFFu) | (n & 0x80000000u) | ((z == 0u) << 30) |  \
     (c << 29) | (v << 28))
#define PF g_cpu.cpsr = FLAGS;
#define NDS_HAS_SPSR /* a mode other than User and System */               \
    ((g_cpu.cpsr & 0x1Fu) != 0x10u && (g_cpu.cpsr & 0x1Fu) != 0x1Fu)
#define PC(x) g_cpu.R[15] = (x);
#define CYP g_runtime_cycles = cy;
#define CYG cy = g_runtime_cycles;

#define ENTRY_POLL                                                \
    if (NDS_UNLIKELY(g_runtime_cycles >= g_nds_fast_limit) &&     \
        nds_region_poll())                                        \
        return;
#define DUE NDS_UNLIKELY(cy >= g_nds_fast_limit)

// ── Transfers. State is published before each. ──
#define RCALL(tgt, ret)                                                    \
    {                                                                      \
        static NdsRegionLink k = {tgt, 0u, 0};                             \
        void (*f)(void) = NDS_LIKELY(k.epoch == g_region_epoch)            \
                              ? k.fn : nds_region_resolve(&k, tgt);        \
        f();                                                               \
        if (NDS_UNLIKELY(g_cpu.R[15] != (ret))) return;                    \
    }
#define RCALLD(fn, ret)                                                    \
    {                                                                      \
        fn();                                                              \
        if (NDS_UNLIKELY(g_cpu.R[15] != (ret))) return;                    \
    }
#define RTAIL(tgt)                                                         \
    {                                                                      \
        static NdsRegionLink k = {tgt, 0u, 0};                             \
        void (*f)(void) = NDS_LIKELY(k.epoch == g_region_epoch)            \
                              ? k.fn : nds_region_resolve(&k, tgt);        \
        NDS_MUSTTAIL return f();                                           \
    }
#define RTAILD(fn) NDS_MUSTTAIL return fn();
// Interworking: sets R15 and CPSR.T from a target with bit 0 = Thumb. `me` is
// this region's own state.
#define SETPCX(t, me)                                                      \
    g_cpu.R[15] = (t) & ~1u;                                               \
    if (NDS_UNLIKELY(((t) & 1u) != (me))) g_cpu.cpsr ^= CPSR_T_BIT;
#define RCALLI(t, ret)                                                     \
    {                                                                      \
        static NdsRegionLink k;                                            \
        void (*f)(void) =                                                  \
            NDS_LIKELY(k.epoch == g_region_epoch && k.target == (t))       \
                ? k.fn : nds_region_resolve(&k, t);                        \
        f();                                                               \
        if (NDS_UNLIKELY(g_cpu.R[15] != (ret))) return;                    \
    }
#define RTAILI(t)                                                          \
    {                                                                      \
        static NdsRegionLink k;                                            \
        void (*f)(void) =                                                  \
            NDS_LIKELY(k.epoch == g_region_epoch && k.target == (t))       \
                ? k.fn : nds_region_resolve(&k, t);                        \
        NDS_MUSTTAIL return f();                                           \
    }

// ── Memory ──
NDS_HOT_INLINE uint32_t nds_ror(uint32_t x, uint32_t s) {
    return (x >> (s & 31u)) | (x << ((32u - s) & 31u));
}
#define NDS_LOAD(dst, a, type, conv, index, kind)                          \
    {                                                                      \
        const uint32_t a_ = (a);                                           \
        const uint8_t* const p_ = NDS_RDT[index];                          \
        if (NDS_LIKELY(p_ != 0)) {                                         \
            type t_;                                                       \
            memcpy(&t_, p_ + a_, sizeof t_);                               \
            dst = conv t_;                                                 \
        } else {                                                           \
            dst = nds_rslow_rd(a_, kind, cy);                              \
            CYG                                                            \
        }                                                                  \
    }
#define LD32(d, a) NDS_LOAD(d, a, uint32_t, , nds_ror(a_, 2u) >> 12, NDS_RD32)
#define LDU16(d, a) NDS_LOAD(d, a, uint16_t, , nds_ror(a_, 1u) >> 13, NDS_RDU16)
#define LDS16(d, a) \
    NDS_LOAD(d, a, int16_t, (uint32_t)(int32_t), nds_ror(a_, 1u) >> 13, NDS_RDS16)
#define LDU8(d, a) NDS_LOAD(d, a, uint8_t, , a_ >> 14, NDS_RDU8)
#define LDS8(d, a) \
    NDS_LOAD(d, a, int8_t, (uint32_t)(int32_t), a_ >> 14, NDS_RDS8)
#define NDS_STORE(a, x, type, width)                                       \
    {                                                                      \
        const uint32_t a_ = (a) & ~(width - 1u), x_ = (x);                 \
        uint8_t* const p_ = NDS_WRT[a_ >> 12];                             \
        if (NDS_LIKELY(p_ != 0)) {                                         \
            const type t_ = (type)x_;                                      \
            memcpy(p_ + a_, &t_, sizeof t_);                               \
        } else {                                                           \
            nds_rslow_wr(a_, x_, width, cy);                               \
            CYG                                                            \
        }                                                                  \
    }
#define ST32(a, x) NDS_STORE(a, x, uint32_t, 4u)
#define ST16(a, x) NDS_STORE(a, x, uint16_t, 2u)
#define ST8(a, x) NDS_STORE(a, x, uint8_t, 1u)
// Word i of a block at p.
NDS_HOT_INLINE uint32_t nds_w(const uint8_t* p, uint32_t i) {
    uint32_t t;
    memcpy(&t, p + 4u * i, 4);
    return t;
}
NDS_HOT_INLINE void nds_sw(uint8_t* p, uint32_t i, uint32_t t) {
    memcpy(p + 4u * i, &t, 4);
}
// Declares m: the words of a block load, or null after filling X from the
// slow path. The block must not leave its page.
#define LDM_AT(a, words)                                                   \
    const uint32_t a_ = (a) & ~3u;                                         \
    const uint8_t* m = NDS_RDT[a_ >> 14];                                  \
    if (NDS_LIKELY(m != 0 && (a_ & 0x3FFFu) <= 0x4000u - 4u * (words))) {  \
        m += a_;                                                           \
    } else {                                                               \
        nds_rslow_ldm(a_, words, cy);                                      \
        CYG                                                                \
        m = (const uint8_t*)g_region_xfer;                                 \
    }
#define STM_AT(a, words)                                                   \
    const uint32_t a_ = (a) & ~3u;                                         \
    uint8_t* m = NDS_WRT[a_ >> 12];                                        \
    const int hit = NDS_LIKELY(                                            \
        m != 0 && (a_ & 0xFFFu) <= 0x1000u - 4u * (words));                \
    m = hit ? m + a_ : (uint8_t*)g_region_xfer;
#define STM_END(words)                                                     \
    if (NDS_UNLIKELY(!hit)) {                                              \
        nds_rslow_stm(a_, words, cy);                                      \
        CYG                                                                \
    }

// ── Flags ──
#define FNZ(x) n = z = (x);
#define FADD(a, b, x) n = z = (x); c = (x) < (a); v = (((a) ^ (x)) & ((b) ^ (x))) >> 31;
#define FSUB(a, b, x) n = z = (x); c = (a) >= (b); v = (((a) ^ (b)) & ((a) ^ (x))) >> 31;
// x = a + b + c, x = a + ~b + c
#define FADC(a, b, x)                                                      \
    n = z = (x); c = (uint32_t)(((uint64_t)(a) + (b) + c) >> 32);          \
    v = (((a) ^ (x)) & ((b) ^ (x))) >> 31;
#define FSBC(a, b, x)                                                      \
    n = z = (x); c = (uint32_t)(((uint64_t)(a) + (uint32_t)~(b) + c) >> 32); \
    v = (((a) ^ (b)) & ((a) ^ (x))) >> 31;

// ── Shifts by register: s is already masked to 8 bits ──
NDS_HOT_INLINE uint32_t sh_lsl(uint32_t x, uint32_t s) { return s < 32u ? x << s : 0u; }
NDS_HOT_INLINE uint32_t sh_lsr(uint32_t x, uint32_t s) { return s < 32u ? x >> s : 0u; }
NDS_HOT_INLINE uint32_t sh_asr(uint32_t x, uint32_t s) {
    return (uint32_t)((int32_t)x >> (s < 32u ? s : 31u));
}
#define sh_ror nds_ror
NDS_HOT_INLINE uint32_t sc_lsl(uint32_t x, uint32_t s, uint32_t c) {
    return s == 0u ? c : s <= 32u ? (x >> (32u - s)) & 1u : 0u;
}
NDS_HOT_INLINE uint32_t sc_lsr(uint32_t x, uint32_t s, uint32_t c) {
    return s == 0u ? c : s <= 32u ? (x >> (s - 1u)) & 1u : 0u;
}
NDS_HOT_INLINE uint32_t sc_asr(uint32_t x, uint32_t s, uint32_t c) {
    return s == 0u ? c : (x >> (s <= 32u ? s - 1u : 31u)) & 1u;
}
NDS_HOT_INLINE uint32_t sc_ror(uint32_t x, uint32_t s, uint32_t c) {
    return s == 0u ? c : (x >> ((s - 1u) & 31u)) & 1u;
}
NDS_HOT_INLINE uint32_t nds_clz(uint32_t x) {
    return x ? (uint32_t)__builtin_clz(x) : 32u;
}
NDS_HOT_INLINE int64_t nds_sat(int64_t x) {
    if (x > 2147483647LL) { g_cpu.cpsr |= CPSR_Q_BIT; return 2147483647LL; }
    if (x < -2147483648LL) { g_cpu.cpsr |= CPSR_Q_BIT; return -2147483648LL; }
    return x;
}

#endif  // NDS_STATIC_CPU
