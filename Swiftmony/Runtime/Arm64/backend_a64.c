/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Sylirre */
/* Swiftmony: single-page chaining, scheduler deadlines, guest-only data TLB,
 * interpreter exits for indirect jumps, Apple ARM64 feature selection. */
/* AArch64 code generator (same-ISA host). Conventions in generated code:
 *   x27 = JitEnv*, x28 = CPU*        (callee-saved, survive helper calls)
 *   x3                               data translation index mask
 *   x4                               code base, memory descriptor on helper calls
 *   x5                               guest SP across chained blocks
 *   x6-x8                            targets, ITLB, DTLB (caller-saved)
 *   x16/x17                          emitter scratch (IP0/IP1)
 *   x24 = guest page base            survives calls and same-page branches
 *   x25 = limit, x26 = icount        scheduler state for the current chain
 *   x19-x22                          guest x0-x3 across chained blocks
 *   x23                              checked stack base or allocatable
 *   x9-x15                           allocatable pool (guest values)
 *
 * Guest NZCV maps 1:1 onto host NZCV: S-ops emit native ADDS/SUBS/ANDS and
 * consumers use native B.cond/CSEL/CCMP. Because MRS reads NZCV without
 * destroying it, materializing the architectural c->nzcv costs two
 * instructions and never forces the memory-condition path the way it does
 * on x86 — flags are stored to the CPU struct whenever the next op is not a
 * consumer, and again (cheaply) before chainable exits. */
#include "ir.h"

#ifdef __aarch64__

#include <stdlib.h>
#include <string.h>
enum { FL_MEM, FL_HOST };

enum { REG_MASK = 3, REG_CODE = 4, REG_SP = 5, REG_TARGETS = 6, REG_ITLB = 7, REG_DTLB = 8,
       REG_PAGE = 24, REG_LIMIT = 25, REG_COUNT = 26 };
enum { RESIDENT = 4 };
static const u8 pool[] = { 23, 9, 10, 11, 12, 13, 14, 15 };
#define POOL_N ((int)sizeof pool)
#define HREG_N 32

#define OFF_X(n)   ((s32)(offsetof(CPU, x) + 8 * (n)))
#define OFF_SP     ((s32)offsetof(CPU, sp_el))
#define OFF_PC     ((s32)offsetof(CPU, pc))
#define OFF_NZCV   ((s32)offsetof(CPU, nzcv))
#define OFF_ICOUNT ((s32)offsetof(CPU, icount))

/* A memory miss, FP fallback or taken guard needs the allocator state at the branch.
 * Only the side path writes the dirty values to their homes. */
typedef struct {
    const IROp *op;
    u8 *branch;
    const u8 *resume;
    union {
        s64 lo;              /* lowest displacement of a memory run */
        u8 *mode_guard;      /* optional FP rounding-mode check */
    };
    int count, fl, write;
    s8 v2h[VREG_N], vv2h[32];
    u8 dirty[VREG_N], vdirty[32];
} DeferredExit;

typedef struct BE {
    DeferredExit *next_exit;
    Emit *e;
    JitEnv *env;
    JBlock *b;
    s8  v2h[VREG_N];
    u8  h2v[HREG_N];
    u8  dirty[VREG_N];
    u32 lru[HREG_N];
    u32 stamp;
    int fl;
    int stack_end;
    s64 stack_lo;
    /* guest V-register cache: host v18-v29 (v0-v3/v16-v17 stay recipe
     * scratch; v8-v15 are AAPCS callee-saved and the thunks don't save
     * them) */
    s8  vv2h[32];
    u8  vh2v[32];               /* 32 = free */
    u8  vdirty[32];
    u32 vlru[32];
} BE;

/* ---- raw emission ---- */

static void ei(Emit *e, u32 insn) {
    if (UNLIKELY(e->rw_end - e->rw < 4)) { e->overflow = 1; return; }
    memcpy(e->rw, &insn, 4);
    e->rw += 4; e->rx += 4;
}

/* forward label: returns rw position of a branch to patch via *_here */
static u8 *b_fwd(Emit *e) { u8 *p = e->rw; ei(e, 0x14000000u); return p; }
static u8 *cbz_fwd(Emit *e, int w, unsigned rt) {
    u8 *p = e->rw;
    ei(e, ((u32)w << 31) | 0x34000000u | rt);
    return p;
}
static u8 *cbnz_fwd(Emit *e, int w, unsigned rt) {
    u8 *p = e->rw;
    ei(e, ((u32)w << 31) | 0x35000000u | rt);
    return p;
}
static u8 *bcond_fwd(Emit *e, unsigned cond) {
    u8 *p = e->rw;
    ei(e, 0x54000000u | cond);
    return p;
}
static void fwd_here(Emit *e, u8 *p) {
    if (!p || e->overflow) return;
    u32 insn;
    memcpy(&insn, p, 4);
    s64 off = (e->rw - p) >> 2;
    if ((insn & 0x7C000000u) == 0x14000000u)        /* B */
        insn |= ((u32)off & 0x03FFFFFFu);
    else if ((insn & 0x7E000000u) == 0x36000000u)   /* TBZ/TBNZ: imm14 */
        insn |= (((u32)off & 0x3FFFu) << 5);
    else if ((insn & 0x7E000000u) == 0x34000000u)   /* CBZ/CBNZ */
        insn |= (((u32)off & 0x7FFFFu) << 5);
    else                                            /* B.cond */
        insn |= (((u32)off & 0x7FFFFu) << 5);
    memcpy(p, &insn, 4);
}

/* ---- encoders ---- */

static u32 enc_ldstp64(int load, int mode, unsigned rt, unsigned rt2,
                       unsigned rn, int imm_bytes) {
    u32 base = mode == 1 ? 0xA9800000u : mode == 2 ? 0xA8800000u : 0xA9000000u;
    return base | (load ? 0x00400000u : 0) | ((((u32)(imm_bytes / 8)) & 0x7f) << 15) |
           (rt2 << 10) | (rn << 5) | rt;
}
static u32 enc_ldr(unsigned size, unsigned rt, unsigned rn, unsigned off) {
    return (size == 3 ? 0xF9400000u : 0xB9400000u) | ((off >> size) << 10) |
           (rn << 5) | rt;
}
static u32 enc_str(unsigned size, unsigned rt, unsigned rn, unsigned off) {
    return (size == 3 ? 0xF9000000u : 0xB9000000u) | ((off >> size) << 10) |
           (rn << 5) | rt;
}
static u32 enc_movz(int w, unsigned rd, unsigned imm16, unsigned hw) {
    return ((u32)w << 31) | 0x52800000u | (hw << 21) | (imm16 << 5) | rd;
}
static u32 enc_movk(int w, unsigned rd, unsigned imm16, unsigned hw) {
    return ((u32)w << 31) | 0x72800000u | (hw << 21) | (imm16 << 5) | rd;
}
static u32 enc_movn(int w, unsigned rd, unsigned imm16, unsigned hw) {
    return ((u32)w << 31) | 0x12800000u | (hw << 21) | (imm16 << 5) | rd;
}
/* ORR shifted register (also MOV): rd = rn | (rm shift amt) */
static u32 enc_orr(int w, unsigned rd, unsigned rn, unsigned rm) {
    return ((u32)w << 31) | 0x2A000000u | (rm << 16) | (rn << 5) | rd;
}
static u32 enc_mov(int w, unsigned rd, unsigned rm) {
    return enc_orr(w, rd, 31, rm);
}
static u32 enc_br(unsigned rn)  { return 0xD61F0000u | (rn << 5); }
static u32 enc_addr(unsigned rd, unsigned rn, unsigned rm) {  /* add Xd,Xn,Xm */
    return 0x8B000000u | (rm << 16) | (rn << 5) | rd;
}
static u32 enc_blr(unsigned rn) { return 0xD63F0000u | (rn << 5); }
static u32 enc_b(s64 off) { return 0x14000000u | (((u32)(off >> 2)) & 0x03FFFFFFu); }

static void b_to(Emit *e, const u8 *target) { ei(e, enc_b(target - e->rx)); }

/* Load an arbitrary 64-bit immediate into rd (2-5 insns, movz/movn based). */
static void emit_imm64(Emit *e, unsigned rd, u64 v) {
    int neg = 0;
    u64 probe = v;
    int nz = 0, nf = 0;
    for (int hw = 0; hw < 4; hw++) {
        u64 c = (probe >> (16 * hw)) & 0xffff;
        if (c) nz++;
        if (c != 0xffff) nf++;
    }
    if (nf < nz) neg = 1;
    int first = 1;
    for (int hw = 0; hw < 4; hw++) {
        unsigned c = (unsigned)((v >> (16 * hw)) & 0xffff);
        if (first) {
            if (neg) {
                if (c == 0xffff && hw != 3 &&
                    ((v >> (16 * (hw + 1))) & 0xffff) != 0xffff)
                    continue;   /* pick a non-ffff chunk to seed movn */
                ei(e, enc_movn(1, rd, (~c) & 0xffff, (unsigned)hw));
            } else {
                if (c == 0 && hw != 3) continue;
                ei(e, enc_movz(1, rd, c, (unsigned)hw));
            }
            first = 0;
            /* backfill skipped chunks that don't match the seed fill */
            for (int j = 0; j < hw; j++) {
                unsigned cj = (unsigned)((v >> (16 * j)) & 0xffff);
                if ((neg && cj != 0xffff) || (!neg && cj != 0))
                    ei(e, enc_movk(1, rd, cj, (unsigned)j));
            }
        } else {
            if ((neg && c != 0xffff) || (!neg && c != 0))
                ei(e, enc_movk(1, rd, c, (unsigned)hw));
        }
    }
    if (first) ei(e, enc_movz(1, rd, 0, 0));       /* v == 0 or all-ones */
}

/* ---- register allocator (mirrors backend_x86_64.c) ---- */

static s32 v_home(int v) {
    if (v < 31) return OFF_X(v);
    if (v == VREG_SP) return OFF_SP;
    return -1;
}
static s32 v_spill(int v) { return (s32)(offsetof(JitEnv, tmp_spill) + 8 * (v - VREG_TMP0)); }

static void v_store(BE *be, int v) {
    int h = be->v2h[v];
    s32 off = v_home(v);
    if (off >= 0) ei(be->e, enc_str(3, (unsigned)h, 28, (unsigned)off));
    else ei(be->e, enc_str(3, (unsigned)h, 27, (unsigned)v_spill(v)));
}
static void v_load_into(BE *be, int v, int h) {
    if (v == VREG_ZERO) { ei(be->e, enc_movz(1, (unsigned)h, 0, 0)); return; }
    s32 off = v_home(v);
    if (off >= 0) ei(be->e, enc_ldr(3, (unsigned)h, 28, (unsigned)off));
    else ei(be->e, enc_ldr(3, (unsigned)h, 27, (unsigned)v_spill(v)));
}

static void ra_unmap(BE *be, int v) {
    int h = be->v2h[v];
    if (h >= 0) { be->h2v[h] = VREG_N; be->v2h[v] = -1; be->dirty[v] = 0; }
}
static int ra_alloc(BE *be) {
    int best = -1;
    u32 best_lru = ~0u;
    for (int i = be->stack_end != 0; i < POOL_N; i++) {
        int h = pool[i];
        if (be->h2v[h] == VREG_N) return h;
        if (be->lru[h] < best_lru) { best_lru = be->lru[h]; best = h; }
    }
    int v = be->h2v[best];
    if (be->dirty[v]) v_store(be, v);
    ra_unmap(be, v);
    return best;
}
static int ra_use(BE *be, int v) {
    int h = be->v2h[v];
    if (h < 0) {
        h = ra_alloc(be);
        v_load_into(be, v, h);
        be->v2h[v] = (s8)h;
        be->h2v[h] = (u8)v;
        be->dirty[v] = 0;
    }
    be->lru[h] = ++be->stamp;
    return h;
}
static int ra_def(BE *be, int v) {
    if (v == VREG_ZERO) return 16;                 /* scratch: discard */
    int h = be->v2h[v];
    if (h < 0) {
        h = ra_alloc(be);
        be->v2h[v] = (s8)h;
        be->h2v[h] = (u8)v;
    }
    be->dirty[v] = 1;
    be->lru[h] = ++be->stamp;
    return h;
}
/* Map without defining: keeps (or gets) a clean state so a bail-path
 * slow_store_dirty never stores a not-yet-written value (fused mem runs
 * pre-map their load destinations outside the branch). */
static int ra_map_clean(BE *be, int v) {
    int h = be->v2h[v];
    if (h < 0) {
        h = ra_alloc(be);
        be->v2h[v] = (s8)h;
        be->h2v[h] = (u8)v;
        be->dirty[v] = 0;
    }
    be->lru[h] = ++be->stamp;
    return h;
}

static void vra_sync_all(BE *be);
static void vra_inval_all(BE *be);
static void sync_all(BE *be) {
    /* At instruction boundaries only architectural registers are live.
     * Mid-instruction exits still spill temporaries in slow_store_dirty. */
    for (int v = RESIDENT; v < VREG_SP; v++)
        if (be->v2h[v] >= 0 && be->dirty[v]) { v_store(be, v); be->dirty[v] = 0; }
    vra_sync_all(be);
}
static void invalidate_all(BE *be) {
    for (int v = RESIDENT; v < VREG_N; v++)
        if (v != VREG_SP && be->v2h[v] >= 0) ra_unmap(be, v);
    vra_inval_all(be);
}

/* Caller-saved pool regs (x9-x15) don't survive a C call. A memory-op slow
 * path stores every dirty mapped vreg before its call (dirty bits kept: the
 * fast path never ran those stores) and reloads the caller-saved-mapped ones
 * after, so both paths converge on the same allocator state. The
 * thunk handles the guest SP and x0-x3 for every helper. */
static int is_caller_saved(int h) { return h >= 9 && h <= 15; }

/* V-register cache counterparts (defined after the q-load/store encoders). */
static void vra_sync_all(BE *be);
static void vra_inval_all(BE *be);
static void vra_slow_store_dirty(BE *be);
static void vra_slow_reload_all(BE *be);
static int vra_use(BE *be, unsigned vn);
static int vra_map(BE *be, unsigned vn);

static void slow_store_dirty(BE *be) {
    for (int v = RESIDENT; v < VREG_N; v++)
        if (v != VREG_SP && be->v2h[v] >= 0 && be->dirty[v]) v_store(be, v);
    vra_slow_store_dirty(be);
}
static void slow_reload_clobbered(BE *be) {
    for (int v = RESIDENT; v < VREG_N; v++)
        if (be->v2h[v] >= 0 && is_caller_saved(be->v2h[v]))
            v_load_into(be, v, be->v2h[v]);
    vra_slow_reload_all(be);                     /* v18-29: caller-saved */
}

/* ---- flags ---- */

static void materialize_flags(BE *be) {          /* MRS preserves NZCV */
    if (be->fl == FL_MEM) return;
    ei(be->e, 0xD53B4200u | 16);                  /* mrs x16, nzcv */
    ei(be->e, enc_str(2, 16, 28, (unsigned)OFF_NZCV));
    be->fl = FL_MEM;
}
static void flags_to_host(BE *be) {               /* consumer needs NZCV */
    if (be->fl == FL_HOST) return;
    ei(be->e, enc_ldr(2, 16, 28, (unsigned)OFF_NZCV));
    ei(be->e, 0xD51B4200u | 16);                  /* msr nzcv, x16 */
    /* architectural copy still matches: stays FL_MEM upgraded to both */
}

/* What happens to the guest flags next? FLAGS_CONSUMED: a cc-consumer or
 * an exit reads them — keep them live in host NZCV. FLAGS_DEAD: an S-op
 * redefines them first through NZCV-transparent ops — skip the mrs/str.
 * FLAGS_UNKNOWN: materialize now. Every non-S ALU emission here is
 * NZCV-transparent (host adds/logicals/shifts/muls don't touch flags), so
 * the window only ends at ops that write NZCV or materialize on their own
 * (mem probes, atomics, helpers, the cmn/fcmp-using VOPs). */
