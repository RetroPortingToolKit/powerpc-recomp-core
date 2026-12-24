/* SPDX-License-Identifier: MIT */
/* The GameCube function ABI with a caller's link window and no address
 * mirror. The defaults are what native_function_execute runs with. */
#include "backend/native_function_abi.h"
#include <setjmp.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static jmp_buf returned;
static void target(DrNativeCpu* cpu, u8* mem) { (void)cpu; (void)mem; }
static void missing(DrNativeCpu* cpu, u32 pc, u32 address, DrNativeMiss reason) {
    (void)cpu; (void)pc; (void)address;
    longjmp(returned, reason == DR_NATIVE_MISS_TARGET ? 1 : 2);
}

static bool misses(DrNativeCpu* cpu, u32 address) {
    const int reason = setjmp(returned);
    if (reason)
        return reason == 1;
    (void)dr_native_linked(cpu, DR_NATIVE_LINK_BASE, address);
    return false;
}

int main(void) {
    static DrNativeFunction table[DR_NATIVE_LINK_SIZE / 4u];
    table[0x40 / 4] = target;
    DrNativeCpu cpu = {.linked = table, .fallback = missing};
    CHECK(!misses(&cpu, 0x02000040u) && dr_native_linked(&cpu, DR_NATIVE_LINK_BASE, 0x02000040u) == target);
    /* An address that only the GameCube mirror bits separate is another one. */
    CHECK(misses(&cpu, 0x42000040u) && misses(&cpu, 0x82000040u) && misses(&cpu, 0xc2000040u));
    CHECK(misses(&cpu, 0x02100000u) && misses(&cpu, 0x01fffffcu));
    return 0;
}
