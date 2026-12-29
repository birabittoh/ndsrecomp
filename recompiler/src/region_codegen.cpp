#include "region_codegen.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdarg>
#include <map>
#include <set>
#include <unordered_set>

#include "arm_decode.h"
#include "arm_ir.h"
#include "thumb_decode.h"

using armv4t::Cond;
using armv4t::Instr;
using armv4t::IrOp;
using armv4t::Op2;
using armv4t::ShiftType;
using namespace ndsrecomp;

namespace {

constexpr uint32_t kFlags = 1u << 16;  // pseudo-register in register masks
constexpr uint32_t kLr = 1u << 14;
// A dispatch lookup snapshots at most four 4 KiB pages.
constexpr uint32_t kMaxBlockBytes = 3u * 4096u;
constexpr uint32_t kMaxBridgedGap = 4096u;

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list a;
    va_start(a, f);
    std::vsnprintf(b, sizeof b, f, a);
    va_end(a);
    return b;
}
std::string hex(uint32_t v) { return fmt("0x%Xu", v); }

uint64_t key(uint32_t addr, bool thumb) {
    return (uint64_t{addr} << 1u) | (thumb ? 1u : 0u);
}

struct Block {  // functions validated and entered together
    std::size_t first, last;
    uint32_t lo, hi, delta;  // delta: source address - runtime address
    bool thumb;
};

struct Region {
    std::string name;
    uint32_t lo = 0;
    std::vector<uint32_t> pcs;
    std::vector<uint32_t> entries;
};

// ── What an instruction does ────────────────────────────────────────────

bool is_test(IrOp op) {
    return op == IrOp::TST || op == IrOp::TEQ || op == IrOp::CMP || op == IrOp::CMN;
}
bool is_dp(IrOp op) {
    switch (op) {
        case IrOp::AND: case IrOp::EOR: case IrOp::SUB: case IrOp::RSB:
        case IrOp::ADD: case IrOp::ADC: case IrOp::SBC: case IrOp::RSC:
        case IrOp::ORR: case IrOp::MOV: case IrOp::BIC: case IrOp::MVN:
            return true;
        default: return is_test(op);
    }
}
bool is_logic(IrOp op) {
    switch (op) {
        case IrOp::AND: case IrOp::EOR: case IrOp::ORR: case IrOp::BIC:
        case IrOp::MOV: case IrOp::MVN: case IrOp::TST: case IrOp::TEQ:
            return true;
        default: return false;
    }
}
bool is_load(IrOp op) {
    return op == IrOp::LDR || op == IrOp::LDRB || op == IrOp::LDRH ||
           op == IrOp::LDRSB || op == IrOp::LDRSH;
}
bool is_store(IrOp op) {
    return op == IrOp::STR || op == IrOp::STRB || op == IrOp::STRH;
}
bool is_call(const Instr& i) {
    return i.op == IrOp::BL || i.op == IrOp::BLX_reg ||
           i.op == IrOp::BLX_imm || i.op == IrOp::BL_suffix;
}
bool writes_pc(const Instr& i) {
    if (is_dp(i.op)) return !is_test(i.op) && i.rd == 15;
    if (is_load(i.op)) return i.rd == 15;
    if (i.op == IrOp::LDM)
        return i.block.reg_list == 0 || (i.block.reg_list & 0x8000u);
    return i.op == IrOp::B || i.op == IrOp::BX;
}
bool wfi(const Instr& i) {
    const auto& c = i.coproc;
    return c.cp_num == 15 && c.crn == 7 &&
           ((c.crm == 0 && c.op2 == 4) || (c.crm == 8 && c.op2 == 2));
}
// Cache maintenance: the runtime keeps no state for it.
bool cache_op(const Instr& i) {
    return i.op == IrOp::MCR && i.coproc.cp_num == 15 && i.coproc.crn == 7 &&
           !wfi(i);
}
// Execution goes on at the next instruction through a poll.
bool polls_after(const Instr& i) {
    if (i.op == IrOp::MCR) return !cache_op(i);
    return i.op == IrOp::MSR && !i.psr.spsr && (i.psr.mask & 1u);
}
bool stops(const Instr& i) {  // never reaches the next instruction
    if (i.is_undefined) return true;
    return i.cond == Cond::AL && writes_pc(i);
}

struct Refs { uint32_t use = 0, def = 0; };
Refs refs(const Instr& i) {
    Refs r;
    auto use = [&](unsigned x) { r.use |= 1u << (x & 15u); };
    auto def = [&](unsigned x) { r.def |= 1u << (x & 15u); };
    auto shifted = [&](const armv4t::ShiftedRegister& s) {
        use(s.rm);
        if (s.by_register) use(s.imm_or_rs);
        if (s.type == ShiftType::RRX) r.use |= kFlags;
    };
    if (i.cond != Cond::AL && i.cond != Cond::NV) r.use |= kFlags;
    if (i.is_undefined || i.cond == Cond::NV) return r;
    if (is_dp(i.op)) {
        if (i.op != IrOp::MOV && i.op != IrOp::MVN) use(i.rn);
        if (i.op2.kind == Op2::Kind::Shifted) shifted(i.op2.shifted);
        if (i.op == IrOp::ADC || i.op == IrOp::SBC || i.op == IrOp::RSC)
            r.use |= kFlags;
        if (i.set_flags) { r.def |= kFlags; r.use |= kFlags; }
        if (!is_test(i.op)) def(i.rd);
    } else if (is_load(i.op) || is_store(i.op) || i.op == IrOp::LDRD ||
               i.op == IrOp::STRD) {
        use(i.mem.rn);
        if (i.mem.by_register) shifted(i.mem.reg_offset);
        if (i.mem.writeback || !i.mem.pre_indexed) def(i.mem.rn);
        const bool two = i.op == IrOp::LDRD || i.op == IrOp::STRD;
        const bool load = is_load(i.op) || i.op == IrOp::LDRD;
        load ? def(i.rd) : use(i.rd);
        if (two) load ? def(i.rd + 1u) : use(i.rd + 1u);
    } else switch (i.op) {
        case IrOp::LDM: case IrOp::STM:
            use(i.block.rn);
            if (i.block.writeback) def(i.block.rn);
            (i.block.load ? r.def : r.use) |= i.block.reg_list;
            break;
        case IrOp::BL: case IrOp::BLX_imm: case IrOp::BL_prefix: def(14); break;
        case IrOp::BL_suffix: use(14); def(14); break;
        case IrOp::BLX_reg: use(i.rm); def(14); break;
        case IrOp::BX: use(i.rm); break;
        case IrOp::MLA: use(i.rn); [[fallthrough]];
        case IrOp::MUL:
            use(i.rm); use(i.rs); def(i.rd);
            break;
        case IrOp::UMLAL: case IrOp::SMLAL: case IrOp::SMLALxy:
            use(i.rn); use(i.rd); [[fallthrough]];
        case IrOp::UMULL: case IrOp::SMULL:
            use(i.rm); use(i.rs); def(i.rd); def(i.rn);
            break;
        case IrOp::SMLAxy: case IrOp::SMLAWy: use(i.rn); [[fallthrough]];
        case IrOp::SMULxy: case IrOp::SMULWy:
            use(i.rm); use(i.rs); def(i.rd);
            break;
        case IrOp::QADD: case IrOp::QSUB: case IrOp::QDADD: case IrOp::QDSUB:
            use(i.rm); use(i.rn); def(i.rd);
            break;
        case IrOp::CLZ: use(i.rm); def(i.rd); break;
        case IrOp::SWP: case IrOp::SWPB: use(i.rn); use(i.rm); def(i.rd); break;
        case IrOp::MRS: if (!i.psr.spsr) r.use |= kFlags; def(i.rd); break;
        case IrOp::MSR:
            if (i.op2.kind == Op2::Kind::Shifted) use(i.op2.shifted.rm);
            if (!i.psr.spsr) {
                r.use |= kFlags;
                if (i.psr.mask & 8u) r.def |= kFlags;
                // A mode change swaps the banked registers.
                if (i.psr.mask & 1u) r.def |= 0x7F00u;
            }
            break;
        case IrOp::MCR: use(i.rd); break;
        case IrOp::MRC:
            if (i.rd == 15) { r.def |= kFlags; r.use |= kFlags; } else def(i.rd);
            break;
        default: break;
    }
    const bool mul = i.op == IrOp::MUL || i.op == IrOp::MLA ||
        i.op == IrOp::UMULL || i.op == IrOp::UMLAL || i.op == IrOp::SMULL ||
        i.op == IrOp::SMLAL;
    if (mul && i.set_flags) { r.def |= kFlags; r.use |= kFlags; }
    r.use &= ~0x8000u;
    r.def &= ~0x8000u;
    return r;
}

// ── Time ────────────────────────────────────────────────────────────────

