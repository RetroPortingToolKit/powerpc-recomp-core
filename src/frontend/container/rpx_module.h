/* SPDX-License-Identifier: MPL-2.0 */
#ifndef DOLRECOMP_RPX_MODULE_H
#define DOLRECOMP_RPX_MODULE_H

/* The complete link view of a Wii U RPX or RPL: sections, symbols,
 * relocations, imports and exports. rpx.h reads executable sections only.
 *
 * Section mapping and relocation rules follow Cemu src/Cafe/OS/RPL/rpl.cpp.
 * The input is never written. Names point into the stored bytes, which the
 * module owns and which no patch or link changes. */
#include "../../common/types.h"
#include <stddef.h>

enum {
    RPX_SHT_PROGBITS = 1, RPX_SHT_SYMTAB = 2, RPX_SHT_STRTAB = 3, RPX_SHT_RELA = 4, RPX_SHT_NOBITS = 8,
    RPX_SHF_WRITE = 1, RPX_SHF_ALLOC = 2, RPX_SHF_EXEC = 4,
    RPX_STT_OBJECT = 1, RPX_STT_FUNC = 2,
    RPX_R_ADDR32 = 1, RPX_R_ADDR16_LO = 4, RPX_R_ADDR16_HI = 5, RPX_R_ADDR16_HA = 6, RPX_R_REL24 = 10,
    /* Halves of a value relative to the field itself; in data only. */
    RPX_R_REL16_HA = 251, RPX_R_REL16_HI = 252, RPX_R_REL16_LO = 253,
};
#define RPX_SHT_EXPORTS 0x80000001u
#define RPX_SHT_IMPORTS 0x80000002u
/* Addresses from here on belong to loader metadata, not to the program. */
#define RPX_LOADER_BASE 0xc0000000u

typedef struct {
    const char* name;
    u32 type, flags, address;
    u32 size; /* after decompression */
    u32 link, info;
    const u8* data;   /* NULL without file contents */
    const u8* stored; /* the same before any change; never written, and what names point into */
    u8* inflated;     /* `stored` of a compressed section */
    u8* owned;        /* `data` once it differs from `stored` */
} RpxSection;

typedef struct {
    const char* name;
    const char* library; /* import library, or NULL */
    u32 value, size;
    s32 section; /* index, or -1 */
    u16 raw_section;
    u8 type;
    bool weak;
} RpxSymbol;

typedef struct {
    u32 section; /* section that is patched */
    u32 address;
    u32 symbol;
    s32 addend;
    u8 type;
} RpxRelocation;

typedef struct {
    u8* file;
    size_t file_size;
    u32 entry;
    RpxSection* sections;
    u32 section_count;
    RpxSymbol* symbols;
    u32 symbol_count;
    RpxRelocation* relocations;
    u32 relocation_count;
} RpxModule;

/* False with a message on stderr; the module is then empty. */
bool rpx_module_load(RpxModule* module, const char* path);
void rpx_module_free(RpxModule* module);
/* Applies `address expected value` lines (hexadecimal, ascending) to words of
 * executable sections. Nothing changes unless every line is valid and every
 * expected word matches; the file is never written. */
bool rpx_module_patch_code(RpxModule* module, const char* path);
bool rpx_section_is_code(const RpxSection* section);
const RpxSection* rpx_module_section_at(const RpxModule* module, u32 address);

/* Everything a loader needs to place a module, by original address. */
enum { RPX_REGION_CODE, RPX_REGION_DATA, RPX_REGION_LOADER, RPX_REGION_COUNT };
typedef struct { u32 original, size, alignment; } RpxRegion;
typedef struct { u32 source, original, size, initialized, region; const char* name; } RpxPlanSection;
typedef struct { const char* library; const char* name; bool data; } RpxPlanImport;
typedef struct {
    u32 section, offset, kind;
    s32 symbol_section; /* plan section the symbol lies in, or -1 */
    u32 symbol_value;
    s32 addend;
    s32 import; /* or -1 */
} RpxPlanRelocation;
/* Whether the relocation puts an address into its field, or a half of one: S+A,
 * by R_PPC_ADDR32 and R_PPC_ADDR16_LO, _HI and _HA. Such a field names what is
 * there. A distance (S+A-P) names nothing. R_PPC_REL24 is that of a branch,
 * which the instruction shows. elf2rpl turns R_PPC_REL32, for which the loader
 * has no rule, into the halves 252 and 253; these are in the switch tables and
 * the unwind data of GCC, and Green Hills modules have none. */
bool rpx_names_address(const RpxPlanRelocation* relocation);
typedef struct { const char* name; bool data; u32 section, original; } RpxPlanExport;
/* The code address that calls to an import reach. */
typedef struct { u32 original, import; } RpxPlanThunk;
/* A word of code that a relocation changes. ADDR32 replaces all of it. */
typedef struct { u32 address, kind, relocation; } RpxPlanWord;
typedef struct { u32 first, end; } RpxPlanRange;

typedef struct {
    u32 entry;
    RpxRegion regions[RPX_REGION_COUNT];
    RpxPlanSection* sections;
    RpxPlanImport* imports;
    RpxPlanRelocation* relocations;
    RpxPlanExport* exports;
    RpxPlanThunk* thunks;  /* by address */
    RpxPlanWord* words;    /* by address */
    RpxPlanRange* ranges;  /* executable input, by address */
    u32 section_count, import_count, relocation_count, export_count, thunk_count, word_count, range_count;
} RpxPlan;

/* Names stay owned by the module, which must outlive the plan. */
bool rpx_plan_create(RpxPlan* plan, const RpxModule* module);
/* Writes into the sections of the module what a loader at the link addresses
 * writes for every relocation to a symbol of the module itself. The bytes in
 * the file need not agree: a loader overwrites them, so whoever reads code,
 * tables or pointers reads them after this. Fields of imports, absolute symbols
 * and undefined ones stay as they are; only the loader knows them. */
bool rpx_module_link(RpxModule* module, const RpxPlan* plan);
void rpx_plan_free(RpxPlan* plan);

#endif
