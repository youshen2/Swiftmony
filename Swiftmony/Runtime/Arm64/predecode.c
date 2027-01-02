/* SPDX-License-Identifier: Apache-2.0 */
/* Copyright 2026 Sylirre */
/* Pre-decode classifier: turn one instruction word into a PDEnt (dense
 * opcode id + pre-extracted operands). Runs only on a decode-cache miss.
 *
 * The classification mirrors decode.c's tree for the covered forms and is
 * deliberately conservative: any encoding not recognized with certainty
 * (including architecturally-unallocated patterns decode.c happens to accept
 * leniently) is left as PD_GENERIC, which re-dispatches into exec_a64 — so
 * behavior for those stays byte-identical by construction. */
/* Swiftmony: bound the threaded interpreter by guest page, exception and
 * scheduler quantum. The kernel supplies the validated executable page. */
#include "mmu.h"
#include "predecode.h"
#include "sysreg.h"
#include <string.h>
#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA2)
#include <arm_neon.h>
#define SM_NEON_SHA2 1
#endif

#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define BIT(i)      ((insn >> (i)) & 1u)
#define BITS(hi,lo) ((insn >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))

/* Duplicated from decode.c (copied core, must stay unmodified there). */
static bool pd_bitmasks(unsigned immN, unsigned imms, unsigned immr,
                        bool is64, u64 *wmask) {
    unsigned width = is64 ? 64 : 32;
    u32 nimms = ((immN & 1) << 6) | ((~imms) & 0x3f);
    if (nimms == 0) return false;
    int len = 31 - __builtin_clz(nimms);
    if (len < 1) return false;
    if ((1u << len) > width) return false;
    unsigned levels = (1u << len) - 1;
    unsigned S = imms & levels;
    unsigned R = immr & levels;
    unsigned esize = 1u << len;
    u64 welem = ones(S + 1);
    u64 emask = (esize == 64) ? ~0ULL : ((1ULL << esize) - 1);
    welem &= emask;
    unsigned r = R % esize;
    u64 w = r ? (((welem >> r) | (welem << (esize - r))) & emask) : welem;
    u64 wm = 0;
    for (unsigned i = 0; i < 64; i += esize) wm |= w << i;
    if (!is64) wm = (u32)wm;
    *wmask = wm;
    return true;
}

/* ---- DP immediate (top groups 0x8/0x9) ---- */
static void fill_dp_imm(PDEnt *e, u32 insn) {
    unsigned t = BITS(28, 23);
    bool sf = BIT(31);

    if (t == 0x20 || t == 0x21) {                    /* ADR / ADRP */
        u32 immlo = BITS(30, 29), immhi = BITS(23, 5);
        s64 imm = (s64)sign_extend(((u64)immhi << 2) | immlo, 21);
        if (!sf) { e->op = PD_ADR; e->imm = (u64)imm; }
        else { e->op = PD_ADRP; e->imm = (u64)imm << 12; }
        return;
    }
    if (t == 0x22) {                                 /* add/sub immediate */
        bool op = BIT(30), S = BIT(29), sh = BIT(22);
        u64 imm = BITS(21, 10);
        if (sh) imm <<= 12;
        if (S) {
            e->op = op ? (sf ? PD_SUBS64I : PD_SUBS32I)
                       : (sf ? PD_ADDS64I : PD_ADDS32I);
            e->imm = op ? ~imm : imm;   /* SUBS: pre-inverted for pd_awc */
        } else {
            e->op = op ? (sf ? PD_SUB64I : PD_SUB32I)
                       : (sf ? PD_ADD64I : PD_ADD32I);
            e->imm = imm;
        }
        return;
    }
    if (t == 0x24) {                                 /* logical immediate */
        unsigned opc = BITS(30, 29), N = BIT(22), immr = BITS(21, 16), imms = BITS(15, 10);
        u64 wmask;
        if (!pd_bitmasks(N, imms, immr, sf, &wmask)) return;   /* GENERIC */
        static const u8 ids[4][2] = {
            { PD_AND32I, PD_AND64I }, { PD_ORR32I, PD_ORR64I },
            { PD_EOR32I, PD_EOR64I }, { PD_ANDS32I, PD_ANDS64I },
        };
        e->op = ids[opc][sf];
        e->imm = wmask;
        return;
    }
    if (t == 0x25) {                                 /* move wide */
        unsigned opc = BITS(30, 29), hw = BITS(22, 21), imm16 = BITS(20, 5);
        if (!sf && hw >= 2) return;                  /* 32-bit: hw in {0,1} only */
        unsigned shift = hw * 16;
        if (opc == 0) {                              /* MOVN: precompute */
            u64 r = ~((u64)imm16 << shift);
            e->op = PD_MOVI; e->imm = sf ? r : (u32)r;
        } else if (opc == 2) {                       /* MOVZ: precompute */
            u64 r = (u64)imm16 << shift;
            e->op = PD_MOVI; e->imm = sf ? r : (u32)r;
        } else if (opc == 3) {                       /* MOVK */
            e->op = sf ? PD_MOVK64 : PD_MOVK32;
            e->rm = (u8)shift;
            e->imm = (u64)imm16 << shift;
        }
        return;
    }
    if (t == 0x26) {                                 /* bitfield aliases only */
        unsigned opc = BITS(30, 29), N = BIT(22), immr = BITS(21, 16), imms = BITS(15, 10);
        unsigned width = sf ? 64 : 32;
        if (sf ? (N != 1) : (N != 0 || immr >= 32 || imms >= 32)) return;
        if (opc == 2) {                              /* UBFM */
            if (imms == width - 1) {                 /* LSR */
                e->op = sf ? PD_LSR64I : PD_LSR32I; e->rm = (u8)immr;
            } else if (immr == imms + 1) {           /* LSL */
                e->op = sf ? PD_LSL64I : PD_LSL32I; e->rm = (u8)(width - 1 - imms);
            } else if (imms >= immr) {               /* UBFX / UXTB / UXTH */
                e->op = sf ? PD_UBFX64 : PD_UBFX32;
                e->rm = (u8)immr; e->imm = ones(imms - immr + 1);
            } else {                                 /* UBFIZ */
                e->op = sf ? PD_UBFIZ64 : PD_UBFIZ32;
                e->rm = (u8)(width - immr); e->imm = ones(imms + 1);
            }
        } else if (opc == 0) {                       /* SBFM */
            if (imms == width - 1) {                 /* ASR */
                e->op = sf ? PD_ASR64I : PD_ASR32I; e->rm = (u8)immr;
            } else if (imms >= immr) {               /* SBFX / SXTB / SXTH / SXTW */
                e->op = sf ? PD_SBFX64 : PD_SBFX32;
                e->rm = (u8)(width - 1 - imms);
                e->imm = (u64)(width - 1 - imms + immr);
            }
            /* SBFIZ: GENERIC */
        }
        /* BFM/BFI/BFXIL: GENERIC */
        return;
    }
    if (t == 0x27) {                                 /* EXTR / ROR imm */
        unsigned imms = BITS(15, 10);
        /* bits 30:29 RES0, N (bit22) must equal sf, bit21 must be 0. */
        if (BITS(30, 29) != 0 || BIT(22) != (unsigned)(sf != 0) || BIT(21) != 0) return;
        if (sf) { e->op = PD_EXTR64; e->imm = imms; }
        else if (imms < 32) { e->op = PD_EXTR32; e->imm = imms; }
        return;
    }
}

/* ---- branches / system (top groups 0xa/0xb) ---- */
static void fill_branch(PDEnt *e, u32 insn) {
    unsigned top6 = BITS(31, 26);

    if (top6 == 0x05) {
        e->op = PD_B;
        e->imm = sign_extend(BITS(25, 0), 26) << 2;
        return;
    }
    if (top6 == 0x25) {
        e->op = PD_BL;
        e->imm = sign_extend(BITS(25, 0), 26) << 2;
        return;
    }
    if (BITS(31, 24) == 0x54 && BIT(4) == 0) {       /* B.cond */
        e->op = PD_BCOND;
        e->rd = (u8)BITS(3, 0);
        e->imm = sign_extend(BITS(23, 5), 19) << 2;
        return;
    }
    if (BITS(30, 25) == 0x1a) {                      /* CBZ/CBNZ */
        bool sf = BIT(31), op = BIT(24);
        e->op = op ? (sf ? PD_CBNZ64 : PD_CBNZ32) : (sf ? PD_CBZ64 : PD_CBZ32);
        e->imm = sign_extend(BITS(23, 5), 19) << 2;
        return;
    }
    if (BITS(30, 25) == 0x1b) {                      /* TBZ/TBNZ */
        e->op = BIT(24) ? PD_TBNZ : PD_TBZ;
        e->rm = (u8)((BIT(31) << 5) | BITS(23, 19));
        e->imm = sign_extend(BITS(18, 5), 14) << 2;
        return;
    }
    if (BITS(31, 25) == 0x6b) {                      /* BR/BLR/RET */
        unsigned opc = BITS(24, 21);
        if (opc == 0 || opc == 2) e->op = PD_BR;     /* BR and RET: pc = Xn */
        else if (opc == 1) e->op = PD_BLR;
        return;
    }
    if ((insn & 0xffe0001fu) == 0xd4000001u) {
        e->op = PD_SVC;
        return;
    }
    if ((insn & 0xffffffe0u) == 0xd53bd040u) {      /* MRS TPIDR_EL0 */
        e->op = PD_TPIDR;
        return;
    }
    if ((insn & 0xffffffe0u) == 0xd50b7420u) {      /* DC ZVA */
        e->op = PD_DCZVA;
        return;
    }
    if ((insn & 0xffffffe0u) == 0xd53b00e0u) {      /* MRS DCZID_EL0 */
        e->op = PD_MOVI;
        e->imm = 4;                                  /* DC ZVA spans 64 bytes */
        return;
    }
    if (BITS(31, 24) == 0xd5) {                      /* hints: NOP and friends */
        unsigned L = BIT(21), op0 = BITS(20, 19), op1 = BITS(18, 16);
        unsigned CRn = BITS(15, 12), CRm = BITS(11, 8), op2 = BITS(7, 5), Rt = BITS(4, 0);
        if (L == 0 && op0 == 0 && op1 == 3 && CRn == 2 && Rt == 31 &&
            !(CRm == 0 && (op2 == 2 || op2 == 3)))   /* WFE/WFI stay GENERIC */
            e->op = PD_NOP;
        return;
    }
}

/* ---- loads/stores (top groups 0x4/0x6/0xc/0xe) ---- */

/* Integer single register: id for (size, opc), or 0 if not covered. */
static u8 ldst_int_id(unsigned size, unsigned opc) {
    switch ((size << 2) | opc) {
        case 0x0: return PD_STRB;    case 0x1: return PD_LDRB;
        case 0x2: return PD_LDRSB64; case 0x3: return PD_LDRSB32;
        case 0x4: return PD_STRH;    case 0x5: return PD_LDRH;
        case 0x6: return PD_LDRSH64; case 0x7: return PD_LDRSH32;
        case 0x8: return PD_STR32U;  case 0x9: return PD_LDR32U;
        case 0xa: return PD_LDRSW;
        case 0xc: return PD_STR64U;  case 0xd: return PD_LDR64U;
        case 0xe: return PD_NOP;     /* PRFM: no access, no register write */
        default:  return 0;
    }
}

