/* SPDX-License-Identifier: MPL-2.0 */
#include "rpx_module.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef DOLRECOMP_HAVE_ZLIB
#include <zlib.h>
#endif

/* Inputs are untrusted; every count and size has a budget. */
enum {
    MAX_FILE = 256 << 20, MAX_SECTION = 256 << 20, MAX_INFLATED = 512 << 20,
    MAX_SECTIONS = 4096, MAX_SYMBOLS = 1000000, MAX_RELOCATIONS = 4000000, MAX_NAME = 4096,
    MAX_REGION = 32 << 20, MAX_EXPORTS = 65536,
    SECTION_HEADER = 40, SYMBOL_ENTRY = 16, RELOCATION_ENTRY = 12, SECTION_ABSOLUTE = 0xfff1,
};
#define SECTION_COMPRESSED 0x08000000u

static bool fail(const char* what, u32 at) {
    fprintf(stderr, "error: RPX %s (%08X)\n", what, at);
    return false;
}

static const char* name_at(const RpxSection* names, u32 offset) {
    if (!names->stored || offset >= names->size)
        return NULL;
    const u32 left = names->size - offset;
    const u32 span = left < MAX_NAME ? left : MAX_NAME;
    return memchr(names->stored + offset, 0, span) ? (const char*)names->stored + offset : NULL;
}

static bool read_file(RpxModule* module, const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "error: can't open '%s'\n", path);
        return false;
    }
    long size = -1;
    bool ok = !fseek(file, 0, SEEK_END) && (size = ftell(file)) >= 52 && size <= MAX_FILE &&
              !fseek(file, 0, SEEK_SET);
    if (ok) {
        module->file = malloc((size_t)size);
        module->file_size = (size_t)size;
        ok = module->file && fread(module->file, 1, (size_t)size, file) == (size_t)size;
    }
    fclose(file);
    return ok || fail("file has an unusable size", (u32)size);
}

static bool decode_section(RpxModule* module, RpxSection* section, u32 offset, u64* total) {
    if (section->size > MAX_SECTION)
        return fail("section exceeds its size budget", section->address);
    if (section->type != RPX_SHT_NOBITS && section->size) {
        if (offset > module->file_size || section->size > module->file_size - offset)
            return fail("section is outside the file", section->address);
        section->data = module->file + offset;
        if (section->flags & SECTION_COMPRESSED) {
            if (section->size < 4)
                return fail("compressed section is truncated", section->address);
            const u32 size = read_be32(section->data);
            if (size > MAX_SECTION || *total + size > MAX_INFLATED)
                return fail("section exceeds its size budget", section->address);
#ifdef DOLRECOMP_HAVE_ZLIB
            section->inflated = malloc(size ? size : 1u);
            uLongf written = size;
            if (!section->inflated)
                return fail("section does not fit in memory", section->address);
            uLong used = section->size - 4u;
            if (uncompress2(section->inflated, &written, section->data + 4, &used) != Z_OK ||
                written != size || used != section->size - 4u)
                return fail("compressed section is damaged", section->address);
            section->data = section->inflated;
            section->size = size;
#else
            return fail("section is compressed and this build has no zlib", section->address);
#endif
        }
    }
    section->stored = section->data;
    *total += section->size;
    return *total <= MAX_INFLATED || fail("sections exceed their size budget", section->address);
}

static bool read_sections(RpxModule* module) {
    const u8* header = module->file;
    if (memcmp(header, "\x7f" "ELF\1\2\1", 7) || read_be16(header + 16) != 0xfe01 || read_be16(header + 18) != 20)
        return fail("file is not a Wii U PowerPC module", read_be32(header));
    module->entry = read_be32(header + 24);
    const u32 table = read_be32(header + 32), count = read_be16(header + 48), names = read_be16(header + 50);
    if (read_be16(header + 46) != SECTION_HEADER || !count || count > MAX_SECTIONS || names >= count ||
        table > module->file_size || (u64)count * SECTION_HEADER > module->file_size - table)
        return fail("section table is invalid", table);
    module->sections = calloc(count, sizeof(*module->sections));
    if (!module->sections)
        return fail("section table does not fit in memory", count);
    module->section_count = count;
    u64 total = 0;
    for (u32 i = 0; i < count; ++i) {
        const u8* raw = header + table + i * SECTION_HEADER;
        RpxSection* section = &module->sections[i];
        section->type = read_be32(raw + 4);
        section->flags = read_be32(raw + 8);
        section->address = read_be32(raw + 12);
        section->size = read_be32(raw + 20);
        section->link = read_be32(raw + 24);
        section->info = read_be32(raw + 28);
        if (!decode_section(module, section, read_be32(raw + 16), &total))
            return false;
    }
    for (u32 i = 0; i < count; ++i) {
        module->sections[i].name = name_at(&module->sections[names], read_be32(header + table + i * SECTION_HEADER));
        if (!module->sections[i].name)
            return fail("section has no valid name", i);
    }
    return true;
}

