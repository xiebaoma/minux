#include <stdint.h>

#define EFIAPI __attribute__((ms_abi))

typedef uintptr_t efi_status;
typedef uint16_t efi_char16;

struct efi_table_header {
    uint64_t signature;
    uint32_t revision;
    uint32_t header_size;
    uint32_t crc32;
    uint32_t reserved;
};

/* UEFI protocol and system table prefixes through OutputString and ConOut. */
struct efi_text_output {
    efi_status (EFIAPI *reset)(struct efi_text_output *self,
                               uint8_t extended_verification);
    efi_status (EFIAPI *output_string)(struct efi_text_output *self,
                                       efi_char16 *string);
};

struct efi_text_input;

struct efi_system_table {
    struct efi_table_header header;
    efi_char16 *firmware_vendor;
    uint32_t firmware_revision;
    void *console_in_handle;
    struct efi_text_input *con_in;
    void *console_out_handle;
    struct efi_text_output *con_out;
};

efi_status EFIAPI efi_main(void *image_handle, struct efi_system_table *system_table)
{
    static efi_char16 message[] = u"Minux v4.1 UEFI probe\r\n";
    struct efi_text_output *console = system_table->con_out;

    (void)image_handle;
    return console->output_string(console, message);
}
