#include <minux/buddy.h>
#include <minux/console.h>
#include <minux/elf.h>
#include <minux/fs.h>
#include <minux/irq.h>
#include <minux/memblock.h>
#include <minux/page.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/reboot.h>
#include <minux/slab.h>
#include <minux/task.h>
#include "acpi.h"
#include "boot.h"
#include "cpu.h"
#include "paging.h"
#include "timer.h"
#include "trap.h"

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
#define EFI_MEMORY_DESCRIPTOR_VERSION 1
#define EFI_MEMORY_RUNTIME (UINT64_C(1) << 63)

_Static_assert(PAGE_SIZE == X86_BOOT_PAGE_SIZE, "x86 boot page size");

static void serial_init(void)
{
    x86_outb(COM1 + UART_LINE_CONTROL, UART_8N1);
    x86_outb(COM1 + UART_INTERRUPT_ENABLE, 0);
    x86_outb(COM1 + UART_LINE_CONTROL, UART_DLAB);
    x86_outb(COM1 + UART_DATA, 1); /* 115200 baud with a standard UART clock. */
    x86_outb(COM1 + UART_INTERRUPT_ENABLE, 0);
    x86_outb(COM1 + UART_LINE_CONTROL, UART_8N1);
    x86_outb(COM1 + UART_FIFO_CONTROL, 0x07); /* Enable and clear the FIFOs. */
    x86_outb(COM1 + UART_MODEM_CONTROL, 0x03); /* DTR and RTS, no UART IRQ. */
}

static void serial_putc(char byte)
{
    while (!(x86_inb(COM1 + UART_LINE_STATUS) & UART_TX_EMPTY))
        __asm__ volatile("pause");
    x86_outb(COM1 + UART_DATA, (uint8_t)byte);
}

static void serial_write(const char *message)
{
    while (*message)
        serial_putc(*message++);
}

