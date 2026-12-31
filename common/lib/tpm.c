#if defined(UEFI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <efi.h>
#include <lib/tpm.h>
#include <lib/getchar.h>
#include <lib/libc.h>
#include <lib/misc.h>
#include <lib/print.h>
#include <lib/tpm_mem.h>
#include <mm/pmm.h>

// Event log records, as laid out by the TCG EFI Protocol Specification, Family
// "2.0", Level 00 Revision 00.13. They are densely packed, and little-endian
// like every Limine target (section 3.1).

// Real logs are far smaller; a larger one is taken to be corrupt.
#define TCG_LOG_MAX_SIZE 0x400000

// Room kept past the copy of a crypto-agile log for the events logged after
// its capture, such as ExitBootServices()'s, which are a few small records.
#define TCG_LOG_HEADROOM 0x2000

// TPMs have a handful of PCR banks; the cap keeps record parsing cheap.
#define TCG_LOG_MAX_ALGORITHMS 16

// TCG EFI Protocol Specification Level 00 Revision 00.13, section 7; UEFI 2.11
// section 38.3.
#define TCG_FINAL_EVENTS_TABLE_VERSION 1

// Section 5.1, without the trailing event data.
struct tcg_pcr_event {
    uint32_t pcr_index;
    uint32_t event_type;
    uint8_t digest[20];
    uint32_t event_size;
} __attribute__((packed));

// Section 5.2, up to the TPMT_HA list of TCG_PCR_EVENT2.Digests.
struct tcg_pcr_event2_head {
    uint32_t pcr_index;
    uint32_t event_type;
    uint32_t digest_count;
} __attribute__((packed));

// Section 5.3, the log header's event data up to its digestSizes array.
struct tcg_efi_spec_id_event {
    uint8_t signature[16];
    uint32_t platform_class;
    uint8_t spec_version_minor;
    uint8_t spec_version_major;
    uint8_t spec_errata;
    uint8_t uintn_size;
    uint32_t number_of_algorithms;
} __attribute__((packed));

struct tcg_efi_spec_id_event_algorithm_size {
    uint16_t algorithm_id;
    uint16_t digest_size;
} __attribute__((packed));

// The digestSizes of a crypto-agile log's header, needed to walk its records.
struct tcg_digest_sizes {
    uint32_t count;
    struct tcg_efi_spec_id_event_algorithm_size algorithms[TCG_LOG_MAX_ALGORITHMS];
};

// At most one is not NULL. Firmware with a virtual TPM offers no CC protocol
// (UEFI 2.11 section 38).
static struct efi_tcg2_protocol *tcg2 = NULL;
static struct efi_cc_measurement_protocol *cc = NULL;
static efi_tcg2_event_log_bitmap supported_event_logs;
static const char *capability_warning;

#define TPM_STRONG_PCR_BANKS \
    (EFI_TCG2_BOOT_HASH_ALG_SHA256 | EFI_TCG2_BOOT_HASH_ALG_SHA384 | EFI_TCG2_BOOT_HASH_ALG_SHA512)

static const char *check_capabilities(const struct efi_tcg2_boot_service_capability *cap) {
    size_t min_size = offsetof(struct efi_tcg2_boot_service_capability, active_pcr_banks)
                    + sizeof(efi_tcg2_event_algorithm_bitmap);
    if (cap->size < min_size) {
        return "Missing active PCR bank information";
    }
    if (cap->structure_version.major == 0
     || (cap->structure_version.major == 1 && cap->structure_version.minor == 0)
     || cap->protocol_version.major == 0
     || (cap->protocol_version.major == 1 && cap->protocol_version.minor == 0)) {
        return "Old TCG2 version";
    }
    if ((cap->active_pcr_banks & cap->hash_algorithm_bitmap & TPM_STRONG_PCR_BANKS) == 0) {
        return "No active SHA-2 bank reported";
    }
    if ((cap->supported_event_logs & EFI_TCG2_EVENT_LOG_FORMAT_TCG_2) == 0) {
        return "No TCG 2.0 event log";
    }
    return NULL;
}

