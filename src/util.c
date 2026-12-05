#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_UTIL_COLD __attribute__((cold, minsize))
#else
#define CLEFT_UTIL_COLD __attribute__((cold))
#endif

void cleft_buf_init(cleft_buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

CLEFT_UTIL_COLD void cleft_buf_free(cleft_buf *b) {
    free(b->data);
    cleft_buf_init(b);
}

void cleft_buf_reset(cleft_buf *b) {
    b->len = 0;
    if (b->data != NULL) {
        b->data[0] = '\0';
    }
}

int cleft_buf_reserve(cleft_buf *b, size_t add) {
    if (add > SIZE_MAX - b->len - 1) {
        return CLEFT_ERR_NOMEM;
    }
    return cleft_vec_grow((void **)&b->data, &b->cap, b->len + add + 1, 1, 256) ? CLEFT_OK : CLEFT_ERR_NOMEM;
}

int cleft_buf_append(cleft_buf *b, const void *data, size_t len) {
    if (cleft_buf_reserve(b, len) != CLEFT_OK) {
        return CLEFT_ERR_NOMEM;
    }
    if (len > 0) {
        memcpy(b->data + b->len, data, len);
        b->len += len;
    }
    b->data[b->len] = '\0';
    return CLEFT_OK;
}

int cleft_buf_append_str(cleft_buf *b, const char *s) {
    return cleft_buf_append(b, s, strlen(s));
}

int cleft_buf_append_ch(cleft_buf *b, char c) {
    return cleft_buf_append(b, &c, 1);
}

CLEFT_UTIL_COLD int cleft_buf_vappendf(cleft_buf *b, const char *fmt, va_list ap) {
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap_copy);
    va_end(ap_copy);
    if (needed < 0) {
        return CLEFT_ERR_GENERIC;
    }
    if (cleft_buf_reserve(b, (size_t)needed) != CLEFT_OK) {
        return CLEFT_ERR_NOMEM;
    }
    vsnprintf(b->data + b->len, (size_t)needed + 1, fmt, ap);
    b->len += (size_t)needed;
    return CLEFT_OK;
}

CLEFT_UTIL_COLD int cleft_buf_appendf(cleft_buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = cleft_buf_vappendf(b, fmt, ap);
    va_end(ap);
    return rc;
}

void cleft_arena_init(cleft_arena *a, size_t block_size) {
    a->head = NULL;
    a->default_block_size = block_size >= 4096 ? block_size : 65536;
}

CLEFT_UTIL_COLD void cleft_arena_free(cleft_arena *a) {
    cleft_arena_block *cur = a->head;
    while (cur != NULL) {
        cleft_arena_block *next = cur->next;
        free(cur);
        cur = next;
    }
    a->head = NULL;
}

void *cleft_arena_alloc(cleft_arena *a, size_t size, size_t align) {
    if (align == 0) {
        align = 8;
    }
    if (size == 0) {
        size = 1;
    }
    cleft_arena_block *b = a->head;
    if (b != NULL) {
        size_t mask = align - 1;
        size_t aligned = (b->used + mask) & ~mask;
        if (aligned >= b->used && aligned <= b->cap && size <= b->cap - aligned) {
            void *ptr = b->data + aligned;
            b->used = aligned + size;
            return ptr;
        }
    }
    size_t cap = a->default_block_size;
    if (size + align > cap) {
        cap = size + align;
    }
    cleft_arena_block *nb = malloc(sizeof(cleft_arena_block) + cap);
    if (nb == NULL) {
        return NULL;
    }
    nb->next = a->head;
    nb->used = size;
    nb->cap = cap;
    a->head = nb;
    return nb->data;
}

char *cleft_arena_strndup(cleft_arena *a, const char *s, size_t len) {
    char *out = cleft_arena_alloc(a, len + 1, 1);
    if (out == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(out, s, len);
    }
    out[len] = '\0';
    return out;
}

char *cleft_arena_strdup(cleft_arena *a, const char *s) {
    return cleft_arena_strndup(a, s, strlen(s));
}

uint16_t cleft_get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

uint32_t cleft_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

uint64_t cleft_get_be64(const uint8_t *p) {
    return ((uint64_t)cleft_get_be32(p) << 32) | (uint64_t)cleft_get_be32(p + 4);
}

void cleft_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

void cleft_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

void cleft_put_be64(uint8_t *p, uint64_t v) {
    cleft_put_be32(p, (uint32_t)(v >> 32));
    cleft_put_be32(p + 4, (uint32_t)(v & 0xffffffffu));
}

CLEFT_UTIL_COLD void cleft_oid_to_hex(const cleft_oid *oid, char *out) {
    static const char lut[] = "0123456789abcdef";
    for (size_t i = 0; i < oid->len; i++) {
        out[i * 2] = lut[oid->bytes[i] >> 4];
        out[i * 2 + 1] = lut[oid->bytes[i] & 0x0fu];
    }
    out[oid->len * 2] = '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    unsigned lc = ((unsigned char)c | 0x20u) - 'a';
    return lc < 6u ? (int)(lc + 10u) : -1;
}

int cleft_oid_from_hex(const char *hex, size_t hex_len, cleft_hash_alg alg, cleft_oid *out) {
    size_t expect = cleft_oid_hexsz(alg);
    if (hex_len != expect) {
        return CLEFT_ERR_FORMAT;
    }
    size_t rawsz = expect / 2;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->len = (uint8_t)rawsz;
    }
    for (size_t i = 0; i < rawsz; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return CLEFT_ERR_FORMAT;
        }
        if (out != NULL) {
            out->bytes[i] = (uint8_t)((hi << 4) | lo);
        }
    }
    return CLEFT_OK;
}

bool cleft_oid_eq(const cleft_oid *a, const cleft_oid *b) {
    return a->len == b->len && memcmp(a->bytes, b->bytes, a->len) == 0;
}

bool cleft_oid_is_zero(const cleft_oid *oid) {
    for (size_t i = 0; i < oid->len; i++) {
        if (oid->bytes[i] != 0) {
            return false;
        }
    }
    return true;
}

int cleft_oid_cmp(const cleft_oid *a, const cleft_oid *b) {
    if (a->len != b->len) {
        return a->len < b->len ? -1 : 1;
    }
    return memcmp(a->bytes, b->bytes, a->len);
}

double cleft_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

void cleft_bump_nofile(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return;
    }
    rlim_t target = 16384;
    if (rl.rlim_max != RLIM_INFINITY && target > rl.rlim_max) {
        target = rl.rlim_max;
    }
    if (rl.rlim_cur < target) {
        rl.rlim_cur = target;
        (void)setrlimit(RLIMIT_NOFILE, &rl);
    }
}

