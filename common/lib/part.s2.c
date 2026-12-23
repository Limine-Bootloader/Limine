#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <lib/part.h>
#include <drivers/disk.h>
#if defined(BIOS)
#  include <lib/real.h>
#endif
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/print.h>
#include <mm/pmm.h>
#include <fs/file.h>

#define CACHE_NOT_READY 0
#define CACHE_READY 1

// Caches the block, or, where the medium ends within it or has a bad sector in
// it, what can be read of it from `sector`, which counts from its start.
static bool cache_block(struct volume *volume, uint64_t block, size_t sector) {
    bool in_part = volume->cache_status == CACHE_READY && block == volume->cached_block;
    if (in_part && sector >= volume->cached_first
     && sector - volume->cached_first < volume->cached_count) {
        return true;
    }

    volume->cache_status = CACHE_NOT_READY;

    if (volume->cache == NULL) {
        size_t alignment = 4096;
#if defined(UEFI)
        // ReadBlocks fills the cache directly, so it must be aligned to IoAlign,
        // which UEFI 2.11 13.9 limits to 0, 1, or a power of two: any other
        // value is taken as 1, as for the unique sector pool in drivers/disk.
        uint32_t io_align = volume->block_io->media->io_align;
        if (io_align > alignment && (io_align & (io_align - 1)) == 0) {
            alignment = io_align;
        }
#endif
        volume->cache = ext_mem_alloc_type_aligned(
            CHECKED_MUL((uint64_t)volume->fastest_xfer_size, (uint64_t)volume->sector_size,
                panic(false, "cache_block: block size overflow")),
            MEMMAP_BOOTLOADER_RECLAIMABLE, alignment);
    }

    if (volume->first_sect % (volume->sector_size / 512)) {
        return false;
    }

    uint64_t first_sect = volume->first_sect / (volume->sector_size / 512);

    // The whole block has already failed where only a part of it is cached.
    size_t first = in_part ? sector : 0;
    uint64_t xfer_size = volume->fastest_xfer_size - first;

    uint64_t block_offset = CHECKED_MUL(block, (uint64_t)volume->fastest_xfer_size, return false);
    uint64_t read_sector = CHECKED_ADD(first_sect, block_offset + first, return false);

    // Clamp xfer_size to remaining sectors in volume
    if (volume->sect_count != (uint64_t)-1) {
        // Rounded up because volume_read() bounds by sect_count * 512, so it
        // admits the bytes of a trailing sector the volume only partly owns.
        uint64_t volume_sectors = DIV_ROUNDUP(volume->sect_count,
            (uint64_t)(volume->sector_size / 512), return false);
        uint64_t end_sector = first_sect + MIN(volume_sectors, UINT64_MAX - first_sect);
        if (read_sector >= end_sector) {
            return false;
        }
        uint64_t remaining = end_sector - read_sector;
        if (xfer_size > remaining) {
            xfer_size = remaining;
        }
    }

    // A drive can take seconds to fail a read, so few are made: the first
    // alone is retried, and those after it are of half as many sectors each.
    for (bool retry = true; ; retry = false) {
        int ret = disk_read_sectors(volume, volume->cache, read_sector, xfer_size, retry);
        if (ret == DISK_SUCCESS) {
            break;
        }
        if (ret == DISK_NO_MEDIA || (first == sector && xfer_size == 1)) {
            return false;
        }
        if (first != sector) {
            read_sector += sector - first;
            xfer_size -= sector - first;
            first = sector;
        } else {
            xfer_size /= 2;
        }
    }

    volume->cache_status = CACHE_READY;
    volume->cached_block = block;
    volume->cached_first = first;
    volume->cached_count = xfer_size;

    return true;
}

bool volume_read(struct volume *volume, void *buffer, uint64_t loc, uint64_t count) {
    if (volume->pxe) {
        panic(false, "Attempted volume_read() on pxe");
    }

    if (volume->fastest_xfer_size == 0
     || volume->sector_size < 512 || volume->sector_size % 512 != 0) {
        return false;
    }

    if (volume->sect_count != (uint64_t)-1) {
        // sect_count is always in 512-byte sectors for both whole disks and partitions
        uint64_t part_size = CHECKED_MUL(volume->sect_count, 512, return false);
        if (loc >= part_size || count > part_size - loc) {
            return false;
        }
    }

    uint64_t block_size = volume->fastest_xfer_size * volume->sector_size;

    uint64_t progress = 0;
    while (progress < count) {
        uint64_t block = (loc + progress) / block_size;
        uint64_t offset = (loc + progress) % block_size;

        if (!cache_block(volume, block, offset / volume->sector_size)) {
            return false;
        }

        offset -= volume->cached_first * volume->sector_size;
        uint64_t cached = volume->cached_count * volume->sector_size;

        uint64_t chunk = count - progress;
        if (chunk > cached - offset) {
            chunk = cached - offset;
        }

        memcpy(buffer + progress, &volume->cache[offset], chunk);
        progress += chunk;
    }

    return true;
}

