#include <asm/selftest.h>
#include <minux/buddy.h>
#include <minux/errno.h>
#include <minux/hwinfo.h>
#include <minux/memblock.h>
#include <minux/mm.h>
#include <minux/mm_profile.h>
#include <minux/pci.h>
#include <minux/ioremap.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/slab.h>
#include "../cpu.h"
#include "../paging.h"
#include "../trap.h"
#include "test.h"

#define HIGH_RAM_START (1ULL << 32)
#define EXHAUST_TEST_MAX_PAGES ((256ULL << 20) / PAGE_SIZE)

#define PTE_PRESENT (1ULL << 0)
#define PTE_WRITABLE (1ULL << 1)
#define PTE_USER (1ULL << 2)
#define PTE_PWT (1ULL << 3)
#define PTE_PCD (1ULL << 4)
#define PTE_LARGE (1ULL << 7)
#define PTE_PAT_4K (1ULL << 7)
#define PTE_PAT_LARGE (1ULL << 12)
#define PTE_NX (1ULL << 63)
#define PTE_ADDRESS_MASK UINT64_C(0x000ffffffffff000)
#define PTE_LARGE_RESERVED_MASK UINT64_C(0x00000000001fe000)
#define LARGE_PAGE_SHIFT 21
#define LARGE_PAGE_SIZE (1ULL << LARGE_PAGE_SHIFT)
#define MSR_PAT 0x277U
#define PAT_UC 0U
#define MSR_LSTAR 0xc0000082U

extern char _kernel_start[], _kernel_rodata[], _kernel_data[], _kernel_end[];
void x86_syscall_entry(void) __attribute__((visibility("hidden")));

static unsigned int checks, failures, total_failures;

void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        pr_err("  [FAIL] %s\n", what);
    }
}

static void report_suite(const char *name)
{
    pr_info("%s %s (%u/%u)\n", failures ? "[  FAILED  ]" : "[       OK ]",
            name, checks - failures, checks);
    total_failures += failures;
    checks = failures = 0;
}

/* Walk the active hardware tables and check the effective supervisor permissions. */
static bool direct_mapping_matches(const u64 *table, uintptr_t va, u64 flags)
{
    u64 phys, effective = PTE_WRITABLE;

    if (!arch_virt_to_phys((const void *)va, &phys))
        return false;
    for (unsigned int shift = X86_PML4_SHIFT; ; shift -= 9) {
        u64 entry = table[(va >> shift) & 511];

        if (!(entry & PTE_PRESENT) || (entry & PTE_USER))
            return false;
        if (!(entry & PTE_WRITABLE))
            effective &= ~PTE_WRITABLE;
        effective |= entry & PTE_NX;
        if (shift == PAGE_SHIFT || (entry & PTE_LARGE)) {
            u64 mask = (1ULL << shift) - 1;
            u64 leaf_pa = (entry & PTE_ADDRESS_MASK) & ~mask;

            return shift < X86_PML4_SHIFT && leaf_pa + (va & mask) == phys && effective == flags;
        }
        table = arch_phys_to_virt(entry & PTE_ADDRESS_MASK);
        if (!table)
            return false;
    }
}

static bool mmio_mapping_matches(const u64 *table, uintptr_t va, u64 phys, unsigned int expected_shift, u64 pat)
{
    u64 effective = PTE_WRITABLE;

    if (!va)
        return false;
    for (unsigned int shift = X86_PML4_SHIFT; ; shift -= 9) {
        u64 entry = table[(va >> shift) & 511];

        if (!(entry & PTE_PRESENT) || (entry & PTE_USER))
            return false;
        if (!(entry & PTE_WRITABLE))
            effective &= ~PTE_WRITABLE;
        effective |= entry & PTE_NX;
        if (shift == PAGE_SHIFT || (entry & PTE_LARGE)) {
            if (shift != expected_shift || effective != (PTE_WRITABLE | PTE_NX))
                return false;
            u64 mask = (1ULL << shift) - 1;
            u64 leaf_pa = (entry & PTE_ADDRESS_MASK) & ~mask;

            if (shift == LARGE_PAGE_SHIFT && (entry & PTE_LARGE_RESERVED_MASK))
                return false;
            if (leaf_pa + (va & mask) != phys)
                return false;

            unsigned int pat_index = ((entry & PTE_PWT) ? 1U : 0U) |
                                     ((entry & PTE_PCD) ? 2U : 0U) |
                                     ((entry & (shift == LARGE_PAGE_SHIFT ? PTE_PAT_LARGE : PTE_PAT_4K)) ? 4U : 0U);
            return (uint8_t)(pat >> (pat_index * 8)) == PAT_UC;
        }
        table = arch_phys_to_virt(entry & PTE_ADDRESS_MASK);
        if (!table)
            return false;
    }
}

