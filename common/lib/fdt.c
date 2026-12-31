#include <stddef.h>
#include <stdint.h>
#if defined(UEFI)
#   include <efi.h>
#endif
#include <libfdt.h>
#include <lib/fdt.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/print.h>
#include <mm/pmm.h>

static uint64_t read_cells(const fdt32_t *cells, size_t count) {
    return count == 1 ? fdt32_ld(cells) : fdt64_ld((const fdt64_t *)cells);
}

static void reserve_range(uint64_t base, uint64_t size) {
    pmm_reserve_range(base, CHECKED_ADD(base, size, return));
}

// Devicetree Specification v0.4, 3.5 and 5.3
void fdt_reserve_memory(const void *fdt) {
    size_t count = (size_t)MAX(fdt_num_mem_rsv(fdt), 0);
    for (size_t i = 0; i < count; i++) {
        uint64_t base, size;
        if (fdt_get_mem_rsv(fdt, (int)i, &base, &size) == 0) {
            reserve_range(base, size);
        }
    }

    int parent = fdt_path_offset(fdt, "/reserved-memory");
    if (parent < 0) {
        return;
    }
    int address_cells = fdt_address_cells(fdt, parent);
    int size_cells = fdt_size_cells(fdt, parent);
    if (address_cells < 1 || address_cells > 2 || size_cells < 1 || size_cells > 2) {
        printv("fdt: Illegal cell counts in /reserved-memory\n");
        return;
    }

    int node;
    fdt_for_each_subnode(node, fdt, parent) {
        int bytes;
        const char *status = fdt_getprop(fdt, node, "status", &bytes);
        if (status != NULL && fdt_stringlist_contains(status, bytes, "disabled") != 0) {
            continue;
        }

        const fdt32_t *reg = fdt_getprop(fdt, node, "reg", &bytes);
        if (reg == NULL) {
            continue;
        }
        size_t range_cells = (size_t)(address_cells + size_cells);
        size_t ranges = (size_t)bytes / (range_cells * sizeof(fdt32_t));
        for (size_t i = 0; i < ranges; i++) {
            const fdt32_t *range = reg + i * range_cells;
            uint64_t base = read_cells(range, (size_t)address_cells);
            uint64_t size = read_cells(range + address_cells, (size_t)size_cells);
            reserve_range(base, size);
        }
    }
}

#if defined(UEFI)
void fdt_reserve_firmware_memory(void) {
    struct efi_guid guid = EFI_DTB_TABLE_GUID;

    for (size_t i = 0; i < gST->number_of_table_entries; i++) {
        const struct efi_configuration_table *table = &gST->configuration_table[i];
        if (memcmp(&table->vendor_guid, &guid, sizeof(struct efi_guid)) != 0) {
            continue;
        }

        const void *fdt = table->vendor_table;
        if (fdt != NULL && fdt_check_header(fdt) == 0
         && fdt_check_full(fdt, fdt_totalsize(fdt)) == 0) {
            fdt_reserve_memory(fdt);
        }
        return;
    }
}
#endif

#if !defined(__i386__) && !defined(__x86_64__)

static int fdt_get_or_add_chosen_node(void *fdt) {
    int offset = fdt_subnode_offset(fdt, 0, "chosen");

    if (offset == -FDT_ERR_NOTFOUND) {
        offset = fdt_add_subnode(fdt, 0, "chosen");
    }

    return offset;
}

int fdt_set_chosen_string(void *fdt, const char *name, const char *value) {
    int chosen_offset = fdt_get_or_add_chosen_node(fdt);
    if (chosen_offset < 0) {
        return chosen_offset;
    }

    return fdt_setprop_string(fdt, chosen_offset, name, value);
}

int fdt_set_chosen_uint64(void *fdt, const char *name, uint64_t value) {
    int chosen_offset = fdt_get_or_add_chosen_node(fdt);
    if (chosen_offset < 0) {
        return chosen_offset;
    }

    return fdt_setprop_u64(fdt, chosen_offset, name, value);
}

int fdt_set_chosen_uint32(void *fdt, const char *name, uint32_t value) {
    int chosen_offset = fdt_get_or_add_chosen_node(fdt);
    if (chosen_offset < 0) {
        return chosen_offset;
    }

    return fdt_setprop_u32(fdt, chosen_offset, name, value);
}

#endif
