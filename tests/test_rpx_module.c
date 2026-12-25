/* SPDX-License-Identifier: MIT */
/* The link reader and planner: a valid synthetic module field by field, then
 * inputs that have to be refused. Given a path alone, writes the fixture. */
#include "rpx_fixture.h"
#include "analysis/function_discovery.h"
#include "frontend/container/rpx_module.h"
#ifdef DOLRECOMP_HAVE_ZLIB
#include <zlib.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static size_t name_bytes(const RpxPlan* plan) {
    size_t bytes = 0;
    for (u32 i = 0; i < plan->export_count; ++i)
        bytes += strlen(plan->exports[i].name);
    for (u32 i = 0; i < plan->import_count; ++i)
        bytes += strlen(plan->imports[i].name) + strlen(plan->imports[i].library);
    for (u32 i = 0; i < plan->section_count; ++i)
        bytes += strlen(plan->sections[i].name);
    return bytes;
}

/* What the generator does with an input before it looks at code: an accepted
 * plan has to survive the link, and linking changes no name. */
static bool plans(const char* path, const u8* bytes, size_t size) {
    RpxModule module;
    RpxPlan plan;
    if (!fx_write(path, bytes, size) || !rpx_module_load(&module, path))
        return false;
    const bool ok = rpx_plan_create(&plan, &module);
    if (ok) {
        const size_t names = name_bytes(&plan);
        if (!rpx_module_link(&module, &plan) || name_bytes(&plan) != names) {
            fprintf(stderr, "an accepted plan does not survive the link\n");
            abort();
        }
        rpx_plan_free(&plan);
    }
    rpx_module_free(&module);
    return ok;
}

typedef struct { size_t at; u32 value; } Edit;

static u8* edited(const Fx* f, const Edit* edits, size_t count) {
    u8* copy = malloc(f->file_size);
    if (!copy)
        abort();
    memcpy(copy, f->file, f->file_size);
    for (size_t i = 0; i < count; ++i)
        write_be32(copy + edits[i].at, edits[i].value);
    return copy;
}

static bool refuses(const char* path, const Fx* f, const Edit* edits, size_t count) {
    u8* copy = edited(f, edits, count);
    const bool refused = !plans(path, copy, f->file_size);
    free(copy);
    return refused;
}

static bool refuses_word(const char* path, const Fx* f, size_t at, u32 value) {
    const Edit edit = {at, value};
    return refuses(path, f, &edit, 1);
}

/* The file offset of the relocation of a text address. */
static size_t text_reloc(const Fx* f, u32 address) {
    u32 i = 0;
    while (f->text_relocs[i].address != address)
        if (++i == f->text_reloc_count)
            abort();
    return read_be32(f->file + fx_header(FX_SEC_RELA_TEXT, 4)) + i * 12u;
}

static int check_plan(const Fx* f, const RpxModule* module, const RpxPlan* plan) {
    CHECK(plan->entry == f->main);
    CHECK(plan->section_count == 8);
    CHECK(plan->range_count == 1 && plan->ranges[0].first == FX_TEXT && plan->ranges[0].end == FX_TEXT + f->word_count * 4u);
    /* The code region includes the unbacked thunk. */
    CHECK(plan->regions[RPX_REGION_CODE].original == FX_TEXT && plan->regions[RPX_REGION_CODE].size == f->thunk + 4u - FX_TEXT);
    CHECK(plan->regions[RPX_REGION_DATA].original == FX_RODATA &&
          plan->regions[RPX_REGION_DATA].size == FX_DATA + 0x140u - FX_RODATA);
    CHECK(plan->regions[RPX_REGION_LOADER].original == 0xc0000000u);
    CHECK(plan->sections[3].initialized == 0 && plan->sections[3].size == 0x40u);
    CHECK(plan->import_count == 2);
    CHECK(!strcmp(plan->imports[0].library, "testlib") && !strcmp(plan->imports[0].name, "host_add") && !plan->imports[0].data);
    CHECK(!strcmp(plan->imports[1].name, "host_value") && plan->imports[1].data);
    CHECK(plan->thunk_count == 1 && plan->thunks[0].original == f->thunk && plan->thunks[0].import == 0);
    CHECK(plan->export_count == 3);
    CHECK(!strcmp(plan->exports[0].name, "main") && plan->exports[0].original == f->main && !plan->exports[0].data);
    CHECK(!strcmp(plan->exports[1].name, "loop") && plan->exports[1].original == f->loop);
    CHECK(!strcmp(plan->exports[2].name, "counter") && plan->exports[2].original == FX_DATA && plan->exports[2].data);
    CHECK(plan->relocation_count == f->text_reloc_count + f->data_reloc_count + 1u);
    CHECK(plan->word_count == f->text_reloc_count);
    for (u32 i = 0; i < plan->word_count; ++i) {
        const RpxPlanRelocation* r = &plan->relocations[plan->words[i].relocation];
        CHECK(!i || plan->words[i-1].address < plan->words[i].address);
        CHECK(plan->words[i].kind == r->kind);
        const bool optional = plan->words[i].address - f->optional < 12u;
        CHECK((r->import >= 0) == (r->symbol_section < 0 && !optional) && (!optional || (r->symbol_section < 0 && !r->symbol_value)));
    }
    CHECK(rpx_module_section_at(module, FX_DATA) == &module->sections[FX_SEC_DATA]);
    CHECK(!rpx_module_section_at(module, 0x30000000u));
    return 0;
}

