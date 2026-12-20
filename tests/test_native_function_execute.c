/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <setjmp.h>
#include "backend/native_function_fp.h"

void dr_native_80003100(DrNativeCpu*, u8*);
void dr_native_80003200(DrNativeCpu*, u8*);
void dr_native_80003300(DrNativeCpu*, u8*);
void dr_native_80003400(DrNativeCpu*, u8*);
void dr_native_80003500(DrNativeCpu*, u8*);
void dr_native_80003600(DrNativeCpu*, u8*);
void dr_native_80003700(DrNativeCpu*, u8*);
void dr_native_80003900(DrNativeCpu*, u8*);
void dr_native_80003B00(DrNativeCpu*, u8*);
void dr_native_80003E00(DrNativeCpu*, u8*);
void dr_native_C1003000(DrNativeCpu*, u8*);
void dr_native_80004100(DrNativeCpu*, u8*);
void dr_native_80004200(DrNativeCpu*, u8*);
void dr_native_80004300(DrNativeCpu*, u8*);
void dr_native_80005100(DrNativeCpu*, u8*);
void dr_native_80005200(DrNativeCpu*, u8*);
void dr_native_80005300(DrNativeCpu*, u8*);
extern const DrNativeContinuations dr_native_continuations_80003100;
extern const DrNativeContinuations dr_native_continuations_80003200;
extern const DrNativeContinuations dr_native_continuations_80005100;

static jmp_buf rejected_entry;
static void reject_entry(DrNativeCpu* cpu,u32 pc) {
    if(pc!=0x80003300u || cpu->instructions || cpu->frame)abort();
    longjmp(rejected_entry,1);
}
static bool native_entry_guard(void) {
    DrNativeCpu cpu={.deadline=UINT64_MAX,.enter=reject_entry};
    cpu.gpr[3]=0x13579bdfu;
    if(setjmp(rejected_entry)==0){dr_native_80003300(&cpu,NULL);return false;}
    return !cpu.instructions && !cpu.frame && cpu.gpr[3]==0x13579bdfu;
}

static void service(DrNativeCpu* cpu, u32 pc) {
    unsigned* calls = cpu->host;
    if (pc != 0x80003100 && pc != 0x80003108 && pc != 0x80003200)
        abort();
    ++*calls;
    cpu->deadline += 7;
}

static void observe_entry(DrNativeCpu* cpu, u32 pc) {
    if (pc != 0x80003500u)
        abort();
    cpu->gpr[7]++;
}

static u32 return_interrupt(DrNativeCpu* cpu, u32 pc, DrNativeSystemOp op,
                            u32 selector, u32 value) {
    if(op==DR_NATIVE_MSR_READ)return 0x2000u;
    if (pc != 0x80003700u || op != DR_NATIVE_RFI || selector || value)
        abort();
    return cpu->gpr[6];
}

static u32 observed_memory_read(DrNativeCpu* cpu, u32 address, unsigned bytes) {
    if (address != 0x80000fffu || bytes != 2u || cpu->work != 17u)
        abort();
    cpu->deadline -= 3;
    return 0xcafeu;
}

static u32 boundary_read(DrNativeCpu* cpu,u32 ea,unsigned bytes) {
    if ((ea!=0x80439920u && ea!=0x8043991eu && ea!=0x80439ffeu) ||
        bytes!=4u || cpu->work!=37u)abort();
    ++cpu->deadline;
    return 0xabcdu;
}
static void boundary_write(DrNativeCpu* cpu,u32 ea,unsigned bytes,u32 value) {
    if (value!=0xabcdu) abort();
    (void)boundary_read(cpu,ea,bytes);
}
static bool scalar_owner_edge(void) {
    static u8 ram[0x43b000], flags[0x43b];
    static u64 limits[0x43b];
    flags[0x439]=flags[0x43a]=1;
    limits[0x439]=((u64)0x439940<<32)|0x439920;
    limits[0x43a]=((u64)0x43a010<<32)|0x43a000;
    DrNativeCpu cpu={.mem1=ram,.mem1_size=sizeof(ram),.memory_pages=flags,
        .mem1_page_ranges=limits,.mem1_page_range_flag=1,.direct_stores=true,
        .read=boundary_read,.write=boundary_write};
    dr_native_store32(&cpu,0xc043990cu,0x87654321u,37);
    if(dr_native_load32(&cpu,0x8043990cu,37)!=0x87654321u || cpu.work)return false;
    const u32 at[]={0x80439920u,0x8043991eu,0x80439ffeu};
    for(unsigned i=0;i<3;i++) {
        dr_native_store32(&cpu,at[i],0xabcdu,37);
        if(dr_native_load32(&cpu,at[i],37)!=0xabcdu)return false;
    }
    return cpu.deadline==6;
}

