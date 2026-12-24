#ifndef DOLRECOMP_EMITTER_H
#define DOLRECOMP_EMITTER_H

#include "../common/types.h"
#include "../frontend/decoder.h"
#include <stdio.h>

typedef enum {
    DOLRECOMP_CPU_GEKKO,
    DOLRECOMP_CPU_BROADWAY,
    DOLRECOMP_CPU_ESPRESSO,
} DolRecompCPU;

// Split C emitter used by the command-line recompiler.

// emit the boilerplate header (includes, typedefs, etc)
void emit_header(FILE* out);
void emit_header_for_cpu(FILE* out, DolRecompCPU cpu);
/* A relocation build emits native instruction semantics with live linked
 * operands and a per-section PC bias. No instruction interpreter is used. */
int emit_load_relocation_words(const char* path);
/* Off by default. When on, a taken forward branch inside a chunk returns to
 * the dispatcher once the deadline has passed, as calls and backward branches
 * always do. A consumer can then regain control at every taken branch by
 * passing an expired deadline. Set before any function is emitted. */
void emit_set_forward_branch_yield(int enabled);

// emit a single recompiled function as C code
void emit_function(FILE* out, const PPCInst* insts, u32 count, u32 func_addr);

// emit a single instruction as C code
void emit_instruction(FILE* out, const PPCInst* inst);

// emit the boilerplate footer
void emit_footer(FILE* out);

#endif /* DOLRECOMP_EMITTER_H */
