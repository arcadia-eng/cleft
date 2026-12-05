#include "inflate.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

#if defined(CLEFT_USE_SYS_ZLIB)
#include <limits.h>
#include <zlib.h>

static uInt zlib_chunk(size_t rem) {
    return rem > (size_t)UINT_MAX ? (uInt)UINT_MAX : (uInt)rem;
}

int cleft_zlib_inflate_into(
    const uint8_t *src,
    size_t src_len,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len,
    size_t *consumed_out
) {
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) {
        return CLEFT_ERR_FORMAT;
    }
    size_t in_pos = 0;
    size_t out_pos = 0;
    int zrc = Z_OK;
    for (;;) {
        if (strm.avail_in == 0 && in_pos < src_len) {
            uInt chunk = zlib_chunk(src_len - in_pos);
            strm.next_in = (Bytef *)(uintptr_t)(src + in_pos);
            strm.avail_in = chunk;
            in_pos += chunk;
        }
        if (strm.avail_out == 0 && out_pos < dst_cap) {
            uInt chunk = zlib_chunk(dst_cap - out_pos);
            strm.next_out = (Bytef *)(dst + out_pos);
            strm.avail_out = chunk;
            out_pos += chunk;
        }
        zrc = inflate(&strm, Z_NO_FLUSH);
        if (zrc == Z_STREAM_END) {
            break;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_in == 0 && in_pos < src_len) {
            continue;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_out == 0 && out_pos < dst_cap) {
            continue;
        }
        if (zrc != Z_OK) {
            inflateEnd(&strm);
            return CLEFT_ERR_FORMAT;
        }
        if (strm.avail_out == 0 && out_pos == dst_cap) {
            inflateEnd(&strm);
            return CLEFT_ERR_FORMAT;
        }
    }
    size_t produced = out_pos - strm.avail_out;
    size_t consumed = in_pos - strm.avail_in;
    inflateEnd(&strm);
    if (out_len != NULL) {
        *out_len = produced;
    }
    if (consumed_out != NULL) {
        *consumed_out = consumed;
    }
    return CLEFT_OK;
}

int cleft_zlib_inflate(
    const uint8_t *src,
    size_t src_len,
    uint8_t **out_buf,
    size_t *out_len,
    size_t expected_len,
    size_t *consumed_out
) {
    size_t cap = expected_len > 0 ? expected_len : 64;
    if (cap == SIZE_MAX) {
        return CLEFT_ERR_NOMEM;
    }
    uint8_t *buf = malloc(cap + 1);
    if (buf == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) {
        free(buf);
        return CLEFT_ERR_FORMAT;
    }
    size_t in_pos = 0;
    size_t total = 0;
    for (;;) {
        if (total == cap) {
            if (cap > (SIZE_MAX - 1) / 2) {
                inflateEnd(&strm);
                free(buf);
                return CLEFT_ERR_NOMEM;
            }
            size_t next_cap = cap * 2;
            uint8_t *nb = realloc(buf, next_cap + 1);
            if (nb == NULL) {
                inflateEnd(&strm);
                free(buf);
                return CLEFT_ERR_NOMEM;
            }
            buf = nb;
            cap = next_cap;
        }
        if (strm.avail_in == 0 && in_pos < src_len) {
            uInt chunk = zlib_chunk(src_len - in_pos);
            strm.next_in = (Bytef *)(uintptr_t)(src + in_pos);
            strm.avail_in = chunk;
            in_pos += chunk;
        }
        uInt out_chunk = zlib_chunk(cap - total);
        strm.next_out = buf + total;
        strm.avail_out = out_chunk;
        int zrc = inflate(&strm, Z_NO_FLUSH);
        total += (size_t)(out_chunk - strm.avail_out);
        if (zrc == Z_STREAM_END) {
            break;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_in == 0 && in_pos < src_len) {
            continue;
        }
        if (zrc != Z_OK) {
            inflateEnd(&strm);
            free(buf);
            return CLEFT_ERR_FORMAT;
        }
    }
    size_t consumed = in_pos - strm.avail_in;
    inflateEnd(&strm);
    buf[total] = 0;
    *out_buf = buf;
    *out_len = total;
    if (consumed_out != NULL) {
        *consumed_out = consumed;
    }
    return CLEFT_OK;
}