unsigned words_of(const Instr& i) {
    if (i.op == IrOp::LDRD || i.op == IrOp::STRD || i.op == IrOp::SWP ||
        i.op == IrOp::SWPB) return 2;
    if (i.op != IrOp::LDM && i.op != IrOp::STM) return is_load(i.op) || is_store(i.op);
    return std::max(1, __builtin_popcount(i.block.reg_list));
}
// Cached code and data on the ARM9 (as NDS_FLAT_ARM9_TIMING), zero-wait
// memory on the ARM7. A taken branch adds kTaken.
constexpr uint32_t kTaken = 3u;
uint32_t cost(const Instr& i, bool arm7) {
    const uint32_t words = words_of(i);
    uint32_t internal = i.op2.kind == Op2::Kind::Shifted &&
                        i.op2.shifted.by_register && is_dp(i.op) ? 1u : 0u;
    switch (i.op) {
        case IrOp::MUL: case IrOp::MLA: case IrOp::UMULL: case IrOp::UMLAL:
        case IrOp::SMULL: case IrOp::SMLAL:
            internal += arm7 ? 2u : i.set_flags ? 3u : 1u;
            break;
        case IrOp::MCR: internal += 2u; break;
        case IrOp::MRC: internal += 3u; break;
        default: break;
    }
    if (arm7) return 1u + internal + (words ? words + 1u : 0u);
    const uint32_t code = i.thumb && (i.pc & 2u) ? 0u
        : ((i.pc + (i.thumb ? 4u : 8u)) & 0x1Fu) ? 1u : 3u;
    if (!words) return code + internal;
    const uint32_t data = 2u + words;
    return std::max({code, data, code + data > 6u ? code + data - 6u : 0u});
}

// ── One region ──────────────────────────────────────────────────────────

struct BankCtx {
    const RegionBankInput& in;
    std::map<uint32_t, Instr> code;                     // of the current block
    std::unordered_map<uint32_t, std::string> entry_fn; // of the current block
    std::set<uint32_t> poll_targets;
    std::set<std::string> hook_names;
    std::vector<const ConfigHook*> hooks_used;
    bool thumb = false;
    uint32_t step() const { return thumb ? 2u : 4u; }
    const RegionHookSite* hook(uint32_t pc) const {
        auto f = in.hooks.find(key(pc, thumb));
        return f == in.hooks.end() ? nullptr : &f->second;
    }
};

class Emitter {
public:
    Emitter(BankCtx& c, const Region& r) : c_(c), r_(r) {}
    std::string run();

private:
    BankCtx& c_;
    const Region& r_;
    std::string o_;
    uint32_t used_ = 0;                    // registers and flags with a local
    uint32_t dirty_ = 0;                   // locals newer than g_cpu
    std::set<uint32_t> labels_, polls_;
    std::map<uint32_t, uint32_t> in_dirty_;
    bool table_ = false;
    uint32_t table_dirty_ = 0;
    // The compare whose operands still name the flags, for direct conditions.
    std::string cmp_a_, cmp_b_;
    // Registers that hold a return address: LR, or popped off the stack.
    uint32_t ret_regs_ = kLr;
    uint32_t lr_const_ = 0;                // LR's value when known, else 0

    bool here(uint32_t pc) const {
        return std::binary_search(r_.pcs.begin(), r_.pcs.end(), pc);
    }
    uint32_t next(const Instr& i) const { return i.pc + c_.step(); }
    void put(const std::string& s) { o_ += s; }
    std::string reg(unsigned r, const Instr& i, uint32_t extra = 0) const {
        if (r == 15) return hex(i.pc + (i.thumb ? 4u : 8u) + extra);
        return fmt("r%u", r);
    }
    std::string store(uint32_t mask) const {
        std::string s;
        for (unsigned r = 0; r < 15; ++r)
            if (mask & (1u << r)) s += fmt("P(%u)", r);
        if (mask & kFlags) s += "PF ";
        return s + "CYP ";
    }
    std::string load() const {
        std::string s = "CYG ";
        for (unsigned r = 0; r < 15; ++r)
            if (used_ & (1u << r)) s += fmt("G(%u)", r);
        if (used_ & kFlags) s += "GF ";
        return s;
    }
    void sync() { put(store(dirty_)); dirty_ = 0; }

    static uint32_t after(const Instr& i, uint32_t dirty);
    void solve();
    std::string cond(Cond cc) const;
    void linked(const std::string& target, uint32_t ret);
    void go(uint32_t target, uint32_t from);
    void leave(uint32_t target);
    void jump_value(const std::string& value, bool interwork, bool ret,
                    bool table);
    void call(const std::string& target, bool constant, uint32_t t,
              uint32_t ret, bool exchange);
    void hook(const ConfigHook& h, uint32_t pc);
    void outcome(HookAction a, const ConfigHook& h, uint32_t pc);
    std::string op2(const Instr& i, std::string* carry) const;
    std::string offset(const Instr& i) const;
    void data(const Instr& i);
    void memory(const Instr& i);
    void block(const Instr& i);
    void multiply(const Instr& i);
    void psr(const Instr& i);
    void instr(const Instr& i);
    void track_returns(const Instr& i);
};

// The locals that may be newer than g_cpu after `i`; mirrors the emission.
uint32_t Emitter::after(const Instr& i, uint32_t dirty) {
    if (i.is_undefined || i.cond == Cond::NV) return dirty;
    const Refs r = refs(i);
    uint32_t out;
    if (is_call(i) || i.op == IrOp::SWI) out = 0;
    else if ((i.op == IrOp::LDM || i.op == IrOp::STM) && i.block.s_bit) out = r.def;
    else out = dirty | r.def;
    if (i.cond != Cond::AL) out |= dirty;
    return out;
}

void Emitter::solve() {
    std::vector<uint32_t> work;
    auto flow = [&](uint32_t to, uint32_t dirty) {
        if (!here(to)) return;
        auto [at, fresh] = in_dirty_.try_emplace(to, dirty);
        if (!fresh) {
            if ((at->second | dirty) == at->second) return;
            at->second |= dirty;
        }
        work.push_back(to);
    };
    for (uint32_t e : r_.entries) flow(e, 0);
    while (!work.empty()) {
        const uint32_t pc = work.back();
        work.pop_back();
        const Instr& i = c_.code.at(pc);
        const RegionHookSite* h = c_.hook(pc);
        uint32_t d = in_dirty_[pc];
        if (h && h->before) {
            d = 0;
            for (HookAction a : {h->before->action, h->before->on_true,
                                 h->before->on_false})
                if (a == HookAction::Jump) flow(h->before->jump_address, 0);
        }
        if (table_ && (writes_pc(i) || i.op == IrOp::BX)) {
            // Reaches every entry, through the region's jump switch.
            const uint32_t at = d | refs(i).def;
            if ((table_dirty_ | at) != table_dirty_) {
                table_dirty_ |= at;
                for (uint32_t e : r_.entries) flow(e, table_dirty_);
            }
        }
        if (i.op == IrOp::B && i.cond != Cond::NV) flow(i.branch_target, d);
        if (stops(i)) continue;
        d = after(i, d);
        if (h && h->after) {
            d = 0;
            for (HookAction a : {h->after->action, h->after->on_true,
                                 h->after->on_false})
                if (a == HookAction::Jump) flow(h->after->jump_address, 0);
        }
        flow(next(i), d);
    }
}

std::string Emitter::cond(Cond cc) const {
    if (!cmp_a_.empty()) {
        const char* a = cmp_a_.c_str();
        const char* b = cmp_b_.c_str();
        switch (cc) {
            case Cond::EQ: return fmt("%s == %s", a, b);
            case Cond::NE: return fmt("%s != %s", a, b);
            case Cond::CS: return fmt("%s >= %s", a, b);
            case Cond::CC: return fmt("%s < %s", a, b);
            case Cond::HI: return fmt("%s > %s", a, b);
            case Cond::LS: return fmt("%s <= %s", a, b);
            case Cond::GE: return fmt("(int32_t)%s >= (int32_t)%s", a, b);
            case Cond::LT: return fmt("(int32_t)%s < (int32_t)%s", a, b);
            case Cond::GT: return fmt("(int32_t)%s > (int32_t)%s", a, b);
            case Cond::LE: return fmt("(int32_t)%s <= (int32_t)%s", a, b);
            default: break;
        }
    }
    switch (cc) {
        case Cond::EQ: return "z == 0u";
        case Cond::NE: return "z != 0u";
        case Cond::CS: return "c";
        case Cond::CC: return "!c";
        case Cond::MI: return "(int32_t)n < 0";
        case Cond::PL: return "(int32_t)n >= 0";
        case Cond::VS: return "v";
        case Cond::VC: return "!v";
        case Cond::HI: return "c && z != 0u";
        case Cond::LS: return "!c || z == 0u";
        case Cond::GE: return "(n >> 31) == v";
        case Cond::LT: return "(n >> 31) != v";
        case Cond::GT: return "z != 0u && (n >> 31) == v";
        case Cond::LE: return "z == 0u || (n >> 31) != v";
        default: return "1";
    }
}

// Leaves the region for a constant address in the same state.
void Emitter::leave(uint32_t target) {
    put(store(dirty_) + fmt("PC(0x%Xu) ", target));
    auto f = c_.entry_fn.find(target);
    if (f != c_.entry_fn.end()) put("RTAILD(" + f->second + ")\n");
    else put(fmt("RTAIL(0x%Xu)\n", target | (c_.thumb ? 1u : 0u)));
}

