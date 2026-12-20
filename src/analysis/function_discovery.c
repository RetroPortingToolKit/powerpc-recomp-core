/* SPDX-License-Identifier: MIT */
#include "analysis/function_discovery.h"
#include "frontend/decoder.h"
#include <stdlib.h>
#include <string.h>

/* Function recovery for CodeWarrior-style GameCube executables.
 *
 * Boundaries come from strong evidence only: the entry point, direct call
 * targets, prologues that follow an unconditional transfer, code addresses
 * stored in data (vtables, callbacks) and tail-branch targets that begin
 * after a terminator. Each function's extent is what control flow reaches
 * from its start before the next boundary, including recovered switch
 * tables. Jump-table words are never taken as code pointers. Code no
 * boundary reaches starts a function of its own, so every instruction in
 * the text sections is emitted natively. The passes repeat until the
 * boundary set stops changing. */

#define MAX_PASSES 64
#define TABLE_SEARCH_WORDS 32
#define MAX_TABLE_ENTRIES 1024

typedef struct {
    u32 address;
    u32 size;
    const u8* bytes;
} Range;

typedef struct {
    u32 address;
    u32 count;
} Table;

typedef struct {
    u32 address;
    u32 size;
    DrNativeSymbolKind kind;
} Helper;

typedef struct {
    u32* items;
    size_t count, capacity;
} U32List;

typedef struct {
    Range text[DOL_NUM_TEXT];
    size_t text_count;
    Range data[DOL_NUM_DATA];
    size_t data_count;
    u32 text_words;
    /* Per text word: boundary origin bits, coverage stamp. */
    u8* origin;
    u32* stamp;
    u32* extent; /* size for a boundary that starts a function, else 0 */
    Table* tables;
    size_t table_count, table_capacity;
    Helper helpers[4 * 4];
    size_t helper_count;
    U32List work;
} Image;

enum {
    ORIGIN_ENTRY = 1u << 0,
    ORIGIN_CALL = 1u << 1,
    ORIGIN_PROLOGUE = 1u << 2,
    ORIGIN_POINTER = 1u << 3,
    ORIGIN_TAIL = 1u << 4,
    ORIGIN_GAP = 1u << 5,
    ORIGIN_HELPER = 1u << 6, /* boundary only; never walked as a function */
    ORIGIN_STRONG = ORIGIN_ENTRY | ORIGIN_CALL | ORIGIN_PROLOGUE | ORIGIN_TAIL,
    ORIGIN_SEED = ORIGIN_STRONG | ORIGIN_POINTER | ORIGIN_GAP,
};

static bool push(U32List* list, u32 value) {
    if (list->count == list->capacity) {
        const size_t next = list->capacity ? list->capacity * 2 : 256;
        u32* items = realloc(list->items, next * sizeof(*items));
        if (!items)
            return false;
        list->items = items;
        list->capacity = next;
    }
    list->items[list->count++] = value;
    return true;
}