/* What the relocations make of the fields, by the relocation types of the
 * System V ABI, PowerPC Processor Supplement: R_PPC_ADDR32 is S+A, R_PPC_ADDR16_LO,
 * _HI and _HA are its low, high and adjusted high half, R_PPC_REL24 is the word
 * displacement S+A-P. The entries are of type SHT_RELA, whose addend is
 * explicit, so what a field held before is no part of its value. */
static int check_link(const Fx* f, RpxModule* module, const RpxPlan* plan) {
    const u32 call = f->stale_call + 4u - FX_TEXT, tail = f->stale_tail - FX_TEXT, field = f->stale_field - FX_TEXT;
    const RpxSection *text = &module->sections[FX_SEC_TEXT], *table = &module->sections[FX_SEC_RODATA];
    CHECK(read_be32(text->data + call) == FX_BL(f->stale_call + 4u, f->leaf));
    CHECK(rpx_module_link(module, plan));
    CHECK(read_be32(text->data + call) == FX_BL(f->stale_call + 4u, f->other));
    CHECK(read_be32(text->data + tail) == FX_B(f->stale_tail, f->other));
    /* $DATA + 0x9234 is 0x1000d234. */
    CHECK(read_be32(text->data + field) == 0x3c801001u && read_be32(text->data + field + 4u) == 0x3884d234u);
    CHECK(read_be32(text->data + field + 8u) == 0x3ca01000u && read_be32(text->data + field + 12u) == 0x60a5d234u);
    for (u32 i = 0; i < 3; ++i)
        CHECK(read_be32(table->data + (f->stale_table - FX_RODATA) + 4u * i) == f->stale_switch + 32u + 8u * i);
    /* Halves of S+A-P: Green Hills numbers 251 to 253, in Cemu's RPL loader. The
     * low half of the third one is negative, so its high half is one more. */
    const u8* halves = table->data + (f->distance - FX_RODATA);
    const u32 distance = FX_DATA - f->distance;
    CHECK(read_be16(halves) == distance >> 16 && read_be16(halves + 2u) == (distance & 0xffffu));
    CHECK(((distance + 0x9234u) & 0x8000u) && read_be16(halves + 4u) == (distance >> 16) + 1u && !read_be16(halves + 6u));
    /* Nothing else moved: neither the fields that agree nor those of imports
     * and undefined symbols, nor the file. */
    u32 changed = 0;
    for (u32 i = 0; i < f->word_count; ++i)
        changed += read_be32(text->data + 4u * i) != f->words[i];
    CHECK(changed == 6u);
    CHECK(module->file_size == f->file_size && !memcmp(module->file, f->file, f->file_size));
    return 0;
}

