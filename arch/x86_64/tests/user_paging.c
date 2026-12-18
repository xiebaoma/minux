#include <asm/selftest.h>
#include <minux/buddy.h>
#include <minux/irq.h>
#include <minux/mm.h>
#include <minux/page.h>
#include <minux/paging.h>
#include <minux/panic.h>
#include "../paging.h"
#include "test.h"

static struct page *map_test_page(struct arch_pgd *pgd, uintptr_t va,
                                  unsigned int access, u64 marker)
{
    struct page *page = alloc_pages(0);

    if (!page)
        return NULL;
    if (!arch_pgd_map(pgd, va, page, access)) {
        put_page(page);
        return NULL;
    }
    *(u64 *)page_address(page) = marker;
    return page;
}

static void test_rejected_maps(struct arch_pgd *pgd, uintptr_t va, struct page *original)
{
    struct page *page = alloc_pages(0);

    check(page != NULL, "user paging: allocate a page for rejected map attempts");
    if (!page)
        return;

    u64 before = buddy_free_pages();
    uintptr_t kernel_va = (uintptr_t)page_address(original);

    if (arch_pgd_map(pgd, va, page, VM_READ) ||
        arch_pgd_map(pgd, va + 1, page, VM_READ) ||
        arch_pgd_map(pgd, X86_USER_BASE - PAGE_SIZE, page, VM_READ) ||
        arch_pgd_map(pgd, arch_user_limit(), page, VM_READ) ||
        arch_pgd_map(pgd, kernel_va, page, VM_READ) ||
        arch_pgd_map(pgd, va + PAGE_SIZE, page, VM_EXEC))
        panic("x86 user paging selftest accepted an invalid mapping");

    check(arch_pgd_user_page(pgd, va, NULL) == original &&
          buddy_free_pages() == before && page_ref_count(page) == 1,
          "user paging: rejected maps preserve existing entries and the caller's page reference");
    put_page(page);
}

static void test_root_isolation(void)
{
    const uintptr_t va = X86_USER_BASE;
    volatile u64 *const data = (void *)va;
    const u64 baseline = buddy_free_pages();
    const u64 boot_cr3 = x86_read_cr3();
    struct arch_pgd *a = arch_pgd_alloc();
    struct arch_pgd *b = arch_pgd_alloc();

    check(a && b, "user paging: allocate two independent roots");
    if (!a || !b)
        goto out;

    const uint64_t *boot_entries = arch_phys_to_virt(boot_cr3);
    const uint64_t *a_entries = (const void *)a;
    const uint64_t *b_entries = (const void *)b;
    const uint64_t entry_mask = ~(UINT64_C(1) << 5); /* Ignore hardware's accessed bit. */
    bool root_layout = true;

    for (unsigned int i = 0; i < 256; i++)
        root_layout &= !a_entries[i] && !b_entries[i];
    for (unsigned int i = 256; i < 512; i++)
        root_layout &= (a_entries[i] & entry_mask) == (boot_entries[i] & entry_mask) &&
                       (b_entries[i] & entry_mask) == (boot_entries[i] & entry_mask);
    check(root_layout, "user paging: new roots share only the high-half kernel mappings");

    struct page *a_page = map_test_page(a, va, VM_READ | VM_WRITE, 0x11);

    check(a_page && !arch_pgd_user_page(b, va, NULL),
          "user paging: mapping in one root leaves the other root empty");
    struct page *b_page = map_test_page(b, va, VM_READ | VM_WRITE, 0x22);

    check(a_page && b_page && a_page != b_page, "user paging: one VA maps to two distinct frames");
    if (!a_page || !b_page)
        goto out;

    unsigned int access = 0;

    check(arch_pgd_user_page(a, va + PAGE_SIZE - 1, &access) == a_page &&
          access == (VM_READ | VM_WRITE) && arch_pgd_user_page(b, va, NULL) == b_page,
          "user paging: lookup resolves the owning root and effective RW/NX permissions");

    uintptr_t kernel_va = (uintptr_t)page_address(a_page);

    check(arch_user_base() == PAGE_SIZE && arch_user_limit() == X86_USER_LIMIT &&
          !arch_pgd_user_page(a, X86_USER_BASE - PAGE_SIZE, NULL) &&
          !arch_pgd_user_page(a, arch_user_limit(), NULL) &&
          !arch_pgd_user_page(a, kernel_va, NULL),
          "user paging: lookup rejects page zero, noncanonical and kernel addresses");
    test_rejected_maps(a, va, a_page);

    unsigned long flags = arch_local_irq_save();

    arch_pgd_activate(a);
    u64 a_cr3 = x86_read_cr3();
    u64 first = *data;
    *data = 0xa1;

    arch_pgd_activate(b);
    u64 b_cr3 = x86_read_cr3();
    u64 second = *data;
    *data = 0xb2;

    arch_pgd_activate(a);
    u64 restored = *data;
    arch_pgd_activate(NULL);
    arch_local_irq_restore(flags);

    check(a_cr3 != b_cr3 && a_cr3 != boot_cr3 && b_cr3 != boot_cr3 &&
          x86_read_cr3() == boot_cr3 && !boot_entries[va >> X86_PML4_SHIFT],
          "user paging: CR3 switches between private roots and restores the kernel root");
    check(first == 0x11 && second == 0x22 && restored == 0xa1 &&
          *(const u64 *)page_address(a_page) == 0xa1 && *(const u64 *)page_address(b_page) == 0xb2,
          "user paging: hardware reads and writes at the same VA remain independent");
out:
    if (a)
        arch_pgd_free(a);
    if (b)
        arch_pgd_free(b);
    check(buddy_free_pages() == baseline, "user paging: destroy both roots, private tables and data");
}

