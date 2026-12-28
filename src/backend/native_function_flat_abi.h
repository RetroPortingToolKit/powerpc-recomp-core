/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FLAT_ABI_H
#define DOLRECOMP_NATIVE_FUNCTION_FLAT_ABI_H

/* Function ABI for hosts that map the whole 32-bit guest space at one base:
 * guest address X is mem+X, without a mirror, a region test or a call. It is
 * separate from native_function_abi.h; a program uses one of the two.
 *
 * CPUState is the register file. Bodies cache registers in C locals, and the
 * file is complete whenever control is outside a body.
 *
 * One rule covers calls, services, redirects, interrupts and code without a
 * translation. After each call or callback a body compares state.pc with the
 * address where it would go on, and returns if they differ. The stack above
 * the host's base loop unwinds, and that loop dispatches state.pc. Guest PCs
 * are word aligned: a host that must unwind although the address matches sets
 * bit 0 (DR_NATIVE_LEAVE), and the base loop masks the low two bits. */
#include "cpu/cpu.h"
#include "backend/native_function_flat_version.h"
#include "backend/native_function_ops.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define DR_NATIVE_LEAVE 1u

/* A relocatable module defines these before including this header. */
#ifndef DR_NATIVE_GUEST_PC
#define DR_NATIVE_GUEST_PC(pc) (pc)
#define DR_NATIVE_CANONICAL_PC(pc) (pc)
#endif

/* 0: the host reserved the 4 GiB window and a tail behind it. 1: every guest
 * access calls the host's dr_native_load and dr_native_store functions, for
 * hosts without such a window. The generated text is the same. */
#ifndef DR_NATIVE_CHECKED
#define DR_NATIVE_CHECKED 0
#endif

typedef struct DrNativeCpu DrNativeCpu;
typedef void (*DrNativeFunction)(DrNativeCpu*, u8* mem);

typedef enum {
    DR_NATIVE_SPR_READ, DR_NATIVE_SPR_WRITE, DR_NATIVE_TB_READ,
    DR_NATIVE_MSR_READ, DR_NATIVE_MSR_WRITE,
    DR_NATIVE_IC_INVALIDATE, DR_NATIVE_LC_ZERO,
    DR_NATIVE_SYSTEM_CALL, DR_NATIVE_RFI,
} DrNativeSystemOp;

/* The entry points of a body behind its gate: its start, after each guest call,
 * each local loop head, and each address inside that the module names. In a run
 * of register save or restore helpers, every instruction. run enters the body
 * at state.pc, which must be one of them. */
typedef struct {
    DrNativeFunction run;
    size_t count;
    const u32* points;
} DrNativeContinuations;

typedef struct {
    u32 address;
    DrNativeFunction run;
    u32 size;
    u64 digest;
    const DrNativeContinuations* continuations;
} DrNativeEntry;

typedef struct {
    const char* library;
    const char* name;
    bool data;
} DrNativeImportName;

/* Bound by the host. Generated code calls run with state.pc = address. */
typedef struct {
    DrNativeFunction run;
    u32 address;
} DrNativeImport;

typedef struct {
    const char* name;
    u32 address;
    bool data;
} DrNativeExport;

/* A relocated instruction field. kind is the ELF relocation type; the host
 * stores the linked value, reduced to the field (low or adjusted high half):
 * the address of `import` plus `target`; with import -1 the loaded address of
 * the canonical address `target`; with DR_NATIVE_OPERAND_ABSOLUTE `target` as it
 * is (absolute symbols and weak ones that nothing defines). */
enum { DR_NATIVE_OPERAND_ABSOLUTE = -2 };
typedef struct {
    u32 site;
    u8 kind;
    s32 import;
    u32 target;
} DrNativeOperand;

typedef struct {
    const char* name;
    u32 abi, entry;
    const DrNativeEntry* entries;
    size_t entry_count;
    /* One byte per entry. Nonzero makes the entry divert. A run of register
     * save or restore helpers is one entry; bodies that inlined a part of it
     * test its gate too and hand the helper's address to the base loop. */
    u8* gates;
    const DrNativeImportName* import_names;
    DrNativeImport* imports;
    size_t import_count;
    const DrNativeExport* exports;
    size_t export_count;
    const DrNativeOperand* operand_sites;
    u32* operands;
    size_t operand_count;
    /* Added to a canonical address. NULL for a module at fixed addresses. */
    u32* bias;
} DrNativeModule;

struct DrNativeCpu {
    CPUState state;
    /* Guest instructions completed. Exact at every call and callback. */
    u64 work;
    u64 deadline;
    /* [target >> 12][(target >> 2) & 1023]. No slot is NULL. */
    const DrNativeFunction* const* links;
    /* Entry and local loop heads once work reaches deadline. */
    void (*service)(DrNativeCpu*, u32 pc);
    /* A gated entry. The body returns after this in any case. */
    void (*divert)(DrNativeCpu*, u32 pc);
    u32 (*system)(DrNativeCpu*, u32 pc, DrNativeSystemOp, u32 selector, u32 value);
    /* Guest PC of the newest load or store; see DR_NATIVE_AT. */
    u32 instruction_pc;
    void* host;
};

/* Leaves a precise PC for a host fault. The store must survive although no
 * later code reads it, and the access that follows may alias it. */
#ifndef DR_NATIVE_AT
#define DR_NATIVE_AT(pc) (*(volatile u32*)&cpu->instruction_pc=(pc))
#endif

/* On every backward branch, and for isync. Guest loads are plain accesses,
 * which the host compiler could otherwise do once for many iterations. It costs no host
 * instruction by itself. */