enum { FLAGS_UNKNOWN, FLAGS_CONSUMED, FLAGS_DEAD };
static int flags_next_use(const IRBlock *ir, int i) {
    for (int k = i + 1; k < ir->n; k++) {
        const IROp *o = &ir->ops[k];
        switch (o->op) {
            case IRO_BCOND: case IRO_JMP: case IRO_JMPIND:
            case IRO_CSEL: case IRO_CSINC: case IRO_CSINV: case IRO_CSNEG:
            case IRO_CCMPR: case IRO_CCMNR: case IRO_CCMPI: case IRO_CCMNI:
            case IRO_ADC: case IRO_ADCS: case IRO_SBC: case IRO_SBCS:
                return FLAGS_CONSUMED;
            case IRO_ADDS: case IRO_SUBS: case IRO_ADDIS: case IRO_SUBIS:
            case IRO_ANDS: case IRO_BICS: case IRO_ANDIS:
                return FLAGS_DEAD;               /* redefined unread */
            case IRO_NOP: case IRO_MOVI: case IRO_PCREL: case IRO_MOV: case IRO_MOVK:
            case IRO_CPULD: case IRO_CPUST:
            case IRO_ADD: case IRO_SUB: case IRO_ADDI: case IRO_SUBI:
            case IRO_AND: case IRO_BIC: case IRO_ORR: case IRO_ORN:
            case IRO_EOR: case IRO_EON:
            case IRO_ANDI: case IRO_ORRI: case IRO_EORI:
            case IRO_LSLI: case IRO_LSRI: case IRO_ASRI: case IRO_RORI:
            case IRO_LSLV: case IRO_LSRV: case IRO_ASRV: case IRO_RORV:
            case IRO_EXTR: case IRO_MADD: case IRO_MSUB:
            case IRO_SMADDL: case IRO_SMSUBL: case IRO_UMADDL:
            case IRO_UMSUBL: case IRO_SMULH: case IRO_UMULH:
            case IRO_CRC32: case IRO_UDIV: case IRO_SDIV:
            case IRO_CLZ: case IRO_REV64: case IRO_REV32: case IRO_RBIT:
                continue;                        /* NZCV-transparent */
            case IRO_VOP:
                if (o->aux & VF_READF) return FLAGS_CONSUMED;
                if (o->aux & VF_SETF) return FLAGS_DEAD;    /* FCMP */
                return FLAGS_UNKNOWN;
            default:
                return FLAGS_UNKNOWN;
        }
    }
    return FLAGS_CONSUMED;
}
static void set_flags_state(BE *be, const IRBlock *ir, int i) {
    be->fl = FL_HOST;
    if (flags_next_use(ir, i) == FLAGS_UNKNOWN) materialize_flags(be);
}

/* ---- exits ---- */

/* Keep SP and the argument registers live across both direct and indirect
 * branches. Helpers may observe or change any of them, even on faults. */
static void load_args(Emit *e) {
    ei(e, enc_ldstp64(1, 0, 19, 20, 28, OFF_X(0)));
    ei(e, enc_ldstp64(1, 0, 21, 22, 28, OFF_X(2)));
    ei(e, enc_ldr(3, REG_SP, 28, OFF_SP));
}
static void store_args(Emit *e) {
    ei(e, enc_ldstp64(0, 0, 19, 20, 28, OFF_X(0)));
    ei(e, enc_ldstp64(0, 0, 21, 22, 28, OFF_X(2)));
    ei(e, enc_str(3, REG_SP, 28, OFF_SP));
}

/* The guest page tables stay fixed for the duration of a chain. Reload
 * these caller-saved registers on entry and after any C helper. */
static void load_tables(Emit *e) {
    _Static_assert(offsetof(JitEnv, itlb) == offsetof(JitEnv, dtlb) + 8, "paired table load");
    ei(e, enc_ldstp64(1, 0, REG_DTLB, REG_ITLB, 27, offsetof(JitEnv, dtlb)));
    _Static_assert(offsetof(JitEnv, code_base) == offsetof(JitEnv, targets) + 8, "paired code load");
    ei(e, enc_ldstp64(1, 0, REG_TARGETS, REG_CODE, 27, offsetof(JitEnv, targets)));
    _Static_assert(offsetof(JitEnv, dtlb_mask) == offsetof(JitEnv, limit) + 8, "paired limit load");
    ei(e, enc_ldstp64(1, 0, REG_LIMIT, REG_MASK, 27, offsetof(JitEnv, limit)));
}

/* Each cold call site only needs a BL. The thunk preserves its return
 * address in the entry frame while the helper owns x30. */
static void call_helper(BE *be) {
    Emit *e = be->e;
    ei(e, enc_b(be->env->call_rx - e->rx) | 0x80000000u);
}

static void icount_add(BE *be, u32 n) {
    if (n)
        ei(be->e, 0x91000000u | (n << 10) | (REG_COUNT << 5) | REG_COUNT);
}

static int enc_addsub_imm(Emit *e, int sub, unsigned rd, unsigned rn, u64 imm);
static u32 enc_andi64(unsigned rd, unsigned rn, unsigned immr, unsigned imms);

/* Several processes can map the same image at different addresses. Use
 * the runtime page for every guest PC, including helper and fault paths. */
static void guest_address(BE *be, unsigned rd, u64 address) {
    u64 delta = address - (be->b->pc & ~4095ULL);
    int sub = (s64)delta < 0;
    u64 distance = sub ? -delta : delta;
    Emit *e = be->e;
    if (enc_addsub_imm(e, sub, rd, REG_PAGE, distance)) return;
    if (distance < (1u << 24)) {
        enc_addsub_imm(e, sub, rd, REG_PAGE, distance & ~4095ULL);
        enc_addsub_imm(e, sub, rd, rd, distance & 4095);
    } else {
        emit_imm64(e, rd, delta);
        ei(e, enc_addr(rd, REG_PAGE, rd));
    }
}

/* Give distant calls and indirect branches their own prediction site.
 * The shared lookup returns a checked host address in x17 on hits only. */
static void chain_at_site(BE *be) {
    Emit *e = be->e;
    ei(e, enc_b(be->env->chain_rx - e->rx) | 0x80000000u);
    ei(e, enc_br(17));
}

static void exit_stub(BE *be, u64 target_pc, u32 icnt) {
    Emit *e = be->e;
    icount_add(be, icnt);
    /* Direct branches within the current page can use its table immediately. */
    int local = ((target_pc ^ be->b->pc) & ~4092ULL) == 0;
    if (local) {
        // Same-page entries in one segment expire together. Jump directly
        // to their quantum check. Other segments can be recycled separately.
        if (target_pc == be->b->pc) {
            b_to(e, be->b->entry);
            return;
        }
        unsigned off = (unsigned)(target_pc & 4092);
        u32 target = be->b->targets ? be->b->targets[off / 4] : 0;
        const u8 *base = be->env->code_base;
        if (target && target / JIT_SEGMENT_BYTES == (be->b->entry - base) / JIT_SEGMENT_BYTES) {
            b_to(e, base + target);
            return;
        }
        ei(e, enc_ldr(2, 16, REG_TARGETS, off));
        u8 *miss = cbz_fwd(e, 0, 16);
        ei(e, enc_addr(16, REG_CODE, 16));
        ei(e, enc_br(16));
        fwd_here(e, miss);
    }
    guest_address(be, 16, target_pc);
    if (local)
        b_to(e, be->env->save_pc_rx);
    else if (target_pc - be->b->pc + GUEST_PAGE_SIZE <= 2 * GUEST_PAGE_SIZE)
        b_to(e, be->env->near_rx);  /* no extra return in short cross-page loops */
    else
        chain_at_site(be);
}

static void exit_plain(BE *be, u32 icnt) {
    icount_add(be, icnt);
    b_to(be->e, be->env->epilogue_rx);
}

static void emit_chain(Emit *e, int return_target);

static u32 enc_ubfm(int sf, unsigned rd, unsigned rn, unsigned immr, unsigned imms);

/* Memory sites pass the descriptor, instruction index in this page and
 * retirement count in w4. Only the shared thunk needs the helper ABI.
 * The fault path adds the prefix count to the helper's one instruction. */
static void emit_helper(Emit *e, JitEnv *env, int op) {
    if (op) {
        unsigned arg = op == IRO_ST ? 3 : 2;
        unsigned off = op == IRO_LD ? offsetof(JitEnv, helper_ld)
                     : op == IRO_ST ? offsetof(JitEnv, helper_st)
                     : op == IRO_LDV ? offsetof(JitEnv, helper_ldv)
                                     : offsetof(JitEnv, helper_stv);
        ei(e, enc_ldstp64(0, 0, 30, 4, 31, 96));
        ei(e, enc_mov(1, 0, 28));
        ei(e, enc_ubfm(0, arg, 4, 16, 25));
        ei(e, enc_addr(arg, REG_PAGE, arg) | (2u << 10));
        ei(e, enc_ubfm(0, arg + 1, 4, 0, 15));
        ei(e, enc_ldr(3, 16, 27, off));
    } else {
        ei(e, enc_str(3, 30, 31, 96));
    }
    ei(e, enc_str(3, REG_TARGETS, 27, offsetof(JitEnv, targets)));
    store_args(e);
    ei(e, enc_str(3, REG_COUNT, 28, (unsigned)OFF_ICOUNT));
    ei(e, enc_blr(16));
    load_tables(e);
    load_args(e);
    ei(e, enc_ldr(3, REG_COUNT, 28, (unsigned)OFF_ICOUNT));
    if (op) {
        ei(e, enc_ldstp64(1, 0, 30, 17, 31, 96));
        u8 *ok = cbz_fwd(e, 0, 0);
        ei(e, enc_addr(REG_COUNT, REG_COUNT, 17) | (1u << 22) | (26u << 10)); /* LSR #26 */
        b_to(e, env->epilogue_rx);
        fwd_here(e, ok);
    } else {
        ei(e, enc_ldr(3, 30, 31, 96));
    }
    ei(e, 0xD65F03C0u);
}

void be_emit_thunks(Emit *e, JitEnv *env) {
    /* Generated code uses callee-saved x19-x28; the thunk must save
     * every register generated code can touch (x86 pushes its whole pool
     * the same way). */
    env->enter = (u32 (*)(JitEnv *, const u8 *))(uintptr_t)e->rx;
    ei(e, enc_ldstp64(0, 1, 29, 30, 31, -112));    /* stp x29,x30,[sp,#-112]! */
    ei(e, 0x910003FDu);                           /* mov x29, sp            */
    ei(e, enc_ldstp64(0, 0, 19, 20, 31, 16));
    ei(e, enc_ldstp64(0, 0, 21, 22, 31, 32));
    ei(e, enc_ldstp64(0, 0, 23, 24, 31, 48));
    ei(e, enc_ldstp64(0, 0, 25, 26, 31, 64));
    ei(e, enc_ldstp64(0, 0, 27, 28, 31, 80));
    ei(e, enc_mov(1, 27, 0));                     /* mov x27, x0            */
    ei(e, enc_ldr(3, 28, 0, (unsigned)offsetof(JitEnv, c)));
    load_tables(e);
    load_args(e);
    ei(e, enc_ldr(3, REG_PAGE, 28, (unsigned)OFF_PC));
    ei(e, enc_andi64(REG_PAGE, REG_PAGE, 52, 51)); /* pc & ~4095 */
    ei(e, enc_ldr(3, REG_COUNT, 28, (unsigned)OFF_ICOUNT));
    ei(e, enc_br(1));                             /* br x1                  */

    env->near_rx = e->rx;
    emit_chain(e, 0);
    u8 *save = b_fwd(e);
    env->chain_rx = e->rx;
    emit_chain(e, 1);
    fwd_here(e, save);
    env->save_pc_rx = e->rx;
    ei(e, enc_str(3, 16, 28, (unsigned)OFF_PC));
    env->epilogue_rx = e->rx;
    ei(e, enc_movz(0, 0, 0, 0));                  /* ordinary exit */
    env->svc_rx = e->rx;                         /* preserve the SVC word */
    store_args(e);
    ei(e, enc_str(3, REG_COUNT, 28, (unsigned)OFF_ICOUNT));
    ei(e, enc_ldstp64(1, 0, 19, 20, 31, 16));
    ei(e, enc_ldstp64(1, 0, 21, 22, 31, 32));
    ei(e, enc_ldstp64(1, 0, 23, 24, 31, 48));
    ei(e, enc_ldstp64(1, 0, 25, 26, 31, 64));
    ei(e, enc_ldstp64(1, 0, 27, 28, 31, 80));
    ei(e, enc_ldstp64(1, 2, 29, 30, 31, 112));     /* ldp x29,x30,[sp],#112   */
    ei(e, 0xD65F03C0u);                           /* ret (w0 = exit id)     */
    env->call_rx = e->rx;
    emit_helper(e, env, 0);
    for (int op = IRO_LD; op <= IRO_STV; ++op) {
        env->memory_rx[op - IRO_LD] = e->rx;
        emit_helper(e, env, op);
    }
}

/* ---- block body ---- */

/* Only for operand fields that name XZR/WZR rather than SP. */
static int ra_use_zr(BE *be, int v) {
    return v == VREG_ZERO ? 31 : ra_use(be, v);
}

/* add/sub/logical shifted-register family, sf per w:
 *   op base | Rm<<16 | Rn<<5 | Rd */
static void alu3(BE *be, int w, u32 base, int d, int a, int b_) {
    int ha = ra_use_zr(be, a);
    int hb = ra_use_zr(be, b_);
    int hd = d == VREG_ZERO ? 31 : ra_def(be, d);
    ei(be->e, ((u32)w << 31) | base | ((u32)hb << 16) | ((u32)ha << 5) |
              (u32)hd);
}

/* Load a vreg's memory home into host reg h (scratch use around mem ops). */
static void ld_home(BE *be, int h, int v) {
    if (v < RESIDENT || v == VREG_SP) { ei(be->e, enc_mov(1, h, be->v2h[v])); return; }
    if (v == VREG_ZERO) { ei(be->e, enc_movz(1, (unsigned)h, 0, 0)); return; }
    s32 off = v_home(v);
    if (off >= 0) ei(be->e, enc_ldr(3, (unsigned)h, 28, (unsigned)off));
    else ei(be->e, enc_ldr(3, (unsigned)h, 27, (unsigned)v_spill(v)));
}

#define OFF_V(n) ((s32)(offsetof(CPU, v) + 16 * (n)))

/* size-log load/store, base reg, offset 0 (host access). szl 0..3 = 1..8B. */
static u32 enc_ldst0(unsigned szl, unsigned opc, unsigned rt, unsigned rn) {
    return ((u32)szl << 30) | 0x39000000u | (opc << 22) |
           (rn << 5) | rt;
}
static u32 enc_ubfm(int sf, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    return ((u32)sf << 31) | 0x53000000u | ((u32)sf << 22) | (immr << 16) |
           (imms << 10) | (rn << 5) | rd;
}
static u32 enc_bic(unsigned rd, unsigned rn, unsigned rm) {   /* Xn & ~Xm */
    return 0x8A200000u | (rm << 16) | (rn << 5) | rd;
}
/* AND Xd, Xn, #imm (64-bit logical immediate, caller supplies immr/imms:
 * mask = ROR(ones(imms+1), immr) with N=1). */
static u32 enc_andi64(unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    return 0x92400000u | (immr << 16) | (imms << 10) | (rn << 5) | rd;
}
/* A logical immediate repeats a rotated run of ones. Align one rising
 * edge with bit zero, then check that its run and the preceding zeroes
 * really do repeat. This also covers masks synthesized by the frontend. */
