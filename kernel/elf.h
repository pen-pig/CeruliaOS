/*
 * elf.h - ELF32 加载器（步骤 5b）
 *
 * 安全边界（这是本模块最重要的部分）：
 * ELF 文件是**不可信输入**。一个恶意/损坏的 ELF 可以声明任意 p_vaddr，
 * 比如"把 .text 装到 0x00100000（内核 .bss.hi）"或"p_memsz = 4GB"。
 * 加载器必须在动页表之前把这些全部挡掉，否则等于给用户态一张
 * "往任意地址写任意内容"的通行证。校验失败一律拒绝并给出原因，
 * 绝不"尽力加载"。
 *
 * W^X：32-bit 非 PAE 没有 NX 位，无法禁止执行，但**可写性**可控——
 * 没有 PF_W 的段（典型是 .text）映射为只读，这样即便用户程序有 bug
 * 或被人利用，也没法就地改写自己的代码段。
 */
#ifndef ELF_H
#define ELF_H

#include "types.h"
#include "pmm.h"

/* ELF32 常量（System V gABI + i386 psABI） */
#define ELFCLASS32      1u
#define ELFDATA2LSB     1u
#define ET_EXEC         2u
#define EM_386          3u
#define EV_CURRENT      1u
#define PT_LOAD         1u
#define PT_TLS          7u
#define PF_X            0x1u
#define PF_W            0x2u
#define PF_R            0x4u

#define ELF_MAX_SEG     8u      /* 支持的 PT_LOAD 段数上限 */
#define ELF_TLS_MAX     0x10000u

typedef struct {
    uint32_t size;
    const uint8_t *linear;
    const pmm_frames_t *frames; /* alternative backing for a file snapshot */
} elf_input_t;

typedef struct {
    uint32_t phys;       /* kernel-only immutable initialization bytes */
    uint32_t filesz;
    uint32_t span;       /* total template size rounded to its alignment */
    uint32_t align;
} elf_tls_t;

/* 一次加载的结果：退出/换映像时要能完整回收 */
typedef struct {
    uint32_t entry;                     /* 入口虚拟地址（e_entry） */
    uint32_t brk;                       /* 映像结束地址（将来 sbrk 的起点） */
    struct {
        uint32_t va;                    /* 起始虚拟地址（页对齐） */
        uint32_t pages;                 /* 页数 */
        pmm_frames_t *frames;           /* physical frames in virtual-page order */
        uint32_t flags;                 /* final PTE write permission for fork */
    } seg[ELF_MAX_SEG];
    uint32_t nseg;
    elf_tls_t tls;
} elf_image_t;

/* 只做头部/程序头表校验，不修改任何状态。合法返回 0，否则非 0，
 * 并通过 *why 给出人可读原因（直接打到 shell / dmesg）。 */
int elf_validate(const elf_input_t *input, const char **why);

/* Load into an inactive new process directory, with no active CR3 switch.
 * Caller destroys pd on error; all ELF data frames are already freed. */
int elf_load(const elf_input_t *input, uint32_t pd, elf_image_t *img, const char **why);
/* Destructive load from a private disk snapshot. Caller must release the
 * remaining snapshot after the call and must not read or reuse it. */
int elf_load_staged(pmm_frames_t *frames, uint32_t size, uint32_t pd, elf_image_t *img,
                    const char **why);
int elf_clone(const elf_image_t *src, uint32_t parent_pd, uint32_t pd, elf_image_t *dst);

/* Release ELF physical frames after the mappings are no longer active. */
void elf_release(elf_image_t *img);

/* Static i386 local-exec TLS, one module. The stack starts below the
 * TLS block, which grows toward a thread pointer containing itself. */
uint32_t elf_tls_stack_extra(const elf_tls_t *tls);
int elf_tls_stack_layout(const elf_tls_t *tls, uint32_t floor, uint32_t *top, uint32_t *tp);
void elf_tls_populate(const elf_tls_t *tls, uint32_t tp, uint32_t storage_at_tp);
int elf_tls_clone(const elf_tls_t *src, elf_tls_t *dst);
void elf_tls_free(const elf_tls_t *tls);

/* 自检：正常映像 + 各类畸形/越界映像都必须被正确处置 */
typedef void (*elf_puts_fn)(const char *s);
int elf_selftest(elf_puts_fn out);

#endif
