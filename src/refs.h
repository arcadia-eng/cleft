#ifndef SOURCE_REFS_H
#define SOURCE_REFS_H

#include "source.h"
#include "odb.h"

int source_refs_read_head(const char *git_dir, const char *common_dir, source_hash_alg alg, source_oid *oid_out, char *symref_out, size_t symref_sz);
int source_refs_resolve_ref(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *refname, source_oid *oid_out);
int source_refs_resolve_commitish(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    source_odb *odb,
    const char *spec,
    source_oid *commit_oid_out,
    source_oid *tree_oid_out,
    char *resolved_branch_out,
    size_t resolved_branch_sz
);
int source_refs_commit_tree(source_odb *odb, const source_oid *commit_oid, source_oid *tree_oid_out, source_oid *first_parent_out, bool *has_parent_out);
bool source_refs_is_valid_branch_name(const char *branch);
bool source_refs_has_df_conflict(const char *common_dir, const char *full_ref);
bool source_refs_branch_exists(const char *common_dir, const char *branch);
bool source_refs_is_symref(const char *common_dir, const char *full_ref);
int source_refs_is_ambiguous_name(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *name);
int source_refs_check_worktrees(
    const char *common_dir,
    const char *full_ref,
    bool check_main_head,
    const char *dest,
    bool *locked,
    char *holder
);
int source_refs_write_branch(const char *common_dir, const char *full_ref, const source_oid *oid, bool allow_overwrite);

#endif