/* ".fimport_name" and ".dimport_name" */
static const char* import_library(const RpxSection* section) {
    if (section->type != RPX_SHT_IMPORTS)
        return NULL;
    const char* separator = strchr(section->name, '_');
    return separator ? separator + 1 : "";
}

static bool read_symbols(RpxModule* module, u32* first) {
    u64 count = 0;
    for (u32 i = 0; i < module->section_count; ++i) {
        first[i] = (u32)count;
        if (module->sections[i].type == RPX_SHT_SYMTAB)
            count += module->sections[i].size / SYMBOL_ENTRY;
        if (count > MAX_SYMBOLS)
            return fail("has too many symbols", i);
    }
    module->symbols = calloc((size_t)count + 1u, sizeof(*module->symbols));
    if (!module->symbols)
        return fail("symbols do not fit in memory", (u32)count);
    for (u32 i = 0; i < module->section_count; ++i) {
        const RpxSection* table = &module->sections[i];
        if (table->type != RPX_SHT_SYMTAB)
            continue;
        if (table->link >= module->section_count)
            return fail("symbol table has no string table", i);
        for (u32 j = 0; j < table->size / SYMBOL_ENTRY; ++j) {
            const u8* raw = table->data + j * SYMBOL_ENTRY;
            RpxSymbol* symbol = &module->symbols[module->symbol_count++];
            symbol->name = name_at(&module->sections[table->link], read_be32(raw));
            symbol->value = read_be32(raw + 4);
            symbol->size = read_be32(raw + 8);
            symbol->type = raw[12] & 15u;
            symbol->weak = raw[12] >> 4 == 2u;
            symbol->raw_section = read_be16(raw + 14);
            symbol->section = symbol->raw_section && symbol->raw_section < module->section_count
                                  ? (s32)symbol->raw_section : -1;
            if (!symbol->name)
                return fail("symbol has no valid name", symbol->value);
            if (symbol->section >= 0)
                symbol->library = import_library(&module->sections[symbol->section]);
        }
    }
    return true;
}

static bool read_relocations(RpxModule* module, const u32* first) {
    u64 count = 0;
    for (u32 i = 0; i < module->section_count; ++i)
        if (module->sections[i].type == RPX_SHT_RELA)
            count += module->sections[i].size / RELOCATION_ENTRY;
    if (count > MAX_RELOCATIONS)
        return fail("has too many relocations", (u32)count);
    module->relocations = calloc((size_t)count + 1u, sizeof(*module->relocations));
    if (!module->relocations)
        return fail("relocations do not fit in memory", (u32)count);
    for (u32 i = 0; i < module->section_count; ++i) {
        const RpxSection* table = &module->sections[i];
        if (table->type != RPX_SHT_RELA)
            continue;
        if (table->info >= module->section_count || table->link >= module->section_count ||
            module->sections[table->link].type != RPX_SHT_SYMTAB)
            return fail("relocation table has no target or symbols", i);
        const u32 symbols = module->sections[table->link].size / SYMBOL_ENTRY;
        for (u32 j = 0; j < table->size / RELOCATION_ENTRY; ++j) {
            const u8* raw = table->data + j * RELOCATION_ENTRY;
            const u32 info = read_be32(raw + 4);
            if (info >> 8 >= symbols)
                return fail("relocation names no symbol", read_be32(raw));
            module->relocations[module->relocation_count++] = (RpxRelocation){
                .section = table->info, .address = read_be32(raw), .symbol = first[table->link] + (info >> 8),
                .addend = (s32)read_be32(raw + 8), .type = (u8)info,
            };
        }
    }
    return true;
}

