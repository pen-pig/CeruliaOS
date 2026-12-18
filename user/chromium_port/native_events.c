// Process-local event descriptors for Chromium's UI and IO MessagePumpEpoll.
// Kernel fds still use Cerulia read/write/close. Socket/pipe readiness needs a
// separate kernel wait source: never claim those descriptors are ready here.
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
#include "runtime_sync.h"
#include "native_assets.h"

typedef struct descriptor descriptor;
typedef struct watch {
    struct watch *next;
    descriptor *source;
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
    if (result < 0) errno = EBADF;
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
    if (fd < FIRST_EVENT) return kernel_io(1, fd, buf, size);
    if (!buf) { errno = EFAULT; return -1; }
    return transfer(fd, NULL, buf, size);
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event) {
    lock();
    descriptor *q = lookup(epfd), *d = lookup(fd);
    if (!q || !d) return finish(-1, EBADF);
    if (!q->is_queue || d->is_queue) return finish(-1, EINVAL);
    watch **link = &q->head;
    while (*link && (*link)->source != d) link = &(*link)->next;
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
        } else if (!*link) {
            return finish(-1, ENOENT);
        }
        (*link)->interest = *event;
    }
    notify();
    return finish(0, 0);
}

static int ready(descriptor *d) {
    return (d->counter ? POLLIN : 0) | (d->counter < UINT64_MAX - 1 ? POLLOUT : 0);
}

static int collect(descriptor *q, struct epoll_event *out, int limit) {
    int count = 0;
    watch **link = &q->head;
    while (*link && count < limit) {
        watch *w = *link;
        uint32_t mask = w->interest.events & ready(w->source);
        if (mask) {
            out[count] = w->interest;
            out[count++].events = mask;
            if (w->interest.events & EPOLLONESHOT) w->interest.events = 0;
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
        if (out) {
            descriptor *q = lookup(epfd);
            if (!q) return finish(-1, EBADF);
            if (!q->is_queue) return finish(-1, EINVAL);
            count = collect(q, out, limit);
        } else {
            for (nfds_t i = 0; i < n; ++i) {
                struct pollfd *p = &fds[i];
                p->revents = 0;
                if (p->fd < 0) continue;
                descriptor *d = lookup(p->fd);
                if (!d) p->revents = POLLNVAL;
                else if (d->is_queue) return finish(-1, EOPNOTSUPP);
                else p->revents = p->events & ready(d);
                count += p->revents != 0;
            }
        }
        if (count || !timeout) return finish(count, 0);
        int rc = timeout < 0 ? cerulia_cond_wait(&changed, &gate)
                             : cerulia_cond_wait_until(&changed, &gate, deadline);
        if (rc < 0) return finish(-1, EIO);
        if (rc == CERULIA_TIMED_OUT) timeout = 0; // final check under lock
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