void Emitter::go(uint32_t target, uint32_t from) {
    if (!here(target)) { leave(target); return; }
    if (target <= from) {
        put(fmt("if (DUE) goto Y_%X; ", target));
        polls_.insert(target);
    }
    put(fmt("goto L_%X;\n", target));
}

void Emitter::jump_value(const std::string& value, bool interwork, bool ret,
                         bool table) {
    const unsigned me = c_.thumb ? 1u : 0u;
    put("{ const uint32_t t = " + value + (interwork ? "; "
        : c_.thumb ? " | 1u; " : " & ~3u; "));
    if (table && !ret && table_) {
        put("jt = t; goto JT; }\n");
        return;
    }
    put(store(dirty_) + fmt("SETPCX(t, %uu) ", me));
    put(ret ? "return; }\n" : "RTAILI(t) }\n");
}

// target: an expression with bit 0 = Thumb. Publishes and continues at ret.
void Emitter::call(const std::string& target, bool constant, uint32_t t,
                   uint32_t ret, bool exchange) {
    const unsigned me = c_.thumb ? 1u : 0u;
    put("{ ");
    if (!constant) put("const uint32_t t = " + target + "; ");
    dirty_ |= kLr;
    put(fmt("r14 = 0x%Xu; ", ret | me) + store(dirty_));
    if (constant) {
        put(fmt("PC(0x%Xu) ", t & ~1u));
        if (exchange) put("g_cpu.cpsr ^= CPSR_T_BIT; ");
        auto f = c_.entry_fn.find(t & ~1u);
        if (!exchange && f != c_.entry_fn.end())
            put(fmt("RCALLD(%s, 0x%Xu) ", f->second.c_str(), ret));
        else
            put(fmt("RCALL(0x%Xu, 0x%Xu) ", t, ret));
    } else {
        put(fmt("SETPCX(t, %uu) RCALLI(t, 0x%Xu) ", me, ret));
    }
    put(load() + "}\n");
    dirty_ = 0;
}

// A jump right after `mov lr, pc`: a call spelled in ARMv4.
void Emitter::linked(const std::string& target, uint32_t ret) {
    call(target, false, 0, ret, false);
    if (here(ret)) put(fmt("goto L_%X;\n", ret));
    else leave(ret);
}

void Emitter::outcome(HookAction a, const ConfigHook& h, uint32_t pc) {
    if (a == HookAction::Return) jump_value("r14", true, true, false);
    else if (a == HookAction::Jump) go(h.jump_address, pc);
}

void Emitter::hook(const ConfigHook& h, uint32_t pc) {
    if (c_.hook_names.insert(h.name).second) c_.hooks_used.push_back(&h);
    sync();
    std::string args;
    for (uint8_t slot : h.registers) {
        if (!args.empty()) args += ", ";
        args += slot == kHookArgCpsr ? std::string("&g_cpu.cpsr")
                                     : fmt("&g_cpu.R[%u]", slot);
    }
    put(fmt("PC(0x%Xu) ", pc));
    if (h.returns_bool) put("{ const bool hk = " + h.name + "(" + args + "); ");
    else put(h.name + "(" + args + "); ");
    put(load() + "\n");
    if (h.returns_bool) {
        if (h.on_true != HookAction::Continue) {
            put("if (hk) { ");
            outcome(h.on_true, h, pc);
            put("}\n");
        }
        if (h.on_false != HookAction::Continue) {
            put("if (!hk) { ");
            outcome(h.on_false, h, pc);
            put("}\n");
        }
        put("}\n");
    } else {
        outcome(h.action, h, pc);
    }
}

std::string shift_imm(const std::string& x, ShiftType t, unsigned n,
                      std::string* carry) {
    const char* v = x.c_str();
    std::string c;
    std::string out;
    switch (t) {
        case ShiftType::LSL:
            if (n == 0) return x;
            out = fmt("(%s << %u)", v, n);
            c = fmt("(%s >> %u) & 1u", v, 32u - n);
            break;
        case ShiftType::LSR:
            out = n ? fmt("(%s >> %u)", v, n) : "0u";
            c = fmt("(%s >> %u) & 1u", v, n ? n - 1u : 31u);
            break;
        case ShiftType::ASR:
            out = fmt("(uint32_t)((int32_t)%s >> %u)", v, n ? n : 31u);
            c = fmt("(%s >> %u) & 1u", v, n ? n - 1u : 31u);
            break;
        case ShiftType::ROR:
            if (n) {
                out = fmt("nds_ror(%s, %uu)", v, n);
                c = fmt("(%s >> %u) & 1u", v, n - 1u);
                break;
            }
            [[fallthrough]];
        case ShiftType::RRX:
            out = fmt("((%s >> 1) | (c << 31))", v);
            c = fmt("%s & 1u", v);
            break;
    }
    if (carry) *carry = c;
    return out;
}

// *carry stays empty when the shifter leaves C alone.
std::string Emitter::op2(const Instr& i, std::string* carry) const {
    if (i.op2.kind == Op2::Kind::Imm) {
        if (i.op2.imm_carry_out != 2u)
            *carry = i.op2.imm_carry_out & 1u ? "1u" : "0u";
        return hex(i.op2.imm_value);
    }
    const auto& s = i.op2.shifted;
    if (!s.by_register)
        return shift_imm(reg(s.rm, i), s.type, s.imm_or_rs, carry);
    static const char* const kNames[] = {"lsl", "lsr", "asr", "ror", "ror"};
    const std::string x = reg(s.rm, i, s.rm == 15 && !i.thumb ? 4u : 0u);
    const std::string n = "(" + reg(s.imm_or_rs, i, 4u) + " & 0xFFu)";
    const char* name = kNames[static_cast<unsigned>(s.type)];
    *carry = fmt("sc_%s(%s, %s, c)", name, x.c_str(), n.c_str());
    return fmt("sh_%s(%s, %s)", name, x.c_str(), n.c_str());
}

void Emitter::data(const Instr& i) {
    std::string carry;
    const std::string b = op2(i, &carry);
    const bool reg_shift = i.op2.kind == Op2::Kind::Shifted &&
                           i.op2.shifted.by_register;
    std::string a;
    if (i.rn == 15 && i.thumb && i.op2.kind == Op2::Kind::Imm)
        a = hex((i.pc + 4u) & ~3u);
    else
        a = reg(i.rn, i, reg_shift && !i.thumb ? 4u : 0u);
    std::string x;
    switch (i.op) {
        case IrOp::AND: case IrOp::TST: x = a + " & " + b; break;
        case IrOp::EOR: case IrOp::TEQ: x = a + " ^ " + b; break;
        case IrOp::ORR: x = a + " | " + b; break;
        case IrOp::BIC: x = a + " & ~" + b; break;
        case IrOp::MOV: x = b; break;
        case IrOp::MVN: x = "~" + b; break;
        case IrOp::ADD: case IrOp::CMN: x = a + " + " + b; break;
        case IrOp::SUB: case IrOp::CMP: x = a + " - " + b; break;
        case IrOp::RSB: x = b + " - " + a; break;
        case IrOp::ADC: x = a + " + " + b + " + c"; break;
        case IrOp::SBC: x = a + " - " + b + " - 1u + c"; break;
        default: x = b + " - " + a + " - 1u + c"; break;  // RSC
    }
    const bool test = is_test(i.op);
    const bool to_pc = i.rd == 15 && !test;
    if (!i.set_flags) {
        if (!to_pc) { put(fmt("r%u = ", i.rd) + x + ";\n"); return; }
        const bool ret = i.op == IrOp::MOV &&
            i.op2.kind == Op2::Kind::Shifted && !reg_shift &&
            i.op2.shifted.type == ShiftType::LSL && i.op2.shifted.imm_or_rs == 0 &&
            (ret_regs_ >> i.op2.shifted.rm & 1u);
        put(fmt("cy += %uu; ", kTaken));
        jump_value("(" + x + ")", false, ret, !ret);
        return;
    }
    if (to_pc) {  // exception return: CPSR comes back from the SPSR
        put("{ const uint32_t x = " + x + "; " + store(dirty_));
        put(fmt("if (NDS_HAS_SPSR) { g_runtime_cycles += %uu; "
                "runtime_exception_return(x); return; } }\n", kTaken));
    }
    // Operands keep names of their own: rd may be one of them, and a later
    // condition may use them directly.
    const std::string p = fmt("%X", i.pc);
    if (is_logic(i.op)) {
        put("{ const uint32_t x = " + x + "; ");
        if (!carry.empty()) put("c = " + carry + "; ");
        put("FNZ(x) ");
        if (!test && !to_pc) put(fmt("r%u = x; ", i.rd));
        put("}\n");
    } else {
        const bool rev = i.op == IrOp::RSB || i.op == IrOp::RSC;
        const char* f = i.op == IrOp::ADD || i.op == IrOp::CMN ? "FADD"
            : i.op == IrOp::ADC ? "FADC"
            : i.op == IrOp::SBC || i.op == IrOp::RSC ? "FSBC" : "FSUB";
        const bool sub = f[1] == 'S' && f[2] == 'U';
        put(fmt("a%s = ", p.c_str()) + (rev ? b : a) + fmt("; b%s = ", p.c_str()) +
            (rev ? a : b) + "; ");
        const std::string an = "a" + p, bn = "b" + p;
        std::string y = an + (f[1] == 'A' ? " + " : " - ") + bn;
        if (f[3] == 'C') y += f[1] == 'A' ? " + c" : " - 1u + c";
        put("{ const uint32_t x = " + y + "; " + f + "(" + an + ", " + bn + ", x) ");
        if (!test && !to_pc) put(fmt("r%u = x; ", i.rd));
        put("}\n");
        if (sub && i.cond == Cond::AL) { cmp_a_ = an; cmp_b_ = bn; }
    }
    if (test && i.rd == 15)
        put("if (NDS_HAS_SPSR) { " + store(dirty_) +
            "runtime_restore_cpsr_from_spsr(); " + load() + "}\n");
    if (to_pc) {
        put(fmt("cy += %uu; ", kTaken));
        jump_value("(" + x + ")", false, false, true);
    }
}

