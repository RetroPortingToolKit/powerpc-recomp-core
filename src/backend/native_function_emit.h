/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_NATIVE_FUNCTION_EMIT_H
#define DOLRECOMP_NATIVE_FUNCTION_EMIT_H

#include "analysis/native_functions.h"

typedef struct {
    u32 address;
    u32 operand;
    u8 kind;
    const DrNativeSymbol* helper;
} DrNativeRelocation;
enum { DR_NATIVE_ADDR16_LO=4, DR_NATIVE_ADDR16_HI=5, DR_NATIVE_ADDR16_HA=6,
       DR_NATIVE_REL24=10, DR_NATIVE_REL14=11,
       /* A branch to import `operand`; flat ABI only. */
       DR_NATIVE_IMPORT24=0x80,
       /* A word that only the loader completes: a branch to nothing the module
        * holds, or an address in the place of an instruction. The interpreter
        * runs the loaded word. Flat ABI only. */
       DR_NATIVE_LOADED=0x81 };
typedef enum { DR_NATIVE_REL_NO_TRANSITION, DR_NATIVE_REL_LINK, DR_NATIVE_REL_UNLINK } DrNativeRelAction;

typedef struct {
    const u32* local_targets;
    size_t target_count;
    const DrNativeRelocation* relocations;
    size_t relocation_count;
    bool checked_memory;
    bool observe_entry;
    bool observe_scope;
    /* Read-only wrapper events, independent of continuation admission. */
    bool trace_module;
    DrNativeRelAction rel_action;
    u32 timebase_wait;
    u32 thread_save_site;
    u32 thp_call_site;
    u8 thp_length_register;
    u8 wait_target_register;
    /* Omit per-instruction continuation state (ABI 4 bookkeeping). */
    bool lean;
    /* Emit for native_function_flat_abi.h. The caller's file includes
     * native_function_flat_fp.h behind DR_NATIVE_GENERATED_ABI and defines
     * DR_NATIVE_GATE, DR_NATIVE_IMPORT and, for relocated fields,
     * DR_NATIVE_OPERAND. `index` is this function's gate. `symbol_suffix` separates modules that share link addresses. */
    bool flat;
    size_t index;
    const char* symbol_suffix;
    /* Flat ABI: per symbol, the gate of the entry that holds it. An inlined
     * register save or restore tests the gate of the helper it replaces. */
    const size_t* symbol_gates;
    /* Flat ABI: every instruction is an interior entry point, for code that is
     * entered anywhere. */
    bool enter_anywhere;
    /* Flat ABI: the addresses, sorted, that the module names although no
     * function starts there. Each is an interior entry point of the function
     * around it, and a branch to one from elsewhere hands it to the base loop.
     * `entered` is as long and receives a 1 for each inside this function. */
    const u32* interior;
    size_t interior_count;
    u8* entered;
    /* Flat ABI: lwarx and stwcx. call the host (native_function_flat_atomic.h)
     * instead of keeping the reservation in CPUState alone, and lfd and stfd of an
     * aligned double are one access (native_function_flat_double.h). For a host
     * that runs the guest's cores on several of its threads. Without it, the text
     * is what it was before there was a choice. */
    bool host_atomics;
    /* Admit the whole span of an access before any of its effects. The files are
     * compiled with DR_NATIVE_GUARDED_ADDRESSES. Not in the flat ABI. */
    bool guarded_addresses;
} DrNativeEmission;

/* Emit one host function. The caller writes the ABI include and supplies
 * decoded instructions for this symbol. Missing execution publishes complete
 * state and invokes the host's interpreter continuation callback.
 * checked_memory is selected for MMIO-capable code and portable builds. */
bool dr_emit_native_function(FILE* output, const DrNativeSymbols* symbols,
                             const DrNativeSymbol* function, const PPCInst* instructions,
                             const DrNativeEmission* emission);
bool dr_emit_native_function_bytes(FILE*,const DrNativeSymbols*,const DrNativeSymbol*,
                                   const u8* code,const DrNativeEmission*);

#endif
