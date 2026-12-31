#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#if defined(UEFI)
#   include <efi.h>
#endif
#include <lib/libc.h>
#include <lib/acpi.h>
#include <sys/cc.h>
#include <sys/cpu.h>
#include <lib/misc.h>
#include <lib/print.h>
#include <sys/smp.h>
#include <sys/lapic.h>
#include <sys/gdt.h>
#if defined(__x86_64__) || defined(__i386__)
#   include <sys/idt.h>
#endif
#if defined(__loongarch__)
#   include <lib/fb.h>
#endif
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/mtrr.h>
#define LIMINE_NO_POINTERS
#include <limine.h>
#if defined(__riscv)
#include <sys/sbi.h>
#endif
#if defined(__aarch64__) || defined(__loongarch__)
#include <libfdt.h>
#endif

extern symbol smp_trampoline_start;
extern size_t smp_trampoline_size;

#if defined(UEFI) && defined(__x86_64__)
extern size_t smp_trampoline_mode32;
extern size_t smp_trampoline_mode64;
extern symbol smp_gate_start;
extern size_t smp_gate_size;
extern size_t smp_gate_tdx;
extern size_t smp_gate_tdx_32;
#endif

#define AP_START_TIMEOUT_US 5000000
#define AP_START_STALL_US 100

// Answers to a processor that has reported in
#define AP_ANSWER_GO ((uint8_t)1)
#define AP_ANSWER_STAY ((uint8_t)2)

// A processor can still report in long after it was given up on, and stays in
// its copy of the start code then, so the kernel must never get that.
static void keep_start_code(const void *copy, uint64_t size) {
    uint64_t length = ALIGN_UP(size, 4096, return);
    memmap_alloc_range(
        (uintptr_t)copy, length, pmm_kept_memory_type, MEMMAP_BOOTLOADER_RECLAIMABLE, true, false,
        false
    );
}

#if !defined(__x86_64__) && !defined(__i386__)
static bool wait_for_flag(uint64_t *flag) {
    for (size_t i = 0; i < AP_START_TIMEOUT_US / AP_START_STALL_US; i++) {
#if defined(__aarch64__)
        // The processor reports in with its caches off.
        asm volatile (
            "dc civac, %[flag]\n\t"
            "dsb sy"
            :
            : [flag] "r"(flag)
            : "memory"
        );
#endif
        if (locked_read(flag) != 0) {
            return true;
        }
        stall(AP_START_STALL_US);
    }
    return false;
}

static void answer_ap(uint64_t *answer, uint64_t value) {
    *(volatile uint64_t *)answer = value;
#if defined(__aarch64__)
    clean_dcache_poc((uintptr_t)answer, (uintptr_t)answer + sizeof(uint64_t));
#endif
}
#endif

#if defined(__x86_64__) || defined(__i386__)

struct trampoline_passed_info {
    uint8_t smp_tpl_reported_in;
    uint8_t smp_tpl_answer;
    uint8_t  smp_tpl_booted_flag;
    uint8_t  smp_tpl_target_mode;
    uint32_t smp_tpl_pagemap;
    uint32_t smp_tpl_info_struct;
    struct gdtr smp_tpl_gdt;
    uint64_t smp_tpl_hhdm;
    uint64_t smp_tpl_bsp_apic_addr_msr;
    uint64_t smp_tpl_mtrr_restore;
    uint64_t smp_tpl_temp_stack;
    uint64_t smp_tpl_lapic_setup;
} __attribute__((packed));

bool smp_configure_apic = false;

static void *trampoline = NULL;
static struct trampoline_passed_info *passed_info = NULL;

#define SIPI_TIMEOUT_US 1000000

static bool wait_for_flag(uint8_t *flag) {
    for (size_t i = 0; i < SIPI_TIMEOUT_US / AP_START_STALL_US; i++) {
        if (locked_read(flag) != 0) {
            return true;
        }
        stall(AP_START_STALL_US);
    }
    return false;
}

// Intel SDM 325462-093 Vol. 3A, 11.4.4.1
static void send_init_and_sipis(uint32_t lapic_id, bool x2apic) {
    uint32_t init = 0x4500;
    uint32_t sipi = 0x4600 | (uint32_t)((uintptr_t)trampoline / 4096);

    if (x2apic) {
        x2apic_write(LAPIC_REG_ICR0, ((uint64_t)lapic_id << 32) | init);
    } else {
        lapic_icr_wait();
        lapic_write(LAPIC_REG_ICR1, lapic_id << 24);
        lapic_write(LAPIC_REG_ICR0, init);
    }
    stall(10000);

    for (size_t i = 0; i < 2; i++) {
        if (x2apic) {
            x2apic_write(LAPIC_REG_ICR0, ((uint64_t)lapic_id << 32) | sipi);
        } else {
            lapic_icr_wait();
            lapic_write(LAPIC_REG_ICR1, lapic_id << 24);
            lapic_write(LAPIC_REG_ICR0, sipi);
        }
        if (i == 0) {
            stall(200);
        }
    }

    if (!x2apic) {
        lapic_icr_wait();
    }
}

#if defined(UEFI) && defined(__x86_64__)
// What smp_gate.asm_uefi_x86_64 ends with
struct gate_info {
    uint32_t awaited;
    uint16_t trampoline_ip;
    uint16_t trampoline_cs;
    uint32_t trampoline;
    uint32_t mode32;
    struct gdtr gdtr;
    struct idtr idtr;
    struct gdtr own_gdtr;
    uint32_t own_code_offset;
    uint16_t own_code_selector;
    struct gdt_desc own_gdt[5];
} __attribute__((packed));

// No APIC ID, in gate_info::awaited
#define GATE_CLOSED ((uint32_t)0x100)
#define GATE_PASSED ((uint32_t)0x101)
// With an APIC ID, has that processor wait
#define GATE_HELD ((uint32_t)0x200)

// After this, INIT and SIPIs are sent again.
#define ES_AP_RETRY_US 100000

// Between the entries for a TD's processors
#define GATE_TDX_STRIDE 10

static uintptr_t gate = 0;
static struct gate_info *gate_info = NULL;

static size_t count_processors(struct madt *madt) {
    uintptr_t top = (uintptr_t)madt + madt->header.length;
    uintptr_t entry = (uintptr_t)madt->madt_entries_begin;
    size_t count = 0;

    while (entry + sizeof(struct madt_header) <= top) {
        const struct madt_header *header = (const void *)entry;
        if (header->length < sizeof(struct madt_header) || entry + header->length > top) {
            break;
        }
        if (header->type == 0 && header->length >= sizeof(struct madt_lapic)) {
            const struct madt_lapic *lapic = (const void *)entry;
            count += (lapic->flags & MADT_LAPIC_ENABLED) != 0 ? 1 : 0;
        } else if (header->type == 9 && header->length >= sizeof(struct madt_x2apic)) {
            const struct madt_x2apic *x2apic = (const void *)entry;
            count += (x2apic->flags & MADT_LAPIC_ENABLED) != 0 ? 1 : 0;
        }
        entry += header->length;
    }

    return count;
}

void smp_reserve_memory(void) {
    if (!cc_state_protected()) {
        return;
    }

    struct madt *madt = acpi_get_table("APIC", 0);
    size_t count = madt != NULL ? count_processors(madt) : 0;
    if (count < 2) {
        return;
    }

    cc_reserve_ap_memory(count - 1);

    // SEV-SNP starts processors at any address, and can stop them.
    if (cc_guest() == CC_GUEST_SEV_SNP) {
        return;
    }

    size_t size = ALIGN_UP(smp_gate_size, (size_t)4096, return);
    void *memory = conv_mem_alloc(size);
    if (!pmm_give_to_firmware(memory, size, EFI_RUNTIME_SERVICES_CODE)) {
        return;
    }
    memcpy(memory, smp_gate_start, smp_gate_size);
    gate = (uintptr_t)memory;
    gate_info = (void *)(gate + smp_gate_size - sizeof(struct gate_info));
}

static uint64_t kernel_efer(void) {
    bool nx = (passed_info->smp_tpl_target_mode & (1 << 3)) != 0;
    return 1 << 10 | 1 << 8 | (nx ? 1 << 11 : 0);
}