static u32 be32(const u8* p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static const Range* find_range(const Range* ranges, size_t count, u32 address) {
    for (size_t i = 0; i < count; ++i)
        if (address >= ranges[i].address && address - ranges[i].address < ranges[i].size)
            return &ranges[i];
    return NULL;
}

/* Index of a text word, or UINT32_MAX outside the text sections. */
static u32 text_index(const Image* image, u32 address) {
    if (address & 3u)
        return UINT32_MAX;
    u32 base = 0;
    for (size_t i = 0; i < image->text_count; ++i) {
        const Range* r = &image->text[i];
        if (address >= r->address && address - r->address < r->size)
            return base + (address - r->address) / 4u;
        base += r->size / 4u;
    }
    return UINT32_MAX;
}

static bool read_word(const Image* image, u32 address, u32* value) {
    if (address & 3u)
        return false;
    const Range* r = find_range(image->text, image->text_count, address);
    if (!r)
        r = find_range(image->data, image->data_count, address);
    if (!r || r->size - (address - r->address) < 4u)
        return false;
    *value = be32(r->bytes + (address - r->address));
    return true;
}

static bool is_terminator(u32 raw) {
    if (raw == 0x4E800020u || raw == 0x4E800420u || raw == 0x4C000064u)
        return true; /* blr, bctr, rfi */
    /* b / ba, but not `b $+4`, which CodeWarrior emits as a no-op. */
    return (raw >> 26) == 18u && !(raw & 1u) && raw != 0x48000004u;
}

static bool is_code(u32 raw, u32 address) {
    return raw && ppc_decode(raw, address).op != PPC_OP_UNKNOWN;
}

/* An address where a function can plausibly begin: the start of a text
 * section, or just after an unconditional transfer or padding. */
static bool entry_shape(const Image* image, u32 address) {
    u32 raw;
    if (!read_word(image, address, &raw) || !is_code(raw, address))
        return false;
    const Range* r = find_range(image->text, image->text_count, address);
    if (!r)
        return false;
    if (address == r->address)
        return true;
    u32 previous;
    return read_word(image, address - 4u, &previous) && (previous == 0 || is_terminator(previous));
}

static bool is_prologue(u32 raw) {
    if (raw == 0x7C0802A6u) /* mflr r0 */
        return true;
    /* stwu r1,-n(r1) */
    return (raw & 0xFFFF0000u) == 0x94210000u && (raw & 0x8000u);
}

/* --- register save/restore helpers ------------------------------------- */

static void find_helpers(Image* image) {
    static const struct {
        u32 opcode;
        u32 stride;
        DrNativeSymbolKind kind;
    } shapes[] = {
        {36u, 4u, DR_NATIVE_SAVE_GPR},    /* stw  rN,-(32-N)*4(r11) */
        {32u, 4u, DR_NATIVE_RESTORE_GPR}, /* lwz  rN,-(32-N)*4(r11) */
        {54u, 8u, DR_NATIVE_SAVE_FPR},    /* stfd fN,-(32-N)*8(r11) */
        {50u, 8u, DR_NATIVE_RESTORE_FPR}, /* lfd  fN,-(32-N)*8(r11) */
    };
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        for (u32 off = 0; off + 19u * 4u <= r->size; off += 4u) {
            for (size_t s = 0; s < sizeof(shapes) / sizeof(shapes[0]); ++s) {
                bool match = true;
                for (u32 n = 14; n <= 31 && match; ++n) {
                    const u32 raw = be32(r->bytes + off + (n - 14u) * 4u);
                    const u32 displacement = (u32)(-(s32)((32u - n) * shapes[s].stride)) & 0xFFFFu;
                    match = raw == ((shapes[s].opcode << 26) | (n << 21) | (11u << 16) | displacement);
                }
                if (!match || be32(r->bytes + off + 18u * 4u) != 0x4E800020u)
                    continue;
                if (image->helper_count < sizeof(image->helpers) / sizeof(image->helpers[0]))
                    image->helpers[image->helper_count++] =
                        (Helper){r->address + off, 19u * 4u, shapes[s].kind};
                off += 18u * 4u;
                break;
            }
        }
    }
}

static const Helper* helper_containing(const Image* image, u32 address) {
    for (size_t i = 0; i < image->helper_count; ++i)
        if (address - image->helpers[i].address < image->helpers[i].size)
            return &image->helpers[i];
    return NULL;
}

/* --- boundaries ------------------------------------------------------- */

static bool add_boundary(Image* image, u32 address, u8 origin) {
    const u32 index = text_index(image, address);
    if (index == UINT32_MAX)
        return false;
    if ((origin & ORIGIN_SEED) && helper_containing(image, address))
        return false;
    const bool fresh = !(image->origin[index] & ORIGIN_SEED) && (origin & ORIGIN_SEED);
    image->origin[index] |= origin;
    return fresh;
}

static bool in_table(const Image* image, u32 address) {
    for (size_t i = 0; i < image->table_count; ++i)
        if (address - image->tables[i].address < image->tables[i].count * 4u)
            return true;
    return false;
}

static bool add_table(Image* image, u32 address, u32 count) {
    for (size_t i = 0; i < image->table_count; ++i) {
        if (image->tables[i].address == address) {
            if (count <= image->tables[i].count)
                return true;
            image->tables[i].count = count;
            return true;
        }
    }
    if (image->table_count == image->table_capacity) {
        const size_t next = image->table_capacity ? image->table_capacity * 2 : 64;
        Table* tables = realloc(image->tables, next * sizeof(*tables));
        if (!tables)
            return false;
        image->tables = tables;
        image->table_capacity = next;
    }
    image->tables[image->table_count++] = (Table){address, count};
    return true;
}

