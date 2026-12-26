/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "cpu/fp_fused.h"
#include <math.h>
#include <string.h>

typedef struct { u64 high, low; } Wide;

static u64 bits_of(f64 value) {
    u64 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static f64 value_of(u64 bits) {
    f64 value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static bool finite(u64 bits) {
    return (bits & 0x7ff0000000000000ull) != 0x7ff0000000000000ull;
}

/* A nonzero number as m * 2^exponent with bit 52 of m set. */
static u64 significand(u64 bits, int* exponent) {
    const int field = (int)(bits >> 52 & 0x7ffu);
    u64 m = bits & 0x000fffffffffffffull;
    *exponent = (field ? field : 1) - 1075;
    if (field)
        return m | 0x0010000000000000ull;
    for (; !(m >> 52); m <<= 1)
        --*exponent;
    return m;
}

/* Of two numbers below 2^53. */
static Wide multiply(u64 a, u64 b) {
    const u64 a0 = (u32)a, a1 = a >> 32, b0 = (u32)b, b1 = b >> 32;
    const u64 first = a0 * b0;
    const u64 second = a1 * b0 + (first >> 32);
    const u64 third = a0 * b1 + (u32)second;
    return (Wide){a1 * b1 + (second >> 32) + (third >> 32), third << 32 | (u32)first};
}

static Wide shift_left(Wide x, unsigned count) {
    if (!count)
        return x;
    if (count >= 64u)
        return (Wide){x.low << (count - 64u), 0};
    return (Wide){x.high << count | x.low >> (64u - count), x.low << count};
}

/* Bits that fall out leave a one in the last place. */
static Wide shift_right(Wide x, unsigned count) {
    u64 lost;
    if (!count)
        return x;
    if (count >= 128u)
        return (Wide){0, (x.high | x.low) != 0};
    if (count >= 64u) {
        lost = x.low | (count > 64u ? x.high << (128u - count) : 0);
        x = (Wide){0, x.high >> (count - 64u)};
    } else {
        lost = x.low << (64u - count);
        x = (Wide){x.high >> count, x.high << (64u - count) | x.low >> count};
    }
    x.low |= lost != 0;
    return x;
}

/* kept * 2^unit, which the format holds exactly unless it is too large. */
static f64 assemble(u64 kept, int unit, bool negative, bool single) {
    const u64 sign = negative ? 0x8000000000000000ull : 0;
    int top = 52;
    if (!kept)
        return value_of(sign);
    if (kept >> 53) { /* rounded up to 2^53 */
        kept >>= 1;
        ++unit;
    }
    while (!(kept >> top))
        --top;
    const int exponent = unit + top;
    if (exponent > (single ? 127 : 1023))
        return value_of(sign | 0x7ff0000000000000ull);
    if (exponent < -1022)
        return value_of(sign | kept); /* unit is -1074 here */
    return value_of(sign | (u64)(exponent + 1023) << 52 | (kept << (52 - top) & 0x000fffffffffffffull));
}

/* Both terms stand with their first bit at 124 or 125 of 128, the product with
 * 20 zeros behind it and the addend with 73. The smaller one shifts right to
 * the exponent of the other. Up to 20 places nothing falls out. Beyond, the
 * terms differ by more than 2^18, so the sum keeps its first bit at 123 or
 * above, far from the last place, where a one stands for all that fell out. */
f64 dr_fp_fused_portable(f64 a, f64 c, f64 b, bool single) {
    const u64 left = bits_of(a), right = bits_of(c), other = bits_of(b);
    if (!finite(left) || !finite(right) || !finite(other) || a == 0.0 || c == 0.0) {
        const f64 result = a * c + b; /* infinite, NaN, or b itself */
        return single ? (f64)(f32)result : result;
    }
    int ea, ec, exponent;
    const u64 ma = significand(left, &ea), mc = significand(right, &ec);
    Wide sum = shift_left(multiply(ma, mc), 20);
    bool negative = (left ^ right) >> 63;
    exponent = ea + ec - 20;
    if (b != 0.0) {
        int eb;
        Wide addend = shift_left((Wide){0, significand(other, &eb)}, 73);
        const bool against = other >> 63;
        eb -= 73;
        if (exponent >= eb) {
            addend = shift_right(addend, (unsigned)(exponent - eb));
        } else {
            sum = shift_right(sum, (unsigned)(eb - exponent));
            exponent = eb;
        }
        if (negative == against) {
            const u64 low = sum.low + addend.low;
            sum = (Wide){sum.high + addend.high + (low < sum.low), low};
        } else {
            if (sum.high < addend.high || (sum.high == addend.high && sum.low < addend.low)) {
                const Wide larger = addend;
                addend = sum;
                sum = larger;
                negative = against;
            }
            sum = (Wide){sum.high - addend.high - (sum.low < addend.low), sum.low - addend.low};
            if (!(sum.high | sum.low))
                return 0.0;
        }
    }
    int top = 127;
    while (!((top >= 64 ? sum.high >> (top - 64) : sum.low >> top) & 1u))
        --top;
    const int digits = single ? 24 : 53, last = single ? -149 : -1074;
    int unit = exponent + top - (digits - 1);
    if (unit < last)
        unit = last;
    /* Two more bits than are kept: the half, and whether anything is below it. */
    const int drop = unit - exponent - 2;
    const u64 rounded = (drop > 0 ? shift_right(sum, (unsigned)drop) : shift_left(sum, (unsigned)-drop)).low;
    u64 kept = rounded >> 2;
    if ((rounded & 3u) == 3u || (rounded & 7u) == 6u)
        ++kept;
    return assemble(kept, unit, negative, single);
}

/* Fused hardware rounds the exact sum to a double once. That is the result for
 * a double. For a single it is rounded again, which is the same as rounding
 * once unless it lies halfway between two singles, where the exact sum may lie
 * beside it. Below the normal singles that place moves: all of them go the
 * portable way. */
#if defined(__GNUC__) || defined(__clang__)
static inline bool settled(f64 value) {
    const u64 bits = bits_of(value);
    return (bits & 0x1fffffffull) != 0x10000000ull && (bits >> 52 & 0x7ffu) >= 897u;
}
#endif

#if (defined(__GNUC__) || defined(__clang__)) && defined(__FP_FAST_FMA)
bool dr_fp_fused_in_hardware(void) { return true; }

f64 dr_fp_fused(f64 a, f64 c, f64 b, bool single) {
    const f64 result = __builtin_fma(a, c, b);
    return !single ? result : settled(result) ? (f64)(f32)result : dr_fp_fused_portable(a, c, b, true);
}
#elif defined(__GNUC__) && defined(__x86_64__) && !defined(_MSC_VER)
bool dr_fp_fused_in_hardware(void) { return __builtin_cpu_supports("fma") != 0; }

__attribute__((target("fma"))) static f64 fused_hardware(f64 a, f64 c, f64 b) {
    return __builtin_fma(a, c, b);
}

f64 dr_fp_fused(f64 a, f64 c, f64 b, bool single) {
    if (!__builtin_cpu_supports("fma"))
        return dr_fp_fused_portable(a, c, b, single);
    const f64 result = fused_hardware(a, c, b);
    return !single ? result : settled(result) ? (f64)(f32)result : dr_fp_fused_portable(a, c, b, true);
}
#else
bool dr_fp_fused_in_hardware(void) { return false; }

f64 dr_fp_fused(f64 a, f64 c, f64 b, bool single) {
    return dr_fp_fused_portable(a, c, b, single);
}
#endif
