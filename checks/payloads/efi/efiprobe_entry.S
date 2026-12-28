// The EFI probe sees the exception first, and the firmware's handler where the
// probe returns false.
.macro HANDLER name, target, firmware, error_size
.globl \name
.type \name, %function
\name:
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rbx
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    cld
    movq %rsp, %rdi
    leaq 80 + \error_size(%rsp), %rsi
    movq %rsp, %rbx
    // The ABI wants the stack aligned to 16 bytes.
    andq $-16, %rsp
    callq \target
    movq %rbx, %rsp
    testb %al, %al
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbx
    popq %rdx
    popq %rcx
    popq %rax
    jnz .Lanswered_\name
    jmpq *\firmware(%rip)
.Lanswered_\name:
    addq $\error_size, %rsp
    iretq
.size \name, . - \name
.endm

.section .text
HANDLER efiprobe_pf_entry, efiprobe_answer_pf, efiprobe_firmware_pf, 8

.section .note.GNU-stack, "", %progbits
