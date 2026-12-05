#if defined(__APPLE__)
#define _DARWIN_C_SOURCE

#include "cow.h"
#include "hash.h"
#include "index.h"
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/xattr.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_COLD_FN __attribute__((cold, minsize))
#else
#define CLEFT_COLD_FN CLEFT_COLD_FN
#endif
#define APFS_CHUNK_LIMIT 65536u
#define APFS_MAX_CONCURRENT_CLONES 3u
#define APFS_BULK_BUFSZ 65536u
#define APFS_LOCK_FLAGS (UF_IMMUTABLE | UF_APPEND | SF_IMMUTABLE | SF_APPEND)

typedef struct {
    char name[NAME_MAX + 1];
    struct stat st;
    uint32_t objtype;
    uint32_t bsd_flags;
    uint32_t dir_entry_count;
    bool has_dir_entry_count;
} bulk_entry;

static CLEFT_COLD_FN bool apfs_vec_grow(void **ptr, size_t *cap, size_t need, size_t elem_sz, size_t init_cap) {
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

static struct attrlist make_bulk_attrlist(bool want_dir_ec) {
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS |
                    ATTR_CMN_NAME |
                    ATTR_CMN_DEVID |
                    ATTR_CMN_OBJTYPE |
                    ATTR_CMN_MODTIME |
                    ATTR_CMN_CHGTIME |
                    ATTR_CMN_OWNERID |
                    ATTR_CMN_GRPID |
                    ATTR_CMN_ACCESSMASK |
                    ATTR_CMN_FLAGS |
                    ATTR_CMN_FILEID;
    if (want_dir_ec) {
        al.dirattr = ATTR_DIR_ENTRYCOUNT;
    }
    al.fileattr = ATTR_FILE_DATALENGTH;
    return al;
}

static __attribute__((noinline)) bool parse_bulk_record(const uint8_t *rec, size_t rec_len, bulk_entry *out) {
    memset(out, 0, sizeof(*out));
    if (rec_len < sizeof(uint32_t) + sizeof(attribute_set_t)) {
        return false;
    }
    const uint8_t *p = rec + sizeof(uint32_t);
    const uint8_t *end = rec + rec_len;
    attribute_set_t ret;
    memcpy(&ret, p, sizeof(ret));
    p += sizeof(ret);

    if ((ret.commonattr & ATTR_CMN_NAME) != 0) {
        if (p + sizeof(attrreference_t) > end) {
            return false;
        }
        attrreference_t ref;
        memcpy(&ref, p, sizeof(ref));
        const uint8_t *np = p + ref.attr_dataoffset;
        if (np < rec || np >= end || ref.attr_length == 0) {
            return false;
        }
        size_t nlen = ref.attr_length;
        if (nlen > (size_t)(end - np)) {
            nlen = (size_t)(end - np);
        }
        size_t copy_len = strnlen((const char *)np, nlen);
        if (copy_len > NAME_MAX) {
            copy_len = NAME_MAX;
        }
        memcpy(out->name, np, copy_len);
        out->name[copy_len] = '\0';
        p += sizeof(attrreference_t);
    }
    if ((ret.commonattr & ATTR_CMN_DEVID) != 0) {
        if (p + sizeof(dev_t) > end) { return false; }
        memcpy(&out->st.st_dev, p, sizeof(dev_t));
        p += sizeof(dev_t);
    }
    if ((ret.commonattr & ATTR_CMN_OBJTYPE) != 0) {
        if (p + sizeof(uint32_t) > end) { return false; }
        memcpy(&out->objtype, p, sizeof(uint32_t));
        p += sizeof(uint32_t);
    }
    if ((ret.commonattr & ATTR_CMN_MODTIME) != 0) {
        if (p + sizeof(struct timespec) > end) { return false; }
        memcpy(&out->st.st_mtimespec, p, sizeof(struct timespec));
        p += sizeof(struct timespec);
    }
    if ((ret.commonattr & ATTR_CMN_CHGTIME) != 0) {
        if (p + sizeof(struct timespec) > end) { return false; }
        memcpy(&out->st.st_ctimespec, p, sizeof(struct timespec));
        p += sizeof(struct timespec);
    }
    if ((ret.commonattr & ATTR_CMN_OWNERID) != 0) {
        if (p + sizeof(uid_t) > end) { return false; }
        memcpy(&out->st.st_uid, p, sizeof(uid_t));
        p += sizeof(uid_t);
    }
    if ((ret.commonattr & ATTR_CMN_GRPID) != 0) {
        if (p + sizeof(gid_t) > end) { return false; }
        memcpy(&out->st.st_gid, p, sizeof(gid_t));
        p += sizeof(gid_t);
    }
    uint32_t access_mask = 0;
    if ((ret.commonattr & ATTR_CMN_ACCESSMASK) != 0) {
        if (p + sizeof(uint32_t) > end) { return false; }
        memcpy(&access_mask, p, sizeof(uint32_t));
        p += sizeof(uint32_t);
    }
    if ((ret.commonattr & ATTR_CMN_FLAGS) != 0) {
        if (p + sizeof(uint32_t) > end) { return false; }
        memcpy(&out->bsd_flags, p, sizeof(uint32_t));
        p += sizeof(uint32_t);
    }
    if ((ret.commonattr & ATTR_CMN_FILEID) != 0) {
        if (p + sizeof(uint64_t) > end) { return false; }
        memcpy(&out->st.st_ino, p, sizeof(uint64_t));
        p += sizeof(uint64_t);
    }
    if ((ret.dirattr & ATTR_DIR_ENTRYCOUNT) != 0) {
        if (p + sizeof(uint32_t) > end) { return false; }
        memcpy(&out->dir_entry_count, p, sizeof(uint32_t));
        out->has_dir_entry_count = true;
        p += sizeof(uint32_t);
    }
    if ((ret.fileattr & ATTR_FILE_DATALENGTH) != 0 && p + sizeof(off_t) <= end) {
        off_t dl = 0;
        memcpy(&dl, p, sizeof(off_t));
        out->st.st_size = dl > 0 ? dl : 0;
    }
    mode_t ft = out->objtype == VREG ? S_IFREG : (out->objtype == VDIR ? S_IFDIR : (out->objtype == VLNK ? S_IFLNK : 0));
    out->st.st_mode = (mode_t)(ft | (access_mask & 07777u));
    return true;
}

CLEFT_COLD_FN bool cleft_cow_probe_fast(const char *donor_dir, const char *dest_parent_dir, cleft_cow_probe_result *out) {
    memset(out, 0, sizeof(*out));
    struct stat st_donor;
    struct stat st_dest;
    if (stat(donor_dir, &st_donor) != 0 || stat(dest_parent_dir, &st_dest) != 0 ||
        st_donor.st_dev != st_dest.st_dev) {
        return false;
    }
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES;
    struct {
        uint32_t len;
        vol_capabilities_attr_t caps;
    } cap_buf;
    memset(&cap_buf, 0, sizeof(cap_buf));
    if (getattrlist(dest_parent_dir, &al, &cap_buf, sizeof(cap_buf), 0) != 0) {
        return false;
    }
    if ((cap_buf.caps.valid[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_CLONE) != 0 &&
        (cap_buf.caps.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_CLONE) != 0) {
        out->supported = true;
        return true;
    }
    return false;
}

CLEFT_COLD_FN int cleft_cow_probe(const char *donor_dir, const char *dest_parent_dir, cleft_cow_probe_result *out) {
    memset(out, 0, sizeof(*out));
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        out->rlimit_nofile = (long)rl.rlim_cur;
    }
    struct statfs sfs;
    if (statfs(dest_parent_dir, &sfs) == 0) {
        snprintf(out->fs_type, sizeof(out->fs_type), "%s", sfs.f_fstypename);
    } else {
        snprintf(out->fs_type, sizeof(out->fs_type), "unknown");
    }
    long cs = pathconf(dest_parent_dir, _PC_CASE_SENSITIVE);
    out->case_sensitive = cs > 0;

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
    snprintf(src_tmp, sizeof(src_tmp), "%s/.cleft-probe-src-%ld", donor_dir, pid);
    snprintf(dst_tmp, sizeof(dst_tmp), "%s/.cleft-probe-dst-%ld", dest_parent_dir, pid);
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
    int crc = clonefileat(AT_FDCWD, src_tmp, AT_FDCWD, dst_tmp, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY);
    int saved_err = errno;
    if (crc == 0) {
        out->supported = true;
        int dfd = open(dst_tmp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd >= 0) {
            struct log2phys l2p_s;
            struct log2phys l2p_d;
            memset(&l2p_s, 0, sizeof(l2p_s));
            memset(&l2p_d, 0, sizeof(l2p_d));
            if (fcntl(sfd, F_LOG2PHYS_EXT, &l2p_s) == 0 &&
                fcntl(dfd, F_LOG2PHYS_EXT, &l2p_d) == 0 &&
                l2p_s.l2p_devoffset == l2p_d.l2p_devoffset) {
                out->extent_shared_verified = true;
            }
            close(dfd);
        }
        snprintf(out->detail, sizeof(out->detail), "APFS clonefileat supported");
    } else {
        out->supported = false;
        snprintf(out->detail, sizeof(out->detail), "clonefileat unsupported: %s", strerror(saved_err));
    }
    close(sfd);
    if (crc == 0) {
        unlink(dst_tmp);
    }
    unlink(src_tmp);
    return CLEFT_OK;
}

CLEFT_COLD_FN int cleft_cow_clone_file_simple(const char *src_path, const char *dst_path, mode_t mode) {
    (void)mode;
    return clonefileat(AT_FDCWD, src_path, AT_FDCWD, dst_path, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) == 0
        ? CLEFT_OK : CLEFT_ERR_IO;
}

CLEFT_COLD_FN int cleft_cow_clone_tree_simple(const char *src_path, const char *dst_path) {
    char dst_parent[CLEFT_PATH_MAX];
    if (cleft_path_dirname(dst_path, dst_parent, sizeof(dst_parent)) == CLEFT_OK) {
        (void)cleft_mkdir_p(dst_parent, 0777);
    }
    return clonefileat(AT_FDCWD, src_path, AT_FDCWD, dst_path, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) == 0
        ? CLEFT_OK : CLEFT_ERR_IO;
}

typedef struct apfs_dir apfs_dir;
struct apfs_dir {
    const char *rel_path;
    size_t rel_len;
    const char *name;
    size_t name_len;
    apfs_dir *parent;
    apfs_dir **children;
    size_t child_count;
    size_t child_cap;
    size_t *file_indices;
    size_t file_count;
    size_t file_cap;
    uint32_t subtree_nodes;
    uint32_t transitive_entries;
    uint32_t transitive_changed;
    uint32_t local_changed;
    uint32_t non_ascii_direct;
    size_t verified_child_dirs;
    size_t pending_scan_tasks;
    int64_t donor_entry_count;
    bool local_clean;
    bool missing_in_donor;
    bool donor_clean;
    bool pure_cloneable;
    bool hybrid_cloneable;
    bool cloned_as_subtree;
    bool subtree_has_unlinks;
    bool dir_created;
    bool needs_mkdir;
    char **extra_to_unlink;
    size_t unlink_count;
    size_t unlink_cap;
    char **extra_dirs_to_rm;
    size_t rmdir_count;
    size_t rmdir_cap;
};

#define APFS_SCAN_SPLIT_THRESH 256u

static apfs_dir *apfs_find_or_add_dir(apfs_dir *root, const char *rel_path, size_t rel_len, cleft_arena *arena) {
    if (rel_len == 0) {
        return root;
    }
    apfs_dir *cur = root;
    size_t pos = 0;
    while (pos < rel_len) {
        size_t start = pos;
        while (pos < rel_len && rel_path[pos] != '/') {
            pos++;
        }
        size_t slen = pos - start;
        apfs_dir *found = NULL;
        if (cur->child_count > 0) {
            apfs_dir *last = cur->children[cur->child_count - 1];
            if (last->name_len == slen && memcmp(last->name, rel_path + start, slen) == 0) {
                found = last;
            }
        }
        if (found == NULL) {
            for (size_t i = 0; i < cur->child_count; i++) {
                apfs_dir *ch = cur->children[i];
                if (ch->name_len == slen && memcmp(ch->name, rel_path + start, slen) == 0) {
                    found = ch;
                    break;
                }
            }
        }
        if (found == NULL) {
            found = cleft_arena_alloc(arena, sizeof(apfs_dir), 8);
            if (found == NULL) {
                return NULL;
            }
            memset(found, 0, sizeof(*found));
            found->rel_path = cleft_arena_strndup(arena, rel_path, pos);
            if (found->rel_path == NULL) {
                return NULL;
            }
            found->rel_len = pos;
            found->name = found->rel_path + start;
            found->name_len = slen;
            found->parent = cur;
            if (!apfs_vec_grow((void **)&cur->children, &cur->child_cap, cur->child_count + 1, sizeof(apfs_dir *), 8)) {
                return NULL;
            }
            cur->children[cur->child_count++] = found;
        }
        cur = found;
        if (pos < rel_len) {
            pos++;
        }
    }
    return cur;
}

static int apfs_dir_add_file(apfs_dir *d, size_t entry_idx) {
    if (!apfs_vec_grow((void **)&d->file_indices, &d->file_cap, d->file_count + 1, sizeof(size_t), 16)) {
        return CLEFT_ERR_NOMEM;
    }
    d->file_indices[d->file_count++] = entry_idx;
    return CLEFT_OK;
}

static CLEFT_COLD_FN void apfs_dir_free_arrays(apfs_dir *d) {
    for (size_t i = 0; i < d->child_count; i++) {
        apfs_dir_free_arrays(d->children[i]);
    }
    free(d->children);
    free(d->file_indices);
    free(d->extra_to_unlink);
    free(d->extra_dirs_to_rm);
}

static int apfs_dir_ptr_name_cmp(const void *va, const void *vb) {
    const apfs_dir *a = *(const apfs_dir *const *)va;
    const apfs_dir *b = *(const apfs_dir *const *)vb;
    return strcmp(a->name, b->name);
}

static bool bytes_have_non_ascii(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (((unsigned char)s[i]) >= 0x80u) {
            return true;
        }
    }
    return false;
}

