#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdnoreturn.h>
#include <config.h>
#include <lib/elf.h>
#include <lib/misc.h>
#include <lib/acpi.h>
#include <lib/config.h>
#include <lib/time.h>
#include <lib/pe.h>
#include <lib/print.h>
#include <lib/real.h>
#include <lib/libc.h>
#include <lib/gterm.h>
#include <lib/fdt.h>
#include <libfdt.h>
#include <lib/uri.h>
#include <lib/tpm.h>
#include <sys/smp.h>
#include <sys/cpu.h>
#include <sys/gdt.h>
#include <lib/fb.h>
#include <lib/term.h>
#include <flanterm_backends/fb.h>
#include <sys/pic.h>
#include <sys/cc.h>
#include <sys/lapic.h>
#include <sys/iommu.h>
#include <sys/idt.h>
#include <fs/file.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <pxe/tftp.h>
#include <drivers/vga_textmode.h>
#include <lib/rand.h>
#define LIMINE_NO_POINTERS
#include <protos/limine.h>
#include <limine.h>

#define EXECUTABLE_FORMAT_ELF 0
#define EXECUTABLE_FORMAT_PE 1

static int detect_kernel_format(uint8_t *kernel, size_t kernel_size) {
    if (elf_bits(kernel, kernel_size) != -1) {
        return EXECUTABLE_FORMAT_ELF;
    } else if (pe_bits(kernel, kernel_size) != -1) {
        return EXECUTABLE_FORMAT_PE;
    } else {
        panic(true, "limine: Unknown kernel executable format");
    }
}

#define SUPPORTED_BASE_REVISION 6

#define MAX_REQUESTS 128

#define MEMMAP_MAX 1024

// Bounds the entropy allocation; far past any cryptographic use anyway.
#define ENTROPY_MAX_VALUES 4096

static int paging_mode;

static uint64_t get_hhdm_span_top(int base_revision) {
    uint64_t ret = base_revision >= 3 ? 0 : 0x100000000;
    for (size_t i = 0; i < memmap_entries; i++) {
        if (((base_revision >= 1 && base_revision < 3) || base_revision >= 4) && (
            memmap[i].type == MEMMAP_RESERVED
         || memmap[i].type == MEMMAP_BAD_MEMORY)) {
            continue;
        }

        if (base_revision == 3 && (
            memmap[i].type != MEMMAP_USABLE
         && memmap[i].type != MEMMAP_BOOTLOADER_RECLAIMABLE
         && memmap[i].type != MEMMAP_KERNEL_AND_MODULES
         && memmap[i].type != MEMMAP_FRAMEBUFFER
         && memmap[i].type != MEMMAP_EFI_RECLAIMABLE)) {
            continue;
        }

        uint64_t base = memmap[i].base;
        uint64_t length = memmap[i].length;
        uint64_t top = CHECKED_ADD(base, length, continue);

        if (base_revision < 3 && base < 0x100000000) {
            base = 0x100000000;
        }

        if (base >= top) {
            continue;
        }

        uint64_t aligned_top = ALIGN_UP(top, 0x40000000, continue);

        if (aligned_top > ret) {
            ret = aligned_top;
        }
    }

    return ret;
}

#if defined(__i386__)
static pagemap_t build_identity_map(void) {
    pagemap_t pagemap = new_pagemap(paging_mode);

    map_pages(pagemap, 0, 0, VMM_FLAG_WRITE, 0x100000000);

    // The allocation can split an entry and appends one of its own:
    // allocate headroom, and read the count afterwards.
    struct memmap_entry *_memmap =
        ext_mem_alloc_counted(memmap_entries + 2, sizeof(struct memmap_entry));
    size_t _memmap_entries = memmap_entries;
    for (size_t i = 0; i < _memmap_entries; i++) {
        _memmap[i] = memmap[i];
    }

    for (size_t i = 0; i < _memmap_entries; i++) {
        if (_memmap[i].type != MEMMAP_USABLE
         && _memmap[i].type != MEMMAP_BOOTLOADER_RECLAIMABLE
         && _memmap[i].type != MEMMAP_KERNEL_AND_MODULES
         && _memmap[i].type != MEMMAP_FRAMEBUFFER
         && _memmap[i].type != MEMMAP_EFI_RECLAIMABLE) {
            continue;
        }

        uint64_t base   = _memmap[i].base;
        uint64_t length = _memmap[i].length;
        uint64_t top    = CHECKED_ADD(base, length, continue);

        if (base < 0x100000000) {
            base = 0x100000000;
        }

        if (base >= top) {
            continue;
        }

        uint64_t aligned_base   = ALIGN_DOWN(base, 0x1000);
        uint64_t aligned_top    = ALIGN_UP(top, 0x1000, continue);
        uint64_t aligned_length = aligned_top - aligned_base;

        map_pages(pagemap, aligned_base, aligned_base, VMM_FLAG_WRITE, aligned_length);
    }

    return pagemap;
}

void limine_memcpy_64_asm(int paging_mode, void *pagemap, uint64_t dst, uint64_t src, size_t count);

static void limine_ensure_identity_map(pagemap_t *out) {
    static bool identity_map_ready = false;
    static pagemap_t identity_map;

    if (!identity_map_ready) {
        identity_map = build_identity_map();
        identity_map_ready = true;
    }
    *out = identity_map;
}

static void limine_memcpy_to_64(uint64_t dst, void *src, size_t count) {
    pagemap_t identity_map;
    limine_ensure_identity_map(&identity_map);
    limine_memcpy_64_asm(paging_mode, identity_map.top_level, dst, (uint64_t)(uintptr_t)src, count);
}

static void limine_memcpy_from_64(void *dst, uint64_t src, size_t count) {
    pagemap_t identity_map;
    limine_ensure_identity_map(&identity_map);
    limine_memcpy_64_asm(paging_mode, identity_map.top_level, (uint64_t)(uintptr_t)dst, src, count);
}
#endif

static void map_memory(pagemap_t pagemap, uint64_t virt, uint64_t phys, uint64_t length) {
#if defined(UEFI) && defined(__x86_64__)
    uint64_t top = phys + length;

    while (phys < top) {
        uint64_t run_top = top;
        uint64_t flags = VMM_FLAG_WRITE | cc_memory_bit(phys, &run_top);
        map_pages(pagemap, virt, phys, flags, run_top - phys);
        virt += run_top - phys;
        phys = run_top;
    }
#else
    map_pages(pagemap, virt, phys, VMM_FLAG_WRITE, length);
#endif
}

#if defined(__aarch64__)
#define PAR_PA_MASK ((uint64_t)0x000ffffffffff000)

static uint64_t translate_framebuffer(uint64_t address) {
    int el = current_el();
    uint64_t par;

    if (el == 1) {
        asm volatile (
            "at s1e1w, %[address]\n\t"
            "isb\n\t"
            "mrs %[par], par_el1"
            : [par] "=r"(par)
            : [address] "r"(address)
            : "memory"
        );
    } else if (el == 2) {
        asm volatile (
            "at s1e2w, %[address]\n\t"
            "isb\n\t"
            "mrs %[par], par_el1"
            : [par] "=r"(par)
            : [address] "r"(address)
            : "memory"
        );
    } else {
        panic(false, "Unexpected EL in limine_load");
    }

    if ((par & 1) != 0) {
        panic(false, "Address translation for framebuffer failed");
    }
    return par;
}
#endif

static pagemap_t build_pagemap(int base_revision,
                               bool nx, struct mem_range *ranges, size_t ranges_count,
                               uint64_t physical_base, uint64_t virtual_base,
                               uint64_t direct_map_offset) {
    pagemap_t pagemap = new_pagemap(paging_mode);

    if (ranges_count == 0) {
        panic(true, "limine: ranges_count == 0");
    }

    for (size_t i = 0; i < ranges_count; i++) {
        uint64_t virt = ranges[i].base;
        uint64_t phys;

        if (virt & ((uint64_t)1 << 63)) {
            phys = physical_base + (virt - virtual_base);
        } else {
            panic(false, "limine: Virtual address of a PHDR in lower half");
        }

        uint64_t pf =
            (ranges[i].permissions & MEM_RANGE_X ? 0 : (nx ? VMM_FLAG_NOEXEC : 0)) |
            (ranges[i].permissions & MEM_RANGE_W ? VMM_FLAG_WRITE : 0);

#if defined(UEFI) && defined(__x86_64__)
        pf |= cc_private_bit();
#endif

        map_pages(pagemap, virt, phys, pf, ranges[i].length);
    }

    // Map 0x1000->4GiB range to identity if base revision == 0
    if (base_revision == 0) {
        map_memory(pagemap, 0x1000, 0x1000, 0x100000000 - 0x1000);
    }

    // Map 0->4GiB range to HHDM if base revision < 3
    if (base_revision < 3) {
        map_memory(pagemap, direct_map_offset, 0, 0x100000000);
    }

    // The allocation can split an entry and appends one of its own:
    // allocate headroom, and read the count afterwards.
    struct memmap_entry *_memmap =
        ext_mem_alloc_counted(memmap_entries + 2, sizeof(struct memmap_entry));
    size_t _memmap_entries = memmap_entries;
    for (size_t i = 0; i < _memmap_entries; i++)
        _memmap[i] = memmap[i];

    // Map all free memory regions to the higher half direct map offset.
    // Coalesce contiguous entries into single map_pages calls to maximise
    // the use of large pages (2MiB/1GiB).
    uint64_t pending_base = 0, pending_top = 0;

    for (size_t i = 0; i < _memmap_entries; i++) {
        uint64_t aligned_base = 0, aligned_top = 0;

        if (((base_revision >= 1 && base_revision < 3) || base_revision >= 4) && (
            _memmap[i].type == MEMMAP_RESERVED
         || _memmap[i].type == MEMMAP_BAD_MEMORY)) {
            goto flush;
        }

        if (base_revision == 3 && (
            _memmap[i].type != MEMMAP_USABLE
         && _memmap[i].type != MEMMAP_BOOTLOADER_RECLAIMABLE
         && _memmap[i].type != MEMMAP_KERNEL_AND_MODULES
         && _memmap[i].type != MEMMAP_FRAMEBUFFER
         && _memmap[i].type != MEMMAP_EFI_RECLAIMABLE)) {
            goto flush;
        }

        uint64_t base   = _memmap[i].base;
        uint64_t length = _memmap[i].length;
        uint64_t top    = CHECKED_ADD(base, length, goto flush);

        if (base_revision < 3 && base < 0x100000000) {
            base = 0x100000000;
        }

        if (base >= top) {
            goto flush;
        }

        aligned_base = ALIGN_DOWN(base, 0x1000);
        aligned_top  = ALIGN_UP(top, 0x1000, continue);

        if (aligned_base == pending_top && pending_top != 0) {
            pending_top = aligned_top;
            continue;
        }

flush:
        if (pending_top > pending_base) {
            uint64_t len = pending_top - pending_base;
            if (base_revision == 0) {
                map_memory(pagemap, pending_base, pending_base, len);
            }
            map_memory(pagemap, direct_map_offset + pending_base, pending_base, len);
        }
        pending_base = aligned_base;
        pending_top = aligned_top;
    }

    if (pending_top > pending_base) {
        uint64_t len = pending_top - pending_base;
        if (base_revision == 0) {
            map_memory(pagemap, pending_base, pending_base, len);
        }
        map_memory(pagemap, direct_map_offset + pending_base, pending_base, len);
    }

    // Map the framebuffer with appropriate permissions
    for (size_t i = 0; i < _memmap_entries; i++) {
        if (_memmap[i].type != MEMMAP_FRAMEBUFFER) {
            continue;
        }

        uint64_t flags = VMM_FLAG_WRITE | VMM_FLAG_FB;

        uint64_t base   = _memmap[i].base;
        uint64_t length = _memmap[i].length;
        uint64_t top    = CHECKED_ADD(base, length, continue);

        uint64_t aligned_base   = ALIGN_DOWN(base, 0x1000);
        uint64_t aligned_top    = ALIGN_UP(top, 0x1000, continue);
        uint64_t aligned_length = aligned_top - aligned_base;

        uint64_t phys = aligned_base;
#if defined(UEFI) && defined(__x86_64__)
        phys |= cc_framebuffer_bit(aligned_base);
#elif defined(__aarch64__)
        // In a Realm, shared memory has the top address bit set (Arm RMM
        // DEN0137 2.0-rel0, A5.2.1), as the firmware's page tables have it.
        phys = translate_framebuffer(aligned_base) & PAR_PA_MASK;
#endif

        if (base_revision == 0) {
            map_pages(pagemap, aligned_base, phys, flags, aligned_length);
        }
        map_pages(pagemap, direct_map_offset + aligned_base, phys, flags, aligned_length);
    }

    // XXX we do this as a quick and dirty way to switch to the higher half
#if defined(__x86_64__) || defined(__i386__)
    if (base_revision >= 1) {
        map_memory(pagemap, 0, 0, 0x100000000);
    }
#endif

    return pagemap;
}

