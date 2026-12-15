#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "gc.h"
#include "dedupe.h"
#include "hash.h"
#include "inflate.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__clang__)
#define CLEFT_GC_COLD __attribute__((minsize))
#define CLEFT_GC_AI __attribute__((always_inline, minsize)) inline
#else
#define CLEFT_GC_COLD
#define CLEFT_GC_AI inline
#endif

typedef struct {
    uint64_t stats[6];
    char head[CLEFT_OID_MAX_HEXSZ + 1];
    char base[CLEFT_OID_MAX_HEXSZ + 1];
    char branch[256];
} wt_common;

typedef struct {
    int64_t created_epoch;
    wt_common c;
    bool has[4];
    char created_at[32];
    char manifest_sha256[CLEFT_OID_MAX_HEXSZ + 1];
    char id[256];
    char main_ref[256];
    char original_path[CLEFT_PATH_MAX];
} attic_meta;

typedef struct {
    int64_t last_mtime;
    wt_common c;
    uint8_t sar[3];
    bool locked;
    bool dir_exists;
    char admin_name[256];
    char attic_id[256];
    char path[CLEFT_PATH_MAX];
    char admin_dir[CLEFT_PATH_MAX];
    bool nested_checkout;
    bool incomplete_scan;
} gc_wt_entry;

typedef struct {
    cleft_gc_opts opts;
    bool ok_flag;
    bool detached;
    bool applied[2];
    bool bundle_applied;
    uint64_t cnt[7];
    uint64_t untracked_restored;
    char main_ref[256];
} gc_ws_head;

typedef struct {
    cleft_buf b[3];
    uint8_t *mraw;
    size_t mlen;
    cleft_add_opts aopts;
    struct stat st;
    cleft_oid oid;
    char main_oid[CLEFT_OID_MAX_HEXSZ + 1];
    char hex[CLEFT_OID_MAX_HEXSZ + 1];
} gc_ws_rt;

