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
 * PowerPC one. frC of a single operation is rounded to 25 bits here. */
f64 dr_fp_fused(f64 a, f64 c, f64 b, bool single);

/* What dr_fp_fused does without fused hardware. */
f64 dr_fp_fused_portable(f64 a, f64 c, f64 b, bool single);

/* Has dr_fp_fused go that way too, to compare the two. */
void dr_fp_fused_use_portable(bool only);

/* frC of a single-precision multiply: 25 significant bits, half away from zero,
 * also for a subnormal double. NaNs stay as they are. */
f64 dr_fp_round_frc(f64 value);

/* Whether dr_fp_fused uses fused hardware here. */
bool dr_fp_fused_in_hardware(void);

#endif
