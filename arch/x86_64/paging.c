#include <minux/buddy.h>
#include <minux/bug.h>
#include <minux/memblock.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/string.h>
#include "boot.h"
#include "cpu.h"
#include "paging.h"

#define PT_ENTRIES 512
#define PT_INDEX_BITS 9
#define BOOT_TABLE_COUNT 512U

#define PTE_PRESENT UINT64_C(1)
#define PTE_WRITABLE (UINT64_C(1) << 1)
#define PTE_USER (UINT64_C(1) << 2)
#define PTE_PWT (UINT64_C(1) << 3)
#define PTE_PCD (UINT64_C(1) << 4)
#define PTE_ACCESSED (UINT64_C(1) << 5)
#define PTE_DIRTY (UINT64_C(1) << 6)
#define PTE_LARGE (UINT64_C(1) << 7)
#define PTE_PAT_4K (UINT64_C(1) << 7)
#define PTE_COW (UINT64_C(1) << 9) /* Available to software. */
#define PTE_PAT_LARGE (UINT64_C(1) << 12)
#define PTE_NX (UINT64_C(1) << 63)
#define PTE_ADDRESS_MASK UINT64_C(0x000ffffffffff000)

#define CPUID_EXT_MAX 0x80000000U
#define CPUID_EXT_FEATURES 0x80000001U
#define CPUID_ADDRESS_WIDTH 0x80000008U
#define CPUID_NX (1U << 20)
#define CPUID_PAT (1U << 16)
#define MSR_PAT 0x277U
#define PAT_UC 0U
#define MSR_EFER 0xc0000080U
#define EFER_NXE (UINT64_C(1) << 11)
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

struct arch_pgd {
    struct x86_page_table root;
};

_Static_assert(sizeof(struct x86_page_table) == PAGE_SIZE, "x86 page table size");

/* The loader maps the whole ELF image writable, including this part of its BSS. */
_Alignas(PAGE_SIZE) static struct x86_page_table boot_tables[BOOT_TABLE_COUNT];

struct boot_paging {
    uint64_t root_pa;
    uint64_t physical_limit;
    unsigned int tables_used;
    bool ram_mapped;
};

static struct boot_paging kernel_paging;

static unsigned int table_index(uintptr_t va, unsigned int shift)
{
    return (va >> shift) & (PT_ENTRIES - 1);
}

static void write_cr3(uint64_t root)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(root) : "memory");
}

static struct x86_page_table *allocate_table(struct boot_paging *paging)
{
    if (paging->tables_used == BOOT_TABLE_COUNT)
        return NULL;
    struct x86_page_table *table = &boot_tables[paging->tables_used++];

    memset(table, 0, sizeof(*table));
    return table;
}

static bool map_boot_leaf(struct boot_paging *paging, uint64_t va, uint64_t pa,
                          unsigned int shift, uint64_t flags)
{
    struct x86_page_table *table = (void *)(uintptr_t)paging->root_pa;

    for (unsigned int level = X86_PML4_SHIFT; level > shift; level -= PT_INDEX_BITS) {
        uint64_t *entry = &table->entries[table_index(va, level)];

        if (*entry & PTE_LARGE)
            return false;
        if (!(*entry & PTE_PRESENT)) {
            table = allocate_table(paging);
            if (!table)
                return false;
            *entry = (uintptr_t)table | PTE_PRESENT | PTE_WRITABLE;
        } else {
            table = (void *)(uintptr_t)(*entry & PTE_ADDRESS_MASK);
        }
    }

    uint64_t *entry = &table->entries[table_index(va, shift)];
    uint64_t value = pa | flags | PTE_PRESENT;

    if (shift == X86_LARGE_PAGE_SHIFT)
        value |= PTE_LARGE;
    if (*entry)
        return (*entry & ~(PTE_ACCESSED | PTE_DIRTY)) == value;
    *entry = value;
    return true;
}

static uint64_t pat_flags(unsigned int index, unsigned int shift)
{
    uint64_t flags = 0;

    if (index & 1)
        flags |= PTE_PWT;
    if (index & 2)
        flags |= PTE_PCD;
    if (index & 4)
        flags |= shift == X86_LARGE_PAGE_SHIFT ? PTE_PAT_LARGE : PTE_PAT_4K;
    return flags;
}

