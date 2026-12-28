#if defined(__x86_64__) && defined(UEFI)

#include <stdalign.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <mm/efi_pt.h>
#include <mm/pmm.h>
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
#define PTE_NX ((uint64_t)1 << 63)
#define PT_ADDR_MASK ((uint64_t)0x000FFFFFFFFFF000)

#define IA32_PAT_MSR 0x277
#define PAT_TYPE_WC 0x01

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

static void open_window(void) {
    window_ints = disable_interrupts();
    firmware_cr3 = read_cr("3");

    memcpy(window_top_level, (const void *)(firmware_cr3 & PT_ADDR_MASK), 0x1000);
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
    // The processor would set A and D, and the comparison fail.
    uint64_t mapping = (entry & PT_ADDR_MASK) | PTE_P | PTE_RW | PTE_A | PTE_D;
    uintptr_t window = la57_enabled() ? ~(uintptr_t)0 << 48 : ~(uintptr_t)0 << 39;
    uintptr_t table = window + lvl * 0x1000;

    if (window_table[lvl] != mapping) {
        window_table[lvl] = mapping;
        asm volatile ("invlpg (%[table])" :: [table] "r"(table) : "memory");
    }
    return (uint64_t *)table;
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

    uint64_t old_cr0;
    cache_off(&old_cr0);
    wrmsr(IA32_PAT_MSR, pat);
    cache_on(old_cr0);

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
static uint64_t *split_leaf(uint64_t e, int lvl) {
    uint64_t leaf_sz = (uint64_t)1 << ((lvl - 1) * 9 + 12);
    uint64_t phys_base = e & PT_ADDR_MASK & ~(leaf_sz - 1);
    int idx = pte_pat_index(e, false);
    uint64_t flags = e & (PTE_P | PTE_RW | PTE_US | PTE_NX);

    int child_lvl = lvl - 1;
    uint64_t child_sz = (uint64_t)1 << ((child_lvl - 1) * 9 + 12);
    bool child_4k = child_lvl == 1;

    uint64_t *t = ext_mem_alloc(0x1000);
    for (int i = 0; i < 512; i++) {
        uint64_t c = (phys_base + (uint64_t)i * child_sz) | flags;
        if (!child_4k) {
            c |= PTE_PS;
        }
        t[i] = pte_set_pat(c, idx, child_4k);
    }
    return t;
}

// pristine: inside firmware tables (saved); tables we allocate are not.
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
                leaf = (*e & PT_ADDR_MASK & ~(step - 1))
                     | (*e & (PTE_P | PTE_RW | PTE_US | PTE_NX));
            } else {
                leaf = va | PTE_P | PTE_RW;
            }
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
        uint64_t *child;
        if (present) {
            child = split_leaf(*e, lvl);
        } else {
            child = ext_mem_alloc(0x1000);
        }
        *e = (uint64_t)child | PTE_P | PTE_RW | PTE_US;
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
        wc_walk(firmware_cr3, la57_enabled() ? 5 : 4, 0, base, end, true);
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
        uint64_t old_cr0;
        cache_off(&old_cr0);
        wrmsr(IA32_PAT_MSR, saved_pat);
        cache_on(old_cr0);
    }

    if (ints) {
        enable_interrupts();
    }

    pat_modified = false;
    wc_pat_index = -1;
}

#endif
