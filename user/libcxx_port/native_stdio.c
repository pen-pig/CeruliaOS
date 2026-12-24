/* musl 1.2.5 portable printf/stdio code with Cerulia's fd ABI, NOT musl's
 * Linux syscall layer or thread control block. All streams are unbuffered;
 * vfprintf can still install its temporary output buffer under the lock. */
#include <stdio_impl.h>
#include "runtime_sync.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "chromium_port/native_assets.h"

// Only the browser SDK supplies these process-local snapshot handles.
// Keep the standalone CRT's existing direct kernel-fd path.
#pragma weak asset_open
#pragma weak asset_close
#pragma weak asset_read
#pragma weak asset_seek

static _Thread_local int last_error;
int *__errno_location(void) { return &last_error; }
int *___errno_location(void) { return &last_error; }

struct extra {
    cerulia_mutex_t mutex;
    unsigned owner;
    unsigned char backing[UNGET+1];
};
struct stream { FILE file; struct extra extra; };

int __lockfile(FILE *f) {
    struct extra *e = f->cookie;
    unsigned tid = cerulia_call3(SYS_GETTID, 0, 0, 0);
    if (__atomic_load_n(&e->owner, __ATOMIC_RELAXED) == tid) return 0;
    if (cerulia_mutex_lock(&e->mutex)) abort();
    __atomic_store_n(&e->owner, tid, __ATOMIC_RELAXED);
    return 1;
}
void __unlockfile(FILE *f) {
    __atomic_store_n(&((struct extra *)f->cookie)->owner, 0, __ATOMIC_RELAXED);
    if (cerulia_mutex_unlock(&((struct extra *)f->cookie)->mutex)) abort();
}

static size_t emit(int fd, const unsigned char *p, size_t n) {
    size_t done = 0;
    while (done < n) {
        size_t chunk = n-done > 65536 ? 65536 : n-done;
        int k = cerulia_call3(1, fd, (uintptr_t)(p+done), chunk);
        if (k <= 0 || (unsigned)k > chunk) break;
        done += k;
    }
    return done;
}
static size_t output(FILE *f, const unsigned char *p, size_t n) {
    size_t pending = f->wpos ? (size_t)(f->wpos-f->wbase) : 0;
    size_t written = 0;
    if (emit(f->fd, f->wbase, pending) == pending) {
        written = emit(f->fd, p, n);
        if (written == n) {
            f->wbase = f->wpos = f->buf;
            f->wend = f->buf + f->buf_size;
            return written;
        }
    }
    f->wend = f->wbase = f->wpos = NULL;
    f->flags |= F_ERR;
    errno = EIO;
    return written;
}
static size_t input(FILE *f, unsigned char *p, size_t n) {
    if (!n) return 0;
    int snapshot = asset_read && is_asset(f->fd);
    int k = snapshot ? asset_read(f->fd, p, n, -1)
                     : cerulia_call3(0, f->fd, (uintptr_t)p, n > 65536 ? 65536 : n);
    if (k > 0) return k;
    f->flags |= k ? F_ERR : F_EOF;
    if (k && !snapshot) errno = EIO;
    return 0;
}
static off_t seek(FILE *f, off_t n, int whence) {
    if (asset_seek && is_asset(f->fd)) return asset_seek(f->fd, n, whence);
    if (n < INT_MIN || n > INT_MAX) { errno = EOVERFLOW; return -1; }
    int k = cerulia_call3(19, f->fd, (int)n, whence);
    if (k < 0) errno = EIO;
    return k;
}

#define STREAM(s, num, bits) { .fd=(num), .flags=(bits), .lbf=-1, \
    .read=input, .write=output, .seek=seek, .buf=(s)->backing+UNGET, .cookie=(s) }
static struct extra in, out, err;
FILE __stdin_FILE = STREAM(&in, 0, F_PERM|F_NOWR);
FILE __stdout_FILE = STREAM(&out, 1, F_PERM|F_NORD);
FILE __stderr_FILE = STREAM(&err, 2, F_PERM|F_NORD);
#undef stdin
#undef stdout
#undef stderr
FILE *const stdin = &__stdin_FILE;
FILE *const stdout = &__stdout_FILE;
FILE *const stderr = &__stderr_FILE;

static int stream_mode(const char *mode) {
    if (!mode || !*mode || !strchr("rwa", *mode)) return -1;
    int access = *mode == 'r' ? 0 : 1;
    int flags = *mode == 'r' ? 0 : 0x40 | (*mode == 'w' ? 0x200 : 0x400);
    for (const char *p=mode+1; *p; ++p) {
        if (*p == '+') access = 2;
        else if (*p == 'x' && *mode == 'w') flags |= 0x80;
        else if (*p != 'b' && *p != 'e') return -1;
    }
    return flags | access;
}

