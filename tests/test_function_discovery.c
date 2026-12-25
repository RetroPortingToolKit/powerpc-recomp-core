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

/* One small program per rule about addresses that name the inside of a body.
 * Word 0 calls word 3 or 4, and word 2 is no code. */
#define HIGH(address) ((((address) + 0x8000u) >> 16) & 0xffffu)
#define LOW(address) ((address) & 0xffffu)
#define IF_GREATER(from, to) (0x41810000u | (((u32)(to) - (u32)(from)) * 4u & 0xfffcu))
#define IF_EQUAL(from, to) (0x41820000u | (((u32)(to) - (u32)(from)) * 4u & 0xfffcu))

enum { PROGRAM_WORDS = 36, PROGRAM_DATA = 6, PROGRAM_POINTERS = 8 };
#define NOTHING 0xffffffffu
typedef struct {
    const char* name;
    u32 code[PROGRAM_WORDS], words;
    u32 data[PROGRAM_DATA];
    DrDiscoveryPointer pointers[PROGRAM_POINTERS];
    size_t pointer_count;
    Extent extents[6];
    size_t extent_count;
    u32 table, table_size; /* the word of data where the first table begins */
    DrNativeSymbolKind table_kind;
    size_t tables, switches, calls; /* recovered tables, and the bctrs of each kind */
    u32 unknown, runs_on;           /* the word of the only one, or NOTHING */
} Program;

/* A data word that the loader sets to a code address. */
static void name_word(Program* p, u32 word, u32 target) {
    p->data[word] = PLACE(target);
    p->pointers[p->pointer_count++] = (DrDiscoveryPointer){SITES + word * 4u, PLACE(target)};
}

static int check_symbols(const Program* p, const DrNativeSymbols* s, const DrDiscoveryNotes* notes) {
    if (!expect_extents(s, p->extents, p->extent_count))
        return 0;
    size_t tables = 0;
    for (size_t i = 0; i < s->count; ++i)
        tables += s->entries[i].kind != DR_NATIVE_FUNCTION;
    const DrNativeSymbol* table = dr_native_symbol_at(s, SITES + p->table * 4u);
    CHECK(tables == p->tables, "%zu tables", tables);
    CHECK(!p->table_size || (table && table->kind == p->table_kind && table->size == p->table_size), "table not recovered");
    size_t kinds[3] = {0};
    u32 unknown = 0;
    for (size_t i = 0; i < notes->branch_count; ++i) {
        ++kinds[notes->branches[i].kind];
        if (notes->branches[i].kind == DR_BRANCH_UNKNOWN)
            unknown = notes->branches[i].address;
    }
    CHECK(kinds[DR_BRANCH_SWITCH] == p->switches && kinds[DR_BRANCH_POINTER] == p->calls &&
          kinds[DR_BRANCH_UNKNOWN] == (p->unknown != NOTHING) && (p->unknown == NOTHING || unknown == PLACE(p->unknown)),
          "%zu switches, %zu calls through pointers, %zu unknown", kinds[DR_BRANCH_SWITCH], kinds[DR_BRANCH_POINTER],
          kinds[DR_BRANCH_UNKNOWN]);
    CHECK(notes->runs_on_count == (p->runs_on != NOTHING) &&
          (p->runs_on == NOTHING || notes->runs_on[0] == PLACE(p->runs_on)), "%zu run on", notes->runs_on_count);
    return 1;
}

/* The same symbols whatever the order of the relocations, and with each of
 * them there twice. */
static int check_program(const Program* p) {
    u8 code[PROGRAM_WORDS * 4], words[PROGRAM_DATA * 4];
    for (u32 i = 0; i < p->words; ++i)
        write_be32(code + i * 4u, p->code[i]);
    for (u32 i = 0; i < PROGRAM_DATA; ++i)
        write_be32(words + i * 4u, p->data[i]);
    const u32 entry = PLACE(0);
    const DrDiscoveryRange text = {PLACE(0), p->words * 4u, code}, data = {SITES, sizeof(words), words};
    const size_t count = p->pointer_count;
    for (size_t variant = 0; variant < 4u * count; ++variant) {
        DrDiscoveryPointer pointers[PROGRAM_POINTERS * 2];
        const bool backwards = variant & 1u, twice = variant & 2u;
        for (size_t i = 0; i < count; ++i) {
            const size_t from = (i + variant / 4u) % count;
            pointers[i] = p->pointers[backwards ? count - 1u - from : from];
            pointers[count + i] = p->pointers[from];
        }
        DrDiscoveryNotes notes = {0};
        const DrDiscoveryInput input = {.text = &text, .text_count = 1, .data = &data, .data_count = 1,
            .entries = &entry, .entry_count = 1, .pointers = pointers, .pointer_count = twice ? count * 2u : count,
            .relocated = true, .branch_tables = true, .notes = &notes};
        DrNativeSymbols symbols;
        DrDiscoveryStats stats;
        CHECK(dr_discover_image_functions(&input, &symbols, &stats), "%s: discovery failed", p->name);
        int result = check_symbols(p, &symbols, &notes);
        if (result && stats.covered_bytes != stats.text_bytes - 4u) {
            fprintf(stderr, "covered %u of %u bytes\n", stats.covered_bytes, stats.text_bytes);
            result = 0;
        }
        dr_native_symbols_free(&symbols);
        dr_discovery_notes_free(&notes);
        CHECK(result, "%s, relocation order %zu", p->name, variant);
    }
    return 1;
}

