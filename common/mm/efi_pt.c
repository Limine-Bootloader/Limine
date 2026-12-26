#if defined(__x86_64__) && defined(UEFI)

#include <stdalign.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <efi.h>
#include <mm/efi_pt.h>
#include <mm/pmm.h>
#include <sys/cc.h>
#include <sys/cpu.h>
#include <lib/libc.h>
#include <lib/misc.h>

#define PTE_P ((uint64_t)1 << 0)
#define PTE_RW ((uint64_t)1 << 1)
#define PTE_US ((uint64_t)1 << 2)
#define PTE_PWT ((uint64_t)1 << 3)
#define PTE_PCD ((uint64_t)1 << 4)
#define PTE_A ((uint64_t)1 << 5)
#define PTE_D ((uint64_t)1 << 6)
#define PTE_PS ((uint64_t)1 << 7)
#define PTE_PAT_4K ((uint64_t)1 << 7)
#define PTE_PAT_BIG ((uint64_t)1 << 12)
// Marks an entry for a table of Limine's; ignored by the processor
#define PTE_ADDED ((uint64_t)1 << 9)
#define PTE_NX ((uint64_t)1 << 63)
#define PT_ADDR_MASK ((uint64_t)0x000FFFFFFFFFF000)

#define IA32_PAT_MSR 0x277
#define PAT_TYPE_UC 0x00
#define PAT_TYPE_WC 0x01
#define PAT_TYPE_WT 0x04
#define PAT_TYPE_WB 0x06
#define PAT_ENTRIES ((size_t)8)
// The entry that PTE_PCD and PTE_PWT select
#define PAT_INDEX_UC ((size_t)3)

static uintptr_t entry_address(uint64_t e) {
    return e & PT_ADDR_MASK & ~(cc_private_bit() | cc_shared_bit());
}

static bool la57_enabled(void) {
    uint64_t cr4;
    asm volatile ("mov %%cr4, %0" : "=r"(cr4));
    return !!(cr4 & ((uint64_t)1 << 12));
}

static bool gib_pages_supported(void) {
    uint32_t eax, ebx, ecx, edx;
    return cpuid(0x80000001, 0, &eax, &ebx, &ecx, &edx) && !!(edx & (1 << 26));
}

// Firmware may leave its page tables unmapped, or read-only (UEFI 2.11 section
// 2.3.4), but is taken to map the top-level one. The last entry of this copy
// of that one leads to a table that maps one page table of each level.
static alignas(0x1000) uint64_t window_top_level[512];
static alignas(0x1000) uint64_t window_table[512];
static uint64_t firmware_cr3;
static bool window_ints;

// CR3 may have marks that a virtual address cannot.
static const uint64_t *top_level_table(uintptr_t cr3) {
    return (const uint64_t *)(cr3 & PT_ADDR_MASK & (((uint64_t)1 << 47) - 1));
}

static void open_window(void) {
    window_ints = disable_interrupts();
    firmware_cr3 = read_cr("3");

    memcpy(window_top_level, top_level_table(firmware_cr3), 0x1000);
    window_top_level[511] = (uintptr_t)window_table | PTE_P | PTE_RW;
    window_table[0] = window_top_level[511];

    write_cr("3", (uintptr_t)window_top_level | (firmware_cr3 & ~PT_ADDR_MASK));
}

static void close_window(void) {
    write_cr("3", firmware_cr3);

    // A plain CR3 reload leaves global TLB entries intact, so a firmware FB
    // mapped with the global bit would keep its old memory type. Toggling
    // CR4.PGE flushes the whole TLB including global entries (Intel SDM
    // 325462-093 Vol. 3A, 5.10.4.1).
    uint64_t cr4 = read_cr("4");
    if ((cr4 & ((uint64_t)1 << 7)) != 0) {
        write_cr("4", cr4 & ~((uint64_t)1 << 7));
        write_cr("4", cr4);
    }

    if (window_ints) {
        enable_interrupts();
    }
}