static unsigned int leaf_shift(uintptr_t va, uint64_t pa, size_t size)
{
    return size >= X86_LARGE_PAGE_SIZE && !((va | pa) % X86_LARGE_PAGE_SIZE)
           ? X86_LARGE_PAGE_SHIFT : PAGE_SHIFT;
}

static bool map_boot_range(struct boot_paging *paging, uint64_t va, uint64_t pa,
                           uint64_t size, uint64_t flags)
{
    if ((va | pa | size) % PAGE_SIZE || pa >= paging->physical_limit ||
        size > paging->physical_limit - pa)
        return false;
    while (size) {
        unsigned int shift = leaf_shift(va, pa, size);
        uint64_t step = UINT64_C(1) << shift;

        if (!map_boot_leaf(paging, va, pa, shift, flags))
            return false;
        va += step;
        pa += step;
        size -= step;
    }
    return true;
}

static bool map_direct_range(struct boot_paging *paging, uint64_t pa, uint64_t size, uint64_t flags)
{
    return pa < X86_DIRECT_MAP_SIZE && size <= X86_DIRECT_MAP_SIZE - pa &&
           map_boot_range(paging, X86_DIRECT_MAP_BASE + pa, pa, size, flags);
}

static bool map_boot_aliases(struct boot_paging *paging, uint64_t pa, uint64_t size, uint64_t flags)
{
    /* The identity alias is temporary. Both aliases use the same permissions. */
    return map_direct_range(paging, pa, size, flags) && map_boot_range(paging, pa, pa, size, flags);
}

static bool map_ram(u64 start_pfn, u64 end_pfn, void *data)
{
    struct boot_paging *paging = data;
    uint64_t start = start_pfn * PAGE_SIZE;
    uint64_t end = end_pfn * PAGE_SIZE;

    paging->ram_mapped = map_direct_range(paging, start, end - start, PTE_WRITABLE | PTE_NX);
    return paging->ram_mapped;
}

static void activate_tables(uint64_t root)
{
    uint64_t efer = x86_read_msr(MSR_EFER) | EFER_NXE;
    uint64_t cr0;

    __asm__ volatile("wrmsr" : : "a"((uint32_t)efer), "d"((uint32_t)(efer >> 32)), "c"(MSR_EFER) : "memory");
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0 | CR0_WP) : "memory");
    write_cr3(root);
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
    max_leaf = x86_cpuid(CPUID_EXT_MAX, &edx);
    if (max_leaf < CPUID_EXT_FEATURES)
        return "CPU does not support execute-disable paging";
    x86_cpuid(CPUID_EXT_FEATURES, &edx);
    if (!(edx & CPUID_NX))
        return "CPU does not support execute-disable paging";
    if (max_leaf >= CPUID_ADDRESS_WIDTH)
        physical_bits = x86_cpuid(CPUID_ADDRESS_WIDTH, &edx) & 0xff;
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
    struct x86_page_table *root = allocate_table(&paging);

    if (!root)
        return "cannot allocate kernel root page table";
    paging.root_pa = (uintptr_t)root;
    if (!map_boot_aliases(&paging, start, rodata - start, 0) ||
        !map_boot_aliases(&paging, rodata, data - rodata, PTE_NX) ||
        !map_boot_aliases(&paging, data, end - data, PTE_WRITABLE | PTE_NX))
        return "cannot map kernel segments";

    /* The loader stack, boot info and EFI map remain in use across the jump. */
    if (!map_boot_aliases(&paging, info->bootstrap.base, info->bootstrap.size, PTE_WRITABLE | PTE_NX) ||
        !map_boot_aliases(&paging, info->memory_map.base, info->memory_map.size, PTE_NX))
        return "cannot map early boot data";

    //把空闲 RAM 映射到直接映射区
    memblock_for_each_free_range(&boot_memblock, map_ram, &paging);
    if (!paging.ram_mapped)
        return "RAM layout does not fit the boot page tables";

    /* Continue briefly on the identity aliases until the trampoline runs. */
    kernel_paging = paging;
    activate_tables(paging.root_pa);
    return NULL;
}

void x86_paging_finish(void)
{
    struct x86_page_table *root = arch_phys_to_virt(kernel_paging.root_pa);

    /* The boot processor is now executing entirely on the high aliases. */
    memset(root->entries, 0, sizeof(root->entries) / 2);
    write_cr3(kernel_paging.root_pa);
}