static void test_kernel_paging(void)
{
    u64 root_pa = x86_read_cr3(), phys;
    const u64 *root = arch_phys_to_virt(root_pa);
    uintptr_t rip, rsp;
    struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) gdtr, idtr;
    uint16_t tr;

    __asm__ volatile("leaq 0(%%rip), %0\n\tmovq %%rsp, %1" : "=r"(rip), "=r"(rsp));
    check(root && arch_virt_to_phys(root, &phys) && phys == root_pa &&
          root_pa >= boot_hwinfo.kernel.start && root_pa < boot_hwinfo.kernel.end,
          "x86 paging: CR3 points to a physical boot table with a high alias");
    if (!root)
        return;

    bool low_empty = true;

    for (unsigned int i = 0; i < 256; i++)
        low_empty &= root[i] == 0;
    check(low_empty, "x86 paging: every low-half root entry is empty");
    check(direct_mapping_matches(root, rip, 0) &&
          direct_mapping_matches(root, rsp, PTE_WRITABLE | PTE_NX),
          "x86 paging: execution and the boot stack use high addresses");
    check(arch_virt_to_phys(_kernel_start, &phys) && phys == boot_hwinfo.kernel.start &&
          arch_virt_to_phys((const void *)((uintptr_t)_kernel_end - 1), &phys) &&
          phys == boot_hwinfo.kernel.end - 1,
          "x86 paging: high kernel symbols resolve to the loaded physical image");
    check(direct_mapping_matches(root, (uintptr_t)_kernel_start, 0) &&
          direct_mapping_matches(root, (uintptr_t)_kernel_rodata, PTE_NX) &&
          direct_mapping_matches(root, (uintptr_t)_kernel_data, PTE_WRITABLE | PTE_NX) &&
          direct_mapping_matches(root, (uintptr_t)_kernel_end - 1, PTE_WRITABLE | PTE_NX),
          "x86 paging: text is RX, rodata is read-only NX, data and BSS are RW/NX");

    __asm__ volatile("sgdt %0\n\tsidt %1\n\tstr %2" : "=m"(gdtr), "=m"(idtr), "=r"(tr));
    bool tables_high = direct_mapping_matches(root, gdtr.base, PTE_WRITABLE | PTE_NX) &&
                       direct_mapping_matches(root, idtr.base, PTE_WRITABLE | PTE_NX) &&
                       gdtr.limit >= X86_TSS_SELECTOR + 15 && tr == X86_TSS_SELECTOR;

    check(tables_high, "x86 paging: GDTR, IDTR and TR use the reloaded kernel tables");
    if (tables_high) {
        const u64 *descriptor = (const void *)(uintptr_t)(gdtr.base + X86_TSS_SELECTOR);
        u64 tss_base = ((descriptor[0] >> 16) & 0x00ffffff) |
                       ((descriptor[0] >> 32) & 0xff000000) |
                       ((descriptor[1] & UINT32_MAX) << 32);

        check(direct_mapping_matches(root, tss_base, PTE_WRITABLE | PTE_NX),
              "x86 paging: the TSS descriptor has a high base");
    }
    u64 lstar = x86_read_msr(MSR_LSTAR);

    check(lstar == (uintptr_t)x86_syscall_entry && direct_mapping_matches(root, lstar, 0),
          "x86 paging: SYSCALL enters the high executable mapping");

    u64 pat = x86_read_msr(MSR_PAT);
    bool ecam_ok = boot_hwinfo.nr_pci_hosts > 0;
    unsigned int large_leaves = 0;

    for (u32 i = 0; i < boot_hwinfo.nr_pci_hosts && ecam_ok; i++) {
        const struct hw_pci_host *host = &boot_hwinfo.pci_hosts[i];
        const struct pci_ecam *window = pci_get_ecam(i);
        if (!window || window->host != host) {
            ecam_ok = false;
            break;
        }
        uintptr_t va = (uintptr_t)window->base;
        u64 pa = host->ecam_base;
        u64 remaining = host->ecam_size;

        while (remaining && ecam_ok) {
            unsigned int shift = remaining >= LARGE_PAGE_SIZE && !((va | pa) % LARGE_PAGE_SIZE)
                                 ? LARGE_PAGE_SHIFT : PAGE_SHIFT;
            u64 step = 1ULL << shift;

            ecam_ok &= mmio_mapping_matches(root, va, pa, shift, pat);
            if (shift == LARGE_PAGE_SHIFT)
                large_leaves++;
            pa += step;
            va += step;
            remaining -= step;
        }
    }
    check(ecam_ok && large_leaves > 0,
          "x86 paging: PCIe ECAM windows use 2 MiB UC large leaves where aligned");
}

static void test_direct_map_bounds(void)
{
    u64 phys = 0;

    check(!arch_virt_to_phys((void *)(uintptr_t)(X86_DIRECT_MAP_BASE - 1), &phys) &&
          !arch_virt_to_phys((void *)(uintptr_t)(X86_DIRECT_MAP_BASE + X86_DIRECT_MAP_SIZE), &phys) &&
          !arch_phys_to_virt(X86_DIRECT_MAP_SIZE),
          "x86 direct map: addresses outside the window are rejected");
    check(arch_virt_to_phys(arch_phys_to_virt(0), &phys) && phys == 0 &&
          arch_virt_to_phys(arch_phys_to_virt(X86_DIRECT_MAP_SIZE - 1), &phys) &&
          phys == X86_DIRECT_MAP_SIZE - 1,
          "x86 direct map: the first and last bytes of the window round-trip");
    check(!virt_to_page(arch_phys_to_virt(X86_DIRECT_MAP_SIZE - 1)),
          "x86 direct map: a non-RAM offset has no page descriptor");
}

