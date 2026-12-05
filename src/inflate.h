#ifndef CLEFT_INFLATE_H
#define CLEFT_INFLATE_H

#include "cleft.h"

int cleft_zlib_inflate(
    const uint8_t *src,
    size_t src_len,
    uint8_t **out_buf,
    size_t *out_len,
    size_t expected_len,
    size_t *consumed_out
);

int cleft_zlib_inflate_into(
    const uint8_t *src,
    size_t src_len,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len,
    size_t *consumed_out
);

int cleft_zlib_inflate_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_out, size_t *out_len);

#endif