static bool partition_range_valid(struct volume *volume,
                                  uint64_t first_sect, uint64_t sect_count) {
    if (sect_count == 0) {
        return false;
    }

    uint64_t end_sect = CHECKED_ADD(first_sect, sect_count, return false);

    if (volume->sect_count != (uint64_t)-1 && end_sect > volume->sect_count) {
        return false;
    }

    return true;
}

struct gpt_table_header {
    // the head
    char     signature[8];
    uint32_t revision;
    uint32_t header_size;
    uint32_t crc32;
    uint32_t _reserved0;

    // the partitioning info
    uint64_t my_lba;
    uint64_t alternate_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;

    // the guid
    struct guid disk_guid;

    // entries related
    uint64_t partition_entry_lba;
    uint32_t number_of_partition_entries;
    uint32_t size_of_partition_entry;
    uint32_t partition_entry_array_crc32;
} __attribute__((packed));

struct gpt_entry {
    struct guid partition_type_guid;

    struct guid unique_partition_guid;

    uint64_t starting_lba;
    uint64_t ending_lba;

    uint64_t attributes;

    uint16_t partition_name[36];
} __attribute__((packed));

// Bitwise: this is stage 2, where a table costs more space than the loop costs
// time over the few kilobytes a GPT occupies.
static uint32_t crc32_update(uint32_t crc, const void *buffer, size_t count) {
    const uint8_t *bytes = buffer;

    for (size_t i = 0; i < count; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xedb88320 : crc >> 1;
        }
    }

    return crc;
}

// Streamed so a header claiming a whole block, or an entry array, needs no
// buffer of its own.
static bool crc32_volume_range(struct volume *volume, uint64_t loc,
                               uint64_t count, uint32_t *crc) {
    uint8_t chunk[512];

    while (count > 0) {
        uint64_t step = count < sizeof(chunk) ? count : sizeof(chunk);
        if (!volume_read(volume, chunk, loc, step)) {
            return false;
        }
        *crc = crc32_update(*crc, chunk, step);
        loc += step;
        count -= step;
    }

    return true;
}

// 64 times the 16384 bytes UEFI requires be reserved for the entry array.
#define GPT_MAX_ARRAY_SIZE (1024 * 1024)

// UEFI 2.11 section 5.3.2 requires four checks before a GPT may be used: the
// signature, the header CRC, that MyLBA names the block the header was read
// from, and the entry array CRC.
static bool gpt_verify_header(struct volume *volume,
                              struct gpt_table_header *header,
                              uint64_t header_lba, int lb_size,
                              uint64_t *budget) {
    if (strncmp(header->signature, "EFI PART", 8)) {
        return false;
    }

    if (header->revision != 0x00010000) {
        return false;
    }

    // HeaderSize bounds the CRC's extent, and is itself bounded by the defined
    // fields below and the header's own block above.
    if (header->header_size < sizeof(struct gpt_table_header)
     || (uint64_t)header->header_size > (uint64_t)lb_size) {
        return false;
    }

    if (header->my_lba != header_lba) {
        return false;
    }

    uint64_t header_loc = CHECKED_MUL(header_lba, (uint64_t)lb_size, return false);

    struct gpt_table_header zeroed = *header;
    zeroed.crc32 = 0;

    uint32_t crc = crc32_update(0xffffffff, &zeroed, sizeof(zeroed));
    if (header->header_size > sizeof(zeroed)) {
        uint64_t tail = CHECKED_ADD(header_loc, sizeof(zeroed), return false);
        if (!crc32_volume_range(volume, tail,
                                header->header_size - sizeof(zeroed), &crc)) {
            return false;
        }
    }

    if (~crc != header->crc32) {
        return false;
    }

    // "shall be set to a value of 128 x 2^n", which is to say a power of two no
    // smaller than an entry. Revisions before 2.8 allowed any multiple of 8.
    uint32_t entry_size = header->size_of_partition_entry;
    if (entry_size < sizeof(struct gpt_entry)
     || (entry_size & (entry_size - 1)) != 0) {
        return false;
    }

    uint64_t array_size = CHECKED_MUL((uint64_t)header->number_of_partition_entries,
                                      (uint64_t)entry_size, return false);
    if (array_size == 0) {
        return false;
    }

    // A resource limit, not a conformance one: the specification states no
    // maximum, and the geometry below cannot supply one because it bounds the
    // array by FirstUsableLBA, which the same table writes.
    if (array_size > GPT_MAX_ARRAY_SIZE || array_size > *budget) {
        return false;
    }

    // The array is reserved outside the usable range: it precedes FirstUsableLBA
    // on the primary, and follows LastUsableLBA and precedes its own header on
    // the alternate.
    uint64_t array_lba = header->partition_entry_lba;
    uint64_t array_blocks = (array_size + (uint64_t)lb_size - 1) / (uint64_t)lb_size;
    uint64_t array_end = CHECKED_ADD(array_lba, array_blocks, return false);

    if (header->first_usable_lba > header->last_usable_lba) {
        return false;
    }

    if (array_lba < header->first_usable_lba) {
        if (array_end > header->first_usable_lba) {
            return false;
        }
    } else if (array_lba <= header->last_usable_lba || array_end > header_lba) {
        return false;
    }

    if (volume->sect_count != (uint64_t)-1) {
        // Only the array has to be readable: LastUsableLBA is the table's claim
        // about the medium, and partition_range_valid() bounds each entry.
        uint64_t device_blocks = volume->sect_count / (uint64_t)(lb_size / 512);
        if (array_end > device_blocks) {
            return false;
        }
    }

    uint64_t array_loc = CHECKED_MUL(array_lba, (uint64_t)lb_size, return false);

    *budget -= array_size;

    crc = 0xffffffff;
    if (!crc32_volume_range(volume, array_loc, array_size, &crc)) {
        return false;
    }

    return ~crc == header->partition_entry_array_crc32;
}

