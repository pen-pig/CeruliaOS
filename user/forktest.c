/*
 * user/forktest.c - fork / waitpid 的用户态验证程序（用户态生态 ②）
 *
 * 为什么需要它：fork 的正确性没法在内核里自检——fork 要求父进程是
 * 真正的用户进程（is_user + 独立页目录），而 utest 那种内建路径跑在
 * task 0 上，没有独立地址空间，fork 只会返回 -1。所以必须从盘上 exec
 * 一个真 ELF 来验证。
 *
 * 验证点：
 *   1) 父进程拿到子 pid（>0），子进程拿到 0
 *   2) 子进程有自己独立的地址空间（改自己的全局变量，父进程看不到）
 *   3) waitpid 能阻塞等到子进程并取回退出码
 *
 * 已改为复用 user/libc.h 的 fork/waitpid/puts/putdec/strlen，输出不变。
 */
#include "libc.h"
#include "runtime_abi.h"

/* 放在 .data：子进程写它，父进程读它。两边值不同才说明地址空间真的独立 */
static int g_shared_probe = 100;

static int test_transfer_rights(void) {
    int stream[2], data[2];
    if (syscall(SYS_LOCAL_STREAM_PAIR, (int)stream, 0, 0) || pipe(data)) return 18;
    int backing = syscall(SYS_VM_ALLOC, 4096, RUNTIME_VM_SHARED, 0);
    if (backing <= 0) return 22;
    *(volatile unsigned int *)backing = 0x23ab7412u;
    int share = syscall(SYS_VM_SHARE_EXPORT, backing, 4096, RUNTIME_VM_READ_ONLY);
    if (share < 0) return 23;
    static const char path[] = "/bin/forktest.elf";
    static const char args[] = "spawned-forktest\0spawn-rights";
    runtime_spawn_request_t start = {
        .argv_addr = (unsigned int)args, .argv_bytes = sizeof(args), .map_count = 1,
        .map = {{(unsigned int)stream[1], 12}},
    };
    int pid = syscall(SYS_PROCESS_SPAWN_PIPE, (int)path, (int)&start, 0);
    if (pid <= 0) return 19;
    close(stream[1]);
    char marker = 'd';
    runtime_stream_msg_t msg = {
        .data_addr = (unsigned int)&marker, .data_bytes = 1, .fd_count = 1,
        .fds = {(unsigned int)stream[0]},
    };
    /* Reject sending a local stream itself: queues cannot form ref cycles. */
    if (syscall(SYS_LOCAL_STREAM_SEND_RIGHTS, stream[0], (int)&msg, 0) >= 0) return 20;
    msg.fds[0] = (unsigned int)data[0];
    msg.fds[1] = (unsigned int)share;
    msg.fd_count = 2;
    int sent = syscall(SYS_LOCAL_STREAM_SEND_RIGHTS, stream[0], (int)&msg, 0);
    close(data[0]);
    close(share);
    int released = syscall(SYS_VM_RELEASE, backing, 0, 0);
    int written = write(data[1], "P", 1);
    close(data[1]);
    close(stream[0]);
    int status = -1;
    int waited = waitpid(pid, &status, 0);
    if (sent != 1 || written != 1 || released || waited != pid || status != 44) return 21;
    puts("spawn transferred pipe rights ok\n");
    puts("spawn transferred readonly shared memory ok\n");
    return 0;
}

