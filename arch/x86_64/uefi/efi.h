#ifndef MINUX_X86_64_EFI_H
#define MINUX_X86_64_EFI_H

#include <stddef.h>
#include <stdint.h>

#define EFIAPI __attribute__((ms_abi))
#define EFI_SUCCESS 0
#define EFI_INVALID_PARAMETER (UINT64_C(1) << 63 | 2)
#define EFI_BUFFER_TOO_SMALL (UINT64_C(1) << 63 | 5)
#define EFI_OUT_OF_RESOURCES (UINT64_C(1) << 63 | 9)
#define EFI_NOT_FOUND (UINT64_C(1) << 63 | 14)
#define EFI_LOAD_ERROR (UINT64_C(1) << 63 | 1)
#define EFI_ALLOCATE_ANY_PAGES 0
#define EFI_LOADER_DATA 2
#define EFI_FILE_MODE_READ 1

typedef uint64_t efi_status;
typedef uint16_t efi_char16;

struct efi_guid {
    uint32_t a;
    uint16_t b, c;
    uint8_t d[8];
};

struct efi_table_header {
    uint64_t signature;
    uint32_t revision;
    uint32_t header_size;
    uint32_t crc32;
    uint32_t reserved;
};

struct efi_text_output {
    void *reset;
    efi_status (EFIAPI *output_string)(struct efi_text_output *, const efi_char16 *);
};

struct efi_boot_services {
    struct efi_table_header header;
    void *raise_tpl;
    void *restore_tpl;
    efi_status (EFIAPI *allocate_pages)(uint32_t, uint32_t, size_t, uint64_t *);
    efi_status (EFIAPI *free_pages)(uint64_t, size_t);
    efi_status (EFIAPI *get_memory_map)(size_t *, void *, size_t *, size_t *, uint32_t *);
    efi_status (EFIAPI *allocate_pool)(uint32_t, size_t, void **);
    efi_status (EFIAPI *free_pool)(void *);
    void *event_and_protocol_services[9];
    efi_status (EFIAPI *handle_protocol)(void *, const struct efi_guid *, void **);
    void *protocol_and_image_services[9];
    efi_status (EFIAPI *exit_boot_services)(void *, size_t);
};

struct efi_config_table {
    struct efi_guid guid;
    void *table;
};

struct efi_system_table {
    struct efi_table_header header;
    efi_char16 *firmware_vendor;
    uint32_t firmware_revision;
    void *console_in_handle;
    void *con_in;
    void *console_out_handle;
    struct efi_text_output *con_out;
    void *console_err_handle;
    struct efi_text_output *con_err;
    void *runtime_services;
    struct efi_boot_services *boot_services;
    size_t config_table_count;
    const struct efi_config_table *config_tables;
};

struct efi_loaded_image {
    uint32_t revision;
    void *parent_handle;
    struct efi_system_table *system_table;
    void *device_handle;
};

struct efi_file {
    uint64_t revision;
    efi_status (EFIAPI *open)(struct efi_file *, struct efi_file **,
                             const efi_char16 *, uint64_t, uint64_t);
    efi_status (EFIAPI *close)(struct efi_file *);
    void *delete_file;
    efi_status (EFIAPI *read)(struct efi_file *, size_t *, void *);
    void *write;
    efi_status (EFIAPI *get_position)(struct efi_file *, uint64_t *);
    efi_status (EFIAPI *set_position)(struct efi_file *, uint64_t);
};

struct efi_filesystem {
    uint64_t revision;
    efi_status (EFIAPI *open_volume)(struct efi_filesystem *, struct efi_file **);
};

_Static_assert(offsetof(struct efi_boot_services, handle_protocol) == 152, "UEFI HandleProtocol");
_Static_assert(offsetof(struct efi_boot_services, exit_boot_services) == 232, "UEFI ExitBootServices");
_Static_assert(offsetof(struct efi_system_table, boot_services) == 96, "UEFI BootServices");
_Static_assert(offsetof(struct efi_system_table, config_tables) == 112, "UEFI ConfigurationTable");
_Static_assert(offsetof(struct efi_file, set_position) == 56, "UEFI File SetPosition");

#endif