static bool user_address(uintptr_t va)
{
    return va >= X86_USER_BASE && va < X86_USER_LIMIT;
}

uintptr_t arch_user_base(void)
{
    return X86_USER_BASE;
}

uintptr_t arch_user_limit(void)
{
    return X86_USER_LIMIT;
}

struct arch_pgd *arch_pgd_alloc(void)
{
    const unsigned int half = PT_ENTRIES / 2;
    struct page *page = alloc_pages(0);

    if (!page)
        return NULL;
    struct arch_pgd *pgd = memset(page_address(page), 0, PAGE_SIZE);
    const struct x86_page_table *root = arch_phys_to_virt(kernel_paging.root_pa);

    /* Share only the supervisor mappings in the high half. */
    memcpy(pgd->root.entries + half, root->entries + half, half * sizeof(uint64_t));
    return pgd;
}

static uint64_t pgd_phys(const struct arch_pgd *pgd)
{
    u64 phys;

    BUG_ON(!arch_virt_to_phys(pgd, &phys));
    return phys;
}

static bool pgd_active(const struct arch_pgd *pgd)
{
    return (x86_read_cr3() & PTE_ADDRESS_MASK) == pgd_phys(pgd);
}

void arch_pgd_activate(struct arch_pgd *pgd)
{
    /* Every root uses PCID zero and a flushing CR3 write. */
    write_cr3(pgd ? pgd_phys(pgd) : kernel_paging.root_pa);
}

static void invalidate_page(uintptr_t va)
{
    __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
}

/* Install a leaf atomically, building missing descendants before publishing them. */
static bool map_runtime_leaf(struct x86_page_table *table, uintptr_t va, unsigned int shift,
                             unsigned int leaf_shift, uint64_t leaf)
{
    uint64_t *entry = &table->entries[table_index(va, shift)];
    uint64_t pte = *entry;
    uint64_t user = leaf & PTE_USER;

    if (shift == leaf_shift) {
        if (pte & PTE_PRESENT)
            return false;
        *entry = leaf;
        return true;
    }
    if (pte & PTE_PRESENT) {
        if ((pte & (PTE_USER | PTE_LARGE)) != user)
            return false;
        return map_runtime_leaf(arch_phys_to_virt(pte & PTE_ADDRESS_MASK), va,
                                shift - PT_INDEX_BITS, leaf_shift, leaf);
    }

    struct page *page = alloc_pages(0);
    if (!page)
        return false;
    struct x86_page_table *child = memset(page_address(page), 0, PAGE_SIZE);

    if (!map_runtime_leaf(child, va, shift - PT_INDEX_BITS, leaf_shift, leaf)) {
        put_page(page);
        return false;
    }
    *entry = page_to_phys(page) | PTE_PRESENT | PTE_WRITABLE | user;
    return true;
}

bool arch_pgd_map(struct arch_pgd *pgd, uintptr_t va, struct page *page,
                  unsigned int vm_flags)
{
    /* Present x86 user pages are readable. */
    if (!pgd || !page || !user_address(va) || va % PAGE_SIZE ||
        !(vm_flags & VM_READ) || (vm_flags & ~VM_ACCESS_MASK))
        return false;

    uint64_t leaf = page_to_phys(page) | PTE_PRESENT | PTE_USER;

    if (vm_flags & VM_WRITE)
        leaf |= PTE_WRITABLE;
    if (!(vm_flags & VM_EXEC))
        leaf |= PTE_NX;
    if (!map_runtime_leaf(&pgd->root, va, X86_PML4_SHIFT, PAGE_SHIFT, leaf))
        return false;
    if (pgd_active(pgd))
        invalidate_page(va);
    return true;
}

static const uint64_t *find_user_leaf(const struct arch_pgd *pgd, uintptr_t va,
                                      unsigned int *access)
{
    if (!pgd || !user_address(va))
        return NULL;

    const struct x86_page_table *table = &pgd->root;
    unsigned int permissions = VM_ACCESS_MASK;

    for (unsigned int shift = X86_PML4_SHIFT;; shift -= PT_INDEX_BITS) {
        const uint64_t *slot = &table->entries[table_index(va, shift)];
        uint64_t entry = *slot;

        if ((entry & (PTE_PRESENT | PTE_USER)) != (PTE_PRESENT | PTE_USER))
            return NULL;
        if (!(entry & PTE_WRITABLE))
            permissions &= ~VM_WRITE;
        if (entry & PTE_NX)
            permissions &= ~VM_EXEC;
        if (shift == PAGE_SHIFT) {
            if (access)
                *access = permissions | ((entry & PTE_COW) ? PGD_COW : 0);
            return slot;
        }
        if (entry & PTE_LARGE)
            return NULL;
        table = arch_phys_to_virt(entry & PTE_ADDRESS_MASK);
    }
}

