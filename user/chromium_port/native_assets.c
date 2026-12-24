#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
// Immutable Chromium startup resources (ICU, locale packs and V8 data).
// The kernel's normal writable file descriptors buffer small files on its
// heap. These snapshots instead use scattered PMM frames, and are accessible
// to the process's I/O threads. No mutable kernel fd is borrowed by a worker.
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "runtime_abi.h"
#include "runtime_filemap.h"
#include "runtime_pages.h"
#include "runtime_sync.h"
#include "native_assets.h"

// SYS_READDIR returns a directory snapshot, not a mutable kernel fd.
// Keep its cursor and storage private to this DIR, including on workers.
typedef struct {
    char name[256];
    uint32_t size;
    uint8_t directory;
} native_entry;
_Static_assert(sizeof(native_entry) == 264, "directory entry ABI");
struct __dirstream {
    int count, index;
    struct dirent current;
    native_entry entries[128]; // MAX_READDIR_ENTRIES in kernel/syscall.h
};

DIR *opendir(const char *path) {
    DIR *dir = calloc(1, sizeof(*dir));
    if (!dir) { errno = ENOMEM; return NULL; }
    dir->count = cerulia_call3(46u, (uintptr_t)path, (uintptr_t)dir->entries,
                               sizeof(dir->entries) / sizeof(dir->entries[0]));
    if (dir->count < 0) {
        free(dir);
        struct stat st;
        if (!stat(path, &st)) errno = S_ISDIR(st.st_mode) ? EACCES : ENOTDIR;
        return NULL;
    }
    return dir;
}
struct dirent *readdir(DIR *dir) {
    if (dir->index >= dir->count) return NULL;
    native_entry *src = &dir->entries[dir->index++];
    size_t n = strnlen(src->name, sizeof(src->name));
    if (n >= sizeof(dir->current.d_name)) { errno = ENAMETOOLONG; return NULL; }
    memcpy(dir->current.d_name, src->name, n + 1);
    dir->current.d_type = src->directory ? DT_DIR : DT_REG;
    dir->current.d_ino = dir->index;
    dir->current.d_off = dir->index;
    dir->current.d_reclen = sizeof(dir->current);
    return &dir->current;
}
void rewinddir(DIR *dir) { dir->index = 0; }
int closedir(DIR *dir) { free(dir); return 0; }

int mkdir(const char *path, mode_t mode) {
    (void)mode; // FAT/exFAT use the session's existing path permissions.
    if (!*path) { errno = ENOENT; return -1; }
    char absolute[256];
    if (path[0] != '/') {
        if (!getcwd(absolute, sizeof(absolute))) return -1;
        size_t n = strlen(absolute);
        if (n && absolute[n-1] != '/') ++n;
        size_t length = strlen(path);
        if (n >= sizeof(absolute) || length >= sizeof(absolute) - n) {
            errno = ENAMETOOLONG;
            return -1;
        }
        absolute[n-1] = '/';
        memcpy(absolute+n, path, length+1);
        path = absolute;
    }
    if (strlen(path) >= sizeof(absolute)) { errno = ENAMETOOLONG; return -1; }
    int rc = cerulia_call3(SYS_CREATE_DIR, (uintptr_t)path, 0, 0);
    if (!rc) return 0;
    errno = rc == -3 ? EEXIST : rc == -2 ? EACCES : EIO;
    return -1;
}

