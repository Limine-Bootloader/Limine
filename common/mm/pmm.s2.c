#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <mm/efi_pt.h>
#include <mm/pmm.h>
#include <sys/cc.h>
#include <sys/cpu.h>
#include <sys/e820.h>
#include <lib/acpi.h>
#include <lib/fdt.h>
#include <lib/misc.h>
#include <lib/libc.h>
#include <lib/print.h>
#if defined(UEFI)
#  include <efi.h>
#endif

#define PAGE_SIZE   4096

#if defined(BIOS)
extern symbol bss_end;
#endif

bool allocations_disallowed = true;

uint32_t pmm_kept_memory_type = MEMMAP_RESERVED;

struct reserved_range {
    uint64_t base;
    uint64_t top;
};

#define RESERVED_RANGES_PER_PAGE ((size_t)(4096 / sizeof(struct reserved_range)))

static struct reserved_range *reserved_ranges = NULL;
static size_t reserved_ranges_count = 0;

static void reserve_again(uint64_t base, uint64_t top);

#if defined(BIOS)
static uint64_t rom_memory_base = 0;
static uint64_t rom_memory_length = 0;

// Option ROMs and PXE stacks take memory below the EBDA too, and lower 40:13h
// for it (PXE 2.1, 4.4.6), whatever E820 says.
static void reserve_rom_memory(uint64_t loader_top, bool booted_from_pxe) {
    uint64_t free_base_memory = (uint64_t)mminw(0x413) * 1024;

    // The BIOS gives no size, which leaves the EBDA to go by.
    if (free_base_memory == 0) {
        return;
    }

    if (free_base_memory < loader_top) {
        panic(
            false, "The BIOS reports %uKiB of free base memory, %uKiB are needed",
            (uint32_t)(free_base_memory / 1024), (uint32_t)(loader_top / 1024)
        );
    }

    uint64_t base = ALIGN_DOWN(free_base_memory, 4096);
    uint64_t top = ALIGN_DOWN((uint64_t)EBDA, 4096);

    // E820 may leave out part of it itself, so what is usable is sought.
    for (size_t i = 0; i < memmap_entries; i++) {
        uint64_t entry_top = CHECKED_ADD(memmap[i].base, memmap[i].length, continue);
        uint64_t piece_base = MAX(base, memmap[i].base);
        uint64_t piece_top = MIN(top, entry_top);

        if (memmap[i].type != MEMMAP_USABLE || piece_base >= piece_top) {
            continue;
        }

        memmap_alloc_range(
            piece_base, piece_top - piece_base, MEMMAP_RESERVED, MEMMAP_USABLE, true, false, false
        );
        // A PXE boot loads through a stack that runs from there.
        if (piece_base == base && !booted_from_pxe) {
            rom_memory_base = piece_base;
            rom_memory_length = piece_top - piece_base;
        }

        // This moves entries, so start over.
        i = (size_t)-1;
    }
}
#endif

void *conv_mem_alloc(uint64_t count) {
    static uint64_t base = 4096;

    if (allocations_disallowed)
        panic(false, "Memory allocations disallowed");

    if (count == 0) {
        count = 1;
    }

    count = ALIGN_UP(count, 4096, panic(false, "Alignment overflow"));

    for (;;) {
        if (base + count > 0x100000) {
#if defined(BIOS)
            // Nothing else is left, and the ROM may be done with its memory.
            if (rom_memory_length != 0) {
                memmap_alloc_range(
                    rom_memory_base, rom_memory_length, MEMMAP_USABLE, MEMMAP_RESERVED, true,
                    false, false
                );
                reserve_again(rom_memory_base, rom_memory_base + rom_memory_length);
                base = rom_memory_base;
                rom_memory_length = 0;
                continue;
            }
#endif
            panic(false, "Conventional memory allocation failed");
        }

        // Some BIOSes fail a disk transfer that crosses a 64KiB boundary (Ralf
        // Brown's Interrupt List 61, INT 13h error 09h).
        if (count <= 0x10000 && base / 0x10000 != (base + count - 1) / 0x10000) {
            base = ALIGN_UP(base, 0x10000, panic(false, "Alignment overflow"));
            continue;
        }

        if (memmap_alloc_range(base, count, MEMMAP_BOOTLOADER_RECLAIMABLE, MEMMAP_USABLE, false, false, false)) {
            void *ret = (void *)(uintptr_t)base;
            // Zero out allocated space
            memset(ret, 0, count);
            base += count;

            pmm_sanitise_entries(memmap, &memmap_entries, false);

            return ret;
        }

        base += 4096;
    }
}

#if defined(BIOS)
#define memmap_max_entries ((size_t)512)

struct memmap_entry memmap[memmap_max_entries];
size_t memmap_entries = 0;
#endif

#if defined(UEFI)
static size_t memmap_max_entries;

struct memmap_entry *memmap;
size_t memmap_entries = 0;

// Its usable entries are what we claimed from the firmware, which stays
// claimed when a return to the menu rolls the rest of our state back.
no_unwind struct memmap_entry *untouched_memmap = NULL;
no_unwind size_t untouched_memmap_entries = 0;
#endif

static const char *memmap_type(uint32_t type) {
    switch (type) {
        case MEMMAP_USABLE:
            return "Usable RAM";
        case MEMMAP_RESERVED:
            return "Reserved";
        case MEMMAP_RESERVED_MAPPED:
            return "Reserved (Mapped)";
        case MEMMAP_ACPI_RECLAIMABLE:
            return "ACPI reclaimable";
        case MEMMAP_ACPI_NVS:
            return "ACPI NVS";
        case MEMMAP_BAD_MEMORY:
            return "Bad memory";
        case MEMMAP_FRAMEBUFFER:
            return "Framebuffer";
        case MEMMAP_BOOTLOADER_RECLAIMABLE:
            return "Bootloader reclaimable";
        case MEMMAP_KERNEL_AND_MODULES:
            return "Kernel/Modules";
        case MEMMAP_EFI_RECLAIMABLE:
            return "EFI reclaimable";
        default:
            return "???";
    }
}

void print_memmap(struct memmap_entry *mm, size_t size) {
    for (size_t i = 0; i < size; i++) {
        print("[%X -> %X] : %X  <%s (%x)>\n",
              mm[i].base,
              mm[i].base + mm[i].length,
              mm[i].length,
              memmap_type(mm[i].type), mm[i].type);
    }
}

static bool align_entry(uint64_t *base, uint64_t *length) {
    if (*length < PAGE_SIZE)
        return false;

    uint64_t orig_base = *base;

    *base = ALIGN_UP(*base, PAGE_SIZE, return false);

    *length -= (*base - orig_base);
    *length =  ALIGN_DOWN(*length, PAGE_SIZE);

    if (*length == 0)
        return false;

    return true;
}

#if defined(BIOS)
bool pmm_sanitiser_keep_first_page = false;
#else
bool pmm_sanitiser_keep_first_page = true;
#endif

