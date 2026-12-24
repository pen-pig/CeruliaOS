/* POSIX compatibility layer for the Cerulia chromium SDK.
 *
 * Rule: only operations the Cerulia kernel can actually perform are
 * implemented. Unsupported operations return -1 with a real errno (or the
 * POSIX "not found" result) instead of pretending success. There is no host
 * libc, no dynamic loader and no Linux syscall ABI behind this file.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include "runtime_abi.h"
#include "runtime_sync.h"

/* Cerulia syscall numbers (kernel/syscall.h), not the Linux ABI. */
#define SYS_FORK_CERULIA   43u
#define SYS_WAITPID_CERULIA 44u

/* ---------------- control transfer (pure user mode) ---------------- */
/* musl i386 jmp_buf: unsigned long __jb[6] = ebx,esi,edi,ebp,eip,esp.
 * Naked functions reproduce musl's setjmp.s exactly: no compiler prologue
 * may move esp before the return address is saved. */
__attribute__((naked, returns_twice)) int setjmp(jmp_buf env) {
    __asm__ volatile(
        "movl 4(%esp), %ecx\n\t"
        "movl %ebx,  0(%ecx)\n\t"
        "movl %esi,  4(%ecx)\n\t"
        "movl %edi,  8(%ecx)\n\t"
        "movl %ebp, 12(%ecx)\n\t"
        "movl 0(%esp), %edx\n\t"
        "movl %edx, 16(%ecx)\n\t"
        "leal 4(%esp), %edx\n\t"
        "movl %edx, 20(%ecx)\n\t"
        "xorl %eax, %eax\n\t"
        "ret\n");
}

__attribute__((naked, noreturn)) void longjmp(jmp_buf env, int value) {
    __asm__ volatile(
        "movl 4(%esp), %ecx\n\t"
        "movl 8(%esp), %eax\n\t"
        "testl %eax, %eax\n\t"
        "jnz 1f\n\t"
        "movl $1, %eax\n"
        "1:\n\t"
        "movl  0(%ecx), %ebx\n\t"
        "movl  4(%ecx), %esi\n\t"
        "movl  8(%ecx), %edi\n\t"
        "movl 12(%ecx), %ebp\n\t"
        "movl 20(%ecx), %esp\n\t"
        "jmp *16(%ecx)\n");
}

/* ---------------- pthread rwlock ---------------- */
/* Cerulia supplies mutex/cond words, not futexes. The conservative
 * implementation maps every rwlock operation to an exclusive lock: correct
 * (never two writers, never a reader beside a writer), just not concurrently
 * readable. The 32-byte musl pthread_rwlock_t has room for the 4-byte word. */
static cerulia_mutex_t *rwlock_word(pthread_rwlock_t *lock) {
    return (cerulia_mutex_t *)lock;
}

int pthread_rwlock_init(pthread_rwlock_t *lock, const pthread_rwlockattr_t *attr) {
    if (!lock) { errno = EINVAL; return -1; }
    (void)attr;
    rwlock_word(lock)->state = 0;
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *lock) {
    if (!lock) { errno = EINVAL; return -1; }
    return 0;
}

int pthread_rwlock_rdlock(pthread_rwlock_t *lock) {
    if (!lock) { errno = EINVAL; return -1; }
    return cerulia_mutex_lock(rwlock_word(lock));
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t *lock) {
    if (!lock) { errno = EINVAL; return -1; }
    return cerulia_mutex_trylock(rwlock_word(lock));
}

int pthread_rwlock_wrlock(pthread_rwlock_t *lock) {
    if (!lock) { errno = EINVAL; return -1; }
    return cerulia_mutex_lock(rwlock_word(lock));
}

int pthread_rwlock_trywrlock(pthread_rwlock_t *lock) {
    if (!lock) { errno = EINVAL; return -1; }
    return cerulia_mutex_trylock(rwlock_word(lock));
}

int pthread_rwlock_unlock(pthread_rwlock_t *lock) {
    if (!lock) { errno = EINVAL; return -1; }
    return cerulia_mutex_unlock(rwlock_word(lock));
}

/* ---------------- process lifecycle ---------------- */
pid_t fork(void) {
    /* The kernel refuses fork when the process owns live worker threads
     * (task_fork checks thread_owner / task_has_live_threads). Chromium is
     * always multi-threaded at that point; report EAGAIN instead of a
     * half-cloned address space. */
    pid_t pid = (pid_t)cerulia_call3(SYS_FORK_CERULIA, 0, 0, 0);
    if (pid < 0) errno = EAGAIN;
    return pid;
}

