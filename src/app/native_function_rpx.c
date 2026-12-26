/* SPDX-License-Identifier: MIT */
#include "app/native_function.h"
#include "analysis/function_discovery.h"
#include "backend/native_function_emit.h"
#include "backend/native_function_flat_version.h"
#include "backend/ppc_cycles.h"
#include "frontend/container/rpx_module.h"
#include "platform/fs.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* function-native-rpx: host functions and one DrNativeModule for a Wii U RPX
 * or RPL, for backend/native_function_flat_abi.h.
 *
 * The relocations decide what is compiled, not the fields in the file: the
 * module is linked at its own addresses first. A module at its link addresses
 * then needs operands only for fields whose value lies outside it. A relocatable
 * one reads every relocated instruction field from its operand table, so one
 * compilation serves every load address. */
enum { SHARD_WORDS = 1024 };

typedef enum { NAMED_BY_DATA, NAMED_BY_CODE, NAMED_BY_BRANCH, NAMED_BY_CALL, NAMED_BY_TABLE } ReferenceKind;
typedef struct {
    u32 target, site;
    ReferenceKind kind;
} Reference;

typedef struct {
    RpxModule module;
    RpxPlan plan;
    DrNativeSymbols symbols;
    u32* targets; /* local switch targets, sorted */
    size_t target_count;
    DrNativeRelocation* fields; /* by address */
    size_t field_count, operand_count;
    const char* name;
    char suffix[80];
    bool relocatable, host_atomics;
    size_t* gates; /* per symbol, the entry that holds it */
    DrDiscoveryNotes notes;
    Reference* references; /* to code without an entry, by target */
    size_t reference_count, reference_capacity;
    u32* interior; /* the targets, sorted */
    u8* entered;   /* and whether the host can enter there */
    size_t interior_count;
    u32* unentered; /* the places that only the interpreter can enter, sorted */
    size_t unentered_count;
} Rpx;

static u64 digest(const u8* bytes, u32 size) {
    u64 value = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < size; ++i)
        value = (value ^ bytes[i]) * 0x100000001b3ull;
    return value;
}

static const u8* image_bytes(const RpxModule* module, u32 address, u32 size) {
    const RpxSection* section = rpx_module_section_at(module, address);
    return section && section->data && size <= section->size - (address - section->address)
               ? section->data + (address - section->address) : NULL;
}

/* Whether the word is known only once it is loaded. An address in the place of
 * an instruction moves with the module; a branch inside it does not. */
static bool loader_completes(const Rpx* rpx, const RpxPlanWord* word) {
    const RpxPlanRelocation* r = &rpx->plan.relocations[word->relocation];
    if (word->kind == RPX_R_REL24)
        return r->import < 0 && r->symbol_section < 0;
    return word->kind == RPX_R_ADDR32 && (rpx->relocatable || r->symbol_section < 0);
}

/* Whether the instruction takes its field from the operand table. */
static bool takes_operand(const Rpx* rpx, const RpxPlanWord* word) {
    return word->kind != RPX_R_REL24 && word->kind != RPX_R_ADDR32 &&
           (rpx->relocatable || rpx->plan.relocations[word->relocation].symbol_section < 0);
}

static bool discover(Rpx* rpx, DrDiscoveryStats* stats) {
    const RpxPlan* plan = &rpx->plan;
    DrDiscoveryRange* text = calloc(plan->section_count + 1u, sizeof(*text));
    DrDiscoveryRange* data = calloc(plan->section_count + 1u, sizeof(*data));
    u32* entries = malloc((plan->export_count + 1u) * sizeof(*entries));
    DrDiscoveryPointer* pointers = malloc((plan->relocation_count + 1u) * sizeof(*pointers));
    u32* loaded = malloc((plan->word_count + 1u) * sizeof(*loaded));
    bool ok = text && data && entries && pointers && loaded;
    DrDiscoveryInput input = {.text = text, .data = data, .entries = entries, .pointers = pointers, .loaded = loaded,
                              .relocated = true, .branch_tables = true, .notes = &rpx->notes};
    if (ok) {
        for (u32 i = 0; i < plan->section_count; ++i) {
            const RpxSection* section = &rpx->module.sections[plan->sections[i].source];
            const DrDiscoveryRange range = {section->address, section->size & ~3u, section->data};
            if (rpx_section_is_code(section))
                text[input.text_count++] = range;
            else if (range.bytes && range.size && plan->sections[i].region == RPX_REGION_DATA)
                data[input.data_count++] = range;
        }
        entries[input.entry_count++] = plan->entry;
        for (u32 i = 0; i < plan->export_count; ++i)
            if (!plan->exports[i].data)
                entries[input.entry_count++] = plan->exports[i].original;
        for (u32 i = 0; i < plan->relocation_count; ++i) {
            const RpxPlanRelocation* r = &plan->relocations[i];
            if (r->import < 0 && rpx_names_address(r) && r->symbol_section >= 0)
                pointers[input.pointer_count++] = (DrDiscoveryPointer){
                    plan->sections[r->section].original + r->offset, r->symbol_value + (u32)r->addend};
        }
        for (u32 i = 0; i < plan->word_count; ++i)
            if (loader_completes(rpx, &plan->words[i]))
                loaded[input.loaded_count++] = plan->words[i].address;
        ok = dr_discover_image_functions(&input, &rpx->symbols, stats);
    }
    free(text);
    free(data);
    free(entries);
    free(pointers);
    free(loaded);
    return ok;
}