static bool native_mem1_access(void) {
    if (!scalar_owner_edge())return false;
    enum { PAGE_RANGE=1, SHARED_RANGE=2, UNKNOWN_OWNER=4 };
    u8 memory[8192] = {0};
    u8 pages[2] = {0, PAGE_RANGE};
    const u64 ranges[2] = {(UINT64_C(0x20)<<32)|0x10u, (UINT64_C(0x1020)<<32)|0x1000u};
    u64 shared = (UINT64_C(0x90)<<32)|0x60u;
    DrNativeCpu cpu = {.mem1 = memory, .mem1_size = sizeof(memory),
                      .memory_pages = pages, .direct_stores = true,
                      .mem1_page_ranges = ranges, .mem1_page_range_flag = PAGE_RANGE,
                      .mem1_shared_range = &shared, .mem1_shared_range_flag = SHARED_RANGE,
                      .read = observed_memory_read};
    cpu.deadline = 27;
    dr_native_memory_write(&cpu, NULL, 0xc0000004u, 4u, 0x12345678u, true, 17u);
    if (dr_native_memory_read(&cpu, NULL, 0x80000004u, 4u, true, 17u) != 0x12345678u ||
        cpu.deadline != 27 || cpu.work != 0)
        return false;
    dr_native_memory_write(&cpu, NULL, 0x80000027u, 1u, 0x12f4u, true, 17u);
    dr_native_memory_write(&cpu, NULL, 0xc0000029u, 2u, 0x12a9e7u, true, 17u);
    dr_native_memory_write(&cpu, NULL, 0x8000002bu, 4u, 0xc3715d2fu, true, 17u);
    static const u8 expected[] = {0xf4, 0, 0xa9, 0xe7, 0xc3, 0x71, 0x5d, 0x2f};
    if (memcmp(memory + 0x27u, expected, sizeof(expected)) ||
        dr_native_memory_read(&cpu, NULL, 0xc0000027u, 1u, true, 17u) != 0xf4u ||
        dr_native_memory_read(&cpu, NULL, 0x80000029u, 2u, true, 17u) != 0xa9e7u ||
        dr_native_memory_read(&cpu, NULL, 0xc000002bu, 4u, true, 17u) != 0xc3715d2fu ||
        cpu.deadline != 27 || cpu.work != 0)
        return false;
    pages[0] = PAGE_RANGE|SHARED_RANGE;
    if (dr_native_mem1(&cpu, 0x80000010u, 1u) != NULL ||
        dr_native_mem1(&cpu, 0x80000060u, 4u) != NULL ||
        dr_native_mem1(&cpu, 0x80000020u, 4u) != memory + 0x20u ||
        dr_native_mem1(&cpu, 0x80001020u, 4u) != memory + 0x1020u)
        return false;
    dr_native_memory_write(&cpu, NULL, 0xc0001021u, 4u, 0xabcdef01u, true, 19u);
    if (dr_native_memory_read(&cpu, NULL, 0x80001021u, 4u, true, 19u) != 0xabcdef01u ||
        cpu.deadline != 27 || cpu.work != 0)
        return false;
    shared = 0;
    if (dr_native_mem1(&cpu, 0xc0000060u, 4u) != memory + 0x60u)
        return false;
    pages[0] = UNKNOWN_OWNER;
    if (dr_native_mem1(&cpu, 0x80000060u, 4u) != NULL)
        return false;
    pages[0] = 0;
    return dr_native_memory_read(&cpu, NULL, 0x80000fffu, 2u, true, 17u) == 0xcafeu && cpu.deadline == 24;
}