std::string Emitter::offset(const Instr& i) const {
    if (!i.mem.by_register) return hex(i.mem.imm_offset);
    return shift_imm(reg(i.mem.reg_offset.rm, i), i.mem.reg_offset.type,
                     i.mem.reg_offset.imm_or_rs, nullptr);
}

void Emitter::memory(const Instr& i) {
    const auto& m = i.mem;
    const std::string base = m.rn == 15
        ? hex((i.pc + (i.thumb ? 4u : 8u)) & (i.thumb ? ~3u : ~0u))
        : reg(m.rn, i);
    const bool zero = !m.by_register && m.imm_offset == 0;
    const std::string moved = zero ? base
        : "(" + base + (m.add ? " + " : " - ") + offset(i) + ")";
    const std::string ea = m.pre_indexed ? moved : base;
    const bool wb = (m.writeback || !m.pre_indexed) && m.rn != 15;
    const bool two = i.op == IrOp::LDRD || i.op == IrOp::STRD;
    const bool load = is_load(i.op) || i.op == IrOp::LDRD;
    const unsigned rd2 = (i.rd + 1u) & 15u;
    put("{ const uint32_t ea = " + ea + "; ");
    if (load) {
        if (wb && (two || m.rn != i.rd) && !two)
            put(fmt("r%u = ", m.rn) + moved + "; ");
        const char* f = i.op == IrOp::LDR || two ? "LD32"
            : i.op == IrOp::LDRB ? "LDU8" : i.op == IrOp::LDRH ? "LDU16"
            : i.op == IrOp::LDRSB ? "LDS8" : "LDS16";
        if (two) {
            // The base may be one of the pair; written back last.
            if (wb) put("const uint32_t wb = " + moved + "; ");
            put(fmt("LD32(r%u, ea & ~3u) LD32(r%u, (ea & ~3u) + 4u) ", i.rd, rd2));
            if (wb) put(fmt("r%u = wb; ", m.rn));
        } else if (i.rd == 15) {
            put(fmt("uint32_t w; %s(w, ea) cy += %uu; ", f, kTaken));
            const bool ret = m.rn == 13;
            jump_value("w", true, ret, !ret);
        } else {
            put(fmt("%s(r%u, ea) ", f, i.rd));
        }
    } else {
        auto val = [&](unsigned r) {
            return r == 15 ? hex(i.pc + 12u) : fmt("r%u", r);
        };
        if (wb) put("const uint32_t wb = " + moved + "; ");
        if (two) {
            put("ST32(ea, " + val(i.rd) + ") ST32((ea & ~3u) + 4u, " + val(rd2) + ") ");
        } else {
            put(std::string(i.op == IrOp::STR ? "ST32" : i.op == IrOp::STRB ? "ST8" : "ST16") +
                "(ea, " + val(i.rd) + ") ");
        }
        if (wb) put(fmt("r%u = wb; ", m.rn));
    }
    put("}\n");
}

void Emitter::block(const Instr& i) {
    const auto& b = i.block;
    const uint32_t pc_value = i.thumb ? ((i.pc + 4u) & ~2u) + 4u : i.pc + 12u;
    const uint32_t list = b.reg_list ? b.reg_list : 0x8000u;
    const unsigned n = __builtin_popcount(list);
    const uint32_t span = b.reg_list ? 4u * n : 0x40u;
    const std::string base = reg(b.rn, i);
    int off = b.add ? (b.pre_indexed ? 4 : 0)
                    : -static_cast<int>(span) + (b.pre_indexed ? 0 : 4);
    const std::string at = off == 0 ? base
        : off > 0 ? base + fmt(" + %du", off) : base + fmt(" - %du", -off);
    const std::string moved = base + fmt(b.add ? " + %uu" : " - %uu", span);
    const bool to_pc = b.load && (list & 0x8000u);
    put("{ ");
    if (b.s_bit && !to_pc) {  // the User bank's registers
        put("const uint32_t s = " + at + ", wb = " + moved + "; " + store(dirty_));
        if (b.load) put(fmt("nds_region_ldm_user(s, 0x%Xu); ", list));
        else put(fmt("nds_region_stm_user(s, 0x%Xu, 0x%Xu); ", list, pc_value));
        put(load());
        const bool in_list = list >> b.rn & 1u;
        if (b.writeback && !(b.load && in_list)) put(fmt("r%u = wb; ", b.rn));
        put("}\n");
        // As after(): what the instruction defines counts as newer.
        dirty_ = 0;
        return;
    }
    if (b.load) {
        put(fmt("LDM_AT(%s, %u) ", at.c_str(), n));
        if (b.writeback && !(list >> b.rn & 1u))
            put(fmt("r%u = ", b.rn) + moved + "; ");
        unsigned k = 0;
        for (unsigned r = 0; r < 15; ++r)
            if (list >> r & 1u) put(fmt("r%u = nds_w(m, %u); ", r, k++));
        if (to_pc) {
            put(fmt("const uint32_t w = nds_w(m, %u); cy += %uu; ", k, kTaken));
            if (b.s_bit) {
                uint32_t d = dirty_ | (list & 0x7FFFu);
                if (b.writeback) d |= 1u << b.rn;
                put(store(d) + "if (NDS_HAS_SPSR) { "
                    "runtime_exception_return(w & ~1u); return; } ");
            }
            dirty_ |= list & 0x7FFFu;
            if (b.writeback) dirty_ |= 1u << b.rn;
            const bool ret = b.rn == 13 || b.rn == 11;
            jump_value("w", true, ret, false);
        }
    } else {
        put(fmt("STM_AT(%s, %u) ", at.c_str(), n));
        unsigned k = 0;
        for (unsigned r = 0; r < 16; ++r) {
            if (!(list >> r & 1u)) continue;
            // A base that is not the lowest register stores its new value.
            const bool wb = b.writeback && r == b.rn && (list & ((1u << r) - 1u));
            const std::string val = r == 15 ? hex(pc_value)
                : wb ? moved : fmt("r%u", r);
            put(fmt("nds_sw(m, %u, %s); ", k++, val.c_str()));
        }
        put(fmt("STM_END(%u) ", n));
        if (b.writeback) put(fmt("r%u = ", b.rn) + moved + "; ");
    }
    put("}\n");
}

void Emitter::multiply(const Instr& i) {
    const unsigned d = i.rd, n = i.rn, m = i.rm, s = i.rs;
    auto half = [](unsigned r, bool top) {
        return fmt(top ? "(int32_t)(int16_t)(r%u >> 16)" : "(int32_t)(int16_t)r%u", r);
    };
    const std::string xy = half(m, i.mul_x_top) + " * " + half(s, i.mul_y_top);
    const std::string wy = fmt("(int64_t)(int32_t)r%u * ", m) + half(s, i.mul_y_top);
    std::string wide;
    switch (i.op) {
        case IrOp::MUL: case IrOp::MLA:
            put(fmt("r%u = r%u * r%u", d, m, s));
            if (i.op == IrOp::MLA) put(fmt(" + r%u", n));
            put(";");
            if (i.set_flags) put(fmt(" FNZ(r%u)", d));
            put("\n");
            return;
        case IrOp::UMULL: case IrOp::UMLAL:
            wide = fmt("(uint64_t)r%u * r%u", m, s);
            break;
        case IrOp::SMULL: case IrOp::SMLAL:
            wide = fmt("(uint64_t)((int64_t)(int32_t)r%u * (int32_t)r%u)", m, s);
            break;
        case IrOp::SMLALxy: wide = "(uint64_t)(int64_t)(" + xy + ")"; break;
        case IrOp::SMULxy:
            put(fmt("r%u = (uint32_t)(", d) + xy + ");\n");
            return;
        case IrOp::SMULWy:
            put(fmt("r%u = (uint32_t)((", d) + wy + ") >> 16);\n");
            return;
        case IrOp::SMLAxy: case IrOp::SMLAWy:
            put("{ const int64_t w = " +
                (i.op == IrOp::SMLAxy ? "(int64_t)(" + xy + ")" : "((" + wy + ") >> 16)") +
                fmt(" + (int32_t)r%u; r%u = (uint32_t)w; "
                    "if (w != (int32_t)w) g_cpu.cpsr |= CPSR_Q_BIT; }\n", n, d));
            return;
        default: {  // QADD family: Rm op sat(Rn or 2*Rn)
            const bool dbl = i.op == IrOp::QDADD || i.op == IrOp::QDSUB;
            const bool sub = i.op == IrOp::QSUB || i.op == IrOp::QDSUB;
            const std::string y = dbl ? fmt("nds_sat((int64_t)(int32_t)r%u * 2)", n)
                                      : fmt("(int64_t)(int32_t)r%u", n);
            put(fmt("{ const int64_t y = %s; r%u = (uint32_t)nds_sat("
                    "(int64_t)(int32_t)r%u %c y); }\n",
                    y.c_str(), d, m, sub ? '-' : '+'));
            return;
        }
    }
    put("{ uint64_t w = " + wide + "; ");
    if (i.op == IrOp::UMLAL || i.op == IrOp::SMLAL || i.op == IrOp::SMLALxy)
        put(fmt("w += (uint64_t)r%u << 32 | r%u; ", d, n));
    put(fmt("r%u = (uint32_t)w; r%u = (uint32_t)(w >> 32); ", n, d));
    if (i.set_flags && i.op != IrOp::SMLALxy)
        put("n = (uint32_t)(w >> 32); z = n | (uint32_t)w; ");
    put("}\n");
}

