#include "elf.h"

#include "../boot.h"

#define ELF_LOAD 1
#define ELF_DYNAMIC 2
#define ELF_INTERP 3
#define ELF_EXECUTE 1
#define ELF_X86_64 62
#define ELF_POSITION_INDEPENDENT 3

struct elf_header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf_segment {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

_Static_assert(sizeof(struct elf_header) == 64, "ELF64 header layout");
_Static_assert(sizeof(struct elf_segment) == 56, "ELF64 program header layout");

efi_status load_kernel_elf(struct efi_boot_services *bs, const void *file, size_t size,
                           struct x86_boot_range *range, uint64_t *entry)
{
    const struct elf_header *header = file;
    uint64_t image_size = 0;
    int entry_found = 0;

    if (size < sizeof(*header) || header->ident[0] != 0x7f ||
        header->ident[1] != 'E' || header->ident[2] != 'L' || header->ident[3] != 'F' ||
        header->ident[4] != 2 || header->ident[5] != 1 || header->ident[6] != 1 ||
        header->type != ELF_POSITION_INDEPENDENT || header->machine != ELF_X86_64 ||
        header->version != 1 || header->ehsize != sizeof(*header) ||
        header->phentsize != sizeof(struct elf_segment) || header->phoff < sizeof(*header) ||
        header->phoff % _Alignof(struct elf_segment) || header->phoff > size ||
        header->phnum > (size - header->phoff) / sizeof(struct elf_segment))
        return EFI_LOAD_ERROR;

    const struct elf_segment *segments = (const void *)((const uint8_t *)file + header->phoff);
    for (uint16_t i = 0; i < header->phnum; i++) {
        const struct elf_segment *p = &segments[i];
        if (p->type == ELF_DYNAMIC || p->type == ELF_INTERP)
            return EFI_LOAD_ERROR;
        if (p->type != ELF_LOAD)
            continue;
        if (p->filesz > p->memsz || p->offset > size || p->filesz > size - p->offset ||
            p->vaddr < image_size || p->vaddr > KERNEL_ELF_LIMIT ||
            p->memsz > KERNEL_ELF_LIMIT - p->vaddr || p->align > X86_BOOT_PAGE_SIZE ||
            (p->align && ((p->align & (p->align - 1)) || (p->vaddr - p->offset) % p->align)))
            return EFI_LOAD_ERROR;

        image_size = p->vaddr + p->memsz;
        if ((p->flags & ELF_EXECUTE) && header->entry >= p->vaddr &&
            header->entry - p->vaddr < p->filesz)
            entry_found = 1;
    }
    if (!entry_found)
        return EFI_LOAD_ERROR;

    size_t pages = (image_size + X86_BOOT_PAGE_SIZE - 1) / X86_BOOT_PAGE_SIZE;
    uint64_t base;
    efi_status status = bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, pages, &base);
    if (status != EFI_SUCCESS)
        return status;

    /* Zero alignment gaps and the part of each PT_LOAD extending beyond its file bytes. */
    for (size_t i = 0; i < pages * X86_BOOT_PAGE_SIZE; i++)
        ((uint8_t *)(uintptr_t)base)[i] = 0;
    for (uint16_t i = 0; i < header->phnum; i++) {
        const struct elf_segment *p = &segments[i];
        if (p->type != ELF_LOAD)
            continue;
        for (size_t j = 0; j < p->filesz; j++)
            ((uint8_t *)(uintptr_t)(base + p->vaddr))[j] = ((const uint8_t *)file)[p->offset + j];
    }
    range->base = base;
    range->size = pages * X86_BOOT_PAGE_SIZE;
    *entry = base + header->entry;
    return EFI_SUCCESS;
}