static u32 observed_double_read(DrNativeCpu* cpu,u32 ea,unsigned bytes) {
    if (ea!=0x80001000u || bytes!=4u || cpu->work!=17u)
        abort();
    cpu->deadline-=3;
    return 1u;
}

static void observed_double_write(DrNativeCpu* cpu,u32 ea,unsigned bytes,u32 value) {
    if (ea!=0x80001000u || bytes!=4u || value!=2u || cpu->work!=17u)
        abort();
    if (dr_native_read_be(cpu->mem1+0xffcu,4)!=0x40140000u)
        abort();
    cpu->deadline-=2;
}

static bool native_double_access(void) {
    u8 memory[8192]={0};
    u8 pages[2]={0};
    const u64 ranges[2]={0,(UINT64_C(0x1004)<<32)|0x1000u};
    DrNativeCpu cpu={.mem1=memory,.mem1_size=sizeof(memory),.memory_pages=pages,
        .mem1_page_ranges=ranges,.mem1_page_range_flag=1,.direct_stores=true,
        .read=observed_double_read,.write=observed_double_write};
    cpu.deadline=27;
    dr_native_store_double(&cpu,NULL,0x80000ffcu,5.0,true,17);
    if (dr_native_load_double(&cpu,NULL,0x80000ffcu,true,17)!=5.0 || cpu.deadline!=27)
        return false;
    pages[1]=1;
    if (dr_native_float64_bits(dr_native_load_double(&cpu,NULL,0x80000ffcu,true,17))
            !=UINT64_C(0x4014000000000001) || cpu.deadline!=24)
        return false;
    dr_native_write_be(memory+0xffcu,4,0);
    dr_native_store_double(&cpu,NULL,0x80000ffcu,dr_native_float64(UINT64_C(0x4014000000000002)),
                           true,17);
    return cpu.deadline==22 && dr_native_read_be(memory+0x1000u,4)==0;
}

typedef struct {
    unsigned reads, services;
    u64 first_work;
} DeadlineObservation;

static void service_shortened_deadline(DrNativeCpu* cpu,u32 pc) {
    DeadlineObservation* state=cpu->host;
    if(pc!=0x80003b00u || state->reads!=1u || state->services ||
       cpu->work!=state->first_work || cpu->deadline!=cpu->work)
        abort();
    ++state->services;
    cpu->deadline=cpu->work+64u;
}

static u32 shorten_deadline_on_read(DrNativeCpu* cpu,u32 address,unsigned bytes) {
    DeadlineObservation* state=cpu->host;
    if(address!=0xcc008000u || bytes!=4u || state->reads!=state->services)
        abort();
    const u64 charged=cpu->work;
    dr_native_publish_frame(cpu);
    if(!cpu->frame || cpu->instruction_pc!=0x80003b00u ||
       cpu->gpr[4]!=2u-state->reads || cpu->instructions!=1u+4u*state->reads)abort();
    cpu->work=charged;
    if(!state->reads) {
        state->first_work=cpu->work;
        cpu->deadline=cpu->work;
    } else if(cpu->work<=state->first_work) {
        abort();
    }
    return ++state->reads;
}

static bool native_observed_deadline(void) {
    DeadlineObservation state={0};
    DrNativeCpu cpu={.deadline=64u,.service=service_shortened_deadline,
        .read=shorten_deadline_on_read,.host=&state};
    cpu.gpr[3]=0xcc008000u;
    cpu.gpr[4]=2u;
    dr_native_80003B00(&cpu,NULL);
    return state.reads==2u && state.services==1u && cpu.gpr[5]==2u && cpu.instructions==9u && !cpu.frame;
}

static void observe_register_merge(DrNativeCpu* cpu,u32 pc) {
    const u32* expected=cpu->host;
    if(pc!=0x80004000u || cpu->gpr[4]!=*expected || cpu->gpr[7]!=17u || cpu->gpr[8]!=31u)
        abort();
    cpu->gpr[8]=100u;
}