void Emitter::psr(const Instr& i) {
    if (i.op == IrOp::MRS) {
        put(fmt("r%u = %s;\n", i.rd,
                i.psr.spsr ? "runtime_mrs_spsr()" : "FLAGS"));
        return;
    }
    const std::string x = i.op2.kind == Op2::Kind::Imm
        ? hex(i.op2.imm_value) : reg(i.op2.shifted.rm, i);
    const unsigned mask = i.psr.mask;
    if (i.psr.spsr) {
        put("runtime_msr_spsr(" + x + fmt(", %uu);\n", mask));
        return;
    }
    if (!(mask & 7u)) {  // flags byte only
        if (mask) put("PF { const uint32_t x = " + x + "; g_cpu.cpsr = "
                      "(g_cpu.cpsr & 0x00FFFFFFu) | (x & 0xFF000000u); GF }\n");
        return;
    }
    // Same mode: a plain merge. Clearing I polls at the next instruction, so
    // that a queued IRQ is taken before the guest can mask it again.
    put("{ const uint32_t x = " + x + ", o = g_cpu.cpsr; ");
    if (mask == 1u) {
        put("if (NDS_LIKELY(((o ^ x) & 0x1Fu) == 0u && (o & 0x1Fu) != 0x10u)) "
            "g_cpu.cpsr = (o & ~0xDFu) | (x & 0xDFu); else { ");
    } else {
        put("{ ");
    }
    put(store(dirty_ | kFlags) + fmt("runtime_msr_cpsr(x, %uu); ", mask) + load() + "} ");
    if (mask & 1u) {
        const uint32_t to = i.pc + c_.step();
        dirty_ |= refs(i).def;
        put("if (o & ~g_cpu.cpsr & CPSR_I_BIT) ");
        if (here(to)) {
            put(fmt("goto Y_%X; ", to));
            polls_.insert(to);
        } else {
            put("g_nds_fast_limit = 0u; ");
        }
    }
    put("}\n");
}

void Emitter::track_returns(const Instr& i) {
    const uint32_t def = refs(i).def & 0x7FFFu;
    uint32_t in = ret_regs_ & ~def;
    if (i.op == IrOp::MOV && i.op2.kind == Op2::Kind::Shifted &&
        !i.op2.shifted.by_register && i.op2.shifted.type == ShiftType::LSL &&
        i.op2.shifted.imm_or_rs == 0 && i.op2.shifted.rm < 15 && i.rd < 15 &&
        (ret_regs_ >> i.op2.shifted.rm & 1u))
        in |= 1u << i.rd;
    if (i.op == IrOp::LDM && i.block.rn == 13) in |= i.block.reg_list & 0x7FFFu;
    if (i.op == IrOp::LDR && i.mem.rn == 13 && i.rd == 14) in |= kLr;
    ret_regs_ = in;
    if (def & kLr) {
        lr_const_ = 0;
        const bool pc_op = i.cond == Cond::AL && !i.set_flags && !i.thumb;
        if (pc_op && i.op == IrOp::MOV && i.op2.kind == Op2::Kind::Shifted &&
            i.op2.shifted.rm == 15 && !i.op2.shifted.by_register &&
            i.op2.shifted.imm_or_rs == 0)
            lr_const_ = i.pc + 8u;
        if (pc_op && i.op == IrOp::ADD && i.rn == 15 &&
            i.op2.kind == Op2::Kind::Imm)
            lr_const_ = i.pc + 8u + i.op2.imm_value;
    }
}

void Emitter::instr(const Instr& i) {
    const uint32_t ret = next(i);
    if (i.is_undefined) {
        put(store(dirty_) + fmt("PC(0x%Xu) runtime_unimplemented_op(\"undefined\", "
                                "0x%Xu); return;\n", i.pc, i.pc));
        return;
    }
    if (i.cond == Cond::NV) return;
    const uint32_t before = dirty_;
    const bool guarded = i.cond != Cond::AL;
    if (guarded) put("if (" + cond(i.cond) + ") { ");
    const uint32_t def = refs(i).def;
    if (def & kFlags) { cmp_a_.clear(); cmp_b_.clear(); }
    const bool jumps_with_link = lr_const_ == ret && !guarded;
    if (is_dp(i.op)) {
        if (is_test(i.op) || i.rd != 15) dirty_ |= def;
        const bool link = i.rd == 15 && jumps_with_link && !i.set_flags &&
                          i.op == IrOp::MOV;
        if (link) {
            std::string none;
            linked("(" + op2(i, &none) + ") & ~3u", ret);
        } else {
            data(i);
        }
    } else if (is_load(i.op) || is_store(i.op) || i.op == IrOp::LDRD ||
               i.op == IrOp::STRD) {
        dirty_ |= def;
        if (i.rd == 15 && is_load(i.op) && jumps_with_link && i.mem.pre_indexed &&
            !i.mem.writeback) {
            const std::string b = reg(i.mem.rn, i);
            put("{ uint32_t w; LD32(w, " + b + (i.mem.add ? " + " : " - ") +
                offset(i) + ") ");
            linked("w", ret);
            put("}\n");
        } else {
            memory(i);
        }
    } else switch (i.op) {
        case IrOp::B:
            put(fmt("cy += %uu; ", kTaken));
            go(i.branch_target, i.pc);
            break;
        case IrOp::BL:
            put(fmt("cy += %uu; ", kTaken));
            call("", true, i.branch_target | (i.thumb ? 1u : 0u), ret, false);
            break;
        case IrOp::BLX_imm:
            put(fmt("cy += %uu; ", kTaken));
            call("", true, i.branch_target | 1u, ret, true);
            break;
        case IrOp::BLX_reg:
            put(fmt("cy += %uu; ", kTaken));
            call(reg(i.rm, i), false, 0, ret, false);
            break;
        case IrOp::BL_prefix:
            dirty_ |= kLr;
            put(fmt("r14 = 0x%Xu;\n", i.branch_target));
            break;
        case IrOp::BL_suffix: {
            put(fmt("cy += %uu; ", kTaken));
            const auto prev = c_.code.find(i.pc - 2u);
            if (here(i.pc - 2u) && prev != c_.code.end() &&
                prev->second.op == IrOp::BL_prefix && !labels_.count(i.pc)) {
                uint32_t t = prev->second.branch_target + i.swi_imm;
                t = i.branch_exchange ? t & ~3u : t | 1u;
                call("", true, t, ret, i.branch_exchange);
            } else {
                call(fmt("(r14 + 0x%Xu) ", i.swi_imm) +
                         (i.branch_exchange ? "& ~3u" : "| 1u"),
                     false, 0, ret, false);
            }
            break;
        }
        case IrOp::BX:
            put(fmt("cy += %uu; ", kTaken));
            if (jumps_with_link && i.rm != 14)
                linked(reg(i.rm, i), ret);
            else
                jump_value(reg(i.rm, i), true, ret_regs_ >> i.rm & 1u, i.rm != 14);
            break;
        case IrOp::LDM: case IrOp::STM: {
            const bool to_pc = writes_pc(i);
            const bool user = i.block.s_bit && !to_pc;
            const uint32_t was = dirty_;
            if (!user && !to_pc) dirty_ |= def;
            block(i);
            if (user) dirty_ = def;
            if (to_pc) dirty_ = was;
            break;
        }
        case IrOp::MUL: case IrOp::MLA: case IrOp::UMULL: case IrOp::UMLAL:
        case IrOp::SMULL: case IrOp::SMLAL: case IrOp::SMULxy:
        case IrOp::SMLAxy: case IrOp::SMULWy: case IrOp::SMLAWy:
        case IrOp::SMLALxy: case IrOp::QADD: case IrOp::QSUB:
        case IrOp::QDADD: case IrOp::QDSUB:
            dirty_ |= def;
            multiply(i);
            break;
        case IrOp::CLZ:
            dirty_ |= def;
            put(fmt("r%u = nds_clz(r%u);\n", i.rd, i.rm));
            break;
        case IrOp::SWP: case IrOp::SWPB: {
            dirty_ |= def;
            const bool w = i.op == IrOp::SWP;
            put(fmt("{ const uint32_t ea = r%u, x = r%u; uint32_t w; %s(w, ea) "
                    "%s(ea, x) r%u = w; }\n", i.rn, i.rm, w ? "LD32" : "LDU8",
                    w ? "ST32" : "ST8", i.rd));
            break;
        }
        case IrOp::MRS: case IrOp::MSR:
            psr(i);
            dirty_ |= def;
            break;
        case IrOp::MCR: {
            if (cache_op(i)) { put(";\n"); break; }
            const auto& p = i.coproc;
            put(fmt("PC(0x%Xu) CYP runtime_coproc_write(%uu, %uu, %uu, %uu, %uu, ",
                    ret, p.cp_num, p.op1, p.crn, p.crm, p.op2) +
                (i.rd == 15 ? hex(i.pc + 12u) : reg(i.rd, i)) + "); CYG ");
            if (here(ret)) {
                put(fmt("if (DUE) goto Y_%X;\n", ret));
                polls_.insert(ret);
            } else {
                put("\n");
            }
            break;
        }
        case IrOp::MRC: {
            const auto& p = i.coproc;
            dirty_ |= def;
            put(fmt("{ CYP const uint32_t x = runtime_coproc_read(%uu, %uu, %uu, "
                    "%uu, %uu); ", p.cp_num, p.op1, p.crn, p.crm, p.op2));
            if (i.rd == 15) put("PF g_cpu.cpsr = (g_cpu.cpsr & 0x0FFFFFFFu) | "
                                "(x & 0xF0000000u); GF }\n");
            else put(fmt("r%u = x; }\n", i.rd));
            break;
        }
        case IrOp::CDP: {
            const auto& p = i.coproc;
            put(fmt("CYP runtime_coproc_cdp(%uu, %uu, %uu, %uu, %uu);\n",
                    p.cp_num, p.op1, p.crn, p.crm, p.op2));
            break;
        }
        case IrOp::PLD: put(";\n"); break;
        case IrOp::SWI:
            sync();
            put(fmt("PC(0x%Xu) if (nds_region_swi(0x%Xu)) return; ", ret, i.swi_imm) +
                load() + "\n");
            break;
        default:
            put(store(dirty_) + fmt("PC(0x%Xu) runtime_unimplemented_op(\"%s\", "
                "0x%Xu); return;\n", i.pc, armv4t::ir_op_name(i.op), i.pc));
            break;
    }
    if (guarded) {
        put("}\n");
        dirty_ |= before;
    }
    if (is_call(i) || i.op == IrOp::SWI) ret_regs_ = 0, lr_const_ = 0;
    else track_returns(i);
}

