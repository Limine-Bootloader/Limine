
#if defined(__riscv)

#include <fs/file.h>
#include <lib/acpi.h>
#include <lib/misc.h>
#include <lib/print.h>
#include <lib/config.h>
#include <lib/uri.h>
#include <sys/cpu.h>
#include <mm/pmm.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <libfdt.h>

// ACPI RISC-V Hart Capabilities Table
struct rhct {
    struct sdt header;
    uint32_t flags;
    uint64_t time_base_frequency;
    uint32_t nodes_len;
    uint32_t nodes_offset;
    uint8_t nodes[];
} __attribute__((packed));

#define RHCT_ISA_STRING 0
#define RHCT_CMO        1
#define RHCT_MMU        2
#define RHCT_HART_INFO  65535

struct rhct_header {
    uint16_t type;      // node type
    uint16_t size;      // node size (bytes)
    uint16_t revision;  // node revision
} __attribute__((packed));

// One `struct rhct_hart_info` structure exists per hart in the system.
// The `offsets` array points to other entries in the RHCT associated with the
// hart.
struct rhct_hart_info {
    struct rhct_header header;
    uint16_t offsets_len;
    uint32_t acpi_processor_uid;
    uint32_t offsets[];
} __attribute__((packed));

struct rhct_isa_string {
    struct rhct_header header;
    uint16_t isa_string_len;
    const char isa_string[];
} __attribute__((packed));

#define RISCV_MMU_TYPE_SV39 0
#define RISCV_MMU_TYPE_SV48 1
#define RISCV_MMU_TYPE_SV57 2

struct rhct_mmu {
    struct rhct_header header;
    uint8_t reserved0;
    uint8_t mmu_type;
} __attribute__((packed));

// The block size fields hold the base-2 logarithm of the size in bytes, and
// zero where the platform does not report one.
struct rhct_cmo {
    struct rhct_header header;
    uint8_t reserved0;
    uint8_t cbom_block_size;
    uint8_t cbop_block_size;
    uint8_t cboz_block_size;
} __attribute__((packed));

#define RHCT_CMO_BLOCK_SIZE_MAX_LOG2 12

void *riscv_fdt = NULL;

size_t bsp_hartid;
struct riscv_hart *hart_list = NULL;
struct riscv_hart *bsp_hart;
static const char *current_config = NULL;

static uint64_t cached_time_base_freq = 0;

uint64_t riscv_time_base_frequency(void) {
    return cached_time_base_freq;
}

static struct riscv_hart *riscv_find_hart(size_t hartid) {
    for (struct riscv_hart *hart = hart_list; hart != NULL; hart = hart->next) {
        if (hart->hartid == hartid) {
            return hart;
        }
    }
    return NULL;
}

static inline struct rhct_hart_info *rhct_get_hart_info(struct rhct *rhct, uint32_t acpi_uid) {
    uint32_t offset = rhct->nodes_offset;
    for (uint32_t i = 0; i < rhct->nodes_len; i++) {
        if (offset + sizeof(struct rhct_header) > rhct->header.length) {
            return NULL;
        }
        struct rhct_header *header = (void *)((uintptr_t)rhct + offset);
        if (header->size < sizeof(struct rhct_header) ||
            offset + header->size > rhct->header.length) {
            return NULL;
        }
        if (header->type == RHCT_HART_INFO
         && header->size >= sizeof(struct rhct_hart_info)) {
            struct rhct_hart_info *node = (struct rhct_hart_info *)header;
            if (node->acpi_processor_uid == acpi_uid) {
                return node;
            }
        }
        offset += header->size;
    }
    return NULL;
}

