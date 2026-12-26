#include <minux/hwinfo.h>
#include <minux/igc.h>
#include <minux/errno.h>
#include <minux/init.h>
#include <minux/memblock.h>
#include <minux/page.h>
#include <minux/panic.h>
#include <minux/pci.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/uart16550.h>
#include "acpi.h"
#include "boot.h"
#include "paging.h"
#include "ioremap.h"
#include "serial.h"
#include "timer.h"
#include "trap.h"

#define EFI_MEMORY_DESCRIPTOR_VERSION 1
#define EFI_MEMORY_RUNTIME (UINT64_C(1) << 63)

_Static_assert(PAGE_SIZE == X86_BOOT_PAGE_SIZE, "x86 boot page size");
_Static_assert(X86_BOOT_CMDLINE_MAX <= HW_CMDLINE_MAX, "x86 command line fits hwinfo");

static struct x86_acpi_platform acpi_platform;
static const char *acpi_error;

static void serial_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char number[19] = "0x";

    for (unsigned int i = 2; i < 18; i++) {
        number[i] = digits[value >> 60];
        value <<= 4;
    }
    x86_serial_write(number);
}

void machine_halt(void)
{
    for (;;)
        __asm__ volatile("cli; hlt");
}

int machine_prepare_power_off(void)
{
    return x86_acpi_prepare_power_off(&acpi_platform);
}

void machine_power_off(void)
{
    __asm__ volatile("cli");
    igc_net_shutdown();
    igc_shutdown();
    uart16550_flush();
    x86_acpi_power_off(&acpi_platform);
    machine_halt();
}

void machine_restart(void)
{
    __asm__ volatile("cli");
    igc_net_shutdown();
    igc_shutdown();
    uart16550_flush();
    x86_acpi_restart(&acpi_platform);
    machine_halt();
}

_Noreturn void x86_kernel_exception(const struct pt_regs *frame, uint64_t cr2)
{
    x86_serial_write("Minux: x86 exception vector=");
    serial_hex(frame->vector);
    x86_serial_write(" error=");
    serial_hex(frame->error_code);
    x86_serial_write(" RIP=");
    serial_hex(frame->rip);
    if (frame->vector == X86_VECTOR_PAGE_FAULT) {
        x86_serial_write(" CR2=");
        serial_hex(cr2);
    }
    x86_serial_write("\r\n");
    machine_halt();
}

static bool valid_boot_range(struct x86_boot_range range)
{
    return range.size && range.base <= UINT64_MAX - range.size &&
           range.base % PAGE_SIZE == 0 && range.size % PAGE_SIZE == 0;
}

static bool valid_boot_info(const struct x86_boot_info *info, uintptr_t stack_top_pa)
{
    return info && info->magic == X86_BOOT_MAGIC && info->version == X86_BOOT_VERSION &&
           info->size == sizeof(*info) && valid_boot_range(info->kernel) &&
           valid_boot_range(info->bootstrap) && valid_boot_range(info->memory_map) &&
           (uintptr_t)info >= info->bootstrap.base &&
           (uintptr_t)info - info->bootstrap.base <= info->bootstrap.size - sizeof(*info) &&
           stack_top_pa > info->bootstrap.base &&
           stack_top_pa - info->bootstrap.base <= info->bootstrap.size &&
           info->memory_map.base && info->memory_map_size &&
           info->memory_map_size <= info->memory_map.size &&
           info->descriptor_version == EFI_MEMORY_DESCRIPTOR_VERSION &&
           info->descriptor_size >= sizeof(struct x86_efi_memory_descriptor) &&
           info->descriptor_size % _Alignof(struct x86_efi_memory_descriptor) == 0 &&
           info->memory_map_size % info->descriptor_size == 0 &&
           info->rsdp && info->rsdp <= UINT64_MAX - X86_BOOT_RSDP_SIZE;
}