static struct efi_tcg2_protocol *locate_tcg2(void) {
    struct efi_guid guid = EFI_TCG2_PROTOCOL_GUID;
    struct efi_tcg2_protocol *proto = NULL;
    efi_status status = gBS->locate_protocol(&guid, NULL, (void **)&proto);
    if (status != EFI_SUCCESS) {
        if (misc_firmware_secure_boot && status != EFI_NOT_FOUND) {
            panic(false, "tpm: Failed to locate EFI_TCG2_PROTOCOL (%X)", (uint64_t)status);
        }
        return NULL;
    }
    if (proto == NULL || proto->get_capability == NULL || proto->get_event_log == NULL
     || proto->hash_log_extend_event == NULL) {
        if (misc_firmware_secure_boot) {
            panic(false, "tpm: Incomplete EFI_TCG2_PROTOCOL");
        }
        return NULL;
    }
    struct efi_tcg2_boot_service_capability cap = {
        .size = sizeof(struct efi_tcg2_boot_service_capability)
    };
    status = proto->get_capability(proto, &cap);
    if (status != EFI_SUCCESS
     || cap.size <= offsetof(struct efi_tcg2_boot_service_capability, tpm_present_flag)) {
        if (misc_firmware_secure_boot) {
            panic(false, "tpm: Failed to query TPM 2.0 capabilities (%X)", (uint64_t)status);
        }
        return NULL;
    }
    if (cap.tpm_present_flag == 0) {
        return NULL;
    }
    // The log bitmap precedes the presence flag, even in a short reply.
    supported_event_logs = cap.supported_event_logs;
    if (misc_firmware_secure_boot) {
        capability_warning = check_capabilities(&cap);
    }
    printv("tpm: TCG2 protocol located, TPM present\n");
    return proto;
}

// UEFI 2.11 section 38.2.2 only defines the bit of SHA-384, but edk2 those of
// SHA-256 and SHA-512 too.
static const char *check_cc_capabilities(const struct efi_cc_boot_service_capability *cap) {
    if (cap->structure_version.major == 0 || cap->protocol_version.major == 0) {
        return "Old CC measurement protocol version";
    }
    if ((cap->hash_algorithm_bitmap & TPM_STRONG_PCR_BANKS) == 0) {
        return "No SHA-2 measurement registers reported";
    }
    if ((cap->supported_event_logs & EFI_CC_EVENT_LOG_FORMAT_TCG_2) == 0) {
        return "No TCG 2.0 event log";
    }
    return NULL;
}

static struct efi_cc_measurement_protocol *locate_cc(void) {
    struct efi_guid guid = EFI_CC_MEASUREMENT_PROTOCOL_GUID;
    struct efi_cc_measurement_protocol *proto = NULL;
    efi_status status = gBS->locate_protocol(&guid, NULL, (void **)&proto);
    if (status != EFI_SUCCESS) {
        if (misc_firmware_secure_boot && status != EFI_NOT_FOUND) {
            panic(
                false, "tpm: Failed to locate EFI_CC_MEASUREMENT_PROTOCOL (%X)",
                (uint64_t)status
            );
        }
        return NULL;
    }
    if (proto == NULL || proto->get_capability == NULL || proto->get_event_log == NULL
     || proto->hash_log_extend_event == NULL || proto->map_pcr_to_mr_index == NULL) {
        if (misc_firmware_secure_boot) {
            panic(false, "tpm: Incomplete EFI_CC_MEASUREMENT_PROTOCOL");
        }
        return NULL;
    }
    struct efi_cc_boot_service_capability cap = {
        .size = sizeof(struct efi_cc_boot_service_capability)
    };
    status = proto->get_capability(proto, &cap);
    if (status != EFI_SUCCESS) {
        if (misc_firmware_secure_boot) {
            panic(
                false, "tpm: Failed to query CC measurement capabilities (%X)",
                (uint64_t)status
            );
        }
        return NULL;
    }
    supported_event_logs = cap.supported_event_logs;
    if (misc_firmware_secure_boot) {
        capability_warning = check_cc_capabilities(&cap);
    }
    printv("tpm: CC measurement protocol located (CC type %u)\n", (uint32_t)cap.cc_type.type);
    return proto;
}

void tpm_init(void) {
    tcg2 = locate_tcg2();
    if (tcg2 == NULL) {
        cc = locate_cc();
    }
    if (misc_firmware_secure_boot) {
        measured_boot = tpm_present();
    }
}

bool tpm_present(void) {
    return tcg2 != NULL || cc != NULL;
}

