#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#if defined(UEFI)
#   include <efi.h>
#endif
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/print.h>
#include <lib/trace.h>
#include <lib/real.h>
#include <lib/config.h>
#include <lib/uri.h>
#include <lib/bli.h>
#include <lib/rng_seed.h>
#include <lib/term.h>
#include <lib/tpm.h>
#include <fs/file.h>
#include <mm/efi_pt.h>
#include <mm/pmm.h>
#include <sys/cc.h>
#if defined(UEFI) && defined(__x86_64__)
#   include <sys/cpu.h>
#endif
#include <libfdt.h>

#if defined(UEFI)
struct efi_system_table *gST;
struct efi_boot_services *gBS;
struct efi_runtime_services *gRT;
efi_handle efi_image_handle;
struct efi_memory_descriptor *efi_mmap = NULL;
size_t efi_mmap_size = 0, efi_desc_size = 0, efi_mmap_key = 0;
uint32_t efi_desc_ver = 0;
#endif

#if defined(UEFI) && defined(__x86_64__)
// The handoff drops to 32-bit protected mode with paging off, so the code that
// does it (spinup_go32 and the *_spinup_32 routines) and its stack must be
// below 4GiB wherever the firmware loaded us. Copy them there.
extern symbol spinup_go32, spinup_go32_end;
extern symbol limine_spinup_32, limine_spinup_32_end;
extern symbol linux_spinup, linux_spinup_end;
extern symbol multiboot_spinup_32, multiboot_spinup_32_end;

// Consumed by common_spinup.
uintptr_t spinup_low_go32 = 0;
uintptr_t spinup_low_stack_top = 0;
uint32_t misc_spinup_cr0 = 0x11;
uint32_t misc_spinup_cr4 = 0;
uint32_t misc_spinup_efer = 0;
bool misc_spinup_keep_efer = false;

#define SPINUP_TRAMP_STACK_SIZE 4096

static struct {
    void *hi;
    void *lo;
} spinup_relocs[3];
static size_t spinup_relocs_n = 0;

static uint8_t *spinup_tramp_buf = NULL;
static size_t spinup_tramp_off = 0;

static void *spinup_stow(symbol hi_start, symbol hi_end) {
    size_t size = (uintptr_t)hi_end - (uintptr_t)hi_start;
    void *lo = spinup_tramp_buf + spinup_tramp_off;
    memcpy(lo, hi_start, size);
    spinup_tramp_off = ALIGN_UP(spinup_tramp_off + size, 16,
                                panic(false, "spinup: trampoline overflow"));
    return lo;
}

void prepare_spinup_tramp(void) {
    if (spinup_low_stack_top != 0) {
        return;
    }

    size_t total =
        ALIGN_UP((uintptr_t)spinup_go32_end - (uintptr_t)spinup_go32, 16,
                 panic(false, "spinup: trampoline overflow")) +
        ALIGN_UP((uintptr_t)limine_spinup_32_end - (uintptr_t)limine_spinup_32, 16,
                 panic(false, "spinup: trampoline overflow")) +
        ALIGN_UP((uintptr_t)linux_spinup_end - (uintptr_t)linux_spinup, 16,
                 panic(false, "spinup: trampoline overflow")) +
        ALIGN_UP((uintptr_t)multiboot_spinup_32_end - (uintptr_t)multiboot_spinup_32, 16,
                 panic(false, "spinup: trampoline overflow")) +
        SPINUP_TRAMP_STACK_SIZE;

    spinup_tramp_buf = ext_mem_alloc(total);
    spinup_tramp_off = 0;

    spinup_low_go32 = (uintptr_t)spinup_stow(spinup_go32, spinup_go32_end);

    spinup_relocs[spinup_relocs_n].hi = limine_spinup_32;
    spinup_relocs[spinup_relocs_n].lo = spinup_stow(limine_spinup_32, limine_spinup_32_end);
    spinup_relocs_n++;

    spinup_relocs[spinup_relocs_n].hi = linux_spinup;
    spinup_relocs[spinup_relocs_n].lo = spinup_stow(linux_spinup, linux_spinup_end);
    spinup_relocs_n++;

    spinup_relocs[spinup_relocs_n].hi = multiboot_spinup_32;
    spinup_relocs[spinup_relocs_n].lo = spinup_stow(multiboot_spinup_32, multiboot_spinup_32_end);
    spinup_relocs_n++;

    // Scratch stack grows down from the tail of the buffer.
    spinup_low_stack_top = ALIGN_DOWN((uintptr_t)spinup_tramp_buf + total, 16);

    // The paravisor may answer clearing EFER.NXE by a #GP (Intel TDX Module TD
    // Partitioning 354807-007, Table 23.2).
    if (cc_is_td_under_paravisor()) {
        misc_spinup_efer = 1 << 11;
    }

    // A TD cannot clear CR0.NE and EFER.LME, nor change CR4.MCE (Intel TDX
    // Module Base Specification 348549-009, 11.9 and Table 11.6). Where the
    // host does not see registers, writing EFER may raise an exception that
    // nothing handles here.
    if (cc_guest() == CC_GUEST_TDX) {
        misc_spinup_cr0 |= 1 << 5;
        misc_spinup_cr4 |= read_cr("4") & (1 << 6);
    }
    misc_spinup_keep_efer = cc_state_protected();
}

