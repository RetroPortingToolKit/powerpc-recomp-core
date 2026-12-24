/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend/emitter.h"
#include "frontend/decoder.h"
#include "rpx_fixture.h"

/* Chunk code that reads and writes the Espresso registers. */
int main(int argc, char** argv) {
    FILE* out = argc == 2 ? fopen(argv[1], "w") : NULL;
    if (!out)
        return 1;
    static const u32 words[] = {FX_MFSPR(3, 1007), FX_MTSPR(897, 5), FX_MFSPR(6, 897), FX_MTSPR(905, 5),
                                FX_MFSPR(4, 905), FX_MTSPR(1011, 5), FX_MFSPR(7, 1011), FX_MTSPR(904, 5), FX_BLR};
    PPCInst code[sizeof(words) / sizeof(*words)];
    for (u32 i = 0; i < sizeof(words) / sizeof(*words); ++i)
        code[i] = ppc_decode(words[i], FX_TEXT + i * 4u);
    emit_header_for_cpu(out, DOLRECOMP_CPU_ESPRESSO);
    emit_function(out, code, sizeof(words) / sizeof(*words), FX_TEXT);
    return ferror(out) || fclose(out);
}
