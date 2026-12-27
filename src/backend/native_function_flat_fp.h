/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FLAT_FP_H
#define DOLRECOMP_NATIVE_FUNCTION_FLAT_FP_H

/* Results of the exact floating-point helpers in cpu/cpu.c and
 * cpu/fp_binary.h as DOLRECOMP_EXACT_FUSED has them, without their FPSCR status
 * updates. Of FPSCR, NI, VE and ZE are honoured; RN only by fctiw, all else
 * rounds to nearest. Compile without FP contraction and without fast-math. */
#include "backend/native_function_flat_abi.h"
#include "backend/native_function_fp.h"
#include "cpu/fp_fused.h"

/* Only generated code includes this file, behind the version it was made for. */
#if !defined(DR_NATIVE_GENERATED_ABI) || DR_NATIVE_GENERATED_ABI != DR_NATIVE_FLAT_ABI_VERSION
#error "This code was generated for another version of the flat ABI. Generate it again."
#endif
#if defined(__FAST_MATH__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__)
#error "PPC floating point requires strict floating-point compilation"
#endif

#define DR_NATIVE_FPSCR_NI 0x00000004u
#define DR_NATIVE_FPSCR_ZE 0x00000010u
#define DR_NATIVE_FPSCR_VE 0x00000080u
#define DR_NATIVE_DEFAULT_NAN 0x7ff8000000000000ull

/* native_function_flat.c: what compiled code rarely needs. */
f64 dr_native_fp_round_frc(f64 value);
f64 dr_native_fp_settle(f64 a, f64 c, f64 addend, f64 sum, u32 fpscr);
f64 dr_native_fp_fused(f64 a, f64 c, f64 addend, bool single, u32 fpscr);
f64 dr_native_fp_madd_nan(f64 a, f64 c, f64 b, f64 addend, bool negate);
bool dr_native_fp_invalid(f64 a, f64 b, f64 c);
bool dr_native_fp_estimate_excepts(f64 value, bool root, u32 fpscr);

static inline f64 dr_native_quiet(f64 value) {
    return dr_native_float64(dr_native_float64_bits(value) | 0x0008000000000000ull);
}

/* One unordered compare. The isnan of some C libraries is a call or x87 code. */
static inline bool dr_native_is_nan(f64 value) {
    return value != value;
}

/* The first NaN operand, quieted; a new NaN is positive. */
static inline f64 dr_native_fp_nan(f64 result, f64 a, f64 b) {
    if (!DR_NATIVE_UNLIKELY(dr_native_is_nan(result)))
        return result;
    return dr_native_is_nan(a) ? dr_native_quiet(a) : dr_native_is_nan(b) ? dr_native_quiet(b)
                               : dr_native_float64(DR_NATIVE_DEFAULT_NAN);
}

/* Whether an exception that the guest enabled keeps `result` out of frD, which
 * then stays as it was; of a pair, both lanes do. Every invalid operation makes a
 * NaN, so the NaN test of the result is the only cost. No trap is taken. */
static inline bool dr_native_fp_held(f64 result, f64 a, f64 b, f64 c, u32 fpscr) {
    return DR_NATIVE_UNLIKELY(dr_native_is_nan(result)) && (fpscr & DR_NATIVE_FPSCR_VE) && dr_native_fp_invalid(a, b, c);
}

/* Infinity divided by zero is no division by zero. */
static inline bool dr_native_fp_divide_held(f64 result, f64 a, f64 b, u32 fpscr) {
    return dr_native_fp_held(result, a, b, b, fpscr) ||
           (DR_NATIVE_UNLIKELY(b == 0.0) && (fpscr & DR_NATIVE_FPSCR_ZE) && a != 0.0 && fabs(a) <= 0x1.fffffffffffffp1023);
}

static inline bool dr_native_fp_estimate_held(f64 value, bool root, u32 fpscr) {
    return DR_NATIVE_UNLIKELY(fpscr & (DR_NATIVE_FPSCR_VE | DR_NATIVE_FPSCR_ZE)) && dr_native_fp_estimate_excepts(value, root, fpscr);
}

static inline f64 dr_native_fp_single(f64 value, u32 fpscr) {
    if ((fpscr & DR_NATIVE_FPSCR_NI) && fabs(value) < 0x1p-126)
        return copysign(0.0, value);
    return (f32)value;
}

