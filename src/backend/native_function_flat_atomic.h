/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FLAT_ATOMIC_H
#define DOLRECOMP_NATIVE_FUNCTION_FLAT_ATOMIC_H

/* lwarx and stwcx. for a host that runs the guest's cores on several of its
 * threads. Required from the host only by code that was generated with
 * --host-atomics, and named only by the files that have such an instruction.
 *
 * With one thread of the host at a time, the reservation in CPUState is enough:
 * no other core stores between the two instructions unless the host switches,
 * and then it drops the reservation. With several, the store has to fail when
 * another core has stored since the load, which only the host can see to.
 *
 * Both are called with state.pc as old as at any load or store; DR_NATIVE_AT
 * has the address. They change no register: the caller sets cr0. The store
 * drops the reservation, whatever it returns. */
#include "backend/native_function_flat_abi.h"
u32 dr_native_load_reserved(DrNativeCpu*, u8* mem, u32 ea);
bool dr_native_store_conditional(DrNativeCpu*, u8* mem, u32 ea, u32 value);

#endif