/* The ways a compiler selects a case: lwzx; add and lwz; a table of distances
 * from itself, whose address the last form keeps in the stack frame. */
enum { INDEXED, SUMMED, RELATIVE, FRAMED, FORMS };
static const u32 form_words[FORMS] = {8, 9, 9, 11};

static u32 put_switch(u32* code, u32 at, int form, u32 table, u32 otherwise) {
    const u32 first = at;
    code[at++] = 0x28030002u; /* cmplwi r3,2 */
    code[at] = IF_GREATER(at, otherwise);
    ++at;
    code[at++] = 0x3C800000u | HIGH(table); /* lis r4 */
    code[at++] = 0x5460103Au;               /* slwi r0,r3,2 */
    code[at++] = 0x38840000u | LOW(table);  /* addi r4,r4 */
    switch (form) {
    case INDEXED:
        code[at++] = 0x7C04002Eu; /* lwzx r0,r4,r0 */
        break;
    case SUMMED:
        code[at++] = 0x7C840214u; /* add r4,r4,r0 */
        code[at++] = 0x80040000u; /* lwz r0,0(r4) */
        break;
    case RELATIVE:
        code[at++] = 0x7C04002Eu;
        code[at++] = 0x7C002214u; /* add r0,r0,r4 */
        break;
    default:
        code[at++] = 0x90810008u; /* stw r4,8(r1) */
        code[at++] = 0x80A10008u; /* lwz r5,8(r1) */
        code[at++] = 0x7C05002Eu; /* lwzx r0,r5,r0 */
        code[at++] = 0x7C002A14u; /* add r0,r0,r5 */
        break;
    }
    code[at++] = 0x7C0903A6u; /* mtctr r0 */
    code[at++] = 0x4E800420u;
    return at - first;
}

/* A leaf with a switch. Hidden, only a data word names it, and it lies behind
 * a branch over it: neither it nor its cases are reached at first. */
static int test_switch(int form, bool hidden) {
    static const char* const names[FORMS] = {"lwzx switch", "add and lwz switch", "relative switch", "switch in the frame"};
    enum { LEAF = 4, TABLE = 2 };
    const u32 cases = LEAF + form_words[form], end = cases + 6u, table = SITES + TABLE * 4u;
    const bool relative = form >= RELATIVE;
    const u32 targets[3] = {cases, cases + 2u, cases + 3u};
    Program p = {.name = names[form], .words = end + 2u, .table = TABLE, .table_size = 12, .tables = 1, .switches = 1,
                 .unknown = NOTHING, .runs_on = NOTHING,
                 .table_kind = relative ? DR_NATIVE_RELATIVE_JUMP_TABLE : DR_NATIVE_JUMP_TABLE};
    p.code[0] = CALL(0, hidden ? 3 : LEAF);
    p.code[1] = 0x4E800020u;
    p.code[3] = hidden ? JUMP(3, end) : 0x4E800020u;
    CHECK(put_switch(p.code, LEAF, form, table, cases + 4u) == form_words[form], "switch size");
    p.code[cases] = 0x38600000u;
    p.code[cases + 1u] = JUMP(cases + 1u, cases + 4u);
    p.code[cases + 2u] = 0x38600001u;
    p.code[cases + 3u] = 0x38600002u;
    p.code[cases + 4u] = 0x38630001u;
    p.code[cases + 5u] = 0x4E800020u;
    p.code[end] = 0x38600005u;
    p.code[end + 1u] = 0x4E800020u;
    name_word(&p, 0, LEAF);
    for (u32 i = 0; i < 3; ++i) {
        if (relative)
            p.data[TABLE + i] = PLACE(targets[i]) - table;
        else
            name_word(&p, TABLE + i, targets[i]);
    }
    const Extent extents[] = {{0, 8}, {3, 4}, {LEAF, (end - LEAF) * 4u}, {end, 8}};
    memcpy(p.extents, extents, sizeof(extents));
    p.extent_count = 4;
    return check_program(&p);
}

