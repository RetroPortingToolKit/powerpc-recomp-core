/* SPDX-License-Identifier: GPL-3.0-or-later
 * Shared Gekko/Broadway interpreter semantics, moved from gc-wii-core
 * src/interpreter.c at d7279b94b0a905cc5fa99ece4779d7303e631741.
 *
 * Include once after the consumer's CPUState, decoder, instruction-cycle and
 * architectural helper declarations. No CPU-state cast or layout aliasing.
 * The consumer supplies observed memory access, cache invalidation, dcbz and
 * FP-unavailable adapters. This file owns instruction semantics only; miss
 * accounting, capture, dispatch and device scheduling remain with the caller.
 * With DR_INTERPRETER_EXACT_FLOAT, and a dr_cpu built with DOLRECOMP_EXACT_FUSED,
 * registers, memory and compares are those of code from function-native-rpx. The
 * double and the paired operations are ppc_fadd and ppc_fadds and their like, in
 * each lane: NaN operands, 25 bits of frC and the non-IEEE mode as in the scalar
 * single operations. An exception that the guest enabled with FPSCR[VE] or [ZE]
 * keeps the result out of frD, of both lanes if either has one; no trap is taken.
 * The status bits of FPSCR (FX to VXVC, FR, FI, FPRF, VXSOFT to VXCVI) stay
 * different: only the interpreter sets them, so CR1 of a record form and what
 * mffs and mcrfs read of them differ as well.
 */
#ifndef POWERPC_RECOMP_INTERPRETER_INC
#define POWERPC_RECOMP_INTERPRETER_INC
#include <math.h>
#include <string.h>
#define XER_CA 0x20000000u
#define XER_BC 0x0000007Fu
#define MSR_FP 0x00002000u
#ifndef DR_INTERPRETER_CHARGE
#define DR_INTERPRETER_CHARGE(cpu,count) ((cpu)->cycles+=(count))
#endif
#ifndef DR_INTERPRETER_READ8
#define DR_INTERPRETER_READ8(cpu,ea,cia) mem_read8(cpu,ea,cia)
#endif
#ifndef DR_INTERPRETER_WRITE8
#define DR_INTERPRETER_WRITE8(cpu,ea,value,cia) mem_write8(cpu,ea,value,cia)
#endif
#ifndef DR_INTERPRETER_READ16
#define DR_INTERPRETER_READ16(cpu,ea,cia) mem_read16(cpu,ea,cia)
#endif
#ifndef DR_INTERPRETER_WRITE16
#define DR_INTERPRETER_WRITE16(cpu,ea,value,cia) mem_write16(cpu,ea,value,cia)
#endif
#ifndef DR_INTERPRETER_READ32
#define DR_INTERPRETER_READ32(cpu,ea,cia) mem_read32(cpu,ea,cia)
#endif
#ifndef DR_INTERPRETER_WRITE32
#define DR_INTERPRETER_WRITE32(cpu,ea,value,cia) mem_write32(cpu,ea,value,cia)
#endif
#ifndef DR_INTERPRETER_READ64
#define DR_INTERPRETER_READ64(cpu,ea,cia) mem_read64(cpu,ea,cia)
#endif
#ifndef DR_INTERPRETER_WRITE64
#define DR_INTERPRETER_WRITE64(cpu,ea,value,cia) mem_write64(cpu,ea,value,cia)
#endif
/* lwarx and stwcx. A host that runs guest cores on several of its threads has
 * its own: the first returns the word, the second whether it was stored. Both or
 * neither: a reservation of one kind is worth nothing to a store of the other. */
#if defined(DR_INTERPRETER_LOAD_RESERVED) != defined(DR_INTERPRETER_STORE_CONDITIONAL)
#error "Define both of DR_INTERPRETER_LOAD_RESERVED and DR_INTERPRETER_STORE_CONDITIONAL, or neither."
#endif
#ifndef DR_INTERPRETER_LOAD_RESERVED
#define DR_INTERPRETER_LOAD_RESERVED(cpu,ea,cia) dr_interpreter_load_reserved(cpu,ea,cia)
#define DR_INTERPRETER_STORE_CONDITIONAL(cpu,ea,value,cia) dr_interpreter_store_conditional(cpu,ea,value,cia)
static u32 dr_interpreter_load_reserved(CPUState* cpu, u32 ea, u32 cia) {
    const u32 value = DR_INTERPRETER_READ32(cpu, ea, cia);
    cpu->reserve_addr = ea; cpu->reserve_valid = true;
    return value;
}
static int dr_interpreter_store_conditional(CPUState* cpu, u32 ea, u32 value, u32 cia) {
    const int held = cpu->reserve_valid;
    cpu->reserve_valid = false;
    if (held) DR_INTERPRETER_WRITE32(cpu, ea, value, cia);
    return held;
}
#endif
#ifndef DR_INTERPRETER_ICBI
#define DR_INTERPRETER_ICBI(cpu,ea) ppc_icbi(cpu,ea)
#endif
#ifndef DR_INTERPRETER_DCBZ
#define DR_INTERPRETER_DCBZ(cpu,ea,cia) ppc_dcbz(cpu,ea,cia)
#endif
#ifndef DR_INTERPRETER_FP_UNAVAILABLE
#define DR_INTERPRETER_FP_UNAVAILABLE(cpu,cia) ppc_fp_unavailable(cpu,cia)
#endif
static u16 dr_interpreter_bswap16(u16 value) {
    return (u16)((value << 8) | (value >> 8));
}

static u32 dr_interpreter_bswap32(u32 value) {
    return (value << 24) | ((value << 8) & 0x00ff0000u) |
           ((value >> 8) & 0x0000ff00u) | (value >> 24);
}

static u32 mask32(u8 mb, u8 me) {
    u32 mask = 0;
    u8 bit = mb;
    for (;;) {
        mask |= 0x80000000u >> bit;
        if (bit == me)
            return mask;
        bit = (u8)((bit + 1u) & 31u);
    }
}

static u32 rotl32(u32 value, u32 sh) {
    sh &= 31u;
    return sh ? (value << sh) | (value >> (32u - sh)) : value;
}

static void set_cr_field(CPUState* cpu, u8 field, u32 bits) {
    u32 shift = 4u * (7u - field);
    cpu->cr = (cpu->cr & ~(0xFu << shift)) | ((bits & 0xFu) << shift);
}

static void compare_s32(CPUState* cpu, u8 field, s32 a, s32 b) {
    u32 bits = a < b ? 8u : a > b ? 4u : 2u;
    set_cr_field(cpu, field, bits | ((cpu->xer >> 31) & 1u));
}

static void compare_u32(CPUState* cpu, u8 field, u32 a, u32 b) {
    u32 bits = a < b ? 8u : a > b ? 4u : 2u;
    set_cr_field(cpu, field, bits | ((cpu->xer >> 31) & 1u));
}

static void compare_f64(CPUState* cpu, u8 field, f64 a, f64 b) {
    u32 bits = a < b ? 8u : a > b ? 4u : a == b ? 2u : 1u;
    set_cr_field(cpu, field, bits);
}

static void set_cr0(CPUState* cpu, u32 value) {
    compare_s32(cpu, 0, (s32)value, 0);
}

static void set_cr1(CPUState* cpu) {
    cpu->cr = (cpu->cr & 0xF0FFFFFFu) | ((cpu->fpscr >> 4) & 0x0F000000u);
}

static void set_ca(CPUState* cpu, int carry) {
    cpu->xer = (cpu->xer & ~XER_CA) | (carry ? XER_CA : 0u);
}