// Valid until the next call for the same level.
static uint64_t *table_at(uint64_t entry, size_t lvl) {
    // The processor would set A and D, and the comparison fail. Page tables
    // are always private memory (AMD APM 24593 rev. 3.46, 15.34.5).
    uint64_t flags = PTE_P | PTE_RW | PTE_A | PTE_D | cc_private_bit();
    uint64_t mapping = (entry & PT_ADDR_MASK) | flags;
    uintptr_t window = la57_enabled() ? ~(uintptr_t)0 << 48 : ~(uintptr_t)0 << 39;
    uintptr_t table = window + lvl * 0x1000;

    if (window_table[lvl] != mapping) {
        window_table[lvl] = mapping;
        asm volatile ("invlpg (%[table])" :: [table] "r"(table) : "memory");
    }
    return (uint64_t *)table;
}

static uint64_t find_leaf(uintptr_t address, uint64_t *size) {
    open_window();
    const uint64_t *table = window_top_level;
    uint64_t e;

    for (size_t lvl = la57_enabled() ? 5 : 4; ; lvl--) {
        *size = (uint64_t)1 << ((lvl - 1) * 9 + 12);
        e = table[address / *size % 512];
        if ((e & PTE_P) == 0 || lvl == 1 || (lvl <= 3 && (e & PTE_PS) != 0)) {
            break;
        }
        table = table_at(e, lvl - 1);
    }

    close_window();
    return e;
}

// The host may name the wrong C-bit, or hide SEV (AMD GHCB 56421 rev. 2.04,
// 2.4.1), which the firmware's own mapping of Limine gives away.
void efi_pt_check_marks(void) {
    uint64_t private_bit = cc_private_bit();
    uint64_t bit = private_bit | cc_shared_bit();
    uint64_t memory_top = cc_memory_top();

    // Taking out a bit that memory's addresses have would lead to another
    // page. vTOM need not even be a single bit.
    if (cc_guest() != CC_GUEST_NONE && (memory_top > bit || (bit & (bit - 1)) != 0)) {
        panic(
            false,
            "efi_pt: Memory is marked by %X, which is no single bit above all its addresses",
            bit
        );
    }

    // An entry beyond all memory has a mark that the host does not name, so
    // the next table cannot be read.
    uintptr_t address = (uintptr_t)&efi_pt_check_marks;
    const uint64_t *top_level = top_level_table(read_cr("3"));
    uint64_t e = top_level[address >> (la57_enabled() ? 48 : 39) & 511];
    uint64_t mark = e & PT_ADDR_MASK & ~(((uint64_t)1 << 47) - 1);
    if (entry_address(e) < memory_top) {
        uint64_t size;
        e = find_leaf(address, &size);
        mark = (e ^ address) & PT_ADDR_MASK & ~(size - 1);
    }

    if (mark != private_bit) {
        panic(
            false, "efi_pt: The firmware's page tables mark private memory by %X, not %X",
            mark, private_bit
        );
    }
}

static bool marks_shared(uint64_t e) {
    uint64_t marks = cc_private_bit() | cc_shared_bit();
    return marks != 0 && (e & marks) == cc_shared_bit();
}

uintptr_t efi_pt_find_shared(uint64_t address) {
    // Virtual addresses are sign-extended.
    uint64_t top_bit = (uint64_t)1 << (la57_enabled() ? 56 : 47);
    uintptr_t mapping = ((address & (2 * top_bit - 1)) ^ top_bit) - top_bit;
    uint64_t size;
    uint64_t e = find_leaf(mapping, &size);
    uint64_t difference = (entry_address(e) ^ (address & ~cc_shared_bit())) & ~(size - 1);
    return (e & PTE_P) != 0 && marks_shared(e) && difference == 0 ? mapping : 0;
}