void pmm_sanitise_entries(struct memmap_entry *m, size_t *_count, bool align_entries) {
    size_t count = *_count;

    for (size_t i = 0; i < count; i++) {
        if (m[i].type != MEMMAP_USABLE)
            continue;

        // Check if the entry overlaps other entries
        for (size_t j = 0; j < count; j++) {
            if (j == i)
                continue;

            uint64_t base   = m[i].base;
            uint64_t length = m[i].length;
            uint64_t top    = CHECKED_ADD(base, length, goto del_mm0);

            uint64_t res_base   = m[j].base;
            uint64_t res_length = m[j].length;
            uint64_t res_top    = CHECKED_ADD(res_base, res_length, continue);

            // An empty entry overlaps nothing: split against one, a usable
            // entry reproduces itself and the walk never settles.
            if (res_length == 0) {
                continue;
            }

            // Another entry fully contains the usable entry
            if (res_base <= base && res_top >= top) {
                m[i].base   = top;
                m[i].length = 0;
                break;
            }

            if ( (res_base >= base && res_base < top)
              && (res_top  >= base && res_top  < top) ) {
                if (count >= memmap_max_entries) {
                    panic(false, "Memory map exhausted.");
                }

                m[count] = m[i];
                m[count].base = res_top;
                m[count].length = top - res_top;
                count++;

                top = res_base;
            }

            if (res_base >= base && res_base < top) {
                top = res_base;
            }

            if (res_top  >= base && res_top  < top) {
                base = res_top;
            }

            m[i].base   = base;
            m[i].length = top - base;
        }

        if (!m[i].length
         || (align_entries && !align_entry(&m[i].base, &m[i].length))) {
del_mm0:
            // Remove i from memmap
            if (i < count - 1) {
                m[i] = m[count - 1];
            }
            count--; i = (size_t)-1; // restart outer loop
        }
    }

    // Remove 0 length entries (any type) and clip usable entries below 0x1000
    for (size_t i = 0; i < count; i++) {
        if (m[i].type == MEMMAP_USABLE
         && !pmm_sanitiser_keep_first_page && m[i].base < 0x1000) {
            uint64_t entry_top = CHECKED_ADD(m[i].base, m[i].length, goto del_mm1);
            if (entry_top <= 0x1000) {
                goto del_mm1;
            }

            m[i].length -= 0x1000 - m[i].base;
            m[i].base = 0x1000;
        }

        if (m[i].length == 0) {
del_mm1:
            // Remove i from memmap
            if (i < count - 1) {
                m[i] = m[count - 1];
            }
            count--; i--;
        }
    }

    // Sort the entries
    for (size_t p = 0; p + 1 < count; p++) {
        uint64_t min = m[p].base;
        size_t min_index = p;
        for (size_t i = p; i < count; i++) {
            if (m[i].base < min) {
                min = m[i].base;
                min_index = i;
            }
        }
        struct memmap_entry min_e = m[min_index];
        m[min_index] = m[p];
        m[p] = min_e;
    }

    // Merge contiguous bootloader-reclaimable, reserved (mapped),
    // kernel/modules, usable, and EFI reclaimable entries, the last of which
    // the firmware's map resolves by address, whatever their bounds.
    for (size_t i = 0; i + 1 < count; i++) {
        if (m[i].type != MEMMAP_BOOTLOADER_RECLAIMABLE
         && m[i].type != MEMMAP_RESERVED_MAPPED
         && m[i].type != MEMMAP_KERNEL_AND_MODULES
         && m[i].type != MEMMAP_USABLE
         && m[i].type != MEMMAP_EFI_RECLAIMABLE)
            continue;

        uint64_t merge_top = CHECKED_ADD(m[i].base, m[i].length, continue);
        if (m[i+1].type == m[i].type
         && m[i+1].base == merge_top) {
            m[i].length = CHECKED_ADD(m[i].length, m[i+1].length, continue);

            // Eradicate from memmap
            for (size_t j = i + 2; j < count; j++) {
                m[j - 1] = m[j];
            }
            count--;
            i--;
        }
    }

    *_count = count;
}

#if defined(UEFI)
static void pmm_reclaim_uefi_mem(struct memmap_entry *m, size_t *_count, bool raw);
#endif

struct memmap_entry *get_memmap(size_t *entries) {
#if defined(UEFI)
    if (efi_boot_services_exited == false) {
        panic(true, "get_memmap called whilst in boot services");
    }

    pmm_reclaim_uefi_mem(memmap, &memmap_entries, false);
#endif

    pmm_sanitise_entries(memmap, &memmap_entries, true);

    *entries = memmap_entries;

    allocations_disallowed = true;

    return memmap;
}

#if defined(BIOS)
void init_memmap(bool booted_from_pxe) {
    for (size_t i = 0; i < e820_entries; i++) {
        if (memmap_entries == memmap_max_entries) {
            panic(false, "Memory map exhausted.");
        }

        memmap[memmap_entries] = e820_map[i];

        uint64_t top = CHECKED_ADD(memmap[memmap_entries].base, memmap[memmap_entries].length, continue);

        if (memmap[memmap_entries].type == MEMMAP_USABLE) {
            if (memmap[memmap_entries].base >= EBDA && memmap[memmap_entries].base < 0x100000) {
                if (top <= 0x100000)
                    continue;

                memmap[memmap_entries].length -= 0x100000 - memmap[memmap_entries].base;
                memmap[memmap_entries].base = 0x100000;
            }

            if (top > EBDA && top <= 0x100000) {
                memmap[memmap_entries].length -= top - EBDA;
            }
        }

        memmap_entries++;
    }

    // E820 entries need not be whole pages, but allocations from them are.
    pmm_sanitise_entries(memmap, &memmap_entries, true);

    // Allocate bootloader itself
    uint64_t loader_top = ALIGN_UP((uintptr_t)bss_end, 4096, panic(false, "Alignment overflow"));
    memmap_alloc_range(
        4096, loader_top - 4096, MEMMAP_BOOTLOADER_RECLAIMABLE, 0, true, false, false
    );

    reserve_rom_memory(loader_top, booted_from_pxe);

    pmm_sanitise_entries(memmap, &memmap_entries, false);

    allocations_disallowed = false;
}
#endif

#if defined(UEFI)
static struct memmap_entry *recl;

// Some UEFI implementations cannot handle allocations spanning a large
// fraction of physical memory. Reduce the request cap no lower than 64MiB,
// and use 1MiB requests only to recover a failed chunk.
#define UEFI_ALLOC_MAX_PAGES ((size_t)(0x40000000 / PAGE_SIZE))
#define UEFI_ALLOC_MIN_PAGES ((size_t)(0x04000000 / PAGE_SIZE))
#define UEFI_ALLOC_FALLBACK_PAGES ((size_t)(0x00100000 / PAGE_SIZE))

static size_t uefi_alloc_chunk_pages = UEFI_ALLOC_MAX_PAGES;

static void pmm_mark_uefi_pages_unclaimed(efi_physical_address base,
    size_t page_count) {
    // Not through memmap_alloc_range(), which would claim it.
    memmap_alloc_range_in(memmap, &memmap_entries, base, (uint64_t)page_count * PAGE_SIZE,
                          MEMMAP_EFI_RECLAIMABLE, MEMMAP_USABLE, true, false, false);
}

