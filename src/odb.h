#ifndef CLEFT_ODB_H
#define CLEFT_ODB_H

#include "cleft.h"

#include <pthread.h>

typedef enum {
    CLEFT_OBJ_NONE = 0,
    CLEFT_OBJ_COMMIT = 1,
    CLEFT_OBJ_TREE = 2,
    CLEFT_OBJ_BLOB = 3,
    CLEFT_OBJ_TAG = 4,
    CLEFT_OBJ_OFS_DELTA = 6,
    CLEFT_OBJ_REF_DELTA = 7
} cleft_obj_type;

typedef struct {
    uint8_t *idx_map;
    size_t idx_len;
    uint8_t *pack_map;
    size_t pack_len;
    uint32_t obj_count;
    uint8_t idx_version;
    char idx_path[CLEFT_PATH_MAX];
} cleft_pack;

typedef struct {
    uint8_t *map;
    size_t len;
    uint32_t pack_count;
    const uint8_t *oidf;
    const uint8_t *oidl;
    const uint8_t *ooff;
    const uint8_t *loff;
    size_t loff_len;
    size_t *pack_map_idx;
} cleft_midx;

typedef struct {
    uint32_t pack_idx;
    uint64_t offset;
    cleft_obj_type type;
    uint8_t *data;
    size_t len;
    uint64_t stamp;
} cleft_delta_cache_entry;

#define CLEFT_DELTA_CACHE_SLOTS 256
#define CLEFT_DELTA_CACHE_MAX_BYTES (16u * 1024u * 1024u)

typedef struct {
    bool has_promisor_pack;
    cleft_hash_alg hash_alg;
    char **alt_dirs;
    size_t alt_count;
    size_t alt_cap;
    cleft_pack *packs;
    size_t pack_count;
    size_t pack_cap;
    cleft_midx *midx;
    pthread_rwlock_t packs_lock;
    uint64_t pack_gen;
    pthread_mutex_t cache_mu;
    size_t cache_bytes;
    uint64_t cache_clock;
    cleft_delta_cache_entry cache[CLEFT_DELTA_CACHE_SLOTS];
    char objects_dir[CLEFT_PATH_MAX];
} cleft_odb;

int cleft_odb_open(cleft_odb *odb, const char *common_dir, cleft_hash_alg alg);
void cleft_odb_close(cleft_odb *odb);
int cleft_odb_read(cleft_odb *odb, const cleft_oid *oid, cleft_obj_type *type_out, uint8_t **data_out, size_t *len_out);
int cleft_odb_read_header(cleft_odb *odb, const cleft_oid *oid, cleft_obj_type *type_out);
int cleft_odb_blob_size(cleft_odb *odb, const cleft_oid *oid, uint64_t *size_out);

#endif