std::string Emitter::run() {
    labels_.insert(r_.entries.begin(), r_.entries.end());
    bool calls = false;
    for (uint32_t pc : r_.pcs) {
        const Instr& i = c_.code.at(pc);
        const Refs x = refs(i);
        used_ |= x.use | x.def;
        if (is_call(i)) used_ |= kLr;
        if (const RegionHookSite* h = c_.hook(pc)) {
            calls = true;
            labels_.insert(pc);
            for (const ConfigHook* k : {h->before, h->after}) {
                if (!k) continue;
                for (HookAction a : {k->action, k->on_true, k->on_false}) {
                    if (a == HookAction::Return) used_ |= kLr;
                    if (a == HookAction::Jump && here(k->jump_address))
                        labels_.insert(k->jump_address);
                }
            }
            if (h->after && here(next(i))) labels_.insert(next(i));
        }
        if (i.op == IrOp::B && here(i.branch_target)) labels_.insert(i.branch_target);
        if ((is_call(i) || polls_after(i) || i.op == IrOp::SWI) && here(next(i)))
            labels_.insert(next(i));
        // Computed jumps other than returns go through the entry switch first.
        const bool computed =
            (is_dp(i.op) && writes_pc(i) &&
             !(i.op == IrOp::MOV && i.op2.kind == Op2::Kind::Shifted &&
               i.op2.shifted.rm == 14)) ||
            (is_load(i.op) && i.rd == 15 && i.mem.rn != 13) ||
            (i.op == IrOp::BX && i.rm != 14);
        if (computed && r_.entries.size() > 1u) table_ = true;
        calls = calls || is_call(i) || i.op == IrOp::SWI || computed ||
                (i.op == IrOp::B && (!here(i.branch_target) || i.branch_target <= pc));
        if (!stops(i) && !here(next(i))) calls = true;
    }
    used_ &= ~0x8000u;
    solve();

    std::string temps;
    std::string head = fmt("void %s(void) {\n", r_.name.c_str());
    if (calls) head += "ENTRY_POLL\n";
    head += "uint64_t cy; ";
    for (unsigned r = 0; r < 15; ++r)
        if (used_ & (1u << r)) head += fmt("uint32_t r%u; ", r);
    if (used_ & kFlags) head += "uint32_t n, z, c, v; ";
    if (table_) head += "uint32_t jt; ";
    std::string enter = "\n" + load() + "\n";
    if (r_.entries.size() > 1u) {
        enter += "switch (g_cpu.R[15]) {\n";
        for (std::size_t k = 1; k < r_.entries.size(); ++k)
            enter += fmt("case 0x%Xu: goto L_%X;\n", r_.entries[k], r_.entries[k]);
        enter += "default: break;\n}\n";
    }
    if (r_.entries.front() != r_.pcs.front())
        enter += fmt("goto L_%X;\n", r_.entries.front());

    bool falls = false;
    uint32_t block_cost_done = 0;
    for (std::size_t k = 0; k < r_.pcs.size(); ++k) {
        const uint32_t pc = r_.pcs[k];
        const Instr& i = c_.code.at(pc);
        if (labels_.count(pc) || !falls) {
            put(fmt("L_%X:;\n", pc));
            dirty_ = in_dirty_[pc];
            cmp_a_.clear(); cmp_b_.clear();
            ret_regs_ = kLr;
            lr_const_ = 0;
            block_cost_done = 0;
        }
        if (block_cost_done == 0) {
            // The whole straight line up to the next label is charged here.
            uint32_t total = 0, end = pc;
            for (std::size_t j = k; j < r_.pcs.size(); ++j) {
                const Instr& s = c_.code.at(r_.pcs[j]);
                if (j != k && labels_.count(s.pc)) break;
                total += cost(s, c_.in.arm7);
                end = s.pc;
                if (stops(s)) break;
            }
            block_cost_done = end;
            put(fmt("cy += %uu;\n", total));
        }
        put(fmt("/* %X %s */\n", pc, armv4t::format_ir(i).c_str()));
        const RegionHookSite* h = c_.hook(pc);
        if (h && h->before) hook(*h->before, pc);
        if (i.set_flags && is_dp(i.op) && !is_logic(i.op))
            temps += fmt("uint32_t a%X, b%X; ", pc, pc);
        instr(i);
        if (h && h->after) {
            cmp_a_.clear(); cmp_b_.clear();
            hook(*h->after, pc);
        }
        falls = !stops(i);
        if (falls && !here(next(i))) {
            leave(next(i));
            falls = false;
        }
    }
    std::string tail;
    for (uint32_t t : polls_)
        tail += fmt("Y_%X: ", t) + store(in_dirty_[t]) + fmt("PC(0x%Xu) if (nds_region_poll()) return; ", t) + load() +
            fmt("goto L_%X;\n", t);
    if (table_) {
        tail += "JT: switch (jt) {\n";
        for (uint32_t e : r_.entries)
            tail += fmt("case 0x%Xu: if (DUE) goto JX; goto L_%X;\n",
                        e | (c_.thumb ? 1u : 0u), e);
        tail += "default: break;\n}\nJX: " + store(table_dirty_) +
                fmt("SETPCX(jt, %uu) RTAILI(jt)\n", c_.thumb ? 1u : 0u);
    }
    return head + temps + enter + o_ + tail + "}\n\n";
}

// ── The bank ────────────────────────────────────────────────────────────

class Bank {
public:
    explicit Bank(const RegionBankInput& in) : in_(in), ctx_{in, {}, {}, {}, {}, {}, false} {}
    bool run();

private:
    const RegionBankInput& in_;
    BankCtx ctx_;
    std::vector<Function> f_;
    std::vector<Block> blocks_;
    std::unordered_set<uint64_t> entries_;

    static uint32_t source(const Function& f) {
        return f.source_addr ? f.source_addr : f.addr;
    }
    bool decode(uint32_t src, uint32_t pc, bool thumb, Instr* out) const {
        const uint32_t w = thumb ? 2u : 4u;
        if (src < in_.image_base || uint64_t{src - in_.image_base} + w > in_.image_size)
            return false;
        const uint8_t* p = in_.image + (src - in_.image_base);
        *out = thumb
            ? armv4t::ThumbDecoder::decode(static_cast<uint16_t>(p[0] | p[1] << 8), pc)
            : armv4t::ArmDecoder::decode(uint32_t{p[0]} | uint32_t{p[1]} << 8 |
                                         uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24, pc);
        return true;
    }
    template <typename Fn> void each(const Function& f, Fn&& fn) const {
        const bool thumb = f.mode == CpuMode::Thumb;
        const uint32_t step = thumb ? 2u : 4u;
        for (uint32_t pc = f.addr; pc < f.end_addr; pc += step) {
            Instr i;
            if (!decode(source(f) + (pc - f.addr), pc, thumb, &i)) break;
            fn(i);
        }
    }
    void split_long();
    void plan_blocks();
    void find_entries();
    std::vector<Region> regions(const Block& b);
};