bool rpx_module_load(RpxModule* module, const char* path) {
    *module = (RpxModule){0};
    u32* first = NULL;
    bool ok = read_file(module, path) && read_sections(module);
    if (ok) {
        first = calloc(module->section_count, sizeof(*first));
        ok = first && read_symbols(module, first) && read_relocations(module, first);
    }
    free(first);
    if (!ok)
        rpx_module_free(module);
    return ok;
}

void rpx_module_free(RpxModule* module) {
    for (u32 i = 0; i < module->section_count; ++i) {
        free(module->sections[i].inflated);
        free(module->sections[i].owned);
    }
    free(module->sections);
    free(module->symbols);
    free(module->relocations);
    free(module->file);
    *module = (RpxModule){0};
}

bool rpx_section_is_code(const RpxSection* section) {
    return section->type == RPX_SHT_PROGBITS && section->size && section->address < RPX_LOADER_BASE &&
           (section->flags & (RPX_SHF_ALLOC | RPX_SHF_EXEC)) == (RPX_SHF_ALLOC | RPX_SHF_EXEC);
}

const RpxSection* rpx_module_section_at(const RpxModule* module, u32 address) {
    for (u32 i = 0; i < module->section_count; ++i) {
        const RpxSection* section = &module->sections[i];
        if ((section->flags & RPX_SHF_ALLOC) && address >= section->address && address - section->address < section->size)
            return section;
    }
    return NULL;
}

/* Gives a section bytes of its own to change; the stored ones stay. */
static bool own_section(RpxSection* section) {
    if (section->owned)
        return true;
    u8* bytes = malloc(section->size ? section->size : 1u);
    if (!bytes)
        return false;
    memcpy(bytes, section->data, section->size);
    section->data = section->owned = bytes;
    return true;
}

typedef struct { u32 section, offset, value; } WordPatch;

static RpxSection* code_at(RpxModule* module, u32 address, u32* index) {
    for (u32 i = 0; i < module->section_count; ++i) {
        RpxSection* section = &module->sections[i];
        if (rpx_section_is_code(section) && address >= section->address && section->size >= 4u &&
            address - section->address <= section->size - 4u) {
            *index = i;
            return section;
        }
    }
    return NULL;
}

bool rpx_module_patch_code(RpxModule* module, const char* path) {
    FILE* file = fopen(path, "r");
    if (!file) {
        fprintf(stderr, "error: can't open '%s'\n", path);
        return false;
    }
    WordPatch* patches = NULL;
    size_t count = 0, capacity = 0;
    char line[128], extra;
    bool ok = true;
    for (u32 previous = 0; ok && fgets(line, sizeof(line), file);) {
        unsigned address, expected, value;
        u32 index = 0;
        if (sscanf(line, "%x %x %x %c", &address, &expected, &value, &extra) != 3 || (address & 3u) ||
            (count && address <= previous) || count >= MAX_RELOCATIONS) {
            ok = fail("word patch is malformed", previous);
            break;
        }
        const RpxSection* section = code_at(module, address, &index);
        if (!section || read_be32(section->data + (address - section->address)) != expected) {
            ok = fail("word patch does not match the module", address);
            break;
        }
        if (count == capacity) {
            capacity = capacity ? capacity * 2u : 256u;
            WordPatch* next = realloc(patches, capacity * sizeof(*next));
            if (!next) {
                ok = false;
                break;
            }
            patches = next;
        }
        patches[count++] = (WordPatch){index, address - section->address, value};
        previous = address;
    }
    ok = !ferror(file) && ok;
    fclose(file);
    for (size_t i = 0; i < count && ok; ++i) {
        RpxSection* section = &module->sections[patches[i].section];
        if (!own_section(section)) {
            ok = false;
            break;
        }
        write_be32(section->owned + patches[i].offset, patches[i].value);
    }
    free(patches);
    return ok;
}

/* --- link plan -------------------------------------------------------- */

