#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "hash.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__) && defined(__aarch64__) && !defined(__ARM_FEATURE_CRYPTO)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#define CLEFT_ARM_RUNTIME 1
#define CLEFT_SHA_TARGET __attribute__((target("+sha2")))
#else
#define CLEFT_ARM_RUNTIME 0
#define CLEFT_SHA_TARGET
#endif

#if CLEFT_ARM_RUNTIME || (defined(__ARM_FEATURE_CRYPTO) && (defined(__aarch64__) || defined(_M_ARM64)))
#include <arm_neon.h>
#define CLEFT_HAS_ARM_CRYPTO 1
#else
#define CLEFT_HAS_ARM_CRYPTO 0
#endif

#if defined(__SHA__) && defined(__SSSE3__) && (defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#define CLEFT_HAS_X86_SHA 1
#else
#define CLEFT_HAS_X86_SHA 0
#endif

static inline uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}

static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define SHA1_DC_MIN_STEP 52
#define SHA1_DC_MAX_STEP 70
#define SHA1_DC_STEP_SLOTS (SHA1_DC_MAX_STEP - SHA1_DC_MIN_STEP + 1)

typedef struct {
    uint32_t v[5];
} sha1_state5;

static void sha1_compress_scalar(
    uint32_t state[5],
    const uint8_t block[64],
    uint32_t w_out[80],
    sha1_state5 mid_out[SHA1_DC_STEP_SLOTS]
) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = cleft_get_be32(block + (size_t)i * 4);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    if (w_out != NULL) {
        memcpy(w_out, w, sizeof(w));
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];

    for (int i = 0; i < 80; i++) {
        if (mid_out != NULL && i >= SHA1_DC_MIN_STEP && i <= SHA1_DC_MAX_STEP) {
            mid_out[i - SHA1_DC_MIN_STEP].v[0] = a;
            mid_out[i - SHA1_DC_MIN_STEP].v[1] = b;
            mid_out[i - SHA1_DC_MIN_STEP].v[2] = c;
            mid_out[i - SHA1_DC_MIN_STEP].v[3] = d;
            mid_out[i - SHA1_DC_MIN_STEP].v[4] = e;
        }
        uint32_t f;
        uint32_t k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcu;
        } else {
            f = b ^ c ^ d;
            k = 0xca62c1d6u;
        }
        uint32_t tmp = rotl32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rotl32(b, 30);
        b = a;
        a = tmp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static bool sha1_check_dv_pair(
    const uint32_t orig_out[5],
    const uint32_t st_t[5],
    const uint32_t w[80],
    int step_t,
    const uint32_t dm[80]
) {
    uint32_t w2[80];
    for (int i = 0; i < 80; i++) {
        w2[i] = w[i] ^ dm[i];
    }

    uint32_t a2 = st_t[0];
    uint32_t b2 = st_t[1];
    uint32_t c2 = st_t[2];
    uint32_t d2 = st_t[3];
    uint32_t e2 = st_t[4];
    for (int i = step_t - 1; i >= 0; i--) {
        uint32_t na = b2;
        uint32_t nb = rotr32(c2, 30);
        uint32_t nc = d2;
        uint32_t nd = e2;
        uint32_t f;
        uint32_t k;
        if (i < 20) {
            f = (nb & nc) | ((~nb) & nd);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = nb ^ nc ^ nd;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (nb & nc) | (nb & nd) | (nc & nd);
            k = 0x8f1bbcdcu;
        } else {
            f = nb ^ nc ^ nd;
            k = 0xca62c1d6u;
        }
        uint32_t ne = a2 - rotl32(na, 5) - f - k - w2[i];
        a2 = na;
        b2 = nb;
        c2 = nc;
        d2 = nd;
        e2 = ne;
    }
    uint32_t ihv2[5] = {a2, b2, c2, d2, e2};

    uint32_t fa = st_t[0];
    uint32_t fb = st_t[1];
    uint32_t fc = st_t[2];
    uint32_t fd = st_t[3];
    uint32_t fe = st_t[4];
    for (int i = step_t; i < 80; i++) {
        uint32_t f;
        uint32_t k;
        if (i < 20) {
            f = (fb & fc) | ((~fb) & fd);
            k = 0x5a827999u;
        } else if (i < 40) {
            f = fb ^ fc ^ fd;
            k = 0x6ed9eba1u;
        } else if (i < 60) {
            f = (fb & fc) | (fb & fd) | (fc & fd);
            k = 0x8f1bbcdcu;
        } else {
            f = fb ^ fc ^ fd;
            k = 0xca62c1d6u;
        }
        uint32_t tmp = rotl32(fa, 5) + f + fe + k + w2[i];
        fe = fd;
        fd = fc;
        fc = rotl32(fb, 30);
        fb = fa;
        fa = tmp;
    }
    return (ihv2[0] + fa == orig_out[0]) &&
           (ihv2[1] + fb == orig_out[1]) &&
           (ihv2[2] + fc == orig_out[2]) &&
           (ihv2[3] + fd == orig_out[3]) &&
           (ihv2[4] + fe == orig_out[4]);
}

