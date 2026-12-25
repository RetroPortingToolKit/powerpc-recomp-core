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
    size_t branch_tables;
    size_t helpers;
    size_t call_seeds;
    size_t prologue_seeds;
    size_t pointer_seeds;
    size_t tail_seeds;
    size_t gap_seeds;
    size_t stray_pointers; /* relocated code addresses that are no place the host can enter */
    u32 covered_bytes;
    u32 text_bytes;
} DrDiscoveryStats;

typedef struct {
    u32 address;
    u32 size;
    const u8* bytes;
} DrDiscoveryRange;

/* A word that the loader relocates to a code address. */
typedef struct {
    u32 site;
    u32 target;
} DrDiscoveryPointer;

/* Any linked image. A container with complete relocations supplies pointers:
 * data words are then no evidence by themselves, since a small link address
 * looks like ordinary data. branch_tables admits the Green Hills switch, whose
 * bctr enters a run of branches placed directly behind it. `loaded` lists, by
 * address, branches whose target the loader sets: their linked word says
 * nothing about the module. */
typedef struct {
    const DrDiscoveryRange* text;
    size_t text_count;
    const DrDiscoveryRange* data;
    size_t data_count;
    const u32* entries;
    size_t entry_count;
    const DrDiscoveryPointer* pointers;
    size_t pointer_count;
    const u32* loaded;
    size_t loaded_count;
    bool relocated;
    bool branch_tables;
} DrDiscoveryInput;

bool dr_discover_image_functions(const DrDiscoveryInput* input, DrNativeSymbols* result, DrDiscoveryStats* stats);
bool dr_discover_functions(const DOLFile* dol, DrNativeSymbols* result, DrDiscoveryStats* stats);

/* Writes a decomp-toolkit symbols.txt that dr_native_symbols_read accepts. */
bool dr_write_discovered_symbols(FILE* out, const DrNativeSymbols* symbols);

/* dolrecomp discover-functions <main.dol> <symbols.txt> */
int dr_discover_functions_main(int argc, char** argv);

#endif
