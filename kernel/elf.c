/*
 * elf.c - ELF32 加载器（步骤 5b）
 *
 * 只支持静态链接的 ET_EXEC（i386，小端）。动态链接要等有 ld.so 和
 * 用户态运行时之后再说——在那之前不实现，也不假装实现。
 */
#include "elf.h"
#include "mem.h"     /* memcpy：内核唯一实现（原 e_memcpy 是第 4 份拷贝） */
#include "paging.h"
#include "pmm.h"
#include "syscall.h"      /* USER_IMAGE_BASE / USER_IMAGE_END */

/* ELF32 结构（packed：按 gABI 布局，不能让编译器插填充） */
typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) elf32_ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} __attribute__((packed)) elf32_phdr_t;

/* gABI 硬约束：ELF32 Ehdr 52 字节、Phdr 32 字节。这两个结构靠 __attribute__
 * ((packed)) 才不会被编译器插填充——谁把这个属性删了（或改成非 packed），
 * sizeof 会变成 56，e_phoff 之后的每个字段都整体错位，而 ELF 校验只看
 * magic/class/type，全部通过，症状是"内核跳进用户程序后立刻 #PF"。
 * 这里把规范尺寸和关键字段偏移钉死，改坏即编译失败。 */
_Static_assert(sizeof(elf32_ehdr_t) == 52, "elf32_ehdr_t must be 52 bytes");
_Static_assert(sizeof(elf32_phdr_t) == 32, "elf32_phdr_t must be 32 bytes");
_Static_assert(__builtin_offsetof(elf32_ehdr_t, e_entry) == 24, "e_entry @24");
_Static_assert(__builtin_offsetof(elf32_ehdr_t, e_phoff) == 28, "e_phoff @28");
_Static_assert(__builtin_offsetof(elf32_ehdr_t, e_phentsize) == 42, "e_phentsize @42");
_Static_assert(__builtin_offsetof(elf32_ehdr_t, e_phnum) == 44, "e_phnum @44");
_Static_assert(__builtin_offsetof(elf32_phdr_t, p_vaddr) == 8, "p_vaddr @8");
_Static_assert(__builtin_offsetof(elf32_phdr_t, p_filesz) == 16, "p_filesz @16");
_Static_assert(__builtin_offsetof(elf32_phdr_t, p_memsz) == 20, "p_memsz @20");
_Static_assert(__builtin_offsetof(elf32_phdr_t, p_flags) == 24, "p_flags @24");

#define ELF_MAX_PHDR 16u
#define PT_DYNAMIC 2u
#define PT_INTERP 3u

/* ---------- 小工具（不依赖 libc） ---------- */
/* memcpy/memset 来自 kernel/mem.h：内核唯一一份实现。这里原来各有一份
 * static 拷贝循环，全仓库一度有 4 份，重复到改语义时必然漏改一处。 */