static u32 logical_imm(u64 mask, int w) {
    if (!w) mask = (u32)mask * 0x100000001ULL;
    u64 edges = mask & ~ror64(mask, 63);
    if (!edges) return 0;
    unsigned start = __builtin_ctzll(edges);
    u64 aligned = ror64(mask, start);
    unsigned run = __builtin_ctzll(~aligned);
    unsigned size = run + __builtin_clzll(aligned);
    if (ror64(mask, size) != mask) return 0;
    unsigned immr = -start & (size - 1);
    unsigned imms = (-2u * size | (run - 1)) & 63;
    return 0x12000000u | ((size >> 6) << 22) | (immr << 16) | (imms << 10);
}
/* size-log load/store, register offset: [Xn, Xm] (option=LSL #0). */
static u32 enc_ldstr(unsigned szl, unsigned opc, unsigned rt, unsigned rn,
                     unsigned rm) {
    return ((u32)szl << 30) | 0x38206800u | (opc << 22) |
           (rm << 16) | (rn << 5) | rt;
}
static u32 enc_cmp(unsigned rn, unsigned rm) { return 0xEB000000u | (rm << 16) | (rn << 5) | 31; }

/* Cross-page branches and returns. Only trusted page tables hold native
 * code offsets. Keep the PC in x16 until a miss needs the regular execute check.
 * Each block rechecks the quantum, including those entered from here. */
static void emit_chain(Emit *e, int return_target) {
    _Static_assert((A64_ITLB_ENTRIES & (A64_ITLB_ENTRIES - 1)) == 0 && sizeof(CodeSet) == 64,
                   "code table indexing");
    ei(e, enc_ubfm(1, 1, 16, 12, 11 + __builtin_ctz(A64_ITLB_ENTRIES)));
    ei(e, enc_addr(0, REG_ITLB, 1) | (6u << 10));
    ei(e, enc_andi64(REG_PAGE, 16, 52, 53));         /* pc & ~4092, retain misalignment */
    ei(e, enc_ldstp64(1, 0, 2, 17, 0, offsetof(CodePage, base)));
    ei(e, enc_ldstp64(1, 0, 1, REG_TARGETS, 0, offsetof(CodePage, current)));
    ei(e, enc_cmp(REG_PAGE, 2));
    u8 *other = bcond_fwd(e, 1);
    const u8 *check = e->rx;
    u8 *empty = cbz_fwd(e, 1, 1);
    /* Both pointers stay valid across page reuse. Overlap the table load
     * with the ticket check, then branch only for a current, hot slot. */
    ei(e, enc_ubfm(1, 0, 16, 2, 11));         /* index in the page */
    ei(e, enc_ldr(3, 1, 1, 0));
    ei(e, 0xb8607802u | (REG_TARGETS << 5)); /* ldr w2,[targets,x0,lsl #2] */
    ei(e, enc_cmp(1, 17));
    u8 *stale = bcond_fwd(e, 1);
    u8 *cold = cbz_fwd(e, 0, 2);
    ei(e, enc_addr(17, REG_CODE, 2));
    ei(e, return_target ? 0xD65F03C0u : enc_br(17));
    /* Keep the primary hit straight-line. Both ways must pass the
     * same mapping, ticket and entry checks before following a branch. */
    fwd_here(e, other);
    ei(e, enc_ldstp64(1, 0, 2, 17, 0, offsetof(CodeSet, second.base)));
    ei(e, enc_ldstp64(1, 0, 1, REG_TARGETS, 0, offsetof(CodeSet, second.current)));
    ei(e, enc_cmp(REG_PAGE, 2));
    s64 delta = (check - e->rx) >> 2;
    ei(e, 0x54000000u | (((u32)delta & 0x7ffffu) << 5)); /* b.eq check */
    fwd_here(e, cold);
    fwd_here(e, stale);
    fwd_here(e, empty);
}
/* add/sub Xd,Xn,#imm12 (optionally <<12). Returns 0 if not encodable. */
static int enc_addsub_imm(Emit *e, int sub, unsigned rd, unsigned rn, u64 imm) {
    u32 base = sub ? 0xD1000000u : 0x91000000u;
    if ((imm & ~0xfffULL) == 0) { ei(e, base | ((u32)imm << 10) | (rn << 5) | rd); return 1; }
    if ((imm & ~0xfff000ULL) == 0) { ei(e, base | (1u << 22) | ((u32)(imm >> 12) << 10) | (rn << 5) | rd); return 1; }
    return 0;
}

/* A zero offset can use the allocated base directly. Only a slow call
 * needs the virtual address in x1 in that case. */
static unsigned data_address(Emit *e, unsigned base, s64 off) {
    if (!off) return base;
    u64 mag = off < 0 ? -(u64)off : (u64)off;
    if (!enc_addsub_imm(e, off < 0, 1, base, mag)) {
        emit_imm64(e, 16, (u64)off);
        ei(e, enc_addr(1, base, 16));
    }
    return 1;
}

/* Index by the first byte. Compare the last byte's page against the
 * complemented tag in both ways, so crossing a page takes the slow path. */
static u8 *probe_data(Emit *e, int need, unsigned va, unsigned span) {
    _Static_assert(sizeof(FastSet) == 64, "data table indexing");
    enc_addsub_imm(e, 0, 16, va, span - 1);
    ei(e, 0x8a403000u | (va << 16) | (REG_MASK << 5) | 17); /* and x17, mask, va, lsr #12 */
    ei(e, enc_addr(17, REG_DTLB, 17) | (6u << 10));
    ei(e, enc_ldstp64(1, 0, 0, 2, 17, need == 2 ? offsetof(FastPage, write_tag) : 0));
    ei(e, 0xca703000u);                          /* eon x0, x0, x16, lsr #12 */
    return cbnz_fwd(e, 1, 0);
}

/* A first-way miss preserves the set (x17) and last address (x16). Rejoin
 * the access immediately after the original CBNZ on a second-way hit.
 * Keeping this probe out of line costs nothing on a first-way hit. */
static void second_way(Emit *e, u8 *miss, int write) {
    fwd_here(e, miss);
    unsigned off = offsetof(FastSet, second) + (write ? offsetof(FastPage, write_tag) : 0);
    ei(e, enc_ldstp64(1, 0, 0, 2, 17, off));
    ei(e, 0xca703000u);                          /* eon x0, x0, x16, lsr #12 */
    s64 delta = miss - e->rw + 4;
    ei(e, 0xb4000000u | (((u32)(delta >> 2) & 0x7ffffu) << 5)); /* cbz x0, access */
}

static DeferredExit *defer_exit(BE *be, u8 *branch, const IROp *op, int count, s64 lo) {
    DeferredExit *m = be->next_exit++;
    m->branch = branch;
    m->resume = be->e->rx;
    m->op = op;
    m->count = count;
    m->fl = be->fl;
    m->lo = lo;
    memcpy(m->v2h, be->v2h, sizeof m->v2h);
    memcpy(m->dirty, be->dirty, sizeof m->dirty);
    memcpy(m->vv2h, be->vv2h, sizeof m->vv2h);
    memcpy(m->vdirty, be->vdirty, sizeof m->vdirty);
    return m;
}

/* Native load opcodes encode both extension and result width. */
static unsigned access_op(const IROp *o) {
    if (o->op == IRO_ST) return 0;
    if (!MDESC_SIGN(o->aux)) return 1;
    return MDESC_IS64(o->aux) ? 2 : 3;
}

/* SIMD B,H,S,D,Q use the integer size bits, with a separate Q bit. */
static u32 vector_access(unsigned szl) {
    return 0x04000000u | (szl == 4 ? 0x00800000u : 0);
}

/* Reserve each load destination before the probe. A fault sees its old
 * value; a successful helper reloads it into the same register as a hit. */
static void emit_mem(BE *be, const IRBlock *ir, int i) {
    Emit *e = be->e;
    const IROp *o = &ir->ops[i];
    int is_st = (o->op == IRO_ST || o->op == IRO_STV);
    int is_v  = (o->op == IRO_LDV || o->op == IRO_STV);
    unsigned desc = o->aux;
    unsigned szl = is_v ? MDESC_VSZL(desc) : (unsigned)o->cc;
    unsigned sz = 1u << szl;
    int need = is_st ? 2 : 1;

    int hv = -1;
    if (is_v)
        hv = is_st ? vra_use(be, MDESC_RT(desc)) : vra_map(be, MDESC_RT(desc));

    materialize_flags(be);                        /* the slow path can call C */
    int hb = -1;
    if (o->op == IRO_ST) hb = ra_use_zr(be, o->b);
    int ha = ra_use(be, o->a);                    /* base */

    unsigned va = data_address(e, ha, (s64)o->imm);
    int hd = !is_st && !is_v && o->dst != VREG_ZERO ? ra_map_clean(be, o->dst) : 16;
    u8 *miss = probe_data(e, need, va, sz);

    if (is_v) {
        /* SIMD LDR/STR B,H,S,D,Q [x2,va]. Sub-Q loads zero the upper bits. */
        u32 op = enc_ldstr(szl & 3, !is_st, (unsigned)hv, 2, va);
        ei(e, op | vector_access(szl));
    } else {
        ei(e, enc_ldstr(szl, access_op(o), is_st ? hb : hd, 2, va));
    }
    defer_exit(be, miss, o, 1, (s64)o->imm)->write = is_st;
    if (o->op == IRO_LDV) be->vdirty[MDESC_RT(desc)] = 1;
    if (o->op == IRO_LD && o->dst != VREG_ZERO) be->dirty[o->dst] = 1;
    be->fl = FL_MEM;
}

/* ---- fused memory runs (probe sharing; mirrors backend_x86_64.c) ---- */

#define FUSE_VA_SLOT ((unsigned)(offsetof(JitEnv, tmp_spill) + 24))

/* k same-base constant-offset accesses behind ONE span-checked probe. The
 * bail path re-runs every access through its helper in program order, each
 * with its own guest pc and fault exit; va0 survives the calls in a JitEnv
 * spill slot. */
static void emit_mem_run(BE *be, const IRBlock *ir, int i, int k) {
    Emit *e = be->e;
    const IROp *o = &ir->ops[i];
    int write = 0, regs[8];

    s64 lo = (s64)o->imm, hi = lo + (s64)(1u << o->cc);
    for (int t = 1; t < k; t++) {
        s64 plo = (s64)ir->ops[i + t].imm;
        s64 phi = plo + (s64)(1u << ir->ops[i + t].cc);
        if (plo < lo) lo = plo;
        if (phi > hi) hi = phi;
    }

    materialize_flags(be);                        /* the slow path can call C */
    int ha = ra_use(be, o->a);
    for (int t = 0; t < k; t++) {
        const IROp *p = &ir->ops[i + t];
        if (p->op == IRO_STV || p->op == IRO_LDV) {
            unsigned vn = MDESC_RT(p->aux);
            write |= p->op == IRO_STV;
            regs[t] = p->op == IRO_STV ? vra_use(be, vn) : vra_map(be, vn);
        } else if (p->op == IRO_ST) {
            write = 1;
            regs[t] = ra_use_zr(be, p->b);
        } else {
            regs[t] = p->dst == VREG_ZERO ? -1 : ra_map_clean(be, p->dst);
        }
    }

    unsigned va = data_address(e, ha, lo);
    u8 *miss = probe_data(e, write ? 2 : 1, va, (unsigned)(hi - lo));
    ei(e, enc_addr(17, 2, va));                   /* x17 = host ptr va0 */

    for (int t = 0; t < k; t++) {
        const IROp *p = &ir->ops[i + t];
        u64 d = (u64)((s64)p->imm - lo);
        unsigned szl = p->cc;
        unsigned addr = 17;
        if ((p->aux & MDESC_PAIRBIT) && !(d & ((1u << szl) - 1)) && (d >> szl) <= 63) {
            int is_st = p->op == IRO_ST;
            unsigned a = regs[t] < 0 ? 31 : regs[t], b = regs[t + 1] < 0 ? 31 : regs[t + 1];
            if (!is_st && a == b) a = 16;  /* last destination wins */
            if (szl == 3) {
                ei(e, enc_ldstp64(!is_st, 0, a, b, addr, (int)d));
            } else {
                u32 op = MDESC_SIGN(p->aux) ? 0x69400000u : 0x29400000u;  /* LDPSW / LDP W */
                ei(e, op | ((u32)(d >> 2) << 15) | (b << 10) | (addr << 5) | a);
            }
            ++t;
            continue;
        }
        unsigned rt = regs[t] < 0 ? 16 : regs[t];
        if (d & ((1u << szl) - 1)) {
            enc_addsub_imm(e, 0, 16, 17, d);
            addr = 16;
            d = 0;
        }
        unsigned offset = (unsigned)(d >> szl);
        if (p->op >= IRO_LDV) {
            int load = p->op == IRO_LDV;
            /* Only pair the native hits. The two helpers still retire in
             * order if the second vector crosses a guest page boundary. */
            if (szl >= 2 && offset <= 63 && t + 1 < k && p[1].op == p->op &&
                p[1].cc == szl && p[1].imm == p->imm + (1u << szl) &&
                (!load || regs[t] != regs[t + 1])) {
                ei(e, 0x2d000000u | ((szl - 2) << 30) | (load << 22) |
                      (offset << 15) | (regs[t + 1] << 10) | (addr << 5) | rt);
                ++t;
            } else {
                ei(e, enc_ldst0(szl & 3, load, rt, addr) | vector_access(szl) | (offset << 10));
            }
        } else {
            ei(e, enc_ldst0(szl, access_op(p), rt, addr) | (offset << 10));
        }
    }
    defer_exit(be, miss, o, k, lo)->write = write;
    for (int t = 0; t < k; t++) {
        if (o[t].op == IRO_LD && regs[t] >= 0) be->dirty[o[t].dst] = 1;
        if (o[t].op == IRO_LDV) be->vdirty[MDESC_RT(o[t].aux)] = 1;
    }
    be->fl = FL_MEM;
}

static void emit_vop_exit(BE *be, const DeferredExit *m);

static void emit_deferred_exit(BE *be, const DeferredExit *m) {
    Emit *e = be->e;
    memcpy(be->v2h, m->v2h, sizeof m->v2h);
    memcpy(be->dirty, m->dirty, sizeof m->dirty);
    memcpy(be->vv2h, m->vv2h, sizeof m->vv2h);
    memcpy(be->vdirty, m->vdirty, sizeof m->vdirty);
    if (m->op->op == IRO_VOP || m->op->op == IRO_VSTRUCT) {
        emit_vop_exit(be, m);
        return;
    }
    if (!m->count) {
        fwd_here(e, m->branch);
        be->fl = m->fl;
        sync_all(be);
        materialize_flags(be);
        exit_stub(be, m->op->imm, m->op->icnt);
        return;
    }
    /* A fused run preserves the address in x1 across successive calls. */
    second_way(e, m->branch, m->write);
    if (!m->lo) ei(e, enc_mov(1, 1, be->v2h[m->op->a]));
    slow_store_dirty(be);
    if (m->count > 1) ei(e, enc_str(3, 1, 27, FUSE_VA_SLOT));
    for (int i = 0; i < m->count; ++i) {
        const IROp *o = m->op + i;
        if (m->count > 1) {
            u64 d = (u64)((s64)o->imm - m->lo);
            if (i) ei(e, enc_ldr(3, 1, 27, FUSE_VA_SLOT));
            if (d) enc_addsub_imm(e, 0, 1, 1, d);
        }
        if (o->op == IRO_ST) ld_home(be, 2, o->b);
        _Static_assert(JIT_MAX_BLOCK_INSNS <= 63 && GUEST_PAGE_SIZE == 4096, "memory call encoding");
        u32 resume = ((o->imm2pc & 4095) >> 2) | (o->icnt << 10);
        ei(e, enc_movz(0, 4, o->aux, 0));
        ei(e, enc_movk(0, 4, resume, 1));
        ei(e, enc_b(be->env->memory_rx[o->op - IRO_LD] - e->rx) | 0x80000000u);
        if (o->aux & MDESC_PAIRBIT) ++i;
    }
    slow_reload_clobbered(be);
    for (int i = 0; i < m->count; ++i) {
        int dst = m->op[i].dst;
        if (m->op[i].op != IRO_LD || dst == VREG_ZERO) continue;
        if (dst >= RESIDENT && !is_caller_saved(be->v2h[dst]))
            v_load_into(be, dst, be->v2h[dst]);
    }
    b_to(e, m->resume);
}