int cleft_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) {
        return 4;
    }
    if (n > 128) {
        return 128;
    }
    return (int)n;
}

bool cleft_path_is_safe(const char *path, size_t len) {
    if (len == 0 || len >= CLEFT_PATH_MAX || path[0] == '/' || path[len - 1] == '/') {
        return false;
    }
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && path[i] != '/') {
            if (path[i] == '\0') {
                return false;
            }
            i++;
        }
        size_t seg_len = i - start;
        if (seg_len == 0 || (path[start] == '.' && (seg_len == 1 || (seg_len == 2 && path[start + 1] == '.') || cleft_str_eq_ci_n(path + start, seg_len, ".git")))) {
            return false;
        }
        if (i < len) {
            i++;
        }
    }
    return true;
}

CLEFT_UTIL_COLD char *cleft_path_join_alloc(const char *a, const char *b) {
    int err = EINVAL;
    if (a != NULL && a[0] != '\0' && b != NULL) {
        char *p = malloc(CLEFT_PATH_MAX);
        if (p == NULL) {
            err = ENOMEM;
        } else if (cleft_path_join(p, CLEFT_PATH_MAX, a, b) == CLEFT_OK) {
            return p;
        } else {
            free(p);
            err = ENAMETOOLONG;
        }
    }
    errno = err;
    return NULL;
}

size_t cleft_path_trim_len(const char *s) {
    size_t len = strlen(s);
    while (len > 1 && s[len - 1] == '/') {
        len--;
    }
    return len;
}

CLEFT_UTIL_COLD int cleft_path_join(char *out, size_t out_sz, const char *a, const char *b) {
    size_t alen = cleft_path_trim_len(a);
    while (*b == '/') {
        b++;
    }
    size_t blen = strlen(b);
    bool need_slash = !(alen == 1 && a[0] == '/');
    size_t total = alen + (need_slash ? 1 : 0) + blen;
    if (total + 1 > out_sz) {
        return CLEFT_ERR_FORMAT;
    }
    memmove(out, a, alen);
    size_t pos = alen;
    if (need_slash) {
        out[pos++] = '/';
    }
    memcpy(out + pos, b, blen);
    out[pos + blen] = '\0';
    return CLEFT_OK;
}

CLEFT_UTIL_COLD int cleft_path_dirname(const char *path, char *out, size_t out_sz) {
    size_t len = cleft_path_trim_len(path);
    while (len > 0 && path[len - 1] != '/') {
        len--;
    }
    if (len == 0) {
        if (out_sz < 2) {
            return CLEFT_ERR_FORMAT;
        }
        memcpy(out, ".", 2);
        return CLEFT_OK;
    }
    size_t dlen = len > 1 ? len - 1 : 1;
    if (dlen + 1 > out_sz) {
        return CLEFT_ERR_FORMAT;
    }
    memmove(out, path, dlen);
    out[dlen] = '\0';
    return CLEFT_OK;
}

CLEFT_UTIL_COLD int cleft_path_realpath(const char *path, char *out, size_t out_sz) {
    char tmp[PATH_MAX];
    if (realpath(path, tmp) == NULL) {
        return CLEFT_ERR_IO;
    }
    size_t len = strlen(tmp);
    if (len + 1 > out_sz) {
        return CLEFT_ERR_FORMAT;
    }
    memcpy(out, tmp, len + 1);
    return CLEFT_OK;
}

int cleft_path_make_abs(const char *path, char *out, size_t out_sz) {
    if (path[0] == '/') {
        size_t len = cleft_path_trim_len(path);
        if (len + 1 > out_sz) {
            return CLEFT_ERR_FORMAT;
        }
        memmove(out, path, len);
        out[len] = '\0';
        return CLEFT_OK;
    }
    char *cwd = malloc(CLEFT_PATH_MAX);
    if (cwd == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    int rc = CLEFT_ERR_IO;
    if (getcwd(cwd, CLEFT_PATH_MAX) != NULL) {
        rc = cleft_path_join(cwd, CLEFT_PATH_MAX, cwd, path) != CLEFT_OK
            ? CLEFT_ERR_FORMAT
            : cleft_path_make_abs(cwd, out, out_sz);
    }
    free(cwd);
    return rc;
}

static size_t split_path_segs(char *buf, char **segs, size_t max_segs) {
    size_t n = 0;
    for (char *p = buf; *p != '\0';) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        char *start = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        if (*p == '/') {
            *p++ = '\0';
        }
        if (n < max_segs) {
            segs[n++] = start;
        }
    }
    return n;
}

CLEFT_UTIL_COLD int cleft_path_relpath(const char *from_dir, const char *to_path, char *out, size_t out_sz) {
    char a_copy[CLEFT_PATH_MAX];
    char b_copy[CLEFT_PATH_MAX];
    if (cleft_path_make_abs(from_dir, a_copy, sizeof(a_copy)) != CLEFT_OK ||
        cleft_path_make_abs(to_path, b_copy, sizeof(b_copy)) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    char *a_segs[512];
    char *b_segs[512];
    size_t na = split_path_segs(a_copy, a_segs, 512);
    size_t nb = split_path_segs(b_copy, b_segs, 512);
    size_t common = 0;
    while (common < na && common < nb && strcmp(a_segs[common], b_segs[common]) == 0) {
        common++;
    }
    size_t up = na - common;
    size_t total_segs = up + (nb - common);
    size_t pos = 0;
    if (total_segs == 0) {
        if (out_sz < 2) {
            return CLEFT_ERR_FORMAT;
        }
        out[0] = '.';
        out[1] = '\0';
        return CLEFT_OK;
    }
    for (size_t i = 0; i < total_segs; i++) {
        const char *seg = i < up ? ".." : b_segs[common + (i - up)];
        size_t sl = strlen(seg);
        if (pos + (i > 0 ? 1u : 0u) + sl + 1 > out_sz) {
            return CLEFT_ERR_FORMAT;
        }
        if (i > 0) {
            out[pos++] = '/';
        }
        memcpy(out + pos, seg, sl);
        pos += sl;
    }
    out[pos] = '\0';
    return CLEFT_OK;
}

CLEFT_UTIL_COLD int cleft_mkdir_p(const char *path, mode_t mode) {
    size_t len = cleft_path_trim_len(path);
    if (len == 0 || len >= CLEFT_PATH_MAX) {
        return CLEFT_ERR_FORMAT;
    }
    char *tmp = cleft_strdup_n(path, len);
    if (tmp == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    int rc = CLEFT_OK;
    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char saved = tmp[i];
            tmp[i] = '\0';
            if (mkdirat(AT_FDCWD, tmp, mode) != 0 && errno != EEXIST) {
                rc = CLEFT_ERR_IO;
                break;
            }
            tmp[i] = saved;
        }
    }
    free(tmp);
    return rc;
}

