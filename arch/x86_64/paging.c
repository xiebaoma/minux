#include <minux/memblock.h>
#include <minux/page.h>
#include <minux/string.h>
#include "boot.h"
#include "paging.h"

#define PT_ENTRIES 512
#define PML4_SHIFT 39
#define LARGE_PAGE_SHIFT 21
#define LARGE_PAGE_SIZE (UINT64_C(1) << LARGE_PAGE_SHIFT)
#define LOW_HALF_SIZE (UINT64_C(1) << 47)
#define BOOT_TABLE_COUNT 512

#define PTE_PRESENT UINT64_C(1)
#define PTE_WRITABLE (UINT64_C(1) << 1)
#define PTE_LARGE (UINT64_C(1) << 7)
#define PTE_NX (UINT64_C(1) << 63)
#define PTE_ADDRESS_MASK UINT64_C(0x000ffffffffff000)

#define CPUID_EXT_MAX 0x80000000U
#define CPUID_EXT_FEATURES 0x80000001U
#define CPUID_ADDRESS_WIDTH 0x80000008U
#define CPUID_NX (1U << 20)
#define MSR_EFER 0xc0000080U
#define EFER_NXE (1U << 11)
#define CR0_WP (UINT64_C(1) << 16)
#define CR4_LA57 (UINT64_C(1) << 12)

extern char _kernel_start[], _kernel_rodata[], _kernel_data[], _kernel_end[];

void *arch_phys_to_virt(u64 phys)
{
    if (phys >= X86_DIRECT_MAP_SIZE)
        return NULL;
    return (void *)(uintptr_t)(X86_DIRECT_MAP_BASE + phys);
}

bool arch_virt_to_phys(const void *addr, u64 *phys)
{
    u64 offset = (uintptr_t)addr - X86_DIRECT_MAP_BASE;

    if (offset >= X86_DIRECT_MAP_SIZE)
        return false;
    *phys = offset;
    return true;
}

struct x86_page_table {
    uint64_t entries[PT_ENTRIES];
};

_Static_assert(sizeof(struct x86_page_table) == PAGE_SIZE, "x86 page table size");

/* The loader maps the whole ELF image writable, including this part of its BSS. */
_Alignas(PAGE_SIZE) static struct x86_page_table boot_tables[BOOT_TABLE_COUNT];

struct boot_paging {
    struct x86_page_table *root;
    unsigned int tables_used;
    uint64_t physical_limit;
    bool ram_mapped;
};

static uint32_t cpuid(uint32_t leaf, uint32_t *edx)
{
    uint32_t eax, ebx, ecx;

    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(*edx)
                     : "a"(leaf), "c"(0));
    return eax;
}

static struct x86_page_table *allocate_table(struct boot_paging *paging)
{
    if (paging->tables_used == BOOT_TABLE_COUNT)
        return NULL;
    struct x86_page_table *table = &boot_tables[paging->tables_used++];

    memset(table, 0, sizeof(*table));
    return table;
}

static bool map_leaf(struct boot_paging *paging, uint64_t va, uint64_t pa,
                     unsigned int shift, uint64_t flags)
{
    struct x86_page_table *table = paging->root;

    for (unsigned int level = PML4_SHIFT; level > shift; level -= 9) {
        uint64_t *entry = &table->entries[(va >> level) & (PT_ENTRIES - 1)];

        if (*entry & PTE_LARGE)
            return false;
        if (!(*entry & PTE_PRESENT)) {
            table = allocate_table(paging);
            if (!table)
                return false;
            *entry = (uintptr_t)table | PTE_PRESENT | PTE_WRITABLE;
        } else {
            /* New tables still have identity addresses while they are built. */
            table = (void *)(uintptr_t)(*entry & PTE_ADDRESS_MASK);
        }
    }

    uint64_t *entry = &table->entries[(va >> shift) & (PT_ENTRIES - 1)];
    uint64_t value = pa | flags | PTE_PRESENT;

    if (shift == LARGE_PAGE_SHIFT)
        value |= PTE_LARGE;
    if (*entry && *entry != value)
        return false;
    *entry = value;
    return true;
}

static bool map_range(struct boot_paging *paging, uint64_t va, uint64_t pa,
                      uint64_t size, uint64_t flags)
{
    if ((va | pa | size) % PAGE_SIZE || pa >= paging->physical_limit ||
        size > paging->physical_limit - pa)
        return false;

    while (size) {
        /* Use large leaves only where both addresses and the range allow it. */
        unsigned int shift = size >= LARGE_PAGE_SIZE && !((va | pa) % LARGE_PAGE_SIZE)
                             ? LARGE_PAGE_SHIFT : PAGE_SHIFT;
        uint64_t step = UINT64_C(1) << shift;

        if (!map_leaf(paging, va, pa, shift, flags))
            return false;
        va += step;
        pa += step;
        size -= step;
    }
    return true;
}

