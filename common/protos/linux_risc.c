#if defined(__riscv) || defined(__aarch64__) || defined(__loongarch__)

#include <stdint.h>
#include <stddef.h>
#include <stdnoreturn.h>
#include <protos/linux.h>
#include <fs/file.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/term.h>
#include <lib/config.h>
#include <lib/print.h>
#include <lib/rng_seed.h>
#include <lib/uri.h>
#include <lib/tpm.h>
#include <mm/pmm.h>
#include <sys/cpu.h>
#include <sys/idt.h>
#include <lib/fb.h>
#include <lib/acpi.h>
#include <lib/fdt.h>
#include <drivers/edid.h>
#include <libfdt.h>

#if defined(__riscv)
// Linux Documentation/arch/riscv/boot-image-header.rst.
struct linux_header {
    uint32_t code0;
    uint32_t code1;
    uint64_t text_offset;
    uint64_t image_size;
    uint64_t flags;
    uint32_t version;
    uint32_t res1;
    uint64_t res2;
    uint64_t magic;
    uint32_t magic2;
    uint32_t res3;
};

_Static_assert(offsetof(struct linux_header, text_offset) == 0x08, "linux_header layout");
_Static_assert(offsetof(struct linux_header, image_size) == 0x10, "linux_header layout");
_Static_assert(offsetof(struct linux_header, version) == 0x20, "linux_header layout");
_Static_assert(offsetof(struct linux_header, magic2) == 0x38, "linux_header layout");
#elif defined(__aarch64__)
// Linux Documentation/arch/arm64/booting.rst, "Call the kernel image".
struct linux_header {
    uint32_t code0;
    uint32_t code1;
    uint64_t text_offset;
    uint64_t image_size;
    uint64_t flags;
    uint64_t res2;
    uint64_t res3;
    uint64_t res4;
    // The document's magic, named as on riscv so that verify_kernel() is shared.
    uint32_t magic2;
    uint32_t res5;
};

_Static_assert(offsetof(struct linux_header, text_offset) == 0x08, "linux_header layout");
_Static_assert(offsetof(struct linux_header, image_size) == 0x10, "linux_header layout");
_Static_assert(offsetof(struct linux_header, magic2) == 0x38, "linux_header layout");
#elif defined(__loongarch__)
// Linux Documentation/arch/loongarch/booting.rst.
struct linux_header {
    uint32_t mz_magic;
    uint32_t res0;
    uint64_t kernel_entry;
    uint64_t image_size;
    uint64_t load_offset;
    uint64_t res1;
    uint64_t res2;
    uint64_t res3;
    // The document's LINUX_PE_MAGIC, named as on riscv so that verify_kernel()
    // is shared.
    uint32_t magic2;
    uint32_t pe_header_offset;
};

_Static_assert(offsetof(struct linux_header, kernel_entry) == 0x08, "linux_header layout");
_Static_assert(offsetof(struct linux_header, image_size) == 0x10, "linux_header layout");
_Static_assert(offsetof(struct linux_header, load_offset) == 0x18, "linux_header layout");
_Static_assert(offsetof(struct linux_header, magic2) == 0x38, "linux_header layout");
#endif

_Static_assert(sizeof(struct linux_header) == 0x40, "linux_header layout");

// The EFI configuration tables below are only built for 64-bit ports, so a
// UINTN is 8 bytes (UEFI 2.11, section 2.3.1).

struct linux_efi_initrd {
    size_t base;
    size_t size;
};

_Static_assert(offsetof(struct linux_efi_initrd, base) == 0, "linux_efi_initrd layout");
_Static_assert(offsetof(struct linux_efi_initrd, size) == 8, "linux_efi_initrd layout");
_Static_assert(sizeof(struct linux_efi_initrd) == 16, "linux_efi_initrd layout");

struct linux_efi_boot_memmap {
    size_t map_size;
    size_t desc_size;
    uint32_t desc_ver;
    size_t map_key;
    size_t buff_size;
    struct efi_memory_descriptor descs[];
};

_Static_assert(offsetof(struct linux_efi_boot_memmap, map_size) == 0, "linux_efi_boot_memmap layout");
_Static_assert(offsetof(struct linux_efi_boot_memmap, desc_size) == 8, "linux_efi_boot_memmap layout");
_Static_assert(offsetof(struct linux_efi_boot_memmap, desc_ver) == 16, "linux_efi_boot_memmap layout");
_Static_assert(offsetof(struct linux_efi_boot_memmap, map_key) == 24, "linux_efi_boot_memmap layout");
_Static_assert(offsetof(struct linux_efi_boot_memmap, buff_size) == 32, "linux_efi_boot_memmap layout");
_Static_assert(offsetof(struct linux_efi_boot_memmap, descs) == 40, "linux_efi_boot_memmap layout");
_Static_assert(sizeof(struct linux_efi_boot_memmap) == 40, "linux_efi_boot_memmap layout");

