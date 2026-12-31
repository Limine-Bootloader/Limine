#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <drivers/gop.h>
#include <drivers/edid.h>
#include <mm/pmm.h>
#include <lib/misc.h>
#include <lib/libc.h>
#include <lib/print.h>

#define EDID_BLOCK_SIZE (sizeof(struct edid_info_struct))

static uint8_t edid_checksum(const uint8_t *block) {
    uint8_t sum = 0;
    for (size_t i = 0; i < EDID_BLOCK_SIZE; i++) {
        sum += block[i];
    }
    return sum;
}

// VESA E-EDID A2: the first eight bytes are a fixed pattern (3.3), and the
// reader is required to check that the whole 128-byte block sums to zero
// (3.11, note 3). A block that does not is used all the same, as what is wrong
// in it need not be the display's preferred mode.
static bool edid_is_valid(const struct edid_info_struct *edid) {
    _Static_assert(sizeof(struct edid_info_struct) == 128,
                   "EDID base block is 128 bytes");

    static const uint8_t magic[8] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00
    };

    if (memcmp(edid->header, magic, sizeof(magic)) != 0) {
        return false;
    }

    if (edid_checksum((const uint8_t *)edid) != 0) {
        printv("edid: Warning: The checksum is wrong.\n");
    }

    return true;
}

#if defined(BIOS)

#include <lib/real.h>

// VESA VBE/DDC 1.1, 3.2.2
static const uint8_t *read_edid_block(uint8_t number) {
    static uint8_t *buf = NULL;

    if (buf == NULL) {
        buf = conv_mem_alloc(EDID_BLOCK_SIZE);
    }
    memset(buf, 0, EDID_BLOCK_SIZE);

    struct rm_regs r = { 0 };
    r.eax = 0x4f15;
    r.ebx = 0x0001;
    r.edx = number;
    r.edi = (uint32_t)rm_off(buf);
    r.ds = (uint32_t)rm_seg(buf);
    r.es = r.ds;
    rm_int(0x10, &r, &r);

    return (r.eax & 0xffff) == 0x004f ? buf : NULL;
}

struct edid_info_struct *edid_get(size_t *size) {
    const struct edid_info_struct *base = (const void *)read_edid_block(0);
    if (base == NULL || !edid_is_valid(base)) {
        printv("edid: No valid EDID data.\n");
        return NULL;
    }

    size_t count = 1 + (size_t)base->extension_count;
    uint8_t *edid = ext_mem_alloc(count * EDID_BLOCK_SIZE);
    memcpy(edid, base, EDID_BLOCK_SIZE);

    // A BIOS that knows of no other blocks may give the first one again, or
    // nothing.
    size_t read = 1;
    for (; read < count; read++) {
        const uint8_t *block = read_edid_block((uint8_t)read);
        if (block == NULL || block[0] == 0 || edid_checksum(block) != 0) {
            break;
        }
        memcpy(edid + read * EDID_BLOCK_SIZE, block, EDID_BLOCK_SIZE);
    }

    printv("edid: Success.\n");
    *size = read * EDID_BLOCK_SIZE;
    return (void *)edid;
}

#endif

#if defined(UEFI)

#include <efi.h>

// The base block, and as many more as it can count
#define EDID_MAX_SIZE (256 * EDID_BLOCK_SIZE)

struct edid_info_struct *edid_get(efi_handle gop_handle, size_t *size) {
    // The active EDID is the discovered one or an override of it, but some
    // firmware only has a discovered one. Both protocols have the same layout.
    struct efi_guid guids[] = {
        EFI_EDID_ACTIVE_PROTOCOL_GUID,
        EFI_EDID_DISCOVERED_PROTOCOL_GUID
    };

    for (size_t i = 0; i < SIZEOF_ARRAY(guids); i++) {
        struct efi_edid_active_protocol *edid = NULL;
        efi_status status = gBS->handle_protocol(gop_handle, &guids[i], (void **)&edid);
        if (status != EFI_SUCCESS || edid->size_of_edid < EDID_BLOCK_SIZE
         || !edid_is_valid((const void *)edid->edid)) {
            continue;
        }

        // A size that no EDID has leaves only the base block to go by.
        bool whole = edid->size_of_edid % EDID_BLOCK_SIZE == 0
                  && edid->size_of_edid <= EDID_MAX_SIZE;
        *size = whole ? edid->size_of_edid : EDID_BLOCK_SIZE;
        struct edid_info_struct *copy = ext_mem_alloc(*size);
        memcpy(copy, edid->edid, *size);
        printv("edid: Success.\n");
        return copy;
    }

    printv("edid: No valid EDID data.\n");
    return NULL;
}

#endif
