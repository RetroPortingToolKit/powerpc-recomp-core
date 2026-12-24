/* SPDX-License-Identifier: MIT */
#include "backend/native_function_abi.h"

#if defined(__GNUC__) || defined(__clang__)
#define DR_NATIVE_SLOW __attribute__((cold,noinline))
#define DR_NATIVE_INLINE static inline __attribute__((always_inline))
#elif defined(_MSC_VER)
#define DR_NATIVE_SLOW __declspec(noinline)
#define DR_NATIVE_INLINE static __forceinline
#else
#define DR_NATIVE_SLOW
#define DR_NATIVE_INLINE static inline
#endif

u8* dr_native_mem1_tagged(const DrNativeCpu* cpu,u32 address,u32 limit) {
    const u8* pages=cpu->memory_pages;
    const u32 first=address>>12;
    const u32 last=(limit-1u)>>12;
    if (dr_native_page_observed(cpu,pages[first],first,address,limit) ||
        (first!=last && dr_native_page_observed(cpu,pages[last],last,address,limit)))
        return NULL;
    return cpu->mem1+address;
}

DR_NATIVE_SLOW u32 dr_native_read_observed(DrNativeCpu* cpu,u32 ea,unsigned bytes,u64 work) {
    const u8* cell=dr_native_mem1(cpu,ea,bytes);
    if (cell)
        return dr_native_read_be(cell,bytes);
    cpu->work=work;
    return cpu->read(cpu,ea,bytes);
}

DR_NATIVE_SLOW void dr_native_write_observed(DrNativeCpu* cpu,u32 ea,unsigned bytes,u32 value,u64 work) {
    u8* cell=cpu->direct_stores ? dr_native_mem1(cpu,ea,bytes) : NULL;
    if (cell) {
        dr_native_write_be(cell,bytes,value);
        return;
    }
    cpu->work=work;
    cpu->write(cpu,ea,bytes,value);
}

/* Keep the six exported helpers out of generated bodies. Within one page
 * an owner bit is a candidate, not evidence that these bytes are owned. */
#ifndef DR_NATIVE_WRITE_ONLY_MASK
#define DR_NATIVE_WRITE_ONLY_MASK 0u
#endif
#if DR_NATIVE_WRITE_BOUNDS
extern bool dr_native_write_overlaps(const DrNativeCpu*,u32,u32,u32);
#endif
static inline bool scalar_observed(const DrNativeCpu* cpu,u8 owners,u32 page,u32 offset,u32 limit) {
#if DR_NATIVE_WRITE_BOUNDS
    if((owners&DR_NATIVE_WRITE_ONLY_MASK) && !dr_native_write_overlaps(cpu,page,offset,limit))
        owners&=(u8)~DR_NATIVE_WRITE_ONLY_MASK;
#endif
    return dr_native_page_observed(cpu,owners,page,offset,limit);
}
/* Optional host observers that never own readable bytes. Never ignore them
 * in a store, a read/write pointer, or a generated stack span. */
static inline u8* dr_native_plain_ram(const DrNativeCpu* cpu,u32 ea,unsigned bytes,u8 ignore) {
    const u32 address=(ea&~DR_NATIVE_ADDRESS_ALIAS)-DR_NATIVE_MEMORY_BASE;
    const u64 limit=(u64)address+bytes;
    if (limit>cpu->mem1_size || (address&4095u)>4096u-bytes)
        return NULL;
    const u8* pages=cpu->memory_pages;
    if (pages) {
        const u32 page=address>>12;
        const u8 owners=pages[page]&~ignore;
        if (owners && scalar_observed(cpu,owners,page,address,(u32)limit))
            return NULL;
    }
    return cpu->mem1+address;
}

/* Resolve exact ownership before deciding whether a scalar has a guest
 * observer. A page with a resident subrange can still contain ordinary RAM. */
DR_NATIVE_INLINE u8* dr_native_resolve_scalar(const DrNativeCpu* cpu,u32 ea,unsigned bytes,u8 ignore) {
    const u32 address=(ea&~DR_NATIVE_ADDRESS_ALIAS)-DR_NATIVE_MEMORY_BASE;
    const u64 end=(u64)address+bytes;
    if (end>cpu->mem1_size)
        return NULL;
    const u8* pages=cpu->memory_pages;
    if (pages) {
        const u32 first=address>>12;
        const u8 owners=pages[first]&~ignore;
        if (owners && scalar_observed(cpu,owners,first,address,(u32)end))
            return NULL;
        if ((address&4095u)>4096u-bytes) {
            const u8 next_owners=pages[first+1]&~ignore;
            if (next_owners && scalar_observed(cpu,next_owners,first+1,address,(u32)end))
                return NULL;
        }
    }
    return cpu->mem1+address;
}

/* Inspect a bounded span without publishing an access. An owner with only
 * a write observer cannot change the bytes returned by a read. Keep every
 * actual read observer, including exact shared and per-page ranges. */
const u8* dr_native_mem1_read_span(const DrNativeCpu* cpu,u32 ea,unsigned bytes) {
    if(!bytes || bytes>4096u)return NULL;
    return dr_native_resolve_scalar(cpu,ea,bytes,DR_NATIVE_WRITE_ONLY_MASK);
}

/* Keep the unflagged path a leaf. A flagged scalar resolves byte ownership
 * once in its width-specific entry, and calls the device only on overlap. */
#define DR_DEFINE_RAM_WIDTH(bits, bytes) \
    static DR_NATIVE_SLOW u32 dr_native_load##bits##_tagged( \
            DrNativeCpu* cpu,u32 ea,u64 work) { \
        const u8* cell=(ea&4095u)>4096u-bytes ? dr_native_resolve_scalar(cpu,ea,bytes,DR_NATIVE_WRITE_ONLY_MASK) : NULL; \
        if (cell) \
            return dr_native_read_be(cell,bytes); \
        cpu->work=work; \
        return cpu->read(cpu,ea,bytes); \
    } \
    static DR_NATIVE_SLOW void dr_native_store##bits##_tagged( \
            DrNativeCpu* cpu,u32 ea,u32 value,u64 work) { \
        u8* cell=cpu->direct_stores && (ea&4095u)>4096u-bytes ? dr_native_resolve_scalar(cpu,ea,bytes,0) : NULL; \
        if (cell) { \
            dr_native_write_be(cell,bytes,value); \
            return; \
        } \
        cpu->work=work; \
        cpu->write(cpu,ea,bytes,value); \
    } \
    u32 dr_native_load##bits(DrNativeCpu* cpu,u32 ea,u64 work) { \
        const u8* cell=dr_native_plain_ram(cpu,ea,bytes,DR_NATIVE_WRITE_ONLY_MASK); \
        return cell ? dr_native_read_be(cell,bytes) : dr_native_load##bits##_tagged(cpu,ea,work); \
    } \
    void dr_native_store##bits(DrNativeCpu* cpu,u32 ea,u32 value,u64 work) { \
        u8* cell=cpu->direct_stores ? dr_native_plain_ram(cpu,ea,bytes,0) : NULL; \
        if (cell) \
            dr_native_write_be(cell,bytes,value); \
        else \
            dr_native_store##bits##_tagged(cpu,ea,value,work); \
    }

DR_DEFINE_RAM_WIDTH(8, 1u)
DR_DEFINE_RAM_WIDTH(16, 2u)
DR_DEFINE_RAM_WIDTH(32, 4u)

#undef DR_DEFINE_RAM_WIDTH
#undef DR_NATIVE_SLOW
#undef DR_NATIVE_INLINE
