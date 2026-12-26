.section .text.boot,"ax"
.global _start
_start:
    msr daifset, #15
    ldr x0, =0x47fff000
    mov sp, x0
    adr x0, vectors
    msr vbar_el1, x0
    mov x0, #(3 << 20)
    msr cpacr_el1, x0
    isb
    bl guest_main
    movz x0, #8
    movk x0, #0x8400, lsl #16
    hvc #0
1:  wfi
    b 1b

.global secondary_entry
secondary_entry:
    msr daifset, #15
    ldr x1, =0x47fff000
    sub x1, x1, x0, lsl #16
    mov sp, x1
    bl secondary_main
    b 1b

.balign 2048
vectors:
.rept 16
    b exception
    .balign 128
.endr
exception:
    stp x9, x10, [sp, #-32]!
    str x11, [sp, #16]
    mrs x9, esr_el1
    lsr x10, x9, #26
    cmp x10, #0x15
    b.eq from_svc
    /* The probe deliberately executes optional instructions even if unadvertised. */
    adrp x10, probe_esr
    str x9, [x10, :lo12:probe_esr]
    adrp x10, probe_traps
    ldr x11, [x10, :lo12:probe_traps]
    add x11, x11, #1
    str x11, [x10, :lo12:probe_traps]
    mrs x10, elr_el1
    add x10, x10, #4
    msr elr_el1, x10
    b exception_return
from_svc:
    adr x10, el1_resume
    msr elr_el1, x10
    mov x10, #5
    msr spsr_el1, x10
exception_return:
    ldr x11, [sp, #16]
    ldp x9, x10, [sp], #32
    eret

.global run_el0
run_el0:
    stp x19, x30, [sp, #-16]!
    ldr x19, =0x47fef000
    msr sp_el0, x19
    msr elr_el1, x1
    msr spsr_el1, xzr
    adr x30, el0_done
    eret
el0_done:
    svc #0
el1_resume:
    ldp x19, x30, [sp], #16
    ret

.macro flag_probe name, insn
.global \name
\name:
    msr nzcv, x0
    \insn
    mrs x0, nzcv
    ret
.endm
flag_probe probe_cfinv, "cfinv"
flag_probe probe_rmif, "rmif x2, #0, #15"
flag_probe probe_setf8, "setf8 w2"
flag_probe probe_setf16, "setf16 w2"

.global call_probe
call_probe:
    /* x0 = initial NZCV, x1 = code pointer, x2 = operand, x3 = EL0 boolean */
    cbnz x3, run_el0
    br x1