static bool native_register_merge(void) {
    for(u32 skip=0;skip<2;++skip) {
        u32 expected=5u+(skip ? 0u : 9u);
        DrNativeCpu cpu={.deadline=256,.observe_entry=observe_register_merge,.host=&expected};
        cpu.gpr[3]=skip;
        cpu.gpr[8]=31u;
        dr_native_80003E00(&cpu,NULL);
        if(cpu.gpr[3]!=expected+100u || cpu.gpr[8]!=100u)
            return false;
    }
    return true;
}

typedef struct {
    void* continuation;
    unsigned saves,resumes;
    u32 nonvolatile_gpr[18];
    DrNativeFloat nonvolatile_fpr[18];
} ResumeProbe;

static void save_probe(DrNativeCpu* cpu,u32 context,u32 pc,void* continuation,const u32* registers) {
    ResumeProbe* probe=cpu->host;
    if(context!=(u32)-5 || pc!=0x8000410cu || !continuation || registers[14]!=0x1234u ||
       cpu->nonvolatile_fpr[0].lane[0]!=1.25 || cpu->nonvolatile_fpr[0].lane[1]!=-2.5) {
        fprintf(stderr,"bad scheduler save: context=%08x pc=%08x r14=%08x\n",context,pc,registers[14]);
        abort();
    }
    for(unsigned i=15;i<32;++i)
        if(registers[i]!=0xabcd0000u+i || cpu->nonvolatile_fpr[i-14].lane[1]!=i+0.5)abort();
    ++probe->saves;
    probe->continuation=continuation;
    memcpy(probe->nonvolatile_gpr,registers+14,sizeof(probe->nonvolatile_gpr));
    memcpy(probe->nonvolatile_fpr,cpu->nonvolatile_fpr,sizeof(probe->nonvolatile_fpr));
}

static u32 resume_probe(DrNativeCpu* cpu,u32 pc,DrNativeSystemOp op,u32 selector,u32 value) {
    if(op==DR_NATIVE_MSR_READ)return 0x2000u;
    ResumeProbe* probe=cpu->host;
    if(pc!=0x80003700u || op!=DR_NATIVE_RFI || selector || value || !probe->continuation) {
        fprintf(stderr,"bad scheduler resume: pc=%08x op=%u saved=%d\n",pc,(unsigned)op,probe->continuation!=NULL);
        abort();
    }
    if(cpu->nonvolatile_gpr[0]!=0x6789u ||
       cpu->nonvolatile_fpr[0].lane[0]!=9.5 || cpu->nonvolatile_fpr[0].lane[1]!=17.75)
        abort();
    /* ABI 3 reloads the host-owned bank, rather than old C-local snapshots. */
    memcpy(cpu->nonvolatile_gpr,probe->nonvolatile_gpr,sizeof(probe->nonvolatile_gpr));
    memcpy(cpu->nonvolatile_fpr,probe->nonvolatile_fpr,sizeof(probe->nonvolatile_fpr));
    cpu->resume=probe->continuation;
    probe->continuation=NULL;
    return 0;
}

static void resume_landed_probe(DrNativeCpu* cpu) {
    ResumeProbe* probe=cpu->host;
    if(cpu->resume)abort();
    ++probe->resumes;
}

static bool native_scheduler_resume(void) {
    ResumeProbe probe={0};
    DrNativeCpu cpu={.deadline=UINT64_MAX,.thread_save=save_probe,.system=resume_probe,
                     .resume_landed=resume_landed_probe,.host=&probe};
    cpu.gpr[3]=(u32)-5;
    for(unsigned i=15;i<32;++i) {
        cpu.nonvolatile_gpr[i-14]=0xabcd0000u+i;
        cpu.nonvolatile_fpr[i-14].lane[1]=i+0.5;
    }
    cpu.fpr[1]=(DrNativeFloat){{1.25,-2.5}};
    cpu.fpr[2]=(DrNativeFloat){{9.5,17.75}};
    dr_native_80004100(&cpu,NULL);
    return cpu.gpr[3]==0x1234 && cpu.gpr[7]==0 &&
        cpu.fpr[3].lane[0]==1.25 && cpu.fpr[3].lane[1]==-2.5 && !cpu.resume &&
        !probe.continuation && probe.saves==1 && probe.resumes==1;
}