static int check_discovery(const Fx* f, const RpxModule* module, const RpxPlan* plan) {
    const RpxSection *code = &module->sections[FX_SEC_TEXT], *constants = &module->sections[FX_SEC_RODATA];
    const DrDiscoveryRange text = {code->address, code->size, code->data};
    const DrDiscoveryRange data = {constants->address, constants->size, constants->data};
    DrDiscoveryPointer pointers[FX_MAX_RELOCS];
    size_t count = 0;
    const u32 loaded = f->optional + 8u;
    for (u32 i = 0; i < plan->relocation_count; ++i)
        if (plan->relocations[i].import < 0 && plan->relocations[i].symbol_section >= 0 &&
            plan->relocations[i].kind < RPX_R_REL16_HA)
            pointers[count++] = (DrDiscoveryPointer){
                plan->sections[plan->relocations[i].section].original + plan->relocations[i].offset,
                plan->relocations[i].symbol_value + (u32)plan->relocations[i].addend};
    const DrDiscoveryInput input = {.text = &text, .text_count = 1, .data = &data, .data_count = 1,
        .entries = &plan->entry, .entry_count = 1, .pointers = pointers, .pointer_count = count,
        .loaded = &loaded, .loaded_count = 1,
        .relocated = true, .branch_tables = true};
    DrNativeSymbols symbols;
    DrDiscoveryStats stats;
    CHECK(dr_discover_image_functions(&input, &symbols, &stats));
    CHECK(stats.branch_tables == 2 && stats.jump_tables == 2);
    const DrNativeSymbol* branches = dr_native_symbol_at(&symbols, f->branch_switch + 28u);
    CHECK(branches && branches->kind == DR_NATIVE_BRANCH_TABLE && branches->size == 12u);
    branches = dr_native_symbol_at(&symbols, f->carry_switch + 32u);
    CHECK(branches && branches->kind == DR_NATIVE_BRANCH_TABLE && branches->size == 12u);
    /* Neither the branches nor the cases became functions of their own. */
    const DrNativeSymbol* function = dr_native_symbol_at(&symbols, f->branch_switch);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == f->carry_switch - f->branch_switch);
    function = dr_native_symbol_at(&symbols, f->carry_switch);
    CHECK(function && function->size == f->table_switch - f->carry_switch);
    function = dr_native_symbol_at(&symbols, f->table_switch);
    CHECK(function && function->size == f->loop - f->table_switch);
    function = dr_native_symbol_at(&symbols, f->stale_switch);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 64u);
    function = dr_native_symbol_at(&symbols, f->stale_table);
    CHECK(function && function->kind == DR_NATIVE_JUMP_TABLE && function->size == 12u);
    function = dr_native_symbol_at(&symbols, f->other);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 8u);
    for (u32 i = 0; i < f->case_count; ++i) {
        function = dr_native_symbol_at(&symbols, FX_CASES + i * 8u);
        CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 8u);
    }
    function = dr_native_symbol_at(&symbols, f->restore);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 4u);
    function = dr_native_symbol_at(&symbols, f->restore + 4u);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 24u);
    CHECK(stats.helpers == 4);
    function = dr_native_symbol_at(&symbols, f->merge);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 24u);
    function = dr_native_symbol_at(&symbols, f->merge_into);
    CHECK(function && function->size == 20u);
    function = dr_native_symbol_at(&symbols, f->merge_call);
    CHECK(function && function->size == 28u);
    function = dr_native_symbol_at(&symbols, f->counted);
    CHECK(function && function->size == 48u);
    function = dr_native_symbol_at(&symbols, f->enter_counted);
    CHECK(function && function->size == 36u);
    /* The functions of an array that a tail call goes through stay functions. */
    function = dr_native_symbol_at(&symbols, f->call_table);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 40u);
    for (u32 i = 0; i < 3; ++i) {
        function = dr_native_symbol_at(&symbols, f->called + 8u * i);
        CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 8u);
    }
    function = dr_native_symbol_at(&symbols, f->rejoin);
    CHECK(function && function->kind == DR_NATIVE_FUNCTION && function->size == 48u);
    function = dr_native_symbol_at(&symbols, f->sum);
    CHECK(function && function->size == 8u);
    function = dr_native_symbol_at(&symbols, f->save_gpr);
    CHECK(function && function->kind == DR_NATIVE_SAVE_GPR && function->size == 76u);
    function = dr_native_symbol_at(&symbols, fx_helper(f->rest_fpr, 30));
    CHECK(function && function->kind == DR_NATIVE_RESTORE_FPR && function->first_register == 30u && !function->size);
    /* The linked word of a branch the loader sets is no call of its own site. */
    CHECK(!dr_native_symbol_at(&symbols, loaded));
    function = dr_native_symbol_at(&symbols, f->optional);
    CHECK(function && function->size == 16u);
    /* Without the Green Hills form the bctr stays an indirect branch. */
    DrDiscoveryInput plain = input;
    plain.branch_tables = false;
    dr_native_symbols_free(&symbols);
    CHECK(dr_discover_image_functions(&plain, &symbols, &stats));
    CHECK(stats.branch_tables == 0);
    dr_native_symbols_free(&symbols);
    return 0;
}

/* The file offset of relocation `index` of .rodata, and of a word of it. */
static size_t data_reloc(const Fx* f, u32 index) {
    return read_be32(f->file + fx_header(FX_SEC_RELA_RODATA, 4)) + index * 12u;
}
static size_t constant(const Fx* f, u32 address) {
    return read_be32(f->file + fx_header(FX_SEC_RODATA, 4)) + (address - FX_RODATA);
}

/* Distances in data, as elf2rpl leaves them: R_PPC_REL32, S+A-P, becomes the
 * high half (252) at the word and the low half (253) behind it, whose addend is
 * two more. Four of them are the table of a GCC switch with two arms that save
 * the link register themselves. One leads to the middle of a body, where
 * nothing starts; R_PPC_ADDR32, S+A, names a function in just such a place.
 * SHT_RELA: what the words hold in the file is no part of the value.
 * The code and its table take the place of some cases of the fixture. */
