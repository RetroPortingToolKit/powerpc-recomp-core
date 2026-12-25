/* SPDX-License-Identifier: MIT */
#include "analysis/function_discovery.h"
#include "common/types.h"
#include <stdio.h>
#include <string.h>

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, "\n"); \
        return 0; \
    } \
} while (0)

#define TEXT 0x80003100u
#define DATA 0x80010000u

/* A small CodeWarrior-shaped program:
 *   3100 main      mflr; stwu; bl leaf; bl switcher; b tail
 *   3114 leaf      blr
 *   3118 switcher  cmplwi/bgt + lis/slwi/addi/lwzx/mtctr/bctr, 3 cases + default
 *   3158 tail      reached only by main's tail branch
 *   3160 callback  reached only through a code pointer in data
 *   3168 _savegpr_14.._31 helper run
 *   31B4 orphan    referenced by nothing
 * Data: the switch table, then the callback pointer. */
static const u32 text_words[] = {
    0x7C0802A6u, 0x9421FFF0u, 0x4800000Du, 0x4800000Du, 0x48000048u,
    0x4E800020u,
    0x28030002u, 0x41810034u, 0x3C808001u, 0x5460103Au, 0x38840000u, 0x7C04002Eu, 0x7C0903A6u, 0x4E800420u,
    0x38600000u, 0x4E800020u, 0x38600001u, 0x4E800020u, 0x38600002u, 0x4E800020u, 0x3860FFFFu, 0x4E800020u,
    0x38600005u, 0x4E800020u,
    0x38600007u, 0x4E800020u,
};
static const u32 data_words[] = {0x80003138u, 0x80003140u, 0x80003148u, 0x80003160u};

static int write_program(const char* path) {
    u8 file[0x100 + 0x100 + 0x10];
    memset(file, 0, sizeof(file));
    u32 text_size = 0;
    for (size_t i = 0; i < sizeof(text_words) / 4; ++i, text_size += 4)
        write_be32(file + 0x100 + text_size, text_words[i]);
    for (u32 n = 14; n <= 31; ++n, text_size += 4)
        write_be32(file + 0x100 + text_size, (36u << 26) | (n << 21) | (11u << 16) | ((u32)(-(s32)((32 - n) * 4)) & 0xFFFFu));
    write_be32(file + 0x100 + text_size, 0x4E800020u); text_size += 4;
    write_be32(file + 0x100 + text_size, 0x38600009u); text_size += 4;
    write_be32(file + 0x100 + text_size, 0x4E800020u); text_size += 4;
    const u32 data_offset = 0x100 + text_size;
    for (size_t i = 0; i < sizeof(data_words) / 4; ++i)
        write_be32(file + data_offset + i * 4, data_words[i]);

    write_be32(file + 0x00, 0x100);
    write_be32(file + 0x1C, data_offset);
    write_be32(file + 0x48, TEXT);
    write_be32(file + 0x64, DATA);
    write_be32(file + 0x90, text_size);
    write_be32(file + 0xAC, sizeof(data_words));
    write_be32(file + 0xE0, TEXT);

    FILE* out = fopen(path, "wb");
    if (!out)
        return 0;
    const size_t size = data_offset + sizeof(data_words);
    int ok = fwrite(file, 1, size, out) == size;
    return fclose(out) == 0 && ok;
}

static const DrNativeSymbol* function_at(const DrNativeSymbols* s, u32 address) {
    const DrNativeSymbol* symbol = dr_native_symbol_at(s, address);
    return symbol && symbol->kind == DR_NATIVE_FUNCTION ? symbol : NULL;
}

static int expect(const DrNativeSymbols* s) {
    static const struct { u32 address, size; } functions[] = {
        {0x80003100u, 0x14}, {0x80003114u, 0x4}, {0x80003118u, 0x40},
        {0x80003158u, 0x8}, {0x80003160u, 0x8}, {0x800031B4u, 0x8},
    };
    size_t count = 0;
    for (size_t i = 0; i < s->count; ++i)
        count += s->entries[i].kind == DR_NATIVE_FUNCTION;
    CHECK(count == sizeof(functions) / sizeof(functions[0]), "found %zu functions", count);
    for (size_t i = 0; i < count; ++i) {
        const DrNativeSymbol* f = function_at(s, functions[i].address);
        CHECK(f, "no function at %08X", functions[i].address);
        CHECK(f->size == functions[i].size, "function %08X size %X, expected %X",
              functions[i].address, f->size, functions[i].size);
    }
    const DrNativeSymbol* table = dr_native_symbol_at(s, DATA);
    CHECK(table && table->kind == DR_NATIVE_JUMP_TABLE && table->size == 12, "switch table not recovered");
    CHECK(!dr_native_symbol_at(s, DATA + 12), "code pointer listed as a table");
    const DrNativeSymbol* helper = dr_native_symbol_at(s, 0x80003168u);
    CHECK(helper && helper->kind == DR_NATIVE_SAVE_GPR && helper->first_register == 14, "helper body missing");
    helper = dr_native_symbol_at(s, 0x80003168u + 4u * 17u);
    CHECK(helper && helper->kind == DR_NATIVE_SAVE_GPR && helper->first_register == 31, "_savegpr_31 missing");
    CHECK(!dr_native_function_containing(s, 0x80003170u), "helper interior inside a function");
    return 1;
}

