#include <stdint.h>
#include "config.h"
volatile uint64_t probe_traps, probe_esr;
void secondary_entry(void);
typedef uint64_t (*Work)(uint64_t, uint64_t);
extern uint64_t bench0(uint64_t, uint64_t), bench1(uint64_t, uint64_t),
    bench2(uint64_t, uint64_t), bench3(uint64_t, uint64_t), bench4(uint64_t, uint64_t);
static Work const work[]={bench0,bench1,bench2,bench3,bench4};
static const uint64_t total[]={256000000,2048000000ull,256000000,256000000,128000000};
static _Alignas(64) volatile uint64_t epoch;
static _Alignas(64) volatile struct { uint64_t ready, done, value, padding[5]; } state[18];
static unsigned current;
static void put(char c) {
    volatile uint32_t *uart=(volatile uint32_t *)0x09000000;
    while (uart[6]&32) {}
    uart[0]=(unsigned char)c;
}
static void text(const char *s) { while (*s) put(*s++); }
static void hex(uint64_t n) {
    for (int i=60;i>=0;i-=4) put("0123456789abcdef"[(n>>i)&15]);
}
static void field(uint64_t n) { put(' '); hex(n); }
static uint64_t ticks(void) {
    uint64_t n; __asm__ volatile("isb; mrs %0,cntvct_el0" : "=r"(n) :: "memory");
    return n;
}
static void wait(volatile uint64_t *p, uint64_t value) {
    while (__atomic_load_n(p,__ATOMIC_ACQUIRE) != value) __asm__ volatile("yield");
}
void secondary_main(uint64_t id) {
    for (unsigned i=0;i<5;i++) work[i](0,10000);
    __atomic_store_n(&state[id].ready,1,__ATOMIC_RELEASE);
    for (uint64_t e=1;;e++) {
        wait(&epoch,e);
        state[id].value=work[current](0,total[current]/SMP_CPUS);
        __atomic_store_n(&state[id].done,e,__ATOMIC_RELEASE);
    }
}
static int cpu_on(unsigned id) {
    register uint64_t x0 __asm__("x0")=0xc4000003;
    register uint64_t x1 __asm__("x1")=(id/16)*256+(id%16);
    register uint64_t x2 __asm__("x2")=(uint64_t)secondary_entry;
    register uint64_t x3 __asm__("x3")=id;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1),"r"(x2),"r"(x3) : "memory");
    return (int)x0;
}
void guest_main(void) {
    uint64_t frequency;
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(frequency));
    text("FREQ"); field(frequency); put('\n');
    for (unsigned id=1;id<SMP_CPUS;id++) if (cpu_on(id)) {
        text("FAIL CPU_ON"); field(id); put('\n'); return;
    }
    for (unsigned i=0;i<5;i++) work[i](0,10000);
    for (unsigned id=1;id<SMP_CPUS;id++) wait(&state[id].ready,1);
    uint64_t e=0;
    for (unsigned i=0;i<5;i++) for (unsigned r=0;r<3;r++) {
        current=i;
        uint64_t start=ticks();
        __atomic_store_n(&epoch,++e,__ATOMIC_RELEASE);
        uint64_t value=work[i](0,total[i]/SMP_CPUS);
        for (unsigned id=1;id<SMP_CPUS;id++) {
            wait(&state[id].done,e);
            if (state[id].value != value) { text("FAIL CHECKSUM\n"); return; }
        }
        uint64_t elapsed=ticks()-start;
        text("SMP"); field(SMP_CPUS); field(i); field(r); field(elapsed); field(value); put('\n');
    }
    text("DONE\n");
}