static void pmm_claim_uefi_pages_fallback(efi_physical_address base,
    size_t page_count, size_t step_pages) {
    efi_physical_address failed_base = 0;
    size_t failed_pages = 0;

    while (page_count != 0) {
        size_t chunk_pages = MIN(page_count, step_pages);
        efi_physical_address alloc_base = base;
        efi_status status = gBS->allocate_pages(EFI_ALLOCATE_ADDRESS,
                                               EFI_LOADER_CODE,
                                               chunk_pages,
                                               &alloc_base);

        if (status && chunk_pages > 1) {
            // One refused page must not cost the whole chunk.
            pmm_claim_uefi_pages_fallback(base, chunk_pages, 1);
        } else if (status) {
            if (failed_pages == 0) {
                failed_base = base;
            }
            failed_pages += chunk_pages;
        } else if (failed_pages != 0) {
            pmm_mark_uefi_pages_unclaimed(failed_base, failed_pages);
            failed_pages = 0;
        }

        base += (uint64_t)chunk_pages * PAGE_SIZE;
        page_count -= chunk_pages;
    }

    if (failed_pages != 0) {
        pmm_mark_uefi_pages_unclaimed(failed_base, failed_pages);
    }
}

static void pmm_claim_uefi_pages(efi_physical_address base, size_t page_count) {
    while (page_count != 0) {
        size_t chunk_pages = MIN(page_count, uefi_alloc_chunk_pages);
        efi_physical_address alloc_base = base;
        efi_status status = gBS->allocate_pages(EFI_ALLOCATE_ADDRESS,
                                               EFI_LOADER_CODE,
                                               chunk_pages,
                                               &alloc_base);

        if (status && chunk_pages > UEFI_ALLOC_MIN_PAGES) {
            size_t new_chunk_pages = MAX(chunk_pages / 2, UEFI_ALLOC_MIN_PAGES);
            uefi_alloc_chunk_pages = MIN(uefi_alloc_chunk_pages,
                                         new_chunk_pages);
            continue;
        }

        if (status) {
            pmm_claim_uefi_pages_fallback(base, chunk_pages,
                                          UEFI_ALLOC_FALLBACK_PAGES);
        }

        base += (uint64_t)chunk_pages * PAGE_SIZE;
        page_count -= chunk_pages;
    }
}

// Memory above this is claimed only as it is allocated, as chainloading hands
// back all we claimed, and firmware may clear each page it gets back. On x86,
// executables load at fixed addresses, and the SMP trampoline below 1MiB.
#if defined(__x86_64__) || defined(__i386__)
#define CLAIMED_UP_FRONT_TOP ((uint64_t)0x100000000)
#else
#define CLAIMED_UP_FRONT_TOP ((uint64_t)0)
#endif

no_unwind static bool claim_on_demand = false;

void pmm_release_uefi_image_space(uint64_t needed) {
    // LoadImage() needs contiguous pages. Only give back memory we claimed up
    // front and have not put to use since.
    needed = ALIGN_UP(needed, PAGE_SIZE, return);
    uint64_t base = 0;
    uint64_t length = 0;
    for (size_t i = 0; i < untouched_memmap_entries; i++) {
        const struct memmap_entry *owned = &untouched_memmap[i];
        if (owned->type != MEMMAP_USABLE || owned->length <= length) {
            continue;
        }
        uint64_t top = CHECKED_ADD(owned->base, owned->length, continue);
        if (top > CLAIMED_UP_FRONT_TOP) {
            continue;
        }

        for (size_t j = 0; j < memmap_entries; j++) {
            if (memmap[j].type != MEMMAP_USABLE || memmap[j].length <= length) {
                continue;
            }
            uint64_t start = MAX(owned->base, memmap[j].base);
            uint64_t end = MIN(top, CHECKED_ADD(memmap[j].base, memmap[j].length, continue));
            if (start >= end) {
                continue;
            }
            uint64_t size = end - start;
            if (align_entry(&start, &size) && size > length) {
                base = start;
                length = size;
            }
        }
    }

    if (length > needed) {
        base += length - needed;
        length = needed;
    }
    if (length == 0 || gBS->free_pages(base, length / PAGE_SIZE) != EFI_SUCCESS) {
        return;
    }

    // The firmware may keep pages after UnloadImage(). Claim them as needed,
    // even on IA-32.
    memmap_alloc_range_in(
        untouched_memmap, &untouched_memmap_entries, base, length, MEMMAP_EFI_RECLAIMABLE,
        MEMMAP_USABLE, true, false, false
    );
    claim_on_demand = true;
}

static bool pmm_first_unclaimed(
    uint64_t base,
    uint64_t top,
    uint64_t *run_base,
    uint64_t *run_top
) {
    for (uint64_t cur = base; cur < top; ) {
        uint64_t next = top;
        bool claimed = false;

        for (size_t i = 0; i < untouched_memmap_entries; i++) {
            uint64_t entry_base = untouched_memmap[i].base;
            uint64_t entry_top = CHECKED_ADD(entry_base, untouched_memmap[i].length, continue);

            if (cur >= entry_base && cur < entry_top) {
                claimed = untouched_memmap[i].type == MEMMAP_USABLE;
                next = MIN(entry_top, top);
                break;
            }
            if (entry_base > cur && entry_base < next) {
                next = entry_base;
            }
        }

        if (!claimed) {
            *run_base = cur;
            *run_top = next;
            return true;
        }

        cur = next;
    }

    return false;
}

// Kept through a return to the menu, which would roll back a pointer to it.
static no_unwind struct efi_memory_descriptor *refreshed_mmap = NULL;
static no_unwind size_t refreshed_mmap_alloc = 0;

static void pmm_import_firmware_allocations(uint64_t base, uint64_t top) {
    bool imported = false;

    for (size_t tries = 0; tries < 8; tries++) {
        size_t mmap_size = refreshed_mmap_alloc;
        size_t mmap_key;
        size_t desc_size;
        uint32_t desc_ver;
        efi_status status = gBS->get_memory_map(
            &mmap_size, refreshed_mmap, &mmap_key, &desc_size, &desc_ver
        );

        if (status == EFI_BUFFER_TOO_SMALL) {
            if (refreshed_mmap != NULL) {
                gBS->free_pool(refreshed_mmap);
                refreshed_mmap = NULL;
                refreshed_mmap_alloc = 0;
            }

            // With slack for what allocating it adds to the map.
            size_t alloc = CHECKED_ADD(mmap_size, (size_t)4096, break);
            status = gBS->allocate_pool(EFI_LOADER_DATA, alloc, (void **)&refreshed_mmap);
            if (status != EFI_SUCCESS) {
                refreshed_mmap = NULL;
                break;
            }
            refreshed_mmap_alloc = alloc;
            continue;
        }

        // The walk strides by this call's descriptor size.
        if (status != EFI_SUCCESS || desc_size < sizeof(struct efi_memory_descriptor)) {
            break;
        }

        for (size_t i = 0; i < mmap_size / desc_size; i++) {
            struct efi_memory_descriptor *entry = (void *)refreshed_mmap + i * desc_size;

            if (entry->type == EFI_CONVENTIONAL_MEMORY) {
                continue;
            }

            uint64_t length = CHECKED_MUL(entry->number_of_pages, PAGE_SIZE, continue);
            uint64_t entry_top = CHECKED_ADD(entry->physical_start, length, continue);
            uint64_t held_base = MAX(entry->physical_start, base);
            uint64_t held_top = MIN(entry_top, top);

            if (held_base >= held_top) {
                continue;
            }

            bool held = memmap_alloc_range_in(
                memmap, &memmap_entries, held_base, held_top - held_base,
                MEMMAP_EFI_RECLAIMABLE, MEMMAP_USABLE, false, false, false
            );
            imported = imported || held;
        }

        break;
    }

    // A refusal the map does not account for is not risked twice.
    if (!imported) {
        memmap_alloc_range_in(
            memmap, &memmap_entries, base, top - base, MEMMAP_EFI_RECLAIMABLE,
            MEMMAP_USABLE, true, false, false
        );
    }
}