static int compare_u32(u32 a, u32 b) { return a < b ? -1 : a > b; }
static int compare_thunk(const void* a, const void* b) {
    return compare_u32(((const RpxPlanThunk*)a)->original, ((const RpxPlanThunk*)b)->original);
}
static int compare_range(const void* a, const void* b) {
    return compare_u32(((const RpxPlanRange*)a)->first, ((const RpxPlanRange*)b)->first);
}
static int compare_word(const void* a, const void* b) {
    const RpxPlanWord *x = a, *y = b;
    return x->address != y->address ? compare_u32(x->address, y->address) : compare_u32(x->relocation, y->relocation);
}
static int compare_patch(const void* a, const void* b) {
    const RpxPlanRelocation *x = a, *y = b;
    return x->section != y->section ? compare_u32(x->section, y->section) : compare_u32(x->offset, y->offset);
}
static u32 relocation_width(u32 kind) {
    return kind == RPX_R_ADDR32 || kind == RPX_R_REL24 ? 4u : 2u;
}

bool rpx_names_address(const RpxPlanRelocation* relocation) {
    switch (relocation->kind) {
    case RPX_R_ADDR32: case RPX_R_ADDR16_LO: case RPX_R_ADDR16_HI: case RPX_R_ADDR16_HA:
        return true;
    default:
        return false;
    }
}

/* S + A of the ELF relocation rules, at the link addresses. */
static u32 relocated_value(const RpxPlanRelocation* r) { return r->symbol_value + (u32)r->addend; }
/* What the 24-bit word displacement of an I-form branch can hold. */
static bool branch_reaches(u32 distance) { return !(distance & 3u) && distance + 0x02000000u < 0x04000000u; }

static bool plan_sections(RpxPlan* plan, const RpxModule* module, s32* planned) {
    bool entry = false;
    u64 low[RPX_REGION_COUNT], high[RPX_REGION_COUNT] = {0};
    for (unsigned r = 0; r < RPX_REGION_COUNT; ++r)
        low[r] = UINT64_MAX;
    RpxPlanRange* spans = calloc(module->section_count, sizeof(*spans));
    if (!spans)
        return false;
    for (u32 i = 0; i < module->section_count; ++i) {
        const RpxSection* section = &module->sections[i];
        planned[i] = -1;
        if (!(section->flags & RPX_SHF_ALLOC) || !section->size)
            continue;
        const u64 end = (u64)section->address + section->size;
        if (end > UINT32_MAX) {
            free(spans);
            return fail("section leaves the address space", section->address);
        }
        const u32 region = section->address >= RPX_LOADER_BASE ? RPX_REGION_LOADER
                         : section->flags & RPX_SHF_EXEC ? RPX_REGION_CODE : RPX_REGION_DATA;
        if (section->address < low[region]) low[region] = section->address;
        if (end > high[region]) high[region] = end;
        spans[plan->section_count] = (RpxPlanRange){section->address, (u32)end};
        planned[i] = (s32)plan->section_count;
        plan->sections[plan->section_count++] = (RpxPlanSection){
            .source = i, .original = section->address, .size = section->size,
            .initialized = section->data ? section->size : 0u, .region = region, .name = section->name,
        };
        if (rpx_section_is_code(section)) {
            if ((section->address | section->size) & 3u) {
                free(spans);
                return fail("code section is not word aligned", section->address);
            }
            plan->ranges[plan->range_count++] = (RpxPlanRange){section->address, (u32)end};
            entry |= module->entry >= section->address && module->entry < end;
        }
    }
    qsort(spans, plan->section_count, sizeof(*spans), compare_range);
    bool overlap = false;
    for (u32 i = 1; i < plan->section_count; ++i)
        overlap |= spans[i].first < spans[i-1].end;
    free(spans);
    if (overlap)
        return fail("sections overlap", module->entry);
    qsort(plan->ranges, plan->range_count, sizeof(*plan->ranges), compare_range);
    if (!entry || (module->entry & 3u))
        return fail("entry is not backed executable code", module->entry);
    for (unsigned r = 0; r < RPX_REGION_COUNT; ++r) {
        if (low[r] == UINT64_MAX)
            low[r] = high[r] = 0;
        if (high[r] - low[r] > MAX_REGION)
            return fail("region exceeds its loader budget", (u32)low[r]);
        plan->regions[r] = (RpxRegion){(u32)low[r], (u32)(high[r] - low[r]), 4096};
    }
    return true;
}