static int compare_address(const void* a, const void* b) {
    const u32 x = *(const u32*)a, y = *(const u32*)b;
    return x < y ? -1 : x > y;
}

static bool is_jump_table(const DrNativeSymbol* s) {
    return s->kind == DR_NATIVE_JUMP_TABLE || s->kind == DR_NATIVE_RELATIVE_JUMP_TABLE;
}

static u32 jump_table_target(const DrNativeSymbol* s, const u8* words, u32 offset) {
    return read_be32(words + offset) + (s->kind == DR_NATIVE_RELATIVE_JUMP_TABLE ? s->address : 0u);
}

static bool collect_targets(Rpx* rpx) {
    size_t capacity = 1;
    for (size_t i = 0; i < rpx->symbols.count; ++i)
        if (is_jump_table(&rpx->symbols.entries[i]) || rpx->symbols.entries[i].kind == DR_NATIVE_BRANCH_TABLE)
            capacity += rpx->symbols.entries[i].size / 4u;
    rpx->targets = malloc(capacity * sizeof(*rpx->targets));
    if (!rpx->targets)
        return false;
    size_t count = 0;
    for (size_t i = 0; i < rpx->symbols.count; ++i) {
        const DrNativeSymbol* s = &rpx->symbols.entries[i];
        const bool branches = s->kind == DR_NATIVE_BRANCH_TABLE;
        if (!is_jump_table(s) && !branches)
            continue;
        const u8* words = image_bytes(&rpx->module, s->address, s->size);
        if (!words)
            return false;
        for (u32 offset = 0; offset < s->size; offset += 4u)
            rpx->targets[count++] = branches ? s->address + offset : jump_table_target(s, words, offset);
    }
    qsort(rpx->targets, count, sizeof(*rpx->targets), compare_address);
    for (size_t i = 0; i < count; ++i)
        if (!rpx->target_count || rpx->targets[i] != rpx->targets[rpx->target_count-1u])
            rpx->targets[rpx->target_count++] = rpx->targets[i];
    return true;
}

static bool collect_fields(Rpx* rpx) {
    const RpxPlan* plan = &rpx->plan;
    rpx->fields = calloc(plan->word_count + 1u, sizeof(*rpx->fields));
    if (!rpx->fields)
        return false;
    for (u32 i = 0; i < plan->word_count; ++i) {
        const RpxPlanWord* word = &plan->words[i];
        const RpxPlanRelocation* r = &plan->relocations[word->relocation];
        DrNativeRelocation* field = &rpx->fields[rpx->field_count];
        if (loader_completes(rpx, word))
            *field = (DrNativeRelocation){word->address, 0, DR_NATIVE_LOADED, NULL};
        else if (word->kind == RPX_R_REL24 && r->import >= 0)
            *field = (DrNativeRelocation){word->address, (u32)r->import, DR_NATIVE_IMPORT24, NULL};
        else if (takes_operand(rpx, word))
            *field = (DrNativeRelocation){word->address, (u32)rpx->operand_count++, (u8)word->kind, NULL};
        else
            continue; /* compiled as linked */
        ++rpx->field_count;
    }
    return true;
}

static void write_string(FILE* out, const char* text) {
    fputc('"', out);
    for (; *text; ++text) {
        const unsigned char c = (unsigned char)*text;
        if (c < 32 || c > 126 || c == '"' || c == '\\' || c == '?')
            fprintf(out, "\\%03o", c);
        else
            fputc(c, out);
    }
    fputc('"', out);
}