// Enumeration asks for one partition index at a time, so without this the entry
// array is verified once per index, and its size is set by the table being
// verified. Re-reading the header and comparing it is cheap where recomputing
// the array CRC is not.
static struct volume *gpt_memo_volume = NULL;
static struct gpt_table_header gpt_memo_header;
static uint64_t gpt_memo_lba;
static int gpt_memo_lb_size;

// A volume with no valid GPT is asked again for every partition index, and
// answering costs the whole search: three block sizes, up to three blocks
// tried at each. Confirmed by re-reading rather than on the pointer alone, so
// a recycled volume cannot inherit the answer.
static struct volume *gpt_memo_none_volume = NULL;
static struct gpt_table_header gpt_memo_none_block;
static bool gpt_memo_none_readable;

static bool gpt_memo_none_hit(struct volume *volume) {
    struct gpt_table_header fresh;

    if (gpt_memo_none_volume != volume) {
        return false;
    }

    if (!volume_read(volume, &fresh, 512, sizeof(fresh))) {
        return !gpt_memo_none_readable;
    }

    return gpt_memo_none_readable
        && memcmp(&fresh, &gpt_memo_none_block, sizeof(fresh)) == 0;
}

static void gpt_memo_none_store(struct volume *volume) {
    gpt_memo_none_volume = volume;
    gpt_memo_none_readable = volume_read(volume, &gpt_memo_none_block, 512,
                                         sizeof(gpt_memo_none_block));
}

static bool gpt_memo_hit(struct volume *volume,
                         struct gpt_table_header *header, int *lb_size) {
    struct gpt_table_header fresh;

    if (gpt_memo_volume != volume) {
        return false;
    }

    uint64_t loc = CHECKED_MUL(gpt_memo_lba, (uint64_t)gpt_memo_lb_size,
                               return false);

    if (!volume_read(volume, &fresh, loc, sizeof(fresh))
     || memcmp(&fresh, &gpt_memo_header, sizeof(fresh)) != 0) {
        return false;
    }

    *header = gpt_memo_header;
    *lb_size = gpt_memo_lb_size;
    return true;
}

static void gpt_memo_store(struct volume *volume,
                           const struct gpt_table_header *header,
                           uint64_t header_lba, int lb_size) {
    gpt_memo_volume = volume;
    gpt_memo_header = *header;
    gpt_memo_lba = header_lba;
    gpt_memo_lb_size = lb_size;
}

// A hybrid MBR carries its 0xEE entry beside the real ones, so it counts too.
static bool gpt_protective_mbr(struct volume *volume) {
    for (int i = 0; i < 4; i++) {
        uint8_t type;

        if (!volume_read(volume, &type, 0x1be + 16 * i + 4, sizeof(type))) {
            return false;
        }

        if (type == 0xee) {
            return true;
        }
    }

    return false;
}