static bool plan_imports(RpxPlan* plan, const RpxModule* module, s32* import_of) {
    for (u32 i = 0; i < module->symbol_count; ++i) {
        const RpxSymbol* symbol = &module->symbols[i];
        import_of[i] = -1;
        if (!symbol->library || (symbol->type != RPX_STT_OBJECT && symbol->type != RPX_STT_FUNC))
            continue;
        const bool data = symbol->type == RPX_STT_OBJECT;
        u32 at = 0;
        while (at < plan->import_count && (plan->imports[at].data != data ||
               strcmp(plan->imports[at].name, symbol->name) || strcmp(plan->imports[at].library, symbol->library)))
            ++at;
        if (at == plan->import_count)
            plan->imports[plan->import_count++] = (RpxPlanImport){symbol->library, symbol->name, data};
        import_of[i] = (s32)at;
    }
    return true;
}

static bool allowed_field(const RpxSection* section, const RpxRelocation* relocation) {
    const u32 opcode = read_be32(section->data + ((relocation->address & ~3u) - section->address)) >> 26;
    switch (relocation->type) {
    case RPX_R_ADDR16_LO:
        return (relocation->address & 3u) == 2u &&
               ((opcode >= 12u && opcode <= 14u) || opcode == 24u || (opcode >= 32u && opcode <= 55u));
    case RPX_R_ADDR16_HI: case RPX_R_ADDR16_HA:
        return (relocation->address & 3u) == 2u && opcode == 15u;
    case RPX_R_REL24:
        return opcode == 18u;
    default:
        return true;
    }
}

/* The loaded section, with or without file contents, that the word at an
 * address touches, or NULL. */
static const RpxPlanSection* section_over(const RpxPlan* plan, u32 address) {
    for (u32 i = 0; i < plan->section_count; ++i) {
        const RpxPlanSection* s = &plan->sections[i];
        if (address < (u64)s->original + s->size && (u64)address + 4u > s->original)
            return s;
    }
    return NULL;
}

/* The loader writes a return over a thunk and gives its address out as the
 * import's, so a thunk is a word of its own that nothing else uses. */
static bool add_thunk(RpxPlan* plan, u32 address, u32 import) {
    for (u32 i = 0; i < plan->thunk_count; ++i)
        if (plan->thunks[i].original == address)
            return plan->thunks[i].import == import || fail("import thunk has two owners", address);
    if (section_over(plan, address))
        return fail("import thunk lies in a section of the module", address);
    plan->thunks[plan->thunk_count++] = (RpxPlanThunk){address, import};
    return true;
}

