#ifndef CLEFT_COW_H
#define CLEFT_COW_H

#include "cleft.h"
#include "odb.h"
#include "tree.h"

#include <signal.h>

typedef struct {
    bool supported;
    char fs_type[64];
    bool case_sensitive;
    bool extent_shared_verified;
    long rlimit_nofile;
    char detail[256];
} cleft_cow_probe_result;

int cleft_cow_probe(const char *donor_dir, const char *dest_parent_dir, cleft_cow_probe_result *out);
#if defined(__APPLE__)
bool cleft_cow_probe_fast(const char *donor_dir, const char *dest_parent_dir, cleft_cow_probe_result *out);
#endif
int cleft_cow_clone_file_simple(const char *src_path, const char *dst_path, mode_t mode);
int cleft_cow_clone_tree_simple(const char *src_path, const char *dst_path);
#if defined(__APPLE__)
bool cleft_darwin_xattrs_op(int fd, const char *path, ssize_t init_sz, bool strip, bool ignore_provenance);
#endif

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
);

#endif