// UEFI 2.11 section 5.3.2 requires falling back to the alternate header when the
// primary does not verify, and places it in the last block. A disk imaged onto a
// larger one keeps its alternate where the smaller one ended, so the block the
// primary names is tried after the last block rather than instead of it: a
// genuine alternate at the end wins over whatever a corrupt primary points at.
static bool gpt_locate_header(struct volume *volume,
                              struct gpt_table_header *header, int *lb_size) {
    // The size a table was written for belongs to the image, not to the medium
    // it ends up on: a 512-byte-LBA GPT reads correctly from 2048-byte optical
    // media, which is what an ISOHYBRID is. So this is probed rather than taken
    // from the volume's sector size. 2048 is optical.
    int lb_guesses[] = {
        512,
        2048,
        4096
    };

    // A header that fails its array CRC has already paid for it, so the budget
    // covers the two locations the recovery rule names rather than one call.
    uint64_t budget = GPT_MAX_ARRAY_SIZE * 2;

    if (gpt_memo_hit(volume, header, lb_size)) {
        return true;
    }

    if (gpt_memo_none_hit(volume)) {
        return false;
    }

    // A disk reformatted to MBR keeps the GPT the new table did not reach, and
    // LBA 0 is what says whether that GPT is still live.
    if (!gpt_protective_mbr(volume)) {
        return false;
    }

    for (size_t i = 0; i < SIZEOF_ARRAY(lb_guesses); i++) {
        int guess = lb_guesses[i];
        uint64_t candidates[2];
        size_t candidate_count = 0;

        if (volume_read(volume, header, (uint64_t)guess * 1, sizeof(*header))) {
            if (gpt_verify_header(volume, header, 1, guess, &budget)) {
                *lb_size = guess;
                gpt_memo_store(volume, header, 1, guess);
                return true;
            }

            // The signature is what identifies the block as a header at all,
            // so only a header that failed its CRC is followed. Without it the
            // field is not an LBA, it is whatever happens to be at offset 32.
            if (!strncmp(header->signature, "EFI PART", 8)
             && header->alternate_lba > 1) {
                candidates[candidate_count++] = header->alternate_lba;
            }
        }

        if (volume->sect_count != (uint64_t)-1 && guess >= 512) {
            uint64_t blocks = volume->sect_count / (uint64_t)(guess / 512);
            if (blocks >= 2) {
                // Ahead of whatever the primary claimed.
                if (candidate_count > 0 && candidates[0] == blocks - 1) {
                    candidate_count = 0;
                }
                candidates[candidate_count++] = blocks - 1;
                if (candidate_count == 2) {
                    uint64_t claimed = candidates[0];
                    candidates[0] = candidates[1];
                    candidates[1] = claimed;
                }
            }
        }

        for (size_t j = 0; j < candidate_count; j++) {
            uint64_t loc = CHECKED_MUL(candidates[j], (uint64_t)guess, continue);

            if (volume_read(volume, header, loc, sizeof(*header))
             && gpt_verify_header(volume, header, candidates[j], guess, &budget)) {
                *lb_size = guess;
                gpt_memo_store(volume, header, candidates[j], guess);
                return true;
            }
        }
    }

    gpt_memo_none_store(volume);

    return false;
}

bool gpt_get_guid(struct guid *guid, struct volume *volume) {
    struct gpt_table_header header = {0};
    int lb_size;

    if (!gpt_locate_header(volume, &header, &lb_size)) {
        return false;
    }

    *guid = header.disk_guid;

    return true;
}

// Maximum number of GPT partitions to bound enumeration driven by the volume's
// own entry count. Clamped rather than rejected to keep oversized tables usable.
#define MAX_GPT_PARTITIONS 256

