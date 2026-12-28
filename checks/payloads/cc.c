#if defined(__x86_64__)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdnoreturn.h>
#include <cc.h>

#define VECTOR_VE 20
#define VECTOR_VC 29

// Opcodes of what the host emulates
#define OPCODE_OUT_IMM8 0xe6
#define OPCODE_RDMSR 0x320f
#define OPCODE_CPUID 0xa20f
// movl (%rdi), %eax
#define OPCODE_MMIO_READ 0x078b

// Error codes of #VC and exit codes of the GHCB (AMD APM 24593 rev. 3.46,
// appendix C)
#define EXIT_CODE_CPUID 0x72
#define EXIT_CODE_IOIO 0x7b
#define EXIT_CODE_MSR 0x7c
#define EXIT_CODE_NPF 0x400
// Exit code of the GHCB alone (AMD GHCB 56421 rev. 2.04, 4.1.5)
#define EXIT_CODE_MMIO_READ 0x80000001

// A write of 1 byte (AMD APM 24593 rev. 3.46, 15.10.2)
#define IOIO_OUT_8 ((uint64_t)1 << 4)

// GHCB MSR protocol (AMD GHCB 56421 rev. 2.04, 2.3.1)
#define GHCB_MSR_CPUID_REQUEST 0x004
#define GHCB_MSR_CPUID_RESPONSE 0x005
#define GHCB_MSR_PAGE_PRIVATE ((uint64_t)1 << 52 | 0x014)
#define GHCB_MSR_PAGE_STATE_RESPONSE 0x015

#define MSR_GHCB 0xc0010130
#define MSR_SEV_STATUS 0xc0010131
#define MSR_VIRTUAL_TOM 0xc0010135
#define SEV_STATUS_SEV ((uint64_t)1 << 0)
#define SEV_STATUS_SNP ((uint64_t)1 << 2)
#define SEV_STATUS_VTOM ((uint64_t)1 << 3)

// GHCB fields (AMD GHCB 56421 rev. 2.04, Table 3)
#define GHCB_RAX ((size_t)0x1f8)
#define GHCB_RCX ((size_t)0x308)
#define GHCB_RDX ((size_t)0x310)
#define GHCB_SW_EXITCODE ((size_t)0x390)
#define GHCB_SW_EXITINFO1 ((size_t)0x398)
#define GHCB_SW_EXITINFO2 ((size_t)0x3a0)
#define GHCB_SW_SCRATCH ((size_t)0x3a8)
#define GHCB_VALID_BITMAP ((size_t)0x3f0)
#define GHCB_SHARED_BUFFER ((size_t)0x800)
#define GHCB_VERSION ((size_t)0xffa)
#define GHCB_USAGE ((size_t)0xffc)

// TDCALL leaves (Intel TDX Module ABI Specification 348551-009, 5.6.21,
// 5.6.25, 5.6.26, 5.6.4, and 5.6.3)
#define TDCALL_VMCALL 0
#define TDCALL_INFO 1
#define TDCALL_VEINFO_GET 3
#define TDCALL_PAGE_ACCEPT 6
#define TDCALL_PAGE_ATTR_RD 23

// Exit reasons, and functions of TDG.VP.VMCALL (Intel SDM 325462-093 Vol. 3D,
// appendix C)
#define EXIT_REASON_IO 30
#define EXIT_REASON_RDMSR 31
#define EXIT_REASON_EPT_VIOLATION 48

#define GATE_INTERRUPT_64 0x8e

// What cc_entry.S leaves on the stack.
struct cc_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t error;
    uintptr_t rip;
    uint64_t cs, rflags, rsp, ss;
};

struct idt_gate {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
};

struct idtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

__attribute__((visibility("hidden"))) uint64_t cc_private_bit;
__attribute__((visibility("hidden"))) uint64_t cc_shared_bit;

// SEV_STATUS (AMD APM 24593 rev. 3.46, 15.34.10) is 0 outside of SEV guests.
static bool is_td;
static uint64_t sev_status;