static void test_unmap(uintptr_t va, unsigned int empty_tables)
{
    const uintptr_t last = arch_user_limit() - PAGE_SIZE;
    const u64 baseline = buddy_free_pages();
    struct arch_pgd *pgd = arch_pgd_alloc();

    check(pgd != NULL, "user paging: allocate a root for unmap tests");
    if (!pgd)
        return;

    struct page *left = map_test_page(pgd, va - PAGE_SIZE, VM_READ, 0x33);
    struct page *middle = map_test_page(pgd, va, VM_READ | VM_WRITE, 0x44);
    struct page *right = map_test_page(pgd, va + PAGE_SIZE, VM_READ, 0x55);
    struct page *top = map_test_page(pgd, last, VM_READ | VM_EXEC, 0x66);

    check(left && middle && right && top, "user paging: map pages across page-table boundaries");
    if (!left || !middle || !right || !top)
        goto out;

    unsigned int access = 0;

    check(arch_pgd_user_page(pgd, va + PAGE_SIZE, &access) == right && access == VM_READ,
          "user paging: read-only data is non-executable");
    check(arch_pgd_user_page(pgd, last, &access) == top && access == (VM_READ | VM_EXEC),
          "user paging: executable pages retain read-only permissions");

    bool held = get_page(middle);

    check(held, "user paging: hold a reference across an active unmap");
    if (!held)
        goto out;

    const volatile u64 *data = (void *)va;
    unsigned long flags = arch_local_irq_save();
    u64 before = buddy_free_pages();

    arch_pgd_activate(pgd);
    check(*data == 0x44, "user paging: populate a translation before active unmap");
    arch_pgd_unmap_range(pgd, va, va + PAGE_SIZE);
    check(!arch_pgd_user_page(pgd, va, NULL) && page_ref_count(middle) == 1 &&
          buddy_free_pages() == before && arch_pgd_user_page(pgd, va + PAGE_SIZE, NULL) == right,
          "user paging: active unmap drops one reference and preserves the neighboring entry");

    struct page *replacement = map_test_page(pgd, va, VM_READ, 0x77);

    check(replacement && replacement != middle && *data == 0x77 &&
          *(const u64 *)page_address(middle) == 0x44,
          "user paging: active remap reaches the new frame with the old frame still pinned");
    arch_pgd_activate(NULL);
    arch_local_irq_restore(flags);
    put_page(middle);
    if (!replacement)
        goto out;

    before = buddy_free_pages();
    arch_pgd_unmap_range(pgd, va, va + 2 * PAGE_SIZE);
    check(!arch_pgd_user_page(pgd, va, NULL) && !arch_pgd_user_page(pgd, va + PAGE_SIZE, NULL) &&
          buddy_free_pages() == before + 2 + empty_tables &&
          arch_pgd_user_page(pgd, va - PAGE_SIZE, NULL) == left,
          "user paging: removing the last two leaves reclaims their empty tables");

    arch_pgd_unmap_range(pgd, 0, arch_user_limit());
    check(!arch_pgd_user_page(pgd, va - PAGE_SIZE, NULL) && !arch_pgd_user_page(pgd, last, NULL) &&
          buddy_free_pages() == baseline - 1,
          "user paging: a sparse unmap across the user half reclaims every private sub-table");
out:
    arch_pgd_free(pgd);
    check(buddy_free_pages() == baseline, "user paging: unmap test restores the free-page count");
}

void test_x86_user_paging(void)
{
    test_root_isolation();
    test_unmap(UINT64_C(1) << 21, 1);
    test_unmap(UINT64_C(1) << X86_PML4_SHIFT, 3);
}