static u32 add_ca(CPUState* cpu, u32 a, u32 b, u32 carry) {
    u64 result = (u64)a + (u64)b + carry;
    set_ca(cpu, (u32)(result >> 32));
    return (u32)result;
}

static u32 dform_ea(CPUState* cpu, const PPCInst* in, int update) {
    return (!update && in->rA == 0 ? 0u : cpu->gpr[in->rA]) +
           (u32)(s32)in->simm;
}

static u32 xform_ea(CPUState* cpu, const PPCInst* in, int update) {
    return (!update && in->rA == 0 ? 0u : cpu->gpr[in->rA]) +
           cpu->gpr[in->rB];
}

static f32 bits_f32(u32 bits) {
    f32 result;
    memcpy(&result, &bits, sizeof result);
    return result;
}

static u32 f32_bits(f32 value) {
    u32 result;
    memcpy(&result, &value, sizeof result);
    return result;
}

static f64 bits_f64(u64 bits) {
    f64 result;
    memcpy(&result, &bits, sizeof result);
    return result;
}

static u64 dr_interpreter_f64_bits(f64 value) {
    u64 result;
    memcpy(&result, &value, sizeof result);
    return result;
}

static int is_fp_op(PPCOpcode op) {
    return (op >= PPC_OP_LFS && op <= PPC_OP_PS_SEL) ||
           op == PPC_OP_STFIWX;
}

static int branch_condition(CPUState* cpu, u8 bo, u8 bi) {
    int ctr_ok = 1;
    int cr_ok = 1;
    if (!(bo & 0x04u)) {
        cpu->ctr--;
        ctr_ok = ((cpu->ctr != 0u) ? 1 : 0) ^ ((bo >> 1) & 1u);
    }
    if (!(bo & 0x10u)) {
        int cr_bit = (cpu->cr & (0x80000000u >> bi)) != 0;
        cr_ok = cr_bit == (int)((bo >> 3) & 1u);
    }
    return ctr_ok && cr_ok;
}

static void load_integer(CPUState* cpu, const PPCInst* in, u32 width,
                         int sign_extend, int indexed, int update) {
    u32 ea = indexed ? xform_ea(cpu, in, update) : dform_ea(cpu, in, update);
    u32 value;
    if (width == 32) value = DR_INTERPRETER_READ32(cpu, ea, in->address);
    else if (width == 16) value = DR_INTERPRETER_READ16(cpu, ea, in->address);
    else value = DR_INTERPRETER_READ8(cpu, ea, in->address);
    if (sign_extend)
        value = width == 16 ? (u32)(s32)(s16)value : (u32)(s32)(s8)value;
    cpu->gpr[in->rD] = value;
    if (update) cpu->gpr[in->rA] = ea;
}

static void store_integer(CPUState* cpu, const PPCInst* in, u32 width,
                          int indexed, int update) {
    u32 ea = indexed ? xform_ea(cpu, in, update) : dform_ea(cpu, in, update);
    u32 value = cpu->gpr[in->rS];
    if (width == 32) DR_INTERPRETER_WRITE32(cpu, ea, value, in->address);
    else if (width == 16) DR_INTERPRETER_WRITE16(cpu, ea, (u16)value, in->address);
    else DR_INTERPRETER_WRITE8(cpu, ea, (u8)value, in->address);
    if (update) cpu->gpr[in->rA] = ea;
}

static void load_float(CPUState* cpu, const PPCInst* in, int single,
                       int indexed, int update) {
    u32 ea = indexed ? xform_ea(cpu, in, update) : dform_ea(cpu, in, update);
    if (single) {
        f64 value = (f64)bits_f32(DR_INTERPRETER_READ32(cpu, ea, in->address));
        cpu->fpr[in->rD] = value;
        cpu->ps1[in->rD] = value;
    } else {
        cpu->fpr[in->rD] = bits_f64(DR_INTERPRETER_READ64(cpu, ea, in->address));
    }
    if (update) cpu->gpr[in->rA] = ea;
}

static void store_float(CPUState* cpu, const PPCInst* in, int single,
                        int indexed, int update) {
    u32 ea = indexed ? xform_ea(cpu, in, update) : dform_ea(cpu, in, update);
    if (single)
        DR_INTERPRETER_WRITE32(cpu, ea, f32_bits((f32)cpu->fpr[in->rS]), in->address);
    else
        DR_INTERPRETER_WRITE64(cpu, ea, dr_interpreter_f64_bits(cpu->fpr[in->rS]), in->address);
    if (update) cpu->gpr[in->rA] = ea;
}