#define GC_STRTAB_LEN 2011u
enum {
    OFF_KSTR = 0u,
    OFF_UNTRACKED = 203u,
    OFF_LOCKED = 261u,
    OFF_ARTS = 767u,
    OFF_UNTRACKED_LIST = 810u,
    OFF_MANIFEST = 825u,
    OFF_META_JSON = 841u,
    OFF_OPS = 851u,
    OFF_HEAD = 857u,
    OFF_WL = 941u,
    OFF_CANDS = 1036u,
    OFF_GIT = 1130u,
    OFF_DASHDASH = 1514u,
    OFF_CACHED = 1681u,
    OFF_ORIG_HEAD = 1690u,
    OFF_ATTIC_DIR = 1715u,
    OFF_REFS_HEADS = 1727u,
    OFF_JSON_ATTIC = 1738u,
    OFF_JSON_ID = 1762u,
    OFF_JSON_WT = 1779u,
    OFF_JSON_SNAPS = 1794u,
    OFF_JSON_DROPPED = 1809u,
    OFF_JSON_END = 1827u,
    OFF_JSON_ESC = 1831u,
    OFF_ERR_ATTIC = 1847u,
    OFF_F_ELAPSED = 1860u,
    OFF_F_RESTORED = 1882u,
    OFF_F_ISO = 1901u,
    OFF_F_ALIST = 1920u,
    OFF_F_WT = 1935u,
    OFF_F_DROPPED = 1947u,
    OFF_F_TMP = 1959u,
    OFF_F_LLU = 1974u,
    OFF_F_KV = 1970u,
    OFF_F_MAN = 1979u,
    OFF_F_JKEY = 1988u,
    OFF_F_DOTS = 1996u,
    OFF_F_GC = 2003u,
    OFF_F_SEQ = 2007u
};
#if defined(__APPLE__) && defined(__aarch64__)
__attribute__((section("__DATA_CONST,__const")))
#endif
static const uint8_t k_zstr[1134] = {
    120u, 218u, 141u, 84u, 91u, 111u, 27u, 69u, 20u, 62u, 110u, 226u, 164u, 164u, 173u, 132u,
    212u, 134u, 210u, 98u, 82u, 199u, 116u, 185u, 41u, 179u, 134u, 160u, 16u, 20u, 136u, 68u,
    46u, 86u, 83u, 65u, 69u, 229u, 4u, 80u, 129u, 106u, 53u, 222u, 157u, 181u, 7u, 239u,
    206u, 110u, 103u, 102u, 115u, 1u, 241u, 0u, 15u, 126u, 231u, 47u, 240u, 147u, 224u, 15u,
    113u, 230u, 178u, 27u, 55u, 229u, 1u, 41u, 206u, 158u, 251u, 153u, 243u, 157u, 203u, 176u,
    247u, 101u, 103u, 25u, 142u, 247u, 255u, 186u, 241u, 251u, 194u, 159u, 203u, 195u, 205u, 25u,
    44u, 181u, 102u, 173u, 165u, 107u, 179u, 107u, 75u, 11u, 237u, 206u, 106u, 39u, 232u, 108u,
    117u, 246u, 214u, 142u, 191u, 24u, 118u, 140u, 197u, 98u, 231u, 78u, 231u, 33u, 74u, 208u,
    202u, 90u, 44u, 195u, 112u, 163u, 221u, 106u, 195u, 42u, 204u, 224u, 143u, 118u, 237u, 55u,
    91u, 88u, 90u, 156u, 45u, 182u, 91u, 127u, 111u, 255u, 243u, 125u, 111u, 189u, 117u, 111u,
    181u, 21u, 180u, 182u, 90u, 131u, 214u, 82u, 187u, 11u, 123u, 0u, 45u, 120u, 29u, 32u,
    184u, 189u, 216u, 190u, 179u, 250u, 198u, 221u, 235u, 55u, 110u, 222u, 122u, 243u, 222u, 253u,
    183u, 58u, 111u, 47u, 175u, 61u, 232u, 174u, 247u, 222u, 121u, 120u, 31u, 130u, 197u, 246u,
    187u, 239u, 189u, 255u, 193u, 135u, 112u, 123u, 157u, 108u, 175u, 61u, 232u, 220u, 221u, 216u,
    254u, 156u, 39u, 16u, 75u, 70u, 53u, 75u, 34u, 170u, 27u, 146u, 149u, 69u, 60u, 129u,
    66u, 242u, 49u, 23u, 52u, 139u, 74u, 170u, 39u, 48u, 146u, 84u, 160u, 112u, 194u, 104u,
    2u, 35u, 170u, 24u, 228u, 148u, 139u, 72u, 178u, 20u, 18u, 46u, 245u, 69u, 148u, 242u,
    140u, 41u, 80u, 154u, 142u, 49u, 128u, 99u, 42u, 113u, 133u, 213u, 146u, 198u, 211u, 57u,
    62u, 103u, 210u, 168u, 227u, 34u, 207u, 185u, 86u, 24u, 72u, 77u, 163u, 209u, 133u, 70u,
    221u, 132u, 170u, 200u, 59u, 99u, 118u, 147u, 23u, 5u, 77u, 188u, 75u, 209u, 168u, 18u,
    73u, 198u, 188u, 214u, 135u, 199u, 151u, 9u, 158u, 50u, 165u, 35u, 53u, 161u, 155u, 91u,
    159u, 2u, 77u, 114u, 124u, 170u, 160u, 57u, 51u, 239u, 211u, 149u, 2u, 26u, 107u, 94u,
    8u, 192u, 114u, 21u, 126u, 178u, 194u, 186u, 101u, 20u, 93u, 114u, 205u, 209u, 140u, 106u,
    205u, 227u, 8u, 193u, 41u, 166u, 144u, 200u, 139u, 72u, 86u, 194u, 201u, 160u, 200u, 18u,
    38u, 35u, 61u, 161u, 34u, 82u, 44u, 46u, 68u, 130u, 53u, 199u, 84u, 8u, 244u, 151u,
    44u, 47u, 78u, 241u, 235u, 156u, 107u, 78u, 77u, 121u, 89u, 226u, 155u, 125u, 146u, 154u,
    53u, 47u, 56u, 101u, 48u, 101u, 165u, 142u, 44u, 128u, 232u, 30u, 103u, 20u, 147u, 39u,
    30u, 2u, 139u, 122u, 194u, 52u, 141u, 39u, 198u, 207u, 85u, 78u, 203u, 50u, 227u, 200u,
    54u, 80u, 212u, 2u, 7u, 196u, 156u, 190u, 198u, 90u, 34u, 16u, 133u, 68u, 17u, 248u,
    148u, 230u, 5u, 48u, 230u, 186u, 126u, 81u, 92u, 73u, 201u, 132u, 142u, 206u, 10u, 57u,
    213u, 146u, 177u, 70u, 103u, 219u, 4u, 25u, 250u, 88u, 214u, 81u, 37u, 130u, 82u, 34u,
    28u, 116u, 132u, 186u, 156u, 43u, 197u, 197u, 216u, 20u, 0u, 130u, 157u, 213u, 192u, 232u,
    9u, 38u, 157u, 32u, 82u, 112u, 86u, 84u, 89u, 226u, 161u, 176u, 181u, 122u, 144u, 162u,
    148u, 98u, 236u, 90u, 239u, 144u, 117u, 176u, 121u, 69u, 3u, 70u, 51u, 37u, 126u, 204u,
    26u, 54u, 206u, 24u, 166u, 154u, 215u, 1u, 54u, 185u, 148u, 197u, 24u, 147u, 171u, 168u,
    40u, 231u, 231u, 75u, 164u, 25u, 143u, 237u, 132u, 153u, 24u, 170u, 26u, 229u, 69u, 82u,
    101u, 204u, 163u, 26u, 186u, 121u, 170u, 49u, 245u, 172u, 159u, 202u, 208u, 143u, 88u, 131u,
    104u, 152u, 113u, 165u, 155u, 25u, 11u, 253u, 140u, 229u, 216u, 168u, 240u, 103u, 51u, 77u,
    79u, 6u, 195u, 71u, 131u, 232u, 104u, 176u, 119u, 8u, 195u, 193u, 254u, 222u, 177u, 167u,
    15u, 142u, 6u, 195u, 225u, 179u, 232u, 233u, 227u, 131u, 175u, 106u, 229u, 119u, 131u, 225u,
    137u, 163u, 37u, 51u, 43u, 69u, 236u, 123u, 107u, 198u, 180u, 242u, 2u, 246u, 31u, 31u,
    15u, 14u, 78u, 162u, 175u, 191u, 121u, 4u, 88u, 95u, 194u, 206u, 67u, 219u, 11u, 227u,
    229u, 168u, 16u, 219u, 229u, 40u, 68u, 36u, 213u, 161u, 105u, 80u, 232u, 72u, 167u, 199u,
    182u, 95u, 82u, 253u, 75u, 202u, 26u, 98u, 189u, 194u, 171u, 241u, 128u, 224u, 54u, 171u,
    190u, 217u, 112u, 213u, 55u, 219u, 253u, 50u, 175u, 52u, 147u, 78u, 98u, 122u, 136u, 19u,
    218u, 119u, 7u, 98u, 206u, 244u, 21u, 133u, 245u, 177u, 21u, 162u, 193u, 41u, 41u, 169u,
    196u, 195u, 65u, 200u, 41u, 147u, 60u, 189u, 0u, 242u, 2u, 192u, 150u, 76u, 236u, 65u,
    177u, 38u, 22u, 92u, 66u, 226u, 2u, 241u, 6u, 63u, 213u, 224u, 237u, 161u, 105u, 133u,
    39u, 234u, 163u, 68u, 14u, 209u, 5u, 234u, 229u, 38u, 164u, 44u, 100u, 204u, 50u, 243u,
    44u, 242u, 11u, 144u, 138u, 102u, 25u, 10u, 249u, 88u, 224u, 30u, 144u, 166u, 249u, 106u,
    87u, 20u, 2u, 99u, 144u, 24u, 91u, 157u, 21u, 50u, 172u, 248u, 238u, 71u, 134u, 75u,
    120u, 154u, 134u, 162u, 40u, 177u, 36u, 126u, 62u, 39u, 202u, 5u, 150u, 39u, 120u, 252u,
    116u, 78u, 17u, 99u, 200u, 240u, 69u, 133u, 85u, 155u, 117u, 221u, 253u, 184u, 49u, 150u,
    152u, 223u, 172u, 27u, 154u, 25u, 30u, 243u, 139u, 130u, 216u, 60u, 142u, 212u, 236u, 92u,
    227u, 92u, 158u, 58u, 14u, 25u, 226u, 205u, 148u, 140u, 137u, 79u, 77u, 251u, 200u, 39u,
    74u, 215u, 252u, 8u, 249u, 111u, 63u, 65u, 217u, 8u, 207u, 178u, 68u, 252u, 72u, 90u,
    101u, 25u, 177u, 99u, 209u, 128u, 227u, 110u, 56u, 64u, 179u, 206u, 126u, 251u, 12u, 64u,
    175u, 200u, 82u, 43u, 118u, 147u, 54u, 23u, 246u, 108u, 194u, 177u, 141u, 37u, 141u, 25u,
    98u, 116u, 70u, 165u, 48u, 240u, 185u, 44u, 255u, 195u, 214u, 13u, 34u, 94u, 221u, 196u,
    116u, 152u, 140u, 174u, 10u, 136u, 59u, 106u, 54u, 245u, 21u, 13u, 152u, 214u, 187u, 131u,
    247u, 95u, 3u, 101u, 39u, 201u, 186u, 16u, 119u, 51u, 46u, 7u, 20u, 126u, 237u, 21u,
    211u, 222u, 142u, 150u, 21u, 219u, 232u, 185u, 83u, 130u, 203u, 222u, 219u, 121u, 73u, 206u,
    19u, 20u, 108u, 244u, 106u, 24u, 84u, 111u, 231u, 71u, 100u, 149u, 160u, 37u, 158u, 43u,
    237u, 217u, 68u, 22u, 230u, 66u, 59u, 159u, 223u, 86u, 224u, 57u, 254u, 122u, 63u, 245u,
    71u, 169u, 144u, 26u, 191u, 215u, 111u, 174u, 220u, 122u, 205u, 38u, 232u, 250u, 91u, 245u,
    124u, 163u, 135u, 205u, 46u, 21u, 94u, 154u, 28u, 99u, 4u, 225u, 102u, 138u, 46u, 67u,
    127u, 119u, 187u, 129u, 234u, 234u, 2u, 255u, 175u, 64u, 240u, 140u, 4u, 57u, 9u, 146u,
    147u, 224u, 104u, 39u, 120u, 178u, 19u, 28u, 255u, 0u, 168u, 52u, 127u, 225u, 103u, 202u,
    90u, 116u, 187u, 94u, 128u, 244u, 161u, 123u, 135u, 243u, 84u, 253u, 80u, 231u, 37u, 250u,
    2u, 242u, 187u, 65u, 150u, 85u, 214u, 53u, 182u, 202u, 184u, 23u, 96u, 94u, 20u, 132u,
    97u, 160u, 96u, 28u, 239u, 0u, 9u, 42u, 248u, 23u, 107u, 159u, 192u, 82u
};

typedef struct {
    uint16_t fd[55];
    uint16_t str_sz[5];
    uint8_t ki[36];
    uint8_t tbl[5];
    uint8_t pl[7];
    char str[GC_STRTAB_LEN];
} gc_zdata;

typedef struct {
    gc_ws_rt rt;
    gc_zdata z;
    gc_ws_head h;
    attic_meta m;
} gc_ws_lo;

typedef struct {
    gc_ws_lo lo;
    char _pad[2 * CLEFT_PATH_MAX - 1 - sizeof(gc_ws_lo)];
    cleft_repo repo;
    char p[9][CLEFT_PATH_MAX];
    const char *argv[24];
} gc_ws;

_Static_assert(offsetof(gc_wt_entry, admin_name) == 453 && offsetof(gc_wt_entry, path) == 965, "worktree JSON offsets");
_Static_assert(offsetof(gc_zdata, str) == 168u, "zdata hdr");
_Static_assert(sizeof(gc_zdata) >= 168u + GC_STRTAB_LEN, "zdata sz");
_Static_assert(offsetof(gc_ws_lo, m) - offsetof(gc_ws_lo, h) == sizeof(gc_ws_head), "hm adj");
_Static_assert(offsetof(gc_ws, repo.top_level) == 2 * CLEFT_PATH_MAX, "repo align");
_Static_assert(offsetof(gc_ws, p) == 5 * CLEFT_PATH_MAX, "p align");
_Static_assert(offsetof(gc_ws_lo, m.original_path) < 4096u, "res off");

enum {
    MF_S32 = 0,
    MF_S65 = 1,
    MF_S256 = 2,
    MF_S4096 = 3,
    MF_KSTR = 4,
    MF_BOOL = 5,
    MF_U64 = 6,
    MF_I64 = 7
};

enum {
    TBL_META = 0,
    TBL_WT = 1,
    TBL_GC = 2,
    TBL_RES = 3
};

