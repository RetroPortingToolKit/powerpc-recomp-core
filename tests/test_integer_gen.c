/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend/emitter.h"
#include "frontend/decoder.h"
#include "rpx_fixture.h"

/* Each aliasing form of the carry, overflow and record instructions as a
 * compiled chunk of its own. */
int main(int argc, char** argv) {
    static u32 cases[FX_MAX_CASES];
    const u32 count = fx_integer_cases(cases);
    FILE* out = argc == 2 ? fopen(argv[1], "w") : NULL;
    if (!out)
        return 1;
    emit_header_for_cpu(out, DOLRECOMP_CPU_ESPRESSO);
    for (u32 i = 0; i < count; ++i) {
        const u32 address = FX_CASES + i * 8u;
        const PPCInst code[] = {ppc_decode(cases[i], address), ppc_decode(FX_BLR, address + 4u)};
        emit_function(out, code, 2, address);
    }
    fputs("\nvoid (*const integer_chunks[])(CPUState*) = {\n", out);
    for (u32 i = 0; i < count; ++i)
        fprintf(out, "    func_%08X,\n", FX_CASES + i * 8u);
    fputs("};\n", out);
    return ferror(out) || fclose(out);
}
