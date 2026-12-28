/* SPDX-License-Identifier: MIT */
#include "backend/native_function_emit.h"
#include "backend/native_function_abi.h"
#include "backend/ppc_cycles.h"
#include "cpu/cpu.h"
#include <stdlib.h>

enum {
    NativeFprBase = sizeof(((DrNativeCpu*)0)->gpr) / sizeof(u32),
    NativeDirtyWidth = 32 - NativeFprBase,
    NativeControlBase = 2 * NativeDirtyWidth,
};
_Static_assert(NativeDirtyWidth >= NativeFprBase, "Dirty bank must fit both ABI banks");
_Static_assert(NativeFprBase == sizeof(((DrNativeCpu*)0)->fpr)/sizeof(DrNativeFloat),
               "GPR/FPR bank splits differ");
_Static_assert(NativeControlBase + 5 <= 64, "Native register effect mask too narrow");
#define NATIVE_CR (UINT64_C(1) << NativeControlBase)
#define NATIVE_LR (NATIVE_CR << 1)
#define NATIVE_CTR (NATIVE_CR << 2)
#define NATIVE_XER (NATIVE_CR << 3)
#define NATIVE_FPSCR (NATIVE_CR << 4)
#define NATIVE_GPR_MASK ((UINT64_C(1) << NativeDirtyWidth) - 1u)
#define NATIVE_VOLATILE_MASK ((UINT32_C(1) << NativeFprBase) - 1u)

/* FP-availability sites of one body. A site inside the optional stack-span
 * copy exists only when DR_NATIVE_STACK_SPANS is enabled, and so does its
 * return case. */
typedef struct {
    u32 count, capacity;
    bool spans, failed;
    bool* conditional;
} NativeFpSites;

/* Recovery labels publish only values modified since the last full
 * handoff. Each suffix is shared by the sites that reach the same state.
 * FP-unavailable resumes its original site; an ordinary miss does not. */
typedef struct {
    u64 low,high;
    u32 parent;
    bool fp;
} NativeRecovery;
typedef struct {
    NativeRecovery* entries;
    u32 count,capacity;
} NativeRecoveries;

typedef struct {
    u32 gpr, fpr;
    bool floating, saving_thread, reads_fprf;
    /* Lean bodies keep no per-instruction state and no frame of C locals.
     * They publish complete state before every host operation that can
     * leave native execution instead. */
    bool lean;
    u64 dirty, saved_dirty;
    u64 incoming, saved_incoming;
    NativeRecoveries* recoveries;
    u32 remaining_cycles,remaining_instructions;
    bool guarded_addresses;
    bool in_window, window_float;
    unsigned window_offset;
    /* Each FP-availability site returns from the body's one shared
     * FP-unavailable block through its own label. */
    NativeFpSites* fp_sites;
    /* native_function_flat_abi.h instead of native_function_abi.h. */
    bool flat;
    /* DrNativeEmission's of the same name. */
    bool host_atomics;
    const char* suffix;
} NativeRegisters;

/* How a body reaches guest memory: through the unchecked host view, through
 * the checked helpers, or by the build's choice in the flat ABI. */
typedef enum { NATIVE_RAW, NATIVE_CHECKED, NATIVE_FLAT } NativeAccess;

static u32 native_register(unsigned reg);
static void emit_flat_reload(FILE* out, const NativeRegisters* regs);
static void emit_flat_loop(FILE* out, u32 pc, const NativeRegisters* regs);
static void emit_flat_exit(FILE* out, const PPCInst* in, const NativeRegisters* regs);
static void emit_flat_fp_check(FILE* out, const PPCInst* in, const NativeRegisters* regs);
static bool emit_flat_float_math(FILE* out, const PPCInst* in);

/* Publish referenced registers at caller/service boundaries, including the
 * callee bank needed by an interpreter continuation. */
static u32 emit_register_copy(FILE* out,const NativeRegisters* regs,u32 mask,
                              const char* to,const char* from) {
    u32 copied=0;
    unsigned first = 0;
    while (mask) {
        if (!(mask & 1u)) {
            ++first;
            mask >>= 1;
            continue;
        }
        unsigned count = 0;
        do {
            ++count;
            mask >>= 1;
        } while ((mask & 1u) && first+count!=NativeFprBase);
        const char* destination=to;
        const char* source=from;
        unsigned destination_first=first,source_first=first;
        if(first>=NativeFprBase) {
            if(!strcmp(to,"cpu->gpr")){destination="cpu->nonvolatile_gpr";destination_first-=NativeFprBase;}
            if(!strcmp(to,"cpu->fpr")){destination="cpu->nonvolatile_fpr";destination_first-=NativeFprBase;}
            if(!strcmp(from,"cpu->gpr")){source="cpu->nonvolatile_gpr";source_first-=NativeFprBase;}
            if(!strcmp(from,"cpu->fpr")){source="cpu->nonvolatile_fpr";source_first-=NativeFprBase;}
        }
        if(regs->guarded_addresses && regs->lean) {
            /* Keep ordinary locals scalarizable. Taking the address of
             * a register range around a call makes compilers stage whole
             * blocks on the host stack, including untouched paired lanes.
             * The saved-thread callback remains a real address consumer. */
            const bool fp=!strcmp(to,"f") || !strcmp(from,"f");
            for(unsigned i=0;i<count;++i) {
                if(fp) {
                    for(unsigned lane=0;lane<2;++lane)
                        fprintf(out,"    %s[%u].lane[%u] = %s[%u].lane[%u];\n",
                                destination,destination_first+i,lane,source,source_first+i,lane);
                } else
                    fprintf(out,"    %s[%u] = %s[%u];\n",
                            destination,destination_first+i,source,source_first+i);
            }
        } else if (count == 1)
            fprintf(out, "    %s[%u] = %s[%u];\n", destination,destination_first,source,source_first);
        else
            fprintf(out, "    memcpy(%s+%u, %s+%u, %uu*sizeof(%s[0]));\n",
                    destination,destination_first,source,source_first,count,destination);
        copied|=(UINT32_MAX>>(32u-count))<<first;
        first += count;
    }
    return copied;
}

static void emit_reload(FILE* out, const NativeRegisters* regs) {
    if (regs->flat) {
        emit_flat_reload(out, regs);
        return;
    }
    /* Register collection includes every operand, even destinations and
     * implicit uses. Loading that superset before any entry label covers
     * all read-before-definition paths, including partial FP lane writes. */
    const u32 loaded_gpr=emit_register_copy(out,regs,regs->gpr, "r", "cpu->gpr");
    u32 loaded_fpr=0;
    fputs("    cr = cpu->cr; lr = cpu->lr; ctr = cpu->ctr; xer = cpu->xer;\n"
          "    work = cpu->work;\n", out);
    if (regs->floating) {
        loaded_fpr=emit_register_copy(out,regs,regs->fpr, "f", "cpu->fpr");
        fputs("    fpscr = cpu->fpscr;\n", out);
    }
    /* Refuse incomplete emitted copies even in Release generators. A
     * thread save hands the full integer bank to its host callback. */
    const u32 required_gpr=regs->saving_thread ? UINT32_MAX : regs->gpr;
    if ((required_gpr&~loaded_gpr) || (regs->fpr&~loaded_fpr)) {
        fprintf(stderr,"Missing native entry register loads: %08X/%08X\n",
                required_gpr&~loaded_gpr,regs->fpr&~loaded_fpr);
        regs->fp_sites->failed=true;
    }
    fputs("    fp_ready=false;\n",out);
}

static u32 native_dirty_mask(const NativeRegisters* regs,unsigned shift) {
    const u32 low=(u32)(regs->dirty>>shift)&NATIVE_VOLATILE_MASK;
    const u32 high=(u32)(regs->saved_dirty>>shift)<<NativeFprBase;
    return low|high;
}

static void emit_publish_values(FILE* out, const NativeRegisters* regs) {
    emit_register_copy(out,regs,regs->gpr & native_dirty_mask(regs,0), "cpu->gpr", "r");
    if (regs->dirty & NATIVE_CR) fputs("    cpu->cr = cr;\n",out);
    if (regs->dirty & NATIVE_LR) fputs("    cpu->lr = lr;\n",out);
    if (regs->dirty & NATIVE_CTR) fputs("    cpu->ctr = ctr;\n",out);
    if (regs->dirty & NATIVE_XER) fputs("    cpu->xer = xer;\n",out);
    if (regs->floating) {
        emit_register_copy(out,regs,regs->fpr & native_dirty_mask(regs,NativeDirtyWidth), "cpu->fpr", "f");
        if (regs->dirty & NATIVE_FPSCR) fputs("    cpu->fpscr = fpscr;\n",out);
    }
}

static void emit_publish(FILE* out,const NativeRegisters* regs) {
    emit_publish_values(out,regs);
    fputs("    cpu->work = work;\n",out);
    /* A later host fallback can republish this frame. Its full work coordinate
     * is already authoritative; do not subtract the last instruction again.
     * Lean bodies need no store: every operation that records unretired
     * cycles clears them again before native code continues. */
    if (!regs->lean)
        fputs("    active.remaining_cycles=0u;\n",out);
}

static const char* native_recovery_target(const NativeRegisters* regs,bool fp,char name[48]) {
    const char* exit=fp ? "dr_native_fp_unavailable" : "retry_memory";
    NativeRecoveries* list=regs->recoveries;
    if(!list)return exit;
    const u64 low=regs->incoming & (NATIVE_VOLATILE_MASK |
        ((u64)NATIVE_VOLATILE_MASK<<NativeDirtyWidth) | NATIVE_CR | NATIVE_LR |
        NATIVE_CTR | NATIVE_XER | NATIVE_FPSCR);
    const u64 high=regs->saved_incoming & ((UINT64_C(1)<<NativeControlBase)-1u);
    if(!low && !high)return exit;
    /* A short backwards search is sufficient for monotonically growing
     * straight-line spans and bounds generation work in huge functions.
     * Use a suffix only when every store in it is required at this site. */
    u32 parent=0;
    for(u32 i=list->count;i && list->count-i<32u;--i) {
        const NativeRecovery* e=&list->entries[i-1u];
        if(e->fp!=fp || (e->low&~low) || (e->high&~high))continue;
        if(e->low==low && e->high==high) {
            snprintf(name,48,"dr_native_recover_%u",i);
            return name;
        }
        if(!parent)parent=i;
    }
    if(list->count==list->capacity) {
        const u32 capacity=list->capacity ? list->capacity*2u : 16u;
        NativeRecovery* entries=realloc(list->entries,capacity*sizeof(*entries));
        if(!entries) {
            regs->fp_sites->failed=true;
            return exit;
        }
        list->capacity=capacity;
        list->entries=entries;
    }
    list->entries[list->count++]=(NativeRecovery){low,high,parent,fp};
    snprintf(name,48,"dr_native_recover_%u",list->count);
    return name;
}

static void emit_recoveries(FILE* out,const NativeRegisters* regs) {
    const NativeRecoveries* list=regs->recoveries;
    if(!list)return;
    for(u32 i=list->count;i;--i) {
        const NativeRecovery* e=&list->entries[i-1u];
        NativeRegisters values=*regs;
        values.dirty=e->low;
        values.saved_dirty=e->high;
        if(e->parent) {
            values.dirty&=~list->entries[e->parent-1u].low;
            values.saved_dirty&=~list->entries[e->parent-1u].high;
        }
        fprintf(out,"dr_native_recover_%u: ;\n",i);
        emit_publish_values(out,&values);
        if(e->parent)fprintf(out,"    goto dr_native_recover_%u;\n",e->parent);
        else fprintf(out,"    goto %s;\n",e->fp ? "dr_native_fp_unavailable" : "retry_memory");
    }
}

