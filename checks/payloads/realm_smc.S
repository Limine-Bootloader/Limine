.section .text
.globl realm_smc
.type realm_smc, %function
realm_smc:
    // An SMC may be undefined without EL3 (Arm ARM DDI0487 M.d, C6.2.372).
    stp x19, x30, [sp, #-16]!
    adrp x9, .Lvectors
    add x9, x9, :lo12:.Lvectors
    mrs x10, CurrentEL
    cmp x10, #(2 << 2)
    b.eq .Lel2
    mrs x19, vbar_el1
    msr vbar_el1, x9
    isb
    smc #0
    msr vbar_el1, x19
    b .Ldone
.Lel2:
    mrs x19, vbar_el2
    msr vbar_el2, x9
    isb
    smc #0
    msr vbar_el2, x19
.Ldone:
    isb
    ldp x19, x30, [sp], #16
    ret
.size realm_smc, . - realm_smc

.Lundefined:
    mrs x9, CurrentEL
    cmp x9, #(2 << 2)
    b.eq .Lundefined_el2
    mrs x9, elr_el1
    add x9, x9, #4
    msr elr_el1, x9
    b .Lskip
.Lundefined_el2:
    mrs x9, elr_el2
    add x9, x9, #4
    msr elr_el2, x9
.Lskip:
    mov x0, #-1
    eret

// Synchronous exceptions, by the stack pointer in use
.balign 2048
.Lvectors:
    b .Lundefined
.org .Lvectors + 0x200
    b .Lundefined

.section .note.GNU-stack, "", %progbits