struct saved_entry {
    uint64_t table;
    size_t lvl;
    size_t index;
    uint64_t value;
};

struct saved_entries {
    struct saved_entry *entries;
    size_t max;
    size_t count;
};

static struct saved_entries fb_entries;
// Filled before there is a menu, as returning to that frees later allocations.
static struct saved_entries added_entries;
static uint64_t saved_pat = 0;
static bool pat_modified = false;

static int wc_pat_index = -1;
static bool gib_supported = false;

static void save_entry(
    struct saved_entries *saved,
    uint64_t table,
    size_t lvl,
    size_t index,
    uint64_t value
) {
    if (saved->count == saved->max) {
        size_t size = saved->max * sizeof(struct saved_entry);
        size_t new_size = MAX(2 * size, (size_t)0x3000);
        saved->entries = pmm_realloc(saved->entries, size, new_size);
        saved->max = new_size / sizeof(struct saved_entry);
    }
    saved->entries[saved->count++] = (struct saved_entry){
        .table = table,
        .lvl = lvl,
        .index = index,
        .value = value
    };
}

// Caches off + TLB flushed for a safe PAT-MSR memory-type change.
static void cache_off(uint64_t *old_cr0) {
    asm volatile ("mov %%cr0, %0" : "=r"(*old_cr0) :: "memory");
    asm volatile ("mov %0, %%cr0"
        :: "r"((*old_cr0 | ((uint64_t)1 << 30)) & ~((uint64_t)1 << 29))
        : "memory");
    asm volatile ("wbinvd" ::: "memory");
    uint64_t cr3;
    asm volatile ("mov %%cr3, %0" : "=r"(cr3) :: "memory");
    asm volatile ("mov %0, %%cr3" :: "r"(cr3) : "memory");
}

static void cache_on(uint64_t old_cr0) {
    uint64_t cr3;
    asm volatile ("mov %%cr3, %0" : "=r"(cr3) :: "memory");
    asm volatile ("mov %0, %%cr3" :: "r"(cr3) : "memory");
    asm volatile ("wbinvd" ::: "memory");
    asm volatile ("mov %0, %%cr0" :: "r"(old_cr0) : "memory");
}

static void write_pat(uint64_t pat) {
    // A TD cannot turn its caches off (Intel TDX Module Base Specification
    // 348549-009, Table 11.6), nor has to, as no mapping uses the slot.
    if (cc_guest() == CC_GUEST_TDX) {
        wrmsr(IA32_PAT_MSR, pat);
        return;
    }

    uint64_t old_cr0;
    cache_off(&old_cr0);
    wrmsr(IA32_PAT_MSR, pat);
    cache_on(old_cr0);
}

static int pte_pat_index(uint64_t e, bool leaf4k) {
    uint64_t patbit = leaf4k ? PTE_PAT_4K : PTE_PAT_BIG;
    return (!!(e & patbit) << 2) | (!!(e & PTE_PCD) << 1) | !!(e & PTE_PWT);
}

// Non-leaf entries and CR3 have no PAT bit: typed by PCD/PWT only.
static int walk_pat_index(uint64_t e) {
    return (!!(e & PTE_PCD) << 1) | !!(e & PTE_PWT);
}

static void scan_walk(uint64_t entry, int lvl, uint8_t *used) {
    const uint64_t *table = table_at(entry, lvl);

    for (size_t i = 0; i < 512; i++) {
        if (*used == 0xff) {
            return;
        }
        uint64_t e = table[i];
        if (!(e & PTE_P)) {
            continue;
        }
        if ((lvl == 1) || (lvl <= 3 && (e & PTE_PS))) {
            *used |= 1 << pte_pat_index(e, lvl == 1);
        } else {
            *used |= 1 << walk_pat_index(e);
            scan_walk(e, lvl - 1, used);
        }
    }
}

static uint8_t scan_used_pat_indices(void) {
    uint8_t used = 1 << walk_pat_index(firmware_cr3);
    scan_walk(firmware_cr3, la57_enabled() ? 5 : 4, &used);
    return used;
}