static void emit_resume_check(FILE* out,const NativeRegisters* regs) {
    if(regs->saving_thread)
        fputs("    if (cpu->resume == &saved_context) goto dr_native_resume_thread;\n",out);
    fputs("    if (cpu->resume) return;\n",out);
}

static void emit_fuel_check(FILE* out, u32 pc, const NativeRegisters* regs) {
    if (regs->flat) {
        emit_flat_loop(out, pc, regs);
        return;
    }
    fputs("    if (work >= cpu->deadline) {\n", out);
    emit_publish(out,regs);
    fprintf(out, "    cpu->service(cpu, DR_NATIVE_GUEST_PC(0x%08Xu));\n", pc);
    emit_resume_check(out,regs);
    emit_reload(out,regs);
    fputs("    }\n", out);
}

/* Typed effects accept an operand and the virtual clock. The service boundary
 * publishes registers before delivering an interrupt or resuming a context. */
static void emit_clock_publish(FILE* out) {
    fputs("    cpu->work = work;\n",out);
}

static void emit_clock_reload(FILE* out) {
    fputs("    work = cpu->work;\n",out);
}
/* Admission precedes every lane and any address-update side effect. All
 * failed probes share a cold spill of the pre-instruction dirty locals. */
static void emit_address_guard(FILE* out,const PPCInst* in,const NativeRegisters* regs,
                               const char* address,unsigned size,bool store) {
    if(!regs->guarded_addresses)return;
    if(regs->in_window) {
        fprintf(out,"    u8* const cell=window%u+%uu;\n",in->rA,regs->window_offset);
        return;
    }
    fprintf(out,"    u8* const cell=dr_native_direct_span(cpu,%s,%uu,%s);\n",
            address,size,store?"true":"false");
    char name[48];
    fprintf(out,"    if(DR_NATIVE_UNLIKELY(!cell) && !dr_native_admit_observed(cpu,%s,%uu,%s,DR_NATIVE_GUEST_PC(0x%08Xu),%uu)) { "
                "retry_pc=DR_NATIVE_GUEST_PC(0x%08Xu); work-=%uu; cpu->instructions-=%uu; goto %s; }\n",
            address,size,store?"true":"false",in->address,
            regs->remaining_cycles,in->address,regs->remaining_cycles,regs->remaining_instructions,
            native_recovery_target(regs,false,name));
}

static void emit_fault(FILE* out, const PPCInst* in,const NativeRegisters* regs) {
    if (regs->flat) {
        emit_flat_exit(out, in, regs);
        return;
    }
    if(regs->guarded_addresses && regs->lean) {
        char name[48];
        fprintf(out,"    retry_pc=DR_NATIVE_GUEST_PC(0x%08Xu); work-=%uu; "
                    "cpu->instructions-=%uu; goto %s;\n",
                in->address,regs->remaining_cycles,regs->remaining_instructions,
                native_recovery_target(regs,false,name));
        return;
    }
    emit_register_copy(out,regs,regs->gpr,"cpu->gpr","r");
    fputs("    cpu->cr=cr; cpu->lr=lr; cpu->ctr=ctr; cpu->xer=xer;\n",out);
    if(regs->floating) {
        emit_register_copy(out,regs,regs->fpr,"cpu->fpr","f");
        fputs("    cpu->fpscr=fpscr;\n",out);
    }
    fprintf(out,"    cpu->work=work-%uu;\n",regs->remaining_cycles);
    if(regs->guarded_addresses)
        fprintf(out,"    cpu->instructions-=%uu;\n",regs->remaining_instructions);
    if (!regs->lean)
        fputs("    --cpu->instructions;\n",out);
    fprintf(out, "    dr_native_miss(cpu,DR_NATIVE_GUEST_PC(0x%08Xu),DR_NATIVE_GUEST_PC(0x%08Xu),DR_NATIVE_MISS_INSTRUCTION);\n",in->address,in->address);
}

static void emit_resume_check(FILE* out,const NativeRegisters* regs);
static void emit_reload(FILE* out, const NativeRegisters* regs);

/* One availability read per uninterrupted native context, not per FP op.
 * With FP unavailable the complete state before this instruction is
 * published. The host may deliver the guest's own FP-unavailable exception
 * natively; its handler returns here, so the body reloads and continues.
 * Otherwise the interpreter takes the trap. Pure function hosts without a
 * system callback model an always-enabled FPU.
 *
 * The publish, delivery and reload are one block per body (emit_fp_block):
 * a site records its pc, block-suffix cycles and return label. Every site is
 * at the body's top block level, so no block-scoped local is live across the
 * jump; the published and reloaded state is the same as a per-site copy. */
static void emit_fp_check(FILE* out,const PPCInst* in,const NativeRegisters* regs) {
    if (regs->flat) {
        emit_flat_fp_check(out, in, regs);
        return;
    }
    NativeFpSites* sites=regs->fp_sites;
    if(sites->count==sites->capacity) {
        const u32 capacity=sites->capacity ? sites->capacity*2u : 16u;
        bool* grown=realloc(sites->conditional,capacity*sizeof(*grown));
        if(!grown) {
            sites->failed=true;
            return;
        }
        sites->conditional=grown;
        sites->capacity=capacity;
    }
    sites->conditional[sites->count]=sites->spans;
    const u32 site=sites->count++;
    char name[48];
    fprintf(out,"    /* native-fpu */ if (!fp_ready) { if (cpu->msr) fp_ready=(*cpu->msr&0x2000u)!=0; else { cpu->work=work; fp_ready=!cpu->system || (cpu->system(cpu,DR_NATIVE_GUEST_PC(0x%08Xu),DR_NATIVE_MSR_READ,0,0)&0x2000u); work=cpu->work; } if (DR_NATIVE_UNLIKELY(!fp_ready)) {"
                " fp_pc=DR_NATIVE_GUEST_PC(0x%08Xu); fp_cycles=%uu; fp_site=%uu; fp_suffix=%uu; goto %s; dr_native_fp_return_%u: ; } }\n",
            in->address,in->address,regs->remaining_cycles,site,regs->remaining_instructions,
            native_recovery_target(regs,true,name),site);
}

static void emit_fp_block(FILE* out,const NativeRegisters* regs,const NativeFpSites* sites) {
    if(!sites->count)
        return;
    fputs("dr_native_fp_unavailable: ;\n",out);
    if(!regs->recoveries) {
        emit_register_copy(out,regs,regs->gpr,"cpu->gpr","r");
        fputs("    cpu->cr=cr; cpu->lr=lr; cpu->ctr=ctr; cpu->xer=xer;\n",out);
        if(regs->floating) {
            emit_register_copy(out,regs,regs->fpr,"cpu->fpr","f");
            fputs("    cpu->fpscr=fpscr;\n",out);
        }
    }
    if(regs->guarded_addresses)fputs("    cpu->instructions-=fp_suffix;\n",out);
    fputs("    cpu->work=work-fp_cycles; cpu->unretired=0u;\n",out);
    fprintf(out,"    if (!cpu->fp_unavailable || !cpu->fp_unavailable(cpu,fp_pc)) {%s dr_native_miss(cpu,fp_pc,fp_pc,DR_NATIVE_MISS_FP_STATE); }\n",
            regs->lean ? "" : " --cpu->instructions;");
    emit_resume_check(out,regs);
    emit_reload(out,regs);
    if(regs->guarded_addresses)fputs("    cpu->instructions+=fp_suffix;\n",out);
    fputs("    work += fp_cycles; fp_ready=true;\n    switch (fp_site) {\n",out);
    for(u32 i=0;i<sites->count;++i)
        fprintf(out,"%s    case %uu: goto dr_native_fp_return_%u;\n%s",
                sites->conditional[i] ? "#if defined(DR_NATIVE_STACK_SPANS) && DR_NATIVE_STACK_SPANS\n" : "",
                i,i,sites->conditional[i] ? "#endif\n" : "");
    fputs("    default: dr_native_fault(cpu,fp_pc,fp_site);\n    }\n",out);
}

/* Lean bodies publish complete state before a host operation that can leave
 * native execution, with the cycles of this instruction and its block suffix
 * still unexecuted. Full bodies publish the same through their frame. */
static void emit_operation_state(FILE* out,const PPCInst* in,const NativeRegisters* regs);

static bool fpr_helper(const DrNativeSymbol* helper) {
    return helper && (helper->kind==DR_NATIVE_SAVE_FPR || helper->kind==DR_NATIVE_RESTORE_FPR);
}

static void emit_cmp(FILE* out, const PPCInst* in, bool immediate, bool sign) {
    char rhs[32];
    if (immediate)
        snprintf(rhs, sizeof(rhs), "0x%08Xu", sign ? (u32)(s32)in->simm : in->uimm);
    else
        snprintf(rhs, sizeof(rhs), "r[%u]", in->rB);
    const char* cast = sign ? "(s32)" : "";
    fprintf(out, "    cr = dr_native_compare(cr, xer, %u, %sr[%u] < %s%s, %sr[%u] > %s%s);\n",
            in->crfD, cast, in->rA, cast, rhs, cast, in->rA, cast, rhs);
}

static void emit_record(FILE* out, bool record, u8 reg) {
    if (record)
        fprintf(out, "    cr = dr_native_compare(cr, xer, 0, (s32)r[%u] < 0, (s32)r[%u] > 0);\n", reg, reg);
}

enum { MEM_STORE=1, MEM_UPDATE=2, MEM_SIGNED=4, MEM_INDEXED=8, MEM_REVERSED=16 };
typedef struct { u8 bytes, flags; } IntegerMemory;

static const IntegerMemory integer_memory[PPC_OP_COUNT] = {
    [PPC_OP_LWZ]={4,0}, [PPC_OP_LWZU]={4,MEM_UPDATE},
    [PPC_OP_LBZ]={1,0}, [PPC_OP_LBZU]={1,MEM_UPDATE},
    [PPC_OP_LHZ]={2,0}, [PPC_OP_LHZU]={2,MEM_UPDATE},
    [PPC_OP_LHA]={2,MEM_SIGNED}, [PPC_OP_LHAU]={2,MEM_SIGNED|MEM_UPDATE},
    [PPC_OP_STW]={4,MEM_STORE}, [PPC_OP_STWU]={4,MEM_STORE|MEM_UPDATE},
    [PPC_OP_STH]={2,MEM_STORE}, [PPC_OP_STHU]={2,MEM_STORE|MEM_UPDATE},
    [PPC_OP_STB]={1,MEM_STORE}, [PPC_OP_STBU]={1,MEM_STORE|MEM_UPDATE},
    [PPC_OP_LWZX]={4,MEM_INDEXED}, [PPC_OP_LWZUX]={4,MEM_INDEXED|MEM_UPDATE},
    [PPC_OP_LBZX]={1,MEM_INDEXED}, [PPC_OP_LBZUX]={1,MEM_INDEXED|MEM_UPDATE},
    [PPC_OP_LHZX]={2,MEM_INDEXED}, [PPC_OP_LHZUX]={2,MEM_INDEXED|MEM_UPDATE},
    [PPC_OP_LHAX]={2,MEM_INDEXED|MEM_SIGNED}, [PPC_OP_LHAUX]={2,MEM_INDEXED|MEM_SIGNED|MEM_UPDATE},
    [PPC_OP_STWX]={4,MEM_INDEXED|MEM_STORE}, [PPC_OP_STWUX]={4,MEM_INDEXED|MEM_STORE|MEM_UPDATE},
    [PPC_OP_STHX]={2,MEM_INDEXED|MEM_STORE}, [PPC_OP_STHUX]={2,MEM_INDEXED|MEM_STORE|MEM_UPDATE},
    [PPC_OP_STBX]={1,MEM_INDEXED|MEM_STORE}, [PPC_OP_STBUX]={1,MEM_INDEXED|MEM_STORE|MEM_UPDATE},
    [PPC_OP_LWBRX]={4,MEM_INDEXED|MEM_REVERSED}, [PPC_OP_LHBRX]={2,MEM_INDEXED|MEM_REVERSED},
    [PPC_OP_STWBRX]={4,MEM_INDEXED|MEM_STORE|MEM_REVERSED},
    [PPC_OP_STHBRX]={2,MEM_INDEXED|MEM_STORE|MEM_REVERSED},
};

