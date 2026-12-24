// Exercise the two wakeup paths used by the upstream MessagePumpEpoll.
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <math.h>
#include <stdio.h>
#ifdef CERULIA_TEST_PA
#include "partition_alloc/page_allocator.h"
#endif
#include <chrono>
#include <cstdint>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <semaphore.h>
#ifdef CERULIA_TEST_SKIA
#include "include/private/SkSemaphore.h"
#endif
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include "runtime_crt.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include "runtime_threads.h"

extern "C" int cerulia_create_shared_memory(size_t, int*);
extern "C" void cerulia_heap_usage(size_t*, size_t*);

#define CHECK(c) do { if (!(c)) return __LINE__; } while (false)

namespace {
pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t ready;
pthread_key_t key;
pthread_once_t once = PTHREAD_ONCE_INIT;
int initialized, destroyed, arrived;
sem_t gate;
void init() { ++initialized; }
void destroy(void*) { __atomic_add_fetch(&destroyed, 1, __ATOMIC_RELAXED); }
void* child(void* arg) {
    pthread_attr_t attr;
    void* low;
    size_t size;
    rlimit limit{};
    if (sched_yield() || getrlimit(RLIMIT_STACK, &limit) ||
        pthread_getattr_np(pthread_self(), &attr) || pthread_attr_getstack(&attr, &low, &size) ||
        limit.rlim_cur != size || limit.rlim_max != size ||
        size < 524288 || (uintptr_t)&size < (uintptr_t)low ||
        (uintptr_t)&size >= (uintptr_t)low + size || pthread_attr_destroy(&attr) ||
        pthread_join(pthread_self(), nullptr) != EDEADLK || pthread_once(&once, init) ||
        pthread_getspecific(key) || pthread_setspecific(key, arg) || pthread_getspecific(key) != arg ||
        pthread_mutex_lock(&mutex) || pthread_mutex_trylock(&mutex) != EBUSY) __builtin_trap();
    ++arrived;
    if (pthread_cond_signal(&ready) || pthread_mutex_unlock(&mutex) || sem_wait(&gate)) __builtin_trap();
    return arg;
}
int check_startup() {
    runtime_process_info_t process{};
    CHECK(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_PROCESS_INFO);
    CHECK(cerulia_call3(SYS_PROCESS_INFO, 0, (uintptr_t)&process, 0) == 0);
    CHECK(process.pid == static_cast<unsigned>(getpid()));
    unsigned long long now = 0;
    CHECK(cerulia_call3(SYS_MONOTONIC_MS, (uintptr_t)&now, 0, 0) == 0);
    CHECK(process.started_ms <= now && process.cpu_ms <= now - process.started_ms + 1);
    runtime_process_info_t unchanged = process;
    CHECK(cerulia_call3(SYS_PROCESS_INFO, 0xffffffffu, (uintptr_t)&unchanged, 0) != 0);
    CHECK(!memcmp(&process, &unchanged, sizeof(process)));
    CHECK(cerulia_call3(SYS_PROCESS_INFO, 0, 0, 0) != 0);

    runtime_account_t account{};
    CHECK(cerulia_call3(SYS_ACCOUNT_INFO, (uintptr_t)&account, 0, 0) == 0);
    CHECK(getuid() == account.uid && geteuid() == getuid() && getgid() == account.gid);
    CHECK(getenv("HOME") && !strcmp(getenv("HOME"), "/home/root") &&
          !strcmp(getenv("HOME"), account.home));
    CHECK(getenv("USER") && !strcmp(getenv("USER"), account.name));
    char small[1];
    CHECK(!getcwd(small, sizeof(small)) && errno == ERANGE);
    char* current = getcwd(nullptr, 0);
    CHECK(current && !strcmp(current, account.home));
    free(current);
    bool directory_ok = false;
    std::thread files([&] {
        runtime_process_info_t worker_process{};
        if (cerulia_call3(SYS_PROCESS_INFO, 0, (uintptr_t)&worker_process, 0) ||
            worker_process.pid != process.pid ||
            worker_process.started_ms != process.started_ms ||
            worker_process.cpu_ms < process.cpu_ms) return;
        if (mkdir("Chromium", 0700) && errno != EEXIST) return;
        if (!mkdir("/home/root/Chromium", 0700) || errno != EEXIST) return;
        DIR* dir = opendir(account.home);
        if (!dir) return;
        for (int pass = 0; pass < 2; ++pass) {
            directory_ok = false;
            while (dirent* entry = readdir(dir)) {
                if (!strcmp(entry->d_name, "Chromium") && entry->d_type == DT_DIR) directory_ok = true;
            }
            if (!directory_ok) break;
            rewinddir(dir);
        }
        if (closedir(dir)) directory_ok = false;
    });
    files.join();
    CHECK(directory_ok);
    static_assert(sizeof(time_t) == 8);
    const time_t future = 2208988800LL;
    tm utc{};
    CHECK(localtime_r(&future, &utc) == &utc && utc.tm_year == 140 &&
          utc.tm_mon == 0 && utc.tm_mday == 1 && !utc.tm_isdst);
    CHECK(mktime(&utc) == future && localtime(&future)->tm_year == 140);
    tm parsed{};
    const char* rest = strptime("2040-01-01T00:00:00Z", "%Y-%m-%dT%H:%M:%S", &parsed);
    CHECK(rest && !strcmp(rest, "Z") && mktime(&parsed) == future);
    CHECK(!fnmatch("locales/[[:alpha:]]*-??.pak", "locales/zh-CN.pak", FNM_PATHNAME));
    CHECK(fnmatch("*.pak", "locales/zh-CN.pak", FNM_PATHNAME) == FNM_NOMATCH);
    double integral;
    volatile double value = -5.75;
    CHECK(modf(value, &integral) == -0.75 && integral == -5.0);
    CHECK(isnan(nan("")) && isnan(nanf("")) && nextafterf(value, 0) > -5.75f);
    const time_t past = -1;
    CHECK(gmtime(&past)->tm_year == 69 && gmtime(&past)->tm_sec == 59);
    CHECK(!usleep(1000) && !sched_yield());
    CHECK(cerulia_call3(SYS_THREAD_YIELD, 1, 0, 0) == -1);
    rlimit limit{};
    CHECK(!getrlimit(RLIMIT_STACK, &limit) && limit.rlim_cur > 0 && limit.rlim_cur == limit.rlim_max);
    alignas(4096) static volatile unsigned char page[4096];
    page[4095] = 77;
    auto* ptr = const_cast<unsigned char*>(page);
    CHECK(!mprotect(ptr, 4096, PROT_READ) && page[4095] == 77);
    CHECK(mprotect(ptr, 4096, PROT_READ | PROT_WRITE) < 0);
    void* shared = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED);
    *static_cast<volatile int*>(shared) = 1234;
    int view = cerulia_call3(SYS_VM_ALIAS, (uintptr_t)shared, 4096, RUNTIME_VM_READ_ONLY);
    CHECK(view > 0 && !munmap(shared, 4096));
    CHECK(*reinterpret_cast<volatile int*>(view) == 1234 && !munmap((void*)view, 4096));
    CHECK(!getenv("CERULIA_TEST"));
    CHECK(!setenv("CERULIA_TEST", "one", 0) && !setenv("CERULIA_TEST", "two", 0));
    CHECK(!strcmp(getenv("CERULIA_TEST"), "one"));
    CHECK(!setenv("CERULIA_TEST", "two", 1) && !strcmp(getenv("CERULIA_TEST"), "two"));
    CHECK(!unsetenv("CERULIA_TEST") && !getenv("CERULIA_TEST"));
    CHECK(setenv("A=B", "", 1) < 0 && errno == EINVAL);
    char random[17];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && read(fd, random, sizeof(random)) == sizeof(random));
    CHECK(!close(fd) && read(fd, random, 1) < 0 && errno == EBADF);