/* Next boundary in mask strictly after address within the same text section. */
static u32 next_boundary(const Image* image, u32 address, u8 mask) {
    const Range* r = find_range(image->text, image->text_count, address);
    const u32 end = r->address + r->size;
    u32 index = text_index(image, address);
    for (u32 a = address + 4u; a < end; a += 4u)
        if (image->origin[++index] & mask)
            return a;
    return end;
}

/* --- switch tables ---------------------------------------------------- */

static bool constant_before(const Image* image, u32 first, u32 at, u8 reg, u32* value, int depth, bool extended) {
    if (depth > 4)
        return false;
    /* Optimized switches hoist a table base into a nonvolatile GPR in
     * the prologue. Keep the index and bounds search close to the load.
     * Only use the extended window for a bounded, validated table. */
    const u32 distance=reg>=14 && extended ? 256u : TABLE_SEARCH_WORDS;
    for (u32 a = at; a > first && at - a < distance * 4u;) {
        a -= 4u;
        u32 raw;
        if (!read_word(image, a, &raw))
            return false;
        const PPCInst in = ppc_decode(raw, a);
        u32 base = 0;
        if (in.op == PPC_OP_ADDI && in.rD == reg) {
            if (in.rA && !constant_before(image, first, a, in.rA, &base, depth + 1, false))
                return false;
            *value = base + (u32)(s32)in.simm;
            return true;
        }
        if (in.op == PPC_OP_ADDIS && in.rD == reg) {
            if (in.rA && !constant_before(image, first, a, in.rA, &base, depth + 1, false))
                return false;
            *value = base + ((u32)(u16)in.simm << 16);
            return true;
        }
        if (in.op == PPC_OP_ORI && in.rA == reg) {
            if (!constant_before(image, first, a, in.rS, &base, depth + 1, false))
                return false;
            *value = base | in.uimm;
            return true;
        }
        /* Any other instruction naming reg as its destination ends the search. */
        if (in.rD == reg && in.op != PPC_OP_STW && in.op != PPC_OP_STWU && in.op != PPC_OP_CMPI &&
            in.op != PPC_OP_CMPLI && in.op != PPC_OP_B && in.op != PPC_OP_BC && in.op != PPC_OP_STFD)
            return false;
    }
    return false;
}

static bool writer_before(const Image* image, u32 first, u32 at, PPCOpcode op, u8 reg, PPCInst* found, u32* where) {
    for (u32 a = at; a > first && at - a < TABLE_SEARCH_WORDS * 4u;) {
        a -= 4u;
        u32 raw;
        if (!read_word(image, a, &raw))
            return false;
        const PPCInst in = ppc_decode(raw, a);
        const u8 dest = (in.op == PPC_OP_RLWINM || in.op == PPC_OP_ORI) ? in.rA : in.rD;
        if (in.op == op && (op == PPC_OP_CMPLI ? in.rA == reg : dest == reg)) {
            *found = in;
            *where = a;
            return true;
        }
    }
    return false;
}

/* Recovers `cmplwi rI,N; ...; slwi rJ,rI,2; lis/addi rT,table; lwzx rX,rT,rJ;
 * mtctr rX; bctr` and pushes the targets inside [first, limit). */