static void write_header(FILE* out, const Rpx* rpx) {
    const char* s = rpx->suffix;
    fputs("/* Generated from an original module. */\n#pragma once\n", out);
    if (rpx->relocatable)
        fprintf(out, "#include \"common/types.h\"\nextern u32 dr_native_bias%s;\n"
                     "#define DR_NATIVE_GUEST_PC(pc) ((u32)(pc)+dr_native_bias%s)\n"
                     "#define DR_NATIVE_CANONICAL_PC(pc) ((u32)(pc)-dr_native_bias%s)\n", s, s, s);
    fprintf(out, "#define DR_NATIVE_GENERATED_ABI %u\n", DR_NATIVE_FLAT_ABI_VERSION);
    fprintf(out, "#include \"backend/native_function_flat_fp.h\"\n"
                 "extern u8 dr_native_gates%s[];\nextern DrNativeImport dr_native_imports%s[];\n"
                 "extern u32 dr_native_operands%s[];\nextern const DrNativeModule dr_native_module%s;\n"
                 "#define DR_NATIVE_GATE(i) dr_native_gates%s[i]\n#define DR_NATIVE_IMPORT(i) dr_native_imports%s[i]\n"
                 "#define DR_NATIVE_OPERAND(i) dr_native_operands%s[i]\n", s, s, s, s, s, s, s);
}

static size_t lower_field(const Rpx* rpx, u32 address) {
    size_t first = 0, end = rpx->field_count;
    while (first < end) {
        const size_t middle = first + (end - first) / 2u;
        if (rpx->fields[middle].address < address)
            first = middle + 1u;
        else
            end = middle;
    }
    return first;
}

static size_t lower_target(const Rpx* rpx, u32 address) {
    size_t first = 0, end = rpx->target_count;
    while (first < end) {
        const size_t middle = first + (end - first) / 2u;
        if (rpx->targets[middle] < address)
            first = middle + 1u;
        else
            end = middle;
    }
    return first;
}

/* Functions, and the runs of register save and restore helpers: callers inline
 * those, and enter the run itself once the host has set its gate. The labels
 * inside a run have no size of their own. */
static bool has_entry(const DrNativeSymbol* s) {
    return s->kind == DR_NATIVE_FUNCTION || (s->kind >= DR_NATIVE_SAVE_GPR && s->size);
}

static bool number_entries(Rpx* rpx) {
    rpx->gates = calloc(rpx->symbols.count + 1u, sizeof(*rpx->gates));
    if (!rpx->gates)
        return false;
    size_t entries = 0;
    for (size_t i = 0; i < rpx->symbols.count; ++i) {
        entries += has_entry(&rpx->symbols.entries[i]);
        rpx->gates[i] = entries ? entries - 1u : 0u;
    }
    return true;
}

/* --- code that is named without an entry --------------------------------- */

static bool refer(Rpx* rpx, u32 target, u32 site, ReferenceKind kind) {
    const RpxSection* section = (target & 3u) ? NULL : rpx_module_section_at(&rpx->module, target);
    const DrNativeSymbol* s = dr_native_symbol_at(&rpx->symbols, target);
    if (!section || !rpx_section_is_code(section) || (s && has_entry(s)))
        return true;
    if (rpx->reference_count == rpx->reference_capacity) {
        const size_t next = rpx->reference_capacity ? rpx->reference_capacity * 2u : 256u;
        Reference* references = realloc(rpx->references, next * sizeof(*references));
        if (!references)
            return false;
        rpx->references = references;
        rpx->reference_capacity = next;
    }
    rpx->references[rpx->reference_count++] = (Reference){target, site, kind};
    return true;
}

static int compare_reference(const void* lhs, const void* rhs) {
    const Reference *a = lhs, *b = rhs;
    if (a->target != b->target)
        return a->target < b->target ? -1 : 1;
    if (a->kind != b->kind)
        return a->kind < b->kind ? -1 : 1;
    return a->site < b->site ? -1 : a->site > b->site;
}

/* Whether the word is an entry of a recovered table. */
static bool in_jump_table(const Rpx* rpx, u32 address) {
    size_t first = 0, end = rpx->symbols.count;
    while (first < end) {
        const size_t middle = first + (end - first) / 2u;
        if (rpx->symbols.entries[middle].address <= address)
            first = middle + 1u;
        else
            end = middle;
    }
    const DrNativeSymbol* s = first ? &rpx->symbols.entries[first - 1u] : NULL;
    return s && is_jump_table(s) && address - s->address < s->size;
}

static bool refer_relocations(Rpx* rpx) {
    const RpxPlan* plan = &rpx->plan;
    for (u32 i = 0; i < plan->relocation_count; ++i) {
        const RpxPlanRelocation* r = &plan->relocations[i];
        if (r->import >= 0 || !rpx_names_address(r) || r->symbol_section < 0)
            continue;
        const u32 site = plan->sections[r->section].original + r->offset, target = r->symbol_value + (u32)r->addend;
        const bool code = rpx_section_is_code(&rpx->module.sections[plan->sections[r->section].source]);
        if (code && r->kind != RPX_R_ADDR32) {
            const u8* word = image_bytes(&rpx->module, site & ~3u, 4u);
            const DrNativeSymbol* s = dr_native_symbol_at(&rpx->symbols, target);
            if (r->kind != RPX_R_ADDR16_LO || !word || !dr_discovery_forms_address(read_be32(word)) ||
                (s && s->kind == DR_NATIVE_BRANCH_TABLE))
                continue;
        }
        /* The function of a table goes to its cases by itself. Others that read
         * the table find them entered as well. */
        const ReferenceKind kind = code ? NAMED_BY_CODE : in_jump_table(rpx, site) ? NAMED_BY_TABLE : NAMED_BY_DATA;
        if (!refer(rpx, target, site, kind))
            return false;
    }
    return true;
}