#if defined(__x86_64__) || defined(__i386__)
extern symbol limine_spinup_32;
#elif defined(__aarch64__)

#define LIMINE_SCTLR ((1 << 29) /* Res1 */                \
                    | (1 << 28) /* Res1 */                \
                    | (1 << 23) /* Res1 */                \
                    | (1 << 22) /* Res1 */                \
                    | (1 << 20) /* Res1 */                \
                    | (1 << 12) /* I-Cache */             \
                    | (1 << 11) /* Res1 */                \
                    | (1 << 8)  /* Res1 */                \
                    | (1 << 7)  /* Res1 */                \
                    | (1 << 4)  /* SP0 Alignment check */ \
                    | (1 << 3)  /* SP Alignment check */  \
                    | (1 << 2)  /* D-Cache */             \
                    | (1 << 0)) /* MMU */                 \

#define LIMINE_MAIR(fb) ( ((uint64_t)0b11111111 << 0) /* Normal WB RW-allocate non-transient */ \
                        | ((uint64_t)(fb) << 8) )     /* Framebuffer type */

#define LIMINE_TCR(tsz, pa, ds)                                                               \
                            ( ((uint64_t)(ds) << 59)         /* 52-bit addressing (DS) */     \
                            | ((uint64_t)(pa) << 32)         /* Intermediate address size */  \
                            | ((uint64_t)2 << 30)            /* TTBR1 4K granule */           \
                            | ((uint64_t)3 << 28)            /* TTBR1 Inner shareable */      \
                            | ((uint64_t)1 << 26)            /* TTBR1 Outer WB RW-Allocate */ \
                            | ((uint64_t)1 << 24)            /* TTBR1 Inner WB RW-Allocate */ \
                            | ((uint64_t)(tsz) << 16)        /* Address bits in TTBR1 */      \
                                                             /* TTBR0 4K granule */           \
                            | ((uint64_t)3 << 12)            /* TTBR0 Inner shareable */      \
                            | ((uint64_t)1 << 10)            /* TTBR0 Outer WB RW-Allocate */ \
                            | ((uint64_t)1 << 8)             /* TTBR0 Inner WB RW-Allocate */ \
                            | ((uint64_t)(tsz) << 0))        /* Address bits in TTBR0 */

// Armv8.1 makes FEAT_VHE mandatory wherever EL2 is implemented, so EL2 without
// it means Armv8.0, whose EL2 controls over EL1 are the fixed set
// INIT_EL2_FOR_EL1 covers. Confirm rather than infer: for every extension
// below, the values written on the way down are wrong, not just incomplete.
static bool can_drop_to_el1(void) {
    uint64_t reg;

#define ID_FIELD(v, shift) (((v) >> (shift)) & 0xf)

    // FEAT_RASv1p1 (HCR_EL2.FIEN), FEAT_SVE (CPTR_EL2.TZ), FEAT_MPAM
    // (MPAM2_EL2), FEAT_AMUv1 (counter enables).
    asm volatile ("mrs %0, id_aa64pfr0_el1" : "=r"(reg));
    if (ID_FIELD(reg, 28) >= 2 || ID_FIELD(reg, 32) != 0
     || ID_FIELD(reg, 40) != 0 || ID_FIELD(reg, 44) != 0) {
        return false;
    }

    // FEAT_MTE2 (HCR_EL2.ATA), FEAT_MPAM (MPAM2_EL2), FEAT_SME (CPTR_EL2.TSM),
    // FEAT_GCS (HCRX_EL2.GCSEn).
    asm volatile ("mrs %0, id_aa64pfr1_el1" : "=r"(reg));
    if (ID_FIELD(reg, 8) >= 2 || ID_FIELD(reg, 16) != 0
     || ID_FIELD(reg, 24) != 0 || ID_FIELD(reg, 44) != 0) {
        return false;
    }

    // FEAT_PAuth (HCR_EL2.{APK, API}), FEAT_LS64 (HCRX_EL2 enables).
    asm volatile ("mrs %0, id_aa64isar1_el1" : "=r"(reg));
    if (ID_FIELD(reg, 4) != 0 || ID_FIELD(reg, 8) != 0
     || ID_FIELD(reg, 24) != 0 || ID_FIELD(reg, 28) != 0
     || ID_FIELD(reg, 60) != 0) {
        return false;
    }

    // FEAT_FGT (the HFG and HDFG fine grained trap registers).
    asm volatile ("mrs %0, id_aa64mmfr0_el1" : "=r"(reg));
    if (ID_FIELD(reg, 56) != 0) {
        return false;
    }

    // FEAT_HCX (HCRX_EL2, several of whose enables trap when clear).
    asm volatile ("mrs %0, id_aa64mmfr1_el1" : "=r"(reg));
    if (ID_FIELD(reg, 40) != 0) {
        return false;
    }

    // FEAT_SPE (MDCR_EL2.E2PB), FEAT_TRF (MDCR_EL2.TTRF), FEAT_TRBE
    // (MDCR_EL2.E2TB), FEAT_BRBE (BRBCR_EL2).
    asm volatile ("mrs %0, id_aa64dfr0_el1" : "=r"(reg));
    if (ID_FIELD(reg, 32) != 0 || ID_FIELD(reg, 40) != 0
     || ID_FIELD(reg, 44) != 0 || ID_FIELD(reg, 52) != 0) {
        return false;
    }

#undef ID_FIELD

    return true;
}

#elif defined(__riscv)
#elif defined(__loongarch64)
#else
#error Unknown architecture
#endif

static uint64_t physical_base, virtual_base, slide, direct_map_offset;
static size_t requests_count;
static void **requests;
static uint64_t requests_top;

static void set_paging_mode(bool randomise_hhdm_base) {
    direct_map_offset = paging_mode_higher_half(paging_mode);
    if (randomise_hhdm_base) {
        // A quarter of the higher half of wiggle room for KASLR, align to 1GiB steps.
        uint64_t mask = ((uint64_t)1 << (paging_mode_va_bits(paging_mode) - 3)) - 1;
        direct_map_offset += (safe_rand64() & ~((uint64_t)0x40000000 - 1)) & mask;
    }
}

static uint64_t reported_addr(void *addr) {
    return (uint64_t)(uintptr_t)addr + direct_map_offset;
}

#if defined(__i386__)
static uint64_t reported_addr_64(uint64_t addr) {
    return addr + direct_map_offset;
}
#endif

// The executable has not run, so every pointer it hands us names initialised
// data inside its own image. Bound them there in 64 bits: the sum wraps at
// pointer width on the 32-bit ports.
static void *get_image_ptr(uint64_t addr, uint64_t size, uint64_t align) {
    uint64_t image_size = requests_top - physical_base;
    uint64_t off;

    if (addr & ((uint64_t)1 << 63)) {
        if (addr < virtual_base) {
            return NULL;
        }
        off = addr - virtual_base;
    } else {
        if (addr < physical_base) {
            return NULL;
        }
        off = addr - physical_base;
    }

    if (off > image_size || size > image_size - off) {
        return NULL;
    }

    if ((physical_base + off) % align != 0) {
        return NULL;
    }

    return (void *)(uintptr_t)(physical_base + off);
}

// A string has to end inside the image as well as begin there.
static char *get_image_str(uint64_t addr) {
    char *ret = get_image_ptr(addr, 1, 1);
    if (ret == NULL) {
        return NULL;
    }

    uint64_t left = requests_top - (uint64_t)(uintptr_t)ret;
    if (strnlen(ret, left) == left) {
        return NULL;
    }

    return ret;
}

static struct limine_file get_file(struct file_handle *file, char *cmdline) {
    struct limine_file ret = {0};

    if (file->pxe) {
        ret.media_type = LIMINE_MEDIA_TYPE_TFTP;

        memcpy(ret.tftp_ipv4, file->pxe_ip, 4);
        ret.tftp_port = file->pxe_port;
    } else {
        struct volume *vol = file->vol;

        if (vol->is_optical) {
            ret.media_type = LIMINE_MEDIA_TYPE_OPTICAL;
        }

        ret.partition_index = vol->partition;

        ret.mbr_disk_id = mbr_get_id(vol->backing_dev ?: vol);

        if (vol->part_guid_valid) {
            memcpy(&ret.gpt_part_uuid, &vol->part_guid, sizeof(struct limine_uuid));
        }

        struct guid gpt_disk_uuid;
        if (gpt_get_guid(&gpt_disk_uuid, vol->backing_dev ?: vol) == true) {
            memcpy(&ret.gpt_disk_uuid, &gpt_disk_uuid, sizeof(struct limine_uuid));
        }
    }

    char *path = ext_mem_alloc(file->path_len);
    memcpy(path, file->path, file->path_len);

    ret.path = reported_addr(path);

#if defined(__i386__)
    if (file->is_high_mem) {
        ret.address = reported_addr_64(file->load_addr_64);
    } else {
        ret.address = reported_addr(file->fd);
    }
#else
    ret.address = reported_addr(file->fd);
#endif

    ret.size = file->size;

    ret.string = reported_addr(cmdline);

    return ret;
}

static void *_get_request(uint64_t id[4], size_t size) {
    for (size_t i = 0; i < requests_count; i++) {
        uint64_t *p = requests[i];

        if (p[2] != id[2]) {
            continue;
        }
        if (p[3] != id[3]) {
            continue;
        }

        // The scan only proves the 32-byte ID is inside the image. Anything
        // past it, revision and response included, has to be checked here.
        // Widen before adding: at pointer width the sum wraps on 32-bit ports.
        if ((uint64_t)(uintptr_t)p + size > requests_top) {
            continue;
        }

        return p;
    }

    return NULL;
}

// Pass the variable the result is assigned to; its type gives the size that
// has to fit in the image.
#define get_request(VAR, REQ) _get_request((uint64_t[4])REQ, sizeof(*(VAR)))

// A request that gained fields in a later revision is only required to carry
// the prefix every revision has, so name the first field a later one added.
#define get_request_rev0(VAR, REQ, REV1_MEMBER) \
    _get_request((uint64_t[4])REQ, offsetof(typeof(*(VAR)), REV1_MEMBER))

// Whether the fields get_request_rev0() left outside the bound are there.
#define request_has_rev1(VAR) \
    ((VAR)->revision >= 1 \
     && (uint64_t)(uintptr_t)(VAR) + sizeof(*(VAR)) <= requests_top)

// For presence tests, where nothing past the ID is read.
#define have_request(REQ) (_get_request((uint64_t[4])REQ, sizeof(uint64_t[4])) != NULL)

#define FEAT_START do {
#define FEAT_END } while (0);

