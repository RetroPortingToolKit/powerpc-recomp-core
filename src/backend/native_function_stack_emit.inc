/* SPDX-License-Identifier: MIT */
typedef struct {
    s32 first, limit;
    unsigned accesses;
    bool writing;
} NativeStackSpan;

/* The address base and owner boundaries must remain stable. A pure
 * instruction between accesses cannot publish state or change the base. */
static bool stack_span_pure(const PPCInst* in,unsigned base) {
    if(native_fp_op(in->op))
        return !fp_memory[in->op];
    switch(in->op) {
    case PPC_OP_ADDI: case PPC_OP_ADDIS: case PPC_OP_ADD: case PPC_OP_SUBF:
    case PPC_OP_MFCR:
        return in->rD!=base;
    case PPC_OP_OR: case PPC_OP_XOR: case PPC_OP_AND:
    case PPC_OP_ORI: case PPC_OP_XORI: case PPC_OP_ANDI: case PPC_OP_ANDIS:
    case PPC_OP_RLWINM: case PPC_OP_RLWIMI:
        return in->rA!=base;
    case PPC_OP_MFSPR:
        return in->rD!=base && (in->spr==8u || in->spr==9u || in->spr==1u);
    case PPC_OP_MTSPR:
        return in->spr==8u || in->spr==9u || in->spr==1u;
    case PPC_OP_CMPI: case PPC_OP_CMPLI: case PPC_OP_CMP: case PPC_OP_CMPL:
        return true;
    default:
        return false;
    }
}

static bool stack_span_access(const PPCInst* in,NativeStackSpan* access,bool* changes_sp,
                              unsigned base,bool guarded) {
    if(in->rA!=base)
        return false;
    const IntegerMemory integer=integer_memory[in->op];
    const u16 fp=fp_memory[in->op];
    const bool multi=in->op==PPC_OP_LMW || in->op==PPC_OP_STMW;
    if((integer.flags&MEM_INDEXED) || (fp&MEM_INDEXED) || (!guarded && (fp&FP_QUANT)) ||
       (!integer.bytes && !fp && !multi))
        return false;
    const bool writing=(integer.flags&MEM_STORE) || (fp&MEM_STORE) || in->op==PPC_OP_STMW;
    const unsigned words=multi ? 32u-(writing ? in->rS : in->rD) : 1u;
    /* A quantized lane pair never needs more than eight bytes. A
     * conservative miss falls back to per-instruction admission. */
    const unsigned width=integer.bytes ? integer.bytes : (fp&(FP_QUANT|FP_DOUBLE)) ? 8u : 4u;
    *access=(NativeStackSpan){in->simm,in->simm+(s32)(words*width),words,writing};
    *changes_sp=((integer.flags|fp)&MEM_UPDATE) || (!writing && !fp && in->rD<=base &&
        (multi || in->rD==base));
    return true;
}

static u64 native_instruction_writes(const PPCInst* in,unsigned first);

static void emit_stack_instructions(FILE* out,const PPCInst* instructions,u32 start,u32 after,
                                    NativeAccess checked,const NativeRegisters* regs,s32 low,
                                    const NativeStackSpan* windows) {
    u32 remaining=regs->remaining_cycles;
    NativeRegisters step=*regs;
    for(u32 i=start;i<after;++i) {
        if(!regs->lean) {
            if(i!=start)fputs("    ++cpu->instructions;\n",out);
            fprintf(out,"    cpu->instruction_pc=DR_NATIVE_GUEST_PC(0x%08Xu); active.remaining_cycles=%uu;\n",
                    instructions[i].address,remaining);
        }
        /* A checked span can exit at any member. Each copy starts at the
         * same incoming join, and adds exactly its own preceding effects. */
        step.remaining_cycles=remaining;
        step.remaining_instructions=regs->remaining_instructions-(i-start);
        if(step.recoveries) {
            step.dirty=step.incoming|native_instruction_writes(&instructions[i],0);
            step.saved_dirty=step.saved_incoming|native_instruction_writes(&instructions[i],NativeFprBase);
        }
        if(step.in_window) {
            const s32 origin=windows && instructions[i].rA<32 ? windows[instructions[i].rA].first : low;
            step.window_offset=(unsigned)(instructions[i].simm-origin);
        }
        emit_body(out,instructions+i,checked,&step,NULL);
        step.incoming=step.dirty;
        step.saved_incoming=step.saved_dirty;
        remaining-=dr_ppc_num_cycles(instructions[i].op);
    }
}

