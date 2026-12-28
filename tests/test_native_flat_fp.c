/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The floating-point helpers of compiled Wii U code. The fused operations are
 * compared with an exact sum in fixed point over the whole exponent range,
 * which is then rounded once. */
#include "backend/native_function_flat_version.h"
#define DR_NATIVE_GENERATED_ABI DR_NATIVE_FLAT_ABI_VERSION
#include "backend/native_function_flat_fp.h"
#include "cpu/fp_fused.h"
#include <stdio.h>

#define COUNT(a) (sizeof(a) / sizeof(*(a)))

static u64 next_random(void) {
    static u64 state = 0x9e3779b97f4a7c15ull;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

/* --- the exact reference -------------------------------------------------- */

/* Bit n weighs 2^(n-2200): the last bit of the smallest product is 2^-2148. */
enum { WIDE_WORDS = 68, WIDE_ZERO = 2200 };
typedef struct { u64 word[WIDE_WORDS]; } Wide;

static void wide_add(Wide* x, u64 value, int exponent) {
    const unsigned bit = (unsigned)(exponent + WIDE_ZERO), shift = bit % 64u;
    unsigned i = bit / 64u;
    const u64 parts[2] = {value << shift, shift ? value >> (64u - shift) : 0};
    u64 carry = 0;
    for (unsigned n = 0; n < 2 || carry; ++n, ++i) {
        const u64 part = n < 2 ? parts[n] : 0, sum = x->word[i] + part, all = sum + carry;
        carry = (sum < part) | (all < sum);
        x->word[i] = all;
    }
}

static int wide_compare(const Wide* a, const Wide* b) {
    for (unsigned i = WIDE_WORDS; i--;)
        if (a->word[i] != b->word[i])
            return a->word[i] < b->word[i] ? -1 : 1;
    return 0;
}

static void wide_subtract(Wide* a, const Wide* b) {
    u64 borrow = 0;
    for (unsigned i = 0; i < WIDE_WORDS; ++i) {
        const u64 first = a->word[i] - b->word[i], next = first - borrow;
        borrow = (a->word[i] < b->word[i]) | (first < borrow);
        a->word[i] = next;
    }
}

static bool wide_bit(const Wide* x, int bit) {
    return bit >= 0 && (x->word[bit / 64] >> (bit % 64) & 1u);
}

static u64 exact_significand(f64 value, int* exponent) {
    const u64 bits = dr_native_float64_bits(value), fraction = bits & 0x000fffffffffffffull;
    const int field = (int)(bits >> 52 & 0x7ffu);
    *exponent = (field ? field : 1) - 1075;
    return field ? fraction | 0x0010000000000000ull : fraction;
}

/* frC of a single-precision multiply: 25 significant bits, half away from zero. */
static u64 factor_significand(f64 value, int* exponent) {
    u64 m = exact_significand(value, exponent), top = 1ull << 52;
    if (!m)
        return 0;
    while (!(m & top))
        top >>= 1;
    const u64 unit = top >> 24;
    return unit > 1u ? (m + unit / 2u) & ~(unit - 1u) : m;
}

/* As a double, in which the largest ones become infinite. */
static f64 reference_frc(f64 value) {
    int exponent;
    if (!isfinite(value) || value == 0.0)
        return value;
    const u64 m = factor_significand(value, &exponent);
    return copysign(ldexp((f64)m, exponent), value);
}

static f64 reference_round(const Wide* x, bool negative, bool single, bool flush) {
    int top = WIDE_WORDS * 64 - 1;
    while (top >= 0 && !x->word[top / 64])
        top -= 64;
    while (top >= 0 && !wide_bit(x, top))
        --top;
    if (flush && top - WIDE_ZERO < (single ? -126 : -1022))
        return negative ? -0.0 : 0.0;
    const int digits = single ? 24 : 53, last = single ? -149 : -1074;
    int unit = top - WIDE_ZERO - (digits - 1);
    if (unit < last)
        unit = last;
    u64 kept = 0;
    for (int bit = top; bit >= unit + WIDE_ZERO; --bit)
        kept = kept << 1 | wide_bit(x, bit);
    const int half = unit + WIDE_ZERO - 1;
    bool below = false;
    for (int bit = half - 1; bit >= 0 && !below; --bit) {
        if (bit % 64 == 63) {
            below = x->word[bit / 64] != 0;
            bit -= 63;
        } else {
            below = wide_bit(x, bit);
        }
    }
    if (wide_bit(x, half) && (below || (kept & 1u)))
        ++kept;
    f64 value = ldexp((f64)kept, unit);
    if (single && value >= 0x1p128)
        value = HUGE_VAL;
    return negative ? -value : value;
}

static f64 reference_madd(f64 a, f64 c, f64 b, bool single, bool subtract, bool flush) {
    const f64 operands[] = {a, b, c};
    for (unsigned i = 0; i < 3; ++i) /* NaNs in the order frA, frB, frC */
        if (isnan(operands[i]))
            return dr_native_float64(dr_native_float64_bits(operands[i]) | 0x0008000000000000ull);
    const f64 addend = subtract ? -b : b;
    f64 value;
    if (!isfinite(a) || !isfinite(c) || !isfinite(b)) {
        value = isfinite(a) && isfinite(c) ? addend : a * c + addend;
        if (isnan(value))
            return dr_native_float64(0x7ff8000000000000ull);
    } else {
        Wide product = {{0}}, other = {{0}};
        int ea, ec, eb;
        const u64 ma = exact_significand(a, &ea), mb = exact_significand(b, &eb);
        const u64 mc = single ? factor_significand(c, &ec) : exact_significand(c, &ec);
        for (unsigned i = 0; i < 4; ++i)
            wide_add(&product, (u64)(u32)(ma >> (i & 1u) * 32u) * (u32)(mc >> (i >> 1) * 32u),
                     ea + ec + 32 * (int)((i & 1u) + (i >> 1)));
        wide_add(&other, mb, eb);
        const bool negative = signbit(a) != signbit(c), against = signbit(addend) != 0;
        if (negative == against) {
            wide_add(&product, mb, eb);
            value = reference_round(&product, negative, single, flush);
        } else {
            const int order = wide_compare(&product, &other);
            Wide* larger = order < 0 ? &other : &product;
            wide_subtract(larger, order < 0 ? &product : &other);
            value = order ? reference_round(larger, order < 0 ? against : negative, single, flush) : 0.0;
        }
    }
    return value;
}

/* --- the cases ------------------------------------------------------------ */

static const u64 edges[] = {
    0, 1, 0x000fffffffffffffull, 0x0008000000000000ull, 0x0010000000000000ull, /* zero, subnormal doubles */
    0x0010000000000001ull, 0x3690000000000000ull, 0x36a0000000000000ull,       /* 2^-150, the smallest single */
    0x36a8000000000000ull, 0x36b0000000000000ull, 0x37f0000000000000ull,
    0x380fffffc0000000ull, 0x380fffffe0000000ull, 0x3810000000000000ull,       /* around the smallest normal single */
    0x1e60000000000000ull, 0x2000000000000000ull, 0x3c90000000000000ull,
    0x3e60000000000000ull, 0x3e70000000000000ull, 0x3e80000000000000ull,       /* 2^-25 to 2^-23 */
    0x3fe0000000000000ull, 0x3fefffffe0000000ull, 0x3fefffffffffffffull,
    0x3ff0000000000000ull, 0x3ff0000000000001ull, 0x3ff0000008000000ull,
    0x3ff0000010000000ull, 0x3ff0000010000001ull, 0x3ff000000fffffffull,       /* halfway between two singles */
    0x3ff0000020000000ull, 0x3ff0000030000000ull, 0x3ff5555560000000ull,
    0x4000000000000000ull, 0x4330000080000000ull, 0x433fffffffffffffull,       /* the conversion constant */
    0x47efffffe0000000ull, 0x47effffff0000000ull, 0x47efffffefffffffull,       /* the largest single and its end */
    0x47f0000000000000ull, 0x7fe0000000000000ull, 0x7fefffffffffffffull,
    0x7ff0000000000000ull, 0x7ff8000000000000ull, 0x7ff8000012345678ull,       /* infinity, quiet and signalling NaNs */
    0x7ff0000000000001ull, 0x7ff4000010000000ull, 0x7fffffffffffffffull,
};

static f64 random_single(unsigned spread) {
    const u32 bits = (u32)next_random();
    const u32 exponent = spread ? 127u - spread / 2u + (u32)(next_random() % spread) : bits >> 23 & 0xffu;
    return dr_native_float32((bits & 0x807fffffu) | exponent << 23);
}

static f64 random_double(unsigned spread) {
    const u64 bits = next_random();
    const u64 exponent = spread ? 1023u - spread / 2u + next_random() % spread : bits >> 52 & 0x7ffu;
    return dr_native_float64((bits & 0x800fffffffffffffull) | exponent << 52);
}

/* Operands whose exact result lies on, or barely off, a point halfway between
 * two singles. */
static void near_tie(f64* a, f64* c, f64* b) {
    const int exponent = (int)(next_random() % 300u) - 160;
    const unsigned x = (unsigned)(next_random() % 4096u);
    if (next_random() & 1u) {
        /* Half a unit of b, less x*x*2^-46 of it: only singles. */
        *b = ldexp((f64)(0x800000u | (u32)(next_random() & 0x7fffffu)), exponent - 23);
        *a = 1.0 + x * 0x1p-23;
        *c = ldexp(1.0 - x * 0x1p-23, exponent - 24);
    } else {
        const f64 middle = ldexp((f64)(0x1000001u | (u32)(next_random() & 0xfffffeu)), exponent - 24);
        *a = random_single(40);
        *c = random_single(40);
        *b = middle - *a * *c;
        if (next_random() & 1u)
            *b = nextafter(*b, next_random() & 1u ? HUGE_VAL : -HUGE_VAL);
    }
    if (next_random() & 1u)
        *a = -*a;
    if (next_random() & 1u)
        *b = -*b;
}

static unsigned long long cases, library_off;
static unsigned failures;

static bool same(f64 a, f64 b) { return !memcmp(&a, &b, sizeof(a)); }

static unsigned long long shown(f64 value) { return dr_native_float64_bits(value); }

static void check(f64 a, f64 c, f64 b) {
    for (unsigned form = 0; form < 8u; ++form) {
        const bool single = form & 1u, subtract = form & 2u, flush = form & 4u, negate = next_random() >> 63;
        const f64 exact = reference_madd(a, c, b, single, subtract, flush);
        const f64 expected = negate && !isnan(exact) ? -exact : exact;
        const f64 result = dr_native_fp_madd(a, c, b, single, subtract, negate, flush ? DR_NATIVE_FPSCR_NI : 0u);
        /* The same operation of compiled code with every sum left to the integers. */
        dr_fp_fused_use_portable(true);
        const f64 switched = dr_native_fp_madd(a, c, b, single, subtract, negate, flush ? DR_NATIVE_FPSCR_NI : 0u);
        dr_fp_fused_use_portable(false);
        ++cases;
        if ((!same(result, expected) || !same(switched, expected)) && failures++ < 20u)
            fprintf(stderr, "%s%s%s NI %u a=%016llx c=%016llx b=%016llx: %016llx, by integers %016llx, not %016llx\n",
                    negate ? "fn" : "f", subtract ? "msub" : "madd", single ? "s" : "", flush,
                    shown(a), shown(c), shown(b), shown(result), shown(switched), shown(expected));
        /* The two ways to compute it, bit for bit, whatever this host has. A NaN
         * is chosen by the caller. */
        const f64 addend = subtract ? -b : b;
        const f64 integers = dr_fp_fused_portable(a, c, addend, single, flush), here = dr_fp_fused(a, c, addend, single, flush);
        const bool right = isnan(exact) ? isnan(integers) && isnan(here) : same(integers, exact) && same(here, exact);
        if (!right && failures++ < 20u)
            fprintf(stderr, "fused %u NI %u a=%016llx c=%016llx b=%016llx: portable %016llx, here %016llx, not %016llx\n",
                    single, flush, shown(a), shown(c), shown(addend), shown(integers), shown(here), shown(exact));
        library_off += !single && !flush && !isnan(exact) && !same(fma(a, c, addend), exact);
    }
}

/* What fp_fused.c says of operands that are not finite, written out. */
static void check_table(void) {
    const f64 huge = 0x1p1023, most = 0x1.fffffffffffffp1023, inf = HUGE_VAL, none = NAN;
    const struct { f64 a, c, b, result; } rows[] = {
        {huge, huge, -inf, -inf}, {huge, -huge, inf, inf}, {huge, huge, inf, inf}, {-huge, huge, -inf, -inf},
        {most, most, -inf, -inf}, {1.0, most, -inf, -inf}, {0.0, most, -inf, -inf}, {0x1p200, 0x1p200, -inf, -inf},
        {inf, 1.0, 1.0, inf}, {inf, -0x1p-1074, -most, -inf}, {1.0, inf, inf, inf}, {inf, inf, -most, inf},
        {huge, huge, -most, inf}, {-huge, huge, most, -inf}, {huge, huge, 0.0, inf},
        {inf, 1.0, -inf, none}, {-1.0, inf, inf, none}, {inf, inf, -inf, none},
        {inf, 0.0, 1.0, none}, {0.0, -inf, inf, none}, {0.0, inf, 0.0, none},
        {none, 1.0, inf, none}, {1.0, none, 1.0, none}, {huge, huge, none, none},
    };
    for (unsigned i = 0; i < COUNT(rows); ++i)
        for (unsigned single = 0; single < 2u; ++single) {
            const f64 a = rows[i].a, c = rows[i].c, b = rows[i].b, expected = rows[i].result;
            const f64 results[] = {dr_fp_fused(a, c, b, single, i & 1u), dr_fp_fused_portable(a, c, b, single, i & 1u),
                                   dr_native_fp_madd(a, c, b, single, false, false, 0),
                                   -dr_native_fp_madd(a, c, b, single, false, true, 0)};
            for (unsigned way = 0; way < COUNT(results); ++way)
                if ((isnan(expected) ? !isnan(results[way]) : !same(results[way], expected)) && failures++ < 20u)
                    fprintf(stderr, "row %u, single %u, way %u: %a\n", i, single, way, results[way]);
        }
    /* frC rounded up to 2^1024 is still a number. */
    if ((dr_native_fp_madd(0x1p-1000, most, 0.0, true, false, false, 0) != 0x1p24 ||
         dr_native_fp_madd(0.0, most, 1.0, true, false, false, 0) != 1.0 ||
         dr_fp_fused_portable(0x1p-1000, -most, 0.0, true, false) != -0x1p24) && failures++ < 20u)
        fputs("frC next to 2^1024\n", stderr);
    /* The non-IEEE mode, next to the operations that are not fused: 2^-140,
     * just below 2^-126 and rounded up to it, 2^-126, and a double's own end. */
    const u32 ni = DR_NATIVE_FPSCR_NI;
    if ((!same(dr_native_fp_madd(0x1p-70, 0x1p-70, 0.0, true, false, false, ni), 0.0) ||
         !same(dr_native_fp_single(0x1p-70 * 0x1p-70, ni), 0.0) ||
         !same(dr_native_fp_madd(0x1p-70, 0x1p-70, 0.0, true, false, false, 0), 0x1p-140) ||
         !same(dr_native_fp_madd(-0x1p-70, 0x1p-70, 0.0, true, false, true, ni), 0.0) ||
         !same(dr_native_fp_madd(-0x1p-100, 0x1p-100, 0x1p-126, true, false, false, ni), 0.0) ||
         !same(dr_native_fp_madd(-0x1p-100, 0x1p-100, 0x1p-126, true, false, false, 0), 0x1p-126) ||
         !same(dr_native_fp_madd(0x1p-100, 0x1p-100, 0x1p-126, true, false, false, ni), 0x1p-126) ||
         !same(dr_native_fp_madd(0x1p-540, 0x1p-540, 0.0, false, false, false, ni), 0.0) ||
         !same(dr_native_fp_madd(-0x1p-540, 0x1p-540, 0x1p-1022, false, false, false, ni), 0.0) ||
         !same(dr_native_fp_madd(-0x1p-540, 0x1p-540, 0x1p-1022, false, false, false, 0), 0x1p-1022)) && failures++ < 20u)
        fputs("non-IEEE mode\n", stderr);
}

/* Results that an enabled exception keeps out of the target register. */
static void check_held(void) {
    const u32 ve = DR_NATIVE_FPSCR_VE, ze = DR_NATIVE_FPSCR_ZE;
    const f64 inf = HUGE_VAL, quiet = dr_native_float64(0x7ff8000000000001ull), signalling = dr_native_float64(0x7ff4000000000000ull);
    const struct { bool held, expected; } rows[] = {
        {dr_native_fp_held(quiet, inf, -inf, -inf, ve), true}, {dr_native_fp_held(quiet, inf, -inf, -inf, ze), false},
        {dr_native_fp_held(quiet, quiet, 1.0, 1.0, ve), false}, {dr_native_fp_held(quiet, quiet, 1.0, signalling, ve), true},
        {dr_native_fp_held(inf, inf, 1.0, 1.0, ve | ze), false},
        {dr_native_fp_divide_held(inf, 1.0, 0.0, ze), true}, {dr_native_fp_divide_held(-inf, 1.0, -0.0, ze), true},
        {dr_native_fp_divide_held(inf, 1.0, 0.0, ve), false}, {dr_native_fp_divide_held(inf, inf, 0.0, ze), false},
        {dr_native_fp_divide_held(quiet, 0.0, 0.0, ze), false}, {dr_native_fp_divide_held(quiet, 0.0, 0.0, ve), true},
        {dr_native_fp_estimate_held(-0.0, false, ze), true}, {dr_native_fp_estimate_held(0.0, true, ve), false},
        {dr_native_fp_estimate_held(-1.0, true, ve), true}, {dr_native_fp_estimate_held(-1.0, false, ve | ze), false},
        {dr_native_fp_estimate_held(signalling, false, ve), true}, {dr_native_fp_estimate_held(quiet, true, ve), false},
        {dr_native_fp_conversion_held(2147483647.0, 0, ve), false}, {dr_native_fp_conversion_held(2147483647.5, 0, ve), true},
        {dr_native_fp_conversion_held(2147483647.5, 1, ve), false}, {dr_native_fp_conversion_held(-2147483648.5, 3, ve), true},
        {dr_native_fp_conversion_held(quiet, 0, ve), true}, {dr_native_fp_conversion_held(quiet, 0, ze), false},
    };
    for (unsigned i = 0; i < COUNT(rows); ++i)
        if (rows[i].held != rows[i].expected && failures++ < 20u)
            fprintf(stderr, "enabled exceptions, row %u\n", i);
}

static void check_others(f64 a, f64 b) {
    const u32 cr = (u32)next_random();
    for (unsigned field = 0; field < 8u; ++field)
        if (dr_native_fp_compare(cr, field, a, b) != dr_native_fp_cr(cr, field, a, b) && failures++ < 20u)
            fprintf(stderr, "compare %a %a\n", a, b);
    const f64 sum = a + b, expected = !isnan(sum) ? sum : isnan(a) ? dr_native_quiet(a) : isnan(b) ? dr_native_quiet(b)
                                                       : dr_native_float64(0x7ff8000000000000ull);
    if (!same(dr_native_fp_nan(sum, a, b), expected) && failures++ < 20u)
        fprintf(stderr, "NaN of %a + %a\n", a, b);
    if (!same(dr_native_fp_frc(a), reference_frc(a)) && failures++ < 20u)
        fprintf(stderr, "frC %a: %a, not %a\n", a, dr_native_fp_frc(a), reference_frc(a));
}

/* psq_l and psq_st through the helpers that both ABIs share: every type and
 * scale, each lane where it belongs, against scaling by the C library. */
static void check_quantized(void) {
    const f64 values[] = {0.0, -0.0, 1.0, -1.0, 0.5, 127.0, -128.5, 255.0, 256.0, 32767.0, -32769.0, 65535.5,
                          0x1p-160, -0x1p-160, 0x1p127, -0x1p127, HUGE_VAL, -HUGE_VAL};
    static const u32 words[] = {0x00000000u, 0x7f80ff01u, 0x80017fffu, 0xffff8000u};
    static DrNativeCpu cpu;
    for (u32 type = 4; type < 8u; ++type)
        for (u32 scale = 0; scale < 64u; ++scale) {
            const u32 half = scale << 8 | type;
            const int shift = scale < 32u ? (int)scale : (int)scale - 64;
            const unsigned bytes = type & 1u ? 2u : 1u;
            u8 memory[16];
            for (unsigned i = 0; i < COUNT(words); ++i) {
                f64 lane[2];
                memset(memory, 0, sizeof(memory));
                dr_native_write_be(memory + 4, 4, words[i]);
                for (unsigned n = 0; n < 2u; ++n) {
                    const u32 raw = dr_native_read_be(memory + 4 + n * bytes, bytes);
                    lane[n] = (f32)ldexp(type == 6u ? (f64)(s8)raw : type == 7u ? (f64)(s16)raw : (f64)raw, -shift);
                }
                const DrNativeFloat both = dr_native_quant_load(&cpu, memory, 0, 4, half << 16, false, DR_NATIVE_CHECKED, 0);
                const DrNativeFloat one = dr_native_quant_load(&cpu, memory, 0, 4, half << 16, true, DR_NATIVE_CHECKED, 0);
                if ((!same(both.lane[0], lane[0]) || !same(both.lane[1], lane[1]) || !same(one.lane[0], lane[0]) ||
                     !same(one.lane[1], 1.0)) && failures++ < 20u)
                    fprintf(stderr, "psq_l of type %u, scale %u, %08X\n", type, scale, words[i]);
            }
            for (unsigned i = 0; i < COUNT(values); ++i) {
                const DrNativeFloat pair = {{values[i], values[COUNT(values) - 1u - i]}};
                const f64 high = type == 4u ? 255.0 : type == 5u ? 65535.0 : type == 6u ? 127.0 : 32767.0;
                const f64 low = type == 6u ? -128.0 : type == 7u ? -32768.0 : 0.0;
                u8 expected[16];
                memset(memory, 0xaa, sizeof(memory));
                memset(expected, 0xaa, sizeof(expected));
                for (unsigned n = 0; n < 2u; ++n) {
                    const f64 scaled = ldexp(pair.lane[n], shift);
                    dr_native_write_be(expected + 4 + n * bytes, bytes, (u32)(s32)(scaled >= high ? high : scaled <= low ? low : scaled));
                }
                dr_native_quant_store(&cpu, memory, 0, 4, half, false, DR_NATIVE_CHECKED, 0, pair);
                if (memcmp(memory, expected, sizeof(memory)) && failures++ < 20u)
                    fprintf(stderr, "psq_st of type %u, scale %u, %a\n", type, scale, values[i]);
            }
        }
}

int main(void) {
    enum { SIGNED = 2 * COUNT(edges) };
    f64 value[SIGNED];
    check_table();
    check_held();
    check_quantized();
    for (unsigned i = 0; i < SIGNED; ++i)
        value[i] = dr_native_float64(edges[i / 2u] | (u64)(i & 1u) << 63);
    for (unsigned a = 0; a < SIGNED; ++a)
        for (unsigned b = 0; b < SIGNED; ++b) {
            check_others(value[a], value[b]);
            for (unsigned c = 0; c < SIGNED; ++c)
                check(value[a], value[c], value[b]);
        }
    for (unsigned i = 0; i < 400000u; ++i) {
        f64 a, c, b;
        near_tie(&a, &c, &b);
        check(a, c, b);
        check(random_single(30), random_single(30), random_single(60));
        check(random_single(0), random_single(0), random_single(0));
        check(random_single(8), random_single(8), random_double(16));
        check(random_double(30), random_double(30), random_double(60));
        check(random_double(0), random_double(0), random_double(0));
        check_others(random_double(0), random_double(0));
        check_others(a, a);
    }
    const bool hardware = dr_fp_fused_in_hardware();
    dr_fp_fused_use_portable(true);
    if (dr_fp_fused_in_hardware() || !same(dr_fp_fused(0x1p1023, 0x1p1023, -HUGE_VAL, false, false), -HUGE_VAL))
        ++failures;
    dr_fp_fused_use_portable(false);
    printf("%llu fused operations, in hardware here: %s; the library's fma is off for %llu doubles; %u failed\n",
           cases, hardware ? "yes" : "no", library_off, failures);
    return failures != 0;
}