static int execute_integer(CPUState* cpu, const PPCInst* in) {
    u32 a, b, r, ea;
    u64 wide;
    s64 swide;
    int overflow = 0;
    switch (in->op) {
    case PPC_OP_MULLI:
        cpu->gpr[in->rD] = (u32)((s64)(s32)cpu->gpr[in->rA] * in->simm);
        break;
    case PPC_OP_SUBFIC:
        cpu->gpr[in->rD] = add_ca(cpu, ~cpu->gpr[in->rA],
                                  (u32)(s32)in->simm, 1u);
        break;
    case PPC_OP_ADDI:
        cpu->gpr[in->rD] = (in->rA ? cpu->gpr[in->rA] : 0u) +
                           (u32)(s32)in->simm;
        break;
    case PPC_OP_ADDIS:
        cpu->gpr[in->rD] = (in->rA ? cpu->gpr[in->rA] : 0u) +
                           ((u32)(s32)in->simm << 16);
        break;
    case PPC_OP_ADDIC:
    case PPC_OP_ADDIC_DOT:
        cpu->gpr[in->rD] = add_ca(cpu, cpu->gpr[in->rA],
                                  (u32)(s32)in->simm, 0);
        break;
    case PPC_OP_CMPI:
        compare_s32(cpu, in->crfD, (s32)cpu->gpr[in->rA], in->simm);
        break;
    case PPC_OP_CMPLI:
        compare_u32(cpu, in->crfD, cpu->gpr[in->rA], in->uimm);
        break;
    case PPC_OP_CMP:
        compare_s32(cpu, in->crfD, (s32)cpu->gpr[in->rA],
                    (s32)cpu->gpr[in->rB]);
        break;
    case PPC_OP_CMPL:
        compare_u32(cpu, in->crfD, cpu->gpr[in->rA], cpu->gpr[in->rB]);
        break;
    case PPC_OP_ORI: cpu->gpr[in->rA] = cpu->gpr[in->rS] | in->uimm; break;
    case PPC_OP_ORIS: cpu->gpr[in->rA] = cpu->gpr[in->rS] | ((u32)in->uimm << 16); break;
    case PPC_OP_XORI: cpu->gpr[in->rA] = cpu->gpr[in->rS] ^ in->uimm; break;
    case PPC_OP_XORIS: cpu->gpr[in->rA] = cpu->gpr[in->rS] ^ ((u32)in->uimm << 16); break;
    case PPC_OP_ANDI: cpu->gpr[in->rA] = cpu->gpr[in->rS] & in->uimm; break;
    case PPC_OP_ANDIS: cpu->gpr[in->rA] = cpu->gpr[in->rS] & ((u32)in->uimm << 16); break;

    case PPC_OP_ADD: case PPC_OP_ADDO:
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB]; r = a + b;
        cpu->gpr[in->rD] = r; overflow = ppc_add_overflowed(a, b, r); break;
    case PPC_OP_ADDC: case PPC_OP_ADDCO:
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB];
        r = add_ca(cpu, a, b, 0); cpu->gpr[in->rD] = r;
        overflow = ppc_add_overflowed(a, b, r); break;
    case PPC_OP_ADDE: case PPC_OP_ADDEO: {
        u32 carry = (cpu->xer & XER_CA) != 0;
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB];
        wide = (u64)a + b + carry; r = (u32)wide;
        set_ca(cpu, (u32)(wide >> 32)); cpu->gpr[in->rD] = r;
        overflow = ppc_add_overflowed(a, b, r); break;
    }
    case PPC_OP_ADDME: case PPC_OP_ADDMEO: {
        u32 carry = (cpu->xer & XER_CA) != 0;
        a = cpu->gpr[in->rA]; r = add_ca(cpu, a, 0xFFFFFFFFu, carry);
        cpu->gpr[in->rD] = r; overflow = ppc_add_overflowed(a, 0xFFFFFFFFu + carry, r); break;
    }
    case PPC_OP_ADDZE: case PPC_OP_ADDZEO: {
        u32 carry = (cpu->xer & XER_CA) != 0;
        a = cpu->gpr[in->rA]; r = add_ca(cpu, a, 0, carry);
        cpu->gpr[in->rD] = r; overflow = ppc_add_overflowed(a, carry, r); break;
    }
    case PPC_OP_SUBF: case PPC_OP_SUBFO:
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB]; r = b - a;
        cpu->gpr[in->rD] = r; overflow = ppc_add_overflowed(~a, b, r); break;
    case PPC_OP_SUBFC: case PPC_OP_SUBFCO:
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB];
        r = add_ca(cpu, ~a, b, 1); cpu->gpr[in->rD] = r;
        overflow = ppc_add_overflowed(~a, b, r); break;
    case PPC_OP_SUBFE: case PPC_OP_SUBFEO: {
        u32 carry = (cpu->xer & XER_CA) != 0;
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB];
        r = add_ca(cpu, ~a, b, carry); cpu->gpr[in->rD] = r;
        overflow = ppc_add_overflowed(~a, b, r); break;
    }
    case PPC_OP_SUBFME: case PPC_OP_SUBFMEO: {
        u32 carry = (cpu->xer & XER_CA) != 0;
        a = cpu->gpr[in->rA]; r = add_ca(cpu, ~a, 0xFFFFFFFFu, carry);
        cpu->gpr[in->rD] = r; overflow = ppc_add_overflowed(~a, 0xFFFFFFFFu + carry, r); break;
    }
    case PPC_OP_SUBFZE: case PPC_OP_SUBFZEO: {
        u32 carry = (cpu->xer & XER_CA) != 0;
        a = cpu->gpr[in->rA]; r = add_ca(cpu, ~a, 0, carry);
        cpu->gpr[in->rD] = r; overflow = ppc_add_overflowed(~a, carry, r); break;
    }
    case PPC_OP_NEG: case PPC_OP_NEGO:
        a = cpu->gpr[in->rA]; cpu->gpr[in->rD] = 0u - a;
        overflow = a == 0x80000000u; break;
    case PPC_OP_MULLW: case PPC_OP_MULLWO:
        swide = (s64)(s32)cpu->gpr[in->rA] * (s64)(s32)cpu->gpr[in->rB];
        cpu->gpr[in->rD] = (u32)swide;
        overflow = swide != (s64)(s32)(u32)swide; break;
    case PPC_OP_MULHW:
        swide = (s64)(s32)cpu->gpr[in->rA] * (s64)(s32)cpu->gpr[in->rB];
        cpu->gpr[in->rD] = (u32)((u64)swide >> 32); break;
    case PPC_OP_MULHWU:
        wide = (u64)cpu->gpr[in->rA] * cpu->gpr[in->rB];
        cpu->gpr[in->rD] = (u32)(wide >> 32); break;
    case PPC_OP_DIVW: case PPC_OP_DIVWO:
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB];
        overflow = b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu);
        /* Undefined in the manuals. The value is what hardware leaves, per
         * Dolphin 2ca1ac337040, and what both emitters produce. */
        cpu->gpr[in->rD] = overflow ? ((a >> 31) ? 0xFFFFFFFFu : 0u) : (u32)((s32)a / (s32)b); break;
    case PPC_OP_DIVWU: case PPC_OP_DIVWUO:
        a = cpu->gpr[in->rA]; b = cpu->gpr[in->rB]; overflow = b == 0;
        cpu->gpr[in->rD] = b ? a / b : 0u; break;

    case PPC_OP_AND: cpu->gpr[in->rA] = cpu->gpr[in->rS] & cpu->gpr[in->rB]; break;
    case PPC_OP_ANDC: cpu->gpr[in->rA] = cpu->gpr[in->rS] & ~cpu->gpr[in->rB]; break;
    case PPC_OP_OR: cpu->gpr[in->rA] = cpu->gpr[in->rS] | cpu->gpr[in->rB]; break;
    case PPC_OP_ORC: cpu->gpr[in->rA] = cpu->gpr[in->rS] | ~cpu->gpr[in->rB]; break;
    case PPC_OP_XOR: cpu->gpr[in->rA] = cpu->gpr[in->rS] ^ cpu->gpr[in->rB]; break;
    case PPC_OP_NAND: cpu->gpr[in->rA] = ~(cpu->gpr[in->rS] & cpu->gpr[in->rB]); break;
    case PPC_OP_NOR: cpu->gpr[in->rA] = ~(cpu->gpr[in->rS] | cpu->gpr[in->rB]); break;
    case PPC_OP_EQV: cpu->gpr[in->rA] = ~(cpu->gpr[in->rS] ^ cpu->gpr[in->rB]); break;
    case PPC_OP_CNTLZW:
#if defined(__GNUC__) || defined(__clang__)
        cpu->gpr[in->rA] = cpu->gpr[in->rS] ? (u32)__builtin_clz(cpu->gpr[in->rS]) : 32u;
#else
        r = cpu->gpr[in->rS]; a = 0; while (a < 32 && !(r & (0x80000000u >> a))) a++;
        cpu->gpr[in->rA] = a;