/* ---- inline vector / scalar FP (IRO_VOP; exec_fpsimd.c is the reference).
 * Same-ISA host: whitelisted classes re-emit the guest word itself with the
 * vector register fields renumbered onto host v0-v2 (loaded from / stored
 * back to c->v[]), so semantics are the guest's by construction. GPR-linked
 * forms substitute x16 into the Rn/Rd field. ---- */

static int cpu_has_fp16(void) {
#ifdef __ARM_FEATURE_FP16_VECTOR_ARITHMETIC
    return 1;
#else
    return 0;
#endif
}

int be_vop_ok(unsigned vclass, u32 insn) {
    /* Only the A64 data-processing SIMD/FP encoding spaces. */
    if ((insn & 0x0E000000u) != 0x0E000000u) return 0;
    switch (vclass) {
        case VC_BITW: case VC_INT3: case VC_SAT3: case VC_CM3: case VC_SHIFTI:
        case VC_MINMAX: case VC_MUL3: case VC_PAIRI: case VC_2MISC:
        case VC_ACROSS: case VC_PERM: case VC_DIFF: case VC_SATN:
        case VC_VF3S: case VC_VFCM: case VC_LANECVT:
        case VC_MOVI: case VC_COPY: case VC_F1: case VC_F2: case VC_F3:
        case VC_FMOVG:
        case VC_CVTIF: case VC_CVTFI: case VC_FCVT:
        case VC_S3S: case VC_SSHIFTI:
            return 1;
        case VC_FCVTH:                           /* half<->s/d converts: base ISA */
            return 1;
        case VC_FCMP: case VC_FCCMP: case VC_FCSEL: case VC_FMOVI:
            /* half forms use FEAT_FP16 instructions (native replay); s/d base. */
            return (((insn >> 22) & 3) == 3) ? cpu_has_fp16() : 1;
        case VC_H1: case VC_H3:                  /* scalar half 1/3-source arith */
            return cpu_has_fp16();
        case VC_H2: {                            /* half 2-src; MAX/MIN decline */
            unsigned opc = (insn >> 12) & 0xf;
            if (opc >= 4 && opc <= 7) return 0;
            return cpu_has_fp16();
        }
        case VC_VH3: case VC_VHCM: case VC_VH2M: /* vector half: FEAT_FP16 */
        case VC_VHMULX: case VC_VHEST:           /* FMULX / FRECPE / FRSQRTE */
        case VC_VH3X:                            /* FMLA/FMLS, steps, FADDP */
            return cpu_has_fp16();
        case VC_VMISCF: case VC_FX3: case VC_FS3:
        case VC_FPAIRS: case VC_FSELEM:
            return 1;                            /* S/D native replay */
        case VC_FRINTS:                          /* half form needs FEAT_FP16 */
            return (((insn >> 22) & 3) == 3) ? cpu_has_fp16() : 1;
        case VC_FELEM:                           /* .4h/.8h needs FEAT_FP16 */
            return (((insn >> 22) & 3) == 0) ? cpu_has_fp16() : 1;
        case VC_FSMISC:                          /* half page needs FEAT_FP16 */
            return (((insn >> 17) & 0x1f) == 0x1c) ? cpu_has_fp16() : 1;
        default:
            return 0;
    }
}

static u32 enc_ldq(unsigned qt, unsigned rn, unsigned off) {   /* LDR Qt */
    return 0x3DC00000u | ((off / 16) << 10) | (rn << 5) | qt;
}
static u32 enc_stq(unsigned qt, unsigned rn, unsigned off) {   /* STR Qt */
    return 0x3D800000u | ((off / 16) << 10) | (rn << 5) | qt;
}

/* ---- guest V-register cache ----
 * Block-local LRU cache of guest V registers in host v18-v29. The replay
 * path fetches operands with vop_src (a 16B register move from the cached
 * copy) and commits the replayed
 * result from v2 with vop_dst; the GPR-composed recipes (MOVI/FMOVI/
 * FMOVG) spill the named registers and run unchanged. All pool registers
 * are caller-saved, so helper-calling slow paths store the dirty set and
 * reload every mapped register (slow_store_dirty / slow_reload_clobbered
 * carry both files). */
#define VXPOOL_LO 18
#define VXPOOL_HI 29

static u32 enc_vmov16(unsigned vd, unsigned vn) {   /* mov vd.16b, vn.16b */
    return 0x4EA01C00u | (vn << 16) | (vn << 5) | vd;
}
static int vra_alloc(BE *be) {
    int best = -1;
    u32 oldest = ~0u;
    for (int h = VXPOOL_LO; h <= VXPOOL_HI; h++) {
        if (be->vh2v[h] == 32) return h;
        if (be->vlru[h] < oldest) { oldest = be->vlru[h]; best = h; }
    }
    unsigned v = be->vh2v[best];
    if (be->vdirty[v]) ei(be->e, enc_stq((unsigned)best, 28,
                                         (unsigned)OFF_V(v)));
    be->vv2h[v] = -1;
    be->vdirty[v] = 0;
    be->vh2v[best] = 32;
    return best;
}
static int vra_use(BE *be, unsigned vn) {
    int h = be->vv2h[vn];
    if (h < 0) {
        h = vra_alloc(be);
        ei(be->e, enc_ldq((unsigned)h, 28, (unsigned)OFF_V(vn)));
        be->vv2h[vn] = (s8)h;
        be->vh2v[h] = (u8)vn;
        be->vdirty[vn] = 0;
    }
    be->vlru[h] = ++be->stamp;
    return h;
}
static int vra_map(BE *be, unsigned vn) {
    int h = be->vv2h[vn];
    if (h < 0) {
        h = vra_alloc(be);
        be->vv2h[vn] = (s8)h;
        be->vh2v[h] = (u8)vn;
    }
    be->vlru[h] = ++be->stamp;
    return h;
}
static int vra_def(BE *be, unsigned vn) {
    int h = vra_map(be, vn);
    be->vdirty[vn] = 1;
    return h;
}
static void vra_flush(BE *be, unsigned vn) {     /* memory current, keep */
    if (be->vv2h[vn] >= 0 && be->vdirty[vn]) {
        ei(be->e, enc_stq((unsigned)be->vv2h[vn], 28, (unsigned)OFF_V(vn)));
        be->vdirty[vn] = 0;
    }
}
static void vra_spill(BE *be, unsigned vn) {     /* memory current, unmap */
    int h = be->vv2h[vn];
    if (h < 0) return;
    if (be->vdirty[vn]) ei(be->e, enc_stq((unsigned)h, 28,
                                          (unsigned)OFF_V(vn)));
    be->vv2h[vn] = -1;
    be->vdirty[vn] = 0;
    be->vh2v[h] = 32;
}
static void vra_sync_all(BE *be) {
    for (unsigned v = 0; v < 32; v++) vra_flush(be, v);
}
static void vra_inval_all(BE *be) {
    for (unsigned v = 0; v < 32; v++)
        if (be->vv2h[v] >= 0) {
            be->vh2v[(int)be->vv2h[v]] = 32;
            be->vv2h[v] = -1;
            be->vdirty[v] = 0;
        }
}
static void vra_slow_store_dirty(BE *be) {
    for (unsigned v = 0; v < 32; v++)
        if (be->vv2h[v] >= 0 && be->vdirty[v])
            ei(be->e, enc_stq((unsigned)be->vv2h[v], 28,
                              (unsigned)OFF_V(v)));
}
static void vra_slow_reload_all(BE *be) {
    for (unsigned v = 0; v < 32; v++)
        if (be->vv2h[v] >= 0)
            ei(be->e, enc_ldq((unsigned)be->vv2h[v], 28,
                              (unsigned)OFF_V(v)));
}

/* Replay operand fetch: host v`scratch` = guest Vn. */
static void vop_src(BE *be, unsigned scratch, unsigned vn) {
    ei(be->e, enc_vmov16(scratch, (unsigned)vra_use(be, vn)));
}
/* Replay result commit: guest Vd = host v`scratch` (the replay always
 * produces the full architectural Vd there). */
static void vop_dst(BE *be, unsigned scratch, unsigned vn) {
    ei(be->e, enc_vmov16((unsigned)vra_def(be, vn), scratch));
}

/* Re-run NaN results and non-default rounding modes in the interpreter.
 * Both paths count the instruction and converge with the result in v2.
 * Keep the register save/restore off the straight-line arithmetic path. */
static void vop_slowpath(BE *be, const IROp *o, u8 *slow, u8 *mode_guard) {
    defer_exit(be, slow, o, 0, 0)->mode_guard = mode_guard;
}

static void emit_vop_exit(BE *be, const DeferredExit *m) {
    const IROp *o = m->op;
    Emit *e = be->e;
    if (o->op == IRO_VSTRUCT)
        second_way(e, m->branch, m->write);
    else {
        fwd_here(e, m->branch);
        fwd_here(e, m->mode_guard);
    }
    slow_store_dirty(be);
    ei(e, enc_mov(1, 0, 28));                    /* jit_exec1(c, pc, insn) */
    guest_address(be, 1, o->imm2pc);
    ei(e, enc_movz(0, 2, (u32)o->imm & 0xffff, 0));
    ei(e, enc_movk(0, 2, ((u32)o->imm >> 16) & 0xffff, 1));
    ei(e, enc_ldr(3, 16, 27, (unsigned)offsetof(JitEnv, helper_exec1)));
    call_helper(be);
    u8 *ok = cbz_fwd(e, 0, 0);
    exit_plain(be, o->icnt);
    fwd_here(e, ok);
    slow_reload_clobbered(be);
    if (o->op == IRO_VOP)
        ei(e, enc_ldq(2, 28, (unsigned)OFF_V((u32)o->imm & 31)));
    b_to(e, m->resume);
}

#define OFF_FPCR ((s32)offsetof(CPU, fpcr))

/* FRINTX/FRINTI gate: the interpreter honors guest FPCR.RMode in software
 * while native replay runs in the host's (never-changed) round-to-nearest.
 * A nonzero RMode takes the helper. Returns the branch to patch into the
 * slow path; clobbers w16/w17, leaves NZCV alone. */
static u8 *rmode_gate(BE *be) {
    Emit *e = be->e;
    ei(e, enc_ldr(2, 16, 28, (unsigned)OFF_FPCR));
    /* ubfx w17, w16, #22, #2 */
    ei(e, 0x53000000u | (22u << 16) | (23u << 10) | (16u << 5) | 17);
    return cbnz_fwd(e, 0, 17);
}

/* Shared tail of the NaN-result-gated vector replays: after the result
 * lands in v2, v16 = per-lane (v2 == v2) — a zero lane is a NaN and
 * re-runs the insn in the interpreter. `cmeq` is the arrangement-correct
 * FCMEQ v16, v2, v2 word; Q=0 forms only check the low half. */
static void vop_nan_tail(BE *be, const IROp *o, unsigned rd, int Q,
                         u32 cmeq, u8 *slow2) {
    Emit *e = be->e;
    ei(e, cmeq);
    ei(e, 0x9E660000u | (16u << 5) | 16);            /* fmov x16, d16 */
    if (Q) { ei(e, 0x9EAE0000u | (16u << 5) | 17);   /* fmov x17, v16.d[1] */
             ei(e, 0x8A110210u); }                   /* and x16, x16, x17 */
    ei(e, 0xB100041Fu | (16u << 5));                 /* cmn x16, #1 */
    u8 *slow = bcond_fwd(e, 1);                      /* b.ne: NaN lane */
    icount_add(be, 1);
    vop_slowpath(be, o, slow, slow2);
    vop_dst(be, 2, rd);
}
/* FCMEQ v16, v2, v2 words for the tail: S/D by sz, and the half form. */
#define CMEQ_SD(Q, sz) (0x0E20E400u | ((u32)(Q) << 30) | ((u32)(sz) << 22) | \
                        (2u << 16) | (2u << 5) | 16)
#define CMEQ_H(Q)      (0x0E402400u | ((u32)(Q) << 30) | (2u << 16) | \
                        (2u << 5) | 16)

/* Scalar flavor of the same tail: fcmp v2, v2 -> V set means NaN. */
static void vop_nan_tail_sc(BE *be, const IROp *o, unsigned rd, u32 ftype,
                            u8 *slow2) {
    Emit *e = be->e;
    ei(e, 0x1E202008u | (ftype << 22) | (2u << 16) | (2u << 5));
    u8 *slow = bcond_fwd(e, 6);                      /* b.vs: NaN result */
    icount_add(be, 1);
    vop_slowpath(be, o, slow, slow2);
    vop_dst(be, 2, rd);
}

static void emit_structure(BE *be, const IROp *o) {
    Emit *e = be->e;
    u32 insn = (u32)o->imm;
    unsigned rt = insn & 31, n = o->cc, regs[4];
    int load = (insn >> 22) & 1;
    int lane = (insn & (1u << 24)) && ((insn >> 14) & 3) != 3;
    materialize_flags(be);
    int base = ra_use(be, o->a);
    // Lane loads merge into the previous contents. Full loads overwrite
    // each register, but leave the old values visible at a fault.
    for (unsigned j = 0; j < n; ++j) {
        unsigned v = (rt + j) & 31;
        regs[j] = load && !lane ? vra_map(be, v) : vra_use(be, v);
    }
    u8 *miss = probe_data(e, load ? 1 : 2, base, o->aux);
    ei(e, enc_addr(16, 2, base));
    // A structure needs consecutive host registers. Only multi-register
    // forms need the v0-v3 scratch group.
    if (n > 1 && (!load || lane))
        for (unsigned j = 0; j < n; ++j) ei(e, enc_vmov16(j, regs[j]));
    ei(e, (insn & ~0x3ffu) | (16u << 5) | (n == 1 ? regs[0] : 0));
    if (n > 1 && load)
        for (unsigned j = 0; j < n; ++j) ei(e, enc_vmov16(regs[j], j));
    icount_add(be, 1);
    defer_exit(be, miss, o, 0, 0)->write = !load;
    if (load)
        for (unsigned j = 0; j < n; ++j) be->vdirty[(rt + j) & 31] = 1;
}