#define ZS(w, off) ((w)->lo.z.str + (off))
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
#define GC_PF(w, off, ...) printf(ZS((w), (off)), __VA_ARGS__)
#define GC_SPF(dst, sz, w, off, ...) snprintf((dst), (sz), ZS((w), (off)), __VA_ARGS__)
#define GC_BF(b, w, off, ...) cleft_buf_appendf((b), ZS((w), (off)), __VA_ARGS__)

enum {
    S_LOCKED = 23,
    S_REMOVED = 31,
    S_ATTIC_RM = 32,
    S_EMPTY = 43,
    S_ACTIVE = 44,
    S_SKIP = 45,
    S_GIT_LOCKED = 46,
    S_CUR_WT = 47,
    S_GIT_LOCK_FILE = 48,
    S_LIVE_LOCK = 49,
    S_LIVE_PID = 50,
    S_PRUNABLE = 51,
    S_MISSING_DIR = 52,
    S_NEWER = 53,
    S_WOULD_RM = 54,
    S_KEPT = 55,
    S_RM_FAILED = 56,
    S_WOULD_ATTIC = 57,
    S_ATTIC_FAILED = 58,
    S_RECLAIMED = 59,
    S_UNMERGED = 60,
    S_DIRTY = 63,
    S_IN_PROG = 64,
    S_CONFLICT = 65,
    S_DIRTY_SUB = 66
};

enum {
    G_REVPARSE = 0,
    G_MB = 1,
    G_REVLIST = 2,
    G_BVER = 3,
    G_BUNB = 4,
    G_BR_DEL = 5,
    G_STATUS = 6,
    G_DIFF = 7,
    G_BCREATE = 8,
    G_WT_RM = 9,
    G_WT_RMF = 10,
    G_APPLY_I = 11,
    G_APPLY = 12
};

static CLEFT_GC_COLD const char *nul_nth(const char *s, size_t idx) {
    while (idx-- > 0) {
        s += strlen(s) + 1;
    }
    return s;
}

static CLEFT_GC_AI bool pjoin(char *out, const char *a, const char *b) {
    return cleft_path_join(out, CLEFT_PATH_MAX, a, b) == CLEFT_OK;
}

static CLEFT_GC_AI const char *art_path(gc_ws *w, const char *dir, int idx) {
    const char *rel = idx >= 0 ? nul_nth(ZS(w, OFF_ARTS), (size_t)idx) : w->p[6];
    return pjoin(w->p[4], dir, rel) ? rel : NULL;
}

static CLEFT_GC_COLD int hash_hex(gc_ws *w, const void *data, size_t len, char *hex_out) {
    int rc = cleft_hash_buffer(CLEFT_HASH_SHA256, data != NULL ? data : "", len, &w->lo.rt.oid);
    if (rc == CLEFT_OK) {
        cleft_oid_to_hex(&w->lo.rt.oid, hex_out);
    }
    return rc;
}

static CLEFT_GC_COLD void realpath_or_copy(const char *src, char *dst) {
    if (cleft_path_realpath(src, dst, CLEFT_PATH_MAX) != CLEFT_OK) {
        cleft_copy_cstr(dst, CLEFT_PATH_MAX, src);
    }
}

static CLEFT_GC_AI bool is_dir_st(gc_ws *w, const char *path, bool follow) {
    return (follow ? stat(path, &w->lo.rt.st) : lstat(path, &w->lo.rt.st)) == 0 && S_ISDIR(w->lo.rt.st.st_mode);
}

static CLEFT_GC_COLD const char *skip_ws(const char *p) {
    while (*p != '\0' && (unsigned char)*p <= ' ') {
        p++;
    }
    return p;
}

static CLEFT_GC_COLD const char *parse_u64(const char *s, uint64_t *val_out) {
    uint64_t v = 0;
    const char *p = s;
    for (; *p >= '0' && *p <= '9'; p++) {
        uint64_t d = (uint64_t)(unsigned char)(*p - '0');
        if (v > (UINT64_MAX - d) / UINT64_C(10)) {
            return NULL;
        }
        v = v * UINT64_C(10) + d;
    }
    if (p == s) {
        return NULL;
    }
    *val_out = v;
    return p;
}

static CLEFT_GC_COLD int emit_err(bool json_out, const char *msg, int code) {
    cleft_dedupe_emit_error(json_out, msg);
    return code;
}

static CLEFT_GC_AI gc_ws *ws_open(bool json_out, int *rc_out) {
    gc_ws *w = calloc(1, sizeof(*w));
    if (w == NULL) {
        *rc_out = emit_err(json_out, "out of memory", 1);
        return NULL;
    }
    if (cleft_zlib_inflate_into(k_zstr, sizeof(k_zstr), (uint8_t *)&w->lo.z, offsetof(gc_zdata, str) + GC_STRTAB_LEN, NULL, NULL) != CLEFT_OK ||
        cleft_repo_discover(NULL, &w->repo) != CLEFT_OK ||
        !pjoin(w->p[1], w->repo.common_dir, ZS(w, OFF_ATTIC_DIR))) {
        free(w);
        *rc_out = emit_err(json_out, "not a git repository", 128);
        return NULL;
    }
    return w;
}

static CLEFT_GC_COLD void free_ws(gc_ws *w) {
    for (int i = 0; i < 3; i++) {
        cleft_buf_free(&w->lo.rt.b[i]);
    }
    free(w);
}

static CLEFT_GC_COLD size_t unpack_argv(gc_ws *w, unsigned cid, size_t n) {
    for (const char *p = ZS(w, OFF_GIT);; p += strlen(p) + 1) {
        if (*p == '\0') {
            if (cid-- == 0u) {
                return n;
            }
            continue;
        }
        if (cid == 0u) {
            w->argv[n++] = p;
        }
    }
}

static CLEFT_GC_COLD int git_run(
    gc_ws *w,
    const char *dir,
    unsigned cid,
    const char *a1
) {
    const char **av = w->argv;
    size_t n = 0;
    const char *cwd = NULL;
    if (cid <= G_BR_DEL) {
        av[n++] = "--git-dir";
        av[n++] = dir != NULL ? dir : w->repo.common_dir;
    } else {
        cwd = dir != NULL ? dir : (w->repo.is_bare ? w->repo.common_dir : w->repo.top_level);
    }
    n = unpack_argv(w, cid, n);
    if (cid == G_REVPARSE) {
        snprintf(w->p[4], CLEFT_PATH_MAX, "%s^{commit}", a1);
        a1 = w->p[4];
    } else if (cid == G_MB || cid == G_BCREATE) {
        av[n++] = cid == G_MB ? w->lo.rt.main_oid : w->p[4];
    }
    if (a1 != NULL) {
        av[n++] = a1;
    }
    av[n] = NULL;
    if (cid <= G_REVLIST) {
        return cleft_run_git_trimmed(cwd, av, true, &w->lo.rt.b[0]) ? 0 : 1;
    }
    cleft_buf_reset(&w->lo.rt.b[0]);
    return cleft_run_git_capture(cwd, av, true, &w->lo.rt.b[0]);
}

static CLEFT_GC_COLD void append_fields_json(gc_ws *w, const void *obj, unsigned tbl) {
    cleft_buf *j = &w->lo.rt.b[0];
    if (tbl >= TBL_GC) {
        cleft_buf_reset(j);
    }
    size_t st = w->lo.z.tbl[tbl];
    size_t en = w->lo.z.tbl[tbl + 1];
    for (size_t i = st; i < en; i++) {
        unsigned desc = w->lo.z.fd[i];
        unsigned kind = desc & 0xfu;
        const char *p = (const char *)obj + (desc >> 4);
        (void)GC_BF(j, w, OFF_F_JKEY, i > st ? ',' : '{', nul_nth(w->lo.z.str, i < 19u ? i : w->lo.z.ki[i - 19u]));
        if (kind <= MF_KSTR) {
            cleft_json_append_escaped(j, kind < MF_KSTR ? p : nul_nth(w->lo.z.str, *(const uint8_t *)p));
        } else if (kind == MF_BOOL) {
            (void)cleft_buf_append_str(j, *(const bool *)p ? "true" : "false");
        } else {
            uint64_t v = *(const uint64_t *)(const void *)p;
            if (kind == MF_I64 && (int64_t)v < 0) {
                (void)cleft_buf_append_ch(j, '-');
                v = 0u - v;
            }
            (void)GC_BF(j, w, OFF_F_LLU, (unsigned long long)v);
        }
    }
    if (tbl != TBL_GC) {
        (void)cleft_buf_append_ch(j, '}');
    }
}