// Does what the trampoline leaves out, as the host emulates it.
static void init_protected_ap(void) {
    cc_handle_exceptions();

    // limine_spinup_32 does the same.
    wrmsr(0x277, 0x010500070406);
    if (cc_guest() == CC_GUEST_TDX) {
        wrmsr(0xc0000080, kernel_efer());
    }

    uint64_t old_base = rdmsr(0x1b);
    uint64_t new_base = (passed_info->smp_tpl_bsp_apic_addr_msr & ~((uint64_t)1 << 8)) | 1 << 11;
    if (!cc_x2apic_only() && old_base != new_base) {
        // x2APIC mode is only left through the disabled state.
        if ((old_base & (1 << 10)) != 0 && (new_base & (1 << 10)) == 0) {
            wrmsr(0x1b, old_base & ~((uint64_t)3 << 10));
        }
        wrmsr(0x1b, new_base);
    }
    if ((passed_info->smp_tpl_target_mode & (1 << 5)) != 0) {
        lapic_enable_ext_apic_id();
    }

    mtrr_restore();
    if (smp_configure_apic) {
        lapic_configure_handoff_state();
    }
}

// If the processor does not come in time, the gate is left as left_as.
static bool wait_at_gate(uint32_t lapic_id, size_t timeout_us, uint32_t left_as) {
    volatile uint32_t *awaited = (volatile void *)gate_info;
    uint32_t id = lapic_id & 0xff;

    size_t stalls = timeout_us / AP_START_STALL_US;
    for (size_t i = 0; i < stalls && *awaited == id; i++) {
        stall(AP_START_STALL_US);
    }

    uint32_t found = id;
    asm volatile (
        "lock cmpxchgl %[left_as], %[awaited]"
        : [found] "+a"(found), [awaited] "+m"(*awaited)
        : [left_as] "r"(left_as)
        : "cc", "memory"
    );
    if (found == id) {
        return false;
    }

    // It runs, so this is only a matter of time.
    while (locked_read(&passed_info->smp_tpl_booted_flag) == 0) {
        asm volatile ("pause" ::: "memory");
    }
    return true;
}

// ACPI 6.6, Table 5.45
struct wakeup_structure {
    struct madt_header header;
    uint16_t mailbox_version;
    uint32_t reserved;
    uint64_t mailbox;
} __attribute__((packed));

// ACPI 6.6, Table 5.46
struct wakeup_mailbox {
    uint16_t command;
    uint16_t reserved;
    uint32_t apic_id;
    uint64_t vector;
};

#define WAKEUP_COMMAND_NONE 0
#define WAKEUP_COMMAND_WAKEUP 1

static volatile struct wakeup_mailbox *find_wakeup_mailbox(void) {
    struct madt *madt = acpi_get_table("APIC", 0);
    uintptr_t top = (uintptr_t)madt + madt->header.length;
    uintptr_t entry = (uintptr_t)madt->madt_entries_begin;

    while (entry + sizeof(struct wakeup_structure) <= top) {
        const struct wakeup_structure *wakeup = (const void *)entry;
        size_t length = wakeup->header.length;
        if (length < sizeof(struct madt_header)) {
            break;
        }
        if (wakeup->header.type == 0x10 && length >= sizeof(struct wakeup_structure)) {
            // The host gives the address, and must not have other memory
            // written to by it.
            bool allowed = cc_is_page_of_type(wakeup->mailbox, EFI_ACPI_MEMORY_NVS);
            return allowed ? (volatile void *)(uintptr_t)wakeup->mailbox : NULL;
        }
        entry += length;
    }

    return NULL;
}

static bool start_tdx_ap(uint32_t lapic_id) {
    static volatile struct wakeup_mailbox *mailbox = NULL;
    if (mailbox == NULL) {
        mailbox = find_wakeup_mailbox();
    }
    if (gate == 0 || mailbox == NULL) {
        return false;
    }

    passed_info->smp_tpl_target_mode |= 1 << 6;
    gate_info->awaited = lapic_id & 0xff;
    gate_info->trampoline = (uint32_t)(uintptr_t)trampoline;
    gate_info->mode32 = (uint32_t)((uintptr_t)trampoline + smp_trampoline_mode32);
    gate_info->gdtr = passed_info->smp_tpl_gdt;
    memcpy(gate_info->own_gdt, (const void *)(uintptr_t)gdt.ptr, sizeof(gate_info->own_gdt));
    gate_info->own_gdtr = (struct gdtr){
        sizeof(gate_info->own_gdt) - 1, (uintptr_t)gate_info->own_gdt
    };
    gate_info->own_code_offset = (uint32_t)(gate + smp_gate_tdx_32);

    mailbox->apic_id = lapic_id;
    mailbox->vector = gate + smp_gate_tdx + (lapic_id & 0xff) * GATE_TDX_STRIDE;
    asm volatile ("" ::: "memory");
    mailbox->command = WAKEUP_COMMAND_WAKEUP;

    if (!wait_at_gate(lapic_id, AP_START_TIMEOUT_US, GATE_CLOSED)) {
        mailbox->command = WAKEUP_COMMAND_NONE;
        return false;
    }
    return true;
}

static bool start_snp_ap(uint32_t lapic_id) {
    bool la57 = (passed_info->smp_tpl_target_mode & (1 << 1)) != 0;
    bool wp = (passed_info->smp_tpl_target_mode & (1 << 4)) != 0;
    struct cc_ap_state state = {
        .rip = (uintptr_t)trampoline + smp_trampoline_mode64,
        .rsp = passed_info->smp_tpl_temp_stack,
        .rbx = (uintptr_t)trampoline,
        .cr0 = (uint32_t)1 << 31 | (wp ? 1 << 16 : 0) | 0x11,
        .cr3 = passed_info->smp_tpl_pagemap,
        .cr4 = 1 << 5 | (la57 ? 1 << 12 : 0),
        .efer = kernel_efer(),
        .gdt = passed_info->smp_tpl_gdt
    };

    if (!cc_snp_start_ap(lapic_id, &state)) {
        return false;
    }
    for (size_t i = 0; i < AP_START_TIMEOUT_US / AP_START_STALL_US; i++) {
        if (locked_read(&passed_info->smp_tpl_booted_flag) == 1) {
            return true;
        }
        stall(AP_START_STALL_US);
    }
    cc_snp_stop_ap(lapic_id);
    return false;
}

// A SIPI that comes before the firmware's AP Reset Hold is lost without a
// trace (AMD GHCB 56421 rev. 2.04, 4.3.1), so INIT and SIPIs are sent until
// the processor passes the gate.
static bool start_es_ap(uint32_t lapic_id, bool x2apic) {
    if (gate == 0) {
        return false;
    }

    // An INIT resets the local APIC, so the gate stays shut while one is on
    // its way.
    volatile uint32_t *awaited = (volatile void *)gate_info;
    uint32_t id = lapic_id & 0xff;
    *awaited = id | GATE_HELD;
    gate_info->trampoline_ip = 0;
    gate_info->trampoline_cs = (uint16_t)((uintptr_t)trampoline / 16);
    if (!cc_set_ap_vector(gate)) {
        return false;
    }

    for (size_t i = 0; i < AP_START_TIMEOUT_US / ES_AP_RETRY_US; i++) {
        send_init_and_sipis(lapic_id, x2apic);
        *awaited = id;
        if (wait_at_gate(lapic_id, ES_AP_RETRY_US, id | GATE_HELD)) {
            return true;
        }
    }
    *awaited = GATE_CLOSED;
    return false;
}
#endif