static int check_distances(const Fx* f, const char* path) {
    enum { CASE = 8, WORDS = 36, CASES = WORDS / 2, TABLE_WORDS = 4, EDITS = WORDS + 3 * CASES + TABLE_WORDS + 1 };
    const u32 start = FX_CASES + CASE * 8u, table = f->case_table + CASE * 4u, body = start + 28u * 4u, loaded = f->optional + 8u;
    const u32 code[WORDS] = {
        0x28030003u, FX_BC(12, 1, 4, 104), 0x9421fff0u,                    /* cmplwi r3,3; bgt; stwu r1,-16(r1) */
        FX_D(15, 9, 0, FX_HA(table)), FX_D(14, 9, 9, FX_LO(table)),        /* lis r9; addi r9,r9 */
        0x5463103au, 0x7d49182eu, 0x7d2a4a14u, 0x7d2903a6u, FX_BCTR,       /* slwi, lwzx r10, add r9,r10,r9, mtctr */
        0x7c0802a6u, 0x90010014u, FX_LI(3, 1), FX_BL(start + 52u, f->leaf), 0x80010014u, 0x7c0803a6u, FX_B(64, 72),
        FX_LI(3, 2), 0x38210010u, FX_BLR,
        0x7c0802a6u, 0x90010014u, FX_BL(start + 88u, f->leaf), 0x80010014u, 0x7c0803a6u, FX_B(100, 72),
        FX_LI(3, 3), FX_BLR,
        FX_B(0, 20), FX_LI(3, 4), FX_BLR, FX_LI(3, 5), FX_BLR, FX_LI(3, 6), FX_BLR, 0,
    };
    /* S+A. A word of the table holds the distance of its case from the table,
     * not from itself, so the addend also has the offset of the word in it. */
    const u32 cases[TABLE_WORDS] = {start + 40u, start + 68u, start + 80u, start + 68u};
    const u32 targets[TABLE_WORDS + 1] = {cases[0], cases[1] + 4u, cases[2] + 8u, cases[3] + 12u, body + 4u};
    u32 first = 0;
    while (f->data_relocs[first].address != table)
        CHECK(++first < f->data_reloc_count);
    /* Not applied, applied, and neither. */
    for (int stored = 0; stored < 3; ++stored) {
        Edit edits[EDITS];
        size_t count = 0;
        for (u32 i = 0; i < WORDS; ++i)
            edits[count++] = (Edit){read_be32(f->file + fx_header(FX_SEC_TEXT, 4)) + (start - FX_TEXT) + i * 4u, code[i]};
        for (u32 i = 0; i < CASES; ++i) {
            const u32 word = i / 2u, half = i % 2u * 2u;
            u32 address = table + word * 4u + half, kind = half ? RPX_R_REL16_LO : RPX_R_REL16_HI, target = 0;
            if (word <= TABLE_WORDS) {
                target = targets[word] + half;
            } else if (i == 2u * TABLE_WORDS + 2u) {
                kind = RPX_R_ADDR32;
                target = body + 12u;
            } else {
                kind = 0; /* R_PPC_NONE */
                address = table;
            }
            edits[count++] = (Edit){data_reloc(f, first + i), address};
            edits[count++] = (Edit){data_reloc(f, first + i) + 4u, FX_SYM_TEXT << 8 | kind};
            edits[count++] = (Edit){data_reloc(f, first + i) + 8u, target - FX_TEXT};
        }
        for (u32 i = 0; i <= TABLE_WORDS; ++i)
            edits[count++] = (Edit){constant(f, table + i * 4u),
                                    stored == 0 ? 0u : stored == 1 ? targets[i] - (table + i * 4u) : 0x5a5a5a5au};
        CHECK(count == EDITS);
        u8* copy = edited(f, edits, count);
        RpxModule module;
        RpxPlan plan;
        CHECK(fx_write(path, copy, f->file_size) && rpx_module_load(&module, path) && rpx_plan_create(&plan, &module));
        free(copy);
        CHECK(rpx_module_link(&module, &plan));
        const RpxSection *text = &module.sections[FX_SEC_TEXT], *constants = &module.sections[FX_SEC_RODATA];
        const DrDiscoveryRange code_range = {text->address, text->size, text->data};
        const DrDiscoveryRange data_range = {constants->address, constants->size, constants->data};
        for (u32 i = 0; i <= TABLE_WORDS; ++i)
            CHECK(read_be32(constants->data + (table - FX_RODATA) + i * 4u) ==
                  (i < TABLE_WORDS ? cases[i] - table : body + 4u - (table + i * 4u)));
        DrDiscoveryPointer pointers[FX_MAX_RELOCS];
        size_t pointer_count = 0, distances = 0;
        for (u32 i = 0; i < plan.relocation_count; ++i) {
            const RpxPlanRelocation* r = &plan.relocations[i];
            const u32 site = plan.sections[r->section].original + r->offset;
            distances += site - table < 4u * (TABLE_WORDS + 1u) && !rpx_names_address(r);
            if (r->import < 0 && r->symbol_section >= 0 && rpx_names_address(r))
                pointers[pointer_count++] = (DrDiscoveryPointer){site, r->symbol_value + (u32)r->addend};
        }
        CHECK(distances == 2u * (TABLE_WORDS + 1u));
        const DrDiscoveryInput input = {.text = &code_range, .text_count = 1, .data = &data_range, .data_count = 1,
            .entries = &plan.entry, .entry_count = 1, .pointers = pointers, .pointer_count = pointer_count,
            .loaded = &loaded, .loaded_count = 1, .relocated = true, .branch_tables = true};
        DrNativeSymbols symbols;
        CHECK(dr_discover_image_functions(&input, &symbols, NULL));
        const DrNativeSymbol* s = dr_native_symbol_at(&symbols, table);
        CHECK(s && s->kind == DR_NATIVE_RELATIVE_JUMP_TABLE && s->size == 4u * TABLE_WORDS);
        s = dr_native_symbol_at(&symbols, start);
        CHECK(s && s->kind == DR_NATIVE_FUNCTION && s->size == 112u);
        for (u32 i = 0; i < TABLE_WORDS; ++i)
            CHECK(!dr_native_symbol_at(&symbols, cases[i]));
        s = dr_native_symbol_at(&symbols, body);
        CHECK(s && s->kind == DR_NATIVE_FUNCTION && s->size == 12u && !dr_native_symbol_at(&symbols, targets[TABLE_WORDS]));
        s = dr_native_symbol_at(&symbols, body + 12u);
        CHECK(s && s->kind == DR_NATIVE_FUNCTION && s->size == 8u);
        dr_native_symbols_free(&symbols);
        rpx_plan_free(&plan);
        rpx_module_free(&module);
    }
    /* The loader has no rule for the whole word, so a module that still has
     * R_PPC_REL32 did not come out of elf2rpl. */
    CHECK(refuses_word(path, f, data_reloc(f, first) + 4u, FX_SYM_TEXT << 8 | 26u));
    return 0;
}

