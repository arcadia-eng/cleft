#if defined(__linux__)
#define _GNU_SOURCE

#include "cow.h"
#include "hash.h"
#include "index.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#ifndef FICLONE
#define FICLONE _IOW(0x94, 9, int)
#endif

#ifndef XFS_SUPER_MAGIC
#define XFS_SUPER_MAGIC 0x58465342L
#endif

#ifndef BTRFS_SUPER_MAGIC
#define BTRFS_SUPER_MAGIC 0x9123683EL
#endif

#ifndef BCACHEFS_SUPER_MAGIC
#define BCACHEFS_SUPER_MAGIC 0xCA451A4EL
#endif

#ifndef OVERLAYFS_SUPER_MAGIC
#define OVERLAYFS_SUPER_MAGIC 0x794C7630L
#endif

static const char *linux_fs_name(unsigned long magic) {
    switch (magic) {
        case (unsigned long)XFS_SUPER_MAGIC:
            return "xfs";
        case (unsigned long)BTRFS_SUPER_MAGIC:
            return "btrfs";
        case (unsigned long)BCACHEFS_SUPER_MAGIC:
            return "bcachefs";
        case (unsigned long)EXT4_SUPER_MAGIC:
            return "ext4";
        case (unsigned long)TMPFS_MAGIC:
            return "tmpfs";
        case (unsigned long)NFS_SUPER_MAGIC:
            return "nfs";
        case (unsigned long)OVERLAYFS_SUPER_MAGIC:
            return "overlayfs";
        default:
            return "unknown";
    }
}

static bool allow_copy_fallback_env(void) {
    const char *v = getenv("CLEFT_ALLOW_COPY_FALLBACK");
    return v != NULL && strcmp(v, "1") == 0;
}

static int copy_fd_all(int sfd, int dfd, off_t total_size) {
    loff_t off_in = 0;
    loff_t off_out = 0;
    off_t rem = total_size;
    while (rem > 0) {
        size_t chunk = (size_t)(rem > (off_t)(16 * 1024 * 1024) ? (16 * 1024 * 1024) : rem);
        ssize_t n = copy_file_range(sfd, &off_in, dfd, &off_out, chunk, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EXDEV || errno == ENOSYS || errno == EOPNOTSUPP || errno == EINVAL) {
                uint8_t buf[65536];
                if (lseek(sfd, off_in, SEEK_SET) < 0 || lseek(dfd, off_out, SEEK_SET) < 0) {
                    return CLEFT_ERR_IO;
                }
                while (rem > 0) {
                    size_t want = (size_t)(rem > (off_t)sizeof(buf) ? (off_t)sizeof(buf) : rem);
                    ssize_t r = read(sfd, buf, want);
                    if (r < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        return CLEFT_ERR_IO;
                    }
                    if (r == 0) {
                        return CLEFT_ERR_IO;
                    }
                    if (cleft_write_all(dfd, buf, (size_t)r) != CLEFT_OK) {
                        return CLEFT_ERR_IO;
                    }
                    rem -= r;
                }
                return CLEFT_OK;
            }
            return CLEFT_ERR_IO;
        }
        if (n == 0) {
            return CLEFT_ERR_IO;
        }
        rem -= n;
    }
    return CLEFT_OK;
}

static bool probe_fiemap_shared(int fd) {
    size_t sz = sizeof(struct fiemap) + 4 * sizeof(struct fiemap_extent);
    struct fiemap *fm = calloc(1, sz);
    if (fm == NULL) {
        return false;
    }
    fm->fm_start = 0;
    fm->fm_length = FIEMAP_MAX_OFFSET;
    fm->fm_flags = FIEMAP_FLAG_SYNC;
    fm->fm_extent_count = 4;
    bool shared = false;
    if (ioctl(fd, FS_IOC_FIEMAP, fm) == 0) {
        for (uint32_t i = 0; i < fm->fm_mapped_extents && i < 4; i++) {
            if ((fm->fm_extents[i].fe_flags & FIEMAP_EXTENT_SHARED) != 0) {
                shared = true;
                break;
            }
        }
    }
    free(fm);
    return shared;
}

static int open_beneath_dir(int root_fd, const char *rel_dir, bool *use_openat2) {
    if (rel_dir == NULL || rel_dir[0] == '\0') {
        return dup(root_fd);
    }
#if defined(SYS_openat2)
    if (*use_openat2) {
        struct open_how how;
        memset(&how, 0, sizeof(how));
        how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
        long fd = syscall(SYS_openat2, root_fd, rel_dir, &how, sizeof(how));
        if (fd >= 0) {
            return (int)fd;
        }
        if (errno == ENOSYS) {
            *use_openat2 = false;
        } else {
            return -1;
        }
    }
#else
    (void)use_openat2;
#endif
    int cur = dup(root_fd);
    if (cur < 0) {
        return -1;
    }
    const char *p = rel_dir;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        char seg[NAME_MAX + 1];
        size_t slen = slash != NULL ? (size_t)(slash - p) : strlen(p);
        if (slen == 0 || slen > NAME_MAX) {
            close(cur);
            return -1;
        }
        memcpy(seg, p, slen);
        seg[slen] = '\0';
        int next = openat(cur, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(cur);
        if (next < 0) {
            return -1;
        }
        cur = next;
        if (slash == NULL) {
            break;
        }
        p = slash + 1;
    }
    return cur;
}