static FILE *make_stream(int fd, int access) {
    struct stream *s = calloc(1, sizeof(*s));
    if (!s) { errno = ENOMEM; return NULL; }
    s->file = (FILE)STREAM(&s->extra, fd, access == 0 ? F_NOWR : access == 1 ? F_NORD : 0);
    return &s->file;
}

FILE *fdopen(int fd, const char *mode) {
    int flags = stream_mode(mode);
    if (flags < 0) { errno = EINVAL; return NULL; }
    // Never truncate, reopen by name, or take ownership on failure.
    if (asset_seek && is_asset(fd)) {
        if (flags) { errno = EACCES; return NULL; }
        if (asset_seek(fd, 0, SEEK_CUR) < 0) return NULL;
    } else {
        if (flags & 0x400) { errno = ENOTSUP; return NULL; }
        if (fd < 0 || (fd > 2 && cerulia_call3(19, fd, 0, SEEK_CUR) < 0)) {
            errno = EBADF;
            return NULL;
        }
    }
    return make_stream(fd, flags & 3);
}

FILE *fopen(const char *path, const char *mode) {
    int flags = stream_mode(mode);
    if (!path || flags < 0) { errno = EINVAL; return NULL; }
    int snapshot = !flags && asset_open;
    int fd = snapshot ? asset_open(path) : cerulia_call3(5, (uintptr_t)path, flags, 0);
    if (fd < 0) { if (!snapshot) errno = EIO; return NULL; }
    FILE *stream = make_stream(fd, flags & 3);
    if (!stream) {
        if (snapshot) asset_close(fd);
        else cerulia_call3(6, fd, 0, 0);
        errno = ENOMEM;
    }
    return stream;
}

int setvbuf(FILE *restrict f, char *restrict buf, int mode, size_t size) {
    (void)buf;
    (void)size;
    if (mode != _IONBF) { errno = ENOTSUP; return -1; }
    f->buf_size = 0;
    f->lbf = EOF;
    return 0;
}

int fflush(FILE *f) {
    if (!f) return 0;  /* no retained output buffers */
    FLOCK(f);
    int rc = 0;
    if (f->wpos && f->wpos != f->wbase) {
        output(f, NULL, 0);
        if (!f->wpos) rc = EOF;
    }
    FUNLOCK(f);
    return rc;
}
int fclose(FILE *f) {
    int snapshot = f && asset_close && is_asset(f->fd);
    if (!f || (f->flags & F_PERM) ||
        (!snapshot && cerulia_call3(SYS_GETTID,0,0,0) != cerulia_call3(45,0,0,0))) {
        errno = EBADF;
        return EOF;
    }
    int rc = fflush(f);
    if (snapshot) {
        if (asset_close(f->fd) < 0) rc = EOF;
    } else if (cerulia_call3(6,f->fd,0,0) < 0) { errno = EIO; rc = EOF; }
    free(f);
    return rc;
}

int fgetc(FILE *f) {
    unsigned char c;
    return fread(&c, 1, 1, f) ? c : EOF;
}
int fputc(int c, FILE *f) {
    unsigned char ch = (unsigned char)c;
    return fwrite(&ch, 1, 1, f) ? ch : EOF;
}

int getc(FILE *f) { return fgetc(f); }
void setbuf(FILE *f, char *buf) { (void)setvbuf(f, buf, buf ? _IOFBF : _IONBF, BUFSIZ); }

// This runtime's only multibyte encoding is UTF-8, with no shift state.
int wctomb(char *s, wchar_t wc) {
    uint32_t c = (uint32_t)wc;
    if (!s) return 0;
    if (c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) { errno = EILSEQ; return -1; }
    int n = c<128 ? 1 : c<2048 ? 2 : c<65536 ? 3 : 4;
    for (int i=n-1; i>0; --i) { s[i]=0x80 | (c & 63); c >>= 6; }
    s[0] = c | (n==1 ? 0 : n==2 ? 0xc0 : n==3 ? 0xe0 : 0xf0);
    return n;
}


#undef putc
int putc(int c, FILE *stream) {
    return fputc(c, stream);
}

void perror(const char *prefix) {
    int saved = errno;
    const char *message = strerror(saved);
    if (prefix && *prefix)
        fprintf(stderr, "%s: %s\n", prefix, message);
    else
        fprintf(stderr, "%s\n", message);
    errno = saved;
}