/* The code does not show the table address, so only the relocations show the
 * table: three addresses in a row that name parts of the function with the
 * switch. With one of them elsewhere it is no table of that switch. Nothing is
 * split then, and the branch is unknown. */
static int test_unnamed_table(bool complete) {
    static const u32 code[] = {
        CALL(0, 3), 0x4E800020u, 0,
        0x7C7E1B78u,                                                 /* mr r30,r3 */
        0x28030002u, IF_GREATER(5, 15), 0x5460103Au, 0x7C1E002Eu,    /* lwzx r0,r30,r0 */
        0x7C0903A6u, 0x4E800420u,
        0x38600001u, JUMP(11, 15), 0x38600002u, JUMP(13, 15), 0x38600003u,
        0x38630001u, 0x4E800020u,
    };
    Program p = {.name = complete ? "unnamed table" : "incomplete table", .words = sizeof(code) / 4, .table = 1,
                 .table_size = complete ? 12 : 0, .table_kind = DR_NATIVE_JUMP_TABLE, .tables = complete, .switches = complete,
                 .unknown = complete ? NOTHING : 9,
                 .runs_on = NOTHING, .extents = {{0, 8}, {3, 56}}, .extent_count = 2};
    memcpy(p.code, code, sizeof(code));
    name_word(&p, 1, 10);
    name_word(&p, 2, 12);
    name_word(&p, 3, complete ? 14 : 0);
    return check_program(&p);
}

/* The same, and nothing before the bctr reaches a word behind the cases or in
 * them. They are named one by one: still no functions of their own. */
static int test_unknown_switch(void) {
    static const u32 code[] = {
        CALL(0, 3), 0x4E800020u, 0,
        0x7C7E1B78u, 0x28030001u, 0x4081000Cu,                       /* mr r30,r3; cmplwi r3,1; ble 8 */
        0x38600009u, 0x4E800020u,
        0x5460103Au, 0x7C1E002Eu, 0x7C0903A6u, 0x4E800420u,
        0x38600001u, JUMP(13, 16), 0x38600002u, JUMP(15, 16),
        0x38630001u, 0x4E800020u,
    };
    Program p = {.name = "unknown switch", .words = sizeof(code) / 4, .unknown = 11, .runs_on = NOTHING,
                 .extents = {{0, 8}, {3, 60}}, .extent_count = 2};
    memcpy(p.code, code, sizeof(code));
    name_word(&p, 0, 12);
    name_word(&p, 2, 14);
    return check_program(&p);
}

/* Two switches of one function close to each other, the second one without the
 * lwzx of the first. The second leads back to a case of the first. */
static int test_two_switches(void) {
    Program p = {.name = "two switches", .words = 32, .table = 0, .table_size = 12, .table_kind = DR_NATIVE_JUMP_TABLE,
                 .tables = 2, .switches = 2, .unknown = NOTHING, .runs_on = NOTHING,
                 .extents = {{0, 8}, {3, 116}}, .extent_count = 2};
    static const u32 targets[6] = {11, 13, 13, 24, 26, 26};
    p.code[0] = CALL(0, 3);
    p.code[1] = 0x4E800020u;
    CHECK(put_switch(p.code, 3, INDEXED, SITES, 30) == 8 && put_switch(p.code, 15, SUMMED, SITES + 12u, 28) == 9, "switch size");
    for (u32 i = 0; i < 2; ++i) {
        const u32 at = i ? 24 : 11, end = i ? 28 : 15;
        p.code[at] = 0x38600001u;
        p.code[at + 1u] = JUMP(at + 1u, end);
        p.code[at + 2u] = 0x38600002u;
        p.code[at + 3u] = JUMP(at + 3u, end);
    }
    p.code[28] = 0x2C030000u; /* cmpwi r3,0 */
    p.code[29] = IF_EQUAL(29, 11);
    p.code[30] = 0x38630001u;
    p.code[31] = 0x4E800020u;
    for (u32 i = 0; i < 6; ++i)
        name_word(&p, i, targets[i]);
    return check_program(&p);
}

