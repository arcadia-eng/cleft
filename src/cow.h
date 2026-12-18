#ifndef SOURCE_COW_H
#define SOURCE_COW_H

#include "source.h"
#include "odb.h"
#include "tree.h"
#include "util.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

#define MAX_DONORS 16

static inline void open_donor_roots(const source_donor_wt *donors, size_t count, int *fds) {
    for (size_t d = 0; d < count; d++) {
        fds[d] = donors[d].loaded ? open(donors[d].root_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    }
}

static inline void close_donor_roots(const int *fds, size_t count) {
    for (size_t d = 0; d < count; d++) {
        if (fds[d] >= 0) {
            close(fds[d]);
        }
    }
}

static inline size_t dedup_source(const source_plan *plan, size_t idx, size_t *tab, size_t mask) {
    const source_oid *oid = &plan->entries[idx].oid;
    size_t s = (size_t)source_get_be64(oid->bytes) & mask;
    while (tab[s] != 0) {
        size_t src = tab[s] - 1;
        if (source_oid_eq(&plan->entries[src].oid, oid)) {
            return src;
        }
        s = (s + 1) & mask;
    }
    tab[s] = idx + 1;
    return SIZE_MAX;
}

static inline int write_odb_entry_at(source_odb *odb, int dir_fd, const char *path, source_target_entry *te, bool is_symlink) {
    source_obj_type otype = SOURCE_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    int rc = source_odb_read(odb, &te->oid, &otype, &buf, &len);
    if (rc != SOURCE_OK || otype != SOURCE_OBJ_BLOB) {
        free(buf);
        return rc != SOURCE_OK ? rc : SOURCE_ERR_FORMAT;
    }
    if (is_symlink) {
        rc = symlinkat((const char *)buf, dir_fd, path) == 0 ? SOURCE_OK : SOURCE_ERR_IO;
        if (rc == SOURCE_OK) {
            te->has_stat = fstatat(dir_fd, path, &te->out_stat, AT_SYMLINK_NOFOLLOW) == 0;
        }
        free(buf);
        return rc;
    }
    mode_t mode = te->mode == 0100755u ? 0777 : 0666;
    int dfd = openat(dir_fd, path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (dfd < 0) {
        free(buf);
        return SOURCE_ERR_IO;
    }
    rc = len > 0 ? source_write_all(dfd, buf, len) : SOURCE_OK;
    free(buf);
    if (rc == SOURCE_OK) {
        te->has_stat = fstat(dfd, &te->out_stat) == 0;
    }
    close(dfd);
    if (rc != SOURCE_OK) {
        (void)unlinkat(dir_fd, path, 0);
    }
    return rc;
}

typedef struct {
    bool supported;
    char fs_type[64];
    bool case_sensitive;
    bool extent_shared_verified;
    long rlimit_nofile;
    char detail[256];
} source_cow_probe_result;

int source_cow_probe(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out);
#if defined(__linux__)
int source_cow_probe_add(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out);
#endif
#if defined(__APPLE__)
bool source_cow_probe_fast(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out);
#endif
int source_cow_clone_file_simple(const char *src_path, const char *dst_path, mode_t mode);
int source_cow_clone_tree_simple(const char *src_path, const char *dst_path);
#if defined(__APPLE__)
bool source_darwin_xattrs_op(int fd, const char *path, ssize_t init_sz, bool strip, bool ignore_provenance);
#endif

int source_cow_materialize(
    const source_config *cfg,
    const source_add_opts *opts,
    source_odb *odb,
    const source_donor_wt *donors,
    size_t donor_count,
    const char *dest_root,
    source_plan *plan,
    source_stats *stats,
    volatile sig_atomic_t *cancel_flag
);

#endif