void tpm_warn_capabilities(void) {
    bool saved_quiet = quiet;
    quiet = false;
    if (!tpm_present()) {
        print("WARNING: tpm: Secure Boot is active without TPM 2.0 measurements.\n");
    } else if (capability_warning != NULL) {
        print("WARNING: tpm: %s. Continuing measurements.\n", capability_warning);
    }
    quiet = saved_quiet;
}

// EFI_VOLUME_FULL has the PCR extended and only the event left out of the log
// (TCG EFI Protocol Specification Level 00 Revision 00.13, Table 12; UEFI 2.11
// section 38.2.4), so the component stands measured.
static void tpm_log_full(void) {
    static bool warned = false;

    if (!warned) {
        warned = true;
        bool saved_quiet = quiet;
        quiet = false;
        print("WARNING: tpm: The event log is full; PCR replay may be incomplete.\n");
        quiet = saved_quiet;
    }
}

static void tpm_extend_failed(const char *what, uint32_t pcr, efi_status status) {
    if (misc_firmware_secure_boot) {
        panic(false, "tpm: authenticated boot measurement failed (%X)", (uint64_t)status);
    }

    quiet = false;
    print(
        "WARNING: tpm: %s for PCR %u failed: %X\n"
        "         This component has not been measured.\n",
        what, pcr, (uint64_t)status
    );
    print("         Press Y to continue, press any other key to panic...");

    char ch = getchar();
    print("\n");
    if (ch != 'Y' && ch != 'y') {
        panic(false, "tpm: refusing to boot with an unmeasured component");
    }
}

_Static_assert(
    sizeof(struct efi_tcg2_event) == sizeof(struct efi_cc_event)
 && offsetof(struct efi_tcg2_event, event) == offsetof(struct efi_cc_event, event)
 && offsetof(struct efi_tcg2_event_header, pcr_index)
     == offsetof(struct efi_cc_event_header, mr_index)
 && offsetof(struct efi_tcg2_event_header, event_type)
     == offsetof(struct efi_cc_event_header, event_type),
    "The TCG2 and CC event layouts differ."
);

static void *allocate_event(size_t event_size) {
    void *event = NULL;
    efi_status status = gBS->allocate_pool(EFI_LOADER_DATA, event_size, &event);
    if (status != EFI_SUCCESS || event == NULL) {
        panic(false, "tpm: event allocation failed (%X)", (uint64_t)status);
    }
    memset(event, 0, event_size);
    return event;
}

void tpm_measure(
    uint32_t pcr,
    uint32_t event_type,
    const void *data,
    size_t data_size,
    const char *desc_prefix,
    const char *desc_value
) {
    if (misc_firmware_secure_boot && tpm_present() && (!measured_boot || data == NULL)) {
        panic(false, "tpm: authenticated boot cannot skip a measurement");
    }
    if (!measured_boot || data == NULL) {
        return;
    }

    size_t prefix_len = desc_prefix != NULL ? strlen(desc_prefix) : 0;
    size_t value_len = desc_value != NULL ? strlen(desc_value) : 0;
    size_t desc_len = CHECKED_ADD(
        prefix_len, value_len, panic(false, "tpm: event description size overflow")
    );
    desc_len = CHECKED_ADD(desc_len, 1, panic(false, "tpm: event description size overflow"));

    // CC platforms have measurement registers in place of PCRs.
    uint32_t index = pcr;
    if (cc != NULL) {
        efi_status status = cc->map_pcr_to_mr_index(cc, pcr, &index);
        if (status != EFI_SUCCESS) {
            tpm_extend_failed("MapPcrToMrIndex", pcr, status);
            return;
        }
    }

    size_t event_size = CHECKED_ADD(
        offsetof(struct efi_tcg2_event, event), desc_len, panic(false, "tpm: event size overflow")
    );
    if (event_size > UINT32_MAX) {
        panic(false, "tpm: event is too large");
    }

    struct efi_tcg2_event *event = allocate_event(event_size);
    event->size = (uint32_t)event_size;
    event->header.header_size = sizeof(struct efi_tcg2_event_header);
    event->header.header_version = 1;
    event->header.pcr_index = index;
    event->header.event_type = event_type;
    if (prefix_len > 0) {
        memcpy(event->event, desc_prefix, prefix_len);
    }
    if (value_len > 0) {
        memcpy(event->event + prefix_len, desc_value, value_len);
    }

    efi_physical_address address = (uintptr_t)data;
    efi_status status;
    if (cc != NULL) {
        struct efi_cc_event *cc_event = (struct efi_cc_event *)event;
        status = cc->hash_log_extend_event(cc, 0, address, data_size, cc_event);
    } else {
        status = tcg2->hash_log_extend_event(tcg2, 0, address, data_size, event);
    }

    efi_status free_status = gBS->free_pool(event);
    if (free_status != EFI_SUCCESS && misc_firmware_secure_boot) {
        panic(false, "tpm: Failed to free event buffer (%X)", (uint64_t)free_status);
    }
    if (status == EFI_VOLUME_FULL) {
        tpm_log_full();
    } else if (status != EFI_SUCCESS) {
        tpm_extend_failed("HashLogExtendEvent", pcr, status);
    }
}

