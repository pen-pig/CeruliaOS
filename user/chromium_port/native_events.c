// Process-local event descriptors for Chromium's UI and IO MessagePumpEpoll.
// Kernel fds use Cerulia read/write/close and local IPC readiness snapshots.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <sys/random.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "runtime_abi.h"
#include "runtime_sync.h"
#include "native_assets.h"
#include <sys/uio.h>

/* Socket descriptors occupy a disjoint high range; route them to the
 * SYS_SOCKCALL wrappers instead of the event descriptor table. */
int cerulia_socket_is_fd(int fd);
int cerulia_socket_close(int fd);
ssize_t cerulia_socket_recv(int fd, void *buf, size_t len);
ssize_t cerulia_socket_send(int fd, const void *buf, size_t len);

int pipe(int fds[2]) {
    if (!fds) { errno = EFAULT; return -1; }
    // The kernel currently keeps ordinary file tables on the leader.
    if (cerulia_call3(SYS_GETTID, 0, 0, 0) != cerulia_call3(45u, 0, 0, 0)) {
        errno = ENOTSUP;
        return -1;
    }
    if (cerulia_call3(42u, (uintptr_t)fds, 0, 0) < 0) {
        errno = EMFILE;
        return -1;
    }
    return 0;
}

// Gather into one write to preserve stream ordering and partial-write semantics.
ssize_t writev(int fd, const struct iovec *iov, int count) {
    if (count < 0 || count > IOV_MAX) { errno = EINVAL; return -1; }
    if (count && !iov) { errno = EFAULT; return -1; }
    size_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (iov[i].iov_len > (size_t)SSIZE_MAX - total) {
            errno = EINVAL;
            return -1;
        }
        if (iov[i].iov_len && !iov[i].iov_base) { errno = EFAULT; return -1; }
        total += iov[i].iov_len;
    }
    if (!total) return write(fd, "", 0);
    if (count == 1) return write(fd, iov[0].iov_base, total);
    char *data = malloc(total);
    if (!data) { errno = ENOMEM; return -1; }
    size_t offset = 0;
    for (int i = 0; i < count; ++i) {
        if (!iov[i].iov_len) continue;
        memcpy(data + offset, iov[i].iov_base, iov[i].iov_len);
        offset += iov[i].iov_len;
    }
    ssize_t result = write(fd, data, total);
    int saved = errno;
    free(data);
    if (result < 0) errno = saved;
    return result;
}

typedef struct descriptor descriptor;
typedef struct watch {
    struct watch *next;
    descriptor *source;
    int stream_fd;
    uint32_t stream_identity;
    int armed;
    struct epoll_event interest;
} watch;

struct descriptor {
    descriptor *next;
    int fd, is_queue, flags;
    uint64_t counter;
    watch *head;
};

// Disjoint from the kernel's low fd range. Do not recycle while a blocked
// thread could still be waiting on the old numeric descriptor.
enum { FIRST_EVENT = ASSET_END };
static int next_fd = FIRST_EVENT;
static descriptor *handles;
static cerulia_mutex_t gate = CERULIA_MUTEX_INIT;
static cerulia_cond_t changed = CERULIA_COND_INIT;

static void lock(void) {
    if (cerulia_mutex_lock(&gate)) abort();
}

static int finish(int result, int error) {
    if (cerulia_mutex_unlock(&gate)) abort();
    if (error) errno = error;
    return result;
}

static void notify(void) {
    if (cerulia_cond_notify_all(&changed)) abort();
}

static descriptor *lookup(int fd) {
    for (descriptor *d = handles; d; d = d->next)
        if (d->fd == fd) return d;
    return NULL;
}

static int create(int queue, unsigned value, int flags) {
    lock();
    if (next_fd == INT_MAX) return finish(-1, EMFILE);
    descriptor *d = calloc(1, sizeof(*d));
    if (!d) return finish(-1, ENOMEM);
    d->fd = next_fd++;
    d->is_queue = queue;
    d->counter = value;
    d->flags = flags;
    d->next = handles;
    handles = d;
    return finish(d->fd, 0);
}