static bool find_high_ram(u64 start, u64 end, void *data)
{
    bool *found = data;

    (void)start;
    *found = end > HIGH_RAM_START / PAGE_SIZE;
    return !*found;
}

struct held_block {
    struct held_block *next;
    struct page *page;
    unsigned int order;
};

static struct held_block *hold_block(struct held_block *held, struct page *page,
                                     unsigned int order)
{
    struct held_block *node = page_address(page);

    *node = (struct held_block){held, page, order};
    return node;
}

static bool release_blocks(struct held_block *held)
{
    bool restored = true;

    while (held) {
        struct held_block block = *held;

        held = block.next;
        restored &= free_pages(block.page, block.order);
    }
    return restored;
}

static void test_high_ram(void)
{
    bool available = false, restored = true;
    struct held_block *held = NULL;
    struct page *high = NULL;
    unsigned int high_order = 0;
    u64 before = buddy_free_pages(), remaining = before;
    u64 blocks[BUDDY_MAX_ORDER + 1];

    memblock_for_each_free_range(&boot_memblock, find_high_ram, &available);
    if (!available) {
        pr_info("Minux: buddy high RAM skipped (no free pages at or above 4 GiB)\n");
        return;
    }

    for (unsigned int order = 0; order <= BUDDY_MAX_ORDER; order++)
        blocks[order] = buddy_free_blocks(order);

    /* Hold lower blocks so this does not depend on buddy's choice of bank. */
    for (int order = BUDDY_MAX_ORDER; order >= 0 && !high; order--) {
        u64 pages = 1ULL << order;
        struct page *page;

        while (remaining >= pages && (page = alloc_pages(order))) {
            remaining -= pages;
            if (page_to_phys(page) >= HIGH_RAM_START) {
                high = page;
                high_order = order;
                break;
            }
            held = hold_block(held, page, (unsigned int)order);
        }
    }
    check(high != NULL, "buddy: allocate RAM at or above 4 GiB");

    if (high) {
        u64 phys = page_to_phys(high), pages = 1ULL << high_order, translated;
        u8 *addr = page_address(high);
        bool usable = test_buddy_span_is_usable(phys, pages) && addr &&
                      arch_virt_to_phys(addr + PAGE_SIZE - 1, &translated) &&
                      translated == phys + PAGE_SIZE - 1 &&
                      virt_to_page(addr + PAGE_SIZE - 1) == high;

        check(usable && buddy_free_pages() == remaining,
              "buddy: high block is usable and round-trips through the direct map");
        if (usable) {
            volatile u8 *first = addr;
            volatile u8 *last = addr + pages * PAGE_SIZE - 1;

            *first = 0xa5;
            *last = 0x5a;
            bool written = *first == 0xa5 && *last == 0x5a;

            check(written, "buddy: read back writes to the high block");
            if (written)
                pr_info("Minux: buddy high RAM read/write phys=0x%llx order=%u\n", phys, high_order);
        }
        restored &= free_pages(high, high_order);
    }

    restored &= release_blocks(held);
    for (unsigned int order = 0; order <= BUDDY_MAX_ORDER; order++)
        restored &= blocks[order] == buddy_free_blocks(order);
    check(restored && buddy_free_pages() == before,
          "buddy: high RAM probe restores every free-block count");
}

static struct held_block *hold_pages_except(u64 keep)
{
    struct held_block *held = NULL;
    u64 remaining = buddy_free_pages();

    /* Hold large blocks first so the 5 GiB test touches only a few MiB. */
    for (int order = BUDDY_MAX_ORDER; order >= 0; order--) {
        u64 pages = 1ULL << order;
        struct page *block;

        while (remaining >= pages + keep && (block = alloc_pages(order))) {
            remaining -= pages;
            held = hold_block(held, block, (unsigned int)order);
        }
    }
    return held;
}

static void test_user_paging_oom(void)
{
    u64 baseline = buddy_free_pages();
    struct arch_pgd *pgd = arch_pgd_alloc();
    struct page *page = alloc_pages(0);
    bool mapped = false;

    check(pgd && page, "user paging: prepare an empty root and a data page for OOM");
    if (pgd && page) {
        u64 before = buddy_free_pages();
        struct held_block *held = hold_pages_except(2);
        check(buddy_free_pages() == 2, "user paging: leave two pages for a three-table branch");
        mapped = arch_pgd_map(pgd, X86_USER_BASE, page, VM_READ);
        check(!mapped && !arch_pgd_user_page(pgd, X86_USER_BASE, NULL) &&
              buddy_free_pages() == 2 && page_ref_count(page) == 1,
              "user paging: failed map rolls back sub-tables and keeps the caller's reference");
        check(release_blocks(held) && buddy_free_pages() == before,
              "user paging: release the blocks held for OOM");
        if (!mapped) {
            mapped = arch_pgd_map(pgd, X86_USER_BASE, page, VM_READ);
            check(mapped && arch_pgd_user_page(pgd, X86_USER_BASE, NULL) == page,
                  "user paging: retry succeeds with sufficient memory");
        }
    }
    if (page && !mapped)
        put_page(page);
    if (pgd)
        arch_pgd_free(pgd);
    check(buddy_free_pages() == baseline, "user paging: OOM test restores the free-page count");
}