static void sha1_dc_make_dm(int type, int k, unsigned b, uint32_t dm[80]) {
    uint32_t dw[85];
    memset(dw, 0, sizeof(dw));
    uint32_t bit = 1u << b;
    dw[k + 15 + 5] = bit;
    if (type == 2) {
        dw[k + 1 + 5] = rotr32(bit, 1);
        dw[k + 3 + 5] = rotr32(bit, 1);
    }
    for (int i = k + 16; i < 80; i++) {
        dw[i + 5] = rotl32(dw[i + 2] ^ dw[i - 3] ^ dw[i - 9] ^ dw[i - 11], 1);
    }
    for (int i = k - 1; i >= -5; i--) {
        dw[i + 5] = rotr32(dw[i + 21], 1) ^ dw[i + 18] ^ dw[i + 13] ^ dw[i + 7];
    }
    for (int i = 0; i < 80; i++) {
        dm[i] = dw[i + 5] ^ rotl32(dw[i + 4], 5) ^ dw[i + 3] ^
                rotl32(dw[i + 2], 30) ^ rotl32(dw[i + 1], 30) ^ rotl32(dw[i], 30);
    }
}

static bool sha1_dc_ubc_pass(int type, int k, unsigned b, const uint32_t w[80]) {
    int t0 = k + 15;
    if ((((w[t0] >> b) ^ (w[t0 + 1] >> (b + 5))) & 1u) == 0u) {
        return false;
    }
    int t1 = k + 18;
    if ((((w[t1] >> (b + 1)) ^ (w[t1 + 1] >> (b + 6))) & 1u) == 0u) {
        return false;
    }
    if (type == 2 && k + 20 < 78) {
        if ((((w[k + 19] >> b) ^ (w[k + 20] >> (b + 5))) & 1u) == 0u) {
            return false;
        }
    }
    if (k + 22 < 78) {
        if ((((w[k + 21] >> (b + 2)) ^ (w[k + 22] >> (b + 7))) & 1u) == 0u) {
            return false;
        }
    }
    if (type == 2 && k + 23 < 78) {
        if ((((w[k + 22] >> (b + 1)) ^ (w[k + 23] >> (b + 6))) & 1u) == 0u) {
            return false;
        }
    }
    if (k + 24 < 78) {
        if ((((w[k + 23] >> (b + 1)) ^ (w[k + 24] >> (b + 6))) & 1u) == 0u) {
            return false;
        }
    }
    return true;
}