struct page *arch_pgd_user_page(const struct arch_pgd *pgd, uintptr_t va,
                               unsigned int *access)
{
    const uint64_t *entry = find_user_leaf(pgd, va, access);

    return entry ? virt_to_page(arch_phys_to_virt(*entry & PTE_ADDRESS_MASK)) : NULL;
}

static uint64_t write_protect(uint64_t entry)
{
    return (entry & PTE_WRITABLE) ? (entry & ~PTE_WRITABLE) | PTE_COW : entry;
}

static bool clone_user_entry(uint64_t *dst, uint64_t entry, unsigned int shift)
{
    if (!(entry & PTE_PRESENT))
        return true;
    BUG_ON(!(entry & PTE_USER));
    void *mapped = arch_phys_to_virt(entry & PTE_ADDRESS_MASK);

    if (shift == PAGE_SHIFT) {
        if (!get_page(virt_to_page(mapped)))
            return false;
        *dst = write_protect(entry);
        return true;
    }
    BUG_ON(entry & PTE_LARGE);
    struct page *page = alloc_pages(0);

    if (!page)
        return false;
    struct x86_page_table *child = memset(page_address(page), 0, PAGE_SIZE);
    const struct x86_page_table *source = mapped;

    /* Attach the child table before copying so a failed fork can free it. */
    *dst = page_to_phys(page) | PTE_PRESENT | PTE_WRITABLE | PTE_USER;
    for (unsigned int i = 0; i < PT_ENTRIES; i++) {
        if (!clone_user_entry(&child->entries[i], source->entries[i], shift - PT_INDEX_BITS))
            return false;
    }
    return true;
}

static void protect_user_entry(uint64_t *slot, unsigned int shift)
{
    uint64_t entry = *slot;

    if (!(entry & PTE_PRESENT))
        return;
    if (shift == PAGE_SHIFT) {
        *slot = write_protect(entry);
        return;
    }
    struct x86_page_table *child = arch_phys_to_virt(entry & PTE_ADDRESS_MASK);

    for (unsigned int i = 0; i < PT_ENTRIES; i++)
        protect_user_entry(&child->entries[i], shift - PT_INDEX_BITS);
}

bool arch_pgd_fork(struct arch_pgd *dst, struct arch_pgd *src)
{
    const unsigned int half = PT_ENTRIES / 2;

    for (unsigned int i = 0; i < half; i++) {
        BUG_ON(dst->root.entries[i]);
        if (!clone_user_entry(&dst->root.entries[i], src->root.entries[i], X86_PML4_SHIFT))
            return false;
    }
    /* Commit the parent's write protection after the entire user half is cloned. */
    for (unsigned int i = 0; i < half; i++)
        protect_user_entry(&src->root.entries[i], X86_PML4_SHIFT);
    if (pgd_active(src))
        write_cr3(pgd_phys(src));
    return true;
}

void arch_pgd_resolve_cow(struct arch_pgd *pgd, uintptr_t va, struct page *page)
{
    uint64_t *entry = (uint64_t *)find_user_leaf(pgd, va, NULL);

    BUG_ON(!entry || !(*entry & PTE_COW));
    *entry = page_to_phys(page) | (*entry & ~(PTE_ADDRESS_MASK | PTE_COW)) | PTE_WRITABLE;
    if (pgd_active(pgd))
        invalidate_page(va);
}

static bool table_empty(const struct x86_page_table *table)
{
    for (unsigned int i = 0; i < PT_ENTRIES; i++) {
        if (table->entries[i] & PTE_PRESENT)
            return false;
    }
    return true;
}