pid_t waitpid(pid_t pid, int *status, int options) {
    int code = (int)cerulia_call3(SYS_WAITPID_CERULIA, (uint32_t)pid,
                                  (uint32_t)(uintptr_t)status, (uint32_t)options);
    if (code < 0) { errno = ECHILD; return -1; }
    /* The kernel writes the raw exit code. Convert to the POSIX wait status
     * that WIFEXITED/WEXITSTATUS expect. WNOHANG with a running child returns
     * 0 and leaves *status untouched. */
    if (code != 0 && status) *status = (code & 0xff) << 8;
    return (pid_t)pid;
}

clock_t clock(void) {
    uint64_t ms;
    if (cerulia_monotonic_ms(&ms)) { errno = EINVAL; return (clock_t)-1; }
    return (clock_t)(ms * CLOCKS_PER_SEC / 1000u);
}

/* ---------------- file descriptors ---------------- */
int creat(const char *path, mode_t mode) {
    (void)mode;  /* kernel open has no mode argument */
    return open(path, O_WRONLY | O_CREAT | O_TRUNC);
}

int openat(int dirfd, const char *path, int flags, ...) {
    if (dirfd != AT_FDCWD || !path) { errno = ENOSYS; return -1; }
    if (flags & O_CREAT) {
        mode_t mode = 0;
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        (void)mode;
    }
    return open(path, flags);
}

int access(const char *path, int mode) {
    struct stat st;
    if (!path) { errno = EFAULT; return -1; }
    if (stat(path, &st)) return -1;
    if (mode == F_OK) return 0;
    /* Permission bits are not exposed by the kernel stat ABI. The caller
     * can still learn existence; deny write/read requests we cannot prove. */
    errno = EACCES;
    return -1;
}

int gethostname(char *name, size_t len) {
    static const char host[] = "cerulia";
    if (!name || len == 0) { errno = EINVAL; return -1; }
    size_t n = sizeof(host) - 1 >= len ? len : sizeof(host) - 1;
    memcpy(name, host, n);
    return 0;
}

int dup2(int oldfd, int newfd) {
    if (oldfd == newfd) return newfd;
    /* No kernel dup2: duplicating onto a chosen descriptor is unsupported. */
    errno = ENOSYS;
    return -1;
}

/* ---------------- name resolution ---------------- */
/* The sockcall ABI exposes DNS servers (SYS_DNS_SERVERS) but has no user-space
 * resolver subcommand. Resolve numeric hosts only; never invent addresses. */
int getaddrinfo(const char *node, const char *service,
                const struct addrinfo *hints, struct addrinfo **res) {
    if (!res) { errno = EFAULT; return EAI_SYSTEM; }
    *res = NULL;
    if (hints && hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET)
        return EAI_NONAME;
    struct in_addr addr;
    if (!node || inet_pton(AF_INET, node, &addr) != 1) return EAI_NONAME;
    int port = service ? atoi(service) : 0;
    if (port < 0 || port > 0xffff) return EAI_NONAME;
    struct sockaddr_in *sa = calloc(1, sizeof(*sa));
    struct addrinfo *ai = calloc(1, sizeof(*ai));
    if (!sa || !ai) { free(sa); free(ai); errno = ENOMEM; return EAI_SYSTEM; }
    sa->sin_family = AF_INET;
    sa->sin_port = htons((uint16_t)port);
    sa->sin_addr = addr;
    ai->ai_family = AF_INET;
    ai->ai_socktype = hints ? hints->ai_socktype : SOCK_STREAM;
    ai->ai_protocol = hints ? hints->ai_protocol : 0;
    ai->ai_addrlen = sizeof(*sa);
    ai->ai_addr = (struct sockaddr *)sa;
    *res = ai;
    return 0;
}

void freeaddrinfo(struct addrinfo *ai) {
    while (ai) {
        struct addrinfo *next = ai->ai_next;
        free(ai->ai_addr);
        free(ai->ai_canonname);
        free(ai);
        ai = next;
    }
}

/* ---------------- time64 ABI aliases ---------------- */
int __fstatat_time64(int dirfd, const char *path, struct stat *st, int flags) {
    if (dirfd != AT_FDCWD || flags) { errno = ENOSYS; return -1; }
    return stat(path, st);
}

int __sched_cpucount(size_t bytes, const cpu_set_t *set) {
    if (!set || bytes > sizeof(*set)) { errno = EINVAL; return -1; }
    int count = 0;
    const unsigned long *bits = (const unsigned long *)set;
    for (size_t i = 0; i < bytes / sizeof(*bits); ++i) {
        unsigned long v = bits[i];
        while (v) { v &= v - 1; ++count; }
    }
    return count;
}