static uintptr_t (*map_ghcb)(uint64_t physical);
// Nothing zeroes the .bss of a flat binary.
__attribute__((section(".data"))) static uintptr_t ghcb_address = 0;

// Hidden, these need no relocations.
__attribute__((visibility("hidden"))) void cc_vc_entry(void);
__attribute__((visibility("hidden"))) void cc_ve_entry(void);
void cc_handle_vc(struct cc_frame *frame);
void cc_handle_ve(struct cc_frame *frame);

// Even hlt would need the host, so the check is left to time out.
static noreturn void hang(void) {
    for (;;) {
        asm volatile ("pause" ::: "memory");
    }
}

static uint64_t rdmsr(uint32_t msr) {
    uint32_t low, high;
    asm volatile ("rdmsr" : [low] "=a"(low), [high] "=d"(high) : [msr] "c"(msr) : "memory");
    return (uint64_t)high << 32 | low;
}

static void wrmsr(uint32_t msr, uint64_t value) {
    asm volatile (
        "wrmsr"
        :
        : [msr] "c"(msr), [low] "a"((uint32_t)value), [high] "d"((uint32_t)(value >> 32))
        : "memory"
    );
}

static void cpuid(uint32_t leaf, uint32_t values[static 4]) {
    asm volatile (
        "cpuid"
        : [eax] "=a"(values[0]), [ebx] "=b"(values[1]), [ecx] "=c"(values[2]),
          [edx] "=d"(values[3])
        : [leaf] "a"(leaf), [subleaf] "c"(0)
        : "memory"
    );
}

static uint64_t ghcb_get(const volatile uint64_t *ghcb, size_t offset) {
    return ghcb[offset / sizeof(uint64_t)];
}

static void ghcb_put(volatile uint64_t *ghcb, size_t offset, uint64_t value) {
    size_t index = offset / sizeof(uint64_t);

    ghcb[index] = value;
    ghcb[GHCB_VALID_BITMAP / sizeof(uint64_t) + index / 64] |= (uint64_t)1 << (index % 64);
}

static uint64_t ghcb_msr_request(uint64_t request) {
    uint64_t address = rdmsr(MSR_GHCB);

    wrmsr(MSR_GHCB, request);
    asm volatile (".byte 0xf3, 0x0f, 0x01, 0xd9" ::: "memory");
    uint64_t response = rdmsr(MSR_GHCB);
    wrmsr(MSR_GHCB, address);
    return response;
}

static uint32_t ghcb_cpuid(uint32_t leaf, uint64_t index) {
    uint64_t response = ghcb_msr_request(
        (uint64_t)leaf << 32 | index << 30 | GHCB_MSR_CPUID_REQUEST
    );

    if ((response & 0xfff) != GHCB_MSR_CPUID_RESPONSE) {
        hang();
    }
    return (uint32_t)(response >> 32);
}