struct linux_efi_memreserve_entry {
    uint64_t base;
    uint64_t size;
};

// One link of a chain of reservation tables, which the kernel may extend.
struct linux_efi_memreserve {
    int32_t capacity;
    int32_t count;
    uint64_t next;
    struct linux_efi_memreserve_entry entries[];
};

_Static_assert(sizeof(struct linux_efi_memreserve_entry) == 16, "linux_efi_memreserve layout");
_Static_assert(offsetof(struct linux_efi_memreserve, capacity) == 0, "linux_efi_memreserve layout");
_Static_assert(offsetof(struct linux_efi_memreserve, count) == 4, "linux_efi_memreserve layout");
_Static_assert(offsetof(struct linux_efi_memreserve, next) == 8, "linux_efi_memreserve layout");
_Static_assert(offsetof(struct linux_efi_memreserve, entries) == 16, "linux_efi_memreserve layout");
_Static_assert(sizeof(struct linux_efi_memreserve) == 16, "linux_efi_memreserve layout");

// The screen info table holds screen_info, then the display's EDID base
// block, all of which kernels may read and then clear.
struct linux_efi_screen_info {
    struct screen_info screen_info;
    struct edid_info_struct edid_info;
};

_Static_assert(offsetof(struct linux_efi_screen_info, edid_info) == 0x40, "linux_efi_screen_info layout");
_Static_assert(sizeof(struct linux_efi_screen_info) == 0xc0, "linux_efi_screen_info layout");

struct boot_param {
    void *kernel_base;
    size_t kernel_size;
    size_t kernel_alloc_size;
    void *module_base;
    size_t module_size;
    uint64_t module_limit;
    char *cmdline;
    void *dtb;
    struct linux_efi_boot_memmap *memmap;
    struct linux_efi_screen_info *screen_info;
    struct linux_efi_memreserve *memreserve;
    struct linux_efi_initrd *initrd_table;
};

#if defined(__riscv)
#define LINUX_HEADER_MAGIC2             0x05435352
#define LINUX_HEADER_MAJOR_VER(ver)     (((ver) >> 16) & 0xffff)
#define LINUX_HEADER_MINOR_VER(ver)     (((ver) >> 0)  & 0xffff)
#elif defined(__aarch64__)
#define LINUX_HEADER_MAGIC2             0x644d5241
// booting.rst, "Kernel physical placement".
#define LINUX_HEADER_FLAG_PHYS_PLACEMENT (1 << 3)
#elif defined(__loongarch__)
#define LINUX_HEADER_MAGIC2             0x818223cd
#endif

static const char *verify_kernel(struct linux_header *header) {
    if (header->magic2 != LINUX_HEADER_MAGIC2) {
        return "kernel header magic does not match";
    }

    // riscv-specific version requirements
#if defined(__riscv)
    printv("linux: boot protocol version %d.%d\n",
           LINUX_HEADER_MAJOR_VER(header->version),
           LINUX_HEADER_MINOR_VER(header->version));
    if (LINUX_HEADER_MAJOR_VER(header->version) == 0
     && LINUX_HEADER_MINOR_VER(header->version) < 2) {
        return "protocols < 0.2 are not supported";
    }
#endif

    return NULL;
}

static void load_module(struct boot_param *p, char *config) {
    size_t module_count;
    for (module_count = 0; ; module_count++) {
        if (config_get_value(config, module_count, "MODULE_PATH") == NULL)
            break;
    }

    if (module_count == 0) {
        return;
    }

    struct file_handle **modules = ext_mem_alloc_counted(module_count, sizeof(struct file_handle *));

    size_t total_size = 0;
    for (size_t i = 0; i < module_count; i++) {
        char *module_path = config_get_value(config, i, "MODULE_PATH");

        if (!terse) {
            print("linux: Loading module `%#`...\n", module_path);
        }

        struct file_handle *module_file = uri_open(module_path, MEMMAP_BOOTLOADER_RECLAIMABLE, false);
        if (!module_file) {
            panic(true, "linux: failed to open module `%s`. Is the path correct?", module_path);
        }

        // Align each module to 4 bytes so the kernel's initramfs unpacker,
        // which only accepts a raw cpio header at a 4-byte aligned offset,
        // can find concatenated archives.
        size_t module_size = ALIGN_UP(module_file->size, 4,
            panic(true, "linux: Total module size overflow"));
        total_size = CHECKED_ADD(total_size, module_size,
            panic(true, "linux: Total module size overflow"));

        modules[i] = module_file;
    }

    p->module_size = total_size;
    uint64_t module_alloc_size = ALIGN_UP(p->module_size, 4096, panic(true, "linux: Alignment overflow"));
    if (p->module_limit != 0) {
        p->module_base = ext_mem_alloc_type_aligned_below(module_alloc_size, MEMMAP_KERNEL_AND_MODULES, 4096, p->module_limit, false);
    } else {
        p->module_base = ext_mem_alloc_type_aligned(module_alloc_size, MEMMAP_KERNEL_AND_MODULES, 4096);
    }

    size_t offset = 0;
    for (size_t i = 0; i < module_count; i++) {
        size_t module_size = modules[i]->size;
        fread(modules[i], p->module_base + offset, 0, module_size);
        fclose(modules[i]);

        char *module_path = config_get_value(config, i, "MODULE_PATH");

        tpm_measure_path(TPM_PCR_BOOT_AUTH, TPM_EV_IPL, "module_path: ", module_path);
        tpm_measure(TPM_PCR_LOADED_IMAGES, TPM_EV_IPL,
                    p->module_base + offset, module_size, "module_path: ", module_path);

        printv("linux: loaded module `%s` at %p, size %U\n", module_path,
               p->module_base + offset, (uint64_t)module_size);
        offset += ALIGN_UP(module_size, 4,
            panic(true, "linux: Total module size overflow"));
    }

    pmm_free(modules, module_count * sizeof(struct file_handle *));
}