static void emit_address(FILE* out, const PPCInst* in, unsigned flags, const char* immediate) {
    fputs("    { u32 ea = ", out);
    if (in->rA || (flags & MEM_UPDATE))
        fprintf(out, "r[%u] + ", in->rA);
    if (flags & MEM_INDEXED)
        fprintf(out, "r[%u];\n", in->rB);
    else
        fprintf(out, "%s;\n", immediate);
}

static const char* timing_arguments(NativeAccess access) {
    return access == NATIVE_FLAT ? "DR_NATIVE_CHECKED, work" : access == NATIVE_CHECKED ? "true, work" : "false, 0";
}

static void emit_memory(FILE* out, const PPCInst* in, NativeAccess checked, IntegerMemory op,
                        const char* immediate,const NativeRegisters* regs) {
    emit_address(out, in, op.flags, immediate);
    if(checked || regs->in_window)emit_address_guard(out,in,regs,"ea",op.bytes,(op.flags&MEM_STORE)!=0);
    const char* swap = op.bytes == 4 ? "dr_native_swap32" : "dr_native_swap16";
    const bool reversed = (op.flags & MEM_REVERSED) != 0;
    if (op.flags & MEM_STORE) {
        if (reversed)
            fprintf(out, "    u32 value = %s(r[%u]);\n", swap, in->rS);
        else
            fprintf(out, "    u32 value = r[%u];\n", in->rS);
        if(regs->guarded_addresses && (checked || regs->in_window))
            fprintf(out,"    dr_native_cell_write(cpu,cell,ea,0,%u,value,work);\n",op.bytes);
        else
            fprintf(out,"    dr_native_memory_write(cpu,mem,ea,%u,value,%s);\n",
                    op.bytes,timing_arguments(checked));
    } else {
        if(regs->guarded_addresses && (checked || regs->in_window))
            fprintf(out,"    u32 value=dr_native_cell_read(cpu,cell,ea,0,%u,work);\n",op.bytes);
        else
            fprintf(out,"    u32 value = dr_native_memory_read(cpu,mem,ea,%u,%s);\n",
                    op.bytes,timing_arguments(checked));
        if (reversed)
            fprintf(out, "    value = %s(value);\n", swap);
        fprintf(out, "    r[%u] = %svalue;\n", in->rD, (op.flags & MEM_SIGNED) ? "(u32)(s32)(s16)" : "");
    }
    if (op.flags & MEM_UPDATE)
        fprintf(out, "    r[%u] = ea;\n", in->rA);
    fputs("    }\n", out);
}

static void emit_multi_memory(FILE* out, const PPCInst* in, NativeAccess checked, const char* immediate,const NativeRegisters* regs) {
    const bool store = in->op == PPC_OP_STMW;
    emit_address(out, in, 0, immediate);
    const unsigned first = store ? in->rS : in->rD;
    if(checked || regs->in_window)emit_address_guard(out,in,regs,"ea",(32u-first)*4u,store);
    for (unsigned reg = first; reg < 32; ++reg) {
        const unsigned offset = (reg - first)*4u;
        if(regs->guarded_addresses && (checked || regs->in_window)) {
            if(store)fprintf(out,"    dr_native_cell_write(cpu,cell,ea,%uu,4,r[%u],work);\n",offset,reg);
            else fprintf(out,"    r[%u]=dr_native_cell_read(cpu,cell,ea,%uu,4,work);\n",reg,offset);
        } else if (store)
            fprintf(out, "    dr_native_memory_write(cpu,mem,ea+%uu,4,r[%u],%s);\n",
                    offset, reg, timing_arguments(checked));
        else
            fprintf(out, "    r[%u] = dr_native_memory_read(cpu,mem,ea+%uu,4,%s);\n",
                    reg, offset, timing_arguments(checked));
    }
    fputs("    }\n", out);
}

static u32 rotate_mask(unsigned start, unsigned end) {
    const u32 low = ~0u >> start;
    const u32 high = ~0u << (31u-end);
    return start <= end ? low & high : low | high;
}

static void emit_carry_arithmetic(FILE* out, const PPCInst* in, const char* immediate) {
    char left[32], right[64];
    const char* carry = "0";
    bool record_carry = true;
    snprintf(left, sizeof(left), "r[%u]", in->rA);
    snprintf(right, sizeof(right), "r[%u]", in->rB);
    switch (in->op) {
    case PPC_OP_ADDIC: case PPC_OP_ADDIC_DOT:
        snprintf(right, sizeof(right), "%s", immediate);
        break;
    case PPC_OP_ADDO:
        record_carry = false;
        break;
    case PPC_OP_ADDE: case PPC_OP_ADDEO:
        carry = "((xer >> 29) & 1u)";
        break;
    case PPC_OP_ADDME: case PPC_OP_ADDMEO: case PPC_OP_ADDZE: case PPC_OP_ADDZEO:
        snprintf(right, sizeof(right), "%s", in->op == PPC_OP_ADDME || in->op == PPC_OP_ADDMEO ? "~0u" : "0");
        carry = "((xer >> 29) & 1u)";
        break;
    case PPC_OP_SUBFIC: case PPC_OP_SUBFO: case PPC_OP_SUBFC: case PPC_OP_SUBFCO:
    case PPC_OP_SUBFE: case PPC_OP_SUBFEO: case PPC_OP_SUBFME: case PPC_OP_SUBFMEO:
    case PPC_OP_SUBFZE: case PPC_OP_SUBFZEO: case PPC_OP_NEG: case PPC_OP_NEGO:
        snprintf(left, sizeof(left), "~r[%u]", in->rA);
        carry = "1";
        switch (in->op) {
        case PPC_OP_SUBFIC:
            snprintf(right, sizeof(right), "%s", immediate); break;
        case PPC_OP_NEG: case PPC_OP_NEGO:
            snprintf(right, sizeof(right), "0");
            record_carry = false; break;
        case PPC_OP_SUBFO:
            record_carry = false; break;
        case PPC_OP_SUBFE: case PPC_OP_SUBFEO:
            carry = "((xer >> 29) & 1u)"; break;
        case PPC_OP_SUBFME: case PPC_OP_SUBFMEO: case PPC_OP_SUBFZE: case PPC_OP_SUBFZEO:
            snprintf(right, sizeof(right), "%s",
                     in->op == PPC_OP_SUBFME || in->op == PPC_OP_SUBFMEO ? "~0u" : "0");
            carry = "((xer >> 29) & 1u)"; break;
        default: break;
        }
        break;
    default:
        break;
    }
    fprintf(out, "    r[%u] = dr_native_add(%s, %s, %s, &xer, %u, %u);\n",
            in->rD, left, right, carry, record_carry, in->oe);
    emit_record(out, in->rc || in->op == PPC_OP_ADDIC_DOT, in->rD);
}

static void emit_system(FILE* out, const PPCInst* in, const char* operation, bool writing,
                        const NativeRegisters* regs) {
    if (regs->lean) emit_operation_state(out,in,regs);
    else emit_clock_publish(out);
    fprintf(out, "    if (!cpu->system) dr_native_fault(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), 0x%08Xu);\n", in->address, in->raw);
    if (writing)
        fprintf(out, "    (void)cpu->system(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), %s, %uu, r[%u]);\n",
                in->address, operation, in->spr, in->rS);
    else
        fprintf(out, "    { u32 value = cpu->system(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), %s, %uu, 0);\n",
                in->address, operation, in->spr);
    emit_clock_reload(out);
    if (regs->lean)
        fputs("    cpu->unretired=0u;\n",out);
    if (!writing)
        fprintf(out, "    r[%u] = value; }\n", in->rD);
    fputs("    fp_ready=false;\n",out);
}

static void emit_storage_effect(FILE* out, const PPCInst* in, const char* operation, bool indexed, const NativeRegisters* regs) {
    if (indexed)
        emit_address(out, in, MEM_INDEXED, NULL);
    const bool context = in->op == PPC_OP_SC || in->op == PPC_OP_ICBI;
    if (context) emit_publish(out,regs);
    else if (regs->lean) emit_operation_state(out,in,regs);
    else emit_clock_publish(out);
    fprintf(out, "    if (!cpu->system) dr_native_fault(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), 0x%08Xu);\n", in->address, in->raw);
    fprintf(out, "    (void)cpu->system(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), %s, 0, %s);\n", in->address, operation,
            indexed ? "ea" : "0");
    if (context) emit_reload(out,regs);
    else emit_clock_reload(out);
    if (regs->lean && !context)
        fputs("    cpu->unretired=0u;\n",out);
    if (indexed)
        fputs("    }\n", out);
}

static void emit_save_restore(FILE* out, const DrNativeSymbol* helper, NativeAccess checked, const NativeRegisters* regs);
static void emit_local_switch(FILE* out, u32 pc, const u32* targets, size_t count, const NativeRegisters* regs);
#include "native_function_fp_emit.inc"
#include "native_function_flat_emit.inc"

