#ifndef MINUX_X86_64_IOREMAP_H
#define MINUX_X86_64_IOREMAP_H

#include <minux/types.h>

struct x86_boot_info;

/* Install the shared I/O window before creating user roots. */
const char *x86_ioremap_init(const struct x86_boot_info *info);

/* Read-only ACPI reclaim/NVS memory. Release with iounmap(). */
const void *x86_map_acpi(u64 phys, size_t size);

#endif
