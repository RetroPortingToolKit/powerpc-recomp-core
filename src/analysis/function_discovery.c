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
 * them. An address that may be a case of a switch without a recovered table
 * starts nothing. The passes repeat until the boundary set stops changing. */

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
    U32List unnamed; /* of the function being walked: a bctr whose table address
                      * is unknown, then the number of cases or 0 */
    U32List open;    /* start and end of code with a switch that has no table */
    U32List open_switches; /* and the bctr of each in reached code */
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

static bool constant_before(const Image* image, u32 first, u32 at, u8 reg, u32* value, int depth) {
    if (depth > 4)
        return false;
    for (u32 a = at; a > first && at - a < TABLE_SEARCH_WORDS * 4u;) {
        a -= 4u;
        u32 raw;
        if (!read_word(image, a, &raw))
            return false;
        const PPCInst in = ppc_decode(raw, a);
        u32 base = 0;
        if (image->branch_forms && in.op == PPC_OP_ADDIC && in.rD == reg) {
            if (!constant_before(image, first, a, in.rA, &base, depth + 1))
                return false;
            *value = base + (u32)(s32)in.simm;
            return true;
        }
        if (in.op == PPC_OP_ADDI && in.rD == reg) {
            if (in.rA && !constant_before(image, first, a, in.rA, &base, depth + 1))
                return false;
            *value = base + (u32)(s32)in.simm;
            return true;
        }
        if (in.op == PPC_OP_ADDIS && in.rD == reg) {
            if (in.rA && !constant_before(image, first, a, in.rA, &base, depth + 1))
                return false;
            *value = base + ((u32)(u16)in.simm << 16);
            return true;
        }
        if (in.op == PPC_OP_ORI && in.rA == reg) {
            if (!constant_before(image, first, a, in.rS, &base, depth + 1))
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
    if (constant_before(image, first, at_load, load.rA, &table, 0))
        index = load.rB;
    else if (constant_before(image, first, at_load, load.rB, &table, 0))
        index = load.rA;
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
    if (probe && (!count || in_table(image, table)))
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

/* The instruction at an address; NOWHERE and words that are no code give one
 * without an operation. */
static PPCInst instruction_at(const Image* image, u32 address) {
    u32 raw = 0;
    read_word(image, address, &raw);
    return ppc_decode(raw, address);
}

/* The last instruction before `at` that sets the register, or NOWHERE. */
static u32 last_writer(const Image* image, u32 first, u32 at, u8 reg) {
    for (u32 a = at; a > first && at - a < TABLE_SEARCH_WORDS * 4u;) {
        a -= 4u;
        u32 raw;
        if (!read_word(image, a, &raw))
            break;
        const u32 primary = raw >> 26;
        if ((raw & 1u) && (primary == 16u || primary == 18u || primary == 19u) && (!reg || (reg >= 3u && reg <= 12u)))
            break; /* a call */
        if (writes_register(raw, reg))
            return a;
    }
    return NOWHERE;
}

/* A constant that the function keeps in a word of its stack frame, stored by
 * one instruction only. */
static bool constant_in_frame(const Image* image, u32 first, u32 limit, u32 at, u8 reg, u32* value) {
    const PPCInst load = instruction_at(image, last_writer(image, first, at, reg));
    if (load.op != PPC_OP_LWZ || load.rA != 1u)
        return false;
    u32 store = NOWHERE;
    for (u32 a = first; a < limit; a += 4u) {
        u32 raw;
        if (!read_word(image, a, &raw))
            return false;
        if ((raw >> 26) != 36u || (raw & 0x1fffffu) != (load.raw & 0x1fffffu))
            continue;
        if (store != NOWHERE)
            return false;
        store = a;
    }
    return store != NOWHERE && constant_before(image, first, store, instruction_at(image, store).rS, value, 0);
}

typedef struct {
    u32 at;       /* where both registers hold their value */
    u8 a, b;
    u32 distance; /* from their sum to the word */
} SumLoad;

static bool loads_from_sum(const Image* image, u32 first, u32 at, SumLoad* load) {
    const PPCInst in = instruction_at(image, at);
    if (in.op == PPC_OP_LWZX && in.rA) {
        *load = (SumLoad){at, in.rA, in.rB, 0};
        return true;
    }
    if (in.op != PPC_OP_LWZ || !in.rA)
        return false;
    const u32 where = last_writer(image, first, at, in.rA);
    const PPCInst add = instruction_at(image, where);
    *load = (SumLoad){where, add.rA, add.rB, (u32)(s32)in.simm};
    return add.op == PPC_OP_ADD;
}

typedef struct {
    u32 table, count;     /* count is 0 without a bound */
    bool named, relative; /* whether the table address is known */
} Switch;

/* Whether a bctr goes where a word says that an index scaled to words selects:
 * by lwzx, or by lwz from the sum of table and index. With `relative` the word
 * is a distance to which the code adds the table address, as GCC does. A call
 * of a pointer to a member or of a virtual function scales nothing. */
static bool find_switch(const Image* image, u32 first, u32 limit, u32 bctr, Switch* found) {
    PPCInst in = {0};
    u32 a = bctr;
    do {
        if (a <= first || bctr - a >= 8u * 4u)
            return false;
        a -= 4u;
        in = instruction_at(image, a);
        if (in.lk)
            return false;
    } while (in.op != PPC_OP_MTSPR || in.spr != 9u);
    *found = (Switch){0};
    const u32 at = last_writer(image, first, a, in.rS);
    in = instruction_at(image, at);
    SumLoad load = {0};
    u8 origin = 0;
    if (in.op == PPC_OP_ADD) {
        const u8 sides[2] = {in.rA, in.rB};
        for (unsigned i = 0; i < 2u && !found->relative; ++i) {
            found->relative = loads_from_sum(image, first, last_writer(image, first, at, sides[i]), &load);
            origin = sides[1u - i];
        }
        if (!found->relative)
            return false;
    } else if (!loads_from_sum(image, first, at, &load)) {
        return false;
    }
    for (unsigned i = 0; i < 2u; ++i) {
        const u8 index = i ? load.a : load.b, base = i ? load.b : load.a;
        const u32 at_scale = last_writer(image, first, load.at, index);
        const PPCInst scale = instruction_at(image, at_scale);
        if (scale.op != PPC_OP_RLWINM || scale.sh != 2u || scale.me != 29u)
            continue;
        PPCInst compare;
        u32 where, start = 0;
        if (writer_before(image, first, at_scale, PPC_OP_CMPLI, scale.rS, &compare, &where))
            found->count = (u32)compare.uimm + 1u;
        found->named = constant_before(image, first, load.at, base, &found->table, 0) ||
                       constant_in_frame(image, first, limit, load.at, base, &found->table);
        found->table += load.distance;
        if (found->relative && (origin != base || load.distance))
            found->named = found->named && constant_before(image, first, at, origin, &start, 0) && start == found->table;
        return true;
    }
    return false;
}

typedef enum {
    SWITCH_NONE,
    SWITCH_RECOVERED,
    SWITCH_UNNAMED, /* its table address is not known */
    SWITCH_OPEN,    /* its table is not what the code asks for */
} SwitchState;

/* The switches that recover_table leaves. Only relocations make them certain:
 * every entry is a word that the loader sets to an address in [first, limit),
 * or a distance to one. */
static SwitchState recover_switch(Image* image, u32 first, u32 limit, u32 bctr, bool probe, u32* count) {
    Switch found;
    u32 word, valid = 0;
    *count = 0;
    if (!image->relocated || !find_switch(image, first, limit, bctr, &found))
        return SWITCH_NONE;
    *count = found.count;
    if (!found.named)
        return found.relative ? SWITCH_OPEN : SWITCH_UNNAMED;
    if (!read_word(image, found.table, &word) || (probe && in_table(image, found.table)))
        return SWITCH_NONE;
    const u32 bound = found.count && found.count < MAX_TABLE_ENTRIES ? found.count : MAX_TABLE_ENTRIES;
    for (; valid < bound; ++valid) {
        const u32 at = found.table + valid * 4u;
        if (!read_word(image, at, &word) || (!found.count && valid && in_table(image, at)))
            break;
        const u32 target = found.relative ? found.table + word : named_word(image, at);
        if ((target & 3u) || target < first || target >= limit || (probe && target <= bctr))
            break;
    }
    /* An array of functions looks the same when it has no bound. */
    if (found.count ? valid != found.count : probe || valid < 2u)
        return valid ? SWITCH_OPEN : SWITCH_NONE;
    if (!add_table(image, found.table, valid, found.relative))
        return SWITCH_OPEN;
    for (u32 i = 0; i < valid && !probe; ++i) {
        read_word(image, found.table + i * 4u, &word);
        push(&image->work, found.relative ? found.table + word : named_word(image, found.table + i * 4u));
    }
    return SWITCH_RECOVERED;
}

static bool names_inside(const Image* image, u32 site, u32 start, u32 limit) {
    const u32 target = named_word(image, site);
    return target != NOWHERE && target > start && target < limit;
}

/* A run of relocated words that all name places in the body [start, end), up
 * to limit, is the table of a switch in it whose code did not show the table's
 * address. A lone word names a function. */
static bool infer_tables(Image* image, u32 start, u32 limit, u32 end) {
    bool found = false;
    for (size_t i = 0; i < image->pointer_count; ++i) {
        const u32 site = image->pointers[i].site;
        if (names_inside(image, site - 4u, start, limit) && !in_table(image, site - 4u))
            continue;
        u32 count = 0;
        bool reached = true;
        for (; count < MAX_TABLE_ENTRIES && names_inside(image, site + count * 4u, start, limit) &&
               !in_table(image, site + count * 4u); ++count)
            reached = reached && named_word(image, site + count * 4u) < end;
        for (size_t n = 0; n < image->unnamed.count && count >= 2u; n += 2u) {
            const u32 cases = image->unnamed.items[n + 1u];
            if (count < cases || (!reached && count != cases))
                continue;
            found |= add_table(image, site, count, false);
            for (u32 entry = 0; entry < count; ++entry)
                push(&image->work, named_word(image, site + entry * 4u));
            break;
        }
    }
    return found;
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
            if (constant_before(image, first, at, in.rA, &part, 0))
                reg = in.rB;
            else if (constant_before(image, first, at, in.rB, &part, 0))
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

/* --- extents ---------------------------------------------------------- */

/* Walks the function at start up to limit; returns its size (0 if its first
 * instruction is not code) and how many words at its end are unreached.
 * Tail-branch targets outside it become boundary candidates. */
static u32 walk(Image* image, u32 start, u32 limit, u32 mark, bool* changed, u8* unreached) {
    image->work.count = 0;
    image->unnamed.count = 0;
    *unreached = 0;
    if (!push(&image->work, start))
        return 0;
    u32 end = start;
    bool open = false;
    while (image->work.count || image->unnamed.count) {
        if (!image->work.count) {
            if (!infer_tables(image, start, limit, end)) {
                /* Without a bound it may as well call one of several functions. */
                for (size_t i = 0; i < image->unnamed.count; i += 2u)
                    if (image->unnamed.items[i + 1u])
                        push(&image->open_switches, image->unnamed.items[i]);
                open = true;
            }
            image->unnamed.count = 0;
            continue;
        }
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
            } else if ((entry_shape(image, in.branch_target) || restore_entry(image, in.branch_target)) &&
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
            else {
                const Table* branches = branch_table_containing(image, a + 4u);
                for (u32 i = 0; branches && i < branches->count; ++i)
                    push(&image->work, branches->address + i * 4u);
                u32 cases = 0;
                switch (branches || recover_table(image, start, limit, a, false) ? SWITCH_RECOVERED :
                        recover_switch(image, start, limit, a, false, &cases)) {
                case SWITCH_UNNAMED:
                    if (push(&image->unnamed, a) && !push(&image->unnamed, cases))
                        --image->unnamed.count;
                    break;
                case SWITCH_OPEN:
                    push(&image->open_switches, a);
                    open = true;
                    break;
                default:
                    break;
                }
            }
            break;
        case PPC_OP_RFI:
            break;
        default:
            push(&image->work, a + 4u);
            break;
        }
    }
    if (open && push(&image->open, start) && !push(&image->open, end))
        --image->open.count;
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
                u32 cases = 0;
                const SwitchState found = recover_table(image, first, limit, a, true) ? SWITCH_RECOVERED :
                                          recover_switch(image, first, limit, a, true, &cases);
                /* Without a bound and a table address it is a call through an
                 * array of function pointers. */
                if ((found == SWITCH_OPEN || (found == SWITCH_UNNAMED && cases)) && push(&image->open, first) &&
                    !push(&image->open, limit))
                    --image->open.count;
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

/* Whether the target may be a case of a switch whose table was not found: it
 * lies in code with such a switch, and is the word behind the bctr or stands
 * in the data next to another address in that code. */
static bool may_be_case(const Image* image, const DrDiscoveryPointer* p) {
    for (size_t i = 0; i < image->open.count; i += 2u) {
        const u32 start = image->open.items[i], size = image->open.items[i + 1u] - start;
        u32 raw;
        if (p->target - start >= size)
            continue;
        if (find_range(image->data, image->data_count, p->site)
                ? named_word(image, p->site - 4u) - start < size || named_word(image, p->site + 4u) - start < size
                : read_word(image, p->target - 4u, &raw) && raw == 0x4E800420u)
            return true;
    }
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
            !may_be_case(image, p) && add_boundary(image, p->target, ORIGIN_POINTER))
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

/* Whether control passes from the last instruction of a function to the next
 * word, `b $+4` excepted. */
static bool runs_on(const Image* image, u32 address) {
    const PPCInst in = instruction_at(image, address);
    switch (in.op) {
    case PPC_OP_B:
        return in.lk;
    case PPC_OP_BC: case PPC_OP_BCLR: case PPC_OP_BCCTR:
        return in.lk || (in.bo & 0x14u) != 0x14u;
    default:
        return in.op != PPC_OP_RFI;
    }
}

/* What the walk of the last pass left behind. */
static bool take_notes(Image* image, DrDiscoveryNotes* notes) {
    U32List into = {0};
    for (size_t t = 0; t < image->text_count; ++t) {
        const Range* r = &image->text[t];
        for (u32 a = r->address; a < r->address + r->size; a += 4u) {
            const u32 index = text_index(image, a), size = image->extent[index], next = a + size;
            if (size && next < r->address + r->size && image->extent[index + size / 4u] &&
                image->stamp[index + size / 4u - 1u] >= image->first_stamp && runs_on(image, next - 4u) &&
                !push(&into, next - 4u)) {
                free(into.items);
                return false;
            }
        }
    }
    *notes = (DrDiscoveryNotes){image->open_switches.items, image->open_switches.count, into.items, into.count};
    image->open_switches = (U32List){0};
    return true;
}

void dr_discovery_notes_free(DrDiscoveryNotes* notes) {
    free(notes->open_switches);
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
    image.pointers = malloc((input->pointer_count + 1u) * sizeof(*image.pointers));
    u8* covered = calloc(image.text_words, 1);
    if (image.pointers && input->pointer_count) {
        image.pointer_count = input->pointer_count;
        memcpy(image.pointers, input->pointers, input->pointer_count * sizeof(*image.pointers));
        qsort(image.pointers, image.pointer_count, sizeof(*image.pointers), pointer_order);
    }
    bool ok = image.origin && image.stamp && image.extent && image.tail && image.pointers && covered &&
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

    /* Strong boundaries settle first, so a data word that points into a
     * switch case cannot cut the function before its table is recovered.
     * Gap starts are then admitted only outside known bodies, pointer starts
     * inside one only as seed_pointers says. */
    bool settled = false, weak = false;
    for (int pass = 0; pass < MAX_PASSES && !settled; ++pass) {
        bool tails = false;
        image.table_count = 0;
        image.open.count = image.open_switches.count = 0;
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
    free(image.unnamed.items);
    free(image.open.items);
    free(image.open_switches.items);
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