static bool patches(RpxModule* module, const char* text) {
    static const char* const path = "rpx_module_test.txt";
    const bool ok = fx_write(path, (const u8*)text, strlen(text)) && rpx_module_patch_code(module, path);
    remove(path);
    return ok;
}

static int check_patches(const Fx* f, RpxModule* module) {
    const RpxSection* text = &module->sections[FX_SEC_TEXT];
    const u32 leaf = f->leaf - FX_TEXT;
    char line[160];
    /* One bad line refuses the lot. */
    snprintf(line, sizeof(line), "%08x 38630005 38630006\n%08x 4e800020 60000000\n%08x 0 1\n", f->leaf, f->leaf + 4u, f->loop);
    CHECK(!patches(module, line) && read_be32(text->data + leaf) == 0x38630005u);
    snprintf(line, sizeof(line), "%08x 4e800020 60000000\n%08x 38630005 38630006\n", f->leaf + 4u, f->leaf);
    CHECK(!patches(module, line));
    snprintf(line, sizeof(line), "%08x 38630005 38630006 7\n", f->leaf);
    CHECK(!patches(module, line));
    snprintf(line, sizeof(line), "%08x 0 1\n", FX_DATA);
    CHECK(!patches(module, line) && read_be32(text->data + leaf) == 0x38630005u);
    snprintf(line, sizeof(line), "%08x 38630005 38630006\n", f->leaf);
    CHECK(patches(module, line) && read_be32(text->data + leaf) == 0x38630006u && patches(module, ""));
    CHECK(!patches(module, line));
    return 0;
}

#ifdef DOLRECOMP_HAVE_ZLIB
/* A copy whose section is stored as real modules store it, behind the rest.
 * *packed receives the size of the compressed bytes. */
static u8* pack(const u8* bytes, size_t total, unsigned section, uLongf* packed) {
    const u32 offset = read_be32(bytes + fx_header(section, 4)), size = read_be32(bytes + fx_header(section, 5));
    *packed = compressBound(size);
    u8* file = calloc(1, total + 4u + *packed);
    if (!file)
        abort();
    memcpy(file, bytes, total);
    write_be32(file + total, size);
    if (compress2(file + total + 4u, packed, bytes + offset, size, 6) != Z_OK)
        abort();
    write_be32(file + fx_header(section, 2), read_be32(bytes + fx_header(section, 2)) | 0x08000000u);
    write_be32(file + fx_header(section, 4), (u32)total);
    write_be32(file + fx_header(section, 5), 4u + (u32)*packed);
    return file;
}