int eventfd(unsigned value, int flags) {
    if (flags & ~(EFD_NONBLOCK | EFD_SEMAPHORE | EFD_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }
    return create(0, value, flags);
}

int epoll_create1(int flags) {
    if (flags & ~EPOLL_CLOEXEC) {
        errno = EINVAL;
        return -1;
    }
    return create(1, 0, flags);
}

static void remove_watch(watch **link) {
    watch *w = *link;
    *link = w->next;
    free(w);
}

static int kernel_io(unsigned operation, int fd, const void *buf, size_t count) {
    int result = cerulia_call3(operation, fd, (uintptr_t)buf, count);
    if (result == -1 && (operation == 0 || operation == 1) &&
        cerulia_call3(SYS_GETTID, 0, 0, 0) != getpid()) {
        result = cerulia_call3(operation ? SYS_LOCAL_STREAM_TRY_WRITE :
                               SYS_LOCAL_STREAM_TRY_READ, fd, (uintptr_t)buf, count);
    }
    if (result < 0) {
        errno = result == RUNTIME_STREAM_AGAIN ? EAGAIN :
            result == RUNTIME_STREAM_BROKEN_PIPE ? EPIPE : EBADF;
        return -1;
    }
    return result;
}

// Chromium and PartitionAlloc retain /dev/urandom handles for their entire
// lifetime. Use a disjoint, allocation-free namespace even during bootstrap.
enum { RANDOM_BASE = 64, RANDOM_SLOTS = 32 };
static uint32_t random_open;
static uint32_t random_bit(int fd) {
    unsigned i = (unsigned)fd - RANDOM_BASE;
    return i < RANDOM_SLOTS ? 1u << i : 0;
}
int open(const char *name, int flags, ...) {
    if (!strcmp(name, "/dev/urandom")) {
        if (flags & ~(O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_LARGEFILE)) {
            errno = EINVAL;
            return -1;
        }
        for (int i = 0; i < RANDOM_SLOTS; ++i) {
            uint32_t bit = 1u << i;
            if (!(__atomic_fetch_or(&random_open, bit, __ATOMIC_RELAXED) & bit))
                return RANDOM_BASE + i;
        }
        errno = EMFILE;
        return -1;
    }
    flags &= ~(O_CLOEXEC | O_LARGEFILE);
    if (!flags) return asset_open(name);
    if (flags & ~(O_ACCMODE | O_CREAT | O_TRUNC | O_EXCL | O_APPEND)) {
        errno = ENOTSUP;
        return -1;
    }
    int fd = cerulia_call3(5, (uintptr_t)name, flags, 0);
    if (fd < 0) errno = EIO;
    return fd;
}

int close(int fd) {
    if (cerulia_socket_is_fd(fd)) return cerulia_socket_close(fd);
    if (is_asset(fd)) return asset_close(fd);
    uint32_t bit = random_bit(fd);
    if (bit) {
        if (__atomic_fetch_and(&random_open, ~bit, __ATOMIC_RELAXED) & bit) return 0;
        errno = EBADF;
        return -1;
    }
    if (fd < FIRST_EVENT) return kernel_io(6, fd, NULL, 0);
    lock();
    descriptor **link = &handles;
    while (*link && (*link)->fd != fd) link = &(*link)->next;
    descriptor *d = *link;
    if (!d) return finish(-1, EBADF);
    *link = d->next;
    while (d->head) remove_watch(&d->head);
    for (descriptor *q = handles; q; q = q->next) {
        for (watch **p = &q->head; *p; p = &(*p)->next) {
            if ((*p)->source == d) {
                remove_watch(p);
                break;
            }
        }
    }
    free(d);
    notify();
    return finish(0, 0);
}

static ssize_t transfer(int fd, void *out, const void *in, size_t size) {
    uint64_t value = 0;
    if (size < sizeof(value)) { errno = EINVAL; return -1; }
    if (in) memcpy(&value, in, sizeof(value));
    if (value == UINT64_MAX) { errno = EINVAL; return -1; }
    lock();
    for (;;) {
        descriptor *d = lookup(fd);
        if (!d) return finish(-1, EBADF);
        if (d->is_queue) return finish(-1, EINVAL);
        if (in && value < UINT64_MAX - d->counter) {
            d->counter += value;
            break;
        }
        if (out && d->counter) {
            value = d->flags & EFD_SEMAPHORE ? 1 : d->counter;
            d->counter -= value;
            memcpy(out, &value, sizeof(value));
            break;
        }
        if (d->flags & EFD_NONBLOCK) return finish(-1, EAGAIN);
        if (cerulia_cond_wait(&changed, &gate)) return finish(-1, EIO);
    }
    notify();
    return finish(sizeof(value), 0);
}

ssize_t read(int fd, void *buf, size_t size) {
    if (cerulia_socket_is_fd(fd)) return cerulia_socket_recv(fd, buf, size);
    if (is_asset(fd)) return asset_read(fd, buf, size, -1);
    uint32_t bit = random_bit(fd);
    if (bit) {
        if (__atomic_load_n(&random_open, __ATOMIC_RELAXED) & bit) return getrandom(buf, size, 0);
        errno = EBADF;
        return -1;
    }
    if (fd < FIRST_EVENT) return kernel_io(0, fd, buf, size);
    if (!buf) { errno = EFAULT; return -1; }
    return transfer(fd, buf, NULL, size);
}

ssize_t write(int fd, const void *buf, size_t size) {
    if (cerulia_socket_is_fd(fd)) return cerulia_socket_send(fd, buf, size);
    if (fd < FIRST_EVENT) return kernel_io(1, fd, buf, size);
    if (!buf) { errno = EFAULT; return -1; }
    return transfer(fd, NULL, buf, size);
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event) {
    lock();
    descriptor *q = lookup(epfd), *d = lookup(fd);
    runtime_stream_state_t stream = {0};
    if (!q) return finish(-1, EBADF);
    if (!d && (fd < 0 || fd >= FIRST_EVENT ||
               cerulia_call3(SYS_LOCAL_STREAM_STATE, fd, (uintptr_t)&stream, 0)))
        return finish(-1, EBADF);
    if (!q->is_queue || (d && d->is_queue)) return finish(-1, EINVAL);
    watch **link = &q->head;
    while (*link) {
        watch *w = *link;
        if (d && w->source == d) break;
        if (!d && !w->source && w->stream_fd == fd) {
            if (w->stream_identity == stream.identity) break;
            remove_watch(link);
            continue;
        }
        link = &w->next;
    }
    if (op == EPOLL_CTL_DEL) {
        if (!*link) return finish(-1, ENOENT);
        remove_watch(link);
    } else {
        if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_MOD) return finish(-1, EINVAL);
        if (!event) return finish(-1, EFAULT);
        if (event->events & ~(EPOLLIN | EPOLLOUT | EPOLLONESHOT |
                              EPOLLHUP | EPOLLERR | EPOLLRDHUP))
            return finish(-1, EOPNOTSUPP);
        if (op == EPOLL_CTL_ADD) {
            if (*link) return finish(-1, EEXIST);
            *link = calloc(1, sizeof(watch));
            if (!*link) return finish(-1, ENOMEM);
            (*link)->source = d;
            (*link)->stream_fd = fd;
            (*link)->stream_identity = stream.identity;
        } else if (!*link) {
            return finish(-1, ENOENT);
        }
        (*link)->interest = *event;
        (*link)->armed = 1;
    }
    notify();
    return finish(0, 0);
}

