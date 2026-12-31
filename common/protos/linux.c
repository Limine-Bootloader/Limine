#if defined(UEFI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <efi.h>
#include <protos/linux.h>
#include <fs/file.h>
#include <lib/config.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/pe.h>
#include <lib/print.h>
#include <lib/tpm.h>
#include <mm/pmm.h>
#include <protos/chainload.h>

void linux_verify_kernel(const struct file_handle *kernel_file) {
    // An authenticated configuration already requires a matching kernel hash.
    if (!misc_firmware_secure_boot || config_authenticated) {
        return;
    }

    void *data = kernel_file->fd;
    uint64_t size = kernel_file->size;
    if (!kernel_file->is_memfile || data == NULL || size == 0 || size > SIZE_MAX
     || size - 1 > UINTPTR_MAX - (uintptr_t)data) {
        panic(false, "linux: Invalid kernel image buffer");
    }

    // Only the firmware's decision is needed. The native loader continues with
    // the same bytes, without reopening the file.
    struct efi_device_path_protocol *path = chainload_efi_file_path(kernel_file);
    pmm_release_uefi_image_space(pe_load_size(data, (size_t)size));
    efi_handle handle = NULL;
    efi_status status = gBS->load_image(
        false, efi_image_handle, path, data, (size_t)size, &handle
    );
    // EFI_SECURITY_VIOLATION can also leave an image loaded.
    efi_status unload = handle == NULL ? EFI_SUCCESS : gBS->unload_image(handle);
    efi_status release = gBS->free_pool(path);
    if (status != EFI_SUCCESS) {
        if (unload != EFI_SUCCESS) {
            panic(
                false, "efi: LoadImage failure (%X); UnloadImage failure (%X)",
                (uint64_t)status, (uint64_t)unload
            );
        }
        if (release != EFI_SUCCESS) {
            panic(
                false, "efi: LoadImage failure (%X); FreePool failure (%X)",
                (uint64_t)status, (uint64_t)release
            );
        }
        panic(false, "efi: LoadImage failure (%X)", (uint64_t)status);
    }
    if (handle == NULL) {
        panic(false, "efi: LoadImage returned NULL handle");
    }
    if (unload != EFI_SUCCESS) {
        panic(false, "efi: UnloadImage failure (%X)", (uint64_t)unload);
    }
    if (release != EFI_SUCCESS) {
        panic(false, "efi: Failed to free image data (%X)", (uint64_t)release);
    }
}

void linux_install_efi_tpm_event_log(void) {
    if (!tpm_present()) {
        return;
    }

    uint32_t format;
    void *log_data;
    size_t log_size;
    if (!tpm_get_event_log(&format, &log_data, &log_size)) {
        printv("linux: No TPM event log to pass on\n");
        return;
    }

    size_t preboot_size = tpm_get_final_events_preboot_size();
    struct linux_efi_tpm_event_log *table = NULL;
    struct efi_guid guid = LINUX_EFI_TPM_EVENT_LOG_GUID;
    efi_status status;

    if (log_size == 0) {
        printv("linux: TPM event log is empty, not passing it on\n");
        goto out;
    }
    // A truncated log can be smaller than the pre-boot events, so neither size
    // bounds the other.
    if (log_size > UINT32_MAX - sizeof(struct linux_efi_tpm_event_log)
     || preboot_size > UINT32_MAX) {
        printv("linux: TPM event log is too large to pass on\n");
        goto out;
    }

    // The kernel reads the table after ExitBootServices(), and memory of this
    // type is preserved until ACPI is enabled (UEFI 2.11 section 7.2).
    status = gBS->allocate_pool(EFI_ACPI_RECLAIM_MEMORY, sizeof(*table) + log_size,
                               (void **)&table);
    if (status != EFI_SUCCESS) {
        printv("linux: Failed to allocate the TPM event log table: %X\n", (uint64_t)status);
        goto out;
    }

    table->size = log_size;
    table->final_events_preboot_size = preboot_size;
    table->version = format;
    memcpy(table->log, log_data, log_size);

    status = gBS->install_configuration_table(&guid, table);
    if (status != EFI_SUCCESS) {
        printv("linux: Failed to install the TPM event log table: %X\n", (uint64_t)status);
        gBS->free_pool(table);
        goto out;
    }

    printv("linux: Installed TPM event log table at %p\n", table);

out:
    tpm_release_event_log();
}

// Linux efi_secureboot_mode values, enabled and disabled respectively.
uint8_t linux_secure_boot_mode(void) {
    return misc_firmware_secure_boot ? 3 : 2;
}

#endif
