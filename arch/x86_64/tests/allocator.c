#include <asm/selftest.h>
#include <minux/buddy.h>
#include <minux/memblock.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/panic.h>
#include <minux/printk.h>
#include <minux/slab.h>
#include "../paging.h"
#include "test.h"

#define HIGH_RAM_START (1ULL << 32)
#define EXHAUST_TEST_MAX_PAGES ((256ULL << 20) / PAGE_SIZE)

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

static void test_direct_map_bounds(void)
{
    u64 phys = 0;

    check(!arch_virt_to_phys((void *)(uintptr_t)(X86_DIRECT_MAP_BASE - 1), &phys) &&
          !arch_virt_to_phys((void *)(uintptr_t)(X86_DIRECT_MAP_BASE + X86_DIRECT_MAP_SIZE), &phys) &&
          !arch_phys_to_virt(X86_DIRECT_MAP_SIZE),
          "x86 direct map: addresses outside the window are rejected");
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

static void test_user_paging_oom(void)
{
    u64 baseline = buddy_free_pages();
    struct arch_pgd *pgd = arch_pgd_alloc();
    struct page *page = alloc_pages(0);
    bool mapped = false;

    check(pgd && page, "user paging: prepare an empty root and a data page for OOM");
    if (pgd && page) {
        struct held_block *held = NULL;
        u64 before = buddy_free_pages(), remaining = before;

        /* Hold large blocks first so the 5 GiB test touches only a few MiB. */
        for (int order = BUDDY_MAX_ORDER; order >= 0; order--) {
            u64 pages = 1ULL << order;
            struct page *block;

            while (remaining >= pages + 2 && (block = alloc_pages(order))) {
                remaining -= pages;
                held = hold_block(held, block, (unsigned int)order);
            }
        }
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

void x86_run_memory_tests(void)
{
    pr_info("[ RUN      ] memblock\n");
    test_memblock();
    report_suite("memblock");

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

    pr_info("[ RUN      ] x86 user paging\n");
    test_x86_user_paging();
    test_user_paging_oom();
    report_suite("x86 user paging");

    if (total_failures)
        panic("x86 memory selftest failed (%u checks)", total_failures);
    pr_info("Minux: x86 memory selftest passed\n");
}