void tpm_measure_path(uint32_t pcr, uint32_t event_type,
                      const char *desc_prefix, const char *path) {
    if (misc_firmware_secure_boot && tpm_present() && (!measured_boot || path == NULL)) {
        panic(false, "tpm: authenticated boot cannot skip a measurement");
    }
    if (!measured_boot || path == NULL) {
        return;
    }

    // The hash follows the last '#', as uri.c reads it; the path may hold more.
    const char *hash_sep = strrchr(path, '#');
    size_t path_len = hash_sep != NULL
        ? (size_t)(hash_sep - path)
        : strlen(path);

    // Static scratch matches uri.c's URI_BUF_SIZE; URIs longer than that
    // already panic in uri_resolve(), so a too-long path here is a bug.
    static char stripped[4096];
    if (path_len >= sizeof(stripped)) {
        if (misc_firmware_secure_boot && tpm_present()) {
            panic(false, "tpm: path too long to measure in authenticated boot");
        }
        return;
    }
    memcpy(stripped, path, path_len);
    stripped[path_len] = '\0';

    tpm_measure(pcr, event_type, stripped, path_len, desc_prefix, stripped);
}

static size_t log_memory_extent(uintptr_t address) {
    // Until exit, the saved map predates any late firmware allocations.
    return tpm_mem_log_extent(
        efi_boot_services_exited ? NULL : gBS, efi_mmap, efi_mmap_size, efi_desc_size, address
    );
}

// Confines reads of firmware-supplied data to the extent it may occupy.
struct log_reader {
    const uint8_t *data;
    size_t size;
    size_t pos;
};

static bool log_skip(struct log_reader *r, size_t count) {
    if (count > r->size - r->pos) {
        return false;
    }
    r->pos += count;
    return true;
}

static bool log_read(struct log_reader *r, void *out, size_t count) {
    const uint8_t *src = r->data + r->pos;
    if (!log_skip(r, count)) {
        return false;
    }
    memcpy(out, src, count);
    return true;
}

// Index of algorithm_id among sizes, or -1.
static int tcg_digest_index(const struct tcg_digest_sizes *sizes, uint16_t algorithm_id) {
    for (uint32_t i = 0; i < sizes->count; i++) {
        if (sizes->algorithms[i].algorithm_id == algorithm_id) {
            return i;
        }
    }
    return -1;
}

// The record size functions return 0 for a record that is malformed or does
// not fit in the size bytes at data.

static size_t tcg_pcr_event_size(const void *data, size_t size) {
    struct log_reader r = { data, size, 0 };
    struct tcg_pcr_event event;
    if (!log_read(&r, &event, sizeof(event)) || !log_skip(&r, event.event_size)) {
        return 0;
    }
    return r.pos;
}

static size_t tcg_pcr_event2_size(const void *data, size_t size,
                                  const struct tcg_digest_sizes *sizes) {
    struct log_reader r = { data, size, 0 };

    // Section 5.3 wants a digest for each algorithm of the header. Fewer are
    // let through, as only the record's extent matters here and the OS checks
    // the log itself, but none may repeat, so there cannot be more.
    struct tcg_pcr_event2_head head;
    if (!log_read(&r, &head, sizeof(head)) || head.digest_count > sizes->count) {
        return 0;
    }

    _Static_assert(TCG_LOG_MAX_ALGORITHMS <= 32, "one bit of seen per algorithm");
    uint32_t seen = 0;
    for (uint32_t i = 0; i < head.digest_count; i++) {
        uint16_t algorithm_id;
        if (!log_read(&r, &algorithm_id, sizeof(algorithm_id))) {
            return 0;
        }
        int index = tcg_digest_index(sizes, algorithm_id);
        if (index < 0 || (seen & (UINT32_C(1) << index)) != 0) {
            return 0;
        }
        seen |= UINT32_C(1) << index;
        if (!log_skip(&r, sizes->algorithms[index].digest_size)) {
            return 0;
        }
    }

    uint32_t event_size;
    if (!log_read(&r, &event_size, sizeof(event_size)) || !log_skip(&r, event_size)) {
        return 0;
    }
    return r.pos;
}