static void init_riscv_acpi(void) {
    struct madt *madt = acpi_get_table("APIC", 0);
    struct rhct *rhct = acpi_get_table("RHCT", 0);
    if (madt == NULL || rhct == NULL) {
        panic(false, "riscv: requires `APIC` and `RHCT` ACPI tables");
    }

    cached_time_base_freq = rhct->time_base_frequency;

    for (uint8_t *madt_ptr = (uint8_t *)madt->madt_entries_begin;
         (uintptr_t)madt_ptr + 1 < (uintptr_t)madt + madt->header.length; madt_ptr += *(madt_ptr + 1)) {
        if (*(madt_ptr + 1) == 0
         || (uintptr_t)madt_ptr + *(madt_ptr + 1) > (uintptr_t)madt + madt->header.length) {
            break;
        }
        if (*madt_ptr != 0x18) {
            continue;
        }
        if (*(madt_ptr + 1) < sizeof(struct madt_riscv_intc)) {
            continue;
        }
        struct madt_riscv_intc *intc = (struct madt_riscv_intc *)madt_ptr;

        // Ignore harts we can't do anything with.
        if (!(intc->flags & MADT_RISCV_INTC_ENABLED)) {
            continue;
        }

        uint32_t acpi_uid = intc->acpi_processor_uid;
        size_t hartid = intc->hartid;

        struct rhct_hart_info *hart_info = rhct_get_hart_info(rhct, acpi_uid);
        if (hart_info == NULL) {
            panic(false, "riscv: missing rhct node for hartid %U", (uint64_t)hartid);
        }

        // Ensure the offsets[] array fits within the hart_info node as
        // declared by the containing header.size.
        uint64_t offsets_bytes = (uint64_t)hart_info->offsets_len * sizeof(uint32_t);
        if (offsetof(struct rhct_hart_info, offsets) + offsets_bytes > hart_info->header.size) {
            panic(false, "riscv: RHCT hart_info offsets_len exceeds node size");
        }

        const char *isa_string = NULL;
        uint8_t mmu_type = 0;
        uint8_t flags = 0;
        uint32_t cbom_block_size = 0;

        for (uint32_t i = 0; i < hart_info->offsets_len; i++) {
            uint32_t node_offset = hart_info->offsets[i];
            if (node_offset + sizeof(struct rhct_header) > rhct->header.length) {
                continue;
            }
            const struct rhct_header *node = (void *)((uintptr_t)rhct + node_offset);
            if (node->size < sizeof(struct rhct_header) ||
                node_offset + node->size > rhct->header.length) {
                continue;
            }
            switch (node->type) {
                case RHCT_ISA_STRING: {
                    if (node->size < sizeof(struct rhct_isa_string))
                        break;
                    struct rhct_isa_string *isa_node = (struct rhct_isa_string *)node;
                    // Validate string is within node bounds and null-terminated
                    uint16_t max_str_len = node->size - sizeof(struct rhct_isa_string);
                    if (isa_node->isa_string_len > max_str_len)
                        break;
                    if (isa_node->isa_string_len == 0 ||
                        isa_node->isa_string[isa_node->isa_string_len - 1] != '\0')
                        break;
                    isa_string = isa_node->isa_string;
                    break;
                }
                case RHCT_CMO: {
                    if (node->size < sizeof(struct rhct_cmo))
                        break;
                    uint8_t log2_size = ((struct rhct_cmo *)node)->cbom_block_size;
                    if (log2_size == 0 || log2_size > RHCT_CMO_BLOCK_SIZE_MAX_LOG2)
                        break;
                    cbom_block_size = (uint32_t)1 << log2_size;
                    break;
                }
                case RHCT_MMU:
                    if (node->size < sizeof(struct rhct_mmu))
                        break;
                    mmu_type = ((struct rhct_mmu *)node)->mmu_type;
                    flags |= RISCV_HART_HAS_MMU;
                    break;
            }
        }

        if (isa_string == NULL) {
            print("riscv: missing isa string for hartid %U, skipping.\n", (uint64_t)hartid);
            continue;
        }

        if (strncasecmp("rv64", isa_string, 4) && strncasecmp("rv32", isa_string, 4)) {
            print("riscv: skipping hartid %U with invalid isa string: %s\n", (uint64_t)hartid, isa_string);
            continue;
        }

        struct riscv_hart *hart = ext_mem_alloc(sizeof(struct riscv_hart));
        if (hart == NULL) {
            panic(false, "out of memory");
        }

        hart->hartid = hartid;
        hart->acpi_uid = acpi_uid;
        hart->isa_string = isa_string;
        hart->isa_extensions = NULL;
        hart->isa_extensions_len = 0;
        hart->cbom_block_size = cbom_block_size;
        hart->mmu_type = mmu_type;
        hart->flags = flags;

        hart->next = hart_list;
        hart_list = hart;

        if (hart->hartid == bsp_hartid) {
            bsp_hart = hart;
        }
    }
}