static CLEFT_GC_AI void append_json_arr(gc_ws *w, const void *base, size_t count, unsigned tbl) {
    (void)cleft_buf_append_str(&w->lo.rt.b[0], ZS(w, tbl ? OFF_JSON_WT : OFF_JSON_SNAPS));
    size_t stride = tbl ? sizeof(gc_wt_entry) : sizeof(attic_meta);
    for (size_t i = 0; i < count; i++) {
        if (i > 0) {
            (void)cleft_buf_append_ch(&w->lo.rt.b[0], ',');
        }
        append_fields_json(w, (const char *)base + i * stride, tbl);
    }
}

CLEFT_GC_COLD int cleft_parse_duration(const char *s, uint64_t *secs_out) {
    uint64_t val = 0;
    const char *end = s != NULL && secs_out != NULL ? parse_u64(s, &val) : NULL;
    if (end == NULL) {
        return CLEFT_ERR_FORMAT;
    }
    if (*end == '\0') {
        if (val != 0 || end != s + 1) {
            return CLEFT_ERR_FORMAT;
        }
        *secs_out = 0;
        return CLEFT_OK;
    }
    static const uint8_t k_uf[10] = {'s', 1u, 'm', 60u, 'h', 60u, 'd', 24u, 'w', 7u};
    uint64_t mult = 1;
    if (end[1] == '\0') {
        for (size_t i = 0; i < 10; i += 2) {
            mult *= k_uf[i + 1];
            if (*end == (char)k_uf[i]) {
                return __builtin_mul_overflow(val, mult, secs_out) ? CLEFT_ERR_FORMAT : CLEFT_OK;
            }
        }
    }
    return CLEFT_ERR_FORMAT;
}

CLEFT_GC_COLD bool cleft_attic_id_is_valid(const char *id) {
    if (id == NULL || *id == '\0') {
        return false;
    }
    unsigned char prev = '.';
    size_t len = 0;
    for (unsigned char c; (c = (unsigned char)id[len]) != '\0'; prev = c) {
        if (c <= ' ' || c == 0x7f || c == '/' || c == '\\' || (c == '.' && prev == '.') || ++len >= 200) {
            return false;
        }
    }
    return true;
}

static CLEFT_GC_COLD int entry_op(gc_ws *w, const char *src, const char *dst, bool want_link) {
    if (lstat(src, &w->lo.rt.st) != 0) {
        return CLEFT_ERR_IO;
    }
    mode_t mode = w->lo.rt.st.st_mode;
    bool is_lnk = S_ISLNK(mode);
    if ((dst == NULL && is_lnk != want_link) || (!is_lnk && !S_ISREG(mode))) {
        return CLEFT_ERR_IO;
    }
    if (dst != NULL &&
        (cleft_path_dirname(dst, w->p[7], CLEFT_PATH_MAX) != CLEFT_OK ||
         cleft_mkdir_p(w->p[7], 0755) != CLEFT_OK)) {
        return CLEFT_ERR_IO;
    }
    const void *hdata = NULL;
    size_t hlen = 0;
    uint8_t *owned = NULL;
    int rc = CLEFT_ERR_IO;
    if (is_lnk) {
        ssize_t n = readlink(src, w->p[7], CLEFT_PATH_MAX - 1);
        if (n < 0) {
            return CLEFT_ERR_IO;
        }
        if (dst != NULL) {
            w->p[7][n] = '\0';
            (void)unlink(dst);
            return symlink(w->p[7], dst) == 0 ? 1 : CLEFT_ERR_IO;
        }
        hdata = w->p[7];
        hlen = (size_t)n;
    } else {
        if (cleft_read_entire_file(src, &owned, &hlen) != CLEFT_OK) {
            return CLEFT_ERR_IO;
        }
        if (dst != NULL) {
            rc = cleft_write_file_atomic(dst, owned, hlen, mode & 07777);
            free(owned);
            return rc;
        }
        hdata = owned;
    }
    rc = hash_hex(w, hdata, hlen, w->lo.rt.hex);
    free(owned);
    return rc;
}

static CLEFT_GC_COLD void scan_tree_stats(gc_ws *w, gc_wt_entry *e, size_t plen, int depth) {
    char *path = e->path;
    DIR *d = depth <= 256 ? opendir(path) : NULL;
    if (d == NULL) {
        e->incomplete_scan = true;
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (de == NULL) {
            e->incomplete_scan |= errno != 0;
            break;
        }
        const char *name = de->d_name;
        if (cleft_is_dot_dir(name)) {
            continue;
        }
        if (strcmp(name, ".git") == 0) {
            e->nested_checkout |= depth > 0;
            continue;
        }
        size_t nlen = strlen(name);
        if (plen + 1 + nlen >= CLEFT_PATH_MAX) {
            e->incomplete_scan = true;
            continue;
        }
        path[plen] = '/';
        memcpy(path + plen + 1, name, nlen + 1);
        if (lstat(path, &w->lo.rt.st) != 0) {
            e->incomplete_scan = true;
            continue;
        }
        if ((int64_t)w->lo.rt.st.st_mtime > e->last_mtime) {
            e->last_mtime = (int64_t)w->lo.rt.st.st_mtime;
        }
        mode_t ft = w->lo.rt.st.st_mode & S_IFMT;
        if (ft == S_IFDIR) {
            scan_tree_stats(w, e, plen + 1 + nlen, depth + 1);
        } else if (ft == S_IFREG || ft == S_IFLNK) {
            e->c.stats[5] += (uint64_t)w->lo.rt.st.st_size;
        }
    }
    path[plen] = '\0';
    closedir(d);
}

static CLEFT_GC_COLD bool any_joined_nul(gc_ws *w, const char *dir, const char *names_nul) {
    for (const char *p = names_nul; *p != '\0'; p += strlen(p) + 1) {
        if (cleft_joined_stat(dir, p, &w->lo.rt.st, false)) {
            return true;
        }
    }
    return false;
}

static CLEFT_GC_COLD uint8_t check_active_locks(gc_ws *w, const gc_wt_entry *wt) {
    int *ep = &errno;
    const char *n = ZS(w, OFF_WL);
    for (size_t i = 0; *n != '\0'; i++, n += strlen(n) + 1) {
        bool in_admin = ((0x0bu >> i) & 1u) != 0u;
        if ((!in_admin && !wt->dir_exists) || !pjoin(w->p[3], in_admin ? wt->admin_dir : wt->path, n)) {
            continue;
        }
        if (i < 3) {
            if (lstat(w->p[3], &w->lo.rt.st) == 0) {
                return S_GIT_LOCK_FILE;
            }
            continue;
        }
        int fd = open(w->p[3], O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            if (*ep == ENOENT || *ep == ENOTDIR) {
                continue;
            }
            return S_LIVE_LOCK;
        }
        ssize_t nr = read(fd, w->p[3], 63);
        uint8_t rsn = S_LIVE_LOCK;
        if (nr > 0) {
            w->p[3][nr] = '\0';
            uint64_t v = 0;
            const char *end = parse_u64(w->p[3], &v);
            if (end != NULL && v > 0 && v <= INT32_MAX && (unsigned char)*end <= ' ') {
                if (kill((pid_t)v, 0) == 0 || *ep == EPERM) {
                    rsn = S_LIVE_PID;
                } else if (flock(fd, LOCK_EX | LOCK_NB) == 0 || (*ep != EWOULDBLOCK && *ep != EAGAIN)) {
                    rsn = 0;
                }
            }
        }
        close(fd);
        if (rsn != 0) {
            return rsn;
        }
    }
    return 0;
}

static CLEFT_GC_COLD void resolve_main_ref(gc_ws *w) {
    for (const char *c = ZS(w, OFF_CANDS); *c != '\0'; c += strlen(c) + 1) {
        const char *cand = c;
        if (c[0] == '\1') {
            if (!cleft_read_symref_joined(w->repo.common_dir, ZS(w, OFF_ORIG_HEAD), w->lo.h.main_ref, sizeof(w->lo.h.main_ref))) {
                continue;
            }
            cand = w->lo.h.main_ref;
        }
        if (git_run(w, NULL, G_REVPARSE, cand) == 0) {
            cleft_copy_cstr(w->lo.rt.main_oid, sizeof(w->lo.rt.main_oid), w->lo.rt.b[0].data);
            if (strcmp(cand, ZS(w, OFF_HEAD)) == 0 &&
                cleft_read_symref_joined(w->repo.common_dir, ZS(w, OFF_HEAD), w->lo.h.main_ref, sizeof(w->lo.h.main_ref))) {
                break;
            }
            if (c[0] != '\1') {
                cleft_copy_cstr(w->lo.h.main_ref, sizeof(w->lo.h.main_ref), cand);
            }
            break;
        }
        w->lo.h.main_ref[0] = '\0';
    }
}

