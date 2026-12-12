#ifndef CLEFT_H
#define CLEFT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#define CLEFT_VERSION "0.2.0"
#define CLEFT_OID_MAX_RAWSZ 32
#define CLEFT_OID_MAX_HEXSZ 64
#define CLEFT_OID_SHA1_RAWSZ 20
#define CLEFT_OID_SHA256_RAWSZ 32
#define CLEFT_PATH_MAX 4096

typedef enum {
    CLEFT_HASH_SHA1 = 1,
    CLEFT_HASH_SHA256 = 2
} cleft_hash_alg;

typedef struct {
    uint8_t bytes[CLEFT_OID_MAX_RAWSZ];
    uint8_t len;
} cleft_oid;

typedef enum {
    CLEFT_OK = 0,
    CLEFT_ERR_GENERIC = -1,
    CLEFT_ERR_NOMEM = -2,
    CLEFT_ERR_IO = -3,
    CLEFT_ERR_FORMAT = -4,
    CLEFT_ERR_NOTFOUND = -5,
    CLEFT_ERR_UNSUPPORTED = -6,
    CLEFT_ERR_EXISTS = -7,
    CLEFT_ERR_FALLBACK = -8,
    CLEFT_ERR_SIGNAL = -9
} cleft_err;

typedef enum {
    CLEFT_VERIFY_STAT = 0,
    CLEFT_VERIFY_HASH = 1
} cleft_verify_mode;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} cleft_buf;

typedef struct cleft_arena_block {
    struct cleft_arena_block *next;
    size_t used;
    size_t cap;
    uint8_t data[];
} cleft_arena_block;

typedef struct {
    cleft_arena_block *head;
    size_t default_block_size;
} cleft_arena;

typedef struct {
    int index_version;
    bool index_version_explicit;
    bool ignore_case;
    bool file_mode;
    bool trust_ctime;
    bool symlinks;
    bool autocrlf;
    bool autocrlf_input;
    bool eol_crlf;
    bool sparse_checkout;
    bool sparse_checkout_cone;
    bool is_bare;
    bool auto_include;
    bool worktree_config;
    bool relative_worktrees;
    bool has_reftable;
    bool has_include_if;
    bool has_fsmonitor;
    bool has_config_hooks;
    bool has_content_filter;
    bool has_promisor;
    cleft_hash_alg hash_alg;
    char hooks_path[CLEFT_PATH_MAX];
    char attributes_file[CLEFT_PATH_MAX];
    char excludes_file[CLEFT_PATH_MAX];
} cleft_config;

typedef struct {
    const char *dest_path;
    const char *commit_ish;
    const char *new_branch;
    const char *lock_reason;
    int force;
    bool force_branch;
    bool detach;
    bool no_checkout;
    bool lock;
    bool orphan;
    bool quiet;
    bool track_explicit;
    bool track_value;
    bool guess_remote_explicit;
    bool guess_remote_value;
    bool relative_paths_explicit;
    bool relative_paths_value;
    bool include_explicit;
    bool include_ignored;
    bool require_cow;
    bool json_output;
    int index_version_override;
    cleft_verify_mode verify_mode;
    int orig_argc;
    char **orig_argv;
} cleft_add_opts;

typedef struct {
    uint64_t cloned_files;
    uint64_t dir_cloned_subtrees;
    uint64_t oid_donor_matches;
    uint64_t dedup_cloned_files;
    uint64_t materialized_files;
    uint64_t symlink_files;
    uint64_t gitlink_entries;
    uint64_t attr_fallback_files;
    uint64_t zero_byte_files;
    uint64_t skipped_sparse_files;
    uint64_t included_entries;
    double ms_preflight;
    double ms_plan;
    double ms_register;
    double ms_materialize;
    double ms_index;
    double ms_total;
    char fallback_reason[256];
} cleft_stats;

static inline size_t cleft_oid_rawsz(cleft_hash_alg alg) {
    return alg == CLEFT_HASH_SHA256 ? CLEFT_OID_SHA256_RAWSZ : CLEFT_OID_SHA1_RAWSZ;
}

static inline size_t cleft_oid_hexsz(cleft_hash_alg alg) {
    return cleft_oid_rawsz(alg) * 2;
}

#endif