static void fill_ldst(PDEnt *e, u32 insn) {
    unsigned b2927 = BITS(29, 27);
    if ((insn & 0x3fff7c00u) == 0x085f7c00u) {        /* LDXR, LDAXR */
        e->op = PD_LDXR;
        e->imm = 1u << BITS(31, 30);
        return;
    }
    if ((insn & 0x3fe07c00u) == 0x08007c00u) {        /* STXR, STLXR */
        e->op = PD_STXR;
        e->imm = 1u << BITS(31, 30);
        return;
    }
    if ((insn & 0x3ffffc00u) == 0x08dffc00u ||       /* LDAR */
        (insn & 0x3ffffc00u) == 0x38bfc000u) {       /* LDAPR */
        e->op = PD_LDAR;
        e->imm = 1u << BITS(31, 30);
        return;
    }

    if (b2927 == 0x3 && BITS(25, 24) == 0) {         /* literal */
        unsigned opc = BITS(31, 30);
        if (BIT(26)) {                               /* SIMD&FP: LDR St/Dt/Qt */
            if (opc == 3) return;                    /* UNALLOCATED -> GENERIC -> UNDEF */
            e->op  = PD_LDRLITV;
            e->rm  = (u8)(4u << opc);                /* byte count 4/8/16 */
            e->imm = sign_extend(BITS(23, 5), 19) << 2;
            return;
        }
        if (opc == 0) e->op = PD_LDRLIT32;
        else if (opc == 1) e->op = PD_LDRLIT64;
        else if (opc == 3) e->op = PD_NOP;           /* PRFM literal */
        e->imm = sign_extend(BITS(23, 5), 19) << 2;
        return;
    }

    if (b2927 == 0x5) {                              /* pairs */
        unsigned opc = BITS(31, 30), mode = BITS(25, 23);
        bool V = BIT(26), L = BIT(22);
        if (mode > 3) return;
        /* mode: 0 = STNP/LDNP (plain offset), 1 = post, 2 = offset, 3 = pre */
        unsigned kind = (mode == 1) ? 2 : (mode == 3) ? 1 : 0;  /* 0 off, 1 pre, 2 post */
        unsigned scale;
        u8 base_id;
        if (V) {
            if (opc == 2)      { scale = 4; base_id = L ? PD_LDPQ : PD_STPQ; }
            else if (opc == 1) { scale = 3; base_id = L ? PD_LDPD : PD_STPD; }
            else return;                             /* S pairs / opc==3: GENERIC */
        } else {
            if (opc == 2)      { scale = 3; base_id = L ? PD_LDP64 : PD_STP64; }
            else if (opc == 0) { scale = 2; base_id = L ? PD_LDP32 : PD_STP32; }
            else return;                             /* LDPSW / opc==3: GENERIC */
        }
        e->op = (u8)(base_id + kind);                /* relies on OFF,PRE,POST id order */
        e->rm = (u8)BITS(14, 10);                    /* Rt2 */
        e->imm = sign_extend(BITS(21, 15), 7) << scale;
        return;
    }

    if (b2927 == 0x7) {                              /* single register */
        unsigned size = BITS(31, 30), opc = BITS(23, 22);
        bool V = BIT(26);

        if (BIT(24)) {                               /* unsigned immediate offset */
            if (V) {
                if (opc & 2) {                       /* Q form (requires size 0) */
                    if (size != 0) return;
                    e->op = (opc & 1) ? PD_LDRQ : PD_STRQ;
                    e->imm = (u64)BITS(21, 10) << 4;
                } else {
                    e->op = (opc & 1) ? PD_LDRV : PD_STRV;
                    e->rm = (u8)(1u << size);
                    e->imm = (u64)BITS(21, 10) << size;
                }
            } else {
                u8 id = ldst_int_id(size, opc);
                if (!id) return;
                e->op = id;
                e->imm = (u64)BITS(21, 10) << size;
            }
            return;
        }
        if (BIT(21)) {                               /* register offset (or atomics) */
            if (BITS(11, 10) != 2 || V) return;      /* atomics/other: GENERIC */
            u8 id;
            switch ((size << 2) | opc) {
                case 0x0: id = PD_STRBRO;  break; case 0x1: id = PD_LDRBRO;  break;
                case 0x4: id = PD_STRHRO;  break; case 0x5: id = PD_LDRHRO;  break;
                case 0x8: id = PD_STR32RO; break; case 0x9: id = PD_LDR32RO; break;
                case 0xc: id = PD_STR64RO; break; case 0xd: id = PD_LDR64RO; break;
                default: return;                     /* LDRS*/ /* reg-offset: GENERIC */
            }
            e->op = id;
            e->imm = (u64)(BITS(15, 13) << 3) | (BIT(12) ? size : 0);
            return;
        }
        {                                            /* imm9 addressing modes */
            unsigned mode = BITS(11, 10);
            u64 imm9 = (u64)(s64)sign_extend(BITS(20, 12), 9);
            if (mode == 0 || mode == 2) {            /* LDUR/STUR (+unpriv): plain */
                if (V) {
                    if (mode == 2) return;           /* no SIMD&FP unpriv form: UNDEF */
                    if (opc & 2) {
                        if (size != 0) return;
                        e->op = (opc & 1) ? PD_LDRQ : PD_STRQ;
                    } else {
                        e->op = (opc & 1) ? PD_LDRV : PD_STRV;
                        e->rm = (u8)(1u << size);
                    }
                } else {
                    u8 id = ldst_int_id(size, opc);
                    if (!id) return;
                    e->op = id;
                }
                e->imm = imm9;
                return;
            }
            /* mode 1 = post-index, mode 3 = pre-index (writeback) */
            bool post = (mode == 1);
            if (V) {
                if ((opc & 2) && size == 0) {        /* Q with writeback */
                    e->op = (opc & 1) ? (post ? PD_LDRQPOST : PD_LDRQPRE)
                                      : (post ? PD_STRQPOST : PD_STRQPRE);
                    e->imm = imm9;
                }
                return;
            }
            if (size == 3 && opc == 1) e->op = post ? PD_LDR64POST : PD_LDR64PRE;
            else if (size == 3 && opc == 0) e->op = post ? PD_STR64POST : PD_STR64PRE;
            else if (size == 2 && opc == 1) e->op = post ? PD_LDR32POST : PD_LDR32PRE;
            else if (size == 2 && opc == 0) e->op = post ? PD_STR32POST : PD_STR32PRE;
            else if (size == 0 && opc == 1 && post) e->op = PD_LDRBPOST;
            else if (size == 0 && opc == 0 && post) e->op = PD_STRBPOST;
            else if (size < 2 || (size == 2 && opc == 2)) e->op = PD_NARROWWB;
            else return;
            e->imm = imm9;
            return;
        }
    }

    // LD1R reads just one element. Multiplication tiles it across a D lane.
    if ((insn & 0xbf60f000u) == 0x0d40c000u && (BIT(23) || !e->rm)) {
        static const u64 repeat[] = {0x0101010101010101ull, 0x0001000100010001ull, 0x100000001ull, 1};
        e->op = PD_LD1R;
        e->imm = repeat[BITS(11, 10)];
        return;
    }

    // Contiguous two-register LD1/ST1 transfers have the same access and
    // fault order as a D or Q pair. Only immediate post-indexing has a
    // fixed writeback. V31 wraps to V0 for the second register.
    u32 multi = insn & 0xbfbff000u;
    if (multi == 0x0c00a000u || multi == 0x0c9fa000u) {
        bool q = BIT(30), load = BIT(22), post = BIT(23);
        unsigned op = q ? (load ? PD_LDPQ : PD_STPQ) : (load ? PD_LDPD : PD_STPD);
        e->op = (u8)(op + (post ? 2 : 0));
        e->rm = (e->rd + 1) & 31;
        e->imm = post ? (q ? 32 : 16) : 0;
    }
    /* Pair exclusives, remaining LSE atomics and other vector structures stay generic. */
}

/* ---- DP register (top groups 0x5/0xd) ---- */
static void fill_dp_reg(PDEnt *e, u32 insn) {
    bool sf = BIT(31);
    unsigned op24 = BITS(28, 24);

    if (op24 == 0x0a) {                              /* logical shifted register */
        unsigned opc = BITS(30, 29), shift = BITS(23, 22), N = BIT(21), imm6 = BITS(15, 10);
        if (!sf && imm6 >= 32) return;
        if (shift == 0 && imm6 == 0) {
            static const u8 ids[4][2][2] = {         /* [opc][N][sf] */
                { { PD_AND32,  PD_AND64  }, { PD_BIC32,  PD_BIC64  } },
                { { PD_ORR32,  PD_ORR64  }, { PD_ORN32,  PD_ORN64  } },
                { { PD_EOR32,  PD_EOR64  }, { PD_EON32,  PD_EON64  } },
                { { PD_ANDS32, PD_ANDS64 }, { PD_BICS32, PD_BICS64 } },
            };
            e->op = ids[opc][N][sf];
        } else {
            static const u8 ids[4][2] = {            /* [opc][sf] */
                { PD_AND32S, PD_AND64S }, { PD_ORR32S, PD_ORR64S },
                { PD_EOR32S, PD_EOR64S }, { PD_ANDS32S, PD_ANDS64S },
            };
            e->op = ids[opc][sf];
            e->imm = ((u64)N << 8) | (shift << 6) | imm6;
        }
        return;
    }
    if (op24 == 0x0b) {                              /* add/sub register */
        bool op = BIT(30), S = BIT(29);
        if (BIT(21)) {                               /* extended register */
            if (BITS(12, 10) > 4 || BITS(23, 22) != 0) return;   /* unallocated */
            static const u8 ids[2][2][2] = {         /* [op][S][sf] */
                { { PD_ADDX32, PD_ADDX64 }, { PD_ADDSX32, PD_ADDSX64 } },
                { { PD_SUBX32, PD_SUBX64 }, { PD_SUBSX32, PD_SUBSX64 } },
            };
            e->op = ids[op][S][sf];
            e->imm = (BITS(15, 13) << 3) | BITS(12, 10);
        } else {                                     /* shifted register */
            unsigned shift = BITS(23, 22), imm6 = BITS(15, 10);
            if (shift == 3) return;                  /* ROR: unallocated here */
            if (!sf && imm6 >= 32) return;
            if (shift == 0 && imm6 == 0) {
                static const u8 ids[2][2][2] = {     /* [op][S][sf] */
                    { { PD_ADD32R, PD_ADD64R }, { PD_ADDS32R, PD_ADDS64R } },
                    { { PD_SUB32R, PD_SUB64R }, { PD_SUBS32R, PD_SUBS64R } },
                };
                e->op = ids[op][S][sf];
            } else {
                static const u8 ids[2][2][2] = {
                    { { PD_ADD32RS, PD_ADD64RS }, { PD_ADDS32RS, PD_ADDS64RS } },
                    { { PD_SUB32RS, PD_SUB64RS }, { PD_SUBS32RS, PD_SUBS64RS } },
                };
                e->op = ids[op][S][sf];
                e->imm = (shift << 6) | imm6;
            }
        }
        return;
    }
    if (op24 == 0x1b) {                              /* 3-source */
        if (BITS(30, 29) != 0) return;               /* op54 is RES0 */
        unsigned key = (BITS(23, 21) << 1) | BIT(15);
        e->imm = BITS(14, 10);                       /* Ra */
        switch (key) {
            case 0x0: e->op = sf ? PD_MADD64 : PD_MADD32; break;
            case 0x1: e->op = sf ? PD_MSUB64 : PD_MSUB32; break;
            case 0x2: if (sf) e->op = PD_SMADDL; break;
            case 0x3: if (sf) e->op = PD_SMSUBL; break;
            case 0x4: if (sf) e->op = PD_SMULH; break;
            case 0xa: if (sf) e->op = PD_UMADDL; break;
            case 0xb: if (sf) e->op = PD_UMSUBL; break;
            case 0xc: if (sf) e->op = PD_UMULH; break;
            default: break;
        }
        if (e->op == PD_GENERIC) e->imm = 0;
        return;
    }
    if (op24 == 0x1a) {
        unsigned op21 = BITS(28, 21);
        if (op21 == 0xd2) {                          /* CCMP/CCMN */
            if (!BIT(29) || BIT(10) || BIT(4)) return;
            bool op = BIT(30), is_imm = BIT(11);
            unsigned nzcv = BITS(3, 0);
            u32 flags = ((nzcv & 8) ? PS_N : 0) | ((nzcv & 4) ? PS_Z : 0) |
                        ((nzcv & 2) ? PS_C : 0) | ((nzcv & 1) ? PS_V : 0);
            static const u8 ids[2][2][2] = {         /* [op][is_imm][sf] */
                { { PD_CCMN32R, PD_CCMN64R }, { PD_CCMN32I, PD_CCMN64I } },
                { { PD_CCMP32R, PD_CCMP64R }, { PD_CCMP32I, PD_CCMP64I } },
            };
            e->op = ids[op][is_imm][sf];
            e->imm = BITS(15, 12) | ((u64)BITS(20, 16) << 8) | ((u64)flags << 32);
            return;
        }
        if (op21 == 0xd4) {                          /* CSEL family */
            if (BIT(29) || BIT(11)) return;
            bool op = BIT(30), o2 = BIT(10);
            static const u8 ids[2][2][2] = {         /* [op][o2][sf] */
                { { PD_CSEL32, PD_CSEL64 }, { PD_CSINC32, PD_CSINC64 } },
                { { PD_CSINV32, PD_CSINV64 }, { PD_CSNEG32, PD_CSNEG64 } },
            };
            e->op = ids[op][o2][sf];
            e->imm = BITS(15, 12);                   /* cond */
            return;
        }
        if (op21 == 0xd6) {
            unsigned opcode = BITS(15, 10);
            if (BIT(30)) {
                if (BIT(29) || BITS(20, 16)) return;
                switch (opcode) {
                    case 0: e->op = PD_RBIT; break;
                    case 1: e->op = PD_REV16; break;
                    case 2: e->op = sf ? PD_REV32X : PD_REVW; break;
                    case 3: if (sf) e->op = PD_REV64; break;
                    case 4: e->op = sf ? PD_CLZ64 : PD_CLZ32; break;
                    case 5: e->op = PD_CLS; break;
                }
            } else {                                 /* 2-source */
                switch (opcode) {
                    case 0x02: e->op = sf ? PD_UDIV64 : PD_UDIV32; break;
                    case 0x03: e->op = sf ? PD_SDIV64 : PD_SDIV32; break;
                    case 0x08: e->op = sf ? PD_LSLV64 : PD_LSLV32; break;
                    case 0x09: e->op = sf ? PD_LSRV64 : PD_LSRV32; break;
                    case 0x0a: e->op = sf ? PD_ASRV64 : PD_ASRV32; break;
                    case 0x0b: e->op = sf ? PD_RORV64 : PD_RORV32; break;
                    default: break;                  /* CRC32: GENERIC */
                }
            }
            return;
        }
        /* ADC/SBC (0xd0): GENERIC */
    }
}