static int gpt_get_part(struct volume *ret, struct volume *volume, int partition) {
    struct gpt_table_header header = {0};
    int lb_size;

    if (!gpt_locate_header(volume, &header, &lb_size)) {
        return INVALID_TABLE;
    }

    // parse the entries if reached here
    uint32_t entry_count = header.number_of_partition_entries;
    if (entry_count > MAX_GPT_PARTITIONS) {
        entry_count = MAX_GPT_PARTITIONS;
    }

    if ((uint32_t)partition >= entry_count)
        return END_OF_TABLE;

    // Validate partition entry size (must be at least as large as our struct)
    uint32_t entry_size = header.size_of_partition_entry;
    if (entry_size < sizeof(struct gpt_entry)) {
        return INVALID_TABLE;
    }

    uint64_t entry_offset = CHECKED_MUL(header.partition_entry_lba, lb_size, return INVALID_TABLE);
    // Use actual entry size from header for offset calculation
    uint64_t partition_offset = (uint64_t)partition * entry_size;
    entry_offset = CHECKED_ADD(entry_offset, partition_offset, return INVALID_TABLE);

    struct gpt_entry entry = {0};
    if (!volume_read(volume, &entry, entry_offset, sizeof(entry))) {
        return END_OF_TABLE;
    }

    struct guid empty_guid = {0};
    if (!memcmp(&entry.partition_type_guid, &empty_guid, sizeof(struct guid))) {
        return NO_PARTITION;
    }

    // Validate that ending_lba >= starting_lba to prevent underflow
    if (entry.ending_lba < entry.starting_lba) {
        return NO_PARTITION;  // Invalid partition geometry
    }

    // Calculate sector multiplier for lb_size conversion
    uint64_t sect_multiplier = lb_size / 512;

    uint64_t first_sect_result = CHECKED_MUL(entry.starting_lba, sect_multiplier, return NO_PARTITION);

    // Check for overflow in sect_count calculation
    // First compute partition size in logical blocks
    // Check if +1 would overflow (ending_lba == UINT64_MAX)
    uint64_t partition_size = entry.ending_lba - entry.starting_lba;
    if (partition_size == UINT64_MAX) {
        return NO_PARTITION;  // Partition size +1 would overflow
    }
    uint64_t partition_blocks = partition_size + 1;
    uint64_t sect_count_result = CHECKED_MUL(partition_blocks, sect_multiplier, return NO_PARTITION);

    if (!partition_range_valid(volume, first_sect_result, sect_count_result)) {
        return NO_PARTITION;
    }

#if defined(UEFI)
    ret->efi_handle  = volume->efi_handle;
    ret->block_io    = volume->block_io;
#elif defined(BIOS)
    ret->drive       = volume->drive;
#endif
    ret->fastest_xfer_size = volume->fastest_xfer_size;
    ret->index       = volume->index;
    ret->is_optical  = volume->is_optical;
    ret->partition   = partition + 1;
    ret->sector_size = volume->sector_size;
    ret->first_sect  = first_sect_result;
    ret->sect_count  = sect_count_result;
    ret->backing_dev = volume;

    struct guid guid;
    if (!fs_get_guid(&guid, ret)) {
        ret->guid_valid = false;
    } else {
        ret->guid_valid = true;
        ret->guid = guid;
    }

    char *fslabel = fs_get_label(ret);
    if (fslabel == NULL) {
        ret->fslabel_valid = false;
    } else {
        ret->fslabel_valid = true;
        ret->fslabel = fslabel;
    }

    ret->part_guid_valid = true;
    ret->part_guid = entry.unique_partition_guid;
    ret->part_type_guid_valid = true;
    ret->part_type_guid = entry.partition_type_guid;

    return 0;
}

// An entry whose LBAs have been brought into the 512-byte units struct volume
// keeps.
struct mbr_part {
    uint8_t type;
    uint64_t first_sect;
    uint64_t sect_count;
};

// MBR LBAs count the device's logical blocks: UEFI 2.11 Table 5.2 sizes a
// partition "in LBA units of logical blocks", and Linux scales them by the
// device's block size in turn. Optical media are the exception, an isohybrid
// MBR being written in 512-byte units whatever the drive reports.
static bool mbr_read_entry(struct volume *volume, uint64_t offset,
                           struct mbr_part *part) {
    struct mbr_entry entry;

    if (!volume_read(volume, &entry, offset, sizeof(struct mbr_entry))) {
        return false;
    }

    uint64_t mult = volume->is_optical ? 1 : (uint64_t)volume->sector_size / 512;

    part->type = entry.type;
    part->first_sect = (uint64_t)entry.first_sect * mult;
    part->sect_count = (uint64_t)entry.sect_count * mult;

    return true;
}

// The volume of a partition running past the end of the disk is cut there, so
// no read through it goes past the disk.
static bool mbr_cut_to_disk(struct volume *disk, uint64_t first_sect,
                            uint64_t *sect_count) {
    if (disk->sect_count == (uint64_t)-1) {
        return true;
    }

    if (first_sect >= disk->sect_count) {
        return false;
    }

    if (*sect_count > disk->sect_count - first_sect) {
        *sect_count = disk->sect_count - first_sect;
    }

    return true;
}

bool is_valid_mbr(struct volume *volume) {
    // Check if actually valid mbr
    uint16_t hint = 0;

    if (!volume_read(volume, &hint, 510, sizeof(uint16_t)))
        return false;
    if (hint != 0xaa55)
        return false;

    if (!volume_read(volume, &hint, 446, sizeof(uint8_t)))
        return false;
    if ((uint8_t)hint != 0x00 && (uint8_t)hint != 0x80)
        return false;
    if (!volume_read(volume, &hint, 462, sizeof(uint8_t)))
        return false;
    if ((uint8_t)hint != 0x00 && (uint8_t)hint != 0x80)
        return false;
    if (!volume_read(volume, &hint, 478, sizeof(uint8_t)))
        return false;
    if ((uint8_t)hint != 0x00 && (uint8_t)hint != 0x80)
        return false;
    if (!volume_read(volume, &hint, 494, sizeof(uint8_t)))
        return false;
    if ((uint8_t)hint != 0x00 && (uint8_t)hint != 0x80)
        return false;

    // The signatures below outlive a filesystem when its disk is partitioned,
    // so a sensible entry outweighs them. One that starts at sector 0 is none:
    // mformat puts it in a FAT boot sector, for the volume itself.
    for (size_t i = 0; i < 4; i++) {
        struct mbr_part entry;

        if (!mbr_read_entry(volume, 0x1be + sizeof(struct mbr_entry) * i, &entry)) {
            return false;
        }

        if (entry.type != 0 && entry.first_sect != 0 && entry.sect_count != 0) {
            return true;
        }
    }

    char hintc[64];
    if (!volume_read(volume, hintc, 3, 4))
        return false;
    if (memcmp(hintc, "NTFS", 4) == 0)
        return false;
    if (!volume_read(volume, hintc, 54, 3))
        return false;
    if (memcmp(hintc, "FAT", 3) == 0)
        return false;
    if (!volume_read(volume, hintc, 82, 3))
        return false;
    if (memcmp(hintc, "FAT", 3) == 0)
        return false;
    if (!volume_read(volume, hintc, 3, 5))
        return false;
    if (memcmp(hintc, "FAT32", 5) == 0)
        return false;
    if (!volume_read(volume, &hint, 1080, sizeof(uint16_t)))
        return false;
    if (hint == 0xef53)
        return false;

    return true;
}

