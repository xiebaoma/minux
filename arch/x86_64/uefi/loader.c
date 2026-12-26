#include "../boot.h"
#include "elf.h"

#define PAGE_TABLE_ENTRIES 512
#define PAGE_TABLE_COUNT 32
#define BOOT_STACK_SIZE (32 * 1024)
#define LARGE_PAGE_SIZE (UINT64_C(1) << 21)
#define IDENTITY_LIMIT (UINT64_C(1) << 47)
#define PAGE_PRESENT UINT64_C(1)
#define PAGE_WRITABLE UINT64_C(2)
#define PAGE_LARGE (UINT64_C(1) << 7)

struct boot_storage {
    uint64_t tables[PAGE_TABLE_COUNT][PAGE_TABLE_ENTRIES];
    uint8_t stack[BOOT_STACK_SIZE];
    struct x86_boot_info info;
};

struct boot_mapping {
    struct boot_storage *storage;
    size_t table_count;
    unsigned int root_shift;
};

static const struct efi_guid loaded_image_guid =
    {0x5b1b31a1, 0x9562, 0x11d2, {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const struct efi_guid filesystem_guid =
    {0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}};
static const struct efi_guid acpi_guid =
    {0xeb9d2d30, 0x2d88, 0x11d3, {0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d}};
static const struct efi_guid acpi2_guid =
    {0x8868e871, 0xe4f1, 0x11d3, {0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81}};

_Noreturn void EFIAPI x86_enter_kernel(uint64_t cr3, uint64_t entry,
                                      void *stack_top, struct x86_boot_info *info);
extern const uint8_t x86_enter_kernel_end[];

static size_t page_count(uint64_t bytes)
{
    return bytes / X86_BOOT_PAGE_SIZE + (bytes % X86_BOOT_PAGE_SIZE != 0);
}

static void free_range(struct efi_boot_services *bs, struct x86_boot_range *range)
{
    if (range->size) {
        bs->free_pages(range->base, page_count(range->size));
        range->size = 0;
    }
}

static void message(const struct efi_system_table *st, const efi_char16 *text)
{
    if (st->con_out)
        st->con_out->output_string(st->con_out, text);
}

static int same_guid(const struct efi_guid *a, const struct efi_guid *b)
{
    const uint8_t *left = (const uint8_t *)a;
    const uint8_t *right = (const uint8_t *)b;

    for (size_t i = 0; i < sizeof(*a); i++)
        if (left[i] != right[i])
            return 0;
    return 1;
}

static uint64_t find_rsdp(const struct efi_system_table *st)
{
    uint64_t acpi1 = 0;

    for (size_t i = 0; i < st->config_table_count; i++) {
        const struct efi_config_table *table = &st->config_tables[i];

        if (table->table && same_guid(&table->guid, &acpi2_guid))
            return (uintptr_t)table->table;
        if (table->table && same_guid(&table->guid, &acpi_guid))
            acpi1 = (uintptr_t)table->table;
    }
    return acpi1;
}

static efi_status read_cmdline(struct efi_file *root, struct x86_boot_info *info)
{
    struct efi_file *file;
    size_t size = sizeof(info->cmdline);
    efi_status status = root->open(root, &file, u"\\EFI\\BOOT\\MINUX.CFG", EFI_FILE_MODE_READ, 0);
    if (status == EFI_NOT_FOUND)
        return EFI_SUCCESS;
    if (status != EFI_SUCCESS)
        return status;

    /* Read one extra byte so a truncated option can never take effect. */
    status = file->read(file, &size, info->cmdline);
    file->close(file);
    if (status != EFI_SUCCESS)
        return status;
    if (size >= sizeof(info->cmdline))
        return EFI_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < size; i++) {
        char c = info->cmdline[i];
        if (c == '\r' || c == '\n' || c == '\t')
            info->cmdline[i] = ' ';
        else if (c < ' ' || c > '~')
            return EFI_INVALID_PARAMETER;
    }
    while (size && info->cmdline[size - 1] == ' ')
        size--;
    info->cmdline[size] = '\0';
    return EFI_SUCCESS;
}

