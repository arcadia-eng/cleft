#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "dedupe.h"
#include "config.h"
#include "cow.h"
#include "index.h"
#include "odb.h"
#include "util.h"
#include "worktree.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#elif defined(__APPLE__)
#include <sys/acl.h>
#include <sys/clonefile.h>
#endif

#if defined(__clang__)
#define CLEFT_DEDUPE_COLD __attribute__((cold, minsize))
#define CLEFT_DEDUPE_NOINLINE __attribute__((cold, minsize, noinline))
#else
#define CLEFT_DEDUPE_COLD __attribute__((cold))
#define CLEFT_DEDUPE_NOINLINE __attribute__((cold, noinline))
#endif

#define DEDUPE_CMP_BUFSZ 65536u
#define EXT_FLAG_SHARED 1u
#define EXT_FLAG_ENCODED 2u
#if defined(__linux__)
#define DEDUPE_CHUNK_MAX (16ULL * 1024ULL * 1024ULL)
#endif
#if defined(__APPLE__)
#define DEDUPE_APFS_CLEAR_FLAGS (UF_IMMUTABLE | UF_APPEND | UF_NODUMP | UF_HIDDEN | UF_OPAQUE)
#define DEDUPE_STAT_MTIME(st) ((st)->st_mtimespec)
#define DEDUPE_STAT_CTIME(st) ((st)->st_ctimespec)
#else
#define DEDUPE_STAT_MTIME(st) ((st)->st_mtim)
#define DEDUPE_STAT_CTIME(st) ((st)->st_ctim)
#endif

typedef struct {
    char *root_dir;
    char *git_dir;
    char *index_path;
    char fs_type[32];
    dev_t root_dev;
    int root_fd;
    cleft_index index;
    bool trust_ctime;
    bool file_mode;
    bool cow_ok;
    bool probe_reliable;
    bool loaded;
    bool index_dirty;
} dedupe_wt;

typedef struct {
    dedupe_wt *wts;
    size_t count;
    size_t cap;
    char *tmp_path;
} dedupe_wt_list;

typedef struct {
    dev_t dev;
    ino_t ino;
    uint64_t size;
    uint64_t alloc_bytes;
    cleft_oid oid;
    uint32_t wt_idx;
    uint32_t entry_idx;
    struct timespec mtime;
    struct timespec ctime;
#if defined(__linux__)
    bool read_only;
#endif
} dedupe_file;

typedef struct {
    size_t file_idx;
    uint64_t unshared_bytes;
    uint64_t gained;
    bool mapped;
} cluster_member;

typedef struct {
    uint64_t phys;
    uint64_t len;
#if defined(__linux__)
    uint8_t flags;
#endif
    bool is_hole;
} extent_info;

typedef struct {
    uint64_t phys;
    uint64_t len;
    uint32_t owner;
#if defined(__linux__)
    uint8_t flags;
#endif
} extent_span;

typedef struct {
    extent_span *items;
    size_t count;
    size_t cap;
} span_vec;

typedef struct {
    uint64_t pos;
    int tag;
} span_ev;

typedef struct {
    cleft_repo repo;
    cleft_config base_cfg;
    cleft_cow_probe_result probe;
    cleft_odb large_odb;
    bool large_odb_open;
    char index_override[CLEFT_PATH_MAX];
    char scratch[3][CLEFT_PATH_MAX];
} dedupe_run_state;

static CLEFT_DEDUPE_NOINLINE void close_fd_pair(int fd, int dirfd, int root_fd) {
    if (fd >= 0) {
        close(fd);
    }
    if (dirfd >= 0 && dirfd != root_fd) {
        close(dirfd);
    }
}

static CLEFT_DEDUPE_NOINLINE void free_dedupe_wt(dedupe_wt *w) {
    if (w->loaded) {
        cleft_index_free(&w->index);
    }
    if (w->root_fd >= 0) {
        close(w->root_fd);
    }
    free(w->root_dir);
    free(w->git_dir);
    free(w->index_path);
}

static CLEFT_DEDUPE_COLD bool is_dirty_open_err(int err) {
    return err == ENOENT || err == ENOTDIR || err == ELOOP;
}

static CLEFT_DEDUPE_NOINLINE void record_skip(cleft_dedupe_report *rep, bool dirty) {
    if (dirty) {
        rep->skipped_dirty++;
    } else {
        rep->skipped_other++;
    }
}

static CLEFT_DEDUPE_NOINLINE void set_wt_probe(dedupe_wt *w, bool cow_ok, bool reliable, const char *fs_type) {
    w->cow_ok = cow_ok;
    w->probe_reliable = reliable;
    cleft_copy_cstr(w->fs_type, sizeof(w->fs_type), fs_type);
}

static CLEFT_DEDUPE_NOINLINE bool resolve_path_from(const char *base_dir, const char *p, bool require_real, char out[CLEFT_PATH_MAX]) {
    char joined[CLEFT_PATH_MAX];
    if (p == NULL || p[0] == '\0' ||
        !cleft_path_join_rel((base_dir != NULL && base_dir[0] != '\0') ? base_dir : ".", p, joined, sizeof(joined))) {
        return false;
    }
    if (cleft_path_realpath(joined, out, CLEFT_PATH_MAX) == CLEFT_OK) {
        return true;
    }
    const char *slash = require_real ? NULL : strrchr(joined, '/');
    char parent[CLEFT_PATH_MAX];
    return slash != NULL &&
           cleft_path_dirname(joined, parent, sizeof(parent)) == CLEFT_OK &&
           cleft_path_realpath(parent, parent, sizeof(parent)) == CLEFT_OK &&
           cleft_path_join(out, CLEFT_PATH_MAX, parent, slash + 1) == CLEFT_OK;
}

static CLEFT_DEDUPE_NOINLINE size_t run_git_split(
    const char *cwd,
    const char *const *argv,
    cleft_buf *buf,
    const char **lines_out,
    size_t max_lines,
    int *rc_out
) {
    cleft_buf_reset(buf);
    int rc = cleft_run_git_capture(cwd, argv, true, buf);
    if (rc_out != NULL) {
        *rc_out = rc;
    }
    if (rc != 0 || buf->data == NULL || buf->len == 0) {
        return 0;
    }
    size_t n = 0;
    size_t pos = 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (n < max_lines && cleft_next_line((const uint8_t *)buf->data, buf->len, &pos, &lp, &l)) {
        char *s = buf->data + (size_t)(lp - (const uint8_t *)buf->data);
        s[l] = '\0';
        lines_out[n++] = s;
    }
    return n;
}

static CLEFT_DEDUPE_NOINLINE bool run_git_resolve_one(
    const char *cwd,
    const char *const *argv,
    cleft_buf *buf,
    const char *fallback,
    bool require_real,
    char out[CLEFT_PATH_MAX]
) {
    const char *line = NULL;
    const char *val = run_git_split(cwd, argv, buf, &line, 1, NULL) >= 1 && line[0] != '\0' ? line : fallback;
    return resolve_path_from(cwd, val, require_real, out);
}

static CLEFT_DEDUPE_NOINLINE int add_wt_unique(
    dedupe_wt_list *list,
    const char *root_dir,
    const char *git_dir,
    const char *index_override
) {
    char *real_root = list->tmp_path;
    if (cleft_path_realpath(root_dir, real_root, CLEFT_PATH_MAX) != CLEFT_OK) {
        return 0;
    }
    struct stat st;
    if (stat(real_root, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return 0;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->wts[i].root_dir, real_root) == 0) {
            return 1;
        }
    }
    int rfd = open(real_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rfd < 0) {
        return 0;
    }
    if (!cleft_vec_grow((void **)&list->wts, &list->cap, list->count + 1, sizeof(dedupe_wt), 8)) {
        close(rfd);
        return -1;
    }
    dedupe_wt *w = &list->wts[list->count];
    memset(w, 0, sizeof(*w));
    w->root_dev = st.st_dev;
    w->root_fd = rfd;
    w->root_dir = strdup(real_root);
    w->git_dir = strdup(git_dir);
    w->index_path = (index_override != NULL && index_override[0] != '\0')
        ? strdup(index_override)
        : cleft_path_join_alloc(git_dir, "index");
    if (w->root_dir == NULL || w->git_dir == NULL || w->index_path == NULL) {
        free_dedupe_wt(w);
        return -1;
    }
    list->count++;
    return 1;
}

static CLEFT_DEDUPE_COLD int cmp_wt_root(const void *a, const void *b) {
    return strcmp(((const dedupe_wt *)a)->root_dir, ((const dedupe_wt *)b)->root_dir);
}