#endif
        break;
    case PPC_OP_EXTSB: cpu->gpr[in->rA] = (u32)(s32)(s8)cpu->gpr[in->rS]; break;
    case PPC_OP_EXTSH: cpu->gpr[in->rA] = (u32)(s32)(s16)cpu->gpr[in->rS]; break;
    case PPC_OP_SLW:
        b = cpu->gpr[in->rB] & 0x3Fu;
        cpu->gpr[in->rA] = b & 0x20u ? 0u : cpu->gpr[in->rS] << b; break;
    case PPC_OP_SRW:
        b = cpu->gpr[in->rB] & 0x3Fu;
        cpu->gpr[in->rA] = b & 0x20u ? 0u : cpu->gpr[in->rS] >> b; break;
    case PPC_OP_SRAW:
    case PPC_OP_SRAWI: {
        b = in->op == PPC_OP_SRAWI ? in->sh : (cpu->gpr[in->rB] & 0x3Fu);
        s32 value = (s32)cpu->gpr[in->rS];
        if (b & 0x20u) {
            cpu->gpr[in->rA] = value < 0 ? 0xFFFFFFFFu : 0u;
            set_ca(cpu, value < 0);
        } else {
            cpu->gpr[in->rA] = (u32)(value >> b);
            /* rA may be rS. */
            u32 lost = b ? (u32)value & ((1u << b) - 1u) : 0u;
            set_ca(cpu, value < 0 && lost != 0);
        }
        break;
    }
    case PPC_OP_RLWINM:
        cpu->gpr[in->rA] = rotl32(cpu->gpr[in->rS], in->sh) & mask32(in->mb, in->me); break;
    case PPC_OP_RLWNM:
        cpu->gpr[in->rA] = rotl32(cpu->gpr[in->rS], cpu->gpr[in->rB]) & mask32(in->mb, in->me); break;
    case PPC_OP_RLWIMI: {
        u32 mask = mask32(in->mb, in->me);
        cpu->gpr[in->rA] = (cpu->gpr[in->rA] & ~mask) |
                           (rotl32(cpu->gpr[in->rS], in->sh) & mask);
        break;
    }

    case PPC_OP_LWZ: load_integer(cpu, in, 32, 0, 0, 0); break;
    case PPC_OP_LWZU: load_integer(cpu, in, 32, 0, 0, 1); break;
    case PPC_OP_LBZ: load_integer(cpu, in, 8, 0, 0, 0); break;
    case PPC_OP_LBZU: load_integer(cpu, in, 8, 0, 0, 1); break;
    case PPC_OP_LHZ: load_integer(cpu, in, 16, 0, 0, 0); break;
    case PPC_OP_LHZU: load_integer(cpu, in, 16, 0, 0, 1); break;
    case PPC_OP_LHA: load_integer(cpu, in, 16, 1, 0, 0); break;
    case PPC_OP_LHAU: load_integer(cpu, in, 16, 1, 0, 1); break;
    case PPC_OP_LWZX: load_integer(cpu, in, 32, 0, 1, 0); break;
    case PPC_OP_LWZUX: load_integer(cpu, in, 32, 0, 1, 1); break;
    case PPC_OP_LBZX: load_integer(cpu, in, 8, 0, 1, 0); break;
    case PPC_OP_LBZUX: load_integer(cpu, in, 8, 0, 1, 1); break;
    case PPC_OP_LHZX: load_integer(cpu, in, 16, 0, 1, 0); break;
    case PPC_OP_LHZUX: load_integer(cpu, in, 16, 0, 1, 1); break;
    case PPC_OP_LHAX: load_integer(cpu, in, 16, 1, 1, 0); break;
    case PPC_OP_LHAUX: load_integer(cpu, in, 16, 1, 1, 1); break;
    case PPC_OP_STW: store_integer(cpu, in, 32, 0, 0); break;
    case PPC_OP_STWU: store_integer(cpu, in, 32, 0, 1); break;
    case PPC_OP_STB: store_integer(cpu, in, 8, 0, 0); break;
    case PPC_OP_STBU: store_integer(cpu, in, 8, 0, 1); break;
    case PPC_OP_STH: store_integer(cpu, in, 16, 0, 0); break;
    case PPC_OP_STHU: store_integer(cpu, in, 16, 0, 1); break;
    case PPC_OP_STWX: store_integer(cpu, in, 32, 1, 0); break;
    case PPC_OP_STWUX: store_integer(cpu, in, 32, 1, 1); break;
    case PPC_OP_STBX: store_integer(cpu, in, 8, 1, 0); break;
    case PPC_OP_STBUX: store_integer(cpu, in, 8, 1, 1); break;
    case PPC_OP_STHX: store_integer(cpu, in, 16, 1, 0); break;
    case PPC_OP_STHUX: store_integer(cpu, in, 16, 1, 1); break;
    case PPC_OP_LWBRX:
        cpu->gpr[in->rD] = dr_interpreter_bswap32(DR_INTERPRETER_READ32(cpu, xform_ea(cpu, in, 0), in->address)); break;
    case PPC_OP_LHBRX:
        cpu->gpr[in->rD] = dr_interpreter_bswap16(DR_INTERPRETER_READ16(cpu, xform_ea(cpu, in, 0), in->address)); break;
    case PPC_OP_STWBRX:
        DR_INTERPRETER_WRITE32(cpu, xform_ea(cpu, in, 0), dr_interpreter_bswap32(cpu->gpr[in->rS]), in->address); break;
    case PPC_OP_STHBRX:
        DR_INTERPRETER_WRITE16(cpu, xform_ea(cpu, in, 0), dr_interpreter_bswap16((u16)cpu->gpr[in->rS]), in->address); break;

    case PPC_OP_LMW:
        ea = dform_ea(cpu, in, 0);
        for (u32 reg = in->rD; reg < 32; reg++, ea += 4)
            cpu->gpr[reg] = DR_INTERPRETER_READ32(cpu, ea, in->address);
        break;
    case PPC_OP_STMW:
        ea = dform_ea(cpu, in, 0);
        for (u32 reg = in->rS; reg < 32; reg++, ea += 4)
            DR_INTERPRETER_WRITE32(cpu, ea, cpu->gpr[reg], in->address);
        break;
    case PPC_OP_LSWI: case PPC_OP_LSWX: {
        u32 count = in->op == PPC_OP_LSWI ? (in->nb ? in->nb : 32u) : (cpu->xer & XER_BC);
        ea = in->op == PPC_OP_LSWI ? (in->rA ? cpu->gpr[in->rA] : 0u) : xform_ea(cpu, in, 0);
        for (u32 n = 0; n < count; n++) {
            u32 reg = (in->rD + n / 4u) & 31u;
            if ((n & 3u) == 0) cpu->gpr[reg] = 0;
            cpu->gpr[reg] |= (u32)DR_INTERPRETER_READ8(cpu, ea + n, in->address) << (24u - 8u * (n & 3u));
        }
        break;
    }
    case PPC_OP_STSWI: case PPC_OP_STSWX: {
        u32 count = in->op == PPC_OP_STSWI ? (in->nb ? in->nb : 32u) : (cpu->xer & XER_BC);
        ea = in->op == PPC_OP_STSWI ? (in->rA ? cpu->gpr[in->rA] : 0u) : xform_ea(cpu, in, 0);
        for (u32 n = 0; n < count; n++) {
            u32 reg = (in->rS + n / 4u) & 31u;
            DR_INTERPRETER_WRITE8(cpu, ea + n, (u8)(cpu->gpr[reg] >> (24u - 8u * (n & 3u))), in->address);
        }
        break;
    }
    case PPC_OP_LWARX:
        ea = xform_ea(cpu, in, 0); cpu->gpr[in->rD] = DR_INTERPRETER_LOAD_RESERVED(cpu, ea, in->address); break;
    case PPC_OP_STWCX: {
        ea = xform_ea(cpu, in, 0); const int success = DR_INTERPRETER_STORE_CONDITIONAL(cpu, ea, cpu->gpr[in->rS], in->address);
        cpu->cr = (cpu->cr & 0x0FFFFFFFu) | ((success ? 2u : 0u) << 28) |
                  ((cpu->xer >> 3) & 0x10000000u);
        break;
    }

    case PPC_OP_DCBZ:
        DR_INTERPRETER_DCBZ(cpu, xform_ea(cpu, in, 0), in->address);
        break;
    case PPC_OP_DCBZ_L:
        ppc_dcbz_l(cpu, xform_ea(cpu, in, 0), in->address); break;
    case PPC_OP_ICBI:
        DR_INTERPRETER_ICBI(cpu, xform_ea(cpu, in, 0));
        break;
    case PPC_OP_DCBST: case PPC_OP_DCBF: case PPC_OP_DCBTST: case PPC_OP_DCBT:
    case PPC_OP_DCBI:
        break;

    case PPC_OP_B:
        if (in->lk) cpu->lr = in->address + 4u;
        cpu->pc = in->branch_target; return 2;
    case PPC_OP_BC:
        if (in->lk) cpu->lr = in->address + 4u;
        if (branch_condition(cpu, in->bo, in->bi)) {
            cpu->pc = in->branch_target; return 2;
        }
        break;
    case PPC_OP_BCLR: {
        u32 target = cpu->lr & ~3u;
        if (in->lk) cpu->lr = in->address + 4u;
        if (branch_condition(cpu, in->bo, in->bi)) {
            cpu->pc = target; return 2;
        }
        break;
    }
    case PPC_OP_BCCTR: {
        u32 target = cpu->ctr & ~3u;
        if (in->lk) cpu->lr = in->address + 4u;
        if (branch_condition(cpu, in->bo, in->bi)) {
            cpu->pc = target; return 2;
        }
        break;
    }
    case PPC_OP_TWI:
        if (ppc_trap_condition(in->to, cpu->gpr[in->rA], (u32)(s32)in->simm))
            ppc_program_exception(cpu, PPC_PROGRAM_TRAP, in->address);
        break;
    case PPC_OP_TW:
        if (ppc_trap_condition(in->to, cpu->gpr[in->rA], cpu->gpr[in->rB]))
            ppc_program_exception(cpu, PPC_PROGRAM_TRAP, in->address);
        break;
    case PPC_OP_SC: ppc_system_call_exception(cpu, in->address); return 2;
    case PPC_OP_RFI: ppc_rfi(cpu, in->address); return 2;

    case PPC_OP_CRAND: case PPC_OP_CRANDC: case PPC_OP_CREQV:
    case PPC_OP_CRNAND: case PPC_OP_CRNOR: case PPC_OP_CROR:
    case PPC_OP_CRORC: case PPC_OP_CRXOR: {
        u32 abit = (cpu->cr >> (31u - in->rA)) & 1u;
        u32 bbit = (cpu->cr >> (31u - in->rB)) & 1u;
        u32 result = 0;
        switch (in->op) {
        case PPC_OP_CRAND: result = abit & bbit; break;
        case PPC_OP_CRANDC: result = abit & ~bbit; break;
        case PPC_OP_CREQV: result = ~(abit ^ bbit); break;
        case PPC_OP_CRNAND: result = ~(abit & bbit); break;
        case PPC_OP_CRNOR: result = ~(abit | bbit); break;
        case PPC_OP_CROR: result = abit | bbit; break;
        case PPC_OP_CRORC: result = abit | ~bbit; break;
        default: result = abit ^ bbit; break;
        }
        u32 bit = 0x80000000u >> in->rD;
        cpu->cr = (cpu->cr & ~bit) | ((result & 1u) ? bit : 0u);
        break;
    }
    case PPC_OP_MCRF:
        set_cr_field(cpu, in->crfD, (cpu->cr >> (4u * (7u - in->crfS))) & 0xFu); break;
    case PPC_OP_MCRXR:
        set_cr_field(cpu, in->crfD, (cpu->xer >> 28) & 0xFu);
        cpu->xer &= ~0xE0000000u; break;
    case PPC_OP_MFCR: cpu->gpr[in->rD] = cpu->cr; break;
    case PPC_OP_MTCRF: {
        u32 mask = 0;
        for (u32 field = 0; field < 8; field++)
            if (in->crm & (0x80u >> field)) mask |= 0xFu << (4u * (7u - field));
        cpu->cr = (cpu->cr & ~mask) | (cpu->gpr[in->rS] & mask); break;
    }
    case PPC_OP_MFMSR: cpu->gpr[in->rD] = cpu->msr; break;
    case PPC_OP_MTMSR: cpu->msr = cpu->gpr[in->rS]; break;
    case PPC_OP_MFSR: cpu->gpr[in->rD] = cpu->sr[in->sr]; break;
    case PPC_OP_MFSRIN: cpu->gpr[in->rD] = cpu->sr[(cpu->gpr[in->rB] >> 28) & 15u]; break;
    case PPC_OP_MTSR: cpu->sr[in->sr] = cpu->gpr[in->rS]; break;
    case PPC_OP_MTSRIN: cpu->sr[(cpu->gpr[in->rB] >> 28) & 15u] = cpu->gpr[in->rS]; break;
    case PPC_OP_MFTB: cpu->gpr[in->rD] = ppc_mftb(cpu, in->spr, in->address); break;
    case PPC_OP_MFSPR: cpu->gpr[in->rD] = ppc_mfspr(cpu, in->spr, in->address); break;
    case PPC_OP_MTSPR: ppc_mtspr(cpu, in->spr, cpu->gpr[in->rS], in->address); break;
    case PPC_OP_TLBIE: ppc_tlbie(cpu, cpu->gpr[in->rB], in->address); break;
    case PPC_OP_SYNC: case PPC_OP_EIEIO: case PPC_OP_ISYNC: case PPC_OP_TLBSYNC:
        ppc_memory_fence(); break;
    case PPC_OP_ECIWX:
        cpu->gpr[in->rD] = ppc_eciwx(cpu, xform_ea(cpu, in, 0), in->address); break;
    case PPC_OP_ECOWX:
        ppc_ecowx(cpu, xform_ea(cpu, in, 0), cpu->gpr[in->rS], in->address); break;

    default:
        return 0;
    }

    if (in->oe)
        ppc_set_xer_ov(cpu, overflow != 0);
    return 1;
}

