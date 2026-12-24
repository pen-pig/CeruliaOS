/*
 * exec.c - 从文件系统装载并运行用户程序（步骤 5d 装载 / 步骤 6c 进程化）
 *
 * 步骤 6c 起，exec 不再是"借 shell 的栈和地址空间同步跑一段"：
 *   1) 读文件 + ELF 校验（不可信输入，全部在装载前拦下）
 *   2) 为进程建独立页目录，按需添加私有 ELF 和栈页表
 *   3) 装载 ELF、分配并清零用户栈、按 System V i386 压 argc/argv
 *   4) task_create_process()：登记成一个可抢占的用户进程（ring3 出场帧）
 *   5) exec_file() 阻塞等待它结束（wait 语义），返回退出码
 *
 * ELF 和栈通过内核物理直映别名初始化，页表只写入未发布的新页目录。
 * 不临时借用内核 PDE，也不在整个文件载入阶段关闭中断。
 *
 * 安全要点：
 *   - ELF 是**不可信输入**。所有越界检查都在 elf.c，这里不重复信任它。
 *   - 用户栈整块清零后才交出去：页刚从 pmm 出来，内容是上一个使用者的
 *     残留（可能是内核数据），直接给用户等于信息泄漏。
 *   - argv 字符串与指针数组都放在用户栈上，且必须落在已映射的栈页内。
 *     用户程序传进来的指针由内核解引用前还要再过一次 user_range_ok。
 */
#include "exec.h"
#include "webipc.h"
#include "fpu.h"
#include "mem.h"       /* memset：内核唯一实现 */
#include "elf.h"
#include "fs.h"
#include "sysvol.h"
#include "paging.h"
#include "pmm.h"
#include "syscall.h"
#include "task.h"
#include "panic.h"
#include "irqflags.h"

