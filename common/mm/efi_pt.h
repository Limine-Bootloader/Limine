#ifndef MM__EFI_PT_H
#define MM__EFI_PT_H

#include <stdint.h>

#if defined(__x86_64__) && defined(UEFI)

// Panics where the firmware marks private memory by another bit than
// cc_private_bit(). To be called before page tables are changed.
void efi_pt_check_marks(void);

// Adds an identity map of free and unaccepted memory to the firmware's page
// tables. To be called again once boot services are gone, when it maps all
// memory that Limine or a kernel may use, as writable and executable, and,
// outside of confidential computing guests, the local APIC.
void efi_pt_map_all(void);

// Undoes that before memory is given back to the firmware.
void efi_pt_unmap_all(void);

// Returns the canonical address where a page is mapped as shared memory, or 0.
uintptr_t efi_pt_find_shared(uint64_t address);

// Maps a device's registers, uncached, where nothing is mapped. Only for use
// once boot services are gone. In confidential computing guests, they are
// mapped as shared memory until the next call, or efi_pt_unmap_device(), and
// an address of RAM panics.
void efi_pt_map_device(uint64_t base, uint64_t size);
void efi_pt_unmap_device(void);

void efi_pt_set_fb_wc(uint64_t base, uint64_t size);
void efi_pt_restore(void);

#endif

#endif
