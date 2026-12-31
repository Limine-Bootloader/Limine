#if defined(UEFI)

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <efi.h>
#include <protos/linux.h>
#include <lib/misc.h>
#include <lib/tpm.h>
#include <lib/print.h>
#include <lib/libc.h>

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

// The values are those of Linux's efi_secureboot_mode enum: 0 is unset, 2 is
// disabled, and 3 is enabled. Secure Boot that only the firmware enforces is
// neither of the latter: nothing has vouched for the kernel.
uint8_t linux_secure_boot_mode(void) {
    if (secure_boot_active) {
        return 3;
    }
    return misc_firmware_secure_boot ? 0 : 2;
}

#endif