/* A relocation may lie on the string table that holds the import names, over
 * a terminator. The names are those of the file all the same, also in a plan
 * that is made after the link. */
static int check_names(const Fx* f, const char* path) {
    const u32 strings = 0x10008000u;
    const size_t rela = read_be32(f->file + fx_header(FX_SEC_RELA_FEXPORTS, 4));
    const u32 name = read_be32(f->file + read_be32(f->file + fx_header(FX_SEC_SYMTAB, 4)) + FX_SYM_ADD * 16u);
    const Edit edits[] = {
        {fx_header(FX_SEC_STRTAB, 2), RPX_SHF_ALLOC}, {fx_header(FX_SEC_STRTAB, 3), strings},
        {fx_header(FX_SEC_RELA_FEXPORTS, 7), FX_SEC_STRTAB}, {rela, strings + name + 6u}, {rela + 8u, 0x41414141u - FX_TEXT},
    };
    u8* plain = edited(f, edits, sizeof(edits) / sizeof(*edits));
    uLongf packed;
    u8* file = pack(plain, f->file_size, FX_SEC_STRTAB, &packed);
    RpxModule module;
    CHECK(fx_write(path, file, f->file_size + 4u + packed) && rpx_module_load(&module, path));
    for (int pass = 0; pass < 2; ++pass) {
        RpxPlan plan;
        CHECK(rpx_plan_create(&plan, &module) && rpx_module_link(&module, &plan));
        CHECK(read_be32(module.sections[FX_SEC_STRTAB].data + name + 6u) == 0x41414141u);
        CHECK(!strcmp(plan.imports[0].name, "host_add") && !strcmp(module.symbols[FX_SYM_ADD].name, "host_add"));
        rpx_plan_free(&plan);
    }
    rpx_module_free(&module);
    free(plain);
    free(file);
    return 0;
}

static int check_compressed(const Fx* f, const char* path) {
    const u32 offset = read_be32(f->file + fx_header(FX_SEC_TEXT, 4)), size = read_be32(f->file + fx_header(FX_SEC_TEXT, 5));
    uLongf packed;
    u8* file = pack(f->file, f->file_size, FX_SEC_TEXT, &packed);
    RpxModule module;
    CHECK(fx_write(path, file, f->file_size + 4u + packed) && rpx_module_load(&module, path));
    CHECK(module.sections[FX_SEC_TEXT].size == size && !memcmp(module.sections[FX_SEC_TEXT].data, f->file + offset, size));
    rpx_module_free(&module);
    write_be32(file + f->file_size, size + 1u);
    CHECK(!plans(path, file, f->file_size + 4u + packed));
    write_be32(file + f->file_size, 0xffffffffu);
    CHECK(!plans(path, file, f->file_size + 4u + packed));
    write_be32(file + f->file_size, size);
    file[f->file_size + 4u + packed / 2u] ^= 0x55u;
    CHECK(!plans(path, file, f->file_size + 4u + packed));
    free(file);
    return 0;
}
#endif

/* A section without file contents belongs to the module like any other: its
 * bytes start as zero, not as a return. */
static int check_thunk_places(const Fx* f, const char* path) {
    const u32 site = f->call_import + 4u, zeroed = FX_TEXT + 0x10000u;
    const size_t import = read_be32(f->file + fx_header(FX_SEC_TEXT, 4)) + (site - FX_TEXT);
    Edit call[] = {{fx_header(FX_SEC_BSS, 2), 7u}, {fx_header(FX_SEC_BSS, 3), zeroed}, {import, FX_BL(site, zeroed)}};
    CHECK(!refuses(path, f, call, 2) && refuses(path, f, call, 3));
    call[2].value = FX_BL(site, zeroed + 0x3cu);
    CHECK(refuses(path, f, call, 3));
    call[2].value = FX_BL(site, zeroed + 0x40u);
    CHECK(!refuses(path, f, call, 3));
    call[2].value = FX_BL(site, zeroed - 4u);
    CHECK(!refuses(path, f, call, 3));

    /* All data directly behind the thunk, and a function import that is only
     * referred to by address: its thunk has to pass over the data. */
    const u32 rodata = f->thunk + 4u, data = rodata + read_be32(f->file + fx_header(FX_SEC_RODATA, 5)), bss = data + 8u;
    const Edit low[] = {
        {fx_header(FX_SEC_RELA_RODATA, 1), 0}, {fx_header(FX_SEC_RODATA, 3), rodata},
        {fx_header(FX_SEC_DATA, 3), data}, {fx_header(FX_SEC_BSS, 3), bss},
        {read_be32(f->file + fx_header(FX_SEC_DEXPORTS, 4)) + 8u, data},
        {read_be32(f->file + fx_header(FX_SEC_SYMTAB, 4)) + FX_SYM_VALUE * 16u + 12u, 2u << 24 | FX_SEC_DIMPORT},
    };
    u8* copy = edited(f, low, sizeof(low) / sizeof(*low));
    RpxModule module;
    RpxPlan plan;
    CHECK(fx_write(path, copy, f->file_size) && rpx_module_load(&module, path) && rpx_plan_create(&plan, &module));
    CHECK(plan.thunk_count == 2 && plan.thunks[0].original == f->thunk && plan.thunks[0].import == 0);
    CHECK(plan.thunks[1].original == bss + 0x40u && plan.thunks[1].import == 1);
    CHECK(plan.regions[RPX_REGION_CODE].size == bss + 0x44u - FX_TEXT);
    rpx_plan_free(&plan);
    rpx_module_free(&module);
    free(copy);
    return 0;
}