static bool refer_branches(Rpx* rpx, const DrNativeSymbol* s) {
    const u8* code = image_bytes(&rpx->module, s->address, s->size);
    size_t field = lower_field(rpx, s->address);
    for (u32 offset = 0; code && offset < s->size; offset += 4u) {
        const u32 address = s->address + offset;
        while (field < rpx->field_count && rpx->fields[field].address < address)
            ++field;
        if (field < rpx->field_count && rpx->fields[field].address == address &&
            (rpx->fields[field].kind == DR_NATIVE_IMPORT24 || rpx->fields[field].kind == DR_NATIVE_LOADED))
            continue;
        const PPCInst in = ppc_decode(read_be32(code + offset), address);
        const DrNativeTransfer edge = dr_native_transfer(&rpx->symbols, s, &in);
        if ((edge.kind == DR_NATIVE_UNBOUND || edge.kind == DR_NATIVE_CALL_INTERIOR) &&
            !refer(rpx, edge.target, address, in.lk ? NAMED_BY_CALL : NAMED_BY_BRANCH))
            return false;
    }
    return code != NULL;
}

/* Distances name nothing by themselves. A function reaches all cases of a table
 * when they lie in it. */
static bool refer_cases(Rpx* rpx, const DrNativeSymbol* s) {
    const u8* words = image_bytes(&rpx->module, s->address, s->size);
    const DrNativeSymbol* owner = words ? dr_native_function_containing(&rpx->symbols, jump_table_target(s, words, 0)) : NULL;
    for (u32 offset = 0; words && offset < s->size; offset += 4u) {
        const u32 target = jump_table_target(s, words, offset);
        if ((!owner || target - owner->address >= owner->size) && !refer(rpx, target, s->address + offset, NAMED_BY_TABLE))
            return false;
    }
    return words != NULL;
}

/* Every place in the code that the module names and that is no function start.
 * Unless the function around it can be entered there, the interpreter runs it. */
static bool collect_references(Rpx* rpx) {
    bool ok = refer_relocations(rpx);
    for (size_t i = 0; i < rpx->symbols.count && ok; ++i) {
        const DrNativeSymbol* s = &rpx->symbols.entries[i];
        if (s->kind == DR_NATIVE_FUNCTION)
            ok = refer_branches(rpx, s);
        else if (is_jump_table(s))
            ok = refer_cases(rpx, s);
    }
    rpx->interior = malloc((rpx->reference_count + 1u) * sizeof(*rpx->interior));
    rpx->entered = calloc(rpx->reference_count + 1u, 1);
    if (!ok || !rpx->interior || !rpx->entered)
        return false;
    if (rpx->reference_count)
        qsort(rpx->references, rpx->reference_count, sizeof(*rpx->references), compare_reference);
    size_t count = 0;
    for (size_t i = 0; i < rpx->reference_count; ++i) {
        const Reference* r = &rpx->references[i];
        if (count && !compare_reference(&rpx->references[count - 1u], r))
            continue; /* a relocation may be there twice */
        if (!rpx->interior_count || rpx->interior[rpx->interior_count - 1u] != r->target)
            rpx->interior[rpx->interior_count++] = r->target;
        rpx->references[count++] = *r;
    }
    rpx->reference_count = count;
    return true;
}

static void list_references(FILE* out, const Rpx* rpx, bool entered, size_t places, size_t sites) {
    static const char* const kinds[] = {"data", "code", "branch", "call", "table"};
    for (size_t i = 0, r = 0; i < rpx->interior_count; ++i) {
        const u32 target = rpx->interior[i];
        const size_t first = r;
        while (r < rpx->reference_count && rpx->references[r].target == target)
            ++r;
        if ((rpx->entered[i] != 0) != entered || !places)
            continue;
        --places;
        const DrNativeSymbol* s = dr_native_function_containing(&rpx->symbols, target);
        fprintf(out, "  %08X in ", target);
        if (s)
            fprintf(out, "%08X", s->address);
        else
            fputs("no function", out);
        for (size_t n = first; n < r && n - first < sites; ++n)
            fprintf(out, "%s %s %08X", n == first ? ", from" : ",", kinds[rpx->references[n].kind], rpx->references[n].site);
        if (r - first > sites)
            fprintf(out, " and %zu more", r - first - sites);
        fputc('\n', out);
    }
}