void pd_fill(PDEnt *e, u32 insn) {
    e->insn = insn;
    e->op = PD_GENERIC;
    e->rd = (u8)(insn & 31);
    e->rn = (u8)((insn >> 5) & 31);
    e->rm = (u8)((insn >> 16) & 31);
    e->imm = 0;
    switch ((insn >> 25) & 0xf) {
        case 0x8: case 0x9: fill_dp_imm(e, insn); break;
        case 0xa: case 0xb: fill_branch(e, insn); break;
        case 0x4: case 0x6: case 0xc: case 0xe: fill_ldst(e, insn); break;
        case 0x5: case 0xd: fill_dp_reg(e, insn); break;
#ifdef SM_NEON_SHA2
        // The guest C library scans strings with byte comparisons, masking
        // and pairwise sums. Decode the full vector shape and lane width.
        case 0x7: case 0xf:
            switch (insn & 0xffe0fc00u) {
                case 0x4e201c00: e->op = PD_AND16B; break;
                case 0x6e208c00: e->op = PD_CMEQ16B; break;
                case 0x4e20bc00: e->op = PD_ADDP16B; break;
                case 0x6ee01c00: e->op = PD_BIF16B; break;
                case 0x5e004000: e->op = PD_SHA256H; break;
                case 0x5e005000: e->op = PD_SHA256H2; break;
                case 0x5e006000: e->op = PD_SHA256SU1; break;
#ifdef __ARM_FEATURE_AES
                case 0x0ee0e000: case 0x4ee0e000: e->op = PD_PMULL64; break;
#endif
                case 0x4ea08400: e->op = PD_ADD4S; break;
                case 0x4ea01c00: e->op = PD_ORR16B; break;
                default:
                    switch (insn & 0xfffffc00u) {
                        case 0x4e209800: e->op = PD_CMEQZ16B; break;
                        case 0x4e010c00: e->op = PD_DUP16B; break;
                        case 0x4e040c00: e->op = PD_DUP4S; break;
                        // FMOV copies bits. The D-to-X form also reads lane zero.
                        case 0x4e083c00: case 0x9e660000: e->op = PD_UMOVD; break;
                        case 0x1e260000: e->op = PD_FMOVWS; break;
                        case 0x1e270000: e->op = PD_FMOVSW; break;
                        case 0x9e670000: e->op = PD_FMOVDX; break;
                        case 0x1e204000: e->op = PD_FMOVS; break;
                        case 0x1e604000: e->op = PD_FMOVD; break;
                        case 0x5e282800: e->op = PD_SHA256SU0; break;
#ifdef __ARM_FEATURE_AES
                        case 0x4e284800: e->op = PD_AESE; break;
                        case 0x4e285800: e->op = PD_AESD; break;
                        case 0x4e286800: e->op = PD_AESMC; break;
                        case 0x4e287800: e->op = PD_AESIMC; break;
#endif
                        case 0x6e200800: e->op = PD_REV32; break;
                    }
            }
            break;
#endif
        default: break;
    }
}

/* ---- helpers transcribed from decode.c (which must stay unmodified) ---- */

static inline u64 pd_awc(u64 x, u64 y, int cin, bool is64, u32 *flags) {
#if defined(__aarch64__)
    u64 res, nzcv;
    /* With carry-in one, x + y + 1 is x - ~y, including NZCV. The
     * 32-bit instructions also zero the upper half of the result. */
    if (is64) {
        if (cin) __asm__("subs %0, %2, %3\n\tmrs %1, nzcv" : "=r"(res), "=r"(nzcv) : "r"(x), "r"(~y) : "cc");
        else __asm__("adds %0, %2, %3\n\tmrs %1, nzcv" : "=r"(res), "=r"(nzcv) : "r"(x), "r"(y) : "cc");
    } else {
        if (cin) __asm__("subs %w0, %w2, %w3\n\tmrs %1, nzcv" : "=r"(res), "=r"(nzcv) : "r"(x), "r"(~y) : "cc");
        else __asm__("adds %w0, %w2, %w3\n\tmrs %1, nzcv" : "=r"(res), "=r"(nzcv) : "r"(x), "r"(y) : "cc");
    }
    *flags = (u32)nzcv;
    return res;
#else
    u64 res;
    u32 N, Z, C, V;
    if (is64) {
        u64 t = x + y;
        res = t + (unsigned)cin;
        C = (t < x) | (res < t);
        V = (u32)((~(x ^ y) & (x ^ res)) >> 63);
        N = (u32)(res >> 63);
        Z = (res == 0);
    } else {
        u32 xx = (u32)x, yy = (u32)y;
        u64 u = (u64)xx + (u64)yy + (unsigned)cin;
        res = (u32)u;
        C = (u32)((u >> 32) & 1);
        s64 s = (s64)(s32)xx + (s64)(s32)yy + cin;
        V = ((s64)(s32)(u32)res != s);
        N = (u32)((u32)res >> 31);
        Z = ((u32)res == 0);
    }
    *flags = (N ? PS_N : 0) | (Z ? PS_Z : 0) | (C ? PS_C : 0) | (V ? PS_V : 0);
    return res;
#endif
}

static inline void pd_logical_flags(CPU *c, u64 res, bool is64) {
    u32 f = 0;
    if (is64) { if (res >> 63) f |= PS_N; if (res == 0) f |= PS_Z; }
    else { u32 r = (u32)res; if (r >> 31) f |= PS_N; if (r == 0) f |= PS_Z; }
    c->nzcv = f;   /* C=V=0 */
}

static inline u64 pd_shift_reg(u64 v, unsigned type, unsigned amount, bool is64) {
    unsigned w = is64 ? 64 : 32;
    amount &= (w - 1);
    if (!is64) v = (u32)v;
    switch (type) {
        case 0: return v << amount;
        case 1: return is64 ? (v >> amount) : ((u32)v >> amount);
        case 2: return is64 ? (u64)((s64)v >> amount)
                            : (u64)(u32)((s32)(u32)v >> amount);
        default: return is64 ? ror64(v, amount) : ror32((u32)v, amount);
    }
}

static inline u64 pd_extend_reg(u64 v, unsigned option, unsigned shift) {
    u64 out;
    switch (option & 0x3) {
        case 0: out = (u8)v;  break;
        case 1: out = (u16)v; break;
        case 2: out = (u32)v; break;
        default: out = v;     break;
    }
    if (option & 0x4) {
        unsigned bits = (option & 3) == 0 ? 8 : (option & 3) == 1 ? 16 : (option & 3) == 2 ? 32 : 64;
        out = sign_extend(out, bits);
    }
    return out << shift;
}

/* The scheduler holds this page table for the duration of pd_run. Misses,
 * including split accesses, use the regular fault-aware helpers. */
static inline void *pd_pointer(DataTLB dtlb, u64 va, unsigned size, bool write) {
    const FastSet *set = &dtlb.sets[(va >> 12) & dtlb.mask];
    u64 tag = ~((va + size - 1) >> 12);
    const FastPage *page = &set->first;
    if (UNLIKELY((write ? page->write_tag : page->read_tag) != tag)) {
        page = &set->second;
        if ((write ? page->write_tag : page->read_tag) != tag) return NULL;
    }
    return (void *)(uintptr_t)(va + (write ? page->write_bias : page->read_bias));
}

static inline bool pd_read(CPU *c, DataTLB dtlb, u64 va, unsigned size, u64 *out) {
    const void *p = pd_pointer(dtlb, va, size, false);
    if (!p || size > sizeof *out) return mem_read(c, va, size, out);
    *out = 0;
    memcpy(out, p, size);
    return true;
}

static inline bool pd_write(CPU *c, DataTLB dtlb, u64 va, unsigned size, u64 value) {
    void *p = pd_pointer(dtlb, va, size, true);
    if (!p || size > sizeof value) return mem_write(c, va, size, value);
    memcpy(p, &value, size);
    return true;
}

static inline bool pd_read128(CPU *c, DataTLB dtlb, u64 va, V128 *out) {
    const void *p = pd_pointer(dtlb, va, sizeof *out, false);
    if (!p) return mem_read128(c, va, out);
    memcpy(out, p, sizeof *out);
    return true;
}

static inline bool pd_write128(CPU *c, DataTLB dtlb, u64 va, const V128 *value) {
    void *p = pd_pointer(dtlb, va, sizeof *value, true);
    if (!p) return mem_write128(c, va, value);
    memcpy(p, value, sizeof *value);
    return true;
}

/* ---- direct-threaded dispatch ----
 * Keep the PC and retirement count in locals until a fallback or exit.
 * Only generic instructions, SVC and memory helpers can raise exceptions.
 * Loads write Rt after a successful access. Base writeback requires all
 * accesses to succeed, and a data abort restarts at the current instruction.
 *
 * Each handler fetches, validates and dispatches its successor with a
 * computed goto. Replicating the jump gives each handler its own
 * branch-predictor slot that learns the guest's instruction sequencing.
 * pd_run executes instructions back-to-back and
 * returns on exception, instruction cache miss or quantum end. */