static bool recover_table(Image* image, u32 first, u32 limit, u32 bctr, bool probe) {
    PPCInst mtctr = {0}, load;
    u32 at_mtctr = 0, at_load;
    bool found = false;
    for (u32 a = bctr; a > first && bctr - a < 8u * 4u && !found;) {
        a -= 4u;
        u32 raw;
        if (!read_word(image, a, &raw))
            return false;
        mtctr = ppc_decode(raw, a);
        found = mtctr.op == PPC_OP_MTSPR && mtctr.spr == 9u;
        at_mtctr = a;
    }
    if (!found)
        return false;
    if (!writer_before(image, first, at_mtctr, PPC_OP_LWZX, mtctr.rS, &load, &at_load))
        return false;
    u32 table = 0;
    u8 index = 0;
    bool hoisted=false;
    if (constant_before(image, first, at_load, load.rA, &table, 0, false))
        index = load.rB;
    else if (constant_before(image, first, at_load, load.rB, &table, 0, false))
        index = load.rA;
    else if (load.rA>=14 && constant_before(image, first, at_load, load.rA, &table, 0, true)) {
        index=load.rB;
        hoisted=true;
    } else if (load.rB>=14 && constant_before(image, first, at_load, load.rB, &table, 0, true)) {
        index=load.rA;
        hoisted=true;
    }
    else
        return false;
    if (table & 3u || !(find_range(image->data, image->data_count, table) ||
                        find_range(image->text, image->text_count, table)))
        return false;

    u32 count = 0;
    PPCInst scale, compare;
    u32 at_scale, at_compare;
    if (writer_before(image, first, at_load, PPC_OP_RLWINM, index, &scale, &at_scale) &&
        scale.sh == 2 && scale.mb == 0 && scale.me == 29 &&
        writer_before(image, first, at_scale, PPC_OP_CMPLI, scale.rS, &compare, &at_compare))
        count = (u32)compare.uimm + 1u;

    /* Without a known caller, require a bounded switch and forward cases.
     * An open-ended list of code pointers could be a vtable. */
    if ((hoisted && !count) || (probe && (!count || in_table(image, table))))
        return false;
    const u32 bound = count ? count : MAX_TABLE_ENTRIES;
    u32 valid = 0;
    for (; valid < bound && valid < MAX_TABLE_ENTRIES; ++valid) {
        u32 target;
        if (!read_word(image, table + valid * 4u, &target) || target & 3u || target < first || target >= limit)
            break;
        if (probe && target <= bctr)
            break;
        if (!count && valid && in_table(image, table + valid * 4u))
            break;
    }
    if ((count && valid != count) || valid < 2u)
        return false;
    if (!add_table(image, table, valid))
        return false;
    if (probe)
        return true;
    for (u32 i = 0; i < valid; ++i) {
        u32 target;
        read_word(image, table + i * 4u, &target);
        if (!push(&image->work, target))
            return false;
    }
    return true;
}

/* --- extents ---------------------------------------------------------- */

/* Walks the function at start up to limit; returns its size (0 if its first
 * instruction is not code). Tail-branch targets outside it become boundary
 * candidates. */
static u32 walk(Image* image, u32 start, u32 limit, u32 mark, bool* changed) {
    image->work.count = 0;
    if (!push(&image->work, start))
        return 0;
    u32 end = start;
    while (image->work.count) {
        const u32 a = image->work.items[--image->work.count];
        if (a < start || a >= limit)
            continue;
        const u32 index = text_index(image, a);
        if (index == UINT32_MAX || image->stamp[index] == mark)
            continue;
        u32 raw;
        if (!read_word(image, a, &raw) || !is_code(raw, a))
            continue;
        image->stamp[index] = mark;
        if (a + 4u > end)
            end = a + 4u;
        const PPCInst in = ppc_decode(raw, a);
        const bool always = (in.bo & 0x14u) == 0x14u;
        switch (in.op) {
        case PPC_OP_B:
            if (in.lk) {
                push(&image->work, a + 4u);
            } else if (in.branch_target >= start && in.branch_target < limit) {
                push(&image->work, in.branch_target);
            } else if (entry_shape(image, in.branch_target) &&
                       add_boundary(image, in.branch_target, ORIGIN_TAIL)) {
                *changed = true;
            }
            break;
        case PPC_OP_BC:
            if (in.branch_target >= start && in.branch_target < limit && !in.lk)
                push(&image->work, in.branch_target);
            if (!always || in.lk)
                push(&image->work, a + 4u);
            break;
        case PPC_OP_BCLR:
            if (in.lk || !always)
                push(&image->work, a + 4u);
            break;
        case PPC_OP_BCCTR:
            if (in.lk || !always)
                push(&image->work, a + 4u);
            else
                recover_table(image, start, limit, a, false);
            break;
        case PPC_OP_RFI:
            break;
        default:
            push(&image->work, a + 4u);
            break;
        }
    }
    /* CodeWarrior ends a function whose last block branches back with an
     * unreachable `blr`. Keep it in the body when it is all that remains
     * before the next boundary. */
    u32 last = 0;
    if (end > start && limit - end <= 8u && read_word(image, end - 4u, &last) &&
        (last >> 26) == 18u && !(last & 3u)) {
        bool tail = true;
        for (u32 a = end; a < limit && tail; a += 4u) {
            u32 raw;
            tail = read_word(image, a, &raw) && is_code(raw, a) && (a + 4u < limit || raw == 0x4E800020u);
        }
        if (tail)
            end = limit;
    }
    return end - start;
}

