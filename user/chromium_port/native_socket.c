/* Socket wrappers for the Cerulia kernel's SYS_SOCKCALL ABI.
 *
 * ABI (kernel/net.h): EBX=subcommand, ECX=u32 args[5], EAX=result.
 * The kernel returns a socket-table index. That is NOT a file descriptor,
 * so it is mapped into a disjoint high fd range; native_events.c routes
 * read/write/close/poll for that range here. Unsupported socket operations
 * return ENOSYS. AF_UNIX stream pairs use a separate kernel fd ABI.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <netinet/in.h>

#include "runtime_abi.h"
#include "runtime_sync.h"
#include "native_assets.h"

/* SYS_SOCKCALL is defined in kernel/syscall.h (Linux i386 multiplexer 102). */
#define SYS_SOCKCALL 102u

/* Above the eventfd range (ASSET_END=256) and below INT_MAX. */
enum { SOCKET_FD_BASE = 0x40000000 };

int cerulia_socket_is_fd(int fd) {
    return fd >= SOCKET_FD_BASE && fd < INT_MAX;
}

static int sockcall(uint32_t command, uint32_t args[5]) {
    return (int)cerulia_call3(SYS_SOCKCALL, command,
                              (uint32_t)(uintptr_t)args, 0);
}

static int socket_id(int fd, int *out) {
    if (!cerulia_socket_is_fd(fd)) { errno = EBADF; return -1; }
    *out = fd - SOCKET_FD_BASE;
    return 0;
}

static int is_local_stream(int fd) {
    if (fd < 0 || cerulia_socket_is_fd(fd)) return 0;
    int state = cerulia_call3(SYS_LOCAL_STREAM_READY, (unsigned)fd, 0, 0);
    return state >= 0 && (state & RUNTIME_STREAM_DUPLEX);
}

static ssize_t local_stream_io(int fd, const void *buf, size_t len, int flags,
                               int writing) {
    if (len > INT_MAX) { errno = EINVAL; return -1; }
    if (!buf && len) { errno = EFAULT; return -1; }
    if (flags & ~(MSG_DONTWAIT | (writing ? MSG_NOSIGNAL : 0))) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (!(flags & MSG_DONTWAIT) && cerulia_call3(SYS_GETTID, 0, 0, 0) == getpid())
        return writing ? write(fd, buf, len) : read(fd, (void *)buf, len);
    int rc = cerulia_call3(writing ? SYS_LOCAL_STREAM_TRY_WRITE :
                           SYS_LOCAL_STREAM_TRY_READ, (unsigned)fd, (uintptr_t)buf, len);
    if (rc < 0) {
        errno = rc == RUNTIME_STREAM_AGAIN ? EAGAIN :
            rc == RUNTIME_STREAM_BROKEN_PIPE ? EPIPE : EBADF;
        return -1;
    }
    return rc;
}

int socket(int domain, int type, int protocol) {
    if (domain != AF_INET) { errno = EAFNOSUPPORT; return -1; }
    if (protocol != 0) { errno = EPROTONOSUPPORT; return -1; }
    uint32_t kernel_type;
    if (type == SOCK_STREAM) kernel_type = 1u;      /* SOCK_TYPE_TCP */
    else if (type == SOCK_DGRAM) kernel_type = 0u;  /* SOCK_TYPE_UDP */
    else { errno = ESOCKTNOSUPPORT; return -1; }
    uint32_t args[5] = { kernel_type, 0, 0, 0, 0 };
    int id = sockcall(0u /* SC_SOCKET */, args);
    if (id < 0) { errno = EMFILE; return -1; }
    return SOCKET_FD_BASE + id;
}

int bind(int fd, const struct sockaddr *addr, socklen_t len) {
    int id;
    if (socket_id(fd, &id)) return -1;
    if (!addr || len < sizeof(struct sockaddr_in) ||
        addr->sa_family != AF_INET) { errno = EINVAL; return -1; }
    const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
    uint16_t port = ntohs(in->sin_port);
    if (port == 0) { errno = EINVAL; return -1; }
    uint32_t args[5] = { (uint32_t)id, port, 0, 0, 0 };
    if (sockcall(1u /* SC_BIND */, args) < 0) { errno = EADDRINUSE; return -1; }
    return 0;
}

int listen(int fd, int backlog) {
    int id;
    if (socket_id(fd, &id)) return -1;
    (void)backlog;  /* the kernel listen queue is fixed */
    uint32_t args[5] = { (uint32_t)id, 0, 0, 0, 0 };
    if (sockcall(2u /* SC_LISTEN */, args) < 0) { errno = EINVAL; return -1; }
    return 0;
}