// Also fills sizes from the header's digestSizes.
static size_t tcg_log_header_size(const void *data, size_t size,
                                  struct tcg_digest_sizes *sizes) {
    size_t header_size = tcg_pcr_event_size(data, size);
    if (header_size == 0) {
        return 0;
    }

    struct log_reader r = {
        (const uint8_t *)data + sizeof(struct tcg_pcr_event),
        header_size - sizeof(struct tcg_pcr_event),
        0
    };

    struct tcg_efi_spec_id_event spec_id;
    if (!log_read(&r, &spec_id, sizeof(spec_id))
     || memcmp(spec_id.signature, "Spec ID Event03", sizeof(spec_id.signature)) != 0) {
        return 0;
    }
    if (spec_id.number_of_algorithms == 0
     || spec_id.number_of_algorithms > TCG_LOG_MAX_ALGORITHMS) {
        return 0;
    }

    sizes->count = 0;
    for (uint32_t i = 0; i < spec_id.number_of_algorithms; i++) {
        struct tcg_efi_spec_id_event_algorithm_size algorithm;
        if (!log_read(&r, &algorithm, sizeof(algorithm)) || algorithm.digest_size == 0) {
            return 0;
        }
        // A repeated algorithm would leave its digest size ambiguous.
        if (tcg_digest_index(sizes, algorithm.algorithm_id) >= 0) {
            return 0;
        }
        sizes->algorithms[sizes->count++] = algorithm;
    }

    uint8_t vendor_info_size;
    if (!log_read(&r, &vendor_info_size, sizeof(vendor_info_size))
     || !log_skip(&r, vendor_info_size)) {
        return 0;
    }

    return header_size;
}

// Size of the log at data whose last record starts last_offset bytes in, or 0
// unless its records lead exactly there and the last one ends within limit.
// last_offset must be below limit. For a crypto-agile log, also fills sizes.
static size_t tcg_log_size(const uint8_t *data, size_t limit, size_t last_offset,
                           uint32_t format, struct tcg_digest_sizes *sizes) {
    size_t offset = 0;

    for (;;) {
        // A record ahead of the last one cannot reach past its start.
        size_t avail = offset < last_offset ? last_offset - offset : limit - offset;

        size_t size;
        if (format == EFI_TCG2_EVENT_LOG_FORMAT_TCG_1_2) {
            size = tcg_pcr_event_size(data + offset, avail);
        } else if (offset == 0) {
            size = tcg_log_header_size(data, avail, sizes);
        } else {
            size = tcg_pcr_event2_size(data + offset, avail, sizes);
        }

        if (size == 0) {
            return 0;
        }
        if (offset == last_offset) {
            return offset + size;
        }
        offset += size;
    }
}

static bool final_events_reader(struct log_reader *r, uint64_t *count) {
    const void *table = tpm_get_final_events_table();
    if (table == NULL) {
        return false;
    }
    *r = (struct log_reader){ table, log_memory_extent((uintptr_t)table), 0 };
    struct efi_tcg2_final_events_table header;
    if (!log_read(r, &header, offsetof(struct efi_tcg2_final_events_table, event))
     || header.version != TCG_FINAL_EVENTS_TABLE_VERSION) {
        return false;
    }
    *count = header.number_of_events;
    return true;
}

