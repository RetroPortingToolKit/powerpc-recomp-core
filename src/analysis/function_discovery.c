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
 * the text sections is emitted natively. Words inside an extent that control
 * flow does not reach belong to it only as long as no code address names
 * them. Code that holds a switch whose cases are not known is not split. The
 * passes repeat until the boundary set stops changing. */

#define MAX_PASSES 64
#define TABLE_SEARCH_WORDS 32
#define MAX_TABLE_ENTRIES 1024

typedef DrDiscoveryRange Range;

typedef struct {
    u32 address;
    u32 count;
    bool relative; /* distances from the table, not addresses */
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
    const Range* text;
    size_t text_count;
    const Range* data;
    size_t data_count;
    DrDiscoveryPointer* pointers; /* by site */
    size_t pointer_count;
    const u32* loaded;
    size_t loaded_count;
    bool relocated;
    bool branch_forms; /* Green Hills code: addic also forms addresses */
    u32 text_words;
    /* Per text word: boundary origin bits, coverage stamp. */
    u8* origin;
    u32* stamp;
    u32* extent; /* size for a boundary that starts a function, else 0 */
    u8* tail;    /* the unreached words that walk added at the end of it */
    u32 first_stamp; /* of the last pass; a lower one is a word it did not reach */
    Table* tables;
    size_t table_count, table_capacity;
    Table* branch_tables; /* by address */
    size_t branch_table_count, branch_table_capacity;
    Helper helpers[4 * 4];
    size_t helper_count;
    U32List work;
    U32List pending;  /* of the function being walked: each bctr not understood yet */
    U32List cases;    /* of the bctr being looked at: where its table leads */
    U32List trace;
    u32* owner;       /* per text word, the last target whose code it was */
    u32 last_owner;
    U32List branches; /* each reached bctr, then its DrComputedBranch */
    U32List open;     /* start and end of code with a switch that is not known */
} Image;

enum {
    COVERED_REACHED = 1,
    COVERED_INSIDE, /* unreached, before reached code of the same function */
    COVERED_TAIL,   /* unreached, at its end */
};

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

static bool set_by_loader(const Image* image, u32 address) {
    size_t first = 0, end = image->loaded_count;
    while (first < end) {
        const size_t middle = first + (end - first) / 2u;
        if (image->loaded[middle] < address)
            first = middle + 1u;
        else
            end = middle;
    }
    return first < image->loaded_count && image->loaded[first] == address;
}

#define NOWHERE UINT32_MAX /* no address of a word */

/* The code address that the loader stores in a data word, or NOWHERE. */
static u32 named_word(const Image* image, u32 site) {
    if ((site & 3u) || !find_range(image->data, image->data_count, site))
        return NOWHERE;
    size_t first = 0, end = image->pointer_count;
    while (first < end) {
        const size_t middle = first + (end - first) / 2u;
        if (image->pointers[middle].site < site)
            first = middle + 1u;
        else
            end = middle;
    }
    return first < image->pointer_count && image->pointers[first].site == site &&
           text_index(image, image->pointers[first].target) != UINT32_MAX ? image->pointers[first].target : NOWHERE;
}

/* rA is the destination of the immediate logic and rotate forms, and of the
 * register forms of logic, shift, extend and count. */
static bool writes_ra(u32 raw) {
    const u32 primary = raw >> 26, extended = raw >> 1 & 0x3ffu;
    if (primary != 31u)
        return primary >= 20u && primary <= 29u;
    switch (extended) {
    case 24: case 26: case 28: case 60: case 124: case 284: case 316: case 412: case 444: case 476:
    case 536: case 792: case 824: case 922: case 954:
        return true;
    default:
        return false;
    }
}

