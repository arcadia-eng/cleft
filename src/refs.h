#ifndef CLEFT_REFS_H
#define CLEFT_REFS_H

#include "cleft.h"
#include "odb.h"

int cleft_refs_read_head(const char *git_dir, const char *common_dir, cleft_hash_alg alg, cleft_oid *oid_out, char *symref_out, size_t symref_sz);
int cleft_refs_resolve_ref(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *refname, cleft_oid *oid_out);
int cleft_refs_resolve_commitish(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    cleft_odb *odb,
    const char *spec,
    cleft_oid *commit_oid_out,
    cleft_oid *tree_oid_out,
    char *resolved_branch_out,
    size_t resolved_branch_sz
);
int cleft_refs_commit_tree(cleft_odb *odb, const cleft_oid *commit_oid, cleft_oid *tree_oid_out, cleft_oid *first_parent_out, bool *has_parent_out);
bool cleft_refs_is_valid_branch_name(const char *branch);
bool cleft_refs_has_df_conflict(const char *common_dir, const char *full_ref);
bool cleft_refs_branch_exists(const char *common_dir, const char *branch);
bool cleft_refs_is_symref(const char *common_dir, const char *full_ref);
bool cleft_refs_is_ambiguous_name(const char *git_dir, const char *common_dir, cleft_hash_alg alg, const char *name);
int cleft_refs_check_branch_checked_out(const char *common_dir, const char *full_ref, char *holder_out, size_t holder_sz);
int cleft_refs_check_branch_checked_out_ex(const char *common_dir, const char *full_ref, bool check_main_head, char *holder_out, size_t holder_sz);
int cleft_refs_write_branch(const char *common_dir, const char *full_ref, const cleft_oid *oid, bool allow_overwrite);
int cleft_refs_delete_branch(const char *common_dir, const char *full_ref);

#endif