// Reuse a WC slot if present, else repurpose one no live mapping selects.
static bool ensure_wc_pat_slot(void) {
    if (wc_pat_index >= 0) {
        return true;
    }

    uint32_t eax, ebx, ecx, edx;
    if (!cpuid(1, 0, &eax, &ebx, &ecx, &edx) || !(edx & (1 << 16))) {
        return false;
    }

    uint64_t pat = rdmsr(IA32_PAT_MSR);

    for (int i = 0; i < 8; i++) {
        if (((pat >> (i * 8)) & 0xff) == PAT_TYPE_WC) {
            wc_pat_index = i;
            return true;
        }
    }

    uint8_t used = scan_used_pat_indices();

    int slot = -1;
    for (int i = 4; i < 8; i++) {
        if (!(used & (1 << i))) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < 4; i++) {
            if (!(used & (1 << i))) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        return false;
    }

    saved_pat = pat;
    pat_modified = true;

    pat = (pat & ~((uint64_t)0xff << (slot * 8)))
        | ((uint64_t)PAT_TYPE_WC << (slot * 8));

    write_pat(pat);

    wc_pat_index = slot;
    return true;
}

static uint64_t pte_set_pat(uint64_t e, int idx, bool leaf4k) {
    uint64_t patbit = leaf4k ? PTE_PAT_4K : PTE_PAT_BIG;
    e &= ~(PTE_PWT | PTE_PCD | patbit);
    if (idx & 1) e |= PTE_PWT;
    if (idx & 2) e |= PTE_PCD;
    if (idx & 4) e |= patbit;
    return e;
}

// Children inherit the parent mapping so memory sharing the leaf keeps its type.
static void split_leaf(uint64_t *t, uint64_t e, int lvl) {
    uint64_t leaf_sz = (uint64_t)1 << ((lvl - 1) * 9 + 12);
    uint64_t phys_base = entry_address(e) & ~(leaf_sz - 1);
    int idx = pte_pat_index(e, false);
    uint64_t flags = e & (PTE_P | PTE_RW | PTE_US | PTE_NX | cc_private_bit() | cc_shared_bit());

    int child_lvl = lvl - 1;
    uint64_t child_sz = (uint64_t)1 << ((child_lvl - 1) * 9 + 12);
    bool child_4k = child_lvl == 1;

    for (int i = 0; i < 512; i++) {
        uint64_t c = (phys_base + (uint64_t)i * child_sz) | flags;
        if (!child_4k) {
            c |= PTE_PS;
        }
        t[i] = pte_set_pat(c, idx, child_4k);
    }
}

// The memory map that a kernel gets may be final once boot services are gone,
// so nothing is allocated then. By then, only devices and framebuffers may
// lack tables.
#define SPARE_TABLES_COUNT 64
// The rest is for the framebuffer that a panic maps, which takes two tables of
// each level at most.
#define DEVICE_TABLES_COUNT 56
static uint64_t *spare_tables = NULL;
static size_t spare_tables_used = 0;

// Only takes one of the first max_spare spare tables.
static uint64_t *new_table(size_t max_spare) {
    if (!efi_boot_services_exited) {
        return ext_mem_alloc(0x1000);
    }
    if (spare_tables_used >= max_spare) {
        panic(false, "efi_pt: No page tables are left to map devices with");
    }
    return &spare_tables[spare_tables_used++ * 512];
}

