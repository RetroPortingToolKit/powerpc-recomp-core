/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_TEST_RPX_FIXTURE_H
#define DOLRECOMP_TEST_RPX_FIXTURE_H

/* A synthetic relocatable Espresso module. No instruction, name or datum
 * comes from a real one. Shared by the container test, the generator run and
 * the program that executes the generated functions. */
#include "common/types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FX_TEXT 0x02000000u
#define FX_CASES 0x02001000u
#define FX_RODATA 0x10000000u
#define FX_DATA 0x10004000u
#define FX_THUNK_GAP 8u /* the import thunk lies behind the text, unbacked */

enum { FX_MAX_WORDS = 4096, FX_MAX_CASES = 800, FX_MAX_RELOCS = 1000 };

/* Instruction forms. */
#define FX_D(op, d, a, i) ((u32)(op) << 26 | (u32)(d) << 21 | (u32)(a) << 16 | ((u32)(i) & 0xffffu))
#define FX_X(op, d, a, b, xo, rc) ((u32)(op) << 26 | (u32)(d) << 21 | (u32)(a) << 16 | (u32)(b) << 11 | (u32)(xo) << 1 | (u32)(rc))
#define FX_A(op, d, a, b, c, xo) (FX_X(op, d, a, b, xo, 0) | (u32)(c) << 6)
#define FX_SPR(d, spr, xo) FX_X(31, d, (spr) & 31, (spr) >> 5, xo, 0)
#define FX_MFSPR(d, spr) FX_SPR(d, spr, 339)
#define FX_MTSPR(spr, s) FX_SPR(s, spr, 467)
#define FX_BL(from, to) (0x48000001u | (((u32)(to) - (u32)(from)) & 0x03fffffcu))
#define FX_B(from, to) (0x48000000u | (((u32)(to) - (u32)(from)) & 0x03fffffcu))
#define FX_BC(bo, bi, from, to) ((16u << 26) | (u32)(bo) << 21 | (u32)(bi) << 16 | (((u32)(to) - (u32)(from)) & 0xfffcu))
#define FX_LI(d, i) FX_D(14, d, 0, i)
#define FX_BLR 0x4e800020u
#define FX_BCTR 0x4e800420u
#define FX_BCTRL 0x4e800421u
#define FX_HA(v) (((u32)(v) + 0x8000u) >> 16)
#define FX_LO(v) ((u32)(v) & 0xffffu)

enum { FX_SYM_TEXT = 1, FX_SYM_RODATA, FX_SYM_DATA, FX_SYM_ADD, FX_SYM_VALUE, FX_SYM_ABSENT, FX_SYM_OPTIONAL, FX_SYM_COUNT };
enum { FX_SEC_NAMES = 1, FX_SEC_TEXT, FX_SEC_RODATA, FX_SEC_DATA, FX_SEC_BSS, FX_SEC_FEXPORTS, FX_SEC_DEXPORTS,
       FX_SEC_FIMPORT, FX_SEC_DIMPORT, FX_SEC_SYMTAB, FX_SEC_STRTAB, FX_SEC_RELA_TEXT, FX_SEC_RELA_RODATA,
       FX_SEC_RELA_FEXPORTS, FX_SEC_COUNT };

typedef struct { u32 address, symbol, kind; s32 addend; } FxReloc;
typedef struct {
    u32 main, leaf, branch_switch, carry_switch, table_switch, loop, indirect, atomic, spr, call_import, tail_import, trap, clear,
        fallthrough, optional, poll, restore, restore_tail, thunk;
    u32 other, stale_call, stale_tail, stale_field, stale_switch, stale_table, loaded_word;
    u32 save_gpr, rest_gpr, save_fpr, rest_fpr, spill, spill_tail, spill_if;
    u32 merge, merge_into, merge_call; /* the last two enter the first one inside */
    u32 counted, counted_head, counted_middle, enter_counted;
    u32 call_table, called; /* a tail call through an array of the three functions at `called` */
    u32 rejoin, rejoin_case, sum;
    u32 distance; /* three halves relative to themselves, in .rodata */
    u32 case_table;
    u32 words[FX_MAX_WORDS];
    u32 word_count;
    u32 cases[FX_MAX_CASES];
    u32 case_count;
    FxReloc text_relocs[64], data_relocs[FX_MAX_RELOCS];
    u32 text_reloc_count, data_reloc_count;
    u32 rodata[FX_MAX_CASES + 8];
    u32 rodata_count;
    u8* file;
    size_t file_size;
} Fx;

static inline void fx_put(Fx* f, u32 word) { f->words[f->word_count++] = word; }
static inline u32 fx_pc(const Fx* f) { return FX_TEXT + f->word_count * 4u; }

/* A half-word field at the current instruction. */
static inline void fx_field(Fx* f, u32 word, u32 symbol, u32 kind, u32 offset) {
    f->text_relocs[f->text_reloc_count++] = (FxReloc){fx_pc(f) + 2u, symbol, kind, (s32)offset};
    fx_put(f, word);
}
static inline void fx_import(Fx* f, u32 word) {
    f->text_relocs[f->text_reloc_count++] = (FxReloc){fx_pc(f), FX_SYM_ADD, 10, 0};
    fx_put(f, word);
}

/* A branch whose relocation says where it goes. */
static inline void fx_branch(Fx* f, u32 word, u32 target) {
    f->text_relocs[f->text_reloc_count++] = (FxReloc){fx_pc(f), FX_SYM_TEXT, 10, (s32)(target - FX_TEXT)};
    fx_put(f, word);
}
/* A function behind a word that is no code. */
static inline u32 fx_start(Fx* f) {
    fx_put(f, 0);
    return fx_pc(f);
}

/* Every form in which a target is also a source, for each instruction that
 * writes CA, OV or CR0. The sources are r4 and r5. */