static void list_branches(FILE* out, const Rpx* rpx, DrComputedBranch kind, size_t places) {
    for (size_t i = 0; i < rpx->notes.branch_count && places; ++i) {
        const DrDiscoveryBranch* b = &rpx->notes.branches[i];
        if (b->kind != kind)
            continue;
        --places;
        const DrNativeSymbol* s = dr_native_function_containing(&rpx->symbols, b->address);
        fprintf(out, "  %08X in %08X%s\n", b->address, s ? s->address : 0u,
                kind == DR_BRANCH_UNKNOWN ? ", a computed branch to unknown places" : "");
    }
}

static size_t count_branches(const Rpx* rpx, DrComputedBranch kind) {
    size_t count = 0;
    for (size_t i = 0; i < rpx->notes.branch_count; ++i)
        count += rpx->notes.branches[i].kind == kind;
    return count;
}

/* Sorts addresses and leaves each once. */
static size_t sort_addresses(u32* addresses, size_t count) {
    size_t kept = 0;
    if (count)
        qsort(addresses, count, sizeof(*addresses), compare_address);
    for (size_t i = 0; i < count; ++i)
        if (!kept || addresses[i] != addresses[kept - 1u])
            addresses[kept++] = addresses[i];
    return kept;
}

static bool collect_unentered(Rpx* rpx) {
    size_t count = 0;
    rpx->unentered = malloc((rpx->interior_count + rpx->notes.branch_count + 1u) * sizeof(*rpx->unentered));
    if (!rpx->unentered)
        return false;
    for (size_t i = 0; i < rpx->interior_count; ++i)
        if (!rpx->entered[i])
            rpx->unentered[count++] = rpx->interior[i];
    for (size_t i = 0; i < rpx->notes.branch_count; ++i)
        if (rpx->notes.branches[i].kind == DR_BRANCH_UNKNOWN)
            rpx->unentered[count++] = rpx->notes.branches[i].address;
    rpx->unentered_count = sort_addresses(rpx->unentered, count);
    return true;
}

/* A generated file is written beside the one that is there and takes its place only
 * when it differs. Thousands of files come out of a module, and a build compiles again
 * whatever has a new date. */
typedef struct {
    FILE* file;
    char path[4096];
} Output;

static FILE* open_output(Output* output, const char* directory, const char* name) {
    char beside[64];
    if (snprintf(beside, sizeof(beside), "%s.new", name) >= (int)sizeof(beside) ||
        snprintf(output->path, sizeof(output->path), "%s/%s", directory, name) >= (int)sizeof(output->path))
        return NULL;
    return output->file = dr_native_open_output(directory, beside);
}

static bool same_contents(const char* path, const char* other) {
    FILE* a = fopen(path, "rb");
    FILE* b = a ? fopen(other, "rb") : NULL;
    bool same = b != NULL;
    while (same) {
        char x[4096], y[4096];
        const size_t got = fread(x, 1, sizeof(x), a);
        same = fread(y, 1, sizeof(y), b) == got && !memcmp(x, y, got) && !ferror(a) && !ferror(b);
        if (got < sizeof(x))
            break;
    }
    if (a)
        fclose(a);
    if (b)
        fclose(b);
    return same;
}

static bool close_output(Output* output) {
    char beside[sizeof(output->path) + 4];
    const bool failed = ferror(output->file) != 0;
    const bool written = !fclose(output->file) && !failed;
    output->file = NULL;
    snprintf(beside, sizeof(beside), "%s.new", output->path);
    if (!written || same_contents(beside, output->path)) {
        remove(beside);
        return written;
    }
    remove(output->path); /* rename replaces nothing on Windows */
    if (!rename(beside, output->path))
        return true;
    fprintf(stderr, "cannot write native function output '%s'\n", output->path);
    return false;
}