#ifdef DR_INTERPRETER_EXACT_FLOAT
/* One lane by the scalar operation. False when an enabled exception keeps the
 * result: the helper then leaves its target alone, which holds a signalling NaN
 * here, and no operation makes one of those. */
static int exact_lane(CPUState* cpu, void (*scalar)(CPUState*, u8, u8, u8), f64 a, f64 b, f64* result) {
    static const u64 unwritten = 0x7ff4000000000001ull;
    f64 ps0[3], ps1[3];
    int written;
    memcpy(ps0, cpu->fpr, sizeof ps0);
    memcpy(ps1, cpu->ps1, sizeof ps1);
    cpu->fpr[0] = a;
    cpu->fpr[1] = b;
    memcpy(&cpu->fpr[2], &unwritten, sizeof unwritten);
    scalar(cpu, 2, 0, 1);
    written = memcmp(&cpu->fpr[2], &unwritten, sizeof unwritten) != 0;
    memcpy(result, &cpu->fpr[2], sizeof *result);
    memcpy(cpu->fpr, ps0, sizeof ps0);
    memcpy(cpu->ps1, ps1, sizeof ps1);
    return written;
}

static int execute_exact_float(CPUState* cpu, const PPCInst* in) {
    const f64 a0 = cpu->fpr[in->rA], a1 = cpu->ps1[in->rA];
    const f64 b0 = cpu->fpr[in->rB], b1 = cpu->ps1[in->rB];
    const f64 c0 = cpu->fpr[in->rC], c1 = cpu->ps1[in->rC];
    void (*scalar)(CPUState*, u8, u8, u8);
    f64 x = 0.0, y = 0.0;
    int written = 1;
    switch (in->op) {
    case PPC_OP_FADD: ppc_fadd(cpu, in->rD, in->rA, in->rB); return 1;
    case PPC_OP_FSUB: ppc_fsub(cpu, in->rD, in->rA, in->rB); return 1;
    case PPC_OP_FMUL: ppc_fmul(cpu, in->rD, in->rA, in->rC); return 1;
    case PPC_OP_FDIV: ppc_fdiv(cpu, in->rD, in->rA, in->rB); return 1;
    case PPC_OP_MFFS: cpu->fpr[in->rD] = bits_f64(0xfff8000000000000ull | cpu->fpscr); return 1;
    case PPC_OP_MCRFS: {
        /* Clears exception bits alone, never a mode or an enable bit. */
        const u32 shift = 4u * (7u - in->crfS);
        set_cr_field(cpu, in->crfD, (cpu->fpscr >> shift) & 0xFu);
        cpu->fpscr &= ~((0xFu << shift) & 0x9FF80700u);
        ppc_fpscr_updated(cpu);
        return 1;
    }
    case PPC_OP_PS_ADD: case PPC_OP_PS_SUB: case PPC_OP_PS_DIV:
        scalar = in->op == PPC_OP_PS_ADD ? ppc_fadds : in->op == PPC_OP_PS_SUB ? ppc_fsubs : ppc_fdivs;
        written = exact_lane(cpu, scalar, a0, b0, &x);
        written &= exact_lane(cpu, scalar, a1, b1, &y);
        break;
    case PPC_OP_PS_MUL: case PPC_OP_PS_MULS0: case PPC_OP_PS_MULS1:
        written = exact_lane(cpu, ppc_fmuls, a0, in->op == PPC_OP_PS_MULS1 ? c1 : c0, &x);
        written &= exact_lane(cpu, ppc_fmuls, a1, in->op == PPC_OP_PS_MULS0 ? c0 : c1, &y);
        break;
    case PPC_OP_PS_SUM0: written = exact_lane(cpu, ppc_fadds, a0, b1, &x); y = c1; break;
    case PPC_OP_PS_SUM1: written = exact_lane(cpu, ppc_fadds, a0, b1, &y); x = c0; break;
    case PPC_OP_PS_MADD: case PPC_OP_PS_MSUB: case PPC_OP_PS_NMADD: case PPC_OP_PS_NMSUB:
    case PPC_OP_PS_MADDS0: case PPC_OP_PS_MADDS1: {
        const int subtract = in->op == PPC_OP_PS_MSUB || in->op == PPC_OP_PS_NMSUB;
        const int negate = in->op == PPC_OP_PS_NMADD || in->op == PPC_OP_PS_NMSUB;
        written = ppc_fma(cpu, a0, in->op == PPC_OP_PS_MADDS1 ? c1 : c0, b0, true, subtract, negate, &x);
        written &= ppc_fma(cpu, a1, in->op == PPC_OP_PS_MADDS0 ? c0 : c1, b1, true, subtract, negate, &y);
        break;
    }
    /* The second lane first: FPRF is that of ps0. */
    case PPC_OP_PS_RES:
        written = ppc_fres(cpu, b1, &y);
        written &= ppc_fres(cpu, b0, &x);
        break;
    case PPC_OP_PS_RSQRTE:
        written = ppc_frsqrte(cpu, b1, &y);
        written &= ppc_frsqrte(cpu, b0, &x);
        break;
    /* Each lane as a single, which only a register that held a double shows. */
    case PPC_OP_PS_NEG: x = (f64)(f32)-b0; y = (f64)(f32)-b1; break;
    case PPC_OP_PS_ABS: x = (f64)(f32)fabs(b0); y = (f64)(f32)fabs(b1); break;
    case PPC_OP_PS_NABS: x = (f64)(f32)-fabs(b0); y = (f64)(f32)-fabs(b1); break;
    case PPC_OP_PS_SEL: x = (f64)(f32)(a0 >= 0.0 ? c0 : b0); y = (f64)(f32)(a1 >= 0.0 ? c1 : b1); break;
    case PPC_OP_PS_MERGE00: x = (f64)(f32)a0; y = (f64)(f32)b0; break;
    case PPC_OP_PS_MERGE01: x = (f64)(f32)a0; y = (f64)(f32)b1; break;
    case PPC_OP_PS_MERGE10: x = (f64)(f32)a1; y = (f64)(f32)b0; break;
    case PPC_OP_PS_MERGE11: x = (f64)(f32)a1; y = (f64)(f32)b1; break;
    default:
        return 0;
    }
    if (written) {
        cpu->fpr[in->rD] = x;
        cpu->ps1[in->rD] = y;
    }
    return 1;
}
#endif

