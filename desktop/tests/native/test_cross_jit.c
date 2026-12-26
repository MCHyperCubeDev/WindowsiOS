#include "dispatch.h"
#include "exception.h"
#include "mmu.h"
#include "platform.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { CODE=0x10000, DATA=0x40000, VECTOR=0x50000, PT=0x80000000 };
static HvMachine machine;
static HvCpu cpu;
static _Alignas(4096) uint32_t code[1024], vectors[1024];
static _Alignas(4096) uint8_t data[8192], tables[32768];
static unsigned checks, failures, used;
static uint64_t icc_written;
static uint64_t icc_read(HvMachine *m, HvCpu *c, uint32_t reg) {
    (void)m; (void)c; (void)reg; return 7;
}
static void icc_write(HvMachine *m, HvCpu *c, uint32_t reg, uint64_t value) {
    (void)m; (void)c; (void)reg; icc_written = value;
}

static void check(int condition, const char *name) {
    checks++;
    if (!condition) { failures++; printf("FAIL: %s (PC=%llx, EL=%u, ESR=%llx, FAR=%llx)\n",
        name, (unsigned long long)cpu.pc, cpu.el,
        (unsigned long long)cpu.esr_el1, (unsigned long long)cpu.far_el1); }
    else printf("PASS: %s\n", name);
}
static void reset(const uint32_t *program, size_t bytes) {
    hv_flush_blocks(&machine);
    hv_cpu_reset(&cpu, &machine);
    memset(code, 0, sizeof code);
    memcpy(code, program, bytes);
    cpu.pc=CODE;
    cpu.sp=cpu.sp_el1=DATA+4096;
    cpu.sp_el0=DATA+2048;
    cpu.cpacr_el1=3u<<20;
    cpu.vbar_el1=VECTOR;
    machine.stop_pc=CODE+bytes;
    machine.stop_pc2=VECTOR+0x200;
}
static uint64_t allocate(void) {
    unsigned off=used; used+=4096; assert(used<=sizeof tables);
    return PT+off;
}
static void map(uint64_t root, uint64_t va, uint64_t pa, unsigned ap) {
    uint64_t table=root;
    for (unsigned level=0;level<3;level++) {
        uint64_t *entry=(uint64_t *)(tables+table-PT)+((va>>(39-9*level))&511);
        if (!(*entry&1)) *entry=allocate()|3;
        table=*entry&0x0000fffffffff000ull;
    }
    uint64_t *leaf=(uint64_t *)(tables+table-PT)+((va>>12)&511);
    *leaf=pa|3|1u<<10|(uint64_t)ap<<6;
}
int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    assert(!hv_machine_init(&machine,16u<<20));
    machine.cross_jit_cache_bytes = 64u << 20;
    assert(!hv_machine_add_ram(&machine,CODE,sizeof code,code,1));
    assert(!hv_machine_add_ram(&machine,DATA,sizeof data,data,0));
    assert(!hv_machine_add_ram(&machine,VECTOR,sizeof vectors,vectors,1));
    assert(!hv_machine_add_ram(&machine,PT,sizeof tables,tables,0));
    const uint32_t loop[]={0xd2800000,0xd2807d01,0x91000c00,0xf1000421,0x54ffffc1};
    reset(loop,sizeof loop);
    check(hv_run(&cpu)==HV_EXIT_HALT&&cpu.x[0]==3000&&!cpu.x[1],"A64 integer loop executes on Windows x64 JIT");
    check(machine.cross_jit_cache_bytes == 64u << 20, "real TCG cache size accepts 64 MiB");
    const uint32_t memory[]={0xf9400022,0x91000442,0xf9000422};
    reset(memory,sizeof memory);
    cpu.x[1]=DATA;
    ((uint64_t *)data)[0]=41;
    check(hv_run(&cpu)==HV_EXIT_HALT&&cpu.x[2]==42&&((uint64_t *)data)[1]==42,"RAM load/store");
    const uint32_t tpidr[]={0xd518d080,0xd538d09c}; /* msr tpidr_el1,x0; mrs x28,tpidr_el1 */
    reset(tpidr,sizeof tpidr);
    cpu.x[0]=0x123456789abcdef0ull;
    check(hv_run(&cpu)==HV_EXIT_HALT&&cpu.x[28]==cpu.x[0]&&cpu.tpidr_el1==cpu.x[0],"existing system register model");
    const uint32_t icc[]={0xd538cca0,0xd5184600,0x91000400};
    reset(icc,sizeof icc);
    machine.icc_read=icc_read; machine.icc_write=icc_write;
    check(hv_run(&cpu)==HV_EXIT_HALT&&cpu.x[0]==8&&icc_written==7,
        "GIC registers absent from TCG CPU model advance PC");
    machine.icc_read=NULL; machine.icc_write=NULL;
    const uint32_t special[][2] = {
        {0xd5184020, 0xd5384021}, /* ELR_EL1 */
        {0xd5184000, 0xd5384001}, /* SPSR_EL1 */
        {0xd51b4200, 0xd53b4201}, /* NZCV */
        {0xd51b4400, 0xd53b4401}, /* FPCR */
        {0xd51b4420, 0xd53b4421}, /* FPSR */
        {0xd5184100, 0xd5384101}, /* SP_EL0 */
    };
    const uint64_t values[] = {CODE+8, 0x3c5, 0xa0000000, 0x400000, 0x8000001, DATA+512};
    const char *names[] = {"ELR writes survive next callback", "SPSR writes survive next callback",
        "NZCV writes update running TCG flags", "FPCR writes survive next callback",
        "FPSR writes survive next callback", "SP_EL0 writes survive next callback"};
    for (unsigned i = 0; i < sizeof values / sizeof values[0]; i++) {
        reset(special[i], sizeof special[i]); cpu.x[0] = values[i];
        check(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[1] == values[i], names[i]);
    }
    const uint32_t mask_irq[] = {0xd50342df, 0xd53b4220}; /* msr daifset,#2; mrs x0,daif */
    reset(mask_irq, sizeof mask_irq); cpu.daif = 0x140;
    check(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[0] == 0x1c0 && cpu.daif == 0x1c0,
        "immediate DAIFSet masks IRQ in the running execution state");
    const uint32_t unmask_irq[] = {0xd50342ff, 0xd53b4220}; /* msr daifclr,#2; mrs x0,daif */
    reset(unmask_irq, sizeof unmask_irq);
    check(hv_run(&cpu) == HV_EXIT_HALT && cpu.x[0] == 0x340 && cpu.daif == 0x340,
        "immediate DAIFClr unmasks IRQ in the running execution state");
    const uint32_t load[]={0xf9400022};
    reset(load,sizeof load);
    memset(tables,0,sizeof tables); used=0;
    cpu.ttbr0_el1=allocate();
    map(cpu.ttbr0_el1,CODE,CODE,0);
    map(cpu.ttbr0_el1,0x20000,DATA,0);
    cpu.tcr_el1=16|1u<<23|5ull<<32;
    cpu.mair_el1=0xff;
    cpu.sctlr_el1|=1;
    cpu.x[1]=0x20000;
    ((uint64_t *)data)[0]=0x9988776655443322ull;
    check(hv_run(&cpu)==HV_EXIT_HALT&&cpu.x[2]==0x9988776655443322ull,"existing 4K MMU translates guest VA");
    const uint32_t address_query[] = {
        0xf9400022, /* ldr x2,[x1]: cache the original translation */
        0xf9000064, /* str x4,[x3]: replace its page-table descriptor */
        0xd5087801, /* at s1e1r,x1: query only, not a TLBI */
        0xd5387405, /* mrs x5,par_el1 */
        0xf9400026, /* ldr x6,[x1]: original TLB entry is still valid */
        0xd508871f, /* tlbi vmalle1 */
        0xf9400027, /* ldr x7,[x1]: now refill the changed translation */
    };
    reset(address_query, sizeof address_query);
    memset(tables, 0, sizeof tables); used = 0;
    cpu.ttbr0_el1 = allocate();
    map(cpu.ttbr0_el1, CODE, CODE, 0);
    map(cpu.ttbr0_el1, 0x20000, DATA, 0);
    uint64_t table = cpu.ttbr0_el1;
    for (unsigned level = 0; level < 3; level++)
        table = ((uint64_t *)(tables + table - PT))[(0x20000ull >> (39 - 9*level)) & 511] & 0x0000fffffffff000ull;
    map(cpu.ttbr0_el1, 0x30000, table, 0);
    cpu.x[1] = 0x20000;
    cpu.x[3] = 0x30000 + ((0x20000 >> 12) & 511) * 8;
    cpu.x[4] = (DATA + 4096) | 3 | 1u << 10;
    cpu.tcr_el1 = 16 | 1u << 23 | 5ull << 32;
    cpu.mair_el1 = 0xff; cpu.sctlr_el1 |= 1;
    ((uint64_t *)data)[0] = 41;
    ((uint64_t *)(data + 4096))[0] = 42;
    int query_result = hv_run(&cpu);
    check(query_result == HV_EXIT_HALT && cpu.x[2] == 41 && cpu.x[6] == 41 &&
        cpu.x[7] == 42 && (cpu.x[5] & 0x0000fffffffff000ull) == DATA + 4096,
        "AT queries new page tables without flushing TLB; explicit TLBI refills");
    const uint32_t store[]={0xf9000022};
    reset(store,sizeof store);
    memset(tables,0,sizeof tables); used=0;
    cpu.ttbr0_el1=allocate();
    map(cpu.ttbr0_el1,CODE,CODE,0);
    map(cpu.ttbr0_el1,0x20000,DATA,2);
    cpu.tcr_el1=16|1u<<23|5ull<<32;
    cpu.mair_el1=0xff;cpu.sctlr_el1|=1;
    cpu.x[1]=0x20000;cpu.x[2]=0x1234;
    ((uint64_t *)data)[0]=0x9988776655443322ull;
    check(hv_run(&cpu)==HV_EXIT_HALT&&cpu.pc==VECTOR+0x200&&cpu.far_el1==0x20000
        &&((uint64_t *)data)[0]==0x9988776655443322ull,"precise write permission fault");
    const uint32_t syscall[]={0xd4000001,0x91000400};
    reset(syscall,sizeof syscall);
    vectors[0x400/4]=0xd69f03e0;
    machine.stop_pc2=0;
    cpu.el=cpu.spsel=0;
    cpu.sp=cpu.sp_el0;
    cpu.x[0]=41;
    check(hv_run(&cpu)==HV_EXIT_HALT&&cpu.x[0]==42&&!cpu.el,"SVC and ERET");
    const uint32_t hypercall[] = {0xd4000002, 0x91000421}; /* hvc #0; add x1,x1,#1 */
    reset(hypercall, sizeof hypercall); cpu.x[0] = 0x84000000;
    int hvc_advanced = hv_run_one(&cpu) == HV_EXIT_BRANCH && cpu.pc == CODE + 4 && cpu.x[0] == 0x10000;
    check(hvc_advanced,
        "PSCI HVC returns once to the next guest instruction");
    check(hvc_advanced && hv_run(&cpu) == HV_EXIT_HALT && cpu.x[1] == 1,
        "execution continues after PSCI HVC");
    reset(hypercall, sizeof hypercall); cpu.x[0] = 0xdeadbeef;
    check(hv_run_one(&cpu) == HV_EXIT_BRANCH && cpu.pc == CODE + 4 && cpu.x[0] == UINT64_MAX,
        "unsupported HVC returns NOT_SUPPORTED instead of repeating forever");
    const uint32_t securecall[] = {0xd4000003, 0x91000421}; /* smc #0; add x1,x1,#1 */
    reset(securecall, sizeof securecall); machine.smc_stub = 1;
    check(hv_run_one(&cpu) == HV_EXIT_BRANCH && cpu.pc == CODE + 4 && cpu.x[0] == UINT64_MAX,
        "stubbed SMC returns NOT_SUPPORTED to the next instruction");
    machine.smc_stub = 0;
    const uint32_t timer_loop[] = {
        0xd53be040, /* mrs x0,cntvct_el0 */
        0xd53be01d, /* mrs x29,cntfrq_el0 */
        0xd53be03e, /* mrs x30,cntpct_el0 */
        0xd53be05f, /* mrs xzr,cntvct_el0 */
        0xf1000421, /* subs x1,x1,#1 */
        0x54ffff61, /* b.ne timer_loop */
    };
    for (unsigned repeat = 0; repeat < 3; repeat++) {
        reset(timer_loop, sizeof timer_loop);
        cpu.x[1] = 100000;
        cpu.x[17] = 0xabcde;
        memset(&cpu.v[7], 0x79, sizeof cpu.v[7]);
        uint64_t begin = hv_host_counter();
        int result = hv_run(&cpu);
        uint64_t elapsed = hv_host_counter() - begin;
        unsigned char expected[sizeof cpu.v[7]];
        memset(expected, 0x79, sizeof expected);
        check(result == HV_EXIT_HALT && !cpu.x[1] && cpu.x[0] &&
            cpu.x[29] == 24000000 && cpu.x[30] >= cpu.x[0] &&
            cpu.x[17] == 0xabcde && !memcmp(&cpu.v[7], expected, sizeof expected),
            "timer polling preserves GPR/SIMD state, X29/X30 and XZR");
        printf("timer benchmark repeat=%u 400000 MRS: %.3f ms\n", repeat, elapsed / 24000.0);
    }
    const uint32_t denied_timer[] = {0xd53be040};
    reset(denied_timer, sizeof denied_timer);
    cpu.el = cpu.spsel = 0;
    cpu.sp = cpu.sp_el0;
    cpu.cntkctl_el1 = 0;
    machine.stop_pc2 = VECTOR + 0x400;
    check(hv_run(&cpu) == HV_EXIT_HALT && cpu.pc == VECTOR + 0x400 &&
        cpu.elr_el1 == CODE && cpu.el == 1,
        "EL0 timer permission denial retains precise exception");
    printf("%u Windows x64 cross-JIT checks, %u failures\n",checks,failures);
    hv_machine_free(&machine);
    return failures!=0;
}