uint32_t mbr_get_id(struct volume *volume) {
    if (!is_valid_mbr(volume)) {
        return 0;
    }

    uint32_t ret;
    if (!volume_read(volume, &ret, 0x1b8, sizeof(uint32_t))) {
        return 0;
    }

    return ret;
}

#define MAX_LOGICAL_PARTITIONS 256

// Maximum number of EBRs one chain is followed through, the sector of each
// being kept to detect a loop.
#define MAX_EBRS 256

// A data entry's start is relative to the EBR that carries it, where the chain
// link's is relative to the extended partition.
static bool mbr_logical_entry_contained(uint64_t extended_size, uint64_t ebr_sector,
                                        struct mbr_part *entry) {
    uint64_t rel_first = CHECKED_ADD(ebr_sector, entry->first_sect, return false);
    uint64_t rel_end = CHECKED_ADD(rel_first, entry->sect_count, return false);

    return rel_end <= extended_size;
}

// Walks on from the memo. Wherever the walk stops, accepted is left holding the
// count of logical partitions numbered so far, which the next extended
// partition's chain numbers on from.
static int mbr_get_logical_part(struct volume *ret, struct volume *extended_part,
                                int partition, int *accepted) {
    struct volume *disk = extended_part->backing_dev;
    struct mbr_part extended_entry;
    struct mbr_part entry;

    int depth = extended_part->ebr_walk_depth;
    uint64_t ebr_sector = extended_part->ebr_walk_chain[depth];
    uint64_t ebr_size = extended_part->ebr_walk_size;
    uint64_t first_sect_64 = 0;
    bool found = false;

    *accepted = extended_part->ebr_walk_index;

    // The volume stops at the end of the disk, but containment goes by the
    // extent the table declares.
    uint64_t extended_offset = 0x1be + sizeof(struct mbr_entry) * (extended_part->partition - 1);
    if (!mbr_read_entry(disk, extended_offset, &extended_entry)) {
        return END_OF_TABLE;
    }

    for (;;) {
        // The memo pairs an EBR with the count of logicals before it, so it has
        // to be taken before this EBR's own entries are counted.
        extended_part->ebr_walk_index = *accepted;
        extended_part->ebr_walk_depth = depth;
        extended_part->ebr_walk_chain[depth] = ebr_sector;
        extended_part->ebr_walk_size = ebr_size;

        // Each EBR is an MBR-format sector of its own that is_valid_mbr() never
        // saw, and util-linux ends the chain at one lacking the signature.
        uint16_t signature;

        if (!volume_read(extended_part, &signature, ebr_sector * 512 + 510, sizeof(uint16_t))) {
            return END_OF_TABLE;
        }

        if (signature != 0xaa55) {
            return END_OF_TABLE;
        }

        uint64_t link_first_sect = 0;
        uint64_t link_sect_count = 0;
        bool have_link = false;

        // The first two entries are a convention rather than a rule: util-linux
        // takes data from any slot and the link from the first extended entry.
        for (int i = 0; i < 4; i++) {
            uint64_t entry_offset = ebr_sector * 512 + 0x1be + sizeof(struct mbr_entry) * i;

            if (!mbr_read_entry(extended_part, entry_offset, &entry)) {
                return END_OF_TABLE;
            }

            if (entry.type == 0x0f || entry.type == 0x05 || entry.type == 0x85) {
                // An empty slot carrying an extended type is not the link, and
                // latching it would hide a real one in a later slot.
                if (!have_link && entry.sect_count != 0) {
                    have_link = true;
                    link_first_sect = entry.first_sect;
                    link_sect_count = entry.sect_count;
                }
                continue;
            }

            // The running system counts on size alone, so a type byte tested
            // here would shift every number after it.
            if (entry.sect_count == 0) {
                continue;
            }

            bool contained = mbr_logical_entry_contained(extended_entry.sect_count,
                                                         ebr_sector, &entry);

            // Containment in the extended partition does not imply containment
            // in the extent the link that led to this EBR declared.
            bool within_link = entry.first_sect + entry.sect_count <= ebr_size;

            // A number here has to match the one the running system gives the
            // same partition, and the first two slots are counted whether or
            // not they lie inside the extended partition.
            if (i >= 2 && (!contained || !within_link)) {
                continue;
            }

            if (*accepted == partition) {
                // Without the disk's size, the extended partition is the only
                // extent an entry can be checked against.
                if (disk->sect_count == (uint64_t)-1 && !contained) {
                    return NO_PARTITION;
                }

                uint64_t rel_first = CHECKED_ADD(ebr_sector, entry.first_sect, return NO_PARTITION);
                first_sect_64 = CHECKED_ADD(extended_part->first_sect, rel_first, return NO_PARTITION);

                if (!mbr_cut_to_disk(disk, first_sect_64, &entry.sect_count)) {
                    return NO_PARTITION;
                }

                found = true;
                break;
            }

            (*accepted)++;
        }

        if (found) {
            break;
        }

        if (!have_link) {
            return END_OF_TABLE;
        }

        // Links may point backwards, as they do once a logical partition is
        // created in a gap before existing ones, so a loop shows only as a
        // sector the chain has already visited.
        for (int i = 0; i <= depth; i++) {
            if (extended_part->ebr_walk_chain[i] == link_first_sect) {
                return END_OF_TABLE;
            }
        }

        if (++depth == MAX_EBRS) {
            return END_OF_TABLE;
        }

        ebr_sector = link_first_sect;
        ebr_size = link_sect_count;

        // Also check that ebr_sector is within the extended partition bounds
        if (ebr_sector >= extended_part->sect_count) {
            return END_OF_TABLE;  // EBR points outside extended partition
        }
    }

#if defined(UEFI)
    ret->efi_handle  = extended_part->efi_handle;
    ret->block_io    = extended_part->block_io;
#elif defined(BIOS)
    ret->drive       = extended_part->drive;
#endif
    ret->fastest_xfer_size = extended_part->fastest_xfer_size;
    ret->index       = extended_part->index;
    ret->is_optical  = extended_part->is_optical;
    ret->partition   = partition + 4 + 1;
    ret->sector_size = extended_part->sector_size;
    ret->first_sect  = first_sect_64;
    ret->sect_count  = entry.sect_count;
    ret->backing_dev = extended_part->backing_dev;
    ret->extended = extended_part;

    struct guid guid;
    if (!fs_get_guid(&guid, ret)) {
        ret->guid_valid = false;
    } else {
        ret->guid_valid = true;
        ret->guid = guid;
    }

    char *fslabel = fs_get_label(ret);
    if (fslabel == NULL) {
        ret->fslabel_valid = false;
    } else {
        ret->fslabel_valid = true;
        ret->fslabel = fslabel;
    }

    ret->part_guid_valid = false;
    ret->part_type_guid_valid = false;

    return 0;
}

