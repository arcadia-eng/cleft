#ifndef CLEFT_WORKTREE_H
#define CLEFT_WORKTREE_H

#include "cleft.h"

typedef struct {
    bool is_bare;
    char top_level[CLEFT_PATH_MAX];
    char git_dir[CLEFT_PATH_MAX];
    char common_dir[CLEFT_PATH_MAX];
} cleft_repo;

int cleft_read_dotgit_gitdir(const char *dir, char *out, size_t out_sz);
int cleft_repo_discover(const char *start_dir, cleft_repo *repo);
int cleft_cmd_prune(char **argv, bool dry, bool verbose, const char *expire);
int cleft_cmd_add(const cleft_add_opts *opts);
int cleft_cmd_include(const char *dest_wt_path, bool json_output);
int cleft_cmd_doctor(bool json_output);
int cleft_refuse_require_cow(bool json_out, const char *reason);

#endif