static bool smp_start_ap(uint32_t lapic_id, struct gdtr *gdtr,
                         struct limine_mp_info *info_struct,
                         int paging_mode, uint32_t pagemap,
                         bool x2apic, bool nx, uint64_t hhdm, bool wp,
                         bool ext_apic_id) {
    // Prepare the trampoline
    if (trampoline == NULL) {
        trampoline = conv_mem_alloc(smp_trampoline_size);

        memcpy(trampoline, smp_trampoline_start, smp_trampoline_size);
        uintptr_t end = (uintptr_t)trampoline + smp_trampoline_size;
        passed_info = (void *)(end - sizeof(struct trampoline_passed_info));
    }

    static void *temp_stack = NULL;
    if (temp_stack == NULL) {
        temp_stack = ext_mem_alloc(8192);
    }

    passed_info->smp_tpl_reported_in = 0;
    passed_info->smp_tpl_answer = 0;
    passed_info->smp_tpl_info_struct = (uint32_t)(uintptr_t)info_struct;
    passed_info->smp_tpl_booted_flag = 0;
    passed_info->smp_tpl_pagemap     = pagemap;
    passed_info->smp_tpl_target_mode = ((uint32_t)(paging_mode == PAGING_MODE_X86_64_5LVL) << 1)
                                     | ((uint32_t)nx << 3)
                                     | ((uint32_t)wp << 4)
                                     | ((uint32_t)ext_apic_id << 5);
    passed_info->smp_tpl_gdt = *gdtr;
    passed_info->smp_tpl_hhdm = hhdm;
    passed_info->smp_tpl_bsp_apic_addr_msr = rdmsr(0x1b);
    passed_info->smp_tpl_mtrr_restore = (uint64_t)(uintptr_t)mtrr_restore;
    passed_info->smp_tpl_temp_stack = (uint64_t)(uintptr_t)temp_stack + 8192;
    passed_info->smp_tpl_lapic_setup = smp_configure_apic
        ? (uint64_t)(uintptr_t)lapic_configure_handoff_state : 0;
#if defined(UEFI) && defined(__x86_64__)
    if (cc_state_protected()) {
        // The gate only lets through the processor that is waited for.
        passed_info->smp_tpl_answer = AP_ANSWER_GO;
        passed_info->smp_tpl_target_mode |= 1 << 7;
        passed_info->smp_tpl_mtrr_restore = (uintptr_t)init_protected_ap;
        passed_info->smp_tpl_lapic_setup = 0;
    }
#endif

    asm volatile ("" ::: "memory");

#if defined(UEFI) && defined(__x86_64__)
    if (cc_guest() == CC_GUEST_SEV_SNP) {
        return start_snp_ap(lapic_id);
    }
    if (cc_guest() == CC_GUEST_TDX) {
        return start_tdx_ap(lapic_id);
    }

    // INIT and SIPIs start no processor whose registers the host cannot set
    // (AMD GHCB 56421 rev. 2.04, 4.3.1).
    if (cc_state_protected()) {
        return start_es_ap(lapic_id, x2apic);
    }
#endif

    send_init_and_sipis(lapic_id, x2apic);

    if (!wait_for_flag(&passed_info->smp_tpl_reported_in)) {
        locked_write(&passed_info->smp_tpl_answer, AP_ANSWER_STAY);
        keep_start_code(trampoline, smp_trampoline_size);
        trampoline = NULL;
        return false;
    }

    locked_write(&passed_info->smp_tpl_answer, AP_ANSWER_GO);
    if (!wait_for_flag(&passed_info->smp_tpl_booted_flag)) {
        panic(false, "smp: The AP with LAPIC ID %u stopped responding as it started", lapic_id);
    }
    return true;
}

// A processor described by both structures is one CPU, and the x2APIC one is
// what describes it: its ACPI UID field is 32 bits wide rather than 8.
static bool madt_has_x2apic_entry(struct madt *madt, uint32_t apic_id) {
    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
      (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length;
      madt_ptr += *(madt_ptr + 1)) {
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length) {
            break;
        }
        if (*madt_ptr != 9 || *(madt_ptr + 1) < sizeof(struct madt_x2apic)) {
            continue;
        }

        struct madt_x2apic *x2lapic = (void *)madt_ptr;

        if (x2lapic->x2apic_id == apic_id
         && (x2lapic->flags & MADT_LAPIC_ENABLED)) {
            return true;
        }
    }

    return false;
}

static bool mp_info_has_lapic_id(struct limine_mp_info *mp_info, size_t count,
                                 uint32_t lapic_id) {
    for (size_t i = 0; i < count; i++) {
        if (mp_info[i].lapic_id == lapic_id) {
            return true;
        }
    }

    return false;
}

struct limine_mp_info *init_smp(size_t   *cpu_count,
                                 uint32_t *_bsp_lapic_id,
                                 int       paging_mode,
                                 pagemap_t pagemap,
                                 bool      x2apic,
                                 bool      nx,
                                 uint64_t  hhdm,
                                 bool      wp) {
    if (!lapic_check())
        return NULL;

    // An x2APIC mode x2apic_check() rejects is reverted just as when the
    // kernel does not support x2APIC, unless it cannot be: a kernel that
    // supports it then keeps it.
    bool x2apic_supported = x2apic;
    x2apic = x2apic && x2apic_check();

    // PROTOCOL.md promises this revert whenever the MP request is present, so
    // it precedes the MADT search, which can return without it.
    if (lapic_in_x2apic_mode()) {
        if (!x2apic) {
            if (x2apic_disable()) {
                printv("smp: Firmware had x2APIC enabled, reverted to xAPIC mode\n");
            } else if (x2apic_supported) {
                x2apic = true;
            } else {
                panic(false, "smp: Kernel does not support x2APIC and x2APIC cannot be disabled");
            }
        }
    }

    // Search for MADT table
    struct madt *madt = acpi_get_table("APIC", 0);

    if (madt == NULL)
        return NULL;

    struct gdtr gdtr = gdt;

    uint32_t bsp_lapic_id;

    x2apic = x2apic && x2apic_enable();

    if (x2apic) {
        bsp_lapic_id = x2apic_read(LAPIC_REG_ID);
    } else {
        bsp_lapic_id = lapic_read(LAPIC_REG_ID) >> 24;
    }

    *_bsp_lapic_id = bsp_lapic_id;

    *cpu_count = 0;

    // Count the MAX of startable APs and allocate accordingly
    size_t max_cpus = 0;
    uint32_t max_apic_id = 0;

    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
      (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length;
      madt_ptr += *(madt_ptr + 1)) {
        // Skip zero-length or out-of-bounds MADT entries
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length) {
            break;
        }
        switch (*madt_ptr) {
            case 0: {
                // Processor local xAPIC
                if (*(madt_ptr + 1) < sizeof(struct madt_lapic))
                    continue;

                struct madt_lapic *lapic = (void *)madt_ptr;

                if (lapic->lapic_id != 0xff && lapic->lapic_id > max_apic_id) {
                    max_apic_id = lapic->lapic_id;
                }

                // Check if we can actually try to start the AP
                if (lapic->flags & MADT_LAPIC_ENABLED)
                    max_cpus++;

                continue;
            }
            case 9: {
                // Processor local x2APIC
                if (*(madt_ptr + 1) < sizeof(struct madt_x2apic))
                    continue;

                struct madt_x2apic *x2lapic = (void *)madt_ptr;

                if (!x2apic && x2lapic->x2apic_id >= 0xff) {
                    continue;
                }

                if (x2lapic->x2apic_id > max_apic_id) {
                    max_apic_id = x2lapic->x2apic_id;
                }

                // Check if we can actually try to start the AP
                if (x2lapic->flags & MADT_LAPIC_ENABLED)
                    max_cpus++;

                continue;
            }
        }
    }

    if (max_cpus == 0) {
        return NULL;
    }

    struct limine_mp_info *ret = ext_mem_alloc_counted(max_cpus, sizeof(struct limine_mp_info));
    *cpu_count = 0;

    // Without 8-bit IDs, AMD local APICs match the low 4 bits of a physical
    // destination and take 0xf there for a broadcast. AMD PPR 56569 rev.
    // 3.03, APICx410. APs set theirs with paging off, so below 4GiB.
    bool ext_apic_id = !x2apic && max_apic_id >= 0xf && (rdmsr(0x1b) >> 32) == 0
                    && lapic_enable_ext_apic_id();

    // The APs get to their local APICs by these page tables, which map devices
    // below 4GiB alone. The kernel is entered without the lower half.
    uintptr_t lapic_base = (uintptr_t)(rdmsr(0x1b) & 0xfffffffffffff000);
    if (smp_configure_apic && !x2apic && lapic_base > UINT32_MAX) {
        uint64_t flags = VMM_FLAG_WRITE | VMM_FLAG_UNCACHEABLE;
        map_page(pagemap, lapic_base, lapic_base, flags, VMM_PAGE_SIZE_4KIB);
    }

    // Try to start all APs
    mtrr_save();
#if defined(UEFI) && defined(__x86_64__)
    cc_map_ap_memory(pagemap, true);
