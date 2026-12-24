/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The registers Espresso adds, through the helpers, the interpreter and
 * compiled chunk code; the older processors must go on refusing them. */
#include "cpu/cpu.h"
#include "frontend/decoder.h"
#include "backend/ppc_cycles.h"
#include <powerpc/interpreter.inc>
#include "rpx_fixture.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

void func_02000000(CPUState* cpu);

static CPUState cpu;
static u32 step(u32 word) {
    const PPCInst in = ppc_decode(word, FX_TEXT);
    cpu.exception = cpu.program_exception = 0;
    if (!dr_ppc_interpret_decoded(&cpu, &in))
        abort();
    return cpu.exception;
}

int main(void) {
    CHECK(cpu_init(&cpu));
    static const u16 added[] = {896, 897, 903, 904, 905, 1007, 1011, 560, 567, 568, 575};
    static const u32 older[] = {PPC_GEKKO_PVR, PPC_BROADWAY_PVR};
    for (unsigned p = 0; p < 2; ++p)
        for (unsigned i = 0; i < sizeof(added) / sizeof(*added); ++i) {
            const bool broadway = p && (added[i] == 1011 || added[i] < 600);
            cpu.spr[287] = older[p];
            CHECK(!step(FX_MFSPR(3, added[i])) == broadway);
            CHECK(!step(FX_MTSPR(added[i], 3)) == broadway);
        }
    cpu.spr[287] = PPC_ESPRESSO_PVR;
    CHECK(!step(FX_MFSPR(3, 287)) && cpu.gpr[3] == PPC_ESPRESSO_PVR);
    for (u32 core = 0; core < 3; ++core) {
        cpu.spr[1007] = core;
        CHECK(!step(FX_MFSPR(3, 1007)) && cpu.gpr[3] == core);
        cpu.gpr[4] = 9;
        CHECK((step(FX_MTSPR(1007, 4)) & PPC_EXC_PROGRAM) && cpu.spr[1007] == core);
    }
    for (u16 i = 0; i < 8; ++i) {
        cpu.gpr[4] = 0x00040000u + i;
        CHECK(!step(FX_MTSPR(896 + i, 4)) && cpu.gqr[i] == 0x00040000u + i);
        CHECK(!step(FX_MFSPR(5, 912 + i)) && cpu.gpr[5] == cpu.gpr[4]);
        cpu.gpr[4] = 0x00070000u + i;
        CHECK(!step(FX_MTSPR(912 + i, 4)) && !step(FX_MFSPR(5, 896 + i)) && cpu.gpr[5] == cpu.gpr[4]);
    }
    cpu.gpr[4] = PPC_HID2_PSE;
    CHECK(!step(FX_MTSPR(904, 4)) && cpu.hid2 == PPC_HID2_PSE && !step(FX_MFSPR(5, 920)) && cpu.gpr[5] == PPC_HID2_PSE);
    cpu.gpr[4] = 0x0c008000u;
    CHECK(!step(FX_MTSPR(905, 4)) && !step(FX_MFSPR(5, 921)) && cpu.gpr[5] == ppc_mfspr(&cpu, 905, FX_TEXT) && !cpu.exception);
    CHECK(step(FX_MFSPR(5, 895)) & PPC_EXC_PROGRAM);
    CHECK(step(FX_MFSPR(5, 906)) & PPC_EXC_PROGRAM);

    memset(cpu.gpr, 0, sizeof(cpu.gpr));
    cpu.exception = 0;
    cpu.pc = FX_TEXT;
    cpu.lr = 0xfffffffcu;
    cpu.gpr[5] = 0x00050000u;
    cpu.spr[1007] = 1;
    cpu.cycle_deadline = 1000;
    func_02000000(&cpu);
    CHECK(!cpu.exception && cpu.pc == 0xfffffffcu && cpu.gpr[3] == 1 && cpu.gpr[6] == 0x00050000u &&
          cpu.gqr[1] == 0x00050000u && cpu.gpr[7] == 0x00050000u && cpu.hid2 == 0x00050000u &&
          cpu.gpr[4] == ppc_mfspr(&cpu, 921, FX_TEXT));
    cpu.spr[287] = PPC_GEKKO_PVR;
    cpu.pc = FX_TEXT;
    func_02000000(&cpu);
    CHECK((cpu.exception & PPC_EXC_PROGRAM) && cpu.srr0 == FX_TEXT);
    cpu_free(&cpu);
    return 0;
}