int main(int argc, char** argv) {
    static Fx f;
    fx_build(&f);
    CHECK(f.case_count <= FX_MAX_CASES && f.word_count <= FX_MAX_WORDS && f.data_reloc_count <= FX_MAX_RELOCS);
    if (argc == 2)
        return !fx_write(argv[1], f.file, f.file_size);
    const char* path = "rpx_module_test.rpl";
    RpxModule module;
    RpxPlan plan;
    CHECK(fx_write(path, f.file, f.file_size) && rpx_module_load(&module, path) && rpx_plan_create(&plan, &module));
    CHECK(!check_plan(&f, &module, &plan) && !check_link(&f, &module, &plan) && !check_discovery(&f, &module, &plan));
    CHECK(!check_patches(&f, &module));
    /* Data may be packed, code may not. */
    const size_t packed = read_be32(f.file + fx_header(FX_SEC_RELA_RODATA, 4)) + (f.data_reloc_count - 1u) * 12u;
    CHECK(!refuses_word(path, &f, packed, FX_RODATA + f.rodata_count * 4u - 3u));
    rpx_plan_free(&plan);
    rpx_module_free(&module);
#ifdef DOLRECOMP_HAVE_ZLIB
    CHECK(!check_compressed(&f, path) && !check_names(&f, path));
#endif
    /* Every truncation of the headers, and some of the contents. */
    for (size_t size = 0; size < f.file_size; size += size < 700 ? 1 : 997)
        CHECK(!plans(path, f.file, size));
    const size_t text_rela = read_be32(f.file + fx_header(FX_SEC_RELA_TEXT, 4));
    const size_t data_rela = read_be32(f.file + fx_header(FX_SEC_RELA_RODATA, 4));
    const size_t exports = read_be32(f.file + fx_header(FX_SEC_FEXPORTS, 4));
    const struct { size_t at; u32 value; } bad[] = {
        {0, 0x7f454c47u}, {16, 0xfe010008u}, {24, FX_TEXT + 2u}, {24, FX_DATA}, {32, 0xfffffff0u},
        {48, 0xffff0001u}, {48, (u32)FX_SEC_COUNT << 16 | FX_SEC_COUNT},
        {fx_header(FX_SEC_TEXT, 0), 0xffffffu}, {fx_header(FX_SEC_TEXT, 3), FX_TEXT + 2u},
        {fx_header(FX_SEC_TEXT, 3), FX_RODATA}, {fx_header(FX_SEC_TEXT, 4), 0xfffffff0u},
        {fx_header(FX_SEC_TEXT, 5), 0x7fffffffu}, {fx_header(FX_SEC_BSS, 5), 0x04000000u},
        {fx_header(FX_SEC_BSS, 3), 0xffffffe0u}, {fx_header(FX_SEC_SYMTAB, 6), 99u},
        {fx_header(FX_SEC_RELA_TEXT, 6), FX_SEC_STRTAB}, {fx_header(FX_SEC_RELA_TEXT, 7), 99u},
        {fx_header(FX_SEC_RELA_TEXT, 7), FX_SEC_BSS},
        {text_rela, 0x03000000u}, {text_rela, FX_TEXT + 1u}, {text_rela, f.main},
        {text_rela + 4, 99u << 8 | 6u}, {text_rela + 4, FX_SYM_DATA << 8 | 77u}, {text_rela + 4, FX_SYM_ABSENT << 8 | 6u},
        {text_rela + 4, FX_SYM_DATA << 8 | 10u}, {text_rela + 4, FX_SYM_DATA << 8 | 253u}, {data_rela + 4, FX_SYM_TEXT << 8 | 250u}, {text_rela + 12, FX_TEXT + 0x12u}, {data_rela, FX_RODATA + 4u},
        {exports, 0xffffffffu}, {exports, 0x10000u}, {exports + 8, FX_DATA}, {exports + 8, f.main + 2u},
        {exports + 12, 4u}, {exports + 12, 0xffffu}, {exports + 20, 24u},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i)
        if (!refuses_word(path, &f, bad[i].at, bad[i].value)) {
            fprintf(stderr, "malformed input %zu was accepted\n", i);
            return 1;
        }
    /* The displacement of a branch has 26 signed bits, the low two zero. */
    const size_t call = text_reloc(&f, f.stale_call + 4u);
    const u32 here = f.stale_call + 4u - FX_TEXT;
    CHECK(refuses_word(path, &f, call + 4u, FX_SYM_DATA << 8 | 10u));
    CHECK(refuses_word(path, &f, call + 8u, f.other - FX_TEXT + 2u));
    CHECK(!refuses_word(path, &f, call + 8u, here + 0x01fffffcu) && refuses_word(path, &f, call + 8u, here + 0x02000000u));
    CHECK(!refuses_word(path, &f, call + 8u, here - 0x02000000u) && refuses_word(path, &f, call + 8u, here - 0x02000004u));
    /* REL24 stores S+A-P whatever the instruction is. ba and bla (AA set) take
     * the field for an address; their relocation is R_PPC_ADDR24, S+A. */
    const size_t text = read_be32(f.file + fx_header(FX_SEC_TEXT, 4));
    const Edit absolute[] = {{text + here, 0x48000003u}, {call + 8u, 0x100u - FX_TEXT}};
    CHECK(refuses(path, &f, absolute, 1) && refuses(path, &f, absolute, 2));
    /* The thunk of an import call is a word that the module does not supply:
     * a loader overwrites it. `bl .` (48000001, displacement zero) is what an
     * assembler leaves for the linker and reaches the call itself. The last
     * word of .text is taken, the first one behind it is free. */
    const u32 site = f.call_import + 4u, end = FX_TEXT + f.word_count * 4u;
    const size_t import = read_be32(f.file + fx_header(FX_SEC_TEXT, 4)) + (site - FX_TEXT);
    CHECK(refuses_word(path, &f, import, 0x48000001u));
    CHECK(refuses_word(path, &f, import, FX_BL(site, f.leaf)));
    CHECK(refuses_word(path, &f, import, FX_BL(site, end - 4u)) && !refuses_word(path, &f, import, FX_BL(site, end)));
    /* Two imports cannot share one: its address stands for a single one. */
    CHECK(refuses_word(path, &f, text_reloc(&f, site) + 4u, FX_SYM_VALUE << 8 | 10u));
    CHECK(!check_thunk_places(&f, path));
    CHECK(!check_distances(&f, path));
    /* An export is an address of this module, by its relocation too. */
    const size_t export_rela = read_be32(f.file + fx_header(FX_SEC_RELA_FEXPORTS, 4));
    CHECK(refuses_word(path, &f, export_rela + 4u, FX_SYM_ADD << 8 | 1u));
    CHECK(refuses_word(path, &f, export_rela + 4u, FX_SYM_DATA << 8 | 1u));
    /* Nothing else in the table is an address: neither a part of one, nor a
     * name offset, the count or the names. */
    const u32 table = 0xc0000000u, table_size = read_be32(f.file + fx_header(FX_SEC_FEXPORTS, 5));
    const u32 no_address[] = {table, table + 4u, table + 12u, table + 18u, table + 24u, table + table_size - 4u};
    for (size_t i = 0; i < sizeof(no_address) / sizeof(*no_address); ++i)
        CHECK(refuses_word(path, &f, export_rela, no_address[i]));
    CHECK(refuses_word(path, &f, export_rela + 4u, FX_SYM_TEXT << 8 | 4u));
    /* Random damage may or may not be valid; it must end in an answer. */
    u8* copy = malloc(f.file_size);
    CHECK(copy);
    u32 random = 1;
    for (int round = 0; round < 400; ++round) {
        memcpy(copy, f.file, f.file_size);
        for (int i = 0; i < 4; ++i) {
            random = random * 1664525u + 1013904223u;
            copy[(random >> 8) % (round & 1 ? 700u : f.file_size)] ^= (u8)(random >> 3 | 1u);
        }
        (void)plans(path, copy, f.file_size);
    }
    free(copy);
    remove(path);
    free(f.file);
    fprintf(stderr, "RPX module: plan, discovery, %zu malformed fields and 400 damaged files checked\n",
            sizeof(bad) / sizeof(*bad));
    return 0;
}