static void emit_body(FILE* out, const PPCInst* in, NativeAccess checked, const NativeRegisters* regs,
                      const DrNativeRelocation* relocation) {
    char immediate[64];
    if (relocation)
        snprintf(immediate, sizeof(immediate), "(u32)(s32)(s16)DR_NATIVE_OPERAND(%u)", relocation->operand);
    else
        snprintf(immediate, sizeof(immediate), "0x%08Xu", (u32)(s32)in->simm);
    if (regs->flat && emit_flat_body(out, in, regs))
        return;
    if (native_fp_op(in->op)) {
        if(!regs->in_window)emit_fp_check(out,in,regs);
        if(emit_float(out,in,checked,immediate,regs))return;
    }
    const IntegerMemory memory = integer_memory[in->op];
    if (memory.bytes) {
        emit_memory(out, in, checked, memory, immediate,regs);
        return;
    }
    switch (in->op) {
    case PPC_OP_ADDI: case PPC_OP_ADDIS: {
        fprintf(out, "    r[%u] = ", in->rD);
        if (in->rA)
            fprintf(out, "r[%u] + ", in->rA);
        if (in->op == PPC_OP_ADDIS)
            fprintf(out, "(%s << 16);\n", immediate);
        else
            fprintf(out, "%s;\n", immediate);
        return;
    }
    case PPC_OP_ADD: case PPC_OP_SUBF:
        if (in->op == PPC_OP_ADD)
            fprintf(out, "    r[%u] = r[%u] + r[%u];\n", in->rD, in->rA, in->rB);
        else
            fprintf(out, "    r[%u] = r[%u] - r[%u];\n", in->rD, in->rB, in->rA);
        emit_record(out, in->rc, in->rD);
        return;
    case PPC_OP_ADDIC: case PPC_OP_ADDIC_DOT: case PPC_OP_SUBFIC:
    case PPC_OP_ADDO: case PPC_OP_ADDC: case PPC_OP_ADDCO: case PPC_OP_ADDE: case PPC_OP_ADDEO:
    case PPC_OP_ADDME: case PPC_OP_ADDMEO: case PPC_OP_ADDZE: case PPC_OP_ADDZEO:
    case PPC_OP_SUBFO: case PPC_OP_SUBFC: case PPC_OP_SUBFCO: case PPC_OP_SUBFE: case PPC_OP_SUBFEO:
    case PPC_OP_SUBFME: case PPC_OP_SUBFMEO: case PPC_OP_SUBFZE: case PPC_OP_SUBFZEO:
    case PPC_OP_NEG: case PPC_OP_NEGO:
        emit_carry_arithmetic(out, in, immediate);
        return;
    case PPC_OP_OR: case PPC_OP_AND: case PPC_OP_XOR:
    case PPC_OP_NAND: case PPC_OP_NOR: case PPC_OP_EQV: case PPC_OP_ANDC: case PPC_OP_ORC: {
        static const char* const ops[PPC_OP_COUNT] = {
            [PPC_OP_OR] = "|", [PPC_OP_AND] = "&", [PPC_OP_XOR] = "^",
            [PPC_OP_NOR] = "|", [PPC_OP_NAND] = "&", [PPC_OP_EQV] = "^",
            [PPC_OP_ORC] = "| ~", [PPC_OP_ANDC] = "& ~",
        };
        const bool invert = in->op == PPC_OP_NAND || in->op == PPC_OP_NOR || in->op == PPC_OP_EQV;
        fprintf(out, "    r[%u] = %s(r[%u] %s r[%u]);\n", in->rA,
                invert ? "~" : "", in->rS, ops[in->op], in->rB);
        emit_record(out, in->rc, in->rA);
        return;
    }
    case PPC_OP_ANDI: case PPC_OP_ANDIS:
        fprintf(out, "    r[%u] = r[%u] & 0x%08Xu;\n", in->rA, in->rS,
                (u32)in->uimm << (in->op == PPC_OP_ANDIS ? 16 : 0));
        emit_record(out, true, in->rA);
        return;
    case PPC_OP_RLWINM: case PPC_OP_RLWNM: case PPC_OP_RLWIMI: {
        const u32 mask = rotate_mask(in->mb, in->me);
        fprintf(out, "    r[%u] = ", in->rA);
        if (in->op == PPC_OP_RLWIMI)
            fprintf(out, "(r[%u] & 0x%08Xu) | ", in->rA, ~mask);
        fprintf(out, "(dr_native_rotate_left(r[%u], ", in->rS);
        if (in->op == PPC_OP_RLWNM)
            fprintf(out, "r[%u]", in->rB);
        else
            fprintf(out, "%u", in->sh);
        fprintf(out, ") & 0x%08Xu);\n", mask);
        emit_record(out, in->rc, in->rA);
        return;
    }
    case PPC_OP_SLW: case PPC_OP_SRW:
        fprintf(out, "    r[%u] = (r[%u] & 32u) ? 0u : r[%u] %s (r[%u] & 31u);\n",
                in->rA, in->rB, in->rS, in->op == PPC_OP_SLW ? "<<" : ">>", in->rB);
        emit_record(out, in->rc, in->rA);
        return;
    case PPC_OP_SRAWI: case PPC_OP_SRAW:
        fprintf(out, "    r[%u] = dr_native_shift_signed(r[%u], ", in->rA, in->rS);
        if (in->op == PPC_OP_SRAWI)
            fprintf(out, "%u", in->sh);
        else
            fprintf(out, "r[%u]", in->rB);
        fputs(", &xer);\n", out);
        emit_record(out, in->rc, in->rA);
        return;
    case PPC_OP_CNTLZW: case PPC_OP_EXTSB: case PPC_OP_EXTSH: {
        const char* op = in->op == PPC_OP_CNTLZW ? "dr_native_clz"
                         : in->op == PPC_OP_EXTSB ? "(u32)(s32)(s8)" : "(u32)(s32)(s16)";
        fprintf(out, "    r[%u] = %s(r[%u]);\n", in->rA, op, in->rS);
        emit_record(out, in->rc, in->rA);
        return;
    }
    case PPC_OP_MULLI:
        fprintf(out, "    r[%u] = r[%u] * 0x%08Xu;\n", in->rD, in->rA, (u32)(s32)in->simm);
        return;
    case PPC_OP_MULLW: case PPC_OP_MULLWO:
        fprintf(out, "    { s64 product = (s64)(s32)r[%u] * (s32)r[%u];\n"
                     "    r[%u] = (u32)product;\n", in->rA, in->rB, in->rD);
        if (in->oe)
            fputs("    xer = (xer & ~0x40000000u) | ((product > INT32_MAX || product < INT32_MIN) ? 0xc0000000u : 0);\n", out);
        fputs("    }\n", out);
        emit_record(out, in->rc, in->rD);
        return;
    case PPC_OP_MULHW: case PPC_OP_MULHWU:
        fprintf(out, in->op == PPC_OP_MULHW ? "    r[%u] = (u32)((u64)((s64)(s32)r[%u] * (s32)r[%u]) >> 32);\n"
                                          : "    r[%u] = (u32)(((u64)r[%u] * r[%u]) >> 32);\n",
                in->rD, in->rA, in->rB);
        emit_record(out, in->rc, in->rD);
        return;
    case PPC_OP_DIVW: case PPC_OP_DIVWO: case PPC_OP_DIVWU: case PPC_OP_DIVWUO:
        fprintf(out, "    r[%u] = dr_native_divide(r[%u], r[%u], %u, %u, &xer);\n",
                in->rD, in->rA, in->rB, in->op == PPC_OP_DIVW || in->op == PPC_OP_DIVWO, in->oe);
        emit_record(out, in->rc, in->rD);
        return;
    case PPC_OP_ORI: case PPC_OP_ORIS: case PPC_OP_XORI: case PPC_OP_XORIS: {
        if(relocation) {
            fprintf(out,"    r[%u] = r[%u] | (DR_NATIVE_OPERAND(%u) & 0xffffu);\n",
                    in->rA,in->rS,relocation->operand);
            return;
        }
        const bool upper = in->op == PPC_OP_ORIS || in->op == PPC_OP_XORIS;
        const bool xored = in->op == PPC_OP_XORI || in->op == PPC_OP_XORIS;
        fprintf(out, "    r[%u] = r[%u] %c 0x%08Xu;\n", in->rA, in->rS, xored ? '^' : '|',
                (u32)in->uimm << (upper ? 16 : 0));
        return;
    }
    case PPC_OP_CMPI: case PPC_OP_CMPLI: case PPC_OP_CMP: case PPC_OP_CMPL:
        emit_cmp(out, in, in->op == PPC_OP_CMPI || in->op == PPC_OP_CMPLI,
                 in->op == PPC_OP_CMPI || in->op == PPC_OP_CMP);
        return;
    case PPC_OP_CRAND: case PPC_OP_CRANDC: case PPC_OP_CREQV: case PPC_OP_CRNAND:
    case PPC_OP_CRNOR: case PPC_OP_CROR: case PPC_OP_CRORC: case PPC_OP_CRXOR: {
        static const char* const expressions[PPC_OP_COUNT] = {
            [PPC_OP_CRAND] = "a & b", [PPC_OP_CRANDC] = "a & ~b",
            [PPC_OP_CREQV] = "~(a ^ b)", [PPC_OP_CRNAND] = "~(a & b)",
            [PPC_OP_CRNOR] = "~(a | b)", [PPC_OP_CROR] = "a | b",
            [PPC_OP_CRORC] = "a | ~b", [PPC_OP_CRXOR] = "a ^ b",
        };
        const unsigned bit = 31u-in->rD;
        fprintf(out, "    { u32 a = cr >> %u, b = cr >> %u;\n"
                     "    cr = (cr & 0x%08Xu) | (((%s) & 1u) << %u); }\n",
                31u-in->rA, 31u-in->rB, ~(1u << bit), expressions[in->op], bit);
        return;
    }
    case PPC_OP_MCRF: case PPC_OP_MCRXR: {
        const bool from_xer = in->op == PPC_OP_MCRXR;
        const unsigned dst = 28u-4u*in->crfD;
        const unsigned src = from_xer ? 28u : 28u-4u*in->crfS;
        fprintf(out, "    cr = (cr & 0x%08Xu) | (((%s >> %u) & 15u) << %u);\n",
                ~(15u << dst), from_xer ? "xer" : "cr", src, dst);
        if (from_xer)
            fputs("    xer &= 0x1fffffffu;\n", out);
        return;
    }
    case PPC_OP_MFCR:
        fprintf(out, "    r[%u] = cr;\n", in->rD);
        return;
    case PPC_OP_MTCRF: {
        u32 mask = 0;
        for (unsigned field = 0; field < 8; ++field) {
            if (in->crm & (0x80u >> field))
                mask |= 15u << (28u-4u*field);
        }
        if (mask)
            fprintf(out, "    cr = (cr & 0x%08Xu) | (r[%u] & 0x%08Xu);\n",
                    ~mask, in->rS, mask);
        return;
    }
    case PPC_OP_MFSPR: case PPC_OP_MTSPR: {
        const char* reg = in->spr == 8 ? "lr" : in->spr == 9 ? "ctr" : in->spr == 1 ? "xer" : NULL;
        if (!reg) {
            const bool writing = in->op == PPC_OP_MTSPR;
            emit_system(out, in, writing ? "DR_NATIVE_SPR_WRITE" : "DR_NATIVE_SPR_READ", writing, regs);
        } else if (in->op == PPC_OP_MFSPR)
            fprintf(out, "    r[%u] = %s;\n", in->rD, reg);
        else
            fprintf(out, "    %s = r[%u];\n", reg, in->rS);
        return;
    }
    case PPC_OP_MFTB:
        emit_system(out, in, "DR_NATIVE_TB_READ", false, regs); return;
    case PPC_OP_MFMSR:
        emit_system(out, in, "DR_NATIVE_MSR_READ", false, regs); return;
    case PPC_OP_MTMSR:
        emit_system(out, in, "DR_NATIVE_MSR_WRITE", true, regs); return;
    case PPC_OP_SYNC: case PPC_OP_EIEIO: case PPC_OP_ISYNC: case PPC_OP_TLBSYNC:
        emit_storage_effect(out, in, "DR_NATIVE_FENCE", false, regs); return;
    case PPC_OP_DCBST:
        emit_storage_effect(out, in, "DR_NATIVE_DC_STORE", true, regs); return;
    case PPC_OP_DCBF:
        emit_storage_effect(out, in, "DR_NATIVE_DC_FLUSH", true, regs); return;
    case PPC_OP_DCBI:
        emit_storage_effect(out, in, "DR_NATIVE_DC_INVALIDATE", true, regs); return;
    case PPC_OP_ICBI:
        emit_storage_effect(out, in, "DR_NATIVE_IC_INVALIDATE", true, regs); return;
    case PPC_OP_DCBZ:
        emit_storage_effect(out, in, "DR_NATIVE_DC_ZERO", true, regs); return;
    case PPC_OP_DCBZ_L:
        emit_storage_effect(out, in, "DR_NATIVE_LC_ZERO", true, regs); return;
    case PPC_OP_DCBT: case PPC_OP_DCBTST:
        return; /* Native RAM has no observable prefetch state. */
    case PPC_OP_SC:
        emit_storage_effect(out, in, "DR_NATIVE_SYSTEM_CALL", false, regs); return;
    case PPC_OP_RFI:
        fputs("    {\n", out);
        emit_publish(out,regs);
        fprintf(out, "    if (!cpu->system) dr_native_fault(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), 0x%08Xu);\n"
                     "    u32 target = cpu->system(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), DR_NATIVE_RFI, 0, 0);\n",
                in->address,in->raw,in->address);
        emit_resume_check(out,regs);
        fprintf(out,"    if (target) dr_native_linked(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), target)(cpu, mem);\n",in->address);
        emit_resume_check(out,regs);
        fputs("    return; }\n",out);
        return;
    case PPC_OP_LMW: case PPC_OP_STMW:
        emit_multi_memory(out, in, checked, immediate,regs);
        return;
    default:
        break;
    }
    emit_fault(out, in,regs);
}

