#ifndef SYS__CC_H
#define SYS__CC_H

#include <stdbool.h>
#include <stdint.h>

#if defined(UEFI) && (defined(__x86_64__) || defined(__aarch64__))

// Returns the name of the kind of guest, or NULL outside of one. To be called
// once before boot services are left.
const char *cc_guest_name(void);

#endif

#if defined(UEFI) && defined(__x86_64__)

// Kinds of confidential computing guest
#define CC_GUEST_NONE 0
#define CC_GUEST_TDX 1
#define CC_GUEST_SEV 2
#define CC_GUEST_SEV_ES 3
#define CC_GUEST_SEV_SNP 4

int cc_guest(void);

// The bits of page table entries that mark private and shared memory, or 0
uint64_t cc_private_bit(void);
uint64_t cc_shared_bit(void);

// Returns the bit for the mapping of base, and lowers *top to where that
// changes. RAM is private, and anything else shared.
uint64_t cc_memory_bit(uint64_t base, uint64_t *top);

// Returns whether this is an L2 VM of a TD, which looks like an ordinary
// machine.
bool cc_is_td_under_paravisor(void);

// As cc_shared_bit(), but also for guests under a paravisor.
uint64_t cc_framebuffer_bit(uint64_t address);

bool cc_is_ram(uint64_t address);

uint64_t cc_memory_top(void);

// Returns whether the host is kept out of the guest's registers, so that what
// it emulates raises #VC or #VE.
bool cc_state_protected(void);

bool cc_x2apic_only(void);

// Accepts memory, aligned to 4KiB, or returns false where the guest cannot.
// Only for use once boot services are gone.
bool cc_accept_memory(uint64_t base, uint64_t top);

#endif

#endif