void early_console_write(const char *message, size_t size)
{
    while (size--) {
        if (*message == '\n')
            serial_putc('\r');
        serial_putc(*message++);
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

void machine_halt(void)
{
    for (;;)
        __asm__ volatile("cli; hlt");
}

void machine_power_off(void)
{
    /* Halt during early boot, before ACPI power-off is available. */
    machine_halt();
}

_Noreturn void x86_kernel_exception(const struct pt_regs *frame, uint64_t cr2)
{
    serial_write("Minux: x86 exception vector=");
    serial_hex(frame->vector);
    serial_write(" error=");
    serial_hex(frame->error_code);
    serial_write(" RIP=");
    serial_hex(frame->rip);
    if (frame->vector == X86_VECTOR_PAGE_FAULT) {
        serial_write(" CR2=");
        serial_hex(cr2);
    }
    serial_write("\r\n");
    machine_halt();
}

#ifdef CONFIG_X86_MEMORY_TEST
void x86_run_memory_tests(void);
#endif

#ifdef CONFIG_X86_TIMER_TEST
void x86_run_timer_tests(void);
#endif

#ifdef CONFIG_X86_SCHED_TEST
void x86_run_sched_tests(void);
#endif

#ifdef CONFIG_X86_USER_TEST
void x86_run_user_tests(void);
#endif

#ifdef CONFIG_X86_PAGE_FAULT_TEST
void x86_page_fault_probe(uint64_t address) __attribute__((visibility("hidden")));

static void run_page_fault_test(void)
{
    /* A canonical address above the kernel's RAM direct map. */
    const uint64_t address = X86_DIRECT_MAP_BASE + X86_DIRECT_MAP_SIZE + PAGE_SIZE;

    serial_write("Minux: page fault selftest expected RIP=");
    serial_hex((uintptr_t)x86_page_fault_probe);
    serial_write(" CR2=");
    serial_hex(address);
    serial_write("\r\n");
    x86_page_fault_probe(address);
    serial_write("Minux: page fault selftest failed: write returned\r\n");
}
#endif

static bool valid_boot_range(struct x86_boot_range range)
{
    return range.size && range.base <= UINT64_MAX - range.size &&
           range.base % PAGE_SIZE == 0 && range.size % PAGE_SIZE == 0;
}

static bool valid_boot_info(const struct x86_boot_info *info)
{
    return info && info->magic == X86_BOOT_MAGIC && info->version == X86_BOOT_VERSION &&
           info->size == sizeof(*info) && valid_boot_range(info->kernel) &&
           valid_boot_range(info->bootstrap) && valid_boot_range(info->memory_map) &&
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

    for (uint64_t offset = 0; offset < info->memory_map_size; offset += info->descriptor_size) {
        const struct x86_efi_memory_descriptor *entry = x86_efi_descriptor(info, offset);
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

static void print_range(const char *name, u64 start, u64 end)
{
    serial_write("Minux: ");
    serial_write(name);
    serial_write(" [");
    serial_hex(start);
    serial_write(", ");
    serial_hex(end);
    serial_write(")\r\n");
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

    serial_write("Minux: UEFI descriptors=");
    serial_hex(info->memory_map_size / info->descriptor_size);
    serial_write(" stride=");
    serial_hex(info->descriptor_size);
    serial_write(" conventional pages=");
    serial_hex(memblock_memory_pages(&boot_memblock));
    serial_write(" ACPI RSDP=");
    serial_hex(info->rsdp);
    serial_write("\r\n");

    print_range("boot kernel", info->kernel.base, info->kernel.base + info->kernel.size);
    print_range("boot storage", info->bootstrap.base, info->bootstrap.base + info->bootstrap.size);
    print_range("boot memory map", info->memory_map.base, info->memory_map.base + info->memory_map.size);
    print_range("boot RSDP", info->rsdp, info->rsdp + X86_BOOT_RSDP_SIZE);

    for (unsigned int i = 0; i < memory->count; i++)
        print_range("memblock RAM", memory->regions[i].start, memory->regions[i].end);
    for (unsigned int i = 0; i < reserved->count; i++)
        print_range("memblock reserved", reserved->regions[i].start, reserved->regions[i].end);
    memblock_for_each_free_range(&boot_memblock, print_free_range, &free_pages);
    serial_write("Minux: memblock free pages=");
    serial_hex(free_pages);
    serial_write("\r\n");
}

_Noreturn void x86_64_kernel_main(const struct x86_boot_info *info)
{
    serial_init();
    serial_write("Minux v4.3 x86-64 kernel entered\r\n");
    x86_trap_init();
    serial_write("Minux: GDT and IDT loaded\r\n");
    const char *error = valid_boot_info(info) ? init_boot_memblock(info) : "invalid UEFI handoff";
    uint64_t loader_cr3 = x86_read_cr3();

    if (!error)
        error = x86_paging_init(info);
    if (!error)
        error = x86_syscall_init();
    if (error) {
        serial_write("Minux: ");
        serial_write(error);
        serial_write("\r\n");
        machine_halt();
    }

    serial_write("Minux: kernel paging CR3=");
    serial_hex(x86_read_cr3());
    serial_write(" loader CR3=");
    serial_hex(loader_cr3);
    serial_write(" direct map=");
    serial_hex(X86_DIRECT_MAP_BASE);
    serial_write("\r\n");

    struct x86_acpi_platform platform;

    const char *acpi_error = x86_acpi_init(info, &platform);
    if (acpi_error)
        pr_warn("Minux: ACPI discovery failed: %s\n", acpi_error);
    else
        pr_info("Minux: ACPI APIC ID=%u LAPIC=0x%016llx HPET=0x%016llx HPET period=%u fs\n",
                platform.apic_id, (unsigned long long)platform.lapic_base,
                (unsigned long long)platform.hpet_base, platform.hpet_period_fs);
    print_boot_memblock(info);

    if (!buddy_init(&boot_memblock))
        panic("cannot initialize buddy allocator");
    slab_init();
    pr_info("Minux: buddy managed=%llu free=%llu slab ready\n",
            buddy_managed_pages(), buddy_free_pages());

#ifdef CONFIG_X86_MEMORY_TEST
    x86_run_memory_tests();
#elif defined(CONFIG_X86_PAGE_FAULT_TEST)
    run_page_fault_test();
#else
    if (!acpi_error) {
        const char *timer_error = x86_timer_init(&platform);

        if (timer_error) {
            pr_warn("Minux: timer setup failed: %s\n", timer_error);
        } else {
            task_init();
#ifdef CONFIG_X86_SCHED_TEST
            x86_run_sched_tests();
#else
            x86_timer_start();
            arch_local_irq_enable();
#ifdef CONFIG_X86_TIMER_TEST
            x86_run_timer_tests();
#elif defined(CONFIG_X86_USER_TEST)
            x86_run_user_tests();
#else
            int root_err = rootfs_init(NULL);

            if (root_err)
                panic("cannot initialize root filesystem: %d", root_err);
            unsigned long init_flags = arch_local_irq_save();
            int init_err = start_init_process();

            if (init_err)
                panic("cannot start /init: %d", init_err);
            task_idle_once();
            arch_local_irq_restore(init_flags);
            pr_info("Minux: x86 scheduler entering idle\n");
            for (;;)
                task_idle_once();
#endif
#endif
        }
    }
#endif
    machine_halt();
}