static CLEFT_GC_COLD const char *parse_json_str(const char *esc, const char *p, char *out, size_t out_sz) {
    if (*p++ != '"') {
        return NULL;
    }
    size_t pos = 0;
    for (char c; (c = *p++) != '\0';) {
        if (c == '"') {
            out[pos] = '\0';
            return p;
        }
        if (c == '\\') {
            char e = *p++;
            size_t ei = 0;
            for (; ei < 8 && esc[ei] != e; ei++) {
            }
            if (ei < 8) {
                c = esc[ei + 8];
            } else if (e == 'u') {
                unsigned cp = 0;
                for (int k = 0; k < 4; k++) {
                    unsigned char h = (unsigned char)*p++;
                    if (h == 0) {
                        return NULL;
                    }
                    cp = (cp << 4) | ((h & 0xfu) + (h > '9' ? 9u : 0u));
                }
                c = cp < 0x80u ? (char)cp : '?';
            } else {
                return NULL;
            }
        }
        if (pos + 1 < out_sz) {
            out[pos++] = c;
        }
    }
    return NULL;
}

static CLEFT_GC_COLD bool read_meta_file(gc_ws *w, const char *snap_dir, attic_meta *m) {
    if (cleft_read_joined_file(snap_dir, ZS(w, OFF_META_JSON), &w->lo.rt.mraw, &w->lo.rt.mlen) != CLEFT_OK) {
        return false;
    }
    memset(m, 0, sizeof(*m));
    const char *p = skip_ws((const char *)w->lo.rt.mraw);
    bool ok = false;
    if (*p++ != '{') {
        goto out;
    }
    for (p = skip_ws(p);; p = skip_ws(p)) {
        if (*p == '}') {
            ok = m->id[0] != '\0' && m->manifest_sha256[63] != '\0';
            goto out;
        }
        p = parse_json_str(ZS(w, OFF_JSON_ESC), p, w->p[7], 64);
        if (p == NULL || *(p = skip_ws(p)) != ':') {
            goto out;
        }
        p = skip_ws(p + 1);
        const char *kp = w->lo.z.str;
        size_t i = 0;
        for (; i < 19 && strcmp(w->p[7], kp) != 0; i++) {
            kp += strlen(kp) + 1;
        }
        unsigned desc = i < 19 ? w->lo.z.fd[i] : MF_KSTR;
        unsigned kind = desc & 0xfu;
        char *slot = kind == MF_KSTR ? w->p[7] : (char *)m + (desc >> 4);
        if (kind <= MF_KSTR && *p == '"') {
            p = parse_json_str(ZS(w, OFF_JSON_ESC), p, slot, w->lo.z.str_sz[kind]);
            if (p == NULL) {
                goto out;
            }
        } else if (kind == MF_BOOL || kind == MF_KSTR) {
            if (kind == MF_BOOL) {
                if (*p != 't' && *p != 'f') {
                    goto out;
                }
                *(bool *)slot = *p == 't';
            }
            while ((unsigned char)*p > ' ' && *p != ',' && *p != '}') {
                p++;
            }
        } else if (kind >= MF_U64) {
            bool neg = *p == '-';
            uint64_t uv = 0;
            if ((p = parse_u64(p + (neg ? 1 : 0), &uv)) == NULL) {
                goto out;
            }
            *(uint64_t *)(void *)slot = neg ? 0u - uv : uv;
        } else {
            goto out;
        }
        p = skip_ws(p);
        if (*p == ',') {
            p++;
        } else if (*p != '}') {
            goto out;
        }
    }
out:
    free(w->lo.rt.mraw);
    return ok;
}

static CLEFT_GC_COLD bool manifest_find_next(gc_ws *w, size_t *pos, const char *rel) {
    size_t rlen = strlen(rel);
    const uint8_t *line = NULL;
    size_t llen = 0;
    while (cleft_next_line(w->lo.rt.mraw, w->lo.rt.mlen, pos, &line, &llen)) {
        if (llen == 66 + rlen && memcmp(line + 66, rel, rlen) == 0) {
            return true;
        }
    }
    return false;
}

static CLEFT_GC_COLD bool add_manifest(gc_ws *w, int art_idx) {
    const char *rel = art_path(w, w->p[3], art_idx);
    if (rel == NULL) {
        return false;
    }
    if (art_idx >= 0 && art_idx != 2) {
        const cleft_buf *b = &w->lo.rt.b[art_idx == 3 ? 1 : (art_idx == 4 ? 2 : 0)];
        if (cleft_write_file_atomic(w->p[4], b->data != NULL ? b->data : "", b->len, 0644) != CLEFT_OK) {
            return false;
        }
        if (art_idx >= 4) {
            return true;
        }
    }
    bool is_link = art_idx < -1;
    bool ok = entry_op(w, w->p[4], NULL, is_link) == CLEFT_OK &&
              GC_BF(&w->lo.rt.b[2], w, OFF_F_MAN, w->lo.rt.hex, is_link ? '@' : ' ', rel) == CLEFT_OK;
    if (art_idx >= 0) {
        w->lo.m.has[art_idx] = ok;
    }
    return ok;
}

static CLEFT_GC_COLD bool walk_untracked(gc_ws *w, int mode, const char *snap_dir, const char *wt_dir) {
    uint8_t *owned = NULL;
    const uint8_t *data = (const uint8_t *)w->lo.rt.b[1].data;
    size_t len = w->lo.rt.b[1].len;
    if (mode != 0) {
        if (cleft_read_joined_file(snap_dir, ZS(w, OFF_UNTRACKED_LIST), &owned, &len) != CLEFT_OK) {
            return false;
        }
        data = owned;
    }
    bool ok = false;
    size_t manifest_pos = 0;
    for (size_t up = 0; up < len;) {
        const char *rel = (const char *)data + up;
        size_t slen = strlen(rel);
        if (slen == 0 || up + slen >= len || !cleft_path_is_safe(rel, slen) ||
            !pjoin(w->p[6], ZS(w, OFF_UNTRACKED), rel)) {
            goto done;
        }
        if (mode == 1) {
            if (!manifest_find_next(w, &manifest_pos, w->p[6])) {
                goto done;
            }
        } else {
            if (!pjoin(w->p[4], wt_dir, rel) || !pjoin(w->p[5], snap_dir, w->p[6])) {
                goto done;
            }
            int cr = entry_op(w, mode ? w->p[5] : w->p[4], mode ? w->p[4] : w->p[5], false);
            if (cr < 0) {
                goto done;
            }
            if (mode == 0) {
                if (!add_manifest(w, cr > 0 ? -2 : -1)) {
                    goto done;
                }
            } else {
                w->lo.h.untracked_restored++;
            }
        }
        up += slen + 1;
    }
    ok = true;
done:
    free(owned);
    return ok;
}

static CLEFT_GC_COLD bool verify_snapshot(gc_ws *w, const char *snap_dir) {
    if (cleft_read_joined_file(snap_dir, ZS(w, OFF_MANIFEST), &w->lo.rt.mraw, &w->lo.rt.mlen) != CLEFT_OK) {
        return false;
    }
    bool ok = false;
    if (hash_hex(w, w->lo.rt.mraw, w->lo.rt.mlen, w->lo.rt.hex) != CLEFT_OK ||
        strcmp(w->lo.rt.hex, w->lo.m.manifest_sha256) != 0) {
        goto done;
    }

    size_t pos = 0;
    const uint8_t *line = NULL;
    size_t llen = 0;
    while (cleft_next_line(w->lo.rt.mraw, w->lo.rt.mlen, &pos, &line, &llen)) {
        if (llen == 0) {
            continue;
        }
        if (llen <= 66 || llen - 66 >= CLEFT_PATH_MAX || line[64] != ' ' || (line[65] != ' ' && line[65] != '@')) {
            goto done;
        }
        size_t rlen = llen - 66;
        memcpy(w->p[5], line + 66, rlen);
        w->p[5][rlen] = '\0';
        if (!cleft_path_is_safe(w->p[5], rlen) || !pjoin(w->p[4], snap_dir, w->p[5]) ||
            entry_op(w, w->p[4], NULL, line[65] == '@') != CLEFT_OK ||
            memcmp(w->lo.rt.hex, line, 64) != 0) {
            goto done;
        }
    }

    pos = 0;
    for (size_t i = 0; i < 4; i++) {
        if (w->lo.m.has[i] && !manifest_find_next(w, &pos, nul_nth(ZS(w, OFF_ARTS), i))) {
            goto done;
        }
    }

    if (w->lo.m.has[3] && !walk_untracked(w, 1, snap_dir, NULL)) {
        goto done;
    }

    if (w->lo.m.has[2] && (art_path(w, snap_dir, 2) == NULL || git_run(w, NULL, G_BVER, w->p[4]) != 0)) {
        goto done;
    }
    ok = true;
done:
    free(w->lo.rt.mraw);
    return ok;
}