static bool writes_register(u32 raw, u8 reg) {
    const u32 primary = raw >> 26, d = raw >> 21 & 31u, a = raw >> 16 & 31u;
    if (writes_ra(raw))
        return a == reg;
    switch (primary) {
    case 7: case 8: case 12: case 13: case 14: case 15: case 32: case 34: case 40: case 42:
        return d == reg;
    case 33: case 35: case 41: case 43: /* loads with update */
        return d == reg || a == reg;
    case 37: case 39: case 45: case 49: case 51: case 53: case 55: case 57: case 61: /* and the others */
        return a == reg;
    case 46: /* lmw */
        return reg >= d;
    case 31:
        break;
    default:
        return false;
    }
    switch (raw >> 1 & 0x3ffu) {
    case 0: case 4: case 32: case 54: case 86: case 144: case 146: case 150: case 151: case 210: case 215:
    case 242: case 246: case 278: case 306: case 370: case 407: case 467: case 470: case 535: case 598:
    case 599: case 661: case 662: case 663: case 725: case 727: case 854: case 918: case 982: case 983:
    case 1014: /* compares, stores, floating-point loads, cache and system */
        return false;
    case 183: case 247: case 439: case 567: case 631: case 695: case 759:
        return a == reg;
    case 55: case 119: case 311: case 375:
        return d == reg || a == reg;
    default:
        return d == reg;
    }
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

/* Two distinct callable entries can be consecutive branches to one body.
 * The second looks like a b $+4 no-op, but inlining the body there leaves
 * the first entry with an interior target and no native tail call. Require
 * an existing boundary at the second entry and a real prologue after it. */
static bool adjacent_entry_body(const Image* image, u32 start, u32 limit, u32 pc, u32 raw) {
    u32 second, body;
    return pc == start && limit - start == 4u && raw == 0x48000008u &&
           read_word(image, limit, &second) && second == 0x48000004u &&
           read_word(image, limit + 4u, &body) && is_prologue(body);
}

/* Whether a relocated word with this address makes it a function start although
 * the word before it is not what entry_shape asks for: it begins with a
 * prologue, it is aligned with nops, or the function before it ends in `b $+4`.
 * Too weak where any data word that looks like an address counts. */
static bool pointed_start(const Image* image, u32 address) {
    u32 raw, previous = 0;
    const Range* r = find_range(image->text, image->text_count, address);
    if (!r || !read_word(image, address, &raw) || !is_code(raw, address))
        return false;
    if (is_prologue(raw))
        return true;
    u32 a = address;
    while (a > r->address && read_word(image, a - 4u, &previous) && previous == 0x60000000u)
        a -= 4u;
    if (a == address)
        return a > r->address && previous == 0x48000004u;
    return a == r->address || !previous || is_terminator(previous);
}

/* Green Hills restores registers through r11 in shared runs, entered by a
 * tail branch at the first register a function saved. */
static bool restores_from_r11(u32 raw) {
    const u32 primary = raw >> 26;
    return (primary == 32u || primary == 48u || primary == 50u) && (raw >> 16 & 31u) == 11u && (raw & 0x8000u);
}
static bool restore_entry(const Image* image, u32 address) {
    u32 raw, previous;
    return image->branch_forms && find_range(image->text, image->text_count, address) &&
           read_word(image, address, &raw) && read_word(image, address - 4u, &previous) &&
           restores_from_r11(previous) && (restores_from_r11(raw) || raw == 0x800B0004u);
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

static bool add_table(Image* image, u32 address, u32 count, bool relative) {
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
    image->tables[image->table_count++] = (Table){address, count, relative};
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
    // A short-lived register may add the low half to a nonvolatile
    // high half set in the prologue. Extend only that nonvolatile lookup.
    const u32 distance=reg>=14 && extended ? 256u : TABLE_SEARCH_WORDS;
    for (u32 a = at; a > first && at - a < distance * 4u;) {
        a -= 4u;
        u32 raw;
        if (!read_word(image, a, &raw))
            return false;
        const PPCInst in = ppc_decode(raw, a);
        u32 base = 0;
        if (image->branch_forms && in.op == PPC_OP_ADDIC && in.rD == reg) {
            if (!constant_before(image, first, a, in.rA, &base, depth + 1, false))
                return false;
            *value = base + (u32)(s32)in.simm;
            return true;
        }
        if (in.op == PPC_OP_ADDI && in.rD == reg) {
            if (in.rA && !constant_before(image, first, a, in.rA, &base, depth + 1, extended && depth == 0))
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
        if (image->branch_forms && writes_ra(raw)) {
            if (in.rA == reg)
                return false;
            continue;
        }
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

/* The instruction at an address; NOWHERE and words that are no code give one
 * without an operation. */
static PPCInst instruction_at(const Image* image, u32 address) {
    u32 raw = 0;
    read_word(image, address, &raw);
    return ppc_decode(raw, address);
}

static bool is_call(u32 raw) {
    const u32 primary = raw >> 26;
    return (raw & 1u) && (primary == 16u || primary == 18u || primary == 19u);
}

/* The last instruction before `at` that sets the register, or NOWHERE. A call
 * loses the volatile ones. */
static u32 last_writer(const Image* image, u32 first, u32 at, u8 reg) {
    for (u32 a = at; a > first;) {
        a -= 4u;
        u32 raw;
        if (!read_word(image, a, &raw) || (is_call(raw) && (!reg || (reg >= 3u && reg <= 12u))))
            break;
        if (writes_register(raw, reg))
            return a;
    }
    return NOWHERE;
}

/* Recovers `cmplwi rI,N; ...; slwi rJ,rI,2; lis/addi rT,table; lwzx rX,rT,rJ;
 * mtctr rX; bctr` and pushes the targets inside [first, limit). For an image
 * without relocations; settle_branch reads the others. */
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
    /* Another switch close by may have the nearest lwzx. */
    if (!writer_before(image, first, at_mtctr, PPC_OP_LWZX, mtctr.rS, &load, &at_load) ||
        last_writer(image, first, at_mtctr, mtctr.rS) != at_load)
        return false;
    u32 table = 0;
    u8 index = 0;
    bool hoisted=false;
    if (constant_before(image, first, at_load, load.rA, &table, 0, false))
        index = load.rB;
    else if (constant_before(image, first, at_load, load.rB, &table, 0, false))
        index = load.rA;
    else if (constant_before(image, first, at_load, load.rA, &table, 0, true)) {
        index=load.rB;
        hoisted=true;
    } else if (constant_before(image, first, at_load, load.rB, &table, 0, true)) {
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
    if (!add_table(image, table, valid, false))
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

/* Green Hills switches: `cmplwi rI,N; bgt; slwi rJ,rI,2; addis/addi table;
 * mtctr; bctr; b case0; b case1; ...`, or `lis rT; slwi rJ,rI,2; addic rT;
 * add rT,rJ,rT; mtctr; bctr; ...`. The formed address has to be the word
 * behind the bctr, so the pattern proves itself without a function start. */
static u32 branch_table_size(const Image* image, const Range* text, u32 bctr) {
    const u32 table = bctr + 4u;
    const u32 first = bctr - text->address > TABLE_SEARCH_WORDS * 4u ? bctr - TABLE_SEARCH_WORDS * 4u : text->address;
    u32 formed = 0, at = bctr, count = 0;
    u8 reg = 0;
    bool moved = false, scaled = false;
    while (at > first && !scaled) {
        at -= 4u;
        u32 raw, part;
        if (!read_word(image, at, &raw))
            return 0;
        const PPCInst in = ppc_decode(raw, at);
        if (!moved) {
            if (is_terminator(raw) || (in.op == PPC_OP_B && in.lk))
                return 0;
            if (in.op == PPC_OP_MTSPR && in.spr == 9u) {
                reg = in.rS;
                moved = true;
            }
        } else if (((in.op == PPC_OP_ADDI && in.rA) || in.op == PPC_OP_ADDIC) && in.rD == reg) {
            formed += (u32)(s32)in.simm;
            reg = in.rA;
        } else if (in.op == PPC_OP_ADDIS && in.rD == reg && in.rA) {
            formed += (u32)(u16)in.simm << 16;
            reg = in.rA;
        } else if (in.op == PPC_OP_ADD && in.rD == reg) {
            if (constant_before(image, first, at, in.rA, &part, 0, false))
                reg = in.rB;
            else if (constant_before(image, first, at, in.rB, &part, 0, false))
                reg = in.rA;
            else
                return 0;
            formed += part;
        } else if (in.op == PPC_OP_RLWINM && in.rA == reg) {
            if (in.sh != 2 || in.mb || in.me != 29)
                return 0;
            reg = in.rS;
            scaled = true;
        } else if (is_terminator(raw)) {
            return 0;
        }
    }
    if (!scaled || formed != table)
        return 0;
    PPCInst compare;
    u32 where, raw;
    const u32 bound = writer_before(image, first, at, PPC_OP_CMPLI, reg, &compare, &where)
                          ? (u32)compare.uimm + 1u : MAX_TABLE_ENTRIES;
    while (count < bound && count < MAX_TABLE_ENTRIES && read_word(image, table + count * 4u, &raw) &&
           (raw >> 26) == 18u && !(raw & 3u))
        ++count;
    return count;
}

static bool find_branch_tables(Image* image) {
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        for (u32 off = 4u; off < r->size; off += 4u) {
            if (be32(r->bytes + off) != 0x4E800420u)
                continue;
            const u32 count = branch_table_size(image, r, r->address + off);
            if (!count)
                continue;
            if (image->branch_table_count == image->branch_table_capacity) {
                const size_t next = image->branch_table_capacity ? image->branch_table_capacity * 2 : 64;
                Table* tables = realloc(image->branch_tables, next * sizeof(*tables));
                if (!tables)
                    return false;
                image->branch_tables = tables;
                image->branch_table_capacity = next;
            }
            image->branch_tables[image->branch_table_count++] = (Table){r->address + off + 4u, count, false};
        }
    }
    return true;
}

static const Table* branch_table_containing(const Image* image, u32 address) {
    for (size_t i = 0; i < image->branch_table_count; ++i)
        if (address - image->branch_tables[i].address < image->branch_tables[i].count * 4u)
            return &image->branch_tables[i];
    return NULL;
}

/* --- computed branches of a relocated image ---------------------------- */

/* What adds up to a value. */
typedef struct {
    u32 constant;
    u32 index;    /* the instruction that scales an index to words, or NOWHERE */
    bool wide;    /* an index that selects more than a word */
    bool outside; /* a part that an argument, a result or memory supplies */
    bool unknown; /* a part of which nothing is known */
} Sum;

static bool loads_word(PPCOpcode op) {
    return op == PPC_OP_LWZ || op == PPC_OP_LWZU || op == PPC_OP_LWZX || op == PPC_OP_LWZUX;
}

static bool is_move(const PPCInst* in) {
    return in->op == PPC_OP_OR && in->rS == in->rB;
}

static void add_index(Sum* sum, u32 at) {
    sum->unknown |= sum->index != NOWHERE;
    sum->index = at;
}

/* Whether a register without a writer holds what the caller or a call left. */
static bool supplied(const Image* image, u32 first, u32 at, u8 reg) {
    for (u32 a = at; a > first;) {
        u32 raw;
        a -= 4u;
        if (read_word(image, a, &raw) && is_call(raw))
            return reg == 3u || reg == 4u;
    }
    return reg >= 3u && reg <= 10u;
}

static void add_parts(const Image* image, u32 first, u32 limit, u32 at, u8 reg, int depth, Sum* sum);

/* A constant that the function keeps in a word of its stack frame, stored by
 * one instruction only. */
static bool constant_in_frame(const Image* image, u32 first, u32 limit, const PPCInst* load, int depth, u32* value) {
    u32 store = NOWHERE;
    for (u32 a = first; a < limit; a += 4u) {
        u32 raw;
        if (!read_word(image, a, &raw))
            return false;
        if ((raw >> 26) != 36u || (raw & 0x1fffffu) != (load->raw & 0x1fffffu))
            continue;
        if (store != NOWHERE)
            return false;
        store = a;
    }
    Sum sum = {.index = NOWHERE};
    if (store == NOWHERE)
        return false;
    add_parts(image, first, limit, store, instruction_at(image, store).rS, depth + 1, &sum);
    *value = sum.constant;
    return sum.index == NOWHERE && !sum.wide && !sum.outside && !sum.unknown;
}

/* Adds up what the register holds before `at`. */
static void add_parts(const Image* image, u32 first, u32 limit, u32 at, u8 reg, int depth, Sum* sum) {
    const u32 where = last_writer(image, first, at, reg);
    const PPCInst in = instruction_at(image, where);
    if (where == NOWHERE || depth > 8) {
        *(where == NOWHERE && supplied(image, first, at, reg) ? &sum->outside : &sum->unknown) = true;
        return;
    }
    u32 value;
    switch (in.op) {
    case PPC_OP_ADDI: case PPC_OP_ADDIC: case PPC_OP_ADDIS:
        sum->constant += in.op == PPC_OP_ADDIS ? (u32)(u16)in.simm << 16 : (u32)(s32)in.simm;
        if (in.rA || in.op == PPC_OP_ADDIC)
            add_parts(image, first, limit, where, in.rA, depth + 1, sum);
        return;
    case PPC_OP_ORI: /* adds only to a high half */
        sum->constant += in.uimm;
        if (instruction_at(image, last_writer(image, first, where, in.rS)).op == PPC_OP_ADDIS)
            add_parts(image, first, limit, where, in.rS, depth + 1, sum);
        else
            sum->unknown = true;
        return;
    case PPC_OP_ADD:
        add_parts(image, first, limit, where, in.rA, depth + 1, sum);
        add_parts(image, first, limit, where, in.rB, depth + 1, sum);
        return;
    case PPC_OP_OR:
        if (is_move(&in))
            add_parts(image, first, limit, where, in.rS, depth + 1, sum);
        else
            sum->unknown = true;
        return;
    case PPC_OP_RLWINM:
        if (in.mb > in.me || in.me > 29u)
            sum->unknown = true;
        else if (in.me < 29u)
            sum->wide = true;
        else if (!in.sh && !in.mb) /* an aligned address */
            add_parts(image, first, limit, where, in.rS, depth + 1, sum);
        else
            add_index(sum, where);
        return;
    case PPC_OP_MULLI:
        if (in.simm == 4)
            add_index(sum, where);
        else if (in.simm & 3)
            sum->unknown = true;
        else
            sum->wide = true;
        return;
    case PPC_OP_LWZ:
        if (in.rA != 1u)
            sum->outside = true;
        else if (constant_in_frame(image, first, limit, &in, depth, &value))
            sum->constant += value;
        else
            sum->unknown = true;
        return;
    case PPC_OP_LWZU: case PPC_OP_LWZX: case PPC_OP_LWZUX: case PPC_OP_LBZ: case PPC_OP_LBZU: case PPC_OP_LBZX:
    case PPC_OP_LBZUX: case PPC_OP_LHZ: case PPC_OP_LHZU: case PPC_OP_LHZX: case PPC_OP_LHZUX: case PPC_OP_LHA:
    case PPC_OP_LHAU: case PPC_OP_LHAX: case PPC_OP_LHAUX:
        *(in.rD == reg ? &sum->outside : &sum->unknown) = true; /* else the updated address */
        return;
    default:
        sum->unknown = true;
        return;
    }
}

/* The address from which the instruction loads its word. */
static Sum loaded_from(const Image* image, u32 first, u32 limit, u32 at) {
    const PPCInst in = instruction_at(image, at);
    Sum sum = {.index = NOWHERE};
    if (in.op == PPC_OP_LWZ || in.op == PPC_OP_LWZU)
        sum.constant = (u32)(s32)in.simm;
    if (in.rA == 1u)
        sum.outside = true; /* the function keeps the target in its frame */
    else if (in.rA)
        add_parts(image, first, limit, at, in.rA, 0, &sum);
    if (in.op == PPC_OP_LWZX || in.op == PPC_OP_LWZUX)
        add_parts(image, first, limit, at, in.rB, 0, &sum);
    return sum;
}

typedef struct {
    u32 table, count; /* count is 0 without a bound */
    bool named;       /* the table address is known */
    bool relative;
    bool outside;     /* it comes from an argument, a result or memory */
} Switch;

/* The number of cases that a compare allows: of the register that the index
 * comes from, and with the value that it still has there. */
static u32 bound_before(const Image* image, u32 first, u32 at_index) {
    const PPCInst scale = instruction_at(image, at_index);
    const u8 reg = scale.op == PPC_OP_MULLI ? scale.rA : scale.rS;
    PPCInst compare;
    u32 where;
    if (!writer_before(image, first, at_index, PPC_OP_CMPLI, reg, &compare, &where))
        return 0;
    const u32 set = last_writer(image, first, at_index, reg);
    if (set != NOWHERE && set > where &&
        instruction_at(image, set).raw != instruction_at(image, last_writer(image, first, where, reg)).raw)
        return 0;
    return (u32)compare.uimm + 1u;
}

/* Reads where a bctr goes from the instructions that make the value in CTR.
 * DR_BRANCH_SWITCH when an index selects it from a table, which may still be
 * an array of functions: by lwzx, or by lwz from the sum of table and index.
 * GCC loads a distance from the table and adds the table address. */
static DrComputedBranch read_branch(const Image* image, u32 first, u32 limit, u32 bctr, Switch* found) {
    *found = (Switch){0};
    PPCInst in = {0};
    u32 at = bctr;
    do {
        if (at <= first)
            return DR_BRANCH_UNKNOWN;
        at -= 4u;
        in = instruction_at(image, at);
        if (is_call(in.raw))
            return DR_BRANCH_UNKNOWN;
    } while (in.op != PPC_OP_MTSPR || in.spr != 9u);
    u8 reg = in.rS;
    u32 from;
    for (;;) {
        from = last_writer(image, first, at, reg);
        in = instruction_at(image, from);
        if (from == NOWHERE)
            return supplied(image, first, at, reg) ? DR_BRANCH_POINTER : DR_BRANCH_UNKNOWN;
        if (!is_move(&in))
            break;
        at = from;
        reg = in.rS;
    }
    if (in.op == PPC_OP_ADD) {
        const u8 sides[2] = {in.rA, in.rB};
        for (unsigned i = 0; i < 2u; ++i) {
            const u32 load = last_writer(image, first, from, sides[i]);
            if (!loads_word(instruction_at(image, load).op))
                continue;
            const Sum word = loaded_from(image, first, limit, load);
            if (word.index == NOWHERE)
                continue;
            Sum start = {.index = NOWHERE};
            add_parts(image, first, limit, from, sides[1u - i], 0, &start);
            *found = (Switch){word.constant, bound_before(image, first, word.index), false, true, false};
            found->named = !word.wide && !word.outside && !word.unknown && start.index == NOWHERE && !start.wide &&
                           !start.outside && !start.unknown && start.constant == word.constant;
            return DR_BRANCH_SWITCH;
        }
    }
    if (!loads_word(in.op)) {
        Sum value = {.index = NOWHERE};
        add_parts(image, first, limit, at, reg, 0, &value);
        return value.index == NOWHERE && !value.wide && !value.outside && !value.unknown ? DR_BRANCH_POINTER
                                                                                          : DR_BRANCH_UNKNOWN;
    }
    const Sum word = loaded_from(image, first, limit, from);
    if (word.index == NOWHERE) {
        /* A variable, or a member of an object or of a table of such. It is no
         * case unless the constant part is a place that names one. */
        const u32 target = named_word(image, word.constant);
        if (!word.unknown && (word.wide || !word.outside || target == NOWHERE || target <= first || target >= limit))
            return DR_BRANCH_POINTER;
        if (target == NOWHERE)
            return DR_BRANCH_UNKNOWN;
        found->outside = !word.unknown;
        return DR_BRANCH_SWITCH;
    }
    found->table = word.constant;
    found->count = bound_before(image, first, word.index);
    found->named = !word.wide && !word.outside && !word.unknown;
    found->outside = !word.unknown;
    return DR_BRANCH_SWITCH;
}

/* Where control goes after an instruction, within its function. */
static void push_successors(const Image* image, U32List* list, u32 address, u32 raw) {
    const PPCInst in = ppc_decode(raw, address);
    if ((in.op == PPC_OP_B || in.op == PPC_OP_BC) && !in.lk)
        push(list, in.branch_target);
    const Table* branches = in.op == PPC_OP_BCCTR && !in.lk ? branch_table_containing(image, address + 4u) : NULL;
    for (u32 i = 0; branches && i < branches->count; ++i)
        push(list, branches->address + i * 4u);
    if (dr_native_falls_through(&in))
        push(list, address + 4u);
}

static void add_case(Image* image, u32 target) {
    for (size_t i = 0; i < image->cases.count; ++i)
        if (image->cases.items[i] == target)
            return;
    push(&image->cases, target);
}

/* Whether the places in image->cases are parts of one function: the code of
 * one leads into that of another or into code that the walk with this mark has
 * reached, or takes down a stack frame that it did not make. Otherwise each may
 * be a function, as in an array of them that is called by a tail call. */
static bool cases_join(Image* image, u32 first, u32 limit, u32 mark) {
    const u32 before = image->last_owner;
    for (size_t i = 0; i < image->cases.count; ++i) {
        const u32 owner = ++image->last_owner;
        bool made = false, dropped = false, saved = false, restored = false;
        image->trace.count = 0;
        push(&image->trace, image->cases.items[i]);
        while (image->trace.count) {
            const u32 a = image->trace.items[--image->trace.count], index = text_index(image, a);
            u32 raw;
            if (a < first || a >= limit || index == UINT32_MAX || image->owner[index] == owner ||
                !read_word(image, a, &raw) || !is_code(raw, a))
                continue;
            if (image->owner[index] > before || (mark && image->stamp[index] == mark))
                return true;
            image->owner[index] = owner;
            if ((raw & 0xffff8000u) == 0x94218000u || (raw & 0xffff07ffu) == 0x7c21016eu) /* stwu, stwux */
                made = true;
            else if (writes_register(raw, 1))
                dropped = true;
            saved |= (raw & 0xfc1fffffu) == 0x7c0802a6u;    /* mflr */
            restored |= (raw & 0xfc1fffffu) == 0x7c0803a6u; /* mtlr */
            push_successors(image, &image->trace, a, raw);
        }
        if ((dropped && !made) || (restored && !saved))
            return true;
    }
    return false;
}

/* Begins a set of cases. Without a mark the code up to the bctr is part of it. */
static void begin_cases(Image* image, u32 first, u32 mark) {
    image->cases.count = 0;
    if (!mark)
        push(&image->cases, first);
}

static bool names_inside(const Image* image, u32 site, u32 above, u32 limit) {
    const u32 target = named_word(image, site);
    return target != NOWHERE && target > above && target < limit && !in_table(image, site);
}

/* A switch whose code does not show the address of its table. A run of
 * relocated words that all name places above `above` is the table when these
 * are parts of one function. A run that may also hold something else has to
 * lead to reached code only. Without a table, words that name such parts show
 * that there is one; else an address that the function did not make is that of
 * an array of functions. */
static DrComputedBranch infer_table(Image* image, u32 first, u32 limit, u32 above, u32 end, u32 mark, const Switch* found) {
    bool functions = false;
    for (size_t i = 0; i < image->pointer_count; ++i) {
        const u32 site = image->pointers[i].site;
        if (!names_inside(image, site, above, limit) || names_inside(image, site - 4u, above, limit))
            continue;
        u32 run = 0;
        while (run < MAX_TABLE_ENTRIES && names_inside(image, site + run * 4u, above, limit))
            ++run;
        const u32 count = found->count ? found->count : run;
        if (count < 2u || run < count)
            continue;
        begin_cases(image, first, mark);
        bool reached = true;
        for (u32 n = 0; n < count; ++n) {
            const u32 target = named_word(image, site + n * 4u);
            reached = reached && target < end;
            add_case(image, target);
        }
        if (!cases_join(image, first, limit, mark))
            functions |= run == count;
        else if ((reached || run == found->count) && add_table(image, site, count, false))
            return DR_BRANCH_SWITCH;
    }
    begin_cases(image, first, mark);
    for (size_t i = 0; i < image->pointer_count; ++i)
        if (names_inside(image, image->pointers[i].site, above, limit) && image->cases.count < MAX_TABLE_ENTRIES)
            add_case(image, image->pointers[i].target);
    if (cases_join(image, first, limit, mark))
        return DR_BRANCH_UNKNOWN;
    return found->outside || functions ? DR_BRANCH_POINTER : DR_BRANCH_UNKNOWN;
}

static bool leads_to_code(const Image* image, u32 address) {
    return text_index(image, address) != UINT32_MAX && is_code(instruction_at(image, address).raw, address);
}

/* What a bctr of the code in [first, limit) is, `end` and `mark` being those of
 * the walk so far. Only relocations make it certain: a case is a word that the
 * loader sets to an address in that code, or a distance to one. An array of
 * functions holds no distances, so a table of those that has a bound may also
 * lead to a part of the function that lies elsewhere. A recovered
 * table is added and leaves its cases in image->cases. Targets that may as well
 * be functions keep their own entries, and the bctr is a call through them.
 * Without a mark no walk has reached the bctr. */
static DrComputedBranch settle_branch(Image* image, u32 first, u32 limit, u32 end, u32 bctr, u32 mark) {
    Switch found;
    const u32 above = mark ? first : bctr;
    const DrComputedBranch kind = read_branch(image, first, limit, bctr, &found);
    if (kind != DR_BRANCH_SWITCH)
        return kind;
    if (!found.named)
        return found.relative ? DR_BRANCH_UNKNOWN : infer_table(image, first, limit, above, end, mark, &found);
    const u32 bound = found.count && found.count < MAX_TABLE_ENTRIES ? found.count : MAX_TABLE_ENTRIES;
    u32 entries = 0, inside = 0;
    begin_cases(image, first, mark);
    for (; entries < bound; ++entries) {
        const u32 at = found.table + entries * 4u;
        u32 word;
        if (!read_word(image, at, &word) || (!found.count && entries && in_table(image, at)))
            break;
        const u32 target = found.relative ? found.table + word : named_word(image, at);
        const bool here = (!(target & 3u) && target >= first && target < limit && (mark || target > bctr)) ||
                          (found.relative && found.count && leads_to_code(image, target));
        if (!here && !found.count)
            break;
        if (!here)
            continue;
        ++inside;
        if (target != first) /* a function may stand in an array that it calls */
            add_case(image, target);
    }
    if (!found.relative && (!inside || !cases_join(image, first, limit, mark)))
        return DR_BRANCH_POINTER;
    if (inside != (found.count ? found.count : entries) || inside < 2u || !add_table(image, found.table, inside, found.relative))
        return DR_BRANCH_UNKNOWN;
    return DR_BRANCH_SWITCH;
}

/* --- extents ---------------------------------------------------------- */

static bool add_pair(U32List* list, u32 first, u32 second) {
    if (!push(list, first))
        return false;
    if (push(list, second))
        return true;
    --list->count;
    return false;
}

/* Looks at the bctrs that the walk has met. True when it goes on in the cases
 * of one. The others stay pending meanwhile: what a case reaches tells more
 * about them. */
static bool settle_pending(Image* image, u32 start, u32 limit, u32 end, u32 mark) {
    for (size_t i = 0; i < image->pending.count; ++i) {
        const u32 bctr = image->pending.items[i];
        if (settle_branch(image, start, limit, end, bctr, mark) != DR_BRANCH_SWITCH)
            continue;
        add_pair(&image->branches, bctr, DR_BRANCH_SWITCH);
        image->pending.items[i] = image->pending.items[--image->pending.count];
        for (size_t n = 0; n < image->cases.count; ++n)
            push(&image->work, image->cases.items[n]);
        return true;
    }
    return false;
}

/* Walks the function at start up to limit; returns its size (0 if its first
 * instruction is not code) and how many words at its end are unreached.
 * Tail-branch targets outside it become boundary candidates. When it holds a
 * switch whose cases are not known, all code up to limit stays in it. */
static u32 walk(Image* image, u32 start, u32 limit, u32 mark, bool* changed, u8* unreached) {
    image->work.count = 0;
    image->pending.count = 0;
    *unreached = 0;
    if (!push(&image->work, start))
        return 0;
    u32 end = start;
    while (image->work.count || settle_pending(image, start, limit, end, mark)) {
        if (!image->work.count)
            continue;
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
            } else if (set_by_loader(image, a)) {
                break;
            } else if (in.branch_target >= start && in.branch_target < limit) {
                push(&image->work, in.branch_target);
            } else if ((entry_shape(image, in.branch_target) || restore_entry(image, in.branch_target) ||
                        adjacent_entry_body(image, start, limit, a, raw)) &&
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
        case PPC_OP_BCCTR: {
            if (in.lk || !always)
                push(&image->work, a + 4u);
            if (in.lk)
                break;
            const Table* branches = branch_table_containing(image, a + 4u);
            for (u32 i = 0; branches && i < branches->count; ++i)
                push(&image->work, branches->address + i * 4u);
            if (branches)
                add_pair(&image->branches, a, DR_BRANCH_SWITCH);
            else if (image->relocated)
                push(&image->pending, a);
            else if (always)
                recover_table(image, start, limit, a, false);
            break;
        }
        case PPC_OP_RFI:
            break;
        default:
            push(&image->work, a + 4u);
            break;
        }
    }
    bool open = false;
    for (size_t i = 0; i < image->pending.count; ++i) {
        const u32 bctr = image->pending.items[i];
        const DrComputedBranch kind = settle_branch(image, start, limit, end, bctr, mark);
        add_pair(&image->branches, bctr, kind);
        open |= kind == DR_BRANCH_UNKNOWN;
    }
    if (open) {
        for (u32 a = limit; a > end; a -= 4u)
            if (is_code(instruction_at(image, a - 4u).raw, a - 4u))
                end = a;
        add_pair(&image->open, start, end);
        return end - start;
    }
    /* CodeWarrior ends a function whose last block branches back with an
     * unreachable `blr`. Keep it in the body when it is all that remains
     * before the next boundary. The same words can be a small function behind
     * a tail call or an adjusting thunk, so a code address still claims them. */
    u32 last = 0;
    if (end > start && limit - end <= 8u && read_word(image, end - 4u, &last) &&
        (last >> 26) == 18u && !(last & 3u)) {
        bool tail = true;
        for (u32 a = end; a < limit && tail; a += 4u) {
            u32 raw;
            tail = read_word(image, a, &raw) && is_code(raw, a) && (a + 4u < limit || raw == 0x4E800020u);
        }
        if (tail) {
            *unreached = (u8)((limit - end) / 4u);
            end = limit;
        }
    }
    return end - start;
}

/* Walks every seed in mask, bounded by the next seed in mask or helper. */
static bool compute_extents(Image* image, u8 mask, bool* changed) {
    static u32 generation;
    image->first_stamp = generation + 1u;
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        for (u32 a = r->address; a < r->address + r->size; a += 4u) {
            const u32 index = text_index(image, a);
            image->extent[index] = 0;
            image->tail[index] = 0;
            if (!(image->origin[index] & mask))
                continue;
            ++generation;
            image->extent[index] = walk(image, a, next_boundary(image, a, mask | ORIGIN_HELPER), generation, changed,
                                        &image->tail[index]);
        }
    }
    return true;
}

static void mark_coverage(Image* image, u8* covered) {
    memset(covered, 0, image->text_words);
    for (size_t i = 0; i < image->helper_count; ++i) {
        const u32 first = text_index(image, image->helpers[i].address);
        memset(covered + first, COVERED_REACHED, image->helpers[i].size / 4u);
    }
    for (u32 i = 0; i < image->text_words; ++i) {
        const u32 words = image->extent[i] / 4u, body = words - image->tail[i];
        for (u32 n = 0; n < body; ++n)
            covered[i + n] = image->stamp[i + n] >= image->first_stamp ? COVERED_REACHED : COVERED_INSIDE;
        memset(covered + i + body, COVERED_TAIL, image->tail[i]);
    }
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
                if (in.branch_target != a + 4u && !set_by_loader(image, a))
                    add_boundary(image, in.branch_target, ORIGIN_CALL);
            }
            if (is_prologue(raw) && entry_shape(image, a))
                add_boundary(image, a, ORIGIN_PROLOGUE);
        }
    }
}