static void emit_vop(BE *be, const IROp *o) {
    Emit *e = be->e;
    u32 insn = (u32)o->imm;
    unsigned rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
    unsigned vclass = VC(o->aux);

    /* the GPR-composed recipes below read/write c->v[] directly */
    if (vclass == VC_MOVI) vra_spill(be, VMOVI_RD(o->aux));
    else if (vclass == VC_FMOVI) vra_spill(be, (o->aux >> 8) & 31);
    else if (vclass == VC_FMOVG) { vra_spill(be, rn); vra_spill(be, rd); }

    switch (vclass) {
        case VC_CRYPTO: {
            // Only the three-register SHA-256 forms encode Rm. Preserve
            // bits 20:16 of the two-register opcodes, including SHA256SU0.
            unsigned n = vra_use(be, rn);
            unsigned d = vra_use(be, rd);
            u32 w = (insn & ~0x3ffu) | (n << 5) | d;
            if (!(insn & (1u << 11))) {
                unsigned m = vra_use(be, rm);
                w = (w & ~(31u << 16)) | (m << 16);
            }
            ei(e, w);
            be->vdirty[rd] = 1;
            break;
        }
        case VC_MOVI: {                          /* pre-expanded pattern */
            unsigned vd = VMOVI_RD(o->aux), q = VMOVI_Q(o->aux);
            unsigned kind = VMOVI_KIND(o->aux);
            emit_imm64(e, 16, o->imm);
            if (kind == 0) {                     /* plain write */
                ei(e, enc_str(3, 16, 28, (unsigned)OFF_V(vd)));
                if (q) ei(e, enc_str(3, 16, 28, (unsigned)OFF_V(vd) + 8));
                else { ei(e, enc_movz(1, 17, 0, 0));
                       ei(e, enc_str(3, 17, 28, (unsigned)OFF_V(vd) + 8)); }
            } else {                             /* ORR (1) / BIC (2) */
                ei(e, enc_ldr(3, 17, 28, (unsigned)OFF_V(vd)));
                ei(e, kind == 2 ? enc_bic(17, 17, 16) : enc_orr(1, 17, 17, 16));
                ei(e, enc_str(3, 17, 28, (unsigned)OFF_V(vd)));
                if (q) {
                    ei(e, enc_ldr(3, 17, 28, (unsigned)OFF_V(vd) + 8));
                    ei(e, kind == 2 ? enc_bic(17, 17, 16)
                                    : enc_orr(1, 17, 17, 16));
                    ei(e, enc_str(3, 17, 28, (unsigned)OFF_V(vd) + 8));
                } else {
                    ei(e, enc_movz(1, 17, 0, 0));
                    ei(e, enc_str(3, 17, 28, (unsigned)OFF_V(vd) + 8));
                }
            }
            break;
        }
        case VC_FMOVI: {                         /* scalar FMOV #imm */
            unsigned vd = (o->aux >> 8) & 31;
            emit_imm64(e, 16, o->imm);
            ei(e, enc_str(3, 16, 28, (unsigned)OFF_V(vd)));
            ei(e, enc_movz(1, 17, 0, 0));
            ei(e, enc_str(3, 17, 28, (unsigned)OFF_V(vd) + 8));
            break;
        }
        case VC_FMOVG: {                         /* gpr <-> fpr bit moves */
            unsigned sf = insn >> 31;
            unsigned opcode = (insn >> 16) & 7;
            int top = (sf == 1 && ((insn >> 22) & 3) == 2 &&
                       ((insn >> 19) & 3) == 1);
            if (opcode == 6) {                   /* to gpr */
                if (o->dst == VREG_ZERO) break;
                if (top)      ei(e, enc_ldr(3, 16, 28, (unsigned)OFF_V(rn) + 8));
                else if (sf)  ei(e, enc_ldr(3, 16, 28, (unsigned)OFF_V(rn)));
                else          ei(e, enc_ldr(2, 16, 28, (unsigned)OFF_V(rn)));
                int hd = ra_def(be, o->dst);
                ei(e, enc_mov(1, (unsigned)hd, 16));
            } else {                             /* from gpr */
                int hsrc = ra_use(be, o->a);
                if (top) {
                    ei(e, enc_str(3, (unsigned)hsrc, 28, (unsigned)OFF_V(rd) + 8));
                } else {
                    if (sf) ei(e, enc_str(3, (unsigned)hsrc, 28, (unsigned)OFF_V(rd)));
                    else {
                        ei(e, enc_mov(0, 16, (unsigned)hsrc));   /* zext32 */
                        ei(e, enc_str(3, 16, 28, (unsigned)OFF_V(rd)));
                    }
                    ei(e, enc_movz(1, 16, 0, 0));
                    ei(e, enc_str(3, 16, 28, (unsigned)OFF_V(rd) + 8));
                }
            }
            break;
        }
        case VC_VF3S: {
            /* Vector FP three-same arithmetic, self-counting: replay onto
             * v0/v1 (FMLA/FMLS accumulate into a preloaded v2), then check
             * the result lanes for NaN — same rationale as VC_F2/F3: a NaN
             * result exposes the interpreter's compiler-chosen NaN operand
             * priority, so re-run those in the interpreter. */
            unsigned Q = (insn >> 30) & 1, sz = (insn >> 22) & 1;
            /* FMLA/FMLS (opc3 0x19) replay natively — fused, exactly the
             * interpreter's __builtin_fma — with Vd preloaded as the
             * accumulator. FADDP (U1 opc3 0x1a) is a plain replay like the
             * rest. */
            int mla = (((insn >> 11) & 0x1f) == 0x19);
            materialize_flags(be);               /* cmn below */
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            if (mla) vop_src(be, 2, rd);
            ei(e, (insn & ~((0x1Fu << 5) | (0x1Fu << 16) | 0x1Fu)) |
                  (1u << 16) | (0u << 5) | 2);
            /* v16 = per-lane (v2 == v2): NaN lanes -> 0 */
            ei(e, 0x0E20E400u | ((u32)Q << 30) | ((u32)sz << 22) |
                  (2u << 16) | (2u << 5) | 16);
            ei(e, 0x9E660000u | (16u << 5) | 16);     /* fmov x16, d16 */
            if (Q) {
                ei(e, 0x9EAE0000u | (16u << 5) | 17); /* fmov x17, v16.d[1] */
                ei(e, 0x8A110210u);                   /* and x16, x16, x17 */
            }
            ei(e, 0xB100041Fu | (16u << 5));          /* cmn x16, #1 */
            u8 *slow = bcond_fwd(e, 1);               /* b.ne: NaN lane */
            icount_add(be, 1);
            vop_slowpath(be, o, slow, NULL);
            vop_dst(be, 2, rd);
            break;
        }
        case VC_F2: {
            /* Scalar FP 2-source arithmetic, self-counting: replay on
             * v0/v1 -> v2 and NaN-gate the result — the interpreter's
             * both-NaN operand priority is a codegen artifact, so a NaN
             * re-runs the insn there (vop_slowpath). */
            unsigned ft = (insn >> 22) & 1;      /* 0 = S, 1 = D */
            materialize_flags(be);               /* fcmp below */
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            ei(e, (insn & ~((0x1Fu << 5) | (0x1Fu << 16) | 0x1Fu)) |
                  (1u << 16) | (0u << 5) | 2);
            vop_nan_tail_sc(be, o, rd, ft, NULL);
            break;
        }
        case VC_F3: {
            /* Scalar FMADD family: replay the guest word itself — fused,
             * exactly the interpreter's __builtin_fma (a hardware fmadd on
             * this host) — and NaN-gate the result for the operand-priority
             * NaN selection. */
            unsigned ft = (insn >> 22) & 1;
            unsigned ra = (insn >> 10) & 31;
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            vop_src(be, 3, ra);
            ei(e, (insn & ~((0x1Fu << 16) | (0x1Fu << 10) | (0x1Fu << 5) |
                            0x1Fu)) |
                  (1u << 16) | (3u << 10) | (0u << 5) | 2);
            vop_nan_tail_sc(be, o, rd, ft, NULL);
            break;
        }
        case VC_FCVTH: {
            /* FP16 precision converts (scalar FCVT h<->s/d, vector FCVTL/
             * FCVTN); self-counting, NaN-gated. The interpreter's portable
             * narrow routine canonicalizes NaN payloads where native fcvt
             * preserves them, so a NaN operand re-runs in the interpreter:
             * check the single/double side (result for widen, source for
             * narrow), which is what a bare fcmp/fcmeq can see. */
            int scalar = (insn >> 28) & 1;
            u8 *slow;
            materialize_flags(be);                       /* fcmp/cmn clobber NZCV */
            vop_src(be, 0, rn);                          /* v0 = Vn */
            /* renumber the guest fcvt: Rn -> v0, Rd -> v2 (imm/opcode fields,
             * incl. the two-misc Rm slot, stay put) */
            u32 w = (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2;
            if (scalar) {
                unsigned ftype = (insn >> 22) & 3, opc = (insn >> 15) & 0x3f;
                int widen = (opc == 0x4 || opc == 0x5);
                ei(e, w);                                /* v2 = fcvt result */
                unsigned creg = widen ? 2u : 0u;
                unsigned cft  = widen ? (opc == 0x5 ? 1u : 0u) : (ftype & 1u);
                ei(e, 0x1E202008u | (cft << 22) | (creg << 5));  /* fcmp reg,#0 */
                slow = bcond_fwd(e, 6);                  /* b.vs: NaN */
            } else {
                unsigned Q = (insn >> 30) & 1, opc = (insn >> 12) & 0x1f;
                int widen = (opc == 0x17);               /* FCVTL(2) */
                if (!widen && Q) vop_src(be, 2, rd);     /* FCVTN2 keeps low 64 */
                ei(e, w);                                /* v2 = fcvtl/fcvtn */
                unsigned creg = widen ? 2u : 0u;         /* both are .4s (128b) */
                /* fcmeq v16.4s, creg, creg : NaN lanes -> 0, then AND both
                 * 64-bit halves and test against all-ones. */
                ei(e, 0x0E20E400u | (1u << 30) | (creg << 16) | (creg << 5) | 16);
                ei(e, 0x9E660000u | (16u << 5) | 16);    /* fmov x16, d16 */
                ei(e, 0x9EAE0000u | (16u << 5) | 17);    /* fmov x17, v16.d[1] */
                ei(e, 0x8A110210u);                      /* and x16, x16, x17 */
                ei(e, 0xB100041Fu | (16u << 5));         /* cmn x16, #1 */
                slow = bcond_fwd(e, 1);                  /* b.ne: NaN lane */
            }
            icount_add(be, 1);
            vop_slowpath(be, o, slow, NULL);
            vop_dst(be, 2, rd);
            break;
        }
        case VC_H1: {   /* scalar half 1-source (self-counting). FMOV is a bit
                         * copy, and FABS/FNEG are the sign bit -- exact, and
                         * they raise nothing, so gating them would hand a
                         * signaling NaN operand an IOC from the gate's own
                         * compare. FSQRT replays native + NaN gate (interp
                         * canonicalizes). */
            unsigned opc = (insn >> 15) & 0x3f;
            vop_src(be, 0, rn);                          /* v0 = Vn */
            u32 w = (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2;
            if (opc <= 0x2) {                            /* FMOV/FABS/FNEG */
                ei(e, w);                                /* fmov h2, h0 */
                icount_add(be, 1);
                vop_dst(be, 2, rd);
                break;
            }
            materialize_flags(be);
            ei(e, w);                                    /* fabs/fneg/fsqrt h2,h0 */
            ei(e, 0x1EE02008u | (2u << 5));              /* fcmp h2, #0 : NaN? */
            u8 *slow = bcond_fwd(e, 6);                  /* b.vs */
            icount_add(be, 1);
            vop_slowpath(be, o, slow, NULL);
            vop_dst(be, 2, rd);
            break;
        }
        case VC_H2: {   /* scalar half 2-source arith: replay native + NaN gate
                         * (single ops, so native half == the interpreter's
                         * double). FMAX/FMIN(NM) declined by be_vop_ok. */
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            u32 w = (insn & ~((0x1Fu << 5) | (0x1Fu << 16) | 0x1Fu)) |
                    (1u << 16) | (0u << 5) | 2;
            ei(e, w);                                    /* fadd/.../fnmul h2,h0,h1 */
            ei(e, 0x1EE02008u | (2u << 5));              /* fcmp h2, #0 : NaN? */
            u8 *slow = bcond_fwd(e, 6);
            icount_add(be, 1);
            vop_slowpath(be, o, slow, NULL);
            vop_dst(be, 2, rd);
            break;
        }
        case VC_H3: {   /* half FMADD family. The interpreter computes in double
                         * and narrows once via f64_to_f16 -- a native half FMA
                         * would differ (a tiny addend below double's ULP), so
                         * mirror it: widen exact to double, double FMA, fcvt
                         * h,d (single narrow). NaN-gated. */
            unsigned ra = (insn >> 10) & 31;
            int o1 = (insn >> 21) & 1, o0 = (insn >> 15) & 1;
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            vop_src(be, 3, ra);
            ei(e, 0x1EE2C000u | (0u << 5) | 0);          /* fcvt d0, h0 */
            ei(e, 0x1EE2C000u | (1u << 5) | 1);          /* fcvt d1, h1 */
            ei(e, 0x1EE2C000u | (3u << 5) | 3);          /* fcvt d3, h3 */
            ei(e, 0x1F400000u | ((u32)o1 << 21) | (1u << 16) |
                  ((u32)o0 << 15) | (3u << 10) | (0u << 5) | 2);  /* fmadd d2 */
            ei(e, 0x1E602008u | (2u << 5));              /* fcmp d2, #0 : NaN? */
            u8 *slow = bcond_fwd(e, 6);
            ei(e, 0x1E63C000u | (2u << 5) | 2);          /* fcvt h2, d2 */
            icount_add(be, 1);
            vop_slowpath(be, o, slow, NULL);
            vop_dst(be, 2, rd);
            break;
        }
        case VC_VH3: case VC_VHMULX: {  /* vector half three-same arith / FMULX:
                          * replay native + NaN gate. Single ops (and FMULX's
                          * 0*inf->2 special case) match the interpreter. */
            unsigned Q = (insn >> 30) & 1;
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            u32 w = (insn & ~((0x1Fu << 5) | (0x1Fu << 16) | 0x1Fu)) |
                    (1u << 16) | (0u << 5) | 2;
            ei(e, w);                                    /* v2 = fadd/.../fmulx */
            ei(e, 0x0E402400u | ((u32)Q << 30) | (2u << 16) | (2u << 5) | 16);
            ei(e, 0x9E660000u | (16u << 5) | 16);        /* fmov x16, d16 */
            if (Q) { ei(e, 0x9EAE0000u | (16u << 5) | 17); ei(e, 0x8A110210u); }
            ei(e, 0xB100041Fu | (16u << 5));             /* cmn x16, #1 */
            u8 *slow = bcond_fwd(e, 1);                  /* b.ne: NaN lane */
            icount_add(be, 1);
            vop_slowpath(be, o, slow, NULL);
            vop_dst(be, 2, rd);
            break;
        }
        case VC_VH2M: {   /* vector half two-reg misc: FABS/FNEG/FSQRT/FRINT*
                           * (replay + NaN gate; FRINTX/I also gate on
                           * FPCR.RMode == RN, see rmode_gate) or FCMxx#0
                           * (replay, mask, no gate). */
            unsigned Q = (insn >> 30) & 1;
            unsigned key = (((insn >> 29) & 1) << 6) | (((insn >> 23) & 1) << 5) |
                           ((insn >> 12) & 0x1f);
            int is_cmp = (key == 0x2c || key == 0x6c || key == 0x2d ||
                          key == 0x6d || key == 0x2e);
            /* FABS/FNEG are the sign bit: exact, and they raise nothing, so
             * the gate's own compare must not run on them either. */
            int ungated = is_cmp || key == 0x2f || key == 0x6f;
            u8 *slow2 = NULL;
            vop_src(be, 0, rn);
            u32 w = (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2;
            if (ungated) {                               /* mask / sign bit */
                ei(e, w);                                /* v2 = fcmxx v0,#0 */
                icount_add(be, 1);
                vop_dst(be, 2, rd);
                break;
            }
            materialize_flags(be);
            if (key == 0x59 || key == 0x79) slow2 = rmode_gate(be);
            ei(e, w);                                    /* v2 = replayed op */
            vop_nan_tail(be, o, rd, (int)Q, CMEQ_H(Q), slow2);
            break;
        }
        case VC_VHEST: {  /* vector half FRECPE/FRSQRTE: replay native estimate
                           * + result NaN gate (the interpreter returns a
                           * canonical NaN for NaN/negative inputs; finite
                           * estimates are the architected table). */
            unsigned Q = (insn >> 30) & 1;
            materialize_flags(be);
            vop_src(be, 0, rn);
            ei(e, (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2);
            vop_nan_tail(be, o, rd, (int)Q, CMEQ_H(Q), NULL);
            break;
        }
        case VC_VMISCF: {
            /* Vector two-misc FP (S/D page): replay. The compares need no
             * gate (NaN -> false on both engines, IOC via host flags); the
             * rest are NaN-gated — the interpreter computes the single forms
             * through double, quieting SNaNs the native op preserves, and
             * the estimates canonicalize, so a NaN result re-runs there.
             * FRINTX/I additionally bail unless FPCR.RMode is RN. */
            unsigned Q = (insn >> 30) & 1, sz = (insn >> 22) & 1;
            unsigned key = (((insn >> 29) & 1) << 6) | (((insn >> 23) & 1) << 5) |
                           ((insn >> 12) & 0x1f);
            int is_cmp = (key == 0x2c || key == 0x6c || key == 0x2d ||
                          key == 0x6d || key == 0x2e);
            /* ... and FABS/FNEG, which are the sign bit and raise nothing. */
            int ungated = is_cmp || key == 0x2f || key == 0x6f;
            u8 *slow2 = NULL;
            vop_src(be, 0, rn);
            u32 w = (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2;
            if (ungated) {
                ei(e, w);                                /* v2 = fcmxx / fabs / fneg */
                icount_add(be, 1);
                vop_dst(be, 2, rd);
                break;
            }
            materialize_flags(be);
            if (key == 0x59 || key == 0x79) slow2 = rmode_gate(be);
            ei(e, w);                                    /* v2 = replayed op */
            vop_nan_tail(be, o, rd, (int)Q, CMEQ_SD(Q, sz), slow2);
            break;
        }
        case VC_FRINTS: {
            /* Scalar FRINT: native replay (every mode exists as an
             * instruction); NaN-gated, and the FPCR.RMode-driven modes (X/I)
             * take the helper when the guest mode is not RN. */
            unsigned ftype = (insn >> 22) & 3;
            unsigned opc = (insn >> 15) & 0x3f;
            u8 *slow2 = NULL;
            materialize_flags(be);
            vop_src(be, 0, rn);
            if (opc == 0xe || opc == 0xf) slow2 = rmode_gate(be);
            ei(e, (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2);
            vop_nan_tail_sc(be, o, rd, ftype, slow2);
            break;
        }
        case VC_FX3: {
            /* FMULX/FRECPS/FRSQRTS (S/D vector): native replay + result NaN
             * gate. The interpreter's fused step and the 0*inf special cases
             * match hardware; only NaN propagation (the sign of a negated
             * NaN operand) can differ, and NaN in means NaN out, so the
             * result gate covers it. */
            unsigned Q = (insn >> 30) & 1, sz = (insn >> 22) & 1;
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            ei(e, (insn & ~((0x1Fu << 5) | (0x1Fu << 16) | 0x1Fu)) |
                  (1u << 16) | (0u << 5) | 2);
            vop_nan_tail(be, o, rd, (int)Q, CMEQ_SD(Q, sz), NULL);
            break;
        }
        case VC_FS3: {
            /* AdvSIMD scalar three-same FP: FMULX/FRECPS/FRSQRTS/FABD
             * (NaN-gated) and the mask compares (exact, flags via host). */
            unsigned sz = (insn >> 22) & 1;
            unsigned opc3s = (insn >> 11) & 0x1f;
            int is_cmp = (opc3s == 0x1c || opc3s == 0x1d);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            u32 w = (insn & ~((0x1Fu << 5) | (0x1Fu << 16) | 0x1Fu)) |
                    (1u << 16) | (0u << 5) | 2;
            if (is_cmp) {
                ei(e, w);
                icount_add(be, 1);
                vop_dst(be, 2, rd);
                break;
            }
            materialize_flags(be);
            ei(e, w);
            vop_nan_tail_sc(be, o, rd, sz, NULL);
            break;
        }
        case VC_FPAIRS: {
            /* Scalar pairwise: ADDP.d (integer, exact) / FADDP (NaN-gated). */
            unsigned U = (insn >> 29) & 1, sz = (insn >> 22) & 1;
            vop_src(be, 0, rn);
            u32 w = (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2;
            if (!U) {                                    /* ADDP.d */
                ei(e, w);
                icount_add(be, 1);
                vop_dst(be, 2, rd);
                break;
            }
            materialize_flags(be);
            ei(e, w);
            vop_nan_tail_sc(be, o, rd, sz, NULL);
            break;
        }
        case VC_FELEM: {
            /* Vector FP by-element: replay. The half form's Vm field is
             * only 4 bits (bit 20 carries part of the index) — preserve it.
             * Vd is the accumulator for FMLA/FMLS. */
            unsigned Q = (insn >> 30) & 1, size = (insn >> 22) & 3;
            unsigned opce = (insn >> 12) & 0xf;
            unsigned rmm = (size == 0) ? ((insn >> 16) & 0xf) : rm;
            u32 rmmask = (size == 0) ? (0xFu << 16) : (0x1Fu << 16);
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rmm);
            if (opce == 0x1 || opce == 0x5) vop_src(be, 2, rd);
            ei(e, (insn & ~(rmmask | (0x1Fu << 5) | 0x1Fu)) |
                  (1u << 16) | (0u << 5) | 2);
            vop_nan_tail(be, o, rd, (int)Q,
                         (size == 0) ? CMEQ_H(Q) : CMEQ_SD(Q, size & 1),
                         NULL);
            break;
        }
        case VC_FSELEM: {
            /* Scalar FP by-element (S/D): replay; Vd is the accumulator for
             * FMLA/FMLS. */
            unsigned size = (insn >> 22) & 3;
            unsigned opce = (insn >> 12) & 0xf;
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            if (opce == 0x1 || opce == 0x5) vop_src(be, 2, rd);
            ei(e, (insn & ~((0x1Fu << 16) | (0x1Fu << 5) | 0x1Fu)) |
                  (1u << 16) | (0u << 5) | 2);
            vop_nan_tail_sc(be, o, rd, size & 1, NULL);
            break;
        }
        case VC_FSMISC: {
            /* Scalar estimates + FRECPX (S/D and half pages). The estimates
             * are result-NaN-gated as usual. FRECPX gates on the SOURCE, in
             * the integer domain: the interpreter raises no flag for it, so
             * a signaling NaN must never reach the native op (which would
             * raise IOC) — and an FP-compare gate would raise it too. */
            int half = ((insn >> 17) & 0x1f) == 0x1c;
            unsigned ft = half ? 3u : (((insn >> 22) & 1) ? 1u : 0u);
            unsigned opcm = (insn >> 12) & 0x1f;
            materialize_flags(be);
            vop_src(be, 0, rn);
            if (opcm == 0x1f) {                          /* FRECPX */
                /* NaN iff (operand << (1|17)) unsigned-> above the shifted
                 * exponent mask: S 0xff000000, D 0xffe0000000000000, H
                 * 0xf8000000 (half read via the S view, garbage shifted out). */
                if (ft == 1) {
                    ei(e, 0x9E660000u | (0u << 5) | 16);         /* fmov x16, d0 */
                    ei(e, 0xD3400000u | (63u << 16) | (62u << 10) |
                          (16u << 5) | 16);                      /* lsl x16, #1 */
                    ei(e, enc_movz(1, 17, 0xffe0, 3));           /* x17 = mask */
                    ei(e, 0xEB11021Fu);                          /* cmp x16, x17 */
                } else {
                    unsigned sh = (ft == 3) ? 17u : 1u;
                    ei(e, 0x1E260000u | (0u << 5) | 16);         /* fmov w16, s0 */
                    ei(e, 0x53000000u | ((32u - sh) << 16) |
                          ((31u - sh) << 10) | (16u << 5) | 16); /* lsl w16, #sh */
                    ei(e, enc_movz(0, 17, (ft == 3) ? 0xf800 : 0xff00, 1));
                    ei(e, 0x6B11021Fu);                          /* cmp w16, w17 */
                }
                u8 *slow = bcond_fwd(e, 8);                      /* b.hi: NaN */
                ei(e, (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2);
                icount_add(be, 1);
                vop_slowpath(be, o, slow, NULL);
                vop_dst(be, 2, rd);
                break;
            }
            ei(e, (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2);
            vop_nan_tail_sc(be, o, rd, ft, NULL);
            break;
        }
        case VC_VH3X: {
            /* FP16 three-same extras: FMLA/FMLS (Vd accumulates; native
             * half fmla matches the interpreter's compute-in-double, see
             * ir.h), FRECPS/FRSQRTS (fused step, hardware-exact special
             * cases), FADDP. Replay + result NaN gate. */
            unsigned Q = (insn >> 30) & 1;
            unsigned keyh = (((insn >> 29) & 1) << 4) | (((insn >> 23) & 1) << 3) |
                            ((insn >> 11) & 7);
            materialize_flags(be);
            vop_src(be, 0, rn);
            vop_src(be, 1, rm);
            if (keyh == 0x01 || keyh == 0x09) vop_src(be, 2, rd);
            ei(e, (insn & ~((0x1Fu << 5) | (0x1Fu << 16) | 0x1Fu)) |
                  (1u << 16) | (0u << 5) | 2);
            vop_nan_tail(be, o, rd, (int)Q, CMEQ_H(Q), NULL);
            break;
        }
        default: {
            /* VC_F1's FSQRT is self-counted (ir.h): the x86 backend has to
             * NaN-gate it, so the frontend keeps it out of ninsns for every
             * host. This backend replays the guest fsqrt natively and needs
             * no gate, but it still owes the inline count.
             * VC_F1 is the sole self-counted class reaching this point;
             * the rest have their own cases above, which count there. */
            if (vop_self_counted(vclass, insn)) icount_add(be, 1);
            /* Renumber-and-replay. Vector sources -> v0 (Rn), v1 (Rm);
             * Vd preloaded into the result reg v2 for the read-modify
             * forms (BSL/BIT/BIF, INS). GPR-linked forms use x16. */
            unsigned opc3 = (insn >> 11) & 0x1f;
            int has_rm = (vclass == VC_BITW || vclass == VC_INT3 || vclass == VC_SAT3 ||
                          vclass == VC_CM3 || vclass == VC_MINMAX ||
                          vclass == VC_MUL3 || vclass == VC_PAIRI ||
                          vclass == VC_VFCM || vclass == VC_VHCM ||
                          vclass == VC_S3S || vclass == VC_PERM || vclass == VC_DIFF ||
                          vclass == VC_FCSEL || vclass == VC_FCCMP ||
                          (vclass == VC_FCMP && !((insn >> 3) & 1)));
            unsigned opc = (insn >> 12) & 15;
            int high = (insn >> 30) & 1;
            int reads_rd = (vclass == VC_MUL3 && opc3 == 0x12)
                        || (vclass == VC_DIFF && (opc == 5 || opc == 8 || opc == 10 ||
                                                (high && (opc == 4 || opc == 6))))
                        || (vclass == VC_SATN && high)
                        || (vclass == VC_2MISC && ((insn >> 12) & 31) == 6)
                        || (vclass == VC_BITW && ((insn >> 29) & 1) &&
                            ((insn >> 22) & 3) != 0)     /* BSL/BIT/BIF */
                        || (vclass == VC_COPY && ((insn >> 29) & 1))   /* INS(elem) */
                        || (vclass == VC_COPY && ((insn >> 11) & 0xf) == 3
                            && !((insn >> 29) & 1))      /* INS(general) */
                        || (vclass == VC_2MISC && ((insn >> 12) & 0x1f) == 0x12
                            && ((insn >> 30) & 1))       /* XTN2 keeps low */
                        || (vclass == VC_SHIFTI && high && (opc3 == 0x10 || opc3 == 0x11))
                        || ((vclass == VC_SHIFTI || vclass == VC_SSHIFTI)
                            && (opc3 == 2 || opc3 == 6)); /* S/U[R]SRA */
            int gpr_src = (vclass == VC_CVTIF) ||
                          (vclass == VC_COPY &&
                           !((insn >> 29) & 1) &&
                           (((insn >> 11) & 0xf) == 1 ||   /* DUP (general) */
                            ((insn >> 11) & 0xf) == 3));   /* INS (general) */
            int gpr_dst = (vclass == VC_CVTFI) ||
                          (vclass == VC_COPY &&
                           !((insn >> 29) & 1) &&
                           (((insn >> 11) & 0xf) == 5 ||   /* SMOV */
                            ((insn >> 11) & 0xf) == 7));   /* UMOV */
            (void)opc3;

            if (vclass == VC_FCSEL) flags_to_host(be);
            if (vclass == VC_FCCMP) flags_to_host(be);   /* reads + writes */
            if (vclass == VC_FCMP) materialize_flags(be);   /* fcmp clobbers */
            u32 w = insn & ~0x1Fu;               /* clear Rd */
            if (gpr_dst) {
                /* A conversion to ZR can still raise FPSR exceptions. */
                if (o->dst == VREG_ZERO && vclass != VC_CVTFI) break;
                vop_src(be, 0, rn);
                w = (w & ~(0x1Fu << 5)) | (0u << 5) | 16;    /* Rn=v0, Rd=x16 */
                ei(e, w);
                if (o->dst == VREG_ZERO) break;
                int hd = ra_def(be, o->dst);
                ei(e, enc_mov(1, (unsigned)hd, 16));
                break;
            }
            if (gpr_src) {
                int hsrc = ra_use(be, o->a);
                ei(e, enc_mov(1, 16, (unsigned)hsrc));
                w = (w & ~(0x1Fu << 5)) | (16u << 5) | 2;    /* Rn=x16, Rd=v2 */
                if (reads_rd)                    /* INS (general) */
                    vop_src(be, 2, rd);
                ei(e, w);
                vop_dst(be, 2, rd);
                break;
            }
            /* vector-only (or FCMP, which writes NZCV instead of Vd) */
            vop_src(be, 0, rn);
            if (has_rm) vop_src(be, 1, rm);
            if (reads_rd) vop_src(be, 2, rd);
            w = (w & ~((0x1Fu << 5) | (0x1Fu << 16))) | (0u << 5) | 2;
            if (has_rm) w |= 1u << 16;
            else        w |= (insn & (0x1Fu << 16));   /* keep imm fields */
            if (vclass == VC_SHIFTI || vclass == VC_SSHIFTI)
                /* bits 22:16 are immh:immb */
                w = (insn & ~((0x1Fu << 5) | 0x1Fu)) | (0u << 5) | 2;
            if (vclass == VC_FCMP || vclass == VC_FCCMP) {
                w = (insn & ~((0x1Fu << 5) | (0x1Fu << 16))) | (0u << 5);
                if (vclass == VC_FCCMP || !((insn >> 3) & 1))
                    w |= 1u << 16;               /* Rm=v1 */
                ei(e, w);                        /* host NZCV = result */
                ei(e, 0xD53B4200u | 16);         /* mrs x16, nzcv */
                ei(e, enc_str(2, 16, 28, (unsigned)OFF_NZCV));
                be->fl = FL_MEM;
                break;
            }
            if (vclass == VC_SATN || vclass == VC_SAT3) {
                /* Accumulate only this instruction's QC bit in the guest. */
                ei(e, 0xd53b4431u);              /* mrs x17, fpsr */
                ei(e, 0xd51b443fu);              /* msr fpsr, xzr */
                ei(e, w);
                ei(e, 0xd53b4430u);              /* mrs x16, fpsr */
                ei(e, 0xd51b4431u);              /* msr fpsr, x17 */
                ei(e, enc_ldr(2, 17, 28, offsetof(CPU, fpsr)));
                ei(e, enc_orr(0, 17, 17, 16));
                ei(e, enc_str(2, 17, 28, offsetof(CPU, fpsr)));
            } else {
                ei(e, w);
            }
            vop_dst(be, 2, rd);
            break;
        }
    }
}

/* ---- inline atomics (IRO_ATOMIC; decode.c ldst_exclusive/ldst_atomic are
 * the reference) ---- */

static void cbnz_to(Emit *e, int w, unsigned rt, const u8 *target) {
    s64 off = target - e->rx;
    ei(e, ((u32)w << 31) | 0x35000000u |
          ((((u32)(off >> 2)) & 0x7FFFFu) << 5) | rt);
}
/* exclusives/ordered encodings, size-suffixed, [Xn] addressing */
static u32 enc_ldaxr(unsigned szl, unsigned rt, unsigned rn) {
    return ((u32)szl << 30) | 0x085FFC00u | (rn << 5) | rt;
}
static u32 enc_stlxr(unsigned szl, unsigned rs, unsigned rt, unsigned rn) {
    return ((u32)szl << 30) | 0x0800FC00u | (rs << 16) | (rn << 5) | rt;
}
static u32 enc_ldar(unsigned szl, unsigned rt, unsigned rn) {
    return ((u32)szl << 30) | 0x08DFFC00u | (rn << 5) | rt;
}
static u32 enc_stlr(unsigned szl, unsigned rt, unsigned rn) {
    return ((u32)szl << 30) | 0x089FFC00u | (rn << 5) | rt;
}
static u32 enc_eor(unsigned rd, unsigned rn, unsigned rm) {   /* 64-bit */
    return 0xCA000000u | (rm << 16) | (rn << 5) | rd;
}
static u32 enc_ldrb_off(unsigned rt, unsigned rn, unsigned off) {
    return 0x39400000u | (off << 10) | (rn << 5) | rt;
}
static u32 enc_strb_off(unsigned rt, unsigned rn, unsigned off) {
    return 0x39000000u | (off << 10) | (rn << 5) | rt;
}

#define OFF_EXCL_VALID ((unsigned)offsetof(CPU, excl_valid))
#define OFF_EXCL_ADDR  ((unsigned)offsetof(CPU, excl_addr))
#define OFF_EXCL_SIZE  ((unsigned)offsetof(CPU, excl_size))
#define OFF_EXCL_VAL   ((unsigned)offsetof(CPU, excl_val))

/* One IRO_ATOMIC (mirrors backend_x86_64.c). Fast path: align gate + probe
 * + ldaxr/stlxr sequence; result converges in x16. Slow path re-runs the
 * insn via jit_exec1 (self-counting; the fast path bumps icount inline). */
static void emit_atomic(BE *be, const IRBlock *ir, int i) {
    Emit *e = be->e;
    const IROp *o = &ir->ops[i];
    unsigned kind = AT_KIND(o->aux), szl = AT_SZL(o->aux);
    unsigned sz = 1u << szl;
    int is_load_kind = (kind == AT_LDX || kind == AT_LDAR);
    int need = is_load_kind ? 1 : 2;
    int uses_b = !(kind == AT_LDX || kind == AT_LDAR);

    materialize_flags(be);
    int hb = uses_b ? ra_use(be, o->b) : -1;
    int hs = (kind == AT_CAS) ? ra_use(be, o->cc) : -1;
    int ha = ra_use(be, o->a);
    ei(e, enc_mov(1, 1, (unsigned)ha));           /* x1 = va */

    u8 *slow1 = NULL, *miss;
    {
        if (sz > 1) {                             /* alignment gate */
            ei(e, enc_andi64(16, 1, 0, szl - 1)); /* and x16, x1, #sz-1 */
            slow1 = cbnz_fwd(e, 1, 16);
        }
        miss = probe_data(e, need, 1, 1);          /* aligned: no cross */
        ei(e, enc_addr(17, 2, 1));               /* x17 = host ptr */
    }

    icount_add(be, 1);                            /* retires from here */

    switch (kind) {
        case AT_LDX:
            ei(e, enc_ldst0(szl, 1, 16, 17));     /* zero-extended load */
            ei(e, enc_str(3, 1, 28, OFF_EXCL_ADDR));
            ei(e, enc_movz(1, 2, sz, 0));
            ei(e, enc_str(3, 2, 28, OFF_EXCL_SIZE));
            ei(e, enc_str(3, 16, 28, OFF_EXCL_VAL));
            ei(e, enc_movz(0, 2, 1, 0));
            ei(e, enc_strb_off(2, 28, OFF_EXCL_VALID));
            if (AT_ACQ(o->aux)) ei(e, 0xD50339BFu);   /* dmb ishld */
            break;
        case AT_STX: {
            ei(e, enc_ldrb_off(16, 28, OFF_EXCL_VALID));
            u8 *f1 = cbz_fwd(e, 0, 16);
            ei(e, enc_ldr(3, 16, 28, OFF_EXCL_ADDR));
            ei(e, enc_eor(16, 16, 1));
            u8 *f2 = cbnz_fwd(e, 1, 16);
            ei(e, enc_ldr(3, 16, 28, OFF_EXCL_SIZE));
            ei(e, 0xF100001Fu | ((u32)sz << 10) | (16u << 5));  /* cmp x16,#sz */
            u8 *f3 = bcond_fwd(e, 1);             /* b.ne fail */
            ei(e, enc_ldr(3, 2, 28, OFF_EXCL_VAL));   /* expected */
            const u8 *loop = e->rx;
            ei(e, enc_ldaxr(szl, 16, 17));
            ei(e, enc_cmp(16, 2));
            u8 *f4 = bcond_fwd(e, 1);             /* memory changed: fail */
            ei(e, enc_stlxr(szl, 16, (unsigned)hb, 17));
            cbnz_to(e, 0, 16, loop);
            ei(e, enc_movz(1, 16, 0, 0));         /* success: status 0 */
            u8 *join = b_fwd(e);
            fwd_here(e, f1); fwd_here(e, f2); fwd_here(e, f3); fwd_here(e, f4);
            ei(e, enc_movz(1, 16, 1, 0));         /* status 1 */
            fwd_here(e, join);
            ei(e, enc_strb_off(31, 28, OFF_EXCL_VALID));   /* strb wzr */
            break;
        }
        case AT_LDAR:
            ei(e, enc_ldar(szl, 16, 17));
            break;
        case AT_STLR:
            ei(e, enc_stlr(szl, (unsigned)hb, 17));
            break;
        case AT_SWP: {
            const u8 *loop = e->rx;
            ei(e, enc_ldaxr(szl, 16, 17));
            ei(e, enc_stlxr(szl, 2, (unsigned)hb, 17));
            cbnz_to(e, 0, 2, loop);
            break;
        }
        case AT_LDADD: case AT_LDCLR: case AT_LDEOR: case AT_LDSET: {
            const u8 *loop = e->rx;
            ei(e, enc_ldaxr(szl, 16, 17));
            switch (kind) {
                case AT_LDADD: ei(e, enc_addr(2, 16, (unsigned)hb)); break;
                case AT_LDCLR: ei(e, enc_bic(2, 16, (unsigned)hb)); break;
                case AT_LDEOR: ei(e, enc_eor(2, 16, (unsigned)hb)); break;
                default:       ei(e, enc_orr(1, 2, 16, (unsigned)hb)); break;
            }
            ei(e, enc_stlxr(szl, 1, 2, 17));      /* status in w1 (va dead) */
            cbnz_to(e, 0, 1, loop);
            break;
        }
        case AT_LDSMAX: case AT_LDSMIN: case AT_LDUMAX: case AT_LDUMIN: {
            /* ldaxr/stlxr loop; new value = compare-select of old vs operand
             * at the access width/signedness (decode.c LSE_RMW cases 4-7).
             * Sub-word compares run on sign/zero-extended copies in x1/x2;
             * csel then picks between the raw registers (same low bytes). */
            int sgn = (kind == AT_LDSMAX || kind == AT_LDSMIN);
            int mx = (kind == AT_LDSMAX || kind == AT_LDUMAX);
            unsigned cond = sgn ? (mx ? 0xCu : 0xBu)       /* GT / LT */
                                : (mx ? 0x8u : 0x3u);      /* HI / LO */
            const u8 *loop = e->rx;
            ei(e, enc_ldaxr(szl, 16, 17));        /* x16 = old (zext) */
            unsigned co = 16, cb = (unsigned)hb;
            if (szl < 3) {
                if (sgn) {                        /* sxt{b,h,w} x2/x1 */
                    u32 imms = (8u << szl) - 1;
                    ei(e, 0x93400000u | (imms << 10) | (16u << 5) | 2);
                    ei(e, 0x93400000u | (imms << 10) | ((u32)hb << 5) | 1);
                    co = 2; cb = 1;
                } else {                          /* truncate the operand */
                    ei(e, enc_andi64(1, (unsigned)hb, 0, sz * 8 - 1));
                    cb = 1;
                }
            }
            ei(e, enc_cmp(co, cb));
            ei(e, 0x9A800000u | ((u32)hb << 16) | (cond << 12) |   /* csel */
                  (16u << 5) | 2);                /* x2 = old wins ? x16 : hb */
            ei(e, enc_stlxr(szl, 1, 2, 17));
            cbnz_to(e, 0, 1, loop);
            break;
        }
        case AT_CAS: {
            unsigned hexp = (unsigned)hs;
            if (szl < 3) {                        /* compare truncated */
                ei(e, enc_andi64(2, (unsigned)hs, 0, sz * 8 - 1));
                hexp = 2;
            }
            const u8 *loop = e->rx;
            ei(e, enc_ldaxr(szl, 16, 17));
            ei(e, enc_cmp(16, hexp));
            u8 *out = bcond_fwd(e, 1);            /* b.ne: no store */
            ei(e, enc_stlxr(szl, 1, (unsigned)hb, 17));
            cbnz_to(e, 0, 1, loop);
            fwd_here(e, out);
            break;
        }
    }
    u8 *done = b_fwd(e);

    /* ---- slow path: re-run the insn in the interpreter ---- */
    second_way(e, miss, !is_load_kind);
    fwd_here(e, slow1);
    slow_store_dirty(be);
    ei(e, enc_mov(1, 0, 28));                     /* jit_exec1(c, pc, insn) */
    guest_address(be, 1, o->imm2pc);
    ei(e, enc_movz(0, 2, (u32)o->imm & 0xffff, 0));
    ei(e, enc_movk(0, 2, ((u32)o->imm >> 16) & 0xffff, 1));
    ei(e, enc_ldr(3, 16, 27, (unsigned)offsetof(JitEnv, helper_exec1)));
    call_helper(be);
    u8 *ok = cbz_fwd(e, 0, 0);
    exit_plain(be, o->icnt);
    fwd_here(e, ok);
    slow_reload_clobbered(be);
    if (o->dst != VREG_ZERO)
        ld_home(be, 16, o->dst);
    fwd_here(e, done);

    if (o->dst != VREG_ZERO) {
        int hd = ra_def(be, o->dst);
        ei(e, enc_mov(1, (unsigned)hd, 16));
    }
    be->fl = FL_MEM;
}

static int emit_op(BE *be, const IRBlock *ir, int i);

static int stack_access(const IROp *o) {
    return o->a == VREG_SP && o->op >= IRO_LD && o->op <= IRO_STV;
}

/* Until SP changes, several independent accesses can share one translation.
 * Require a single readable, writable page so no COW write can replace its
 * backing during the block. Misses exit before the first guest instruction. */
static unsigned stack_span(BE *be, const IRBlock *ir) {
    int count = 0, i = 0;
    s64 lo = INT64_MAX, hi = INT64_MIN;
    for (; i < ir->n; ++i) {
        const IROp *o = &ir->ops[i];
        if (o->dst == VREG_SP || o->op == IRO_CALL1 || o->op == IRO_CPUST) break;
        if (!stack_access(o)) continue;
        s64 a = (s64)o->imm, b = a + (1 << o->cc);
        if (a < lo) lo = a;
        if (b > hi) hi = b;
        /* Consecutive scalar operations already share a probe. */
        if (!i || o->op >= IRO_LDV || ir->ops[i - 1].op < IRO_LD ||
            ir->ops[i - 1].op > IRO_ST || ir->ops[i - 1].a != VREG_SP)
            ++count;
    }
    if (count < 3 || hi - lo > 192) return 0;
    be->stack_lo = lo;
    be->stack_end = i;
    return (unsigned)(hi - lo);
}

static void emit_stack(BE *be, const IROp *o) {
    Emit *e = be->e;
    unsigned addr = 23, d = (unsigned)((s64)o->imm - be->stack_lo);
    unsigned szl = o->cc, op;
    if (d & ((1u << szl) - 1)) {
        enc_addsub_imm(e, 0, 17, addr, d);
        addr = 17;
        d = 0;
    }
    if (o->op == IRO_LDV || o->op == IRO_STV) {
        unsigned vn = MDESC_RT(o->aux);
        int load = o->op == IRO_LDV;
        int hv = load ? vra_def(be, vn) : vra_use(be, vn);
        op = enc_ldst0(szl & 3, load, hv, addr) | vector_access(szl);
    } else {
        int rt = o->op == IRO_LD ? ra_def(be, o->dst) : ra_use_zr(be, o->b);
        op = enc_ldst0(szl, access_op(o), rt, addr);
    }
    ei(e, op | ((d >> szl) << 10));
}

int be_emit_block(Emit *e, Emit *slow, JitEnv *env, JBlock *b, const struct IRBlock *ir) {
    /* ir->n is bounded by IR_MAX_OPS and includes a terminal branch. */
    DeferredExit exits[ir->n];
    BE be;
    memset(&be, 0, sizeof be);
    be.next_exit = exits;
    be.e = e;
    be.env = env;
    be.b = b;
    for (int v = 0; v < RESIDENT; v++) be.v2h[v] = (s8)(19 + v);
    for (int v = RESIDENT; v < VREG_N; v++) be.v2h[v] = -1;
    be.v2h[VREG_SP] = REG_SP;
    for (int h = 0; h < HREG_N; h++) be.h2v[h] = VREG_N;
    for (int v = 0; v < 32; v++) be.vv2h[v] = -1;
    for (int h = 0; h < 32; h++) be.vh2v[h] = 32;
    be.fl = FL_MEM;
    /* Cap every chain, including tight backwards branches, at this thread's
     * quantum. Restore the PC on the exit path because direct jumps skip it. */
    ei(e, enc_cmp(REG_COUNT, REG_LIMIT));
    u8 *cold = bcond_fwd(e, 2);  /* b.hs */
    u8 *stack_miss = NULL;
    unsigned span = b->split_stack ? 0 : stack_span(&be, ir);
    if (span) {
        unsigned va = data_address(e, REG_SP, be.stack_lo);
        stack_miss = probe_data(e, 2, va, span);
        ei(e, enc_addr(23, 2, va));
    }

    for (int i = 0; i < ir->n && !e->overflow; )
        i += emit_op(&be, ir, i);

    if (e->overflow) return -1;
    /* Pack adjacent fast paths together. A miss emits at most eight
     * helper calls plus the register file save and restore. Finish large
     * blocks inline when the nearby cold area runs low. */
    be.e = slow;
    fwd_here(slow, cold);
    fwd_here(slow, stack_miss);
    guest_address(&be, 16, b->pc);
    b_to(slow, env->save_pc_rx);
    for (DeferredExit *m = exits; m != be.next_exit && !be.e->overflow; ++m) {
        if (slow->rw_end - slow->rw < JIT_EXIT_RESERVE)
            be.e = e;
        emit_deferred_exit(&be, m);
    }
    return e->overflow || slow->overflow ? -1 : 0;
}

static void emit_call1(BE *be, const IROp *o) {
    Emit *e = be->e;
    sync_all(be);
    materialize_flags(be);
    invalidate_all(be);
    ei(e, enc_mov(1, 0, 28));                     /* x0 = CPU* */
    guest_address(be, 1, o->imm);                     /* x1 = guest pc */
    ei(e, enc_movz(0, 2, o->aux & 0xffff, 0));    /* w2 = insn */
    ei(e, enc_movk(0, 2, o->aux >> 16, 1));
    ei(e, enc_ldr(3, 16, 27, (unsigned)offsetof(JitEnv, helper_exec1)));
    call_helper(be);
    u8 *cont = cbz_fwd(e, 0, 0);                  /* cbz w0, cont */
    exit_plain(be, o->icnt);
    fwd_here(e, cont);
    be->fl = FL_MEM;
}

/* Emits ir->ops[i]; returns how many IR ops were consumed (terminal
 * conditional branches consume their paired fallthrough IRO_JMP). */
static int emit_op(BE *be, const IRBlock *ir, int i) {
    Emit *e = be->e;
    const IROp *o = &ir->ops[i];
    int w = o->w;
    if (i < be->stack_end && stack_access(o)) {
        emit_stack(be, o);
        return 1;
    }

    switch (o->op) {
        case IRO_NOP:
            break;
        case IRO_PCREL:
            guest_address(be, (unsigned)ra_def(be, o->dst), o->imm);
            break;
        case IRO_MOVI: {
            int hd = ra_def(be, o->dst);
            emit_imm64(e, (unsigned)hd, w ? o->imm : (u32)o->imm);
            break;
        }
        case IRO_MOV: {
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            ei(e, enc_mov(w, (unsigned)hd, (unsigned)ha));
            break;
        }
        case IRO_MOVK: {
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            if (hd != ha) ei(e, enc_mov(1, (unsigned)hd, (unsigned)ha));
            ei(e, enc_movk(w, (unsigned)hd,
                           (unsigned)((o->imm >> o->cc) & 0xffff),
                           (unsigned)(o->cc / 16)));
            break;
        }

        case IRO_ADD:  alu3(be, w, 0x0B000000u, o->dst, o->a, o->b); break;
        case IRO_SUB:  alu3(be, w, 0x4B000000u, o->dst, o->a, o->b); break;
        case IRO_AND:  alu3(be, w, 0x0A000000u, o->dst, o->a, o->b); break;
        case IRO_BIC:  alu3(be, w, 0x0A200000u, o->dst, o->a, o->b); break;
        case IRO_ORR:  alu3(be, w, 0x2A000000u, o->dst, o->a, o->b); break;
        case IRO_ORN:  alu3(be, w, 0x2A200000u, o->dst, o->a, o->b); break;
        case IRO_EOR:  alu3(be, w, 0x4A000000u, o->dst, o->a, o->b); break;
        case IRO_EON:  alu3(be, w, 0x4A200000u, o->dst, o->a, o->b); break;
        case IRO_ADC: case IRO_ADCS: case IRO_SBC: case IRO_SBCS: {
            /* Native adc/sbc; guest C must be in host NZCV first. The non-S
             * (and flags-dead) forms leave host NZCV untouched, so the lazy
             * flag state is unaffected. */
            static const u32 base[4] = { 0x1A000000u, 0x3A000000u,
                                         0x5A000000u, 0x7A000000u };
            int S = (o->op == IRO_ADCS || o->op == IRO_SBCS) &&
                    !o->flags_dead;
            int sbc = (o->op == IRO_SBC || o->op == IRO_SBCS);
            if (o->flags_dead && o->dst == VREG_ZERO) break;   /* fully dead */
            flags_to_host(be);
            alu3(be, w, base[(sbc << 1) | S], o->dst, o->a, o->b);
            if (S) set_flags_state(be, ir, i);
            break;
        }
        case IRO_ADDS:
            alu3(be, w, o->flags_dead ? 0x0B000000u : 0x2B000000u,
                 o->dst, o->a, o->b);
            if (!o->flags_dead) set_flags_state(be, ir, i);
            break;
        case IRO_SUBS:
            alu3(be, w, o->flags_dead ? 0x4B000000u : 0x6B000000u,
                 o->dst, o->a, o->b);
            if (!o->flags_dead) set_flags_state(be, ir, i);
            break;
        case IRO_ANDS:
            alu3(be, w, o->flags_dead ? 0x0A000000u : 0x6A000000u,
                 o->dst, o->a, o->b);
            if (!o->flags_dead) set_flags_state(be, ir, i);
            break;
        case IRO_BICS:
            alu3(be, w, o->flags_dead ? 0x0A200000u : 0x6A200000u,
                 o->dst, o->a, o->b);
            if (!o->flags_dead) set_flags_state(be, ir, i);
            break;

        case IRO_ADDI: case IRO_ADDIS: case IRO_SUBI: case IRO_SUBIS: {
            int S = (o->op == IRO_ADDIS || o->op == IRO_SUBIS) &&
                    !o->flags_dead;
            int sub = (o->op == IRO_SUBI || o->op == IRO_SUBIS);
            u64 imm = w ? o->imm : (u32)o->imm;
            int ha = ra_use(be, o->a);
            int hd = S && o->dst == VREG_ZERO ? 31 : ra_def(be, o->dst);
            u32 base = sub ? (S ? 0x71000000u : 0x51000000u)
                           : (S ? 0x31000000u : 0x11000000u);
            if ((imm & ~0xfffULL) == 0) {
                ei(e, ((u32)w << 31) | base | ((u32)imm << 10) |
                      ((u32)ha << 5) | (u32)hd);
            } else if ((imm & ~0xfff000ULL) == 0) {
                ei(e, ((u32)w << 31) | base | (1u << 22) |
                      ((u32)(imm >> 12) << 10) | ((u32)ha << 5) | (u32)hd);
            } else {
                emit_imm64(e, 17, imm);
                u32 rbase = sub ? (S ? 0x6B000000u : 0x4B000000u)
                                : (S ? 0x2B000000u : 0x0B000000u);
                ei(e, ((u32)w << 31) | rbase | (17u << 16) |
                      ((u32)ha << 5) | (u32)hd);
            }
            if (S) set_flags_state(be, ir, i);
            break;
        }
        case IRO_ANDI: case IRO_ANDIS: case IRO_ORRI: case IRO_EORI: {
            if (o->flags_dead && o->dst == VREG_ZERO) break;
            int S = o->op == IRO_ANDIS && !o->flags_dead;
            int ha = ra_use_zr(be, o->a);
            int hd = S && o->dst == VREG_ZERO ? 31 : ra_def(be, o->dst);
            u32 opc = o->op == IRO_ORRI ? 1 : o->op == IRO_EORI ? 2 : S ? 3 : 0;
            u32 base = logical_imm(o->imm, w);
            if (!base) {
                emit_imm64(e, 17, w ? o->imm : (u32)o->imm);
                base = 0x0A000000u | (17u << 16);
            }
            ei(e, ((u32)w << 31) | (opc << 29) | base | ((u32)ha << 5) | (u32)hd);
            if (S) set_flags_state(be, ir, i);
            break;
        }

        case IRO_LSLI: case IRO_LSRI: case IRO_ASRI: {
            unsigned amt = (unsigned)o->imm & (w ? 63 : 31);
            unsigned width = w ? 64 : 32;
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            u32 bfm = (o->op == IRO_ASRI ? 0x13000000u : 0x53000000u) |
                      ((u32)w << 31) | ((u32)w << 22);
            unsigned immr, imms;
            if (o->op == IRO_LSLI) {
                immr = (width - amt) & (width - 1);
                imms = width - 1 - amt;
            } else {
                immr = amt;
                imms = width - 1;
            }
            ei(e, bfm | (immr << 16) | (imms << 10) | ((u32)ha << 5) |
                  (u32)hd);
            break;
        }
        case IRO_RORI: {
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            unsigned amt = (unsigned)o->imm & (w ? 63 : 31);
            ei(e, ((u32)w << 31) | 0x13800000u | ((u32)w << 22) |
                  ((u32)ha << 16) | (amt << 10) | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_LSLV: case IRO_LSRV: case IRO_ASRV: case IRO_RORV: {
            static const u32 op2[] = { 0x2000, 0x2400, 0x2800, 0x2C00 };
            int ha = ra_use(be, o->a);
            int hb = ra_use(be, o->b);
            int hd = ra_def(be, o->dst);
            ei(e, ((u32)w << 31) | 0x1AC00000u | op2[o->op - IRO_LSLV] |
                  ((u32)hb << 16) | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_EXTR: {
            int ha = ra_use(be, o->a);            /* hi */
            int hb = ra_use(be, o->b);            /* lo */
            int hd = ra_def(be, o->dst);
            /* EXTR Rd, Rn, Rm, #lsb: Rn ([9:5]) is the HIGH half, Rm
             * ([20:16]) the LOW half: Rd = (Rn:Rm) >> lsb */
            ei(e, ((u32)w << 31) | 0x13800000u | ((u32)w << 22) |
                  ((u32)hb << 16) | (((u32)o->imm & 63) << 10) |
                  ((u32)ha << 5) | (u32)hd);
            break;
        }

        case IRO_MADD: case IRO_MSUB: {
            int ha = ra_use(be, o->a);
            int hb = ra_use(be, o->b);
            int hr = ra_use_zr(be, o->cc);
            int hd = ra_def(be, o->dst);
            ei(e, ((u32)w << 31) | 0x1B000000u |
                  (o->op == IRO_MSUB ? 0x8000u : 0) | ((u32)hb << 16) |
                  ((u32)hr << 10) | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_SMADDL: case IRO_SMSUBL: case IRO_UMADDL: case IRO_UMSUBL: {
            int ha = ra_use(be, o->a);
            int hb = ra_use(be, o->b);
            int hr = ra_use_zr(be, o->cc);
            int hd = ra_def(be, o->dst);
            u32 base = (o->op == IRO_SMADDL || o->op == IRO_SMSUBL)
                           ? 0x9B200000u : 0x9BA00000u;
            if (o->op == IRO_SMSUBL || o->op == IRO_UMSUBL) base |= 0x8000u;
            ei(e, base | ((u32)hb << 16) | ((u32)hr << 10) | ((u32)ha << 5) |
                  (u32)hd);
            break;
        }
        case IRO_SMULH: case IRO_UMULH: {
            int ha = ra_use(be, o->a);
            int hb = ra_use(be, o->b);
            int hd = ra_def(be, o->dst);
            ei(e, (o->op == IRO_SMULH ? 0x9B407C00u : 0x9BC07C00u) |
                  ((u32)hb << 16) | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_CRC32:
            alu3(be, w, 0x1AC04000u | ((u32)o->cc << 10), o->dst, o->a, o->b);
            break;
        case IRO_UDIV: case IRO_SDIV: {
            int ha = ra_use(be, o->a);
            int hb = ra_use(be, o->b);
            int hd = ra_def(be, o->dst);
            ei(e, ((u32)w << 31) | 0x1AC00800u |
                  (o->op == IRO_SDIV ? 0x400u : 0) | ((u32)hb << 16) |
                  ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_CLZ: {
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            ei(e, ((u32)w << 31) | 0x5AC01000u | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_REV64: {
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            ei(e, 0xDAC00C00u | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_RBIT: {
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            ei(e, ((u32)w << 31) | 0x5AC00000u | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_REV32: {
            int ha = ra_use(be, o->a);
            int hd = ra_def(be, o->dst);
            ei(e, 0x5AC00800u | ((u32)ha << 5) | (u32)hd);
            break;
        }

        case IRO_CSEL: case IRO_CSINC: case IRO_CSINV: case IRO_CSNEG: {
            flags_to_host(be);
            int ha = ra_use_zr(be, o->a);
            int hb = ra_use_zr(be, o->b);
            int hd = ra_def(be, o->dst);
            u32 base = o->op == IRO_CSEL ? 0x1A800000u
                     : o->op == IRO_CSINC ? 0x1A800400u
                     : o->op == IRO_CSINV ? 0x5A800000u : 0x5A800400u;
            ei(e, ((u32)w << 31) | base | ((u32)hb << 16) |
                  ((u32)(o->cc & 15) << 12) | ((u32)ha << 5) | (u32)hd);
            break;
        }
        case IRO_CCMPR: case IRO_CCMNR: case IRO_CCMPI: case IRO_CCMNI: {
            flags_to_host(be);
            int ha = ra_use_zr(be, o->a);
            int is_imm = (o->op == IRO_CCMPI || o->op == IRO_CCMNI);
            int is_cmn = (o->op == IRO_CCMNR || o->op == IRO_CCMNI);
            /* guest nzcv-else value: convert PS_* word to the imm4 */
            u32 f = o->aux;
            u32 nzcv4 = ((f >> 31) & 1) << 3 | ((f >> 30) & 1) << 2 |
                        ((f >> 29) & 1) << 1 | ((f >> 28) & 1);
            u32 base = is_cmn ? 0x3A400000u : 0x7A400000u;
            if (is_imm) {
                ei(e, ((u32)w << 31) | base | 0x800u |
                      ((u32)(o->imm & 31) << 16) |
                      ((u32)(o->cc & 15) << 12) | ((u32)ha << 5) | nzcv4);
            } else {
                int hb = ra_use_zr(be, o->b);
                ei(e, ((u32)w << 31) | base | ((u32)hb << 16) |
                      ((u32)(o->cc & 15) << 12) | ((u32)ha << 5) | nzcv4);
            }
            be->fl = FL_HOST;
            set_flags_state(be, ir, i);
            break;
        }

        /* ---- terminals ---- */
        case IRO_JMP:
            sync_all(be);
            materialize_flags(be);
            exit_stub(be, o->imm, o->icnt);
            break;
        case IRO_BCOND: {
            if (o->aux) {
                flags_to_host(be);
                defer_exit(be, bcond_fwd(e, o->cc & 15), o, 0, 0);
                break;
            }
            sync_all(be);
            flags_to_host(be);
            materialize_flags(be);                /* mrs+str keeps NZCV */
            const IROp *nxt = &ir->ops[i + 1];
            u8 *taken = bcond_fwd(e, o->cc & 15);
            exit_stub(be, nxt->imm, nxt->icnt);
            fwd_here(e, taken);
            exit_stub(be, o->imm, o->icnt);
            return 2;
        }
        case IRO_CBZ: case IRO_CBNZ: {
            if (o->aux) {
                int h = ra_use(be, o->a);
                u8 *guard = o->op == IRO_CBZ ? cbz_fwd(e, w, h) : cbnz_fwd(e, w, h);
                defer_exit(be, guard, o, 0, 0);
                break;
            }
            sync_all(be);
            materialize_flags(be);
            int ha = ra_use(be, o->a);
            const IROp *nxt = &ir->ops[i + 1];
            u8 *taken = (o->op == IRO_CBZ) ? cbz_fwd(e, w, (unsigned)ha)
                                           : cbnz_fwd(e, w, (unsigned)ha);
            exit_stub(be, nxt->imm, nxt->icnt);
            fwd_here(e, taken);
            exit_stub(be, o->imm, o->icnt);
            return 2;
        }
        case IRO_TBZ: case IRO_TBNZ: {
            if (o->aux) {
                /* TBZ has only a 32 KiB range. Use UBFX + CBZ to reach the
                 * same cold area as the other guards without changing NZCV. */
                int h = ra_use(be, o->a);
                ei(e, enc_ubfm(1, 16, h, o->cc, o->cc));
                u8 *guard = o->op == IRO_TBZ ? cbz_fwd(e, 0, 16) : cbnz_fwd(e, 0, 16);
                defer_exit(be, guard, o, 0, 0);
                break;
            }
            sync_all(be);
            materialize_flags(be);
            int ha = ra_use(be, o->a);
            unsigned bit = o->cc;
            const IROp *nxt = &ir->ops[i + 1];
            u8 *taken = e->rw;
            ei(e, ((u32)(bit >> 5) << 31) |
                  (o->op == IRO_TBZ ? 0x36000000u : 0x37000000u) |
                  ((u32)(bit & 31) << 19) | (u32)ha);
            exit_stub(be, nxt->imm, nxt->icnt);
            if (!e->overflow) {   /* patch tbz imm14 */
                u32 insn;
                memcpy(&insn, taken, 4);
                s64 off = (e->rw - taken) >> 2;
                insn |= ((u32)off & 0x3FFFu) << 5;
                memcpy(taken, &insn, 4);
            }
            exit_stub(be, o->imm, o->icnt);
            return 2;
        }
        case IRO_SVC:
            sync_all(be);
            materialize_flags(be);
            icount_add(be, o->icnt);
            guest_address(be, 16, o->imm);
            ei(e, enc_str(3, 16, 28, (unsigned)OFF_PC));
            ei(e, enc_movz(0, 0, o->aux & 0xffff, 0));
            ei(e, enc_movk(0, 0, o->aux >> 16, 1));
            b_to(e, be->env->svc_rx);
            break;
        case IRO_JMPIND: {
            sync_all(be);
            materialize_flags(be);
            int ha = ra_use(be, o->a);
            ei(e, enc_mov(1, 16, (unsigned)ha));
            icount_add(be, o->icnt);
            chain_at_site(be);
            break;
        }
        case IRO_LD: case IRO_ST: case IRO_LDV: case IRO_STV: {
            int k = jit_mem_run_len(ir, i);
            if (k >= 2) { emit_mem_run(be, ir, i, k); return k; }
            emit_mem(be, ir, i);
            break;
        }
        case IRO_VSTRUCT:
            emit_structure(be, o);
            break;
        case IRO_ATOMIC:
            emit_atomic(be, ir, i);
            break;
        case IRO_VOP:
            emit_vop(be, o);
            break;
        case IRO_CALL1:
            emit_call1(be, o);
            break;

        case IRO_CPULD: {
            int hd = ra_def(be, o->dst);
            ei(e, enc_ldr(w ? 3 : 2, (unsigned)hd, 28, (unsigned)o->imm));
            break;
        }
        case IRO_CPUST: {
            int ha = ra_use(be, o->a);
            ei(e, enc_str(3, (unsigned)ha, 28, (unsigned)o->imm));
            break;
        }
        case IRO_FENCE:
            ei(e, 0xD5033BBFu);                  /* dmb ish */
            break;

        default:
            e->overflow = 1;
            break;
    }
    return 1;
}

#endif /* __aarch64__ */