/* Walks every seed in mask, bounded by the next seed in mask or helper. */
static bool compute_extents(Image* image, u8 mask, bool* changed) {
    static u32 generation;
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        for (u32 a = r->address; a < r->address + r->size; a += 4u) {
            const u32 index = text_index(image, a);
            image->extent[index] = 0;
            if (!(image->origin[index] & mask))
                continue;
            ++generation;
            image->extent[index] = walk(image, a, next_boundary(image, a, mask | ORIGIN_HELPER), generation, changed);
        }
    }
    return true;
}

static void mark_coverage(Image* image, u8* covered) {
    memset(covered, 0, image->text_words);
    for (size_t i = 0; i < image->helper_count; ++i) {
        const u32 first = text_index(image, image->helpers[i].address);
        memset(covered + first, 1, image->helpers[i].size / 4u);
    }
    for (u32 i = 0; i < image->text_words; ++i)
        if (image->extent[i])
            memset(covered + i, 1, image->extent[i] / 4u);
}

/* --- seeding passes --------------------------------------------------- */

static void seed_calls_and_prologues(Image* image) {
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        for (u32 off = 0; off < r->size; off += 4u) {
            const u32 a = r->address + off;
            const u32 raw = be32(r->bytes + off);
            if ((raw >> 26) == 18u && (raw & 1u)) {
                const PPCInst in = ppc_decode(raw, a);
                if (in.branch_target != a + 4u)
                    add_boundary(image, in.branch_target, ORIGIN_CALL);
            }
            if (is_prologue(raw) && entry_shape(image, a))
                add_boundary(image, a, ORIGIN_PROLOGUE);
        }
    }
}

/* A leaf reached only through a function pointer has no strong seed. Its
 * switch targets can look like function pointers in the very pass that
 * finds the leaf. Exclude verified table words before admitting those
 * pointers. Only the subsequent control-flow walk emits table symbols. */
static void probe_uncovered_switches(Image* image, const u8* covered) {
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        u32 first = r->address;
        const u32 base = text_index(image, first);
        for (u32 off = 0; off < r->size; off += 4u) {
            const u32 a = r->address + off;
            const u32 raw = be32(r->bytes + off);
            if (!covered[base + off / 4u] && raw == 0x4E800420u && a > first) {
                const u32 limit = next_boundary(image, a, ORIGIN_SEED | ORIGIN_HELPER);
                recover_table(image, first, limit, a, true);
            }
            if (covered[base + off / 4u] || !raw || is_terminator(raw))
                first = a + 4u;
        }
    }
}

/* Code addresses stored in data, outside every known function body. */
static bool seed_pointers(Image* image, const u8* covered) {
    bool changed = false;
    for (size_t d = 0; d < image->data_count; ++d) {
        const Range* r = &image->data[d];
        for (u32 off = 0; off + 4u <= r->size; off += 4u) {
            const u32 value = be32(r->bytes + off);
            const u32 index = text_index(image, value);
            if (index == UINT32_MAX || covered[index] || in_table(image, r->address + off))
                continue;
            if (entry_shape(image, value) && add_boundary(image, value, ORIGIN_POINTER))
                changed = true;
        }
    }
    return changed;
}

static bool seed_gaps(Image* image, const u8* covered) {
    bool changed = false;
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        bool in_gap = false;
        for (u32 off = 0; off < r->size; off += 4u) {
            const u32 a = r->address + off;
            const u32 index = text_index(image, a);
            if (covered[index]) {
                in_gap = false;
                continue;
            }
            const u32 raw = be32(r->bytes + off);
            if (!is_code(raw, a)) {
                in_gap = false;
                continue;
            }
            if (!in_gap && add_boundary(image, a, ORIGIN_GAP))
                changed = true;
            in_gap = true;
        }
    }
    return changed;
}

/* --- result ----------------------------------------------------------- */

static int symbol_order(const void* lhs, const void* rhs) {
    const DrNativeSymbol* a = lhs;
    const DrNativeSymbol* b = rhs;
    if (a->address != b->address)
        return a->address < b->address ? -1 : 1;
    return (int)a->kind - (int)b->kind;
}