int cleft_zlib_inflate_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_out, size_t *out_len) {
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (src == NULL || src_len < 2 || (max_out > 0 && dst == NULL)) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t cmf = src[0];
    uint8_t flg = src[1];
    if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u || ((((uint32_t)cmf << 8) | flg) % 31u) != 0u) {
        return CLEFT_ERR_FORMAT;
    }
    if ((flg & 0x20u) != 0u) {
        return CLEFT_ERR_UNSUPPORTED;
    }
    if (max_out == 0) {
        return CLEFT_OK;
    }
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) {
        return CLEFT_ERR_FORMAT;
    }
    size_t in_pos = 0;
    size_t out_pos = 0;
    for (;;) {
        if (strm.avail_in == 0 && in_pos < src_len) {
            uInt chunk = zlib_chunk(src_len - in_pos);
            strm.next_in = (Bytef *)(uintptr_t)(src + in_pos);
            strm.avail_in = chunk;
            in_pos += chunk;
        }
        if (strm.avail_out == 0 && out_pos < max_out) {
            uInt chunk = zlib_chunk(max_out - out_pos);
            strm.next_out = (Bytef *)(dst + out_pos);
            strm.avail_out = chunk;
            out_pos += chunk;
        }
        int zrc = inflate(&strm, Z_NO_FLUSH);
        size_t produced = out_pos - strm.avail_out;
        if (zrc == Z_STREAM_END || ((zrc == Z_OK || zrc == Z_BUF_ERROR) && produced >= max_out)) {
            inflateEnd(&strm);
            if (out_len != NULL) {
                *out_len = produced;
            }
            return CLEFT_OK;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_in == 0 && in_pos < src_len) {
            continue;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_out == 0 && out_pos < max_out) {
            continue;
        }
        if (zrc != Z_OK) {
            inflateEnd(&strm);
            return CLEFT_ERR_FORMAT;
        }
    }
}

#else

#define INF_MAXBITS 15
#define INF_FASTBITS 10
#define INF_FASTMASK ((1u << INF_FASTBITS) - 1u)
#define INF_MAXLCODES 288
#define INF_MAXDCODES 30

typedef struct {
    uint16_t fast[1u << INF_FASTBITS];
    uint16_t count[INF_MAXBITS + 1];
    uint16_t symbol[INF_MAXLCODES];
} inf_huff;

typedef struct {
    const uint8_t *src;
    size_t src_len;
    size_t pos;
    uint64_t bitbuf;
    unsigned bitcnt;
    uint8_t *dst;
    size_t dst_len;
    size_t dst_cap;
    bool owned_dst;
    bool stop_at_cap;
} inf_state;

static uint32_t adler32_compute(const uint8_t *data, size_t len) {
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    size_t i = 0;
    while (i < len) {
        size_t chunk = len - i;
        if (chunk > 5552) {
            chunk = 5552;
        }
        size_t j = 0;
        if (chunk >= 64) {
            uint32_t column[16] = {0};
            uint32_t prior[16] = {0};
            size_t bulk = chunk & ~(size_t)15;
            s2 += (uint32_t)bulk * s1;
            for (; j < bulk; j += 16) {
                for (size_t k = 0; k < 16; k++) {
                    prior[k] += column[k];
                    column[k] += data[i + j + k];
                }
            }
            for (uint32_t k = 0; k < 16; k++) {
                s2 += prior[k] * 16u + column[k] * (16u - k);
                s1 += column[k];
            }
        }
        for (; j < chunk; j++) {
            s1 += data[i + j];
            s2 += s1;
        }
        s1 %= 65521u;
        s2 %= 65521u;
        i += chunk;
    }
    return (s2 << 16) | s1;
}

static inline void inf_refill(inf_state *s) {
    while (s->bitcnt <= 56 && s->pos < s->src_len) {
        s->bitbuf |= (uint64_t)s->src[s->pos++] << s->bitcnt;
        s->bitcnt += 8u;
    }
}

static inline int inf_bits(inf_state *s, unsigned n, uint32_t *out) {
    if (s->bitcnt < n) {
        inf_refill(s);
        if (s->bitcnt < n) {
            return CLEFT_ERR_FORMAT;
        }
    }
    *out = (uint32_t)(s->bitbuf & ((1ULL << n) - 1ULL));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return CLEFT_OK;
}

