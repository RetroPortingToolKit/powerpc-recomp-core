/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_TEST_INTEGER_REFERENCE_H
#define DOLRECOMP_TEST_INTEGER_REFERENCE_H

/* Results of the fixed-point instructions that write CA, OV, SO or CR0,
 * written from their definitions and not from the interpreter or an emitter.
 *
 * CA, OV, SO, CR0: PowerPC UISA (PEM chapter 8). OV of a sum is the exact
 * signed sum of all operands and the carry leaving 32 bits.
 * integer_corpus[]: cases of Andrew Church's ppc750cl.s (2019-01-11,
 * https://achurch.org/cpu-tests/ppc750cl.s, no copyright claimed), which its
 * author validated on a real Espresso.
 * rD of a division by zero and of 0x80000000/-1 is undefined in the PEM, and
 * the corpus checks only OV and SO there. The value, all ones for a negative
 * signed dividend and else zero, is hardware behaviour according to Dolphin
 * 2ca1ac337040, whose author compared it with hardware (dolphin-emu/dolphin
 * PR 6943); Cemu c9f3f1b43562 PPCInterpreterALU.hpp DIVW/DIVWU agrees. CR0 is
 * taken from that value.
 * srawi with rA = rS, result and CA: also dolphin-emu/hwtests
 * cputest/srawix.cpp, a GameCube/Wii hardware test of exactly that form. */
#include "cpu/cpu.h"
#include "frontend/decoder.h"

typedef struct {
    u32 word, xer, a, b; /* r4, r5 */
    u32 result, xer_after;
    bool undefined_result;
} IntegerVector;

#define INTEGER_XO(d, a, b, xo, oe, rc) (31u << 26 | (d) << 21 | (a) << 16 | (b) << 11 | (oe) << 10 | (xo) << 1 | (rc))
static const IntegerVector integer_corpus[] = {
    /* addeo: rD apart, rD = rA, rD = rB */
    {INTEGER_XO(3u, 4u, 5u, 138u, 1u, 0u), 0, 0x40000000u, 0x30000000u, 0x70000000u, 0, false},
    {INTEGER_XO(4u, 4u, 5u, 138u, 1u, 0u), 0, 0x70000000u, 0x30000000u, 0xa0000000u, 0xc0000000u, false},
    {INTEGER_XO(4u, 4u, 5u, 138u, 1u, 0u), 0, 0xa0000000u, 0x70000000u, 0x10000000u, 0x20000000u, false},
    {INTEGER_XO(5u, 4u, 5u, 138u, 1u, 0u), 0xe0000000u, 0x9fffffffu, 0x60000000u, 0, 0xa0000000u, false},
    /* subfeo */
    {INTEGER_XO(3u, 4u, 5u, 136u, 1u, 0u), 0, 0x30000000u, 0xc0000000u, 0x8fffffffu, 0x20000000u, false},
    {INTEGER_XO(5u, 4u, 5u, 136u, 1u, 0u), 0, 0x30000000u, 0x8fffffffu, 0x5ffffffeu, 0xe0000000u, false},
    {INTEGER_XO(3u, 4u, 5u, 136u, 1u, 0u), 0xe0000000u, 0xc0000000u, 0x40000000u, 0x80000000u, 0xc0000000u, false},
    /* divw, divwo, divwuo */
    {INTEGER_XO(3u, 4u, 5u, 491u, 0u, 0u), 0, (u32)-105, 7u, (u32)-15, 0, false},
    {INTEGER_XO(3u, 4u, 5u, 491u, 0u, 0u), 0, 105u, (u32)-7, (u32)-15, 0, false},
    {INTEGER_XO(3u, 4u, 5u, 491u, 1u, 0u), 0, 3u, (u32)-7, 0, 0, false},
    {INTEGER_XO(3u, 4u, 5u, 491u, 1u, 0u), 0, 0x80000000u, 1u, 0x80000000u, 0, false},
    {INTEGER_XO(3u, 4u, 5u, 491u, 1u, 0u), 0, 0x80000000u, ~0u, 0, 0xc0000000u, true},
    {INTEGER_XO(3u, 4u, 5u, 491u, 1u, 0u), 0, 1u, 0, 0, 0xc0000000u, true},
    {INTEGER_XO(3u, 4u, 5u, 491u, 1u, 0u), 0, 0, 0, 0, 0xc0000000u, true},
    {INTEGER_XO(3u, 4u, 5u, 459u, 0u, 0u), 0, (u32)-105, 7u, 0x24924915u, 0, false},
    {INTEGER_XO(3u, 4u, 5u, 459u, 1u, 0u), 0, 0x80000000u, ~0u, 0, 0, false},
    {INTEGER_XO(3u, 4u, 5u, 459u, 1u, 0u), 0, 1u, 0, 0, 0xc0000000u, true},
    {INTEGER_XO(3u, 4u, 5u, 459u, 1u, 0u), 0, 0, 0, 0, 0xc0000000u, true},
    /* srawi with rA = rS */
    {INTEGER_XO(4u, 4u, 0u, 824u, 0u, 0u), 0, 0xa0000000u, 0, 0xa0000000u, 0, false},
    {INTEGER_XO(4u, 4u, 28u, 824u, 0u, 0u), 0, 0xa0000000u, 0, (u32)-6, 0, false},
    {INTEGER_XO(4u, 4u, 30u, 824u, 0u, 0u), 0, 0xa0000000u, 0, (u32)-2, 0x20000000u, false},
    {INTEGER_XO(4u, 4u, 31u, 824u, 0u, 0u), 0, 0xa0000000u, 0, ~0u, 0x20000000u, false},
    /* sraw with rA = rS, and apart */
    {INTEGER_XO(4u, 4u, 5u, 792u, 0u, 0u), 0, 0xa0000000u, 0, 0xa0000000u, 0, false},
    {INTEGER_XO(4u, 4u, 5u, 792u, 0u, 0u), 0, 0xa0000000u, 28u, (u32)-6, 0, false},
    {INTEGER_XO(4u, 3u, 5u, 792u, 0u, 0u), 0, 0xa0000000u, 30u, (u32)-2, 0x20000000u, false},
    {INTEGER_XO(4u, 4u, 5u, 792u, 0u, 0u), 0, 0xa0000000u, 32u, ~0u, 0x20000000u, false},
    {INTEGER_XO(4u, 4u, 5u, 792u, 0u, 0u), 0, 0xa0000000u, 63u, ~0u, 0x20000000u, false},
    {INTEGER_XO(4u, 4u, 5u, 792u, 0u, 0u), 0, 0xa0000000u, 64u, 0xa0000000u, 0, false},
};
enum { INTEGER_CORPUS_SIZE = sizeof(integer_corpus) / sizeof(*integer_corpus) };

