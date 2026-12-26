#include "direct_jit.h"
#include <windows.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static HvCpu cpu;
static unsigned checks;
static uint32_t execute(const uint32_t *program, size_t count, HvX64Block *saved) {
    HvX64Block block={0};
    assert(!hv_x64_compile(&block,0x10000,program,count));
    assert(block.entry && block.allocation && block.host_bytes);
    MEMORY_BASIC_INFORMATION region;
    assert(VirtualQuery(block.allocation,&region,sizeof(region)));
    assert(region.Protect == PAGE_EXECUTE_READ);
    uint32_t reason=block.entry(&cpu);
    if (saved) *saved=block; else hv_x64_release(&block);
    return reason;
}
static void reset(void) {
    memset(cpu.x,0,sizeof(cpu.x)); cpu.pc=0x10000; cpu.sp=0; cpu.nzcv=0;
}
static void pass(const char *name) { checks++; printf("PASS: %s\n",name); }
static uint32_t add(unsigned rd,unsigned rn,unsigned value,int sub,int flags,int wide) {
    return 0x11000000u | (uint32_t)wide<<31 | (uint32_t)sub<<30 |
        (uint32_t)flags<<29 | value<<10 | rn<<5 | rd;
}
static size_t fetch(void *opaque,uint64_t pc,uint32_t *words,size_t capacity) {
    const uint32_t *program=opaque;
    if (pc < 0x10000 || pc >= 0x10014 || (pc&3)) return 0;
    size_t count=(0x10014-pc)/4;
    if(count>capacity) count=capacity;
    memcpy(words,program+(pc-0x10000)/4,count*4);
    return count;
}
static int holds(unsigned cond,unsigned nzcv) {
    int n=(nzcv>>3)&1,z=(nzcv>>2)&1,c=(nzcv>>1)&1,v=nzcv&1;
    int result;
    switch (cond>>1) {
    case 0: result=z; break;
    case 1: result=c; break;
    case 2: result=n; break;
    case 3: result=v; break;
    case 4: result=c&&!z; break;
    case 5: result=n==v; break;
    case 6: result=!z&&(n==v); break;
    default: return 1;
    }
    return cond&1 ? !result : result;
}
int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    reset();
    uint32_t moves[]={0xd2a24680,0xf2d579a0,0x12800001};
    assert(execute(moves,3,NULL) == HV_X64_NEXT);
    assert(cpu.x[0] == UINT64_C(0xabcd12340000) && cpu.x[1] == UINT32_MAX && cpu.pc == 0x1000c);
    pass("MOVZ/MOVK/MOVN execute as x64 and 32-bit destinations zero their upper half");

    reset(); cpu.x[0]=UINT64_MAX; cpu.sp=0x2000;
    uint32_t arithmetic[]={add(1,0,1,0,1,1),add(31,31,16,1,0,1),add(2,31,0,0,0,1)};
    assert(execute(arithmetic,3,NULL) == HV_X64_NEXT);
    assert(cpu.x[1] == 0 && cpu.sp == 0x1ff0 && cpu.x[2] == 0x1ff0);
    assert(cpu.nzcv == UINT64_C(0x60000000));
    pass("carry/zero flags survive non-flag arithmetic and ADD/SUB use architectural SP");
    reset(); cpu.x[0]=0x7fffffff;
    uint32_t overflow=add(1,0,1,0,1,0); execute(&overflow,1,NULL);
    assert(cpu.x[1] == 0x80000000 && cpu.nzcv == UINT64_C(0x90000000));
    reset(); cpu.x[0]=0;
    uint32_t borrow=add(31,0,1,1,1,1); execute(&borrow,1,NULL);
    assert(cpu.nzcv == UINT64_C(0x80000000) && cpu.sp == 0);
    reset(); cpu.x[0]=1; execute(&borrow,1,NULL);
    assert(cpu.nzcv == UINT64_C(0x60000000));
    pass("signed overflow and ARM subtraction carry differ correctly from x86 borrow");

    reset(); cpu.x[1]=5; cpu.x[2]=3;
    uint32_t shifted[]={0x8b020c20,0xca020c00,0xea20001f};
    execute(shifted,3,NULL);
    assert(cpu.x[0] == ((5+3*8)^(3*8)));
    assert(cpu.nzcv == UINT64_C(0x40000000));
    pass("shifted integer/logical operations, inverted operands and discarded ZR writes");
    reset();
    uint32_t eviction[32];
    for(unsigned i=0;i<31;i++) eviction[i]=add(i,31,i+1,0,0,1);
    eviction[31]=add(0,30,7,0,0,1);
    execute(eviction,32,NULL);
    for(unsigned i=1;i<31;i++) assert(cpu.x[i] == i+1);
    assert(cpu.x[0] == 38);
    pass("five host-register cache slots evict and save all 31 guest registers");

    for(unsigned cond=0;cond<16;cond++) {
        uint32_t branch=0x54000080u|cond;
        HvX64Block b={0}; assert(!hv_x64_compile(&b,0x10000,&branch,1));
        for(unsigned flags=0;flags<16;flags++) {
            reset(); cpu.nzcv=(uint64_t)flags<<28;
            assert(b.entry(&cpu) == HV_X64_BRANCH);
            assert(cpu.pc == (holds(cond,flags) ? 0x10010 : 0x10004));
            assert(cpu.nzcv == (uint64_t)flags<<28);
        }
        hv_x64_release(&b);
    }
    pass("all 16 ARM conditions match all 16 NZCV combinations");
    reset(); cpu.x[0]=UINT64_C(1)<<32;
    uint32_t cbz=0x34000080; execute(&cbz,1,NULL); assert(cpu.pc == 0x10010);
    uint32_t tbnz=0xb7f80080; cpu.x[0]=UINT64_C(1)<<63;
    execute(&tbnz,1,NULL); assert(cpu.pc == 0x10010);
    pass("CBZ W ignores upper bits; TBNZ can test bit 63");
    reset(); uint32_t bl=0x97ffffff; execute(&bl,1,NULL);
    assert(cpu.pc == 0xfffc && cpu.x[30] == 0x10004);
    reset(); cpu.x[30]=0x7890; uint32_t blr=0xd63f03c0; execute(&blr,1,NULL);
    assert(cpu.pc == 0x7890 && cpu.x[30] == 0x10004);
    pass("negative direct branch and BLR X30 preserve the old target before writing LR");
    reset(); uint32_t addresses[]={0x10ffffe0,0xf0ffffe1}; execute(addresses,2,NULL);
    assert(cpu.x[0] == 0xfffc && cpu.x[1] == 0xf000);
    pass("ADR/ADRP use guest PC and sign-extend their displacement");
    reset(); uint32_t unknown[]={add(3,31,7,0,0,1),0,add(4,31,9,0,0,1)};
    HvX64Block prefix={0};
    assert(execute(unknown,3,&prefix) == HV_X64_UNSUPPORTED);
    assert(cpu.x[3] == 7 && cpu.x[4] == 0 && cpu.pc == 0x10004 && prefix.guest_insns == 1);
    hv_x64_release(&prefix);
    uint32_t invalid=0x72c00000; reset();
    assert(execute(&invalid,1,NULL) == HV_X64_UNSUPPORTED && cpu.pc == 0x10000);
    assert(hv_x64_compile(&prefix,1,unknown,3) == -1);
    hv_x64_release(&prefix);
    pass("unsupported and reserved instructions stop exactly, without silently running another engine");
    HvX64Engine *engine=hv_x64_engine_create(64);
    assert(engine && !hv_x64_engine_create(3));
    uint32_t loop[]={0xd2800000,0xd2807d01,0x91000c00,0xf1000421,0x54ffffc1};
    reset(); cpu.exit_req=0;
    assert(hv_x64_engine_run(engine,&cpu,0,fetch,loop,1000) == HV_X64_RUN_BUDGET);
    assert(cpu.x[0] == 3000 && cpu.x[1] == 0 && cpu.pc == 0x10014);
    HvX64Stats stats=hv_x64_engine_stats(engine);
    assert(stats.translations == 2 && stats.blocks == 1000 && stats.edge_hits >= 997);
    pass("own dispatcher executes a guest loop with two translations and cached successor edges");
    loop[2]=0x91001400;
    hv_x64_engine_invalidate(engine); reset();
    assert(hv_x64_engine_run(engine,&cpu,0,fetch,loop,1000) == HV_X64_RUN_BUDGET);
    assert(cpu.x[0] == 5000);
    loop[2]=0x91001c00; reset();
    assert(hv_x64_engine_run(engine,&cpu,1,fetch,loop,1000) == HV_X64_RUN_BUDGET);
    assert(cpu.x[0] == 7000);
    pass("instruction invalidation and address-space identity prevent stale code reuse");
    reset(); cpu.exit_req=1;
    assert(hv_x64_engine_run(engine,&cpu,1,fetch,loop,1000) == HV_X64_RUN_REQUEST);
    assert(cpu.pc == 0x10000 && cpu.x[0] == 0);
    cpu.exit_req=0;
    hv_x64_engine_destroy(engine);
    pass("pending vCPU exit requests stop execution before the next block");
    printf("%u direct-x64 checks, 0 failures.\n",checks);
    return 0;
}
