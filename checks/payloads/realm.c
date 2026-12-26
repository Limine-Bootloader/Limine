#include <stdint.h>
#include <realm.h>

// Arm RMM DEN0137 2.0-rel0, B5.4.22 and B5.4.16
#define RSI_VERSION 0xc4000190
#define RSI_REALM_CONFIG 0xc4000196
#define RSI_VERSION_1_0 (1 << 16)

// Returns -1 for unknown functions, and where the machine has no SMC.
uint64_t realm_smc(uint64_t function, uint64_t argument);

uint64_t realm_shared_bit(uint64_t *page, uint64_t physical) {
    if (realm_smc(RSI_VERSION, RSI_VERSION_1_0) != 0
     || realm_smc(RSI_REALM_CONFIG, physical) != 0) {
        return 0;
    }

    // The caches are not seen while they are off.
    asm volatile (
        "dc civac, %[page]\n\t"
        "dsb sy"
        :
        : [page] "r"(page)
        : "memory"
    );
    // The configuration starts with the width of addresses, whose top bit
    // marks shared memory (Arm RMM DEN0137 2.0-rel0, A5.2.1 and B5.5.20).
    return (uint64_t)1 << (page[0] - 1);
}
