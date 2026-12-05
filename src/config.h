#ifndef CLEFT_CONFIG_H
#define CLEFT_CONFIG_H

#include "cleft.h"

typedef struct {
    bool auto_setup_merge_disabled;
    bool auto_setup_merge_always;
    bool log_all_ref_updates_explicit;
    bool log_all_ref_updates;
    bool has_onbranch_include;
    bool guess_remote;
} cleft_config_extra;

void cleft_config_init(cleft_config *cfg);
int cleft_config_load(const char *git_dir, const char *common_dir, const char *worktree_dir, cleft_config *cfg);
int cleft_config_load_ex(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    cleft_config *cfg,
    cleft_config_extra *extra
);

#endif