// The strings of a string or string list property only end within it when its
// last byte is a NUL.
static const char *dt_getprop_string(const void *fdt, int node, const char *name, int *lenp) {
    int len;
    const char *prop = fdt_getprop(fdt, node, name, &len);
    if (prop == NULL || len <= 0 || prop[len - 1] != '\0') {
        return NULL;
    }
    if (lenp != NULL) {
        *lenp = len;
    }
    return prop;
}

static bool init_riscv_fdt(const void *fdt) {
    if (fdt_check_header(fdt)) {
        panic(false, "riscv: invalid device tree");
    }

    int cpus = fdt_path_offset(fdt, "/cpus");
    if (cpus < 0) {
        return false;
    }

    int len;
    const void *tbf = fdt_getprop(fdt, cpus, "timebase-frequency", &len);
    if (tbf != NULL) {
        if (len == 8) {
            cached_time_base_freq = fdt64_ld(tbf);
        } else if (len == 4) {
            cached_time_base_freq = fdt32_ld(tbf);
        }
    }

    int node;
    fdt_for_each_subnode(node, fdt, cpus) {
        const void *prop;
        int prop_len;

        if (!(prop = fdt_getprop(fdt, node, "device_type", NULL)) || strcmp(prop, "cpu")) {
            continue;
        }

        if (!(prop = fdt_getprop(fdt, node, "reg", &prop_len)) || prop_len < 4) {
            continue;
        }
        size_t hartid = fdt32_ld(prop);

        uint8_t flags = 0;
        uint8_t mmu_type = 0;
        if ((prop = fdt_getprop(fdt, node, "mmu-type", NULL))) {
            if (!strcmp(prop, "riscv,sv39")) {
                mmu_type = RISCV_MMU_TYPE_SV39;
                flags |= RISCV_HART_HAS_MMU;
            } else if (!strcmp(prop, "riscv,sv48")) {
                mmu_type = RISCV_MMU_TYPE_SV48;
                flags |= RISCV_HART_HAS_MMU;
            } else if (!strcmp(prop, "riscv,sv57")) {
                mmu_type = RISCV_MMU_TYPE_SV57;
                flags |= RISCV_HART_HAS_MMU;
            }
        }

        uint32_t cbom_block_size = 0;
        if ((prop = fdt_getprop(fdt, node, "riscv,cbom-block-size", &prop_len))
         && prop_len == 4) {
            uint32_t size = fdt32_ld(prop);
            if (size != 0 && size <= (uint32_t)1 << RHCT_CMO_BLOCK_SIZE_MAX_LOG2) {
                cbom_block_size = size;
            }
        }

        // `riscv,isa-base` and `riscv,isa-extensions` supersede `riscv,isa`,
        // which trees using them may leave out.
        int isa_extensions_len = 0;
        const char *isa_extensions = dt_getprop_string(fdt, node, "riscv,isa-extensions", &isa_extensions_len);
        const char *isa_string = dt_getprop_string(fdt, node, "riscv,isa-base", NULL);
        if (isa_extensions == NULL || isa_string == NULL) {
            isa_extensions = NULL;
            isa_extensions_len = 0;
            isa_string = fdt_getprop(fdt, node, "riscv,isa", NULL);
        }
        if (isa_string == NULL) {
            print("riscv: missing isa string for hartid %U, skipping.\n", (uint64_t)hartid);
            continue;
        }

        if (strncasecmp("rv64", isa_string, 4) && strncasecmp("rv32", isa_string, 4)) {
            print("riscv: skipping hartid %U with invalid isa string: %s\n", (uint64_t)hartid, isa_string);
            continue;
        }

        struct riscv_hart *hart = ext_mem_alloc(sizeof(struct riscv_hart));
        if (hart == NULL) {
            panic(false, "out of memory");
        }

        hart->hartid = hartid;
        hart->acpi_uid = 0;
        hart->isa_string = isa_string;
        hart->isa_extensions = isa_extensions;
        hart->isa_extensions_len = isa_extensions_len;
        hart->cbom_block_size = cbom_block_size;
        hart->mmu_type = mmu_type;
        hart->flags = flags;

        hart->next = hart_list;
        hart_list = hart;

        if (hart->hartid == bsp_hartid) {
            bsp_hart = hart;
        }
    }

    return true;
}