// The final events table repeats every event logged since the first
// GetEventLog call (TCG EFI Protocol Specification Level 00 Revision 00.13,
// section 7; UEFI 2.11 section 38.3), so the events it holds at capture are
// the newest ones of the captured log. Gives their number and size, unless
// that cannot be established: an OS then replays them all, and a duplicated
// event does less harm than a lost one.
static bool tcg_final_events_preboot(const uint8_t *log_data, size_t log_size,
    const struct tcg_digest_sizes *sizes, uint64_t *count, size_t *total_size) {
    struct log_reader r;
    uint64_t entries;
    if (!final_events_reader(&r, &entries)) {
        return false;
    }
    const uint8_t *events = r.data + r.pos;
    size_t limit = log_size - tcg_pcr_event_size(log_data, log_size);
    limit = MIN(limit, r.size - r.pos);
    size_t total = 0;

    for (size_t i = 0; i < entries; i++) {
        size_t size = tcg_pcr_event2_size(events + total, limit - total, sizes);
        if (size == 0) {
            return false;
        }
        total += size;
    }

    if (memcmp(events, log_data + log_size - total, total) != 0) {
        return false;
    }

    *count = entries;
    *total_size = total;
    return true;
}

static bool tcg2_get_event_log(uint32_t *format, efi_physical_address *location,
    efi_physical_address *last_entry, bool *truncated) {
    // The crypto-agile log records every active PCR bank, and the final events
    // table only comes in that format (TCG EFI Protocol sections 5.2 and 7).
    static const efi_tcg2_event_log_format formats[] = {
        EFI_TCG2_EVENT_LOG_FORMAT_TCG_2,
        EFI_TCG2_EVENT_LOG_FORMAT_TCG_1_2,
    };

    for (size_t i = 0; i < SIZEOF_ARRAY(formats); i++) {
        if ((supported_event_logs & formats[i]) == 0) {
            continue;
        }
        efi_status status = tcg2->get_event_log(tcg2, formats[i], location,
                                              last_entry, truncated);
        if (status == EFI_SUCCESS) {
            *format = formats[i];
            return true;
        }
        printv("tpm: GetEventLog for log format %u failed: %X\n",
               (uint32_t)formats[i], (uint64_t)status);
    }

    return false;
}

#define EVENT_LOG_UNCAPTURED 0
#define EVENT_LOG_CAPTURED 1
#define EVENT_LOG_UNAVAILABLE 2

static int event_log_state = EVENT_LOG_UNCAPTURED;
static uint32_t event_log_format;
static void *event_log_copy;
static size_t event_log_size;
static size_t event_log_capacity;
static size_t event_log_preboot_size;
static bool event_log_truncated;

// Set where the log is known to end with the first event_log_preboot_count
// events of the final events table, which take event_log_preboot_size bytes.
static bool event_log_appendable;
static uint64_t event_log_preboot_count;
static struct tcg_digest_sizes event_log_digest_sizes;

static bool event_log_capture(void) {
    uint32_t format;
    efi_physical_address location = 0;
    efi_physical_address last_entry = 0;
    bool truncated = false;

    if (tcg2 != NULL) {
        if (!tcg2_get_event_log(&format, &location, &last_entry, &truncated)) {
            printv("tpm: unable to retrieve the event log\n");
            return false;
        }
    } else if (cc != NULL && (supported_event_logs & EFI_CC_EVENT_LOG_FORMAT_TCG_2) != 0) {
        format = EFI_TCG2_EVENT_LOG_FORMAT_TCG_2;
        efi_status status = cc->get_event_log(
            cc, EFI_CC_EVENT_LOG_FORMAT_TCG_2, &location, &last_entry, &truncated
        );
        if (status != EFI_SUCCESS) {
            printv("tpm: CC GetEventLog failed: %X\n", (uint64_t)status);
            return false;
        }
    } else {
        return false;
    }

    if (location == 0 || (uintptr_t)location != location) {
        printv("tpm: firmware returned no usable event log\n");
        return false;
    }

    const uint8_t *log_data = (const uint8_t *)(uintptr_t)location;
    struct tcg_digest_sizes sizes = { 0 };
    size_t size = 0;

    // A last entry of 0 stands for a log with no events (TCG EFI Protocol
    // Specification Level 00 Revision 00.13, section 6.5.3).
    if (last_entry != 0) {
        size_t limit = MIN((size_t)TCG_LOG_MAX_SIZE, log_memory_extent((uintptr_t)location));
        if (last_entry < location || last_entry - location >= limit) {
            printv("tpm: event log last entry %X is out of range\n", (uint64_t)last_entry);
            return false;
        }
        size = tcg_log_size(log_data, limit, last_entry - location, format, &sizes);
        if (size == 0) {
            printv("tpm: event log is malformed or too large\n");
            return false;
        }
    }

    void *copy = NULL;
    size_t capacity = size;
    if (size != 0) {
        if (format == EFI_TCG2_EVENT_LOG_FORMAT_TCG_2) {
            capacity += TCG_LOG_HEADROOM;
        }
        copy = ext_mem_alloc(capacity);
        memcpy(copy, log_data, size);
    }

    // A truncated log can lack events that the final events table holds.
    size_t preboot_size = 0;
    uint64_t preboot_count = 0;
    bool appendable = false;
    if (truncated) {
        printv("tpm: firmware event log is truncated\n");
    } else if (format == EFI_TCG2_EVENT_LOG_FORMAT_TCG_2 && size != 0) {
        appendable = tcg_final_events_preboot(copy, size, &sizes,
            &preboot_count, &preboot_size);
    }

    event_log_format = format;
    event_log_copy = copy;
    event_log_size = size;
    event_log_capacity = capacity;
    event_log_preboot_size = preboot_size;
    event_log_truncated = truncated;
    event_log_appendable = appendable;
    event_log_preboot_count = preboot_count;
    event_log_digest_sizes = sizes;

    printv("tpm: captured %U byte event log, format %u, final events pre-boot size %U\n",
           (uint64_t)size, format, (uint64_t)preboot_size);
    return true;
}

