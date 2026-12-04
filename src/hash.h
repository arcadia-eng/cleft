#ifndef CLEFT_HASH_H
#define CLEFT_HASH_H

#include "cleft.h"

typedef struct {
    cleft_hash_alg alg;
    bool detect_collision;
    bool collision_found;
    uint32_t state[8];
    uint64_t total_len;
    uint8_t buf[64];
    size_t buf_len;
} cleft_hash_ctx;

void cleft_hash_init(cleft_hash_ctx *ctx, cleft_hash_alg alg, bool detect_collision);
void cleft_hash_update(cleft_hash_ctx *ctx, const void *data, size_t len);
int cleft_hash_final(cleft_hash_ctx *ctx, cleft_oid *out);
int cleft_hash_buffer(cleft_hash_alg alg, const void *data, size_t len, cleft_oid *out);
int cleft_hash_git_object(cleft_hash_alg alg, const char *type, const void *data, size_t len, bool detect_collision, cleft_oid *out);
int cleft_hash_file_as_blob(cleft_hash_alg alg, int fd, uint64_t size, bool detect_collision, cleft_oid *out);

#endif
