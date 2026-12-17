#ifndef PXE__SNP_TFTP_H
#define PXE__SNP_TFTP_H

#include <stdbool.h>
#include <stdint.h>
#if defined(UEFI)
#   include <efi.h>
#endif
#include <fs/file.h>
#include <lib/part.h>

#if defined(UEFI)
struct file_handle *snp_tftp_open(
    struct volume *part,
    const union efi_ip_address *server_ip_in,
    bool explicit_server,
    const char *name
);
#endif

#endif
