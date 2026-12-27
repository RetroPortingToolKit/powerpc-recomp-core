/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FLAT_DOUBLE_H
#define DOLRECOMP_NATIVE_FUNCTION_FLAT_DOUBLE_H

/* lfd and stfd for a host that runs the guest's cores on several of its threads:
 * code generated with --host-atomics uses these instead of dr_native_load_double
 * and dr_native_store_double, whose two words another core can come between.
 *
 * An aligned double is one access of the host, as it is one on the original. One
 * that is not aligned stays two words, in the same order as without the option: the
 * architecture promises nothing for it. Checked builds have the host's functions for
 * each word and no window; such a host runs one guest thread at a time.
 *
 * The window needs a host with 64-bit addresses, where the access below is one
 * plain load or store. The names are apart from native_function_fp.h so that
 * code without the option stays what it was. */
#include "backend/native_function_flat_abi.h"
#include "backend/native_function_fp.h"

#if !DR_NATIVE_CHECKED
/* The guest's order to the host's and back. */
static inline u64 dr_native_turn64(u64 value) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return value;
#else
    return ((u64)dr_native_swap32((u32)value) << 32) | dr_native_swap32((u32)(value >> 32));
#endif
}
#if defined(__GNUC__) || defined(__clang__)
typedef u64 __attribute__((may_alias)) DrNativeWhole;
#define DR_NATIVE_WHOLE_LOAD(at) __atomic_load_n((const DrNativeWhole*)(at), __ATOMIC_RELAXED)
#define DR_NATIVE_WHOLE_STORE(at, value) __atomic_store_n((DrNativeWhole*)(at), value, __ATOMIC_RELAXED)
#else
/* An aligned volatile access of eight bytes is one access here. */
#define DR_NATIVE_WHOLE_LOAD(at) (*(const volatile u64*)(at))
#define DR_NATIVE_WHOLE_STORE(at, value) ((void)(*(volatile u64*)(at) = (value)))
#endif
#endif

static inline f64 dr_native_load_whole_double(DrNativeCpu* cpu, const u8* mem, u32 ea, bool checked, u64 work) {
#if !DR_NATIVE_CHECKED
    if (!DR_NATIVE_UNLIKELY(ea & 7u))
        return dr_native_float64(dr_native_turn64(DR_NATIVE_WHOLE_LOAD(mem + ea)));
#endif
    return dr_native_load_double(cpu, mem, ea, checked, work);
}

static inline void dr_native_store_whole_double(DrNativeCpu* cpu, u8* mem, u32 ea,
                                                f64 value, bool checked, u64 work) {
#if !DR_NATIVE_CHECKED
    if (!DR_NATIVE_UNLIKELY(ea & 7u)) {
        DR_NATIVE_WHOLE_STORE(mem + ea, dr_native_turn64(dr_native_float64_bits(value)));
        return;
    }
#endif
    dr_native_store_double(cpu, mem, ea, value, checked, work);
}

#endif
