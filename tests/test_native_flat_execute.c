/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Runs the functions that function-native-rpx generated from the synthetic
 * module under a minimal host: loader, base loop and interpreter for what has
 * no translation. Single instructions are compared with integer_reference.h
 * (which the interpreter has to match too), with the exact helpers where the
 * interpreter is less precise, and otherwise with the interpreter.
 *
 * Built with the 4 GiB window, with checked access, and, by FLAT_BIAS, for
 * load addresses that differ from the link addresses. */
#ifndef FLAT_BIAS
#define FLAT_BIAS 0u
#endif
static unsigned char* window;
/* The interpreter reads the same guest memory. */
#include "common/types.h"
#include <string.h>
static unsigned char* guest(u32 address, u32 size);
static unsigned long long guest_read(u32 address, unsigned size) {
    const unsigned char* p = guest(address, size);
    unsigned long long value = 0;
    for (unsigned i = 0; i < size; ++i)
        value = value << 8 | p[i];
    return value;
}
static void guest_write(u32 address, unsigned long long value, unsigned size) {
    unsigned char* p = guest(address, size);
    for (unsigned i = size; i--; value >>= 8)
        p[i] = (unsigned char)value;
}
#define DR_INTERPRETER_READ8(cpu, ea, cia) ((void)(cia), (u8)guest_read(ea, 1))
#define DR_INTERPRETER_READ16(cpu, ea, cia) ((void)(cia), (u16)guest_read(ea, 2))
#define DR_INTERPRETER_READ32(cpu, ea, cia) ((void)(cia), (u32)guest_read(ea, 4))
#define DR_INTERPRETER_READ64(cpu, ea, cia) ((void)(cia), (u64)guest_read(ea, 8))
#define DR_INTERPRETER_WRITE8(cpu, ea, value, cia) ((void)(cia), guest_write(ea, value, 1))
#define DR_INTERPRETER_WRITE16(cpu, ea, value, cia) ((void)(cia), guest_write(ea, value, 2))
#define DR_INTERPRETER_WRITE32(cpu, ea, value, cia) ((void)(cia), guest_write(ea, value, 4))
#define DR_INTERPRETER_WRITE64(cpu, ea, value, cia) ((void)(cia), guest_write(ea, value, 8))
#define DR_INTERPRETER_DCBZ(cpu, ea, cia) ((void)(cia), memset(guest((ea) & ~31u, 32), 0, 32))
#include "native_module.h"
#include "frontend/decoder.h"
#include "backend/ppc_cycles.h"
/* Compiled code has the results of a core built with DOLRECOMP_EXACT_FUSED. */
#if !defined(DR_CPU_EXACT_FUSED) || !DR_CPU_EXACT_FUSED
#error "Link dr_cpu_exact"
#endif
#define DR_INTERPRETER_EXACT_FLOAT
#include <powerpc/interpreter.inc>
#include "rpx_fixture.h"
#include "integer_reference.h"
#include "frontend/container/rpx_module.h"
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#if !DR_NATIVE_CHECKED
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

enum { CODE_SIZE = 0x4000, DATA_SIZE = 0x8000 };
#define DATA_BIAS (FLAT_BIAS ? 0x00300000u : 0u)
#define CODE_BASE (FX_TEXT + FLAT_BIAS)
#define DATA_BASE (FX_RODATA + DATA_BIAS)
#define SCRATCH (DATA_BASE + 0x6000u)
#define STACK (DATA_BASE + 0x5800u)
#define STOP 0xfffffffcu
#define HOST_ADD 0xc0102000u
#define HOST_VALUE (DATA_BASE + 0x5000u)

static const DrNativeModule* const module = &dr_native_module_fixture;
static Fx fx;
static DrNativeLinks* links;
static unsigned services, diverted, interpreted, imported, system_calls;
static u32 service_pc, operation_pc, wpar;
static u64 operation_work;
static int leave_after_import;
static u8* gate_in_import;
static u32 redirected = 1u; /* no instruction has this address */
static unsigned redirects;
static bool leave_in_service;

#if DR_NATIVE_CHECKED
static unsigned char code_memory[CODE_SIZE], data_memory[DATA_SIZE];
static unsigned char* guest(u32 address, u32 size) {
    if (address - CODE_BASE <= CODE_SIZE - size)
        return code_memory + (address - CODE_BASE);
    if (address - DATA_BASE <= DATA_SIZE - size)
        return data_memory + (address - DATA_BASE);
    fprintf(stderr, "guest access outside memory: %08X\n", address);
    abort();
}
u32 dr_native_load8(DrNativeCpu* cpu, u32 ea) { (void)cpu; return (u32)guest_read(ea, 1); }
u32 dr_native_load16(DrNativeCpu* cpu, u32 ea) { (void)cpu; return (u32)guest_read(ea, 2); }
u32 dr_native_load32(DrNativeCpu* cpu, u32 ea) { (void)cpu; return (u32)guest_read(ea, 4); }
void dr_native_store8(DrNativeCpu* cpu, u32 ea, u32 value) { (void)cpu; guest_write(ea, value, 1); }
void dr_native_store16(DrNativeCpu* cpu, u32 ea, u32 value) { (void)cpu; guest_write(ea, value, 2); }
void dr_native_store32(DrNativeCpu* cpu, u32 ea, u32 value) { (void)cpu; guest_write(ea, value, 4); }
static bool map_window(void) { return true; }
#else
/* guest X is window+X, for every X: no alias of 0x02000000 or 0x10000000
 * with GameCube RAM is involved. */