u32 pd_run(CPU *c, PDEnt *cache, const u8 *page, const unsigned *exception, u64 limit,
           DataTLB dtlb, BranchHistory *history, bool followPages) {
    u64 fetchPageBase = c->pc & ~4095ULL;
    PDEnt *slots = pd_page(cache, fetchPageBase);
    /* Range default + per-id overrides: the override is the point. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverride-init"
    static const void *pd_tab[256] = {
        [0 ... 255] = &&L_GENERIC,
        [PD_NOP] = &&L_NOP,
        [PD_SVC] = &&L_SVC,
        [PD_B] = &&L_B,
        [PD_BL] = &&L_BL,
        [PD_BCOND] = &&L_BCOND,
        [PD_CBZ64] = &&L_CBZ64,
        [PD_CBZ32] = &&L_CBZ32,
        [PD_CBNZ64] = &&L_CBNZ64,
        [PD_CBNZ32] = &&L_CBNZ32,
        [PD_TBZ] = &&L_TBZ,
        [PD_TBNZ] = &&L_TBNZ,
        [PD_BR] = &&L_BR,
        [PD_BLR] = &&L_BLR,
        [PD_ADD64I] = &&L_ADD64I,
        [PD_ADD32I] = &&L_ADD32I,
        [PD_SUB64I] = &&L_SUB64I,
        [PD_SUB32I] = &&L_SUB32I,
        [PD_ADDS64I] = &&L_ADDS64I,
        [PD_ADDS32I] = &&L_ADDS32I,
        [PD_SUBS64I] = &&L_SUBS64I,
        [PD_SUBS32I] = &&L_SUBS32I,
        [PD_AND64I] = &&L_AND64I,
        [PD_AND32I] = &&L_AND32I,
        [PD_ORR64I] = &&L_ORR64I,
        [PD_ORR32I] = &&L_ORR32I,
        [PD_EOR64I] = &&L_EOR64I,
        [PD_EOR32I] = &&L_EOR32I,
        [PD_ANDS64I] = &&L_ANDS64I,
        [PD_ANDS32I] = &&L_ANDS32I,
        [PD_TPIDR] = &&L_TPIDR,
        [PD_DCZVA] = &&L_DCZVA,
        [PD_LDAR] = &&L_LDAR,
        [PD_LDXR] = &&L_LDAR,
        [PD_STXR] = &&L_STXR,
        [PD_MOVI] = &&L_MOVI,
        [PD_MOVK64] = &&L_MOVK64,
        [PD_MOVK32] = &&L_MOVK32,
        [PD_ADR] = &&L_ADR,
        [PD_ADRP] = &&L_ADRP,
        [PD_LSL64I] = &&L_LSL64I,
        [PD_LSL32I] = &&L_LSL32I,
        [PD_LSR64I] = &&L_LSR64I,
        [PD_LSR32I] = &&L_LSR32I,
        [PD_ASR64I] = &&L_ASR64I,
        [PD_ASR32I] = &&L_ASR32I,
        [PD_UBFX64] = &&L_UBFX64,
        [PD_UBFX32] = &&L_UBFX32,
        [PD_UBFIZ64] = &&L_UBFIZ64,
        [PD_UBFIZ32] = &&L_UBFIZ32,
        [PD_SBFX64] = &&L_SBFX64,
        [PD_SBFX32] = &&L_SBFX32,
        [PD_EXTR64] = &&L_EXTR64,
        [PD_EXTR32] = &&L_EXTR32,
        [PD_AND64] = &&L_AND64,
        [PD_AND32] = &&L_AND32,
        [PD_BIC64] = &&L_BIC64,
        [PD_BIC32] = &&L_BIC32,
        [PD_ORR64] = &&L_ORR64,
        [PD_ORR32] = &&L_ORR32,
        [PD_ORN64] = &&L_ORN64,
        [PD_ORN32] = &&L_ORN32,
        [PD_EOR64] = &&L_EOR64,
        [PD_EOR32] = &&L_EOR32,
        [PD_EON64] = &&L_EON64,
        [PD_EON32] = &&L_EON32,
        [PD_ANDS64] = &&L_ANDS64,
        [PD_ANDS32] = &&L_ANDS32,
        [PD_BICS64] = &&L_BICS64,
        [PD_BICS32] = &&L_BICS32,
        [PD_AND64S] = &&L_AND64S,
        [PD_AND32S] = &&L_AND64S,
        [PD_ORR64S] = &&L_AND64S,
        [PD_ORR32S] = &&L_AND64S,
        [PD_EOR64S] = &&L_AND64S,
        [PD_EOR32S] = &&L_AND64S,
        [PD_ANDS64S] = &&L_AND64S,
        [PD_ANDS32S] = &&L_AND64S,
        [PD_ADD64R] = &&L_ADD64R,
        [PD_ADD32R] = &&L_ADD32R,
        [PD_SUB64R] = &&L_SUB64R,
        [PD_SUB32R] = &&L_SUB32R,
        [PD_ADDS64R] = &&L_ADDS64R,
        [PD_ADDS32R] = &&L_ADDS32R,
        [PD_SUBS64R] = &&L_SUBS64R,
        [PD_SUBS32R] = &&L_SUBS32R,
        [PD_ADD64RS] = &&L_ADD64RS,
        [PD_ADD32RS] = &&L_ADD64RS,
        [PD_SUB64RS] = &&L_ADD64RS,
        [PD_SUB32RS] = &&L_ADD64RS,
        [PD_ADDS64RS] = &&L_ADD64RS,
        [PD_ADDS32RS] = &&L_ADD64RS,
        [PD_SUBS64RS] = &&L_ADD64RS,
        [PD_SUBS32RS] = &&L_ADD64RS,
        [PD_ADDX64] = &&L_ADDX64,
        [PD_ADDX32] = &&L_ADDX64,
        [PD_SUBX64] = &&L_ADDX64,
        [PD_SUBX32] = &&L_ADDX64,
        [PD_ADDSX64] = &&L_ADDX64,
        [PD_ADDSX32] = &&L_ADDX64,
        [PD_SUBSX64] = &&L_ADDX64,
        [PD_SUBSX32] = &&L_ADDX64,
        [PD_MADD64] = &&L_MADD64,
        [PD_MADD32] = &&L_MADD32,
        [PD_MSUB64] = &&L_MSUB64,
        [PD_MSUB32] = &&L_MSUB32,
        [PD_SMADDL] = &&L_SMADDL,
        [PD_SMSUBL] = &&L_SMSUBL,
        [PD_UMADDL] = &&L_UMADDL,
        [PD_UMSUBL] = &&L_UMSUBL,
        [PD_SMULH] = &&L_SMULH,
        [PD_UMULH] = &&L_UMULH,
        [PD_CSEL64] = &&L_CSEL64,
        [PD_CSEL32] = &&L_CSEL64,
        [PD_CSINC64] = &&L_CSEL64,
        [PD_CSINC32] = &&L_CSEL64,
        [PD_CSINV64] = &&L_CSEL64,
        [PD_CSINV32] = &&L_CSEL64,
        [PD_CSNEG64] = &&L_CSEL64,
        [PD_CSNEG32] = &&L_CSEL64,
        [PD_CCMP64I] = &&L_CCMP64I,
        [PD_CCMP32I] = &&L_CCMP64I,
        [PD_CCMP64R] = &&L_CCMP64I,
        [PD_CCMP32R] = &&L_CCMP64I,
        [PD_CCMN64I] = &&L_CCMP64I,
        [PD_CCMN32I] = &&L_CCMP64I,
        [PD_CCMN64R] = &&L_CCMP64I,
        [PD_CCMN32R] = &&L_CCMP64I,
        [PD_RBIT] = &&L_RBIT,
        [PD_REV16] = &&L_REV16,
        [PD_REV32X] = &&L_REV32X,
        [PD_CLS] = &&L_CLS,
        [PD_REV64] = &&L_REV64,
        [PD_REVW] = &&L_REVW,
        [PD_CLZ64] = &&L_CLZ64,
        [PD_CLZ32] = &&L_CLZ32,
        [PD_UDIV64] = &&L_UDIV64,
        [PD_UDIV32] = &&L_UDIV32,
        [PD_SDIV64] = &&L_SDIV64,
        [PD_SDIV32] = &&L_SDIV32,
        [PD_LSLV64] = &&L_LSLV64,
        [PD_LSLV32] = &&L_LSLV32,
        [PD_LSRV64] = &&L_LSRV64,
        [PD_LSRV32] = &&L_LSRV32,
        [PD_ASRV64] = &&L_ASRV64,
        [PD_ASRV32] = &&L_ASRV32,
        [PD_RORV64] = &&L_RORV64,
        [PD_RORV32] = &&L_RORV32,
        [PD_LDR64U] = &&L_LDR64U,
        [PD_LDR32U] = &&L_LDR32U,
        [PD_LDRB] = &&L_LDRB,
        [PD_LDRH] = &&L_LDRH,
        [PD_LDRSB64] = &&L_LDRSB64,
        [PD_LDRSB32] = &&L_LDRSB32,
        [PD_LDRSH64] = &&L_LDRSH64,
        [PD_LDRSH32] = &&L_LDRSH32,
        [PD_LDRSW] = &&L_LDRSW,
        [PD_STR64U] = &&L_STR64U,
        [PD_STR32U] = &&L_STR32U,
        [PD_STRB] = &&L_STRB,
        [PD_STRH] = &&L_STRH,
        [PD_LDR64PRE] = &&L_LDR64PRE,
        [PD_LDR64POST] = &&L_LDR64POST,
        [PD_LDR32PRE] = &&L_LDR32PRE,
        [PD_LDR32POST] = &&L_LDR32POST,
        [PD_STR64PRE] = &&L_STR64PRE,
        [PD_STR64POST] = &&L_STR64POST,
        [PD_STR32PRE] = &&L_STR32PRE,
        [PD_STR32POST] = &&L_STR32POST,
        [PD_NARROWWB] = &&L_NARROWWB,
        [PD_LDRBPOST] = &&L_LDRBPOST,
        [PD_STRBPOST] = &&L_STRBPOST,
        [PD_LDR64RO] = &&L_LDR64RO,
        [PD_LDR32RO] = &&L_LDR64RO,
        [PD_LDRBRO] = &&L_LDR64RO,
        [PD_LDRHRO] = &&L_LDR64RO,
        [PD_STR64RO] = &&L_LDR64RO,
        [PD_STR32RO] = &&L_LDR64RO,
        [PD_STRBRO] = &&L_LDR64RO,
        [PD_STRHRO] = &&L_LDR64RO,
        [PD_LDRLIT64] = &&L_LDRLIT64,
        [PD_LDRLIT32] = &&L_LDRLIT32,
        [PD_LDRLITV] = &&L_LDRLITV,
        [PD_LDP64] = &&L_LDP64,
        [PD_LDP64PRE] = &&L_LDP64,
        [PD_LDP64POST] = &&L_LDP64,
        [PD_LDP32] = &&L_LDP64,
        [PD_LDP32PRE] = &&L_LDP64,
        [PD_LDP32POST] = &&L_LDP64,
        [PD_STP64] = &&L_STP64,
        [PD_STP64PRE] = &&L_STP64,
        [PD_STP64POST] = &&L_STP64,
        [PD_STP32] = &&L_STP64,
        [PD_STP32PRE] = &&L_STP64,
        [PD_STP32POST] = &&L_STP64,
        [PD_LDRQ] = &&L_LDRQ,
        [PD_STRQ] = &&L_STRQ,
        [PD_LDRV] = &&L_LDRV,
        [PD_LD1R] = &&L_LD1R,
        [PD_STRV] = &&L_STRV,
        [PD_LDRQPRE] = &&L_LDRQPRE,
        [PD_LDRQPOST] = &&L_LDRQPOST,
        [PD_STRQPRE] = &&L_STRQPRE,
        [PD_STRQPOST] = &&L_STRQPOST,
        [PD_LDPQ] = &&L_LDPQ,
        [PD_LDPQPRE] = &&L_LDPQ,
        [PD_LDPQPOST] = &&L_LDPQ,
        [PD_STPQ] = &&L_STPQ,
        [PD_STPQPRE] = &&L_STPQ,
        [PD_STPQPOST] = &&L_STPQ,
        [PD_LDPD] = &&L_LDPD,
        [PD_LDPDPRE] = &&L_LDPD,
        [PD_LDPDPOST] = &&L_LDPD,
        [PD_STPD] = &&L_STPD,
        [PD_STPDPRE] = &&L_STPD,
        [PD_STPDPOST] = &&L_STPD,
#ifdef SM_NEON_SHA2
        [PD_SHA256H] = &&L_SHA256H,
        [PD_SHA256H2] = &&L_SHA256H2,
        [PD_SHA256SU0] = &&L_SHA256SU0,
        [PD_SHA256SU1] = &&L_SHA256SU1,
#ifdef __ARM_FEATURE_AES
        [PD_AESE] = &&L_AESE,
        [PD_AESD] = &&L_AESD,
        [PD_AESMC] = &&L_AESMC,
        [PD_AESIMC] = &&L_AESIMC,
        [PD_PMULL64] = &&L_PMULL64,
#endif
        [PD_ADD4S] = &&L_ADD4S,
        [PD_ORR16B] = &&L_ORR16B,
        [PD_AND16B] = &&L_AND16B,
        [PD_CMEQ16B] = &&L_CMEQ16B,
        [PD_ADDP16B] = &&L_ADDP16B,
        [PD_BIF16B] = &&L_BIF16B,
        [PD_CMEQZ16B] = &&L_CMEQZ16B,
        [PD_DUP16B] = &&L_DUP16B,
        [PD_DUP4S] = &&L_DUP4S,
        [PD_UMOVD] = &&L_UMOVD,
        [PD_FMOVWS] = &&L_FMOVWS,
        [PD_FMOVSW] = &&L_FMOVSW,
        [PD_FMOVDX] = &&L_FMOVDX,
        [PD_FMOVS] = &&L_FMOVS,
        [PD_FMOVD] = &&L_FMOVD,
        [PD_REV32] = &&L_REV32,
#endif
    };
#pragma GCC diagnostic pop
    PDEnt *e;
    u32 insn;
    u64 pc = c->pc, count = c->icount, current;

/* Validate even on consecutive hits. Funnel misses into one cold refill. */
#define FETCH do { \
        current = pc; \
        memcpy(&insn, page + (pc & 4092), 4); \
        pc += 4; \
        e = slots + ((current & 4092) >> 2); \
        if (UNLIKELY(e->insn != insn)) goto refill; \
    } while (0)