static CLEFT_UTIL_COLD int rm_rf_at(int parent_fd, const char *name) {
    struct stat st;
    if (fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? CLEFT_OK : CLEFT_ERR_IO;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlinkat(parent_fd, name, 0) != 0 && errno != ENOENT) {
            return CLEFT_ERR_IO;
        }
        return CLEFT_OK;
    }
    if ((st.st_mode & 0700u) != 0700u &&
        fchmodat(parent_fd, name, (mode_t)((st.st_mode & 0777u) | 0700u), 0) != 0) {
        return CLEFT_ERR_IO;
    }
    int dirfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirfd < 0) {
        return CLEFT_ERR_IO;
    }
    DIR *d = fdopendir(dirfd);
    if (d == NULL) {
        close(dirfd);
        return CLEFT_ERR_IO;
    }
    int child_rc = CLEFT_OK;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (cleft_is_dot_dir(ent->d_name)) {
            continue;
        }
        int r = rm_rf_at(dirfd, ent->d_name);
        if (r != CLEFT_OK && child_rc == CLEFT_OK) {
            child_rc = r;
        }
    }
    closedir(d);
    if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        return CLEFT_ERR_IO;
    }
    return child_rc;
}

CLEFT_UTIL_COLD int cleft_rm_rf(const char *path) {
    return rm_rf_at(AT_FDCWD, path);
}

CLEFT_UTIL_COLD int cleft_write_all(int fd, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t rem = len;
    while (rem > 0) {
        ssize_t n = write(fd, p, rem);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return CLEFT_ERR_IO;
        }
        p += (size_t)n;
        rem -= (size_t)n;
    }
    return CLEFT_OK;
}

CLEFT_UTIL_COLD int cleft_write_file_locked(const char *path, const char *lock_path, const void *data, size_t len, mode_t mode) {
    int fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        return CLEFT_ERR_IO;
    }
    int rc = cleft_write_all(fd, data, len);
    if (close(fd) != 0 && rc == CLEFT_OK) {
        rc = CLEFT_ERR_IO;
    }
    if (rc == CLEFT_OK && rename(lock_path, path) != 0) {
        rc = CLEFT_ERR_IO;
    }
    if (rc != CLEFT_OK) {
        unlink(lock_path);
    }
    return rc;
}

static CLEFT_UTIL_COLD int write_file_suffixed(const char *path, bool dotlock, const void *data, size_t len, mode_t mode) {
    cleft_buf lp;
    cleft_buf_init(&lp);
    int rc = dotlock
        ? cleft_buf_appendf(&lp, "%s.lock", path)
        : cleft_buf_appendf(&lp, "%s.cleft.%ld.tmp", path, (long)getpid());
    if (rc == CLEFT_OK) {
        rc = lp.len >= CLEFT_PATH_MAX
            ? CLEFT_ERR_FORMAT
            : cleft_write_file_locked(path, lp.data, data, len, mode);
    }
    cleft_buf_free(&lp);
    return rc;
}

CLEFT_UTIL_COLD int cleft_write_file_dotlock(const char *path, const void *data, size_t len, mode_t mode) {
    return write_file_suffixed(path, true, data, len, mode);
}

CLEFT_UTIL_COLD int cleft_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    return write_file_suffixed(path, false, data, len, mode);
}

CLEFT_UTIL_COLD int cleft_mmap_readonly(const char *path, size_t min_size, uint8_t **map_out, size_t *len_out, struct stat *st_out) {
    *map_out = NULL;
    *len_out = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? CLEFT_ERR_NOTFOUND : CLEFT_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return CLEFT_ERR_IO;
    }
    if (st_out != NULL) {
        *st_out = st;
    }
    if (st.st_size < (off_t)min_size) {
        close(fd);
        return min_size > 1 ? CLEFT_ERR_FORMAT : CLEFT_ERR_IO;
    }
    size_t sz = (size_t)st.st_size;
    void *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) {
        return CLEFT_ERR_IO;
    }
    *map_out = (uint8_t *)m;
    *len_out = sz;
    return CLEFT_OK;
}

CLEFT_UTIL_COLD ssize_t cleft_read_prefix(const char *path, uint8_t *buf, size_t max_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    size_t got = 0;
    while (got < max_len) {
        ssize_t r = read(fd, buf + got, max_len - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r < 0) {
                int saved = errno;
                close(fd);
                errno = saved;
                return -1;
            }
            break;
        }
        got += (size_t)r;
    }
    close(fd);
    return (ssize_t)got;
}

CLEFT_UTIL_COLD int cleft_read_entire_file(const char *path, uint8_t **out_data, size_t *out_len) {
    *out_data = NULL;
    *out_len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? CLEFT_ERR_NOTFOUND : CLEFT_ERR_IO;
    }
    uint8_t *buf = NULL;
    size_t cap = 0;
    size_t len = 0;
    int rc = CLEFT_ERR_IO;
    for (;;) {
        if (len + 1 >= cap && !cleft_vec_grow((void **)&buf, &cap, len + 2, 1, 4096)) {
            rc = CLEFT_ERR_NOMEM;
            goto fail;
        }
        ssize_t r = read(fd, buf + len, cap - 1 - len);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            if (r < 0) {
                goto fail;
            }
            break;
        }
        len += (size_t)r;
    }
    close(fd);
    buf[len] = '\0';
    *out_data = buf;
    *out_len = len;
    return CLEFT_OK;
fail: {
    int *ep = &errno;
    int saved = *ep;
    free(buf);
    close(fd);
    *ep = saved;
    return rc;
}
}

static CLEFT_UTIL_COLD void exec_git_argv(const char *subcmd, const char *const *argv, size_t n) {
    size_t pre = subcmd != NULL ? 2 : 1;
    char **exec_argv = malloc((n + pre + 1) * sizeof(char *));
    if (exec_argv != NULL) {
        exec_argv[0] = (char *)"git";
        if (subcmd != NULL) {
            exec_argv[1] = (char *)subcmd;
        }
        memcpy(exec_argv + pre, argv, n * sizeof(char *));
        exec_argv[pre + n] = NULL;
        execvp("git", exec_argv);
    }
}

