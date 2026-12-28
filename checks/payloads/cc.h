#ifndef CC_H
#define CC_H

#if defined(__x86_64__)

#include <stdbool.h>
#include <stdint.h>

// Handles the exceptions that cpuid, rdmsr, outb to an immediate port, and
// cc_mmio_read() raise in SEV-ES, SEV-SNP, and TDX guests, and does no harm
// elsewhere. map_shared returns where it maps a page as shared memory.
void cc_init(uintptr_t (*map_shared)(uint64_t physical));

// The bits of page table entries that mark private and shared memory, or 0,
// which cc_init() sets
extern uint64_t cc_private_bit;
extern uint64_t cc_shared_bit;

// Returns whether this is a TD whose host maps the memory there by 2MiB.
bool cc_td_is_2mib_page(uint64_t physical);

// Accepts a page of 4KiB, mapped as private memory at its own address, in an
// SEV-SNP guest or a TD. Returns whether it was unaccepted before.
bool cc_accept_page(uint64_t page);

// Has cc_accept_page() go by the SVSM that the secrets page tells of (AMD GHCB
// 56421 rev. 2.04, 2.8; SVSM 58019 rev. 1.01, Table 1).
void cc_find_svsm(const uint64_t *blob);

// The handlers know no other access to MMIO than this.
static inline uint32_t cc_mmio_read(const volatile uint32_t *address, uint64_t physical) {
    uint32_t value;
    asm volatile (
        "movl (%[address]), %[value]"
        : [value] "=a"(value)
        : [address] "D"(address), [physical] "S"(physical)
        : "memory"
    );
    return value;
}

#endif

#endif