static bool plan_relocations(RpxPlan* plan, const RpxModule* module, const s32* planned, const s32* import_of) {
    RpxRegion* code = &plan->regions[RPX_REGION_CODE];
    for (u32 i = 0; i < module->relocation_count; ++i) {
        const RpxRelocation* source = &module->relocations[i];
        const RpxSection* section = &module->sections[source->section];
        const RpxSymbol* symbol = &module->symbols[source->symbol];
        if (!(section->flags & RPX_SHF_ALLOC) || !source->type)
            continue;
        const u32 kind = source->type;
        if (kind != RPX_R_ADDR32 && kind != RPX_R_ADDR16_LO && kind != RPX_R_ADDR16_HI &&
            kind != RPX_R_ADDR16_HA && kind != RPX_R_REL24 &&
            (rpx_section_is_code(section) || kind < RPX_R_REL16_HA || kind > RPX_R_REL16_LO))
            return fail("relocation kind is unsupported", source->address);
        const u32 width = relocation_width(kind), offset = source->address - section->address;
        if (planned[source->section] < 0 || !section->data || source->address < section->address ||
            offset > section->size || width > section->size - offset)
            return fail("relocation has no backed target", source->address);
        /* Packed data may hold an address at any byte. */
        if (rpx_section_is_code(section) && (source->address & (width - 1u)))
            return fail("relocation is misaligned", source->address);
        RpxPlanRelocation* out = &plan->relocations[plan->relocation_count];
        *out = (RpxPlanRelocation){(u32)planned[source->section], offset, kind, -1, symbol->value, source->addend, -1};
        if (symbol->library) {
            out->import = import_of[source->symbol];
            if (out->import < 0)
                return fail("relocation names an untyped import", source->address);
        } else if (symbol->section >= 0 && planned[symbol->section] >= 0) {
            out->symbol_section = planned[symbol->section];
        } else if (!symbol->raw_section && !symbol->value &&
                   (symbol->weak || (!strcmp(symbol->name, "$UNDEF") && !source->addend))) {
            /* A weak symbol nothing defines is address zero, and so is the
             * SDK entry wrapper's optional export-table sentinel. */
        } else if (symbol->raw_section != SECTION_ABSOLUTE) {
            return fail("relocation names an undefined symbol", source->address);
        }
        if (kind == RPX_R_REL24) {
            const u32 raw = read_be32(section->data + offset);
            if (raw >> 26 != 18u)
                return fail("relocation is not a supported instruction field", source->address);
            /* The field gets a distance, which ba and bla take for an address. */
            if (raw & 2u)
                return fail("relative branch relocation is on an absolute branch", source->address);
            if (out->symbol_section >= 0 && !branch_reaches(relocated_value(out) - source->address))
                return fail("branch relocation does not reach its target", source->address);
        }
        if (rpx_section_is_code(section)) {
            const u32 word = source->address & ~3u;
            if (!allowed_field(section, source))
                return fail("relocation is not a supported instruction field", source->address);
            plan->words[plan->word_count++] = (RpxPlanWord){word, kind, plan->relocation_count};
            if (kind == RPX_R_REL24 && symbol->library) {
                /* The fixed linker already points these branches at local
                 * thunks, in the gap behind .text without input bytes. The
                 * relocation names only the import, so a branch that was left
                 * unlinked (to itself) has no thunk to take. */
                const u32 raw = read_be32(section->data + (word - section->address));
                const u32 target = word + (((raw & 0x03fffffcu) ^ 0x02000000u) - 0x02000000u);
                if (source->addend || target < code->original ||
                    target - code->original > MAX_REGION - 4u)
                    return fail("import thunk is outside relative code", source->address);
                if (target == word)
                    return fail("import call is not linked to a thunk", source->address);
                if (target + 4u - code->original > code->size)
                    code->size = target + 4u - code->original;
                if (!add_thunk(plan, target, (u32)out->import))
                    return false;
            }
        }
        ++plan->relocation_count;
    }
    /* Two relocations may name the same bytes only if they are the same. */
    RpxPlanRelocation* sorted = malloc((plan->relocation_count + 1u) * sizeof(*sorted));
    if (!sorted)
        return false;
    memcpy(sorted, plan->relocations, plan->relocation_count * sizeof(*sorted));
    qsort(sorted, plan->relocation_count, sizeof(*sorted), compare_patch);
    bool conflict = false;
    for (u32 i = 1; i < plan->relocation_count; ++i) {
        const RpxPlanRelocation *a = &sorted[i-1], *b = &sorted[i];
        if (a->section == b->section && b->offset < a->offset + relocation_width(a->kind))
            conflict |= a->offset != b->offset || a->kind != b->kind || a->symbol_section != b->symbol_section ||
                        a->symbol_value != b->symbol_value || a->addend != b->addend || a->import != b->import;
    }
    free(sorted);
    if (conflict)
        return fail("relocations overlap", module->entry);
    qsort(plan->words, plan->word_count, sizeof(*plan->words), compare_word);
    u32 kept = 0;
    for (u32 i = 0; i < plan->word_count; ++i) {
        if (kept && plan->words[kept-1].address == plan->words[i].address) {
            if (plan->words[kept-1].kind != plan->words[i].kind)
                return fail("instruction has two relocations", plan->words[i].address);
            continue;
        }
        plan->words[kept++] = plan->words[i];
    }
    plan->word_count = kept;
    return true;
}

/* The address of every export in table order: a relocation of the table entry
 * decides, as it does in the loaded table. */