static int test_discovery(void) {
    const char* path = "test_discovery.dol";
    CHECK(write_program(path), "cannot write DOL");
    DOLFile dol;
    CHECK(dol_load(&dol, path), "cannot load DOL");
    DrNativeSymbols symbols;
    DrDiscoveryStats stats;
    const bool ok = dr_discover_functions(&dol, &symbols, &stats);
    dol_free(&dol);
    remove(path);
    CHECK(ok, "discovery failed");
    CHECK(stats.covered_bytes == stats.text_bytes, "covered %u of %u bytes", stats.covered_bytes, stats.text_bytes);
    CHECK(stats.call_seeds == 2 && stats.tail_seeds == 1 && stats.pointer_seeds == 1 && stats.gap_seeds == 1,
          "seed origins %zu/%zu/%zu/%zu", stats.call_seeds, stats.tail_seeds, stats.pointer_seeds, stats.gap_seeds);
    int result = expect(&symbols);

    /* The written map reads back through the decomp symbol reader unchanged. */
    FILE* file = tmpfile();
    CHECK(file && dr_write_discovered_symbols(file, &symbols), "cannot write symbols");
    rewind(file);
    DrNativeSymbols read;
    CHECK(dr_native_symbols_read(file, NULL, 0, &read), "written symbols do not parse");
    fclose(file);
    CHECK(read.count == symbols.count, "read %zu of %zu symbols", read.count, symbols.count);
    for (size_t i = 0; i < read.count && result; ++i)
        result = read.entries[i].address == symbols.entries[i].address &&
                 read.entries[i].kind == symbols.entries[i].kind &&
                 read.entries[i].size == symbols.entries[i].size &&
                 read.entries[i].first_register == symbols.entries[i].first_register;
    CHECK(result, "round trip differs");
    dr_native_symbols_free(&read);
    dr_native_symbols_free(&symbols);
    return 1;
}

/* Small functions that only code addresses in data or in address operands name,
 * behind code that seems to run into them or to end with them. */
#define PLACE(word) (0x02000020u + (word) * 4u)
#define SITES 0x10000000u
#define CALL(from, to) (0x48000001u | (((u32)(to) - (u32)(from)) * 4u & 0x03FFFFFCu))
#define JUMP(from, to) (CALL(from, to) & ~1u)

enum {
    MAIN = 0, RESET = 7, GETTER = 8, NEXT = 10, EMPTY = 11, SPIN = 12, FATAL = 14, METHOD = 16, ADJUST = 19,
    ADJUSTED = 21, PADDING = 23, ALIGNED = 25, OUTER = 27, INNER = 28, OUTER_END = 30, NAMED_WORDS = 32,
};
static const u32 named_words[NAMED_WORDS] = {
    CALL(0, RESET), CALL(1, NEXT), CALL(2, SPIN), CALL(3, FATAL), CALL(4, ADJUST), CALL(5, OUTER), 0x4E800020u,
    JUMP(RESET, MAIN),                          /* a tail call */
    0x80630008u, 0x4E800020u,                   /* getter: lwz r3,8(r3) */
    JUMP(NEXT, MAIN),
    0x4E800020u,                                /* empty */
    JUMP(SPIN, SPIN), 0x4E800020u,              /* never returns; nothing names its blr */
    0x38600001u, CALL(FATAL + 1, MAIN),         /* the call never returns */
    0x9421FFF0u, 0x38210010u, 0x4E800020u,      /* method */
    0x3863FFF8u, 0x48000004u,                   /* adjusts r3 for the next function */
    0x80630004u, 0x4E800020u,
    0x60000000u, 0x60000000u,
    0x38600003u, 0x4E800020u,                   /* aligned */
    JUMP(OUTER, OUTER_END),
    0x38600004u, 0x4E800020u,                   /* inner */
    0x38600005u, 0x4E800020u,
};
/* The return of main's first call, and the middle of method, start nothing. */
static const u32 named[] = {GETTER, EMPTY, METHOD, ADJUSTED, ALIGNED, INNER, MAIN + 1, METHOD + 1};
enum { NAMED = sizeof(named) / sizeof(named[0]) };

