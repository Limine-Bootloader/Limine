#ifndef DRIVERS__DISK_H
#define DRIVERS__DISK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <lib/part.h>

#if defined(UEFI)

#include <efi.h>

struct volume *disk_volume_from_efi_handle(efi_handle handle);

#endif

#define DISK_SUCCESS 0
#define DISK_NO_MEDIA 1
#define DISK_FAILURE 2

#if defined(BIOS)
// `boot_drive` is the drive stage 1 booted from, or 0 where it booted from no
// drive at all. `booted_from_cd` says that it was a CD's stage 1.
void disk_create_index(uint8_t boot_drive, bool booted_from_cd);
#elif defined(UEFI)
void disk_create_index(void);
// Connect all storage controllers, also those a driver has bound, as Fast Boot
// firmware may have connected only the boot disk of one, and index the volumes
// that appear. Only the first call does so; returns whether there were any.
bool disk_connect_all(void);
#endif
// `retry` has a read that fails tried again, where that can help.
int disk_read_sectors(
    struct volume *volume,
    void *buf,
    uint64_t block,
    size_t count,
    bool retry
);

#endif