/* select() is a thin translation to the eventfd/epoll poll() already in the
 * SDK. Only event descriptors are pollable here; kernel file and socket fds
 * are reported as always ready (callers still perform the real I/O). */
int __select_time64(int nfds, fd_set *rfds, fd_set *wfds, fd_set *efds,
                    struct timeval *tv) {
    struct pollfd fds[1024];
    int n = 0;
    if (nfds < 0 || nfds > 1024) { errno = EINVAL; return -1; }
    for (int i = 0; i < nfds; ++i) {
        short events = 0;
        if (rfds && FD_ISSET(i, rfds)) events |= POLLIN;
        if (wfds && FD_ISSET(i, wfds)) events |= POLLOUT;
        if (efds && FD_ISSET(i, efds)) events |= POLLERR;
        if (!events) continue;
        fds[n].fd = i;
        fds[n].events = events;
        fds[n].revents = 0;
        ++n;
    }
    int timeout = -1;
    if (tv) {
        if (tv->tv_sec > INT_MAX / 1000) { errno = EINVAL; return -1; }
        timeout = (int)tv->tv_sec * 1000 + (int)tv->tv_usec / 1000;
    }
    int rc = poll(fds, (nfds_t)n, timeout);
    if (rc <= 0) return rc;
    if (rfds) FD_ZERO(rfds);
    if (wfds) FD_ZERO(wfds);
    if (efds) FD_ZERO(efds);
    for (int i = 0; i < n; ++i) {
        if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (rfds) FD_SET(fds[i].fd, rfds);
        }
        if (fds[i].revents & (POLLOUT | POLLERR)) {
            if (wfds) FD_SET(fds[i].fd, wfds);
        }
        if (fds[i].revents & (POLLERR | POLLNVAL)) {
            if (efds) FD_SET(fds[i].fd, efds);
        }
    }
    return rc;
}

int __futimes_time64(int fd, const struct timespec times[2]) {
    (void)fd; (void)times; errno = ENOSYS; return -1;
}
int __utimes_time64(const char *path, const struct timespec times[2]) {
    (void)path; (void)times; errno = ENOSYS; return -1;
}
int __utime64(const char *path, const struct utimbuf *times) {
    (void)path; (void)times; errno = ENOSYS; return -1;
}

/* No host dynamic loader: a static executable cannot supply new symbols. */
void *__dlsym_time64(void *handle, const char *symbol) {
    (void)handle; (void)symbol; errno = ENOSYS; return NULL;
}
void *dlopen(const char *file, int mode) {
    (void)file; (void)mode; errno = ENOSYS; return NULL;
}
int dlclose(void *handle) { (void)handle; errno = ENOSYS; return -1; }
char *dlerror(void) { return "Cerulia has no dynamic loader"; }
/* musl's <dlfcn.h> redirects dlsym to __dlsym_time64, which is defined above. */
int dladdr(const void *addr, Dl_info *info) {
    (void)addr; (void)info; errno = ENOSYS; return 0;
}

/* ---------------- honest unsupported operations ---------------- */
/* Filesystem mutation, signals, scheduling and ioctl are not in the kernel
 * ABI. Returning -1/ENOSYS lets Chromium take its fallback path; returning
 * success here would hide a real capability gap. */
/* The full parameter list is passed in parentheses: the macro never names
 * an argument, so declarations containing types cannot break expansion. */
#define CERULIA_UNSUPPORTED(name, type, args) \
    type name args { errno = ENOSYS; return (type)-1; }