CLEFT_UTIL_COLD int cleft_run_git(const char *cwd, const char *const *argv, cleft_buf *stdout_buf, cleft_buf *stderr_buf, const void *stdin_data, size_t stdin_len) {
    int pipes[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
    cleft_buf *rbufs[3] = {NULL, stdout_buf, stderr_buf};
    for (int k = 0; k < 3; k++) {
        if ((k == 0 ? stdin_data != NULL : rbufs[k] != NULL) && pipe(pipes[k]) != 0) {
            goto fail_pipes;
        }
    }
    pid_t pid = fork();
    if (pid < 0) {
fail_pipes:
        for (int k = 0; k < 3; k++) {
            if (pipes[k][0] >= 0) {
                close(pipes[k][0]);
                close(pipes[k][1]);
            }
        }
        return -1;
    }
    if (pid == 0) {
        if (cwd != NULL && chdir(cwd) != 0) {
            _exit(127);
        }
        for (int k = 0; k < 3; k++) {
            int fd = pipes[k][k != 0];
            if (fd >= 0) {
                dup2(fd, k);
                close(pipes[k][0]);
                close(pipes[k][1]);
            } else if (k == 0 && (fd = open("/dev/null", O_RDONLY)) >= 0) {
                dup2(fd, 0);
                close(fd);
            }
        }
        size_t n = 0;
        while (argv[n] != NULL) {
            n++;
        }
        exec_git_argv(NULL, argv, n);
        _exit(127);
    }

    struct pollfd pfds[3];
    int open_fds = 0;
    for (int k = 0; k < 3; k++) {
        int child_end = k != 0;
        if (pipes[k][child_end] >= 0) {
            close(pipes[k][child_end]);
        }
        pfds[k].fd = pipes[k][1 - child_end];
        pfds[k].events = k == 0 ? POLLOUT : POLLIN;
        if (pfds[k].fd >= 0) {
            open_fds++;
        }
    }
    if (pfds[0].fd >= 0) {
        int flags = fcntl(pfds[0].fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(pfds[0].fd, F_SETFL, flags | O_NONBLOCK);
        }
    }

    size_t stdin_off = 0;
    uint8_t tmp[2048];
    while (open_fds > 0) {
        if (poll(pfds, 3, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int k = 0; k < 3; k++) {
            if (pfds[k].fd < 0 || pfds[k].revents == 0) {
                continue;
            }
            bool done = false;
            if (k == 0) {
                if (stdin_off < stdin_len) {
                    ssize_t w = write(pfds[0].fd, (const uint8_t *)stdin_data + stdin_off, stdin_len - stdin_off);
                    if (w > 0) {
                        stdin_off += (size_t)w;
                    } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        done = true;
                    }
                }
                if (stdin_off >= stdin_len) {
                    done = true;
                }
            } else {
                ssize_t r = read(pfds[k].fd, tmp, sizeof(tmp));
                if (r > 0) {
                    (void)cleft_buf_append(rbufs[k], tmp, (size_t)r);
                } else if (r == 0 || errno != EINTR) {
                    done = true;
                }
            }
            if (done) {
                close(pfds[k].fd);
                pfds[k].fd = -1;
                open_fds--;
            }
        }
    }
    for (int k = 0; k < 3; k++) {
        if (pfds[k].fd >= 0) {
            close(pfds[k].fd);
        }
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

CLEFT_UTIL_COLD void cleft_exec_git_worktree(int argc, char **argv) {
    exec_git_argv("worktree", (const char *const *)(argv + 1), argc > 1 ? (size_t)(argc - 1) : 0);
    fprintf(stderr, "execvp git: %s\n", strerror(errno));
    _exit(127);
}

CLEFT_UTIL_COLD void cleft_json_append_escaped(cleft_buf *out, const char *s) {
    static const char k_from[] = "\"\\\b\f\n\r\t";
    static const char k_to[] = "\"\\bfnrt";
    (void)cleft_buf_append_ch(out, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        const char *hit = strchr(k_from, (int)*p);
        if (hit != NULL) {
            char esc[2] = {'\\', k_to[hit - k_from]};
            (void)cleft_buf_append(out, esc, 2);
        } else if (*p < 0x20) {
            (void)cleft_buf_appendf(out, "\\u%04x", (unsigned)*p);
        } else {
            (void)cleft_buf_append_ch(out, (char)*p);
        }
    }
    (void)cleft_buf_append_ch(out, '"');
}

CLEFT_UTIL_COLD __attribute__((noinline)) void cleft_json_append_kv(cleft_buf *out, const char *prefix, const char *val) {
    (void)cleft_buf_append_str(out, prefix);
    if (val == NULL) {
        (void)cleft_buf_append_str(out, "null");
    } else {
        cleft_json_append_escaped(out, val);
    }
}

bool cleft_path_is_within(const char *root_abs, const char *candidate_abs) {
    size_t rlen = cleft_path_trim_len(root_abs);
    if (rlen == 1 && root_abs[0] == '/') {
        return candidate_abs[0] == '/';
    }
    if (strncmp(candidate_abs, root_abs, rlen) != 0) {
        return false;
    }
    return candidate_abs[rlen] == '\0' || candidate_abs[rlen] == '/';
}

static bool normalize_abs_inplace(char *buf) {
    if (buf[0] != '/') {
        return false;
    }
    char *w = buf;
    for (char *r = buf; *r != '\0';) {
        while (*r == '/') {
            r++;
        }
        if (*r == '\0') {
            break;
        }
        char *start = r;
        while (*r != '\0' && *r != '/') {
            r++;
        }
        size_t len = (size_t)(r - start);
        if (len == 1 && start[0] == '.') {
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            while (w > buf && w[-1] != '/') {
                w--;
            }
            if (w > buf) {
                w--;
            }
            continue;
        }
        *w++ = '/';
        memmove(w, start, len);
        w += len;
    }
    if (w == buf) {
        *w++ = '/';
    }
    *w = '\0';
    return true;
}

CLEFT_UTIL_COLD __attribute__((noinline)) bool cleft_symlink_within_root(const char *root_real, const char *rel_path, const char *link_target) {
    if (root_real == NULL || root_real[0] != '/' || rel_path == NULL || link_target == NULL || link_target[0] == '\0') {
        return false;
    }
    char *mem = malloc(CLEFT_PATH_MAX * 2u);
    if (mem == NULL) {
        return false;
    }
    char *buf = mem;
    char *tmp = mem + CLEFT_PATH_MAX;
    bool ok = false;
    bool built;
    if (link_target[0] == '/') {
        built = strlen(link_target) < CLEFT_PATH_MAX;
        if (built) {
            cleft_copy_cstr(buf, CLEFT_PATH_MAX, link_target);
        }
    } else {
        built = cleft_path_join(buf, CLEFT_PATH_MAX, root_real, rel_path) == CLEFT_OK &&
                cleft_path_dirname(buf, buf, CLEFT_PATH_MAX) == CLEFT_OK &&
                cleft_path_join(buf, CLEFT_PATH_MAX, buf, link_target) == CLEFT_OK;
    }
    if (built && normalize_abs_inplace(buf) && cleft_path_is_within(root_real, buf) &&
        cleft_path_join(tmp, CLEFT_PATH_MAX, root_real, rel_path) == CLEFT_OK) {
        const char *probe = tmp;
        for (;;) {
            if (cleft_path_realpath(probe, tmp, CLEFT_PATH_MAX) == CLEFT_OK) {
                ok = cleft_path_is_within(root_real, tmp);
                break;
            }
            if (probe == tmp) {
                probe = buf;
            } else if (!cleft_path_step_parent(buf, CLEFT_PATH_MAX)) {
                break;
            }
        }
    }
    free(mem);
    return ok;
}

static CLEFT_UTIL_COLD __attribute__((noinline)) unsigned char glob_next_ch(const char *p, size_t plen, size_t *i) {
    if (p[*i] == '\\' && *i + 1 < plen) {
        (*i)++;
    }
    return (unsigned char)p[(*i)++];
}

static bool glob_char_class(const char *p, size_t plen, size_t *pos_io, char ch) {
    size_t i = *pos_io + 1;
    bool neg = i < plen && (p[i] == '!' || p[i] == '^');
    if (neg) {
        i++;
    }
    bool matched = false;
    bool first = true;
    unsigned char uch = (unsigned char)ch;
    while (i < plen && (first || p[i] != ']')) {
        first = false;
        unsigned char lo = glob_next_ch(p, plen, &i);
        unsigned char hi = lo;
        if (i + 1 < plen && p[i] == '-' && p[i + 1] != ']') {
            i++;
            hi = glob_next_ch(p, plen, &i);
        }
        if (uch >= lo && uch <= hi) {
            matched = true;
        }
    }
    if (i >= plen || p[i] != ']') {
        return false;
    }
    *pos_io = i + 1;
    return neg ? !matched : matched;
}

static CLEFT_UTIL_COLD bool glob_seg_match(const char *p, size_t plen, const char *s, size_t slen) {
    size_t pi = 0;
    size_t si = 0;
    size_t star_pi = SIZE_MAX;
    size_t star_si = 0;
    while (si < slen) {
        if (pi < plen && p[pi] == '*') {
            star_pi = pi++;
            star_si = si;
            continue;
        }
        if (pi < plen) {
            size_t npi = pi;
            bool ok = false;
            if (p[pi] == '?') {
                npi = pi + 1;
                ok = true;
            } else if (p[pi] == '[') {
                ok = glob_char_class(p, plen, &npi, s[si]);
            } else {
                ok = glob_next_ch(p, plen, &npi) == (unsigned char)s[si];
            }
            if (ok) {
                pi = npi;
                si++;
                continue;
            }
        }
        if (star_pi != SIZE_MAX) {
            pi = star_pi + 1;
            si = ++star_si;
            continue;
        }
        return false;
    }
    while (pi < plen && p[pi] == '*') {
        pi++;
    }
    return pi == plen;
}

typedef struct {
    const char *ptr;
    size_t len;
} str_slice;

static CLEFT_UTIL_COLD __attribute__((noinline)) size_t split_slices(const char *s, str_slice *out, size_t max_out, bool collapse_doublestar) {
    size_t n = 0;
    const char *p = s;
    while (*p != '\0') {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - start);
        str_slice cur = {start, len};
        if (collapse_doublestar && n > 0 && cur.len == 2 && start[0] == '*' && start[1] == '*' &&
            out[n - 1].len == 2 && out[n - 1].ptr[0] == '*' && out[n - 1].ptr[1] == '*') {
            continue;
        }
        if (n < max_out) {
            out[n++] = cur;
        }
    }
    return n;
}

static bool is_doublestar_slice(const str_slice *sl) {
    return sl->len == 2 && sl->ptr[0] == '*' && sl->ptr[1] == '*';
}

static CLEFT_UTIL_COLD bool gitignore_match_anchored(const char *pattern, const char *rel_path, bool prefix_mode) {
    str_slice psegs[256];
    str_slice ssegs[256];
    size_t np = split_slices(pattern, psegs, 256, true);
    size_t ns = split_slices(rel_path, ssegs, 256, false);
    if (np == 0 || (!prefix_mode && ns == 0)) {
        return false;
    }
    size_t pi = 0;
    size_t si = 0;
    size_t star_pi = SIZE_MAX;
    size_t star_si = 0;
    while (si < ns) {
        if (pi < np && is_doublestar_slice(&psegs[pi])) {
            if (prefix_mode) {
                return true;
            }
            star_pi = pi++;
            star_si = si;
            continue;
        }
        if (pi < np && glob_seg_match(psegs[pi].ptr, psegs[pi].len, ssegs[si].ptr, ssegs[si].len)) {
            pi++;
            si++;
            continue;
        }
        if (star_pi != SIZE_MAX) {
            pi = star_pi + 1;
            si = ++star_si;
            continue;
        }
        return false;
    }
    if (prefix_mode) {
        return ns < np || (ns == np && is_doublestar_slice(&psegs[np - 1]));
    }
    return pi == np || (pi + 1 == np && is_doublestar_slice(&psegs[pi]) && np == 1);
}

CLEFT_UTIL_COLD bool cleft_gitignore_match_path(const char *pattern, const char *rel_path, bool anchored, bool is_dir, bool dir_only) {
    if ((dir_only && !is_dir) || pattern == NULL || pattern[0] == '\0' || rel_path == NULL || rel_path[0] == '\0') {
        return false;
    }
    if (!anchored) {
        const char *slash = strrchr(rel_path, '/');
        const char *base = slash != NULL ? slash + 1 : rel_path;
        return glob_seg_match(pattern, strlen(pattern), base, strlen(base));
    }
    return gitignore_match_anchored(pattern, rel_path, false);
}

CLEFT_UTIL_COLD bool cleft_gitignore_prefix_could_match(const char *pattern, const char *dir_rel, bool anchored) {
    return !anchored || gitignore_match_anchored(pattern, dir_rel, true);
}

static unsigned char cleft_ascii_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

CLEFT_UTIL_COLD void cleft_copy_cstr(char *dst, size_t dst_sz, const char *src) {
    if (dst_sz == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_sz) {
        n = dst_sz - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

CLEFT_UTIL_COLD void cleft_trim_ws_end(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

CLEFT_UTIL_COLD bool cleft_read_trimmed_file(const char *path, char *out, size_t out_sz) {
    if (out_sz == 0) {
        return false;
    }
    ssize_t n = cleft_read_prefix(path, (uint8_t *)out, out_sz - 1);
    if (n < 0) {
        return false;
    }
    out[n] = '\0';
    cleft_trim_ws_end(out);
    return true;
}

CLEFT_UTIL_COLD bool cleft_str_eq_ci(const char *a, const char *b) {
    return cleft_str_eq_ci_n(a, strlen(a), b);
}

CLEFT_UTIL_COLD bool cleft_str_eq_ci_n(const char *a, size_t alen, const char *b) {
    for (size_t i = 0; i < alen; i++) {
        if (b[i] == '\0' || cleft_ascii_lower((unsigned char)a[i]) != cleft_ascii_lower((unsigned char)b[i])) {
            return false;
        }
    }
    return b[alen] == '\0';
}

CLEFT_UTIL_COLD bool cleft_str_prefix_ci(const char *s, const char *pref) {
    for (; *pref != '\0'; s++, pref++) {
        if (cleft_ascii_lower((unsigned char)*s) != cleft_ascii_lower((unsigned char)*pref)) {
            return false;
        }
    }
    return true;
}

CLEFT_UTIL_COLD bool cleft_vec_grow(void **ptr, size_t *cap, size_t need, size_t elem_sz, size_t init_cap) {
    if (need <= *cap) {
        return true;
    }
    size_t ncap = *cap == 0 ? init_cap : *cap;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    if (elem_sz > 1 && ncap > SIZE_MAX / elem_sz) {
        return false;
    }
    void *np = realloc(*ptr, ncap * elem_sz);
    if (np == NULL) {
        return false;
    }
    *ptr = np;
    *cap = ncap;
    return true;
}

CLEFT_UTIL_COLD char *cleft_strdup_n(const char *s, size_t len) {
    char *copy = malloc(len + 1);
    if (copy != NULL) {
        if (len > 0) {
            memcpy(copy, s, len);
        }
        copy[len] = '\0';
    }
    return copy;
}

CLEFT_UTIL_COLD bool cleft_next_line(const uint8_t *raw, size_t len, size_t *pos_io, const uint8_t **line_out, size_t *line_len_out) {
    size_t i = *pos_io;
    if (i >= len) {
        return false;
    }
    size_t start = i;
    while (i < len && raw[i] != '\n') {
        i++;
    }
    size_t l = i - start;
    if (i < len) {
        i++;
    }
    while (l > 0 && raw[start + l - 1] == '\r') {
        l--;
    }
    *pos_io = i;
    *line_out = raw + start;
    *line_len_out = l;
    return true;
}

CLEFT_UTIL_COLD int cleft_parse_git_bool(const char *v, bool allow_unit_suffix) {
    if (v == NULL) {
        return 1;
    }
    if (*v == '\0') {
        return 0;
    }
    static const char *const k_words[6] = {"false", "no", "off", "true", "yes", "on"};
    int idx = cleft_str_index(v, k_words, 6, true);
    if (idx >= 0) {
        return idx >= 3 ? 1 : 0;
    }
    errno = 0;
    char *endp = NULL;
    long n = strtol(v, &endp, 0);
    if (endp != v && errno == 0) {
        if (allow_unit_suffix && *endp != '\0' && strchr("kKmMgG", *endp) != NULL) {
            endp++;
        }
        if (*endp == '\0') {
            return n != 0 ? 1 : 0;
        }
    }
    return -1;
}

CLEFT_UTIL_COLD bool cleft_resolve_tilde_path(const char *raw_path, const char *base_dir, bool require_home, char *out, size_t out_sz) {
    if (raw_path == NULL || raw_path[0] == '\0') {
        return false;
    }
    if (raw_path[0] == '~' && (raw_path[1] == '/' || raw_path[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home != NULL && (!require_home || home[0] != '\0')) {
            if (raw_path[1] == '/') {
                return cleft_path_join(out, out_sz, home, raw_path + 2) == CLEFT_OK;
            }
            raw_path = home;
            goto copy_raw;
        }
        if (require_home) {
            return false;
        }
    }
    if (raw_path[0] != '/' && base_dir != NULL && base_dir[0] != '\0') {
        if (cleft_path_join(out, out_sz, base_dir, raw_path) == CLEFT_OK) {
            return true;
        }
        if (require_home) {
            return false;
        }
    }
copy_raw:
    cleft_copy_cstr(out, out_sz, raw_path);
    return true;
}

const char *cleft_getenv_nonempty(const char *name) {
    const char *v = getenv(name);
    return (v != NULL && v[0] != '\0') ? v : NULL;
}

CLEFT_UTIL_COLD int cleft_str_index(const char *s, const char *const *list, size_t n, bool icase) {
    for (size_t i = 0; i < n; i++) {
        if (icase ? cleft_str_eq_ci(s, list[i]) : strcmp(s, list[i]) == 0) {
            return (int)i;
        }
    }
    return -1;
}

bool cleft_path_join_rel(const char *base_dir, const char *rel, char *out, size_t out_sz) {
    if (rel[0] == '/') {
        size_t len = strlen(rel);
        if (len >= out_sz) {
            return false;
        }
        memcpy(out, rel, len + 1);
        return true;
    }
    return cleft_path_join(out, out_sz, base_dir, rel) == CLEFT_OK;
}

bool cleft_path_is_abs_or_tilde(const char *p) {
    return p != NULL && (p[0] == '/' || (p[0] == '~' && (p[1] == '/' || p[1] == '\0')));
}

CLEFT_UTIL_COLD bool cleft_joined_stat(const char *dir, const char *name, struct stat *st_out, bool follow) {
    char *p = cleft_path_join_alloc(dir, name);
    if (p == NULL) {
        return false;
    }
    struct stat st;
    bool ok = (follow ? stat(p, &st) : lstat(p, &st)) == 0;
    free(p);
    if (ok && st_out != NULL) {
        *st_out = st;
    }
    return ok;
}

CLEFT_UTIL_COLD int cleft_joined_unlink(const char *dir, const char *name) {
    char *p = cleft_path_join_alloc(dir, name);
    if (p == NULL) {
        return CLEFT_ERR_FORMAT;
    }
    int rc = (unlink(p) != 0 && errno != ENOENT) ? CLEFT_ERR_IO : CLEFT_OK;
    free(p);
    return rc;
}

CLEFT_UTIL_COLD __attribute__((noinline)) int cleft_read_joined_file(const char *dir, const char *name, uint8_t **out_data, size_t *out_len) {
    char *p = cleft_path_join_alloc(dir, name);
    if (p == NULL) {
        return errno == ENOMEM ? CLEFT_ERR_NOMEM : CLEFT_ERR_FORMAT;
    }
    int rc = cleft_read_entire_file(p, out_data, out_len);
    int *ep = &errno;
    int saved = *ep;
    free(p);
    *ep = saved;
    return rc;
}

CLEFT_UTIL_COLD __attribute__((noinline)) char *cleft_read_joined_trimmed_alloc(const char *dir, const char *name) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_joined_file(dir, name, &raw, &len) != CLEFT_OK) {
        return NULL;
    }
    cleft_trim_ws_end((char *)raw);
    return (char *)raw;
}

CLEFT_UTIL_COLD void cleft_oid_zero_hex(cleft_hash_alg alg, char *out) {
    size_t n = cleft_oid_hexsz(alg);
    memset(out, '0', n);
    out[n] = '\0';
}

bool cleft_lines_contain(const char *buf, size_t buf_len, const char *item, size_t item_len) {
    size_t pos = 0;
    while (pos < buf_len) {
        const char *nl = memchr(buf + pos, '\n', buf_len - pos);
        size_t elen = nl != NULL ? (size_t)(nl - (buf + pos)) : (buf_len - pos);
        if (elen == item_len && memcmp(buf + pos, item, item_len) == 0) {
            return true;
        }
        pos += elen + 1;
    }
    return false;
}

void cleft_ascii_tolower_buf(char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        s[i] = (char)cleft_ascii_lower((unsigned char)s[i]);
    }
}

CLEFT_UTIL_COLD bool cleft_xdg_git_path(const char *name, char *out, size_t out_sz) {
    const char *xdg = cleft_getenv_nonempty("XDG_CONFIG_HOME");
    const char *base = xdg != NULL ? xdg : cleft_getenv_nonempty("HOME");
    return base != NULL &&
           cleft_path_join(out, out_sz, base, xdg != NULL ? "git" : ".config/git") == CLEFT_OK &&
           cleft_path_join(out, out_sz, out, name) == CLEFT_OK;
}

CLEFT_UTIL_COLD bool cleft_is_dot_dir(const char *name) {
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

CLEFT_UTIL_COLD __attribute__((noinline)) DIR *cleft_opendir_joined(const char *dir, const char *name, char *path_out, size_t path_sz) {
    if (path_out != NULL) {
        return cleft_path_join(path_out, path_sz, dir, name) == CLEFT_OK ? opendir(path_out) : NULL;
    }
    char *p = cleft_path_join_alloc(dir, name);
    DIR *d = p != NULL ? opendir(p) : NULL;
    free(p);
    return d;
}

CLEFT_UTIL_COLD __attribute__((noinline)) const char *cleft_readdir_joined(DIR *d, const char *dir, char *path_out, size_t path_sz) {
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!cleft_is_dot_dir(ent->d_name) &&
            cleft_path_join(path_out, path_sz, dir, ent->d_name) == CLEFT_OK) {
            return ent->d_name;
        }
    }
    return NULL;
}

CLEFT_UTIL_COLD const char *cleft_strip_key_prefix(const char *s, const char *prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(s, prefix, plen) != 0) {
        return NULL;
    }
    s += plen;
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

static CLEFT_UTIL_COLD char *read_symref_raw(const char *dir, const char *name, const char **target_out) {
    char *raw = cleft_read_joined_trimmed_alloc(dir, name);
    if (raw == NULL) {
        return NULL;
    }
    const char *t = cleft_strip_key_prefix(raw, "ref:");
    if (t == NULL || t[0] == '\0') {
        free(raw);
        errno = 0;
        return NULL;
    }
    *target_out = t;
    return raw;
}

CLEFT_UTIL_COLD bool cleft_read_symref_joined(const char *dir, const char *name, char *out, size_t out_sz) {
    const char *t = NULL;
    char *raw = read_symref_raw(dir, name, &t);
    if (raw == NULL) {
        return false;
    }
    if (out != NULL) {
        cleft_copy_cstr(out, out_sz, t);
    }
    free(raw);
    return true;
}

CLEFT_UTIL_COLD bool cleft_read_head_symref(const char *git_dir, char *short_out, size_t short_sz, char *full_out, size_t full_sz) {
    if (short_out != NULL && short_sz > 0) {
        short_out[0] = '\0';
    }
    if (full_out != NULL && full_sz > 0) {
        full_out[0] = '\0';
    }
    const char *target = NULL;
    char *raw = read_symref_raw(git_dir, "HEAD", &target);
    if (raw == NULL) {
        return false;
    }
    if (full_out != NULL) {
        cleft_copy_cstr(full_out, full_sz, target);
    }
    bool ok = short_out != NULL && strncmp(target, "refs/heads/", 11) == 0 &&
              target[11] != '\0' && strlen(target + 11) < short_sz;
    if (ok) {
        cleft_copy_cstr(short_out, short_sz, target + 11);
    }
    free(raw);
    return ok;
}

CLEFT_UTIL_COLD void cleft_flush_buf_stdout(cleft_buf *b) {
    if (b->data != NULL) {
        size_t ignored = fwrite(b->data, 1, b->len, stdout);
        (void)ignored;
    }
    cleft_buf_free(b);
}

CLEFT_UTIL_COLD bool cleft_resolve_admin_wt_root(const char *admin, unsigned flags, char *wt_root, size_t wt_sz) {
    if ((flags & 8u) != 0u) {
        char *lraw = cleft_read_joined_trimmed_alloc(admin, "locked");
        bool init_lock = lraw != NULL && strcmp(lraw, "initializing") == 0;
        free(lraw);
        if (init_lock) {
            return false;
        }
    }
    char *raw = cleft_read_joined_trimmed_alloc(admin, "gitdir");
    if (raw == NULL) {
        return false;
    }
    bool is_rel = raw[0] != '/';
    bool ok = raw[0] != '\0' && cleft_path_join_rel(admin, raw, wt_root, wt_sz);
    free(raw);
    struct stat dg_st;
    if (!ok || ((flags & 2u) != 0u && lstat(wt_root, &dg_st) != 0) ||
        cleft_path_dirname(wt_root, wt_root, wt_sz) != CLEFT_OK) {
        return false;
    }
    if ((is_rel && (flags & 1u) != 0u) || (!is_rel && (flags & 4u) != 0u)) {
        int rrc = cleft_path_realpath(wt_root, wt_root, wt_sz);
        if (is_rel && rrc != CLEFT_OK) {
            return false;
        }
    }
    return true;
}

CLEFT_UTIL_COLD bool cleft_path_step_parent(char *buf, size_t sz) {
    size_t old_len = strlen(buf);
    return !(old_len == 1 && buf[0] == '/') &&
           cleft_path_dirname(buf, buf, sz) == CLEFT_OK &&
           strlen(buf) != old_len;
}

CLEFT_UTIL_COLD int cleft_run_git_capture(const char *cwd, const char *const *argv, bool silence_err, cleft_buf *out) {
    cleft_buf eb;
    cleft_buf_init(&eb);
    int rc = cleft_run_git(cwd, argv, out, silence_err ? &eb : NULL, NULL, 0);
    cleft_buf_free(&eb);
    return rc;
}

CLEFT_UTIL_COLD bool cleft_run_git_trimmed(const char *cwd, const char *const *argv, bool silence_err, cleft_buf *out) {
    cleft_buf_reset(out);
    if (cleft_run_git_capture(cwd, argv, silence_err, out) != 0 || out->len == 0) {
        return false;
    }
    cleft_trim_ws_end(out->data);
    out->len = strlen(out->data);
    return out->len > 0;
}

CLEFT_UTIL_COLD int cleft_scan_packed_refs(const char *common_dir, const char *refname, int mode, int alg, cleft_oid *oid_out) {
    uint8_t *raw = NULL;
    size_t len = 0;
    int rc = cleft_read_joined_file(common_dir, "packed-refs", &raw, &len);
    if (rc != CLEFT_OK) {
        return rc;
    }
    size_t rlen = strlen(refname);
    size_t pos = 0;
    int found = CLEFT_ERR_NOTFOUND;
    const uint8_t *line = NULL;
    size_t l = 0;
    while (cleft_next_line(raw, len, &pos, &line, &l)) {
        if (l == 0 || line[0] == '#' || line[0] == '^') {
            continue;
        }
        const uint8_t *sp = memchr(line, ' ', l);
        if (sp == NULL) {
            continue;
        }
        size_t hlen = (size_t)(sp - line);
        const char *ref = (const char *)(sp + 1);
        size_t clen = l - hlen - 1;
        bool match = false;
        if (mode == 0) {
            if (clen == rlen && memcmp(ref, refname, rlen) == 0) {
                cleft_hash_alg a = alg != 0 ? (cleft_hash_alg)alg
                    : (hlen == CLEFT_OID_SHA256_RAWSZ * 2 ? CLEFT_HASH_SHA256 : CLEFT_HASH_SHA1);
                match = cleft_oid_from_hex((const char *)line, hlen, a, oid_out) == CLEFT_OK;
            }
        } else if (mode == 1) {
            size_t m = clen < rlen ? clen : rlen;
            match = clen != rlen && memcmp(ref, refname, m) == 0 &&
                    (clen > rlen ? ref[m] : refname[m]) == '/';
        } else {
            match = clen >= rlen && memcmp(ref, refname, rlen) == 0;
        }
        if (match) {
            found = CLEFT_OK;
            break;
        }
    }
    free(raw);
    return found;
}

CLEFT_UTIL_COLD bool cleft_has_complex_wildmatch(const char *p, size_t len, bool icase) {
    bool in_b = false;
    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        if (icase && c == '[') {
            return true;
        }
        if (c == '\\') {
            if (i + 1 >= len || p[++i] == '/') {
                return true;
            }
        } else if (c == '/' && i + 1 < len && p[i + 1] == '/') {
            return true;
        } else if (!in_b) {
            if (c == '[') {
                in_b = true;
                if (i + 1 < len && (p[i + 1] == '!' || p[i + 1] == '^')) {
                    i++;
                }
                if (i + 1 < len && p[i + 1] == ']') {
                    i++;
                }
            }
        } else if (c == '/' || (c == '[' && i + 1 < len && (p[i + 1] == ':' || p[i + 1] == '=' || p[i + 1] == '.'))) {
            return true;
        } else if (c == ']') {
            in_b = false;
        }
    }
    return false;
}

CLEFT_UTIL_COLD void cleft_free_pattern_rules(cleft_pattern_rule *rules, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(rules[i].pat);
    }
    free(rules);
}

