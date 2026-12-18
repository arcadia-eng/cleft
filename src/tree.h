#ifndef CLEFT_TREE_H
#define CLEFT_TREE_H

#include "cleft.h"
#include "index.h"
#include "odb.h"

typedef enum {
    CLEFT_ACT_CLONE_PATH = 0,
    CLEFT_ACT_CLONE_OID = 1,
    CLEFT_ACT_MATERIALIZE = 2,
    CLEFT_ACT_SYMLINK = 3,
    CLEFT_ACT_GITLINK = 4,
    CLEFT_ACT_ATTR_CHECKOUT = 5,
    CLEFT_ACT_SKIP_SPARSE = 6
} cleft_entry_action;

typedef struct {
    bool loaded;
    dev_t dev;
    cleft_index index;
    char root_dir[CLEFT_PATH_MAX];
    char index_path[CLEFT_PATH_MAX];
} cleft_donor_wt;

typedef struct {
    const char *path;
    uint32_t path_len;
    uint32_t dir_len;
    uint32_t mode;
    cleft_oid oid;
    cleft_entry_action action;
    uint16_t donor_wt_idx;
    const cleft_index_entry *donor_entry;
    bool verify_donor;
    bool case_collision;
    bool has_stat;
    bool materialized;
    struct stat out_stat;
} cleft_target_entry;

typedef struct {
    cleft_target_entry *entries;
    size_t count;
    size_t cap;
    cleft_arena arena;
    bool has_gitattributes;
    bool has_case_collisions;
    size_t attr_checkout_count;
} cleft_plan;

int cleft_plan_build(
    const cleft_config *cfg,
    cleft_odb *odb,
    const char *common_dir,
    const char *src_git_dir,
    const char *src_wt_dir,
    const cleft_oid *head_tree_oid,
    const cleft_oid *target_commit_oid,
    const cleft_oid *target_tree_oid,
    const cleft_donor_wt *donors,
    size_t donor_count,
    cleft_plan *plan
);

#define CLEFT_ATTR_RULE_CHECKOUT 1u
#define CLEFT_ATTR_RULE_TEXT_CLEAN 2u

void cleft_plan_free(cleft_plan *plan);
int cleft_plan_sort_cmp_paths(const char *a, size_t alen, const char *b, size_t blen);
bool cleft_sparse_match_rules(const char *rules_text, size_t rules_len, bool cone, bool ignore_case, const char *path);
unsigned cleft_attr_blob_rules(const uint8_t *data, size_t len, bool crlf_checkout);

typedef enum {
    CLEFT_ADD, CLEFT_DELETE, CLEFT_MODIFY, CLEFT_MODE_CHANGE, CLEFT_TYPE_CHANGE
} cleft_change_kind;

typedef struct {
    cleft_change_kind kind;
    size_t index_pos;
    cleft_index_entry before, after;
    const cleft_index_entry *donor;
} cleft_change;

typedef struct {
    cleft_change *items;
    size_t count, cap;
    cleft_arena paths;
} cleft_diff;

size_t cleft_index_lower_bound(const cleft_index *idx, const char *prefix, size_t plen);
int cleft_tree_diff(cleft_odb *odb, const cleft_oid *from, const cleft_oid *to, const cleft_index *idx, cleft_diff *diff);
void cleft_diff_free(cleft_diff *diff);

#endif
