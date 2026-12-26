/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The floating-point helpers of compiled Wii U code. The fused operations are
 * compared with an exact sum in fixed point over the whole exponent range,
 * which is then rounded once. */
#include "backend/native_function_flat_version.h"
#define DR_NATIVE_GENERATED_ABI DR_NATIVE_FLAT_ABI_VERSION
#include "backend/native_function_flat_fp.h"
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

static u64 significand(f64 value, int* exponent) {
    const u64 bits = dr_native_float64_bits(value), fraction = bits & 0x000fffffffffffffull;
    const int field = (int)(bits >> 52 & 0x7ffu);
    *exponent = (field ? field : 1) - 1075;
    return field ? fraction | 0x0010000000000000ull : fraction;
}

/* frC of a single-precision multiply, as the core defines it: 25 significant
 * bits, half away from zero. */
static f64 reference_frc(f64 value) {
    int exponent;
    u64 m = significand(value, &exponent), top = 1ull << 52;
    if (!isfinite(value) || !m)
        return value;
    while (!(m & top))
        top >>= 1;
    const u64 unit = top >> 24;
    if (unit > 1u)
        m = (m + unit / 2u) & ~(unit - 1u);
    return copysign(ldexp((f64)m, exponent), value);
}

static f64 reference_round(const Wide* x, bool negative, bool single) {
    int top = WIDE_WORDS * 64 - 1;
    while (top >= 0 && !x->word[top / 64])
        top -= 64;
    while (top >= 0 && !wide_bit(x, top))
        --top;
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

static f64 reference_madd(f64 a, f64 c, f64 b, bool single, bool subtract, bool negate) {
    const f64 operands[] = {a, b, c};
    for (unsigned i = 0; i < 3; ++i) /* NaNs in the order frA, frB, frC */
        if (isnan(operands[i]))
            return dr_native_float64(dr_native_float64_bits(operands[i]) | 0x0008000000000000ull);
    const f64 factor = single ? reference_frc(c) : c, addend = subtract ? -b : b;
    f64 value;
    if (!isfinite(a) || !isfinite(factor) || !isfinite(b)) {
        value = isfinite(a) && isfinite(factor) ? addend : a * factor + addend;
        if (isnan(value))
            return dr_native_float64(0x7ff8000000000000ull);
    } else {
        Wide product = {{0}}, other = {{0}};
        int ea, ec, eb;
        const u64 ma = significand(a, &ea), mc = significand(factor, &ec), mb = significand(b, &eb);
        for (unsigned i = 0; i < 4; ++i)
            wide_add(&product, (u64)(u32)(ma >> (i & 1u) * 32u) * (u32)(mc >> (i >> 1) * 32u),
                     ea + ec + 32 * (int)((i & 1u) + (i >> 1)));
        wide_add(&other, mb, eb);
        const bool negative = signbit(a) != signbit(factor), against = signbit(addend) != 0;
        if (negative == against) {
            wide_add(&product, mb, eb);
            value = reference_round(&product, negative, single);
        } else {
            const int order = wide_compare(&product, &other);
            Wide* larger = order < 0 ? &other : &product;
            wide_subtract(larger, order < 0 ? &product : &other);
            value = order ? reference_round(larger, order < 0 ? against : negative, single) : 0.0;
        }
    }
    return negate ? -value : value;
}

/* --- what the helpers replace --------------------------------------------- */

/* One library fma, as compiled code called it before. */
static f64 former_madd(f64 a, f64 c, f64 b, bool single, bool subtract, bool negate) {
    const f64 addend = subtract ? -b : b;
    const f64 factor = single ? reference_frc(c) : c;
    f64 result = fma(a, factor, addend);
    if (single) {
        u64 bits = dr_native_float64_bits(result);
        if ((bits & 0x1fffffffull) == 0x10000000ull) {
            const f64 a_prime = addend - result;
            const f64 b_prime = result + a_prime;
            const f64 error = fma(a, factor, a_prime) + (addend - b_prime);
            if (error != 0.0) {
                if ((error > 0.0) == (result > 0.0))
                    ++bits;
                else
                    --bits;
                result = dr_native_float64(bits);
            }
        }
        result = (f32)result;
    }
    if (isnan(result))
        return isnan(a) ? dr_native_quiet(a) : isnan(b) ? dr_native_quiet(b)
             : isnan(c) ? dr_native_quiet(c) : dr_native_float64(0x7ff8000000000000ull);
    return negate ? -result : result;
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

static unsigned long long cases, single_operands, beyond;
static unsigned failures;

static bool same(f64 a, f64 b) { return !memcmp(&a, &b, sizeof(a)); }

static bool is_single(f64 value) {
    return !(dr_native_float64_bits(value) & 0x1fffffffull);
}

static void check(f64 a, f64 c, f64 b) {
    for (unsigned form = 0; form < 8u; ++form) {
        const bool single = form & 1u, subtract = form & 2u, negate = form & 4u;
        const f64 result = dr_native_fp_madd(a, c, b, single, subtract, negate);
        const f64 former = former_madd(a, c, b, single, subtract, negate);
        ++cases;
        /* A product below the doubles is lost, and a correct fma still knows its sign. */
        bool right = same(result, former) || (a != 0.0 && c != 0.0 && fabs(a * c) < 0x1p-1021);
        /* Below the normal singles the tie has another place in the word. */
        if (single && is_single(a) && is_single(c) && fabs(result) >= 0x1p-126) {
            ++single_operands;
            right = right && same(result, reference_madd(a, c, b, single, subtract, negate));
        } else {
            ++beyond;
        }
        if (!right && failures++ < 20u)
            fprintf(stderr, "%s%s%s a=%016llx c=%016llx b=%016llx: %016llx, former %016llx, exact %016llx\n",
                    negate ? "fn" : "f", subtract ? "msub" : "madd", single ? "s" : "",
                    (unsigned long long)dr_native_float64_bits(a), (unsigned long long)dr_native_float64_bits(c),
                    (unsigned long long)dr_native_float64_bits(b), (unsigned long long)dr_native_float64_bits(result),
                    (unsigned long long)dr_native_float64_bits(former),
                    (unsigned long long)dr_native_float64_bits(reference_madd(a, c, b, single, subtract, negate)));
    }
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
    if (!isnan(a) && !same(dr_native_fp_frc(a), reference_frc(a)) && failures++ < 20u)
        fprintf(stderr, "frC %a: %a, not %a\n", a, dr_native_fp_frc(a), reference_frc(a));
}

int main(void) {
    enum { SIGNED = 2 * COUNT(edges) };
    f64 value[SIGNED];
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
    printf("%llu fused operations, %llu of them against the exact result, %llu only against the former code; %u failed\n",
           cases, single_operands, beyond, failures);
    return failures != 0;
}