static bool sha1_dc_check_block(
    const uint32_t ihv_out[5],
    const uint32_t w[80],
    const sha1_state5 mid_states[SHA1_DC_STEP_SLOTS]
) {
    static const struct {
        uint8_t type;
        uint8_t k;
        uint8_t b;
    } dvs[] = {
        {1, 42, 0}, {1, 43, 0}, {1, 44, 0}, {1, 45, 0}, {1, 46, 0}, {1, 47, 0},
        {1, 48, 0}, {1, 49, 0}, {1, 50, 0}, {1, 51, 0}, {1, 52, 0},
        {1, 46, 2}, {1, 47, 2}, {1, 48, 2}, {1, 49, 2}, {1, 50, 2},
        {2, 45, 0}, {2, 46, 0}, {2, 47, 0}, {2, 48, 0}, {2, 49, 0}, {2, 50, 0},
        {2, 51, 0}, {2, 52, 0}, {2, 53, 0}, {2, 54, 0}, {2, 55, 0}, {2, 56, 0},
        {2, 57, 0}, {2, 58, 0},
        {2, 46, 2}, {2, 49, 2}, {2, 50, 2}, {2, 51, 2}
    };
    for (size_t i = 0; i < sizeof(dvs) / sizeof(dvs[0]); i++) {
        int type = dvs[i].type;
        int k = dvs[i].k;
        unsigned b = dvs[i].b;
        if (!sha1_dc_ubc_pass(type, k, b, w)) {
            continue;
        }
        uint32_t dm[80];
        sha1_dc_make_dm(type, k, b, dm);
        int step_t = type == 1 ? (k + 10) : (k + 12);
        if (sha1_check_dv_pair(ihv_out, mid_states[step_t - SHA1_DC_MIN_STEP].v, w, step_t, dm)) {
            return true;
        }
    }
    return false;
}