static uint16_t bit_reverse16(uint16_t v, unsigned bits) {
    uint16_t r = 0;
    for (unsigned i = 0; i < bits; i++) {
        r = (uint16_t)(((unsigned)r << 1) | ((unsigned)v & 1u));
        v >>= 1;
    }
    return r;
}

static int inf_build_huff(inf_huff *h, const uint8_t *lengths, int num_syms) {
    memset(h->count, 0, sizeof(h->count));
    memset(h->fast, 0, sizeof(h->fast));
    for (int i = 0; i < num_syms; i++) {
        if (lengths[i] > INF_MAXBITS) {
            return CLEFT_ERR_FORMAT;
        }
        h->count[lengths[i]]++;
    }
    if (h->count[0] == (uint16_t)num_syms) {
        return CLEFT_OK;
    }
    int left = 1;
    for (int len = 1; len <= INF_MAXBITS; len++) {
        left <<= 1;
        left -= (int)h->count[len];
        if (left < 0) {
            return CLEFT_ERR_FORMAT;
        }
    }
    uint16_t offs[INF_MAXBITS + 1];
    offs[1] = 0;
    for (int len = 1; len < INF_MAXBITS; len++) {
        offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    }
    for (int sym = 0; sym < num_syms; sym++) {
        if (lengths[sym] != 0) {
            h->symbol[offs[lengths[sym]]++] = (uint16_t)sym;
        }
    }
    uint16_t code = 0;
    int idx = 0;
    for (unsigned len = 1; len <= INF_MAXBITS; len++) {
        uint16_t cnt = h->count[len];
        for (uint16_t j = 0; j < cnt; j++) {
            uint16_t sym = h->symbol[idx++];
            if (len <= INF_FASTBITS) {
                uint16_t rev = bit_reverse16(code, len);
                uint16_t entry = (uint16_t)(((unsigned)sym << 4) | len);
                uint32_t step = 1u << len;
                for (uint32_t k = rev; k < (1u << INF_FASTBITS); k += step) {
                    h->fast[k] = entry;
                }
            }
            code++;
        }
        code = (uint16_t)(code << 1);
    }
    return CLEFT_OK;
}