noreturn void limine_load(char *config, char *cmdline) {
#if defined(UEFI) && (defined(__x86_64__) || defined(__aarch64__))
    const char *guest = cc_guest_name();
    if (guest != NULL) {
        panic(true, "limine: Not supported in confidential computing guests (%s)", guest);
    }
#endif

#if defined(UEFI)
    if (cmdline != NULL) {
        tpm_measure(TPM_PCR_BOOT_AUTH, TPM_EV_IPL,
                    cmdline, strlen(cmdline), "cmdline: ", cmdline);
    }
#endif

#if defined(__x86_64__) || defined(__i386__)
    uint32_t eax, ebx, ecx, edx;
#endif

#if defined(__aarch64__)
    // The executable is entered at EL2 only with VHE, where the *_EL1 state the
    // protocol describes redirects to the EL2 bank.
    bool want_el2 = false;
    bool drop_to_el1 = false;

    if (current_el() == 2) {
        uint64_t mmfr1;
        asm volatile ("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
        if ((mmfr1 >> 8) & 0xF) {
            want_el2 = true;
        } else if (can_drop_to_el1()) {
            drop_to_el1 = true;
        } else {
            panic(true, "limine: Booting at EL2 without VHE is only supported on Armv8.0 processors");
        }
    }
#endif

    // Nothing goes where the device tree reserves memory. The tree also serves
    // init_smp(), which could no longer open a file once boot services are
    // gone. One that cannot be read is no reason to stop a boot that does not
    // ask for it.
    void *device_tree = get_device_tree_blob(config, 0, false, false);
    if (device_tree != NULL) {
        fdt_reserve_memory(device_tree);
        // The caller's copy may be in memory that is reserved now.
        if (cmdline != NULL) {
            cmdline = strdup(cmdline);
        }
    }

    char *kernel_path = config_get_value(config, 0, "PATH");
    if (kernel_path == NULL) {
        panic(true, "limine: Executable path not specified");
    }

    if (!terse) {
        print("limine: Loading executable `%#`...\n", kernel_path);
    }

    struct file_handle *kernel_file;
#if defined(__i386__)
    kernel_file = uri_open(kernel_path, MEMMAP_KERNEL_AND_MODULES, false, NULL, NULL);
#else
    kernel_file = uri_open(kernel_path, MEMMAP_KERNEL_AND_MODULES, false);
#endif
    if (kernel_file == NULL) {
        panic(true, "limine: Failed to open executable with path `%#`. Is the path correct?", kernel_path);
    }

    char *k_path_copy = ext_mem_alloc(strlen(kernel_path) + 1);
    strcpy(k_path_copy, kernel_path);
    char *k_resource = NULL, *k_root = NULL, *k_path = NULL, *k_hash = NULL;
    uri_resolve(k_path_copy, &k_resource, &k_root, &k_path, &k_hash);
    // Strip the gzip `$` marker so reuse for module paths doesn't double-prefix.
    if (k_resource[0] == '$') {
        k_resource++;
    }
    // Copy k_resource and k_root since uri_resolve returns pointers to a static
    // buffer that gets overwritten by subsequent uri_open/uri_resolve calls
    k_resource = strdup(k_resource);
    k_root = strdup(k_root);
    char *k_path_ = ext_mem_alloc(strlen(k_path) + 2);
    k_path_[0] = '/';
    strcpy(k_path_ + 1, k_path);
    k_path = k_path_;
    for (size_t i = strlen(k_path) - 1; ; i--) {
        if (k_path[i] == '/' || i == 1) {
            k_path[i] = 0;
            break;
        }
        k_path[i] = 0;
    }

    uint8_t *kernel = kernel_file->fd;

#if defined(UEFI)
    tpm_measure_path(TPM_PCR_BOOT_AUTH, TPM_EV_IPL, "path: ", kernel_path);
    tpm_measure(TPM_PCR_LOADED_IMAGES, TPM_EV_IPL,
                kernel, kernel_file->size, "path: ", kernel_path);
#endif

    char *kaslr_s = config_get_value(config, 0, "KASLR");
    bool kaslr = false;
    if (kaslr_s != NULL && strcmp(kaslr_s, "yes") == 0) {
        kaslr = true;
    }

    // ELF loading
    uint64_t entry_point = 0;
    struct mem_range *ranges;
    uint64_t ranges_count;

    uint64_t image_size_before_bss;
    bool is_reloc;

    int kernel_format = detect_kernel_format(kernel, kernel_file->size);
    switch (kernel_format) {
        case EXECUTABLE_FORMAT_ELF:
            if (!elf64_load(kernel, kernel_file->size, &entry_point, &slide,
                            MEMMAP_KERNEL_AND_MODULES, kaslr,
                            &ranges, &ranges_count,
                            &physical_base, &virtual_base, NULL,
                            &image_size_before_bss,
                            &is_reloc)) {
                panic(true, "limine: ELF64 load failure");
            }
            break;
        case EXECUTABLE_FORMAT_PE:
            if (!pe64_load(kernel, kernel_file->size, &entry_point, &slide,
                            MEMMAP_KERNEL_AND_MODULES, kaslr,
                            &ranges, &ranges_count,
                            &physical_base, &virtual_base, NULL,
                            &image_size_before_bss,
                            &is_reloc)) {
                panic(true, "limine: PE64 load failure");
            }
            break;
    }

    kaslr = kaslr && is_reloc;

    uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;
    uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

    // Determine base revision
    uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(0);
    int base_revision = 0;
    bool base_revision_found = false;
    uint64_t *base_rev_p1_ptr = NULL;
    uint64_t *base_rev_p2_ptr = NULL;
    // Each test bounds itself; stop where the smallest cannot match.
    for (size_t i = 0; i + sizeof(limine_requests_end_marker) <= image_size_before_bss; i += 8) {
        uint64_t *p = (void *)(uintptr_t)physical_base + i;

        // Check if start marker hit
        if (i + sizeof(limine_requests_start_marker) <= image_size_before_bss
         && p[0] == limine_requests_start_marker[0] && p[1] == limine_requests_start_marker[1]
         && p[2] == limine_requests_start_marker[2] && p[3] == limine_requests_start_marker[3]) {
            base_revision = 0;
            base_revision_found = false;
            base_rev_p1_ptr = NULL;
            base_rev_p2_ptr = NULL;
            continue;
        }

        // Check if end marker hit
        if (i + sizeof(limine_requests_end_marker) <= image_size_before_bss
         && p[0] == limine_requests_end_marker[0] && p[1] == limine_requests_end_marker[1]) {
            break;
        }

        if (i + sizeof(limine_base_revision) <= image_size_before_bss
         && p[0] == limine_base_revision[0] && p[1] == limine_base_revision[1]) {
            if (base_revision_found) {
                panic(true, "limine: Duplicated base revision tag");
            }
            base_revision_found = true;
            base_revision = p[2];
            if (p[2] <= SUPPORTED_BASE_REVISION) {
                // Set to 0 to mean "supported"
                base_rev_p2_ptr = &p[2];
            } else {
                base_revision = SUPPORTED_BASE_REVISION;
            }
            base_rev_p1_ptr = &p[1];
        }
    }
    if (base_rev_p1_ptr != NULL) {
        *base_rev_p1_ptr = base_revision;
    }
    if (base_rev_p2_ptr != NULL) {
        *base_rev_p2_ptr = 0;
    }

#if defined(__aarch64__)
    if (base_revision < 6) {
        panic(true, "limine: Base revision %u is no longer supported for aarch64 (minimum: 6)", base_revision);
    }
#endif

    // Load requests
    requests_top = physical_base + image_size_before_bss;
    uint64_t *limine_reqs = NULL;
    requests = ext_mem_alloc_counted(MAX_REQUESTS, sizeof(void *));
    requests_count = 0;
    if (base_revision == 0 && kernel_format == EXECUTABLE_FORMAT_ELF && elf64_load_section(kernel, kernel_file->size, &limine_reqs, ".limine_reqs", 0, slide)) {
        for (size_t i = 0; ; i++) {
            if (i >= MAX_REQUESTS) {
                panic(true, "limine: Maximum requests exceeded");
            }
            if (limine_reqs[i] == 0) {
                break;
            }
            // _get_request compares the whole ID before its own bound applies.
            uint64_t reqs_off = limine_reqs[i] - virtual_base;
            if (limine_reqs[i] < virtual_base
             || reqs_off >= image_size_before_bss
             || image_size_before_bss - reqs_off < sizeof(uint64_t[4])) {
                panic(true, "limine: .limine_reqs entry outside kernel image");
            }

            // _get_request() reads the ID through this pointer as 64-bit
            // loads, which riscv64 and loongarch64 are permitted to trap on.
            if (reqs_off % sizeof(uint64_t) != 0) {
                panic(true, "limine: .limine_reqs entry is not 8-byte aligned");
            }

            requests[i] = (void *)(uintptr_t)(reqs_off + physical_base);
            requests_count++;
        }
    } else {
        uint64_t common_magic[2] = { LIMINE_COMMON_MAGIC };
        // Each test bounds itself; stop where the smallest cannot match.
        for (size_t i = 0; i + sizeof(limine_requests_end_marker) <= image_size_before_bss; i += 8) {
            uint64_t *p = (void *)(uintptr_t)physical_base + i;

            // Check if start marker hit
            if (i + sizeof(limine_requests_start_marker) <= image_size_before_bss
             && p[0] == limine_requests_start_marker[0] && p[1] == limine_requests_start_marker[1]
             && p[2] == limine_requests_start_marker[2] && p[3] == limine_requests_start_marker[3]) {
                requests_count = 0;
                continue;
            }

            // Check if end marker hit
            if (i + sizeof(limine_requests_end_marker) <= image_size_before_bss
             && p[0] == limine_requests_end_marker[0] && p[1] == limine_requests_end_marker[1]) {
                break;
            }

            if (i + sizeof(uint64_t[4]) > image_size_before_bss) {
                continue;
            }
            if (p[0] != common_magic[0]) {
                continue;
            }
            if (p[1] != common_magic[1]) {
                continue;
            }

            if (requests_count == MAX_REQUESTS) {
                panic(true, "limine: Maximum requests exceeded");
            }

            // Check for a conflict
            if (_get_request(p, sizeof(uint64_t[4])) != NULL) {
                panic(true, "limine: Conflict detected for request ID %X %X", p[2], p[3]);
            }

            requests[requests_count++] = p;
        }
    }

#if defined(__x86_64__) || defined(__i386__)
    // Check if 64 bit CPU
    if (!cpuid(0x80000001, 0, &eax, &ebx, &ecx, &edx) || !(edx & (1 << 29))) {
        panic(true, "limine: This CPU does not support 64-bit mode.");
    }
#endif

    uint64_t hhdm_span_top = get_hhdm_span_top(base_revision);

#if defined(__x86_64__) || defined(__i386__)
    uint64_t maxphyaddr;
    if (!cpuid(0x80000008, 0, &eax, &ebx, &ecx, &edx)) {
        maxphyaddr = 36;
    } else {
        maxphyaddr = eax & 0xff;
    }

    if (maxphyaddr > 64) {
        panic(true, "limine: MAXPHYADDR > 64");
    }
    if (maxphyaddr < 64 && hhdm_span_top > (uint64_t)1 << maxphyaddr) {
        panic(true, "limine: Top of HHDM exceeds maximum allowable MAXPHYADDR value");
    }
#endif

    printv("limine: Physical base:   %X\n", physical_base);
    printv("limine: Virtual base:    %X\n", virtual_base);
    printv("limine: Slide:           %X\n", slide);
    printv("limine: ELF entry point: %X\n", entry_point);
    printv("limine: Base revision:   %u\n", base_revision);
    printv("limine: Requests count:  %U\n", (uint64_t)requests_count);
    printv("limine: Top of HHDM:     %X\n", hhdm_span_top);

    // Paging Mode
    int max_supported_paging_mode, min_supported_paging_mode;

#if defined(__x86_64__) || defined(__i386__)
    max_supported_paging_mode = PAGING_MODE_X86_64_4LVL;
    if (cpuid(0x00000007, 0, &eax, &ebx, &ecx, &edx) && (ecx & (1 << 16))) {
        printv("limine: CPU has 5-level paging support\n");
        max_supported_paging_mode = PAGING_MODE_X86_64_5LVL;
    }
    min_supported_paging_mode = PAGING_MODE_X86_64_4LVL;
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        min_supported_paging_mode = PAGING_MODE_X86_64_5LVL;
        if (min_supported_paging_mode > max_supported_paging_mode) {
            goto hhdm_fail;
        }
    }
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        goto hhdm_fail;
    }
