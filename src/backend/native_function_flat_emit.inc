/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Lowering for native_function_flat_abi.h: CPUState register file, one leave
 * rule, inline window access. The integer and local control-flow lowering is
 * shared with the other ABI. */

static void emit_flat_gpr(FILE* out, u32 mask, bool publish) {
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
        } while (mask & 1u);
        const char* to = publish ? "cpu->state.gpr" : "r";
        const char* from = publish ? "r" : "cpu->state.gpr";
        if (count == 1)
            fprintf(out, "    %s[%u] = %s[%u];\n", to, first, from, first);
        else
            fprintf(out, "    memcpy(%s+%u, %s+%u, %uu*sizeof(u32));\n", to, first, from, first, count);
        first += count;
    }
}

static void emit_flat_fpr(FILE* out, u32 mask, bool publish) {
    for (unsigned reg = 0; reg < 32; ++reg) {
        if (!(mask & native_register(reg)))
            continue;
        if (publish)
            fprintf(out, "    cpu->state.fpr[%u] = f[%u].lane[0]; cpu->state.ps1[%u] = f[%u].lane[1];\n",
                    reg, reg, reg, reg);
        else
            fprintf(out, "    f[%u].lane[0] = cpu->state.fpr[%u]; f[%u].lane[1] = cpu->state.ps1[%u];\n",
                    reg, reg, reg, reg);
    }
}

static void emit_flat_reload(FILE* out, const NativeRegisters* regs) {
    emit_flat_gpr(out, regs->gpr, false);
    fputs("    cr = cpu->state.cr; lr = cpu->state.lr; ctr = cpu->state.ctr; xer = cpu->state.xer;\n"
          "    work = cpu->work;\n", out);
    if (regs->floating) {
        emit_flat_fpr(out, regs->fpr, false);
        fputs("    fpscr = cpu->state.fpscr;\n    fp_ready = false;\n", out);
    }
}

/* `left` instructions of the current block, this one included, are charged
 * already but not complete. */
static void emit_flat_publish(FILE* out, const NativeRegisters* regs, u32 left) {
    /* The flow is asked for the low bank only; the other registers are always published. */
    emit_flat_gpr(out, regs->gpr & ((u32)regs->dirty | ~NATIVE_VOLATILE_MASK), true);
    if (regs->dirty & NATIVE_CR) fputs("    cpu->state.cr = cr;\n", out);
    if (regs->dirty & NATIVE_LR) fputs("    cpu->state.lr = lr;\n", out);
    if (regs->dirty & NATIVE_CTR) fputs("    cpu->state.ctr = ctr;\n", out);
    if (regs->dirty & NATIVE_XER) fputs("    cpu->state.xer = xer;\n", out);
    if (left)
        fprintf(out, "    cpu->work = work - %uu;\n", left);
    else
        fputs("    cpu->work = work;\n", out);
    if (regs->floating) {
        emit_flat_fpr(out, regs->fpr & ((u32)(regs->dirty >> NativeDirtyWidth) | ~NATIVE_VOLATILE_MASK), true);
        if (regs->dirty & NATIVE_FPSCR) fputs("    cpu->state.fpscr = fpscr;\n", out);
    }
}

static void emit_flat_continue(FILE* out, u32 pc, const NativeRegisters* regs) {
    fprintf(out, "    if (DR_NATIVE_UNLIKELY(cpu->state.pc != DR_NATIVE_GUEST_PC(0x%08Xu))) return;\n", pc);
    emit_flat_reload(out, regs);
}

static void emit_flat_fuel_check(FILE* out, u32 pc, const NativeRegisters* regs) {
    fputs("    if (DR_NATIVE_UNLIKELY(work >= cpu->deadline)) {\n", out);
    emit_flat_publish(out, regs, 0);
    fprintf(out, "    cpu->state.pc = DR_NATIVE_GUEST_PC(0x%08Xu);\n"
                 "    cpu->service(cpu, DR_NATIVE_GUEST_PC(0x%08Xu));\n", pc, pc);
    emit_flat_continue(out, pc, regs);
    fputs("    }\n", out);
}

/* A backward branch. The barrier keeps guest loads and stores of one iteration
 * out of the next, so a loop that polls memory sees other writers. */