static CLEFT_GC_COLD bool create_attic_snapshot(gc_ws *w, gc_wt_entry *wt) {
    memset(&w->lo.m, 0, sizeof(w->lo.m));
    cleft_buf_reset(&w->lo.rt.b[2]);
    bool stage_created = false;
    time_t now = time(NULL);
    struct tm tm_utc;

    if (gmtime_r(&now, &tm_utc) == NULL ||
        strftime(w->lo.m.created_at, sizeof(w->lo.m.created_at), ZS(w, OFF_F_ISO), &tm_utc) == 0) {
        goto fail;
    }

    char *dst = w->lo.m.id;
    for (const char *q = w->lo.m.created_at; *q != '\0'; q++) {
        if (*q != '-' && *q != ':') {
            *dst++ = *q;
        }
    }
    *dst++ = '-';
    for (size_t i = 0; wt->admin_name[i] != '\0' && i < 48; i++) {
        unsigned char c = (unsigned char)wt->admin_name[i];
        *dst++ = (c <= ' ' || c == '.' || c == '\\' || c >= 0x7f) ? '-' : (char)c;
    }
    *dst = '\0';

    for (unsigned seq = 0; seq < 1000; seq++) {
        if (seq > 0) {
            GC_SPF(dst, 16, w, OFF_F_SEQ, seq + 1);
        }
        if (pjoin(w->p[2], w->p[1], w->lo.m.id) && lstat(w->p[2], &w->lo.rt.st) != 0) {
            goto got_id;
        }
    }
    goto fail;
got_id:
    if (GC_SPF(w->p[3], CLEFT_PATH_MAX, w, OFF_F_TMP, w->p[1], (int)getpid()) >= CLEFT_PATH_MAX) {
        goto fail;
    }
    (void)cleft_rm_rf(w->p[3]);
    if (cleft_mkdir_p(w->p[3], 0755) != CLEFT_OK) {
        goto fail;
    }
    stage_created = true;

    w->lo.m.created_epoch = (int64_t)now;
    w->lo.m.c = wt->c;
    cleft_copy_cstr(w->lo.m.original_path, sizeof(w->lo.m.original_path), wt->path);
    cleft_copy_cstr(w->lo.m.main_ref, sizeof(w->lo.m.main_ref), w->lo.h.main_ref);

    for (unsigned pass = 0; pass < 2; pass++) {
        if (git_run(w, wt->path, G_DIFF, pass == 0 ? ZS(w, OFF_CACHED) : NULL) != 0 ||
            (w->lo.rt.b[0].len > 0 && !add_manifest(w, (int)pass))) {
            goto fail;
        }
    }

    if (wt->c.stats[4] > 0 && wt->c.head[0] != '\0') {
        const char *spec = ZS(w, OFF_HEAD);
        if (wt->c.base[0] != '\0') {
            GC_SPF(w->p[6], CLEFT_PATH_MAX, w, OFF_F_DOTS, wt->c.base, spec);
            spec = w->p[6];
        }
        if (art_path(w, w->p[3], 2) == NULL ||
            git_run(w, wt->path, G_BCREATE, spec) != 0 ||
            !add_manifest(w, 2)) {
            goto fail;
        }
    }

    if (w->lo.rt.b[1].len > 0 &&
        (!walk_untracked(w, 0, w->p[3], wt->path) || !add_manifest(w, 3))) {
        goto fail;
    }

    if (!add_manifest(w, 4) ||
        hash_hex(w, w->lo.rt.b[2].data, w->lo.rt.b[2].len, w->lo.m.manifest_sha256) != CLEFT_OK) {
        goto fail;
    }

    cleft_buf_reset(&w->lo.rt.b[0]);
    append_fields_json(w, &w->lo.m, TBL_META);
    (void)cleft_buf_append_ch(&w->lo.rt.b[0], '\n');
    if (!add_manifest(w, 5) ||
        !read_meta_file(w, w->p[3], &w->lo.m) ||
        !verify_snapshot(w, w->p[3]) ||
        rename(w->p[3], w->p[2]) != 0) {
        goto fail;
    }

    cleft_copy_cstr(wt->attic_id, sizeof(wt->attic_id), w->lo.m.id);
    return true;
fail:
    if (stage_created) {
        (void)cleft_rm_rf(w->p[3]);
    }
    return false;
}

static CLEFT_GC_COLD bool index_hides_edits(gc_ws *w, const char *path) {
    const char *args[] = {"ls-files", "-v", "-z", NULL};
    cleft_buf *out = &w->lo.rt.b[0];
    cleft_buf_reset(out);
    if (cleft_run_git_capture(path, args, true, out) != 0) {
        return true;
    }
    for (size_t pos = 0; pos < out->len;) {
        const char *entry = out->data + pos;
        size_t n = strlen(entry);
        if (n < 3 || pos + n >= out->len || entry[1] != ' ' ||
            (entry[0] >= 'a' && entry[0] <= 'z')) {
            return true;
        }
        if (entry[0] == 'S' && (!pjoin(w->p[4], path, entry + 2) ||
            lstat(w->p[4], &w->lo.rt.st) == 0 || errno != ENOENT)) {
            return true;
        }
        pos += n + 1;
    }
    return false;
}

static int cmp_gc_wt(const void *a, const void *b) {
    return strcmp(((const gc_wt_entry *)a)->admin_name, ((const gc_wt_entry *)b)->admin_name);
}

static CLEFT_GC_AI bool too_recent(const gc_wt_entry *e, int64_t now, const cleft_gc_opts *opts) {
    return opts->older_than_seconds > 0 &&
           (e->last_mtime >= now || (uint64_t)(now - e->last_mtime) < opts->older_than_seconds);
}