#elif defined(__aarch64__)
    max_supported_paging_mode = vmm_max_paging_mode();
    min_supported_paging_mode = PAGING_MODE_AARCH64_4LVL;
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        min_supported_paging_mode = PAGING_MODE_AARCH64_5LVL;
        if (min_supported_paging_mode > max_supported_paging_mode) {
            goto hhdm_fail;
        }
    }
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        goto hhdm_fail;
    }
#elif defined(__riscv)
    max_supported_paging_mode = vmm_max_paging_mode();
    min_supported_paging_mode = PAGING_MODE_RISCV_SV39;
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        min_supported_paging_mode = PAGING_MODE_RISCV_SV48;
        if (min_supported_paging_mode > max_supported_paging_mode) {
            goto hhdm_fail;
        }
    }
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        min_supported_paging_mode = PAGING_MODE_RISCV_SV57;
        if (min_supported_paging_mode > max_supported_paging_mode) {
            goto hhdm_fail;
        }
    }
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        goto hhdm_fail;
    }
#elif defined(__loongarch64)
    max_supported_paging_mode = PAGING_MODE_LOONGARCH64_4LVL;
    min_supported_paging_mode = PAGING_MODE_LOONGARCH64_4LVL;
    if (hhdm_span_top >= (uint64_t)1 << (paging_mode_va_bits(min_supported_paging_mode) - 2)) {
        goto hhdm_fail;
    }
#else
#error Unknown architecture
#endif

    if (0) {
hhdm_fail:
        panic(true, "limine: Unable to allocate higher half direct map (too much memory?)");
    }

    char *user_paging_mode_s = config_get_value(config, 0, "PAGING_MODE");

    int user_max_paging_mode = PAGING_MODE_MAX;

    char *user_max_paging_mode_s;
    if (user_paging_mode_s != NULL) {
        user_max_paging_mode_s = user_paging_mode_s;
    } else {
        user_max_paging_mode_s = config_get_value(config, 0, "MAX_PAGING_MODE");
    }
    if (user_max_paging_mode_s != NULL) {
#if defined(__x86_64__) || defined(__i386__)
        if (strcasecmp(user_max_paging_mode_s, "4level") == 0) {
            user_max_paging_mode = PAGING_MODE_X86_64_4LVL;
        } else if (strcasecmp(user_max_paging_mode_s, "5level") == 0) {
            user_max_paging_mode = PAGING_MODE_X86_64_5LVL;
        }
#elif defined(__aarch64__)
        if (strcasecmp(user_max_paging_mode_s, "4level") == 0) {
            user_max_paging_mode = PAGING_MODE_AARCH64_4LVL;
        } else if (strcasecmp(user_max_paging_mode_s, "5level") == 0) {
            user_max_paging_mode = PAGING_MODE_AARCH64_5LVL;
        }
#elif defined(__riscv)
        if (strcasecmp(user_max_paging_mode_s, "sv39") == 0) {
            user_max_paging_mode = PAGING_MODE_RISCV_SV39;
        } else if (strcasecmp(user_max_paging_mode_s, "sv48") == 0) {
            user_max_paging_mode = PAGING_MODE_RISCV_SV48;
        } else if (strcasecmp(user_max_paging_mode_s, "sv57") == 0) {
            user_max_paging_mode = PAGING_MODE_RISCV_SV57;
        }
#elif defined(__loongarch64)
        if (strcasecmp(user_max_paging_mode_s, "4level") == 0) {
            user_max_paging_mode = PAGING_MODE_LOONGARCH64_4LVL;
        }
#endif
        else {
            panic(true, "limine: Invalid MAX_PAGING_MODE: `%s`", user_max_paging_mode_s);
        }
    }

    int user_min_paging_mode = PAGING_MODE_MIN;

    char *user_min_paging_mode_s;
    if (user_paging_mode_s != NULL) {
        user_min_paging_mode_s = user_paging_mode_s;
    } else {
        user_min_paging_mode_s = config_get_value(config, 0, "MIN_PAGING_MODE");
    }
    if (user_min_paging_mode_s != NULL) {
#if defined(__x86_64__) || defined(__i386__)
        if (strcasecmp(user_min_paging_mode_s, "4level") == 0) {
            user_min_paging_mode = PAGING_MODE_X86_64_4LVL;
        } else if (strcasecmp(user_min_paging_mode_s, "5level") == 0) {
            user_min_paging_mode = PAGING_MODE_X86_64_5LVL;
        }
#elif defined(__aarch64__)
        if (strcasecmp(user_min_paging_mode_s, "4level") == 0) {
            user_min_paging_mode = PAGING_MODE_AARCH64_4LVL;
        } else if (strcasecmp(user_min_paging_mode_s, "5level") == 0) {
            user_min_paging_mode = PAGING_MODE_AARCH64_5LVL;
        }
#elif defined(__riscv)
        if (strcasecmp(user_min_paging_mode_s, "sv39") == 0) {
            user_min_paging_mode = PAGING_MODE_RISCV_SV39;
        } else if (strcasecmp(user_min_paging_mode_s, "sv48") == 0) {
            user_min_paging_mode = PAGING_MODE_RISCV_SV48;
        } else if (strcasecmp(user_min_paging_mode_s, "sv57") == 0) {
            user_min_paging_mode = PAGING_MODE_RISCV_SV57;
        }
#elif defined(__loongarch64)
        if (strcasecmp(user_min_paging_mode_s, "4level") == 0) {
            user_min_paging_mode = PAGING_MODE_LOONGARCH64_4LVL;
        }
#endif
        else {
            panic(true, "limine: Invalid MIN_PAGING_MODE: `%s`", user_min_paging_mode_s);
        }
    }

    if (user_max_paging_mode < user_min_paging_mode) {
        panic(true, "limine: MAX_PAGING_MODE is lower than MIN_PAGING_MODE");
    }

    if (user_max_paging_mode < max_supported_paging_mode) {
        if (user_max_paging_mode < min_supported_paging_mode) {
            panic(true, "limine: User set MAX_PAGING_MODE less than minimum supported paging mode");
        }
        max_supported_paging_mode = user_max_paging_mode;
    }
    if (user_min_paging_mode > min_supported_paging_mode) {
        if (user_min_paging_mode > max_supported_paging_mode) {
            panic(true, "limine: User set MIN_PAGING_MODE greater than maximum supported paging mode");
        }
        min_supported_paging_mode = user_min_paging_mode;
    }

#if defined(__x86_64__) || defined(__i386__)
    paging_mode = PAGING_MODE_X86_64_4LVL;
#elif defined(__riscv)
    paging_mode = max_supported_paging_mode >= PAGING_MODE_RISCV_SV48 ? PAGING_MODE_RISCV_SV48 : PAGING_MODE_RISCV_SV39;
#elif defined(__aarch64__)
    paging_mode = PAGING_MODE_AARCH64_4LVL;
#elif defined(__loongarch64)
    paging_mode = PAGING_MODE_LOONGARCH64_4LVL;
#endif

#if defined(__riscv)
#define paging_mode_limine_to_vmm(x) (PAGING_MODE_RISCV_SV39 + (x))
#define paging_mode_vmm_to_limine(x) ((x) - PAGING_MODE_RISCV_SV39)
#else
#define paging_mode_limine_to_vmm(x) (x)
#define paging_mode_vmm_to_limine(x) (x)
#endif

    bool paging_mode_set = false;

    // This has to be resolved outside the block below: an executable with no
    // paging mode request breaks out of it, and the fallback still needs it.
    char *randomise_hhdm_base_s = config_get_value(config, 0, "RANDOMISE_HHDM_BASE");
    if (randomise_hhdm_base_s == NULL) {
        randomise_hhdm_base_s = config_get_value(config, 0, "RANDOMIZE_HHDM_BASE");
    }
    bool randomise_hhdm_base;
    if (randomise_hhdm_base_s == NULL) {
        randomise_hhdm_base = kaslr;
    } else {
        randomise_hhdm_base = strcasecmp(randomise_hhdm_base_s, "yes") == 0;
    }
FEAT_START
    struct limine_paging_mode_request *pm_request = get_request_rev0(pm_request, LIMINE_PAGING_MODE_REQUEST_ID, max_mode);
    if (pm_request == NULL)
        break;

    uint64_t target_mode = pm_request->mode;
    paging_mode = paging_mode_limine_to_vmm(target_mode);

    int kern_min_mode = PAGING_MODE_MIN, kern_max_mode = paging_mode;
    if (request_has_rev1(pm_request)) {
        kern_min_mode = (int)paging_mode_limine_to_vmm(pm_request->min_mode);
        kern_max_mode = (int)paging_mode_limine_to_vmm(pm_request->max_mode);
    }

    if (paging_mode > max_supported_paging_mode) {
        paging_mode = max_supported_paging_mode;
    }
    if (paging_mode < min_supported_paging_mode) {
        paging_mode = min_supported_paging_mode;
    }

    if (kern_max_mode < kern_min_mode) {
        panic(true, "limine: Executable's paging max_mode lower than min_mode");
    }

    if (paging_mode > kern_max_mode) {
        if (kern_max_mode < min_supported_paging_mode) {
            panic(true, "limine: Executable's maximum supported paging mode lower than minimum allowable paging mode");
        }
        paging_mode = kern_max_mode;
    }
    if (paging_mode < kern_min_mode) {
        if (kern_min_mode > max_supported_paging_mode) {
            panic(true, "limine: Executable's minimum supported paging mode higher than maximum allowable paging mode");
        }
        paging_mode = kern_min_mode;
    }

    set_paging_mode(randomise_hhdm_base);
    paging_mode_set = true;

    struct limine_paging_mode_response *pm_response =
        ext_mem_alloc(sizeof(struct limine_paging_mode_response));

    pm_response->mode = paging_mode_vmm_to_limine(paging_mode);
    pm_request->response = reported_addr(pm_response);
FEAT_END

    if (!paging_mode_set) {
        // With no request the protocol assumes max_mode is the default, so a
        // supported range above it is refused rather than raised past.
        if (paging_mode > max_supported_paging_mode) {
            paging_mode = max_supported_paging_mode;
        }
        if (paging_mode < min_supported_paging_mode) {
            panic(true, "limine: Default paging mode lower than minimum allowable paging mode");
        }

        set_paging_mode(randomise_hhdm_base);
    }

#if defined(__aarch64__)
    uint64_t aa64mmfr0;
    asm volatile ("mrs %0, id_aa64mmfr0_el1" : "=r" (aa64mmfr0));

    uint64_t pa = aa64mmfr0 & 0xF;

    uint64_t tsz = 64 - (paging_mode_va_bits(paging_mode) - 1);

    // A 52-bit VA needs a TxSZ of 12, which is only in range under TCR_EL1.DS.
    uint64_t ds = paging_mode == PAGING_MODE_AARCH64_5LVL;
#endif

    struct limine_file *kf = ext_mem_alloc(sizeof(struct limine_file));
    *kf = get_file(kernel_file, cmdline);
    fclose(kernel_file);

    // Entry point feature
