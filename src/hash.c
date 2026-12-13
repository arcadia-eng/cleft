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
#define SHA1_DC_FIRST_A (SHA1_DC_MIN_STEP - 4)
#define SHA1_DC_LAST_A ((SHA1_DC_MAX_STEP + 3) & ~3)

typedef struct {
    uint32_t w[80];
    uint32_t a_desc[SHA1_DC_LAST_A - SHA1_DC_FIRST_A + 4];
} sha1_dc_trace;

static const uint32_t k_sha1[4] = {
    0x5a827999u, 0x6ed9eba1u, 0x8f1bbcdcu, 0xca62c1d6u
};

static __attribute__((noinline)) uint32_t sha1_fk(int i, uint32_t b, uint32_t c, uint32_t d) {
    int r = i / 20;
    uint32_t f = r == 0 ? (d ^ (b & (c ^ d)))
        : (r == 2 ? ((b & c) | (d & (b | c))) : (b ^ c ^ d));
    return f + k_sha1[r];
}

static __attribute__((noinline)) void sha1_fwd_rounds(
    uint32_t st[5],
    const uint32_t w[80],
    const uint32_t dm[80],
    int start_i,
    sha1_dc_trace *trace
) {
    uint32_t a = st[0];
    uint32_t b = st[1];
    uint32_t c = st[2];
    uint32_t d = st[3];
    uint32_t e = st[4];
    for (int i = start_i; i < 80; i++) {
        if (trace != NULL && i >= SHA1_DC_FIRST_A && i <= SHA1_DC_LAST_A) {
            trace->a_desc[SHA1_DC_LAST_A - i] = a;
        }
        uint32_t wi = dm != NULL ? (w[i] ^ dm[i]) : w[i];
        uint32_t tmp = rotl32(a, 5) + sha1_fk(i, b, c, d) + e + wi;
        e = d;
        d = c;
        c = rotl32(b, 30);
        b = a;
        a = tmp;
    }
    st[0] = a;
    st[1] = b;
    st[2] = c;
    st[3] = d;
    st[4] = e;
}

static void sha1_compress_scalar(
    uint32_t state[5],
    const uint8_t block[64],
    sha1_dc_trace *trace
) {
    uint32_t w_local[80];
    uint32_t *w = trace != NULL ? trace->w : w_local;
    for (int i = 0; i < 16; i++) {
        w[i] = cleft_get_be32(block + (size_t)i * 4);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t st[5];
    memcpy(st, state, sizeof(st));
    sha1_fwd_rounds(st, w, NULL, 0, trace);
    for (int i = 0; i < 5; i++) {
        state[i] += st[i];
    }
}

static bool sha1_check_dv_pair(
    const uint32_t orig_out[5],
    const uint32_t st_t[5],
    const uint32_t w[80],
    int step_t,
    const uint32_t dm[80]
) {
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
        uint32_t ne = a2 - rotl32(na, 5) - sha1_fk(i, nb, nc, nd) - (w[i] ^ dm[i]);
        a2 = na;
        b2 = nb;
        c2 = nc;
        d2 = nd;
        e2 = ne;
    }
    uint32_t ihv2[5] = {a2, b2, c2, d2, e2};
    uint32_t fwd[5];
    memcpy(fwd, st_t, sizeof(fwd));
    sha1_fwd_rounds(fwd, w, dm, step_t, NULL);
    for (int i = 0; i < 5; i++) {
        if (ihv2[i] + fwd[i] != orig_out[i]) {
            return false;
        }
    }
    return true;
}