static void prepare_device_tree_blob(struct boot_param *p) {
    void *dtb = p->dtb;
    int ret;

    // Delete all /memory@... nodes. Linux will use the given UEFI memory map
    // instead.
    while (true) {
        // libfdt matches a unit address only if this name has no `@`.
        int offset = fdt_subnode_offset_namelen(dtb, 0, "memory", 6);

        if (offset == -FDT_ERR_NOTFOUND) {
            break;
        }

        if (offset < 0) {
            panic(true, "linux: failed to find node: '%s'", fdt_strerror(offset));
        }

        ret = fdt_del_node(dtb, offset);
        if (ret < 0) {
            panic(true, "linux: failed to delete memory node: '%s'", fdt_strerror(ret));
        }
    }

    if (p->module_base) {
        ret = fdt_set_chosen_uint64(dtb, "linux,initrd-start", (uint64_t)p->module_base);
        if (ret < 0) {
            panic(true, "linux: cannot set initrd parameter: '%s'", fdt_strerror(ret));
        }

        ret = fdt_set_chosen_uint64(dtb, "linux,initrd-end", (uint64_t)(p->module_base + p->module_size));
        if (ret < 0) {
            panic(true, "linux: cannot set initrd parameter: '%s'", fdt_strerror(ret));
        }
    }

    // Set the kernel command line arguments.
    ret = fdt_set_chosen_string(dtb, "bootargs", p->cmdline);
    if (ret < 0) {
        panic(true, "linux: failed to set bootargs: '%s'", fdt_strerror(ret));
    }

    // Tell Linux about the UEFI memory map and system table.
    ret = fdt_set_chosen_uint64(dtb, "linux,uefi-system-table", (uint64_t)gST);
    if (ret < 0) {
        panic(true, "linux: failed to set UEFI system table pointer: '%s'", fdt_strerror(ret));
    }

    // Report UEFI Secure Boot state via the /chosen FDT property. Values
    // match Linux's efi_secureboot_mode enum: 2 = disabled, 3 = enabled.
    ret = fdt_set_chosen_uint32(dtb, "linux,uefi-secure-boot", secure_boot_active ? 3 : 2);
    if (ret < 0) {
        panic(true, "linux: failed to set UEFI secure boot state: '%s'", fdt_strerror(ret));
    }
}

static void add_framebuffer(struct boot_param *p, struct fb_info *fb) {
    struct linux_efi_screen_info *table;

    // Memory of this type is preserved until ACPI is enabled (UEFI 2.11
    // section 7.2), so the kernel cannot hand it out before copying the table.
    efi_status alloc_ret = gBS->allocate_pool(EFI_ACPI_RECLAIM_MEMORY, sizeof(*table), (void **)&table);
    if (alloc_ret != EFI_SUCCESS) {
        panic(true, "linux: failed to allocate screen info table");
    }
    memset(table, 0, sizeof(*table));

    struct screen_info *screen_info = &table->screen_info;

    screen_info->capabilities   = VIDEO_CAPABILITY_64BIT_BASE;
    screen_info->flags          = VIDEO_FLAGS_NOCURSOR;
    screen_info->lfb_base       = (uint32_t)fb->framebuffer_addr;
    screen_info->ext_lfb_base   = (uint32_t)(fb->framebuffer_addr >> 32);
    screen_info->lfb_size       = fb->framebuffer_pitch * fb->framebuffer_height;
    screen_info->lfb_width      = fb->framebuffer_width;
    screen_info->lfb_height     = fb->framebuffer_height;
    screen_info->lfb_depth      = fb->framebuffer_bpp;
    screen_info->lfb_linelength = fb->framebuffer_pitch;
    screen_info->red_size       = fb->red_mask_size;
    screen_info->red_pos        = fb->red_mask_shift;
    screen_info->green_size     = fb->green_mask_size;
    screen_info->green_pos      = fb->green_mask_shift;
    screen_info->blue_size      = fb->blue_mask_size;
    screen_info->blue_pos       = fb->blue_mask_shift;

    screen_info->orig_video_isVGA = VIDEO_TYPE_EFI;

    if (fb->edid != NULL) {
        memcpy(&table->edid_info, fb->edid, sizeof(table->edid_info));
    }

    struct efi_guid screen_info_table_guid = {0xe03fc20a, 0x85dc, 0x406e, {0xb9, 0x0e, 0x4a, 0xb5, 0x02, 0x37, 0x1d, 0x95}};
    efi_status ret = gBS->install_configuration_table(&screen_info_table_guid, table);

    if (ret != EFI_SUCCESS) {
        panic(true, "linux: failed to install screen info configuration table: '%X'", (uint64_t)ret);
    }

    p->screen_info = table;
}

