#ifndef MM__VMM_H
#define MM__VMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__x86_64__) || defined(__i386__)

#define VMM_FLAG_WRITE   ((uint64_t)1 << 1)
#define VMM_FLAG_NOEXEC  ((uint64_t)1 << 63)
#define VMM_FLAG_FB      (((uint64_t)1 << 3) | ((uint64_t)1 << 12))
#define VMM_FLAG_UNCACHEABLE (((uint64_t)1 << 3) | ((uint64_t)1 << 4))

#define VMM_MAX_LEVEL 3

#define PAGING_MODE_X86_64_4LVL 0
#define PAGING_MODE_X86_64_5LVL 1

#define PAGING_MODE_MIN PAGING_MODE_X86_64_4LVL
#define PAGING_MODE_MAX PAGING_MODE_X86_64_5LVL

#define paging_mode_va_bits(mode) ((mode) ? 57 : 48)

static inline uint64_t paging_mode_higher_half(int paging_mode) {
    if (paging_mode == PAGING_MODE_X86_64_5LVL) {
        return 0xff00000000000000;
    } else {
        return 0xffff800000000000;
    }
}

typedef struct {
    int   levels;
    void *top_level;
} pagemap_t;

#define VMM_PAGE_SIZE_4KIB ((size_t)0)
#define VMM_PAGE_SIZE_2MIB ((size_t)1)
#define VMM_PAGE_SIZE_1GIB ((size_t)2)

pagemap_t new_pagemap(int lv);
// On x86-64 UEFI, the flags also take cc_private_bit() and cc_shared_bit().
void map_page(
    pagemap_t pagemap, uint64_t virt_addr, uint64_t phys_addr, uint64_t flags, size_t page_size
);

#elif defined(__aarch64__)

// We use fake flags here because these don't properly map onto the
// aarch64 flags.
#define VMM_FLAG_WRITE   ((uint64_t)1 << 0)
#define VMM_FLAG_NOEXEC  ((uint64_t)1 << 1)
#define VMM_FLAG_FB      ((uint64_t)1 << 2)

#define VMM_MAX_LEVEL 3

#define PAGING_MODE_AARCH64_4LVL 0
#define PAGING_MODE_AARCH64_5LVL 1

#define PAGING_MODE_MIN PAGING_MODE_AARCH64_4LVL
#define PAGING_MODE_MAX PAGING_MODE_AARCH64_5LVL

#define paging_mode_va_bits(mode) ((mode) ? 53 : 49)

static inline uint64_t paging_mode_higher_half(int paging_mode) {
    if (paging_mode == PAGING_MODE_AARCH64_5LVL) {
        return 0xfff0000000000000;
    } else {
        return 0xffff000000000000;
    }
}

typedef struct {
    int   levels;
    void *top_level[2];
} pagemap_t;

static inline uint64_t make_ttbr(pagemap_t pagemap, int half) {
    uint64_t addr = (uint64_t)(uintptr_t)pagemap.top_level[half];

    if (pagemap.levels == 5) {
        // TCR_EL1.DS shrinks TTBRn_EL1's BADDR field to bits 47:1 and puts
        // bits 51:48 of the table address in TTBRn_EL1[5:2].
        return (addr & 0x0000ffffffffffff) | (((addr >> 48) & 0xf) << 2);
    }

    return addr;
}

#define VMM_PAGE_SIZE_4KIB ((size_t)0)
#define VMM_PAGE_SIZE_2MIB ((size_t)1)
#define VMM_PAGE_SIZE_1GIB ((size_t)2)

void vmm_assert_4k_pages(void);
int vmm_max_paging_mode(void);
pagemap_t new_pagemap(int lv);
void map_page(
    pagemap_t pagemap, uint64_t virt_addr, uint64_t phys_addr, uint64_t flags, size_t page_size
);

#elif defined(__riscv)

// We use fake flags here because these don't properly map onto the
// RISC-V flags.
#define VMM_FLAG_WRITE   ((uint64_t)1 << 0)
#define VMM_FLAG_NOEXEC  ((uint64_t)1 << 1)
#define VMM_FLAG_FB      ((uint64_t)1 << 2)

#define VMM_MAX_LEVEL 5

#define PAGING_MODE_RISCV_SV39 8
#define PAGING_MODE_RISCV_SV48 9
#define PAGING_MODE_RISCV_SV57 10

#define PAGING_MODE_MIN PAGING_MODE_RISCV_SV39
#define PAGING_MODE_MAX PAGING_MODE_RISCV_SV57

int paging_mode_va_bits(int paging_mode);

#define VMM_PAGE_SIZE_4KIB ((size_t)0)
#define VMM_PAGE_SIZE_2MIB ((size_t)1)
#define VMM_PAGE_SIZE_1GIB ((size_t)2)
#define VMM_PAGE_SIZE_512GIB ((size_t)3)
#define VMM_PAGE_SIZE_256TIB ((size_t)4)

typedef struct {
    size_t max_page_size;
    int paging_mode;
    void *top_level;
} pagemap_t;

uint64_t paging_mode_higher_half(int paging_mode);
int vmm_max_paging_mode(void);
pagemap_t new_pagemap(int paging_mode);
void map_page(
    pagemap_t pagemap, uint64_t virt_addr, uint64_t phys_addr, uint64_t flags, size_t page_size
);

#elif defined(__loongarch64)

static inline uint32_t read_cpucfg(uint32_t reg) {
    uint32_t val = 0;
    asm volatile("cpucfg %0, %1\n\t"
        :"=r"(val)
        :"r"(reg)
    );
    return val;
}

#define paging_mode_va_bits(mode) (((read_cpucfg(0x1) >> 12) & 0xFF) + 1)

static inline uint64_t paging_mode_higher_half(int paging_mode) {
    (void)paging_mode;
    return 0UL - (1UL << (paging_mode_va_bits(paging_mode) - 1));
}

// We use fake flags here because these don't properly map onto the
// LoongArch flags.
#define VMM_FLAG_WRITE   ((uint64_t)1 << 0)
#define VMM_FLAG_NOEXEC  ((uint64_t)1 << 1)
#define VMM_FLAG_FB      ((uint64_t)1 << 2)

#define VMM_MAX_LEVEL 3

#define PAGING_MODE_LOONGARCH64_4LVL 0

#define PAGING_MODE_MIN PAGING_MODE_LOONGARCH64_4LVL
#define PAGING_MODE_MAX PAGING_MODE_LOONGARCH64_4LVL

#define VMM_PAGE_SIZE_4KIB ((size_t)0)
#define VMM_PAGE_SIZE_2MIB ((size_t)1)
#define VMM_PAGE_SIZE_1GIB ((size_t)2)

typedef struct {
    void *pgd[2];
} pagemap_t;

pagemap_t new_pagemap(int paging_mode);
void map_page(
    pagemap_t pagemap, uint64_t virt_addr, uint64_t phys_addr, uint64_t flags, size_t page_size
);

#else
#error Unknown architecture
#endif

int vmm_max_paging_mode(void);
void map_pages(pagemap_t pagemap, uint64_t virt, uint64_t phys, uint64_t flags, uint64_t count);

#endif