static const uint32_t sha1_dm_i_0[90] = {
    0x04000010u, 0xe8000000u, 0x0800000cu, 0x18000000u, 0xb800000au, 0xc8000010u,
    0x2c000010u, 0xf4000014u, 0xb4000008u, 0x08000000u, 0x9800000cu, 0xd8000010u,
    0x08000010u, 0xb8000010u, 0x98000000u, 0x60000000u, 0x00000008u, 0xc0000000u,
    0x90000014u, 0x10000010u, 0xb8000014u, 0x28000000u, 0x20000010u, 0x48000000u,
    0x08000018u, 0x60000000u, 0x90000010u, 0xf0000010u, 0x90000008u, 0xc0000000u,
    0x90000010u, 0xf0000010u, 0xb0000008u, 0x40000000u, 0x90000000u, 0xf0000010u,
    0x90000018u, 0x60000000u, 0x90000010u, 0x90000010u, 0x90000000u, 0x80000000u,
    0x00000010u, 0xa0000000u, 0x20000000u, 0xa0000000u, 0x20000010u, 0x00000000u,
    0x20000010u, 0x20000000u, 0x00000010u, 0x20000000u, 0x00000010u, 0xa0000000u,
    0x00000000u, 0x20000000u, 0x20000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000001u, 0x00000020u, 0x00000001u, 0x40000002u, 0x40000040u,
    0x40000002u, 0x80000004u, 0x80000080u, 0x80000006u, 0x00000049u, 0x00000103u,
    0x80000009u, 0x80000012u, 0x80000202u, 0x00000018u, 0x00000164u, 0x00000408u,
    0x800000e6u, 0x8000004cu, 0x00000803u, 0x80000161u, 0x80000599u, 0x00001032u
};

static const uint32_t sha1_dm_i_2[84] = {
    0x20000030u, 0x60000000u, 0xe000002au, 0x20000043u, 0xb0000040u, 0xd0000053u,
    0xd0000022u, 0x20000000u, 0x60000032u, 0x60000043u, 0x20000040u, 0xe0000042u,
    0x60000002u, 0x80000001u, 0x00000020u, 0x00000003u, 0x40000052u, 0x40000040u,
    0xe0000052u, 0xa0000000u, 0x80000040u, 0x20000001u, 0x20000060u, 0x80000001u,
    0x40000042u, 0xc0000043u, 0x40000022u, 0x00000003u, 0x40000042u, 0xc0000043u,
    0xc0000022u, 0x00000001u, 0x40000002u, 0xc0000043u, 0x40000062u, 0x80000001u,
    0x40000042u, 0x40000042u, 0x40000002u, 0x00000002u, 0x00000040u, 0x80000002u,
    0x80000000u, 0x80000002u, 0x80000040u, 0x00000000u, 0x80000040u, 0x80000000u,
    0x00000040u, 0x80000000u, 0x00000040u, 0x80000002u, 0x00000000u, 0x80000000u,
    0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000004u,
    0x00000080u, 0x00000004u, 0x00000009u, 0x00000101u, 0x00000009u, 0x00000012u,
    0x00000202u, 0x0000001au, 0x00000124u, 0x0000040cu, 0x00000026u, 0x0000004au,
    0x0000080au, 0x00000060u, 0x00000590u, 0x00001020u, 0x0000039au, 0x00000132u
};

static const uint32_t sha1_dm_ii_0[93] = {
    0x2400001cu, 0x26000014u, 0x2600001au, 0x00000010u, 0x0400001cu, 0xcc000014u,
    0x0c000002u, 0xc0000010u, 0xb400001cu, 0x3c000004u, 0xbc00001au, 0x20000010u,
    0x2400001cu, 0xec000014u, 0x0c000002u, 0xc0000010u, 0xb400001cu, 0x2c000004u,
    0xbc000018u, 0xb0000010u, 0x0000000cu, 0xb8000010u, 0x08000018u, 0x78000010u,
    0x08000014u, 0x70000010u, 0xb800001cu, 0xe8000000u, 0xb0000004u, 0x58000010u,
    0xb000000cu, 0x48000000u, 0xb0000000u, 0xb8000010u, 0x98000010u, 0xa0000000u,
    0x00000000u, 0x00000000u, 0x20000000u, 0x80000000u, 0x00000010u, 0x00000000u,
    0x20000010u, 0x20000000u, 0x00000010u, 0x60000000u, 0x00000018u, 0xe0000000u,
    0x90000000u, 0x30000010u, 0xb0000000u, 0x20000000u, 0x20000000u, 0xa0000000u,
    0x00000010u, 0x80000000u, 0x20000000u, 0x20000000u, 0x20000000u, 0x80000000u,
    0x00000010u, 0x00000000u, 0x20000010u, 0xa0000000u, 0x00000000u, 0x20000000u,
    0x20000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000001u, 0x00000020u, 0x00000001u, 0x40000002u, 0x40000041u,
    0x40000022u, 0x80000005u, 0xc0000082u, 0xc0000046u, 0x4000004bu, 0x80000107u,
    0x00000089u, 0x00000014u, 0x8000024bu, 0x0000011bu, 0x8000016du, 0x8000041au,
    0x000002e4u, 0x80000054u, 0x00000967u
};

