#ifndef SOURCE_HASH_H
#define SOURCE_HASH_H

#include "source.h"

typedef struct {
    source_hash_alg alg;
    bool detect_collision;
    bool collision_found;
    uint32_t state[8];
    uint64_t total_len;
    uint8_t buf[64];
    size_t buf_len;
} source_hash_ctx;

void source_hash_init(source_hash_ctx *ctx, source_hash_alg alg, bool detect_collision);
void source_hash_update(source_hash_ctx *ctx, const void *data, size_t len);
int source_hash_final(source_hash_ctx *ctx, source_oid *out);
const char *source_hash_name(source_hash_alg alg);
int source_sha256_hex(const void *data, size_t len, char *out);
int source_hash_buffer(source_hash_alg alg, const void *data, size_t len, source_oid *out);
int source_hash_git_object(source_hash_alg alg, const char *type, const void *data, size_t len, bool detect_collision, source_oid *out);
int source_hash_file_as_blob(source_hash_alg alg, int fd, uint64_t size, bool detect_collision, source_oid *out);

#endif