typedef struct {jmp_buf exit;u32 msr,site;unsigned reads,misses;} FpuProbe;
static u32 fpu_system(DrNativeCpu* cpu,u32 pc,DrNativeSystemOp op,u32 selector,u32 value) {
    FpuProbe* probe=cpu->host;(void)pc;(void)selector;
    if(op==DR_NATIVE_MSR_READ){++probe->reads;return probe->msr;}
    if(op==DR_NATIVE_MSR_WRITE){probe->msr=value;return 0;}
    abort();
}
static void fpu_miss(DrNativeCpu* cpu,u32 site,u32 target,DrNativeMiss reason) {
    FpuProbe* probe=cpu->host;
    if(site!=target || reason!=DR_NATIVE_MISS_FP_STATE)abort();
    probe->site=site;++probe->misses;
    cpu->frame=NULL;
    longjmp(probe->exit,1);
}
static bool native_fpu_state(void) {
    /* Static storage remains defined after the generated stack is unwound. */
    static FpuProbe probe;static DrNativeCpu cpu;
    memset(&probe,0,sizeof(probe));
    cpu=(DrNativeCpu){.deadline=UINT64_MAX,.system=fpu_system,.host=&probe};
    u8 ram[64]={0};dr_native_80003100(&cpu,ram);
    if(probe.reads || cpu.instructions!=28u)return false; /* Integer code needs no FP enable. */
    for(unsigned scenario=0;scenario<3;++scenario) {
        memset(&probe,0,sizeof(probe));probe.msr=scenario ? 0x2000u : 0;
        cpu=(DrNativeCpu){.deadline=UINT64_MAX,.system=fpu_system,.fallback=fpu_miss,.host=&probe};
        cpu.gpr[3]=scenario==2 ? 0x2000u : 0;
        cpu.nonvolatile_gpr[17]=0x76543210u;
        cpu.nonvolatile_fpr[17].lane[1]=-22.25;
        cpu.fpr[1]=(DrNativeFloat){{1.25,-2.5}};
        cpu.fpr[3]=(DrNativeFloat){{-3.0,-4.0}};
        cpu.nonvolatile_fpr[0]=(DrNativeFloat){{7.0,8.0}};
        if(setjmp(probe.exit)==0) {
            dr_native_80004200(&cpu,NULL);
            if(scenario!=2)return false;
        } else if(scenario==2)return false;
        const unsigned expected=scenario==0 ? 1u : scenario==1 ? 4u : 6u;
        if(cpu.instructions!=expected || cpu.frame || probe.reads!=(scenario ? 2u : 1u) ||
           probe.misses!=(scenario==2 ? 0u : 1u) || cpu.gpr[4]!=(scenario ? 8u : 7u))return false;
        if(cpu.nonvolatile_gpr[17]!=0x76543210u || cpu.nonvolatile_fpr[17].lane[1]!=-22.25)return false;
        if(scenario!=2 && probe.site!=0x80004200u+(scenario ? 16u : 4u))return false;
        if(cpu.nonvolatile_fpr[0].lane[0]!=(scenario ? 1.25 : 7.0) ||
           cpu.nonvolatile_fpr[0].lane[1]!=(scenario ? -2.5 : 8.0))return false;
        if(cpu.fpr[3].lane[0]!=(scenario==2 ? 1.25 : -3.0) ||
           cpu.fpr[3].lane[1]!=(scenario==2 ? -2.5 : -4.0))return false;
    }
    return true;
}