/* Both test addresses lie under PML4[0] and PDPT[0]. */
static const u64 *low_directory(const struct arch_pgd *pgd)
{
    const u64 *root = (const void *)pgd;
    const u64 *pdpt = arch_phys_to_virt(root[0] & PTE_ADDRESS_MASK);

    return arch_phys_to_virt(pdpt[0] & PTE_ADDRESS_MASK);
}

static struct page *user_pt_page(const struct arch_pgd *pgd, uintptr_t va)
{
    const u64 *table = (const void *)pgd;

    for (unsigned int shift = X86_PML4_SHIFT; shift > LARGE_PAGE_SHIFT; shift -= 9) {
        u64 entry = table[(va >> shift) & 511];

        if (!(entry & PTE_PRESENT))
            return NULL;
        table = arch_phys_to_virt(entry & PTE_ADDRESS_MASK);
    }
    u64 pde = table[(va >> LARGE_PAGE_SHIFT) & 511];
    return (pde & PTE_PRESENT) ? virt_to_page(arch_phys_to_virt(pde & PTE_ADDRESS_MASK)) : NULL;
}

static struct mm_struct *profile_dup(struct mm_struct *src, struct minux_mm_usage *usage)
{
    *usage = (struct minux_mm_usage){0};
    active_mm_usage = usage;
    struct mm_struct *dst = mm_dup(src);
    active_mm_usage = NULL;
    return dst;
}

static void profile_destroy(struct mm_struct *mm, struct minux_mm_usage *usage)
{
    *usage = (struct minux_mm_usage){0};
    active_mm_usage = usage;
    mm_destroy(mm);
    active_mm_usage = NULL;
}

static void test_shared_pt(void)
{
    const uintptr_t first = 2 * PAGE_SIZE, second = first + X86_LARGE_PAGE_SIZE;
    const u64 baseline = buddy_free_pages();
    struct mm_struct *parent = mm_alloc();
    struct arch_pgd *child = arch_pgd_alloc();
    unsigned int access;

    check(parent && child, "shared PT: allocate independent roots");
    if (!parent || !child)
        goto out;
    check(mm_add_vma(parent, first, second + PAGE_SIZE, VM_READ | VM_WRITE) != NULL,
          "shared PT: reserve two adjacent PTs");
    struct page *data = mm_populate_page(parent, first);
    struct page *other = mm_populate_page(parent, second);

    check(data && other, "shared PT: populate one page per PT");
    if (!data || !other)
        goto out;
    const u64 *pd = low_directory(parent->pgd);
    const u64 before = buddy_free_pages();

    /* Warm a writable translation in the active parent before downgrading its PDE. */
    arch_pgd_activate(parent->pgd);
    *(volatile u64 *)first = 0xa5;
    bool cloned = arch_pgd_fork(child, parent->pgd);
    arch_pgd_activate(NULL);
    check(cloned, "shared PT: clone the active parent");
    if (!cloned)
        goto out;

    const u64 *child_pd = low_directory(child);

    check(pd != child_pd && before - buddy_free_pages() == 2,
          "shared PT: only the PDPT and PD are allocated below the child root");
    /* The two addresses use the same leaf index in consecutive PTs. */
    for (unsigned int i = 0; i < 2; i++) {
        const u64 *pt = arch_phys_to_virt(pd[i] & PTE_ADDRESS_MASK);

        check((pd[i] & PTE_ADDRESS_MASK) == (child_pd[i] & PTE_ADDRESS_MASK) &&
              page_ref_count(virt_to_page(pt)) == 2 &&
              !((pd[i] | child_pd[i]) & PTE_WRITABLE) && (pt[first >> PAGE_SHIFT] & PTE_WRITABLE),
              "shared PT: private read-only PDEs point to the same unchanged writable leaf");
    }
    check(arch_pgd_user_page(parent->pgd, first, &access) == data && access == (VM_READ | PGD_COW) &&
          arch_pgd_user_page(child, first, &access) == data && access == (VM_READ | PGD_COW) &&
          page_ref_count(data) == 1 &&
          page_ref_count(other) == 1,
          "shared PT: both roots report effective COW while only the PT holds frame references");

    /* Both ends cut a shared PT. Fail the second reservation, then retry. */
    struct held_block *held = hold_pages_except(1);
    check(mm_munmap(parent, first, second - first + PAGE_SIZE) == -ENOMEM &&
          buddy_free_pages() == 1 && pd[0] == child_pd[0] && pd[1] == child_pd[1] &&
          mm_user_page(parent, first, VM_READ) == data && mm_user_page(parent, second, VM_READ) == other,
          "shared PT: failed two-boundary unmap preserves VMAs, PTs and free pages");
    check(release_blocks(held), "shared PT: release memory for unmap retry");
    check(!mm_munmap(parent, first, second - first + PAGE_SIZE) &&
          !arch_pgd_user_page(parent->pgd, first, NULL) && !arch_pgd_user_page(parent->pgd, second, NULL),
          "shared PT: unmap retry removes both parent mappings");
    mm_destroy(parent);
    parent = NULL;
    check(arch_pgd_user_page(child, first, NULL) == data && page_ref_count(data) == 1 &&
          *(u64 *)page_address(data) == 0xa5 && arch_pgd_user_page(child, second, NULL) == other,
          "shared PT: the child retains its mappings after the parent exits");
out:
    if (child)
        arch_pgd_free(child);
    mm_destroy(parent);
    check(buddy_free_pages() == baseline, "shared PT: last owner releases all tables and frames");
}