/* Writes native_report.txt, and the start of what nothing can enter to stdout. */
static bool write_report(Rpx* rpx, const char* directory) {
    enum { LOGGED_PLACES = 16, LOGGED_SITES = 4 };
    if (!collect_unentered(rpx))
        return false;
    size_t closed = 0;
    for (size_t i = 0; i < rpx->interior_count; ++i)
        closed += !rpx->entered[i];
    const size_t unknown = count_branches(rpx, DR_BRANCH_UNKNOWN), pointers = count_branches(rpx, DR_BRANCH_POINTER),
                 switches = count_branches(rpx, DR_BRANCH_SWITCH);
    Output output = {0};
    FILE* out = open_output(&output, directory, "native_report.txt");
    if (!out)
        return false;
    fprintf(out, "%s\n\n%zu places without an entry: %zu addresses that the module names, %zu computed branches to unknown places\n",
            rpx->name, rpx->unentered_count, closed, unknown);
    list_references(out, rpx, false, SIZE_MAX, SIZE_MAX);
    list_branches(out, rpx, DR_BRANCH_UNKNOWN, SIZE_MAX);
    fprintf(out, "\n%zu addresses entered inside a function\n", rpx->interior_count - closed);
    list_references(out, rpx, true, SIZE_MAX, SIZE_MAX);
    fprintf(out, "\n%zu functions that run into the next one\n", rpx->notes.runs_on_count);
    for (size_t i = 0; i < rpx->notes.runs_on_count; ++i) {
        const u32 last = rpx->notes.runs_on[i];
        const DrNativeSymbol* s = dr_native_function_containing(&rpx->symbols, last);
        const u8* word = image_bytes(&rpx->module, last, 4u);
        fprintf(out, "  %08X into %08X%s\n", s ? s->address : last, last + 4u,
                word && ppc_decode(read_be32(word), last).lk ? ", behind a call" : "");
    }
    fprintf(out, "\n%zu computed branches: %zu to the cases of a table, %zu unknown, %zu through a pointer to a function\n",
            rpx->notes.branch_count, switches, unknown, pointers);
    list_branches(out, rpx, DR_BRANCH_POINTER, SIZE_MAX);
    printf("%s: %zu places without an entry (%zu addresses, %zu computed branches), %zu addresses entered inside a function, "
           "%zu functions that run into the next one, %zu branches through a pointer\n",
           rpx->name, rpx->unentered_count, closed, unknown, rpx->interior_count - closed, rpx->notes.runs_on_count, pointers);
    list_references(stdout, rpx, false, LOGGED_PLACES, LOGGED_SITES);
    list_branches(stdout, rpx, DR_BRANCH_UNKNOWN, LOGGED_PLACES);
    return close_output(&output);
}

/* Addresses of eight digits with commas between them, or `none`. */
static bool read_accepted(const char* text, u32** accepted, size_t* count) {
    *count = 0;
    free(*accepted);
    if (!(*accepted = malloc((strlen(text) / 9u + 1u) * sizeof(**accepted))))
        return false;
    if (!strcmp(text, "none"))
        return true;
    for (;; ++text) {
        u32 address = 0;
        for (unsigned digit = 0; digit < 8u; ++digit, ++text) {
            const unsigned char c = (unsigned char)*text;
            if (!isxdigit(c))
                return false;
            address = address << 4 | (u32)(isdigit(c) ? c - '0' : tolower(c) - 'a' + 10);
        }
        (*accepted)[(*count)++] = address;
        if (!*text)
            break;
        if (*text != ',')
            return false;
    }
    *count = sort_addresses(*accepted, *count);
    return true;
}

/* Compares the places by address, so that a new one cannot take the place of
 * one that is gone. */
static bool check_accepted(const Rpx* rpx, const u32* accepted, size_t count, const char* directory) {
    bool same = true;
    for (size_t i = 0, k = 0; i < rpx->unentered_count || k < count;) {
        const bool found = i < rpx->unentered_count && (k == count || rpx->unentered[i] <= accepted[k]);
        const bool known = k < count && (i == rpx->unentered_count || accepted[k] <= rpx->unentered[i]);
        if (found && !known)
            fprintf(stderr, "%s: %08X has no entry and is not accepted\n", rpx->name, rpx->unentered[i]);
        if (known && !found)
            fprintf(stderr, "%s: %08X is accepted, but it is no place without an entry\n", rpx->name, accepted[k]);
        same = same && found && known;
        i += found;
        k += known;
    }
    if (!same)
        fprintf(stderr, "%s: see %s/native_report.txt\n", rpx->name, directory);
    return same;
}