static int ready(descriptor *d) {
    return (d->counter ? POLLIN : 0) | (d->counter < UINT64_MAX - 1 ? POLLOUT : 0);
}

static uint32_t watch_ready(const watch *w, int *poll_kernel_ipc, int *expired) {
    if (!w->armed) return 0;
    if (w->source) return w->interest.events & ready(w->source);
    runtime_stream_state_t s;
    if (cerulia_call3(SYS_LOCAL_STREAM_STATE, w->stream_fd, (uintptr_t)&s, 0) ||
        s.identity != w->stream_identity) {
        *expired = 1;
        return 0;
    }
    *poll_kernel_ipc = 1;
    uint32_t mask = 0;
    if (s.ready & RUNTIME_STREAM_READABLE) mask |= w->interest.events & EPOLLIN;
    if (s.ready & RUNTIME_STREAM_WRITABLE) mask |= w->interest.events & EPOLLOUT;
    if (s.ready & RUNTIME_STREAM_HANGUP) mask |= EPOLLHUP | (w->interest.events & EPOLLRDHUP);
    if (s.ready & RUNTIME_STREAM_ERROR) mask |= EPOLLERR;
    return mask;
}

// Called under gate. A poll must not rotate watches or disarm EPOLLONESHOT.
static int queue_ready(const descriptor *q, int *poll_kernel_ipc) {
    for (const watch *w = q->head; w; w = w->next) {
        int expired = 0;
        if (watch_ready(w, poll_kernel_ipc, &expired)) return POLLIN;
    }
    return 0;
}

static int collect(descriptor *q, struct epoll_event *out, int limit, int *poll_kernel_ipc) {
    int count = 0;
    watch **link = &q->head;
    while (*link && count < limit) {
        watch *w = *link;
        int expired = 0;
        uint32_t mask = watch_ready(w, poll_kernel_ipc, &expired);
        if (expired) {
            remove_watch(link);
            continue;
        }
        if (mask) {
            out[count] = w->interest;
            out[count++].events = mask;
            if (w->interest.events & EPOLLONESHOT) w->armed = 0;
        }
        link = &w->next;
    }
    // Rotate a truncated batch so persistent readiness cannot starve others.
    if (*link) {
        watch *rest = *link;
        *link = NULL;
        watch *tail = rest;
        while (tail->next) tail = tail->next;
        tail->next = q->head;
        q->head = rest;
    }
    return count;
}