CLEFT_GC_COLD int cleft_cmd_gc(const cleft_gc_opts *opts) {
    double t_start = cleft_now_ms();
    int rc = 0;
    gc_ws *w = ws_open(opts->json_output, &rc);
    if (w == NULL) {
        return rc;
    }
    gc_wt_entry *wts = NULL;
    size_t wt_count = 0;
    size_t wt_cap = 0;

    if (getcwd(w->p[0], CLEFT_PATH_MAX) != NULL) {
        (void)cleft_path_realpath(w->p[0], w->p[0], CLEFT_PATH_MAX);
    }
    realpath_or_copy(w->repo.git_dir, w->p[8]);
    resolve_main_ref(w);
    int64_t now = (int64_t)time(NULL);

    DIR *d = cleft_opendir_joined(w->repo.common_dir, "worktrees", w->p[2], CLEFT_PATH_MAX);
    if (d != NULL) {
        const char *name;
        while ((name = cleft_readdir_joined(d, w->p[2], w->p[3], CLEFT_PATH_MAX)) != NULL) {
            if (!is_dir_st(w, w->p[3], true) ||
                !cleft_resolve_admin_wt_root(w->p[3], 0u, w->p[4], CLEFT_PATH_MAX)) {
                continue;
            }
            if (!cleft_vec_grow((void **)&wts, &wt_cap, wt_count + 1, sizeof(*wts), 8)) {
                closedir(d);
                rc = emit_err(opts->json_output, "out of memory", 1);
                goto done;
            }
            gc_wt_entry *e = &wts[wt_count++];
            memset(e, 0, sizeof(*e));
            cleft_copy_cstr(e->admin_name, sizeof(e->admin_name), name);
            realpath_or_copy(w->p[3], e->admin_dir);
            realpath_or_copy(w->p[4], e->path);
            e->locked = cleft_joined_stat(e->admin_dir, ZS(w, OFF_LOCKED), &w->lo.rt.st, false);
            if (is_dir_st(w, w->p[4], false)) {
                e->dir_exists = true;
                e->last_mtime = (int64_t)w->lo.rt.st.st_mtime;
                if (opts->json_output || (!e->locked && !too_recent(e, now, opts))) {
                    scan_tree_stats(w, e, strlen(e->path), 0);
                }
            }
        }
        closedir(d);
    }

    if (wt_count > 1) {
        qsort(wts, wt_count, sizeof(*wts), cmp_gc_wt);
    }

    w->lo.h.cnt[0] = wt_count;

    for (size_t i = 0; i < wt_count; i++) {
        gc_wt_entry *e = &wts[i];
        e->sar[0] = S_ACTIVE;
        e->sar[1] = S_SKIP;
        e->sar[2] = S_EMPTY;

        uint8_t rsn = 0;
        if (e->locked) {
            e->sar[0] = S_LOCKED;
            rsn = S_GIT_LOCKED;
            w->lo.h.cnt[3]++;
        } else if ((e->dir_exists && w->p[0][0] != '\0' && cleft_path_is_within(e->path, w->p[0])) ||
                   strcmp(e->admin_dir, w->p[8]) == 0) {
            rsn = S_CUR_WT;
        } else if ((rsn = check_active_locks(w, e)) != 0) {
        } else if (!e->dir_exists) {
            e->sar[0] = S_PRUNABLE;
            rsn = S_MISSING_DIR;
        } else if (too_recent(e, now, opts)) {
            rsn = S_NEWER;
        }
        if (!rsn || opts->json_output) {
            (void)cleft_read_head_symref(e->admin_dir, e->c.branch, sizeof(e->c.branch), NULL, 0);
            if (git_run(w, e->admin_dir, G_REVPARSE, ZS(w, OFF_HEAD)) == 0) {
                cleft_copy_cstr(e->c.head, sizeof(e->c.head), w->lo.rt.b[0].data);
            }
        }
        if (rsn != 0) {
            e->sar[2] = rsn;
            if (e->sar[0] == S_ACTIVE) {
                w->lo.h.cnt[4]++;
            }
            continue;
        }

        bool merged = false;
        if (e->c.head[0] != '\0') {
            const char *range = e->c.head;
            if (w->lo.rt.main_oid[0] != '\0' &&
                git_run(w, NULL, G_MB, e->c.head) == 0) {
                if (strcmp(w->lo.rt.b[0].data, e->c.head) == 0) {
                    merged = true;
                } else {
                    cleft_copy_cstr(e->c.base, sizeof(e->c.base), w->lo.rt.b[0].data);
                    GC_SPF(w->p[4], CLEFT_PATH_MAX, w, OFF_F_DOTS, w->lo.rt.main_oid, e->c.head);
                    range = w->p[4];
                }
            }
            if (!merged && git_run(w, NULL, G_REVLIST, range) == 0) {
                (void)parse_u64(w->lo.rt.b[0].data, &e->c.stats[4]);
            }
        }

        cleft_buf_reset(&w->lo.rt.b[1]);
        uint8_t unsafe_rsn = 0u;
        if (git_run(w, e->path, G_STATUS, NULL) != 0) {
            unsafe_rsn = S_ATTIC_FAILED;
        } else if (w->lo.rt.b[0].len != 0) {
            const char *s = w->lo.rt.b[0].data;
            const char *se = s + w->lo.rt.b[0].len;
            if (se[-1] != '\0') {
                unsafe_rsn = S_ATTIC_FAILED;
            }
            while (s < se && unsafe_rsn != S_ATTIC_FAILED) {
                if (se - s < 5 || s[2] != ' ' || s[3] == '\0') {
                    unsafe_rsn = S_ATTIC_FAILED;
                    break;
                }
                char x = s[0];
                char y = s[1];
                const char *rel = s + 3;
                size_t rlen = strlen(rel);
                s = rel + rlen + 1;
                if (x == '!') {
                    continue;
                }
                if (unsafe_rsn == 0u && cleft_joined_stat(e->path, rel, &w->lo.rt.st, false) &&
                    S_ISDIR(w->lo.rt.st.st_mode)) {
                    unsafe_rsn = S_DIRTY_SUB;
                }
                if (x == '?') {
                    e->c.stats[3]++;
                    if (cleft_buf_append(&w->lo.rt.b[1], rel, rlen + 1) != CLEFT_OK) {
                        unsafe_rsn = S_ATTIC_FAILED;
                    }
                } else {
                    if (x == 'U' || y == 'U' || (x == y && (x == 'A' || x == 'D'))) {
                        unsafe_rsn = S_CONFLICT;
                    }
                    e->c.stats[0]++;
                    e->c.stats[1] += x != ' ';
                    e->c.stats[2] += y != ' ';
                    if (x == 'R' || x == 'C' || y == 'R' || y == 'C') {
                        if (s == se || *s == '\0') {
                            unsafe_rsn = S_ATTIC_FAILED;
                            break;
                        }
                        s += strlen(s) + 1;
                    }
                }
            }
        }
        if (unsafe_rsn != S_CONFLICT && any_joined_nul(w, e->admin_dir, ZS(w, OFF_OPS))) {
            unsafe_rsn = S_IN_PROG;
        }
        if (unsafe_rsn == 0 && e->nested_checkout) {
            unsafe_rsn = S_DIRTY_SUB;
        }
        bool visible_edits = e->c.stats[0] > 0 || e->c.stats[3] > 0;
        bool check_index = opts->attic || !visible_edits || (!merged && opts->json_output);
        if (unsafe_rsn == 0 && (e->incomplete_scan || (check_index && index_hides_edits(w, e->path)))) {
            unsafe_rsn = S_DIRTY;
        }
        bool is_dirty = unsafe_rsn != 0 || visible_edits;

        e->sar[0] = (uint8_t)(S_UNMERGED + (merged ? 2u : 0u) + (is_dirty ? 1u : 0u));
        uint8_t act = S_KEPT;
        if (!is_dirty && merged) {
            act = opts->dry_run ? S_WOULD_RM : S_REMOVED;
        } else if (unsafe_rsn != 0) {
            rsn = unsafe_rsn;
        } else if (!opts->attic) {
            rsn = e->sar[0];
        } else if (!merged && e->c.stats[4] == 0) {
            rsn = S_ATTIC_FAILED;
        } else if (opts->dry_run) {
            act = S_WOULD_ATTIC;
        } else if (!create_attic_snapshot(w, e)) {
            rsn = S_ATTIC_FAILED;
        } else {
            act = S_ATTIC_RM;
        }
        if (act == S_REMOVED || act == S_ATTIC_RM) {
            unsigned is_a = act == S_ATTIC_RM ? 1u : 0u;
            if (git_run(w, NULL, G_WT_RM + is_a, e->path) == 0) {
                w->lo.h.cnt[1u + is_a]++;
                w->lo.h.cnt[6] += e->c.stats[5];
            } else {
                act = S_KEPT;
                rsn = S_RM_FAILED;
            }
        }
        e->sar[1] = act;
        if (act == S_KEPT) {
            e->sar[2] = rsn;
            w->lo.h.cnt[5]++;
        }
    }

    if (opts->json_output) {
        w->lo.h.opts = *opts;
        w->lo.h.ok_flag = true;
        append_fields_json(w, &w->lo.h, TBL_GC);
        append_json_arr(w, wts, wt_count, TBL_WT);
        (void)GC_BF(&w->lo.rt.b[0], w, OFF_F_ELAPSED, cleft_now_ms() - t_start);
        cleft_flush_buf_stdout(&w->lo.rt.b[0]);
    } else {
        printf("%s", ZS(w, OFF_F_GC));
        for (size_t i = 0; i < 7; i++) {
            GC_PF(w, OFF_F_KV, nul_nth(w->lo.z.str, w->lo.z.pl[i]), (unsigned long long)w->lo.h.cnt[i]);
        }
        puts("B");
        for (size_t i = 0; i < wt_count; i++) {
            GC_PF(w, OFF_F_WT, nul_nth(w->lo.z.str, wts[i].sar[0]), nul_nth(w->lo.z.str, wts[i].sar[1]), wts[i].path);
        }
    }

done:
    free(wts);
    free_ws(w);
    return rc;
}

static int cmp_attic_newest(const void *a, const void *b) {
    const attic_meta *ma = (const attic_meta *)a;
    const attic_meta *mb = (const attic_meta *)b;
    return mb->created_epoch != ma->created_epoch
        ? (mb->created_epoch > ma->created_epoch ? 1 : -1)
        : strcmp(mb->id, ma->id);
}