// pristine: inside firmware tables (saved); tables we allocate are not, nor
// are any once boot services are gone.
static void wc_walk(
    uint64_t entry,
    int lvl,
    uint64_t tbl_va,
    uint64_t base,
    uint64_t end,
    bool pristine
) {
    uint64_t *table = table_at(entry, lvl);
    uint64_t step = (uint64_t)1 << ((lvl - 1) * 9 + 12);

    for (size_t i = 0; i < 512; i++) {
        uint64_t va = tbl_va + (uint64_t)i * step;
        if (va >= end) {
            break;
        }
        if (va + step <= base) {
            continue;
        }

        uint64_t *e = &table[i];
        bool present = !!(*e & PTE_P);
        bool is_leaf = (lvl == 1) || (present && lvl <= 3 && (*e & PTE_PS));
        bool fully = va >= base && va + step <= end;

        if (fully && lvl <= 3 && (lvl < 3 || gib_supported)) {
            uint64_t leaf;
            if (present && is_leaf) {
                leaf = (entry_address(*e) & ~(step - 1))
                     | (*e & (PTE_P | PTE_RW | PTE_US | PTE_NX));
            } else {
                leaf = va | PTE_P | PTE_RW;
            }
            leaf |= cc_framebuffer_bit(va);
            if (lvl >= 2) {
                leaf |= PTE_PS;
            }
            if (pristine) {
                save_entry(&fb_entries, entry, lvl, i, *e);
            }
            *e = pte_set_pat(leaf, wc_pat_index, lvl == 1);
            continue;
        }

        if (present && !is_leaf) {
            wc_walk(*e, lvl - 1, va, base, end, pristine);
            continue;
        }

        if (pristine) {
            save_entry(&fb_entries, entry, lvl, i, *e);
        }
        uint64_t *child = new_table(SPARE_TABLES_COUNT);
        if (present) {
            split_leaf(child, *e, lvl);
        }
        *e = (uintptr_t)child | PTE_P | PTE_RW | PTE_US | cc_private_bit();
        wc_walk(*e, lvl - 1, va, base, end, false);
    }
}

// Lines cached through the old WB mapping outlive the switch to WC, and a
// dirty one can later be written back over what went through WC. The SDM and
// APM have them flushed after the TLB, which the SDM lets a self-snooping
// processor skip.
static void flush_cached_range(uint64_t base, uint64_t end) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    cpuid(1, 0, &eax, &ebx, &ecx, &edx);

    if (edx & (1 << 27)) {
        return;
    }

    uint64_t line_size = ((ebx >> 8) & 0xff) * 8;

    if (!(edx & (1 << 19)) || line_size == 0) {
        asm volatile ("wbinvd" ::: "memory");
        return;
    }

    for (uint64_t p = base; p < end; p += line_size) {
        asm volatile ("clflush (%0)" :: "r"(p) : "memory");
    }
    asm volatile ("mfence" ::: "memory");
}

void efi_pt_set_fb_wc(uint64_t base, uint64_t size) {
    if (size == 0) {
        return;
    }

    uint64_t end = ALIGN_UP(CHECKED_ADD(base, size, return), 0x1000, return);
    base &= ~(uint64_t)0xfff;

    bool ints = disable_interrupts();
    open_window();

    bool has_slot = ensure_wc_pat_slot();
    if (has_slot) {
        gib_supported = gib_pages_supported();
        bool pristine = !efi_boot_services_exited;
        wc_walk(firmware_cr3, la57_enabled() ? 5 : 4, 0, base, end, pristine);
    }

    close_window();
    if (has_slot) {
        flush_cached_range(base, end);
    }

    if (ints) {
        enable_interrupts();
    }
}

void efi_pt_restore(void) {
    bool ints = disable_interrupts();

    if (fb_entries.count != 0) {
        open_window();
        while (fb_entries.count > 0) {
            const struct saved_entry *saved = &fb_entries.entries[--fb_entries.count];
            table_at(saved->table, saved->lvl)[saved->index] = saved->value;
        }
        close_window();
    }

    if (pat_modified) {
        write_pat(saved_pat);
    }

    if (ints) {
        enable_interrupts();
    }

    pat_modified = false;
    wc_pat_index = -1;
}