int accept(int fd, struct sockaddr *addr, socklen_t *len) {
    int id;
    if (socket_id(fd, &id)) return -1;
    /* The kernel's accept has no timeout-cancel flag; 30s matches its other
     * blocking network calls. */
    uint32_t args[5] = { (uint32_t)id, 30000u, 0, 0, 0 };
    int child = sockcall(3u /* SC_ACCEPT */, args);
    if (child < 0) { errno = EAGAIN; return -1; }
    if (addr) {
        if (len && *len < sizeof(struct sockaddr_in)) { errno = EINVAL; return -1; }
        struct sockaddr_in *in = (struct sockaddr_in *)addr;
        memset(in, 0, sizeof(*in));
        in->sin_family = AF_INET;
        if (len) *len = sizeof(*in);
    }
    return SOCKET_FD_BASE + child;
}

int connect(int fd, const struct sockaddr *addr, socklen_t len) {
    int id;
    if (socket_id(fd, &id)) return -1;
    if (!addr || len < sizeof(struct sockaddr_in) ||
        addr->sa_family != AF_INET) { errno = EINVAL; return -1; }
    const struct sockaddr_in *in = (const struct sockaddr_in *)addr;
    uint32_t args[5] = { (uint32_t)id, (uint32_t)in->sin_addr.s_addr,
                         ntohs(in->sin_port), 30000u, 0 };
    if (sockcall(7u /* SC_CONNECT */, args) < 0) { errno = ETIMEDOUT; return -1; }
    return 0;
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags,
               const struct sockaddr *dest, socklen_t dest_len) {
    if (is_local_stream(fd)) {
        if (dest || dest_len) { errno = EISCONN; return -1; }
        return local_stream_io(fd, buf, len, flags, 1);
    }
    int id;
    if (socket_id(fd, &id)) return -1;
    if (flags) { errno = ENOSYS; return -1; }
    if (!buf && len) { errno = EFAULT; return -1; }
    if (len > 1500u) { errno = EMSGSIZE; return -1; }
    uint32_t ip = 0, port = 0;
    if (dest) {
        if (dest_len < sizeof(struct sockaddr_in) ||
            dest->sa_family != AF_INET) { errno = EINVAL; return -1; }
        const struct sockaddr_in *in = (const struct sockaddr_in *)dest;
        ip = (uint32_t)in->sin_addr.s_addr;
        port = ntohs(in->sin_port);
    }
    uint32_t args[5] = { (uint32_t)id, (uint32_t)(uintptr_t)buf,
                         (uint32_t)len, ip, port };
    int sent = sockcall(4u /* SC_SENDTO */, args);
    if (sent < 0) { errno = EIO; return -1; }
    return (ssize_t)sent;
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags,
                 struct sockaddr *from, socklen_t *from_len) {
    if (is_local_stream(fd)) {
        if (from || from_len) { errno = EOPNOTSUPP; return -1; }
        return local_stream_io(fd, buf, len, flags, 0);
    }
    int id;
    if (socket_id(fd, &id)) return -1;
    if (flags) { errno = ENOSYS; return -1; }
    if (!buf && len) { errno = EFAULT; return -1; }
    if (len > UINT32_MAX || len == 0) { errno = EINVAL; return -1; }
    uint32_t peer[2] = { 0, 0 };
    uint32_t args[5] = { (uint32_t)id, (uint32_t)(uintptr_t)buf,
                         (uint32_t)len, 30000u,
                         from ? (uint32_t)(uintptr_t)peer : 0u };
    int got = sockcall(5u /* SC_RECVFROM */, args);
    if (got < 0) { errno = ETIMEDOUT; return -1; }
    if (from) {
        if (!from_len || *from_len < sizeof(struct sockaddr_in)) {
            errno = EINVAL; return -1;
        }
        struct sockaddr_in *in = (struct sockaddr_in *)from;
        memset(in, 0, sizeof(*in));
        in->sin_family = AF_INET;
        in->sin_addr.s_addr = peer[0];
        in->sin_port = htons((uint16_t)peer[1]);
        *from_len = sizeof(*in);
    }
    return (ssize_t)got;
}

ssize_t send(int fd, const void *buf, size_t len, int flags) {
    return sendto(fd, buf, len, flags, NULL, 0);
}

ssize_t recv(int fd, void *buf, size_t len, int flags) {
    return recvfrom(fd, buf, len, flags, NULL, NULL);
}