#endif

    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
      (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length;
      madt_ptr += *(madt_ptr + 1)) {
        // Skip zero-length or out-of-bounds MADT entries
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length) {
            break;
        }
        switch (*madt_ptr) {
            case 0: {
                // Processor local xAPIC
                if (*(madt_ptr + 1) < sizeof(struct madt_lapic))
                    continue;

                struct madt_lapic *lapic = (void *)madt_ptr;

                // An entry carrying the broadcast ID describes no CPU, and
                // INIT-SIPI to it would reset every CPU, this one included.
                if (lapic->lapic_id == 0xff) {
                    continue;
                }

                // Check if we can actually try to start the AP
                if (!(lapic->flags & MADT_LAPIC_ENABLED))
                    continue;

                if (madt_has_x2apic_entry(madt, lapic->lapic_id)
                 || mp_info_has_lapic_id(ret, *cpu_count, lapic->lapic_id)) {
                    continue;
                }

                struct limine_mp_info *info_struct = &ret[*cpu_count];

                info_struct->processor_id = lapic->acpi_processor_uid;
                info_struct->lapic_id = lapic->lapic_id;

                // Do not try to restart the BSP
                if (lapic->lapic_id == bsp_lapic_id) {
                    (*cpu_count)++;
                    continue;
                }

                printv("smp: [xAPIC] Found candidate AP for bring-up. LAPIC ID: %u\n", lapic->lapic_id);

                // Set up per-AP LINT values before starting
                if (smp_configure_apic) {
                    lapic_prep_lint(madt, lapic->acpi_processor_uid);
                }

                // Try to start the AP
                if (!smp_start_ap(lapic->lapic_id, &gdtr, info_struct,
                                  paging_mode, (uintptr_t)pagemap.top_level,
                                  x2apic, nx, hhdm, wp, ext_apic_id)) {
                    print("smp: FAILED to bring-up AP\n");
                    continue;
                }

                printv("smp: Successfully brought up AP\n");

                (*cpu_count)++;
                continue;
            }
            case 9: {
                // Processor local x2APIC
                if (*(madt_ptr + 1) < sizeof(struct madt_x2apic))
                    continue;

                struct madt_x2apic *x2lapic = (void *)madt_ptr;

                // The x2APIC broadcast ID, as above
                if (x2lapic->x2apic_id == 0xffffffff) {
                    continue;
                }

                // 0xff is the broadcast destination of an ICR that only
                // carries 8 bits of one, and firmware parks the processors
                // above it. Intel SDM 325462-092, 13.12.8.1.
                if (!x2apic && x2lapic->x2apic_id >= 0xff) {
                    continue;
                }

                // Check if we can actually try to start the AP
                if (!(x2lapic->flags & MADT_LAPIC_ENABLED))
                    continue;

                if (mp_info_has_lapic_id(ret, *cpu_count, x2lapic->x2apic_id)) {
                    continue;
                }

                struct limine_mp_info *info_struct = &ret[*cpu_count];

                info_struct->processor_id = x2lapic->acpi_processor_uid;
                info_struct->lapic_id = x2lapic->x2apic_id;

                // Do not try to restart the BSP
                if (x2lapic->x2apic_id == bsp_lapic_id) {
                    (*cpu_count)++;
                    continue;
                }

                printv("smp: [x2APIC] Found candidate AP for bring-up. LAPIC ID: %u\n", x2lapic->x2apic_id);

                // Set up per-AP LINT values before starting
                if (smp_configure_apic) {
                    lapic_prep_lint(madt, x2lapic->acpi_processor_uid);
                }

                // Try to start the AP
                if (!smp_start_ap(x2lapic->x2apic_id, &gdtr, info_struct,
                                  paging_mode, (uintptr_t)pagemap.top_level,
                                  x2apic, nx, hhdm, wp, ext_apic_id)) {
                    print("smp: FAILED to bring-up AP\n");
                    continue;
                }

                printv("smp: Successfully brought up AP\n");

                (*cpu_count)++;
                continue;
            }
        }
    }

#if defined(UEFI) && defined(__x86_64__)
    cc_map_ap_memory(pagemap, false);
#endif

    if (*cpu_count == 0) {
        pmm_free(ret, max_cpus * sizeof(struct limine_mp_info));
        return NULL;
    }

    return ret;
}

#elif defined(__aarch64__)

struct trampoline_passed_info {
    uint64_t smp_tpl_reported_in;
    uint64_t smp_tpl_answer;

    uint64_t smp_tpl_drop_to_el1;

    uint64_t smp_tpl_ap_el;

    uint64_t smp_tpl_booted_flag;

    uint64_t smp_tpl_hhdm_offset;

    uint64_t smp_tpl_ttbr0;
    uint64_t smp_tpl_ttbr1;

    uint64_t smp_tpl_mair;
    uint64_t smp_tpl_tcr;
    uint64_t smp_tpl_sctlr;

    uint64_t smp_tpl_info_struct;
};

#define BOOT_WITH_SPIN_TBL 0
#define BOOT_WITH_PSCI_SMC 1
#define BOOT_WITH_PSCI_HVC 2
#define BOOT_WITH_ACPI_PARK 3

// PROTOCOL.md promises both mpidr fields as the affinity bits alone, which is
// also the form ACPI table 5.36 gives the MADT's own field.
#define MPIDR_AFFINITY_MASK ((uint64_t)0xff00ffffff)

// Nothing past MPIDR is read, and GICC structures from before the fields
// that follow it end there.
#define GICC_USED_LENGTH (offsetof(struct madt_gicc, mpidr) + sizeof(uint64_t))

static uint32_t psci_cpu_on = 0xC4000003;

static bool try_start_ap(int boot_method, uint64_t method_ptr,
                         struct limine_mp_info *info_struct,
                         uint64_t ttbr0, uint64_t ttbr1, uint64_t mair,
                         uint64_t tcr, uint64_t sctlr,
                         uint64_t hhdm_offset, bool drop_to_el1) {
    // Prepare the trampoline
    static void *trampoline = NULL;
    static struct trampoline_passed_info *passed_info = NULL;
    if (trampoline == NULL) {
        trampoline = ext_mem_alloc(smp_trampoline_size);

        memcpy(trampoline, smp_trampoline_start, smp_trampoline_size);
        uintptr_t end = (uintptr_t)trampoline + 0x1000;
        passed_info = (void *)(end - sizeof(struct trampoline_passed_info));
    }

    passed_info->smp_tpl_reported_in = 0;
    passed_info->smp_tpl_answer = 0;
    passed_info->smp_tpl_info_struct = (uint64_t)(uintptr_t)info_struct;
    passed_info->smp_tpl_booted_flag = 0;
    passed_info->smp_tpl_ap_el       = 0;
    passed_info->smp_tpl_drop_to_el1 = drop_to_el1 ? 1 : 0;
    passed_info->smp_tpl_ttbr0       = ttbr0;
    passed_info->smp_tpl_ttbr1       = ttbr1;
    passed_info->smp_tpl_mair        = mair;
    passed_info->smp_tpl_tcr         = tcr;
    passed_info->smp_tpl_sctlr       = sctlr;
    passed_info->smp_tpl_hhdm_offset = hhdm_offset;

    // Cache coherency between the I-Cache and D-Cache is not guaranteed by the
    // architecture and as such we must perform I-Cache invalidation.
    // Additionally, the newly-booted AP may have caches disabled which implies
    // it possibly does not see our cache contents either.

    clean_dcache_poc((uintptr_t)trampoline, (uintptr_t)trampoline + smp_trampoline_size);
    inval_icache_pou((uintptr_t)trampoline, (uintptr_t)trampoline + smp_trampoline_size);

    asm volatile ("" ::: "memory");

    switch (boot_method) {
        case BOOT_WITH_SPIN_TBL:
            *(volatile uint64_t *)method_ptr = (uint64_t)(uintptr_t)trampoline;
            clean_dcache_poc(method_ptr, method_ptr + 8);
            asm ("sev");
            break;

        case BOOT_WITH_PSCI_SMC:
        case BOOT_WITH_PSCI_HVC: {
            register uint64_t x0 asm ("x0") = psci_cpu_on;
            register uint64_t x1 asm ("x1") = info_struct->mpidr;
            register uint64_t x2 asm ("x2") = (uint64_t)(uintptr_t)trampoline;
            register uint64_t x3 asm ("x3") = 0;

            // SMCCC returns results in x0-x3, and version 1.0 leaves x4-x17
            // unpredictable. Arm DEN0028.
            if (boot_method == BOOT_WITH_PSCI_SMC) {
                asm volatile (
                    "smc #0"
                    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                    :
                    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                        "x13", "x14", "x15", "x16", "x17", "memory"
                );
            } else {
                asm volatile (
                    "hvc #0"
                    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                    :
                    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                        "x13", "x14", "x15", "x16", "x17", "memory"
                );
            }

            int32_t result = (int32_t)x0;

            switch (result) {
                case 0: // Success
                    break;
                case -2:
                    printv("smp: PSCI says CPU_ON was given invalid arguments\n");
                    return false;
                case -4:
                    printv("smp: PSCI says AP is already on\n");
                    return false;
                case -5:
                    printv("smp: PSCI says CPU_ON is already pending for this AP\n");
                    return false;
                case -6:
                    printv("smp: PSCI reports internal failure\n");
                    return false;
                case -9:
                    printv("smp: PSCI says CPU_ON was given an invalid address\n");
                    return false;
                default:
                    printv("smp: PSCI reports an unexpected error (%d)\n", result);
                    return false;
            }

            break;
        }

        case BOOT_WITH_ACPI_PARK:
            panic(false, "ACPI parking protocol is unsupported, please report this!");
            break;

        default:
            panic(false, "Invalid boot method specified");
    }

    if (!wait_for_flag(&passed_info->smp_tpl_reported_in)) {
        // A Realm's host may only run the processor once the kernel runs.
        if (boot_method == BOOT_WITH_PSCI_SMC && cc_guest_name() != NULL) {
            panic(
                false, "smp: The Realm's host does not run the processor with MPIDR %X",
                info_struct->mpidr
            );
        }

        answer_ap(&passed_info->smp_tpl_answer, AP_ANSWER_STAY);
        keep_start_code(trampoline, smp_trampoline_size);
        trampoline = NULL;
        return false;
    }

    answer_ap(&passed_info->smp_tpl_answer, AP_ANSWER_GO);
    if (!wait_for_flag(&passed_info->smp_tpl_booted_flag)) {
        panic(
            false, "smp: The AP with MPIDR %X stopped responding as it started",
            info_struct->mpidr
        );
    }

    uint64_t ap_el = locked_read(&passed_info->smp_tpl_ap_el);
    uint64_t target_el = drop_to_el1 ? 1 : (uint64_t)current_el();
    if (ap_el != target_el) {
        panic(
            false, "smp: AP settled at EL%u but the kernel is entered at EL%u",
            (uint32_t)ap_el, (uint32_t)target_el
        );
    }
    return true;
}