// Returns PAT_ENTRIES where the PAT has no such entry.
static size_t find_pat_index(uint8_t type) {
    // efi_pt_restore() takes back what ensure_wc_pat_slot() has changed.
    uint64_t pat = pat_modified ? saved_pat : rdmsr(IA32_PAT_MSR);
    size_t index = 0;
    while (index < PAT_ENTRIES && (uint8_t)(pat >> (index * 8)) != type) {
        index++;
    }
    return index;
}

// Maps [base, end) at its own address, with these flags, where nothing is
// mapped. Without PTE_P among them, only adds the page tables for that. With
// make_rwx, makes all of it but shared memory writable and executable, too.
static void add_range(
    uint64_t base,
    uint64_t end,
    uint64_t flags,
    size_t pat_index,
    bool make_rwx
) {
    while (base < end) {
        uint64_t table = firmware_cr3 & PT_ADDR_MASK;
        uint64_t size;

        for (size_t lvl = la57_enabled() ? 5 : 4; ; lvl--) {
            size = (uint64_t)1 << ((lvl - 1) * 9 + 12);
            size_t i = base / size % 512;
            uint64_t *e = &table_at(table, lvl)[i];

            if ((*e & PTE_P) == 0) {
                // As in map_pages(), no large page spans the first MiB.
                bool can_be_leaf = lvl == 1 || (lvl <= (gib_supported ? 3 : 2) && base != 0);
                bool is_new_leaf = can_be_leaf && base % size == 0 && end - base >= size;
                if (is_new_leaf && (flags & PTE_P) == 0) {
                    break;
                }

                // What is in a table of Limine's goes with it.
                if (!efi_boot_services_exited && (table & PTE_ADDED) == 0) {
                    save_entry(&added_entries, table, lvl, i, *e);
                }
                if (is_new_leaf) {
                    uint64_t leaf = base | flags | (lvl > 1 ? PTE_PS : 0);
                    *e = pte_set_pat(leaf, pat_index, lvl == 1);
                } else {
                    uint64_t *next = new_table(DEVICE_TABLES_COUNT);
                    *e = (uintptr_t)next | PTE_P | PTE_RW | PTE_ADDED | cc_private_bit();
                }
            }

            bool is_leaf = lvl == 1 || (lvl <= 3 && (*e & PTE_PS) != 0);
            if (make_rwx && !(is_leaf && marks_shared(*e))) {
                *e = (*e | PTE_RW) & ~PTE_NX;
            }
            if (is_leaf) {
                break;
            }
            table = *e;
        }

        base = ALIGN_DOWN(base, size) + size;
    }
}

// Returns the entry of the PAT for memory with these attributes, or
// PAT_ENTRIES. What cannot be write-back is the first of write-through,
// write-combining, and uncacheable that it can be. No cacheability attribute
// at all says nothing.
static size_t memory_pat_index(uint64_t attribute) {
    uint64_t cacheability = EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT | EFI_MEMORY_WB
                          | EFI_MEMORY_UCE;
    if ((attribute & cacheability) == 0 || (attribute & EFI_MEMORY_WB) != 0) {
        return find_pat_index(PAT_TYPE_WB);
    }

    size_t pat_index = PAT_ENTRIES;
    if ((attribute & EFI_MEMORY_WT) != 0) {
        pat_index = find_pat_index(PAT_TYPE_WT);
    }
    if (pat_index == PAT_ENTRIES && (attribute & EFI_MEMORY_WC) != 0) {
        pat_index = find_pat_index(PAT_TYPE_WC);
    }
    if (pat_index == PAT_ENTRIES && (attribute & EFI_MEMORY_UC) != 0) {
        pat_index = find_pat_index(PAT_TYPE_UC);
    }
    return pat_index;
}