// A part the firmware refuses is left to it in our map, for the caller to look
// elsewhere.
static bool pmm_claim_range(uint64_t base, uint64_t top) {
    uint64_t run_base, run_top;

    while (pmm_first_unclaimed(base, top, &run_base, &run_top)) {
        uint64_t run_pages = (run_top - run_base) / PAGE_SIZE;
        size_t pages = (size_t)MIN(run_pages, (uint64_t)uefi_alloc_chunk_pages);
        efi_physical_address alloc_base = run_base;
        efi_status status = gBS->allocate_pages(
            EFI_ALLOCATE_ADDRESS, EFI_LOADER_CODE, pages, &alloc_base
        );

        if (status != EFI_SUCCESS && pages > UEFI_ALLOC_MIN_PAGES) {
            size_t new_chunk_pages = MAX(pages / 2, UEFI_ALLOC_MIN_PAGES);
            uefi_alloc_chunk_pages = MIN(uefi_alloc_chunk_pages, new_chunk_pages);
            continue;
        }

        uint64_t length = (uint64_t)pages * PAGE_SIZE;

        if (status != EFI_SUCCESS) {
            pmm_import_firmware_allocations(run_base, run_base + length);
            return false;
        }

        memmap_alloc_range_in(
            untouched_memmap, &untouched_memmap_entries, run_base, length, MEMMAP_USABLE, 0,
            true, false, true
        );
    }

    return true;
}

#if !defined(__i386__)
static void pmm_disown_from(uint64_t top) {
    // From the top down, as retyping part of an entry leaves the entries below
    // it where they are.
    for (size_t i = untouched_memmap_entries; i-- > 0; ) {
        if (untouched_memmap[i].type != MEMMAP_USABLE) {
            continue;
        }

        uint64_t base = MAX(untouched_memmap[i].base, top);
        uint64_t end = CHECKED_ADD(
            untouched_memmap[i].base, untouched_memmap[i].length, continue
        );
        if (base >= end) {
            continue;
        }

        memmap_alloc_range_in(
            untouched_memmap, &untouched_memmap_entries, base, end - base,
            MEMMAP_EFI_RECLAIMABLE, MEMMAP_USABLE, true, false, false
        );
    }
}
#endif

void pmm_leave_firmware_allocations(void) {
    if (!claim_on_demand) {
        return;
    }

    size_t entry_count = efi_mmap_size / efi_desc_size;

    for (size_t i = 0; i < entry_count; i++) {
        struct efi_memory_descriptor *entry = (void *)efi_mmap + i * efi_desc_size;

        // What we claimed, the final map shows as conventional memory.
        if (entry->type == EFI_CONVENTIONAL_MEMORY) {
            continue;
        }

        uint64_t length = CHECKED_MUL(entry->number_of_pages, PAGE_SIZE, continue);
        uint64_t entry_top = CHECKED_ADD(entry->physical_start, length, continue);

        // As in pmm_disown_from().
        for (size_t j = memmap_entries; j-- > 0; ) {
            if (memmap[j].type != MEMMAP_USABLE) {
                continue;
            }

            uint64_t usable_top = CHECKED_ADD(memmap[j].base, memmap[j].length, continue);
            uint64_t held_base = MAX(memmap[j].base, entry->physical_start);
            uint64_t held_top = MIN(usable_top, entry_top);
            if (held_base >= held_top) {
                continue;
            }

            memmap_alloc_range_in(
                memmap, &memmap_entries, held_base, held_top - held_base,
                MEMMAP_EFI_RECLAIMABLE, MEMMAP_USABLE, true, false, false
            );
        }
    }
}

#if defined(__x86_64__)
bool pmm_give_to_firmware(void *ptr, uint64_t length, uint32_t type) {
    efi_physical_address base = (uintptr_t)ptr;
    size_t pages = (size_t)(length / PAGE_SIZE);

    if (gBS->free_pages(base, pages) != EFI_SUCCESS) {
        return false;
    }

    memmap_alloc_range_in(
        untouched_memmap, &untouched_memmap_entries, base, length, MEMMAP_EFI_RECLAIMABLE,
        MEMMAP_USABLE, true, false, false
    );
    memmap_alloc_range_in(
        memmap, &memmap_entries, base, length, MEMMAP_RESERVED, MEMMAP_BOOTLOADER_RECLAIMABLE,
        true, false, false
    );

    efi_status status = gBS->allocate_pages(EFI_ALLOCATE_ADDRESS, type, pages, &base);
    return status == EFI_SUCCESS;
}
#endif

// Some firmware, edk2 for RISC-V among it, describes part of the stack it runs
// us on as conventional memory. Claimed, it would be freed back before
// chainloading and the firmware would clobber live frames, so the 128KiB of
// stack UEFI 2.11 section 2.3 guarantees below ours, and frames above it,
// stay the firmware's.
static void pmm_spare_firmware_stack(void) {
    uint64_t sp = (uintptr_t)__builtin_frame_address(0);
    uint64_t bottom = sp > 0x20000 ? ALIGN_DOWN(sp - 0x20000, PAGE_SIZE) : 0;
    uint64_t top = CHECKED_ADD(ALIGN_DOWN(sp, PAGE_SIZE), 0x10000, return);

    bool carved;
    do {
        carved = false;
        for (size_t i = 0; i < memmap_entries; i++) {
            if (memmap[i].type != MEMMAP_USABLE) {
                continue;
            }

            uint64_t base = MAX(memmap[i].base, bottom);
            uint64_t end = MIN(CHECKED_ADD(memmap[i].base, memmap[i].length, continue), top);
            if (base >= end) {
                continue;
            }

            memmap_alloc_range(base, end - base, MEMMAP_EFI_RECLAIMABLE, MEMMAP_USABLE, true, false, false);
            carved = true;
            break;
        }
    } while (carved);
}

// UEFI 2.11 section 7.2.3. No cacheability attribute at all says nothing about
// write-back.
static uint32_t conventional_memmap_type(uint64_t attribute) {
    uint64_t cacheability = EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT
                          | EFI_MEMORY_WB | EFI_MEMORY_UCE;

    if ((attribute & EFI_MEMORY_SP) != 0
     || ((attribute & cacheability) != 0 && (attribute & EFI_MEMORY_WB) == 0)) {
        return MEMMAP_RESERVED;
    }

    return MEMMAP_USABLE;
}