static void emit_operation_state(FILE* out,const PPCInst* in,const NativeRegisters* regs) {
    emit_publish(out,regs);
    fprintf(out,"    cpu->instruction_pc=DR_NATIVE_GUEST_PC(0x%08Xu); cpu->unretired=%uu;\n",
            in->address,regs->remaining_cycles);
    if(regs->guarded_addresses)
        fprintf(out,"    cpu->unretired_instructions=%uu;\n",regs->remaining_instructions);
}

#include "native_function_stack_emit.inc"

static void emit_local_switch(FILE* out, u32 pc, const u32* targets, size_t count, const NativeRegisters* regs) {
    if (!count)
        return;
    fputs("    switch (DR_NATIVE_CANONICAL_PC(target)) {\n", out);
    for (size_t i = 0; i < count; ++i) {
        const u32 target = targets[i];
        fprintf(out, "    case 0x%08Xu:\n", target);
        if (target <= pc)
            emit_fuel_check(out, target, regs);
        fprintf(out, "        goto loc_%08X;\n", target);
    }
    fputs("    }\n", out);
}

static void emit_save_restore(FILE* out, const DrNativeSymbol* helper, NativeAccess checked, const NativeRegisters* regs) {
    /* The caller admitted the whole spill as `cell` at `save_ea`. */
    const bool admitted = regs->guarded_addresses;
    const char* whole = regs->host_atomics ? "whole_" : "";
    const bool fp = helper->kind == DR_NATIVE_SAVE_FPR || helper->kind == DR_NATIVE_RESTORE_FPR;
    const bool save = helper->kind == DR_NATIVE_SAVE_GPR || helper->kind == DR_NATIVE_SAVE_FPR;
    const unsigned width = fp ? 8u : 4u;
    const unsigned count = 32u-helper->first_register;
    const PPCOpcode operation = fp ? (save ? PPC_OP_STFD : PPC_OP_LFD) :
                                    (save ? PPC_OP_STW : PPC_OP_LWZ);
    const u32 cost = count*dr_ppc_num_cycles(operation)+dr_ppc_num_cycles(PPC_OP_BCLR);
    fprintf(out, "    work += %uu;\n", cost);
    if (!regs->lean || admitted)
        fprintf(out, "    cpu->instructions += %uu;\n", count+1u);
    for (unsigned reg = helper->first_register; reg < 32; ++reg) {
        const unsigned distance = (32u-reg)*width;
        if(admitted) {
            const unsigned at=(reg-helper->first_register)*width;
            if(fp && save)
                fprintf(out,"    dr_native_cell_store_double(cpu,cell,save_ea,%uu,f[%u].lane[0],work);\n",at,reg);
            else if(fp)
                fprintf(out,"    f[%u].lane[0]=dr_native_cell_load_double(cpu,cell,save_ea,%uu,work);\n",reg,at);
            else if(save)
                fprintf(out,"    dr_native_cell_write(cpu,cell,save_ea,%uu,4,r[%u],work);\n",at,reg);
            else
                fprintf(out,"    r[%u]=dr_native_cell_read(cpu,cell,save_ea,%uu,4,work);\n",reg,at);
        } else if (fp && save)
            fprintf(out, "    dr_native_store_%sdouble(cpu,mem,r[11]-%uu,f[%u].lane[0],%s);\n",
                    whole, distance, reg, timing_arguments(checked));
        else if (fp)
            fprintf(out, "    f[%u].lane[0] = dr_native_load_%sdouble(cpu,mem,r[11]-%uu,%s);\n",
                    reg, whole, distance, timing_arguments(checked));
        else if (save)
            fprintf(out, "    dr_native_memory_write(cpu,mem,r[11]-%uu,4,r[%u],%s);\n",
                    distance, reg, timing_arguments(checked));
        else
            fprintf(out, "    r[%u] = dr_native_memory_read(cpu,mem,r[11]-%uu,4,%s);\n",
                    reg, distance, timing_arguments(checked));
    }
}

static void emit_return(FILE* out,const PPCInst* in,DrNativeRelAction rel_action) {
    if(rel_action!=DR_NATIVE_REL_NO_TRANSITION) {
        fprintf(out,"    if (cpu->gpr[3]) {\n"
                    "        if (!cpu->rel_transition) dr_native_fault(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), module_header);\n"
                    "        cpu->rel_transition(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), module_header, %u);\n"
                    "    }\n",in->address,in->address,rel_action==DR_NATIVE_REL_LINK);
    }
    fputs("    return;\n",out);
}

static void emit_call_return_check(FILE* out,u32 site) {
    /* Returning from a guest context restore cannot resume this C caller.
     * Keep the callee's bank; publishing the caller's frame would undo it. */
    fprintf(out,"    if (DR_NATIVE_UNLIKELY((cpu->lr & ~3u) != DR_NATIVE_GUEST_PC(0x%08Xu))) {\n"
                "        cpu->frame=NULL; cpu->unretired=0;\n"
                "        dr_native_miss(cpu,DR_NATIVE_GUEST_PC(0x%08Xu),cpu->lr & ~3u,DR_NATIVE_MISS_RETURN);\n"
                "    }\n",site+4u,site);
}

static void emit_transfer(FILE* out, const PPCInst* in, DrNativeTransfer edge,
                          const DrNativeEmission* emission, const NativeRegisters* regs,
                          const u32* returns, size_t return_count) {
    /* Retry an unbound branch before LR or the conditional CTR update. */
    if(edge.kind==DR_NATIVE_UNBOUND) {
        emit_fault(out,in,regs);
        return;
    }
    if(edge.kind==DR_NATIVE_SAVE_RESTORE && fpr_helper(edge.symbol))emit_fp_check(out,in,regs);
    if(regs->guarded_addresses && edge.kind==DR_NATIVE_SAVE_RESTORE) {
        const DrNativeSymbol* helper=edge.symbol;
        const unsigned bytes=(32u-helper->first_register)*(fpr_helper(helper)?8u:4u);
        fprintf(out,"    { const u32 save_ea=r[11]-%uu;\n",bytes);
        emit_address_guard(out,in,regs,"save_ea",bytes,
            helper->kind==DR_NATIVE_SAVE_GPR || helper->kind==DR_NATIVE_SAVE_FPR);
    }
    const bool conditional = in->op != PPC_OP_B && in->bo != 20u;
    const bool indirect = edge.kind == DR_NATIVE_BRANCH_INDIRECT || edge.kind == DR_NATIVE_CALL_INDIRECT ||
                          (edge.kind == DR_NATIVE_RETURN && return_count);
    if (indirect)
        fprintf(out, "    { u32 target = %s & ~3u;\n", in->op == PPC_OP_BCLR ? "lr" : "ctr");
    if (in->lk)
        fprintf(out, "    lr = DR_NATIVE_GUEST_PC(0x%08Xu);\n", in->address + 4u);
    if (conditional)
        fprintf(out, "    if (dr_native_cond(cr, &ctr, %u, %u)) {\n", in->bo, in->bi);
    switch (edge.kind) {
    case DR_NATIVE_CAPTURE_PC:
        break;
    case DR_NATIVE_CALL_INTERIOR: case DR_NATIVE_BRANCH_LOCAL:
        if (edge.local_back_edge)
            emit_fuel_check(out, edge.target, regs);
        fprintf(out, "    goto loc_%08X;\n", edge.target);
        break;
    case DR_NATIVE_BRANCH_FUNCTION: case DR_NATIVE_CALL_FUNCTION:
        if(in->address==emission->thread_save_site) {
            fputs("    { const u32 context = r[3];\n",out);
        }
        fprintf(out, "    { extern void dr_native_%08X(DrNativeCpu*, u8*);\n", edge.target);
        emit_publish(out,regs);
        if(in->address==emission->thp_call_site) {
            fprintf(out,"#ifdef GCNLLR_NATIVE_THP_VIDEO\n"
                        "    extern void dr_native_thp_video(DrNativeCpu*,u32);\n"
                        "    dr_native_thp_video(cpu,r[%u]);\n"
                        "#else\n",emission->thp_length_register);
            fprintf(out,"    dr_native_%08X(cpu, mem);\n#endif\n    }\n",edge.target);
        } else {
            fprintf(out, "    dr_native_%08X(cpu, mem); }\n", edge.target);
        }
        if(edge.kind==DR_NATIVE_CALL_FUNCTION || regs->saving_thread ||
           emission->rel_action!=DR_NATIVE_REL_NO_TRANSITION)
            emit_resume_check(out,regs);
        if(edge.kind==DR_NATIVE_CALL_FUNCTION)
            emit_call_return_check(out,in->address);
        if (edge.kind == DR_NATIVE_BRANCH_FUNCTION)
            emit_return(out,in,emission->rel_action);
        else
            emit_reload(out,regs);
        if(in->address==emission->thread_save_site) {
            fprintf(out,"    if (!cpu->thread_save) dr_native_fault(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), context);\n"
                        "    cpu->thread_save(cpu,context,DR_NATIVE_GUEST_PC(0x%08Xu),&saved_context,r);\n"
                        "    }\n",in->address,in->address+4u);
        }
        break;
    case DR_NATIVE_RETURN:
        /* An assembly helper can return within the current register frame.
         * Only known link addresses qualify. Other LR values leave normally. */
        emit_local_switch(out,in->address,returns,return_count,regs);
        emit_publish(out,regs);
        emit_return(out,in,emission->rel_action);
        break;
    case DR_NATIVE_SAVE_RESTORE:
        emit_save_restore(out, edge.symbol, emission->checked_memory, regs);
        if (!in->lk) {
            emit_publish(out,regs);
            emit_return(out,in,emission->rel_action);
        }
        break;
    case DR_NATIVE_BRANCH_INDIRECT: case DR_NATIVE_CALL_INDIRECT:
        if (edge.kind == DR_NATIVE_BRANCH_INDIRECT)
            emit_local_switch(out,in->address,emission->local_targets,emission->target_count,regs);
        emit_publish(out,regs);
        fprintf(out, "    dr_native_linked(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), target)(cpu, mem);\n", in->address);
        if(edge.kind==DR_NATIVE_CALL_INDIRECT || regs->saving_thread ||
           emission->rel_action!=DR_NATIVE_REL_NO_TRANSITION)
            emit_resume_check(out,regs);
        if(edge.kind==DR_NATIVE_CALL_INDIRECT)
            emit_call_return_check(out,in->address);
        if (edge.kind == DR_NATIVE_BRANCH_INDIRECT)
            emit_return(out,in,emission->rel_action);
        else
            emit_reload(out,regs);
        break;
    default:
        emit_fault(out, in,regs);
        break;
    }
    if (conditional)
        fputs("    }\n", out);
    if (indirect)
        fputs("    }\n", out);
    if(regs->guarded_addresses && edge.kind==DR_NATIVE_SAVE_RESTORE)
        fputs("    }\n",out);
}

