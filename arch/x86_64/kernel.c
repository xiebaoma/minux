#include "boot.h"

#define COM1 0x3f8
#define UART_DATA 0
#define UART_INTERRUPT_ENABLE 1
#define UART_FIFO_CONTROL 2
#define UART_LINE_CONTROL 3
#define UART_MODEM_CONTROL 4
#define UART_LINE_STATUS 5
#define UART_DLAB 0x80
#define UART_8N1 0x03
#define UART_TX_EMPTY 0x20
#define EFI_CONVENTIONAL_MEMORY 7

static void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static void serial_init(void)
{
    outb(COM1 + UART_LINE_CONTROL, UART_8N1);
    outb(COM1 + UART_INTERRUPT_ENABLE, 0);
    outb(COM1 + UART_LINE_CONTROL, UART_DLAB);
    outb(COM1 + UART_DATA, 1); /* 115200 baud with a standard UART clock. */
    outb(COM1 + UART_INTERRUPT_ENABLE, 0);
    outb(COM1 + UART_LINE_CONTROL, UART_8N1);
    outb(COM1 + UART_FIFO_CONTROL, 0x07); /* Enable and clear the FIFOs. */
    outb(COM1 + UART_MODEM_CONTROL, 0x03); /* DTR and RTS, no UART IRQ. */
}

static void serial_write(const char *message)
{
    while (*message) {
        while (!(inb(COM1 + UART_LINE_STATUS) & UART_TX_EMPTY))
            __asm__ volatile("pause");
        outb(COM1 + UART_DATA, (uint8_t)*message++);
    }
}

static void serial_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char number[19] = "0x";

    for (unsigned int i = 2; i < 18; i++) {
        number[i] = digits[value >> 60];
        value <<= 4;
    }
    serial_write(number);
}

static int valid_rsdp(uint64_t address)
{
    if (!address)
        return 0;
    const uint8_t *rsdp = (const uint8_t *)(uintptr_t)address;
    static const char signature[] = "RSD PTR ";
    uint8_t checksum = 0;

    for (unsigned int i = 0; i < sizeof(signature) - 1; i++)
        if (rsdp[i] != (uint8_t)signature[i])
            return 0;
    for (unsigned int i = 0; i < 20; i++)
        checksum += rsdp[i];
    return checksum == 0;
}

static void print_boot_info(const struct x86_boot_info *info)
{
    if (info->magic != X86_BOOT_MAGIC || info->version != X86_BOOT_VERSION ||
        info->size != sizeof(*info) || info->descriptor_version != 1 ||
        info->descriptor_size < sizeof(struct x86_efi_memory_descriptor) ||
        info->descriptor_size % 8 || !info->memory_map_size ||
        info->memory_map_size > info->memory_map.size ||
        info->memory_map_size % info->descriptor_size || !valid_rsdp(info->rsdp)) {
        serial_write("Minux: invalid UEFI handoff\r\n");
        return;
    }

    uint64_t conventional_pages = 0;
    for (uint64_t offset = 0; offset < info->memory_map_size; offset += info->descriptor_size) {
        const struct x86_efi_memory_descriptor *entry =
            (const void *)(uintptr_t)(info->memory_map.base + offset);
        if (entry->type == EFI_CONVENTIONAL_MEMORY)
            conventional_pages += entry->pages;
    }
    serial_write("Minux: UEFI descriptors=");
    serial_hex(info->memory_map_size / info->descriptor_size);
    serial_write(" conventional pages=");
    serial_hex(conventional_pages);
    serial_write(" ACPI RSDP=");
    serial_hex(info->rsdp);
    serial_write("\r\n");
}

_Noreturn void x86_64_kernel_main(const struct x86_boot_info *info)
{
    serial_init();
    serial_write("Minux v4.2 x86-64 kernel entered\r\n");
    print_boot_info(info);
    for (;;)
        __asm__ volatile("hlt");
}