void init_memmap(void) {
    efi_status status;

    struct efi_memory_descriptor tmp_mmap[1];
    efi_mmap_size = sizeof(tmp_mmap);
    size_t mmap_key = 0;

    gBS->get_memory_map(&efi_mmap_size, tmp_mmap, &mmap_key, &efi_desc_size, &efi_desc_ver);

    // EFI_BUFFER_TOO_SMALL promises only MemoryMapSize, so the descriptor size
    // this call reports has to be checked before it is divided by.
    if (efi_desc_size < sizeof(struct efi_memory_descriptor)) {
        goto fail;
    }

    memmap_max_entries = (efi_mmap_size / efi_desc_size) + 512;

    efi_mmap_size += 4096;

    status = gBS->allocate_pool(EFI_LOADER_DATA, efi_mmap_size, (void **)&efi_mmap);
    if (status) {
        goto fail;
    }

    size_t memmap_alloc_size = CHECKED_MUL(memmap_max_entries, sizeof(struct memmap_entry), goto fail);

    status = gBS->allocate_pool(EFI_LOADER_DATA, memmap_alloc_size, (void **)&memmap);
    if (status) {
        gBS->free_pool(efi_mmap);
        goto fail;
    }

    status = gBS->allocate_pool(EFI_LOADER_DATA, memmap_alloc_size, (void **)&untouched_memmap);
    if (status) {
        gBS->free_pool(efi_mmap);
        gBS->free_pool(memmap);
        goto fail;
    }

    status = gBS->get_memory_map(
        &efi_mmap_size, efi_mmap, &mmap_key, &efi_desc_size, &efi_desc_ver
    );

    // GetMemoryMap() reports a descriptor size per call, and it is this one the
    // walk below strides by.
    if (status || efi_desc_size < sizeof(struct efi_memory_descriptor)) {
        gBS->free_pool(efi_mmap);
        gBS->free_pool(memmap);
        gBS->free_pool(untouched_memmap);
        goto fail;
    }

    size_t entry_count = efi_mmap_size / efi_desc_size;

    for (size_t i = 0; i < entry_count; i++) {
        struct efi_memory_descriptor *entry = (void *)efi_mmap + i * efi_desc_size;

        if (entry->number_of_pages == 0) {
            continue;
        }

        uint32_t our_type;
        switch (entry->type) {
            case EFI_RESERVED_MEMORY_TYPE:
            case EFI_RUNTIME_SERVICES_CODE:
            case EFI_RUNTIME_SERVICES_DATA:
            case EFI_UNUSABLE_MEMORY:
            case EFI_MEMORY_MAPPED_IO:
            case EFI_MEMORY_MAPPED_IO_PORT_SPACE:
            case EFI_PAL_CODE:
            default:
                our_type = MEMMAP_RESERVED; break;
            case EFI_LOADER_CODE:
            case EFI_LOADER_DATA:
            case EFI_BOOT_SERVICES_CODE:
            case EFI_BOOT_SERVICES_DATA:
#if defined(__x86_64__)
            // efi_leave_boot_services() reserves what the firmware does not
            // accept.
            case EFI_UNACCEPTED_MEMORY_TYPE:
#endif
                our_type = MEMMAP_EFI_RECLAIMABLE; break;
            case EFI_ACPI_RECLAIM_MEMORY:
                our_type = MEMMAP_ACPI_RECLAIMABLE; break;
            case EFI_ACPI_MEMORY_NVS:
                our_type = MEMMAP_ACPI_NVS; break;
            case EFI_CONVENTIONAL_MEMORY:
                our_type = conventional_memmap_type(entry->attribute); break;
        }

        uint64_t base = entry->physical_start;
        uint64_t length = CHECKED_MUL(entry->number_of_pages, 4096, continue);

        if (memmap_entries == memmap_max_entries) {
            panic(false, "Memory map exhausted.");
        }

        memmap[memmap_entries].base = base;
        memmap[memmap_entries].length = length;
        memmap[memmap_entries].type = our_type;

        memmap_entries++;
    }

    pmm_sanitise_entries(memmap, &memmap_entries, false);

#if defined(__x86_64__)
    // Any access to the SVSM's memory stops the guest.
    uint64_t svsm_base, svsm_top;
    cc_svsm_memory(&svsm_base, &svsm_top);
    if (svsm_base < svsm_top) {
        memmap_alloc_range_in(
            memmap, &memmap_entries, svsm_base, svsm_top - svsm_base, MEMMAP_RESERVED, 0, true,
            false, true
        );
    }
#endif

    // Without no-map, firmware lists it as boot services data (Devicetree
    // Specification v0.4, 3.5.4), which kernels get, and not all firmware
    // lists it.
    fdt_reserve_firmware_memory();

    // Page 0 sits at the null pointer and must never be handed out. Left to
    // the firmware, it still reaches kernels, typed by the final EFI memory map.
    memmap_alloc_range(0, PAGE_SIZE, MEMMAP_EFI_RECLAIMABLE, MEMMAP_USABLE, false, false, false);

    pmm_spare_firmware_stack();

    allocations_disallowed = false;

    // Let's leave 64MiB to the firmware below 4GiB
    for (size_t i = 0; i < 64; i++) {
        ext_mem_alloc_type(0x100000, MEMMAP_EFI_RECLAIMABLE);
    }

    memcpy(untouched_memmap, memmap, memmap_entries * sizeof(struct memmap_entry));
    untouched_memmap_entries = memmap_entries;

    for (size_t i = 0; i < untouched_memmap_entries; i++) {
        if (untouched_memmap[i].type != MEMMAP_USABLE)
            continue;

        efi_physical_address base = untouched_memmap[i].base;
        uint64_t top = CHECKED_ADD(untouched_memmap[i].base, untouched_memmap[i].length, continue);

#if defined(__i386__)
        if (top > 0x100000000) {
            continue;
        }
#endif

        uint64_t claim_top = MIN(top, CLAIMED_UP_FRONT_TOP);
        if (claim_top <= base) {
            continue;
        }

        pmm_claim_uefi_pages(base, (size_t)((claim_top - base) / PAGE_SIZE));
    }

    memcpy(untouched_memmap, memmap, memmap_entries * sizeof(struct memmap_entry));
    untouched_memmap_entries = memmap_entries;

    // What was not claimed up front is the firmware's until allocated, but on
    // IA-32, which cannot claim memory above 4GiB and uses it unclaimed.
#if !defined(__i386__)
    pmm_disown_from(CLAIMED_UP_FRONT_TOP);
    claim_on_demand = true;
#endif

    // Allocate bootloader itself
    memmap_alloc_range((uintptr_t)efi_load_slide, efi_image_size,
                       MEMMAP_BOOTLOADER_RECLAIMABLE, 0, true, false, true);

    pmm_sanitise_entries(memmap, &memmap_entries, false);

    recl = ext_mem_alloc_counted(memmap_max_entries, sizeof(struct memmap_entry));

    return;

fail:
    panic(false, "pmm: Failure initialising memory map");
}