static struct limine_mp_info *try_acpi_smp(size_t   *cpu_count,
                                            uint64_t *_bsp_mpidr,
                                            pagemap_t pagemap,
                                            uint64_t  mair,
                                            uint64_t  tcr,
                                            uint64_t  sctlr,
                                            uint64_t  hhdm_offset,
                                            bool      drop_to_el1) {
    int boot_method = BOOT_WITH_ACPI_PARK;

    // Search for FADT table
    uint8_t *fadt = acpi_get_table("FACP", 0);

    if (fadt == NULL)
        return NULL;

    // Check FADT length before accessing ARM boot flags at offset 129
    uint32_t fadt_length;
    memcpy(&fadt_length, fadt + 4, 4);
    if (fadt_length >= 131) {
        // Read the single field from the FADT without defining a struct for the whole table
        uint16_t arm_boot_args;
        memcpy(&arm_boot_args, fadt + 129, 2);

        if (arm_boot_args & 1) // PSCI compliant?
            boot_method = arm_boot_args & 2 ? BOOT_WITH_PSCI_HVC : BOOT_WITH_PSCI_SMC;
    }

    // Search for MADT table
    struct madt *madt = acpi_get_table("APIC", 0);

    if (madt == NULL)
        return NULL;

    uint64_t bsp_mpidr;
    asm volatile ("mrs %0, mpidr_el1" : "=r"(bsp_mpidr));

    bsp_mpidr &= MPIDR_AFFINITY_MASK;

    *_bsp_mpidr = bsp_mpidr;

    printv("smp: BSP MPIDR is %X\n", bsp_mpidr);

    *cpu_count = 0;

    // Count the MAX of startable APs and allocate accordingly
    size_t max_cpus = 0;

    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
      (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length;
      madt_ptr += *(madt_ptr + 1)) {
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length) {
            break;
        }
        switch (*madt_ptr) {
            case 11: {
                // GIC CPU Interface
                if (*(madt_ptr + 1) < GICC_USED_LENGTH) {
                    continue;
                }

                struct madt_gicc *gicc = (void *)madt_ptr;

                // Check if we can actually try to start the AP
                if (gicc->flags & 1)
                    max_cpus++;

                continue;
            }
        }
    }

    struct limine_mp_info *ret = ext_mem_alloc_counted(max_cpus, sizeof(struct limine_mp_info));
    *cpu_count = 0;

    if (boot_method == BOOT_WITH_ACPI_PARK) {
        printv("smp: ACPI parking protocol is unsupported, starting no APs\n");
    }

    // Try to start all APs
    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
      (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length;
      madt_ptr += *(madt_ptr + 1)) {
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length) {
            break;
        }
        switch (*madt_ptr) {
            case 11: {
                // GIC CPU Interface
                if (*(madt_ptr + 1) < GICC_USED_LENGTH) {
                    continue;
                }

                struct madt_gicc *gicc = (void *)madt_ptr;

                // Check if we can actually try to start the AP
                if (!(gicc->flags & 1))
                    continue;

                uint64_t mpidr = gicc->mpidr & MPIDR_AFFINITY_MASK;

                struct limine_mp_info *info_struct = &ret[*cpu_count];

                info_struct->processor_id = gicc->acpi_uid;
                info_struct->mpidr = mpidr;

                // Do not try to restart the BSP
                if (mpidr == bsp_mpidr) {
                    (*cpu_count)++;
                    continue;
                }

                if (boot_method == BOOT_WITH_ACPI_PARK) {
                    continue;
                }

                printv("smp: Found candidate AP for bring-up. Interface no.: %x, MPIDR: %X\n", gicc->iface_no, mpidr);

                // Try to start the AP
                if (!try_start_ap(boot_method, gicc->parking_addr, info_struct,
                                  make_ttbr(pagemap, 0),
                                  make_ttbr(pagemap, 1),
                                  mair, tcr, sctlr, hhdm_offset,
                                  drop_to_el1)) {
                    print("smp: FAILED to bring-up AP\n");
                    continue;
                }

                printv("smp: Successfully brought up AP\n");

                (*cpu_count)++;
                continue;
            }
        }
    }

    if (*cpu_count == 0) {
        pmm_free(ret, max_cpus * sizeof(struct limine_mp_info));
        return NULL;
    }

    return ret;
}