static int mbr_get_part(struct volume *ret, struct volume *volume, int partition) {
    if (!is_valid_mbr(volume)) {
        return INVALID_TABLE;
    }

    struct mbr_part entry;

    if (partition > 3) {
        struct volume *extended_part = volume->ebr_part;
        int first_slot = 0;
        int accepted = 0;

        // Limit partition index to prevent excessive iteration
        if (partition - 4 >= MAX_LOGICAL_PARTITIONS) {
            return END_OF_TABLE;
        }

        // Partitions are probed in order, so carry on from where the last probe
        // stopped instead of following the chains from the first every time.
        if (extended_part != NULL && extended_part->ebr_walk_index <= partition - 4) {
            int status = mbr_get_logical_part(ret, extended_part, partition - 4, &accepted);
            if (status != END_OF_TABLE) {
                return status;
            }

            first_slot = extended_part->partition;
        }

        // More than one extended partition is non-standard, but the running
        // system walks every one in slot order, numbering on across them.
        for (int i = first_slot; i < 4; i++) {
            uint64_t entry_offset = 0x1be + sizeof(struct mbr_entry) * i;

            if (!mbr_read_entry(volume, entry_offset, &entry)) {
                continue;
            }

            if (entry.type != 0x0f && entry.type != 0x05 && entry.type != 0x85) {
                continue;
            }

            // Validate extended partition has non-zero size
            if (entry.sect_count == 0) {
                continue;
            }

            uint64_t sect_count = entry.sect_count;
            if (!mbr_cut_to_disk(volume, entry.first_sect, &sect_count)) {
                continue;
            }

            extended_part = ext_mem_alloc(sizeof(struct volume));

#if defined(UEFI)
            extended_part->efi_handle  = volume->efi_handle;
            extended_part->block_io    = volume->block_io;
#elif defined(BIOS)
            extended_part->drive       = volume->drive;
#endif
            extended_part->fastest_xfer_size = volume->fastest_xfer_size;
            extended_part->index       = volume->index;
            extended_part->is_optical  = volume->is_optical;
            extended_part->partition   = i + 1;
            extended_part->sector_size = volume->sector_size;
            extended_part->first_sect  = entry.first_sect;
            extended_part->sect_count  = sect_count;
            extended_part->backing_dev = volume;

            extended_part->ebr_walk_index = accepted;
            // The head EBR may describe the whole extended partition.
            extended_part->ebr_walk_size = entry.sect_count;
            extended_part->ebr_walk_chain = ext_mem_alloc(MAX_EBRS * sizeof(uint64_t));

            volume->ebr_part = extended_part;

            int status = mbr_get_logical_part(ret, extended_part, partition - 4, &accepted);
            if (status != END_OF_TABLE) {
                return status;
            }
        }

        return END_OF_TABLE;
    }

    uint64_t entry_offset = 0x1be + sizeof(struct mbr_entry) * partition;

    if (!mbr_read_entry(volume, entry_offset, &entry)) {
        return END_OF_TABLE;
    }

    if (entry.type == 0)
        return NO_PARTITION;

    // An extended partition keeps its slot's number but is no volume: its
    // logical partitions are, from 5 up.
    if (entry.type == 0x0f || entry.type == 0x05 || entry.type == 0x85) {
        return NO_PARTITION;
    }

    // Validate sect_count is non-zero
    if (entry.sect_count == 0) {
        return NO_PARTITION;
    }

    if (!mbr_cut_to_disk(volume, entry.first_sect, &entry.sect_count)) {
        return NO_PARTITION;
    }

#if defined(UEFI)
    ret->efi_handle  = volume->efi_handle;
    ret->block_io    = volume->block_io;
#elif defined(BIOS)
    ret->drive       = volume->drive;
#endif
    ret->fastest_xfer_size = volume->fastest_xfer_size;
    ret->index       = volume->index;
    ret->is_optical  = volume->is_optical;
    ret->partition   = partition + 1;
    ret->sector_size = volume->sector_size;
    ret->first_sect  = entry.first_sect;
    ret->sect_count  = entry.sect_count;
    ret->backing_dev = volume;

    struct guid guid;
    if (!fs_get_guid(&guid, ret)) {
        ret->guid_valid = false;
    } else {
        ret->guid_valid = true;
        ret->guid = guid;
    }

    char *fslabel = fs_get_label(ret);
    if (fslabel == NULL) {
        ret->fslabel_valid = false;
    } else {
        ret->fslabel_valid = true;
        ret->fslabel = fslabel;
    }

    ret->part_guid_valid = false;
    ret->part_type_guid_valid = false;

    return 0;
}