static void pmm_reclaim_uefi_mem(struct memmap_entry *m, size_t *_count, bool raw) {
    size_t count = *_count;

    size_t recl_i = 0;

    for (size_t i = 0; i < count; i++) {
        if (m[i].type == MEMMAP_EFI_RECLAIMABLE) {
            if (recl_i >= memmap_max_entries) {
                panic(false, "pmm: Too many EFI reclaimable entries");
            }
            recl[recl_i++] = m[i];
        }
    }

    for (size_t ri = 0; ri < recl_i; ri++) {
        struct memmap_entry *r = &recl[ri];

        // Punch holes in our EFI reclaimable entry for every EFI area which is
        // boot services or conventional that fits within
        size_t efi_mmap_entry_count = efi_mmap_size / efi_desc_size;
        for (size_t i = 0; i < efi_mmap_entry_count; i++) {
            struct efi_memory_descriptor *entry = (void *)efi_mmap + i * efi_desc_size;

            uint64_t base = r->base;
            uint64_t top = CHECKED_ADD(base, r->length, continue);
            uint64_t efi_base = entry->physical_start;
            uint64_t efi_size = CHECKED_MUL(entry->number_of_pages, 4096, continue);

            if (efi_base < base) {
                if (efi_size <= base - efi_base)
                    continue;
                efi_size -= base - efi_base;
                efi_base = base;
            }

            uint64_t efi_top = CHECKED_ADD(efi_base, efi_size, continue);

            if (efi_top > top) {
                if (efi_size <= efi_top - top)
                    continue;
                efi_size -= efi_top - top;
                efi_top = top;
            }

            // Sanity check
            if (!(efi_base >= base && efi_base <  top
               && efi_top  >  base && efi_top  <= top))
                continue;

            uint32_t our_type;
            switch (entry->type) {
                case EFI_LOADER_CODE:
                case EFI_LOADER_DATA:
                case EFI_BOOT_SERVICES_CODE:
                case EFI_BOOT_SERVICES_DATA:
                    if (raw) {
                        our_type = MEMMAP_USABLE;
                    } else {
                        our_type = MEMMAP_BOOTLOADER_RECLAIMABLE;
                    }
                    break;
                case EFI_CONVENTIONAL_MEMORY:
                    our_type = conventional_memmap_type(entry->attribute); break;
                case EFI_ACPI_RECLAIM_MEMORY:
                    our_type = MEMMAP_ACPI_RECLAIMABLE; break;
                case EFI_ACPI_MEMORY_NVS:
                    our_type = MEMMAP_ACPI_NVS; break;
                default:
                    our_type = MEMMAP_RESERVED; break;
            }

            memmap_alloc_range_in(m, &count, efi_base, efi_size, our_type, 0, true, false, false);
        }
    }

    allocations_disallowed = true;

    pmm_sanitise_entries(m, &count, false);

    *_count = count;
}

#if defined(__x86_64__)
static void pmm_reread_uefi_memmap(void) {
    size_t room = 0;

    for (;;) {
        size_t key;
        efi_mmap_size = room;
        efi_status status = gBS->get_memory_map(
            &efi_mmap_size, efi_mmap, &key, &efi_desc_size, &efi_desc_ver
        );
        if (status == EFI_SUCCESS) {
            return;
        }

        if (status == EFI_BUFFER_TOO_SMALL) {
            // Allocating the buffer may add entries.
            room = efi_mmap_size + 4096;
            gBS->free_pool(efi_mmap);
            status = gBS->allocate_pool(EFI_LOADER_DATA, room, (void **)&efi_mmap);
        }
        if (status != EFI_SUCCESS) {
            panic(false, "pmm: Failed to read the memory map (%X)", (uint64_t)status);
        }
    }
}

const struct efi_memory_descriptor *pmm_find_uefi_memory(uint64_t address, uint64_t *top) {
    const struct efi_memory_descriptor *found = NULL;

    for (size_t offset = 0; offset < efi_mmap_size; offset += efi_desc_size) {
        const struct efi_memory_descriptor *entry = (const void *)efi_mmap + offset;
        uint64_t entry_base = entry->physical_start;
        uint64_t entry_top = entry_base + entry->number_of_pages * PAGE_SIZE;

        if (address >= entry_base && address < entry_top) {
            found = entry;
            *top = MIN(*top, entry_top);
        } else if (address < entry_base) {
            *top = MIN(*top, entry_base);
        }
    }

    return found;
}

bool pmm_is_free(uint64_t base, uint64_t top) {
    while (base < top) {
        uint64_t next = top;
        const struct efi_memory_descriptor *entry = pmm_find_uefi_memory(base, &next);
        if (entry == NULL) {
            return false;
        }

        uint64_t run_base, run_top;
        if (entry->type != EFI_CONVENTIONAL_MEMORY && entry->type != EFI_UNACCEPTED_MEMORY_TYPE
         && pmm_first_unclaimed(base, next, &run_base, &run_top)) {
            return false;
        }
        base = next;
    }
    return true;
}
#endif

void pmm_release_uefi_mem(void) {
    efi_status status;

#if defined(__x86_64__)
    pmm_reread_uefi_memmap();
    efi_pt_unmap_all();
#endif

    for (size_t i = 0; i < untouched_memmap_entries; i++) {
        if (untouched_memmap[i].type != MEMMAP_USABLE
         && untouched_memmap[i].type != MEMMAP_BOOTLOADER_RECLAIMABLE) {
            continue;
        }

#if defined(__i386__)
        // init_memmap() leaves memory above 4GiB unclaimed.
        uint64_t top = CHECKED_ADD(untouched_memmap[i].base, untouched_memmap[i].length, continue);
        if (top > 0x100000000) {
            continue;
        }
#endif

        status = gBS->free_pages(untouched_memmap[i].base, untouched_memmap[i].length / 4096);

        if (status) {
            panic(false, "pmm: FreePages failure (%X)", (uint64_t)status);
        }
    }

    allocations_disallowed = true;
}
#endif

#if defined(BIOS)
struct memmap_entry *get_raw_memmap(size_t *entry_count) {
    *entry_count = e820_entries;
    return e820_map;
}

size_t get_raw_memmap_max_entries(void) {
    return MAX_E820_ENTRIES;
}
#endif

#if defined(UEFI)
struct memmap_entry *get_raw_memmap(size_t *entry_count) {
    if (efi_boot_services_exited == false) {
        panic(true, "get_raw_memmap called whilst in boot services");
    }

    bool old_skfp = pmm_sanitiser_keep_first_page;
    pmm_sanitiser_keep_first_page = true;
    pmm_reclaim_uefi_mem(untouched_memmap, &untouched_memmap_entries, true);
    pmm_sanitiser_keep_first_page = old_skfp;

    *entry_count = untouched_memmap_entries;
    return untouched_memmap;
}

size_t get_raw_memmap_max_entries(void) {
    return memmap_max_entries;
}
#endif

void pmm_free_size_t(void *ptr, size_t length) {
    pmm_free(ptr, length);
}

void pmm_free(void *ptr, uint64_t count) {
    if (ptr == NULL) {
        return;
    }

    if ((uintptr_t)ptr % 4096 != 0)
        panic(false, "pmm_free: Unaligned pointer %p", ptr);
    if (count == 0) {
        count = 1;
    }
    count = ALIGN_UP(count, 4096, panic(false, "Alignment overflow"));
    if (allocations_disallowed)
        panic(false, "Memory allocations disallowed");
    memmap_alloc_range((uintptr_t)ptr, count, MEMMAP_USABLE, 0, false, false, true);
    reserve_again((uintptr_t)ptr, (uintptr_t)ptr + count);
}

void *pmm_realloc(void *old_ptr, uint64_t old_size, uint64_t new_size) {
    if (old_ptr == NULL) {
        return ext_mem_alloc(new_size);
    }

    void *new_ptr = ext_mem_alloc(new_size);

    memcpy(new_ptr, old_ptr, MIN(new_size, old_size));

    pmm_free(old_ptr, old_size);

    return new_ptr;
}

void *ext_mem_alloc_size_t(size_t count) {
    return ext_mem_alloc(count);
}