static const uint32_t sha1_dm_ii_2[85] = {
    0x00000043u, 0xd0000072u, 0xf0000010u, 0xf000006au, 0x80000040u, 0x90000070u,
    0xb0000053u, 0x30000008u, 0x00000043u, 0xd0000072u, 0xb0000010u, 0xf0000062u,
    0xc0000042u, 0x00000030u, 0xe0000042u, 0x20000060u, 0xe0000041u, 0x20000050u,
    0xc0000041u, 0xe0000072u, 0xa0000003u, 0xc0000012u, 0x60000041u, 0xc0000032u,
    0x20000001u, 0xc0000002u, 0xe0000042u, 0x60000042u, 0x80000002u, 0x00000000u,
    0x00000000u, 0x80000000u, 0x00000002u, 0x00000040u, 0x00000000u, 0x80000040u,
    0x80000000u, 0x00000040u, 0x80000001u, 0x00000060u, 0x80000003u, 0x40000002u,
    0xc0000040u, 0xc0000002u, 0x80000000u, 0x80000000u, 0x80000002u, 0x00000040u,
    0x00000002u, 0x80000000u, 0x80000000u, 0x80000000u, 0x00000002u, 0x00000040u,
    0x00000000u, 0x80000040u, 0x80000002u, 0x00000000u, 0x80000000u, 0x80000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000004u, 0x00000080u, 0x00000004u, 0x00000009u, 0x00000105u, 0x00000089u,
    0x00000016u, 0x0000020bu, 0x0000011bu, 0x0000012du, 0x0000041eu, 0x00000224u,
    0x00000050u, 0x0000092eu, 0x0000046cu, 0x000005b6u, 0x0000106au, 0x00000b90u,
    0x00000152u
};

enum {
    SHA1_DC_K_BASE = 42,
    SHA1_DC_K_COUNT = 17,
    SHA1_DC_I_0 = 0,
    SHA1_DC_I_2 = SHA1_DC_K_COUNT,
    SHA1_DC_II_0 = 2 * SHA1_DC_K_COUNT,
    SHA1_DC_II_2 = 3 * SHA1_DC_K_COUNT
};

uint64_t cleft_sha1_dc_mask(const uint32_t w[80]);
const uint32_t *cleft_sha1_dc_schedule(int candidate, int *step);

uint64_t cleft_sha1_dc_mask(const uint32_t w[80]) {
    uint32_t x[25];
    for (int t = 57; t < 77; t++) {
        x[t - 57] = w[t] ^ (w[t + 1] >> 5);
    }
    for (int t = 77; t <= 81; t++) {
        x[t - 57] = UINT32_MAX;
    }

    uint64_t mask = 0;
    for (int i = SHA1_DC_K_COUNT - 1; i >= 0; i--) {
        uint32_t common = x[i] & (x[i + 3] >> 1) & (x[i + 6] >> 2) & (x[i + 8] >> 1);
        uint32_t type_ii = common & x[i + 4] & (x[i + 7] >> 1);
        mask = (mask << 1)
            | ((uint64_t)(common & 1u) << SHA1_DC_I_0)
            | ((uint64_t)(common & 4u) << (SHA1_DC_I_2 - 2))
            | ((uint64_t)(type_ii & 1u) << SHA1_DC_II_0)
            | ((uint64_t)(type_ii & 4u) << (SHA1_DC_II_2 - 2));
    }
    return mask & ((UINT64_C(0x7ff) << SHA1_DC_I_0)
                 | (UINT64_C(0x1f0) << SHA1_DC_I_2)
                 | (UINT64_C(0x1fff8) << SHA1_DC_II_0)
                 | (UINT64_C(0x390) << SHA1_DC_II_2));
}

