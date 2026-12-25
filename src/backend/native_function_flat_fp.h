/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FLAT_FP_H
#define DOLRECOMP_NATIVE_FUNCTION_FLAT_FP_H

/* Results of the exact floating-point helpers in cpu/cpu.c and
 * cpu/fp_binary.h, without their FPSCR status updates. Of FPSCR, NI and RN
 * are honoured. Compile without FP contraction and without fast-math. */
#include "backend/native_function_flat_abi.h"
#include "backend/native_function_fp.h"

/* Only generated code includes this file, behind the version it was made for. */
#if !defined(DR_NATIVE_GENERATED_ABI) || DR_NATIVE_GENERATED_ABI != DR_NATIVE_FLAT_ABI_VERSION
#error "This code was generated for another version of the flat ABI. Generate it again."
#endif
#if defined(__FAST_MATH__)
#error "PPC floating point requires strict floating-point compilation"
#endif

#define DR_NATIVE_FPSCR_NI 0x00000004u
#define DR_NATIVE_DEFAULT_NAN 0x7ff8000000000000ull

static inline f64 dr_native_quiet(f64 value) {
    return dr_native_float64(dr_native_float64_bits(value) | 0x0008000000000000ull);
}

/* The first NaN operand, quieted; a new NaN is positive. */
static inline f64 dr_native_fp_nan(f64 result, f64 a, f64 b) {
    if (!DR_NATIVE_UNLIKELY(isnan(result)))
        return result;
    return isnan(a) ? dr_native_quiet(a) : isnan(b) ? dr_native_quiet(b)
                    : dr_native_float64(DR_NATIVE_DEFAULT_NAN);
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

/* A single-precision multiply rounds frC to 25 significant bits. */
static inline f64 dr_native_fp_frc(f64 value) {
    const u64 bits = dr_native_float64_bits(value);
    const u64 fraction = bits & 0x000fffffffffffffull;
    if (!(fraction & 0x0000000007ffffffull) && !(bits & 0x0000000008000000ull))
        return value;
    u64 keep = 0xfffffffff8000000ull, round = 0x0000000008000000ull;
    if (!(bits & 0x7ff0000000000000ull)) {
        unsigned shift = 0;
        for (u64 probe = fraction << 12; !(probe >> 63); probe <<= 1)
            ++shift;
        ++shift;
        if (shift >= 28u)
            return value;
        keep = ~((1ull << (27u - shift)) - 1u);
        round >>= shift;
    }
    return dr_native_float64((bits & keep) + (bits & round));
}

static inline f64 dr_native_fp_madd(f64 a, f64 c, f64 b, bool single, bool subtract, bool negate) {
    const f64 addend = subtract ? -b : b;
    const f64 factor = single ? dr_native_fp_frc(c) : c;
    f64 result = fma(a, factor, addend);
    if (single) {
        /* Round once: move a tie of the double result off the halfway point
         * when the discarded part says so. */
        u64 bits = dr_native_float64_bits(result);
        if ((bits & 0x1fffffffull) == 0x10000000ull) {
            const f64 a_prime = addend - result;
            const f64 b_prime = result + a_prime;
            const f64 error = fma(a, factor, a_prime) + (addend - b_prime);
            if (error != 0.0) {
                if ((error > 0.0) == (result > 0.0))
                    ++bits;
                else
                    --bits;
                result = dr_native_float64(bits);
            }
        }
        result = (f32)result;
    }
    if (DR_NATIVE_UNLIKELY(isnan(result)))
        return isnan(a) ? dr_native_quiet(a) : isnan(b) ? dr_native_quiet(b)
             : isnan(c) ? dr_native_quiet(c) : dr_native_float64(DR_NATIVE_DEFAULT_NAN);
    return negate ? -result : result;
}

static inline f64 dr_native_fp_to_integer(f64 value, unsigned mode) {
    f64 whole;
    u32 result;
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
    if (isnan(value) || whole < -2147483648.0)
        result = 0x80000000u;
    else if (whole >= 2147483648.0)
        result = 0x7fffffffu;
    else
        result = (u32)(s32)whole;
    return dr_native_float64(0xfff8000000000000ull | result |
                             (!result && signbit(value) ? 0x100000000ull : 0u));
}

#endif