static void test_pt_cow(void)
{
    const uintptr_t a = X86_LARGE_PAGE_SIZE, b = a + PAGE_SIZE;
    const uintptr_t hole = b + PAGE_SIZE, ro = hole + PAGE_SIZE;
    const u64 baseline = buddy_free_pages();
    struct mm_struct *parent = mm_alloc(), *child = NULL, *grandchild = NULL;
    unsigned int access;

    check(parent && mm_add_vma(parent, a, ro, VM_READ | VM_WRITE | VM_ANON) &&
          mm_add_vma(parent, ro, ro + PAGE_SIZE, VM_READ), "PT COW: reserve mixed permissions");
    if (!parent)
        goto out;
    struct page *first = mm_populate_page(parent, a);
    struct page *second = mm_populate_page(parent, b);
    struct page *readonly = mm_populate_page(parent, ro);
    struct page *shared_pt = user_pt_page(parent->pgd, a);
    child = mm_dup(parent);
    if (child)
        grandchild = mm_dup(child);
    check(first && second && readonly && shared_pt && grandchild &&
          page_ref_count(shared_pt) == 3 && page_ref_count(first) == 1 &&
          page_ref_count(second) == 1 && page_ref_count(readonly) == 1,
          "PT COW: three generations share one PT that holds the single frame references");
    if (!first || !second || !readonly || !shared_pt || !grandchild)
        goto out;

    const u64 *pd = low_directory(child->pgd);
    const u64 shared = pd[1];
    struct held_block *held = hold_pages_except(1);
    check(!mm_user_page(child, a, VM_WRITE) && buddy_free_pages() == 1 &&
          pd[1] == shared && page_ref_count(shared_pt) == 3 && page_ref_count(first) == 1,
          "PT COW: return the reserved PT page if data page allocation fails");
    check(release_blocks(held), "PT COW: release memory for write retry");

    u64 before = buddy_free_pages();
    struct page *copy = mm_user_page(child, a, VM_WRITE);
    const u64 private_pt = pd[1] & PTE_ADDRESS_MASK;
    check(copy && copy != first && before - buddy_free_pages() == 2 &&
          private_pt != (shared & PTE_ADDRESS_MASK) &&
          page_ref_count(shared_pt) == 2 && page_ref_count(first) == 1 &&
          page_ref_count(second) == 2 && page_ref_count(readonly) == 2 &&
          arch_pgd_user_page(child->pgd, b, &access) == second && access == (VM_READ | PGD_COW) &&
          arch_pgd_user_page(child->pgd, ro, &access) == readonly && access == VM_READ,
          "PT COW: first write splits the PT, acquires sibling frame references and copies target");
    copy = mm_user_page(child, b, VM_WRITE);
    check(copy && copy != second && before - buddy_free_pages() == 3 &&
          (pd[1] & PTE_ADDRESS_MASK) == private_pt && page_ref_count(second) == 1,
          "PT COW: second write in the same PT copies only its data frame");

    check(mm_user_page(parent, hole, VM_READ) && !arch_pgd_user_page(child->pgd, hole, NULL) &&
          !arch_pgd_user_page(grandchild->pgd, hole, NULL),
          "PT COW: a demand-zero fault fills only the parent's PT");
    check(!mm_munmap(grandchild, b, PAGE_SIZE) && !mm_user_page(grandchild, b, VM_READ) &&
          mm_user_page(grandchild, a, VM_READ) == first && mm_user_page(parent, b, VM_READ) == second,
          "PT COW: unmap one interior page without changing another generation");
out:
    mm_destroy(grandchild);
    mm_destroy(child);
    mm_destroy(parent);
    check(buddy_free_pages() == baseline, "PT COW: all three generations return their pages");
}

