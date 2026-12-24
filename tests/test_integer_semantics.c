/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The interpreter and compiled chunk code against integer_reference.h, and
 * that reference against results recorded on hardware. */
#include "cpu/cpu.h"
#include "frontend/decoder.h"
#include "backend/ppc_cycles.h"
#include <powerpc/interpreter.inc>
#include "rpx_fixture.h"
#include "integer_reference.h"

extern void (*const integer_chunks[])(CPUState*);

static int report(const char* what, u32 word, const CPUState* before, const CPUState* got, const CPUState* expected) {
    const PPCInst in = ppc_decode(word, FX_CASES);
    const u32 target = integer_target(&in);
    fprintf(stderr, "%s: %08X r4 %08X r5 %08X xer %08X: r%u %08X xer %08X cr %08X, expected %08X %08X %08X\n", what, word,
            before->gpr[4], before->gpr[5], before->xer, target, got->gpr[target], got->xer, got->cr,
            expected->gpr[target], expected->xer, expected->cr);
    return 1;
}

int main(void) {
    static u32 cases[FX_MAX_CASES];
    static CPUState initial;
    const u32 count = fx_integer_cases(cases);
    int failed = 0;
    if (!cpu_init(&initial))
        return 1;
    initial.cycle_deadline = 1000;
    initial.lr = 0xfffffffcu;
    for (unsigned i = 0; i < INTEGER_CORPUS_SIZE; ++i) {
        const IntegerVector* v = &integer_corpus[i];
        CPUState before = initial;
        before.gpr[4] = v->a;
        before.gpr[5] = v->b;
        before.xer = v->xer;
        const PPCInst in = ppc_decode(v->word, FX_CASES);
        CPUState expected = before, interpreted = before;
        if (!integer_reference(&expected, &in) || !integer_vector_holds(v, &in, &expected))
            failed += report("reference disagrees with hardware", v->word, &before, &expected, &expected);
        if (!dr_ppc_interpret_decoded(&interpreted, &in) || !integer_vector_holds(v, &in, &interpreted))
            failed += report("interpreter disagrees with hardware", v->word, &before, &interpreted, &expected);
    }
    unsigned long long compared = 0;
    for (u32 i = 0; i < count; ++i) {
        const u32 address = FX_CASES + i * 8u;
        const PPCInst in = ppc_decode(cases[i], address);
        bool interpreter_failed = false, chunk_failed = false;
        for (unsigned round = 0; round < INTEGER_EDGE_ROUNDS; ++round, ++compared) {
            CPUState before = initial;
            integer_edge_operands(&before, round);
            before.pc = address;
            before.cr = 0x5a5a5a5au;
            CPUState expected = before, interpreted = before, compiled = before;
            if (!integer_reference(&expected, &in)) {
                fprintf(stderr, "%08X has no reference\n", cases[i]);
                return 1;
            }
            if (!interpreter_failed && (!dr_ppc_interpret_decoded(&interpreted, &in) || !integer_same(&interpreted, &expected))) {
                interpreter_failed = true;
                failed += report("interpreter", cases[i], &before, &interpreted, &expected);
            }
            integer_chunks[i](&compiled);
            if (!chunk_failed && (compiled.pc != 0xfffffffcu || !integer_same(&compiled, &expected))) {
                chunk_failed = true;
                failed += report("chunk", cases[i], &before, &compiled, &expected);
            }
        }
    }
    printf("%u forms, %llu operand sets, %u hardware cases, %d failures\n", count, compared, (unsigned)INTEGER_CORPUS_SIZE, failed);
    cpu_free(&initial);
    return failed != 0;
}