static unsigned char* guest(u32 address, u32 size) { (void)size; return window + address; }
static bool map_window(void) {
#ifdef _WIN32
    window = VirtualAlloc(NULL, (SIZE_T)0x100010000ull, MEM_RESERVE, PAGE_NOACCESS);
    return window && VirtualAlloc(window + CODE_BASE, CODE_SIZE, MEM_COMMIT, PAGE_READWRITE) &&
           VirtualAlloc(window + DATA_BASE, DATA_SIZE, MEM_COMMIT, PAGE_READWRITE);
#else
    void* made = mmap(NULL, (size_t)0x100010000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (made == MAP_FAILED)
        return false;
    window = made;
    /* Host pages may be larger than the guest's. */
    return !mprotect(window + (CODE_BASE & ~0xffffu), 0x10000, PROT_READ | PROT_WRITE) &&
           !mprotect(window + (DATA_BASE & ~0xffffu), 0x10000, PROT_READ | PROT_WRITE);
#endif
}
#endif

#if FLAT_HOST_ATOMICS
#include "backend/native_function_flat_atomic.h"
static unsigned reserved, refused;
static bool reserved_here; /* by the function below, and not by a test that sets the registers */
static u32 reserved_value, other_core; /* what another core stores behind the next load */
u32 dr_native_load_reserved(DrNativeCpu* cpu, u8* mem, u32 ea) {
    (void)mem;
    ++reserved;
    reserved_here = true;
    cpu->state.reserve_addr = ea;
    cpu->state.reserve_valid = true;
    reserved_value = (u32)guest_read(ea, 4);
    if (other_core)
        guest_write(ea, other_core, 4);
    other_core = 0;
    return reserved_value;
}
bool dr_native_store_conditional(DrNativeCpu* cpu, u8* mem, u32 ea, u32 value) {
    (void)mem;
    const bool held = cpu->state.reserve_valid && (!reserved_here || (u32)guest_read(ea, 4) == reserved_value);
    cpu->state.reserve_valid = reserved_here = false;
    refused += !held;
    if (held)
        guest_write(ea, value, 4);
    return held;
}
#endif

/* --- host ------------------------------------------------------------- */

static void service(DrNativeCpu* cpu, u32 pc) {
    ++services;
    service_pc = pc;
    if (cpu->state.pc != pc)
        abort();
    cpu->deadline = cpu->work + 7u;
    if (leave_in_service)
        cpu->state.pc |= DR_NATIVE_LEAVE;
}

static void divert(DrNativeCpu* cpu, u32 pc) {
    ++diverted;
    /* A redirect: the replacement returns 77 to the caller. */
    if (cpu->state.pc != pc)
        abort();
    cpu->state.gpr[3] = 77u;
    cpu->state.pc = cpu->state.lr;
}

static u32 system_operation(DrNativeCpu* cpu, u32 pc, DrNativeSystemOp op, u32 selector, u32 value) {
    ++system_calls;
    operation_pc = pc;
    operation_work = cpu->work;
    if (op == DR_NATIVE_SPR_WRITE && selector == 905u)
        wpar = value;
    if (op == DR_NATIVE_SPR_READ)
        return selector == 905u ? wpar : ppc_mfspr(&cpu->state, (u16)selector, pc);
    return 0;
}

static void host_add(DrNativeCpu* cpu, u8* mem) {
    (void)mem;
    ++imported;
    if (cpu->state.pc != HOST_ADD)
        abort();
    cpu->state.gpr[3] += 100u;
    if (gate_in_import)
        *gate_in_import = 1;
    cpu->state.pc = cpu->state.lr | (leave_after_import ? DR_NATIVE_LEAVE : 0u);
    leave_after_import = 0;
}

static u32 place(u32 address) {
    return address >= FX_RODATA ? address + DATA_BIAS : address + FLAT_BIAS;
}

/* Relocates guest memory as a loader does, by the rules that check_link of
 * test_rpx_module.c names. This is written without rpx_module_link: at the link
 * addresses both have to leave the same bytes. */
static bool relocate(RpxModule* input, const RpxPlan* plan) {
    for (u32 i = 0; i < plan->relocation_count; ++i) {
        const RpxPlanRelocation* r = &plan->relocations[i];
        if (plan->sections[r->section].region == RPX_REGION_LOADER)
            continue;
        const u32 at = place(plan->sections[r->section].original + r->offset);
        u32 value = (u32)r->addend;
        if (r->kind == RPX_R_REL24) {
            /* An import call reaches its thunk already. Nothing in the module
             * is a branch away from an undefined function. */
            if (r->symbol_section < 0)
                continue;
            value += place(r->symbol_value) - at;
            guest_write(at, (guest_read(at, 4) & 0xfc000003u) | (value & 0x03fffffcu), 4);
            continue;
        }
        value += r->import >= 0 ? HOST_VALUE : r->symbol_section < 0 ? r->symbol_value : place(r->symbol_value);
        if (r->kind >= RPX_R_REL16_HA)
            value -= at;
        switch (r->kind) {
        case RPX_R_ADDR32: guest_write(at, value, 4); break;
        case RPX_R_ADDR16_LO: case RPX_R_REL16_LO: guest_write(at, value & 0xffffu, 2); break;
        case RPX_R_ADDR16_HI: case RPX_R_REL16_HI: guest_write(at, value >> 16, 2); break;
        case RPX_R_ADDR16_HA: case RPX_R_REL16_HA: guest_write(at, (value >> 16) + (value >> 15 & 1u), 2); break;
        default: return false;
        }
    }
    if (FLAT_BIAS)
        return true;
    if (!rpx_module_link(input, plan))
        return false;
    for (u32 i = 0; i < plan->relocation_count; ++i) {
        const RpxPlanRelocation* r = &plan->relocations[i];
        const RpxPlanSection* s = &plan->sections[r->section];
        const u32 width = r->kind == RPX_R_ADDR32 || r->kind == RPX_R_REL24 ? 4u : 2u;
        if (s->region != RPX_REGION_LOADER && r->symbol_section >= 0 &&
            memcmp(guest(s->original + r->offset, width), input->sections[s->source].data + r->offset, width)) {
            fprintf(stderr, "relocation at %08X differs between guest memory and the linked module\n", s->original + r->offset);
            return false;
        }
    }
    return true;
}

static bool load_module(const char* path) {
    RpxModule input;
    RpxPlan plan;
    if (!rpx_module_load(&input, path) || !rpx_plan_create(&plan, &input))
        return false;
    for (u32 i = 0; i < plan.section_count; ++i)
        if (plan.sections[i].region != RPX_REGION_LOADER && plan.sections[i].initialized)
            memcpy(guest(place(plan.sections[i].original), plan.sections[i].size),
                   input.sections[plan.sections[i].source].data, plan.sections[i].size);
    const bool relocated = relocate(&input, &plan);
    rpx_plan_free(&plan);
    rpx_module_free(&input);
    if (!relocated)
        return false;
    for (size_t i = 0; i < module->operand_count; ++i) {
        const DrNativeOperand* o = &module->operand_sites[i];
        const u32 value = o->import >= 0 ? HOST_VALUE + o->target :
                          o->import == DR_NATIVE_OPERAND_ABSOLUTE ? o->target : place(o->target);
        module->operands[i] = o->kind == 4 ? value & 0xffffu : o->kind == 5 ? value >> 16 : (value + 0x8000u) >> 16;
        if (module->operands[i] != (guest_read(place(o->site), 4) & 0xffffu)) {
            fprintf(stderr, "operand at %08X differs from the loaded instruction\n", o->site);
            return false;
        }
    }
    for (size_t i = 0; i < module->import_count; ++i)
        if (!module->import_names[i].data) {
            if (strcmp(module->import_names[i].library, "testlib") || strcmp(module->import_names[i].name, "host_add"))
                return false;
            module->imports[i] = (DrNativeImport){host_add, HOST_ADD};
        }
#if FLAT_BIAS
    *module->bias = FLAT_BIAS;
#endif
    guest_write(HOST_VALUE, 0xabcd1234u, 4);
    return true;
}

static const DrNativeEntry* entry_containing(u32 pc) {
    for (size_t i = 0; i < module->entry_count; ++i)
        if (pc - FLAT_BIAS - module->entries[i].address < module->entries[i].size)
            return &module->entries[i];
    return NULL;
}

/* Runs guest memory as it is and no compiled code. */
static bool interpret_only;

/* Dispatches until control reaches STOP or an exception is taken. */
static void run(DrNativeCpu* cpu) {
    while ((cpu->state.pc &= ~3u) != STOP) {
        const u32 pc = cpu->state.pc;
        if (pc == HOST_ADD || pc == place(fx.thunk)) {
            cpu->state.pc = HOST_ADD;
            host_add(cpu, window);
            continue;
        }
        if (pc == redirected) {
            /* The replacement leaves 77 in the registers that were asked for. */
            ++redirects;
            cpu->state.gpr[29] = cpu->state.gpr[30] = cpu->state.gpr[31] = 0x77u;
            cpu->state.pc = cpu->state.lr;
            continue;
        }
        const DrNativeFunction linked = interpret_only ? dr_native_leave : dr_native_linked(cpu, pc);
        if (linked != dr_native_leave) {
            linked(cpu, window);
            if (cpu->state.pc != pc)
                continue;
        }
        const DrNativeEntry* entry = entry_containing(pc);
        /* A gated entry runs as it is in memory. */
        const bool native = entry && !interpret_only && !module->gates[entry - module->entries];
        const DrNativeContinuations* c = native ? entry->continuations : NULL;
        const u64 work = cpu->work;
        for (size_t i = 0; c && i < c->count; ++i)
            if (c->points[i] + FLAT_BIAS == pc) {
                c->run(cpu, window);
                break;
            }
        /* Without progress the instruction is one that compiled code hands over. */
        if (cpu->state.pc != pc || cpu->work != work)
            continue;
        const PPCInst in = ppc_decode((u32)guest_read(pc, 4), pc);
        ++interpreted;
        ++cpu->work;
        if (!dr_ppc_interpret_decoded(&cpu->state, &in))
            abort();
        if (cpu->state.exception)
            return;
    }
}

static DrNativeCpu start(u32 function) {
    DrNativeCpu cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.deadline = UINT64_MAX;
    cpu.links = dr_native_links_table(links);
    cpu.service = service;
    cpu.divert = divert;
    cpu.system = system_operation;
    cpu.state.pc = function + FLAT_BIAS;
    cpu.state.lr = STOP;
    cpu.state.gpr[1] = STACK;
    cpu.state.msr = 0x2000u;
    cpu.state.spr[287] = PPC_ESPRESSO_PVR;
    services = diverted = interpreted = imported = system_calls = redirects = 0;
    return cpu;
}

/* --- control flow ----------------------------------------------------- */

/* Where the polling context last read memory. */
static volatile u32* polling_pc;
static void* write_flag(void* target) {
    const struct timespec wait = {0, 2000000};
    do
        nanosleep(&wait, NULL);
    while (*polling_pc != fx.poll + FLAT_BIAS);
    /* One byte: a host that reads a word in pieces sees 0 or 1, never a part. */
    ((volatile unsigned char*)target)[3] = 1;
    return NULL;
}

#if FLAT_HOST_ATOMICS && !DR_NATIVE_CHECKED
/* Another core on the same double, which is all of one value or all of the other. */
enum { WHOLE_ROUNDS = 200000 };
static const u64 whole[2] = {0x1111111111111111ull, 0x2222222222222222ull};
typedef struct { u64* at; bool store; u32 torn; bool stop; } OtherCore;
static void* other_core_runs(void* of) {
    OtherCore* o = of;
    for (unsigned i = 0; !__atomic_load_n(&o->stop, __ATOMIC_ACQUIRE); i ^= 1u) {
        if (o->store) {
            __atomic_store_n(o->at, whole[i], __ATOMIC_RELAXED);
        } else {
            const u64 seen = __atomic_load_n(o->at, __ATOMIC_RELAXED);
            o->torn += seen != whole[0] && seen != whole[1];
        }
    }
    return NULL;
}
static u32 case_place(u32 word) {
    u32 i = 0;
    while (i < fx.case_count && fx.cases[i] != word)
        ++i;
    return i < fx.case_count ? FX_CASES + i * 8u : 0u;
}
/* lfd f1,16(r10) and stfd f1,16(r10), at a multiple of eight. */
static int whole_doubles(void) {
    const u32 place = SCRATCH + 0x180u;
    for (unsigned store = 0; store < 2; ++store) {
        const u32 function = case_place(FX_D(store ? 54 : 50, 1, 10, 0x10));
        CHECK(function);
        OtherCore other = {.at = (u64*)(void*)guest(place, 8), .store = !store};
        *other.at = whole[0];
        pthread_t thread;
        CHECK(!pthread_create(&thread, NULL, other_core_runs, &other));
        u32 torn = 0;
        for (unsigned i = 0; i < WHOLE_ROUNDS; ++i) {
            DrNativeCpu cpu = start(function);
            cpu.state.gpr[10] = place - 0x10u;
            cpu.state.fpr[1] = dr_native_float64(whole[i & 1u]);
            dr_native_linked(&cpu, function + FLAT_BIAS)(&cpu, window);
            const u64 seen = dr_native_float64_bits(cpu.state.fpr[1]);
            torn += seen != whole[0] && seen != whole[1];
        }
        __atomic_store_n(&other.stop, true, __ATOMIC_RELEASE);
        CHECK(!pthread_join(thread, NULL) && !torn && !other.torn);
    }
    return 0;
}
#endif

static DrNativeCpu start_spill(u32 function) {
    DrNativeCpu cpu = start(function);
    cpu.state.gpr[3] = 5;
    cpu.state.gpr[29] = 0x29u;
    cpu.state.gpr[30] = 0x30u;
    cpu.state.gpr[31] = 0x31u;
    cpu.state.fpr[1] = 8.0;
    cpu.state.fpr[30] = 1.5;
    cpu.state.fpr[31] = -2.25;
    return cpu;
}

static bool spilled(const DrNativeCpu* cpu, u32 r29, f64 f30) {
    return cpu->state.gpr[29] == r29 && cpu->state.gpr[30] == 0x30u && cpu->state.gpr[31] == 0x31u &&
           cpu->state.fpr[30] == f30 && cpu->state.fpr[31] == -2.25 && cpu->state.gpr[1] == STACK;
}

/* A branch to a save or restore helper is an ordinary branch (PowerPC UISA,
 * I-form): the machine executes whatever stands at its target. So a change of
 * the helper, or a redirect of it, holds for every caller although compiled
 * callers contain the helper. The host announces both with the gate. Work is
 * the count of the instructions that the machine would execute. */
static int helpers(void) {
    u8* gates[4];
    const u32 runs[4] = {fx.save_gpr, fx.rest_gpr, fx.save_fpr, fx.rest_fpr};
    for (unsigned i = 0; i < 4; ++i) {
        const DrNativeEntry* entry = entry_containing(fx_helper(runs[i], 29) + FLAT_BIAS);
        CHECK(entry && entry->address == runs[i] && entry->size == 76u);
        gates[i] = &module->gates[entry - module->entries];
    }
    DrNativeCpu cpu = start_spill(fx.spill);
    run(&cpu);
    CHECK(spilled(&cpu, 0x29u, 1.5) && cpu.state.gpr[3] == 105u && cpu.work == 33u && !interpreted);
    CHECK(guest_read(STACK - 12u, 4) == 0x29u && guest_read(STACK - 48u, 8) == 0x3ff8000000000000ull);
    cpu = start_spill(fx.spill_tail);
    run(&cpu);
    CHECK(spilled(&cpu, 0x29u, 1.5) && cpu.work == 12u && !interpreted);
    /* Entered at any register from outside compiled code. */
    guest_write(STACK - 12u, 0, 4);
    cpu = start_spill(fx_helper(fx.save_gpr, 29));
    cpu.state.gpr[11] = STACK;
    run(&cpu);
    CHECK(guest_read(STACK - 12u, 4) == 0x29u && cpu.work == 4u && !interpreted);

    /* A changed instruction: r3 is saved in the place of r29. Only the helper
     * leaves compiled code. */
    const u32 save29 = fx_helper(fx.save_gpr, 29) + FLAT_BIAS, save30 = fx_helper(fx.save_fpr, 30) + FLAT_BIAS;
    const u32 gpr_word = (u32)guest_read(save29, 4), fpr_word = (u32)guest_read(save30, 4);
    guest_write(save29, FX_D(36, 3, 11, 0u - 12u), 4);
    *gates[0] = 1;
    cpu = start_spill(fx.spill);
    run(&cpu);
    CHECK(spilled(&cpu, 5u, 1.5) && cpu.state.gpr[3] == 105u && cpu.work == 33u && interpreted == 4u);
    guest_write(save29, gpr_word, 4);
    *gates[0] = 0;
    /* f1 in the place of f30. */
    guest_write(save30, FX_D(54, 1, 11, 0u - 16u), 4);
    *gates[2] = 1;
    cpu = start_spill(fx.spill);
    run(&cpu);
    CHECK(spilled(&cpu, 0x29u, 8.0) && cpu.work == 33u && interpreted == 3u);
    guest_write(save30, fpr_word, 4);
    *gates[2] = 0;

    /* A redirect, for a call and for a branch that leaves the function. */
    *gates[1] = 1;
    redirected = fx_helper(fx.rest_gpr, 29) + FLAT_BIAS;
    cpu = start_spill(fx.spill);
    run(&cpu);
    CHECK(redirects == 1 && cpu.state.gpr[29] == 0x77u && cpu.state.gpr[31] == 0x77u && cpu.state.gpr[1] == STACK &&
          cpu.state.fpr[30] == 1.5 && cpu.work == 29u && !interpreted);
    redirected = fx_helper(fx.rest_gpr, 30) + FLAT_BIAS;
    cpu = start_spill(fx.spill_tail);
    run(&cpu);
    CHECK(redirects == 1 && cpu.state.gpr[30] == 0x77u && cpu.work == 9u && !interpreted);
    /* A redirect that appears while the caller is live. */
    *gates[1] = 0;
    gate_in_import = gates[1];
    redirected = fx_helper(fx.rest_gpr, 29) + FLAT_BIAS;
    cpu = start_spill(fx.spill);
    run(&cpu);
    CHECK(redirects == 1 && cpu.state.gpr[29] == 0x77u && cpu.work == 29u && !interpreted);
    gate_in_import = NULL;

    /* Conditional branches to a helper, taken and not taken. */
    for (u32 skipped = 0; skipped < 2; ++skipped) {
        *gates[1] = 0;
        cpu = start_spill(fx.spill_if);
        cpu.state.gpr[3] = skipped;
        run(&cpu);
        CHECK(cpu.state.gpr[30] == (skipped ? 9u : 0x30u) && cpu.state.gpr[3] == 2u * skipped && !interpreted);
        CHECK(cpu.work == (skipped ? 9u : 13u));
        *gates[0] = 1;
        cpu = start_spill(fx.spill_if);
        cpu.state.gpr[3] = skipped;
        run(&cpu);
        CHECK(cpu.state.gpr[30] == (skipped ? 9u : 0x30u) && cpu.work == (skipped ? 9u : 13u) && interpreted == (skipped ? 0u : 3u));
        *gates[0] = 0;
        *gates[1] = 1;
        redirected = fx_helper(fx.rest_gpr, 30) + FLAT_BIAS;
        cpu = start_spill(fx.spill_if);
        cpu.state.gpr[3] = skipped;
        run(&cpu);
        CHECK(redirects == 1u - skipped && cpu.state.gpr[30] == (skipped ? 9u : 0x77u) && cpu.work == (skipped ? 9u : 10u));
    }
    *gates[1] = 0;
    redirected = 1u;

    /* With floating point disabled the branch to an FPR helper executes, and
     * the first floating-point instruction there takes the interrupt. SRR0 is
     * the address of that instruction (PowerPC OEA). */
    cpu = start_spill(fx.spill);
    cpu.state.msr = 0;
    run(&cpu);
    CHECK(cpu.state.exception == PPC_EXC_FP_UNAVAILABLE && cpu.state.srr0 == save30 &&
          cpu.state.lr == fx.spill + 24u + FLAT_BIAS);
    /* A changed helper that begins with an integer store gets one further. */
    guest_write(save30, FX_D(36, 3, 11, 0u - 16u), 4);
    guest_write(STACK - 48u, 0, 4);
    *gates[2] = 1;
    cpu = start_spill(fx.spill);
    cpu.state.msr = 0;
    run(&cpu);
    CHECK(cpu.state.exception == PPC_EXC_FP_UNAVAILABLE && cpu.state.srr0 == save30 + 4u &&
          cpu.state.lr == fx.spill + 24u + FLAT_BIAS && guest_read(STACK - 48u, 4) == 5u);
    guest_write(save30, fpr_word, 4);
    *gates[2] = 0;
    *gates[1] = 0;
    cpu = start_spill(fx.spill);
    run(&cpu);
    CHECK(spilled(&cpu, 0x29u, 1.5) && cpu.work == 33u && !interpreted);
    return 0;
}

/* Compiled code does what the relocated instructions in guest memory do. */
static int agreement(void) {
    const u32 functions[] = {
        fx.main, fx.leaf, fx.branch_switch, fx.carry_switch, fx.table_switch, fx.loop, fx.indirect, fx.call_import,
        fx.tail_import, fx.trap, fx.restore_tail, fx.other, fx.stale_call, fx.stale_tail, fx.stale_field,
        fx.stale_switch, fx.loaded_word, fx.spill, fx.spill_tail, fx.spill_if,
        fx.merge, fx.merge_into, fx.merge_call, fx.counted, fx.enter_counted, fx.call_table, fx.rejoin,
    };
    enum { FRAME = 80 };
    const u32 frame = STACK - 64u;
    for (size_t i = 0; i < sizeof(functions) / sizeof(*functions); ++i)
        for (u32 r3 = 0; r3 < 5; ++r3) {
            DrNativeCpu cpu[2];
            unsigned char stack[2][FRAME];
            for (unsigned plain = 0; plain < 2; ++plain) {
                memset(guest(frame, FRAME), 0, FRAME);
                cpu[plain] = start_spill(functions[i]);
                cpu[plain].state.gpr[3] = r3;
                cpu[plain].state.gpr[4] = 50;
                cpu[plain].state.gpr[12] = fx.leaf + FLAT_BIAS;
                interpret_only = plain;
                run(&cpu[plain]);
                interpret_only = false;
                memcpy(stack[plain], guest(frame, FRAME), FRAME);
            }
            const CPUState *a = &cpu[0].state, *b = &cpu[1].state;
            if (a->pc != b->pc || a->cr != b->cr || a->lr != b->lr || a->ctr != b->ctr || a->xer != b->xer ||
                memcmp(a->gpr, b->gpr, sizeof(a->gpr)) || memcmp(a->fpr, b->fpr, sizeof(a->fpr)) ||
                memcmp(stack[0], stack[1], FRAME) || cpu[0].work != cpu[1].work || a->exception || b->exception) {
                fprintf(stderr, "function %08X with r3=%u differs from the code in memory\n", functions[i], r3);
                return 1;
            }
        }
    return 0;
}

/* An entry inside a function takes the whole machine state as it finds it. */
static int inner_entries(void) {
    const u32 head = fx.counted_head + FLAT_BIAS, middle = fx.counted_middle + FLAT_BIAS;
    /* In the middle of the loop, and at its head: the first round of the one
     * adds the carry that the other function left. */
    static const struct { u32 r3, sum; u64 work; f64 total; } ways[] = {{1, 10, 23, 40.0}, {2, 13, 27, 48.0}, {3, 22, 31, 56.0}};
    for (size_t i = 0; i < sizeof(ways) / sizeof(*ways); ++i)
        /* Then with a deadline that runs out at once and in the loop, where the
         * host comes back in later or right away. */
        for (unsigned way = 0; way < 3; ++way) {
            DrNativeCpu cpu = start(fx.enter_counted);
            cpu.state.gpr[3] = ways[i].r3;
            cpu.state.fpr[1] = 8.0;
            if (way)
                cpu.deadline = 0;
            leave_in_service = way == 2;
            run(&cpu);
            leave_in_service = false;
            CHECK(cpu.state.gpr[3] == ways[i].sum && cpu.state.fpr[2] == ways[i].total && !cpu.state.ctr &&
                  !cpu.state.gpr[9] && cpu.work == ways[i].work && !interpreted);
            CHECK(way ? services > 1u && service_pc == head : !services);
        }
    /* The count and the carry straight from the host. */
    for (u32 carry = 0; carry < 2; ++carry) {
        DrNativeCpu cpu = start(fx.counted_middle);
        cpu.state.ctr = 1;
        cpu.state.xer = carry << 29;
        cpu.state.gpr[7] = 100;
        cpu.state.fpr[1] = 0.5;
        cpu.state.fpr[2] = 0.25;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == 100u + carry && cpu.state.fpr[2] == 0.75 && cpu.work == 6u && !interpreted);
    }
    /* Floating point is disabled: the first such instruction behind the entry
     * takes the interrupt, and what ran before it counts. */
    DrNativeCpu cpu = start(fx.counted_middle);
    cpu.state.ctr = 1;
    cpu.state.xer = 1u << 29;
    cpu.state.msr = 0;
    run(&cpu);
    CHECK(cpu.state.exception == PPC_EXC_FP_UNAVAILABLE && cpu.state.srr0 == middle + 4u && cpu.state.gpr[8] == 1u &&
          !(cpu.state.xer >> 29 & 1u) && cpu.state.ctr == 1u);
    return 0;
}