static bool is_mapped_type(uint32_t type) {
    switch (type) {
        // This is Limine, and what it has loaded.
        case EFI_LOADER_CODE:
        case EFI_LOADER_DATA:
        // Limine allocates this, and kernels use it before they have page
        // tables.
        case EFI_CONVENTIONAL_MEMORY:
        // SEV-SNP guests accept this by its virtual address.
        case EFI_UNACCEPTED_MEMORY_TYPE:
        // Limine's stack, the GDT, and configuration tables are here.
        case EFI_BOOT_SERVICES_CODE:
        case EFI_BOOT_SERVICES_DATA:
        // The system table and the SMBIOS tables are here.
        case EFI_RUNTIME_SERVICES_CODE:
        case EFI_RUNTIME_SERVICES_DATA:
        // The ACPI tables are here.
        case EFI_ACPI_RECLAIM_MEMORY:
        case EFI_ACPI_MEMORY_NVS: {
            return true;
        }
        default: {
            return false;
        }
    }
}

// Returns the entry of the PAT for memory at an address, or PAT_ENTRIES where
// nothing is to be mapped, sets *held to whether the firmware still has it,
// and lowers *top to where either changes.
static size_t find_memory(uint64_t address, uint64_t *top, bool *held) {
    uint64_t end = *top;
    uint64_t base = address;
    size_t found = PAT_ENTRIES;

    while (base < end) {
        uint64_t next = end;
        const struct efi_memory_descriptor *entry = pmm_find_uefi_memory(base, &next);
        size_t found_here = PAT_ENTRIES;
        bool held_here = false;
        if (entry != NULL && is_mapped_type(entry->type)) {
            found_here = memory_pat_index(entry->attribute);
            // Unaccepted memory is nobody's yet.
            held_here = !efi_boot_services_exited && entry->type != EFI_CONVENTIONAL_MEMORY
                     && entry->type != EFI_UNACCEPTED_MEMORY_TYPE;
        }
        if (base == address) {
            found = found_here;
            *held = held_here;
        } else if (found_here != found || held_here != *held) {
            break;
        }
        *top = next;
        base = next;
    }
    return found;
}

void efi_pt_map_all(void) {
    if (spare_tables == NULL) {
        spare_tables = ext_mem_alloc(SPARE_TABLES_COUNT * 0x1000);
        gib_supported = gib_pages_supported();
    }

    // This is where the lower half ends.
    uint64_t limit = (uint64_t)1 << (la57_enabled() ? 56 : 47);
    uint64_t base = 0;

    open_window();
    while (base < limit) {
        uint64_t top = limit;
        bool held = false;
        size_t pat_index = find_memory(base, &top, &held);
        if (pat_index != PAT_ENTRIES) {
            // What the firmware holds and does not map, such as a guard page,
            // stays so while there are boot services.
            uint64_t flags = held ? 0 : cc_private_bit() | PTE_P | PTE_RW;
            add_range(base, top, flags, pat_index, efi_boot_services_exited);
        }
        base = top;
    }
    // Unlike other devices, this one is used by all processors, so it is
    // mapped before others start. A guest's is mapped when it is used.
    if (efi_boot_services_exited && cc_guest() == CC_GUEST_NONE) {
        uint64_t lapic = rdmsr(0x1b) & PT_ADDR_MASK;
        add_range(lapic, lapic + 0x1000, PTE_P | PTE_RW, PAT_INDEX_UC, false);
    }
    close_window();
}

// Page tables, by level, that map one device of a guest
static alignas(0x1000) uint64_t device_tables[5][512];
static uint64_t device_base;
static uint64_t cr3_before_device = 0;

void efi_pt_unmap_device(void) {
    if (cr3_before_device != 0) {
        write_cr("3", cr3_before_device);
        cr3_before_device = 0;
    }
}

// The host gives devices' addresses, and must not have the guest's own memory
// shared or written to by them.
static bool can_be_device(uint64_t base, uint64_t size) {
    uint64_t page = ALIGN_DOWN(base, 0x1000);
    uint64_t last = base + size - 1;
    if (page != entry_address(base) || base >> 21 != last >> 21) {
        return false;
    }

    while (page <= last && !cc_is_ram(page)) {
        page += 0x1000;
    }
    return page > last;
}

