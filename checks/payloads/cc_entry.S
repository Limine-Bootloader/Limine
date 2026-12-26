// Exceptions without an error code push one too, so that each leaves a struct
// cc_frame.
.macro HANDLER name, target, has_error
.globl \name
.type \name, %function
\name:
.if \has_error == 0
    pushq $0
.endif
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rbx
    pushq %rbp
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    cld
    movq %rsp, %rdi
    // The ABI wants the stack aligned to 16 bytes.
    subq $8, %rsp
    callq \target
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rbx
    popq %rdx
    popq %rcx
    popq %rax
    addq $8, %rsp
    iretq
.size \name, . - \name
.endm

.section .text
HANDLER cc_vc_entry, cc_handle_vc, 1
HANDLER cc_ve_entry, cc_handle_ve, 0

.section .note.GNU-stack, "", %progbits
