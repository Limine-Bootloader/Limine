#ifndef LIB__TPM_H
#define LIB__TPM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#if defined(UEFI)
#   include <efi.h>
#endif

// PCR 8 and 9 follow the GRUB convention:
//   PCR 8: kernel command line and other authoritative strings
//   PCR 9: raw configuration, kernel image, initrd, and device tree
#define TPM_PCR_BOOT_AUTH       8
#define TPM_PCR_LOADED_IMAGES   9

// TCG PC Client Platform Firmware Profile 1.06 revision 52 event types.
#define TPM_EV_IPL              0x0000000d

#if defined(UEFI)

void tpm_init(void);

void tpm_warn_capabilities(void);

// True if a TCG2 protocol with a TPM present, or else a CC measurement
// protocol, is available.
bool tpm_present(void);

void tpm_measure(uint32_t pcr, uint32_t event_type,
                 const void *data, size_t data_size,
                 const char *desc_prefix, const char *desc_value);

// Measure a config-supplied URI string into the given PCR with any trailing
// `#<hash>` suffix stripped, so the digest captures only the policy-stable
// portion (resource, root, path, and any `$` decompression marker). The
// event description shows the same stripped string.
void tpm_measure_path(uint32_t pcr, uint32_t event_type,
                      const char *desc_prefix, const char *path);

// Capture the event log of the TPM or CC platform into bootloader-reclaimable
// memory and expose the raw event stream. A CC platform's events hold the
// indices of its measurement registers rather than PCRs. `format` receives the
// TCG event log format identifier (1 = TCG 1.2, 2 = TCG 2.0 crypto-agile).
// Returns false if there is neither or capture failed.
bool tpm_get_event_log(uint32_t *format, void **address, size_t *size);

// Whether the firmware had no room for all events in the log that
// tpm_get_event_log() gave.
bool tpm_event_log_is_truncated(void);

// Append to the captured crypto-agile log the events the final events table
// has gained since, those ExitBootServices() logs among them, and return the
// log's size. None are appended unless all of them fit in the room the capture
// kept for them.
size_t tpm_append_final_events(void);

// Free the captured event log buffer. Subsequent tpm_get_event_log() calls
// return false.
void tpm_release_event_log(void);

// Size in bytes of the events the firmware's final events table already held
// when the event log was captured, which the captured log holds as well. 0 if
// that is unknown, or if no log has been captured.
size_t tpm_get_final_events_preboot_size(void);

// Locate the final events table of the protocol measured through, both kinds
// having the same layout. Returns NULL if there is no such protocol or table.
void *tpm_get_final_events_table(void);

#endif

#endif