/* Keeps the arms of a switch in its function. GCC can save registers in the
 * arms that need it, not in front of the switch (separate shrink-wrapping).
 * Such an arm begins with mflr behind the bctr or behind the end of another
 * arm, just as a function does behind the one before it. A table of distances
 * tells them apart before any extent is known: nothing else holds distances
 * from itself that are added to its address for a bctr. What the switch and the
 * code before it reach, up to the last case, starts no function, unless a call
 * or the module names it. */
static void join_arms(Image* image) {
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        const u32 base = text_index(image, r->address);
        u32 first = r->address;
        for (u32 off = 0; off < r->size; off += 4u) {
            const u32 a = r->address + off;
            if (image->origin[base + off / 4u] & (ORIGIN_STRONG | ORIGIN_HELPER))
                first = a;
            if (be32(r->bytes + off) != 0x4E800420u || a == first)
                continue;
            const u32 limit = next_boundary(image, a, ORIGIN_ENTRY | ORIGIN_CALL | ORIGIN_HELPER);
            Switch found;
            if (read_branch(image, first, limit, a, &found) != DR_BRANCH_SWITCH || !found.relative || !found.named)
                continue;
            const u32 bound = found.count && found.count < MAX_TABLE_ENTRIES ? found.count : MAX_TABLE_ENTRIES;
            u32 entries = 0, last = first;
            image->trace.count = 0;
            push(&image->trace, first);
            for (; entries < bound; ++entries) {
                u32 word;
                if (!read_word(image, found.table + entries * 4u, &word) || !leads_to_code(image, found.table + word))
                    break;
                const u32 target = found.table + word;
                if (target > first && target < limit) {
                    push(&image->trace, target);
                    if (target > last)
                        last = target;
                } else if (!found.count) {
                    break;
                }
            }
            if (found.count && entries != found.count)
                continue;
            const u32 mark = ++image->last_owner;
            while (image->trace.count) {
                const u32 at = image->trace.items[--image->trace.count];
                if (at < first || at >= limit || !leads_to_code(image, at) || image->owner[text_index(image, at)] == mark)
                    continue;
                const u32 index = text_index(image, at);
                image->owner[index] = mark;
                if (at > first && at <= last)
                    image->origin[index] &= (u8)~ORIGIN_PROLOGUE;
                push_successors(image, &image->trace, at, instruction_at(image, at).raw);
            }
        }
    }
}