static ssize_t local_rights_call(unsigned op, int fd, runtime_stream_msg_t *msg) {
    int rc = cerulia_call3(op, (unsigned)fd, (uintptr_t)msg, 0);
    if (rc < 0) {
        errno = rc == RUNTIME_STREAM_AGAIN ? EAGAIN :
            rc == RUNTIME_STREAM_BROKEN_PIPE ? EPIPE :
            rc == RUNTIME_STREAM_NO_FDS ? EMFILE : EINVAL;
        return -1;
    }
    return rc;
}

/* Local SCM_RIGHTS transfers pipe endpoints and shared-memory capabilities. */
ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
    if (!msg) { errno = EFAULT; return -1; }
    if (msg->msg_iovlen && !msg->msg_iov) { errno = EFAULT; return -1; }
    runtime_stream_msg_t rights = {0};
    if (msg->msg_controllen) {
        if (!is_local_stream(fd) || (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL)) ||
            msg->msg_name || msg->msg_namelen) { errno = EOPNOTSUPP; return -1; }
        if (!msg->msg_control || msg->msg_controllen < CMSG_LEN(sizeof(int))) {
            errno = EINVAL; return -1;
        }
        struct cmsghdr header;
        memcpy(&header, msg->msg_control, sizeof(header));
        if (header.cmsg_level != SOL_SOCKET || header.cmsg_type != SCM_RIGHTS ||
            header.cmsg_len < CMSG_LEN(sizeof(int)) ||
            header.cmsg_len > msg->msg_controllen) {
            errno = EINVAL; return -1;
        }
        size_t bytes = header.cmsg_len - CMSG_LEN(0);
        if (bytes % sizeof(int) || bytes / sizeof(int) > RUNTIME_STREAM_MAX_RIGHTS ||
            msg->msg_controllen > CMSG_SPACE(bytes)) { errno = EINVAL; return -1; }
        rights.fd_count = bytes / sizeof(int);
        memcpy(rights.fds, (const char *)msg->msg_control + CMSG_LEN(0), bytes);
    }
    size_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; ++i) {
        if (msg->msg_iov[i].iov_len > (size_t)SSIZE_MAX - total) {
            errno = EINVAL; return -1;
        }
        total += msg->msg_iov[i].iov_len;
    }
    if (!total) return 0;
    char *data = malloc(total);
    if (!data) { errno = ENOMEM; return -1; }
    size_t at = 0;
    for (size_t i = 0; i < msg->msg_iovlen; ++i) {
        memcpy(data + at, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
        at += msg->msg_iov[i].iov_len;
    }
    rights.data_addr = (uintptr_t)data;
    rights.data_bytes = total;
    int temporary[RUNTIME_STREAM_MAX_RIGHTS];
    unsigned temp_count = 0;
    for (unsigned i = 0; i < rights.fd_count; ++i) {
        if (!is_asset((int)rights.fds[i])) continue;
        int shared = asset_export_shared_fd((int)rights.fds[i]);
        if (shared < 0) {
            int saved = errno;
            while (temp_count) close(temporary[--temp_count]);
            free(data);
            errno = saved;
            return -1;
        }
        rights.fds[i] = shared;
        temporary[temp_count++] = shared;
    }
    ssize_t rc = rights.fd_count
        ? local_rights_call(SYS_LOCAL_STREAM_SEND_RIGHTS, fd, &rights)
        : sendto(fd, data, total, flags, (const struct sockaddr *)msg->msg_name, msg->msg_namelen);
    int saved = errno;
    while (temp_count) close(temporary[--temp_count]);
    free(data);
    if (rc < 0) errno = saved;
    return rc;
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags) {
    if (!msg || !msg->msg_iov || !msg->msg_iovlen) { errno = EINVAL; return -1; }
    size_t control_bytes = msg->msg_controllen;
    if (control_bytes && !msg->msg_control) { errno = EFAULT; return -1; }
    if (control_bytes && (!is_local_stream(fd) || (flags & ~MSG_DONTWAIT) ||
                          msg->msg_name)) { errno = EOPNOTSUPP; return -1; }
    size_t total = 0;
    for (size_t i = 0; i < msg->msg_iovlen; ++i) {
        if (msg->msg_iov[i].iov_len > (size_t)SSIZE_MAX - total) {
            errno = EINVAL; return -1;
        }
        total += msg->msg_iov[i].iov_len;
    }
    char *data = malloc(total ? total : 1);
    if (!data) { errno = ENOMEM; return -1; }
    runtime_stream_msg_t rights = {.data_addr = (uintptr_t)data, .data_bytes = total};
    while (rights.fd_count < RUNTIME_STREAM_MAX_RIGHTS &&
           control_bytes >= CMSG_SPACE((rights.fd_count + 1) * sizeof(int)))
        ++rights.fd_count;
    ssize_t rc = control_bytes
        ? local_rights_call(SYS_LOCAL_STREAM_RECV_RIGHTS, fd, &rights)
        : recvfrom(fd, data, total, flags, (struct sockaddr *)msg->msg_name,
                   msg->msg_name ? &msg->msg_namelen : NULL);
    if (rc > 0) {
        size_t left = (size_t)rc;
        for (size_t i = 0; i < msg->msg_iovlen && left; ++i) {
            size_t n = msg->msg_iov[i].iov_len < left ? msg->msg_iov[i].iov_len : left;
            memcpy(msg->msg_iov[i].iov_base, data + (total - left), n);
            left -= n;
        }
    }
    if (rc >= 0) {
        msg->msg_controllen = 0;
        if (control_bytes && rights.fd_count) {
            size_t bytes = rights.fd_count * sizeof(int);
            struct cmsghdr header = {
                .cmsg_len = CMSG_LEN(bytes), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS,
            };
            msg->msg_controllen = CMSG_SPACE(bytes);
            memset(msg->msg_control, 0, msg->msg_controllen);
            memcpy(msg->msg_control, &header, sizeof(header));
            memcpy((char *)msg->msg_control + CMSG_LEN(0), rights.fds, bytes);
        }
    }
    msg->msg_flags = 0;
    int saved = errno;
    free(data);
    if (rc < 0) errno = saved;
    return rc;
}