/* A switch as GCC writes it when only some of its arms call something: these
 * save the link register themselves (separate shrink-wrapping), so the mflr of
 * the first arm follows the bctr and that of another one the end of the arm
 * before it. They are no functions, with or without a bound for the table. An
 * arm that a data word names is one; an arm behind another function is one as
 * well, and that function stays. The table is read in every case. */
enum { ONE_FUNCTION, NO_BOUND, NAMED_ARM, ARM_ELSEWHERE, ARMS };
static int test_arms(int form) {
    static const char* const names[ARMS] = {"arms with their own prologue", "the same without a bound", "a named arm", "an arm elsewhere"};
    static const u32 code[] = {
        CALL(0, 3), 0x4E800020u, 0,
        0x28030003u, IF_GREATER(4, 29), 0x9421FFF0u,                 /* cmplwi r3,3; bgt; stwu r1,-16(r1) */
        0x3D200000u | HIGH(SITES), 0x39290000u | LOW(SITES),         /* lis r9; addi r9,r9 */
        0x5463103Au, 0x7D49182Eu, 0x7D2A4A14u,                       /* slwi r3,r3,2; lwzx r10,r9,r3; add r9,r10,r9 */
        0x7D2903A6u, 0x4E800420u,
        0x7C0802A6u, 0x90010014u, 0x38600001u, CALL(16, 0),          /* mflr r0; stw r0,20(r1); li r3,1; bl */
        0x80010014u, 0x7C0803A6u, JUMP(19, 21),                      /* lwz r0,20(r1); mtlr r0; b */
        0x38600002u, 0x38210010u, 0x4E800020u,                       /* li r3,2; addi r1,r1,16; blr */
        0x7C0802A6u, 0x90010014u, CALL(25, 0), 0x80010014u, 0x7C0803A6u, JUMP(28, 21),
        0x38600003u, 0x4E800020u,
        0x7C0802A6u, 0x4E800020u,                                    /* another function */
        0x38600004u, JUMP(34, 21),
    };
    static const struct { u32 words; Extent extents[4]; size_t count; } expected[ARMS] = {
        {31, {{0, 8}, {3, 112}}, 2},
        {29, {{0, 8}, {3, 104}}, 2},
        {31, {{0, 8}, {3, 80}, {23, 32}}, 3},
        {35, {{0, 8}, {3, 112}, {31, 8}, {33, 8}}, 4},
    };
    const u32 targets[4] = {13, 20, 23, form == ARM_ELSEWHERE ? 33 : 20};
    Program p = {.name = names[form], .words = expected[form].words, .table_size = 16, .table_kind = DR_NATIVE_RELATIVE_JUMP_TABLE,
                 .tables = 1, .switches = 1, .unknown = NOTHING, .runs_on = NOTHING, .extent_count = expected[form].count};
    memcpy(p.code, code, expected[form].words * 4u);
    memcpy(p.extents, expected[form].extents, sizeof(expected[form].extents));
    if (form == NO_BOUND)
        p.code[3] = p.code[4] = 0x60000000u;
    for (u32 i = 0; i < 4; ++i)
        p.data[i] = PLACE(targets[i]) - SITES;
    name_word(&p, 5, form == NAMED_ARM ? 23 : 3);
    return check_program(&p);
}

/* A tail call through an array of three small functions that only the array
 * names. They follow the caller, so the array looks like the table of a switch;
 * but each is complete in itself, and others may call it through the array. */
enum { ITS_OWN_ARRAY, INDEX_FIRST, OF_THE_CALLER, WITHOUT_BOUND, WITH_ANOTHER, ARRAYS };
static int test_call_table(int form) {
    static const char* const names[ARRAYS] = {"array of functions", "array of functions, index first", "array of the caller",
                                              "array without a bound", "array with a function from elsewhere"};
    enum { AT = 3, BEHIND = 13 };
    Program p = {.name = names[form], .words = BEHIND + 6, .calls = 1, .unknown = NOTHING, .runs_on = NOTHING,
                 .extents = {{0, 8}, {AT, 40}, {BEHIND, 8}, {BEHIND + 2, 8}, {BEHIND + 4, 8}}, .extent_count = 5};
    static const u32 bounded[8] = {0x28030002u, IF_GREATER(AT + 1, 11), 0x60000000u, 0x60000000u, 0x5460103Au, 0x7C1E002Eu,
                                   0x7C0903A6u, 0x4E800420u};
    p.code[0] = CALL(0, AT);
    p.code[1] = 0x4E800020u;
    if (form == ITS_OWN_ARRAY || form == WITH_ANOTHER)
        CHECK(put_switch(p.code, AT, INDEXED, SITES + 4u, 11) == 8, "switch size");
    else
        memcpy(p.code + AT, bounded, sizeof(bounded));
    if (form == INDEX_FIRST) {
        p.code[AT + 3] = 0x546C103Au;                    /* slwi r12,r3,2 */
        p.code[AT + 4] = 0x3D8C0000u | HIGH(SITES + 4u); /* addis r12,r12 */
        p.code[AT + 5] = 0x800C0000u | LOW(SITES + 4u);  /* lwz r0,(r12) */
    } else if (form == OF_THE_CALLER || form == WITHOUT_BOUND) {
        p.code[AT + 2] = 0x7C9E2378u; /* mr r30,r4 */
        if (form == WITHOUT_BOUND)
            p.code[AT] = 0x2C030002u; /* cmpwi r3,2 */
    }
    for (u32 i = 0; i < 4; ++i) {
        p.code[11 + 2 * i] = 0x38600000u + i;
        p.code[12 + 2 * i] = 0x4E800020u;
        if (i)
            name_word(&p, i, i == 3 && form == WITH_ANOTHER ? 0 : BEHIND + 2 * (i - 1));
    }
    if (form == WITH_ANOTHER)
        name_word(&p, 5, BEHIND + 4);
    return check_program(&p);
}