/* A leaf reached only through a function pointer has no strong seed. Its
 * switch targets can look like function pointers in the very pass that
 * finds the leaf. Exclude verified table words before admitting those
 * pointers. The leaf may also lie unreached inside another function, which
 * ends there once the pointer to it is admitted. Only the subsequent
 * control-flow walk emits table symbols. */
static void probe_uncovered_switches(Image* image, const u8* covered) {
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        u32 first = r->address;
        const u32 base = text_index(image, first);
        for (u32 off = 0; off < r->size; off += 4u) {
            const u32 a = r->address + off;
            const u32 raw = be32(r->bytes + off);
            const u8 state = covered[base + off / 4u];
            const bool unreached = !state || state == COVERED_INSIDE;
            if (unreached && raw == 0x4E800420u && a > first && !branch_table_containing(image, a + 4u)) {
                const u32 limit = next_boundary(image, a, ORIGIN_SEED | ORIGIN_HELPER);
                /* `first` is a guess: what makes the value may lie before it. */
                Switch found;
                if (!image->relocated)
                    recover_table(image, first, limit, a, true);
                else if (read_branch(image, first, limit, a, &found) == DR_BRANCH_SWITCH &&
                         settle_branch(image, first, limit, limit, a, 0) == DR_BRANCH_UNKNOWN)
                    add_pair(&image->open, first, limit);
            }
            if (!unreached || !raw || is_terminator(raw))
                first = a + 4u;
        }
    }
}