static const char *init_boot_memblock(const struct x86_boot_info *info)
{
    struct memblock map = {0};
    const uint8_t *memory_map = (const void *)(uintptr_t)info->memory_map.base;

    for (uint64_t offset = 0; offset < info->memory_map_size; offset += info->descriptor_size) {
        const struct x86_efi_memory_descriptor *entry = x86_efi_descriptor(memory_map, offset);
        uint64_t start = entry->physical_start;

        if (start % PAGE_SIZE || !entry->pages || entry->pages > (UINT64_MAX - start) / PAGE_SIZE)
            return "invalid UEFI memory descriptor";

        uint64_t size = entry->pages * PAGE_SIZE;
        /* Keep Loader, Boot Services and other firmware ranges reserved for now. */
        if (entry->type == X86_EFI_CONVENTIONAL_MEMORY && !(entry->attributes & EFI_MEMORY_RUNTIME)) {
            if (!memblock_add(&map, start, size))
                return "memblock RAM region table full";
        } else if (!memblock_reserve(&map, start, size)) {
            return "memblock reserved region table full";
        }
    }
    /* Keep physical page zero out of the allocator. */
    if (!memblock_reserve(&map, 0, PAGE_SIZE) ||
        !memblock_reserve(&map, info->kernel.base, info->kernel.size) ||
        !memblock_reserve(&map, info->bootstrap.base, info->bootstrap.size) ||
        !memblock_reserve(&map, info->memory_map.base, info->memory_map.size) ||
        !memblock_reserve(&map, info->rsdp, X86_BOOT_RSDP_SIZE))
        return "memblock reserved region table full";
    if (!map.memory.count)
        return "no UEFI conventional memory";

    /* The new map is complete. Its free pages need not be mapped by the loader. */
    boot_memblock = map;
    return NULL;
}

static struct hw_device_info *init_boot_hwinfo(const struct x86_boot_info *info)
{
    hwinfo_init(&boot_hwinfo, HW_FW_UEFI_ACPI);
    hwinfo_set_cmdline(&boot_hwinfo, info->cmdline, sizeof(info->cmdline));
    boot_hwinfo.kernel = (struct hw_mem_range){info->kernel.base, info->kernel.base + info->kernel.size};

    /* Conventional PC COM1 resources; the GSI is resolved from the MADT. */
    boot_hwinfo.console = (struct hw_console_info){
        .type = HW_CONSOLE_NS16550,
        .regs = { .type = HW_RES_PIO, .start = X86_COM1_PORT, .size = X86_UART_REGISTER_COUNT },
        .clock_hz = X86_COM1_CLOCK_HZ,
        .reg_width = 1,
    };
    struct hw_device_info *uart = hwinfo_add_device(&boot_hwinfo, HW_DEV_UART, "COM1", "ns16550", false);

    if (!uart || !hwinfo_device_add_resource(uart, HW_RES_PIO, X86_COM1_PORT,
                                           X86_UART_REGISTER_COUNT, 0))
        panic("cannot record COM1 hardware information");
    return uart;
}

static void scan_pci(void)
{
    for (u32 i = 0; i < boot_hwinfo.nr_pci_hosts; i++) {
        const struct hw_pci_host *host = &boot_hwinfo.pci_hosts[i];

        pr_info("pci: scanning ECAM segment %u bus %u..%u at 0x%llx\n",
                host->segment, host->bus_start, host->bus_end, host->ecam_base);
        int err = pci_scan_ecam(host);
        if (err) {
            pr_warn("pci: enumeration incomplete for segment %u bus %u..%u (error %d)\n",
                    host->segment, host->bus_start, host->bus_end, err);
            if (err == -ENOSPC)
                break;
        }
    }
    if (boot_hwinfo.nr_pci_hosts)
        pci_dump();
}

static void print_range(const char *name, u64 start, u64 end)
{
    x86_serial_write("Minux: ");
    x86_serial_write(name);
    x86_serial_write(" [");
    serial_hex(start);
    x86_serial_write(", ");
    serial_hex(end);
    x86_serial_write(")\r\n");
}

static bool print_free_range(u64 start_pfn, u64 end_pfn, void *data)
{
    u64 *pages = data;

    *pages += end_pfn - start_pfn;
    print_range("memblock free", start_pfn * PAGE_SIZE, end_pfn * PAGE_SIZE);
    return true;
}

