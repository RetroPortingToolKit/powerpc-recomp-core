/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FLAT_VERSION_H
#define DOLRECOMP_NATIVE_FUNCTION_FLAT_VERSION_H

/* The contract of native_function_flat_abi.h between a host and generated code.
 * The generator writes the number into its output, so code from an older
 * generator does not pass for new code when it is compiled again.
 * 2: runs of register save and restore helpers are entries, and code that
 *    inlined one tests its gate. Code of version 1 ignores a change there.
 * 3: fused and paired operations are given FPSCR, results stay out of frD when
 *    an enabled exception says so, and the host supplies the dr_native_fp_
 *    functions of native_function_flat.c. Other operations of version 2 still
 *    compile, and ignore the non-IEEE mode in pairs and the enable bits. */
#define DR_NATIVE_FLAT_ABI_VERSION 3u

#endif
