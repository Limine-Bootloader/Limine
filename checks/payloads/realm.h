#ifndef REALM_H
#define REALM_H

#include <stdint.h>

// Returns the bit that marks addresses of shared memory, MMIO included, in an
// Arm CCA Realm, or 0 outside of one. The page is for its use alone.
uint64_t realm_shared_bit(uint64_t *page, uint64_t physical);

#endif