static uint32_t align_up(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

/* 检查 [start, start+len) 是否完全落在 [lo, hi) 内（防溢出写法） */
static int range_in(uint32_t start, uint32_t len, uint32_t lo, uint32_t hi) {
    if (len == 0) return (start >= lo) && (start < hi);
    if (start < lo) return 0;
    if (hi <= start) return 0;
    if (hi - start < len) return 0;
    return 1;
}

static int image_range(uint32_t start, uint32_t len) {
    return range_in(start, len, USER_IMAGE_BASE, USER_IMAGE_END) ||
           range_in(start, len, USER_IMAGE_WIDE_BASE, USER_IMAGE_WIDE_END);
}

static int input_read(const elf_input_t *in, uint32_t off, void *dst, uint32_t n) {
    if (off > in->size || n > in->size - off) return -1;
    if (!in->linear) return pmm_frames_read(in->frames, off, dst, n);
    memcpy(dst, in->linear + off, n);
    return 0;
}

/* Parse once into bounded kernel storage; neither header table nor file
 * segment is required to be physically contiguous. */
static int elf_parse(const elf_input_t *input, elf32_ehdr_t *eh, elf32_phdr_t *ph,
                     const char **why) {
    #define REJ(m) do { if (why) *why = (m); return -1; } while (0)

    if (!input || (!input->linear && !input->frames)) REJ("null buffer");
    uint32_t size = input->size;
    if (size < sizeof(*eh)) REJ("file smaller than ELF header");
    if (input_read(input, 0, eh, sizeof(*eh)) != 0) REJ("cannot read ELF header");

    /* magic: 0x7F 'E' 'L' 'F' */
    if (!(eh->e_ident[0] == 0x7Fu && eh->e_ident[1] == 'E' &&
          eh->e_ident[2] == 'L' && eh->e_ident[3] == 'F'))
        REJ("bad ELF magic");
    if (eh->e_ident[4] != ELFCLASS32) REJ("not ELFCLASS32");
    if (eh->e_ident[5] != ELFDATA2LSB) REJ("not little-endian");
    if (eh->e_ident[6] != EV_CURRENT) REJ("bad ELF version");
    if (eh->e_type != ET_EXEC) REJ("not ET_EXEC (static executable required)");
    if (eh->e_machine != EM_386) REJ("not EM_386 (i386)");

    /* 入口必须落在用户映像区内——否则等于跳进内核执行 */
    if (!image_range(eh->e_entry, 1u))
        REJ("entry point outside user image area");

    if (eh->e_phentsize != sizeof(elf32_phdr_t)) REJ("bad e_phentsize");
    if (eh->e_phnum == 0) REJ("no program headers");
    if (eh->e_phnum > ELF_MAX_PHDR) REJ("too many program headers");

    /* 程序头表本身必须完整落在文件内 */
    uint32_t pht_bytes = (uint32_t)eh->e_phnum * sizeof(elf32_phdr_t);
    if (!range_in(eh->e_phoff, pht_bytes, 0u, size))
        REJ("program header table outside file");

    /* 逐个 PT_LOAD 做越界/合法性检查（此时还不碰页表） */
    if (input_read(input, eh->e_phoff, ph, pht_bytes) != 0)
        REJ("cannot read program headers");
    uint32_t nload = 0, ntls = 0;
    int exec_entry = 0;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_INTERP || ph[i].p_type == PT_DYNAMIC)
            REJ("dynamic ELF not supported");
        if (ph[i].p_type == PT_TLS) {
            if (++ntls != 1) REJ("multiple PT_TLS headers");
            if (ph[i].p_filesz > ph[i].p_memsz || ph[i].p_memsz > ELF_TLS_MAX)
                REJ("invalid PT_TLS size");
            if (!ph[i].p_memsz) continue; /* GNU ld's empty optional PHDR */
            uint32_t a = ph[i].p_align ? ph[i].p_align : 1u;
            if (a > PAGE_SIZE || (a & (a - 1u)) || (ph[i].p_vaddr & (a - 1u)))
                REJ("unsupported PT_TLS alignment");
            if (!image_range(ph[i].p_vaddr, ph[i].p_memsz))
                REJ("PT_TLS outside user image area");
            if (ph[i].p_filesz &&
                !range_in(ph[i].p_offset, ph[i].p_filesz, 0, size))
                REJ("PT_TLS file range outside file");
            continue;
        }
        if (ph[i].p_type != PT_LOAD) continue;
        if (++nload > ELF_MAX_SEG) REJ("too many PT_LOAD segments");
        if (ph[i].p_memsz == 0) continue;            /* 空段：跳过 */

        if (ph[i].p_filesz > ph[i].p_memsz) REJ("p_filesz > p_memsz");
        if (!image_range(ph[i].p_vaddr, ph[i].p_memsz))
            REJ("segment outside user image area");
        if ((ph[i].p_flags & PF_X) && eh->e_entry >= ph[i].p_vaddr &&
            eh->e_entry - ph[i].p_vaddr < ph[i].p_memsz) exec_entry = 1;
        /* p_filesz=0 的段（纯 .bss）不从文件读任何字节——ld 常把它的
         * p_offset 放到下一页边界（0x1000），可能落在文件长度之外。
         * 装载侧同样只在 filesz!=0 时才拷，所以这里必须同条件校验，
         * 否则会误拒合法的"text + bss 双段"ELF（曾让 exec 全线失败）。 */
        if (ph[i].p_filesz != 0 &&
            !range_in(ph[i].p_offset, ph[i].p_filesz, 0u, size))
            REJ("segment file range outside file");
        /* The loader owns whole pages, even if adjacent ELF byte ranges do
         * not overlap. Reject an image that would replace an earlier PTE. */
        uint32_t start = ph[i].p_vaddr & ~(PAGE_SIZE - 1u);
        uint32_t end = align_up(ph[i].p_vaddr + ph[i].p_memsz, PAGE_SIZE);
        for (uint16_t j = 0; j < i; ++j) {
            if (ph[j].p_type != PT_LOAD || !ph[j].p_memsz) continue;
            uint32_t other = ph[j].p_vaddr & ~(PAGE_SIZE - 1u);
            uint32_t other_end = align_up(ph[j].p_vaddr + ph[j].p_memsz, PAGE_SIZE);
            if (start < other_end && other < end) REJ("overlapping PT_LOAD pages");
        }
    }
    if (nload == 0) REJ("no PT_LOAD segments");
    if (!exec_entry) REJ("entry not in an executable segment");
    return 0;
    #undef REJ
}