static int execute_float(CPUState* cpu, const PPCInst* in) {
    f64 a, b, c, x, y;
    u64 converted;
    u32 ea;
#ifdef DR_INTERPRETER_EXACT_FLOAT
    if (execute_exact_float(cpu, in))
        return 1;
#endif
    switch (in->op) {
    case PPC_OP_LFS: load_float(cpu, in, 1, 0, 0); break;
    case PPC_OP_LFSU: load_float(cpu, in, 1, 0, 1); break;
    case PPC_OP_LFD: load_float(cpu, in, 0, 0, 0); break;
    case PPC_OP_LFDU: load_float(cpu, in, 0, 0, 1); break;
    case PPC_OP_LFSX: load_float(cpu, in, 1, 1, 0); break;
    case PPC_OP_LFSUX: load_float(cpu, in, 1, 1, 1); break;
    case PPC_OP_LFDX: load_float(cpu, in, 0, 1, 0); break;
    case PPC_OP_LFDUX: load_float(cpu, in, 0, 1, 1); break;
    case PPC_OP_STFS: store_float(cpu, in, 1, 0, 0); break;
    case PPC_OP_STFSU: store_float(cpu, in, 1, 0, 1); break;
    case PPC_OP_STFD: store_float(cpu, in, 0, 0, 0); break;
    case PPC_OP_STFDU: store_float(cpu, in, 0, 0, 1); break;
    case PPC_OP_STFSX: store_float(cpu, in, 1, 1, 0); break;
    case PPC_OP_STFSUX: store_float(cpu, in, 1, 1, 1); break;
    case PPC_OP_STFDX: store_float(cpu, in, 0, 1, 0); break;
    case PPC_OP_STFDUX: store_float(cpu, in, 0, 1, 1); break;
    case PPC_OP_STFIWX:
        ea = xform_ea(cpu, in, 0);
        DR_INTERPRETER_WRITE32(cpu, ea, (u32)dr_interpreter_f64_bits(cpu->fpr[in->rS]), in->address); break;

    case PPC_OP_PSQ_L: case PPC_OP_PSQ_LU: case PPC_OP_PSQ_LX: case PPC_OP_PSQ_LUX:
        ea = (in->op == PPC_OP_PSQ_LX || in->op == PPC_OP_PSQ_LUX) ?
             xform_ea(cpu, in, in->op == PPC_OP_PSQ_LUX) :
             dform_ea(cpu, in, in->op == PPC_OP_PSQ_LU);
        ppc_psq_load(cpu, in->rD, ea, in->w, in->i,
                     in->op == PPC_OP_PSQ_LX || in->op == PPC_OP_PSQ_LUX,
                     in->address);
        if (in->op == PPC_OP_PSQ_LU || in->op == PPC_OP_PSQ_LUX) cpu->gpr[in->rA] = ea;
        break;
    case PPC_OP_PSQ_ST: case PPC_OP_PSQ_STU: case PPC_OP_PSQ_STX: case PPC_OP_PSQ_STUX:
        ea = (in->op == PPC_OP_PSQ_STX || in->op == PPC_OP_PSQ_STUX) ?
             xform_ea(cpu, in, in->op == PPC_OP_PSQ_STUX) :
             dform_ea(cpu, in, in->op == PPC_OP_PSQ_STU);
        ppc_psq_store(cpu, in->rS, ea, in->w, in->i,
                      in->op == PPC_OP_PSQ_STX || in->op == PPC_OP_PSQ_STUX,
                      in->address);
        if (in->op == PPC_OP_PSQ_STU || in->op == PPC_OP_PSQ_STUX) cpu->gpr[in->rA] = ea;
        break;

    case PPC_OP_FADDS: ppc_fadds(cpu, in->rD, in->rA, in->rB); break;
    case PPC_OP_FSUBS: ppc_fsubs(cpu, in->rD, in->rA, in->rB); break;
    case PPC_OP_FMULS: ppc_fmuls(cpu, in->rD, in->rA, in->rC); break;
    case PPC_OP_FDIVS: ppc_fdivs(cpu, in->rD, in->rA, in->rB); break;
    case PPC_OP_FADD: cpu->fpr[in->rD] = cpu->fpr[in->rA] + cpu->fpr[in->rB]; break;
    case PPC_OP_FSUB: cpu->fpr[in->rD] = cpu->fpr[in->rA] - cpu->fpr[in->rB]; break;
    case PPC_OP_FMUL: cpu->fpr[in->rD] = cpu->fpr[in->rA] * cpu->fpr[in->rC]; break;
    case PPC_OP_FDIV: cpu->fpr[in->rD] = cpu->fpr[in->rA] / cpu->fpr[in->rB]; break;
    case PPC_OP_FRES:
        if (!ppc_fres(cpu, cpu->fpr[in->rB], &x)) return 1;
        cpu->fpr[in->rD] = cpu->ps1[in->rD] = x; break;
    case PPC_OP_FRSQRTE:
        if (!ppc_frsqrte(cpu, cpu->fpr[in->rB], &x)) return 1;
        cpu->fpr[in->rD] = x; break;
    case PPC_OP_FMADDS: case PPC_OP_FMSUBS: case PPC_OP_FNMADDS: case PPC_OP_FNMSUBS:
        if (ppc_fma(cpu, cpu->fpr[in->rA], cpu->fpr[in->rC], cpu->fpr[in->rB],
                    true, in->op == PPC_OP_FMSUBS || in->op == PPC_OP_FNMSUBS,
                    in->op == PPC_OP_FNMADDS || in->op == PPC_OP_FNMSUBS, &x))
            cpu->fpr[in->rD] = cpu->ps1[in->rD] = x;
        break;
    case PPC_OP_FMADD: case PPC_OP_FMSUB: case PPC_OP_FNMADD: case PPC_OP_FNMSUB:
        if (ppc_fma(cpu, cpu->fpr[in->rA], cpu->fpr[in->rC], cpu->fpr[in->rB],
                    false, in->op == PPC_OP_FMSUB || in->op == PPC_OP_FNMSUB,
                    in->op == PPC_OP_FNMADD || in->op == PPC_OP_FNMSUB, &x))
            cpu->fpr[in->rD] = x;
        break;
    case PPC_OP_FCTIW: case PPC_OP_FCTIWZ:
        if (ppc_fctiw(cpu, cpu->fpr[in->rB], in->op == PPC_OP_FCTIWZ, &converted))
            cpu->fpr[in->rD] = bits_f64(converted);
        break;
    case PPC_OP_FMR: cpu->fpr[in->rD] = cpu->fpr[in->rB]; break;
    case PPC_OP_FNEG: cpu->fpr[in->rD] = -cpu->fpr[in->rB]; break;
    case PPC_OP_FABS: cpu->fpr[in->rD] = fabs(cpu->fpr[in->rB]); break;
    case PPC_OP_FNABS: cpu->fpr[in->rD] = -fabs(cpu->fpr[in->rB]); break;
    case PPC_OP_FRSP: ppc_frsp(cpu, in->rD, in->rB); break;
    case PPC_OP_FSEL:
        cpu->fpr[in->rD] = cpu->fpr[in->rA] >= 0.0 ? cpu->fpr[in->rC] : cpu->fpr[in->rB]; break;
    case PPC_OP_FCMPU: case PPC_OP_FCMPO:
        compare_f64(cpu, in->crfD, cpu->fpr[in->rA], cpu->fpr[in->rB]); break;
    case PPC_OP_MTFSB0: cpu->fpscr &= ~(0x80000000u >> in->rD); ppc_fpscr_updated(cpu); break;
    case PPC_OP_MTFSB1: cpu->fpscr |=  (0x80000000u >> in->rD); ppc_fpscr_updated(cpu); break;
    case PPC_OP_MCRFS: {
        u32 shift = 4u * (7u - in->crfS);
        set_cr_field(cpu, in->crfD, (cpu->fpscr >> shift) & 0xFu);
        cpu->fpscr &= ~(0xFu << shift); ppc_fpscr_updated(cpu); break;
    }
    case PPC_OP_MFFS: cpu->fpr[in->rD] = bits_f64((u64)cpu->fpscr); break;
    case PPC_OP_MTFSFI: {
        u32 shift = 4u * (7u - in->crfD);
        cpu->fpscr = (cpu->fpscr & ~(0xFu << shift)) | ((u32)in->imm << shift);
        ppc_fpscr_updated(cpu); break;
    }
    case PPC_OP_MTFSF: {
        u32 source = (u32)dr_interpreter_f64_bits(cpu->fpr[in->rB]);
        u32 mask = 0;
        for (u32 field = 0; field < 8; field++)
            if (in->fm & (0x80u >> field)) mask |= 0xFu << (4u * (7u - field));
        cpu->fpscr = (cpu->fpscr & ~mask) | (source & mask); ppc_fpscr_updated(cpu); break;
    }

    case PPC_OP_PS_ADD:
        cpu->fpr[in->rD] = (f64)(f32)(cpu->fpr[in->rA] + cpu->fpr[in->rB]);
        cpu->ps1[in->rD] = (f64)(f32)(cpu->ps1[in->rA] + cpu->ps1[in->rB]); break;
    case PPC_OP_PS_SUB:
        cpu->fpr[in->rD] = (f64)(f32)(cpu->fpr[in->rA] - cpu->fpr[in->rB]);
        cpu->ps1[in->rD] = (f64)(f32)(cpu->ps1[in->rA] - cpu->ps1[in->rB]); break;
    case PPC_OP_PS_MUL:
        cpu->fpr[in->rD] = (f64)(f32)(cpu->fpr[in->rA] * cpu->fpr[in->rC]);
        cpu->ps1[in->rD] = (f64)(f32)(cpu->ps1[in->rA] * cpu->ps1[in->rC]); break;
    case PPC_OP_PS_DIV:
        cpu->fpr[in->rD] = (f64)(f32)(cpu->fpr[in->rA] / cpu->fpr[in->rB]);
        cpu->ps1[in->rD] = (f64)(f32)(cpu->ps1[in->rA] / cpu->ps1[in->rB]); break;
    case PPC_OP_PS_RES:
        ppc_ps_res(cpu, cpu->fpr[in->rB], cpu->ps1[in->rB], &x, &y);
        cpu->fpr[in->rD] = x; cpu->ps1[in->rD] = y; break;
    case PPC_OP_PS_RSQRTE:
        ppc_ps_rsqrte(cpu, cpu->fpr[in->rB], cpu->ps1[in->rB], &x, &y);
        cpu->fpr[in->rD] = x; cpu->ps1[in->rD] = y; break;
    case PPC_OP_PS_MADD: case PPC_OP_PS_MSUB: case PPC_OP_PS_NMADD: case PPC_OP_PS_NMSUB: {
        int sub = in->op == PPC_OP_PS_MSUB || in->op == PPC_OP_PS_NMSUB;
        int neg = in->op == PPC_OP_PS_NMADD || in->op == PPC_OP_PS_NMSUB;
        ppc_fma(cpu, cpu->fpr[in->rA], cpu->fpr[in->rC], cpu->fpr[in->rB], true, sub, neg, &x);
        ppc_fma(cpu, cpu->ps1[in->rA], cpu->ps1[in->rC], cpu->ps1[in->rB], true, sub, neg, &y);
        cpu->fpr[in->rD] = x; cpu->ps1[in->rD] = y; break;
    }
    case PPC_OP_PS_NEG:
        cpu->fpr[in->rD] = -cpu->fpr[in->rB]; cpu->ps1[in->rD] = -cpu->ps1[in->rB]; break;
    case PPC_OP_PS_ABS:
        cpu->fpr[in->rD] = fabs(cpu->fpr[in->rB]); cpu->ps1[in->rD] = fabs(cpu->ps1[in->rB]); break;
    case PPC_OP_PS_NABS:
        cpu->fpr[in->rD] = -fabs(cpu->fpr[in->rB]); cpu->ps1[in->rD] = -fabs(cpu->ps1[in->rB]); break;
    case PPC_OP_PS_MR:
        cpu->fpr[in->rD] = cpu->fpr[in->rB]; cpu->ps1[in->rD] = cpu->ps1[in->rB]; break;
    case PPC_OP_PS_SUM0:
        cpu->fpr[in->rD] = (f64)(f32)(cpu->fpr[in->rA] + cpu->ps1[in->rB]);
        cpu->ps1[in->rD] = cpu->ps1[in->rC]; break;
    case PPC_OP_PS_SUM1:
        x = cpu->fpr[in->rC];
        y = (f64)(f32)(cpu->fpr[in->rA] + cpu->ps1[in->rB]);
        cpu->fpr[in->rD] = x; cpu->ps1[in->rD] = y; break;
    case PPC_OP_PS_MULS0:
        x = (f64)(f32)(cpu->fpr[in->rA] * cpu->fpr[in->rC]);
        y = (f64)(f32)(cpu->ps1[in->rA] * cpu->fpr[in->rC]);
        cpu->fpr[in->rD] = x; cpu->ps1[in->rD] = y; break;
    case PPC_OP_PS_MULS1:
        cpu->fpr[in->rD] = (f64)(f32)(cpu->fpr[in->rA] * cpu->ps1[in->rC]);
        cpu->ps1[in->rD] = (f64)(f32)(cpu->ps1[in->rA] * cpu->ps1[in->rC]); break;
    case PPC_OP_PS_MADDS0:
        ppc_fma(cpu, cpu->fpr[in->rA], cpu->fpr[in->rC], cpu->fpr[in->rB], true, false, false, &x);
        ppc_fma(cpu, cpu->ps1[in->rA], cpu->fpr[in->rC], cpu->ps1[in->rB], true, false, false, &y);
        cpu->fpr[in->rD] = x; cpu->ps1[in->rD] = y; break;
    case PPC_OP_PS_MADDS1:
        ppc_fma(cpu, cpu->fpr[in->rA], cpu->ps1[in->rC], cpu->fpr[in->rB], true, false, false, &x);
        ppc_fma(cpu, cpu->ps1[in->rA], cpu->ps1[in->rC], cpu->ps1[in->rB], true, false, false, &y);
        cpu->fpr[in->rD] = x; cpu->ps1[in->rD] = y; break;
    case PPC_OP_PS_MERGE00:
        a = cpu->fpr[in->rA]; b = cpu->fpr[in->rB]; cpu->fpr[in->rD] = a; cpu->ps1[in->rD] = b; break;
    case PPC_OP_PS_MERGE01:
        a = cpu->fpr[in->rA]; b = cpu->ps1[in->rB]; cpu->fpr[in->rD] = a; cpu->ps1[in->rD] = b; break;
    case PPC_OP_PS_MERGE10:
        a = cpu->ps1[in->rA]; b = cpu->fpr[in->rB]; cpu->fpr[in->rD] = a; cpu->ps1[in->rD] = b; break;
    case PPC_OP_PS_MERGE11:
        a = cpu->ps1[in->rA]; b = cpu->ps1[in->rB]; cpu->fpr[in->rD] = a; cpu->ps1[in->rD] = b; break;
    case PPC_OP_PS_CMPU0: case PPC_OP_PS_CMPO0:
        compare_f64(cpu, in->crfD, cpu->fpr[in->rA], cpu->fpr[in->rB]); break;
    case PPC_OP_PS_CMPU1: case PPC_OP_PS_CMPO1:
        compare_f64(cpu, in->crfD, cpu->ps1[in->rA], cpu->ps1[in->rB]); break;
    case PPC_OP_PS_SEL:
        cpu->fpr[in->rD] = (f32)cpu->fpr[in->rA] >= 0.0f ? cpu->fpr[in->rC] : cpu->fpr[in->rB];
        cpu->ps1[in->rD] = (f32)cpu->ps1[in->rA] >= 0.0f ? cpu->ps1[in->rC] : cpu->ps1[in->rB];
        break;
    default:
        return 0;
    }
    return 1;
}