CLEFT_UTIL_COLD int cleft_parse_pattern_rules(
    const uint8_t *raw,
    size_t len,
    unsigned flags,
    cleft_pattern_rule **rules_out,
    size_t *count_out,
    bool *has_empty_slash_out
) {
    bool sparse = (flags & CLEFT_RULE_SPARSE_MODE) != 0u;
    *rules_out = NULL;
    *count_out = 0;
    if (has_empty_slash_out != NULL) {
        *has_empty_slash_out = false;
    }
    cleft_pattern_rule *rules = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t i = (sparse && len >= 3 && raw[0] == 0xefu && raw[1] == 0xbbu && raw[2] == 0xbfu) ? 3 : 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (cleft_next_line(raw, len, &i, &lp, &l)) {
        while (l > 0 && (lp[l - 1] == ' ' || (!sparse && lp[l - 1] == '\t'))) {
            size_t bs = 0;
            while (bs + 1 < l && lp[l - 2 - bs] == '\\') {
                bs++;
            }
            if ((bs & 1u) != 0u) {
                break;
            }
            l--;
        }
        if (l == 0 || lp[0] == '#' || (!sparse && l >= CLEFT_PATH_MAX)) {
            continue;
        }
        bool negated = lp[0] == '!';
        if (negated || (!sparse && l >= 2 && lp[0] == '\\' && (lp[1] == '#' || lp[1] == '!'))) {
            lp++;
            l--;
        }
        if (l == 0) {
            continue;
        }
        bool dir_only = lp[l - 1] == '/';
        if (dir_only) {
            do {
                l--;
            } while (!sparse && l > 0 && lp[l - 1] == '/');
        }
        bool leading_slash = l > 0 && lp[0] == '/';
        if (leading_slash) {
            do {
                lp++;
                l--;
            } while (!sparse && l > 0 && lp[0] == '/');
        }
        if (l == 0) {
            if (has_empty_slash_out != NULL) {
                *has_empty_slash_out = true;
            }
            continue;
        }
        char *pat = cleft_strdup_n((const char *)lp, l);
        if (pat == NULL || !cleft_vec_grow((void **)&rules, &cap, count + 1, sizeof(*rules), 32)) {
            free(pat);
            if (!sparse) {
                cleft_free_pattern_rules(rules, count);
                return CLEFT_ERR_NOMEM;
            }
            break;
        }
        if (!sparse) {
            size_t cl = 0;
            for (size_t k = 0; k < l; k++) {
                if (pat[k] == '\\' && k + 1 < l && (pat[k + 1] == ' ' || pat[k + 1] == '\t')) {
                    k++;
                }
                pat[cl++] = pat[k];
            }
            pat[l = cl] = '\0';
        }
        if ((flags & CLEFT_RULE_IGNORE_CASE) != 0u) {
            cleft_ascii_tolower_buf(pat, l);
        }
        cleft_pattern_rule *r = &rules[count++];
        r->pat = pat;
        r->pat_len = l;
        r->negated = negated;
        r->leading_slash = leading_slash;
        r->anchored = leading_slash || memchr(pat, '/', l) != NULL;
        r->dir_only = dir_only;
    }
    *rules_out = rules;
    *count_out = count;
    return CLEFT_OK;
}
