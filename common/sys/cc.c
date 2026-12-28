#if defined(UEFI) && (defined(__x86_64__) || defined(__aarch64__))

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdnoreturn.h>
#include <efi.h>
#include <libfdt.h>
#include <sys/cc.h>
#include <lib/acpi.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <mm/efi_pt.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <sys/cpu.h>
#include <sys/idt.h>

#if defined(__x86_64__)

#define MSR_GHCB 0xc0010130
#define MSR_SEV_STATUS 0xc0010131
#define MSR_VIRTUAL_TOM 0xc0010135

#define SIZE_4KIB ((uint64_t)0x1000)
#define SIZE_2MIB ((uint64_t)0x200000)

static uint64_t private_bit = 0;
static uint64_t shared_bit = 0;

// AMD SVSM 58019 rev. 1.01, Table 1; all 0 without an SVSM
static struct {
    uint64_t base;
    uint64_t size;
    uint64_t calling_area;
    uint32_t max_version;
    uint8_t guest_vmpl;
} svsm;

#define SECRETS_SVSM ((size_t)0x140)

// AMD GHCB 56421 rev. 2.04, Table 5
#define SNP_BLOB_GUID \
    { 0x067b1f5f, 0xcf26, 0x44c5, { 0x85, 0x54, 0x93, 0xd7, 0x77, 0x91, 0x2d, 0x42 } }

struct snp_blob {
    uint32_t header;
    uint16_t version;
    uint16_t reserved;
    uint64_t secrets;
    uint32_t secrets_size;
};

static void find_svsm(void) {
    struct efi_guid guid = SNP_BLOB_GUID;

    for (size_t i = 0; i < gST->number_of_table_entries; i++) {
        const struct efi_configuration_table *table = &gST->configuration_table[i];
        if (memcmp(&table->vendor_guid, &guid, sizeof(struct efi_guid)) != 0) {
            continue;
        }

        const struct snp_blob *blob = table->vendor_table;
        if (blob->secrets_size >= SECRETS_SVSM + sizeof(svsm)) {
            memcpy(&svsm, (const void *)(uintptr_t)blob->secrets + SECRETS_SVSM, sizeof(svsm));
        }
        return;
    }
}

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
        find_svsm();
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