#if CLEFT_HAS_ARM_CRYPTO
static CLEFT_SHA_TARGET void sha1_compress_arm(uint32_t state[5], const uint8_t block[64]) {
    uint32x4_t abcd = vld1q_u32(state);
    uint32_t e0 = state[4];
    uint32x4_t abcd_saved = abcd;
    uint32_t e0_saved = e0;

    uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block)));
    uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16)));
    uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 32)));
    uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 48)));

    uint32x4_t k0 = vdupq_n_u32(0x5a827999u);
    uint32x4_t k1 = vdupq_n_u32(0x6ed9eba1u);
    uint32x4_t k2 = vdupq_n_u32(0x8f1bbcdcu);
    uint32x4_t k3 = vdupq_n_u32(0xca62c1d6u);

    uint32x4_t t0;
    uint32x4_t t1;
    uint32_t e1;

    t0 = vaddq_u32(m0, k0);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e0, t0);
    t1 = vaddq_u32(m1, k0);
    m0 = vsha1su0q_u32(m0, m1, m2);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e1, t1);
    m0 = vsha1su1q_u32(m0, m3);

    t0 = vaddq_u32(m2, k0);
    m1 = vsha1su0q_u32(m1, m2, m3);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e0, t0);
    m1 = vsha1su1q_u32(m1, m0);

    t1 = vaddq_u32(m3, k0);
    m2 = vsha1su0q_u32(m2, m3, m0);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e1, t1);
    m2 = vsha1su1q_u32(m2, m1);

    t0 = vaddq_u32(m0, k0);
    m3 = vsha1su0q_u32(m3, m0, m1);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e0, t0);
    m3 = vsha1su1q_u32(m3, m2);

    t1 = vaddq_u32(m1, k1);
    m0 = vsha1su0q_u32(m0, m1, m2);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, t1);
    m0 = vsha1su1q_u32(m0, m3);

    t0 = vaddq_u32(m2, k1);
    m1 = vsha1su0q_u32(m1, m2, m3);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, t0);
    m1 = vsha1su1q_u32(m1, m0);

    t1 = vaddq_u32(m3, k1);
    m2 = vsha1su0q_u32(m2, m3, m0);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, t1);
    m2 = vsha1su1q_u32(m2, m1);

    t0 = vaddq_u32(m0, k1);
    m3 = vsha1su0q_u32(m3, m0, m1);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, t0);
    m3 = vsha1su1q_u32(m3, m2);

    t1 = vaddq_u32(m1, k1);
    m0 = vsha1su0q_u32(m0, m1, m2);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, t1);
    m0 = vsha1su1q_u32(m0, m3);

    t0 = vaddq_u32(m2, k2);
    m1 = vsha1su0q_u32(m1, m2, m3);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e0, t0);
    m1 = vsha1su1q_u32(m1, m0);

    t1 = vaddq_u32(m3, k2);
    m2 = vsha1su0q_u32(m2, m3, m0);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e1, t1);
    m2 = vsha1su1q_u32(m2, m1);

    t0 = vaddq_u32(m0, k2);
    m3 = vsha1su0q_u32(m3, m0, m1);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e0, t0);
    m3 = vsha1su1q_u32(m3, m2);

    t1 = vaddq_u32(m1, k2);
    m0 = vsha1su0q_u32(m0, m1, m2);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e1, t1);
    m0 = vsha1su1q_u32(m0, m3);

    t0 = vaddq_u32(m2, k2);
    m1 = vsha1su0q_u32(m1, m2, m3);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e0, t0);
    m1 = vsha1su1q_u32(m1, m0);

    t1 = vaddq_u32(m3, k3);
    m2 = vsha1su0q_u32(m2, m3, m0);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, t1);
    m2 = vsha1su1q_u32(m2, m1);

    t0 = vaddq_u32(m0, k3);
    m3 = vsha1su0q_u32(m3, m0, m1);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, t0);
    m3 = vsha1su1q_u32(m3, m2);

    t1 = vaddq_u32(m1, k3);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, t1);

    t0 = vaddq_u32(m2, k3);
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, t0);

    t1 = vaddq_u32(m3, k3);
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, t1);

    abcd = vaddq_u32(abcd, abcd_saved);
    e0 += e0_saved;
    vst1q_u32(state, abcd);
    state[4] = e0;
}
#elif CLEFT_HAS_X86_SHA
static void sha1_compress_x86(uint32_t state[5], const uint8_t block[64]) {
    const __m128i shuf = _mm_set_epi64x(0x0001020304050607LL, 0x08090a0b0c0d0e0fLL);
    __m128i abcd = _mm_loadu_si128((const __m128i *)state);
    __m128i e0 = _mm_set_epi32((int)state[4], 0, 0, 0);
    abcd = _mm_shuffle_epi32(abcd, 0x1b);
    __m128i abcd_save = abcd;
    __m128i e0_save = e0;

    __m128i m0 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block)), shuf);
    __m128i m1 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block + 16)), shuf);
    __m128i m2 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block + 32)), shuf);
    __m128i m3 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block + 48)), shuf);
    __m128i e1;

    e0 = _mm_add_epi32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
    m0 = _mm_sha1msg1_epu32(m0, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    m0 = _mm_sha1msg1_epu32(m0, m1);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    m0 = _mm_sha1msg1_epu32(m0, m1);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
    m0 = _mm_sha1msg1_epu32(m0, m1);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);

    e0 = _mm_sha1nexte_epu32(e0, e0_save);
    abcd = _mm_add_epi32(abcd, abcd_save);
    abcd = _mm_shuffle_epi32(abcd, 0x1b);
    _mm_storeu_si128((__m128i *)state, abcd);
    state[4] = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(e0, 12));
}
#endif

#if CLEFT_ARM_RUNTIME || (!CLEFT_HAS_ARM_CRYPTO && !CLEFT_HAS_X86_SHA)
static void sha1_compress_plain(uint32_t state[5], const uint8_t block[64]) {
    sha1_compress_scalar(state, block, NULL, NULL);
}
#endif

