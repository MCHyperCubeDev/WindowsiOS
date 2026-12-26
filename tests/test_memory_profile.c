#include "android_cpu.h"
#include "dispatch.h"
#include "mem_profile.h"
#include "memop.h"
#include "mmu.h"
#include "translate.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static HvMachine machine;
static HvCpu cpu;
static _Alignas(16384) uint8_t ram[16384];
static _Alignas(16384) uint32_t program[4096];
static uint64_t device_read(void *p, uint64_t off, unsigned bytes) { (void)p; (void)off; (void)bytes; return 0x42; }

static void reset(void) {
    hv_cpu_reset(&cpu, &machine);
    cpu.el = cpu.spsel = 1;
    cpu.sp = cpu.sp_el1 = 0x23000;
    cpu.vbar_el1 = 0x10000;
    cpu.x[1] = 0x20000;
    memset(&cpu.pc_state->mem_profile, 0, sizeof cpu.pc_state->mem_profile);
    cpu.pc_state->perf.helper_calls[1] = 0; /* selected ordinal for direct wrapper tests */
}

int main(void) {
    char error[256];
    assert(!hv_android_cpu_check(error, sizeof error));
    assert(!hv_machine_init(&machine, 16u << 20));
    assert(!hv_machine_add_ram(&machine, 0x10000, sizeof program, program, 1));
    assert(!hv_machine_add_ram(&machine, 0x20000, sizeof ram, ram, 0));
    assert(!hv_machine_add_mmio(&machine, 0x40000, 4096, NULL, device_read, NULL, "profile-test"));
    unsigned selected = 0;
    for (uint64_t i = 0; i < (1u << 20); i++) selected += hv_mem_profile_pick(i, 0);
    assert(selected > 480 && selected < 545);
    assert((HV_MEM_TAG(HV_MEM_ORIGIN_GROUP) & 15) == HV_OP_MEM);
    unsigned abi_flags = 0x600u;
#ifdef __ANDROID__
    abi_flags |= HV_REFILL_CROSS_OK;
#endif
    uint32_t packed = HV_MEM_TAG(HV_MEM_ORIGIN_REFILL) | abi_flags << 8 | 123u << HV_REFILL_RETRY_SHIFT;
    assert((packed >> 8 & ((1u << HV_REFILL_FLAGS_BITS) - 1)) == abi_flags);
    assert((packed >> HV_REFILL_RETRY_SHIFT) == 123);
    const uint32_t flag_mask = (1u << HV_REFILL_FLAGS_BITS) - 1;
    const uint32_t max_back = (1u << (32 - HV_REFILL_RETRY_SHIFT)) - 1;
    packed = HV_MEM_TAG(HV_MEM_ORIGIN_REFILL) | flag_mask << 8 | max_back << HV_REFILL_RETRY_SHIFT;
    assert((packed & 255u) == HV_MEM_TAG(HV_MEM_ORIGIN_REFILL));
    assert((packed >> 8 & flag_mask) == flag_mask && packed >> HV_REFILL_RETRY_SHIFT == max_back);
    reset();
    *(uint64_t *)ram = 0x1234;
    assert(!hv_mem_profile_run(&cpu, 0xf9400020, 0x10100, HV_MEM_ORIGIN_FORCED));
    HvMemProfile *p = &cpu.pc_state->mem_profile;
    assert(cpu.x[0] == 0x1234 && p->total.count == 1 && p->kind[HV_MEM_SINGLE].count == 1);
    assert(p->origin[HV_MEM_ORIGIN_FORCED].count == 1 && p->path[0].count == 1);
    cpu.x[1] = 0x40000;
    assert(!hv_mem_profile_run(&cpu, 0xf9400020, 0x10104, HV_MEM_ORIGIN_GROUP));
    assert(cpu.x[0] == 0x42 && p->path[1].count == 1);
    cpu.x[1] = 0x20ff8;
    assert(!hv_mem_profile_run(&cpu, 0xa9400820, 0x10108, HV_MEM_ORIGIN_WRITEBACK));
    assert(p->path[4].count == 1 && p->kind[HV_MEM_PAIR].count == 1);
    cpu.x[1] = 0x20000;
    assert(hv_mem_profile_lock(p));
    uint64_t samples = p->total.count;
    assert(!hv_mem_profile_run(&cpu, 0xf9400020, 0x1010c, HV_MEM_ORIGIN_GUARD));
    assert(p->total.count == samples && p->dropped == 1 && !p->capturing);
    hv_mem_profile_unlock(p);
    cpu.pc_state->perf.helper_calls[1] = 1;
    assert(!hv_mem_profile_run(&cpu, 0xf9400020, 0x10110, HV_MEM_ORIGIN_GUARD));
    assert(p->total.count == samples);
    reset();
    p = &cpu.pc_state->mem_profile;
    cpu.x[1] = 0xdead0000;
    assert(hv_mem_profile_run(&cpu, 0xf9400020, 0x10114, HV_MEM_ORIGIN_REFILL));
    assert(p->path[2].count == 1 && !p->capturing);
    reset();
    uint32_t flags = (1u << 9) | (1u << 1) | (7u << 3);
    assert(hv_tlb_refill(&cpu, 0x20fff, flags));
    assert(cpu.pc_state->perf.refill_failed[HV_REFILL_CROSS] == 1);
    assert(hv_tlb_refill(&cpu, 0x20001, flags | 1u << 10));
    assert(cpu.pc_state->perf.refill_failed[HV_REFILL_ALIGN] == 1);
    int recheck = hv_knob[HV_K_RECHECK];
    hv_knob[HV_K_RECHECK] = 0;
    assert(hv_tlb_refill(&cpu, 0x20fff, (1u << 9) | 1u << 1));
    assert(cpu.pc_state->perf.refill_failed[HV_REFILL_TAIL] == 1);
    hv_knob[HV_K_RECHECK] = recheck;
    /* An unchanged valid mapping still bounds a failed immediate retry.
       Invalidating that mapping makes the same address a fresh refill. */
    reset();
    cpu.pc_state->last_refill_key = 0;
    assert(!hv_tlb_refill(&cpu, 0x20040, flags));
    uint64_t retries = cpu.pc_state->perf.refill_failed[HV_REFILL_RETRY];
    assert(hv_tlb_refill(&cpu, 0x20040, flags));
    assert(cpu.pc_state->perf.refill_failed[HV_REFILL_RETRY] == retries + 1);
    assert(!hv_tlb_refill(&cpu, 0x20040, flags));
    for (unsigned i = 0; i < 1000; i++) {
        hv_tlb_flush_va(&cpu, 0x20040);
        assert(!hv_tlb_refill(&cpu, 0x20040, flags));
    }
    assert(cpu.pc_state->perf.refill_failed[HV_REFILL_RETRY] == retries + 1);
    /* Metadata opts in scalar/pair and structure cross-page instructions.
       Probes never transfer RAM or commit guest registers/exceptions. */
    for (unsigned mode = 0; mode < 5; mode++) {
        reset();
        uint32_t cross_flags = flags | HV_REFILL_CROSS_OK;
        int cross_mode = hv_knob[HV_K_CROSS_PAGE];
        if (mode == 0) cross_flags &= ~HV_REFILL_CROSS_OK;
        if (mode == 1) cross_flags |= 1u << 10;
        if (mode == 2) hv_knob[HV_K_CROSS_PAGE] = 0;
        if (mode == 3) cross_flags = (cross_flags & ~(63u << 3)) | 63u << 3;
        if (mode == 4) cpu.x[1] = 0x40fff; /* device first, next page unmapped */
        uint64_t pc = cpu.pc, esr = cpu.esr_el1, far = cpu.far_el1;
        uint64_t first = *(uint64_t *)ram;
        unsigned el = cpu.el;
        int result = hv_tlb_refill(&cpu, mode == 4 ? cpu.x[1] : 0x20fff, cross_flags);
        if (mode == 3) {
            assert(!result); /* 64-byte structure accesses now have an exact retry. */
            for (unsigned page = 0; page < 2; page++) {
                uint64_t va = 0x20000 + page * 4096;
                HvTlbEntry *entry = hv_tlb_ent(&cpu, va >> HV_TLB_PAGE_BITS & (HV_TLB_SIZE - 1), 1);
                assert(entry->read_tag + HV_TLB_ADJ == va);
                assert(va + entry->addend == (uint64_t)(uintptr_t)(ram + page * 4096));
            }
        } else {
            assert(result);
        }
        assert(cpu.pc == pc && cpu.el == el && cpu.esr_el1 == esr && cpu.far_el1 == far &&
            *(uint64_t *)ram == first && !(cpu.pc_state->walk_seq & 1));
        hv_knob[HV_K_CROSS_PAGE] = cross_mode;
    }
    reset();
    p = &cpu.pc_state->mem_profile;
    const uint32_t loop[] = {0xf9400020, 0xf1000442, 0x54ffffc1}; /* ldr; subs x2,x2,#1; b.ne */
    memcpy(program, loop, sizeof loop);
    machine.slow_mem = 1;
    machine.stop_pc = 0x10000 + sizeof loop;
    cpu.pc = 0x10000; cpu.x[2] = 32768;
    hv_flush_blocks(&machine);
    assert(hv_run(&cpu) == HV_EXIT_HALT && !cpu.x[2]);
    assert(p->origin[HV_MEM_ORIGIN_FORCED].count > 0 && p->total.count < 32);
    for (unsigned i = 0; i < HV_MEM_PROFILE_HOT; i++) if (p->hot[i].count) {
        assert(p->hot[i].pc == 0x10000 && p->hot[i].insn == loop[0] && p->hot[i].level == 1);
    }
    hv_machine_free(&machine);
    puts("PASS: memory sampling, guest results, RAM/MMIO/fault/cross-page paths, nonblocking contention, refill reasons and JIT origin tags");
    return 0;
}