FEAT_START
    struct limine_entry_point_request *entrypoint_request = get_request(entrypoint_request, LIMINE_ENTRY_POINT_REQUEST_ID);
    if (entrypoint_request == NULL) {
        break;
    }

    entry_point = entrypoint_request->entry;

    printv("limine: Entry point at %X\n", entry_point);

    struct limine_entry_point_response *entrypoint_response =
        ext_mem_alloc(sizeof(struct limine_entry_point_response));

    entrypoint_request->response = reported_addr(entrypoint_response);
FEAT_END

    // x86-64 Keep IOMMU feature
#if defined(__x86_64__) || defined(__i386__)
    bool keep_iommu = false;
FEAT_START
    struct limine_x86_64_keep_iommu_request *keep_iommu_request =
        get_request(keep_iommu_request, LIMINE_X86_64_KEEP_IOMMU_REQUEST_ID);
    if (keep_iommu_request == NULL) {
        break;
    }

    struct limine_x86_64_keep_iommu_response *keep_iommu_response =
        ext_mem_alloc(sizeof(struct limine_x86_64_keep_iommu_response));

    keep_iommu_request->response = reported_addr(keep_iommu_response);
    keep_iommu = true;
FEAT_END
#endif

    // Bootloader info feature
FEAT_START
    struct limine_bootloader_info_request *bootloader_info_request = get_request(bootloader_info_request, LIMINE_BOOTLOADER_INFO_REQUEST_ID);
    if (bootloader_info_request == NULL) {
        break; // next feature
    }

    struct limine_bootloader_info_response *bootloader_info_response =
        ext_mem_alloc(sizeof(struct limine_bootloader_info_response));

    bootloader_info_response->name = reported_addr("Limine");
    bootloader_info_response->version = reported_addr(LIMINE_VERSION);

    bootloader_info_request->response = reported_addr(bootloader_info_response);
FEAT_END

    // Executable Command Line feature
FEAT_START
    struct limine_executable_cmdline_request *executable_cmdline_request =
        get_request(executable_cmdline_request, LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID);
    if (executable_cmdline_request == NULL) {
        break; // next feature
    }

    struct limine_executable_cmdline_response *executable_cmdline_response =
        ext_mem_alloc(sizeof(struct limine_executable_cmdline_response));

    executable_cmdline_response->cmdline = reported_addr(cmdline);

    executable_cmdline_request->response = reported_addr(executable_cmdline_response);
FEAT_END

    // Firmware type feature
FEAT_START
    struct limine_firmware_type_request *firmware_type_request = get_request(firmware_type_request, LIMINE_FIRMWARE_TYPE_REQUEST_ID);
    if (firmware_type_request == NULL) {
        break; // next feature
    }

    struct limine_firmware_type_response *firmware_type_response =
        ext_mem_alloc(sizeof(struct limine_firmware_type_response));

    firmware_type_response->firmware_type =
#if defined(UEFI)
#if defined(__i386__)
        LIMINE_FIRMWARE_TYPE_EFI32
#else
        LIMINE_FIRMWARE_TYPE_EFI64
#endif
#else
        LIMINE_FIRMWARE_TYPE_X86BIOS
#endif
    ;

    firmware_type_request->response = reported_addr(firmware_type_response);
FEAT_END

    // Executable address feature
FEAT_START
    struct limine_executable_address_request *executable_address_request =
        get_request(executable_address_request, LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID);
    if (executable_address_request == NULL) {
        break; // next feature
    }

    struct limine_executable_address_response *executable_address_response =
        ext_mem_alloc(sizeof(struct limine_executable_address_response));

    executable_address_response->physical_base = physical_base;
    executable_address_response->virtual_base = virtual_base;

    executable_address_request->response = reported_addr(executable_address_response);
FEAT_END

    // HHDM feature
FEAT_START
    struct limine_hhdm_request *hhdm_request = get_request(hhdm_request, LIMINE_HHDM_REQUEST_ID);
    if (hhdm_request == NULL) {
        break; // next feature
    }

    struct limine_hhdm_response *hhdm_response =
        ext_mem_alloc(sizeof(struct limine_hhdm_response));

    hhdm_response->offset = direct_map_offset;

    hhdm_request->response = reported_addr(hhdm_response);
FEAT_END

    // RSDP feature
FEAT_START
    struct limine_rsdp_request *rsdp_request = get_request(rsdp_request, LIMINE_RSDP_REQUEST_ID);
    if (rsdp_request == NULL) {
        break; // next feature
    }

    void *rsdp = acpi_get_rsdp();
    if (rsdp == NULL) {
        break;
    }

    struct limine_rsdp_response *rsdp_response =
        ext_mem_alloc(sizeof(struct limine_rsdp_response));

    rsdp_response->address = (base_revision <= 2 || base_revision >= 4) ? reported_addr(rsdp) : (uintptr_t)rsdp;

    rsdp_request->response = reported_addr(rsdp_response);
FEAT_END

    // SMBIOS feature
FEAT_START
    struct limine_smbios_request *smbios_request = get_request(smbios_request, LIMINE_SMBIOS_REQUEST_ID);
    if (smbios_request == NULL) {
        break; // next feature
    }

    void *smbios_entry_32 = NULL, *smbios_entry_64 = NULL;
    acpi_get_smbios(&smbios_entry_32, &smbios_entry_64);
    if (smbios_entry_32 == NULL && smbios_entry_64 == NULL) {
        break;
    }

    struct limine_smbios_response *smbios_response =
        ext_mem_alloc(sizeof(struct limine_smbios_response));

    if (smbios_entry_32) {
        smbios_response->entry_32 = (base_revision <= 2 || base_revision >= 5) ? reported_addr(smbios_entry_32) : (uintptr_t)smbios_entry_32;
    }
    if (smbios_entry_64) {
        smbios_response->entry_64 = (base_revision <= 2 || base_revision >= 5) ? reported_addr(smbios_entry_64) : (uintptr_t)smbios_entry_64;
    }

    smbios_request->response = reported_addr(smbios_response);
FEAT_END

#if defined(UEFI)
    // EFI system table feature
FEAT_START
    struct limine_efi_system_table_request *est_request = get_request(est_request, LIMINE_EFI_SYSTEM_TABLE_REQUEST_ID);
    if (est_request == NULL) {
        break; // next feature
    }

    struct limine_efi_system_table_response *est_response =
        ext_mem_alloc(sizeof(struct limine_efi_system_table_response));

    est_response->address = (base_revision <= 2 || base_revision >= 5) ? reported_addr(gST) : (uintptr_t)gST;

    est_request->response = reported_addr(est_response);
FEAT_END
#endif

    // Stack size
    uint64_t stack_size = 65536;
FEAT_START
    struct limine_stack_size_request *stack_size_request = get_request(stack_size_request, LIMINE_STACK_SIZE_REQUEST_ID);
    if (stack_size_request == NULL) {
        break; // next feature
    }

    struct limine_stack_size_response *stack_size_response =
        ext_mem_alloc(sizeof(struct limine_stack_size_response));

    if (stack_size_request->stack_size > stack_size) {
        stack_size = stack_size_request->stack_size;
    }

    stack_size_request->response = reported_addr(stack_size_response);
FEAT_END

    // x86-64 enters at 8 mod 16 from this, the return address having been pushed.
    stack_size = ALIGN_UP(stack_size, 16, panic(true, "limine: Stack size overflow"));

    // Executable file
FEAT_START
    struct limine_executable_file_request *executable_file_request = get_request(executable_file_request, LIMINE_EXECUTABLE_FILE_REQUEST_ID);
    if (executable_file_request == NULL) {
        break; // next feature
    }

    struct limine_executable_file_response *executable_file_response =
        ext_mem_alloc(sizeof(struct limine_executable_file_response));

    executable_file_response->executable_file = reported_addr(kf);

    executable_file_request->response = reported_addr(executable_file_response);
FEAT_END

    // Modules
FEAT_START
    struct limine_module_request *module_request = get_request_rev0(module_request, LIMINE_MODULE_REQUEST_ID, internal_module_count);
    if (module_request == NULL) {
        break; // next feature
    }

    size_t module_count;
    for (module_count = 0; ; module_count++) {
        char *module_file = config_get_value(config, module_count, "MODULE_PATH");
        if (module_file == NULL)
            break;
    }

    uint64_t *internal_modules = NULL;

    // PROTOCOL.md does not require internal_modules to be non-NULL as it does
    // path and string, so a request declaring none says nothing about it.
    if (request_has_rev1(module_request) && module_request->internal_module_count != 0) {
        uint64_t array_size = CHECKED_MUL(module_request->internal_module_count,
                (uint64_t)sizeof(uint64_t),
                panic(true, "limine: Too many internal modules"));

        internal_modules = get_image_ptr(module_request->internal_modules, array_size, 8);
        if (internal_modules == NULL) {
            panic(true, "limine: Internal module array is outside the executable");
        }

        module_count += module_request->internal_module_count;
    }

    if (module_count == 0) {
        break;
    }

    struct limine_module_response *module_response =
        ext_mem_alloc(sizeof(struct limine_module_response));

    module_response->revision = 2;

    struct limine_file *modules = ext_mem_alloc_counted(module_count, sizeof(struct limine_file));

    size_t final_module_count = 0;
    for (size_t i = 0; i < module_count; i++) {
        char *module_path;
        char *module_cmdline;
        bool module_required = true;
        bool module_path_allocated = false;

        if (internal_modules != NULL && i < module_request->internal_module_count) {
            struct limine_internal_module *internal_module =
                get_image_ptr(internal_modules[i], sizeof(struct limine_internal_module), 8);
            if (internal_module == NULL) {
                panic(true, "limine: Internal module is outside the executable");
            }

            module_path = get_image_str(internal_module->path);
            module_cmdline = get_image_str(internal_module->string);
            if (module_path == NULL || module_cmdline == NULL) {
                panic(true, "limine: Internal module path or string is outside the executable");
            }

            // Data that comes with a response belongs in bootloader-reclaimable
            // memory, not in the executable.
            module_cmdline = strdup(module_cmdline);

            bool module_compressed = internal_module->flags & LIMINE_INTERNAL_MODULE_COMPRESSED;

            // Validate path length to prevent buffer overflow
            size_t k_resource_len = strlen(k_resource);
            size_t k_root_len = strlen(k_root);
            size_t module_path_len = strlen(module_path);
            size_t k_path_len = strlen(k_path);
            // Format: ["$"] + k_resource + "(" + k_root + "):" + k_path + "/" + module_path + null
            size_t total_len = (module_compressed ? 1 : 0) + k_resource_len + 1 + k_root_len + 2 + k_path_len + 1 + module_path_len + 1;
            if (total_len > 1024) {
                panic(true, "limine: Internal module path too long");
            }

            char *module_path_abs = ext_mem_alloc(1024);
            char *module_path_abs_p = module_path_abs;
            if (module_compressed) {
                *module_path_abs_p++ = '$';
            }
            memcpy(module_path_abs_p, k_resource, k_resource_len);
            module_path_abs_p += k_resource_len;
            *module_path_abs_p++ = '(';
            memcpy(module_path_abs_p, k_root, k_root_len);
            module_path_abs_p += k_root_len;
            memcpy(module_path_abs_p, "):", 2);
            module_path_abs_p += 2;
            size_t remaining_size = 1024 - (module_path_abs_p - module_path_abs);
            if (!get_absolute_path(module_path_abs_p, module_path, k_path, remaining_size)) {
                panic(true, "limine: Internal module path too long");
            }

            module_path = module_path_abs;
            module_path_allocated = true;

            module_required = internal_module->flags & LIMINE_INTERNAL_MODULE_REQUIRED;
        } else {
            size_t config_index = i - (request_has_rev1(module_request) ? module_request->internal_module_count : 0);

            struct conf_tuple conf_tuple =
                    config_get_tuple(config, config_index, "MODULE_PATH", "MODULE_STRING");

            module_path = conf_tuple.value1;
            module_cmdline = conf_tuple.value2;

            // Copy cmdline since conf_tuple uses static buffers
            module_cmdline = module_cmdline ? strdup(module_cmdline) : "";
        }

        if (!terse) {
            print("limine: Loading module `%#`...\n", module_path);
        }

        struct file_handle *f;
        // On IA-32 under measured boot, refuse >4 GiB allocations: firmware's
        // HashLogExtendEvent can't reach them, so we'd be unable to measure
        // the module. Elsewhere, the firmware can address all of physical
        // memory and high allocations remain measurable.
        if ((f = uri_open(module_path, MEMMAP_KERNEL_AND_MODULES,
#if defined(__i386__)
            !measured_boot, limine_memcpy_to_64, limine_memcpy_from_64
#else
            true
#endif
        )) == NULL) {
            if (module_required) {
                panic(true, "limine: Failed to open module with path `%#`. Is the path correct?", module_path);
            }
            printv("limine: Warning: Non-required internal module `%#` not found\n", module_path);
            if (module_path_allocated) {
                pmm_free(module_path, 1024);
            }
            pmm_free(module_cmdline, strlen(module_cmdline) + 1);
            continue;
        }
        struct limine_file *l = &modules[final_module_count++];
        *l = get_file(f, module_cmdline);

#if defined(UEFI)
        tpm_measure_path(TPM_PCR_BOOT_AUTH, TPM_EV_IPL, "module_path: ", module_path);
        tpm_measure(TPM_PCR_LOADED_IMAGES, TPM_EV_IPL,
                    f->fd, f->size, "module_path: ", module_path);
#endif

        if (module_path_allocated) {
            pmm_free(module_path, 1024);
        }

        fclose(f);
    }

    // PROTOCOL.md: no modules, no response, as when none was asked for.
    if (final_module_count == 0) {
        pmm_free(modules, module_count * sizeof(struct limine_file));
        pmm_free(module_response, sizeof(struct limine_module_response));
        break;
    }

    uint64_t *modules_list = ext_mem_alloc_counted(final_module_count, sizeof(uint64_t));
    for (size_t i = 0; i < final_module_count; i++) {
        modules_list[i] = reported_addr(&modules[i]);
    }

    module_response->module_count = final_module_count;
    module_response->modules = reported_addr(modules_list);

    module_request->response = reported_addr(module_response);