/* ---------- 小工具（不依赖 libc） ---------- */
static uint32_t x_strlen(const char *s) {
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

/*
 * 把一段字符串压到用户栈上（向低地址生长），返回新的栈顶。
 * 返回 0 表示会越过栈底 floor —— 调用方必须据此放弃并回滚：
 * 越过 floor 就是写到未映射的地址，内核当场 #PF。
 */
static uint32_t ustack_push_str(uint32_t sp, uint32_t floor, uint32_t sphys,
                                const char *s, uint32_t len) {
    if (len + 1u > sp - floor) return 0;
    sp -= len + 1u;
    char *d = (char *)(sphys + sp - floor);
    for (uint32_t i = 0; i < len; i++) d[i] = s[i];
    d[len] = '\0';
    return sp;
}

/* ---------- 主体 ---------- */

static void spawn_teardown(uint32_t pd, elf_image_t *img, uint32_t sphys, uint32_t pages) {
    paging_user_destroy(pd);
    elf_release(img);
    if (sphys) pmm_free_pages(sphys, pages);
}

static int image_covers_stack(const elf_image_t *img, uint32_t base) {
    for (uint32_t i = 0; i < img->nseg; ++i)
        if (img->seg[i].va < USER_STACK_TOP &&
            img->seg[i].va + img->seg[i].pages * PAGE_SIZE > base) return 1;
    return 0;
}

typedef struct {
    elf_input_t input;
    uint32_t linear_phys;
    pmm_frames_t *frames;
} exec_source_t;

static void release_source(exec_source_t *source) {
    if (source->frames) pmm_frames_release(source->frames);
    if (source->linear_phys)
        pmm_free_pages(source->linear_phys, (source->input.size - 1u) / PAGE_SIZE + 1u);
}

static int stage_sink(void *ctx, uint32_t offset, const uint8_t *bytes, uint32_t n) {
    return pmm_frames_write(ctx, offset, bytes, n);
}

/* Hold the filesystem lock from sizing through reading the snapshot. ELF
 * validation/mapping uses only the snapshot and need not hold the lock. */
static int stage_disk(const char *path, int from_sysvol, exec_source_t *source,
                      const char **why) {
    #define STAGE_FAIL(n, msg) do { *why = (msg); return (n); } while (0)
    if (!from_sysvol && !fs_ready()) STAGE_FAIL(-1, "no filesystem mounted");
    uint32_t size = from_sysvol ? sysvol_size(path) : fs_get_file_size(path);
    if (!size) STAGE_FAIL(-2, "file not found or empty");
    if (!from_sysvol && fs_check_exec(path) != 0) STAGE_FAIL(-2, "execute permission denied");
    if (size > 0x7fffffffu) STAGE_FAIL(-3, "file size cannot be represented by read");

    uint32_t pages = (size - 1u) / PAGE_SIZE + 1u;
    source->input.size = size;
    int got;
    if (!from_sysvol && fs_has_file_sink()) {
        source->frames = pmm_frames_alloc(pages, 0);
        if (!source->frames) STAGE_FAIL(-3, "out of pages for ELF input");
        source->input.frames = source->frames;
        got = fs_read_file_into(path, size, stage_sink, source->frames);
    } else {
        source->linear_phys = pmm_alloc_pages(pages);
        if (!source->linear_phys) STAGE_FAIL(-3, "out of contiguous pages for ELF input");
        uint8_t *buf = (uint8_t *)source->linear_phys;
        source->input.linear = buf;
        got = from_sysvol ? sysvol_read(path, buf, size) : fs_read_file(path, buf, size);
    }
    if (got != (int)size) STAGE_FAIL(-2, "read failed");
    return 0;
    #undef STAGE_FAIL
}

/*
 * 装载并切入 ring3，但**不等待**子进程结束。成功返回 0 并把子进程
 * pid 写入 *out_pid；失败返回 exec_file 同款负值（*out_pid 未定义）。
 *
 * 抽出来的"spawn"部分被 exec_file（前台阻塞）和 exec_file_bg（后台）
 * 共用：前者在它之后 task_wait_pid，后者直接返回让 shell 去管。
 */
extern const uint8_t webjs_elf_start[],webjs_elf_end[];
static int exec_spawn(const char *name, const char *args, uint32_t argv_len,
                      const runtime_spawn_fd_t *map, uint32_t map_count,
                      const char **why, int *out_pid, web_ipc *web) {
    #define FAIL(v, m) do { if (why) *why = (m); return (v); } while (0)

    if (name == 0 || name[0] == '\0') FAIL(-1, "missing file name");

    /* 系统程序在 /bin（内核内置只读卷）：先查它，命中就与磁盘是否挂载、
     * 是否被 format 无关。解析失败再回落到数据盘上的同名文件。 */
    char syspath[64];
    const char *src = name;
    int from_sysvol = 0;
    if (!web&&sysvol_resolve_bin(name, syspath, sizeof(syspath)) == 0) {
        src = syspath;
        from_sysvol = 1;
    }

    exec_source_t source = {0};
    const char *ewhy = 0;
    if (web) {
        source.input.size = (uint32_t)(webjs_elf_end - webjs_elf_start);
        source.input.linear = webjs_elf_start;
    } else {
        if (!from_sysvol) fs_operation_lock();
        int rc = stage_disk(src, from_sysvol, &source, &ewhy);
        if (!from_sysvol) fs_operation_unlock();
        if (rc != 0) {
            release_source(&source);
            FAIL(rc, ewhy);
        }
    }

    uint32_t pd_phys = paging_user_create();
    if (!pd_phys) {
        release_source(&source);
        FAIL(-4, "out of pages for process address space");
    }
    /* ---- 2) 装载 ELF（映射 + 拷贝 + 清 bss + W^X） ---- */
    elf_image_t img;
    ewhy = 0;
    int load_rc = source.frames
        ? elf_load_staged(source.frames, source.input.size, pd_phys, &img, &ewhy)
        : elf_load(&source.input, pd_phys, &img, &ewhy);
    release_source(&source);
    if (load_rc != 0) {
        paging_user_destroy(pd_phys);
        if (why) *why = (ewhy ? ewhy : "ELF load failed");
        return -4;
    }

    /* ---- 3) 用户栈：连续物理页，整块清零后才交出去 ---- */
    /* The compiler in the wide-image ABI uses large native stack frames.
     * Keep compact utilities on their original small stack. Match the
     * validated entry address, not a filename or filesystem origin. */
    const uint32_t stack_pages = img.entry >= USER_IMAGE_WIDE_BASE
        ? USER_WIDE_STACK_PAGES : (web ? 32u : USER_STACK_PAGES);
    const uint32_t extra = elf_tls_stack_extra(&img.tls);
    const uint32_t pages = stack_pages + (extra + PAGE_SIZE - 1u) / PAGE_SIZE;
    const uint32_t stack_base = USER_STACK_TOP - pages * PMM_PAGE_SIZE;
    uint32_t sp = USER_STACK_TOP, tls_tp;
    if (image_covers_stack(&img, stack_base) ||
        elf_tls_stack_layout(&img.tls, stack_base + stack_pages * PAGE_SIZE, &sp, &tls_tp) != 0) {
        spawn_teardown(pd_phys, &img, 0, 0);
        FAIL(-5, "ELF image overlaps user stack/TLS");
    }

    uint32_t sphys = pmm_alloc_pages(pages);
    if (sphys == 0) {
        spawn_teardown(pd_phys, &img, 0, 0);
        FAIL(-5, "out of physical pages for user stack");
    }
    for (uint32_t k = 0; k < pages; k++) {
        if (paging_user_map(pd_phys, stack_base + k * PAGE_SIZE,
                            sphys + k * PAGE_SIZE, PTE_RW) != 0) {
            spawn_teardown(pd_phys, &img, sphys, pages);
            FAIL(-5, "user stack mapping failed");
        }
    }
    memset((void *)sphys, 0, pages * PAGE_SIZE);
    if (tls_tp) elf_tls_populate(&img.tls, tls_tp, sphys + tls_tp - stack_base);

    /* ---- 4) argc / argv：argv[0] 是程序名，其后是命令行参数 ---- */
    uint32_t uargv[RUNTIME_SPAWN_ARG_MAX];
    int argc = 0;
    const char *fail_argv = 0;

    if (argv_len) {
        for (uint32_t offset = 0; offset < argv_len; ) {
            const char *arg = args + offset;
            uint32_t len = x_strlen(arg);
            sp = ustack_push_str(sp, stack_base, sphys, arg, len);
            if (!sp) {
                fail_argv = "argument vector does not fit in user stack";
                break;
            }
            uargv[argc++] = sp;
            offset += len + 1u;
        }
    } else {
        sp = ustack_push_str(sp, stack_base, sphys, name, x_strlen(name));
        if (!sp) fail_argv = "argument list does not fit in user stack";
        else uargv[argc++] = sp;
    }

    if (!argv_len && fail_argv == 0 && args != 0) {
        const char *p = args;
        while (*p != '\0' && argc < EXEC_MAX_ARGV) {
            while (*p == ' ') p++;
            if (*p == '\0') break;
            const char *tok = p;
            while (*p != '\0' && *p != ' ') p++;
            sp = ustack_push_str(sp, stack_base, sphys, tok, (uint32_t)(p - tok));
            if (sp == 0) {
                fail_argv = "argument list does not fit in user stack";
                break;
            }
            uargv[argc++] = sp;
        }
    }

    if (fail_argv == 0) {
        sp &= ~3u;                                    /* 指针数组 4 字节对齐 */
        /* argc 本身还要写在 argv_base-4 处，故下界要多留 4 字节，
         * 否则 argc 会写到栈底以下的未映射页，内核当场 #PF。 */
        uint32_t argv_base = sp - (uint32_t)(argc + 1) * 4u;
        if (argv_base < stack_base + 4u || argv_base > USER_STACK_TOP)
            fail_argv = "argument list does not fit in user stack";
        else {
            uint32_t *argv_store = (uint32_t *)(sphys + argv_base - stack_base);
            for (int i = 0; i < argc; i++)
                argv_store[i] = uargv[i];
            argv_store[argc] = 0u;
            sp = argv_base - 4u;
            argv_store[-1] = (uint32_t)argc;                      /* esp -> argc */
        }
    }

    if (fail_argv != 0) {
        spawn_teardown(pd_phys, &img, sphys, pages);
        FAIL(-5, fail_argv);
    }

    /* ---- 5) 登记成用户进程，把回收账目交给它 ---- */
    uint32_t irq = irq_save_disable();
    int pid = task_create_process(name, img.entry, sp, pd_phys, tls_tp);
    if (pid < 0) {
        irq_restore(irq);
        spawn_teardown(pd_phys, &img, sphys, pages);
        FAIL(-4, "out of process slots");
    }
    task_t *tp = task_find(pid);
    if (tp != 0) {
        tp->img = img;                    /* 段物理页记账：退出时按账回收 */
        tp->user_stack_phys = sphys;
        tp->user_stack_pages = pages;
        tp->web = web;
        const task_t *parent = task_current();
        for (uint32_t i = 0; i < map_count; ++i) {
            fd_inherit_ipc(&tp->fds, map[i].child_fd, &parent->fds, map[i].source_fd);
            if (tp->fds.fds[map[i].child_fd].type == FD_TYPE_LOCAL_STREAM)
                tp->fds.fds[map[i].child_fd].append = 0;
        }
    }

    /* Publish directly into the caller's kernel slot before the child can
     * run, including the desktop's process authorization slot. */
    *out_pid = pid;
    irq_restore(irq);
    return 0;

    #undef FAIL
}

int exec_file(const char *name, const char *args, const char **why) {
    int pid;
    int rc = exec_spawn(name, args, 0, 0, 0, why, &pid, 0);
    if (rc < 0) return rc;
    /* ---- 7) 阻塞等待子进程结束（wait 语义），返回它的退出码 ---- */
    panic_set_context(name);
    int code = task_wait_pid(pid);
    panic_set_context("shell");
    return code;
}

int exec_file_bg(const char *name, const char *args, int *out_pid) {
    /* 后台启动：spawn 完立刻把 pid 交回调用方，不阻塞。
     * why 仅内部用于失败诊断，调用方通常忽略。 */
    const char *why = 0;
    return exec_spawn(name, args, 0, 0, 0, &why, out_pid, 0);
}

int exec_file_vector(const char *name, const char *argv_bytes,
                     uint32_t argv_len, const runtime_spawn_fd_t *map,
                     uint32_t map_count, int *out_pid) {
    if (!name || name[0] != '/' || !name[1] || !out_pid || !argv_bytes ||
        !argv_len || argv_len > RUNTIME_SPAWN_ARG_BYTES ||
        !argv_bytes[0] || argv_bytes[argv_len - 1] != '\0') return -1;
    uint32_t argc = 0;
    for (uint32_t i = 0; i < argv_len; ++i)
        if (argv_bytes[i] == '\0' && ++argc > RUNTIME_SPAWN_ARG_MAX) return -1;
    const task_t *parent = task_current();
    if (map_count > RUNTIME_SPAWN_MAP_MAX ||
        (map_count && (!map || !parent || !parent->is_user || parent->thread_owner))) return -1;
    for (uint32_t i = 0; i < map_count; ++i) {
        if (map[i].child_fd < 3 || map[i].child_fd >= MAX_OPEN_FDS ||
            !fd_is_ipc(&parent->fds, map[i].source_fd)) return -1;
        for (uint32_t j = 0; j < i; ++j)
            if (map[j].child_fd == map[i].child_fd) return -1;
    }
    return exec_spawn(name, argv_bytes, argv_len, map, map_count, 0, out_pid, 0);
}

int exec_webjs(web_ipc *ipc,int *out_pid){
    if(!ipc||!out_pid||!fpu_available())return -1;
    return exec_spawn("web-js", "", 0, 0, 0, 0, out_pid, ipc);
}