/* Give each expansion a distinct, instruction-free compiler barrier.
 * Otherwise Clang folds most handler tails into one indirect branch. */
#define RUN do { \
        __asm__ volatile("" :: "i"(__COUNTER__)); \
        goto *pd_tab[e->op]; \
    } while (0)
#define DISPATCH do { FETCH; RUN; } while (0)

/* A branch or fallback can change any PC bit, including alignment. A
 * sequential instruction can only leave the page at the next boundary. */
#define TARGET do { \
        if (UNLIKELY((++count >= limit) | ((pc & ~4092ULL) != fetchPageBase))) goto done; \
        DISPATCH; \
    } while (0)
#define ADVANCE do { \
        if (UNLIKELY((++count >= limit) | !(pc & 4095))) goto done; \
        FETCH; \
    } while (0)
#define NEXT do { ADVANCE; RUN; } while (0)

/* Common successors can use a direct jump after the usual validation. */
#define THEN(opcode) do { \
        ADVANCE; \
        if (e->op == PD_##opcode) goto L_##opcode; \
        RUN; \
    } while (0)

#define ACCESS(op) do { if (UNLIKELY(!(op))) goto fault; } while (0)

    DISPATCH;

refill:
    pd_fill(e, insn);
    goto *pd_tab[e->op];

L_GENERIC:
    c->cur_insn_pc = current;
    c->pc = pc;
    c->icount = count;
    exec_a64(c, insn);
    pc = c->pc;
    if (UNLIKELY(*exception)) {
        c->icount = count + 1;
        return insn;
    }
    TARGET;
L_SVC:
    c->cur_insn_pc = current;
    c->pc = pc;
    c->icount = count;
    pd_svc(c, insn);
    ++c->icount;
    return insn;
L_NOP:
    NEXT;

#ifdef SM_NEON_SHA2
#define VEC(reg) vld1q_u32(c->v[e->reg].s)
L_SHA256H:
    vst1q_u32(c->v[e->rd].s, vsha256hq_u32(VEC(rd), VEC(rn), VEC(rm))); NEXT;
L_SHA256H2:
    vst1q_u32(c->v[e->rd].s, vsha256h2q_u32(VEC(rd), VEC(rn), VEC(rm))); NEXT;
L_SHA256SU0:
    vst1q_u32(c->v[e->rd].s, vsha256su0q_u32(VEC(rd), VEC(rn))); NEXT;
L_SHA256SU1:
    vst1q_u32(c->v[e->rd].s, vsha256su1q_u32(VEC(rd), VEC(rn), VEC(rm))); NEXT;
L_ADD4S:
    vst1q_u32(c->v[e->rd].s, vaddq_u32(VEC(rn), VEC(rm))); NEXT;
L_ORR16B:
    vst1q_u32(c->v[e->rd].s, vorrq_u32(VEC(rn), VEC(rm))); NEXT;
L_REV32:
    vst1q_u8(c->v[e->rd].b, vrev32q_u8(vld1q_u8(c->v[e->rn].b))); NEXT;
#define BYTES(reg) vld1q_u8(c->v[e->reg].b)
#ifdef __ARM_FEATURE_AES
L_AESE:
    vst1q_u8(c->v[e->rd].b, vaeseq_u8(BYTES(rd), BYTES(rn))); NEXT;
L_AESD:
    vst1q_u8(c->v[e->rd].b, vaesdq_u8(BYTES(rd), BYTES(rn))); NEXT;
L_AESMC:
    vst1q_u8(c->v[e->rd].b, vaesmcq_u8(BYTES(rn))); NEXT;
L_AESIMC:
    vst1q_u8(c->v[e->rd].b, vaesimcq_u8(BYTES(rn))); NEXT;
L_PMULL64: {
    unsigned lane = (insn >> 30) & 1;
    poly128_t product = vmull_p64(c->v[e->rn].d[lane], c->v[e->rm].d[lane]);
    vst1q_u64(c->v[e->rd].d, vreinterpretq_u64_p128(product));
    NEXT;
}
#endif
L_AND16B:
    vst1q_u8(c->v[e->rd].b, vandq_u8(BYTES(rn), BYTES(rm))); NEXT;
L_CMEQ16B:
    vst1q_u8(c->v[e->rd].b, vceqq_u8(BYTES(rn), BYTES(rm))); NEXT;
L_ADDP16B:
    vst1q_u8(c->v[e->rd].b, vpaddq_u8(BYTES(rn), BYTES(rm))); NEXT;
L_BIF16B:
    vst1q_u8(c->v[e->rd].b, vbslq_u8(BYTES(rm), BYTES(rd), BYTES(rn))); NEXT;
L_CMEQZ16B:
    vst1q_u8(c->v[e->rd].b, vceqzq_u8(BYTES(rn))); NEXT;
L_DUP16B:
    vst1q_u8(c->v[e->rd].b, vdupq_n_u8((u8)reg_x(c, e->rn))); NEXT;
L_DUP4S:
    vst1q_u32(c->v[e->rd].s, vdupq_n_u32((u32)reg_x(c, e->rn))); NEXT;
L_UMOVD:
    set_x(c, e->rd, c->v[e->rn].d[0]); NEXT;
L_FMOVWS:
    set_x(c, e->rd, c->v[e->rn].s[0]); NEXT;
L_FMOVSW:
    c->v[e->rd] = (V128){.d = {(u32)reg_x(c, e->rn), 0}}; NEXT;
L_FMOVDX:
    c->v[e->rd] = (V128){.d = {reg_x(c, e->rn), 0}}; NEXT;
L_FMOVS:
    c->v[e->rd] = (V128){.d = {c->v[e->rn].s[0], 0}}; NEXT;
L_FMOVD:
    c->v[e->rd] = (V128){.d = {c->v[e->rn].d[0], 0}}; NEXT;
#undef BYTES
#undef VEC
#endif

    /* ---- branches ---- */
L_B:
    pc = current + e->imm; TARGET;
L_BL:
        set_x(c, 30, current + 4);
        pc = current + e->imm;
        TARGET;
#define BRANCH(taken) do { \
        if (taken) pc = current + e->imm; \
        else if (history) { \
            unsigned slot = (unsigned)(current - fetchPageBase) / 4; \
            history->fallthrough[slot / 64] |= 1ULL << (slot % 64); \
        } \
    } while (0)
L_BCOND:
    BRANCH(cond_holds(c, e->rd));
    TARGET;
L_CBZ64:
    BRANCH(reg_x(c, e->rd) == 0);
    TARGET;
L_CBZ32:
    BRANCH((u32)reg_x(c, e->rd) == 0);
    TARGET;
L_CBNZ64:
    BRANCH(reg_x(c, e->rd) != 0);
    TARGET;
L_CBNZ32:
    BRANCH((u32)reg_x(c, e->rd) != 0);
    TARGET;
L_TBZ:
    BRANCH(!((reg_x(c, e->rd) >> e->rm) & 1));
    TARGET;
L_TBNZ:
    BRANCH(((reg_x(c, e->rd) >> e->rm) & 1));
    TARGET;
#undef BRANCH
L_BR:
    pc = reg_x(c, e->rn); TARGET;
L_BLR:
    {
        u64 tgt = reg_x(c, e->rn);           /* read before writing x30 */
        set_x(c, 30, current + 4);
        pc = tgt;
        TARGET;
    }

    /* ---- add/sub immediate ---- */
L_ADD64I:
    set_xsp(c, e->rd, reg_xsp(c, e->rn) + e->imm); NEXT;
L_ADD32I:
    set_xsp(c, e->rd, (u32)(reg_xsp(c, e->rn) + e->imm)); NEXT;
L_SUB64I:
    set_xsp(c, e->rd, reg_xsp(c, e->rn) - e->imm); NEXT;
L_SUB32I:
    set_xsp(c, e->rd, (u32)(reg_xsp(c, e->rn) - e->imm)); NEXT;
L_ADDS64I:
    {
        u32 fl; u64 r = pd_awc(reg_xsp(c, e->rn), e->imm, 0, true, &fl);
        c->nzcv = fl; set_x(c, e->rd, r); NEXT;
    }
L_ADDS32I:
    {
        u32 fl; u64 r = pd_awc(reg_xsp(c, e->rn), e->imm, 0, false, &fl);
        c->nzcv = fl; set_x(c, e->rd, (u32)r); NEXT;
    }
L_SUBS64I:
    {   /* imm stored pre-inverted (~imm) */
        u32 fl; u64 r = pd_awc(reg_xsp(c, e->rn), e->imm, 1, true, &fl);
        c->nzcv = fl; set_x(c, e->rd, r); THEN(BCOND);
    }
L_SUBS32I:
    {
        u32 fl; u64 r = pd_awc(reg_xsp(c, e->rn), e->imm, 1, false, &fl);
        c->nzcv = fl; set_x(c, e->rd, (u32)r); THEN(BCOND);
    }

    /* ---- logical immediate (imm = wmask, already width-truncated) ---- */
L_AND64I:
    set_xsp(c, e->rd, reg_x(c, e->rn) & e->imm); NEXT;
L_AND32I:
    set_xsp(c, e->rd, (u32)(reg_x(c, e->rn) & e->imm)); NEXT;
L_ORR64I:
    set_xsp(c, e->rd, reg_x(c, e->rn) | e->imm); NEXT;
L_ORR32I:
    set_xsp(c, e->rd, (u32)(reg_x(c, e->rn) | e->imm)); NEXT;
L_EOR64I:
    set_xsp(c, e->rd, reg_x(c, e->rn) ^ e->imm); NEXT;
L_EOR32I:
    set_xsp(c, e->rd, (u32)(reg_x(c, e->rn) ^ e->imm)); NEXT;
L_ANDS64I:
    {
        u64 r = reg_x(c, e->rn) & e->imm;
        pd_logical_flags(c, r, true); set_x(c, e->rd, r); THEN(BCOND);
    }
L_ANDS32I:
    {
        u64 r = (u32)(reg_x(c, e->rn) & e->imm);
        pd_logical_flags(c, r, false); set_x(c, e->rd, r); THEN(BCOND);
    }

    /* Single-register atomics. Only use aligned data cache hits. A miss
     * must leave the monitor intact for the regular fault-aware decoder. */
