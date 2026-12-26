#if defined(__x86_64__) || defined(__i386__)

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <mm/mtrr.h>
#include <mm/pmm.h>
#include <sys/cc.h>
#include <sys/cpu.h>
#include <lib/print.h>
#include <lib/misc.h>

static bool mtrr_supported(void) {
    uint32_t eax, ebx, ecx, edx;

    if (!cpuid(1, 0, &eax, &ebx, &ecx, &edx))
        return false;

    return !!(edx & (1 << 12));
}

/* A cr3 reload leaves global TLB entries intact, so a range mapped with the
   global bit would keep its old memory type across an MTRR change. Toggling
   cr4.PGE is what the SDM prescribes to flush those too. */
static void flush_tlb(void) {
    uintptr_t cr4;
    asm volatile ("mov %%cr4, %0" : "=r"(cr4) :: "memory");
    if (cr4 & ((uintptr_t)1 << 7)) {
        asm volatile ("mov %0, %%cr4" :: "r"(cr4 & ~((uintptr_t)1 << 7)) : "memory");
        asm volatile ("mov %0, %%cr4" :: "r"(cr4) : "memory");
    } else {
        uintptr_t cr3;
        asm volatile ("mov %%cr3, %0" : "=r"(cr3) :: "memory");
        asm volatile ("mov %0, %%cr3" :: "r"(cr3) : "memory");
    }
}

uint64_t *saved_mtrrs = NULL;
// A host may answer otherwise when asked again.
static uint8_t saved_var_count = 0;
static bool saved_fixed = false;

void mtrr_save(void) {
    if (saved_mtrrs != NULL) {
        return;
    }
    if (!mtrr_supported()) {
        return;
    }

    bool ints = disable_interrupts();

    uint64_t ia32_mtrrcap = rdmsr(0xfe);

    uint8_t var_reg_count = ia32_mtrrcap & 0xff;
    bool fix_supported = !!(ia32_mtrrcap & ((uint64_t)1 << 8));

    saved_var_count = var_reg_count;
    saved_fixed = fix_supported;
    saved_mtrrs = ext_mem_alloc((
        (var_reg_count * 2) /* variable MTRRs, 2 MSRs each */
      + 11                  /* 11 fixed MTRRs */
      + 1                   /* 1 default type MTRR */
    ) * sizeof(uint64_t));

    /* save variable range MTRRs */
    for (unsigned i = 0; i < (unsigned)var_reg_count * 2; i += 2) {
        saved_mtrrs[i] = rdmsr(0x200 + i);
        saved_mtrrs[i + 1] = rdmsr(0x200 + i + 1);
    }

    /* save fixed range MTRRs, if supported by the CPU */
    if (fix_supported) {
        saved_mtrrs[var_reg_count * 2 + 0] = rdmsr(0x250);
        saved_mtrrs[var_reg_count * 2 + 1] = rdmsr(0x258);
        saved_mtrrs[var_reg_count * 2 + 2] = rdmsr(0x259);
        saved_mtrrs[var_reg_count * 2 + 3] = rdmsr(0x268);
        saved_mtrrs[var_reg_count * 2 + 4] = rdmsr(0x269);
        saved_mtrrs[var_reg_count * 2 + 5] = rdmsr(0x26a);
        saved_mtrrs[var_reg_count * 2 + 6] = rdmsr(0x26b);
        saved_mtrrs[var_reg_count * 2 + 7] = rdmsr(0x26c);
        saved_mtrrs[var_reg_count * 2 + 8] = rdmsr(0x26d);
        saved_mtrrs[var_reg_count * 2 + 9] = rdmsr(0x26e);
        saved_mtrrs[var_reg_count * 2 + 10] = rdmsr(0x26f);
    }

    /* save MTRR default type */
    saved_mtrrs[var_reg_count * 2 + 11] = rdmsr(0x2ff);

    if (ints) {
        enable_interrupts();
    }
}

void mtrr_restore(void) {
    if (saved_mtrrs == NULL) {
        return;
    }

    uint8_t var_reg_count = saved_var_count;
    bool fix_supported = saved_fixed;

    bool ints = disable_interrupts();

    /* according to the Intel SDM 12.11.7.2 "MemTypeSet() Function",
       we need to follow this procedure before changing MTRR set up */

    bool caches_off = true;
#if defined(UEFI) && defined(__x86_64__)
    // A guest's MTRRs change no memory type (AMD APM 24593 rev. 3.46,
    // 15.25.9), and a TD cannot turn its caches off (Intel TDX Module Base
    // Specification 348549-009, Table 11.6).
    caches_off = !cc_state_protected();
#endif

    /* save old cr0 and then enable the CD flag and disable the NW flag */
    uintptr_t old_cr0;
    asm volatile ("mov %%cr0, %0" : "=r"(old_cr0) :: "memory");
    if (caches_off) {
        uintptr_t new_cr0 = (old_cr0 | (1 << 30)) & ~((uintptr_t)1 << 29);
        write_cr("0", new_cr0);
        asm volatile ("wbinvd" ::: "memory");
    }

    /* flush the TLB */
    flush_tlb();

    /* disable the MTRRs */
    uint64_t mtrr_def = rdmsr(0x2ff);
    mtrr_def &= ~((uint64_t)1 << 11);
    wrmsr(0x2ff, mtrr_def);

    /* restore variable range MTRRs */
    for (unsigned i = 0; i < (unsigned)var_reg_count * 2; i += 2) {
        wrmsr(0x200 + i, saved_mtrrs[i]);
        wrmsr(0x200 + i + 1, saved_mtrrs[i + 1]);
    }

    /* restore fixed range MTRRs, if supported by the CPU */
    if (fix_supported) {
        wrmsr(0x250, saved_mtrrs[var_reg_count * 2 + 0]);
        wrmsr(0x258, saved_mtrrs[var_reg_count * 2 + 1]);
        wrmsr(0x259, saved_mtrrs[var_reg_count * 2 + 2]);
        wrmsr(0x268, saved_mtrrs[var_reg_count * 2 + 3]);
        wrmsr(0x269, saved_mtrrs[var_reg_count * 2 + 4]);
        wrmsr(0x26a, saved_mtrrs[var_reg_count * 2 + 5]);
        wrmsr(0x26b, saved_mtrrs[var_reg_count * 2 + 6]);
        wrmsr(0x26c, saved_mtrrs[var_reg_count * 2 + 7]);
        wrmsr(0x26d, saved_mtrrs[var_reg_count * 2 + 8]);
        wrmsr(0x26e, saved_mtrrs[var_reg_count * 2 + 9]);
        wrmsr(0x26f, saved_mtrrs[var_reg_count * 2 + 10]);
    }

    /* restore MTRR default type, with the E and FE flags as they were saved */
    wrmsr(0x2ff, saved_mtrrs[var_reg_count * 2 + 11]);

    /* now do the opposite of the cache disable and flush from above */

    /* flush the TLB */
    flush_tlb();

    if (caches_off) {
        asm volatile ("wbinvd" ::: "memory");
        write_cr("0", old_cr0);
    }

    if (ints) {
        enable_interrupts();
    }
}