typedef struct snapshot {
    struct snapshot *next;
    const unsigned char *data;
    size_t size, position;
    unsigned refs;
    int mapped, shared;
} snapshot;
static snapshot *files[ASSET_END - ASSET_FIRST], *all;
static unsigned char writable[ASSET_END - ASSET_FIRST];
static cerulia_mutex_t guard = CERULIA_MUTEX_INIT;
static void lock_files(void) { if (cerulia_mutex_lock(&guard)) abort(); }
static int done(int value, int error) {
    if (cerulia_mutex_unlock(&guard)) abort();
    if (error) errno = error;
    return value;
}
static size_t padded(size_t bytes) {
    return (bytes + CERULIA_PAGE_SIZE - 1) & ~(CERULIA_PAGE_SIZE - 1);
}
static void describe(struct stat *st, size_t size, mode_t mode) {
    memset(st, 0, sizeof(*st));
    st->st_size = size;
    st->st_mode = mode;
    st->st_nlink = 1;
    st->st_blksize = CERULIA_PAGE_SIZE;
    st->st_blocks = ((uint64_t)size + 511) / 512;
}
int stat(const char *name, struct stat *st) {
    struct { uint32_t size; uint8_t dir, padding[3]; } info;
    if (cerulia_call3(47u, (uintptr_t)name, (uintptr_t)&info, 0)) {
        errno = ENOENT;
        return -1;
    }
    describe(st, info.size, info.dir ? S_IFDIR | 0500 : S_IFREG | 0400);
    return 0;
}
// Cerulia volumes expose no symlink objects in the native file API.
int lstat(const char *name, struct stat *st) { return stat(name, st); }
int fstat(int fd, struct stat *st) {
    if (is_asset(fd)) {
        lock_files();
        snapshot *s = files[fd - ASSET_FIRST];
        if (!s) return done(-1, EBADF);
        describe(st, s->size, S_IFREG | (writable[fd - ASSET_FIRST] ? 0600 : 0400));
        if (s->shared) st->st_ino = (uintptr_t)s->data;
        return done(0, 0);
    }
    runtime_vm_share_info_t share;
    if (fd >= 3 && !cerulia_call3(SYS_VM_SHARE_INFO, fd, (uintptr_t)&share, 0)) {
        describe(st, share.bytes, S_IFREG | (share.flags & RUNTIME_VM_READ_ONLY ? 0400 : 0600));
        return 0;
    }
    if ((unsigned)fd <= 2) { describe(st, 0, S_IFCHR | 0600); return 0; }
    // Only the leader can access ordinary, mutable kernel file handles.
    off_t pos = lseek(fd, 0, SEEK_CUR);
    if (pos < 0) { errno = EBADF; return -1; }
    off_t size = lseek(fd, 0, SEEK_END);
    if (lseek(fd, pos, SEEK_SET) < 0 || size < 0) return -1;
    describe(st, size, S_IFREG | 0600);
    return 0;
}

// A descriptor and a whole-file mapping independently retain the same
// immutable frames. Removing the last reference must never lose a busy map.
static int release(snapshot *s) {
    if (s->refs || s->mapped) return 0;
    if (s->data && cerulia_call3(SYS_VM_EDIT, (uintptr_t)s->data, padded(s->size),
                                 RUNTIME_VM_UNMAP)) return -1;
    snapshot **link = &all;
    while (*link != s) link = &(*link)->next;
    *link = s->next;
    free(s);
    return 0;
}
static int install(snapshot *s, int minfd, int write_allowed) {
    for (int fd = minfd < ASSET_FIRST ? ASSET_FIRST : minfd; fd < ASSET_END; ++fd) {
        if (files[fd - ASSET_FIRST]) continue;
        files[fd - ASSET_FIRST] = s;
        writable[fd - ASSET_FIRST] = write_allowed;
        ++s->refs;
        return fd;
    }
    return -1;
}
// Chromium's writable region uses two handles to the same object. The
// read-only fd must remain read-only through dup(), even when the original
// pair is gone. Every mapping owns a separate kernel reference.
int cerulia_create_shared_memory(size_t size, int *readonly_fd) {
    if (!size || size > RUNTIME_VM_END - RUNTIME_VM_BASE) { errno = EINVAL; return -1; }
    snapshot *s = calloc(1, sizeof(*s));
    if (!s) { errno = ENOMEM; return -1; }
    s->size = size;
    s->shared = 1;
    lock_files();
    int fd = install(s, 0, 1);
    int ro = readonly_fd && fd >= 0 ? install(s, 0, 0) : -1;
    int error = EMFILE;
    if (fd >= 0 && (!readonly_fd || ro >= 0)) {
        int addr = cerulia_call3(SYS_VM_ALLOC, size, RUNTIME_VM_SHARED, 0);
        if (addr > 0) {
            s->data = (const unsigned char *)(uintptr_t)addr;
            s->next = all;
            all = s;
            if (readonly_fd) *readonly_fd = ro;
            return done(fd, 0);
        }
        error = ENOMEM;
    }
    if (fd >= 0) files[fd - ASSET_FIRST] = NULL;
    if (ro >= 0) files[ro - ASSET_FIRST] = NULL;
    free(s);
    return done(-1, error);
}

