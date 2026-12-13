#ifndef MINUX_X86_64_UEFI_ELF_H
#define MINUX_X86_64_UEFI_ELF_H

#include "efi.h"

#define KERNEL_ELF_LIMIT (16 * 1024 * 1024)

struct x86_boot_range;

efi_status load_kernel_elf(struct efi_boot_services *, const void *, size_t,
                           struct x86_boot_range *, uint64_t *);

#endif