/* Operands at which a carry, an overflow or a shift changes its nature. */
static const u32 integer_edges[] = {0, 1, 2, 28, 31, 32, 33, 63, 64, 0x7ffffffeu, 0x7fffffffu, 0x80000000u,
                                    0x80000001u, 0xa0000000u, 0xfffffffeu, 0xffffffffu};
enum { INTEGER_EDGE_COUNT = sizeof(integer_edges) / sizeof(*integer_edges),
       INTEGER_EDGE_ROUNDS = INTEGER_EDGE_COUNT * INTEGER_EDGE_COUNT * 4 };
static inline void integer_edge_operands(CPUState* s, unsigned round) {
    s->gpr[4] = integer_edges[round % INTEGER_EDGE_COUNT];
    s->gpr[5] = integer_edges[round / INTEGER_EDGE_COUNT % INTEGER_EDGE_COUNT];
    const unsigned flags = round / (INTEGER_EDGE_COUNT * INTEGER_EDGE_COUNT);
    s->xer = (flags & 1u) << 29 | (flags & 2u) << 30; /* CA, SO */
}

static inline u32 integer_target(const PPCInst* in) {
    switch (in->op) {
    case PPC_OP_AND: case PPC_OP_ANDC: case PPC_OP_OR: case PPC_OP_ORC: case PPC_OP_XOR: case PPC_OP_NAND:
    case PPC_OP_NOR: case PPC_OP_EQV: case PPC_OP_CNTLZW: case PPC_OP_EXTSB: case PPC_OP_EXTSH:
    case PPC_OP_SLW: case PPC_OP_SRW: case PPC_OP_SRAW: case PPC_OP_SRAWI:
        return in->rA;
    default:
        return in->rD;
    }
}