void *spinup_tramp_low(void *hi) {
    for (size_t i = 0; i < spinup_relocs_n; i++) {
        if (spinup_relocs[i].hi == hi) {
            return spinup_relocs[i].lo;
        }
    }
    panic(false, "spinup: request for an unknown trampoline routine");
}
#endif

bool editor_enabled = true;
bool help_hidden = false;
// Firmware policy applies even without an enrolled config checksum.
bool misc_firmware_secure_boot = false;
// Hashes on native resources also require an enrolled checksum.
bool secure_boot_active = false;

uint64_t usec_at_bootloader_entry;

#if defined(UEFI)
void misc_init_secure_boot(void) {
    struct efi_guid global_variable = EFI_GLOBAL_VARIABLE;
    uint32_t expected_attrs = EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS;
    uint32_t sb_attrs = 0;
    uint32_t sm_attrs = 0;
    uint8_t secure_boot = 0;
    uint8_t setup_mode = 0;
    size_t sb_size = sizeof(uint8_t);
    size_t sm_size = sizeof(uint8_t);
    efi_status sb_status = gRT->get_variable(
        L"SecureBoot", &global_variable, &sb_attrs, &sb_size, &secure_boot
    );
    bool sb_read = sb_status == EFI_SUCCESS && sb_size == sizeof(uint8_t);
    if (sb_status == EFI_NOT_FOUND || (sb_read && secure_boot == 0)) {
        return;
    }

    efi_status sm_status = gRT->get_variable(
        L"SetupMode", &global_variable, &sm_attrs, &sm_size, &setup_mode
    );
    bool sm_valid = sm_status == EFI_SUCCESS && sm_size == sizeof(uint8_t)
                 && (sm_attrs & expected_attrs) == expected_attrs && setup_mode <= 1;

    // Some firmware leaves SecureBoot set in Setup Mode.
    if (sm_valid && setup_mode == 1) {
        return;
    }

    // Some firmware reports SecureBoot without exposing SetupMode.
    if (!sb_read || secure_boot != 1 || (sb_attrs & expected_attrs) != expected_attrs
     || (sm_status != EFI_NOT_FOUND && !sm_valid)) {
        panic(false, "uefi: Cannot determine the firmware Secure Boot state");
    }

    misc_firmware_secure_boot = true;
    editor_enabled = false;
}

bool is_efi_serial_present(void) {
    efi_status status;
    struct efi_serial_io_protocol *serial_io = NULL;
    struct efi_guid serial_io_guid = EFI_SERIAL_IO_PROTOCOL_GUID;

    status = gBS->locate_protocol(&serial_io_guid, NULL, (void **)&serial_io);
    if (status) {
        return false;
    }

    if (serial_io == NULL) {
        return false;
    }

    uint32_t control;
    status = serial_io->get_control(serial_io, &control);
    if (status) {
        return false;
    }

    return true;
}
#endif