/* INNER lies behind a jump over it and only the operands of lis and addi, or
 * of lis and ori, name it. In a load the same operands are a place in memory. */
static int test_formed_address(u32 low, bool formed) {
    Program p = {.name = formed ? "formed address" : "loaded address", .words = 10, .unknown = NOTHING, .runs_on = NOTHING,
                 .code = {CALL(0, 3), 0x4E800020u, 0, 0x3C600000u | HIGH(PLACE(6)), low | LOW(PLACE(6)), JUMP(5, 8),
                          0x38600004u, 0x4E800020u, 0x38600005u, 0x4E800020u},
                 .pointers = {{PLACE(3) + 2u, PLACE(6)}, {PLACE(4) + 2u, PLACE(6)}}, .pointer_count = 2};
    static const Extent split[] = {{0, 8}, {3, 12}, {6, 8}, {8, 8}}, whole[] = {{0, 8}, {3, 28}};
    memcpy(p.extents, formed ? split : whole, formed ? sizeof(split) : sizeof(whole));
    p.extent_count = formed ? 4 : 2;
    return check_program(&p);
}

/* A named function between the parts of another: control crosses from its
 * second word into the last part, and from the middle part into that word. */
static int test_crossing_branches(void) {
    Program p = {.name = "crossing branches", .words = 13, .unknown = NOTHING, .runs_on = NOTHING,
                 .code = {CALL(0, 3), 0x4E800020u, 0, 0x2C030000u, IF_EQUAL(4, 8), JUMP(5, 10),
                          0x38600001u, JUMP(7, 11), 0x38600002u, JUMP(9, 7), 0x38600003u, 0x38630001u, 0x4E800020u},
                 .extents = {{0, 8}, {3, 12}, {6, 8}, {8, 8}, {10, 12}}, .extent_count = 5};
    name_word(&p, 0, 6);
    return check_program(&p);
}

/* An adjustment that runs into the method it is for. */
static int test_running_on(void) {
    Program p = {.name = "running on", .words = 7, .unknown = NOTHING, .runs_on = 3,
                 .code = {CALL(0, 3), 0x4E800020u, 0, 0x3863FFF8u, 0x9421FFF0u, 0x38210010u, 0x4E800020u},
                 .extents = {{0, 8}, {3, 4}, {4, 12}}, .extent_count = 3};
    name_word(&p, 0, 4);
    return check_program(&p);
}

static int test_programs(void) {
    for (int form = 0; form < FORMS; ++form)
        if (!test_switch(form, false) || !test_switch(form, true))
            return 0;
    for (int form = 0; form < ARMS; ++form)
        if (!test_arms(form))
            return 0;
    for (int form = 0; form < ARRAYS; ++form)
        if (!test_call_table(form))
            return 0;
    return test_unnamed_table(true) && test_unnamed_table(false) && test_unknown_switch() && test_two_switches() &&
           test_formed_address(0x38630000u, true) &&  /* addi r3,r3 */
           test_formed_address(0x60630000u, true) &&  /* ori r3,r3 */
           test_formed_address(0x80630000u, false) && /* lwz r3,(r3) */
           test_crossing_branches() && test_running_on();
}

int main(void) {
    if (!test_discovery() || !test_named_functions() || !test_programs())
        return 1;
    printf("function discovery: PASS\n");
    return 0;
}