static struct limine_mp_info *try_dtb_smp( void *dtb,
                                           size_t   *cpu_count,
                                           uint64_t *_bsp_mpidr,
                                           pagemap_t pagemap,
                                           uint64_t  mair,
                                           uint64_t  tcr,
                                           uint64_t  sctlr,
                                           uint64_t  hhdm_offset,
                                           bool      drop_to_el1) {
    uint64_t bsp_mpidr;
    asm volatile ("mrs %0, mpidr_el1" : "=r"(bsp_mpidr));

    bsp_mpidr &= MPIDR_AFFINITY_MASK;

    *_bsp_mpidr = bsp_mpidr;

    printv("smp: BSP MPIDR is %X\n", bsp_mpidr);

    *cpu_count = 0;

    int cpus = fdt_path_offset(dtb, "/cpus");
    if (cpus < 0) {
        printv("smp: failed to find /cpus node: %s\n", fdt_strerror(cpus));
        return NULL;
    }

    // The PSCI binding fixes the node's compatible, not its path.
    int psci = fdt_node_offset_by_compatible(dtb, -1, "arm,psci-1.0");
    if (psci < 0) {
        psci = fdt_node_offset_by_compatible(dtb, -1, "arm,psci-0.2");
    }
    if (psci < 0) {
        psci = fdt_node_offset_by_compatible(dtb, -1, "arm,psci");
    }

    // Per the PSCI binding, cpu_on is for PSCI 0.1 software alone, and is to be
    // ignored where the node also lists a later version.
    if (psci >= 0
     && !fdt_node_check_compatible(dtb, psci, "arm,psci")
     && fdt_node_check_compatible(dtb, psci, "arm,psci-0.2")
     && fdt_node_check_compatible(dtb, psci, "arm,psci-1.0")) {
        int prop_len;
        const void *prop;
        if (!(prop = fdt_getprop(dtb, psci, "cpu_on", &prop_len)) || prop_len < 4) {
            printv("smp: failed to find PSCI cpu_on prop\n");
            return NULL;
        }

        const uint8_t *bytes = prop;

        psci_cpu_on = ((uint64_t)bytes[0] << 24)
            | ((uint64_t)bytes[1] << 16)
            | ((uint64_t)bytes[2] << 8)
            | ((uint64_t)bytes[3]);

        // A Realm's host gives the tree, and must not have its monitor asked
        // for anything but PSCI (Arm SMCCC DEN0028 1.6 G, Table 6-4).
        if (cc_guest_name() != NULL && (psci_cpu_on & 0xbfffffe0) != 0x84000000) {
            printv("smp: %x is no function ID of PSCI\n", psci_cpu_on);
            return NULL;
        }
    }

    int address_cells = fdt_address_cells(dtb, cpus);
    if (address_cells < 1) {
        printv("smp: fdt_address_cells failed: %s\n", fdt_strerror(address_cells));
        return NULL;
    }
    if (address_cells > 2) {
        printv("smp: illegal #address-cells value: %d\n", address_cells);
        return NULL;
    }

    uint64_t max_cpus = 0;
    int node;
    fdt_for_each_subnode(node, dtb, cpus) {
        const void *prop;
        int prop_len;

        if (!(prop = fdt_getprop(dtb, node, "device_type", NULL)) || strcmp(prop, "cpu")) {
            continue;
        }

        if (!(prop = fdt_getprop(dtb, node, "reg", &prop_len)) || prop_len < address_cells * 4) {
            continue;
        }

        max_cpus++;
    }

    struct limine_mp_info *ret = ext_mem_alloc_counted(max_cpus, sizeof(struct limine_mp_info));

    fdt_for_each_subnode(node, dtb, cpus) {
        const void *prop;
        int prop_len;

        if (!(prop = fdt_getprop(dtb, node, "device_type", NULL)) || strcmp(prop, "cpu")) {
            continue;
        }

        if (!(prop = fdt_getprop(dtb, node, "reg", &prop_len)) || prop_len < address_cells * 4) {
            continue;
        }

        uint64_t mpidr = 0;

        if (address_cells == 1) {
            const uint8_t *bytes = prop;

            mpidr = ((uint64_t)bytes[0] << 24)
                | ((uint64_t)bytes[1] << 16)
                | ((uint64_t)bytes[2] << 8)
                | ((uint64_t)bytes[3]);
        } else if (address_cells == 2) {
            const uint8_t *bytes = prop;

            mpidr = ((uint64_t)bytes[3] << 32)
                | ((uint64_t)bytes[4] << 24)
                | ((uint64_t)bytes[5] << 16)
                | ((uint64_t)bytes[6] << 8)
                | ((uint64_t)bytes[7]);
        }

        mpidr &= MPIDR_AFFINITY_MASK;

        struct limine_mp_info *info_struct = &ret[*cpu_count];

        info_struct->processor_id = 0;
        info_struct->mpidr = mpidr;

        // Do not try to restart the BSP
        if (mpidr == bsp_mpidr) {
            (*cpu_count)++;
            continue;
        }

        if (!(prop = fdt_getprop(dtb, node, "enable-method", NULL))) {
            printv("smp: missing enable-method\n");
            continue;
        }

        int boot_method = -1;
        uint64_t method_ptr = 0;

        if (!strcmp(prop, "psci")) {
            if (psci < 0) {
                printv("smp: failed to find PSCI node: %s\n", fdt_strerror(psci));
                continue;
            }

            const void *psci_method = fdt_getprop(dtb, psci, "method", NULL);

            if (psci_method == NULL) {
                printv("smp: PSCI method property not found\n");
                continue;
            } else if (!strcmp(psci_method, "smc")) {
                boot_method = BOOT_WITH_PSCI_SMC;
            } else if (!strcmp(psci_method, "hvc")) {
                boot_method = BOOT_WITH_PSCI_HVC;
            } else {
                printv("smp: illegal PSCI method: '%s'\n", psci_method);
                continue;
            }

        } else if (!strcmp(prop, "spin-table")) {
            boot_method = BOOT_WITH_SPIN_TBL;

            if (!(prop = fdt_getprop(dtb, node, "cpu-release-addr", &prop_len)) || prop_len < 8) {
                printv("smp: missing cpu-release-addr\n");
                continue;
            }

            const uint8_t *bytes = prop;

            method_ptr = ((uint64_t)bytes[0] << 56)
                | ((uint64_t)bytes[1] << 48)
                | ((uint64_t)bytes[2] << 40)
                | ((uint64_t)bytes[3] << 32)
                | ((uint64_t)bytes[4] << 24)
                | ((uint64_t)bytes[5] << 16)
                | ((uint64_t)bytes[6] << 8)
                | ((uint64_t)bytes[7]);

            // A Realm's host gives the address, and must not have memory in
            // use written to by it.
            uint64_t type = pmm_check_type(method_ptr);
            bool in_use = type != MEMMAP_RESERVED && type != (uint64_t)-1;
            if (cc_guest_name() != NULL && (method_ptr % 8 != 0 || in_use)) {
                printv("smp: cpu-release-addr is misaligned, or in memory that is in use\n");
                continue;
            }
        } else {
            printv("smp: illegal enable-method: '%s'\n", prop);
            continue;
        }

        printv("smp: Found candidate AP for bring-up. MPIDR: %X\n", mpidr);

        // Try to start the AP
        if (!try_start_ap(boot_method, method_ptr, info_struct,
                                        make_ttbr(pagemap, 0),
                                        make_ttbr(pagemap, 1),
                                        mair, tcr, sctlr, hhdm_offset,
                                        drop_to_el1)) {
            print("smp: FAILED to bring-up AP\n");
            continue;
        }

        printv("smp: Successfully brought up AP\n");

        (*cpu_count)++;
    }

    if (*cpu_count == 0) {
        pmm_free(ret, max_cpus * sizeof(struct limine_mp_info));
        return NULL;
    }

    return ret;
}


struct limine_mp_info *init_smp(void     *dtb,
                                 size_t   *cpu_count,
                                 uint64_t *bsp_mpidr,
                                 pagemap_t pagemap,
                                 uint64_t  mair,
                                 uint64_t  tcr,
                                 uint64_t  sctlr,
                                 uint64_t  hhdm_offset,
                                 bool      drop_to_el1) {
    struct limine_mp_info *info = NULL;

    if (acpi_get_rsdp() && (info = try_acpi_smp(
                                    cpu_count, bsp_mpidr, pagemap,
                                    mair, tcr, sctlr, hhdm_offset,
                                    drop_to_el1)))
        return info;

    if (dtb) {
        info = try_dtb_smp(dtb,
                           cpu_count, bsp_mpidr, pagemap,
                           mair, tcr, sctlr, hhdm_offset,
                           drop_to_el1);
        return info;
    }

    printv("Failed to figure out how to start APs.");

    return NULL;
}

#elif defined(__riscv)

struct trampoline_passed_info {
    uint64_t smp_tpl_reported_in;
    uint64_t smp_tpl_answer;
    uint64_t smp_tpl_booted_flag;
    uint64_t smp_tpl_satp;
    uint64_t smp_tpl_info_struct;
    uint64_t smp_tpl_hhdm_offset;
};

// The trampoline follows it, and holds what stvec points to.
_Static_assert(
    sizeof(struct trampoline_passed_info) % 16 == 0, "The trampoline would lose its alignment."
);