/* Whether a relocated field completes an address in a register: the low half
 * in addi, addic or ori. In a load or store it is a place to access. */
bool dr_discovery_forms_address(u32 raw) {
    const u32 primary = raw >> 26;
    return primary == 24u || ((primary == 12u || primary == 14u) && (raw >> 16 & 31u));
}

/* Whether the target may be a case of a switch that is not known. */
static bool may_be_case(const Image* image, u32 target) {
    for (size_t i = 0; i < image->open.count; i += 2u)
        if (target > image->open.items[i] && target < image->open.items[i + 1u])
            return true;
    return false;
}

/* Code addresses stored in data, outside every known function body or in the
 * unreached words at the end of one. A word that the loader relocates to a code
 * address is stronger evidence, and so is an address that relocated code
 * forms: it also names a function inside a body, either unreached or reached
 * only through a call that never returns or a `b $+4`. A plain word there can
 * be a case of a switch not recovered. */
static bool seed_pointers(Image* image, const u8* covered) {
    bool changed = false;
    for (size_t i = 0; i < image->pointer_count; ++i) {
        const DrDiscoveryPointer* p = &image->pointers[i];
        const u32 index = text_index(image, p->target);
        if (index == UINT32_MAX || (image->origin[index] & ORIGIN_SEED) || in_table(image, p->site) ||
            branch_table_containing(image, p->target))
            continue;
        const bool reached = covered[index] == COVERED_REACHED;
        if (reached || covered[index] == COVERED_INSIDE) {
            u32 raw;
            if (!image->relocated || (!find_range(image->data, image->data_count, p->site) &&
                                      !(read_word(image, p->site & ~3u, &raw) && dr_discovery_forms_address(raw))))
                continue;
        }
        if (((!reached && entry_shape(image, p->target)) || (image->relocated && pointed_start(image, p->target))) &&
            !may_be_case(image, p->target) && add_boundary(image, p->target, ORIGIN_POINTER))
            changed = true;
    }
    for (size_t d = 0; !image->relocated && d < image->data_count; ++d) {
        const Range* r = &image->data[d];
        for (u32 off = 0; off + 4u <= r->size; off += 4u) {
            const u32 value = be32(r->bytes + off);
            const u32 index = text_index(image, value);
            if (index == UINT32_MAX || (covered[index] && covered[index] != COVERED_TAIL) ||
                in_table(image, r->address + off))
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

static int pointer_order(const void* lhs, const void* rhs) {
    const DrDiscoveryPointer* a = lhs;
    const DrDiscoveryPointer* b = rhs;
    if (a->site != b->site)
        return a->site < b->site ? -1 : 1;
    return a->target < b->target ? -1 : a->target > b->target;
}

static int branch_order(const void* lhs, const void* rhs) {
    const DrDiscoveryBranch *a = lhs, *b = rhs;
    return a->address < b->address ? -1 : a->address > b->address;
}

/* The bctrs that no walk reached. Their cases are no part of the function, so
 * a switch among them counts as unknown. */
static bool look_at_unreached(Image* image) {
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        for (u32 start = r->address; start < r->address + r->size; start += 4u) {
            const u32 index = text_index(image, start), end = start + image->extent[index];
            for (u32 a = start; a < end; a += 4u) {
                const PPCInst in = instruction_at(image, a);
                if (in.op != PPC_OP_BCCTR || in.lk || image->stamp[index + (a - start) / 4u] >= image->first_stamp)
                    continue;
                DrComputedBranch kind = DR_BRANCH_SWITCH;
                if (!branch_table_containing(image, a + 4u) &&
                    settle_branch(image, start, end, end, a, 0) != DR_BRANCH_POINTER)
                    kind = DR_BRANCH_UNKNOWN;
                if (!add_pair(&image->branches, a, kind))
                    return false;
            }
        }
    }
    return true;
}

/* What the walk of the last pass left behind. */
static bool take_notes(Image* image, DrDiscoveryNotes* notes) {
    U32List into = {0};
    bool ok = look_at_unreached(image);
    for (size_t t = 0; t < image->text_count && ok; ++t) {
        const Range* r = &image->text[t];
        for (u32 a = r->address; a < r->address + r->size && ok; a += 4u) {
            const u32 index = text_index(image, a), size = image->extent[index], next = a + size;
            const PPCInst last = instruction_at(image, next - 4u);
            if (size && next < r->address + r->size && image->extent[index + size / 4u] &&
                image->stamp[index + size / 4u - 1u] >= image->first_stamp && dr_native_falls_through(&last))
                ok = push(&into, next - 4u);
        }
    }
    const size_t count = image->branches.count / 2u;
    DrDiscoveryBranch* branches = ok ? malloc((count + 1u) * sizeof(*branches)) : NULL;
    if (!branches) {
        free(into.items);
        return false;
    }
    for (size_t i = 0; i < count; ++i)
        branches[i] = (DrDiscoveryBranch){image->branches.items[i * 2u], (DrComputedBranch)image->branches.items[i * 2u + 1u]};
    qsort(branches, count, sizeof(*branches), branch_order);
    *notes = (DrDiscoveryNotes){branches, count, into.items, into.count};
    return true;
}

void dr_discovery_notes_free(DrDiscoveryNotes* notes) {
    free(notes->branches);
    free(notes->runs_on);
    *notes = (DrDiscoveryNotes){0};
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
    Range text[DOL_NUM_TEXT], data[DOL_NUM_DATA];
    DrDiscoveryInput input = {.text = text, .data = data, .entries = &dol->header.entry_point, .entry_count = 1};
    for (int i = 0; i < DOL_NUM_TEXT; ++i) {
        const u8* bytes = dol_get_text_section(dol, i);
        const u32 size = dol->header.text_sizes[i] & ~3u;
        if (bytes && size)
            text[input.text_count++] = (Range){dol->header.text_addresses[i], size, bytes};
    }
    for (int i = 0; i < DOL_NUM_DATA; ++i) {
        const u8* bytes = dol_get_data_section(dol, i);
        const u32 size = dol->header.data_sizes[i] & ~3u;
        if (bytes && size)
            data[input.data_count++] = (Range){dol->header.data_addresses[i], size, bytes};
    }
    return dr_discover_image_functions(&input, result, stats);
}

bool dr_discover_image_functions(const DrDiscoveryInput* input, DrNativeSymbols* result, DrDiscoveryStats* stats) {
    *result = (DrNativeSymbols){0};
    DrDiscoveryStats local = {0};
    Image image = {
        .text = input->text, .text_count = input->text_count,
        .data = input->data, .data_count = input->data_count,
        .loaded = input->loaded, .loaded_count = input->loaded_count,
        .relocated = input->relocated, .branch_forms = input->branch_tables,
    };
    for (size_t i = 0; i < image.text_count; ++i)
        image.text_words += image.text[i].size / 4u;
    if (!image.text_words)
        return false;
    image.origin = calloc(image.text_words, 1);
    image.stamp = calloc(image.text_words, sizeof(*image.stamp));
    image.extent = calloc(image.text_words, sizeof(*image.extent));
    image.tail = calloc(image.text_words, 1);
    image.owner = calloc(image.text_words, sizeof(*image.owner));
    image.pointers = malloc((input->pointer_count + 1u) * sizeof(*image.pointers));
    u8* covered = calloc(image.text_words, 1);
    if (image.pointers && input->pointer_count) {
        image.pointer_count = input->pointer_count;
        memcpy(image.pointers, input->pointers, input->pointer_count * sizeof(*image.pointers));
        qsort(image.pointers, image.pointer_count, sizeof(*image.pointers), pointer_order);
    }
    bool ok = image.origin && image.stamp && image.extent && image.tail && image.owner && image.pointers && covered &&
              (!input->branch_tables || find_branch_tables(&image));
    size_t capacity = 0;
    if (!ok)
        goto done;

    find_helpers(&image);
    for (size_t i = 0; i < image.helper_count; ++i)
        add_boundary(&image, image.helpers[i].address, ORIGIN_HELPER);
    for (size_t i = 0; i < image.text_count; ++i)
        if (entry_shape(&image, image.text[i].address))
            add_boundary(&image, image.text[i].address, ORIGIN_ENTRY);
    for (size_t i = 0; i < input->entry_count; ++i)
        add_boundary(&image, input->entries[i], ORIGIN_ENTRY);
    seed_calls_and_prologues(&image);
    if (image.relocated)
        join_arms(&image);

    /* Strong boundaries settle first, so a data word that points into a
     * switch case cannot cut the function before its table is recovered.
     * Gap starts are then admitted only outside known bodies, pointer starts
     * inside one only as seed_pointers says. */
    bool settled = false, weak = false;
    for (int pass = 0; pass < MAX_PASSES && !settled; ++pass) {
        bool tails = false;
        image.table_count = 0;
        image.open.count = image.branches.count = 0;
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
                                                         image.tables[i].relative ? DR_NATIVE_RELATIVE_JUMP_TABLE :
                                                                                    DR_NATIVE_JUMP_TABLE, 0});
        ++local.jump_tables;
    }
    for (size_t i = 0; i < image.branch_table_count && ok; ++i) {
        ok = append(result, &capacity, (DrNativeSymbol){image.branch_tables[i].address, image.branch_tables[i].count * 4u,
                                                         DR_NATIVE_BRANCH_TABLE, 0});
        ++local.branch_tables;
    }
    if (ok) {
        qsort(result->entries, result->count, sizeof(*result->entries), symbol_order);
        mark_coverage(&image, covered);
        for (u32 i = 0; i < image.text_words; ++i)
            local.covered_bytes += covered[i] ? 4u : 0u;
        local.text_bytes = image.text_words * 4u;
        ok = !input->notes || take_notes(&image, input->notes);
    }

done:
    free(image.origin);
    free(image.stamp);
    free(image.extent);
    free(image.tail);
    free(image.pointers);
    free(image.owner);
    free(image.pending.items);
    free(image.cases.items);
    free(image.trace.items);
    free(image.branches.items);
    free(image.open.items);
    free(image.tables);
    free(image.branch_tables);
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
        if (s->kind == DR_NATIVE_BRANCH_TABLE || s->kind == DR_NATIVE_RELATIVE_JUMP_TABLE) {
            continue; /* dtk has no such symbol; the first is code of its function */
        } else if (s->kind == DR_NATIVE_FUNCTION) {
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
