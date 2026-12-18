#ifndef CLEFT_INDEX_H
#define CLEFT_INDEX_H

#include "cleft.h"

#define CLEFT_CE_NAMEMASK 0x0fffu
#define CLEFT_CE_STAGEMASK 0x3000u
#define CLEFT_CE_EXTENDED 0x4000u
#define CLEFT_CE_VALID 0x8000u
#define CLEFT_CE_EXT_SKIP_WORKTREE 0x4000u
#define CLEFT_CE_EXT_INTENT_TO_ADD 0x2000u

typedef struct {
    uint32_t ctime_sec;
    uint32_t ctime_nsec;
    uint32_t mtime_sec;
    uint32_t mtime_nsec;
    uint32_t dev;
    uint32_t ino;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t file_size;
    cleft_oid oid;
    uint16_t flags;
    uint16_t ext_flags;
    const char *path;
    uint32_t path_len;
    size_t offset;
} cleft_index_entry;

typedef struct {
    uint32_t version;
    struct timespec index_mtime;
    bool has_root_tree;
    cleft_oid root_tree_oid;
    bool has_split_or_sparse;
    bool has_unmerged;
    cleft_index_entry *entries;
    size_t count;
    cleft_arena arena;
    uint8_t *mmap_base;
    size_t mmap_len;
    size_t entries_end;
} cleft_index;

int cleft_index_read(const char *path, cleft_hash_alg alg, cleft_index *idx);
void cleft_index_free(cleft_index *idx);
bool cleft_oid_is_empty_blob(const cleft_oid *oid);
bool cleft_index_entry_is_certifiable(const cleft_index_entry *e, const struct timespec *index_mtime);
bool cleft_index_entry_matches_stat_ex(const cleft_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode, bool check_size);
bool cleft_index_entry_matches_stat(const cleft_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode);
void cleft_index_entry_set_stat(cleft_index_entry *e, const struct stat *st);

int cleft_index_write(
    const char *path,
    int version,
    cleft_hash_alg alg,
    const cleft_index_entry *entries,
    size_t count,
    bool emit_cache_tree
);

#endif
