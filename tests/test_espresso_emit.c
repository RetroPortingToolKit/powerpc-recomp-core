// SPDX-License-Identifier: GPL-3.0-or-later
// Regression: Espresso accesses must not enter GameCube's fixed RAM windows.
#include "backend/emitter.h"
#include "frontend/decoder.h"
#include <stdio.h>

int main(int argc,char **argv) {
    if(argc!=2) return 2;
    FILE *out=fopen(argv[1],"w"); if(!out) return 1;
    emit_header_for_cpu(out,DOLRECOMP_CPU_ESPRESSO);
    PPCInst instructions[]={ppc_decode(0x80640000u,0x02000000u),
                            ppc_decode(0x90640004u,0x02000004u),
                            ppc_decode(0x4e800020u,0x02000008u)};
    emit_function(out,instructions,3,0x02000000u);
    /* lwz/cmplwi/beq poll: the main-RAM fast path must not exist here. */
    PPCInst poll[]={ppc_decode(0x80640000u,0x02001000u),ppc_decode(0x28030000u,0x02001004u),
                    ppc_decode(0x4182fff8u,0x02001008u),ppc_decode(0x4e800020u,0x0200100cu)};
    emit_function(out,poll,4,0x02001000u);
    /* b +8; (skipped) ; li r5,7; blr, with and without the forward yield. */
    for(unsigned yield=0;yield<2;yield++) {
        const u32 at=0x02002000u+0x1000u*yield;
        PPCInst forward[]={ppc_decode(0x48000008u,at),ppc_decode(0x38a00001u,at+4),
                           ppc_decode(0x38a00007u,at+8),ppc_decode(0x4e800020u,at+12)};
        emit_set_forward_branch_yield((int)yield);emit_function(out,forward,4,at);
    }
    fputs("\nstatic unsigned reads,writes; static u32 wanted;\n"
          "static u64 read_bus(CPUState*c,u32 a,u8 n){reads++;return a==wanted&&n==4?0x12345678:0;}\n"
          "static void write_bus(CPUState*c,u32 a,u64 v,u8 n){if(a==wanted+4&&v==0x12345678&&n==4)writes++;}\n"
          "int main(void){const u32 addresses[]={0x1000u,0x80001000u,0xc0001000u,0x10001000u};\n"
          "for(unsigned i=0;i<4;i++){CPUState c={0};wanted=addresses[i];c.pc=0x02000000;c.gpr[4]=wanted;\n"
          "c.lr=0xfffffffcu;c.cycle_deadline=100;c.external_read=read_bus;c.external_write=write_bus;\n"
          "func_02000000(&c);if(c.gpr[3]!=0x12345678||c.pc!=0xfffffffcu||c.exception)return 1;}\n"
          "for(unsigned i=0;i<3;i++){CPUState c={0};wanted=addresses[i];c.pc=0x02001000;c.gpr[4]=wanted;\n"
          "c.lr=0xfffffffcu;c.cycle_deadline=100;c.external_read=read_bus;c.external_write=write_bus;\n"
          "func_02001000(&c);if(c.gpr[3]!=0x12345678||c.pc!=0xfffffffcu||c.exception)return 1;reads--;}\n"
          "for(unsigned i=0;i<4;i++){CPUState c={0};const u32 at=i<2?0x02002000u:0x02003000u;c.pc=at;c.lr=0xfffffffcu;c.cycle_deadline=i&1?0:100;\n"
          "if(i<2)func_02002000(&c);else func_02003000(&c);\n"
          "if(i==3){if(c.pc!=at+8||c.gpr[5]||c.cycles==0)return 1;func_02003000(&c);}\n"
          "if(c.gpr[5]!=7||c.pc!=0xfffffffcu)return 1;}\n"
          "return reads!=4||writes!=4;}\n",out);
    return fclose(out)!=0;
}