int part_get(struct volume *part, struct volume *volume, int partition) {
    int ret;

    // Validate partition index is non-negative
    if (partition < 0) {
        return NO_PARTITION;
    }

    ret = gpt_get_part(part, volume, partition);
    if (ret != INVALID_TABLE)
        return ret;

    ret = mbr_get_part(part, volume, partition);
    if (ret != INVALID_TABLE)
        return ret;

    return INVALID_TABLE;
}

struct volume **volume_index = NULL;
size_t volume_index_i = 0;

struct volume *volume_get_by_guid(struct guid *guid) {
    for (size_t i = 0; i < volume_index_i; i++) {
        if (volume_index[i]->guid_valid
         && memcmp(&volume_index[i]->guid, guid, 16) == 0) {
            return volume_index[i];
        }
        if (volume_index[i]->part_guid_valid
         && memcmp(&volume_index[i]->part_guid, guid, 16) == 0) {
            return volume_index[i];
        }
    }

    return NULL;
}

struct volume *volume_get_by_fslabel(char *fslabel) {
    for (size_t i = 0; i < volume_index_i; i++) {
        // Both filesystems Limine reads a label from are case insensitive, and
        // both store labels upper-cased, so a literal compare would reject the
        // spelling a user reads off their own system.
        if (volume_index[i]->fslabel_valid
         && strcasecmp(volume_index[i]->fslabel, fslabel) == 0) {
            return volume_index[i];
        }
    }

    return NULL;
}

struct volume *volume_get_by_coord(bool optical, int drive, int partition) {
    for (size_t i = 0; i < volume_index_i; i++) {
        if (volume_index[i]->index == drive
         && volume_index[i]->is_optical == optical
         && volume_index[i]->partition == partition) {
            return volume_index[i];
        }
    }

    return NULL;
}

#if defined(BIOS)
struct volume *volume_get_by_bios_drive(int drive) {
    for (size_t i = 0; i < volume_index_i; i++) {
        if (volume_index[i]->drive == drive) {
            return volume_index[i];
        }
    }

    return NULL;
}
#endif