static void riscv_forget_harts(void) {
    while (hart_list != NULL) {
        void *cur_hart = hart_list;
        hart_list = hart_list->next;
        pmm_free(cur_hart, sizeof(struct riscv_hart));
    }
    bsp_hart = NULL;
    cached_time_base_freq = 0;

    if (riscv_fdt != NULL) {
        pmm_free(riscv_fdt, fdt_totalsize(riscv_fdt));
        riscv_fdt = NULL;
    }
}

static bool riscv_isa_supported(const char *isa_string) {
    // `g` is shorthand for `imafd`, so `rv64g` also implies the `i` base.
    return strncasecmp(isa_string, "rv64i", 5) == 0
        || strncasecmp(isa_string, "rv64g", 5) == 0;
}

// Returns false where global_dtb cannot be used, which must not stop the menu,
// nor the entries that have no use for a device tree.
static bool init_riscv_global_dtb(void) {
    char *path = config_get_value(NULL, 0, "global_dtb");
    if (path == NULL) {
        return false;
    }

    struct file_handle *file = uri_open_optional(path, MEMMAP_BOOTLOADER_RECLAIMABLE, false);
    if (file != NULL) {
        void *fdt = file->fd;
        size_t size = file->size;
        fclose(file);

        if (fdt_check_full(fdt, size) == 0) {
            riscv_fdt = fdt;
            if (init_riscv_fdt(fdt) && bsp_hart != NULL
             && riscv_isa_supported(bsp_hart->isa_string)) {
                return true;
            }
            riscv_forget_harts();
        } else {
            pmm_free(fdt, size);
        }
    }

    print("riscv: Starting without global_dtb `%#`, which cannot be used\n", path);
    return false;
}

static bool riscv_same_isa(const struct riscv_hart *a, const struct riscv_hart *b) {
    if (strcmp(a->isa_string, b->isa_string) != 0
     || a->isa_extensions_len != b->isa_extensions_len) {
        return false;
    }
    return a->isa_extensions_len == 0
        || memcmp(a->isa_extensions, b->isa_extensions, a->isa_extensions_len) == 0;
}

void init_riscv(const char *config) {
    if (current_config == config && hart_list != NULL) {
        return;
    }

    riscv_forget_harts();

    bool allow_external_dtb = !misc_firmware_secure_boot || config_authenticated;

    // Only an entry's own dtb_path is recoverable: _menu() would panic again
    // over what the firmware gives.
    bool entry_dtb = false;
    bool prioritise_dtb = false;
    if (allow_external_dtb && config != NULL) {
        entry_dtb = config_get_value(config, 0, "dtb_path") != NULL;
        prioritise_dtb = entry_dtb || config_get_value(NULL, 0, "global_dtb") != NULL;
    }

    if (allow_external_dtb && config == NULL && init_riscv_global_dtb()) {
        goto found;
    }

    if (!prioritise_dtb && acpi_get_rsdp()) {
        init_riscv_acpi();
    } else {
        riscv_fdt = get_device_tree_blob(config, 0, false, true);
        if (riscv_fdt == NULL) {
            panic(false, "riscv: requires DTB or ACPI");
        }
        if (!init_riscv_fdt(riscv_fdt)) {
            panic(entry_dtb, "riscv: missing `/cpus` node");
        }
    }

found:
    if (cached_time_base_freq != 0) {
        tsc_freq = cached_time_base_freq;
    }

    if (bsp_hart == NULL) {
        panic(entry_dtb, "riscv: missing `struct riscv_hart` for BSP");
    }

    if (!riscv_isa_supported(bsp_hart->isa_string)) {
        panic(entry_dtb, "unsupported cpu: %s", bsp_hart->isa_string);
    }

    for (struct riscv_hart *hart = hart_list; hart != NULL; hart = hart->next) {
        if (hart != bsp_hart && !riscv_same_isa(bsp_hart, hart)) {
            hart->flags |= RISCV_HART_COPROC;
        }
    }

    current_config = config;
}