/* ---------------- operations the kernel does not expose ---------------- */
int getsockname(int fd, struct sockaddr *addr, socklen_t *len) {
    (void)fd; (void)addr; (void)len; errno = ENOSYS; return -1;
}
int getpeername(int fd, struct sockaddr *addr, socklen_t *len) {
    (void)fd; (void)addr; (void)len; errno = ENOSYS; return -1;
}
int getsockopt(int fd, int level, int optname, void *val, socklen_t *len) {
    (void)fd; (void)level; (void)optname; (void)val; (void)len;
    errno = ENOSYS; return -1;
}
int setsockopt(int fd, int level, int optname, const void *val, socklen_t len) {
    (void)fd; (void)level; (void)optname; (void)val; (void)len;
    errno = ENOSYS; return -1;
}
int shutdown(int fd, int how) {
    (void)fd; (void)how; errno = ENOSYS; return -1;
}
int socketpair(int domain, int type, int protocol, int fds[2]) {
    if (domain != AF_UNIX) { errno = EAFNOSUPPORT; return -1; }
    if (protocol) { errno = EPROTONOSUPPORT; return -1; }
    if ((type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != SOCK_STREAM) {
        errno = ESOCKTNOSUPPORT; return -1;
    }
    if (!fds) { errno = EFAULT; return -1; }
    int caps = cerulia_call3(SYS_RUNTIME_CAPS, 0, 0, 0);
    if (caps < 0 || !(caps & RUNTIME_CAP_LOCAL_STREAM) ||
        cerulia_call3(SYS_GETTID, 0, 0, 0) != getpid()) {
        errno = ENOSYS; return -1;
    }
    // The guest never inherits unlisted descriptors, including these sockets.
    unsigned options = (type & SOCK_NONBLOCK ? RUNTIME_STREAM_NONBLOCK : 0) |
        (type & SOCK_CLOEXEC ? RUNTIME_STREAM_CLOEXEC : 0);
    if (cerulia_call3(SYS_LOCAL_STREAM_PAIR, (uintptr_t)fds, options, 0)) {
        errno = ENFILE; return -1;
    }
    return 0;
}

/* ---------------- hooks used by native_events.c ---------------- */
int cerulia_socket_close(int fd) {
    int id;
    if (socket_id(fd, &id)) return -1;
    uint32_t args[5] = { (uint32_t)id, 0, 0, 0, 0 };
    if (sockcall(6u /* SC_CLOSE */, args) < 0) { errno = EBADF; return -1; }
    return 0;
}

ssize_t cerulia_socket_recv(int fd, void *buf, size_t len) {
    return recv(fd, buf, len, 0);
}

ssize_t cerulia_socket_send(int fd, const void *buf, size_t len) {
    return send(fd, buf, len, 0);
}