static void test_pt_reclaim(void)
{
    const uintptr_t first = 2 * PAGE_SIZE, second = X86_LARGE_PAGE_SIZE;
    const u64 baseline = buddy_free_pages();
    struct mm_struct *parent = mm_alloc(), *child = NULL, *grand = NULL, *great = NULL;
    struct minux_mm_usage dup_usage, destroy_usage;
    unsigned int access = 0;

    check(parent && mm_add_vma(parent, first, second + 2 * PAGE_SIZE, VM_READ | VM_WRITE),
          "PT reclaim: reserve mappings across two PTs");
    if (!parent)
        goto out;
    struct page *p0 = mm_populate_page(parent, first);
    struct page *p1 = mm_populate_page(parent, second);
    struct page *p2 = mm_populate_page(parent, second + PAGE_SIZE);
    check(p0 && p1 && p2, "PT reclaim: populate three data frames");
    if (!p0 || !p1 || !p2)
        goto out;
    *(u64 *)page_address(p0) = 0x11;
    *(u64 *)page_address(p1) = 0x22;
    *(u64 *)page_address(p2) = 0x33;

    child = profile_dup(parent, &dup_usage);
    check(child && !dup_usage.leaf_slots && !dup_usage.present_visits &&
          !dup_usage.refs && !dup_usage.writable && dup_usage.tables == 3,
          "PT reclaim: fork allocates only upper tables with zero leaf visits or frame refs");
    if (!child)
        goto out;
    profile_destroy(child, &destroy_usage);
    child = NULL;
    check(!destroy_usage.leaf_slots && !destroy_usage.present_visits &&
          !destroy_usage.refs && !destroy_usage.writable && destroy_usage.tables == 3,
          "PT reclaim: exiting an unmodified child skips shared PTs and frame ref updates");

    child = profile_dup(parent, &dup_usage);
    check(child != NULL, "PT reclaim: fork a child that outlives its parent");
    if (!child)
        goto out;
    profile_destroy(parent, &destroy_usage);
    parent = NULL;
    check(!destroy_usage.leaf_slots && !destroy_usage.present_visits &&
          !destroy_usage.refs && destroy_usage.tables == 3,
          "PT reclaim: parent exiting first also detaches shared PTs in O(1)");

    /* As sole remaining owner of both PTs, child regains write access with zero allocations. */
    struct held_block *held = hold_pages_except(0);
    check(mm_user_page(child, first, VM_WRITE) == p0 &&
          arch_pgd_user_page(child->pgd, first, &access) == p0 &&
          access == (VM_READ | VM_WRITE),
          "PT reclaim: sole owner reuses its shared PT and data frame in place under OOM");
    check(release_blocks(held), "PT reclaim: restore free pages after sole-owner write");
    *(u64 *)page_address(p0) = 0x99;

    grand = profile_dup(child, &dup_usage);
    if (grand)
        great = profile_dup(grand, &dup_usage);
    check(great != NULL, "PT reclaim: build three generations from the surviving child");
    if (!great)
        goto out;
    profile_destroy(grand, &destroy_usage);
    grand = NULL;
    check(!destroy_usage.leaf_slots && !destroy_usage.refs,
          "PT reclaim: middle generation exits without scanning shared PTs");
    profile_destroy(child, &destroy_usage);
    child = NULL;
    check(!destroy_usage.leaf_slots && !destroy_usage.refs,
          "PT reclaim: oldest generation exits without scanning shared PTs");

    check(*(u64 *)page_address(mm_user_page(great, first, VM_READ)) == 0x99 &&
          *(u64 *)page_address(mm_user_page(great, second, VM_READ)) == 0x22 &&
          *(u64 *)page_address(mm_user_page(great, second + PAGE_SIZE, VM_READ)) == 0x33,
          "PT reclaim: final survivor retains data across all shared PTs");
    profile_destroy(great, &destroy_usage);
    great = NULL;
    check(destroy_usage.leaf_slots == 1024 && destroy_usage.present_visits == 3 &&
          destroy_usage.refs == 3 && destroy_usage.tables == 5,
          "PT reclaim: last owner walks shared PTs once and releases every data frame");
out:
    mm_destroy(great);
    mm_destroy(grand);
    mm_destroy(child);
    mm_destroy(parent);
    check(buddy_free_pages() == baseline, "PT reclaim: free-page count returns to baseline");
}