static inline f64 dr_native_fp_double(f64 value, u32 fpscr) {
    if ((fpscr & DR_NATIVE_FPSCR_NI) && fabs(value) < 0x1p-1022)
        return copysign(0.0, value);
    return value;
}

/* A single-precision multiply rounds frC to 25 significant bits. fmuls takes one
 * that rounds up to 2^1024 for infinite, the fused operations do not. */
static inline f64 dr_native_fp_frc(f64 value) {
    return dr_native_float64_bits(value) & 0x0fffffffull ? dr_native_fp_round_frc(value) : value;
}

/* a*c+b rounded once, the same on every host. With NI a result below the normal
 * numbers is zero, as for the other operations.
 *
 * Single result, a and c singles, which is nearly every one: their product has
 * at most 48 bits and is exact in a double. The sum s is the exact value x
 * rounded to 53 bits, and rounding s again to 24 bits is rounding x once unless
 * s is a point halfway between two singles that x is not on: such a point is a
 * double itself, so rounding to 53 bits never carries x across it, only onto
 * it. Those sums, and all up to the smallest normal single, where the halfway
 * points have fewer digits and the product may be too small for a double, are settled
 * from the exact sum out of line (cpu/fp_fused.c), like all other operands.
 * A product too small for a double cannot move any larger sum. One too large
 * for a double is above every single, whatever finite number is added. With an
 * infinite b of the other sign it makes a NaN, which is no result: then b is.
 *
 * dr_fp_fused_only_integers is zero but in a run that compares the two ways to
 * round. It then sends every operation to dr_fp_fused, for one load here. */
static inline f64 dr_native_fp_madd(f64 a, f64 c, f64 b, bool single, bool subtract, bool negate, u32 fpscr) {
    const f64 addend = subtract ? -b : b;
    f64 result;
    if (single && !((dr_native_float64_bits(a) | dr_native_float64_bits(c) | dr_fp_fused_only_integers) & 0x1fffffffull)) {
        result = a * c + addend;
        const u64 bits = dr_native_float64_bits(result);
        if (DR_NATIVE_UNLIKELY((bits & 0x1fffffffull) == 0x10000000ull || (bits & 0x7fffffffffffffffull) <= 0x3810000000000000ull))
            result = dr_native_fp_settle(a, c, addend, result, fpscr);
        result = (f32)result;
    } else {
        result = dr_native_fp_fused(a, c, addend, single, fpscr);
    }
    if (DR_NATIVE_UNLIKELY(dr_native_is_nan(result)))
        return dr_native_fp_madd_nan(a, c, b, addend, negate);
    return negate ? -result : result;
}

/* dr_native_fp_cr with one compare for the unordered case. */
static inline u32 dr_native_fp_compare(u32 cr, unsigned field, f64 a, f64 b) {
    const unsigned shift = 28u - 4u * field;
    const u32 flags = a < b ? 8u : a > b ? 4u : a == b ? 2u : 1u;
    return (cr & ~(15u << shift)) | (flags << shift);
}

static inline f64 dr_native_fp_whole(f64 value, unsigned mode) {
    f64 whole;
    switch (mode) {
    case 1: whole = trunc(value); break;
    case 2: whole = ceil(value); break;
    case 3: whole = floor(value); break;
    default:
        whole = floor(value);
        if (value - whole > 0.5 || (value - whole == 0.5 && fmod(whole, 2.0) != 0.0))
            whole += 1.0;
        break;
    }
    return whole;
}

static inline bool dr_native_fp_conversion_held(f64 value, unsigned mode, u32 fpscr) {
    if (!DR_NATIVE_UNLIKELY(fpscr & DR_NATIVE_FPSCR_VE))
        return false;
    const f64 whole = dr_native_fp_whole(value, mode);
    return !(whole >= -2147483648.0 && whole < 2147483648.0);
}

static inline f64 dr_native_fp_to_integer(f64 value, unsigned mode) {
    const f64 whole = dr_native_fp_whole(value, mode);
    u32 result;
    if (dr_native_is_nan(value) || whole < -2147483648.0)
        result = 0x80000000u;
    else if (whole >= 2147483648.0)
        result = 0x7fffffffu;
    else
        result = (u32)(s32)whole;
    return dr_native_float64(0xfff8000000000000ull | result |
                             (!result && signbit(value) ? 0x100000000ull : 0u));
}

#endif