const uint32_t *cleft_sha1_dc_schedule(int candidate, int *step) {
    int k = SHA1_DC_K_BASE + candidate % SHA1_DC_K_COUNT;
    *step = k + (candidate < SHA1_DC_II_0 ? 10 : 12);
    if (candidate < SHA1_DC_I_2) {
        return sha1_dm_i_0 + (52 - k);
    }
    if (candidate < SHA1_DC_II_0) {
        return sha1_dm_i_2 + (50 - k);
    }
    if (candidate < SHA1_DC_II_2) {
        return sha1_dm_ii_0 + (58 - k);
    }
    return sha1_dm_ii_2 + (51 - k);
}

static bool sha1_dc_check_block(
    const uint32_t ihv_out[5],
    const sha1_dc_trace *trace
) {
    uint64_t mask = cleft_sha1_dc_mask(trace->w);
    while (mask != 0) {
        int candidate = __builtin_ctzll(mask);
        mask &= mask - 1;
        int step;
        const uint32_t *dm = cleft_sha1_dc_schedule(candidate, &step);
        const uint32_t *a = trace->a_desc + (SHA1_DC_LAST_A - step);
        uint32_t mid[5] = {a[0], a[1], rotr32(a[2], 2), rotr32(a[3], 2), rotr32(a[4], 2)};
        if (sha1_check_dv_pair(ihv_out, mid, trace->w, step, dm)) {
            return true;
        }
    }
    return false;
}

bool cleft_sha1_dc_scalar(uint32_t state[5], const uint8_t block[64]);

bool cleft_sha1_dc_scalar(uint32_t state[5], const uint8_t block[64]) {
    sha1_dc_trace trace;
    sha1_compress_scalar(state, block, &trace);
    return sha1_dc_check_block(state, &trace);
}

#if CLEFT_HAS_ARM_CRYPTO
static CLEFT_SHA_TARGET inline __attribute__((always_inline)) void sha1_rounds_arm(
    uint32_t state[5], const uint8_t block[64], sha1_dc_trace *trace
) {
    uint32x4_t abcd = vld1q_u32(state);
    uint32_t e0 = state[4];
    uint32x4_t abcd_saved = abcd;
    uint32_t e0_saved = e0;

    uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block)));
    uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16)));
    uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 32)));
    uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 48)));

    for (int r = 0; r < 20; r++) {
        if (trace != NULL) {
            int step = r * 4;
            vst1q_u32(trace->w + step, m0);
            if (step >= SHA1_DC_FIRST_A && step <= SHA1_DC_LAST_A) {
                uint32x2_t cd = vget_high_u32(abcd);
                uint32x2_t prev_a = vsri_n_u32(vshl_n_u32(cd, 2), cd, 30);
                uint32x4_t past = vcombine_u32(vget_low_u32(abcd), prev_a);
                vst1q_u32(trace->a_desc + (SHA1_DC_LAST_A - step), past);
            }
        }
        uint32x4_t t = vaddq_u32(m0, vdupq_n_u32(k_sha1[r / 5]));
        uint32_t e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
        if (r < 5) {
            abcd = vsha1cq_u32(abcd, e0, t);
        } else if (r < 10 || r >= 15) {
            abcd = vsha1pq_u32(abcd, e0, t);
        } else {
            abcd = vsha1mq_u32(abcd, e0, t);
        }
        e0 = e1;
        uint32x4_t nm = vsha1su1q_u32(vsha1su0q_u32(m0, m1, m2), m3);
        m0 = m1;
        m1 = m2;
        m2 = m3;
        m3 = nm;
    }

    abcd = vaddq_u32(abcd, abcd_saved);
    e0 += e0_saved;
    vst1q_u32(state, abcd);
    state[4] = e0;
}

