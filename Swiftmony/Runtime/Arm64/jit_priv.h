/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Sylirre */
/* Swiftmony: per-device translation state. The scheduler changes c, the
 * address space and the deadline only while generated code is idle. */
#pragma once
#include "mmu.h"

#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define GUEST_PAGE_SIZE 4096
#define JIT_MAX_BLOCK_INSNS 48
#define JIT_SEGMENT_BYTES (8u << 20)
/* Maximum helper sequence for one fused run including both register files. */
#define JIT_EXIT_RESERVE 2048

/* A guest can only branch to an entry published after an execute check.
 * A page table is stable in memory, its ticket changes on reuse. */
typedef struct CodePage {
    u64 base, ticket;
    const u64 *current;
    const u32 *targets;
} CodePage;
typedef struct JBlock {
    u64 pc;
    const u8 *entry;
    const u32 *targets;
} JBlock;
typedef struct JitEnv {
    CPU *c;
    const FastSet *dtlb;
    const CodePage *itlb;
    const u32 *targets;
    const u8 *code_base;
    u64 limit;
    u32 (*helper_exec1)(CPU *, u64, u32);
    u32 (*helper_ld)(CPU *, u64, u64, u32);
    u32 (*helper_st)(CPU *, u64, u64, u64, u32);
    u32 (*helper_ldv)(CPU *, u64, u64, u32);
    u32 (*helper_stv)(CPU *, u64, u64, u32);
    u64 tmp_spill[4];
    u32 (*enter)(struct JitEnv *, const u8 *); /* SVC word or zero */
    const u8 *call_rx;
    const u8 *save_pc_rx;
    const u8 *epilogue_rx;
    const u8 *svc_rx;
    const u8 *near_rx;
    const u8 *chain_rx;
} JitEnv;

/* Emission cursor. rw is where bytes are written, rx the address the same
 * bytes will execute at; they advance in lockstep (branch displacements are
 * computed against rx). Overflow is latched, never trapped. */
typedef struct Emit {
    u8 *rw;
    const u8 *rx;
    u8 *rw_end;
    int overflow;
} Emit;

struct IRBlock;
void be_emit_thunks(Emit *e, JitEnv *env);
int be_emit_block(Emit *e, Emit *slow, JitEnv *env, JBlock *b, const struct IRBlock *ir);
int be_vop_ok(unsigned vclass, u32 insn);

/* Memory-access descriptor bit layout (shared by frontend, backends, jit.c). */
#define MDESC_RT(d)    ((d) & 31)
#define MDESC_SZLOG(d) (((d) >> 5) & 3)          /* 0=1B,1=2B,2=4B,3=8B */
#define MDESC_SIGN(d)  (((d) >> 7) & 1)          /* sign-extend (loads) */
#define MDESC_IS64(d)  (((d) >> 8) & 1)          /* result width */
#define MDESC_VSZL(d)  (((d) >> 9) & 7)          /* vector byte-log: 0..4 = 1..16B */
#define MDESC_TMP(d)   (((d) >> 12) & 1)         /* loads: RT field is an IR temp
                                                  * index; commit to tmp_spill[RT]
                                                  * (LDP's all-or-nothing halves) */
#define MDESC_MAKE(rt, szlog, sign, is64) \
    ((u32)((rt) | ((szlog) << 5) | ((sign) << 7) | ((is64) << 8)))
#define MDESC_MAKEV(rt, vszlog) ((u32)((rt) | ((vszlog) << 9)))
#define MDESC_TMPBIT   (1u << 12)
/* First half of an integer X-register pair. For STP the low five bits
 * identify Rt2, for LDP the two destinations are tmp_spill[0..1]. */
#define MDESC_PAIRBIT  (1u << 13)