static bool emit_functions(const Rpx* rpx, const char* directory, FILE* manifest, FILE* catalog,
                           size_t* functions, unsigned* shards) {
    Output output = {0};
    FILE* shard = NULL;
    u32 words = 0;
    bool ok = true;
    for (size_t i = 0; i < rpx->symbols.count && ok; ++i) {
        const DrNativeSymbol* s = &rpx->symbols.entries[i];
        if (!has_entry(s))
            continue;
        if (!shard || words >= SHARD_WORDS) {
            char name[32];
            snprintf(name, sizeof(name), "native_%04u.c", (*shards)++);
            if (shard && !close_output(&output))
                return false;
            if (!(shard = open_output(&output, directory, name)))
                return false;
            fprintf(manifest, "    \"${CMAKE_CURRENT_LIST_DIR}/%s\"\n", name);
            fputs("#include \"native_module.h\"\n\n", shard);
            words = 0;
        }
        fprintf(catalog, "extern void dr_native_%08X%s(DrNativeCpu*, u8*);\n"
                         "extern const DrNativeContinuations dr_native_continuations_%08X%s;\n",
                s->address, rpx->suffix, s->address, rpx->suffix);
        const size_t field = lower_field(rpx, s->address), target = lower_target(rpx, s->address);
        const DrNativeEmission emission = {
            .local_targets = rpx->targets + target,
            .target_count = lower_target(rpx, s->address + s->size) - target,
            .relocations = rpx->fields + field,
            .relocation_count = lower_field(rpx, s->address + s->size) - field,
            .flat = true, .index = rpx->gates[i], .symbol_suffix = rpx->suffix,
            .symbol_gates = rpx->gates, .enter_anywhere = s->kind != DR_NATIVE_FUNCTION,
            .interior = rpx->interior, .interior_count = rpx->interior_count, .entered = rpx->entered,
            .host_atomics = rpx->host_atomics,
        };
        const u8* code = image_bytes(&rpx->module, s->address, s->size);
        const DrNativeSymbol body = {s->address, s->size, DR_NATIVE_FUNCTION, 0};
        /* An inlined helper has its instructions built in; no field may move. */
        ok = code && (s->kind == DR_NATIVE_FUNCTION || !emission.relocation_count) &&
             dr_emit_native_function_bytes(shard, &rpx->symbols, &body, code, &emission);
        if (!ok)
            fprintf(stderr, "cannot emit native function %08X\n", s->address);
        words += s->size / 4u;
        ++*functions;
    }
    return (!shard || close_output(&output)) && ok;
}

static void write_catalog(FILE* out, const Rpx* rpx, size_t functions) {
    const RpxPlan* plan = &rpx->plan;
    const char* s = rpx->suffix;
    fputs("\nstatic const DrNativeEntry entries[] = {\n", out);
    for (size_t i = 0; i < rpx->symbols.count; ++i) {
        const DrNativeSymbol* f = &rpx->symbols.entries[i];
        if (has_entry(f))
            fprintf(out, "    {0x%08Xu, dr_native_%08X%s, %uu, 0x%016llXull, &dr_native_continuations_%08X%s},\n",
                    f->address, f->address, s, f->size,
                    (unsigned long long)digest(image_bytes(&rpx->module, f->address, f->size), f->size), f->address, s);
    }
    fprintf(out, "};\nu8 dr_native_gates%s[%zu];\nstatic const DrNativeImportName import_names[] = {\n", s, functions + 1u);
    for (u32 i = 0; i < plan->import_count; ++i) {
        fputs("    {", out);
        write_string(out, plan->imports[i].library);
        fputs(", ", out);
        write_string(out, plan->imports[i].name);
        fprintf(out, ", %d},\n", plan->imports[i].data);
    }
    /* An unbound import hands its thunk address to the base loop. */
    fprintf(out, "    {0}\n};\nDrNativeImport dr_native_imports%s[] = {\n", s);
    for (u32 i = 0; i < plan->import_count; ++i) {
        u32 address = 0;
        for (u32 t = 0; t < plan->thunk_count && !address; ++t)
            if (plan->thunks[t].import == i)
                address = plan->thunks[t].original;
        fprintf(out, "    {dr_native_leave, 0x%08Xu},\n", address);
    }
    fputs("    {0}\n};\nstatic const DrNativeExport exports[] = {\n", out);
    for (u32 i = 0; i < plan->export_count; ++i) {
        fputs("    {", out);
        write_string(out, plan->exports[i].name);
        fprintf(out, ", 0x%08Xu, %d},\n", plan->exports[i].original, plan->exports[i].data);
    }
    fputs("    {0}\n};\nstatic const DrNativeOperand operand_sites[] = {\n", out);
    for (u32 i = 0, n = 0; i < plan->word_count; ++i) {
        const RpxPlanRelocation* r = &plan->relocations[plan->words[i].relocation];
        if (!takes_operand(rpx, &plan->words[i]))
            continue;
        const u32 target = (r->import >= 0 ? 0u : r->symbol_value) + (u32)r->addend;
        const s32 origin = r->import >= 0 ? r->import : r->symbol_section < 0 ? -2 : -1; /* DR_NATIVE_OPERAND_ABSOLUTE */
        fprintf(out, "    {0x%08Xu, %uu, %d, 0x%08Xu}, /* %u */\n", plan->words[i].address, plan->words[i].kind,
                origin, target, n++);
    }
    fprintf(out, "    {0}\n};\nu32 dr_native_operands%s[%zu];\n", s, rpx->operand_count + 1u);
    if (rpx->relocatable)
        fprintf(out, "u32 dr_native_bias%s;\n", s);
    fprintf(out, "const DrNativeModule dr_native_module%s = {\n    ", s);
    write_string(out, rpx->name);
    fprintf(out, ", DR_NATIVE_GENERATED_ABI, 0x%08Xu,\n    entries, %zu, dr_native_gates%s,\n"
                 "    import_names, dr_native_imports%s, %u,\n    exports, %u,\n"
                 "    operand_sites, dr_native_operands%s, %zu,\n    ",
            plan->entry, functions, s, s, plan->import_count, plan->export_count, s, rpx->operand_count);
    if (rpx->relocatable)
        fprintf(out, "&dr_native_bias%s\n};\n", s);
    else
        fputs("NULL\n};\n", out);
}