static u32 integer_record_value(const CPUState* cpu, const PPCInst* in) {
    switch (in->op) {
    case PPC_OP_ORI: case PPC_OP_ORIS:
    case PPC_OP_XORI: case PPC_OP_XORIS:
    case PPC_OP_ANDI: case PPC_OP_ANDIS:
    case PPC_OP_AND: case PPC_OP_ANDC:
    case PPC_OP_OR: case PPC_OP_ORC:
    case PPC_OP_XOR: case PPC_OP_NAND:
    case PPC_OP_NOR: case PPC_OP_EQV:
    case PPC_OP_CNTLZW: case PPC_OP_EXTSB: case PPC_OP_EXTSH:
    case PPC_OP_SLW: case PPC_OP_SRW:
    case PPC_OP_SRAW: case PPC_OP_SRAWI:
    case PPC_OP_RLWINM: case PPC_OP_RLWNM: case PPC_OP_RLWIMI:
        return cpu->gpr[in->rA];
    default:
        return cpu->gpr[in->rD];
    }
}

/* Retire exactly one decoded instruction, including architectural traps.
 * Every decoder opcode except its UNKNOWN/COUNT sentinels has a body above.
 * Unknown encodings take the guest illegal-instruction exception, as hardware
 * does; they do not terminate the host process or pretend to be a NOP.
 */
static int dr_ppc_interpret_decoded(CPUState* cpu,const PPCInst* in) {
    if(in->op==PPC_OP_UNKNOWN) {
        ppc_program_exception(cpu,PPC_PROGRAM_ILLEGAL,in->address);
        DR_INTERPRETER_CHARGE(cpu,1);
        return 1;
    }
    if(is_fp_op(in->op) && !(cpu->msr&MSR_FP)) {
        DR_INTERPRETER_FP_UNAVAILABLE(cpu,in->address);
        DR_INTERPRETER_CHARGE(cpu,dr_ppc_num_cycles(in->op));
        return 1;
    }
    const int result=is_fp_op(in->op)?execute_float(cpu,in):execute_integer(cpu,in);
    if(!result)return 0; /* Decoder/semantic integration defect, never success. */
    DR_INTERPRETER_CHARGE(cpu,dr_ppc_num_cycles(in->op));
    if(result!=2 && !cpu->exception)cpu->pc=in->address+4u;
    if(in->rc && in->op!=PPC_OP_STWCX) {
        if(is_fp_op(in->op))set_cr1(cpu);
        else set_cr0(cpu,integer_record_value(cpu,in));
    }
    return 1;
}
#endif
