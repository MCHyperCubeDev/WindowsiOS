#include "direct_jit.h"
#include <unicorn/unicorn.h>
#include <unicorn/arm64.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

static HvCpu cpu;
static uint64_t seed=UINT64_C(0xba179cb2317f3101);
static uint64_t random64(void) { seed^=seed<<13; seed^=seed>>7; seed^=seed<<17; return seed; }
static int reg_id(unsigned n) {
    return n < 29 ? UC_ARM64_REG_X0+(int)n : n == 29 ? UC_ARM64_REG_X29 : UC_ARM64_REG_X30;
}
static uint32_t bench_program[64];
static size_t bench_fetch(void *opaque,uint64_t pc,uint32_t *words,size_t capacity) {
    (void)opaque;
    if(pc != 0x10000 || capacity < 64) return 0;
    memcpy(words,bench_program,sizeof(bench_program)); return 64;
}
static double now(void) {
    LARGE_INTEGER counter,frequency;
    QueryPerformanceCounter(&counter); QueryPerformanceFrequency(&frequency);
    return (double)counter.QuadPart/frequency.QuadPart;
}
static void benchmark(uc_engine *uc) {
    const uint64_t iterations=200000;
    for(unsigned i=0;i<62;i++) bench_program[i]=0x91000400; /* add x0,x0,#1 */
    bench_program[62]=0xf1000421; /* subs x1,x1,#1 */
    bench_program[63]=0x54000001u | ((uint32_t)(-63)&0x7ffff)<<5;
    HvX64Engine *engine=hv_x64_engine_create(64); assert(engine);
    cpu.x[0]=0; cpu.x[1]=iterations; cpu.pc=0x10000; cpu.exit_req=0;
    assert(hv_x64_engine_run(engine,&cpu,0,bench_fetch,NULL,1) == HV_X64_RUN_BUDGET);
    cpu.x[0]=0; cpu.x[1]=iterations; cpu.pc=0x10000;
    double start=now();
    assert(hv_x64_engine_run(engine,&cpu,0,bench_fetch,NULL,iterations) == HV_X64_RUN_BUDGET);
    double direct_ms=(now()-start)*1000;
    assert(cpu.x[0] == iterations*62 && cpu.x[1] == 0 && cpu.pc == 0x10100);
    uint64_t value=0;
    assert(!uc_mem_write(uc,0x10000,bench_program,sizeof(bench_program)));
    assert(!uc_ctl_remove_cache(uc,0x10000,0x11000));
    assert(!uc_reg_write(uc,UC_ARM64_REG_X0,&value));
    value=1; assert(!uc_reg_write(uc,UC_ARM64_REG_X1,&value));
    assert(!uc_emu_start(uc,0x10000,0x10100,0,0)); /* warm the translated loop */
    value=0; assert(!uc_reg_write(uc,UC_ARM64_REG_X0,&value));
    value=iterations; assert(!uc_reg_write(uc,UC_ARM64_REG_X1,&value));
    start=now(); assert(!uc_emu_start(uc,0x10000,0x10100,0,0));
    double reference_ms=(now()-start)*1000;
    assert(!uc_reg_read(uc,UC_ARM64_REG_X0,&value) && value == iterations*62);
    printf("MICROBENCH: %llu arithmetic/branch instructions, direct=%.3f ms, Unicorn-TCG=%.3f ms. "
        "Warm single-thread integer loop only; not a system/boot benchmark.\n",
        (unsigned long long)iterations*64,direct_ms,reference_ms);
    hv_x64_engine_destroy(engine);
}
static void compare(uc_engine *uc, const uint32_t *program, unsigned count, unsigned trial) {
    HvX64Block block={0};
    assert(!hv_x64_compile(&block,0x10000,program,count));
    assert(block.guest_insns == count);
    for(unsigned i=0;i<31;i++) assert(!uc_reg_write(uc,reg_id(i),&cpu.x[i]));
    assert(!uc_reg_write(uc,UC_ARM64_REG_SP,&cpu.sp));
    uint32_t flags=(uint32_t)cpu.nzcv;
    assert(!uc_reg_write(uc,UC_ARM64_REG_NZCV,&flags));
    assert(!uc_mem_write(uc,0x10000,program,count*4));
    assert(!uc_ctl_remove_cache(uc,0x10000,0x11000));
    uc_err error=uc_emu_start(uc,0x10000,0x10000+count*4,0,count);
    if(error) { fprintf(stderr,"Oracle error in trial %u: %s\n",trial,uc_strerror(error)); assert(!error); }
    assert(block.entry(&cpu) == HV_X64_NEXT);
    for(unsigned i=0;i<33;i++) {
        uint64_t expected=0;
        int reg=i < 31 ? reg_id(i) : i == 31 ? UC_ARM64_REG_SP : UC_ARM64_REG_PC;
        assert(!uc_reg_read(uc,reg,&expected));
        uint64_t actual=i < 31 ? cpu.x[i] : i == 31 ? cpu.sp : cpu.pc;
        if(actual != expected) {
            fprintf(stderr,"trial=%u register=%u direct=%llx reference=%llx\n",trial,i,
                (unsigned long long)actual,(unsigned long long)expected);
            for(unsigned j=0;j<count;j++) fprintf(stderr,"%08x\n",program[j]);
            assert(actual == expected);
        }
    }
    flags=0; assert(!uc_reg_read(uc,UC_ARM64_REG_NZCV,&flags));
    if(cpu.nzcv != flags) fprintf(stderr,"trial=%u NZCV direct=%llx reference=%x\n",
        trial,(unsigned long long)cpu.nzcv,flags);
    assert(cpu.nzcv == flags);
    hv_x64_release(&block);
}
int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    uc_engine *uc=NULL;
    assert(!uc_open(UC_ARCH_ARM64,UC_MODE_ARM,&uc));
    assert(!uc_mem_map(uc,0x10000,4096,UC_PROT_ALL));
    for(unsigned trial=0;trial<1000;trial++) {
        for(unsigned i=0;i<31;i++) cpu.x[i]=random64();
        cpu.sp=random64()&~UINT64_C(15);
        cpu.nzcv=(random64()&15)<<28;
        uint32_t program[64];
        for(unsigned i=0;i<64;i++) {
            unsigned kind=(unsigned)(random64()%5), wide=(unsigned)(random64()&1);
            unsigned rd=(unsigned)(random64()%32), rn=(unsigned)(random64()%32), rm=(unsigned)(random64()%32);
            if(kind == 0) {
                unsigned op=(unsigned)(random64()%3), hw=(unsigned)(random64()%(wide ? 4 : 2));
                program[i]=0x12800000u | wide<<31 | (op == 0 ? 0 : op == 1 ? 2u : 3u)<<29 |
                    hw<<21 | (unsigned)(random64()&65535)<<5 | rd;
            } else if(kind == 1) {
                program[i]=0x11000000u | wide<<31 | (unsigned)(random64()&1)<<30 |
                    (unsigned)(random64()&1)<<29 | (unsigned)(random64()&1)<<22 |
                    (unsigned)(random64()&4095)<<10 | rn<<5 | rd;
            } else if(kind == 2) {
                program[i]=0x0b000000u | wide<<31 | (unsigned)(random64()&1)<<30 |
                    (unsigned)(random64()&1)<<29 | (unsigned)(random64()%3)<<22 |
                    rm<<16 | (unsigned)(random64()%(wide ? 64 : 32))<<10 | rn<<5 | rd;
            } else if(kind == 3) {
                program[i]=0x0a000000u | wide<<31 | (unsigned)(random64()%4)<<29 |
                    (unsigned)(random64()%4)<<22 | (unsigned)(random64()&1)<<21 |
                    rm<<16 | (unsigned)(random64()%(wide ? 64 : 32))<<10 | rn<<5 | rd;
            } else {
                program[i]=0x10000000u | wide<<31 | (unsigned)(random64()&3)<<29 |
                    (unsigned)(random64()&0x7ffff)<<5 | rd;
            }
        }
        compare(uc,program,64,trial);
    }
    printf("PASS: 1000 deterministic random programs / 64000 A64 instructions match the independent oracle in all GPRs, SP, PC and NZCV.\n");
    benchmark(uc);
    uc_close(uc);
    return 0;
}