static CLEFT_DEDUPE_NOINLINE int open_rel_nofollow(
    int root_fd,
    const char *rel,
    int leaf_flags,
    int *parent_fd_out,
    const char **leaf_out,
    struct stat *lstat_out
) {
    int dir_fd = root_fd;
    const char *p = rel;
    int saved = EINVAL;
    const char *slash;
    while ((slash = strchr(p, '/')) != NULL) {
        size_t slen = (size_t)(slash - p);
        if (slen == 0 || slen > NAME_MAX) {
            goto fail;
        }
        char seg[NAME_MAX + 1];
        memcpy(seg, p, slen);
        seg[slen] = '\0';
        int next_fd = openat(dir_fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        saved = errno;
        close_fd_pair(-1, dir_fd, root_fd);
        dir_fd = next_fd;
        if (dir_fd < 0) {
            goto fail;
        }
        p = slash + 1;
    }
    if (p[0] == '\0') {
        saved = EINVAL;
        goto fail;
    }
    if (leaf_out != NULL) {
        *leaf_out = p;
    }
    int res;
    res = leaf_flags < 0
        ? fstatat(dir_fd, p, lstat_out, AT_SYMLINK_NOFOLLOW)
        : openat(dir_fd, p, leaf_flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (res < 0) {
        saved = errno;
        goto fail;
    }
    if (parent_fd_out != NULL) {
        *parent_fd_out = dir_fd;
    } else {
        close_fd_pair(-1, dir_fd, root_fd);
    }
    return res;
fail:
    close_fd_pair(-1, dir_fd, root_fd);
    errno = saved;
    return -1;
}

static CLEFT_DEDUPE_COLD int cmp_u64(uint64_t a, uint64_t b) {
    return (a > b) - (a < b);
}

static CLEFT_DEDUPE_COLD int cmp_dedupe_file(const void *a, const void *b) {
    const dedupe_file *fa = (const dedupe_file *)a;
    const dedupe_file *fb = (const dedupe_file *)b;
    int c;
    if ((c = cmp_u64((uint64_t)fa->dev, (uint64_t)fb->dev)) != 0 ||
        (c = cmp_u64(fa->size, fb->size)) != 0 ||
        (c = cleft_oid_cmp(&fa->oid, &fb->oid)) != 0 ||
#if defined(__linux__)
        (c = (int)fb->read_only - (int)fa->read_only) != 0 ||
#endif
        (c = cmp_u64(fa->wt_idx, fb->wt_idx)) != 0) {
        return c;
    }
    return cmp_u64(fa->entry_idx, fb->entry_idx);
}

static CLEFT_DEDUPE_COLD int cmp_span_ev(const void *a, const void *b) {
    return cmp_u64(((const span_ev *)a)->pos, ((const span_ev *)b)->pos);
}

#if defined(__linux__)
static CLEFT_DEDUPE_COLD int cmp_enc_span(const void *a, const void *b) {
    const extent_span *sa = *(const extent_span *const *)a;
    const extent_span *sb = *(const extent_span *const *)b;
    return cmp_u64(sa->phys, sb->phys);
}

static CLEFT_DEDUPE_COLD int cmp_span_phys(const void *a, const void *b) {
    const extent_span *sa = *(const extent_span *const *)a;
    const extent_span *sb = *(const extent_span *const *)b;
    int c = cmp_u64(sa->phys, sb->phys);
    return c != 0 ? c : cmp_u64(sa->len, sb->len);
}
#endif

static CLEFT_DEDUPE_COLD int query_extent_range(int fd, uint64_t off, uint64_t rem, extent_info *out) {
    memset(out, 0, sizeof(*out));
#if defined(__linux__)
    union {
        struct fiemap fm;
        uint8_t raw[sizeof(struct fiemap) + sizeof(struct fiemap_extent)];
    } u;
    memset(&u, 0, sizeof(u));
    u.fm.fm_start = off;
    u.fm.fm_length = rem;
    u.fm.fm_flags = FIEMAP_FLAG_SYNC;
    u.fm.fm_extent_count = 1;
    if (ioctl(fd, FS_IOC_FIEMAP, &u.fm) != 0) {
        return 0;
    }
    if (u.fm.fm_mapped_extents == 0) {
        out->is_hole = true;
        out->len = rem;
        return 1;
    }
    const struct fiemap_extent *fe = &u.fm.fm_extents[0];
    if ((fe->fe_flags & FIEMAP_EXTENT_DATA_INLINE) != 0) {
        return -1;
    }
    if (fe->fe_logical > off) {
        uint64_t gap = fe->fe_logical - off;
        out->is_hole = true;
        out->len = gap < rem ? gap : rem;
        return 1;
    }
    if ((fe->fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC)) != 0 ||
        fe->fe_physical == 0 || fe->fe_length <= off - fe->fe_logical) {
        return 0;
    }
    uint64_t delta = off - fe->fe_logical;
    uint64_t avail = fe->fe_length - delta;
    if ((fe->fe_flags & FIEMAP_EXTENT_SHARED) != 0) {
        out->flags |= EXT_FLAG_SHARED;
    }
    if ((fe->fe_flags & FIEMAP_EXTENT_ENCODED) != 0) {
        out->flags |= EXT_FLAG_ENCODED;
        out->phys = fe->fe_physical;
    } else {
        out->phys = fe->fe_physical + delta;
    }
    out->len = avail < rem ? avail : rem;
    return 1;
#elif defined(__APPLE__)
    struct log2phys l2p = {0, (off_t)rem, (off_t)off};
    if (fcntl(fd, F_LOG2PHYS_EXT, &l2p) != 0 || l2p.l2p_contigbytes <= 0 || l2p.l2p_devoffset == 0) {
        return 0;
    }
    uint64_t step = (uint64_t)l2p.l2p_contigbytes;
    out->len = step > rem ? rem : step;
    if (l2p.l2p_devoffset < 0) {
        out->is_hole = true;
    } else {
        out->phys = (uint64_t)l2p.l2p_devoffset;
    }
    return 1;
#else
    (void)fd;
    (void)off;
    (void)rem;
    return 0;
#endif
}

#if defined(__linux__)
static CLEFT_DEDUPE_COLD bool push_span(span_vec *sv, uint64_t phys, uint64_t len, uint32_t owner, uint8_t flags) {
    if (!cleft_vec_grow((void **)&sv->items, &sv->cap, sv->count + 1, sizeof(extent_span), 16)) {
        return false;
    }
    sv->items[sv->count++] = (extent_span){phys, len, owner, flags};
    return true;
}
#else
static CLEFT_DEDUPE_COLD bool push_span(span_vec *sv, uint64_t phys, uint64_t len, uint32_t owner) {
    if (!cleft_vec_grow((void **)&sv->items, &sv->cap, sv->count + 1, sizeof(extent_span), 16)) {
        return false;
    }
    sv->items[sv->count++] = (extent_span){phys, len, owner};
    return true;
}
#endif

#if defined(__linux__)
static CLEFT_DEDUPE_NOINLINE int inspect_extent_diff(
#else
static CLEFT_DEDUPE_COLD int inspect_extent_diff(
#endif
    int fd_a,
    int fd_b,
    uint64_t size,
    uint64_t alloc_cap,
    uint32_t owner,
    span_vec *sv,
    bool *mapped_out,
    uint64_t *unshared_out
) {
    uint64_t off = 0;
    uint64_t unshared = 0;
    bool all_mapped = true;
    size_t saved_count = sv != NULL ? sv->count : 0;
#if defined(__linux__)
    uint64_t eb_end = 0;
#endif
    while (off < size) {
        uint64_t rem = size - off;
        extent_info ea;
        extent_info eb;
        int ra = query_extent_range(fd_a, off, rem, &ea);
#if defined(__linux__)
        int rb = ra < 0 ? 0 : query_extent_range(fd_b, off, rem, &eb);
        if (ra < 0 || rb < 0) {
            if (sv != NULL) {
                sv->count = saved_count;
            }
            return ra < 0 ? -3 : -1;
        }
#else
        int rb = query_extent_range(fd_b, off, rem, &eb);
#endif
        if (ra == 0 || rb == 0 || ea.len == 0 || eb.len == 0) {
            all_mapped = false;
            unshared += rem;
            break;
        }
#if defined(__linux__)
        bool in_same_eb = off < eb_end;
        if (!in_same_eb) {
            eb_end = off + eb.len;
        }
#endif
        uint64_t step = ea.len < eb.len ? ea.len : eb.len;
        if (!eb.is_hole &&
            (ea.is_hole || ea.phys != eb.phys
#if defined(__linux__)
             || ((ea.flags ^ eb.flags) & EXT_FLAG_ENCODED) != 0
#endif
            )) {
            unshared += step;
            if (sv != NULL) {
#if defined(__linux__)
                if (in_same_eb && sv->count > saved_count &&
                    sv->items[sv->count - 1].owner == owner &&
                    sv->items[sv->count - 1].flags == eb.flags &&
                    ((eb.flags & EXT_FLAG_ENCODED) != 0
                         ? sv->items[sv->count - 1].phys == eb.phys
                         : sv->items[sv->count - 1].phys + sv->items[sv->count - 1].len == eb.phys)) {
                    sv->items[sv->count - 1].len += step;
                } else if (!push_span(sv, eb.phys, step, owner, eb.flags)) {
                    sv->count = saved_count;
                    return -2;
                }
#else
                if (!push_span(sv, eb.phys, step, owner)) {
                    sv->count = saved_count;
                    return -2;
                }
#endif
            }
        }
        off += step;
    }
    if (!all_mapped && sv != NULL) {
        sv->count = saved_count;
    }
    if (unshared > alloc_cap) {
        unshared = alloc_cap;
    }
    if (mapped_out != NULL) {
        *mapped_out = all_mapped;
    }
    if (unshared_out != NULL) {
        *unshared_out = unshared;
    }
    return unshared == 0 && size > 0 ? 1 : 0;
}

static CLEFT_DEDUPE_COLD int collect_donor_held_spans(int donor_fd, uint64_t size, span_vec *sv) {
    for (uint64_t off = 0; off < size;) {
        extent_info ed;
        if (query_extent_range(donor_fd, off, size - off, &ed) <= 0 || ed.len == 0) {
            break;
        }
#if defined(__linux__)
        if (!ed.is_hole && !push_span(sv, ed.phys, ed.len, UINT32_MAX, ed.flags)) {
#else
        if (!ed.is_hole && !push_span(sv, ed.phys, ed.len, UINT32_MAX)) {
#endif
            return -1;
        }
        off += ed.len;
    }
    return 0;
}

static CLEFT_DEDUPE_NOINLINE bool compute_cluster_bytes(
    const span_vec *sv,
    const cluster_member *members,
    const uint8_t *member_ok,
    const dedupe_file *files,
    size_t g_start,
    size_t mcount,
    bool apply_mode,
    uint64_t *bytes_out
) {
    uint64_t unmapped_total = 0;
    uint64_t mapped_alloc_cap = 0;
    for (size_t k = 0; k < mcount; k++) {
        if (apply_mode && member_ok[k] == 0) {
            continue;
        }
        if (!members[k].mapped) {
            unmapped_total += apply_mode ? members[k].gained : members[k].unshared_bytes;
        } else {
            mapped_alloc_cap += files[g_start + members[k].file_idx].alloc_bytes;
        }
    }
    uint64_t mapped_total = 0;
    if (sv->count > 0) {
        span_ev *evs = malloc(sv->count * 2u * sizeof(span_ev));
        if (evs == NULL) {
            return false;
        }
        size_t ec = 0;
#if defined(__linux__)
        size_t enc_n = 0;
#endif
#if defined(__linux__)
        uint8_t *peer_ov = NULL;
        const extent_span **ord = NULL;
        size_t ord_n = 0;
        bool has_shared = false;
        for (size_t i = 0; i < sv->count; i++) {
            const extent_span *s = &sv->items[i];
            if ((s->flags & EXT_FLAG_ENCODED) == 0 && s->owner != UINT32_MAX &&
                !(apply_mode && member_ok[s->owner] == 0) && s->len > 0 && s->phys <= UINT64_MAX - s->len) {
                ord_n++;
                if ((s->flags & EXT_FLAG_SHARED) != 0) {
                    has_shared = true;
                }
            }
        }
        if (has_shared && ord_n > 1) {
            peer_ov = calloc(sv->count, sizeof(uint8_t));
            ord = malloc(ord_n * sizeof(const extent_span *));
            if (peer_ov == NULL || ord == NULL) {
                free(peer_ov);
                free(ord);
                free(evs);
                return false;
            }
            size_t oi = 0;
            for (size_t i = 0; i < sv->count; i++) {
                const extent_span *s = &sv->items[i];
                if ((s->flags & EXT_FLAG_ENCODED) == 0 && s->owner != UINT32_MAX &&
                    !(apply_mode && member_ok[s->owner] == 0) && s->len > 0 && s->phys <= UINT64_MAX - s->len) {
                    ord[oi++] = s;
                }
            }
            qsort(ord, ord_n, sizeof(const extent_span *), cmp_span_phys);
            uint64_t b1_end = 0;
            uint64_t b2_end = 0;
            uint32_t b1_own = UINT32_MAX;
            for (size_t i = 0; i < ord_n; i++) {
                const extent_span *s = ord[i];
                uint64_t lim = b1_own != s->owner ? b1_end : b2_end;
                if (lim > s->phys) {
                    peer_ov[(size_t)(s - sv->items)] = 1;
                }
                uint64_t e = s->phys + s->len;
                if (s->owner == b1_own) {
                    if (e > b1_end) {
                        b1_end = e;
                    }
                } else if (e > b1_end) {
                    b2_end = b1_end;
                    b1_end = e;
                    b1_own = s->owner;
                } else if (e > b2_end) {
                    b2_end = e;
                }
            }
            uint64_t m1_st = UINT64_MAX;
            uint64_t m2_st = UINT64_MAX;
            uint32_t m1_own = UINT32_MAX;
            for (size_t i = ord_n; i-- > 0;) {
                const extent_span *s = ord[i];
                uint64_t lim = m1_own != s->owner ? m1_st : m2_st;
                if (lim < s->phys + s->len) {
                    peer_ov[(size_t)(s - sv->items)] = 1;
                }
                if (s->owner == m1_own) {
                    if (s->phys < m1_st) {
                        m1_st = s->phys;
                    }
                } else if (s->phys < m1_st) {
                    m2_st = m1_st;
                    m1_st = s->phys;
                    m1_own = s->owner;
                } else if (s->phys < m2_st) {
                    m2_st = s->phys;
                }
            }
            free(ord);
        }
#endif
        for (size_t i = 0; i < sv->count; i++) {
            const extent_span *s = &sv->items[i];
#if defined(__linux__)
            if ((s->flags & EXT_FLAG_ENCODED) != 0) {
                enc_n++;
                continue;
            }
#endif
            if (s->len == 0 || s->phys > UINT64_MAX - s->len) {
                continue;
            }
            bool held = s->owner == UINT32_MAX || (apply_mode && member_ok[s->owner] == 0);
#if defined(__linux__)
            bool ext_sh = (s->flags & EXT_FLAG_SHARED) != 0 && (peer_ov == NULL || peer_ov[i] == 0);
#else
            bool ext_sh = false;
#endif
            int tag = held ? 2 : (ext_sh ? 3 : 1);
            evs[ec++] = (span_ev){s->phys, tag};
            evs[ec++] = (span_ev){s->phys + s->len, -tag};
        }
#if defined(__linux__)
        free(peer_ov);
#endif
        qsort(evs, ec, sizeof(span_ev), cmp_span_ev);
        int64_t af = 0;
        int64_t ah = 0;
#if defined(__linux__)
        int64_t as = 0;
#endif
        uint64_t prev_pos = 0;
        for (size_t i = 0; i < ec;) {
            uint64_t pos = evs[i].pos;
            if (i > 0 && pos > prev_pos && ah == 0 &&
#if defined(__linux__)
                (af >= 2 || (af == 1 && as == 0))
#else
                af > 0
#endif
            ) {
                mapped_total += pos - prev_pos;
            }
            while (i < ec && evs[i].pos == pos) {
                int t = evs[i++].tag;
                int d = t > 0 ? 1 : -1;
                int a = t > 0 ? t : -t;
                if (a == 2) {
                    ah += d;
                } else {
                    af += d;
#if defined(__linux__)
                    as += a == 3 ? d : 0;
#endif
                }
            }
            prev_pos = pos;
        }
        free(evs);
#if defined(__linux__)
        if (enc_n > 0) {
            const extent_span **ep = malloc(enc_n * sizeof(const extent_span *));
            if (ep == NULL) {
                return false;
            }
            size_t k = 0;
            for (size_t i = 0; i < sv->count; i++) {
                if ((sv->items[i].flags & EXT_FLAG_ENCODED) != 0) {
                    ep[k++] = &sv->items[i];
                }
            }
            qsort(ep, enc_n, sizeof(const extent_span *), cmp_enc_span);
            for (size_t i = 0; i < enc_n;) {
                uint64_t p = ep[i]->phys;
                size_t fcnt = 0;
                size_t hcnt = 0;
                size_t scnt = 0;
                uint64_t mlen = 0;
                while (i < enc_n && ep[i]->phys == p) {
                    const extent_span *s = ep[i++];
                    bool held = s->owner == UINT32_MAX || (apply_mode && member_ok[s->owner] == 0);
                    if (held) {
                        hcnt++;
                    } else {
                        fcnt++;
                        if ((s->flags & EXT_FLAG_SHARED) != 0) {
                            scnt++;
                        }
                        if (s->len > mlen) {
                            mlen = s->len;
                        }
                    }
                }
                if (hcnt == 0 && (fcnt >= 2 || (fcnt == 1 && scnt == 0))) {
                    mapped_total += mlen;
                }
            }
            free(ep);
        }
#endif
    }
    if (mapped_total > mapped_alloc_cap) {
        mapped_total = mapped_alloc_cap;
    }
    *bytes_out = unmapped_total + mapped_total;
    return true;
}

static CLEFT_DEDUPE_COLD bool pread_exact(int fd, uint8_t *buf, size_t want, uint64_t off) {
    for (size_t got = 0; got < want;) {
        ssize_t n = pread(fd, buf + got, want - got, (off_t)(off + got));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

static CLEFT_DEDUPE_NOINLINE int compare_fds_equal(int fd_a, int fd_b, uint64_t expected_size, uint8_t *buf_a, uint8_t *buf_b) {
    for (uint64_t off = 0; off < expected_size;) {
        uint64_t rem = expected_size - off;
        size_t want = rem > DEDUPE_CMP_BUFSZ ? DEDUPE_CMP_BUFSZ : (size_t)rem;
        if (!pread_exact(fd_a, buf_a, want, off) || !pread_exact(fd_b, buf_b, want, off)) {
            return -1;
        }
        if (memcmp(buf_a, buf_b, want) != 0) {
            return 0;
        }
        off += want;
    }
    struct stat st;
    return (fstat(fd_a, &st) == 0 && (uint64_t)st.st_size == expected_size &&
            fstat(fd_b, &st) == 0 && (uint64_t)st.st_size == expected_size) ? 1 : -1;
}

static CLEFT_DEDUPE_NOINLINE bool stat_matches_candidate(const struct stat *st, const dedupe_file *f) {
    const struct timespec *mt = &DEDUPE_STAT_MTIME(st);
    const struct timespec *ct = &DEDUPE_STAT_CTIME(st);
    return S_ISREG(st->st_mode) && st->st_nlink == 1 && st->st_blocks != 0 &&
           (((uint64_t)st->st_dev ^ (uint64_t)f->dev) |
            ((uint64_t)st->st_ino ^ (uint64_t)f->ino) |
            ((uint64_t)st->st_size ^ f->size) |
            (uint64_t)(mt->tv_sec ^ f->mtime.tv_sec) | (uint64_t)(mt->tv_nsec ^ f->mtime.tv_nsec) |
            (uint64_t)(ct->tv_sec ^ f->ctime.tv_sec) | (uint64_t)(ct->tv_nsec ^ f->ctime.tv_nsec)) == 0;
}

static CLEFT_DEDUPE_NOINLINE int open_verified_file(
    const dedupe_wt *wt,
    const dedupe_file *f,
    int open_flags,
    int *dirfd_out,
    const char **leaf_out,
    struct stat *st_out
) {
    int dirfd = -1;
    int fd = open_rel_nofollow(wt->root_fd, wt->index.entries[f->entry_idx].path, open_flags,
                               dirfd_out != NULL ? &dirfd : NULL, leaf_out, NULL);
    if (fd < 0) {
        return is_dirty_open_err(errno) ? -2 : -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !stat_matches_candidate(&st, f)) {
        close_fd_pair(fd, dirfd, wt->root_fd);
        return -2;
    }
    if (dirfd_out != NULL) {
        *dirfd_out = dirfd;
    }
    if (st_out != NULL) {
        *st_out = st;
    }
    return fd;
}

#if defined(__linux__)
static CLEFT_DEDUPE_COLD bool fd_is_nocow(int fd) {
    int flags = 0;
    return ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0 && (flags & FS_NOCOW_FL) != 0;
}

static CLEFT_DEDUPE_COLD int apply_dedupe_linux(
    int donor_fd,
    int target_fd,
    uint64_t size,
    uint64_t alloc_cap,
    uint64_t before_unshared,
    span_vec *sv,
    uint64_t *reclaimed_out
) {
    *reclaimed_out = 0;
    uint64_t off = 0;
    uint64_t total = 0;
    int ret = 0;
    while (off < size) {
        uint64_t rem = size - off;
        union {
            struct file_dedupe_range range;
            uint8_t raw[sizeof(struct file_dedupe_range) + sizeof(struct file_dedupe_range_info)];
        } arg;
        memset(&arg, 0, sizeof(arg));
        arg.range.src_offset = off;
        arg.range.src_length = rem > DEDUPE_CHUNK_MAX ? DEDUPE_CHUNK_MAX : rem;
        arg.range.dest_count = 1;
        arg.range.info[0].dest_fd = (int64_t)target_fd;
        arg.range.info[0].dest_offset = off;
        if (ioctl(donor_fd, FIDEDUPERANGE, &arg.range) < 0) {
            if (errno == EINTR) {
                continue;
            }
            ret = (total == 0 && (errno == EOPNOTSUPP || errno == ENOSYS || errno == EXDEV || errno == EINVAL)) ? -2 : -1;
            break;
        }
        int32_t st = arg.range.info[0].status;
        if (st != FILE_DEDUPE_RANGE_SAME) {
            if (st == FILE_DEDUPE_RANGE_DIFFERS) {
                ret = 1;
            } else if (total == 0 && (st == -EOPNOTSUPP || st == -ENOSYS || st == -EXDEV || st == -EINVAL)) {
                ret = -2;
            } else {
                ret = -1;
            }
            break;
        }
        uint64_t done = (uint64_t)arg.range.info[0].bytes_deduped;
        if (done == 0) {
            break;
        }
        total += done;
        off += done;
    }
    if (ret == 0 && total == 0) {
        ret = -1;
    }
    if (total > 0) {
        uint64_t after_unshared = 0;
        int irc = inspect_extent_diff(donor_fd, target_fd, size, alloc_cap, UINT32_MAX, sv, NULL, &after_unshared);
        if (irc == -2) {
            return -3;
        }
        if (irc >= 0) {
            *reclaimed_out = before_unshared > after_unshared ? (before_unshared - after_unshared) : 0;
        } else {
            *reclaimed_out = total < before_unshared ? total : before_unshared;
        }
    }
    return ret;
}
#elif defined(__APPLE__)
static CLEFT_DEDUPE_NOINLINE bool acl_check_or_clear(int fd, bool clear) {
    errno = 0;
    acl_t a = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (a == NULL) {
        bool none = (errno == ENOENT || errno == ENOTSUP);
        return clear ? none : !none;
    }
    bool ok;
    if (!clear) {
        acl_entry_t ent = NULL;
        ok = acl_get_entry(a, ACL_FIRST_ENTRY, &ent) == 0;
    } else {
        acl_t empty = acl_init(0);
        ok = empty != NULL && acl_set_fd_np(fd, empty, ACL_TYPE_EXTENDED) == 0;
        if (empty != NULL) {
            acl_free(empty);
        }
    }
    acl_free(a);
    return ok;
}

static CLEFT_DEDUPE_COLD int apply_dedupe_darwin(
    int donor_dirfd,
    const char *donor_name,
    int dst_dirfd,
    const char *dst_name,
    int target_fd,
    const dedupe_file *target,
    const struct stat *target_st,
    dedupe_wt *target_wt,
    uint64_t unshared_bytes,
    uint8_t *buf_a,
    uint8_t *buf_b,
    uint64_t *reclaimed_out
) {
    *reclaimed_out = 0;
    char tmp_name[64];
    snprintf(tmp_name, sizeof(tmp_name), ".cleft-dedupe-%lx-%u", (unsigned long)getpid(), (unsigned int)arc4random());
    if (clonefileat(donor_dirfd, donor_name, dst_dirfd, tmp_name, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) != 0) {
        return -1;
    }
    int rc = -1;
    int tfd = openat(dst_dirfd, tmp_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (tfd >= 0) {
        struct stat tmp_st;
        if (fstat(tfd, &tmp_st) == 0 && S_ISREG(tmp_st.st_mode)) {
            int cmp = compare_fds_equal(tfd, target_fd, target->size, buf_a, buf_b);
            if (cmp == 0) {
                rc = 1;
            } else if (cmp == 1) {
                mode_t want_mode = (mode_t)(target_st->st_mode & 07777u);
                struct timespec times[2] = {target_st->st_atimespec, target_st->st_mtimespec};
                if ((tmp_st.st_flags & (SF_IMMUTABLE | SF_APPEND)) == 0 &&
                    ((tmp_st.st_flags & DEDUPE_APFS_CLEAR_FLAGS) == 0 ||
                     fchflags(tfd, tmp_st.st_flags & ~(uint32_t)DEDUPE_APFS_CLEAR_FLAGS) == 0) &&
                    ((tmp_st.st_mode & 0200u) != 0 || fchmod(tfd, (mode_t)(want_mode | 0200u)) == 0) &&
                    (tmp_st.st_gid == target_st->st_gid || fchown(tfd, (uid_t)-1, target_st->st_gid) == 0) &&
                    acl_check_or_clear(tfd, true) &&
                    cleft_darwin_xattrs_op(tfd, NULL, -1, true, true) &&
                    fchmod(tfd, want_mode) == 0 &&
                    futimens(tfd, times) == 0) {
                    struct stat cur_st;
                    if (fstatat(dst_dirfd, dst_name, &cur_st, AT_SYMLINK_NOFOLLOW) != 0 ||
                        !stat_matches_candidate(&cur_st, target)) {
                        rc = 1;
                    } else if (renameat(dst_dirfd, tmp_name, dst_dirfd, dst_name) == 0) {
                        target_wt->index_dirty = true;
                        *reclaimed_out = unshared_bytes;
                        rc = 0;
                    }
                }
            }
        }
        close(tfd);
    }
    if (rc != 0) {
        (void)unlinkat(dst_dirfd, tmp_name, 0);
    }
    return rc;
}
#endif

static CLEFT_DEDUPE_COLD int process_group(
    dedupe_wt *wts,
    const dedupe_file *files,
    size_t g_start,
    size_t g_end,
    const cleft_dedupe_opts *opts,
    bool any_cow,
    uint8_t *buf_a,
    uint8_t *buf_b,
    cleft_dedupe_report *rep,
    bool *saw_unsupported_io
) {
    size_t n = g_end - g_start;
    bool dev_cow_ok = false;
    bool dev_unreliable = false;
    for (size_t i = 0; i < n; i++) {
        const dedupe_wt *w = &wts[files[g_start + i].wt_idx];
        dev_cow_ok = dev_cow_ok || w->cow_ok;
        dev_unreliable = dev_unreliable || !w->probe_reliable;
    }
    if (any_cow && !dev_cow_ok) {
#if defined(__linux__)
        if (!dev_unreliable) {
            rep->skipped_other += n - 1;
            return 0;
        }
#else
        (void)dev_unreliable;
        rep->skipped_other += n - 1;
        return 0;
#endif
    }
    uint8_t *state = calloc(n * 2u, sizeof(uint8_t));
    cluster_member *members = malloc(n * sizeof(cluster_member));
    if (state == NULL || members == NULL) {
        free(state);
        free(members);
        return -1;
    }
    uint8_t *member_ok = state + n;
    span_vec sv = {NULL, 0, 0};
    int ret = 0;
#if defined(__APPLE__)
    uid_t my_uid = geteuid();
#endif
    for (size_t di = 0; di < n && ret == 0; di++) {
        if ((state[di] & 1u) != 0) {
            continue;
        }
        const dedupe_file *donor = &files[g_start + di];
        const dedupe_wt *dwt = &wts[donor->wt_idx];
        int donor_dirfd = -1;
#if defined(__APPLE__)
        const char *donor_leaf = NULL;
        int donor_fd = open_verified_file(dwt, donor, O_RDONLY, &donor_dirfd, &donor_leaf, NULL);
#else
        int donor_fd = open_verified_file(dwt, donor, O_RDONLY, NULL, NULL, NULL);
#endif
        state[di] |= 1u;
        if (donor_fd < 0) {
            record_skip(rep, donor_fd == -2);
            continue;
        }
#if defined(__linux__)
        bool donor_nocow = fd_is_nocow(donor_fd);
#endif
        size_t mcount = 0;
        sv.count = 0;
        for (size_t ti = di + 1; ti < n; ti++) {
            if ((state[ti] & 1u) != 0) {
                continue;
            }
            int tfd = -1;
            const dedupe_file *tf = &files[g_start + ti];
            if (tf->ino == donor->ino) {
                goto skip_other;
            }
            dedupe_wt *twt = &wts[tf->wt_idx];
            struct stat tst;
            tfd = open_verified_file(twt, tf, O_RDONLY, NULL, NULL, &tst);
            if (tfd < 0) {
                state[ti] |= 1u;
                record_skip(rep, tfd == -2);
                continue;
            }
#if defined(__linux__)
            if (fd_is_nocow(tfd) != donor_nocow) {
                close(tfd);
                continue;
            }
#elif defined(__APPLE__)
            if (tst.st_flags != 0 || tst.st_uid != my_uid ||
                acl_check_or_clear(tfd, false) || cleft_darwin_xattrs_op(tfd, NULL, -1, false, true)) {
                goto skip_other;
            }
#endif
            size_t sv_mark = sv.count;
            bool mapped = false;
            uint64_t unshared = 0;
#if defined(__linux__)
            int sh = inspect_extent_diff(donor_fd, tfd, tf->size, tf->alloc_bytes, (uint32_t)mcount, tf->read_only ? NULL : &sv, &mapped, &unshared);
#else
            int sh = inspect_extent_diff(donor_fd, tfd, tf->size, tf->alloc_bytes, (uint32_t)mcount, &sv, &mapped, &unshared);
#endif
            if (sh == -2) {
                close(tfd);
                ret = -1;
                break;
            }
#if defined(__linux__)
            if (sh == -3) {
                close(tfd);
                rep->skipped_other++;
                break;
            }
            if (sh < 0) {
                goto skip_other;
            }
#endif
            if (sh > 0) {
                rep->skipped_already_shared++;
                goto mark_matched;
            }
            int eq = compare_fds_equal(donor_fd, tfd, tf->size, buf_a, buf_b);
            if (eq < 0) {
                sv.count = sv_mark;
                goto skip_other;
            }
            if (eq == 0) {
                sv.count = sv_mark;
                state[ti] |= 2u;
                goto close_target;
            }
#if defined(__linux__)
            if (tf->read_only) {
                if (collect_donor_held_spans(tfd, tf->size, &sv) != 0) {
                    close(tfd);
                    ret = -1;
                    break;
                }
                goto skip_other;
            }
#endif
            members[mcount] = (cluster_member){ti, unshared, 0, mapped};
            member_ok[mcount] = 0;
            mcount++;
        mark_matched:
            state[di] |= 4u;
            state[ti] |= 5u;
            goto close_target;
        skip_other:
            state[ti] |= 1u;
            rep->skipped_other++;
        close_target:
            if (tfd >= 0) {
                close(tfd);
            }
        }
        if (ret == 0 && mcount > 0) {
            uint64_t est = 0;
            if (collect_donor_held_spans(donor_fd, donor->size, &sv) != 0 ||
                !compute_cluster_bytes(&sv, members, member_ok, files, g_start, mcount, false, &est)) {
                ret = -1;
            } else {
                rep->candidate_files += mcount;
                rep->reclaimable_bytes += est;
            }
            if (ret == 0 && opts->apply) {
                bool any_applied = false;
                for (size_t k = 0; k < mcount; k++) {
                    const dedupe_file *tf = &files[g_start + members[k].file_idx];
                    dedupe_wt *twt = &wts[tf->wt_idx];
                    int dst_dirfd = -1;
#if defined(__linux__)
                    int tfd = open_verified_file(twt, tf, O_RDWR, NULL, NULL, NULL);
#else
                    const char *dst_leaf = NULL;
                    struct stat tst;
                    int tfd = open_verified_file(twt, tf, O_RDONLY, &dst_dirfd, &dst_leaf, &tst);
#endif
                    if (tfd < 0) {
                        record_skip(rep, tfd == -2);
                        continue;
                    }
                    uint64_t gained = 0;
#if defined(__linux__)
                    int arc = apply_dedupe_linux(donor_fd, tfd, tf->size, tf->alloc_bytes, members[k].unshared_bytes, &sv, &gained);
#elif defined(__APPLE__)
                    int arc = apply_dedupe_darwin(donor_dirfd, donor_leaf, dst_dirfd, dst_leaf, tfd, tf, &tst, twt, members[k].unshared_bytes, buf_a, buf_b, &gained);
#endif
                    close_fd_pair(tfd, dst_dirfd, twt->root_fd);
#if defined(__linux__)
                    if (arc == -3) {
                        ret = -1;
                        break;
                    }
                    if (arc == -2 && saw_unsupported_io != NULL) {
                        *saw_unsupported_io = true;
                    }
#else
                    (void)saw_unsupported_io;
#endif
                    members[k].gained = gained;
                    if (arc == 0) {
                        member_ok[k] = 1;
                        any_applied = true;
                        rep->deduped_files++;
                    } else {
#if defined(__linux__)
                        if (gained > 0) {
                            member_ok[k] = 1;
                            any_applied = true;
                        }
#endif
                        record_skip(rep, arc > 0);
                    }
                }
                if (ret == 0 && any_applied) {
                    uint64_t rec = 0;
                    if (!compute_cluster_bytes(&sv, members, member_ok, files, g_start, mcount, true, &rec)) {
                        ret = -1;
                    } else {
                        rep->reclaimed_bytes += rec;
                    }
                }
            }
        }
        close_fd_pair(donor_fd, donor_dirfd, dwt->root_fd);
    }
    if (ret == 0) {
        for (size_t i = 0; i < n; i++) {
            if ((state[i] & 2u) != 0 && (state[i] & 4u) == 0 && !wts[files[g_start + i].wt_idx].trust_ctime) {
                rep->skipped_dirty++;
            }
        }
    }
    free(sv.items);
    free(members);
    free(state);
    return ret;
}

#if defined(__linux__)
typedef struct {
    uint32_t blocksize;
    uint32_t rtextsize;
    uint32_t agblocks;
    uint32_t agcount;
    uint32_t logblocks;
    uint32_t sectsize;
    uint32_t inodesize;
    uint32_t imaxpct;
    uint64_t datablocks;
    uint64_t rtblocks;
    uint64_t rtextents;
    uint64_t logstart;
    uint8_t uuid[16];
    uint32_t sunit;
    uint32_t swidth;
    int32_t version;
    uint32_t flags;
    uint32_t logsectsize;
    uint32_t rtsectsize;
    uint32_t dirblocksize;
} cleft_xfs_geom_v1;

static CLEFT_DEDUPE_COLD bool probe_linux_cow_noalloc(int dir_fd, const char *fs, bool *cow_out) {
    if (strcmp(fs, "xfs") == 0) {
        cleft_xfs_geom_v1 geom;
        memset(&geom, 0, sizeof(geom));
        if (dir_fd >= 0 && ioctl(dir_fd, _IOR('X', 100, cleft_xfs_geom_v1), &geom) == 0) {
            *cow_out = (geom.flags & (1u << 20)) != 0u;
            return true;
        }
        return false;
    }
    if (strcmp(fs, "btrfs") == 0 || strcmp(fs, "bcachefs") == 0) {
        *cow_out = true;
        return true;
    }
    if (strcmp(fs, "ext4") == 0 || strcmp(fs, "tmpfs") == 0) {
        *cow_out = false;
        return true;
    }
    return false;
}

static CLEFT_DEDUPE_COLD bool fs_may_support_dedupe(const char *fs) {
    return strcmp(fs, "xfs") == 0 || strcmp(fs, "btrfs") == 0 ||
           strcmp(fs, "bcachefs") == 0 || strcmp(fs, "overlayfs") == 0;
}
#endif

CLEFT_DEDUPE_COLD int cleft_dedupe_run(
    const char *start_dir,
    const cleft_dedupe_opts *opts,
    cleft_dedupe_report *report_out,
    char *err_out,
    size_t err_sz
) {
    double t_start = cleft_now_ms();
    cleft_bump_nofile();
    memset(report_out, 0, sizeof(*report_out));
    cleft_copy_cstr(report_out->filesystem, sizeof(report_out->filesystem), "unknown");

    dedupe_run_state *rs = calloc(1, sizeof(*rs));
    if (rs == NULL) {
        if (err_out != NULL && err_sz > 0) {
            cleft_copy_cstr(err_out, err_sz, "out of memory");
        }
        return 128;
    }
    cleft_repo *repo = &rs->repo;
    char (*scratch)[CLEFT_PATH_MAX] = rs->scratch;
    cleft_buf ob;
    cleft_buf_init(&ob);

    bool has_index_override = false;
    const char *env_idx = cleft_getenv_nonempty("GIT_INDEX_FILE");
    static const char *const k_ge[3] = {"GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE"};
    bool has_ge = env_idx != NULL;
    for (int gi = 0; !has_ge && gi < 3; gi++) {
        has_ge = getenv(k_ge[gi]) != NULL;
    }
    bool repo_ok = false;
    if (!has_ge) {
        repo_ok = cleft_repo_discover(start_dir, repo) == CLEFT_OK;
    } else {
        static const char *const k_rev_argv[] = {"rev-parse", "--git-dir", "--git-common-dir", "--is-bare-repository", NULL};
        static const char *const k_top_argv[] = {"rev-parse", "--show-toplevel", NULL};
        const char *gl[3];
        if (run_git_split(start_dir, k_rev_argv, &ob, gl, 3, NULL) >= 3 &&
            resolve_path_from(start_dir, gl[0], true, repo->git_dir) &&
            resolve_path_from(start_dir, gl[1], true, repo->common_dir)) {
            repo->is_bare = strcmp(gl[2], "true") == 0;
            if (run_git_resolve_one(start_dir, k_top_argv, &ob, NULL, true, repo->top_level)) {
                repo->is_bare = false;
            }
            repo_ok = true;
        }
    }
    if (repo_ok && env_idx != NULL) {
        static const char *const k_idx_argv[] = {"rev-parse", "--git-path", "index", NULL};
        repo_ok = run_git_resolve_one(start_dir, k_idx_argv, &ob, env_idx, false, rs->index_override);
        has_index_override = repo_ok;
    }

    dedupe_wt_list wt_list = {NULL, 0, 0, scratch[2]};
    dedupe_file *files = NULL;
    size_t file_count = 0;
    size_t file_cap = 0;
    const char *fatal_msg = NULL;
    if (!repo_ok) {
        fatal_msg = "not a git repository";
        goto finish;
    }

    cleft_config_init(&rs->base_cfg);
    (void)cleft_config_load(repo->git_dir, repo->common_dir, repo->is_bare ? repo->git_dir : repo->top_level, &rs->base_cfg);

    size_t sort_start = 0;
    if (!has_index_override && !rs->base_cfg.is_bare) {
        const char *cw_argv[] = {"--git-dir", repo->common_dir, "config", "--get", "core.worktree", NULL};
        const char *cw_line = NULL;
        int cw_rc = 0;
        size_t cw_n = run_git_split(repo->common_dir, cw_argv, &ob, &cw_line, 1, &cw_rc);
        if (cw_rc != 0 && cw_rc != 1) {
            fatal_msg = "failed to query git configuration";
            goto finish;
        }
        int main_rc = 0;
        bool has_main = false;
        if (cw_n >= 1 && cw_line[0] != '\0') {
            has_main = resolve_path_from(repo->common_dir, cw_line, true, scratch[0]);
        } else {
            struct stat dg_st;
            const char *base = strrchr(repo->common_dir, '/');
            has_main = base != NULL && strcmp(base, "/.git") == 0 &&
                       lstat(repo->common_dir, &dg_st) == 0 && S_ISDIR(dg_st.st_mode) &&
                       cleft_path_dirname(repo->common_dir, scratch[0], CLEFT_PATH_MAX) == CLEFT_OK;
        }
        if (has_main) {
            main_rc = add_wt_unique(&wt_list, scratch[0], repo->common_dir, NULL);
        }
        if (main_rc < 0) {
            goto fail_oom;
        }
        sort_start = main_rc > 0 ? 1 : 0;
    }
    if (!repo->is_bare && repo->top_level[0] != '\0' &&
        add_wt_unique(&wt_list, repo->top_level, repo->git_dir, has_index_override ? rs->index_override : NULL) < 0) {
        goto fail_oom;
    }
    if (!has_index_override) {
        DIR *d = cleft_opendir_joined(repo->common_dir, "worktrees", scratch[0], CLEFT_PATH_MAX);
        if (d != NULL) {
            while (cleft_readdir_joined(d, scratch[0], scratch[1], CLEFT_PATH_MAX) != NULL) {
                if (cleft_resolve_admin_wt_root(scratch[1], 1u | 2u | 4u | 8u, rs->index_override, CLEFT_PATH_MAX) &&
                    add_wt_unique(&wt_list, rs->index_override, scratch[1], NULL) < 0) {
                    closedir(d);
                    goto fail_oom;
                }
            }
            closedir(d);
        }
        if (wt_list.count > sort_start + 1) {
            qsort(wt_list.wts + sort_start, wt_list.count - sort_start, sizeof(dedupe_wt), cmp_wt_root);
        }
    }
    dedupe_wt *wts = wt_list.wts;
    size_t wt_count = wt_list.count;

    bool any_cow = false;
#if defined(__linux__)
    bool any_linux_probe_pending = false;
#endif
    size_t rep_wt_idx = SIZE_MAX;
    for (size_t i = 0; i < wt_count; i++) {
        size_t hit = SIZE_MAX;
        for (size_t k = 0; k < i; k++) {
            if (wts[k].root_dev == wts[i].root_dev && wts[k].probe_reliable) {
                hit = k;
                break;
            }
        }
        if (hit != SIZE_MAX) {
            set_wt_probe(&wts[i], wts[hit].cow_ok, true, wts[hit].fs_type);
        } else {
            const char *cands[3] = {wts[i].root_dir, wts[i].git_dir, repo->common_dir};
            const char *probe_dir = cands[0];
            bool probe_writable = false;
            for (int ai = 0; ai < 3; ai++) {
                struct stat ast;
                if (cands[ai] != NULL && access(cands[ai], W_OK) == 0 &&
                    (ai == 0 || (stat(cands[ai], &ast) == 0 && ast.st_dev == wts[i].root_dev))) {
                    probe_dir = cands[ai];
                    probe_writable = true;
                    break;
                }
            }
            (void)cleft_cow_probe(probe_dir, probe_dir, &rs->probe);
#if defined(__linux__)
            bool cow_ok = rs->probe.supported;
            bool reliable = cow_ok || strncmp(rs->probe.detail, "FICLONE unsupported", 19) == 0;
            if (!reliable && probe_linux_cow_noalloc(wts[i].root_fd, rs->probe.fs_type, &cow_ok)) {
                reliable = true;
            }
            (void)probe_writable;
            set_wt_probe(&wts[i], cow_ok, reliable, rs->probe.fs_type);
#else
            bool reliable = rs->probe.supported || probe_writable;
            set_wt_probe(&wts[i], rs->probe.supported, reliable, rs->probe.fs_type);
#endif
            for (size_t k = 0; wts[i].probe_reliable && k < i; k++) {
                if (wts[k].root_dev == wts[i].root_dev && !wts[k].probe_reliable) {
                    set_wt_probe(&wts[k], wts[i].cow_ok, true, rs->probe.fs_type);
                }
            }
        }
        if (wts[i].cow_ok) {
            any_cow = true;
            if (rep_wt_idx == SIZE_MAX || strcmp(wts[i].root_dir, repo->top_level) == 0) {
                rep_wt_idx = i;
            }
        }
    }
#if defined(__linux__)
    for (size_t i = 0; i < wt_count; i++) {
        if (!wts[i].cow_ok && !wts[i].probe_reliable && fs_may_support_dedupe(wts[i].fs_type)) {
            any_linux_probe_pending = true;
        }
    }
#endif
    const char *fs_name;
    if (wt_count > 0) {
        fs_name = wts[rep_wt_idx != SIZE_MAX ? rep_wt_idx : 0].fs_type;
        report_out->cow_supported = (rep_wt_idx != SIZE_MAX);
    } else {
        (void)cleft_cow_probe(repo->common_dir, repo->common_dir, &rs->probe);
        fs_name = rs->probe.fs_type;
        bool cow_ok = rs->probe.supported;
#if defined(__linux__)
        if (!cow_ok && strncmp(rs->probe.detail, "FICLONE unsupported", 19) != 0) {
            int bfd = open(repo->common_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            (void)probe_linux_cow_noalloc(bfd, fs_name, &cow_ok);
            if (bfd >= 0) {
                close(bfd);
            }
        }
#endif
        report_out->cow_supported = cow_ok;
        any_cow = cow_ok;
    }
    cleft_copy_cstr(report_out->filesystem, sizeof(report_out->filesystem), fs_name);

#if defined(__linux__)
    if (opts->apply && !any_cow && !any_linux_probe_pending) {
#else
    if (opts->apply && !any_cow) {
#endif
        fatal_msg = "copy-on-write deduplication is not supported on this filesystem";
    }
#if defined(__linux__)
    int scan_fflags = (geteuid() != getuid() || getegid() != getgid()) ? AT_EACCESS : 0;
#endif
    for (size_t w = 0; fatal_msg == NULL && w < wt_count; w++) {
        dedupe_wt *wt = &wts[w];
        cleft_config_init(&rs->base_cfg);
        (void)cleft_config_load(wt->git_dir, repo->common_dir, wt->root_dir, &rs->base_cfg);
        wt->trust_ctime = rs->base_cfg.trust_ctime;
        wt->file_mode = rs->base_cfg.file_mode;
        if (cleft_index_read(wt->index_path, rs->base_cfg.hash_alg, &wt->index) != CLEFT_OK) {
            struct stat ist;
            if (lstat(wt->index_path, &ist) != 0 && errno == ENOENT) {
                continue;
            }
            fatal_msg = "failed to read git index";
            break;
        }
        wt->loaded = true;
        if (wt->index.has_split_or_sparse) {
            fatal_msg = "split or sparse index is not supported by cleft dedupe";
            break;
        }
        report_out->worktrees_scanned++;
        const char *prev_cp = NULL;
        uint32_t prev_cl = 0;
        for (size_t i = 0; i < wt->index.count; i++) {
            const cleft_index_entry *e = &wt->index.entries[i];
            if ((e->flags & CLEFT_CE_STAGEMASK) != 0) {
                if (prev_cp != NULL && e->path_len == prev_cl && memcmp(e->path, prev_cp, e->path_len) == 0) {
                    continue;
                }
                prev_cp = e->path;
                prev_cl = e->path_len;
                report_out->files_scanned++;
                goto scan_dirty;
            }
            prev_cp = NULL;
            report_out->files_scanned++;
            if ((e->mode != 0100644u && e->mode != 0100755u) ||
                (e->ext_flags & CLEFT_CE_EXT_SKIP_WORKTREE) != 0 ||
                (e->flags & CLEFT_CE_VALID) != 0 ||
                !cleft_path_is_safe(e->path, e->path_len)) {
                goto scan_other;
            }
            if ((e->ext_flags & CLEFT_CE_EXT_INTENT_TO_ADD) != 0) {
                goto scan_dirty;
            }
            struct stat st;
#if defined(__linux__)
            int scan_dirfd = -1;
            const char *scan_leaf = NULL;
            if (open_rel_nofollow(wt->root_fd, e->path, -1, &scan_dirfd, &scan_leaf, &st) != 0) {
                record_skip(report_out, is_dirty_open_err(errno));
                continue;
            }
            bool scan_ro = S_ISREG(st.st_mode) && faccessat(scan_dirfd, scan_leaf, W_OK, scan_fflags) != 0;
            close_fd_pair(-1, scan_dirfd, wt->root_fd);
#else
            if (open_rel_nofollow(wt->root_fd, e->path, -1, NULL, NULL, &st) != 0) {
                record_skip(report_out, is_dirty_open_err(errno));
                continue;
            }
#endif
            if (!S_ISREG(st.st_mode)) {
                goto scan_dirty;
            }
            if (st.st_nlink > 1 || (e->file_size == 0 && st.st_size == 0 && cleft_oid_is_empty_blob(&e->oid))) {
                goto scan_other;
            }
            if (!cleft_index_entry_is_certifiable(e, &wt->index.index_mtime)) {
                goto scan_dirty;
            }
            if (!cleft_index_entry_matches_stat_ex(e, &st, wt->trust_ctime, wt->file_mode, false)) {
                goto scan_dirty;
            }
            if (st.st_size > 0 && ((uint64_t)st.st_size >= 0x100000000ULL || e->file_size == 0x80000000u)) {
                uint64_t blob_sz = 0;
                if ((!rs->large_odb_open &&
                     !(rs->large_odb_open = cleft_odb_open(&rs->large_odb, repo->common_dir, rs->base_cfg.hash_alg) == CLEFT_OK)) ||
                    cleft_odb_blob_size(&rs->large_odb, &e->oid, &blob_sz) != CLEFT_OK ||
                    blob_sz != (uint64_t)st.st_size) {
                    goto scan_dirty;
                }
            } else if (st.st_size < 0 || e->file_size != (uint32_t)st.st_size) {
                goto scan_dirty;
            }
            if (st.st_size <= 0 || st.st_blocks == 0) {
                goto scan_other;
            }
            if (!cleft_vec_grow((void **)&files, &file_cap, file_count + 1, sizeof(dedupe_file), 256)) {
                goto fail_oom;
            }
            uint64_t fsz = (uint64_t)st.st_size;
            uint64_t blk_bytes = (uint64_t)st.st_blocks * 512ULL;
            dedupe_file *df = &files[file_count++];
            df->dev = st.st_dev;
            df->ino = st.st_ino;
            df->size = fsz;
            df->alloc_bytes = blk_bytes < fsz ? blk_bytes : fsz;
            df->oid = e->oid;
            df->wt_idx = (uint32_t)w;
            df->entry_idx = (uint32_t)i;
            df->mtime = DEDUPE_STAT_MTIME(&st);
            df->ctime = DEDUPE_STAT_CTIME(&st);
#if defined(__linux__)
            df->read_only = scan_ro;
#endif
            continue;
        scan_dirty:
            report_out->skipped_dirty++;
            continue;
        scan_other:
            report_out->skipped_other++;
        }
    }
    bool saw_unsupported = false;
    if (fatal_msg == NULL && file_count > 1) {
        qsort(files, file_count, sizeof(dedupe_file), cmp_dedupe_file);
        uint8_t *cmp_buf = malloc(DEDUPE_CMP_BUFSZ * 2u);
        if (cmp_buf == NULL) {
            goto fail_oom;
        }
        for (size_t i = 0; i < file_count;) {
            size_t j = i + 1;
            while (j < file_count &&
                   files[j].dev == files[i].dev &&
                   files[j].size == files[i].size &&
                   cleft_oid_eq(&files[j].oid, &files[i].oid)) {
                j++;
            }
            if (j - i >= 2 &&
                process_group(wts, files, i, j, opts, any_cow, cmp_buf, cmp_buf + DEDUPE_CMP_BUFSZ, report_out, &saw_unsupported) != 0) {
                free(cmp_buf);
                goto fail_oom;
            }
            i = j;
        }
        free(cmp_buf);
    }
#if defined(__linux__)
    if (fatal_msg == NULL && opts->apply && !any_cow) {
        if (report_out->deduped_files > 0) {
            report_out->cow_supported = true;
        } else if (saw_unsupported) {
            fatal_msg = "copy-on-write deduplication is not supported on this filesystem";
        }
    }
#else
    (void)saw_unsupported;
#endif

#if defined(__APPLE__)
    for (size_t i = 0; fatal_msg == NULL && opts->apply && i < wt_count; i++) {
        if (!wts[i].index_dirty) {
            continue;
        }
        const char *uargv[] = {"--git-dir", wts[i].git_dir, "--work-tree", wts[i].root_dir, "update-index", "-q", "--refresh", NULL};
        int urc = cleft_run_git_capture(wts[i].root_dir, uargv, true, &ob);
        if (urc != 0 && urc != 1) {
            fatal_msg = "failed to refresh git index after dedupe";
            break;
        }
    }
#endif

    if (0) {
    fail_oom:
        fatal_msg = "out of memory";
    }
finish:
    if (rs->large_odb_open) {
        cleft_odb_close(&rs->large_odb);
    }
    free(files);
    for (size_t i = 0; i < wt_list.count; i++) {
        free_dedupe_wt(&wt_list.wts[i]);
    }
    free(wt_list.wts);
    cleft_buf_free(&ob);
    free(rs);
    if (fatal_msg != NULL && err_out != NULL && err_sz > 0) {
        cleft_copy_cstr(err_out, err_sz, fatal_msg);
    }
    report_out->elapsed_ms = cleft_now_ms() - t_start;
    return fatal_msg != NULL ? 128 : 0;
}

static CLEFT_DEDUPE_COLD void format_bytes(uint64_t bytes, char *out, size_t out_sz) {
    static const char *const k_units[4] = {"B", "KiB", "MiB", "GiB"};
    uint64_t div = 1;
    size_t u = 0;
    while (u < 3 && bytes >= (div << 10)) {
        div <<= 10;
        u++;
    }
    if (u == 0) {
        snprintf(out, out_sz, "%llu B", (unsigned long long)bytes);
    } else {
        uint64_t tenths = (bytes * 10ULL + div / 2ULL) / div;
        snprintf(out, out_sz, "%llu.%llu %s", (unsigned long long)(tenths / 10ULL), (unsigned long long)(tenths % 10ULL), k_units[u]);
    }
}

CLEFT_DEDUPE_COLD void cleft_dedupe_emit_error(bool json_output, const char *err_msg) {
    if (json_output) {
        cleft_buf j;
        cleft_buf_init(&j);
        cleft_json_append_kv(&j, "{\"ok\":false,\"error\":", err_msg);
        (void)cleft_buf_append_str(&j, "}\n");
        cleft_flush_buf_stdout(&j);
    } else {
        fprintf(stderr, "fatal: %s\n", err_msg);
    }
}

CLEFT_DEDUPE_COLD int cleft_cmd_dedupe(const cleft_dedupe_opts *opts) {
    cleft_dedupe_report rep;
    char err_msg[256];
    err_msg[0] = '\0';
    int rc = cleft_dedupe_run(NULL, opts, &rep, err_msg, sizeof(err_msg));
    if (rc != 0) {
        cleft_dedupe_emit_error(opts->json_output, err_msg);
        return rc;
    }
    if (opts->json_output) {
        static const char *const k_tf[2] = {"false", "true"};
        cleft_buf j;
        cleft_buf_init(&j);
        (void)cleft_buf_appendf(
            &j,
            "{\"ok\":true,\"dry_run\":%s,\"worktrees_scanned\":%llu,\"files_scanned\":%llu,"
            "\"candidate_files\":%llu,\"deduped_files\":%llu,\"skipped_already_shared\":%llu,"
            "\"skipped_dirty\":%llu,\"skipped_other\":%llu,\"reclaimable_bytes\":%llu,"
            "\"reclaimed_bytes\":%llu",
            k_tf[!opts->apply],
            (unsigned long long)rep.worktrees_scanned,
            (unsigned long long)rep.files_scanned,
            (unsigned long long)rep.candidate_files,
            (unsigned long long)rep.deduped_files,
            (unsigned long long)rep.skipped_already_shared,
            (unsigned long long)rep.skipped_dirty,
            (unsigned long long)rep.skipped_other,
            (unsigned long long)rep.reclaimable_bytes,
            (unsigned long long)rep.reclaimed_bytes
        );
        cleft_json_append_kv(&j, ",\"filesystem\":", rep.filesystem);
        (void)cleft_buf_appendf(&j, ",\"cow_supported\":%s,\"elapsed_ms\":%.2f}\n", k_tf[rep.cow_supported], rep.elapsed_ms);
        cleft_flush_buf_stdout(&j);
    } else if (!opts->quiet) {
        bool ap = opts->apply;
        char sz_buf[32];
        format_bytes(ap ? rep.reclaimed_bytes : rep.reclaimable_bytes, sz_buf, sizeof(sz_buf));
        printf(
            "Scanned %llu worktrees (%llu files): %llu %s files, %s %s\n",
            (unsigned long long)rep.worktrees_scanned,
            (unsigned long long)rep.files_scanned,
            (unsigned long long)(ap ? rep.deduped_files : rep.candidate_files),
            ap ? "deduped" : "candidate",
            sz_buf,
            ap ? "reclaimed" : "reclaimable"
        );
        if (!ap && rep.candidate_files > 0) {
            printf("re-run with --apply to reclaim %s\n", sz_buf);
        }
    }
    return 0;
}
