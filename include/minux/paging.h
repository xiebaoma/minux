#ifndef _MINUX_PAGING_H
#define _MINUX_PAGING_H

#include <minux/types.h>

struct arch_pgd;
struct page;

enum ioremap_type {
	IOREMAP_MMIO,
	IOREMAP_FIRMWARE,
};

/* 在创建用户根表前登记已建立共享页表的 I/O 窗口。 */
void ioremap_init(uintptr_t base, size_t size, size_t large_page_size, u64 phys_limit);
/* 架构私有固件映射也使用同一窗口和 iounmap()。 */
void *ioremap_range(u64 phys, size_t size, enum ioremap_type type);
bool arch_ioremap_range_allowed(u64 start, u64 end, enum ioremap_type type);
/* 页对齐区间。映射失败时回滚整个区间，解除映射时只回收页表页。 */
bool arch_ioremap_pages(uintptr_t va, u64 pa, size_t size, enum ioremap_type type);
void arch_iounmap_pages(uintptr_t va, size_t size);

/* 用户虚拟地址下界（包含）和上界（不包含）。 */
uintptr_t arch_user_base(void);
uintptr_t arch_user_limit(void);

/* 运行时页表共享内核映射。 */
struct arch_pgd *arch_pgd_alloc(void);
/* 关本地中断时启用根表，并同步地址翻译。NULL 选择内核根表。 */
void arch_pgd_activate(struct arch_pgd *pgd);
/* 成功后接管一个 order-0 用户数据页并同步翻译，失败时保留原状。 */
bool arch_pgd_map(struct arch_pgd *pgd, uintptr_t va, struct page *page,
		  unsigned int vm_flags);
/* 解除页对齐用户区间 [start, end) 内的映射，放下数据页引用，回收空子表并刷新翻译。 */
void arch_pgd_unmap_range(struct arch_pgd *pgd, uintptr_t start, uintptr_t end);
/* 将用户映射复制到空根表；失败时调用者销毁 dst，src 权限保持原状。 */
bool arch_pgd_fork(struct arch_pgd *dst, struct arch_pgd *src);
/* 安装已准备好的私有页，恢复写权限并刷新翻译。引用由调用者管理。 */
void arch_pgd_resolve_cow(struct arch_pgd *pgd, uintptr_t va, struct page *page);
#define PGD_COW (1U << 4)
/* 借用用户页，access 返回有效的 VM_READ/WRITE/EXEC 权限及 PGD_COW 标记。 */
struct page *arch_pgd_user_page(const struct arch_pgd *pgd, uintptr_t va,
				unsigned int *access);
/* 释放未启用的根表及其私有子表和数据页。 */
void arch_pgd_free(struct arch_pgd *pgd);

#endif /* _MINUX_PAGING_H */