const char *cc_guest_name(void) {
    switch (cc_guest()) {
        case CC_GUEST_TDX: {
            return "TDX";
        }
        case CC_GUEST_SEV: {
            return "SEV";
        }
        case CC_GUEST_SEV_ES: {
            return "SEV-ES";
        }
        case CC_GUEST_SEV_SNP: {
            return "SEV-SNP";
        }
        default: {
            break;
        }
    }

    // Type 1 is isolated by Hyper-V alone (mu_msvm v26.0.80, HvGuestCpuid.h).
    switch (isolation & 0xf) {
        case 2: {
            return "SEV-SNP";
        }
        case 3: {
            return "TDX";
        }
        default: {
            return NULL;
        }
    }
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

uint64_t cc_memory_bit(uint64_t base, uint64_t *top) {
    if (cc_guest() == CC_GUEST_NONE) {
        return 0;
    }

    const struct efi_memory_descriptor *entry = pmm_find_uefi_memory(base, top);
    return entry != NULL && is_ram(entry) ? private_bit : shared_bit;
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

void cc_svsm_memory(uint64_t *base, uint64_t *top) {
    (void)cc_guest();
    *base = svsm.base;
    *top = svsm.base + svsm.size;
}

bool cc_is_page_of_type(uint64_t address, uint32_t type) {
    uint64_t top = UINT64_MAX;
    const struct efi_memory_descriptor *entry = pmm_find_uefi_memory(address, &top);
    return address % SIZE_4KIB == 0 && entry != NULL && entry->type == type;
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

// Intel TDX Module ABI Specification 348551-009, 3.1
#define TDX_STATUS_ERROR ((uint64_t)1 << 63)
#define TDX_STATUS_CLASS(status) ((status) >> 40 & 0xff)
#define TDX_STATUS_CLASS_BUSY 2

// TDG.MEM.PAGE.ACCEPT (Intel TDX Module ABI Specification 348551-009, 5.6.3)
static bool tdx_accept_page(uint64_t address, uint64_t size) {
    uint64_t status;

    do {
        // The leaf goes in where the status comes out.
        status = 6;
        asm volatile (
            ".byte 0x66, 0x0f, 0x01, 0xcc"
            : [status] "+a"(status)
            : [page] "c"(address | (size == SIZE_2MIB ? 1 : 0))
            : "cc", "memory"
        );
        // A page is only busy while the host works on it (Intel TDX Module
        // Base Specification 348549-009, 9.10.3).
    } while (TDX_STATUS_CLASS(status) == TDX_STATUS_CLASS_BUSY);

    // At 2MiB, the warning of an accepted page may be about a part of it.
    return size == SIZE_2MIB ? status >> 32 == 0 : (status & TDX_STATUS_ERROR) == 0;
}

// AMD GHCB 56421 rev. 2.04, Table 3
struct ghcb {
    uint8_t reserved_0[0x1f8];
    uint64_t rax;
    uint8_t reserved_1[0x108];
    uint64_t rcx;
    uint64_t rdx;
    uint8_t reserved_2[0x78];
    uint64_t exit_code;
    uint64_t exit_info_1;
    uint64_t exit_info_2;
    uint64_t scratch;
    uint8_t reserved_3[0x40];
    uint64_t valid_bitmap[2];
    uint8_t reserved_4[0x400];
    uint8_t shared_buffer[0x7f0];
    uint8_t reserved_5[0xa];
    uint16_t protocol_version;
    uint32_t usage;
};

// Whether the firmware gave the host its GHCB's address with the shared bit
static bool ghcb_has_shared_bit = false;

// The host can change the MSR (AMD APM 24593 rev. 3.46, 15.35.7), and must not
// have private memory written to by it.
static volatile struct ghcb *firmware_ghcb(void) {
    uint64_t address = rdmsr(MSR_GHCB);
    uintptr_t mapping = address % SIZE_4KIB == 0 ? efi_pt_find_shared(address) : 0;
    if (mapping == 0) {
        return NULL;
    }

    ghcb_has_shared_bit = (address & shared_bit) != 0;
    volatile struct ghcb *ghcb = (volatile struct ghcb *)mapping;
    ghcb->valid_bitmap[0] = 0;
    ghcb->valid_bitmap[1] = 0;
    return ghcb;
}

static void ghcb_set(volatile struct ghcb *ghcb, size_t offset, uint64_t value) {
    *(volatile uint64_t *)((uintptr_t)ghcb + offset) = value;
    ghcb->valid_bitmap[offset / 8 / 64] |= (uint64_t)1 << (offset / 8 % 64);
}

// Returns whether the host took the exit, and leaves no field set (AMD GHCB
// 56421 rev. 2.04, 4.1).
static bool ghcb_exit(
    volatile struct ghcb *ghcb,
    uint64_t code,
    uint64_t info_1,
    uint64_t info_2
) {
    ghcb_set(ghcb, offsetof(struct ghcb, exit_code), code);
    ghcb_set(ghcb, offsetof(struct ghcb, exit_info_1), info_1);
    ghcb_set(ghcb, offsetof(struct ghcb, exit_info_2), info_2);
    // The host may know the GHCB by another address than it is mapped at.
    uint64_t buffer = rdmsr(MSR_GHCB) + offsetof(struct ghcb, shared_buffer);
    ghcb_set(ghcb, offsetof(struct ghcb, scratch), buffer);
    // Version 2 came with SEV-SNP (AMD GHCB 56421 rev. 2.04, 2.4.2).
    ghcb->protocol_version = cc_guest() == CC_GUEST_SEV_SNP ? 2 : 1;
    ghcb->usage = 0;

    // Older assemblers lack vmgexit.
    asm volatile (".byte 0xf3, 0x0f, 0x01, 0xd9" ::: "memory");

    ghcb->valid_bitmap[0] = 0;
    ghcb->valid_bitmap[1] = 0;
    return (uint32_t)ghcb->exit_info_1 == 0;
}

// AMD GHCB 56421 rev. 2.04, 4.1.6
#define EXIT_CODE_PAGE_STATE 0x80000010
#define PAGE_STATE_ENTRIES 253
#define PAGE_STATE_PRIVATE ((uint64_t)1 << 52)
#define PAGE_STATE_SHARED ((uint64_t)2 << 52)
#define PAGE_STATE_2MIB ((uint64_t)1 << 56)
#define PAGE_STATE_CURRENT_PAGE ((uint64_t)0xfff)
#define PAGE_STATE_UNCHANGED ((uint64_t)3 << 32 | 1)
#define PAGE_STATE_OVERLAP ((uint64_t)3 << 32 | 2)

struct page_state_change {
    uint16_t current_entry;
    uint16_t end_entry;
    uint32_t reserved;
    uint64_t entries[PAGE_STATE_ENTRIES];
};

static uint64_t largest_page_at(uint64_t base, uint64_t top) {
    return base % SIZE_2MIB == 0 && top - base >= SIZE_2MIB ? SIZE_2MIB : SIZE_4KIB;
}

// Where the host stops within 2MiB, the rest goes by 4KiB. It can change the
// request at any time, so what matters is read once.
static void snp_assign_pages(volatile struct ghcb *ghcb, uint64_t base, uint64_t top) {
    volatile struct page_state_change *change = (volatile void *)ghcb->shared_buffer;
    uint64_t starts[PAGE_STATE_ENTRIES + 1];
    // What is below this goes by 4KiB.
    uint64_t split_top = base;

    while (base < top) {
        size_t count = 0;
        starts[0] = base;
        for (; count < PAGE_STATE_ENTRIES && starts[count] < top; count++) {
            uint64_t start = starts[count];
            uint64_t size = start < split_top ? SIZE_4KIB : largest_page_at(start, top);
            change->entries[count] = start | PAGE_STATE_PRIVATE
                                   | (size == SIZE_2MIB ? PAGE_STATE_2MIB : 0);
            starts[count + 1] = start + size;
        }
        change->current_entry = 0;
        change->end_entry = count - 1;
        change->reserved = 0;

        // The host may return before it is done.
        bool taken;
        uint64_t reason;
        size_t current;
        do {
            taken = ghcb_exit(ghcb, EXIT_CODE_PAGE_STATE, 0, 0);
            reason = ghcb->exit_info_2;
            current = change->current_entry;
        } while (taken && reason == 0 && current < count);

        bool is_done = current >= count;
        bool is_2mib = !is_done && starts[current + 1] - starts[current] == SIZE_2MIB;
        bool goes_on = reason == 0 || reason == PAGE_STATE_UNCHANGED
                    || (is_2mib && reason == PAGE_STATE_OVERLAP);
        if (!taken || !goes_on) {
            panic(false, "cc: The host refused to assign memory from %X on (%X)", base, reason);
        }

        base = starts[is_done ? count : current];
        if (is_2mib) {
            split_top = base + SIZE_2MIB;
            base += (change->entries[current] & PAGE_STATE_CURRENT_PAGE) * SIZE_4KIB;
        } else if (!is_done) {
            base += SIZE_4KIB;
        }
    }
}

// These return 0 on success (AMD APM 24594 rev. 3.39).
static uint32_t pvalidate(uintptr_t address, bool is_2mib, bool validate) {
    uint64_t result = address;
    asm volatile (
        // Older assemblers lack pvalidate.
        ".byte 0xf2, 0x0f, 0x01, 0xff"
        : [result] "+a"(result)
        : [is_2mib] "c"((uint64_t)is_2mib), [validate] "d"((uint64_t)validate)
        : "cc", "memory"
    );
    return (uint32_t)result;
}

static uint32_t rmpadjust(uintptr_t address, uint64_t attributes) {
    uint64_t result = address;
    asm volatile (
        // Older assemblers lack rmpadjust.
        ".byte 0xf3, 0x0f, 0x01, 0xfe"
        : [result] "+a"(result)
        : [is_2mib] "c"((uint64_t)0), [attributes] "d"(attributes)
        : "cc", "memory"
    );
    return (uint32_t)result;
}

// AMD GHCB 56421 rev. 2.04, 2.3.1
#define GHCB_MSR_RUN_VMPL_0 0x016
#define GHCB_MSR_RUN_VMPL_RESPONSE 0x017

// AMD SVSM 58019 rev. 1.01, Table 4 and 6.3
#define SVSM_SUCCESS 0
#define SVSM_INCOMPLETE 0x80000000
#define SVSM_BUSY 0x80000007
#define SVSM_SIZE_MISMATCH 0x80001006
// The host refused to run the SVSM.
#define SVSM_NOT_RUN UINT32_MAX

// AMD SVSM 58019 rev. 1.01, 6.3
#define SVSM_CORE_PVALIDATE 1
#define SVSM_PAGE_2MIB ((uint64_t)1 << 0)
#define SVSM_PAGE_VALIDATE ((uint64_t)1 << 2)
#define SVSM_PAGE_IGNORE_UNCHANGED ((uint64_t)1 << 3)

// AMD SVSM 58019 rev. 1.01, Tables 2 and 8
struct svsm_calling_area {
    uint8_t call_pending;
    uint8_t reserved_0[7];
    uint16_t page_count;
    uint16_t next_page;
    uint32_t reserved_1;
    uint64_t pages[510];
};

_Static_assert(sizeof(struct svsm_calling_area) == 0x1000, "The calling area is a page.");

// The host may return without having run the SVSM, which only the pending flag
// tells, or run it unasked, for which the flag is taken back in one step (AMD
// SVSM 58019 rev. 1.01, chapter 5).
static uint32_t svsm_call(uint64_t call, uint64_t rcx, uint64_t rdx, uint64_t r8_value) {
    volatile struct svsm_calling_area *area = (volatile void *)(uintptr_t)svsm.calling_area;
    uint64_t ghcb = rdmsr(MSR_GHCB);
    uint32_t result;

    do {
        uint64_t rax = call;
        uint8_t pending = 0;

        wrmsr(MSR_GHCB, GHCB_MSR_RUN_VMPL_0);
        area->call_pending = 1;
        register uint64_t r8 asm ("r8") = r8_value;
        asm volatile (
            ".byte 0xf3, 0x0f, 0x01, 0xd9"
            : [rax] "+a"(rax), [r8] "+r"(r8)
            : [rcx] "c"(rcx), [rdx] "d"(rdx)
            : "memory"
        );
        asm volatile (
            "xchgb %[pending], %[call_pending]"
            : [pending] "+q"(pending), [call_pending] "+m"(area->call_pending)
            :
            : "memory"
        );
        bool host_ran_it = rdmsr(MSR_GHCB) == GHCB_MSR_RUN_VMPL_RESPONSE;
        wrmsr(MSR_GHCB, ghcb);

        if (pending == 0) {
            result = (uint32_t)rax;
        } else {
            result = host_ran_it ? SVSM_BUSY : SVSM_NOT_RUN;
        }
    } while (result == SVSM_BUSY || result == SVSM_INCOMPLETE);

    return result;
}

static bool svsm_pvalidate(uint64_t base, uint64_t top, bool validate) {
    volatile struct svsm_calling_area *area = (volatile void *)(uintptr_t)svsm.calling_area;
    uint64_t flags = SVSM_PAGE_IGNORE_UNCHANGED | (validate ? SVSM_PAGE_VALIDATE : 0);
    // What is below this goes by 4KiB.
    uint64_t split_top = base;

    while (base < top) {
        uint64_t end = base;
        size_t count = 0;
        for (; count < SIZEOF_ARRAY(area->pages) && end < top; count++) {
            uint64_t size = end < split_top ? SIZE_4KIB : largest_page_at(end, top);
            area->pages[count] = end | flags | (size == SIZE_2MIB ? SVSM_PAGE_2MIB : 0);
            end += size;
        }
        area->page_count = count;
        area->next_page = 0;
        area->reserved_1 = 0;

        uintptr_t list = (uintptr_t)&area->page_count;
        uint32_t result = svsm_call(SVSM_CORE_PVALIDATE, list, 0, 0);
        if (result == SVSM_SUCCESS) {
            base = end;
            continue;
        }

        size_t failed = area->next_page;
        if (result != SVSM_SIZE_MISMATCH || failed >= count
         || (area->pages[failed] & SVSM_PAGE_2MIB) == 0) {
            return false;
        }
        base = ALIGN_DOWN(area->pages[failed], SIZE_2MIB);
        split_top = base + SIZE_2MIB;
    }

    return true;
}

static bool snp_accept_page(uint64_t address, uint64_t size) {
    return pvalidate(address, size == SIZE_2MIB, true) == 0;
}

// This evicts what the host may have left in the caches for these pages
// (AMD-SB-3014).
static void evict_lines(uint64_t base, uint64_t top) {
    for (uintptr_t page = base; page < top; page += SIZE_4KIB) {
        (void)mminb(page);
        (void)mminb(page + SIZE_4KIB - 1);
    }
}

static void accept_pages(
    uint64_t base,
    uint64_t top,
    bool (*accept)(uint64_t address, uint64_t size)
) {
    while (base < top) {
        uint64_t size = largest_page_at(base, top);

        // The host may back 2MiB by 4KiB pages.
        if (size == SIZE_2MIB && !accept(base, size)) {
            size = SIZE_4KIB;
        }
        if (size == SIZE_4KIB && !accept(base, size)) {
            panic(false, "cc: Could not accept the memory at %X", base);
        }
        base += size;
    }
}

static bool snp_accept_memory(uint64_t base, uint64_t top) {
    volatile struct ghcb *ghcb = firmware_ghcb();
    if (ghcb == NULL) {
        return false;
    }

    // Outside of VMPL 0, pvalidate faults, while rmpadjust only fails. In VMPL
    // 0, this one changes nothing.
    uintptr_t own_page = ALIGN_DOWN((uintptr_t)&private_bit, SIZE_4KIB);
    if (svsm.size == 0 && rmpadjust(own_page, 1) != 0) {
        return false;
    }

    // This is COHERENCY_SFW_NO (AMD APM 24594 rev. 3.39, E.4.17).
    uint32_t eax, ebx, ecx, edx;
    bool coherent = cpuid(0x8000001f, 0, &eax, &ebx, &ecx, &edx) && ebx >> 31 != 0;

    snp_assign_pages(ghcb, base, top);
    if (svsm.size == 0) {
        accept_pages(base, top, snp_accept_page);
    } else if (!svsm_pvalidate(base, top, true)) {
        panic(false, "cc: The SVSM could not accept the memory from %X on", base);
    }
    if (!coherent) {
        evict_lines(base, top);
    }

    return true;
}

bool cc_accept_memory(uint64_t base, uint64_t top) {
    switch (cc_guest()) {
        case CC_GUEST_TDX: {
            accept_pages(base, top, tdx_accept_page);
            return true;
        }
        case CC_GUEST_SEV_SNP: {
            return snp_accept_memory(base, top);
        }
        default: {
            return false;
        }
    }
}

// What cc_exception.asm_uefi_x86_64 leaves on the stack
struct exception_frame {
    // In the order of their encodings; %rsp is meaningless
    uint64_t registers[16];
    uint64_t error;
    uintptr_t rip;
    uint64_t cs, rflags, rsp, ss;
};

#define REGISTER_RAX 0
#define REGISTER_RCX 1
#define REGISTER_RDX 2

#define VECTOR_VE 20
#define VECTOR_VC 29

// Error codes of #VC (AMD APM 24593 rev. 3.46, appendix C; GHCB 56421 rev.
// 2.04, Table 7)
#define EXIT_CODE_MSR 0x7c
#define EXIT_CODE_NPF 0x400
#define EXIT_CODE_MMIO_READ 0x80000001
#define EXIT_CODE_MMIO_WRITE 0x80000002

// AMD GHCB 56421 rev. 2.04, 2.3.1
#define GHCB_MSR_REGISTER 0x012
#define GHCB_MSR_REGISTER_RESPONSE 0x013
#define GHCB_MSR_PAGE_STATE 0x014
#define GHCB_MSR_PAGE_STATE_RESPONSE 0x015
#define GHCB_MSR_FEATURES 0x080

static uint64_t ghcb_msr_request(uint64_t request) {
    uint64_t ghcb = rdmsr(MSR_GHCB);
    wrmsr(MSR_GHCB, request);
    asm volatile (".byte 0xf3, 0x0f, 0x01, 0xd9" ::: "memory");
    uint64_t response = rdmsr(MSR_GHCB);
    wrmsr(MSR_GHCB, ghcb);
    return response;
}

void cc_vc_entry(void);
void cc_handle_vc(struct exception_frame *frame);

// Of the last application processor started
static volatile struct ghcb *ap_ghcb = NULL;

static noreturn void hang(void) {
    for (;;) {
        asm volatile ("pause" ::: "memory");
    }
}

static void emulate_msr(struct exception_frame *frame) {
    uint64_t *registers = frame->registers;
    // wrmsr is 0x0f 0x30, and rdmsr 0x0f 0x32.
    bool is_write = ((const uint8_t *)frame->rip)[1] == 0x30;

    ghcb_set(ap_ghcb, offsetof(struct ghcb, rax), registers[REGISTER_RAX]);
    ghcb_set(ap_ghcb, offsetof(struct ghcb, rcx), registers[REGISTER_RCX]);
    ghcb_set(ap_ghcb, offsetof(struct ghcb, rdx), registers[REGISTER_RDX]);
    // An MSR that the host does not have reads as 0.
    bool taken = ghcb_exit(ap_ghcb, EXIT_CODE_MSR, is_write ? 1 : 0, 0);
    if (!is_write) {
        registers[REGISTER_RAX] = taken ? (uint32_t)ap_ghcb->rax : 0;
        registers[REGISTER_RDX] = taken ? (uint32_t)ap_ghcb->rdx : 0;
    }
    frame->rip += 2;
}

// mmind() and mmoutd() are a movl with the address in a register alone.
static void emulate_mmio(struct exception_frame *frame) {
    const uint8_t *code = (const uint8_t *)frame->rip;
    uint8_t rex = (*code & 0xf0) == 0x40 ? *code++ : 0;
    uint8_t opcode = *code++;
    uint8_t modrm = *code++;
    size_t source = (modrm >> 3 & 7) | (rex & 4) << 1;
    size_t base = (modrm & 7) | (rex & 1) << 3;
    volatile uint32_t *buffer = (volatile uint32_t *)ap_ghcb->shared_buffer;

    // %r12 takes a SIB byte, and %rbp and %r13 a displacement.
    if ((modrm & 7) == 4) {
        code++;
    }
    if (modrm >> 6 == 1) {
        code++;
    }

    switch (opcode) {
        case 0x8b: {
            ghcb_exit(ap_ghcb, EXIT_CODE_MMIO_READ, frame->registers[base], 4);
            frame->registers[source] = *buffer;
            break;
        }
        case 0x89: {
            *buffer = (uint32_t)frame->registers[source];
            ghcb_exit(ap_ghcb, EXIT_CODE_MMIO_WRITE, frame->registers[base], 4);
            break;
        }
        case 0xc7: {
            uint32_t immediate;
            memcpy(&immediate, code, sizeof(uint32_t));
            code += sizeof(uint32_t);
            *buffer = immediate;
            ghcb_exit(ap_ghcb, EXIT_CODE_MMIO_WRITE, frame->registers[base], 4);
            break;
        }
        default: {
            hang();
        }
    }
    frame->rip = (uintptr_t)code;
}

void cc_handle_vc(struct exception_frame *frame) {
    switch (frame->error) {
        case EXIT_CODE_MSR: {
            emulate_msr(frame);
            break;
        }
        case EXIT_CODE_NPF: {
            emulate_mmio(frame);
            break;
        }
        default: {
            hang();
        }
    }
}

// Intel SDM 325462-093 Vol. 3D, appendix C; also functions of TDG.VP.VMCALL
// (Intel GHCI 348552-007, 3.10 and 3.11)
#define EXIT_REASON_RDMSR 31
#define EXIT_REASON_WRMSR 32

void cc_ve_entry(void);
void cc_handle_ve(struct exception_frame *frame);

// Calls the host by TDG.VP.VMCALL (Intel TDX Module ABI Specification
// 348551-009, 5.6.26), and returns its answer, or 0 where it refuses.
static uint64_t tdx_host_call(uint64_t function, uint64_t argument_1, uint64_t argument_2) {
    uint64_t leaf = 0;
    register uint64_t status asm ("r10") = 0;
    register uint64_t answer asm ("r11") = function;
    register uint64_t r12 asm ("r12") = argument_1;
    register uint64_t r13 asm ("r13") = argument_2;
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [status] "+r"(status), [answer] "+r"(answer), [r12] "+r"(r12),
          [r13] "+r"(r13)
        // The host sees these registers.
        : [shared] "c"((uint64_t)0xf << 10)
        : "memory"
    );
    return leaf == 0 && status == 0 ? answer : 0;
}

void cc_handle_ve(struct exception_frame *frame) {
    uint64_t *registers = frame->registers;
    // This is TDG.VP.VEINFO.GET (Intel TDX Module ABI Specification
    // 348551-009, 5.6.25).
    uint64_t leaf = 3;
    uint64_t reason;
    register uint64_t length asm ("r10");
    asm volatile (
        ".byte 0x66, 0x0f, 0x01, 0xcc"
        : [leaf] "+a"(leaf), [reason] "=c"(reason), [length] "=r"(length)
        :
        : "rdx", "r8", "r9", "r11", "memory"
    );
    uint64_t rip = frame->rip + (uint32_t)length;

    if (leaf == 0 && reason == EXIT_REASON_RDMSR) {
        uint64_t value = tdx_host_call(reason, (uint32_t)registers[REGISTER_RCX], 0);
        registers[REGISTER_RAX] = (uint32_t)value;
        registers[REGISTER_RDX] = value >> 32;
    } else if (leaf == 0 && reason == EXIT_REASON_WRMSR) {
        uint64_t value = registers[REGISTER_RDX] << 32 | (uint32_t)registers[REGISTER_RAX];
        tdx_host_call(reason, (uint32_t)registers[REGISTER_RCX], value);
    } else {
        hang();
    }
    frame->rip = rip;
}

static void set_gate(struct idt_entry *gate, void (*entry)(void)) {
    uint16_t cs;
    asm volatile ("movw %%cs, %[cs]" : [cs] "=r"(cs) :: "memory");

    gate->offset_lo = (uint16_t)(uintptr_t)entry;
    gate->selector = cs;
    gate->type_attr = 0x8e;
    gate->offset_mid = (uint16_t)((uintptr_t)entry >> 16);
    gate->offset_hi = (uint32_t)((uintptr_t)entry >> 32);
}

void cc_handle_exceptions(void) {
    // Limine runs at another address here than on the bootstrap processor.
    static struct idt_entry idt[VECTOR_VC + 1];
    set_gate(&idt[VECTOR_VE], cc_ve_entry);
    set_gate(&idt[VECTOR_VC], cc_vc_entry);
    struct idtr idtr = { sizeof(idt) - 1, (uintptr_t)idt };
    asm volatile ("lidtq %[idtr]" :: [idtr] "m"(idtr) : "memory");

    if (cc_guest() == CC_GUEST_TDX) {
        return;
    }

    memset((void *)ap_ghcb, 0, SIZE_4KIB);
    // Only the firmware tells which form of the address the host takes.
    uint64_t ghcb = (uintptr_t)ap_ghcb | (ghcb_has_shared_bit ? shared_bit : 0);
    if (cc_guest() == CC_GUEST_SEV_SNP
     && ghcb_msr_request(ghcb | GHCB_MSR_REGISTER) != (ghcb | GHCB_MSR_REGISTER_RESPONSE)) {
        hang();
    }
    wrmsr(MSR_GHCB, ghcb);
}

static uintptr_t ap_ghcbs = 0;
static size_t ap_ghcb_count = 0;
static size_t ap_ghcbs_used = 0;
static size_t ap_ghcb_stride = SIZE_4KIB;
static uintptr_t ap_calling_areas = 0;

// Returns blocks aligned to their size that every memory map reserves, or 0.
static uintptr_t reserve_blocks(size_t count, size_t block_size) {
    uint64_t size = count * block_size;
    void *pages = ext_mem_alloc_type_aligned(size, MEMMAP_BOOTLOADER_RECLAIMABLE, block_size);

    // Loaders must not allocate EfiReservedMemoryType (UEFI 2.11 section
    // 7.2.1).
    bool reserved = pmm_give_to_firmware(pages, size, EFI_RUNTIME_SERVICES_DATA);
    return reserved ? (uintptr_t)pages : 0;
}

void cc_reserve_ap_memory(size_t count) {
    // The host of a TD takes its requests in registers.
    if (cc_guest() == CC_GUEST_TDX) {
        return;
    }

    if (cc_guest() == CC_GUEST_SEV_SNP) {
        // The page after each is its processor's VMSA, which so never starts
        // at a 2MiB boundary (AMD Revision Guides 56683 rev. 1.08 and 57095
        // rev. 1.05, erratum 1467).
        ap_ghcb_stride = 2 * SIZE_4KIB;
    }
    ap_ghcbs = reserve_blocks(count, ap_ghcb_stride);
    ap_ghcb_count = ap_ghcbs != 0 ? count : 0;

    if (svsm.size != 0) {
        ap_calling_areas = reserve_blocks(count, SIZE_4KIB);
        ap_ghcb_count = ap_calling_areas != 0 ? ap_ghcb_count : 0;
    }
}

void cc_map_ap_memory(pagemap_t pagemap, bool shared) {
    uint64_t flags = VMM_FLAG_WRITE | (shared ? shared_bit : private_bit);
    for (size_t i = 0; i < ap_ghcb_count; i++) {
        uintptr_t ghcb = ap_ghcbs + i * ap_ghcb_stride;
        map_pages(pagemap, ghcb, ghcb, flags, SIZE_4KIB);
    }
}

// Gives a page to the host (AMD GHCB 56421 rev. 2.04, 4.1.6).
static bool snp_share_page(uintptr_t page) {
    uint64_t request = PAGE_STATE_SHARED | page | GHCB_MSR_PAGE_STATE;
    bool rescinded = svsm.size != 0
                   ? svsm_pvalidate(page, page + SIZE_4KIB, false)
                   : pvalidate(page, false, false) == 0;
    return rescinded && ghcb_msr_request(request) == GHCB_MSR_PAGE_STATE_RESPONSE;
}

static bool take_ghcb(void) {
    if (ap_ghcbs_used == ap_ghcb_count) {
        return false;
    }

    uintptr_t ghcb = ap_ghcbs + ap_ghcbs_used++ * ap_ghcb_stride;

    // The private and shared mappings of a page need not be coherent (AMD APM
    // 24593 rev. 3.46, 15.34.7).
    for (uintptr_t line = ghcb; line < ghcb + SIZE_4KIB; line += 64) {
        asm volatile ("clflush (%[line])" :: [line] "r"(line) : "memory");
    }
    asm volatile ("mfence" ::: "memory");

    if (cc_guest() == CC_GUEST_SEV_SNP && !snp_share_page(ghcb)) {
        return false;
    }

    ap_ghcb = (volatile struct ghcb *)ghcb;
    return true;
}

// AMD GHCB 56421 rev. 2.04, Table 7
#define EXIT_CODE_AP_JUMP_TABLE 0x80000005
#define AP_JUMP_TABLE_GET 1

bool cc_set_ap_vector(uintptr_t page) {
    volatile struct ghcb *ghcb = cc_guest() == CC_GUEST_SEV_ES ? firmware_ghcb() : NULL;
    if (ghcb == NULL || !ghcb_exit(ghcb, EXIT_CODE_AP_JUMP_TABLE, AP_JUMP_TABLE_GET, 0)) {
        return false;
    }

    // The table holds the IP and CS that a SIPI sends a processor to. The host
    // gives its address, and must not have other memory written to by it (AMD
    // GHCB 56421 rev. 2.04, 4.3.1.1).
    uintptr_t table = ghcb->exit_info_2;
    if (table == 0 || !cc_is_page_of_type(table, EFI_RESERVED_MEMORY_TYPE) || !take_ghcb()) {
        return false;
    }
    *(volatile uint32_t *)table = (uint32_t)(page / 16) << 16;
    return true;
}

struct vmsa_segment {
    uint16_t selector;
    uint16_t attributes;
    uint32_t limit;
    uint64_t base;
};

// AMD APM 24593 rev. 3.46, Table B-4
struct vmsa {
    struct vmsa_segment es, cs, ss, ds, fs, gs, gdtr, ldtr, idtr, tr;
    uint8_t reserved_0[0x2a];
    uint8_t vmpl;
    uint8_t cpl;
    uint32_t reserved_1;
    uint64_t efer;
    uint8_t reserved_2[0x70];
    uint64_t cr4, cr3, cr0, dr7, dr6, rflags, rip;
    uint8_t reserved_3[0x58];
    uint64_t rsp;
    uint8_t reserved_4[0x88];
    uint64_t pat;
    uint8_t reserved_5[0xa8];
    uint64_t rbx;
    uint8_t reserved_6[0x90];
    uint64_t sev_features;
    uint8_t reserved_7[0x10];
    uint64_t virtual_tom;
    uint8_t reserved_8[0x18];
    uint64_t xcr0;
    uint8_t reserved_9[0x18];
    uint32_t mxcsr;
    uint16_t x87_ftw, x87_fsw, x87_fcw;
};

_Static_assert(offsetof(struct vmsa, rip) == 0x178, "The VMSA has RIP at 0x178.");
_Static_assert(offsetof(struct vmsa, sev_features) == 0x3b0, "The VMSA has these at 0x3b0.");
_Static_assert(offsetof(struct vmsa, virtual_tom) == 0x3c8, "The VMSA has vTOM at 0x3c8.");
_Static_assert(offsetof(struct vmsa, x87_fcw) == 0x410, "The VMSA has the FCW at 0x410.");

#define RMPADJUST_VMSA ((uint64_t)1 << 16)
// A processor still runs on the page (AMD APM 24593 rev. 3.46, 15.36.12).
#define RMP_IN_USE 3

// AMD SVSM 58019 rev. 1.01, 6.4 and 6.5
#define SVSM_CORE_CREATE_VCPU 2
#define SVSM_CORE_DELETE_VCPU 3
#define SVSM_IN_USE 0x80001003

// AMD GHCB 56421 rev. 2.04, 4.1.9
#define EXIT_CODE_AP_CREATION 0x80000013
#define AP_CREATE_NOW 1
#define AP_DESTROY 2
// AMD GHCB 56421 rev. 2.04, Table 1
#define HOST_FEATURE_AP_CREATION ((uint64_t)1 << 1)

// ReflectVC, RestrictedInjection, AlternateInjection, SecureTSC, SecureAvic,
// and EnhSmtProtection need more of a VMSA than this gives.
#define FEATURES_REFUSED ((uint64_t)0x3021c)

static void delete_vmsa(uintptr_t page) {
    uint32_t result;

    // The host may not have taken the processor off it yet.
    do {
        result = svsm.size != 0
               ? svsm_call(SVSM_CORE_DELETE_VCPU, page, 0, 0)
               : rmpadjust(page, 1);
    } while (result == RMP_IN_USE || result == SVSM_IN_USE);

    if (result != 0) {
        panic(false, "cc: Could not delete the VMSA at %X (%x)", (uint64_t)page, result);
    }
}

static bool create_vmsa(uintptr_t page, uint32_t lapic_id) {
    if (svsm.size != 0) {
        // The SVSM may keep a page that it refuses, so take_ghcb() makes sure
        // that no other processor gets the same one.
        uintptr_t calling_area = ap_calling_areas + ap_ghcbs_used * SIZE_4KIB;
        memset((void *)calling_area, 0, SIZE_4KIB);
        return take_ghcb()
            && svsm_call(SVSM_CORE_CREATE_VCPU, page, calling_area, lapic_id) == SVSM_SUCCESS;
    }

    // This fails outside of VMPL 0, where pvalidate would fault.
    if (rmpadjust(page, 1 | RMPADJUST_VMSA) != 0) {
        return false;
    }
    if (!take_ghcb()) {
        delete_vmsa(page);
        return false;
    }
    return true;
}

bool cc_snp_start_ap(uint32_t lapic_id, const struct cc_ap_state *state) {
    // These start at bit 2 (AMD APM 24593 rev. 3.46, Table 15-32).
    uint64_t features = rdmsr(MSR_SEV_STATUS) >> 2;
    size_t index = ap_ghcbs_used;

    if ((features & FEATURES_REFUSED) != 0 || index == ap_ghcb_count
     || (ghcb_msr_request(GHCB_MSR_FEATURES) >> 12 & HOST_FEATURE_AP_CREATION) == 0) {
        return false;
    }

    // EFER.SVME has to be set (AMD APM 24593 rev. 3.46, 15.5.1). The segments
    // are the GDT's, and the rest is as after a reset (Table 14-1).
    struct vmsa *vmsa = (struct vmsa *)(ap_ghcbs + index * ap_ghcb_stride + SIZE_4KIB);
    struct vmsa_segment data = { 0x30, 0x093, 0, 0 };
    memset(vmsa, 0, SIZE_4KIB);
    vmsa->vmpl = svsm.guest_vmpl;
    vmsa->cs = (struct vmsa_segment){ 0x28, 0x29b, 0, 0 };
    vmsa->ds = vmsa->es = vmsa->fs = vmsa->gs = vmsa->ss = data;
    vmsa->tr = (struct vmsa_segment){ 0x38, 0x08b, 0, 0 };
    vmsa->gdtr.limit = state->gdt.limit;
    vmsa->gdtr.base = state->gdt.ptr;
    vmsa->efer = state->efer | 1 << 12;
    vmsa->cr0 = state->cr0;
    vmsa->cr3 = state->cr3;
    vmsa->cr4 = state->cr4;
    vmsa->dr6 = 0xffff0ff0;
    vmsa->dr7 = 0x400;
    vmsa->rflags = 2;
    vmsa->rip = state->rip;
    vmsa->rsp = state->rsp;
    vmsa->rbx = state->rbx;
    vmsa->pat = 0x010500070406;
    vmsa->sev_features = features;
    // This is ignored without vTOM.
    vmsa->virtual_tom = shared_bit;
    vmsa->xcr0 = 1;
    vmsa->mxcsr = 0x1f80;
    vmsa->x87_ftw = 0x5555;
    vmsa->x87_fcw = 0x40;

    volatile struct ghcb *ghcb = firmware_ghcb();
    if (ghcb == NULL || !create_vmsa((uintptr_t)vmsa, lapic_id)) {
        return false;
    }
    ghcb_set(ghcb, offsetof(struct ghcb, rax), features);
    uint64_t request = (uint64_t)lapic_id << 32 | (uint32_t)svsm.guest_vmpl << 16 | AP_CREATE_NOW;
    if (ghcb_exit(ghcb, EXIT_CODE_AP_CREATION, request, (uintptr_t)vmsa)) {
        return true;
    }
    delete_vmsa((uintptr_t)vmsa);
    return false;
}

void cc_snp_stop_ap(uint32_t lapic_id) {
    volatile struct ghcb *ghcb = firmware_ghcb();
    uint64_t request = (uint64_t)lapic_id << 32 | (uint32_t)svsm.guest_vmpl << 16 | AP_DESTROY;
    // A processor that still starts would run in memory that the kernel gets.
    if (ghcb == NULL || !ghcb_exit(ghcb, EXIT_CODE_AP_CREATION, request, 0)) {
        panic(false, "cc: The host refused to stop the processor with APIC ID %u", lapic_id);
    }
    delete_vmsa((uintptr_t)ap_ghcb + SIZE_4KIB);
}

#elif defined(__aarch64__)

// Arm SMCCC DEN0028 1.6 G, 7.2; PSCI DEN0022F.b, 5.1.1 and 5.1.15; RMM DEN0137
// 2.0-rel0, B5.4.22
#define SMCCC_VERSION 0x80000000
#define PSCI_VERSION 0x84000000
#define PSCI_FEATURES 0x8400000a
#define RSI_VERSION 0xc4000190

#define VERSION_1_0 0x10000
#define VERSION_1_1 0x10001

// An SMC may be undefined where the firmware's tables do not ask for it.
static bool psci_uses_smc(void) {
    uint8_t *fadt = acpi_get_table("FACP", 0);
    if (fadt != NULL) {
        uint32_t fadt_length;
        memcpy(&fadt_length, fadt + 4, sizeof(uint32_t));
        // Bit 0 is PSCI_COMPLIANT, and bit 1 is PSCI_USE_HVC (ACPI 6.6, Tables
        // 5.9 and 5.12).
        return fadt_length >= 131 && (fadt[129] & 3) == 1;
    }

    void *dtb = get_device_tree_blob(NULL, 0, false, false);
    if (dtb == NULL) {
        return false;
    }

    int psci = fdt_node_offset_by_compatible(dtb, -1, "arm,psci-1.0");
    const char *method = fdt_getprop(dtb, psci, "method", NULL);
    bool ret = method != NULL && strcmp(method, "smc") == 0;

    pmm_free(dtb, fdt_totalsize(dtb));
    return ret;
}

static int32_t smc(uint32_t function, uint32_t argument) {
    register uint64_t x0 asm ("x0") = function;
    register uint64_t x1 asm ("x1") = argument;
    // SMCCC 1.0 leaves x4 to x17 unpredictable (Arm DEN0028 1.6 G, 2.7).
    asm volatile (
        "smc #0"
        : [x0] "+r"(x0), [x1] "+r"(x1)
        :
        : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
          "x16", "x17", "memory"
    );
    return (int32_t)x0;
}

// Realms run at EL1, and their monitor has RSI_VERSION, whose errors are
// positive (Arm RMM DEN0137 2.0-rel0, B1.1). Before SMCCC 1.1, firmware need
// not take unknown functions well (DEN0028 1.6 G, Appendix B).
static bool is_realm(void) {
    return current_el() == 1 && smc(PSCI_VERSION, 0) >= VERSION_1_0
        && smc(PSCI_FEATURES, SMCCC_VERSION) >= 0 && smc(SMCCC_VERSION, 0) >= VERSION_1_1
        && smc(RSI_VERSION, VERSION_1_0) >= 0;
}

const char *cc_guest_name(void) {
    static bool sought = false;
    static const char *name = NULL;

    if (!sought) {
        name = psci_uses_smc() && is_realm() ? "CCA Realm" : NULL;
        sought = true;
    }
    return name;
}

#endif

#endif