static void prepare_efi_tables(struct boot_param *p, char *config) {
    efi_status ret = 0;

    {
        size_t req_width = 0, req_height = 0, req_bpp = 0;

        char *resolution = config_get_value(config, 0, "RESOLUTION");
        if (resolution != NULL) {
            parse_resolution(&req_width, &req_height, &req_bpp, resolution);
        }

        struct fb_info *fbs;
        size_t fbs_count;

        term_notready();

        // Linux corrects what the firmware is known to misreport itself, so
        // width and height exchanged here would be exchanged back.
        fb_init(&fbs, &fbs_count, req_width, req_height, req_bpp,
                !fb_flush_reliable(), false, false);

        // TODO(qookie): Let the user pick a framebuffer if there's > 1
        if (fbs_count > 0) {
            add_framebuffer(p, &fbs[0]);
        }
    }

    {
        struct linux_efi_memreserve *memreserve_table;

        ret = gBS->allocate_pool(EFI_LOADER_DATA, sizeof(*memreserve_table), (void **)&memreserve_table);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to allocate memory reservation table");
        }

        // No room for entries: the kernel chains on tables of its own.
        memreserve_table->capacity = 0;
        memreserve_table->count = 0;
        memreserve_table->next = 0;

        struct efi_guid memreserve_table_guid = { 0x888eb0c6, 0x8ede, 0x4ff5, { 0xa8, 0xf0, 0x9a, 0xee, 0x5c, 0xb9, 0x77, 0xc2}};
        ret = gBS->install_configuration_table(&memreserve_table_guid, memreserve_table);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to install memory reservation table: '%X'", (uint64_t)ret);
        }

        p->memreserve = memreserve_table;
    }

    if (p->module_base) {
        struct linux_efi_initrd *initrd_table;

        ret = gBS->allocate_pool(EFI_LOADER_DATA, sizeof(*initrd_table), (void **)&initrd_table);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to allocate Linux initrd table");
        }

        initrd_table->base = (size_t)p->module_base;
        initrd_table->size = p->module_size;

        struct efi_guid initrd_table_guid = { 0x5568e427, 0x68fc, 0x4f3d, { 0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68}};
        ret = gBS->install_configuration_table(&initrd_table_guid, initrd_table);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to install initrd");
        }

        p->initrd_table = initrd_table;
    }

    {
        // What gets copied in here is the map efi_leave_boot_services()
        // rebuilds out of the firmware's, which grows little from here on.
        size_t mmap_size = 0, mmap_key, desc_size;
        uint32_t desc_ver;
        ret = gBS->get_memory_map(&mmap_size, NULL, &mmap_key, &desc_size, &desc_ver);
        if (ret != EFI_BUFFER_TOO_SMALL) {
            panic(true, "linux: failed to get UEFI memory map size");
        }

        size_t descs_size = efi_rebuilt_mmap_max_size(mmap_size);
        if (descs_size == 0 || descs_size > SIZE_MAX - sizeof(struct linux_efi_boot_memmap)) {
            panic(true, "linux: UEFI memory map too large");
        }
        size_t buff_size = sizeof(struct linux_efi_boot_memmap) + descs_size;

        // Memory of this type is preserved until ACPI is enabled (UEFI 2.11
        // section 7.2), so the kernel cannot hand it out before reading the map.
        ret = gBS->allocate_pool(EFI_ACPI_RECLAIM_MEMORY, buff_size, (void **)&p->memmap);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to allocate UEFI memory map");
        }

        p->memmap->buff_size = buff_size;

        struct efi_guid memmap_table_guid = { 0x800f683f, 0xd08b, 0x423a, { 0xa2, 0x93, 0x96, 0x5c, 0x3c, 0x6f, 0xe2, 0xb4}};
        ret = gBS->install_configuration_table(&memmap_table_guid, p->memmap);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to install UEFI memory map");
        }
    }