static int control(void) {
    DrNativeCpu cpu = start(fx.main);
    cpu.state.gpr[3] = 1;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 106 && imported == 1 && !interpreted);
    CHECK(cpu.state.gpr[4] == place(FX_DATA) && cpu.state.gpr[5] == 0x1234u); /* lwzu */
    CHECK(cpu.state.gpr[7] == 0xabcd1234u);
    CHECK(cpu.state.gpr[8] == ((place(FX_RODATA) >> 16 << 16) | (place(FX_RODATA) & 0xffffu)));
    CHECK(cpu.state.gpr[1] == STACK && cpu.work == 17u); /* 15 and the leaf's 2 */

    for (u32 i = 0; i < 5; ++i) {
        cpu = start(fx.branch_switch);
        cpu.state.gpr[3] = i;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == (i < 3 ? 10u + 10u * i : 40u) && !interpreted);
        cpu = start(fx.carry_switch);
        cpu.state.gpr[3] = i;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == (i < 3 ? 10u + 10u * i : 40u) && !interpreted);
        cpu = start(fx.table_switch);
        cpu.state.gpr[3] = i;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == (i < 3 ? 11u + 10u * i : 41u) && !interpreted);
        cpu = start(fx.stale_switch);
        cpu.state.gpr[3] = i;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == (i < 3 ? 11u + 10u * i : 41u) && !interpreted);
        cpu = start(fx.call_table);
        cpu.state.gpr[3] = i;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == (i < 3 ? 12u + 10u * i : 42u) && cpu.work == (i < 3 ? 10u : 4u) && !interpreted);
    }

    /* Compiled code goes where the relocations of the module say, as the loaded
     * module does, whatever the fields in the file hold (check_link of
     * test_rpx_module.c has the rules). */
    cpu = start(fx.stale_call);
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 51u && cpu.work == 7u && !interpreted);
    cpu = start(fx.stale_tail);
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 50u && cpu.work == 3u && !interpreted);
    cpu = start(fx.stale_field);
    run(&cpu);
    CHECK(cpu.state.gpr[4] == place(FX_DATA) + 0x9234u && cpu.state.gpr[5] == cpu.state.gpr[4] && !interpreted);
    /* An address in the place of an instruction is another instruction at
     * another load address: 38630001 is addi r3,r3,1, and 3c640001 behind
     * 0x04010000 is addis r3,r4,1. */
    cpu = start(fx.loaded_word);
    cpu.state.gpr[3] = 5;
    cpu.state.gpr[4] = 7;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == (FLAT_BIAS ? 0x10007u : 6u) && cpu.work == 3u && interpreted == (FLAT_BIAS ? 2u : 0u));

    /* Branches into the inside of another function stay compiled, also where
     * its own start does not lead. */
    for (u32 other = 0; other < 2; ++other) {
        cpu = start(fx.merge_into);
        cpu.state.gpr[3] = other;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == (other ? 31u : 22u) && cpu.state.gpr[5] == (other ? 0u : 7u) && cpu.work == 7u && !interpreted);
        cpu = start(fx.merge_call);
        cpu.state.gpr[3] = other;
        run(&cpu);
        CHECK(cpu.state.gpr[3] == (other ? 2u : 43u) && cpu.state.gpr[5] == (other ? 0u : 7u) &&
              cpu.work == (other ? 7u : 11u) && !interpreted);
    }

    CHECK(!inner_entries());

    /* A place that nothing names is reached through the interpreter. From the
     * next return point on it runs compiled, with all that was set there. */
    cpu = start(fx.rejoin);
    cpu.state.gpr[3] = 1;
    cpu.state.gpr[4] = 50;
    cpu.state.gpr[12] = fx.rejoin_case + FLAT_BIAS;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 12u && cpu.state.gpr[4] == 5u && cpu.work == 16u && interpreted == 1u);
    cpu = start(fx.rejoin);
    cpu.state.gpr[4] = 50;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 51u && cpu.work == 9u && !interpreted);

    /* A function that ends without a branch goes on in the next one, without
     * the base loop and through the gate of the next one. */
    const DrNativeEntry* follower = entry_containing(fx.restore + 4u + FLAT_BIAS);
    CHECK(follower && follower->address == fx.restore + 4u);
    for (u8 gated = 0; gated < 2u; ++gated) {
        guest_write(STACK - 12u, 0x29u, 4);
        guest_write(STACK - 8u, 0x30u, 4);
        guest_write(STACK - 4u, 0x31u, 4);
        guest_write(STACK + 4u, STOP, 4);
        module->gates[follower - module->entries] = gated;
        cpu = start(fx.restore);
        cpu.state.gpr[11] = STACK;
        cpu.state.gpr[1] = 0;
        dr_native_linked(&cpu, cpu.state.pc)(&cpu, window);
        CHECK(cpu.state.pc == STOP && cpu.state.gpr[29] == 0x29u && diverted == gated && cpu.work == (gated ? 1u : 7u));
        CHECK(gated ? cpu.state.gpr[3] == 77u && !cpu.state.gpr[30]
                    : cpu.state.gpr[30] == 0x30u && cpu.state.gpr[31] == 0x31u && cpu.state.gpr[1] == STACK);
    }
    module->gates[follower - module->entries] = 0;

    /* The deadline is looked at on entry and at each loop head. */
    cpu = start(fx.loop);
    cpu.state.gpr[4] = 50;
    cpu.deadline = 0;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 50 && cpu.work == 1u + 3u * 50u + 1u && services > 15 &&
          service_pc == fx.loop + 4u + FLAT_BIAS);

    cpu = start(fx.indirect);
    cpu.state.gpr[3] = 1;
    cpu.state.gpr[12] = fx.leaf + FLAT_BIAS;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 7 && !interpreted);
    /* An unbound target unwinds to the base loop, which comes back in at the
     * return point. */
    cpu = start(fx.indirect);
    cpu.state.gpr[3] = 1;
    cpu.state.gpr[12] = HOST_ADD;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 102 && !interpreted && imported == 1);

    cpu = start(fx.call_import);
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 101);
    /* A host that must unwind although the return address matches. */
    cpu = start(fx.call_import);
    leave_after_import = 1;
    cpu.state.pc = fx.call_import + FLAT_BIAS;
    dr_native_linked(&cpu, cpu.state.pc)(&cpu, window);
    CHECK(cpu.state.pc == ((fx.call_import + 8u + FLAT_BIAS) | DR_NATIVE_LEAVE) && cpu.state.gpr[3] == 100);
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 101);
    cpu = start(fx.tail_import);
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 100 && imported == 1);

    /* No translation for one instruction: exact handover, then native code
     * or the interpreter as the host decides. */
    cpu = start(fx.trap);
    dr_native_linked(&cpu, cpu.state.pc)(&cpu, window);
    CHECK(cpu.state.pc == fx.trap + 4u + FLAT_BIAS && cpu.work == 1 && cpu.state.gpr[5] == 1);
    run(&cpu);
    CHECK(cpu.state.gpr[5] == 7 && cpu.work == 4 && interpreted == 3);

    cpu = start(fx.restore_tail);
    cpu.state.gpr[30] = 0x30u;
    cpu.state.gpr[31] = 0x31u;
    run(&cpu);
    CHECK(cpu.state.gpr[30] == 0x30u && cpu.state.gpr[31] == 0x31u && cpu.state.gpr[1] == STACK && cpu.work == 14 && !interpreted);

    /* A branch the loader sets is handed over as it stands. */
    cpu = start(fx.optional);
    dr_native_linked(&cpu, cpu.state.pc)(&cpu, window);
    CHECK(cpu.state.pc == fx.optional + 8u + FLAT_BIAS && cpu.work == 2 && !cpu.state.gpr[4]);

    /* A loop that polls memory ends when another thread writes it, without a
     * service call. The deadline only bounds a failure. */
    const u32 flag = SCRATCH + 0x140u;
    guest_write(flag, 0, 4);
    cpu = start(fx.poll);
    cpu.state.gpr[4] = flag;
    cpu.deadline = 6000000000u;
    polling_pc = &cpu.instruction_pc;
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, write_flag, guest(flag, 4)));
    run(&cpu);
    CHECK(!pthread_join(writer, NULL) && !services && cpu.state.gpr[3] == 1u);

    const u32 word = SCRATCH + 0x100u;
    guest_write(word, 41, 4);
    cpu = start(fx.atomic);
    cpu.state.gpr[4] = word;
    run(&cpu);
    CHECK(guest_read(word, 4) == 42 && !cpu.state.reserve_valid && cpu.state.reserve_addr == word &&
          cpu.instruction_pc == fx.atomic + 8u + FLAT_BIAS);
