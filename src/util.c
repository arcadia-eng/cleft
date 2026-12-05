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

void cleft_buf_free(cleft_buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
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
    size_t need = b->len + add + 1;
    if (need <= b->cap) {
        return CLEFT_OK;
    }
    size_t new_cap = b->cap == 0 ? 256 : b->cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }
    char *next = realloc(b->data, new_cap);
    if (next == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    b->data = next;
    b->cap = new_cap;
    return CLEFT_OK;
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

int cleft_buf_appendf(cleft_buf *b, const char *fmt, ...) {
    va_list ap;
    va_list ap_copy;
    va_start(ap, fmt);
    va_copy(ap_copy, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        va_end(ap_copy);
        return CLEFT_ERR_GENERIC;
    }
    if (cleft_buf_reserve(b, (size_t)needed) != CLEFT_OK) {
        va_end(ap_copy);
        return CLEFT_ERR_NOMEM;
    }
    vsnprintf(b->data + b->len, (size_t)needed + 1, fmt, ap_copy);
    va_end(ap_copy);
    b->len += (size_t)needed;
    return CLEFT_OK;
}

void cleft_arena_init(cleft_arena *a, size_t block_size) {
    a->head = NULL;
    a->default_block_size = block_size >= 4096 ? block_size : 65536;
}

void cleft_arena_free(cleft_arena *a) {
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

void cleft_oid_to_hex(const cleft_oid *oid, char *out) {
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
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

int cleft_oid_from_hex(const char *hex, size_t hex_len, cleft_hash_alg alg, cleft_oid *out) {
    size_t expect = cleft_oid_hexsz(alg);
    if (hex_len != expect) {
        return CLEFT_ERR_FORMAT;
    }
    memset(out, 0, sizeof(*out));
    out->len = (uint8_t)(expect / 2);
    for (size_t i = 0; i < out->len; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return CLEFT_ERR_FORMAT;
        }
        out->bytes[i] = (uint8_t)((hi << 4) | lo);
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

static bool is_dot_git_component(const char *seg, size_t len) {
    if (len == 4 &&
        seg[0] == '.' &&
        (seg[1] == 'g' || seg[1] == 'G') &&
        (seg[2] == 'i' || seg[2] == 'I') &&
        (seg[3] == 't' || seg[3] == 'T')) {
        return true;
    }
    return false;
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
        if (seg_len == 0) {
            return false;
        }
        if ((seg_len == 1 && path[start] == '.') ||
            (seg_len == 2 && path[start] == '.' && path[start + 1] == '.')) {
            return false;
        }
        if (is_dot_git_component(path + start, seg_len)) {
            return false;
        }
        if (i < len) {
            i++;
        }
    }
    return true;
}

int cleft_path_join(char *out, size_t out_sz, const char *a, const char *b) {
    size_t alen = strlen(a);
    while (alen > 1 && a[alen - 1] == '/') {
        alen--;
    }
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

int cleft_path_dirname(const char *path, char *out, size_t out_sz) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    const char *slash = NULL;
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') {
            slash = path + i - 1;
            break;
        }
    }
    if (slash == NULL) {
        if (out_sz < 2) {
            return CLEFT_ERR_FORMAT;
        }
        out[0] = '.';
        out[1] = '\0';
        return CLEFT_OK;
    }
    size_t dlen = (size_t)(slash - path);
    if (dlen == 0) {
        dlen = 1;
    }
    if (dlen + 1 > out_sz) {
        return CLEFT_ERR_FORMAT;
    }
    memcpy(out, path, dlen);
    out[dlen] = '\0';
    return CLEFT_OK;
}

int cleft_path_realpath(const char *path, char *out, size_t out_sz) {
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
        size_t len = strlen(path);
        while (len > 1 && path[len - 1] == '/') {
            len--;
        }
        if (len + 1 > out_sz) {
            return CLEFT_ERR_FORMAT;
        }
        memcpy(out, path, len);
        out[len] = '\0';
        return CLEFT_OK;
    }
    char cwd[CLEFT_PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        return CLEFT_ERR_IO;
    }
    char joined[CLEFT_PATH_MAX];
    if (cleft_path_join(joined, sizeof(joined), cwd, path) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    return cleft_path_make_abs(joined, out, out_sz);
}

static size_t split_path_segs(char *buf, char **segs, size_t max_segs) {
    size_t n = 0;
    char *p = buf;
    while (*p != '\0') {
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
    cleft_buf res;
    cleft_buf_init(&res);
    for (size_t i = common; i < na; i++) {
        if (res.len > 0) {
            cleft_buf_append_ch(&res, '/');
        }
        cleft_buf_append_str(&res, "..");
    }
    for (size_t i = common; i < nb; i++) {
        if (res.len > 0) {
            cleft_buf_append_ch(&res, '/');
        }
        cleft_buf_append_str(&res, b_segs[i]);
    }
    if (res.len == 0) {
        cleft_buf_append_ch(&res, '.');
    }
    int rc = CLEFT_OK;
    if (res.len + 1 > out_sz) {
        rc = CLEFT_ERR_FORMAT;
    } else {
        memcpy(out, res.data, res.len + 1);
    }
    cleft_buf_free(&res);
    return rc;
}

int cleft_mkdir_p(const char *path, mode_t mode) {
    char tmp[CLEFT_PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) {
        return CLEFT_ERR_FORMAT;
    }
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char saved = tmp[i];
            tmp[i] = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return CLEFT_ERR_IO;
            }
            tmp[i] = saved;
        }
    }
    return CLEFT_OK;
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
    if ((st.st_mode & 0700u) != 0700u) {
        if (fchmodat(parent_fd, name, (mode_t)((st.st_mode & 0777u) | 0700u), 0) != 0) {
            return CLEFT_ERR_IO;
        }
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
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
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

int cleft_rm_rf(const char *path) {
    return rm_rf_at(AT_FDCWD, path);
}

int cleft_write_all(int fd, const void *data, size_t len) {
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

int cleft_write_file_locked(const char *path, const char *lock_path, const void *data, size_t len, mode_t mode) {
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

int cleft_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    char lock_path[CLEFT_PATH_MAX];
    int n = snprintf(lock_path, sizeof(lock_path), "%s.cleft.%ld.tmp", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(lock_path)) {
        return CLEFT_ERR_FORMAT;
    }
    return cleft_write_file_locked(path, lock_path, data, len, mode);
}

int cleft_read_entire_file(const char *path, uint8_t **out_data, size_t *out_len) {
    *out_data = NULL;
    *out_len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? CLEFT_ERR_NOTFOUND : CLEFT_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return CLEFT_ERR_IO;
    }
    size_t cap = st.st_size > 0 ? (size_t)st.st_size : 4096;
    uint8_t *buf = malloc(cap + 1);
    if (buf == NULL) {
        close(fd);
        return CLEFT_ERR_NOMEM;
    }
    size_t len = 0;
    for (;;) {
        if (len == cap) {
            size_t next_cap = cap * 2;
            uint8_t *nb = realloc(buf, next_cap + 1);
            if (nb == NULL) {
                free(buf);
                close(fd);
                return CLEFT_ERR_NOMEM;
            }
            buf = nb;
            cap = next_cap;
        }
        ssize_t r = read(fd, buf + len, cap - len);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(buf);
            close(fd);
            return CLEFT_ERR_IO;
        }
        if (r == 0) {
            break;
        }
        len += (size_t)r;
    }
    close(fd);
    buf[len] = '\0';
    *out_data = buf;
    *out_len = len;
    return CLEFT_OK;
}