static bool map_identity(struct boot_paging *paging, struct x86_boot_range range, uint64_t flags)
{
    return range.base < LOW_HALF_SIZE && range.size <= LOW_HALF_SIZE - range.base &&
           map_range(paging, range.base, range.base, range.size, flags);
}

static bool map_kernel_segment(struct boot_paging *paging, uint64_t start, uint64_t end,
                               uint64_t flags)
{
    /* Keep the high alias non-executable and give it the same write protection. */
    return map_range(paging, start, start, end - start, flags) &&
           map_range(paging, X86_DIRECT_MAP_BASE + start, start, end - start, flags | PTE_NX);
}

static bool map_ram(u64 start_pfn, u64 end_pfn, void *data)
{
    struct boot_paging *paging = data;
    uint64_t start = start_pfn * PAGE_SIZE;
    uint64_t end = end_pfn * PAGE_SIZE;

    paging->ram_mapped = end <= X86_DIRECT_MAP_SIZE &&
                         map_range(paging, X86_DIRECT_MAP_BASE + start, start, end - start,
                                   PTE_WRITABLE | PTE_NX);
    return paging->ram_mapped;
}

static void activate_tables(uint64_t root)
{
    uint32_t efer_low, efer_high;
    uint64_t cr0;

    __asm__ volatile("rdmsr" : "=a"(efer_low), "=d"(efer_high) : "c"(MSR_EFER));
    __asm__ volatile("wrmsr" : : "a"(efer_low | EFER_NXE), "d"(efer_high), "c"(MSR_EFER) : "memory");
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0 | CR0_WP) : "memory");
    __asm__ volatile("mov %0, %%cr3" : : "r"(root) : "memory");
}

const char *x86_paging_init(const struct x86_boot_info *info)
{
    uint64_t cr4;
    uint32_t edx, max_leaf, physical_bits = 36;
    uint64_t start = (uintptr_t)_kernel_start;
    uint64_t rodata = (uintptr_t)_kernel_rodata;
    uint64_t data = (uintptr_t)_kernel_data;
    uint64_t end = (uintptr_t)_kernel_end;

    //检查校验
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & CR4_LA57)
        return "firmware handoff is using five-level paging";
    max_leaf = cpuid(CPUID_EXT_MAX, &edx);
    if (max_leaf < CPUID_EXT_FEATURES)
        return "CPU does not support execute-disable paging";
    cpuid(CPUID_EXT_FEATURES, &edx);
    if (!(edx & CPUID_NX))
        return "CPU does not support execute-disable paging";
    if (max_leaf >= CPUID_ADDRESS_WIDTH)
        physical_bits = cpuid(CPUID_ADDRESS_WIDTH, &edx) & 0xff;
    if (physical_bits < 32 || physical_bits > 52)
        return "invalid CPU physical address width";

    if (start != info->kernel.base || end != start + info->kernel.size ||
        !(start < rodata && rodata < data && data < end) || end > X86_DIRECT_MAP_SIZE)
        return "invalid kernel segment layout";

    //分配根页表
    struct boot_paging paging = {
        .physical_limit = UINT64_C(1) << physical_bits,
        .ram_mapped = true,
    };
    paging.root = allocate_table(&paging);
    if (!map_kernel_segment(&paging, start, rodata, 0) ||
        !map_kernel_segment(&paging, rodata, data, PTE_NX) ||
        !map_kernel_segment(&paging, data, end, PTE_WRITABLE | PTE_NX))
        return "cannot map kernel segments";

    struct x86_boot_range rsdp = {
        .base = info->rsdp & ~(PAGE_SIZE - 1),
        .size = pfn_up(info->rsdp % PAGE_SIZE + X86_BOOT_RSDP_SIZE) * PAGE_SIZE,
    };

    //恒等映射早期启动数据
    if (!map_identity(&paging, info->bootstrap, PTE_WRITABLE | PTE_NX) ||
        !map_identity(&paging, info->memory_map, PTE_NX) ||
        !map_identity(&paging, rsdp, PTE_NX))
        return "cannot map early boot data";

    //把空闲 RAM 映射到直接映射区
    memblock_for_each_free_range(&boot_memblock, map_ram, &paging);
    if (!paging.ram_mapped)
        return "RAM layout does not fit the boot page tables";

    //激活新页表
    activate_tables((uintptr_t)paging.root);
    return NULL;
}