typedef struct { u32 word, size; } Extent;

static int expect_extents(const DrNativeSymbols* s, const Extent* extents, size_t expected) {
    size_t count = 0;
    for (size_t i = 0; i < s->count; ++i)
        count += s->entries[i].kind == DR_NATIVE_FUNCTION;
    CHECK(count == expected, "found %zu functions, expected %zu", count, expected);
    for (size_t i = 0; i < expected; ++i) {
        const DrNativeSymbol* f = function_at(s, PLACE(extents[i].word));
        CHECK(f, "no function at word %u", extents[i].word);
        CHECK(f->size == extents[i].size, "function at word %u has size %X, expected %X", extents[i].word, f->size,
              extents[i].size);
    }
    return 1;
}

static int test_named_functions(void) {
    u8 code[NAMED_WORDS * 4], words[NAMED * 4];
    DrDiscoveryPointer pointers[NAMED];
    for (u32 i = 0; i < NAMED_WORDS; ++i)
        write_be32(code + i * 4u, named_words[i]);
    for (u32 i = 0; i < NAMED; ++i) {
        write_be32(words + i * 4u, PLACE(named[i]));
        /* The empty function is named by the operands of an instruction. */
        pointers[i] = (DrDiscoveryPointer){named[i] == EMPTY ? PLACE(FATAL) : SITES + i * 4u, PLACE(named[i])};
    }
    const u32 entry = PLACE(MAIN);
    const DrDiscoveryRange text = {PLACE(0), sizeof(code), code}, data = {SITES, sizeof(words), words};
    DrDiscoveryInput input = {.text = &text, .text_count = 1, .data = &data, .data_count = 1,
        .entries = &entry, .entry_count = 1, .pointers = pointers, .pointer_count = NAMED,
        .relocated = true, .branch_tables = true};
    DrNativeSymbols symbols;
    DrDiscoveryStats stats;

    static const Extent relocated[] = {
        {MAIN, 28}, {RESET, 4}, {GETTER, 8}, {NEXT, 4}, {EMPTY, 4}, {SPIN, 8}, {FATAL, 8}, {METHOD, 12}, {ADJUST, 8},
        {ADJUSTED, 8}, {PADDING, 8}, {ALIGNED, 8}, {OUTER, 4}, {INNER, 8}, {OUTER_END, 8},
    };
    CHECK(dr_discover_image_functions(&input, &symbols, &stats), "discovery with relocations failed");
    int result = expect_extents(&symbols, relocated, sizeof(relocated) / sizeof(relocated[0]));
    dr_native_symbols_free(&symbols);
    CHECK(result, "with relocations");
    CHECK(stats.covered_bytes == stats.text_bytes, "covered %u of %u bytes", stats.covered_bytes, stats.text_bytes);
    CHECK(stats.pointer_seeds == 6, "%zu pointer seeds", stats.pointer_seeds);
    CHECK(stats.stray_pointers == 1, "%zu stray pointers", stats.stray_pointers); /* the middle of method */

    /* Plain words, as in a DOL, name only what no control flow reaches and no
     * reached code follows: inside a body they may be cases of a switch. */
    static const Extent plain[] = {
        {MAIN, 28}, {RESET, 4}, {GETTER, 8}, {NEXT, 4}, {EMPTY, 4}, {SPIN, 8}, {FATAL, 20}, {ADJUST, 16},
        {PADDING, 16}, {OUTER, 20},
    };
    input.pointers = NULL;
    input.pointer_count = 0;
    input.relocated = input.branch_tables = false;
    CHECK(dr_discover_image_functions(&input, &symbols, &stats), "discovery without relocations failed");
    result = expect_extents(&symbols, plain, sizeof(plain) / sizeof(plain[0]));
    dr_native_symbols_free(&symbols);
    CHECK(result, "without relocations");
    CHECK(stats.pointer_seeds == 2, "%zu pointer seeds", stats.pointer_seeds);
    return 1;
}

int main(void) {
    if (!test_discovery() || !test_named_functions())
        return 1;
    printf("function discovery: PASS\n");
    return 0;
}