static void ghcb_exit(struct cc_frame *frame, uint64_t code, uint64_t info, uint64_t info_2) {
    uint64_t physical = rdmsr(MSR_GHCB);

    // The MSR holds an address where the low bits are 0 (AMD GHCB 56421 rev.
    // 2.04, Table 2).
    if ((physical & 0xfff) != 0) {
        hang();
    }
    if (ghcb_address == 0) {
        ghcb_address = map_ghcb(physical);
    }
    volatile uint64_t *ghcb = (volatile uint64_t *)ghcb_address;
    ghcb[GHCB_VALID_BITMAP / sizeof(uint64_t)] = 0;
    ghcb[GHCB_VALID_BITMAP / sizeof(uint64_t) + 1] = 0;
    ghcb_put(ghcb, GHCB_RAX, frame->rax);
    ghcb_put(ghcb, GHCB_RCX, frame->rcx);
    ghcb_put(ghcb, GHCB_SW_EXITCODE, code);
    ghcb_put(ghcb, GHCB_SW_EXITINFO1, info);
    ghcb_put(ghcb, GHCB_SW_EXITINFO2, info_2);
    ghcb_put(ghcb, GHCB_SW_SCRATCH, physical + GHCB_SHARED_BUFFER);
    // Hosts of SEV-ES guests may lack version 2 of the protocol, which came
    // with SEV-SNP (AMD GHCB 56421 rev. 2.04, 2.4.1 and 2.4.2).
    bool snp = (rdmsr(MSR_SEV_STATUS) & SEV_STATUS_SNP) != 0;
    *(volatile uint16_t *)(ghcb_address + GHCB_VERSION) = snp ? 2 : 1;
    *(volatile uint32_t *)(ghcb_address + GHCB_USAGE) = 0;

    // Assemblers may lack vmgexit.
    asm volatile (".byte 0xf3, 0x0f, 0x01, 0xd9" ::: "memory");

    // The low half is 0 where the host took it (AMD GHCB 56421 rev. 2.04,
    // 4.1).
    if ((uint32_t)ghcb_get(ghcb, GHCB_SW_EXITINFO1) != 0) {
        hang();
    }

    if (code == EXIT_CODE_MSR) {
        frame->rax = (uint32_t)ghcb_get(ghcb, GHCB_RAX);
        frame->rdx = (uint32_t)ghcb_get(ghcb, GHCB_RDX);
    } else if (code == EXIT_CODE_MMIO_READ) {
        frame->rax = (uint32_t)ghcb_get(ghcb, GHCB_SHARED_BUFFER);
    }
}

void cc_handle_vc(struct cc_frame *frame) {
    const uint8_t *code = (const uint8_t *)frame->rip;
    int opcode = code[0] | code[1] << 8;

    if (frame->error == EXIT_CODE_IOIO && code[0] == OPCODE_OUT_IMM8) {
        ghcb_exit(frame, EXIT_CODE_IOIO, (uint64_t)code[1] << 16 | IOIO_OUT_8, 0);
        frame->rip += 2;
    } else if (frame->error == EXIT_CODE_MSR && opcode == OPCODE_RDMSR) {
        ghcb_exit(frame, EXIT_CODE_MSR, 0, 0);
        frame->rip += 2;
    } else if (frame->error == EXIT_CODE_NPF && opcode == OPCODE_MMIO_READ) {
        ghcb_exit(frame, EXIT_CODE_MMIO_READ, frame->rsi, 4);
        frame->rip += 2;
    } else if (frame->error == EXIT_CODE_CPUID && opcode == OPCODE_CPUID) {
        uint32_t leaf = (uint32_t)frame->rax;
        frame->rax = ghcb_cpuid(leaf, 0);
        frame->rbx = ghcb_cpuid(leaf, 1);
        frame->rcx = ghcb_cpuid(leaf, 2);
        frame->rdx = ghcb_cpuid(leaf, 3);
        frame->rip += 2;
    } else {
        hang();
    }
}

// Returns r11 (Intel GHCI 348552-007, 3.9 and 3.10).
static uint64_t td_vmcall(uint64_t function, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    uint64_t leaf = TDCALL_VMCALL;
    register uint64_t r10 asm ("r10") = 0;
    register uint64_t r11 asm ("r11") = function;
    register uint64_t r12 asm ("r12") = a;
    register uint64_t r13 asm ("r13") = b;
    register uint64_t r14 asm ("r14") = c;
    register uint64_t r15 asm ("r15") = d;
    asm volatile (
        // Assemblers may lack tdcall.
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [r10] "+r"(r10), [r11] "+r"(r11), [r12] "+r"(r12), [r13] "+r"(r13),
          [r14] "+r"(r14), [r15] "+r"(r15)
        : [shared] "c"(0xfc00)
        : "memory"
    );

    if (leaf != 0 || r10 != 0) {
        hang();
    }
    return r11;
}