static void emit_flat_loop(FILE* out, u32 pc, const NativeRegisters* regs) {
    fputs("    DR_NATIVE_LOOP();\n", out);
    emit_flat_fuel_check(out, pc, regs);
}

/* Hands an instruction to the base loop before any of its effects. All such
 * sites of a body share one publication block. */
static void emit_flat_exit(FILE* out, const PPCInst* in, const NativeRegisters* regs) {
    regs->fp_sites->count++;
    fprintf(out, "    leave_pc = DR_NATIVE_GUEST_PC(0x%08Xu); leave_left = %uu; goto dr_native_exit;\n",
            in->address, regs->remaining_cycles);
}

static void emit_flat_exit_block(FILE* out, const NativeRegisters* regs) {
    if (!regs->fp_sites->count)
        return;
    NativeRegisters all = *regs;
    all.dirty = UINT64_MAX;
    fputs("dr_native_exit: ;\n", out);
    emit_flat_publish(out, &all, 0);
    fputs("    cpu->work = work - leave_left;\n    cpu->state.pc = leave_pc;\n    return;\n", out);
}

static void emit_flat_fp_check(FILE* out, const PPCInst* in, const NativeRegisters* regs) {
    fputs("    if (!fp_ready) { if (DR_NATIVE_UNLIKELY(!(cpu->state.msr & 0x2000u))) {\n", out);
    emit_flat_exit(out, in, regs);
    fputs("    } fp_ready = true; }\n", out);
}

static void emit_flat_at(FILE* out, u32 pc) {
    fprintf(out, "    DR_NATIVE_AT(DR_NATIVE_GUEST_PC(0x%08Xu));\n", pc);
}

static unsigned string_bytes(const PPCInst* in) { return in->nb ? in->nb : 32u; }
static unsigned string_words(const PPCInst* in) { return (string_bytes(in) + 3u) / 4u; }

/* lswi, stswi: whole registers as words, the bytes of the last one from its
 * upper end. Registers wrap from r31 to r0. */
static void emit_flat_string(FILE* out, const PPCInst* in) {
    const bool store = in->op == PPC_OP_STSWI;
    const char* arguments = timing_arguments(NATIVE_FLAT);
    emit_flat_at(out, in->address);
    emit_address(out, in, 0, "0u");
    for (unsigned at = 0; at < string_bytes(in);) {
        const unsigned reg = ((store ? in->rS : in->rD) + at / 4u) & 31u, inside = at & 3u;
        const unsigned left = string_bytes(in) - at, bytes = left >= 4u ? 4u : left >= 2u ? 2u : 1u;
        const unsigned shift = 32u - 8u * (inside + bytes);
        if (store)
            fprintf(out, "    dr_native_memory_write(cpu,mem,ea+%uu,%u,r[%u]>>%u,%s);\n", at, bytes, reg, shift, arguments);
        else
            fprintf(out, "    r[%u] %s dr_native_memory_read(cpu,mem,ea+%uu,%u,%s)<<%u;\n",
                    reg, inside ? "|=" : "=", at, bytes, arguments, shift);
        at += bytes;
    }
    fputs("    }\n", out);
}

/* The callback may switch contexts, change any register and leave. */
static void emit_flat_operation(FILE* out, const PPCInst* in, const char* operation,
                                const char* value, int result, const NativeRegisters* regs) {
    fputs("    {\n", out);
    emit_flat_publish(out, regs, regs->remaining_cycles);
    fprintf(out, "    cpu->state.pc = DR_NATIVE_GUEST_PC(0x%08Xu);\n"
                 "    %scpu->system(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), %s, %uu, %s);\n",
            in->address, result >= 0 ? "const u32 value = " : "(void)", in->address, operation,
            in->op == PPC_OP_MFSPR || in->op == PPC_OP_MTSPR || in->op == PPC_OP_MFTB ? in->spr : 0u, value);
    emit_flat_continue(out, in->address, regs);
    if (regs->remaining_cycles)
        fprintf(out, "    work += %uu;\n", regs->remaining_cycles);
    if (result >= 0)
        fprintf(out, "    r[%d] = value;\n", result);
    fputs("    }\n", out);
}