static inline u32 fx_integer_cases(u32* c) {
    static const u8 forms[][3] = {{3, 4, 5}, {4, 4, 5}, {5, 4, 5}, {4, 4, 4}};
    static const u16 two[] = {266, 10, 138, 40, 8, 136, 235, 491, 459}, one[] = {202, 234, 200, 232, 104}, high[] = {75, 11};
    static const u16 logic[] = {28, 60, 444, 412, 316, 476, 124, 284, 24, 536, 792}, extend[] = {26, 954, 922};
    static const u8 shifts[] = {0, 1, 28, 30, 31};
    u32 n = 0;
    for (unsigned variant = 0; variant < 4; ++variant) {
        const u32 oe = (variant & 2u) << 8, rc = variant & 1u;
        for (unsigned f = 0; f < 4; ++f) {
            const u8* r = forms[f];
            for (unsigned i = 0; i < 9; ++i)
                c[n++] = FX_X(31, r[0], r[1], r[2], two[i] | oe, rc);
            for (unsigned i = 0; i < 5 && f < 2; ++i)
                c[n++] = FX_X(31, r[0], r[1], 0, one[i] | oe, rc);
            if (oe)
                continue;
            for (unsigned i = 0; i < 2; ++i)
                c[n++] = FX_X(31, r[0], r[1], r[2], high[i], rc);
            for (unsigned i = 0; i < 11; ++i)
                c[n++] = FX_X(31, r[1], r[0], r[2], logic[i], rc);
            for (unsigned i = 0; i < 3 && f < 2; ++i)
                c[n++] = FX_X(31, r[1], r[0], 0, extend[i], rc);
            for (unsigned i = 0; i < 5 && f < 2; ++i)
                c[n++] = FX_X(31, r[1], r[0], shifts[i], 824, rc);
        }
    }
    return n;
}