void cc_handle_ve(struct cc_frame *frame) {
    uint64_t leaf = TDCALL_VEINFO_GET;
    uint64_t reason, qualification;
    register uint64_t r9 asm ("r9");
    register uint64_t r10 asm ("r10");
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [reason] "=c"(reason), [qualification] "=d"(qualification),
          [physical] "=r"(r9), [length] "=r"(r10)
        :
        : "r8", "r11", "memory"
    );
    uint64_t physical = r9;
    uint64_t length = (uint32_t)r10;
    const uint8_t *code = (const uint8_t *)frame->rip;
    int opcode = code[0] | code[1] << 8;

    // These bits are 0 for a write of 1 byte that is no string's (Intel SDM
    // 325462-093 Vol. 3C, Table 30-5).
    if (leaf == 0 && reason == EXIT_REASON_IO && (qualification & 0x3f) == 0) {
        td_vmcall(EXIT_REASON_IO, 1, 1, qualification >> 16 & 0xffff, frame->rax & 0xff);
    } else if (leaf == 0 && reason == EXIT_REASON_EPT_VIOLATION && opcode == OPCODE_MMIO_READ) {
        frame->rax = (uint32_t)td_vmcall(EXIT_REASON_EPT_VIOLATION, 4, 0, physical, 0);
        // This exit gives no length.
        length = 2;
    } else if (leaf == 0 && reason == EXIT_REASON_RDMSR) {
        uint64_t value = td_vmcall(EXIT_REASON_RDMSR, (uint32_t)frame->rcx, 0, 0, 0);
        frame->rax = (uint32_t)value;
        frame->rdx = value >> 32;
    } else {
        hang();
    }
    frame->rip += length;
}

static void set_gate(struct idt_gate *gate, void (*entry)(void)) {
    uint16_t cs;
    asm volatile ("movw %%cs, %[cs]" : [cs] "=r"(cs) :: "memory");
    uintptr_t address = (uintptr_t)entry;

    // Nothing zeroes the .bss of a flat binary, so no field is left out.
    gate->offset_low = (uint16_t)address;
    gate->selector = cs;
    gate->ist = 0;
    gate->type = GATE_INTERRUPT_64;
    gate->offset_middle = (uint16_t)(address >> 16);
    gate->offset_high = (uint32_t)(address >> 32);
    gate->reserved = 0;
}

// The top bit of the width marks shared memory.
static uint64_t td_gpa_width(void) {
    uint64_t leaf = TDCALL_INFO;
    uint64_t info;
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [info] "=c"(info)
        :
        : "rdx", "r8", "r9", "r10", "r11", "memory"
    );
    return info & 0x3f;
}

static bool find_td(void) {
    uint32_t values[4];

    cpuid(0, values);
    if (values[0] < 0x21) {
        return false;
    }
    cpuid(0x21, values);
    // "IntelTDX    "
    return values[1] == 0x65746e49 && values[3] == 0x5844546c && values[2] == 0x20202020;
}

static uint64_t find_sev_status(uint64_t *c_bit) {
    uint32_t values[4];

    cpuid(0x80000000, values);
    if (values[0] < 0x8000001f || values[0] > 0x8000ffff) {
        return 0;
    }
    cpuid(0x8000001f, values);
    if ((values[0] & (1 << 1)) == 0) {
        return 0;
    }
    *c_bit = (uint64_t)1 << (values[1] & 0x3f);
    return rdmsr(MSR_SEV_STATUS);
}

bool cc_td_is_2mib_page(uint64_t physical) {
    if (!is_td) {
        return false;
    }

    uint64_t leaf = TDCALL_PAGE_ATTR_RD;
    uint64_t mapping = physical;
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [mapping] "+c"(mapping)
        :
        : "rdx", "r8", "r9", "r10", "r11", "memory"
    );
    return leaf == 0 && (mapping & 7) == 1;
}

static volatile uint64_t *svsm_calling_area;

void cc_find_svsm(const uint64_t *blob) {
    const volatile uint64_t *secrets = (const volatile uint64_t *)(uintptr_t)blob[1];
    uintptr_t calling_area = secrets[0x150 / 8];
    // This is the size of the SVSM's memory.
    svsm_calling_area = secrets[0x148 / 8] != 0 ? (volatile uint64_t *)calling_area : NULL;
}