// A lookup can only snapshot a few pages, so no function is longer than that.
void Bank::split_long() {
    std::vector<Function> out;
    for (Function f : in_.functions) {
        const uint32_t src = source(f);
        unsigned part = 0;
        while (f.end_addr - f.addr > kMaxBlockBytes) {
            Function p = f;
            uint32_t end = f.addr + kMaxBlockBytes / 2u;
            Instr i;
            if (f.mode == CpuMode::Thumb &&
                decode(source(f) + (end - 2u - f.addr), end - 2u, true, &i) &&
                i.op == IrOp::BL_prefix) end += 2u;
            p.end_addr = end;
            out.push_back(p);
            f.name += fmt("_part_%u", ++part);
            if (f.source_addr) f.source_addr = src + (end - p.addr);
            f.addr = end;
        }
        out.push_back(f);
    }
    std::stable_sort(out.begin(), out.end(), [](const Function& a, const Function& b) {
        const uint32_t x = source(a), y = source(b);
        if (x != y) return x < y;
        if (a.addr != b.addr) return a.addr < b.addr;
        return a.mode < b.mode;
    });
    f_ = std::move(out);
}

void Bank::plan_blocks() {
    std::unordered_map<uint64_t, unsigned> count;
    for (const Function& f : f_) ++count[key(f.addr, f.mode == CpuMode::Thumb)];
    auto open = [&](const Function& f) {
        return in_.coalesce && f.end_addr > f.addr &&
               count[key(f.addr, f.mode == CpuMode::Thumb)] == 1u;
    };
    // Neighbours within a page, as the per-instruction emitter coalesces. An
    // address an earlier bank owns too is no obstacle: that bank is entered
    // there only while its bytes are live, and so are this block's, which
    // makes them the same code.
    for (std::size_t a = 0; a < f_.size();) {
        const Function& h = f_[a];
        Block b{a, a + 1u, h.addr, h.end_addr, source(h) - h.addr,
                h.mode == CpuMode::Thumb};
        while (open(h) && b.last < f_.size()) {
            const Function& n = f_[b.last];
            if (n.addr != b.hi || n.mode != h.mode || source(n) - n.addr != b.delta ||
                (n.addr >> 12) != (h.addr >> 12) || !open(n) ||
                n.end_addr - b.lo > kMaxBlockBytes)
                break;
            b.hi = n.end_addr;
            ++b.last;
        }
        a = b.last;
        blocks_.push_back(b);
    }
    // Neighbours a branch or a fall-through crosses between, over a literal
    // pool or a page boundary: code of one guest function. The pool becomes
    // part of the validated bytes.
    std::vector<Block> out;
    auto crosses = [&](const Block& a, const Block& b) {
        bool found = false;
        auto scan = [&](const Block& from, const Block& to) {
            for (std::size_t k = from.first; k < from.last && !found; ++k)
                each(f_[k], [&](const Instr& i) {
                    if (i.op == IrOp::B && !i.is_undefined &&
                        i.branch_target >= to.lo && i.branch_target < to.hi)
                        found = true;
                });
        };
        if (a.hi == b.lo) {
            Instr i;
            const uint32_t step = a.thumb ? 2u : 4u;
            if (decode(a.hi - step + a.delta, a.hi - step, a.thumb, &i) && !stops(i))
                return true;
        }
        scan(a, b);
        if (!found) scan(b, a);
        return found;
    };
    for (const Block& b : blocks_) {
        if (!out.empty()) {
            Block& p = out.back();
            if (p.thumb == b.thumb && p.delta == b.delta && b.lo >= p.hi &&
                b.lo - p.hi <= kMaxBridgedGap && b.hi - p.lo <= kMaxBlockBytes &&
                open(f_[p.first]) && open(f_[b.first]) &&
                crosses(p, b)) {
                p.hi = b.hi;
                p.last = b.last;
                continue;
            }
        }
        out.push_back(b);
    }
    blocks_ = std::move(out);
}

// `add pc, pc, rN, lsl #k` into code after it: a table of branches, or an
// unrolled loop (the divisions), entered at the start of any repetition or
// just past the last one. `at(pc, &i)` decodes; the targets go to `out`.
template <typename At, typename Out>
void ladder_targets(uint32_t pc, At&& at, Out&& out) {
    constexpr uint32_t kLimit = 1024u;
    Instr s;
    uint32_t t = pc + 8u;
    if (at(t, &s) && s.op == IrOp::B && s.cond == Cond::AL) {
        for (; t < pc + kLimit && at(t, &s) && s.op == IrOp::B && s.cond == Cond::AL;
             t += 4u)
            out(t);
        return;
    }
    for (uint32_t step = 4u; step <= 32u; step += 4u) {
        uint32_t same = 0;
        for (Instr a, b; same < kLimit && at(t + same, &a) &&
                         at(t + same + step, &b) && !stops(a) && a.raw == b.raw;)
            same += 4u;
        if (same < 3u * step) continue;
        for (uint32_t k = 0; k <= same + step; k += step) out(t + k);
        return;
    }
}

// Every address guest code may be entered at other than by falling into it.
void Bank::find_entries() {
    for (const Function& f : f_) {
        const bool thumb = f.mode == CpuMode::Thumb;
        entries_.insert(key(f.addr, thumb));
        for (uint32_t t : f.direct_branch_targets) entries_.insert(key(t & ~1u, thumb));
        uint32_t prefix = 0;
        each(f, [&](const Instr& i) {
            if (i.is_undefined) return;
            const uint32_t nx = i.pc + (thumb ? 2u : 4u);
            switch (i.op) {
                case IrOp::B: {
                    const uint32_t t = i.branch_target;
                    // Within the function only backward ones are polled at.
                    if (t < f.addr || t >= f.end_addr || t <= i.pc)
                        entries_.insert(key(t, thumb));
                    break;
                }
                case IrOp::BL: entries_.insert(key(i.branch_target, thumb)); break;
                case IrOp::BLX_imm: entries_.insert(key(i.branch_target, true)); break;
                case IrOp::BL_prefix: prefix = i.branch_target; break;
                case IrOp::BL_suffix:
                    if (prefix) {
                        const uint32_t t = prefix + i.swi_imm;
                        entries_.insert(i.branch_exchange ? key(t & ~3u, false)
                                                          : key(t, true));
                    }
                    break;
                default: break;
            }
            if (i.op != IrOp::BL_prefix) prefix = 0;
            if (is_call(i) || i.op == IrOp::SWI || polls_after(i))
                entries_.insert(key(nx, thumb));
            // Addresses made from PC: return pads, jump ladders.
            if (is_dp(i.op) && !is_test(i.op) && i.rn == 15 &&
                i.op2.kind == Op2::Kind::Imm && (i.op == IrOp::ADD || i.op == IrOp::SUB)) {
                const uint32_t pc = thumb ? (i.pc + 4u) & ~3u : i.pc + 8u;
                const uint32_t t = i.op == IrOp::ADD ? pc + i.op2.imm_value
                                                     : pc - i.op2.imm_value;
                entries_.insert(key(t & ~1u, thumb || (t & 1u)));
                // A saved context's PC, resumed with `subs pc, lr, #4`.
                if (!thumb && !(t & 3u)) entries_.insert(key(t - 4u, false));
            }
            if (i.op == IrOp::MOV && i.op2.kind == Op2::Kind::Shifted &&
                i.op2.shifted.rm == 15 && !i.op2.shifted.by_register)
                entries_.insert(key(i.pc + (thumb ? 4u : 8u), thumb));
            if (i.op == IrOp::ADD && i.rd == 15 && i.rn == 15 && !thumb)
                ladder_targets(i.pc,
                    [&](uint32_t t, Instr* s) {
                        return decode(source(f) + (t - f.addr), t, false, s) &&
                               !s->is_undefined;
                    },
                    [&](uint32_t t) { entries_.insert(key(t, false)); });
        });
    }
    // Code pointers kept as data.
    for (std::size_t o = 0; o + 4u <= in_.image_size; o += 4u) {
        const uint8_t* p = in_.image + o;
        const uint32_t w = uint32_t{p[0]} | uint32_t{p[1]} << 8 |
                           uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24;
        if (w & 1u) entries_.insert(key(w & ~1u, true));
        else if (!(w & 3u)) entries_.insert(key(w, false));
    }
    for (const auto& [at, site] : in_.hooks)
        for (const ConfigHook* h : {site.before, site.after})
            if (h && h->jump_address) {
                entries_.insert(key(h->jump_address, at & 1u));
                // The hook may call guest code this way, with LR = its own
                // address: the call comes back here from the dispatcher.
                entries_.insert(at);
            }
}