static bool place_exports(RpxPlan* plan, const RpxModule* module) {
    u32* first = calloc(plan->section_count + 1u, sizeof(*first));
    if (!first)
        return false;
    u32 count = 0;
    for (u32 s = 0; s < plan->section_count; ++s) {
        const RpxSection* table = &module->sections[plan->sections[s].source];
        first[s] = count;
        if (table->type != RPX_SHT_EXPORTS)
            continue;
        for (u32 i = 0, own = read_be32(table->data); i < own; ++i)
            plan->exports[count++].original = read_be32(table->data + 8u + 8u*i);
    }
    for (u32 i = 0; i < plan->relocation_count; ++i) {
        const RpxPlanRelocation* r = &plan->relocations[i];
        const RpxSection* table = &module->sections[plan->sections[r->section].source];
        if (table->type != RPX_SHT_EXPORTS)
            continue;
        if (r->kind != RPX_R_ADDR32 || r->offset < 8u || (r->offset & 7u) ||
            r->offset / 8u - 1u >= read_be32(table->data)) {
            free(first);
            return fail("export table relocation is not on an address", plan->sections[r->section].original + r->offset);
        }
        /* No section holds the last address: another module's symbol is refused below. */
        plan->exports[first[r->section] + r->offset / 8u - 1u].original = r->import >= 0 ? UINT32_MAX : relocated_value(r);
    }
    free(first);
    return true;
}

static bool plan_exports(RpxPlan* plan, const RpxModule* module) {
    u32 total = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (u32 s = 0; s < plan->section_count; ++s) {
            const RpxSection* table = &module->sections[plan->sections[s].source];
            if (table->type != RPX_SHT_EXPORTS)
                continue;
            const u32 count = table->size >= 8u && table->data ? read_be32(table->data) : UINT32_MAX;
            if (count > MAX_EXPORTS || count > (table->size - 8u) / 8u)
                return fail("export table is invalid", table->address);
            if (!pass) {
                total += count;
                continue;
            }
            for (u32 i = 0; i < count; ++i) {
                const u32 address = plan->exports[plan->export_count].original, at = read_be32(table->data + 12u + 8u*i);
                const char* name = at < 8u + 8u*count ? NULL : name_at(table, at);
                bool data = !(table->flags & RPX_SHF_EXEC);
                s32 owner = -1;
                for (u32 j = 0; j < plan->section_count; ++j)
                    if (address >= plan->sections[j].original && address - plan->sections[j].original < plan->sections[j].size)
                        owner = (s32)j;
                if (!name)
                    return fail("export has no valid name", address);
                /* Some Cafe libraries put both functions and objects in the
                 * executable export table. Only publish an object as data,
                 * never as a callable entry or a pointer into loader tables. */
                if (!data && owner >= 0 && plan->sections[owner].region == RPX_REGION_DATA) {
                    const RpxSection* target = &module->sections[plan->sections[owner].source];
                    data = !(target->flags & RPX_SHF_EXEC) &&
                           (target->type == RPX_SHT_PROGBITS || target->type == RPX_SHT_NOBITS);
                }
                if (owner < 0 || (!data && ((address & 3u) ||
                                  !rpx_section_is_code(&module->sections[plan->sections[owner].source]))))
                    return fail("export target is outside the loaded image", address);
                for (u32 j = 0; j < plan->export_count; ++j)
                    if (plan->exports[j].data == data && !strcmp(plan->exports[j].name, name))
                        return fail("export is duplicated", address);
                plan->exports[plan->export_count++] = (RpxPlanExport){name, data, (u32)owner, address};
            }
        }
        if (!pass && (!(plan->exports = calloc(total + 1u, sizeof(*plan->exports))) || !place_exports(plan, module)))
            return false;
    }
    return true;
}