int elf_validate(const elf_input_t *input, const char **why) {
    elf32_ehdr_t eh;
    elf32_phdr_t ph[ELF_MAX_PHDR];
    return elf_parse(input, &eh, ph, why);
}

/* ---------- 加载 ---------- */

static uint32_t size_pages(uint32_t size) {
    return (size + PAGE_SIZE - 1u) / PAGE_SIZE;
}

void elf_tls_free(const elf_tls_t *tls) {
    if (tls->phys) pmm_free_pages(tls->phys, size_pages(tls->filesz));
}

int elf_tls_clone(const elf_tls_t *src, elf_tls_t *dst) {
    elf_tls_t copy = *src;
    if (src->phys) {
        copy.phys = pmm_alloc_pages(size_pages(src->filesz));
        if (!copy.phys) return -1;
        memcpy((void *)copy.phys, (const void *)src->phys, src->filesz);
    }
    *dst = copy;
    return 0;
}

static uint32_t stack_tls_align(const elf_tls_t *tls) {
    return tls->align < 4u ? 4u : tls->align;
}

uint32_t elf_tls_stack_extra(const elf_tls_t *tls) {
    if (!tls->span) return 0;
    /* Worst-case TCB/pointer and stack alignment padding; callers allocate pages. */
    return tls->span + stack_tls_align(tls) + 4u + 15u;
}

int elf_tls_stack_layout(const elf_tls_t *tls, uint32_t floor, uint32_t *top, uint32_t *tp) {
    *tp = 0;
    if (!tls->span) return 0;
    if (*top < floor || *top - floor < 4u) return -1;
    uint32_t base = (*top - 4u) & ~(stack_tls_align(tls) - 1u);
    if (base < floor || base - floor < tls->span) return -1;
    uint32_t sp = (base - tls->span) & ~15u;
    if (sp < floor) return -1;
    *tp = base;
    *top = sp;
    return 0;
}

void elf_tls_populate(const elf_tls_t *tls, uint32_t tp, uint32_t storage_at_tp) {
    if (!tp) return;
    uint8_t *block = (uint8_t *)(storage_at_tp - tls->span);
    memset(block, 0, tls->span);
    if (tls->filesz) memcpy(block, (const void *)tls->phys, tls->filesz);
    *(uint32_t *)storage_at_tp = tp; /* i386 local-exec address-of loads %gs:0 */
}

static int map_frames(uint32_t pd, uint32_t va, const pmm_frames_t *frames, uint32_t flags) {
    for (const pmm_frames_t *node = frames; node; node = node->next)
        for (uint32_t i = 0; i < node->count; ++i, va += PAGE_SIZE)
            if (paging_user_map(pd, va, node->phys[i], flags) != 0) return -1;
    return 0;
}

static int copy_segment(const elf_input_t *input, uint32_t off, pmm_frames_t *node,
                        uint32_t skip, uint32_t n) {
    for (; n && node; node = node->next)
        for (uint32_t i = 0; n && i < node->count; ++i) {
            uint32_t take = PAGE_SIZE - skip;
            if (take > n) take = n;
            if (input_read(input, off, pmm_pointer(node->phys[i] + skip), take) != 0) return -1;
            off += take;
            n -= take;
            skip = 0;
        }
    return n ? -1 : 0;
}

/* PT_LOAD file ranges can alias one another or the TLS initializer even
 * when their virtual ranges are disjoint. Only take exclusive file pages
 * after validating and copying the entire program header table. */