static CLEFT_SHA_TARGET void sha1_compress_arm(uint32_t state[5], const uint8_t block[64]) {
    sha1_rounds_arm(state, block, NULL);
}

static CLEFT_SHA_TARGET bool sha1_dc_arm(uint32_t state[5], const uint8_t block[64]) {
    sha1_dc_trace trace;
    sha1_rounds_arm(state, block, &trace);
    return sha1_dc_check_block(state, &trace);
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
    sha1_compress_scalar(state, block, NULL);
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

    for (int i = 0; i < 64; i += 4) {
        uint32x4_t t = vaddq_u32(m0, vld1q_u32(sha256_k + i));
        uint32x4_t tmp = s0;
        s0 = vsha256hq_u32(s0, s1, t);
        s1 = vsha256h2q_u32(s1, tmp, t);
        uint32x4_t nm = vsha256su1q_u32(vsha256su0q_u32(m0, m1), m2, m3);
        m0 = m1;
        m1 = m2;
        m2 = m3;
        m3 = nm;
    }

    s0 = vaddq_u32(s0, s0_save);
    s1 = vaddq_u32(s1, s1_save);
    vst1q_u32(state, s0);
    vst1q_u32(state + 4, s1);
}
#endif

#if CLEFT_ARM_RUNTIME
typedef void (*compress_fn)(uint32_t *, const uint8_t *);

static compress_fn select_compressor(cleft_hash_alg alg) {
    unsigned long caps = getauxval(AT_HWCAP);
    if (alg == CLEFT_HASH_SHA256) {
        return (caps & HWCAP_SHA2) != 0 ? sha256_compress_arm : sha256_compress_scalar;
    }
    return (caps & HWCAP_SHA1) != 0 ? sha1_compress_arm : sha1_compress_plain;
}
#endif

static void hash_blocks(cleft_hash_ctx *ctx, const uint8_t *p, size_t count) {
#if CLEFT_ARM_RUNTIME
    compress_fn compress = select_compressor(ctx->alg);
#endif
    while (count != 0) {
        if (ctx->detect_collision) {
#if CLEFT_ARM_RUNTIME
            bool found = compress == sha1_compress_arm
                ? sha1_dc_arm(ctx->state, p)
                : cleft_sha1_dc_scalar(ctx->state, p);
#elif CLEFT_HAS_ARM_CRYPTO
            bool found = sha1_dc_arm(ctx->state, p);
#else
            bool found = cleft_sha1_dc_scalar(ctx->state, p);
#endif
            if (found) {
                ctx->collision_found = true;
            }
        } else {
#if CLEFT_ARM_RUNTIME
            compress(ctx->state, p);
#elif CLEFT_HAS_ARM_CRYPTO
            if (ctx->alg == CLEFT_HASH_SHA256) {
                sha256_compress_arm(ctx->state, p);
            } else {
                sha1_compress_arm(ctx->state, p);
            }
#elif CLEFT_HAS_X86_SHA
            if (ctx->alg == CLEFT_HASH_SHA256) {
                sha256_compress_scalar(ctx->state, p);
            } else {
                sha1_compress_x86(ctx->state, p);
            }
#else
            if (ctx->alg == CLEFT_HASH_SHA256) {
                sha256_compress_scalar(ctx->state, p);
            } else {
                sha1_compress_plain(ctx->state, p);
            }
#endif
        }
        p += 64;
        count--;
    }
}