void *ext_mem_alloc(uint64_t count) {
    return ext_mem_alloc_type(count, MEMMAP_BOOTLOADER_RECLAIMABLE);
}

void *ext_mem_alloc_counted(uint64_t count, uint64_t elem_size) {
    return ext_mem_alloc(CHECKED_MUL(count, elem_size,
        panic(false, "ext_mem_alloc_counted: allocation size overflow")));
}

void *ext_mem_alloc_type(uint64_t count, uint32_t type) {
    return ext_mem_alloc_type_aligned(count, type, 4096);
}

void *ext_mem_alloc_type_aligned(uint64_t count, uint32_t type, size_t alignment) {
    return ext_mem_alloc_type_aligned_mode(count, type, alignment, false);
}

// Allocate memory top down.
static void *ext_mem_alloc_impl(uint64_t count, uint32_t type, size_t alignment, bool allow_high_allocs, bool do_panic) {
#if !defined(__x86_64__) && !defined(__i386__)
    (void)allow_high_allocs;
#endif

    // A zero-size request must still own storage: at zero the reservation
    // below is a no-op, and the pointer returned aliases whatever already
    // sits at the top of the region.
    if (count == 0) {
        count = 1;
    }

    count = CHECKED_ADD(count, alignment - 1,
        panic(false, "ext_mem_alloc: count overflows when aligning"));
    count = ALIGN_DOWN(count, alignment);

    if (allocations_disallowed)
        panic(false, "Memory allocations disallowed");

#if defined(__x86_64__) || defined(__i386__)
    // On IA-32, each access above 4GiB has to switch page tables, so that
    // comes last. So it does on x86-64 for EFI images, the only reserved
    // allocations, as the firmware may map nothing there.
    uint64_t limit = 0x100000000;
#if defined(__x86_64__)
    if (allow_high_allocs && type != MEMMAP_RESERVED) {
        limit = UINT64_MAX;
    }
#endif

again:
#else
    uint64_t limit = UINT64_MAX;
#endif

retry:
    for (int i = memmap_entries - 1; i >= 0; i--) {
        if (memmap[i].type != 1)
            continue;

        uint64_t entry_base = memmap[i].base;
        uint64_t entry_top  = CHECKED_ADD(memmap[i].base, memmap[i].length, continue);

        if (entry_top > limit) {
            entry_top = limit;
            if (entry_base >= entry_top)
                continue;
        }

        // Check if entry is too small before subtracting.
        if (entry_top - entry_base < count)
            continue;

        uint64_t alloc_base = ALIGN_DOWN(entry_top - count, alignment);

        if (alloc_base < entry_base)
            continue;

        // We now reserve the range we need. A refusal from the firmware leaves
        // the map saying what it holds, so the search starts over.
        uint64_t aligned_length = entry_top - alloc_base;
        bool reserved = memmap_alloc_range(
            alloc_base, aligned_length, type, MEMMAP_USABLE, false, false, false
        );
        if (!reserved) {
            goto retry;
        }

        void *ret;

#if defined(__i386__)
        if (!allow_high_allocs) {
#endif
        ret = (void *)(size_t)alloc_base;

        // Zero out allocated space, but for what is left to the firmware,
        // which need not map it (UEFI 2.11 section 2.3.4).
        if (type != MEMMAP_EFI_RECLAIMABLE) {
            memset(ret, 0, count);
        }
#if defined(__i386__)
        } else {
            static uint64_t above64_ret;
            above64_ret = alloc_base;
            ret = &above64_ret;
        }
#endif

        pmm_sanitise_entries(memmap, &memmap_entries, false);

        return ret;
    }

#if defined(__x86_64__) || defined(__i386__)
    if (allow_high_allocs && limit < UINT64_MAX) {
        limit = UINT64_MAX;
        goto again;
    }
#endif

    if (!do_panic) {
        return NULL;
    }

    panic(false, "High memory allocator: Out of memory");
}

void *ext_mem_alloc_type_aligned_mode(uint64_t count, uint32_t type, size_t alignment, bool allow_high_allocs) {
    return ext_mem_alloc_impl(count, type, alignment, allow_high_allocs, true);
}

void *ext_mem_alloc_nopanic(uint64_t count) {
    return ext_mem_alloc_impl(count, MEMMAP_BOOTLOADER_RECLAIMABLE, 4096, false, false);
}

// Allocate memory that ends at or below limit, top down, or bottom up if
// bottom_up is set.
void *ext_mem_alloc_type_aligned_below(uint64_t count, uint32_t type, size_t alignment, uint64_t limit, bool bottom_up) {
    if (count == 0) {
        count = 1;
    }

    count = CHECKED_ADD(count, alignment - 1,
        panic(false, "ext_mem_alloc: count overflows when aligning"));
    count = ALIGN_DOWN(count, alignment);

    if (allocations_disallowed) {
        panic(false, "Memory allocations disallowed");
    }

retry:
    for (size_t n = 0; n < memmap_entries; n++) {
        size_t i = bottom_up ? n : memmap_entries - 1 - n;

        if (memmap[i].type != MEMMAP_USABLE) {
            continue;
        }

        uint64_t entry_base = memmap[i].base;
        uint64_t entry_top = CHECKED_ADD(memmap[i].base, memmap[i].length, continue);

        if (entry_top > limit) {
            entry_top = limit;
        }

        if (entry_base >= entry_top || entry_top - entry_base < count) {
            continue;
        }

        uint64_t alloc_base;
        if (bottom_up) {
            alloc_base = ALIGN_UP(entry_base, alignment, continue);
            if (alloc_base > entry_top - count) {
                continue;
            }
        } else {
            alloc_base = ALIGN_DOWN(entry_top - count, alignment);
            if (alloc_base < entry_base) {
                continue;
            }
        }

        // As in ext_mem_alloc_impl().
        if (!memmap_alloc_range(alloc_base, count, type, MEMMAP_USABLE, false, false, false)) {
            goto retry;
        }

        void *ret = (void *)(uintptr_t)alloc_base;
        memset(ret, 0, count);

        pmm_sanitise_entries(memmap, &memmap_entries, false);

        return ret;
    }

    panic(false, "High memory allocator: Out of memory");
}

/// Compute and returns the amount of upper and lower memory till
/// the first hole.
struct meminfo mmap_get_info(size_t mmap_count, struct memmap_entry *mmap) {
    struct meminfo info = {0};

    // Find contiguous usable memory from address 0 (lower) and 1 MiB (upper)
    // by iteratively extending a frontier. Handles unsorted entries.
    uint64_t lower_end = 0;
    uint64_t upper_end = 0x100000;
    bool progress;

    do {
        progress = false;
        for (size_t i = 0; i < mmap_count; i++) {
            if (mmap[i].type != MEMMAP_USABLE)
                continue;
            uint64_t base = mmap[i].base;
            uint64_t top = CHECKED_ADD(base, mmap[i].length, continue);
            if (base <= lower_end && top > lower_end) {
                lower_end = top;
                progress = true;
            }
            if (base <= upper_end && top > upper_end) {
                upper_end = top;
                progress = true;
            }
        }
    } while (progress);

    if (lower_end > 0x100000)
        lower_end = 0x100000;

    info.lowermem = lower_end;
    info.uppermem = upper_end - 0x100000;

