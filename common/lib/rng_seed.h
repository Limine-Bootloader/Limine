#ifndef LIB__RNG_SEED_H
#define LIB__RNG_SEED_H

#if defined(UEFI)

#include <stddef.h>
#include <stdint.h>

// Defined by Linux, not by the UEFI specification.
#define RNG_SEED_TABLE_GUID \
    { 0x1ce1e5bc, 0x7ceb, 0x42f2, { 0x81, 0xe5, 0x8a, 0xad, 0xf1, 0x80, 0xf5, 0x7b } }

// Seed material past this many bytes goes unread.
#define RNG_SEED_MAX ((size_t)1024)

// UEFI is little-endian on every port (UEFI 2.11 section 1.9.1), so a native
// store yields the little-endian count the table wants.
struct rng_seed_table {
    uint32_t size;
    uint8_t seed[];
};

void rng_seed_install(void);

#endif // defined(UEFI)

#endif