bool parse_resolution(size_t *width, size_t *height, size_t *bpp, const char *buf) {
    size_t res[3] = {0};
    size_t count = bpp != NULL ? 3 : 2;
    const char *first = buf;
    for (size_t i = 0; i < count; i++) {
        const char *last;
        uint64_t x = strtoui(first, &last, 10);
        if (first == last || x > SIZE_MAX) {
            return false;
        }
        res[i] = x;
        if (*last == '\0') {
            break;
        }
        if (i + 1 == count || (*last != 'x' && *last != 'X')) {
            return false;
        }
        first = last + 1;
    }

    if (res[0] == 0 || res[1] == 0) {
        return false;
    }

    *width = res[0];
    *height = res[1];
    if (bpp != NULL) {
        *bpp = res[2] != 0 ? res[2] : 32;
    }

    return true;
}

uint64_t sqrt(uint64_t value) {
    uint64_t rem = value;
    uint64_t root = 0;
    uint64_t place = (uint64_t)1 << 62;

    while (place > value) {
        place >>= 2;
    }

    // Binary long-hand method, settling one root bit per pass from the top.
    // On the pass for bit k, place is 4^k, root is the root so far times
    // 2^(k + 1), and rem is value less the square of the root so far, so
    // setting bit k grows that square by root + place, which must fit in rem.
    while (place != 0) {
        uint64_t trial = root + place;
        root >>= 1;
        if (rem >= trial) {
            rem -= trial;
            root += place;
        }
        place >>= 2;
    }

    return root;
}

size_t get_trailing_zeros(uint64_t val) {
    for (size_t i = 0; i < 64; i++) {
        if ((val & 1) != 0) {
            return i;
        }
        val >>= 1;
    }
    return 64;
}

// Gives a copy of the file, which is only read once, so that a tree that is
// asked for again, such as to be measured, is the one that was used.
static void *load_device_tree(char *path, size_t *size) {
    static char *loaded_path = NULL;
    static void *loaded = NULL;
    static size_t loaded_size = 0;

    if (loaded_path == NULL || strcmp(loaded_path, path) != 0) {
        // A URI the parser refuses panics whatever required says, since
        // ignoring one would silently drop a hash the config asked for.
        struct file_handle *file;
#if defined(__i386__)
        file = uri_open(path, MEMMAP_BOOTLOADER_RECLAIMABLE, false, NULL, NULL);
#else
        file = uri_open(path, MEMMAP_BOOTLOADER_RECLAIMABLE, false);
#endif
        if (file == NULL) {
            return NULL;
        }

        if (loaded_path != NULL) {
            pmm_free(loaded_path, strlen(loaded_path) + 1);
            pmm_free(loaded, loaded_size);
        }
        loaded_path = strdup(path);
        loaded = file->fd;
        loaded_size = file->size;
        fclose(file);

        printv("dtb: loaded dtb from file `%#`\n", path);
    }

    void *copy = ext_mem_alloc(loaded_size);
    memcpy(copy, loaded, loaded_size);
    *size = loaded_size;
    return copy;
}