int cleft_cow_probe(const char *donor_dir, const char *dest_parent_dir, cleft_cow_probe_result *out) {
    memset(out, 0, sizeof(*out));
    out->case_sensitive = true;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        out->rlimit_nofile = (long)rl.rlim_cur;
    }

    struct statfs sfs;
    if (statfs(dest_parent_dir, &sfs) == 0) {
        snprintf(out->fs_type, sizeof(out->fs_type), "%s", linux_fs_name((unsigned long)sfs.f_type));
    } else {
        snprintf(out->fs_type, sizeof(out->fs_type), "unknown");
    }

    struct stat st_donor;
    struct stat st_dest;
    if (stat(donor_dir, &st_donor) != 0 || stat(dest_parent_dir, &st_dest) != 0) {
        snprintf(out->detail, sizeof(out->detail), "stat failed");
        return CLEFT_OK;
    }
    if (st_donor.st_dev != st_dest.st_dev) {
        snprintf(out->detail, sizeof(out->detail), "cross-device (EXDEV)");
        return CLEFT_OK;
    }

    char src_tmp[CLEFT_PATH_MAX];
    char dst_tmp[CLEFT_PATH_MAX];
    long pid = (long)getpid();
    int n1 = snprintf(src_tmp, sizeof(src_tmp), "%s/.cleft-probe-src-%ld", donor_dir, pid);
    int n2 = snprintf(dst_tmp, sizeof(dst_tmp), "%s/.cleft-probe-dst-%ld", dest_parent_dir, pid);
    if (n1 < 0 || (size_t)n1 >= sizeof(src_tmp) || n2 < 0 || (size_t)n2 >= sizeof(dst_tmp)) {
        return CLEFT_ERR_FORMAT;
    }
    int sfd = open(src_tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (sfd < 0) {
        snprintf(out->detail, sizeof(out->detail), "cannot create probe file in donor");
        return CLEFT_OK;
    }
    uint8_t block[16384];
    memset(block, 0x5a, sizeof(block));
    if (cleft_write_all(sfd, block, sizeof(block)) != CLEFT_OK) {
        close(sfd);
        unlink(src_tmp);
        return CLEFT_OK;
    }
    int dfd = open(dst_tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (dfd < 0) {
        close(sfd);
        unlink(src_tmp);
        snprintf(out->detail, sizeof(out->detail), "cannot create probe file in destination");
        return CLEFT_OK;
    }
    int irc = ioctl(dfd, FICLONE, sfd);
    int saved_err = errno;
    if (irc == 0) {
        out->supported = true;
        out->extent_shared_verified = probe_fiemap_shared(dfd);
        snprintf(out->detail, sizeof(out->detail), "FICLONE supported");
    } else {
        out->supported = false;
        bool unsupported = saved_err == EOPNOTSUPP || saved_err == ENOSYS ||
                           saved_err == EINVAL || saved_err == EXDEV;
        snprintf(out->detail, sizeof(out->detail),
                 unsupported ? "FICLONE unsupported: %s" : "FICLONE failed: %s",
                 strerror(saved_err));
    }
    close(dfd);
    close(sfd);
    unlink(dst_tmp);
    unlink(src_tmp);
    return CLEFT_OK;
}

int cleft_cow_clone_file_simple(const char *src_path, const char *dst_path, mode_t mode) {
    int sfd = open(src_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (sfd < 0) {
        return CLEFT_ERR_IO;
    }
    struct stat st;
    if (fstat(sfd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(sfd);
        return CLEFT_ERR_IO;
    }
    int dfd = open(dst_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (dfd < 0) {
        close(sfd);
        return CLEFT_ERR_IO;
    }
    int rc = CLEFT_OK;
    if (st.st_size > 0) {
        if (ioctl(dfd, FICLONE, sfd) != 0) {
            rc = copy_fd_all(sfd, dfd, st.st_size);
        }
    }
    close(dfd);
    close(sfd);
    if (rc != CLEFT_OK) {
        unlink(dst_path);
    }
    return rc;
}

static int clone_tree_rec(int src_parent, const char *src_name, int dst_parent, const char *dst_name) {
    struct stat st;
    if (fstatat(src_parent, src_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return CLEFT_ERR_IO;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[CLEFT_PATH_MAX];
        ssize_t n = readlinkat(src_parent, src_name, target, sizeof(target) - 1);
        if (n < 0) {
            return CLEFT_ERR_IO;
        }
        target[n] = '\0';
        return symlinkat(target, dst_parent, dst_name) == 0 ? CLEFT_OK : CLEFT_ERR_IO;
    }
    if (S_ISREG(st.st_mode)) {
        int sfd = openat(src_parent, src_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (sfd < 0) {
            return CLEFT_ERR_IO;
        }
        struct stat st2;
        if (fstat(sfd, &st2) != 0 || !S_ISREG(st2.st_mode)) {
            close(sfd);
            return CLEFT_ERR_IO;
        }
        int dfd = openat(dst_parent, dst_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, st2.st_mode & 0777u);
        if (dfd < 0) {
            close(sfd);
            return CLEFT_ERR_IO;
        }
        int rc = CLEFT_OK;
        if (st2.st_size > 0 && ioctl(dfd, FICLONE, sfd) != 0) {
            rc = copy_fd_all(sfd, dfd, st2.st_size);
        }
        close(dfd);
        close(sfd);
        return rc;
    }
    if (!S_ISDIR(st.st_mode)) {
        return CLEFT_OK;
    }
    if (mkdirat(dst_parent, dst_name, st.st_mode & 0777u) != 0 && errno != EEXIST) {
        return CLEFT_ERR_IO;
    }
    int sdir = openat(src_parent, src_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int ddir = openat(dst_parent, dst_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (sdir < 0 || ddir < 0) {
        if (sdir >= 0) {
            close(sdir);
        }
        if (ddir >= 0) {
            close(ddir);
        }
        return CLEFT_ERR_IO;
    }
    DIR *d = fdopendir(sdir);
    if (d == NULL) {
        close(sdir);
        close(ddir);
        return CLEFT_ERR_IO;
    }
    struct dirent *ent;
    int rc = CLEFT_OK;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        rc = clone_tree_rec(sdir, ent->d_name, ddir, ent->d_name);
        if (rc != CLEFT_OK) {
            break;
        }
    }
    closedir(d);
    close(ddir);
    return rc;
}

int cleft_cow_clone_tree_simple(const char *src_path, const char *dst_path) {
    char dst_parent[CLEFT_PATH_MAX];
    if (cleft_path_dirname(dst_path, dst_parent, sizeof(dst_parent)) == CLEFT_OK) {
        (void)cleft_mkdir_p(dst_parent, 0777);
    }
    return clone_tree_rec(AT_FDCWD, src_path, AT_FDCWD, dst_path);
}

#define DIRFD_LRU_SLOTS 64

typedef struct {
    const char *path;
    size_t len;
    int root_id;
    int fd;
    uint64_t stamp;
} dirfd_slot;

typedef struct {
    dirfd_slot slots[DIRFD_LRU_SLOTS];
    int cap;
    uint64_t clock;
    bool use_openat2;
} dirfd_lru;

static void dirfd_lru_init(dirfd_lru *c, int cap) {
    memset(c, 0, sizeof(*c));
    if (cap < 2) {
        cap = 2;
    }
    if (cap > DIRFD_LRU_SLOTS) {
        cap = DIRFD_LRU_SLOTS;
    }
    c->cap = cap;
    for (int i = 0; i < DIRFD_LRU_SLOTS; i++) {
        c->slots[i].fd = -1;
        c->slots[i].root_id = -1;
    }
    c->use_openat2 = true;
}

static void dirfd_lru_free(dirfd_lru *c) {
    for (int i = 0; i < c->cap; i++) {
        if (c->slots[i].fd >= 0) {
            close(c->slots[i].fd);
            c->slots[i].fd = -1;
        }
    }
}

static int dirfd_lru_get(dirfd_lru *c, int root_id, int root_fd, const char *rel_dir, size_t dir_len) {
    if (dir_len == 0) {
        return root_fd;
    }
    int victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < c->cap; i++) {
        dirfd_slot *s = &c->slots[i];
        if (s->fd >= 0 && s->root_id == root_id &&
            s->len == dir_len && memcmp(s->path, rel_dir, dir_len) == 0) {
            s->stamp = ++c->clock;
            return s->fd;
        }
        if (s->fd < 0) {
            victim = i;
            oldest = 0;
        } else if (s->stamp < oldest) {
            oldest = s->stamp;
            victim = i;
        }
    }
    char dir_z[CLEFT_PATH_MAX];
    if (dir_len >= sizeof(dir_z)) {
        return -1;
    }
    memcpy(dir_z, rel_dir, dir_len);
    dir_z[dir_len] = '\0';
    int fd = open_beneath_dir(root_fd, dir_z, &c->use_openat2);
    if (fd < 0) {
        return -1;
    }
    if (c->slots[victim].fd >= 0) {
        close(c->slots[victim].fd);
    }
    c->slots[victim].root_id = root_id;
    c->slots[victim].path = rel_dir;
    c->slots[victim].len = dir_len;
    c->slots[victim].fd = fd;
    c->slots[victim].stamp = ++c->clock;
    return fd;
}

typedef struct {
    char *path;
    size_t len;
    int depth;
} dir_item;

static int dir_item_cmp(const void *va, const void *vb) {
    const dir_item *a = (const dir_item *)va;
    const dir_item *b = (const dir_item *)vb;
    if (a->depth != b->depth) {
        return a->depth < b->depth ? -1 : 1;
    }
    return cleft_plan_sort_cmp_paths(a->path, a->len, b->path, b->len);
}

static int path_depth(const char *p, size_t len) {
    int d = 1;
    for (size_t i = 0; i < len; i++) {
        if (p[i] == '/') {
            d++;
        }
    }
    return d;
}

typedef struct {
    int dst_root_fd;
    int lru_cap;
    const dir_item *dirs;
    size_t start;
    size_t end;
    size_t next_idx;
    int err;
} mkdir_level_ctx;

static void *mkdir_worker(void *arg) {
    mkdir_level_ctx *ctx = (mkdir_level_ctx *)arg;
    dirfd_lru lru;
    dirfd_lru_init(&lru, ctx->lru_cap);
    for (;;) {
        size_t i = __atomic_fetch_add(&ctx->next_idx, 1, __ATOMIC_RELAXED);
        if (i >= ctx->end) {
            break;
        }
        const dir_item *di = &ctx->dirs[i];
        const char *slash = NULL;
        for (size_t k = di->len; k > 0; k--) {
            if (di->path[k - 1] == '/') {
                slash = di->path + k - 1;
                break;
            }
        }
        int pfd = ctx->dst_root_fd;
        const char *base = di->path;
        if (slash != NULL) {
            size_t plen = (size_t)(slash - di->path);
            pfd = dirfd_lru_get(&lru, 0, ctx->dst_root_fd, di->path, plen);
            base = slash + 1;
        }
        if (pfd < 0 || (mkdirat(pfd, base, 0777) != 0 && errno != EEXIST)) {
            __atomic_store_n(&ctx->err, CLEFT_ERR_IO, __ATOMIC_RELEASE);
            break;
        }
    }
    dirfd_lru_free(&lru);
    return NULL;
}

static int create_dirs_bfs(int dst_root_fd, const cleft_plan *plan, int nthreads, int lru_cap) {
    size_t cap = 256;
    size_t cnt = 0;
    dir_item *items = malloc(cap * sizeof(dir_item));
    if (items == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    cleft_arena arena;
    cleft_arena_init(&arena, 65536);

    const char *last_dir = NULL;
    size_t last_dir_len = 0;

    for (size_t i = 0; i < plan->count; i++) {
        const cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_SKIP_SPARSE) {
            continue;
        }
        size_t target_dlen = te->action == CLEFT_ACT_GITLINK ? te->path_len : te->dir_len;
        if (target_dlen == 0) {
            continue;
        }
        if (last_dir != NULL && last_dir_len == target_dlen && memcmp(last_dir, te->path, target_dlen) == 0) {
            continue;
        }
        last_dir = te->path;
        last_dir_len = target_dlen;

        size_t pos = 0;
        while (pos < target_dlen) {
            while (pos < target_dlen && te->path[pos] != '/') {
                pos++;
            }
            if (cnt == cap) {
                cap *= 2;
                dir_item *ni = realloc(items, cap * sizeof(dir_item));
                if (ni == NULL) {
                    free(items);
                    cleft_arena_free(&arena);
                    return CLEFT_ERR_NOMEM;
                }
                items = ni;
            }
            char *s = cleft_arena_strndup(&arena, te->path, pos);
            if (s == NULL) {
                free(items);
                cleft_arena_free(&arena);
                return CLEFT_ERR_NOMEM;
            }
            items[cnt].path = s;
            items[cnt].len = pos;
            items[cnt].depth = path_depth(s, pos);
            cnt++;
            if (pos < target_dlen) {
                pos++;
            }
        }
    }

    if (cnt == 0) {
        free(items);
        cleft_arena_free(&arena);
        return CLEFT_OK;
    }

    qsort(items, cnt, sizeof(dir_item), dir_item_cmp);
    size_t uniq = 0;
    for (size_t i = 0; i < cnt; i++) {
        if (uniq == 0 || items[i].len != items[uniq - 1].len ||
            memcmp(items[i].path, items[uniq - 1].path, items[i].len) != 0) {
            items[uniq++] = items[i];
        }
    }

    int rc = CLEFT_OK;
    size_t idx = 0;
    while (idx < uniq && rc == CLEFT_OK) {
        int depth = items[idx].depth;
        size_t end = idx + 1;
        while (end < uniq && items[end].depth == depth) {
            end++;
        }
        size_t level_n = end - idx;
        mkdir_level_ctx mctx;
        mctx.dst_root_fd = dst_root_fd;
        mctx.lru_cap = lru_cap;
        mctx.dirs = items;
        mctx.start = idx;
        mctx.end = end;
        mctx.next_idx = idx;
        mctx.err = CLEFT_OK;
        if (level_n < 48 || nthreads <= 1) {
            mkdir_worker(&mctx);
        } else {
            int nw = nthreads;
            if ((size_t)nw > level_n / 16) {
                nw = (int)(level_n / 16);
                if (nw < 2) {
                    nw = 2;
                }
            }
            pthread_t th[16];
            if (nw > 16) {
                nw = 16;
            }
            int started = 0;
            while (started < nw - 1 &&
                   pthread_create(&th[started], NULL, mkdir_worker, &mctx) == 0) {
                started++;
            }
            mkdir_worker(&mctx);
            for (int t = 0; t < started; t++) {
                pthread_join(th[t], NULL);
            }
        }
        rc = mctx.err;
        idx = end;
    }

    free(items);
    cleft_arena_free(&arena);
    return rc;
}

typedef struct {
    size_t start;
    size_t end;
} work_chunk;

typedef struct {
    const cleft_config *cfg;
    const cleft_add_opts *opts;
    cleft_odb *odb;
    const cleft_donor_wt *donors;
    size_t donor_count;
    int *donor_root_fds;
    int dst_root_fd;
    int lru_cap;
    cleft_plan *plan;
    const size_t *dedup_master;
    const work_chunk *chunks;
    size_t chunk_count;
    size_t next_chunk;
    volatile sig_atomic_t *cancel_flag;
    int err;
} linux_pool_ctx;

typedef struct {
    linux_pool_ctx *pool;
    cleft_stats local_stats;
} linux_worker_arg;

static bool stat_same_toctou(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
           a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

static int materialize_blob_at(cleft_odb *odb, int dst_dirfd, const char *base, cleft_target_entry *te, cleft_stats *st) {
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = cleft_odb_read(odb, &te->oid, &otype, &buf, &len);
    if (rc != CLEFT_OK || otype != CLEFT_OBJ_BLOB) {
        free(buf);
        return rc != CLEFT_OK ? rc : CLEFT_ERR_FORMAT;
    }
    mode_t mode = te->mode == 0100755u ? 0777 : 0666;
    int dfd = openat(dst_dirfd, base, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (dfd < 0) {
        free(buf);
        return CLEFT_ERR_IO;
    }
    rc = len > 0 ? cleft_write_all(dfd, buf, len) : CLEFT_OK;
    free(buf);
    if (rc == CLEFT_OK) {
        if (fstat(dfd, &te->out_stat) == 0) {
            te->has_stat = true;
        }
    }
    close(dfd);
    if (rc != CLEFT_OK) {
        unlinkat(dst_dirfd, base, 0);
        return rc;
    }
    te->materialized = true;
    st->materialized_files++;
    return CLEFT_OK;
}

static int verify_cloned_fd(int fd, uint64_t size, cleft_hash_alg alg, const cleft_oid *want_oid) {
    if (lseek(fd, 0, SEEK_SET) != 0) {
        return CLEFT_ERR_IO;
    }
    cleft_oid got;
    int rc = cleft_hash_file_as_blob(alg, fd, size, true, &got);
    if (rc != CLEFT_OK) {
        return rc;
    }
    return cleft_oid_eq(&got, want_oid) ? CLEFT_OK : CLEFT_ERR_FORMAT;
}

static int materialize_symlink_at(
    const cleft_config *cfg,
    cleft_odb *odb,
    int dst_dirfd,
    const char *base,
    cleft_target_entry *te,
    cleft_stats *st
) {
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = cleft_odb_read(odb, &te->oid, &otype, &buf, &len);
    if (rc != CLEFT_OK || otype != CLEFT_OBJ_BLOB) {
        free(buf);
        return rc != CLEFT_OK ? rc : CLEFT_ERR_FORMAT;
    }
    if (cfg->symlinks) {
        if (symlinkat((const char *)buf, dst_dirfd, base) != 0) {
            free(buf);
            return CLEFT_ERR_IO;
        }
        if (fstatat(dst_dirfd, base, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
            te->has_stat = true;
        }
    } else {
        int dfd = openat(dst_dirfd, base, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (dfd < 0) {
            free(buf);
            return CLEFT_ERR_IO;
        }
        rc = len > 0 ? cleft_write_all(dfd, buf, len) : CLEFT_OK;
        if (rc == CLEFT_OK && fstat(dfd, &te->out_stat) == 0) {
            te->has_stat = true;
        }
        close(dfd);
        if (rc != CLEFT_OK) {
            unlinkat(dst_dirfd, base, 0);
        }
    }
    free(buf);
    if (rc == CLEFT_OK) {
        st->symlink_files++;
    }
    return rc;
}

static int process_linux_entry(
    linux_pool_ctx *pool,
    dirfd_lru *lru,
    cleft_target_entry *te,
    cleft_stats *st
) {
    const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
    int dst_dirfd = dirfd_lru_get(lru, 0, pool->dst_root_fd, te->path, te->dir_len);
    if (dst_dirfd < 0) {
        return CLEFT_ERR_IO;
    }

    if (te->action == CLEFT_ACT_GITLINK) {
        if (fstatat(dst_dirfd, base, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
            te->out_stat.st_size = 0;
            te->has_stat = true;
        }
        st->gitlink_entries++;
        return CLEFT_OK;
    }

    if (te->action == CLEFT_ACT_SYMLINK) {
        return materialize_symlink_at(pool->cfg, pool->odb, dst_dirfd, base, te, st);
    }

    if (te->action == CLEFT_ACT_CLONE_PATH || te->action == CLEFT_ACT_CLONE_OID) {
        const cleft_index_entry *de = te->donor_entry;
        mode_t mode = te->mode == 0100755u ? 0777 : 0666;
        if (de != NULL && de->file_size == 0 && cleft_oid_is_empty_blob(&te->oid)) {
            int dfd = openat(dst_dirfd, base, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
            if (dfd < 0) {
                return CLEFT_ERR_IO;
            }
            if (fstat(dfd, &te->out_stat) == 0) {
                te->has_stat = true;
            }
            close(dfd);
            st->zero_byte_files++;
            return CLEFT_OK;
        }
        if (de != NULL && te->donor_wt_idx < pool->donor_count && pool->donor_root_fds[te->donor_wt_idx] >= 0) {
            size_t d_dirlen = 0;
            for (size_t k = de->path_len; k > 0; k--) {
                if (de->path[k - 1] == '/') {
                    d_dirlen = k - 1;
                    break;
                }
            }
            const char *sbase = d_dirlen > 0 ? de->path + d_dirlen + 1 : de->path;
            int sdirfd = dirfd_lru_get(lru, (int)(te->donor_wt_idx + 1), pool->donor_root_fds[te->donor_wt_idx], de->path, d_dirlen);
            if (sdirfd >= 0) {
                int sfd = openat(sdirfd, sbase, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
                if (sfd >= 0) {
                    struct stat st_before;
                    if (fstat(sfd, &st_before) == 0 &&
                        cleft_index_entry_matches_stat(de, &st_before, pool->cfg->trust_ctime, pool->cfg->file_mode)) {
                        bool verify = pool->opts->verify_mode == CLEFT_VERIFY_HASH || te->verify_donor;
                        int dflags = (verify ? O_RDWR : O_WRONLY) |
                                     O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
                        int dfd = openat(dst_dirfd, base, dflags, mode);
                        if (dfd >= 0) {
                            bool cloned_ok = false;
                            if (ioctl(dfd, FICLONE, sfd) == 0) {
                                cloned_ok = true;
                            } else if ((errno == EOPNOTSUPP || errno == EINVAL) &&
                                       (st_before.st_size <= 16384 || allow_copy_fallback_env())) {
                                if (copy_fd_all(sfd, dfd, st_before.st_size) == CLEFT_OK) {
                                    cloned_ok = true;
                                }
                            }
                            if (cloned_ok) {
                                struct stat st_after;
                                if (fstat(sfd, &st_after) == 0 && stat_same_toctou(&st_before, &st_after)) {
                                    bool hash_ok = true;
                                    if (verify) {
                                        hash_ok = verify_cloned_fd(dfd, (uint64_t)st_before.st_size, pool->cfg->hash_alg, &te->oid) == CLEFT_OK;
                                    }
                                    if (hash_ok) {
                                        struct timespec ts[2];
                                        ts[0] = st_before.st_atim;
                                        ts[1] = st_before.st_mtim;
                                        (void)futimens(dfd, ts);
                                    }
                                    if (hash_ok && fstat(dfd, &te->out_stat) == 0) {
                                        te->has_stat = true;
                                        close(dfd);
                                        close(sfd);
                                        st->cloned_files++;
                                        if (te->action == CLEFT_ACT_CLONE_OID) {
                                            st->oid_donor_matches++;
                                        }
                                        return CLEFT_OK;
                                    }
                                }
                            }
                            close(dfd);
                            unlinkat(dst_dirfd, base, 0);
                        }
                    }
                    close(sfd);
                }
            }
        }
    }

    return materialize_blob_at(pool->odb, dst_dirfd, base, te, st);
}

static void *linux_pool_worker(void *arg) {
    linux_worker_arg *wa = (linux_worker_arg *)arg;
    linux_pool_ctx *pool = wa->pool;
    dirfd_lru lru;
    dirfd_lru_init(&lru, pool->lru_cap);

    for (;;) {
        if (pool->cancel_flag != NULL && *pool->cancel_flag != 0) {
            __atomic_store_n(&pool->err, CLEFT_ERR_SIGNAL, __ATOMIC_RELEASE);
            break;
        }
        if (__atomic_load_n(&pool->err, __ATOMIC_ACQUIRE) != CLEFT_OK) {
            break;
        }
        size_t ci = __atomic_fetch_add(&pool->next_chunk, 1, __ATOMIC_RELAXED);
        if (ci >= pool->chunk_count) {
            break;
        }
        const work_chunk *ch = &pool->chunks[ci];
        for (size_t i = ch->start; i < ch->end; i++) {
            cleft_target_entry *te = &pool->plan->entries[i];
            if (te->action == CLEFT_ACT_SKIP_SPARSE) {
                wa->local_stats.skipped_sparse_files++;
                continue;
            }
            if (te->action == CLEFT_ACT_ATTR_CHECKOUT) {
                wa->local_stats.attr_fallback_files++;
                continue;
            }
            if (te->case_collision) {
                continue;
            }
            if (pool->dedup_master[i] != SIZE_MAX) {
                continue;
            }
            int rc = process_linux_entry(pool, &lru, te, &wa->local_stats);
            if (rc != CLEFT_OK) {
                __atomic_store_n(&pool->err, rc, __ATOMIC_RELEASE);
                break;
            }
        }
    }

    dirfd_lru_free(&lru);
    return NULL;
}

typedef struct {
    const uint8_t *oid_bytes;
    uint8_t oid_len;
    size_t master_idx;
} dedup_slot;

static size_t *build_dedup_masters(const cleft_plan *plan, size_t *dedup_count_out) {
    *dedup_count_out = 0;
    size_t *masters = malloc(plan->count * sizeof(size_t));
    if (masters == NULL) {
        return NULL;
    }
    size_t mat_count = 0;
    for (size_t i = 0; i < plan->count; i++) {
        masters[i] = SIZE_MAX;
        if (plan->entries[i].action == CLEFT_ACT_MATERIALIZE && !plan->entries[i].case_collision) {
            mat_count++;
        }
    }
    if (mat_count < 2) {
        return masters;
    }
    size_t cap = 128;
    while (cap < mat_count * 2) {
        cap *= 2;
    }
    dedup_slot *tab = calloc(cap, sizeof(dedup_slot));
    if (tab == NULL) {
        return masters;
    }
    size_t mask = cap - 1;
    for (size_t i = 0; i < plan->count; i++) {
        const cleft_target_entry *te = &plan->entries[i];
        if (te->action != CLEFT_ACT_MATERIALIZE || te->case_collision) {
            continue;
        }
        uint64_t h = 14695981039346656037ULL;
        for (size_t k = 0; k < 8 && k < te->oid.len; k++) {
            h ^= (uint64_t)te->oid.bytes[k];
            h *= 1099511628211ULL;
        }
        size_t s = (size_t)h & mask;
        for (;;) {
            if (tab[s].oid_bytes == NULL) {
                tab[s].oid_bytes = te->oid.bytes;
                tab[s].oid_len = te->oid.len;
                tab[s].master_idx = i;
                break;
            }
            if (tab[s].oid_len == te->oid.len && memcmp(tab[s].oid_bytes, te->oid.bytes, te->oid.len) == 0) {
                masters[i] = tab[s].master_idx;
                (*dedup_count_out)++;
                break;
            }
            s = (s + 1) & mask;
        }
    }
    free(tab);
    return masters;
}

int cleft_cow_materialize(
    const cleft_config *cfg,
    const cleft_add_opts *opts,
    cleft_odb *odb,
    const cleft_donor_wt *donors,
    size_t donor_count,
    const char *dest_root,
    cleft_plan *plan,
    cleft_stats *stats,
    volatile sig_atomic_t *cancel_flag
) {
    if (plan->has_case_collisions) {
        for (size_t i = 0; i < plan->count; i++) {
            const cleft_target_entry *te = &plan->entries[i];
            if (te->case_collision && te->action == CLEFT_ACT_ATTR_CHECKOUT) {
                return CLEFT_ERR_FALLBACK;
            }
        }
    }

    int dst_root_fd = open(dest_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dst_root_fd < 0) {
        return CLEFT_ERR_IO;
    }

    int nthreads = cleft_cpu_count() * 2;
    if (nthreads < 4) {
        nthreads = 4;
    }
    if (nthreads > 16) {
        nthreads = 16;
    }

    int lru_cap = DIRFD_LRU_SLOTS;
    int single_lru_cap = DIRFD_LRU_SLOTS;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        long cur = (long)rl.rlim_cur;
        long avail = cur - (32 + (long)donor_count);
        if (avail < 8) {
            nthreads = 1;
            lru_cap = 2;
            single_lru_cap = 2;
        } else {
            if ((long)nthreads * 6 > avail) {
                nthreads = (int)(avail / 6);
                if (nthreads < 1) {
                    nthreads = 1;
                }
            }
            long per_thread = (avail - (long)nthreads * 2) / (long)nthreads;
            if (per_thread < 2) {
                per_thread = 2;
            }
            if (per_thread > DIRFD_LRU_SLOTS) {
                per_thread = DIRFD_LRU_SLOTS;
            }
            lru_cap = (int)per_thread;
            long single = avail - 4;
            if (single < 2) {
                single = 2;
            }
            if (single > DIRFD_LRU_SLOTS) {
                single = DIRFD_LRU_SLOTS;
            }
            single_lru_cap = (int)single;
        }
    }

    int rc = create_dirs_bfs(dst_root_fd, plan, nthreads, lru_cap);
    if (rc != CLEFT_OK) {
        close(dst_root_fd);
        return rc;
    }

    int *donor_root_fds = NULL;
    if (donor_count > 0) {
        donor_root_fds = malloc(donor_count * sizeof(int));
        if (donor_root_fds == NULL) {
            close(dst_root_fd);
            return CLEFT_ERR_NOMEM;
        }
        for (size_t d = 0; d < donor_count; d++) {
            donor_root_fds[d] = donors[d].loaded ? open(donors[d].root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
        }
    }

    size_t dedup_count = 0;
    size_t *dedup_master = build_dedup_masters(plan, &dedup_count);
    if (dedup_master == NULL) {
        if (donor_root_fds != NULL) {
            for (size_t d = 0; d < donor_count; d++) {
                if (donor_root_fds[d] >= 0) {
                    close(donor_root_fds[d]);
                }
            }
            free(donor_root_fds);
        }
        close(dst_root_fd);
        return CLEFT_ERR_NOMEM;
    }

    size_t chunk_cap = 256;
    size_t chunk_cnt = 0;
    work_chunk *chunks = malloc(chunk_cap * sizeof(work_chunk));
    if (chunks == NULL) {
        free(dedup_master);
        if (donor_root_fds != NULL) {
            for (size_t d = 0; d < donor_count; d++) {
                if (donor_root_fds[d] >= 0) {
                    close(donor_root_fds[d]);
                }
            }
            free(donor_root_fds);
        }
        close(dst_root_fd);
        return CLEFT_ERR_NOMEM;
    }
    size_t idx = 0;
    while (idx < plan->count) {
        size_t start = idx;
        uint32_t dlen = plan->entries[start].dir_len;
        const char *dpath = plan->entries[start].path;
        idx++;
        while (idx < plan->count && (idx - start) < 128 &&
               plan->entries[idx].dir_len == dlen &&
               (dlen == 0 || memcmp(plan->entries[idx].path, dpath, dlen) == 0)) {
            idx++;
        }
        if (chunk_cnt == chunk_cap) {
            chunk_cap *= 2;
            work_chunk *nc = realloc(chunks, chunk_cap * sizeof(work_chunk));
            if (nc == NULL) {
                rc = CLEFT_ERR_NOMEM;
                break;
            }
            chunks = nc;
        }
        chunks[chunk_cnt].start = start;
        chunks[chunk_cnt].end = idx;
        chunk_cnt++;
    }

    if (rc == CLEFT_OK && chunk_cnt > 0) {
        linux_pool_ctx pool;
        memset(&pool, 0, sizeof(pool));
        pool.cfg = cfg;
        pool.opts = opts;
        pool.odb = odb;
        pool.donors = donors;
        pool.donor_count = donor_count;
        pool.donor_root_fds = donor_root_fds;
        pool.dst_root_fd = dst_root_fd;
        pool.lru_cap = lru_cap;
        pool.plan = plan;
        pool.dedup_master = dedup_master;
        pool.chunks = chunks;
        pool.chunk_count = chunk_cnt;
        pool.next_chunk = 0;
        pool.cancel_flag = cancel_flag;
        pool.err = CLEFT_OK;

        int nw = nthreads;
        if ((size_t)nw > chunk_cnt) {
            nw = (int)chunk_cnt;
        }
        if (nw < 1) {
            nw = 1;
        }
        linux_worker_arg wargs[16];
        pthread_t th[16];
        memset(wargs, 0, sizeof(wargs));
        for (int t = 0; t < nw; t++) {
            wargs[t].pool = &pool;
        }
        if (nw == 1) {
            linux_pool_worker(&wargs[0]);
        } else {
            int started = 0;
            while (started < nw - 1 &&
                   pthread_create(&th[started], NULL, linux_pool_worker, &wargs[started]) == 0) {
                started++;
            }
            linux_pool_worker(&wargs[started]);
            for (int t = 0; t < started; t++) {
                pthread_join(th[t], NULL);
            }
        }
        for (int t = 0; t < nw; t++) {
            stats->cloned_files += wargs[t].local_stats.cloned_files;
            stats->oid_donor_matches += wargs[t].local_stats.oid_donor_matches;
            stats->materialized_files += wargs[t].local_stats.materialized_files;
            stats->symlink_files += wargs[t].local_stats.symlink_files;
            stats->gitlink_entries += wargs[t].local_stats.gitlink_entries;
            stats->attr_fallback_files += wargs[t].local_stats.attr_fallback_files;
            stats->zero_byte_files += wargs[t].local_stats.zero_byte_files;
            stats->skipped_sparse_files += wargs[t].local_stats.skipped_sparse_files;
        }
        rc = pool.err;
    }

    if (rc == CLEFT_OK && dedup_count > 0) {
        dirfd_lru lru;
        dirfd_lru_init(&lru, single_lru_cap);
        for (size_t i = 0; i < plan->count; i++) {
            if (dedup_master[i] == SIZE_MAX) {
                continue;
            }
            cleft_target_entry *te = &plan->entries[i];
            const cleft_target_entry *me = &plan->entries[dedup_master[i]];
            const char *mbase = me->dir_len > 0 ? me->path + me->dir_len + 1 : me->path;
            const char *tbase = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
            int mdir = dirfd_lru_get(&lru, 0, dst_root_fd, me->path, me->dir_len);
            int tdir = dirfd_lru_get(&lru, 0, dst_root_fd, te->path, te->dir_len);
            bool ok = false;
            if (mdir >= 0 && tdir >= 0) {
                int sfd = openat(mdir, mbase, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (sfd >= 0) {
                    mode_t mode = te->mode == 0100755u ? 0777 : 0666;
                    int dfd = openat(tdir, tbase, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
                    if (dfd >= 0) {
                        if ((me->has_stat && me->out_stat.st_size == 0 && cleft_oid_is_empty_blob(&te->oid)) || ioctl(dfd, FICLONE, sfd) == 0 ||
                            (allow_copy_fallback_env() && copy_fd_all(sfd, dfd, me->out_stat.st_size) == CLEFT_OK)) {
                            if (fstat(dfd, &te->out_stat) == 0) {
                                te->has_stat = true;
                                ok = true;
                                stats->dedup_cloned_files++;
                            }
                        }
                        close(dfd);
                        if (!ok) {
                            unlinkat(tdir, tbase, 0);
                        }
                    }
                    close(sfd);
                }
            }
            if (!ok) {
                if (tdir < 0 || materialize_blob_at(odb, tdir, tbase, te, stats) != CLEFT_OK) {
                    rc = CLEFT_ERR_IO;
                    break;
                }
            }
        }
        dirfd_lru_free(&lru);
    }

    if (rc == CLEFT_OK && plan->has_case_collisions) {
        dirfd_lru lru;
        dirfd_lru_init(&lru, single_lru_cap);
        for (size_t i = 0; i < plan->count; i++) {
            cleft_target_entry *te = &plan->entries[i];
            if (!te->case_collision || te->action == CLEFT_ACT_SKIP_SPARSE || te->action == CLEFT_ACT_ATTR_CHECKOUT) {
                continue;
            }
            const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
            int tdir = dirfd_lru_get(&lru, 0, dst_root_fd, te->path, te->dir_len);
            if (tdir < 0) {
                rc = CLEFT_ERR_IO;
                break;
            }
            if (te->action == CLEFT_ACT_GITLINK) {
                if (mkdirat(tdir, base, 0777) != 0 && errno != EEXIST) {
                    (void)unlinkat(tdir, base, 0);
                    if (mkdirat(tdir, base, 0777) != 0 && errno != EEXIST) {
                        rc = CLEFT_ERR_IO;
                        break;
                    }
                }
                if (fstatat(tdir, base, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
                    te->out_stat.st_size = 0;
                    te->has_stat = true;
                }
                stats->gitlink_entries++;
            } else if (te->action == CLEFT_ACT_SYMLINK) {
                (void)unlinkat(tdir, base, 0);
                rc = materialize_symlink_at(cfg, odb, tdir, base, te, stats);
                if (rc != CLEFT_OK) {
                    break;
                }
            } else {
                (void)unlinkat(tdir, base, 0);
                rc = materialize_blob_at(odb, tdir, base, te, stats);
                if (rc != CLEFT_OK) {
                    break;
                }
            }
        }
        dirfd_lru_free(&lru);
    }

    free(chunks);
    free(dedup_master);
    if (donor_root_fds != NULL) {
        for (size_t d = 0; d < donor_count; d++) {
            if (donor_root_fds[d] >= 0) {
                close(donor_root_fds[d]);
            }
        }
        free(donor_root_fds);
    }
    close(dst_root_fd);
    return rc;
}

#else
typedef int cleft_cow_linux_unused;
#endif
