#ifndef CLEFT_CONFIG_H
#define CLEFT_CONFIG_H

#include "cleft.h"

typedef enum {
    CLEFT_ASM_TRUE = 0,
    CLEFT_ASM_FALSE = 1,
    CLEFT_ASM_ALWAYS = 2,
    CLEFT_ASM_SIMPLE = 3,
    CLEFT_ASM_INHERIT = 4
} cleft_auto_setup_merge;

typedef struct {
    cleft_auto_setup_merge auto_setup_merge;
    bool log_all_ref_updates_explicit;
    bool log_all_ref_updates;
    bool has_onbranch_include;
    bool has_gitdir_include;
    bool guess_remote;
    bool shared_repository;
    bool has_attr_tree;
    bool has_worktree;
    bool common_bare;
    bool has_worktree_rel_include;
    bool has_custom_fetch;
    bool ignore_stat;
    bool has_invalid_config;
    char default_remote[256];
    char configured_remotes[512];
    size_t configured_remotes_len;
} cleft_config_extra;

void cleft_config_init(cleft_config *cfg);
bool cleft_config_parse_bool(const char *val, bool fallback);
int cleft_config_load(const char *git_dir, const char *common_dir, const char *worktree_dir, cleft_config *cfg);
int cleft_config_load_ex(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    cleft_config *cfg,
    cleft_config_extra *extra
);
int cleft_config_load_target(
    const char *config_git_dir,
    const char *match_git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    cleft_config *cfg,
    cleft_config_extra *extra
);

#endif
