#ifndef PROTOS__CHAINLOAD_H
#define PROTOS__CHAINLOAD_H

#include <stdnoreturn.h>

noreturn void chainload(char *config, char *cmdline);

#if defined(UEFI)
struct efi_device_path_protocol;
struct file_handle;

struct efi_device_path_protocol *chainload_efi_file_path(const struct file_handle *image);
#endif

#endif