/* Instructions whose lowering differs from the other ABI. False leaves the
 * instruction to the shared lowering. */
static bool emit_flat_body(FILE* out, const PPCInst* in, const NativeRegisters* regs) {
    switch (in->op) {
    case PPC_OP_MFSPR: case PPC_OP_MTSPR: {
        const bool writing = in->op == PPC_OP_MTSPR;
        if (in->spr == 1u || in->spr == 8u || in->spr == 9u)
            return false;
        char held[40] = "";
        if (in->spr >= PPC_SPR_UGQR0 && in->spr < PPC_SPR_UGQR0 + 8u)
            snprintf(held, sizeof(held), "cpu->state.gqr[%u]", in->spr - PPC_SPR_UGQR0);
        else if (in->spr == PPC_SPR_UPIR && !writing)
            snprintf(held, sizeof(held), "cpu->state.spr[%uu]", (unsigned)PPC_SPR_UPIR);
        if (held[0]) {
            if (writing)
                fprintf(out, "    %s = r[%u];\n", held, in->rS);
            else
                fprintf(out, "    r[%u] = %s;\n", in->rD, held);
            return true;
        }
        char value[16] = "0";
        if (writing)
            snprintf(value, sizeof(value), "r[%u]", in->rS);
        emit_flat_operation(out, in, writing ? "DR_NATIVE_SPR_WRITE" : "DR_NATIVE_SPR_READ",
                            value, writing ? -1 : in->rD, regs);
        return true;
    }
    case PPC_OP_MFTB:
        emit_flat_operation(out, in, "DR_NATIVE_TB_READ", "0", in->rD, regs);
        return true;
    case PPC_OP_MFMSR:
        emit_flat_operation(out, in, "DR_NATIVE_MSR_READ", "0", in->rD, regs);
        return true;
    case PPC_OP_MTMSR: {
        char value[16];
        snprintf(value, sizeof(value), "r[%u]", in->rS);
        emit_flat_operation(out, in, "DR_NATIVE_MSR_WRITE", value, -1, regs);
        return true;
    }
    case PPC_OP_SC:
        emit_flat_operation(out, in, "DR_NATIVE_SYSTEM_CALL", "0", -1, regs);
        return true;
    case PPC_OP_ICBI: case PPC_OP_DCBZ_L:
        emit_address(out, in, MEM_INDEXED, NULL);
        emit_flat_operation(out, in, in->op == PPC_OP_ICBI ? "DR_NATIVE_IC_INVALIDATE" : "DR_NATIVE_LC_ZERO",
                            "ea", -1, regs);
        fputs("    }\n", out);
        return true;
    case PPC_OP_RFI:
        emit_flat_publish(out, regs, regs->remaining_cycles);
        fprintf(out, "    cpu->state.pc = DR_NATIVE_GUEST_PC(0x%08Xu);\n"
                     "    (void)cpu->system(cpu, DR_NATIVE_GUEST_PC(0x%08Xu), DR_NATIVE_RFI, 0u, 0);\n"
                     "    return;\n", in->address, in->address);
        return true;
    case PPC_OP_DCBZ:
        emit_flat_at(out, in->address);
        emit_address(out, in, MEM_INDEXED, NULL);
        fputs("    dr_native_zero_line(cpu, mem, ea);\n    }\n", out);
        return true;
    case PPC_OP_SYNC: case PPC_OP_EIEIO:
        fputs("    ppc_memory_fence();\n", out);
        return true;
    case PPC_OP_ISYNC: /* keeps the order of the accesses around it */
        fputs("    DR_NATIVE_LOOP();\n", out);
        return true;
    case PPC_OP_DCBST: case PPC_OP_DCBF: case PPC_OP_DCBI:
        /* One coherent window: there is no cache state to move. */
        return true;
    case PPC_OP_LSWI: case PPC_OP_STSWI:
        emit_flat_string(out, in);
        return true;
    case PPC_OP_LWARX:
        emit_flat_at(out, in->address);
        emit_address(out, in, MEM_INDEXED, NULL);
        if (regs->host_atomics) {
            fprintf(out, "    r[%u] = dr_native_load_reserved(cpu,mem,ea);\n    }\n", in->rD);
            return true;
        }
        fprintf(out, "    r[%u] = dr_native_memory_read(cpu,mem,ea,4,%s);\n"
                     "    cpu->state.reserve_addr = ea; cpu->state.reserve_valid = true;\n    }\n",
                in->rD, timing_arguments(NATIVE_FLAT));
        return true;
    case PPC_OP_STWCX:
        emit_flat_at(out, in->address);
        emit_address(out, in, MEM_INDEXED, NULL);
        if (regs->host_atomics) {
            fprintf(out, "    const bool held = dr_native_store_conditional(cpu,mem,ea,r[%u]);\n"
                         "    cr = (cr & 0x0fffffffu) | (held ? 0x20000000u : 0u) | ((xer >> 3) & 0x10000000u);\n"
                         "    }\n", in->rS);
            return true;
        }
        fprintf(out, "    const bool held = cpu->state.reserve_valid;\n"
                     "    cpu->state.reserve_valid = false;\n"
                     "    if (held) dr_native_memory_write(cpu,mem,ea,4,r[%u],%s);\n"
                     "    cr = (cr & 0x0fffffffu) | (held ? 0x20000000u : 0u) | ((xer >> 3) & 0x10000000u);\n"
                     "    }\n", in->rS, timing_arguments(NATIVE_FLAT));
        return true;
    default:
        if (integer_memory[in->op].bytes || in->op == PPC_OP_LMW || in->op == PPC_OP_STMW ||
            (native_fp_op(in->op) && fp_memory[in->op]))
            emit_flat_at(out, in->address);
        return false;
    }
}

