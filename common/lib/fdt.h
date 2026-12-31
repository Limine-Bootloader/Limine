#ifndef LIB__FDT_H
#define LIB__FDT_H

#include <stdint.h>

// Has pmm_reserve_range() reserve all memory that a device tree reserves.
void fdt_reserve_memory(const void *fdt);

#if defined(UEFI)
// Does the same for the firmware's device tree, if it has one. Only for use
// before anything is allocated.
void fdt_reserve_firmware_memory(void);
#endif

#if !defined(__x86_64__) && !defined(__i386__)

int fdt_set_chosen_string(void *fdt, const char *name, const char *value);
int fdt_set_chosen_uint64(void *fdt, const char *name, uint64_t value);
int fdt_set_chosen_uint32(void *fdt, const char *name, uint32_t value);

#endif

#endif