static int can_take_segment(const elf32_phdr_t *ph, uint16_t count, uint16_t i) {
    const elf32_phdr_t *p = &ph[i];
    if (!p->p_filesz || p->p_filesz != p->p_memsz ||
        (p->p_offset ^ p->p_vaddr) & (PAGE_SIZE - 1u)) return 0;
    uint32_t first = p->p_offset / PAGE_SIZE;
    uint32_t last = (p->p_offset + p->p_filesz - 1u) / PAGE_SIZE;
    for (uint16_t j = 0; j < count; ++j) {
        if (i == j || (ph[j].p_type != PT_LOAD && ph[j].p_type != PT_TLS) ||
            !ph[j].p_memsz || !ph[j].p_filesz) continue;
        if (ph[j].p_offset / PAGE_SIZE <= last &&
            (ph[j].p_offset + ph[j].p_filesz - 1u) / PAGE_SIZE >= first) return 0;
    }
    return 1;
}

static int load_image(const elf_input_t *input, pmm_frames_t *snapshot,
                      uint32_t pd, elf_image_t *img, const char **why) {
    #define FAIL(m) do { if (why) *why = (m); elf_release(img); return -1; } while (0)

    if (img == 0) { if (why) *why = "null image"; return -1; }
    img->nseg = 0;
    img->entry = 0;
    img->brk = 0;
    img->tls = (elf_tls_t){0};

    elf32_ehdr_t eh;
    elf32_phdr_t ph[ELF_MAX_PHDR];
    if (elf_parse(input, &eh, ph, why) != 0) return -1;

    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_memsz == 0) continue;

        uint32_t va_start = ph[i].p_vaddr & ~(PMM_PAGE_SIZE - 1u);
        uint32_t va_end   = align_up(ph[i].p_vaddr + ph[i].p_memsz, PMM_PAGE_SIZE);
        uint32_t pages    = (va_end - va_start) / PMM_PAGE_SIZE;

        if (img->nseg >= ELF_MAX_SEG) FAIL("segment table overflow");

        int take = snapshot && can_take_segment(ph, eh.e_phnum, i);
        pmm_frames_t *frames = take
            ? pmm_frames_take(snapshot, ph[i].p_offset / PAGE_SIZE, pages)
            : pmm_frames_alloc(pages, 0);
        if (!frames) FAIL("out of physical pages");

        uint32_t flags = ph[i].p_flags & PF_W ? PTE_RW : 0;
        img->seg[img->nseg].va    = va_start;
        img->seg[img->nseg].pages = pages;
        img->seg[img->nseg].frames = frames;
        img->seg[img->nseg].flags = flags;
        img->nseg++;

        uint32_t prefix = ph[i].p_vaddr - va_start;
        if (take) {
            /* Discard adjacent file bytes just as a zeroed private copy
             * would, including when both edges are in the same page. */
            uint32_t end = (prefix + ph[i].p_filesz) % PAGE_SIZE;
            if (prefix) memset(pmm_pointer(frames->phys[0]), 0, prefix);
            if (end) memset(pmm_pointer(pmm_frames_phys_at(frames, pages - 1u) + end),
                            0, PAGE_SIZE - end);
        } else if (copy_segment(input, ph[i].p_offset, frames, prefix, ph[i].p_filesz) != 0) {
            FAIL("cannot read ELF segment");
        }
        if (map_frames(pd, va_start, frames, flags) != 0)
            FAIL("ELF mapping conflict or no page table");

        uint32_t seg_end = ph[i].p_vaddr + ph[i].p_memsz;
        if (seg_end > img->brk) img->brk = align_up(seg_end, PMM_PAGE_SIZE);
    }

    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_TLS || !ph[i].p_memsz) continue;
        uint32_t align = ph[i].p_align ? ph[i].p_align : 1u;
        uint32_t filesz = ph[i].p_filesz;
        uint32_t phys = 0;
        /* The file's PT_LOAD copy may be writable; never use it as the
         * source for new workers. Keep the original file bytes in ring 0. */
        if (filesz) {
            phys = pmm_alloc_pages(size_pages(filesz));
            if (!phys) FAIL("out of physical pages for TLS template");
            if (input_read(input, ph[i].p_offset, (void *)phys, filesz) != 0) {
                pmm_free_pages(phys, size_pages(filesz));
                FAIL("cannot read TLS template");
            }
        }
        img->tls = (elf_tls_t){phys, filesz, align_up(ph[i].p_memsz, align), align};
        break;
    }
    img->entry = eh.e_entry;
    return 0;
    #undef FAIL
}

int elf_load(const elf_input_t *input, uint32_t pd, elf_image_t *img, const char **why) {
    return load_image(input, 0, pd, img, why);
}