L_LDAR: {
    u64 va = reg_xsp(c, e->rn);
    const void *ptr = pd_pointer(dtlb, va, e->imm, false);
    if (UNLIKELY(!ptr || ((uintptr_t)ptr & (e->imm - 1)))) goto L_GENERIC;
    u64 value;
    switch (e->imm) {
        case 1: value = __atomic_load_n((const u8 *)ptr, __ATOMIC_ACQUIRE); break;
        case 2: value = __atomic_load_n((const u16 *)ptr, __ATOMIC_ACQUIRE); break;
        case 4: value = __atomic_load_n((const u32 *)ptr, __ATOMIC_ACQUIRE); break;
        default: value = __atomic_load_n((const u64 *)ptr, __ATOMIC_ACQUIRE); break;
    }
    if (e->op == PD_LDXR) {
        c->excl_addr = va;
        c->excl_size = e->imm;
        c->excl_val = value;
        c->excl_valid = true;
    }
    set_x(c, e->rd, value);
    NEXT;
}
L_STXR: {
    u64 va = reg_xsp(c, e->rn);
    bool stored = false;
    if (c->excl_valid && c->excl_addr == va && c->excl_size == e->imm) {
        void *ptr = pd_pointer(dtlb, va, e->imm, true);
        if (UNLIKELY(!ptr || ((uintptr_t)ptr & (e->imm - 1)))) goto L_GENERIC;
        u64 value = reg_x(c, e->rd);
        if (BIT(15)) __atomic_thread_fence(__ATOMIC_RELEASE);
#define STORE_EXCL(T) do { \
            T old = (T)c->excl_val; \
            stored = __atomic_compare_exchange_n((T *)ptr, &old, (T)value, false, \
                                                  __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); \
        } while (0)
        switch (e->imm) {
            case 1: STORE_EXCL(u8); break;
            case 2: STORE_EXCL(u16); break;
            case 4: STORE_EXCL(u32); break;
            default: STORE_EXCL(u64); break;
        }
#undef STORE_EXCL
    }
    c->excl_valid = false;
    set_x(c, e->rm, !stored);
    NEXT;
}
    /* ---- system / move wide / PC-relative ---- */
L_DCZVA: {
    u64 va = reg_x(c, e->rd) & ~63ULL;
    void *line = pd_pointer(dtlb, va, 64, true);
    if (UNLIKELY(!line || !(c->sctlr[1] & SCTLR_DZE))) goto L_GENERIC;
    memset(line, 0, 64);
    NEXT;
}
L_TPIDR:
    set_x(c, e->rd, c->tpidr[0]); NEXT;
L_MOVI:
    set_x(c, e->rd, e->imm); NEXT;   /* MOVZ/MOVN, precomputed */
L_MOVK64:
        set_x(c, e->rd, (reg_x(c, e->rd) & ~(0xffffULL << e->rm)) | e->imm);
        NEXT;
L_MOVK32:
        set_x(c, e->rd, (u32)((reg_x(c, e->rd) & ~(0xffffULL << e->rm)) | e->imm));
        NEXT;
L_ADR:
    set_x(c, e->rd, current + e->imm); NEXT;
L_ADRP:
    set_x(c, e->rd, (current & ~0xfffULL) + e->imm); NEXT;

    /* ---- bitfield aliases ---- */
L_LSL64I:
    set_x(c, e->rd, reg_x(c, e->rn) << e->rm); NEXT;
L_LSL32I:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) << e->rm)); NEXT;
L_LSR64I:
    set_x(c, e->rd, reg_x(c, e->rn) >> e->rm); NEXT;
L_LSR32I:
    set_x(c, e->rd, (u32)reg_x(c, e->rn) >> e->rm); NEXT;
L_ASR64I:
    set_x(c, e->rd, (u64)((s64)reg_x(c, e->rn) >> e->rm)); NEXT;
L_ASR32I:
    set_x(c, e->rd, (u32)((s32)(u32)reg_x(c, e->rn) >> e->rm)); NEXT;
L_UBFX64:
    set_x(c, e->rd, (reg_x(c, e->rn) >> e->rm) & e->imm); NEXT;
L_UBFX32:
    set_x(c, e->rd, (reg_x(c, e->rn) >> e->rm) & e->imm); NEXT;
L_UBFIZ64:
    set_x(c, e->rd, (reg_x(c, e->rn) & e->imm) << e->rm); NEXT;
L_UBFIZ32:
    set_x(c, e->rd, (u32)((reg_x(c, e->rn) & e->imm) << e->rm)); NEXT;
L_SBFX64:
    /* rm = left shift, imm = arithmetic right shift */
        set_x(c, e->rd, (u64)((s64)(reg_x(c, e->rn) << e->rm) >> e->imm));
        NEXT;
L_SBFX32:
        set_x(c, e->rd, (u32)((s32)((u32)reg_x(c, e->rn) << e->rm) >> e->imm));
        NEXT;
L_EXTR64:
    {
        u64 hi = reg_x(c, e->rn), lo = reg_x(c, e->rm);
        set_x(c, e->rd, e->imm ? ((hi << (64 - e->imm)) | (lo >> e->imm)) : lo);
        NEXT;
    }
L_EXTR32:
    {
        u32 h = (u32)reg_x(c, e->rn), l = (u32)reg_x(c, e->rm);
        set_x(c, e->rd, e->imm ? (u32)((h << (32 - e->imm)) | (l >> e->imm)) : l);
        NEXT;
    }

    /* ---- logical shifted register, LSL #0 ---- */
L_AND64:
    set_x(c, e->rd, reg_x(c, e->rn) & reg_x(c, e->rm)); NEXT;
L_AND32:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) & reg_x(c, e->rm))); NEXT;
L_BIC64:
    set_x(c, e->rd, reg_x(c, e->rn) & ~reg_x(c, e->rm)); NEXT;
L_BIC32:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) & ~reg_x(c, e->rm))); NEXT;
L_ORR64:
    set_x(c, e->rd, reg_x(c, e->rn) | reg_x(c, e->rm)); NEXT;
L_ORR32:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) | reg_x(c, e->rm))); NEXT;
L_ORN64:
    set_x(c, e->rd, reg_x(c, e->rn) | ~reg_x(c, e->rm)); NEXT;
L_ORN32:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) | ~reg_x(c, e->rm))); NEXT;
L_EOR64:
    set_x(c, e->rd, reg_x(c, e->rn) ^ reg_x(c, e->rm)); NEXT;
L_EOR32:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) ^ reg_x(c, e->rm))); NEXT;
L_EON64:
    set_x(c, e->rd, reg_x(c, e->rn) ^ ~reg_x(c, e->rm)); NEXT;
L_EON32:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) ^ ~reg_x(c, e->rm))); NEXT;
L_ANDS64:
    {
        u64 r = reg_x(c, e->rn) & reg_x(c, e->rm);
        pd_logical_flags(c, r, true); set_x(c, e->rd, r); THEN(BCOND);
    }
L_ANDS32:
    {
        u64 r = (u32)(reg_x(c, e->rn) & reg_x(c, e->rm));
        pd_logical_flags(c, r, false); set_x(c, e->rd, r); THEN(BCOND);
    }
L_BICS64:
    {
        u64 r = reg_x(c, e->rn) & ~reg_x(c, e->rm);
        pd_logical_flags(c, r, true); set_x(c, e->rd, r); NEXT;
    }
L_BICS32:
    {
        u64 r = (u32)(reg_x(c, e->rn) & ~reg_x(c, e->rm));
        pd_logical_flags(c, r, false); set_x(c, e->rd, r); NEXT;
    }

    /* ---- logical shifted register with shift (imm = N<<8|type<<6|amt) ---- */
L_AND64S:
    {
        bool is64 = (e->op == PD_AND64S || e->op == PD_ORR64S ||
                     e->op == PD_EOR64S || e->op == PD_ANDS64S);
        u64 op2 = pd_shift_reg(reg_x(c, e->rm), (unsigned)(e->imm >> 6) & 3,
                               (unsigned)e->imm & 63, is64);
        if (e->imm & 256) op2 = ~op2;
        u64 n = reg_x(c, e->rn), r;
        if (e->op == PD_AND64S || e->op == PD_AND32S ||
            e->op == PD_ANDS64S || e->op == PD_ANDS32S) r = n & op2;
        else if (e->op == PD_ORR64S || e->op == PD_ORR32S) r = n | op2;
        else r = n ^ op2;
        if (!is64) r = (u32)r;
        if (e->op == PD_ANDS64S || e->op == PD_ANDS32S) pd_logical_flags(c, r, is64);
        set_x(c, e->rd, r);
        NEXT;
    }

    /* ---- add/sub shifted register, LSL #0 ---- */
L_ADD64R:
    set_x(c, e->rd, reg_x(c, e->rn) + reg_x(c, e->rm)); NEXT;
L_ADD32R:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) + reg_x(c, e->rm))); NEXT;
L_SUB64R:
    set_x(c, e->rd, reg_x(c, e->rn) - reg_x(c, e->rm)); NEXT;
L_SUB32R:
    set_x(c, e->rd, (u32)(reg_x(c, e->rn) - reg_x(c, e->rm))); NEXT;
L_ADDS64R:
    {
        u32 fl; u64 r = pd_awc(reg_x(c, e->rn), reg_x(c, e->rm), 0, true, &fl);
        c->nzcv = fl; set_x(c, e->rd, r); NEXT;
    }
L_ADDS32R:
    {
        u32 fl; u64 r = pd_awc(reg_x(c, e->rn), reg_x(c, e->rm), 0, false, &fl);
        c->nzcv = fl; set_x(c, e->rd, (u32)r); NEXT;
    }
L_SUBS64R:
    {
        u32 fl; u64 r = pd_awc(reg_x(c, e->rn), ~reg_x(c, e->rm), 1, true, &fl);
        c->nzcv = fl; set_x(c, e->rd, r); THEN(BCOND);
    }
L_SUBS32R:
    {
        u32 fl; u64 r = pd_awc(reg_x(c, e->rn), ~reg_x(c, e->rm), 1, false, &fl);
        c->nzcv = fl; set_x(c, e->rd, (u32)r); THEN(BCOND);
    }

    /* ---- add/sub shifted register with shift (imm = type<<6|amt) ---- */
L_ADD64RS:
    {
        bool is64 = (e->op == PD_ADD64RS || e->op == PD_SUB64RS ||
                     e->op == PD_ADDS64RS || e->op == PD_SUBS64RS);
        bool sub = (e->op == PD_SUB64RS || e->op == PD_SUB32RS ||
                    e->op == PD_SUBS64RS || e->op == PD_SUBS32RS);
        bool S = (e->op == PD_ADDS64RS || e->op == PD_ADDS32RS ||
                  e->op == PD_SUBS64RS || e->op == PD_SUBS32RS);
        u64 op2 = pd_shift_reg(reg_x(c, e->rm), (unsigned)(e->imm >> 6) & 3,
                               (unsigned)e->imm & 63, is64);
        u32 fl;
        u64 n = reg_x(c, e->rn);
        u64 r = sub ? pd_awc(n, ~op2, 1, is64, &fl)
                    : pd_awc(n, op2, 0, is64, &fl);
        if (S) c->nzcv = fl;
        set_x_sz(c, e->rd, is64, r);
        NEXT;
    }

    /* ---- add/sub extended register (imm = option<<3|imm3) ---- */
L_ADDX64:
    {
        bool is64 = (e->op == PD_ADDX64 || e->op == PD_SUBX64 ||
                     e->op == PD_ADDSX64 || e->op == PD_SUBSX64);
        bool sub = (e->op == PD_SUBX64 || e->op == PD_SUBX32 ||
                    e->op == PD_SUBSX64 || e->op == PD_SUBSX32);
        bool S = (e->op == PD_ADDSX64 || e->op == PD_ADDSX32 ||
                  e->op == PD_SUBSX64 || e->op == PD_SUBSX32);
        u64 op2 = pd_extend_reg(reg_x(c, e->rm), (unsigned)(e->imm >> 3) & 7,
                                (unsigned)e->imm & 7);
        u64 n = reg_xsp(c, e->rn);
        u32 fl;
        u64 r = sub ? pd_awc(n, ~op2, 1, is64, &fl)
                    : pd_awc(n, op2, 0, is64, &fl);
        if (S) { c->nzcv = fl; set_x_sz(c, e->rd, is64, r); }
        else set_xsp(c, e->rd, is64 ? r : (u32)r);
        NEXT;
    }

    /* ---- 3-source ---- */