void efi_pt_map_device(uint64_t base, uint64_t size) {
    if (cc_guest() == CC_GUEST_NONE) {
        open_window();
        add_range(ALIGN_DOWN(base, 0x1000), base + size, PTE_P | PTE_RW, PAT_INDEX_UC, false);
        close_window();
        return;
    }

    // Application processors stop here, as the local APIC is mapped while they
    // start.
    if (cr3_before_device != 0 && base == device_base) {
        return;
    }

    if (!can_be_device(base, size)) {
        panic(false, "efi_pt: The host has a device at %X, where none can be", base);
    }

    efi_pt_unmap_device();
    device_base = base;

    open_window();
    size_t levels = la57_enabled() ? 5 : 4;
    uint64_t e = firmware_cr3 | PTE_P;
    for (size_t lvl = levels; lvl > 0; lvl--) {
        uint64_t *table = device_tables[lvl - 1];
        if ((e & PTE_P) == 0) {
            memset(table, 0, 0x1000);
        } else if ((e & PTE_PS) != 0) {
            split_leaf(table, e, lvl + 1);
        } else {
            memcpy(table, table_at(e, lvl), 0x1000);
        }
        if (lvl > 1) {
            uint64_t *slot = &table[base >> (lvl * 9 + 3) & 511];
            uint64_t next = (uintptr_t)device_tables[lvl - 2];
            e = *slot;
            *slot = next | PTE_P | PTE_RW | PTE_US | cc_private_bit();
        }
    }
    close_window();

    for (uintptr_t page = ALIGN_DOWN(base, 0x1000); page < base + size; page += 0x1000) {
        device_tables[0][page >> 12 & 511] = page | PTE_P | PTE_RW | PTE_PCD | PTE_PWT
                                           | cc_shared_bit();
    }

    cr3_before_device = read_cr("3");
    write_cr("3", (uintptr_t)device_tables[levels - 1] | (cr3_before_device & ~PT_ADDR_MASK));
}

// Returns whether the entry stays, as it maps memory that the firmware has
// taken since. Its table is then left to the firmware.
static bool remove_added(uint64_t *e, size_t lvl) {
    if ((*e & PTE_P) == 0) {
        return false;
    }

    if (lvl == 1 || (lvl <= 3 && (*e & PTE_PS) != 0)) {
        uint64_t size = (uint64_t)1 << ((lvl - 1) * 9 + 12);
        uintptr_t base = ALIGN_DOWN(entry_address(*e), size);
        if (!pmm_is_free(base, base + size)) {
            return true;
        }
        *e &= ~PTE_P;
        return false;
    }

    bool in_use = false;
    for (size_t i = 0; i < 512; i++) {
        in_use = remove_added(&table_at(*e, lvl - 1)[i], lvl - 1) || in_use;
    }
    if (in_use && (*e & PTE_ADDED) != 0) {
        uintptr_t table = entry_address(*e);
        memmap_alloc_range_in(
            untouched_memmap, &untouched_memmap_entries, table, 0x1000, MEMMAP_EFI_RECLAIMABLE,
            MEMMAP_USABLE, true, false, false
        );
        // A chainloaded Limine would take the table for its own.
        *e &= ~PTE_ADDED;
    } else if ((*e & PTE_ADDED) != 0) {
        // The table is about to be freed.
        *e = 0;
    }
    return in_use;
}

void efi_pt_unmap_all(void) {
    open_window();
    while (added_entries.count > 0) {
        const struct saved_entry *saved = &added_entries.entries[--added_entries.count];
        uint64_t *e = &table_at(saved->table, saved->lvl)[saved->index];
        if (!remove_added(e, saved->lvl)) {
            *e = saved->value;
        }
    }
    close_window();
}

#endif
