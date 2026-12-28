#include <minux/buddy.h>
#include <minux/bug.h>
#include <minux/memblock.h>
#include <minux/mm.h>
#include <minux/mm_profile.h>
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
#define PDE_SHARED (UINT64_C(1) << 10) /* Read-only PDE pointing to a shared PT. */
#define PTE_PAT_LARGE (UINT64_C(1) << 12)
#define PTE_NX (UINT64_C(1) << 63)
#define PTE_ADDRESS_MASK UINT64_C(0x000ffffffffff000)

#define CPUID_EXT_MAX 0x80000000U
#define CPUID_EXT_FEATURES 0x80000001U
#define CPUID_ADDRESS_WIDTH 0x80000008U
#define CPUID_NX (1U << 20)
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

/*
 * Static early-boot page table pool in BSS. The buddy allocator is not ready
 * yet (it relies on the direct map built here), while the loader already maps
 * the entire kernel ELF image writable and reserves it in boot_memblock.
 */
_Alignas(PAGE_SIZE) static struct x86_page_table boot_tables[BOOT_TABLE_COUNT];

/*
 * Boot-time page-table construction state, saved into @kernel_paging once
 * active for runtime lookups.
 * @root_pa:        Physical address of the kernel PML4 root.
 * @physical_limit: Architectural physical address ceiling (1ULL << phys_bits).
 * @tables_used:    Bump counter into boot_tables[].
 * @ram_mapped:     Sticky status tracking whether all free RAM fit in the map.
 */
struct boot_paging {
    uint64_t root_pa;
    uint64_t physical_limit;
    unsigned int tables_used;
    bool ram_mapped;
};

static struct boot_paging kernel_paging;

/* Extract the 9-bit table index for @va at level @shift (39/30/21/12). */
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

/*
 * Install a single boot-time leaf (@va -> @pa) at granularity @shift
 * (PAGE_SHIFT for 4 KiB, X86_LARGE_PAGE_SHIFT for 2 MiB).
 *
 * Runs before jumping to the high half, so table pointers are accessed via
 * physical identity addresses and missing intermediate tables (up to 3 for
 * 4 KiB, 2 for 2 MiB) are carved out of boot_tables[]. Rejects large-page
 * splits and conflicting remaps; identical remaps (ignoring A/D) succeed.
 */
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

/*
 * Encode a 3-bit MSR_PAT entry index into PTE memory-type bits (PWT/PCD/PAT).
 * Bit 7 is PAT for 4 KiB PTEs, whereas 2 MiB PDEs use bit 7 for PTE_LARGE and
 * place PAT at bit 12.
 */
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

/*
 * Prefer 2 MiB large pages whenever size and both addresses are 2 MiB-aligned
 * to conserve static boot tables and reduce TLB pressure.
 */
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

/* Map physical range [@pa, @pa + @size) into the 64 TiB high-half direct map. */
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

/* memblock_for_each_free_range() callback: map free physical RAM RW and NX. */
static bool map_ram(u64 start_pfn, u64 end_pfn, void *data)
{
    struct boot_paging *paging = data;
    uint64_t start = start_pfn * PAGE_SIZE;
    uint64_t end = end_pfn * PAGE_SIZE;

    paging->ram_mapped = map_direct_range(paging, start, end - start, PTE_WRITABLE | PTE_NX);
    return paging->ram_mapped;
}

/*
 * Enable EFER.NXE before loading CR3 so PTE_NX (bit 63) is interpreted as
 * execute-disable rather than a reserved bit, and enable CR0.WP so ring 0
 * honors read-only mappings.
 */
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

    /* Verify 4-level paging, NX support, physical address width, and kernel layout. */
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

    /* Allocate the kernel PML4 root from the static boot table pool. */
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

    /* Map all free physical RAM into the high-half direct map. */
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

    /*
     * The boot processor is now executing entirely on the high aliases.
     * Clear the temporary low-half identity entries and reload the same CR3
     * to flush stale non-global TLB and paging-structure cache entries.
     */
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