struct isa_extension {
    const char *name;
    size_t name_len;
    uint32_t ver_maj;
    uint32_t ver_min;
};

// Parse the next sequence of digit characters into an integer.
static bool parse_number(const char **s, size_t *_n) {
    size_t n = 0;
    bool parsed = false;
    while (isdigit(**s)) {
        n *= 10;
        n += *(*s)++ - '0';
        parsed = true;
    }
    *_n = n;
    return parsed;
}

// Parse the next extension from an ISA string.
static bool parse_extension(const char **s, struct isa_extension *ext) {
    if (**s == '\0') {
        return false;
    }

    const char *name = *s;
    size_t name_len = 1;
    if (**s == 's' || **s == 'S' || **s == 'x' || **s == 'X' || **s == 'z' || **s == 'Z') {
        while (isalpha((*s)[name_len])) {
            name_len++;
        }
    }
    *s += name_len;

    size_t maj = 0, min = 0;
    if (parse_number(s, &maj)) {
        if (**s == 'p') {
            *s += 1;
            parse_number(s, &min);
        }
    }

    while (**s == '_') {
        *s += 1;
    }

    if (ext) {
        ext->name = name;
        ext->name_len = name_len;
        ext->ver_maj = maj;
        ext->ver_min = min;
    }
    return true;
}

// A `riscv,isa-extensions` list names one extension per string, and carries no
// versions.
static bool next_extension(const struct riscv_hart *hart, const char **s, struct isa_extension *ext) {
    if (hart->isa_extensions == NULL) {
        return parse_extension(s, ext);
    }

    if (*s >= hart->isa_extensions + hart->isa_extensions_len) {
        return false;
    }

    ext->name = *s;
    ext->name_len = strlen(*s);
    ext->ver_maj = 0;
    ext->ver_min = 0;
    *s += ext->name_len + 1;
    return true;
}

static bool extension_matches(const struct isa_extension *ext, const char *name) {
    for (size_t i = 0; i < ext->name_len; i++) {
        const char c1 = tolower(ext->name[i]);
        const char c2 = tolower(*name++);
        if (c2 == '\0' || c1 != c2) {
            return false;
        }
    }
    // Make sure `name` is not longer.
    return *name == '\0';
}

size_t riscv_cbom_block_size(void) {
    // The device tree property is optional and Zicbom leaves the block size
    // implementation defined; 64 is what every part documented so far uses.
    // panic() flushes the framebuffer, so panicking here would recurse.
    struct riscv_hart *hart = riscv_find_hart(bsp_hartid);
    uint32_t size = hart == NULL ? 0 : hart->cbom_block_size;
    if (size == 0 || (size & (size - 1)) != 0) {
        return 64;
    }
    return size;
}

bool riscv_check_isa_extension_for(size_t hartid, const char *name, size_t *maj, size_t *min) {
    // panic() flushes the framebuffer, and the flush comes back through here.
    struct riscv_hart *hart = riscv_find_hart(hartid);
    if (hart == NULL) {
        return false;
    }

    const char *s = hart->isa_extensions;
    if (s == NULL) {
        // Skip the `rv{32,64}` prefix so it's not parsed as extensions.
        s = hart->isa_string + 4;
    }

    struct isa_extension ext;
    while (next_extension(hart, &s, &ext)) {
        if (!extension_matches(&ext, name)) {
            continue;
        }
        if (maj) {
            *maj = ext.ver_maj;
        }
        if (min) {
            *min = ext.ver_min;
        }
        return true;
    }

    return false;
}

#endif