/* A bounded, straight-line group may have independent input and output
 * bases. Use the same conservative write sets as register publication.
 * No operand is read early or kept across calls. Aliases still execute
 * against the same backing, in instruction and lane order. */
static u32 emit_operand_region(FILE* out,const PPCInst* ins,const u8* leaders,
                               u32 start,u32 count,u32 relocation_pc,u32 wait_pc,
                               const NativeRegisters* regs) {
    NativeStackSpan spans[32]={0};
    u32 bases=0,changed=0,aligned=0,formats=0;
    u32 after=start,operands=0,slots=0;
    bool floating=false;
    for(u32 i=start;i<count && i-start<48u;++i) {
        const PPCInst* in=ins+i;
        if((i!=start && leaders[i]) || in->address==relocation_pc ||
           (wait_pc && in->address==wait_pc))break;
        const unsigned base=in->rA;
        NativeStackSpan access;
        bool update;
        if(stack_span_access(in,&access,&update,base,true)) {
            const u32 bit=UINT32_C(1)<<base;
            if(!base || (changed&bit) || (!(bases&bit) && slots>=4u))break;
            if(fp_memory[in->op]&FP_QUANT) {
                /* Keep alternate quantizers on the ordinary path. */
                if(in->i || (in->simm&3))break;
                formats|=access.writing ? 7u : 7u<<16;
                aligned|=bit;
            }
            NativeStackSpan* span=spans+base;
            if(!(bases&bit)) {
                *span=access;
                bases|=bit;++slots;
            } else {
                const s32 lo=span->first<access.first ? span->first : access.first;
                const s32 hi=span->limit>access.limit ? span->limit : access.limit;
                if(hi-lo>4096)break;
                *span=(NativeStackSpan){lo,hi,span->accesses+access.accesses,
                                        span->writing || access.writing};
            }
            ++operands;
            after=i+1u;
        } else if(i==start || !stack_span_pure(in,32u))break;
        floating|=native_fp_op(in->op);
        changed|=(u32)(native_instruction_writes(in,0)&NATIVE_GPR_MASK);
        changed|=(u32)(native_instruction_writes(in,NativeFprBase)&NATIVE_GPR_MASK)<<NativeFprBase;
    }
    /* Keep short fragments and single-use pointer chains on the existing
     * lowering. One cold checked copy covers every failed precondition. */
    if((slots<2u && !formats) || operands<4u || operands<2u*slots)return start;
    fputs("#if defined(DR_NATIVE_STACK_SPANS) && DR_NATIVE_STACK_SPANS\n    {\n",out);
    for(u32 i=1;i<32;++i)if(spans[i].accesses) {
        const NativeStackSpan* span=spans+i;
        fprintf(out,"    u8* const window%u=dr_native_direct_span(cpu,r[%u]+0x%08Xu,%uu,%s);\n",
                i,i,(u32)span->first,(unsigned)(span->limit-span->first),span->writing?"true":"false");
    }
    fputs("    if(",out);
    for(u32 i=1;i<32;++i)if(spans[i].accesses)fprintf(out,"window%u && ",i);
    if(formats) {
        fprintf(out,"cpu->gqr && !(cpu->gqr[0]&0x%08Xu) && ",formats);
        for(u32 i=1;i<32;++i)if(aligned&(UINT32_C(1)<<i))fprintf(out,"!(r[%u]&3u) && ",i);
    }
    fputs(floating?"cpu->msr && (*cpu->msr&0x2000u)) {\n    fp_ready=true;\n":"true) {\n",out);
    NativeRegisters direct=*regs;
    direct.in_window=true;
    direct.window_float=formats!=0;
    emit_stack_instructions(out,ins,start,after,NATIVE_RAW,&direct,0,spans);
    fputs("    } else\n#endif\n    {\n",out);
    emit_stack_instructions(out,ins,start,after,NATIVE_CHECKED,regs,0,NULL);
    fputs("    }\n#if defined(DR_NATIVE_STACK_SPANS) && DR_NATIVE_STACK_SPANS\n    }\n#endif\n",out);
    return after;
}