/* The exact results of cpu/fp_binary.h and cpu.c. x is the result, y that of the
 * second lane. frD stays as it was when an enabled exception holds one of them. */
static bool emit_flat_float_math(FILE* out, const PPCInst* in) {
    const unsigned d = in->rD, a = in->rA, b = in->rB, c = in->rC;
    const bool pair = in->op >= PPC_OP_PS_ADD && in->op <= PPC_OP_PS_SEL, single = pair || fp_single(in->op);
    const char* format = single ? "single" : "double";
    char target[64];
    if (single)
        snprintf(target, sizeof(target), "f[%u].lane[1] = f[%u].lane[0]", d, d);
    else
        snprintf(target, sizeof(target), "f[%u].lane[0]", d);
    char sign = 0;
    switch (in->op) {
    case PPC_OP_FADDS: case PPC_OP_FADD: case PPC_OP_PS_ADD: sign = '+'; break;
    case PPC_OP_FSUBS: case PPC_OP_FSUB: case PPC_OP_PS_SUB: sign = '-'; break;
    case PPC_OP_FDIVS: case PPC_OP_FDIV: case PPC_OP_PS_DIV: sign = '/'; break;
    default: break;
    }
    if (sign) {
        const char* held = sign == '/' ? "dr_native_fp_divide_held" : "dr_native_fp_held";
        const char* third[2] = {sign == '/' ? "" : pair ? "b.lane[0]," : "b,", sign == '/' ? "" : "b.lane[1],"};
        if (pair)
            fprintf(out, "    { const DrNativeFloat a = f[%u], b = f[%u];\n"
                         "    const f64 x = a.lane[0] %c b.lane[0], y = a.lane[1] %c b.lane[1];\n"
                         "    if (!(%s(x,a.lane[0],b.lane[0],%sfpscr) || %s(y,a.lane[1],b.lane[1],%sfpscr)))\n"
                         "        f[%u] = (DrNativeFloat){{dr_native_fp_single(dr_native_fp_nan(x,a.lane[0],b.lane[0]),fpscr),"
                         "dr_native_fp_single(dr_native_fp_nan(y,a.lane[1],b.lane[1]),fpscr)}}; }\n",
                    a, b, sign, sign, held, third[0], held, third[1], d);
        else
            fprintf(out, "    { const f64 a = f[%u].lane[0], b = f[%u].lane[0], x = a %c b;\n"
                         "    if (!%s(x,a,b,%sfpscr)) %s = dr_native_fp_%s(dr_native_fp_nan(x,a,b),fpscr); }\n",
                    a, b, sign, held, third[0], target, format);
        return true;
    }
    switch (in->op) {
    case PPC_OP_FMUL: case PPC_OP_FMULS:
        fprintf(out, "    { const f64 a = f[%u].lane[0], c = f[%u].lane[0], x = a * %s;\n"
                     "    if (!dr_native_fp_held(x,a,c,c,fpscr)) %s = dr_native_fp_%s(dr_native_fp_nan(x,a,c),fpscr); }\n",
                a, c, single ? "dr_native_fp_frc(c)" : "c", target, format);
        return true;
    case PPC_OP_PS_MUL: case PPC_OP_PS_MULS0: case PPC_OP_PS_MULS1:
        fprintf(out, "    { const DrNativeFloat a = f[%u];\n"
                     "    const f64 c = f[%u].lane[%u], k = f[%u].lane[%u], x = a.lane[0] * dr_native_fp_frc(c), y = a.lane[1] * dr_native_fp_frc(k);\n"
                     "    if (!(dr_native_fp_held(x,a.lane[0],c,c,fpscr) || dr_native_fp_held(y,a.lane[1],k,k,fpscr)))\n"
                     "        f[%u] = (DrNativeFloat){{dr_native_fp_single(dr_native_fp_nan(x,a.lane[0],c),fpscr),"
                     "dr_native_fp_single(dr_native_fp_nan(y,a.lane[1],k),fpscr)}}; }\n",
                a, c, in->op == PPC_OP_PS_MULS1, c, in->op != PPC_OP_PS_MULS0, d);
        return true;
    case PPC_OP_FMADDS: case PPC_OP_FMSUBS: case PPC_OP_FNMADDS: case PPC_OP_FNMSUBS:
    case PPC_OP_FMADD: case PPC_OP_FMSUB: case PPC_OP_FNMADD: case PPC_OP_FNMSUB:
    case PPC_OP_PS_MADD: case PPC_OP_PS_MSUB: case PPC_OP_PS_NMADD: case PPC_OP_PS_NMSUB:
    case PPC_OP_PS_MADDS0: case PPC_OP_PS_MADDS1: {
        const bool subtract = in->op == PPC_OP_FMSUBS || in->op == PPC_OP_FNMSUBS || in->op == PPC_OP_FMSUB ||
                              in->op == PPC_OP_FNMSUB || in->op == PPC_OP_PS_MSUB || in->op == PPC_OP_PS_NMSUB;
        const bool negate = in->op == PPC_OP_FNMADDS || in->op == PPC_OP_FNMSUBS || in->op == PPC_OP_FNMADD ||
                            in->op == PPC_OP_FNMSUB || in->op == PPC_OP_PS_NMADD || in->op == PPC_OP_PS_NMSUB;
        if (pair)
            fprintf(out, "    { const DrNativeFloat a = f[%u], b = f[%u];\n"
                         "    const f64 c = f[%u].lane[%u], k = f[%u].lane[%u];\n"
                         "    const f64 x = dr_native_fp_madd(a.lane[0],c,b.lane[0],true,%u,%u,fpscr), y = dr_native_fp_madd(a.lane[1],k,b.lane[1],true,%u,%u,fpscr);\n"
                         "    if (!(dr_native_fp_held(x,a.lane[0],b.lane[0],c,fpscr) || dr_native_fp_held(y,a.lane[1],b.lane[1],k,fpscr)))\n"
                         "        f[%u] = (DrNativeFloat){{x,y}}; }\n",
                    a, b, c, in->op == PPC_OP_PS_MADDS1, c, in->op != PPC_OP_PS_MADDS0, subtract, negate, subtract, negate, d);
        else
            fprintf(out, "    { const f64 a = f[%u].lane[0], c = f[%u].lane[0], b = f[%u].lane[0], x = dr_native_fp_madd(a,c,b,%s,%u,%u,fpscr);\n"
                         "    if (!dr_native_fp_held(x,a,b,c,fpscr)) %s = x; }\n",
                    a, c, b, single ? "true" : "false", subtract, negate, target);
        return true;
    }
    case PPC_OP_FRSP:
        fprintf(out, "    { const f64 b = f[%u].lane[0];\n"
                     "    if (!dr_native_fp_held(b,b,b,b,fpscr)) %s = dr_native_fp_single(b,fpscr); }\n", b, target);
        return true;
    case PPC_OP_FRES:
        fprintf(out, "    { const f64 b = f[%u].lane[0];\n"
                     "    if (!dr_native_fp_estimate_held(b,false,fpscr)) f[%u].lane[1] = f[%u].lane[0] = ppc_approx_reciprocal(b); }\n", b, d, d);
        return true;
    case PPC_OP_FRSQRTE:
        fprintf(out, "    { const f64 b = f[%u].lane[0];\n"
                     "    if (!dr_native_fp_estimate_held(b,true,fpscr)) f[%u].lane[0] = ppc_approx_rsqrt(b); }\n", b, d);
        return true;
    case PPC_OP_PS_RES: case PPC_OP_PS_RSQRTE: {
        const bool root = in->op == PPC_OP_PS_RSQRTE;
        const char* estimate = root ? "ppc_approx_rsqrt" : "ppc_approx_reciprocal";
        fprintf(out, "    { const DrNativeFloat b = f[%u];\n"
                     "    if (!(dr_native_fp_estimate_held(b.lane[0],%u,fpscr) || dr_native_fp_estimate_held(b.lane[1],%u,fpscr)))\n"
                     "        f[%u] = (DrNativeFloat){{%s(b.lane[0]),%s(b.lane[1])}}; }\n",
                b, root, root, d, estimate, estimate);
        return true;
    }
    case PPC_OP_FCTIW: case PPC_OP_FCTIWZ: {
        const char* mode = in->op == PPC_OP_FCTIWZ ? "1u" : "fpscr & 3u";
        fprintf(out, "    { const f64 b = f[%u].lane[0];\n"
                     "    if (!dr_native_fp_conversion_held(b,%s,fpscr)) f[%u].lane[0] = dr_native_fp_to_integer(b,%s); }\n", b, mode, d, mode);
        return true;
    }
    case PPC_OP_PS_SUM0: case PPC_OP_PS_SUM1: {
        const bool second = in->op == PPC_OP_PS_SUM1;
        fprintf(out, "    { const f64 a = f[%u].lane[0], b = f[%u].lane[1], c = f[%u].lane[%u], x = a + b;\n"
                     "    if (!dr_native_fp_held(x,a,b,b,fpscr)) {\n"
                     "        const f64 sum = dr_native_fp_single(dr_native_fp_nan(x,a,b),fpscr);\n"
                     "        f[%u] = (DrNativeFloat){{%s}};\n    } }\n",
                a, b, c, !second, d, second ? "c,sum" : "sum,c");
        return true;
    }
    default:
        return false;
    }
}