#ifdef CERULIA_TEST_PA
    using Access = partition_alloc::PageAccessibilityConfiguration;
    constexpr size_t length = 2 * 1024 * 1024;
    const Access rw(Access::kReadWrite);
    uintptr_t base = partition_alloc::AllocPages(length, length, rw);
    CHECK(base && !(base & (length - 1)));
    auto* p = reinterpret_cast<volatile uint32_t*>(base);
    *p = 0xabc;
    CHECK(partition_alloc::DecommitAndZeroSystemPages(base, length));
    CHECK(partition_alloc::TrySetSystemPagesAccess(base, length, rw) && *p == 0);
    partition_alloc::FreePages(base, length);
#endif
    return 0;
}

int check_local_socketpair() {
    int pair[2] = {-1, -1};
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair));
    int alias = dup(pair[0]);
    CHECK(alias >= 0 && fcntl(pair[0], F_GETFD) == FD_CLOEXEC &&
          fcntl(alias, F_GETFD) == 0);
    CHECK(!fcntl(alias, F_SETFL, 0));
    CHECK(!(fcntl(pair[0], F_GETFL) & O_NONBLOCK));
    CHECK(!fcntl(alias, F_SETFL, O_NONBLOCK));
    CHECK(fcntl(pair[0], F_GETFL) & O_NONBLOCK);
    CHECK(!close(alias));
    struct pollfd p = {pair[1], POLLIN, 0};
    char ch = 0;
    CHECK(poll(&p, 1, 0) == 0);
    CHECK(recv(pair[1], &ch, 1, 0) == -1 && errno == EAGAIN);
    CHECK(send(pair[0], "c", 1, MSG_NOSIGNAL) == 1);
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
    CHECK(recv(pair[1], &ch, 1, 0) == 1 && ch == 'c');
    CHECK(send(pair[0], "w", 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1);
    bool worker_ok = false;
    std::thread worker([&] {
        char input = 0;
        errno = 0;
        worker_ok = recv(pair[1], &input, 1, MSG_DONTWAIT) == 1 && input == 'w' &&
            read(pair[1], &input, 1) == -1 && errno == EAGAIN &&
            write(pair[1], "r", 1) == 1;
    });
    worker.join();
    CHECK(worker_ok && recv(pair[0], &ch, 1, MSG_DONTWAIT) == 1 && ch == 'r');
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event e = {}, hit = {};
    e.events = EPOLLIN | EPOLLONESHOT;
    e.data.u64 = 0xabc;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, pair[1], &e));
    CHECK(!epoll_wait(ep, &hit, 1, 0));
    CHECK(send(pair[0], "e", 1, MSG_DONTWAIT) == 1);
    CHECK(epoll_wait(ep, &hit, 1, 0) == 1 && hit.data.u64 == 0xabc &&
          (hit.events & EPOLLIN));
    CHECK(!epoll_wait(ep, &hit, 1, 0));
    CHECK(recv(pair[1], &ch, 1, 0) == 1 && ch == 'e');
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, pair[1], &e));
    CHECK(!close(pair[0]));
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP));
    CHECK(recv(pair[1], &ch, 1, 0) == 0);
    CHECK(send(pair[1], "d", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    CHECK(!close(pair[1]));
    const int stale_fd = pair[1];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair));
    CHECK(pair[1] == stale_fd);
    CHECK(send(pair[0], "n", 1, MSG_DONTWAIT) == 1);
    CHECK(!epoll_wait(ep, &hit, 1, 0));
    e.data.u64 = 0xdef;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, pair[1], &e));
    CHECK(epoll_wait(ep, &hit, 1, 5) == 1 && hit.data.u64 == 0xdef);
    CHECK(!close(pair[0]) && !close(pair[1]) && !close(ep));

    int pipefd[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) && !pipe(pipefd));
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))] = {};
    struct iovec iov = {&ch, 1};
    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    CHECK(cmsg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &pipefd[0], sizeof(pipefd[0]));
    ch = 'p';
    CHECK(sendmsg(pair[0], &msg, MSG_DONTWAIT | MSG_NOSIGNAL) == 1);
    CHECK(!close(pipefd[0]));
    CHECK(write(pipefd[1], "x", 1) == 1 && !close(pipefd[1]));
    CHECK(recvmsg(pair[1], &msg, MSG_DONTWAIT) == 1 && ch == 'p');
    cmsg = CMSG_FIRSTHDR(&msg);
    CHECK(cmsg && cmsg->cmsg_len == CMSG_LEN(sizeof(int)) &&
          cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS);
    int received_fd = -1;
    memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(received_fd));
    CHECK(read(received_fd, &ch, 1) == 1 && ch == 'x');
    CHECK(read(received_fd, &ch, 1) == 0);
    CHECK(!close(received_fd) && !close(pair[0]) && !close(pair[1]));
    return 0;
}
int check_assets() {
    const char* path = cerulia_executable_path();
    CHECK(path && !strcmp(path, "/EVENTS.ELF"));
    struct stat info{};
    int fd = open("/icudtl.dat", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 65536);
    size_t size = info.st_size;
    int other = dup(fd);
    CHECK(other >= 0 && other != fd && fcntl(other, F_GETFL) == O_RDONLY);
    unsigned char tail[8];
    CHECK(lseek(fd, -8, SEEK_END) == (off_t)size - 8 && read(other, tail, 8) == 8);
    CHECK(pread(fd, tail, 8, size - 8) == 8 && read(fd, tail, 1) == 0);
    int stream_fd = dup(fd);
    CHECK(stream_fd >= 0 && !fdopen(stream_fd, "wb") && errno == EACCES);
    FILE* stream = fdopen(stream_fd, "rbe");
    CHECK(stream && fileno(stream) == stream_fd && ftell(stream) == (long)size);
    unsigned char end[9];
    CHECK(!fseek(stream, -8, SEEK_END) && fread(end, 1, sizeof(end), stream) == 8);
    CHECK(!memcmp(tail, end, 8) && feof(stream) && !ferror(stream) && !fclose(stream));
    CHECK(read(stream_fd, end, 1) < 0 && errno == EBADF);
    CHECK(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED);
    CHECK(mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 1) == MAP_FAILED);
    auto* bytes = static_cast<unsigned char*>(mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0));
    CHECK(bytes != MAP_FAILED && !memcmp(bytes + size - 8, tail, 8));
    CHECK(mprotect(bytes, 4096, PROT_READ | PROT_WRITE) < 0);
    CHECK(munmap(bytes, 4096) < 0 && !close(fd));
    auto* copy = static_cast<unsigned char*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                                                 MAP_PRIVATE, other, 4096));
    CHECK(copy != MAP_FAILED && !memcmp(copy, bytes + 4096, 4096));
    copy[0] ^= 0xff;
    CHECK(copy[0] != bytes[4096] && !munmap(copy, 4096) && !close(other));
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 16777619u;
    char line[] = "ASSET HASH 00000000\n";
    for (int i = 0; i < 8; ++i) line[18-i] = "0123456789abcdef"[(hash >> (4*i)) & 15];
    CHECK(write(1, line, sizeof(line)-1) == sizeof(line)-1);
    int rc = -1;
    std::thread worker([&] {
        // The last reference to a mapping can outlive both descriptors.
        if (munmap(bytes, size)) return;
        int child = open(path, O_RDONLY);
        unsigned char elf[4];
        if (child < 0 || read(child, elf, 4) != 4 || memcmp(elf, "\177ELF", 4)) return;
        if (close(child)) return;
        FILE* file = fopen(path, "rb");
        if (!file || fread(elf, 1, 4, file) != 4 || memcmp(elf, "\177ELF", 4)) return;
        rc = fclose(file);
    });
    worker.join();
    CHECK(!rc && fstat(fd, &info) == -1 && errno == EBADF);
    int empty = open("/EMPTY.BIN", O_RDONLY);
    CHECK(empty >= 0 && read(empty, tail, 1) == 0 && !close(empty));
    CHECK(open("/NOT-THERE.DAT", O_RDONLY) == -1 && errno == ENOENT);
    // Exercise page-table indices beyond the old 32-PDE rollback mask.
    auto* high = static_cast<unsigned char*>(mmap(reinterpret_cast<void*>(0x7ffff000u),
        4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    CHECK((uintptr_t)high == 0x7ffff000u);
    high[4095] = 42;
    CHECK(high[4095] == 42 && munmap(high, 4096) == 0);
    return 0;
}
int check_shared_views() {
    CHECK(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_VM_ALIAS);
    int ro = -1;
    constexpr size_t n = 4096 * 1025 + 7;  // spans multiple kernel frame lists
    int fd = cerulia_create_shared_memory(n, &ro);
    CHECK(fd >= 0 && ro >= 0 && fd != ro);
    CHECK(fcntl(fd, F_GETFL) == O_RDWR && fcntl(ro, F_GETFL) == O_RDONLY);
    int copy = dup(ro);
    CHECK(copy >= 0 && !close(ro) && fcntl(copy, F_GETFL) == O_RDONLY);
    struct stat a{}, b{};
    CHECK(!fstat(fd, &a) && !fstat(copy, &b) && a.st_size == n && a.st_ino == b.st_ino);
    constexpr int rw = PROT_READ | PROT_WRITE;
    CHECK(mmap(nullptr, n, rw, MAP_SHARED, copy, 0) == MAP_FAILED && errno == EACCES);
    CHECK(mmap(nullptr, 8192, rw, MAP_SHARED, fd, n - 7) == MAP_FAILED);
    auto* write_view = static_cast<unsigned char*>(mmap(nullptr, n, rw, MAP_SHARED, fd, 0));
    CHECK(write_view != MAP_FAILED && !close(fd));
    write_view[n - 1] = 0x8e;
    int rc = -1;
    std::thread worker([&] {
        auto* read_view = static_cast<unsigned char*>(
            mmap(nullptr, 7, PROT_READ, MAP_SHARED, copy, n - 7));
        if (read_view == MAP_FAILED || close(copy) || read_view[6] != 0x8e) return;
        if (cerulia_call3(SYS_VM_ALIAS, (uintptr_t)read_view, 4096, 0) != -1 ||
            !mprotect(read_view, 4096, rw)) return;
        if (munmap(write_view, n) || read_view[6] != 0x8e) return;
        rc = munmap(read_view, 7);
    });
    worker.join();
    CHECK(!rc);
    fd = cerulia_create_shared_memory(4096, nullptr);
    CHECK(fd >= 0 && !close(fd));
    return 0;
}
int check_pages() {
    CHECK(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_VM_EDIT);
    CHECK(sysconf(_SC_PAGESIZE) == 4096 && getpid() > 0);
    CHECK(sysconf(_SC_PHYS_PAGES) > sysconf(_SC_AVPHYS_PAGES));
    uint32_t dns[3];
    CHECK(cerulia_call3(SYS_DNS_SERVERS, 0, 3, 0) == -1);
    CHECK(cerulia_call3(SYS_DNS_SERVERS, (uintptr_t)dns, 17, 0) == -1);
    int count = cerulia_call3(SYS_DNS_SERVERS, (uintptr_t)dns, 3, 0);
    CHECK(count >= 0 && count <= 3);
    constexpr int flags = MAP_ANONYMOUS | MAP_PRIVATE;
    constexpr int rw = PROT_READ | PROT_WRITE;
    constexpr size_t page = 4096;
    auto* p = static_cast<unsigned char*>(mmap(nullptr, page * 5, PROT_NONE, flags, -1, 0));
    CHECK(p != MAP_FAILED && !mprotect(p, page * 5, rw));
    CHECK(mprotect(p, page, rw | PROT_EXEC) == -1 && errno == EACCES);
    p[page] = 33;
    CHECK(!mprotect(p + page, page, PROT_NONE) && !mprotect(p + page, page, rw) && p[page] == 33);
    CHECK(!madvise(p + page, page, MADV_DONTNEED) && !p[page]);
    p[page] = 44;
    CHECK(mmap(p + page, page, PROT_NONE, flags | MAP_FIXED, -1, 0) == p + page);
    CHECK(!mprotect(p + page, page, rw) && !p[page]);
    auto* word = reinterpret_cast<uint32_t*>(p);
    std::thread waiter([&] {
        if (cerulia_call3(SYS_ATOMIC_WAIT32, (uintptr_t)word, 0, 5000) != 0) __builtin_trap();
        if (munmap(p + page * 4, page)) __builtin_trap();
    });
    // Reassert identical permissions until the kernel actually holds a wait
    // reference. Neither dequeuing nor scheduler timing is assumed here.
    while (mprotect(p, page, rw) == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(errno == EBUSY && munmap(p, page) == -1 && errno == EBUSY);
    CHECK(!munmap(p + page * 2, page));
    CHECK(mprotect(p + page, 2 * page, rw) == -1);
    CHECK(cerulia_call3(SYS_ATOMIC_WAKE32, (uintptr_t)word, 1, 0) == 1);
    waiter.join();
    CHECK(!munmap(p, page * 2) && !munmap(p + page * 3, page));
    return 0;
}
int check_workers() {
    sigset_t mask{}, previous{}, after{};
    CHECK(!sigfillset(&mask) && !pthread_sigmask(SIG_BLOCK, &mask, &previous));
    bool inherited = false;
    std::thread mask_worker([&] {
        sigset_t local{};
        inherited = !pthread_sigmask(SIG_UNBLOCK, &mask, &local) &&
                    sigismember(&local, SIGUSR1) && !sigismember(&local, SIGKILL) &&
                    !pthread_sigmask(SIG_BLOCK, nullptr, &local) && !sigismember(&local, SIGUSR1);
    });
    mask_worker.join();
    CHECK(inherited && !pthread_sigmask(SIG_SETMASK, &previous, &after));
    CHECK(sigismember(&after, SIGUSR1) && !sigismember(&after, SIGSTOP));
    CHECK(cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0) & RUNTIME_CAP_THREAD_GROUP);
    CHECK(pthread_key_create(&key, destroy) == 0);
    pthread_condattr_t attr;
    CHECK(!pthread_condattr_init(&attr));
    CHECK(!pthread_condattr_setclock(&attr, CLOCK_MONOTONIC));
    CHECK(!pthread_cond_init(&ready, &attr) && !pthread_condattr_destroy(&attr));
    CHECK(!sem_init(&gate, 0, 0));
    CHECK(sem_trywait(&gate) < 0 && errno == EAGAIN);
    timespec end{};
    CHECK(sem_timedwait(&gate, &end) < 0 && errno == ETIMEDOUT);
    CHECK(!pthread_mutex_lock(&mutex));
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &end));
    end.tv_nsec += 20000000L;
    if (end.tv_nsec >= 1000000000L) { ++end.tv_sec; end.tv_nsec -= 1000000000L; }
    CHECK(pthread_cond_timedwait(&ready, &mutex, &end) == ETIMEDOUT);
    CHECK(!pthread_mutex_unlock(&mutex));
    std::thread parent([] {
        pthread_attr_t a;
        if (pthread_attr_init(&a) || pthread_attr_setstacksize(&a, 524288)) __builtin_trap();
        pthread_t threads[12];
        for (auto& t : threads) {
            if (pthread_create(&t, &a, child, &t)) __builtin_trap();
        }
        if (pthread_attr_destroy(&a)) __builtin_trap();
        for (auto& t : threads) {
            void* result = nullptr;
            if (pthread_join(t, &result) || result != &t) __builtin_trap();
        }
    });
    CHECK(!pthread_mutex_lock(&mutex));
    while (arrived != 12) CHECK(!pthread_cond_wait(&ready, &mutex));
    CHECK(!pthread_mutex_unlock(&mutex));
    for (int i = 0; i < 12; ++i) CHECK(!sem_post(&gate));
    parent.join();
    CHECK(initialized == 1 && destroyed == 12 && pthread_getspecific(key) == nullptr);
    CHECK(!pthread_setspecific(key, &key) && !pthread_key_delete(key));
    CHECK(!pthread_key_create(&key, nullptr) && !pthread_getspecific(key));
    CHECK(!pthread_key_delete(key));
    // More detached lifetimes than scheduler slots, synchronized without joining.
    for (int i = 0; i < 70; ++i) {
        std::thread([] { if (sem_post(&gate)) __builtin_trap(); }).detach();
        CHECK(!sem_wait(&gate));
    }
    CHECK(!sem_destroy(&gate) && !pthread_cond_destroy(&ready) && !pthread_mutex_destroy(&mutex));
