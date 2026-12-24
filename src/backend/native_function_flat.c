/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "backend/native_function_flat_abi.h"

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