std::vector<Region> Bank::regions(const Block& b) {
    ctx_.thumb = b.thumb;
    ctx_.code.clear();
    ctx_.entry_fn.clear();
    for (std::size_t k = b.first; k < b.last; ++k)
        each(f_[k], [&](const Instr& i) { ctx_.code[i.pc] = i; });
    const uint32_t step = ctx_.step();
    std::unordered_map<uint32_t, uint32_t> parent;
    auto root = [&](uint32_t x) {
        while (parent[x] != x) x = parent[x] = parent[parent[x]];
        return x;
    };
    std::vector<uint32_t> work;
    auto reach = [&](uint32_t pc, uint32_t from) {
        if (!ctx_.code.count(pc)) return;
        if (parent.emplace(pc, pc).second) work.push_back(pc);
        if (from != ~0u) {
            const uint32_t x = root(pc), y = root(from);
            if (x != y) parent[std::max(x, y)] = std::min(x, y);
        }
    };
    for (const auto& [pc, i] : ctx_.code)
        if (entries_.count(key(pc, b.thumb))) reach(pc, ~0u);
    while (!work.empty()) {
        const uint32_t pc = work.back();
        work.pop_back();
        const Instr& i = ctx_.code.at(pc);
        if (i.op == IrOp::B && i.cond != Cond::NV) reach(i.branch_target, pc);
        if (const RegionHookSite* h = ctx_.hook(pc))
            for (const ConfigHook* k : {h->before, h->after})
                if (k && (k->action == HookAction::Jump || k->on_true == HookAction::Jump ||
                          k->on_false == HookAction::Jump))
                    reach(k->jump_address, pc);
        if (!stops(i)) reach(pc + step, pc);
        else if (i.op != IrOp::B && !i.is_undefined && !b.thumb) {
            const auto was = ctx_.code.find(pc - 4u);  // mov lr, pc; <jump>
            if (was != ctx_.code.end() && was->second.op == IrOp::MOV &&
                was->second.rd == 14 && was->second.op2.kind == Op2::Kind::Shifted &&
                was->second.op2.shifted.rm == 15)
                reach(pc + 4u, pc);
        }
        if (i.op == IrOp::ADD && i.rd == 15 && i.rn == 15 && !b.thumb)
            ladder_targets(pc,
                [&](uint32_t t, Instr* s) {
                    const auto f = ctx_.code.find(t);
                    if (f == ctx_.code.end()) return false;
                    *s = f->second;
                    return true;
                },
                [&](uint32_t t) { reach(t, pc); });
    }
    std::map<uint32_t, Region> by_root;
    for (const auto& [pc, i] : ctx_.code) {
        if (!parent.count(pc)) continue;
        Region& r = by_root[root(pc)];
        r.pcs.push_back(pc);
        // A backward target is polled at even when only this block's other
        // functions branch to it.
        if (entries_.count(key(pc, b.thumb))) r.entries.push_back(pc);
    }
    std::vector<Region> out;
    for (auto& [at, r] : by_root) {
        r.lo = r.pcs.front();
        r.name = fmt("%s_r_%08X", in_.bank.c_str(), r.lo);
        if (b.delta) r.name += fmt("_%08X", r.lo + b.delta);
        if (b.thumb) r.name += "t";
        for (uint32_t e : r.entries) ctx_.entry_fn[e] = r.name;
        out.push_back(std::move(r));
    }
    return out;
}

bool write_file(const std::string& path, const std::string& text) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) { std::fprintf(stderr, "cannot write %s\n", path.c_str()); return false; }
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return std::fclose(f) == 0 && ok;
}

bool Bank::run() {
    split_long();
    plan_blocks();
    find_entries();
    const unsigned shards = std::max(1u, in_.shards);
    const std::string banner = "/* AUTO-GENERATED by nds_recompile. DO NOT EDIT. */\n";
    std::vector<std::string> body(shards), decl(shards);
    std::vector<std::vector<const ConfigHook*>> hooks(shards);
    std::vector<std::set<std::string>> names(shards);
    std::string bytes, checks;
    struct Row { uint32_t addr; bool thumb; std::string fn; std::size_t check; };
    std::vector<Row> rows;
    std::string header;
    std::size_t region_count = 0, instr_count = 0, hook_count = 0;
    std::set<std::string> taken;
    for (std::size_t k = 0; k < blocks_.size(); ++k) {
        const Block& b = blocks_[k];
        const uint64_t src = uint64_t{b.lo} + b.delta;
        const uint64_t off = static_cast<uint32_t>(src) - in_.image_base;
        if (static_cast<uint32_t>(src) < in_.image_base ||
            off + (b.hi - b.lo) > in_.image_size) {
            std::fprintf(stderr, "[regions] 0x%08X: source outside the image\n", b.lo);
            return false;
        }
        const unsigned shard = std::min<uint64_t>(
            shards - 1u, off * shards / std::max<std::size_t>(1u, in_.image_size));
        std::vector<Region> rs = regions(b);
        ctx_.hook_names = names[shard];
        ctx_.hooks_used.clear();
        for (Region& r : rs) {
            if (!taken.insert(r.name).second) continue;  // a duplicate copy
            decl[shard] += "void " + r.name + "(void);\n";
            header += "void " + r.name + "(void);\n";
            body[shard] += fmt("/* 0x%08X %s, %zu instructions */\n", r.lo,
                               b.thumb ? "thumb" : "arm", r.pcs.size());
            body[shard] += Emitter(ctx_, r).run();
            for (uint32_t e : r.entries) rows.push_back({e, b.thumb, r.name, k});
            ++region_count;
            instr_count += r.pcs.size();
            for (uint32_t pc : r.pcs)
                if (const RegionHookSite* h = ctx_.hook(pc))
                    hook_count += (h->before != nullptr) + (h->after != nullptr);
        }
        names[shard] = ctx_.hook_names;
        hooks[shard].insert(hooks[shard].end(), ctx_.hooks_used.begin(),
                            ctx_.hooks_used.end());
        if (!in_.validate) continue;
        const std::string sym = fmt("g_validation_%s__%zu", in_.bank.c_str(), k);
        bytes += "static const uint8_t " + sym + "_bytes[] = {";
        for (uint32_t j = 0; j < b.hi - b.lo; ++j)
            bytes += fmt("%s0x%02Xu,", j & 15u ? "" : "\n    ", in_.image[off + j]);
        bytes += "\n};\n\n";
        checks += fmt("static const NdsStaticValidation %s = {0x%08Xu, %uu, %s_bytes, 0, 0u};\n\n",
                      sym.c_str(), b.lo, b.hi - b.lo, sym.c_str());
    }
    std::size_t wanted = 0;
    for (const auto& h : in_.hooks)
        wanted += (h.second.before != nullptr) + (h.second.after != nullptr);
    if (hook_count < wanted) {
        std::fprintf(stderr, "[regions] bank '%s': %zu of %zu hooks landed on "
                     "reachable code\n", in_.bank.c_str(), hook_count, wanted);
        return false;
    }
    for (unsigned s = 0; s < shards; ++s) {
        std::string t = banner + "#include \"region_runtime.h\"\n\n";
        for (const ConfigHook* h : hooks[s]) {
            t += std::string("extern ") + (h->returns_bool ? "bool " : "void ") + h->name + "(";
            for (std::size_t a = 0; a < h->registers.size(); ++a)
                t += a ? ", uint32_t*" : "uint32_t*";
            t += h->registers.empty() ? "void);\n" : ");\n";
        }
        t += decl[s] + "\n" + body[s];
        const std::string file = shards > 1u ? fmt("%s_%02u.c", in_.bank.c_str(), s)
                                             : in_.bank + ".c";
        if (!write_file(in_.out_dir + "/" + file, t)) return false;
    }
    std::string guard = in_.bank + "_H";
    for (char& ch : guard) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (!write_file(in_.out_dir + "/" + in_.bank + ".h",
                    banner + "#ifndef " + guard + "\n#define " + guard + "\n" + header +
                        "#endif\n"))
        return false;
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.addr != b.addr) return a.addr < b.addr;
        if (a.thumb != b.thumb) return a.thumb < b.thumb;
        return a.fn < b.fn;
    });
    rows.erase(std::unique(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        return a.addr == b.addr && a.thumb == b.thumb; }), rows.end());
    std::string t = banner + "/* execution profile: ndsrecomp-regions */\n"
        "#include \"runtime_arm.h\"\n#include \"" + in_.bank + ".h\"\n\n" + bytes + checks +
        "const NdsDispatchEntry g_dispatch_" + in_.bank + "[] = {\n";
    for (const Row& r : rows)
        t += fmt("    {0x%08Xu, %uu, %s, ", r.addr, r.thumb ? 1u : 0u, r.fn.c_str()) +
             (in_.validate ? fmt("&g_validation_%s__%zu},\n", in_.bank.c_str(), r.check)
                           : std::string("0},\n"));
    t += fmt("};\nconst unsigned g_dispatch_%s_len = %zuu;\n", in_.bank.c_str(), rows.size());
    if (!write_file(in_.out_dir + "/" + in_.bank + "_dispatch.c", t)) return false;
    std::printf("\n[emit] bank '%s': %zu regions, %zu instructions, %zu blocks, "
                "%zu entries, %zu hooks (%u body shards)\n", in_.bank.c_str(),
                region_count, instr_count, blocks_.size(), rows.size(), hook_count, shards);
    return true;
}

}  // namespace

bool nds_emit_region_bank(const RegionBankInput& in) { return Bank(in).run(); }