#ifdef CERULIA_TEST_SKIA
    SkSemaphore sk;
    std::thread producer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); sk.signal(2); });
    sk.wait();
    producer.join();
    CHECK(sk.try_wait() && !sk.try_wait());
#endif
    return 0;
}
}

extern "C" int main(int, char**, char**) {
    if (int rc = check_startup()) return rc;
    if (int rc = check_local_socketpair()) return rc;
    if (int rc = check_assets()) return rc;
    if (int rc = check_shared_views()) return rc;
    if (int rc = check_pages()) return rc;
    if (int rc = check_workers()) return rc;
    using namespace std::chrono_literals;
    runtime_memory_info_t memory{};
    CHECK(cerulia_call3(SYS_MEMORY_INFO, 0, 0, 0) == -1);
    CHECK(cerulia_call3(SYS_MEMORY_INFO, (uintptr_t)&memory, 1, 0) == -1);
    CHECK(cerulia_call3(SYS_MEMORY_INFO, (uintptr_t)&memory, 0, 0) == 0);
    CHECK(memory.page_bytes == 4096 && memory.free_pages > 0 &&
          memory.free_pages < memory.total_pages);
    size_t held, live, initial;
    cerulia_heap_usage(&held, &initial);
    int q = epoll_create1(0);
    int wake = eventfd(0, EFD_NONBLOCK);
    int other = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
    CHECK(q >= 0 && wake >= 0 && other >= 0);
    cerulia_heap_usage(&held, &live);
    CHECK(live > initial && held >= live);
    epoll_event interest{.events = EPOLLIN, .data = {.ptr = &wake}}, out{};
    CHECK(epoll_ctl(q, EPOLL_CTL_ADD, wake, &interest) == 0);
    CHECK(epoll_ctl(q, EPOLL_CTL_ADD, wake, &interest) < 0 && errno == EEXIST);
    uint64_t value = 0;
    CHECK(read(wake, &value, 8) == -1 && errno == EAGAIN);
    pollfd queue_fd{q, POLLIN | POLLOUT, 0};
    CHECK(poll(&queue_fd, 1, 0) == 0 && !queue_fd.revents);
    auto start = std::chrono::steady_clock::now();
    CHECK(epoll_wait(q, &out, 1, 20) == 0);
    CHECK(std::chrono::steady_clock::now() - start >= 20ms);
    auto notify = [wake, memory] {
        runtime_memory_info_t snapshot{};
        if (cerulia_call3(SYS_MEMORY_INFO, (uintptr_t)&snapshot, 0, 0) ||
            snapshot.total_pages != memory.total_pages ||
            snapshot.free_pages > snapshot.total_pages) __builtin_trap();
        std::this_thread::sleep_for(20ms);
        const uint64_t n = 1;
        if (write(wake, &n, sizeof(n)) != sizeof(n)) __builtin_trap();
    };
    std::thread a(notify);
    int n = epoll_wait(q, &out, 1, 5000);
    a.join();
    CHECK(n == 1 && out.events == EPOLLIN && out.data.ptr == &wake);
    CHECK(epoll_wait(q, &out, 1, 0) == 1);
    CHECK(read(wake, &value, 8) == 8 && value == 1);
    pollfd pfds[] = {{wake, POLLIN, 0}, {-1, POLLIN, 0}};
    std::thread b(notify);
    n = poll(&queue_fd, 1, 5000);
    b.join();
    CHECK(n == 1 && queue_fd.revents == POLLIN);
    CHECK(read(wake, &value, 8) == 8 && value == 1);
    CHECK(poll(&queue_fd, 1, 0) == 0);
    std::thread c(notify);
    n = poll(pfds, 2, 5000);
    c.join();
    CHECK(n == 1 && pfds[0].revents == POLLIN && !pfds[1].revents);
    interest.data.ptr = &other;
    CHECK(epoll_ctl(q, EPOLL_CTL_ADD, other, &interest) == 0);
    CHECK(epoll_wait(q, &out, 1, 0) == 1 && out.data.ptr == &wake);
    CHECK(epoll_wait(q, &out, 1, 0) == 1 && out.data.ptr == &other);
    CHECK(read(other, &value, 8) == 8 && value == 1);
    CHECK(close(other) == 0);
    interest.events |= EPOLLONESHOT;
    interest.data.u64 = 0x123456789abcdef0ULL;
    for (int i = 0; i < 2; ++i) {
        CHECK(epoll_ctl(q, EPOLL_CTL_MOD, wake, &interest) == 0);
        CHECK(poll(&queue_fd, 1, 0) == 1 && queue_fd.revents == POLLIN);
        CHECK(poll(&queue_fd, 1, 0) == 1 && queue_fd.revents == POLLIN);
        CHECK(epoll_wait(q, &out, 1, 0) == 1 && out.data.u64 == interest.data.u64);
        CHECK(poll(&queue_fd, 1, 0) == 0 && !queue_fd.revents);
        CHECK(epoll_wait(q, &out, 1, 0) == 0);
    }
    CHECK(epoll_ctl(q, EPOLL_CTL_DEL, wake, nullptr) == 0);
    value = UINT64_MAX - 2;
    CHECK(write(wake, &value, 8) == 8);
    CHECK(write(wake, &value, 8) < 0 && errno == EAGAIN);
    CHECK(read(wake, &value, 8) == 8 && value == UINT64_MAX - 1);
    CHECK(close(wake) == 0 && close(q) == 0);
    CHECK(poll(pfds, 2, 0) == 1 && pfds[0].revents == POLLNVAL);
    constexpr char pass[] = "CERULIA PUMP EVENTS PASS\n";
    CHECK(write(1, pass, sizeof(pass) - 1) == sizeof(pass) - 1);
    return 0;
}