static inline void fx_cases(Fx* f) {
    u32* c = f->cases;
    u32 n = 0;
    static const u8 immediate[] = {14, 15, 12, 13, 8, 7, 24, 25, 26, 27, 28, 29};
    for (unsigned i = 0; i < sizeof(immediate); ++i) {
        c[n++] = FX_D(immediate[i], 3, 4, 0x9234);
        c[n++] = FX_D(immediate[i], 4, 4, 0x0123);
    }
    c[n++] = FX_D(10, 2 << 2, 4, 0x8000);
    c[n++] = FX_D(11, 3 << 2, 4, 0x8000);
    c[n++] = FX_X(31, 4 << 2, 4, 5, 0, 0);
    c[n++] = FX_X(31, 5 << 2, 4, 5, 32, 0);
    static const u16 overflow[] = {266, 10, 138, 202, 234, 40, 8, 136, 200, 232, 104, 235, 491, 459};
    for (unsigned i = 0; i < sizeof(overflow) / sizeof(*overflow); ++i) {
        const u16 xo = overflow[i];
        const unsigned b = xo == 202 || xo == 234 || xo == 200 || xo == 232 || xo == 104 ? 0 : 5;
        c[n++] = FX_X(31, 3, 4, b, xo, 0);
        c[n++] = FX_X(31, 4, 4, b, xo, 1);
        c[n++] = FX_X(31, 3, 4, b, xo + 512, 1);
    }
    c[n++] = FX_X(31, 3, 4, 5, 75, 0);
    c[n++] = FX_X(31, 3, 4, 5, 75, 1);
    c[n++] = FX_X(31, 3, 4, 5, 11, 0);
    c[n++] = FX_X(31, 3, 4, 5, 11, 1);
    static const u16 logic[] = {28, 60, 444, 412, 316, 476, 124, 284, 26, 954, 922, 24, 536, 792, 824};
    for (unsigned i = 0; i < sizeof(logic) / sizeof(*logic); ++i) {
        const unsigned b = logic[i] == 26 || logic[i] == 954 || logic[i] == 922 ? 0 : 5;
        c[n++] = FX_X(31, 4, 3, b, logic[i], 0);
        c[n++] = FX_X(31, 4, 4, b, logic[i], 1);
    }
    c[n++] = FX_X(31, 4, 3, 0, 824, 0);
    c[n++] = FX_X(31, 4, 3, 31, 824, 1);
    for (u32 op = 20; op <= 23; ++op) {
        if (op == 22)
            continue;
        c[n++] = FX_X(op, 4, 3, 5, 0, 0) | 4u << 6 | 27u << 1;
        c[n++] = FX_X(op, 4, 3, 5, 0, 1) | 28u << 6 | 3u << 1;
        c[n++] = FX_X(op, 4, 4, 0, 0, 0) | 0u << 6 | 31u << 1;
    }
    static const u16 condition[] = {257, 129, 289, 225, 33, 449, 417, 193};
    for (unsigned i = 0; i < sizeof(condition) / sizeof(*condition); ++i)
        c[n++] = FX_X(19, 6, 9, 30, condition[i], 0);
    c[n++] = FX_X(19, 2 << 2, 6 << 2, 0, 0, 0);     /* mcrf */
    c[n++] = FX_X(31, 3, 0, 0, 19, 0);              /* mfcr */
    c[n++] = FX_X(31, 4, 0xa, 0xa << 1, 144, 0);    /* mtcrf */
    c[n++] = FX_X(31, 3 << 2, 0, 0, 512, 0);        /* mcrxr */
    static const u16 special[] = {1, 8, 9};
    for (unsigned i = 0; i < 3; ++i) {
        c[n++] = FX_MFSPR(3, special[i]);
        if (special[i] != 8)
            c[n++] = FX_MTSPR(special[i], 4);
    }
    /* r10 is a pointer, r11 an index. */
    for (u32 op = 32; op <= 47; ++op)
        c[n++] = FX_D(op, op >= 46 ? 25 : 3, 10, op & 1 ? 0xfff8 : 0x10);
    static const u16 indexed[] = {23, 55, 87, 119, 279, 311, 343, 375, 151, 183, 215, 247, 407, 439,
                                  534, 790, 662, 918, 20, 1014};
    for (unsigned i = 0; i < sizeof(indexed) / sizeof(*indexed); ++i)
        c[n++] = FX_X(31, indexed[i] == 1014 ? 0 : 3, 10, 11, indexed[i], 0);
    c[n++] = FX_X(31, 4, 10, 11, 150, 1);           /* stwcx. */
    for (u32 op = 48; op <= 55; ++op)
        c[n++] = FX_D(op, 1, 10, op & 1 ? 0xfff8 : 0x10);
    static const u16 floating[] = {535, 567, 599, 631, 663, 695, 727, 759, 983};
    for (unsigned i = 0; i < sizeof(floating) / sizeof(*floating); ++i)
        c[n++] = FX_X(31, 1, 10, 11, floating[i], 0);
    for (u32 gqr = 0; gqr < 6; ++gqr)
        for (u32 one = 0; one < 2; ++one) {
            c[n++] = FX_D(56, 1, 10, one << 15 | gqr << 12 | 8u);
            c[n++] = FX_D(60, 2, 10, one << 15 | gqr << 12 | 16u);
        }
    c[n++] = FX_D(57, 1, 10, 4u << 12 | 0xff8u);
    c[n++] = FX_D(61, 2, 10, 5u << 12 | 0x008u);
    c[n++] = FX_X(4, 1, 10, 11, 6, 0) | 4u << 7;
    c[n++] = FX_X(4, 1, 10, 11, 7, 0) | 5u << 7;
    c[n++] = FX_X(4, 1, 10, 11, 38, 0) | 2u << 7;
    c[n++] = FX_X(4, 1, 10, 11, 39, 0) | 3u << 7;
    /* f1 = op(f2,f3,f4), then with the target among the sources. */
    static const struct { u8 op, xo, b, c; } arithmetic[] = {
        {59, 18, 1, 0}, {59, 20, 1, 0}, {59, 21, 1, 0}, {59, 24, 2, 0}, {59, 25, 0, 1}, {59, 28, 1, 1}, {59, 29, 1, 1},
        {59, 30, 1, 1}, {59, 31, 1, 1}, {63, 18, 1, 0}, {63, 20, 1, 0}, {63, 21, 1, 0}, {63, 23, 1, 1}, {63, 25, 0, 1},
        {63, 26, 2, 0}, {63, 28, 1, 1}, {63, 29, 1, 1}, {63, 30, 1, 1}, {63, 31, 1, 1}, {4, 10, 1, 1}, {4, 11, 1, 1},
        {4, 12, 0, 1}, {4, 13, 0, 1}, {4, 14, 1, 1}, {4, 15, 1, 1}, {4, 18, 1, 0}, {4, 20, 1, 0}, {4, 21, 1, 0},
        {4, 23, 1, 1}, {4, 24, 2, 0}, {4, 25, 0, 1}, {4, 26, 2, 0}, {4, 28, 1, 1}, {4, 29, 1, 1}, {4, 30, 1, 1}, {4, 31, 1, 1},
    };
    for (unsigned i = 0; i < sizeof(arithmetic) / sizeof(*arithmetic); ++i) {
        const unsigned a = arithmetic[i].b == 2 ? 0 : 2, b = arithmetic[i].b ? 3 : 0, k = arithmetic[i].c ? 4 : 0;
        c[n++] = FX_A(arithmetic[i].op, 1, a, b, k, arithmetic[i].xo);
        c[n++] = FX_A(arithmetic[i].op, k ? 4 : 3, a, b, k, arithmetic[i].xo);
    }
    static const struct { u8 op; u16 xo; } unary[] = {{63, 12}, {63, 14}, {63, 15}, {63, 40}, {63, 72}, {63, 136}, {63, 264},
                                                      {4, 40}, {4, 72}, {4, 136}, {4, 264}};
    for (unsigned i = 0; i < sizeof(unary) / sizeof(*unary); ++i)
        c[n++] = FX_X(unary[i].op, 1, 0, 3, unary[i].xo, 0);
    static const u16 merge[] = {528, 560, 592, 624};
    for (unsigned i = 0; i < 4; ++i) {
        c[n++] = FX_X(4, 1, 2, 3, merge[i], 0);
        c[n++] = FX_X(4, 2, 2, 2, merge[i], 0);
    }
    static const struct { u8 op, xo; } compare[] = {{63, 0}, {63, 32}, {4, 0}, {4, 32}, {4, 64}, {4, 96}};
    for (unsigned i = 0; i < sizeof(compare) / sizeof(*compare); ++i)
        c[n++] = FX_X(compare[i].op, (i + 1) << 2, 2, 3, compare[i].xo, 0);
    c[n++] = FX_X(63, 1, 0, 0, 583, 0);             /* mffs */
    static const u8 fields[] = {0, 3, 5, 7};
    for (unsigned i = 0; i < sizeof(fields); ++i)
        c[n++] = FX_X(63, (i + 1) << 2, fields[i] << 2, 0, 64, 0); /* mcrfs */
    c[n++] = FX_X(63, 0, 0, 3, 711, 0) | 1u << 17;  /* mtfsf field 7 */
    c[n++] = FX_X(63, 30, 0, 0, 38, 0);             /* mtfsb1 */
    c[n++] = FX_X(63, 31, 0, 0, 70, 0);             /* mtfsb0 */
    c[n++] = FX_X(63, 7 << 2, 0, 5 << 1, 134, 0);   /* mtfsfi */
    /* lswi and stswi, with whole and partial last registers and with a wrap
     * from r31 to r0. */
    static const u8 lengths[] = {1, 2, 3, 4, 7, 8, 14, 31, 0};
    for (unsigned i = 0; i < sizeof(lengths); ++i) {
        c[n++] = FX_X(31, 20, 10, lengths[i], 597, 0);
        c[n++] = FX_X(31, 20, 10, lengths[i], 725, 0);
    }
    c[n++] = FX_X(31, 28, 10, 19, 597, 0);
    c[n++] = FX_X(31, 28, 10, 19, 725, 0);
    n += fx_integer_cases(c + n);
    if (n > FX_MAX_CASES)
        abort();
    f->case_count = n;
}

/* --- container -------------------------------------------------------- */

typedef struct { u8* bytes; size_t size, capacity; } FxBuffer;
static inline void fx_bytes(FxBuffer* b, const void* bytes, size_t size) {
    if (b->size + size > b->capacity) {
        b->capacity = (b->size + size) * 2u;
        b->bytes = realloc(b->bytes, b->capacity);
        if (!b->bytes)
            abort();
    }
    if (size)
        memcpy(b->bytes + b->size, bytes, size);
    b->size += size;
}
static inline void fx_be32(FxBuffer* b, u32 value) { u8 raw[4]; write_be32(raw, value); fx_bytes(b, raw, 4); }
static inline void fx_be16(FxBuffer* b, u16 value) { u8 raw[2]; write_be16(raw, value); fx_bytes(b, raw, 2); }
static inline u32 fx_name(FxBuffer* b, const char* name) {
    const u32 at = (u32)b->size;
    fx_bytes(b, name, strlen(name) + 1u);
    return at;
}
static inline void fx_relocs(FxBuffer* b, const FxReloc* relocs, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        fx_be32(b, relocs[i].address);
        fx_be32(b, relocs[i].symbol << 8 | relocs[i].kind);
        fx_be32(b, (u32)relocs[i].addend);
    }
}
/* File offset of a field of a section header. */
static inline size_t fx_header(unsigned section, unsigned field) { return 52u + section * 40u + field * 4u; }