static bool smp_start_ap(size_t hartid, size_t satp, struct limine_mp_info *info_struct,
                         uint64_t hhdm_offset) {
    static struct trampoline_passed_info *passed_info = NULL;
    size_t size = sizeof(struct trampoline_passed_info) + smp_trampoline_size;
    if (passed_info == NULL) {
        passed_info = ext_mem_alloc(size);
        memcpy(passed_info + 1, smp_trampoline_start, smp_trampoline_size);
    }

    passed_info->smp_tpl_reported_in = 0;
    passed_info->smp_tpl_answer = 0;
    passed_info->smp_tpl_booted_flag = 0;
    passed_info->smp_tpl_satp = satp;
    passed_info->smp_tpl_info_struct = (uintptr_t)info_struct;
    passed_info->smp_tpl_hhdm_offset = hhdm_offset;

    asm volatile ("fence w,w" ::: "memory");

    uintptr_t trampoline = (uintptr_t)(passed_info + 1);
    struct sbiret ret = sbi_hart_start(hartid, trampoline, (uintptr_t)passed_info);
    if (ret.error != SBI_SUCCESS)
        return false;

    if (!wait_for_flag(&passed_info->smp_tpl_reported_in)) {
        answer_ap(&passed_info->smp_tpl_answer, AP_ANSWER_STAY);
        keep_start_code(passed_info, size);
        passed_info = NULL;
        return false;
    }

    answer_ap(&passed_info->smp_tpl_answer, AP_ANSWER_GO);
    if (!wait_for_flag(&passed_info->smp_tpl_booted_flag)) {
        uint64_t id = hartid;
        panic(false, "smp: The AP with hart ID %U stopped responding as it started", id);
    }
    return true;
}

struct limine_mp_info *init_smp(size_t *cpu_count, pagemap_t pagemap, uint64_t hhdm_offset) {
    size_t num_cpus = 0;
    for (struct riscv_hart *hart = hart_list; hart != NULL; hart = hart->next) {
        if (!(hart->flags & RISCV_HART_COPROC)) {
            num_cpus += 1;
        }
    }

    struct limine_mp_info *ret = ext_mem_alloc_counted(num_cpus, sizeof(struct limine_mp_info));

    *cpu_count = 0;
    for (struct riscv_hart *hart = hart_list; hart != NULL; hart = hart->next) {
        if (hart->flags & RISCV_HART_COPROC) {
            continue;
        }
        struct limine_mp_info *info_struct = &ret[*cpu_count];

        info_struct->hartid = hart->hartid;
        info_struct->processor_id = hart->acpi_uid;

        // Don't try to start the BSP.
        if (hart->hartid == bsp_hartid) {
            *cpu_count += 1;
            continue;
        }

        printv("smp: Found candidate AP for bring-up. Hart ID: %U\n", (uint64_t)hart->hartid);

        // Try to start the AP.
        size_t satp = make_satp(pagemap.paging_mode, pagemap.top_level);
        if (!smp_start_ap(hart->hartid, satp, info_struct, hhdm_offset)) {
            print("smp: FAILED to bring-up AP\n");
            continue;
        }

        (*cpu_count)++;
        continue;
    }

    if (*cpu_count == 0) {
        pmm_free(ret, num_cpus * sizeof(struct limine_mp_info));
        return NULL;
    }

    return ret;
}

#elif defined(__loongarch64)

#define LOONGARCH_CSR_CPUID ((uint16_t)0x20)

#define MADT_ENTRY_CORE_PIC 17

struct trampoline_passed_info {
    uint64_t smp_tpl_reported_in;
    uint64_t smp_tpl_answer;
    uint64_t smp_tpl_booted_flag;
    uint64_t smp_tpl_info_struct;
    uint64_t smp_tpl_pgd_low;
    uint64_t smp_tpl_pgd_high;
    uint64_t smp_tpl_hhdm_offset;
    uint64_t smp_tpl_temp_stack;
    uint64_t smp_tpl_spinup;
    uint64_t smp_tpl_resume;
};

extern symbol smp_trampoline_resume;

static inline uint32_t loongarch_phys_id(void) {
    return csr_read32(LOONGARCH_CSR_CPUID);
}

static inline bool core_pic_startable(struct madt_core_pic *core_pic) {
    // ACPI 6.6 5.2.12.20: an invalid physical ID voids the whole structure.
    if (core_pic->core_id == MADT_CORE_PIC_ID_INVALID) {
        return false;
    }

    return core_pic->flags & MADT_CORE_PIC_ENABLED;
}

// Loongson 3A5000/3B5000 processor user manual v1.03, 10.2, table 10-7.
#define IOCSR_IPI_SEND 0x1040
#define IOCSR_MAIL_SEND 0x1048

#define IOCSR_SEND_WAIT ((uint32_t)1 << 31)
#define IOCSR_SEND_CORE_SHIFT 16
#define IOCSR_SEND_CORE_MAX 0x3ff
#define MAIL_SEND_BOX_SHIFT 2
#define MAIL_SEND_DATA_SHIFT 32

// The MailBox field counts 32-bit words: 2n and 2n + 1 are the low and high
// words of mailbox n.
static void mail_send(uint32_t core, uint32_t word, uint32_t data) {
    iocsr_write64(((uint64_t)data << MAIL_SEND_DATA_SHIFT)
                  | IOCSR_SEND_WAIT
                  | ((uint64_t)core << IOCSR_SEND_CORE_SHIFT)
                  | ((uint64_t)word << MAIL_SEND_BOX_SHIFT),
                  IOCSR_MAIL_SEND);
}

static void ipi_send(uint32_t core, uint32_t vector) {
    iocsr_write32(IOCSR_SEND_WAIT | (core << IOCSR_SEND_CORE_SHIFT) | vector, IOCSR_IPI_SEND);
}

// Under UEFI a parked AP sleeps until it takes an IPI, of any vector, and then
// jumps to the address in its mailbox 0.
static bool release_parked_ap(uint32_t phys_id, uint64_t entry) {
    if (phys_id > IOCSR_SEND_CORE_MAX) {
        printv("smp: Core ID %u does not fit the IPI core field\n", phys_id);
        return false;
    }

    // Each Mail_Send write moves 32 bits; the wait flag holds it until it has
    // landed, and IOCSR accesses are sequentially consistent (LoongArch Vol. 1
    // 4.2.2.1), so the IPI cannot overtake either half.
    mail_send(phys_id, 1, (uint32_t)(entry >> 32));
    mail_send(phys_id, 0, (uint32_t)entry);
    ipi_send(phys_id, 0);

    return true;
}

static bool smp_start_ap(uint32_t phys_id, struct limine_mp_info *info_struct,
                         uint64_t pgd_low, uint64_t pgd_high,
                         uint64_t hhdm_offset) {
    static void *temp_stack =NULL;
    if (temp_stack == NULL) {
        temp_stack = ext_mem_alloc(8192);
    }

    static struct trampoline_passed_info *passed_info = NULL;
    size_t size = sizeof(struct trampoline_passed_info) + smp_trampoline_size;
    if (passed_info == NULL) {
        passed_info = ext_mem_alloc(size);
        memcpy(passed_info + 1, smp_trampoline_start, smp_trampoline_size);
        // A parked processor may fetch uncached, which goes to memory alone
        // (LoongArch Vol. 1 v1.11, 2.1.7).
        (void)fb_flush(passed_info, size);
    }

    uintptr_t trampoline = (uintptr_t)(passed_info + 1);
    uintptr_t resume_offset = (uintptr_t)smp_trampoline_resume - (uintptr_t)smp_trampoline_start;

    passed_info->smp_tpl_reported_in = 0;
    passed_info->smp_tpl_answer = 0;
    passed_info->smp_tpl_booted_flag = 0;
    passed_info->smp_tpl_info_struct = (uintptr_t)info_struct;
    passed_info->smp_tpl_pgd_low = pgd_low;
    passed_info->smp_tpl_pgd_high = pgd_high;
    passed_info->smp_tpl_hhdm_offset = hhdm_offset;
    passed_info->smp_tpl_temp_stack = (uintptr_t)temp_stack + 8192;
    passed_info->smp_tpl_spinup = (uintptr_t)loongarch_spinup;
    passed_info->smp_tpl_resume = trampoline + resume_offset;

    // IOCSR writes count as stores (LoongArch Vol. 1 7.4.4), so DBAR 0 keeps
    // the release below behind these stores becoming visible (2.2.8.1).
    asm volatile ("dbar 0" ::: "memory");

    if (!release_parked_ap(phys_id, trampoline)) {
        return false;
    }

    if (!wait_for_flag(&passed_info->smp_tpl_reported_in)) {
        answer_ap(&passed_info->smp_tpl_answer, AP_ANSWER_STAY);
        keep_start_code(passed_info, size);
        passed_info = NULL;
        return false;
    }

    answer_ap(&passed_info->smp_tpl_answer, AP_ANSWER_GO);
    if (!wait_for_flag(&passed_info->smp_tpl_booted_flag)) {
        panic(false, "smp: The AP with core ID %u stopped responding as it started", phys_id);
    }
    return true;
}

