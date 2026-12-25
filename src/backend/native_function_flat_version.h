/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FLAT_VERSION_H
#define DOLRECOMP_NATIVE_FUNCTION_FLAT_VERSION_H

/* The contract of native_function_flat_abi.h between a host and generated code.
 * The generator writes the number into its output, so code from an older
 * generator does not pass for new code when it is compiled again.
 * 2: runs of register save and restore helpers are entries, and code that
 *    inlined one tests its gate. Code of version 1 ignores a change there. */
#define DR_NATIVE_FLAT_ABI_VERSION 2u

#endif
