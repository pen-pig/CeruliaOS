/*
 * pmm.h - 物理页帧分配器（步骤 5a）
 *
 * 为什么需要：步骤 3 的分页只做 identity 映射 + 手工 map，没有"给我一页
 * 空闲物理内存"的能力。步骤 5 的 ELF 加载要为每个段分配物理页，步骤 6 的
 * 进程创建/退出还要能回收——所以先补上页帧管理。
 *
 * 两张位图：固件准入与动态分配。42–48 MiB 是旧 BIOS 的兼容池；
 * 64–1024 MiB 只在固件完整证明为 RAM 且内核已经映射时启用。
 *
 * 范围选择依据（与 gdt.h 的布局注释一致）：
 *   2MB 页表池 | 3MB pagetest scratch | 4-8MB 用户虚拟空间（映射到本池）
 *   | 9MB 陷入栈 | **10-16MB 本池** | 16MB GUI 背缓冲
 *
 * 刻意不做的：
 *   - 不做空闲链表/伙伴系统：单任务 + 页量小，位图线性扫描足够且零碎片风险
 *   - 不做换页（步骤 6 的事）
 */
#ifndef PMM_H
#define PMM_H

#include "types.h"

#define PMM_PAGE_SIZE   4096u

/* 42–48 MiB: keep off the OVMF SMM firmware's low ACPI NVS. */
#define PMM_POOL_START  0x02A00000u
#define PMM_LEGACY_END  0x03000000u
#define PMM_EXT_START   0x04000000u /* leave the ACPI aperture and 48–64 MiB gap alone */
#define PMM_IDENTITY_END 0x10000000u
#define PMM_POOL_END     0x40000000u
/* Physical 256 MiB..1 GiB overlaps the wide ELF VA range. Only scatter
 * allocations may use those frames. In the kernel use a supervisor alias;
 * descriptors, CR3, page tables, DMA and contiguous allocations stay low. */
#define PMM_ALIAS_BASE 0x90000000u
static inline void *pmm_pointer(uint32_t phys) {
    return (void *)(phys < PMM_IDENTITY_END ? phys :
                    PMM_ALIAS_BASE + (phys - PMM_IDENTITY_END));
}
#define PMM_POOL_PAGES  ((PMM_POOL_END - PMM_POOL_START) / PMM_PAGE_SIZE)

/* 初始化（kernel.c 在 paging_init 之后调用一次） */
void pmm_init(void);

/* 分配一页物理内存，返回物理地址；失败返回 0。
 * 返回的页内容**未清零**——调用方若要把页面暴露给用户态（否则会泄漏
 * 上一任使用者的内核数据，这是经典的内核信息泄漏漏洞），必须自己清零。 */
uint32_t pmm_alloc_page(void);

/* 分配 n 个连续物理页（用于仍要求连续内存的调用方），失败返回 0 */
uint32_t pmm_alloc_pages(uint32_t n);

/* Allocate n independent frames, sorted by physical address within the batch.
 * out is a kernel buffer of n physical addresses. Access via pmm_pointer().
 * Failure leaves the pool unchanged. */
int pmm_alloc_scatter(uint32_t *out, uint32_t n);

/* Ordered, kernel-owned scatter frames. Metadata lives on PMM pages too.
 * Each returned data frame is zeroed or is a private copy of source. */
typedef struct pmm_frames {
    struct pmm_frames *next;
    uint32_t count;
    uint32_t phys[PMM_PAGE_SIZE / sizeof(uint32_t) - 2u];
} pmm_frames_t;

pmm_frames_t *pmm_frames_alloc(uint32_t pages, const pmm_frames_t *source);
/* Transfer a range of exclusively owned snapshot frames without allocating
 * duplicate data pages. Leaves holes; release both lists, even on failure.
 * On failure, any frames already transferred are released internally. */
pmm_frames_t *pmm_frames_take(pmm_frames_t *snapshot, uint32_t first, uint32_t count);
void pmm_frames_release(pmm_frames_t *frames);
uint32_t pmm_frames_phys_at(const pmm_frames_t *frames, uint32_t index);
int pmm_frames_read(const pmm_frames_t *frames, uint32_t offset, void *dst, uint32_t size);
int pmm_frames_write(const pmm_frames_t *frames, uint32_t offset, const void *src, uint32_t size);

/* 释放（n 必须与分配时一致；越界/重复释放会被拦下并返回 -1） */
int pmm_free_page(uint32_t phys);
int pmm_free_pages(uint32_t phys, uint32_t n);

/* 统计：总数 / 已用 / 空闲
 * 注意命名：free_count 是"空闲页数"统计，pmm_free_pages(phys,n) 是释放——
 * 两者不能同名（曾因同名导致 conflicting types）。 */
uint32_t pmm_total_pages(void);
uint32_t pmm_used_pages(void);
uint32_t pmm_free_count(void);

/* 自检（shell pmmtest）：分配-释放-回收一致性 + 零页泄漏检查 */
typedef void (*pmm_puts_fn)(const char *s);
int pmm_selftest(pmm_puts_fn out);

/* Boot only, before allocating pages. A missing BIOS handoff retains the
 * legacy pool. An old or incomplete UEFI handoff cannot enable high RAM. */
int pmm_apply_bios_map(void);
int pmm_apply_uefi_map(uint32_t *usable_kb);

#endif
