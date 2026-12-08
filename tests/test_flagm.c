#include "android_cpu.h"
#include "dispatch.h"
#include "sysreg.h"
#include <assert.h>
#include <stdio.h>

static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint32_t code[1024] = {0xd500401f, 0x14000001};

int main(void) {
    char error[256];
    if (hv_android_cpu_check(error, sizeof error)) { puts(error); return 1; }
    assert(!hv_machine_init(&machine, 8u << 20));
    assert(!hv_machine_add_ram(&machine, 0x10000, sizeof code, code, 0));
    for (unsigned el = 0; el < 2; el++) {
        for (unsigned flags = 0; flags < 16; flags++) {
            uint64_t initial = (uint64_t)flags << 28, expected = initial ^ (1ull << 29);
            hv_cpu_reset(&cpu, &machine);
            cpu.el = el; cpu.nzcv = initial;
            assert(!hv_sysreg_msr(&cpu, code[0], 0x10000));
            assert(cpu.nzcv == expected);
            for (int flat = 0; flat < 2; flat++) {
                hv_knob[HV_K_TEST2] = flat;
                hv_flush_blocks(&machine);
                hv_cpu_reset(&cpu, &machine);
                cpu.el = cpu.spsel = el; cpu.nzcv = initial; cpu.pc = 0x10000;
                cpu.vbar_el1 = 0x20000;
                machine.stop_pc = 0x10008; machine.stop_pc2 = el ? 0x20200 : 0x20400;
                assert(hv_run(&cpu) == HV_EXIT_HALT);
                assert(cpu.pc == machine.stop_pc && cpu.nzcv == expected);
            }
        }
    }
    hv_machine_free(&machine);
    puts("PASS: CFINV preserves NZV and inverts C for all 16 flag combinations at EL0/EL1, helper and both JIT layouts");
    return 0;
}