static void emit_flat_return(FILE* out, const NativeRegisters* regs) {
    emit_flat_publish(out, regs, 0);
    fputs("    cpu->state.pc = lr & ~3u;\n    return;\n", out);
}

/* The statement that enters another function of the module. */
static void flat_callee(char* out, size_t size, u32 address, const char* suffix) {
    snprintf(out, size, "{ extern void dr_native_%08X%s(DrNativeCpu*, u8*); dr_native_%08X%s(cpu, mem); }",
             address, suffix, address, suffix);
}

/* `callee` is a statement that enters the target. */
static void emit_flat_call(FILE* out, const PPCInst* in, const char* callee, const NativeRegisters* regs) {
    emit_flat_publish(out, regs, 0);
    fprintf(out, "    %s\n", callee);
    if (in->lk)
        emit_flat_continue(out, in->address + 4u, regs);
    else
        fputs("    return;\n", out);
}

static void emit_flat_import(FILE* out, const PPCInst* in, u32 import, const NativeRegisters* regs) {
    char callee[128];
    snprintf(callee, sizeof(callee),
             "cpu->state.pc = DR_NATIVE_IMPORT(%u).address; DR_NATIVE_IMPORT(%u).run(cpu, mem);", import, import);
    if (in->lk)
        fprintf(out, "    lr = DR_NATIVE_GUEST_PC(0x%08Xu);\n", in->address + 4u);
    emit_flat_call(out, in, callee, regs);
}