static efi_status read_boot_files(void *image, const struct efi_system_table *st,
                                  struct x86_boot_info *info, void **buffer, size_t *size)
{
    struct efi_boot_services *bs = st->boot_services;
    struct efi_file *root, *file;
    void *interface;
    uint64_t length;
    efi_status status = bs->handle_protocol(image, &loaded_image_guid, &interface);
    if (status != EFI_SUCCESS)
        return status;
    const struct efi_loaded_image *loaded_image = interface;
    status = bs->handle_protocol(loaded_image->device_handle, &filesystem_guid, &interface);
    if (status != EFI_SUCCESS)
        return status;
    struct efi_filesystem *filesystem = interface;
    status = filesystem->open_volume(filesystem, &root);
    if (status != EFI_SUCCESS)
        return status;
    status = root->open(root, &file, u"\\EFI\\BOOT\\MINUX.ELF", EFI_FILE_MODE_READ, 0);
    if (status != EFI_SUCCESS) {
        root->close(root);
        return status;
    }

    status = file->set_position(file, UINT64_MAX);
    if (status == EFI_SUCCESS)
        status = file->get_position(file, &length);
    if (status == EFI_SUCCESS && (!length || length > KERNEL_ELF_LIMIT))
        status = EFI_LOAD_ERROR;
    if (status == EFI_SUCCESS)
        status = file->set_position(file, 0);
    if (status == EFI_SUCCESS)
        status = bs->allocate_pool(EFI_LOADER_DATA, length, buffer);
    if (status == EFI_SUCCESS) {
        *size = length;
        status = file->read(file, size, *buffer);
        if (status == EFI_SUCCESS && *size != length)
            status = EFI_LOAD_ERROR;
    }
    file->close(file);
    if (status == EFI_SUCCESS && read_cmdline(root, info) != EFI_SUCCESS) {
        info->cmdline[0] = '\0';
        message(st, u"Minux: ignoring unreadable or invalid MINUX.CFG\r\n");
    }
    root->close(root);
    return status;
}

static int map_identity(struct boot_mapping *mapping, struct x86_boot_range range)
{
    if (!range.size || range.base >= IDENTITY_LIMIT || range.size > IDENTITY_LIMIT - range.base)
        return 0;

    uint64_t end = range.base + range.size;
    for (uint64_t address = range.base & ~(LARGE_PAGE_SIZE - 1); address < end;
         address += LARGE_PAGE_SIZE) {
        uint64_t *table = mapping->storage->tables[0];
        for (unsigned int shift = mapping->root_shift; shift > 21; shift -= 9) {
            uint64_t *entry = &table[(address >> shift) & (PAGE_TABLE_ENTRIES - 1)];
            if (!*entry) {
                if (mapping->table_count == PAGE_TABLE_COUNT)
                    return 0;
                uint64_t child = (uintptr_t)mapping->storage->tables[mapping->table_count++];
                *entry = child | PAGE_PRESENT | PAGE_WRITABLE;
            }
            table = (void *)(uintptr_t)(*entry & ~(uint64_t)(X86_BOOT_PAGE_SIZE - 1));
        }
        table[(address >> 21) & (PAGE_TABLE_ENTRIES - 1)] =
            address | PAGE_PRESENT | PAGE_WRITABLE | PAGE_LARGE;
    }
    return 1;
}

static _Noreturn void stop_after_exit_attempt(void)
{
    for (;;)
        __asm__ volatile("cli; hlt");
}

static efi_status handoff(void *image, struct efi_boot_services *bs,
                          struct boot_mapping *mapping, uint64_t entry)
{
    struct boot_storage *storage = mapping->storage;
    struct x86_boot_info *info = &storage->info;
    int exit_attempted = 0;