#ifndef DR_NATIVE_LOOP
#if defined(__GNUC__) || defined(__clang__)
#define DR_NATIVE_LOOP() __asm__ __volatile__("" ::: "memory")
#elif defined(_MSC_VER)
#include <intrin.h>
#define DR_NATIVE_LOOP() _ReadWriteBarrier()
#else
#include <stdatomic.h>
#define DR_NATIVE_LOOP() atomic_signal_fence(memory_order_seq_cst)
#endif
#endif

/* The default content of every link slot and import: state.pc already holds
 * the target, so returning hands it to the base loop. */
void dr_native_leave(DrNativeCpu*, u8* mem);

/* Two-level link table over all 2^20 pages. Unbound pages share one block. */
typedef struct DrNativeLinks DrNativeLinks;
DrNativeLinks* dr_native_links_create(void);
void dr_native_links_free(DrNativeLinks*);
const DrNativeFunction* const* dr_native_links_table(const DrNativeLinks*);
/* NULL unbinds. False for a misaligned address or without memory. */
bool dr_native_links_bind(DrNativeLinks*, u32 address, DrNativeFunction);
/* All entries of a module at its current bias, or none of them. */
bool dr_native_links_bind_module(DrNativeLinks*, const DrNativeModule*);
void dr_native_links_unbind_module(DrNativeLinks*, const DrNativeModule*);

static inline DrNativeFunction dr_native_linked(const DrNativeCpu* cpu, u32 target) {
    return cpu->links[target >> 12][(target >> 2) & 1023u];
}

/* Required from the host only by DR_NATIVE_CHECKED builds. */
u32 dr_native_load8(DrNativeCpu*, u32 ea);
u32 dr_native_load16(DrNativeCpu*, u32 ea);
u32 dr_native_load32(DrNativeCpu*, u32 ea);
void dr_native_store8(DrNativeCpu*, u32 ea, u32 value);
void dr_native_store16(DrNativeCpu*, u32 ea, u32 value);
void dr_native_store32(DrNativeCpu*, u32 ea, u32 value);

#if defined(__GNUC__) || defined(__clang__)
#define DR_NATIVE_INLINE static inline __attribute__((always_inline))
#elif defined(_MSC_VER)
#define DR_NATIVE_INLINE static __forceinline
#else
#define DR_NATIVE_INLINE static inline
#endif

/* The arguments match native_function_abi.h so that the shared floating-point
 * helpers compile against either ABI. */
DR_NATIVE_INLINE u32 dr_native_memory_read(DrNativeCpu* cpu, const u8* mem, u32 ea,
                                           unsigned bytes, bool checked, u64 work) {
    (void)cpu; (void)mem; (void)work; (void)checked;
#if DR_NATIVE_CHECKED
    return bytes == 1 ? dr_native_load8(cpu, ea) :
           bytes == 2 ? dr_native_load16(cpu, ea) : dr_native_load32(cpu, ea);
#else
    return dr_native_read_be(mem + ea, bytes);
#endif
}

DR_NATIVE_INLINE void dr_native_memory_write(DrNativeCpu* cpu, u8* mem, u32 ea,
                                             unsigned bytes, u32 value, bool checked, u64 work) {
    (void)cpu; (void)mem; (void)work; (void)checked;
#if DR_NATIVE_CHECKED
    if (bytes == 1)
        dr_native_store8(cpu, ea, value);
    else if (bytes == 2)
        dr_native_store16(cpu, ea, value);
    else
        dr_native_store32(cpu, ea, value);
#else
    dr_native_write_be(mem + ea, bytes, value);
#endif
}

/* The rest of what native_function_fp.h asks of an ABI. No operand has a cell
 * here: its lanes stay accesses of their own, and nothing counts them. */
DR_NATIVE_INLINE const u8* dr_native_load_cell(const DrNativeCpu* cpu, const u8* mem, u32 ea,
                                               unsigned bytes, bool checked) {
    (void)cpu; (void)mem; (void)ea; (void)bytes; (void)checked;
    return NULL;
}

DR_NATIVE_INLINE u8* dr_native_store_cell(const DrNativeCpu* cpu, u8* mem, u32 ea,
                                          unsigned bytes, bool checked) {
    (void)cpu; (void)mem; (void)ea; (void)bytes; (void)checked;
    return NULL;
}

DR_NATIVE_INLINE u32 dr_native_quant_read(DrNativeCpu* cpu, const u8* mem, u32 ea,
                                          unsigned bytes, bool checked, u64 work) {
    return dr_native_memory_read(cpu, mem, ea, bytes, checked, work);
}

DR_NATIVE_INLINE void dr_native_quant_write(DrNativeCpu* cpu, u8* mem, u32 ea,
                                            unsigned bytes, u32 value, bool checked, u64 work) {
    dr_native_memory_write(cpu, mem, ea, bytes, value, checked, work);
}

DR_NATIVE_INLINE void dr_native_zero_line(DrNativeCpu* cpu, u8* mem, u32 ea) {
    ea &= ~31u;
#if DR_NATIVE_CHECKED
    (void)mem;
    for (unsigned i = 0; i < 32u; i += 4u)
        dr_native_store32(cpu, ea + i, 0);
#else
    (void)cpu;
    memset(mem + ea, 0, 32);
#endif
}

/* Only shared helpers reach this, after the body excluded the case. */
static inline _Noreturn void dr_native_fault(DrNativeCpu* cpu, u32 pc, u32 detail) {
    (void)cpu; (void)pc; (void)detail;
    abort();
}

#undef DR_NATIVE_INLINE

#endif