#if defined(__loongarch__)
    // The kernel finds a device tree only in its own image or in this table.
    // With either key set, get_device_tree_blob() loaded the tree from it or
    // panicked.
    if (config_get_value(config, 0, "dtb_path") != NULL
     || config_get_value(NULL, 0, "global_dtb") != NULL) {
        size_t dtb_size = fdt_totalsize(p->dtb);
        void *dtb_table;

        // Preserved until ACPI is enabled (UEFI 2.11 section 7.2), unlike the
        // memory the tree was built in.
        ret = gBS->allocate_pool(EFI_ACPI_RECLAIM_MEMORY, dtb_size, &dtb_table);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to allocate device tree table");
        }

        memcpy(dtb_table, p->dtb, dtb_size);

        struct efi_guid dtb_table_guid = EFI_DTB_TABLE_GUID;
        ret = gBS->install_configuration_table(&dtb_table_guid, dtb_table);
        if (ret != EFI_SUCCESS) {
            panic(true, "linux: failed to install device tree table: '%X'", (uint64_t)ret);
        }
    }
#endif

    linux_install_efi_tpm_event_log();
    efi_leave_boot_services();
}

#if !defined(__loongarch__)
// Kernels do without runtime services when the runtime descriptors they get
// carry all-ones virtual addresses.
static void mark_runtime_unmapped(struct efi_memory_descriptor *map) {
    size_t entry_count = efi_mmap_size / efi_desc_size;
    for (size_t i = 0; i < entry_count; i++) {
        struct efi_memory_descriptor *entry = (void *)map + i * efi_desc_size;

        if (entry->attribute & EFI_MEMORY_RUNTIME) {
            entry->virtual_start = UINT64_MAX;
        }
    }
}
#endif

static void prepare_mmap(struct boot_param *p) {
    // The LoongArch kernel reads the map from its configuration table, and any
    // tree it gets was copied out before ExitBootServices().
#if !defined(__loongarch__)
    {
        void *dtb = p->dtb;
        int ret = fdt_set_chosen_uint64(dtb, "linux,uefi-mmap-start", (uint64_t)efi_mmap);
        if (ret < 0) {
            panic(true, "linux: failed to set UEFI memory map pointer: '%s'", fdt_strerror(ret));
        }

        ret = fdt_set_chosen_uint32(dtb, "linux,uefi-mmap-size", efi_mmap_size);
        if (ret < 0) {
            panic(true, "linux: failed to set UEFI memory map size: '%s'", fdt_strerror(ret));
        }

        ret = fdt_set_chosen_uint32(dtb, "linux,uefi-mmap-desc-size", efi_desc_size);
        if (ret < 0) {
            panic(true, "linux: failed to set UEFI memory map descriptor size: '%s'", fdt_strerror(ret));
        }

        ret = fdt_set_chosen_uint32(dtb, "linux,uefi-mmap-desc-ver", efi_desc_ver);
        if (ret < 0) {
            panic(true, "linux: failed to set UEFI memory map descriptor version: '%s'", fdt_strerror(ret));
        }
    }
#endif

    if (efi_mmap_size > p->memmap->buff_size - sizeof(struct linux_efi_boot_memmap)) {
        panic(false, "linux: UEFI memory map outgrew its configuration table");
    }

    p->memmap->map_size  = efi_mmap_size;
    p->memmap->desc_size = efi_desc_size;
    p->memmap->desc_ver  = efi_desc_ver;
    p->memmap->map_key   = efi_mmap_key;

    size_t efi_mmap_entry_count = efi_mmap_size / efi_desc_size;
    for (size_t i = 0; i < efi_mmap_entry_count; i++) {
        struct efi_memory_descriptor *entry = (void *)efi_mmap + i * efi_desc_size;

        if (entry->attribute & EFI_MEMORY_RUNTIME) {
            // LoongArch kernel requires the virtual address stays in the
            // privileged, direct-mapped window
            #if defined(__loongarch__)
                entry->virtual_start = entry->physical_start | (0x8ULL << 60);
            #else
                entry->virtual_start = entry->physical_start;
            #endif
        }
    }

    memcpy(&p->memmap->descs, efi_mmap, efi_mmap_size);

    efi_status status = gRT->set_virtual_address_map(efi_mmap_size, efi_desc_size, efi_desc_ver, efi_mmap);
    if (status != EFI_SUCCESS) {
#if defined(__loongarch__)
        // The kernel uses the runtime services table regardless of the
        // descriptors' virtual addresses, so it cannot do without the mapping.
        panic(false, "linux: failed to set UEFI virtual address map: '%X'", (uint64_t)status);
#else
        printv("linux: failed to set UEFI virtual address map: '%X', booting without runtime services\n", (uint64_t)status);
        mark_runtime_unmapped(efi_mmap);
        mark_runtime_unmapped(p->memmap->descs);
#endif
    }
}

