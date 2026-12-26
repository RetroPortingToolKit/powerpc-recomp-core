/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend/native_function_flat_abi.h"
#include "backend/native_function_fp.h"
#include "cpu/fp_fused.h"

enum { LINK_PAGES = 1 << 20, LINK_SLOTS = 1024 };

struct DrNativeLinks {
    DrNativeFunction* pages[LINK_PAGES];
    DrNativeFunction empty[LINK_SLOTS];
};

void dr_native_leave(DrNativeCpu* cpu, u8* mem) {
    (void)cpu;
    (void)mem;
}

DrNativeLinks* dr_native_links_create(void) {
    DrNativeLinks* links = malloc(sizeof(*links));
    if (!links)
        return NULL;
    for (size_t i = 0; i < LINK_SLOTS; ++i)
        links->empty[i] = dr_native_leave;
    for (size_t i = 0; i < LINK_PAGES; ++i)
        links->pages[i] = links->empty;
    return links;
}

void dr_native_links_free(DrNativeLinks* links) {
    if (!links)
        return;
    for (size_t i = 0; i < LINK_PAGES; ++i)
        if (links->pages[i] != links->empty)
            free(links->pages[i]);
    free(links);
}

const DrNativeFunction* const* dr_native_links_table(const DrNativeLinks* links) {
    return (const DrNativeFunction* const*)links->pages;
}

/* A page keeps its private block once it has one: another context may hold
 * the old pointer only for the span of one lookup, but never a freed one. */
static bool own_page(DrNativeLinks* links, u32 page) {
    if (links->pages[page] != links->empty)
        return true;
    DrNativeFunction* block = malloc(sizeof(links->empty));
    if (!block)
        return false;
    memcpy(block, links->empty, sizeof(links->empty));
    links->pages[page] = block;
    return true;
}

bool dr_native_links_bind(DrNativeLinks* links, u32 address, DrNativeFunction run) {
    if (address & 3u)
        return false;
    const u32 page = address >> 12;
    if (!run && links->pages[page] == links->empty)
        return true;
    if (!own_page(links, page))
        return false;
    links->pages[page][(address >> 2) & 1023u] = run ? run : dr_native_leave;
    return true;
}

bool dr_native_links_bind_module(DrNativeLinks* links, const DrNativeModule* module) {
    const u32 bias = module->bias ? *module->bias : 0u;
    if (bias & 3u)
        return false;
    /* Every allocation comes first, so a failure leaves no partial module. */
    for (size_t i = 0; i < module->entry_count; ++i)
        if (!own_page(links, (module->entries[i].address + bias) >> 12))
            return false;
    for (size_t i = 0; i < module->entry_count; ++i)
        dr_native_links_bind(links, module->entries[i].address + bias, module->entries[i].run);
    return true;
}

void dr_native_links_unbind_module(DrNativeLinks* links, const DrNativeModule* module) {
    const u32 bias = module->bias ? *module->bias : 0u;
    for (size_t i = 0; i < module->entry_count; ++i)
        dr_native_links_bind(links, module->entries[i].address + bias, NULL);
}

/* --- floating point, for native_function_flat_fp.h ------------------------ */

/* To 25 significant bits, half away from zero, also for a subnormal double. */
f64 dr_native_fp_round_frc(f64 value) {
    const u64 bits = dr_native_float64_bits(value);
    const u64 fraction = bits & 0x000fffffffffffffull;
    u64 keep = 0xfffffffff8000000ull, round = 0x0000000008000000ull;
    if (!(bits & 0x7ff0000000000000ull)) {
        if (!fraction)
            return value;
        unsigned shift = 1;
        for (u64 probe = fraction << 12; !(probe >> 63); probe <<= 1)
            ++shift;
        if (shift >= 28u)
            return value;
        keep = ~((1ull << (27u - shift)) - 1u);
        round >>= shift;
    }
    return dr_native_float64((bits & keep) + (bits & round));
}

/* Every single result that rounding the double sum again might not give. */
f64 dr_native_fp_settle(f64 a, f64 c, f64 addend, f64 sum) {
    if (sum == 0.0 && (a == 0.0 || c == 0.0 || fabs(addend) >= 0x1p-1000))
        return sum; /* the product was exact */
    return dr_fp_fused(a, c, addend, true);
}

f64 dr_native_fp_fused(f64 a, f64 c, f64 addend, bool single) {
    return dr_fp_fused(a, single ? dr_native_fp_round_frc(c) : c, addend, single);
}