bool tpm_get_event_log(uint32_t *format, void **address, size_t *size) {
    if (event_log_state == EVENT_LOG_UNCAPTURED) {
        event_log_state = event_log_capture() ? EVENT_LOG_CAPTURED : EVENT_LOG_UNAVAILABLE;
    }

    if (event_log_state != EVENT_LOG_CAPTURED) {
        return false;
    }

    *format = event_log_format;
    *address = event_log_copy;
    *size = event_log_size;
    return true;
}

bool tpm_event_log_is_truncated(void) {
    return event_log_state == EVENT_LOG_CAPTURED && event_log_truncated;
}

size_t tpm_append_final_events(void) {
    if (!event_log_appendable) {
        return event_log_size;
    }

    struct log_reader r;
    uint64_t entries;
    if (!final_events_reader(&r, &entries) || entries < event_log_preboot_count
     || !log_skip(&r, event_log_preboot_size)) {
        return event_log_size;
    }
    const uint8_t *events = r.data + r.pos;
    size_t room = MIN(event_log_capacity - event_log_size, r.size - r.pos);
    size_t total = 0;

    for (size_t i = 0; i < entries - event_log_preboot_count; i++) {
        size_t size = tcg_pcr_event2_size(events + total, room - total,
            &event_log_digest_sizes);
        if (size == 0) {
            printv("tpm: cannot append the events logged after the capture\n");
            return event_log_size;
        }
        total += size;
    }

    memcpy((uint8_t *)event_log_copy + event_log_size, events, total);
    event_log_size += total;
    event_log_preboot_size += total;
    event_log_preboot_count = entries;

    printv("tpm: appended %U bytes of events logged after the capture\n", (uint64_t)total);
    return event_log_size;
}

size_t tpm_get_final_events_preboot_size(void) {
    if (event_log_state != EVENT_LOG_CAPTURED) {
        return 0;
    }
    return event_log_preboot_size;
}

void tpm_release_event_log(void) {
    if (event_log_copy != NULL) {
        pmm_free(event_log_copy, event_log_capacity);
    }

    event_log_copy = NULL;
    event_log_size = 0;
    event_log_capacity = 0;
    event_log_preboot_size = 0;
    event_log_appendable = false;
    event_log_state = EVENT_LOG_UNAVAILABLE;
}

void *tpm_get_final_events_table(void) {
    if (!tpm_present()) {
        return NULL;
    }

    struct efi_guid guid = EFI_TCG2_FINAL_EVENTS_TABLE_GUID;
    if (cc != NULL) {
        guid = (struct efi_guid)EFI_CC_FINAL_EVENTS_TABLE_GUID;
    }

    for (size_t i = 0; i < gST->number_of_table_entries; i++) {
        if (memcmp(&gST->configuration_table[i].vendor_guid,
                   &guid, sizeof(struct efi_guid)) == 0) {
            return gST->configuration_table[i].vendor_table;
        }
    }
    return NULL;
}

#endif