void *get_device_tree_blob(const char *config, size_t extra_size,
                           bool measure, bool required) {
    int ret;

    size_t size = 0;
    void *dtb = NULL;

    if (!misc_firmware_secure_boot || config_authenticated) {
        char *dtb_path = NULL;
        bool soft_panic = false;
        if (config != NULL) {
            dtb_path = config_get_value(config, 0, "dtb_path");
            soft_panic = true;
            if (dtb_path == NULL) {
                dtb_path = config_get_value(NULL, 0, "global_dtb");
                soft_panic = false;
            }
        }
        if (dtb_path != NULL) {
            dtb = load_device_tree(dtb_path, &size);

            if (dtb == NULL && required) {
                panic(soft_panic, "dtb: Failed to open device tree blob with path `%#`. Is the path correct?", dtb_path);
            }

            if (dtb != NULL) {
                ret = fdt_check_full(dtb, size);
                if (ret != 0) {
                    if (required) {
                        panic(soft_panic, "dtb: Invalid device tree blob at `%#`: '%s'", dtb_path, fdt_strerror(ret));
                    }
                    pmm_free(dtb, size);
                    dtb = NULL;
                    size = 0;
                }
            }

            if (dtb != NULL) {
#if defined(UEFI)
                if (measure) {
                    tpm_measure_path(TPM_PCR_BOOT_AUTH, TPM_EV_IPL, "dtb_path: ", dtb_path);
                    tpm_measure(TPM_PCR_LOADED_IMAGES, TPM_EV_IPL,
                                dtb, size, "dtb_path: ", dtb_path);
                }
#endif
            }
        }
    }

#if defined(UEFI)
    if (!dtb) {
        struct efi_guid dtb_guid = EFI_DTB_TABLE_GUID;
        for (size_t i = 0; i < gST->number_of_table_entries; i++) {
            struct efi_configuration_table *cur_table = &gST->configuration_table[i];
            if (memcmp(&cur_table->vendor_guid, &dtb_guid, sizeof(struct efi_guid)) != 0) {
                continue;
            }
            if (cur_table->vendor_table == NULL
             || fdt_check_header(cur_table->vendor_table) != 0) {
                if (required) {
                    panic(true, "dtb: Invalid firmware device tree blob");
                }
                break;
            }
            size = fdt_totalsize(cur_table->vendor_table);
            if (measure) {
                tpm_measure(TPM_PCR_LOADED_IMAGES, TPM_EV_IPL,
                            cur_table->vendor_table, size, "efi_dtb", NULL);
            }
            dtb = ext_mem_alloc(size);
            ret = fdt_open_into(cur_table->vendor_table, dtb, size);
            if (ret < 0) {
                if (required) {
                    panic(true, "dtb: failed to resize new DTB");
                }
                pmm_free(dtb, size);
                dtb = NULL;
                size = 0;
            } else {
                printv("dtb: found dtb at %p via EFI\n", cur_table->vendor_table);
            }
            break;
        }
    }
#else
    (void)measure;
#endif

    if (extra_size == 0) {
        return dtb;
    }

    if (dtb) {
        printv("dtb: dtb has size %X\n", (uint64_t)size);

        size_t new_size = CHECKED_ADD(size, extra_size,
            panic(true, "dtb: size overflow"));
        void *new_tab = ext_mem_alloc(new_size);

        ret = fdt_open_into(dtb, new_tab, new_size);
        if (ret < 0) {
            if (required) {
                panic(true, "dtb: failed to resize new DTB");
            }
            pmm_free(new_tab, new_size);
            pmm_free(dtb, size);
            return NULL;
        }

        pmm_free(dtb, size);
        return new_tab;
    }

    dtb = ext_mem_alloc(extra_size);

    ret = fdt_create_empty_tree(dtb, extra_size);
    if (ret < 0) {
        panic(true, "dtb: failed to create a device tree blob: '%s'", fdt_strerror(ret));
    }

    ret = fdt_setprop_u32(dtb, 0, "#address-cells", 2);
    if (ret < 0) {
        panic(true, "dtb: failed to set #address-cells: '%s'", fdt_strerror(ret));
    }

    ret = fdt_setprop_u32(dtb, 0, "#size-cells", 1);
    if (ret < 0) {
        panic(true, "dtb: failed to set #size-cells: '%s'", fdt_strerror(ret));
    }

    return dtb;
}

#if defined(UEFI)

#if defined(__riscv)

struct efi_riscv_efi_boot_protocol *get_riscv_boot_protocol(void) {
    struct efi_guid boot_proto_guid = EFI_RISCV_EFI_BOOT_PROTOCOL_GUID;
    struct efi_riscv_efi_boot_protocol *proto;

    // LocateProtocol() is available from EFI version 1.1
    if (gBS->hdr.revision >= ((1 << 16) | 10)) {
        if (gBS->locate_protocol(&boot_proto_guid, NULL, (void **)&proto) == EFI_SUCCESS) {
            return proto;
        }
    }

    size_t bufsz = 0;
    if (gBS->locate_handle(EFI_BY_PROTOCOL, &boot_proto_guid, NULL, &bufsz, NULL) != EFI_BUFFER_TOO_SMALL) {
        return NULL;
    }

    size_t handles_alloc = bufsz;
    efi_handle *handles_buf = ext_mem_alloc(handles_alloc);
    if (handles_buf == NULL)
        return NULL;

    if (bufsz < sizeof(efi_handle))
        goto error;

    if (gBS->locate_handle(EFI_BY_PROTOCOL, &boot_proto_guid, NULL, &bufsz, handles_buf) != EFI_SUCCESS) {
        goto error;
    }