static CLEFT_GC_COLD int attic_list(gc_ws *w, bool json_out) {
    attic_meta *items = NULL;
    size_t count = 0;
    size_t cap = 0;
    DIR *d = opendir(w->p[1]);
    if (d != NULL) {
        const char *name;
        while ((name = cleft_readdir_joined(d, w->p[1], w->p[2], CLEFT_PATH_MAX)) != NULL) {
            if (!cleft_attic_id_is_valid(name) || !is_dir_st(w, w->p[2], true)) {
                continue;
            }
            if (!cleft_vec_grow((void **)&items, &cap, count + 1, sizeof(*items), 8)) {
                closedir(d);
                free(items);
                return emit_err(json_out, "out of memory", 1);
            }
            if (read_meta_file(w, w->p[2], &items[count])) {
                count++;
            }
        }
        closedir(d);
    }
    if (count > 1) {
        qsort(items, count, sizeof(*items), cmp_attic_newest);
    }
    if (json_out) {
        cleft_json_append_kv(&w->lo.rt.b[0], ZS(w, OFF_JSON_ATTIC), w->p[1]);
        append_json_arr(w, items, count, TBL_META);
        (void)cleft_buf_append_str(&w->lo.rt.b[0], ZS(w, OFF_JSON_END));
    } else {
        for (size_t i = 0; i < count; i++) {
            GC_PF(w, OFF_F_ALIST, items[i].id, items[i].c.branch[0] ? items[i].c.branch : ZS(w, OFF_DASHDASH + 1), items[i].c.head, items[i].original_path);
        }
    }
    free(items);
    return 0;
}

static CLEFT_GC_COLD bool attic_restore(gc_ws *w, const cleft_attic_opts *opts) {
    const char *snap_dir = w->p[2];
    char *dest = w->p[3];

    if (!read_meta_file(w, snap_dir, &w->lo.m) || strcmp(w->lo.m.id, opts->id) != 0 ||
        w->lo.m.c.head[0] == '\0' || !verify_snapshot(w, snap_dir)) {
        return false;
    }

    const char *raw_dest = (opts->dest_path != NULL && opts->dest_path[0] != '\0') ? opts->dest_path : w->lo.m.original_path;
    if (raw_dest[0] == '\0' || cleft_path_make_abs(raw_dest, dest, CLEFT_PATH_MAX) != CLEFT_OK ||
        lstat(dest, &w->lo.rt.st) == 0) {
        return false;
    }

    if (w->lo.m.has[2]) {
        if (art_path(w, snap_dir, 2) == NULL || git_run(w, NULL, G_BUNB, w->p[4]) != 0) {
            return false;
        }
        w->lo.h.bundle_applied = true;
    }

    const char *new_branch = NULL;
    const char *commit_ish = w->lo.m.c.head;
    const char *br = w->lo.m.c.branch;
    if (br[0] != '\0' && pjoin(w->p[5], ZS(w, OFF_REFS_HEADS), br)) {
        if (git_run(w, NULL, G_REVPARSE, w->p[5]) != 0) {
            new_branch = br;
        } else if (strcmp(w->lo.rt.b[0].data, w->lo.m.c.head) == 0 &&
                   cleft_refs_check_worktrees(w->repo.common_dir, w->p[5], true, NULL, NULL, NULL) == CLEFT_OK) {
            commit_ish = br;
        }
    }
    bool det = new_branch == NULL && commit_ish == w->lo.m.c.head;
    w->lo.h.detached = det;

    char reason[64];
    snprintf(reason, sizeof(reason), "cleft restore %d", (int)getpid());
    const char **av = w->argv;
    size_t oa = 0;
    av[oa++] = "cleft";
    av[oa++] = "add";
    av[oa++] = "-q";
    av[oa++] = "--lock";
    av[oa++] = "--reason";
    av[oa++] = reason;
    if (new_branch != NULL) {
        av[oa++] = "-b";
        av[oa++] = new_branch;
    } else if (det) {
        av[oa++] = "--detach";
    }
    av[oa++] = ZS(w, OFF_DASHDASH);
    av[oa++] = dest;
    av[oa++] = commit_ish;
    av[oa] = NULL;

    cleft_add_opts *ao = &w->lo.rt.aopts;
    ao->dest_path = dest;
    ao->commit_ish = commit_ish;
    ao->new_branch = new_branch;
    ao->detach = det;
    ao->quiet = true;
    ao->lock = true;
    ao->lock_reason = reason;
    ao->include_explicit = true;
    ao->orig_argc = (int)oa;
    ao->orig_argv = (char **)(void *)av;

    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        for (int fd = 0; fd < 3; fd++) {
            (void)dup2(dn, fd);
        }
        _exit(cleft_cmd_add(ao));
    }
    int wst = 1;
    if (pid > 0) {
        while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) {
        }
    }
    char *lock = w->p[8];
    if (cleft_read_dotgit_gitdir(dest, w->p[0], CLEFT_PATH_MAX) <= 0 ||
        !pjoin(lock, w->p[0], ZS(w, OFF_LOCKED)) ||
        !cleft_read_trimmed_file(lock, w->p[4], CLEFT_PATH_MAX) || strcmp(w->p[4], reason) != 0) {
        return false;
    }
    if (git_run(w, w->p[0], G_REVPARSE, ZS(w, OFF_HEAD)) != 0 ||
        strcmp(w->lo.rt.b[0].data, w->lo.m.c.head) != 0 ||
        index_hides_edits(w, dest) || git_run(w, dest, G_STATUS, NULL) != 0 ||
        w->lo.rt.b[0].len != 0) {
        (void)unlink(lock);
        return false;
    }
    if (wst != 0) {
        goto rollback;
    }

    for (unsigned p = 0; p < 2; p++) {
        if (w->lo.m.has[p] &&
            (art_path(w, snap_dir, (int)p) == NULL ||
             git_run(w, dest, G_APPLY_I + p, w->p[4]) != 0)) {
            goto rollback;
        }
        w->lo.h.applied[p] = w->lo.m.has[p];
    }

    if (w->lo.m.has[3] && !walk_untracked(w, 2, snap_dir, dest)) {
        goto rollback;
    }

    if (unlink(lock) != 0) {
        return false;
    }
    realpath_or_copy(dest, w->lo.m.original_path);
    if (opts->json_output) {
        w->lo.h.ok_flag = true;
        if (det) {
            w->lo.m.c.branch[0] = '\0';
        }
        append_fields_json(w, &w->lo.h, TBL_RES);
        (void)cleft_buf_append_ch(&w->lo.rt.b[0], '\n');
    } else {
        GC_PF(w, OFF_F_RESTORED, w->lo.m.id, w->lo.m.original_path);
    }
    return true;
rollback:
    if (cleft_read_trimmed_file(lock, w->p[4], CLEFT_PATH_MAX) && strcmp(w->p[4], reason) == 0 &&
        unlink(lock) == 0 && git_run(w, NULL, wst == 0 ? G_WT_RMF : G_WT_RM, dest) == 0 &&
        new_branch != NULL && pjoin(w->p[5], ZS(w, OFF_REFS_HEADS), new_branch) &&
        git_run(w, NULL, G_REVPARSE, w->p[5]) == 0 && strcmp(w->lo.rt.b[0].data, w->lo.m.c.head) == 0) {
        (void)git_run(w, NULL, G_BR_DEL, new_branch);
    }
    return false;
}

CLEFT_GC_COLD int cleft_cmd_attic(const cleft_attic_opts *opts) {
    int rc = 128;
    gc_ws *w = ws_open(opts->json_output, &rc);
    if (w == NULL) {
        return rc;
    }
    bool ok = false;
    if (opts->action == CLEFT_ATTIC_LIST) {
        rc = attic_list(w, opts->json_output);
        ok = true;
    } else if (!cleft_attic_id_is_valid(opts->id) || !pjoin(w->p[2], w->p[1], opts->id) || !is_dir_st(w, w->p[2], false)) {
    } else if (opts->action == CLEFT_ATTIC_DROP) {
        if (cleft_rm_rf(w->p[2]) == CLEFT_OK) {
            if (opts->json_output) {
                cleft_json_append_kv(&w->lo.rt.b[0], ZS(w, OFF_JSON_ID), opts->id);
                (void)cleft_buf_append_str(&w->lo.rt.b[0], ZS(w, OFF_JSON_DROPPED));
            } else {
                GC_PF(w, OFF_F_DROPPED, opts->id);
            }
            rc = 0;
            ok = true;
        }
    } else if (attic_restore(w, opts)) {
        rc = 0;
        ok = true;
    }
    if (!ok) {
        rc = emit_err(opts->json_output, ZS(w, OFF_ERR_ATTIC), 128);
    } else if (opts->json_output && rc == 0) {
        cleft_flush_buf_stdout(&w->lo.rt.b[0]);
    }
    free_ws(w);
    return rc;
}

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