static jmp_buf published_target_exit;
static u64 target_before,target_after;
static void published_target_miss(DrNativeCpu* cpu,u32 site,u32 target,DrNativeMiss reason) {
    if(reason!=DR_NATIVE_MISS_TARGET ||
       !((site==0x80004304u && target==site) || (site==0x80003304u && target==0x90008000u))) {
        fprintf(stderr,"unexpected published miss site=%08x target=%08x reason=%u\n",site,target,(unsigned)reason);
        abort();
    }
    target_before=cpu->work;
    dr_native_publish_frame(cpu); /* The production host now does this on every miss. */
    target_after=cpu->work;cpu->frame=NULL;
    longjmp(published_target_exit,1);
}
static bool native_published_target(void) {
    static DrNativeCpu cpu;
    for(volatile unsigned branch=0;branch<2;++branch) {
        cpu=(DrNativeCpu){.deadline=UINT64_MAX,.fallback=published_target_miss};
        cpu.gpr[3]=branch ? 0x90008000u : 110u;
        if(setjmp(published_target_exit)==0) {
            if(branch)dr_native_80003300(&cpu,NULL);else dr_native_80004300(&cpu,NULL);
            return false;
        }
        if(!target_before || target_before!=target_after || cpu.instructions!=(branch ? 2u : 1u) ||
           (!branch && cpu.gpr[3]!=111u))return false;
    }
    return true;
}

/* Resume both at a back edge before the call and at its return. */
static bool native_continuation(void) {
    const DrNativeContinuations* loop=&dr_native_continuations_80003100;
    if(!loop->run || loop->count!=2u || loop->points[1]!=0x8000310Cu ||
       dr_native_continuations_80003200.count || dr_native_continuations_80003200.run)
        return false;
    for(unsigned lean=0;lean<2;++lean) {
        const DrNativeContinuations* set=lean ? &dr_native_continuations_80005100 : loop;
        const u32 base=lean ? 0x80005100u : 0x80003100u;
        if(!set->run || set->count!=2u || set->points[0]!=base+8u || set->points[1]!=base+12u)return false;
        for(unsigned i=0;i<2;++i) {
            u8 ram[64]={0};
            DrNativeCpu cpu={.deadline=UINT64_MAX};
            cpu.gpr[3]=10u;cpu.gpr[4]=2u;
            cpu.continue_pc=set->points[i];
            set->run(&cpu,ram);
            const u32 expected=i ? 15u : 20u;
            if(cpu.continue_pc || cpu.gpr[3]!=expected || cpu.gpr[4]!=0u ||
               dr_native_read_be(ram+24,4)!=expected || cpu.frame ||
               cpu.instructions!=(lean ? (i ? 2u : 4u) : (i ? 11u : 14u)))return false;
        }
    }
    return true;
}

static bool native_lean_body(void) {
    u8 ram[64]={0};
    DrNativeCpu cpu={.deadline=UINT64_MAX};
    dr_native_80005100(&cpu,ram);
    /* The full-state callee still counts its own instructions. */
    return cpu.gpr[3]==20u && dr_native_read_be(ram+24,4)==20u && !cpu.frame && cpu.instructions==8u;
}

