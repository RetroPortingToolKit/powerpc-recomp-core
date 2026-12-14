/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_FUNCTION_DISCOVERY_H
#define DOLRECOMP_FUNCTION_DISCOVERY_H

#include <stdio.h>
#include "analysis/native_functions.h"
#include "frontend/container/dol.h"

/* Recovers function extents, jump tables and register save/restore helpers
 * from an original DOL when no decompilation symbol map exists. The result
 * uses the same symbol kinds as dr_native_symbols_read, so function-native
 * emission is identical whichever source supplied the map. Discovery need
 * not be perfect: a branch into code no symbol covers stays an unbound edge
 * and runs through the counted interpreter fallback. */
typedef struct {
    size_t functions;
    size_t jump_tables;
    size_t helpers;
    size_t call_seeds;
    size_t prologue_seeds;
    size_t pointer_seeds;
    size_t tail_seeds;
    size_t gap_seeds;
    u32 covered_bytes;
    u32 text_bytes;
} DrDiscoveryStats;

bool dr_discover_functions(const DOLFile* dol, DrNativeSymbols* result, DrDiscoveryStats* stats);

/* Writes a decomp-toolkit symbols.txt that dr_native_symbols_read accepts. */
bool dr_write_discovered_symbols(FILE* out, const DrNativeSymbols* symbols);

/* dolrecomp discover-functions <main.dol> <symbols.txt> */
int dr_discover_functions_main(int argc, char** argv);

#endif