static bool append(DrNativeSymbols* out, size_t* capacity, DrNativeSymbol symbol) {
    if (out->count == *capacity) {
        const size_t next = *capacity ? *capacity * 2 : 1024;
        DrNativeSymbol* entries = realloc(out->entries, next * sizeof(*entries));
        if (!entries)
            return false;
        out->entries = entries;
        *capacity = next;
    }
    out->entries[out->count++] = symbol;
    return true;
}

bool dr_discover_functions(const DOLFile* dol, DrNativeSymbols* result, DrDiscoveryStats* stats) {
    *result = (DrNativeSymbols){0};
    DrDiscoveryStats local = {0};
    Image image = {0};
    for (int i = 0; i < DOL_NUM_TEXT; ++i) {
        const u8* bytes = dol_get_text_section(dol, i);
        const u32 size = dol->header.text_sizes[i] & ~3u;
        if (bytes && size)
            image.text[image.text_count++] = (Range){dol->header.text_addresses[i], size, bytes};
    }
    for (int i = 0; i < DOL_NUM_DATA; ++i) {
        const u8* bytes = dol_get_data_section(dol, i);
        const u32 size = dol->header.data_sizes[i] & ~3u;
        if (bytes && size)
            image.data[image.data_count++] = (Range){dol->header.data_addresses[i], size, bytes};
    }
    for (size_t i = 0; i < image.text_count; ++i)
        image.text_words += image.text[i].size / 4u;
    if (!image.text_words)
        return false;
    image.origin = calloc(image.text_words, 1);
    image.stamp = calloc(image.text_words, sizeof(*image.stamp));
    image.extent = calloc(image.text_words, sizeof(*image.extent));
    u8* covered = calloc(image.text_words, 1);
    bool ok = image.origin && image.stamp && image.extent && covered;
    size_t capacity = 0;
    if (!ok)
        goto done;

    find_helpers(&image);
    for (size_t i = 0; i < image.helper_count; ++i)
        add_boundary(&image, image.helpers[i].address, ORIGIN_HELPER);
    for (size_t i = 0; i < image.text_count; ++i)
        if (entry_shape(&image, image.text[i].address))
            add_boundary(&image, image.text[i].address, ORIGIN_ENTRY);
    add_boundary(&image, dol->header.entry_point, ORIGIN_ENTRY);
    seed_calls_and_prologues(&image);

    /* Strong boundaries settle first, so a data word that points into a
     * switch case cannot cut the function before its table is recovered.
     * Pointer and gap starts are then admitted only outside known bodies. */
    bool settled = false, weak = false;
    for (int pass = 0; pass < MAX_PASSES && !settled; ++pass) {
        bool tails = false;
        image.table_count = 0;
        compute_extents(&image, weak ? ORIGIN_SEED : ORIGIN_STRONG, &tails);
        if (tails)
            continue;
        mark_coverage(&image, covered);
        const size_t reached_tables = image.table_count;
        probe_uncovered_switches(&image, covered);
        bool added = seed_pointers(&image, covered);
        image.table_count = reached_tables;
        if (!added)
            added = seed_gaps(&image, covered);
        if (!weak)
            weak = true;
        else
            settled = !added;
    }
    if (!settled) {
        fprintf(stderr, "function discovery did not settle in %d passes\n", MAX_PASSES);
        ok = false;
        goto done;
    }

    for (size_t t = 0; t < image.text_count && ok; ++t) {
        const Range* r = &image.text[t];
        for (u32 a = r->address; a < r->address + r->size && ok; a += 4u) {
            const u32 index = text_index(&image, a);
            const u8 origin = image.origin[index];
            if (image.extent[index]) {
                ok = append(result, &capacity, (DrNativeSymbol){a, image.extent[index], DR_NATIVE_FUNCTION, 0});
                ++local.functions;
                if (origin & ORIGIN_ENTRY) {
                } else if (origin & ORIGIN_CALL) ++local.call_seeds;
                else if (origin & ORIGIN_PROLOGUE) ++local.prologue_seeds;
                else if (origin & ORIGIN_POINTER) ++local.pointer_seeds;
                else if (origin & ORIGIN_TAIL) ++local.tail_seeds;
                else if (origin & ORIGIN_GAP) ++local.gap_seeds;
            }
        }
    }
    for (size_t i = 0; i < image.helper_count && ok; ++i) {
        const Helper* h = &image.helpers[i];
        ok = append(result, &capacity, (DrNativeSymbol){h->address, h->size, h->kind, 14});
        for (u8 n = 15; n <= 31 && ok; ++n)
            ok = append(result, &capacity, (DrNativeSymbol){h->address + (n - 14u) * 4u, 0, h->kind, n});
        ++local.helpers;
    }
    for (size_t i = 0; i < image.table_count && ok; ++i) {
        ok = append(result, &capacity, (DrNativeSymbol){image.tables[i].address, image.tables[i].count * 4u,
                                                         DR_NATIVE_JUMP_TABLE, 0});
        ++local.jump_tables;
    }
    if (ok) {
        qsort(result->entries, result->count, sizeof(*result->entries), symbol_order);
        mark_coverage(&image, covered);
        for (u32 i = 0; i < image.text_words; ++i)
            local.covered_bytes += covered[i] ? 4u : 0u;
        local.text_bytes = image.text_words * 4u;
    }

done:
    free(image.origin);
    free(image.stamp);
    free(image.extent);
    free(image.tables);
    free(image.work.items);
    free(covered);
    if (!ok)
        dr_native_symbols_free(result);
    else if (stats)
        *stats = local;
    return ok;
}