static inline int inf_decode_sym(inf_state *s, const inf_huff *h, uint16_t *sym_out) {
    if (s->bitcnt < INF_MAXBITS) {
        inf_refill(s);
    }
    uint16_t entry = h->fast[s->bitbuf & INF_FASTMASK];
    if (entry != 0) {
        unsigned len = entry & 0xfu;
        if (s->bitcnt < len) {
            return CLEFT_ERR_FORMAT;
        }
        s->bitbuf >>= len;
        s->bitcnt -= len;
        *sym_out = (uint16_t)(entry >> 4);
        return CLEFT_OK;
    }
    int code = 0;
    int first = 0;
    int index = 0;
    for (unsigned len = 1; len <= INF_MAXBITS; len++) {
        if (s->bitcnt == 0) {
            inf_refill(s);
            if (s->bitcnt == 0) {
                return CLEFT_ERR_FORMAT;
            }
        }
        code |= (int)(s->bitbuf & 1u);
        s->bitbuf >>= 1;
        s->bitcnt--;
        int count = (int)h->count[len];
        if (code - count < first) {
            *sym_out = h->symbol[index + (code - first)];
            return CLEFT_OK;
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return CLEFT_ERR_FORMAT;
}

static int inf_ensure_dst(inf_state *s, size_t add) {
    if (add > SIZE_MAX - s->dst_len - 1) {
        return CLEFT_ERR_NOMEM;
    }
    size_t need = s->dst_len + add;
    if (need <= s->dst_cap) {
        return CLEFT_OK;
    }
    if (!s->owned_dst) {
        return CLEFT_ERR_FORMAT;
    }
    size_t new_cap = s->dst_cap == 0 ? 4096 : s->dst_cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }
    uint8_t *nb = realloc(s->dst, new_cap + 1);
    if (nb == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    s->dst = nb;
    s->dst_cap = new_cap;
    return CLEFT_OK;
}

static int inf_block_stored(inf_state *s) {
    unsigned discard = s->bitcnt & 7u;
    s->bitbuf >>= discard;
    s->bitcnt -= discard;
    while (s->bitcnt >= 8) {
        s->pos--;
        s->bitcnt -= 8;
    }
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->pos + 4 > s->src_len) {
        return CLEFT_ERR_FORMAT;
    }
    uint16_t len = (uint16_t)((uint16_t)s->src[s->pos] | ((uint16_t)s->src[s->pos + 1] << 8));
    uint16_t nlen = (uint16_t)((uint16_t)s->src[s->pos + 2] | ((uint16_t)s->src[s->pos + 3] << 8));
    s->pos += 4;
    if ((uint16_t)(len ^ 0xffffu) != nlen) {
        return CLEFT_ERR_FORMAT;
    }
    if (s->stop_at_cap) {
        size_t avail = s->dst_cap - s->dst_len;
        size_t take = (size_t)len < avail ? (size_t)len : avail;
        if (s->pos + take > s->src_len) {
            return CLEFT_ERR_FORMAT;
        }
        if (take > 0) {
            memcpy(s->dst + s->dst_len, s->src + s->pos, take);
            s->dst_len += take;
            s->pos += take;
        }
        return CLEFT_OK;
    }
    if (s->pos + len > s->src_len) {
        return CLEFT_ERR_FORMAT;
    }
    int rc = inf_ensure_dst(s, len);
    if (rc != CLEFT_OK) {
        return rc;
    }
    if (len > 0) {
        memcpy(s->dst + s->dst_len, s->src + s->pos, len);
        s->dst_len += len;
        s->pos += len;
    }
    return CLEFT_OK;
}

static int inf_block_huff(inf_state *s, const inf_huff *lit, const inf_huff *dist) {
    static const uint16_t len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const uint8_t len_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const uint16_t dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static const uint8_t dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    for (;;) {
        if (s->stop_at_cap && s->dst_len >= s->dst_cap) {
            return CLEFT_OK;
        }
        uint16_t sym = 0;
        int rc = inf_decode_sym(s, lit, &sym);
        if (rc != CLEFT_OK) {
            return rc;
        }
        if (sym < 256) {
            rc = inf_ensure_dst(s, 1);
            if (rc != CLEFT_OK) {
                return rc;
            }
            s->dst[s->dst_len++] = (uint8_t)sym;
            if (s->stop_at_cap && s->dst_len >= s->dst_cap) {
                return CLEFT_OK;
            }
        } else if (sym == 256) {
            return CLEFT_OK;
        } else {
            int lidx = (int)sym - 257;
            if (lidx < 0 || lidx >= 29) {
                return CLEFT_ERR_FORMAT;
            }
            uint32_t extra = 0;
            if (len_extra[lidx] > 0) {
                rc = inf_bits(s, len_extra[lidx], &extra);
                if (rc != CLEFT_OK) {
                    return rc;
                }
            }
            size_t match_len = (size_t)len_base[lidx] + (size_t)extra;
            uint16_t dsym = 0;
            rc = inf_decode_sym(s, dist, &dsym);
            if (rc != CLEFT_OK || dsym >= 30) {
                return CLEFT_ERR_FORMAT;
            }
            uint32_t dextra = 0;
            if (dist_extra[dsym] > 0) {
                rc = inf_bits(s, dist_extra[dsym], &dextra);
                if (rc != CLEFT_OK) {
                    return rc;
                }
            }
            size_t match_dist = (size_t)dist_base[dsym] + (size_t)dextra;
            if (match_dist == 0 || match_dist > s->dst_len) {
                return CLEFT_ERR_FORMAT;
            }
            size_t copy_len = match_len;
            if (s->stop_at_cap) {
                size_t avail = s->dst_cap - s->dst_len;
                if (copy_len > avail) {
                    copy_len = avail;
                }
            } else {
                rc = inf_ensure_dst(s, copy_len);
                if (rc != CLEFT_OK) {
                    return rc;
                }
            }
            uint8_t *out = s->dst + s->dst_len;
            const uint8_t *ref = out - match_dist;
            if (match_dist >= copy_len) {
                memcpy(out, ref, copy_len);
            } else {
                for (size_t i = 0; i < copy_len; i++) {
                    out[i] = ref[i];
                }
            }
            s->dst_len += copy_len;
            if (s->stop_at_cap && s->dst_len >= s->dst_cap) {
                return CLEFT_OK;
            }
        }
    }
}

static int inf_block_fixed(inf_state *s) {
    uint8_t lit_lens[288];
    uint8_t dist_lens[30];
    int i = 0;
    for (; i < 144; i++) {
        lit_lens[i] = 8;
    }
    for (; i < 256; i++) {
        lit_lens[i] = 9;
    }
    for (; i < 280; i++) {
        lit_lens[i] = 7;
    }
    for (; i < 288; i++) {
        lit_lens[i] = 8;
    }
    for (i = 0; i < 30; i++) {
        dist_lens[i] = 5;
    }
    inf_huff lit;
    inf_huff dist;
    if (inf_build_huff(&lit, lit_lens, 288) != CLEFT_OK ||
        inf_build_huff(&dist, dist_lens, 30) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    return inf_block_huff(s, &lit, &dist);
}

static int inf_block_dynamic(inf_state *s) {
    static const uint8_t order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    uint32_t hlit_v = 0;
    uint32_t hdist_v = 0;
    uint32_t hclen_v = 0;
    if (inf_bits(s, 5, &hlit_v) != CLEFT_OK ||
        inf_bits(s, 5, &hdist_v) != CLEFT_OK ||
        inf_bits(s, 4, &hclen_v) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    int nlen = (int)hlit_v + 257;
    int ndist = (int)hdist_v + 1;
    int ncode = (int)hclen_v + 4;
    if (nlen > INF_MAXLCODES || ndist > INF_MAXDCODES) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t code_lens[19];
    memset(code_lens, 0, sizeof(code_lens));
    for (int i = 0; i < ncode; i++) {
        uint32_t v = 0;
        if (inf_bits(s, 3, &v) != CLEFT_OK) {
            return CLEFT_ERR_FORMAT;
        }
        code_lens[order[i]] = (uint8_t)v;
    }
    inf_huff code_huff;
    if (inf_build_huff(&code_huff, code_lens, 19) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t lengths[INF_MAXLCODES + INF_MAXDCODES];
    int total = nlen + ndist;
    int idx = 0;
    while (idx < total) {
        uint16_t sym = 0;
        if (inf_decode_sym(s, &code_huff, &sym) != CLEFT_OK) {
            return CLEFT_ERR_FORMAT;
        }
        if (sym < 16) {
            lengths[idx++] = (uint8_t)sym;
        } else {
            uint8_t val = 0;
            uint32_t rep = 0;
            if (sym == 16) {
                if (idx == 0) {
                    return CLEFT_ERR_FORMAT;
                }
                val = lengths[idx - 1];
                if (inf_bits(s, 2, &rep) != CLEFT_OK) {
                    return CLEFT_ERR_FORMAT;
                }
                rep += 3;
            } else if (sym == 17) {
                if (inf_bits(s, 3, &rep) != CLEFT_OK) {
                    return CLEFT_ERR_FORMAT;
                }
                rep += 3;
            } else if (sym == 18) {
                if (inf_bits(s, 7, &rep) != CLEFT_OK) {
                    return CLEFT_ERR_FORMAT;
                }
                rep += 11;
            } else {
                return CLEFT_ERR_FORMAT;
            }
            if (idx + (int)rep > total) {
                return CLEFT_ERR_FORMAT;
            }
            for (uint32_t j = 0; j < rep; j++) {
                lengths[idx++] = val;
            }
        }
    }
    if (lengths[256] == 0) {
        return CLEFT_ERR_FORMAT;
    }
    inf_huff lit;
    inf_huff dist;
    if (inf_build_huff(&lit, lengths, nlen) != CLEFT_OK ||
        inf_build_huff(&dist, lengths + nlen, ndist) != CLEFT_OK) {
        return CLEFT_ERR_FORMAT;
    }
    return inf_block_huff(s, &lit, &dist);
}

static int inf_run_zlib(inf_state *s, size_t *consumed_out) {
    if (s->src == NULL || s->src_len < (s->stop_at_cap ? 2u : 6u)) {
        return CLEFT_ERR_FORMAT;
    }
    uint8_t cmf = s->src[0];
    uint8_t flg = s->src[1];
    if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u) {
        return CLEFT_ERR_FORMAT;
    }
    if ((((uint32_t)cmf << 8) | flg) % 31u != 0u) {
        return CLEFT_ERR_FORMAT;
    }
    if ((flg & 0x20u) != 0u) {
        return CLEFT_ERR_UNSUPPORTED;
    }
    if (s->stop_at_cap && s->dst_cap == 0) {
        return CLEFT_OK;
    }
    s->pos = 2;
    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (inf_bits(s, 1, &bfinal) != CLEFT_OK ||
            inf_bits(s, 2, &btype) != CLEFT_OK) {
            return CLEFT_ERR_FORMAT;
        }
        int rc;
        if (btype == 0) {
            rc = inf_block_stored(s);
        } else if (btype == 1) {
            rc = inf_block_fixed(s);
        } else if (btype == 2) {
            rc = inf_block_dynamic(s);
        } else {
            return CLEFT_ERR_FORMAT;
        }
        if (rc != CLEFT_OK) {
            return rc;
        }
        if (s->stop_at_cap && s->dst_len >= s->dst_cap) {
            return CLEFT_OK;
        }
    } while (bfinal == 0);

    unsigned discard = s->bitcnt & 7u;
    s->bitbuf >>= discard;
    s->bitcnt -= discard;
    while (s->bitcnt >= 8) {
        s->pos--;
        s->bitcnt -= 8;
    }
    if (s->pos + 4 > s->src_len) {
        return CLEFT_ERR_FORMAT;
    }
    uint32_t want_adler = cleft_get_be32(s->src + s->pos);
    s->pos += 4;
    uint32_t got_adler = adler32_compute(s->dst, s->dst_len);
    if (want_adler != got_adler) {
        return CLEFT_ERR_FORMAT;
    }
    if (consumed_out != NULL) {
        *consumed_out = s->pos;
    }
    return CLEFT_OK;
}

int cleft_zlib_inflate_into(
    const uint8_t *src,
    size_t src_len,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len,
    size_t *consumed_out
) {
    inf_state s;
    memset(&s, 0, sizeof(s));
    s.src = src;
    s.src_len = src_len;
    s.dst = dst;
    s.dst_cap = dst_cap;
    s.owned_dst = false;
    int rc = inf_run_zlib(&s, consumed_out);
    if (rc != CLEFT_OK) {
        return rc;
    }
    if (out_len != NULL) {
        *out_len = s.dst_len;
    }
    return CLEFT_OK;
}

int cleft_zlib_inflate(
    const uint8_t *src,
    size_t src_len,
    uint8_t **out_buf,
    size_t *out_len,
    size_t expected_len,
    size_t *consumed_out
) {
    size_t cap = expected_len > 0 ? expected_len : 64;
    if (cap == SIZE_MAX) {
        return CLEFT_ERR_NOMEM;
    }
    uint8_t *buf = malloc(cap + 1);
    if (buf == NULL) {
        return CLEFT_ERR_NOMEM;
    }
    inf_state s;
    memset(&s, 0, sizeof(s));
    s.src = src;
    s.src_len = src_len;
    s.dst = buf;
    s.dst_cap = cap;
    s.owned_dst = true;
    int rc = inf_run_zlib(&s, consumed_out);
    if (rc != CLEFT_OK) {
        free(s.dst);
        return rc;
    }
    s.dst[s.dst_len] = 0;
    *out_buf = s.dst;
    *out_len = s.dst_len;
    return CLEFT_OK;
}

int cleft_zlib_inflate_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_out, size_t *out_len) {
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (src == NULL || (max_out > 0 && dst == NULL)) {
        return CLEFT_ERR_FORMAT;
    }
    inf_state s;
    memset(&s, 0, sizeof(s));
    s.src = src;
    s.src_len = src_len;
    s.dst = dst;
    s.dst_cap = max_out;
    s.owned_dst = false;
    s.stop_at_cap = true;
    int rc = inf_run_zlib(&s, NULL);
    if (rc != CLEFT_OK) {
        return rc;
    }
    if (out_len != NULL) {
        *out_len = s.dst_len;
    }
    return CLEFT_OK;
}

#endif