int elf_load_staged(pmm_frames_t *frames, uint32_t size, uint32_t pd, elf_image_t *img,
                    const char **why) {
    const elf_input_t input = {.frames = frames, .size = size};
    return load_image(&input, frames, pd, img, why);
}

void elf_release(elf_image_t *img) {
    elf_tls_free(&img->tls);
    img->tls = (elf_tls_t){0};
    for (uint32_t s = 0; s < img->nseg; s++)
        pmm_frames_release(img->seg[s].frames);
    img->nseg = 0;
}

int elf_clone(const elf_image_t *src, uint32_t parent_pd, uint32_t pd, elf_image_t *dst) {
    dst->entry = src->entry;
    dst->brk = src->brk;
    dst->nseg = 0;
    dst->tls = (elf_tls_t){0};
    for (uint32_t i = 0; i < src->nseg; ++i) {
        pmm_frames_t *frames = pmm_frames_alloc(src->seg[i].pages, src->seg[i].frames);
        if (!frames) goto fail;
        dst->seg[i] = src->seg[i];
        dst->seg[i].frames = frames;
        ++dst->nseg;
        uint32_t va = dst->seg[i].va;
        for (const pmm_frames_t *node = frames; node; node = node->next)
            for (uint32_t j = 0; j < node->count; ++j, va += PAGE_SIZE) {
                uint32_t flags;
                if (paging_query_pd(parent_pd, va, 0, &flags) || !(flags & PTE_US) ||
                    paging_user_map(pd, va, node->phys[j], flags & src->seg[i].flags & PTE_RW))
                    goto fail;
            }
    }
    if (elf_tls_clone(&src->tls, &dst->tls) != 0) goto fail;
    return 0;
fail:
    elf_release(dst);
    return -1;
}

/* ---------- 自检 ---------- */

static void eputs_num(elf_puts_fn out, uint32_t v) {
    char s[12];
    int n = 0;
    if (v == 0) s[n++] = '0';
    while (v) { s[n++] = (char)('0' + v % 10u); v /= 10u; }
    while (n) { char c = s[--n]; char t[2] = { c, 0 }; out(t); }
}

/*
 * 自检要覆盖的是"拒绝"路径：畸形 ELF 必须在 elf_validate 阶段就被挡下，
 * 且不能碰页表（用 pmm_used_pages 前后一致来证明没有页泄漏）。
 */
/* 静默输出：开机自检路径用，丢弃所有文案 */
static void elf_null_puts(const char *s) { (void)s; }

