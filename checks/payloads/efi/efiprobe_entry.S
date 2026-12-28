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
HANDLER efiprobe_db_entry, efiprobe_answer_db, efiprobe_firmware_db, 0
HANDLER efiprobe_vc_entry, efiprobe_answer_vc, efiprobe_firmware_vc, 8
HANDLER efiprobe_ve_entry, efiprobe_answer_ve, efiprobe_firmware_ve, 0

// LA57 can only change with paging off, so in 32-bit mode. The top-level page
// table in %rdi is below 4GiB, and takes no mark of private memory, which the
// processor takes page tables to be in SEV guests (AMD APM 24593 rev. 3.46,
// 15.34.5).
.globl efiprobe_enable_la57
.type efiprobe_enable_la57, %function
efiprobe_enable_la57:
    // The upper halves of registers do not outlive 64-bit mode.
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movw %ss, %ax
    pushq %rax
    subq $16, %rsp
    sgdtq (%rsp)
    leaq .Lgdt(%rip), %rax
    pushq %rax
    pushq $0
    movw $(.Lgdt_end - .Lgdt - 1), 6(%rsp)
    lgdtq 6(%rsp)
    addq $16, %rsp

    leaq .Llong(%rip), %rax
    leaq .Lprotected(%rip), %rdx
    pushq $0x08
    pushq %rdx
    lretq

.code32
.Lprotected:
    movw $0x10, %dx
    movw %dx, %ss
    movl %cr0, %ecx
    andl $0x7fffffff, %ecx
    movl %ecx, %cr0
    movl %cr4, %edx
    orl $(1 << 12), %edx
    movl %edx, %cr4
    movl %edi, %cr3
    orl $0x80000000, %ecx
    movl %ecx, %cr0
    pushl $0x18
    pushl %eax
    lretl

.code64
.Llong:
    movl %esp, %esp
    lgdtq (%rsp)
    addq $16, %rsp
    popq %rax
    movw %ax, %ss
    leaq .Lreturn(%rip), %rax
    pushq %rsi
    pushq %rax
    lretq
.Lreturn:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq
.size efiprobe_enable_la57, . - efiprobe_enable_la57

// Sets the RSP and RIP of the VMSA in %rdi to return to the caller, and goes
// on at %rcx, on the stack in %rsi and the page tables in %rdx.
.globl efiprobe_split
.type efiprobe_split, %function
efiprobe_split:
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, 0x1d8(%rdi)
    leaq .Lsplit(%rip), %rax
    movq %rax, 0x178(%rdi)
    movq %rdx, %cr3
    movq %rsi, %rsp
    callq *%rcx
.Lsplit:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    retq
.size efiprobe_split, . - efiprobe_split

.section .rodata
.balign 8
// Null, 32-bit code, data, and 64-bit code
.Lgdt:
.quad 0
.quad 0x00cf9b000000ffff
.quad 0x00cf93000000ffff
.quad 0x00af9b000000ffff
.Lgdt_end:

.section .note.GNU-stack, "", %progbits