/* Keep guest stack bytes in the real backing. Elide repeated dispatch only
 * within a branch-free memory group on the mapped alias, and re-admit across
 * any boundary that can change addresses or let a guest or host observe it. */
static u32 emit_stack_span(FILE* out,const PPCInst* instructions,const u8* leaders,
                           u32 start,u32 count,u32 relocation_pc,u32 wait_pc,
                           const NativeRegisters* regs) {
    NativeStackSpan span;
    bool changes_sp;
    const PPCInst* first=instructions+start;
    const bool guarded=regs->guarded_addresses;
    if(guarded) {
        const u32 grouped=emit_operand_region(out,instructions,leaders,start,count,relocation_pc,wait_pc,regs);
        if(grouped!=start)return grouped;
    }
    const unsigned base=guarded ? first->rA : 1u;
    if(!base)return start;
    if(first->address==relocation_pc || (wait_pc && first->address==wait_pc) ||
       !stack_span_access(first,&span,&changes_sp,base,guarded))
        return start;
    u32 after=start+1u;
    for(u32 i=after;!changes_sp && i<count && !leaders[i];++i) {
        const PPCInst* in=instructions+i;
        if(in->address==relocation_pc || (wait_pc && in->address==wait_pc))
            break;
        NativeStackSpan access;
        if(stack_span_access(in,&access,&changes_sp,base,guarded)) {
            const s32 low=span.first<access.first ? span.first : access.first;
            const s32 high=span.limit>access.limit ? span.limit : access.limit;
            if(high-low>4096)
                break;
            span=(NativeStackSpan){low,high,span.accesses+access.accesses,
                                   span.writing || access.writing};
            after=i+1u;
        } else if(!stack_span_pure(in,base)) {
            break;
        }
    }
    if(span.accesses<3u || (guarded && after==start+1u))
        return start;
    if(guarded) {
        /* A straight-line region uses one resident physical page through
         * one immutable base. The only early probe is metadata. No eager
         * read, reservation clear or store, even for gaps. Entry always
         * resumes on the checked path if any address, FP availability or
         * write owner is uncertain. That path may call the host or fault
         * in the middle and must never use the old region afterward. */
        bool floating=false;
        for(u32 i=start;i<after;++i)floating|=native_fp_op(instructions[i].op);
        fprintf(out,"#if defined(DR_NATIVE_STACK_SPANS) && DR_NATIVE_STACK_SPANS\n"
                    "    { u8* const window%u=dr_native_direct_span(cpu,r[%u]+0x%08Xu,%uu,%s);\n"
                    "    if(window%u%s) {\n",base,base,(u32)span.first,(unsigned)(span.limit-span.first),
                    span.writing ? "true" : "false",base,floating ? " && cpu->msr && (*cpu->msr&0x2000u)" : "");
        if(floating)fputs("    fp_ready=true;\n",out);
        NativeRegisters direct=*regs;
        direct.in_window=true;
        emit_stack_instructions(out,instructions,start,after,NATIVE_RAW,&direct,span.first,NULL);
        fputs("    } else\n#endif\n    {\n",out);
        emit_stack_instructions(out,instructions,start,after,NATIVE_CHECKED,regs,span.first,NULL);
        fputs("    }\n#if defined(DR_NATIVE_STACK_SPANS) && DR_NATIVE_STACK_SPANS\n    }\n#endif\n",out);
        return after;
    }
    /* Admission can publish a stack write. If this mixed group needs the
     * FPU, reject the group before that observation when it is unavailable. */
    for(u32 i=start;i<after;++i)if(native_fp_op(instructions[i].op)) {
        emit_fp_check(out,first,regs);
        break;
    }
    fprintf(out,"#if defined(DR_NATIVE_STACK_SPANS) && DR_NATIVE_STACK_SPANS\n"
                "    if(dr_native_stack_span(cpu,mem,r[1],%d,%d,%s)) {\n",
            span.first,span.limit,span.writing ? "true" : "false");
    regs->fp_sites->spans=true;
    emit_stack_instructions(out,instructions,start,after,NATIVE_RAW,regs,span.first,NULL);
    regs->fp_sites->spans=false;
    fputs("    } else\n#endif\n    {\n",out);
    emit_stack_instructions(out,instructions,start,after,NATIVE_CHECKED,regs,span.first,NULL);
    fputs("    }\n",out);
    return after;
}