int elf_selftest(elf_puts_fn out) {
    /* out==NULL：静默模式（开机自检用），只跑断言不打印 */
    if (!out) { out = elf_null_puts; }
    int fail = 0;

    out("elf self-test:\n");

    /* 构造一个最小合法 ELF：1 个 PT_LOAD，代码段在 0x400000 */
    static uint8_t good[sizeof(elf32_ehdr_t) + sizeof(elf32_phdr_t) + 16];
    memset(good, 0, sizeof(good));
    const elf_input_t input = {sizeof(good), good, 0};
    elf32_ehdr_t *eh = (elf32_ehdr_t *)good;
    good[0] = 0x7F; good[1] = 'E'; good[2] = 'L'; good[3] = 'F';
    good[4] = ELFCLASS32; good[5] = ELFDATA2LSB; good[6] = EV_CURRENT;
    eh->e_type = ET_EXEC;
    eh->e_machine = EM_386;
    eh->e_version = EV_CURRENT;
    eh->e_entry = USER_IMAGE_BASE;
    eh->e_phoff = sizeof(elf32_ehdr_t);
    eh->e_phentsize = sizeof(elf32_phdr_t);
    eh->e_phnum = 1;
    elf32_phdr_t *ph = (elf32_phdr_t *)(good + sizeof(elf32_ehdr_t));
    ph->p_type = PT_LOAD;
    ph->p_offset = sizeof(elf32_ehdr_t) + sizeof(elf32_phdr_t);
    ph->p_vaddr = USER_IMAGE_BASE;
    ph->p_filesz = 4;
    ph->p_memsz = 4;
    ph->p_flags = PF_R | PF_X;

    const char *why = 0;
    int ok = (elf_validate(&input, &why) == 0);
    out("  valid ELF accepted: ");
    out(ok ? "yes [OK]\n" : "NO [FAIL] ");
    if (!ok) { out(why ? why : "?"); out("\n"); fail++; }

    /* --- 以下都必须是"拒绝"，且不得泄漏页 --- */
    struct { const char *name; uint32_t off; uint8_t val; } bad[] = {
        { "bad magic",        0, 0x00 },
        { "bad class",        4, 2    },
        { "bad endianness",   5, 2    },
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint8_t old = good[bad[i].off];
        good[bad[i].off] = bad[i].val;
        uint32_t used_before = pmm_used_pages();
        ok = (elf_validate(&input, &why) != 0);
        ok = ok && (pmm_used_pages() == used_before);   /* 校验阶段不得动页 */
        out("  reject "); out(bad[i].name); out(": ");
        out(ok ? "yes [OK]\n" : "NO [FAIL]\n");
        if (!ok) fail++;
        good[bad[i].off] = old;
    }

    /* 入口指向内核空间（0x00100000 = .bss.hi）必须拒绝 */
    {
        uint32_t old_entry = eh->e_entry;
        eh->e_entry = 0x00100000u;
        ok = (elf_validate(&input, &why) != 0);
        out("  reject entry into kernel: ");
        out(ok ? "yes [OK]\n" : "NO [FAIL]\n");
        if (!ok) fail++;
        eh->e_entry = old_entry;
    }

    /* 段伸到用户区之外必须拒绝 */
    {
        uint32_t old_memsz = ph->p_memsz;
        ph->p_memsz = 0x10000000u;                     /* 256MB，远超映像区 */
        ok = (elf_validate(&input, &why) != 0);
        out("  reject oversized segment: ");
        out(ok ? "yes [OK]\n" : "NO [FAIL]\n");
        if (!ok) fail++;
        ph->p_memsz = old_memsz;
    }

    /* 文件范围越界（p_offset+filesz 超出文件大小）必须拒绝 */
    {
        uint32_t old_off = ph->p_offset, old_fsz = ph->p_filesz;
        ph->p_offset = 0xFFFFF000u;
        ph->p_filesz = 0x2000u;
        ok = (elf_validate(&input, &why) != 0);
        out("  reject segment past EOF: ");
        out(ok ? "yes [OK]\n" : "NO [FAIL]\n");
        if (!ok) fail++;
        ph->p_offset = old_off; ph->p_filesz = old_fsz;
    }

    /* 真加载一次：成功 + 内容正确 + 卸载后页全部归还 */
    {
        uint32_t used_before = pmm_used_pages();
        elf_image_t img;
        /* 把 4 字节 payload 写成一个可识别的立即数（0x90 0x90 0xEB 0xFE = nop;nop;jmp .） */
        uint8_t *payload = good + sizeof(elf32_ehdr_t) + sizeof(elf32_phdr_t);
        payload[0] = 0x90; payload[1] = 0x90; payload[2] = 0xEB; payload[3] = 0xFE;
        uint32_t pd = paging_user_create();
        ok = pd && elf_load(&input, pd, &img, &why) == 0;
        out("  load: ");
        out(ok ? "[OK]\n" : "[FAIL] ");
        if (!ok) { out(why ? why : "?"); out("\n"); fail++; }
        if (ok) {
            /* 段只读（PF_W 未置）-> W^X：读可以，写应被拒 */
            volatile uint8_t *code = pmm_pointer(pmm_frames_phys_at(img.seg[0].frames, 0));
            out("  payload at entry: ");
            out((code[0] == 0x90 && code[2] == 0xEB) ? "readback OK\n" : "readback FAIL\n");
            if (!(code[0] == 0x90 && code[2] == 0xEB)) fail++;

            uint32_t phys = 0, flags = 0;
            int q = paging_query_pd(pd, USER_IMAGE_BASE, &phys, &flags);
            int ro = (q == 0) && ((flags & PTE_RW) == 0u) && ((flags & PTE_US) != 0u);
            out("  W^X (text not writable): ");
            out(ro ? "yes [OK]\n" : "NO [FAIL]\n");
            if (!ro) fail++;

            paging_user_destroy(pd);
            pd = 0;
            elf_release(&img);
            out("  unload returns pages: ");
            out((pmm_used_pages() == used_before) ? "yes [OK]\n" : "NO [FAIL]\n");
            if (pmm_used_pages() != used_before) {
                out("  leaked "); eputs_num(out, pmm_used_pages() - used_before);
                out(" page(s)\n");
                fail++;
            }
        }
        paging_user_destroy(pd);
    }

    out(fail == 0 ? "  result: PASS\n" : "  result: FAIL\n");
    return fail;
}