#if defined(__aarch64__)
static void clean_range(const void *ptr, size_t len) {
    if (ptr == NULL || len == 0) {
        return;
    }

    uintptr_t base = (uintptr_t)ptr;
    uintptr_t end = CHECKED_ADD(base, len, return);
    clean_dcache_poc(base, end);
}

// Clean everything the kernel may read before enabling its MMU, and clean and
// invalidate the whole image_size span so dirty BSS lines from allocation
// cannot evict over MMU-off writes or shadow them once the MMU is enabled.
static void clean_handoff_aarch64(struct boot_param *p) {
    clean_inval_dcache_poc(
        (uintptr_t)p->kernel_base,
        (uintptr_t)p->kernel_base + p->kernel_alloc_size
    );
    inval_icache_pou((uintptr_t)p->kernel_base, (uintptr_t)p->kernel_base + p->kernel_size);

    clean_range(p->module_base, p->module_size);
    clean_range(p->dtb, fdt_totalsize(p->dtb));
    clean_range(efi_mmap, efi_mmap_size);
    clean_range(p->memmap, sizeof(struct linux_efi_boot_memmap) + efi_mmap_size);
    clean_range(p->screen_info, sizeof(struct linux_efi_screen_info));
    clean_range(p->memreserve, sizeof(struct linux_efi_memreserve));
    clean_range(p->initrd_table, sizeof(struct linux_efi_initrd));
    clean_range(gST, sizeof(struct efi_system_table));

    if (gST->configuration_table == NULL || gST->number_of_table_entries == 0) {
        return;
    }

    size_t tables_size = CHECKED_MUL(
        gST->number_of_table_entries, sizeof(struct efi_configuration_table), return
    );
    clean_range(gST->configuration_table, tables_size);

    struct efi_guid rng_guid = RNG_SEED_TABLE_GUID;
    struct efi_guid tpm_guid = LINUX_EFI_TPM_EVENT_LOG_GUID;

    for (size_t i = 0; i < gST->number_of_table_entries; i++) {
        struct efi_configuration_table *entry = &gST->configuration_table[i];
        if (entry->vendor_table == NULL) {
            continue;
        }

        if (memcmp(&entry->vendor_guid, &rng_guid, sizeof(struct efi_guid)) == 0) {
            uint32_t seed_size;
            memcpy(&seed_size, entry->vendor_table, sizeof(uint32_t));
            size_t len = offsetof(struct rng_seed_table, seed)
                       + MIN((size_t)seed_size, RNG_SEED_MAX);
            clean_range(entry->vendor_table, len);
        } else if (memcmp(&entry->vendor_guid, &tpm_guid, sizeof(struct efi_guid)) == 0) {
            struct linux_efi_tpm_event_log hdr;
            memcpy(&hdr, entry->vendor_table, sizeof(struct linux_efi_tpm_event_log));
            size_t len = sizeof(struct linux_efi_tpm_event_log) + (size_t)hdr.size;
            clean_range(entry->vendor_table, len);
        }
    }
}
#endif // defined(__aarch64__)