/* Both forms of a switch whose table of branches lies behind the bctr. */
static void fx_branch_switch(Fx* f, bool carry) {
    const u32 table = fx_pc(f) + (carry ? 8u : 7u) * 4u, cases = table + 3u * 4u;
    *(carry ? &f->carry_switch : &f->branch_switch) = fx_pc(f);
    fx_put(f, FX_D(10, 0, 3, 2));
    fx_put(f, FX_BC(12, 1, fx_pc(f), cases + 6u * 4u));
    if (carry)
        fx_field(f, FX_D(15, 0, 0, FX_HA(table)), FX_SYM_TEXT, 6, table - FX_TEXT);
    fx_put(f, FX_X(21, 3, 12, 2, 0, 0) | 29u << 1); /* slwi r12,r3,2 */
    if (carry) {
        fx_field(f, FX_D(12, 0, 0, FX_LO(table)), FX_SYM_TEXT, 4, table - FX_TEXT);
        fx_put(f, FX_X(31, 0, 12, 0, 266, 0));
    } else {
        fx_field(f, FX_D(15, 12, 12, FX_HA(table)), FX_SYM_TEXT, 6, table - FX_TEXT);
        fx_field(f, FX_D(14, 12, 12, FX_LO(table)), FX_SYM_TEXT, 4, table - FX_TEXT);
    }
    fx_put(f, FX_MTSPR(9, carry ? 0 : 12));
    fx_put(f, FX_BCTR);
    for (u32 i = 0; i < 3; ++i)
        fx_put(f, FX_B(fx_pc(f), cases + i * 8u));
    for (u32 i = 0; i < 4; ++i) {
        fx_put(f, FX_LI(3, 10u + 10u * i));
        fx_put(f, FX_BLR);
    }
}

/* A switch over a table of addresses in read-only data, whose cases go on at a
 * common end. The words of a stale table all name the default case; its
 * relocations name the right ones. */
static void fx_table_switch(Fx* f, bool stale) {
    const u32 table = FX_RODATA + f->rodata_count * 4u, blocks = fx_pc(f) + 8u * 4u;
    fx_put(f, FX_D(10, 0, 3, 2));
    fx_put(f, FX_BC(12, 1, fx_pc(f), blocks + 6u * 4u));
    fx_field(f, FX_D(15, 4, 0, FX_HA(table)), FX_SYM_RODATA, 6, table - FX_RODATA);
    fx_put(f, FX_X(21, 3, 0, 2, 0, 0) | 29u << 1);
    fx_field(f, FX_D(14, 4, 4, FX_LO(table)), FX_SYM_RODATA, 4, table - FX_RODATA);
    fx_put(f, FX_X(31, 4, 4, 0, 23, 0));
    fx_put(f, FX_MTSPR(9, 4));
    fx_put(f, FX_BCTR);
    for (u32 i = 0; i < 4; ++i) {
        if (i < 3) {
            f->data_relocs[f->data_reloc_count++] = (FxReloc){table + 4u * i, FX_SYM_TEXT, 1, (s32)(fx_pc(f) - FX_TEXT)};
            f->rodata[f->rodata_count++] = stale ? blocks + 6u * 4u : fx_pc(f);
        }
        fx_put(f, FX_LI(3, 11u + 10u * i));
        fx_put(f, i < 3 ? FX_B(fx_pc(f), blocks + 7u * 4u) : FX_BLR);
    }
}

/* The same instructions as a call through an array of functions, each of which
 * is complete and named by nothing else. */
static void fx_call_table(Fx* f) {
    const u32 table = FX_RODATA + f->rodata_count * 4u, otherwise = fx_pc(f) + 8u * 4u;
    fx_put(f, FX_D(10, 0, 3, 2));
    fx_put(f, FX_BC(12, 1, fx_pc(f), otherwise));
    fx_field(f, FX_D(15, 4, 0, FX_HA(table)), FX_SYM_RODATA, 6, table - FX_RODATA);
    fx_put(f, FX_X(21, 3, 0, 2, 0, 0) | 29u << 1);
    fx_field(f, FX_D(14, 4, 4, FX_LO(table)), FX_SYM_RODATA, 4, table - FX_RODATA);
    fx_put(f, FX_X(31, 4, 4, 0, 23, 0));
    fx_put(f, FX_MTSPR(9, 4));
    fx_put(f, FX_BCTR);
    fx_put(f, FX_LI(3, 42));
    fx_put(f, FX_BLR);
    f->called = fx_pc(f);
    for (u32 i = 0; i < 3; ++i) {
        f->data_relocs[f->data_reloc_count++] = (FxReloc){table + 4u * i, FX_SYM_TEXT, 1, (s32)(fx_pc(f) - FX_TEXT)};
        f->rodata[f->rodata_count++] = fx_pc(f);
        fx_put(f, FX_LI(3, 12u + 10u * i));
        fx_put(f, FX_BLR);
    }
}

/* CodeWarrior's register save and restore helpers: a run of stores or loads of
 * r14-r31 or f14-f31 below r11 that is entered at the first register needed. */
static inline u32 fx_helpers(Fx* f, u32 opcode, u32 stride) {
    const u32 start = fx_start(f);
    for (u32 n = 14; n < 32; ++n)
        fx_put(f, FX_D(opcode, n, 11, 0u - (32u - n) * stride));
    fx_put(f, FX_BLR);
    return start;
}
/* The entry of a run for register n. */
static inline u32 fx_helper(u32 run, u32 n) { return run + (n - 14u) * 4u; }