    if (gBS->handle_protocol(handles_buf[0], &boot_proto_guid, (void **)&proto) != EFI_SUCCESS)
        goto error;

    pmm_free(handles_buf, handles_alloc);
    return proto;

error:
    pmm_free(handles_buf, handles_alloc);
    return NULL;
}

#endif

no_unwind bool efi_boot_services_exited = false;

size_t efi_rebuilt_mmap_max_size(size_t mmap_size) {
    // Slack for what allocations add to the map before its final read.
    size_t size = CHECKED_ADD(mmap_size, (size_t)4096, return 0);
    // Cutting a descriptor at both edges of every region we own can add two
    // descriptors per region on top of the firmware's own.
    size_t split_slack = CHECKED_MUL((size_t)untouched_memmap_entries, (size_t)2, return 0);
    split_slack = CHECKED_MUL(split_slack, efi_desc_size, return 0);
    return CHECKED_ADD(CHECKED_MUL(size, (size_t)2, return 0), split_slack, return 0);
}

bool efi_leave_boot_services(void) {
    efi_status status;

    // Pull entropy from EFI_RNG_PROTOCOL while it's still callable and
    // publish it for the kernel to mix into its early RNG state.
    rng_seed_install();

    // Every path past this point ends with the allocator locked out, and
    // panic() reaches term_fallback(), so build its terminal now.
    term_prepare_post_ebs();

    // Free the buffer init_memmap left us; the loop below manages
    // allocation lifetime itself.
    status = gBS->free_pool(efi_mmap);
    if (status) {
        goto fail;
    }
    efi_mmap = NULL;

    struct efi_memory_descriptor *efi_copy = NULL;
    size_t efi_mmap_alloc = 0;
    size_t efi_copy_alloc = 0;

    bli_on_boot();

    for (size_t retries = 0; ; retries++) {
        if (retries == 128) {
            goto fail;
        }

        efi_mmap_size = efi_mmap_alloc;
        status = gBS->get_memory_map(&efi_mmap_size, efi_mmap, &efi_mmap_key,
                                   &efi_desc_size, &efi_desc_ver);

        // The rebuild strides by this call's size, not an earlier call's.
        if (efi_desc_size < sizeof(struct efi_memory_descriptor)) {
            goto fail;
        }

        if (status == EFI_BUFFER_TOO_SMALL) {
            // Map grew (or first iteration). Free both buffers and
            // reallocate, with slack for the descriptors AllocatePool
            // itself may add.
            if (efi_mmap != NULL) {
                gBS->free_pool(efi_mmap);
                efi_mmap = NULL;
            }
            if (efi_copy != NULL) {
                gBS->free_pool(efi_copy);
                efi_copy = NULL;
            }
            efi_mmap_alloc = efi_mmap_size + 4096;
            status = gBS->allocate_pool(EFI_LOADER_DATA, efi_mmap_alloc,
                                       (void **)&efi_mmap);
            if (status) {
                goto fail;
            }
            efi_copy_alloc = efi_rebuilt_mmap_max_size(efi_mmap_size);
            if (efi_copy_alloc == 0) {
                goto fail;
            }
            status = gBS->allocate_pool(EFI_LOADER_DATA, efi_copy_alloc,
                                       (void **)&efi_copy);
            if (status) {
                goto fail;
            }
            continue;
        }
        if (status) {
            goto fail;
        }

        // Be gone, UEFI!
        status = gBS->exit_boot_services(efi_image_handle, efi_mmap_key);
        if (status == EFI_SUCCESS) {
            // The map rebuild below can panic, and term_fallback() picks its
            // backend off this flag: the console protocol is already gone.
            efi_boot_services_exited = true;
            break;
        }
        // Map key invalidated by an allocation - retry.
    }

    const size_t EFI_COPY_MAX_ENTRIES = efi_copy_alloc / efi_desc_size;

#if defined(__x86_64__)
    uint64_t svsm_base, svsm_top;
    cc_svsm_memory(&svsm_base, &svsm_top);
#endif

#if defined(__x86_64__) || defined(__i386__)
    asm volatile ("cli" ::: "memory");
#elif defined(__aarch64__)
    asm volatile ("msr daifset, #15" ::: "memory");
#elif defined(__riscv)
    asm volatile ("csrci sstatus, 0x2" ::: "memory");
#elif defined(__loongarch64)
    asm volatile ("csrxchg $r0, %0, 0x0" :: "r" (0x4) : "memory");
#else
#error Unknown architecture
#endif

    // Go through new EFI memmap and free up bootloader entries
    size_t entry_count = efi_mmap_size / efi_desc_size;

    size_t efi_copy_i = 0;

    for (size_t i = 0; i < entry_count; i++) {
        struct efi_memory_descriptor *orig_entry = (void *)efi_mmap + i * efi_desc_size;

        if (orig_entry->number_of_pages == 0) {
            continue;
        }

        uint64_t base = orig_entry->physical_start;
        uint64_t top = base + orig_entry->number_of_pages * 4096;

        // Emit the descriptor in runs, cut wherever it crosses the edge of a
        // region we own. Firmware is free to describe several of our regions
        // with one descriptor, so matching just one of them would leave the
        // others held as loader memory.
        for (uint64_t cur = base; cur < top;) {
            uint64_t run_top = top;
            uint32_t type = orig_entry->type;

#if defined(__x86_64__)
            // As in init_memmap().
            if (cur < svsm_base) {
                run_top = MIN(run_top, svsm_base);
            } else if (cur < svsm_top) {
                type = EFI_RESERVED_MEMORY_TYPE;
                run_top = MIN(run_top, svsm_top);
            }
#endif

            for (size_t j = 0; j < untouched_memmap_entries; j++) {
                if (untouched_memmap[j].type != MEMMAP_USABLE)
                    continue;

                uint64_t reg_base = untouched_memmap[j].base;
                uint64_t reg_top = CHECKED_ADD(reg_base, untouched_memmap[j].length, continue);

                if (cur >= reg_base && cur < reg_top) {
                    type = EFI_CONVENTIONAL_MEMORY;
                    if (reg_top < run_top) {
                        run_top = reg_top;
                    }
                    break;
                }

                if (reg_base > cur && reg_base < run_top) {
                    run_top = reg_base;
                }
            }

#if defined(__x86_64__)
            // See MISC_UNACCEPTED_UNIT.
            if (type == EFI_UNACCEPTED_MEMORY_TYPE) {
                uint64_t unit_top = cur + MISC_UNACCEPTED_UNIT - cur % MISC_UNACCEPTED_UNIT;
                if (cur % MISC_UNACCEPTED_UNIT == 0 && unit_top <= run_top) {
                    run_top = ALIGN_DOWN(run_top, MISC_UNACCEPTED_UNIT);
                } else {
                    run_top = MIN(run_top, unit_top);
                }
            }
#endif

            struct efi_memory_descriptor *new_entry = (void *)efi_copy
                                                    + efi_copy_i * efi_desc_size;
            memcpy(new_entry, orig_entry, efi_desc_size);
            new_entry->physical_start = cur;
            new_entry->number_of_pages = (run_top - cur) / 4096;
            new_entry->type = type;
            if (cur != base) {
                new_entry->virtual_start = 0;
            }

            efi_copy_i++;
            if (efi_copy_i == EFI_COPY_MAX_ENTRIES) {
                panic(false, "efi: New memory map exhausted");
            }

            cur = run_top;
        }
    }

    efi_mmap = efi_copy;
    efi_mmap_size = efi_copy_i * efi_desc_size;

    // The firmware may have allocated what we never claimed, and anything
    // allocated from here on must not land on it.
    pmm_leave_firmware_allocations();

#if defined(__x86_64__)
    efi_pt_map_all();

    // Kernels that do not accept memory must not use what is still unaccepted.
    for (size_t offset = 0; offset < efi_mmap_size; offset += efi_desc_size) {
        const struct efi_memory_descriptor *entry = (const void *)efi_mmap + offset;
        if (entry->type == EFI_UNACCEPTED_MEMORY_TYPE) {
            uint64_t length = CHECKED_MUL(entry->number_of_pages, 4096, continue);
            memmap_alloc_range(
                entry->physical_start, length, MEMMAP_RESERVED, 0, true, false, true
            );
        }
    }
#endif

    printv("efi: Exited boot services.\n");

    return true;

fail:
    panic(false, "efi: Failed to exit boot services");
}

#endif