#if FLAT_HOST_ATOMICS
    reserved = refused = 0;
    /* Another core stores between the two: the loop comes round again. */
    guest_write(word, 41, 4);
    cpu = start(fx.atomic);
    cpu.state.gpr[4] = word;
    other_core = 50;
    run(&cpu);
    CHECK(guest_read(word, 4) == 51 && !cpu.state.reserve_valid && reserved == 2 && refused == 1);
#endif

    memset(guest(SCRATCH, 128), 0xee, 128);
    cpu = start(fx.clear);
    cpu.state.gpr[4] = SCRATCH + 37u;
    run(&cpu);
    CHECK(guest_read(SCRATCH + 28u, 4) == 0xeeeeeeeeu && !guest_read(SCRATCH + 32u, 8) &&
          !guest_read(SCRATCH + 56u, 8) && guest_read(SCRATCH + 64u, 4) == 0xeeeeeeeeu);

    /* Espresso registers from compiled code. */
    cpu = start(fx.spr);
    cpu.state.spr[1007] = 2;
    cpu.state.spr[1011] = 0x1111u;
    cpu.state.gpr[5] = 0x00040004u;
    run(&cpu);
    CHECK(cpu.state.gpr[3] == 2 && cpu.state.gpr[6] == 0x00040004u && cpu.state.gqr[1] == 0x00040004u);
    CHECK(cpu.state.gpr[4] == 0x00040004u && cpu.state.gpr[7] == 0x1111u && !cpu.state.exception);
    CHECK(system_calls == 3 && operation_pc == fx.spr + 20u + FLAT_BIAS && operation_work == 5 && cpu.work == 7);

    /* Gate: a redirect of a function that compiled code calls directly. */
    const u32 leaf = fx.leaf;
    size_t gate = 0;
    while (module->entries[gate].address != leaf)
        ++gate;
    module->gates[gate] = 1;
    cpu = start(fx.main);
    run(&cpu);
    CHECK(diverted == 1 && cpu.state.gpr[3] == 177);
    /* A hook runs the original through its start, which is behind the gate. */
    const DrNativeContinuations* original = module->entries[gate].continuations;
    CHECK(original->count && original->points[0] == leaf);
    cpu = start(fx.leaf);
    cpu.state.gpr[3] = 2;
    original->run(&cpu, window);
    CHECK(!diverted && cpu.state.gpr[3] == 7 && cpu.state.pc == STOP && cpu.work == 2);
    module->gates[gate] = 0;

    dr_native_links_unbind_module(links, module);
    CHECK(dr_native_linked(&cpu, leaf + FLAT_BIAS) == dr_native_leave);
    CHECK(dr_native_links_bind_module(links, module) && !dr_native_links_bind(links, 2, host_add));
    CHECK(dr_native_links_bind(links, 0xfffffffcu, host_add) && dr_native_linked(&cpu, 0xfffffffcu) == host_add);
    CHECK(dr_native_links_bind(links, 0xfffffffcu, NULL) && dr_native_linked(&cpu, 0xfffffffcu) == dr_native_leave);