L_MADD64:
        set_x(c, e->rd, reg_x(c, (unsigned)e->imm) + reg_x(c, e->rn) * reg_x(c, e->rm));
        NEXT;
L_MADD32:
        set_x(c, e->rd, (u32)(reg_x(c, (unsigned)e->imm) + reg_x(c, e->rn) * reg_x(c, e->rm)));
        NEXT;
L_MSUB64:
        set_x(c, e->rd, reg_x(c, (unsigned)e->imm) - reg_x(c, e->rn) * reg_x(c, e->rm));
        NEXT;
L_MSUB32:
        set_x(c, e->rd, (u32)(reg_x(c, (unsigned)e->imm) - reg_x(c, e->rn) * reg_x(c, e->rm)));
        NEXT;
L_SMADDL:
        set_x(c, e->rd, reg_x(c, (unsigned)e->imm) +
              (u64)((s64)(s32)(u32)reg_x(c, e->rn) * (s64)(s32)(u32)reg_x(c, e->rm)));
        NEXT;
L_SMSUBL:
        set_x(c, e->rd, reg_x(c, (unsigned)e->imm) -
              (u64)((s64)(s32)(u32)reg_x(c, e->rn) * (s64)(s32)(u32)reg_x(c, e->rm)));
        NEXT;
L_UMADDL:
        set_x(c, e->rd, reg_x(c, (unsigned)e->imm) +
              (u64)((u64)(u32)reg_x(c, e->rn) * (u64)(u32)reg_x(c, e->rm)));
        NEXT;
L_UMSUBL:
        set_x(c, e->rd, reg_x(c, (unsigned)e->imm) -
              (u64)((u64)(u32)reg_x(c, e->rn) * (u64)(u32)reg_x(c, e->rm)));
        NEXT;
L_SMULH:
        set_x(c, e->rd, (u64)smulh64((s64)reg_x(c, e->rn), (s64)reg_x(c, e->rm)));
        NEXT;
L_UMULH:
        set_x(c, e->rd, umulh64(reg_x(c, e->rn), reg_x(c, e->rm)));
        NEXT;

    /* ---- conditional select (imm = cond) ---- */
L_CSEL64:
    {
        bool is64 = (e->op == PD_CSEL64 || e->op == PD_CSINC64 ||
                     e->op == PD_CSINV64 || e->op == PD_CSNEG64);
        u64 r;
        if (cond_holds(c, (unsigned)e->imm)) r = reg_x(c, e->rn);
        else {
            u64 m = reg_x(c, e->rm);
            if (e->op == PD_CSEL64 || e->op == PD_CSEL32) r = m;
            else if (e->op == PD_CSINC64 || e->op == PD_CSINC32) r = m + 1;
            else if (e->op == PD_CSINV64 || e->op == PD_CSINV32) r = ~m;
            else r = 0 - m;                          /* CSNEG: unsigned
                                                      * negation, so the
                                                      * INT64_MIN operand is
                                                      * arithmetic and not
                                                      * signed overflow */
        }
        set_x_sz(c, e->rd, is64, r);
        NEXT;
    }

    /* ---- conditional compare (imm = cond | imm5<<8 | flags<<32) ---- */
L_CCMP64I:
    {
        bool is64 = (e->op == PD_CCMP64I || e->op == PD_CCMP64R ||
                     e->op == PD_CCMN64I || e->op == PD_CCMN64R);
        bool cmp = (e->op == PD_CCMP64I || e->op == PD_CCMP32I ||
                    e->op == PD_CCMP64R || e->op == PD_CCMP32R);
        bool is_imm = (e->op == PD_CCMP64I || e->op == PD_CCMP32I ||
                       e->op == PD_CCMN64I || e->op == PD_CCMN32I);
        if (cond_holds(c, (unsigned)e->imm & 15)) {
            u64 n = reg_x(c, e->rn);
            u64 m = is_imm ? ((e->imm >> 8) & 31) : reg_x(c, e->rm);
            u32 fl;
            if (cmp) pd_awc(n, ~m, 1, is64, &fl);
            else pd_awc(n, m, 0, is64, &fl);
            c->nzcv = fl;
        } else {
            c->nzcv = (u32)(e->imm >> 32);   /* precomputed flags word */
        }
        NEXT;
    }

    /* ---- 1-source ---- */
L_RBIT: {
        u64 n = reg_x(c, e->rn);
        set_x(c, e->rd, e->insn >> 31 ? __builtin_bitreverse64(n) : __builtin_bitreverse32((u32)n));
        NEXT;
    }
L_REV16: {
        u64 n = reg_x(c, e->rn), even = 0x00ff00ff00ff00ffULL;
        set_x_sz(c, e->rd, e->insn >> 31, ((n & even) << 8) | ((n >> 8) & even));
        NEXT;
    }
L_REV32X: {
        u64 n = __builtin_bswap64(reg_x(c, e->rn));
        set_x(c, e->rd, (n << 32) | (n >> 32));
        NEXT;
    }
L_CLS: {
        u64 n = reg_x(c, e->rn);
        set_x(c, e->rd, e->insn >> 31 ? __builtin_clrsbll((s64)n) : __builtin_clrsb((s32)n));
        NEXT;
    }
L_REV64:
    set_x(c, e->rd, __builtin_bswap64(reg_x(c, e->rn))); NEXT;
L_REVW:
    set_x(c, e->rd, __builtin_bswap32((u32)reg_x(c, e->rn))); NEXT;
L_CLZ64:
    {
        u64 n = reg_x(c, e->rn);
        set_x(c, e->rd, n ? (u64)__builtin_clzll(n) : 64);
        NEXT;
    }
L_CLZ32:
    {
        u32 n = (u32)reg_x(c, e->rn);
        set_x(c, e->rd, n ? (u32)__builtin_clz(n) : 32);
        NEXT;
    }

    /* ---- 2-source ---- */
L_UDIV64:
    {
        u64 n = reg_x(c, e->rn), m = reg_x(c, e->rm);
        set_x(c, e->rd, m == 0 ? 0 : n / m);
        NEXT;
    }
L_UDIV32:
    {
        u32 a = (u32)reg_x(c, e->rn), b = (u32)reg_x(c, e->rm);
        set_x(c, e->rd, b ? a / b : 0);
        NEXT;
    }
L_SDIV64:
    {
        s64 a = (s64)reg_x(c, e->rn), b = (s64)reg_x(c, e->rm);
        set_x(c, e->rd, (b == 0) ? 0 : (u64)((b == -1 && a == INT64_MIN) ? a : a / b));
        NEXT;
    }
L_SDIV32:
    {
        s32 a = (s32)(u32)reg_x(c, e->rn), b = (s32)(u32)reg_x(c, e->rm);
        set_x(c, e->rd, b ? (u32)((b == -1 && a == INT32_MIN) ? a : a / b) : 0);
        NEXT;
    }
L_LSLV64:
    set_x(c, e->rd, pd_shift_reg(reg_x(c, e->rn), 0, (unsigned)reg_x(c, e->rm), true)); NEXT;
L_LSLV32:
    set_x(c, e->rd, (u32)pd_shift_reg(reg_x(c, e->rn), 0, (unsigned)reg_x(c, e->rm), false)); NEXT;
L_LSRV64:
    set_x(c, e->rd, pd_shift_reg(reg_x(c, e->rn), 1, (unsigned)reg_x(c, e->rm), true)); NEXT;
L_LSRV32:
    set_x(c, e->rd, (u32)pd_shift_reg(reg_x(c, e->rn), 1, (unsigned)reg_x(c, e->rm), false)); NEXT;
L_ASRV64:
    set_x(c, e->rd, pd_shift_reg(reg_x(c, e->rn), 2, (unsigned)reg_x(c, e->rm), true)); NEXT;
L_ASRV32:
    set_x(c, e->rd, (u32)pd_shift_reg(reg_x(c, e->rn), 2, (unsigned)reg_x(c, e->rm), false)); NEXT;
L_RORV64:
    set_x(c, e->rd, pd_shift_reg(reg_x(c, e->rn), 3, (unsigned)reg_x(c, e->rm), true)); NEXT;
L_RORV32:
    set_x(c, e->rd, (u32)pd_shift_reg(reg_x(c, e->rn), 3, (unsigned)reg_x(c, e->rm), false)); NEXT;

    /* ---- integer load/store, va = base + imm ---- */
L_LDR64U:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 8, &v));
        set_x(c, e->rd, v);
        NEXT;
    }
L_LDR32U:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 4, &v));
        set_x(c, e->rd, (u32)v);
        NEXT;
    }
L_LDRB:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 1, &v));
        set_x(c, e->rd, v);
        NEXT;
    }
L_LDRH:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 2, &v));
        set_x(c, e->rd, v);
        NEXT;
    }
L_LDRSB64:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 1, &v));
        set_x(c, e->rd, sign_extend(v, 8));
        NEXT;
    }
L_LDRSB32:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 1, &v));
        set_x(c, e->rd, (u32)sign_extend(v, 8));
        NEXT;
    }
L_LDRSH64:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 2, &v));
        set_x(c, e->rd, sign_extend(v, 16));
        NEXT;
    }
L_LDRSH32:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 2, &v));
        set_x(c, e->rd, (u32)sign_extend(v, 16));
        NEXT;
    }
L_LDRSW:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 4, &v));
        set_x(c, e->rd, sign_extend(v, 32));
        NEXT;
    }
L_STR64U:
    ACCESS(pd_write(c, dtlb, reg_xsp(c, e->rn) + e->imm, 8, reg_x(c, e->rd))); NEXT;
L_STR32U:
    ACCESS(pd_write(c, dtlb, reg_xsp(c, e->rn) + e->imm, 4, reg_x(c, e->rd))); NEXT;
L_STRB:
    ACCESS(pd_write(c, dtlb, reg_xsp(c, e->rn) + e->imm, 1, reg_x(c, e->rd))); NEXT;
L_STRH:
    ACCESS(pd_write(c, dtlb, reg_xsp(c, e->rn) + e->imm, 2, reg_x(c, e->rd))); NEXT;

    /* ---- pre/post-indexed (writeback commits only after success) ---- */
L_LDR64PRE:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 8, &v));
        set_x(c, e->rd, v); set_xsp(c, e->rn, va);
        NEXT;
    }
L_LDR64POST:
    {
        u64 base = reg_xsp(c, e->rn), v;
        ACCESS(pd_read(c, dtlb, base, 8, &v));
        set_x(c, e->rd, v); set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }
L_LDR32PRE:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm, v;
        ACCESS(pd_read(c, dtlb, va, 4, &v));
        set_x(c, e->rd, (u32)v); set_xsp(c, e->rn, va);
        NEXT;
    }
L_LDR32POST:
    {
        u64 base = reg_xsp(c, e->rn), v;
        ACCESS(pd_read(c, dtlb, base, 4, &v));
        set_x(c, e->rd, (u32)v); set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }
L_STR64PRE:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm;
        ACCESS(pd_write(c, dtlb, va, 8, reg_x(c, e->rd)));
        set_xsp(c, e->rn, va);
        NEXT;
    }
L_STR64POST:
    {
        u64 base = reg_xsp(c, e->rn);
        ACCESS(pd_write(c, dtlb, base, 8, reg_x(c, e->rd)));
        set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }
L_STR32PRE:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm;
        ACCESS(pd_write(c, dtlb, va, 4, reg_x(c, e->rd)));
        set_xsp(c, e->rn, va);
        NEXT;
    }
L_STR32POST:
    {
        u64 base = reg_xsp(c, e->rn);
        ACCESS(pd_write(c, dtlb, base, 4, reg_x(c, e->rd)));
        set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }
L_NARROWWB:
    {
        u64 base = reg_xsp(c, e->rn), next = base + e->imm;
        u64 va = (e->insn & (1u << 11)) ? next : base;
        unsigned size = e->insn >> 30, opc = (e->insn >> 22) & 3;
        if (!opc) {
            u64 v = reg_x(c, e->rd);
            ACCESS(size ? pd_write(c, dtlb, va, 2, v) : pd_write(c, dtlb, va, 1, v));
        } else {
            u64 v;
            if (!size) ACCESS(pd_read(c, dtlb, va, 1, &v));
            else if (size == 1) ACCESS(pd_read(c, dtlb, va, 2, &v));
            else ACCESS(pd_read(c, dtlb, va, 4, &v));
            if (opc >= 2) v = sign_extend(v, 8u << size);
            set_x_sz(c, e->rd, opc != 3, v);
        }
        set_xsp(c, e->rn, next);
        NEXT;
    }
L_LDRBPOST:
    {
        u64 base = reg_xsp(c, e->rn), v;
        ACCESS(pd_read(c, dtlb, base, 1, &v));
        set_x(c, e->rd, v); set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }
L_STRBPOST:
    {
        u64 base = reg_xsp(c, e->rn);
        ACCESS(pd_write(c, dtlb, base, 1, reg_x(c, e->rd)));
        set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }

    /* ---- register offset (imm = option<<3|shift) ---- */
L_LDR64RO:
    {
        u64 va = reg_xsp(c, e->rn) +
                 pd_extend_reg(reg_x(c, e->rm), (unsigned)(e->imm >> 3) & 7,
                               (unsigned)e->imm & 7);
        u64 v;
        if (e->op == PD_LDR64RO) { ACCESS(pd_read(c, dtlb, va, 8, &v)); set_x(c, e->rd, v); }
        else if (e->op == PD_LDR32RO) { ACCESS(pd_read(c, dtlb, va, 4, &v)); set_x(c, e->rd, (u32)v); }
        else if (e->op == PD_LDRBRO) { ACCESS(pd_read(c, dtlb, va, 1, &v)); set_x(c, e->rd, v); }
        else if (e->op == PD_LDRHRO) { ACCESS(pd_read(c, dtlb, va, 2, &v)); set_x(c, e->rd, v); }
        else if (e->op == PD_STR64RO) ACCESS(pd_write(c, dtlb, va, 8, reg_x(c, e->rd)));
        else if (e->op == PD_STR32RO) ACCESS(pd_write(c, dtlb, va, 4, reg_x(c, e->rd)));
        else if (e->op == PD_STRBRO) ACCESS(pd_write(c, dtlb, va, 1, reg_x(c, e->rd)));
        else ACCESS(pd_write(c, dtlb, va, 2, reg_x(c, e->rd)));
        NEXT;
    }

    /* ---- literal ---- */
L_LDRLIT64:
    {
        u64 v;
        ACCESS(pd_read(c, dtlb, current + e->imm, 8, &v));
        set_x(c, e->rd, v);
        NEXT;
    }
L_LDRLIT32:
    {
        u64 v;
        ACCESS(pd_read(c, dtlb, current + e->imm, 4, &v));
        set_x(c, e->rd, (u32)v);
        NEXT;
    }
L_LDRLITV:
    {   /* SIMD&FP literal: rm = byte count 4/8/16; zero-extends into V[rd] */
        V128 v; v.d[0] = 0; v.d[1] = 0;
        u64 va = current + e->imm;
        if (e->rm == 16)
            ACCESS(pd_read128(c, dtlb, va, &v));
        else
            ACCESS(pd_read(c, dtlb, va, e->rm, &v.d[0]));
        c->v[e->rd] = v;
        NEXT;
    }

    /* ---- integer pairs (rm = Rt2; both loads land before either write) ---- */
    /* Prologues and epilogues often save several register pairs in a row.
     * Offset-only stack hits need no writeback, width or XZR handling.
     * Leave split pages and TLB misses to the fault-aware path below. */
L_LDP64:
    {
        if (e->op == PD_LDP64 && e->rn == 31 && e->rd != 31 && e->rm != 31) {
            const void *ptr = pd_pointer(dtlb, reg_xsp(c, 31) + e->imm, 16, false);
            if (ptr) {
                u64 pair[2];
                memcpy(pair, ptr, sizeof pair);
                c->x[e->rd] = pair[0];
                c->x[e->rm] = pair[1];
                THEN(LDP64);
            }
        }
        bool is64 = (e->op == PD_LDP64 || e->op == PD_LDP64PRE || e->op == PD_LDP64POST);
        bool post = (e->op == PD_LDP64POST || e->op == PD_LDP32POST);
        bool wb = post || e->op == PD_LDP64PRE || e->op == PD_LDP32PRE;
        u64 base = reg_xsp(c, e->rn);
        u64 addr = post ? base : base + e->imm;
        if (is64) {
            V128 pair;
            ACCESS(pd_read128(c, dtlb, addr, &pair));
            set_x(c, e->rd, pair.d[0]);
            set_x(c, e->rm, pair.d[1]);
        } else {
            u64 a, b;
            ACCESS(pd_read(c, dtlb, addr, 4, &a));
            ACCESS(pd_read(c, dtlb, addr + 4, 4, &b));
            set_x(c, e->rd, a);
            set_x(c, e->rm, b);
        }
        if (wb) set_xsp(c, e->rn, post ? base + e->imm : addr);
        THEN(LDP64);
    }
L_STP64:
    {
        if (e->op == PD_STP64 && e->rn == 31 && e->rd != 31 && e->rm != 31) {
            void *ptr = pd_pointer(dtlb, reg_xsp(c, 31) + e->imm, 16, true);
            if (ptr) {
                u64 pair[] = {c->x[e->rd], c->x[e->rm]};
                memcpy(ptr, pair, sizeof pair);
                THEN(STP64);
            }
        }
        bool is64 = (e->op == PD_STP64 || e->op == PD_STP64PRE || e->op == PD_STP64POST);
        bool post = (e->op == PD_STP64POST || e->op == PD_STP32POST);
        bool wb = post || e->op == PD_STP64PRE || e->op == PD_STP32PRE;
        u64 base = reg_xsp(c, e->rn);
        u64 addr = post ? base : base + e->imm;
        if (is64) {
            V128 pair;
            pair.d[0] = reg_x(c, e->rd);
            pair.d[1] = reg_x(c, e->rm);
            ACCESS(pd_write128(c, dtlb, addr, &pair));
        } else {
            ACCESS(pd_write(c, dtlb, addr, 4, reg_x(c, e->rd)));
            ACCESS(pd_write(c, dtlb, addr + 4, 4, reg_x(c, e->rm)));
        }
        if (wb) set_xsp(c, e->rn, post ? base + e->imm : addr);
        THEN(STP64);
    }

    /* ---- FP/SIMD register load/store (rd = Vt) ---- */
L_LDRQ:
    {
        V128 v;
        ACCESS(pd_read128(c, dtlb, reg_xsp(c, e->rn) + e->imm, &v));
        c->v[e->rd] = v;
        NEXT;
    }
L_STRQ:
    ACCESS(pd_write128(c, dtlb, reg_xsp(c, e->rn) + e->imm, &c->v[e->rd])); NEXT;
L_LD1R:
    {
        unsigned bytes = 1u << BITS(11, 10);
        u64 va = reg_xsp(c, e->rn), t;
        ACCESS(pd_read(c, dtlb, va, bytes, &t));
        t *= e->imm;
        c->v[e->rd].d[0] = t;
        c->v[e->rd].d[1] = BIT(30) ? t : 0;
        if (BIT(23))
            set_xsp(c, e->rn, va + (e->rm == 31 ? bytes : reg_x(c, e->rm)));
        NEXT;
    }
L_LDRV:
    {   /* rm = byte count 1/2/4/8; high half cleared */
        u64 t;
        ACCESS(pd_read(c, dtlb, reg_xsp(c, e->rn) + e->imm, e->rm, &t));
        c->v[e->rd].d[0] = t;
        c->v[e->rd].d[1] = 0;
        NEXT;
    }
L_STRV:
    ACCESS(pd_write(c, dtlb, reg_xsp(c, e->rn) + e->imm, e->rm, c->v[e->rd].d[0])); NEXT;
L_LDRQPRE:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm;
        V128 v;
        ACCESS(pd_read128(c, dtlb, va, &v));
        c->v[e->rd] = v; set_xsp(c, e->rn, va);
        NEXT;
    }
L_LDRQPOST:
    {
        u64 base = reg_xsp(c, e->rn);
        V128 v;
        ACCESS(pd_read128(c, dtlb, base, &v));
        c->v[e->rd] = v; set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }
L_STRQPRE:
    {
        u64 va = reg_xsp(c, e->rn) + e->imm;
        ACCESS(pd_write128(c, dtlb, va, &c->v[e->rd]));
        set_xsp(c, e->rn, va);
        NEXT;
    }
L_STRQPOST:
    {
        u64 base = reg_xsp(c, e->rn);
        ACCESS(pd_write128(c, dtlb, base, &c->v[e->rd]));
        set_xsp(c, e->rn, base + e->imm);
        NEXT;
    }

    /* ---- FP/SIMD pairs (rm = Vt2; first element commits even if the
     * second faults — matches decode.c's vreg_load ordering) ---- */
L_LDPQ:
    {
        bool post = (e->op == PD_LDPQPOST);
        bool wb = post || e->op == PD_LDPQPRE;
        u64 base = reg_xsp(c, e->rn);
        u64 addr = post ? base : base + e->imm;
        V128 v;
        ACCESS(pd_read128(c, dtlb, addr, &v));
        c->v[e->rd] = v;
        ACCESS(pd_read128(c, dtlb, addr + 16, &v));
        c->v[e->rm] = v;
        if (wb) set_xsp(c, e->rn, post ? base + e->imm : addr);
        NEXT;
    }
L_STPQ:
    {
        bool post = (e->op == PD_STPQPOST);
        bool wb = post || e->op == PD_STPQPRE;
        u64 base = reg_xsp(c, e->rn);
        u64 addr = post ? base : base + e->imm;
        ACCESS(pd_write128(c, dtlb, addr, &c->v[e->rd]));
        ACCESS(pd_write128(c, dtlb, addr + 16, &c->v[e->rm]));
        if (wb) set_xsp(c, e->rn, post ? base + e->imm : addr);
        NEXT;
    }
L_LDPD:
    {
        bool post = (e->op == PD_LDPDPOST);
        bool wb = post || e->op == PD_LDPDPRE;
        u64 base = reg_xsp(c, e->rn);
        u64 addr = post ? base : base + e->imm;
        u64 t;
        ACCESS(pd_read(c, dtlb, addr, 8, &t));
        c->v[e->rd].d[0] = t; c->v[e->rd].d[1] = 0;
        ACCESS(pd_read(c, dtlb, addr + 8, 8, &t));
        c->v[e->rm].d[0] = t; c->v[e->rm].d[1] = 0;
        if (wb) set_xsp(c, e->rn, post ? base + e->imm : addr);
        NEXT;
    }
L_STPD:
    {
        bool post = (e->op == PD_STPDPOST);
        bool wb = post || e->op == PD_STPDPRE;
        u64 base = reg_xsp(c, e->rn);
        u64 addr = post ? base : base + e->imm;
        ACCESS(pd_write(c, dtlb, addr, 8, c->v[e->rd].d[0]));
        ACCESS(pd_write(c, dtlb, addr + 8, 8, c->v[e->rm].d[0]));
        if (wb) set_xsp(c, e->rn, post ? base + e->imm : addr);
        NEXT;
    }

fault:
    // The memory helper supplied the syndrome and fault address.
    // Publish the precise PC together with the faulting instruction's count.
    pc = current;
    ++count;
done:
    /* Keep the register state local on a cross-page hit. Misalignment and
     * the signal return trampoline must go back through the scheduler. */
    if (followPages && count < limit && !*exception) {
        const u8 *next = mem_cached_code(c, pc);
        if (next) {
            page = next;
            fetchPageBase = pc & ~4095ULL;
            slots = pd_page(cache, fetchPageBase);
            DISPATCH;
        }
    }
    c->cur_insn_pc = current;
    c->pc = pc;
    c->icount = count;
    return insn;
#undef ACCESS
#undef THEN
#undef NEXT
#undef ADVANCE
#undef TARGET
#undef DISPATCH
#undef RUN
#undef FETCH
}