FEAT_END

    // Device tree blob feature
FEAT_START
    struct limine_dtb_request *dtb_request = get_request(dtb_request, LIMINE_DTB_REQUEST_ID);
    if (dtb_request == NULL) {
#if defined(UEFI)
        // Limine keeps off what the tree reserves all the same.
        if (measured_boot) {
            void *unrequested_dtb = get_device_tree_blob(config, 0, true, false);
            if (unrequested_dtb != NULL) {
                pmm_free(unrequested_dtb, fdt_totalsize(unrequested_dtb));
            }
        }
#endif
        break; // next feature
    }

    void *dtb = get_device_tree_blob(config, 0, true, true);

    if (dtb) {
        // Delete all /memory@... nodes.
        // The executable must use the given UEFI memory map instead.
        while (true) {
            // libfdt matches a unit address only if this name has no `@`.
            int offset = fdt_subnode_offset_namelen(dtb, 0, "memory", 6);

            if (offset == -FDT_ERR_NOTFOUND) {
                break;
            }

            if (offset < 0) {
                panic(true, "limine: failed to find node: '%s'", fdt_strerror(offset));
            }

            int ret = fdt_del_node(dtb, offset);
            if (ret < 0) {
                panic(true, "limine: failed to delete memory node: '%s'", fdt_strerror(ret));
            }
        }

        struct limine_dtb_response *dtb_response =
            ext_mem_alloc(sizeof(struct limine_dtb_response));
        dtb_response->dtb_ptr = reported_addr(dtb);
        dtb_request->response = reported_addr(dtb_response);
    }
FEAT_END

    size_t req_width = 0, req_height = 0, req_bpp = 0;

    char *resolution = config_get_value(config, 0, "RESOLUTION");
    if (resolution != NULL) {
        parse_resolution(&req_width, &req_height, &req_bpp, resolution);
    }

    struct fb_info *fbs;
    size_t fbs_count;

    // A clear that cannot be flushed only partly reaches memory.
    bool preserve_screen = have_request(LIMINE_FLANTERM_FB_INIT_PARAMS_REQUEST_ID)
                        || !fb_flush_reliable();

    term_notready();

    fb_init(&fbs, &fbs_count, req_width, req_height, req_bpp, preserve_screen, false, true);
    if (fbs_count == 0) {
        goto no_fb;
    }

    for (size_t i = 0; i < fbs_count; i++) {
        if (!memmap_alloc_range(fbs[i].framebuffer_addr,
                           (uint64_t)fbs[i].framebuffer_pitch * fbs[i].framebuffer_height,
                           MEMMAP_FRAMEBUFFER, 0, false, false, true)) {
            panic(true, "limine: Failed to register framebuffer in memory map");
        }
    }

    // Check for page-level overlaps between framebuffer and other memory regions.
    // The framebuffer is mapped with a different caching type, so overlapping pages
    // must be resolved.
    for (size_t i = 0; i < memmap_entries; i++) {
        if (memmap[i].type != MEMMAP_FRAMEBUFFER) {
            continue;
        }

        uint64_t fb_base = memmap[i].base;
        uint64_t fb_top = CHECKED_ADD(fb_base, memmap[i].length, continue);
        uint64_t fb_aligned_base = ALIGN_DOWN(fb_base, 4096);
        uint64_t fb_aligned_top = ALIGN_UP(fb_top, 4096, continue);

        // No overshoot means no possible overlap.
        if (fb_aligned_base == fb_base && fb_aligned_top == fb_top) {
            continue;
        }

        for (size_t j = 0; j < memmap_entries; j++) {
            if (j == i || memmap[j].length == 0
             || memmap[j].type == MEMMAP_FRAMEBUFFER) {
                continue;
            }

            uint64_t region_base = memmap[j].base;
            uint64_t region_top = CHECKED_ADD(region_base, memmap[j].length, continue);

            // Check if this region overlaps with the framebuffer's page-aligned extent.
            if (region_top <= fb_aligned_base || region_base >= fb_aligned_top) {
                continue;
            }

            // There is a page-level overlap. Only USABLE, RESERVED, and
            // EFI_RECLAIMABLE regions can be trimmed; everything else
            // describes firmware- or kernel-asserted content that we must
            // not silently shrink.
            if (memmap[j].type != MEMMAP_USABLE
             && memmap[j].type != MEMMAP_RESERVED
             && memmap[j].type != MEMMAP_EFI_RECLAIMABLE) {
                panic(false, "limine: Framebuffer page-level overlap with non-trimmable memory type %x", memmap[j].type);
            }

            // Trim the region to not overlap with the framebuffer's
            // page-aligned extent.
            if (region_base < fb_aligned_base && region_top > fb_aligned_base) {
                // Region extends before the framebuffer - trim end.
                memmap[j].length = fb_aligned_base - region_base;
            } else if (region_base < fb_aligned_top && region_top > fb_aligned_top) {
                // Region extends after the framebuffer - trim start.
                memmap[j].length = region_top - fb_aligned_top;
                memmap[j].base = fb_aligned_top;
            } else {
                // Region is entirely within the framebuffer's page-aligned extent - zero it.
                memmap[j].length = 0;
            }
        }
    }

    struct limine_framebuffer *fbp = NULL;

    // Framebuffer feature
FEAT_START
    struct limine_framebuffer_request *framebuffer_request = get_request(framebuffer_request, LIMINE_FRAMEBUFFER_REQUEST_ID);
    if (framebuffer_request == NULL) {
        break; // next feature
    }

    if (fbs_count == 0) {
        break;
    }

    fbp = ext_mem_alloc_counted(fbs_count, sizeof(struct limine_framebuffer));

    struct limine_framebuffer_response *framebuffer_response =
        ext_mem_alloc(sizeof(struct limine_framebuffer_response));

    framebuffer_response->revision = 2;

    uint64_t *fb_list = ext_mem_alloc_counted(fbs_count, sizeof(uint64_t));

    for (size_t i = 0; i < fbs_count; i++) {
        uint64_t *modes_list = ext_mem_alloc_counted(fbs[i].mode_count, sizeof(uint64_t));
        for (size_t j = 0; j < fbs[i].mode_count; j++) {
            fbs[i].mode_list[j].memory_model = LIMINE_FRAMEBUFFER_RGB;
            modes_list[j] = reported_addr(&fbs[i].mode_list[j]);
        }
        fbp[i].modes = reported_addr(modes_list);
        fbp[i].mode_count = fbs[i].mode_count;

        if (fbs[i].edid != NULL) {
            fbp[i].edid_size = fbs[i].edid_size;
            fbp[i].edid = reported_addr(fbs[i].edid);
        }

        fbp[i].memory_model     = LIMINE_FRAMEBUFFER_RGB;
        fbp[i].address          = reported_addr((void *)(uintptr_t)fbs[i].framebuffer_addr);
        fbp[i].width            = fbs[i].framebuffer_width;
        fbp[i].height           = fbs[i].framebuffer_height;
        fbp[i].bpp              = fbs[i].framebuffer_bpp;
        fbp[i].pitch            = fbs[i].framebuffer_pitch;
        fbp[i].red_mask_size    = fbs[i].red_mask_size;
        fbp[i].red_mask_shift   = fbs[i].red_mask_shift;
        fbp[i].green_mask_size  = fbs[i].green_mask_size;
        fbp[i].green_mask_shift = fbs[i].green_mask_shift;
        fbp[i].blue_mask_size   = fbs[i].blue_mask_size;
        fbp[i].blue_mask_shift  = fbs[i].blue_mask_shift;
        // Flanterm numbers turns as the protocol does.
        fbp[i].upright_rotation = fbs[i].upright_rotation;

        fb_list[i] = reported_addr(&fbp[i]);
    }

    framebuffer_response->framebuffer_count = fbs_count;
    framebuffer_response->framebuffers = reported_addr(fb_list);

    framebuffer_request->response = reported_addr(framebuffer_response);
FEAT_END

    // Flanterm FB init params feature
FEAT_START
    struct limine_flanterm_fb_init_params_request *fip_request = get_request(fip_request, LIMINE_FLANTERM_FB_INIT_PARAMS_REQUEST_ID);
    if (fip_request == NULL) {
        break;
    }

    if (fbp == NULL || fbs_count == 0) {
        break;
    }

    struct flanterm_params *fip_raw = ext_mem_alloc_counted(fbs_count, sizeof(struct flanterm_params));
    size_t fip_count = gterm_prepare_flanterm_params(fbs, fbs_count, fip_raw, fbs_count);

    struct limine_flanterm_fb_init_params *fip_entries =
        ext_mem_alloc_counted(fbs_count, sizeof(struct limine_flanterm_fb_init_params));
    uint64_t *fip_list = ext_mem_alloc_counted(fbs_count, sizeof(uint64_t));

    size_t fip_idx = 0;
    for (size_t i = 0; i < fbs_count; i++) {
        struct limine_flanterm_fb_init_params *entry = &fip_entries[i];

        if (fbs[i].framebuffer_bpp == 32 && fip_idx < fip_count) {
            struct flanterm_params *raw = &fip_raw[fip_idx];

            entry->canvas = raw->canvas != NULL ? reported_addr(raw->canvas) : 0;
            entry->canvas_size = raw->canvas_size;
            memcpy(entry->ansi_colours, raw->ansi_colours, sizeof(raw->ansi_colours));
            memcpy(entry->ansi_bright_colours, raw->ansi_bright_colours, sizeof(raw->ansi_bright_colours));
            entry->default_bg = raw->default_bg;
            entry->default_fg = raw->default_fg;
            entry->default_bg_bright = raw->default_bg_bright;
            entry->default_fg_bright = raw->default_fg_bright;
            entry->font = reported_addr(raw->font);
            entry->font_width = raw->font_width;
            entry->font_height = raw->font_height;
            entry->font_spacing = raw->font_spacing;
            entry->font_scale_x = raw->font_scale_x;
            entry->font_scale_y = raw->font_scale_y;
            entry->margin = raw->margin;
            entry->rotation = raw->rotation;

            fip_idx++;
        }

        fip_list[i] = reported_addr(entry);
    }

    struct limine_flanterm_fb_init_params_response *fip_response =
        ext_mem_alloc(sizeof(struct limine_flanterm_fb_init_params_response));

    fip_response->entry_count = fbs_count;
    fip_response->entries = reported_addr(fip_list);

    fip_request->response = reported_addr(fip_response);