static int test_local_stream(void) {
    int endpoints[2] = {-1, -1};
    if (!(syscall(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_LOCAL_STREAM) ||
        syscall(SYS_LOCAL_STREAM_PAIR, (int)endpoints, RUNTIME_STREAM_NONBLOCK, 0)) return 11;
    const int a = endpoints[0], b = endpoints[1];
    char value;
    if (syscall(SYS_LOCAL_STREAM_READY, a, 0, 0) !=
            (RUNTIME_STREAM_WRITABLE | RUNTIME_STREAM_DUPLEX) ||
        read(a, &value, 1) != RUNTIME_STREAM_AGAIN) return 12;
    if (write(a, "a", 1) != 1 || write(b, "b", 1) != 1 ||
        read(a, &value, 1) != 1 || value != 'b' ||
        !(syscall(SYS_LOCAL_STREAM_READY, b, 0, 0) & RUNTIME_STREAM_READABLE)) return 13;
    if (close(a) || !(syscall(SYS_LOCAL_STREAM_READY, b, 0, 0) & RUNTIME_STREAM_HANGUP) ||
        read(b, &value, 1) != 1 || value != 'a' || read(b, &value, 1) != 0 ||
        write(b, "x", 1) != RUNTIME_STREAM_BROKEN_PIPE || close(b)) return 14;

    static const char path[] = "/bin/forktest.elf";
    static const char args[] = "spawned-forktest\0spawn-stream";
    if (syscall(SYS_LOCAL_STREAM_PAIR, (int)endpoints, 0, 0)) return 15;
    runtime_spawn_request_t request = {
        .argv_addr = (unsigned int)args, .argv_bytes = sizeof(args), .map_count = 1,
        .map = {{(unsigned int)endpoints[1], 12}},
    };
    int pid = syscall(SYS_PROCESS_SPAWN_PIPE, (int)path, (int)&request, 0);
    if (pid <= 0) return 16;
    close(endpoints[1]);
    int sent = write(endpoints[0], "p", 1);
    int got = read(endpoints[0], &value, 1);
    char trailing;
    int eof = read(endpoints[0], &trailing, 1);
    close(endpoints[0]);
    int status = -1;
    int waited = waitpid(pid, &status, 0);
    if (sent != 1 || got != 1 || value != 'q' || eof ||
        waited != pid || status != 42) return 17;
    puts("spawn local stream ok\n");
    return 0;
}

static int check_cpu_time(void) {
    runtime_cpu_time_t a = {0}, b = {0};
    unsigned long long start = 0, now = 0;
    if (syscall(SYS_CPU_TIME, 0, 0, 0) != -1 ||
        syscall(SYS_CPU_TIME, (int)&a, 1, 0) != -1 ||
        syscall(SYS_CPU_TIME, (int)&a, 0, 0) ||
        syscall(SYS_MONOTONIC_MS, (int)&start, 0, 0)) return 58;
    do {
        for (unsigned i = 0; i < 100000u; ++i) __asm__ volatile("" ::: "memory");
        if (syscall(SYS_MONOTONIC_MS, (int)&now, 0, 0)) return 59;
    } while (now - start < 500);
    if (syscall(SYS_CPU_TIME, (int)&b, 0, 0) ||
        b.user_ms <= a.user_ms || b.kernel_ms < a.kernel_ms ||
        b.idle_ms < a.idle_ms) return 60;
    unsigned long long samples = (b.user_ms - a.user_ms) +
        (b.kernel_ms - a.kernel_ms) + (b.idle_ms - a.idle_ms);
    if (samples < 499) return 61;
    puts("native CPU sampling and validation ok\n");
    return 0;
}

static int check_session_activity(void) {
    runtime_session_activity_t a = {0}, b = {0};
    unsigned long long start = 0, now = 0;
    if (syscall(SYS_SESSION_ACTIVITY, 0, 0, 0) != -1 ||
        syscall(SYS_SESSION_ACTIVITY, (int)&a, 1, 0) != -1 ||
        syscall(SYS_SESSION_ACTIVITY, (int)&a, 0, 0) || a.locked || a.reserved ||
        syscall(SYS_MONOTONIC_MS, (int)&start, 0, 0)) return 55;
    do {
        syscall(SYS_THREAD_YIELD, 0, 0, 0);
        if (syscall(SYS_MONOTONIC_MS, (int)&now, 0, 0)) return 56;
    } while (now - start < 650);
    if (syscall(SYS_SESSION_ACTIVITY, (int)&b, 0, 0) || b.locked || b.reserved ||
        b.idle_ms < a.idle_ms + 500) return 57;
    puts("session activity monotonic and validated\n");
    return 0;
}

static const char claim_a[] = "/claimtest";
static const char claim_b[] = "/claimalt";

static int check_directory_claims(void) {
    static const char exe[] = "/bin/forktest.elf";
    static const char check[] = "forktest\0claim-busy";
    static const char acquire[] = "forktest\0claim-exit";
    static const char fault[] = "forktest\0claim-fault";
    if (syscall(SYS_CREATE_DIR, (int)claim_a, 0, 0) ||
        syscall(SYS_CREATE_DIR, (int)claim_b, 0, 0)) return 45;
    if (syscall(SYS_DIRECTORY_CLAIM, (int)"/bin", 0, 0) >= 0 ||
        syscall(SYS_DIRECTORY_CLAIM, (int)claim_a, 0, 0) ||
        syscall(SYS_DIRECTORY_CLAIM, (int)claim_a, 0, 0) ||
        syscall(SYS_DIRECTORY_CLAIM, (int)claim_b, 0, 0) >= 0) return 46;
    int status = -1;
    int pid = syscall(SYS_PROCESS_SPAWN, (int)exe, (int)check, sizeof(check));
    if (pid <= 0 || waitpid(pid, &status, 0) != pid || status != 51 ||
        syscall(SYS_DIRECTORY_CLAIM, 0, 0, 0)) return 47;
    pid = syscall(SYS_PROCESS_SPAWN, (int)exe, (int)acquire, sizeof(acquire));
    if (pid <= 0 || waitpid(pid, &status, 0) != pid || status != 52 ||
        syscall(SYS_DIRECTORY_CLAIM, (int)claim_a, 0, 0) ||
        syscall(SYS_DIRECTORY_CLAIM, 0, 0, 0)) return 48;
    pid = syscall(SYS_PROCESS_SPAWN, (int)exe, (int)fault, sizeof(fault));
    if (pid <= 0 || waitpid(pid, &status, 0) != pid || status != 128 + 6 ||
        syscall(SYS_DIRECTORY_CLAIM, (int)claim_a, 0, 0) ||
        syscall(SYS_DIRECTORY_CLAIM, 0, 0, 0)) return 54;
    puts("directory claim contention and exit release ok\n");
    return 0;
}

static int test_spawn(void) {
    static const char path[] = "/bin/forktest.elf";
    static const char args[] =
        "spawned-forktest\0spawn-child\0one two\0\0four\0five\0six\0seven\0eight\0nine";
    static const char malformed[] = {'x'};
    int caps = syscall(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_PROCESS_SPAWN)) return 1;
    if (waitpid(getpid(), 0, WNOHANG) >= 0) return 10;
    runtime_process_memory_t before = {0}, after = {0};
    if (syscall(SYS_PROCESS_MEMORY, 0, (int)&before, 0) ||
        !before.resident_pages || before.bytes_per_page != 4096) return 24;
    int memory = syscall(SYS_VM_ALLOC, 3 * 4096, 0, 0);
    if (memory <= 0 || syscall(SYS_PROCESS_MEMORY, 0, (int)&after, 0) ||
        after.resident_pages != before.resident_pages + 3) return 25;
    if (syscall(SYS_VM_RELEASE, memory, 0, 0) ||
        syscall(SYS_PROCESS_MEMORY, 0, (int)&after, 0) ||
        after.resident_pages != before.resident_pages ||
        syscall(SYS_PROCESS_MEMORY, -1, (int)&after, 0) >= 0) return 26;
    puts("process resident accounting ok\n");
    if (syscall(SYS_PROCESS_SPAWN, (int)path, (int)malformed, sizeof(malformed)) >= 0 ||
        syscall(SYS_PROCESS_SPAWN, (int)path, 0, sizeof(args)) >= 0 ||
        syscall(SYS_PROCESS_SPAWN, (int)path, (int)args, RUNTIME_SPAWN_ARG_BYTES + 1) >= 0) {
        return 2;
    }
    int pid = syscall(SYS_PROCESS_SPAWN, (int)path, (int)args, sizeof(args));
    if (pid <= 0) return 3;
    runtime_process_info_t info = {0};
    int query = syscall(SYS_PROCESS_INFO, pid, (int)&info, 0);
    int status = -1;
    int waited = waitpid(pid, &status, 0);
    if (query || info.pid != (unsigned)pid || info.parent_pid != (unsigned)getpid() ||
        waited != pid || status != 37) return 4;

    static const char pipe_args[] = "spawned-forktest\0spawn-pipes";
    if (!(caps & RUNTIME_CAP_SPAWN_PIPE)) return 5;
    int to_child[2], from_child[2];
    if (pipe(to_child) || pipe(from_child)) return 6;
    runtime_spawn_request_t request = {
        .argv_addr = (unsigned int)pipe_args,
        .argv_bytes = sizeof(pipe_args),
        .map_count = 2,
        .map = {{(unsigned int)to_child[0], 12},
                {(unsigned int)from_child[1], 12}},
    };
    if (syscall(SYS_PROCESS_SPAWN_PIPE, (int)path, (int)&request, 0) >= 0) return 7;
    request.map[1].child_fd = 13;
    pid = syscall(SYS_PROCESS_SPAWN_PIPE, (int)path, (int)&request, 0);
    if (pid <= 0) return 8;
    close(to_child[0]);
    close(from_child[1]);
    int sent = write(to_child[1], "p", 1);
    close(to_child[1]);
    char reply = 0;
    int received = read(from_child[0], &reply, 1);
    char trailing;
    int eof = read(from_child[0], &trailing, 1);
    close(from_child[0]);
    waited = waitpid(pid, &status, 0);
    if (sent != 1 || received != 1 || reply != 'q' || eof != 0 ||
        waited != pid || status != 39) return 9;
    puts("spawn mapped pipes ok\n");
    int stream_result = test_local_stream();
    if (stream_result) return stream_result;
    int rights_result = test_transfer_rights();
    if (rights_result) return rights_result;
    puts("spawn argv ok\n");
    return 0;
}