#if !CLEFT_HAS_ARM_CRYPTO || CLEFT_ARM_RUNTIME
static void sha256_compress_scalar(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = cleft_get_be32(block + (size_t)i * 4);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

#endif

#if CLEFT_HAS_ARM_CRYPTO
static CLEFT_SHA_TARGET void sha256_compress_arm(uint32_t state[8], const uint8_t block[64]) {
    uint32x4_t s0 = vld1q_u32(state);
    uint32x4_t s1 = vld1q_u32(state + 4);
    uint32x4_t s0_save = s0;
    uint32x4_t s1_save = s1;

    uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block)));
    uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16)));
    uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 32)));
    uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 48)));

    for (int i = 0; i < 64; i += 16) {
        uint32x4_t tmp;
        uint32x4_t t;

        t = vaddq_u32(m0, vld1q_u32(sha256_k + i));
        tmp = s0;
        s0 = vsha256hq_u32(s0, s1, t);
        s1 = vsha256h2q_u32(s1, tmp, t);
        if (i < 48) {
            m0 = vsha256su0q_u32(m0, m1);
            m0 = vsha256su1q_u32(m0, m2, m3);
        }

        t = vaddq_u32(m1, vld1q_u32(sha256_k + i + 4));
        tmp = s0;
        s0 = vsha256hq_u32(s0, s1, t);
        s1 = vsha256h2q_u32(s1, tmp, t);
        if (i < 48) {
            m1 = vsha256su0q_u32(m1, m2);
            m1 = vsha256su1q_u32(m1, m3, m0);
        }

        t = vaddq_u32(m2, vld1q_u32(sha256_k + i + 8));
        tmp = s0;
        s0 = vsha256hq_u32(s0, s1, t);
        s1 = vsha256h2q_u32(s1, tmp, t);
        if (i < 48) {
            m2 = vsha256su0q_u32(m2, m3);
            m2 = vsha256su1q_u32(m2, m0, m1);
        }

        t = vaddq_u32(m3, vld1q_u32(sha256_k + i + 12));
        tmp = s0;
        s0 = vsha256hq_u32(s0, s1, t);
        s1 = vsha256h2q_u32(s1, tmp, t);
        if (i < 48) {
            m3 = vsha256su0q_u32(m3, m0);
            m3 = vsha256su1q_u32(m3, m1, m2);
        }
    }

    s0 = vaddq_u32(s0, s0_save);
    s1 = vaddq_u32(s1, s1_save);
    vst1q_u32(state, s0);
    vst1q_u32(state + 4, s1);
}
#endif

typedef void (*compress_fn)(uint32_t *, const uint8_t *);

static compress_fn select_compressor(cleft_hash_alg alg) {
#if CLEFT_ARM_RUNTIME
    unsigned long caps = getauxval(AT_HWCAP);
    if (alg == CLEFT_HASH_SHA256) {
        return (caps & HWCAP_SHA2) != 0 ? sha256_compress_arm : sha256_compress_scalar;
    }
    return (caps & HWCAP_SHA1) != 0 ? sha1_compress_arm : sha1_compress_plain;
#elif CLEFT_HAS_ARM_CRYPTO
    return alg == CLEFT_HASH_SHA256 ? sha256_compress_arm : sha1_compress_arm;
#elif CLEFT_HAS_X86_SHA
    return alg == CLEFT_HASH_SHA256 ? sha256_compress_scalar : sha1_compress_x86;
#else
    return alg == CLEFT_HASH_SHA256 ? sha256_compress_scalar : sha1_compress_plain;
#endif
}

static void hash_blocks(cleft_hash_ctx *ctx, const uint8_t *p, size_t count) {
    compress_fn compress = select_compressor(ctx->alg);
    while (count != 0) {
        if (ctx->detect_collision) {
            uint32_t w[80];
            sha1_state5 mid_states[SHA1_DC_STEP_SLOTS];
            sha1_compress_scalar(ctx->state, p, w, mid_states);
            if (sha1_dc_check_block(ctx->state, w, mid_states)) {
                ctx->collision_found = true;
            }
        } else {
            compress(ctx->state, p);
        }
        p += 64;
        count--;
    }
}

void cleft_hash_init(cleft_hash_ctx *ctx, cleft_hash_alg alg, bool detect_collision) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->alg = alg;
    ctx->detect_collision = detect_collision && alg == CLEFT_HASH_SHA1;
    if (alg == CLEFT_HASH_SHA256) {
        ctx->state[0] = 0x6a09e667u;
        ctx->state[1] = 0xbb67ae85u;
        ctx->state[2] = 0x3c6ef372u;
        ctx->state[3] = 0xa54ff53au;
        ctx->state[4] = 0x510e527fu;
        ctx->state[5] = 0x9b05688cu;
        ctx->state[6] = 0x1f83d9abu;
        ctx->state[7] = 0x5be0cd19u;
    } else {
        ctx->state[0] = 0x67452301u;
        ctx->state[1] = 0xefcdab89u;
        ctx->state[2] = 0x98badcfeu;
        ctx->state[3] = 0x10325476u;
        ctx->state[4] = 0xc3d2e1f0u;
    }
}

