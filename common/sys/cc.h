#ifndef SYS__CC_H
#define SYS__CC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <mm/vmm.h>
#include <sys/gdt.h>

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

// Gives the range that an SVSM keeps to itself, which is empty without one.
void cc_svsm_memory(uint64_t *base, uint64_t *top);

// Returns whether the address is that of a page of a UEFI memory type. Only
// for use once boot services are gone.
bool cc_is_page_of_type(uint64_t address, uint32_t type);

// Returns whether the host is kept out of the guest's registers, so that what
// it emulates raises #VC or #VE.
bool cc_state_protected(void);

bool cc_x2apic_only(void);

// Accepts memory, aligned to 4KiB, or returns false where the guest cannot.
// Only for use once boot services are gone.
bool cc_accept_memory(uint64_t base, uint64_t top);

// Reserves what count application processors need for good. Only for use
// before boot services are left.
void cc_reserve_ap_memory(size_t count);

// Maps the processors' GHCBs as shared or as private memory.
void cc_map_ap_memory(pagemap_t pagemap, bool shared);

// Has the next processor of an SEV-ES guest start at a page below 1MiB on a
// SIPI, or returns false.
bool cc_set_ap_vector(uintptr_t page);

// What cc_snp_start_ap() starts a processor with
struct cc_ap_state {
    uint64_t rip, rsp, rbx;
    uint64_t cr0, cr3, cr4, efer;
    struct gdtr gdt;
};

bool cc_snp_start_ap(uint32_t lapic_id, const struct cc_ap_state *state);

// Panics where the host may still run the processor.
void cc_snp_stop_ap(uint32_t lapic_id);

// Handles the exceptions of MSRs, mmind(), and mmoutd() on the last processor
// started. Only for use on the page tables of cc_map_ap_memory().
void cc_handle_exceptions(void);

#endif

#endif