/*
 * Allocate a new user root PML4 in kernel direct-map RAM (supervisor-only).
 * The user low half starts empty; the high half shallow-copies the kernel
 * PML4 entries so all roots share the kernel's lower-level page tables
 * (including pinned kernel subtrees such as the I/O PDPT).
 */
struct arch_pgd *arch_pgd_alloc(void)
{
    const unsigned int half = PT_ENTRIES / 2;
    struct page *page = alloc_pages(0);

    if (!page)
        return NULL;
    struct arch_pgd *pgd = memset(page_address(page), 0, PAGE_SIZE);
    MM_PROFILE_ADD(tables, 1);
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

/* Return true if @pgd is the root table currently loaded in CR3. */
static bool pgd_active(const struct arch_pgd *pgd)
{
    return (x86_read_cr3() & PTE_ADDRESS_MASK) == pgd_phys(pgd);
}

void arch_pgd_activate(struct arch_pgd *pgd)
{
    /*
     * Every root uses PCID zero and a flushing CR3 write.
     * Passing NULL switches back to the kernel-only root.
     */
    write_cr3(pgd ? pgd_phys(pgd) : kernel_paging.root_pa);
}

/* Invalidate the TLB entry for @va without flushing the entire CR3 context. */
static void invalidate_page(uintptr_t va)
{
    __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
}

/*
 * Recursively walk from @table at level @shift down to @leaf_shift and install
 * the pre-built @leaf PTE (pa | flags).
 *
 * Missing child tables are allocated via alloc_pages(0) and fully populated
 * before publishing the parent entry, so an OOM failure unwinds cleanly without
 * leaving empty intermediate tables behind. Existing present leaves are never
 * overwritten.
 */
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
        if ((pte & (PTE_USER | PTE_LARGE | PDE_SHARED)) != user)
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

/* Walk to a present user PDE or PTE, accumulating hardware permissions. */
static const uint64_t *find_user_entry(const struct arch_pgd *pgd, uintptr_t va,
                                       unsigned int level, unsigned int *access)
{
    if (!pgd || !user_address(va))
        return NULL;

    const struct x86_page_table *table = &pgd->root;
    unsigned int permissions = VM_ACCESS_MASK;
    bool shared = false;

    for (unsigned int shift = X86_PML4_SHIFT;; shift -= PT_INDEX_BITS) {
        const uint64_t *slot = &table->entries[table_index(va, shift)];
        uint64_t entry = *slot;

        if ((entry & (PTE_PRESENT | PTE_USER)) != (PTE_PRESENT | PTE_USER))
            return NULL;
        if (!(entry & PTE_WRITABLE))
            permissions &= ~VM_WRITE;
        if (entry & PTE_NX)
            permissions &= ~VM_EXEC;
        if (shift > PAGE_SHIFT && (entry & PTE_LARGE))
            return NULL;
        if (shift == level) {
            if (access) {
                if ((entry & PTE_COW) || (shared && (entry & PTE_WRITABLE)))
                    permissions |= PGD_COW;
                *access = permissions;
            }
            return slot;
        }
        if (entry & PDE_SHARED)
            shared = true;
        table = arch_phys_to_virt(entry & PTE_ADDRESS_MASK);
    }
}

static struct x86_page_table *entry_table(uint64_t entry)
{
    return arch_phys_to_virt(entry & PTE_ADDRESS_MASK);
}

static struct page *entry_page(uint64_t entry)
{
    return virt_to_page(entry_table(entry));
}

struct page *arch_pgd_user_page(const struct arch_pgd *pgd, uintptr_t va,
                               unsigned int *access)
{
    const uint64_t *entry = find_user_entry(pgd, va, PAGE_SHIFT, access);

    return entry ? entry_page(*entry) : NULL;
}

static uint64_t *user_pde(struct arch_pgd *pgd, uintptr_t va)
{
    return (uint64_t *)find_user_entry(pgd, va, X86_LARGE_PAGE_SHIFT, NULL);
}

struct pt_split {
    uint64_t *pde;
    struct page *copy;
};

/* Reserve before committing so a range operation can prepare both ends atomically. */
static bool prepare_split(struct pt_split *split, uint64_t *pde)
{
    if (!pde || !(*pde & PDE_SHARED))
        return true;
    split->pde = pde;
    if (page_ref_count(entry_page(*pde)) == 1)
        return true;
    split->copy = alloc_pages(0);
    return split->copy != NULL;
}

static void commit_split(struct arch_pgd *pgd, const struct pt_split *split)
{
    if (!split->pde)
        return;

    uint64_t entry = *split->pde;
    struct x86_page_table *old = entry_table(entry);
    struct x86_page_table *pt = split->copy ? page_address(split->copy) : old;

    /*
     * Every PT owns one reference to each of its present data frames.
     * Protect all writable leaves before lifting the PDE's write protection,
     * even when reusing the last shared PT in place.
     */
    for (unsigned int i = 0; i < PT_ENTRIES; i++) {
        uint64_t leaf = old->entries[i];

        if (split->copy && (leaf & PTE_PRESENT)) {
            BUG_ON(!(leaf & PTE_USER));
            BUG_ON(!get_page(entry_page(leaf)));
        }
        if (leaf & PTE_WRITABLE)
            leaf = (leaf & ~PTE_WRITABLE) | PTE_COW;
        pt->entries[i] = leaf;
    }
    if (split->copy)
        entry = (entry & ~PTE_ADDRESS_MASK) | page_to_phys(split->copy);
    *split->pde = (entry & ~PDE_SHARED) | PTE_WRITABLE;
    if (pgd_active(pgd))
        write_cr3(pgd_phys(pgd));
    if (split->copy)
        put_page(virt_to_page(old));
}

static uint64_t *private_leaf(struct arch_pgd *pgd, uint64_t *pde, uintptr_t va)
{
    struct pt_split split = {0};

    if (!prepare_split(&split, pde))
        return NULL;
    commit_split(pgd, &split);
    return &entry_table(*pde)->entries[table_index(va, PAGE_SHIFT)];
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
    uint64_t *pde = user_pde(pgd, va);
    if (pde) {
        if (entry_table(*pde)->entries[table_index(va, PAGE_SHIFT)] & PTE_PRESENT)
            return false;
        uint64_t *slot = private_leaf(pgd, pde, va);
        if (!slot)
            return false;
        *slot = leaf;
    } else if (!map_runtime_leaf(&pgd->root, va, X86_PML4_SHIFT, PAGE_SHIFT, leaf)) {
        return false;
    }
    if (pgd_active(pgd))
        invalidate_page(va);
    return true;
}

/* Release the data-frame references owned by the last reference to @pt. */
static void put_pt_frames(const struct x86_page_table *pt)
{
    for (unsigned int i = 0; i < PT_ENTRIES; i++) {
        uint64_t leaf = pt->entries[i];

        MM_PROFILE_ADD(leaf_slots, 1);
        if (!(leaf & PTE_PRESENT))
            continue;
        put_page(entry_page(leaf));
        MM_PROFILE_ADD(present_visits, 1);
        MM_PROFILE_ADD(refs, 1);
    }
}

static uint64_t shared_pde(uint64_t entry)
{
    return (entry & ~PTE_WRITABLE) | PDE_SHARED;
}

static bool clone_user_entry(uint64_t *dst, uint64_t entry, unsigned int shift)
{
    if (!(entry & PTE_PRESENT))
        return true;
    BUG_ON(!(entry & PTE_USER) || (entry & PTE_LARGE));

    if (shift == X86_LARGE_PAGE_SHIFT) {
        if (!get_page(entry_page(entry)))
            return false;
        *dst = shared_pde(entry);
        return true;
    }
    const struct x86_page_table *source = entry_table(entry);
    struct page *page = alloc_pages(0);

    if (!page)
        return false;
    struct x86_page_table *child = memset(page_address(page), 0, PAGE_SIZE);
    MM_PROFILE_ADD(tables, 1);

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
    if (shift == X86_LARGE_PAGE_SHIFT) {
        *slot = shared_pde(entry);
        return;
    }
    struct x86_page_table *child = entry_table(entry);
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

struct page *arch_pgd_resolve_cow(struct arch_pgd *pgd, uintptr_t va)
{
    uint64_t *pde = user_pde(pgd, va);

    BUG_ON(!pde);
    unsigned int index = table_index(va, PAGE_SHIFT);
    uint64_t leaf = entry_table(*pde)->entries[index];

    BUG_ON(!(leaf & PTE_PRESENT) ||
           !((leaf & PTE_COW) || ((*pde & PDE_SHARED) && (leaf & PTE_WRITABLE))));
    struct pt_split split = {0};
    if (!prepare_split(&split, pde))
        return NULL;

    struct page *old = entry_page(leaf);
    struct page *page = old;
    if (split.copy || page_ref_count(old) > 1) {
        page = alloc_pages(0);
        if (!page) {
            if (split.copy)
                put_page(split.copy);
            return NULL;
        }
        memcpy(page_address(page), page_address(old), PAGE_SIZE);
    }

    commit_split(pgd, &split);
    uint64_t *entry = &entry_table(*pde)->entries[index];
    BUG_ON(!(*entry & PTE_COW));
    *entry = page_to_phys(page) | (*entry & ~(PTE_ADDRESS_MASK | PTE_COW)) | PTE_WRITABLE;
    if (pgd_active(pgd))
        invalidate_page(va);
    if (page != old)
        put_page(old);
    return page;
}

static bool table_empty(const struct x86_page_table *table)
{
    for (unsigned int i = 0; i < PT_ENTRIES; i++) {
        if (table->entries[i] & PTE_PRESENT)
            return false;
    }
    return true;
}

/*
 * Recursively unmap [@start, @end) from @table at level @shift, clearing leaf
 * PTEs and reclaiming any intermediate page table that becomes empty.
 *
 * When @active is true, TLB and paging-structure caches are invalidated after
 * clearing each slot and before releasing its frame. Both empty child tables
 * and user leaf frames are released via put_page(); kernel I/O leaf frames
 * (!child && !user) point to MMIO/firmware addresses and must not be freed.
 */
static void unmap_runtime_range(struct x86_page_table *table, unsigned int shift,
                                uintptr_t start, uintptr_t end, bool active, bool user)
{
    const uintptr_t span = UINT64_C(1) << shift;
    uintptr_t next;

    for (uintptr_t va = start; va < end; va = next) {
        uint64_t *entry = &table->entries[table_index(va, shift)];
        uint64_t pte = *entry;

        if (shift == PAGE_SHIFT)
            MM_PROFILE_ADD(leaf_slots, 1);
        next = (va & ~(span - 1)) + span;
        if (next > end)
            next = end;
        if (!(pte & PTE_PRESENT))
            continue;

        BUG_ON(!!(pte & PTE_USER) != user);
        bool child = shift > PAGE_SHIFT && !(pte & PTE_LARGE);

        if (child && (pte & PDE_SHARED)) {
            /* Partial boundary PTs have already been made private. */
            BUG_ON(!user || shift != X86_LARGE_PAGE_SHIFT ||
                   (va % span && va != X86_USER_BASE) || next % span);
            struct page *pt_page = entry_page(pte);

            *entry = 0;
            if (active)
                write_cr3(x86_read_cr3());
            if (page_ref_count(pt_page) == 1) {
                put_pt_frames(page_address(pt_page));
                MM_PROFILE_ADD(tables, 1);
            }
            put_page(pt_page);
            continue;
        }
        if (child) {
            struct x86_page_table *sub = entry_table(pte);
            unmap_runtime_range(sub, shift - PT_INDEX_BITS, va, next, active, user);
            if (!table_empty(sub))
                continue;
            /* Full teardown scans every slot again to verify the PT is empty. */
            if (shift == PAGE_SHIFT + PT_INDEX_BITS)
                MM_PROFILE_ADD(leaf_slots, PT_ENTRIES);
            MM_PROFILE_ADD(tables, 1);
        } else {
            /* The range owns the whole leaf. Only I/O mappings can use large pages. */
            BUG_ON(va % span || next - va != span || (user && shift != PAGE_SHIFT));
            if (user) {
                MM_PROFILE_ADD(present_visits, 1);
                MM_PROFILE_ADD(refs, 1);
            }
        }
        *entry = 0;
        /* Invalidate translations and paging-structure caches before releasing the frame. */
        if (active)
            invalidate_page(va);
        if (child || user)
            put_page(entry_page(pte));
    }
}

bool arch_pgd_unmap_range(struct arch_pgd *pgd, uintptr_t start, uintptr_t end)
{
    if (start < X86_USER_BASE)
        start = X86_USER_BASE;
    if (start >= end)
        return true;
    BUG_ON(!pgd || end > X86_USER_LIMIT || (start | end) % PAGE_SIZE);

    /* A contiguous range cuts at most two PTs. Whole PTs can be detached. */
    struct pt_split left = {0}, right = {0};
    if (start != X86_USER_BASE && start % X86_LARGE_PAGE_SIZE &&
        !prepare_split(&left, user_pde(pgd, start)))
        return false;
    if (end % X86_LARGE_PAGE_SIZE) {
        uint64_t *last = user_pde(pgd, end - 1);

        if (last != left.pde && !prepare_split(&right, last)) {
            if (left.copy)
                put_page(left.copy);
            return false;
        }
    }
    commit_split(pgd, &left);
    commit_split(pgd, &right);
    unmap_runtime_range(&pgd->root, X86_PML4_SHIFT, start, end, pgd_active(pgd), true);
    return true;
}

void arch_pgd_free(struct arch_pgd *pgd)
{
    BUG_ON(pgd_active(pgd));
    unmap_runtime_range(&pgd->root, X86_PML4_SHIFT, X86_USER_BASE, X86_USER_LIMIT, false, true);
    MM_PROFILE_ADD(tables, 1);
    put_page(virt_to_page(pgd));
}

uint64_t x86_physical_limit(void)
{
    return kernel_paging.physical_limit;
}

/*
 * Allocate and pin a supervisor-only, NX PDPT at the unused high-half PML4
 * slot for @base. Must run before arch_pgd_alloc() so every user root copies
 * this PML4 entry and observes later subtree mappings automatically.
 */
struct x86_page_table *x86_alloc_kernel_data_pdpt(uintptr_t base)
{
    struct x86_page_table *root = arch_phys_to_virt(kernel_paging.root_pa);
    uint64_t *entry = &root->entries[table_index(base, X86_PML4_SHIFT)];

    BUG_ON(base < X86_DIRECT_MAP_BASE || base % (UINT64_C(1) << X86_PML4_SHIFT) || *entry);
    struct page *page = alloc_pages(0);
    if (!page)
        return NULL;
    struct x86_page_table *pdpt = memset(page_address(page), 0, PAGE_SIZE);
    *entry = page_to_phys(page) | PTE_PRESENT | PTE_WRITABLE | PTE_NX;
    return pdpt;
}

size_t x86_map_kernel_data_leaf(struct x86_page_table *pdpt, uintptr_t va, uint64_t pa,
                                size_t size, bool writable, unsigned int pat_index)
{
    unsigned int shift = leaf_shift(va, pa, size);
    uint64_t leaf = pa | PTE_PRESENT | PTE_NX | pat_flags(pat_index, shift);

    if (shift == X86_LARGE_PAGE_SHIFT)
        leaf |= PTE_LARGE;
    if (writable)
        leaf |= PTE_WRITABLE;
    if (!map_runtime_leaf(pdpt, va, X86_PML4_SHIFT - PT_INDEX_BITS, shift, leaf))
        return 0;
    return 1UL << shift;
}

void x86_unmap_kernel_range(struct x86_page_table *pdpt, uintptr_t start, uintptr_t end)
{
    unmap_runtime_range(pdpt, X86_PML4_SHIFT - PT_INDEX_BITS, start, end, true, false);
}
