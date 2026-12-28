/* SPDX-License-Identifier: MIT */
/* The GameCube function ABI with a caller's link window and no address
 * mirror. The defaults are what native_function_execute runs with. */
#include "backend/native_function_fp.h"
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

static unsigned bus;
static u32 bus_read(DrNativeCpu* cpu, u32 ea, unsigned bytes) {
    (void)cpu; (void)ea; (void)bytes;
    ++bus;
    return 0;
}
static void bus_write(DrNativeCpu* cpu, u32 ea, unsigned bytes, u32 value) {
    (void)cpu; (void)ea; (void)bytes; (void)value;
    ++bus;
}

/* The accesses resolved in the generated body know the same window. */
static int memory(void) {
    static u8 ram[8192];
    DrNativeCpu cpu = {.mem1 = ram, .mem1_size = sizeof(ram), .direct_stores = true, .read = bus_read, .write = bus_write};
    const u32 at = DR_NATIVE_MEMORY_BASE + 0x40u;
    dr_native_memory_write(&cpu, NULL, at, 4, 0x01020304u, true, 0);
    CHECK(ram[0x40] == 1 && ram[0x43] == 4 && dr_native_memory_read(&cpu, NULL, at, 4, true, 0) == 0x01020304u);
    dr_native_store_double(&cpu, NULL, at + 8u, -2.5, true, 0);
    CHECK(ram[0x48] == 0xc0 && dr_native_load_double(&cpu, NULL, at + 8u, true, 0) == -2.5 && !bus);
    static const u32 elsewhere[] = {0x50000040u, 0x80000040u, 0xc0000040u};
    for (unsigned i = 0; i < 3u; ++i) {
        bus = 0;
        (void)dr_native_memory_read(&cpu, NULL, elsewhere[i], 4, true, 0);
        dr_native_memory_write(&cpu, NULL, elsewhere[i], 4, 0, true, 0);
        CHECK(bus == 2u && ram[0x40] == 1);
    }
    return 0;
}

int main(void) {
    if (memory())
        return 1;
    static DrNativeFunction table[DR_NATIVE_LINK_SIZE / 4u];
    table[0x40 / 4] = target;
    DrNativeCpu cpu = {.linked = table, .fallback = missing};
    CHECK(!misses(&cpu, 0x02000040u) && dr_native_linked(&cpu, DR_NATIVE_LINK_BASE, 0x02000040u) == target);
    /* An address that only the GameCube mirror bits separate is another one. */
    CHECK(misses(&cpu, 0x42000040u) && misses(&cpu, 0x82000040u) && misses(&cpu, 0xc2000040u));
    CHECK(misses(&cpu, 0x02100000u) && misses(&cpu, 0x01fffffcu));
    return 0;
}