/* Function imports without a call still need an address to hand out. */
static bool plan_spare_thunks(RpxPlan* plan) {
    RpxRegion* code = &plan->regions[RPX_REGION_CODE];
    u8* used = calloc(plan->import_count + 1u, 1);
    if (!used)
        return false;
    for (u32 i = 0; i < plan->thunk_count; ++i)
        used[plan->thunks[i].import] = 1;
    bool ok = true;
    for (u32 i = 0; i < plan->import_count && ok; ++i) {
        if (plan->imports[i].data || used[i])
            continue;
        /* Data may lie directly behind the code. */
        u64 offset = ((u64)code->size + 3u) & ~(u64)3u;
        const RpxPlanSection* s;
        while (offset <= MAX_REGION - 4u && (s = section_over(plan, code->original + (u32)offset)) != NULL)
            offset = ((u64)s->original + s->size - code->original + 3u) & ~(u64)3u;
        if (offset > MAX_REGION - 4u) {
            ok = fail("import entries exceed the code region", code->original);
        } else {
            plan->thunks[plan->thunk_count++] = (RpxPlanThunk){code->original + (u32)offset, i};
            code->size = (u32)offset + 4u;
        }
    }
    free(used);
    qsort(plan->thunks, plan->thunk_count, sizeof(*plan->thunks), compare_thunk);
    return ok;
}

bool rpx_plan_create(RpxPlan* plan, const RpxModule* module) {
    *plan = (RpxPlan){.entry = module->entry};
    const size_t sections = module->section_count + 1u, symbols = module->symbol_count + 1u;
    const size_t relocations = module->relocation_count + 1u;
    s32* planned = calloc(sections, sizeof(*planned));
    s32* import_of = calloc(symbols, sizeof(*import_of));
    plan->sections = calloc(sections, sizeof(*plan->sections));
    plan->ranges = calloc(sections, sizeof(*plan->ranges));
    plan->imports = calloc(symbols, sizeof(*plan->imports));
    plan->relocations = calloc(relocations, sizeof(*plan->relocations));
    plan->words = calloc(relocations, sizeof(*plan->words));
    /* At most one thunk for each branch, and one for each uncalled import. */
    plan->thunks = calloc(relocations + symbols, sizeof(*plan->thunks));
    const bool ok = planned && import_of && plan->sections && plan->ranges && plan->imports &&
                    plan->relocations && plan->words && plan->thunks && plan_sections(plan, module, planned) &&
                    plan_imports(plan, module, import_of) && plan_relocations(plan, module, planned, import_of) &&
                    plan_exports(plan, module) && plan_spare_thunks(plan);
    free(planned);
    free(import_of);
    if (!ok)
        rpx_plan_free(plan);
    return ok;
}

bool rpx_module_link(RpxModule* module, const RpxPlan* plan) {
    for (u32 i = 0; i < plan->relocation_count; ++i) {
        const RpxPlanRelocation* r = &plan->relocations[i];
        if (r->symbol_section < 0)
            continue;
        const RpxPlanSection* place = &plan->sections[r->section];
        RpxSection* section = &module->sections[place->source];
        if (!own_section(section))
            return fail("section does not fit in memory", section->address);
        u8* field = section->owned + r->offset;
        const u32 value = relocated_value(r), distance = value - (place->original + r->offset);
        switch (r->kind) {
        case RPX_R_ADDR32: write_be32(field, value); break;
        case RPX_R_ADDR16_LO: write_be16(field, (u16)value); break;
        case RPX_R_ADDR16_HI: write_be16(field, (u16)(value >> 16)); break;
        case RPX_R_ADDR16_HA: write_be16(field, (u16)((value + 0x8000u) >> 16)); break;
        case RPX_R_REL16_LO: write_be16(field, (u16)distance); break;
        case RPX_R_REL16_HI: write_be16(field, (u16)(distance >> 16)); break;
        case RPX_R_REL16_HA: write_be16(field, (u16)((distance + 0x8000u) >> 16)); break;
        /* The opcode and the LK bit stay. */
        case RPX_R_REL24: write_be32(field, (read_be32(field) & ~0x03fffffcu) | (distance & 0x03fffffcu)); break;
        default:
            return fail("relocation kind is unsupported", place->original + r->offset);
        }
    }
    return true;
}

void rpx_plan_free(RpxPlan* plan) {
    free(plan->sections);
    free(plan->imports);
    free(plan->relocations);
    free(plan->exports);
    free(plan->thunks);
    free(plan->words);
    free(plan->ranges);
    *plan = (RpxPlan){0};
}
