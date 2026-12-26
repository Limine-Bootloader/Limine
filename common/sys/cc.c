#if defined(UEFI) && defined(__x86_64__)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <efi.h>
#include <sys/cc.h>
#include <lib/misc.h>
#include <mm/pmm.h>
#include <sys/cpu.h>

#define MSR_SEV_STATUS 0xc0010131
#define MSR_VIRTUAL_TOM 0xc0010135

#define SIZE_4KIB ((uint64_t)0x1000)

static uint64_t private_bit = 0;
static uint64_t shared_bit = 0;

// TDG.VP.INFO (Intel TDX Module ABI Specification 348551-009, 5.6.21)
static uint64_t tdx_gpa_width(void) {
    uint64_t leaf = 1;
    uint64_t info;

    asm volatile (
        // Older assemblers lack tdcall.
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [info] "=c"(info)
        :
        : "rdx", "r8", "r9", "r10", "r11", "memory"
    );

    return info & 0x3f;
}

// What ask_hyperv() returns under a paravisor
static uint32_t isolation = 0;

// Returns EBX of the CPUID leaf that describes an isolated VM, or 0 (Hyper-V
// TLFS of 15 October 2020, Feature and Interface Discovery; mu_msvm v26.0.80,
// HvGuestCpuid.h).
static uint32_t ask_hyperv(void) {
    uint32_t eax, ebx, ecx, edx;

    // 0x31237648 is "Hv#1".
    bool is_isolated = cpuid(1, 0, &eax, &ebx, &ecx, &edx) && ecx >> 31 != 0
                    && cpuid(0x40000001, 0, &eax, &ebx, &ecx, &edx) && eax == 0x31237648
                    && cpuid(0x40000003, 0, &eax, &ebx, &ecx, &edx) && (ebx & (1 << 22)) != 0
                    && cpuid(0x4000000c, 0, &eax, &ebx, &ecx, &edx);
    return is_isolated ? ebx : 0;
}

static uint64_t hyperv_shared_bit(uint32_t description) {
    return (description & (1 << 5)) != 0 ? (uint64_t)1 << (description >> 6 & 0x3f) : 0;
}

static int detect_guest(void) {
    uint32_t eax, ebx, ecx, edx;

    // This is "IntelTDX    " (Intel TDX Module Base Specification 348549-009,
    // Table 11.5).
    if (cpuid(0x21, 0, &eax, &ebx, &ecx, &edx) && ebx == 0x65746e49 && edx == 0x5844546c
     && ecx == 0x20202020) {
        shared_bit = (uint64_t)1 << (tdx_gpa_width() - 1);
        return CC_GUEST_TDX;
    }

    // SEV_STATUS only exists with SEV, and no hypervisor can intercept it (AMD
    // APM 24593 rev. 3.46, 15.34.10).
    if (!cpuid(0x8000001f, 0, &eax, &ebx, &ecx, &edx) || (eax & (1 << 1)) == 0) {
        return CC_GUEST_NONE;
    }

    uint64_t status = rdmsr(MSR_SEV_STATUS);

    if ((status & (1 << 0)) == 0) {
        return CC_GUEST_NONE;
    }

    // With vTOM, memory is shared from that address on, and the C-bit is
    // reserved (AMD APM 24593 rev. 3.46, 15.36.8).
    if ((status & (1 << 3)) == 0) {
        private_bit = (uint64_t)1 << (ebx & 0x3f);
    } else if ((eax & (1 << 18)) != 0) {
        shared_bit = rdmsr(MSR_VIRTUAL_TOM);
    } else {
        shared_bit = hyperv_shared_bit(ask_hyperv());
        if (shared_bit == 0) {
            panic(false, "cc: The guest has a virtual top of memory, but no MSR that tells it");
        }
    }

    if ((status & (1 << 2)) != 0) {
        return CC_GUEST_SEV_SNP;
    }

    return (status & (1 << 1)) != 0 ? CC_GUEST_SEV_ES : CC_GUEST_SEV;
}

uint64_t cc_memory_top(void) {
    uint64_t memory_top = 0;

    for (size_t offset = 0; offset < efi_mmap_size; offset += efi_desc_size) {
        const struct efi_memory_descriptor *entry = (const void *)efi_mmap + offset;
        uint64_t top = entry->physical_start + entry->number_of_pages * SIZE_4KIB;
        memory_top = MAX(memory_top, top);
    }

    return memory_top;
}

int cc_guest(void) {
    static int guest = -1;

    if (guest == -1) {
        guest = detect_guest();
        if (guest == CC_GUEST_NONE) {
            isolation = ask_hyperv();
        }
    }

    return guest;
}

uint64_t cc_private_bit(void) {
    (void)cc_guest();
    return private_bit;
}

uint64_t cc_shared_bit(void) {
    (void)cc_guest();
    return shared_bit;
}

static bool is_ram(const struct efi_memory_descriptor *entry) {
    switch (entry->type) {
        case EFI_MEMORY_MAPPED_IO:
        case EFI_MEMORY_MAPPED_IO_PORT_SPACE: {
            return false;
        }
        case EFI_RESERVED_MEMORY_TYPE:
        case EFI_UNUSABLE_MEMORY: {
            return (entry->attribute & EFI_MEMORY_WB) != 0;
        }
        default: {
            return true;
        }
    }
}

bool cc_is_ram(uint64_t address) {
    uint64_t top = UINT64_MAX;
    const struct efi_memory_descriptor *entry = pmm_find_uefi_memory(address, &top);
    return entry != NULL && is_ram(entry);
}

bool cc_is_td_under_paravisor(void) {
    (void)cc_guest();
    return (isolation & 0xf) == 3;
}

uint64_t cc_framebuffer_bit(uint64_t address) {
    if (cc_guest() != CC_GUEST_NONE) {
        return shared_bit;
    }

    // The host can make this up, and must not get at the guest's memory by it.
    uint64_t bit = hyperv_shared_bit(isolation);
    return bit != 0 && bit >= cc_memory_top() && !cc_is_ram(address) ? bit : 0;
}

bool cc_state_protected(void) {
    int guest = cc_guest();
    return guest != CC_GUEST_NONE && guest != CC_GUEST_SEV;
}

// TDs have no xAPIC mode (Intel TDX Interrupt Virtualization 366830-002,
// 3.1.1), nor do guests with Secure AVIC or Restricted Injection, bits 18 and
// 5 of SEV_STATUS (AMD APM 24593 rev. 3.46, Table 15-32; GHCB 56421 rev. 2.04,
// 4.3.1).
bool cc_x2apic_only(void) {
    int guest = cc_guest();
    return guest == CC_GUEST_TDX
        || (guest == CC_GUEST_SEV_SNP && (rdmsr(MSR_SEV_STATUS) & (1 << 18 | 1 << 5)) != 0);
}

#endif