    return info;
}

static bool pmm_new_entry(struct memmap_entry *m, size_t *_count,
                          uint64_t base, uint64_t length, uint32_t type) {
    size_t count = *_count;

    uint64_t top = CHECKED_ADD(base, length, panic(false, "pmm: Integer overflow in memory range calculation"));

    // Handle overlapping new entries.
    for (size_t i = 0; i < count; i++) {
        uint64_t entry_base = m[i].base;
        uint64_t entry_top = CHECKED_ADD(m[i].base, m[i].length, continue);

        // Full overlap
        if (base <= entry_base && top >= entry_top) {
            // Remove overlapped entry
            if (i < count - 1) {
                m[i] = m[count - 1];
            }
            count--;
            i--;
            continue;
        }

        // Partial overlap (bottom)
        if (base <= entry_base && top < entry_top && top > entry_base) {
            // Entry gets bottom shaved off
            m[i].base += top - entry_base;
            m[i].length -= top - entry_base;
            continue;
        }

        // Partial overlap (top)
        if (base > entry_base && base < entry_top && top >= entry_top) {
            // Entry gets top shaved off
            m[i].length -= entry_top - base;
            continue;
        }

        // Nested (pain)
        if (base > entry_base && top < entry_top) {
            // Entry gets top shaved off first
            m[i].length -= entry_top - base;

            // Now we need to create a new entry
            if (count >= memmap_max_entries)
                panic(false, "Memory map exhausted.");

            struct memmap_entry *new_entry = &m[count++];

            new_entry->type = m[i].type;
            new_entry->base = top;
            new_entry->length = entry_top - top;

            continue;
        }
    }

    if (count >= memmap_max_entries)
        panic(false, "Memory map exhausted.");

    struct memmap_entry *target = &m[count++];

    target->type = type;
    target->base = base;
    target->length = length;

    *_count = count;
    return true;
}

uint64_t pmm_check_type(uint64_t addr) {
    for (size_t i = 0; i < memmap_entries; i++) {
        uint64_t entry_base = memmap[i].base;
        uint64_t entry_top  = CHECKED_ADD(memmap[i].base, memmap[i].length, continue);

        if (addr >= entry_base && addr < entry_top) {
            return memmap[i].type;
        }
    }

    return (uint64_t)-1;
}

bool memmap_alloc_range_in(struct memmap_entry *m, size_t *_count,
                           uint64_t base, uint64_t length, uint32_t type, uint32_t overlay_type, bool do_panic, bool simulation, bool new_entry) {
    size_t count = *_count;

    if (length == 0)
        return true;

    if (simulation && new_entry) {
        return true;
    }

    uint64_t top = CHECKED_ADD(base, length, ({
        if (do_panic)
            panic(false, "Memory allocation overflow.");
        return false;
    }));

    for (size_t i = 0; i < count; i++) {
        if (overlay_type != 0 && m[i].type != overlay_type)
            continue;

        uint64_t entry_base = m[i].base;
        uint64_t entry_top = CHECKED_ADD(m[i].base, m[i].length, continue);

        if (base >= entry_base && base < entry_top && top <= entry_top) {
            if (simulation)
                return true;

            if (pmm_new_entry(m, &count, base, length, type) == true) {
                goto success;
            }
        }
    }

    if (!new_entry && do_panic)
        panic(false, "Memory allocation failure.");

    if (!new_entry) {
        return false;
    }

    if (pmm_new_entry(m, &count, base, length, type) == false) {
        return false;
    }

success:
    pmm_sanitise_entries(m, &count, false);
    *_count = count;
    return true;
}

bool memmap_alloc_range(uint64_t base, uint64_t length, uint32_t type, uint32_t overlay_type, bool do_panic, bool simulation, bool new_entry) {
#if defined(UEFI)
    // Free memory is claimed as it is taken, unless it already is.
    if (claim_on_demand && !efi_boot_services_exited && overlay_type == MEMMAP_USABLE
     && !simulation) {
        bool is_free = memmap_alloc_range_in(
            memmap, &memmap_entries, base, length, type, overlay_type, false, true, false
        );
        // What is not free, or overflows, fails below as it would otherwise.
        uint64_t top = CHECKED_ADD(base, length, is_free = false);
        uint64_t claim_top = ALIGN_UP(top, PAGE_SIZE, is_free = false);
        if (is_free && !pmm_claim_range(ALIGN_DOWN(base, PAGE_SIZE), claim_top)) {
            if (do_panic) {
                panic(false, "Memory allocation failure.");
            }
            return false;
        }
    }
#endif

    return memmap_alloc_range_in(memmap, &memmap_entries, base, length, type, overlay_type, do_panic, simulation, new_entry);
}

// Reserves what is free of a range, and gives what is allocated the type
// used_type.
static void retype_range(uint64_t base, uint64_t top, uint32_t used_type) {
    for (size_t i = 0; i < memmap_entries; i++) {
        uint32_t type = memmap[i].type;
        uint32_t new_type;
        if (type == MEMMAP_USABLE || type == MEMMAP_EFI_RECLAIMABLE) {
            new_type = MEMMAP_RESERVED;
        } else if (type == MEMMAP_BOOTLOADER_RECLAIMABLE && used_type != type) {
            new_type = used_type;
        } else {
            continue;
        }

        uint64_t entry_top = CHECKED_ADD(memmap[i].base, memmap[i].length, continue);
        uint64_t piece_base = MAX(memmap[i].base, base);
        uint64_t piece_top = MIN(entry_top, top);
        if (piece_base >= piece_top) {
            continue;
        }

        // Not through memmap_alloc_range(), which would claim it.
        uint64_t length = piece_top - piece_base;
        memmap_alloc_range_in(
            memmap, &memmap_entries, piece_base, length, new_type, type, true, false, false
        );
        // This moves entries, so start over.
        i = (size_t)-1;
    }
}

// For memory that was just made usable.
static void reserve_again(uint64_t base, uint64_t top) {
    for (size_t i = 0; i < reserved_ranges_count; i++) {
        const struct reserved_range *range = &reserved_ranges[i];
        if (range->base < top && range->top > base) {
            retype_range(range->base, range->top, MEMMAP_BOOTLOADER_RECLAIMABLE);
        }
    }
}

void pmm_reserve_range(uint64_t base, uint64_t top) {
    base = ALIGN_DOWN(base, (uint64_t)PAGE_SIZE);
    top = ALIGN_UP(top, (uint64_t)PAGE_SIZE, return);
    retype_range(base, top, MEMMAP_BOOTLOADER_RECLAIMABLE);

    // Nothing that init_memmap() reserves is allocated, to be freed later.
    if (allocations_disallowed) {
        return;
    }
    if (reserved_ranges_count % RESERVED_RANGES_PER_PAGE == 0) {
        size_t size = reserved_ranges_count * sizeof(struct reserved_range);
        reserved_ranges = pmm_realloc(reserved_ranges, size, size + PAGE_SIZE);
    }
    reserved_ranges[reserved_ranges_count++] = (struct reserved_range){ base, top };
}

void pmm_retype_reserved_ranges(void) {
    for (size_t i = 0; i < reserved_ranges_count; i++) {
        retype_range(reserved_ranges[i].base, reserved_ranges[i].top, pmm_kept_memory_type);
    }
}