static struct limine_mp_info *try_acpi_smp(size_t *cpu_count, uint32_t *bsp_phys_id,
                                           pagemap_t pagemap, uint64_t hhdm_offset) {
    struct madt *madt = acpi_get_table("APIC", 0);
    if (madt == NULL)
        return NULL;

    *bsp_phys_id = loongarch_phys_id();
    *cpu_count = 0;

    size_t max_cpus = 0;

    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
         (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length;
         madt_ptr += *(madt_ptr + 1)) {
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length)
            break;

        if (*madt_ptr != MADT_ENTRY_CORE_PIC)
            continue;

        if (*(madt_ptr + 1) < sizeof(struct madt_core_pic))
            continue;

        struct madt_core_pic *core_pic = (void *)madt_ptr;

        if (core_pic_startable(core_pic))
            max_cpus++;
    }

    if (max_cpus == 0)
        return NULL;

    struct limine_mp_info *ret = ext_mem_alloc_counted(max_cpus, sizeof(struct limine_mp_info));

    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
         (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length;
         madt_ptr += *(madt_ptr + 1)) {
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length)
            break;

        if (*madt_ptr != MADT_ENTRY_CORE_PIC)
            continue;

        if (*(madt_ptr + 1) < sizeof(struct madt_core_pic))
            continue;

        struct madt_core_pic *core_pic = (void *)madt_ptr;

        if (!core_pic_startable(core_pic))
            continue;

        struct limine_mp_info *info_struct = &ret[*cpu_count];
        info_struct->processor_id = core_pic->acpi_processor_uid;
        info_struct->phys_id = core_pic->core_id;

        // Do not try to restart the BSP.
        if (core_pic->core_id == *bsp_phys_id) {
            (*cpu_count)++;
            continue;
        }

        printv("smp: Found candidate AP for bring-up. Core ID: %u\n", core_pic->core_id);

        if (!smp_start_ap(core_pic->core_id, info_struct,
                          (uint64_t)(uintptr_t)pagemap.pgd[0],
                          (uint64_t)(uintptr_t)pagemap.pgd[1],
                          hhdm_offset)) {
            print("smp: FAILED to bring-up AP\n");
            continue;
        }

        printv("smp: Successfully brought up AP\n");
        (*cpu_count)++;
    }

    if (*cpu_count == 0) {
        pmm_free(ret, max_cpus * sizeof(struct limine_mp_info));
        return NULL;
    }

    return ret;
}

static struct limine_mp_info *try_dtb_smp(void *dtb, size_t *cpu_count,
                                          uint32_t *bsp_phys_id,
                                          pagemap_t pagemap,
                                          uint64_t hhdm_offset) {
    int cpus = fdt_path_offset(dtb, "/cpus");
    if (cpus < 0) {
        printv("smp: failed to find /cpus node: %s\n", fdt_strerror(cpus));
        return NULL;
    }

    int address_cells = fdt_address_cells(dtb, cpus);
    if (address_cells < 1) {
        printv("smp: fdt_address_cells failed: %s\n", fdt_strerror(address_cells));
        return NULL;
    }
    if (address_cells > 2) {
        printv("smp: illegal #address-cells value: %d\n", address_cells);
        return NULL;
    }

    *bsp_phys_id = loongarch_phys_id();
    *cpu_count = 0;

    size_t max_cpus = 0;
    int node;
    fdt_for_each_subnode(node, dtb, cpus) {
        const void *prop;
        int prop_len;

        if (!(prop = fdt_getprop(dtb, node, "device_type", NULL)) || strcmp(prop, "cpu"))
            continue;

        if (!(prop = fdt_getprop(dtb, node, "reg", &prop_len)) || prop_len < address_cells * 4)
            continue;

        uint64_t phys_id = 0;
        const uint8_t *bytes = prop;

        if (address_cells == 1) {
            phys_id = ((uint64_t)bytes[0] << 24)
                    | ((uint64_t)bytes[1] << 16)
                    | ((uint64_t)bytes[2] << 8)
                    | ((uint64_t)bytes[3] << 0);
        } else {
            phys_id = ((uint64_t)bytes[0] << 56)
                    | ((uint64_t)bytes[1] << 48)
                    | ((uint64_t)bytes[2] << 40)
                    | ((uint64_t)bytes[3] << 32)
                    | ((uint64_t)bytes[4] << 24)
                    | ((uint64_t)bytes[5] << 16)
                    | ((uint64_t)bytes[6] << 8)
                    | ((uint64_t)bytes[7] << 0);
        }

        if (phys_id > UINT32_MAX) {
            printv("smp: core id %U does not fit in 32 bits, skipping\n", phys_id);
            continue;
        }

        max_cpus++;
    }

    if (max_cpus == 0)
        return NULL;

    struct limine_mp_info *ret = ext_mem_alloc_counted(max_cpus, sizeof(struct limine_mp_info));

    fdt_for_each_subnode(node, dtb, cpus) {
        const void *prop;
        int prop_len;

        if (!(prop = fdt_getprop(dtb, node, "device_type", NULL)) || strcmp(prop, "cpu"))
            continue;

        if (!(prop = fdt_getprop(dtb, node, "reg", &prop_len)) || prop_len < address_cells * 4)
            continue;

        uint64_t phys_id = 0;
        const uint8_t *bytes = prop;

        if (address_cells == 1) {
            phys_id = ((uint64_t)bytes[0] << 24)
                    | ((uint64_t)bytes[1] << 16)
                    | ((uint64_t)bytes[2] << 8)
                    | ((uint64_t)bytes[3] << 0);
        } else {
            phys_id = ((uint64_t)bytes[0] << 56)
                    | ((uint64_t)bytes[1] << 48)
                    | ((uint64_t)bytes[2] << 40)
                    | ((uint64_t)bytes[3] << 32)
                    | ((uint64_t)bytes[4] << 24)
                    | ((uint64_t)bytes[5] << 16)
                    | ((uint64_t)bytes[6] << 8)
                    | ((uint64_t)bytes[7] << 0);
        }

        if (phys_id > UINT32_MAX) {
            printv("smp: core id %U does not fit in 32 bits, skipping\n", phys_id);
            continue;
        }

        struct limine_mp_info *info_struct = &ret[*cpu_count];
        info_struct->processor_id = 0;
        info_struct->phys_id = phys_id;

        // Do not try to restart the BSP.
        if (phys_id == *bsp_phys_id) {
            (*cpu_count)++;
            continue;
        }

        printv("smp: Found candidate AP for bring-up. Core ID: %U\n", phys_id);

        if (!smp_start_ap((uint32_t)phys_id, info_struct,
                          (uint64_t)(uintptr_t)pagemap.pgd[0],
                          (uint64_t)(uintptr_t)pagemap.pgd[1],
                          hhdm_offset)) {
            print("smp: FAILED to bring-up AP\n");
            continue;
        }

        printv("smp: Successfully brought up AP\n");
        (*cpu_count)++;
    }

    if (*cpu_count == 0) {
        pmm_free(ret, max_cpus * sizeof(struct limine_mp_info));
        return NULL;
    }

    return ret;
}

struct limine_mp_info *init_smp(void *dtb, size_t *cpu_count,
                                uint32_t *bsp_phys_id, pagemap_t pagemap,
                                uint64_t hhdm_offset) {
    struct limine_mp_info *info = NULL;

    if (acpi_get_rsdp() && (info = try_acpi_smp(cpu_count, bsp_phys_id, pagemap, hhdm_offset)))
        return info;

    if (dtb) {
        info = try_dtb_smp(dtb, cpu_count, bsp_phys_id, pagemap, hhdm_offset);
        return info;
    }

    printv("Failed to figure out how to start APs.");

    return NULL;
}

#else
#error Unknown architecture
#endif