FEAT_END

no_fb:
    // Boot time feature
FEAT_START
    struct limine_date_at_boot_request *date_at_boot_request = get_request(date_at_boot_request, LIMINE_DATE_AT_BOOT_REQUEST_ID);
    if (date_at_boot_request == NULL) {
        break; // next feature
    }

    struct limine_date_at_boot_response *date_at_boot_response =
        ext_mem_alloc(sizeof(struct limine_date_at_boot_response));

    date_at_boot_response->timestamp = time();

    date_at_boot_request->response = reported_addr(date_at_boot_response);
FEAT_END

    // Wrap-up stuff before memmap close
#if defined(__x86_64__) || defined(__i386__)
    struct gdtr *local_gdt = ext_mem_alloc(sizeof(struct gdtr));
    local_gdt->limit = gdt.limit;
    uint64_t local_gdt_base = (uint64_t)gdt.ptr;
    local_gdt_base += direct_map_offset;
    local_gdt->ptr = local_gdt_base;
#if defined(__i386__)
    local_gdt->ptr_hi = local_gdt_base >> 32;
#endif
#endif

#if defined(UEFI) && defined(__x86_64__)
    if (have_request(LIMINE_MP_REQUEST_ID)) {
        smp_reserve_memory();
    }
#endif

#if defined(__aarch64__)
    // Find the most restrictive caching mode from all framebuffers to use
    uint64_t fb_attr = (uint64_t)-1;

    for (size_t i = 0; i < fbs_count; i++) {
        // Figure out the caching mode used for this particular framebuffer
        uint64_t new_attr = translate_framebuffer(fbs[i].framebuffer_addr) >> 56;

        // Use whatever we find first
        if (fb_attr == (uint64_t)-1)
            fb_attr = new_attr;
        // Prefer Device memory over Normal memory
        else if ((fb_attr & 0b11110000) && !(new_attr & 0b11110000))
            fb_attr = new_attr;
        // Prefer tighter Device memory (lower values)
        else if (!(fb_attr & 0b11110000) && !(new_attr & 0b11110000) && fb_attr > new_attr)
            fb_attr = new_attr;
        // Use Normal non-cacheable otherwise (avoid trying to figure out how to downgrade inner vs outer).
        else if ((fb_attr & 0b11110000) && (new_attr & 0b11110000))
            fb_attr = 0b01000100; // Inner&outer Non-cacheable
        // Otherwise do nothing (fb_attr is already more restrictive than new_attr).
    }

    // If no framebuffers are found, just zero out the MAIR entry
    if (fb_attr == (uint64_t)-1)
        fb_attr = 0;
#endif

    void *stack = ext_mem_alloc(stack_size) + stack_size;

    bool nx_available = true;
#if defined(__x86_64__) || defined(__i386__)
    // Check if we have NX
    if (!cpuid(0x80000001, 0, &eax, &ebx, &ecx, &edx) || !(edx & (1 << 20))) {
        nx_available = false;
    }
#elif defined(__loongarch64)
    // The NX bit is only defined with execution protection (CPUCFG1.EP).
    if (!(loongarch_cpucfg(1) & (1 << 22))) {
        nx_available = false;
    }
#endif

    // TSC Frequency
FEAT_START
    if (tsc_freq == 0) {
        break;
    }

    struct limine_tsc_frequency_request *tsc_freq_request = get_request(tsc_freq_request, LIMINE_TSC_FREQUENCY_REQUEST_ID);
    if (tsc_freq_request == NULL) {
        break;
    }

    struct limine_tsc_frequency_response *tsc_freq_response =
        ext_mem_alloc(sizeof(struct limine_tsc_frequency_response));

    tsc_freq_response->frequency = tsc_freq;

    tsc_freq_request->response = reported_addr(tsc_freq_response);
FEAT_END

    // Entropy
FEAT_START
    struct limine_entropy_request *entropy_request = get_request(entropy_request, LIMINE_ENTROPY_REQUEST_ID);
    if (entropy_request == NULL) {
        break;
    }

    uint64_t entropy_count = entropy_request->value_count;
    if (entropy_count > ENTROPY_MAX_VALUES) {
        entropy_count = ENTROPY_MAX_VALUES;
    }

    struct limine_entropy_response *entropy_response =
        ext_mem_alloc(sizeof(struct limine_entropy_response));

    if (entropy_count > 0) {
        uint64_t *entropy_values = ext_mem_alloc_counted(entropy_count, sizeof(uint64_t));

        // Raw hardware entropy for as much of the array as it can give.
        size_t entropy_filled = hw_entropy(entropy_values, entropy_count * sizeof(uint64_t));

        // The seeded PRNG covers the rest, mixed over any partial value.
        for (uint64_t i = entropy_filled / sizeof(uint64_t); i < entropy_count; i++) {
            entropy_values[i] ^= rand64();
        }

        entropy_response->values = reported_addr(entropy_values);
    }

    entropy_response->value_count = entropy_count;

    entropy_request->response = reported_addr(entropy_response);
FEAT_END

    // Bootloader Performance
    struct limine_bootloader_performance_response *perf_response = NULL;
FEAT_START
    if (usec_at_bootloader_entry == 0) {
        break;
    }

    struct limine_bootloader_performance_request *perf_request = get_request(perf_request, LIMINE_BOOTLOADER_PERFORMANCE_REQUEST_ID);
    if (perf_request == NULL) {
        break;
    }

    perf_response = ext_mem_alloc(sizeof(struct limine_bootloader_performance_response));

    perf_response->reset_usec = 0;
    perf_response->init_usec = usec_at_bootloader_entry;
    // exec_usec is taken at the jump to the executable, below.
    perf_request->response = reported_addr(perf_response);
FEAT_END

#if defined(UEFI)
    // TPM event log feature. Processed last so GetEventLog snapshots a log
    // containing all of Limine's extends; later extends would land in the
    // final-events table instead.
    struct limine_tpm_event_log_response *tpm_event_log_response = NULL;
FEAT_START
    struct limine_tpm_event_log_request *tpm_event_log_request = get_request(tpm_event_log_request, LIMINE_TPM_EVENT_LOG_REQUEST_ID);
    if (tpm_event_log_request == NULL) {
        break; // next feature
    }

    uint32_t tpm_event_log_format;
    void *tpm_event_log_addr;
    size_t tpm_event_log_size;
    if (!tpm_get_event_log(&tpm_event_log_format, &tpm_event_log_addr, &tpm_event_log_size)) {
        break; // no TPM or capture failed
    }

    // PROTOCOL.md promises a log of all measurements.
    if (tpm_event_log_is_truncated()) {
        tpm_release_event_log();
        break;
    }

    tpm_event_log_response = ext_mem_alloc(sizeof(struct limine_tpm_event_log_response));

    tpm_event_log_response->format = tpm_event_log_format;
    tpm_event_log_response->size = tpm_event_log_size;
    tpm_event_log_response->address = tpm_event_log_size > 0
        ? reported_addr(tpm_event_log_addr) : 0;

    tpm_event_log_request->response = reported_addr(tpm_event_log_response);
FEAT_END

    efi_leave_boot_services();

    // ExitBootServices() measures into PCR 5, and only the final events table
    // records those events.
    if (tpm_event_log_response != NULL) {
        tpm_event_log_response->size = tpm_append_final_events();
    }
#endif

    // EFI memory map
#if defined(UEFI)
FEAT_START
    struct limine_efi_memmap_request *efi_memmap_request = get_request(efi_memmap_request, LIMINE_EFI_MEMMAP_REQUEST_ID);
    if (efi_memmap_request == NULL) {
        break; // next feature
    }

    struct limine_efi_memmap_response *efi_memmap_response =
        ext_mem_alloc(sizeof(struct limine_efi_memmap_response));

    // The firmware may have put its own where the device tree reserves memory.
    void *reported_efi_mmap = ext_mem_alloc(efi_mmap_size);
    memcpy(reported_efi_mmap, efi_mmap, efi_mmap_size);

    efi_memmap_response->memmap = reported_addr(reported_efi_mmap);
    efi_memmap_response->memmap_size = efi_mmap_size;
    efi_memmap_response->desc_size = efi_desc_size;
    efi_memmap_response->desc_version = efi_desc_ver;

    efi_memmap_request->response = reported_addr(efi_memmap_response);
FEAT_END
#endif

    if (base_revision < 3) {
        pmm_sanitiser_keep_first_page = false;
        pmm_sanitise_entries(memmap, &memmap_entries, true);
    }

    if (base_revision >= 4) {
        acpi_map_tables();
        if (base_revision >= 5) {
            smbios_map_tables();
#if defined(UEFI)
            efi_map_runtime_entries();
#endif
        }

        // The host names where some tables are, and must not have the direct
        // map reach into the executable by that.
        uint64_t direct_map_size = FIXED_HIGHER_HALF_OFFSET_64 - direct_map_offset;
        for (size_t i = 0; i < memmap_entries; i++) {
            if (memmap[i].type == MEMMAP_RESERVED_MAPPED
             && memmap[i].base + memmap[i].length > direct_map_size) {
                memmap[i].length = 0;
            }
        }

        pmm_sanitise_entries(memmap, &memmap_entries, true);
    }

#if defined(UEFI) && defined(__i386__)
    // limine_spinup_32 still runs on the firmware's stack once these page
    // tables are in use, within 256 bytes of the stack pointer here.
    if (device_tree != NULL) {
        uintptr_t stack_pointer;
        asm volatile ("movl %%esp, %[value]" : [value] "=r"(stack_pointer) :: "memory");
        uintptr_t stack_base = ALIGN_DOWN(stack_pointer - 256, 4096);
        uintptr_t stack_top = ALIGN_DOWN(stack_pointer + 256, 4096) + 4096;
        memmap_alloc_range(
            stack_base, stack_top - stack_base, MEMMAP_BOOTLOADER_RECLAIMABLE, 0, true, false, true
        );
    }
#endif

    pagemap_t pagemap = {0};
    pagemap = build_pagemap(base_revision, nx_available, ranges, ranges_count,
                            physical_base, virtual_base, direct_map_offset);
    pmm_kept_memory_type = base_revision >= 4 ? MEMMAP_RESERVED_MAPPED : MEMMAP_RESERVED;
    pmm_retype_reserved_ranges();

    // MP
FEAT_START
    struct limine_mp_request *mp_request = get_request(mp_request, LIMINE_MP_REQUEST_ID);
    if (mp_request == NULL) {
        break; // next feature
    }

    struct limine_mp_info *mp_info;
    size_t cpu_count;
#if defined(__x86_64__) || defined(__i386__)
    smp_configure_apic = base_revision >= 5;
    uint32_t bsp_lapic_id;
    mp_info = init_smp(&cpu_count, &bsp_lapic_id,
                        paging_mode,
                        pagemap, mp_request->flags & LIMINE_MP_REQUEST_X86_64_X2APIC, nx_available,
                        direct_map_offset, true);
    bool x2apic_enabled = (mp_request->flags & LIMINE_MP_REQUEST_X86_64_X2APIC) != 0
                       && lapic_in_x2apic_mode();