static void test_user_fork_oom(void)
{
    const uintptr_t first = X86_USER_BASE, second = UINT64_C(1) << 21;
    const uintptr_t last = X86_USER_LIMIT - PAGE_SIZE;
    u64 baseline = buddy_free_pages();
    struct mm_struct *parent = mm_alloc(), *child = NULL;
    unsigned int access = 0;

    check(parent != NULL, "fork paging: allocate a parent root");
    if (!parent)
        goto out;
    if (!mm_add_vma(parent, first, first + PAGE_SIZE, VM_READ | VM_WRITE) ||
        !mm_add_vma(parent, second, second + PAGE_SIZE, VM_READ) ||
        !mm_add_vma(parent, last, last + PAGE_SIZE, VM_READ | VM_WRITE)) {
        check(false, "fork paging: reserve pages across user root slots");
        goto out;
    }
    struct page *writable = mm_populate_page(parent, first);
    struct page *readonly = mm_populate_page(parent, second);
    struct page *upper_writable = mm_populate_page(parent, last);
    struct page *first_pt = user_pt_page(parent->pgd, first);
    struct page *second_pt = user_pt_page(parent->pgd, second);
    struct page *last_pt = user_pt_page(parent->pgd, last);

    check(writable && readonly && upper_writable && first_pt && second_pt && last_pt,
          "fork paging: populate writable and read-only pages");
    if (!writable || !readonly || !upper_writable || !first_pt || !second_pt || !last_pt)
        goto out;
    *(u64 *)page_address(upper_writable) = 0xa5;

    /* With two pages the shared clone attaches both low PTs before the last slot fails. */
    for (u64 keep = 1; keep <= 3; keep++) {
        struct arch_pgd *partial = arch_pgd_alloc();

        check(partial != NULL, "fork paging: allocate a root for a partial clone");
        if (!partial)
            goto out;
        u64 before = buddy_free_pages();
        struct held_block *held = hold_pages_except(keep);

        check(buddy_free_pages() == keep, "fork paging: limit memory for a partial clone");
        bool cloned = arch_pgd_fork(partial, parent->pgd);

        check(!cloned && arch_pgd_user_page(parent->pgd, first, &access) == writable &&
              access == (VM_READ | VM_WRITE) &&
              arch_pgd_user_page(parent->pgd, last, &access) == upper_writable &&
              access == (VM_READ | VM_WRITE) &&
              arch_pgd_user_page(parent->pgd, second, &access) == readonly && access == VM_READ,
              "fork paging: a failed clone retains permissions throughout the parent user half");
        check(page_ref_count(first_pt) == (keep >= 2 ? 2U : 1U) &&
              page_ref_count(second_pt) == page_ref_count(first_pt) &&
              page_ref_count(last_pt) == 1 && page_ref_count(writable) == 1 &&
              page_ref_count(readonly) == 1 && page_ref_count(upper_writable) == 1 &&
              !arch_pgd_user_page(partial, last, NULL),
              "fork paging: the partial clone holds only the PT references it acquired");
        arch_pgd_free(partial);
        check(page_ref_count(first_pt) == 1 && page_ref_count(second_pt) == 1 &&
              page_ref_count(last_pt) == 1 && page_ref_count(writable) == 1 &&
              page_ref_count(readonly) == 1 && page_ref_count(upper_writable) == 1 &&
              buddy_free_pages() == keep + 1,
              "fork paging: destroying the partial clone reclaims every acquired PT ref and table");
        check(release_blocks(held) && buddy_free_pages() == before + 1,
              "fork paging: release memory held for OOM");
    }

    child = mm_dup(parent);
    check(child != NULL, "fork paging: clone succeeds with sufficient memory");
    if (child) {
        check(arch_pgd_user_page(child->pgd, first, &access) == writable &&
              access == (VM_READ | PGD_COW) && page_ref_count(first_pt) == 2 &&
              page_ref_count(writable) == 1 &&
              arch_pgd_user_page(parent->pgd, first, &access) == writable &&
              access == (VM_READ | PGD_COW),
              "fork paging: writable mappings in the first root slot become COW");
        check(arch_pgd_user_page(child->pgd, last, &access) == upper_writable &&
              access == (VM_READ | PGD_COW) && page_ref_count(last_pt) == 2 &&
              page_ref_count(upper_writable) == 1 &&
              arch_pgd_user_page(parent->pgd, last, &access) == upper_writable &&
              access == (VM_READ | PGD_COW),
              "fork paging: writable mappings in the last root slot become COW");
        check(arch_pgd_user_page(child->pgd, second, &access) == readonly &&
              access == VM_READ && page_ref_count(second_pt) == 2 &&
              page_ref_count(readonly) == 1 &&
              arch_pgd_user_page(parent->pgd, second, &access) == readonly && access == VM_READ,
              "fork paging: share a read-only page without marking it COW");

        struct page *private = mm_user_page(child, last, VM_WRITE);

        check(private && private != upper_writable &&
              page_ref_count(last_pt) == 1 && page_ref_count(upper_writable) == 1 &&
              *(u64 *)page_address(private) == 0xa5 &&
              arch_pgd_user_page(child->pgd, last, &access) == private &&
              access == (VM_READ | VM_WRITE),
              "fork paging: resolve COW at the final user page into a private writable copy");
    }
out:
    mm_destroy(child);
    mm_destroy(parent);
    check(buddy_free_pages() == baseline, "fork paging: all duplicated tables and pages returned");
}

/* These suites check the pristine memblock-to-buddy handoff and slab counts. */
void x86_test_initial_allocators(void)
{
    pr_info("[ RUN      ] buddy\n");
    /* Keep IF clear until the platform has external interrupt handlers. */
    test_direct_map_bounds();
    test_buddy_cases(buddy_managed_pages() <= EXHAUST_TEST_MAX_PAGES, false);
    test_high_ram();
    report_suite("buddy");

    pr_info("[ RUN      ] slab\n");
    size_t objects = slab_allocated_objects();
    u64 free = buddy_free_pages();

    test_slab_cases(false);
    check(slab_allocated_objects() == objects && buddy_free_pages() == free,
          "slab: active object and free-page counts return to their initial values");
    report_suite("slab");
}