CERULIA_UNSUPPORTED(chdir, int, (const char *path))
CERULIA_UNSUPPORTED(chmod, int, (const char *path, mode_t mode))
CERULIA_UNSUPPORTED(fchmod, int, (int fd, mode_t mode))
CERULIA_UNSUPPORTED(chown, int, (const char *path, uid_t owner, gid_t group))
CERULIA_UNSUPPORTED(fchown, int, (int fd, uid_t owner, gid_t group))
CERULIA_UNSUPPORTED(lchown, int, (const char *path, uid_t owner, gid_t group))
CERULIA_UNSUPPORTED(link, int, (const char *oldpath, const char *newpath))
CERULIA_UNSUPPORTED(symlink, int, (const char *target, const char *linkpath))
CERULIA_UNSUPPORTED(rename, int, (const char *oldpath, const char *newpath))
CERULIA_UNSUPPORTED(rmdir, int, (const char *path))
CERULIA_UNSUPPORTED(unlink, int, (const char *path))
CERULIA_UNSUPPORTED(fsync, int, (int fd))
CERULIA_UNSUPPORTED(ftruncate, int, (int fd, off_t length))
CERULIA_UNSUPPORTED(flock, int, (int fd, int operation))
CERULIA_UNSUPPORTED(isatty, int, (int fd))
CERULIA_UNSUPPORTED(statvfs, int, (const char *path, struct statvfs *buf))
CERULIA_UNSUPPORTED(mlock, int, (const void *addr, size_t len))
CERULIA_UNSUPPORTED(msync, int, (void *addr, size_t len, int flags))
CERULIA_UNSUPPORTED(mincore, int, (void *addr, size_t len, unsigned char *vec))
CERULIA_UNSUPPORTED(readlink, ssize_t, (const char *path, char *buf, size_t len))
CERULIA_UNSUPPORTED(realpath, char *, (const char *path, char *resolved))
CERULIA_UNSUPPORTED(remove, int, (const char *path))
CERULIA_UNSUPPORTED(fdopendir, DIR *, (int fd))
CERULIA_UNSUPPORTED(dirfd, int, (DIR *dir))
CERULIA_UNSUPPORTED(mkdtemp, char *, (char *pattern))
CERULIA_UNSUPPORTED(mkstemp, int, (char *pattern))
CERULIA_UNSUPPORTED(umask, mode_t, (mode_t mask))
CERULIA_UNSUPPORTED(setlocale, char *, (int category, const char *locale))
CERULIA_UNSUPPORTED(kill, int, (pid_t pid, int sig))
CERULIA_UNSUPPORTED(raise, int, (int sig))
CERULIA_UNSUPPORTED(pthread_kill, int, (pthread_t thread, int sig))
CERULIA_UNSUPPORTED(pthread_setname_np, int, (pthread_t thread, const char *name))
CERULIA_UNSUPPORTED(pthread_setschedparam, int,
                    (pthread_t thread, int policy, const struct sched_param *param))
CERULIA_UNSUPPORTED(pthread_getaffinity_np, int,
                    (pthread_t thread, size_t cpusetsize, cpu_set_t *cpuset))
CERULIA_UNSUPPORTED(sched_getaffinity, int,
                    (pid_t pid, size_t cpusetsize, cpu_set_t *cpuset))
CERULIA_UNSUPPORTED(sched_get_priority_max, int, (int policy))
CERULIA_UNSUPPORTED(sched_get_priority_min, int, (int policy))
CERULIA_UNSUPPORTED(pause, int, (void))
CERULIA_UNSUPPORTED(getgrnam, struct group *, (const char *name))
CERULIA_UNSUPPORTED(getpwnam, struct passwd *, (const char *name))
CERULIA_UNSUPPORTED(if_nametoindex, unsigned, (const char *ifname))
CERULIA_UNSUPPORTED(if_indextoname, char *, (unsigned index, char *name))
CERULIA_UNSUPPORTED(getifaddrs, int, (struct ifaddrs **ifap))

void freeifaddrs(struct ifaddrs *ifap) { (void)ifap; }
void (*signal(int sig, void (*handler)(int)))(int) {
    (void)sig; (void)handler; errno = ENOSYS; return (void (*)(int))-1;
}
int sigaction(int sig, const struct sigaction *act, struct sigaction *old) {
    (void)sig; (void)act; (void)old; errno = ENOSYS; return -1;
}
int sigprocmask(int how, const sigset_t *set, sigset_t *old) {
    (void)how; (void)set; (void)old; errno = ENOSYS; return -1;
}
int execvp(const char *file, char *const argv[]) {
    (void)file; (void)argv; errno = ENOSYS; return -1;
}
int setpgid(pid_t pid, pid_t pgid) {
    (void)pid; (void)pgid; errno = ENOSYS; return -1;
}
int getpriority(int which, id_t who) {
    (void)which; (void)who; errno = ENOSYS; return -1;
}
int ioctl(int fd, unsigned long request, ...) {
    (void)fd; (void)request; errno = ENOSYS; return -1;
}
int unlinkat(int dirfd, const char *path, int flags) {
    (void)dirfd; (void)path; (void)flags; errno = ENOSYS; return -1;
}
long pathconf(const char *path, int name) {
    (void)path; (void)name; errno = ENOSYS; return -1;
}
int setrlimit(int resource, const struct rlimit *limit) {
    (void)resource; (void)limit; errno = ENOSYS; return -1;
}