int umain(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "spawn-test")) return test_spawn();
    if (argc == 2 && !strcmp(argv[1], "cpu-test")) return check_cpu_time();
    if (argc == 2 && !strcmp(argv[1], "idle-test")) return check_session_activity();
    if (argc == 2 && !strcmp(argv[1], "claim-test")) return check_directory_claims();
    if (argc == 2 && !strcmp(argv[1], "claim-busy")) {
        if (syscall(SYS_DIRECTORY_CLAIM, (int)"/./claimtest", 0, 0) != RUNTIME_DIRECTORY_BUSY ||
            syscall(SYS_DIRECTORY_CLAIM, (int)claim_b, 0, 0)) return 49;
        return 51;
    }
    if (argc == 2 && !strcmp(argv[1], "claim-exit"))
        return syscall(SYS_DIRECTORY_CLAIM, (int)claim_a, 0, 0) == 0 ? 52 : 50;
    if (argc == 2 && !strcmp(argv[1], "claim-fault")) {
        if (syscall(SYS_DIRECTORY_CLAIM, (int)claim_a, 0, 0)) return 53;
        __asm__ volatile("ud2"); /* Deliberate user-mode termination. */
    }
    if (argc > 1 && !strcmp(argv[1], "spawn-child")) {
        return argc == 10 && !strcmp(argv[0], "spawned-forktest") &&
            !strcmp(argv[2], "one two") && !argv[3][0] &&
            !strcmp(argv[9], "nine") ? 37 : 38;
    }
    if (argc == 2 && !strcmp(argv[1], "spawn-pipes")) {
        char input;
        if (read(3, &input, 1) >= 0) return 41;
        if (read(12, &input, 1) != 1 || input != 'p' ||
            read(12, &input, 1) != 0 || write(13, "q", 1) != 1) return 40;
        return 39;
    }
    if (argc == 2 && !strcmp(argv[1], "spawn-stream")) {
        char input;
        return read(12, &input, 1) == 1 && input == 'p' &&
            write(12, "q", 1) == 1 ? 42 : 43;
    }
    if (argc == 2 && !strcmp(argv[1], "spawn-rights")) {
        char marker, byte;
        runtime_stream_msg_t msg = {
            .data_addr = (unsigned int)&marker, .data_bytes = 1, .fd_count = 0,
        };
        int got;
        do {
            got = syscall(SYS_LOCAL_STREAM_RECV_RIGHTS, 12, (int)&msg, 0);
            if (got == RUNTIME_STREAM_AGAIN) syscall(SYS_THREAD_YIELD, 0, 0, 0);
        } while (got == RUNTIME_STREAM_AGAIN);
        if (got != RUNTIME_STREAM_NO_FDS) return 45;
        msg.fd_count = 2;
        got = syscall(SYS_LOCAL_STREAM_RECV_RIGHTS, 12, (int)&msg, 0);
        if (got != 1 || marker != 'd' || msg.fd_count != 2) return 46;
        int fd = (int)msg.fds[0];
        int ok = read(fd, &byte, 1) == 1 && byte == 'P' && read(fd, &byte, 1) == 0;
        close(fd);
        int share = (int)msg.fds[1];
        if (syscall(SYS_VM_SHARE_MAP, share, 0, 0) >= 0) return 48;
        int view = syscall(SYS_VM_SHARE_MAP, share, RUNTIME_VM_READ_ONLY, 0);
        if (view <= 0 || close(share) ||
            *(const volatile unsigned int *)view != 0x23ab7412u ||
            syscall(SYS_VM_PROTECT, view, 0, 0) >= 0 ||
            syscall(SYS_VM_RELEASE, view, 0, 0)) return 49;
        return ok ? 44 : 47;
    }
    puts("forktest start\n");

    int pid = fork();
    /* 两个进程都会走到这里：打印各自拿到的返回值，用来判定
     * "父得子 pid、子得 0" 这条契约是否成立。
     * 用互不相似的大写词——OCR 容易把相近的行读串。 */
    puts("TAG RET ");
    putdec(pid);
    puts("\n");
    if (pid < 0) {
        puts("TAG FORKFAILED\n");
        _exit(1);
    }
    if (pid == 0) {
        g_shared_probe = 555;
        puts("TAG CHILD\n");
        _exit(7);
    }

    puts("TAG PARENT PID ");
    putdec(pid);
    puts("\n");

    int status = -1;
    int rc = waitpid(pid, &status, 0);
    puts("TAG WAIT RC ");
    putdec(rc);
    puts(" ST ");
    putdec(status);
    puts("\n");

    /* 地址空间独立性的判据：父进程这里必须还是 100，不能被子进程改成 555 */
    puts("forktest probe=");
    putdec(g_shared_probe);
    puts("\n");

    if (rc == pid && status == 7 && g_shared_probe == 100) {
        puts("forktest ok\n");
        _exit(0);
    }
    puts("forktest bad\n");
    _exit(2);
}