void cleft_hash_init(cleft_hash_ctx *ctx, cleft_hash_alg alg, bool detect_collision) {
    static const uint32_t k_iv[13] = {
        0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u,
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    memset(ctx, 0, sizeof(*ctx));
    ctx->alg = alg;
    ctx->detect_collision = detect_collision && alg == CLEFT_HASH_SHA1;
    bool s256 = alg == CLEFT_HASH_SHA256;
    memcpy(ctx->state, k_iv + (s256 ? 5 : 0), (s256 ? 8u : 5u) * sizeof(uint32_t));
}

void cleft_hash_update(cleft_hash_ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    ctx->total_len += (uint64_t)len;
    while (len > 0) {
        if (ctx->buf_len == 0 && len >= 64) {
            size_t blocks = len / 64;
            hash_blocks(ctx, p, blocks);
            p += blocks * 64;
            len -= blocks * 64;
            continue;
        }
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
}

int cleft_hash_final(cleft_hash_ctx *ctx, cleft_oid *out) {
    uint64_t total_bits = ctx->total_len * 8u;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56) {
        if (ctx->buf_len < 64) {
            memset(ctx->buf + ctx->buf_len, 0, 64 - ctx->buf_len);
        }
        hash_blocks(ctx, ctx->buf, 1);
        ctx->buf_len = 0;
    }
    if (ctx->buf_len < 56) {
        memset(ctx->buf + ctx->buf_len, 0, 56 - ctx->buf_len);
    }
    cleft_put_be64(ctx->buf + 56, total_bits);
    hash_blocks(ctx, ctx->buf, 1);

    memset(out, 0, sizeof(*out));
    size_t words = ctx->alg == CLEFT_HASH_SHA256 ? 8 : 5;
    out->len = (uint8_t)(words * 4);
    for (size_t i = 0; i < words; i++) {
        cleft_put_be32(out->bytes + i * 4, ctx->state[i]);
    }
    return ctx->collision_found ? CLEFT_ERR_FORMAT : CLEFT_OK;
}

static __attribute__((noinline)) int hash_init_git_hdr(cleft_hash_ctx *ctx, cleft_hash_alg alg, const char *type, uint64_t size, bool detect_collision) {
    cleft_hash_init(ctx, alg, detect_collision);
    int hlen = snprintf((char *)ctx->buf, sizeof(ctx->buf), "%s %llu", type, (unsigned long long)size);
    if (hlen < 0 || (size_t)hlen >= sizeof(ctx->buf)) {
        return CLEFT_ERR_FORMAT;
    }
    ctx->buf_len = (size_t)hlen + 1;
    ctx->total_len = ctx->buf_len;
    if (ctx->buf_len == 64) {
        hash_blocks(ctx, ctx->buf, 1);
        ctx->buf_len = 0;
    }
    return CLEFT_OK;
}

static __attribute__((noinline)) int hash_one_shot(cleft_hash_alg alg, const char *type, const void *data, size_t len, bool detect_collision, cleft_oid *out) {
    cleft_hash_ctx ctx;
    if (type != NULL) {
        int rc = hash_init_git_hdr(&ctx, alg, type, (uint64_t)len, detect_collision);
        if (rc != CLEFT_OK) {
            return rc;
        }
    } else {
        cleft_hash_init(&ctx, alg, false);
    }
    if (len > 0) {
        cleft_hash_update(&ctx, data, len);
    }
    return cleft_hash_final(&ctx, out);
}

int cleft_hash_buffer(cleft_hash_alg alg, const void *data, size_t len, cleft_oid *out) {
    return hash_one_shot(alg, NULL, data, len, false, out);
}

int cleft_hash_git_object(cleft_hash_alg alg, const char *type, const void *data, size_t len, bool detect_collision, cleft_oid *out) {
    return hash_one_shot(alg, type, data, len, detect_collision, out);
}

int cleft_hash_file_as_blob(cleft_hash_alg alg, int fd, uint64_t size, bool detect_collision, cleft_oid *out) {
    cleft_hash_ctx ctx;
    int rc = hash_init_git_hdr(&ctx, alg, "blob", size, detect_collision);
    if (rc != CLEFT_OK) {
        return rc;
    }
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