typedef struct {u32 msr;unsigned deliveries,misses;u32 site;jmp_buf exit;} FpuDelivery;
static u32 delivery_system(DrNativeCpu* cpu,u32 pc,DrNativeSystemOp op,u32 selector,u32 value) {
    FpuDelivery* probe=cpu->host;(void)pc;(void)selector;
    if(op==DR_NATIVE_MSR_READ)return probe->msr;
    if(op==DR_NATIVE_MSR_WRITE){probe->msr=value;return 0;}
    abort();
}
static bool deliver_fpu(DrNativeCpu* cpu,u32 pc) {
    FpuDelivery* probe=cpu->host;
    const u32 expected=(cpu->gpr[4]==7u) ? 0x80004204u : 0x80004210u;
    const u32 lean_expected=expected+0x1000u;
    if((pc!=expected && pc!=lean_expected) || probe->msr&0x2000u || cpu->unretired)abort();
    if(!probe->deliveries)cpu->fpr[1]=(DrNativeFloat){{9.0,10.0}}; /* the handler's FPU load */
    ++probe->deliveries;
    probe->msr|=0x2000u;
    return true;
}
static void delivery_miss(DrNativeCpu* cpu,u32 site,u32 target,DrNativeMiss reason) {
    FpuDelivery* probe=cpu->host;(void)target;
    if(reason!=DR_NATIVE_MISS_FP_STATE)abort();
    probe->site=site;++probe->misses;
    longjmp(probe->exit,1);
}
static bool native_fpu_delivery(void) {
    static FpuDelivery probe;static DrNativeCpu cpu;
    for(unsigned lean=0;lean<2;++lean) {
        memset(&probe,0,sizeof(probe));
        /* The lean pass reads FP availability from the live MSR, not a call. */
        cpu=(DrNativeCpu){.deadline=UINT64_MAX,.system=delivery_system,.fp_unavailable=deliver_fpu,.host=&probe,
                          .msr=lean ? &probe.msr : NULL};
        cpu.fpr[1]=(DrNativeFloat){{1.25,-2.5}};
        if(lean)dr_native_80005200(&cpu,NULL);else dr_native_80004200(&cpu,NULL);
        if(probe.deliveries!=2u || probe.misses || cpu.gpr[4]!=8u ||
           cpu.fpr[3].lane[0]!=9.0 || cpu.fpr[3].lane[1]!=10.0 ||
           cpu.instructions!=(lean ? 0u : 6u) || cpu.frame)return false;
        /* Without native delivery the lean body publishes its state and misses. */
        memset(&probe,0,sizeof(probe));
        cpu=(DrNativeCpu){.deadline=UINT64_MAX,.system=delivery_system,.fallback=delivery_miss,.host=&probe};
        cpu.nonvolatile_fpr[0]=(DrNativeFloat){{7.0,8.0}};
        if(setjmp(probe.exit)==0) {
            if(lean)dr_native_80005200(&cpu,NULL);else dr_native_80004200(&cpu,NULL);
            return false;
        }
        if(probe.misses!=1u || probe.site!=(lean ? 0x80005204u : 0x80004204u) || cpu.gpr[4]!=7u ||
           cpu.nonvolatile_fpr[0].lane[0]!=7.0 || cpu.instructions!=(lean ? 0u : 1u))return false;
    }
    return true;
}

typedef struct {unsigned misses;u32 site;DrNativeMiss reason;jmp_buf exit;} QuantMiss;
static void quant_miss(DrNativeCpu* cpu,u32 site,u32 target,DrNativeMiss reason) {
    QuantMiss* probe=cpu->host;(void)target;
    ++probe->misses;probe->site=site;probe->reason=reason;
    longjmp(probe->exit,1);
}
static bool native_lean_quant_fault(void) {
    static QuantMiss probe;static DrNativeCpu cpu;static u32 msr=0x2000u;
    static const u32 gqr[8]={0,0x00010000u}; /* load type 1 is reserved */
    static u8 ram[16];
    cpu=(DrNativeCpu){.deadline=UINT64_MAX,.fallback=quant_miss,.host=&probe,.msr=&msr,.gqr=gqr};
    cpu.fpr[2]=(DrNativeFloat){{3.0,4.0}};
    if(setjmp(probe.exit)==0) {
        dr_native_80005300(&cpu,ram);
        return false;
    }
    return probe.misses==1u && probe.site==0x80005304u && probe.reason==DR_NATIVE_MISS_INSTRUCTION &&
           cpu.gpr[4]==9u && cpu.fpr[2].lane[0]==3.0 && cpu.fpr[2].lane[1]==4.0 && !cpu.instructions;
}

static unsigned caller_enters,callee_enters;
static void count_enter(DrNativeCpu* cpu,u32 pc) {
    (void)cpu;
    if(pc==0x80005100u)++caller_enters;
    else if(pc==0x80003200u)++callee_enters;
    else abort();
}
static bool native_enter_filter(void) {
    static const struct {u32 pages,count;unsigned caller,callee;} cases[]={
        {0u,32u,0u,0u},          /* neither page selected */
        {1u<<5,32u,1u,0u},       /* only the caller's page */
        {1u<<3,32u,0u,4u},       /* only the callee's page */
        {1u<<3,4u,1u,4u},        /* the caller's page is past the filter */
    };
    for(unsigned i=0;i<=sizeof(cases)/sizeof(*cases);++i) {
        u8 ram[64]={0};
        u32 pages=i<4u ? cases[i].pages : 0u;
        DrNativeCpu cpu={.deadline=UINT64_MAX,.enter=count_enter,.enter_base=0x80000000u};
        if(i<4u){cpu.enter_pages=&pages;cpu.enter_page_count=cases[i].count;}
        caller_enters=callee_enters=0;
        dr_native_80005100(&cpu,ram);
        const unsigned caller=i<4u ? cases[i].caller : 1u,callee=i<4u ? cases[i].callee : 4u;
        if(cpu.gpr[3]!=20u || caller_enters!=caller || callee_enters!=callee)return false;
    }
    return true;
}