/* False for an instruction outside this family; nothing has changed then. */
static bool integer_reference(CPUState* s, const PPCInst* in) {
    enum { XER_SO = 0x80000000u, OV = 0x40000000u, CA = 0x20000000u };
    const u32 a = s->gpr[in->rA], b = s->gpr[in->rB], source = s->gpr[in->rS];
    const u32 immediate = (u32)(s32)in->simm, carry = (s->xer & CA) != 0;
    const u32 count = in->op == PPC_OP_SRAWI ? in->sh : b & 63u;
    const bool negative = (a >> 31) != 0;
    u32 left = a, right = 0, extra = 0, result = 0;
    bool sum = true, sets_carry = true, carries = false, overflows = false;
    switch (in->op) {
    case PPC_OP_ADDIC: case PPC_OP_ADDIC_DOT: right = immediate; break;
    case PPC_OP_SUBFIC: left = ~a; right = immediate; extra = 1; break;
    case PPC_OP_ADD: case PPC_OP_ADDO: right = b; sets_carry = false; break;
    case PPC_OP_ADDC: case PPC_OP_ADDCO: right = b; break;
    case PPC_OP_ADDE: case PPC_OP_ADDEO: right = b; extra = carry; break;
    case PPC_OP_ADDME: case PPC_OP_ADDMEO: right = ~0u; extra = carry; break;
    case PPC_OP_ADDZE: case PPC_OP_ADDZEO: extra = carry; break;
    case PPC_OP_SUBF: case PPC_OP_SUBFO: left = ~a; right = b; extra = 1; sets_carry = false; break;
    case PPC_OP_SUBFC: case PPC_OP_SUBFCO: left = ~a; right = b; extra = 1; break;
    case PPC_OP_SUBFE: case PPC_OP_SUBFEO: left = ~a; right = b; extra = carry; break;
    case PPC_OP_SUBFME: case PPC_OP_SUBFMEO: left = ~a; right = ~0u; extra = carry; break;
    case PPC_OP_SUBFZE: case PPC_OP_SUBFZEO: left = ~a; extra = carry; break;
    case PPC_OP_NEG: case PPC_OP_NEGO: left = ~a; extra = 1; sets_carry = false; break;
    default: sum = sets_carry = false;
    }
    if (sum) {
        result = left + right + extra;
        carries = ((u64)left + right + extra) >> 32 != 0;
        overflows = (s64)(s32)left + (s32)right + (s64)extra != (s64)(s32)result;
    } else switch (in->op) {
    case PPC_OP_MULLW: case PPC_OP_MULLWO: {
        const s64 product = (s64)(s32)a * (s32)b;
        result = (u32)product;
        overflows = product != (s64)(s32)result;
        break;
    }
    case PPC_OP_MULHW: result = (u32)((u64)((s64)(s32)a * (s32)b) >> 32); break;
    case PPC_OP_MULHWU: result = (u32)((u64)a * b >> 32); break;
    case PPC_OP_DIVW: case PPC_OP_DIVWO:
        overflows = !b || (a == 0x80000000u && b == ~0u);
        result = overflows ? (negative ? ~0u : 0u) : (u32)((s64)(s32)a / (s32)b);
        break;
    case PPC_OP_DIVWU: case PPC_OP_DIVWUO:
        overflows = !b;
        result = overflows ? 0u : a / b;
        break;
    case PPC_OP_AND: result = source & b; break;
    case PPC_OP_ANDC: result = source & ~b; break;
    case PPC_OP_OR: result = source | b; break;
    case PPC_OP_ORC: result = source | ~b; break;
    case PPC_OP_XOR: result = source ^ b; break;
    case PPC_OP_NAND: result = ~(source & b); break;
    case PPC_OP_NOR: result = ~(source | b); break;
    case PPC_OP_EQV: result = ~(source ^ b); break;
    case PPC_OP_CNTLZW:
        while (result < 32u && !(source & 0x80000000u >> result))
            ++result;
        break;
    case PPC_OP_EXTSB: result = (source & 0xffu) | (source & 0x80u ? 0xffffff00u : 0u); break;
    case PPC_OP_EXTSH: result = (source & 0xffffu) | (source & 0x8000u ? 0xffff0000u : 0u); break;
    case PPC_OP_SLW: result = count < 32u ? source << count : 0u; break;
    case PPC_OP_SRW: result = count < 32u ? source >> count : 0u; break;
    case PPC_OP_SRAW: case PPC_OP_SRAWI: {
        const u32 fill = source >> 31 ? ~0u : 0u;
        sets_carry = true;
        carries = fill && (count < 32u ? (source & ((1u << count) - 1u)) != 0 : true);
        result = count == 0 ? source : count < 32u ? source >> count | fill << (32u - count) : fill;
        break;
    }
    default: return false;
    }
    s->gpr[integer_target(in)] = result;
    if (sets_carry)
        s->xer = (s->xer & ~(u32)CA) | (carries ? CA : 0u);
    if (in->oe)
        s->xer = (s->xer & ~(u32)OV) | (overflows ? OV | XER_SO : 0u);
    if (in->rc)
        s->cr = (s->cr & 0x0fffffffu) | (result >> 31 ? 0x80000000u : result ? 0x40000000u : 0x20000000u) |
                (s->xer & XER_SO) >> 3;
    s->pc = in->address + 4u;
    return true;
}

static inline bool integer_same(const CPUState* a, const CPUState* b) {
    return !memcmp(a->gpr, b->gpr, sizeof(a->gpr)) && a->xer == b->xer && a->cr == b->cr;
}

static inline bool integer_vector_holds(const IntegerVector* v, const PPCInst* in, const CPUState* after) {
    return after->xer == v->xer_after && (v->undefined_result || after->gpr[integer_target(in)] == v->result);
}

#endif