static void emit_relocated_branch(FILE* out,const PPCInst* in,const DrNativeRelocation* relocation,
                                  const NativeRegisters* regs,NativeAccess checked) {
    if(fpr_helper(relocation->helper))emit_fp_check(out,in,regs);
    fprintf(out, "    { const u32 site = DR_NATIVE_GUEST_PC(0x%08Xu);\n"
                 "    const u32 displacement = DR_NATIVE_OPERAND(%u) & 0x03fffffcu;\n"
                 "    const u32 target = site + ((displacement ^ 0x02000000u) - 0x02000000u);\n",
            in->address, relocation->operand);
    if(regs->guarded_addresses && relocation->helper) {
        const DrNativeSymbol* h=relocation->helper;
        const unsigned bytes=(32u-h->first_register)*(fpr_helper(h)?8u:4u);
        fprintf(out,"    const u32 save_ea=r[11]-%uu;\n",bytes);
        emit_address_guard(out,in,regs,"save_ea",bytes,
            h->kind==DR_NATIVE_SAVE_GPR || h->kind==DR_NATIVE_SAVE_FPR);
    }
    if (in->lk)
        fputs("    lr = site + 4u;\n", out);
    if(relocation->helper) {
        fprintf(out,"    if (target != 0x%08Xu) {\n",
                relocation->helper->address);
        emit_publish(out,regs);
        fputs("    dr_native_miss(cpu,site,target,DR_NATIVE_MISS_TARGET);\n    }\n",out);
        emit_save_restore(out,relocation->helper,checked,regs);
        fputs("    }\n",out);
        if(!in->lk) {
            emit_publish(out,regs);
            fputs("    return;\n",out);
        }
        return;
    }
    emit_publish(out,regs);
    fputs("    dr_native_linked(cpu, site, target)(cpu, mem); }\n", out);
    if(in->lk || regs->saving_thread)emit_resume_check(out,regs);
    if(in->lk)emit_call_return_check(out,in->address);
    if (in->lk)
        emit_reload(out,regs);
    else
        fputs("    return;\n", out);
}

static u32 native_register(unsigned reg) {
    return UINT32_C(1) << reg;
}

static void include_instruction_registers(NativeRegisters* regs, const PPCInst* in) {
    /* Decoded register operands are five-bit indices. For arithmetic, keeping
     * unused operand fields is conservative. Memory addresses are GPRs. */
    if (native_fp_op(in->op)) {
        regs->floating = true;
        /* Bodies of the flat ABI keep no status of results in FPSCR. */
        if (!regs->flat && (in->op == PPC_OP_MFFS ||
            (in->op == PPC_OP_MCRFS && (in->crfS == 3 || in->crfS == 4))))
            regs->reads_fprf = true;
        if (fp_memory[in->op]) {
            if (in->rA || (fp_memory[in->op] & MEM_UPDATE))
                regs->gpr |= native_register(in->rA);
            if (fp_memory[in->op] & MEM_INDEXED)
                regs->gpr |= native_register(in->rB);
            regs->fpr |= native_register((fp_memory[in->op] & MEM_STORE) ? in->rS : in->rD);
        } else {
            regs->fpr |= native_register(in->rD) | native_register(in->rS) |
                         native_register(in->rA) | native_register(in->rB) |
                         native_register(in->rC);
        }
    } else if (in->op == PPC_OP_LMW || in->op == PPC_OP_STMW) {
        regs->gpr |= native_register(in->rA) |
                     (UINT32_MAX << (in->op == PPC_OP_LMW ? in->rD : in->rS));
    } else if (regs->flat && (in->op == PPC_OP_LSWI || in->op == PPC_OP_STSWI)) {
        regs->gpr |= native_register(in->rA);
        for (unsigned i = 0; i < string_words(in); ++i)
            regs->gpr |= native_register(((in->op == PPC_OP_LSWI ? in->rD : in->rS) + i) & 31u);
    } else {
        regs->gpr |= native_register(in->rD) | native_register(in->rS) |
                     native_register(in->rA) | native_register(in->rB);
    }
}

static void include_spill_registers(NativeRegisters* regs, const DrNativeSymbol* helper) {
    regs->gpr |= native_register(11);
    const u32 spill = UINT32_MAX << helper->first_register;
    if (helper->kind == DR_NATIVE_SAVE_FPR || helper->kind == DR_NATIVE_RESTORE_FPR) {
        regs->floating = true;
        regs->fpr |= spill;
    } else {
        regs->gpr |= spill;
    }
}
#include "native_function_register_flow.inc"

/* One function for native_function_flat_abi.h. Analysis is the caller's. */
static void emit_flat_function(FILE* out, const DrNativeSymbols* symbols, const DrNativeSymbol* function,
                               const PPCInst* instructions, u32 count, const DrNativeEmission* emission,
                               NativeRegisters* regs, const NativeRegisterFlow* flow, const u8* leaders,
                               u8 label, const u32* points, size_t point_count) {
    const u32 entry = function->address;
    const char* suffix = regs->suffix;
    fprintf(out, "static void dr_native_body_%08X(DrNativeCpu* cpu, u8* mem, u32 start) {\n"
                 "    (void)mem;\n    u32 r[32], cr, lr, ctr, xer;\n    u64 work;\n", entry);
    if (regs->floating)
        fputs("    DrNativeFloat f[32];\n    u32 fpscr;\n    bool fp_ready;\n", out);
    fputs("    u32 leave_pc = 0, leave_left = 0; (void)leave_pc; (void)leave_left;\n", out);
    emit_flat_reload(out, regs);
    if (point_count) {
        fputs("    if (start) {\n    switch (DR_NATIVE_CANONICAL_PC(start)) {\n", out);
        for (size_t i = 0; i < point_count; ++i)
            fprintf(out, "    case 0x%08Xu: goto loc_%08X;\n", points[i], points[i]);
        fputs("    default: return;\n    }\n    }\n", out);
    } else {
        fputs("    (void)start;\n", out);
    }
    regs->dirty = 0;
    emit_flat_fuel_check(out, entry, regs);
    size_t next_relocation = 0;
    for (u32 i = 0; i < count; ++i) {
        const PPCInst* in = &instructions[i];
        regs->remaining_cycles = 0;
        for (u32 j = i; j < count && (j == i || !leaders[j]); ++j)
            regs->remaining_cycles += dr_ppc_num_cycles(instructions[j].op);
        regs->dirty = flow[i].reached ? flow[i].incoming | flow[i].writes : UINT64_MAX;
        if (leaders[i]) {
            if (leaders[i] & label)
                fprintf(out, "loc_%08X: ;\n", in->address);
            fprintf(out, "    work += %uu;\n", regs->remaining_cycles);
        }
        const DrNativeRelocation* relocation = NULL;
        if (next_relocation < emission->relocation_count &&
            emission->relocations[next_relocation].address == in->address) {
            relocation = &emission->relocations[next_relocation++];
            if (relocation->kind == DR_NATIVE_IMPORT24) {
                emit_flat_import(out, in, relocation->operand, regs);
                continue;
            }
            if (relocation->kind == DR_NATIVE_LOADED) {
                emit_flat_exit(out, in, regs);
                continue;
            }
        }
        const DrNativeTransfer edge = dr_native_transfer(symbols, function, in);
        if (edge.kind == DR_NATIVE_STRAIGHT_LINE)
            emit_body(out, in, NATIVE_FLAT, regs, relocation);
        else
            emit_flat_transfer(out, in, symbols, edge, emission, regs);
    }
    /* Falling off the end continues at the next guest address: a tail call when
     * a function starts there, else the base loop's. */
    const u32 next = entry + function->size;
    const DrNativeSymbol* follower = dr_native_symbol_at(symbols, next);
    regs->dirty = UINT64_MAX;
    emit_flat_publish(out, regs, 0);
    if (flow[count - 1u].reached && dr_native_falls_through(&instructions[count - 1u]) &&
        follower && follower->kind == DR_NATIVE_FUNCTION) {
        char callee[160];
        flat_callee(callee, sizeof(callee), next, suffix);
        fprintf(out, "    %s\n    return;\n", callee);
    } else {
        fprintf(out, "    cpu->state.pc = DR_NATIVE_GUEST_PC(0x%08Xu);\n    return;\n", next);
    }
    emit_flat_exit_block(out, regs);
    fprintf(out, "}\nvoid dr_native_%08X%s(DrNativeCpu* cpu, u8* mem) {\n"
                 "    if (DR_NATIVE_UNLIKELY(DR_NATIVE_GATE(%zu))) {\n"
                 "    cpu->state.pc = DR_NATIVE_GUEST_PC(0x%08Xu);\n"
                 "    cpu->divert(cpu, DR_NATIVE_GUEST_PC(0x%08Xu));\n    return;\n    }\n"
                 "    dr_native_body_%08X(cpu, mem, 0);\n}\n",
            entry, suffix, emission->index, entry, entry, entry);
    if (point_count) {
        fprintf(out, "static void dr_native_continue_%08X(DrNativeCpu* cpu, u8* mem) {\n"
                     "    dr_native_body_%08X(cpu, mem, cpu->state.pc);\n}\n"
                     "static const u32 dr_native_points_%08X[] = {", entry, entry, entry);
        for (size_t i = 0; i < point_count; ++i)
            fprintf(out, "%s0x%08Xu", i ? "," : "", points[i]);
        fprintf(out, "};\nconst DrNativeContinuations dr_native_continuations_%08X%s = "
                     "{dr_native_continue_%08X,%zu,dr_native_points_%08X};\n",
                entry, suffix, entry, point_count, entry);
    } else {
        fprintf(out, "const DrNativeContinuations dr_native_continuations_%08X%s = {0};\n", entry, suffix);
    }
}