static CLEFT_COLD_FN bool name_eq_ascii_ci(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) {
        return false;
    }
    for (size_t i = 0; i < alen; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

static CLEFT_COLD_FN bool dir_has_ascii_ci_conflict(const cleft_plan *plan, const apfs_dir *d, const char *name, size_t len, const apfs_dir *skip_dir, size_t skip_file_pos) {
    for (size_t i = 0; i < d->child_count; i++) {
        if (d->children[i] == skip_dir) {
            continue;
        }
        if (name_eq_ascii_ci(d->children[i]->name, d->children[i]->name_len, name, len)) {
            return true;
        }
    }
    for (size_t i = 0; i < d->file_count; i++) {
        if (i == skip_file_pos) {
            continue;
        }
        const cleft_target_entry *te = &plan->entries[d->file_indices[i]];
        const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
        size_t blen = te->dir_len > 0 ? te->path_len - te->dir_len - 1 : te->path_len;
        if (name_eq_ascii_ci(base, blen, name, len)) {
            return true;
        }
    }
    return false;
}

typedef struct {
    int dst_root_fd;
    int probe_fd;
    char probe_name[64];
    bool probe_failed;
} darwin_collision_probe;

static CLEFT_COLD_FN const char *apfs_dir_slot_name(const cleft_plan *plan, const apfs_dir *d, size_t k) {
    if (k < d->child_count) {
        return d->children[k]->name;
    }
    const cleft_target_entry *te = &plan->entries[d->file_indices[k - d->child_count]];
    return te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
}

static CLEFT_COLD_FN int ensure_collision_probe_fd(darwin_collision_probe *pr) {
    if (pr->probe_fd >= 0) {
        return pr->probe_fd;
    }
    if (pr->probe_failed || pr->dst_root_fd < 0) {
        return -1;
    }
    int n = snprintf(pr->probe_name, sizeof(pr->probe_name), ".cleft-probe-%ld", (long)getpid());
    if (n <= 0 || (size_t)n >= sizeof(pr->probe_name) ||
        mkdirat(pr->dst_root_fd, pr->probe_name, 0700) != 0) {
        pr->probe_failed = true;
        return -1;
    }
    pr->probe_fd = openat(pr->dst_root_fd, pr->probe_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (pr->probe_fd < 0) {
        (void)unlinkat(pr->dst_root_fd, pr->probe_name, AT_REMOVEDIR);
        pr->probe_failed = true;
    }
    return pr->probe_fd;
}

static CLEFT_COLD_FN void resolve_non_ascii_collisions_rec(cleft_plan *plan, const apfs_dir *d, bool ancestor_safe, darwin_collision_probe *pr) {
    size_t total = d->child_count + d->file_count;
    if (d->non_ascii_direct > 0 && total >= 2) {
        int pfd = ensure_collision_probe_fd(pr);
        ino_t *inos = pfd >= 0 ? calloc(total, sizeof(ino_t)) : NULL;
        bool *created = pfd >= 0 ? calloc(total, sizeof(bool)) : NULL;
        bool *collided = pfd >= 0 ? calloc(total, sizeof(bool)) : NULL;
        bool probe_ok = pfd >= 0 && inos != NULL && created != NULL && collided != NULL;
        if (probe_ok) {
            for (size_t k = 0; k < total; k++) {
                const char *nm = apfs_dir_slot_name(plan, d, k);
                int fd = openat(pfd, nm, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
                if (fd >= 0) {
                    struct stat st;
                    if (fstat(fd, &st) == 0) {
                        inos[k] = st.st_ino;
                    } else {
                        probe_ok = false;
                    }
                    close(fd);
                    created[k] = true;
                } else if (errno == EEXIST) {
                    collided[k] = true;
                    struct stat st;
                    if (fstatat(pfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                        for (size_t j = 0; j < k; j++) {
                            if (created[j] && inos[j] == st.st_ino) {
                                collided[j] = true;
                                break;
                            }
                        }
                    } else {
                        probe_ok = false;
                    }
                } else {
                    probe_ok = false;
                }
                if (!probe_ok) {
                    break;
                }
            }
            for (size_t k = 0; k < total; k++) {
                if (created[k]) {
                    (void)unlinkat(pfd, apfs_dir_slot_name(plan, d, k), 0);
                }
            }
        }
        if (probe_ok) {
            for (size_t i = 0; i < d->file_count; i++) {
                cleft_target_entry *te = &plan->entries[d->file_indices[i]];
                if (collided[d->child_count + i]) {
                    te->case_collision = true;
                } else if (ancestor_safe) {
                    te->case_collision = false;
                }
            }
            for (size_t i = 0; i < d->child_count; i++) {
                resolve_non_ascii_collisions_rec(plan, d->children[i], ancestor_safe && !collided[i], pr);
            }
        } else {
            for (size_t i = 0; i < d->child_count; i++) {
                resolve_non_ascii_collisions_rec(plan, d->children[i], false, pr);
            }
        }
        free(inos);
        free(created);
        free(collided);
        return;
    }

    if (d->non_ascii_direct > 0) {
        if (ancestor_safe) {
            for (size_t i = 0; i < d->file_count; i++) {
                plan->entries[d->file_indices[i]].case_collision = false;
            }
        }
        for (size_t i = 0; i < d->child_count; i++) {
            resolve_non_ascii_collisions_rec(plan, d->children[i], ancestor_safe, pr);
        }
        return;
    }

    if (ancestor_safe) {
        for (size_t i = 0; i < d->file_count; i++) {
            cleft_target_entry *te = &plan->entries[d->file_indices[i]];
            if (!te->case_collision) {
                continue;
            }
            const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
            size_t blen = te->dir_len > 0 ? te->path_len - te->dir_len - 1 : te->path_len;
            if (!dir_has_ascii_ci_conflict(plan, d, base, blen, NULL, i)) {
                te->case_collision = false;
            }
        }
    }
    for (size_t i = 0; i < d->child_count; i++) {
        apfs_dir *ch = d->children[i];
        bool ch_safe = ancestor_safe && !dir_has_ascii_ci_conflict(plan, d, ch->name, ch->name_len, ch, SIZE_MAX);
        resolve_non_ascii_collisions_rec(plan, ch, ch_safe, pr);
    }
}

static CLEFT_COLD_FN void resolve_darwin_non_ascii_collisions(cleft_plan *plan, const apfs_dir *root, int dst_root_fd) {
    if (!plan->has_case_collisions) {
        return;
    }
    darwin_collision_probe pr;
    memset(&pr, 0, sizeof(pr));
    pr.dst_root_fd = dst_root_fd;
    pr.probe_fd = -1;
    resolve_non_ascii_collisions_rec(plan, root, true, &pr);
    if (pr.probe_fd >= 0) {
        close(pr.probe_fd);
        (void)unlinkat(dst_root_fd, pr.probe_name, AT_REMOVEDIR);
    }
    bool any = false;
    for (size_t i = 0; i < plan->count; i++) {
        if (plan->entries[i].case_collision) {
            any = true;
            break;
        }
    }
    plan->has_case_collisions = any;
}

static CLEFT_COLD_FN uint32_t apfs_prepare_tree(const cleft_plan *plan, apfs_dir *d) {
    if (d->child_count > 1) {
        qsort(d->children, d->child_count, sizeof(apfs_dir *), apfs_dir_ptr_name_cmp);
    }
    uint32_t na = 0;
    for (size_t i = 0; i < d->file_count; i++) {
        const cleft_target_entry *te = &plan->entries[d->file_indices[i]];
        const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
        size_t blen = te->dir_len > 0 ? te->path_len - te->dir_len - 1 : te->path_len;
        if (bytes_have_non_ascii(base, blen)) {
            na++;
        }
    }
    uint32_t total = (uint32_t)d->file_count;
    for (size_t i = 0; i < d->child_count; i++) {
        if (bytes_have_non_ascii(d->children[i]->name, d->children[i]->name_len)) {
            na++;
        }
        total += apfs_prepare_tree(plan, d->children[i]) + 1u;
    }
    d->non_ascii_direct = na;
    d->subtree_nodes = total;
    d->transitive_entries = total;
    return total;
}

static apfs_dir *find_dir_child(const apfs_dir *d, const char *name) {
    size_t lo = 0;
    size_t hi = d->child_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        apfs_dir *ch = d->children[mid];
        int cmp = strcmp(ch->name, name);
        if (cmp == 0) {
            return ch;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static CLEFT_COLD_FN int apfs_strlist_push(char ***arr, size_t *count, size_t *cap, const char *name, cleft_arena *arena) {
    if (!apfs_vec_grow((void **)arr, cap, *count + 1, sizeof(char *), 4)) {
        return CLEFT_ERR_NOMEM;
    }
    char *copy = arena != NULL ? cleft_arena_strdup(arena, name) : strdup(name);
    if (copy == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    (*arr)[(*count)++] = copy;
    return CLEFT_OK;
}

static const cleft_index_entry *find_donor_by_path(const cleft_index *idx, const char *path, size_t plen) {
    size_t lo = 0;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const cleft_index_entry *e = &idx->entries[mid];
        int cmp = cleft_plan_sort_cmp_paths(e->path, e->path_len, path, plen);
        if (cmp == 0) {
            return e;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}


static size_t count_donor_prefix(const cleft_index *idx, const char *prefix, size_t plen) {
    size_t lo = 0;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const cleft_index_entry *e = &idx->entries[mid];
        int cmp = cleft_plan_sort_cmp_paths(e->path, e->path_len, prefix, plen);
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    size_t count = 0;
    while (lo + count < idx->count) {
        const cleft_index_entry *e = &idx->entries[lo + count];
        if (e->path_len < plen || memcmp(e->path, prefix, plen) != 0) {
            break;
        }
        count++;
        if (count > 128) {
            break;
        }
    }
    return count;
}

static CLEFT_COLD_FN bool verify_donor_extra_dir_tracked(
    const cleft_index *didx,
    int parent_fd,
    const char *name,
    const char *rel_prefix,
    int depth,
    uint32_t *entry_count_io,
    uint8_t *bulk_buf
) {
    if (depth > 16 || *entry_count_io > 128u) {
        return false;
    }
    int dirfd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dirfd < 0) {
        return false;
    }
    char **subdirs = NULL;
    size_t subdir_count = 0;
    size_t subdir_cap = 0;
    struct attrlist al = make_bulk_attrlist(false);
    bool ok = true;

    for (;;) {
        int n = getattrlistbulk(dirfd, &al, bulk_buf, APFS_BULK_BUFSZ, FSOPT_NOFOLLOW);
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0) {
            break;
        }
        size_t off = 0;
        for (int r = 0; r < n; r++) {
            uint32_t rec_len = 0;
            memcpy(&rec_len, bulk_buf + off, sizeof(rec_len));
            bulk_entry be;
            if (!parse_bulk_record(bulk_buf + off, rec_len, &be)) {
                ok = false;
                break;
            }
            off += rec_len;
            if ((be.bsd_flags & APFS_LOCK_FLAGS) != 0) {
                ok = false;
                break;
            }
            (*entry_count_io)++;
            if (*entry_count_io > 128u) {
                ok = false;
                break;
            }
            if (be.objtype == VDIR) {
                if (apfs_strlist_push(&subdirs, &subdir_count, &subdir_cap, be.name, NULL) != CLEFT_OK) {
                    ok = false;
                    break;
                }
            } else if (be.objtype == VREG || be.objtype == VLNK) {
                char full_rel[CLEFT_PATH_MAX];
                int fn = snprintf(full_rel, sizeof(full_rel), "%s/%s", rel_prefix, be.name);
                if (fn <= 0 || (size_t)fn >= sizeof(full_rel) ||
                    find_donor_by_path(didx, full_rel, (size_t)fn) == NULL) {
                    ok = false;
                    break;
                }
            } else {
                ok = false;
                break;
            }
        }
        if (!ok) {
            break;
        }
    }

    for (size_t i = 0; i < subdir_count; i++) {
        if (ok) {
            char child_rel[CLEFT_PATH_MAX];
            int cn = snprintf(child_rel, sizeof(child_rel), "%s/%s", rel_prefix, subdirs[i]);
            if (cn <= 0 || (size_t)cn >= sizeof(child_rel) ||
                !verify_donor_extra_dir_tracked(didx, dirfd, subdirs[i], child_rel, depth + 1, entry_count_io, bulk_buf)) {
                ok = false;
            }
        }
        free(subdirs[i]);
    }
    free(subdirs);
    close(dirfd);
    return ok;
}

static cleft_target_entry *find_dir_file_entry(cleft_plan *plan, const apfs_dir *d, const char *name) {
    size_t lo = 0;
    size_t hi = d->file_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        cleft_target_entry *te = &plan->entries[d->file_indices[mid]];
        const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
        int cmp = strcmp(base, name);
        if (cmp == 0) {
            return te;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}




static int open_apfs_dirfd(int root_fd, int parent_fd, int depth, int max_depth, const apfs_dir *d) {
    int dirfd = -1;
    if (parent_fd >= 0 && depth < max_depth) {
        dirfd = openat(parent_fd, d->name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dirfd >= 0 || errno != EMFILE) {
            return dirfd;
        }
    }
    return openat(root_fd, d->rel_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static CLEFT_COLD_FN int compute_fd_max_depth(int nw) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return 8;
    }
    if (rl.rlim_cur >= 2048) {
        return 32;
    }
    long avail = (long)rl.rlim_cur - 64;
    if (avail <= 0 || nw <= 0) {
        return 2;
    }
    long per = avail / nw;
    if (per < 2) {
        return 2;
    }
    return per > 32 ? 32 : (int)per;
}

static bool join_name_pair(char *out, size_t out_sz, const char *a, size_t alen, const char *b, size_t blen) {
    if (alen + 1 + blen + 1 > out_sz) {
        return false;
    }
    memcpy(out, a, alen);
    out[alen] = '/';
    memcpy(out + alen + 1, b, blen);
    out[alen + 1 + blen] = '\0';
    return true;
}

static bool try_scan_leaf_dir_fstatat(
    const cleft_config *cfg,
    const cleft_donor_wt *primary_donor,
    int parent_fd,
    cleft_plan *plan,
    apfs_dir *d,
    int64_t expected_ec,
    bool dest_has_acl
) {
    if (parent_fd < 0 || dest_has_acl || !primary_donor->loaded ||
        d->child_count != 0 || d->file_count == 0 || d->file_count > 3 ||
        expected_ec != (int64_t)d->file_count || d->non_ascii_direct != 0) {
        return false;
    }
    struct attrlist al = make_bulk_attrlist(false);
    for (size_t i = 0; i < d->file_count; i++) {
        const cleft_target_entry *te = &plan->entries[d->file_indices[i]];
        if (te->case_collision || te->donor_entry == NULL) {
            return false;
        }
        if (te->action != CLEFT_ACT_CLONE_PATH && !(te->action == CLEFT_ACT_SYMLINK && cfg->symlinks)) {
            return false;
        }
        const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
        size_t blen = te->dir_len > 0 ? te->path_len - te->dir_len - 1 : te->path_len;
        char sub[NAME_MAX * 2 + 2];
        if (!join_name_pair(sub, sizeof(sub), d->name, d->name_len, base, blen)) {
            return false;
        }
        uint8_t abuf[1024];
        if (getattrlistat(parent_fd, sub, &al, abuf, sizeof(abuf), FSOPT_NOFOLLOW) != 0) {
            return false;
        }
        uint32_t rlen = 0;
        memcpy(&rlen, abuf, sizeof(rlen));
        bulk_entry be;
        if (rlen > sizeof(abuf) || !parse_bulk_record(abuf, rlen, &be)) {
            return false;
        }
        if (strcmp(be.name, base) != 0 || (be.bsd_flags & APFS_LOCK_FLAGS) != 0) {
            return false;
        }
        if (!cleft_index_entry_matches_stat(te->donor_entry, &be.st, cfg->trust_ctime, cfg->file_mode)) {
            return false;
        }
    }
    d->local_clean = true;
    d->local_changed = 0;
    return true;
}

static void scan_donor_dir_fd(
    const cleft_config *cfg,
    const cleft_donor_wt *primary_donor,
    int dirfd,
    cleft_plan *plan,
    apfs_dir *d,
    cleft_arena *arena,
    uint8_t *bulk_buf,
    bool dest_has_acl,
    int64_t expected_ec,
    bool record_child_ec
) {
    if (d->rel_len == 0 || dest_has_acl || !primary_donor->loaded) {
        d->local_clean = false;
        return;
    }
    struct stat dir_st;
    if (fstat(dirfd, &dir_st) != 0 || (dir_st.st_flags & (SF_IMMUTABLE | SF_APPEND)) != 0) {
        d->local_clean = false;
        return;
    }

    size_t matched_clone_files = 0;
    uint32_t local_changed = 0;
    for (size_t i = 0; i < d->file_count; i++) {
        const cleft_target_entry *te = &plan->entries[d->file_indices[i]];
        if (te->case_collision || te->action == CLEFT_ACT_SKIP_SPARSE ||
            te->action == CLEFT_ACT_ATTR_CHECKOUT || te->action == CLEFT_ACT_GITLINK) {
            d->local_clean = false;
            return;
        }
        if (te->action == CLEFT_ACT_SYMLINK) {
            if (!cfg->symlinks) {
                d->local_clean = false;
                return;
            }
            if (te->donor_entry != NULL) {
                matched_clone_files++;
            } else {
                local_changed++;
            }
        } else if (te->action == CLEFT_ACT_CLONE_PATH) {
            matched_clone_files++;
        } else {
            local_changed++;
        }
    }

    if (record_child_ec) {
        for (size_t i = 0; i < d->child_count; i++) {
            d->children[i]->donor_entry_count = -1;
        }
    }

    struct attrlist al = make_bulk_attrlist(record_child_ec && d->child_count > 0);
    size_t verified_target_files = 0;
    size_t verified_child_dirs = 0;
    int64_t seen_entries = 0;
    bool ok = true;

    for (;;) {
        int n = getattrlistbulk(dirfd, &al, bulk_buf, APFS_BULK_BUFSZ, FSOPT_NOFOLLOW);
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0) {
            break;
        }
        seen_entries += n;
        size_t off = 0;
        for (int r = 0; r < n; r++) {
            uint32_t rec_len = 0;
            memcpy(&rec_len, bulk_buf + off, sizeof(rec_len));
            bulk_entry be;
            if (!parse_bulk_record(bulk_buf + off, rec_len, &be)) {
                ok = false;
                break;
            }
            off += rec_len;
            if ((be.bsd_flags & APFS_LOCK_FLAGS) != 0) {
                ok = false;
                break;
            }
            if (be.objtype == VDIR) {
                apfs_dir *ch = find_dir_child(d, be.name);
                if (ch != NULL) {
                    verified_child_dirs++;
                    if (record_child_ec && be.has_dir_entry_count) {
                        ch->donor_entry_count = (int64_t)be.dir_entry_count;
                    }
                } else {
                    char pref[CLEFT_PATH_MAX];
                    int pn = snprintf(pref, sizeof(pref), "%s/%s/", d->rel_path, be.name);
                    if (pn <= 0 || (size_t)pn >= sizeof(pref)) {
                        ok = false;
                        break;
                    }
                    size_t tracked = count_donor_prefix(&primary_donor->index, pref, (size_t)pn);
                    if (tracked == 0 || tracked > 128) {
                        ok = false;
                        break;
                    }
                    if (apfs_strlist_push(&d->extra_dirs_to_rm, &d->rmdir_count, &d->rmdir_cap, be.name, arena) != CLEFT_OK) {
                        ok = false;
                        break;
                    }
                }
            } else if (be.objtype == VREG || (be.objtype == VLNK && cfg->symlinks)) {
                const cleft_target_entry *found_te = find_dir_file_entry(plan, d, be.name);
                bool want_match = found_te != NULL && found_te->donor_entry != NULL &&
                    ((be.objtype == VREG && found_te->action == CLEFT_ACT_CLONE_PATH) ||
                     (be.objtype == VLNK && found_te->action == CLEFT_ACT_SYMLINK));
                if (want_match) {
                    if (!cleft_index_entry_matches_stat(found_te->donor_entry, &be.st, cfg->trust_ctime, cfg->file_mode)) {
                        ok = false;
                        break;
                    }
                    verified_target_files++;
                } else {
                    char full_rel[CLEFT_PATH_MAX];
                    int fn = snprintf(full_rel, sizeof(full_rel), "%s/%s", d->rel_path, be.name);
                    if (fn <= 0 || (size_t)fn >= sizeof(full_rel)) {
                        ok = false;
                        break;
                    }
                    const cleft_index_entry *de = find_donor_by_path(&primary_donor->index, full_rel, (size_t)fn);
                    if (de == NULL) {
                        ok = false;
                        break;
                    }
                    if (apfs_strlist_push(&d->extra_to_unlink, &d->unlink_count, &d->unlink_cap, be.name, arena) != CLEFT_OK) {
                        ok = false;
                        break;
                    }
                    local_changed++;
                }
            } else {
                ok = false;
                break;
            }
        }
        if (!ok) {
            break;
        }
        if (expected_ec >= 0 && seen_entries >= expected_ec) {
            break;
        }
    }

    if (ok && d->rmdir_count > 0) {
        for (size_t i = 0; i < d->rmdir_count; i++) {
            char child_rel[CLEFT_PATH_MAX];
            int cn = snprintf(child_rel, sizeof(child_rel), "%s/%s", d->rel_path, d->extra_dirs_to_rm[i]);
            uint32_t ec = 1u;
            if (cn <= 0 || (size_t)cn >= sizeof(child_rel) ||
                !verify_donor_extra_dir_tracked(&primary_donor->index, dirfd, d->extra_dirs_to_rm[i], child_rel, 0, &ec, bulk_buf)) {
                ok = false;
                break;
            }
            local_changed += ec;
        }
    }

    if (!ok || verified_target_files != matched_clone_files || verified_child_dirs > d->child_count) {
        d->local_clean = false;
        return;
    }

    d->verified_child_dirs = verified_child_dirs;
    d->local_clean = true;
    d->local_changed = local_changed;
}

static void scan_donor_dir_rec(
    const cleft_config *cfg,
    const cleft_donor_wt *primary_donor,
    int donor_root_fd,
    int parent_fd,
    int depth,
    int max_depth,
    cleft_plan *plan,
    apfs_dir *d,
    cleft_arena *arena,
    uint8_t *bulk_buf,
    bool dest_has_acl,
    int64_t expected_ec
) {
    if (try_scan_leaf_dir_fstatat(cfg, primary_donor, parent_fd, plan, d, expected_ec, dest_has_acl)) {
        return;
    }
    int dirfd = open_apfs_dirfd(donor_root_fd, parent_fd, depth, max_depth, d);
    if (dirfd < 0) {
        if (errno == ENOENT) {
            d->missing_in_donor = true;
        }
        d->local_clean = false;
        return;
    }
    scan_donor_dir_fd(cfg, primary_donor, dirfd, plan, d, arena, bulk_buf, dest_has_acl, expected_ec, true);
    int child_pfd = (d->child_count > 0 && depth + 1 < max_depth) ? dirfd : -1;
    if (child_pfd < 0) {
        close(dirfd);
    }
    for (size_t i = 0; i < d->child_count; i++) {
        apfs_dir *ch = d->children[i];
        scan_donor_dir_rec(cfg, primary_donor, donor_root_fd, child_pfd, child_pfd >= 0 ? depth + 1 : 0, max_depth, plan, ch, arena, bulk_buf, dest_has_acl, ch->donor_entry_count);
    }
    if (child_pfd >= 0) {
        close(dirfd);
    }
}

typedef struct {
    apfs_dir *dir;
    apfs_dir *top;
    uint32_t weight;
    bool recurse;
} darwin_dir_task;

typedef struct {
    darwin_dir_task *items;
    size_t count;
    size_t cap;
} darwin_dir_task_vec;

static int dir_task_push(darwin_dir_task_vec *v, apfs_dir *d, apfs_dir *top, uint32_t weight, bool recurse) {
    if (!apfs_vec_grow((void **)&v->items, &v->cap, v->count + 1, sizeof(darwin_dir_task), 128)) {
        return CLEFT_ERR_NOMEM;
    }
    v->items[v->count].dir = d;
    v->items[v->count].top = top;
    v->items[v->count].weight = weight;
    v->items[v->count].recurse = recurse;
    v->count++;
    return CLEFT_OK;
}

static int dir_task_weight_desc_cmp(const void *va, const void *vb) {
    const darwin_dir_task *a = (const darwin_dir_task *)va;
    const darwin_dir_task *b = (const darwin_dir_task *)vb;
    if (a->weight > b->weight) {
        return -1;
    }
    if (a->weight < b->weight) {
        return 1;
    }
    return 0;
}

static int apfs_dir_trans_desc_cmp(const void *va, const void *vb) {
    const apfs_dir *a = *(const apfs_dir *const *)va;
    const apfs_dir *b = *(const apfs_dir *const *)vb;
    if (a->transitive_entries > b->transitive_entries) {
        return -1;
    }
    if (a->transitive_entries < b->transitive_entries) {
        return 1;
    }
    return 0;
}

static int collect_split_dir_tasks(apfs_dir *d, apfs_dir *top, darwin_dir_task_vec *out) {
    if (top == NULL && !d->cloned_as_subtree) {
        return CLEFT_OK;
    }
    if (d->subtree_nodes > APFS_SCAN_SPLIT_THRESH && d->child_count > 0) {
        int rc = dir_task_push(out, d, top, (uint32_t)(d->file_count + d->child_count), false);
        if (rc != CLEFT_OK) {
            return rc;
        }
        for (size_t i = 0; i < d->child_count; i++) {
            rc = collect_split_dir_tasks(d->children[i], top, out);
            if (rc != CLEFT_OK) {
                return rc;
            }
        }
        return CLEFT_OK;
    }
    return dir_task_push(out, d, top, d->subtree_nodes, true);
}

static void rollup_apfs_dir_purity(apfs_dir *d) {
    uint32_t trans_changed = d->local_changed;
    bool all_children_clean = true;
    bool all_children_pure = true;
    bool has_unlinks = d->unlink_count > 0 || d->rmdir_count > 0;
    size_t missing_children = 0;

    for (size_t i = 0; i < d->child_count; i++) {
        apfs_dir *ch = d->children[i];
        rollup_apfs_dir_purity(ch);
        if (ch->donor_clean) {
            trans_changed += ch->transitive_changed;
            if (!ch->pure_cloneable) {
                all_children_pure = false;
            }
            if (ch->subtree_has_unlinks) {
                has_unlinks = true;
            }
        } else if (ch->missing_in_donor) {
            missing_children++;
            trans_changed += ch->subtree_nodes + 1u;
            all_children_pure = false;
        } else {
            all_children_clean = false;
            all_children_pure = false;
        }
    }

    d->subtree_has_unlinks = has_unlinks;
    if (d->rel_len == 0 || !d->local_clean || !all_children_clean ||
        d->verified_child_dirs + missing_children != d->child_count) {
        d->donor_clean = false;
        d->pure_cloneable = false;
        d->hybrid_cloneable = false;
        return;
    }

    d->donor_clean = true;
    d->transitive_changed = trans_changed;
    if (all_children_pure && trans_changed == 0 && d->unlink_count == 0 && d->rmdir_count == 0) {
        d->pure_cloneable = true;
    }
    if (d->transitive_entries >= 16 && d->transitive_entries <= APFS_CHUNK_LIMIT &&
        trans_changed * 100u <= d->transitive_entries * 15u) {
        d->hybrid_cloneable = true;
    }
}

static bool hash_fd_as_blob_buf(
    cleft_hash_alg alg,
    int fd,
    uint64_t size,
    uint8_t *io_buf,
    cleft_oid *out
) {
    if (size < APFS_BULK_BUFSZ) {
        ssize_t r;
        do {
            r = read(fd, io_buf, APFS_BULK_BUFSZ);
        } while (r < 0 && errno == EINTR);
        if (r == (ssize_t)size) {
            return cleft_hash_git_object(alg, "blob", io_buf, (size_t)r, true, out) == CLEFT_OK;
        }
        if (r < 0 || (uint64_t)r > size || lseek(fd, 0, SEEK_SET) != 0) {
            return false;
        }
    }
    return cleft_hash_file_as_blob(alg, fd, size, true, out) == CLEFT_OK;
}

static bool adjust_cloned_mode(
    int fd_base,
    const char *rel,
    cleft_target_entry *te,
    bool is_reg,
    mode_t proc_umask
) {
    unsigned base_mode = is_reg ? (te->mode == 0100755u ? 0777u : 0666u) : 0777u;
    mode_t want = (mode_t)(base_mode & ~(unsigned)proc_umask);
    if ((te->out_stat.st_mode & 07777u) == want) {
        return true;
    }
    if (fchmodat(fd_base, rel, want, AT_SYMLINK_NOFOLLOW) != 0) {
        return false;
    }
    return fstatat(fd_base, rel, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0;
}

static CLEFT_COLD_FN bool strip_xattrs_slow(int fd, const char *path, ssize_t sz) {
    char stack_buf[512];
    char *buf = stack_buf;
    size_t cap = sizeof(stack_buf);
    for (int attempt = 0; attempt < 3; attempt++) {
        if (sz <= 0) {
            if (buf != stack_buf) {
                free(buf);
            }
            return sz == 0;
        }
        if ((size_t)sz > cap) {
            char *nb = malloc((size_t)sz);
            if (nb == NULL) {
                if (buf != stack_buf) {
                    free(buf);
                }
                return false;
            }
            if (buf != stack_buf) {
                free(buf);
            }
            buf = nb;
            cap = (size_t)sz;
        }
        ssize_t got = fd >= 0
            ? flistxattr(fd, buf, cap, 0)
            : listxattr(path, buf, cap, XATTR_NOFOLLOW);
        if (got < 0) {
            if (errno == ERANGE) {
                sz = fd >= 0
                    ? flistxattr(fd, NULL, 0, 0)
                    : listxattr(path, NULL, 0, XATTR_NOFOLLOW);
                continue;
            }
            if (buf != stack_buf) {
                free(buf);
            }
            return false;
        }
        bool ok = true;
        size_t pos = 0;
        while (pos < (size_t)got) {
            const char *name = buf + pos;
            size_t nlen = strnlen(name, (size_t)got - pos);
            if (nlen > 0 && pos + nlen < (size_t)got) {
                int rrc = fd >= 0
                    ? fremovexattr(fd, name, 0)
                    : removexattr(path, name, XATTR_NOFOLLOW);
                if (rrc != 0 && errno != ENOATTR) {
                    ok = false;
                }
            }
            pos += nlen + 1;
        }
        if (buf != stack_buf) {
            free(buf);
        }
        return ok;
    }
    if (buf != stack_buf) {
        free(buf);
    }
    return false;
}

static bool strip_cloned_entry_xattrs(
    const char *dest_root,
    size_t dest_root_len,
    int fd_base,
    const char *rel,
    cleft_target_entry *te
) {
    char full[CLEFT_PATH_MAX];
    if (!join_name_pair(full, sizeof(full), dest_root, dest_root_len, te->path, te->path_len)) {
        return false;
    }
    ssize_t sz = listxattr(full, NULL, 0, XATTR_NOFOLLOW);
    if (sz == 0) {
        return true;
    }
    if (sz < 0) {
        return errno == ENOTSUP;
    }
    if (!strip_xattrs_slow(-1, full, sz)) {
        return false;
    }
    return fstatat(fd_base, rel, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0;
}

static bool cloned_stat_matches_donor(const cleft_index_entry *de, const struct stat *st, bool is_reg) {
    if (de == NULL || (st->st_flags & APFS_LOCK_FLAGS) != 0) {
        return false;
    }
    if (is_reg ? !S_ISREG(st->st_mode) : !S_ISLNK(st->st_mode)) {
        return false;
    }
    if (st->st_size < 0 || (uint32_t)st->st_size != de->file_size ||
        (de->file_size == 0 && st->st_size != 0)) {
        return false;
    }
    return (uint32_t)st->st_mtimespec.tv_sec == de->mtime_sec &&
           (uint32_t)st->st_mtimespec.tv_nsec == de->mtime_nsec;
}

static CLEFT_COLD_FN bool clear_user_lock_flags_fd(int fd, uint32_t flags) {
    if ((flags & (SF_IMMUTABLE | SF_APPEND)) != 0) {
        return false;
    }
    if ((flags & (UF_IMMUTABLE | UF_APPEND)) == 0) {
        return true;
    }
    return fchflags(fd, flags & ~(uint32_t)(UF_IMMUTABLE | UF_APPEND)) == 0;
}

static CLEFT_COLD_FN int unlock_cloned_dir_at(int dst_root_fd, const char *rel_path) {
    int fd = openat(dst_root_fd, rel_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return CLEFT_ERR_IO;
    }
    struct stat st;
    int rc = (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && clear_user_lock_flags_fd(fd, st.st_flags))
        ? CLEFT_OK : CLEFT_ERR_IO;
    close(fd);
    return rc;
}

static CLEFT_COLD_FN void clear_user_lock_flags_at(int fd_base, const char *rel, uint32_t flags) {
    if ((flags & (UF_IMMUTABLE | UF_APPEND)) == 0) {
        return;
    }
    int ufd = openat(fd_base, rel, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (ufd >= 0) {
        (void)fchflags(ufd, flags & ~(uint32_t)(UF_IMMUTABLE | UF_APPEND));
        close(ufd);
    }
}

static CLEFT_COLD_FN void remove_cloned_bad_entry(
    const char *dest_root,
    int fd_base,
    const char *rel,
    const char *full_rel,
    const struct stat *st_opt
) {
    if (st_opt != NULL && S_ISDIR(st_opt->st_mode)) {
        char full[CLEFT_PATH_MAX];
        int fn = snprintf(full, sizeof(full), "%s/%s", dest_root, full_rel);
        if (fn > 0 && (size_t)fn < sizeof(full)) {
            (void)cleft_rm_rf(full);
        }
        return;
    }
    if (st_opt != NULL) {
        clear_user_lock_flags_at(fd_base, rel, st_opt->st_flags);
    }
    (void)unlinkat(fd_base, rel, 0);
}

static __attribute__((noinline)) bool harvest_cloned_entry(
    const cleft_config *cfg,
    const char *dest_root,
    size_t dest_root_len,
    bool verify_hash,
    mode_t proc_umask,
    int fd_base,
    const char *rel,
    cleft_target_entry *te,
    uint8_t *io_buf,
    cleft_stats *local_stats
) {
    if (te->has_stat) {
        return true;
    }
    bool is_reg = te->action == CLEFT_ACT_CLONE_PATH;
    bool is_sym = te->action == CLEFT_ACT_SYMLINK && te->donor_entry != NULL;
    if (!is_reg && !is_sym) {
        return false;
    }
    if (!verify_hash) {
        bool st_ok = fstatat(fd_base, rel, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0;
        if (st_ok &&
            cloned_stat_matches_donor(te->donor_entry, &te->out_stat, is_reg) &&
            adjust_cloned_mode(fd_base, rel, te, is_reg, proc_umask) &&
            strip_cloned_entry_xattrs(dest_root, dest_root_len, fd_base, rel, te)) {
            te->has_stat = true;
            if (is_reg) {
                local_stats->cloned_files++;
            } else {
                local_stats->symlink_files++;
            }
            return true;
        }
        if (st_ok) {
            remove_cloned_bad_entry(dest_root, fd_base, rel, te->path, &te->out_stat);
        }
        if (is_reg) {
            te->action = CLEFT_ACT_MATERIALIZE;
        }
        te->donor_entry = NULL;
        return st_ok;
    }
    if (is_reg) {
        int fd = openat(fd_base, rel, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        struct stat st;
        bool has_st = false;
        if (fd >= 0) {
            cleft_oid got;
            has_st = fstat(fd, &st) == 0;
            bool ok = has_st &&
                      S_ISREG(st.st_mode) &&
                      (st.st_flags & APFS_LOCK_FLAGS) == 0 &&
                      st.st_size >= 0 &&
                      hash_fd_as_blob_buf(cfg->hash_alg, fd, (uint64_t)st.st_size, io_buf, &got) &&
                      cleft_oid_eq(&got, &te->oid);
            ssize_t xsz = ok ? flistxattr(fd, NULL, 0, 0) : 0;
            int xerr = errno;
            close(fd);
            if (ok) {
                te->out_stat = st;
                bool xok = xsz == 0 || (xsz < 0 && xerr == ENOTSUP);
                if (adjust_cloned_mode(fd_base, rel, te, true, proc_umask) &&
                    (xok || strip_cloned_entry_xattrs(dest_root, dest_root_len, fd_base, rel, te))) {
                    te->has_stat = true;
                    local_stats->cloned_files++;
                    return true;
                }
            }
            remove_cloned_bad_entry(dest_root, fd_base, rel, te->path, has_st ? &st : NULL);
            te->action = CLEFT_ACT_MATERIALIZE;
            te->donor_entry = NULL;
            return true;
        }
        bool existed = errno != ENOENT;
        if (existed) {
            has_st = fstatat(fd_base, rel, &st, AT_SYMLINK_NOFOLLOW) == 0;
            if (has_st) {
                remove_cloned_bad_entry(dest_root, fd_base, rel, te->path, &st);
            } else {
                existed = false;
            }
        }
        te->action = CLEFT_ACT_MATERIALIZE;
        te->donor_entry = NULL;
        return existed;
    } else {
        struct stat st;
        char lbuf[CLEFT_PATH_MAX];
        cleft_oid got;
        ssize_t llen = -1;
        bool st_ok = fstatat(fd_base, rel, &st, AT_SYMLINK_NOFOLLOW) == 0;
        bool ok = st_ok &&
                  S_ISLNK(st.st_mode) &&
                  (st.st_flags & APFS_LOCK_FLAGS) == 0 &&
                  (llen = readlinkat(fd_base, rel, lbuf, sizeof(lbuf))) >= 0 &&
                  (size_t)llen < sizeof(lbuf) &&
                  (off_t)llen == st.st_size &&
                  cleft_hash_git_object(cfg->hash_alg, "blob", lbuf, (size_t)llen, true, &got) == CLEFT_OK &&
                  cleft_oid_eq(&got, &te->oid);
        if (ok) {
            te->out_stat = st;
            if (adjust_cloned_mode(fd_base, rel, te, false, proc_umask) &&
                strip_cloned_entry_xattrs(dest_root, dest_root_len, fd_base, rel, te)) {
                te->has_stat = true;
                local_stats->symlink_files++;
                return true;
            }
        }
        if (st_ok) {
            remove_cloned_bad_entry(dest_root, fd_base, rel, te->path, &st);
        }
        te->donor_entry = NULL;
        return st_ok;
    }
}

static CLEFT_COLD_FN void unmark_subtree_cloned(apfs_dir *d) {
    d->cloned_as_subtree = false;
    d->dir_created = false;
    d->pure_cloneable = false;
    for (size_t i = 0; i < d->child_count; i++) {
        unmark_subtree_cloned(d->children[i]);
    }
}

static CLEFT_COLD_FN int prune_unexpected_cloned_entries(
    const char *dest_root,
    int dirfd,
    cleft_plan *plan,
    const apfs_dir *d,
    uint8_t *bulk_buf
) {
    if (lseek(dirfd, 0, SEEK_SET) < 0) {
        return CLEFT_ERR_IO;
    }
    struct attrlist al = make_bulk_attrlist(false);
    char **rm_files = NULL;
    size_t rm_file_count = 0;
    size_t rm_file_cap = 0;
    char **rm_dirs = NULL;
    size_t rm_dir_count = 0;
    size_t rm_dir_cap = 0;
    int rc = CLEFT_OK;

    for (;;) {
        int n = getattrlistbulk(dirfd, &al, bulk_buf, APFS_BULK_BUFSZ, FSOPT_NOFOLLOW);
        if (n < 0) {
            rc = CLEFT_ERR_IO;
            break;
        }
        if (n == 0) {
            break;
        }
        size_t off = 0;
        for (int r = 0; r < n; r++) {
            uint32_t rec_len = 0;
            memcpy(&rec_len, bulk_buf + off, sizeof(rec_len));
            bulk_entry be;
            if (!parse_bulk_record(bulk_buf + off, rec_len, &be)) {
                rc = CLEFT_ERR_IO;
                break;
            }
            off += rec_len;
            bool keep = false;
            if (be.objtype == VDIR) {
                const apfs_dir *ch = find_dir_child(d, be.name);
                keep = ch != NULL && ch->cloned_as_subtree;
            } else {
                const cleft_target_entry *te = find_dir_file_entry(plan, d, be.name);
                keep = te != NULL && te->has_stat;
            }
            if (!keep) {
                if (be.objtype == VDIR) {
                    rc = apfs_strlist_push(&rm_dirs, &rm_dir_count, &rm_dir_cap, be.name, NULL);
                } else {
                    clear_user_lock_flags_at(dirfd, be.name, be.bsd_flags);
                    rc = apfs_strlist_push(&rm_files, &rm_file_count, &rm_file_cap, be.name, NULL);
                }
                if (rc != CLEFT_OK) {
                    break;
                }
            }
        }
        if (rc != CLEFT_OK) {
            break;
        }
    }

    for (size_t i = 0; i < rm_file_count; i++) {
        if (rc == CLEFT_OK && unlinkat(dirfd, rm_files[i], 0) != 0 && errno != ENOENT) {
            rc = CLEFT_ERR_IO;
        }
        free(rm_files[i]);
    }
    free(rm_files);

    for (size_t i = 0; i < rm_dir_count; i++) {
        if (rc == CLEFT_OK) {
            char full[CLEFT_PATH_MAX];
            int fn = snprintf(full, sizeof(full), "%s/%s/%s", dest_root, d->rel_path, rm_dirs[i]);
            if (fn <= 0 || (size_t)fn >= sizeof(full)) {
                rc = CLEFT_ERR_FORMAT;
            } else if (cleft_rm_rf(full) != CLEFT_OK) {
                rc = CLEFT_ERR_IO;
            }
        }
        free(rm_dirs[i]);
    }
    free(rm_dirs);
    return rc;
}

static int normalize_cloned_dir_fd(int dirfd, mode_t target_dir_mode, uint64_t *initial_ec_out) {
    struct stat dst_st;
    if (fstat(dirfd, &dst_st) != 0 || !S_ISDIR(dst_st.st_mode)) {
        return CLEFT_ERR_IO;
    }
    if (!clear_user_lock_flags_fd(dirfd, dst_st.st_flags)) {
        return CLEFT_ERR_IO;
    }
    if ((dst_st.st_mode & 07777u) != target_dir_mode && fchmod(dirfd, target_dir_mode) != 0) {
        return CLEFT_ERR_IO;
    }
    ssize_t xsz = flistxattr(dirfd, NULL, 0, 0);
    if (xsz > 0) {
        (void)strip_xattrs_slow(dirfd, NULL, xsz);
    }
    *initial_ec_out = (dst_st.st_nlink >= 2 && dst_st.st_nlink < 65535)
        ? (uint64_t)(dst_st.st_nlink - 2)
        : UINT64_MAX;
    return CLEFT_OK;
}

static int harvest_cloned_dir_fd(
    const cleft_config *cfg,
    const char *dest_root,
    size_t dest_root_len,
    bool verify_hash,
    mode_t proc_umask,
    mode_t target_dir_mode,
    int dirfd,
    cleft_plan *plan,
    apfs_dir *d,
    uint8_t *io_buf,
    cleft_stats *local_stats
) {
    uint64_t initial_ec = UINT64_MAX;
    int rc = normalize_cloned_dir_fd(dirfd, target_dir_mode, &initial_ec);
    if (rc != CLEFT_OK) {
        return rc;
    }
    uint64_t present_files = 0;
    for (size_t i = 0; i < d->file_count; i++) {
        cleft_target_entry *te = &plan->entries[d->file_indices[i]];
        const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
        if (harvest_cloned_entry(cfg, dest_root, dest_root_len, verify_hash, proc_umask, dirfd, base, te, io_buf, local_stats)) {
            present_files++;
        }
    }
    uint64_t cloned_children = 0;
    for (size_t i = 0; i < d->child_count; i++) {
        if (d->children[i]->cloned_as_subtree) {
            cloned_children++;
        }
    }
    if (initial_ec != present_files + cloned_children) {
        return prune_unexpected_cloned_entries(dest_root, dirfd, plan, d, io_buf);
    }
    return CLEFT_OK;
}

static int harvest_cloned_dir_rec(
    const cleft_config *cfg,
    const char *dest_root,
    size_t dest_root_len,
    bool verify_hash,
    mode_t proc_umask,
    mode_t target_dir_mode,
    int dst_root_fd,
    int parent_fd,
    int depth,
    int max_depth,
    cleft_plan *plan,
    apfs_dir *d,
    uint8_t *io_buf,
    cleft_stats *local_stats
) {
    if (!d->cloned_as_subtree) {
        return CLEFT_OK;
    }
    if (parent_fd >= 0 && d->child_count == 0 && d->file_count <= 3) {
        struct stat dst_st;
        if (fstatat(parent_fd, d->name, &dst_st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) {
                unmark_subtree_cloned(d);
                return CLEFT_OK;
            }
            return CLEFT_ERR_IO;
        }
        if (S_ISDIR(dst_st.st_mode) && (dst_st.st_flags & APFS_LOCK_FLAGS) == 0) {
            if ((dst_st.st_mode & 07777u) != target_dir_mode &&
                fchmodat(parent_fd, d->name, target_dir_mode, 0) != 0) {
                return CLEFT_ERR_IO;
            }
            char dfull[CLEFT_PATH_MAX];
            if (join_name_pair(dfull, sizeof(dfull), dest_root, dest_root_len, d->rel_path, d->rel_len)) {
                ssize_t xsz = listxattr(dfull, NULL, 0, XATTR_NOFOLLOW);
                if (xsz > 0) {
                    (void)strip_xattrs_slow(-1, dfull, xsz);
                }
            }
            uint64_t present_files = 0;
            for (size_t i = 0; i < d->file_count; i++) {
                cleft_target_entry *te = &plan->entries[d->file_indices[i]];
                const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
                size_t blen = te->dir_len > 0 ? te->path_len - te->dir_len - 1 : te->path_len;
                char sub[NAME_MAX * 2 + 2];
                if (join_name_pair(sub, sizeof(sub), d->name, d->name_len, base, blen) &&
                    harvest_cloned_entry(cfg, dest_root, dest_root_len, verify_hash, proc_umask, parent_fd, sub, te, io_buf, local_stats)) {
                    present_files++;
                }
            }
            uint64_t initial_ec = (dst_st.st_nlink >= 2 && dst_st.st_nlink < 65535)
                ? (uint64_t)(dst_st.st_nlink - 2)
                : UINT64_MAX;
            if (initial_ec == present_files) {
                return CLEFT_OK;
            }
            int lfd = open_apfs_dirfd(dst_root_fd, parent_fd, depth, max_depth, d);
            if (lfd < 0) {
                return CLEFT_ERR_IO;
            }
            int prc = prune_unexpected_cloned_entries(dest_root, lfd, plan, d, io_buf);
            close(lfd);
            return prc;
        }
    }
    int dirfd = open_apfs_dirfd(dst_root_fd, parent_fd, depth, max_depth, d);
    if (dirfd < 0) {
        if (errno == ENOENT) {
            unmark_subtree_cloned(d);
            return CLEFT_OK;
        }
        return CLEFT_ERR_IO;
    }
    int rc = harvest_cloned_dir_fd(cfg, dest_root, dest_root_len, verify_hash, proc_umask, target_dir_mode, dirfd, plan, d, io_buf, local_stats);
    if (rc != CLEFT_OK) {
        close(dirfd);
        return rc;
    }
    int child_pfd = (d->child_count > 0 && depth + 1 < max_depth) ? dirfd : -1;
    if (child_pfd < 0) {
        close(dirfd);
    }
    bool child_missing = false;
    for (size_t i = 0; i < d->child_count; i++) {
        bool was_cloned = d->children[i]->cloned_as_subtree;
        rc = harvest_cloned_dir_rec(cfg, dest_root, dest_root_len, verify_hash, proc_umask, target_dir_mode, dst_root_fd, child_pfd, child_pfd >= 0 ? depth + 1 : 0, max_depth, plan, d->children[i], io_buf, local_stats);
        if (rc != CLEFT_OK) {
            break;
        }
        if (was_cloned && !d->children[i]->cloned_as_subtree) {
            child_missing = true;
        }
    }
    if (rc == CLEFT_OK && child_missing) {
        int pfd = child_pfd >= 0 ? child_pfd : open_apfs_dirfd(dst_root_fd, parent_fd, depth, max_depth, d);
        if (pfd < 0) {
            rc = CLEFT_ERR_IO;
        } else {
            rc = prune_unexpected_cloned_entries(dest_root, pfd, plan, d, io_buf);
            if (child_pfd < 0) {
                close(pfd);
            }
        }
    }
    if (child_pfd >= 0) {
        close(dirfd);
    }
    return rc;
}

static void mark_subtree_cloned(apfs_dir *d) {
    if (d->missing_in_donor) {
        return;
    }
    d->cloned_as_subtree = true;
    d->dir_created = true;
    for (size_t i = 0; i < d->child_count; i++) {
        mark_subtree_cloned(d->children[i]);
    }
}

static CLEFT_COLD_FN int unlink_hybrid_extras(const char *dest_root, int dst_root_fd, int parent_fd, int depth, int max_depth, apfs_dir *d, mode_t target_dir_mode) {
    if (!d->subtree_has_unlinks || !d->cloned_as_subtree) {
        return CLEFT_OK;
    }
    int dirfd = open_apfs_dirfd(dst_root_fd, parent_fd, depth, max_depth, d);
    if (dirfd < 0) {
        return CLEFT_ERR_IO;
    }
    struct stat dir_st;
    if (fstat(dirfd, &dir_st) != 0 || !clear_user_lock_flags_fd(dirfd, dir_st.st_flags)) {
        close(dirfd);
        return CLEFT_ERR_IO;
    }
    int rc = CLEFT_OK;
    bool chmodded = false;
    for (size_t i = 0; i < d->unlink_count; i++) {
        if (unlinkat(dirfd, d->extra_to_unlink[i], 0) != 0 && errno != ENOENT) {
            if (!chmodded && (errno == EACCES || errno == EPERM)) {
                struct stat dst_st;
                if (fstat(dirfd, &dst_st) == 0 && fchmod(dirfd, (mode_t)((dst_st.st_mode & 0777u) | 0700u)) == 0) {
                    chmodded = true;
                    if (unlinkat(dirfd, d->extra_to_unlink[i], 0) == 0 || errno == ENOENT) {
                        continue;
                    }
                }
            }
            rc = CLEFT_ERR_IO;
            break;
        }
    }
    for (size_t i = 0; rc == CLEFT_OK && i < d->rmdir_count; i++) {
        char full[CLEFT_PATH_MAX];
        int fn = snprintf(full, sizeof(full), "%s/%s/%s", dest_root, d->rel_path, d->extra_dirs_to_rm[i]);
        if (fn <= 0 || (size_t)fn >= sizeof(full)) {
            rc = CLEFT_ERR_FORMAT;
            break;
        }
        if (cleft_rm_rf(full) != CLEFT_OK) {
            if (!chmodded) {
                struct stat dst_st;
                if (fstat(dirfd, &dst_st) == 0 && fchmod(dirfd, (mode_t)((dst_st.st_mode & 0777u) | 0700u)) == 0) {
                    chmodded = true;
                    if (cleft_rm_rf(full) == CLEFT_OK) {
                        continue;
                    }
                }
            }
            rc = CLEFT_ERR_IO;
            break;
        }
    }
    if (chmodded) {
        (void)fchmod(dirfd, target_dir_mode);
    }
    int child_pfd = (rc == CLEFT_OK && d->child_count > 0 && depth + 1 < max_depth) ? dirfd : -1;
    if (child_pfd < 0) {
        close(dirfd);
    }
    for (size_t i = 0; rc == CLEFT_OK && i < d->child_count; i++) {
        rc = unlink_hybrid_extras(dest_root, dst_root_fd, child_pfd, child_pfd >= 0 ? depth + 1 : 0, max_depth, d->children[i], target_dir_mode);
    }
    if (child_pfd >= 0) {
        close(dirfd);
    }
    return rc;
}

static CLEFT_COLD_FN void ensure_apfs_dir_created(int dst_root_fd, apfs_dir *d) {
    if (d == NULL || d->rel_len == 0 || d->dir_created) {
        return;
    }
    if (d->parent != NULL && d->parent->rel_len > 0 && !d->parent->dir_created) {
        ensure_apfs_dir_created(dst_root_fd, d->parent);
    }
    if (mkdirat(dst_root_fd, d->rel_path, 0777) == 0 || errno == EEXIST) {
        d->dir_created = true;
    }
}


static CLEFT_COLD_FN bool apfs_dir_mark_needs_mkdir(const cleft_plan *plan, apfs_dir *d) {
    bool need = d->rel_len > 0 && !d->dir_created;
    for (size_t i = 0; i < d->file_count; i++) {
        const cleft_target_entry *te = &plan->entries[d->file_indices[i]];
        if (!te->has_stat && te->action != CLEFT_ACT_SKIP_SPARSE) {
            need = true;
            break;
        }
    }
    for (size_t i = 0; i < d->child_count; i++) {
        if (apfs_dir_mark_needs_mkdir(plan, d->children[i])) {
            need = true;
        }
    }
    d->needs_mkdir = need;
    return need;
}

static CLEFT_COLD_FN void create_remaining_apfs_dirs(
    int dst_root_fd,
    int parent_fd,
    int depth,
    int max_depth,
    const cleft_plan *plan,
    apfs_dir *d,
    mode_t target_dir_mode
) {
    if (!d->needs_mkdir) {
        return;
    }
    int cur_fd = -1;
    bool close_cur = false;
    if (d->rel_len == 0) {
        cur_fd = dst_root_fd;
    } else {
        if (!d->dir_created) {
            if (parent_fd >= 0) {
                if (mkdirat(parent_fd, d->name, 0777) == 0 || errno == EEXIST) {
                    d->dir_created = true;
                }
            } else if (mkdirat(dst_root_fd, d->rel_path, 0777) == 0 || errno == EEXIST) {
                d->dir_created = true;
            }
        } else if (d->cloned_as_subtree) {
            struct stat dst_st;
            int fd_b = parent_fd >= 0 ? parent_fd : dst_root_fd;
            const char *nm = parent_fd >= 0 ? d->name : d->rel_path;
            if (fstatat(fd_b, nm, &dst_st, AT_SYMLINK_NOFOLLOW) == 0 && (dst_st.st_mode & 0200u) == 0) {
                (void)fchmodat(fd_b, nm, target_dir_mode, 0);
            }
        }
        bool has_child_need = false;
        for (size_t i = 0; i < d->child_count; i++) {
            if (d->children[i]->needs_mkdir) {
                has_child_need = true;
                break;
            }
        }
        bool has_gitlink = false;
        for (size_t i = 0; i < d->file_count; i++) {
            const cleft_target_entry *te = &plan->entries[d->file_indices[i]];
            if (te->action == CLEFT_ACT_GITLINK && !te->has_stat) {
                has_gitlink = true;
                break;
            }
        }
        if (!has_child_need && !has_gitlink) {
            return;
        }
        if (depth + 1 < max_depth) {
            cur_fd = open_apfs_dirfd(dst_root_fd, parent_fd, depth, max_depth, d);
            if (cur_fd >= 0) {
                close_cur = true;
            }
        }
    }
    for (size_t i = 0; i < d->file_count; i++) {
        const cleft_target_entry *te = &plan->entries[d->file_indices[i]];
        if (te->action == CLEFT_ACT_GITLINK && !te->has_stat) {
            if (cur_fd >= 0) {
                const char *base = te->dir_len > 0 ? te->path + te->dir_len + 1 : te->path;
                (void)mkdirat(cur_fd, base, 0777);
            } else {
                (void)mkdirat(dst_root_fd, te->path, 0777);
            }
        }
    }
    for (size_t i = 0; i < d->child_count; i++) {
        if (d->children[i]->needs_mkdir) {
            create_remaining_apfs_dirs(dst_root_fd, cur_fd, cur_fd >= 0 ? depth + 1 : 0, max_depth, plan, d->children[i], target_dir_mode);
        }
    }
    if (close_cur) {
        close(cur_fd);
    }
}

typedef struct {
    apfs_dir **items;
    size_t count;
    size_t cap;
} apfs_dir_vec;

static CLEFT_COLD_FN int collect_cloneable_subtrees(int dst_root_fd, apfs_dir *d, apfs_dir_vec *out) {
    if (d->rel_len > 0 && d->transitive_entries <= APFS_CHUNK_LIMIT &&
        (d->pure_cloneable || d->hybrid_cloneable)) {
        if (d->parent->rel_len > 0) {
            ensure_apfs_dir_created(dst_root_fd, d->parent);
        }
        if (!apfs_vec_grow((void **)&out->items, &out->cap, out->count + 1, sizeof(apfs_dir *), 64)) {
            return CLEFT_ERR_NOMEM;
        }
        out->items[out->count++] = d;
        return CLEFT_OK;
    }
    for (size_t i = 0; i < d->child_count; i++) {
        int rc = collect_cloneable_subtrees(dst_root_fd, d->children[i], out);
        if (rc != CLEFT_OK) {
            return rc;
        }
    }
    return CLEFT_OK;
}

typedef struct {
    const cleft_config *cfg;
    const cleft_donor_wt *primary_donor;
    const char *dest_root;
    size_t dest_root_len;
    int donor_root_fd;
    int dst_root_fd;
    int max_depth;
    mode_t proc_umask;
    mode_t target_dir_mode;
    cleft_plan *plan;
    bool dest_has_acl;
    bool verify_hash;
    volatile sig_atomic_t *cancel_flag;

    pthread_mutex_t mu;
    pthread_cond_t cv;

    const darwin_dir_task *scan_tasks;
    size_t scan_count;
    size_t scan_next;
    size_t pending_tops;

    apfs_dir_vec clone_q;
    size_t clone_head;
    size_t active_clones;

    darwin_dir_task_vec harvest_q;
    size_t harvest_head;

    int err;
} darwin_pipeline_pool;

typedef struct {
    darwin_pipeline_pool *pool;
    cleft_arena *arena;
    uint8_t *bulk_buf;
    cleft_stats local_stats;
} darwin_pipeline_worker_arg;

static CLEFT_COLD_FN int append_clone_q(apfs_dir_vec *dst, const apfs_dir_vec *src) {
    if (src->count == 0) {
        return CLEFT_OK;
    }
    if (!apfs_vec_grow((void **)&dst->items, &dst->cap, dst->count + src->count, sizeof(apfs_dir *), 64)) {
        return CLEFT_ERR_NOMEM;
    }
    memcpy(dst->items + dst->count, src->items, src->count * sizeof(apfs_dir *));
    dst->count += src->count;
    return CLEFT_OK;
}

static CLEFT_COLD_FN int append_task_q(darwin_dir_task_vec *dst, const darwin_dir_task_vec *src) {
    if (src->count == 0) {
        return CLEFT_OK;
    }
    if (!apfs_vec_grow((void **)&dst->items, &dst->cap, dst->count + src->count, sizeof(darwin_dir_task), 128)) {
        return CLEFT_ERR_NOMEM;
    }
    memcpy(dst->items + dst->count, src->items, src->count * sizeof(darwin_dir_task));
    dst->count += src->count;
    return CLEFT_OK;
}

static void *darwin_pipeline_worker(void *arg) {
    darwin_pipeline_worker_arg *wa = (darwin_pipeline_worker_arg *)arg;
    darwin_pipeline_pool *p = wa->pool;

    for (;;) {
        int kind = 0;
        apfs_dir *clone_dir = NULL;
        darwin_dir_task task;
        memset(&task, 0, sizeof(task));

        pthread_mutex_lock(&p->mu);
        for (;;) {
            if (p->cancel_flag != NULL && *p->cancel_flag != 0) {
                if (p->err == CLEFT_OK) {
                    p->err = CLEFT_ERR_SIGNAL;
                }
                pthread_cond_broadcast(&p->cv);
                pthread_mutex_unlock(&p->mu);
                return NULL;
            }
            if (p->err != CLEFT_OK) {
                pthread_cond_broadcast(&p->cv);
                pthread_mutex_unlock(&p->mu);
                return NULL;
            }
            if (p->clone_head < p->clone_q.count && p->active_clones < APFS_MAX_CONCURRENT_CLONES) {
                size_t best = p->clone_head;
                for (size_t ci = p->clone_head + 1; ci < p->clone_q.count; ci++) {
                    if (p->clone_q.items[ci]->transitive_entries > p->clone_q.items[best]->transitive_entries) {
                        best = ci;
                    }
                }
                clone_dir = p->clone_q.items[best];
                p->clone_q.items[best] = p->clone_q.items[p->clone_head];
                p->clone_head++;
                p->active_clones++;
                kind = 1;
                break;
            }
            if (p->scan_next < p->scan_count) {
                task = p->scan_tasks[p->scan_next++];
                kind = 2;
                break;
            }
            if (p->harvest_head < p->harvest_q.count) {
                task = p->harvest_q.items[p->harvest_head++];
                kind = 3;
                break;
            }
            if (p->pending_tops == 0 && p->active_clones == 0) {
                pthread_cond_broadcast(&p->cv);
                pthread_mutex_unlock(&p->mu);
                return NULL;
            }
            pthread_cond_wait(&p->cv, &p->mu);
        }
        pthread_mutex_unlock(&p->mu);

        if (kind == 1) {
            darwin_dir_task_vec local_htasks;
            memset(&local_htasks, 0, sizeof(local_htasks));
            int lrc = CLEFT_OK;
            if (clonefileat(p->donor_root_fd, clone_dir->rel_path, p->dst_root_fd, clone_dir->rel_path, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) == 0) {
                wa->local_stats.dir_cloned_subtrees++;
                mark_subtree_cloned(clone_dir);
                lrc = unlock_cloned_dir_at(p->dst_root_fd, clone_dir->rel_path);
                if (lrc == CLEFT_OK && !clone_dir->pure_cloneable && clone_dir->subtree_has_unlinks) {
                    lrc = unlink_hybrid_extras(p->dest_root, p->dst_root_fd, -1, 0, p->max_depth, clone_dir, p->target_dir_mode);
                }
                if (lrc == CLEFT_OK) {
                    lrc = collect_split_dir_tasks(clone_dir, NULL, &local_htasks);
                }
                if (lrc == CLEFT_OK && local_htasks.count > 1) {
                    qsort(local_htasks.items, local_htasks.count, sizeof(darwin_dir_task), dir_task_weight_desc_cmp);
                }
            }
            pthread_mutex_lock(&p->mu);
            if (lrc == CLEFT_OK && local_htasks.count > 0) {
                lrc = append_task_q(&p->harvest_q, &local_htasks);
            }
            if (lrc != CLEFT_OK && p->err == CLEFT_OK) {
                p->err = lrc;
            }
            p->active_clones--;
            pthread_cond_broadcast(&p->cv);
            pthread_mutex_unlock(&p->mu);
            free(local_htasks.items);
        } else if (kind == 2) {
            if (task.recurse) {
                scan_donor_dir_rec(p->cfg, p->primary_donor, p->donor_root_fd, -1, 0, p->max_depth, p->plan, task.dir, wa->arena, wa->bulk_buf, p->dest_has_acl, -1);
            } else {
                int dirfd = openat(p->donor_root_fd, task.dir->rel_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (dirfd >= 0) {
                    scan_donor_dir_fd(p->cfg, p->primary_donor, dirfd, p->plan, task.dir, wa->arena, wa->bulk_buf, p->dest_has_acl, -1, false);
                    close(dirfd);
                } else {
                    if (errno == ENOENT) {
                        task.dir->missing_in_donor = true;
                    }
                    task.dir->local_clean = false;
                }
            }
            if (__atomic_sub_fetch(&task.top->pending_scan_tasks, 1, __ATOMIC_ACQ_REL) == 0) {
                rollup_apfs_dir_purity(task.top);
                apfs_dir_vec local_clones;
                memset(&local_clones, 0, sizeof(local_clones));
                int lrc = collect_cloneable_subtrees(p->dst_root_fd, task.top, &local_clones);
                if (lrc == CLEFT_OK && local_clones.count > 1) {
                    qsort(local_clones.items, local_clones.count, sizeof(apfs_dir *), apfs_dir_trans_desc_cmp);
                }
                pthread_mutex_lock(&p->mu);
                if (lrc == CLEFT_OK && local_clones.count > 0) {
                    lrc = append_clone_q(&p->clone_q, &local_clones);
                }
                if (lrc != CLEFT_OK && p->err == CLEFT_OK) {
                    p->err = lrc;
                }
                p->pending_tops--;
                pthread_cond_broadcast(&p->cv);
                pthread_mutex_unlock(&p->mu);
                free(local_clones.items);
            }
        } else {
            int hrc;
            if (task.recurse) {
                hrc = harvest_cloned_dir_rec(p->cfg, p->dest_root, p->dest_root_len, p->verify_hash, p->proc_umask, p->target_dir_mode, p->dst_root_fd, -1, 0, p->max_depth, p->plan, task.dir, wa->bulk_buf, &wa->local_stats);
            } else if (task.dir->cloned_as_subtree) {
                int dirfd = openat(p->dst_root_fd, task.dir->rel_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (dirfd < 0) {
                    if (errno == ENOENT) {
                        unmark_subtree_cloned(task.dir);
                        hrc = CLEFT_OK;
                    } else {
                        hrc = CLEFT_ERR_IO;
                    }
                } else {
                    hrc = harvest_cloned_dir_fd(p->cfg, p->dest_root, p->dest_root_len, p->verify_hash, p->proc_umask, p->target_dir_mode, dirfd, p->plan, task.dir, wa->bulk_buf, &wa->local_stats);
                    close(dirfd);
                }
            } else {
                hrc = CLEFT_OK;
            }
            if (hrc != CLEFT_OK) {
                pthread_mutex_lock(&p->mu);
                if (p->err == CLEFT_OK) {
                    p->err = hrc;
                }
                pthread_cond_broadcast(&p->cv);
                pthread_mutex_unlock(&p->mu);
                return NULL;
            }
        }
    }
}

static CLEFT_COLD_FN int run_apfs_subtree_pipeline(
    const cleft_config *cfg,
    const cleft_donor_wt *primary_donor,
    const char *dest_root,
    int donor_root_fd,
    int dst_root_fd,
    cleft_plan *plan,
    apfs_dir *root,
    cleft_stats *stats,
    cleft_arena *worker_arenas,
    uint8_t **worker_bufs,
    int nw,
    int max_depth,
    mode_t proc_umask,
    bool dest_has_acl,
    bool verify_hash,
    volatile sig_atomic_t *cancel_flag
) {
    if (root->child_count == 0) {
        return CLEFT_OK;
    }

    apfs_dir **tops = malloc(root->child_count * sizeof(apfs_dir *));
    if (tops == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    memcpy(tops, root->children, root->child_count * sizeof(apfs_dir *));
    if (root->child_count > 1) {
        qsort(tops, root->child_count, sizeof(apfs_dir *), apfs_dir_trans_desc_cmp);
        if (tops[0]->transitive_entries > tops[1]->transitive_entries * 2u) {
            apfs_dir *tmp = tops[0];
            tops[0] = tops[1];
            tops[1] = tmp;
        }
    }

    darwin_dir_task_vec scan_tasks;
    memset(&scan_tasks, 0, sizeof(scan_tasks));
    size_t active_tops = 0;
    int rc = CLEFT_OK;
    for (size_t i = 0; i < root->child_count; i++) {
        apfs_dir *top = tops[i];
        size_t before = scan_tasks.count;
        rc = collect_split_dir_tasks(top, top, &scan_tasks);
        if (rc != CLEFT_OK) {
            break;
        }
        size_t added = scan_tasks.count - before;
        if (added > 1) {
            qsort(scan_tasks.items + before, added, sizeof(darwin_dir_task), dir_task_weight_desc_cmp);
        }
        top->pending_scan_tasks = added;
        if (added > 0) {
            active_tops++;
        }
    }
    free(tops);
    if (rc != CLEFT_OK || scan_tasks.count == 0) {
        free(scan_tasks.items);
        return rc;
    }

    darwin_pipeline_pool pool;
    memset(&pool, 0, sizeof(pool));
    pool.cfg = cfg;
    pool.primary_donor = primary_donor;
    pool.dest_root = dest_root;
    pool.dest_root_len = strlen(dest_root);
    pool.donor_root_fd = donor_root_fd;
    pool.dst_root_fd = dst_root_fd;
    pool.max_depth = max_depth;
    pool.proc_umask = proc_umask;
    pool.target_dir_mode = (mode_t)(0777u & ~(unsigned)proc_umask);
    pool.plan = plan;
    pool.dest_has_acl = dest_has_acl;
    pool.verify_hash = verify_hash;
    pool.cancel_flag = cancel_flag;
    pool.scan_tasks = scan_tasks.items;
    pool.scan_count = scan_tasks.count;
    pool.pending_tops = active_tops;
    pool.err = CLEFT_OK;
    pthread_mutex_init(&pool.mu, NULL);
    pthread_cond_init(&pool.cv, NULL);

    darwin_pipeline_worker_arg wargs[12];
    pthread_t th[12];
    memset(wargs, 0, sizeof(wargs));
    for (int t = 0; t < nw; t++) {
        wargs[t].pool = &pool;
        wargs[t].arena = &worker_arenas[t];
        wargs[t].bulk_buf = worker_bufs[t];
    }
    int started = 0;
    while (started < nw - 1 &&
           pthread_create(&th[started], NULL, darwin_pipeline_worker, &wargs[started]) == 0) {
        started++;
    }
    darwin_pipeline_worker(&wargs[started]);
    for (int t = 0; t < started; t++) {
        pthread_join(th[t], NULL);
    }
    for (int t = 0; t <= started; t++) {
        stats->dir_cloned_subtrees += wargs[t].local_stats.dir_cloned_subtrees;
        stats->cloned_files += wargs[t].local_stats.cloned_files;
        stats->symlink_files += wargs[t].local_stats.symlink_files;
    }
    rc = pool.err;

    pthread_cond_destroy(&pool.cv);
    pthread_mutex_destroy(&pool.mu);
    free(pool.clone_q.items);
    free(pool.harvest_q.items);
    free(scan_tasks.items);
    return rc;
}

static __attribute__((noinline)) int materialize_blob_darwin(cleft_odb *odb, int dst_root_fd, cleft_target_entry *te, cleft_stats *st) {
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = cleft_odb_read(odb, &te->oid, &otype, &buf, &len);
    if (rc != CLEFT_OK || otype != CLEFT_OBJ_BLOB) {
        free(buf);
        return rc != CLEFT_OK ? rc : CLEFT_ERR_FORMAT;
    }
    mode_t mode = te->mode == 0100755u ? 0777 : 0666;
    int dfd = openat(dst_root_fd, te->path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (dfd < 0) {
        free(buf);
        return CLEFT_ERR_IO;
    }
    rc = len > 0 ? cleft_write_all(dfd, buf, len) : CLEFT_OK;
    free(buf);
    if (rc == CLEFT_OK && fstat(dfd, &te->out_stat) == 0) {
        te->has_stat = true;
    }
    close(dfd);
    if (rc != CLEFT_OK) {
        unlinkat(dst_root_fd, te->path, 0);
        return rc;
    }
    te->materialized = true;
    st->materialized_files++;
    return CLEFT_OK;
}

static CLEFT_COLD_FN int materialize_symlink_darwin(cleft_odb *odb, int dst_root_fd, cleft_target_entry *te, cleft_stats *st) {
    cleft_obj_type otype = CLEFT_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = cleft_odb_read(odb, &te->oid, &otype, &buf, &len);
    if (rc != CLEFT_OK || otype != CLEFT_OBJ_BLOB) {
        free(buf);
        return CLEFT_ERR_FORMAT;
    }
    if (symlinkat((const char *)buf, dst_root_fd, te->path) != 0) {
        free(buf);
        return CLEFT_ERR_IO;
    }
    free(buf);
    if (fstatat(dst_root_fd, te->path, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
        te->has_stat = true;
    }
    st->symlink_files++;
    return CLEFT_OK;
}

typedef struct {
    const cleft_config *cfg;
    const cleft_add_opts *opts;
    cleft_odb *odb;
    const cleft_donor_wt *donors;
    size_t donor_count;
    const char *dest_root;
    size_t dest_root_len;
    int *donor_root_fds;
    int dst_root_fd;
    mode_t proc_umask;
    cleft_plan *plan;
    const size_t *pending_indices;
    size_t pending_count;
    size_t next_idx;
    volatile sig_atomic_t *cancel_flag;
    int err;
} darwin_pool_ctx;

static bool darwin_stat_unchanged(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           a->st_flags == b->st_flags &&
           a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec &&
           a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec &&
           a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec &&
           a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
}

static CLEFT_COLD_FN bool try_clone_verified_entry(const darwin_pool_ctx *pool, cleft_target_entry *te, bool is_sym) {
    if (te->donor_entry == NULL || te->donor_wt_idx >= pool->donor_count) {
        return false;
    }
    int sroot = pool->donor_root_fds[te->donor_wt_idx];
    if (sroot < 0) {
        return false;
    }
    const cleft_index_entry *de = te->donor_entry;
    struct stat st_before;
    if (fstatat(sroot, de->path, &st_before, AT_SYMLINK_NOFOLLOW) != 0 ||
        (st_before.st_flags & APFS_LOCK_FLAGS) != 0 ||
        (is_sym ? !S_ISLNK(st_before.st_mode) : !S_ISREG(st_before.st_mode)) ||
        !cleft_index_entry_matches_stat(de, &st_before, pool->cfg->trust_ctime, pool->cfg->file_mode)) {
        return false;
    }
    if (clonefileat(sroot, de->path, pool->dst_root_fd, te->path, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) != 0) {
        return false;
    }
    struct stat st_after;
    bool same = fstatat(sroot, de->path, &st_after, AT_SYMLINK_NOFOLLOW) == 0 &&
                darwin_stat_unchanged(&st_before, &st_after);
    if (same && pool->opts->verify_mode == CLEFT_VERIFY_HASH) {
        cleft_oid got;
        if (is_sym) {
            char lbuf[CLEFT_PATH_MAX];
            ssize_t llen = readlinkat(pool->dst_root_fd, te->path, lbuf, sizeof(lbuf));
            same = llen >= 0 && (size_t)llen < sizeof(lbuf) &&
                   cleft_hash_git_object(pool->cfg->hash_alg, "blob", lbuf, (size_t)llen, true, &got) == CLEFT_OK &&
                   cleft_oid_eq(&got, &te->oid);
        } else {
            int dfd = openat(pool->dst_root_fd, te->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            struct stat st_chk;
            same = dfd >= 0 &&
                   fstat(dfd, &st_chk) == 0 &&
                   S_ISREG(st_chk.st_mode) &&
                   cleft_hash_file_as_blob(pool->cfg->hash_alg, dfd, (uint64_t)st_before.st_size, true, &got) == CLEFT_OK &&
                   cleft_oid_eq(&got, &te->oid);
            if (dfd >= 0) {
                close(dfd);
            }
        }
    }
    bool dst_st_ok = fstatat(pool->dst_root_fd, te->path, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0;
    if (same && dst_st_ok &&
        (te->out_stat.st_flags & APFS_LOCK_FLAGS) == 0 &&
        adjust_cloned_mode(pool->dst_root_fd, te->path, te, !is_sym, pool->proc_umask) &&
        strip_cloned_entry_xattrs(pool->dest_root, pool->dest_root_len, pool->dst_root_fd, te->path, te)) {
        te->has_stat = true;
        return true;
    }
    if (dst_st_ok) {
        clear_user_lock_flags_at(pool->dst_root_fd, te->path, te->out_stat.st_flags);
    }
    (void)unlinkat(pool->dst_root_fd, te->path, 0);
    return false;
}

typedef struct {
    const uint8_t *oid_bytes;
    uint8_t oid_len;
    size_t master_idx;
} darwin_dedup_slot;

static CLEFT_COLD_FN size_t *build_darwin_dedup_masters(const cleft_plan *plan, size_t *dedup_count_out) {
    *dedup_count_out = 0;
    size_t *masters = malloc(plan->count * sizeof(size_t));
    if (masters == NULL) {
        return NULL;
    }
    size_t mat_count = 0;
    for (size_t i = 0; i < plan->count; i++) {
        masters[i] = SIZE_MAX;
        if (plan->entries[i].action == CLEFT_ACT_MATERIALIZE &&
            !plan->entries[i].has_stat &&
            !plan->entries[i].case_collision) {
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
    darwin_dedup_slot *tab = calloc(cap, sizeof(darwin_dedup_slot));
    if (tab == NULL) {
        return masters;
    }
    size_t mask = cap - 1;
    for (size_t i = 0; i < plan->count; i++) {
        const cleft_target_entry *te = &plan->entries[i];
        if (te->action != CLEFT_ACT_MATERIALIZE || te->has_stat || te->case_collision) {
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

typedef struct {
    darwin_pool_ctx *pool;
    cleft_stats local_stats;
} darwin_worker_arg;

static void *darwin_file_worker(void *arg) {
    darwin_worker_arg *wa = (darwin_worker_arg *)arg;
    darwin_pool_ctx *pool = wa->pool;
    for (;;) {
        if (pool->cancel_flag != NULL && *pool->cancel_flag != 0) {
            __atomic_store_n(&pool->err, CLEFT_ERR_SIGNAL, __ATOMIC_RELEASE);
            break;
        }
        if (__atomic_load_n(&pool->err, __ATOMIC_ACQUIRE) != CLEFT_OK) {
            break;
        }
        size_t start = __atomic_fetch_add(&pool->next_idx, 4, __ATOMIC_RELAXED);
        if (start >= pool->pending_count) {
            break;
        }
        size_t end = start + 4;
        if (end > pool->pending_count) {
            end = pool->pending_count;
        }
        for (size_t k = start; k < end; k++) {
            cleft_target_entry *te = &pool->plan->entries[pool->pending_indices[k]];
            if (te->action == CLEFT_ACT_GITLINK) {
                if (fstatat(pool->dst_root_fd, te->path, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
                    te->out_stat.st_size = 0;
                    te->has_stat = true;
                }
                wa->local_stats.gitlink_entries++;
                continue;
            }
            if (te->action == CLEFT_ACT_SYMLINK) {
                int rc;
                if (!pool->cfg->symlinks) {
                    rc = materialize_blob_darwin(pool->odb, pool->dst_root_fd, te, &wa->local_stats);
                } else if (try_clone_verified_entry(pool, te, true)) {
                    wa->local_stats.symlink_files++;
                    continue;
                } else {
                    rc = materialize_symlink_darwin(pool->odb, pool->dst_root_fd, te, &wa->local_stats);
                }
                if (rc != CLEFT_OK) {
                    __atomic_store_n(&pool->err, rc, __ATOMIC_RELEASE);
                    break;
                }
                continue;
            }
            if ((te->action == CLEFT_ACT_CLONE_PATH || te->action == CLEFT_ACT_CLONE_OID) &&
                try_clone_verified_entry(pool, te, false)) {
                wa->local_stats.cloned_files++;
                if (te->action == CLEFT_ACT_CLONE_OID) {
                    wa->local_stats.oid_donor_matches++;
                }
                continue;
            }
            int rc = materialize_blob_darwin(pool->odb, pool->dst_root_fd, te, &wa->local_stats);
            if (rc != CLEFT_OK) {
                __atomic_store_n(&pool->err, rc, __ATOMIC_RELEASE);
                break;
            }
        }
    }
    return NULL;
}

CLEFT_COLD_FN int cleft_cow_materialize(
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
    mode_t proc_umask = umask(0);
    (void)umask(proc_umask);
    mode_t target_dir_mode = (mode_t)(0777u & ~(unsigned)proc_umask);
    bool strict_umask = (proc_umask & 0755u) != 0;

    int dst_root_fd = open(dest_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dst_root_fd < 0) {
        return CLEFT_ERR_IO;
    }

    bool dest_has_acl = false;
    acl_t acl = acl_get_fd_np(dst_root_fd, ACL_TYPE_EXTENDED);
    if (acl != NULL) {
        dest_has_acl = true;
        acl_free(acl);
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

    cleft_arena dir_arena;
    cleft_arena_init(&dir_arena, 65536);
    apfs_dir root;
    memset(&root, 0, sizeof(root));
    root.rel_path = "";
    root.name = "";

    apfs_dir *last_dir = &root;
    const char *last_dir_path = "";
    size_t last_dir_len = 0;
    for (size_t i = 0; i < plan->count; i++) {
        const cleft_target_entry *te = &plan->entries[i];
        if (te->action == CLEFT_ACT_SKIP_SPARSE) {
            continue;
        }
        apfs_dir *d;
        if (te->dir_len == last_dir_len && (last_dir_len == 0 || memcmp(te->path, last_dir_path, last_dir_len) == 0)) {
            d = last_dir;
        } else {
            d = apfs_find_or_add_dir(&root, te->path, te->dir_len, &dir_arena);
            if (d != NULL) {
                last_dir = d;
                last_dir_path = te->path;
                last_dir_len = te->dir_len;
            }
        }
        if (d == NULL || apfs_dir_add_file(d, i) != CLEFT_OK) {
            apfs_dir_free_arrays(&root);
            cleft_arena_free(&dir_arena);
            if (donor_root_fds != NULL) {
                for (size_t k = 0; k < donor_count; k++) {
                    if (donor_root_fds[k] >= 0) {
                        close(donor_root_fds[k]);
                    }
                }
                free(donor_root_fds);
            }
            close(dst_root_fd);
            return CLEFT_ERR_NOMEM;
        }
    }

    if (cfg->symlinks && donor_count > 0 && donors[0].loaded) {
        const cleft_index *didx = &donors[0].index;
        for (size_t i = 0; i < plan->count; i++) {
            cleft_target_entry *te = &plan->entries[i];
            if (te->action == CLEFT_ACT_SYMLINK && te->donor_entry == NULL) {
                const cleft_index_entry *de = find_donor_by_path(didx, te->path, te->path_len);
                if (de != NULL && de->mode == 0120000u &&
                    cleft_oid_eq(&de->oid, &te->oid) &&
                    cleft_index_entry_is_certifiable(de, &didx->index_mtime)) {
                    te->donor_wt_idx = 0;
                    te->donor_entry = de;
                }
            }
        }
    }

    (void)apfs_prepare_tree(plan, &root);
    resolve_darwin_non_ascii_collisions(plan, &root, dst_root_fd);

    int nw = cleft_cpu_count();
    if (nw < 4) {
        nw = 4;
    }
    if (nw > 12) {
        nw = 12;
    }

    int max_depth = compute_fd_max_depth(nw);
    int rc = CLEFT_OK;
    if (plan->has_case_collisions) {
        for (size_t i = 0; i < plan->count; i++) {
            const cleft_target_entry *te = &plan->entries[i];
            if (te->case_collision &&
                (te->action == CLEFT_ACT_ATTR_CHECKOUT || te->action == CLEFT_ACT_GITLINK)) {
                rc = CLEFT_ERR_FALLBACK;
                break;
            }
        }
    }
    if (rc == CLEFT_OK && !strict_umask && donor_count > 0 && donors[0].loaded && donor_root_fds[0] >= 0) {
        cleft_arena worker_arenas[12];
        uint8_t *worker_bufs[12];
        memset(worker_bufs, 0, sizeof(worker_bufs));
        bool bufs_ok = true;
        for (int t = 0; t < nw; t++) {
            cleft_arena_init(&worker_arenas[t], 16384);
            worker_bufs[t] = malloc(APFS_BULK_BUFSZ);
            if (worker_bufs[t] == NULL) {
                bufs_ok = false;
            }
        }
        if (bufs_ok) {
            bool verify_hash = opts->verify_mode == CLEFT_VERIFY_HASH;
            rc = run_apfs_subtree_pipeline(cfg, &donors[0], dest_root, donor_root_fds[0], dst_root_fd, plan, &root, stats, worker_arenas, worker_bufs, nw, max_depth, proc_umask, dest_has_acl, verify_hash, cancel_flag);
        } else {
            rc = CLEFT_ERR_NOMEM;
        }
        for (int t = 0; t < nw; t++) {
            free(worker_bufs[t]);
            cleft_arena_free(&worker_arenas[t]);
        }
    }

    if (rc == CLEFT_OK) {
        if (apfs_dir_mark_needs_mkdir(plan, &root)) {
            create_remaining_apfs_dirs(dst_root_fd, -1, 0, max_depth, plan, &root, target_dir_mode);
        }
    }

    size_t dedup_count = 0;
    size_t *dedup_master = NULL;
    if (rc == CLEFT_OK) {
        dedup_master = build_darwin_dedup_masters(plan, &dedup_count);
        size_t *pending = plan->count > 0 ? malloc(plan->count * sizeof(size_t)) : NULL;
        size_t pending_count = 0;
        if (plan->count > 0 && pending == NULL) {
            rc = CLEFT_ERR_NOMEM;
        }
        for (size_t i = 0; rc == CLEFT_OK && i < plan->count; i++) {
            const cleft_target_entry *te = &plan->entries[i];
            if (te->has_stat || te->case_collision) {
                continue;
            }
            if (dedup_master != NULL && dedup_master[i] != SIZE_MAX) {
                continue;
            }
            if (te->action == CLEFT_ACT_SKIP_SPARSE) {
                stats->skipped_sparse_files++;
                continue;
            }
            if (te->action == CLEFT_ACT_ATTR_CHECKOUT) {
                stats->attr_fallback_files++;
                continue;
            }
            pending[pending_count++] = i;
        }
        if (rc == CLEFT_OK && pending_count > 0) {
            darwin_pool_ctx pool;
            memset(&pool, 0, sizeof(pool));
            pool.cfg = cfg;
            pool.opts = opts;
            pool.odb = odb;
            pool.donors = donors;
            pool.donor_count = donor_count;
            pool.dest_root = dest_root;
            pool.dest_root_len = strlen(dest_root);
            pool.donor_root_fds = donor_root_fds;
            pool.dst_root_fd = dst_root_fd;
            pool.proc_umask = proc_umask;
            pool.plan = plan;
            pool.pending_indices = pending;
            pool.pending_count = pending_count;
            pool.next_idx = 0;
            pool.cancel_flag = cancel_flag;
            pool.err = CLEFT_OK;

            int fnw = nw;
            if (pending_count < 16) {
                fnw = 1;
            } else if ((size_t)fnw > (pending_count + 3) / 4) {
                fnw = (int)((pending_count + 3) / 4);
            }
            darwin_worker_arg wargs[12];
            pthread_t th[12];
            memset(wargs, 0, sizeof(wargs));
            for (int t = 0; t < fnw; t++) {
                wargs[t].pool = &pool;
            }
            int started = 0;
            while (started < fnw - 1 &&
                   pthread_create(&th[started], NULL, darwin_file_worker, &wargs[started]) == 0) {
                started++;
            }
            darwin_file_worker(&wargs[started]);
            for (int t = 0; t < started; t++) {
                pthread_join(th[t], NULL);
            }
            for (int t = 0; t <= started; t++) {
                stats->cloned_files += wargs[t].local_stats.cloned_files;
                stats->oid_donor_matches += wargs[t].local_stats.oid_donor_matches;
                stats->materialized_files += wargs[t].local_stats.materialized_files;
                stats->symlink_files += wargs[t].local_stats.symlink_files;
                stats->gitlink_entries += wargs[t].local_stats.gitlink_entries;
                stats->zero_byte_files += wargs[t].local_stats.zero_byte_files;
            }
            rc = pool.err;
        }
        free(pending);
    }

    if (rc == CLEFT_OK && dedup_master != NULL && dedup_count > 0) {
        for (size_t i = 0; i < plan->count; i++) {
            if (dedup_master[i] == SIZE_MAX) {
                continue;
            }
            cleft_target_entry *te = &plan->entries[i];
            const cleft_target_entry *me = &plan->entries[dedup_master[i]];
            bool ok = false;
            if (clonefileat(dst_root_fd, me->path, dst_root_fd, te->path, CLONE_NOFOLLOW) == 0) {
                mode_t want = (mode_t)((te->mode == 0100755u ? 0777u : 0666u) & ~(unsigned)proc_umask);
                mode_t have = (mode_t)((me->mode == 0100755u ? 0777u : 0666u) & ~(unsigned)proc_umask);
                bool mode_ok = want == have || fchmodat(dst_root_fd, te->path, want, AT_SYMLINK_NOFOLLOW) == 0;
                if (mode_ok && fstatat(dst_root_fd, te->path, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0) {
                    te->has_stat = true;
                    stats->dedup_cloned_files++;
                    ok = true;
                }
            }
            if (!ok) {
                (void)unlinkat(dst_root_fd, te->path, 0);
                rc = materialize_blob_darwin(odb, dst_root_fd, te, stats);
                if (rc != CLEFT_OK) {
                    break;
                }
            }
        }
    }
    free(dedup_master);

    if (rc == CLEFT_OK && plan->has_case_collisions) {
        for (size_t i = 0; i < plan->count; i++) {
            cleft_target_entry *te = &plan->entries[i];
            if (!te->case_collision || te->action == CLEFT_ACT_SKIP_SPARSE || te->action == CLEFT_ACT_ATTR_CHECKOUT) {
                continue;
            }
            (void)unlinkat(dst_root_fd, te->path, 0);
            if (te->action == CLEFT_ACT_SYMLINK && cfg->symlinks) {
                rc = materialize_symlink_darwin(odb, dst_root_fd, te, stats);
            } else {
                rc = materialize_blob_darwin(odb, dst_root_fd, te, stats);
            }
            if (rc != CLEFT_OK) {
                break;
            }
        }
    }

    apfs_dir_free_arrays(&root);
    cleft_arena_free(&dir_arena);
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
typedef int cleft_cow_darwin_unused;
#endif