#if FLAT_BIAS
    CHECK(dr_native_linked(&cpu, leaf) == dr_native_leave);
#else
    /* The GameCube mirrors of a code address are different addresses here. */
    CHECK(dr_native_linked(&cpu, leaf) != dr_native_leave && dr_native_linked(&cpu, leaf ^ 0x40000000u) == dr_native_leave &&
          dr_native_linked(&cpu, leaf | 0x80000000u) == dr_native_leave);
#endif
    return 0;
}

/* --- single instructions ---------------------------------------------- */

static u64 next_random(void) {
    static u64 state = 0x9e3779b97f4a7c15ull;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

static f64 random_float(bool single) {
    static const u64 special[] = {0, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbff8000000000000ull,
        0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000001ull, 0xfff4000000000000ull, 1,
        0x3800000000000000ull, 0x47efffffe0000000ull, 0x41dfffffffc00000ull, 0xc1e0000000000000ull, 0x000fffffffffffffull,
        0x3ff0000010000000ull, 0x3ff0000008000001ull, 0x36a0000000000000ull, 0x0008000000000000ull};
    u64 bits = next_random();
    switch (bits & 7u) {
    case 0: bits = special[(bits >> 8) % (sizeof(special) / sizeof(*special))]; break;
    case 1: case 2: case 3: case 4:
        bits = (bits & 0x800fffffffffffffull) | (u64)(1023 - 12 + (int)((bits >> 52) % 24u)) << 52; break;
    default: break;
    }
    f64 value;
    memcpy(&value, &bits, 8);
    return single ? (f64)(f32)value : value;
}

/* What makes operations invalid or divides by zero, also in the second lane. */
static f64 exceptional_float(void) {
    static const u64 values[] = {0x7ff0000000000000ull, 0xfff0000000000000ull, 0, 0x8000000000000000ull,
        0x3ff0000000000000ull, 0xbff0000000000000ull, 0x7ff4000000000000ull, 0x7ff8000000000001ull, 0x41e0000000000000ull};
    f64 value;
    memcpy(&value, &values[next_random() % (sizeof(values) / sizeof(*values))], 8);
    return value;
}

/* False when the operation leaves its target alone, whatever that held. */
static bool scalar_lane(const CPUState* s, void (*scalar)(CPUState*, u8, u8, u8), f64 a, f64 b, f64* result) {
    f64 seen[2];
    for (unsigned i = 0; i < 2; ++i) {
        CPUState lane = *s;
        lane.fpr[1] = a;
        lane.fpr[2] = b;
        lane.fpr[3] = i ? 1.0 : 2.0;
        scalar(&lane, 3, 1, 2);
        seen[i] = lane.fpr[3];
    }
    *result = seen[0];
    return !memcmp(&seen[0], &seen[1], sizeof(seen[0]));
}

static void scalar_lanes(CPUState* s, void (*scalar)(CPUState*, u8, u8, u8), u8 d, f64 a0, f64 b0, f64 a1, f64 b1) {
    f64 x, y;
    const bool first = scalar_lane(s, scalar, a0, b0, &x), second = scalar_lane(s, scalar, a1, b1, &y);
    if (first && second) {
        s->fpr[d] = x;
        s->ps1[d] = y;
    }
}

/* Expected state: the fixed-point results of integer_reference.h, the exact
 * helpers for the operations that the interpreter rounds more loosely, and
 * the interpreter for the rest. */
static bool reference(CPUState* s, const PPCInst* in) {
    const u8 d = in->rD, a = in->rA, b = in->rB, c = in->rC;
    if (integer_reference(s, in))
        return true;
    switch (in->op) {
    case PPC_OP_FADD: ppc_fadd(s, d, a, b); break;
    case PPC_OP_FSUB: ppc_fsub(s, d, a, b); break;
    case PPC_OP_FMUL: ppc_fmul(s, d, a, c); break;
    case PPC_OP_FDIV: ppc_fdiv(s, d, a, b); break;
    /* Each lane of a pair is the scalar operation. */
    case PPC_OP_PS_ADD: scalar_lanes(s, ppc_fadds, d, s->fpr[a], s->fpr[b], s->ps1[a], s->ps1[b]); break;
    case PPC_OP_PS_SUB: scalar_lanes(s, ppc_fsubs, d, s->fpr[a], s->fpr[b], s->ps1[a], s->ps1[b]); break;
    case PPC_OP_PS_DIV: scalar_lanes(s, ppc_fdivs, d, s->fpr[a], s->fpr[b], s->ps1[a], s->ps1[b]); break;
    case PPC_OP_PS_MUL: scalar_lanes(s, ppc_fmuls, d, s->fpr[a], s->fpr[c], s->ps1[a], s->ps1[c]); break;
    case PPC_OP_PS_MULS0: scalar_lanes(s, ppc_fmuls, d, s->fpr[a], s->fpr[c], s->ps1[a], s->fpr[c]); break;
    case PPC_OP_PS_MULS1: scalar_lanes(s, ppc_fmuls, d, s->fpr[a], s->ps1[c], s->ps1[a], s->ps1[c]); break;
    case PPC_OP_PS_SUM0: case PPC_OP_PS_SUM1: {
        const f64 kept = in->op == PPC_OP_PS_SUM0 ? s->ps1[c] : s->fpr[c];
        f64 sum;
        if (scalar_lane(s, ppc_fadds, s->fpr[a], s->ps1[b], &sum)) {
            s->fpr[d] = in->op == PPC_OP_PS_SUM0 ? sum : kept;
            s->ps1[d] = in->op == PPC_OP_PS_SUM0 ? kept : sum;
        }
        break;
    }
    default:
        return dr_ppc_interpret_decoded(s, in) != 0;
    }
    s->pc = in->address + 4u;
    return true;
}

static u64 bus_read(CPUState* cpu, u32 ea, u8 size) { (void)cpu; return guest_read(ea, size); }
static void bus_write(CPUState* cpu, u32 ea, u64 value, u8 size) { (void)cpu; guest_write(ea, value, size); }

static bool same_float(f64 a, f64 b) { return !memcmp(&a, &b, 8); }

static int compare_case(u32 index, unsigned* left, unsigned long long* compared) {
    const u32 address = FX_CASES + index * 8u + FLAT_BIAS;
    const PPCInst in = ppc_decode(fx.cases[index], address);
    if (in.op == PPC_OP_UNKNOWN) {
        fprintf(stderr, "case %u (%08X) is not an instruction\n", index, fx.cases[index]);
        return 1;
    }
    const bool pair = in.op >= PPC_OP_PS_ADD && in.op <= PPC_OP_PS_SEL;
    const bool reads_status = in.op == PPC_OP_MFFS || in.op == PPC_OP_MCRFS;
    const bool status = in.op == PPC_OP_MTFSF || in.op == PPC_OP_MTFSFI || in.op == PPC_OP_MTFSB0 || in.op == PPC_OP_MTFSB1;
    CPUState scratch = {0};
    const bool integer = integer_reference(&scratch, &in);
    bool leaves = false;
    for (unsigned round = 0; round < 400u + (integer ? INTEGER_EDGE_ROUNDS : 0); ++round) {
        DrNativeCpu cpu = start(address - FLAT_BIAS);
        for (unsigned i = 3; i < 32; ++i) {
            const u64 bits = next_random();
            cpu.state.gpr[i] = bits & 3u ? (u32)(bits >> 32) : (u32)((s64)bits >> 60);
            cpu.state.fpr[i] = random_float(pair && next_random() & 3u);
            cpu.state.ps1[i] = random_float(pair && next_random() & 3u);
        }
        for (unsigned i = 1; i < 3; ++i) {
            cpu.state.fpr[i] = random_float(pair && next_random() & 3u);
            cpu.state.ps1[i] = random_float(pair && next_random() & 3u);
        }
        for (unsigned i = 1; i < 5 && (round & 5u) == 5u; ++i) {
            cpu.state.fpr[i] = exceptional_float();
            cpu.state.ps1[i] = exceptional_float();
        }
        cpu.state.gpr[10] = SCRATCH + 0x40u + (round & 1 ? 0u : 4u * (round & 7u));
        cpu.state.gpr[11] = 4u * ((round >> 3) & 7u);
        cpu.state.cr = (u32)next_random();
        cpu.state.xer = (u32)next_random() & 0xe000007fu;
        cpu.state.ctr = (u32)next_random();
        /* Every mode and enable bit; status bits, which compiled code never sets,
         * only where they are read. */
        cpu.state.fpscr = reads_status ? (u32)next_random() : round & 4u ? (u32)next_random() & 0xffu : 0u;
        cpu.state.reserve_valid = round & 1u;
        cpu.state.reserve_addr = SCRATCH;
        cpu.state.hid2 = PPC_HID2_PSE | PPC_HID2_LSQE;
        cpu.state.external_read = bus_read;
        cpu.state.external_write = bus_write;
        static const u32 types[] = {0, 4, 5, 6, 7, 1};
        for (unsigned i = 0; i < 6; ++i) {
            const u32 half = types[i] | ((u32)next_random() & 0x3fu) << 8;
            cpu.state.gqr[i] = half << 16 | half;
        }
        if (round >= 400)
            integer_edge_operands(&cpu.state, round - 400u);
        u8 before[256], expected_memory[256];
        for (unsigned i = 0; i < sizeof(before); i += 8) {
            const u64 bits = round & 2u ? next_random() : dr_native_float64_bits(random_float(false));
            memcpy(before + i, &bits, 8);
        }
        CPUState expected = cpu.state;
        memcpy(guest(SCRATCH, 256), before, 256);
        if (!reference(&expected, &in))
            return 1;
        memcpy(expected_memory, guest(SCRATCH, 256), 256);
        memcpy(guest(SCRATCH, 256), before, 256);
        const CPUState initial = cpu.state;
        if (in.op >= PPC_OP_FADDS && in.op <= PPC_OP_PS_SEL) {
            /* What the interpreter makes of the instruction, bit for bit. */
            CPUState interpreted_state = cpu.state;
            if (!dr_ppc_interpret_decoded(&interpreted_state, &in) ||
                memcmp(interpreted_state.fpr, expected.fpr, sizeof(expected.fpr)) ||
                memcmp(interpreted_state.ps1, expected.ps1, sizeof(expected.ps1))) {
                fprintf(stderr, "case %u (%08X): the interpreter differs from the reference\n", index, fx.cases[index]);
                return 1;
            }
        }
        if (integer) {
            CPUState interpreted_state = cpu.state;
            if (!dr_ppc_interpret_decoded(&interpreted_state, &in) || !integer_same(&interpreted_state, &expected)) {
                fprintf(stderr, "case %u (%08X): the interpreter differs from the reference\n", index, fx.cases[index]);
                return 1;
            }
        }
        dr_native_linked(&cpu, address)(&cpu, window);
        if (cpu.state.pc == address) {
            /* Handed over: nothing may have happened. */
            CHECK(!cpu.work && !memcmp(guest(SCRATCH, 256), before, 256) &&
                  !memcmp(cpu.state.gpr, initial.gpr, sizeof(initial.gpr)) &&
                  !memcmp(cpu.state.fpr, initial.fpr, sizeof(initial.fpr)));
            leaves = true;
            continue;
        }
        ++*compared;
        const bool link = in.op == PPC_OP_MTSPR && in.spr == 8u;
        bool same = (link || cpu.state.pc == (STOP & ~3u)) && cpu.work == 2 && !expected.exception &&
                    !memcmp(cpu.state.gpr, expected.gpr, sizeof(expected.gpr)) &&
                    cpu.state.xer == expected.xer && cpu.state.ctr == expected.ctr &&
                    cpu.state.cr == expected.cr && !memcmp(guest(SCRATCH, 256), expected_memory, 256) &&
                    cpu.state.reserve_valid == expected.reserve_valid;
        if (status)
            same = same && !((cpu.state.fpscr ^ expected.fpscr) & 0xffu);
        if (in.op == PPC_OP_MCRFS) /* all but the summaries FEX and VX */
            same = same && !((cpu.state.fpscr ^ expected.fpscr) & ~0x60000000u);
        for (unsigned i = 0; i < 32 && same; ++i)
            same = same_float(cpu.state.fpr[i], expected.fpr[i]) && same_float(cpu.state.ps1[i], expected.ps1[i]);
        if (!same) {
            fprintf(stderr, "case %u (%08X, op %d) differs in round %u: pc %08X work %llu cr %08X/%08X xer %08X/%08X "
                            "exception %X fpscr %08X\n", index, fx.cases[index], in.op, round, cpu.state.pc,
                    (unsigned long long)cpu.work, cpu.state.cr, expected.cr, cpu.state.xer, expected.xer,
                    expected.exception, initial.fpscr);
            for (unsigned i = 0; i < 32; ++i) {
                if (cpu.state.gpr[i] != expected.gpr[i])
                    fprintf(stderr, "  r%u %08X, expected %08X\n", i, cpu.state.gpr[i], expected.gpr[i]);
                if (!same_float(cpu.state.fpr[i], expected.fpr[i]) || !same_float(cpu.state.ps1[i], expected.ps1[i]))
                    fprintf(stderr, "  f%u %016llX %016llX, expected %016llX %016llX\n", i,
                            (unsigned long long)dr_native_float64_bits(cpu.state.fpr[i]),
                            (unsigned long long)dr_native_float64_bits(cpu.state.ps1[i]),
                            (unsigned long long)dr_native_float64_bits(expected.fpr[i]),
                            (unsigned long long)dr_native_float64_bits(expected.ps1[i]));
            }
            for (unsigned i = 1; i < 5; ++i)
                fprintf(stderr, "  input f%u %016llX %016llX r%u %08X\n", i,
                        (unsigned long long)dr_native_float64_bits(initial.fpr[i]),
                        (unsigned long long)dr_native_float64_bits(initial.ps1[i]), i + 2, initial.gpr[i + 2]);
            return 1;
        }
    }
    *left += leaves;
    if (leaves && in.op != PPC_OP_PSQ_L && in.op != PPC_OP_PSQ_ST && in.op != PPC_OP_PSQ_LU &&
        in.op != PPC_OP_PSQ_STU && in.op != PPC_OP_PSQ_LX && in.op != PPC_OP_PSQ_STX) {
        fprintf(stderr, "case %u (%08X) has no translation\n", index, fx.cases[index]);
        return 1;
    }
    return 0;
}

/* The hardware cases whose instruction the module contains. */
static int compare_corpus(unsigned* found) {
    for (unsigned v = 0; v < INTEGER_CORPUS_SIZE; ++v)
        for (u32 i = 0; i < fx.case_count; ++i) {
            if (fx.cases[i] != integer_corpus[v].word)
                continue;
            const u32 address = FX_CASES + i * 8u;
            const PPCInst in = ppc_decode(fx.cases[i], address);
            DrNativeCpu cpu = start(address);
            cpu.state.gpr[4] = integer_corpus[v].a;
            cpu.state.gpr[5] = integer_corpus[v].b;
            cpu.state.xer = integer_corpus[v].xer;
            dr_native_linked(&cpu, address + FLAT_BIAS)(&cpu, window);
            if (!integer_vector_holds(&integer_corpus[v], &in, &cpu.state)) {
                fprintf(stderr, "hardware case %u (%08X) differs: xer %08X\n", v, fx.cases[i], cpu.state.xer);
                return 1;
            }
            ++*found;
            break;
        }
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 2)
        return 2;
    fx_build(&fx);
    links = dr_native_links_create();
    if (!links || !map_window()) {
        fprintf(stderr, "cannot reserve the guest window\n");
        return 1;
    }
    CHECK(module->abi == 3u && module->abi == DR_NATIVE_FLAT_ABI_VERSION && module->entry == fx.main && !strcmp(module->name, "fixture"));
    CHECK(module->export_count == 3 && !strcmp(module->exports[1].name, "loop") && module->exports[1].address == fx.loop);
    CHECK(load_module(argv[1]) && dr_native_links_bind_module(links, module));
    CHECK(!control() && !helpers() && !agreement());
#if FLAT_HOST_ATOMICS && !DR_NATIVE_CHECKED
    CHECK(!whole_doubles());
#endif
    unsigned left = 0, failed = 0, hardware = 0;
    CHECK(!compare_corpus(&hardware) && hardware == INTEGER_CORPUS_SIZE);
    unsigned long long compared = 0;
    for (u32 i = 0; i < fx.case_count; ++i)
        failed += (unsigned)compare_case(i, &left, &compared);
    if (failed) {
        fprintf(stderr, "%u of %u instruction cases failed\n", failed, fx.case_count);
        return 1;
    }
    printf("flat ABI (%s, bias %08X): control flow and %u instruction cases, %llu comparisons; %u cases hand over some operands\n",
           DR_NATIVE_CHECKED ? "checked" : "window", FLAT_BIAS, fx.case_count, compared, left);
    dr_native_links_free(links);
    return 0;
}