bool dr_emit_native_function(FILE* out, const DrNativeSymbols* symbols,
                             const DrNativeSymbol* function, const PPCInst* instructions,
                             const DrNativeEmission* emission) {
    const u32 count = function->size / 4u;
    if (function->kind != DR_NATIVE_FUNCTION || count == 0 || !emission)
        return false;
    const u32* local_targets=emission->local_targets;
    const size_t target_count=emission->target_count;
    const DrNativeRelocation* relocations=emission->relocations;
    const size_t relocation_count=emission->relocation_count;
    const NativeAccess access=emission->flat ? NATIVE_FLAT : emission->checked_memory ? NATIVE_CHECKED : NATIVE_RAW;
    /* The flat ABI has fibers and gates in place of these single-title hooks. */
    if(emission->host_atomics && !emission->flat)return false;
    if(emission->flat && (emission->rel_action!=DR_NATIVE_REL_NO_TRANSITION || emission->observe_entry ||
       emission->observe_scope || emission->timebase_wait || emission->thread_save_site || emission->thp_call_site ||
       emission->guarded_addresses || emission->trace_module))
        return false;
    for(size_t i=0;i<relocation_count;++i) {
        const DrNativeRelocation* relocation=relocations+i;
        const u32 offset=relocation->address-function->address;
        if((offset&3u) || offset>=function->size ||
           (i && relocations[i-1].address>=relocation->address))return false;
        const PPCInst* in=instructions+offset/4u;
        const u32 primary=in->raw>>26;
        switch(relocation->kind) {
        case DR_NATIVE_ADDR16_LO:
            if((primary!=12u || !emission->flat) && primary!=13u && primary!=14u && primary!=24u && (primary<32u || primary>55u))return false;
            break;
        case DR_NATIVE_ADDR16_HI:
        case DR_NATIVE_ADDR16_HA:
            if(in->op!=PPC_OP_ADDIS)return false;
            break;
        case DR_NATIVE_REL24:
            if(in->op!=PPC_OP_B || (in->raw&2u))return false;
            if(relocation->helper && relocation->helper->kind<DR_NATIVE_SAVE_GPR)return false;
            if(emission->flat)return false; /* Resolved by the front end. */
            break;
        case DR_NATIVE_IMPORT24:
            if(in->op!=PPC_OP_B || (in->raw&2u) || !emission->flat)return false;
            break;
        case DR_NATIVE_LOADED:
            if(!emission->flat)return false;
            break;
        default:return false;
        }
    }
    enum { BLOCK_START = 1, BRANCH_TARGET = 2, ENTRY_POINT = 4 };
    u8* leaders = calloc(count, sizeof(*leaders));
    if (!leaders)
        return false;
    leaders[0] = BLOCK_START;
    for (size_t i = 0; i < target_count; ++i) {
        const u32 offset = local_targets[i] - function->address;
        if ((offset & 3u) || offset >= function->size ||
            (i && local_targets[i-1] >= local_targets[i])) {
            free(leaders);
            return false;
        }
        leaders[offset/4u] |= BLOCK_START | BRANCH_TARGET;
    }
    NativeFpSites fp_sites={0};
    NativeRegisters registers={.lean=emission->lean || emission->flat,.guarded_addresses=emission->guarded_addresses,.fp_sites=&fp_sites,
        .flat=emission->flat,.host_atomics=emission->host_atomics,.suffix=emission->symbol_suffix ? emission->symbol_suffix : ""};
    const NativeRegisters* regs=&registers;
    /* A guest call returns with complete published state. Its return point
     * is a native continuation entry unless the function has entry or exit
     * observers or a REL transition whose operand is captured at entry. */
    const bool continuable=emission->rel_action==DR_NATIVE_REL_NO_TRANSITION &&
        !emission->observe_entry && !emission->observe_scope;
    u32* points=calloc(count, 2 * sizeof(*points));
    if (!points) {
        free(leaders);
        return false;
    }
    size_t point_count=0;
    u32* returns=points+count;
    size_t return_count=0;
    bool local_calls=false;
    size_t next_relocation=0;
    for (u32 i = 0; i < count; ++i) {
        const PPCInst* in = &instructions[i];
        include_instruction_registers(&registers,in);
        /* An instruction-cache publication can leave native execution here.
         * Charge its block only through this instruction, with no future work
         * to undo after an earlier device observation. */
        if(in->op==PPC_OP_ICBI || (regs->guarded_addresses && in->op==PPC_OP_SC)) {
            leaders[i]|=BLOCK_START;
            if(i+1<count)leaders[i+1]|=BLOCK_START;
        }
        if (in->address != function->address + i*4u || in->embedded_data) {
            free(points);
            free(leaders);
            return false;
        }
        if(next_relocation<relocation_count && relocations[next_relocation].address==in->address) {
            const DrNativeRelocation* relocation=relocations+next_relocation++;
            if(relocation->kind==DR_NATIVE_REL24 || relocation->kind==DR_NATIVE_IMPORT24 || relocation->kind==DR_NATIVE_LOADED) {
                if(relocation->helper)include_spill_registers(&registers,relocation->helper);
                if(i+1<count)leaders[i+1]|=BLOCK_START;
                if(continuable && in->lk && !relocation->helper && i+1<count) {
                    leaders[i+1]|=BRANCH_TARGET|ENTRY_POINT;
                    points[point_count++]=in->address+4u;
                }
                continue;
            }
        }
        const DrNativeTransfer edge = dr_native_transfer(symbols, function, in);
        if (edge.kind == DR_NATIVE_SAVE_RESTORE)
            include_spill_registers(&registers,edge.symbol);
        /* The flat ABI hands a call into its own function to the base loop. */
        const bool local_call = edge.kind == DR_NATIVE_CALL_INTERIOR && !emission->flat;
        if (edge.kind == DR_NATIVE_BRANCH_LOCAL || local_call)
            leaders[(edge.target - function->address)/4u] |= BLOCK_START | BRANCH_TARGET;
        if (local_call) {
            local_calls=true;
            if (i+1 < count) {
                leaders[i+1] |= BRANCH_TARGET;
                returns[return_count++]=in->address+4u;
                if (continuable) points[point_count++]=in->address+4u;
            }
        }
        if (edge.kind != DR_NATIVE_STRAIGHT_LINE && i+1 < count)
            leaders[i+1] |= BLOCK_START;
        if (continuable && (edge.kind == DR_NATIVE_CALL_FUNCTION || edge.kind == DR_NATIVE_CALL_INDIRECT) &&
            in->lk && i+1 < count) {
            leaders[i+1] |= BRANCH_TARGET | ENTRY_POINT;
            points[point_count++] = in->address + 4u;
        }
        if (emission->flat) {
            if (edge.kind == DR_NATIVE_SAVE_RESTORE && !emission->symbol_gates) {
                free(points);
                free(leaders);
                return false;
            }
            /* A gated helper runs outside this body and returns behind the call. */
            if (edge.kind == DR_NATIVE_SAVE_RESTORE && in->lk && i+1 < count)
                leaders[i+1] |= BRANCH_TARGET | ENTRY_POINT;
            /* Every place that can call service can also be entered. */
            if (edge.kind == DR_NATIVE_BRANCH_LOCAL && edge.local_back_edge)
                leaders[(edge.target-function->address)/4u] |= ENTRY_POINT;
            if (edge.kind == DR_NATIVE_BRANCH_INDIRECT)
                for (size_t t = 0; t < target_count && local_targets[t] <= in->address; ++t)
                    leaders[(local_targets[t]-function->address)/4u] |= ENTRY_POINT;
            /* A call that leaves for the inside of a function returns here. */
            if (in->lk && i+1 < count && leaves_for_interior(emission, edge))
                leaders[i+1] |= BRANCH_TARGET | ENTRY_POINT;
        }
    }
    if (emission->flat) {
        /* The start too: there the gate and the deadline are not tested. */
        leaders[0] |= BRANCH_TARGET | ENTRY_POINT;
        for (u32 i = 0; emission->enter_anywhere && i < count; ++i)
            leaders[i] |= BLOCK_START | BRANCH_TARGET | ENTRY_POINT;
        for (size_t i = first_interior(emission, function->address);
             i < emission->interior_count && emission->interior[i] - function->address < function->size; ++i) {
            leaders[(emission->interior[i] - function->address)/4u] |= BLOCK_START | BRANCH_TARGET | ENTRY_POINT;
            emission->entered[i] = 1;
        }
        point_count=0;
        for (u32 i = 0; i < count; ++i)
            if (leaders[i] & ENTRY_POINT)
                points[point_count++] = function->address + i*4u;
    } else if (continuable && !relocation_count) {
        // A scheduler can be snapshotted in its idle loop. Its native
        // save token belongs to the old stack and cannot be reused, but
        // the loop back edge has published the full bank. Enter through
        // the normal reload, leaving token-based resume to live frames.
        const bool scheduler=emission->thread_save_site>=function->address &&
            emission->thread_save_site-function->address<function->size;
        /* Back edges publish architectural state before calling the service
         * routine. A returning interrupt can resume at that same block, even
         * after an intervening thread switch unwinds the native frame. Merge
         * with call returns in PC order for the continuation binary search. */
        for(size_t i=0;i<point_count;++i)
            leaders[(points[i]-function->address)/4u]|=ENTRY_POINT;
        for(u32 i=0;i<count;++i) {
            const DrNativeTransfer edge=dr_native_transfer(symbols,function,instructions+i);
            if(edge.local_back_edge)
                leaders[(edge.target-function->address)/4u]|=ENTRY_POINT;
        }
        if(!scheduler) {
            for(size_t i=0;i<target_count;++i)
                leaders[(local_targets[i]-function->address)/4u]|=ENTRY_POINT;
        }
        point_count=0;
        for(u32 i=1;i<count;++i) {
            if((leaders[i] & (BRANCH_TARGET|ENTRY_POINT))==(BRANCH_TARGET|ENTRY_POINT))
                points[point_count++]=function->address+i*4u;
            leaders[i]&=(u8)~ENTRY_POINT;
        }
    }
    const bool saving_thread=emission->thread_save_site>=function->address &&
        emission->thread_save_site-function->address<function->size;
    if (saving_thread) {
        const u32 resume_index=(emission->thread_save_site-function->address)/4u+1u;
        if(resume_index>=count) {
            free(points);
            free(leaders);
            return false;
        }
        leaders[resume_index]|=BLOCK_START|BRANCH_TARGET;
        registers.saving_thread=true;
        registers.gpr=UINT32_MAX;
        if (registers.floating)registers.fpr=UINT32_MAX;
    }
    if (emission->rel_action!=DR_NATIVE_REL_NO_TRANSITION)registers.gpr |= native_register(3);
    if (emission->timebase_wait)registers.gpr |= native_register(emission->wait_target_register);
    /* The ordinary dataflow graph has no LR edges back from local helpers.
     * Publish all touched registers in these functions, including on yields. */
    const bool conservative=saving_thread || local_calls;
    const bool saved_flow=regs->guarded_addresses && regs->lean && !conservative;
    NativeRegisterFlow* flow=conservative ? NULL :
        native_register_flow(symbols,function,instructions,count,emission,points,point_count,0);
    NativeRegisterFlow* saved=saved_flow ?
        native_register_flow(symbols,function,instructions,count,emission,points,point_count,NativeFprBase) : NULL;
    if((!conservative && !flow) || (saved_flow && !saved)) {
        free(flow);
        free(saved);
        free(points);
        free(leaders);
        return false;
    }
    if (registers.flat) {
        /* Only files that need them name the headers, so that the option changes no other. */
        bool reserves = false, doubles = false;
        for (u32 i = 0; registers.host_atomics && i < count; ++i) {
            const PPCOpcode op = instructions[i].op;
            reserves |= op == PPC_OP_LWARX || op == PPC_OP_STWCX;
            doubles |= (native_fp_op(op) && (fp_memory[op] & FP_DOUBLE)) ||
                       (flow[i].edge.kind == DR_NATIVE_SAVE_RESTORE && fpr_helper(flow[i].edge.symbol));
        }
        if (reserves)
            fputs("#include \"backend/native_function_flat_atomic.h\"\n", out);
        if (doubles)
            fputs("#include \"backend/native_function_flat_double.h\"\n", out);
        emit_flat_function(out,symbols,function,instructions,count,emission,&registers,flow,leaders,
                           BRANCH_TARGET,points,point_count);
        free(points);
        free(flow);
        free(leaders);
        return !fp_sites.failed && !ferror(out);
    }
    if (regs->reads_fprf)
        fputs("#include \"backend/native_fprf.h\"\n",out);
    registers.saved_dirty=saved ? 0 : UINT64_MAX;
    NativeRecoveries recoveries={0};
    if(saved_flow)registers.recoveries=&recoveries;
    fprintf(out,"static void dr_native_body_%08X(DrNativeCpu*,u8*);\n"
                "void dr_native_%08X(DrNativeCpu* cpu,u8* mem) {\n",function->address,function->address);
    if(!registers.lean)
        fputs("    DrNativeFrame* previous=cpu->frame;\n",out);
    if(regs->guarded_addresses)
        fprintf(out,"    if(DR_NATIVE_UNLIKELY(cpu->depth>=cpu->depth_limit))"
                    "dr_native_miss(cpu,DR_NATIVE_GUEST_PC(0x%08Xu),DR_NATIVE_GUEST_PC(0x%08Xu),DR_NATIVE_MISS_TARGET);\n"
                    "    ++cpu->depth;\n",function->address,function->address);
    fprintf(out,"    if(DR_NATIVE_UNLIKELY(cpu->enter!=NULL) && dr_native_enter_selected(cpu,DR_NATIVE_GUEST_PC(0x%08Xu))) {\n",
            function->address);
    if(regs->guarded_addresses)
        fprintf(out,"        if(dr_native_checked_entry(cpu,DR_NATIVE_GUEST_PC(0x%08Xu),mem)) { --cpu->depth; return; }\n",
                function->address);
    fprintf(out,"        cpu->enter(cpu,DR_NATIVE_GUEST_PC(0x%08Xu));\n    }\n",function->address);
    if(emission->trace_module)
        fprintf(out,"#if DR_NATIVE_TRACE_MODULES\n"
                    "    if(cpu->observe_entry)cpu->observe_entry(cpu,DR_NATIVE_GUEST_PC(0x%08Xu));\n"
                    "#endif\n",function->address);
    if(emission->observe_scope)
        fprintf(out,"    if(cpu->observe_entry)cpu->observe_entry(cpu,DR_NATIVE_GUEST_PC(0x%08Xu));\n",function->address);
    fprintf(out,"    dr_native_body_%08X(cpu,mem);\n",function->address);
    if(emission->trace_module)
        fprintf(out,"#if DR_NATIVE_TRACE_MODULES\n"
                    "    if(!cpu->resume && cpu->observe_entry)cpu->observe_entry(cpu,DR_NATIVE_GUEST_PC(0x%08Xu)|1u);\n"
                    "#endif\n",function->address);
    if(regs->guarded_addresses)fputs("    --cpu->depth;\n",out);
    if(!registers.lean)
        fputs("    cpu->frame=previous;\n",out);
    if(emission->observe_scope)
        fprintf(out,"    if (cpu->resume) return;\n"
                    "    if(cpu->observe_entry)cpu->observe_entry(cpu,DR_NATIVE_GUEST_PC(0x%08Xu)|1u);\n",function->address);
    fprintf(out,"}\nstatic void dr_native_body_%08X(DrNativeCpu* cpu, u8* mem) {\n",function->address);
    fputs("    (void)mem;\n    u32 r[32], cr, lr, ctr, xer;\n"
          "    u64 work;\n    bool fp_ready=false; (void)fp_ready;\n"
          "    u32 fp_pc=0, fp_cycles=0, fp_site=0, fp_suffix=0; (void)fp_suffix; (void)fp_pc; (void)fp_cycles; (void)fp_site;\n", out);
    if(regs->guarded_addresses)fputs("    u32 retry_pc=0; if(0)goto retry_memory;\n",out);
    if (regs->floating)
        fputs("    DrNativeFloat f[32];\n    u32 fpscr;\n",out);
    if(saving_thread) {
        fputs("    unsigned char saved_context;\n",out);
    }
    emit_reload(out,regs);
    if(!registers.lean) {
        fprintf(out,"    DrNativeFrame active={.gpr=r,.cr=&cr,.lr=&lr,.ctr=&ctr,.xer=&xer,"
                    ".work=&work,.gpr_mask=0x%08Xu,.fpr_mask=0x%08Xu,",
                regs->gpr,regs->floating?regs->fpr:0u);
        fputs(regs->floating?".fpr=f,.fpscr=&fpscr};\n":".fpr=NULL,.fpscr=NULL};\n",out);
        fputs("    cpu->frame=&active;\n",out);
    }
    /* A continuation entry has published complete state at a call return,
     * which the reload above has taken. Resume at that block. */
    if(point_count) {
        fputs("    if (cpu->continue_pc) {\n"
              "    const u32 start = cpu->continue_pc;\n"
              "    cpu->continue_pc = 0;\n"
              "    switch (DR_NATIVE_CANONICAL_PC(start)) {\n",out);
        for(size_t i=0;i<point_count;++i)
            fprintf(out,"    case 0x%08Xu: goto loc_%08X;\n",points[i],points[i]);
        fputs("    default: dr_native_miss(cpu,start,start,DR_NATIVE_MISS_TARGET);\n"
              "    }\n    }\n",out);
    }
    emit_fuel_check(out, function->address, regs);
    if(emission->rel_action!=DR_NATIVE_REL_NO_TRANSITION)
        fputs("    const u32 module_header = r[3];\n",out);
    if (emission->observe_entry) {
        fprintf(out, "    if (cpu->observe_entry) {\n"
                     "    cpu->observe_entry(cpu, DR_NATIVE_GUEST_PC(0x%08Xu));\n", function->address);
        emit_reload(out,regs);
        fputs("    }\n", out);
    }
    next_relocation=0;
    for (u32 i = 0; i < count; ++i) {
        const PPCInst* in = &instructions[i];
        registers.remaining_cycles=registers.remaining_instructions=0;
        for(u32 j=i;j<count && (j==i || !leaders[j]);++j) {
            registers.remaining_cycles+=dr_ppc_num_cycles(instructions[j].op);
            ++registers.remaining_instructions;
        }
        /* Recovery precedes the instruction, including writes to its own
         * destination. Unresolved entry edges retain the full live bank. */
        registers.incoming=flow && flow[i].reached ? flow[i].incoming : UINT64_MAX;
        registers.saved_incoming=saved && saved[i].reached ? saved[i].incoming : UINT64_MAX;
        registers.dirty=flow && flow[i].reached ? flow[i].incoming|flow[i].writes : UINT64_MAX;
        registers.saved_dirty=saved && saved[i].reached ?
            saved[i].incoming|saved[i].writes : UINT64_MAX;
        if (leaders[i]) {
            if (leaders[i] & BRANCH_TARGET)
                fprintf(out, "loc_%08X: ;\n", in->address);
            u32 cost = 0;
            for (u32 j = i; j < count && (j == i || !leaders[j]); ++j)
                cost += dr_ppc_num_cycles(instructions[j].op);
            fprintf(out, "    work += %uu;\n", cost);
            if(regs->guarded_addresses)
                fprintf(out,"    cpu->instructions+=%uu;\n",regs->remaining_instructions);
        }
        if(!registers.lean) {
            fprintf(out,"    cpu->instruction_pc=DR_NATIVE_GUEST_PC(0x%08Xu); ++cpu->instructions;\n",in->address);
            fprintf(out,"    active.remaining_cycles=%uu;\n",registers.remaining_cycles);
        }
        if(emission->timebase_wait && emission->timebase_wait==in->address) {
            emit_publish(out,regs);
            fprintf(out,"    if (!cpu->system) dr_native_fault(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), 0);\n"
                        "    (void)cpu->system(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), DR_NATIVE_WAIT_TB_LOW, 0, r[%u]);\n",
                    in->address,in->address,emission->wait_target_register);
            emit_resume_check(out,regs);
            emit_reload(out,regs);
        }
        const u32 relocation_pc=next_relocation<relocation_count ?
            relocations[next_relocation].address : UINT32_MAX;
        if(access==NATIVE_CHECKED) {
            const u32 after=emit_stack_span(out,instructions,leaders,i,count,
                relocation_pc,emission->timebase_wait,regs);
            if(after!=i) {
                i=after-1u;
                continue;
            }
        }
        const DrNativeRelocation* relocation=NULL;
        if(next_relocation<relocation_count && relocation_pc==in->address) {
            relocation=relocations+next_relocation++;
            if(relocation->kind==DR_NATIVE_REL24) {
                emit_relocated_branch(out,in,relocation,regs,access);
                continue;
            }
        }
        const DrNativeTransfer edge = dr_native_transfer(symbols, function, in);
        if (edge.kind == DR_NATIVE_STRAIGHT_LINE)
            emit_body(out, in, access, regs, relocation);
        else
            emit_transfer(out,in,edge,emission,regs,returns,return_count);
    }
    registers.remaining_cycles=0;
    /* The terminal fallthrough can follow a grouped lowering. Publish
     * every referenced value even if the group's first instruction had
     * a narrower mask. Recovery labels below have their own pre-effect sets. */
    if(regs->guarded_addresses)registers.dirty=registers.saved_dirty=UINT64_MAX;
    emit_publish(out,regs);
    fprintf(out, "    dr_native_miss(cpu,DR_NATIVE_GUEST_PC(0x%08Xu),DR_NATIVE_GUEST_PC(0x%08Xu),DR_NATIVE_MISS_TARGET);\n",
             function->address + function->size,
             function->address + function->size);
    if(regs->guarded_addresses) {
        emit_recoveries(out,regs);
        fputs("retry_memory: ;\n",out);
        if(regs->recoveries)fputs("    cpu->work=work;\n",out);
        else emit_publish(out,regs);
        fputs("    cpu->unretired=0; dr_native_miss(cpu,retry_pc,retry_pc,DR_NATIVE_MISS_INSTRUCTION);\n",out);
    }
    emit_fp_block(out,regs,&fp_sites);
    if (saving_thread) {
        fputs("dr_native_resume_thread: ;\n",out);
        if(!registers.lean)
            fputs("    cpu->frame=&active;\n",out);
        fputs("    cpu->resume = NULL;\n"
              "    if (cpu->resume_landed) cpu->resume_landed(cpu);\n",out);
        emit_reload(out,regs);
        fprintf(out,"    r[3]=1;\n    goto loc_%08X;\n",emission->thread_save_site+4u);
    }
    fputs("}\n",out);
    /* The catalog names every function's continuation set, empty or not. */
    if(point_count) {
        fprintf(out,"static void dr_native_continue_%08X(DrNativeCpu* cpu,u8* mem) {\n",function->address);
        if(!registers.lean)
            fputs("    DrNativeFrame* previous=cpu->frame;\n",out);
        fprintf(out,"    dr_native_body_%08X(cpu,mem);\n",function->address);
        if(!registers.lean)
            fputs("    cpu->frame=previous;\n",out);
        fprintf(out,"}\nstatic const u32 dr_native_points_%08X[] = {",function->address);
        for(size_t i=0;i<point_count;++i)
            fprintf(out,"%s0x%08Xu",i?",":"",points[i]);
        fprintf(out,"};\nconst DrNativeContinuations dr_native_continuations_%08X = "
                    "{dr_native_continue_%08X,%zu,dr_native_points_%08X};\n",
                function->address,function->address,point_count,function->address);
    } else {
        fprintf(out,"const DrNativeContinuations dr_native_continuations_%08X = {0};\n",function->address);
    }
    free(points);
    free(saved);
    free(flow);
    free(leaders);
    free(recoveries.entries);
    free(fp_sites.conditional);
    return !fp_sites.failed && !ferror(out);
}

bool dr_emit_native_function_bytes(FILE* out,const DrNativeSymbols* symbols,
                                   const DrNativeSymbol* function,const u8* code,
                                   const DrNativeEmission* emission) {
    const size_t count=function->size/4u;
    PPCInst* instructions=malloc(count*sizeof(*instructions));
    if(!instructions)return false;
    for(size_t i=0;i<count;++i) {
        const u8* p=code+i*4u;
        const u32 word=((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|p[3];
        instructions[i]=ppc_decode(word,function->address+(u32)(i*4u));
    }
    const bool emitted=dr_emit_native_function(out,symbols,function,instructions,emission);
    free(instructions);
    return emitted;
}
