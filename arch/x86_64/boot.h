#ifndef MINUX_X86_64_BOOT_H
#define MINUX_X86_64_BOOT_H

#include <stdint.h>

#define X86_BOOT_MAGIC UINT64_C(0x4d494e5558424f4f)
#define X86_BOOT_VERSION 2
#define X86_BOOT_CMDLINE_MAX 256
#define X86_BOOT_PAGE_SIZE 4096
#define X86_BOOT_RSDP_SIZE 20

struct x86_boot_range {
    uint64_t base;
    uint64_t size;
};

/* Physical addresses. The loader identity maps the ranges and the RSDP. */
struct x86_boot_info {
    uint64_t magic;
    uint32_t version;
    uint32_t size;
    struct x86_boot_range kernel;
    struct x86_boot_range bootstrap; /* Includes this struct, page tables and stack. */
    struct x86_boot_range memory_map; /* Entire allocation, including spare space. */
    uint64_t memory_map_size;
    uint64_t descriptor_size;
    uint32_t descriptor_version;
    uint32_t reserved;
    uint64_t rsdp;
    char cmdline[X86_BOOT_CMDLINE_MAX];
};

/* The common prefix of a UEFI version 1 memory descriptor. */
struct x86_efi_memory_descriptor {
    uint32_t type;
    uint32_t padding;
    uint64_t physical_start;
    uint64_t virtual_start;
    uint64_t pages;
    uint64_t attributes;
};

_Static_assert(sizeof(struct x86_boot_info) == 352, "x86 boot ABI");
_Static_assert(sizeof(struct x86_efi_memory_descriptor) == 40, "UEFI memory descriptor");

enum x86_efi_memory_type {
    X86_EFI_RESERVED_MEMORY = 0,
    X86_EFI_CONVENTIONAL_MEMORY = 7,
    X86_EFI_ACPI_RECLAIM_MEMORY = 9,
    X86_EFI_ACPI_MEMORY_NVS = 10,
    X86_EFI_MEMORY_MAPPED_IO = 11,
};

/* The caller supplies the mapped address of the descriptor buffer. */
static inline const struct x86_efi_memory_descriptor *
x86_efi_descriptor(const uint8_t *memory_map, uint64_t offset)
{
    return (const void *)(memory_map + offset);
}

#endif