noreturn static void jump_to_kernel(struct boot_param *p) {
#if defined(__riscv)
    printv("linux: bsp hart %U, device tree blob at %p\n", (uint64_t)bsp_hartid, p->dtb);

    void (*kernel_entry)(uint64_t hartid, uint64_t dtb) = p->kernel_base;
    asm ("csrci   sstatus, 0x2\n\t"
         "csrw    sie, zero\n\t"
         "csrw    satp, zero\n\t"
         "sfence.vma\n\t"
         "fence.i\n\t");
    kernel_entry(bsp_hartid, (uint64_t)p->dtb);
#elif defined(__aarch64__)
    printv("linux: device tree blob at %p\n", p->dtb);

    void (*kernel_entry)(uint64_t dtb, uint64_t res0, uint64_t res1, uint64_t res2) = p->kernel_base;

    clean_handoff_aarch64(p);

    asm ("msr daifset, 0xF");

    // Disable MMU. A load issued after this takes the Device-nGnRnE attribute
    // and need not return what was written cacheably, so the handoff registers
    // are read here and nothing is read from memory again.
    if (current_el() == 2) {
        uint64_t sctlr;
        asm volatile ("mrs %0, sctlr_el2" : "=r"(sctlr));
        sctlr &= ~1;
        asm volatile ("msr sctlr_el2, %0\n\t"
                      "isb\n\t"
                      "mov x0, %1\n\t"
                      "mov x1, xzr\n\t"
                      "mov x2, xzr\n\t"
                      "mov x3, xzr\n\t"
                      "br %2"
                      :: "r"(sctlr), "r"((uint64_t)p->dtb), "r"(kernel_entry)
                      : "x0", "x1", "x2", "x3", "memory");
    } else {
        uint64_t sctlr;
        asm volatile ("mrs %0, sctlr_el1" : "=r"(sctlr));
        sctlr &= ~1;
        asm volatile ("msr sctlr_el1, %0\n\t"
                      "isb\n\t"
                      "mov x0, %1\n\t"
                      "mov x1, xzr\n\t"
                      "mov x2, xzr\n\t"
                      "mov x3, xzr\n\t"
                      "br %2"
                      :: "r"(sctlr), "r"((uint64_t)p->dtb), "r"(kernel_entry)
                      : "x0", "x1", "x2", "x3", "memory");
    }
#elif defined(__loongarch__)
    struct linux_header *header = p->kernel_base;

    // Older kernels give the entry point as a virtual address in the cached
    // direct-mapped window. Bits 47:0 are its physical address in either case.
    uint64_t entry_phys = header->kernel_entry & (((uint64_t)1 << 48) - 1);
    uint64_t entry_offset = entry_phys - header->load_offset;
    if (entry_offset >= p->kernel_size) {
        panic(false, "linux: kernel entry point lies outside the image");
    }
    void *entry = p->kernel_base + entry_offset;

    printv("linux: kernel entry point at %p\n", entry);

    sync_icache_range((uintptr_t)p->kernel_base, (uintptr_t)p->kernel_base + p->kernel_size);

    // The direct mapping windows the kernel expects to find. LoongArch
    // Reference Manual, Volume 1, 7.5.18: VSEG is bits 63:60, MAT bits 5:4 and
    // PLV0 bit 0. 2.1.7: MAT 0 is strongly-ordered uncached, 1 coherent cached
    // and 2 weakly-ordered uncached.
    uint64_t dmw0 = ((uint64_t)0x8 << 60) | (0 << 4) | 1;
    uint64_t dmw1 = ((uint64_t)0x9 << 60) | (1 << 4) | 1;
    uint64_t dmw2 = ((uint64_t)0xa << 60) | (2 << 4) | 1;

    // CSR.CRMD is CSR 0, with IE at bit 2 (7.4.1), and CSR.DMW0 to CSR.DMW3
    // are CSRs 0x180 to 0x183 (7.1). The mask register of csrxchg cannot be r0
    // or r1, which encode csrrd and csrwr (appendix B), hence t0.
    asm volatile (
        "li.d $t0, 0x4\n\t"
        "csrxchg $zero, $t0, 0x0\n\t"
        "csrwr %[dmw0], 0x180\n\t"
        "csrwr %[dmw1], 0x181\n\t"
        "csrwr %[dmw2], 0x182\n\t"
        "csrwr $zero, 0x183\n\t"
        "li.d $a0, 1\n\t"
        "move $a1, %[cmdline]\n\t"
        "move $a2, %[systab]\n\t"
        "jirl $zero, %[entry], 0"
        : [dmw0] "+r"(dmw0), [dmw1] "+r"(dmw1), [dmw2] "+r"(dmw2)
        : [cmdline] "r"(p->cmdline), [systab] "r"(gST), [entry] "r"(entry)
        : "$t0", "$a0", "$a1", "$a2", "memory"
    );
#endif
    __builtin_unreachable();
}