/* The first named interior address that is not below this one. */
static size_t first_interior(const DrNativeEmission* emission, u32 address) {
    size_t first = 0, end = emission->interior_count;
    while (first < end) {
        const size_t middle = first + (end - first)/2u;
        if (emission->interior[middle] < address)
            first = middle + 1u;
        else
            end = middle;
    }
    return first;
}

/* A branch to a named address inside another function, or a call to one inside
 * its own. */
static bool leaves_for_interior(const DrNativeEmission* emission, DrNativeTransfer edge) {
    const size_t i = first_interior(emission, edge.target);
    return (edge.kind == DR_NATIVE_CALL_INTERIOR || edge.kind == DR_NATIVE_UNBOUND) &&
           i < emission->interior_count && emission->interior[i] == edge.target;
}

static void emit_flat_transfer(FILE* out, const PPCInst* in, const DrNativeSymbols* symbols, DrNativeTransfer edge,
                               const DrNativeEmission* emission, const NativeRegisters* regs) {
    if (edge.kind == DR_NATIVE_SAVE_RESTORE && fpr_helper(edge.symbol))
        emit_fp_check(out, in, regs);
    const bool conditional = in->op != PPC_OP_B && in->bo != 20u;
    const bool indirect = edge.kind == DR_NATIVE_BRANCH_INDIRECT || edge.kind == DR_NATIVE_CALL_INDIRECT;
    if ((edge.kind == DR_NATIVE_CALL_INTERIOR || edge.kind == DR_NATIVE_UNBOUND) && !leaves_for_interior(emission, edge)) {
        /* The whole instruction, condition included, is the interpreter's. */
        emit_flat_exit(out, in, regs);
        return;
    }
    if (indirect)
        fprintf(out, "    { const u32 target = %s & ~3u;\n", in->op == PPC_OP_BCLR ? "lr" : "ctr");
    if (in->lk)
        fprintf(out, "    lr = DR_NATIVE_GUEST_PC(0x%08Xu);\n", in->address + 4u);
    if (conditional)
        fprintf(out, "    if (dr_native_cond(cr, &ctr, %u, %u)) {\n", in->bo, in->bi);
    char callee[160];
    switch (edge.kind) {
    case DR_NATIVE_CAPTURE_PC:
        break;
    case DR_NATIVE_BRANCH_LOCAL:
        if (edge.local_back_edge)
            emit_flat_loop(out, edge.target, regs);
        fprintf(out, "    goto loc_%08X;\n", edge.target);
        break;
    case DR_NATIVE_BRANCH_FUNCTION: case DR_NATIVE_CALL_FUNCTION:
        flat_callee(callee, sizeof(callee), edge.target, regs->suffix);
        emit_flat_call(out, in, callee, regs);
        break;
    case DR_NATIVE_RETURN:
        emit_flat_return(out, regs);
        break;
    case DR_NATIVE_SAVE_RESTORE:
        /* A gated helper runs where the host has it, from the base loop. */
        fprintf(out, "    if (DR_NATIVE_UNLIKELY(DR_NATIVE_GATE(%zu))) {\n",
                emission->symbol_gates[edge.symbol - symbols->entries]);
        emit_flat_publish(out, regs, 0);
        fprintf(out, "    cpu->state.pc = DR_NATIVE_GUEST_PC(0x%08Xu);\n    return;\n    }\n", edge.target);
        emit_flat_at(out, in->address);
        emit_save_restore(out, edge.symbol, NATIVE_FLAT, regs);
        if (!in->lk)
            emit_flat_return(out, regs);
        break;
    case DR_NATIVE_BRANCH_INDIRECT: case DR_NATIVE_CALL_INDIRECT:
        if (edge.kind == DR_NATIVE_BRANCH_INDIRECT)
            emit_local_switch(out, in->address, emission->local_targets, emission->target_count, regs);
        emit_flat_call(out, in, "cpu->state.pc = target; dr_native_linked(cpu, target)(cpu, mem);", regs);
        break;
    case DR_NATIVE_CALL_INTERIOR: case DR_NATIVE_UNBOUND:
        emit_flat_publish(out, regs, 0);
        fprintf(out, "    cpu->state.pc = DR_NATIVE_GUEST_PC(0x%08Xu);\n    return;\n", edge.target);
        break;
    default:
        break;
    }
    if (conditional)
        fputs("    }\n", out);
    if (indirect)
        fputs("    }\n", out);
}