static void test_ioremap(void)
{
    if (!boot_hwinfo.nr_pci_hosts) {
        check(false, "ioremap: need an ECAM window");
        return;
    }
    const u64 phys = boot_hwinfo.pci_hosts[0].ecam_base;
    const u64 baseline = buddy_free_pages();
    struct arch_pgd *pgd = arch_pgd_alloc();
    if (!pgd) {
        check(false, "ioremap: allocate a user root");
        return;
    }
    /* This root predates the mapping and stays active through map, unmap and reuse. */
    arch_pgd_activate(pgd);
    const u64 *root = (const void *)pgd;
    const u64 pat = x86_read_msr(MSR_PAT);
    const size_t offset = PAGE_SIZE - 2;
    volatile void *a = ioremap(phys + offset, 4);
    volatile void *b = ioremap(phys + offset, 4);
    check(a && b && a != b && (uintptr_t)a % PAGE_SIZE == offset &&
          mmio_mapping_matches(root, (uintptr_t)a, phys + offset, PAGE_SHIFT, pat) &&
          mmio_mapping_matches(root, (uintptr_t)a + 3, phys + offset + 3, PAGE_SHIFT, pat),
          "ioremap: unaligned range maps both UC pages in an existing user root");
    iounmap(a);
    check(!mmio_mapping_matches(root, (uintptr_t)a, phys + offset, PAGE_SHIFT, pat) &&
          mmio_mapping_matches(root, (uintptr_t)b, phys + offset, PAGE_SHIFT, pat),
          "iounmap: overlapping mappings have independent lifetimes");
    volatile void *reuse = ioremap(phys, 4);
    check(reuse && (uintptr_t)reuse + offset == (uintptr_t)a,
          "ioremap: reuse a released virtual range");
    iounmap(reuse);

    /* Fill the TLB, reuse the VA for another function, then read from the active CR3. */
    const struct pci_ecam *window = pci_get_ecam(0);
    if (window) {
        for (size_t off = 0; off <= PAGE_SIZE; off += PAGE_SIZE) {
            volatile u32 *id = ioremap(phys + off, sizeof(*id));
            check(id && (uintptr_t)id == (uintptr_t)reuse &&
                  *id == *(const volatile u32 *)(window->base + off),
                  "ioremap: reused VA reads the current PCI function");
            iounmap(id);
        }
    }

    /* Keep b's slab and PD alive. A large leaf fits, but its trailing 4K leaf
     * requires a new PT. Failed installation must also remove the large leaf. */
    size_t span = LARGE_PAGE_SIZE + PAGE_SIZE;
    volatile void *probe = ioremap(phys, span);
    check(mmio_mapping_matches(root, (uintptr_t)probe, phys, LARGE_PAGE_SHIFT, pat),
          "ioremap: aligned device ranges use UC large leaves");
    iounmap(probe);
    u64 before = buddy_free_pages();
    struct held_block *held = hold_pages_except(0);
    volatile void *failed = ioremap(phys, span);
    check(!failed && !buddy_free_pages() &&
          !mmio_mapping_matches(root, (uintptr_t)probe, phys, LARGE_PAGE_SHIFT, pat),
          "ioremap: out of memory rolls back a partial range");
    iounmap(failed);
    check(release_blocks(held) && buddy_free_pages() == before,
          "ioremap: restore free pages after rollback");
    reuse = ioremap(phys, span);
    check(reuse && reuse == probe, "ioremap: retry after allocation failure");
    iounmap(reuse);
    iounmap(b);
    arch_pgd_activate(NULL);
    arch_pgd_free(pgd);
    check(!ioremap(phys, 0) && !ioremap(UINT64_MAX - 1, 4) &&
          !ioremap(boot_hwinfo.kernel.start, PAGE_SIZE), "ioremap: reject invalid ranges and RAM");
    check(buddy_free_pages() == baseline, "iounmap: release mapping records and empty page tables");
}

void x86_run_memory_tests(void)
{
    pr_info("[ RUN      ] x86 kernel paging\n");
    test_kernel_paging();
    report_suite("x86 kernel paging");

    pr_info("[ RUN      ] x86 ioremap\n");
    test_ioremap();
    report_suite("x86 ioremap");

    pr_info("[ RUN      ] x86 ACPI power\n");
    test_x86_power();
    report_suite("x86 ACPI power");

    pr_info("[ RUN      ] memblock\n");
    test_memblock();
    report_suite("memblock");

    pr_info("[ RUN      ] x86 user paging\n");
    test_x86_user_paging();
    test_user_paging_oom();
    test_user_fork_oom();
    test_shared_pt();
    test_pt_cow();
    test_pt_reclaim();
    report_suite("x86 user paging");

    if (total_failures)
        panic("x86 memory selftest failed (%u checks)", total_failures);
    pr_info("Minux: x86 memory selftest passed\n");
}