    for (;;) {
        size_t size = info->memory_map.size;
        size_t key, descriptor_size;
        uint32_t descriptor_version;
        efi_status status = bs->get_memory_map(&size, (void *)(uintptr_t)info->memory_map.base,
                                               &key, &descriptor_size, &descriptor_version);
        if (status == EFI_BUFFER_TOO_SMALL && !exit_attempted) {
            /* Allocation can add descriptors before the next GetMemoryMap. */
            size_t pages = page_count(size) + 2;
            uint64_t base;
            if (pages > SIZE_MAX / X86_BOOT_PAGE_SIZE)
                return EFI_OUT_OF_RESOURCES;
            status = bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA, pages, &base);
            if (status != EFI_SUCCESS)
                return status;
            free_range(bs, &info->memory_map);
            info->memory_map = (struct x86_boot_range){base, pages * X86_BOOT_PAGE_SIZE};
            if (!map_identity(mapping, info->memory_map))
                return EFI_OUT_OF_RESOURCES;
            continue;
        }
        if (status != EFI_SUCCESS) {
            if (exit_attempted)
                stop_after_exit_attempt();
            return status;
        }

        info->memory_map_size = size;
        info->descriptor_size = descriptor_size;
        info->descriptor_version = descriptor_version;
        status = bs->exit_boot_services(image, key);
        if (status == EFI_SUCCESS)
            x86_enter_kernel((uintptr_t)storage->tables[0], entry,
                             storage->stack + sizeof(storage->stack), info);
        if (status != EFI_INVALID_PARAMETER)
            stop_after_exit_attempt();
        /* The firmware may already have shut down devices. Refresh only the map and key. */
        exit_attempted = 1;
    }
}

efi_status EFIAPI efi_main(void *image, struct efi_system_table *st)
{
    struct efi_boot_services *bs = st->boot_services;
    struct x86_boot_range bootstrap, kernel = {0, 0};
    uint64_t entry, cr4;
    void *file = NULL;
    size_t file_size = 0;

    message(st, u"Minux v4.2 UEFI loader\r\n");
    bootstrap.size = page_count(sizeof(struct boot_storage)) * X86_BOOT_PAGE_SIZE;
    efi_status status = bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA,
                                           page_count(bootstrap.size), &bootstrap.base);
    if (status != EFI_SUCCESS) {
        message(st, u"Minux: cannot allocate bootstrap memory\r\n");
        return status;
    }
    struct boot_storage *storage = (void *)(uintptr_t)bootstrap.base;
    for (size_t i = 0; i < bootstrap.size; i++)
        ((uint8_t *)storage)[i] = 0;

    struct x86_boot_info *info = &storage->info;
    status = read_boot_files(image, st, info, &file, &file_size);
    if (status == EFI_SUCCESS)
        status = load_kernel_elf(bs, file, file_size, &kernel, &entry);
    if (file)
        bs->free_pool(file);
    if (status != EFI_SUCCESS) {
        free_range(bs, &bootstrap);
        message(st, u"Minux: cannot load \\EFI\\BOOT\\MINUX.ELF\r\n");
        return status;
    }

    info->magic = X86_BOOT_MAGIC;
    info->version = X86_BOOT_VERSION;
    info->size = sizeof(*info);
    info->kernel = kernel;
    info->bootstrap = bootstrap;
    info->rsdp = find_rsdp(st);

    /* Keep the firmware's paging depth when switching to our identity map. */
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    struct boot_mapping mapping = {storage, 1, cr4 & (1 << 12) ? 48 : 39};
    uint64_t start = (uintptr_t)x86_enter_kernel;
    struct x86_boot_range transition = {start, (uintptr_t)x86_enter_kernel_end - start};
    struct x86_boot_range rsdp = {info->rsdp, X86_BOOT_RSDP_SIZE};
    if (!info->rsdp) {
        status = EFI_NOT_FOUND;
        message(st, u"Minux: no ACPI RSDP in UEFI configuration table\r\n");
    } else if (!map_identity(&mapping, bootstrap) || !map_identity(&mapping, kernel) ||
               !map_identity(&mapping, transition) || !map_identity(&mapping, rsdp)) {
        status = EFI_OUT_OF_RESOURCES;
        message(st, u"Minux: cannot build transition mappings\r\n");
    } else {
        message(st, u"Minux: entering x86-64 kernel\r\n");
        status = handoff(image, bs, &mapping, entry);
        message(st, u"Minux: cannot acquire the UEFI memory map\r\n");
    }
    free_range(bs, &info->memory_map);
    free_range(bs, &bootstrap);
    free_range(bs, &kernel);
    return status;
}