#elif defined(__aarch64__)
    uint64_t bsp_mpidr;

    mp_info = init_smp(
        device_tree, &cpu_count, &bsp_mpidr, pagemap, LIMINE_MAIR(fb_attr),
        LIMINE_TCR(tsz, pa, ds), LIMINE_SCTLR, direct_map_offset, drop_to_el1
    );
#elif defined(__riscv)
    mp_info = init_smp(&cpu_count, pagemap, direct_map_offset);
#elif defined(__loongarch64)
    uint32_t bsp_phys_id;
    mp_info = init_smp(device_tree, &cpu_count, &bsp_phys_id, pagemap, direct_map_offset);
#else
#error Unknown architecture
#endif

    // PROTOCOL.md promises a response whenever the request is supported, so
    // the BSP alone stands in where the CPUs could not be enumerated.
    if (mp_info == NULL) {
        mp_info = ext_mem_alloc(sizeof(struct limine_mp_info));
        cpu_count = 1;
#if defined(__x86_64__) || defined(__i386__)
        // init_smp() can give up before it enables x2APIC. Without a local
        // APIC, the ID is the initial one that CPUID reports.
        bool have_lapic = lapic_check();
        x2apic_enabled = have_lapic && lapic_in_x2apic_mode();
        if (x2apic_enabled) {
            bsp_lapic_id = x2apic_read(LAPIC_REG_ID);
        } else if (have_lapic) {
            bsp_lapic_id = lapic_read(LAPIC_REG_ID) >> 24;
        } else {
            bsp_lapic_id = cpuid(1, 0, &eax, &ebx, &ecx, &edx) ? ebx >> 24 : 0;
        }
        mp_info->lapic_id = bsp_lapic_id;
#elif defined(__aarch64__)
        asm volatile ("mrs %0, mpidr_el1" : "=r"(bsp_mpidr));
        // The affinity fields alone, as PROTOCOL.md has it.
        bsp_mpidr &= 0xff00ffffff;
        mp_info->mpidr = bsp_mpidr;
#elif defined(__riscv)
        mp_info->hartid = bsp_hartid;
#elif defined(__loongarch64)
        bsp_phys_id = csr_read32(0x20); // CSR.CPUID
        mp_info->phys_id = bsp_phys_id;
#else
#error Unknown architecture
#endif
    }

    for (size_t i = 0; i < cpu_count; i++) {
#if defined(__x86_64__) || defined(__i386__)
        if (mp_info[i].lapic_id == bsp_lapic_id) {
            continue;
        }
#elif defined(__aarch64__)
        if (mp_info[i].mpidr == bsp_mpidr) {
            continue;
        }
#elif defined(__riscv)
        if (mp_info[i].hartid == bsp_hartid) {
            continue;
        }
#elif defined(__loongarch64)
        if (mp_info[i].phys_id == bsp_phys_id) {
            continue;
        }
#else
#error Unknown architecture
#endif

        void *cpu_stack = ext_mem_alloc(stack_size) + stack_size;
        mp_info[i].reserved = reported_addr(cpu_stack);
    }

    struct limine_mp_response *mp_response =
        ext_mem_alloc(sizeof(struct limine_mp_response));

#if defined(__x86_64__) || defined(__i386__)
    mp_response->flags |= x2apic_enabled ? LIMINE_MP_RESPONSE_X86_64_X2APIC : 0;
    mp_response->bsp_lapic_id = bsp_lapic_id;
#elif defined(__aarch64__)
    mp_response->bsp_mpidr = bsp_mpidr;
#elif defined(__riscv)
    mp_response->bsp_hartid = bsp_hartid;
#elif defined(__loongarch64)
    mp_response->bsp_phys_id = bsp_phys_id;
#else
#error Unknown architecture
#endif

    uint64_t *mp_list = ext_mem_alloc_counted(cpu_count, sizeof(uint64_t));
    for (size_t i = 0; i < cpu_count; i++) {
        mp_list[i] = reported_addr(&mp_info[i]);
    }

    mp_response->cpu_count = cpu_count;
    mp_response->cpus = reported_addr(mp_list);

    mp_request->response = reported_addr(mp_response);
FEAT_END

#if defined(__x86_64__) || defined(__i386__)
    // If there was no MP request, the kernel has no way to tell us it supports
    // x2APIC. Try to disable it as a courtesy, but do not panic if we cannot
    // since the kernel may be able to deal with it itself.
    if (!have_request(LIMINE_MP_REQUEST_ID)
     && (rdmsr(0x1b) & (1 << 10))) {
        if (x2apic_disable()) {
            printv("limine: Firmware had x2APIC enabled, reverted to xAPIC mode\n");
        } else {
            printv("limine: Firmware has x2APIC enabled and it could not be disabled\n");
        }
    }
#endif

#if defined(__riscv)
    // RISC-V BSP Hart ID
FEAT_START
    struct limine_riscv_bsp_hartid_request *bsp_request = get_request(bsp_request, LIMINE_RISCV_BSP_HARTID_REQUEST_ID);
    if (bsp_request == NULL) {
        break;
    }
    struct limine_riscv_bsp_hartid_response *bsp_response = ext_mem_alloc(sizeof(struct limine_riscv_bsp_hartid_response));
    bsp_response->bsp_hartid = bsp_hartid;
    bsp_request->response = reported_addr(bsp_response);
FEAT_END
#endif

    // Memmap
FEAT_START
    struct limine_memmap_request *memmap_request = get_request(memmap_request, LIMINE_MEMMAP_REQUEST_ID);
    struct limine_memmap_response *memmap_response;
    struct limine_memmap_entry *_memmap;
    uint64_t *memmap_list;

    if (memmap_request != NULL) {
        memmap_response = ext_mem_alloc(sizeof(struct limine_memmap_response));
        _memmap = ext_mem_alloc(sizeof(struct limine_memmap_entry) * MEMMAP_MAX);
        memmap_list = ext_mem_alloc_counted(MEMMAP_MAX, sizeof(uint64_t));
    }

    size_t mmap_entries;
    struct memmap_entry *mmap = get_memmap(&mmap_entries);

    if (memmap_request == NULL) {
        break; // next feature
    }

    if (mmap_entries > MEMMAP_MAX) {
        panic(false, "limine: Too many memmap entries");
    }

    for (size_t i = 0; i < mmap_entries; i++) {
        _memmap[i].base = mmap[i].base;
        _memmap[i].length = mmap[i].length;

        switch (mmap[i].type) {
            case MEMMAP_USABLE:
                _memmap[i].type = LIMINE_MEMMAP_USABLE;
                break;
            case MEMMAP_RESERVED_MAPPED:
                _memmap[i].type = LIMINE_MEMMAP_RESERVED_MAPPED;
                break;
            case MEMMAP_ACPI_RECLAIMABLE:
                _memmap[i].type = LIMINE_MEMMAP_ACPI_RECLAIMABLE;
                break;
            case MEMMAP_ACPI_NVS:
                _memmap[i].type = LIMINE_MEMMAP_ACPI_NVS;
                break;
            case MEMMAP_BAD_MEMORY:
                _memmap[i].type = LIMINE_MEMMAP_BAD_MEMORY;
                break;
            case MEMMAP_BOOTLOADER_RECLAIMABLE:
                _memmap[i].type = LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE;
                break;
            case MEMMAP_KERNEL_AND_MODULES:
                _memmap[i].type = LIMINE_MEMMAP_EXECUTABLE_AND_MODULES;
                break;
            case MEMMAP_FRAMEBUFFER:
                _memmap[i].type = LIMINE_MEMMAP_FRAMEBUFFER;
                break;
            default:
            case MEMMAP_RESERVED:
                _memmap[i].type = LIMINE_MEMMAP_RESERVED;
                break;
        }
    }

    for (size_t i = 0; i < mmap_entries; i++) {
        memmap_list[i] = reported_addr(&_memmap[i]);
    }

    memmap_response->entry_count = mmap_entries;
    memmap_response->entries = reported_addr(memmap_list);

    memmap_request->response = reported_addr(memmap_response);
FEAT_END

#if defined(__x86_64__) || defined(__i386__)
#if defined(BIOS)
    // If we're going 64, we might as well call this BIOS interrupt
    // to tell the BIOS that we are entering Long Mode, since it is in
    // the specification.
    struct rm_regs r = {0};
    r.eax = 0xec00;
    r.ebx = 0x02;   // Long mode only
    rm_int(0x15, &r, &r);
#endif

    if (!keep_iommu) {
        iommu_disable_all();
    }

    pic_mask_all();
    io_apic_mask_all(base_revision >= 5);

    if (base_revision >= 5 && lapic_check()) {
        lapic_configure_bsp();
    }

    irq_flush_type = IRQ_PIC_APIC_FLUSH;

    uint64_t reported_stack = reported_addr(stack);

#if defined(UEFI) && defined(__x86_64__)
    void *spinup_fn = spinup_tramp_low(limine_spinup_32);
#else
    void *spinup_fn = limine_spinup_32;
#endif

    if (perf_response != NULL) {
        perf_response->exec_usec = rdtsc_usec();
    }

    bool msrs_set = false;
#if defined(UEFI) && defined(__x86_64__)
    // What the host emulates needs the firmware's exception handlers, which
    // common_spinup() drops.
    if (cc_state_protected()) {
        flush_irqs();
        irq_flush_type = IRQ_NO_FLUSH;
        // The PAT and EFER of limine_spinup_32
        wrmsr(0x277, 0x010500070406);
        wrmsr(0xc0000080, 1 << 10 | 1 << 8 | (nx_available ? 1 << 11 : 0));
        msrs_set = true;
    }
#endif

    common_spinup(
        spinup_fn, 12,
        paging_mode, (uint32_t)(uintptr_t)pagemap.top_level,
        (uint32_t)entry_point, (uint32_t)(entry_point >> 32),
        (uint32_t)reported_stack, (uint32_t)(reported_stack >> 32),
        (uint32_t)(uintptr_t)local_gdt, nx_available,
        (uint32_t)direct_map_offset, (uint32_t)(direct_map_offset >> 32),
        (uint32_t)base_revision, msrs_set
    );
#elif defined(__aarch64__)
    vmm_assert_4k_pages();

    uint64_t reported_stack = reported_addr(stack);

    if (perf_response != NULL) {
        perf_response->exec_usec = rdtsc_usec();
    }

    if (want_el2) {
        enter_in_el2(entry_point, reported_stack, LIMINE_SCTLR, LIMINE_MAIR(fb_attr), LIMINE_TCR(tsz, pa, ds),
                     make_ttbr(pagemap, 0),
                     make_ttbr(pagemap, 1),
                     direct_map_offset);
    } else {
        enter_in_el1(entry_point, reported_stack, LIMINE_SCTLR, LIMINE_MAIR(fb_attr), LIMINE_TCR(tsz, pa, ds),
                     make_ttbr(pagemap, 0),
                     make_ttbr(pagemap, 1),
                     direct_map_offset);
    }
#elif defined(__riscv)
    uint64_t reported_stack = reported_addr(stack);
    uint64_t satp = make_satp(pagemap.paging_mode, pagemap.top_level);

    if (perf_response != NULL) {
        perf_response->exec_usec = rdtsc_usec();
    }

    riscv_spinup(entry_point, reported_stack, satp, direct_map_offset);
#elif defined(__loongarch64)
    uint64_t reported_stack = reported_addr(stack);

    if (perf_response != NULL) {
        perf_response->exec_usec = rdtsc_usec();
    }

    loongarch_spinup(entry_point, reported_stack, (uint64_t)pagemap.pgd[0], (uint64_t)pagemap.pgd[1],
                     direct_map_offset);
#else
#error Unknown architecture
#endif
}