#define MTRR_TYPE_WC 1

static bool wc_add_mtrr(uint64_t base, uint64_t size, uint8_t type,
                        uint8_t maxphysaddr, uint8_t var_reg_count) {
    uint8_t slot = 0xff;
    for (uint8_t i = 0; i < var_reg_count; i++) {
        if (!(rdmsr(0x200 + i * 2 + 1) & ((uint64_t)1 << 11))) {
            slot = i;
            break;
        }
    }
    if (slot == 0xff) {
        return false;
    }
    uint64_t mask = (((uint64_t)1 << maxphysaddr) - 1) & ~(size - 1);
    wrmsr(0x200 + slot * 2, base | type);
    wrmsr(0x200 + slot * 2 + 1, mask | ((uint64_t)1 << 11));
    return true;
}

static bool wc_add_chunks(uint64_t base, uint64_t span, uint8_t type,
                          uint8_t maxphysaddr, uint8_t var_reg_count) {
    while (span > 0) {
        uint64_t align_k = base != 0 ? ((uint64_t)1 << __builtin_ctzll(base)) : span;
        uint64_t size_k = (uint64_t)1 << (63 - __builtin_clzll(span));
        uint64_t k = align_k < size_k ? align_k : size_k;

        if (!wc_add_mtrr(base, k, type, maxphysaddr, var_reg_count)) {
            return false;
        }
        base += k;
        span -= k;
    }
    return true;
}

bool mtrr_wc_add_fb_range(uint64_t base, uint64_t size) {
    if (size == 0 || !mtrr_supported()) {
        return false;
    }

    uint64_t mtrrcap = rdmsr(0xfe);
    if (!(mtrrcap & ((uint64_t)1 << 10))) {
        return false;
    }
    uint8_t var_reg_count = mtrrcap & 0xff;

    uint32_t eax, ebx, ecx, edx;
    if (!cpuid(0x80000008, 0, &eax, &ebx, &ecx, &edx)) {
        return false;
    }
    uint8_t maxphysaddr = eax & 0xff;
    if (maxphysaddr < 32 || maxphysaddr > 52) {
        return false;
    }

    uint64_t end = ALIGN_UP(CHECKED_ADD(base, size, return false), 0x1000, return false);
    base &= ~(uint64_t)0xfff;
    size = end - base;

    for (uint8_t i = 0; i < var_reg_count; i++) {
        uint64_t mb = rdmsr(0x200 + i * 2);
        uint64_t mm = rdmsr(0x200 + i * 2 + 1);
        if (!(mm & ((uint64_t)1 << 11))) {
            continue;
        }
        uint64_t exist_mask = mm & ~(uint64_t)0xfff;
        uint64_t exist_base = mb & ~(uint64_t)0xfff;
        for (uint64_t a = base; a < end; a += 0x1000) {
            if ((a & exist_mask) == (exist_base & exist_mask)) {
                return false;
            }
        }
    }

    mtrr_save();

#if defined(UEFI)
    asm volatile ("cli");
#endif

    uintptr_t old_cr0;
    asm volatile ("mov %%cr0, %0" : "=r"(old_cr0) :: "memory");
    uintptr_t new_cr0 = (old_cr0 | (1U << 30)) & ~((uintptr_t)1 << 29);
    asm volatile ("mov %0, %%cr0" :: "r"(new_cr0) : "memory");
    asm volatile ("wbinvd" ::: "memory");

    flush_tlb();

    uint64_t mtrr_def = rdmsr(0x2ff);
    wrmsr(0x2ff, mtrr_def & ~((uint64_t)1 << 11));

    bool ok = wc_add_chunks(base, size, MTRR_TYPE_WC, maxphysaddr, var_reg_count);

    wrmsr(0x2ff, mtrr_def);

    flush_tlb();
    asm volatile ("wbinvd" ::: "memory");
    asm volatile ("mov %0, %%cr0" :: "r"(old_cr0) : "memory");

#if defined(UEFI)
    asm volatile ("sti");
#endif

    return ok;
}

#endif
