/* SPDX-License-Identifier: MIT */
#ifndef DOLRECOMP_NATIVE_FUNCTION_FP_H
#define DOLRECOMP_NATIVE_FUNCTION_FP_H

#include "backend/native_function_abi.h"
#include <math.h>
#include <string.h>

static inline f32 dr_native_float32(u32 bits) {
    f32 value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static inline f64 dr_native_float64(u64 bits) {
    f64 value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static inline u32 dr_native_float32_bits(f32 value) {
    u32 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static inline u64 dr_native_float64_bits(f64 value) {
    u64 bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static inline f64 dr_native_load_double(DrNativeCpu* cpu, const u8* mem, u32 ea, bool checked, u64 work) {
    /* Only coalesce ordinary, same-page storage. Devices and tagged pages
     * can observe the first word before the second is even addressed. */
    const u8* cell=checked ? dr_native_scalar_cell(cpu,ea,8) : mem+dr_native_raw_offset(ea);
    if(cell) {
        const u64 hi=dr_native_read_be(cell,4);
        return dr_native_float64((hi<<32)|dr_native_read_be(cell+4,4));
    }
    const u64 upper=dr_native_memory_read(cpu,mem,ea,4,checked,work);
    const u64 lower=dr_native_memory_read(cpu,mem,ea+4,4,checked,work);
    return dr_native_float64((upper<<32)|lower);
}

static inline void dr_native_store_double(DrNativeCpu* cpu, u8* mem, u32 ea,
                                          f64 value, bool checked, u64 work) {
    const u64 bits=dr_native_float64_bits(value);
    u8* cell=!checked ? mem+dr_native_raw_offset(ea) : cpu->direct_stores ? dr_native_scalar_cell(cpu,ea,8) : NULL;
    if(cell) {
        dr_native_write_be(cell,4,(u32)(bits>>32));
        dr_native_write_be(cell+4,4,(u32)bits);
        return;
    }
    dr_native_memory_write(cpu,mem,ea,4,(u32)(bits>>32),checked,work);
    dr_native_memory_write(cpu,mem,ea+4,4,(u32)bits,checked,work);
}

static inline unsigned dr_native_quant_bytes(DrNativeCpu* cpu, u32 pc, u32 gqr, u32 ea) {
    const unsigned type=gqr&7u;
    if (!type && !(ea&3u))
        return 4;
    if (type>=4)
        return (type&1u) ? 2 : 1;
    dr_native_fault(cpu,pc,ea);
}

static inline int dr_native_quant_scale(u32 half) {
    return (int)(((half>>8)&63u)^32u)-32;
}

/* A signed six-bit scale and its inverse are always representable as
 * normal binary64 powers of two. No math-library call per lane. */
static inline f64 dr_native_quant_factor(int exponent) {
    return dr_native_float64((u64)(1023+exponent)<<52);
}

/* A resolved cell is already a host pointer, whether it came from a
 * mapped EA, a linear stack span, MEM2 or a tagged-page check. Translate
 * guest addresses only when obtaining the cell, never for lane offsets. */
static inline f64 dr_native_quant_decode(u32 raw,u32 gqr) {
    const unsigned kind=gqr&7u;
    if (!kind)
        return dr_native_float32(raw);
    const f64 value=kind==6 ? (s8)raw : kind==7 ? (s16)raw : (s32)raw;
    return (f32)(value*dr_native_quant_factor(-dr_native_quant_scale(gqr)));
}

static inline DrNativeFloat dr_native_quant_load(DrNativeCpu* cpu, const u8* mem,
                                                 u32 pc, u32 ea, u32 gqr, bool one, bool checked, u64 work) {
    const u32 half=gqr>>16;
    const unsigned bytes=dr_native_quant_bytes(cpu,pc,half,ea);
    const u8* cell=checked ? dr_native_scalar_cell(cpu,ea,one?bytes:2*bytes) : mem+dr_native_raw_offset(ea);
    if(cell) {
        if(bytes==4) {
            const f64 a=dr_native_float32(dr_native_read_be(cell,4));
            const f64 b=one ? 1.0 : dr_native_float32(dr_native_read_be(cell+4,4));
            return (DrNativeFloat){{a,b}};
        }
        const f64 a=dr_native_quant_decode(dr_native_read_be(cell,bytes),half);
        const f64 b=one ? 1.0 : dr_native_quant_decode(dr_native_read_be(cell+bytes,bytes),half);
        return (DrNativeFloat){{a,b}};
    }
    const f64 first=dr_native_quant_decode(dr_native_checked_read_kind(cpu,ea,bytes,work,true),half);
    const f64 second=one ? 1.0 : dr_native_quant_decode(dr_native_checked_read_kind(cpu,ea+bytes,bytes,work,true),half);
    return (DrNativeFloat){{first,second}};
}

static inline u32 dr_native_quant_encode(f64 value, unsigned bytes, u32 half) {
    const unsigned type=half&7u;
    if (!type) {
        const u32 bits=dr_native_float32_bits((f32)value);
        const u32 magnitude=bits&0x7fffffffu;
        return magnitude && magnitude<0x00800000u ? 0 : bits;
    }
    const int range=1<<(bytes*8u-(type>=6));
    const int low=type>=6 ? -range : 0;
    const int high=range-1;
    const f64 scaled=value*dr_native_quant_factor(dr_native_quant_scale(half));
    if (isnan(scaled) || scaled>=high)
        return (u32)high;
    if (scaled<=low)
        return (u32)low;
    return (u32)(s32)scaled;
}

#if DR_NATIVE_GUARDED_ADDRESSES
/* A cell already names the first byte of this guest operand. Keep the
 * lane order of the bus path and use the same conversion in both cases.
 * The generator checks the quantization type and alignment up front. */
static inline f64 dr_native_cell_load_double(DrNativeCpu* cpu,const u8* cell,u32 ea,
                                             u32 offset,u64 work) {
    const u64 upper=dr_native_cell_read(cpu,cell,ea,offset,4,work);
    const u32 lower=dr_native_cell_read(cpu,cell,ea,offset+4,4,work);
    return dr_native_float64((upper<<32)|lower);
}
static inline void dr_native_cell_store_double(DrNativeCpu* cpu,u8* cell,u32 ea,
                                               u32 offset,f64 value,u64 work) {
    const u64 bits=dr_native_float64_bits(value);
    dr_native_cell_write(cpu,cell,ea,offset,4,(u32)(bits>>32),work);
    dr_native_cell_write(cpu,cell,ea,offset+4,4,(u32)bits,work);
}
static inline DrNativeFloat dr_native_cell_quant_load(DrNativeCpu* cpu,const u8* cell,
        u32 ea,u32 half,bool one,unsigned bytes,u64 work) {
    if(!cell && cpu->quant_device && (ea&~0x40000000u)-0x80000000u>=cpu->mem1_size)
        *cpu->quant_device+=one ? 1 : 2;
    const u32 a=dr_native_cell_read(cpu,cell,ea,0,bytes,work);
    DrNativeFloat value={{dr_native_quant_decode(a,half),1.0}};
    if(!one) {
        const u32 b=dr_native_cell_read(cpu,cell,ea,bytes,bytes,work);
        value.lane[1]=dr_native_quant_decode(b,half);
    }
    return value;
}
static inline void dr_native_cell_quant_store(DrNativeCpu* cpu,u8* cell,u32 ea,u32 half,
        bool one,unsigned bytes,u64 work,DrNativeFloat source) {
    if(!cell && cpu->quant_device && (ea&~0x40000000u)-0x80000000u>=cpu->mem1_size)
        *cpu->quant_device+=one ? 1 : 2;
    dr_native_cell_write(cpu,cell,ea,0,bytes,dr_native_quant_encode(source.lane[0],bytes,half),work);
    if(!one)
        dr_native_cell_write(cpu,cell,ea,bytes,bytes,dr_native_quant_encode(source.lane[1],bytes,half),work);
}
#endif

static inline void dr_native_quant_store(DrNativeCpu* cpu, u8* mem, u32 pc, u32 ea,
                                         u32 gqr, bool one, bool checked, u64 work, DrNativeFloat source) {
    const unsigned bytes=dr_native_quant_bytes(cpu,pc,gqr,ea);
    u8* cell=!checked ? mem+dr_native_raw_offset(ea) : cpu->direct_stores
        ? dr_native_scalar_cell(cpu,ea,one?bytes:2*bytes) : NULL;
    if(cell) {
        if(bytes==4) {
            dr_native_write_be(cell,4,dr_native_quant_encode(source.lane[0],4,0));
            if(!one)dr_native_write_be(cell+4,4,dr_native_quant_encode(source.lane[1],4,0));
        } else {
            dr_native_write_be(cell,bytes,dr_native_quant_encode(source.lane[0],bytes,gqr));
            if(!one)dr_native_write_be(cell+bytes,bytes,dr_native_quant_encode(source.lane[1],bytes,gqr));
        }
        return;
    }
    for(unsigned i=0;i<(one?1u:2u);++i) {
        const u32 value=dr_native_quant_encode(source.lane[i],bytes,gqr);
        if(checked)dr_native_checked_write_kind(cpu,ea+i*bytes,bytes,value,work,true);
        else dr_native_write_be(mem+dr_native_raw_offset(ea)+i*bytes,bytes,value);
    }
}

static inline u32 dr_native_fp_cr(u32 cr, unsigned field, f64 a, f64 b) {
    const unsigned shift=28u-4u*field;
    const u32 flags=isnan(a)||isnan(b) ? 1u : a<b ? 8u : a>b ? 4u : 2u;
    return (cr&~(15u<<shift)) | (flags<<shift);
}

static inline f64 dr_native_fp_integer(f64 value, bool truncate) {
    const f64 whole=truncate ? trunc(value) : nearbyint(value);
    const s32 result=isnan(whole) || whole<=INT32_MIN ? INT32_MIN
                    : whole>=INT32_MAX ? INT32_MAX : (s32)whole;
    return dr_native_float64(0xfff8000000000000ull | (u32)result);
}

#endif