static void unmap_runtime_range(struct x86_page_table *table, unsigned int shift,
                                uintptr_t start, uintptr_t end, bool active, bool user)
{
    const uintptr_t span = UINT64_C(1) << shift;
    uintptr_t next;

    for (uintptr_t va = start; va < end; va = next) {
        uint64_t *entry = &table->entries[table_index(va, shift)];
        uint64_t pte = *entry;

        next = (va & ~(span - 1)) + span;
        if (next > end)
            next = end;
        if (!(pte & PTE_PRESENT))
            continue;

        BUG_ON(!!(pte & PTE_USER) != user);
        bool child = shift > PAGE_SHIFT && !(pte & PTE_LARGE);

        if (child) {
            struct x86_page_table *sub = arch_phys_to_virt(pte & PTE_ADDRESS_MASK);
            unmap_runtime_range(sub, shift - PT_INDEX_BITS, va, next, active, user);
            if (!table_empty(sub))
                continue;
        } else {
            /* The range owns the whole leaf. Only I/O mappings can use large pages. */
            BUG_ON(va % span || next - va != span || (user && shift != PAGE_SHIFT));
        }
        *entry = 0;
        /* Invalidate translations and paging-structure caches before releasing the frame. */
        if (active)
            invalidate_page(va);
        if (child || user)
            put_page(virt_to_page(arch_phys_to_virt(pte & PTE_ADDRESS_MASK)));
    }
}

void arch_pgd_unmap_range(struct arch_pgd *pgd, uintptr_t start, uintptr_t end)
{
    /* Page zero is reserved, even when munmap starts at address zero. */
    if (start < X86_USER_BASE)
        start = X86_USER_BASE;
    if (start >= end)
        return;
    BUG_ON(!pgd || end > X86_USER_LIMIT || (start | end) % PAGE_SIZE);
    unmap_runtime_range(&pgd->root, X86_PML4_SHIFT, start, end, pgd_active(pgd), true);
}

void arch_pgd_free(struct arch_pgd *pgd)
{
    BUG_ON(pgd_active(pgd));
    unmap_runtime_range(&pgd->root, X86_PML4_SHIFT, X86_USER_BASE, X86_USER_LIMIT, false, true);
    put_page(virt_to_page(pgd));
}

/* All roots share this PDPT. Its entry and the page itself outlive every mapping. */
static struct x86_page_table *io_pdpt;
static unsigned int uc_index;

const char *x86_init_io_paging(void)
{
    uint32_t features;
    x86_cpuid(1, &features);
    if (!(features & CPUID_PAT))
        return "CPU does not support PAT";
    uint64_t pat = x86_read_msr(MSR_PAT);
    for (uc_index = 0; uc_index < 8; uc_index++) {
        if ((uint8_t)(pat >> (uc_index * 8)) == PAT_UC)
            break;
    }
    if (uc_index == 8)
        return "active PAT has no UC entry";

    struct x86_page_table *root = arch_phys_to_virt(kernel_paging.root_pa);
    uint64_t *entry = &root->entries[table_index(X86_IOMAP_BASE, X86_PML4_SHIFT)];

    BUG_ON(*entry);
    struct page *page = alloc_pages(0);
    if (!page)
        return "cannot allocate I/O window page table";
    io_pdpt = memset(page_address(page), 0, PAGE_SIZE);
    *entry = page_to_phys(page) | PTE_PRESENT | PTE_WRITABLE | PTE_NX;
    ioremap_init(X86_IOMAP_BASE, X86_IOMAP_SIZE, X86_LARGE_PAGE_SIZE, kernel_paging.physical_limit);
    return NULL;
}

void arch_iounmap_pages(uintptr_t va, size_t size)
{
    unmap_runtime_range(io_pdpt, X86_PML4_SHIFT - PT_INDEX_BITS, va, va + size, true, false);
}

bool arch_ioremap_pages(uintptr_t va, u64 pa, size_t size, enum ioremap_type type)
{
    uintptr_t start = va;
    bool writable = type == IOREMAP_MMIO;
    unsigned int pat = writable ? uc_index : 0;

    while (size) {
        unsigned int shift = leaf_shift(va, pa, size);
        size_t step = 1UL << shift;
        uint64_t leaf = pa | PTE_PRESENT | PTE_NX | pat_flags(pat, shift);

        if (shift == X86_LARGE_PAGE_SHIFT)
            leaf |= PTE_LARGE;
        if (writable)
            leaf |= PTE_WRITABLE;
        if (!map_runtime_leaf(io_pdpt, va, X86_PML4_SHIFT - PT_INDEX_BITS, shift, leaf)) {
            arch_iounmap_pages(start, va - start);
            return false;
        }
        va += step;
        pa += step;
        size -= step;
    }
    return true;
}