noreturn void linux_load(char *config, char *cmdline) {
    struct boot_param p;
    memset(&p, 0, sizeof(p));
    p.cmdline = cmdline;

    if (cmdline != NULL) {
        tpm_measure(TPM_PCR_BOOT_AUTH, TPM_EV_IPL,
                    cmdline, strlen(cmdline), "cmdline: ", cmdline);
    }

    struct file_handle *kernel_file;

    char *kernel_path = config_get_value(config, 0, "PATH");
    if (kernel_path == NULL) {
        kernel_path = config_get_value(config, 0, "KERNEL_PATH");
    }
    if (kernel_path == NULL) {
        panic(true, "linux: Kernel path not specified");
    }

    if (!terse) {
        print("linux: Loading kernel `%#`...\n", kernel_path);
    }

    if ((kernel_file = uri_open(kernel_path, MEMMAP_BOOTLOADER_RECLAIMABLE, false)) == NULL) {
        panic(true, "linux: failed to open kernel `%s`. Is the path correct?", kernel_path);
    }

    p.kernel_size = kernel_file->size;

    if (p.kernel_size < sizeof(struct linux_header)) {
        panic(true, "linux: kernel too small to contain a valid header");
    }

    struct linux_header tmp_hdr;
    fread(kernel_file, &tmp_hdr, 0, sizeof(tmp_hdr));

    const char *reason = verify_kernel(&tmp_hdr);
    if (reason)
        panic(true, "linux: invalid kernel image: %s", reason);

    // Use image_size from kernel header for total memory including BSS
    size_t kernel_alloc_size = p.kernel_size;
    if (tmp_hdr.image_size > kernel_alloc_size) {
        kernel_alloc_size = tmp_hdr.image_size;
    }

#if defined(__riscv) || defined(__aarch64__)
    size_t text_offset = tmp_hdr.text_offset;
#else
    size_t text_offset = 0;
#endif

#if defined(__aarch64__)
    // Pre-v3.17 arm64 kernels report image_size 0: assume text_offset 0x80000
    // and reserve generous headroom for the kernel's BSS and pagetables.
    if (tmp_hdr.image_size == 0) {
        text_offset = 0x80000;
        kernel_alloc_size = CHECKED_ADD(p.kernel_size, (size_t)64 * 1024 * 1024,
            panic(true, "linux: Kernel size overflow"));
    }
#endif

    p.kernel_alloc_size = kernel_alloc_size;

    size_t kernel_region_size = ALIGN_UP(CHECKED_ADD(text_offset, kernel_alloc_size, panic(true, "linux: Kernel size overflow")), 4096, panic(true, "linux: Alignment overflow"));

#if defined(__aarch64__)
    // Without the flag, memory below the image's base is out of the kernel's
    // linear map. With it, the image need only end within 48-bit physical
    // addresses, and stays near the modules, which are allocated top down.
    if (tmp_hdr.flags & LINUX_HEADER_FLAG_PHYS_PLACEMENT) {
        p.kernel_base = ext_mem_alloc_type_aligned_below(kernel_region_size,
            MEMMAP_KERNEL_AND_MODULES, 2 * 1024 * 1024, (uint64_t)1 << 48, false);
    } else {
        p.kernel_base = ext_mem_alloc_type_aligned_below(kernel_region_size,
            MEMMAP_KERNEL_AND_MODULES, 2 * 1024 * 1024, UINT64_MAX, true);
        // The modules, allocated top down, would otherwise land beyond the
        // window that the initrd must share with the image.
        p.module_limit = ALIGN_DOWN((uint64_t)(uintptr_t)p.kernel_base, (uint64_t)1 << 30) + ((uint64_t)32 << 30);
    }
#elif defined(__loongarch__)
    // A kernel that cannot relocate itself only runs at the physical address
    // it was linked for, which load_offset gives.
    if (memmap_alloc_range(tmp_hdr.load_offset, kernel_region_size,
            MEMMAP_KERNEL_AND_MODULES, MEMMAP_USABLE, false, false, false)) {
        p.kernel_base = (void *)(uintptr_t)tmp_hdr.load_offset;
        memset(p.kernel_base, 0, kernel_region_size);
    } else {
        p.kernel_base = ext_mem_alloc_type_aligned(kernel_region_size, MEMMAP_KERNEL_AND_MODULES, 2 * 1024 * 1024);
    }
#else
    p.kernel_base = ext_mem_alloc_type_aligned(kernel_region_size, MEMMAP_KERNEL_AND_MODULES, 2 * 1024 * 1024);
#endif
    p.kernel_base += text_offset;
    fread(kernel_file, p.kernel_base, 0, p.kernel_size);
    fclose(kernel_file);
    printv("linux: loaded kernel `%s` at %p, size %U\n", kernel_path, p.kernel_base, (uint64_t)p.kernel_size);

    tpm_measure_path(TPM_PCR_BOOT_AUTH, TPM_EV_IPL, "path: ", kernel_path);
    tpm_measure(TPM_PCR_LOADED_IMAGES, TPM_EV_IPL,
                p.kernel_base, p.kernel_size, "path: ", kernel_path);

    load_module(&p, config);

#if defined(__aarch64__)
    // arm64 requires the initrd within a 1 GiB-aligned, <=32 GiB window that
    // also covers the kernel image, otherwise Linux ignores it.
    if (p.module_base != NULL) {
        uint64_t kernel_base = (uint64_t)p.kernel_base;
        uint64_t initrd_base = (uint64_t)p.module_base;
        uint64_t window_base = ALIGN_DOWN(MIN(kernel_base, initrd_base), (uint64_t)1 << 30);
        uint64_t window_top  = MAX(kernel_base + kernel_alloc_size, initrd_base + p.module_size);
        if (window_top - window_base > ((uint64_t)32 << 30)) {
            panic(true, "linux: initrd does not fit within the 1 GiB-aligned 32 GiB window covering the kernel");
        }
    }
#endif

    p.dtb = get_device_tree_blob(config, 0x1000, true, true);

    prepare_device_tree_blob(&p);

    prepare_efi_tables(&p, config);

    prepare_mmap(&p);

    jump_to_kernel(&p);
}

#endif
