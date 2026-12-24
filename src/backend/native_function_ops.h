/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_NATIVE_FUNCTION_OPS_H
#define DOLRECOMP_NATIVE_FUNCTION_OPS_H

/* Integer and byte-order helpers of generated function bodies. They know no
 * CPU structure and are shared by both function ABIs. */
#include "common/types.h"
#include <string.h>

/* Cold paths (FP-unavailable delivery) stay out of the hot code layout. */
#if defined(__GNUC__) || defined(__clang__)
#define DR_NATIVE_UNLIKELY(x) __builtin_expect(!!(x),0)
#else
#define DR_NATIVE_UNLIKELY(x) (x)
#endif

typedef struct { f64 lane[2]; } DrNativeFloat;

static inline bool dr_native_cond(u32 cr, u32* ctr, unsigned bo, unsigned bi) {
    if (!(bo & 4u))
        --*ctr;
    const bool count = (bo & 4u) || ((*ctr != 0) != ((bo & 2u) != 0));
    const bool condition = (bo & 16u) || (((cr >> (31u-bi)) & 1u) == ((bo >> 3) & 1u));
    return count && condition;
}

static inline u32 dr_native_compare(u32 cr, u32 xer, unsigned field, bool less,
                                    bool greater) {
    const unsigned shift = 28u - 4u*field;
    const u32 flags = (less ? 8u : greater ? 4u : 2u) | (xer >> 31);
    return (cr & ~(15u << shift)) | (flags << shift);
}

static inline u32 dr_native_add(u32 left, u32 right, u32 carry, u32* xer,
                               bool record_carry, bool record_overflow) {
    const u64 result = (u64)left + right + carry;
    if (record_carry)
        *xer = (*xer & ~0x20000000u) | ((u32)(result >> 32) << 29);
    if (record_overflow) {
        const s64 value = (s64)(s32)left + (s32)right + carry;
        *xer = (*xer & ~0x40000000u) |
               ((value > INT32_MAX || value < INT32_MIN) ? 0xc0000000u : 0);
    }
    return (u32)result;
}

static inline u32 dr_native_rotate_left(u32 value, unsigned shift) {
    shift &= 31u;
    return (value << shift) | (value >> ((32u-shift) & 31u));
}

static inline u32 dr_native_shift_signed(u32 value, unsigned shift, u32* xer) {
    shift &= 63u;
    const bool negative = (value >> 31) != 0;
    const unsigned amount = shift < 32 ? shift : 31u;
    const u32 discarded = shift < 32 ? value & ((1u << amount)-1u) : value;
    *xer = (*xer & ~0x20000000u) | ((negative && discarded) ? 0x20000000u : 0);
    const u32 fill = negative ? ~0u : 0u;
    return (value >> amount) | (fill ^ (fill >> amount));
}

static inline u32 dr_native_clz(u32 value) {
#if defined(__GNUC__) || defined(__clang__)
    return value ? (u32)__builtin_clz(value) : 32u;
#else
    u32 count = 32u;
    for (; value; value >>= 1)
        --count;
    return count;
#endif
}

static inline u32 dr_native_swap16(u32 value) {
    return ((value & 255u) << 8) | ((value >> 8) & 255u);
}

static inline u32 dr_native_swap32(u32 value) {
    return ((value & 0xffu) << 24) | ((value & 0xff00u) << 8) |
           ((value >> 8) & 0xff00u) | (value >> 24);
}

static inline u32 dr_native_divide(u32 numerator, u32 denominator, bool sign,
                                  bool record_overflow, u32* xer) {
    const bool overflow = denominator == 0 || (sign && numerator == 0x80000000u && denominator == ~0u);
    if (record_overflow)
        *xer = (*xer & ~0x40000000u) | (overflow ? 0xc0000000u : 0);
    if (overflow)
        return sign && (numerator >> 31) ? ~0u : 0u;
    return sign ? (u32)((s32)numerator / (s32)denominator) : numerator / denominator;
}

/* Load a complete scalar without assuming alignment or aliasing. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define DR_NATIVE_BIG_ENDIAN 1
#elif defined(_WIN32) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define DR_NATIVE_BIG_ENDIAN 0
#endif
static inline u32 dr_native_read_be(const u8* memory, unsigned size) {
    if (size == 1)
        return memory[0];
#if defined(DR_NATIVE_BIG_ENDIAN)
    if (size == 2) {
        u16 value;
        memcpy(&value,memory,2);
        return DR_NATIVE_BIG_ENDIAN ? value : dr_native_swap16(value);
    }
    u32 value;
    memcpy(&value,memory,4);
    return DR_NATIVE_BIG_ENDIAN ? value : dr_native_swap32(value);
#else
    if (size == 2)
        return ((u32)memory[0] << 8) | memory[1];
    return ((u32)memory[0] << 24) | ((u32)memory[1] << 16) |
           ((u32)memory[2] << 8) | memory[3];
#endif
}

static inline void dr_native_write_be(u8* memory, unsigned size, u32 value) {
#if defined(DR_NATIVE_BIG_ENDIAN)
    if (size == 2) {
        const u16 converted=(u16)(DR_NATIVE_BIG_ENDIAN ? value : dr_native_swap16(value));
        memcpy(memory,&converted,2);
        return;
    }
    if (size == 4) {
        const u32 converted=DR_NATIVE_BIG_ENDIAN ? value : dr_native_swap32(value);
        memcpy(memory,&converted,4);
        return;
    }
#endif
    for (unsigned i = size; i; --i) {
        memory[i-1] = (u8)value;
        value >>= 8;
    }
}
#undef DR_NATIVE_BIG_ENDIAN

#endif