static inline void fx_code(Fx* f) {
    /* Addresses of the later pieces first: the sizes below are fixed. */
    f->leaf = FX_TEXT + 0x80u;
    f->thunk = 0; /* set by fx_build once the text size is known */
    f->main = fx_pc(f);
    fx_put(f, FX_MFSPR(0, 8));
    fx_put(f, FX_D(37, 1, 1, 0xfff0));                                  /* stwu r1,-16(r1) */
    fx_put(f, FX_D(36, 0, 1, 20));
    fx_put(f, FX_BL(fx_pc(f), f->leaf));
    fx_field(f, FX_D(15, 4, 0, FX_HA(FX_DATA)), FX_SYM_DATA, 6, 0);
    fx_field(f, FX_D(33, 5, 4, FX_LO(FX_DATA)), FX_SYM_DATA, 4, 0);     /* lwzu */
    fx_import(f, 0x48000001u);                                          /* patched to the thunk */
    fx_field(f, FX_D(15, 6, 0, 0), FX_SYM_VALUE, 6, 0);
    fx_field(f, FX_D(32, 7, 6, 0), FX_SYM_VALUE, 4, 0);
    fx_field(f, FX_D(15, 8, 0, FX_HA(FX_RODATA)), FX_SYM_RODATA, 5, 0);
    fx_field(f, FX_D(24, 8, 8, FX_LO(FX_RODATA)), FX_SYM_RODATA, 4, 0); /* ori */
    fx_put(f, FX_D(32, 0, 1, 20));
    fx_put(f, FX_MTSPR(8, 0));
    fx_put(f, FX_D(14, 1, 1, 16));
    fx_put(f, FX_BLR);
    while (fx_pc(f) < f->leaf)
        fx_put(f, 0);
    fx_put(f, FX_D(14, 3, 3, 5));
    fx_put(f, FX_BLR);
    fx_branch_switch(f, false);
    fx_branch_switch(f, true);
    f->table_switch = fx_pc(f);
    fx_table_switch(f, false);
    f->loop = fx_pc(f);
    fx_put(f, FX_LI(3, 0));
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_X(31, 0, 3, 4, 0, 0));
    fx_put(f, FX_BC(12, 0, fx_pc(f), fx_pc(f) - 8u));
    fx_put(f, FX_BLR);
    f->indirect = fx_pc(f);
    fx_put(f, FX_MFSPR(30, 8));
    fx_put(f, FX_MTSPR(9, 12));
    fx_put(f, FX_BCTRL);
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_MTSPR(8, 30));
    fx_put(f, FX_BLR);
    f->atomic = fx_pc(f);
    fx_put(f, FX_X(31, 3, 0, 4, 20, 0));
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_X(31, 3, 0, 4, 150, 1));
    fx_put(f, FX_BC(4, 2, fx_pc(f), fx_pc(f) - 12u));
    fx_put(f, FX_BLR);
    f->spr = fx_pc(f);
    fx_put(f, FX_MFSPR(3, 1007));
    fx_put(f, FX_MTSPR(897, 5));
    fx_put(f, FX_MFSPR(6, 897));
    fx_put(f, FX_MTSPR(905, 5));
    fx_put(f, FX_MFSPR(4, 905));
    fx_put(f, FX_MFSPR(7, 1011));
    fx_put(f, FX_BLR);
    f->call_import = fx_pc(f);
    fx_put(f, FX_MFSPR(30, 8));
    fx_import(f, 0x48000001u);
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_MTSPR(8, 30));
    fx_put(f, FX_BLR);
    f->tail_import = fx_pc(f);
    fx_import(f, 0x48000000u);
    f->trap = fx_pc(f);
    fx_put(f, FX_LI(5, 1));
    fx_put(f, FX_X(31, 0, 0, 0, 4, 0));                                 /* tw 0: never traps */
    fx_put(f, FX_D(14, 5, 5, 6));
    fx_put(f, FX_BLR);
    f->clear = fx_pc(f);
    fx_put(f, FX_X(31, 0, 0, 4, 1014, 0));
    fx_put(f, FX_BLR);
    f->fallthrough = fx_pc(f);
    fx_put(f, FX_BL(fx_pc(f), f->leaf));                                /* clobbers lr */
    fx_put(f, FX_BLR);
    /* A weak function that nothing defines: a branch the loader sets. The
     * linker may leave an address in the field; the loaded value is zero. */
    f->optional = fx_pc(f);
    fx_field(f, FX_D(15, 4, 0, 0xc000), FX_SYM_OPTIONAL, 6, 0);
    fx_field(f, FX_D(14, 4, 4, 0), FX_SYM_OPTIONAL, 4, 0);
    f->text_relocs[f->text_reloc_count++] = (FxReloc){fx_pc(f), FX_SYM_OPTIONAL, 10, 0};
    fx_put(f, 0x48000001u);
    fx_put(f, FX_BLR);
    /* Waits for a word that something else writes. */
    f->poll = fx_pc(f);
    fx_put(f, FX_D(32, 3, 4, 0));
    fx_put(f, FX_D(11, 0, 3, 0));
    fx_put(f, FX_BC(12, 2, fx_pc(f), f->poll));
    fx_put(f, FX_BLR);
    /* A shared run that restores r29-r31, lr and r1 through r11, and a function
     * that leaves through its second entry. */
    fx_put(f, 0);
    f->restore = fx_pc(f);
    fx_put(f, FX_D(32, 29, 11, 0xfff4));
    fx_put(f, FX_D(32, 30, 11, 0xfff8));
    fx_put(f, FX_D(32, 0, 11, 4));
    fx_put(f, FX_D(32, 31, 11, 0xfffc));
    fx_put(f, FX_MTSPR(8, 0));
    fx_put(f, FX_X(31, 11, 1, 11, 444, 0));                             /* mr r1,r11 */
    fx_put(f, FX_BLR);
    f->restore_tail = fx_pc(f);
    fx_put(f, FX_MFSPR(0, 8));
    fx_put(f, FX_D(14, 11, 1, 0));
    fx_put(f, FX_D(36, 0, 11, 4));
    fx_put(f, FX_D(36, 30, 11, 0xfff8));
    fx_put(f, FX_D(36, 31, 11, 0xfffc));
    fx_put(f, FX_LI(30, 1));
    fx_put(f, FX_LI(31, 2));
    fx_put(f, FX_B(fx_pc(f), f->restore + 4u));
    /* Fields that disagree with their relocations. With explicit addends the
     * value is S+A or S+A-P alone; the old content of the field is no input. */
    f->other = fx_start(f);
    fx_put(f, FX_D(14, 3, 3, 50));
    fx_put(f, FX_BLR);
    f->stale_call = fx_start(f);
    fx_put(f, FX_MFSPR(30, 8));
    fx_branch(f, FX_BL(fx_pc(f), f->leaf), f->other);
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_MTSPR(8, 30));
    fx_put(f, FX_BLR);
    f->stale_tail = fx_start(f);
    fx_branch(f, FX_B(fx_pc(f), f->leaf), f->other);
    f->stale_field = fx_start(f);
    fx_field(f, FX_D(15, 4, 0, 0x7777), FX_SYM_DATA, 6, 0x9234);
    fx_field(f, FX_D(14, 4, 4, 0x1111), FX_SYM_DATA, 4, 0x9234);
    fx_field(f, FX_D(15, 5, 0, 0x7777), FX_SYM_DATA, 5, 0x9234);
    fx_field(f, FX_D(24, 5, 5, 0x1111), FX_SYM_DATA, 4, 0x9234);
    fx_put(f, FX_BLR);
    f->stale_switch = fx_start(f);
    f->stale_table = FX_RODATA + f->rodata_count * 4u;
    fx_table_switch(f, true);
    /* An address in the place of an instruction: addi r3,r3,1 as linked. */
    f->loaded_word = fx_start(f);
    fx_put(f, FX_D(24, 0, 0, 0));
    f->text_relocs[f->text_reloc_count++] = (FxReloc){fx_pc(f), FX_SYM_TEXT, 1, (s32)(0x38630001u - FX_TEXT)};
    fx_put(f, 0x38630001u);
    fx_put(f, FX_BLR);
    f->save_gpr = fx_helpers(f, 36, 4);
    f->rest_gpr = fx_helpers(f, 32, 4);
    f->save_fpr = fx_helpers(f, 54, 8);
    f->rest_fpr = fx_helpers(f, 50, 8);
    /* Keeps r29-r31 and f30-f31 over a call of an import. */
    f->spill = fx_start(f);
    fx_put(f, FX_MFSPR(0, 8));
    fx_put(f, FX_D(14, 11, 1, 0));
    fx_put(f, FX_D(36, 0, 11, 4));
    fx_put(f, FX_BL(fx_pc(f), fx_helper(f->save_gpr, 29)));
    fx_put(f, FX_D(14, 11, 1, 0u - 32u));
    fx_put(f, FX_BL(fx_pc(f), fx_helper(f->save_fpr, 30)));
    fx_put(f, FX_LI(29, 1));
    fx_put(f, FX_LI(30, 2));
    fx_put(f, FX_LI(31, 3));
    fx_put(f, FX_X(63, 30, 0, 1, 72, 0));                               /* fmr f30,f1 */
    fx_put(f, FX_X(63, 31, 0, 1, 72, 0));
    fx_import(f, 0x48000001u);
    fx_put(f, FX_D(14, 11, 1, 0u - 32u));
    fx_put(f, FX_BL(fx_pc(f), fx_helper(f->rest_fpr, 30)));
    fx_put(f, FX_D(14, 11, 1, 0));
    fx_put(f, FX_BL(fx_pc(f), fx_helper(f->rest_gpr, 29)));
    fx_put(f, FX_D(32, 0, 11, 4));
    fx_put(f, FX_MTSPR(8, 0));
    fx_put(f, FX_BLR);
    /* The same for r30 and r31, leaving through the helper. */
    f->spill_tail = fx_start(f);
    fx_put(f, FX_MFSPR(12, 8));
    fx_put(f, FX_D(14, 11, 1, 0));
    fx_put(f, FX_BL(fx_pc(f), fx_helper(f->save_gpr, 30)));
    fx_put(f, FX_LI(30, 9));
    fx_put(f, FX_MTSPR(8, 12));
    fx_put(f, FX_B(fx_pc(f), fx_helper(f->rest_gpr, 30)));
    /* Both only if r3 is zero: bcl and bc to a helper. */
    f->spill_if = fx_start(f);
    fx_put(f, FX_MFSPR(12, 8));
    fx_put(f, FX_D(14, 11, 1, 0));
    fx_put(f, FX_D(11, 0, 3, 0));
    fx_put(f, FX_BC(12, 2, fx_pc(f), fx_helper(f->save_gpr, 30)) | 1u);
    fx_put(f, FX_LI(30, 9));
    fx_put(f, FX_MTSPR(8, 12));
    fx_put(f, FX_BC(12, 2, fx_pc(f), fx_helper(f->rest_gpr, 30)));
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_BLR);
    /* Two functions that go on inside another one, as Green Hills merges equal
     * ends: at its last part, and at a part that its own start does not reach.
     * Only conditional branches go to that part, so it starts no function. */
    f->merge = fx_start(f);
    const u32 middle = f->merge + 8u, join = f->merge + 16u;
    fx_put(f, FX_LI(4, 1));
    fx_put(f, FX_B(fx_pc(f), join));
    fx_put(f, FX_D(14, 5, 3, 7));
    fx_put(f, FX_D(14, 3, 3, 2));
    fx_put(f, FX_X(31, 3, 3, 4, 266, 0));
    fx_put(f, FX_BLR);
    f->merge_into = fx_start(f);
    fx_put(f, FX_D(11, 0, 3, 0));
    fx_put(f, FX_LI(4, 20));
    fx_put(f, FX_BC(12, 2, fx_pc(f), middle));
    fx_put(f, FX_LI(4, 30));
    fx_put(f, FX_B(fx_pc(f), join));
    f->merge_call = fx_start(f);
    fx_put(f, FX_MFSPR(30, 8));
    fx_put(f, FX_D(11, 0, 3, 0));
    fx_put(f, FX_LI(4, 40));
    fx_put(f, FX_BC(12, 2, fx_pc(f), middle) | 1u);
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_MTSPR(8, 30));
    fx_put(f, FX_BLR);
    /* A loop that others enter at its head and in its middle, with values of
     * their own in the count, the carry bit and f2. */
    f->counted = fx_start(f);
    f->counted_head = f->counted + 20u;
    f->counted_middle = f->counted + 24u;
    fx_put(f, FX_D(14, 5, 3, 1));
    fx_put(f, FX_MTSPR(9, 5));
    fx_put(f, FX_D(12, 6, 3, 0xffff));                                  /* addic r6,r3,-1 */
    fx_put(f, FX_X(63, 2, 0, 1, 72, 0));                                /* fmr f2,f1 */
    fx_put(f, FX_LI(7, 0xffff));
    fx_put(f, FX_X(31, 7, 7, 3, 138, 0));                               /* adde r7,r7,r3 */
    fx_put(f, FX_X(31, 8, 8, 0, 202, 0));                               /* addze r8,r8 */
    fx_put(f, FX_A(63, 2, 2, 1, 0, 21));                                /* fadd f2,f2,f1 */
    fx_put(f, FX_BC(16, 0, fx_pc(f), f->counted_head));                 /* bdnz */
    fx_put(f, FX_X(31, 3, 7, 8, 138, 0));                               /* adde r3,r7,r8 */
    fx_put(f, FX_MFSPR(9, 9));
    fx_put(f, FX_BLR);
    f->enter_counted = fx_start(f);
    fx_put(f, FX_D(14, 5, 3, 2));
    fx_put(f, FX_MTSPR(9, 5));
    fx_put(f, FX_A(63, 2, 1, 1, 0, 21));                                /* fadd f2,f1,f1 */
    fx_put(f, FX_LI(7, 7));
    fx_put(f, FX_LI(8, 0));
    fx_put(f, FX_D(11, 0, 3, 3));
    fx_put(f, FX_D(8, 9, 3, 1));                                        /* subfic r9,r3,1 */
    fx_put(f, FX_BC(12, 2, fx_pc(f), f->counted_head));
    fx_put(f, FX_B(fx_pc(f), f->counted_middle));
    fx_put(f, 0);
    f->call_table = fx_pc(f);
    fx_call_table(f);
    /* Goes to an address in r12 that nothing shows. At rejoin_case it is a place
     * inside: that sets r4 and joins the way that leaves r4 as it was. */
    f->rejoin = fx_start(f);
    f->rejoin_case = f->rejoin + 20u;
    const u32 common = f->rejoin + 32u;
    f->sum = f->rejoin + 48u;
    fx_put(f, FX_MFSPR(30, 8));
    fx_put(f, FX_D(11, 0, 3, 0));
    fx_put(f, FX_BC(12, 2, fx_pc(f), common));
    fx_put(f, FX_MTSPR(9, 12));
    fx_put(f, FX_BCTR);
    fx_put(f, FX_BL(fx_pc(f), f->leaf));
    fx_put(f, FX_LI(4, 5));
    fx_put(f, FX_B(fx_pc(f), common));
    fx_put(f, FX_BL(fx_pc(f), f->sum));
    fx_put(f, FX_D(14, 3, 3, 1));
    fx_put(f, FX_MTSPR(8, 30));
    fx_put(f, FX_BLR);
    fx_put(f, FX_X(31, 3, 3, 4, 266, 0));                               /* add r3,r3,r4 */
    fx_put(f, FX_BLR);
    while (fx_pc(f) < FX_CASES)
        fx_put(f, 0);
}

