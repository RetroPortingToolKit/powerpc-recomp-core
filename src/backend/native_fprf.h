/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_NATIVE_FPRF_H
#define DOLRECOMP_NATIVE_FPRF_H

#include "backend/native_function_abi.h"
#include <float.h>
#include <math.h>

/* Classify the rounded value in the precision that produced it. A single
 * subnormal is a normal double by the time it reaches the register file. */
static inline u32 dr_native_fprf(u32 fpscr, f64 value, bool single) {
    const bool negative = signbit(value);
    u32 flags = negative ? 8u : 4u;
    if (isnan(value))
        flags = 0x11u;
    else if (isinf(value))
        flags |= 1u;
    else if (value == 0.0)
        flags = negative ? 0x12u : 2u;
    else if (fabs(value) < (single ? FLT_MIN : DBL_MIN))
        flags |= 0x10u;
    return (fpscr & ~(31u << 12)) | (flags << 12);
}

#endif