static int wait_events(int epfd, struct epoll_event *out, int limit,
                       struct pollfd *fds, nfds_t n, int timeout) {
    uint64_t deadline = 0;
    if (timeout > 0) {
        if (cerulia_monotonic_ms(&deadline)) { errno = EIO; return -1; }
        deadline += timeout;
    }
    lock();
    for (;;) {
        int count = 0;
        int poll_kernel_ipc = 0;
        if (out) {
            descriptor *q = lookup(epfd);
            if (!q) return finish(-1, EBADF);
            if (!q->is_queue) return finish(-1, EINVAL);
            count = collect(q, out, limit, &poll_kernel_ipc);
        } else {
            for (nfds_t i = 0; i < n; ++i) {
                struct pollfd *p = &fds[i];
                p->revents = 0;
                if (p->fd < 0) continue;
                // The kernel has no socket readiness notification. Report
                // sockets ready so the blocking SC_RECVFROM path runs.
                if (cerulia_socket_is_fd(p->fd)) {
                    p->revents = p->events & (POLLIN | POLLOUT);
                    count += p->revents != 0;
                    continue;
                }
                if (p->fd < FIRST_EVENT) {
                    int mask = cerulia_call3(SYS_LOCAL_STREAM_READY, p->fd, 0, 0);
                    if (mask >= 0) {
                        poll_kernel_ipc = 1;
                        if (mask & RUNTIME_STREAM_READABLE) p->revents |= p->events & POLLIN;
                        if (mask & RUNTIME_STREAM_WRITABLE) p->revents |= p->events & POLLOUT;
                        if (mask & RUNTIME_STREAM_HANGUP) p->revents |= POLLHUP;
                        if (mask & RUNTIME_STREAM_ERROR) p->revents |= POLLERR;
                        count += p->revents != 0;
                        continue;
                    }
                }
                descriptor *d = lookup(p->fd);
                if (!d) p->revents = POLLNVAL;
                else if (d->is_queue) p->revents = p->events & queue_ready(d, &poll_kernel_ipc);
                else p->revents = p->events & ready(d);
                count += p->revents != 0;
            }
        }
        if (count || !timeout) return finish(count, 0);
        uint64_t wake = deadline;
        if (poll_kernel_ipc) {
            uint64_t now;
            if (cerulia_monotonic_ms(&now)) return finish(-1, EIO);
            if (timeout > 0 && now >= deadline) return finish(0, 0);
            if (timeout < 0 || now + 5u < wake) wake = now + 5u;
        }
        int rc = timeout < 0 && !poll_kernel_ipc
            ? cerulia_cond_wait(&changed, &gate)
            : cerulia_cond_wait_until(&changed, &gate, wake);
        if (rc < 0) return finish(-1, EIO);
        if (rc == CERULIA_TIMED_OUT && !poll_kernel_ipc) timeout = 0;
    }
}

int epoll_wait(int epfd, struct epoll_event *out, int limit, int timeout) {
    if (!out || limit <= 0) { errno = EINVAL; return -1; }
    return wait_events(epfd, out, limit, NULL, 0, timeout);
}

int poll(struct pollfd *fds, nfds_t n, int timeout) {
    if (!fds && n) { errno = EFAULT; return -1; }
    return wait_events(-1, NULL, 0, fds, n, timeout);
}

off_t lseek(int fd, off_t offset, int whence) {
    if (is_asset(fd)) return asset_seek(fd, offset, whence);
    if (offset > INT_MAX || offset < INT_MIN) { errno = EOVERFLOW; return -1; }
    int pos = cerulia_call3(19, fd, (uint32_t)offset, whence);
    if (pos < 0) errno = ESPIPE;
    return pos;
}

// Only the process leader can access kernel file handles. Restore its
// position even after a short read or a failure.
ssize_t pread(int fd, void *buf, size_t n, off_t offset) {
    if (offset < 0) { errno = EINVAL; return -1; }
    if (is_asset(fd)) return asset_read(fd, buf, n, offset);
    off_t prev = lseek(fd, 0, SEEK_CUR);
    if (prev < 0 || lseek(fd, offset, SEEK_SET) < 0) return -1;
    ssize_t got = read(fd, buf, n);
    return lseek(fd, prev, SEEK_SET) < 0 ? -1 : got;
}
ssize_t pwrite(int fd, const void *buf, size_t n, off_t offset) {
    if (is_asset(fd)) { errno = EBADF; return -1; }
    if (offset < 0) { errno = EINVAL; return -1; }
    off_t prev = lseek(fd, 0, SEEK_CUR);
    if (prev < 0 || lseek(fd, offset, SEEK_SET) < 0) return -1;
    ssize_t wrote = write(fd, buf, n);
    return lseek(fd, prev, SEEK_SET) < 0 ? -1 : wrote;
}