static const char* helper_name(DrNativeSymbolKind kind, bool body) {
    switch (kind) {
    case DR_NATIVE_SAVE_GPR: return body ? "__save_gpr" : "_savegpr_";
    case DR_NATIVE_RESTORE_GPR: return body ? "__restore_gpr" : "_restgpr_";
    case DR_NATIVE_SAVE_FPR: return body ? "__save_fpr" : "_savefpr_";
    case DR_NATIVE_RESTORE_FPR: return body ? "__restore_fpr" : "_restfpr_";
    default: return NULL;
    }
}

bool dr_write_discovered_symbols(FILE* out, const DrNativeSymbols* symbols) {
    for (size_t i = 0; i < symbols->count; ++i) {
        const DrNativeSymbol* s = &symbols->entries[i];
        int written;
        if (s->kind == DR_NATIVE_FUNCTION) {
            written = fprintf(out, "fn_%08X = .text:0x%08X; // type:function size:0x%X scope:global align:4\n",
                              s->address, s->address, s->size);
        } else if (s->kind == DR_NATIVE_JUMP_TABLE || s->kind == DR_NATIVE_POTENTIAL_JUMP_TABLE) {
            written = fprintf(out, "jumptable_%08X = .data:0x%08X; // type:object size:0x%X scope:local\n",
                              s->address, s->address, s->size);
        } else {
            written = 0;
            if (s->size)
                written = fprintf(out, "%s_%08X = .text:0x%08X; // type:function size:0x%X scope:global align:4\n",
                                  helper_name(s->kind, true), s->address, s->address, s->size);
            if (written >= 0)
                written = fprintf(out, "%s%u = .text:0x%08X; // type:label scope:global\n",
                                  helper_name(s->kind, false), s->first_register, s->address);
        }
        if (written < 0)
            return false;
    }
    return !ferror(out);
}

int dr_discover_functions_main(int argc, char** argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s discover-functions <main.dol> <symbols.txt>\n", argv[0]);
        return 2;
    }
    DOLFile dol = {0};
    if (!dol_load(&dol, argv[2])) {
        fprintf(stderr, "cannot read DOL %s\n", argv[2]);
        return 1;
    }
    DrNativeSymbols symbols;
    DrDiscoveryStats stats;
    const bool discovered = dr_discover_functions(&dol, &symbols, &stats);
    dol_free(&dol);
    if (!discovered)
        return 1;
    FILE* out = fopen(argv[3], "w");
    const bool written = out && dr_write_discovered_symbols(out, &symbols);
    if (out && fclose(out))
        return 1;
    dr_native_symbols_free(&symbols);
    if (!written) {
        fprintf(stderr, "cannot write %s\n", argv[3]);
        return 1;
    }
    printf("discovered %zu functions (%zu calls, %zu prologues, %zu pointers, %zu tail branches, %zu gaps), "
           "%zu jump tables, %zu helpers; %u of %u text bytes covered\n",
           stats.functions, stats.call_seeds, stats.prologue_seeds, stats.pointer_seeds, stats.tail_seeds,
           stats.gap_seeds, stats.jump_tables, stats.helpers, stats.covered_bytes, stats.text_bytes);
    return 0;
}