CLEFT_UTIL_COLD int cleft_run_git(const char *cwd, const char *const *argv, cleft_buf *stdout_buf, cleft_buf *stderr_buf, const void *stdin_data, size_t stdin_len) {
    int pipes[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
    bool need[3] = {stdin_data != NULL, stdout_buf != NULL, stderr_buf != NULL};
    for (int k = 0; k < 3; k++) {
        if (need[k] && pipe(pipes[k]) != 0) {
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
            int end = k == 0 ? 0 : 1;
            if (pipes[k][end] >= 0) {
                dup2(pipes[k][end], k);
                close(pipes[k][0]);
                close(pipes[k][1]);
            } else if (k == 0) {
                int devnull = open("/dev/null", O_RDONLY);
                if (devnull >= 0) {
                    dup2(devnull, STDIN_FILENO);
                    close(devnull);
                }
            }
        }
        size_t n = 0;
        while (argv[n] != NULL) {
            n++;
        }
        char **exec_argv = malloc((n + 2) * sizeof(char *));
        if (exec_argv == NULL) {
            _exit(127);
        }
        exec_argv[0] = (char *)"git";
        for (size_t i = 0; i < n; i++) {
            exec_argv[i + 1] = (char *)argv[i];
        }
        exec_argv[n + 1] = NULL;
        execvp("git", exec_argv);
        _exit(127);
    }

    int fds[3] = {pipes[0][1], pipes[1][0], pipes[2][0]};
    for (int k = 0; k < 3; k++) {
        int child_end = k == 0 ? 0 : 1;
        if (pipes[k][child_end] >= 0) {
            close(pipes[k][child_end]);
        }
    }
    if (fds[0] >= 0) {
        int flags = fcntl(fds[0], F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
        }
    }

    cleft_buf *rbufs[3] = {NULL, stdout_buf, stderr_buf};
    size_t stdin_off = 0;
    uint8_t tmp[8192];

    for (;;) {
        struct pollfd pfds[3];
        int pmap[3];
        nfds_t nfds = 0;
        for (int k = 0; k < 3; k++) {
            if (fds[k] >= 0) {
                pmap[nfds] = k;
                pfds[nfds].fd = fds[k];
                pfds[nfds].events = k == 0 ? POLLOUT : POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
        }
        if (nfds == 0) {
            break;
        }
        if (poll(pfds, nfds, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (nfds_t i = 0; i < nfds; i++) {
            int k = pmap[i];
            if (pfds[i].revents == 0) {
                continue;
            }
            if (k == 0) {
                if (stdin_off < stdin_len) {
                    ssize_t w = write(fds[0], (const uint8_t *)stdin_data + stdin_off, stdin_len - stdin_off);
                    if (w > 0) {
                        stdin_off += (size_t)w;
                    } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        close(fds[0]);
                        fds[0] = -1;
                    }
                }
                if (fds[0] >= 0 && stdin_off >= stdin_len) {
                    close(fds[0]);
                    fds[0] = -1;
                }
            } else {
                ssize_t r = read(fds[k], tmp, sizeof(tmp));
                if (r > 0) {
                    (void)cleft_buf_append(rbufs[k], tmp, (size_t)r);
                } else if (r == 0 || (r < 0 && errno != EINTR)) {
                    close(fds[k]);
                    fds[k] = -1;
                }
            }
        }
    }
    for (int k = 0; k < 3; k++) {
        if (fds[k] >= 0) {
            close(fds[k]);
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

void cleft_exec_git_worktree(int argc, char **argv) {
    char **exec_argv = malloc(((size_t)argc + 3) * sizeof(char *));
    if (exec_argv == NULL) {
        _exit(127);
    }
    exec_argv[0] = (char *)"git";
    exec_argv[1] = (char *)"worktree";
    for (int i = 1; i < argc; i++) {
        exec_argv[i + 1] = argv[i];
    }
    exec_argv[argc + 1] = NULL;
    execvp("git", exec_argv);
    perror("execvp git");
    _exit(127);
}

CLEFT_UTIL_COLD void cleft_json_append_escaped(cleft_buf *out, const char *s) {
    static const char k_from[] = "\"\\\b\f\n\r\t";
    static const char k_to[] = "\"\\bfnrt";
    (void)cleft_buf_append_ch(out, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        const char *hit = strchr(k_from, (int)*p);
        if (hit != NULL) {
            (void)cleft_buf_append_ch(out, '\\');
            (void)cleft_buf_append_ch(out, k_to[hit - k_from]);
        } else if (*p < 0x20) {
            (void)cleft_buf_appendf(out, "\\u%04x", (unsigned)*p);
        } else {
            (void)cleft_buf_append_ch(out, (char)*p);
        }
    }
    (void)cleft_buf_append_ch(out, '"');
}

bool cleft_path_is_within(const char *root_abs, const char *candidate_abs) {
    size_t rlen = strlen(root_abs);
    while (rlen > 1 && root_abs[rlen - 1] == '/') {
        rlen--;
    }
    if (rlen == 1 && root_abs[0] == '/') {
        return candidate_abs[0] == '/';
    }
    if (strncmp(candidate_abs, root_abs, rlen) != 0) {
        return false;
    }
    return candidate_abs[rlen] == '\0' || candidate_abs[rlen] == '/';
}

static bool normalize_abs_lexical(const char *input, char *out, size_t out_sz) {
    if (input[0] != '/') {
        return false;
    }
    char segs_buf[CLEFT_PATH_MAX];
    size_t ilen = strlen(input);
    if (ilen >= sizeof(segs_buf)) {
        return false;
    }
    memcpy(segs_buf, input, ilen + 1);
    const char *stack[512];
    size_t depth = 0;
    char *p = segs_buf;
    while (*p != '\0') {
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
        if (strcmp(start, ".") == 0) {
            continue;
        }
        if (strcmp(start, "..") == 0) {
            if (depth > 0) {
                depth--;
            }
            continue;
        }
        if (depth >= 512) {
            return false;
        }
        stack[depth++] = start;
    }
    size_t pos = 0;
    if (depth == 0) {
        if (out_sz < 2) {
            return false;
        }
        out[0] = '/';
        out[1] = '\0';
        return true;
    }
    for (size_t i = 0; i < depth; i++) {
        size_t sl = strlen(stack[i]);
        if (pos + 1 + sl + 1 > out_sz) {
            return false;
        }
        out[pos++] = '/';
        memcpy(out + pos, stack[i], sl);
        pos += sl;
    }
    out[pos] = '\0';
    return true;
}

CLEFT_UTIL_COLD bool cleft_symlink_within_root(const char *root_real, const char *rel_path, const char *link_target) {
    if (root_real == NULL || root_real[0] != '/' || rel_path == NULL || link_target == NULL || link_target[0] == '\0') {
        return false;
    }
    char raw_target[CLEFT_PATH_MAX];
    if (link_target[0] == '/') {
        size_t tl = strlen(link_target);
        if (tl >= sizeof(raw_target)) {
            return false;
        }
        memcpy(raw_target, link_target, tl + 1);
    } else {
        char link_abs[CLEFT_PATH_MAX];
        char link_dir[CLEFT_PATH_MAX];
        if (cleft_path_join(link_abs, sizeof(link_abs), root_real, rel_path) != CLEFT_OK ||
            cleft_path_dirname(link_abs, link_dir, sizeof(link_dir)) != CLEFT_OK ||
            cleft_path_join(raw_target, sizeof(raw_target), link_dir, link_target) != CLEFT_OK) {
            return false;
        }
    }
    char norm[CLEFT_PATH_MAX];
    if (!normalize_abs_lexical(raw_target, norm, sizeof(norm))) {
        return false;
    }
    if (!cleft_path_is_within(root_real, norm)) {
        return false;
    }
    char full_link[CLEFT_PATH_MAX];
    if (cleft_path_join(full_link, sizeof(full_link), root_real, rel_path) != CLEFT_OK) {
        return false;
    }
    char resolved[CLEFT_PATH_MAX];
    if (cleft_path_realpath(full_link, resolved, sizeof(resolved)) == CLEFT_OK) {
        return cleft_path_is_within(root_real, resolved);
    }
    char probe[CLEFT_PATH_MAX];
    cleft_copy_cstr(probe, sizeof(probe), norm);
    for (;;) {
        if (cleft_path_realpath(probe, resolved, sizeof(resolved)) == CLEFT_OK) {
            return cleft_path_is_within(root_real, resolved);
        }
        if (strcmp(probe, "/") == 0) {
            return false;
        }
        char parent[CLEFT_PATH_MAX];
        if (cleft_path_dirname(probe, parent, sizeof(parent)) != CLEFT_OK || strcmp(parent, probe) == 0) {
            return false;
        }
        cleft_copy_cstr(probe, sizeof(probe), parent);
    }
}

static bool glob_char_class(const char *p, size_t plen, size_t *pos_io, char ch) {
    size_t i = *pos_io;
    if (i >= plen || p[i] != '[') {
        return false;
    }
    i++;
    bool neg = false;
    if (i < plen && (p[i] == '!' || p[i] == '^')) {
        neg = true;
        i++;
    }
    bool matched = false;
    bool first = true;
    while (i < plen && (first || p[i] != ']')) {
        first = false;
        unsigned char lo = (unsigned char)p[i];
        if (lo == '\\' && i + 1 < plen) {
            i++;
            lo = (unsigned char)p[i];
        }
        if (i + 2 < plen && p[i + 1] == '-' && p[i + 2] != ']') {
            i += 2;
            unsigned char hi = (unsigned char)p[i];
            if (hi == '\\' && i + 1 < plen) {
                i++;
                hi = (unsigned char)p[i];
            }
            if ((unsigned char)ch >= lo && (unsigned char)ch <= hi) {
                matched = true;
            }
        } else if ((unsigned char)ch == lo) {
            matched = true;
        }
        i++;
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
        if (pi < plen && p[pi] == '?') {
            pi++;
            si++;
            continue;
        }
        if (pi < plen && p[pi] == '[') {
            size_t next_pi = pi;
            if (glob_char_class(p, plen, &next_pi, s[si])) {
                pi = next_pi;
                si++;
                continue;
            }
        }
        if (pi < plen && p[pi] == '\\' && pi + 1 < plen) {
            if (p[pi + 1] == s[si]) {
                pi += 2;
                si++;
                continue;
            }
        } else if (pi < plen && p[pi] == s[si]) {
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
    while (pi < plen && p[pi] == '*') {
        pi++;
    }
    return pi == plen;
}

typedef struct {
    const char *ptr;
    size_t len;
} str_slice;

static size_t split_slices(const char *s, str_slice *out, size_t max_out, bool collapse_doublestar) {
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
        if (collapse_doublestar && len == 2 && start[0] == '*' && start[1] == '*' &&
            n > 0 && out[n - 1].len == 2 && out[n - 1].ptr[0] == '*' && out[n - 1].ptr[1] == '*') {
            continue;
        }
        if (n < max_out) {
            out[n].ptr = start;
            out[n].len = len;
            n++;
        }
    }
    return n;
}

static bool is_doublestar_slice(const str_slice *sl) {
    return sl->len == 2 && sl->ptr[0] == '*' && sl->ptr[1] == '*';
}

CLEFT_UTIL_COLD bool cleft_gitignore_match_path(const char *pattern, const char *rel_path, bool anchored, bool is_dir, bool dir_only) {
    if (dir_only && !is_dir) {
        return false;
    }
    if (pattern == NULL || pattern[0] == '\0' || rel_path == NULL || rel_path[0] == '\0') {
        return false;
    }
    if (!anchored) {
        const char *slash = strrchr(rel_path, '/');
        const char *base = slash != NULL ? slash + 1 : rel_path;
        return glob_seg_match(pattern, strlen(pattern), base, strlen(base));
    }
    str_slice psegs[256];
    str_slice ssegs[256];
    size_t np = split_slices(pattern, psegs, 256, true);
    size_t ns = split_slices(rel_path, ssegs, 256, false);
    if (np == 0 || ns == 0) {
        return false;
    }
    size_t pi = 0;
    size_t si = 0;
    size_t star_pi = SIZE_MAX;
    size_t star_si = 0;
    while (si < ns) {
        if (pi < np && is_doublestar_slice(&psegs[pi])) {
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
    if (pi == np) {
        return true;
    }
    if (pi + 1 == np && is_doublestar_slice(&psegs[pi]) && np == 1) {
        return true;
    }
    return false;
}

CLEFT_UTIL_COLD bool cleft_gitignore_prefix_could_match(const char *pattern, const char *dir_rel, bool anchored) {
    if (!anchored) {
        return true;
    }
    str_slice psegs[256];
    str_slice dsegs[256];
    size_t np = split_slices(pattern, psegs, 256, true);
    size_t nd = split_slices(dir_rel, dsegs, 256, false);
    if (np == 0) {
        return false;
    }
    for (size_t i = 0; i < nd; i++) {
        if (i >= np) {
            return false;
        }
        if (is_doublestar_slice(&psegs[i])) {
            return true;
        }
        if (!glob_seg_match(psegs[i].ptr, psegs[i].len, dsegs[i].ptr, dsegs[i].len)) {
            return false;
        }
    }
    return nd < np || (nd == np && is_doublestar_slice(&psegs[np - 1]));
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
    uint8_t *raw = NULL;
    size_t len = 0;
    if (cleft_read_entire_file(path, &raw, &len) != CLEFT_OK) {
        return false;
    }
    size_t cp = len < out_sz - 1 ? len : out_sz - 1;
    memcpy(out, raw, cp);
    out[cp] = '\0';
    free(raw);
    cleft_trim_ws_end(out);
    return true;
}

CLEFT_UTIL_COLD bool cleft_read_joined_trimmed_file(const char *dir, const char *name, char *out, size_t out_sz) {
    char p[CLEFT_PATH_MAX];
    return cleft_path_join(p, sizeof(p), dir, name) == CLEFT_OK && cleft_read_trimmed_file(p, out, out_sz);
}

CLEFT_UTIL_COLD bool cleft_str_eq_ci(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (cleft_ascii_lower((unsigned char)*a) != cleft_ascii_lower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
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
    while (*pref != '\0') {
        if (*s == '\0' || cleft_ascii_lower((unsigned char)*s) != cleft_ascii_lower((unsigned char)*pref)) {
            return false;
        }
        s++;
        pref++;
    }
    return true;
}

CLEFT_UTIL_COLD bool cleft_vec_grow(void **ptr, size_t *cap, size_t need, size_t elem_sz, size_t init_cap) {
    if (need <= *cap) {
        return true;
    }
    size_t ncap = *cap == 0 ? init_cap : *cap * 2;
    while (ncap < need) {
        ncap *= 2;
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
        memcpy(copy, s, len);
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
    static const char *const k_true[3] = {"true", "yes", "on"};
    static const char *const k_false[3] = {"false", "no", "off"};
    for (int i = 0; i < 3; i++) {
        if (cleft_str_eq_ci(v, k_true[i])) {
            return 1;
        }
        if (cleft_str_eq_ci(v, k_false[i])) {
            return 0;
        }
    }
    errno = 0;
    char *endp = NULL;
    long long n = strtoll(v, &endp, 0);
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
            cleft_copy_cstr(out, out_sz, home);
            return true;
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
    cleft_copy_cstr(out, out_sz, raw_path);
    return true;
}