static inline void fx_build(Fx* f) {
    memset(f, 0, sizeof(*f));
    fx_cases(f);
    fx_code(f);
    f->case_table = FX_RODATA + f->rodata_count * 4u;
    for (u32 i = 0; i < f->case_count; ++i) {
        f->data_relocs[f->data_reloc_count++] =
            (FxReloc){FX_RODATA + f->rodata_count * 4u, FX_SYM_TEXT, 1, (s32)(fx_pc(f) - FX_TEXT)};
        f->rodata[f->rodata_count++] = fx_pc(f);
        fx_put(f, f->cases[i]);
        fx_put(f, FX_BLR);
    }
    /* The distance from a word of .rodata to $DATA, as two halves, and the
     * adjusted high half of a distance to $DATA+0x9234 whose low half is
     * negative. The last relocation stays the one of the last case. */
    const FxReloc last = f->data_relocs[f->data_reloc_count - 1u];
    const u32 distance = f->distance = FX_RODATA + f->rodata_count * 4u + 4u;
    f->data_relocs[f->data_reloc_count - 1u] = (FxReloc){distance, FX_SYM_DATA, 252, 0};
    f->data_relocs[f->data_reloc_count++] = (FxReloc){distance + 2u, FX_SYM_DATA, 253, 2};
    f->data_relocs[f->data_reloc_count++] = (FxReloc){distance + 4u, FX_SYM_DATA, 251, 0x9238};
    f->data_relocs[f->data_reloc_count++] = last;
    f->thunk = fx_pc(f) + FX_THUNK_GAP;
    for (u32 i = 0; i < f->text_reloc_count; ++i)
        if (f->text_relocs[i].kind == 10 && f->text_relocs[i].symbol == FX_SYM_ADD)
            f->words[(f->text_relocs[i].address - FX_TEXT) / 4u] |= (f->thunk - f->text_relocs[i].address) & 0x03fffffcu;

    FxBuffer data[FX_SEC_COUNT] = {0}, file = {0};
    u32 names[FX_SEC_COUNT] = {0};
    static const char* const section_names[FX_SEC_COUNT] = {
        "", ".shstrtab", ".text", ".rodata", ".data", ".bss", ".fexports", ".dexports", ".fimport_testlib",
        ".dimport_testlib", ".symtab", ".strtab", ".rela.text", ".rela.rodata", ".rela.fexports"};
    for (unsigned i = 0; i < FX_SEC_COUNT; ++i)
        names[i] = fx_name(&data[FX_SEC_NAMES], section_names[i]);
    for (u32 i = 0; i < f->word_count; ++i)
        fx_be32(&data[FX_SEC_TEXT], f->words[i]);
    for (u32 i = 0; i < f->rodata_count; ++i)
        fx_be32(&data[FX_SEC_RODATA], f->rodata[i]);
    fx_be32(&data[FX_SEC_RODATA], 0);
    fx_be32(&data[FX_SEC_RODATA], FX_DATA - distance);
    fx_be32(&data[FX_SEC_RODATA], 0x77770000u);
    fx_be32(&data[FX_SEC_DATA], 0x1234u);
    fx_be32(&data[FX_SEC_DATA], 0);
    /* Export tables: count, checksum, {address, name offset}, names. */
    FxBuffer* e = &data[FX_SEC_FEXPORTS];
    fx_be32(e, 2); fx_be32(e, 0);
    fx_be32(e, f->main); fx_be32(e, 24);
    fx_be32(e, f->main); fx_be32(e, 29); /* its relocation says loop */
    fx_name(e, "main"); fx_name(e, "loop");
    e = &data[FX_SEC_DEXPORTS];
    fx_be32(e, 1); fx_be32(e, 0); fx_be32(e, FX_DATA); fx_be32(e, 16);
    fx_name(e, "counter");
    fx_be32(&data[FX_SEC_FIMPORT], 0); fx_be32(&data[FX_SEC_FIMPORT], 0);
    fx_be32(&data[FX_SEC_DIMPORT], 0); fx_be32(&data[FX_SEC_DIMPORT], 0);
    static const struct { const char* name; u32 value; u8 type; u16 section; } symbols[FX_SYM_COUNT] = {
        {"", 0, 0, 0}, {"$TEXT", FX_TEXT, 3, FX_SEC_TEXT}, {"$RODATA", FX_RODATA, 3, FX_SEC_RODATA},
        {"$DATA", FX_DATA, 3, FX_SEC_DATA}, {"host_add", 0xc0002008u, 2, FX_SEC_FIMPORT},
        {"host_value", 0xc0003008u, 1, FX_SEC_DIMPORT}, {"absent", 0, 0, 0},
        {"optional", 0, 0x20, 0}};
    for (unsigned i = 0; i < FX_SYM_COUNT; ++i) {
        fx_be32(&data[FX_SEC_SYMTAB], fx_name(&data[FX_SEC_STRTAB], symbols[i].name));
        fx_be32(&data[FX_SEC_SYMTAB], symbols[i].value);
        fx_be32(&data[FX_SEC_SYMTAB], 0);
        const u8 info[2] = {symbols[i].type, 0};
        fx_bytes(&data[FX_SEC_SYMTAB], info, 2);
        fx_be16(&data[FX_SEC_SYMTAB], symbols[i].section);
    }
    fx_relocs(&data[FX_SEC_RELA_TEXT], f->text_relocs, f->text_reloc_count);
    fx_relocs(&data[FX_SEC_RELA_RODATA], f->data_relocs, f->data_reloc_count);
    const FxReloc loop = {0xc0000010u, FX_SYM_TEXT, 1, (s32)(f->loop - FX_TEXT)};
    fx_relocs(&data[FX_SEC_RELA_FEXPORTS], &loop, 1);

    static const struct { u32 type, flags, address, link, info; } sections[FX_SEC_COUNT] = {
        [FX_SEC_NAMES] = {3, 0, 0, 0, 0},
        [FX_SEC_TEXT] = {1, 6, FX_TEXT, 0, 0},
        [FX_SEC_RODATA] = {1, 2, FX_RODATA, 0, 0},
        [FX_SEC_DATA] = {1, 3, FX_DATA, 0, 0},
        [FX_SEC_BSS] = {8, 3, FX_DATA + 0x100u, 0, 0},
        [FX_SEC_FEXPORTS] = {0x80000001u, 6, 0xc0000000u, 0, 0},
        [FX_SEC_DEXPORTS] = {0x80000001u, 2, 0xc0001000u, 0, 0},
        [FX_SEC_FIMPORT] = {0x80000002u, 6, 0xc0002000u, 0, 0},
        [FX_SEC_DIMPORT] = {0x80000002u, 2, 0xc0003000u, 0, 0},
        [FX_SEC_SYMTAB] = {2, 0, 0, FX_SEC_STRTAB, 0},
        [FX_SEC_STRTAB] = {3, 0, 0, 0, 0},
        [FX_SEC_RELA_TEXT] = {4, 0, 0, FX_SEC_SYMTAB, FX_SEC_TEXT},
        [FX_SEC_RELA_RODATA] = {4, 0, 0, FX_SEC_SYMTAB, FX_SEC_RODATA},
        [FX_SEC_RELA_FEXPORTS] = {4, 0, 0, FX_SEC_SYMTAB, FX_SEC_FEXPORTS},
    };
    static const u8 ident[16] = {0x7f, 'E', 'L', 'F', 1, 2, 1};
    fx_bytes(&file, ident, 16);
    fx_be16(&file, 0xfe01); fx_be16(&file, 20); fx_be32(&file, 1);
    fx_be32(&file, f->main); fx_be32(&file, 0); fx_be32(&file, 52); fx_be32(&file, 0);
    fx_be16(&file, 52); fx_be16(&file, 0); fx_be16(&file, 0);
    fx_be16(&file, 40); fx_be16(&file, FX_SEC_COUNT); fx_be16(&file, FX_SEC_NAMES);
    u32 offset = 52u + FX_SEC_COUNT * 40u;
    for (unsigned i = 0; i < FX_SEC_COUNT; ++i) {
        const u32 size = i == FX_SEC_BSS ? 0x40u : (u32)data[i].size;
        const u32 row[10] = {names[i], sections[i].type, sections[i].flags, sections[i].address,
                             i ? offset : 0, size, sections[i].link, sections[i].info, 4, 0};
        for (unsigned k = 0; k < 10; ++k)
            fx_be32(&file, row[k]);
        offset += ((u32)data[i].size + 3u) & ~3u;
    }
    static const u8 zero[4] = {0};
    for (unsigned i = 0; i < FX_SEC_COUNT; ++i) {
        fx_bytes(&file, data[i].bytes, data[i].size);
        fx_bytes(&file, zero, (4u - (data[i].size & 3u)) & 3u);
        free(data[i].bytes);
    }
    f->file = file.bytes;
    f->file_size = file.size;
}

static inline int fx_write(const char* path, const u8* bytes, size_t size) {
    FILE* out = fopen(path, "wb");
    if (!out)
        return 0;
    const int ok = fwrite(bytes, 1, size, out) == size;
    return !fclose(out) && ok;
}

#endif
