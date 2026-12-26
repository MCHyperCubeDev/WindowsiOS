#include <stdint.h>
#include "config.h"

volatile uint64_t probe_traps, probe_esr;
extern uint64_t call_probe(uint64_t, void *, uint64_t, uint64_t);
extern void probe_cfinv(void), probe_rmif(void), probe_setf8(void), probe_setf16(void);
void secondary_main(uint64_t id) { (void)id; for (;;) __asm__ volatile("wfi"); }
static void put(char c) {
    volatile uint32_t *uart = (volatile uint32_t *)0x09000000;
    while (uart[6] & 32) {}
    uart[0] = (unsigned char)c;
}
static void text(const char *s) { while (*s) put(*s++); }
static void hex(uint64_t n) {
    for (int i=60; i>=0; i-=4) put("0123456789abcdef"[(n>>i)&15]);
}
static void field(uint64_t n) { put(' '); hex(n); }
static uint64_t ticks(void) {
    uint64_t n;
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(n) :: "memory");
    return n;
}
#define ID(name) do { uint64_t n; __asm__ volatile("mrs %0, " #name : "=r"(n)); \
    text("ID " #name); field(n); put('\n'); } while (0)

static void features(void) {
    ID(midr_el1); ID(id_aa64isar0_el1); ID(id_aa64isar1_el1);
    ID(id_aa64pfr0_el1); ID(id_aa64pfr1_el1); ID(id_aa64mmfr2_el1);
    void *functions[] = {probe_cfinv, probe_rmif, probe_setf8, probe_setf16};
    const char *names[] = {"CFINV", "RMIF", "SETF8", "SETF16"};
    for (unsigned el=0; el<2; el++) for (unsigned op=0; op<4; op++) {
        uint64_t before=probe_traps, errors=0;
        for (unsigned f=0; f<16; f++) {
            uint64_t initial=(uint64_t)f<<28;
            uint64_t operand=op == 1 ? 11 : op == 2 ? 0x80 : 0x8000;
            uint64_t expected=op == 0 ? initial^0x20000000 :
                op == 1 ? 0xb0000000 : (initial&0x20000000)|0x90000000;
            uint64_t result=call_probe(initial,functions[op],operand,el == 0);
            if (result != expected) errors++;
        }
        text("FEATURE "); text(names[op]); field(el);
        field(probe_traps-before); field(errors); field(probe_esr); put('\n');
    }
}

typedef uint64_t (*Work)(uint64_t, uint64_t);
extern uint64_t bench0(uint64_t, uint64_t), bench1(uint64_t, uint64_t),
    bench2(uint64_t, uint64_t), bench3(uint64_t, uint64_t), bench4(uint64_t, uint64_t);
void guest_main(void) {
    features();
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    text("FREQ"); field(frequency); put('\n');
    Work work[]={bench0,bench1,bench2,bench3,bench4};
    const uint64_t iterations[]=BENCH_ITERATIONS;
    for (unsigned i=0; i<5; i++) {
        uint64_t start=ticks();
        uint64_t value=work[i](0,1);
        uint64_t elapsed=ticks()-start;
        text("COLD"); field(i); field(elapsed); field(value); put('\n');
        work[i](0,10000);
        for (unsigned r=0; r<BENCH_REPEATS; r++) {
            start=ticks();
            value=work[i](0,iterations[i]);
            elapsed=ticks()-start;
            text("WARM"); field(i); field(r); field(elapsed); field(value); put('\n');
        }
    }
    uint64_t pmu_enable=5, cycle_enable=1ull<<31, cycle_start, cycle_end;
    __asm__ volatile("msr pmcr_el0,%0; msr pmcntenset_el0,%1; isb"
                     :: "r"(pmu_enable),"r"(cycle_enable) : "memory");
    uint64_t timer_start=ticks();
    __asm__ volatile("mrs %0,pmccntr_el0" : "=r"(cycle_start));
    bench0(0,1000000);
    __asm__ volatile("mrs %0,pmccntr_el0" : "=r"(cycle_end));
    uint64_t timer_end=ticks();
    text("PMU"); field(cycle_end-cycle_start); field(timer_end-timer_start); put('\n');
    text("DONE\n");
}
