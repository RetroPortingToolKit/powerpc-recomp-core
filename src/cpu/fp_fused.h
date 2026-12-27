/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOLRECOMP_FP_FUSED_H
#define DOLRECOMP_FP_FUSED_H

#include <stdbool.h>
#include "common/types.h"

/* a*c+b rounded once, to nearest, to a double or to a single (returned as a
 * double). The same bits on every host. The library fma does not serve: that
 * of mingw-w64 before the UCRT, for one, adds the rounded parts of a split
 * product, which is a unit off for many doubles.
 *
 * A NaN result is whatever the host makes of the operands; callers choose the
 * PowerPC one. frC of a single operation is rounded to 25 bits here.
 *
 * `flush` is the non-IEEE mode, FPSCR[NI]: a result whose exact value is below
 * the normal numbers of the format is a zero with its sign (750CL user's
 * manual, table 2-25). Table 2-24 there has denormalized operands count as
 * zero as well. None of the operations here do that: a single below 2^-126 is
 * a normal number once lfs has made it a double, and Dolphin, whose notes come
 * from tests on consoles, flushes results alone. Open until it is measured. */
f64 dr_fp_fused(f64 a, f64 c, f64 b, bool single, bool flush);

/* What dr_fp_fused does without fused hardware. */
f64 dr_fp_fused_portable(f64 a, f64 c, f64 b, bool single, bool flush);

/* Has every fused operation go that way, those of code from function-native-rpx
 * included, to compare the two. To be set before any of them runs. A factor of
 * zero and an operand that is not finite leave nothing to compute with integers:
 * the host adds, and rounds b to a single, either way. */
void dr_fp_fused_use_portable(bool only);

/* 1 after dr_fp_fused_use_portable(true), else 0. Compiled code reads it. */
extern u64 dr_fp_fused_only_integers;

/* frC of a single-precision multiply: 25 significant bits, half away from zero,
 * also for a subnormal double. NaNs stay as they are. */
f64 dr_fp_round_frc(f64 value);

/* Whether dr_fp_fused uses fused hardware here. */
bool dr_fp_fused_in_hardware(void);

#endif