// The list goes into the calling area, behind what is the SVSM's there (AMD
// SVSM 58019 rev. 1.01, chapter 5 and 6.3).
static bool svsm_accept_page(uint64_t page) {
    uint64_t ghcb = rdmsr(MSR_GHCB);
    uint32_t result;
    uint8_t pending;

    do {
        svsm_calling_area[1] = 1;
        svsm_calling_area[2] = page | 1 << 2;
        // This has the host run VMPL 0 (AMD GHCB 56421 rev. 2.04, 2.3.1).
        wrmsr(MSR_GHCB, 0x016);
        *(volatile uint8_t *)svsm_calling_area = 1;
        uint64_t rax = 1;
        asm volatile (
            ".byte 0xf3, 0x0f, 0x01, 0xd9"
            : [rax] "+a"(rax)
            : [list] "c"((uintptr_t)&svsm_calling_area[1])
            : "memory"
        );
        pending = 0;
        asm volatile (
            "xchgb %[pending], %[flag]"
            : [pending] "+q"(pending), [flag] "+m"(*(volatile uint8_t *)svsm_calling_area)
            :
            : "memory"
        );
        wrmsr(MSR_GHCB, ghcb);
        result = (uint32_t)rax;
        // The host need not have run the SVSM, which may also be busy.
    } while (pending != 0 || result == 0x80000007);
    return result == 0;
}

bool cc_accept_page(uint64_t page) {
    if (is_td) {
        // An accepted page gives a warning.
        uint64_t status = TDCALL_PAGE_ACCEPT;
        asm volatile (
            ".byte 0x66, 0x0f, 0x01, 0xcc"
            : [status] "+a"(status)
            : [page] "c"(page)
            : "cc", "memory"
        );
        return status == 0;
    }

    if (ghcb_msr_request(page | GHCB_MSR_PAGE_PRIVATE) != GHCB_MSR_PAGE_STATE_RESPONSE) {
        return false;
    }
    if (svsm_calling_area != NULL) {
        return svsm_accept_page(page);
    }
    // This is pvalidate, which sets CF for a validated page (AMD APM 24594
    // rev. 3.39, PVALIDATE).
    uint64_t result = page;
    bool unchanged;
    asm volatile (
        ".byte 0xf2, 0x0f, 0x01, 0xff\n\t"
        "setcb %[unchanged]"
        : [result] "+a"(result), [unchanged] "=qm"(unchanged)
        : [is_2mib] "c"((uint64_t)0), [validate] "d"((uint64_t)1)
        : "cc", "memory"
    );
    return (uint32_t)result == 0 && !unchanged;
}

void cc_init(uintptr_t (*map_shared)(uint64_t physical)) {
    static struct idt_gate idt[VECTOR_VC + 1];
    static struct idtr idtr;

    map_ghcb = map_shared;
    set_gate(&idt[VECTOR_VE], cc_ve_entry);
    set_gate(&idt[VECTOR_VC], cc_vc_entry);
    // An initialiser would need relocating.
    idtr.limit = sizeof(idt) - 1;
    idtr.base = (uintptr_t)idt;
    asm volatile ("lidtq %[idtr]" :: [idtr] "m"(idtr) : "memory");

    uint64_t c_bit = 0;
    is_td = find_td();
    sev_status = find_sev_status(&c_bit);
    // With vTOM, that address stands in for the C-bit (AMD APM 24593 rev.
    // 3.46, 15.36.8).
    bool vtom = (sev_status & SEV_STATUS_VTOM) != 0;
    cc_private_bit = (sev_status & SEV_STATUS_SEV) != 0 && !vtom ? c_bit : 0;
    if (is_td) {
        cc_shared_bit = (uint64_t)1 << (td_gpa_width() - 1);
    } else {
        cc_shared_bit = vtom ? rdmsr(MSR_VIRTUAL_TOM) : 0;
    }
}

#endif
