// SPDX-License-Identifier: BSD-2-Clause
// x0 = boot_args, physical. MMU and caches off, everything masked. No FP.
#ifdef __ASSEMBLER__
.text
.global _start
_start:
    msr daifset, #15
    mrs x10, SPSel
    msr SPSel, #1
    isb
    adrp x9, stack_top
    add x9, x9, :lo12:stack_top
    mov sp, x9
    mov x1, x10                     // SPSel as the loader left it
    bl probe_main
1:  wfi
    b 1b

.macro slot n
.balign 128
    sub sp, sp, #288
    stp x0, x1, [sp]
    mov x0, #\n
    b save
.endm

.balign 2048
.global vectors
.hidden vectors
vectors:
.irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    slot \n
.endr

.balign 128
save:
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30, [sp, #240]
    mov x1, sp
    bl on_exception                 // returns only for the planned brk
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldr x18, [sp, #144]
    ldr x30, [sp, #240]
    ldp x0, x1, [sp]
    add sp, sp, #288
    eret

// Another CPU, started with PSCI CPU_ON. x0 = its struct other (probe.c), physical. It has no stack: it writes down
// how the firmware handed it over, before changing anything it reports, and stays in a wait loop. It must not call PSCI
// CPU_OFF: on 2026-12-24 the machine reset when CPU 4, the only one awake in its cluster, did that (EL1).
.balign 2048
vectors2:
.rept 16
.balign 128
    b fault2
.endr

.global secondary
.hidden secondary
secondary:
    mrs x2, DAIF
    msr daifset, #15
    mov x19, x0
    mrs x3, SPSel
    stp x2, x3, [x19, #16]
    mrs x4, CurrentEL
    mrs x5, mpidr_el1
    stp x4, x5, [x19, #32]
    adrp x6, vectors2
    add x6, x6, :lo12:vectors2
    cmp x4, #8
    b.eq 2f
    msr vbar_el1, x6
    isb
    mrs x2, sctlr_el1
    mrs x3, cpacr_el1
    stp xzr, x2, [x19, #48]
    str x3, [x19, #64]
    b 3f
2:  msr vbar_el2, x6
    isb
    mrs x2, hcr_el2
    mrs x3, sctlr_el2
    stp x2, x3, [x19, #48]
    mrs x2, cptr_el2
    mrs x3, cnthctl_el2
    stp x2, x3, [x19, #64]
    mrs x2, mdcr_el2
    str x2, [x19, #80]
    mrs x2, S3_4_C12_C9_5           // ICC_SRE_EL2
    str x2, [x19, #88]
3:  mov x2, #1
park:
    dsb sy
    str x2, [x19]                   // 1 = reported, 2 = exception
    dsb sy
1:  wfe
    b 1b
fault2:
    mrs x4, CurrentEL
    cmp x4, #8
    b.eq 4f
    mrs x2, esr_el1
    mrs x3, elr_el1
    b 5f
4:  mrs x2, esr_el2
    mrs x3, elr_el2
5:  stp x2, x3, [x19, #96]
    mov x2, #2
    b park

.data
.balign 16
    .space 16384
stack_top:
    .quad 0
#endif