static bool emit_module(const Rpx* rpx, const char* directory, size_t* functions, unsigned* shards) {
    Output outputs[3] = {{0}};
    FILE* header = open_output(&outputs[0], directory, "native_module.h");
    FILE* manifest = header ? open_output(&outputs[1], directory, "native_sources.cmake") : NULL;
    FILE* catalog = manifest ? open_output(&outputs[2], directory, "native_catalog.c") : NULL;
    bool ok = catalog != NULL;
    if (ok) {
        write_header(header, rpx);
        fputs("set(DR_NATIVE_SOURCES\n    \"${CMAKE_CURRENT_LIST_DIR}/native_catalog.c\"\n", manifest);
        fputs("#include \"native_module.h\"\n\n", catalog);
        ok = emit_functions(rpx, directory, manifest, catalog, functions, shards);
    }
    if (ok) {
        write_catalog(catalog, rpx, *functions);
        fprintf(manifest, ")\nset(DR_NATIVE_FLAT_ABI %u)\n", DR_NATIVE_FLAT_ABI_VERSION);
    }
    for (unsigned i = 0; i < 3; ++i)
        if (outputs[i].file && !close_output(&outputs[i]))
            ok = false;
    return ok;
}

int dr_native_function_rpx_main(int argc, char** argv) {
    Rpx rpx = {0};
    bool usable = argc >= 5, gated = false;
    u32* accepted = NULL;
    size_t accepted_count = 0;
    for (int i = 5; i < argc && usable; ++i) {
        if (!strcmp(argv[i], "--relocatable")) {
            rpx.relocatable = true;
        } else if (!strcmp(argv[i], "--host-atomics")) {
            rpx.host_atomics = true;
        } else if (!strcmp(argv[i], "--accept-unentered") && i + 1 < argc) {
            gated = true;
            usable = read_accepted(argv[++i], &accepted, &accepted_count);
        } else {
            usable = false;
        }
    }
    if (!usable) {
        fprintf(stderr, "usage: %s function-native-rpx MODULE NAME OUTPUT_DIRECTORY [--relocatable] [--host-atomics] [--accept-unentered none|ADDRESS,...]\n",
                argv[0]);
        free(accepted);
        return 1;
    }
    rpx.name = argv[3];
    if (!*rpx.name || strlen(rpx.name) > 63) {
        fprintf(stderr, "invalid native module name\n");
        free(accepted);
        return 1;
    }
    rpx.suffix[0] = '_';
    for (size_t i = 0; rpx.name[i]; ++i)
        rpx.suffix[i+1] = isalnum((unsigned char)rpx.name[i]) ? rpx.name[i] : '_';
    /* Espresso work is counted in instructions. */
    dr_ppc_set_unit_cycles(true);
    DrDiscoveryStats stats = {0};
    size_t functions = 0;
    unsigned shards = 0;
    bool ok = rpx_module_load(&rpx.module, argv[2]) && rpx_plan_create(&rpx.plan, &rpx.module) &&
                    rpx_module_link(&rpx.module, &rpx.plan) && discover(&rpx, &stats) &&
                    collect_targets(&rpx) && collect_fields(&rpx) && number_entries(&rpx) && collect_references(&rpx) &&
                    make_dir_tree(argv[4]) && emit_module(&rpx, argv[4], &functions, &shards) &&
                    write_report(&rpx, argv[4]);
    if (ok)
        printf("%s: %zu functions and %zu register helpers in %u sources, "
               "%zu jump tables, %zu branch tables, %zu switch targets, "
               "%u imports, %zu operands; %u of %u text bytes covered\n",
               rpx.name, functions - stats.helpers, stats.helpers, shards, stats.jump_tables, stats.branch_tables, rpx.target_count,
               rpx.plan.import_count, rpx.operand_count, stats.covered_bytes, stats.text_bytes);
    if (ok && gated)
        ok = check_accepted(&rpx, accepted, accepted_count, argv[4]);
    dr_ppc_set_unit_cycles(false);
    free(rpx.targets);
    free(rpx.fields);
    free(rpx.gates);
    free(rpx.references);
    free(rpx.interior);
    free(rpx.entered);
    free(rpx.unentered);
    free(accepted);
    dr_discovery_notes_free(&rpx.notes);
    dr_native_symbols_free(&rpx.symbols);
    rpx_plan_free(&rpx.plan);
    rpx_module_free(&rpx.module);
    return ok ? 0 : 1;
}