static void print_boot_memblock(const struct x86_boot_info *info)
{
    const struct memblock_type *memory = &boot_memblock.memory;
    const struct memblock_type *reserved = &boot_memblock.reserved;
    u64 free_pages = 0;

    x86_serial_write("Minux: UEFI descriptors=");
    serial_hex(info->memory_map_size / info->descriptor_size);
    x86_serial_write(" stride=");
    serial_hex(info->descriptor_size);
    x86_serial_write(" conventional pages=");
    serial_hex(memblock_memory_pages(&boot_memblock));
    x86_serial_write(" ACPI RSDP=");
    serial_hex(info->rsdp);
    x86_serial_write("\r\n");

    print_range("boot kernel", info->kernel.base, info->kernel.base + info->kernel.size);
    print_range("boot storage", info->bootstrap.base, info->bootstrap.base + info->bootstrap.size);
    print_range("boot memory map", info->memory_map.base, info->memory_map.base + info->memory_map.size);
    print_range("boot RSDP", info->rsdp, info->rsdp + X86_BOOT_RSDP_SIZE);

    for (unsigned int i = 0; i < memory->count; i++)
        print_range("memblock RAM", memory->regions[i].start, memory->regions[i].end);
    for (unsigned int i = 0; i < reserved->count; i++)
        print_range("memblock reserved", reserved->regions[i].start, reserved->regions[i].end);
    memblock_for_each_free_range(&boot_memblock, print_free_range, &free_pages);
    x86_serial_write("Minux: memblock free pages=");
    serial_hex(free_pages);
    x86_serial_write("\r\n");
}

struct block_device *platform_probe_boot_disk(void)
{
    /* The current x86 platform boots from the embedded initramfs. */
    return NULL;
}

void x86_platform_prepare_timer(void)
{
    if (acpi_error)
        panic("cannot initialize interrupts: %s", acpi_error);

    const char *timer_error = x86_timer_init(&acpi_platform);

    if (timer_error)
        panic("Minux: timer setup failed: %s", timer_error);
}

void platform_init_irqs(void)
{
    x86_platform_prepare_timer();
    igc_init_boot(acpi_platform.direct_dma);
    igc_net_register();
    x86_com1_enable_irqs(&acpi_platform);
    x86_timer_start();
}

static void check_boot_error(const char *error)
{
    if (error) {
        x86_serial_write("Minux: ");
        x86_serial_write(error);
        x86_serial_write("\r\n");
        machine_halt();
    }
}

_Noreturn void x86_64_boot_kernel(const struct x86_boot_info *info, uintptr_t stack_top_pa)
{
    x86_serial_init();
    x86_serial_write("Minux v4.3 x86-64 kernel entered\r\n");
    x86_trap_init();
    x86_serial_write("Minux: GDT and IDT loaded\r\n");
    const char *error = valid_boot_info(info, stack_top_pa) ? init_boot_memblock(info) : "invalid UEFI handoff";
    uint64_t loader_cr3 = x86_read_cr3();

    if (!error)
        error = x86_paging_init(info);
    check_boot_error(error);
    x86_enter_high_half((uintptr_t)info, stack_top_pa, loader_cr3, X86_DIRECT_MAP_BASE);
}

_Noreturn void x86_64_boot_high(const struct x86_boot_info *info, uint64_t loader_cr3)
{
    /* Reload the descriptor tables while both aliases of the image still exist. */
    x86_trap_init();
    x86_paging_finish();
    check_boot_error(x86_syscall_init());
    x86_serial_write("Minux: x86-64 high-half paging enabled\r\n");

    x86_serial_write("Minux: kernel paging CR3=");
    serial_hex(x86_read_cr3());
    x86_serial_write(" loader CR3=");
    serial_hex(loader_cr3);
    x86_serial_write(" direct map=");
    serial_hex(X86_DIRECT_MAP_BASE);
    x86_serial_write("\r\n");

    print_boot_memblock(info);

    /* 初始化 buddy/slab */
    kernel_init_memory();
    check_boot_error(x86_ioremap_init(info));

    struct hw_device_info *uart = init_boot_hwinfo(info);

    acpi_error = x86_acpi_init(info, &acpi_platform, &boot_hwinfo);
    if (acpi_error)
        pr_warn("Minux: ACPI discovery failed: %s\n", acpi_error);
    else {
        boot_hwinfo.console.irq = (struct hw_resource){
            .type = HW_RES_IRQ, .start = acpi_platform.com1_gsi, .size = 1,
            .flags = acpi_platform.com1_irq_flags,
        };
        if (!hwinfo_device_add_resource(uart, HW_RES_IRQ, acpi_platform.com1_gsi,
                                       1, acpi_platform.com1_irq_flags))
            panic("cannot record COM1 interrupt");
        pr_info("Minux: ACPI APIC ID=%u LAPIC=0x%016llx HPET=0x%016llx HPET period=%u fs\n",
                acpi_platform.apic_id, (unsigned long long)acpi_platform.lapic_base,
                (unsigned long long)acpi_platform.hpet_base, acpi_platform.hpet_period_fs);
        scan_pci();
        igc_probe_boot();
    }
    start_kernel();
}