void cleft_hash_update(cleft_hash_ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    ctx->total_len += (uint64_t)len;
    if (ctx->buf_len > 0) {
        size_t take = 64 - ctx->buf_len;
        if (take > len) {
            take = len;
        }
        memcpy(ctx->buf + ctx->buf_len, p, take);
        ctx->buf_len += take;
        p += take;
        len -= take;
        if (ctx->buf_len == 64) {
            hash_blocks(ctx, ctx->buf, 1);
            ctx->buf_len = 0;
        }
    }
    if (len >= 64) {
        size_t blocks = len / 64;
        hash_blocks(ctx, p, blocks);
        p += blocks * 64;
        len -= blocks * 64;
    }
    if (len > 0) {
        memcpy(ctx->buf, p, len);
        ctx->buf_len = len;
    }
}

int cleft_hash_final(cleft_hash_ctx *ctx, cleft_oid *out) {
    uint64_t total_bits = ctx->total_len * 8u;
    uint8_t pad[64];
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80u;
    size_t pad_len = ctx->buf_len < 56 ? (56 - ctx->buf_len) : (120 - ctx->buf_len);
    cleft_hash_update(ctx, pad, pad_len);
    uint8_t len_be[8];
    cleft_put_be64(len_be, total_bits);
    cleft_hash_update(ctx, len_be, 8);

    memset(out, 0, sizeof(*out));
    size_t words = ctx->alg == CLEFT_HASH_SHA256 ? 8 : 5;
    out->len = (uint8_t)(words * 4);
    for (size_t i = 0; i < words; i++) {
        cleft_put_be32(out->bytes + i * 4, ctx->state[i]);
    }
    return ctx->collision_found ? CLEFT_ERR_FORMAT : CLEFT_OK;
}

int cleft_hash_buffer(cleft_hash_alg alg, const void *data, size_t len, cleft_oid *out) {
    cleft_hash_ctx ctx;
    cleft_hash_init(&ctx, alg, false);
    cleft_hash_update(&ctx, data, len);
    return cleft_hash_final(&ctx, out);
}

int cleft_hash_git_object(cleft_hash_alg alg, const char *type, const void *data, size_t len, bool detect_collision, cleft_oid *out) {
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "%s %zu", type, len);
    if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) {
        return CLEFT_ERR_FORMAT;
    }
    cleft_hash_ctx ctx;
    cleft_hash_init(&ctx, alg, detect_collision);
    cleft_hash_update(&ctx, hdr, (size_t)hlen + 1);
    if (len > 0) {
        cleft_hash_update(&ctx, data, len);
    }
    return cleft_hash_final(&ctx, out);
}

int cleft_hash_file_as_blob(cleft_hash_alg alg, int fd, uint64_t size, bool detect_collision, cleft_oid *out) {
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "blob %llu", (unsigned long long)size);
    if (hlen < 0 || (size_t)hlen >= sizeof(hdr)) {
        return CLEFT_ERR_FORMAT;
    }
    cleft_hash_ctx ctx;
    cleft_hash_init(&ctx, alg, detect_collision);
    cleft_hash_update(&ctx, hdr, (size_t)hlen + 1);
    uint8_t buf[65536];
    uint64_t seen = 0;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return CLEFT_ERR_IO;
        }
        if (r == 0) {
            break;
        }
        cleft_hash_update(&ctx, buf, (size_t)r);
        seen += (uint64_t)r;
    }
    if (seen != size) {
        return CLEFT_ERR_FORMAT;
    }
    return cleft_hash_final(&ctx, out);
}