int asset_export_shared_fd(int fd) {
    if (!is_asset(fd)) { errno = EBADF; return -1; }
    lock_files();
    snapshot *s = files[fd - ASSET_FIRST];
    if (!s || !s->shared) return done(-1, EOPNOTSUPP);
    int result = cerulia_call3(SYS_VM_SHARE_EXPORT, (uintptr_t)s->data, padded(s->size),
                             writable[fd - ASSET_FIRST] ? 0 : RUNTIME_VM_READ_ONLY);
    return done(result, result < 0 ? EMFILE : 0);
}

int asset_open(const char *name) {
    struct stat st;
    if (stat(name, &st)) return -1;
    if (!S_ISREG(st.st_mode)) { errno = EISDIR; return -1; }
    if (st.st_size > RUNTIME_VM_END - RUNTIME_VM_BASE) { errno = EFBIG; return -1; }
    snapshot *s = calloc(1, sizeof(*s));
    if (!s) { errno = ENOMEM; return -1; }
    s->size = st.st_size;
    // Do not hold the descriptor mutex over storage I/O.
    if (s->size) {
        s->data = cerulia_file_map_ro(name, 0, s->size);
        if (!s->data) { free(s); errno = EIO; return -1; }
    }
    lock_files();
    s->next = all;
    all = s;
    int fd = install(s, 0, 0);
    if (fd < 0) release(s);
    return done(fd, fd < 0 ? EMFILE : 0);
}
int asset_close(int fd) {
    lock_files();
    snapshot *s = files[fd - ASSET_FIRST];
    if (!s) return done(-1, EBADF);
    --s->refs;
    if (release(s)) { ++s->refs; return done(-1, EBUSY); }
    files[fd - ASSET_FIRST] = NULL;
    return done(0, 0);
}
int fcntl(int fd, int op, ...) {
    if (!is_asset(fd)) {
        int flags = cerulia_call3(SYS_LOCAL_STREAM_CONTROL, fd, RUNTIME_STREAM_GET_FLAGS, 0);
        if (flags < 0) { errno = ENOTSUP; return -1; }
        if (op == F_GETFL) return O_RDWR | (flags & RUNTIME_STREAM_NONBLOCK ? O_NONBLOCK : 0);
        if (op == F_GETFD) return flags & RUNTIME_STREAM_CLOEXEC ? FD_CLOEXEC : 0;
        if (op != F_SETFL && op != F_SETFD && op != F_DUPFD && op != F_DUPFD_CLOEXEC) {
            errno = ENOTSUP; return -1;
        }
        va_list args;
        va_start(args, op);
        int value = va_arg(args, int);
        va_end(args);
        unsigned command;
        if (op == F_SETFL) {
            if (value & ~(O_ACCMODE | O_NONBLOCK)) { errno = EINVAL; return -1; }
            command = RUNTIME_STREAM_SET_NONBLOCK;
            value = value & O_NONBLOCK ? RUNTIME_STREAM_NONBLOCK : 0;
        } else if (op == F_SETFD) {
            if (value & ~FD_CLOEXEC) { errno = EINVAL; return -1; }
            command = RUNTIME_STREAM_SET_CLOEXEC;
            value = value & FD_CLOEXEC ? RUNTIME_STREAM_CLOEXEC : 0;
        } else {
            if (value < 0) { errno = EINVAL; return -1; }
            command = op == F_DUPFD ? RUNTIME_STREAM_DUP : RUNTIME_STREAM_DUP_CLOEXEC;
        }
        int rc = cerulia_call3(SYS_LOCAL_STREAM_CONTROL, fd, command, (unsigned)value);
        if (rc < 0) { errno = rc == -2 ? EMFILE : EBADF; return -1; }
        return rc;
    }
    lock_files();
    snapshot *s = files[fd - ASSET_FIRST];
    if (!s) return done(-1, EBADF);
    if (op == F_GETFL) return done(writable[fd - ASSET_FIRST] ? O_RDWR : O_RDONLY, 0);
    if (op == F_DUPFD || op == F_DUPFD_CLOEXEC) {
        va_list args;
        va_start(args, op);
        int minfd = va_arg(args, int);
        va_end(args);
        if (minfd < 0) return done(-1, EINVAL);
        int copy = install(s, minfd, writable[fd - ASSET_FIRST]);
        return done(copy, copy < 0 ? EMFILE : 0);
    }
    return done(-1, ENOTSUP);
}
int dup(int fd) { return fcntl(fd, F_DUPFD, 0); }
ssize_t asset_read(int fd, void *buf, size_t size, off_t at) {
    lock_files();
    snapshot *s = files[fd - ASSET_FIRST];
    if (!s) return done(-1, EBADF);
    if (at >= (off_t)s->size) return done(0, 0);
    size_t start = at < 0 ? s->position : (size_t)at;
    if (start >= s->size) return done(0, 0);
    if (size > s->size - start) size = s->size - start;
    if (size) memcpy(buf, s->data + start, size);
    if (at < 0) s->position += size;
    return done(size, 0);
}
off_t asset_seek(int fd, off_t offset, int whence) {
    lock_files();
    snapshot *s = files[fd - ASSET_FIRST];
    if (!s) return done(-1, EBADF);
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) return done(-1, EINVAL);
    off_t base = whence == SEEK_END ? s->size : whence == SEEK_CUR ? s->position : 0;
    if (offset < -base || offset > INT_MAX - base) return done(-1, EINVAL);
    s->position = base + offset;
    return done(s->position, 0);
}
void *asset_map(int fd, off_t offset, size_t length, int prot, int flags) {
    runtime_vm_share_info_t share;
    if (!is_asset(fd) && fd >= 3 &&
        !cerulia_call3(SYS_VM_SHARE_INFO, fd, (uintptr_t)&share, 0)) {
        if (offset || !length || length > share.bytes || padded(length) != share.bytes ||
            flags != MAP_SHARED || (prot != PROT_READ && prot != (PROT_READ | PROT_WRITE))) {
            errno = EOPNOTSUPP;
            return MAP_FAILED;
        }
        if ((share.flags & RUNTIME_VM_READ_ONLY) && (prot & PROT_WRITE)) {
            errno = EACCES;
            return MAP_FAILED;
        }
        int result = cerulia_call3(SYS_VM_SHARE_MAP, fd, prot == PROT_READ ? RUNTIME_VM_READ_ONLY : 0, 0);
        if (result < 0) { errno = EIO; return MAP_FAILED; }
        return (void *)(uintptr_t)result;
    }
    if (!is_asset(fd) || (flags != MAP_PRIVATE && flags != MAP_SHARED) ||
        (prot != PROT_READ && prot != (PROT_READ | PROT_WRITE))) {
        errno = ENOTSUP;
        return MAP_FAILED;
    }
    lock_files();
    snapshot *s = files[fd - ASSET_FIRST];
    if (!s || !length || offset < 0 || offset % CERULIA_PAGE_SIZE ||
        offset >= (off_t)s->size || length > padded(s->size) - offset) {
        done(-1, s ? EINVAL : EBADF);
        return MAP_FAILED;
    }
    void *p;
    if (flags == MAP_SHARED && (prot & PROT_WRITE) && !writable[fd - ASSET_FIRST]) {
        done(-1, EACCES);
        return MAP_FAILED;
    }
    if (s->shared && flags == MAP_SHARED) {
        int result = cerulia_call3(SYS_VM_ALIAS, (uintptr_t)s->data + offset, padded(length),
                                   prot == PROT_READ ? RUNTIME_VM_READ_ONLY : 0);
        done(0, result < 0 ? ENOMEM : 0);
        return result < 0 ? MAP_FAILED : (void *)(uintptr_t)result;
    }
    if (!s->shared && !offset && length >= s->size && !s->mapped && prot == PROT_READ) {
        p = (void *)s->data;
        s->mapped = 1;
    } else {
        // Independent views, including private copies, must have distinct
        // addresses. The kernel has already zeroed the final page's tail.
        p = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            memcpy(p, s->data + offset, length);
            if (prot == PROT_READ && mprotect(p, length, PROT_READ)) {
                cerulia_call3(SYS_VM_EDIT, (uintptr_t)p, padded(length), RUNTIME_VM_UNMAP);
                p = MAP_FAILED;
            }
        }
    }
    done(0, 0);
    return p;
}
int asset_unmap(void *addr, size_t bytes) {
    lock_files();
    for (snapshot *s = all; s; s = s->next) {
        if (s->data != addr || !addr) continue;
        if (!s->mapped || padded(s->size) != bytes) return done(-1, EINVAL);
        s->mapped = 0;
        if (release(s)) { s->mapped = 1; return done(-1, EBUSY); }
        return done(0, 0);
    }
    return done(1, 0);
}