int main(void) {
    if(!native_lean_quant_fault())return 50;
    if(!native_enter_filter())return 49;
    if(!native_continuation())return 48;
    if(!native_lean_body())return 47;
    if(!native_fpu_delivery())return 46;
    if(!native_published_target())return 45;
    if(!native_fpu_state())return 44;
    if(!native_entry_guard())return 43;
    if(!native_scheduler_resume())return 42;
    if (!native_mem1_access() || !native_double_access() || !native_observed_deadline() || !native_register_merge())
        return 1;

    u8 ram[64] = {0};
    unsigned calls = 0;
    DrNativeCpu cpu = {.service = service, .observe_entry = observe_entry, .host = &calls};
    dr_native_80003100(&cpu, ram);
    if (cpu.gpr[3] != 20 || cpu.gpr[4] != 0 || dr_native_read_be(ram+24, 4) != 20 ||
        calls < 2 || cpu.work < 27 || cpu.instructions!=28u || cpu.frame) {
        fprintf(stderr, "native function returned incorrect state or missed its safepoint\n");
        return 1;
    }
    cpu.deadline = cpu.work + 100;
    cpu.gpr[3] = 0x80003308;
    dr_native_80003300(&cpu, ram);
    if (cpu.gpr[3] != 11)
        return 1;
    cpu.gpr[3] = 0x80003310;
    dr_native_80003300(&cpu, ram);
    if (cpu.gpr[3] != 43)
        return 1;
    const u32 gqr[8]={0,0x106};
    cpu.gqr=gqr;
    cpu.gpr[3]=0;
    dr_native_write_be(ram+4,4,dr_native_float32_bits(-12.5f));
    dr_native_write_be(ram+8,4,dr_native_float32_bits(100.0f));
    dr_native_80003400(&cpu,ram);
    if(cpu.fpr[2].lane[0]!=-25.0 || cpu.fpr[2].lane[1]!=200.0 || ram[16]!=206 || ram[17]!=127)
        return 1;
    cpu.cr = 0xa6d00000u;
    dr_native_80003500(&cpu, ram);
    if (cpu.cr != 0xa4400000u || cpu.gpr[3] != cpu.cr || cpu.gpr[7] != 1u)
        return 1;
    cpu.gpr[11] = 40;
    dr_native_80003600(&cpu, ram);
    if (cpu.gpr[3] != 0x1234u || dr_native_read_be(ram+36, 4) != 0x1234u)
        return 1;
    static const DrNativeFunction linked[0xc81] = {[0xc80] = dr_native_80003200};
    cpu.linked = linked;
    cpu.system = return_interrupt;
    cpu.gpr[3] = 41;
    cpu.gpr[6] = 0;
    dr_native_80003700(&cpu, ram);
    if (cpu.gpr[3] != 41)
        return 1;
    cpu.gpr[6] = 0x80003200u;
    dr_native_80003700(&cpu, ram);
    if (cpu.gpr[3] != 46)
        return 1;
    cpu.gpr[3]=0;
    dr_native_store_double(&cpu,ram,0,0x1p52+448.0,false,0);
    dr_native_store_double(&cpu,ram,8,0x1p52,false,0);
    dr_native_80003900(&cpu,ram);
    if(cpu.fpr[1].lane[0]!=448.0 || cpu.fpr[1].lane[1]!=448.0)
        return 1;
    dr_native_C1003000(&cpu,ram);
    if(cpu.gpr[3]!=1u || cpu.lr!=0x80003808u)
        return 1;
    return 0;
}
